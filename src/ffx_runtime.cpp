#include "ffx_runtime.h"

#include <atomic>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <vector>

#include "ffx_api_loader.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_framegeneration.h"
#include "dx12/ffx_api_framegeneration_dx12.h"
#include "internal_call.h"
#include "log.h"
#include "module_version.h"

namespace acdb {

namespace {

constexpr wchar_t kLoaderName[] = L"amd_fidelityfx_loader_dx12.dll";
constexpr wchar_t kFrameGenName[] = L"amd_fidelityfx_framegeneration_dx12.dll";

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

bool FileExists(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::string Fmt(const char* what, uint32_t code) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s returned %s (%u)", what, FfxResultName(code), code);
    return buf;
}

void Fail(std::string* error, const std::string& text) {
    if (error) *error = text;
}

}  // namespace

struct FfxRuntime::Api {
    ffxFunctions fn{};
};

uint32_t FfxCreateFlagsFor(const FfxFrameParams& p, bool asyncCompute) {
    uint32_t f = 0;
    if (p.depthInverted) f |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
    if (p.mvJittered) f |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
    if (p.mvDisplayRes) f |= FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
    if (asyncCompute) f |= FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
    return f;
}

const char* FfxResultName(uint32_t code) {
    switch (code) {
        case FFX_API_RETURN_OK: return "FFX_API_RETURN_OK";
        case FFX_API_RETURN_ERROR: return "FFX_API_RETURN_ERROR";
        case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE";
        case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "FFX_API_RETURN_ERROR_RUNTIME_ERROR";
        case FFX_API_RETURN_NO_PROVIDER: return "FFX_API_RETURN_NO_PROVIDER";
        case FFX_API_RETURN_ERROR_MEMORY: return "FFX_API_RETURN_ERROR_MEMORY";
        case FFX_API_RETURN_ERROR_PARAMETER: return "FFX_API_RETURN_ERROR_PARAMETER";
        case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE";
        default: return "unknown return code";
    }
}

FfxRuntime& FfxRuntime::Get() {
    static FfxRuntime instance;
    return instance;
}

namespace {

// Where the first instruction of an exported function sends the CPU: a
// detour installed by another mod (OptiScaler hooks FidelityFX API calls)
// shows up as a jump out of the loader module. Reads at most 16 bytes, only
// from committed readable memory.
std::string DescribePrologue(const char* name, const void* fn, HMODULE ownModule) {
    char out[400];
    MEMORY_BASIC_INFORMATION mbi{};
    if (!fn || !VirtualQuery(fn, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
        std::snprintf(out, sizeof(out), "%s: not readable", name);
        return out;
    }
    const unsigned char* b = static_cast<const unsigned char*>(fn);
    char hex[64] = {};
    for (int i = 0; i < 12; ++i) std::snprintf(hex + i * 3, 4, "%02X ", b[i]);
    const void* target = nullptr;
    if (b[0] == 0xE9) {
        int32_t rel;
        std::memcpy(&rel, b + 1, 4);
        target = b + 5 + rel;
    } else if (b[0] == 0xFF && b[1] == 0x25) {
        int32_t rel;
        std::memcpy(&rel, b + 2, 4);
        const void* const* slot = reinterpret_cast<const void* const*>(b + 6 + rel);
        MEMORY_BASIC_INFORMATION sm{};
        if (VirtualQuery(slot, &sm, sizeof(sm)) && sm.State == MEM_COMMIT && !(sm.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            target = *slot;
    } else if (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0) {
        std::memcpy(&target, b + 2, 8);
    } else if (b[0] == 0x49 && b[1] == 0xBB) {
        std::memcpy(&target, b + 2, 8);
    }
    if (!target) {
        std::snprintf(out, sizeof(out), "%s: starts with %s(no jump)", name, hex);
        return out;
    }
    HMODULE tm = nullptr;
    wchar_t path[MAX_PATH] = {};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(target), &tm);
    if (tm) GetModuleFileNameW(tm, path, MAX_PATH);
    std::snprintf(out, sizeof(out), "%s: starts with %s-> jumps to %p in %s%s", name, hex, target,
                  tm ? ToUtf8(path).c_str() : "(unknown memory)",
                  tm == ownModule ? " (the loader itself)" : tm ? "  <-- ANOTHER MODULE HOOKS THIS FUNCTION" : "");
    return out;
}

}  // namespace

namespace {

// The first 16 bytes an export of a DLL file has on disk (before anyone patched it in memory). Reads only the
// parts of the file it needs (the AMD driver's DLLs are tens of megabytes). `why` gets the reason on failure.
bool ReadDiskExport(const std::wstring& path, const char* name, unsigned char out[16], const char** why = nullptr) {
    auto fail = [&](const char* r) {
        if (why) *why = r;
        return false;
    };
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail("file cannot be opened");
    struct Closer {
        HANDLE h;
        ~Closer() { CloseHandle(h); }
    } closer{h};
    LARGE_INTEGER fsize{};
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart <= 0) return fail("file size unknown");
    auto readAt = [&](unsigned long long off, void* dst, size_t len) {
        if (off > static_cast<unsigned long long>(fsize.QuadPart) ||
            len > static_cast<unsigned long long>(fsize.QuadPart) - off)
            return false;
        LARGE_INTEGER pos;
        pos.QuadPart = static_cast<LONGLONG>(off);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) return false;
        DWORD got = 0;
        return ReadFile(h, dst, static_cast<DWORD>(len), &got, nullptr) && got == len;
    };
    IMAGE_DOS_HEADER dos{};
    if (!readAt(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0)
        return fail("not a PE file");
    IMAGE_NT_HEADERS64 nt{};
    if (!readAt(static_cast<unsigned long long>(dos.e_lfanew), &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return fail("not a 64-bit PE file");
    const unsigned nsec = nt.FileHeader.NumberOfSections;
    if (nsec == 0 || nsec > 96) return fail("odd section count");
    std::vector<IMAGE_SECTION_HEADER> sec(nsec);
    const unsigned long long secOff = static_cast<unsigned long long>(dos.e_lfanew) +
                                      offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
    if (!readAt(secOff, sec.data(), nsec * sizeof(IMAGE_SECTION_HEADER))) return fail("section table unreadable");
    auto rvaToOff = [&](DWORD rva, unsigned long long* off) {
        for (unsigned i = 0; i < nsec; ++i) {
            const DWORD va = sec[i].VirtualAddress;
            const DWORD span = sec[i].Misc.VirtualSize > sec[i].SizeOfRawData ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
            if (rva >= va && rva < va + span) {
                *off = static_cast<unsigned long long>(rva - va) + sec[i].PointerToRawData;
                return true;
            }
        }
        return false;
    };
    const IMAGE_DATA_DIRECTORY dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    unsigned long long eo = 0;
    if (!dir.VirtualAddress || !rvaToOff(dir.VirtualAddress, &eo)) return fail("no export directory");
    IMAGE_EXPORT_DIRECTORY ex{};
    if (!readAt(eo, &ex, sizeof(ex))) return fail("export directory unreadable");
    if (ex.NumberOfNames == 0 || ex.NumberOfNames > 65536 || ex.NumberOfFunctions > 65536) return fail("odd export count");
    unsigned long long nOff = 0, oOff = 0, fOff = 0;
    if (!rvaToOff(ex.AddressOfNames, &nOff) || !rvaToOff(ex.AddressOfNameOrdinals, &oOff) ||
        !rvaToOff(ex.AddressOfFunctions, &fOff))
        return fail("export tables outside the sections");
    std::vector<DWORD> names(ex.NumberOfNames);
    std::vector<WORD> ords(ex.NumberOfNames);
    if (!readAt(nOff, names.data(), names.size() * 4) || !readAt(oOff, ords.data(), ords.size() * 2))
        return fail("export name table unreadable");
    const size_t want = std::strlen(name);
    for (DWORD i = 0; i < ex.NumberOfNames; ++i) {
        unsigned long long no = 0;
        if (!rvaToOff(names[i], &no)) continue;
        char nm[96] = {};
        const size_t take = want + 1 < sizeof(nm) ? want + 1 : sizeof(nm);
        if (!readAt(no, nm, take)) continue;
        if (std::strncmp(nm, name, want) != 0 || nm[want] != '\0') continue;
        if (ords[i] >= ex.NumberOfFunctions) return fail("ordinal out of range");
        DWORD fRva = 0;
        if (!readAt(fOff + static_cast<unsigned long long>(ords[i]) * 4, &fRva, 4)) return fail("function table unreadable");
        if (fRva >= dir.VirtualAddress && fRva < dir.VirtualAddress + dir.Size) return fail("the export is a forwarder");
        unsigned long long fo = 0;
        if (!rvaToOff(fRva, &fo)) return fail("function outside the sections");
        if (!readAt(fo, out, 16)) return fail("function bytes unreadable");
        return true;
    }
    return fail("name not in the export table");
}

// A stub that runs the original first instructions of a function a 5-byte detour (E9 rel32) replaced, then goes on
// at fn + 5. Only for the prologues known to be safe to copy: mov [rsp+d8],reg; a run of pushes; test reg,reg with
// jz/jnz rel8 (which is re-made as absolute jumps). Returns the stub length, 0 when the bytes are not one of those.
size_t BuildBypassStub(const unsigned char d[16], const unsigned char* fn, unsigned char* out) {
    size_t n = 0;
    auto absJmp = [&](const void* target) {
        out[n++] = 0xFF;  // jmp [rip+0] ; dq target
        out[n++] = 0x25;
        out[n++] = 0;
        out[n++] = 0;
        out[n++] = 0;
        out[n++] = 0;
        std::memcpy(out + n, &target, 8);
        n += 8;
    };
    // mov [rsp+disp8], reg: 48|4C 89 /r(mod 01, rm 100) 24 disp8
    if ((d[0] == 0x48 || d[0] == 0x4C) && d[1] == 0x89 && (d[2] & 0xC7) == 0x44 && d[3] == 0x24) {
        std::memcpy(out, d, 5);
        n = 5;
        absJmp(fn + 5);
        return n;
    }
    // Pushes: [REX] 50..57, covering exactly 5 bytes.
    {
        size_t pos = 0;
        bool ok = true;
        while (ok && pos < 5) {
            if (d[pos] >= 0x40 && d[pos] <= 0x4F && pos + 1 < 5 && d[pos + 1] >= 0x50 && d[pos + 1] <= 0x57) pos += 2;
            else if (d[pos] >= 0x50 && d[pos] <= 0x57) pos += 1;
            else ok = false;
        }
        if (ok && pos == 5) {
            std::memcpy(out, d, 5);
            n = 5;
            absJmp(fn + 5);
            return n;
        }
    }
    // test r64,r64 (48 85 /r, mod 11) + jz/jnz rel8
    if (d[0] == 0x48 && d[1] == 0x85 && (d[2] & 0xC0) == 0xC0 && (d[3] == 0x74 || d[3] == 0x75)) {
        std::memcpy(out, d, 3);
        n = 3;
        out[n++] = d[3] == 0x74 ? 0x75 : 0x74;  // the opposite condition skips the jump to the original target
        out[n++] = 14;                          // over the 14-byte absolute jump below
        absJmp(fn + 5 + static_cast<int8_t>(d[4]));
        absJmp(fn + 5);
        return n;
    }
    return 0;
}

}  // namespace

void FfxRuntime::ApplyHookBypass() {
    if (!bypass_hooks_ || !api_ || !loader_) return;
    static const char* const names[5] = {"ffxCreateContext", "ffxDestroyContext", "ffxConfigure", "ffxQuery", "ffxDispatch"};
    void** slots[5] = {reinterpret_cast<void**>(&api_->fn.CreateContext), reinterpret_cast<void**>(&api_->fn.DestroyContext),
                       reinterpret_cast<void**>(&api_->fn.Configure), reinterpret_cast<void**>(&api_->fn.Query),
                       reinterpret_cast<void**>(&api_->fn.Dispatch)};
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(loader_, path, MAX_PATH);
    static std::atomic<int> budget{12};
    for (int i = 0; i < 5; ++i) {
        const unsigned char* fn = static_cast<const unsigned char*>(raw_fn_[i]);
        if (!fn) continue;
        if (*slots[i] != raw_fn_[i]) continue;  // already bypassed
        unsigned char disk[16] = {};
        if (!ReadDiskExport(path, names[i], disk)) {
            if (budget.fetch_sub(1) > 0) LOGW("fsr: export %s: could not read its original bytes from %s", names[i], ToUtf8(path).c_str());
            continue;
        }
        unsigned char mem[16];
        std::memcpy(mem, fn, 16);
        if (std::memcmp(mem, disk, 16) == 0) continue;  // not hooked
        char hm[64] = {}, hd[64] = {};
        for (int k = 0; k < 16; ++k) {
            std::snprintf(hm + k * 3, 4, "%02X ", mem[k]);
            std::snprintf(hd + k * 3, 4, "%02X ", disk[k]);
        }
        if (mem[0] != 0xE9 || std::memcmp(mem + 5, disk + 5, 11) != 0) {
            if (budget.fetch_sub(1) > 0)
                LOGW("fsr: export %s is patched in a way this mod cannot step around (memory %s| file %s); calling through the patch", names[i], hm, hd);
            continue;
        }
        unsigned char stub[64] = {};
        const size_t len = BuildBypassStub(disk, fn, stub);
        if (!len) {
            if (budget.fetch_sub(1) > 0)
                LOGW("fsr: export %s is hooked and its original first instructions (%s) are not ones this mod can copy; calling through the hook", names[i], hd);
            continue;
        }
        // One page per stub: writing one never makes another stub's page unexecutable.
        void* page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!page) {
            LOGW("fsr: no memory for the hook bypass (error %lu)", GetLastError());
            return;
        }
        unsigned char* dst = static_cast<unsigned char*>(page);
        std::memcpy(dst, stub, len);
        DWORD old = 0;
        VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), dst, len);
        *slots[i] = dst;
        LOGI("fsr: export %s is hooked by another module; this mod calls the original code instead (stub %p, original first bytes %s)",
             names[i], static_cast<void*>(dst), hd);
    }
}

void FfxRuntime::RestoreAmdxcHooks() {
    if (!restore_amdxc_) return;
    static std::atomic<int> said{0};  // 1 = not loaded, 2 = clean, 3 = restored, 4 = cannot
    auto say = [&](int state) { return said.exchange(state) != state; };
    HMODULE mod = GetModuleHandleW(L"amdxc64.dll");
    if (!mod) {
        if (say(1)) LOGI("amdxc: amdxc64.dll is not loaded (yet); nothing to restore");
        return;
    }
    const char* kName = "AmdExtD3DCreateInterface";
    auto* fn = reinterpret_cast<unsigned char*>(GetProcAddress(mod, kName));
    wchar_t wpath[1024] = {};
    const DWORD wn = GetModuleFileNameW(mod, wpath, static_cast<DWORD>(sizeof(wpath) / sizeof(wpath[0])));
    // The file is read once (it is large); later calls only compare memory with the cached bytes.
    static unsigned char disk[16] = {};
    static bool have_disk = false;
    const char* why = "the export or the module path is missing";
    if (!fn || wn == 0 || wn >= sizeof(wpath) / sizeof(wpath[0]) ||
        (!have_disk && !(have_disk = ReadDiskExport(wpath, kName, disk, &why)))) {
        if (say(4))
            LOGW("amdxc: could not read the original %s from %s (%s); leaving it as it is", kName,
                 wn ? ToUtf8(wpath).c_str() : "?", why);
        return;
    }
    unsigned char mem[16];
    std::memcpy(mem, fn, 16);
    char hm[64] = {}, hd[64] = {};
    for (int k = 0; k < 16; ++k) {
        std::snprintf(hm + k * 3, 4, "%02X ", mem[k]);
        std::snprintf(hd + k * 3, 4, "%02X ", disk[k]);
    }
    if (std::memcmp(mem, disk, 16) == 0) {
        if (say(2)) LOGI("amdxc: %s is not hooked (%s)", kName, hd);
        return;
    }
    if (mem[0] != 0xE9 || std::memcmp(mem + 5, disk + 5, 3) != 0) {
        if (say(4))
            LOGW("amdxc: %s is patched in a way this mod does not undo (memory %s| file %s)", kName, hm, hd);
        return;
    }
    // One atomic 8-byte store puts the five original bytes back; the three after them are unchanged.
    DWORD old = 0;
    if (!VirtualProtect(fn, 16, PAGE_EXECUTE_READWRITE, &old)) {
        if (say(4)) LOGW("amdxc: VirtualProtect failed (error %lu); %s stays hooked", GetLastError(), kName);
        return;
    }
    LONG64 expect = 0, want = 0;
    std::memcpy(&expect, mem, 8);
    std::memcpy(&want, disk, 5);
    std::memcpy(reinterpret_cast<unsigned char*>(&want) + 5, mem + 5, 3);
    const LONG64 prev = InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(fn), want, expect);
    DWORD ignored = 0;
    VirtualProtect(fn, 16, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), fn, 16);
    if (prev == expect) {
        if (say(3))
            LOGI("amdxc: %s was hooked by another module (OptiScaler's amdxc64 hooks); the original code is back "
                 "(was %s| now %s)", kName, hm, hd);
    } else if (say(4)) {
        LOGW("amdxc: %s changed while it was being restored; left as it is", kName);
    }
}

