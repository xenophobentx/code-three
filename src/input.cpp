// XInput import hook: the exe's XInputGetState slot goes through us, so the patch (and the test aids) can press
// pad buttons for a short time. Nothing is changed while no press is pending (and the test aid `rsdead`, a dead
// zone for the right stick, is off). Pad 0's right stick is kept as read, for TAA's frame log.
#include <windows.h>
#include <xinput.h>
#include "common.h"
#include "iat.h"

using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
static GetStateFn g_real = nullptr;
static void** g_slot = nullptr;
static volatile LONG g_press = 0;           // buttons to add
static volatile LONG g_until_ms = 0;        // while hp_now_ms() < this
static volatile LONG g_packet = 0;
static volatile LONG g_real_buttons = 0;
static volatile LONG g_real_rs = 0;         // pad 0's right stick as read (x low word, y high word)
static volatile LONG g_rs_dead = 0;         // test aid: right stick dead zone, in stick units (0 off)

uint16_t hp_pad_real() { return (uint16_t)g_real_buttons; }

void hp_pad_right_stick(int* x, int* y) {
  const LONG v = g_real_rs;
  *x = (int16_t)(v & 0xFFFF);
  *y = (int16_t)((v >> 16) & 0xFFFF);
}

void hp_pad_right_deadzone(float share) {
  if (share < 0) share = 0;
  if (share > 0.9f) share = 0.9f;
  InterlockedExchange(&g_rs_dead, (LONG)(share * 32767.0f));
  hp_log("[pad] right stick dead zone %.1f %% (test aid; 0 = the game's own only)", share * 100.0f);
}

void hp_pad_press(uint32_t buttons, int ms) {
  InterlockedExchange(&g_press, buttons);
  InterlockedExchange(&g_until_ms, (LONG)hp_now_ms() + ms);
  hp_log("[pad] press 0x%04X for %d ms", buttons, ms);
}

static DWORD WINAPI hk_get_state(DWORD user, XINPUT_STATE* st) {
  DWORD r = g_real ? g_real(user, st) : ERROR_DEVICE_NOT_CONNECTED;
  if (user == 0 && r == ERROR_SUCCESS && st) {
    g_real_buttons = st->Gamepad.wButtons;
    g_real_rs = (LONG)((uint16_t)st->Gamepad.sThumbRX | ((uint32_t)(uint16_t)st->Gamepad.sThumbRY << 16));
    // Test aid `rsdead`: a right stick that rests a little off centre reads centred (the camera's free look).
    const LONG dead = g_rs_dead;
    if (dead > 0) {
      const double x = st->Gamepad.sThumbRX, y = st->Gamepad.sThumbRY;
      if (x * x + y * y < (double)dead * dead) st->Gamepad.sThumbRX = st->Gamepad.sThumbRY = 0;
    }
  }
  LONG press = g_press;
  if (user == 0 && press && st) {
    if (hp_now_ms() < (double)g_until_ms) {
      if (r != ERROR_SUCCESS) {
        ZeroMemory(st, sizeof *st);
        r = ERROR_SUCCESS;
      }
      st->Gamepad.wButtons |= (WORD)press;
      // Pseudo buttons above the 16 real ones (test aids): triggers full, sticks to one side.
      if (press & HP_PAD_RT) st->Gamepad.bRightTrigger = 255;
      if (press & HP_PAD_LT) st->Gamepad.bLeftTrigger = 255;
      if (press & HP_PAD_LS_RIGHT) st->Gamepad.sThumbLX = 32767;
      if (press & HP_PAD_LS_LEFT) st->Gamepad.sThumbLX = -32768;
      if (press & HP_PAD_RS_RIGHT) st->Gamepad.sThumbRX = 32767;
      if (press & HP_PAD_RS_LEFT) st->Gamepad.sThumbRX = -32768;
      st->dwPacketNumber += 0x10000 + (DWORD)InterlockedIncrement(&g_packet);
    } else {
      InterlockedExchange(&g_press, 0);
    }
  }
  // The settings menu: pad 0 drives it (test-aid presses included); while it has the input every pad reads centred.
  bool eat = user == 0 && r == ERROR_SUCCESS && st
                 ? hp_menu_pad(st->Gamepad.wButtons, st->Gamepad.sThumbLX, st->Gamepad.sThumbLY)
                 : hp_menu_eats_input();
  if (eat && r == ERROR_SUCCESS && st) ZeroMemory(&st->Gamepad, sizeof st->Gamepad);
  return r;
}

