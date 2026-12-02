// Shared by every part of the patch: the log, the conf file, the exe check, memory helpers.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// log.cpp: hp-patch.log beside the DLL. Every line gets the ms since the DLL loaded; user folders read <user>.
void hp_log_open(void* self);
void hp_log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
double hp_now_ms();
const std::wstring& hp_dir();  // folder of the DLL, with a trailing backslash

// Double precision for a stretch of arithmetic. Direct3D 9 sets the x87 precision control of the thread that makes
// the device to single (the game does not ask for D3DCREATE_FPU_PRESERVE; DXVK does the same), and this build
// computes doubles with x87: on the render thread every `double` sum and product is then rounded to 24 bits.
// While one of these lives the control is 53 bits; the old word goes back at the end of the scope (or restore()).
// Keep the arithmetic in functions that are not inlined: the compiler does not know that the word matters.
struct HpFpuDouble {
  unsigned short old_word;
  bool set = true;
  HpFpuDouble() {
    __asm__ __volatile__("fnstcw %0" : "=m"(old_word));
    unsigned short w = (unsigned short)((old_word & ~0x0300) | 0x0200);
    __asm__ __volatile__("fldcw %0" : : "m"(w));
  }
  void restore() {
    if (set) __asm__ __volatile__("fldcw %0" : : "m"(old_word));
    set = false;
  }
  ~HpFpuDouble() { restore(); }
  int old_bits() const { return (old_word & 0x0300) == 0 ? 24 : (old_word & 0x0300) == 0x0200 ? 53 : 64; }
};

// conf.cpp: hp.conf beside the DLL, "key = value" lines, # comments. HP_<KEY> in the environment wins (test aid).
void hp_conf_load();
bool hp_conf_present();
std::string hp_conf(const char* key);
bool hp_conf_bool(const char* key, bool def);
int hp_conf_int(const char* key, int def);
bool hp_conf_set(const char* key, const std::string& value);  // in memory and in hp.conf (the menu)

// menu.cpp: the in-game settings menu (F1, or hold the pad's Back for 0.7 s). Drawn last in Present.
void hp_menu_init();                       // DllMain, after the conf: the values the game runs with
void hp_menu_present(void* device);        // in Present, after the aa passes and before the shot
void hp_menu_before_reset(void* device);   // in Reset, before the original
void hp_menu_off();                        // the menu cannot be drawn safely (Reset not wrapped)
// The pad (input.cpp): the real state of pad 0 goes in; true: the menu has the input, the game gets a centred pad.
bool hp_menu_pad(uint16_t buttons, int16_t lx, int16_t ly);
bool hp_menu_eats_input();                 // keyboard and mouse too (DirectInput, input.cpp)
float hp_menu_wash();                      // this frame: what the menu's black wash left of the picture (1 = none)
void hp_menu_panel(float* box);            // this frame: the menu's opaque panel, x0 y0 x1 y1 in 0..1 (zeros: none)
void hp_dinput_created(void* dinput);      // proxy.cpp: wraps the devices' reads (once)

// check.cpp: is the running exe the untouched Steam NFS11.exe (size 18316800, PE timestamp 0x4DC1385A)?
// Nothing that relies on the build's layout may run when this is false.
bool hp_check_exe();
bool hp_exe_known();

// mem.cpp: safe reads, the exe's sections, import slots, code writes.
bool hp_read(const void* addr, void* out, size_t n);
struct HpSection { uintptr_t start, end; };
HpSection hp_text();   // the exe's .text in memory
HpSection hp_image();  // the whole exe image
// The exe's IAT slot for dll!name (by the import names), or nullptr.
void** hp_iat_slot(const char* dll, const char* name);
// Write n bytes over code at addr if the current bytes equal expect (nullptr: no check). Logged. Atomic for n <= 8.
bool hp_code_write(void* addr, const void* bytes, size_t n, const void* expect);
// Is the exe's code decrypted yet (the SteamStub wrapper runs before the game's entry)? Counts call [iat] sites.
bool hp_text_ready();
int hp_text_hits();  // the count behind hp_text_ready (-1 no .text, -2 not readable)
// Set by the first call into the patch from the game's own code (Direct3DCreate9, DirectInput8Create): the wrapper
// has finished and the exe's code is decrypted.
extern volatile long hp_game_code_ran;
int hp_text_differs_from_disk();  // 1 the code in memory differs from the file (decrypted), 0 same, -1 unknown

// crash.cpp: logs faults (module + offset).
void hp_crash_start();

// hooks.cpp: the hook_test tolerance test (a counting detour on the exe's QueryPerformanceCounter call sites).
void hp_hooktest_start();

