// JSON: parse and stringify.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "builtins.h"

// ---- Parsing, over a string's code units.
typedef struct { runtime *rt; const string *s; uint32_t at; const uint8_t *narrow; } reader;  // narrow: an 8-bit text's bytes

// The code unit at i: an 8-bit text's byte read straight, as JavaScriptCore's LiteralParser reads its characters.
static inline uint16_t char_at(const reader *r, uint32_t i) { return r->narrow ? r->narrow[i] : r->s->u.wide[i]; }

static value parse_error(reader *r, const char *what) {
  if (r->at >= r->s->length) return throw_error(r->rt, E_SYNTAX, "JSON Parse error: %s", "Unexpected EOF");
  return throw_error(r->rt, E_SYNTAX, "JSON Parse error: %s", what);
}

static void skip_space(reader *r) {
  while (r->at < r->s->length) {
    uint16_t c = char_at(r, r->at);
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
    r->at++;
  }
}

static value parse_value(reader *r, int depth);

static value parse_string(reader *r) {
  const string *s = r->s;
  r->at++;  // the opening quote
  uint32_t start = r->at;
  while (r->at < s->length) {  // no escapes: a slice
    uint16_t c = char_at(r, r->at);
    if (c == '"') {
      value v = str_slice(r->rt, cell_value(s), start, r->at);
      r->at++;
      return v;
    }
    if (c == '\\') break;
    if (c < 0x20) return parse_error(r, "Unterminated string");
    r->at++;
  }
  builder b;
  sb_init(&b);
  sb_slice(&b, s, start, r->at);
  while (r->at < s->length) {
    uint16_t c = str_at(s, r->at++);
    if (c == '"') return sb_finish(r->rt, &b);
    if (c < 0x20) { sb_free(&b); return parse_error(r, "Unterminated string"); }
    if (c != '\\') { sb_char(&b, c); continue; }
    if (r->at >= s->length) break;
    uint16_t e = str_at(s, r->at++);
    switch (e) {
    case '"': sb_char(&b, '"'); break;
    case '\\': sb_char(&b, '\\'); break;
    case '/': sb_char(&b, '/'); break;
    case 'b': sb_char(&b, 8); break;
    case 'f': sb_char(&b, 12); break;
    case 'n': sb_char(&b, 10); break;
    case 'r': sb_char(&b, 13); break;
    case 't': sb_char(&b, 9); break;
    case 'u': {
      uint32_t u = 0;
      for (int i = 0; i < 4; i++) {
        if (r->at >= s->length) { sb_free(&b); return parse_error(r, "Invalid escape"); }
        uint16_t h = str_at(s, r->at++);
        int d = h >= '0' && h <= '9' ? h - '0' : (h | 32) >= 'a' && (h | 32) <= 'f' ? (h | 32) - 'a' + 10 : -1;
        if (d < 0) { sb_free(&b); return parse_error(r, "Invalid escape"); }
        u = u * 16 + (uint32_t)d;
      }
      sb_char(&b, (uint16_t)u);
      break;
    }
    default: sb_free(&b); return parse_error(r, "Invalid escape character");
    }
  }
  sb_free(&b);
  return parse_error(r, "Unterminated string");
}

// An object's key: through the runtime's cache of recent keys when it has no escapes, matched against the text
// itself, so a key seen before is neither copied nor interned again (as JavaScriptCore's JSONAtomStringCache).
static value parse_key(reader *r) {
  const string *s = r->s;
  uint32_t start = r->at + 1, end = start;
  if (!(s->h.bits & STR_WIDE)) {
    const uint8_t *c = s->u.narrow;
    while (end < s->length && c[end] != '"' && c[end] != '\\' && c[end] >= 0x20) end++;
    uint32_t n = end - start;
    if (end < s->length && c[end] == '"' && n && n <= 32) {
      uint32_t slot = (c[start] * 31u + c[end - 1] * 7u + n) & 255;
      value hit = r->rt->json_keys[slot];
      if (hit) {
        const string *k = as_string(hit);
        if (k->length == n && !(k->h.bits & STR_WIDE) && !memcmp(k->u.narrow, c + start, n)) { r->at = end + 1; return hit; }
      }
      value k = key_from_string(r->rt, str_slice(r->rt, cell_value(s), start, end));
      if (is_string(k)) r->rt->json_keys[slot] = k;
      r->at = end + 1;
      return k;
    }
  }
  value k = parse_string(r);
  return k == V_EXCEPTION ? k : key_from_string(r->rt, k);
}

