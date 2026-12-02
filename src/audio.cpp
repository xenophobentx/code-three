// DirectSound probe and output-channel limit (conf `audio_log`, `audio_channels`; both off by default).
//
// The game's audio is RwAudioCore: it mixes everything in software and writes the result into ONE DirectSound
// secondary ring buffer (500 ms, flags GETCURRENTPOSITION2 | GLOBALFOCUS, no volume control, no 3D), after it
// probed the primary buffer with SetFormat for 1, 2, 4, 6 and 8 channels at 44100 Hz and kept the largest one
// that worked (code at 0x9E8830 / 0x9DF8E0). So nothing can be balanced per sound here; this file only:
//  - audio_log = true: logs DirectSoundCreate, cooperative level, caps, every buffer creation (flags, size,
//    format), every primary SetFormat (channels, mask, rate, result), and every 5 s the secondary buffer's
//    Lock count and how far ahead of the play cursor the game writes (min / avg ms; low = crackle risk);
//  - audio_channels = 2 (or 1/4/6/8): the primary SetFormat is refused for more channels than that, so the
//    game's own probe settles on that count and RwAudioCore pans / downmixes itself instead of the system
//    (Proton's dsound gave broken centre / LFE / rear output in Rivals). 0 / empty: the game's choice.
// Hooks: the DSOUND ordinal-1 import slot (DirectSoundCreate) and vtable slots of the objects it returns.
#include <windows.h>
#include <mmreg.h>
#include <dsound.h>
#include "common.h"
#include "iat.h"

namespace {

const uintptr_t kDsCreateSlot = 0xC3B028;  // NFS11.exe IAT: DSOUND.dll ordinal 1 (DirectSoundCreate)

bool g_log = false;
int g_max_ch = 0;

using CreateFn = HRESULT(WINAPI*)(LPCGUID, LPDIRECTSOUND*, LPUNKNOWN);
CreateFn g_create = nullptr;

// IDirectSound
using CreateBufFn = HRESULT(WINAPI*)(IDirectSound*, LPCDSBUFFERDESC, LPDIRECTSOUNDBUFFER*, LPUNKNOWN);
using GetCapsFn = HRESULT(WINAPI*)(IDirectSound*, LPDSCAPS);
using CoopFn = HRESULT(WINAPI*)(IDirectSound*, HWND, DWORD);
CreateBufFn g_create_buf = nullptr;
GetCapsFn g_get_caps = nullptr;
CoopFn g_coop = nullptr;

// IDirectSoundBuffer: primary and secondary buffers may have different vtables (Wine: they do), so the
// originals are kept per vtable.
using PosFn = HRESULT(WINAPI*)(IDirectSoundBuffer*, LPDWORD, LPDWORD);
using LockFn = HRESULT(WINAPI*)(IDirectSoundBuffer*, DWORD, DWORD, LPVOID*, LPDWORD, LPVOID*, LPDWORD, DWORD);
using PlayFn = HRESULT(WINAPI*)(IDirectSoundBuffer*, DWORD, DWORD, DWORD);
using SetFmtFn = HRESULT(WINAPI*)(IDirectSoundBuffer*, LPCWAVEFORMATEX);
struct BufVt {
  void** vt;
  PosFn pos;
  LockFn lock;
  PlayFn play;
  SetFmtFn setfmt;
};
BufVt g_vts[4];
volatile LONG g_nvts = 0;

const BufVt* vt_of(IDirectSoundBuffer* b) {
  void** vt = *(void***)b;
  for (LONG i = 0; i < g_nvts; ++i)
    if (g_vts[i].vt == vt) return &g_vts[i];
  return nullptr;
}

// The secondary ring buffer the game streams into (the last one created without PRIMARYBUFFER).
IDirectSoundBuffer* g_ring = nullptr;
DWORD g_ring_bytes = 0, g_ring_bps = 0;
// Lock statistics, audio thread only; printed every 5 s.
double g_win_start = 0;
long g_locks = 0, g_low = 0;
double g_gap_min = 1e9, g_gap_sum = 0;
long g_gap_n = 0;

const char* fmt_tag(const WAVEFORMATEX* f) {
  if (f->wFormatTag == WAVE_FORMAT_PCM) return "pcm";
  if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) return "ext";
  if (f->wFormatTag == 3) return "float";
  return "other";
}

