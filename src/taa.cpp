// TAA (conf `aa = taa`, default off): sub-pixel camera jitter on the scene passes and a temporal resolve with depth
// reprojection, before the game's post-processing. Model: the owner's Back on Air (Split/Second) SSPC-23 (postfx.cpp,
// branch taa-perf): Halton(2,3) jitter in the uploads of the scene's clip matrices, INTZ depth, reprojection with a
// same-pixel candidate, YCoCg variance clip, FP16 history, texture LOD bias, CAS sharpening. Measured layout and
// pass order: docs/taa-plan.md "Probe results".
//
// Jitter (SetVertexShaderConstantF wrap, slot 94, and the draws, slots 81-84 via rhooks.cpp):
//   * Every game upload goes into a shadow of the 256 float registers (the game's own values).
//   * Each vertex shader's clip blocks come from its constant table at CreateVertexShader (slot 91):
//     `ViewProjectionModified` (c+0 clip x, c+1 clip y, c+2 clip w, c+3 depth parameters (A, B): z = A*w + B; a
//     shader that does not read c+3 has a 3-register block, and only those three are written) and
//     `worldViewProj` (column-major: each register is (x, y, z, w) of one input axis).
//   * At a draw in scope (from the frame's start until the resolve point, render target 0 a back-buffer-sized target
//     that is not the back buffer: the G-buffer, the light buffer, the lit scene) the bound shader's blocks are
//     uploaded jittered unless they already hold this frame's jitter: row x += jx * row w, row y += jy * row w
//     (worldViewProj: each register .x += jx * .w, .y += jy * .w). The game skips uploads whose values did not
//     change, so the jitter must be put back at draw time from the shadow. Out of scope (shadow atlas, env faces,
//     reflections, half-resolution, post, UI) every jittered register is set back to the game's value first.
//   * Only a frame after a resolved frame is jittered; the resolve takes out exactly the offset that was applied.
// Depth: the back-buffer-sized INTZ texture bound as the depth surface in the frame's first scene draw (the
// G-buffer pass). Found again every frame from SetDepthStencilSurface (slot 39), nothing hard-coded.
// Camera: the game's (unjittered) ViewProjectionModified of the scene draws, as a 4x4 clip matrix (rows x, y,
// A*w + B, w), inverted here in double precision. Which value: pick_camera (one register block, kept from frame to
// frame; in it the value most draws used). The reprojection is the step between two frames' values, so they must
// come from the same source every frame. The game's `inverseViewProj` (id 77) is not used: the Deck probe
// shows it camera-relative (no translation), not the inverse of this absolute matrix.
// The matrix M = C_last * inverse(C_now) needs double precision: the clip matrix has entries near 10000 (absolute
// world coordinates) beside a depth offset of 0.3. Direct3D 9 leaves the render thread's x87 precision control at
// single, and this build computes doubles with x87, so M was worked out at 24 bits: for one and the same camera it
// was off by multiples of 0.62 px in x (2^-10 in clip units, up to 5 px) and of 0.05 px in y, a new offset with
// every last-bit change of the camera. That was the shake with a moving camera (Deck frame log 2026-12-02; the
// same numbers come out of a 24-bit simulation, and 0 at 53 bits). resolve() now holds an HpFpuDouble (common.h)
// from the camera pick to the constants, and an unchanged camera value reads the history in place without M.
// Resolve: right before the draw whose pixel shader is the exe's 0xC93C28 (the lit scene on s0 and the main depth are
// complete): current scene + depth + last history + last depth -> FP16 history (ping-pong), then back into the
// scene texture (CAS sharpening in that pass), then the game's draw runs. Bloom, DoF, the game's motion blur and the
// colour grade then work on the resolved picture; the UI is never touched. The scene is an 8-bit display-referred
// picture (A8R8G8B8); its alpha is the game's motion blur mask and goes on as a mask, not as a colour (see the
// resolve shader). The half- and quarter-resolution particle layers are added by the 0xC93C28 draw itself, after
// the resolve: they are not jittered and not filtered (their depth is a copy of the jittered main depth).
// LOD bias (SetSamplerState, slot 69): the game's MIPMAPLODBIAS + taa_lod_bias on pixel samplers 0-15 while a
// jittered scene draw runs; the game's values everywhere else.
// State: a D3DSBT_ALL state block around our passes, render targets and depth surface saved and set back; our own
// calls pass the wraps untouched (hp_aa_own) and the render probe is muted.
// Test aids (hp-keys.txt): `taa KEY VALUE` (hp_taa_set), `taa log N` (log_frame: one line a frame with the jitter,
// the camera's step and what the reprojection makes of it, the camera pick, the jittered blocks, the right stick),
// `taa reproj 0` (the history read in place). Measured shake of a recording: tools/twitch.py.
#include <windows.h>
#include <d3d9.h>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include "common.h"
#include "iat.h"

// ID3DXBuffer as d3dx9 returns it (as in smaa.cpp; not in an anonymous namespace, see there).
struct IDxBufferT {
  virtual HRESULT __stdcall QueryInterface(REFIID, void**) = 0;
  virtual ULONG __stdcall AddRef() = 0;
  virtual ULONG __stdcall Release() = 0;
  virtual void* __stdcall GetBufferPointer() = 0;
  virtual DWORD __stdcall GetBufferSize() = 0;
};

