// The in-game settings menu: "CODE THREE SETTINGS".
//
// Drawn by this DLL over the finished frame, last in the Present wrap (d3d.cpp), after the aa passes, so it is
// neither filtered nor jittered. Nothing of the game is used or written: the picture is menu_view.cpp's triangle
// list over its own glyph atlas (two open typefaces inside the DLL; no d3dx9 and no system font), drawn with one
// fixed-function call, and a state block puts every device state back afterwards (render target and depth surface,
// not in a state block, are saved and set back by hand). Reset is wrapped (d3d.cpp) to free the menu's objects
// first; they are made again when the menu is next drawn.
//
// The rows are on four tabs (GRAPHICS, HDR, SOUND, GAME). A row that belongs to another one is indented under it:
// the SMAA and TAA rows are shown only for the anti-aliasing chosen; the HDR rows are grey and skipped while HDR is
// off. A row with a range shows where its value is in it and where the default is. A row that only works from the
// next start says NEEDS RESTART, and NEXT START once it was changed.
//
// Open / close: F1, or hold the pad's Back (View) for 0.7 s. While open: up / down choose a row, left / right change
// its value (saved to hp.conf at once; live values apply at once, the others say NEXT START), LB / RB (Page Up /
// Page Down, Tab) change the tab, X (Delete) puts the row back to its default, A (Enter) opens the calibration or
// flips a switch, B / Esc / Start / F1 close. The hints show pad buttons or keys, whichever was used last. While
// open, and after it closes until the keys and buttons that worked it are let go, the game reads a centred pad
// (input.cpp's XInput hook) and a keyboard and mouse with nothing pressed (input.cpp's DirectInput wrap).
// Keyboard state comes from GetAsyncKeyState, only while one of the game's windows is in front.
#include <windows.h>
#include <d3d9.h>
#include <xinput.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "common.h"
#include "menu_view.h"

#ifndef HP_RELEASE
#define HP_RELEASE "dev"
#endif

// The typefaces (third_party/fonts, SIL Open Font License), as they are, in the DLL's read-only data. The path is
// from the folder make runs in.
__asm__(".section .rdata,\"dr\"\n"
        ".balign 4\n.globl _hp_font_display\n_hp_font_display:\n.incbin \"third_party/fonts/RussoOne-Regular.ttf\"\n"
        ".globl _hp_font_display_end\n_hp_font_display_end:\n"
        ".balign 4\n.globl _hp_font_text\n_hp_font_text:\n.incbin \"third_party/fonts/Electrolize-Regular.ttf\"\n"
        ".globl _hp_font_text_end\n_hp_font_text_end:\n"
        ".text\n");
extern "C" {
extern const unsigned char hp_font_display[], hp_font_display_end[], hp_font_text[], hp_font_text_end[];
}

const uint8_t* hp_menu_font(int which, size_t* size) {
  *size = which ? (size_t)(hp_font_text_end - hp_font_text) : (size_t)(hp_font_display_end - hp_font_display);
  return which ? hp_font_text : hp_font_display;
}

