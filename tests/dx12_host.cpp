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
//   --input-probe        проверка блокировки ввода (своё расписание, ~690 кадров): хост опрашивает DirectInput8
//                        (клавиатура и мышь, DISCL_NONEXCLUSIVE|DISCL_BACKGROUND), GetAsyncKeyState, GetKeyState,
//                        GetKeyboardState, XInputGetState, сырой ввод (RIDEV_INPUTSINK: GetRawInputBuffer и WM_INPUT)
//                        и шлёт SendInput (F24 и щелчок ЛКМ внутри окна хоста) при закрытом и открытом меню,
//                        до и после End/повторного включения. Печатает число ненулевых наблюдений по фазам.
//                        DirectInput: интерфейсы W (клавиатура, мышь) и A (клавиатура), GetDeviceData с буфером и
//                        GetDeviceData(nullptr, INFINITE, DIGDD_PEEK). По логу оверлея проверяется, что ImGui при
//                        открытом меню получил нажатия клавиш и кнопок мыши. XInput без контроллера проверяется
//                        только по перехвату начала функций.
//                        Курсор, передний план и TOPMOST окна по окончании восстанавливаются.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>
#include <xinput.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    bool inputProbe = false;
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

void ProbeMessage(UINT msg, WPARAM wp, LPARAM lp);   // --input-probe

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    ProbeMessage(msg, wp, lp);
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