// A lexical error: its message stands even at the end of the text.
static value lex_error(reader *r, const char *what) { return throw_error(r->rt, E_SYNTAX, "JSON Parse error: %s", what); }

static value parse_number(reader *r) {
  const string *s = r->s;
  // An 8-bit text's plain number, read in place (JavaScriptCore's LiteralParser works on the characters directly):
  // up to 18 significant digits, a fraction, no exponent. Anything else takes the general path below.
  if (!(s->h.bits & STR_WIDE)) {
    const uint8_t *p = s->u.narrow + r->at, *end = s->u.narrow + s->length;
    bool negative = *p == '-';
    p += negative;
    if (p < end && *p >= '0' && *p <= '9' && !(*p == '0' && p + 1 < end && p[1] >= '0' && p[1] <= '9')) {
      uint64_t m = 0;
      int digits = 0, scale = 0;
      for (; p < end && *p >= '0' && *p <= '9'; p++) { m = m * 10 + (uint64_t)(*p - '0'); if (m) digits++; }
      bool fraction = p < end && *p == '.';
      if (fraction) {
        const uint8_t *first = ++p;
        for (; p < end && *p >= '0' && *p <= '9'; p++) { m = m * 10 + (uint64_t)(*p - '0'); if (m) digits++; scale--; }
        if (p == first) fraction = false, digits = 99;  // "1.": the general path names the error
      }
      if (digits <= 18 && scale >= -22 && (p == end || (*p | 32) != 'e') && m <= ((uint64_t)1 << 53)) {
        r->at = (uint32_t)(p - s->u.narrow);
        if (!fraction && !negative && m <= 0x7FFFFFFF) return make_int((int32_t)m);
        if (!fraction && negative && m && m <= 0x80000000u) return make_int((int32_t)(0 - (int64_t)m));
        static const double tens[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14,
                                       1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
        double d = (double)m / tens[-scale];
        return make_number(negative ? -d : d);
      }
    }
  }
  char buf[400];
  int n = 0;
  if (str_at(s, r->at) == '-') buf[n++] = '-', r->at++;
  if (r->at >= s->length) return lex_error(r, "Invalid number");
  uint16_t c = str_at(s, r->at);
  if (c == '0') buf[n++] = '0', r->at++;
  else if (c >= '1' && c <= '9') {
    while (r->at < s->length && (c = str_at(s, r->at)) >= '0' && c <= '9') { if (n < 390) buf[n++] = (char)c; r->at++; }
  } else return lex_error(r, "Invalid number");
  bool integral = true;
  if (r->at < s->length && str_at(s, r->at) == '.') {
    integral = false;
    buf[n++] = '.', r->at++;
    if (r->at >= s->length || str_at(s, r->at) < '0' || str_at(s, r->at) > '9') return lex_error(r, "Invalid digits after decimal point");
    while (r->at < s->length && (c = str_at(s, r->at)) >= '0' && c <= '9') { if (n < 390) buf[n++] = (char)c; r->at++; }
  }
  if (r->at < s->length && (str_at(s, r->at) | 32) == 'e') {
    integral = false;
    buf[n++] = 'e', r->at++;
    if (r->at < s->length && (str_at(s, r->at) == '+' || str_at(s, r->at) == '-')) buf[n++] = (char)str_at(s, r->at++);
    if (r->at >= s->length || str_at(s, r->at) < '0' || str_at(s, r->at) > '9')
      return lex_error(r, "Exponent symbols should be followed by an optional '+' or '-' and then by at least one number");
    while (r->at < s->length && (c = str_at(s, r->at)) >= '0' && c <= '9') { if (n < 395) buf[n++] = (char)c; r->at++; }
  }
  buf[n] = 0;
  // Exact without strtod when the digits fit 2^53 and the power of ten is exact (Clinger's fast path).
  static const double powers[] = { 1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                                   1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22 };
  bool negative = buf[0] == '-';
  uint64_t m = 0;
  int digits = 0, scale = 0, e = 0;
  const char *q = buf + negative;
  for (; *q >= '0' && *q <= '9'; q++) if (m || *q != '0') m = m * 10 + (uint64_t)(*q - '0'), digits++;
  if (*q == '.') for (q++; *q >= '0' && *q <= '9'; q++) { if (m || *q != '0') m = m * 10 + (uint64_t)(*q - '0'), digits++; scale--; if (digits > 18) break; }
  if (*q == 'e' || *q == 'E') {
    q++;
    bool down = *q == '-';
    if (*q == '+' || *q == '-') q++;
    for (; *q >= '0' && *q <= '9' && e < 10000; q++) e = e * 10 + (*q - '0');
    if (down) e = -e;
  }
  if (!*q && digits <= 18 && m <= ((uint64_t)1 << 53)) {
    int p = scale + e;
    if (!negative && integral && m <= 0x7FFFFFFF) return make_int((int32_t)m);
    if (negative && integral && m && m <= 0x80000000u) return make_int((int32_t)(0 - (int64_t)m));
    if (p >= -22 && p <= 22) {
      double d = p >= 0 ? (double)m * powers[p] : (double)m / powers[-p];
      return make_number(negative ? -d : d);
    }
  }
  return make_number(strtod(buf, NULL));
}

static bool literal(reader *r, const char *word) {
  for (uint32_t i = 0; word[i]; i++)
    if (r->at + i >= r->s->length || str_at(r->s, r->at + i) != (uint16_t)word[i]) return false;
  r->at += (uint32_t)strlen(word);
  return true;
}

static value parse_value(reader *r, int depth) {
  if (depth > 4000) return throw_error(r->rt, E_RANGE, "Maximum call stack size exceeded.");
  skip_space(r);
  if (r->at >= r->s->length) return parse_error(r, "Unexpected EOF");
  runtime *rt = r->rt;
  uint16_t c = char_at(r, r->at);
  switch (c) {
  case '"': return parse_string(r);
  case '{': {
    r->at++;
    value o = obj_new(rt);
    skip_space(r);
    if (r->at < r->s->length && char_at(r, r->at) == '}') { r->at++; return o; }
    for (bool first = true;; first = false) {
      skip_space(r);
      if (r->at >= r->s->length) return parse_error(r, "Unexpected EOF");
      if (char_at(r, r->at) != '"') return parse_error(r, first ? "Expected '}'" : "Property name must be a string literal");
      value k = parse_key(r);
      if (k == V_EXCEPTION) return k;
      skip_space(r);
      if (r->at >= r->s->length || char_at(r, r->at) != ':') return parse_error(r, "Expected ':' before value in object property definition");
      r->at++;
      value v = parse_value(r, depth + 1);
      if (v == V_EXCEPTION) return v;
      obj_define(rt, as_object(o), k, v, P_DEFAULT);
      skip_space(r);
      if (r->at >= r->s->length) return parse_error(r, "Unexpected EOF");
      c = char_at(r, r->at++);
      if (c == '}') return o;
      if (c != ',') return parse_error(r, "Expected '}'");
    }
  }
  case '[': {
    r->at++;
    skip_space(r);
    if (r->at < r->s->length && char_at(r, r->at) == ']') { r->at++; return array_new(rt, 0); }
    // The first values gathered here (on the C stack, which the collector scans) and the array made once with
    // its length, as JavaScriptCore's parser fills a vector before making the array; a longer one then grows.
    value first[64];
    uint32_t n = 0;
    value a = 0;
    for (;;) {
      value v = parse_value(r, depth + 1);
      if (v == V_EXCEPTION) return v;
      if (!a && n < 64) first[n++] = v;
      else {
        if (!a) a = array_from(rt, first, n);
        object *ao = as_object(a);
        if (ao->length == ao->capacity && !elements_reserve(rt, ao, ao->capacity * 2)) return V_EXCEPTION;  // doubling
        array_push(rt, ao, v);
      }
      skip_space(r);
      if (r->at >= r->s->length) return parse_error(r, "Unexpected EOF");
      c = char_at(r, r->at++);
      if (c == ']') return a ? a : array_from(rt, first, n);
      if (c != ',') return parse_error(r, "Expected ']'");
      skip_space(r);
      if (r->at < r->s->length && char_at(r, r->at) == ']') return parse_error(r, "Unexpected comma at the end of array expression");
    }
  }
  case 't': if (literal(r, "true")) return V_TRUE; break;
  case 'f': if (literal(r, "false")) return V_FALSE; break;
  case 'n': if (literal(r, "null")) return V_NULL; break;
  default:
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number(r);
  }
  // Not a value: named as JavaScriptCore's lexer names it.
  switch (c) {
  case ']': case '}': case ':': case ')': case ',': case '.': case '=': case ';': {
    char what[24];
    snprintf(what, sizeof what, "Unexpected token '%c'", (char)c);
    return parse_error(r, what);
  }
  }
  if ((c | 32) >= 'a' && (c | 32) <= 'z') return parse_error(r, "Unexpected identifier");
  if (c == '_' || c == '$' || c >= 0x80) return parse_error(r, "Unexpected identifier");
  char what[40];
  if (c < 0x80) snprintf(what, sizeof what, "Unrecognized token '%c'", (char)c);
  else snprintf(what, sizeof what, "Unrecognized token");
  return parse_error(r, what);
}

static value internalize(runtime *rt, value holder, key k, value reviver) {
  value v = obj_get(rt, holder, k);
  if (v == V_EXCEPTION) return v;
  if (is_object(v)) {
    bool ok;
    if (is_array(rt, v, &ok)) {
      double len = length_of(rt, v, &ok);
      if (!ok) return V_EXCEPTION;
      for (double i = 0; i < len; i++) {
        value e = internalize(rt, v, index_key((uint32_t)i), reviver);
        if (e == V_EXCEPTION) return e;
        if (e == V_UNDEFINED) { if (obj_delete(rt, as_object(v), index_key((uint32_t)i), false) < 0) return V_EXCEPTION; }
        else obj_define(rt, as_object(v), index_key((uint32_t)i), e, P_DEFAULT);
      }
    } else {
      if (!ok) return V_EXCEPTION;
      value keys = obj_own_keys(rt, as_object(v), KEYS_STRINGS | KEYS_ENUMERABLE);
      if (keys == V_EXCEPTION) return keys;
      object *ks = as_object(keys);
      for (uint32_t i = 0; i < ks->length; i++) {
        key kk = to_key(rt, ks->elements[i]);
        value e = internalize(rt, v, kk, reviver);
        if (e == V_EXCEPTION) return e;
        if (e == V_UNDEFINED) { if (obj_delete(rt, as_object(v), kk, false) < 0) return V_EXCEPTION; }
        else obj_define(rt, as_object(v), kk, e, P_DEFAULT);
      }
    }
  }
  value args[2] = { key_to_value(rt, k), v };
  return call(rt, reviver, holder, 2, args);
}

value json_parse(runtime *rt, value text, value reviver) {
  value s = to_string(rt, text);
  if (s == V_EXCEPTION) return s;
  reader r = { rt, as_string(s), 0, (as_string(s)->h.bits & STR_WIDE) ? NULL : as_string(s)->u.narrow };
  value v = parse_value(&r, 0);
  if (v == V_EXCEPTION) return v;
  skip_space(&r);
  if (r.at < r.s->length) return parse_error(&r, "Unable to parse JSON string");
  if (is_callable(reviver)) {
    value root = obj_new(rt);
    obj_define(rt, as_object(root), ATOM(rt, empty), v, P_DEFAULT);
    return internalize(rt, root, ATOM(rt, empty), reviver);
  }
  return v;
}

// ---- Stringify.
typedef struct {
  runtime *rt;
  builder out;
  value replacer;   // a function, or undefined
  value allow;      // an array of property-name strings, or undefined
  value gap;        // a string
  value indent;     // a string
  value stack[512];
  int depth;
} writer;

static void quote(builder *b, const string *s) {
  sb_char(b, '"');
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    switch (c) {
    case '"': sb_ascii(b, "\\\""); continue;
    case '\\': sb_ascii(b, "\\\\"); continue;
    case '\b': sb_ascii(b, "\\b"); continue;
    case '\f': sb_ascii(b, "\\f"); continue;
    case '\n': sb_ascii(b, "\\n"); continue;
    case '\r': sb_ascii(b, "\\r"); continue;
    case '\t': sb_ascii(b, "\\t"); continue;
    }
    bool lone = false;
    if (c >= 0xD800 && c <= 0xDBFF) {
      if (i + 1 < s->length && str_at(s, i + 1) >= 0xDC00 && str_at(s, i + 1) <= 0xDFFF) {
        sb_char(b, c), sb_char(b, str_at(s, ++i));
        continue;
      }
      lone = true;
    } else if (c >= 0xDC00 && c <= 0xDFFF) {
      lone = true;
    }
    if (c < 0x20 || lone) {
      char hex[8];
      snprintf(hex, sizeof hex, "\\u%04x", c);
      sb_ascii(b, hex);
      continue;
    }
    sb_char(b, c);
  }
  sb_char(b, '"');
}