namespace {

using CompileFn = HRESULT(WINAPI*)(const char* src, UINT len, const void* defines, void* include, const char* entry,
                                   const char* profile, DWORD flags, IDxBufferT** code, IDxBufferT** errors,
                                   void** table);
constexpr DWORD kOptimise3 = 1u << 15;  // D3DXSHADER_OPTIMIZATION_LEVEL3
constexpr D3DFORMAT kIntz = (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z');
constexpr int kPhases = 8;              // Halton(2,3) positions
constexpr float kBlend = 0.1f;          // weight of the current picture
constexpr uint32_t kStatFrames = 3600;  // a [taa] line every 3600 frames (a minute at 60)
constexpr uint32_t kNoResolveSay = 600; // frames without the resolve point before it is logged

// ------------------------------------------------------------------------------------------------ shaders
// Written for this patch after Back on Air's SSPC-23 resolve (the owner's code).

const char kQuadVs[] = R"(
void main(float4 p : POSITION, float2 t : TEXCOORD0, out float4 op : POSITION, out float2 ot : TEXCOORD0) {
  op = p;
  ot = t;
}
)";

// s0 the current (jittered) scene, point; s1 the last result, linear; s5 the main INTZ depth, point; s6 the last
// frame's depth as -log2(1 - d) (R32F), point.
// c0 = (1/width, 1/height, width, height); c1..c4 = the rows of M = C_last * inverse(C_now) (both without jitter; a
// clip-space column vector of this frame times M is the same point in the last frame's clip space); c5 = (this
// frame's jitter in NDC x, y; the weight of the current picture; 1 when there is a last result, else 0); c6 = (the
// last frame's jitter in NDC x, y; taa_debug; 0).
// The history is the picture without jitter. Two candidates for where the pixel was: the camera's reprojection (the
// world stood still) and the same pixel (an object moving with the camera: the player's car under the chase cam),
// the latter only where the reprojection's last depth does not match. What is taken is clipped to the current 3x3
// neighbourhood's colour range (mean +- 1..1.5 sigma in YCoCg).
// taa_debug 1: the reprojected history alone (no current colour, no clip); 3: red = screen motion (full at 8 px a
// frame), green = history trusted by depth, blue = the same-pixel candidate, black = off-screen; 4: the blur mask
// (red = as given to the game's composite, green and blue = this frame's own: grey where they are the same).
// c7 = (the weight of the current picture where the history is not trusted, 1 = all of it; the colour clip's width
// in sigma there, <= 0: as elsewhere; the blend: 0 plain, 1 inverse-luminance weights, 2 in linear light; 1 = the
// blur mask is made stable). c8 = the game's MotionBlurAmounts of the last composite draw.
// The scene's alpha is not coverage: it is the game's per-pixel motion blur mask (the composite, e.g. 0xCA9770,
// scales its blur vector by alpha * c2.x + c2.y and takes only blur taps with alpha >= 0.99: vehicles are kept out
// of the world's blur). It is this frame's jittered picture and cannot be blended like a colour (the composite
// cuts it at 0.99), so at a vehicle's outline it flipped between "blur" and "no blur" from frame to frame on
// pixels whose colour is the resolved mix of both. With c7.w the pixel gets the alpha of its 3x3 neighbourhood
// that blurs least: the outline pixels always belong to the unblurred side, and the flip moves one pixel out, onto
// plain road.
const char kResolvePs[] = R"(
sampler2D cur : register(s0);
sampler2D hist : register(s1);
sampler2D depth : register(s5);
sampler2D lastDepth : register(s6);
float4 rt : register(c0);
float4 m0 : register(c1);
float4 m1 : register(c2);
float4 m2 : register(c3);
float4 m3 : register(c4);
float4 p : register(c5);
float4 pj : register(c6);
float4 opt : register(c7);
float4 mb : register(c8);
float LogD(float d) { return -log2(max(1.0 - d, 2e-6)); }
static const float2 kCross[5] = {float2(0, 0), float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1)};
// The best match of z in the last depth around uv (the last depth is not dilated: a silhouette's 1 px band).
float DepthErr(float2 uv, float z) {
  float e = 1e5;
  [unroll] for (int i = 0; i < 5; ++i) e = min(e, abs(tex2Dlod(lastDepth, float4(uv + kCross[i] * rt.xy, 0.0, 0.0)).r - z));
  return e;
}
float3 YCoCg(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0.0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 Rgb(float3 y) { return float3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }
float3 H(float2 uv) { return tex2Dlod(hist, float4(uv, 0.0, 0.0)).rgb; }
float BlurOf(float a) { return abs(a * mb.x + mb.y) + abs(a * mb.z + mb.w); }
float3 HistoryCatmullRom(float2 uv) {
  float2 pos = uv * rt.zw;
  float2 c = floor(pos - 0.5) + 0.5;
  float2 f = pos - c;
  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  float2 w3 = f * f * (-0.5 + 0.5 * f);
  float2 w12 = w1 + w2;
  float2 t0 = (c - 1.0) * rt.xy, t3 = (c + 2.0) * rt.xy, t12 = (c + w2 / w12) * rt.xy;
  float a = w12.x * w0.y, b = w0.x * w12.y, m = w12.x * w12.y, e = w3.x * w12.y, g = w12.x * w3.y;
  float3 r = H(float2(t12.x, t0.y)) * a + H(float2(t0.x, t12.y)) * b + H(t12) * m + H(float2(t3.x, t12.y)) * e + H(float2(t12.x, t3.y)) * g;
  return max(r / (a + b + m + e + g), 0.0);
}
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float4 centre = tex2Dlod(cur, float4(uv, 0.0, 0.0));
  float d = tex2Dlod(depth, float4(uv, 0.0, 0.0)).r;
  float3 m1s = 0.0, m2s = 0.0, mn = 1e5, mx = -1e5;
  float dmn = 1e5, dmx = -1e5, dnear = d;
  float amn = centre.a, amx = centre.a;
  [unroll] for (int y = -1; y <= 1; ++y) {
    [unroll] for (int x = -1; x <= 1; ++x) {
      float2 o = uv + float2(x, y) * rt.xy;
      float4 s = tex2Dlod(cur, float4(o, 0.0, 0.0));
      float3 c = YCoCg(s.rgb);
      m1s += c; m2s += c * c; mn = min(mn, c); mx = max(mx, c);
      amn = min(amn, s.a); amx = max(amx, s.a);
      if (x == 0 || y == 0) {
        float dn = tex2Dlod(depth, float4(o, 0.0, 0.0)).r;
        float l = LogD(dn);
        dmn = min(dmn, l); dmx = max(dmx, l); dnear = min(dnear, dn);
      }
    }
  }
  float3 mean = m1s / 9.0;
  float3 sigma = sqrt(max(m2s / 9.0 - mean * mean, 0.0));
  float alpha = centre.a;
  if (opt.w > 0.5) {
    float bn = BlurOf(amn), bx = BlurOf(amx);
    if (bn < bx) alpha = amn;
    if (bx < bn) alpha = amx;
  }
  if (p.w < 0.5) return float4(centre.rgb, alpha);

  // Where this point was: the pixel without this frame's jitter, through M; the history is read at that place plus
  // this frame's jitter (a standing camera reads the same pixel, unfiltered), the last depth at the last jitter.
  float4 cp = float4(uv.x * 2.0 - 1.0 - p.x, 1.0 - uv.y * 2.0 - p.y, dnear, 1.0);
  float4 q = float4(dot(cp, m0), dot(cp, m1), dot(cp, m2), dot(cp, m3));
  float qw = abs(q.w) < 1e-8 ? 1e-8 : q.w;
  float2 pn = q.xy / qw;
  float2 puv = float2((pn.x + p.x) * 0.5 + 0.5, 0.5 - (pn.y + p.y) * 0.5);
  float2 zuv = float2((pn.x + pj.x) * 0.5 + 0.5, 0.5 - (pn.y + pj.y) * 0.5);
  float2 suv = uv + float2(pj.x - p.x, p.y - pj.y) * 0.5;
  float tol = 0.02 + 0.5 * (dmx - dmn);
  bool off = q.w <= 0.0 || any(puv != saturate(puv));
  float errR = off ? 1e5 : DepthErr(zuv, LogD(q.z / qw));
  float errS = DepthErr(suv, LogD(dnear));
  bool same = !off && errR > tol && errS < errR;
  float2 huv = same ? uv : puv;
  float err = same ? errS : errR;
  float trust = saturate(2.0 - err / tol);
  float movedPx = length((puv - uv) * rt.zw);
  float moved = saturate(0.5 * movedPx);
  // Where the camera did not move this pixel, the jittered sample flipping between two surfaces at an edge is not a
  // disocclusion: the history stays (the colour clip below still catches what really changed).
  if (!same && !off) trust = max(trust, 1.0 - saturate(movedPx));

  if (pj.z > 0.5 && pj.z < 1.5) return float4(off ? centre.rgb : HistoryCatmullRom(huv), alpha);
  if (pj.z > 3.5) return float4(alpha, centre.a, centre.a, alpha);
  if (pj.z > 2.5) {
    float luma = dot(centre.rgb, float3(0.299, 0.587, 0.114));
    float3 view = float3(saturate(movedPx / 8.0), trust, same ? 1.0 : 0.0);
    if (off) view = float3(0.0, 0.0, 0.0);
    return float4(view * 0.75 + luma * 0.25, alpha);
  }

  // Where the history is not trusted the clip narrows to the neighbourhood's mean: what is blended in there is a
  // local average of this frame, not a picture from somewhere else.
  float g = same ? 1.0 : lerp(1.5, 1.25, moved);
  if (opt.y > 0.0) g = lerp(opt.y, g, trust);
  float3 bmin = max(mn, mean - g * sigma), bmax = min(mx, mean + g * sigma);
  float3 h = YCoCg(HistoryCatmullRom(huv));
  float3 bc = 0.5 * (bmax + bmin), be = 0.5 * (bmax - bmin) + 1e-4;
  float3 v = h - bc;
  float3 a = abs(v / be);
  float k = max(a.x, max(a.y, a.z));
  if (k > 1.0) h = bc + v / k;
  // Still and trusted: a lower current weight (less ripple); p.z is already raised for a young history.
  // Not trusted (a disocclusion, a car that moves against both candidates, foliage): the current picture alone is
  // the raw jittered frame, which shakes by the jitter; with opt.x below 1 a part of the narrowed history stays.
  float wb = p.z * lerp(0.6, 1.0, moved);
  float wr = off ? 1.0 : max(opt.x, wb);
  float w = lerp(wr, same ? 1.5 * p.z : wb, trust);
  if (same) w = lerp(w, 1.0, 0.6 * saturate(0.25 * (k - 1.0)) * (opt.y > 0.0 ? trust : 1.0));
  float3 c0 = YCoCg(centre.rgb);
  float3 rgb = centre.rgb;
  if (opt.z > 1.5) {
    // The scene is a display-referred 8-bit picture: the mean of light is the root of the mean of squares.
    float3 a2 = saturate(centre.rgb), h2 = saturate(Rgb(h));
    rgb = sqrt(lerp(h2 * h2, a2 * a2, w));
  } else {
    float wc = w, wh = 1.0 - w;
    if (opt.z > 0.5) {
      wc /= 1.0 + c0.x;
      wh /= 1.0 + h.x;
    }
    rgb = Rgb((c0 * wc + h * wh) / (wc + wh));
  }
  return float4(saturate(rgb), alpha);
}
)";

// This frame's depth for the next frame's match: -log2(1 - d) of the INTZ depth (s5).
const char kDepthPs[] = R"(
sampler2D depth : register(s5);
float4 main(float2 uv : TEXCOORD0) : COLOR {
  return float4(-log2(max(1.0 - tex2Dlod(depth, float4(uv, 0.0, 0.0)).r, 2e-6)), 0.0, 0.0, 1.0);
}
)";

// taa_post_depth: this frame's depth without the jitter, for the game's composite (it takes its blur vector, heat
// haze and depth of field from the main depth, which is the jittered picture: at a silhouette the depth under a
// pixel flips between the two sides from frame to frame while the resolved colour stands still). The picture
// without jitter is the jittered one read c1.xy texels further; between four depths that is a bilinear mix (the
// composite's values are linear in depth). INTZ is read with point taps (its filtering is not a given).
// c0 = (1/width, 1/height, width, height); c1 = (this frame's jitter in texels, -, -).
const char kRecentrePs[] = R"(
sampler2D depth : register(s5);
float4 rt : register(c0);
float4 jt : register(c1);
float D(float2 texel) { return tex2Dlod(depth, float4((texel + 0.5) * rt.xy, 0.0, 0.0)).r; }
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float2 pos = uv * rt.zw - 0.5 + jt.xy;
  float2 b = floor(pos);
  float2 f = pos - b;
  float top = lerp(D(b), D(b + float2(1.0, 0.0)), f.x);
  float bottom = lerp(D(b + float2(0.0, 1.0)), D(b + float2(1.0, 1.0)), f.x);
  return float4(lerp(top, bottom, f.y), 0.0, 0.0, 1.0);
}
)";

// The history back into the scene texture.
const char kCopyPs[] = R"(
sampler2D src : register(s0);
float4 main(float2 uv : TEXCOORD0) : COLOR { return tex2Dlod(src, float4(uv, 0.0, 0.0)); }
)";

// Contrast adaptive sharpening (as Back on Air's kCasPs). c0 = (1/width, 1/height, strength 0..1, -).
const char kCasPs[] = R"(
sampler2D scene : register(s0);
float4 params : register(c0);
float3 At(float2 uv, float2 o) { return tex2Dlod(scene, float4(uv + o * params.xy, 0, 0)).rgb; }
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float3 a = At(uv, float2(-1, -1));
  float3 b = At(uv, float2(0, -1));
  float3 c = At(uv, float2(1, -1));
  float3 d = At(uv, float2(-1, 0));
  float4 centre = tex2Dlod(scene, float4(uv, 0, 0));
  float3 e = centre.rgb;
  float3 f = At(uv, float2(1, 0));
  float3 g = At(uv, float2(-1, 1));
  float3 h = At(uv, float2(0, 1));
  float3 i = At(uv, float2(1, 1));
  float3 mn = min(min(min(d, e), min(f, b)), h);
  float3 mn2 = min(min(min(mn, a), c), min(g, i));
  mn += mn2;
  float3 mx = max(max(max(d, e), max(f, b)), h);
  float3 mx2 = max(max(max(mx, a), c), max(g, i));
  mx += mx2;
  float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-4)));
  float peak = -1.0 / lerp(8.0, 5.0, saturate(params.z));
  float3 w = amp * peak;
  float3 sharpened = (b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w);
  return float4(saturate(sharpened), centre.a);
}
)";

// ------------------------------------------------------------------------------------------------ state

struct Conf {
  float sharpen = 0.1f;
  float lod = 0.0f;
  int debug = 0;
  float jitter = 1.0f;  // test aid: scale of the sub-pixel offset (0 = resolve without jitter)
  float blend = kBlend;  // test aid: weight of the current picture
  float reject = 0.5f;   // weight of the current picture where the history is not trusted (1: the raw frame)
  bool reproj = true;    // test aid: false = the history is read in place (no camera reprojection)
  int luma = 1;          // the blend: 0 plain, 1 inverse-luminance weights, 2 in linear light
  bool mask = true;      // the game's blur mask (scene alpha) made stable at outlines
  bool post_depth = false;  // the composite reads a depth without the jitter (experimental)
} g_conf;

bool g_on = false;    // the wraps are in (the known exe): the settings menu can turn TAA on and off while it runs
bool g_active = false;  // TAA works this frame (aa = taa, or chosen in the menu)
volatile LONG g_want = -1;  // the menu's choice (1 on, 0 off), taken at the next Present
bool g_dead = false;  // off for the session (a failure that will not go away)

