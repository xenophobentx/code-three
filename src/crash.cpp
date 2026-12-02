// Logs faults with module + offset (first 40 of each kind; first-chance, so handled ones are logged too).
#include <windows.h>
#include <psapi.h>
#include "common.h"

static volatile LONG g_count = 0;

static void where(void* addr, char* out, size_t n) {
  HMODULE m = nullptr;
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         (LPCSTR)addr, &m) && m) {
    char path[MAX_PATH];
    GetModuleFileNameA(m, path, MAX_PATH);
    const char* nm = strrchr(path, '\\');
    snprintf(out, n, "%s+0x%lx", nm ? nm + 1 : path, (unsigned long)((uintptr_t)addr - (uintptr_t)m));
  } else {
    snprintf(out, n, "%p", addr);
  }
}

static LONG CALLBACK handler(EXCEPTION_POINTERS* ep) {
  DWORD code = ep->ExceptionRecord->ExceptionCode;
  if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION &&
      code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409)
    return EXCEPTION_CONTINUE_SEARCH;
  if (InterlockedIncrement(&g_count) > 40) return EXCEPTION_CONTINUE_SEARCH;
  char at[300];
  where(ep->ExceptionRecord->ExceptionAddress, at, sizeof at);
  CONTEXT* c = ep->ContextRecord;
  hp_log("[crash] exception 0x%08lX at %s (thread %lu) info %p %p eax %08lX ecx %08lX edx %08lX esp %08lX",
         code, at, GetCurrentThreadId(), (void*)ep->ExceptionRecord->ExceptionInformation[0],
         (void*)ep->ExceptionRecord->ExceptionInformation[1], c->Eax, c->Ecx, c->Edx, c->Esp);
  return EXCEPTION_CONTINUE_SEARCH;
}

void hp_crash_start() { AddVectoredExceptionHandler(0, handler); }
