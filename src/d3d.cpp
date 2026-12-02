// D3D9: the exe's Direct3DCreate9 import -> IDirect3D9::CreateDevice -> IDirect3DDevice9::Present. Frame times
// (a [frames] line a minute) and test shots (hp-<name>.bmp beside the DLL, the next presented frame).
#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <string>
#include "common.h"
#include "iat.h"

using CreateFn = IDirect3D9*(WINAPI*)(UINT);
using CreateDeviceFn = HRESULT(WINAPI*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                        IDirect3DDevice9**);
using PresentFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using ResetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

static CreateFn g_create = nullptr;
static CreateDeviceFn g_create_device = nullptr;
static PresentFn g_present = nullptr;
static ResetFn g_reset = nullptr;
static bool g_smaa = false;  // SMAA in place (known exe; on or off by aa / the menu)
static bool g_taa = false;   // TAA in place (known exe; on or off by aa / the menu)
static IDirect3D9* g_d3d = nullptr;  // the game's IDirect3D9 (the HDR check of the d3d9 at Reset)
static void** g_create_slot = nullptr;
static CRITICAL_SECTION g_shot_lock;
static std::string g_shot;  // pending shot name

void hp_shot_request(const char* name) {
  EnterCriticalSection(&g_shot_lock);
  g_shot = name;
  LeaveCriticalSection(&g_shot_lock);
}

static void save_shot(IDirect3DDevice9* dev, const std::string& name) {
  IDirect3DSurface9 *bb = nullptr, *sys = nullptr;
  D3DSURFACE_DESC d;
  HRESULT hr = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
  if (FAILED(hr)) {
    hp_log("[shot] GetBackBuffer failed 0x%08lX", hr);
    return;
  }
  bb->GetDesc(&d);
  if (d.Format != D3DFMT_X8R8G8B8 && d.Format != D3DFMT_A8R8G8B8 && d.Format != D3DFMT_A2R10G10B10) {
    hp_log("[shot] back buffer format %d not supported", (int)d.Format);
    bb->Release();
    return;
  }
  hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr);
  if (SUCCEEDED(hr)) hr = dev->GetRenderTargetData(bb, sys);
  D3DLOCKED_RECT lr;
  if (SUCCEEDED(hr)) hr = sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
  if (SUCCEEDED(hr)) {
    std::wstring path = hp_dir() + L"hp-" + std::wstring(name.begin(), name.end()) + L".bmp";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
      BITMAPFILEHEADER fh = {};
      BITMAPINFOHEADER ih = {};
      DWORD row = d.Width * 4, img = row * d.Height;
      fh.bfType = 0x4D42;
      fh.bfOffBits = sizeof fh + sizeof ih;
      fh.bfSize = fh.bfOffBits + img;
      ih.biSize = sizeof ih;
      ih.biWidth = (LONG)d.Width;
      ih.biHeight = -(LONG)d.Height;
      ih.biPlanes = 1;
      ih.biBitCount = 32;
      ih.biSizeImage = img;
      DWORD w;
      WriteFile(f, &fh, sizeof fh, &w, nullptr);
      WriteFile(f, &ih, sizeof ih, &w, nullptr);
      std::string line(row, 0);
      for (UINT y = 0; y < d.Height; ++y) {
        const char* src = (const char*)lr.pBits + y * lr.Pitch;
        if (d.Format == D3DFMT_A2R10G10B10) {  // 10 bits a channel down to 8 (with HDR on: PQ codes)
          const uint32_t* px = (const uint32_t*)src;
          for (UINT x = 0; x < d.Width; ++x) {
            const uint32_t v = px[x];
            line[4 * x] = (char)((v >> 2) & 0xFF);
            line[4 * x + 1] = (char)((v >> 12) & 0xFF);
            line[4 * x + 2] = (char)((v >> 22) & 0xFF);
            line[4 * x + 3] = (char)0xFF;
          }
          src = line.data();
        }
        WriteFile(f, src, row, &w, nullptr);
      }
      CloseHandle(f);
      hp_log("[shot] hp-%s.bmp %ux%u", name.c_str(), d.Width, d.Height);
    }
    sys->UnlockRect();
  } else {
    hp_log("[shot] capture failed 0x%08lX", hr);
  }
  if (sys) sys->Release();
  bb->Release();
}