// input.cpp: XInput import hook (pad presses from the test aids or the patch itself).
void hp_input_start();
void hp_pad_press(uint32_t buttons, int ms);  // XINPUT_GAMEPAD_* bits (+ the HP_PAD_* pseudo bits), held for ms
constexpr uint32_t HP_PAD_RT = 0x10000, HP_PAD_LT = 0x20000;            // trigger fully pressed
constexpr uint32_t HP_PAD_LS_RIGHT = 0x40000, HP_PAD_LS_LEFT = 0x80000;  // left stick to one side
constexpr uint32_t HP_PAD_RS_RIGHT = 0x100000, HP_PAD_RS_LEFT = 0x200000;
// The game's last real XInput buttons (pad 0) and the frames seen.
uint16_t hp_pad_real();
void hp_pad_right_stick(int* x, int* y);   // pad 0's right stick as last read (-32768 .. 32767), for the TAA frame log
void hp_pad_right_deadzone(float share);   // test aid `rsdead`: the right stick reads centred below this share (0 off)

// d3d.cpp: Direct3DCreate9 import hook -> CreateDevice -> Present/EndScene (shots, frame times).
void hp_d3d_start();
void hp_shot_request(const char* name);  // the next presented frame saved as hp-<name>.bmp beside the DLL
void hp_present_hold(bool on, int max_ms = 5000);  // frames rendered but not shown (the last picture stays)

// smaa.cpp: conf `aa = off | smaa`. SMAA 1x on back buffer 0 at the scene/UI split, else in the Present wrap
// (device pointers as void*).
bool hp_smaa_init();                     // reads the conf; true: aa = smaa on the known exe (Reset gets wrapped)
void hp_smaa_device(void* device);       // after CreateDevice: compiles the shaders
void hp_smaa_split(void* device);        // right after the game's final composite draw (rhooks.cpp)
void hp_smaa_present(void* device);      // in Present, before the original (only if the split was not seen)
void hp_smaa_before_reset(void* device); // in Reset, before the original: default-pool objects released
void hp_smaa_set(const char* key, const char* value);  // smaa_preset / smaa_edges, live (shaders compiled again)
bool hp_smaa_running();
void hp_smaa_set_active(bool on);     // the menu: SMAA on or off while the game runs

// rhooks.cpp: device vtable wraps for the aa passes (installed only with aa != off).
// After CreateDevice (after the render probe's wraps: ours chain to them). taa: the draws also go to hp_taa_draw.
bool hp_rhooks_device(void* device, bool taa);
// The final composite's MotionBlurAmounts at its last draw (4 floats); false: none drawn yet, or one without blur.
bool hp_rhooks_blur_amounts(float* out);
void hp_aa_own(bool on);  // around the patch's own passes: the wraps pass them on, the probe is muted
extern volatile long hp_aa_own_flag;

// taa.cpp: conf `aa = taa` (taa_sharpen, taa_lod_bias, taa_jitter, taa_reject, taa_luma, taa_mask, taa_post_depth,
// taa_debug). Device pointers as void*.
// Test aid `taa KEY VALUE`: debug, sharpen, lod, jitter, blend, reject, luma, mask, pdepth, reproj, log (frames).
void hp_taa_set(const char* key, float v);
bool hp_taa_init();                       // reads the conf; true: aa = taa on the known exe (Reset gets wrapped)
bool hp_taa_running();
void hp_taa_set_active(bool on);      // the menu: TAA on or off from the next Present
void hp_taa_device(void* device);          // after CreateDevice: shaders, its own wraps
void hp_taa_draw(void* device, bool resolve_point);  // rhooks.cpp, before each game draw
void hp_taa_composite(void* device, bool before);    // rhooks.cpp, around the final composite draw (taa_post_depth)
void hp_taa_present(void* device);         // in Present, before the original: end of the frame, next jitter
void hp_taa_before_reset(void* device);    // in Reset, before the original

// hdr.cpp: conf hdr (HDR10 output through DXVK's swap chain extension), hdr_ready, hdr_peak, hdr_paper_white, hdr_hud,
// hdr_highlights, hdr_shadows, hdr_frame_limit, hdr_trust. Device pointers as void*.
bool hp_hdr_init();                              // reads the conf; true: the 10-bit back buffer is asked for
unsigned hp_hdr_backbuffer_format(void* d3d);    // the format for CreateDevice / Reset (0: the game's own)
void hp_hdr_device(void* device, unsigned format);  // after CreateDevice and Reset: the format the device got
void hp_hdr_before_reset(void* device);
void hp_hdr_split(void* device);                 // rhooks.cpp, after the composite draw (after SMAA)
void hp_hdr_present(void* device);               // Present, after the menu, before the shot
void hp_hdr_set(const char* key, const char* value);  // the menu, live
bool hp_hdr_ready();                             // the 10-bit back buffer was asked for: the HDR row is live
bool hp_hdr_active();                            // the output is HDR now
int hp_hdr_offered();                            // -1 not asked yet, 0 the display offers no HDR10, 1 it does
void hp_hdr_levels(float* peak, float* paper, float* hud);  // in nits, as used now
float hp_hdr_paper_default();
void hp_hdr_calibrating(bool on);                // the menu's calibration screen is up: the patterns are drawn
void hp_hdr_readback();                          // test aid: the next encoded frame read back and logged

