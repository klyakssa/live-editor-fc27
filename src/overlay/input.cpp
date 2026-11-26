// Сабкласс WndProc игрового окна: горячие клавиши и перехват ввода, пока меню открыто.
//
// DLL после установки хуков закреплена в процессе (dllmain.cpp), поэтому наш WndProc может оставаться в
// цепочке окна сколько угодно: если кто-то сабклассировал окно поверх нас, вернуть прежний WndProc нельзя,
// и HookWndProc работает как прозрачный проход. Оригинальный WndProc хранится для каждого окна отдельно:
// после повторного включения или смены окна старая цепочка продолжает работать.
#include "overlay.h"

#include "imgui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace fc::overlay {
namespace {

struct Subclass {
    HWND hwnd = nullptr;
    WNDPROC original = nullptr;   // кому передаём сообщения окна hwnd
    bool inChain = false;         // HookWndProc стоит в цепочке окна (наш или чужой сабкласс поверх)
};

constexpr int kMaxWindows = 16;
SRWLOCK g_tableLock = SRWLOCK_INIT;  // g_windows: чтение — в WndProc, запись — Attach/Detach/WM_NCDESTROY
Subclass g_windows[kMaxWindows];
std::atomic<HWND> g_active{nullptr};   // окно, ввод которого сейчас обрабатывает оверлей
std::atomic<int> g_inWndProc{0};
constexpr DWORD kDetachWaitMs = 2000;
// Нажатия клавиш и кнопок мыши, переданные ImGui за сеанс меню (в лог при закрытии Insert; проверяет тест).
std::atomic<long> g_imguiKeys{0};
std::atomic<long> g_imguiButtons{0};

bool IsMouse(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }
bool IsKeyboard(UINT m) { return m >= WM_KEYFIRST && m <= WM_KEYLAST; }

// Виртуальный код физической кнопки для сообщения об отпускании кнопки мыши (иначе 0). Сообщения логические, а
// снимок зажатых кнопок (GetAsyncKeyState) физический: при SwapMouseButton левая и правая меняются местами.
UINT MouseUpButton(UINT m, WPARAM wp)
{
    const bool swapped = GetSystemMetrics(SM_SWAPBUTTON) != 0;
    switch (m) {
    case WM_LBUTTONUP: return swapped ? VK_RBUTTON : VK_LBUTTON;
    case WM_RBUTTONUP: return swapped ? VK_LBUTTON : VK_RBUTTON;
    case WM_MBUTTONUP: return VK_MBUTTON;
    case WM_XBUTTONUP: return GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
    default: return 0;
    }
}

LRESULT CALLBACK HookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// Вызывать под g_tableLock.
Subclass* Find(HWND hwnd)
{
    for (auto& s : g_windows)
        if (s.hwnd == hwnd) return &s;
    return nullptr;
}

WNDPROC OriginalFor(HWND hwnd)
{
    AcquireSRWLockShared(&g_tableLock);
    const Subclass* s = Find(hwnd);
    WNDPROC original = s ? s->original : nullptr;
    ReleaseSRWLockShared(&g_tableLock);
    return original;
}

// Окно уничтожается: запись больше не нужна (HWND может достаться новому окну).
void Forget(HWND hwnd)
{
    AcquireSRWLockExclusive(&g_tableLock);
    if (Subclass* s = Find(hwnd)) *s = Subclass{};
    ReleaseSRWLockExclusive(&g_tableLock);
    HWND expected = hwnd;
    g_active.compare_exchange_strong(expected, nullptr);
}

// Сброс состояния клавиш/мыши ImGui при открытии/закрытии меню: пока меню скрыто, события в ImGui не идут.
void ResetImGuiInput()
{
    std::lock_guard<std::mutex> lock(ImGuiMutex());
    if (!ImGui::GetCurrentContext() || g_unloading) return;
    ImGuiIO& io = ImGui::GetIO();
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
}

LRESULT Handle(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC original)
{
    if (g_unloading || hwnd != g_active.load()) return CallWindowProcW(original, hwnd, msg, wp, lp);

    const bool keyDown = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    const bool repeat = (lp & (1 << 30)) != 0;
    if (keyDown && !repeat && wp == VK_INSERT) {
        if (!UiVisible()) InputBlockMenuOpening();   // до UiToggle: блокировка начинается вместе с показом меню
        UiToggle();
        if (UiVisible()) {
            ClipCursor(nullptr);
            g_imguiKeys = 0;
            g_imguiButtons = 0;
        } else {
            InputBlockMenuClosed();
            Log("Меню закрыто: в ImGui передано нажатий клавиш %ld, кнопок мыши %ld", g_imguiKeys.load(),
                g_imguiButtons.load());
        }
        ResetImGuiInput();
        return 0;
    }
    if (keyDown && !repeat && wp == VK_END) {
        bool typing = false;
        if (UiVisible()) {
            std::lock_guard<std::mutex> lock(ImGuiMutex());
            typing = ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput;
        }
        if (!typing) {   // в поле ввода End двигает курсор, а не выключает оверлей
            const bool visible = UiVisible();
            RequestUnload();
            return visible ? 0 : CallWindowProcW(original, hwnd, msg, wp, lp);
        }
    }
    // Меню скрыто или не рисуется (ошибка отрисовки): ввод — игре, как и в хуках input_block.cpp.
    if (!InputMenuLive()) return CallWindowProcW(original, hwnd, msg, wp, lp);

    LRESULT imgui = 0;
    {
        std::lock_guard<std::mutex> lock(ImGuiMutex());
        if (ImGui::GetCurrentContext() && !g_unloading) {
            imgui = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
            if (keyDown) ++g_imguiKeys;
            if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN)
                ++g_imguiButtons;
        }
    }
    if (msg == WM_SETCURSOR && imgui) return TRUE;
    // Сырой ввод игре не отдаём, кроме отпусканий (иначе «залипнут» клавиши, нажатые до открытия меню):
    // движение и нажатия в таком сообщении обнуляет хук GetRawInputData (input_block.cpp).
    if (msg == WM_INPUT)
        return InputRawHasRelease(lp) ? CallWindowProcW(original, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    // Отпускания клавиш и кнопок, зажатых до открытия меню, игре отдаём, чтобы они у неё не «залипали».
    // Отпускания того, что нажато уже в меню (ввод чисел, Enter, Esc), игра не видит: на них она могла бы сработать.
    if (IsMouse(msg)) {
        const UINT button = MouseUpButton(msg, wp);
        return button && InputTakeHeldRelease(button) ? CallWindowProcW(original, hwnd, msg, wp, lp) : 0;
    }
    if (IsKeyboard(msg)) {
        if (msg == WM_KEYUP || msg == WM_SYSKEYUP)
            return InputTakeHeldRelease(static_cast<UINT>(wp)) ? CallWindowProcW(original, hwnd, msg, wp, lp) : 0;
        if (msg == WM_SYSKEYDOWN && wp == VK_F4) return CallWindowProcW(original, hwnd, msg, wp, lp);   // Alt+F4
        return 0;
    }
    return CallWindowProcW(original, hwnd, msg, wp, lp);
}

LRESULT CALLBACK HookWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ++g_inWndProc;
    LRESULT result = 0;
    if (WNDPROC original = OriginalFor(hwnd)) {
        try {
            result = Handle(hwnd, msg, wp, lp, original);
        } catch (...) {
            result = CallWindowProcW(original, hwnd, msg, wp, lp);
        }
        if (msg == WM_NCDESTROY) Forget(hwnd);
    } else {
        result = DefWindowProcW(hwnd, msg, wp, lp);
    }
    --g_inWndProc;
    return result;
}

