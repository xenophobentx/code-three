// The settings menu's picture (menu_view.cpp): what to show goes in, a triangle list and a glyph atlas come out.
// No Windows or Direct3D here, so tools/menu_preview.cpp can draw the same picture on the build machine.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1. Colour ARGB; the atlas gives the alpha's coverage.
struct HpUiVtx {
  float x, y, z, rhw;
  uint32_t c;
  float u, v;
};

struct HpMenuRowView {
  const char* head = nullptr;  // a section header above this row
  const char* label = "";
  std::string value, note;     // note: a short amber remark beside the value (NEXT START, ...)
  bool quiet = false;          // the note is a standing one (NEEDS RESTART): muted
  bool child = false;          // belongs to the row above it: indented
  bool dim = false;            // not in use now
  bool focus = false;
  bool less = false, more = false;  // a value to the left / to the right of this one
  float at = -1, def = -1;     // where the value and the default are in the row's range, 0 .. 1; -1: no gauge
};

struct HpMenuView {
  const char* version = "";
  std::vector<const char*> tabs;
  int tab = 0;
  std::vector<HpMenuRowView> rows;  // the chosen tab's
  float most = 1;                   // the tallest tab in row heights (a header counts kHeadShare): one panel size
  std::string help;                 // the focused row's
  const char* remark = nullptr;     // an amber line under the help
  const char* accept = nullptr;     // what A / Enter does on the focused row (OPEN, SWITCH), or nothing
  bool pad = true;                  // the hints show pad buttons (false: keys)
  bool cal = false;                 // the HDR calibration screen instead
  int cal_sel = 0, cal_value[2] = {0, 0};
};
constexpr float kHpMenuHeadShare = 0.62f;

// The two typefaces as TrueType data: 0 the display face (titles, labels, values), 1 the text face (help, hints).
// menu.cpp has them inside the DLL; the preview tool reads the files.
const uint8_t* hp_menu_font(int which, size_t* size);

// The picture for a W x H back buffer. box: everything but the black wash is inside it (fractions of the screen:
// x0, y0, x1, y1). False: a typeface could not be read.
bool hp_menu_view_build(const HpMenuView& v, float W, float H, std::vector<HpUiVtx>* out, float box[4]);

// The atlas: 8-bit coverage, w x h. gen changes whenever the pixels did (glyphs are drawn into it when first used).
struct HpUiAtlas {
  const uint8_t* px;
  int w, h;
  unsigned gen;
};
HpUiAtlas hp_menu_view_atlas();
