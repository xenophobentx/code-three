// Render hooks for the anti-aliasing passes (aa = smaa | taa; with aa = off none of this is installed).
// Device vtable redirects only (data writes in d3d9's memory, as the Present wrap); no game code is written.
//
// The game's own shaders are known by the bytecode pointer given to CreatePixelShader: the post-processing shaders
// are embedded in the exe's .rdata (docs/taa-plan.md), so the pointer is the same in every run of the supported exe.
//   * The final composite (36 permutations, the Deck uses 0xCA9770) writes the back buffer; everything drawn after
//     it is the UI. SMAA runs right after that draw (the scene/UI split), once a frame.
//   * 0xC93C28 draws the lit scene (s0) and the half-resolution layer into the post chain's input: the lit scene and
//     the main INTZ depth are complete right before it. TAA resolves there (taa.cpp), before the game's draw.
//
// The patch's own passes go through the same wraps (they call the device's vtable); hp_aa_own(true) around them
// makes the wraps pass everything on untouched and keeps the render probe quiet.
#include <windows.h>
#include <d3d9.h>
#include <cstring>
#include <map>
#include "common.h"
#include "iat.h"

volatile long hp_aa_own_flag = 0;

namespace {

// The final composite pixel shaders (bytecode in the exe's .rdata, docs/taa-plan.md "Post-processing").
const uint32_t kCompositePs[] = {
    0xCA53F0, 0xCA5788, 0xCA5B20, 0xCA60F0, 0xCA6448, 0xCA67A0, 0xCA6D30, 0xCA71D8, 0xCA7680, 0xCA7DB8, 0xCA8208, 0xCA8658,
    0xCA8EF8, 0xCA9770, 0xCA9FE8, 0xCAAC98, 0xCAB4B8, 0xCABCD8, 0xCAC930, 0xCAD278, 0xCADBB8, 0xCAE948, 0xCAF230, 0xCAFB18,
    0xCB0820, 0xCB0DF8, 0xCB13B8, 0xCB1D70, 0xCB22D0, 0xCB2830, 0xCB3190, 0xCB3800, 0xCB3E70, 0xCB48E0, 0xCB4F10, 0xCB5540};
// The lit scene + half-resolution layer into the post input (probe P3, Deck 2026-12-01).
const uint32_t kResolvePointPs = 0xC93C28;

enum : unsigned { TAG_COMPOSITE = 1, TAG_RESOLVE = 2 };

using SetPSConstFFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
using CreatePixelShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
using SetPixelShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using DrawPrimitiveFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIndexedPrimitiveFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DrawPrimitiveUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using DrawIndexedPrimitiveUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*,
                                                  D3DFORMAT, const void*, UINT);

CreatePixelShaderFn g_CreatePixelShader = nullptr;
SetPSConstFFn g_SetPSConstF = nullptr;
SetPixelShaderFn g_SetPixelShader = nullptr;
DrawPrimitiveFn g_DrawPrimitive = nullptr;
DrawIndexedPrimitiveFn g_DrawIndexedPrimitive = nullptr;
DrawPrimitiveUPFn g_DrawPrimitiveUP = nullptr;
DrawIndexedPrimitiveUPFn g_DrawIndexedPrimitiveUP = nullptr;

CRITICAL_SECTION g_lock;
std::map<void*, unsigned> g_ps_tags;  // only the tagged pixel shaders
unsigned g_ps_tag = 0;                // tags of the bound pixel shader
bool g_on = false;
bool g_taa = false;

// The post effects' overrides (fx.cpp) on the composite draw: the game's pixel constants c0..c15 as it last set them,
// the bound composite's g_DOF_True_K4K5 register (-1 none), what was overridden for this draw.
float g_psc[16][4];
std::map<void*, int> g_ps_dof;
int g_dof_reg = -1;
unsigned g_overridden = 0;  // bit per register
// The composite's MotionBlurAmounts (register from its constant table, -1 none) at its last draw: the scene's alpha
// is the blur mask it scales (taa.cpp).
std::map<void*, int> g_ps_blur;
int g_blur_reg = -1;
float g_blur_amounts[4];
bool g_blur_have = false;

