// Render probe (conf render_probe = true, a test aid for the TAA work; see docs/taa-plan.md, probes P1-P5).
// Device vtable redirects only. Always while on: render-target / depth textures as created (P1) and a shader
// catalog from each shader's own constant table (the CTAB comment in the bytecode; P2). On the test aid `rprobe N`:
// the next N frames traced call by call (targets, viewports, clears, draws with shader ids and textures, constant
// uploads with the bound shader's parameter names; P3-P5).
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "common.h"
#include "iat.h"

namespace {

struct Shader {
  int id;
  bool vs;
  uintptr_t exe_addr;  // bytecode inside the exe image (embedded shader), else 0
  std::vector<HpCtabParam> params;
};

CRITICAL_SECTION g_lock;
std::map<void*, Shader*> g_shaders;
int g_nvs = 0, g_nps = 0;
Shader* g_cur_vs = nullptr;
Shader* g_cur_ps = nullptr;
void* g_tex[16] = {};
void* g_rt0 = nullptr;
void* g_ds = nullptr;
volatile LONG g_frames_left = 0;
volatile LONG g_mute = 0;  // the patch's own passes (SMAA) are not the game's
DWORD g_main_tid = 0;
long g_draws = 0, g_vsc = 0, g_psc = 0, g_frame_no = 0;

bool tracing() { return g_frames_left > 0 && !g_mute; }

const char* tid_note() {
  static char buf[32];
  DWORD t = GetCurrentThreadId();
  if (t == g_main_tid || !g_main_tid) return "";
  snprintf(buf, sizeof buf, " tid %lu", (unsigned long)t);
  return buf;
}

const char* set_name(int set) {
  static const char* n[] = {"b", "i", "c", "s"};
  return set >= 0 && set < 4 ? n[set] : "?";
}

void catalog(void* shader, const DWORD* code, bool vs) {
  Shader* s = new Shader();
  s->vs = vs;
  HpSection img = hp_image();
  s->exe_addr = ((uintptr_t)code >= img.start && (uintptr_t)code < img.end) ? (uintptr_t)code : 0;
  s->params = hp_ctab(code);  // ctab.cpp
  EnterCriticalSection(&g_lock);
  s->id = vs ? g_nvs++ : g_nps++;
  auto it = g_shaders.find(shader);
  if (it != g_shaders.end()) delete it->second;  // a released shader's address reused
  g_shaders[shader] = s;
  LeaveCriticalSection(&g_lock);
  int mats = 0;
  for (auto& q : s->params) mats += (q.cls == 2 || q.cls == 3);
  hp_log("[rp] %s#%d %s%08x params %d matrices %d", vs ? "vs" : "ps", s->id, s->exe_addr ? "exe " : "file ",
         (unsigned)(s->exe_addr ? s->exe_addr : 0), (int)s->params.size(), mats);
  for (auto& q : s->params) {
    bool mat = q.cls == 2 || q.cls == 3;
    if (!mat && !s->exe_addr) continue;  // all parameters of embedded (post) shaders, matrices of the rest
    hp_log("[rp]   %s#%d %s %s%d n%d %s%dx%d", vs ? "vs" : "ps", s->id, q.name.c_str(), set_name(q.set), q.reg, q.count,
           q.cls == 2 ? "rows " : q.cls == 3 ? "cols " : "", q.rows, q.cols);
  }
}

Shader* lookup(void* shader) {
  if (!shader) return nullptr;
  EnterCriticalSection(&g_lock);
  auto it = g_shaders.find(shader);
  Shader* s = it == g_shaders.end() ? nullptr : it->second;
  LeaveCriticalSection(&g_lock);
  return s;
}

std::string names_at(Shader* s, int reg, int count) {
  std::string out;
  if (!s) return out;
  for (auto& q : s->params) {
    if (q.set != 2) continue;
    if (q.reg < reg + count && reg < q.reg + q.count) {
      out += ' ';
      out += q.name;
    }
  }
  return out;
}

bool watched_name(const std::string& names) {
  return names.find("iewProj") != std::string::npos || names.find("ameraMatrix") != std::string::npos ||
         names.find("rojection") != std::string::npos;
}

std::string surf(IDirect3DSurface9* s) {
  if (!s) return "-";
  D3DSURFACE_DESC d;
  if (FAILED(s->GetDesc(&d))) return "?";
  void* tex = nullptr;
  if (SUCCEEDED(s->GetContainer(__uuidof(IDirect3DTexture9), &tex)) && tex) ((IUnknown*)tex)->Release();
  char buf[96];
  snprintf(buf, sizeof buf, "%p(t%p) %ux%u f%d ms%d", (void*)s, tex, d.Width, d.Height, (int)d.Format,
           (int)d.MultiSampleType);
  return buf;
}

std::string draw_state() {
  char buf[512];
  int k = snprintf(buf, sizeof buf, "vs %d ps %d%s%s rt0 %p ds %p", g_cur_vs ? g_cur_vs->id : -1,
                   g_cur_ps ? g_cur_ps->id : -1, g_cur_ps && g_cur_ps->exe_addr ? " (exe ps)" : "",
                   g_cur_vs && g_cur_vs->exe_addr ? " (exe vs)" : "", g_rt0, g_ds);
  for (int i = 0; i < 8 && k < (int)sizeof buf - 24; ++i)
    if (g_tex[i]) k += snprintf(buf + k, sizeof buf - k, " s%d=%p", i, g_tex[i]);
  return buf;
}

// --- the wraps (device vtable slots) ---
#define ORIG(name) name##Fn g_##name = nullptr

using CreateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                         IDirect3DTexture9**, HANDLE*);
using CreateRenderTargetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD,
                                              BOOL, IDirect3DSurface9**, HANDLE*);
