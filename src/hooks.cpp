// hook_test (conf, default false): the code-write tolerance test. Every "call [QueryPerformanceCounter import]"
// (FF 15 <slot>) in the exe's .text becomes "call <our counter>; nop" (E8 rel32 90): a real code change on a path
// the game runs every frame, with the same behaviour. A [hooktest] line every 10 s shows the calls counted.
// If the SteamStub wrapper checked the code at run time, the game would react to this.
#include <windows.h>
#include <cstring>
#include "common.h"

using QpcFn = BOOL(WINAPI*)(LARGE_INTEGER*);
static QpcFn g_qpc = nullptr;
static volatile LONG g_calls = 0;

static BOOL WINAPI counted_qpc(LARGE_INTEGER* t) {
  InterlockedIncrement(&g_calls);
  return g_qpc(t);
}

static DWORD WINAPI hooktest_thread(void*) {
  void** slot = hp_iat_slot("KERNEL32.dll", "QueryPerformanceCounter");
  if (!slot) {
    hp_log("[hooktest] no QueryPerformanceCounter import");
    return 0;
  }
  g_qpc = (QpcFn)*slot;
  HpSection t = hp_text();
  uint8_t pat[6] = {0xFF, 0x15};
  uint32_t s = (uint32_t)(uintptr_t)slot;
  memcpy(pat + 2, &s, 4);
  int sites = 0, done = 0;
  for (uintptr_t p = t.start; p + 6 <= t.end; ++p) {
    if (memcmp((const void*)p, pat, 6)) continue;
    ++sites;
    uint8_t nw[6] = {0xE8, 0, 0, 0, 0, 0x90};
    int32_t rel = (int32_t)((uintptr_t)counted_qpc - (p + 5));
    memcpy(nw + 1, &rel, 4);
    if (hp_code_write((void*)p, nw, 6, pat)) {
      ++done;
      hp_log("[hooktest] call site %p patched", (void*)p);
    }
    p += 5;
  }
  hp_log("[hooktest] %d of %d QueryPerformanceCounter call sites go through the counter", done, sites);
  for (;;) {
    Sleep(10000);
    hp_log("[hooktest] %ld calls counted", (long)InterlockedExchange(&g_calls, 0));
  }
}

void hp_hooktest_start() {
  if (!hp_conf_bool("hook_test", false)) return;
  CloseHandle(CreateThread(nullptr, 0, hooktest_thread, nullptr, 0, nullptr));
}
