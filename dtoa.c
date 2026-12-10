// The shortest decimal digits that read back to a double, as Number::toString needs them. This is the method
// JavaScriptCore uses (WTF's zmij, by Victor Zverovich: https://github.com/vitaut/zmij), ported to C from its
// compact form: one multiplication of the binary significand by a 128-bit power of ten, then the two candidate
// lengths decided by where the rounding interval falls. zmij is under the MIT license:
//
//   Copyright (c) 2025 - present, Victor Zverovich
//   Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
//   documentation files (the "Software"), to deal in the Software without restriction, including without limitation
//   the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
//   to permit persons to whom the Software is furnished to do so, subject to the following conditions: The above
//   copyright notice and this permission notice shall be included in all copies or substantial portions of the
//   Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.
//
// The powers of ten are not a table of constants here: they are computed once, exactly, with a small big integer.
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
#include "engine.h"

#define POW10_MIN (-307)
#define POW10_MAX 341
static uint64_t pow10_hi[POW10_MAX - POW10_MIN + 1], pow10_lo[POW10_MAX - POW10_MIN + 1];
static bool pow10_ready;

static inline uint64_t mul_hi(uint64_t x, uint64_t y) {
#if defined(__SIZEOF_INT128__)
  return (uint64_t)(((unsigned __int128)x * y) >> 64);
#else
  uint64_t a = x >> 32, b = (uint32_t)x, c = y >> 32, d = (uint32_t)y;
  uint64_t ac = a * c, bc = b * c, ad = a * d, bd = b * d;
  uint64_t cs = (bd >> 32) + (uint32_t)ad + (uint32_t)bc;
  return ac + (ad >> 32) + (bc >> 32) + (cs >> 32);
#endif
}

// The top 128 bits of a big integer (32-bit limbs, little-endian), floored: its significand with the top bit set.
static void top128(const uint32_t *limbs, int n, uint64_t *hi, uint64_t *lo) {
  while (n > 1 && !limbs[n - 1]) n--;
  int top = 31;
  while (!(limbs[n - 1] >> top)) top--;
  int bits = (n - 1) * 32 + top + 1;  // the integer's width
  uint64_t h = 0, l = 0;
  for (int i = 0; i < 128; i++) {
    int at = bits - 1 - i;
    uint64_t bit = at >= 0 ? (limbs[at / 32] >> (at % 32)) & 1 : 0;
    if (i < 64) h = h << 1 | bit; else l = l << 1 | bit;
  }
  *hi = h, *lo = l;
}

// 10^k for k >= 0 by multiplying by ten; 10^-k as floor(2^N / 10^k) by dividing by ten k times, which floors exactly
// as one division would. Either way the top 128 bits are the floored significand zmij's tables hold.
static void pow10_build(void) {
  enum { LIMBS = 48 };
  uint32_t big[LIMBS];
  memset(big, 0, sizeof big);
  big[0] = 1;
  for (int k = 0; k <= POW10_MAX; k++) {
    if (k) {
      uint64_t carry = 0;
      for (int i = 0; i < LIMBS; i++) { uint64_t v = (uint64_t)big[i] * 10 + carry; big[i] = (uint32_t)v, carry = v >> 32; }
    }
    top128(big, LIMBS, &pow10_hi[k - POW10_MIN], &pow10_lo[k - POW10_MIN]);
  }
  memset(big, 0, sizeof big);
  big[LIMBS - 1] = 1u << 31;  // 2^1535: 10^307 is about 2^1020, leaving more than 128 bits
  for (int k = 1; k <= -POW10_MIN; k++) {
    uint64_t rest = 0;
    for (int i = LIMBS - 1; i >= 0; i--) { uint64_t v = rest << 32 | big[i]; big[i] = (uint32_t)(v / 10), rest = v % 10; }
    top128(big, LIMBS, &pow10_hi[-k - POW10_MIN], &pow10_lo[-k - POW10_MIN]);
  }
  pow10_ready = true;
}

// The high 128 bits of the 192-bit product (x_hi:x_lo) * y.
static inline void mul192_hi128(uint64_t x_hi, uint64_t x_lo, uint64_t y, uint64_t *hi, uint64_t *lo) {
  uint64_t p_hi = mul_hi(x_hi, y), p_lo = x_hi * y;
  uint64_t l = p_lo + mul_hi(x_lo, y);
  *hi = p_hi + (l < p_lo), *lo = l;
}