unsigned tag_of_code(const DWORD* code) {
  const uintptr_t delta = hp_image().start - 0x400000;
  if ((uintptr_t)code == kResolvePointPs + delta) return TAG_RESOLVE;
  for (uint32_t a : kCompositePs)
    if ((uintptr_t)code == a + delta) return TAG_COMPOSITE;
  return 0;
}

HRESULT WINAPI w_CreatePixelShader(IDirect3DDevice9* d, const DWORD* code, IDirect3DPixelShader9** out) {
  HRESULT hr = g_CreatePixelShader(d, code, out);
  if (SUCCEEDED(hr) && out && *out && !hp_aa_own_flag) {
    unsigned tag = tag_of_code(code);
    EnterCriticalSection(&g_lock);
    if (tag)
      g_ps_tags[*out] = tag;
    else
      g_ps_tags.erase(*out);  // a released shader's address reused by another one
    g_ps_dof.erase(*out);
    g_ps_blur.erase(*out);
    if (tag & TAG_COMPOSITE)
      for (const HpCtabParam& q : hp_ctab((const unsigned long*)code)) {
        if (q.set != 2 || q.reg < 0 || q.reg >= 16) continue;
        if (q.name == "g_DOF_True_K4K5") g_ps_dof[*out] = q.reg;
        if (q.name == "MotionBlurAmounts") g_ps_blur[*out] = q.reg;
      }
    LeaveCriticalSection(&g_lock);
  }
  return hr;
}

HRESULT WINAPI w_SetPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s) {
  if (!hp_aa_own_flag) {
    unsigned tag = 0;
    int dof = -1, blur = -1;
    if (s) {
      EnterCriticalSection(&g_lock);
      auto it = g_ps_tags.find(s);
      if (it != g_ps_tags.end()) tag = it->second;
      auto jt = g_ps_dof.find(s);
      if (jt != g_ps_dof.end()) dof = jt->second;
      auto bt = g_ps_blur.find(s);
      if (bt != g_ps_blur.end()) blur = bt->second;
      LeaveCriticalSection(&g_lock);
    }
    g_ps_tag = tag;
    g_dof_reg = dof;
    g_blur_reg = blur;
  }
  return g_SetPixelShader(d, s);
}

HRESULT WINAPI w_SetPSConstF(IDirect3DDevice9* d, UINT start, const float* v, UINT n) {
  if (!hp_aa_own_flag && v)
    for (UINT i = 0; i < n && start + i < 16; ++i) memcpy(g_psc[start + i], v + 4 * i, 16);
  return g_SetPSConstF(d, start, v, n);
}

// The composite draw: vignette and depth of field as fx.cpp wants them; after the draw the game's values go back
// (the game skips uploads of unchanged constants, so the device must hold what it believes).
void fx_override(IDirect3DDevice9* d) {
  g_overridden = 0;
  if (!g_SetPSConstF) return;
  const float vig = hp_fx_vignette();
  if (vig < 0.999f) {
    float c[4] = {g_psc[1][0] * vig, g_psc[1][1] * vig, g_psc[1][2] * vig, g_psc[1][3]};
    g_SetPSConstF(d, 1, c, 1);
    g_overridden |= 1u << 1;
  }
  if (!hp_fx_dof() && g_dof_reg >= 0) {
    float c[4] = {0, 0, g_psc[g_dof_reg][2], g_psc[g_dof_reg][3]};
    g_SetPSConstF(d, g_dof_reg, c, 1);
    g_overridden |= 1u << g_dof_reg;
  }
}

void fx_restore(IDirect3DDevice9* d) {
  for (int r = 0; r < 16 && g_overridden; ++r)
    if (g_overridden & (1u << r)) {
      g_SetPSConstF(d, r, g_psc[r], 1);
      g_overridden &= ~(1u << r);
    }
}