// The device's wrapped slots: the next function in the chain (the render probe's wrap or d3d9's own).
using SetRenderTargetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetDepthStencilSurfaceFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*);
using SetTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using SetSamplerStateFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
using CreateVertexShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
using SetVertexShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetConstantFFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
SetRenderTargetFn g_SetRenderTarget = nullptr;
SetDepthStencilSurfaceFn g_SetDepthStencilSurface = nullptr;
SetTextureFn g_SetTexture = nullptr;
SetSamplerStateFn g_SetSamplerState = nullptr;
CreateVertexShaderFn g_CreateVertexShader = nullptr;
SetVertexShaderFn g_SetVertexShader = nullptr;
SetConstantFFn g_SetVSConstF = nullptr;

// What the game has bound (pointers are compared only, never kept across a Reset).
IDirect3DSurface9* g_bb = nullptr;  // back buffer 0
UINT g_bb_w = 0, g_bb_h = 0;
bool g_rt0_scene = false;                 // render target 0 is back-buffer-sized and not the back buffer
IDirect3DSurface9* g_rt0 = nullptr;       // render target 0
// The scene texture's surface at the last resolve. Only draws into it are jittered and counted for the camera:
// other back-buffer-sized targets (the race map is drawn into its own picture and shown without the resolve) would
// keep the raw jitter.
IDirect3DSurface9* g_scene_surf = nullptr;
IDirect3DTexture9* g_ds_intz = nullptr;   // the bound depth surface's texture, when it is back-buffer-sized INTZ
IDirect3DBaseTexture9* g_tex0 = nullptr;  // texture stage 0
IDirect3DBaseTexture9* g_tex4 = nullptr;  // texture stage 4 (the composite's SamplerDepth)
uint32_t g_zc_frame = 0;                  // the frame whose depth without jitter is in g_r.zc
bool g_zc_bound = false;                  // it is on stage 4 for the composite draw

enum : uint8_t { KIND_VPM = 0, KIND_WVP = 1 };
struct Block {
  uint16_t reg;
  uint8_t kind;
  uint8_t regs;  // registers the shader uses of it (3: a ViewProjectionModified without its depth row)
};
struct VsInfo {
  uint8_t n = 0;
  Block b[4];
};
CRITICAL_SECTION g_lock;
std::map<void*, VsInfo> g_vs;  // vertex shaders with a clip block
VsInfo g_cur_vs;
void* g_cur_vs_ptr = nullptr;  // the bound vertex shader (compared and logged only)
volatile LONG g_vs3 = 0;       // vertex shaders made with a 3-register ViewProjectionModified

// The game's own vertex shader float registers, and which of them hold a jittered value now ((frame << 1) | kind,
// 0 = the game's value).
float g_shadow[256 * 4];
uint32_t g_jit_id[256];
int g_jit_count = 0;

DWORD g_game_bias[16];  // the game's MIPMAPLODBIAS per pixel sampler
bool g_bias_on = false;

// This frame.
uint32_t g_frame = 1;
bool g_scope = false;        // before the resolve point
bool g_jitter_on = false;    // this frame is to be jittered
float g_jx = 0, g_jy = 0;    // its offset in NDC
float g_jx_px = 0, g_jy_px = 0;
bool g_jitter_used = false;  // at least one clip block was uploaded jittered
uint32_t g_jit_uploads = 0;
uint32_t g_seq = 0;
// Camera candidates of this frame's scene draws: the one most draws use is the camera (the map screen draws a few
// objects with another camera first).
struct Cand {
  float raw[16];
  uint32_t n;
  IDirect3DTexture9* depth;  // the INTZ bound at its draws
  uint16_t reg;              // the register block it was read from
};
constexpr int kCands = 16;
Cand g_cand[kCands];
int g_ncand = 0;
uint32_t g_cand_draws = 0;
uint32_t g_cand_lost = 0;  // draws whose camera value found no free slot
int g_cam_reg = -1;        // the register block the camera is read from (kept from frame to frame)
int g_cam_reg_other = 0;   // frames in a row in which another block had more draws
// This frame's picked camera, for the frame log.
int g_pick = -1;
uint32_t g_pick_votes = 0, g_pick_other = 0;  // draws with its value at its block; draws with another value
double g_prev_cam[16];         // the camera picked at the last resolve point (also when the frame was not resolved)
uint32_t g_prev_cam_frame = 0;
bool g_cam_have = false;
float g_cam_raw[16];  // the game's ViewProjectionModified of the camera (picked at the resolve point)
double g_cam[16];     // as a 4x4 clip matrix (row-major, clip = C * (x, y, z, 1))
IDirect3DTexture9* g_depth = nullptr;  // the main INTZ texture of this frame
bool g_resolved = false;               // the resolve point was handled (resolved, or taa_debug 2)
bool g_resolved_last = false;
uint32_t g_no_resolve = 0;

// Between frames.
struct Hist {
  bool valid = false;
  double cam[16];
  float jx = 0, jy = 0;  // the jitter the history's last frame was drawn with (NDC)
  int cur = 0;
  uint32_t count = 0;
  uint32_t age = 0;  // frames since the history started again
} g_h;

struct Stats {
  uint32_t frames, resolved, jittered, uploads, cuts, no_depth, no_cam, no_scene, mismatch, bad_vpm, lost, multi;
} g_st;

// One frame's scene draws (from the frame's start to the resolve point), for the frame log (test aid `taa log N`).
struct BlockUse {
  uint16_t reg;
  uint8_t kind, regs;
  uint32_t uploads;
};
struct FrameDiag {
  uint32_t draws;       // scene draws
  uint32_t no_block;    // ... whose vertex shader has no known clip block (drawn without jitter)
  uint32_t multi;       // ... whose vertex shader has more than one clip block
  uint32_t up[2];       // jittered uploads by kind
  uint32_t flat_wvp;    // worldViewProj blocks left alone (no perspective)
  uint32_t bad_vpm;     // ViewProjectionModified blocks left alone (not a perspective camera)
  uint32_t game_writes; // the game's own uploads that hit a jittered register
  void* multi_vs;       // the first shader with more than one block
  Block multi_b[4];
  uint8_t multi_n;
  BlockUse use[8];
  int nuse;
} g_fd;
volatile LONG g_log_frames = 0;  // frames still to log
bool g_log_head = false;         // the next logged frame starts a run: a header line first

struct Res {
  IDirect3DDevice9* dev = nullptr;
  bool made = false;
  IDirect3DVertexDeclaration9* decl = nullptr;
  IDirect3DVertexShader9* vs = nullptr;
  IDirect3DPixelShader9* resolve = nullptr;
  IDirect3DPixelShader9* depth = nullptr;
  IDirect3DPixelShader9* copy = nullptr;
  IDirect3DPixelShader9* cas = nullptr;
  D3DFORMAT hist_fmt = D3DFMT_A16B16G16R16F;
  DWORD nrt = 1;
  // Default pool (released before Reset).
  UINT w = 0, h = 0;
  IDirect3DTexture9* hist[2] = {};
  IDirect3DTexture9* zlast[2] = {};
  IDirect3DTexture9* zc = nullptr;  // taa_post_depth: this frame's depth without the jitter (R32F), made on demand
  IDirect3DPixelShader9* recentre = nullptr;
  bool zc_failed = false;
  IDirect3DStateBlock9* sb = nullptr;
  int target_fails = 0;
} g_r;

template <typename T>
void safe_release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

void release_default_pool() {
  for (auto& t : g_r.hist) safe_release(t);
  for (auto& t : g_r.zlast) safe_release(t);
  safe_release(g_r.zc);
  safe_release(g_r.sb);
  g_r.w = g_r.h = 0;
  g_h.valid = false;
}

inline float dw2f(DWORD v) {
  float f;
  memcpy(&f, &v, 4);
  return f;
}
inline DWORD f2dw(float f) {
  DWORD v;
  memcpy(&v, &f, 4);
  return v;
}

// ------------------------------------------------------------------------------------------------ device objects

IDxBufferT* compile(const char* src, const char* entry, const char* profile) {
  static CompileFn fn = [] {
    HMODULE m = GetModuleHandleA("d3dx9_42.dll");
    if (!m) m = LoadLibraryA("d3dx9_42.dll");
    return m ? (CompileFn)(void*)GetProcAddress(m, "D3DXCompileShader") : nullptr;
  }();
  if (!fn) {
    hp_log("[taa] d3dx9_42.dll!D3DXCompileShader not found");
    return nullptr;
  }
  IDxBufferT *code = nullptr, *errors = nullptr;
  HRESULT hr = fn(src, (UINT)strlen(src), nullptr, nullptr, entry, profile, kOptimise3, &code, &errors, nullptr);
  if (FAILED(hr) || !code) {
    std::string msg = errors ? std::string((const char*)errors->GetBufferPointer(), errors->GetBufferSize()) : "";
    if (msg.size() > 600) msg.resize(600);
    hp_log("[taa] shader %s (%s) did not compile (0x%08lX): %s", entry, profile, (unsigned long)hr, msg.c_str());
    if (errors) errors->Release();
    if (code) code->Release();
    return nullptr;
  }
  if (errors) errors->Release();
  return code;
}

bool make_ps(IDirect3DDevice9* d, const char* src, IDirect3DPixelShader9** out) {
  IDxBufferT* b = compile(src, "main", "ps_3_0");
  if (!b) return false;
  HRESULT hr = d->CreatePixelShader((const DWORD*)b->GetBufferPointer(), out);
  b->Release();
  if (FAILED(hr)) hp_log("[taa] CreatePixelShader failed 0x%08lX", (unsigned long)hr);
  return SUCCEEDED(hr);
}

