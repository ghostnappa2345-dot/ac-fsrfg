// FrameParams: the camera and motion-vector inputs of AMD frame generation (spec 6.7).
//
// Which way CSP's camera side points. The Lua SDK does not say (ac_apps/
// lib.lua: "cameraLook: Points forward", cameraUp and cameraSide without a
// word), so the default rests on how scripts use the vectors (paths under
// the game's extension folder, CSP build installed on 2026-09-28):
//  - CSP's own code builds side vectors as cross(look, up):
//    internal/lua-shared/sim/ghost.lua:156, the csp-traffic-tool's
//    TrafficCar.lua:323, cockpit camera "True Motion" cockpit.lua:2189. A
//    published app uses ac.getCameraSide() interchangeably with
//    cross(look, up) (github.com/sug44/FpvDroneForAC src/drone.lua:64/154).
//    So side = cross(fwd, up); the open question is only which way that
//    points on screen.
//  - The screen's right: an app moves the camera by +cameraSide on the Right
//    arrow key and by -cameraSide on Left (github.com/Sahneisttoll/
//    AssettoLuaStuff apps/SahneExtra/extras/replay.lua:92-97). Track maps
//    place world (x, z) at ((x + X_OFFSET) / SCALE_FACTOR,
//    (z + Z_OFFSET) / SCALE_FACTOR) on map.png with image y downwards
//    (apps/lua/TrafficTool/src/ui/PedestrianPhoneUI.lua:1174), which is an
//    unmirrored top-down view only if cross(look, up) is the screen's right.
//    CSP's chaser cameras name cross(dir, up) "carRight"
//    (lua/chaser-camera/arcade-mode/camera.lua:37, kirbycam:117).
//  - Also for it: ac.getCameraDirection() is documented as "pointing
//    backwards" (ac_apps/lib.lua), so AC's camera matrix looks along its
//    local -z. That is the right-handed (OpenGL-style) camera convention, in
//    which the local +x axis is the screen's right.
//  - Against it, weakly: ghost.lua:140-167 is about car matrices, not the
//    camera. The up it computes at :166 points up exactly when the front-left
//    wheel sits at local x > 0 in AC's car frame (car.side is the car's
//    left), whatever cross(look, up) is. It then places those local wheel
//    positions along cross(look, up), so its own matrix is unmirrored only
//    if cross(look, up) is the car's left; in a right-handed world that
//    ghost matrix is a reflection.
// Default: side = cross(fwd, up) is the screen's right, so AC's world is
// right-handed and the view basis (right, up, fwd) has determinant -1. The
// matrices only need view x to be the screen's right; if the in-game check
// shows a mirrored reprojection, FrameConstantsOptions::flipHandedness is the
// fix.
#include "frame_constants.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace acdb {
namespace {

constexpr double kPi = 3.14159265358979323846;
// A vector shorter than kMinLength counts as zero. After Gram-Schmidt removes
// its parts along the vectors before it, a vector must keep at least
// kMinResidual of its length, or it was (nearly) parallel to them.
constexpr double kMinLength = 1e-6;
constexpr double kMinResidual = 1e-3;

struct Vec {
    double x, y, z;
};
Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec operator*(Vec a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double Length(Vec a) { return std::sqrt(Dot(a, a)); }
Vec FromArray(const float (&v)[3]) { return {v[0], v[1], v[2]}; }

// One validated snapshot: position, the orthonormal view axes in world space
// (right = the screen's right), and the projection parameters.
struct Camera {
    Vec pos;
    Vec right, up, fwd;
    double fovY = 0, aspect = 0, n = 0, f = 0;
};

bool Fail(std::string* why, const std::string& text) {
    if (why) *why = text;
    return false;
}

std::string Num(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", v);
    return buf;
}

bool Finite(const float (&v)[3]) { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); }

// Checks one snapshot and builds its basis with Gram-Schmidt that keeps fwd:
// fwd normalized, up made orthogonal to fwd, side made orthogonal to both.
// Each keeps its sign. mirror uses -side as the screen's right.
bool MakeCamera(const CameraLayout& s, const char* who, bool mirror, Camera* out, std::string* why) {
    const std::string w = std::string(who) + ": ";
    struct Named {
        const char* name;
        const float (*v)[3];
    };
    for (const Named& n : {Named{"pos", &s.pos}, Named{"fwd", &s.fwd}, Named{"up", &s.up}, Named{"side", &s.side}})
        if (!Finite(*n.v)) return Fail(why, w + n.name + " is not finite");
    const std::pair<const char*, float> scalars[] = {{"fovVDeg", s.fovVDeg}, {"clipNear", s.clipNear},
                                                     {"clipFar", s.clipFar},  {"renderW", s.renderW},
                                                     {"renderH", s.renderH}};
    for (const auto& [name, v] : scalars)
        if (!std::isfinite(v)) return Fail(why, w + name + " is not finite");
    if (!(s.renderW > 0 && s.renderH > 0))
        return Fail(why, w + "render size " + Num(s.renderW) + "x" + Num(s.renderH) + " is not positive");
    if (!(s.fovVDeg > 0 && s.fovVDeg < 180)) return Fail(why, w + "fovVDeg " + Num(s.fovVDeg) + " is outside (0, 180)");
    if (!(s.clipNear > 0 && s.clipNear < s.clipFar))
        return Fail(why, w + "clipNear " + Num(s.clipNear) + " must be > 0 and below clipFar " + Num(s.clipFar));

    const Vec fwdIn = FromArray(s.fwd), upIn = FromArray(s.up), sideIn = FromArray(s.side) * (mirror ? -1.0 : 1.0);
    const double fwdLen = Length(fwdIn), upLen = Length(upIn), sideLen = Length(sideIn);
    if (fwdLen < kMinLength) return Fail(why, w + "degenerate basis: fwd is zero");
    if (upLen < kMinLength) return Fail(why, w + "degenerate basis: up is zero");
    if (sideLen < kMinLength) return Fail(why, w + "degenerate basis: side is zero");
    const Vec f = fwdIn * (1.0 / fwdLen);
    const Vec u0 = upIn - f * Dot(upIn, f);
    const double u0Len = Length(u0);
    if (u0Len < kMinResidual * upLen) return Fail(why, w + "degenerate basis: up is parallel to fwd");
    const Vec u = u0 * (1.0 / u0Len);
    const Vec r0 = sideIn - f * Dot(sideIn, f) - u * Dot(sideIn, u);
    const double r0Len = Length(r0);
    if (r0Len < kMinResidual * sideLen) return Fail(why, w + "degenerate basis: side lies in the fwd/up plane");

    out->pos = FromArray(s.pos);
    out->fwd = f;
    out->up = u;
    out->right = r0 * (1.0 / r0Len);
    out->fovY = s.fovVDeg * kPi / 180.0;
    out->aspect = static_cast<double>(s.renderW) / s.renderH;
    out->n = s.clipNear;
    out->f = s.clipFar;
    return true;
}


void CopyVec(const Vec& v, float (&out)[3]) {
    out[0] = static_cast<float>(v.x);
    out[1] = static_cast<float>(v.y);
    out[2] = static_cast<float>(v.z);
}

bool Usable(float v) { return std::isfinite(v); }

// Finite but extreme input (a subnormal near plane or FOV, an extreme aspect)
// passes the input checks and still overflows a float in the result. Names the
// first field that is not usable.
const char* FirstUnusableField(const FfxFrameParams& p) {
    const struct {
        const char* name;
        const float* v;
        int n;
    } vectors[] = {{"cameraPos", p.cameraPos, 3}, {"cameraUp", p.cameraUp, 3}, {"cameraRight", p.cameraRight, 3},
                   {"cameraFwd", p.cameraFwd, 3}};
    for (const auto& vec : vectors)
        for (int i = 0; i < vec.n; ++i)
            if (!Usable(vec.v[i])) return vec.name;
    const std::pair<const char*, float> scalars[] = {{"cameraNear", p.cameraNear}, {"cameraFar", p.cameraFar},
                                                     {"cameraFovY", p.cameraFovY}, {"jitterX", p.jitterX},
                                                     {"jitterY", p.jitterY},       {"mvScaleX", p.mvScaleX},
                                                     {"mvScaleY", p.mvScaleY}};
    for (const auto& [name, v] : scalars)
        if (!Usable(v)) return name;
    return nullptr;
}

}  // namespace

