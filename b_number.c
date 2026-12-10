// Number and Math.
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "builtins.h"

static value number_of(runtime *rt, value v, const char *method) {
  if (is_number(v)) return v;
  if (has_class(v, CL_NUMBER)) return ((wrapper *)as_object(v))->inner;
  return throw_error(rt, E_TYPE, "Number.prototype.%s requires that 'this' be a Number", method);
}

NATIVE(number_ctor) {
  value n = make_int(0);
  if (argc) {
    value p = to_numeric(rt, argv[0]);
    if (p == V_EXCEPTION) return p;
    n = is_bigint(p) ? make_number(bigint_to_double(p)) : p;
  }
  if (new_target == V_UNDEFINED) return n;
  object *proto = proto_from_ctor(rt, new_target, I_NumberPrototype);
  if (!proto) return V_EXCEPTION;
  object *o = obj_alloc(rt, CL_NUMBER, proto, sizeof(wrapper));
  ((wrapper *)o)->inner = n;
  return cell_value(o);
}

// ---- Decimal digits. The exact expansion is printed with spare digits, then rounded half up as the spec says.
static void round_digits(char *digits, int *count, int keep, int *exponent) {
  // digits: '0'-'9' without a point; keep the first `keep`, rounding half up.
  if (keep < 0) { digits[0] = '0', *count = 1; return; }
  if (keep >= *count) {
    for (int i = *count; i < keep; i++) digits[i] = '0';
    *count = keep;
    return;
  }
  bool up = digits[keep] >= '5';
  *count = keep;
  if (!up) return;
  int i = keep - 1;
  while (i >= 0 && digits[i] == '9') digits[i--] = '0';
  if (i >= 0) digits[i]++;
  else {
    memmove(digits + 1, digits, (size_t)keep);
    digits[0] = '1';
    (*exponent)++;
  }
}

// x > 0: its digits (up to 120) and its decimal exponent: x = 0.d1d2... * 10^(exponent + 1).
static int exact_digits(double x, char *digits, int *exponent) {
  char buf[160];
  snprintf(buf, sizeof buf, "%.110e", x);
  int n = 0;
  char *p = buf;
  for (; *p && *p != 'e'; p++) if (*p >= '0' && *p <= '9') digits[n++] = *p;
  *exponent = atoi(p + 1);
  return n;
}

static value fixed(runtime *rt, double x, int f) {
  builder b;
  sb_init(&b);
  if (x < 0) sb_char(&b, '-'), x = -x;
  char digits[200];
  int e, n = x == 0 ? (digits[0] = '0', e = 0, 1) : exact_digits(x, digits, &e);
  // Keep the digits through 10^-f: the integer part has e + 1 digits.
  int keep = e + 1 + f;
  if (keep <= 0) {
    bool up = keep == 0 && digits[0] >= '5';
    sb_char(&b, up && f == 0 ? '1' : '0');
    if (f) {
      sb_char(&b, '.');
      for (int i = 0; i < f; i++) sb_char(&b, (up && i == f - 1) ? '1' : '0');
    }
    return sb_finish(rt, &b);
  }
  round_digits(digits, &n, keep, &e);
  int whole = e + 1;
  if (whole <= 0) sb_char(&b, '0');
  for (int i = 0; i < whole; i++) sb_char(&b, i < n ? digits[i] : '0');
  if (f) {
    sb_char(&b, '.');
    for (int i = 0; i < f; i++) {
      int at = whole + i;
      sb_char(&b, at < 0 ? '0' : at < n ? digits[at] : '0');
    }
  }
  return sb_finish(rt, &b);
}

NATIVE(number_to_fixed) {
  value n = number_of(rt, this_value, "toFixed");
  if (n == V_EXCEPTION) return n;
  double f;
  if (!to_integer(rt, ARG(0), &f)) return V_EXCEPTION;
  if (f < 0 || f > 100) return throw_error(rt, E_RANGE, "toFixed() argument must be between 0 and 100");
  double x = as_double(n);
  if (x != x || fabs(x) >= 1e21) return to_string(rt, n);
  if (x == 0) x = 0;
  return fixed(rt, x, (int)f);
}