// aniso.cpp: conf anisotropy (1 | 2 | 4 | 8 | 16, default 16): the game's linear texture filtering made anisotropic.
void hp_aniso_init();
void hp_aniso_device(void* device);  // after CreateDevice, before the aa wraps (they chain to it)
void hp_aniso_set(int level);        // the menu, live

// lod.cpp: conf lod_distance (1 .. 3, default 1): cars' and the world's LOD switch and cull distances times N.
void hp_lod_init();
void hp_lod_start();          // after CreateDevice (the game's code runs)
void hp_lod_set(float n);     // the menu, live: detail (LOD switches, cars)
void hp_draw_set(float d);    // the menu, live: draw distance (world cull range, groundcover)

// sound.cpp: the game's mixer buses. conf engine_volume (dB, 0 .. 12, default 0): the player's car bus louder;
// mix_world / mix_dominant / mix_rivals / mix_surfaces / mix_skids (dB, -24 .. 12, default 0): one bus each.
void hp_sound_init();
void hp_sound_tick();         // Present
void hp_sound_set(float db);  // the menu, live
void hp_sound_set_headroom(float db);
bool hp_sound_mix(const char* key, float db);  // the menu, live; false: not a mix_* key
void hp_sound_dump();          // test aid: log every bus's volume and compressor values at the next tick
void hp_sound_frame();         // Present, every frame

// fx.cpp: conf motion_blur (true = the game's setting), vignette (0 .. 1, default 1), depth_of_field (true).
void hp_fx_init();
void hp_fx_tick();                                   // Present
void hp_fx_set(const char* key, const char* value);  // the menu, live
float hp_fx_vignette();                              // rhooks.cpp, the composite draw
bool hp_fx_dof();

// fps.cpp: conf fps (60 | 75 | 90 | 120, default 60; experimental): the game's fixed tick rate, read at start.
void hp_fps_init();
void hp_fps_apply();  // hk_create, before the original
unsigned hp_fps_refresh();  // CreateDevice / Reset: the full-screen refresh to ask for (0: the game's)
void hp_fps_present();      // Present: the check once the game object exists, the speed telemetry
bool hp_fps_vsync();             // Present: false = present at once (D3DPRESENT_FORCEIMMEDIATE)
void hp_fps_vsync_set(bool on);  // the menu, live
int hp_fps_uneven();        // the frames a second shown while frames cover different numbers of ticks, else 0

// ctab.cpp: a shader's constant table (CTAB comment in the bytecode).
struct HpCtabParam {
  std::string name;
  int set, reg, count, cls, rows, cols;  // set 0 bool, 1 int, 2 float, 3 sampler; cls 2 matrix rows, 3 columns
};
std::vector<HpCtabParam> hp_ctab(const unsigned long* bytecode);

// rprobe.cpp: conf render_probe (test aid for TAA): RT/depth textures and a shader catalog; `rprobe N` traces N frames.
void hp_rprobe_device(void* device);   // after CreateDevice
void hp_rprobe_present(void* device);  // in Present, before the patch's own passes
void hp_rprobe_mute(bool on);          // around the patch's own passes
void hp_rprobe_frames(int n);

// hsm.cpp: hsm_trace test aid (the front-end state machine's behaviours, logged as they start).
void hp_hsm_start();
// test aid `finish NAME EXIT`: the next update of that behaviour stores the 8-byte exit key read at EXIT into its
// +0x30 (what its own update does when it ends) and reports done
void hp_hsm_finish(const char* name, uint32_t exit_key_at);

// audio.cpp: conf `audio_log` (DirectSound probe) and `audio_channels` (limit the primary buffer's channels).
void hp_audio_start();    // DllMain: hooks the DirectSoundCreate import when a key is set (known exe only)
void hp_audio_recheck();  // when the game's code runs: hooks again if the slot was rewritten

// testaid.cpp: commands from hp-keys.txt beside the DLL (conf test_aids = true).
void hp_testaid_start();