inline void before_draw(IDirect3DDevice9* d) {
  if (g_taa) hp_taa_draw(d, (g_ps_tag & TAG_RESOLVE) != 0);
  if (g_ps_tag & TAG_COMPOSITE) {
    g_blur_have = g_blur_reg >= 0;  // a composite without motion blur does not read the mask
    if (g_blur_have) memcpy(g_blur_amounts, g_psc[g_blur_reg], sizeof g_blur_amounts);
    fx_override(d);
    if (g_taa) hp_taa_composite(d, true);
  }
}

inline void after_draw(IDirect3DDevice9* d) {
  if (g_ps_tag & TAG_COMPOSITE) {
    if (g_taa) hp_taa_composite(d, false);
    fx_restore(d);
    hp_smaa_split(d);
    hp_hdr_split(d);  // the scene copy after SMAA, so both see the same picture
  }
}

HRESULT WINAPI w_DrawPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT s, UINT n) {
  if (hp_aa_own_flag) return g_DrawPrimitive(d, t, s, n);
  before_draw(d);
  HRESULT hr = g_DrawPrimitive(d, t, s, n);
  after_draw(d);
  return hr;
}

HRESULT WINAPI w_DrawIndexedPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT b, UINT mi, UINT nv, UINT si,
                                      UINT n) {
  if (hp_aa_own_flag) return g_DrawIndexedPrimitive(d, t, b, mi, nv, si, n);
  before_draw(d);
  HRESULT hr = g_DrawIndexedPrimitive(d, t, b, mi, nv, si, n);
  after_draw(d);
  return hr;
}

HRESULT WINAPI w_DrawPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT n, const void* p, UINT stride) {
  if (hp_aa_own_flag) return g_DrawPrimitiveUP(d, t, n, p, stride);
  before_draw(d);
  HRESULT hr = g_DrawPrimitiveUP(d, t, n, p, stride);
  after_draw(d);
  return hr;
}

HRESULT WINAPI w_DrawIndexedPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT mi, UINT nv, UINT n,
                                        const void* idx, D3DFORMAT f, const void* v, UINT stride) {
  if (hp_aa_own_flag) return g_DrawIndexedPrimitiveUP(d, t, mi, nv, n, idx, f, v, stride);
  before_draw(d);
  HRESULT hr = g_DrawIndexedPrimitiveUP(d, t, mi, nv, n, idx, f, v, stride);
  after_draw(d);
  return hr;
}

// One slot: our wrap goes in front of whatever is there (the render probe's wrap, or d3d9's own function).
template <class F>
bool wrap(void** vt, int slot, F hook, F* orig) {
  if (vt[slot] == (void*)hook) return true;  // a second device of the same class: already in
  void* old = nullptr;
  if (!hp_ptr_write(&vt[slot], (void*)hook, &old)) return false;
  *orig = (F)old;
  return true;
}

}  // namespace

bool hp_rhooks_blur_amounts(float* out) {
  if (!g_blur_have) return false;
  memcpy(out, g_blur_amounts, sizeof g_blur_amounts);
  return true;
}

void hp_aa_own(bool on) {
  InterlockedExchange(&hp_aa_own_flag, on ? 1 : 0);
  hp_rprobe_mute(on);
}

bool hp_rhooks_device(void* device, bool taa) {
  if (g_on) return true;
  InitializeCriticalSection(&g_lock);
  void** vt = *(void***)device;
  bool ok = wrap(vt, 106, w_CreatePixelShader, &g_CreatePixelShader) &&
            wrap(vt, 107, w_SetPixelShader, &g_SetPixelShader) && wrap(vt, 81, w_DrawPrimitive, &g_DrawPrimitive) &&
            wrap(vt, 82, w_DrawIndexedPrimitive, &g_DrawIndexedPrimitive) &&
            wrap(vt, 83, w_DrawPrimitiveUP, &g_DrawPrimitiveUP) &&
            wrap(vt, 84, w_DrawIndexedPrimitiveUP, &g_DrawIndexedPrimitiveUP) &&
            wrap(vt, 109, w_SetPSConstF, &g_SetPSConstF);
  g_on = ok;
  g_taa = ok && taa;
  hp_log("[aa] render hooks %s (device vtable %p)", ok ? "in" : "FAILED", (void*)vt);
  return ok;
}
