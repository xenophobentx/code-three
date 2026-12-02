// SMAA 1x on the finished frame (conf `aa = off | smaa`, default off). Ported from the owner's Back on Air
// (Split/Second) postfx.cpp: the same reference shader, compile path, targets and state handling.
//
// Where: at the scene/UI split, on back buffer 0: right after the game's final composite draw (rhooks.cpp knows it by
// its pixel shader's bytecode in the exe), inside the game's scene, so the HUD and menus drawn after it stay sharp.
// Frames without that draw (menus without a 3D scene, loading screens, movies) are filtered in the Present wrap
// (d3d.cpp) instead, as before: there the HUD and menus are filtered too. Once a frame either way.
// Reset (device vtable slot 16) is wrapped only when aa = smaa: the default-pool targets and the state block are
// released before the game's Reset and made again at the next frame. With aa = off nothing here runs and no Reset
// wrap is installed.
//
// Shaders: the SMAA reference implementation (third_party/smaa, MIT; Copyright (C) 2013 Jorge Jimenez, Jose I.
// Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez), unmodified, embedded as text and compiled at run time
// for Shader Model 3 with D3DXCompileShader from d3dx9_42.dll (the game imports and loads it). Edge detection (conf
// smaa_edges = luma | color, default luma), blending weights, neighbourhood blending; conf smaa_preset = low | medium |
// high | ultra (default high); no predication. Both can change while the game runs (the settings menu): the shaders
// are compiled again before the next filtered frame. Notices: THIRD_PARTY_NOTICES.md.
//
// State: an IDirect3DStateBlock9 (D3DSBT_ALL) captured before and applied after; the render targets and the depth
// surface (not in a state block) are saved and set back. Any failure: the frame is passed on as it is, never a crash.
#include <windows.h>
#include <d3d9.h>
#include <cctype>
#include <cstring>
#include <string>
#include "common.h"
#include "../third_party/smaa/AreaTex.h"
#include "../third_party/smaa/SearchTex.h"

// The SMAA reference shader, embedded as it is distributed (the path is relative to the make directory).
asm(".section .rdata,\"dr\"\n"
    "hp_smaa_hlsl_begin:\n"
    ".incbin \"third_party/smaa/SMAA.hlsl\"\n"
    "hp_smaa_hlsl_end:\n"
    ".byte 0\n"
    ".text\n");
extern "C" const char g_smaa_hlsl_begin[] asm("hp_smaa_hlsl_begin");
extern "C" const char g_smaa_hlsl_end[] asm("hp_smaa_hlsl_end");

// ID3DXBuffer as d3dx9 returns it (no D3DX header or import library needed). Not in an anonymous namespace: there
// GCC may assume no class implements it and turn the calls into pure-virtual calls.
struct IDxBuffer {
  virtual HRESULT __stdcall QueryInterface(REFIID, void**) = 0;
  virtual ULONG __stdcall AddRef() = 0;
  virtual ULONG __stdcall Release() = 0;
  virtual void* __stdcall GetBufferPointer() = 0;
  virtual DWORD __stdcall GetBufferSize() = 0;
};

using CompileFn = HRESULT(WINAPI*)(const char* src, UINT len, const void* defines, void* include, const char* entry,
                                   const char* profile, DWORD flags, IDxBuffer** code, IDxBuffer** errors,
                                   void** table);
static constexpr DWORD kOptimise3 = 1u << 15;  // D3DXSHADER_OPTIMIZATION_LEVEL3

// c0 (vertex and pixel) = (1/width, 1/height, width, height).
static const char* const kPresets[4] = {"low", "medium", "high", "ultra"};
static const char* const kPresetDefines[4] = {"SMAA_PRESET_LOW", "SMAA_PRESET_MEDIUM", "SMAA_PRESET_HIGH",
                                              "SMAA_PRESET_ULTRA"};
static int g_preset = 2;            // index into kPresets
static bool g_color_edges = false;  // smaa_edges = color
static volatile LONG g_rebuild = 0; // a setting changed: compile again before the next filtered frame