// ---- --input-probe ---------------------------------------------------------------------------------
// Свои GUID и форматы данных (как c_dfDIKeyboard / c_dfDIMouse2): без dinput8.lib и dxguid.lib.
constexpr GUID kIidDirectInput8W = {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kIidDirectInput8A = {0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kGuidSysMouse = {0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidSysKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidKey = {0x55728220, 0xD33C, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidXAxis = {0xA36D02E0, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidYAxis = {0xA36D02E1, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidZAxis = {0xA36D02E2, 0xC9F3, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

DIOBJECTDATAFORMAT g_kbObjects[256];
DIDATAFORMAT g_kbFormat;
DIOBJECTDATAFORMAT g_mouseObjects[11];
DIDATAFORMAT g_mouseFormat;

void BuildFormats()
{
    for (DWORD i = 0; i < 256; ++i) g_kbObjects[i] = {&kGuidKey, i, 0x8000000Cu | (i << 8), 0};
    g_kbFormat = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_RELAXIS, 256, 256, g_kbObjects};
    g_mouseObjects[0] = {&kGuidXAxis, 0, 0x00FFFF03u, 0};
    g_mouseObjects[1] = {&kGuidYAxis, 4, 0x00FFFF03u, 0};
    g_mouseObjects[2] = {&kGuidZAxis, 8, 0x80FFFF03u, 0};
    for (DWORD i = 0; i < 8; ++i) g_mouseObjects[3 + i] = {nullptr, 12 + i, i < 2 ? 0x00FFFF0Cu : 0x80FFFF0Cu, 0};
    g_mouseFormat = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_RELAXIS, sizeof(DIMOUSESTATE2), 11, g_mouseObjects};
}

enum Api {
    kDiKeyboard, kDiMouse, kDiBufPress, kDiBufRelease, kDiPeek, kDiAKeyboard, kDiABufPress, kDiABufRelease, kAsyncKey, kKeyState, kKeyboardState, kXInput,
    kRawBufPress, kRawBufRelease, kRawBufMouse, kRawBufMouseUp, kRawMsgPress, kRawMsgRelease, kRawMsgMouse, kRawMsgMouseUp,
    kWmKeyDown, kWmKeyUp, kWmLButtonDown, kWmLButtonUp, kSetCursorPos, kClipCursor, kApiCount
};
const char* const kApiNames[kApiCount] = {
    "DI GetDeviceState клавиатура (кадры)",
    "DI GetDeviceState мышь (кадры)",
    "DI GetDeviceData нажатия/движение",
    "DI GetDeviceData отпускания",
    "DI GetDeviceData(nullptr, PEEK) > 0",
    "DI8A GetDeviceState клав. (кадры)",
    "DI8A GetDeviceData нажатия",
    "DI8A GetDeviceData отпускания",
    "GetAsyncKeyState(F24) (кадры)",
    "GetKeyState(F24) (кадры)",
    "GetKeyboardState F24/ЛКМ (кадры)",
    "XInputGetState ненулевой (кадры)",
    "GetRawInputBuffer F24 нажатие",
    "GetRawInputBuffer F24 отпускание",
    "GetRawInputBuffer мышь движ/нажат",
    "GetRawInputBuffer мышь отпуск ЛКМ",
    "GetRawInputData F24 нажатие",
    "GetRawInputData F24 отпускание",
    "GetRawInputData мышь движ/нажат",
    "GetRawInputData мышь отпуск ЛКМ",
    "WM_KEYDOWN(F24) в WndProc хоста",
    "WM_KEYUP(F24) в WndProc хоста",
    "WM_LBUTTONDOWN в WndProc хоста",
    "WM_LBUTTONUP в WndProc хоста",
    "SetCursorPos сработал",
    "ClipCursor сработал",
};
// Фазы «открыто» (B, E): игра (хост) должна видеть 0 по всем API, в том числе 0 отпусканий DirectInput: F24 и ЛКМ
// нажаты и отпущены уже при открытом меню, нажатия игра не видела, значит, и отпусканий быть не должно.
// Отпускание клавиши, зажатой до открытия меню, проверяется отдельно в фазах H1/H2 (должно дойти, ровно одно).
// Ненулевыми при закрытом меню должны быть все, кроме XInput (контроллера может не быть) и буфера клавиатуры A:
// вторая клавиатура DirectInput в процессе буферных событий не получает и без оверлея (проверено), её
// GetDeviceState работает. При открытом меню нули обязательны и для них.
constexpr bool SeenWhenClosed(int api) { return api != kXInput && api != kDiABufPress && api != kDiABufRelease; }

enum PhaseKind { kClosed, kOpen, kHold };
struct Phase {
    const char* name;
    int from, to;
    PhaseKind kind;
    long count[kApiCount];
};
Phase g_phases[] = {
    {"A закрыто", 60, 108, kClosed, {}},
    {"H1 удерж.DI", 110, 140, kHold, {}},
    {"B открыто", 143, 239, kOpen, {}},
    {"C закрыто", 250, 339, kClosed, {}},
    {"D после End", 360, 439, kClosed, {}},
    {"H2 удерж.RAW", 488, 520, kHold, {}},
    {"E открыто(2)", 523, 589, kOpen, {}},
    {"F закрыто", 600, 679, kClosed, {}},
};
// Сырой ввод — регистрация на процесс: своя регистрация хоста заменяет внутреннюю регистрацию DirectInput8
// (устройства DI перестают получать данные). Поэтому DirectInput проверяется в отдельных раундах: регистрация
// хоста снимается, устройства DI захватываются заново, после раунда регистрация хоста возвращается.
enum Mode { kModeMessage, kModeBuffer, kModeDirectInput };
struct Round {
    int frame;
    Mode mode;          // kModeBuffer: сырой ввод читается GetRawInputBuffer (WM_INPUT не выбирается); kModeMessage — через WM_INPUT
    int release = 0;    // удержание: F24 и ЛКМ нажаты до Insert, отпускаются в этом кадре при открытом меню
};
const Round kRounds[] = {
    {62, kModeMessage},  {78, kModeBuffer},  {90, kModeDirectInput},                           // A
    {110, kModeDirectInput, 135},                                                              // H1 (Insert 120)
    {145, kModeMessage}, {165, kModeBuffer}, {185, kModeDirectInput}, {210, kModeMessage},     // B
    {252, kModeMessage}, {275, kModeBuffer}, {300, kModeDirectInput},                          // C
    {362, kModeMessage}, {385, kModeBuffer}, {410, kModeDirectInput},                          // D
    {490, kModeMessage, 515},                                                                  // H2 (Insert 500)
    {525, kModeMessage}, {545, kModeBuffer}, {565, kModeDirectInput},                          // E
    {602, kModeMessage}, {625, kModeBuffer}, {650, kModeDirectInput},                          // F
};
constexpr int kRoundSpan = 16;
const int kHoldCheckFrames[] = {140, 520};   // конец H1/H2: что «видит» игра зажатым после отпускания в меню
constexpr int kDiSettle = 2;   // кадров между повторным захватом DI и событиями
constexpr int kWarmupFrame = 40;
constexpr int kProbeFrames = 690;
const int kPrologueFrames[] = {200, 400, 560};   // фазы B, D, E

struct Prologue {
    const char* name;
    const BYTE* code = nullptr;
    BYTE original[8] = {};
    bool changed[3] = {};
};

struct ProbeState {
    bool enabled = false;
    Phase* phase = nullptr;
    IDirectInput8W* di = nullptr;
    IDirectInputDevice8W* kb = nullptr;
    IDirectInputDevice8W* mouse = nullptr;
    IDirectInput8A* diA = nullptr;
    IDirectInputDevice8A* kbA = nullptr;
    XInputGetStateFn xget = nullptr;
    bool raw = false;
    POINT savedCursor = {};
    HWND savedForeground = nullptr;
    bool keyDown = false, buttonDown = false;
    int clicks = 0, clicksSkipped = 0, xinputConnected = 0;
    int bufferUntil = -1;
    std::vector<Prologue> prologues;
    // Что зажато с точки зрения каждого пути ввода «игры» (по событиям, которые до неё дошли).
    bool hold = false;              // текущее нажатие — удержание (F23/ПКМ)
    int diHeld = 0;                 // клавиши в буфере DI клавиатуры (нажатия минус отпускания)
    int diAHeld = 0;                // то же для клавиатуры через интерфейс A
    bool diButton = false;          // ПКМ в буфере DI мыши
    bool rawKey = false, rawButton = false;   // F23 / ПКМ: WM_INPUT + GetRawInputData
    bool wmKey = false, wmButton = false;     // F23 / ПКМ: WM_KEYDOWN/UP, WM_RBUTTONDOWN/UP
    struct Held {
        int frame;
        int diHeld, diAHeld;
        bool diButton, rawKey, rawButton, wmKey, wmButton;
    };
    std::vector<Held> holds;
};
ProbeState p;

void Count(Api api)
{
    if (p.phase) ++p.phase->count[api];
}

void ClassifyRaw(const RAWINPUT& ri, bool message)
{
    if (ri.header.dwType == RIM_TYPEKEYBOARD && ri.data.keyboard.VKey == VK_F24) {
        const bool up = (ri.data.keyboard.Flags & RI_KEY_BREAK) != 0;
        Count(message ? (up ? kRawMsgRelease : kRawMsgPress) : (up ? kRawBufRelease : kRawBufPress));
    } else if (ri.header.dwType == RIM_TYPEKEYBOARD && ri.data.keyboard.VKey == VK_F23) {
        if (message) p.rawKey = (ri.data.keyboard.Flags & RI_KEY_BREAK) == 0;
    } else if (ri.header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE& m = ri.data.mouse;
        constexpr USHORT downs = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN |
                                 RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_WHEEL;
        if (m.lLastX || m.lLastY || (m.usButtonFlags & downs)) Count(message ? kRawMsgMouse : kRawBufMouse);
        if (m.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP) Count(message ? kRawMsgMouseUp : kRawBufMouseUp);
        if (message && (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)) p.rawButton = true;
        if (message && (m.usButtonFlags & RI_MOUSE_RIGHT_BUTTON_UP)) p.rawButton = false;
    }
}

void ProbeMessage(UINT msg, WPARAM wp, LPARAM lp)
{
    if (!p.enabled) return;
    if (msg == WM_KEYDOWN && wp == VK_F24) Count(kWmKeyDown);
    if (msg == WM_KEYUP && wp == VK_F24) Count(kWmKeyUp);
    if (msg == WM_LBUTTONDOWN) Count(kWmLButtonDown);
    if (msg == WM_LBUTTONUP) Count(kWmLButtonUp);
    if (msg == WM_KEYDOWN && wp == VK_F23) p.wmKey = true;
    if (msg == WM_KEYUP && wp == VK_F23) p.wmKey = false;
    if (msg == WM_RBUTTONDOWN) p.wmButton = true;
    if (msg == WM_RBUTTONUP) p.wmButton = false;
    if (msg == WM_INPUT) {
        RAWINPUT ri = {};
        UINT size = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1))
            ClassifyRaw(ri, true);
    }
}

void AddPrologue(const char* name, const void* code)
{
    if (!code) {
        std::printf("probe: %s не найден\n", name);
        return;
    }
    Prologue pr;
    pr.name = name;
    pr.code = static_cast<const BYTE*>(code);
    std::memcpy(pr.original, pr.code, sizeof(pr.original));
    p.prologues.push_back(pr);
}

template <class Device> bool SetupDevice(Device* device, const DIDATAFORMAT* format, const char* what)
{
    DIPROPDWORD buffer = {};
    buffer.diph.dwSize = sizeof(DIPROPDWORD);
    buffer.diph.dwHeaderSize = sizeof(DIPROPHEADER);
    buffer.diph.dwHow = DIPH_DEVICE;
    buffer.dwData = 64;
    return Check(device->SetDataFormat(format), what) &&
           Check(device->SetCooperativeLevel(h.hwnd, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND), what) &&
           Check(device->SetProperty(DIPROP_BUFFERSIZE, &buffer.diph), what) && Check(device->Acquire(), what);
}

bool RegisterRaw(bool on)
{
    const DWORD flags = on ? DWORD{RIDEV_INPUTSINK} : DWORD{RIDEV_REMOVE};
    HWND target = on ? h.hwnd : nullptr;
    RAWINPUTDEVICE rid[2] = {{1, 6, flags, target}, {1, 2, flags, target}};   // клавиатура, мышь
    return RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE)) != FALSE;
}

void Reacquire()
{
    for (IDirectInputDevice8W* d : {p.kb, p.mouse}) {
        d->Unacquire();
        d->Acquire();
    }
    if (p.kbA) {
        p.kbA->Unacquire();
        p.kbA->Acquire();
    }
}

// До загрузки DLL: оверлей находит уже загруженные dinput8.dll и xinput1_4.dll.
bool InitProbe()
{
    BuildFormats();
    HMODULE dinput = LoadLibraryW(L"dinput8.dll");
    const auto create = dinput ? reinterpret_cast<DirectInput8CreateFn>(GetProcAddress(dinput, "DirectInput8Create")) : nullptr;
    if (!create) { std::printf("ОШИБКА: dinput8.dll недоступен\n"); return false; }
    if (!Check(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, kIidDirectInput8W, reinterpret_cast<void**>(&p.di), nullptr),
               "DirectInput8Create"))
        return false;
    if (!Check(p.di->CreateDevice(kGuidSysKeyboard, &p.kb, nullptr), "CreateDevice(клавиатура)") ||
        !SetupDevice(p.kb, &g_kbFormat, "DI клавиатура") ||
        !Check(p.di->CreateDevice(kGuidSysMouse, &p.mouse, nullptr), "CreateDevice(мышь)") ||
        !SetupDevice(p.mouse, &g_mouseFormat, "DI мышь"))
        return false;
    // Интерфейс A: отдельная клавиатура (свой буфер и своё «видела нажатым» в оверлее).
    if (!Check(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, kIidDirectInput8A, reinterpret_cast<void**>(&p.diA), nullptr),
               "DirectInput8Create (A)") ||
        !Check(p.diA->CreateDevice(kGuidSysKeyboard, &p.kbA, nullptr), "CreateDevice(клавиатура A)") ||
        !SetupDevice(p.kbA, &g_kbFormat, "DI клавиатура A"))
        return false;
    HMODULE xinput = LoadLibraryW(L"xinput1_4.dll");
    if (xinput) p.xget = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xinput, "XInputGetState"));
    p.raw = RegisterRaw(true);
    if (!p.raw) std::printf("ОШИБКА: RegisterRawInputDevices (ошибка %lu)\n", GetLastError());

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    for (const char* name : {"GetAsyncKeyState", "GetKeyState", "GetKeyboardState", "GetRawInputData", "GetRawInputBuffer",
                             "SetCursorPos", "ClipCursor"})
        AddPrologue(name, reinterpret_cast<const void*>(GetProcAddress(user32, name)));
    if (xinput) {
        AddPrologue("XInputGetState", reinterpret_cast<const void*>(GetProcAddress(xinput, "XInputGetState")));
        AddPrologue("XInputGetStateEx(#100)", reinterpret_cast<const void*>(GetProcAddress(xinput, MAKEINTRESOURCEA(100))));
        AddPrologue("XInputGetKeystroke", reinterpret_cast<const void*>(GetProcAddress(xinput, "XInputGetKeystroke")));
    }
    void** kbv = *reinterpret_cast<void***>(p.kb);
    void** mv = *reinterpret_cast<void***>(p.mouse);
    AddPrologue("DI8W GetDeviceState", kbv[9]);
    AddPrologue("DI8W GetDeviceData", kbv[10]);
    if (mv[9] != kbv[9]) AddPrologue("DI8W GetDeviceState (мышь)", mv[9]);
    void** av = *reinterpret_cast<void***>(p.kbA);
    if (av[9] != kbv[9]) AddPrologue("DI8A GetDeviceState", av[9]);
    if (av[10] != kbv[10]) AddPrologue("DI8A GetDeviceData", av[10]);
    std::printf("probe: у DI8A GetDeviceState/GetDeviceData адреса %s, чем у W\n",
                av[9] == kbv[9] && av[10] == kbv[10] ? "те же" : "другие");

    GetCursorPos(&p.savedCursor);
    p.savedForeground = GetForegroundWindow();
    // Поверх других окон: щелчок внутри окна хоста не должен попасть в чужое окно (проверяется и WindowFromPoint).
    SetWindowPos(h.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    p.enabled = true;
    std::printf("probe: DirectInput клавиатура %p, мышь %p; XInput %s; сырой ввод %s\n", static_cast<void*>(p.kb),
                static_cast<void*>(p.mouse), p.xget ? "xinput1_4" : "нет", p.raw ? "зарегистрирован" : "нет");
    return true;
}

