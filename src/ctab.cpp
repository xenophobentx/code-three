// A shader's constant table (the CTAB comment in D3D9 bytecode), read safely: used by the render probe and by TAA
// (which finds the clip matrices of each vertex shader by name).
#include <windows.h>
#include "common.h"

// The CTAB comment: header {Size, Creator, Version, Constants, ConstantInfo, Flags, Target}, each constant
// {Name, RegisterSet:16, RegisterIndex:16, RegisterCount:16, Reserved:16, TypeInfo, DefaultValue}, type
// {Class:16, Type:16, Rows:16, Columns:16, Elements:16, StructMembers:16, StructMemberInfo}. Offsets from the header.
std::vector<HpCtabParam> hp_ctab(const unsigned long* bytecode) {
  std::vector<HpCtabParam> out;
  const DWORD* p = (const DWORD*)bytecode + 1;
  for (int guard = 0; guard < 64; ++guard) {
    DWORD t;
    if (!hp_read(p, &t, 4) || (t & 0xFFFF) != 0xFFFE) return out;
    DWORD len = t >> 16;
    DWORD four = 0;
    hp_read(p + 1, &four, 4);
    if (len >= 8 && four == 0x42415443) {  // 'CTAB'
      const uint8_t* b = (const uint8_t*)(p + 2);
      uint32_t size = (len - 1) * 4;
      uint32_t h[7];
      if (!hp_read(b, h, sizeof h)) return out;
      uint32_t n = h[3], info = h[4];
      if (n > 512 || info >= size || info + n * 20 > size) return out;
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t c[5];
        if (!hp_read(b + info + i * 20, c, 20)) return out;
        HpCtabParam q;
        q.set = c[1] & 0xFFFF;
        q.reg = c[1] >> 16;
        q.count = c[2] & 0xFFFF;
        uint32_t name = c[0], type = c[3];
        if (name >= size || type + 12 > size) continue;
        uint16_t ty[6];
        if (!hp_read(b + type, ty, sizeof ty)) continue;
        q.cls = ty[0], q.rows = ty[2], q.cols = ty[3];
        char nm[64] = {};
        for (int k = 0; k < 63 && name + k < size; ++k) {
          if (!hp_read(b + name + k, &nm[k], 1) || !nm[k]) break;
        }
        nm[63] = 0;
        q.name = nm;
        out.push_back(q);
      }
      return out;
    }
    p += 1 + len;
  }
  return out;
}