static const char kSmaaPrefix[] = R"(
#define SMAA_HLSL_3 1
#define SMAA_RT_METRICS smaaMetrics
float4 smaaMetrics : register(c0);
)";
static const char kSmaaSuffix[] = R"(
sampler2D colorTex : register(s0);
sampler2D edgesTex : register(s1);
sampler2D areaTex : register(s2);
sampler2D searchTex : register(s3);
sampler2D blendTex : register(s4);
void EdgeVS(float4 p : POSITION, float2 t : TEXCOORD0, out float4 op : POSITION, out float2 ot : TEXCOORD0,
            out float4 off[3] : TEXCOORD1) {
  op = p; ot = t; SMAAEdgeDetectionVS(t, off);
}
float4 EdgePS(float2 t : TEXCOORD0, float4 off[3] : TEXCOORD1) : COLOR {
#if HP_COLOR_EDGES
  return float4(SMAAColorEdgeDetectionPS(t, off, colorTex), 0.0, 0.0);
#else
  return float4(SMAALumaEdgeDetectionPS(t, off, colorTex), 0.0, 0.0);
#endif
}
void WeightVS(float4 p : POSITION, float2 t : TEXCOORD0, out float4 op : POSITION, out float2 ot : TEXCOORD0,
              out float2 pix : TEXCOORD1, out float4 off[3] : TEXCOORD2) {
  op = p; ot = t; SMAABlendingWeightCalculationVS(t, pix, off);
}
float4 WeightPS(float2 t : TEXCOORD0, float2 pix : TEXCOORD1, float4 off[3] : TEXCOORD2) : COLOR {
  return SMAABlendingWeightCalculationPS(t, pix, off, edgesTex, areaTex, searchTex, float4(0.0, 0.0, 0.0, 0.0));
}
void BlendVS(float4 p : POSITION, float2 t : TEXCOORD0, out float4 op : POSITION, out float2 ot : TEXCOORD0,
             out float4 off : TEXCOORD1) {
  op = p; ot = t; SMAANeighborhoodBlendingVS(t, off);
}
float4 BlendPS(float2 t : TEXCOORD0, float4 off : TEXCOORD1) : COLOR {
  return SMAANeighborhoodBlendingPS(t, off, colorTex, blendTex);
}
)";

static bool g_on = false;     // SMAA works (aa = smaa, or chosen in the menu)
static bool g_ready = false;  // the known exe: the menu can turn SMAA on and off while the game runs
static bool g_split_done = false;  // this frame was filtered at the split

static struct Res {
  IDirect3DDevice9* dev = nullptr;
  bool failed = false;  // shaders or lookup tables could not be made: pass-through for this device
  IDirect3DVertexDeclaration9* decl = nullptr;
  IDirect3DVertexShader9* vs[3] = {};
  IDirect3DPixelShader9* ps[3] = {};
  IDirect3DTexture9* area = nullptr;  // managed pool: survives Reset
  IDirect3DTexture9* search = nullptr;
  // Default pool (released before Reset): the frame copy, edges, weights, and the state block.
  UINT w = 0, h = 0;
  D3DFORMAT fmt = D3DFMT_UNKNOWN;
  IDirect3DTexture9* copy = nullptr;
  IDirect3DTexture9* edges = nullptr;
  IDirect3DTexture9* weights = nullptr;
  IDirect3DStateBlock9* sb = nullptr;
  int target_fails = 0;
} g_r;

template <typename T>
static void safe_release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

static void release_default_pool() {
  safe_release(g_r.copy);
  safe_release(g_r.edges);
  safe_release(g_r.weights);
  safe_release(g_r.sb);
  g_r.w = g_r.h = 0;
}