// Нижний правый угол клиентской области: в оверлее там подпись версии (щелчок ничего не делает).
POINT ClickPoint()
{
    RECT rc = {};
    GetClientRect(h.hwnd, &rc);
    POINT pt = {rc.right - 40, rc.bottom - 12};
    ClientToScreen(h.hwnd, &pt);
    return pt;
}

bool ClickAllowed(POINT pt) { return WindowFromPoint(pt) == h.hwnd; }

INPUT Key(WORD vk, bool up)
{
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    return in;
}

INPUT Mouse(DWORD flags, LONG dx = 0, LONG dy = 0)
{
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.dwFlags = flags;
    return in;
}

INPUT MoveTo(POINT pt)
{
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    const LONG x = static_cast<LONG>((static_cast<long long>(pt.x - vx) * 65535 + (vw - 1) / 2) / (vw - 1));
    const LONG y = static_cast<LONG>((static_cast<long long>(pt.y - vy) * 65535 + (vh - 1) / 2) / (vh - 1));
    return Mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, x, y);
}

// Обычные раунды: F24 и ЛКМ. Удержание (hold): F23 и ПКМ — другие клавиши, чтобы бит «зажата при открытии меню»
// пути, который отпускание не прочитал (DirectInput читает сырой ввод мимо экспортов user32), не повлиял на раунды.
void Press(bool key, bool click, bool hold = false)
{
    INPUT in[3];
    UINT n = 0;
    p.hold = hold;
    if (key) in[n++] = Key(hold ? VK_F23 : VK_F24, false);
    const POINT pt = ClickPoint();
    if (click && ClickAllowed(pt)) {
        in[n++] = MoveTo(pt);
        in[n++] = Mouse(hold ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN);
        p.buttonDown = true;
        ++p.clicks;
    } else if (click) {
        ++p.clicksSkipped;
    }
    if (key) p.keyDown = true;
    if (n) SendInput(n, in, sizeof(INPUT));
}