using CreateDepthStencilSurfaceFn = CreateRenderTargetFn;
using StretchRectFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                       const RECT*, D3DTEXTUREFILTERTYPE);
using SetRenderTargetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetDepthStencilSurfaceFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*);
using ClearFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
using SetViewportFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using SetTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using DrawPrimitiveFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIndexedPrimitiveFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DrawPrimitiveUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using DrawIndexedPrimitiveUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*,
                                                  D3DFORMAT, const void*, UINT);
using CreateVertexShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
using SetVertexShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
using SetConstantFFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
using CreatePixelShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
using SetPixelShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DPixelShader9*);

ORIG(CreateTexture);
ORIG(CreateRenderTarget);
ORIG(CreateDepthStencilSurface);
ORIG(StretchRect);
ORIG(SetRenderTarget);
ORIG(SetDepthStencilSurface);
ORIG(Clear);
ORIG(SetViewport);
ORIG(SetTexture);
ORIG(DrawPrimitive);
ORIG(DrawIndexedPrimitive);
ORIG(DrawPrimitiveUP);
ORIG(DrawIndexedPrimitiveUP);
ORIG(CreateVertexShader);
ORIG(SetVertexShader);
ORIG(CreatePixelShader);
ORIG(SetPixelShader);
SetConstantFFn g_SetVSConstF = nullptr;
SetConstantFFn g_SetPSConstF = nullptr;

