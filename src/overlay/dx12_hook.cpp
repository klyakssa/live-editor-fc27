// Хуки DXGI/D3D12 (замена ячеек vtable, MinHook — запасной путь) и отрисовка ImGui поверх кадра игры.
//
// Жизненный цикл: dllmain.cpp закрепляет DLL в процессе до установки хуков, поэтому код хуков никогда не
// выгружается. End снимает хуки, дожидается выхода потоков из нашего кода и освобождает ресурсы; повторное
// включение ставит хуки заново (ячейки, которые снять не удалось, остаются в цепочке и используются повторно).
//
// Кадр рисуется только на одном «целевом» swapchain (видимое главное окно процесса) и только в его очереди
// показа: она определяется по указателю в объекте swapchain, по последней DIRECT-очереди потока Present,
// по ResizeBuffers1 или как единственная DIRECT-очередь устройства. Если очередь неоднозначна — меню не рисуется.
#include "overlay.h"
#include "../core/memory.h"

#include <d3d12.h>
#include <dxgi1_4.h>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

#include <cstdio>
#include <string>
#include <vector>

namespace fc::overlay {
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT,
                                                     const UINT*, IUnknown* const*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

PresentFn g_origPresent = nullptr;
Present1Fn g_origPresent1 = nullptr;
ResizeBuffersFn g_origResize = nullptr;
ResizeBuffers1Fn g_origResize1 = nullptr;
ExecuteFn g_origExecute = nullptr;

std::mutex g_imguiMutex;              // ImGui: WndProc + кадр
std::mutex g_renderMutex;             // наше DX12-состояние (g): Present + ResizeBuffers + снятие хуков
std::mutex g_queueMutex;              // запись в набор DIRECT-очередей и очередь из ResizeBuffers1
std::atomic<int> g_inFlight{0};       // потоки внутри нашего кода в хуках (вызов оригинала не считается)
std::atomic<bool> g_ready{false};
std::atomic<bool> g_disabled{false};  // неустранимая ошибка: дальше только пропускаем вызовы
std::atomic<IDXGISwapChain*> g_targetSwapchain{nullptr};   // копия g.swapchain для чтения без g_renderMutex

// DIRECT-очереди устройства целевого swapchain, увиденные в ExecuteCommandLists (наши ссылки).
// Добавление — под g_queueMutex, чтение — без замка, очистка — под g_renderMutex и g_queueMutex.
constexpr int kMaxQueues = 8;
constexpr int kMaxRejected = 32;
std::atomic<ID3D12Device*> g_wantDevice{nullptr};
std::atomic<ID3D12CommandQueue*> g_seen[kMaxQueues];
std::atomic<int> g_seenCount{0};
std::atomic<ID3D12CommandQueue*> g_rejected[kMaxRejected];   // DIRECT-очереди других устройств (без ссылок)
std::atomic<int> g_rejectedCount{0};
std::atomic<bool> g_loggedSeenFull{false};
std::atomic<IDXGISwapChain*> g_resize1Swapchain{nullptr};   // для какого swapchain пришла очередь из ResizeBuffers1
ID3D12CommandQueue* g_resize1Queue = nullptr;               // под g_queueMutex, наша ссылка

thread_local ID3D12CommandQueue* t_lastDirect = nullptr;   // последняя DIRECT-очередь, в которую отправлял этот поток
thread_local int t_depth = 0;         // Present может вызывать Present1 внутри DXGI — рисуем один раз
thread_local bool t_stackExcluded = false;

constexpr UINT kSrvCount = 64;
constexpr DWORD kGpuWaitMs = 2000;
constexpr DWORD kResizeLockWaitMs = 2000;
constexpr UINT64 kQueueStableFrames = 60;     // единственная DIRECT-очередь столько кадров подряд — принимаем
constexpr UINT64 kAmbiguousLogFrames = 60;
constexpr UINT64 kNoQueueLogFrames = 300;
constexpr UINT64 kRetargetPresents = 120;     // целевой swapchain молчит столько Present других — ищем новый
constexpr size_t kSwapchainScanBytes = 0x400;
constexpr int kMaxRejectedLogged = 8;

struct Dx12State {
    ID3D12Device* device = nullptr;          // наша ссылка
    IDXGISwapChain* swapchain = nullptr;     // целевой swapchain, без ссылки (держать его нельзя: игра пересоздаёт)
    HWND hwnd = nullptr;                     // окно целевого swapchain
    UINT64 otherPresents = 0;                // Present других swapchain с последнего кадра целевого
    ID3D12CommandQueue* queue = nullptr;     // очередь показа (наша ссылка)
    UINT64 singleFrames = 0;
    UINT64 unresolvedFrames = 0;
    bool loggedAmbiguous = false;
    bool loggedNoQueue = false;
    ID3D12CommandQueue* threadPick = nullptr;   // кандидат «последняя очередь потока Present» (без ссылки)
    UINT64 threadFrames = 0;                 // сколько кадров подряд он не менялся
    ID3D12CommandQueue* backendQueue = nullptr;   // с какой очередью инициализирован ImGui DX12 (без ссылки)
    HWND win32Hwnd = nullptr;                // окно ImGui Win32
    UINT bufferCount = 0;
    DXGI_FORMAT rtvFormat = DXGI_FORMAT_UNKNOWN;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    UINT rtvStep = 0;
    ID3D12DescriptorHeap* srvHeap = nullptr;
    UINT srvStep = 0;
    std::vector<UINT> srvFree;
    std::vector<ID3D12CommandAllocator*> allocators;
    std::vector<UINT64> slotFence;           // значение fence последней отрисовки в слоте
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    UINT64 renderCount = 0;
    bool imguiContext = false;
    bool win32Backend = false;
    bool dx12Backend = false;
    bool loggedInit = false;
    bool loggedFrameVisible = false;
    IDXGISwapChain* rejectedLogged[kMaxRejectedLogged] = {};   // о каких swapchain уже написали «пропускается»
    int rejectedLoggedCount = 0;
};
Dx12State g;
std::string g_iniPath;

template <class T> void SafeRelease(T*& p)
{
    if (p) { p->Release(); p = nullptr; }
}

void* ImAlloc(size_t size, void*) { return mem::PrivateAlloc(size); }
void ImFree(void* p, void*) { mem::PrivateFree(p); }

struct InFlight {
    InFlight() { ++g_inFlight; }
    ~InFlight() { --g_inFlight; }
};

DXGI_FORMAT RtvFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

// Ждёт, пока GPU дойдёт до value на нашем fence. false — таймаут (зависание/потеря устройства).
bool WaitFence(UINT64 value)
{
    if (!g.fence || value == 0 || g.fence->GetCompletedValue() >= value) return true;
    if (FAILED(g.fence->SetEventOnCompletion(value, g.fenceEvent))) return false;
    if (WaitForSingleObject(g.fenceEvent, kGpuWaitMs) == WAIT_OBJECT_0) return true;
    HRESULT reason = g.device ? g.device->GetDeviceRemovedReason() : E_FAIL;
    Log("Ожидание GPU: таймаут %lu мс (fence %llu из %llu, DeviceRemovedReason 0x%08lX)", kGpuWaitMs,
        g.fence->GetCompletedValue(), value, static_cast<unsigned long>(reason));
    return false;
}
bool WaitGpuIdle() { return WaitFence(g.fenceValue); }

// Меню, которое больше не будет нарисовано или не получает ввод, скрывается: иначе сабкласс WndProc глотал бы
// ввод игры за пустым экраном, а Insert приходилось бы нажимать дважды.
void HideMenu(const char* why)
{
    if (!UiVisible()) return;
    UiToggle();
    Log("Меню скрыто: %s", why);
}

void Disable(const char* why, HRESULT hr)
{
    if (!g_disabled.exchange(true))
        Log("Отрисовка оверлея отключена: %s (HRESULT 0x%08lX)", why, static_cast<unsigned long>(hr));
    HideMenu("отрисовка отключена");
}

// ---- DIRECT-очереди -------------------------------------------------------------------------------
bool Contains(const std::atomic<ID3D12CommandQueue*>* list, int count, ID3D12CommandQueue* q)
{
    for (int i = 0; i < count; ++i)
        if (list[i].load() == q) return true;
    return false;
}

// Из ExecuteCommandLists (любой поток игры).
void TrackQueue(ID3D12CommandQueue* q)
{
    if (g_unloading || q->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
    t_lastDirect = q;
    ID3D12Device* want = g_wantDevice.load();
    if (!want) return;
    if (Contains(g_seen, g_seenCount.load(), q) || Contains(g_rejected, g_rejectedCount.load(), q)) return;

    std::lock_guard<std::mutex> lock(g_queueMutex);
    if (g_wantDevice.load() != want) return;
    const int n = g_seenCount.load();
    const int r = g_rejectedCount.load();
    if (Contains(g_seen, n, q) || Contains(g_rejected, r, q)) return;
    ID3D12Device* device = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&device)))) return;
    const bool same = device == want;
    device->Release();
    if (!same) {
        if (r < kMaxRejected) {
            g_rejected[r] = q;
            g_rejectedCount = r + 1;
        }
        return;
    }
    if (n >= kMaxQueues) {
        if (!g_loggedSeenFull.exchange(true)) Log("ExecuteCommandLists: больше %d DIRECT-очередей — остальные не учитываются", kMaxQueues);
        return;
    }
    q->AddRef();
    g_seen[n] = q;
    g_seenCount = n + 1;
    Log("ExecuteCommandLists: DIRECT-очередь %p на устройстве swapchain (всего %d)", static_cast<void*>(q), n + 1);
}

