// The settings menu's picture on the build machine: src/menu_view.cpp's triangles filled by a small software
// rasteriser (Direct3D 9's rules: pixel centres on whole coordinates, point-sampled atlas, source-alpha blend) and
// saved as 24-bit BMP files. For looking at a layout change without a game run; the rows here are examples, not
// menu.cpp's list.
//
// Build and run from the repo's root:
//   c++ -std=c++17 -O2 -o /tmp/menu_preview tools/menu_preview.cpp src/menu_view.cpp
//   /tmp/menu_preview OUTDIR [WIDTH HEIGHT [BACKGROUND.bmp]]      (default 1280 800; a 24-bit BMP of that size)
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../src/menu_view.h"

static std::vector<uint8_t> g_ttf[2];
const uint8_t* hp_menu_font(int which, size_t* size) {
  static const char* const kFile[2] = {"third_party/fonts/RussoOne-Regular.ttf", "third_party/fonts/Electrolize-Regular.ttf"};
  std::vector<uint8_t>& d = g_ttf[which];
  if (d.empty()) {
    if (FILE* f = fopen(kFile[which], "rb")) {
      uint8_t buf[65536];
      size_t n;
      while ((n = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
      fclose(f);
    }
  }
  *size = d.size();
  return d.empty() ? nullptr : d.data();
}

struct Image {
  int w, h;
  std::vector<float> rgb;  // 0 .. 255
};

static void fill(Image& im, const std::vector<HpUiVtx>& v, const HpUiAtlas& a) {
  for (size_t t = 0; t + 2 < v.size(); t += 3) {
    const HpUiVtx &p0 = v[t], &p1 = v[t + 1], &p2 = v[t + 2];
    const float area = (p1.x - p0.x) * (p2.y - p0.y) - (p2.x - p0.x) * (p1.y - p0.y);
    if (area == 0) continue;
    const int x0 = std::max(0, (int)std::floor(std::min({p0.x, p1.x, p2.x}))), x1 = std::min(im.w - 1, (int)std::ceil(std::max({p0.x, p1.x, p2.x})));
    const int y0 = std::max(0, (int)std::floor(std::min({p0.y, p1.y, p2.y}))), y1 = std::min(im.h - 1, (int)std::ceil(std::max({p0.y, p1.y, p2.y})));
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) {
        // Barycentric weights at the pixel's centre; an edge belongs to the triangle on one side only.
        float w0 = ((p1.x - x) * (p2.y - y) - (p2.x - x) * (p1.y - y)) / area;
        float w1 = ((p2.x - x) * (p0.y - y) - (p0.x - x) * (p2.y - y)) / area;
        float w2 = 1 - w0 - w1;
        auto in = [&](float w, const HpUiVtx& a0, const HpUiVtx& b0) {
          if (w > 0) return true;
          if (w < 0) return false;
          const float dx = (b0.x - a0.x) * (area > 0 ? 1 : -1), dy = (b0.y - a0.y) * (area > 0 ? 1 : -1);
          return dy < 0 || (dy == 0 && dx > 0);  // left or top edge
        };
        if (!in(w0, p1, p2) || !in(w1, p2, p0) || !in(w2, p0, p1)) continue;
        float c[4];
        for (int k = 0; k < 4; ++k) {
          const int s = k * 8;
          c[k] = w0 * ((p0.c >> s) & 255) + w1 * ((p1.c >> s) & 255) + w2 * ((p2.c >> s) & 255);
        }
        const float u = w0 * p0.u + w1 * p1.u + w2 * p2.u, tv = w0 * p0.v + w1 * p1.v + w2 * p2.v;
        const int tx = std::min(a.w - 1, std::max(0, (int)std::floor(u * a.w))), ty = std::min(a.h - 1, std::max(0, (int)std::floor(tv * a.h)));
        const float alpha = c[3] / 255.0f * a.px[(size_t)ty * a.w + tx] / 255.0f;
        float* d = &im.rgb[((size_t)y * im.w + x) * 3];
        d[0] += (c[2] - d[0]) * alpha, d[1] += (c[1] - d[1]) * alpha, d[2] += (c[0] - d[2]) * alpha;
      }
  }
}

static bool save(const Image& im, const std::string& path) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return false;
  const int stride = (im.w * 3 + 3) & ~3, size = 54 + stride * im.h;
  uint8_t h[54] = {'B', 'M'};
  auto put = [&](int at, int v) { memcpy(h + at, &v, 4); };
  put(2, size), put(10, 54), put(14, 40), put(18, im.w), put(22, im.h), put(34, stride * im.h);
  h[26] = 1, h[28] = 24;
  fwrite(h, 1, 54, f);
  std::vector<uint8_t> line(stride);
  for (int y = im.h - 1; y >= 0; --y) {
    for (int x = 0; x < im.w; ++x)
      for (int k = 0; k < 3; ++k) line[x * 3 + k] = (uint8_t)std::min(255.0f, std::max(0.0f, im.rgb[((size_t)y * im.w + x) * 3 + 2 - k] + 0.5f));
    fwrite(line.data(), 1, stride, f);
  }
  fclose(f);
  return true;
}

