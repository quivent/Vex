// BigInt: sign and magnitude in 32-bit limbs, least significant first.
#include <math.h>
#include <stdlib.h>
#include "builtins.h"

typedef struct { uint32_t *limbs; uint32_t count; bool negative; } big;  // a working number, malloc'd

static bigint *as_big(value v) { return (bigint *)as_cell(v); }

static big view(value v) {
  bigint *b = as_big(v);
  return (big){ b->limbs, b->count, b->negative };
}

static void trim(big *x) {
  while (x->count && !x->limbs[x->count - 1]) x->count--;
  if (!x->count) x->negative = false;
}

static value finish(runtime *rt, big x) {
  trim(&x);
  bigint *b = gc_alloc(rt, C_BIGINT, sizeof(bigint) + x.count * sizeof(uint32_t));
  b->count = x.count, b->negative = x.negative;
  if (x.count) memcpy(b->limbs, x.limbs, x.count * sizeof(uint32_t));
  return cell_value(b);
}

static big make(uint32_t count) {
  big x = { calloc(count ? count : 1, sizeof(uint32_t)), count, false };
  return x;
}

// ---- Magnitudes.
static int cmp_mag(const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn) {
  if (an != bn) return an < bn ? -1 : 1;
  for (uint32_t i = an; i-- > 0;) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
  return 0;
}

static big add_mag(const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn) {
  if (an < bn) { const uint32_t *t = a; a = b, b = t; uint32_t tn = an; an = bn, bn = tn; }
  big r = make(an + 1);
  uint64_t carry = 0;
  for (uint32_t i = 0; i < an; i++) {
    carry += (uint64_t)a[i] + (i < bn ? b[i] : 0);
    r.limbs[i] = (uint32_t)carry;
    carry >>= 32;
  }
  r.limbs[an] = (uint32_t)carry;
  return r;
}

static big sub_mag(const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn) {  // |a| >= |b|
  big r = make(an);
  int64_t borrow = 0;
  for (uint32_t i = 0; i < an; i++) {
    int64_t d = (int64_t)a[i] - (i < bn ? b[i] : 0) - borrow;
    borrow = d < 0;
    r.limbs[i] = (uint32_t)(d + (borrow ? ((int64_t)1 << 32) : 0));
  }
  return r;
}

static big mul_mag(const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn) {
  big r = make(an + bn);
  for (uint32_t i = 0; i < an; i++) {
    uint64_t carry = 0;
    for (uint32_t j = 0; j < bn; j++) {
      carry += (uint64_t)a[i] * b[j] + r.limbs[i + j];
      r.limbs[i + j] = (uint32_t)carry;
      carry >>= 32;
    }
    r.limbs[i + bn] = (uint32_t)carry;
  }
  return r;
}

// Divides by a single limb in place; returns the remainder.
static uint32_t div_small(uint32_t *a, uint32_t an, uint32_t d) {
  uint64_t rem = 0;
  for (uint32_t i = an; i-- > 0;) {
    uint64_t cur = rem << 32 | a[i];
    a[i] = (uint32_t)(cur / d);
    rem = cur % d;
  }
  return (uint32_t)rem;
}

