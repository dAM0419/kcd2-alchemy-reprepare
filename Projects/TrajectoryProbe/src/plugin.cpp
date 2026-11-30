// TrajectoryProbe v4.8 -- real-time ranged trajectory preview for KCD2 1.5.6 (Steam, WHGame TimeDateStamp 0x6A350E20).
//
// How it works (all addresses reverse-engineered from WHGame 1.5.6, see FINDINGS):
//   * Runs ONLY inside the game's own shooting-action updates (C_ActorActionShootingCharging / Aiming /
//     InstantCharging ::Update, vtable slot 41).  Those exist only while a ranged weapon is being drawn or
//     held, so nothing ever runs in menus, loading screens, melee, dialogue...
//   * Draw progress = Charging+0xA8 (0..1, exactly what the game passes to the shot on release); Aiming = 1.
//   * Launch point + direction = the game's GetFireFrame (0x289B28C) -> the arrow tip, no guessing.
//   * Launch speed = the game's own speed function (0x289B594): Power, limb, arrow weight, draw, perks.
//   * Path = analytic parabola (arrow.xml: gravity 9.0, no drag); collision = the same RayWorldIntersection
//     helper and flags (objtypes 0x11F, flags 0x40F) the game's fire routine uses.
//   * Drawing = engine aux geometry, built on the renderer main thread every frame from the last prediction:
//     a camera-facing ribbon of fixed metric width (thins with distance, hidden behind geometry, never seen
//     edge-on), and an impact marker that always faces the camera, is pulled toward the camera so grass,
//     terrain and character meshes cannot swallow it, and never shrinks below tp_ring_minpx pixels.
// The build refuses to run on any other WHGame build (TimeDateStamp check).
#include <MinHook.h>
#include <windows.h>
#include <cmath>
#include <cstring>
#include <cstdint>

#include "KCSE/KCSEAPI.h"
#include "crysystem/CCryAction.h"
#include "crysystem/CCamera.h"
#include "crysystem/SSystemGlobalEnvironment.h"
#include "REL.h"
#include "Offsets/vtables/ITimer.h"

namespace {

#define TP_LOG(fmt, ...) do { \
    if (auto* _env = SSystemGlobalEnvironment::GetInstance(); _env && _env->pLog) \
        _env->pLog->LogAlways("[TP] " fmt, ##__VA_ARGS__); \
} while (0)

constexpr std::uint32_t kGameStamp = 0x6A350E20;

// ---- game RVAs (WHGame 1.5.6) ----------------------------------------------------------------
constexpr std::size_t kChargingUpdate = 0x28A1044;   // C_ActorActionShootingCharging vt[41]
constexpr std::size_t kAimingUpdate   = 0x28A0E70;   // C_ActorActionShootingAiming vt[41]
constexpr std::size_t kInstantUpdate  = 0x28A126C;   // C_ActorActionShootingInstantCharging vt[41]
constexpr std::size_t kShootCtx       = 0x7F3310;    // (actor+0x280 obj) -> ctx {+0x40 weapon, +0x48 ammo}
constexpr std::size_t kGetFireFrame   = 0x289B28C;   // (_, out{pos,axA,dir}, actor, weapon)
constexpr std::size_t kLaunchSpeed    = 0x289B594;   // (_, float draw, weapon, ammo, stats) -> m/s
constexpr std::size_t kRwiHelper      = 0x4846E4;    // RayWorldIntersection inline helper

// ---- settings (console cvars) -----------------------------------------------------------------
int   g_on     = 1;        // tp_on
int   g_log    = 1;        // tp_log
float g_width  = 0.035f;   // tp_width : ribbon width (m)
float g_grav   = 9.0f;     // tp_g     : gravity (arrow.xml)
float g_ring   = 0.075f;   // tp_ring  : impact disc radius (m) -- about a palm
float g_ringMinPx = 7.0f;  // tp_ring_minpx : impact disc never smaller than this on screen (px radius)
int   g_ringAlpha = 215;   // tp_ring_alpha : disc fill opacity 0..255
int   g_ringRgb   = 0xF2DDB0; // tp_ring_rgb : disc fill colour 0xRRGGBB (light beige)
int   g_ghostMode  = 1;     // tp_ghost : faint copy of the ribbon drawn without depth test, so grass / bumps /
                            //   the target never cut the arc; the normal depth-tested ribbon lies on top where
                            //   the arc is unobstructed.  0 off, 1 screen-space thick lines, 2 triangles + tp_ghost_flag
int   g_ghostAlpha = 80;    // tp_ghost_alpha : opacity of that faint copy 0..255
int   g_ghostFlag  = 0x00400000; // tp_ghost_flag : extra aux render flag(s) meant as "depth test off" for mode 2

bool g_ready = false;      // all checks passed

// ---- game function types -----------------------------------------------------------------------
using UpdateFn     = std::int64_t(__fastcall*)(void* self, float dt);
using ShootCtxFn   = void*(__fastcall*)(void* holder);
using FireFrameFn  = void*(__fastcall*)(void* unused, float* out, void* actor, void* weapon);
using LaunchSpdFn  = float(__fastcall*)(void* unused, float draw, void* weapon, void* ammo, void* stats);
struct RayHit { float dist; void* pCollider; int ipart, partid; short surface_idx, idmatOrg;
                int foreignIdx, iNode; float pt[3]; float n[3]; int bTerrain, iPrim; void* next; char pad[32]; };
using RwiFn = int(__fastcall*)(void* world, const float* org, const float* dir, int objtypes, unsigned flags,
                               RayHit* hits, int nMax, void* skip, int nSkip, void* fd, int ifd, const char* tag);

UpdateFn    o_charging = nullptr, o_aiming = nullptr, o_instant = nullptr;
ShootCtxFn  f_shootCtx = nullptr;
FireFrameFn f_fireFrame = nullptr;
LaunchSpdFn f_speed = nullptr;
RwiFn       f_rwi = nullptr;

template <class T> T At(const void* p, std::size_t off) { return *reinterpret_cast<const T*>(static_cast<const char*>(p) + off); }
template <class R, class... A> R VCall(void* obj, std::size_t slot, A... a)
{
    auto vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<R(__fastcall*)(void*, A...)>(vt[slot])(obj, a...);
}

// ---- small vector helpers ------------------------------------------------------------------------
struct V3 { float x, y, z; };
inline V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
inline V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
inline float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
inline float Len(V3 a) { return std::sqrt(Dot(a, a)); }
inline V3 Norm(V3 a, V3 fb = { 1, 0, 0 }) { const float l = Len(a); return l > 1e-6f ? a * (1.0f / l) : fb; }
struct ColorB { std::uint8_t r, g, b, a; };

// ---- aux geometry (renderer vt+0x638 -> CAuxGeomCB) ----------------------------------------------
// KCD2's aux DrawLines sets 0x20000000 itself for translucent colours (alpha 1..254) -> that bit is "alpha
// blended" in this build (the stock CE3 header's 2<<29 = 0x40000000 is NOT; v4.0-4.2 used it and drew nothing).
constexpr std::uint32_t kFlags = 0x20000000u /*AlphaBlended*/ | 0x00800000u /*DepthWriteOff*/;  // 3D, cull none, depth test on
void* Aux()
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    if (!env || !env->pRenderer) return nullptr;
    return VCall<void*>(env->pRenderer, 0x638 / 8);
}