bool FfxRuntime::Init(const std::wstring& dllDir, std::string* error) {
    std::lock_guard<std::mutex> lock(init_mu_);
    if (shut_down_.load()) {
        Fail(error, "FidelityFX runtime already shut down");
        return false;
    }
    if (init_done_) {
        if (!init_ok_) Fail(error, init_error_);
        return init_ok_;
    }
    init_done_ = true;
    const std::wstring loaderPath = dllDir + L"\\" + kLoaderName;
    const std::wstring fgPath = dllDir + L"\\" + kFrameGenName;
    if (!FileExists(loaderPath)) {
        init_error_ = "missing " + ToUtf8(loaderPath);
        Fail(error, init_error_);
        return false;
    }
    if (!FileExists(fgPath)) {
        init_error_ = "missing " + ToUtf8(fgPath);
        Fail(error, init_error_);
        return false;
    }
    InternalCallScope internal;  // our own LoadLibrary is not the game's
    // The loader looks for the effect DLLs in its own folder as its last step.
    // Absolute path and the DLL's own folder as a search location: nothing
    // from the game folder or the PATH is picked up in its place.
    loader_ = LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!loader_) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "LoadLibraryEx(%s) failed: error %lu", "amd_fidelityfx_loader_dx12.dll",
                      GetLastError());
        init_error_ = buf;
        Fail(error, init_error_);
        return false;
    }
    api_ = new Api();
    // Resolved by hand: AMD's ffxLoadFunctions helper is an empty function unless _WINDOWS is defined.
    api_->fn.CreateContext = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(loader_, "ffxCreateContext"));
    api_->fn.DestroyContext = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(loader_, "ffxDestroyContext"));
    api_->fn.Configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(loader_, "ffxConfigure"));
    api_->fn.Query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(loader_, "ffxQuery"));
    api_->fn.Dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(loader_, "ffxDispatch"));
    if (!api_->fn.CreateContext || !api_->fn.DestroyContext || !api_->fn.Configure || !api_->fn.Query ||
        !api_->fn.Dispatch) {
        init_error_ = "amd_fidelityfx_loader_dx12.dll does not export the five ffx functions";
        Fail(error, init_error_);
        delete api_;
        api_ = nullptr;
        return false;
    }
    dir_ = dllDir;
    raw_fn_[0] = reinterpret_cast<void*>(api_->fn.CreateContext);
    raw_fn_[1] = reinterpret_cast<void*>(api_->fn.DestroyContext);
    raw_fn_[2] = reinterpret_cast<void*>(api_->fn.Configure);
    raw_fn_[3] = reinterpret_cast<void*>(api_->fn.Query);
    raw_fn_[4] = reinterpret_cast<void*>(api_->fn.Dispatch);
    LogExportPrologues();
    ApplyHookBypass();
    RestoreAmdxcHooks();
    init_ok_ = true;
    initialized_.store(true);
    return true;
}

