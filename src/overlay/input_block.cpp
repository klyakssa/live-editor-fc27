// Блокировка ввода игры, пока меню оверлея открыто.
//
// Сабкласс WndProc (input.cpp) не видит ввод, который игра читает в обход сообщений окна: DirectInput8,
// XInput, GetAsyncKeyState / GetKeyState / GetKeyboardState и сырой ввод (GetRawInputData / GetRawInputBuffer).
// Эти функции перехватываются MinHook. Пока меню действительно открыто (UiVisible, окно игры перехвачено, меню
// рисовалось не дольше kLiveMs назад, оверлей не выключается), вызовы не из нашей DLL и не из самой user32.dll
// получают «пустой» ввод; ImGui (наш модуль) продолжает видеть настоящий. Если меню перестало рисоваться (ошибка
// отрисовки, потеря окна), блокировка снимается сама: игра не остаётся без ввода с пустым экраном.
// Отпускания клавиш и кнопок, которые игра видела нажатыми до открытия меню, ей отдаются (сообщения окна, сырой
// ввод, буфер DirectInput): такая клавиша не «залипает». Нажатия, сделанные при открытом меню, и их отпускания
// игра не получает, после закрытия меню они не повторяются.
//
// Хуки создаются один раз (DLL закреплена, трамплины MinHook не освобождаются, MH_RemoveHook и MH_Uninitialize не
// вызываются) и только включаются/выключаются: при End — MH_DisableHook, при повторном включении — снова Enable.
// Поток, который уже внутри обработчика, после выключения просто доходит до конца: код и трамплины остаются валидными.
// Когда меню закрыто, обработчик стоит одну проверку UiVisible() (атомарное чтение); только GetDeviceData ещё
// просматривает полученные игрой события (какие клавиши и кнопки DirectInput она видит нажатыми).
#include "overlay.h"

#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>
#include <xinput.h>
#include <intrin.h>

#include "MinHook.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <utility>

#pragma intrinsic(_ReturnAddress)