static IDxBuffer* compile(const std::string& src, const char* entry, const char* profile) {
  static CompileFn fn = [] {
    HMODULE m = GetModuleHandleA("d3dx9_42.dll");
    if (!m) m = LoadLibraryA("d3dx9_42.dll");
    return m ? (CompileFn)(void*)GetProcAddress(m, "D3DXCompileShader") : nullptr;
  }();
  if (!fn) {
    hp_log("[smaa] d3dx9_42.dll!D3DXCompileShader not found");
    return nullptr;
  }
  IDxBuffer *code = nullptr, *errors = nullptr;
  HRESULT hr = fn(src.data(), (UINT)src.size(), nullptr, nullptr, entry, profile, kOptimise3, &code, &errors, nullptr);
  if (FAILED(hr) || !code) {
    std::string msg = errors ? std::string((const char*)errors->GetBufferPointer(), errors->GetBufferSize()) : "";
    if (msg.size() > 600) msg.resize(600);
    hp_log("[smaa] shader %s (%s) did not compile (0x%08lX): %s", entry, profile, (unsigned long)hr, msg.c_str());
    if (errors) errors->Release();
    if (code) code->Release();
    return nullptr;
  }
  if (errors) errors->Release();
  return code;
}

static bool make_vs(IDirect3DDevice9* d, const std::string& src, const char* entry, IDirect3DVertexShader9** out) {
  IDxBuffer* b = compile(src, entry, "vs_3_0");
  if (!b) return false;
  HRESULT hr = d->CreateVertexShader((const DWORD*)b->GetBufferPointer(), out);
  b->Release();
  if (FAILED(hr)) hp_log("[smaa] CreateVertexShader(%s) failed 0x%08lX", entry, (unsigned long)hr);
  return SUCCEEDED(hr);
}

static bool make_ps(IDirect3DDevice9* d, const std::string& src, const char* entry, IDirect3DPixelShader9** out) {
  IDxBuffer* b = compile(src, entry, "ps_3_0");
  if (!b) return false;
  HRESULT hr = d->CreatePixelShader((const DWORD*)b->GetBufferPointer(), out);
  b->Release();
  if (FAILED(hr)) hp_log("[smaa] CreatePixelShader(%s) failed 0x%08lX", entry, (unsigned long)hr);
  return SUCCEEDED(hr);
}

static bool fill_texture(IDirect3DTexture9* t, const unsigned char* src, UINT row_bytes, UINT rows) {
  D3DLOCKED_RECT lr;
  if (FAILED(t->LockRect(0, &lr, nullptr, 0))) return false;
  for (UINT y = 0; y < rows; ++y) memcpy((unsigned char*)lr.pBits + y * lr.Pitch, src + y * row_bytes, row_bytes);
  t->UnlockRect(0);
  return true;
}

