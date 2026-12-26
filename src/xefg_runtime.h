#pragma once
// Intel XeSS frame generation (XeFG) for the bridge: the second frame
// generation backend (fg_backend=xefg), next to AMD FSR (ffx_runtime.h).
//
// XeFG runs on any GPU with Shader Model 6.4, AMD included (DP4a path). Intel's
// libxess_fg.dll allows one generated frame (2X) on a non-Intel GPU; 3X and 4X
// need a copy of libxess_fg.dll and libxell.dll that lifts that limit. OptiScaler
// patches such copies in memory when it loads them, so the bridge takes the
// modules that are already in the process before it loads any file.
//
// What Intel's API asks of the application (xess_fg_developer_guide):
//  - an XeLL (Xe Low Latency) context first: XeFG does not initialize without
//    one (xefgSwapChainSetLatencyReduction), and it must be destroyed after the
//    XeFG context;
//  - the XeFG context creates the D3D12 swap chain (a proxy that implements
//    IDXGISwapChain4) from the window, the queue and the factory;
//  - each frame: tag depth and motion vectors (xefgSwapChainD3D12TagFrameResource),
//    the frame constants (view and projection matrices), XeLL markers around the
//    frame, xefgSwapChainSetPresentId, then Present. The frame id is the same in
//    the markers, the tags and the present id;
//  - shutdown: release every reference to the chain, then xefgSwapChainDestroy,
//    then xellDestroyContext;
//  - xefgSwapChainSetNumInterpolatedFrames changes the number of generated frames
//    (1..max given at initialization) without a new chain.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "fg_backend.h"
#include "xefg_unlock.h"

namespace acdb {

struct XeFgOptions {
    // Initialization flags (they cannot change while the chain lives; the game's
    // DLSS inputs are only known after the chain exists, so they are settings):
    bool depthInverted = false;  // xefg_depth_inverted
    bool mvJittered = false;     // xefg_mv_jittered
    // Lift Intel's one-generated-frame limit in libxess_fg.dll's memory (xefg_unlock, xefg_unlock.h).
    bool unlock = true;
    // The most generated frames to ask for (1 = 2X, 3 = 4X).
    uint32_t maxGenerated = 3;
};

class XeFgRuntime final : public FgBackend {
public:
    static XeFgRuntime& Get();

    // Finds libxess_fg.dll and libxell.dll: modules already in the process first
    // (OptiScaler's), then dirs in order (absolute paths, LoadLibrary). Resolves
    // the exports. Idempotent: a second call returns the first result.
    bool Init(const std::vector<std::wstring>& dirs, const XeFgOptions& options, std::string* error);

    const char* Name() const override { return "xefg"; }
    const char* DisplayName() const override { return "Intel XeFG"; }
    bool Initialized() const override { return initialized_.load(); }
    bool IsShutDown() const override { return shut_down_.load(); }
    std::mutex& Mutex() override { return mu_; }

    bool CreateSwapChain(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd,
                         const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain4** out, std::string* error) override;
    bool HasSwapChain() const override { return ctx_ != nullptr && chain_ready_; }

    // The context is the swap chain: it exists once CreateSwapChain succeeded. A
    // new key only checks the initialization flags; recreated is true for the
    // first call after the chain was created and after DisableAndDestroyContext.
    bool EnsureContext(ID3D12Device* device, IDXGISwapChain4* chain, const FfxContextKey& key, bool* recreated,
                       std::string* error) override;
    bool HasContext() const override { return ctx_ != nullptr && chain_ready_; }

    bool QueryMemory(ID3D12Device* device, const FfxContextKey& key, uint64_t* totalBytes,
                     std::string* error) override;

    bool Prepare(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* depth, ID3D12Resource* mvec,
                 const FfxFrameParams& p, uint64_t frameId, std::string* error) override;
    bool Configure(IDXGISwapChain4* chain, bool enabled, uint64_t frameId, std::string* error) override;
    void OnPresented(HRESULT presentResult) override;

    // Frame generation off; the context (the chain) stays for the next frame. A
    // resize goes through the chain's ResizeBuffers.
    void DisableAndDestroyContext(IDXGISwapChain4* chain) override;
    void DestroySwapChainContext() override;
    bool DestroyAfterChainRelease() const override { return true; }

    uint64_t NextFrameId() override { return ++frame_id_; }
    void ResetFrameId() override { frame_id_ = 0; }

    uint32_t MaxGeneratedFrames() const override;
    bool SetGeneratedFrames(uint32_t n, std::string* error) override;
    uint32_t GeneratedFramesLastPresent() const override { return last_frames_presented_.load(); }

    void LogLoadedModules() const override;
    uint32_t ErrorsLogged() const override { return errors_.load(); }

    // The libraries were found and their exports resolved, before a chain exists:
    // how many generated frames the library reports (0 when unknown).
    uint32_t ReportedMax() const { return reported_max_.load(); }
    // Where the libraries came from, for the log and the window.
    std::string SourceText() const;

    void Shutdown();

private:
    XeFgRuntime() = default;
    struct Api;
    void Marker(uint32_t frame, int marker);
    void LogPresentStatus();

    std::mutex mu_;
    std::mutex init_mu_;
    bool init_done_ = false;
    bool init_ok_ = false;
    std::string init_error_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> shut_down_{false};
    XeFgOptions options_;
    Api* api_ = nullptr;
    HMODULE fg_module_ = nullptr;
    HMODULE ll_module_ = nullptr;
    bool fg_preloaded_ = false;  // libxess_fg.dll was already in the process (OptiScaler's)
    XeFgUnlockResult unlock_ = XeFgUnlockResult::Disabled;
    std::string unlock_why_;
    bool ll_preloaded_ = false;

    void* ctx_ = nullptr;   // xefg_swapchain_handle_t
    void* xell_ = nullptr;  // xell_context_handle_t
    bool chain_ready_ = false;
    bool enabled_ = false;       // what xefgSwapChainSetEnabled was last told
    bool needs_reset_ = true;    // the next frame has no history
    uint32_t init_flags_ = 0;
    uint32_t max_ = 1;           // generated frames allowed (as initialized)
    uint32_t cur_ = 1;           // generated frames asked for
    uint32_t chain_w_ = 0, chain_h_ = 0;
    uint64_t frame_id_ = 0;
    uint32_t present_id_ = 0;
    bool flag_warned_ = false;
    LARGE_INTEGER last_frame_{};
    float frame_ms_ = 16.667f;
    std::atomic<uint32_t> reported_max_{0};
    std::atomic<uint32_t> last_frames_presented_{1};
    std::atomic<uint32_t> errors_{0};
    uint32_t status_logs_ = 0;
    uint32_t last_status_key_ = 0xFFFFFFFFu;
    uint64_t presents_ = 0;
};

}  // namespace acdb