constexpr int kMaxTri = 5200;          // vertices: 2 ribbons x 419 quads + disc
V3     g_vtx[kMaxTri];
ColorB g_col[kMaxTri];
int    g_nv = 0;
int    g_nRibbon = 0;
inline void Tri(V3 a, ColorB ca, V3 b, ColorB cb, V3 c, ColorB cc)
{
    if (g_nv + 3 > kMaxTri) return;
    g_vtx[g_nv] = a; g_col[g_nv++] = ca;
    g_vtx[g_nv] = b; g_col[g_nv++] = cb;
    g_vtx[g_nv] = c; g_col[g_nv++] = cc;
}

// ---- prediction ----------------------------------------------------------------------------------
constexpr int kMaxPts = 420;            // v4.8 log: 320 ran out at ~957 m on a 45 deg shot
V3    g_pts[kMaxPts];
V3    g_vel[kMaxPts];
float g_s[kMaxPts];        // path length
int   g_np = 0;
bool  g_hit = false, g_hitTerrain = false;
V3    g_hp{}, g_hn{ 0, 0, 1 };

// last prediction, for the calibration log on release / hit
float g_lastSpeed = 0, g_lastDraw = 0;
V3    g_lastPos{}, g_lastDir{}, g_lastImpact{};
bool  g_lastHitOk = false;
double g_lastLog = 0;

// Ray query.  The game's own launch wall-check uses flags 0x40F with no collision-type mask, which in
// CryPhysics means "geometry flagged geom_colltype_ray only" -- terrain and most statics, but NOT the
// character / animal hit geometry (that is why v4.5 drew no disc on people and animals).  Here the mask is
// explicit: every collision type except explosion-only (bit 2), foliage (4), foliage proxy (13) and AI
// obstruct volumes (14), with rwi_colltype_any so geometry matching any one of them counts.  The player's own
// physics (entity + held weapon, the same pair the fire routine skips) is excluded.
constexpr unsigned kRayColl = 0xFFFFu & ~((1u << 2) | (1u << 4) | (1u << 13) | (1u << 14));
constexpr unsigned kRayFlags = 0x40Fu | (kRayColl << 16);
void* g_skip[2] = {};
int   g_nSkip = 0;
bool g_rayTerrain = false;
bool Ray(V3 a, V3 b, V3& hp, V3& hn)
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    if (!f_rwi || !env || !env->pPhysicalWorld) return false;
    const V3 d = b - a;
    RayHit h{};
    const int n = f_rwi(env->pPhysicalWorld, &a.x, &d.x, 0x11F, kRayFlags, &h, 1, g_nSkip ? g_skip : nullptr, g_nSkip,
                        nullptr, 0, "TrajectoryPreview");
    if (n <= 0 || h.dist <= 0.0f) return false;
    hp = { h.pt[0], h.pt[1], h.pt[2] }; hn = { h.n[0], h.n[1], h.n[2] };
    g_rayTerrain = h.bTerrain != 0;
    return true;
}

