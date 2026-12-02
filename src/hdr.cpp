// HDR output (conf hdr, hdr_ready, hdr_peak, hdr_paper_white, hdr_hud, hdr_highlights, hdr_shadows, hdr_frame_limit,
// hdr_trust; plan from the owner's Back on Air (Split/Second) hdr.cpp, its swap chain switch and output pass).
//
// This game's frame is 8-bit before its final composite (the lit scene is A8R8G8B8, docs/taa-plan.md), so there is
// no clipped light to win back from a float target. The light above paper white is an inverse tone map of the
// finished scene: the brightest parts of the 3D picture are stretched toward the display's peak, the HUD and menus
// stay flat at their own white.
//
// The frame, with hdr on and an HDR10 swap chain (nothing of the game's own chain changes):
//   A. d3d.cpp creates and resets the device with an A2R10G10B10 back buffer (the game's own format when that is
//      refused, or when the d3d9 is Windows' own: it has no HDR output). The game sees its own format in its
//      parameters.
//   B. The scene copy: right after the game's final composite draw (rhooks.cpp, after SMAA at the same split) the
//      back buffer is copied. Everything drawn after it is UI.
//   C. The frame's measure, three small passes before the output pass (below).
//   D. The output pass, in the Present wrap after the settings menu: every pixel is the finished frame's own light
//      times one smooth factor: HUD white where something was drawn over the scene, paper white and the highlights'
//      gain where the pixel still is the scene (or the scene under the menu's black wash). BT.2020, PQ. A frame with
//      no composite draw (front end, loading) goes out flat at HUD white.
//
// What keeps a wrong scene/HUD decision from showing (as the recordings read, the takedown camera draws its flash,
// vignette and bars after the split: with a hard per-pixel switch most of the frame went flat and the rest came out
// as white blotches):
//   * The light always comes from the finished frame, never from the scene copy: the copy only says how much to
//     trust a pixel. A wrong decision changes a pixel's level, it cannot bring back detail that is not on screen.
//   * Trust, once a frame: the share of the screen that differs from the scene copy (the settings menu's panel left
//     out). A race's HUD is about a seventh of the screen (estimated from a recording; hdr_log shows it); from
//     hdr_trust (0.25) to 1.6 times that (0.4) the highlights fade out for the whole frame, and it goes out flat
//     at HUD white as the front end does. Lost in the same frame, won back over about a second. So a takedown
//     camera's flash frames, and any other screen-wide overlay, are the SDR picture: steady, nothing above HUD
//     white. Black bars alone (0.3) keep most of the highlights.
//   * Per pixel the scene is what equals the copy (to 1 code of 255, gone at 6: the scene's own pixels are the
//     copy's to the bit) and has such pixels around it: HUD that only looks like the scene behind it stays HUD.
//
// The highlights' curve: the gain of a pixel is 1 + boost * Shape(v), v the code of its brightest channel (hue and
// saturation kept: a red tail light stays red), boost = (peak / paper white - 1) * hdr_highlights. Shape is 0 up to
// code 128 and 1 - (1 - t^4)^2 above it (t from 0 at code 128 to 1 at 255): it leaves the knee without a bend,
// does most of its work between codes 200 and 245, and is flat at the top, so the last codes below white keep the
// picture's own contrast and full white lands exactly on the target, below the peak unless hdr_highlights is 1
// (the old t^2 curve was steepest at white: 9 times the SDR picture's slope there on the Deck, now 3, the gain
// itself). On the Deck at 0.5: code 200 is 165 nits (117 in SDR), 220 285, 240 476, 255 608.
//
// Bright frames (a takedown's white flash, snow, a tunnel exit): the measure also holds the frame's mean light and
// what the highlights add to it, and the gain is cut so the mean stays at hdr_frame_limit paper whites (1 = the SDR
// picture's full white; the metadata's MaxFALL; a limit above 1 is cut to the display's full-frame light). The cut
// is in the same frame; it is let go over about half a second (no pumping).
//
// The swap chain: DXVK's ID3D9VkExtSwapchain (queried from the implicit swap chain, DXVK 2.3 or later) switches it to
// HDR10 ST 2084 when the surface offers it (Steam Deck OLED or an HDR display with HDR on in Game Mode). Not offered
// (an SDR display, HDR off, Desktop Mode, not DXVK): the 10-bit back buffer goes out as sRGB and no pass runs: the SDR
// picture, silently; it is asked again every 120 frames.
// The calibration screen (menu.cpp): the output pass draws two patterns into boxes the menu leaves black: a disc at
// the peak setting on a 10000-nit surround (raise PEAK until the disc just disappears) and a paper white card beside
// an 18 % grey one.
//
// Test aids: hdr_force = true runs the pass without an HDR swap chain (PQ codes on an SDR screen, for read-backs);
// the test-aid command `hdr readback` logs what the back buffer holds after the pass and the frame's measure;
// hdr_log = true logs the measure twice a second (the differing share, trust, gain, mean light).
#include <windows.h>
#include <d3d9.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include "common.h"

// COM interfaces outside the anonymous namespace (inside it GCC may turn the calls into pure-virtual calls).
struct IHdrBuffer {  // ID3DXBuffer
  virtual HRESULT __stdcall QueryInterface(REFIID, void**) = 0;
  virtual ULONG __stdcall AddRef() = 0;
  virtual ULONG __stdcall Release() = 0;
  virtual void* __stdcall GetBufferPointer() = 0;
  virtual DWORD __stdcall GetBufferSize() = 0;
};
struct HdrMetadata {  // VkHdrMetadataEXT
  uint32_t sType;     // VK_STRUCTURE_TYPE_HDR_METADATA_EXT = 1000105000
  const void* pNext;
  float red[2], green[2], blue[2], white[2];
  float maxLuminance, minLuminance, maxContentLightLevel, maxFrameAverageLightLevel;
};
struct HdrOutputDesc {  // D3D9VkExtOutputMetadata
  float red[2], green[2], blue[2], white[2];
  float minLuminance, maxLuminance, maxFullFrameLuminance;
};
struct IHdrSwapchain : IUnknown {  // DXVK's ID3D9VkExtSwapchain (d3d9_interfaces.h), this order since v2.3
  virtual BOOL __stdcall CheckColorSpaceSupport(uint32_t colour_space) = 0;
  virtual HRESULT __stdcall SetColorSpace(uint32_t colour_space) = 0;
  virtual HRESULT __stdcall SetHDRMetaData(const HdrMetadata* metadata) = 0;
  virtual HRESULT __stdcall GetCurrentOutputDesc(HdrOutputDesc* desc) = 0;
  virtual void __stdcall UnlockAdditionalFormats() = 0;
};