namespace {

// ------------------------------------------------------------------------------------------------ the rows

struct Choice {
  std::string value, label;  // value as written to hp.conf
};

// kSmaa / kTaa rows are shown only while that aa mode is chosen; kHdr rows are grey and skipped unless HDR is on.
enum Group { kAll, kSmaa, kTaa, kHdr };
enum Tab { kGraphics, kHdrTab, kSound, kGame, kTabs };
const char* const kTabName[kTabs] = {"GRAPHICS", "HDR", "SOUND", "GAME"};

struct Row {
  const char* key;
  const char* label;
  const char* help;
  std::vector<Choice> choices;  // in rising order: right is more, or on
  int def = 0;        // choice when the conf has no value
  int cur = 0;        // chosen (and saved) now
  int run = 0;        // what the game runs with (restart rows)
  bool restart = false;
  bool action = false;  // no value: right / A / Enter opens something (the HDR calibration)
  Group group = kAll;
  int tab = kGraphics;
  const char* head = nullptr;  // a section header above the row
  bool child = false;          // belongs to the row above its group: indented
  bool gauge = false;          // the value's place in its range is shown
};

std::vector<Row> g_rows;
int g_aa_row = 0, g_hdr_row = -1;
float g_most = 1;  // the tallest tab, in row heights

bool same_value(const std::string& a, const std::string& b) {
  if (_stricmp(a.c_str(), b.c_str()) == 0) return true;
  char *ea, *eb;
  double x = strtod(a.c_str(), &ea), y = strtod(b.c_str(), &eb);
  return !a.empty() && !b.empty() && !*ea && !*eb && std::fabs(x - y) < 1e-4;
}

int find_choice(const Row& r, const std::string& v) {
  for (size_t i = 0; i < r.choices.size(); ++i)
    if (same_value(r.choices[i].value, v)) return (int)i;
  return r.def;
}

bool is_switch(const Row& r) {
  return r.choices.size() == 2 && r.choices[0].value == "false" && r.choices[1].value == "true";
}

void build_rows() {
  g_rows.clear();
  // A row with five or more values gets a gauge. The reference is good until the next add.
  auto add = [](int tab, const Row& row, const char* head = nullptr) -> Row& {
    g_rows.push_back(row);
    Row& r = g_rows.back();
    r.tab = tab, r.head = head, r.gauge = r.choices.size() >= 5;
    return r;
  };
  auto child = [&](int tab, Group group, const Row& row) -> Row& {
    Row& r = add(tab, row);
    r.group = group, r.child = true;
    return r;
  };
  const std::vector<Choice> off_on = {{"false", "OFF"}, {"true", "ON"}};
  const std::vector<Choice> times = {{"1", "STANDARD"}, {"1.25", "1.25X"}, {"1.5", "1.5X"},
                                     {"2", "2X"},       {"2.5", "2.5X"},   {"3", "3X"}};

  // GRAPHICS
  g_aa_row = (int)g_rows.size();
  add(kGraphics, {"aa", "ANTI-ALIASING", "SMAA smooths edges in each frame. TAA also calms shimmer, but is a little softer.",
                  {{"off", "OFF"}, {"smaa", "SMAA"}, {"taa", "TAA"}}});
  child(kGraphics, kSmaa, {"smaa_preset", "QUALITY", "Higher finds more and longer edges. Ultra costs a little more time.",
                           {{"low", "LOW"}, {"medium", "MEDIUM"}, {"high", "HIGH"}, {"ultra", "ULTRA"}}, 2});
  child(kGraphics, kSmaa, {"smaa_edges", "EDGE DETECTION", "Color also finds edges between colours of the same brightness.",
                           {{"luma", "BRIGHTNESS"}, {"color", "COLOR"}}});
  {
    Row s{"taa_sharpen", "SHARPENING", "Sharpens the picture after TAA. 0% is off.", {}, 2};
    for (int p = 0; p <= 100; p += 5) {
      char v[16], l[16];
      snprintf(v, sizeof v, "%.2f", p / 100.0);
      snprintf(l, sizeof l, "%d%%", p);
      s.choices.push_back({v, l});
    }
    child(kGraphics, kTaa, s);
  }
  child(kGraphics, kTaa, {"taa_lod_bias", "TEXTURE DETAIL", "Sharper textures while TAA runs. Too much can shimmer.",
                          {{"0", "STANDARD"}, {"-0.25", "+1"}, {"-0.5", "+2"}, {"-0.75", "+3"}, {"-1", "+4"}}});
  child(kGraphics, kTaa,
        {"taa_jitter", "JITTER", "How far TAA shifts each frame. Less: calmer edges in motion, a little less smoothing.",
         {{"0.5", "50%"}, {"0.75", "75%"}, {"1", "100%"}}, 2});
  add(kGraphics, {"anisotropy", "TEXTURE FILTERING", "Keeps roads and ground sharp into the distance. 16x looks best.",
                  {{"1", "OFF"}, {"2", "2X"}, {"4", "4X"}, {"8", "8X"}, {"16", "16X"}}, 4}, "WORLD");
  add(kGraphics, {"draw_distance", "DRAW DISTANCE",
                  "Things and roadside bushes appear further away (bushes at most 2x). Costs some speed.", times});
  add(kGraphics, {"lod_distance", "DETAIL DISTANCE",
                  "Cars, trees and buildings keep their full detail further away. Costs some speed.", times});
  add(kGraphics, {"motion_blur", "MOTION BLUR", "The game's blur when the camera or the car moves fast.", off_on, 1},
      "CAMERA");
  add(kGraphics, {"depth_of_field", "DEPTH OF FIELD", "The blur of far or near things in some cameras.", off_on, 1});
  add(kGraphics, {"vignette", "VIGNETTE", "The darker corners of the picture.",
                  {{"0", "OFF"}, {"0.25", "25%"}, {"0.5", "50%"}, {"0.75", "75%"}, {"1", "STANDARD"}}, 4});

  // HDR
  {
    g_hdr_row = (int)g_rows.size();
    Row& h = add(kHdrTab, {"hdr", "HDR",
                           "Brighter lights on an HDR screen (Steam Deck OLED, HDR TV). HDR must be on for the display.",
                           off_on});
    h.restart = !hp_hdr_ready();

    Row& cal = child(kHdrTab, kHdr,
                     {"hdr_calibrate", "CALIBRATION", "Set peak brightness and paper white with test patterns.", {{"", "OPEN"}}});
    cal.action = true;

    Row pk{"hdr_peak", "PEAK BRIGHTNESS", "The brightest light the screen can show. Auto asks the display.", {{"0", "AUTO"}}};
    for (int v = 400; v <= 4000; v += 50) pk.choices.push_back({std::to_string(v), std::to_string(v) + " NITS"});
    child(kHdrTab, kHdr, pk);

    Row pw{"hdr_paper_white", "PAPER WHITE", "How bright the game's normal white is. Higher for a bright room.", {}};
    const int pdef = (int)hp_hdr_paper_default();
    for (int v = 80; v <= 400; v += 10) {
      if (v == pdef) pw.def = (int)pw.choices.size();
      pw.choices.push_back({std::to_string(v), std::to_string(v) + " NITS"});
    }
    child(kHdrTab, kHdr, pw);

    Row hu{"hdr_hud", "HUD BRIGHTNESS", "The white of the HUD and menus. Auto is a little below paper white.", {{"0", "AUTO"}}};
    for (int v = 80; v <= 400; v += 10) hu.choices.push_back({std::to_string(v), std::to_string(v) + " NITS"});
    child(kHdrTab, kHdr, hu);

    Row hl{"hdr_highlights", "HIGHLIGHT STRENGTH", "How far the brightest parts of the picture reach toward the peak.", {}, 5};
    for (int p = 0; p <= 100; p += 10) {
      char v[16], l[16];
      snprintf(v, sizeof v, "%.1f", p / 100.0);
      snprintf(l, sizeof l, "%d%%", p);
      hl.choices.push_back({v, l});
    }
    child(kHdrTab, kHdr, hl);

    child(kHdrTab, kHdr, {"hdr_shadows", "DEEPER DARKS", "Darker shadows below mid grey.",
                          {{"1", "OFF"}, {"1.05", "LOW"}, {"1.1", "MEDIUM"}, {"1.2", "HIGH"}}});
  }

  // SOUND. The mixer: the game's buses that have no slider in its own audio options (sound.cpp).
  add(kSound, {"engine_volume", "ENGINE VOLUME", "Your own engine louder against rivals, cops and the world. Music stays.",
               {{"0", "STANDARD"}, {"1.5", "+1.5 DB"}, {"3", "+3 DB"}, {"4.5", "+4.5 DB"}, {"6", "+6 DB"}, {"9", "+9 DB"}}});
  static const struct { const char *key, *label, *help; } kMix[] = {
      {"mix_rivals", "RIVALS AND COPS", "The other racers and the cops: their engines and sirens."},
      {"mix_dominant", "DOMINANT SOUNDS", "The world sounds the game puts in front of the rest (its 'dominant' group)."},
      {"mix_world", "WORLD", "Traffic, pass-bys, wind and the rest of the world around the road."},
      {"mix_skids", "TYRE SQUEAL", "Skids, drifts and braking tyres."},
      {"mix_surfaces", "ROAD NOISE", "The rolling noise of the road and other surfaces."},
  };
  for (const auto& m : kMix) {
    Row r{m.key, m.label, m.help, {}};
    for (int t = -8; t <= 4; ++t) {  // -12 .. +6 dB in 1.5 dB steps
      char v[16], l[16];
      snprintf(v, sizeof v, "%g", t * 1.5);
      snprintf(l, sizeof l, "%+g DB", t * 1.5);
      if (t == 0) r.def = (int)r.choices.size();
      r.choices.push_back({v, t ? l : "STANDARD"});
    }
    add(kSound, r, &m == &kMix[0] ? "MIX" : nullptr);
  }
  add(kSound, {"audio_headroom", "CLEAN SOUND",
               "Loud moments rounded off instead of crackling (the game's limiter eased, no clipping).",
               {{"0", "OFF"}, {"3", "ON"}}, 1}, "OUTPUT");
  {
    Row& c = add(kSound, {"audio_channels", "AUDIO CHANNELS",
                          "Stereo can help when engines or voices are quiet on speakers or headphones.",
                          {{"0", "AUTO"}, {"2", "STEREO"}, {"4", "QUAD"}, {"6", "5.1"}, {"8", "7.1"}}});
    c.restart = true;
    c.gauge = false;  // kinds, not a range
  }

  // GAME
  add(kGame, {"fps", "FRAME RATE", "Experimental. The game simulates and draws at this rate. Set the screen to the same rate.",
              {{"60", "60"}, {"75", "75"}, {"90", "90"}, {"120", "120"}}}).restart = true;
  add(kGame, {"vsync", "VSYNC",
              "Off: less delay from the pad to the picture. A frame can be skipped or shown twice now and then.", off_on, 1});
  add(kGame, {"skip_startup", "SKIP INTRO AND LOGIN", "Skips the logos, the failing EA login and the ad at start-up.",
              off_on, 1}).restart = true;

  float units[kTabs] = {};
  int smaa = 0, taa = 0;
  for (Row& r : g_rows) {
    std::string v = hp_conf(r.key);
    if (is_switch(r) && !v.empty()) v = hp_conf_bool(r.key, r.def == 1) ? "true" : "false";
    r.cur = r.run = v.empty() ? r.def : find_choice(r, v);
    if (r.group == kSmaa) ++smaa;
    else if (r.group == kTaa) ++taa;
    else units[r.tab] += 1;
    if (r.head) units[r.tab] += kHpMenuHeadShare;
  }
  units[kGraphics] += (float)std::max(smaa, taa);
  g_most = *std::max_element(units, units + kTabs);
}

bool hdr_chosen() { return g_hdr_row >= 0 && g_rows[g_hdr_row].choices[g_rows[g_hdr_row].cur].value == "true"; }

bool row_shown(const Row& r) {
  const std::string& aa = g_rows[g_aa_row].choices[g_rows[g_aa_row].cur].value;
  return !(r.group == kSmaa && aa != "smaa") && !(r.group == kTaa && aa != "taa");
}

bool row_dimmed(const Row& r) { return r.group == kHdr && !hdr_chosen(); }

// The chosen tab and, for each tab, its chosen row (an index into g_rows).
int g_tab = 0;
int g_sel[kTabs] = {-1, -1, -1, -1};

std::vector<int> tab_rows(int tab) {
  std::vector<int> v;
  for (int i = 0; i < (int)g_rows.size(); ++i)
    if (g_rows[i].tab == tab && row_shown(g_rows[i])) v.push_back(i);
  return v;
}

// The chosen row must be one that is shown and in use; else the first such row of the tab.
void fix_sel() {
  const std::vector<int> rows = tab_rows(g_tab);
  int first = -1;
  for (int i : rows) {
    if (row_dimmed(g_rows[i])) continue;
    if (i == g_sel[g_tab]) return;
    if (first < 0) first = i;
  }
  g_sel[g_tab] = first;
}

void move_sel(int dir) {
  const std::vector<int> rows = tab_rows(g_tab);
  const int n = (int)rows.size();
  int at = (int)(std::find(rows.begin(), rows.end(), g_sel[g_tab]) - rows.begin());
  if (at >= n) return;
  for (int step = 0; step < n; ++step) {
    at = (at + dir + n) % n;
    if (!row_dimmed(g_rows[rows[at]])) break;
  }
  g_sel[g_tab] = rows[at];
}

// ------------------------------------------------------------------------------------------------ calibration

// The HDR calibration screen (as in Back on Air): black with words; hdr.cpp's output pass draws the two patterns
// into the boxes left free. Left / right change the chosen value live; closing writes what was changed to hp.conf.
bool g_cal = false;
int g_cal_sel = 0;  // 0 peak, 1 paper white
int g_cal_value[2] = {1000, 240};
bool g_cal_touched[2] = {false, false};
constexpr int kCalMin[2] = {400, 80}, kCalMax[2] = {4000, 400}, kCalStep[2] = {50, 10};
const char* const kCalKey[2] = {"hdr_peak", "hdr_paper_white"};

void cal_open() {
  if (!hp_hdr_active()) {
    hp_log("[menu] HDR calibration: HDR is not in use now; nothing to calibrate");
    return;
  }
  float peak = 1000, paper = 240, hud = 0;
  hp_hdr_levels(&peak, &paper, &hud);
  g_cal_value[0] = (int)(peak + 0.5f);
  g_cal_value[1] = (int)(paper + 0.5f);
  g_cal_touched[0] = g_cal_touched[1] = false;
  g_cal_sel = 0;
  g_cal = true;
  hp_hdr_calibrating(true);
  hp_log("[menu] HDR calibration opened (peak %d, paper white %d nits)", g_cal_value[0], g_cal_value[1]);
}

void cal_close() {
  if (!g_cal) return;
  g_cal = false;
  hp_hdr_calibrating(false);
  for (int i = 0; i < 2; ++i) {
    if (!g_cal_touched[i]) continue;
    const std::string v = std::to_string(g_cal_value[i]);
    hp_conf_set(kCalKey[i], v);
    for (Row& r : g_rows)
      if (!strcmp(r.key, kCalKey[i])) r.cur = find_choice(r, v);
  }
  hp_log("[menu] HDR calibration closed");
}

void cal_change(int dir) {
  const int i = g_cal_sel;
  int v = (g_cal_value[i] / kCalStep[i]) * kCalStep[i] + dir * kCalStep[i];
  v = std::max(kCalMin[i], std::min(kCalMax[i], v));
  if (v == g_cal_value[i]) return;
  g_cal_value[i] = v;
  g_cal_touched[i] = true;
  hp_hdr_set(kCalKey[i], std::to_string(v).c_str());
}

// Choice `next` of a row: saved, and applied if the setting is a live one.
void set_choice(Row& r, int next) {
  next = std::max(0, std::min((int)r.choices.size() - 1, next));
  if (r.action || next == r.cur) return;
  r.cur = next;
  const std::string& v = r.choices[next].value;
  hp_conf_set(r.key, v);
  if (!strcmp(r.key, "aa")) {  // both at once: the one turned off lets go at its next frame
    hp_taa_set_active(v == "taa");
    hp_smaa_set_active(v == "smaa");
  }
  if (!strcmp(r.key, "smaa_preset") || !strcmp(r.key, "smaa_edges")) hp_smaa_set(r.key, v.c_str());
  if (!strcmp(r.key, "taa_sharpen")) hp_taa_set("sharpen", (float)atof(v.c_str()));
  if (!strcmp(r.key, "taa_lod_bias")) hp_taa_set("lod", (float)atof(v.c_str()));
  if (!strcmp(r.key, "taa_jitter")) hp_taa_set("jitter", (float)atof(v.c_str()));
  if (!strcmp(r.key, "motion_blur") || !strcmp(r.key, "vignette") || !strcmp(r.key, "depth_of_field"))
    hp_fx_set(r.key, v.c_str());
  if (!strcmp(r.key, "lod_distance")) hp_lod_set((float)atof(v.c_str()));
  if (!strcmp(r.key, "draw_distance")) hp_draw_set((float)atof(v.c_str()));
  if (!strcmp(r.key, "engine_volume")) hp_sound_set((float)atof(v.c_str()));
  if (!strncmp(r.key, "mix_", 4)) hp_sound_mix(r.key, (float)atof(v.c_str()));
  if (!strcmp(r.key, "audio_headroom")) hp_sound_set_headroom((float)atof(v.c_str()));
  if (!strcmp(r.key, "anisotropy")) hp_aniso_set(atoi(v.c_str()));
  if (!strcmp(r.key, "vsync")) hp_fps_vsync_set(v == "true");
  if (!strncmp(r.key, "hdr", 3) && (strcmp(r.key, "hdr") || !r.restart)) hp_hdr_set(r.key, v.c_str());
}

void change(Row& r, int dir) {
  if (row_dimmed(r)) return;
  if (r.action) {
    if (dir > 0) cal_open();
    return;
  }
  set_choice(r, r.cur + dir);
}

// ------------------------------------------------------------------------------------------------ input

bool g_disabled = false;
bool g_open = false;
volatile LONG g_drain_pad = 0;  // after closing: the game gets a centred pad until it is let go
bool g_drain_keys = false;      // after closing: the game gets no keys until the menu's keys are let go
bool g_pad_hints = true;        // the hints show pad buttons (the pad was used last), else keys

volatile LONG g_pad_buttons = 0, g_pad_lx = 0, g_pad_ly = 0;
volatile LONG g_pad_seen = 0;

// A held direction: once, then again after 350 ms, then every 90 ms; `fast`: every 35 ms after a second. A gap of
// more than 150 ms since the last poll (a change that stalls a frame: SMAA QUALITY compiles its shaders again) starts
// the wait anew, so a single press is not taken for a hold (owner: HIGH -> MEDIUM jumped two steps).
struct Repeat {
  bool down = false;
  double next = 0, last = 0;
  int count = 0;
  bool step(bool now_down, double t, bool fast = false) {
    const bool gap = last > 0 && t - last > 150;
    last = t;
    if (now_down && down && gap) {
      next = t + 350;
      count = 0;
      return false;
    }
    if (!now_down) {
      down = false;
      return false;
    }
    if (!down) {
      down = true;
      count = 0;
      next = t + 350;
      return true;
    }
    if (t >= next) {
      next = t + (fast && ++count > 10 ? 35 : 90);
      return true;
    }
    return false;
  }
};

struct Edge {
  bool down = false;
  bool step(bool now_down) {
    bool hit = now_down && !down;
    down = now_down;
    return hit;
  }
};

bool game_in_front() {
  HWND w = GetForegroundWindow();
  DWORD pid = 0;
  if (w) GetWindowThreadProcessId(w, &pid);
  return pid == GetCurrentProcessId();
}

bool key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

const int kMenuKeys[] = {VK_F1, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_ESCAPE, VK_BACK, VK_RETURN,
                         VK_PRIOR, VK_NEXT, VK_TAB, VK_DELETE};
bool g_drawn = false;  // the menu was drawn this frame (hp_menu_wash)
float g_panel[4] = {};  // what the menu covers, in fractions of the screen: x0, y0, x1, y1 (hp_menu_panel)

void set_open(bool on, const char* how, bool by_pad) {
  if (on == g_open) return;
  g_open = on;
  if (on) {
    g_pad_hints = by_pad;
    fix_sel();
  } else {
    cal_close();
    InterlockedExchange(&g_drain_pad, 1);
    g_drain_keys = true;
  }
  hp_log("[menu] %s (%s)", on ? "open" : "closed", how);
}

void poll(double t) {
  static Edge f1, esc, bksp, b_btn, start_btn, a_btn, enter, x_btn, del, lb, rb, pgup, pgdn, tab;
  static Repeat up, down, left, right;
  static double back_since = 0;
  static bool back_used = false;
  const bool front = game_in_front();
  const WORD pad = (WORD)g_pad_buttons;
  const int lx = (int)g_pad_lx, ly = (int)g_pad_ly;

  // Keys only count while the game is in front.
  bool k_f1 = front && key(VK_F1), k_esc = front && key(VK_ESCAPE), k_bk = front && key(VK_BACK);
  bool k_up = front && key(VK_UP), k_dn = front && key(VK_DOWN), k_l = front && key(VK_LEFT),
       k_r = front && key(VK_RIGHT);

  // Back held for 0.7 s toggles the menu (once per hold).
  bool back = pad & XINPUT_GAMEPAD_BACK;
  if (back) {
    if (back_since == 0) back_since = t;
    if (!back_used && t - back_since >= 700) {
      back_used = true;
      set_open(!g_open, "pad Back held", true);
    }
  } else {
    back_since = 0;
    back_used = false;
  }
  if (f1.step(k_f1)) set_open(!g_open, "F1", false);

  bool any_key = false;
  if (front)
    for (int vk : kMenuKeys) any_key = any_key || key(vk);
  if (g_drain_keys && !any_key) g_drain_keys = false;

  const bool p_b = pad & XINPUT_GAMEPAD_B, p_start = pad & XINPUT_GAMEPAD_START;
  const bool b_hit = b_btn.step(p_b), start_hit = start_btn.step(p_start);
  const bool esc_hit = esc.step(k_esc), bk_hit = bksp.step(k_bk);
  const bool a_hit = a_btn.step(pad & XINPUT_GAMEPAD_A), enter_hit = enter.step(front && key(VK_RETURN));
  const bool x_hit = x_btn.step(pad & XINPUT_GAMEPAD_X), del_hit = del.step(front && key(VK_DELETE));
  // Tab alone (Alt + Tab leaves the game); with Shift it goes back.
  const bool tab_hit = tab.step(front && key(VK_TAB) && !key(VK_MENU)), shift = key(VK_SHIFT);
  const bool prev_hit = lb.step(pad & XINPUT_GAMEPAD_LEFT_SHOULDER) | pgup.step(front && key(VK_PRIOR)) | (tab_hit && shift);
  const bool next_hit = rb.step(pad & XINPUT_GAMEPAD_RIGHT_SHOULDER) | pgdn.step(front && key(VK_NEXT)) | (tab_hit && !shift);
  const bool d_up = k_up || (pad & XINPUT_GAMEPAD_DPAD_UP) || ly > 16000;
  const bool d_dn = k_dn || (pad & XINPUT_GAMEPAD_DPAD_DOWN) || ly < -16000;
  const bool d_l = k_l || (pad & XINPUT_GAMEPAD_DPAD_LEFT) || lx < -16000;
  const bool d_r = k_r || (pad & XINPUT_GAMEPAD_DPAD_RIGHT) || lx > 16000;
  const bool s_up = up.step(d_up, t), s_dn = down.step(d_dn, t);
  const bool s_l = left.step(d_l, t, true), s_r = right.step(d_r, t, true);
  if (!g_open) return;
  if (pad || std::abs(lx) > 16000 || std::abs(ly) > 16000) g_pad_hints = true;
  else if (any_key) g_pad_hints = false;
  if (g_cal) {  // the calibration screen: B / Esc / Backspace / Start / A / Enter go back to the rows
    if (!hp_hdr_active() || b_hit || start_hit || esc_hit || bk_hit || a_hit || enter_hit) {
      cal_close();
      return;
    }
    if (s_up || s_dn) g_cal_sel ^= 1;
    if (s_l) cal_change(-1);
    if (s_r) cal_change(+1);
    return;
  }
  // Back closes only by holding it again (a press would close, and the same hold would open it again).
  if (b_hit || start_hit || esc_hit || bk_hit) {
    set_open(false, b_hit ? "pad B" : start_hit ? "pad Start" : "key", b_hit || start_hit);
    return;
  }
  if (prev_hit) g_tab = (g_tab + kTabs - 1) % kTabs;
  if (next_hit) g_tab = (g_tab + 1) % kTabs;
  fix_sel();
  if (s_up) move_sel(-1);
  if (s_dn) move_sel(+1);
  if (g_sel[g_tab] < 0) return;
  Row& r = g_rows[g_sel[g_tab]];
  if (s_l) change(r, -1);
  if (s_r) change(r, +1);
  if (a_hit || enter_hit) {  // opens the calibration; flips a row with two values
    if (r.action) change(r, +1);
    else if (r.choices.size() == 2) set_choice(r, r.cur ^ 1);
  }
  if (x_hit || del_hit) set_choice(r, r.def);
  fix_sel();  // a change can hide or grey rows
}

// ------------------------------------------------------------------------------------------------ drawing

struct Gfx {
  IDirect3DDevice9* dev = nullptr;
  IDirect3DTexture9* atlas = nullptr;
  int atlas_w = 0, atlas_h = 0;
  unsigned atlas_gen = 0;
  IDirect3DStateBlock9* sb = nullptr;
  bool failed = false;
} g_gfx;

template <typename T>
void release(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

void release_gfx() {
  release(g_gfx.atlas);
  release(g_gfx.sb);
  g_gfx.dev = nullptr;
}

bool fail(const char* what) {
  release_gfx();
  g_gfx.failed = true;
  hp_log("[menu] %s: the menu cannot be drawn", what);
  return false;
}

// The state block, and the atlas texture with the view's pixels as they are now (white, the coverage in alpha).
bool ensure_gfx(IDirect3DDevice9* dev) {
  if (g_gfx.failed) return false;
  if (g_gfx.dev != dev || !g_gfx.sb) {
    release_gfx();
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_gfx.sb))) return fail("no state block");
    g_gfx.dev = dev;
  }
  const HpUiAtlas a = hp_menu_view_atlas();
  if (!a.px || a.w <= 0) return false;
  if (!g_gfx.atlas || g_gfx.atlas_w != a.w || g_gfx.atlas_h != a.h) {
    release(g_gfx.atlas);
    // Managed; a device that has no managed pool (Direct3D 9Ex) gets a dynamic one. Reset frees either.
    if (FAILED(dev->CreateTexture(a.w, a.h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_gfx.atlas, nullptr)) &&
        FAILED(dev->CreateTexture(a.w, a.h, 1, D3DUSAGE_DYNAMIC, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_gfx.atlas, nullptr)))
      return fail("no texture for the letters");
    g_gfx.atlas_w = a.w, g_gfx.atlas_h = a.h;
    g_gfx.atlas_gen = a.gen - 1;
  }
  if (g_gfx.atlas_gen != a.gen) {
    D3DLOCKED_RECT lr;
    if (FAILED(g_gfx.atlas->LockRect(0, &lr, nullptr, 0))) return fail("the letters' texture cannot be written");
    for (int y = 0; y < a.h; ++y) {
      DWORD* dst = (DWORD*)((BYTE*)lr.pBits + (size_t)y * lr.Pitch);
      const uint8_t* src = a.px + (size_t)y * a.w;
      for (int x = 0; x < a.w; ++x) dst[x] = 0x00FFFFFF | ((DWORD)src[x] << 24);
    }
    g_gfx.atlas->UnlockRect(0);
    g_gfx.atlas_gen = a.gen;
  }
  return true;
}