// Снять сабкласс с окна (вызывающий держит g_tableLock эксклюзивно). false — наш WndProc остался в цепочке.
bool Unsubclass(Subclass& s)
{
    if (!s.inChain) return true;
    if (!IsWindow(s.hwnd)) {   // окна уже нет — восстанавливать нечего
        s = Subclass{};
        return true;
    }
    const auto current = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(s.hwnd, GWLP_WNDPROC));
    if (current == &HookWndProc &&
        SetWindowLongPtrW(s.hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(s.original)) != 0) {
        s.inChain = false;   // original оставляем: поток окна мог уже войти в HookWndProc
        return true;
    }
    Log("InputDetach: WndProc окна %p не восстановлен (текущий %p) — наш WndProc остаётся прозрачным проходом",
        static_cast<void*>(s.hwnd), reinterpret_cast<void*>(current));
    return false;
}

void DetachActive()
{
    HWND window = g_active.exchange(nullptr);   // с этого момента HookWndProc — прозрачный проход
    if (!window) return;
    bool restored = true;
    AcquireSRWLockExclusive(&g_tableLock);
    if (Subclass* s = Find(window)) restored = Unsubclass(*s);
    ReleaseSRWLockExclusive(&g_tableLock);
    // Подождать выхода из Handle (ImGui-вызовы там под ImGuiMutex и с проверкой контекста, так что
    // ожидание ограничено: код DLL не выгружается, состояние окна уже корректно).
    const ULONGLONG start = GetTickCount64();
    while (g_inWndProc.load() > 0 && GetTickCount64() - start < kDetachWaitMs) Sleep(5);
    if (g_inWndProc.load() > 0)
        Log("InputDetach: поток окна всё ещё внутри WndProc (%d) — продолжаем без ожидания", g_inWndProc.load());
    if (restored) Log("InputDetach: WndProc окна %p восстановлен", static_cast<void*>(window));
}

} // namespace

void InputAttach(HWND window)
{
    if (!window || g_unloading || g_active.load() == window) return;
    DetachActive();   // ввод обрабатывается только для одного окна

    AcquireSRWLockExclusive(&g_tableLock);
    Subclass* s = Find(window);
    if (s && s->inChain && !IsWindow(s->hwnd)) *s = Subclass{};
    if (s && s->inChain) {
        // Прошлый сабкласс не снялся (поверх нас чужой): наш WndProc уже в цепочке, повторно не ставим,
        // иначе чужой сабкласс зациклит вызовы на себя.
        ReleaseSRWLockExclusive(&g_tableLock);
        g_active = window;
        Log("InputAttach: WndProc окна %p уже в цепочке — используется повторно", static_cast<void*>(window));
        return;
    }
    if (!s) s = Find(nullptr);
    if (!s) {
        ReleaseSRWLockExclusive(&g_tableLock);
        Log("InputAttach: таблица окон заполнена — ввод окна %p не перехватывается", static_cast<void*>(window));
        return;
    }
    SetLastError(0);
    const auto previous = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window, GWLP_WNDPROC));
    // Запись заполняется до замены: первое же сообщение окна найдёт оригинал.
    s->hwnd = window;
    s->original = previous;
    s->inChain = true;
    if (!previous || !SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookWndProc))) {
        const DWORD error = GetLastError();
        *s = Subclass{};
        ReleaseSRWLockExclusive(&g_tableLock);
        Log("InputAttach: не удалось заменить WndProc окна %p (ошибка %lu)", static_cast<void*>(window), error);
        return;
    }
    ReleaseSRWLockExclusive(&g_tableLock);
    g_active = window;
    Log("InputAttach: WndProc окна %p перехвачен", static_cast<void*>(window));
}

void InputDetach() { DetachActive(); }

HWND InputActiveWindow() { return g_active.load(); }

} // namespace fc::overlay