// Shaders, declaration and formats: once per device (none is lost on Reset). False: TAA is off for the session.
bool ensure_device(IDirect3DDevice9* d) {
  if (g_r.dev != d) {
    if (g_r.dev) hp_log("[taa] new device (%p -> %p): objects made again", (void*)g_r.dev, (void*)d);
    g_r = Res();  // the old device's objects are abandoned with it
    g_r.dev = d;
    g_h = Hist();
  }
  if (g_r.made) return true;
  if (g_dead) return false;
  double t0 = hp_now_ms();
  static const D3DVERTEXELEMENT9 kDecl[] = {
      {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
      {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
      D3DDECL_END()};
  bool ok = SUCCEEDED(d->CreateVertexDeclaration(kDecl, &g_r.decl));
  if (ok) {
    IDxBufferT* b = compile(kQuadVs, "main", "vs_3_0");
    ok = b && SUCCEEDED(d->CreateVertexShader((const DWORD*)b->GetBufferPointer(), &g_r.vs));
    if (b) b->Release();
  }
  ok = ok && make_ps(d, kResolvePs, &g_r.resolve) && make_ps(d, kDepthPs, &g_r.depth) &&
       make_ps(d, kCopyPs, &g_r.copy) && make_ps(d, kCasPs, &g_r.cas);
  // Formats: the history in FP16 when it can be a filtered render target, the last depth in R32F.
  IDirect3D9* d3d = nullptr;
  D3DDEVICE_CREATION_PARAMETERS cp = {};
  D3DDISPLAYMODE mode = {};
  if (ok) ok = SUCCEEDED(d->GetDirect3D(&d3d)) && d3d && SUCCEEDED(d->GetCreationParameters(&cp)) &&
               SUCCEEDED(d->GetDisplayMode(0, &mode));
  if (ok) {
    D3DFORMAT af = mode.Format == D3DFMT_UNKNOWN ? D3DFMT_X8R8G8B8 : mode.Format;
    bool f16 = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, af,
                                                D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_FILTER, D3DRTYPE_TEXTURE,
                                                D3DFMT_A16B16G16R16F));
    g_r.hist_fmt = f16 ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
    bool r32 = SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, af, D3DUSAGE_RENDERTARGET,
                                                D3DRTYPE_TEXTURE, D3DFMT_R32F));
    if (!r32) {
      hp_log("[taa] R32F cannot be a render target here (the last frame's depth)");
      ok = false;
    }
    D3DCAPS9 caps;
    g_r.nrt = SUCCEEDED(d->GetDeviceCaps(&caps)) ? caps.NumSimultaneousRTs : 1;
    if (g_r.nrt > 4) g_r.nrt = 4;
    if (g_r.nrt < 1) g_r.nrt = 1;
  }
  if (d3d) d3d->Release();
  if (!ok) {
    safe_release(g_r.decl);
    safe_release(g_r.vs);
    safe_release(g_r.resolve);
    safe_release(g_r.depth);
    safe_release(g_r.copy);
    safe_release(g_r.cas);
    g_dead = true;
    hp_log("[taa] off for this session: the shaders or formats could not be made");
    return false;
  }
  g_r.made = true;
  hp_log("[taa] shaders compiled in %.0f ms; history %s, last depth R32F", hp_now_ms() - t0,
         g_r.hist_fmt == D3DFMT_A16B16G16R16F ? "A16B16G16R16F" : "A8R8G8B8 (FP16 cannot be a filtered target here)");
  return true;
}

bool make_target(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** out) {
  return SUCCEEDED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, out, nullptr));
}

bool ensure_targets(IDirect3DDevice9* d, UINT w, UINT h) {
  if (g_r.sb && g_r.w == w && g_r.h == h) return true;
  if (g_r.target_fails >= 60) return false;
  release_default_pool();
  bool ok = make_target(d, w, h, g_r.hist_fmt, &g_r.hist[0]) && make_target(d, w, h, g_r.hist_fmt, &g_r.hist[1]) &&
            make_target(d, w, h, D3DFMT_R32F, &g_r.zlast[0]) && make_target(d, w, h, D3DFMT_R32F, &g_r.zlast[1]) &&
            SUCCEEDED(d->CreateStateBlock(D3DSBT_ALL, &g_r.sb));
  if (!ok) {
    release_default_pool();
    ++g_r.target_fails;
    if (g_r.target_fails <= 3) hp_log("[taa] targets could not be made at %ux%u; frame not resolved", w, h);
    if (g_r.target_fails == 60) hp_log("[taa] 60 failures to make the targets: off until the next Reset");
    return false;
  }
  g_r.target_fails = 0;
  g_r.w = w;
  g_r.h = h;
  hp_log("[taa] targets made at %ux%u", w, h);
  return true;
}

// ------------------------------------------------------------------------------------------------ jitter

double halton(uint32_t i, uint32_t b) {
  double f = 1, r = 0;
  while (i > 0) {
    f /= b;
    r += f * (i % b);
    i /= b;
  }
  return r;
}

// A ViewProjectionModified block that looks like a perspective camera: row w a unit direction, c+3 = (A, B, -, 0).
bool vpm_ok(const float* s) {
  float n2 = s[8] * s[8] + s[9] * s[9] + s[10] * s[10];
  return n2 > 0.81f && n2 < 1.21f && fabsf(s[15]) < 1e-3f && s[12] > 0.5f && s[12] < 2.0f;
}

// Rows x, y, w alone (a shader that does not read the depth row has a 3-register block: c+3 is another parameter).
bool vpm3_ok(const float* s) {
  float n2 = s[8] * s[8] + s[9] * s[9] + s[10] * s[10];
  return n2 > 0.81f && n2 < 1.21f;
}

void upload_jittered(IDirect3DDevice9* d, const Block& b) {
  const UINT r = b.reg, nr = b.regs;
  if (r + nr > 256) return;
  const uint32_t id = (g_frame << 1) | b.kind;
  bool same = true;
  for (UINT i = r; i < r + nr; ++i) same = same && g_jit_id[i] == id;
  if (same) return;
  const float* s = &g_shadow[r * 4];
  float o[16];
  memcpy(o, s, nr * 16);
  if (b.kind == KIND_VPM) {
    if (!(nr >= 4 ? vpm_ok(s) : vpm3_ok(s))) {
      ++g_st.bad_vpm;
      ++g_fd.bad_vpm;
      return;
    }
    for (int c = 0; c < 4; ++c) {
      o[c] += g_jx * s[8 + c];
      o[4 + c] += g_jy * s[8 + c];
    }
  } else {
    // Not a perspective projection (an orthographic or screen-space matrix: w does not depend on x, y, z): a screen
    // quad would be shifted, not anti-aliased.
    if (fabsf(s[3]) < 1e-6f && fabsf(s[7]) < 1e-6f && fabsf(s[11]) < 1e-6f) {
      ++g_fd.flat_wvp;
      return;
    }
    for (int i = 0; i < 4; ++i) {
      o[i * 4] += g_jx * s[i * 4 + 3];
      o[i * 4 + 1] += g_jy * s[i * 4 + 3];
    }
  }
  g_SetVSConstF(d, r, o, nr);
  for (UINT i = r; i < r + nr; ++i) {
    if (!g_jit_id[i]) ++g_jit_count;
    g_jit_id[i] = id;
  }
  g_jitter_used = true;
  ++g_jit_uploads;
  ++g_fd.up[b.kind];
  int u = 0;
  while (u < g_fd.nuse && !(g_fd.use[u].reg == r && g_fd.use[u].kind == b.kind)) ++u;
  if (u < 8) {
    if (u == g_fd.nuse) g_fd.use[g_fd.nuse++] = {(uint16_t)r, b.kind, (uint8_t)nr, 0};
    ++g_fd.use[u].uploads;
  }
}

// Every jittered register back to the game's value.
void restore_all(IDirect3DDevice9* d) {
  for (UINT r = 0; r < 256 && g_jit_count > 0;) {
    if (!g_jit_id[r]) {
      ++r;
      continue;
    }
    UINT s = r;
    while (r < 256 && g_jit_id[r]) {
      g_jit_id[r++] = 0;
      --g_jit_count;
    }
    g_SetVSConstF(d, s, &g_shadow[s * 4], r - s);
  }
  g_jit_count = 0;
}

void bias_set(IDirect3DDevice9* d, bool on) {
  for (DWORD s = 0; s < 16; ++s)
    g_SetSamplerState(d, s, D3DSAMP_MIPMAPLODBIAS, on ? f2dw(dw2f(g_game_bias[s]) + g_conf.lod) : g_game_bias[s]);
  g_bias_on = on;
}

void end_jitter(IDirect3DDevice9* d) {
  if (g_jit_count) restore_all(d);
  if (g_bias_on) bias_set(d, false);
}

// The game's ViewProjectionModified as a 4x4 clip matrix: rows x, y, A*w + B, w.
// (This and the matrix functions below are not inlined: they must run inside resolve()'s HpFpuDouble.)
__attribute__((noinline)) void clip_matrix(const float* s, double* c) {
  for (int k = 0; k < 4; ++k) {
    c[k] = s[k];
    c[4 + k] = s[4 + k];
    c[8 + k] = (double)s[12] * s[8 + k];
    c[12 + k] = s[8 + k];
  }
  c[11] += s[13];
}

// A scene draw with a perspective ViewProjectionModified: count it for its camera (the value and the register block
// it was read from; the slots are in the order the values were first seen).
void vote_camera(const float* s, UINT reg) {
  ++g_cand_draws;
  for (int i = 0; i < g_ncand; ++i)
    if (g_cand[i].reg == reg && !memcmp(g_cand[i].raw, s, sizeof g_cand[i].raw)) {
      ++g_cand[i].n;
      if (!g_cand[i].depth) g_cand[i].depth = g_ds_intz;
      return;
    }
  if (g_ncand >= kCands) {
    ++g_cand_lost;
    return;
  }
  Cand& c = g_cand[g_ncand++];
  memcpy(c.raw, s, sizeof c.raw);
  c.n = 1;
  c.depth = g_ds_intz;
  c.reg = (uint16_t)reg;
}

