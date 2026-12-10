// What this x86-64 processor offers beyond SSE2, found once, and the scans that use it. The JIT asks x64_features()
// which instructions it may emit; the string code asks x64_find_byte() for the next place a byte occurs.
//
// A feature counts only when the processor has it and the operating system saves its registers (OSXSAVE and XCR0,
// for the AVX state), as on Windows and Linux. On macOS an x86-64 process under Rosetta is told AVX2 is there only with
// ROSETTA_ADVERTISE_AVX=1, and Rosetta reports no OSXSAVE then: there the processor's word is taken.
// VEX_ISA=sse2 turns everything past SSE2 off, to compare.
#if defined(__x86_64__) || defined(_M_X64)
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

enum { X64_AVX2 = 1, X64_BMI2 = 2, X64_LZCNT = 4, X64_POPCNT = 8 };

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
  __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static bool translated(void) {
#if defined(__APPLE__)
  int t = 0;
  size_t n = sizeof t;
  return sysctlbyname("sysctl.proc_translated", &t, &n, NULL, 0) == 0 && t == 1;
#else
  return false;
#endif
}

unsigned x64_features(void) {
  static int known = -1;
  if (known >= 0) return (unsigned)known;
  unsigned f = 0;
  const char *isa = getenv("VEX_ISA");
  if (!(isa && !strcmp(isa, "sse2"))) {
    uint32_t r[4];
    cpuid(0, 0, r);
    uint32_t top = r[0];
    cpuid(1, 0, r);
    bool osxsave = r[2] >> 27 & 1, avx = r[2] >> 28 & 1;
    if (r[2] >> 23 & 1) f |= X64_POPCNT;
    bool ymm = false;
    if (osxsave) {
      uint32_t lo, hi;
      __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
      ymm = (lo & 6) == 6;                       // the OS saves xmm and ymm
    } else {
      ymm = avx && translated();
    }
    if (top >= 7) {
      cpuid(7, 0, r);
      if (avx && ymm && (r[1] >> 5 & 1)) f |= X64_AVX2;
      if (r[1] >> 8 & 1) f |= X64_BMI2;
    }
    cpuid(0x80000001u, 0, r);
    if (r[2] >> 5 & 1) f |= X64_LZCNT;
  }
  known = (int)f;
  return f;
}

// The first i < n with p[i] == c, or -1: 32 bytes a compare with AVX2, 16 with SSE2, the rest one at a time.
__attribute__((target("avx2,bmi"))) static int64_t find_avx2(const uint8_t *p, size_t n, uint8_t c) {
  size_t i = 0;
  __m256i want = _mm256_set1_epi8((char)c);
  for (; i + 32 <= n; i += 32) {
    uint32_t m = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(p + i)), want));
    if (m) return (int64_t)(i + _tzcnt_u32(m));
  }
  for (; i < n; i++) if (p[i] == c) return (int64_t)i;
  return -1;
}

static int64_t find_sse2(const uint8_t *p, size_t n, uint8_t c) {
  size_t i = 0;
  __m128i want = _mm_set1_epi8((char)c);
  for (; i + 16 <= n; i += 16) {
    unsigned m = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_loadu_si128((const __m128i *)(p + i)), want));
    if (m) return (int64_t)(i + (size_t)__builtin_ctz(m));
  }
  for (; i < n; i++) if (p[i] == c) return (int64_t)i;
  return -1;
}

int64_t x64_find_byte(const uint8_t *p, size_t n, uint8_t c) {
  return x64_features() & X64_AVX2 ? find_avx2(p, n, c) : find_sse2(p, n, c);
}

#endif
