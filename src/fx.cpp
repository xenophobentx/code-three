// Post effects (conf motion_blur, vignette, depth_of_field; the menu changes them live). Static reading of the
// supported exe:
//   * Motion blur: the game's own MotionBlur setting is byte +0x115 of the settings object [[*0xE2524C + 4] + 0xC30],
//     read every frame: 0 zeroes the blur matrices (0x60AED1) and picks the composite without blur (0x60E11C).
//     With motion_blur = false the patch keeps that byte at 0 (checked once a second) and puts the game's value back
//     when it is turned on again.
//   * Vignette: every final composite has c1 VignetteOuterRgbPlusAdd; its .rgb is how far the corners darken (in a
//     race -0.683: the corners at 0.33). rhooks.cpp scales c1.rgb by `vignette` (0 off .. 1 the game's) for the
//     composite draw only and sends the game's value back after it.
//   * Depth of field: the composites with DoF blend by sat(sat(K4 * depth + K5) * 15) from g_DOF_True_K4K5
//     (register from the shader's constant table); (0, 0) gives the sharp picture. Same draw-time override.
#include <windows.h>
#include <cstdlib>
#include <cstring>
#include <string>
#include "common.h"

namespace {

volatile LONG g_blur = 1, g_dof = 1;
volatile float g_vignette = 1.0f;
int g_saved_blur = -1;  // the game's MotionBlur byte before we wrote 0 (-1: not touched)
double g_next_ms = 0;

uintptr_t at(uint32_t va) { return va - 0x400000 + hp_image().start; }

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

uint8_t* blur_byte() {
  uint32_t a = 0, b = 0, s = 0;
  if (!hp_read((void*)at(0xE2524C), &a, 4) || !a || !hp_read((void*)(uintptr_t)(a + 4), &b, 4) || !b ||
      !hp_read((void*)(uintptr_t)(b + 0xC30), &s, 4) || !s)
    return nullptr;
  uint8_t v;
  if (!hp_read((void*)(uintptr_t)(s + 0x115), &v, 1) || v > 1) return nullptr;  // a bool, else not the setting
  return (uint8_t*)(uintptr_t)(s + 0x115);
}

}  // namespace

void hp_fx_init() {
  g_blur = hp_conf_bool("motion_blur", true) ? 1 : 0;
  g_dof = hp_conf_bool("depth_of_field", true) ? 1 : 0;
  std::string v = hp_conf("vignette");
  g_vignette = v.empty() ? 1.0f : clampf((float)atof(v.c_str()), 0.0f, 1.0f);
  hp_log("[fx] motion blur %s, vignette %.0f %%, depth of field %s", g_blur ? "the game's" : "off",
         100.0f * g_vignette, g_dof ? "on" : "off");
}

void hp_fx_set(const char* key, const char* value) {
  const bool on = !_stricmp(value, "true");
  if (!strcmp(key, "motion_blur")) {
    g_blur = on ? 1 : 0;
    g_next_ms = 0;
  } else if (!strcmp(key, "depth_of_field")) {
    g_dof = on ? 1 : 0;
  } else if (!strcmp(key, "vignette")) {
    g_vignette = clampf((float)atof(value), 0.0f, 1.0f);
  } else {
    return;
  }
  hp_log("[fx] set %s = %s", key, value);
}

// Present: the MotionBlur byte, at most once a second.
void hp_fx_tick() {
  if (!hp_exe_known()) return;
  const double now = hp_now_ms();
  if (now < g_next_ms) return;
  g_next_ms = now + 1000;
  uint8_t* p = blur_byte();
  if (!p) return;
  if (!g_blur) {
    if (*p) {
      if (g_saved_blur < 0) g_saved_blur = *p;
      *(volatile uint8_t*)p = 0;
      static bool said = false;
      if (!said) hp_log("[fx] motion blur off (the game's setting was %d)", g_saved_blur);
      said = true;
    }
  } else if (g_saved_blur >= 0) {
    *(volatile uint8_t*)p = (uint8_t)g_saved_blur;
    hp_log("[fx] motion blur back to the game's setting (%d)", g_saved_blur);
    g_saved_blur = -1;
  }
}

float hp_fx_vignette() { return g_vignette; }
bool hp_fx_dof() { return g_dof != 0; }
