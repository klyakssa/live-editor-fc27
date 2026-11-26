// Тестовый хост для fc27_overlay.dll: окно Win32 + D3D12 (flip discard, 3 буфера), очистка цветом и Present.
// Через N кадров загружает DLL оверлея, по расписанию шлёт Insert / меняет размер окна / шлёт End.
//   dx12_host.exe --dll <путь> [--dll2 <копия>] [--frames 600] [--load-at 10] [--toggle-at N]... [--resize-at N]
//                 [--unload-at N]... [--reinit-at N]... [--resize-count 2] [--resize1] [--screenshot out.bmp]
//                 [--screenshot-at N] [--warp] [--vsync 0|1] [--second-queue] [--second-queue-last] [--second-swapchain]
//   --second-queue       вторая DIRECT-очередь того же устройства: каждый кадр пустой список до основной очереди
//   --second-queue-last  то же, но после основной очереди (поток Present последним отправляет не в очередь показа)
//   --second-swapchain   второе маленькое окно (с владельцем) со своим swapchain, Present раньше основного
//   --reinit-at N        SetEvent(Local\FC27LiveEditorReinit_<pid>) — включить оверлей снова после End
//   --resize1            изменение размера через ResizeBuffers1 с очередью показа
//   --chain-at N         хост ставит свой хук Present (ячейка vtable) и сабкласс WndProc поверх оверлея:
//                        выключение не может их снять, повторное включение должно использовать их без зацикливания
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

namespace {

constexpr UINT kBuffers = 3;

struct Options {
    std::wstring dll;
    std::wstring dll2;   // вторая копия DLL (проверка защиты от повторной загрузки)
    int frames = 600;
    int loadAt = 10;
    std::vector<int> toggleAt;
    int resizeAt = -1;
    UINT resizeCount = 0;   // 0 — число буферов не меняется
    std::vector<int> unloadAt;
    std::vector<int> reinitAt;
    bool secondQueue = false;
    bool secondQueueLast = false;
    bool secondSwapchain = false;
    bool resize1 = false;
    int chainAt = -1;
    std::wstring screenshot;
    int screenshotAt = -1;
    bool warp = false;
    UINT vsync = 1;
};

struct Host {
    HWND hwnd = nullptr;
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swapchain = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    UINT rtvStep = 0;
    ID3D12Resource* buffers[kBuffers] = {};
    ID3D12CommandAllocator* allocators[kBuffers] = {};
    UINT64 bufferFence[kBuffers] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0;
    bool resizePending = false;
    UINT width = 1280, height = 720;
    long keyDowns = 0, mouseMoves = 0;
    // --second-queue
    ID3D12CommandQueue* queue2 = nullptr;
    ID3D12CommandAllocator* alloc2 = nullptr;
    ID3D12GraphicsCommandList* list2 = nullptr;   // пустой закрытый список
    ID3D12Fence* fence2 = nullptr;
    UINT64 fence2Value = 0;
};
Host h;

constexpr UINT kExtraBuffers = 2;
struct Extra {   // --second-swapchain
    HWND hwnd = nullptr;
    IDXGISwapChain3* swapchain = nullptr;
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    ID3D12Resource* buffers[kExtraBuffers] = {};
    ID3D12CommandAllocator* allocators[kExtraBuffers] = {};
    UINT64 bufferFence[kExtraBuffers] = {};
    ID3D12GraphicsCommandList* list = nullptr;
};
Extra g_extra;

template <class T> void SafeRelease(T*& p)
{
    if (p) { p->Release(); p = nullptr; }
}

bool Check(HRESULT hr, const char* what)
{
    if (SUCCEEDED(hr)) return true;
    std::printf("ОШИБКА: %s -> 0x%08lX\n", what, static_cast<unsigned long>(hr));
    return false;
}

void WaitFence(UINT64 value)
{
    if (h.fence->GetCompletedValue() >= value) return;
    h.fence->SetEventOnCompletion(value, h.fenceEvent);
    WaitForSingleObject(h.fenceEvent, 5000);
}
void WaitIdle()
{
    h.queue->Signal(h.fence, ++h.fenceValue);
    WaitFence(h.fenceValue);
}

void CreateTargets()
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    h.swapchain->GetDesc1(&desc);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = h.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kBuffers && i < desc.BufferCount; ++i) {
        h.swapchain->GetBuffer(i, IID_PPV_ARGS(&h.buffers[i]));
        h.device->CreateRenderTargetView(h.buffers[i], nullptr, rtv);
        rtv.ptr += h.rtvStep;
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED && h.swapchain) {
            h.width = LOWORD(lp);
            h.height = HIWORD(lp);
            h.resizePending = true;
        }
        return 0;
    case WM_KEYDOWN: ++h.keyDowns; return 0;
    case WM_MOUSEMOVE: ++h.mouseMoves; return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    default: return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool InitD3D(bool warp)
{
    IDXGIFactory4* factory = nullptr;
    if (!Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1")) return false;
    IDXGIAdapter* adapter = nullptr;
    if (warp && !Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter")) return false;
    HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&h.device));
    SafeRelease(adapter);
    if (!Check(hr, "D3D12CreateDevice")) return false;

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!Check(h.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&h.queue)), "CreateCommandQueue")) return false;

    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = h.width;
    sd.Height = h.height;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kBuffers;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = nullptr;
    if (!Check(factory->CreateSwapChainForHwnd(h.queue, h.hwnd, &sd, nullptr, nullptr, &sc1), "CreateSwapChainForHwnd"))
        return false;
    factory->MakeWindowAssociation(h.hwnd, DXGI_MWA_NO_ALT_ENTER);
    sc1->QueryInterface(IID_PPV_ARGS(&h.swapchain));
    sc1->Release();
    factory->Release();

    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kBuffers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (!Check(h.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h.rtvHeap)), "CreateDescriptorHeap")) return false;
    h.rtvStep = h.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (auto*& a : h.allocators)
        if (!Check(h.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)), "CreateCommandAllocator"))
            return false;
    if (!Check(h.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, h.allocators[0], nullptr, IID_PPV_ARGS(&h.list)),
               "CreateCommandList"))
        return false;
    h.list->Close();
    if (!Check(h.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.fence)), "CreateFence")) return false;
    h.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CreateTargets();
    return true;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    list->ResourceBarrier(1, &b);
}
void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) { Barrier(h.list, r, from, to); }

