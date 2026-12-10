// Strings, atoms and the conversions between numbers and text.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"

string *str_alloc(runtime *rt, uint32_t length, bool wide) {
  size_t size = offsetof(string, u) + (size_t)length * (wide ? 2 : 1) + 2;
  // Every caller writes the whole text: only the header and the two terminating bytes are cleared.
  string *s = gc_alloc_filled(rt, C_STRING, size, offsetof(string, u));
  memset((char *)s + size - 2, 0, 2);
  s->length = length;
  if (wide) s->h.bits |= STR_WIDE;
  return s;
}

value str_from_latin1(runtime *rt, const char *bytes, size_t length) {
  string *s = str_alloc(rt, (uint32_t)length, false);
  memcpy(s->u.narrow, bytes, length);
  return cell_value(s);
}

value str_from_ascii(runtime *rt, const char *text) { return str_from_latin1(rt, text, strlen(text)); }

value str_from_units(runtime *rt, const uint16_t *units, size_t length) {
  bool wide = false;
  for (size_t i = 0; i < length && !wide; i++) wide = units[i] > 0xFF;
  string *s = str_alloc(rt, (uint32_t)length, wide);
  if (wide) memcpy(s->u.wide, units, length * 2);
  else for (size_t i = 0; i < length; i++) s->u.narrow[i] = (uint8_t)units[i];
  return cell_value(s);
}

value str_from_utf8(runtime *rt, const char *bytes, size_t length) {
  const uint8_t *b = (const uint8_t *)bytes;
  bool ascii = true;
  for (size_t i = 0; i < length && ascii; i++) ascii = b[i] < 0x80;
  if (ascii) return str_from_latin1(rt, bytes, length);
  builder sb;
  sb_init(&sb);
  static const uint32_t minimum[] = { 0, 0x80, 0x800, 0x10000 };
  for (size_t i = 0; i < length;) {
    uint32_t c = b[i];
    if (c < 0x80) { sb_char(&sb, c), i++; continue; }
    int n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
    uint32_t cp = c & (0x3F >> n);
    bool ok = n && i + (size_t)n < length;
    for (int k = 1; ok && k <= n; k++) {
      if ((b[i + k] & 0xC0) != 0x80) ok = false;
      else cp = cp << 6 | (b[i + k] & 0x3F);
    }
    if (!ok || cp < minimum[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) { sb_char(&sb, 0xFFFD), i++; continue; }
    sb_code_point(&sb, cp);
    i += (size_t)n + 1;
  }
  return sb_finish(rt, &sb);
}

value str_concat(runtime *rt, value a, value b) {
  string *x = as_string(a), *y = as_string(b);
  if (!x->length) return b;
  if (!y->length) return a;
  bool wide = (x->h.bits & STR_WIDE) || (y->h.bits & STR_WIDE);
  string *s = str_alloc(rt, x->length + y->length, wide);
  x = as_string(a), y = as_string(b);
  if (!wide) {
    memcpy(s->u.narrow, x->u.narrow, x->length);
    memcpy(s->u.narrow + x->length, y->u.narrow, y->length);
  } else {
    for (uint32_t i = 0; i < x->length; i++) s->u.wide[i] = str_at(x, i);
    for (uint32_t i = 0; i < y->length; i++) s->u.wide[x->length + i] = str_at(y, i);
  }
  return cell_value(s);
}

value str_slice(runtime *rt, value v, uint32_t start, uint32_t end) {
  string *x = as_string(v);
  if (start == 0 && end == x->length) return v;
  if (start >= end) return ATOM(rt, empty);
  bool wide = false;
  if (x->h.bits & STR_WIDE)
    for (uint32_t i = start; i < end && !wide; i++) wide = x->u.wide[i] > 0xFF;
  string *s = str_alloc(rt, end - start, wide);
  x = as_string(v);
  if (wide) memcpy(s->u.wide, x->u.wide + start, (size_t)(end - start) * 2);
  else if (!(x->h.bits & STR_WIDE)) memcpy(s->u.narrow, x->u.narrow + start, end - start);
  else for (uint32_t i = start; i < end; i++) s->u.narrow[i - start] = (uint8_t)str_at(x, i);
  return cell_value(s);
}

bool str_equal(const string *a, const string *b) {
  if (a == b) return true;
  if (a->length != b->length) return false;
  if ((a->h.bits & STR_ATOM) && (b->h.bits & STR_ATOM)) return false;
  if (a->hash && b->hash && a->hash != b->hash) return false;
  bool aw = a->h.bits & STR_WIDE, bw = b->h.bits & STR_WIDE;
  if (!aw && !bw) return !memcmp(a->u.narrow, b->u.narrow, a->length);
  if (aw && bw) return !memcmp(a->u.wide, b->u.wide, (size_t)a->length * 2);
  for (uint32_t i = 0; i < a->length; i++) if (str_at(a, i) != str_at(b, i)) return false;
  return true;
}

int str_compare(const string *a, const string *b) {
  uint32_t n = a->length < b->length ? a->length : b->length;
  for (uint32_t i = 0; i < n; i++) {
    uint16_t x = str_at(a, i), y = str_at(b, i);
    if (x != y) return x < y ? -1 : 1;
  }
  return a->length < b->length ? -1 : a->length > b->length ? 1 : 0;
}

uint32_t str_hash(string *s) {
  if (s->hash) return s->hash;
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < s->length; i++) h = (h ^ str_at(s, i)) * 16777619u;
  return s->hash = h ? h : 1;
}