// Hold: frames are rendered but not shown, so the last shown picture stays (skip_startup hides the login screens
// this way). Ends by hp_present_hold(false) or after its time limit.
static volatile LONG g_hold_until = 0;  // hp_now_ms() value, 0 = off
static long g_held = 0;

void hp_present_hold(bool on, int max_ms) {
  InterlockedExchange(&g_hold_until, on ? (LONG)(hp_now_ms() + max_ms) : 0);
  hp_log("[d3d] present hold %s", on ? "on" : "off");
}

static HRESULT WINAPI hk_present(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r) {
  LONG hold = g_hold_until;
  if (hold) {
    if (hp_now_ms() < (double)hold) {
      ++g_held;
      Sleep(15);  // keep about the stock pace while nothing is shown
      return D3D_OK;
    }
    InterlockedCompareExchange(&g_hold_until, 0, hold);
    hp_log("[d3d] present hold ended by its time limit");
  }
  if (g_held) {
    hp_log("[d3d] %ld frames held", g_held);
    g_held = 0;
  }
  static double last = 0, window_start = 0, worst = 0;
  static long frames = 0, total = 0;
  double now = hp_now_ms();
  if (last > 0 && now - last > worst) worst = now - last;
  last = now;
  ++frames;
  if (++total == 1) {
    window_start = now;
    hp_log("[d3d] first present");
  }
  if (now - window_start >= 60000) {
    hp_log("[frames] %ld frames in %.0f ms: %.1f fps, worst %.1f ms", frames, now - window_start,
           frames * 1000.0 / (now - window_start), worst);
    frames = 0;
    worst = 0;
    window_start = now;
  }
  hp_rprobe_present(dev);
  if (g_smaa) hp_smaa_present(dev);  // before the shot, so test shots show the filtered frame
  if (g_taa) hp_taa_present(dev);    // end of the frame: jitter set back, the next offset chosen
  hp_sound_tick();
  hp_sound_frame();
  hp_fps_present();
  hp_fx_tick();
  hp_menu_present(dev);              // the settings menu over everything (not filtered, not jittered)
  hp_hdr_present(dev);               // the HDR10 encoding of the whole frame, menu included
  EnterCriticalSection(&g_shot_lock);
  std::string shot;
  shot.swap(g_shot);
  LeaveCriticalSection(&g_shot_lock);
  if (!shot.empty()) save_shot(dev, shot);
  // Vsync off (fps.cpp): the implicit swap chain's Present with D3DPRESENT_FORCEIMMEDIATE, the same present the
  // device's own makes, at interval 0. A refusal (native Direct3D 9 without Ex) keeps vsync on from then on.
#ifndef D3DPRESENT_FORCEIMMEDIATE
#define D3DPRESENT_FORCEIMMEDIATE 0x00000100L  // d3d9.h has it only for the Ex headers
#endif
  static bool immediate_refused = false;
  if (!hp_fps_vsync() && !immediate_refused) {
    IDirect3DSwapChain9* sc = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &sc)) && sc) {
      const HRESULT hr = sc->Present(a, b, w, r, D3DPRESENT_FORCEIMMEDIATE);
      sc->Release();
      if (hr != D3DERR_INVALIDCALL) return hr;
    }
    immediate_refused = true;
    hp_log("[fps] the swap chain refuses an immediate present: vsync stays on");
  }
  return g_present(dev, a, b, w, r);
}

