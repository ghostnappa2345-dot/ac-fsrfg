// The DXGI exports ReShade resolves from its ProxyLibrary (spec 6.1), which
// are also every dxgi.dll export that d3d11.dll, D3D12Core.dll, Streamline
// and the game bind by name when the bridge itself is the game's dxgi.dll
// (standalone; test_dxgi_export_coverage.cpp). Every export forwards to
// System32\dxgi.dll. The CreateDXGIFactory* exports also
// run the bootstrap and install the factory hook. The internal names carry a
// Bridge_ prefix so that they never clash with the SDK declarations;
// exports.def maps them to the DXGI names.
#include <windows.h>
#include <dxgi1_6.h>

#include <cstdint>
#include <cwchar>
#include <iterator>

#include "bootstrap.h"
#include "factory_hook.h"
#include "internal_call.h"
#include "log.h"
#include "system_dxgi.h"

namespace acdb {
namespace {

// Returned by a forwarder whose System32 export is missing: E_NOTIMPL for the
// HRESULT exports, 0 (FALSE or a zero size) for the others. ReShade reports a
// missing proxy export the same way.
constexpr uintptr_t kNotImpl = static_cast<uintptr_t>(static_cast<uint32_t>(E_NOTIMPL));
constexpr uintptr_t kZero = 0;

const SystemDxgi* Sys() noexcept {
    try {
        return &GetSystemDxgi();
    } catch (...) {
        return nullptr;
    }
}

// The first real factory call. Runs outside DllMain by construction.
void RunBootstrap() noexcept {
    try {
        BootstrapRunOnce();
    } catch (...) {
        // BootstrapRunOnce reports its own failures; the factory is still created.
    }
}

// Hooks the factory before it is returned: ReShade in vtable mode then saves
// our slot functions as its originals, and in proxy mode it calls the patched
// vtable through its wrapper.
void HookNewFactory(HRESULT hr, void** factory) noexcept {
    if (FAILED(hr) || !factory || !*factory) return;
    try {
        FactoryHookInstallOnce(static_cast<IUnknown*>(*factory));
    } catch (...) {
        LOGE("factory hook installation threw; the factory is returned unhooked");
    }
}

// True when the process that loaded this DLL is Assetto Corsa itself
// (acs.exe, any case). A dxgi.dll that lands next to another program (a stray
// copy in Downloads, a tool's folder) is loaded there first, ahead of
// System32. The bridge must stay completely passive in such a process: no
// bootstrap, no hooks, no panel or camera sections, no log or data folder.
// Otherwise that process would claim the panel before the game starts.
bool HostIsGame() noexcept {
    static const bool isGame = [] {
        wchar_t path[MAX_PATH * 2] = {};
        const DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (n == 0 || n >= std::size(path)) return false;
        const wchar_t* base = path;
        for (const wchar_t* p = path; *p; ++p)
            if (*p == L'\\' || *p == L'/') base = p + 1;
        return _wcsicmp(base, L"acs.exe") == 0;
    }();
    return isGame;
}

template <typename CreateFn>
HRESULT CreateFactoryCommon(const char* name, CreateFn&& create, void** factory) noexcept {
    // Our own DXGI calls, and Streamline's, re-enter through ReShade, or
    // directly when we are the process's dxgi.dll: pure pass-through.
    if (IsInternalCall()) return create();
    // Any other program: forward to System32 and touch nothing.
    if (!HostIsGame()) return create();
    RunBootstrap();
    const HRESULT hr = create();
    HookNewFactory(hr, factory);
    LOGD("%s -> 0x%08lX", name, static_cast<unsigned long>(hr));
    return hr;
}

uintptr_t Forward(PFN_Generic6 fn, uintptr_t missing, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d,
                  uintptr_t e, uintptr_t f) noexcept {
    return fn ? fn(a, b, c, d, e, f) : missing;
}

}  // namespace
}  // namespace acdb

