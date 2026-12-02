// hsm_trace (conf, test aid, default false): logs the front-end state machine's behaviours as they start, so the
// startup screens can be mapped. Data writes only: each behaviour vtable's slot 7 (the per-frame driver, thiscall,
// no stack arguments; +0x2C is the behaviour's phase, +0x39 is set once it has started) is pointed at a small stub
// that calls hsm_enter(this, index) and jumps on to the original.
//
// The behaviours are found in memory, not from a list in the source: every registration stub
//   push NAME; call HASH; mov ecx,[esp+8]; mov [ecx],eax; add esp,4; mov [ecx+4],edx; mov dword [ecx+8],CREATE
// and in CREATE the first "mov dword [eax], VTABLE".
#include <windows.h>
#include <cstring>
#include "common.h"
#include "iat.h"

namespace {
const uint32_t kHash = 0x811CF0;  // name -> 64-bit id (the Steam build)
const int kMax = 256;

struct Beh {
  char name[16];
  uint32_t vt;
  void* orig;
  void* orig_update;  // slot 3: the behaviour's own update (nonzero return = done)
  volatile LONG started;
};
Beh g_beh[kMax];
int g_n = 0;
uint8_t* g_stubs = nullptr;
uint8_t* g_ustubs = nullptr;
CRITICAL_SECTION g_force_lock;
char g_force[16];         // finish this behaviour at its next update (test aid `finish NAME [exit]`)
uint32_t g_force_exit = 0;  // address of the 8-byte exit key the behaviour's own update would store at +0x30

bool g_trace = false;  // log every behaviour start (hsm_trace)

// ---- skip_startup: the intro, the EA login and the NFS World ad, once, at start-up only ----
// A behaviour's own update stores an exit key from a global before it reports done; a forced finish stores the same
// key. Each rule names the instruction in the game's update that loads that key, checked byte for byte at start.
struct Rule {
  const char* name;
  uint32_t check_at;     // the update's "mov reg, [key]" instruction
  uint8_t check[6];
  uint32_t key_at;       // the exit key the update would store
  bool ok;               // the check matched
};
Rule g_rules[] = {
    {"HSB_PLAYSEQ", 0x4D5F4B, {0x8B, 0x15, 0xC8, 0x5C, 0xE2, 0x00}, 0xE25CC8, false},   // logos and notices
    {"WAITFORANYCO", 0x4D4844, {0x8B, 0x0D, 0x20, 0x5C, 0xE2, 0x00}, 0xE25C20, false},  // demo video
    {"RUNPRCONTEXT", 0x4E101B, {0x8B, 0x0D, 0x18, 0x6E, 0xE2, 0x00}, 0xE26E18, false},  // NFS World ad
};
bool g_skip = false;
volatile LONG g_title_seen = 0;   // HSB_P1BIND started: the intro is over
volatile LONG g_login_state = 0;  // 0 wait, 1 login screen, 2 B pressed, 3 YES chosen, 4 login cancelled
volatile LONG g_ad_done = 0;
volatile LONG g_logos_done = 0;
volatile LONG g_demo_pressed = 0;
volatile LONG g_hidden = 0;  // the present hold over the login screens was started
double g_boot_until = 0;          // the rules end after this (ms), whatever happened

bool boot_active() { return g_skip && !g_ad_done && hp_now_ms() < g_boot_until; }

uint32_t rule_key(const char* name) {
  if (!boot_active()) return 0;
  for (Rule& r : g_rules) {
    if (!r.ok || strcmp(r.name, name)) continue;
    // The logos: the first time only (a forced finish of the demo video's wait goes back to them: a loop, so the
    // demo video is answered with a pad press instead, see startup_event).
    if (r.key_at == 0xE25CC8) return g_title_seen || InterlockedExchange(&g_logos_done, 1) ? 0 : r.key_at;
    if (r.key_at == 0xE25C20) return 0;
    if (r.key_at == 0xE26E18) return g_login_state == 4 ? r.key_at : 0;                    // the ad after login
  }
  return 0;
}

DWORD WINAPI press_a_demo(void*) {
  Sleep(500);
  hp_log("[startup] demo video: A");
  hp_pad_press(0x1000, 150);
  return 0;
}

DWORD WINAPI press_b(void*) {
  Sleep(300);
  hp_log("[startup] login screen: B (cancel)");
  hp_pad_press(0x2000, 200);
  return 0;
}

DWORD WINAPI press_yes(void*) {
  Sleep(700);
  hp_log("[startup] cancel-login dialog: DOWN, A (yes)");
  hp_pad_press(0x0002, 400);
  Sleep(900);
  hp_pad_press(0x1000, 300);
  InterlockedExchange(&g_login_state, 3);
  return 0;
}

// Start events (hsm_enter): the login screen's answer by the pad, through the game's own cancel path.
void startup_event(const char* name) {
  if (!strcmp(name, "HSB_P1BIND") && !g_title_seen) {
    g_title_seen = 1;
    if (g_skip) hp_log("[startup] title screen");
  }
  if (!boot_active()) return;
  if (!strcmp(name, "WAITFORANYCO") && !g_title_seen && g_rules[1].ok && !InterlockedExchange(&g_demo_pressed, 1)) {
    CloseHandle(CreateThread(nullptr, 0, press_a_demo, nullptr, 0, nullptr));
    return;
  }
  LONG s = g_login_state;
  // The login layout is set just before the sign-in control starts: hide from here until the ad is skipped.
  if (s == 0 && g_title_seen && !strcmp(name, "SET_LAY_SET") && !InterlockedExchange(&g_hidden, 1))
    hp_present_hold(true, 5000);
  if (s == 0 && !strcmp(name, "SIGNIN_CNTRL")) {
    InterlockedExchange(&g_login_state, 1);
  } else if (s == 1 && !strcmp(name, "HSB_WAIT4IN")) {
    InterlockedExchange(&g_login_state, 2);
    CloseHandle(CreateThread(nullptr, 0, press_b, nullptr, 0, nullptr));
  } else if (s == 2 && !strcmp(name, "HSB_WAIT4LS")) {
    InterlockedExchange(&g_login_state, 25);  // pressing
    CloseHandle(CreateThread(nullptr, 0, press_yes, nullptr, 0, nullptr));
  } else if (!strcmp(name, "SETFAILLOGIN") && s >= 1) {
    InterlockedExchange(&g_login_state, 4);
    hp_log("[startup] login cancelled");
  }
}

// After the original update reported done: its exit key (hsm_trace).
void __cdecl hsm_done_c(uint8_t* self, int i) {
  if (!g_trace) return;
  uint32_t key[2] = {};
  hp_read(self + 0x30, key, 8);
  hp_log("[hsm] done  %-12s obj %p exit %08x %08x", g_beh[i].name, (void*)self, key[0], key[1]);
}

// Slot 3 stub: 1 = report "done" now, 0 = run the original update. A behaviour that is done must leave its exit
// key at +0x30/+0x34 (the parent looks the transition up by it; without one it reads through a null pointer).
int __cdecl hsm_update_c(uint8_t* self, int i) {
  if (g_skip) {
    uint32_t key_at = rule_key(g_beh[i].name);
    uint32_t key[2];
    if (key_at && hp_read((void*)(uintptr_t)key_at, key, 8)) {
      memcpy(self + 0x30, key, 8);
      hp_log("[startup] %s skipped", g_beh[i].name);
      if (key_at == 0xE26E18) {
        g_ad_done = 1;
        if (g_hidden) hp_present_hold(false);
        hp_log("[startup] done in %.1f s", hp_now_ms() / 1000.0);
      }
      return 1;
    }
  }
  if (!g_force[0]) return 0;
  int r = 0;
  uint32_t exit_at = 0;
  EnterCriticalSection(&g_force_lock);
  if (!strcmp(g_force, g_beh[i].name)) {
    g_force[0] = 0;
    exit_at = g_force_exit;
    r = 1;
  }
  LeaveCriticalSection(&g_force_lock);
  if (!r) return 0;
  uint32_t key[2] = {0, 0};
  if (!exit_at || !hp_read((void*)(uintptr_t)exit_at, key, 8)) {
    hp_log("[hsm] finish %s: no exit key, not forced", g_beh[i].name);
    return 0;
  }
  memcpy(self + 0x30, key, 8);
  hp_log("[hsm] finish %s obj %p (forced, exit %08x %08x)", g_beh[i].name, (void*)self, key[0], key[1]);
  return 1;
}

void hsm_enter(uint8_t* self, int i) {
  uint32_t phase = 0;
  uint8_t done = 1;
  if (!hp_read(self + 0x2C, &phase, 4) || !hp_read(self + 0x39, &done, 1)) return;
  if (phase != 0 || done) return;
  InterlockedIncrement(&g_beh[i].started);
  startup_event(g_beh[i].name);
  if (!g_trace) return;
  uint32_t p24 = 0, w[4] = {};
  hp_read(self + 0x24, &p24, 4);
  hp_read(self + 0x3C, w, sizeof w);
  hp_log("[hsm] start %-12s obj %p +24 %08x +3c %08x %08x %08x %08x", g_beh[i].name, (void*)self, p24, w[0], w[1],
         w[2], w[3]);
}

void __cdecl hsm_enter_c(uint8_t* self, int i) { hsm_enter(self, i); }

bool read_name(uint32_t a, char* out) {
  char s[16];
  if (!hp_read((void*)(uintptr_t)a, s, sizeof s)) return false;
  for (int k = 0; k < 16; ++k) {
    if (!s[k]) {
      if (k == 0) return false;
      memcpy(out, s, k + 1);
      return true;
    }
    if (s[k] < 32 || s[k] > 126) return false;
  }
  return false;
}

void find_behaviours() {
  static const uint8_t mid[] = {0x8B, 0x4C, 0x24, 0x08, 0x89, 0x01, 0x83, 0xC4, 0x04, 0x89, 0x51, 0x04, 0xC7, 0x41, 0x08};
  HpSection t = hp_text();
  for (uintptr_t p = t.start; p + 30 <= t.end && g_n < kMax; ++p) {
    const uint8_t* b = (const uint8_t*)p;
    if (b[0] != 0x68 || b[5] != 0xE8 || memcmp(b + 10, mid, sizeof mid)) continue;
    int32_t rel;
    memcpy(&rel, b + 6, 4);
    if ((uint32_t)(p + 10 + rel) != kHash) continue;
    uint32_t name_at, create;
    memcpy(&name_at, b + 1, 4);
    memcpy(&create, b + 25, 4);
    Beh& e = g_beh[g_n];
    if (!read_name(name_at, e.name)) continue;
    uint8_t body[64];
    if (!hp_read((void*)(uintptr_t)create, body, sizeof body)) continue;
    for (int k = 0; k + 6 <= 64; ++k)
      if (body[k] == 0xC7 && body[k + 1] == 0x00) {
        memcpy(&e.vt, body + k + 2, 4);
        break;
      }
    if (e.vt) ++g_n;
  }
}
}  // namespace

