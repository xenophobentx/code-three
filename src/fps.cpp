// Frame rate (conf `fps` = 60 | 75 | 90 | 120, default 60 = the game's own; read at start). Experimental.
// Plan and static reading: docs/hfr-plan.md. The simulation ticks at a fixed rate and the game draws one frame per
// tick (no interpolation). The rate is one integer, 0x5F2BB0 `mov eax, 60; ret`, read once by Game::Init (0x759050)
// and turned into the step of both sim clocks and the frame pacer. The engine reads its step from the clock almost
// everywhere (damping as pow(1 - k, step * 60), the game's own slow motion runs the same path with a smaller step).
//   * The rate is written when the game first calls Direct3DCreate9: that is inside the renderer start, before
//     Game::Init (order in the plan).
//   * The device asks for a full-screen refresh of 60; d3d.cpp asks for the chosen rate instead (the game keeps
//     seeing its 60), and again with 60 if that is refused.
//   * Once the game object exists (Present): the result is logged (rate, clock steps, pacer step, mode) and the
//     pacer's catch-up limit (8 ticks a frame = 133 ms) is scaled to the same time.
//   * Every 10 s: frames, ticks, the tick histogram, sim time against wall time (the speed check: 1.000).
//   * Uneven motion: the game draws once after all the ticks of a frame, so a frame must always cover the same
//     number of ticks. A screen that paces Present below the tick rate (measured: tick rate 90 on a screen left at
//     60 Hz) gives frames of 1 and 2 ticks in turn, each shown for the same 16.7 ms: everything that moves shakes at
//     30 Hz (seen as a buzzing picture; it was first blamed on TAA). The measure is how far a frame's game time
//     (ticks x step) is from its time on screen; dropped frames on a matching screen do not count (their two ticks
//     are shown for two refreshes). It is logged and shown in the menu's FRAME RATE row.
//   * Vsync (conf `vsync`, default true; the menu switches it live). The game always makes its device with present
//     interval 1 and has no setting for it. Off: d3d.cpp presents through the implicit swap chain with
//     D3DPRESENT_FORCEIMMEDIATE, which DXVK honours per present (d3d9_swapchain.cpp: interval 0 for that present);
//     the game's own pacer (0x7F47D0, a timeGetTime spin) then holds the frame rate at the tick rate. Less delay
//     from the pad to the screen; on a fixed-rate screen a frame now and then is shown twice or not at all, and
//     without gamescope the picture can tear. Native Direct3D 9 refuses the flag on a non-Ex device: vsync stays on.
#include <windows.h>
#include <cmath>
#include <cstring>
#include "common.h"

namespace {

int g_fps = 60;
volatile LONG g_vsync = 1;
bool g_written = false, g_checked = false;
double g_t0 = 0;
uint32_t g_frames = 0, g_ticks = 0, g_hist[4] = {};
long long g_sim0 = 0;
// Uneven motion: |a frame's ticks x step - a Present period| summed over the window, against this frame's period
// and against the one before (the pacer counts the ticks of a frame from the period before it; which of the two
// our Present hook sees depends on where the game calls Present: the smaller sum is the right pairing).
double g_last = 0, g_period = 0, g_err[2] = {};
uint32_t g_err_n = 0;
volatile LONG g_uneven = 0;  // the shown frames per second while the motion is uneven, else 0 (the menu reads it)

uintptr_t at(uint32_t va) { return va - 0x400000 + hp_image().start; }

uint32_t game() {
  uint32_t g = 0;
  return hp_read((void*)at(0xE47330), &g, 4) ? g : 0;
}

}  // namespace

void hp_fps_init() {
  const int v = hp_conf_int("fps", 60);
  g_fps = v >= 120 ? 120 : v >= 90 ? 90 : v >= 75 ? 75 : 60;
  if (g_fps != 60) hp_log("[fps] fps = %d (experimental)", g_fps);
  g_vsync = hp_conf_bool("vsync", true) ? 1 : 0;
  if (!g_vsync) hp_log("[fps] vsync off: frames are presented at once, the game's pacer holds the rate");
}

bool hp_fps_vsync() { return g_vsync != 0; }

void hp_fps_vsync_set(bool on) {
  if (InterlockedExchange(&g_vsync, on ? 1 : 0) != (on ? 1 : 0))
    hp_log("[fps] vsync %s", on ? "on" : "off: frames are presented at once, the game's pacer holds the rate");
}

// hk_create, on the game's thread, before the original Direct3DCreate9.
void hp_fps_apply() {
  static bool tried = false;
  if (tried || g_fps == 60 || !hp_exe_known()) return;
  tried = true;
  static const uint8_t kRate[4] = {0x3C, 0x00, 0x00, 0x00};
  const uint8_t rate[4] = {(uint8_t)g_fps, 0, 0, 0};
  uint8_t head = 0;
  g_written = hp_read((void*)at(0x5F2BB0), &head, 1) && head == 0xB8 &&
              hp_code_write((void*)at(0x5F2BB1), rate, 4, kRate);
  hp_log("[fps] tick rate %d %s", g_fps, g_written ? "written before Game::Init" : "NOT written: the game's 60");
}