void ClearQueues()   // под g_renderMutex
{
    std::lock_guard<std::mutex> lock(g_queueMutex);
    const int n = g_seenCount.exchange(0);
    for (int i = 0; i < n; ++i)
        if (ID3D12CommandQueue* q = g_seen[i].exchange(nullptr)) q->Release();
    const int r = g_rejectedCount.exchange(0);
    for (int i = 0; i < r; ++i) g_rejected[i] = nullptr;
    g_loggedSeenFull = false;
}

// Из ResizeBuffers1: очередь показа, которую игра назвала сама.
void CaptureResize1Queue(IDXGISwapChain* swapchain, IUnknown* unknown)
{
    ID3D12CommandQueue* q = nullptr;
    if (FAILED(unknown->QueryInterface(IID_PPV_ARGS(&q)))) return;
    std::lock_guard<std::mutex> lock(g_queueMutex);
    if (g_resize1Queue) g_resize1Queue->Release();
    g_resize1Queue = q;
    g_resize1Swapchain = swapchain;
}

void ResetQueueSelection()   // вызывающий уже дождался GPU (наши команды могли идти в старую очередь)
{
    SafeRelease(g.queue);
    g.singleFrames = 0;
    g.unresolvedFrames = 0;
    g.loggedAmbiguous = false;
    g.loggedNoQueue = false;
    g.threadPick = nullptr;
    g.threadFrames = 0;
}

void UseQueue(ID3D12CommandQueue* q, const char* method, int candidates, int scanMatches, ID3D12CommandQueue* byThread)
{
    q->AddRef();
    g.queue = q;
    Log("Очередь показа %p выбрана: %s (кандидатов %d, совпадений в swapchain %d, поток Present: %p)",
        static_cast<void*>(q), method, candidates, scanMatches, static_cast<void*>(byThread));
}