static value exponential(runtime *rt, double x, int precision, bool auto_digits) {
  builder b;
  sb_init(&b);
  if (x < 0) sb_char(&b, '-'), x = -x;
  char digits[200];
  int e, n;
  if (x == 0) {
    e = 0, n = precision ? precision : 1;
    memset(digits, '0', (size_t)n);
  } else if (auto_digits) {
    // The shortest digits that read back as x.
    char buf[40];
    for (int p = 1; p <= 17; p++) {
      snprintf(buf, sizeof buf, "%.*e", p - 1, x);
      if (strtod(buf, NULL) == x) break;
    }
    n = 0;
    char *q = buf;
    for (; *q && *q != 'e'; q++) if (*q >= '0' && *q <= '9') digits[n++] = *q;
    e = atoi(q + 1);
    while (n > 1 && digits[n - 1] == '0') n--;
  } else {
    n = exact_digits(x, digits, &e);
    round_digits(digits, &n, precision, &e);
  }
  sb_char(&b, digits[0]);
  if (n > 1) {
    sb_char(&b, '.');
    for (int i = 1; i < n; i++) sb_char(&b, digits[i]);
  }
  char tail[16];
  snprintf(tail, sizeof tail, "e%c%d", e < 0 ? '-' : '+', e < 0 ? -e : e);
  sb_ascii(&b, tail);
  return sb_finish(rt, &b);
}

NATIVE(number_to_exponential) {
  value n = number_of(rt, this_value, "toExponential");
  if (n == V_EXCEPTION) return n;
  double f;
  if (!to_integer(rt, ARG(0), &f)) return V_EXCEPTION;
  double x = as_double(n);
  if (x != x || isinf(x)) return to_string(rt, n);
  if (f < 0 || f > 100) return throw_error(rt, E_RANGE, "toExponential() argument must be between 0 and 100");
  return exponential(rt, x, (int)f + 1, ARG(0) == V_UNDEFINED);
}

NATIVE(number_to_precision) {
  value n = number_of(rt, this_value, "toPrecision");
  if (n == V_EXCEPTION) return n;
  if (ARG(0) == V_UNDEFINED) return to_string(rt, n);
  double p;
  if (!to_integer(rt, ARG(0), &p)) return V_EXCEPTION;
  double x = as_double(n);
  if (x != x || isinf(x)) return to_string(rt, n);
  if (p < 1 || p > 100) return throw_error(rt, E_RANGE, "toPrecision() argument must be between 1 and 100");
  if (x == 0) return fixed(rt, 0, (int)p - 1);
  char digits[200];
  int e, count = exact_digits(fabs(x), digits, &e);
  round_digits(digits, &count, (int)p, &e);
  if (e < -6 || e >= p) return exponential(rt, x, (int)p, false);
  return fixed(rt, x, (int)p - 1 - e);
}

NATIVE(number_to_string) {
  value n = number_of(rt, this_value, "toString");
  if (n == V_EXCEPTION) return n;
  double radix = 10;
  if (ARG(0) != V_UNDEFINED && !to_integer(rt, ARG(0), &radix)) return V_EXCEPTION;
  if (radix < 2 || radix > 36) return throw_error(rt, E_RANGE, "toString() radix argument must be between 2 and 36");
  if (radix == 10) return str_from_number(rt, as_double(n));
  return str_from_radix(rt, as_double(n), (int)radix);
}