static int write_value(writer *w, value holder, key k, value v);

static void newline(writer *w) {
  if (!as_string(w->gap)->length) return;
  sb_char(&w->out, '\n');
  sb_string(&w->out, as_string(w->indent));
}

static bool enter(writer *w, value v) {
  for (int i = 0; i < w->depth; i++)
    if (w->stack[i] == v) { throw_error(w->rt, E_TYPE, "JSON.stringify cannot serialize cyclic structures."); return false; }
  if (w->depth >= 512) { throw_error(w->rt, E_RANGE, "Maximum call stack size exceeded."); return false; }
  w->stack[w->depth++] = v;
  return true;
}

static value deeper(writer *w) {
  if (!as_string(w->gap)->length) return w->indent;
  return str_concat(w->rt, w->indent, w->gap);
}

static bool write_object(writer *w, value v) {
  runtime *rt = w->rt;
  if (!enter(w, v)) return false;
  value saved = w->indent;
  w->indent = deeper(w);
  value keys = w->allow;
  if (keys == V_UNDEFINED) {
    keys = obj_own_keys(rt, as_object(v), KEYS_STRINGS | KEYS_ENUMERABLE);
    if (keys == V_EXCEPTION) return false;
  }
  object *ks = as_object(keys);
  sb_char(&w->out, '{');
  bool any = false;
  for (uint32_t i = 0; i < ks->length; i++) {
    value name = ks->elements[i];
    key k = to_key(rt, name);
    uint32_t mark = w->out.length;
    if (any) sb_char(&w->out, ',');
    newline(w);
    quote(&w->out, as_string(is_string(name) ? name : key_to_value(rt, k)));
    sb_char(&w->out, ':');
    if (as_string(w->gap)->length) sb_char(&w->out, ' ');
    value pv = obj_get(rt, v, k);
    if (pv == V_EXCEPTION) return false;
    int r = write_value(w, v, k, pv);
    if (r < 0) return false;
    if (!r) { w->out.length = mark; continue; }
    any = true;
  }
  w->indent = saved;
  if (any) newline(w);
  sb_char(&w->out, '}');
  w->depth--;
  return true;
}