// At the resolve point: the scene's camera and depth.
// The camera must be the same series of values from frame to frame: the reprojection is the step from the last
// frame's value to this one's, so a pick that changes between two sources (blocks at different registers can hold
// values of different age: the game skips uploads it takes for unchanged; a later pass can have its own value) reads
// the history from the wrong place for one frame, and the picture needs many frames to come back. So:
//   * the register block: the one most scene draws read, and it is kept; another block takes over only after it
//     led for 30 frames in a row (or when the kept one was not used at all);
//   * within the block: the value most draws used (the map screen draws a few objects with another camera first).
// Every other value of the frame is counted and, with the frame log on, listed with its distance from the pick.
void pick_camera() {
  g_pick = -1;
  g_pick_votes = g_pick_other = 0;
  if (!g_ncand) return;
  uint32_t kept = 0, top = 0;
  int top_reg = -1;
  for (int i = 0; i < g_ncand; ++i) {
    uint32_t v = 0;
    for (int k = 0; k < g_ncand; ++k)
      if (g_cand[k].reg == g_cand[i].reg) v += g_cand[k].n;
    if (v > top) {
      top = v;
      top_reg = g_cand[i].reg;
    }
    if (g_cand[i].reg == g_cam_reg) kept = v;
  }
  if (g_cam_reg < 0 || !kept) {
    if (g_cam_reg >= 0 && g_cam_reg != top_reg)
      hp_log("[taa] camera block: c%d (c%d was not used in this frame)", top_reg, g_cam_reg);
    g_cam_reg = top_reg;
    g_cam_reg_other = 0;
  } else if (top_reg != g_cam_reg) {
    if (++g_cam_reg_other >= 30) {
      hp_log("[taa] camera block: c%d (more draws than c%d for 30 frames)", top_reg, g_cam_reg);
      g_cam_reg = top_reg;
      g_cam_reg_other = 0;
    }
  } else {
    g_cam_reg_other = 0;
  }
  int best = -1;
  for (int i = 0; i < g_ncand; ++i)
    if (g_cand[i].reg == g_cam_reg && (best < 0 || g_cand[i].n > g_cand[best].n)) best = i;
  if (best < 0) return;
  const Cand& c = g_cand[best];
  memcpy(g_cam_raw, c.raw, sizeof g_cam_raw);
  clip_matrix(c.raw, g_cam);
  g_cam_have = true;
  g_depth = c.depth ? c.depth : g_depth;
  g_pick = best;
  g_pick_votes = c.n;
  for (int i = 0; i < g_ncand; ++i)
    if (memcmp(g_cand[i].raw, c.raw, sizeof c.raw)) g_pick_other += g_cand[i].n;
  g_st.mismatch += g_pick_other;
  g_st.lost += g_cand_lost;
  // Log when the pick is not the first camera seen (again only when the number of cameras or the pick changes).
  static int said_best = 0, said_n = 0;
  if (best != said_best || g_ncand != said_n) {
    said_best = best;
    said_n = g_ncand;
    if (best != 0)
      hp_log("[taa] camera: %u of %u scene draws (not the first one; %d cameras), w row %.4f %.4f %.4f %.1f", c.n,
             g_cand_draws, g_ncand, c.raw[8], c.raw[9], c.raw[10], c.raw[11]);
  }
}

// ------------------------------------------------------------------------------------------------ resolve

__attribute__((noinline)) void mul(const double* a, const double* b, double* o) {  // o = a * b (4x4, row-major)
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j];
      o[i * 4 + j] = s;
    }
}

__attribute__((noinline)) bool invert(const double* m, double* o) {  // Gauss-Jordan with partial pivoting
  double a[4][8];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 8; ++j) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0 : 0.0);
  for (int c = 0; c < 4; ++c) {
    int p = c;
    for (int r = c + 1; r < 4; ++r)
      if (fabs(a[r][c]) > fabs(a[p][c])) p = r;
    if (fabs(a[p][c]) < 1e-12) return false;
    if (p != c)
      for (int j = 0; j < 8; ++j) std::swap(a[p][j], a[c][j]);
    double inv = 1.0 / a[c][c];
    for (int j = 0; j < 8; ++j) a[c][j] *= inv;
    for (int r = 0; r < 4; ++r) {
      if (r == c) continue;
      double f = a[r][c];
      if (f != 0)
        for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
    }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) o[i * 4 + j] = a[i][j + 4];
  return true;
}

// The camera's position (where clip x = y = w = 0) and forward direction (row w) from C and its inverse.
__attribute__((noinline)) bool camera_pose(const double* c, double* pos, double* fwd) {
  double inv[16];
  if (!invert(c, inv) || fabs(inv[14]) < 1e-12) return false;
  for (int i = 0; i < 3; ++i) pos[i] = inv[i * 4 + 2] / inv[14];
  double n = sqrt(c[12] * c[12] + c[13] * c[13] + c[14] * c[14]);
  if (n < 1e-9) return false;
  for (int i = 0; i < 3; ++i) fwd[i] = c[12 + i] / n;
  return true;
}

// A cut: the camera moved more than 5 units or turned more than 15 degrees in one frame.
bool camera_cut(const double* last, const double* now) {
  double p0[3], f0[3], p1[3], f1[3];
  if (!camera_pose(last, p0, f0) || !camera_pose(now, p1, f1)) return true;
  double dx = p1[0] - p0[0], dy = p1[1] - p0[1], dz = p1[2] - p0[2];
  double dot = f0[0] * f1[0] + f0[1] * f1[1] + f0[2] * f1[2];
  return dx * dx + dy * dy + dz * dz > 25.0 || dot < 0.9659;  // cos 15 deg
}

// Where m puts the centre pixel's point at clip depth z, in pixels from the centre (x right, y down).
__attribute__((noinline)) void m_shift(const double* m, double z, double* px, double* py) {
  double q[4];
  for (int i = 0; i < 4; ++i) q[i] = m[i * 4 + 2] * z + m[i * 4 + 3];
  const double w = fabs(q[3]) < 1e-12 ? 1e-12 : q[3];
  *px = q[0] / w * 0.5 * g_bb_w;
  *py = -q[1] / w * 0.5 * g_bb_h;
}

// Test aid `taa log N`: one line for this frame, written at the resolve point. What it answers:
//   * jit: the offset this frame's scene was drawn with (0 0: not jittered);
//   * hist: kept (reprojected), new (none), cut, not used (taa debug 2);
//   * cam: how far the picked camera is from the last frame's (turn in microradians, move in millimetres if the
//     units are metres) and what the reprojection makes of it: where the centre pixel's point was a frame ago, for a
//     point far away, at 20 and at 5 units (pixels). A standing picture must read 0 here; a value that jumps while
//     the picture does not move is a wrong camera. Also logged with taa debug 2 (no resolve), to compare;
//   * pick: the block and the share of the scene draws that used the picked value, the number of values seen, and
//     for every other value how far it is from the pick (pixels far away, millimetres);
//   * draws: scene draws, those without a clip block (not jittered) and with more than one; jittered uploads by
//     block; blocks left alone; the game's own uploads into jittered registers;
//   * stick: pad 0's right stick as the game read it (the chase camera's free look).
__attribute__((noinline)) void log_frame(bool have, bool cut, bool in_place, int fpu_bits) {
  if (g_log_head) {
    g_log_head = false;
    EnterCriticalSection(&g_lock);
    const unsigned shaders = (unsigned)g_vs.size();
    LeaveCriticalSection(&g_lock);
    hp_log("[taa] frame log: %ux%u, jitter x %.2f, blend %.2f, reject %.2f, reprojection %s, debug %d; %u vertex "
           "shaders with a clip block (%ld with a 3-register ViewProjectionModified); camera depth A %.4f B %.4f; "
           "the thread's x87 precision %d bits (the camera arithmetic runs at 53)",
           g_bb_w, g_bb_h, g_conf.jitter, g_conf.blend, g_conf.reject, g_conf.reproj ? "on" : "off (test aid)",
           g_conf.debug, shaders, (long)g_vs3, g_cam_raw[12], g_cam_raw[13], fpu_bits);
  }
  char cam[256] = "cam: no last frame";
  double inv[16], m[16];
  const bool inv_ok = invert(g_cam, inv);
  if (g_prev_cam_frame && g_prev_cam_frame + 1 == g_frame) {
    double p0[3], f0[3], p1[3], f1[3];
    if (camera_pose(g_prev_cam, p0, f0) && camera_pose(g_cam, p1, f1)) {
      const double tx = f1[0] - f0[0], ty = f1[1] - f0[1], tz = f1[2] - f0[2];
      const double dx = p1[0] - p0[0], dy = p1[1] - p0[1], dz = p1[2] - p0[2];
      int n = snprintf(cam, sizeof cam, "cam: turn %.1f urad, move %.2f mm (%+.2f %+.2f %+.2f)",
                       sqrt(tx * tx + ty * ty + tz * tz) * 1e6, sqrt(dx * dx + dy * dy + dz * dz) * 1e3, dx * 1e3,
                       dy * 1e3, dz * 1e3);
      if (inv_ok && n > 0 && n < (int)sizeof cam) {
        const double a = g_cam_raw[12], b = g_cam_raw[13];
        double x[3], y[3];
        mul(g_prev_cam, inv, m);
        m_shift(m, a, &x[0], &y[0]);
        m_shift(m, a + b / 20.0, &x[1], &y[1]);
        m_shift(m, a + b / 5.0, &x[2], &y[2]);
        snprintf(cam + n, sizeof cam - n, "; was at far %+.3f %+.3f, 20 %+.3f %+.3f, 5 %+.3f %+.3f px", x[0], y[0],
                 x[1], y[1], x[2], y[2]);
      }
    } else {
      snprintf(cam, sizeof cam, "cam: matrix without a place");
    }
  }
  char others[400] = "";
  int on = 0;
  for (int i = 0, shown = 0; i < g_ncand && shown < 4 && on < (int)sizeof others - 80; ++i) {
    if (i == g_pick) continue;
    const Cand& c = g_cand[i];
    ++shown;
    if (g_pick >= 0 && !memcmp(c.raw, g_cand[g_pick].raw, sizeof c.raw)) {
      on += snprintf(others + on, sizeof others - on, " [c%u x%u: same value]", c.reg, c.n);
      continue;
    }
    double cc[16], mm[16], px = 0, py = 0, p0[3], f0[3], p1[3], f1[3], mmv = -1;
    clip_matrix(c.raw, cc);
    if (inv_ok) {
      mul(cc, inv, mm);
      m_shift(mm, g_cam_raw[12], &px, &py);
    }
    if (camera_pose(cc, p0, f0) && camera_pose(g_cam, p1, f1))
      mmv = sqrt((p1[0] - p0[0]) * (p1[0] - p0[0]) + (p1[1] - p0[1]) * (p1[1] - p0[1]) +
                 (p1[2] - p0[2]) * (p1[2] - p0[2])) * 1e3;
    on += snprintf(others + on, sizeof others - on, " [c%u x%u: %+.3f %+.3f px, %.2f mm]", c.reg, c.n, px, py, mmv);
  }
  char blocks[320] = "";
  int bn = 0;
  for (int i = 0; i < g_fd.nuse && bn < (int)sizeof blocks - 40; ++i)
    bn += snprintf(blocks + bn, sizeof blocks - bn, " c%u %s%s x%u", g_fd.use[i].reg,
                   g_fd.use[i].kind == KIND_VPM ? "vpm" : "wvp", g_fd.use[i].regs == 3 ? "3" : "", g_fd.use[i].uploads);
  char multi[200] = "";
  if (g_fd.multi_vs) {
    int k = snprintf(multi, sizeof multi, "; two blocks first in vs %p:", g_fd.multi_vs);
    for (int i = 0; i < g_fd.multi_n && k > 0 && k < (int)sizeof multi - 16; ++i)
      k += snprintf(multi + k, sizeof multi - k, " c%u %s", g_fd.multi_b[i].reg,
                    g_fd.multi_b[i].kind == KIND_VPM ? "vpm" : "wvp");
  }
  int sx = 0, sy = 0;
  hp_pad_right_stick(&sx, &sy);
  hp_log("[taa] f%u jit %+.3f %+.3f | hist %s%s | %s | pick c%d %u/%u draws, %d values, %u other, %u lost%s | draws %u, "
         "%u no block, %u two blocks; uploads%s; left alone %u vpm %u wvp; game writes %u%s | stick %+d %+d",
         g_frame, g_jitter_used ? g_jx_px : 0.0f, g_jitter_used ? g_jy_px : 0.0f,
         g_conf.debug == 2 ? "not used" : cut ? "cut" : have ? "kept" : "new",
         have && in_place && g_conf.debug != 2 ? " (in place)" : "", cam,
         g_cam_reg, g_pick_votes, g_cand_draws, g_ncand, g_pick_other, g_cand_lost, others, g_fd.draws, g_fd.no_block,
         g_fd.multi, blocks[0] ? blocks : " none", g_fd.bad_vpm, g_fd.flat_wvp, g_fd.game_writes, multi, sx, sy);
}

