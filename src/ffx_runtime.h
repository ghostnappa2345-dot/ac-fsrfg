#pragma once
// AMD FidelityFX frame generation for the bridge (replaces the NVIDIA
// Streamline layer of ac-dlssg). One process-wide instance.
//
// The FidelityFX API headers come from deps/ffx (AMD FSR SDK 2.4.0, MIT).
// amd_fidelityfx_loader_dx12.dll is loaded at runtime by absolute path, never
// linked; the loader finds amd_fidelityfx_framegeneration_dx12.dll in its own
// folder.
//
// What the SDK asks of the application (frame-interpolation-api.md and
// frame-interpolation-swap-chain.md):
//  - the D3D12 swap chain is created by the SDK (ffxCreateContext with the
//    swap-chain-for-HWND description); it returns an IDXGISwapChain4 that the
//    bridge presents on as usual;
//  - a frame generation context is created on the same device, then configured
//    with the swap chain and the dispatch callback that forwards to ffxDispatch;
//  - each frame: Prepare (depth, motion vectors, camera) on the frame's command
//    list, Configure with frameGenerationEnabled and the frame id, then Present;
//  - frame ids rise by exactly one per frame;
//  - create, destroy, prepare and present are not thread safe: callers hold
//    FfxRuntime::Mutex() around them;
//  - shutdown: disable frame generation (Configure), destroy the frame
//    generation context, destroy the swap chain context, release the swap chain.
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#include "fg_backend.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace acdb {

// "FFX_API_RETURN_OK" ... for a ffxReturnCode_t, or "code <n>".
const char* FfxResultName(uint32_t code);

class FfxRuntime final : public FgBackend {
public:
    static FfxRuntime& Get();

    // Loads amd_fidelityfx_loader_dx12.dll from dllDir by absolute path and
    // resolves the five ffx* exports. Fails, with *error, when the loader or
    // the frame generation DLL is missing from dllDir. Idempotent: a second
    // call returns the first result; after Shutdown every call fails.
    bool Init(const std::wstring& dllDir, std::string* error);
    const char* Name() const override { return "fsr"; }
    const char* DisplayName() const override { return "AMD FSR"; }
    bool Initialized() const override { return initialized_.load(); }
    bool IsShutDown() const override { return shut_down_.load(); }

    // The lock the SDK needs around create, destroy, prepare and present.
    std::mutex& Mutex() override { return mu_; }

    // ffxCreateContext(swap chain for HWND): replaces IDXGIFactory::CreateSwapChainForHwnd.
    // *out receives one reference. Takes the lock itself.
    bool CreateSwapChain(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd,
                         const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain4** out, std::string* error) override;
    bool HasSwapChain() const override { return sc_ctx_ != nullptr; }

    // Creates the frame generation context for key (display size and flags) on
    // device when there is none, or when the key changed (the old one is
    // disabled and destroyed first). Takes the lock itself. true when a
    // context for key exists afterwards; *recreated tells a new one was made.
    bool EnsureContext(ID3D12Device* device, IDXGISwapChain4* chain, const FfxContextKey& key, bool* recreated,
                       std::string* error) override;
    bool HasContext() const override { return fg_ctx_ != nullptr; }

    // The frame generation context's video memory for key, from
    // ffxQuery(GetGPUMemoryUsageV2); false when the query is not answered.
    bool QueryMemory(ID3D12Device* device, const FfxContextKey& key, uint64_t* totalBytes,
                     std::string* error) override;

    // ffxDispatch(PrepareV2) on cmdList. The caller holds Mutex(). depth and
    // mvec are in D3D12_RESOURCE_STATE_COMMON (shared textures). frameTimeMs
    // is measured here, between two calls.
    bool Prepare(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* depth, ID3D12Resource* mvec,
                 const FfxFrameParams& p, uint64_t frameId, std::string* error) override;

    // ffxConfigure(frame generation): the state for the Present that follows.
    // The caller holds Mutex(). With enabled false the swap chain presents the
    // game's frames only.
    bool Configure(IDXGISwapChain4* chain, bool enabled, uint64_t frameId, std::string* error) override;

    // Shutdown steps (see above). The caller holds Mutex() for none of them;
    // they take it. DisableAndDestroyContext also waits for the generated
    // frames in flight (the SDK's Configure does that).
    void DisableAndDestroyContext(IDXGISwapChain4* chain) override;
    void DestroySwapChainContext() override;

    // The next frame id (1, 2, 3 ...). Rises by exactly one per call.
    uint64_t NextFrameId() override { return ++frame_id_; }
    // Back to 0 after a swap chain was recreated.
    void ResetFrameId() override { frame_id_ = 0; }

    // Logs the file path and version of the loader and of the frame generation
    // DLL, and which provider the SDK chose, once.
    void LogLoadedModules() const override;
    // Logs where the first instruction of each ffx export goes (a jump into another module = hooked).
    void LogExportPrologues() const;

    // Set before Init. bypassHooks: when another mod (OptiScaler) has put a detour on an ffx export, call the
    // original code through a private stub instead, so this mod's calls do not pass through that mod's hooks.
    // providerIndex: -1 = the SDK's choice; 0.. = the n-th provider version of frame generation (they are
    // logged with their names when the context is created).
    void SetOptions(bool bypassHooks, int providerIndex, bool restoreAmdxc = true) {
        bypass_hooks_ = bypassHooks;
        provider_index_ = providerIndex;
        restore_amdxc_ = restoreAmdxc;
    }

    // Marks the runtime unusable for the rest of the process. Contexts must be
    // gone before.
    void Shutdown();

    uint32_t ErrorsLogged() const override { return errors_.load(); }

private:
    FfxRuntime() = default;
    struct Api;
    static int32_t FgDispatchCallback(void* params, void* userContext);

    std::mutex mu_;
    std::mutex init_mu_;
    bool init_done_ = false;
    bool init_ok_ = false;
    std::string init_error_;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> shut_down_{false};
    HMODULE loader_ = nullptr;
    std::wstring dir_;
    Api* api_ = nullptr;
    void* sc_ctx_ = nullptr;  // ffxContext of the swap chain
    void* fg_ctx_ = nullptr;  // ffxContext of frame generation
    FfxContextKey key_;
    uint64_t frame_id_ = 0;
    bool bypass_hooks_ = true;
    bool restore_amdxc_ = true;
    int provider_index_ = -1;
    int working_provider_ = -1;  // with fg_provider=auto: the provider that worked after the SDK's choice failed
    void* raw_fn_[5] = {};      // the exports as GetProcAddress gave them
    void ApplyHookBypass();
    void RestoreAmdxcHooks();  // puts the AMD driver's AmdExtD3DCreateInterface back to its original code     // idempotent; re-checks the exports each call
    LARGE_INTEGER last_prepare_{};
    std::atomic<uint32_t> errors_{0};
};

}  // namespace acdb