bool BuildFrameParams(const ConstantsInput& in, FfxFrameParams* out, std::string* why) {
    if (!out) return Fail(why, "no output parameters");
    if (!in.cur) return Fail(why, "cur: no camera snapshot");

    const bool mirror = in.options.flipHandedness;
    Camera cur;
    if (!MakeCamera(*in.cur, "cur", mirror, &cur, why)) return false;
    if (in.prev) {
        Camera prev;  // validated like the current one; only its presence and validity matter to AMD's API
        if (!MakeCamera(*in.prev, "prev", mirror, &prev, why)) return false;
    }

    const CaptureParams& cap = in.capture;
    if (!std::isfinite(cap.jitterX) || !std::isfinite(cap.jitterY))
        return Fail(why, "capture: jitter (" + Num(cap.jitterX) + ", " + Num(cap.jitterY) + ") is not finite");
    if (!std::isfinite(cap.mvScaleX) || !std::isfinite(cap.mvScaleY) || cap.mvScaleX == 0 || cap.mvScaleY == 0)
        return Fail(why, "capture: MV scale (" + Num(cap.mvScaleX) + ", " + Num(cap.mvScaleY) +
                             ") is zero or not finite");
    if (cap.renderW == 0 || cap.renderH == 0)
        return Fail(why, "capture: render size " + Num(cap.renderW) + "x" + Num(cap.renderH) + " is zero");

    FfxFrameParams p;
    CopyVec(cur.pos, p.cameraPos);
    CopyVec(cur.up, p.cameraUp);
    CopyVec(in.options.negateSide ? cur.right * -1.0 : cur.right, p.cameraRight);
    CopyVec(cur.fwd, p.cameraFwd);
    p.cameraNear = in.cur->clipNear;
    p.cameraFar = in.cur->clipFar;
    p.cameraFovY = static_cast<float>(cur.fovY);
    // NGX's jitter and MV scale follow DLSS. AMD's reference sample hands the
    // jitter to frame generation negated; jitterSign is that choice (-1), and
    // the motion vectors keep NGX's scale (pixelMV = mv * scale, as in DLSS).
    p.jitterX = cap.jitterX * in.options.jitterSign;
    p.jitterY = cap.jitterY * in.options.jitterSign;
    const float mvSign = in.options.flipMotionVectors ? -1.0f : 1.0f;
    p.mvScaleX = cap.mvScaleX * mvSign;
    p.mvScaleY = cap.mvScaleY * mvSign;
    p.renderW = cap.renderW;
    p.renderH = cap.renderH;
    p.reset = cap.ngxReset || (in.cur->flags & kCamJumped) != 0 || !in.prevFrameHadInputs || !in.prev;
    p.depthInverted = (cap.createFlags & dlss_create_flags::kDepthInverted) != 0;
    p.mvJittered = (cap.createFlags & dlss_create_flags::kMVJittered) != 0;
    p.mvDisplayRes = (cap.createFlags & dlss_create_flags::kMVLowRes) == 0;

    if (const char* field = FirstUnusableField(p))
        return Fail(why, std::string("result: ") + field + " overflows a float");
    *out = p;
    return true;
}