int64_t str_index_of(const string *s, const string *needle, uint32_t from) {
  if (needle->length == 0) return from <= s->length ? from : -1;
  if (needle->length > s->length) return -1;
  uint16_t first = str_at(needle, 0);
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
  // In a one-byte string, the first character found by the vector scan (simd_x64.c, simd_arm64.c), the rest compared
  // after.
  if (!(s->h.bits & STR_WIDE) && first < 256) {
#if defined(__x86_64__) || defined(_M_X64)
    extern int64_t x64_find_byte(const uint8_t *p, size_t n, uint8_t c);
    int64_t (*find_byte)(const uint8_t *, size_t, uint8_t) = x64_find_byte;
#else
    extern int64_t arm64_find_byte(const uint8_t *p, size_t n, uint8_t c);
    int64_t (*find_byte)(const uint8_t *, size_t, uint8_t) = arm64_find_byte;
#endif
    const uint8_t *p = s->u.narrow;
    uint32_t last = s->length - needle->length;  // the last place a match can start
    for (uint32_t i = from; i <= last;) {
      int64_t at = find_byte(p + i, last - i + 1, (uint8_t)first);
      if (at < 0) return -1;
      i += (uint32_t)at;
      uint32_t k = 1;
      while (k < needle->length && p[i + k] == str_at(needle, k)) k++;
      if (k == needle->length) return i;
      i++;
    }
    return -1;
  }
#endif
  for (uint32_t i = from; i + needle->length <= s->length; i++) {
    if (str_at(s, i) != first) continue;
    uint32_t k = 1;
    while (k < needle->length && str_at(s, i + k) == str_at(needle, k)) k++;
    if (k == needle->length) return i;
  }
  return -1;
}

char *str_to_utf8(const string *s, size_t *length) {
  char *out = malloc((size_t)s->length * 3 + 1);
  if (!out) abort();
  size_t n = 0;
  for (uint32_t i = 0; i < s->length; i++) {
    uint32_t c = str_at(s, i);
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s->length) {
      uint32_t d = str_at(s, i + 1);
      if (d >= 0xDC00 && d <= 0xDFFF) c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00), i++;
      else c = 0xFFFD;
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = 0xFFFD;
    }
    if (c < 0x80) out[n++] = (char)c;
    else if (c < 0x800) out[n++] = (char)(0xC0 | c >> 6), out[n++] = (char)(0x80 | (c & 0x3F));
    else if (c < 0x10000)
      out[n++] = (char)(0xE0 | c >> 12), out[n++] = (char)(0x80 | (c >> 6 & 0x3F)), out[n++] = (char)(0x80 | (c & 0x3F));
    else
      out[n++] = (char)(0xF0 | c >> 18), out[n++] = (char)(0x80 | (c >> 12 & 0x3F)),
      out[n++] = (char)(0x80 | (c >> 6 & 0x3F)), out[n++] = (char)(0x80 | (c & 0x3F));
  }
  out[n] = 0;
  if (length) *length = n;
  return out;
}