namespace {

const GUID kIidVkExtSwapchain = {0x13776e93, 0x4aa9, 0x430a, {0xa4, 0xec, 0xfe, 0x9e, 0x28, 0x11, 0x81, 0xd5}};
constexpr uint32_t kCsSrgb = 0, kCsHdr10 = 1000104008;  // VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, _HDR10_ST2084_EXT

// ------------------------------------------------------------------------------------------------ settings

bool g_ready = false;          // hdr or hdr_ready at start (known exe): 10-bit back buffer, the passes can run
volatile LONG g_on = 0;        // the HDR row (live)
bool g_force = false;          // hdr_force: the pass without an HDR swap chain
volatile float g_peak = 0, g_paper = 240, g_hud = 0, g_highlights = 0.5f, g_shadows = 1;
volatile float g_frame_limit = 1;  // the frame's mean light at most, in paper whites (0: no limit)
volatile float g_trust = 0.25f;    // the differing share of the screen where the highlights start to fade
volatile LONG g_log = 0;           // hdr_log: the frame's measure logged twice a second
volatile LONG g_md_dirty = 1;  // peak or paper white changed: metadata sent again
volatile LONG g_calibrating = 0;
volatile LONG g_readback = 0;

bool g_ten_bit = false;     // the device's back buffer is A2R10G10B10
bool g_active = false;      // the swap chain is HDR10
bool g_described = false, g_no_ext = false;
volatile LONG g_offered = -1;  // -1 not asked, 0 not offered, 1 offered
float g_display_peak = 0;   // what the swap chain says of the display (0: not known)
float g_display_full = 0;   // ... and of a full white frame (0: not known)
uint32_t g_frame = 0, g_next_try = 0;
int g_failures = 0;
bool g_broken = false;      // the pass failed again and again: HDR off for this run
bool g_split_done = false;  // the scene copy is this frame's
int g_more_splits = 0;      // composite draws on the back buffer after it in this frame (logged with the measure)

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

bool handheld() {
  char v[8] = {};
  return GetEnvironmentVariableA("SteamDeck", v, sizeof v) && v[0] == '1';
}

void levels(float* peak, float* paper, float* hud) {
  const float pw = clampf(g_paper, 80.0f, 1000.0f);
  const float hw = g_hud >= 10.0f ? clampf(g_hud, 80.0f, 1000.0f) : 0.8f * pw;
  float pk = g_peak >= 10.0f ? (float)g_peak : (g_display_peak > 0.0f ? g_display_peak : 1000.0f);
  pk = std::max(pk, std::max(pw, hw));
  *peak = std::min(pk, 10000.0f);
  *paper = pw;
  *hud = hw;
}

// The frame's mean light at most, in paper whites (0: no limit). The display's full-frame light only cuts a limit
// above 1: a white SDR frame is paper white whatever the limit, and a display may report nonsense.
float frame_limit() {
  if (g_frame_limit <= 0.0f) return 0.0f;
  float peak, paper, hud;
  levels(&peak, &paper, &hud);
  const float l = clampf(g_frame_limit, 0.5f, 4.0f);
  return g_display_full > 0.0f ? std::min(l, std::max(g_display_full / paper, 1.0f)) : l;
}

// ------------------------------------------------------------------------------------------------ shaders

const char kQuadVs[] = R"(
void main(float4 p : POSITION, float2 t : TEXCOORD0, out float4 op : POSITION, out float2 ot : TEXCOORD0) {
  op = p; ot = t;
}
)";

// Shared by the measure and the output pass (put before their text), so both decide alike.
const char kSharedPs[] = R"(
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
// How much of a pixel something drawn after the split covers (0: the scene as it was, 1: HUD): the largest
// difference of a channel between the frame and the scene under the menu's wash, on a smooth ramp from 1 to 6
// codes of 255. Narrow on purpose: the scene's own pixels are the copy's to the bit, and a wider ramp takes HUD
// that is merely like the scene behind it (the mirror's sky over the sky) for the scene.
float Cover(float3 c, float3 s, float wash) {
  float3 d = abs(c - s * wash);
  return smoothstep(1.0 / 255.0, 6.0 / 255.0, max(d.r, max(d.g, d.b)) / wash);
}
// The highlights' share of the boost at code v of the brightest channel: 0 up to half, 1 - (1 - t^4)^2 above.
float Shape(float v) {
  float t = saturate(v * 2.0 - 1.0);
  t *= t;
  t *= t;
  return t * (2.0 - t);
}
)";

