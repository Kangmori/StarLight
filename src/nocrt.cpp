#include <intrin.h>
#include <stddef.h>

extern "C" int _fltused = 0;

extern "C" {
void* __cdecl memset(void* dst, int val, size_t count);
void* __cdecl memcpy(void* dst, const void* src, size_t count);
void* __cdecl memmove(void* dst, const void* src, size_t count);
int __cdecl memcmp(const void* a, const void* b, size_t count);
}

#pragma function(memset, memcpy, memmove, memcmp)

extern "C" void* __cdecl memset(void* dst, int val, size_t count) {
  __stosb(static_cast<unsigned char*>(dst), static_cast<unsigned char>(val), count);
  return dst;
}

extern "C" void* __cdecl memcpy(void* dst, const void* src, size_t count) {
  __movsb(static_cast<unsigned char*>(dst), static_cast<const unsigned char*>(src), count);
  return dst;
}

extern "C" void* __cdecl memmove(void* dst, const void* src, size_t count) {
  unsigned char* d = static_cast<unsigned char*>(dst);
  const unsigned char* s = static_cast<const unsigned char*>(src);
  if (d == s || count == 0) {
    return dst;
  }
  if (d < s || d >= s + count) {
    __movsb(d, s, count);
  } else {
    while (count > 0) {
      --count;
      d[count] = s[count];
    }
  }
  return dst;
}

extern "C" int __cdecl memcmp(const void* a, const void* b, size_t count) {
  const unsigned char* pa = static_cast<const unsigned char*>(a);
  const unsigned char* pb = static_cast<const unsigned char*>(b);
  for (size_t i = 0; i < count; ++i) {
    if (pa[i] != pb[i]) {
      return static_cast<int>(pa[i]) - static_cast<int>(pb[i]);
    }
  }
  return 0;
}