void AdoptResize1Queue(IDXGISwapChain* swapchain)
{
    if (g_resize1Swapchain.load() != swapchain) return;
    ID3D12CommandQueue* q = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_queueMutex);
        if (g_resize1Swapchain.load() != swapchain) return;
        q = g_resize1Queue;
        g_resize1Queue = nullptr;
        g_resize1Swapchain = nullptr;
    }
    if (!q) return;
    ID3D12Device* device = nullptr;
    const bool same = SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&device))) && device == g.device;
    if (device) device->Release();
    if (!same || q == g.queue) {
        if (!same) Log("ResizeBuffers1: очередь %p не на устройстве swapchain — не используется", static_cast<void*>(q));
        else Log("ResizeBuffers1: очередь показа %p совпадает с выбранной", static_cast<void*>(q));
        q->Release();
        return;
    }
    WaitGpuIdle();
    ResetQueueSelection();
    g.queue = q;   // ссылка из QueryInterface переходит к g.queue
    Log("Очередь показа %p выбрана: ResizeBuffers1 (ppPresentQueue)", static_cast<void*>(q));
}

void SelectQueue(IDXGISwapChain* swapchain)
{
    if (g.queue) return;
    ID3D12CommandQueue* cands[kMaxQueues] = {};
    int n = 0;
    const int count = g_seenCount.load();
    for (int i = 0; i < count && n < kMaxQueues; ++i)   // набор меняется только под g_renderMutex — ссылки живы
        if (ID3D12CommandQueue* q = g_seen[i].load()) cands[n++] = q;
    if (n == 0) {
        if (++g.unresolvedFrames >= kNoQueueLogFrames && !g.loggedNoQueue) {
            g.loggedNoQueue = true;
            Log("Очередь показа: за %llu кадров не видно ни одной DIRECT-очереди устройства swapchain", g.unresolvedFrames);
        }
        return;
    }

    // 1. Объект swapchain хранит указатель на свою очередь: ищем кандидатов в его первых 0x400 байтах.
    uintptr_t words[kSwapchainScanBytes / sizeof(uintptr_t)] = {};
    const size_t got = mem::SafeRead(reinterpret_cast<uintptr_t>(swapchain), words, sizeof(words)) / sizeof(uintptr_t);
    unsigned matched = 0;
    size_t offset[kMaxQueues] = {};
    for (size_t w = 0; w < got; ++w)
        for (int i = 0; i < n; ++i)
            if (words[w] == reinterpret_cast<uintptr_t>(cands[i]) && !(matched & (1u << i))) {
                matched |= 1u << i;
                offset[i] = w * sizeof(uintptr_t);
            }
    int scanMatches = 0;
    ID3D12CommandQueue* byScan = nullptr;
    size_t scanOffset = 0;
    for (int i = 0; i < n; ++i)
        if (matched & (1u << i)) {
            ++scanMatches;
            byScan = cands[i];
            scanOffset = offset[i];
        }
    if (scanMatches != 1) byScan = nullptr;

    // 2. Последняя DIRECT-очередь, в которую отправлял поток, вызвавший Present (если в swapchain нашлось
    // несколько кандидатов — только среди них).
    ID3D12CommandQueue* byThread = nullptr;
    for (int i = 0; i < n; ++i)
        if (cands[i] == t_lastDirect && (scanMatches < 2 || (matched & (1u << i)))) byThread = cands[i];
    if (byThread != g.threadPick) {
        g.threadPick = byThread;
        g.threadFrames = 0;
    }
    if (byThread) ++g.threadFrames;

    if (byScan) {
        char method[96];
        snprintf(method, sizeof(method), "указатель в объекте swapchain (+0x%zX)", scanOffset);
        UseQueue(byScan, method, n, scanMatches, byThread);
        if (byThread && byThread != byScan)
            Log("Очередь показа: поток Present последним отправлял в другую очередь %p — выбран указатель из swapchain",
                static_cast<void*>(byThread));
        return;
    }
    // Без подтверждения из swapchain эвристики принимаются только устойчивыми: рисование не в той очереди,
    // что показывает swapchain, на тестовом стенде приводит к DXGI_ERROR_DEVICE_REMOVED.
    if (byThread) {
        if (g.threadFrames >= kQueueStableFrames)
            UseQueue(byThread, "последняя DIRECT-очередь потока Present 60 кадров подряд", n, scanMatches, byThread);
        return;
    }
    if (n == 1) {
        if (++g.singleFrames >= kQueueStableFrames) {
            UseQueue(cands[0], "единственная DIRECT-очередь устройства 60 кадров подряд", n, scanMatches, byThread);
            return;
        }
    } else {
        g.singleFrames = 0;
    }
    if (++g.unresolvedFrames >= kAmbiguousLogFrames && n >= 2 && !g.loggedAmbiguous) {
        g.loggedAmbiguous = true;
        std::string list;
        for (int i = 0; i < n; ++i) {
            char item[40];
            snprintf(item, sizeof(item), "%s%p", i ? ", " : "", static_cast<void*>(cands[i]));
            list += item;
        }
        Log("Очередь показа не определена: DIRECT-очередей %d (%s), совпадений в swapchain %d, поток Present: %p — "
            "меню не рисуется, пока очередь не станет однозначной",
            n, list.c_str(), scanMatches, static_cast<void*>(t_lastDirect));
    }
}

// ---- SRV-дескрипторы для ImGui (шрифт и текстуры) -------------------------------------------
void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
{
    if (g.srvFree.empty()) {   // не должно случаться: ImGui 1.91 берёт один дескриптор
        Log("SRV-куча оверлея исчерпана");
        cpu->ptr = 0;
        gpu->ptr = 0;
        return;
    }
    const UINT i = g.srvFree.back();
    g.srvFree.pop_back();
    cpu->ptr = g.srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + static_cast<SIZE_T>(i) * g.srvStep;
    gpu->ptr = g.srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(i) * g.srvStep;
}

void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
{
    if (!g.srvHeap || cpu.ptr == 0) return;
    const SIZE_T start = g.srvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
    g.srvFree.push_back(static_cast<UINT>((cpu.ptr - start) / g.srvStep));
}