static bool install() {
  void** slot = hp_iat_slot("XINPUT1_3.dll", "XInputGetState");
  if (!slot) {
    hp_log("[pad] no XInputGetState import");
    return false;
  }
  if (*slot == (void*)hk_get_state) return true;
  void* old;
  if (!hp_ptr_write(slot, (void*)hk_get_state, &old)) return false;
  g_real = (GetStateFn)old;
  g_slot = slot;
  hp_log("[pad] XInputGetState import slot %p hooked", (void*)slot);
  return true;
}

void hp_input_start() { install(); }

// DirectInput (the game's keyboard and mouse): IDirectInput8::CreateDevice (slot 3) is wrapped, and in the first
// device it makes, GetDeviceState (slot 9) and GetDeviceData (slot 10). Every device of dinput8 shares that vtable.
// While the settings menu has the input, the game reads nothing pressed and no buffered events (they are drained).
using DiCreateDeviceFn = HRESULT(WINAPI*)(void*, REFGUID, void**, void*);
using DiGetStateFn = HRESULT(WINAPI*)(void*, DWORD, void*);
using DiGetDataFn = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD*, DWORD);
static DiCreateDeviceFn g_di_create_device = nullptr;
static DiGetStateFn g_di_get_state = nullptr;
static DiGetDataFn g_di_get_data = nullptr;

static HRESULT WINAPI hk_di_get_state(void* dev, DWORD size, void* data) {
  HRESULT hr = g_di_get_state(dev, size, data);
  if (SUCCEEDED(hr) && data && hp_menu_eats_input()) {
    ZeroMemory(data, size);
    // A joystick's POV hats read centred as 0xFFFFFFFF, not 0 (DIJOYSTATE / DIJOYSTATE2 sizes).
    if (size == 80 || size == 272) memset((char*)data + 32, 0xFF, 16);
  }
  return hr;
}

static HRESULT WINAPI hk_di_get_data(void* dev, DWORD objsize, void* data, DWORD* inout, DWORD flags) {
  HRESULT hr = g_di_get_data(dev, objsize, data, inout, flags);
  if (SUCCEEDED(hr) && inout && hp_menu_eats_input()) *inout = 0;
  return hr;
}

static HRESULT WINAPI hk_di_create_device(void* di, REFGUID guid, void** out, void* outer) {
  HRESULT hr = g_di_create_device(di, guid, out, outer);
  if (SUCCEEDED(hr) && out && *out && !g_di_get_state) {
    void** vt = *(void***)*out;
    void* old;
    if (hp_ptr_write(&vt[9], (void*)hk_di_get_state, &old)) g_di_get_state = (DiGetStateFn)old;
    if (hp_ptr_write(&vt[10], (void*)hk_di_get_data, &old)) g_di_get_data = (DiGetDataFn)old;
    hp_log("[dinput] device reads wrapped (vtable %p)", (void*)vt);
  }
  return hr;
}

void hp_dinput_created(void* dinput) {
  if (!dinput || g_di_create_device || !hp_exe_known()) return;
  void** vt = *(void***)dinput;
  void* old;
  if (hp_ptr_write(&vt[3], (void*)hk_di_create_device, &old)) {
    g_di_create_device = (DiCreateDeviceFn)old;
    hp_log("[dinput] CreateDevice wrapped");
  }
}

// After the wrapper ran: the slot must still be ours.
void hp_input_recheck() {
  if (g_slot && *g_slot != (void*)hk_get_state) {
    hp_log("[pad] import slot was rewritten after start; hooking again");
    install();
  }
}
