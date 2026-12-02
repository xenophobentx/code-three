// hp-patch.log beside the DLL: one line per event, ms since the DLL loaded, user folders redacted. A new log at each
// start; the previous one is kept as hp-patch.prev.log.
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include "common.h"

static HANDLE g_file = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_lock;
static LARGE_INTEGER g_t0, g_freq;
static std::wstring g_dir;

const std::wstring& hp_dir() { return g_dir; }

// On the render thread the x87 precision control is single (HpFpuDouble, common.h): without the 53 bits here the
// time would be rounded to 24 bits, 0.016 ms after three minutes and 0.25 ms after an hour.
__attribute__((noinline)) static double ms_of(long long ticks, long long freq) {
  return (double)ticks * 1000.0 / (double)freq;
}

double hp_now_ms() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  HpFpuDouble fpu;
  return ms_of(t.QuadPart - g_t0.QuadPart, g_freq.QuadPart);
}

// The folder name after \Users\ or /home/ (any case) becomes <user>.
static void redact(std::string& s) {
  const char* keys[] = {"\\users\\", "/users/", "/home/", "\\home\\"};
  for (const char* k : keys) {
    size_t kl = strlen(k), pos = 0;
    for (;;) {
      std::string low = s;
      for (char& c : low) c = (char)tolower((unsigned char)c);
      size_t i = low.find(k, pos);
      if (i == std::string::npos) break;
      size_t a = i + kl, b = a;
      while (b < s.size() && s[b] != '\\' && s[b] != '/' && s[b] != '"' && s[b] != ' ') ++b;
      if (b > a && s.compare(a, b - a, "<user>") != 0) s.replace(a, b - a, "<user>");
      pos = a + 1;
    }
  }
}

void hp_log_open(void* self) {
  QueryPerformanceFrequency(&g_freq);
  QueryPerformanceCounter(&g_t0);
  InitializeCriticalSection(&g_lock);
  wchar_t path[MAX_PATH];
  DWORD n = GetModuleFileNameW((HMODULE)self, path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return;
  g_dir = path;
  g_dir.erase(g_dir.find_last_of(L"\\/") + 1);
  std::wstring log = g_dir + L"hp-patch.log";
  // A new log at each start; the one before is kept as hp-patch.prev.log. Not when the log was written in the last
  // 30 s: the game can start a second process right after the first, and both load the DLL (two [start] lines a
  // second apart), so that one appends instead of moving the first one's lines away.
  WIN32_FILE_ATTRIBUTE_DATA fa;
  if (GetFileAttributesExW(log.c_str(), GetFileExInfoStandard, &fa)) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const ULONGLONG t = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
    const ULONGLONG w = ((ULONGLONG)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime;
    if (t > w && t - w > 30ULL * 10000000ULL)
      MoveFileExW(log.c_str(), (g_dir + L"hp-patch.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
  }
  g_file = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

void hp_log(const char* fmt, ...) {
  if (g_file == INVALID_HANDLE_VALUE) return;
  char body[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(body, sizeof body, fmt, ap);
  va_end(ap);
  char head[48];
  snprintf(head, sizeof head, "%10.1f ", hp_now_ms());
  std::string line = std::string(head) + body;
  redact(line);
  line += "\r\n";
  EnterCriticalSection(&g_lock);
  DWORD w;
  WriteFile(g_file, line.data(), (DWORD)line.size(), &w, nullptr);
  LeaveCriticalSection(&g_lock);
}