// ---- Ресурсы DX12 -------------------------------------------------------------------------------
void ReleaseFrameObjects()   // всё, что зависит от числа буферов / формата / очереди
{
    if (g.dx12Backend) {
        std::lock_guard<std::mutex> lock(g_imguiMutex);
        ImGui_ImplDX12_Shutdown();
        g.dx12Backend = false;
    }
    for (auto*& a : g.allocators) SafeRelease(a);
    g.allocators.clear();
    g.slotFence.clear();
    SafeRelease(g.list);
    SafeRelease(g.rtvHeap);
    SafeRelease(g.srvHeap);
    g.srvFree.clear();
    g.bufferCount = 0;
    g.rtvFormat = DXGI_FORMAT_UNKNOWN;
    g.backendQueue = nullptr;
    g.renderCount = 0;
    g_ready = false;
}

void ShutdownWin32()
{
    std::lock_guard<std::mutex> lock(g_imguiMutex);
    if (g.win32Backend) ImGui_ImplWin32_Shutdown();
    g.win32Backend = false;
    g.win32Hwnd = nullptr;
}

// Отказ от целевого swapchain (устройство остаётся). Ввод окна снимает вызывающий — вне g_renderMutex.
void DropTarget()
{
    WaitGpuIdle();
    ReleaseFrameObjects();
    ShutdownWin32();
    ResetQueueSelection();
    g.swapchain = nullptr;
    g_targetSwapchain = nullptr;
    g.hwnd = nullptr;
    g.otherPresents = 0;
    g.loggedInit = false;
    g.loggedFrameVisible = false;
}

void ReleaseDevice()   // смена устройства или выключение
{
    WaitGpuIdle();
    ReleaseFrameObjects();
    ResetQueueSelection();
    g_wantDevice = nullptr;
    ClearQueues();
    SafeRelease(g.fence);
    if (g.fenceEvent) { CloseHandle(g.fenceEvent); g.fenceEvent = nullptr; }
    g.fenceValue = 0;
    SafeRelease(g.device);
}

bool CreateFrameObjects(UINT bufferCount, DXGI_FORMAT rtvFormat)
{
    HRESULT hr = S_OK;
    auto fail = [&](const char* what) {
        Disable(what, hr);
        return false;
    };
    if (!g.fence) {
        if (FAILED(hr = g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) return fail("CreateFence");
        g.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!g.fenceEvent) return fail("CreateEvent");
    }
    D3D12_DESCRIPTOR_HEAP_DESC rtv = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, bufferCount, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(hr = g.device->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&g.rtvHeap)))) return fail("RTV heap");
    g.rtvStep = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_DESCRIPTOR_HEAP_DESC srv = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCount,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(hr = g.device->CreateDescriptorHeap(&srv, IID_PPV_ARGS(&g.srvHeap)))) return fail("SRV heap");
    g.srvStep = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (UINT i = kSrvCount; i > 0; --i) g.srvFree.push_back(i - 1);

    g.allocators.assign(bufferCount, nullptr);
    g.slotFence.assign(bufferCount, 0);
    for (auto*& a : g.allocators)
        if (FAILED(hr = g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
            return fail("CreateCommandAllocator");
    if (FAILED(hr = g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocators[0], nullptr,
                                                IID_PPV_ARGS(&g.list))))
        return fail("CreateCommandList");
    g.list->Close();

    ImGui_ImplDX12_InitInfo info;
    info.Device = g.device;
    info.CommandQueue = g.queue;   // ImGui 1.91.9 не берёт и не отдаёт ссылку: держим свою (g.queue)
    info.NumFramesInFlight = static_cast<int>(bufferCount);
    info.RTVFormat = rtvFormat;
    info.DSVFormat = DXGI_FORMAT_UNKNOWN;
    info.SrvDescriptorHeap = g.srvHeap;
    info.SrvDescriptorAllocFn = &SrvAlloc;
    info.SrvDescriptorFreeFn = &SrvFree;
    {
        std::lock_guard<std::mutex> lock(g_imguiMutex);
        if (!ImGui_ImplDX12_Init(&info)) return fail("ImGui_ImplDX12_Init");
        g.dx12Backend = true;
        // Шрифт и PSO создаём сразу (загрузка текстуры идёт через очередь игры), чтобы ошибки были видны в логе.
        if (!ImGui_ImplDX12_CreateDeviceObjects()) return fail("ImGui_ImplDX12_CreateDeviceObjects");
    }
    g.bufferCount = bufferCount;
    g.rtvFormat = rtvFormat;
    g.backendQueue = g.queue;
    Log("DX12: буферов %u, формат RTV %d, очередь %p", bufferCount, static_cast<int>(rtvFormat), static_cast<void*>(g.queue));
    return true;
}

void EnsureContext()
{
    if (g.imguiContext) return;
    std::lock_guard<std::mutex> lock(g_imguiMutex);
    ImGui::SetAllocatorFunctions(&ImAlloc, &ImFree);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    g_iniPath = Narrow(LogDirectory() + L"\\imgui.ini");
    io.IniFilename = g_iniPath.c_str();
    io.LogFilename = nullptr;
    io.MouseDrawCursor = UiVisible();   // курсор рисует ImGui; системный скрывается на WM_SETCURSOR
    UiSetupFonts();
    g.imguiContext = true;
}

// Сабкласс WndProc ставится вызывающим после отпускания g_renderMutex (attach).
void EnsureWin32(HWND hwnd, HWND& attach)
{
    if (g.win32Backend && g.win32Hwnd == hwnd) return;
    std::lock_guard<std::mutex> lock(g_imguiMutex);
    if (g.win32Backend) {
        ImGui_ImplWin32_Shutdown();
        g.win32Backend = false;
    }
    if (!ImGui_ImplWin32_Init(hwnd)) { Disable("ImGui_ImplWin32_Init", E_FAIL); return; }
    // IME-вызовы из потока рендера могут слать сообщения окну игры (риск взаимоблокировки) — отключаем.
    ImGui::GetPlatformIO().Platform_SetImeDataFn = nullptr;
    g.win32Backend = true;
    g.win32Hwnd = hwnd;
    attach = hwnd;
}