void log_fmt(const char* what, const WAVEFORMATEX* f, HRESULT hr) {
  if (!f) {
    hp_log("[audio] %s: no format: 0x%08lX", what, (unsigned long)hr);
    return;
  }
  unsigned long mask = 0;
  if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22)
    mask = ((const WAVEFORMATEXTENSIBLE*)f)->dwChannelMask;
  hp_log("[audio] %s: %s %u ch %lu Hz %u bit, mask 0x%lX, %lu B/s: 0x%08lX", what, fmt_tag(f), f->nChannels,
         (unsigned long)f->nSamplesPerSec, f->wBitsPerSample, mask, (unsigned long)f->nAvgBytesPerSec,
         (unsigned long)hr);
}

HRESULT WINAPI hk_setfmt(IDirectSoundBuffer* b, LPCWAVEFORMATEX f) {
  const BufVt* v = vt_of(b);
  if (!v) return DSERR_GENERIC;
  if (g_max_ch > 0 && f && f->nChannels > g_max_ch) {
    if (g_log) log_fmt("primary SetFormat refused (audio_channels)", f, DSERR_BADFORMAT);
    return DSERR_BADFORMAT;
  }
  HRESULT hr = v->setfmt(b, f);
  if (g_log) log_fmt("primary SetFormat", f, hr);
  return hr;
}

HRESULT WINAPI hk_play(IDirectSoundBuffer* b, DWORD r, DWORD prio, DWORD flags) {
  const BufVt* v = vt_of(b);
  if (!v) return DSERR_GENERIC;
  HRESULT hr = v->play(b, r, prio, flags);
  hp_log("[audio] Play %p flags 0x%lX: 0x%08lX", (void*)b, (unsigned long)flags, (unsigned long)hr);
  return hr;
}

HRESULT WINAPI hk_lock(IDirectSoundBuffer* b, DWORD off, DWORD n, LPVOID* p1, LPDWORD n1, LPVOID* p2, LPDWORD n2,
                       DWORD flags) {
  const BufVt* v = vt_of(b);
  if (!v) return DSERR_GENERIC;
  if (b == g_ring && g_ring_bytes && g_ring_bps) {
    DWORD play = 0, write = 0;
    if (SUCCEEDED(v->pos(b, &play, &write))) {
      // how much audio is queued in front of the play cursor when the game writes at off
      DWORD ahead = (off + g_ring_bytes - play) % g_ring_bytes;
      double ms = ahead * 1000.0 / g_ring_bps;
      if (ms < g_gap_min) g_gap_min = ms;
      g_gap_sum += ms;
      ++g_gap_n;
      if (ms < 20) ++g_low;
    }
    ++g_locks;
    double now = hp_now_ms();
    if (g_win_start == 0) g_win_start = now;
    if (now - g_win_start >= 5000) {
      hp_log("[audio] ring: %ld locks in %.1f s, queued ahead of play min %.1f ms avg %.1f ms, %ld under 20 ms",
             g_locks, (now - g_win_start) / 1000, g_gap_n ? g_gap_min : -1.0, g_gap_n ? g_gap_sum / g_gap_n : -1.0,
             g_low);
      g_win_start = now;
      g_locks = g_low = g_gap_n = 0;
      g_gap_min = 1e9;
      g_gap_sum = 0;
    }
  }
  return v->lock(b, off, n, p1, n1, p2, n2, flags);
}

void hook_buffer(IDirectSoundBuffer* b) {
  void** vt = *(void***)b;
  if (vt_of(b) || g_nvts >= 4) return;
  BufVt& v = g_vts[g_nvts];
  v.vt = vt;
  v.pos = (PosFn)vt[4];
  v.lock = (LockFn)vt[11];
  v.play = (PlayFn)vt[12];
  v.setfmt = (SetFmtFn)vt[14];
  InterlockedIncrement(&g_nvts);  // published before the slots point at our wraps
  void* old;
  bool ok = hp_ptr_write(&vt[14], (void*)hk_setfmt, &old);
  if (g_log) {
    ok = hp_ptr_write(&vt[11], (void*)hk_lock, &old) && ok;
    ok = hp_ptr_write(&vt[12], (void*)hk_play, &old) && ok;
  }
  hp_log("[audio] buffer vtable %p hooked: %s", (void*)vt, ok ? "ok" : "FAILED");
}