// Samplers: 0 the back buffer's copy (the finished frame), 1 the scene copy (the frame at the scene/UI split).
const char kOutPs[] = R"(
sampler2D picture : register(s0);
sampler2D scene : register(s1);
sampler2D frame : register(s2);  // 1x1, the frame's measure (kGainPs): r the highlights' gain, g trust
float4 a : register(c0);    // paper white / 10000 nits, HUD white / 10000 nits, peak / paper white, the boost
float4 b : register(c1);    // shadows' power, 1 = scene copy valid, the menu's wash (1 = none), 1 = patterns
float4 win : register(c2);  // x: the back buffer's width / height, y: 1 = measure valid, z: wash^-2.2
float4 px : register(c3);   // xy: one pixel in texture coordinates
// The calibration screen's boxes, in fractions of the screen from its top left (menu.cpp has the same numbers).
static const float4 kPeakPanel = float4(0.06, 0.24, 0.46, 0.70);
static const float4 kPaperPanel = float4(0.54, 0.24, 0.94, 0.70);
bool InBox(float2 w, float4 box) { return w.x >= box.x && w.x < box.z && w.y >= box.y && w.y < box.w; }
// The patterns, in units of 10000 nits; -1 outside them. Left: a disc at the peak setting on a surround at 10000
// nits (what the display clips to its real peak). Right: a card at paper white beside one at 18 % of it.
float Pattern(float2 w) {
  float paper = a.x, peak = a.z * a.x;
  float r = -1.0;
  if (InBox(w, kPeakPanel)) {
    float2 centre = float2(0.5 * (kPeakPanel.x + kPeakPanel.z), 0.5 * (kPeakPanel.y + kPeakPanel.w));
    float2 d = (w - centre) * float2(win.x, 1.0);
    r = length(d) < 0.17 ? peak : 1.0;
  }
  if (InBox(w, kPaperPanel)) {
    float u = (w.x - kPaperPanel.x) / (kPaperPanel.z - kPaperPanel.x);
    r = u < 0.56 ? paper : (u >= 0.60 ? 0.18 * paper : 0.0);
  }
  return r;
}
float3 Pq(float3 n) {
  float3 m = pow(saturate(n), 0.1593017578125);
  return pow((0.8359375 + 18.8515625 * m) / (1.0 + 18.6875 * m), 78.84375);
}
// 1: the frame still is the scene at `at` (a pixel centre).
float IsScene(float2 at) {
  return 1.0 - Cover(tex2Dlod(picture, float4(at, 0, 0)).rgb, tex2Dlod(scene, float4(at, 0, 0)).rgb, b.z);
}
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float3 c = max(tex2Dlod(picture, float4(uv, 0, 0)).rgb, 0.0);
  float3 l = pow(c, 2.2);
  float white = a.y;  // HUD, menus, frames without a scene
  if (b.y > 0.5) {
    // w: how much of the pixel is the scene, and how far this frame's split is trusted. The scene: the pixel is,
    // and three of four around it (a pinwheel, two pixels away) are; so a HUD pixel that happens to have the
    // colour of the scene behind it stays HUD (specks and thin lines of highlight in the mirror), and the scene
    // gives up one pixel beside the HUD. With w the pixel's white goes from HUD white to paper white, the
    // highlights' gain comes in (cut by the frame's limit), and the darks below mid grey get deeper. All of it
    // scales the frame's own light, whatever was drawn after the split.
    float4 f = tex2Dlod(frame, float4(0.5, 0.5, 0, 0));
    float gain = win.y > 0.5 ? f.r : 1.0;
    float trust = win.y > 0.5 ? f.g : 1.0;
    float around = IsScene(uv + px.xy * float2(-2.0, -1.0)) + IsScene(uv + px.xy * float2(2.0, 1.0)) +
                   IsScene(uv + px.xy * float2(1.0, -2.0)) + IsScene(uv + px.xy * float2(-1.0, 2.0));
    float w = IsScene(uv) * saturate(around - 2.0) * trust;
    float y = max(dot(l, kLuma) * win.z, 1e-6);
    l *= lerp(1.0, pow(y / 0.18, lerp(b.x, 1.0, smoothstep(0.09, 0.18, y)) - 1.0), w);
    white = lerp(a.y, a.x, w) + a.x * a.w * gain * w * Shape(max(c.r, max(c.g, c.b)) / b.z);
  }
  float3 nits = l * white;
  if (b.w > 0.5) {
    float p = Pattern(uv);
    if (p >= 0.0) nits = p;
  }
  float3 o = float3(dot(nits, float3(0.6274, 0.3293, 0.0433)), dot(nits, float3(0.0691, 0.9195, 0.0114)),
                    dot(nits, float3(0.0164, 0.0880, 0.8956)));
  return float4(Pq(o), 1.0);
}
)";

// The frame's measure, in three small passes into float targets. 1: the frame and the scene copy -> 64x64 (16
// linear taps a texel, a 256x256 grid of 2x2 averages). r: the frame's light without highlights, g: what the
// highlights add per unit of boost (both in paper whites, as the output pass makes them), b: the cover outside the
// settings menu's panel, a: 1 outside that panel.
const char kMeasurePs[] = R"(
sampler2D picture : register(s0);
sampler2D scene : register(s1);
float4 k : register(c0);      // x: the menu's wash (1 = none)
float4 panel : register(c1);  // the menu's panel in fractions of the screen: x0, y0, x1, y1 (zeros: none)
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float4 acc = 0.0;
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) {
      float2 at = uv + (float2(i, j) - 1.5) / 256.0;
      float3 c = max(tex2Dlod(picture, float4(at, 0, 0)).rgb, 0.0);
      float over = Cover(c, tex2Dlod(scene, float4(at, 0, 0)).rgb, k.x);
      float y = dot(pow(c, 2.2), kLuma);
      float outside = (at.x >= panel.x && at.x < panel.z && at.y >= panel.y && at.y < panel.w) ? 0.0 : 1.0;
      acc += float4(y, y * (1.0 - over) * Shape(max(c.r, max(c.g, c.b)) / k.x), over * outside, outside);
    }
  return acc / 16.0;
}
)";
// 2: 64x64 -> 8x8 (16 linear taps on texel borders: each 8x8 block averaged).
const char kBoxPs[] = R"(
sampler2D src : register(s0);
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float4 acc = 0.0;
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) acc += tex2Dlod(src, float4(uv + (float2(i, j) * 2.0 - 3.0) / 64.0, 0, 0));
  return acc / 16.0;
}
)";
// 3: 8x8 -> 1x1. Trust: 1 while the differing share of the screen is below q.x, 0 from q.y. The gain: the share of
// the boost that keeps the frame's mean at the limit (mean = s.r + boost * trust * gain * s.g). Both fall at once
// (they are this frame's measure) and rise a step each frame. r gain, g trust, b the differing share, a the mean.
const char kGainPs[] = R"(
sampler2D lum : register(s0);
sampler2D prev : register(s1);
float4 k : register(c0);  // the boost, the limit in paper whites, the gain's release step, 1 = prev valid
float4 q : register(c1);  // the differing share where trust starts to fall, where it is gone, trust's release step
float4 main(float2 uv : TEXCOORD0) : COLOR {
  float4 s = 0.0;
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) s += tex2Dlod(lum, float4((float2(i, j) * 2.0 + 1.0) / 8.0, 0, 0));
  s /= 16.0;
  float differs = s.b / max(s.a, 0.001);
  float trust = 1.0 - smoothstep(q.x, q.y, differs);
  float4 last = tex2Dlod(prev, float4(0.5, 0.5, 0, 0));
  float last_gain = k.w > 0.5 ? last.r : 1.0;
  float last_trust = k.w > 0.5 ? last.g : 1.0;
  trust = trust < last_trust ? trust : lerp(last_trust, trust, q.z);
  float gain = saturate((k.y - s.r) / max(s.g * k.x * trust, 1e-4));
  gain = gain < last_gain ? gain : lerp(last_gain, gain, k.z);
  return float4(saturate(gain), saturate(trust), differs, s.r);
}
)";