HRESULT WINAPI w_CreateTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT lv, DWORD use, D3DFORMAT f, D3DPOOL pool,
                               IDirect3DTexture9** out, HANDLE* sh) {
  HRESULT hr = g_CreateTexture(d, w, h, lv, use, f, pool, out, sh);
  if ((use & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && !g_mute)
    hp_log("[rp] texture %p %ux%u levels %u usage 0x%lx format %d (%c%c%c%c): 0x%08lx%s", out ? (void*)*out : nullptr,
           w, h, lv, (unsigned long)use, (int)f, (char)(f & 0xFF) >= 32 ? (char)(f & 0xFF) : '.',
           (char)((f >> 8) & 0xFF) >= 32 ? (char)((f >> 8) & 0xFF) : '.',
           (char)((f >> 16) & 0xFF) >= 32 ? (char)((f >> 16) & 0xFF) : '.',
           (char)((f >> 24) & 0xFF) >= 32 ? (char)((f >> 24) & 0xFF) : '.', (unsigned long)hr, tid_note());
  return hr;
}

HRESULT WINAPI w_CreateRenderTarget(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q,
                                    BOOL lock, IDirect3DSurface9** out, HANDLE* sh) {
  HRESULT hr = g_CreateRenderTarget(d, w, h, f, ms, q, lock, out, sh);
  if (!g_mute)
    hp_log("[rp] rt surface %p %ux%u format %d ms %d: 0x%08lx", out ? (void*)*out : nullptr, w, h, (int)f, (int)ms,
           (unsigned long)hr);
  return hr;
}

HRESULT WINAPI w_CreateDepthStencilSurface(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms,
                                           DWORD q, BOOL discard, IDirect3DSurface9** out, HANDLE* sh) {
  HRESULT hr = g_CreateDepthStencilSurface(d, w, h, f, ms, q, discard, out, sh);
  if (!g_mute)
    hp_log("[rp] ds surface %p %ux%u format %d ms %d: 0x%08lx", out ? (void*)*out : nullptr, w, h, (int)f, (int)ms,
           (unsigned long)hr);
  return hr;
}

HRESULT WINAPI w_StretchRect(IDirect3DDevice9* d, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                             const RECT* dr, D3DTEXTUREFILTERTYPE f) {
  if (tracing()) hp_log("[rp] stretch %s -> %s%s", surf(src).c_str(), surf(dst).c_str(), tid_note());
  return g_StretchRect(d, src, sr, dst, dr, f);
}

HRESULT WINAPI w_SetRenderTarget(IDirect3DDevice9* d, DWORD i, IDirect3DSurface9* s) {
  if (!g_mute && i == 0) g_rt0 = s;
  if (tracing()) hp_log("[rp] rt%lu %s%s", (unsigned long)i, surf(s).c_str(), tid_note());
  return g_SetRenderTarget(d, i, s);
}

HRESULT WINAPI w_SetDepthStencilSurface(IDirect3DDevice9* d, IDirect3DSurface9* s) {
  if (!g_mute) g_ds = s;
  if (tracing()) hp_log("[rp] ds %s%s", surf(s).c_str(), tid_note());
  return g_SetDepthStencilSurface(d, s);
}

HRESULT WINAPI w_Clear(IDirect3DDevice9* d, DWORD n, const D3DRECT* r, DWORD flags, D3DCOLOR c, float z, DWORD st) {
  if (tracing()) hp_log("[rp] clear flags %lu color %08lx z %.3f rects %lu", (unsigned long)flags, (unsigned long)c, z,
                        (unsigned long)n);
  return g_Clear(d, n, r, flags, c, z, st);
}

HRESULT WINAPI w_SetViewport(IDirect3DDevice9* d, const D3DVIEWPORT9* v) {
  if (tracing() && v)
    hp_log("[rp] viewport %lu,%lu %lux%lu z %.2f-%.2f", (unsigned long)v->X, (unsigned long)v->Y,
           (unsigned long)v->Width, (unsigned long)v->Height, v->MinZ, v->MaxZ);
  return g_SetViewport(d, v);
}

HRESULT WINAPI w_SetTexture(IDirect3DDevice9* d, DWORD st, IDirect3DBaseTexture9* t) {
  if (!g_mute && st < 16) g_tex[st] = t;
  return g_SetTexture(d, st, t);
}

void log_draw(const char* kind, UINT prims) {
  ++g_draws;
  hp_log("[rp] draw %s prims %u %s%s", kind, prims, draw_state().c_str(), tid_note());
}

HRESULT WINAPI w_DrawPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT s, UINT n) {
  if (tracing()) log_draw("DP", n);
  return g_DrawPrimitive(d, t, s, n);
}