// Long division (Knuth D): q = a / b, r = a % b, magnitudes.
static void divmod_mag(const uint32_t *a, uint32_t an, const uint32_t *b, uint32_t bn, big *q, big *r) {
  if (cmp_mag(a, an, b, bn) < 0) {
    *q = make(0);
    *r = make(an);
    memcpy(r->limbs, a, an * sizeof(uint32_t));
    return;
  }
  if (bn == 1) {
    *q = make(an);
    memcpy(q->limbs, a, an * sizeof(uint32_t));
    uint32_t rem = div_small(q->limbs, an, b[0]);
    *r = make(1);
    r->limbs[0] = rem;
    return;
  }
  int s = __builtin_clz(b[bn - 1]);
  uint32_t *v = calloc(bn, sizeof(uint32_t)), *u = calloc(an + 1, sizeof(uint32_t));
  for (uint32_t i = bn; i-- > 0;) v[i] = (b[i] << s) | (s && i ? (uint32_t)((uint64_t)b[i - 1] >> (32 - s)) : 0);
  u[an] = s ? (uint32_t)((uint64_t)a[an - 1] >> (32 - s)) : 0;
  for (uint32_t i = an; i-- > 0;) u[i] = (a[i] << s) | (s && i ? (uint32_t)((uint64_t)a[i - 1] >> (32 - s)) : 0);
  *q = make(an - bn + 1);
  for (uint32_t j = an - bn + 1; j-- > 0;) {
    uint64_t num = (uint64_t)u[j + bn] << 32 | u[j + bn - 1];
    uint64_t qhat = num / v[bn - 1], rhat = num % v[bn - 1];
    while (qhat >> 32 || qhat * v[bn - 2] > (rhat << 32 | u[j + bn - 2])) {
      qhat--, rhat += v[bn - 1];
      if (rhat >> 32) break;
    }
    int64_t borrow = 0;
    uint64_t carry = 0;
    for (uint32_t i = 0; i < bn; i++) {
      carry += qhat * v[i];
      int64_t t = (int64_t)u[i + j] - (int64_t)(uint32_t)carry - borrow;
      carry >>= 32;
      borrow = t < 0;
      u[i + j] = (uint32_t)(t + (borrow ? ((int64_t)1 << 32) : 0));
    }
    int64_t t = (int64_t)u[j + bn] - (int64_t)carry - borrow;
    u[j + bn] = (uint32_t)t;
    if (t < 0) {
      qhat--;
      uint64_t c = 0;
      for (uint32_t i = 0; i < bn; i++) {
        c += (uint64_t)u[i + j] + v[i];
        u[i + j] = (uint32_t)c;
        c >>= 32;
      }
      u[j + bn] += (uint32_t)c;
    }
    q->limbs[j] = (uint32_t)qhat;
  }
  *r = make(bn);
  for (uint32_t i = 0; i < bn; i++) r->limbs[i] = (u[i] >> s) | (s && i + 1 <= bn ? (uint32_t)((uint64_t)u[i + 1] << (32 - s)) : 0);
  free(u), free(v);
}

// ---- Two's complement, for the bitwise operators: n limbs, sign-extended.
static uint32_t *twos(big x, uint32_t n) {
  uint32_t *t = calloc(n, sizeof(uint32_t));
  for (uint32_t i = 0; i < x.count && i < n; i++) t[i] = x.limbs[i];
  if (x.negative) {
    uint64_t carry = 1;
    for (uint32_t i = 0; i < n; i++) {
      carry += (uint32_t)~t[i];
      t[i] = (uint32_t)carry;
      carry >>= 32;
    }
  }
  return t;
}

static big from_twos(uint32_t *t, uint32_t n) {
  big r = make(n);
  r.negative = n && (t[n - 1] >> 31);
  if (r.negative) {
    uint64_t carry = 1;
    for (uint32_t i = 0; i < n; i++) {
      carry += (uint32_t)~t[i];
      r.limbs[i] = (uint32_t)carry;
      carry >>= 32;
    }
  } else {
    memcpy(r.limbs, t, n * sizeof(uint32_t));
  }
  free(t);
  return r;
}

static big shift_left(big x, uint64_t bits) {
  uint32_t limbs = (uint32_t)(bits / 32), s = (uint32_t)(bits % 32);
  big r = make(x.count + limbs + 1);
  r.negative = x.negative;
  for (uint32_t i = 0; i < x.count; i++) {
    r.limbs[i + limbs] |= x.limbs[i] << s;
    if (s) r.limbs[i + limbs + 1] |= (uint32_t)((uint64_t)x.limbs[i] >> (32 - s));
  }
  return r;
}

// Arithmetic right shift: rounds toward negative infinity.
static big shift_right(big x, uint64_t bits) {
  if (bits / 32 >= x.count) {
    big r = make(1);
    if (x.negative) r.limbs[0] = 1, r.negative = true;
    else r.count = 0;
    return r;
  }
  uint32_t limbs = (uint32_t)(bits / 32), s = (uint32_t)(bits % 32);
  bool lost = false;
  for (uint32_t i = 0; i < limbs; i++) if (x.limbs[i]) lost = true;
  if (s && (x.limbs[limbs] & ((1u << s) - 1))) lost = true;
  big r = make(x.count - limbs);
  r.negative = x.negative;
  for (uint32_t i = 0; i < r.count; i++) {
    r.limbs[i] = x.limbs[i + limbs] >> s;
    if (s && i + limbs + 1 < x.count) r.limbs[i] |= x.limbs[i + limbs + 1] << (32 - s);
  }
  if (x.negative && lost) {  // magnitude + 1
    big one = { (uint32_t[]){ 1 }, 1, false };
    big t = add_mag(r.limbs, r.count, one.limbs, 1);
    t.negative = true;
    free(r.limbs);
    return t;
  }
  return r;
}