// ---- Выбор целевого swapchain -------------------------------------------------------------------
void RejectOnce(IDXGISwapChain* swapchain, HWND hwnd, const char* why)
{
    for (int i = 0; i < g.rejectedLoggedCount; ++i)
        if (g.rejectedLogged[i] == swapchain) return;
    if (g.rejectedLoggedCount < kMaxRejectedLogged) g.rejectedLogged[g.rejectedLoggedCount++] = swapchain;
    Log("Present: swapchain %p (окно %p) пропускается: %s", static_cast<void*>(swapchain), static_cast<void*>(hwnd), why);
}

// Годится ли swapchain в целевые: D3D12, окно — видимое главное окно этого процесса (без владельца).
bool Candidate(IDXGISwapChain* swapchain, ID3D12Device** outDevice, HWND* outHwnd)
{
    ID3D12Device* device = nullptr;
    if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) {
        RejectOnce(swapchain, nullptr, "не на D3D12 (возможно D3D11)");
        return false;
    }
    HWND hwnd = nullptr;
    IDXGISwapChain1* sc1 = nullptr;
    HRESULT hr = swapchain->QueryInterface(IID_PPV_ARGS(&sc1));
    if (SUCCEEDED(hr)) {
        hr = sc1->GetHwnd(&hwnd);
        sc1->Release();
    }
    const char* why = nullptr;
    DWORD pid = 0;
    if (FAILED(hr) || !hwnd) why = "не привязан к окну";
    else if (!IsWindow(hwnd)) why = "окно уже закрыто";
    else if (!GetWindowThreadProcessId(hwnd, &pid) || pid != GetCurrentProcessId()) why = "окно другого процесса";
    else if (GetAncestor(hwnd, GA_ROOT) != hwnd) why = "дочернее окно";
    else if (GetWindow(hwnd, GW_OWNER)) why = "у окна есть владелец (не главное окно)";
    else if (!IsWindowVisible(hwnd)) why = "окно скрыто";
    if (why) {
        device->Release();
        RejectOnce(swapchain, hwnd, why);
        return false;
    }
    *outDevice = device;
    *outHwnd = hwnd;
    return true;
}

void AcceptTarget(IDXGISwapChain* swapchain, ID3D12Device* device, HWND hwnd)
{
    if (device != g.device) {
        if (g.device) Log("Present: другое устройство D3D12 — ресурсы оверлея создаются заново");
        ReleaseDevice();
        g.device = device;                 // ссылка из GetDevice остаётся у нас
        g_wantDevice = device;
    } else {
        device->Release();
    }
    g.swapchain = swapchain;
    g_targetSwapchain = swapchain;
    g.hwnd = hwnd;
    g.otherPresents = 0;
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    Log("Present: целевой swapchain %p, окно %p (%ldx%ld), устройство %p", static_cast<void*>(swapchain),
        static_cast<void*>(hwnd), rc.right - rc.left, rc.bottom - rc.top, static_cast<void*>(g.device));
}

// true — кадр целевого swapchain. detachInput: снять сабкласс прежнего окна (после отпускания g_renderMutex).
bool SelectTarget(IDXGISwapChain* swapchain, bool& detachInput)
{
    if (g.swapchain) {
        if (swapchain == g.swapchain) {
            g.otherPresents = 0;
            ID3D12Device* device = nullptr;
            if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) return false;
            const bool same = device == g.device;
            device->Release();
            if (same) return true;
            Log("Present: у целевого swapchain %p другое устройство — выбор заново", static_cast<void*>(swapchain));
        } else {
            const bool alive = IsWindow(g.hwnd) != FALSE;
            if (alive && ++g.otherPresents < kRetargetPresents) return false;   // чужой swapchain: пропускаем
            ID3D12Device* device = nullptr;
            HWND hwnd = nullptr;
            if (alive) {
                g.otherPresents = 0;   // следующая проверка — через kRetargetPresents кадров
                if (!Candidate(swapchain, &device, &hwnd)) return false;
                device->Release();
            }
            Log("Present: целевой swapchain %p %s — переключение", static_cast<void*>(g.swapchain),
                alive ? "давно не показывал кадры" : "потерял окно");
        }
        DropTarget();
        detachInput = true;
    }
    ID3D12Device* device = nullptr;
    HWND hwnd = nullptr;
    if (!Candidate(swapchain, &device, &hwnd)) return false;
    AcceptTarget(swapchain, device, hwnd);
    return true;
}

// ---- Кадр ---------------------------------------------------------------------------------------
void DrawFrame(IDXGISwapChain3* sc3, ID3D12CommandQueue* queue)
{
    {
        std::lock_guard<std::mutex> lock(g_imguiMutex);
        ImGui::GetIO().MouseDrawCursor = true;
        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        UiRender();
        ImGui::Render();
    }
    const UINT slot = static_cast<UINT>(g.renderCount % g.bufferCount);
    if (!WaitFence(g.slotFence[slot])) { Disable("GPU не отвечает", E_FAIL); return; }

    const UINT index = sc3->GetCurrentBackBufferIndex();
    ID3D12Resource* buffer = nullptr;
    HRESULT hr = sc3->GetBuffer(index, IID_PPV_ARGS(&buffer));
    if (FAILED(hr)) { Disable("GetBuffer", hr); return; }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(index % g.bufferCount) * g.rtvStep;
    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
    rtvDesc.Format = g.rtvFormat;
    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g.device->CreateRenderTargetView(buffer, &rtvDesc, rtv);

    ID3D12CommandAllocator* alloc = g.allocators[slot];
    if (FAILED(hr = alloc->Reset()) || FAILED(hr = g.list->Reset(alloc, nullptr))) {
        buffer->Release();
        Disable("Reset command list", hr);
        return;
    }
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = buffer;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->ResourceBarrier(1, &barrier);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g.list->SetDescriptorHeaps(1, &g.srvHeap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g.list);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g.list->ResourceBarrier(1, &barrier);
    hr = g.list->Close();
    buffer->Release();   // буфер принадлежит swapchain; своих ссылок между кадрами не держим
    if (FAILED(hr)) { Disable("Close command list", hr); return; }

    ID3D12CommandList* lists[] = {g.list};
    g_origExecute(queue, 1, lists);
    if (FAILED(hr = queue->Signal(g.fence, ++g.fenceValue))) { Disable("Signal", hr); return; }
    g.slotFence[slot] = g.fenceValue;
    ++g.renderCount;
    InputBlockMenuDrawn();   // меню на экране: блокировка ввода игры продолжается
    if (!g.loggedFrameVisible) {
        g.loggedFrameVisible = true;
        Log("Кадр с открытым меню отрисован (буфер %u, слот %u)", index, slot);
    }
}

