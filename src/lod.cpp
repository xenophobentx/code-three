// Detail distance (conf `lod_distance`, L) and draw distance (conf `draw_distance`, D), each 1 .. 3, default 1 = the
// game's own; the menu changes both live.
// Static reading of the supported exe (no LOD or draw-distance setting exists in the game's options):
//   * Cars (player, traffic, cops): four LOD switch distances in .data at 0xD91BC8 = 15, 30, 60, 150 m, read by
//     0x5FA560 / 0x5FA800 / 0x5FAA00 against the camera-to-car distance. Scaled by N (data write).
//   * World and props: 0x430380 tests each instance's squared camera distance times s against the instance's cull
//     range and the model's LOD thresholds; s = 1 / f^2 is made in 0x4313A0 from the constant 1.0 at 0xC4BEAC
//     (movss xmm0, [0xC4BEAC] at 0x4313F3). The operand is pointed at our own float 1 / L^2 (a 4-byte code write;
//     the shared 1.0 stays untouched): the LOD switches move L times further out. s goes only to the two calls of
//     0x430380 (0x43171D, 0x431A44). There the scaled d^2 is first tested against the cull range
//     (0x430405 mulss xmm0, [ebp+0x1C]; 0x43040A comiss xmm0, [esi+0xC]; ja culled) and then, unchanged, against
//     the model's four LOD thresholds. Those 9 bytes become a call to cull_stub + a 4-byte nop: the stub does the
//     same multiply (xmm0 stays d^2 / L^2 for the LOD test) and compares d^2 / D^2 (xmm1, free until 0x430417)
//     with the cull range; the flags of its comiss reach the ja. So D moves only where things stop being drawn.
//   * Groundcover (roadside bushes and grass): its own system (GroundcoverCollection / GroundcoverInstances, set up
//     at 0x63CF20, built each frame by 0xB1C780 SIMD / 0xB1DAB0 scalar), not culled by 0x430380. A cell is skipped
//     beyond cell[+0x3C] x G, an instance beyond its own range (data bytes x 2^k / 127) x G, and each plant's quad
//     is scaled by min(1, 5 x (1 - d^2 / R^2)): the "grow out of the ground" from 0.894 R to R. G = 125.0f at
//     0xD925C0 (read at 0xB1C810, 0xB1CB7A, 0xB1DB3B, 0xB1DE59, never written); the SIMD path copies it once into
//     4 floats at 0xE89290 (bit 0x40 of [0xE89300]), so that copy is written too. G is scaled by min(D, 2): the
//     per-frame cap of 20000 instances and 256 batches (0xD925BC; never raised: the vertex buffer is sized for it
//     and its overflow path writes before the buffer) skips the cells walked last, in tree order, so a larger
//     radius can leave patches near the car empty. Cost: up to 4x the groundcover quads (CPU build, alpha overdraw).
// Streaming is by zone, so nothing new is loaded: only what is in memory is drawn further away. Cost: more draw
// calls (about N^2 of the visible area), mostly CPU on the D3D9 path.
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include "common.h"

namespace {

constexpr uint32_t kCarTable = 0xD91BC8;
constexpr uint32_t kScaleOperand = 0x4313F7;  // inside f3 0f 10 05 ac be c4 00 at 0x4313F3
const float kCarDefault[4] = {15.0f, 30.0f, 60.0f, 150.0f};
constexpr uint32_t kGroundRange = 0xD925C0, kGroundCache = 0xE89290, kGroundFlags = 0xE89300;
constexpr float kGroundDefault = 125.0f, kGroundMax = 2.0f;

volatile float g_n = 1.0f, g_d = 1.0f;
float g_inv_sq = 1.0f;  // the instruction at 0x4313F3 reads this once the operand points here
bool g_cars_ok = false, g_world_ok = false, g_cull_ok = false, g_ground_ok = false, g_tried = false;

uintptr_t at(uint32_t va) { return va - 0x400000 + hp_image().start; }

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

void write_cars() {
  if (!g_cars_ok) return;
  float t[4];
  for (int i = 0; i < 4; ++i) t[i] = kCarDefault[i] * g_n;
  DWORD old;
  void* p = (void*)at(kCarTable);
  if (VirtualProtect(p, sizeof t, PAGE_READWRITE, &old)) {
    memcpy(p, t, sizeof t);
    DWORD tmp;
    VirtualProtect(p, sizeof t, old, &tmp);
  }
}

void put(uint32_t va, const void* v, size_t n) {
  DWORD old;
  void* p = (void*)at(va);
  if (VirtualProtect(p, n, PAGE_READWRITE, &old)) {
    memcpy(p, v, n);
    DWORD tmp;
    VirtualProtect(p, n, old, &tmp);
  }
}

void write_ground() {
  if (!g_ground_ok) return;
  const float n = g_d < kGroundMax ? (float)g_d : kGroundMax, g = kGroundDefault * n;
  put(kGroundRange, &g, 4);
  uint32_t flags = 0;
  if (hp_read((void*)at(kGroundFlags), &flags, 4) && (flags & 0x40)) {
    const float four[4] = {g, g, g, g};
    put(kGroundCache, four, sizeof four);
  }
}

}  // namespace

