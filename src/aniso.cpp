// Anisotropic texture filtering (conf `anisotropy` = 1 | 2 | 4 | 8 | 16, default 16; the menu changes it live).
// The game samples its textures with plain linear (trilinear) filtering, so road markings and ground textures seen
// at a low angle go blurry a few metres ahead. A device vtable wrap on SetSamplerState (slot 69, data write in d3d9's
// memory like the other wraps; no game code is written) turns the game's LINEAR minification filter on pixel
// samplers 0-15 into ANISOTROPIC with the chosen MAXANISOTROPY. A sampler whose footprint is not stretched (the
// full-screen post passes) gives the same result as linear, so the post chain is not changed. Point-sampled
// samplers (shadow maps, lookup tables) are left alone. The patch's own passes (hp_aa_own) pass through untouched.
#include <windows.h>
#include <d3d9.h>
#include "common.h"
#include "iat.h"

namespace {

using SetSamplerStateFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
SetSamplerStateFn g_SetSamplerState = nullptr;
volatile LONG g_level = 16;  // 1: off
bool g_wrapped = false;
volatile LONG g_seen[4];     // test aid: the game's MINFILTER values (point, linear, anisotropic, other)
volatile LONG g_calls = 0;

int clamp_level(int v) { return v >= 16 ? 16 : v >= 8 ? 8 : v >= 4 ? 4 : v >= 2 ? 2 : 1; }

HRESULT WINAPI w_SetSamplerState(IDirect3DDevice9* d, DWORD s, D3DSAMPLERSTATETYPE type, DWORD v) {
  if (s >= 16 || hp_aa_own_flag) return g_SetSamplerState(d, s, type, v);
  const LONG level = g_level;
  if (type == D3DSAMP_MINFILTER) {
    InterlockedIncrement(&g_seen[v == D3DTEXF_POINT ? 0 : v == D3DTEXF_LINEAR ? 1 : v == D3DTEXF_ANISOTROPIC ? 2 : 3]);
    if (InterlockedIncrement(&g_calls) == 20000)
      hp_log("[aniso] the game's min filters in its first 20000 sets: point %ld, linear %ld, anisotropic %ld, other %ld",
             g_seen[0], g_seen[1], g_seen[2], g_seen[3]);
    if (level > 1 && (v == D3DTEXF_LINEAR || v == D3DTEXF_ANISOTROPIC)) {
      g_SetSamplerState(d, s, D3DSAMP_MAXANISOTROPY, (DWORD)level);
      return g_SetSamplerState(d, s, type, D3DTEXF_ANISOTROPIC);
    }
  } else if (type == D3DSAMP_MAXANISOTROPY && level > 1) {
    v = (DWORD)level;
  }
  return g_SetSamplerState(d, s, type, v);
}

}  // namespace

void hp_aniso_init() {
  g_level = clamp_level(hp_conf_int("anisotropy", 16));
  hp_log("[aniso] anisotropic filtering %ldx%s", (long)g_level, g_level > 1 ? "" : " (off)");
}

void hp_aniso_device(void* device) {
  if (g_wrapped || !device || !hp_exe_known()) return;
  void** vt = *(void***)device;
  void* old = nullptr;
  if (vt[69] == (void*)w_SetSamplerState) return;
  if (!hp_ptr_write(&vt[69], (void*)w_SetSamplerState, &old)) {
    hp_log("[aniso] cannot wrap SetSamplerState: off");
    return;
  }
  g_SetSamplerState = (SetSamplerStateFn)old;
  g_wrapped = true;
}

void hp_aniso_set(int level) {
  InterlockedExchange(&g_level, clamp_level(level));
  hp_log("[aniso] set %ldx", (long)g_level);
}