void Release()
{
    INPUT in[2];
    UINT n = 0;
    if (p.keyDown) in[n++] = Key(p.hold ? VK_F23 : VK_F24, true);
    // Отпускание вместе с движением: оверлей отдаёт такой WM_INPUT хосту, движение должно обнулиться.
    if (p.buttonDown) in[n++] = Mouse(MOUSEEVENTF_MOVE | (p.hold ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP), 3, 2);
    p.keyDown = p.buttonDown = false;
    if (n) SendInput(n, in, sizeof(INPUT));
}

void TestCursor()
{
    POINT before = {}, after = {};
    GetCursorPos(&before);
    SetCursorPos(before.x + 7, before.y + 5);
    GetCursorPos(&after);
    if (after.x != before.x || after.y != before.y) {
        Count(kSetCursorPos);
        SetCursorPos(before.x, before.y);
    }
    const RECT clip = {before.x - 30, before.y - 30, before.x + 30, before.y + 30};
    ClipCursor(&clip);
    RECT now = {};
    GetClipCursor(&now);
    if (EqualRect(&now, &clip)) Count(kClipCursor);
    ClipCursor(nullptr);
}

void ReadRawBuffer()
{
    alignas(8) static BYTE buffer[16384];
    for (int guard = 0; guard < 32; ++guard) {
        UINT size = sizeof(buffer);
        const UINT n = GetRawInputBuffer(reinterpret_cast<RAWINPUT*>(buffer), &size, sizeof(RAWINPUTHEADER));
        if (n == 0 || n == static_cast<UINT>(-1)) break;
        uintptr_t q = reinterpret_cast<uintptr_t>(buffer);
        for (UINT i = 0; i < n; ++i) {
            const auto* ri = reinterpret_cast<const RAWINPUT*>(q);
            ClassifyRaw(*ri, false);
            q = (q + ri->header.dwSize + 7) & ~static_cast<uintptr_t>(7);
        }
    }
}