void Simulate(V3 p0, V3 v0)
{
    g_np = 0; g_hit = false; g_hitTerrain = false; g_hp = V3{}; g_hn = V3{ 0, 0, 1 };   // no stale impact in hit=0 logs
    g_pts[0] = p0; g_vel[0] = v0; g_s[0] = 0; g_np = 1;
    float t = 0, s = 0;
    const float sp = Len(v0) > 1.0f ? Len(v0) : 1.0f;
    while (g_np < kMaxPts) {
        const float ds = (0.12f + 0.025f * s) > 6.0f ? 6.0f : (0.12f + 0.025f * s);   // dense near, sparse far
        t += ds / sp;
        const V3 p = { p0.x + v0.x * t, p0.y + v0.y * t, p0.z + v0.z * t - 0.5f * g_grav * t * t };
        const V3 v = { v0.x, v0.y, v0.z - g_grav * t };
        const V3 prev = g_pts[g_np - 1];
        const float seg = Len(p - prev);
        if (s > 0.5f) {                                     // skip own bow / hands
            V3 hp{}, hn{};
            if (Ray(prev, p, hp, hn)) {
                s += Len(hp - prev);
                g_pts[g_np] = hp; g_vel[g_np] = v; g_s[g_np] = s; ++g_np;
                g_hit = true; g_hp = hp; g_hn = hn; g_hitTerrain = g_rayTerrain;
                return;
            }
        }
        s += seg;
        g_pts[g_np] = p; g_vel[g_np] = v; g_s[g_np] = s; ++g_np;
        if (s > 1000.0f || t > 20.0f) return;            // v4.6 stopped at 320 m: high shots ended mid-air
    }
}

// The shooting actions update on a worker thread; aux geometry submitted there is dropped by the retail
// renderer (that is also why the game's own wh_w_DebugTrajectory shows nothing).  The preview is therefore
// computed in the action update and handed to the main thread, which submits it once per frame.
SRWLOCK g_lock = SRWLOCK_INIT;
double g_shStamp = -1.0;
int    g_dbgLine = 0;                    // tp_debugline
float  g_near = 1.5f;                    // tp_near : first metres drawn as an overlay (the bow hand hides them)
V3     g_shP[kMaxPts];
float  g_shS[kMaxPts];
int    g_shNp = 0;
bool   g_shHit = false;
V3     g_shHp{}, g_shHn{ 0, 0, 1 };
V3     g_lnV[kMaxPts * 2];
int    g_lnN = 0;
double Now();
void Publish()
{
    AcquireSRWLockExclusive(&g_lock);
    g_shStamp = Now();
    g_shNp = g_np; std::memcpy(g_shP, g_pts, sizeof(V3) * g_np); std::memcpy(g_shS, g_s, sizeof(float) * g_np);
    g_shHit = g_hit; g_shHp = g_hp; g_shHn = g_hn;
    g_lnN = 0;                                              // line list: segment pairs along the path
    for (int i = 0; i + 1 < g_np && g_lnN + 2 <= kMaxPts * 2; ++i) { g_lnV[g_lnN++] = g_pts[i]; g_lnV[g_lnN++] = g_pts[i + 1]; }
    ReleaseSRWLockExclusive(&g_lock);
}
DWORD g_hookTid = 0;

// ---- drawing (renderer main thread) -------------------------------------------------------------------
struct CamInfo { V3 p, fwd, right, up; float focal; };
bool GetCam(CamInfo& ci)
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    if (!env || !env->pSystem) return false;
    const CCamera& cam = env->pSystem->GetViewCamera();
    const Vec3 cp = cam.m_Matrix.GetTranslation();
    const Vec3 c0 = cam.m_Matrix.GetColumn0(), c1 = cam.m_Matrix.GetColumn1(), c2 = cam.m_Matrix.GetColumn2();
    ci.p = { cp.x, cp.y, cp.z };
    ci.right = Norm(V3{ c0.x, c0.y, c0.z }, V3{ 1, 0, 0 });
    ci.fwd   = Norm(V3{ c1.x, c1.y, c1.z }, V3{ 0, 1, 0 });
    ci.up    = Norm(V3{ c2.x, c2.y, c2.z }, V3{ 0, 0, 1 });
    const float fov = cam.m_fov > 0.1f && cam.m_fov < 3.0f ? cam.m_fov : 1.0f;
    const float hpx = cam.m_Height > 100 ? static_cast<float>(cam.m_Height) : 1080.0f;
    ci.focal = (hpx * 0.5f) / std::tan(fov * 0.5f);
    return true;
}