// A canonical array index: "0", or digits without a leading zero, below 2^32 - 1.
bool str_is_index(const string *s, uint32_t *index) {
  if (!s->length || s->length > 10) return false;
  uint16_t first = str_at(s, 0);
  if (first < '0' || first > '9' || (first == '0' && s->length > 1)) return false;
  uint64_t v = 0;
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (c < '0' || c > '9') return false;
    v = v * 10 + (c - '0');
  }
  if (v >= 4294967295u) return false;
  *index = (uint32_t)v;
  return true;
}

// ---- Numbers to text, as Number::toString defines it: the shortest digits that read back to the same number
// (dtoa.c).
// d's text as Number::toString writes it, into out; its length.
size_t number_text(double d, char out[40]) {
  if (d != d) return memcpy(out, "NaN", 3), 3;
  if (d == 0) return out[0] = '0', 1;
  if (isinf(d)) return d < 0 ? (memcpy(out, "-Infinity", 9), 9) : (memcpy(out, "Infinity", 8), 8);
  if (d >= -2147483648.0 && d <= 2147483647.0 && (double)(int32_t)d == d) {
    int32_t i = (int32_t)d;
    uint32_t u = i < 0 ? 0u - (uint32_t)i : (uint32_t)i;
    char reversed[12];
    int k = 0, o = 0;
    do reversed[k++] = (char)('0' + u % 10), u /= 10; while (u);
    if (i < 0) out[o++] = '-';
    while (k) out[o++] = reversed[--k];
    return (size_t)o;
  }
  // A short decimal fraction, |d| < 2^30 with at most 6 digits after the point: the fewest digits m / 10^k that
  // give d back (one division, exact to the rounding, is the check). Below 2^30 a double's spacing is under 10^-6, so
  // at most one m of k digits gives d back, and the first k that does is the shortest (Number::toString's digits).
  // An m ending in 0 means a shorter one was missed: the general path decides.
  double a = fabs(d);
  if (a < 1073741824.0 && a >= 1e-6) {
    static const double tens[] = { 1, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6 };
    static const uint32_t itens[] = { 1, 10, 100, 1000, 10000, 100000, 1000000 };
    for (int k = 1; k <= 6; k++) {
      uint64_t m = (uint64_t)(a * tens[k] + 0.5);
      if ((double)m / tens[k] != a) continue;
      if (m % 10 == 0) break;
      uint64_t whole = m / itens[k];
      uint32_t frac = (uint32_t)(m % itens[k]);
      char reversed[12];
      int r = 0, o = 0;
      do reversed[r++] = (char)('0' + whole % 10), whole /= 10; while (whole);
      if (d < 0) out[o++] = '-';
      while (r) out[o++] = reversed[--r];
      out[o++] = '.';
      for (int i = k - 1; i >= 0; i--) out[o + i] = (char)('0' + frac % 10), frac /= 10;
      return (size_t)(o + k);
    }
  }
  // Fixed-size copies (inlined; never a memcpy call) over a buffer longer than any digits: out has 40 bytes, and
  // no case writes past 36.
  char digits[40];
  int exponent, k = number_shortest(fabs(d), digits, &exponent), n = exponent + 1, o = 0;
  if (d < 0) out[o++] = '-';
  if (k <= n && n <= 21) {
    memcpy(out + o, digits, 17), o += k;
    memset(out + o, '0', 21), o += n - k;
  } else if (0 < n && n <= 21) {
    memcpy(out + o, digits, 17), o += n;
    out[o++] = '.';
    memcpy(out + o, digits + n, 17), o += k - n;
  } else if (-6 < n && n <= 0) {
    out[o++] = '0', out[o++] = '.';
    memset(out + o, '0', 8), o += -n;
    memcpy(out + o, digits, 17), o += k;
  } else {
    out[o++] = digits[0];
    if (k > 1) out[o++] = '.', memcpy(out + o, digits + 1, 17), o += k - 1;
    int e = n - 1;
    out[o++] = 'e', out[o++] = e < 0 ? '-' : '+';
    if (e < 0) e = -e;
    if (e >= 100) out[o++] = (char)('0' + e / 100);
    if (e >= 10) out[o++] = (char)('0' + e / 10 % 10);
    out[o++] = (char)('0' + e % 10);
  }
  return (size_t)o;
}

