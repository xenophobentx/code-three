// Test aids (conf test_aids = true; never for play). A command file hp-keys.txt beside the DLL is read and deleted
// when it appears; one command per line:
//   pad A+B [ms]     press pad buttons (A B X Y START BACK UP DOWN LEFT RIGHT LB RB) for ms (default 150)
//   wait ms          pause the list
//   shot name        the next presented frame as hp-<name>.bmp
//   mark text        a log line
//   dump addr len    memory as "[probe] addr: bytes" lines (max 4096 bytes)
//   find hex [all]   byte pattern (?? = any byte) in .text (all: the whole image); max 40 hits
//   xref addr        4-byte occurrences of the value in the image; max 60 hits
//   str text         the ASCII string's addresses in the image, and the xrefs of each
//   peek addr        one dword
//   hdr readback     the next HDR-encoded frame read back and logged; hdr KEY VALUE sets an hdr_* key live
//   taa KEY VALUE    a TAA setting live (taa.cpp: debug, sharpen, lod, jitter, blend, reject, luma, mask, pdepth,
//                    reproj 0|1); taa log N: the next N frames one line each (jitter, camera, votes, right stick)
//   rsdead PERCENT   the right stick reads centred below this share of its travel (0 off); camera free-look test
//   set KEY VALUE    a live setting of the menu (lod_distance, anisotropy, engine_volume, audio_headroom, mix_*, ...)
//   buses            the game's 14 mixer buses to the log: volume, data gain, compressor values (sound.cpp)
//   finish NAME EXIT the next update of the running state machine behaviour NAME stores the exit key read at
//                    address EXIT (hex) and reports done (hsm_trace on)
#include <windows.h>
#include <xinput.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "common.h"

static uint32_t button(const std::string& n) {
  static const struct { const char* n; uint32_t b; } t[] = {
      {"A", XINPUT_GAMEPAD_A},         {"B", XINPUT_GAMEPAD_B},          {"X", XINPUT_GAMEPAD_X},
      {"Y", XINPUT_GAMEPAD_Y},         {"START", XINPUT_GAMEPAD_START},  {"BACK", XINPUT_GAMEPAD_BACK},
      {"UP", XINPUT_GAMEPAD_DPAD_UP},  {"DOWN", XINPUT_GAMEPAD_DPAD_DOWN}, {"LEFT", XINPUT_GAMEPAD_DPAD_LEFT},
      {"RIGHT", XINPUT_GAMEPAD_DPAD_RIGHT}, {"LB", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"RB", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {"RT", HP_PAD_RT}, {"LT", HP_PAD_LT}, {"LSR", HP_PAD_LS_RIGHT}, {"LSL", HP_PAD_LS_LEFT}, {"RSR", HP_PAD_RS_RIGHT}, {"RSL", HP_PAD_RS_LEFT}};
  for (auto& e : t)
    if (n == e.n) return e.b;
  return 0;
}

static void dump(uintptr_t a, size_t n) {
  if (n > 4096) n = 4096;
  for (size_t o = 0; o < n; o += 16) {
    uint8_t b[16];
    size_t k = n - o < 16 ? n - o : 16;
    if (!hp_read((void*)(a + o), b, k)) {
      hp_log("[probe] %08x: not readable", (unsigned)(a + o));
      return;
    }
    char line[80];
    int p = 0;
    for (size_t i = 0; i < k; ++i) p += snprintf(line + p, sizeof line - p, " %02x", b[i]);
    hp_log("[probe] %08x:%s", (unsigned)(a + o), line);
  }
}

// Scan [lo, hi) in readable committed pages only.
template <typename F>
static void scan(uintptr_t lo, uintptr_t hi, F f) {
  uintptr_t p = lo;
  while (p < hi) {
    MEMORY_BASIC_INFORMATION mb;
    if (!VirtualQuery((void*)p, &mb, sizeof mb)) break;
    uintptr_t end = (uintptr_t)mb.BaseAddress + mb.RegionSize;
    if (end > hi) end = hi;
    bool ok = mb.State == MEM_COMMIT && !(mb.Protect & (PAGE_NOACCESS | PAGE_GUARD));
    if (ok && !f(p, end)) return;
    p = end;
  }
}

static void find(const std::string& hex, bool all) {
  std::vector<int> pat;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    if (hex[i] == '?') pat.push_back(-1);
    else pat.push_back((int)strtol(hex.substr(i, 2).c_str(), nullptr, 16));
  }
  if (pat.empty()) return;
  HpSection r = all ? hp_image() : hp_text();
  int hits = 0;
  scan(r.start, r.end, [&](uintptr_t a, uintptr_t b) {
    for (uintptr_t p = a; p + pat.size() <= b; ++p) {
      size_t i = 0;
      while (i < pat.size() && (pat[i] < 0 || ((const uint8_t*)p)[i] == pat[i])) ++i;
      if (i == pat.size()) {
        hp_log("[probe] find %s at %08x", hex.c_str(), (unsigned)p);
        if (++hits >= 40) return false;
      }
    }
    return true;
  });
  hp_log("[probe] find %s: %d hits", hex.c_str(), hits);
}

