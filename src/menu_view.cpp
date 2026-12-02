// The settings menu's picture: layout, text and shapes as one triangle list over one glyph atlas.
//
// The look follows the game's own front end as its screens show it (nothing of the game is read or used):
//   * everything leans along one slant, about 20 degrees from upright: panel edges, bars, the rows of a list (each
//     row starts a little further left than the one above it) and the lines of a text;
//   * names and titles in a wide, heavy, slanted face in capitals; explanations in a light, square, upright face in
//     mixed case, light blue with a small arrow in front;
//   * the chosen row is a bright bar, white with a blue glow, with dark text on it and three slanted stripes at its
//     left end;
//   * a header strip between thin lines with a row of slanted hatch marks at its end;
//   * button hints at the bottom right: a ring with the button's letter in its colour, then the word.
// The typefaces are Russo One and Electrolize (SIL Open Font License, third_party/fonts), drawn with stb_truetype
// into the atlas at the size the screen needs; the slant of the display face is put on its outlines before they are
// filled, so slanted text is as sharp as upright text. Rings, key frames and arrows are computed into the same
// atlas. Slanted edges get a one-pixel fade (the back buffer has no multisampling at this point).
//
// Coordinates here are in pixels with a pixel's centre at +0.5; the vertices go out shifted by -0.5, where
// Direct3D 9 has its pixel centres. Sizes are in units: 1/720 of the screen's height, or 1/1100 of its width if
// that is less (a 4:3 screen), so the panel and its slant always fit.
#include "menu_view.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wsign-compare"
#define STBTT_STATIC
#define STBTT_assert(x) ((void)0)  // never stop the game over a glyph
#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb/stb_truetype.h"
#pragma GCC diagnostic pop