// en-US grouping with up to three fraction digits, as Number.prototype.toLocaleString gives without Intl options.
value number_locale_string(runtime *rt, double x, int min_fraction, int max_fraction, bool grouping) {
  if (x != x) return str_from_ascii(rt, "NaN");
  if (isinf(x)) return str_from_ascii(rt, x < 0 ? "-∞" : "∞");
  value s = fixed(rt, fabs(x), max_fraction);
  size_t len;
  char *t = str_to_utf8(as_string(s), &len);
  char *point = strchr(t, '.');
  size_t whole = point ? (size_t)(point - t) : len;
  if (point) {
    char *end = t + len;
    while (end > point + 1 + min_fraction && end[-1] == '0') end--;
    if (end == point + 1) end = point;
    *end = 0;
  }
  builder b;
  sb_init(&b);
  bool zero = true;
  for (char *p = t; *p; p++) if (*p >= '1' && *p <= '9') zero = false;
  if (x < 0 && !zero) sb_char(&b, '-');
  for (size_t i = 0; i < whole; i++) {
    if (grouping && i && (whole - i) % 3 == 0) sb_char(&b, ',');
    sb_char(&b, (uint8_t)t[i]);
  }
  if (point) sb_ascii(&b, t + whole);
  free(t);
  return sb_finish(rt, &b);
}

NATIVE(number_to_locale_string) {
  value n = number_of(rt, this_value, "toLocaleString");
  if (n == V_EXCEPTION) return n;
  return number_locale_string(rt, as_double(n), 0, 3, true);
}

NATIVE(number_value_of) { return number_of(rt, this_value, "valueOf"); }

enum { NI_FINITE, NI_INTEGER, NI_NAN, NI_SAFE };
NATIVE(number_is) {
  value v = ARG(0);
  if (!is_number(v)) return V_FALSE;
  double d = as_double(v);
  switch (MAGIC) {
  case NI_FINITE: return make_bool(isfinite(d));
  case NI_INTEGER: return make_bool(isfinite(d) && d == trunc(d));
  case NI_NAN: return make_bool(d != d);
  default: return make_bool(isfinite(d) && d == trunc(d) && fabs(d) <= 9007199254740991.0);
  }
}

// ---- parseInt and parseFloat (also on the global object).
NATIVE(parse_int) {
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  int32_t radix;
  if (!to_int32(rt, ARG(1), &radix)) return V_EXCEPTION;
  string *str = as_string(s);
  uint32_t i = 0;
  extern bool unicode_is_space(uint32_t);
  while (i < str->length && unicode_is_space(str_at(str, i))) i++;
  bool negative = false;
  if (i < str->length && (str_at(str, i) == '-' || str_at(str, i) == '+')) negative = str_at(str, i++) == '-';
  bool strip = true;
  if (radix != 0) {
    if (radix < 2 || radix > 36) return make_double(NAN);
    if (radix != 16) strip = false;
  } else {
    radix = 10;
  }
  if (strip && i + 1 < str->length && str_at(str, i) == '0' && (str_at(str, i + 1) | 32) == 'x') i += 2, radix = 16;
  double result = 0;
  uint32_t start = i;
  char decimal[400];
  int dn = 0;
  for (; i < str->length; i++) {
    uint16_t c = str_at(str, i);
    int d = c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'z' ? (c | 32) - 'a' + 10 : 99;
    if (d >= radix) break;
    if (radix == 10 && dn < 390) decimal[dn++] = (char)c;
    result = result * radix + d;
  }
  if (i == start) return make_double(NAN);
  if (radix == 10) {
    decimal[dn] = 0;
    result = strtod(decimal, NULL);
  }
  return make_number(negative ? -result : result);
}