// Ribbon facing the camera.  Until v4.6 the ribbon lay flat (sides = vel x up): wherever the arc crossed the
// camera's eye height it was seen edge-on and shrank to nothing -- the "gap in the middle" of the arc.  The
// side vector is now perpendicular to both the path tangent and the line to the camera, one per point so
// neighbouring quads share their edge exactly.
V3 g_side[kMaxPts];
void BuildRibbon(const CamInfo& ci)
{
    g_nv = 0;
    const int n = g_shNp;
    for (int i = 0; i < n; ++i) {
        const V3 t = Norm(g_shP[i + 1 < n ? i + 1 : i] - g_shP[i > 0 ? i - 1 : i], ci.fwd);
        const V3 toCam = ci.p - g_shP[i];
        V3 sd = Cross(t, toCam);
        if (Len(sd) < 1e-5f) sd = Cross(t, ci.up);
        g_side[i] = Norm(sd, ci.right);
    }
    const float sEnd = g_shS[n - 1];
    auto alphaAt = [&](float s, float base) -> std::uint8_t {
        float a = base;
        if (!g_shHit && s > sEnd - 20.0f) a *= (sEnd - s) / 20.0f;   // fade out where nothing is hit
        return static_cast<std::uint8_t>(a < 0 ? 0 : a);
    };
    auto ribbon = [&](float width, std::uint8_t r, std::uint8_t g, std::uint8_t b, float baseA) {
        const float hw = width * 0.5f;
        for (int i = 0; i + 1 < n; ++i) {
            if (g_shS[i + 1] <= g_near) continue;              // near part: screen overlay
            const V3 a = g_shP[i] - g_side[i] * hw, b2 = g_shP[i] + g_side[i] * hw;
            const V3 c = g_shP[i + 1] - g_side[i + 1] * hw, d = g_shP[i + 1] + g_side[i + 1] * hw;
            const ColorB k0{ r, g, b, alphaAt(g_shS[i], baseA) }, k1{ r, g, b, alphaAt(g_shS[i + 1], baseA) };
            Tri(a, k0, b2, k0, c, k1);
            Tri(b2, k0, d, k1, c, k1);
        }
    };
    ribbon(g_width * 1.9f, 0, 0, 0, 70.0f);                    // soft dark edge for contrast
    ribbon(g_width, 205, 205, 205, 175.0f);
    g_nRibbon = g_nv;
}

// Impact marker.  Until v4.6 the disc lay on the hit surface 3 cm out, depth-tested: in grass, on displaced
// terrain and on people/animals (the ray hits the physics proxy, which sits INSIDE the visible body mesh) the
// fill was buried and only the thin dark rim line showed; at range a palm-sized disc was also 1-2 px.
// Now: the disc faces the camera, sits on the line hit point -> camera, pulled up to 0.8 m toward the camera
// (same spot on screen, out of grass and bodies), and keeps at least tp_ring_minpx pixels of radius.
// Fill = light beige (tp_ring_rgb / tp_ring_alpha), then a dark brown rim for bright ground and a pale outer
// halo so it still reads at night.
constexpr int kDiscSeg = 40;
void DrawImpact(void* aux, const CamInfo& ci)
{
    if (!g_shHit) return;
    const V3 toCam = ci.p - g_shHp;
    const float dist = Len(toCam);
    if (dist < 0.2f) return;
    const float pull = (0.8f < dist * 0.4f) ? 0.8f : dist * 0.4f;
    const V3 c = g_shHp + toCam * (pull / dist);
    const float depth = Dot(c - ci.p, ci.fwd);
    if (depth < 0.05f) return;
    float rpx = g_ring * ci.focal / Len(g_shHp - ci.p);     // true size at the hit point
    if (rpx < g_ringMinPx) rpx = g_ringMinPx;
    if (rpx > 120.0f) rpx = 120.0f;
    const float px2w = depth / ci.focal;                     // world metres per pixel at the marker
    const float r = rpx * px2w;
    const V3 u = ci.right, w = ci.up;
    constexpr int seg = kDiscSeg;

    // fill: triangle fan (one translucent layer, no overlap)
    int a = g_ringAlpha < 0 ? 0 : (g_ringAlpha > 255 ? 255 : g_ringAlpha);
    const ColorB fill{ static_cast<std::uint8_t>((g_ringRgb >> 16) & 0xFF), static_cast<std::uint8_t>((g_ringRgb >> 8) & 0xFF),
                       static_cast<std::uint8_t>(g_ringRgb & 0xFF), static_cast<std::uint8_t>(a) };
    const int base = g_nv;
    for (int i = 0; i < seg; ++i) {
        const float a0 = 6.2831853f * i / seg, a1 = 6.2831853f * (i + 1) / seg;
        Tri(c, fill, c + u * (std::cos(a0) * r) + w * (std::sin(a0) * r), fill,
            c + u * (std::cos(a1) * r) + w * (std::sin(a1) * r), fill);
    }
    if (g_nv > base)
        VCall<void>(aux, 0xA0 / 8, static_cast<const V3*>(g_vtx + base), static_cast<std::uint32_t>(g_nv - base),
                    static_cast<const ColorB*>(g_col + base));

    // rims: screen-space thick lines
    auto ring = [&](float radius, ColorB col, float thick) {
        V3 v[kDiscSeg * 2];
        for (int i = 0; i < seg; ++i) {
            const float a0 = 6.2831853f * i / seg, a1 = 6.2831853f * (i + 1) / seg;
            v[i * 2]     = c + u * (std::cos(a0) * radius) + w * (std::sin(a0) * radius);
            v[i * 2 + 1] = c + u * (std::cos(a1) * radius) + w * (std::sin(a1) * radius);
        }
        VCall<void>(aux, 0x68 / 8, static_cast<const V3*>(v), static_cast<std::uint32_t>(seg * 2), &col, thick);
    };
    ring(r + 1.2f * px2w, ColorB{ 70, 50, 25, 235 }, 2.5f);     // dark brown rim
    ring(r + 3.4f * px2w, ColorB{ 255, 246, 220, 190 }, 1.6f);  // pale halo for dark scenes
}