using CompileFn = HRESULT(WINAPI*)(const char* src, UINT len, const void* defines, void* include, const char* entry,
                                   const char* profile, DWORD flags, IHdrBuffer** code, IHdrBuffer** errors,
                                   void** table);

IHdrBuffer* compile(const std::string& text, const char* profile) {
  const char* src = text.c_str();
  static CompileFn fn = [] {
    HMODULE m = GetModuleHandleA("d3dx9_42.dll");
    if (!m) m = LoadLibraryA("d3dx9_42.dll");
    return m ? (CompileFn)(void*)GetProcAddress(m, "D3DXCompileShader") : nullptr;
  }();
  if (!fn) {
    hp_log("[hdr] d3dx9_42.dll!D3DXCompileShader not found");
    return nullptr;
  }
  IHdrBuffer *code = nullptr, *errors = nullptr;
  HRESULT hr = fn(src, (UINT)strlen(src), nullptr, nullptr, "main", profile, 1u << 15, &code, &errors, nullptr);
  if (FAILED(hr) || !code) {
    std::string msg = errors ? std::string((const char*)errors->GetBufferPointer(), errors->GetBufferSize()) : "";
    if (msg.size() > 600) msg.resize(600);
    hp_log("[hdr] shader (%s) did not compile (0x%08lX): %s", profile, (unsigned long)hr, msg.c_str());
    if (errors) errors->Release();
    if (code) code->Release();
    return nullptr;
  }
  if (errors) errors->Release();
  return code;
}

struct Res {
  IDirect3DDevice9* dev = nullptr;
  bool failed = false;
  IDirect3DVertexDeclaration9* decl = nullptr;
  IDirect3DVertexShader9* vs = nullptr;
  IDirect3DPixelShader9* ps = nullptr;
  IDirect3DPixelShader9 *ps_measure = nullptr, *ps_box = nullptr, *ps_gain = nullptr;  // nullptr: no measure
  // Default pool (released before Reset).
  UINT w = 0, h = 0;
  IDirect3DTexture9* copy = nullptr;   // the finished frame, for the output pass to read
  IDirect3DTexture9* scene = nullptr;  // the frame at the scene/UI split
  IDirect3DStateBlock9* sb = nullptr;
  int target_fails = 0;
  IDirect3DTexture9 *lum64 = nullptr, *lum8 = nullptr, *gain[2] = {};  // the measure's (A16B16G16R16F)
  int gain_at = 0;          // gain[gain_at] holds the last frame's measure (gain, trust, differing share, mean)
  bool gain_valid = false;  // ... and it is one
  bool small_failed = false;
  double last_ms = 0;
} g_r;

template <typename T>
void safe_release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

void release_default_pool() {
  safe_release(g_r.copy);
  safe_release(g_r.scene);
  safe_release(g_r.sb);
  safe_release(g_r.lum64);
  safe_release(g_r.lum8);
  safe_release(g_r.gain[0]);
  safe_release(g_r.gain[1]);
  g_r.gain_valid = false;
  g_r.w = g_r.h = 0;
}

bool ensure_shaders(IDirect3DDevice9* d) {
  if (g_r.dev != d) {
    g_r = Res();  // another device: the old one's objects are abandoned with it
    g_r.dev = d;
  }
  if (g_r.failed) return false;
  if (g_r.ps) return true;
  static const D3DVERTEXELEMENT9 kDecl[] = {
      {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
      {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
      D3DDECL_END()};
  const double t0 = hp_now_ms();
  bool ok = SUCCEEDED(d->CreateVertexDeclaration(kDecl, &g_r.decl));
  IHdrBuffer* vs = ok ? compile(kQuadVs, "vs_3_0") : nullptr;
  IHdrBuffer* ps = vs ? compile(std::string(kSharedPs) + kOutPs, "ps_3_0") : nullptr;
  ok = vs && ps && SUCCEEDED(d->CreateVertexShader((const DWORD*)vs->GetBufferPointer(), &g_r.vs)) &&
       SUCCEEDED(d->CreatePixelShader((const DWORD*)ps->GetBufferPointer(), &g_r.ps));
  if (vs) vs->Release();
  if (ps) ps->Release();
  if (!ok) {
    safe_release(g_r.decl);
    safe_release(g_r.vs);
    safe_release(g_r.ps);
    g_r.failed = true;
    hp_log("[hdr] the output shaders could not be made: no HDR pass on this device");
    return false;
  }
  IHdrBuffer* m = compile(std::string(kSharedPs) + kMeasurePs, "ps_3_0");
  IHdrBuffer* x = m ? compile(kBoxPs, "ps_3_0") : nullptr;
  IHdrBuffer* gn = x ? compile(kGainPs, "ps_3_0") : nullptr;
  if (!(gn && SUCCEEDED(d->CreatePixelShader((const DWORD*)m->GetBufferPointer(), &g_r.ps_measure)) &&
        SUCCEEDED(d->CreatePixelShader((const DWORD*)x->GetBufferPointer(), &g_r.ps_box)) &&
        SUCCEEDED(d->CreatePixelShader((const DWORD*)gn->GetBufferPointer(), &g_r.ps_gain)))) {
    safe_release(g_r.ps_measure);
    safe_release(g_r.ps_box);
    safe_release(g_r.ps_gain);
    hp_log("[hdr] the measure's shaders could not be made: no trust in the split, bright frames are not limited");
  }
  for (IHdrBuffer* b : {m, x, gn})
    if (b) b->Release();
  hp_log("[hdr] output shaders compiled in %.0f ms", hp_now_ms() - t0);
  return true;
}

bool make_target(IDirect3DDevice9* d, UINT w, UINT h, IDirect3DTexture9** out) {
  return SUCCEEDED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A2R10G10B10, D3DPOOL_DEFAULT, out, nullptr));
}