bool FfxRuntime::CreateSwapChain(ID3D12CommandQueue* queue, IDXGIFactory* factory, HWND hwnd,
                                 const DXGI_SWAP_CHAIN_DESC1& desc, IDXGISwapChain4** out, std::string* error) {
    if (!initialized_.load() || shut_down_.load() || !api_) {
        Fail(error, "FidelityFX runtime not initialised");
        return false;
    }
    if (!queue || !factory || !hwnd || !out) {
        Fail(error, "CreateSwapChain: null argument");
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (sc_ctx_) {
        Fail(error, "a swap chain context exists already");
        return false;
    }
    // The swap chain context asks the driver for its flip-meter / frame pacing interfaces when it is created:
    // the original driver entry point has to be back by then, not only when the frame generation context follows.
    RestoreAmdxcHooks();
    InternalCallScope internal;
    DXGI_SWAP_CHAIN_DESC1 d = desc;
    ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
    create.swapchain = out;
    create.hwnd = hwnd;
    create.desc = &d;
    create.fullscreenDesc = nullptr;
    create.dxgiFactory = factory;
    create.gameQueue = queue;
    ffxContext ctx = nullptr;
    *out = nullptr;
    const ffxReturnCode_t rc = api_->fn.CreateContext(&ctx, &create.header, nullptr);
    if (rc != FFX_API_RETURN_OK || !ctx || !*out) {
        Fail(error, Fmt("ffxCreateContext(frame generation swap chain)", rc));
        if (ctx) api_->fn.DestroyContext(&ctx, nullptr);
        if (*out) {
            (*out)->Release();
            *out = nullptr;
        }
        errors_.fetch_add(1);
        return false;
    }
    sc_ctx_ = ctx;
    frame_id_ = 0;
    return true;
}

namespace {

// The provider versions of frame generation the SDK offers on this device (FSR 4's ML frame generation, FSR 3.1's,
// ...) with AMD's names.
struct ProviderList {
    uint64_t count = 0;
    uint64_t ids[16] = {};
    const char* names[16] = {};
    const char* Name(uint64_t i) const { return i < count && names[i] ? names[i] : "?"; }
};

// Fills *out and, with `say`, logs the list. False when the SDK offers none to choose from.
bool QueryFrameGenerationProviders(PfnFfxQuery query, ID3D12Device* device, ProviderList* out, bool say) {
    uint64_t count = 0;
    ffxQueryDescGetVersions q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    q.device = device;
    q.outputCount = &count;
    ffxReturnCode_t rc = query(nullptr, &q.header);
    if (rc != FFX_API_RETURN_OK || count == 0 || count > 16) {
        if (say) LOGI("fsr: frame generation providers: query returned %s, %llu version(s)", FfxResultName(rc),
                      static_cast<unsigned long long>(count));
        return false;
    }
    uint64_t cap = count;
    q.outputCount = &cap;
    q.versionIds = out->ids;
    q.versionNames = out->names;
    rc = query(nullptr, &q.header);
    if (rc != FFX_API_RETURN_OK) {
        if (say) LOGI("fsr: frame generation providers: names query returned %s", FfxResultName(rc));
        return false;
    }
    out->count = cap < 16 ? cap : 16;
    if (say)
        for (uint64_t i = 0; i < out->count; ++i)
            LOGI("fsr: frame generation provider [%llu] id 0x%llX '%s'", static_cast<unsigned long long>(i),
                 static_cast<unsigned long long>(out->ids[i]), out->Name(i));
    return true;
}

}  // namespace

bool FfxRuntime::EnsureContext(ID3D12Device* device, IDXGISwapChain4* chain, const FfxContextKey& key,
                               bool* recreated, std::string* error) {
    if (recreated) *recreated = false;
    if (!initialized_.load() || shut_down_.load() || !api_ || !sc_ctx_ || !device || !chain) {
        Fail(error, "FidelityFX runtime or swap chain not ready");
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (fg_ctx_ && key_ == key) return true;
    }
    if (fg_ctx_) DisableAndDestroyContext(chain);  // takes the lock itself
    RestoreAmdxcHooks();  // a mod that hooked the driver interfaces after Init is stepped around too
    std::lock_guard<std::mutex> lock(mu_);
    InternalCallScope internal;
    ffxCreateContextDescFrameGeneration create{};
    create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
    create.flags = key.createFlags;
    create.displaySize = {key.displayW, key.displayH};
    create.maxRenderSize = {key.displayW, key.displayH};
    create.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    ffxCreateContextDescFrameGenerationVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
    version.version = FFX_FRAMEGENERATION_VERSION;
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;

    static std::atomic<int> listBudget{4};
    ProviderList providers;
    const bool listed =
        QueryFrameGenerationProviders(api_->fn.Query, device, &providers, listBudget.fetch_sub(1) > 0);

    // The providers to try, in order; -1 = the SDK's own choice. With fg_provider=auto the others follow the SDK's
    // choice (or the one that worked before), because on some setups the SDK's choice is refused: an older
    // frame generation DLL from OptiScaler's folder or an older driver can make ffxCreateContext return
    // FFX_API_RETURN_ERROR_PARAMETER for it while the next provider works. A provider set in the ini is used alone.
    int order[18];
    int tries = 0;
    auto add = [&](int idx) {
        for (int i = 0; i < tries; ++i)
            if (order[i] == idx) return;
        order[tries++] = idx;
    };
    if (provider_index_ >= 0) {
        if (listed && static_cast<uint64_t>(provider_index_) < providers.count) {
            add(provider_index_);
        } else {
            LOGW("fsr: fg_provider=%d: the SDK lists %llu provider version(s); using its choice", provider_index_,
                 static_cast<unsigned long long>(providers.count));
            add(-1);
        }
    } else {
        if (listed && working_provider_ >= 0 && static_cast<uint64_t>(working_provider_) < providers.count)
            add(working_provider_);
        add(-1);
        if (listed)
            for (uint64_t i = 0; i < providers.count; ++i) add(static_cast<int>(i));
    }

    ffxContext ctx = nullptr;
    ffxReturnCode_t firstRc = FFX_API_RETURN_OK;
    int usedProvider = -2;
    for (int t = 0; t < tries; ++t) {
        const int idx = order[t];
        ffxOverrideVersion providerOverride{};
        if (idx >= 0) {
            providerOverride.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
            providerOverride.versionId = providers.ids[idx];
            create.header.pNext = &providerOverride.header;
            providerOverride.header.pNext = &version.header;
        } else {
            create.header.pNext = &version.header;
        }
        version.header.pNext = &backend.header;
        ctx = nullptr;
        const ffxReturnCode_t rc = api_->fn.CreateContext(&ctx, &create.header, nullptr);
        if (rc == FFX_API_RETURN_OK && ctx) {
            usedProvider = idx;
            break;
        }
        ctx = nullptr;
        if (t == 0) firstRc = rc;
        if (provider_index_ >= 0) {
            LOGI("fsr: fg_provider=%d: frame generation provider [%d] '%s' failed: %s", provider_index_, idx,
                 idx >= 0 ? providers.Name(static_cast<uint64_t>(idx)) : "SDK's choice", FfxResultName(rc));
        } else if (tries > 1) {
            if (idx >= 0)
                LOGW("fsr: frame generation context with provider [%d] '%s' failed: %s", idx,
                     providers.Name(static_cast<uint64_t>(idx)), FfxResultName(rc));
            else
                LOGW("fsr: frame generation context with the SDK's own choice of provider failed: %s; trying the "
                     "other providers", FfxResultName(rc));
        }
    }
    if (usedProvider == -2) {
        std::string text = Fmt("ffxCreateContext(frame generation)", static_cast<uint32_t>(firstRc));
        if (tries > 1) text += " (every provider tried; see bridge.log)";
        Fail(error, text);
        errors_.fetch_add(1);
        return false;
    }
    if (usedProvider >= 0 && provider_index_ < 0) {
        // Remembered, so the next context (a new resolution, new flags) starts with the one that works.
        const bool changed = working_provider_ != usedProvider;
        working_provider_ = usedProvider;
        if (changed)
            LOGW("fsr: frame generation uses provider [%d] '%s' because the SDK's own choice failed. Set fg_provider=%d "
                 "in ac-fsrfg.ini to skip the failed try.", usedProvider, providers.Name(static_cast<uint64_t>(usedProvider)),
                 usedProvider);
    }
    {
        ffxQueryGetProviderVersion inUse{};
        inUse.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const ffxReturnCode_t qrc = api_->fn.Query(&ctx, &inUse.header);
        if (qrc == FFX_API_RETURN_OK && inUse.versionName)
            LOGI("fsr: frame generation provider in use: id 0x%llX '%s'", static_cast<unsigned long long>(inUse.versionId),
                 inUse.versionName);
    }
    fg_ctx_ = ctx;
    key_ = key;
    if (recreated) *recreated = true;
    return true;
}

bool FfxRuntime::QueryMemory(ID3D12Device* device, const FfxContextKey& key, uint64_t* totalBytes,
                             std::string* error) {
    if (!initialized_.load() || shut_down_.load() || !api_ || !device || !totalBytes) {
        Fail(error, "FidelityFX runtime not ready");
        return false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    InternalCallScope internal;
    FfxApiEffectMemoryUsage usage{};
    ffxQueryDescFrameGenerationGetGPUMemoryUsageV2 q{};
    q.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE_V2;
    q.device = device;
    q.maxRenderSize = {key.displayW, key.displayH};
    q.displaySize = {key.displayW, key.displayH};
    q.createFlags = key.createFlags;
    q.dispatchFlags = 0;
    q.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    q.hudlessBackBufferFormat = FFX_API_SURFACE_FORMAT_UNKNOWN;
    q.gpuMemoryUsageFrameGeneration = &usage;
    // The query needs the DX12 backend to reach the right provider.
    ffxCreateBackendDX12Desc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;
    q.header.pNext = &backend.header;
    const ffxReturnCode_t rc = api_->fn.Query(nullptr, &q.header);
    if (rc != FFX_API_RETURN_OK) {
        Fail(error, Fmt("ffxQuery(GetGPUMemoryUsageV2)", rc));
        return false;
    }
    *totalBytes = usage.totalUsageInBytes;
    return true;
}

int32_t FfxRuntime::FgDispatchCallback(void* params, void* userContext) {
    FfxRuntime& rt = Get();
    if (!rt.api_ || !userContext || !params) return FFX_API_RETURN_ERROR_PARAMETER;
    auto* desc = static_cast<ffxDispatchDescFrameGeneration*>(params);
    static std::atomic<int> logged{4};
    const bool say = logged.fetch_sub(1) > 0;
    if (say)
        LOGI("step: interpolation callback (frame %llu, reset %d, command list %p, present color %p, output %p) ...",
             static_cast<unsigned long long>(desc->frameID), desc->reset ? 1 : 0, desc->commandList,
             desc->presentColor.resource, desc->outputs[0].resource);
    const ffxReturnCode_t rc = rt.api_->fn.Dispatch(static_cast<ffxContext*>(userContext), &desc->header);
    if (say) LOGI("step: interpolation callback -> 0x%X", static_cast<unsigned>(rc));
    return static_cast<int32_t>(rc);
}

bool FfxRuntime::Prepare(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* depth, ID3D12Resource* mvec,
                         const FfxFrameParams& p, uint64_t frameId, std::string* error) {
    if (!api_ || !fg_ctx_ || !cmdList || !depth || !mvec) {
        Fail(error, "Prepare: no context, command list or texture");
        return false;
    }
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float frameMs = 16.667f;
    if (last_prepare_.QuadPart != 0 && freq.QuadPart != 0) {
        const double ms = 1000.0 * static_cast<double>(now.QuadPart - last_prepare_.QuadPart) /
                          static_cast<double>(freq.QuadPart);
        // A pause (menu, minimize) must not look like one very long frame.
        frameMs = static_cast<float>(ms < 1.0 ? 1.0 : (ms > 250.0 ? 250.0 : ms));
    }
    last_prepare_ = now;

    InternalCallScope internal;
    ffxDispatchDescFrameGenerationPrepareV2 d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    d.frameID = frameId;
    d.flags = 0;
    d.commandList = cmdList;
    d.renderSize = {p.renderW, p.renderH};
    d.jitterOffset = {p.jitterX, p.jitterY};
    d.motionVectorScale = {p.mvScaleX, p.mvScaleY};
    d.frameTimeDelta = frameMs;
    d.reset = p.reset;
    d.cameraNear = p.cameraNear;
    d.cameraFar = p.cameraFar;
    d.cameraFovAngleVertical = p.cameraFovY;
    d.viewSpaceToMetersFactor = 0.0f;  // unknown scale: AC's world units are meters, but the SDK sample also passes 0
    d.depth = ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMMON);
    d.motionVectors = ffxApiGetResourceDX12(mvec, FFX_API_RESOURCE_STATE_COMMON);
    for (int i = 0; i < 3; ++i) {
        d.cameraPosition[i] = p.cameraPos[i];
        d.cameraUp[i] = p.cameraUp[i];
        d.cameraRight[i] = p.cameraRight[i];
        d.cameraForward[i] = p.cameraFwd[i];
    }
    const ffxReturnCode_t rc = api_->fn.Dispatch(static_cast<ffxContext*>(&fg_ctx_), &d.header);
    if (rc != FFX_API_RETURN_OK) {
        Fail(error, Fmt("ffxDispatch(PrepareV2)", rc));
        errors_.fetch_add(1);
        return false;
    }
    return true;
}

bool FfxRuntime::Configure(IDXGISwapChain4* chain, bool enabled, uint64_t frameId, std::string* error) {
    if (!api_ || !fg_ctx_ || !chain) {
        Fail(error, "Configure: no context or swap chain");
        return false;
    }
    InternalCallScope internal;
    ffxConfigureDescFrameGeneration cfg{};
    cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    cfg.swapChain = chain;
    cfg.presentCallback = nullptr;  // the game's own HUD is part of the frame; no UI composition
    cfg.presentCallbackUserContext = nullptr;
    cfg.frameGenerationCallback = reinterpret_cast<FfxApiFrameGenerationDispatchFunc>(&FgDispatchCallback);
    cfg.frameGenerationCallbackUserContext = &fg_ctx_;
    cfg.frameGenerationEnabled = enabled;
    cfg.allowAsyncWorkloads = (key_.createFlags & FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT) != 0;
    cfg.HUDLessColor = {};
    cfg.flags = 0;
    cfg.onlyPresentGenerated = false;
    cfg.generationRect.left = 0;
    cfg.generationRect.top = 0;
    cfg.generationRect.width = static_cast<int32_t>(key_.displayW);
    cfg.generationRect.height = static_cast<int32_t>(key_.displayH);
    cfg.frameID = frameId;
    const ffxReturnCode_t rc = api_->fn.Configure(static_cast<ffxContext*>(&fg_ctx_), &cfg.header);
    if (rc != FFX_API_RETURN_OK) {
        Fail(error, Fmt("ffxConfigure(frame generation)", rc));
        errors_.fetch_add(1);
        return false;
    }
    return true;
}

void FfxRuntime::DisableAndDestroyContext(IDXGISwapChain4* chain) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!api_ || !fg_ctx_) return;
    InternalCallScope internal;
    if (chain) {
        // Disabling waits for the interpolation and UI work still in flight;
        // without it, destroying the context can delete resources the GPU
        // still uses (D3D12 error #921).
        ffxConfigureDescFrameGeneration cfg{};
        cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
        cfg.swapChain = chain;
        cfg.frameGenerationEnabled = false;
        cfg.presentCallback = nullptr;
        cfg.HUDLessColor = {};
        const ffxReturnCode_t rc = api_->fn.Configure(static_cast<ffxContext*>(&fg_ctx_), &cfg.header);
        if (rc != FFX_API_RETURN_OK) LOGW("fsr: %s", Fmt("ffxConfigure(disable)", rc).c_str());
    }
    const ffxReturnCode_t rc = api_->fn.DestroyContext(static_cast<ffxContext*>(&fg_ctx_), nullptr);
    if (rc != FFX_API_RETURN_OK) LOGW("fsr: %s", Fmt("ffxDestroyContext(frame generation)", rc).c_str());
    fg_ctx_ = nullptr;
    key_ = {};
}