static bool write_array(writer *w, value v) {
  runtime *rt = w->rt;
  if (!enter(w, v)) return false;
  value saved = w->indent;
  w->indent = deeper(w);
  bool ok;
  double len = length_of(rt, v, &ok);
  if (!ok) return false;
  sb_char(&w->out, '[');
  for (double i = 0; i < len; i++) {
    if (i > 0) sb_char(&w->out, ',');
    newline(w);
    value e = obj_get(rt, v, index_key((uint32_t)i));
    if (e == V_EXCEPTION) return false;
    int r = write_value(w, v, index_key((uint32_t)i), e);
    if (r < 0) return false;
    if (!r) sb_ascii(&w->out, "null");
  }
  w->indent = saved;
  if (len > 0) newline(w);
  sb_char(&w->out, ']');
  w->depth--;
  return true;
}

// 1 written, 0 nothing to write (undefined, a function, a symbol), -1 an exception.
static int write_value(writer *w, value holder, key k, value v) {
  runtime *rt = w->rt;
  if (is_object(v) || is_bigint(v)) {
    value to_json = obj_get(rt, v, ATOM(rt, toJSON));
    if (to_json == V_EXCEPTION) return -1;
    if (is_callable(to_json)) {
      value name = key_to_value(rt, k);
      if ((v = call(rt, to_json, v, 1, &name)) == V_EXCEPTION) return -1;
    }
  }
  if (w->replacer != V_UNDEFINED) {
    value args[2] = { key_to_value(rt, k), v };
    if ((v = call(rt, w->replacer, holder, 2, args)) == V_EXCEPTION) return -1;
  }
  if (is_object(v)) {
    switch (as_object(v)->class_id) {
    case CL_NUMBER: { double d; if (!to_number(rt, v, &d)) return -1; v = make_number(d); break; }
    case CL_STRING: if ((v = to_string(rt, v)) == V_EXCEPTION) return -1; break;
    case CL_BOOLEAN: case CL_BIGINT: v = ((wrapper *)as_object(v))->inner; break;
    }
  }
  if (v == V_NULL) { sb_ascii(&w->out, "null"); return 1; }
  if (v == V_TRUE) { sb_ascii(&w->out, "true"); return 1; }
  if (v == V_FALSE) { sb_ascii(&w->out, "false"); return 1; }
  if (is_string(v)) { quote(&w->out, as_string(v)); return 1; }
  if (is_number(v)) {
    double d = as_double(v);
    if (!isfinite(d)) sb_ascii(&w->out, "null");
    else if (is_int(v)) { char t[16]; snprintf(t, sizeof t, "%d", as_int(v)); sb_ascii(&w->out, t); }
    else sb_string(&w->out, as_string(str_from_number(rt, d)));
    return 1;
  }
  if (is_bigint(v)) { throw_error(rt, E_TYPE, "JSON.stringify cannot serialize BigInt."); return -1; }
  if (is_object(v) && !is_callable(v)) {
    bool ok;
    bool array = is_array(rt, v, &ok);
    if (!ok) return -1;
    return (array ? write_array(w, v) : write_object(w, v)) ? 1 : -1;
  }
  return 0;
}