static big copy(big x) {
  big r = make(x.count);
  memcpy(r.limbs, x.limbs, x.count * sizeof(uint32_t));
  r.negative = x.negative;
  return r;
}

static big signed_add(big a, big b) {
  if (a.negative == b.negative) {
    big r = add_mag(a.limbs, a.count, b.limbs, b.count);
    r.negative = a.negative;
    return r;
  }
  if (cmp_mag(a.limbs, a.count, b.limbs, b.count) >= 0) {
    big r = sub_mag(a.limbs, a.count, b.limbs, b.count);
    r.negative = a.negative;
    return r;
  }
  big r = sub_mag(b.limbs, b.count, a.limbs, a.count);
  r.negative = b.negative;
  return r;
}

value bigint_binary(runtime *rt, int op, value av, value bv) {
  big a = view(av), b = view(bv), r;
  switch (op) {
  case OP_ADD: r = signed_add(a, b); break;
  case OP_SUB: b.negative = b.count && !b.negative; r = signed_add(a, b); break;
  case OP_MUL: r = mul_mag(a.limbs, a.count, b.limbs, b.count); r.negative = a.negative != b.negative; break;
  case OP_DIV: case OP_MOD: {
    if (!b.count) return throw_error(rt, E_RANGE, "0 is an invalid divisor value.");
    big q, m;
    divmod_mag(a.limbs, a.count, b.limbs, b.count, &q, &m);
    if (op == OP_DIV) { free(m.limbs); r = q; r.negative = a.negative != b.negative; }
    else { free(q.limbs); r = m; r.negative = a.negative; }
    break;
  }
  case OP_POW: {
    if (b.negative) return throw_error(rt, E_RANGE, "Negative exponent is not allowed");
    if (b.count > 1) {
      if (a.count == 0 || (a.count == 1 && a.limbs[0] == 1)) { r = copy(a); if (a.negative && !(b.limbs[0] & 1)) r.negative = false; break; }
      return throw_error(rt, E_RANGE, "Out of memory: BigInt generated from this operation is too big");
    }
    uint32_t e = b.count ? b.limbs[0] : 0;
    if ((uint64_t)a.count * e > (1u << 20) && !(a.count == 1 && a.limbs[0] <= 1))
      return throw_error(rt, E_RANGE, "Out of memory: BigInt generated from this operation is too big");
    r = make(1);
    r.limbs[0] = 1;
    big base = copy(a);
    base.negative = false;
    while (e) {
      if (e & 1) { big t = mul_mag(r.limbs, r.count, base.limbs, base.count); free(r.limbs); r = t; trim(&r); }
      e >>= 1;
      if (e) { big t = mul_mag(base.limbs, base.count, base.limbs, base.count); free(base.limbs); base = t; trim(&base); }
    }
    free(base.limbs);
    r.negative = a.negative && (b.count && (b.limbs[0] & 1));
    break;
  }
  case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR: {
    uint32_t n = (a.count > b.count ? a.count : b.count) + 1;
    uint32_t *x = twos(a, n), *y = twos(b, n);
    for (uint32_t i = 0; i < n; i++) x[i] = op == OP_BIT_AND ? x[i] & y[i] : op == OP_BIT_OR ? x[i] | y[i] : x[i] ^ y[i];
    free(y);
    r = from_twos(x, n);
    break;
  }
  case OP_SHL: case OP_SAR: {
    bool left = op == OP_SHL;
    if (b.negative) left = !left;
    if (b.count > 1) {
      if (left && a.count) return throw_error(rt, E_RANGE, "Out of memory: BigInt generated from this operation is too big");
      r = left ? make(0) : shift_right(a, UINT64_MAX / 2);
      break;
    }
    uint64_t bits = b.count ? b.limbs[0] : 0;
    if (left && bits > (1u << 24)) return throw_error(rt, E_RANGE, "Out of memory: BigInt generated from this operation is too big");
    r = left ? shift_left(a, bits) : shift_right(a, bits);
    break;
  }
  default: return throw_error(rt, E_TYPE, "Unsupported BigInt operation");
  }
  value v = finish(rt, r);
  free(r.limbs);
  return v;
}