// The settings menu's and the aa passes' default-pool objects must be gone before the device is reset.
static HRESULT WINAPI hk_reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
  hp_menu_before_reset(dev);
  if (g_smaa) hp_smaa_before_reset(dev);
  if (g_taa) hp_taa_before_reset(dev);
  hp_hdr_before_reset(dev);
  const unsigned want = pp && g_d3d ? hp_hdr_backbuffer_format(g_d3d) : 0;
  HRESULT hr = E_FAIL;
  unsigned got = pp ? (unsigned)pp->BackBufferFormat : 0;
  const unsigned rate = pp && !pp->Windowed ? hp_fps_refresh() : 0;
  const UINT game_refresh = pp ? pp->FullScreen_RefreshRateInHz : 0;
  for (int pass = rate && rate != game_refresh ? 0 : 1; pass < 2; ++pass) {
    if (pp) pp->FullScreen_RefreshRateInHz = pass == 0 ? rate : game_refresh;
    if (want && pp->BackBufferFormat != (D3DFORMAT)want && pp->MultiSampleType == D3DMULTISAMPLE_NONE) {
      D3DPRESENT_PARAMETERS mine = *pp;
      mine.BackBufferFormat = (D3DFORMAT)want;
      hr = g_reset(dev, &mine);
      if (SUCCEEDED(hr)) {
        mine.BackBufferFormat = pp->BackBufferFormat;  // the game keeps seeing its own format
        *pp = mine;
        got = want;
      } else {
        hp_log("[d3d] Reset with the 10-bit back buffer failed (0x%08lX); again with the game's format", hr);
        hr = g_reset(dev, pp);
      }
    } else {
      hr = g_reset(dev, pp);
    }
    if (pass == 0) hp_log("[fps] Reset refresh %u -> %u: 0x%08lX", game_refresh, rate, (unsigned long)hr);
    if (SUCCEEDED(hr)) break;
  }
  if (pp) pp->FullScreen_RefreshRateInHz = game_refresh;
  hp_log("[d3d] Reset %ux%u windowed %d format %d (device %u) msaa %d: 0x%08lX", pp ? pp->BackBufferWidth : 0,
         pp ? pp->BackBufferHeight : 0, pp ? pp->Windowed : -1, pp ? (int)pp->BackBufferFormat : -1, got,
         pp ? (int)pp->MultiSampleType : -1, hr);
  if (SUCCEEDED(hr)) hp_hdr_device(dev, got);
  return hr;
}