bool Any(const void* data, size_t size)
{
    const auto* b = static_cast<const BYTE*>(data);
    for (size_t i = 0; i < size; ++i)
        if (b[i]) return true;
    return false;
}

// a: клавиатура через интерфейс A (свои счётчики; запрос PEEK проверяется на устройствах W).
template <class Device> void PollDevice(Device* device, void* state, DWORD size, Api api, bool mouse, bool a = false)
{
    HRESULT hr = device->GetDeviceState(size, state);
    if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
        device->Acquire();
        return;
    }
    if (SUCCEEDED(hr) && Any(state, size)) Count(api);
    if (!a) {   // число событий без извлечения: при открытом меню оверлей сообщает 0
        DWORD pending = INFINITE;
        if (SUCCEEDED(device->GetDeviceData(sizeof(DIDEVICEOBJECTDATA), nullptr, &pending, DIGDD_PEEK)) && pending > 0)
            Count(kDiPeek);
    }
    DIDEVICEOBJECTDATA events[64];
    DWORD n = 64;
    const HRESULT dataHr = device->GetDeviceData(sizeof(DIDEVICEOBJECTDATA), events, &n, 0);
    if (FAILED(dataHr)) {
        static bool reported[2] = {};
        if (!reported[a ? 1 : 0]) {
            reported[a ? 1 : 0] = true;
            std::printf("probe: GetDeviceData%s -> 0x%08lX\n", a ? " (A)" : "", static_cast<unsigned long>(dataHr));
        }
        return;
    }
    for (DWORD i = 0; i < n; ++i) {
        const bool button = !mouse || (events[i].dwOfs >= DIMOFS_BUTTON0 && events[i].dwOfs <= DIMOFS_BUTTON7);
        const bool pressed = (events[i].dwData & 0x80) != 0;
        if (a) Count(pressed ? kDiABufPress : kDiABufRelease);
        else Count(!button || pressed ? kDiBufPress : kDiBufRelease);
        if (a) p.diAHeld += pressed ? 1 : -1;
        else if (!mouse) p.diHeld += pressed ? 1 : -1;
        else if (events[i].dwOfs == DIMOFS_BUTTON1) p.diButton = pressed;   // ПКМ удержания
    }
}