value bigint_negate(runtime *rt, value v) {
  big x = view(v);
  big r = copy(x);
  r.negative = x.count && !x.negative;
  value out = finish(rt, r);
  free(r.limbs);
  return out;
}

bool bigint_is_zero(value v) { return as_big(v)->count == 0; }

int bigint_compare(value av, value bv) {
  big a = view(av), b = view(bv);
  if (a.negative != b.negative) return a.negative ? -1 : 1;
  int c = cmp_mag(a.limbs, a.count, b.limbs, b.count);
  return a.negative ? -c : c;
}

double bigint_to_double(value v) {
  big x = view(v);
  if (!x.count) return 0;
  // The top 64 bits with a sticky bit, then scaled: correctly rounded.
  int top = 31 - __builtin_clz(x.limbs[x.count - 1]);
  uint64_t bits = (uint64_t)x.count * 32 - 31 + top;  // total significant bits
  uint64_t m = 0;
  bool sticky = false;
  for (uint64_t i = 0; i < bits; i++) {
    uint64_t at = bits - 1 - i;
    int bit = (x.limbs[at / 32] >> (at % 32)) & 1;
    if (i < 64) m = m << 1 | (uint64_t)bit;
    else if (bit) sticky = true;
  }
  int shift = bits > 64 ? (int)(bits - 64) : 0;
  if (bits < 64) m <<= 64 - bits, shift = (int)bits - 64;
  // Round m (64 bits) to 53 bits, half to even, the sticky bit included.
  uint64_t keep = m >> 11, rest = m & 0x7FF;
  if (rest > 0x400 || (rest == 0x400 && (sticky || (keep & 1)))) keep++;
  double d = ldexp((double)keep, shift + 11);
  return x.negative ? -d : d;
}

int bigint_compare_double(value v, double d) {
  if (isinf(d)) return d > 0 ? -1 : 1;
  big x = view(v);
  double t = trunc(d);
  if (!x.count) return d > 0 ? -1 : d < 0 ? 1 : 0;
  if (x.negative != (d < 0) || d == 0) return x.negative ? -1 : 1;
  // Same sign: compare magnitudes through the exact integer part, then the fraction.
  int sign = x.negative ? -1 : 1;
  double xa = bigint_to_double(v);
  if (fabs(xa) != fabs(t)) return (fabs(xa) > fabs(t) ? 1 : -1) * sign;
  // Equal after rounding: compare exactly against t, which is an integer here (|t| < 2^1024).
  int e;
  frexp(t, &e);
  if (e > 53) {
    // t is a multiple of 2^(e-53): compare the bigint with t built exactly.
    big tb = make((uint32_t)(e / 32 + 2));
    double m = fabs(t);
    for (int i = (int)tb.count; i-- > 0;) {
      double p = ldexp(1, 32 * i);
      double q = floor(m / p);
      tb.limbs[i] = (uint32_t)q;
      m -= q * p;
    }
    trim(&tb);
    int c = cmp_mag(x.limbs, x.count, tb.limbs, tb.count);
    free(tb.limbs);
    if (c) return c * sign;
  } else {
    if (x.count > 2) return sign;
    uint64_t mag = x.limbs[0] | (x.count > 1 ? (uint64_t)x.limbs[1] << 32 : 0);
    uint64_t tm = (uint64_t)fabs(t);
    if (mag != tm) return (mag > tm ? 1 : -1) * sign;
  }
  if (d != t) return (fabs(d) > fabs(t) ? -1 : 1) * sign;
  return 0;
}

value bigint_from_double(runtime *rt, double d) {
  big r = make(34);
  double m = fabs(d);
  for (int i = 33; i >= 0; i--) {
    double p = ldexp(1, 32 * i);
    if (m < p) continue;
    double q = floor(m / p);
    r.limbs[i] = (uint32_t)q;
    m -= q * p;
  }
  r.negative = d < 0;
  value v = finish(rt, r);
  free(r.limbs);
  return v;
}

static value parse_digits(runtime *rt, const uint16_t *text, size_t n, int radix, bool negative) {
  big r = make(n / 8 + 2);
  r.count = 1;
  for (size_t i = 0; i < n; i++) {
    uint16_t c = text[i];
    int d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'z' ? (c | 32) - 'a' + 10 : 99;
    if (d >= radix) { free(r.limbs); return V_EMPTY; }
    uint64_t carry = (uint64_t)d;
    for (uint32_t j = 0; j < r.count; j++) {
      carry += (uint64_t)r.limbs[j] * (uint64_t)radix;
      r.limbs[j] = (uint32_t)carry;
      carry >>= 32;
    }
    if (carry) r.limbs[r.count++] = (uint32_t)carry;
  }
  r.negative = negative;
  value v = finish(rt, r);
  free(r.limbs);
  return v;
}