double parse_float_text(const string *str, uint32_t *used) {
  uint32_t i = 0;
  extern bool unicode_is_space(uint32_t);
  while (i < str->length && unicode_is_space(str_at(str, i))) i++;
  char buf[512];
  int n = 0;
  uint32_t start = i;
  if (i < str->length && (str_at(str, i) == '-' || str_at(str, i) == '+')) buf[n++] = (char)str_at(str, i++);
  static const char infinity[] = "Infinity";
  uint32_t k = 0;
  while (k < 8 && i + k < str->length && str_at(str, i + k) == infinity[k]) k++;
  if (k == 8) {
    *used = i + 8;
    return buf[0] == '-' ? -INFINITY : INFINITY;
  }
  bool digits = false, point = false, exponent = false;
  for (; i < str->length && n < 500; i++) {
    uint16_t c = str_at(str, i);
    if (c >= '0' && c <= '9') { digits = true; buf[n++] = (char)c; continue; }
    if (c == '.' && !point && !exponent) { point = true; buf[n++] = '.'; continue; }
    if ((c == 'e' || c == 'E') && digits && !exponent) {
      uint32_t j = i + 1;
      if (j < str->length && (str_at(str, j) == '+' || str_at(str, j) == '-')) j++;
      if (j < str->length && str_at(str, j) >= '0' && str_at(str, j) <= '9') {
        exponent = true;
        buf[n++] = 'e';
        if (str_at(str, i + 1) == '+' || str_at(str, i + 1) == '-') buf[n++] = (char)str_at(str, ++i);
        continue;
      }
    }
    break;
  }
  buf[n] = 0;
  *used = digits ? i : start;
  if (!digits) return NAN;
  return strtod(buf, NULL);
}

NATIVE(parse_float) {
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  uint32_t used;
  return make_number(parse_float_text(as_string(s), &used));
}

void init_number(runtime *rt) {
  value ctor = define_class(rt, "Number", number_ctor, 1, I_NumberPrototype, 0);
  object *c = as_object(ctor), *p = intrinsic(rt, I_NumberPrototype);
  obj_define(rt, c, name_key(rt, "EPSILON"), make_double(DBL_EPSILON), 0);
  obj_define(rt, c, name_key(rt, "MAX_SAFE_INTEGER"), make_double(9007199254740991.0), 0);
  obj_define(rt, c, name_key(rt, "MIN_SAFE_INTEGER"), make_double(-9007199254740991.0), 0);
  obj_define(rt, c, name_key(rt, "MAX_VALUE"), make_double(DBL_MAX), 0);
  obj_define(rt, c, name_key(rt, "MIN_VALUE"), make_double(4.9406564584124654e-324), 0);
  obj_define(rt, c, name_key(rt, "NaN"), make_double(NAN), 0);
  obj_define(rt, c, name_key(rt, "NEGATIVE_INFINITY"), make_double(-INFINITY), 0);
  obj_define(rt, c, name_key(rt, "POSITIVE_INFINITY"), make_double(INFINITY), 0);
  define_native(rt, c, "isFinite", number_is, 1, NI_FINITE);
  define_native(rt, c, "isInteger", number_is, 1, NI_INTEGER);
  define_native(rt, c, "isNaN", number_is, 1, NI_NAN);
  define_native(rt, c, "isSafeInteger", number_is, 1, NI_SAFE);
  value pf = define_native(rt, c, "parseFloat", parse_float, 1, 0);
  value pi = define_native(rt, c, "parseInt", parse_int, 2, 0);
  obj_define(rt, rt->global, name_key(rt, "parseFloat"), pf, P_WRITABLE | P_CONFIGURABLE);
  obj_define(rt, rt->global, name_key(rt, "parseInt"), pi, P_WRITABLE | P_CONFIGURABLE);
  define_native(rt, p, "toExponential", number_to_exponential, 1, 0);
  define_native(rt, p, "toFixed", number_to_fixed, 1, 0);
  define_native(rt, p, "toPrecision", number_to_precision, 1, 0);
  define_native(rt, p, "toString", number_to_string, 1, 0);
  define_native(rt, p, "toLocaleString", number_to_locale_string, 0, 0);
  define_native(rt, p, "valueOf", number_value_of, 0, 0);
}

