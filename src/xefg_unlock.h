#pragma once
// Lifts Intel's limit of one generated frame (2X) in libxess_fg.dll on a GPU that is not Intel's.
//
// Intel gates multi frame generation on the provider build, not on the hardware: on another vendor's
// GPU xefgSwapChainGetProperties reports one generated frame. The gate is a handful of instructions in
// the provider. This module changes them in the memory of the loaded library, the file on disk stays
// as it is, and only for a build it knows byte for byte (the PE time stamp and size of image, and the
// original bytes at every site). Anything else is left untouched.
//
// The sites were checked byte for byte against libxess_fg.dll 1.3.1.78 (not part of this package). They
// are the places OptiScaler's own XeFG unlock reports for the same build (provider build 0x69cb0f4d).
#include <windows.h>

#include <string>

namespace acdb {

enum class XeFgUnlockResult {
    Disabled,         // xefg_unlock=0
    Applied,          // the bridge patched the library
    AlreadyUnlocked,  // OptiScaler or a plugin patched it before
    UnknownBuild,     // not a build the bridge knows: nothing was changed
    Mismatch,         // a known build but other bytes than expected: nothing was changed
    Failed,           // writing the patch failed: whatever was written is undone
};

const char* XeFgUnlockResultName(XeFgUnlockResult r);

// Patches the mapped libxess_fg.dll in place (before any XeFG context exists). Logs what it did and
// puts a short reason into *why. Idempotent for a library that is unlocked already.
XeFgUnlockResult UnlockXeFgProvider(HMODULE fg, std::string* why);

}  // namespace acdb