value bigint_from_literal(runtime *rt, const char *text, size_t length) {
  // As the lexer gives it: digits with an optional 0x, 0o or 0b prefix and separators, then 'n'.
  uint16_t *digits = malloc((length + 1) * sizeof(uint16_t));
  size_t n = 0;
  int radix = 10;
  size_t i = 0;
  if (length > 1 && text[0] == '0') {
    char p = (char)(text[1] | 32);
    if (p == 'x') radix = 16, i = 2;
    else if (p == 'o') radix = 8, i = 2;
    else if (p == 'b') radix = 2, i = 2;
  }
  for (; i < length; i++) {
    if (text[i] == '_' ) continue;
    if (text[i] == 'n') break;
    digits[n++] = (uint8_t)text[i];
  }
  value v = parse_digits(rt, digits, n, radix, false);
  free(digits);
  return v == V_EMPTY ? bigint_from_double(rt, 0) : v;
}

value bigint_from_string(runtime *rt, const string *s) {
  extern bool unicode_is_space(uint32_t);
  uint32_t start = 0, end = s->length;
  while (start < end && unicode_is_space(str_at(s, start))) start++;
  while (end > start && unicode_is_space(str_at(s, end - 1))) end--;
  if (start == end) return bigint_from_double(rt, 0);
  bool negative = false;
  int radix = 10;
  if (str_at(s, start) == '+' || str_at(s, start) == '-') {
    negative = str_at(s, start) == '-';
    start++;
  } else if (end - start > 2 && str_at(s, start) == '0') {
    uint16_t p = str_at(s, start + 1) | 32;
    if (p == 'x') radix = 16, start += 2;
    else if (p == 'o') radix = 8, start += 2;
    else if (p == 'b') radix = 2, start += 2;
  }
  if (start == end) return V_EMPTY;
  uint16_t *digits = malloc((end - start) * sizeof(uint16_t));
  for (uint32_t i = start; i < end; i++) digits[i - start] = str_at(s, i);
  value v = parse_digits(rt, digits, end - start, radix, negative);
  free(digits);
  return v;
}