// Перед выборкой сообщений кадра: события раунда, затем опрос всех API.
void ProbeFrame(int frame)
{
    p.phase = nullptr;
    for (Phase& ph : g_phases)
        if (frame >= ph.from && frame <= ph.to) p.phase = &ph;
    if (frame == kWarmupFrame) {   // щелчок по окну хоста делает его активным (клавиатура для GetKeyState)
        Press(false, true);
        Release();
    }
    if (frame == kWarmupFrame + 5)
        std::printf("probe: окно хоста %s на переднем плане\n", GetForegroundWindow() == h.hwnd ? "" : "НЕ");
    for (const Round& r : kRounds) {
        const int start = r.frame + (r.mode == kModeDirectInput ? kDiSettle : 0);
        const int end = r.release ? r.release + 5 : r.frame + kRoundSpan;
        if (frame == r.frame) {
            if (r.mode == kModeBuffer) p.bufferUntil = frame + kRoundSpan;
            if (r.mode == kModeDirectInput) {
                if (p.raw) RegisterRaw(false);
                Reacquire();
            }
        }
        if (frame == start) Press(true, true, r.release != 0);
        if (frame == (r.release ? r.release : start + 3)) Release();
        if (!r.release && frame == start + 6) TestCursor();
        if (frame == end && r.mode == kModeDirectInput && p.raw) RegisterRaw(true);
    }
    for (int f : kHoldCheckFrames)
        if (frame == f) p.holds.push_back({frame, p.diHeld, p.diAHeld, p.diButton, p.rawKey, p.rawButton, p.wmKey, p.wmButton});
    for (int i = 0; i < 3; ++i)
        if (frame == kPrologueFrames[i])
            for (Prologue& pr : p.prologues) pr.changed[i] = std::memcmp(pr.original, pr.code, sizeof(pr.original)) != 0;

    BYTE keys[256];
    PollDevice(p.kb, keys, sizeof(keys), kDiKeyboard, false);
    DIMOUSESTATE2 ms;
    PollDevice(p.mouse, &ms, sizeof(ms), kDiMouse, true);
    BYTE keysA[256];
    PollDevice(p.kbA, keysA, sizeof(keysA), kDiAKeyboard, false, true);
    if (GetAsyncKeyState(VK_F24) & 0x8000) Count(kAsyncKey);
    if (GetKeyState(VK_F24) & 0x8000) Count(kKeyState);
    BYTE state[256] = {};
    if (GetKeyboardState(state) && ((state[VK_F24] & 0x80) || (state[VK_LBUTTON] & 0x80))) Count(kKeyboardState);
    if (p.xget) {
        int connected = 0;
        for (DWORD u = 0; u < XUSER_MAX_COUNT; ++u) {
            XINPUT_STATE xs = {};
            if (p.xget(u, &xs) != ERROR_SUCCESS) continue;
            ++connected;
            if (Any(&xs.Gamepad, sizeof(xs.Gamepad))) Count(kXInput);
        }
        if (connected > p.xinputConnected) p.xinputConnected = connected;
    }
    if (frame <= p.bufferUntil) ReadRawBuffer();
}