HRESULT WINAPI w_DrawIndexedPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT b, UINT mi, UINT nv, UINT si,
                                      UINT n) {
  if (tracing()) log_draw("DIP", n);
  return g_DrawIndexedPrimitive(d, t, b, mi, nv, si, n);
}

HRESULT WINAPI w_DrawPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT n, const void* p, UINT stride) {
  if (tracing()) log_draw("DPUP", n);
  return g_DrawPrimitiveUP(d, t, n, p, stride);
}

HRESULT WINAPI w_DrawIndexedPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT mi, UINT nv, UINT n,
                                        const void* idx, D3DFORMAT f, const void* v, UINT stride) {
  if (tracing()) log_draw("DIPUP", n);
  return g_DrawIndexedPrimitiveUP(d, t, mi, nv, n, idx, f, v, stride);
}

HRESULT WINAPI w_CreateVertexShader(IDirect3DDevice9* d, const DWORD* code, IDirect3DVertexShader9** out) {
  HRESULT hr = g_CreateVertexShader(d, code, out);
  if (SUCCEEDED(hr) && out && *out && code) catalog(*out, code, true);
  return hr;
}

HRESULT WINAPI w_CreatePixelShader(IDirect3DDevice9* d, const DWORD* code, IDirect3DPixelShader9** out) {
  HRESULT hr = g_CreatePixelShader(d, code, out);
  if (SUCCEEDED(hr) && out && *out && code) catalog(*out, code, false);
  return hr;
}

HRESULT WINAPI w_SetVertexShader(IDirect3DDevice9* d, IDirect3DVertexShader9* s) {
  if (!g_mute) g_cur_vs = lookup(s);
  return g_SetVertexShader(d, s);
}

HRESULT WINAPI w_SetPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s) {
  if (!g_mute) g_cur_ps = lookup(s);
  return g_SetPixelShader(d, s);
}

void log_values(const char* tag, UINT reg, const float* v, UINT n) {
  for (UINT i = 0; i < n && i < 4; ++i)
    hp_log("[rp]     %s c%u = %.4f %.4f %.4f %.4f", tag, reg + i, v[i * 4], v[i * 4 + 1], v[i * 4 + 2], v[i * 4 + 3]);
}

HRESULT WINAPI w_SetVSConstF(IDirect3DDevice9* d, UINT reg, const float* v, UINT n) {
  if (tracing()) {
    ++g_vsc;
    std::string names = names_at(g_cur_vs, (int)reg, (int)n);
    hp_log("[rp] vsc c%u n%u vs %d:%s%s", reg, n, g_cur_vs ? g_cur_vs->id : -1, names.c_str(), tid_note());
    if (v && watched_name(names)) log_values("vs", reg, v, n);
  }
  return g_SetVSConstF(d, reg, v, n);
}

HRESULT WINAPI w_SetPSConstF(IDirect3DDevice9* d, UINT reg, const float* v, UINT n) {
  if (tracing()) {
    ++g_psc;
    std::string names = names_at(g_cur_ps, (int)reg, (int)n);
    hp_log("[rp] psc c%u n%u ps %d:%s%s", reg, n, g_cur_ps ? g_cur_ps->id : -1, names.c_str(), tid_note());
    if (v && g_cur_ps && g_cur_ps->exe_addr) log_values("ps", reg, v, n);  // the post chain's constants (P5)
  }
  return g_SetPSConstF(d, reg, v, n);
}

template <class F>
void wrap(void** vt, int slot, F hook, F* orig) {
  void* old = nullptr;
  if (hp_ptr_write(&vt[slot], (void*)hook, &old)) *orig = (F)old;
}

bool g_on = false;

}  // namespace

void hp_rprobe_mute(bool on) {
  if (g_on) InterlockedExchange(&g_mute, on ? 1 : 0);
}