void sampler(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t, bool linear) {
  d->SetTexture(s, t);
  d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
  d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
  d->SetSamplerState(s, D3DSAMP_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
  d->SetSamplerState(s, D3DSAMP_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
  d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
  d->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, 0);
  d->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, 0);
  d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
}

struct Vertex {
  float x, y, z, w, u, v;
};

void pass(IDirect3DDevice9* d, IDirect3DSurface9* target, IDirect3DPixelShader9* ps) {
  d->SetRenderTarget(0, target);  // also sets the viewport to the whole target
  d->SetPixelShader(ps);
  const float dx = -1.0f / g_r.w, dy = 1.0f / g_r.h;
  const Vertex q[4] = {{-1 + dx, 1 + dy, 0, 1, 0, 0},
                       {1 + dx, 1 + dy, 0, 1, 1, 0},
                       {-1 + dx, -1 + dy, 0, 1, 0, 1},
                       {1 + dx, -1 + dy, 0, 1, 1, 1}};
  d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vertex));
}

// taa_post_depth: the target and the shader, made at the first use (a failure only turns this part off).
bool post_depth_ready(IDirect3DDevice9* d) {
  if (!g_conf.post_depth || g_r.zc_failed) return false;
  if (!g_r.recentre && !make_ps(d, kRecentrePs, &g_r.recentre)) g_r.zc_failed = true;
  if (!g_r.zc_failed && !g_r.zc && !make_target(d, g_r.w, g_r.h, D3DFMT_R32F, &g_r.zc)) g_r.zc_failed = true;
  if (g_r.zc_failed) hp_log("[taa] post depth: the shader or the target could not be made; off");
  return !g_r.zc_failed;
}

// Our passes: resolve into hist[cur], this frame's depth into zlast[cur], hist[cur] back into the scene.
bool passes(IDirect3DDevice9* d, IDirect3DTexture9* scene, const float* consts, bool sharpen) {
  const int cur = g_h.cur, prev = 1 - cur;
  IDirect3DSurface9 *hs = nullptr, *zs = nullptr, *ss = nullptr, *cs = nullptr;
  g_r.hist[cur]->GetSurfaceLevel(0, &hs);
  g_r.zlast[cur]->GetSurfaceLevel(0, &zs);
  scene->GetSurfaceLevel(0, &ss);
  if (post_depth_ready(d)) g_r.zc->GetSurfaceLevel(0, &cs);
  bool ok = hs && zs && ss;
  bool captured = false;
  IDirect3DSurface9* rt[4] = {};
  IDirect3DSurface9* ds = nullptr;
  if (ok) ok = captured = SUCCEEDED(g_r.sb->Capture());
  if (ok) {
    for (DWORD i = 0; i < g_r.nrt; ++i) d->GetRenderTarget(i, &rt[i]);
    d->GetDepthStencilSurface(&ds);
    for (DWORD i = 1; i < g_r.nrt; ++i) d->SetRenderTarget(i, nullptr);
    d->SetDepthStencilSurface(nullptr);
    for (DWORD s = 0; s < 8; ++s) d->SetTexture(s, nullptr);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_TWOSIDEDSTENCILMODE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetVertexDeclaration(g_r.decl);
    d->SetVertexShader(g_r.vs);
    // 1: the resolve
    d->SetPixelShaderConstantF(0, consts, 9);
    sampler(d, 0, scene, false);
    sampler(d, 1, g_r.hist[prev], true);
    sampler(d, 5, g_depth, false);
    sampler(d, 6, g_r.zlast[prev], false);
    pass(d, hs, g_r.resolve);
    // 2: this frame's depth for the next frame
    sampler(d, 0, nullptr, false);
    sampler(d, 1, nullptr, false);
    sampler(d, 6, nullptr, false);
    pass(d, zs, g_r.depth);
    // 2b (taa_post_depth): this frame's depth without the jitter, for the game's composite
    if (cs) {
      const float jt[4] = {g_jitter_used ? g_jx_px : 0.0f, g_jitter_used ? g_jy_px : 0.0f, 0, 0};
      d->SetPixelShaderConstantF(1, jt, 1);
      pass(d, cs, g_r.recentre);
      g_zc_frame = g_frame;
    }
    sampler(d, 5, nullptr, false);
    // 3: back into the scene texture (sharpened)
    const float cas[4] = {1.0f / g_r.w, 1.0f / g_r.h, g_conf.sharpen, 0};
    d->SetPixelShaderConstantF(0, cas, 1);
    sampler(d, 0, g_r.hist[cur], false);
    pass(d, ss, sharpen ? g_r.cas : g_r.copy);
    sampler(d, 0, nullptr, false);
    if (rt[0]) d->SetRenderTarget(0, rt[0]);
    for (DWORD i = 1; i < g_r.nrt; ++i) d->SetRenderTarget(i, rt[i]);
    d->SetDepthStencilSurface(ds);
  }
  if (captured) g_r.sb->Apply();
  for (auto& s : rt) safe_release(s);
  safe_release(ds);
  safe_release(hs);
  safe_release(zs);
  safe_release(ss);
  safe_release(cs);
  return ok;
}

// At the resolve point. True: the frame counts as resolved (the next one may be jittered).
bool resolve(IDirect3DDevice9* d) {
  static int said_scene = 0, said_depth = 0, said_cam = 0;
  if (!g_tex0 || g_tex0->GetType() != D3DRTYPE_TEXTURE) {
    ++g_st.no_scene;
    if (said_scene++ < 3) hp_log("[taa] no scene texture on s0 at the resolve point: not resolved");
    return false;
  }
  IDirect3DTexture9* scene = static_cast<IDirect3DTexture9*>(g_tex0);
  D3DSURFACE_DESC sd;
  if (FAILED(scene->GetLevelDesc(0, &sd)) || !(sd.Usage & D3DUSAGE_RENDERTARGET) || sd.Width != g_bb_w ||
      sd.Height != g_bb_h || sd.MultiSampleType != D3DMULTISAMPLE_NONE) {
    ++g_st.no_scene;
    if (said_scene++ < 3)
      hp_log("[taa] s0 at the resolve point is not a back-buffer-sized render target (%ux%u format %d): not resolved",
             sd.Width, sd.Height, (int)sd.Format);
    return false;
  }
  IDirect3DSurface9* ss = nullptr;
  if (SUCCEEDED(scene->GetSurfaceLevel(0, &ss)) && ss) {
    if (ss != g_scene_surf && g_scene_surf) hp_log("[taa] the scene texture changed: %p", (void*)ss);
    g_scene_surf = ss;
    ss->Release();  // the game holds it; compared by pointer only
  }
  // The camera arithmetic needs double precision (the clip matrix has entries near 10000 beside a depth offset of
  // 0.3: at the thread's 24 bits C_last * inverse(C_now) of one and the same camera came out up to 5 px off).
  HpFpuDouble fpu;
  static bool said_fpu = false;
  if (!said_fpu)
    hp_log("[taa] the render thread's x87 precision control is %d bits; the camera arithmetic runs at 53",
           fpu.old_bits());
  said_fpu = true;
  pick_camera();
  if (!g_depth) {
    ++g_st.no_depth;
    if (said_depth++ < 3) hp_log("[taa] no back-buffer-sized INTZ depth in this frame's scene pass: not resolved");
    return false;
  }
  if (!g_cam_have) {
    ++g_st.no_cam;
    if (said_cam++ < 3) hp_log("[taa] no ViewProjectionModified in this frame's scene pass: not resolved");
    return false;
  }
  if (g_conf.debug == 2) {  // jitter without the resolve (the shimmer to compare with)
    if (g_log_frames > 0) {
      InterlockedDecrement(&g_log_frames);
      log_frame(false, false, false, fpu.old_bits());
    }
    memcpy(g_prev_cam, g_cam, sizeof g_prev_cam);
    g_prev_cam_frame = g_frame;
    return true;
  }
  if (!ensure_device(d) || !ensure_targets(d, g_bb_w, g_bb_h)) return false;
  if (d->TestCooperativeLevel() != D3D_OK) return false;
  static bool said_first = false;
  if (!said_first) {
    said_first = true;
    hp_log("[taa] first resolve: scene texture %ux%u format %d, INTZ depth %p, camera A %.4f B %.4f", sd.Width,
           sd.Height, (int)sd.Format, (void*)g_depth, g_cam_raw[12], g_cam_raw[13]);
  }
  double inv[16], m[16];
  // A camera whose depth row equals its w row (A 1, B 0: the race-location map menu) cannot be inverted: the history
  // is then read in place (no camera motion), not thrown away (that showed the raw jitter every frame).
  const bool inv_ok = invert(g_cam, inv);
  bool have = g_h.valid;
  const bool cut = have && inv_ok && camera_cut(g_h.cam, g_cam);
  if (cut) {
    have = false;
    ++g_st.cuts;
  }
  // The same camera value as in the last frame: nothing moved, the history is read in place (exactly).
  const bool in_place = !inv_ok || !g_conf.reproj || (have && !memcmp(g_h.cam, g_cam, sizeof g_cam));
  if (have && !in_place) {
    mul(g_h.cam, inv, m);
  } else if (have) {
    for (int i = 0; i < 16; ++i) m[i] = i % 5 == 0 ? 1.0 : 0.0;
    static bool said_inv = false;
    if (!said_inv && !inv_ok)
      hp_log("[taa] camera matrix not invertible (A %.4f B %.4f): history read in place", g_cam_raw[12],
             g_cam_raw[13]);
    said_inv = said_inv || !inv_ok;
  }
  if (g_log_frames > 0) {
    InterlockedDecrement(&g_log_frames);
    log_frame(have, cut, in_place, fpu.old_bits());
  }
  memcpy(g_prev_cam, g_cam, sizeof g_prev_cam);
  g_prev_cam_frame = g_frame;
  if (g_conf.debug == 1 && g_h.count % 64 == 0) have = false;  // history-only view: a fresh picture every 64
  const float ajx = g_jitter_used ? g_jx : 0.0f, ajy = g_jitter_used ? g_jy : 0.0f;
  float c[36] = {1.0f / g_bb_w, 1.0f / g_bb_h, (float)g_bb_w, (float)g_bb_h};
  for (int i = 0; i < 16; ++i) c[4 + i] = have ? (float)m[i] : (i % 5 == 0 ? 1.0f : 0.0f);
  c[20] = ajx;
  c[21] = ajy;
  // A young history weighs the current picture more (1/2, 1/3, ...) until the set blend.
  const float young = have ? 1.0f / (float)(g_h.age + 2) : 1.0f;
  c[22] = young > g_conf.blend ? young : g_conf.blend;
  c[23] = have ? 1.0f : 0.0f;
  c[24] = g_h.jx;
  c[25] = g_h.jy;
  c[26] = (float)g_conf.debug;
  c[27] = 0;
  c[28] = g_conf.reject;
  c[29] = g_conf.reject < 0.999f ? 0.5f : -1.0f;
  c[30] = (float)g_conf.luma;
  // The blur mask needs the composite's MotionBlurAmounts (the last frame's; none yet: the mask stays as it is).
  c[31] = g_conf.mask && hp_rhooks_blur_amounts(&c[32]) ? 1.0f : 0.0f;
  if (c[31] == 0.0f) c[32] = c[33] = c[34] = c[35] = 0.0f;
  const bool sharpen = g_conf.sharpen > 0.0f && g_conf.debug == 0;
  fpu.restore();  // Direct3D gets the thread as it left it
  hp_aa_own(true);
  bool ok = passes(d, scene, c, sharpen);
  hp_aa_own(false);
  if (!ok) {
    static int said_fail = 0;
    if (said_fail++ < 3) hp_log("[taa] the passes failed; frame not resolved");
    g_h.valid = false;
    return false;
  }
  memcpy(g_h.cam, g_cam, sizeof g_h.cam);
  g_h.jx = ajx;
  g_h.jy = ajy;
  g_h.age = have ? g_h.age + 1 : 0;
  g_h.valid = true;
  g_h.cur = 1 - g_h.cur;
  ++g_h.count;
  static bool said_ok = false;
  if (!said_ok) hp_log("[taa] first frame resolved (%ux%u, sharpen %.2f, debug %d)", g_bb_w, g_bb_h,
                       sharpen ? g_conf.sharpen : 0.0f, g_conf.debug);
  said_ok = true;
  return true;
}

