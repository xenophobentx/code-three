// The game's mixer buses: player engine balance (conf `engine_volume`), a small mixer for the buses the game has no
// slider for (conf `mix_*`), and the output headroom (conf `audio_headroom`). All in dB, all live from the menu.
//
// Static reading of the supported exe (docs/audio-plan.md, "The mixer buses"): the audio object (pointer at
// *(0xE25288) + 4) holds 14 bus records from +0xFF90, 0xC4 bytes apart (0 World, 1 Player, 2 UI, 3 Speech, 4 Music,
// 5 Movie, 6 Dominant, 7 Competitor, 8 Surfaces, 9 Skids, 10 Sub, 11 Dom Sub, 12 3D, 13 Final). The float at +0x10
// of a record is the bus's linear volume: the game's per-frame bus update (0x86C8C0) multiplies it into the gains
// of the bus's panner plug-in, before the bus's compressor and sends. Nothing smooths or rewrites it: the
// constructor (0x869F00) sets 1.0 and the only other writer is the volume command of the game's three sliders
// (0x66C670 -> 0x66B6CC): music -> 4, speech -> 3, effects -> 12, 2 and 5. Buses 0, 1, 6 .. 11 and 13 stay at 1.0.
// The graph: World, Player, Surfaces -> Sub; Dominant, Competitor, Skids -> Dom Sub; Sub, Dom Sub -> 3D; 3D, Movie,
// Music -> Final; Final, Speech, UI -> the master voice (compressor, limiter, Dac).
//
// Engine volume, measured on the Deck (2026-12-02): raising only Bus Player by +9 dB put the mix's peaks at -1.5 dBFS
// against the final limiter, so the engine got louder by far less than asked. So the balance is split: Bus Player
// goes up by half the dB and World, Dominant and Competitor go down by the other half. The relative change is the
// full dB, with less pressure on the limiter. The mixer's dB of a bus multiplies on top of that.
// One aligned 4-byte store per bus, checked once a second (the audio object may be rebuilt); a bus whose gain is not
// a plausible value is left alone, and a bus the patch has not changed is not written at all.
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "common.h"