// ---- The fast pass, as JavaScriptCore's FastStringifier: no replacer, no property list, no gap. Plain objects of the
// ordinary prototype are read by their shape, arrays by their elements; nothing is called and nothing allocated but
// the text. Anything else (a toJSON anywhere, an accessor, an index key, a wrapper, a proxy, a cycle or great depth)
// makes it give up, having changed nothing, and the general path writes the text.
typedef struct { runtime *rt; builder *out; object *object_proto, *array_proto; } fast_writer;

static bool fast_value(fast_writer *f, value v, int depth);

static void fast_string(builder *b, const string *s) {
  if (!(s->h.bits & STR_WIDE)) {
    const uint8_t *c = s->u.narrow;
    uint32_t i = 0;
    while (i < s->length && c[i] >= 0x20 && c[i] != '"' && c[i] != '\\') i++;
    if (i == s->length) {
      sb_put(b, '"'), sb_slice(b, s, 0, s->length), sb_put(b, '"');
      return;
    }
  }
  quote(b, s);
}

static bool fast_object(fast_writer *f, object *o, int depth) {
  if (o->proto != f->object_proto || (o->flags & O_ACCESS_HOOKS) || o->elements) return false;
  uint32_t total;
  const shape_entry *entries = shape_entries(o->shape, &total);
  builder *b = f->out;
  sb_put(b, '{');
  bool any = false;
  for (uint32_t i = 0; i < total; i++) {
    key k = entries[i].k;
    if (k == KEY_NONE) continue;                                         // deleted
    if (key_is_index(k) || k == ATOM(f->rt, toJSON) || (entries[i].flags & P_ACCESSOR)) return false;
    if (!is_string(k)) continue;                                         // a symbol
    if (!(entries[i].flags & P_ENUMERABLE)) continue;
    value pv = o->slots[i];
    if (pv == V_UNDEFINED || is_symbol(pv) || (is_object(pv) && is_callable(pv))) continue;
    if (any) sb_put(b, ',');
    fast_string(b, as_string(k));
    sb_put(b, ':');
    if (!fast_value(f, pv, depth + 1)) return false;
    any = true;
  }
  sb_put(b, '}');
  return true;
}