bool ensure_targets(IDirect3DDevice9* d, UINT w, UINT h) {
  if (g_r.copy && g_r.w == w && g_r.h == h) return true;
  if (g_r.target_fails >= 60) return false;
  release_default_pool();
  bool ok = make_target(d, w, h, &g_r.copy) && make_target(d, w, h, &g_r.scene) &&
            SUCCEEDED(d->CreateStateBlock(D3DSBT_ALL, &g_r.sb));
  if (!ok) {
    release_default_pool();
    if (++g_r.target_fails <= 3) hp_log("[hdr] targets could not be made at %ux%u", w, h);
    return false;
  }
  g_r.target_fails = 0;
  if (g_r.ps_gain && !g_r.small_failed) {
    auto f16 = [&](UINT n, IDirect3DTexture9** out) {
      return SUCCEEDED(d->CreateTexture(n, n, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, out,
                                        nullptr));
    };
    if (!(f16(64, &g_r.lum64) && f16(8, &g_r.lum8) && f16(1, &g_r.gain[0]) && f16(1, &g_r.gain[1]))) {
      safe_release(g_r.lum64);
      safe_release(g_r.lum8);
      safe_release(g_r.gain[0]);
      safe_release(g_r.gain[1]);
      g_r.small_failed = true;
      hp_log("[hdr] the measure's targets could not be made: no trust in the split, bright frames are not limited");
    }
  }
  g_r.w = w;
  g_r.h = h;
  hp_log("[hdr] targets made at %ux%u", w, h);
  return true;
}

// Back buffer 0 when it is the 10-bit one and has no multisampling (AddRef'd), else nullptr.
IDirect3DSurface9* back_buffer(IDirect3DDevice9* d, D3DSURFACE_DESC* desc) {
  IDirect3DSurface9* bb = nullptr;
  if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return nullptr;
  if (FAILED(bb->GetDesc(desc)) || desc->Format != D3DFMT_A2R10G10B10 ||
      desc->MultiSampleType != D3DMULTISAMPLE_NONE) {
    bb->Release();
    return nullptr;
  }
  return bb;
}

// ------------------------------------------------------------------------------------------------ swap chain

IHdrSwapchain* extension(IDirect3DDevice9* d) {
  IDirect3DSwapChain9* sc = nullptr;
  if (FAILED(d->GetSwapChain(0, &sc)) || !sc) return nullptr;
  IHdrSwapchain* ext = nullptr;
  if (FAILED(sc->QueryInterface(kIidVkExtSwapchain, (void**)&ext))) ext = nullptr;
  sc->Release();
  return ext;
}

void send_metadata(IHdrSwapchain* ext) {
  float peak, paper, hud;
  levels(&peak, &paper, &hud);
  HdrMetadata md = {};
  md.sType = 1000105000;
  md.red[0] = 0.708f, md.red[1] = 0.292f, md.green[0] = 0.170f, md.green[1] = 0.797f;
  md.blue[0] = 0.131f, md.blue[1] = 0.046f, md.white[0] = 0.3127f, md.white[1] = 0.3290f;
  const float fall = frame_limit() > 0.0f ? std::min(frame_limit() * paper, peak) : peak;
  md.maxLuminance = peak, md.minLuminance = 0, md.maxContentLightLevel = peak, md.maxFrameAverageLightLevel = fall;
  HRESULT hr = ext->SetHDRMetaData(&md);
  hp_log("[hdr] metadata: BT.2020, peak %.0f nits, paper white %.0f, HUD %.0f (0x%08lX)", peak, paper, hud,
         (unsigned long)hr);
}

void describe(IDirect3DDevice9* d) {
  g_described = true;
  IHdrSwapchain* ext = extension(d);
  if (!ext) {
    g_no_ext = true;
    InterlockedExchange(&g_offered, 0);
    hp_log("[hdr] DXVK's swap chain extension is not there (not DXVK, or older than 2.3): no HDR output; the SDR "
           "picture");
    return;
  }
  const BOOL offered = ext->CheckColorSpaceSupport(kCsHdr10);
  HdrOutputDesc od = {};
  const HRESULT hr = ext->GetCurrentOutputDesc(&od);
  InterlockedExchange(&g_offered, offered ? 1 : 0);
  hp_log("[hdr] DXVK's swap chain extension is there; HDR10 %s; display (0x%08lX): %.2f to %.0f nits, full frame %.0f",
         offered ? "offered" : "not offered (an SDR display, or HDR switched off)", (unsigned long)hr, od.minLuminance,
         od.maxLuminance, od.maxFullFrameLuminance);
  ext->Release();
}

void deactivate(IDirect3DDevice9* d, const char* why) {
  if (!g_active) return;
  g_active = false;
  HRESULT hr = E_FAIL;
  if (IHdrSwapchain* ext = extension(d)) {
    hr = ext->SetColorSpace(kCsSrgb);
    ext->Release();
  }
  hp_log("[hdr] HDR10 off (%s): swap chain back to sRGB (0x%08lX)", why, (unsigned long)hr);
}

void try_activate(IDirect3DDevice9* d) {
  g_next_try = g_frame + 120;
  if (g_no_ext) return;
  IHdrSwapchain* ext = extension(d);
  if (!ext) return;
  const BOOL offered = ext->CheckColorSpaceSupport(kCsHdr10);
  if (offered != (g_offered == 1)) {
    InterlockedExchange(&g_offered, offered ? 1 : 0);
    hp_log("[hdr] HDR10 %s now", offered ? "offered" : "not offered");
  }
  if (offered) {
    HdrOutputDesc od = {};
    if (SUCCEEDED(ext->GetCurrentOutputDesc(&od)) && od.maxLuminance >= 200 && od.maxLuminance <= 10000) {
      g_display_peak = od.maxLuminance;
      g_display_full = od.maxFullFrameLuminance >= 80 && od.maxFullFrameLuminance <= od.maxLuminance
                           ? od.maxFullFrameLuminance : 0.0f;
    }
    const HRESULT hr = ext->SetColorSpace(kCsHdr10);
    if (SUCCEEDED(hr)) {
      g_active = true;
      float peak, paper, hud;
      levels(&peak, &paper, &hud);
      hp_log("[hdr] HDR10 on: swap chain colour space ST 2084 (0x%08lX); display peak %s%.0f nits", (unsigned long)hr,
             g_display_peak > 0 ? "" : "not known, taken as ", g_display_peak > 0 ? g_display_peak : 1000.0f);
      send_metadata(ext);
      InterlockedExchange(&g_md_dirty, 0);
    } else {
      static int said = 0;
      if (said++ < 3) hp_log("[hdr] SetColorSpace(HDR10) failed (0x%08lX); the SDR picture", (unsigned long)hr);
    }
  }
  ext->Release();
}

// ------------------------------------------------------------------------------------------------ the passes

struct Vertex {
  float x, y, z, w, u, v;
};