namespace {

constexpr uint32_t kAudioHolder = 0xE25288;
constexpr uint32_t kBus0Gain = 0xFF90 + 0x10;
constexpr uint32_t kStride = 0xC4;
constexpr int kBuses = 14;
const char* const kBusName[kBuses] = {"World", "Player", "UI", "Speech", "Music", "Movie", "Dominant",
                                      "Competitor", "Surfaces", "Skids", "Sub", "Dom Sub", "3D", "Final"};

// The buses the patch sets (none has a slider in the game). `engine`: the bus's share of engine_volume (+1 up,
// -1 down, 0 none); `key`: its mixer conf key (nullptr: none, the engine has engine_volume).
struct MixBus {
  int bus;
  int engine;
  const char* key;
  volatile float db;  // the mixer's dB, -24 .. +12
  bool ours;          // the patch has changed this bus in this audio object
};
MixBus g_mix[] = {
    {1, +1, nullptr, 0, false},        // Player: the player's car (the game's channel Master_Player_Engine)
    {0, -1, "mix_world", 0, false},    // World: everything not sent elsewhere (ambience, traffic, pass-bys, wind)
    {6, -1, "mix_dominant", 0, false}, // Dominant: the game's Master_World_Dominant group
    {7, -1, "mix_rivals", 0, false},   // Competitor: the other racers and the cops
    {8, 0, "mix_surfaces", 0, false},  // Surfaces: road and surface noise
    {9, 0, "mix_skids", 0, false},     // Skids: tyre squeal
};
constexpr float kMixMin = -24.0f, kMixMax = 12.0f;
constexpr float kGainMin = 0.0316f, kGainMax = 4.0f;  // what the patch writes: -30 .. +12 dB

volatile float g_db = 0;
double g_next_ms = 0;
uintptr_t g_last_obj = 0;
bool g_said_missing = false;
volatile LONG g_dump = 0;  // hp_sound_dump: log the buses at the next tick

uintptr_t at(uint32_t va) { return va - 0x400000 + hp_image().start; }

// ---- Output headroom and soft clip (conf `audio_headroom` dB, 0 = the game's path untouched) -------------------
// The master voice is SubMix -> Compressor1 -> MultiChannelGain -> Limiter (PML0, 0x866F10) -> Dac; the Dac's
// float -> int16 step is 0x9C2CA0 (cdecl: int16* dst, const float* src, int count), called only from 0x9ED636. It
// has no clamp (fistp: an over becomes -32768). Measured on the Deck: flat tops at +-32767 and a brick-wall limiter
// with a 0.04 ms attack. With headroom h the patch lowers Bus Final, Speech and UI (the three buses that feed the
// master voice) by h dB (less drive into the game's limiter) and its own conversion adds the h dB back with a soft knee from -3 dBFS that never passes full scale, so the
// loudness stays and peaks are rounded instead of squared. The call's rel32 is the only code write.
constexpr uint32_t kConvCall = 0x9ED636;   // e8 <rel32 to 0x9C2CA0>
constexpr uint32_t kConvFn = 0x9C2CA0;
constexpr int kFinal = 13;
constexpr uint32_t kLimCfg = 0x10B20;      // obj + this: the limiter's data (int mode, ms attack, ms release, amount, dB)
constexpr uint32_t kMasterVoice = 0x10B1C; // obj + this: master voice; its +0x5C is the Limiter plug-in
constexpr uint32_t kLimVtbl = 0xCEA5FC;

// Speech and UI do not pass through Bus Final (they go straight into the master voice), so they are lowered by the
// same factor, or the makeup would leave them louder than the rest by the headroom. Both hold the game's slider
// values (speech; effects), so the factor goes on top: a value that is not the patch's last write is the game's new
// value. With headroom 0 the game's value goes back.
struct SliderBus {
  int bus;
  float base;  // the game's value
  float ours;  // the patch's last write
  bool mine;   // the bus holds `ours` (as far as the patch knows)
};
SliderBus g_slider[] = {{2, 1, 0, false}, {3, 1, 0, false}};  // UI, Speech

volatile float g_headroom_db = 3.0f;
volatile float g_makeup = 1.0f;            // the conversion's gain (10^(h/20)); 1 with h = 0
bool g_conv_on = false, g_conv_tried = false;
volatile LONG g_soft_hits = 0;             // samples above the knee since the last report
uintptr_t g_lim = 0;                       // the Limiter plug-in, for its gain-reduction readout (+0x60)
float g_lim_min = 1.0f;
double g_next_report = 0;

constexpr float kKnee = 0.7071f;  // -3 dBFS

void __cdecl conv(int16_t* dst, const float* src, int count) {
  const float g = g_makeup * 32767.0f, k = kKnee * 32767.0f, room = 32767.0f - k;
  LONG hits = 0;
  for (int i = 0; i < count; ++i) {
    float x = src[i] * g;
    const float a = x < 0 ? -x : x;
    if (a > k) {
      ++hits;
      const float y = k + room * tanhf((a - k) / room);
      x = x < 0 ? -y : y;
    }
    int v = (int)lrintf(x);
    dst[i] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
  }
  if (hits) InterlockedExchangeAdd(&g_soft_hits, hits);
}

void conv_install() {
  if (g_conv_tried) return;
  g_conv_tried = true;
  uint8_t op = 0;
  int32_t rel = 0;
  const uintptr_t call = at(kConvCall);
  if (!hp_read((void*)call, &op, 1) || op != 0xE8 || !hp_read((void*)(call + 1), &rel, 4) ||
      call + 5 + rel != at(kConvFn)) {
    hp_log("[sound] the Dac's int16 conversion call is not where expected: headroom off");
    return;
  }
  const int32_t mine = (int32_t)((uintptr_t)&conv - (call + 5));
  g_conv_on = hp_code_write((void*)(call + 1), &mine, 4, &rel);
  hp_log("[sound] output conversion %s (headroom %.1f dB, soft knee -3 dBFS)", g_conv_on ? "replaced" : "NOT replaced",
         (float)g_headroom_db);
}

// Once: the limiter's data and plug-in (logged, not changed), for the record and the gain-reduction readout.
// The game's limiter data (read live on the Deck, 2026-12-02): mode 3 (gain smoothing), attack 0.02 ms, release
// 10 ms, amount 1 (brick wall), threshold -3 dB. A 10 ms release lets the gain follow the engine's own waveform, which
// is heard as crackle. With headroom on, the release goes to 150 ms (the game reloads this data into the plug-in
// every frame and recomputes its coefficients); with headroom 0 the game's value goes back.
constexpr float kRelease = 150.0f;
float g_game_release = -1;  // the data's value before we wrote it

void lim_release(uintptr_t obj) {
  uint32_t cfg = 0;
  if (!hp_read((void*)(obj + kLimCfg), &cfg, 4) || !cfg) return;
  float* rel = (float*)(uintptr_t)(cfg + 0x38);
  float cur = 0;
  if (!hp_read(rel, &cur, 4) || !(cur >= 1.0f && cur <= 5000.0f)) return;
  if (g_headroom_db > 0 && g_conv_on) {
    if (cur != kRelease) {
      g_game_release = cur;
      *(volatile float*)rel = kRelease;
      hp_log("[sound] game limiter release %.1f -> %.0f ms", cur, kRelease);
    }
  } else if (g_game_release > 0 && cur == kRelease) {
    *(volatile float*)rel = g_game_release;
    hp_log("[sound] game limiter release back to %.1f ms", g_game_release);
  }
}

void lim_probe(uintptr_t obj) {
  static bool said = false;
  uint32_t cfg = 0, voice = 0, lim = 0, vt = 0;
  if (!hp_read((void*)(obj + kMasterVoice), &voice, 4) || !voice || !hp_read((void*)(uintptr_t)(voice + 0x5C), &lim, 4) ||
      !lim || !hp_read((void*)(uintptr_t)lim, &vt, 4) || vt != at(kLimVtbl))
    return;
  g_lim = lim;
  if (said || !hp_read((void*)(obj + kLimCfg), &cfg, 4) || !cfg) return;
  said = true;
  int32_t mode = 0;
  float f[4] = {}, a[5] = {};
  hp_read((void*)(uintptr_t)(cfg + 0x30), &mode, 4);
  hp_read((void*)(uintptr_t)(cfg + 0x34), f, 16);
  for (int i = 0; i < 5; ++i) hp_read((void*)(uintptr_t)(lim + 0x30 + 8 * i), &a[i], 4);
  hp_log("[sound] game limiter data: mode %d, attack %.3f ms, release %.1f ms, amount %.2f, threshold %.2f dB; "
         "plug-in: threshold %.3f, amount %.2f, attack %.3f, release %.1f, mode %.0f",
         mode, f[0], f[1], f[2], f[3], a[0], a[1], a[2], a[3], a[4]);
}

// Writes `want` to bus i when its gain reads as a gain. True when the bus is there.
bool put(uintptr_t obj, int i, float want, float* was) {
  float* gain = (float*)(obj + kBus0Gain + i * kStride);
  float cur = 0;
  if (!hp_read(gain, &cur, 4) || !(cur >= 0.02f && cur <= 8.0f)) return false;
  *was = cur;
  if (fabsf(cur - want) > 1e-4f) *(volatile float*)gain = want;
  return true;
}

float clamp_db(float v, float lo, float hi) { return !(v >= lo) ? lo : v > hi ? hi : v; }

// The gain the patch wants on a mixer bus: its share of the engine balance times its own mixer dB.
float mix_gain(const MixBus& m) {
  const float g = powf(10.0f, (m.engine * g_db * 0.5f + m.db) / 20.0f);
  return g < kGainMin ? kGainMin : g > kGainMax ? kGainMax : g;
}

// Engine balance and mixer. A bus is written when its gain is not 1.0 (the game's value) or when the patch changed
// it before (so "standard" puts 1.0 back); a bus the patch never changed is only read.
void mix_apply(uintptr_t obj) {
  if (obj != g_last_obj)
    for (MixBus& m : g_mix) m.ours = false;
  bool changed = false, missing = false;
  for (MixBus& m : g_mix) {
    const float want = mix_gain(m);
    const bool standard = fabsf(want - 1.0f) <= 1e-4f;
    float was = 0;
    if (standard && !m.ours) continue;
    if (!put(obj, m.bus, want, &was)) {
      missing = true;
      continue;
    }
    if (fabsf(was - want) > 1e-4f) changed = true;
    m.ours = !standard;
  }
  if (missing && !g_said_missing) {
    hp_log("[sound] a mixer bus's gain does not read as a gain: that bus is left alone");
    g_said_missing = true;
  }
  if (!changed) return;
  char line[256];
  int p = 0;
  for (const MixBus& m : g_mix)
    p += snprintf(line + p, sizeof line - p, "%s%s %.3f", p ? ", " : "", kBusName[m.bus], mix_gain(m));
  hp_log("[sound] bus gains set: %s (engine_volume %.1f dB)", line, (float)g_db);
}

// Headroom on the two slider buses beside Final: `factor` (1 / makeup; 1 = headroom off) on top of the game's value.
// Called only when Bus Final read as a gain in this object, so the records are there. A value counts as a gain when
// it is the patch's own last write, 0 (the slider at zero: nothing to write) or 0.001 .. 4.
void slider_apply(uintptr_t obj, float factor) {
  for (SliderBus& b : g_slider) {
    if (obj != g_last_obj) b.mine = false;
    float* gain = (float*)(obj + kBus0Gain + b.bus * kStride);
    float cur = 0;
    if (!hp_read(gain, &cur, 4)) continue;
    const bool is_ours = b.mine && cur == b.ours;
    if (!is_ours && cur != 0.0f && !(cur >= 0.001f && cur <= 4.0f)) continue;
    if (!is_ours) b.base = cur;  // the game wrote it (start-up, profile load, its slider)
    if (fabsf(factor - 1.0f) <= 1e-4f) {
      if (is_ours) {
        *(volatile float*)gain = b.base;
        hp_log("[sound] headroom off: Bus %s back to the game's %.3f", kBusName[b.bus], b.base);
      }
      b.mine = false;
      continue;
    }
    const float want = b.base * factor;
    if (cur == want) continue;
    *(volatile float*)gain = want;
    b.ours = want;
    b.mine = true;
    hp_log("[sound] headroom: Bus %s %.3f (the game's) -> %.3f", kBusName[b.bus], b.base, want);
  }
}

// Test aid (hp_sound_dump): every bus as the game runs it now. `volume` is the float the patch and the game's
// sliders write; `data gain` and the compressor values come from the game's mixer data, blended between mix
// snapshots every frame (0x86C8C0 keeps the current values in the record: ratio +0x1C, threshold dB +0x20, attack s
// +0x24, release s +0x28, gain +0x2C). A threshold of 0 with ratio 0 means the bus has no compressor data (the game
// then sets the plug-in's threshold to +20 dB: off). `routes` is how many of the game's mixer channels are routed
// straight into the bus (the table at +0x11530 built by 0x66B850 from the mixer data).
void dump_buses(uintptr_t obj) {
  static const char* const kDuckedBy[kBuses] = {"Player", "", "", "", "", "", "", "", "", "", "Dom Sub", "", "Music", "Speech"};
  static const char* const kInto[kBuses] = {"Sub", "Sub", "master", "master", "Final", "Final", "Dom Sub",
                                            "Dom Sub", "Sub", "Dom Sub", "3D", "3D", "Final", "master"};
  hp_log("[sound] buses (audio object %08x):", (unsigned)obj);
  for (int i = 0; i < kBuses; ++i) {
    float f[5] = {}, vol = 0;
    const uintptr_t b = obj + 0xFF90 + i * kStride;
    if (!hp_read((void*)(b + 0x10), &vol, 4) || !hp_read((void*)(b + 0x1C), f, sizeof f)) {
      hp_log("[sound]  %2d %s: not readable", i, kBusName[i]);
      continue;
    }
    char routes[24] = "";
    uint32_t n = 0;
    if (i < 10 && hp_read((void*)(obj + 0x11530 + i * 0x48 + 0x44), &n, 4) && n <= 8)
      snprintf(routes, sizeof routes, ", routes %u", (unsigned)n);
    hp_log("[sound]  %2d %-10s -> %-7s volume %.3f, data gain %.3f, compressor: threshold %.1f dB, ratio %.2f, "
           "attack %.3f s, release %.3f s%s%s%s",
           i, kBusName[i], kInto[i], vol, f[4], f[1], f[0], f[2], f[3], *kDuckedBy[i] ? ", side-chain from " : "",
           kDuckedBy[i], routes);
  }
}

}  // namespace