namespace {

// ------------------------------------------------------------------------------------------------ atlas, faces

constexpr float kItalic = 0.21f;  // the display face's slant (x per y), as the game's slanted capitals
constexpr float kLean = 0.37f;    // the layout's slant (x per y), as the game's frames and lists

enum FaceId { kTitle, kLabel, kTab, kNote, kKey, kBody, kHint, kFaces };
const struct {
  int font;
  float em, shear;  // em in units
} kFaceDef[kFaces] = {{0, 31.0f, kItalic}, {0, 20.5f, kItalic}, {0, 16.0f, kItalic}, {0, 12.5f, kItalic},
                      {0, 12.5f, 0.0f},    {1, 17.5f, 0.0f},    {1, 15.5f, 0.0f}};

struct Glyph {
  bool baked = false;
  int index = 0, w = 0, h = 0, ox = 0, oy = 0, ax = 0, ay = 0;  // ox, oy: the bitmap's corner from the pen, y down
  float adv = 0;
};
struct Face {
  float scale = 0, cap = 0;  // font units to pixels; the capitals' height in pixels
  Glyph g[95];
};
struct Sprite {
  int kind, w, h, ax, ay;
};
struct Atlas {
  std::vector<uint8_t> px;
  int w = 0, h = 0, x = 0, y = 0, shelf = 0;
  unsigned gen = 0;
  bool full = false;
};

stbtt_fontinfo g_font[2];
int g_fonts = 0;  // 0 not read yet, 1 ready, -1 failed
Face g_face[kFaces];
std::vector<Sprite> g_sprites;
Atlas g_atlas;
float g_u = 0;  // pixels per unit the atlas was made for

bool fonts() {
  if (g_fonts) return g_fonts > 0;
  g_fonts = -1;
  for (int i = 0; i < 2; ++i) {
    size_t n = 0;
    const uint8_t* d = hp_menu_font(i, &n);
    if (!d || n < 1024 || !stbtt_InitFont(&g_font[i], d, stbtt_GetFontOffsetForIndex(d, 0))) return false;
  }
  g_fonts = 1;
  return true;
}

// Room for w x h in the atlas (rows of glyphs, one pixel apart). False: full.
bool room(int w, int h, int* x, int* y) {
  Atlas& a = g_atlas;
  if (a.x + w + 1 > a.w) {
    a.x = 0;
    a.y += a.shelf + 1;
    a.shelf = 0;
  }
  if (w + 1 > a.w || a.y + h + 1 > a.h) {
    a.full = true;
    return false;
  }
  *x = a.x;
  *y = a.y;
  a.x += w + 1;
  a.shelf = std::max(a.shelf, h);
  ++a.gen;
  return true;
}

void set_scale(float u) {
  if (u == g_u && !g_atlas.px.empty()) return;
  g_u = u;
  Atlas& a = g_atlas;
  a.w = u <= 1.6f ? 1024 : u <= 3.2f ? 2048 : 4096;
  a.h = a.w / 2;
  a.px.assign((size_t)a.w * a.h, 0);
  a.x = a.y = a.shelf = 0;
  a.full = false;
  ++a.gen;
  int x, y;
  room(4, 4, &x, &y);  // at 0, 0: solid, for shapes without a texture
  for (int j = 0; j < 4; ++j) memset(&a.px[(size_t)j * a.w], 255, 4);
  g_sprites.clear();
  for (int i = 0; i < kFaces; ++i) {
    Face& f = g_face[i];
    f = Face();
    const stbtt_fontinfo* info = &g_font[kFaceDef[i].font];
    f.scale = stbtt_ScaleForMappingEmToPixels(info, kFaceDef[i].em * u);
    int x0, y0, x1, y1;
    f.cap = stbtt_GetCodepointBox(info, 'H', &x0, &y0, &x1, &y1) ? y1 * f.scale : kFaceDef[i].em * u * 0.7f;
  }
}

const Glyph& glyph(int face, int ch) {
  Face& f = g_face[face];
  if (ch < 32 || ch > 126) ch = '?';
  Glyph& g = f.g[ch - 32];
  if (g.baked) return g;
  g.baked = true;
  const stbtt_fontinfo* info = &g_font[kFaceDef[face].font];
  g.index = stbtt_FindGlyphIndex(info, ch);
  int adv, lsb;
  stbtt_GetGlyphHMetrics(info, g.index, &adv, &lsb);
  g.adv = adv * f.scale;
  stbtt_vertex* v = nullptr;
  const int n = stbtt_GetGlyphShape(info, g.index, &v);
  if (n > 0) {
    // The slant goes on the outline (x += shear * y, y up from the baseline), then the box of what is left.
    const float shear = kFaceDef[face].shear;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    auto point = [&](short& x, short y) {
      x = (short)std::lround(x + shear * y);
      x0 = std::min(x0, (float)x), x1 = std::max(x1, (float)x), y0 = std::min(y0, (float)y), y1 = std::max(y1, (float)y);
    };
    for (int i = 0; i < n; ++i) {
      point(v[i].x, v[i].y);
      if (v[i].type == STBTT_vcurve || v[i].type == STBTT_vcubic) point(v[i].cx, v[i].cy);
      if (v[i].type == STBTT_vcubic) point(v[i].cx1, v[i].cy1);
    }
    const int ix0 = (int)std::floor(x0 * f.scale), ix1 = (int)std::ceil(x1 * f.scale);
    const int iy0 = (int)std::floor(-y1 * f.scale), iy1 = (int)std::ceil(-y0 * f.scale);
    const int w = ix1 - ix0, h = iy1 - iy0;
    if (w > 0 && h > 0 && room(w, h, &g.ax, &g.ay)) {
      stbtt__bitmap bm = {w, h, g_atlas.w, &g_atlas.px[(size_t)g.ay * g_atlas.w + g.ax]};
      stbtt_Rasterize(&bm, 0.35f, v, n, f.scale, f.scale, 0.0f, 0.0f, ix0, iy0, 1, nullptr);
      g.w = w, g.h = h, g.ox = ix0, g.oy = iy0;
    }
  }
  if (v) stbtt_FreeShape(info, v);
  return g;
}

// Shapes computed into the atlas. kFrame: the outline of a box with fully round ends (a ring when w = h), about
// 1.6 units thick. kLeft / kRight: a filled arrow head.
enum { kFrame, kLeft, kRight };
const Sprite* sprite(int kind, int w, int h) {
  for (const Sprite& s : g_sprites)
    if (s.kind == kind && s.w == w && s.h == h) return &s;
  Sprite s = {kind, w, h, 0, 0};
  if (w <= 0 || h <= 0 || !room(w, h, &s.ax, &s.ay)) return nullptr;
  const float t = std::max(1.5f, 1.6f * g_u);
  for (int j = 0; j < h; ++j)
    for (int i = 0; i < w; ++i) {
      float cov = 0;
      if (kind == kFrame) {  // distance to the box's edge, negative inside
        const float r = h * 0.5f, px = std::fabs(i + 0.5f - w * 0.5f) - (w * 0.5f - r), py = std::fabs(j + 0.5f - h * 0.5f);
        const float d = (px > 0 ? std::sqrt(px * px + py * py) : py) - r;
        cov = std::min(1.0f, std::max(0.0f, t * 0.5f - std::fabs(d + t * 0.5f) + 0.5f));
      } else {  // 4 x 4 points a pixel
        for (int sj = 0; sj < 4; ++sj)
          for (int si = 0; si < 4; ++si) {
            float x = (i + (si + 0.5f) / 4) / w, y = (j + (sj + 0.5f) / 4) / h;
            if (kind == kLeft) x = 1 - x;
            if (std::fabs(y - 0.5f) * 2 <= 1 - x) cov += 1.0f / 16;
          }
      }
      g_atlas.px[(size_t)(s.ay + j) * g_atlas.w + s.ax + i] = (uint8_t)(cov * 255 + 0.5f);
    }
  g_sprites.push_back(s);
  return &g_sprites.back();
}

// ------------------------------------------------------------------------------------------------ drawing

std::vector<HpUiVtx>* g_out = nullptr;
float g_k = 0, g_ys = 0;  // the layout's slant now, and the height at which nothing is shifted

float lean(float x, float y) { return x + (g_ys - y) * g_k; }

uint32_t fade(uint32_t c, float a) {
  return (c & 0xFFFFFF) | ((uint32_t)((c >> 24) * std::min(1.0f, std::max(0.0f, a)) + 0.5f) << 24);
}

void vtx(float x, float y, uint32_t c, float u, float v) { g_out->push_back({x - 0.5f, y - 0.5f, 0.0f, 1.0f, c, u, v}); }

// A band from y0 down to y1; its left and right ends at the top (a) and at the bottom (b). No texture.
void band(float y0, float y1, float a0, float a1, float b0, float b1, uint32_t c00, uint32_t c10, uint32_t c01,
          uint32_t c11) {
  const float u = 2.0f / g_atlas.w, v = 2.0f / g_atlas.h;
  vtx(a0, y0, c00, u, v), vtx(a1, y0, c10, u, v), vtx(b0, y1, c01, u, v);
  vtx(a1, y0, c10, u, v), vtx(b1, y1, c11, u, v), vtx(b0, y1, c01, u, v);
}

// A box with a colour at each corner (top left, top right, bottom left, bottom right). Leaning with the layout
// unless told not to; a leaning box's left and right edges fade over one pixel.
void box4(float x0, float y0, float x1, float y1, uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11,
          bool leaning = true) {
  y0 = std::floor(y0 + 0.5f), y1 = std::floor(y1 + 0.5f);
  if (y1 <= y0 || x1 <= x0) return;
  if (!leaning || g_k == 0) {
    x0 = std::floor(x0 + 0.5f), x1 = std::floor(x1 + 0.5f);
    band(y0, y1, x0, x1, x0, x1, c00, c10, c01, c11);
    return;
  }
  const float mid = (x0 + x1) * 0.5f, i0 = std::min(x0 + 0.5f, mid), i1 = std::max(x1 - 0.5f, mid);
  auto part = [&](float l, float r, uint32_t tl, uint32_t tr, uint32_t bl, uint32_t br) {
    band(y0, y1, lean(l, y0), lean(r, y0), lean(l, y1), lean(r, y1), tl, tr, bl, br);
  };
  part(x0 - 0.5f, i0, c00 & 0xFFFFFF, c00, c01 & 0xFFFFFF, c01);
  if (i1 > i0) part(i0, i1, c00, c10, c01, c11);
  part(i1, x1 + 0.5f, c10, c10 & 0xFFFFFF, c11, c11 & 0xFFFFFF);
}
void box(float x0, float y0, float x1, float y1, uint32_t cl, uint32_t cr, bool leaning = true) {
  box4(x0, y0, x1, y1, cl, cr, cl, cr, leaning);
}
void box(float x0, float y0, float x1, float y1, uint32_t c) { box4(x0, y0, x1, y1, c, c, c, c); }

// A piece of the atlas, upright, its corner on a whole pixel.
void stamp(float x, float y, int ax, int ay, int w, int h, uint32_t c) {
  x = std::floor(x + 0.5f), y = std::floor(y + 0.5f);
  const float u0 = (float)ax / g_atlas.w, v0 = (float)ay / g_atlas.h, u1 = (float)(ax + w) / g_atlas.w,
              v1 = (float)(ay + h) / g_atlas.h;
  vtx(x, y, c, u0, v0), vtx(x + w, y, c, u1, v0), vtx(x, y + h, c, u0, v1);
  vtx(x + w, y, c, u1, v0), vtx(x + w, y + h, c, u1, v1), vtx(x, y + h, c, u0, v1);
}

float text_w(int face, const char* s) {
  const stbtt_fontinfo* info = &g_font[kFaceDef[face].font];
  float w = 0;
  int last = -1;
  for (; *s; ++s) {
    const Glyph& g = glyph(face, (unsigned char)*s);
    if (last >= 0) w += stbtt_GetGlyphKernAdvance(info, last, g.index) * g_face[face].scale;
    w += g.adv;
    last = g.index;
  }
  return w;
}

const uint32_t kShadow = 0xC0000000;

// One line. x: its left end, centre or right end (align -1, 0, 1); yc: the middle of its capitals. The line's place
// leans with the layout; the letters themselves are never resampled. A shadow only where the text is large: on the
// panel small text is clearer without one.
void text(int face, const char* s, float x, float yc, int align, uint32_t c, bool shadow = false) {
  const stbtt_fontinfo* info = &g_font[kFaceDef[face].font];
  const Face& f = g_face[face];
  const float base = std::floor(yc + f.cap * 0.5f + 0.5f);
  float pen = lean(x, yc);
  if (align >= 0) pen -= text_w(face, s) * (align ? 1.0f : 0.5f);
  pen = std::floor(pen + 0.5f);
  const float off = std::max(1.0f, std::floor(g_u * 1.4f + 0.5f));
  for (int pass = shadow ? 0 : 1; pass < 2; ++pass) {
    float p = pen;
    int last = -1;
    for (const char* q = s; *q; ++q) {
      const Glyph& g = glyph(face, (unsigned char)*q);
      if (last >= 0) p += stbtt_GetGlyphKernAdvance(info, last, g.index) * f.scale;
      if (g.w) {
        const float gx = std::floor(p + 0.5f) + g.ox, gy = base + g.oy;
        if (pass == 0) stamp(gx + off, gy + off, g.ax, g.ay, g.w, g.h, fade(kShadow, (c >> 24) / 255.0f));
        else stamp(gx, gy, g.ax, g.ay, g.w, g.h, c);
      }
      p += g.adv;
      last = g.index;
    }
  }
}
void text(int face, const std::string& s, float x, float yc, int align, uint32_t c, bool shadow = false) {
  text(face, s.c_str(), x, yc, align, c, shadow);
}

// A shape from the atlas with its centre at x, yc (x leans with the layout).
void shape(int kind, int w, int h, float x, float yc, uint32_t c) {
  if (const Sprite* s = sprite(kind, w, h)) stamp(lean(x, yc) - w * 0.5f, yc - h * 0.5f, s->ax, s->ay, w, h, c);
}

// Words broken into lines no wider than `width`.
std::vector<std::string> wrap(int face, const std::string& s, float width) {
  std::vector<std::string> lines;
  std::string line;
  size_t i = 0;
  while (i < s.size()) {
    size_t j = s.find(' ', i);
    if (j == std::string::npos) j = s.size();
    const std::string word = s.substr(i, j - i);
    const std::string longer = line.empty() ? word : line + " " + word;
    if (!line.empty() && text_w(face, longer.c_str()) > width) {
      lines.push_back(line);
      line = word;
    } else {
      line = longer;
    }
    i = j + 1;
  }
  if (!line.empty()) lines.push_back(line);
  return lines;
}

// Colours (ARGB), read off the game's screens: its list blue, its title blue, its help blue, the hint letters.
constexpr uint32_t kWhite = 0xFFFFFFFF, kText = 0xFFE6ECF4, kDim = 0xFF56616E, kSoft = 0xFF9AA7B6, kBlue = 0xFF6FB0EC,
                   kTitleBlue = 0xFF9FC5EC, kHelp = 0xFFA4E0FD, kAccent = 0xFF2F86F0, kAmber = 0xFFFFB02E,
                   kInk = 0xFF07111F, kGreen = 0xFF8CD23C, kRed = 0xFFF0504B, kPadBlue = 0xFF4BA3F5;

// A button hint: on a pad a ring with the button's letter in its colour, else a framed key name; then the word.
struct Hint {
  const char *button, *key, *word;
  uint32_t c;
};
float mark_w(const Hint& h, bool pad) {
  const float u = g_u;
  const bool ring = pad && strlen(h.button) == 1;
  return ring ? std::floor(25 * u + 0.5f) : std::floor(text_w(kKey, pad ? h.button : h.key) + 15 * u + 0.5f);
}
// The ring or frame alone, its left end at x.
void mark(const Hint& h, bool pad, float x, float yc, uint32_t frame = kText) {
  const float u = g_u, w = mark_w(h, pad);
  const bool ring = pad && strlen(h.button) == 1;
  const int hh = ring ? (int)w : (int)std::floor(23 * u + 0.5f);
  shape(kFrame, (int)w, hh, x + w * 0.5f, yc, frame);
  text(kKey, pad ? h.button : h.key, x + w * 0.5f, yc, 0, ring ? h.c : frame);
}
float hint_w(const Hint& h, bool pad) { return mark_w(h, pad) + 8 * g_u + text_w(kHint, h.word); }
void hint(const Hint& h, bool pad, float x, float yc) {
  mark(h, pad, x, yc);
  text(kHint, h.word, x + mark_w(h, pad) + 8 * g_u, yc, -1, kWhite);
}
const Hint kHintDefault = {"X", "DEL", "DEFAULT", kPadBlue}, kHintClose = {"B", "ESC", "CLOSE", kRed},
           kHintAccept = {"A", "ENTER", "", kGreen}, kHintDone = {"B", "ESC", "DONE", kRed},
           kHintPrev = {"LB", "PGUP", "", kText}, kHintNext = {"RB", "PGDN", "", kText};

// ------------------------------------------------------------------------------------------------ the calibration

// Words only, on black, upright; the boxes (0.06, 0.24)-(0.46, 0.70) and (0.54, 0.24)-(0.94, 0.70) of the screen
// are left to the HDR output pass's patterns (hdr.cpp, kPeakPanel / kPaperPanel).
void build_cal(const HpMenuView& v, float W, float H) {
  const float u = g_u;
  g_k = 0;
  box4(0, 0, W, H, 0xFF000000, 0xFF000000, 0xFF000000, 0xFF000000, false);
  text(kTitle, "HDR CALIBRATION", W * 0.5f, 0.085f * H, 0, kWhite);
  const float x[2] = {0.26f * W, 0.74f * W};
  const char* const title[2] = {"PEAK PATTERN", "PAPER WHITE CARD"};
  const char* const help[2] = {"Raise peak brightness until the disc just disappears.",
                               "Set it so this looks like a sheet of paper in your room."};
  const char* const name[2] = {"PEAK BRIGHTNESS", "PAPER WHITE"};
  for (int i = 0; i < 2; ++i) {
    const bool focus = v.cal_sel == i;
    text(kTab, title[i], x[i], 0.195f * H, 0, focus ? kTitleBlue : kDim);
    text(kBody, help[i], x[i], 0.745f * H, 0, focus ? kHelp : kSoft);
    char value[32];
    snprintf(value, sizeof value, "%d NITS", v.cal_value[i]);
    // Label and value on one bar, no wider than the pattern's box above it.
    const float yc = 0.815f * H, half = std::min(228 * u, 0.2f * W), l = x[i] + half - 196 * u, r = x[i] + half - 16 * u;
    if (focus) {
      box(x[i] - half, yc - 19 * u, x[i] + half, yc + 19 * u, 0xFFFFFFFF, 0xFFC4DEFF, false);
      const int a = (int)std::floor(11 * u + 0.5f);
      shape(kLeft, a, a + a / 2, l, yc, kInk);
      shape(kRight, a, a + a / 2, r, yc, kInk);
    }
    text(kLabel, name[i], x[i] - half + 16 * u, yc, -1, focus ? kInk : kSoft);
    text(kLabel, value, (l + r) * 0.5f, yc, 0, focus ? kInk : kSoft);
  }
  const float yc = 0.93f * H;
  const float w = hint_w(kHintDone, v.pad);
  text(kHint, "UP / DOWN: PATTERN     LEFT / RIGHT: CHANGE", W * 0.5f - w * 0.5f - 20 * u, yc, 0, kSoft);
  const float tw = text_w(kHint, "UP / DOWN: PATTERN     LEFT / RIGHT: CHANGE");
  hint(kHintDone, v.pad, W * 0.5f - w * 0.5f - 20 * u + tw * 0.5f + 40 * u, yc);
}

// ------------------------------------------------------------------------------------------------ the menu

void build_menu(const HpMenuView& v, float W, float H, float out_box[4]) {
  const float u = g_u;
  auto px = [&](float units) { return std::floor(units * u + 0.5f); };
  const float line = std::max(1.0f, px(1.2f));
  const float pw = px(800), pad = px(54), head_h = px(54), tabs_h = px(40), gap = px(10), help_h = px(74),
              hints_h = px(40), margin = px(12);
  const float fixed = head_h + tabs_h + gap + gap + help_h + hints_h;
  const float avail = H - 2 * margin - fixed;
  const float most = std::max(1.0f, v.most);
  const float row_h = std::max(px(28), std::min(px(40), std::floor(avail / most)));
  const float sec_h = std::floor(row_h * kHpMenuHeadShare);
  const float rows_h = std::max(row_h, std::min(std::ceil(most * row_h), avail));
  const float ph = fixed + rows_h;
  const float x0 = std::floor((W - pw) * 0.5f), y0 = std::floor((H - ph) * 0.5f), x1 = x0 + pw;
  g_ys = y0 + ph * 0.5f;
  g_k = std::max(0.0f, std::min(kLean, (W - 2 * margin - pw) / ph));
  const float side = g_k * ph * 0.5f + 2;
  out_box[0] = std::max(0.0f, (x0 - side) / W), out_box[1] = std::max(0.0f, y0 / H);
  out_box[2] = std::min(1.0f, (x1 + side) / W), out_box[3] = std::min(1.0f, (y0 + ph) / H);

  // The game behind, dimmed (hdr.cpp undoes this wash through hp_menu_wash: the alpha is 0xA0 there too); then
  // the panel, opaque (hdr.cpp takes what differs from the washed scene for HUD).
  box4(0, 0, W, H, 0xA0000000, 0xA0000000, 0xA0000000, 0xA0000000, false);
  box4(x0, y0, x1, y0 + ph, 0xFF080D15, 0xFF0D1826, 0xFF04070C, 0xFF09111C);

  // The header strip: title, version, hatch marks; thin lines above and below.
  box(x0, y0, x1, y0 + head_h, 0xFF0E1826, 0xFF16263C);
  box(x0, y0, x1, y0 + line, 0x90FFFFFF, 0x30FFFFFF);
  box(x0, y0 + head_h - line, x1, y0 + head_h, 0x50FFFFFF, 0x18FFFFFF);
  for (int i = 0; i < 3; ++i)  // the three stripes of the chosen row, as the title's mark
    box(x0 + px(14) + i * px(9), y0 + px(15), x0 + px(14) + i * px(9) + px(5), y0 + head_h - px(15), kAccent);
  text(kTitle, "CODE THREE SETTINGS", x0 + pad, y0 + head_h * 0.5f, -1, kWhite, true);
  for (int i = 0; i < 12; ++i) {
    const float hx = x1 - px(18) - i * px(11);
    box(hx - px(3), y0 + px(12), hx, y0 + head_h - px(12), fade(0x60FFFFFF, 1.0f - i / 12.0f));
  }
  text(kHint, v.version, x1 - px(18) - 12 * px(11) - px(10), y0 + head_h * 0.5f, 1, kSoft);

  // The tabs: the chosen one a blue slanted bar, LB / RB (Page Up / Page Down) at the ends.
  {
    const float ty = y0 + head_h, tc = ty + tabs_h * 0.5f + px(2);
    const float lw = mark_w(kHintPrev, v.pad), rw = mark_w(kHintNext, v.pad);
    mark(kHintPrev, v.pad, x0 + pad - px(16), tc, kSoft);
    mark(kHintNext, v.pad, x1 - pad + px(16) - rw, tc, kSoft);
    const float left = x0 + pad - px(16) + lw + px(14), right = x1 - pad + px(16) - rw - px(14);
    const int n = (int)v.tabs.size();
    const float cell = n ? (right - left) / n : 0;
    for (int i = 0; i < n; ++i) {
      const float cx = left + cell * (i + 0.5f);
      if (i == v.tab) {
        box(cx - cell * 0.5f + px(4), tc - px(14), cx + cell * 0.5f - px(4), tc + px(14), 0xFF2A7BE4, 0xFF1B5FC4);
        box(cx - cell * 0.5f + px(4), tc + px(14), cx + cell * 0.5f - px(4), tc + px(14) + line, 0xC0BFE0FF);
      }
      text(kTab, v.tabs[i], cx, tc, 0, i == v.tab ? kWhite : kBlue);
    }
    box(x0, ty + tabs_h + px(3), x1, ty + tabs_h + px(3) + line, 0x402F86F0, 0x102F86F0);
  }

  // The rows. A tab taller than the room scrolls so that the chosen row is in view.
  const float ry = y0 + head_h + tabs_h + gap;
  const int n = (int)v.rows.size();
  std::vector<float> top(n + 1, 0.0f);
  int sel = -1;
  for (int i = 0; i < n; ++i) {
    top[i + 1] = top[i] + (v.rows[i].head ? sec_h : 0) + row_h;
    if (v.rows[i].focus) sel = i;
  }
  static float scroll = 0;
  if (top[n] <= rows_h) scroll = 0;
  else if (sel >= 0) scroll = std::max(top[sel + 1] - rows_h, std::min(std::min(scroll, top[sel]), top[n] - rows_h));
  if (top[n] > rows_h) {  // a thin bar on the right: where the shown rows are in the list
    const float bx = x1 - px(20);
    box(bx, ry, bx + px(3), ry + rows_h, 0x30FFFFFF);
    box(bx, ry + rows_h * scroll / top[n], bx + px(3), ry + rows_h * (scroll + rows_h) / top[n], kAccent);
  }
  const float vr = x1 - pad, vw = px(236);  // the value column: its right end and width
  for (int i = 0; i < n; ++i) {
    const HpMenuRowView& r = v.rows[i];
    if (top[i] < scroll - 0.5f || top[i + 1] > scroll + rows_h + 0.5f) continue;
    float y = ry + top[i] - scroll;
    if (r.head) {
      const float hc = y + sec_h * 0.5f + px(3);
      text(kNote, r.head, x0 + pad, hc, -1, kBlue);
      box(x0 + pad + text_w(kNote, r.head) + px(12), hc, vr, hc + line, 0x506FB0EC, 0x006FB0EC);
      y += sec_h;
    }
    const float yc = y + row_h * 0.5f;
    const float lx = x0 + pad + (r.child ? px(26) : 0);
    if (r.focus) {
      // The bar: white to a light blue, a blue glow above and below it, three stripes at its left end.
      const float bx0 = x0 + pad - px(14), bx1 = vr + px(14), by0 = y + px(4), by1 = y + row_h - px(4);
      const uint32_t g0 = 0x003D8BFF;
      for (int layer = 0; layer < 2; ++layer) {
        const float glow = px(layer ? 4 : 10);
        const uint32_t g1 = layer ? 0x903D8BFF : 0x483D8BFF;
        box4(bx0 - px(3), by0 - glow, bx1 + px(3), by0, g0, g0, g1, g1);
        box4(bx0 - px(3), by1, bx1 + px(3), by1 + glow, g1, g1, g0, g0);
      }
      box(bx0, by0, bx1, by1, 0xFFFFFFFF, 0xFFC4DEFF);
      for (int s = 0; s < 3; ++s) {
        const float sx = bx0 - px(9) - s * px(10);
        box(sx - px(6), by0, sx, by1, s == 0 ? 0xFFFFFFFF : s == 1 ? 0xFFD6E8FF : 0xFFA9CFFF);
      }
    } else if (r.child) {
      box(lx - px(15), yc - px(6), lx - px(12), yc + px(6), r.dim ? 0x60566170 : 0xB06FB0EC);
    }
    const uint32_t ink = r.focus ? kInk : r.dim ? kDim : kText, val = r.focus ? kInk : r.dim ? kDim : kTitleBlue;
    text(kLabel, r.label, lx, yc, -1, ink);
    const bool gauge = r.at >= 0;
    const float vc = gauge ? yc - px(3) : yc;
    text(kLabel, r.value, vr - vw * 0.5f, vc, 0, val);
    if (gauge) {  // where the value is in its range; a tick at the default
      const float g0 = vr - vw + px(30), g1 = vr - px(30), gy = yc + px(11), gh = std::max(2.0f, px(3));
      const uint32_t track = r.focus ? 0x4007111F : r.dim ? 0x30566170 : 0x38FFFFFF;
      const uint32_t fill = r.focus ? kInk : r.dim ? kDim : kAccent;
      box(g0, gy, g1, gy + gh, track);
      if (r.at > 0) box(g0, gy, g0 + (g1 - g0) * std::min(1.0f, r.at), gy + gh, fill);
      if (r.def >= 0) {
        const float dx = g0 + (g1 - g0) * std::min(1.0f, r.def);
        box(dx - line, gy - px(3), dx + line, gy + gh + px(3), r.focus ? kInk : r.dim ? kDim : kText);
      }
    }
    if (r.focus) {
      const int a = (int)px(11);
      if (r.less) shape(kLeft, a, a + a / 2, vr - vw + px(12), yc, kInk);
      if (r.more) shape(kRight, a, a + a / 2, vr - px(12), yc, kInk);
    }
    if (!r.note.empty()) {
      const float nx = vr - vw - px(20), nw = text_w(kNote, r.note.c_str());
      if (r.focus) box(nx - nw - px(8), yc - px(10), nx + px(8), yc + px(10), 0xFF2A1A00);
      text(kNote, r.note, nx, yc, 1, r.quiet && !r.focus ? 0xFFA87C2C : kAmber);
    }
  }

  // The help: light blue, a small arrow in front (as the game's), an amber remark under it.
  const float fy = ry + rows_h + gap;
  box(x0 + pad - px(14), fy - px(4), vr + px(14), fy - px(4) + line, 0x40FFFFFF, 0x10FFFFFF);
  {
    const float step = px(22);
    float yc = fy + px(14);
    const int a = (int)px(9);
    if (!v.help.empty()) shape(kLeft, a, a + a / 4, x0 + pad + a * 0.5f, yc, kBlue);
    const std::vector<std::string> lines = wrap(kBody, v.help, pw - 2 * pad - px(20));
    for (size_t i = 0; i < lines.size() && i < 2; ++i, yc += step) text(kBody, lines[i], x0 + pad + px(20), yc, -1, kHelp);
    if (v.remark) text(kBody, v.remark, x0 + pad + px(20), yc, -1, kAmber);
  }

  // The hints, from the right: close, default, what A does here. On the left: changes need no saving.
  {
    const float yc = y0 + ph - hints_h * 0.5f - px(2), space = px(26);
    box(x0, y0 + ph - hints_h - px(4), x1, y0 + ph, 0xFF0B1320, 0xFF111E30);
    box(x0, y0 + ph - line, x1, y0 + ph, 0x30FFFFFF, 0x90FFFFFF);
    float x = vr + px(14);
    x -= hint_w(kHintClose, v.pad);
    hint(kHintClose, v.pad, x, yc);
    x -= space + hint_w(kHintDefault, v.pad);
    hint(kHintDefault, v.pad, x, yc);
    if (v.accept) {
      Hint h = kHintAccept;
      h.word = v.accept;
      x -= space + hint_w(h, v.pad);
      hint(h, v.pad, x, yc);
    }
    text(kHint, "CHANGES ARE SAVED AT ONCE", x0 + pad - px(14), yc, -1, kSoft);
  }
}

}  // namespace

bool hp_menu_view_build(const HpMenuView& v, float W, float H, std::vector<HpUiVtx>* out, float out_box[4]) {
  out->clear();
  for (int i = 0; i < 4; ++i) out_box[i] = 0;
  if (!fonts() || W < 320 || H < 200) return false;
  set_scale(std::min(H / 720.0f, W / 1100.0f));
  g_out = out;
  g_k = 0, g_ys = 0;
  if (v.cal) build_cal(v, W, H);
  else build_menu(v, W, H, out_box);
  g_out = nullptr;
  return true;
}

HpUiAtlas hp_menu_view_atlas() { return {g_atlas.px.data(), g_atlas.w, g_atlas.h, g_atlas.gen}; }