bool InitSecondQueue()
{
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!Check(h.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&h.queue2)), "CreateCommandQueue (2)")) return false;
    if (!Check(h.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&h.alloc2)), "allocator (2)"))
        return false;
    if (!Check(h.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, h.alloc2, nullptr, IID_PPV_ARGS(&h.list2)),
               "CreateCommandList (2)"))
        return false;
    h.list2->Close();
    if (!Check(h.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&h.fence2)), "CreateFence (2)")) return false;
    std::printf("вторая DIRECT-очередь %p (основная %p)\n", static_cast<void*>(h.queue2), static_cast<void*>(h.queue));
    return true;
}

void SubmitSecondQueue()
{
    if (!h.queue2 || h.fence2->GetCompletedValue() < h.fence2Value) return;   // прошлый пустой список ещё идёт
    ID3D12CommandList* lists[] = {h.list2};
    h.queue2->ExecuteCommandLists(1, lists);
    h.queue2->Signal(h.fence2, ++h.fence2Value);
}

LRESULT CALLBACK ExtraProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) { return DefWindowProcW(hwnd, msg, wp, lp); }

bool InitSecondSwapchain()
{
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = &ExtraProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"FC27OverlayTestHostExtra";
    RegisterClassExW(&wc);
    // Окно с владельцем (как служебные окна игр): оверлей не должен выбрать его swapchain.
    g_extra.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"second swapchain", WS_OVERLAPPED | WS_CAPTION, 1460, 120,
                             340, 240, h.hwnd, nullptr, wc.hInstance, nullptr);
    if (!g_extra.hwnd) return false;
    ShowWindow(g_extra.hwnd, SW_SHOWNOACTIVATE);
    IDXGIFactory4* factory = nullptr;
    if (!Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1 (2)")) return false;
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = 320;
    sd.Height = 200;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kExtraBuffers;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = nullptr;
    const bool ok = Check(factory->CreateSwapChainForHwnd(h.queue, g_extra.hwnd, &sd, nullptr, nullptr, &sc1), "swapchain (2)");
    factory->Release();
    if (!ok) return false;
    sc1->QueryInterface(IID_PPV_ARGS(&g_extra.swapchain));
    sc1->Release();
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kExtraBuffers, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (!Check(h.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_extra.rtvHeap)), "RTV heap (2)")) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_extra.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kExtraBuffers; ++i) {
        g_extra.swapchain->GetBuffer(i, IID_PPV_ARGS(&g_extra.buffers[i]));
        h.device->CreateRenderTargetView(g_extra.buffers[i], nullptr, rtv);
        rtv.ptr += h.rtvStep;
        if (!Check(h.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_extra.allocators[i])),
                   "allocator (2)"))
            return false;
    }
    if (!Check(h.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_extra.allocators[0], nullptr, IID_PPV_ARGS(&g_extra.list)),
               "CreateCommandList (2)"))
        return false;
    g_extra.list->Close();
    std::printf("второй swapchain %p, окно %p (владелец %p)\n", static_cast<void*>(g_extra.swapchain), static_cast<void*>(g_extra.hwnd),
                static_cast<void*>(h.hwnd));
    return true;
}