// ------------------------------------------------------------------------------------------------ wraps

HRESULT WINAPI w_SetRenderTarget(IDirect3DDevice9* d, DWORD i, IDirect3DSurface9* s) {
  if (i == 0 && !hp_aa_own_flag) {
    bool scene = false;
    D3DSURFACE_DESC desc;
    if (s && s != g_bb && g_bb_w && SUCCEEDED(s->GetDesc(&desc)))
      scene = desc.Width == g_bb_w && desc.Height == g_bb_h;
    g_rt0_scene = scene;
    g_rt0 = s;
  }
  return g_SetRenderTarget(d, i, s);
}

HRESULT WINAPI w_SetDepthStencilSurface(IDirect3DDevice9* d, IDirect3DSurface9* s) {
  if (!hp_aa_own_flag) {
    IDirect3DTexture9* tex = nullptr;
    D3DSURFACE_DESC desc;
    if (s && g_bb_w && SUCCEEDED(s->GetDesc(&desc)) && desc.Format == kIntz && desc.Width == g_bb_w &&
        desc.Height == g_bb_h) {
      void* t = nullptr;
      if (SUCCEEDED(s->GetContainer(__uuidof(IDirect3DTexture9), &t)) && t) {
        tex = (IDirect3DTexture9*)t;
        tex->Release();  // the game holds it; the pointer is used only within this frame
      }
    }
    g_ds_intz = tex;
  }
  return g_SetDepthStencilSurface(d, s);
}

HRESULT WINAPI w_SetTexture(IDirect3DDevice9* d, DWORD st, IDirect3DBaseTexture9* t) {
  if (st == 0 && !hp_aa_own_flag) g_tex0 = t;
  if (st == 4 && !hp_aa_own_flag) g_tex4 = t;
  return g_SetTexture(d, st, t);
}

HRESULT WINAPI w_SetSamplerState(IDirect3DDevice9* d, DWORD s, D3DSAMPLERSTATETYPE type, DWORD v) {
  if (type == D3DSAMP_MIPMAPLODBIAS && s < 16 && !hp_aa_own_flag) {
    g_game_bias[s] = v;
    if (g_bias_on) v = f2dw(dw2f(v) + g_conf.lod);
  }
  return g_SetSamplerState(d, s, type, v);
}

HRESULT WINAPI w_CreateVertexShader(IDirect3DDevice9* d, const DWORD* code, IDirect3DVertexShader9** out) {
  HRESULT hr = g_CreateVertexShader(d, code, out);
  if (SUCCEEDED(hr) && out && *out && code && !hp_aa_own_flag) {
    VsInfo info;
    for (const HpCtabParam& q : hp_ctab((const unsigned long*)code)) {
      if (q.set != 2 || q.reg < 0 || q.count < 3 || q.reg + q.count > 256 || info.n >= 4) continue;
      // The constant table gives the registers the shader reads: a shader that leaves the depth row (c+3) alone
      // has a 3-register ViewProjectionModified, and c+3 is then free for another parameter.
      if (q.name == "ViewProjectionModified") {
        info.b[info.n++] = {(uint16_t)q.reg, KIND_VPM, (uint8_t)(q.count >= 4 ? 4 : 3)};
        if (q.count < 4) InterlockedIncrement(&g_vs3);
      }
      if (q.name == "worldViewProj" && q.count >= 4) info.b[info.n++] = {(uint16_t)q.reg, KIND_WVP, 4};
    }
    EnterCriticalSection(&g_lock);
    if (info.n)
      g_vs[*out] = info;
    else
      g_vs.erase(*out);  // a released shader's address reused by another one
    LeaveCriticalSection(&g_lock);
  }
  return hr;
}

HRESULT WINAPI w_SetVertexShader(IDirect3DDevice9* d, IDirect3DVertexShader9* s) {
  if (!hp_aa_own_flag) {
    VsInfo info;
    if (s) {
      EnterCriticalSection(&g_lock);
      auto it = g_vs.find(s);
      if (it != g_vs.end()) info = it->second;
      LeaveCriticalSection(&g_lock);
    }
    g_cur_vs = info;
    g_cur_vs_ptr = s;
  }
  return g_SetVertexShader(d, s);
}

HRESULT WINAPI w_SetVSConstF(IDirect3DDevice9* d, UINT reg, const float* v, UINT n) {
  if (!hp_aa_own_flag && v && reg < 256) {
    UINT end = reg + n > 256 ? 256 : reg + n;
    memcpy(&g_shadow[reg * 4], v, (end - reg) * 16);
    if (g_jit_count)
      for (UINT r = reg; r < end; ++r)
        if (g_jit_id[r]) {
          g_jit_id[r] = 0;
          --g_jit_count;
          ++g_fd.game_writes;
        }
  }
  return g_SetVSConstF(d, reg, v, n);
}

template <class F>
bool wrap(void** vt, int slot, F hook, F* orig) {
  if (vt[slot] == (void*)hook) return true;
  void* old = nullptr;
  if (!hp_ptr_write(&vt[slot], (void*)hook, &old)) return false;
  *orig = (F)old;
  return true;
}

void update_back_buffer(IDirect3DDevice9* d) {
  IDirect3DSurface9* bb = nullptr;
  D3DSURFACE_DESC desc;
  UINT w = 0, h = 0;
  if (SUCCEEDED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
    if (SUCCEEDED(bb->GetDesc(&desc))) {
      w = desc.Width;
      h = desc.Height;
    }
    bb->Release();  // compared by pointer only
  }
  if ((w != g_bb_w || h != g_bb_h) && g_h.valid) g_h.valid = false;  // a new size: the history starts again
  g_bb = bb;
  g_bb_w = w;
  g_bb_h = h;
}

float conf_float(const char* key, float def, float lo, float hi) {
  std::string v = hp_conf(key);
  if (v.empty()) return def;
  char* end = nullptr;
  float f = strtof(v.c_str(), &end);
  if (end == v.c_str() || f < lo || f > hi) {
    hp_log("[taa] %s = %s is not a number in %.2f..%.2f: %.2f", key, v.c_str(), lo, hi, def);
    return def;
  }
  return f;
}

}  // namespace

// Test aid `taa KEY VALUE`: change a setting while the game runs (debug 0-4, sharpen, lod, jitter scale, blend,
// reject 0.1-1, luma 0-2, mask 0|1, pdepth 0|1, reproj 0|1: 0 reads the history in place); `taa log N`: the next N
// resolved frames one log line each (log_frame).
void hp_taa_set(const char* key, float v) {
  std::string k = key;
  if (k == "debug" && v >= 0 && v <= 4) g_conf.debug = (int)v;
  else if (k == "reject" && v >= 0.1f && v <= 1) g_conf.reject = v;
  else if (k == "luma" && v >= 0 && v <= 2) g_conf.luma = (int)v;
  else if (k == "mask" && (v == 0 || v == 1)) g_conf.mask = v == 1;
  else if (k == "pdepth" && (v == 0 || v == 1)) g_conf.post_depth = v == 1;
  else if (k == "sharpen") g_conf.sharpen = v;
  else if (k == "lod") g_conf.lod = v;
  else if (k == "jitter") g_conf.jitter = v;
  else if (k == "blend" && v > 0 && v <= 1) g_conf.blend = v;
  else if (k == "reproj" && (v == 0 || v == 1)) g_conf.reproj = v == 1;
  else if (k == "log" && v >= 0 && v <= 3600) {
    g_log_head = v > 0;
    InterlockedExchange(&g_log_frames, (LONG)v);
  } else {
    hp_log("[taa] set: unknown key or value %s %.3f", key, v);
    return;
  }
  hp_log("[taa] set %s = %.3f", key, v);
}

bool hp_taa_running() { return g_on && g_active && !g_dead; }

void hp_taa_set_active(bool on) {
  if (g_on) InterlockedExchange(&g_want, on ? 1 : 0);
}