void FfxRuntime::DestroySwapChainContext() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!api_ || !sc_ctx_) return;
    InternalCallScope internal;
    const ffxReturnCode_t rc = api_->fn.DestroyContext(static_cast<ffxContext*>(&sc_ctx_), nullptr);
    if (rc != FFX_API_RETURN_OK) LOGW("fsr: %s", Fmt("ffxDestroyContext(swap chain)", rc).c_str());
    sc_ctx_ = nullptr;
}

void FfxRuntime::LogLoadedModules() const {
    const HMODULE modules[2] = {loader_, GetModuleHandleW(kFrameGenName)};
    const wchar_t* names[2] = {kLoaderName, kFrameGenName};
    for (int i = 0; i < 2; ++i) {
        if (!modules[i]) {
            LOGI("fsr: %s is not loaded (the loader loads it with the first context)", ToUtf8(names[i]).c_str());
            continue;
        }
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(modules[i], path, MAX_PATH);
        LOGI("fsr: %s, version %s", ToUtf8(path).c_str(), ModuleVersionText(modules[i]).c_str());
        if (!dir_.empty() && std::wstring(path).find(dir_) != 0)
            LOGI("fsr: %s was already loaded from another folder (OptiScaler?); that copy is used, not %s",
                 ToUtf8(names[i]).c_str(), ToUtf8(dir_).c_str());
    }
    // Other frame generation code in this process: two of them in one swap chain chain end in a driver crash.
    static const wchar_t* const others[] = {L"libxess_fg.dll", L"libxell.dll", L"libxess.dll", L"amd_fidelityfx_dx12.dll",
                                           L"amdxcffx64.dll", L"nvngx_dlssg.dll", L"sl.interposer.dll",
                                           L"sl.dlss_g.dll", L"dlss-enabler.dll", L"dlss-enabler-headless.dll",
                                           L"dlssg_to_fsr3_amd_is_better.dll", L"d3d12.dll", L"d3d11.dll"};
    std::string found;
    for (const wchar_t* n : others) {
        HMODULE m = GetModuleHandleW(n);
        if (!m) continue;
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(m, path, MAX_PATH);
        found += "\n    " + ToUtf8(path);
    }
    LOGI("fsr: related modules loaded in this process:%s", found.empty() ? " none" : found.c_str());
    if (GetModuleHandleW(L"libxess_fg.dll") || GetModuleHandleW(L"nvngx_dlssg.dll") || GetModuleHandleW(L"sl.dlss_g.dll"))
        LOGW("fsr: another frame generation (XeFG / DLSS-G) is loaded in this process: it presents through the same "
             "swap chain path; turn it off in that mod before judging ac-fsrfg");
    LogExportPrologues();
    const_cast<FfxRuntime*>(this)->ApplyHookBypass();  // a mod that hooked after Init is stepped around too
}

void FfxRuntime::LogExportPrologues() const {
    static std::atomic<int> budget{4};
    if (!api_ || budget.fetch_sub(1) <= 0) return;
    const struct { const char* name; const void* fn; } list[] = {
        {"ffxCreateContext", reinterpret_cast<const void*>(api_->fn.CreateContext)},
        {"ffxDestroyContext", reinterpret_cast<const void*>(api_->fn.DestroyContext)},
        {"ffxConfigure", reinterpret_cast<const void*>(api_->fn.Configure)},
        {"ffxQuery", reinterpret_cast<const void*>(api_->fn.Query)},
        {"ffxDispatch", reinterpret_cast<const void*>(api_->fn.Dispatch)},
    };
    for (const auto& e : list) LOGI("fsr: export %s", DescribePrologue(e.name, e.fn, loader_).c_str());
}

void FfxRuntime::Shutdown() {
    shut_down_.store(true);
}

}  // namespace acdb
