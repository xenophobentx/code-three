// dinput8.dll proxy: forwards the DirectInput8 exports to the system DLL, opens the log, runs the build check and
// starts the parts of the patch.
#include <windows.h>
#include <string>
#include "common.h"

#ifndef HP_RELEASE
#define HP_RELEASE "dev"
#endif
#ifndef HP_COMMIT
#define HP_COMMIT "unknown"
#endif

void hp_input_recheck();
void hp_d3d_recheck();

static HMODULE g_real = nullptr;

static HMODULE Real() {
  if (!g_real) {
    char dir[MAX_PATH];
    UINT n = GetSystemDirectoryA(dir, MAX_PATH);
    if (n == 0 || n > MAX_PATH - 16) return nullptr;
    lstrcatA(dir, "\\dinput8.dll");
    g_real = LoadLibraryA(dir);
  }
  return g_real;
}

template <typename F>
static F Fn(const char* name) {
  HMODULE m = Real();
  return m ? reinterpret_cast<F>(GetProcAddress(m, name)) : nullptr;
}

extern "C" {
HRESULT WINAPI hp_DirectInput8Create(HINSTANCE h, DWORD v, REFIID riid, LPVOID* out, LPUNKNOWN outer) {
  using F = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
  static F f = Fn<F>("DirectInput8Create");
  static bool once = false;
  if (!once) {
    once = true;
    hp_game_code_ran = 1;
    hp_log("[dinput] DirectInput8Create first call");
  }
  HRESULT hr = f ? f(h, v, riid, out, outer) : E_FAIL;
  if (SUCCEEDED(hr) && out && *out && !outer) hp_dinput_created(*out);  // the menu keeps keys from the game
  return hr;
}
HRESULT WINAPI hp_DllCanUnloadNow() {
  using F = HRESULT(WINAPI*)();
  static F f = Fn<F>("DllCanUnloadNow");
  return f ? f() : S_FALSE;
}
HRESULT WINAPI hp_DllGetClassObject(REFCLSID c, REFIID i, LPVOID* o) {
  using F = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
  static F f = Fn<F>("DllGetClassObject");
  return f ? f(c, i, o) : E_FAIL;
}
HRESULT WINAPI hp_DllRegisterServer() {
  using F = HRESULT(WINAPI*)();
  static F f = Fn<F>("DllRegisterServer");
  return f ? f() : E_FAIL;
}
HRESULT WINAPI hp_DllUnregisterServer() {
  using F = HRESULT(WINAPI*)();
  static F f = Fn<F>("DllUnregisterServer");
  return f ? f() : E_FAIL;
}
}

// Waits until the wrapper has decrypted the exe's code, then starts the parts that read or change code.
static DWORD WINAPI start_thread(void*) {
  double t0 = hp_now_ms();
  HpSection t = hp_text();
  hp_log("[start] .text %08x-%08x, differs from the file on disk: %d", (unsigned)t.start, (unsigned)t.end,
         hp_text_differs_from_disk());
  while (!hp_game_code_ran) {
    if (hp_now_ms() - t0 > 120000) {
      hp_log("[start] the game's code did not call in within 120 s: code parts off");
      return 0;
    }
    Sleep(5);
  }
  hp_log("[start] game code running after %.0f ms; .text differs from the file on disk: %d", hp_now_ms() - t0,
         hp_text_differs_from_disk());
  hp_input_recheck();
  hp_d3d_recheck();
  hp_audio_recheck();
  hp_hooktest_start();
  hp_hsm_start();
  hp_testaid_start();
  return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(inst);
    hp_log_open(inst);
    hp_crash_start();
    hp_conf_load();
    hp_log("[start] Code Three %s (%s), conf %s, pid %lu", HP_RELEASE, HP_COMMIT,
           hp_conf_present() ? "hp.conf" : "none", (unsigned long)GetCurrentProcessId());
    hp_check_exe();  // logs whether this is the tested Steam exe; the patch runs either way
    hp_menu_init();
    hp_d3d_start();
    hp_input_start();
    hp_audio_start();
    CloseHandle(CreateThread(nullptr, 0, start_thread, nullptr, 0, nullptr));
  }
  return TRUE;
}
