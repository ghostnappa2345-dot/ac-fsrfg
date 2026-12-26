#include "xefg_unlock.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace acdb {

namespace {

// The build the sites below belong to: libxess_fg.dll 1.3.1.78, PE time stamp 0x69CB0F4D.
constexpr DWORD kBuildTimeStamp = 0x69CB0F4D;
constexpr DWORD kBuildImageSize = 0x015ED000;

// Generated frames the library reports after the unlock (3 = 4X). The bridge asks for at most 3.
constexpr uint8_t kAllowed = 3;
// Counts that other unlockers write (OptiScaler 7, others 5): taken as "unlocked already".
constexpr uint8_t kOtherMin = 2;
constexpr uint8_t kOtherMax = 8;

// One place in the library. `original` is Intel's code. A site is either a jump that is turned
// into one that always goes the other way (`unlocked`), or an instruction whose immediate is the
// number of generated frames (`count_at` is its offset in the instruction).
struct Site {
    const char* name;
    uint32_t rva;
    uint8_t length;
    uint8_t original[10];
    uint8_t unlocked[10];  // jump sites
    int count_at;          // -1: a jump site
    uint8_t count_original;
    bool needs_patch;      // false: Intel's value is enough for the bridge (it asks for 3 at most)
};

const Site kSites[] = {
    // jne rel32 -> jmp rel32 to the same place: skips the "one frame only" fallback on a foreign GPU.
    {"U1/frame-count-fallback", 0x20DA4F, 6,
     {0x0F, 0x85, 0xCC, 0x00, 0x00, 0x00}, {0xE9, 0xCD, 0x00, 0x00, 0x00, 0x90}, -1, 0, true},
    // je +9 -> jmp +6: the check that lowers the model on a foreign GPU is passed.
    {"U2/model-downgrade", 0x1A5DE4, 2, {0x74, 0x09}, {0xEB, 0x06}, -1, 0, true},
    // mov ebx, 3: the default ceiling is 3 already (4X); nothing to change for the bridge.
    {"U3/default-ceiling", 0x1A517D, 5, {0xBB, 0x03, 0x00, 0x00, 0x00}, {}, 1, 3, false},
    // mov dword [rdi+0x16C], 1: the clamp of the override.
    {"U4/override-clamp", 0x1A45C2, 10,
     {0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00}, {}, 6, 1, true},
    // mov eax, 1: the maximum the library reports.
    {"U5/reported-maximum", 0x20973B, 5, {0xB8, 0x01, 0x00, 0x00, 0x00}, {}, 1, 1, true},
};
constexpr size_t kSiteCount = sizeof(kSites) / sizeof(kSites[0]);

enum class State { Original, Unlocked, Other };

// The bytes the site has when the bridge has patched it.
void Target(const Site& s, uint8_t* out) {
    if (s.count_at < 0) {
        std::memcpy(out, s.unlocked, s.length);
    } else {
        std::memcpy(out, s.original, s.length);
        out[s.count_at] = kAllowed;
    }
}

State Classify(const Site& s, const uint8_t* cur) {
    if (std::memcmp(cur, s.original, s.length) == 0) return State::Original;
    if (s.count_at < 0) return std::memcmp(cur, s.unlocked, s.length) == 0 ? State::Unlocked : State::Other;
    // An immediate: every byte but the count is Intel's, the count is another value.
    for (uint8_t i = 0; i < s.length; ++i) {
        if (i == s.count_at) continue;
        if (cur[i] != s.original[i]) return State::Other;
    }
    const uint8_t v = cur[s.count_at];
    if (v >= kOtherMin && v <= kOtherMax) return State::Unlocked;
    return State::Other;
}

std::string Hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), i ? " %02X" : "%02X", p[i]);
        s += b;
    }
    return s;
}

bool WriteCode(uint8_t* where, const uint8_t* bytes, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect(where, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(where, bytes, n);
    DWORD ignore = 0;
    VirtualProtect(where, n, old, &ignore);
    FlushInstructionCache(GetCurrentProcess(), where, n);
    return true;
}

}  // namespace