void RenderLocked(IDXGISwapChain* swapchain, bool& detachInput, HWND& attachInput)
{
    if (g_unloading) return;
    if (!SelectTarget(swapchain, detachInput)) return;   // другие swapchain не трогаем
    SkillPointsTick();
    CoachTick();
    MatchTick();
    InjuryTick();
    PlaystylesTick();   // один раз за кадр целевого swapchain, даже если меню скрыто или отрисовка отключена
    if (g_disabled) return;

    AdoptResize1Queue(swapchain);
    SelectQueue(swapchain);
    ID3D12CommandQueue* queue = g.queue;
    if (!queue) return;

    IDXGISwapChain3* sc3 = nullptr;
    HRESULT hr = swapchain->QueryInterface(IID_PPV_ARGS(&sc3));
    if (FAILED(hr)) { Disable("IDXGISwapChain3 недоступен", hr); return; }
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    if (FAILED(hr = sc3->GetDesc1(&desc))) {
        sc3->Release();
        Disable("GetDesc1", hr);
        return;
    }
    const DXGI_FORMAT rtvFormat = RtvFormat(desc.Format);
    if (!g.dx12Backend || desc.BufferCount != g.bufferCount || rtvFormat != g.rtvFormat || g.backendQueue != queue) {
        if (g.dx12Backend)
            Log("Present: буферов %u -> %u, формат %d -> %d, очередь %p -> %p — пересоздание ресурсов", g.bufferCount,
                desc.BufferCount, static_cast<int>(g.rtvFormat), static_cast<int>(rtvFormat),
                static_cast<void*>(g.backendQueue), static_cast<void*>(queue));
        WaitGpuIdle();
        ReleaseFrameObjects();
        EnsureContext();
        if (!CreateFrameObjects(desc.BufferCount, rtvFormat)) { sc3->Release(); return; }
    }
    EnsureWin32(g.hwnd, attachInput);
    if (g_disabled) { sc3->Release(); return; }
    g_ready = true;
    if (!g.loggedInit) {
        g.loggedInit = true;
        Log("imgui init: окно %p, %ux%u, буферов %u, формат %d, очередь %p", static_cast<void*>(g.hwnd), desc.Width,
            desc.Height, g.bufferCount, static_cast<int>(g.rtvFormat), static_cast<void*>(queue));
    }
    if (UiVisible() && !g_unloading) DrawFrame(sc3, queue);
    sc3->Release();
}

void Render(IDXGISwapChain* swapchain)
{
    if (g_unloading) return;
    if (!t_stackExcluded) {
        t_stackExcluded = true;
        mem::ExcludeCurrentThreadStack();
    }
    bool detachInput = false;
    HWND attachInput = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        RenderLocked(swapchain, detachInput, attachInput);
    }
    // WndProc — вне g_renderMutex: InputDetach ждёт выхода потока окна из WndProc, а тот может ждать
    // g_renderMutex в ResizeBuffers.
    if (detachInput) InputDetach();
    if (attachInput && !g_unloading) InputAttach(attachInput);
    // Окно потеряно (смена swapchain без нового сабкласса, WM_NCDESTROY): Insert и End больше не дойдут до меню.
    if (!g_unloading && UiVisible() && !InputWindowActive()) HideMenu("окно игры не перехвачено");
    InputBlockFrame();
}

void SafeRender(IDXGISwapChain* swapchain)
{
    try {
        Render(swapchain);
    } catch (const std::exception& e) {
        Log("Исключение в Present: %s", e.what());
        g_disabled = true;
        HideMenu("исключение в Present");
    } catch (...) {
        Log("Неизвестное исключение в Present");
        g_disabled = true;
        HideMenu("исключение в Present");
    }
}

// ---- Хуки -----------------------------------------------------------------------------------------
// InFlight охватывает только наш код: вызов оригинала (vsync, модальные циклы) не задерживает выключение.
// После выключения оригиналы и сам код хуков остаются валидными: DLL закреплена, трамплины MinHook не освобождаются.
HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* self, UINT sync, UINT flags)
{
    if (t_depth == 0 && !(flags & DXGI_PRESENT_TEST)) {
        InFlight guard;
        SafeRender(self);
    }
    ++t_depth;
    const HRESULT hr = g_origPresent(self, sync, flags);
    --t_depth;
    return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    if (t_depth == 0 && !(flags & DXGI_PRESENT_TEST)) {
        InFlight guard;
        SafeRender(self);
    }
    ++t_depth;
    const HRESULT hr = g_origPresent1(self, sync, flags, params);
    --t_depth;
    return hr;
}

void BeforeResize(IDXGISwapChain* self)
{
    InFlight guard;
    if (g_unloading) return;
    // try_lock с ограниченным ожиданием: Present может держать g_renderMutex, пока ждёт GPU.
    std::unique_lock<std::mutex> lock(g_renderMutex, std::defer_lock);
    const ULONGLONG start = GetTickCount64();
    while (!lock.try_lock()) {
        if (g_unloading) return;
        if (GetTickCount64() - start >= kResizeLockWaitMs) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true))
                Log("ResizeBuffers: состояние оверлея занято дольше %lu мс — без ожидания GPU", kResizeLockWaitMs);
            return;
        }
        Sleep(1);
    }
    if (self == g.swapchain) WaitGpuIdle();   // буферы мы не держим, достаточно дождаться своих команд
}