// L^2 / D^2: turns the LOD-scaled d^2 into the draw-distance-scaled one for the cull test.
extern "C" float hp_lod_cull_k;
float hp_lod_cull_k = 1.0f;
extern "C" void hp_lod_cull_stub();
asm(".text\n"
    ".globl _hp_lod_cull_stub\n"
    "_hp_lod_cull_stub:\n"
    "  mulss 0x1c(%ebp), %xmm0\n"
    "  movaps %xmm0, %xmm1\n"
    "  mulss _hp_lod_cull_k, %xmm1\n"
    "  comiss 0xc(%esi), %xmm1\n"
    "  ret\n");

static void update_k() { hp_lod_cull_k = (float)(g_n * g_n) / (float)(g_d * g_d); }

void hp_lod_init() {
  g_n = clampf((float)atof(hp_conf("lod_distance").c_str()), 1.0f, 3.0f);
  if (hp_conf("lod_distance").empty()) g_n = 1.0f;
  g_inv_sq = 1.0f / (g_n * g_n);
  const std::string d = hp_conf("draw_distance");
  g_d = d.empty() ? 1.0f : clampf((float)atof(d.c_str()), 1.0f, 3.0f);
  update_k();
}

// After CreateDevice: the game's code is decrypted and running.
void hp_lod_start() {
  if (g_tried || !hp_exe_known()) return;
  g_tried = true;
  float cur[4];
  g_cars_ok = hp_read((void*)at(kCarTable), cur, sizeof cur) && !memcmp(cur, kCarDefault, sizeof cur);
  static const uint8_t kInstr[8] = {0xF3, 0x0F, 0x10, 0x05, 0xAC, 0xBE, 0xC4, 0x00};
  uint8_t ins[8];
  if (hp_read((void*)at(0x4313F3), ins, 8) && !memcmp(ins, kInstr, 8)) {
    const uint32_t addr = (uint32_t)(uintptr_t)&g_inv_sq;
    const uint32_t expect = (uint32_t)at(0xC4BEAC);
    g_world_ok = hp_code_write((void*)at(kScaleOperand), &addr, 4, &expect);
  }
  // The cull test: only when the world write is in (the stub assumes s = 1 / L^2 there).
  static const uint8_t kCull[9] = {0xF3, 0x0F, 0x59, 0x45, 0x1C, 0x0F, 0x2F, 0x46, 0x0C};
  if (g_world_ok) {
    uint8_t call[9] = {0xE8, 0, 0, 0, 0, 0x0F, 0x1F, 0x40, 0x00};
    const uint32_t rel = (uint32_t)(uintptr_t)&hp_lod_cull_stub - (uint32_t)(at(0x430405) + 5);
    memcpy(call + 1, &rel, 4);
    g_cull_ok = hp_code_write((void*)at(0x430405), call, 9, kCull);
  }
  if (!g_cull_ok) hp_lod_cull_k = 1.0f;  // without the stub the one factor moves both
  float g = 0;
  g_ground_ok = hp_read((void*)at(kGroundRange), &g, 4) && g == kGroundDefault;
  write_cars();
  write_ground();
  hp_log("[lod] detail x%.2f, draw x%.2f: cars %s, world and props %s, separate draw distance %s, groundcover %s",
         (float)g_n, (float)g_d, g_cars_ok ? "on" : "NOT FOUND", g_world_ok ? "on" : "NOT FOUND",
         g_cull_ok ? "on" : "NOT FOUND", g_ground_ok ? "on (at most x2)" : "NOT FOUND");
}

void hp_lod_set(float n) {
  g_n = clampf(n, 1.0f, 3.0f);
  g_inv_sq = 1.0f / (g_n * g_n);
  if (g_cull_ok) update_k();
  write_cars();
  hp_log("[lod] detail x%.2f", (float)g_n);
}

void hp_draw_set(float d) {
  g_d = clampf(d, 1.0f, 3.0f);
  if (g_cull_ok) update_k();
  write_ground();
  hp_log("[lod] draw distance x%.2f%s", (float)g_d, g_cull_ok ? "" : " (NOT FOUND: the detail distance moves both)");
}