// ---- Math.
enum { M_ABS, M_ACOS, M_ACOSH, M_ASIN, M_ASINH, M_ATAN, M_ATANH, M_CBRT, M_CEIL, M_COS, M_COSH, M_EXP, M_EXPM1,
       M_FLOOR, M_FROUND, M_LOG, M_LOG1P, M_LOG10, M_LOG2, M_ROUND, M_SIGN, M_SIN, M_SINH, M_SQRT, M_TAN, M_TANH,
       M_TRUNC, M_CLZ32 };

NATIVE(math_unary) {
  value v = ARG(0);
  double x;
  if (is_int(v)) {
    int32_t i = as_int(v);
    switch (MAGIC) {
    case M_ABS: if (i != INT32_MIN) return make_int(i < 0 ? -i : i); break;
    case M_FLOOR: case M_CEIL: case M_ROUND: case M_TRUNC: return v;
    }
    x = i;
  } else if (!to_number(rt, v, &x)) return V_EXCEPTION;
  switch (MAGIC) {
  case M_ABS: return make_number(fabs(x));
  case M_ACOS: return make_number(acos(x));
  case M_ACOSH: return make_number(acosh(x));
  case M_ASIN: return make_number(asin(x));
  case M_ASINH: return make_number(asinh(x));
  case M_ATAN: return make_number(atan(x));
  case M_ATANH: return make_number(atanh(x));
  case M_CBRT: return make_number(cbrt(x));
  case M_CEIL: return make_number(ceil(x));
  case M_COS: return make_number(cos(x));
  case M_COSH: return make_number(cosh(x));
  case M_EXP: return make_number(exp(x));
  case M_EXPM1: return make_number(expm1(x));
  case M_FLOOR: return make_number(floor(x));
  case M_FROUND: return make_number((double)(float)x);
  case M_LOG: return make_number(log(x));
  case M_LOG1P: return make_number(log1p(x));
  case M_LOG10: return make_number(log10(x));
  case M_LOG2: return make_number(log2(x));
  case M_ROUND: {
    if (x != x || isinf(x)) return make_double(x);
    double f = floor(x);
    double r = x - f >= 0.5 ? f + 1 : f;
    if (r == 0 && (x < 0 || (x == 0 && signbit(x)))) return make_double(-0.0);
    return make_number(r);
  }
  case M_SIGN: return x != x ? make_double(NAN) : x > 0 ? make_int(1) : x < 0 ? make_int(-1) : make_double(x);
  case M_SIN: return make_number(sin(x));
  case M_SINH: return make_number(sinh(x));
  case M_SQRT: return make_number(sqrt(x));
  case M_TAN: return make_number(tan(x));
  case M_TANH: return make_number(tanh(x));
  case M_TRUNC: return make_number(trunc(x));
  case M_CLZ32: {
    uint32_t u = (uint32_t)double_to_int32(x);
    int n = 0;
    while (n < 32 && !(u & (0x80000000u >> n))) n++;
    return make_int(n);
  }
  }
  return V_UNDEFINED;
}

NATIVE(math_atan2) {
  double y, x;
  if (!to_number(rt, ARG(0), &y) || !to_number(rt, ARG(1), &x)) return V_EXCEPTION;
  return make_number(atan2(y, x));
}

NATIVE(math_pow) {
  double x, y;
  if (!to_number(rt, ARG(0), &x) || !to_number(rt, ARG(1), &y)) return V_EXCEPTION;
  if (y != y || ((x == 1 || x == -1) && isinf(y))) return make_double(NAN);
  return make_number(pow(x, y));
}

NATIVE(math_imul) {
  int32_t a, b;
  if (!to_int32(rt, ARG(0), &a) || !to_int32(rt, ARG(1), &b)) return V_EXCEPTION;
  return make_int((int32_t)((uint32_t)a * (uint32_t)b));
}

