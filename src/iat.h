// Write a pointer into a read-only table (an import slot or a vtable slot): a data write, logged by the caller.
#pragma once
#include <windows.h>

inline bool hp_ptr_write(void** slot, void* value, void** old_out) {
  DWORD prot;
  if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot)) return false;
  void* old = InterlockedExchangePointer(slot, value);
  DWORD tmp;
  VirtualProtect(slot, sizeof(void*), prot, &tmp);
  if (old_out) *old_out = old;
  return true;
}