// Shaders, the vertex declaration and the lookup tables: once per device (none is lost on Reset).
static bool ensure_shaders(IDirect3DDevice9* d) {
  if (g_r.dev != d) {
    if (g_r.dev) hp_log("[smaa] new device (%p -> %p): objects made again", (void*)g_r.dev, (void*)d);
    g_r = Res();  // the old device's objects are abandoned with it
    g_r.dev = d;
  }
  if (g_r.failed) return false;
  if (g_r.decl) return true;
  double t0 = hp_now_ms();
  static const D3DVERTEXELEMENT9 kDecl[] = {
      {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
      {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
      D3DDECL_END()};
  IDirect3DVertexDeclaration9* decl = nullptr;
  bool ok = SUCCEEDED(d->CreateVertexDeclaration(kDecl, &decl));
  if (!ok) hp_log("[smaa] CreateVertexDeclaration failed");
  const std::string src = std::string("#define ") + kPresetDefines[g_preset] + " 1\n#define HP_COLOR_EDGES " +
                          (g_color_edges ? "1" : "0") + "\n" + kSmaaPrefix +
                          std::string(g_smaa_hlsl_begin, g_smaa_hlsl_end) + kSmaaSuffix;
  static const char* const kVs[3] = {"EdgeVS", "WeightVS", "BlendVS"};
  static const char* const kPs[3] = {"EdgePS", "WeightPS", "BlendPS"};
  for (int i = 0; ok && i < 3; ++i) ok = make_vs(d, src, kVs[i], &g_r.vs[i]) && make_ps(d, src, kPs[i], &g_r.ps[i]);
  double t1 = hp_now_ms();
  if (ok) {
    ok = SUCCEEDED(d->CreateTexture(AREATEX_WIDTH, AREATEX_HEIGHT, 1, 0, D3DFMT_A8L8, D3DPOOL_MANAGED, &g_r.area,
                                    nullptr)) &&
         fill_texture(g_r.area, areaTexBytes, AREATEX_PITCH, AREATEX_HEIGHT) &&
         SUCCEEDED(d->CreateTexture(SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1, 0, D3DFMT_L8, D3DPOOL_MANAGED, &g_r.search,
                                    nullptr)) &&
         fill_texture(g_r.search, searchTexBytes, SEARCHTEX_PITCH, SEARCHTEX_HEIGHT);
    if (!ok) hp_log("[smaa] the lookup textures (A8L8 / L8) could not be made");
  }
  if (!ok) {
    safe_release(decl);
    for (auto& v : g_r.vs) safe_release(v);
    for (auto& p : g_r.ps) safe_release(p);
    safe_release(g_r.area);
    safe_release(g_r.search);
    g_r.failed = true;
    hp_log("[smaa] off for this device: frames are passed on as they are");
    return false;
  }
  g_r.decl = decl;
  hp_log("[smaa] shaders compiled in %.0f ms (preset %s, %s edges), lookup textures in %.0f ms", t1 - t0,
         kPresets[g_preset], g_color_edges ? "color" : "luma", hp_now_ms() - t1);
  return true;
}

static bool make_target(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, IDirect3DTexture9** out) {
  return SUCCEEDED(d->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, out, nullptr));
}

// The size-dependent targets: made at the back buffer's size and format, again when that changes.
static bool ensure_targets(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f) {
  if (g_r.copy && g_r.w == w && g_r.h == h && g_r.fmt == f) return true;
  if (g_r.target_fails >= 60) return false;
  release_default_pool();
  bool ok = make_target(d, w, h, f, &g_r.copy) && make_target(d, w, h, D3DFMT_A8R8G8B8, &g_r.edges) &&
            make_target(d, w, h, D3DFMT_A8R8G8B8, &g_r.weights) && SUCCEEDED(d->CreateStateBlock(D3DSBT_ALL, &g_r.sb));
  if (!ok) {
    release_default_pool();
    ++g_r.target_fails;
    if (g_r.target_fails <= 3) hp_log("[smaa] targets could not be made at %ux%u (format %d); frame passed on", w, h, f);
    if (g_r.target_fails == 60) hp_log("[smaa] 60 failures to make the targets: off until the next Reset");
    return false;
  }
  g_r.target_fails = 0;
  g_r.w = w;
  g_r.h = h;
  g_r.fmt = f;
  hp_log("[smaa] targets made at %ux%u (format %d)", w, h, (int)f);
  return true;
}

struct Vertex {
  float x, y, z, w, u, v;
};

// One full-screen pass into `target`; the quad is moved by half a pixel so that texel centres meet pixel centres.
static void pass(IDirect3DDevice9* d, IDirect3DSurface9* target, int i) {
  d->SetRenderTarget(0, target);  // also sets the viewport to the whole target
  d->SetVertexShader(g_r.vs[i]);
  d->SetPixelShader(g_r.ps[i]);
  const float dx = -1.0f / g_r.w, dy = 1.0f / g_r.h;
  const Vertex q[4] = {{-1 + dx, 1 + dy, 0, 1, 0, 0},
                       {1 + dx, 1 + dy, 0, 1, 1, 0},
                       {-1 + dx, -1 + dy, 0, 1, 0, 1},
                       {1 + dx, -1 + dy, 0, 1, 1, 1}};
  d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(Vertex));
}