bool hp_taa_init() {
  std::string v = hp_conf("aa");
  for (char& c : v) c = (char)tolower((unsigned char)c);
  if (!hp_exe_known()) return false;
  g_on = true;
  g_active = v == "taa";
  g_conf.sharpen = conf_float("taa_sharpen", 0.1f, 0.0f, 1.0f);
  g_conf.lod = conf_float("taa_lod_bias", 0.0f, -2.0f, 0.0f);
  g_conf.jitter = conf_float("taa_jitter", 1.0f, 0.25f, 1.0f);
  g_conf.reject = conf_float("taa_reject", 0.5f, 0.1f, 1.0f);
  g_conf.luma = hp_conf_int("taa_luma", 1);
  if (g_conf.luma < 0 || g_conf.luma > 2) g_conf.luma = 1;
  g_conf.mask = hp_conf_bool("taa_mask", true);
  g_conf.post_depth = hp_conf_bool("taa_post_depth", false);
  g_conf.debug = hp_conf_int("taa_debug", 0);
  if (g_conf.debug < 0 || g_conf.debug > 4) g_conf.debug = 0;
  if (!g_active) {
    hp_log("[taa] ready, off (the settings menu can turn it on)");
    return true;
  }
  static const char* const kDebug[] = {"off", "history only", "jitter without resolve", "motion/rejection view",
                                       "blur mask view"};
  hp_log("[taa] aa = taa: jitter Halton(2,3) %d phases x %.2f, resolve before the post chain; sharpen %.2f, lod bias "
         "%.2f, reject %.2f, luma %d, blur mask %s, post depth %s, debug %d (%s)",
         kPhases, g_conf.jitter, g_conf.sharpen, g_conf.lod, g_conf.reject, g_conf.luma,
         g_conf.mask ? "stable" : "as drawn", g_conf.post_depth ? "without jitter" : "the game's", g_conf.debug,
         kDebug[g_conf.debug]);
  return true;
}

void hp_taa_device(void* device) {
  if (!g_on || !device) return;
  IDirect3DDevice9* d = (IDirect3DDevice9*)device;
  static bool wrapped = false;
  if (!wrapped) {
    wrapped = true;
    InitializeCriticalSection(&g_lock);
    void** vt = *(void***)d;
    bool ok = wrap(vt, 37, w_SetRenderTarget, &g_SetRenderTarget) &&
              wrap(vt, 39, w_SetDepthStencilSurface, &g_SetDepthStencilSurface) &&
              wrap(vt, 65, w_SetTexture, &g_SetTexture) && wrap(vt, 69, w_SetSamplerState, &g_SetSamplerState) &&
              wrap(vt, 91, w_CreateVertexShader, &g_CreateVertexShader) &&
              wrap(vt, 92, w_SetVertexShader, &g_SetVertexShader) && wrap(vt, 94, w_SetVSConstF, &g_SetVSConstF);
    if (!ok) {
      g_dead = true;  // the wraps that went in still pass everything on
      hp_log("[taa] cannot wrap the device's slots: off");
      return;
    }
  }
  if (!g_active) {
    update_back_buffer(d);
    return;  // the shaders are compiled when the menu turns TAA on
  }
  hp_aa_own(true);
  ensure_device(d);  // compile at device creation, not in a frame
  hp_aa_own(false);
  update_back_buffer(d);
}

void hp_taa_draw(void* device, bool resolve_point) {
  if (!g_on || g_dead || !g_active) return;
  IDirect3DDevice9* d = (IDirect3DDevice9*)device;
  if (resolve_point) {
    if (!g_scope) return;  // once a frame
    g_scope = false;
    end_jitter(d);
    g_resolved = resolve(d) || g_conf.debug == 2;
    return;
  }
  const bool active = g_scope && g_rt0_scene && (!g_scene_surf || g_rt0 == g_scene_surf);
  if (active) {
    ++g_fd.draws;
    if (!g_cur_vs.n) ++g_fd.no_block;
    if (g_cur_vs.n > 1) {
      ++g_fd.multi;
      ++g_st.multi;
      if (!g_fd.multi_vs) {
        g_fd.multi_vs = g_cur_vs_ptr;
        g_fd.multi_n = g_cur_vs.n;
        memcpy(g_fd.multi_b, g_cur_vs.b, sizeof g_fd.multi_b);
      }
    }
    if (!g_depth && g_ds_intz) {
      g_depth = g_ds_intz;
      static IDirect3DTexture9* said = nullptr;
      if (said != g_depth) hp_log("[taa] main INTZ depth: texture %p (%ux%u)", (void*)g_depth, g_bb_w, g_bb_h);
      said = g_depth;
    }
    for (int i = 0; i < g_cur_vs.n; ++i) {
      if (g_cur_vs.b[i].kind != KIND_VPM || g_cur_vs.b[i].regs < 4) continue;  // the depth row is needed too
      const float* s = &g_shadow[g_cur_vs.b[i].reg * 4];
      if (!vpm_ok(s)) continue;
      vote_camera(s, g_cur_vs.b[i].reg);
      break;
    }
  }
  if (active && g_jitter_on) {
    for (int i = 0; i < g_cur_vs.n; ++i) upload_jittered(d, g_cur_vs.b[i]);
    if (!g_bias_on && g_conf.lod != 0.0f) bias_set(d, true);
  } else {
    end_jitter(d);
  }
}

// The game's final composite draw (rhooks.cpp): with taa_post_depth its SamplerDepth (s4) reads this frame's depth
// without the jitter, when the texture the game bound there is the main INTZ the resolve used; the game's texture
// goes back after the draw.
void hp_taa_composite(void* device, bool before) {
  if (!g_on) return;
  IDirect3DDevice9* d = (IDirect3DDevice9*)device;
  if (!before) {
    if (g_zc_bound) g_SetTexture(d, 4, g_tex4);
    g_zc_bound = false;
    return;
  }
  if (g_dead || !g_active || !g_conf.post_depth || !g_resolved || g_zc_frame != g_frame || !g_r.zc || !g_depth ||
      g_tex4 != g_depth)
    return;
  g_SetTexture(d, 4, g_r.zc);
  g_zc_bound = true;
  static bool said = false;
  if (!said) hp_log("[taa] post depth: the composite reads the depth without jitter (s4)");
  said = true;
}

void hp_taa_present(void* device) {
  if (!g_on || g_dead) return;
  IDirect3DDevice9* d = (IDirect3DDevice9*)device;
  const LONG want = InterlockedExchange(&g_want, -1);
  if (want >= 0 && (want == 1) != g_active) {
    end_jitter(d);  // registers and texture bias back to the game's values
    g_active = want == 1;
    g_h.valid = false;  // the next resolved frame starts a fresh history
    g_resolved_last = false;
    g_jitter_on = false;
    g_scope = false;
    hp_log("[taa] turned %s by the settings menu", g_active ? "on" : "off");
  }
  if (!g_active) return;
  end_jitter(d);
  // The frame that ends.
  ++g_st.frames;
  if (g_resolved) ++g_st.resolved;
  if (g_jitter_used) {
    ++g_st.jittered;
    g_st.uploads += g_jit_uploads;
    static bool said = false;
    if (!said)
      hp_log("[taa] first frame jittered: %.3f, %.3f px, %u clip matrix uploads", g_jx_px, g_jy_px, g_jit_uploads);
    said = true;
  }
  if (g_resolved) {
    g_no_resolve = 0;
  } else {
    g_h.valid = false;  // a frame without the resolve point (menu, loading, movie): the next scene starts fresh
    if (++g_no_resolve == kNoResolveSay)
      hp_log("[taa] no resolve point for %u frames (no 3D scene?): no jitter until it comes back", kNoResolveSay);
  }
  g_resolved_last = g_resolved;
  if (g_st.frames >= kStatFrames) {
    if (g_st.resolved || g_st.jittered)
      hp_log("[taa] %u frames: %u resolved, %u jittered (%.0f clip uploads a frame), %u camera cuts; not resolved: "
             "%u no depth, %u no camera, %u no scene texture; %u other camera values (%u more not counted), %u odd "
             "VPM blocks, %u draws with two clip blocks; camera block c%d",
             g_st.frames, g_st.resolved, g_st.jittered, g_st.jittered ? (double)g_st.uploads / g_st.jittered : 0.0,
             g_st.cuts, g_st.no_depth, g_st.no_cam, g_st.no_scene, g_st.mismatch, g_st.lost, g_st.bad_vpm,
             g_st.multi, g_cam_reg);
    g_st = Stats();
  }
  // The next frame.
  ++g_frame;
  if (!(g_frame << 1)) g_frame = 1;  // never an id of 0
  update_back_buffer(d);
  g_scope = true;
  g_cam_have = false;
  g_ncand = 0;
  g_cand_draws = 0;
  g_cand_lost = 0;
  g_fd = FrameDiag();
  g_depth = nullptr;
  g_resolved = false;
  g_jitter_used = false;
  g_jit_uploads = 0;
  g_jitter_on = g_resolved_last && g_bb_w && g_bb_h;
  if (g_jitter_on) {
    uint32_t i = g_seq++ % kPhases + 1;
    g_jx_px = (float)(halton(i, 2) - 0.5) * g_conf.jitter;
    g_jy_px = (float)(halton(i, 3) - 0.5) * g_conf.jitter;
    g_jx = 2.0f * g_jx_px / g_bb_w;
    g_jy = -2.0f * g_jy_px / g_bb_h;
  } else {
    g_jx = g_jy = g_jx_px = g_jy_px = 0;
  }
}

void hp_taa_before_reset(void* device) {
  if (!g_on || device != g_r.dev) return;
  release_default_pool();
  g_r.target_fails = 0;
  // The device's state goes back to its defaults: no jittered register (Present set them back already), no bias,
  // nothing bound. The shadow keeps the game's last values (the game uploads again what it needs).
  memset(g_jit_id, 0, sizeof g_jit_id);
  g_jit_count = 0;
  memset(g_game_bias, 0, sizeof g_game_bias);
  g_bias_on = false;
  g_bb = nullptr;
  g_bb_w = g_bb_h = 0;
  g_rt0_scene = false;
  g_rt0 = nullptr;
  g_scene_surf = nullptr;
  g_ds_intz = nullptr;
  g_tex0 = nullptr;
  g_tex4 = nullptr;
  g_zc_bound = false;
  g_zc_frame = 0;
  g_depth = nullptr;
  g_cur_vs = VsInfo();
  g_cur_vs_ptr = nullptr;
  g_cam_reg = -1;
  g_cam_reg_other = 0;
  g_scope = false;
  g_jitter_on = false;
  g_resolved_last = false;
}