void hp_sound_init() {
  g_db = (float)atof(hp_conf("engine_volume").c_str());
  if (g_db < 0) g_db = 0;
  if (g_db > 12) g_db = 12;
  if (g_db > 0) hp_log("[sound] player engine +%.1f dB against rivals, cops and the world", (float)g_db);
  for (MixBus& m : g_mix) {
    if (!m.key) continue;
    const std::string v = hp_conf(m.key);
    m.db = v.empty() ? 0 : clamp_db((float)atof(v.c_str()), kMixMin, kMixMax);
    if (m.db != 0) hp_log("[sound] %s = %.1f dB (Bus %s)", m.key, (float)m.db, kBusName[m.bus]);
  }
  const std::string h = hp_conf("audio_headroom");
  float hd = h.empty() ? 3.0f : (float)atof(h.c_str());
  g_headroom_db = hd < 0 ? 0 : hd > 9 ? 9 : hd;
  g_makeup = powf(10.0f, g_headroom_db / 20.0f);
}

void hp_sound_set_headroom(float db) {
  g_headroom_db = db < 0 ? 0 : db > 9 ? 9 : db;
  g_next_ms = 0;
  hp_log("[sound] set headroom %.1f dB", (float)g_headroom_db);
}

void hp_sound_set(float db) {
  g_db = db < 0 ? 0 : db > 12 ? 12 : db;
  g_next_ms = 0;
  hp_log("[sound] set player engine +%.1f dB", (float)g_db);
}