// 8 decimal digits of x < 10^8 as bytes 0-9, the first in the lowest byte (zmij's to_bcd8, portable path).
static inline uint64_t bswap64(uint64_t x) {
#if defined(_MSC_VER) && !defined(__clang__)
  return _byteswap_uint64(x);
#else
  return __builtin_bswap64(x);
#endif
}
static inline int clz64(uint64_t x) {  // x != 0
#if defined(_MSC_VER) && !defined(__clang__)
  unsigned long i;
  _BitScanReverse64(&i, x);
  return 63 - (int)i;
#else
  return __builtin_clzll(x);
#endif
}
static inline int ctz64(uint64_t x) {  // x != 0
#if defined(_MSC_VER) && !defined(__clang__)
  unsigned long i;
  _BitScanForward64(&i, x);
  return (int)i;
#else
  return __builtin_ctzll(x);
#endif
}
static inline uint64_t bcd8(uint32_t x) {
  uint64_t abcd_efgh = x + (uint64_t)(uint32_t)((1ull << 32) - 10000) * (((uint64_t)x * (uint32_t)((1ull << 40) / 10000 + 1)) >> 40);
  uint64_t ab_cd_ef_gh = abcd_efgh + (uint64_t)((1u << 16) - 100) * (((abcd_efgh * ((1u << 19) / 100 + 1)) >> 19) & 0x7f0000007full);
  uint64_t a_b_c_d_e_f_g_h = ab_cd_ef_gh + (uint64_t)((1u << 8) - 10) * (((ab_cd_ef_gh * ((1u << 10) / 10 + 1)) >> 10) & 0xf000f000f000full);
  return bswap64(a_b_c_d_e_f_g_h);
}
// How many bytes from the lowest until only zeros remain (zmij's count_trailing_nonzeros).
static inline int nonzero_bytes(uint64_t x) { return (70 - clz64((x << 1) | 1)) / 8; }

// A finite positive double as the shortest decimal sig * 10^exp that reads back to it (sig may end in zeros).
static void to_decimal(uint64_t bin_sig, int bin_exp, uint64_t *sig, int *exp) {
  const uint64_t implicit_bit = (uint64_t)1 << 52;
  bool irregular = bin_sig == implicit_bit;
  int dec_exp = (bin_exp * 315653 - (irregular ? 131072 : 0)) >> 20;           // floor(log10(2^bin_exp)), or of 3/4 of it
  int shift = bin_exp + ((-dec_exp * 217707) >> 16) + 1 - 1;                   // compute_exp_shift(bin_exp, dec_exp) - 1
  uint64_t ph = pow10_hi[-dec_exp - POW10_MIN], pl = pow10_lo[-dec_exp - POW10_MIN];
  uint64_t hi, lo;
  mul192_hi128(ph, pl, bin_sig << (shift + 1), &hi, &lo);

  uint64_t one = hi % 10, ten = hi - one;
  uint64_t c = one << 60 | lo >> 4;
  uint64_t half_ulp = ph >> (4 - shift);

  bool round_u1, round_d0;
  if (irregular) {
    bool round_d1 = (half_ulp >> 1) >= (lo >> 4);
    round_u1 = lo > ((uint64_t)1 << 63) || !round_d1;
    round_d0 = (half_ulp >> 1) >= c;
  } else {
    uint64_t half = (uint64_t)1 << 63;
    round_u1 = lo == half ? (hi & 1) != 0 : lo > half;
    round_d0 = half_ulp == c ? (bin_sig & 1) == 0 : c < half_ulp;
  }
  uint64_t t0 = (uint64_t)10 << 60, t1 = c + half_ulp;
  bool even = (bin_sig & 1) == 0, round_u0 = t0 <= t1;
  if (t1 + 1 == t0 || (dec_exp == 0 && t1 == t0)) round_u0 = even;  // exact boundaries round toward the even one

  *sig = round_d0 || round_u0 ? ten + (round_u0 ? 10 : 0) : hi + round_u1;
  *exp = dec_exp;
}

// The shortest digits of a finite positive double, without trailing zeros, and the leading digit's exponent.
int number_shortest(double d, char digits[24], int *exponent) {
  if (!pow10_ready) pow10_build();
  uint64_t bits;
  memcpy(&bits, &d, sizeof bits);
  int raw_exp = (int)(bits >> 52 & 0x7FF);
  uint64_t bin_sig = bits & (((uint64_t)1 << 52) - 1);
  int bin_exp = (raw_exp == 0 ? 1 : raw_exp) - 1075;
  if (raw_exp) bin_sig |= (uint64_t)1 << 52;
  uint64_t sig;
  int exp;
  to_decimal(bin_sig, bin_exp, &sig, &exp);
  // zmij's digit writer (its portable path, an optimization by Xiang JunBo): the 17 places as one digit and two
  // groups of 8 in BCD, made without loops or divisions; the length and the trailing zeros come from where the zero
  // bytes start and end. Byte order is little-endian, as on arm64 and x86-64.
  uint32_t top = (uint32_t)(sig / 10000000000000000ull);
  uint64_t rest = sig % 10000000000000000ull;
  uint64_t bm = bcd8((uint32_t)(rest / 100000000)), bl = bcd8((uint32_t)(rest % 100000000));
  char buf[40] = { 0 };  // the copy below reads 17 bytes from as far as byte 16
  const uint64_t zeros = 0x0101010101010101ull * '0';
  buf[0] = (char)('0' + top);
  uint64_t wm = bm | zeros, wl = bl | zeros;
  memcpy(buf + 1, &wm, 8), memcpy(buf + 9, &wl, 8);
  int n = top ? 17 : bm ? 16 - ctz64(bm) / 8 : 8 - ctz64(bl) / 8;          // sig >= 1: not every group is zero
  int trailing = bl ? 8 - nonzero_bytes(bl) : bm ? 16 - nonzero_bytes(bm) : 16;
  int k = n - trailing;
  memcpy(digits, buf + 17 - n, 17);
  digits[k] = 0;
  exp += trailing;
  *exponent = exp + k - 1;
  return k;
}