static Image background(int w, int h, const char* bmp) {
  Image im{w, h, std::vector<float>((size_t)w * h * 3)};
  std::vector<uint8_t> d;
  if (bmp) {
    if (FILE* f = fopen(bmp, "rb")) {
      uint8_t buf[65536];
      size_t n;
      while ((n = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
      fclose(f);
    }
  }
  int bw = 0, bh = 0, off = 0;
  if (d.size() > 54) memcpy(&off, &d[10], 4), memcpy(&bw, &d[18], 4), memcpy(&bh, &d[22], 4);
  const bool use = bw == w && std::abs(bh) == h && d[28] == 24 && d.size() >= (size_t)off + (size_t)((w * 3 + 3) & ~3) * h;
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      float* p = &im.rgb[((size_t)y * w + x) * 3];
      if (use) {
        const uint8_t* s = &d[off + (size_t)((w * 3 + 3) & ~3) * (bh > 0 ? h - 1 - y : y) + x * 3];
        p[0] = s[2], p[1] = s[1], p[2] = s[0];
      } else {  // a sky, a horizon and a road with bright marks: enough to judge the wash and the edges
        const float t = (float)y / h;
        const bool mark = t > 0.55f && std::abs(x - w / 2 - (int)((t - 0.55f) * 0)) < (int)(4 + 40 * (t - 0.55f)) && (int)(t * 40) % 2;
        p[0] = t < 0.55f ? 60 + 180 * t : mark ? 240 : 40 + 30 * t;
        p[1] = t < 0.55f ? 90 + 200 * t : mark ? 220 : 42 + 30 * t;
        p[2] = t < 0.55f ? 150 + 150 * t : mark ? 120 : 48 + 30 * t;
      }
    }
  return im;
}

static HpMenuRowView row(const char* label, const char* value, float at = -1, float def = -1) {
  HpMenuRowView r;
  r.label = label, r.value = value, r.at = at, r.def = def;
  return r;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: menu_preview OUTDIR [WIDTH HEIGHT [BACKGROUND.bmp]]\n");
    return 2;
  }
  const std::string out = argv[1];
  const int W = argc > 3 ? atoi(argv[2]) : 1280, H = argc > 3 ? atoi(argv[3]) : 800;
  const char* bg = argc > 4 ? argv[4] : nullptr;

  HpMenuView base;
  base.version = "1.0.0";
  base.tabs = {"GRAPHICS", "HDR", "SOUND", "GAME"};
  base.most = 10 + 2 * kHpMenuHeadShare;
  std::vector<std::pair<std::string, HpMenuView>> views;
  {
    HpMenuView v = base;
    v.rows = {row("ANTI-ALIASING", "TAA"), row("SHARPENING", "20%", 0.2f, 0.1f), row("TEXTURE DETAIL", "+1", 0.25f, 0),
              row("JITTER", "100%"), row("TEXTURE FILTERING", "16X", 1, 1), row("DRAW DISTANCE", "1.5X", 0.4f, 0),
              row("DETAIL DISTANCE", "STANDARD", 0, 0), row("MOTION BLUR", "ON"), row("DEPTH OF FIELD", "ON"),
              row("VIGNETTE", "50%", 0.5f, 1)};
    v.rows[1].child = v.rows[2].child = v.rows[3].child = true;
    v.rows[4].head = "WORLD", v.rows[7].head = "CAMERA";
    v.rows[0].focus = v.rows[0].less = true;
    v.help = "SMAA smooths edges in each frame. TAA also calms shimmer, but is a little softer.";
    views.push_back({"graphics", v});
    v.rows[0].focus = false, v.rows[5].focus = v.rows[5].less = v.rows[5].more = true;
    v.help = "Things and roadside bushes appear further away (bushes at most 2x). Costs some speed.";
    v.pad = false;
    views.push_back({"graphics-keys", v});
  }
  {
    HpMenuView v = base;
    v.tab = 1;
    v.rows = {row("HDR", "OFF"), row("CALIBRATION", "OPEN"), row("PEAK BRIGHTNESS", "AUTO", 0, 0),
              row("PAPER WHITE", "200 NITS", 0.375f, 0.375f), row("HUD BRIGHTNESS", "AUTO", 0, 0),
              row("HIGHLIGHT STRENGTH", "50%", 0.5f, 0.5f), row("DEEPER DARKS", "OFF")};
    for (size_t i = 1; i < v.rows.size(); ++i) v.rows[i].child = v.rows[i].dim = true;
    v.rows[0].focus = v.rows[0].more = true;
    v.accept = "SWITCH";
    v.help = "Brighter lights on an HDR screen (Steam Deck OLED, HDR TV). HDR must be on for the display.";
    views.push_back({"hdr-off", v});
    for (size_t i = 1; i < v.rows.size(); ++i) v.rows[i].dim = false;
    v.rows[0].value = "ON", v.rows[0].note = "NO HDR SCREEN", v.rows[0].focus = false;
    v.rows[1].focus = v.rows[1].more = true, v.rows[1].note = "NOT IN USE";
    v.accept = "OPEN";
    v.help = "Set peak brightness and paper white with test patterns.";
    views.push_back({"hdr-on", v});
  }
  {
    HpMenuView v = base;
    v.tab = 2;
    v.rows = {row("ENGINE VOLUME", "+3 DB", 0.4f, 0), row("RIVALS AND COPS", "STANDARD", 0.667f, 0.667f),
              row("DOMINANT SOUNDS", "-3 DB", 0.5f, 0.667f), row("WORLD", "STANDARD", 0.667f, 0.667f),
              row("TYRE SQUEAL", "+1.5 DB", 0.75f, 0.667f), row("ROAD NOISE", "-12 DB", 0, 0.667f),
              row("CLEAN SOUND", "ON"), row("AUDIO CHANNELS", "STEREO")};
    v.rows[1].head = "MIX", v.rows[6].head = "OUTPUT";
    v.rows[7].note = "NEXT START";
    v.rows[4].focus = v.rows[4].less = v.rows[4].more = true;
    v.help = "Skids, drifts and braking tyres.";
    views.push_back({"sound", v});
  }
  {
    HpMenuView v = base;
    v.tab = 3;
    v.rows = {row("FRAME RATE", "90"), row("VSYNC", "ON"), row("SKIP INTRO AND LOGIN", "ON")};
    v.rows[0].focus = v.rows[0].less = v.rows[0].more = true;
    v.rows[0].note = "NEXT START";
    v.rows[2].note = "NEEDS RESTART", v.rows[2].quiet = true;
    v.help = "Experimental. The game simulates and draws at this rate. Set the screen to the same rate.";
    v.remark = "Saved. It takes effect at the next start of the game.";
    views.push_back({"game", v});
  }
  {
    HpMenuView v = base;
    v.cal = true, v.cal_sel = 0, v.cal_value[0] = 1000, v.cal_value[1] = 200;
    views.push_back({"calibration", v});
  }
  for (auto& it : views) {
    Image im = background(W, H, bg);
    std::vector<HpUiVtx> verts;
    float box[4];
    if (!hp_menu_view_build(it.second, (float)W, (float)H, &verts, box)) {
      fprintf(stderr, "no typefaces (run from the repo's root)\n");
      return 1;
    }
    // Built twice: the first pass puts new glyphs into the atlas, as a first frame in the game does.
    hp_menu_view_build(it.second, (float)W, (float)H, &verts, box);
    const HpUiAtlas a = hp_menu_view_atlas();
    fill(im, verts, a);
    save(im, out + "/menu-" + it.first + ".bmp");
    printf("%s: %zu triangles, box %.3f %.3f %.3f %.3f, atlas %dx%d\n", it.first.c_str(), verts.size() / 3, box[0], box[1], box[2], box[3], a.w, a.h);
  }
  return 0;
}