namespace fc::overlay {
namespace {

std::atomic<bool> g_armed{false};   // хуки включены и обрабатывают вызовы (иначе — прозрачный проход)

// Диапазоны образов, вызовы из которых не блокируются: наша DLL (ImGui Win32 опрашивает GetKeyState и т.п.)
// и user32.dll (её внутренние вызовы собственных экспортов). Пишутся до включения первого хука.
uintptr_t g_selfBegin = 0, g_selfEnd = 0;
uintptr_t g_userBegin = 0, g_userEnd = 0;

void ImageRange(HMODULE module, uintptr_t& begin, uintptr_t& end)
{
    if (!module) return;
    const auto base = reinterpret_cast<const BYTE*>(module);
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    begin = reinterpret_cast<uintptr_t>(base);
    end = begin + nt->OptionalHeader.SizeOfImage;
}

// Последний кадр с меню (GetTickCount64): DrawFrame и открытие меню. Меню, которое дольше kLiveMs не рисуется,
// ввод не блокирует.
std::atomic<ULONGLONG> g_lastDraw{0};
constexpr ULONGLONG kLiveMs = 500;

bool MenuLive()
{
    return UiVisible() && GetTickCount64() - g_lastDraw.load(std::memory_order_relaxed) < kLiveMs &&
           InputWindowActive();
}

bool Blocking()
{
    return UiVisible() && g_armed.load(std::memory_order_relaxed) && !g_unloading.load(std::memory_order_relaxed) &&
           MenuLive();
}

bool Internal(const void* returnAddress)
{
    const auto a = reinterpret_cast<uintptr_t>(returnAddress);
    return (a >= g_selfBegin && a < g_selfEnd) || (a >= g_userBegin && a < g_userEnd);
}

bool BlockFor(const void* returnAddress) { return Blocking() && !Internal(returnAddress); }

// ---- Клавиши, зажатые в момент открытия меню ------------------------------------------------------
// Только их отпускания игра получает при открытом меню (иначе они «залипли» бы). Отпускания клавиш, нажатых уже
// в меню (ввод чисел, Enter, Esc), игре не отдаются: она не видела нажатия и могла бы сработать на отпускание.
// Отдельно для сообщений окна (WM_KEYUP, WM_LBUTTONUP...) и для сырого ввода: первое отданное игре отпускание
// снимает бит своего пути, и следующие нажатия этой клавиши в меню уже не дают отпусканий.
using HeldSet = std::atomic<uint64_t>[4];   // 256 бит по виртуальным кодам
HeldSet g_heldMessage;
HeldSet g_heldRaw;

uint64_t Bit(UINT vk) { return uint64_t{1} << (vk % 64); }

bool TestHeld(const HeldSet& set, UINT vk)
{
    return vk > 0 && vk < 256 && (set[vk / 64].load(std::memory_order_relaxed) & Bit(vk)) != 0;
}

bool TakeHeld(HeldSet& set, UINT vk)
{
    return vk > 0 && vk < 256 && (set[vk / 64].fetch_and(~Bit(vk), std::memory_order_relaxed) & Bit(vk)) != 0;
}

bool RawHeld(UINT vk, bool take) { return take ? TakeHeld(g_heldRaw, vk) : TestHeld(g_heldRaw, vk); }

// DirectInput: что игра видела нажатым по своему буферу GetDeviceData, отдельно для каждого устройства
// (клавиатура — по DIK, dwOfs 0..255; мышь — кнопки DIMOFS_BUTTON0..7, биты 0..7). Пока меню закрыто, биты
// обновляются по событиям, которые игра получила; при открытом меню игре отдаётся только отпускание с
// установленным битом (бит снимается), остальное выбрасывается.
using SeenSet = std::atomic<uint64_t>[4];

void SeenUpdate(SeenSet& set, DWORD index, bool pressed)
{
    if (index >= 256) return;
    const uint64_t bit = uint64_t{1} << (index % 64);
    if (pressed) set[index / 64].fetch_or(bit, std::memory_order_relaxed);
    else set[index / 64].fetch_and(~bit, std::memory_order_relaxed);
}

bool SeenRelease(SeenSet& set, DWORD index, bool take)
{
    if (index >= 256) return false;
    const uint64_t bit = uint64_t{1} << (index % 64);
    const uint64_t was = take ? set[index / 64].fetch_and(~bit, std::memory_order_relaxed)
                              : set[index / 64].load(std::memory_order_relaxed);
    return (was & bit) != 0;
}

void SeenClear(SeenSet& set)
{
    for (auto& word : set) word.store(0, std::memory_order_relaxed);
}

// Запись занимается устройством навсегда (до следующего включения оверлея); устройства сверх таблицы делят
// последнюю запись. Если по тому же адресу оказалось устройство другого типа (старое освобождено), биты сбрасываются.
struct DiSeen {
    std::atomic<void*> device{nullptr};
    std::atomic<BYTE> type{0};
    SeenSet bits;
};
constexpr int kSeenDevices = 8;
DiSeen g_seen[kSeenDevices + 1];

DiSeen& SeenFor(void* device, BYTE type)
{
    for (int i = 0; i < kSeenDevices; ++i) {
        DiSeen& s = g_seen[i];
        void* owner = s.device.load(std::memory_order_acquire);
        if (!owner && s.device.compare_exchange_strong(owner, device, std::memory_order_acq_rel)) owner = device;
        if (owner != device) continue;
        if (s.type.exchange(type, std::memory_order_relaxed) != type) SeenClear(s.bits);
        return s;
    }
    return g_seen[kSeenDevices];
}

void SeenReset()
{
    for (DiSeen& s : g_seen) {
        SeenClear(s.bits);
        s.type.store(0, std::memory_order_relaxed);
        s.device.store(nullptr, std::memory_order_release);
    }
}

// ---- Ограничение курсора --------------------------------------------------------------------------
// Пока меню открыто, ClipCursor игры не применяется, а при открытии меню ограничение снимается (input.cpp).
// Последнее ограничение игры (действовавшее при открытии или запрошенное в меню) возвращается при закрытии меню,
// если игра его не сняла сама и её окно на переднем плане.
SRWLOCK g_clipLock = SRWLOCK_INIT;
bool g_clipPending = false;
RECT g_clipRect = {};

void SetPendingClip(const RECT* rect)
{
    AcquireSRWLockExclusive(&g_clipLock);
    g_clipPending = rect != nullptr;
    if (rect) g_clipRect = *rect;
    ReleaseSRWLockExclusive(&g_clipLock);
}

std::atomic<bool> g_menuWasVisible{false};   // для InputBlockFrame: переход «открыто -> закрыто»

// ---- Сырой ввод -------------------------------------------------------------------------------------
constexpr USHORT kMouseUps = RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_UP |
                             RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_UP;
constexpr size_t kRawHeader = sizeof(RAWINPUTHEADER);
constexpr uintptr_t kRawAlign = sizeof(unsigned long long);

// Отпускания кнопок мыши, которые игре отдаются (кнопка была зажата при открытии меню).
// take: событие уходит игре (хук), иначе только проверка (WndProc решает, отдавать ли WM_INPUT).
USHORT KeptMouseUps(USHORT flags, bool take)
{
    struct Map {
        USHORT flag;
        UINT vk;
    };
    static constexpr Map map[] = {{RI_MOUSE_LEFT_BUTTON_UP, VK_LBUTTON}, {RI_MOUSE_RIGHT_BUTTON_UP, VK_RBUTTON},
                                  {RI_MOUSE_MIDDLE_BUTTON_UP, VK_MBUTTON}, {RI_MOUSE_BUTTON_4_UP, VK_XBUTTON1},
                                  {RI_MOUSE_BUTTON_5_UP, VK_XBUTTON2}};
    USHORT kept = 0;
    for (const Map& m : map)
        if ((flags & m.flag) && RawHeld(m.vk, take)) kept = static_cast<USHORT>(kept | m.flag);
    return kept;
}

bool KeptKeyUp(const RAWKEYBOARD& k, bool take) { return (k.Flags & RI_KEY_BREAK) && RawHeld(k.VKey, take); }

// Мышь: без движения, колеса и нажатий; остаются только отпускания кнопок, зажатых до открытия меню.
// Клавиатура: всё, кроме таких же отпусканий, превращается в «пустое» отпускание (VKey 0xFF, MakeCode переполнения).
// HID (геймпады) не трогаем: «нулевой» отчёт HID — это отклонённые оси.
void NeutraliseRaw(RAWINPUT* ri, size_t size)
{
    if (size < kRawHeader) return;
    if (ri->header.dwType == RIM_TYPEMOUSE && size >= kRawHeader + sizeof(RAWMOUSE)) {
        RAWMOUSE& m = ri->data.mouse;
        m.usFlags = MOUSE_MOVE_RELATIVE;
        m.lLastX = 0;
        m.lLastY = 0;
        m.usButtonFlags = KeptMouseUps(m.usButtonFlags, true);
        m.usButtonData = 0;
        m.ulRawButtons = 0;
    } else if (ri->header.dwType == RIM_TYPEKEYBOARD && size >= kRawHeader + sizeof(RAWKEYBOARD)) {
        RAWKEYBOARD& k = ri->data.keyboard;
        if (!KeptKeyUp(k, true)) {
            k.MakeCode = KEYBOARD_OVERRUN_MAKE_CODE;
            k.Flags = RI_KEY_BREAK;
            k.VKey = 0xFF;
            k.Message = WM_KEYUP;
        }
    }
}

// Буфер GetRawInputBuffer: count записей, каждая выровнена как NEXTRAWINPUTBLOCK (x64: по 8 байт).
// Выход за пределы буфера или испорченный dwSize — обход прекращается.
void NeutraliseBuffer(RAWINPUT* data, size_t capacity, UINT count)
{
    const auto begin = reinterpret_cast<uintptr_t>(data);
    const uintptr_t end = begin + capacity;
    uintptr_t p = begin;
    for (UINT i = 0; i < count; ++i) {
        if (p < begin || end - p < kRawHeader) break;
        auto* ri = reinterpret_cast<RAWINPUT*>(p);
        const DWORD size = ri->header.dwSize;
        if (size < kRawHeader || size > end - p) break;
        NeutraliseRaw(ri, size);
        // NEXTRAWINPUTBLOCK (x64 и WOW64): адрес следующей записи выровнен на 8 байт.
        p = (p + size + kRawAlign - 1) & ~(kRawAlign - 1);
    }
}

// ---- user32 ---------------------------------------------------------------------------------------
using GetAsyncKeyStateFn = SHORT(WINAPI*)(int);
using GetKeyStateFn = SHORT(WINAPI*)(int);
using GetKeyboardStateFn = BOOL(WINAPI*)(PBYTE);
using GetRawInputDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using GetRawInputBufferFn = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using SetCursorPosFn = BOOL(WINAPI*)(int, int);
using ClipCursorFn = BOOL(WINAPI*)(const RECT*);

GetAsyncKeyStateFn g_origGetAsyncKeyState = nullptr;
GetKeyStateFn g_origGetKeyState = nullptr;
GetKeyboardStateFn g_origGetKeyboardState = nullptr;
GetRawInputDataFn g_origGetRawInputData = nullptr;
GetRawInputBufferFn g_origGetRawInputBuffer = nullptr;
SetCursorPosFn g_origSetCursorPos = nullptr;
ClipCursorFn g_origClipCursor = nullptr;

// Оригинал вызывается всегда: GetAsyncKeyState сбрасывает бит «нажата с прошлого вызова», и после закрытия меню
// игра не увидит нажатий, сделанных при открытом меню.
SHORT WINAPI HookGetAsyncKeyState(int key)
{
    void* ret = _ReturnAddress();
    const SHORT state = g_origGetAsyncKeyState(key);
    return BlockFor(ret) ? SHORT{0} : state;
}

SHORT WINAPI HookGetKeyState(int key)
{
    void* ret = _ReturnAddress();
    const SHORT state = g_origGetKeyState(key);
    return BlockFor(ret) ? SHORT{0} : state;
}

BOOL WINAPI HookGetKeyboardState(PBYTE keys)
{
    void* ret = _ReturnAddress();
    const BOOL ok = g_origGetKeyboardState(keys);
    if (ok && keys && BlockFor(ret)) std::memset(keys, 0, 256);
    return ok;
}

UINT WINAPI HookGetRawInputData(HRAWINPUT input, UINT command, LPVOID data, PUINT size, UINT headerSize)
{
    void* ret = _ReturnAddress();
    const UINT got = g_origGetRawInputData(input, command, data, size, headerSize);
    if (data && command == RID_INPUT && got != static_cast<UINT>(-1) && got >= kRawHeader && BlockFor(ret))
        NeutraliseRaw(static_cast<RAWINPUT*>(data), got);
    return got;
}

UINT WINAPI HookGetRawInputBuffer(PRAWINPUT data, PUINT size, UINT headerSize)
{
    void* ret = _ReturnAddress();
    const size_t capacity = data && size ? *size : 0;   // на входе *size — размер буфера
    const UINT count = g_origGetRawInputBuffer(data, size, headerSize);
    if (data && capacity && count != 0 && count != static_cast<UINT>(-1) && BlockFor(ret))
        NeutraliseBuffer(data, capacity, count);
    return count;
}

BOOL WINAPI HookSetCursorPos(int x, int y)
{
    void* ret = _ReturnAddress();
    if (BlockFor(ret)) return TRUE;   // игра не тянет курсор в центр, пока им пользуется меню
    return g_origSetCursorPos(x, y);
}

BOOL WINAPI HookClipCursor(const RECT* rect)
{
    void* ret = _ReturnAddress();
    if (BlockFor(ret)) {
        SetPendingClip(rect);      // вернётся при закрытии меню; nullptr — игра сняла ограничение сама
        if (rect) return TRUE;     // снять ограничение (nullptr) можно всегда
    }
    return g_origClipCursor(rect);
}

void RestoreClip()
{
    AcquireSRWLockExclusive(&g_clipLock);
    const bool pending = g_clipPending;
    const RECT rect = g_clipRect;
    g_clipPending = false;
    ReleaseSRWLockExclusive(&g_clipLock);
    if (!pending) return;
    // Окно игры не на переднем плане (пользователь переключился): курсор в чужом окне не запираем, игра
    // ограничит его сама при активации.
    const HWND window = InputActiveWindow();
    if (!window || GetForegroundWindow() != window) return;
    ClipCursor(&rect);   // вызов из нашей DLL хук пропускает к оригиналу
}

// ---- DirectInput8 ---------------------------------------------------------------------------------
using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, REFGUID, IUnknown**, IUnknown*);
using GetCapabilitiesFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, DIDEVCAPS*);
using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, DWORD, void*);
using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, DWORD, void*, DWORD*, DWORD);

