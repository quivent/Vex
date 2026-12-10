// The byte scan of simd_x64.c for arm64, with NEON: every arm64 processor has it, so nothing is detected.
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
#include <stddef.h>
#include <stdint.h>
#include <arm_neon.h>

// The first i < n with p[i] == c, or -1. Four 16-byte compares a round, one test for any match among the 64; the
// match's place from the compare narrowed to four bits a byte.
int64_t arm64_find_byte(const uint8_t *p, size_t n, uint8_t c) {
  size_t i = 0;
  uint8x16_t want = vdupq_n_u8(c);
  for (; i + 64 <= n; i += 64) {
    uint8x16_t a = vceqq_u8(vld1q_u8(p + i), want), b = vceqq_u8(vld1q_u8(p + i + 16), want);
    uint8x16_t d = vceqq_u8(vld1q_u8(p + i + 32), want), e = vceqq_u8(vld1q_u8(p + i + 48), want);
    if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(d, e)))) break;
  }
  for (; i + 16 <= n; i += 16) {
    uint8x16_t m = vceqq_u8(vld1q_u8(p + i), want);
    uint64_t bits = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
    if (bits) return (int64_t)(i + (size_t)(__builtin_ctzll(bits) >> 2));
  }
  for (; i < n; i++) if (p[i] == c) return (int64_t)i;
  return -1;
}

#endif
