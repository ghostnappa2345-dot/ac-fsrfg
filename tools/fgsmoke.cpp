// ac-fsrfg-smoke.exe: AMD frame generation on its own, with the same FfxRuntime code the mod uses, but without
// Assetto Corsa, Custom Shaders Patch, OptiScaler or the D3D11 bridge. A window shows a flashing colour; after a
// second the frame generation context is created and 2X frame generation runs on synthetic (empty) depth and
// motion vector textures. It only answers one question: does AMD's frame generation survive on this PC at all?
//
//   ac-fsrfg-smoke.exe <dir with amd_fidelityfx_loader_dx12.dll> [--provider N] [--seconds S] [--log FILE]
//
// Exit code 0 when it ran to the end. A crash leaves the last line in the log.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "ffx_runtime.h"
#include "log.h"

using Microsoft::WRL::ComPtr;
using namespace acdb;

namespace {

std::wstring g_logPath;

void Say(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::printf("%s\n", buf);
    std::fflush(stdout);
    LOGI("smoke: %s", buf);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    const void* addr = ep->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    wchar_t path[MAX_PATH] = {};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(addr), &m);
    if (m) GetModuleFileNameW(m, path, MAX_PATH);
    char mod[MAX_PATH * 3] = {};
    WideCharToMultiByte(CP_UTF8, 0, path, -1, mod, sizeof(mod) - 1, nullptr, nullptr);
    const ULONG_PTR a0 = ep->ExceptionRecord->NumberParameters > 0 ? ep->ExceptionRecord->ExceptionInformation[0] : 0;
    const ULONG_PTR a1 = ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    LOGE("smoke: CRASH exception 0x%08lX at %p (%s+0x%llX) on thread %lu, info %llx %llx",
         static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode), addr, mod,
         static_cast<unsigned long long>(m ? reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(m) : 0),
         static_cast<unsigned long>(GetCurrentThreadId()), static_cast<unsigned long long>(a0),
         static_cast<unsigned long long>(a1));
    std::printf("\nCRASH 0x%08lX in %s\n", static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode), mod);
    std::fflush(stdout);
    return EXCEPTION_CONTINUE_SEARCH;  // Windows still writes its crash report
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) {
        DestroyWindow(h);
        return 0;
    }
    if (m == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

std::wstring Widen(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n : 1, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    w.resize(n > 0 ? n - 1 : 0);
    return w;
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r;
    bar.Transition.StateBefore = a;
    bar.Transition.StateAfter = b;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return bar;
}

ComPtr<ID3D12Resource> MakeTexture(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&r))))
        return nullptr;
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    std::wstring dllDir;
    int provider = -1;
    int seconds = 20;
    g_logPath = L"ac-fsrfg-smoke.log";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--provider" && i + 1 < argc) provider = std::atoi(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (a == "--log" && i + 1 < argc) g_logPath = Widen(argv[++i]);
        else if (dllDir.empty()) dllDir = Widen(a.c_str());
    }
    LogOpen(g_logPath, LogLevel::Info);
    SetUnhandledExceptionFilter(CrashFilter);
    if (dllDir.empty()) {
        Say("usage: ac-fsrfg-smoke.exe <folder with amd_fidelityfx_loader_dx12.dll> [--provider N] [--seconds S]");
        return 2;
    }
    Say("AMD frame generation smoke test; provider %d, %d s", provider, seconds);

    // Window.
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"AcFsrfgSmoke";
    RegisterClassExW(&wc);
    const UINT W = 1920, H = 1080, RW = 1706, RH = 960;
    RECT rc{0, 0, static_cast<LONG>(W), static_cast<LONG>(H)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"ac-fsrfg smoke test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40,
                                rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        Say("cannot create the window");
        return 3;
    }

    // Device on the first AMD adapter (else the first hardware adapter).
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        Say("CreateDXGIFactory1 failed");
        return 3;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        char name[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
        Say("adapter %u: %s (vendor 0x%04X)", i, name, d.VendorId);
        if (!adapter || d.VendorId == 0x1002) adapter = a;
        if (d.VendorId == 0x1002) break;
    }
    if (!adapter) {
        Say("no hardware adapter");
        return 3;
    }
    ComPtr<ID3D12Device> dev;
    HRESULT hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev));
    if (FAILED(hr)) {
        Say("D3D12CreateDevice failed 0x%08lX", static_cast<unsigned long>(hr));
        return 3;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    BOOL tearing = FALSE;
    ComPtr<IDXGIFactory5> f5;
    if (SUCCEEDED(factory.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));

    // AMD's frame generation runtime and swap chain.
    FfxRuntime& fg = FfxRuntime::Get();
    fg.SetOptions(true, provider, true);
    std::string err;
    if (!fg.Init(dllDir, &err)) {
        Say("FidelityFX runtime did not load: %s", err.c_str());
        return 4;
    }
    DXGI_SWAP_CHAIN_DESC1 cd{};
    cd.Width = W;
    cd.Height = H;
    cd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cd.SampleDesc.Count = 1;
    cd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    cd.BufferCount = 3;
    cd.Scaling = DXGI_SCALING_STRETCH;
    cd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    cd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    cd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | (tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u);
    IDXGISwapChain4* rawChain = nullptr;
    if (!fg.CreateSwapChain(queue.Get(), factory.Get(), hwnd, cd, &rawChain, &err)) {
        Say("swap chain: %s", err.c_str());
        return 4;
    }
    ComPtr<IDXGISwapChain4> chain;
    chain.Attach(rawChain);
    HANDLE waitable = chain->GetFrameLatencyWaitableObject();
    Say("swap chain created (tearing %s)", tearing ? "yes" : "no");

    // Resources.
    ComPtr<ID3D12Resource> depth = MakeTexture(dev.Get(), RW, RH, DXGI_FORMAT_R32_FLOAT);
    ComPtr<ID3D12Resource> mvec = MakeTexture(dev.Get(), RW, RH, DXGI_FORMAT_R16G16_FLOAT);
    if (!depth || !mvec) {
        Say("cannot create the depth / motion vector textures");
        return 3;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    constexpr UINT kSlots = 3;
    ComPtr<ID3D12CommandAllocator> alloc[kSlots];
    UINT64 slotFence[kSlots] = {};
    for (auto& a : alloc) dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    ComPtr<ID3D12GraphicsCommandList> cl;
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0].Get(), nullptr, IID_PPV_ARGS(&cl));
    cl->Close();
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT64 fenceValue = 0;

    FfxFrameParams p{};
    p.cameraPos[0] = 0; p.cameraPos[1] = 1; p.cameraPos[2] = 0;
    p.cameraUp[1] = 1;
    p.cameraRight[0] = 1;
    p.cameraFwd[2] = 1;
    p.cameraNear = 0.1f;
    p.cameraFar = 20000.0f;
    p.cameraFovY = 0.9425f;
    p.mvScaleX = -static_cast<float>(RW);
    p.mvScaleY = -static_cast<float>(RH);
    p.renderW = RW;
    p.renderH = RH;

    const ULONGLONG t0 = GetTickCount64();
    const ULONGLONG enableAt = 1500;  // ms: plain frames first, then frame generation
    bool fgRequested = false;
    UINT64 frame = 0;
    UINT64 fgFrames = 0;
    MSG msg{};
    bool quit = false;
    while (!quit && GetTickCount64() - t0 < static_cast<ULONGLONG>(seconds) * 1000) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) quit = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (quit) break;
        if (waitable) WaitForSingleObject(waitable, 1000);

        const UINT slot = static_cast<UINT>(frame % kSlots);
        if (fence->GetCompletedValue() < slotFence[slot]) {
            fence->SetEventOnCompletion(slotFence[slot], fenceEvent);
            WaitForSingleObject(fenceEvent, 2000);
        }
        alloc[slot]->Reset();
        cl->Reset(alloc[slot].Get(), nullptr);

        const UINT bi = chain->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> bb;
        chain->GetBuffer(bi, IID_PPV_ARGS(&bb));
        D3D12_RESOURCE_BARRIER b1 = Transition(bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->ResourceBarrier(1, &b1);
        dev->CreateRenderTargetView(bb.Get(), nullptr, rtv);
        const float t = static_cast<float>(frame % 120) / 120.0f;
        const float col[4] = {t, 1.0f - t, 0.4f, 1.0f};
        cl->ClearRenderTargetView(rtv, col, 0, nullptr);
        D3D12_RESOURCE_BARRIER b2 = Transition(bb.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        cl->ResourceBarrier(1, &b2);

        bool tagged = false;
        std::unique_lock<std::mutex> lock;
        if (GetTickCount64() - t0 >= enableAt) {
            if (!fgRequested) {
                fgRequested = true;
                Say("frame %llu: turning frame generation on", static_cast<unsigned long long>(frame));
            }
            FfxContextKey key;
            key.displayW = W;
            key.displayH = H;
            key.createFlags = FfxCreateFlagsFor(p, false);
            bool recreated = false;
            const bool ready = fg.EnsureContext(dev.Get(), chain.Get(), key, &recreated, &err);
            if (!ready) {
                Say("EnsureContext failed: %s", err.c_str());
                return 5;
            }
            lock = std::unique_lock<std::mutex>(fg.Mutex());
            const uint64_t id = fg.NextFrameId();
            FfxFrameParams fp = p;
            fp.reset = recreated;
            tagged = fg.Prepare(cl.Get(), depth.Get(), mvec.Get(), fp, id, &err);
            if (!tagged) {
                Say("Prepare failed: %s", err.c_str());
                return 5;
            }
            if (!fg.Configure(chain.Get(), true, id, &err)) {
                Say("Configure failed: %s", err.c_str());
                return 5;
            }
        }
        cl->Close();
        ID3D12CommandList* lists[] = {cl.Get()};
        queue->ExecuteCommandLists(1, lists);
        hr = chain->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        if (lock.owns_lock()) lock.unlock();
        queue->Signal(fence.Get(), ++fenceValue);
        slotFence[slot] = fenceValue;
        if (FAILED(hr)) {
            Say("Present failed 0x%08lX at frame %llu", static_cast<unsigned long>(hr), static_cast<unsigned long long>(frame));
            return 6;
        }
        ++frame;
        if (tagged) ++fgFrames;
        if (frame == 1 || frame % 120 == 0 || (tagged && fgFrames <= 3))
            Say("frame %llu presented (frame generation frames so far: %llu)", static_cast<unsigned long long>(frame),
                static_cast<unsigned long long>(fgFrames));
    }
    Say("done: %llu frames, %llu with frame generation; shutting down", static_cast<unsigned long long>(frame),
        static_cast<unsigned long long>(fgFrames));
    queue->Signal(fence.Get(), ++fenceValue);
    if (fence->GetCompletedValue() < fenceValue) {
        fence->SetEventOnCompletion(fenceValue, fenceEvent);
        WaitForSingleObject(fenceEvent, 5000);
    }
    fg.DisableAndDestroyContext(chain.Get());
    fg.DestroySwapChainContext();
    chain.Reset();
    Say("OK: frame generation ran without a crash");
    LogClose();
    return 0;
}