void PresentSecondSwapchain(int frame)
{
    if (!g_extra.swapchain) return;
    const UINT index = g_extra.swapchain->GetCurrentBackBufferIndex();
    WaitFence(g_extra.bufferFence[index]);
    g_extra.allocators[index]->Reset();
    g_extra.list->Reset(g_extra.allocators[index], nullptr);
    Barrier(g_extra.list, g_extra.buffers[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_extra.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(index) * h.rtvStep;
    const float color[4] = {0.5f + 0.3f * static_cast<float>(frame % 60) / 60.0f, 0.2f, 0.1f, 1.0f};
    g_extra.list->ClearRenderTargetView(rtv, color, 0, nullptr);
    Barrier(g_extra.list, g_extra.buffers[index], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    g_extra.list->Close();
    ID3D12CommandList* lists[] = {g_extra.list};
    h.queue->ExecuteCommandLists(1, lists);
    g_extra.swapchain->Present(0, 0);
    h.queue->Signal(h.fence, ++h.fenceValue);
    g_extra.bufferFence[index] = h.fenceValue;
}

void ReleaseSecondSwapchain()
{
    for (auto*& b : g_extra.buffers) SafeRelease(b);
    for (auto*& a : g_extra.allocators) SafeRelease(a);
    SafeRelease(g_extra.list);
    SafeRelease(g_extra.rtvHeap);
    SafeRelease(g_extra.swapchain);
    if (g_extra.hwnd) DestroyWindow(g_extra.hwnd);
    g_extra.hwnd = nullptr;
}

// --chain-at: чужой перехват поверх оверлея (как у других оверлеев).
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn g_chainPrevPresent = nullptr;
WNDPROC g_chainPrevProc = nullptr;
long g_chainPresents = 0, g_chainMessages = 0;

HRESULT STDMETHODCALLTYPE ChainPresent(IDXGISwapChain* self, UINT sync, UINT flags)
{
    ++g_chainPresents;
    return g_chainPrevPresent(self, sync, flags);
}

LRESULT CALLBACK ChainProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ++g_chainMessages;
    return CallWindowProcW(g_chainPrevProc, hwnd, msg, wp, lp);
}

void ChainHooks(int frame)
{
    void** slot = &(*reinterpret_cast<void***>(h.swapchain))[8];
    DWORD old = 0;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    g_chainPrevPresent = reinterpret_cast<PresentFn>(*slot);
    *slot = reinterpret_cast<void*>(&ChainPresent);
    VirtualProtect(slot, sizeof(void*), old, &old);
    g_chainPrevProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(h.hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&ChainProc)));
    std::printf("кадр %d: хост перехватил Present (было %p) и WndProc (было %p)\n", frame,
                reinterpret_cast<void*>(g_chainPrevPresent), reinterpret_cast<void*>(g_chainPrevProc));
}

// Состояние оверлея по объектам протокола с лаунчером.
const char* OverlayState()
{
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, (L"Local\\FC27LiveEditorOverlay_" + pid).c_str())) {
        CloseHandle(m);
        return "активен (мьютекс)";
    }
    if (HANDLE e = OpenEventW(SYNCHRONIZE, FALSE, (L"Local\\FC27LiveEditorReinit_" + pid).c_str())) {
        CloseHandle(e);
        return "выключен, ждёт сигнала (событие)";
    }
    return "нет";
}