std::vector<HpUiVtx> g_verts;

// What the picture shows now (menu_view.cpp lays it out).
bool build(float W, float H) {
  HpMenuView v;
  v.version = HP_RELEASE;
  v.tabs.assign(kTabName, kTabName + kTabs);
  v.tab = g_tab;
  v.most = g_most;
  v.pad = g_pad_hints;
  v.cal = g_cal;
  v.cal_sel = g_cal_sel;
  v.cal_value[0] = g_cal_value[0], v.cal_value[1] = g_cal_value[1];
  for (int i : tab_rows(g_tab)) {
    const Row& r = g_rows[i];
    HpMenuRowView o;
    const int n = (int)r.choices.size();
    o.head = r.head, o.label = r.label, o.value = r.choices[r.cur].label;
    o.child = r.child, o.dim = row_dimmed(r), o.focus = i == g_sel[g_tab];
    o.less = !r.action && r.cur > 0, o.more = r.action || r.cur + 1 < n;
    if (r.gauge && n > 1) o.at = (float)r.cur / (n - 1), o.def = (float)r.def / (n - 1);
    if (i == g_hdr_row && !r.restart && r.cur == 1 && hp_hdr_offered() == 0) o.note = "NO HDR SCREEN";
    else if (r.action && !o.dim && !hp_hdr_active()) o.note = "NOT IN USE";
    else if (r.restart && r.cur != r.run) o.note = "NEXT START";
    else if (!strcmp(r.key, "fps") && hp_fps_uneven())  // the screen does not follow the tick rate: uneven motion
      o.note = "SCREEN SHOWS " + std::to_string(hp_fps_uneven());
    else if (r.restart) o.note = "NEEDS RESTART", o.quiet = true;
    if (o.focus) {
      v.help = r.help;
      if (r.restart)
        v.remark = r.cur != r.run ? "Saved. It takes effect at the next start of the game."
                                  : "A change here takes effect at the next start of the game.";
      v.accept = r.action ? "OPEN" : n == 2 ? "SWITCH" : nullptr;
    }
    v.rows.push_back(o);
  }
  return hp_menu_view_build(v, W, H, &g_verts, g_panel);
}