std::string FormatParamsForLog(const FfxFrameParams& p) {
    std::string s;
    char buf[192];
    // + 0.0 prints -0 as 0.
    const auto vec3 = [&](const char* name, const float (&v)[3]) {
        std::snprintf(buf, sizeof(buf), "%s=(%g, %g, %g) ", name, v[0] + 0.0, v[1] + 0.0, v[2] + 0.0);
        s += buf;
    };
    vec3("pos", p.cameraPos);
    vec3("right", p.cameraRight);
    vec3("up", p.cameraUp);
    vec3("fwd", p.cameraFwd);
    const Vec r = FromArray(p.cameraRight), u = FromArray(p.cameraUp), f = FromArray(p.cameraFwd);
    const Vec uxf = {u.y * f.z - u.z * f.y, u.z * f.x - u.x * f.z, u.x * f.y - u.y * f.x};
    std::snprintf(buf, sizeof(buf), "det=%.3f near=%g far=%g fovY=%.3fdeg ", Dot(r, uxf) + 0.0, p.cameraNear,
                  p.cameraFar, p.cameraFovY * 180.0 / kPi);
    s += buf;
    std::snprintf(buf, sizeof(buf),
                  "render=%ux%u jitter=(%g, %g) mvScale=(%g, %g) depthInverted=%d mvJittered=%d mvDisplayRes=%d reset=%d",
                  p.renderW, p.renderH, p.jitterX + 0.0, p.jitterY + 0.0, p.mvScaleX + 0.0, p.mvScaleY + 0.0,
                  static_cast<int>(p.depthInverted), static_cast<int>(p.mvJittered), static_cast<int>(p.mvDisplayRes),
                  static_cast<int>(p.reset));
    s += buf;
    return s;
}

}  // namespace acdb