// Свои GUID: без dinput8.lib / dxguid.lib.
constexpr GUID kIidDirectInput8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kIidDirectInput8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kGuidSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

constexpr int kVtGetCapabilities = 3;
constexpr int kVtCreateDevice = 3;     // IDirectInput8::CreateDevice
constexpr int kVtGetDeviceState = 9;
constexpr int kVtGetDeviceData = 10;

void* VtableEntry(IUnknown* object, int index) { return (*reinterpret_cast<void***>(object))[index]; }

// Тип устройства (DI8DEVTYPE_*) по указателю интерфейса. Кэш — чтобы не звать GetCapabilities на каждый опрос.
// Указатель может достаться новому устройству (игра освободила клавиатуру и создала джойстик по тому же адресу),
// поэтому запись живёт не дольше kTypeTtlMs и сбрасывается при каждом открытии меню.
struct DeviceType {
    void* device = nullptr;
    BYTE type = 0;
    ULONGLONG checked = 0;
};
constexpr int kTypeCache = 16;
constexpr ULONGLONG kTypeTtlMs = 1000;
SRWLOCK g_typeLock = SRWLOCK_INIT;
DeviceType g_types[kTypeCache];
int g_typeNext = 0;

void ClearDeviceTypes()
{
    AcquireSRWLockExclusive(&g_typeLock);
    for (DeviceType& t : g_types) t = DeviceType{};
    g_typeNext = 0;
    ReleaseSRWLockExclusive(&g_typeLock);
}