// Thick aux lines are expanded to screen-space quads and are not hidden by the first-person hands (the red
// test line proved it).  Used for the first tp_near metres, which sit right behind the bow hand, with a pixel
// width matched to the ribbon's perspective width.
void DrawNear(void* aux, const CamInfo& ci)
{
    const ColorB grey{ 205, 205, 205, 175 };
    for (int i = 0; i + 1 < g_shNp && g_shS[i] < g_near; ++i) {
        V3 seg[2] = { g_shP[i], g_shP[i + 1] };
        const float depth = Dot(((seg[0] + seg[1]) * 0.5f) - ci.p, ci.fwd);
        if (depth < 0.05f) continue;
        float px = g_width * ci.focal / depth;
        px = px < 1.5f ? 1.5f : (px > 60.0f ? 60.0f : px);
        VCall<void>(aux, 0x68 / 8, static_cast<const V3*>(seg), 2u, &grey, px);   // DrawLines(v, n, col&, thickness)
    }
}

// Faint no-depth copy of the arc (two-pass look used by game UIs): occluded stretches stay visible, dimmer.
// Mode 1 uses screen-space thick lines (the path that is not swallowed by grass/hands); the polyline is
// thinned to >= 10 px steps on screen so the translucent joints, where neighbouring line quads overlap, are few.
// Mode 2 re-submits the ribbon triangles with tp_ghost_flag added (for finding the build's depth-test-off bit).
ColorB g_col2[kMaxTri];
void DrawGhost(void* aux, const CamInfo& ci, std::uint32_t baseFlags)
{
    if (g_ghostMode <= 0 || g_ghostAlpha <= 0 || g_shNp < 2) return;
    const int ga = g_ghostAlpha > 255 ? 255 : g_ghostAlpha;
    const float sEnd = g_shS[g_shNp - 1];
    auto fade = [&](float s) { float a = static_cast<float>(ga);
        if (!g_shHit && s > sEnd - 20.0f) a *= (sEnd - s) / 20.0f; return a < 0 ? 0.0f : a; };
    if (g_ghostMode == 2) {
        if (g_nRibbon <= 0) return;
        for (int i = 0; i < g_nRibbon; ++i) {
            g_col2[i] = g_col[i];
            g_col2[i].a = static_cast<std::uint8_t>(g_col[i].a * ga / 175);
        }
        std::uint32_t tmp = 0, f = baseFlags | static_cast<std::uint32_t>(g_ghostFlag);
        VCall<void*>(aux, 0x08 / 8, &tmp, &f);
        VCall<void>(aux, 0xA0 / 8, static_cast<const V3*>(g_vtx), static_cast<std::uint32_t>(g_nRibbon),
                    static_cast<const ColorB*>(g_col2));
        f = baseFlags;
        VCall<void*>(aux, 0x08 / 8, &tmp, &f);
        return;
    }
    // mode 1
    auto proj = [&](V3 p, float& x, float& y, float& d) {
        const V3 r = p - ci.p; d = Dot(r, ci.fwd);
        if (d < 0.05f) return false;
        x = Dot(r, ci.right) * ci.focal / d; y = Dot(r, ci.up) * ci.focal / d; return true;
    };
    int last = -1; float lx = 0, ly = 0, ld = 0;
    for (int i = 0; i < g_shNp; ++i) {
        if (g_shS[i] < g_near && i + 1 < g_shNp && g_shS[i + 1] <= g_near) continue;   // near part has its own overlay
        float x, y, d;
        if (!proj(g_shP[i], x, y, d)) { last = -1; continue; }
        if (last < 0) { last = i; lx = x; ly = y; ld = d; continue; }
        const bool end = (i == g_shNp - 1);
        if (!end && (x - lx) * (x - lx) + (y - ly) * (y - ly) < 100.0f) continue;   // < 10 px: extend segment
        V3 seg[2] = { g_shP[last], g_shP[i] };
        const float dm = (ld + d) * 0.5f;
        float px = g_width * ci.focal / dm;
        px = px < 1.5f ? 1.5f : (px > 40.0f ? 40.0f : px);
        const float a = fade(g_shS[i]);
        if (a >= 1.0f) {
            const ColorB c{ 205, 205, 205, static_cast<std::uint8_t>(a) };
            VCall<void>(aux, 0x68 / 8, static_cast<const V3*>(seg), 2u, &c, px);
        }
        last = i; lx = x; ly = y; ld = d;
    }
}