// CreateDevice / Reset: the full-screen refresh to ask for (0: leave the game's).
unsigned hp_fps_refresh() { return g_written ? (unsigned)g_fps : 0; }

// Present, once a frame.
void hp_fps_present() {
  if (!g_written) return;
  const uint32_t g = game();
  if (!g) return;
  if (!g_checked) {
    long long pstep = 0, thr = 0;
    uint32_t rate = 0, mode = 0;
    float sa = 0, sb = 0;
    uint8_t lo = 0, hi = 0;
    if (!hp_read((void*)(uintptr_t)(g + 0x772BD0), &pstep, 8) || pstep == 0) return;  // the pacer is not set up yet
    hp_read((void*)(uintptr_t)(g + 0x772BC8), &thr, 8);
    hp_read((void*)(uintptr_t)(g + 0x20), &rate, 4);
    hp_read((void*)(uintptr_t)(g + 0x38), &sa, 4);
    hp_read((void*)(uintptr_t)(g + 0x58), &sb, 4);
    hp_read((void*)(uintptr_t)(g + 0x772BB0), &mode, 4);
    hp_read((void*)(uintptr_t)(g + 0x772BF0), &lo, 1);
    hp_read((void*)(uintptr_t)(g + 0x772BF1), &hi, 1);
    g_checked = true;
    hp_log("[fps] game: rate %u, steps %.6f / %.6f, pacer step %lld (expected %lld), threshold %lld, mode %u, "
           "ticks %u..%u",
           rate, sa, sb, pstep, 10000000LL / g_fps, thr, mode, lo, hi);
    if (hi == 8) {
      const uint8_t want = (uint8_t)(8 * g_fps / 60);
      DWORD old;
      void* p = (void*)(uintptr_t)(g + 0x772BF1);
      if (VirtualProtect(p, 1, PAGE_READWRITE, &old)) {
        *(volatile uint8_t*)p = want;
        DWORD tmp;
        VirtualProtect(p, 1, old, &tmp);
        hp_log("[fps] catch-up limit 8 -> %u ticks a frame (the same 133 ms)", want);
      }
    }
  }
  uint32_t ticks = 0;
  long long sim = 0;
  hp_read((void*)(uintptr_t)(g + 0x772BF8), &ticks, 4);
  hp_read((void*)(uintptr_t)(g + 0x50), &sim, 8);  // clock B's time in microseconds
  const double now = hp_now_ms();
  if (g_t0 == 0) {
    g_t0 = g_last = now;
    g_sim0 = sim;
    return;
  }
  const double step_ms = 1000.0 / g_fps, period = now - g_last, before = g_period;
  g_last = now;
  g_period = period;
  if (ticks >= 1 && period < 100 && before > 0 && before < 100) {  // not a hitch, a load or a frame without a tick
    g_err[0] += fabs(ticks * step_ms - period);
    g_err[1] += fabs(ticks * step_ms - before);
    ++g_err_n;
  }
  ++g_frames;
  g_ticks += ticks;
  ++g_hist[ticks > 3 ? 3 : ticks];
  if (now - g_t0 >= 10000) {
    const double wall = (now - g_t0) / 1000.0, simt = (sim - g_sim0) / 1e6;
    const double shown = wall > 0 ? g_frames / wall : 0;
    const double err = g_err_n ? (g_err[0] < g_err[1] ? g_err[0] : g_err[1]) / g_err_n : 0;
    static unsigned window = 0;
    if (++window % 6 == 1)  // a line a minute; the uneven check below still runs every 10 s
    hp_log("[fps] %u frames, %u ticks (frames with 0 / 1 / 2 / 3+ ticks: %u / %u / %u / %u), sim %.3f s in %.3f s "
           "wall (%.4f); shown %.1f fps, game time off screen time by %.1f ms a frame",
           g_frames, g_ticks, g_hist[0], g_hist[1], g_hist[2], g_hist[3], simt, wall, wall > 0 ? simt / wall : 0,
           shown, err);
    // Uneven: a quarter of a step or more on average, over at least half of the window's frames.
    const bool uneven = g_err_n >= 150 && g_err_n * 2 >= g_frames && err > 0.25 * step_ms;
    const LONG now_uneven = uneven ? (LONG)(shown + 0.5) : 0, was = InterlockedExchange(&g_uneven, now_uneven);
    if (uneven && !was)
      hp_log("[fps] uneven motion: %.1f frames a second are shown with a tick rate of %d, so the frames cover "
             "different numbers of ticks (the picture shakes). Set the screen to %d Hz (Steam Deck: the refresh rate "
             "in the quick access menu, frame limit off), or fps to the screen's rate",
             shown, g_fps, g_fps);
    else if (!uneven && was)
      hp_log("[fps] motion is even again (%.1f frames a second shown, tick rate %d)", shown, g_fps);
    g_t0 = now;
    g_sim0 = sim;
    g_frames = g_ticks = 0;
    memset(g_hist, 0, sizeof g_hist);
    g_err[0] = g_err[1] = 0;
    g_err_n = 0;
  }
}

// The menu: the frames a second shown while the motion is uneven (the screen does not follow the tick rate), else 0.
int hp_fps_uneven() { return (int)g_uneven; }