void SignalReinit(int frame)
{
    const std::wstring name = L"Local\\FC27LiveEditorReinit_" + std::to_wstring(GetCurrentProcessId());
    HANDLE e = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
    if (!e) {
        std::printf("кадр %d: событие повторного включения не найдено (ошибка %lu), оверлей: %s\n", frame, GetLastError(),
                    OverlayState());
        return;
    }
    const BOOL ok = SetEvent(e);
    CloseHandle(e);
    std::printf("кадр %d: SetEvent(повторное включение) -> %d\n", frame, ok);
}

// Копирует буфер index (уже показанный, вместе с оверлеем) в BMP. Flip discard не гарантирует содержимое
// после Present, но на практике оно сохраняется до следующего использования буфера.
bool SaveScreenshot(UINT index, const std::wstring& path)
{
    WaitIdle();
    ID3D12Resource* src = h.buffers[index];
    D3D12_RESOURCE_DESC desc = src->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
    UINT64 total = 0;
    h.device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = total;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = nullptr;
    if (!Check(h.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&readback)),
               "readback buffer"))
        return false;
    h.allocators[index]->Reset();
    h.list->Reset(h.allocators[index], nullptr);
    Barrier(src, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION from = {src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    from.SubresourceIndex = 0;
    h.list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
    Barrier(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    h.list->Close();
    ID3D12CommandList* lists[] = {h.list};
    h.queue->ExecuteCommandLists(1, lists);
    WaitIdle();

    const UINT w = fp.Footprint.Width, ht = fp.Footprint.Height;
    std::vector<unsigned char> pixels(static_cast<size_t>(w) * ht * 4);
    unsigned char* mapped = nullptr;
    D3D12_RANGE range = {0, static_cast<SIZE_T>(total)};
    if (!Check(readback->Map(0, &range, reinterpret_cast<void**>(&mapped)), "Map")) { readback->Release(); return false; }
    for (UINT y = 0; y < ht; ++y) {
        const unsigned char* row = mapped + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch;
        unsigned char* out = pixels.data() + static_cast<size_t>(ht - 1 - y) * w * 4;   // BMP снизу вверх
        for (UINT x = 0; x < w; ++x) {
            out[x * 4 + 0] = row[x * 4 + 2];
            out[x * 4 + 1] = row[x * 4 + 1];
            out[x * 4 + 2] = row[x * 4 + 0];
            out[x * 4 + 3] = 255;
        }
    }
    D3D12_RANGE none = {0, 0};
    readback->Unmap(0, &none);
    readback->Release();

    BITMAPFILEHEADER bf = {};
    BITMAPINFOHEADER bi = {};
    bi.biSize = sizeof(bi);
    bi.biWidth = static_cast<LONG>(w);
    bi.biHeight = static_cast<LONG>(ht);
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    bf.bfType = 0x4D42;
    bf.bfOffBits = sizeof(bf) + sizeof(bi);
    bf.bfSize = static_cast<DWORD>(bf.bfOffBits + pixels.size());
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) { std::printf("ОШИБКА: не открыть файл скриншота\n"); return false; }
    std::fwrite(&bf, sizeof(bf), 1, f);
    std::fwrite(&bi, sizeof(bi), 1, f);
    std::fwrite(pixels.data(), 1, pixels.size(), f);
    std::fclose(f);
    std::printf("скриншот %ux%u (буфер %u) сохранён\n", w, ht, index);
    return true;
}

void PostKey(UINT vk)
{
    const LPARAM scan = static_cast<LPARAM>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC)) << 16;
    const LPARAM ext = (vk == VK_INSERT || vk == VK_END) ? (1 << 24) : 0;
    PostMessageW(h.hwnd, WM_KEYDOWN, vk, 1 | scan | ext);
    PostMessageW(h.hwnd, WM_KEYUP, vk, static_cast<LPARAM>(1 | scan | ext | (1u << 30) | (1u << 31)));
}