void DrawShared()                       // main thread, every frame
{
    if (!g_on || !g_ready) return;
    AcquireSRWLockShared(&g_lock);      // Publish only copies a few KB; never skip a frame (v4.6 used Try* -> flicker)
    const bool fresh = g_shNp > 1 && (Now() - g_shStamp) < 0.12;   // stale -> preview ended
    CamInfo ci{};
    if (fresh && GetCam(ci)) {
        void* aux = Aux();
        if (aux) {
            BuildRibbon(ci);
            std::uint32_t oldF = 0, tmp = 0, newF = kFlags;
            VCall<void*>(aux, 0x10 / 8, &oldF);                    // GetRenderFlags(&out)
            VCall<void*>(aux, 0x08 / 8, &tmp, &newF);              // SetRenderFlags(&old, &new)
            DrawGhost(aux, ci, newF);                              // faint, no depth: under everything else
            if (g_nRibbon > 0)
                VCall<void>(aux, 0xA0 / 8, static_cast<const V3*>(g_vtx), static_cast<std::uint32_t>(g_nRibbon),
                            static_cast<const ColorB*>(g_col));    // ribbon: DrawTriangles(v, n, colours*)
            DrawNear(aux, ci);
            DrawImpact(aux, ci);
            if (g_dbgLine && g_lnN > 1) {                          // diagnostic centre line, opaque, pixel width
                const ColorB c{ 255, 60, 60, 255 };
                VCall<void>(aux, 0x68 / 8, static_cast<const V3*>(g_lnV), static_cast<std::uint32_t>(g_lnN),
                            &c, 2.0f);                           // DrawLines(v, n, col&, thickness)
            }
            VCall<void*>(aux, 0x08 / 8, &tmp, &oldF);              // restore
        }
        static bool once = false;
        if (!once && g_log) {
            once = true;
            auto* env = SSystemGlobalEnvironment::GetInstance();
            void* rnd = env ? static_cast<void*>(env->pRenderer) : nullptr;
            void* th  = rnd ? At<void*>(rnd, 0xF8) : nullptr;
            TP_LOG("draw thread=%lu hook thread=%lu renderer main/render=%u/%u aux=%p verts=%d", GetCurrentThreadId(),
                   g_hookTid, th ? At<std::uint32_t>(th, 0xF0) : 0, th ? At<std::uint32_t>(th, 0xF4) : 0, aux, g_nv);
        }
    }
    ReleaseSRWLockShared(&g_lock);
}

void Render(float /*draw*/)
{
    if (g_np < 2) return;
    Publish();                          // geometry is built on the main thread from these points (camera-facing)
}