static void xref(uint32_t v) {
  HpSection r = hp_image();
  int hits = 0;
  scan(r.start, r.end, [&](uintptr_t a, uintptr_t b) {
    for (uintptr_t p = a; p + 4 <= b; ++p) {
      if (memcmp((const void*)p, &v, 4)) continue;
      uint8_t pre[2] = {0, 0};
      hp_read((void*)(p - 2), pre, 2);
      hp_log("[probe] xref %08x at %08x (before: %02x %02x)", v, (unsigned)p, pre[0], pre[1]);
      if (++hits >= 60) return false;
    }
    return true;
  });
  hp_log("[probe] xref %08x: %d hits", v, hits);
}

static void str(const std::string& s) {
  HpSection r = hp_image();
  std::vector<uintptr_t> at;
  scan(r.start, r.end, [&](uintptr_t a, uintptr_t b) {
    for (uintptr_t p = a; p + s.size() + 1 <= b; ++p)
      if (!memcmp((const void*)p, s.c_str(), s.size() + 1) && (p == a || ((const char*)p)[-1] == 0)) {
        at.push_back(p);
        if (at.size() >= 10) return false;
      }
    return true;
  });
  hp_log("[probe] str \"%s\": %d places", s.c_str(), (int)at.size());
  for (uintptr_t p : at) xref((uint32_t)p);
}

static void run(const std::string& line) {
  char cmd[32] = {}, a1[256] = {}, a2[64] = {};
  if (sscanf(line.c_str(), "%31s %255s %63s", cmd, a1, a2) < 1) return;
  std::string c = cmd;
  if (c == "pad") {
    uint32_t b = 0;
    std::string names = a1;
    size_t pos = 0;
    while (pos <= names.size()) {
      size_t e = names.find('+', pos);
      if (e == std::string::npos) e = names.size();
      b |= button(names.substr(pos, e - pos));
      pos = e + 1;
    }
    int ms = a2[0] ? atoi(a2) : 150;
    hp_pad_press(b, ms);
    Sleep(ms + 100);
  } else if (c == "wait") {
    Sleep(atoi(a1));
  } else if (c == "shot") {
    hp_shot_request(a1[0] ? a1 : "shot");
    Sleep(300);
  } else if (c == "mark") {
    hp_log("[mark] %s", line.c_str() + 5);
  } else if (c == "dump") {
    dump(strtoul(a1, nullptr, 16), strtoul(a2, nullptr, 0));
  } else if (c == "find") {
    find(a1, !strcmp(a2, "all"));
  } else if (c == "xref") {
    xref(strtoul(a1, nullptr, 16));
  } else if (c == "str") {
    str(line.substr(4));
  } else if (c == "finish") {
    hp_hsm_finish(a1, strtoul(a2, nullptr, 16));
  } else if (c == "taa") {
    hp_taa_set(a1, (float)atof(a2));
  } else if (c == "rsdead") {
    hp_pad_right_deadzone((float)atof(a1) / 100.0f);
  } else if (c == "hdr") {
    if (!strcmp(a1, "readback")) hp_hdr_readback();
    else hp_hdr_set(a1, a2);
  } else if (c == "set") {  // the menu's live settings: set lod_distance 2 | anisotropy 1 | engine_volume 6 | ...
    if (!strcmp(a1, "lod_distance")) hp_lod_set((float)atof(a2));
    else if (!strcmp(a1, "draw_distance")) hp_draw_set((float)atof(a2));
    else if (!strcmp(a1, "anisotropy")) hp_aniso_set(atoi(a2));
    else if (!strcmp(a1, "engine_volume")) hp_sound_set((float)atof(a2));
    else if (!strcmp(a1, "audio_headroom")) hp_sound_set_headroom((float)atof(a2));
    else if (hp_sound_mix(a1, (float)atof(a2))) {}
    else hp_fx_set(a1, a2);
  } else if (c == "buses") {
    hp_sound_dump();
  } else if (c == "rprobe") {
    hp_rprobe_frames(a1[0] ? atoi(a1) : 2);
  } else if (c == "peek") {
    uint32_t v = 0;
    bool ok = hp_read((void*)strtoul(a1, nullptr, 16), &v, 4);
    hp_log("[probe] peek %s = %s%08x", a1, ok ? "" : "(not readable) ", v);
  } else {
    hp_log("[testaid] unknown command: %s", line.c_str());
  }
}

static DWORD WINAPI testaid_thread(void*) {
  std::wstring path = hp_dir() + L"hp-keys.txt";
  for (;;) {
    Sleep(100);
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) continue;
    std::string text;
    char buf[4096];
    DWORD got;
    while (ReadFile(f, buf, sizeof buf, &got, nullptr) && got) text.append(buf, got);
    CloseHandle(f);
    DeleteFileW(path.c_str());
    size_t pos = 0;
    while (pos < text.size()) {
      size_t e = text.find('\n', pos);
      if (e == std::string::npos) e = text.size();
      std::string line = text.substr(pos, e - pos);
      pos = e + 1;
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (!line.empty()) run(line);
    }
  }
}

void hp_testaid_start() {
  if (!hp_conf_bool("test_aids", false)) return;
  hp_log("[testaid] on: commands from hp-keys.txt");
  CloseHandle(CreateThread(nullptr, 0, testaid_thread, nullptr, 0, nullptr));
}