BYTE DeviceTypeOf(IUnknown* device, DWORD stateSize)
{
    const ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_typeLock);
    for (const DeviceType& t : g_types)
        if (t.device == device && now - t.checked < kTypeTtlMs) {
            const BYTE type = t.type;
            ReleaseSRWLockShared(&g_typeLock);
            return type;
        }
    ReleaseSRWLockShared(&g_typeLock);

    DIDEVCAPS caps = {};
    caps.dwSize = sizeof(caps);
    const auto getCaps = reinterpret_cast<GetCapabilitiesFn>(VtableEntry(device, kVtGetCapabilities));
    if (FAILED(getCaps(device, &caps))) {   // по размеру формата данных, без кэша
        if (stateSize == 256) return DI8DEVTYPE_KEYBOARD;
        if (stateSize == sizeof(DIMOUSESTATE) || stateSize == sizeof(DIMOUSESTATE2)) return DI8DEVTYPE_MOUSE;
        return 0;
    }
    const BYTE type = static_cast<BYTE>(GET_DIDEVICE_TYPE(caps.dwDevType));
    AcquireSRWLockExclusive(&g_typeLock);
    DeviceType* slot = nullptr;
    for (DeviceType& t : g_types)
        if (t.device == device) slot = &t;   // устаревшая запись того же указателя обновляется на месте
    if (!slot) {
        slot = &g_types[g_typeNext];
        g_typeNext = (g_typeNext + 1) % kTypeCache;
    }
    *slot = DeviceType{device, type, now};
    ReleaseSRWLockExclusive(&g_typeLock);
    return type;
}

bool KeyboardOrMouse(BYTE type) { return type == DI8DEVTYPE_KEYBOARD || type == DI8DEVTYPE_MOUSE; }

// Клавиатура и мышь — нули (все клавиши отпущены, движения нет). Джойстики DirectInput не трогаем: «нулевое»
// состояние для них — это отклонённые до упора оси, то есть ложный ввод.
void BlockState(IUnknown* device, DWORD size, void* out, HRESULT hr)
{
    if (!out || size == 0) return;
    if (FAILED(hr) && hr != DIERR_INPUTLOST && hr != DIERR_NOTACQUIRED) return;
    if (KeyboardOrMouse(DeviceTypeOf(device, size))) std::memset(out, 0, size);
}

// Событие буфера (DIDEVICEOBJECTDATA и DIDEVICEOBJECTDATA_DX3 начинаются одинаково: dwOfs, dwData).
struct DiEvent {
    bool tracked = false;   // клавиша или кнопка мыши (не движение и не колесо)
    DWORD index = 0;
    bool pressed = false;
};

DiEvent ReadEvent(BYTE type, const BYTE* e)
{
    DWORD offset = 0, value = 0;
    std::memcpy(&offset, e, sizeof(offset));
    std::memcpy(&value, e + sizeof(DWORD), sizeof(value));
    DiEvent ev;
    ev.pressed = (value & 0x80) != 0;
    if (type == DI8DEVTYPE_KEYBOARD && offset < 256) {
        ev.tracked = true;
        ev.index = offset;
    } else if (type == DI8DEVTYPE_MOUSE && offset >= DIMOFS_BUTTON0 && offset <= DIMOFS_BUTTON7) {
        ev.tracked = true;
        ev.index = offset - DIMOFS_BUTTON0;
    }
    return ev;
}

constexpr DWORD kMinEventSize = 2 * sizeof(DWORD);

// Меню закрыто: запомнить, какие клавиши и кнопки игра по своему буферу видит нажатыми.
void RecordData(IUnknown* device, DWORD objectSize, const void* events, const DWORD* inOut, HRESULT hr)
{
    if (FAILED(hr) || !events || !inOut || *inOut == 0 || objectSize < kMinEventSize) return;
    const BYTE type = DeviceTypeOf(device, 0);
    if (!KeyboardOrMouse(type)) return;
    DiSeen& seen = SeenFor(device, type);
    const auto* base = static_cast<const BYTE*>(events);
    for (DWORD i = 0; i < *inOut; ++i) {
        const DiEvent ev = ReadEvent(type, base + static_cast<size_t>(i) * objectSize);
        if (ev.tracked) SeenUpdate(seen.bits, ev.index, ev.pressed);
    }
}