NATIVE(math_min_max) {
  bool max = MAGIC;
  double r = max ? -INFINITY : INFINITY;
  bool all_int = true;
  int32_t ri = 0;
  for (int i = 0; i < argc; i++) {
    double x;
    if (!to_number(rt, argv[i], &x)) return V_EXCEPTION;
    if (!is_int(argv[i])) all_int = false;
    if (x != x) r = NAN;
    else if (r == r) {
      if (max ? (x > r || (x == 0 && r == 0 && !signbit(x))) : (x < r || (x == 0 && r == 0 && signbit(x)))) r = x;
    }
    if (i == 0) ri = is_int(argv[i]) ? as_int(argv[i]) : 0;
  }
  (void)ri, (void)all_int;
  return make_number(r);
}

NATIVE(math_hypot) {
  double sum = 0, largest = 0;
  bool infinite = false, nan = false;
  double values[64];
  int n = argc < 64 ? argc : 64;
  for (int i = 0; i < argc; i++) {
    double x;
    if (!to_number(rt, argv[i], &x)) return V_EXCEPTION;
    if (isinf(x)) infinite = true;
    if (x != x) nan = true;
    if (i < 64) values[i] = fabs(x);
    if (fabs(x) > largest) largest = fabs(x);
  }
  if (infinite) return make_double(INFINITY);
  if (nan) return make_double(NAN);
  if (largest == 0) return make_int(0);
  for (int i = 0; i < n; i++) { double q = values[i] / largest; sum += q * q; }
  return make_number(largest * sqrt(sum));
}

static uint64_t random_state[2];
NATIVE(math_random) {
  uint64_t s1 = random_state[0];
  const uint64_t s0 = random_state[1];
  random_state[0] = s0;
  s1 ^= s1 << 23;
  random_state[1] = s1 ^ s0 ^ (s1 >> 17) ^ (s0 >> 26);
  uint64_t r = random_state[1] + s0;
  return make_double((double)(r >> 11) / 9007199254740992.0);
}

void init_math(runtime *rt) {
  value m = obj_new(rt);
  object *o = as_object(m);
  define_value(rt, rt->global, "Math", m);
  define_tag(rt, o, "Math");
  static const struct { const char *name; double v; } constants[] = {
    { "E", 2.718281828459045 }, { "LN10", 2.302585092994046 }, { "LN2", 0.6931471805599453 },
    { "LOG10E", 0.4342944819032518 }, { "LOG2E", 1.4426950408889634 }, { "PI", 3.141592653589793 },
    { "SQRT1_2", 0.7071067811865476 }, { "SQRT2", 1.4142135623730951 },
  };
  for (size_t i = 0; i < sizeof constants / sizeof *constants; i++) obj_define(rt, o, name_key(rt, constants[i].name), make_double(constants[i].v), 0);
  static const char *const unary[] = { "abs", "acos", "acosh", "asin", "asinh", "atan", "atanh", "cbrt", "ceil", "cos",
                                       "cosh", "exp", "expm1", "floor", "fround", "log", "log1p", "log10", "log2",
                                       "round", "sign", "sin", "sinh", "sqrt", "tan", "tanh", "trunc", "clz32" };
  for (int i = 0; i <= M_CLZ32; i++) define_native(rt, o, unary[i], math_unary, 1, i);
  define_native(rt, o, "atan2", math_atan2, 2, 0);
  define_native(rt, o, "pow", math_pow, 2, 0);
  define_native(rt, o, "imul", math_imul, 2, 0);
  define_native(rt, o, "max", math_min_max, 2, 1);
  define_native(rt, o, "min", math_min_max, 2, 0);
  define_native(rt, o, "hypot", math_hypot, 2, 0);
  define_native(rt, o, "random", math_random, 0, 0);
  random_state[0] = (uint64_t)time(NULL) * 6364136223846793005ull ^ (uint64_t)(uintptr_t)rt;
  random_state[1] = (uint64_t)clock() * 1442695040888963407ull ^ 0x9E3779B97F4A7C15ull;
  if (!random_state[0] && !random_state[1]) random_state[0] = 1;
}