void hp_rprobe_frames(int n) {
  if (!g_on) {
    hp_log("[rp] render_probe is off");
    return;
  }
  uint32_t depth_fmt = 0;
  bool ok = hp_read((void*)0xE6A298, &depth_fmt, 4);
  hp_log("[rp] tracing %d frames; depth format chosen (*0xE6A298) %s%u (0x%08x)", n, ok ? "" : "not readable ",
         depth_fmt, depth_fmt);
  InterlockedExchange(&g_frames_left, n);
}

// In the Present wrap, before the patch's own passes.
void hp_rprobe_present(void* device) {
  if (!g_on) return;
  if (!g_main_tid) g_main_tid = GetCurrentThreadId();
  if (g_frames_left > 0) {
    hp_log("[rp] ---- end of frame %ld: %ld draws, %ld vs uploads, %ld ps uploads (shaders %d vs, %d ps)", g_frame_no,
           g_draws, g_vsc, g_psc, g_nvs, g_nps);
    if (InterlockedDecrement(&g_frames_left) > 0) {
      ++g_frame_no;
      g_draws = g_vsc = g_psc = 0;
      IDirect3DDevice9* dev = (IDirect3DDevice9*)device;
      IDirect3DSurface9* bb = nullptr;
      if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
        hp_log("[rp] ---- frame %ld, back buffer %s", g_frame_no, surf(bb).c_str());
        bb->Release();
      }
    }
  }
}

void hp_rprobe_device(void* device) {
  if (!hp_conf_bool("render_probe", false) || !hp_exe_known()) return;
  InitializeCriticalSection(&g_lock);
  IDirect3DDevice9* dev = (IDirect3DDevice9*)device;
  void** vt = *(void***)dev;
  wrap(vt, 23, w_CreateTexture, &g_CreateTexture);
  wrap(vt, 28, w_CreateRenderTarget, &g_CreateRenderTarget);
  wrap(vt, 29, w_CreateDepthStencilSurface, &g_CreateDepthStencilSurface);
  wrap(vt, 34, w_StretchRect, &g_StretchRect);
  wrap(vt, 37, w_SetRenderTarget, &g_SetRenderTarget);
  wrap(vt, 39, w_SetDepthStencilSurface, &g_SetDepthStencilSurface);
  wrap(vt, 43, w_Clear, &g_Clear);
  wrap(vt, 47, w_SetViewport, &g_SetViewport);
  wrap(vt, 65, w_SetTexture, &g_SetTexture);
  wrap(vt, 81, w_DrawPrimitive, &g_DrawPrimitive);
  wrap(vt, 82, w_DrawIndexedPrimitive, &g_DrawIndexedPrimitive);
  wrap(vt, 83, w_DrawPrimitiveUP, &g_DrawPrimitiveUP);
  wrap(vt, 84, w_DrawIndexedPrimitiveUP, &g_DrawIndexedPrimitiveUP);
  wrap(vt, 91, w_CreateVertexShader, &g_CreateVertexShader);
  wrap(vt, 92, w_SetVertexShader, &g_SetVertexShader);
  wrap(vt, 94, w_SetVSConstF, &g_SetVSConstF);
  wrap(vt, 106, w_CreatePixelShader, &g_CreatePixelShader);
  wrap(vt, 107, w_SetPixelShader, &g_SetPixelShader);
  wrap(vt, 109, w_SetPSConstF, &g_SetPSConstF);
  g_on = g_CreateTexture && g_SetRenderTarget && g_DrawIndexedPrimitive && g_SetVSConstF && g_CreatePixelShader &&
         g_SetPSConstF;
  D3DDEVICE_CREATION_PARAMETERS cp = {};
  dev->GetCreationParameters(&cp);
  hp_log("[rp] render probe %s (device vtable %p, behavior flags 0x%lx%s)", g_on ? "on" : "FAILED", (void*)vt,
         (unsigned long)cp.BehaviorFlags, (cp.BehaviorFlags & D3DCREATE_MULTITHREADED) ? " MULTITHREADED" : "");
}
