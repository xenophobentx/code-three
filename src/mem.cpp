// Memory helpers: safe reads, the exe's sections and import slots, logged code writes.
#include <windows.h>
#include <cstring>
#include "common.h"

bool hp_read(const void* addr, void* out, size_t n) {
  SIZE_T got = 0;
  return ReadProcessMemory(GetCurrentProcess(), addr, out, n, &got) && got == n;
}

static const IMAGE_NT_HEADERS32* nt_of(uintptr_t base) {
  const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
  return (const IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
}

HpSection hp_image() {
  uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
  return {base, base + nt_of(base)->OptionalHeader.SizeOfImage};
}

HpSection hp_text() {
  uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
  const IMAGE_NT_HEADERS32* nt = nt_of(base);
  const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
  for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    if (!memcmp(s[i].Name, ".text", 6)) return {base + s[i].VirtualAddress, base + s[i].VirtualAddress + s[i].Misc.VirtualSize};
  return {0, 0};
}

void** hp_iat_slot(const char* dll, const char* name) {
  uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
  const IMAGE_NT_HEADERS32* nt = nt_of(base);
  const IMAGE_DATA_DIRECTORY& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dd.VirtualAddress) return nullptr;
  HMODULE m = GetModuleHandleA(dll);
  void* target = m ? (void*)GetProcAddress(m, name) : nullptr;
  for (const IMAGE_IMPORT_DESCRIPTOR* d = (const IMAGE_IMPORT_DESCRIPTOR*)(base + dd.VirtualAddress); d->Name; ++d) {
    if (lstrcmpiA((const char*)(base + d->Name), dll)) continue;
    void** slots = (void**)(base + d->FirstThunk);
    if (d->OriginalFirstThunk) {  // by the import names
      const IMAGE_THUNK_DATA32* names = (const IMAGE_THUNK_DATA32*)(base + d->OriginalFirstThunk);
      for (int i = 0; names[i].u1.AddressOfData; ++i) {
        if (IMAGE_SNAP_BY_ORDINAL32(names[i].u1.Ordinal)) continue;
        const IMAGE_IMPORT_BY_NAME* ibn = (const IMAGE_IMPORT_BY_NAME*)(base + names[i].u1.AddressOfData);
        if (!strcmp((const char*)ibn->Name, name)) return &slots[i];
      }
    }
    // by ordinal or without names: the slot that holds the resolved address
    for (int i = 0; target && slots[i]; ++i)
      if (slots[i] == target) return &slots[i];
  }
  return nullptr;
}

bool hp_code_write(void* addr, const void* bytes, size_t n, const void* expect) {
  if (n == 0 || n > 8) return false;
  uint8_t cur[8];
  if (!hp_read(addr, cur, 8)) return false;
  if (expect && memcmp(cur, expect, n)) {
    hp_log("[code] %p: bytes differ from the expected ones, not written", addr);
    return false;
  }
  DWORD old;
  if (!VirtualProtect(addr, 8, PAGE_EXECUTE_READWRITE, &old)) {
    hp_log("[code] %p: VirtualProtect failed (%lu)", addr, GetLastError());
    return false;
  }
  uint8_t nw[8];
  memcpy(nw, cur, 8);
  memcpy(nw, bytes, n);
  long long o, w;
  memcpy(&o, cur, 8);
  memcpy(&w, nw, 8);
  long long got = InterlockedCompareExchange64((volatile long long*)addr, w, o);
  DWORD tmp;
  VirtualProtect(addr, 8, old, &tmp);
  FlushInstructionCache(GetCurrentProcess(), addr, 8);
  if (got != o) {
    hp_log("[code] %p: changed while writing, not written", addr);
    return false;
  }
  return true;
}

// The SteamStub wrapper decrypts .text before the game's entry. Decrypted code has thousands of "call [imm32]"
// (FF 15) into the image; encrypted bytes have almost none.
volatile long hp_game_code_ran = 0;

// Does the exe's code in memory differ from the file's bytes on disk (the wrapper decrypted it)? 1 differs,
// 0 same, -1 cannot tell. Reads 4 KB at the start of .text from both; nothing is written.
int hp_text_differs_from_disk() {
  wchar_t path[MAX_PATH];
  if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return -1;
  uintptr_t base = (uintptr_t)GetModuleHandleW(nullptr);
  const IMAGE_NT_HEADERS32* nt = nt_of(base);
  const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
  for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
    if (memcmp(s[i].Name, ".text", 6)) continue;
    uint8_t disk[4096], mem[4096];
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return -1;
    DWORD got = 0;
    SetFilePointer(f, (LONG)s[i].PointerToRawData, nullptr, FILE_BEGIN);
    ReadFile(f, disk, sizeof disk, &got, nullptr);
    CloseHandle(f);
    if (got != sizeof disk || !hp_read((void*)(base + s[i].VirtualAddress), mem, sizeof mem)) return -1;
    return memcmp(disk, mem, sizeof mem) ? 1 : 0;
  }
  return -1;
}

int hp_text_hits() {
  HpSection t = hp_text(), img = hp_image();
  if (!t.start) return -1;
  static uint8_t buf[0x10000];
  int hits = 0;
  for (uintptr_t p = t.start; p < t.end && p < t.start + 0x200000; p += sizeof buf - 8) {
    size_t n = t.end - p < sizeof buf ? t.end - p : sizeof buf;
    if (!hp_read((void*)p, buf, n)) return -2;
    for (size_t i = 0; i + 6 <= n; ++i) {
      if (buf[i] != 0xFF || buf[i + 1] != 0x15) continue;
      uint32_t a;
      memcpy(&a, buf + i + 2, 4);
      if (a >= img.start && a < img.end) ++hits;
    }
  }
  return hits;
}

bool hp_text_ready() { return hp_text_hits() >= 500; }