// Меню открыто: в буфере остаются только отпускания того, что игра видела нажатым до открытия меню (каждое —
// один раз; при DIGDD_PEEK бит не снимается: те же события придут и при настоящем чтении). Остальное выбрасывается.
// Запрос без буфера (rgdod == nullptr: число событий или сброс) сообщает 0.
void BlockData(IUnknown* device, DWORD objectSize, void* events, DWORD* inOut, HRESULT hr, DWORD flags)
{
    if (!inOut || FAILED(hr)) return;
    const BYTE type = DeviceTypeOf(device, 0);
    if (!KeyboardOrMouse(type)) return;
    if (!events || objectSize < kMinEventSize) {
        *inOut = 0;
        return;
    }
    const bool take = (flags & DIGDD_PEEK) == 0;
    DiSeen& seen = SeenFor(device, type);
    auto* base = static_cast<BYTE*>(events);
    DWORD kept = 0;
    for (DWORD i = 0; i < *inOut; ++i) {
        BYTE* e = base + static_cast<size_t>(i) * objectSize;
        const DiEvent ev = ReadEvent(type, e);
        if (!ev.tracked || ev.pressed || !SeenRelease(seen.bits, ev.index, take)) continue;
        if (kept != i) std::memmove(base + static_cast<size_t>(kept) * objectSize, e, objectSize);
        ++kept;
    }
    *inOut = kept;
}

// A- и W-интерфейсы (и клавиатура с мышью) могут иметь разные адреса методов: на каждый адрес — свой обработчик
// со своим трамплином.
template <int N> struct DiHook {
    static inline GetDeviceStateFn state = nullptr;
    static inline GetDeviceDataFn data = nullptr;

    static HRESULT STDMETHODCALLTYPE GetDeviceState(IUnknown* self, DWORD size, void* out)
    {
        void* ret = _ReturnAddress();
        const HRESULT hr = state(self, size, out);
        if (BlockFor(ret)) BlockState(self, size, out, hr);
        return hr;
    }
    static HRESULT STDMETHODCALLTYPE GetDeviceData(IUnknown* self, DWORD objectSize, void* events, DWORD* inOut, DWORD flags)
    {
        void* ret = _ReturnAddress();
        const HRESULT hr = data(self, objectSize, events, inOut, flags);
        if (Internal(ret)) return hr;
        if (Blocking()) BlockData(self, objectSize, events, inOut, hr, flags);
        else if (g_armed.load(std::memory_order_relaxed)) RecordData(self, objectSize, events, inOut, hr);
        return hr;
    }
};

// ---- XInput ---------------------------------------------------------------------------------------
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputGetKeystrokeFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_KEYSTROKE*);
constexpr int kMaxKeystrokeDrain = 64;

template <int N> struct XHook {
    static inline XInputGetStateFn state = nullptr;
    static inline XInputGetKeystrokeFn keystroke = nullptr;

    // Номер пакета сохраняется, кнопки/стики/курки — нули. Подходит и для XInputGetStateEx (#100): начало структуры то же.
    static DWORD WINAPI GetState(DWORD user, XINPUT_STATE* out)
    {
        void* ret = _ReturnAddress();
        const DWORD result = state(user, out);
        if (result == ERROR_SUCCESS && out && BlockFor(ret)) std::memset(&out->Gamepad, 0, sizeof(out->Gamepad));
        return result;
    }
    // Очередь нажатий вычерпывается, чтобы после закрытия меню она не «проигралась» игре.
    static DWORD WINAPI GetKeystroke(DWORD user, DWORD reserved, XINPUT_KEYSTROKE* out)
    {
        void* ret = _ReturnAddress();
        if (!BlockFor(ret)) return keystroke(user, reserved, out);
        DWORD result = keystroke(user, reserved, out);
        for (int i = 0; result == ERROR_SUCCESS && i < kMaxKeystrokeDrain; ++i) result = keystroke(user, reserved, out);
        if (result != ERROR_SUCCESS && result != ERROR_EMPTY) return result;
        if (out) std::memset(out, 0, sizeof(*out));
        return ERROR_EMPTY;
    }
};

// ---- Пулы обработчиков ----------------------------------------------------------------------------
struct Slot {
    void* detour;
    void** original;
};

template <class Make, size_t... I> constexpr auto MakeSlots(Make make, std::index_sequence<I...>)
{
    return std::array<Slot, sizeof...(I)>{make(std::integral_constant<int, static_cast<int>(I)>{})...};
}

constexpr int kDiSlots = 4;     // клавиатура/мышь × A/W
constexpr int kXStateSlots = 8; // XInputGetState в 5 версиях + XInputGetStateEx в 1_3 и 1_4
constexpr int kXKeySlots = 4;

const auto kDiStateSlots = MakeSlots([](auto i) {
    return Slot{reinterpret_cast<void*>(&DiHook<decltype(i)::value>::GetDeviceState),
                reinterpret_cast<void**>(&DiHook<decltype(i)::value>::state)};
}, std::make_index_sequence<kDiSlots>{});
const auto kDiDataSlots = MakeSlots([](auto i) {
    return Slot{reinterpret_cast<void*>(&DiHook<decltype(i)::value>::GetDeviceData),
                reinterpret_cast<void**>(&DiHook<decltype(i)::value>::data)};
}, std::make_index_sequence<kDiSlots>{});
const auto kXStateSlotsArr = MakeSlots([](auto i) {
    return Slot{reinterpret_cast<void*>(&XHook<decltype(i)::value>::GetState),
                reinterpret_cast<void**>(&XHook<decltype(i)::value>::state)};
}, std::make_index_sequence<kXStateSlots>{});
const auto kXKeySlotsArr = MakeSlots([](auto i) {
    return Slot{reinterpret_cast<void*>(&XHook<decltype(i)::value>::GetKeystroke),
                reinterpret_cast<void**>(&XHook<decltype(i)::value>::keystroke)};
}, std::make_index_sequence<kXKeySlots>{});