void sampler(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t, bool linear = false) {
  d->SetTexture(s, t);
  d->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
  d->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
  d->SetSamplerState(s, D3DSAMP_MINFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
  d->SetSamplerState(s, D3DSAMP_MAGFILTER, linear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
  d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
  d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
}

// A full-target quad into level 0 of `t` with pixel shader `ps` (the render states are the output pass's).
bool small_pass(IDirect3DDevice9* d, IDirect3DTexture9* t, UINT n, IDirect3DPixelShader9* ps) {
  IDirect3DSurface9* s = nullptr;
  if (FAILED(t->GetSurfaceLevel(0, &s)) || !s) return false;
  bool ok = SUCCEEDED(d->SetRenderTarget(0, s));
  s->Release();
  if (!ok) return false;
  d->SetPixelShader(ps);
  const float dx = -1.0f / n, dy = 1.0f / n;
  const Vertex q[4] = {{-1 + dx, 1 + dy, 0, 1, 0, 0},
                       {1 + dx, 1 + dy, 0, 1, 1, 0},
                       {-1 + dx, -1 + dy, 0, 1, 0, 1},
                       {1 + dx, -1 + dy, 0, 1, 1, 1}};
  return SUCCEEDED(d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vertex)));
}

// The measure's passes (the scene copy and the frame's copy are this frame's). True: gain[gain_at] holds this
// frame's measure.
bool measure(IDirect3DDevice9* d, float boost, float wash) {
  if (!g_r.ps_gain || !g_r.gain[0] || !g_r.gain[1] || !g_r.lum64 || !g_r.lum8) return false;
  const double now = hp_now_ms();
  const double dt = g_r.last_ms > 0 ? std::min(std::max(now - g_r.last_ms, 1.0), 250.0) : 16.7;
  g_r.last_ms = now;
  float m[8] = {wash, 0, 0, 0};
  hp_menu_panel(m + 4);
  d->SetPixelShaderConstantF(0, m, 2);
  sampler(d, 0, g_r.copy, true);
  sampler(d, 1, g_r.scene, true);
  bool ok = small_pass(d, g_r.lum64, 64, g_r.ps_measure);
  d->SetTexture(1, nullptr);
  sampler(d, 0, g_r.lum64, true);
  ok = ok && small_pass(d, g_r.lum8, 8, g_r.ps_box);
  const float limit = frame_limit(), fade = clampf(g_trust, 0.05f, 1.0f);
  const float k[8] = {boost, limit > 0.0f ? limit : 1e6f, 1.0f - (float)exp(-dt / 500.0), g_r.gain_valid ? 1.0f : 0.0f,
                      fade, 1.6f * fade, 1.0f - (float)exp(-dt / 700.0), 0};
  d->SetPixelShaderConstantF(0, k, 2);
  sampler(d, 0, g_r.lum8, true);
  sampler(d, 1, g_r.gain[g_r.gain_at]);
  ok = ok && small_pass(d, g_r.gain[g_r.gain_at ^ 1], 1, g_r.ps_gain);
  d->SetTexture(1, nullptr);
  if (!ok) {
    g_r.gain_valid = false;
    return false;
  }
  g_r.gain_at ^= 1;
  g_r.gain_valid = true;
  return true;
}

// The output pass over `bb`. False: nothing was written.
bool output(IDirect3DDevice9* d, IDirect3DSurface9* bb, const D3DSURFACE_DESC& desc, bool scene_valid) {
  if (!ensure_shaders(d) || !ensure_targets(d, desc.Width, desc.Height)) return false;
  IDirect3DSurface9* copy = nullptr;
  if (FAILED(g_r.copy->GetSurfaceLevel(0, &copy)) || !copy) return false;
  bool ok = false;
  hp_aa_own(true);
  IDirect3DSurface9 *rt0 = nullptr, *ds = nullptr;
  d->GetRenderTarget(0, &rt0);
  d->GetDepthStencilSurface(&ds);
  const bool captured = SUCCEEDED(g_r.sb->Capture());
  if (captured && SUCCEEDED(d->StretchRect(bb, nullptr, copy, nullptr, D3DTEXF_NONE)) &&
      SUCCEEDED(d->BeginScene())) {
    d->SetRenderTarget(0, bb);
    d->SetDepthStencilSurface(nullptr);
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
    for (DWORD s = 1; s < 8; ++s) d->SetTexture(s, nullptr);
    float peak, paper, hud;
    levels(&peak, &paper, &hud);
    const float room = peak / paper;
    const float boost = (room - 1.0f) * clampf(g_highlights, 0.0f, 1.0f);
    const float wash = hp_menu_wash();
    const bool scene = scene_valid && wash > 0.01f;  // the calibration screen's wash leaves nothing of it
    const bool measured = scene && measure(d, boost, wash);
    if (!measured) g_r.gain_valid = false;  // a rise starts from the measure again
    d->SetRenderTarget(0, bb);
    d->SetPixelShader(g_r.ps);
    sampler(d, 0, g_r.copy);
    sampler(d, 1, scene ? g_r.scene : nullptr);
    sampler(d, 2, measured ? g_r.gain[g_r.gain_at] : nullptr);
    const bool patterns = g_calibrating != 0;
    const float k[16] = {paper / 10000.0f, hud / 10000.0f, room, boost,
                         clampf(g_shadows, 1.0f, 1.5f), scene ? 1.0f : 0.0f, scene ? wash : 1.0f, patterns ? 1.0f : 0.0f,
                         float(desc.Width) / float(desc.Height), measured ? 1.0f : 0.0f,
                         scene ? (float)pow(wash, -2.2) : 1.0f, 0,
                         1.0f / desc.Width, 1.0f / desc.Height, 0, 0};
    d->SetPixelShaderConstantF(0, k, 4);
    const float dx = -1.0f / desc.Width, dy = 1.0f / desc.Height;
    const Vertex q[4] = {{-1 + dx, 1 + dy, 0, 1, 0, 0},
                         {1 + dx, 1 + dy, 0, 1, 1, 0},
                         {-1 + dx, -1 + dy, 0, 1, 0, 1},
                         {1 + dx, -1 + dy, 0, 1, 1, 1}};
    ok = SUCCEEDED(d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vertex)));
    d->SetTexture(0, nullptr);
    d->SetTexture(1, nullptr);
    d->SetTexture(2, nullptr);
    if (rt0) d->SetRenderTarget(0, rt0);
    d->SetDepthStencilSurface(ds);
    d->EndScene();
  }
  if (captured) g_r.sb->Apply();
  safe_release(rt0);
  safe_release(ds);
  copy->Release();
  hp_aa_own(false);
  return ok;
}