value bigint_to_string(runtime *rt, value v, int radix) {
  big x = view(v);
  if (!x.count) return str_from_ascii(rt, "0");
  big t = copy(x);
  // Peel digits a chunk at a time: the largest power of the radix in a limb.
  uint32_t chunk = (uint32_t)radix, per = 1;
  while ((uint64_t)chunk * (uint32_t)radix <= 0xFFFFFFFFu) chunk *= (uint32_t)radix, per++;
  size_t cap = (size_t)x.count * 32 + 2, n = 0;
  char *out = malloc(cap);
  while (t.count) {
    uint32_t rem = div_small(t.limbs, t.count, chunk);
    trim(&t);
    for (uint32_t i = 0; i < per; i++) {
      if (!t.count && !rem) break;
      out[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[rem % (uint32_t)radix];
      rem /= (uint32_t)radix;
    }
  }
  free(t.limbs);
  if (x.negative) out[n++] = '-';
  for (size_t i = 0; i < n / 2; i++) { char c = out[i]; out[i] = out[n - 1 - i], out[n - 1 - i] = c; }
  value s = str_from_latin1(rt, out, n);
  free(out);
  return s;
}

// ---- The BigInt function.
static value to_bigint(runtime *rt, value v) {
  v = to_primitive(rt, v, 1);
  if (v == V_EXCEPTION) return v;
  if (is_bigint(v)) return v;
  if (v == V_TRUE) return bigint_from_double(rt, 1);
  if (v == V_FALSE) return bigint_from_double(rt, 0);
  if (is_string(v)) {
    value b = bigint_from_string(rt, as_string(v));
    if (b == V_EMPTY) {
      size_t len;
      char *t = str_to_utf8(as_string(v), &len);
      value e = throw_error(rt, E_SYNTAX, "Failed to parse String to BigInt");
      free(t);
      return e;
    }
    return b;
  }
  if (is_number(v)) return throw_error(rt, E_TYPE, "Invalid argument type in ToBigInt operation");
  if (v == V_UNDEFINED || v == V_NULL) return throw_error(rt, E_TYPE, "Invalid argument type in ToBigInt operation");
  return throw_error(rt, E_TYPE, "Invalid argument type in ToBigInt operation");
}

NATIVE(bigint_ctor) {
  if (new_target != V_UNDEFINED) return throw_error(rt, E_TYPE, "BigInt is not a constructor");
  value v = to_primitive(rt, ARG(0), 1);
  if (v == V_EXCEPTION) return v;
  if (is_number(v)) {
    double d = as_double(v);
    if (d != trunc(d) || isinf(d) || d != d) return throw_error(rt, E_RANGE, "Not an integer");
    return bigint_from_double(rt, d);
  }
  return to_bigint(rt, v);
}

static value this_bigint(runtime *rt, value v, const char *method) {
  if (is_bigint(v)) return v;
  if (has_class(v, CL_BIGINT)) return ((wrapper *)as_object(v))->inner;
  return throw_error(rt, E_TYPE, "BigInt.prototype.%s requires that 'this' be a BigInt", method);
}

NATIVE(bigint_to_string_native) {
  value b = this_bigint(rt, this_value, "toString");
  if (b == V_EXCEPTION) return b;
  double radix = 10;
  if (ARG(0) != V_UNDEFINED && !to_integer(rt, ARG(0), &radix)) return V_EXCEPTION;
  if (radix < 2 || radix > 36) return throw_error(rt, E_RANGE, "toString() radix argument must be between 2 and 36");
  return bigint_to_string(rt, b, (int)radix);
}

NATIVE(bigint_to_locale_string) {
  value b = this_bigint(rt, this_value, "toLocaleString");
  if (b == V_EXCEPTION) return b;
  value s = bigint_to_string(rt, b, 10);
  string *str = as_string(s);
  builder out;
  sb_init(&out);
  uint32_t start = 0;
  if (str->length && str_at(str, 0) == '-') sb_char(&out, '-'), start = 1;
  uint32_t digits = str->length - start;
  for (uint32_t i = 0; i < digits; i++) {
    if (i && (digits - i) % 3 == 0) sb_char(&out, ',');
    sb_char(&out, str_at(str, start + i));
  }
  return sb_finish(rt, &out);
}

NATIVE(bigint_value_of) { return this_bigint(rt, this_value, "valueOf"); }

NATIVE(bigint_as_n) {  // magic 0 asIntN, 1 asUintN
  uint64_t bits;
  if (!to_index(rt, ARG(0), &bits)) return V_EXCEPTION;
  value b = to_bigint(rt, ARG(1));
  if (b == V_EXCEPTION) return b;
  if (bits == 0) return bigint_from_double(rt, 0);
  if (bits > (1 << 24)) {
    if (MAGIC == 0 || !as_big(b)->negative) return b;
    return throw_error(rt, E_RANGE, "Out of memory");
  }
  uint32_t n = (uint32_t)bits, limbs = (n + 31) / 32;
  big x = view(b);
  uint32_t *t = twos(x, limbs + 1);
  uint32_t top = n % 32;
  if (top) t[limbs - 1] &= (1u << top) - 1;
  t[limbs] = 0;
  bool high = (t[(n - 1) / 32] >> ((n - 1) % 32)) & 1;
  if (MAGIC == 0 && high) {
    // value - 2^n: sign-extend from bit n - 1.
    if (top) t[limbs - 1] |= ~((1u << top) - 1);
    t[limbs] = 0xFFFFFFFFu;
  }
  big r = from_twos(t, limbs + 1);
  value v = finish(rt, r);
  free(r.limbs);
  return v;
}

void init_bigint(runtime *rt) {
  value ctor = define_class(rt, "BigInt", bigint_ctor, 1, I_BigIntPrototype, 0);
  object *c = as_object(ctor), *p = intrinsic(rt, I_BigIntPrototype);
  define_native(rt, c, "asIntN", bigint_as_n, 2, 0);
  define_native(rt, c, "asUintN", bigint_as_n, 2, 1);
  define_native(rt, p, "toString", bigint_to_string_native, 0, 0);
  define_native(rt, p, "toLocaleString", bigint_to_locale_string, 0, 0);
  define_native(rt, p, "valueOf", bigint_value_of, 0, 0);
  define_tag(rt, p, "BigInt");
}