void draw(IDirect3DDevice9* d) {
  if (d->TestCooperativeLevel() != D3D_OK) return;
  IDirect3DSurface9* bb = nullptr;
  if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
  D3DSURFACE_DESC desc;
  bb->GetDesc(&desc);
  hp_aa_own(true);
  // The view first (it puts the letters it needs into the atlas), then the texture.
  static bool no_fonts = false;
  if (!build((float)desc.Width, (float)desc.Height)) {
    if (!no_fonts) hp_log("[menu] the typefaces cannot be read: the menu cannot be drawn");
    no_fonts = true;
  }
  if (no_fonts || !ensure_gfx(d) || g_verts.empty()) {
    bb->Release();
    hp_aa_own(false);
    return;
  }
  IDirect3DSurface9 *rt0 = nullptr, *ds = nullptr;
  d->GetRenderTarget(0, &rt0);
  d->GetDepthStencilSurface(&ds);
  const bool captured = SUCCEEDED(g_gfx.sb->Capture());
  if (captured && SUCCEEDED(d->BeginScene())) {
    d->SetRenderTarget(0, bb);  // also the whole-target viewport
    d->SetDepthStencilSurface(nullptr);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
    d->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    d->SetRenderState(D3DRS_VERTEXBLEND, D3DVBF_DISABLE);
    d->SetRenderState(D3DRS_WRAP0, 0);
    // The colour is the vertex's; the alpha is the vertex's times the atlas's (1 where a shape has no texture).
    // One texel is one pixel, so the atlas is read unfiltered.
    d->SetTexture(0, g_gfx.atlas);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    d->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)g_verts.size() / 3, g_verts.data(), sizeof(HpUiVtx));
    d->SetTexture(0, nullptr);
    if (rt0) d->SetRenderTarget(0, rt0);
    d->SetDepthStencilSurface(ds);
    d->EndScene();
  }
  if (captured) g_gfx.sb->Apply();
  release(rt0);
  release(ds);
  bb->Release();
  hp_aa_own(false);
  static bool said = false;
  if (!said) hp_log("[menu] first drawn at %ux%u, %u triangles", desc.Width, desc.Height, (unsigned)g_verts.size() / 3);
  said = true;
  g_drawn = captured;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ entry points