bool hp_sound_mix(const char* key, float db) {
  for (MixBus& m : g_mix) {
    if (!m.key || strcmp(m.key, key)) continue;
    m.db = clamp_db(db, kMixMin, kMixMax);
    g_next_ms = 0;
    hp_log("[sound] set %s %.1f dB (Bus %s)", key, (float)m.db, kBusName[m.bus]);
    return true;
  }
  return false;
}

void hp_sound_dump() {
  InterlockedExchange(&g_dump, 1);
  g_next_ms = 0;
}

// Present: at most once a second.
void hp_sound_tick() {
  if (!hp_exe_known()) return;
  const double now = hp_now_ms();
  if (now < g_next_ms) return;
  g_next_ms = now + 1000;
  uint32_t holder = 0, obj = 0;
  if (!hp_read((void*)at(kAudioHolder), &holder, 4) || !holder || !hp_read((void*)(uintptr_t)(holder + 4), &obj, 4) ||
      !obj)
    return;
  mix_apply(obj);

  // Headroom: Bus Final (and Speech and UI, which bypass it) down, the conversion's makeup up, set together.
  if (g_headroom_db > 0) conv_install();
  if (g_conv_on) {
    const float m = powf(10.0f, g_headroom_db / 20.0f);
    float fw = 0;
    if (put(obj, kFinal, 1.0f / m, &fw)) {
      g_makeup = m;
      slider_apply(obj, 1.0f / m);
    } else {
      g_makeup = 1.0f;
    }
  }
  g_last_obj = obj;
  if (InterlockedExchange(&g_dump, 0)) dump_buses(obj);
  lim_probe(obj);
  lim_release(obj);
  if (now >= g_next_report) {
    float plug_rel = 0;
    if (g_lim) hp_read((void*)(g_lim + 0x48), &plug_rel, 4);
    const long hits = (long)InterlockedExchange(&g_soft_hits, 0);
    // A line a minute, and only when the soft knee or the game's limiter did something.
    if (g_next_report > 0 && g_conv_on && (hits > 0 || g_lim_min < 0.999f))
      hp_log("[sound] 60 s: %ld samples rounded by the soft knee; game limiter's lowest gain %.3f (%.1f dB), "
             "its release %.1f ms",
             hits, g_lim_min, 20.0f * log10f(g_lim_min > 1e-6f ? g_lim_min : 1e-6f), plug_rel);
    g_lim_min = 1.0f;
    g_next_report = now + 60000;
  }
}

// Present, every frame: the game limiter's current gain (read only), for the 10 s report.
void hp_sound_frame() {
  if (!g_lim) return;
  float g = 1.0f;
  if (hp_read((void*)(g_lim + 0x60), &g, 4) && g > 0 && g < g_lim_min) g_lim_min = g;
}