static bool fast_array(fast_writer *f, object *a, int depth) {
  if (a->proto != f->array_proto || (a->flags & (O_SPARSE | O_ACCESS_HOOKS)) || a->length > a->capacity) return false;
  uint32_t total;
  const shape_entry *entries = shape_entries(a->shape, &total);
  for (uint32_t i = 0; i < total; i++) if (entries[i].k == ATOM(f->rt, toJSON)) return false;
  builder *b = f->out;
  sb_put(b, '[');
  for (uint32_t i = 0; i < a->length; i++) {
    if (i) sb_put(b, ',');
    value e = a->elements[i];
    if (e == V_EMPTY) return false;                                       // a hole: read through the prototype
    if (e == V_UNDEFINED || is_symbol(e) || (is_object(e) && is_callable(e))) sb_bytes(b, "null", 4);
    else if (!fast_value(f, e, depth + 1)) return false;
  }
  sb_put(b, ']');
  return true;
}

static bool fast_value(fast_writer *f, value v, int depth) {
  builder *b = f->out;
  if (v == V_NULL) { sb_bytes(b, "null", 4); return true; }
  if (v == V_TRUE) { sb_bytes(b, "true", 4); return true; }
  if (v == V_FALSE) { sb_bytes(b, "false", 5); return true; }
  if (is_number(v)) {
    double d = as_double(v);
    if (!isfinite(d)) { sb_ascii(b, "null"); return true; }
    if (!b->wide) {  // straight into the text
      if (b->length + 40 > b->capacity) sb_reserve(b, 40);
      b->length += (uint32_t)number_text(d, (char *)b->narrow + b->length);
      return true;
    }
    char text[40];
    sb_bytes(b, text, number_text(d, text));
    return true;
  }
  if (is_string(v)) { fast_string(b, as_string(v)); return true; }
  if (!is_object(v) || depth > 64) return false;
  object *o = as_object(v);
  if (o->class_id == CL_ARRAY) return fast_array(f, o, depth);
  if (o->class_id == CL_OBJECT) return fast_object(f, o, depth);
  return false;
}