bool Parse(int argc, wchar_t** argv, Options& o)
{
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto next = [&]() -> const wchar_t* { return i + 1 < argc ? argv[++i] : L""; };
        if (a == L"--dll") o.dll = next();
        else if (a == L"--dll2") o.dll2 = next();
        else if (a == L"--frames") o.frames = _wtoi(next());
        else if (a == L"--load-at") o.loadAt = _wtoi(next());
        else if (a == L"--toggle-at") o.toggleAt.push_back(_wtoi(next()));
        else if (a == L"--resize-at") o.resizeAt = _wtoi(next());
        else if (a == L"--resize-count") o.resizeCount = static_cast<UINT>(_wtoi(next()));
        else if (a == L"--unload-at") o.unloadAt.push_back(_wtoi(next()));
        else if (a == L"--reinit-at") o.reinitAt.push_back(_wtoi(next()));
        else if (a == L"--second-queue") o.secondQueue = true;
        else if (a == L"--second-queue-last") o.secondQueue = o.secondQueueLast = true;
        else if (a == L"--second-swapchain") o.secondSwapchain = true;
        else if (a == L"--resize1") o.resize1 = true;
        else if (a == L"--chain-at") o.chainAt = _wtoi(next());
        else if (a == L"--screenshot") o.screenshot = next();
        else if (a == L"--screenshot-at") o.screenshotAt = _wtoi(next());
        else if (a == L"--warp") o.warp = true;
        else if (a == L"--vsync") o.vsync = static_cast<UINT>(_wtoi(next()));
        else { std::printf("неизвестный аргумент: %ls\n", a.c_str()); return false; }
    }
    if (o.screenshotAt < 0) o.screenshotAt = o.frames - 1;
    return o.frames > 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    SetConsoleOutputCP(CP_UTF8);
    Options o;
    if (!Parse(argc, argv, o)) return 2;

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = &WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"FC27OverlayTestHost";
    RegisterClassExW(&wc);
    RECT r = {0, 0, static_cast<LONG>(h.width), static_cast<LONG>(h.height)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    h.hwnd = CreateWindowExW(0, wc.lpszClassName, L"FC27 overlay test host", WS_OVERLAPPEDWINDOW, 100, 100, r.right - r.left,
                             r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!h.hwnd) return 3;
    ShowWindow(h.hwnd, SW_SHOW);
    if (!InitD3D(o.warp)) return 4;
    std::printf("D3D12 готов (%s), %ux%u, буферов %u\n", o.warp ? "WARP" : "GPU", h.width, h.height, kBuffers);
    if (o.secondQueue && !InitSecondQueue()) return 4;
    if (o.secondSwapchain && !InitSecondSwapchain()) return 4;

    const wchar_t* dllName = nullptr;
    if (!o.dll.empty()) {
        const size_t slash = o.dll.find_last_of(L"\\/");
        dllName = o.dll.c_str() + (slash == std::wstring::npos ? 0 : slash + 1);
    }
    bool quit = false;
    int frame = 0;
    for (; frame < o.frames && !quit; ++frame) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) quit = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit) break;
        if (frame == o.loadAt && !o.dll.empty()) {
            HMODULE m = LoadLibraryW(o.dll.c_str());
            std::printf("кадр %d: LoadLibrary -> %p (ошибка %lu)\n", frame, static_cast<void*>(m), m ? 0 : GetLastError());
        }
        if (frame == o.loadAt + 30 && !o.dll2.empty()) {
            HMODULE m = LoadLibraryW(o.dll2.c_str());
            std::printf("кадр %d: LoadLibrary (копия) -> %p\n", frame, static_cast<void*>(m));
        }
        if (frame == o.chainAt) ChainHooks(frame);
        for (int t : o.toggleAt)
            if (t == frame) {
                PostKey(VK_INSERT);
                PostMessageW(h.hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(300, 220));
                std::printf("кадр %d: Insert\n", frame);
            }
        if (frame == o.resizeAt) {
            std::printf("кадр %d: изменение размера окна\n", frame);
            SetWindowPos(h.hwnd, nullptr, 0, 0, 1040, 640, SWP_NOMOVE | SWP_NOZORDER);
        }
        for (int u : o.unloadAt)
            if (u == frame) {
                PostKey(VK_END);
                std::printf("кадр %d: End\n", frame);
            }
        for (int ri : o.reinitAt)
            if (ri == frame) {
                std::printf("кадр %d: оверлей %s\n", frame, OverlayState());
                SignalReinit(frame);
            }
        if (h.resizePending) {
            h.resizePending = false;
            WaitIdle();
            for (auto*& b : h.buffers) SafeRelease(b);
            HRESULT hr = S_OK;
            if (o.resize1) {
                const UINT count = o.resizeCount ? o.resizeCount : kBuffers;
                std::vector<UINT> masks(count, 1);   // одна видеокарта: узел 0
                std::vector<IUnknown*> queues(count, h.queue);
                hr = h.swapchain->ResizeBuffers1(o.resizeCount, h.width, h.height, DXGI_FORMAT_UNKNOWN, 0, masks.data(),
                                                 queues.data());
            } else {
                hr = h.swapchain->ResizeBuffers(o.resizeCount, h.width, h.height, DXGI_FORMAT_UNKNOWN, 0);
            }
            std::printf("кадр %d: ResizeBuffers%s %ux%u -> 0x%08lX\n", frame, o.resize1 ? "1" : "", h.width, h.height,
                        static_cast<unsigned long>(hr));
            if (FAILED(hr)) return 5;
            CreateTargets();
        }

        const UINT index = h.swapchain->GetCurrentBackBufferIndex();
        WaitFence(h.bufferFence[index]);
        h.allocators[index]->Reset();
        h.list->Reset(h.allocators[index], nullptr);
        Barrier(h.buffers[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = h.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(index) * h.rtvStep;
        const float pulse = 0.25f + 0.15f * static_cast<float>((frame % 120)) / 120.0f;
        const float color[4] = {0.10f, pulse, 0.45f, 1.0f};
        h.list->ClearRenderTargetView(rtv, color, 0, nullptr);
        Barrier(h.buffers[index], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        h.list->Close();
        PresentSecondSwapchain(frame);
        if (!o.secondQueueLast) SubmitSecondQueue();
        ID3D12CommandList* lists[] = {h.list};
        h.queue->ExecuteCommandLists(1, lists);
        if (o.secondQueueLast) SubmitSecondQueue();
        HRESULT hr = h.swapchain->Present(o.vsync, 0);
        if (FAILED(hr)) { std::printf("ОШИБКА Present 0x%08lX\n", static_cast<unsigned long>(hr)); return 6; }
        h.queue->Signal(h.fence, ++h.fenceValue);
        h.bufferFence[index] = h.fenceValue;
        if (!o.screenshot.empty() && frame == o.screenshotAt) SaveScreenshot(index, o.screenshot);
    }
    WaitIdle();
    const bool loaded = dllName && GetModuleHandleW(dllName) != nullptr;
    std::printf("кадров: %d; WM_KEYDOWN дошло до хоста: %ld, WM_MOUSEMOVE: %ld; DLL в процессе: %s; оверлей: %s\n", frame,
                h.keyDowns, h.mouseMoves, dllName ? (loaded ? "да" : "нет") : "-", OverlayState());
    if (o.chainAt >= 0) std::printf("через перехват хоста: Present %ld, сообщений %ld\n", g_chainPresents, g_chainMessages);
    if (h.queue2) {
        h.queue2->Signal(h.fence2, ++h.fence2Value);
        if (h.fence2->GetCompletedValue() < h.fence2Value) {
            h.fence2->SetEventOnCompletion(h.fence2Value, h.fenceEvent);
            WaitForSingleObject(h.fenceEvent, 5000);
        }
    }
    ReleaseSecondSwapchain();
    SafeRelease(h.list2);
    SafeRelease(h.alloc2);
    SafeRelease(h.fence2);
    SafeRelease(h.queue2);

    for (auto*& b : h.buffers) SafeRelease(b);
    for (auto*& a : h.allocators) SafeRelease(a);
    SafeRelease(h.list);
    SafeRelease(h.fence);
    SafeRelease(h.rtvHeap);
    SafeRelease(h.swapchain);
    SafeRelease(h.queue);
    SafeRelease(h.device);
    if (h.fenceEvent) CloseHandle(h.fenceEvent);
    DestroyWindow(h.hwnd);
    return 0;
}