const char* XeFgUnlockResultName(XeFgUnlockResult r) {
    switch (r) {
        case XeFgUnlockResult::Disabled: return "disabled";
        case XeFgUnlockResult::Applied: return "applied";
        case XeFgUnlockResult::AlreadyUnlocked: return "already unlocked";
        case XeFgUnlockResult::UnknownBuild: return "unknown build";
        case XeFgUnlockResult::Mismatch: return "bytes differ";
        case XeFgUnlockResult::Failed: return "failed";
    }
    return "?";
}

XeFgUnlockResult UnlockXeFgProvider(HMODULE fg, std::string* why) {
    auto done = [&](XeFgUnlockResult r, const std::string& text) {
        if (why) *why = text;
        return r;
    };
    if (!fg) return done(XeFgUnlockResult::UnknownBuild, "libxess_fg.dll is not loaded");

    uint8_t* base = reinterpret_cast<uint8_t*>(fg);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return done(XeFgUnlockResult::UnknownBuild, "not a PE image");
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return done(XeFgUnlockResult::UnknownBuild, "not a 64-bit PE image");

    const DWORD stamp = nt->FileHeader.TimeDateStamp;
    const DWORD size = nt->OptionalHeader.SizeOfImage;
    char build[96];
    std::snprintf(build, sizeof(build), "libxess_fg.dll build 0x%08X, image size 0x%X", stamp, size);
    if (stamp != kBuildTimeStamp || size != kBuildImageSize) {
        std::string text = std::string(build) + " is not a build the bridge can unlock (it knows 0x69CB0F4D, 1.3.1.78)";
        LOGW("xefg: unlock: %s; nothing was changed", text.c_str());
        return done(XeFgUnlockResult::UnknownBuild, text);
    }

    // Read every site first; change nothing unless all of them are as expected.
    State state[kSiteCount];
    int original = 0, unlocked = 0;
    for (size_t i = 0; i < kSiteCount; ++i) {
        const Site& s = kSites[i];
        if (s.rva + s.length > size) return done(XeFgUnlockResult::Mismatch, "a site lies outside the image");
        state[i] = Classify(s, base + s.rva);
        if (state[i] == State::Other) {
            std::string text = std::string(build) + ": " + s.name + " holds " + Hex(base + s.rva, s.length) +
                               ", not the bytes the bridge expects";
            LOGW("xefg: unlock: %s; nothing was changed", text.c_str());
            return done(XeFgUnlockResult::Mismatch, text);
        }
        if (s.needs_patch) (state[i] == State::Original ? original : unlocked)++;
    }
    if (original == 0 && unlocked > 0) {
        LOGI("xefg: unlock: %s is unlocked already (OptiScaler or a plugin did it)", build);
        return done(XeFgUnlockResult::AlreadyUnlocked, "unlocked by OptiScaler or a plugin");
    }
    if (original > 0 && unlocked > 0) {
        std::string text = std::string(build) + " is patched in part (" + std::to_string(unlocked) + " of " +
                           std::to_string(original + unlocked) + " sites)";
        LOGW("xefg: unlock: %s; nothing was changed", text.c_str());
        return done(XeFgUnlockResult::Mismatch, text);
    }

    // Write; on a failure put the first bytes back.
    uint8_t before[kSiteCount][10] = {};
    size_t written = 0;
    bool ok = true;
    for (size_t i = 0; i < kSiteCount && ok; ++i) {
        const Site& s = kSites[i];
        if (!s.needs_patch) continue;
        uint8_t target[10];
        Target(s, target);
        std::memcpy(before[i], base + s.rva, s.length);
        ok = WriteCode(base + s.rva, target, s.length) && std::memcmp(base + s.rva, target, s.length) == 0;
        if (ok) ++written;
        else LOGW("xefg: unlock: %s could not be written (error %lu)", s.name, GetLastError());
    }
    if (!ok) {
        for (size_t i = 0; i < kSiteCount; ++i) {
            const Site& s = kSites[i];
            if (!s.needs_patch || std::memcmp(base + s.rva, s.original, s.length) == 0) continue;
            if (std::memcmp(base + s.rva, before[i], s.length) != 0) WriteCode(base + s.rva, before[i], s.length);
        }
        return done(XeFgUnlockResult::Failed, "the patch could not be written");
    }
    LOGI("xefg: unlock: %s: %zu sites patched in memory (the file on disk is unchanged), up to %uX", build, written,
         static_cast<unsigned>(kAllowed) + 1u);
    return done(XeFgUnlockResult::Applied, "patched in memory by the bridge");
}

}  // namespace acdb