double pq_nits(double v) {
  const double p = pow(v, 1.0 / 78.84375), n = (p > 0.8359375 ? p - 0.8359375 : 0.0) / (18.8515625 - 18.6875 * p);
  return 10000.0 * pow(n, 1.0 / 0.1593017578125);
}

float half_float(uint16_t h) {
  const int e = (h >> 10) & 31, m = h & 1023;
  const float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? 65504.0f : ldexpf((float)(m + 1024), e - 25);
  return h & 0x8000 ? -v : v;
}

// Test aid: this frame's measure read back from its 1x1 target and logged.
void log_measure(IDirect3DDevice9* d, bool scene_valid, int more_splits) {
  IDirect3DSurface9 *rt = nullptr, *sys = nullptr;
  D3DLOCKED_RECT lr = {};
  if (!scene_valid || !g_r.gain_valid || !g_r.gain[g_r.gain_at]) {
    hp_log("[hdr] measure: none (%s)", scene_valid ? "its passes did not run" : "no scene copy in this frame");
  } else if (SUCCEEDED(g_r.gain[g_r.gain_at]->GetSurfaceLevel(0, &rt)) && rt &&
             SUCCEEDED(d->CreateOffscreenPlainSurface(1, 1, D3DFMT_A16B16G16R16F, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
             SUCCEEDED(d->GetRenderTargetData(rt, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
    const uint16_t* h = (const uint16_t*)lr.pBits;
    hp_log("[hdr] measure: %.1f %% of the screen differs from the scene copy, trust %.2f, gain %.2f, mean light %.3f "
           "paper whites before the highlights; %d more composite draws after the copy",
           100.0f * half_float(h[2]), half_float(h[1]), half_float(h[0]), half_float(h[3]), more_splits);
    sys->UnlockRect();
  } else {
    hp_log("[hdr] measure: read back failed");
  }
  safe_release(sys);
  safe_release(rt);
}

// Test aid: what the swap chain gets (the brightest channel of each pixel as PQ light).
void readback(IDirect3DDevice9* d, IDirect3DSurface9* bb, const D3DSURFACE_DESC& desc) {
  IDirect3DSurface9* sys = nullptr;
  D3DLOCKED_RECT lr = {};
  if (FAILED(d->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) ||
      FAILED(d->GetRenderTargetData(bb, sys)) || FAILED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
    hp_log("[hdr] read back failed");
    safe_release(sys);
    return;
  }
  static uint32_t hist[1024];
  memset(hist, 0, sizeof hist);
  for (UINT y = 0; y < desc.Height; ++y) {
    const uint32_t* row = (const uint32_t*)((const unsigned char*)lr.pBits + y * lr.Pitch);
    for (UINT x = 0; x < desc.Width; ++x) {
      const uint32_t v = row[x];
      ++hist[std::max((v >> 20) & 1023, std::max((v >> 10) & 1023, v & 1023))];
    }
  }
  sys->UnlockRect();
  sys->Release();
  float peak, paper, hud;
  levels(&peak, &paper, &hud);
  const double px = double(desc.Width) * desc.Height;
  double sum = 0, over = 0;
  int top = 0, p999 = 0;
  for (int i = 0; i < 1024; ++i) {
    if (!hist[i]) continue;
    top = i;
    const double n = pq_nits(i / 1023.0);
    sum += n * hist[i];
    if (n > paper + 1) over += hist[i];
  }
  double acc = 0;
  for (int i = 1023; i >= 0; --i) {
    acc += hist[i];
    if (acc >= px / 1000.0) {
      p999 = i;
      break;
    }
  }
  hp_log("[hdr] read back (%s): highest %.0f nits (code %d), 99.9th percentile %.0f, mean %.1f; above paper white "
         "(%.0f): %.2f %%",
         g_active ? "HDR10" : "forced", pq_nits(top / 1023.0), top, pq_nits(p999 / 1023.0), sum / px, paper,
         100.0 * over / px);
}

std::string lower(std::string v) {
  for (char& c : v) c = (char)tolower((unsigned char)c);
  return v;
}

float conf_float(const char* key, float def) {
  std::string v = hp_conf(key);
  if (v.empty()) return def;
  char* e;
  double x = strtod(v.c_str(), &e);
  return e == v.c_str() ? def : (float)x;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ entry points

bool hp_hdr_init() {
  g_on = hp_conf_bool("hdr", false) ? 1 : 0;
  g_ready = hp_exe_known() && (g_on || hp_conf_bool("hdr_ready", true));
  g_force = hp_conf_bool("hdr_force", false);
  g_peak = conf_float("hdr_peak", 0);
  g_paper = conf_float("hdr_paper_white", handheld() ? 200.0f : 240.0f);
  g_hud = conf_float("hdr_hud", 0);
  g_highlights = conf_float("hdr_highlights", 0.5f);
  g_shadows = conf_float("hdr_shadows", 1.0f);
  g_frame_limit = conf_float("hdr_frame_limit", 1.0f);
  g_trust = conf_float("hdr_trust", 0.25f);
  g_log = hp_conf_bool("hdr_log", false) ? 1 : 0;
  if (g_ready)
    hp_log("[hdr] ready (hdr %s%s): 10-bit back buffer; peak %.0f (0 = the display's), paper white %.0f, HUD %.0f "
           "(0 = auto), highlights %.2f, shadows %.2f, frame limit %.2f, trust %.2f",
           g_on ? "on" : "off", g_force ? ", forced" : "", (float)g_peak, (float)g_paper, (float)g_hud,
           (float)g_highlights, (float)g_shadows, (float)g_frame_limit, (float)g_trust);
  else
    hp_log("[hdr] off (hdr_ready = false): the game's own back buffer");
  return g_ready;
}

// Windows' own d3d9 has no HDR output: the game keeps its format there. Under Wine (Proton) the 10-bit buffer is
// asked for; a d3d9 that is not DXVK simply never offers HDR10.
unsigned hp_hdr_backbuffer_format(void* d3d) {
  if (!g_ready || !d3d) return 0;
  HMODULE nt = GetModuleHandleA("ntdll.dll");
  if (nt && GetProcAddress(nt, "wine_get_version")) return D3DFMT_A2R10G10B10;
  HMODULE m = nullptr;
  void** vt = *(void***)d3d;
  char path[MAX_PATH], win[MAX_PATH];
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         (LPCSTR)vt, &m) && m) {
    const DWORD pn = GetModuleFileNameA(m, path, sizeof path);
    const UINT wn = GetSystemWindowsDirectoryA(win, sizeof win);
    if (pn && pn < sizeof path && wn && wn < sizeof win && pn > wn && !_strnicmp(path, win, wn) &&
        (path[wn] == '\\' || path[wn] == '/')) {
      static bool said = false;
      if (!said)
        hp_log("[hdr] this d3d9 is Windows' own: no HDR output through it; the back buffer keeps the game's format");
      said = true;
      g_ready = false;
      return 0;
    }
  }
  return D3DFMT_A2R10G10B10;
}

void hp_hdr_device(void* device, unsigned format) {
  g_ten_bit = g_ready && device && format == D3DFMT_A2R10G10B10;
  g_active = false;  // a new device or a Reset: the colour space is asked for again
  g_next_try = 0;
  g_split_done = false;
  if (g_ready && !g_ten_bit) hp_log("[hdr] the back buffer is not 10-bit (format %u): no HDR on this device", format);
}

void hp_hdr_before_reset(void* device) {
  if (device == g_r.dev) {
    release_default_pool();
    g_r.target_fails = 0;
  }
}

// rhooks.cpp, right after the game's final composite draw (and SMAA at the same split).
void hp_hdr_split(void* device) {
  if (!g_ten_bit || (!g_active && !(g_force && g_on))) return;
  IDirect3DDevice9* d = (IDirect3DDevice9*)device;
  D3DSURFACE_DESC desc;
  IDirect3DSurface9* bb = back_buffer(d, &desc);
  if (!bb) return;
  IDirect3DSurface9* rt0 = nullptr;
  d->GetRenderTarget(0, &rt0);
  const bool is_bb = rt0 == bb;
  safe_release(rt0);
  IDirect3DSurface9* scene = nullptr;
  if (is_bb && g_split_done) {
    ++g_more_splits;  // the copy stays the first one's (as SMAA's split); what this draw changes counts as cover
  } else if (is_bb && ensure_shaders(d) && ensure_targets(d, desc.Width, desc.Height) &&
      SUCCEEDED(g_r.scene->GetSurfaceLevel(0, &scene)) && scene) {
    hp_aa_own(true);
    g_split_done = SUCCEEDED(d->StretchRect(bb, nullptr, scene, nullptr, D3DTEXF_NONE));
    hp_aa_own(false);
    scene->Release();
    static bool said = false;
    if (g_split_done && !said) {
      DWORD srgb = 0;
      d->GetRenderState(D3DRS_SRGBWRITEENABLE, &srgb);
      hp_log("[hdr] first scene copy at the scene/UI split (the composite's sRGB write %lu)", (unsigned long)srgb);
      said = true;
    }
  }
  bb->Release();
}

void hp_hdr_present(void* device) {
  ++g_frame;
  const bool scene_valid = g_split_done;
  const int more_splits = g_more_splits;
  g_split_done = false;
  g_more_splits = 0;
  if (!g_ten_bit || !device) return;
  IDirect3DDevice9* d = (IDirect3DDevice9*)device;
  if (d->TestCooperativeLevel() != D3D_OK) return;
  if (!g_described) describe(d);
  const bool want = g_on && !g_broken;
  if (!want && g_active) deactivate(d, "switched off");
  if (want && !g_active && g_frame >= g_next_try) try_activate(d);
  if (g_active && InterlockedExchange(&g_md_dirty, 0)) {
    if (IHdrSwapchain* ext = extension(d)) {
      send_metadata(ext);
      ext->Release();
    }
  }
  if (!g_active && !(g_force && want)) return;
  D3DSURFACE_DESC desc;
  IDirect3DSurface9* bb = back_buffer(d, &desc);
  bool ok = bb && output(d, bb, desc, scene_valid);
  if (ok) {
    static bool said = false;
    if (!said) hp_log("[hdr] first frame encoded (PQ, %ux%u, scene %s)", desc.Width, desc.Height, scene_valid ? "seen" : "not seen");
    said = true;
    g_failures = 0;
    const bool read = InterlockedExchange(&g_readback, 0) != 0;
    if (read) readback(d, bb, desc);
    static bool had_scene = false;  // hdr_log: twice a second while there is a scene, and when it comes or goes
    const bool turned = g_log && scene_valid != had_scene;
    had_scene = scene_valid;
    if (read || turned || (g_log && scene_valid && g_frame % 30 == 0)) log_measure(d, scene_valid, more_splits);
  } else {
    // This frame holds sRGB codes: the swap chain goes back to sRGB before it is shown.
    deactivate(d, "the output pass failed");
    if (++g_failures >= 3) {
      g_broken = true;
      hp_log("[hdr] the output pass failed 3 times: HDR off for this run");
    }
  }
  if (bb) bb->Release();
}

void hp_hdr_set(const char* key, const char* value) {
  std::string k = key;
  const float v = (float)atof(value);
  if (k == "hdr") {
    const bool on = lower(value) == "true";
    if (on == (g_on != 0)) return;
    InterlockedExchange(&g_on, on ? 1 : 0);
    g_broken = false;
    g_failures = 0;
    g_next_try = 0;
  } else if (k == "hdr_peak") {
    g_peak = v;
    InterlockedExchange(&g_md_dirty, 1);
  } else if (k == "hdr_paper_white") {
    g_paper = v;
    InterlockedExchange(&g_md_dirty, 1);
  } else if (k == "hdr_hud") {
    g_hud = v;
  } else if (k == "hdr_highlights") {
    g_highlights = v;
  } else if (k == "hdr_shadows") {
    g_shadows = v;
  } else if (k == "hdr_frame_limit") {
    g_frame_limit = v;
    InterlockedExchange(&g_md_dirty, 1);
  } else if (k == "hdr_trust") {
    g_trust = v;
  } else if (k == "hdr_log") {
    InterlockedExchange(&g_log, lower(value) == "true" ? 1 : 0);
  } else {
    return;
  }
  hp_log("[hdr] set %s = %s", key, value);
}

bool hp_hdr_ready() { return g_ready; }
bool hp_hdr_active() { return g_active || (g_force && g_on && g_ten_bit); }
int hp_hdr_offered() { return (int)g_offered; }
void hp_hdr_levels(float* peak, float* paper, float* hud) { levels(peak, paper, hud); }
float hp_hdr_paper_default() { return handheld() ? 200.0f : 240.0f; }
void hp_hdr_calibrating(bool on) { InterlockedExchange(&g_calibrating, on ? 1 : 0); }
void hp_hdr_readback() { InterlockedExchange(&g_readback, 1); }