void hp_hsm_finish(const char* name, uint32_t exit_key_at) {
  EnterCriticalSection(&g_force_lock);
  lstrcpynA(g_force, name, sizeof g_force);
  g_force_exit = exit_key_at;
  LeaveCriticalSection(&g_force_lock);
  hp_log("[hsm] next update of %s reports done (exit key at %08x)", name, exit_key_at);
}

void hp_hsm_start() {
  InitializeCriticalSection(&g_force_lock);
  g_trace = hp_conf_bool("hsm_trace", false);
  g_skip = hp_conf_bool("skip_startup", true);
  if (!g_trace && !g_skip) return;
  if (g_skip) {
    int ok = 0;
    for (Rule& r : g_rules) {
      uint8_t b[6];
      r.ok = hp_read((void*)(uintptr_t)r.check_at, b, 6) && !memcmp(b, r.check, 6);
      ok += r.ok;
      if (!r.ok) hp_log("[startup] %s: the game's code differs from the expected, not skipped", r.name);
    }
    g_boot_until = hp_now_ms() + 300000;
    hp_log("[startup] skip_startup on (%d of 3 checks match)", ok);
  }
  find_behaviours();
  g_stubs = (uint8_t*)VirtualAlloc(nullptr, 32 * kMax, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  g_ustubs = (uint8_t*)VirtualAlloc(nullptr, 64 * kMax, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  if (!g_stubs || !g_ustubs) return;
  // Slot 3 stubs (thiscall, no stack arguments):
  //   push ecx; push i; push ecx; call hsm_update_c; add esp,8; pop ecx; test eax,eax; jnz forced
  //   push ecx; call orig; pop edx; test eax,eax; jz out
  //   push eax; push i; push edx; call hsm_done_c; add esp,8; pop eax
  //   out: ret
  //   forced: mov eax,1; ret
  for (int i = 0; i < g_n; ++i) {
    void** slot = (void**)(uintptr_t)(g_beh[i].vt + 3 * 4);
    void* orig;
    if (!hp_read(slot, &orig, 4)) continue;
    g_beh[i].orig_update = orig;
    uint8_t* s = g_ustubs + 64 * i;
    int k = 0;
    auto call = [&](void* to) {
      s[k++] = 0xE8;
      int32_t rel = (int32_t)((uintptr_t)to - (uintptr_t)(s + k + 4));
      memcpy(s + k, &rel, 4), k += 4;
    };
    auto push_i = [&]() {
      s[k++] = 0x68;
      memcpy(s + k, &i, 4), k += 4;
    };
    s[k++] = 0x51;
    push_i();
    s[k++] = 0x51;
    call((void*)hsm_update_c);
    s[k++] = 0x83, s[k++] = 0xC4, s[k++] = 0x08;
    s[k++] = 0x59;
    s[k++] = 0x85, s[k++] = 0xC0;
    s[k++] = 0x75;
    int jnz_at = k++;
    s[k++] = 0x51;
    call(orig);
    s[k++] = 0x5A;
    s[k++] = 0x85, s[k++] = 0xC0;
    s[k++] = 0x74;
    int jz_at = k++;
    s[k++] = 0x50;
    push_i();
    s[k++] = 0x52;
    call((void*)hsm_done_c);
    s[k++] = 0x83, s[k++] = 0xC4, s[k++] = 0x08;
    s[k++] = 0x58;
    s[jz_at] = (uint8_t)(k - (jz_at + 1));
    s[k++] = 0xC3;
    s[jnz_at] = (uint8_t)(k - (jnz_at + 1));
    s[k++] = 0xB8, s[k++] = 1, s[k++] = 0, s[k++] = 0, s[k++] = 0;
    s[k++] = 0xC3;
  }
  FlushInstructionCache(GetCurrentProcess(), g_ustubs, 64 * kMax);
  for (int i = 0; i < g_n; ++i)
    if (g_beh[i].orig_update) hp_ptr_write((void**)(uintptr_t)(g_beh[i].vt + 3 * 4), g_ustubs + 64 * i, nullptr);
  int hooked = 0;
  for (int i = 0; i < g_n; ++i) {
    void** slot = (void**)(uintptr_t)(g_beh[i].vt + 7 * 4);
    void* orig;
    if (!hp_read(slot, &orig, 4)) continue;
    g_beh[i].orig = orig;
    // push ecx; push i; push ecx; call hsm_enter_c; add esp,8; pop ecx; jmp orig
    uint8_t* s = g_stubs + 32 * i;
    int k = 0;
    s[k++] = 0x51;
    s[k++] = 0x68;
    memcpy(s + k, &i, 4), k += 4;
    s[k++] = 0x51;
    s[k++] = 0xE8;
    int32_t rel = (int32_t)((uintptr_t)hsm_enter_c - (uintptr_t)(s + k + 4));
    memcpy(s + k, &rel, 4), k += 4;
    s[k++] = 0x83, s[k++] = 0xC4, s[k++] = 0x08;
    s[k++] = 0x59;
    s[k++] = 0xE9;
    rel = (int32_t)((uintptr_t)orig - (uintptr_t)(s + k + 4));
    memcpy(s + k, &rel, 4), k += 4;
    if (hp_ptr_write(slot, s, nullptr)) ++hooked;
  }
  FlushInstructionCache(GetCurrentProcess(), g_stubs, 32 * kMax);
  hp_log("[hsm] %d behaviours found, %d traced", g_n, hooked);
}