double Now()
{
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

void Preview(void* action, float draw)
{
    if (!g_on || !g_ready) return;
    g_hookTid = GetCurrentThreadId();
    auto* fw = CCryAction::GetInstance();
    if (!fw) return;
    void* player = fw->GetClientActor();
    if (!player) return;
    void* owner = At<void*>(action, 0x60);
    if (!owner) return;
    void* actor = VCall<void*>(owner, 2);                      // [action+0x60]->vt[2]()
    if (actor != player) return;                               // only the player's own shot
    void* holder = At<void*>(actor, 0x280);
    if (!holder) return;
    void* ctx = f_shootCtx(holder);
    if (!ctx) return;
    void* weapon = At<void*>(ctx, 0x40);
    void* ammo   = At<void*>(ctx, 0x48);
    void* stats  = At<void*>(actor, 0x668);
    if (!weapon || !ammo || !stats) return;

    draw = draw < 0 ? 0 : (draw > 1 ? 1 : draw);
    float frame[9] = {};
    f_fireFrame(nullptr, frame, actor, weapon);
    const V3 pos{ frame[0], frame[1], frame[2] };
    const V3 dir = Norm(V3{ frame[6], frame[7], frame[8] }, V3{ 0, 1, 0 });
    const float speed = f_speed(nullptr, draw, weapon, ammo, stats);
    if (!(speed > 0.5f && speed < 2000.0f)) return;

    g_nSkip = 0;                                               // own body + weapon, as the fire routine does
    if (void* ent = At<void*>(actor, 0x38)) { if (void* ph = VCall<void*>(ent, 0x278 / 8)) g_skip[g_nSkip++] = ph; }
    if (void* wph = VCall<void*>(actor, 0x480 / 8)) g_skip[g_nSkip++] = wph;
    Simulate(pos, dir * speed);
    Render(draw);

    g_lastSpeed = speed; g_lastDraw = draw; g_lastPos = pos; g_lastDir = dir;
    g_lastHitOk = g_hit; g_lastImpact = g_hp;
    if (g_log && Now() - g_lastLog > 1.0) {
        g_lastLog = Now();
        TP_LOG("draw=%.3f v=%.2f pos=(%.2f,%.2f,%.2f) dir=(%.3f,%.3f,%.3f) pts=%d hit=%d terr=%d (%.2f,%.2f,%.2f) n=(%.2f,%.2f,%.2f) path=%.1f",
               draw, speed, pos.x, pos.y, pos.z, dir.x, dir.y, dir.z, g_np, g_hit ? 1 : 0, g_hitTerrain ? 1 : 0, g_hp.x, g_hp.y, g_hp.z,
               g_hn.x, g_hn.y, g_hn.z, g_s[g_np - 1]);
    }
}

bool g_faulted = false;
void SafePreview(void* action, float draw)
{
    if (g_faulted) return;
    __try { Preview(action, draw); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_faulted = true; TP_LOG("preview faulted -- disabled for this session"); }
}

std::int64_t __fastcall hkCharging(void* self, float dt)
{
    const std::int64_t r = o_charging(self, dt);
    if (r != 0) return r;                                      // action finishing / switching: do not touch it
    float p = 0.0f;
    __try { p = At<float>(self, 0xA8); } __except (EXCEPTION_EXECUTE_HANDLER) { return r; }
    SafePreview(self, p);
    return r;
}
std::int64_t __fastcall hkAiming(void* self, float dt)
{
    const std::int64_t r = o_aiming(self, dt);
    if (r != 0) return r;
    SafePreview(self, 1.0f);
    return r;
}
std::int64_t __fastcall hkInstant(void* self, float dt)
{
    const std::int64_t r = o_instant(self, dt);
    if (r != 0) return r;
    SafePreview(self, 1.0f);
    return r;
}

// ---- calibration: actual impacts vs. last prediction ----------------------------------------------
class {
public:
    static bool Install()
    {
        void* target = reinterpret_cast<void*>(REL::ID(20).address());
        return MH_CreateHook(target, reinterpret_cast<void*>(&thunk), reinterpret_cast<void**>(&orig)) == MH_OK &&
               MH_EnableHook(target) == MH_OK;
    }
protected:
    static int64_t thunk(wh::rpgmodule::S_DamageEventData* ctx)
    {
        const int64_t ret = orig(ctx);
        __try {
            if (g_log && ctx->m_type == wh::rpgmodule::E_DamageEventType::MissileHit) {
                const Vec3& h = ctx->m_hitPosition;
                const V3 hv{ h.x, h.y, h.z };
                TP_LOG("hit (%.2f,%.2f,%.2f) lastPred draw=%.3f v=%.2f predImpact=%d (%.2f,%.2f,%.2f) err=%.2f",
                       h.x, h.y, h.z, g_lastDraw, g_lastSpeed, g_lastHitOk ? 1 : 0,
                       g_lastImpact.x, g_lastImpact.y, g_lastImpact.z, g_lastHitOk ? Len(hv - g_lastImpact) : -1.0f);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return ret;
    }
    static inline REL::Relocation<decltype(&thunk)> orig;
} hkDamage;

bool HookAt(std::size_t rva, void* detour, void** orig)
{
    void* t = reinterpret_cast<void*>(REL::Offset(rva).address());
    return MH_CreateHook(t, detour, orig) == MH_OK && MH_EnableHook(t) == MH_OK;
}

bool g_started = false;
bool g_tickFault = false;
void SafeDraw()
{
    if (g_tickFault) return;
    __try { DrawShared(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_tickFault = true; TP_LOG("draw faulted -- drawing disabled"); }
}

// CCamera::UpdateFrustum (0x537BA4) runs on the renderer's main thread every frame (the same hook point the
// public Aim Preview mod uses).  Aux geometry submitted on that thread goes to the renderer's own buffer and
// is actually rendered.  Submit at most once per frame (UI timer stamp) and only on that thread.
constexpr std::size_t kFrustum = 0x537BA4;
using FrustumFn = void(__fastcall*)(void*, void*, void*, void*);
FrustumFn o_frustum = nullptr;
double g_lastFrame = -1.0;
std::uint32_t MainTid()
{
    auto* env = SSystemGlobalEnvironment::GetInstance();
    if (!env || !env->pRenderer) return 0;
    void* th = At<void*>(env->pRenderer, 0xF8);
    return th ? At<std::uint32_t>(th, 0xF0) : 0;
}
void OnFrustum()
{
    if (!g_on || !g_ready || g_shNp < 2) return;
    if (GetCurrentThreadId() != MainTid()) return;
    auto* env = SSystemGlobalEnvironment::GetInstance();
    if (!env || !env->pTimer) return;
    const double f = env->pTimer->GetCurrTimeD(Offsets::ITimer::ETIMER_UI);
    if (f == g_lastFrame) return;
    g_lastFrame = f;
    SafeDraw();
}
void SafeOnFrustum()
{
    __try { OnFrustum(); } __except (EXCEPTION_EXECUTE_HANDLER) { g_tickFault = true; }
}
void __fastcall hkFrustum(void* a, void* b, void* c, void* d)
{
    o_frustum(a, b, c, d);
    SafeOnFrustum();
}

}  // namespace

KCSE_PLUGIN_INFO("TrajectoryProbe", "zz_levelcap modpack", 6);
KCSE_PLUGIN_LOAD(kcse)
{
    const std::uint32_t stamp = REL::Module::get().timestamp();
    if (stamp != kGameStamp) {
        TP_LOG("v4: WHGame build %08X is not 1.5.6 (%08X) -- staying off, nothing hooked", stamp, kGameStamp);
        return true;
    }
    if (MH_Initialize() != MH_OK && MH_Initialize() != MH_ERROR_ALREADY_INITIALIZED) return false;
    f_shootCtx  = reinterpret_cast<ShootCtxFn>(REL::Offset(kShootCtx).address());
    f_fireFrame = reinterpret_cast<FireFrameFn>(REL::Offset(kGetFireFrame).address());
    f_speed     = reinterpret_cast<LaunchSpdFn>(REL::Offset(kLaunchSpeed).address());
    f_rwi       = reinterpret_cast<RwiFn>(REL::Offset(kRwiHelper).address());
    const bool h1 = HookAt(kChargingUpdate, reinterpret_cast<void*>(&hkCharging), reinterpret_cast<void**>(&o_charging));
    const bool h2 = HookAt(kAimingUpdate, reinterpret_cast<void*>(&hkAiming), reinterpret_cast<void**>(&o_aiming));
    const bool h3 = HookAt(kInstantUpdate, reinterpret_cast<void*>(&hkInstant), reinterpret_cast<void**>(&o_instant));
    const bool h4 = hkDamage.Install();
    const bool h5 = HookAt(kFrustum, reinterpret_cast<void*>(&hkFrustum), reinterpret_cast<void**>(&o_frustum));
    g_ready = h1 && h2 && h3 && h5;
    kcse->GetMessagingInterface()->RegisterListener([](KCSE::Message* msg) {
        auto* env = SSystemGlobalEnvironment::GetInstance();
        if (!env || msg->type != KCSE::IMessagingInterface::kMessage_DataLoaded || g_started) return;
        g_started = true;
        if (env->pConsole) {
            env->pConsole->RegisterCVarInt("tp_on", &g_on, g_on, VF_NULL, "Trajectory preview on/off");
            env->pConsole->RegisterCVarInt("tp_log", &g_log, g_log, VF_NULL, "Trajectory preview: calibration log");
            env->pConsole->RegisterCVarFloat("tp_width", &g_width, g_width, VF_NULL, "Trajectory preview: ribbon width (m)");
            env->pConsole->RegisterCVarFloat("tp_g", &g_grav, g_grav, VF_NULL, "Trajectory preview: gravity");
            env->pConsole->RegisterCVarInt("tp_debugline", &g_dbgLine, g_dbgLine, VF_NULL, "Trajectory preview: red diagnostic centre line");
            env->pConsole->RegisterCVarFloat("tp_near", &g_near, g_near, VF_NULL, "Trajectory preview: metres drawn over the hands");
            env->pConsole->RegisterCVarFloat("tp_ring", &g_ring, g_ring, VF_NULL, "Trajectory preview: impact ring radius (m)");
            env->pConsole->RegisterCVarFloat("tp_ring_minpx", &g_ringMinPx, g_ringMinPx, VF_NULL, "Trajectory preview: minimum impact disc radius on screen (px)");
            env->pConsole->RegisterCVarInt("tp_ring_alpha", &g_ringAlpha, g_ringAlpha, VF_NULL, "Trajectory preview: impact disc fill opacity 0..255");
            env->pConsole->RegisterCVarInt("tp_ring_rgb", &g_ringRgb, g_ringRgb, VF_NULL, "Trajectory preview: impact disc fill colour 0xRRGGBB");
            env->pConsole->RegisterCVarInt("tp_ghost", &g_ghostMode, g_ghostMode, VF_NULL, "Trajectory preview: faint no-depth copy of the arc (0 off, 1 thick lines, 2 triangles + tp_ghost_flag)");
            env->pConsole->RegisterCVarInt("tp_ghost_alpha", &g_ghostAlpha, g_ghostAlpha, VF_NULL, "Trajectory preview: opacity of the no-depth copy 0..255");
            env->pConsole->RegisterCVarInt("tp_ghost_flag", &g_ghostFlag, g_ghostFlag, VF_NULL, "Trajectory preview: aux render flag(s) added in tp_ghost 2");
        }
    });
    TP_LOG("v4.8.1 loaded: hooks charging=%d aiming=%d instant=%d hit=%d frustum=%d -> %s", h1, h2, h3, h4, h5, g_ready ? "ready" : "OFF");
    return true;
}