struct Pool {
    const Slot* slots;
    int size;
    int used = 0;
};
Pool g_diStatePool{kDiStateSlots.data(), kDiSlots};
Pool g_diDataPool{kDiDataSlots.data(), kDiSlots};
Pool g_xStatePool{kXStateSlotsArr.data(), kXStateSlots};
Pool g_xKeyPool{kXKeySlotsArr.data(), kXKeySlots};

// ---- Реестр хуков (только поток InitThread) -------------------------------------------------------
constexpr int kMaxHooks = 32;
constexpr size_t kSnapshot = 8;   // первые байты перехваченной функции сразу после включения
// Хук, который не включился kMaxEnableAttempts раз подряд (например, VirtualProtect запрещён), больше не
// включается до следующего включения оверлея: каждая попытка останавливает все потоки игры.
constexpr int kMaxEnableAttempts = 2;
struct Hook {
    char name[64] = {};
    void* target = nullptr;
    bool enabled = false;
    int failures = 0;
    BYTE patched[kSnapshot] = {};
};
Hook g_hooks[kMaxHooks];
int g_hookCount = 0;
bool g_minhook = false;
bool g_loggedMinhookError = false;

bool Known(const void* target)
{
    for (int i = 0; i < g_hookCount; ++i)
        if (g_hooks[i].target == target) return true;
    return false;
}

bool Create(const char* name, void* target, void* detour, void** original)
{
    if (g_hookCount >= kMaxHooks) {
        Log("Блокировка ввода: таблица хуков заполнена — %s не перехватывается", name);
        return false;
    }
    const MH_STATUS s = MH_CreateHook(target, detour, original);
    if (s != MH_OK) {
        Log("Блокировка ввода: %s %p не перехвачен: %s", name, target, MH_StatusToString(s));
        return false;
    }
    Hook& h = g_hooks[g_hookCount++];
    snprintf(h.name, sizeof(h.name), "%s", name);
    h.target = target;
    return true;
}

// Повторный адрес (A/W или клавиатура/мышь с общей реализацией) пропускается: хук на нём уже есть.
void CreateFromPool(const char* name, void* target, Pool& pool)
{
    if (!target || Known(target)) return;
    if (pool.used >= pool.size) {
        Log("Блокировка ввода: нет свободного обработчика для %s %p", name, target);
        return;
    }
    const Slot& slot = pool.slots[pool.used];
    if (Create(name, target, slot.detour, slot.original)) ++pool.used;
}

template <class Fn> void CreateSingle(const char* name, void* target, Fn detour, Fn* original)
{
    if (!target || Known(target)) return;
    Create(name, target, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(original));
}

void* Proc(HMODULE module, const char* name) { return reinterpret_cast<void*>(GetProcAddress(module, name)); }

// Модуль, в котором стоит хук, не должен выгрузиться (MH_DisableHook пишет в его код).
void PinModule(HMODULE module)
{
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(module), &pinned);
}

bool g_user32Done = false;
bool g_dinputDone = false;
struct XModule {
    const wchar_t* file;
    const char* name;
    bool ex;          // есть XInputGetStateEx (#100)
    bool done = false;
};
XModule g_xinput[] = {
    {L"xinput1_4.dll", "xinput1_4", true},
    {L"xinput1_3.dll", "xinput1_3", true},
    {L"xinput9_1_0.dll", "xinput9_1_0", false},
    {L"xinput1_2.dll", "xinput1_2", false},
    {L"xinput1_1.dll", "xinput1_1", false},
};

void ScanUser32()
{
    if (g_user32Done) return;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    g_user32Done = true;
    CreateSingle("GetAsyncKeyState", Proc(user32, "GetAsyncKeyState"), &HookGetAsyncKeyState, &g_origGetAsyncKeyState);
    CreateSingle("GetKeyState", Proc(user32, "GetKeyState"), &HookGetKeyState, &g_origGetKeyState);
    CreateSingle("GetKeyboardState", Proc(user32, "GetKeyboardState"), &HookGetKeyboardState, &g_origGetKeyboardState);
    CreateSingle("GetRawInputData", Proc(user32, "GetRawInputData"), &HookGetRawInputData, &g_origGetRawInputData);
    CreateSingle("GetRawInputBuffer", Proc(user32, "GetRawInputBuffer"), &HookGetRawInputBuffer, &g_origGetRawInputBuffer);
    CreateSingle("SetCursorPos", Proc(user32, "SetCursorPos"), &HookSetCursorPos, &g_origSetCursorPos);
    CreateSingle("ClipCursor", Proc(user32, "ClipCursor"), &HookClipCursor, &g_origClipCursor);
}