bool PeekNonInput(MSG& msg)
{
    return PeekMessageW(&msg, nullptr, 0, WM_INPUT - 1, PM_REMOVE) ||
           PeekMessageW(&msg, nullptr, WM_INPUT + 1, 0xFFFFFFFF, PM_REMOVE);
}

// Строки оверлея «Меню закрыто: в ImGui передано нажатий клавиш N, кнопок мыши M» этого процесса (после строки
// загрузки с нашим pid). Сеансы меню B и E закрываются Insert: в каждом ImGui должен получить нажатия F24 и щелчки.
std::wstring g_logPath;

int CheckImGuiLog()
{
    std::FILE* f = nullptr;
    if (g_logPath.empty() || _wfopen_s(&f, g_logPath.c_str(), L"rb") != 0 || !f) {
        std::printf("\nImGui: лог оверлея не открыт (%ls)  !!\n", g_logPath.c_str());
        return 1;
    }
    std::string text;
    char chunk[4096];
    for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) text.append(chunk, n);
    std::fclose(f);
    const std::string marker = "fc27_overlay загружен: pid " + std::to_string(GetCurrentProcessId()) + ",";
    const size_t start = text.rfind(marker);
    if (start == std::string::npos) {
        std::printf("\nImGui: в логе нет строки загрузки этого процесса  !!\n");
        return 1;
    }
    const std::string key = "Меню закрыто: в ImGui передано нажатий клавиш ";
    int sessions = 0, bad = 0;
    for (size_t at = text.find(key, start); at != std::string::npos; at = text.find(key, at + 1)) {
        long keys = 0, buttons = 0;
        sscanf_s(text.c_str() + at + key.size(), "%ld, кнопок мыши %ld", &keys, &buttons);
        const bool ok = keys > 0 && (buttons > 0 || p.clicksSkipped > 0);
        bad += ok ? 0 : 1;
        std::printf("%sImGui, сеанс меню %d: нажатий клавиш %ld, кнопок мыши %ld%s\n", sessions ? "" : "\n", sessions + 1,
                    keys, buttons, ok ? "" : "  !!");
        ++sessions;
    }
    if (sessions != 2) {
        std::printf("ImGui: сеансов меню в логе %d, ожидалось 2  !!\n", sessions);
        ++bad;
    }
    return bad;
}