// The text of v by the fast pass, or V_EMPTY when it gave up.
static value fast_stringify(runtime *rt, value v) {
  object *op = as_object(rt->intrinsics[I_ObjectPrototype]), *ap = as_object(rt->intrinsics[I_ArrayPrototype]);
  key to_json = ATOM(rt, toJSON);
  if (shape_find(op->shape, to_json) >= 0 || shape_find(ap->shape, to_json) >= 0 || ap->proto != op || op->proto) return V_EMPTY;
  if (!is_object(v)) return V_EMPTY;
  builder out;
  sb_init(&out);
  fast_writer f = { rt, &out, op, ap };
  if (!fast_value(&f, v, 0)) { sb_free(&out); return V_EMPTY; }
  return sb_finish(rt, &out);
}

value json_stringify(runtime *rt, value v, value replacer, value space) {
  if (replacer == V_UNDEFINED && space == V_UNDEFINED) {
    value text = fast_stringify(rt, v);
    if (text != V_EMPTY) return text;
  }
  writer *w = calloc(1, sizeof *w);
  w->rt = rt, w->replacer = V_UNDEFINED, w->allow = V_UNDEFINED, w->gap = ATOM(rt, empty), w->indent = ATOM(rt, empty);
  root_range range;
  gc_push_roots(rt, &range, &w->replacer, 4);
  value result = V_EXCEPTION;
  if (is_callable(replacer)) {
    w->replacer = replacer;
  } else if (is_object(replacer)) {
    bool ok;
    if (is_array(rt, replacer, &ok)) {
      double len = length_of(rt, replacer, &ok);
      if (!ok) goto done;
      value list = array_new(rt, 0), seen = obj_new_proto(rt, NULL);
      for (double i = 0; i < len; i++) {
        value e = obj_get(rt, replacer, index_key((uint32_t)i));
        if (e == V_EXCEPTION) goto done;
        value item = V_UNDEFINED;
        if (is_string(e)) item = e;
        else if (is_number(e) || has_class(e, CL_NUMBER) || has_class(e, CL_STRING)) {
          if ((item = to_string(rt, e)) == V_EXCEPTION) goto done;
        }
        if (item == V_UNDEFINED) continue;
        key k = key_from_string(rt, item);
        value dummy;
        int flags;
        if (obj_get_own(rt, as_object(seen), k, &dummy, &flags) == 1) continue;
        obj_define(rt, as_object(seen), k, V_TRUE, P_DEFAULT);
        array_push(rt, as_object(list), item);
      }
      w->allow = list;
    } else if (!ok) goto done;
  }
  if (has_class(space, CL_NUMBER)) { double d; if (!to_number(rt, space, &d)) goto done; space = make_number(d); }
  else if (has_class(space, CL_STRING) && (space = to_string(rt, space)) == V_EXCEPTION) goto done;
  if (is_number(space)) {
    double d = fmin(10, as_double(space));
    char spaces[11] = "          ";
    w->gap = d >= 1 ? str_from_latin1(rt, spaces, (size_t)d) : ATOM(rt, empty);
  } else if (is_string(space)) {
    w->gap = as_string(space)->length > 10 ? str_slice(rt, space, 0, 10) : space;
  }
  value wrapper = obj_new(rt);
  obj_define(rt, as_object(wrapper), ATOM(rt, empty), v, P_DEFAULT);
  sb_init(&w->out);
  int r = write_value(w, wrapper, ATOM(rt, empty), v);
  if (r < 0) { sb_free(&w->out); goto done; }
  if (!r) { sb_free(&w->out); result = V_UNDEFINED; goto done; }
  result = sb_finish(rt, &w->out);
done:
  gc_pop_roots(rt, &range);
  free(w);
  return result;
}

NATIVE(json_parse_native) { return json_parse(rt, ARG(0), ARG(1)); }
NATIVE(json_stringify_native) { return json_stringify(rt, ARG(0), ARG(1), ARG(2)); }

void init_json(runtime *rt) {
  value json = obj_new(rt);
  define_value(rt, rt->global, "JSON", json);
  define_native(rt, as_object(json), "parse", json_parse_native, 2, 0);
  define_native(rt, as_object(json), "stringify", json_stringify_native, 3, 0);
  define_tag(rt, as_object(json), "JSON");
}