extern "C" {

HRESULT WINAPI Bridge_CreateDXGIFactory(REFIID riid, void** factory) {
    const acdb::SystemDxgi* sys = acdb::Sys();
    const auto fn = sys ? sys->CreateDXGIFactory : nullptr;
    if (!fn) return E_NOTIMPL;
    return acdb::CreateFactoryCommon("CreateDXGIFactory", [&] { return fn(riid, factory); }, factory);
}

HRESULT WINAPI Bridge_CreateDXGIFactory1(REFIID riid, void** factory) {
    const acdb::SystemDxgi* sys = acdb::Sys();
    const auto fn = sys ? sys->CreateDXGIFactory1 : nullptr;
    if (!fn) return E_NOTIMPL;
    return acdb::CreateFactoryCommon("CreateDXGIFactory1", [&] { return fn(riid, factory); }, factory);
}

HRESULT WINAPI Bridge_CreateDXGIFactory2(UINT flags, REFIID riid, void** factory) {
    const acdb::SystemDxgi* sys = acdb::Sys();
    const auto fn = sys ? sys->CreateDXGIFactory2 : nullptr;
    if (!fn) return E_NOTIMPL;
    return acdb::CreateFactoryCommon("CreateDXGIFactory2", [&] { return fn(flags, riid, factory); }, factory);
}

HRESULT WINAPI Bridge_DXGIGetDebugInterface1(UINT flags, REFIID riid, void** debug) {
    const acdb::SystemDxgi* sys = acdb::Sys();
    const auto fn = sys ? sys->DXGIGetDebugInterface1 : nullptr;
    return fn ? fn(flags, riid, debug) : E_NOTIMPL;
}

HRESULT WINAPI Bridge_DXGIDeclareAdapterRemovalSupport() {
    const acdb::SystemDxgi* sys = acdb::Sys();
    const auto fn = sys ? sys->DXGIDeclareAdapterRemovalSupport : nullptr;
    return fn ? fn() : E_NOTIMPL;
}

// Undocumented exports: forwarded with six integer arguments (system_dxgi.h).
#define ACDB_GENERIC_EXPORT(name, missing)                                                                   \
    uintptr_t WINAPI Bridge_##name(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e,          \
                                   uintptr_t f) {                                                            \
        const acdb::SystemDxgi* sys = acdb::Sys();                                                           \
        return acdb::Forward(sys ? sys->name : nullptr, missing, a, b, c, d, e, f);                          \
    }

ACDB_GENERIC_EXPORT(DXGIDisableVBlankVirtualization, acdb::kNotImpl)
ACDB_GENERIC_EXPORT(DXGIReportAdapterConfiguration, acdb::kNotImpl)
ACDB_GENERIC_EXPORT(DXGIDumpJournal, acdb::kNotImpl)
ACDB_GENERIC_EXPORT(CompatValue, acdb::kZero)    // BOOL
ACDB_GENERIC_EXPORT(CompatString, acdb::kZero)   // BOOL
ACDB_GENERIC_EXPORT(DXGID3D10CreateDevice, acdb::kNotImpl)
ACDB_GENERIC_EXPORT(DXGID3D10CreateLayeredDevice, acdb::kNotImpl)
ACDB_GENERIC_EXPORT(DXGID3D10GetLayeredDeviceSize, acdb::kZero)  // SIZE_T
ACDB_GENERIC_EXPORT(DXGID3D10RegisterLayers, acdb::kNotImpl)

#undef ACDB_GENERIC_EXPORT

}  // extern "C"

#ifdef ACDB_PRAGMA_EXPORTS
// Builds without exports.def (MinGW/zig): the same name mapping as .drectve linker
// directives, which lld reads from the object file.
#pragma comment(linker, "/EXPORT:CreateDXGIFactory=Bridge_CreateDXGIFactory")
#pragma comment(linker, "/EXPORT:CreateDXGIFactory1=Bridge_CreateDXGIFactory1")
#pragma comment(linker, "/EXPORT:CreateDXGIFactory2=Bridge_CreateDXGIFactory2")
#pragma comment(linker, "/EXPORT:DXGIGetDebugInterface1=Bridge_DXGIGetDebugInterface1")
#pragma comment(linker, "/EXPORT:DXGIDeclareAdapterRemovalSupport=Bridge_DXGIDeclareAdapterRemovalSupport")
#pragma comment(linker, "/EXPORT:DXGIDisableVBlankVirtualization=Bridge_DXGIDisableVBlankVirtualization")
#pragma comment(linker, "/EXPORT:DXGIReportAdapterConfiguration=Bridge_DXGIReportAdapterConfiguration")
#pragma comment(linker, "/EXPORT:DXGIDumpJournal=Bridge_DXGIDumpJournal")
#pragma comment(linker, "/EXPORT:CompatValue=Bridge_CompatValue")
#pragma comment(linker, "/EXPORT:CompatString=Bridge_CompatString")
#pragma comment(linker, "/EXPORT:DXGID3D10CreateDevice=Bridge_DXGID3D10CreateDevice")
#pragma comment(linker, "/EXPORT:DXGID3D10CreateLayeredDevice=Bridge_DXGID3D10CreateLayeredDevice")
#pragma comment(linker, "/EXPORT:DXGID3D10GetLayeredDeviceSize=Bridge_DXGID3D10GetLayeredDeviceSize")
#pragma comment(linker, "/EXPORT:DXGID3D10RegisterLayers=Bridge_DXGID3D10RegisterLayers")
#endif