int ReportProbe()
{
    std::printf("\n=== --input-probe: ненулевые наблюдения по фазам (щелчков %d, пропущено %d, XInput-контроллеров %d) ===\n",
                p.clicks, p.clicksSkipped, p.xinputConnected);
    std::printf("%-36s", "API");
    for (const Phase& ph : g_phases) std::printf(" | %-12s", ph.name);
    std::printf("\n");
    int violations = 0, unseen = 0;
    for (int a = 0; a < kApiCount; ++a) {
        std::printf("%-36s", kApiNames[a]);
        for (const Phase& ph : g_phases) {
            const bool bad = ph.kind == kOpen && ph.count[a] != 0;
            violations += bad ? 1 : 0;
            if (ph.kind == kClosed && SeenWhenClosed(a) && ph.count[a] == 0) ++unseen;
            std::printf(" | %5ld%-7s", ph.count[a], bad ? " !!" : "");
        }
        std::printf("\n");
    }
    // Удержание: F23 и ПКМ нажаты при закрытом меню, отпущены при открытом. Игра должна увидеть отпускание.
    std::printf("\nПосле отпускания при открытом меню «зажато» для игры (ожидается: нет / 0):\n");
    for (const auto& held : p.holds) {
        const bool stuck = held.diHeld != 0 || held.diAHeld != 0 || held.diButton || held.rawKey || held.rawButton || held.wmKey || held.wmButton;
        violations += stuck ? 1 : 0;
        std::printf("  кадр %d: DI клавиш %d, DI8A клавиш %d, DI ПКМ %s, WM_INPUT F23 %s, WM_INPUT ПКМ %s, WM_KEY F23 %s, WM_RBUTTON %s%s\n",
                    held.frame, held.diHeld, held.diAHeld, held.diButton ? "да" : "нет", held.rawKey ? "да" : "нет",
                    held.rawButton ? "да" : "нет", held.wmKey ? "да" : "нет", held.wmButton ? "да" : "нет",
                    stuck ? "  !!" : "");
    }
    std::printf("\nНачало функций (8 байт) относительно исходного: B (меню открыто) / D (после End) / E (после повторного включения)\n");
    for (const Prologue& pr : p.prologues)
        std::printf("  %-30s %s / %s / %s\n", pr.name, pr.changed[0] ? "перехвачена" : "исходная",
                    pr.changed[1] ? "перехвачена" : "исходная", pr.changed[2] ? "перехвачена" : "исходная");
    violations += CheckImGuiLog();
    std::printf("\nпри открытом меню ненулевых там, где должен быть 0: %d; пустых ячеек при закрытом меню (ожидались события): %d\n",
                violations, unseen);
    return violations;
}

void ShutdownProbe()
{
    if (!p.enabled) return;
    Release();
    ClipCursor(nullptr);
    SetCursorPos(p.savedCursor.x, p.savedCursor.y);
    SetWindowPos(h.hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (p.savedForeground && IsWindow(p.savedForeground)) SetForegroundWindow(p.savedForeground);
    if (p.raw) RegisterRaw(false);
    for (IDirectInputDevice8W** d : {&p.kb, &p.mouse})
        if (*d) {
            (*d)->Unacquire();
            SafeRelease(*d);
        }
    if (p.kbA) {
        p.kbA->Unacquire();
        SafeRelease(p.kbA);
    }
    SafeRelease(p.diA);
    SafeRelease(p.di);
    p.enabled = false;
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
        else if (a == L"--input-probe") o.inputProbe = true;
        else { std::printf("неизвестный аргумент: %ls\n", a.c_str()); return false; }
    }
    if (o.inputProbe) {   // своё расписание: Insert 120/240, End 350, включение 450, Insert 500/590
        o.frames = kProbeFrames;
        o.toggleAt = {120, 240, 500, 590};
        o.unloadAt = {350};
        o.reinitAt = {450};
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
    if (o.inputProbe && !InitProbe()) {
        ShutdownProbe();
        return 4;
    }

    const wchar_t* dllName = nullptr;
    if (!o.dll.empty()) {
        const size_t slash = o.dll.find_last_of(L"\\/");
        dllName = o.dll.c_str() + (slash == std::wstring::npos ? 0 : slash + 1);
        wchar_t full[MAX_PATH] = {};
        if (GetFullPathNameW(o.dll.c_str(), MAX_PATH, full, nullptr)) {
            std::wstring dir = full;
            dir.resize(dir.find_last_of(L"\\/") + 1);
            g_logPath = dir + L"fc27_overlay.log";   // LogInit(ModuleDir(g_module), ...) в dllmain.cpp
        }
    }
    bool quit = false;
    int frame = 0;
    for (; frame < o.frames && !quit; ++frame) {
        if (p.enabled) ProbeFrame(frame);
        // В «буферных» раундах WM_INPUT не выбираются: сырой ввод забирает GetRawInputBuffer.
        const bool rawByBuffer = p.enabled && frame <= p.bufferUntil;
        MSG msg;
        while (rawByBuffer ? PeekNonInput(msg) : PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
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
    int probeViolations = 0;
    if (p.enabled) {
        ShutdownProbe();   // сначала вернуть курсор/окна, потом печать
        probeViolations = ReportProbe();
    }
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
    return probeViolations ? 7 : 0;
}