void AfterResize(IDXGISwapChain* self, HRESULT hr, UINT count, UINT width, UINT height)
{
    InFlight guard;
    const IDXGISwapChain* target = g_targetSwapchain.load();
    if (self == target || !target)
        Log("ResizeBuffers: %ux%u, буферов %u -> 0x%08lX", width, height, count, static_cast<unsigned long>(hr));
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* self, UINT count, UINT width, UINT height, DXGI_FORMAT format,
                                            UINT flags)
{
    BeforeResize(self);
    const HRESULT hr = g_origResize(self, count, width, height, format, flags);
    AfterResize(self, hr, count, width, height);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers1(IDXGISwapChain3* self, UINT count, UINT width, UINT height,
                                             DXGI_FORMAT format, UINT flags, const UINT* nodeMask, IUnknown* const* queues)
{
    BeforeResize(self);
    const HRESULT hr = g_origResize1(self, count, width, height, format, flags, nodeMask, queues);
    AfterResize(self, hr, count, width, height);
    if (SUCCEEDED(hr) && queues && queues[0] && !g_unloading) {
        InFlight guard;
        CaptureResize1Queue(self, queues[0]);
    }
    return hr;
}

void STDMETHODCALLTYPE HookExecute(ID3D12CommandQueue* self, UINT count, ID3D12CommandList* const* lists)
{
    {
        InFlight guard;
        TrackQueue(self);
    }
    g_origExecute(self, count, lists);
}

// Ячейки vtable (общие для всех объектов этого класса в dxgi.dll / D3D12Core.dll).
struct Vtables {
    void** present = nullptr;
    void** resize = nullptr;
    void** present1 = nullptr;
    void** resize1 = nullptr;
    void** execute = nullptr;
};

// Основной способ — замена ячейки vtable: оверлеи вроде RTSS снимают и ставят свои inline-хуки
// на каждом кадре и затирают сплайс MinHook в начале Present. MinHook — запасной путь,
// если ячейку не удалось переписать.
struct HookEntry {
    const char* name;
    void** slot;
    void* detour;
    void** original;
    bool live = false;               // наш detour сейчас вызывается (ячейка/сплайс стоят или остались в чужой цепочке)
    bool vtable = false;             // поставлен заменой ячейки
    void* inlineTarget = nullptr;    // MinHook: перехваченная функция
    void* trampoline = nullptr;      // MinHook: трамплин (не освобождается, MH_Uninitialize не вызывается)
};
std::vector<HookEntry> g_hooks;      // только поток InitThread
bool g_minhookReady = false;

bool WriteSlot(void** slot, void* value)
{
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

bool Install(HookEntry& e)
{
    if (e.live) {   // прошлое снятие не удалось: detour всё ещё в цепочке, второй раз ставить нельзя (зациклится)
        Log("Хук %s: остался в цепочке после прошлого выключения — используется повторно", e.name);
        return true;
    }
    void* current = *e.slot;
    if (current == e.detour) {
        Log("Хук %s: ячейка уже указывает на наш обработчик", e.name);
        e.live = e.vtable = *e.original != nullptr;
        return e.live;
    }
    if (e.trampoline) {   // MinHook-хук уже создан при прошлом включении
        *e.original = e.trampoline;
        const MH_STATUS s = MH_EnableHook(e.inlineTarget);
        Log("Хук %s: MinHook %p (повторно) -> %s", e.name, e.inlineTarget, MH_StatusToString(s));
        e.live = s == MH_OK;
        return e.live;
    }
    if (*e.original != current) *e.original = current;
    if (WriteSlot(e.slot, e.detour)) {
        e.vtable = true;
        e.live = true;
        Log("Хук %s: ячейка vtable %p (было %p)", e.name, static_cast<void*>(e.slot), current);
        return true;
    }
    Log("Хук %s: ячейка vtable не записывается (ошибка %lu), пробуем MinHook", e.name, GetLastError());
    if (!g_minhookReady) {
        const MH_STATUS s = MH_Initialize();
        g_minhookReady = s == MH_OK || s == MH_ERROR_ALREADY_INITIALIZED;   // MinHook уже поднят блокировкой ввода
        if (!g_minhookReady) { Log("MH_Initialize: %s", MH_StatusToString(s)); return false; }
    }
    void* trampoline = nullptr;
    MH_STATUS s = MH_CreateHook(current, e.detour, &trampoline);
    if (s == MH_OK) {
        e.inlineTarget = current;
        e.trampoline = trampoline;
        *e.original = trampoline;   // до включения: первый же вызов detour пойдёт в трамплин
        s = MH_EnableHook(current);
    }
    Log("Хук %s: MinHook %p -> %s", e.name, current, MH_StatusToString(s));
    if (s != MH_OK) {
        if (!e.trampoline) *e.original = current;
        return false;
    }
    e.live = true;
    return true;
}

// false — какой-то хук снять нельзя (ячейку переписал кто-то поверх нас): он остаётся прозрачным проходом.
bool UninstallAll()
{
    bool clean = true;
    for (auto it = g_hooks.rbegin(); it != g_hooks.rend(); ++it) {
        if (!it->live) continue;
        if (it->vtable) {
            if (*it->slot == it->detour) {
                WriteSlot(it->slot, *it->original);
                it->live = false;
                it->vtable = false;
            } else {
                Log("Хук %s: ячейку vtable переписал кто-то ещё (%p) — снять нельзя", it->name, *it->slot);
                clean = false;
            }
        } else if (it->inlineTarget) {
            const MH_STATUS s = MH_DisableHook(it->inlineTarget);
            if (s == MH_OK) {
                it->live = false;
            } else {
                Log("Хук %s: MH_DisableHook -> %s", it->name, MH_StatusToString(s));
                clean = false;
            }
        }
    }
    return clean;
}

// Дождаться, пока все потоки выйдут из нашего кода в хуках. Ожидание короткое: внутри InFlight
// только наш код (самое долгое — ожидание GPU до kGpuWaitMs или замка в ResizeBuffers до kResizeLockWaitMs).
void Drain()
{
    const ULONGLONG start = GetTickCount64();
    bool logged = false;
    while (g_inFlight.load() > 0) {
        if (!logged && GetTickCount64() - start > 5000) {
            logged = true;
            Log("Снятие хуков: потоки игры всё ещё внутри нашего кода (%d) — ждём", g_inFlight.load());
        }
        Sleep(1);
    }
}

LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

// Адреса методов берутся с временных объектов на скрытом окне.
bool ReadVtables(Vtables& out)
{
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = &DummyProc;
    wc.hInstance = g_module;
    wc.lpszClassName = L"FC27LiveEditorDummy";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                                  g_module, nullptr);
    if (!window) {
        Log("Dummy window: ошибка %lu", GetLastError());
        UnregisterClassW(wc.lpszClassName, g_module);
        return false;
    }

    IDXGIFactory4* factory = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain1* swapchain = nullptr;
    bool ok = false;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        if (FAILED(hr)) {   // нет аппаратного D3D12 — пробуем WARP, адреса методов те же
            IDXGIAdapter* warp = nullptr;
            if (SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
                hr = D3D12CreateDevice(warp, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
                warp->Release();
            }
        }
    }
    if (SUCCEEDED(hr)) {
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    }
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = 64;
        sd.Height = 64;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr = factory->CreateSwapChainForHwnd(queue, window, &sd, nullptr, nullptr, &swapchain);
    }
    if (SUCCEEDED(hr)) {
        void** sv = *reinterpret_cast<void***>(swapchain);
        void** qv = *reinterpret_cast<void***>(queue);
        out.present = &sv[8];
        out.resize = &sv[13];
        out.present1 = &sv[22];
        IDXGISwapChain3* sc3 = nullptr;
        if (SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&sc3)))) {
            void** v3 = *reinterpret_cast<void***>(sc3);
            if (v3 == sv) out.resize1 = &v3[39];   // тот же vtable (IDXGISwapChain3 наследует IDXGISwapChain1)
            sc3->Release();
        }
        out.execute = &qv[10];
        ok = true;
    } else {
        Log("Временные объекты DX12 не созданы: HRESULT 0x%08lX", static_cast<unsigned long>(hr));
    }
    SafeRelease(swapchain);
    SafeRelease(queue);
    SafeRelease(device);
    SafeRelease(factory);
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, g_module);
    return ok;
}

} // namespace