static HRESULT WINAPI hk_create_device(IDirect3D9* d3d, UINT ad, D3DDEVTYPE type, HWND wnd, DWORD flags,
                                       D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
  g_d3d = d3d;
  // HDR: the device is made with a 10-bit back buffer (hdr.cpp); refused: again with the game's own format.
  const unsigned want = pp && out ? hp_hdr_backbuffer_format(d3d) : 0;
  unsigned got = pp ? (unsigned)pp->BackBufferFormat : 0;
  // Frame rate (fps.cpp): full screen at the chosen refresh; refused: the game's own. The game keeps seeing its 60.
  const unsigned rate = pp && !pp->Windowed ? hp_fps_refresh() : 0;
  const UINT game_refresh = pp ? pp->FullScreen_RefreshRateInHz : 0;
  HRESULT hr = E_FAIL;
  for (int pass = rate && rate != game_refresh ? 0 : 1; pass < 2; ++pass) {
    if (pp) pp->FullScreen_RefreshRateInHz = pass == 0 ? rate : game_refresh;
    if (want && pp->BackBufferFormat != (D3DFORMAT)want && pp->MultiSampleType == D3DMULTISAMPLE_NONE) {
      D3DPRESENT_PARAMETERS mine = *pp;
      mine.BackBufferFormat = (D3DFORMAT)want;
      hr = g_create_device(d3d, ad, type, wnd, flags, &mine, out);
      if (SUCCEEDED(hr)) {
        mine.BackBufferFormat = pp->BackBufferFormat;  // the game keeps seeing its own format
        *pp = mine;
        got = want;
      } else {
        hp_log("[d3d] CreateDevice with the 10-bit back buffer failed (0x%08lX); again with the game's format", hr);
        hr = g_create_device(d3d, ad, type, wnd, flags, pp, out);
      }
    } else {
      hr = g_create_device(d3d, ad, type, wnd, flags, pp, out);
    }
    if (pass == 0) hp_log("[fps] CreateDevice refresh %u -> %u: 0x%08lX%s", game_refresh, rate, (unsigned long)hr,
                          SUCCEEDED(hr) ? "" : "; again with the game's");
    if (SUCCEEDED(hr)) break;
  }
  hp_log("[d3d] CreateDevice %ux%u windowed %d format %d (device %u) msaa %d interval 0x%X refresh %u flags 0x%lX: "
         "0x%08lX",
         pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0, pp ? pp->Windowed : -1,
         pp ? (int)pp->BackBufferFormat : -1, got, pp ? (int)pp->MultiSampleType : -1,
         pp ? pp->PresentationInterval : 0, pp ? pp->FullScreen_RefreshRateInHz : 0, (unsigned long)flags, hr);
  if (pp) pp->FullScreen_RefreshRateInHz = game_refresh;
  if (SUCCEEDED(hr) && out && *out) hp_hdr_device(*out, got);
  if (SUCCEEDED(hr) && out && *out && !g_present) {
    void** vt = *(void***)*out;
    void* old;
    if (hp_ptr_write(&vt[17], (void*)hk_present, &old)) g_present = (PresentFn)old;
    hp_log("[d3d] Present hooked (device vtable %p)", (void*)vt);
    if (hp_ptr_write(&vt[16], (void*)hk_reset, &old)) {
      g_reset = (ResetFn)old;
      hp_log("[d3d] Reset hooked");
    } else {
      g_smaa = g_taa = false;  // without the Reset wrap the default-pool targets would block a Reset
      hp_menu_off();
      hp_hdr_device(*out, 0);
      hp_log("[d3d] cannot wrap Reset: aa and the settings menu off");
    }
  }
  if (SUCCEEDED(hr) && out && *out) {
    static bool probed = false;
    if (!probed) {
      probed = true;
      hp_rprobe_device(*out);
    }
  }
  if (SUCCEEDED(hr) && out && *out) hp_lod_start();
  if (SUCCEEDED(hr) && out && *out) hp_aniso_device(*out);  // before the aa wraps: theirs call into it
  // On the known exe both aa passes are always in place (the settings menu switches between them while the game
  // runs); only the one chosen does any work.
  if (SUCCEEDED(hr) && out && *out && g_smaa) {
    hp_aa_own(true);
    hp_smaa_device(*out);  // compiles only when SMAA is on
    hp_aa_own(false);
  }
  if (SUCCEEDED(hr) && out && *out && (g_smaa || g_taa)) {
    if (hp_rhooks_device(*out, g_taa))  // after the probe's wraps, so ours call into them
      hp_taa_device(*out);
    else
      g_taa = false;
  }
  return hr;
}

static IDirect3D9* WINAPI hk_create(UINT sdk) {
  hp_game_code_ran = 1;
  hp_fps_apply();
  IDirect3D9* d = g_create(sdk);
  hp_log("[d3d] Direct3DCreate9(%u) = %p", sdk, (void*)d);
  if (d && !g_create_device) {
    void** vt = *(void***)d;
    void* old;
    if (hp_ptr_write(&vt[16], (void*)hk_create_device, &old)) g_create_device = (CreateDeviceFn)old;
  }
  return d;
}

void hp_d3d_start() {
  InitializeCriticalSection(&g_shot_lock);
  g_smaa = hp_smaa_init();
  g_taa = hp_taa_init();
  hp_hdr_init();
  hp_aniso_init();
  hp_lod_init();
  hp_sound_init();
  hp_fx_init();
  hp_fps_init();
  void** slot = hp_iat_slot("d3d9.dll", "Direct3DCreate9");
  if (!slot) {
    hp_log("[d3d] no Direct3DCreate9 import");
    return;
  }
  void* old;
  if (hp_ptr_write(slot, (void*)hk_create, &old)) {
    g_create = (CreateFn)old;
    g_create_slot = slot;
    hp_log("[d3d] Direct3DCreate9 import slot %p hooked", (void*)slot);
  }
}

void hp_d3d_recheck() {
  if (g_create_slot && *g_create_slot != (void*)hk_create) {
    hp_log("[d3d] import slot was rewritten after start; hooking again");
    void* old;
    if (hp_ptr_write(g_create_slot, (void*)hk_create, &old)) g_create = (CreateFn)old;
  }
}