static void sampler(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t, bool linear) {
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

// The three SMAA passes over `bb` (back buffer 0): copy it, edges, weights, blend back into it. in_scene: called
// between the game's BeginScene and EndScene (the split), so no scene of our own.
static bool apply(IDirect3DDevice9* d, IDirect3DSurface9* bb, bool in_scene) {
  IDirect3DSurface9 *copy = nullptr, *edges = nullptr, *weights = nullptr;
  g_r.copy->GetSurfaceLevel(0, &copy);
  g_r.edges->GetSurfaceLevel(0, &edges);
  g_r.weights->GetSurfaceLevel(0, &weights);
  bool ok = copy && edges && weights;
  // At Present (the game has called EndScene): the copy first, then our own scene.
  if (ok) ok = SUCCEEDED(d->StretchRect(bb, nullptr, copy, nullptr, D3DTEXF_NONE));
  bool captured = false, scene = false;
  IDirect3DSurface9* rt[4] = {};
  IDirect3DSurface9* ds = nullptr;
  static DWORD nrt = 0;
  if (!nrt) {
    D3DCAPS9 caps;
    nrt = SUCCEEDED(d->GetDeviceCaps(&caps)) ? caps.NumSimultaneousRTs : 1;
    if (nrt > 4) nrt = 4;
    if (nrt < 1) nrt = 1;
  }
  if (ok) ok = captured = SUCCEEDED(g_r.sb->Capture());
  if (ok) ok = scene = in_scene || SUCCEEDED(d->BeginScene());
  if (ok) {
    for (DWORD i = 0; i < nrt; ++i) d->GetRenderTarget(i, &rt[i]);  // an empty slot leaves nullptr
    d->GetDepthStencilSurface(&ds);
    for (DWORD i = 1; i < nrt; ++i) d->SetRenderTarget(i, nullptr);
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
    const float metrics[4] = {1.0f / g_r.w, 1.0f / g_r.h, float(g_r.w), float(g_r.h)};
    d->SetVertexShaderConstantF(0, metrics, 1);
    d->SetPixelShaderConstantF(0, metrics, 1);
    // 1: luma edges (the shader discards where there are none, so the target is cleared first)
    d->SetRenderTarget(0, edges);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
    sampler(d, 0, g_r.copy, true);
    pass(d, edges, 0);
    // 2: blending weights (edges linear, area linear, search point)
    sampler(d, 1, g_r.edges, true);
    sampler(d, 2, g_r.area, true);
    sampler(d, 3, g_r.search, false);
    pass(d, weights, 1);
    // 3: neighbourhood blending into the back buffer
    sampler(d, 1, nullptr, true);
    sampler(d, 4, g_r.weights, true);
    pass(d, bb, 2);
    sampler(d, 4, nullptr, true);
  }
  if (scene) {
    // Back as it was: the targets first (setting target 0 resets the viewport), then every other state.
    if (rt[0]) d->SetRenderTarget(0, rt[0]);
    for (DWORD i = 1; i < nrt; ++i) d->SetRenderTarget(i, rt[i]);
    d->SetDepthStencilSurface(ds);
    if (!in_scene) d->EndScene();
  }
  if (captured) g_r.sb->Apply();
  for (auto& s : rt) safe_release(s);
  safe_release(ds);
  safe_release(copy);
  safe_release(edges);
  safe_release(weights);
  return ok;
}

// The shaders and lookup tables of this device, so that ensure_shaders makes them again (new settings).
static void drop_shaders() {
  safe_release(g_r.decl);
  for (auto& v : g_r.vs) safe_release(v);
  for (auto& p : g_r.ps) safe_release(p);
  safe_release(g_r.area);
  safe_release(g_r.search);
  g_r.failed = false;
}

static std::string lower(std::string v) {
  for (char& c : v) c = (char)tolower((unsigned char)c);
  return v;
}

static void read_settings() {
  std::string p = lower(hp_conf("smaa_preset"));
  for (int i = 0; i < 4; ++i)
    if (p == kPresets[i]) g_preset = i;
  g_color_edges = lower(hp_conf("smaa_edges")) == "color";
}

void hp_smaa_set(const char* key, const char* value) {
  std::string k = key, v = lower(value);
  if (k == "smaa_preset") {
    for (int i = 0; i < 4; ++i)
      if (v == kPresets[i]) g_preset = i;
  } else if (k == "smaa_edges") {
    g_color_edges = v == "color";
  } else {
    return;
  }
  InterlockedExchange(&g_rebuild, 1);
  hp_log("[smaa] set %s = %s", key, value);
}

bool hp_smaa_running() { return g_on; }

// The settings menu: on or off from the next frame (the shaders are compiled at the first filtered frame).
void hp_smaa_set_active(bool on) {
  if (!g_ready || on == g_on) return;
  g_split_done = false;
  g_on = on;
  hp_log("[smaa] turned %s by the settings menu", on ? "on" : "off");
}

bool hp_smaa_init() {
  read_settings();
  std::string v = lower(hp_conf("aa"));
  g_ready = hp_exe_known();
  if (v == "smaa") {
    g_on = g_ready;
  } else if (!v.empty() && v != "off" && v != "taa") {  // taa: taa.cpp
    hp_log("[smaa] aa = %s is not off, smaa or taa: off", v.c_str());
  }
  if (g_on)
    hp_log("[smaa] aa = smaa: SMAA 1x (%s edges, preset %s) at the scene/UI split, else at Present",
           g_color_edges ? "color" : "luma", kPresets[g_preset]);
  return g_ready;
}

void hp_smaa_device(void* device) {
  if (g_on && device) ensure_shaders((IDirect3DDevice9*)device);  // compile at device creation, not in a frame
}

// Filter back buffer 0 (in_scene: at the split, inside the game's scene). False: nothing was done.
static bool filter(IDirect3DDevice9* d, bool in_scene) {
  static bool said_ok = false;
  static int said_skip = 0;
  if (g_r.dev == d && InterlockedExchange(&g_rebuild, 0)) drop_shaders();
  if (!ensure_shaders(d)) return false;
  if (d->TestCooperativeLevel() != D3D_OK) return false;  // lost or waiting for Reset: nothing to filter
  IDirect3DSurface9* bb = nullptr;
  if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return false;
  bool done = false;
  D3DSURFACE_DESC desc;
  if (in_scene) {  // the composite must have written the back buffer itself
    IDirect3DSurface9* rt0 = nullptr;
    d->GetRenderTarget(0, &rt0);
    bool is_bb = rt0 == bb;
    if (rt0) rt0->Release();
    if (!is_bb) {
      bb->Release();
      return false;
    }
  }
  if (FAILED(bb->GetDesc(&desc)) || desc.MultiSampleType != D3DMULTISAMPLE_NONE ||
      (desc.Format != D3DFMT_X8R8G8B8 && desc.Format != D3DFMT_A8R8G8B8 && desc.Format != D3DFMT_A2R10G10B10)) {
    if (said_skip++ < 1)
      hp_log("[smaa] back buffer format %d msaa %d not supported: frames passed on", (int)desc.Format,
             (int)desc.MultiSampleType);
  } else if (ensure_targets(d, desc.Width, desc.Height, desc.Format)) {
    hp_aa_own(true);
    bool ok = apply(d, bb, in_scene);
    hp_aa_own(false);
    if (ok && !said_ok) hp_log("[smaa] first frame filtered (%ux%u)", desc.Width, desc.Height);
    if (ok) said_ok = true;
    static int said_fail = 0;
    if (!ok && said_fail++ < 3) hp_log("[smaa] a frame could not be filtered; passed on");
    done = ok;
  }
  bb->Release();
  return done;
}

// rhooks.cpp, right after the game's final composite draw returned (the scene/UI split).
void hp_smaa_split(void* device) {
  if (!g_on || g_split_done) return;
  if (!filter((IDirect3DDevice9*)device, true)) return;
  g_split_done = true;
  static bool said = false;
  if (!said) hp_log("[smaa] at the scene/UI split");
  said = true;
}

void hp_smaa_present(void* device) {
  if (!g_on) return;
  if (g_split_done) {  // filtered at the split this frame
    g_split_done = false;
    return;
  }
  if (!filter((IDirect3DDevice9*)device, false)) return;
  static bool said = false;
  if (!said) hp_log("[smaa] split not seen: at Present");
  said = true;
}

void hp_smaa_before_reset(void* device) {
  if (device == g_r.dev) {  // also when turned off in the menu: its targets may still exist
    release_default_pool();
    g_r.target_fails = 0;
  }
}
