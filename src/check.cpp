// The exe report: the patch was tested with the Steam NFS11.exe (size and PE timestamp below). The size comes from
// the file's attributes and the PE timestamp from the file's own header on disk (first 4 KB, read only); the
// in-memory header's timestamp is logged beside it. Any exe runs the patch (owner's decision, 2026-12-02); the log
// line says whether it is the tested one, for bug reports. The code writes still compare the bytes they replace.
#include <windows.h>
#include "common.h"

static const ULONGLONG kExeSize = 18316800;
static const DWORD kExeStamp = 0x4DC1385A;
static bool g_known = true;  // the patch runs on any exe; whether it is the tested one only goes into the log

bool hp_exe_known() { return g_known; }

static DWORD stamp_of(const unsigned char* base, size_t avail) {
  if (avail < 0x40) return 0;
  const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || (size_t)dos->e_lfanew + 24 > avail) return 0;
  const IMAGE_NT_HEADERS32* nt = (const IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
  return nt->FileHeader.TimeDateStamp;
}

bool hp_check_exe() {
  wchar_t path[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    hp_log("[check] cannot read the exe path: patch off");
    return false;
  }
  const wchar_t* name = wcsrchr(path, L'\\');
  name = name ? name + 1 : path;
  WIN32_FILE_ATTRIBUTE_DATA fa;
  ULONGLONG size = 0;
  if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) size = ((ULONGLONG)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
  unsigned char head[4096];
  DWORD got = 0;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f != INVALID_HANDLE_VALUE) {
    ReadFile(f, head, sizeof head, &got, nullptr);
    CloseHandle(f);
  }
  DWORD disk_stamp = stamp_of(head, got);
  unsigned char mem[4096];
  DWORD mem_stamp = hp_read(GetModuleHandleW(nullptr), mem, sizeof mem) ? stamp_of(mem, sizeof mem) : 0;
  const bool tested = size == kExeSize && disk_stamp == kExeStamp;
  hp_log("[check] exe %ls size %llu stamp 0x%08lX (in memory 0x%08lX) base %p: %s", name, size,
         (unsigned long)disk_stamp, (unsigned long)mem_stamp, (void*)GetModuleHandleW(nullptr),
         tested ? "the tested Steam build" : "not the tested Steam build; the patch runs anyway");
  return g_known;
}