std::mutex& ImGuiMutex() { return g_imguiMutex; }
bool Dx12Ready() { return g_ready.load(); }

// Вызывающий (InitThread) закрепил DLL в процессе до вызова: с первого поставленного хука код не выгружается.
bool Dx12HookInstall()
{
    g_disabled = false;
    Vtables vt;
    if (!ReadVtables(vt)) return false;
    Log("Методы: Present %p, ResizeBuffers %p, Present1 %p, ResizeBuffers1 %p, ExecuteCommandLists %p", *vt.present,
        *vt.resize, *vt.present1, vt.resize1 ? *vt.resize1 : nullptr, *vt.execute);
    // ExecuteCommandLists первым: к первому Present очереди игры уже могут быть известны.
    std::vector<HookEntry> hooks = {
        {"ExecuteCommandLists", vt.execute, reinterpret_cast<void*>(&HookExecute), reinterpret_cast<void**>(&g_origExecute)},
        {"ResizeBuffers", vt.resize, reinterpret_cast<void*>(&HookResizeBuffers), reinterpret_cast<void**>(&g_origResize)},
        {"Present", vt.present, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_origPresent)},
        {"Present1", vt.present1, reinterpret_cast<void*>(&HookPresent1), reinterpret_cast<void**>(&g_origPresent1)},
    };
    if (vt.resize1)
        hooks.push_back({"ResizeBuffers1", vt.resize1, reinterpret_cast<void*>(&HookResizeBuffers1),
                         reinterpret_cast<void**>(&g_origResize1)});
    // Повторное включение: состояние прежних записей (оставшиеся в цепочке ячейки, трамплины MinHook) сохраняется.
    for (const HookEntry& old : g_hooks) {
        bool matched = false;
        for (HookEntry& e : hooks)
            if (e.slot == old.slot && e.detour == old.detour) { e = old; matched = true; }
        if (!matched && old.live) hooks.push_back(old);
    }
    g_hooks = std::move(hooks);

    bool ok = true;
    for (HookEntry& e : g_hooks)
        if (!Install(e) && e.detour != reinterpret_cast<void*>(&HookResizeBuffers1)) { ok = false; break; }
    if (ok) return true;

    g_unloading = true;   // откат: поставленные хуки снимаются, уже вошедшие потоки выходят без работы
    UninstallAll();
    Drain();
    g_unloading = false;
    return false;
}

void Dx12HookRemove()
{
    g_unloading = true;
    const bool clean = UninstallAll();
    Drain();        // после этого ни один поток не внутри нашего кода; новые входы видят g_unloading
    InputDetach();  // вне g_renderMutex: поток окна в ResizeBuffers сразу выходит (g_unloading)

    std::lock_guard<std::mutex> lock(g_renderMutex);
    WaitGpuIdle();
    ReleaseDevice();   // ImGui DX12, наши объекты, очереди, устройство
    {
        std::lock_guard<std::mutex> imgui(g_imguiMutex);
        if (g.win32Backend) { ImGui_ImplWin32_Shutdown(); g.win32Backend = false; }
        if (g.imguiContext) { ImGui::DestroyContext(); g.imguiContext = false; }
    }
    {
        std::lock_guard<std::mutex> queues(g_queueMutex);
        SafeRelease(g_resize1Queue);
        g_resize1Swapchain = nullptr;
    }
    g_targetSwapchain = nullptr;
    g = Dx12State{};
    g_ready = false;
    if (UiVisible()) UiToggle();   // после повторного включения меню начинается скрытым
    if (clean) Log("Хуки сняты, ресурсы освобождены");
    else Log("Хуки сняты не все (цепочку изменил кто-то ещё) — они остаются прозрачным проходом; ресурсы освобождены");
}

} // namespace fc::overlay