void hp_menu_init() {
  if (!hp_exe_known()) {
    g_disabled = true;
    return;
  }
  build_rows();
  hp_log("[menu] settings menu ready: F1, or hold the pad's Back for 0.7 s");
}

void hp_menu_off() { g_disabled = true; }

bool hp_menu_pad(uint16_t buttons, int16_t lx, int16_t ly) {
  InterlockedExchange(&g_pad_buttons, buttons);
  InterlockedExchange(&g_pad_lx, lx);
  InterlockedExchange(&g_pad_ly, ly);
  InterlockedExchange(&g_pad_seen, 1);
  if (g_drain_pad && !g_open && buttons == 0 && std::abs((int)lx) < 8000 && std::abs((int)ly) < 8000)
    InterlockedExchange(&g_drain_pad, 0);
  return g_open || g_drain_pad;
}

bool hp_menu_eats_input() { return g_open || g_drain_pad || g_drain_keys; }

float hp_menu_wash() {
  if (!g_drawn) return 1.0f;
  return g_cal ? 0.0f : 1.0f - 0xA0 / 255.0f;
}

void hp_menu_panel(float* box) {
  for (int i = 0; i < 4; ++i) box[i] = g_drawn && !g_cal ? g_panel[i] : 0.0f;
}

void hp_menu_present(void* device) {
  g_drawn = false;
  if (g_disabled || !device) return;
  poll(hp_now_ms());
  if (g_open) draw((IDirect3DDevice9*)device);
}

void hp_menu_before_reset(void* device) {
  if (g_gfx.dev == (IDirect3DDevice9*)device) release_gfx();
  g_gfx.failed = false;
}