// Адреса GetDeviceState/GetDeviceData — с временных устройств (клавиатура и мышь, интерфейсы A и W).
// Устройства не захватываются (Acquire не вызывается) и сразу освобождаются.
void ScanDirectInput()
{
    if (g_dinputDone) return;
    HMODULE dinput = GetModuleHandleW(L"dinput8.dll");
    if (!dinput) return;   // игра DirectInput не загрузила (ещё или вообще) — проверим позже
    g_dinputDone = true;
    PinModule(dinput);
    const auto create = reinterpret_cast<DirectInput8CreateFn>(GetProcAddress(dinput, "DirectInput8Create"));
    if (!create) {
        Log("Блокировка ввода: в dinput8.dll нет DirectInput8Create — DirectInput не перехватывается");
        return;
    }
    struct Variant {
        const GUID* iid;
        const char* suffix;
    };
    const Variant variants[] = {{&kIidDirectInput8W, "W"}, {&kIidDirectInput8A, "A"}};
    const GUID* devices[] = {&kGuidSysKeyboard, &kGuidSysMouse};
    for (const Variant& v : variants) {
        IUnknown* input = nullptr;
        HRESULT hr = create(g_module, DIRECTINPUT_VERSION, *v.iid, reinterpret_cast<void**>(&input), nullptr);
        if (FAILED(hr) || !input) {
            Log("Блокировка ввода: DirectInput8Create (%s) -> 0x%08lX", v.suffix, static_cast<unsigned long>(hr));
            continue;
        }
        const auto createDevice = reinterpret_cast<CreateDeviceFn>(VtableEntry(input, kVtCreateDevice));
        for (const GUID* guid : devices) {
            IUnknown* device = nullptr;
            hr = createDevice(input, *guid, &device, nullptr);
            if (FAILED(hr) || !device) {
                Log("Блокировка ввода: CreateDevice(%s, %s) -> 0x%08lX", v.suffix,
                    guid == &kGuidSysKeyboard ? "клавиатура" : "мышь", static_cast<unsigned long>(hr));
                continue;
            }
            char name[64];
            snprintf(name, sizeof(name), "IDirectInputDevice8%s::GetDeviceState", v.suffix);
            CreateFromPool(name, VtableEntry(device, kVtGetDeviceState), g_diStatePool);
            snprintf(name, sizeof(name), "IDirectInputDevice8%s::GetDeviceData", v.suffix);
            CreateFromPool(name, VtableEntry(device, kVtGetDeviceData), g_diDataPool);
            device->Release();
        }
        input->Release();
    }
}

void ScanXInput()
{
    for (XModule& x : g_xinput) {
        if (x.done) continue;
        HMODULE module = GetModuleHandleW(x.file);
        if (!module) continue;
        x.done = true;
        PinModule(module);
        char name[64];
        snprintf(name, sizeof(name), "%s!XInputGetState", x.name);
        CreateFromPool(name, Proc(module, "XInputGetState"), g_xStatePool);
        if (x.ex) {
            snprintf(name, sizeof(name), "%s!XInputGetStateEx(#100)", x.name);
            CreateFromPool(name, reinterpret_cast<void*>(GetProcAddress(module, MAKEINTRESOURCEA(100))), g_xStatePool);
        }
        snprintf(name, sizeof(name), "%s!XInputGetKeystroke", x.name);
        CreateFromPool(name, Proc(module, "XInputGetKeystroke"), g_xKeyPool);
    }
}

void Snapshot(Hook& h) { std::memcpy(h.patched, h.target, kSnapshot); }

// Включает все созданные, но выключенные хуки. Возвращает число включённых сейчас.
void EnableFailed(Hook& h, MH_STATUS status)
{
    MH_QueueDisableHook(h.target);   // снять отметку очереди: следующий MH_ApplyQueued его не трогает
    ++h.failures;
    Log("Блокировка ввода: хук %s %p не включён: %s%s", h.name, h.target, MH_StatusToString(status),
        h.failures >= kMaxEnableAttempts ? " — больше не пытаемся до следующего включения оверлея" : "");
}

int EnablePending()
{
    bool queued[kMaxHooks] = {};
    int count = 0;
    for (int i = 0; i < g_hookCount; ++i) {
        Hook& h = g_hooks[i];
        if (h.enabled || h.failures >= kMaxEnableAttempts) continue;
        const MH_STATUS q = MH_QueueEnableHook(h.target);
        if (q == MH_OK) {
            queued[i] = true;
            ++count;
        } else {
            EnableFailed(h, q);
        }
    }
    if (count == 0) return 0;
    int enabled = 0;
    const MH_STATUS s = MH_ApplyQueued();   // один «стоп-кадр» потоков на все хуки
    for (int i = 0; i < g_hookCount; ++i) {
        if (!queued[i]) continue;
        Hook& h = g_hooks[i];
        MH_STATUS one = s;
        if (s != MH_OK) one = MH_EnableHook(h.target);   // по одному, чтобы знать, какой не включился
        if (one == MH_OK || one == MH_ERROR_ENABLED) {
            h.enabled = true;
            h.failures = 0;
            Snapshot(h);
            ++enabled;
            Log("Блокировка ввода: хук %s %p включён", h.name, h.target);
        } else {
            EnableFailed(h, one);
        }
    }
    return enabled;
}

} // namespace