value str_from_number(runtime *rt, double d) {
  if (d >= -2147483648.0 && d <= 2147483647.0 && (double)(int32_t)d == d && d != 0) return str_from_int(rt, (int32_t)d);
  char out[40];
  size_t n = number_text(d, out);
  return str_from_latin1(rt, out, n);
}

value str_from_int(runtime *rt, int64_t i) {
  // Digits from the right, as JavaScriptCore's int-to-string: no formatter.
  char text[24], *p = text + sizeof text;
  uint64_t u = i < 0 ? 0 - (uint64_t)i : (uint64_t)i;
  do *--p = (char)('0' + u % 10); while (u /= 10);
  if (i < 0) *--p = '-';
  return str_from_latin1(rt, p, (size_t)(text + sizeof text - p));
}

// Number.prototype.toString(radix) for radix other than 10, as V8 and JavaScriptCore write it.
value str_from_radix(runtime *rt, double d, int radix) {
  if (d != d) return str_from_ascii(rt, "NaN");
  if (isinf(d)) return str_from_ascii(rt, d < 0 ? "-Infinity" : "Infinity");
  static const char chars[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  enum { SIZE = 2200 };
  char buffer[SIZE];
  int integer_cursor = SIZE / 2, fraction_cursor = integer_cursor;
  bool negative = d < 0;
  if (negative) d = -d;
  double integer = floor(d), fraction = d - integer;
  double delta = 0.5 * (nextafter(d, INFINITY) - d);
  if (delta < nextafter(0.0, 1.0)) delta = nextafter(0.0, 1.0);
  if (fraction >= delta) {
    buffer[fraction_cursor++] = '.';
    do {
      fraction *= radix, delta *= radix;
      int digit = (int)fraction;
      buffer[fraction_cursor++] = chars[digit];
      fraction -= digit;
      if ((fraction > 0.5 || (fraction == 0.5 && (digit & 1))) && fraction + delta > 1) {
        for (;;) {
          fraction_cursor--;
          if (fraction_cursor == SIZE / 2) { integer += 1; break; }
          char c = buffer[fraction_cursor];
          digit = c > '9' ? c - 'a' + 10 : c - '0';
          if (digit + 1 < radix) { buffer[fraction_cursor++] = chars[digit + 1]; break; }
        }
        break;
      }
    } while (fraction >= delta && fraction_cursor < SIZE - 2);
  }
  while (integer / radix >= 9007199254740992.0) integer /= radix, buffer[--integer_cursor] = '0';
  do {
    double remainder = fmod(integer, radix);
    buffer[--integer_cursor] = chars[(int)remainder];
    integer = (integer - remainder) / radix;
  } while (integer > 0 && integer_cursor > 1);
  if (negative) buffer[--integer_cursor] = '-';
  return str_from_latin1(rt, buffer + integer_cursor, (size_t)(fraction_cursor - integer_cursor));
}

static bool js_space(uint32_t c) {
  return c == 9 || c == 10 || c == 11 || c == 12 || c == 13 || c == 32 || c == 0xA0 || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F ||
         c == 0x3000 || c == 0xFEFF;
}

// StringToNumber.
double str_to_number(const string *s) {
  uint32_t start = 0, end = s->length;
  while (start < end && js_space(str_at(s, start))) start++;
  while (end > start && js_space(str_at(s, end - 1))) end--;
  if (start == end) return 0;
  uint32_t n = end - start;
  if (n > 2 && str_at(s, start) == '0') {
    uint16_t p = str_at(s, start + 1) | 0x20;
    int base = p == 'x' ? 16 : p == 'o' ? 8 : p == 'b' ? 2 : 0;
    if (base) {
      double v = 0;
      for (uint32_t i = start + 2; i < end; i++) {
        uint16_t c = str_at(s, i);
        int digit = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'z' ? (c | 0x20) - 'a' + 10 : 99;
        if (digit >= base) return NAN;
        v = v * base + digit;
      }
      return v;
    }
  }
  char small[128], *text = n < sizeof small ? small : malloc(n + 1);
  uint32_t i = 0, k = start;
  for (; k < end; k++) {
    uint16_t c = str_at(s, k);
    if (c > 0x7F) break;
    text[i++] = (char)c;
  }
  text[i] = 0;
  double result = NAN;
  if (k == end) {
    const char *t = text;
    bool negative = *t == '-';
    if (*t == '+' || *t == '-') t++;
    if (!strcmp(t, "Infinity")) {
      result = negative ? -INFINITY : INFINITY;
    } else {
      // A StrDecimalLiteral: digits, an optional fraction, an optional exponent; nothing else.
      const char *q = t;
      bool digits = false;
      while (*q >= '0' && *q <= '9') q++, digits = true;
      if (*q == '.') { q++; while (*q >= '0' && *q <= '9') q++, digits = true; }
      if (digits && (*q == 'e' || *q == 'E')) {
        q++;
        if (*q == '+' || *q == '-') q++;
        if (!(*q >= '0' && *q <= '9')) digits = false;
        while (*q >= '0' && *q <= '9') q++;
      }
      if (digits && !*q) result = strtod(text, NULL);
    }
  }
  if (text != small) free(text);
  return result;
}

// ---- Atoms.
static void atom_table_insert(runtime *rt, string *s) {
  if ((rt->atom_count + 1) * 2 > rt->atom_size) {
    string **old = rt->atom_table;
    size_t old_size = rt->atom_size;
    rt->atom_size = old_size ? old_size * 2 : 1024;
    rt->atom_table = calloc(rt->atom_size, sizeof *rt->atom_table);
    rt->atom_count = 0;
    for (size_t i = 0; i < old_size; i++) if (old[i]) atom_table_insert(rt, old[i]);
    free(old);
  }
  size_t mask = rt->atom_size - 1, i = str_hash(s) & mask;
  while (rt->atom_table[i]) i = (i + 1) & mask;
  rt->atom_table[i] = s, rt->atom_count++;
}

string *atom_intern(runtime *rt, string *s) {
  if (s->h.bits & STR_ATOM) return s;
  if (rt->atom_size) {
    size_t mask = rt->atom_size - 1, i = str_hash(s) & mask;
    while (rt->atom_table[i]) {
      string *a = rt->atom_table[i];
      if (a->hash == s->hash && a->length == s->length) {
        bool same = true;
        for (uint32_t k = 0; k < s->length && same; k++) same = str_at(a, k) == str_at(s, k);
        if (same) return a;
      }
      i = (i + 1) & mask;
    }
  }
  s->h.bits |= STR_ATOM;
  uint32_t index;
  if (str_is_index(s, &index)) s->h.bits |= STR_INDEX, s->index = index;
  atom_table_insert(rt, s);
  return s;
}

key atom_from_ascii(runtime *rt, const char *text) { return key_from_string(rt, str_from_ascii(rt, text)); }

key key_from_string(runtime *rt, value v) {
  string *s = as_string(v);
  if (s->h.bits & STR_ATOM) return (s->h.bits & STR_INDEX) ? index_key(s->index) : v;
  uint32_t index;
  if (str_is_index(s, &index)) return index_key(index);
  return cell_value(atom_intern(rt, s));
}

value key_to_value(runtime *rt, key k) { return key_is_index(k) ? str_from_int(rt, key_index(k)) : k; }

void atoms_sweep(runtime *rt) {
  size_t live = 0;
  for (size_t i = 0; i < rt->atom_size; i++)
    if (rt->atom_table[i] && rt->atom_table[i]->h.marked) live++;
  string **old = rt->atom_table;
  size_t old_size = rt->atom_size;
  rt->atom_size = 1024;
  while (rt->atom_size < live * 2 + 2) rt->atom_size *= 2;
  rt->atom_table = calloc(rt->atom_size, sizeof *rt->atom_table);
  rt->atom_count = 0;
  for (size_t i = 0; i < old_size; i++)
    if (old[i] && old[i]->h.marked) atom_table_insert(rt, old[i]);
  free(old);
}

void atoms_init(runtime *rt) {
  static const char *const texts[A_COUNT] = {
#define ATOM_TEXT(name, text) text,
    ATOMS(ATOM_TEXT)
#undef ATOM_TEXT
  };
  for (int i = 0; i < A_COUNT; i++) rt->atoms[i] = as_string(cell_value(atom_intern(rt, as_string(str_from_ascii(rt, texts[i])))));
}

// ---- Builders.
void sb_init(builder *b) { memset(b, 0, sizeof *b); }

static void sb_grow(builder *b, uint32_t more) {
  if (b->length + more <= b->capacity) return;
  uint32_t capacity = b->capacity ? b->capacity : 32;
  while (capacity < b->length + more) capacity *= 2;
  if (b->wide) b->units = realloc(b->units, (size_t)capacity * 2);
  else b->narrow = realloc(b->narrow, capacity);
  if (!(b->wide ? (void *)b->units : (void *)b->narrow)) abort();
  b->capacity = capacity;
}

static void sb_widen(builder *b) {
  uint16_t *units = malloc((size_t)(b->capacity ? b->capacity : 32) * 2);
  if (!units) abort();
  for (uint32_t i = 0; i < b->length; i++) units[i] = b->narrow[i];
  free(b->narrow);
  b->narrow = NULL, b->units = units, b->wide = true;
  if (!b->capacity) b->capacity = 32;
}

void sb_char(builder *b, uint32_t unit) {
  if (unit > 0xFF && !b->wide) sb_widen(b);
  sb_grow(b, 1);
  if (b->wide) b->units[b->length++] = (uint16_t)unit;
  else b->narrow[b->length++] = (uint8_t)unit;
}

void sb_code_point(builder *b, uint32_t cp) {
  if (cp >= 0x10000) cp -= 0x10000, sb_char(b, 0xD800 + (cp >> 10)), sb_char(b, 0xDC00 + (cp & 0x3FF));
  else sb_char(b, cp);
}

void sb_reserve(builder *b, uint32_t more) { sb_grow(b, more); }

void sb_bytes(builder *b, const char *text, size_t n) {
  sb_grow(b, (uint32_t)n);
  if (!b->wide) memcpy(b->narrow + b->length, text, n), b->length += (uint32_t)n;
  else for (size_t i = 0; i < n; i++) b->units[b->length++] = (uint8_t)text[i];
}

void sb_ascii(builder *b, const char *text) { sb_bytes(b, text, strlen(text)); }

void sb_slice(builder *b, const string *s, uint32_t start, uint32_t end) {
  if (end <= start) return;
  if ((s->h.bits & STR_WIDE) && !b->wide) {
    for (uint32_t i = start; i < end; i++) if (s->u.wide[i] > 0xFF) { sb_widen(b); break; }
  }
  sb_grow(b, end - start);
  if (b->wide) {
    for (uint32_t i = start; i < end; i++) b->units[b->length++] = str_at(s, i);
  } else if (!(s->h.bits & STR_WIDE)) {
    memcpy(b->narrow + b->length, s->u.narrow + start, end - start), b->length += end - start;
  } else {
    for (uint32_t i = start; i < end; i++) b->narrow[b->length++] = (uint8_t)s->u.wide[i];
  }
}

void sb_string(builder *b, const string *s) { sb_slice(b, s, 0, s->length); }

value sb_finish(runtime *rt, builder *b) {
  value v;
  if (b->wide) {
    bool wide = false;
    for (uint32_t i = 0; i < b->length && !wide; i++) wide = b->units[i] > 0xFF;
    string *s = str_alloc(rt, b->length, wide);
    if (wide) memcpy(s->u.wide, b->units, (size_t)b->length * 2);
    else for (uint32_t i = 0; i < b->length; i++) s->u.narrow[i] = (uint8_t)b->units[i];
    v = cell_value(s);
  } else {
    string *s = str_alloc(rt, b->length, false);
    if (b->length) memcpy(s->u.narrow, b->narrow, b->length);
    v = cell_value(s);
  }
  sb_free(b);
  return v;
}

void sb_free(builder *b) {
  free(b->units), free(b->narrow);
  memset(b, 0, sizeof *b);
}