HRESULT WINAPI hk_create_buf(IDirectSound* ds, LPCDSBUFFERDESC d, LPDIRECTSOUNDBUFFER* out, LPUNKNOWN u) {
  HRESULT hr = g_create_buf(ds, d, out, u);
  bool primary = d && (d->dwFlags & DSBCAPS_PRIMARYBUFFER);
  if (g_log && d) {
    hp_log("[audio] CreateSoundBuffer %s flags 0x%lX bytes %lu (caller %p): 0x%08lX -> %p",
           primary ? "primary" : "secondary", (unsigned long)d->dwFlags, (unsigned long)d->dwBufferBytes,
           __builtin_return_address(0), (unsigned long)hr, out && SUCCEEDED(hr) ? (void*)*out : nullptr);
    if (d->lpwfxFormat) log_fmt("  buffer format", d->lpwfxFormat, hr);
  }
  if (SUCCEEDED(hr) && out && *out) {
    hook_buffer(*out);
    if (!primary && d && d->lpwfxFormat) {
      g_ring = *out;
      g_ring_bytes = d->dwBufferBytes;
      g_ring_bps = d->lpwfxFormat->nAvgBytesPerSec;
    }
  }
  return hr;
}

HRESULT WINAPI hk_get_caps(IDirectSound* ds, LPDSCAPS c) {
  HRESULT hr = g_get_caps(ds, c);
  if (SUCCEEDED(hr) && c)
    hp_log("[audio] GetCaps flags 0x%lX secondary rate %lu..%lu Hz, hw buffers %lu: 0x%08lX",
           (unsigned long)c->dwFlags, (unsigned long)c->dwMinSecondarySampleRate,
           (unsigned long)c->dwMaxSecondarySampleRate, (unsigned long)c->dwMaxHwMixingAllBuffers, (unsigned long)hr);
  return hr;
}

HRESULT WINAPI hk_coop(IDirectSound* ds, HWND w, DWORD level) {
  HRESULT hr = g_coop(ds, w, level);
  hp_log("[audio] SetCooperativeLevel %lu: 0x%08lX", (unsigned long)level, (unsigned long)hr);
  return hr;
}

HRESULT WINAPI hk_create(LPCGUID guid, LPDIRECTSOUND* out, LPUNKNOWN u) {
  HRESULT hr = g_create(guid, out, u);
  hp_log("[audio] DirectSoundCreate(%s): 0x%08lX", guid ? "device" : "default", (unsigned long)hr);
  if (SUCCEEDED(hr) && out && *out && !g_create_buf) {
    void** vt = *(void***)*out;
    void* old;
    if (hp_ptr_write(&vt[3], (void*)hk_create_buf, &old)) g_create_buf = (CreateBufFn)old;
    if (g_log && hp_ptr_write(&vt[4], (void*)hk_get_caps, &old)) g_get_caps = (GetCapsFn)old;
    if (g_log && hp_ptr_write(&vt[6], (void*)hk_coop, &old)) g_coop = (CoopFn)old;
    hp_log("[audio] IDirectSound vtable %p hooked", (void*)vt);
  }
  return hr;
}

// The slot must hold dsound's DirectSoundCreate (or already our hook).
bool slot_ok() {
  HMODULE m = GetModuleHandleA("dsound.dll");
  void* want = m ? (void*)GetProcAddress(m, "DirectSoundCreate") : nullptr;
  void* cur = nullptr;
  if (!hp_read((void*)kDsCreateSlot, &cur, sizeof cur)) return false;
  return cur && (cur == want || cur == (void*)hk_create);
}

void hook_slot(const char* when) {
  void** slot = (void**)kDsCreateSlot;
  if (*slot == (void*)hk_create) return;
  if (!slot_ok()) {
    hp_log("[audio] DSOUND ordinal-1 slot does not hold DirectSoundCreate (%s): not hooked", when);
    return;
  }
  void* old;
  if (hp_ptr_write(slot, (void*)hk_create, &old)) {
    g_create = (CreateFn)old;
    hp_log("[audio] DirectSoundCreate import slot hooked (%s)", when);
  }
}

}  // namespace

void hp_audio_start() {
  g_log = hp_conf_bool("audio_log", false);
  g_max_ch = hp_conf_int("audio_channels", 0);
  if (g_max_ch < 0 || g_max_ch > 8) g_max_ch = 0;
  if (!g_log && !g_max_ch) return;
  if (!hp_exe_known()) return;
  hp_log("[audio] audio_log %d, audio_channels %d", g_log ? 1 : 0, g_max_ch);
  hook_slot("start");
}

void hp_audio_recheck() {
  if ((g_log || g_max_ch) && hp_exe_known()) hook_slot("game code running");
}
