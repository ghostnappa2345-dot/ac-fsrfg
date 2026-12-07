#pragma once
// The camera and motion-vector inputs of AMD frame generation for one frame
// (spec 6.7), built from CSP's DLSS inputs and the Lua app's camera snapshot.
#include <cstdint>
#include <string>

#include "camera_layout.h"
#include "ffx_runtime.h"
#include "ngx_params.h"

namespace acdb {

// DLSS.Feature.Create.Flags bits that CSP passes to NGX (nvsdk_ngx_defs.h
// NVSDK_NGX_DLSS_Feature_Flags) and that map to frame generation's flags.
namespace dlss_create_flags {
constexpr uint32_t kIsHDR = kNgxDlssFlagIsHDR;
constexpr uint32_t kMVLowRes = kNgxDlssFlagMVLowRes;
constexpr uint32_t kMVJittered = kNgxDlssFlagMVJittered;
constexpr uint32_t kDepthInverted = kNgxDlssFlagDepthInverted;
}  // namespace dlss_create_flags
static_assert(dlss_create_flags::kIsHDR == 1u && dlss_create_flags::kMVLowRes == 2u &&
                  dlss_create_flags::kMVJittered == 4u && dlss_create_flags::kDepthInverted == 8u,
              "NVSDK_NGX_DLSS_Feature_Flags bits (nvsdk_ngx_defs.h)");

// What CaptureCoordinator took from CSP's DLSS evaluate for this frame.
struct CaptureParams {
    float jitterX = 0, jitterY = 0;      // Jitter.Offset.X/Y, render pixels
    float mvScaleX = 0, mvScaleY = 0;    // MV.Scale.X/Y (CSP: -(render size))
    uint32_t renderW = 0, renderH = 0;   // render size the MV scale refers to
    uint32_t createFlags = 0;            // DLSS.Feature.Create.Flags
    bool ngxReset = false;               // the evaluate's Reset
};

struct FrameConstantsOptions {
    bool flipHandedness = false;     // camera_flip_handedness
    bool negateSide = false;         // camera_negate_side
    float jitterSign = -1.0f;        // fsr_jitter_sign: -1 as AMD's sample, 1 as NGX hands it over
    bool flipMotionVectors = false;  // fsr_flip_mv: negate NGX's MV scale
};

struct ConstantsInput {
    const CameraLayout* cur = nullptr;   // frame N, required
    const CameraLayout* prev = nullptr;  // frame N-1; null: no previous camera
    CaptureParams capture;
    bool prevFrameHadInputs = false;     // frame N-1 was presented with frame generation inputs
    FrameConstantsOptions options;
};

// Fills *out from the two snapshots and the capture. false with *why when an
// input is not usable (not finite, a degenerate camera basis, a zero MV scale
// or render size); *out is left alone then.
bool BuildFrameParams(const ConstantsInput& in, FfxFrameParams* out, std::string* why);

// One line for the log: the camera, the jitter and MV scale, the flags.
std::string FormatParamsForLog(const FfxFrameParams& p);

}  // namespace acdb