void InputBlockEnable()
{
    if (!g_selfEnd) {
        ImageRange(g_module, g_selfBegin, g_selfEnd);
        ImageRange(GetModuleHandleW(L"user32.dll"), g_userBegin, g_userEnd);
    }
    if (!g_minhook) {
        const MH_STATUS s = MH_Initialize();
        g_minhook = s == MH_OK || s == MH_ERROR_ALREADY_INITIALIZED;
        if (!g_minhook) {
            if (!g_loggedMinhookError) {
                g_loggedMinhookError = true;
                Log("Блокировка ввода недоступна: MH_Initialize -> %s (игра получает ввод мимо WndProc)",
                    MH_StatusToString(s));
            }
            return;
        }
    }
    ScanUser32();
    ScanDirectInput();
    ScanXInput();
    const bool first = !g_armed.load();
    if (first) {
        // Новое включение: хуки, которые раньше не включились, пробуются снова; что игра видела нажатым в DirectInput,
        // пока хуки были сняты, неизвестно.
        for (int i = 0; i < g_hookCount; ++i) g_hooks[i].failures = 0;
        SeenReset();
    }
    const int enabled = EnablePending();
    g_armed = true;
    if (first || enabled > 0) {
        int live = 0;
        for (int i = 0; i < g_hookCount; ++i) live += g_hooks[i].enabled ? 1 : 0;
        // Адреса A/W и клавиатуры/мыши в DirectInput обычно совпадают: такие повторы не перехватываются второй раз.
        Log("Блокировка ввода включена: хуков %d (DirectInput8: %d, XInput: %d)%s", live,
            g_diStatePool.used + g_diDataPool.used, g_xStatePool.used + g_xKeyPool.used,
            g_dinputDone ? "" : "; dinput8.dll не загружен — проверяется каждые 2 с");
    }
}

void InputBlockDisable()
{
    g_armed = false;   // с этого момента все обработчики — прозрачный проход
    RestoreClip();     // End при открытом меню: игре возвращается её ограничение курсора
    bool queued[kMaxHooks] = {};
    int count = 0;
    for (int i = 0; i < g_hookCount; ++i) {
        Hook& h = g_hooks[i];
        if (!h.enabled) continue;
        if (std::memcmp(h.patched, h.target, kSnapshot) != 0) {
            // Поверх нашего перехода кто-то записал свой: восстановление байтов MinHook сломало бы чужой хук.
            Log("Блокировка ввода: начало %s %p изменено кем-то ещё — хук остаётся (прозрачный проход)", h.name, h.target);
            continue;
        }
        if (MH_QueueDisableHook(h.target) == MH_OK) {
            queued[i] = true;
            ++count;
        }
    }
    int disabled = 0;
    const MH_STATUS s = count > 0 ? MH_ApplyQueued() : MH_OK;
    for (int i = 0; i < g_hookCount; ++i) {
        if (!queued[i]) continue;
        Hook& h = g_hooks[i];
        const MH_STATUS one = s == MH_OK ? MH_OK : MH_DisableHook(h.target);   // по одному, если пакет не прошёл
        if (one == MH_OK || one == MH_ERROR_DISABLED) {
            h.enabled = false;
            ++disabled;
        } else {
            Log("Блокировка ввода: хук %s не выключен: %s (остаётся прозрачным проходом)", h.name, MH_StatusToString(one));
        }
    }
    Log("Блокировка ввода выключена: снято хуков %d", disabled);
}

void InputBlockMenuOpening()
{
    uint64_t bits[4] = {};
    for (UINT vk = 1; vk < 256; ++vk)   // наш модуль: хук GetAsyncKeyState отдаёт настоящее состояние
        if (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) bits[vk / 64] |= uint64_t{1} << (vk % 64);
    for (int i = 0; i < 4; ++i) g_heldRaw[i].store(bits[i], std::memory_order_relaxed);
    // WM_KEYDOWN самого Insert игре не передан (его съел обработчик меню): его WM_KEYUP ей тоже не нужен.
    // В сыром вводе и DirectInput нажатие Insert игра уже получила, там отпускание отдаётся.
    bits[VK_INSERT / 64] &= ~(uint64_t{1} << (VK_INSERT % 64));
    for (int i = 0; i < 4; ++i) g_heldMessage[i].store(bits[i], std::memory_order_relaxed);
    ClearDeviceTypes();   // типы устройств DirectInput спрашиваются заново в каждом сеансе меню

    // Ограничение курсора, которое снимет открытие меню, вернётся при закрытии. Без ограничения GetClipCursor
    // отдаёт весь виртуальный экран; ещё не возвращённое ограничение прошлого сеанса не затирается.
    RECT clip = {};
    const RECT screen = {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                         GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                         GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
    if (GetClipCursor(&clip) && !EqualRect(&clip, &screen)) SetPendingClip(&clip);

    g_lastDraw.store(GetTickCount64(), std::memory_order_relaxed);   // до первого кадра меню
}

void InputBlockMenuClosed() { RestoreClip(); }

void InputBlockMenuDrawn() { g_lastDraw.store(GetTickCount64(), std::memory_order_relaxed); }

void InputBlockFrame()
{
    const bool visible = UiVisible();
    // Меню закрыто не через Insert (крестик окна, ошибка отрисовки): ограничение курсора возвращается здесь.
    if (g_menuWasVisible.exchange(visible, std::memory_order_relaxed) && !visible) RestoreClip();
}

bool InputMenuLive() { return MenuLive(); }

bool InputTakeHeldRelease(UINT vk) { return TakeHeld(g_heldMessage, vk); }

bool InputRawHasRelease(LPARAM rawInput)
{
    RAWINPUT ri = {};
    UINT size = sizeof(ri);
    const UINT got = GetRawInputData(reinterpret_cast<HRAWINPUT>(rawInput), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER));
    if (got == static_cast<UINT>(-1) || got < kRawHeader) return false;   // в том числе HID больше RAWINPUT
    // Только проверка: бит снимет хук GetRawInputData, когда игра прочитает это событие.
    if (ri.header.dwType == RIM_TYPEKEYBOARD && got >= kRawHeader + sizeof(RAWKEYBOARD)) return KeptKeyUp(ri.data.keyboard, false);
    if (ri.header.dwType == RIM_TYPEMOUSE && got >= kRawHeader + sizeof(RAWMOUSE))
        return KeptMouseUps(ri.data.mouse.usButtonFlags, false) != 0;
    return false;
}

} // namespace fc::overlay
