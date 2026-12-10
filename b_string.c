// String: the constructor, its statics, its prototype, and the string iterator.
#include <math.h>
#include <stdlib.h>
#include "builtins.h"
#include "unicode.h"

static value this_string(runtime *rt, value this_value, const char *method) {
  if (is_string(this_value)) return this_value;
  if (is_nullish(this_value)) return throw_error(rt, E_TYPE, "String.prototype.%s called on null or undefined", method);
  return to_string(rt, this_value);
}
#define THIS_STRING(method)                                                                                         \
  value s = this_string(rt, this_value, method);                                                                    \
  if (s == V_EXCEPTION) return s;                                                                                   \
  string *str = as_string(s);                                                                                       \
  (void)str;

static uint32_t code_point_at(const string *s, uint32_t i, uint32_t *size) {
  uint16_t c = str_at(s, i);
  *size = 1;
  if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s->length) {
    uint16_t d = str_at(s, i + 1);
    if (d >= 0xDC00 && d <= 0xDFFF) { *size = 2; return 0x10000 + ((uint32_t)(c - 0xD800) << 10) + (d - 0xDC00); }
  }
  return c;
}

// ---- String.
NATIVE(string_ctor) {
  value s;
  if (!argc) s = ATOM(rt, empty);
  else if (new_target == V_UNDEFINED && is_symbol(argv[0])) s = symbol_descriptive_string(rt, argv[0]);
  else if ((s = to_string(rt, argv[0])) == V_EXCEPTION) return s;
  if (new_target == V_UNDEFINED) return s;
  object *proto = proto_from_ctor(rt, new_target, I_StringPrototype);
  if (!proto) return V_EXCEPTION;
  object *o = obj_alloc(rt, CL_STRING, proto, sizeof(wrapper));
  ((wrapper *)o)->inner = s;
  obj_define(rt, o, ATOM(rt, length), make_int((int32_t)as_string(s)->length), 0);
  return cell_value(o);
}

NATIVE(string_from_char_code) {
  builder b;
  sb_init(&b);
  for (int i = 0; i < argc; i++) {
    uint32_t u;
    if (is_int(argv[i])) u = (uint32_t)as_int(argv[i]);
    else if (!to_uint32(rt, argv[i], &u)) { sb_free(&b); return V_EXCEPTION; }
    sb_char(&b, (uint16_t)u);
  }
  return sb_finish(rt, &b);
}

NATIVE(string_from_code_point) {
  builder b;
  sb_init(&b);
  for (int i = 0; i < argc; i++) {
    double d;
    if (!to_number(rt, argv[i], &d)) { sb_free(&b); return V_EXCEPTION; }
    if (d != floor(d) || d < 0 || d > 0x10FFFF) { sb_free(&b); return throw_error(rt, E_RANGE, "Invalid code point %g", d); }
    sb_code_point(&b, (uint32_t)d);
  }
  return sb_finish(rt, &b);
}

NATIVE(string_raw) {
  value cooked = to_object(rt, ARG(0));
  if (cooked == V_EXCEPTION) return cooked;
  value raw = obj_get(rt, cooked, ATOM(rt, raw));
  if (raw == V_EXCEPTION || (raw = to_object(rt, raw)) == V_EXCEPTION) return V_EXCEPTION;
  bool ok;
  double len = length_of(rt, raw, &ok);
  if (!ok) return V_EXCEPTION;
  builder b;
  sb_init(&b);
  for (double i = 0; i < len; i++) {
    value seg = obj_get(rt, raw, index_key((uint32_t)i));
    if (seg == V_EXCEPTION || (seg = to_string(rt, seg)) == V_EXCEPTION) { sb_free(&b); return V_EXCEPTION; }
    sb_string(&b, as_string(seg));
    if (i + 1 < len && i + 1 < argc) {
      value sub = to_string(rt, argv[(int)i + 1]);
      if (sub == V_EXCEPTION) { sb_free(&b); return sub; }
      sb_string(&b, as_string(sub));
    }
  }
  return sb_finish(rt, &b);
}

// ---- Characters.
NATIVE(string_at) {
  THIS_STRING("at");
  double i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0) i += str->length;
  if (i < 0 || i >= str->length) return V_UNDEFINED;
  return str_slice(rt, s, (uint32_t)i, (uint32_t)i + 1);
}

NATIVE(string_char_at) {
  THIS_STRING("charAt");
  double i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0 || i >= str->length) return ATOM(rt, empty);
  return str_slice(rt, s, (uint32_t)i, (uint32_t)i + 1);
}

NATIVE(string_char_code_at) {
  THIS_STRING("charCodeAt");
  double i;
  if (is_int(ARG(0))) i = as_int(ARG(0));
  else if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0 || i >= str->length) return make_double(NAN);
  return make_int(str_at(str, (uint32_t)i));
}

NATIVE(string_code_point_at) {
  THIS_STRING("codePointAt");
  double i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0 || i >= str->length) return V_UNDEFINED;
  uint32_t size;
  return make_int((int32_t)code_point_at(str, (uint32_t)i, &size));
}

NATIVE(string_concat) {
  THIS_STRING("concat");
  for (int i = 0; i < argc; i++) {
    value t = to_string(rt, argv[i]);
    if (t == V_EXCEPTION) return t;
    s = str_concat(rt, s, t);
  }
  return s;
}

static bool is_regexp(runtime *rt, value v, bool *ok) {
  *ok = true;
  if (!is_object(v)) return false;
  value m = obj_get(rt, v, rt->symbols[S_match]);
  if (m == V_EXCEPTION) { *ok = false; return false; }
  if (m != V_UNDEFINED) return to_boolean(m);
  return has_class(v, CL_REGEXP);
}

enum { SW_STARTS, SW_ENDS, SW_INCLUDES };
NATIVE(string_starts_with) {
  THIS_STRING("startsWith");
  bool ok;
  if (is_regexp(rt, ARG(0), &ok)) return throw_error(rt, E_TYPE, "Argument to String.prototype method cannot be a RegExp");
  if (!ok) return V_EXCEPTION;
  value t = to_string(rt, ARG(0));
  if (t == V_EXCEPTION) return t;
  string *needle = as_string(t);
  double len = str->length, pos;
  if (MAGIC == SW_ENDS) {
    pos = len;
    if (ARG(1) != V_UNDEFINED && !to_integer(rt, ARG(1), &pos)) return V_EXCEPTION;
    pos = fmin(fmax(pos, 0), len);
    double start = pos - needle->length;
    if (start < 0) return V_FALSE;
    for (uint32_t i = 0; i < needle->length; i++) if (str_at(str, (uint32_t)start + i) != str_at(needle, i)) return V_FALSE;
    return V_TRUE;
  }
  if (!to_integer(rt, ARG(1), &pos)) return V_EXCEPTION;
  pos = fmin(fmax(pos, 0), len);
  if (MAGIC == SW_INCLUDES) return make_bool(str_index_of(str, needle, (uint32_t)pos) >= 0);
  if (pos + needle->length > len) return V_FALSE;
  for (uint32_t i = 0; i < needle->length; i++) if (str_at(str, (uint32_t)pos + i) != str_at(needle, i)) return V_FALSE;
  return V_TRUE;
}

NATIVE(string_index_of) {
  THIS_STRING("indexOf");
  value t = to_string(rt, ARG(0));
  if (t == V_EXCEPTION) return t;
  string *needle = as_string(t);
  double pos;
  if (!to_integer(rt, ARG(1), &pos)) return V_EXCEPTION;
  pos = fmin(fmax(pos, 0), str->length);
  return make_number((double)str_index_of(str, needle, (uint32_t)pos));
}

NATIVE(string_last_index_of) {
  THIS_STRING("lastIndexOf");
  value t = to_string(rt, ARG(0));
  if (t == V_EXCEPTION) return t;
  string *needle = as_string(t);
  double pos;
  if (!to_number(rt, ARG(1), &pos)) return V_EXCEPTION;
  pos = pos != pos ? INFINITY : (pos < 0 ? -floor(-pos) : floor(pos));
  double len = str->length;
  double start = fmin(fmax(pos, 0), len);
  if (needle->length > len) return make_int(-1);
  for (double i = fmin(start, len - needle->length); i >= 0; i--) {
    uint32_t k = 0;
    while (k < needle->length && str_at(str, (uint32_t)i + k) == str_at(needle, k)) k++;
    if (k == needle->length) return make_number(i);
  }
  return make_int(-1);
}

NATIVE(string_slice) {
  THIS_STRING("slice");
  double len = str->length, start, end = len;
  if (!to_integer(rt, ARG(0), &start)) return V_EXCEPTION;
  if (ARG(1) != V_UNDEFINED && !to_integer(rt, ARG(1), &end)) return V_EXCEPTION;
  start = clamp_index(start, len), end = clamp_index(end, len);
  if (start >= end) return ATOM(rt, empty);
  return str_slice(rt, s, (uint32_t)start, (uint32_t)end);
}

NATIVE(string_substring) {
  THIS_STRING("substring");
  double len = str->length, start, end = len;
  if (!to_integer(rt, ARG(0), &start)) return V_EXCEPTION;
  if (ARG(1) != V_UNDEFINED && !to_integer(rt, ARG(1), &end)) return V_EXCEPTION;
  start = fmin(fmax(start, 0), len), end = fmin(fmax(end, 0), len);
  if (start > end) { double t = start; start = end; end = t; }
  return str_slice(rt, s, (uint32_t)start, (uint32_t)end);
}

NATIVE(string_substr) {
  THIS_STRING("substr");
  double len = str->length, start, count = len;
  if (!to_integer(rt, ARG(0), &start)) return V_EXCEPTION;
  if (ARG(1) != V_UNDEFINED && !to_integer(rt, ARG(1), &count)) return V_EXCEPTION;
  start = clamp_index(start, len);
  count = fmin(fmax(count, 0), len - start);
  if (count <= 0) return ATOM(rt, empty);
  return str_slice(rt, s, (uint32_t)start, (uint32_t)(start + count));
}

enum { TRIM_BOTH, TRIM_START, TRIM_END };
value string_trim(runtime *rt, value s, int which) {
  string *str = as_string(s);
  uint32_t start = 0, end = str->length;
  if (which != TRIM_END) while (start < end && unicode_is_space(str_at(str, start))) start++;
  if (which != TRIM_START) while (end > start && unicode_is_space(str_at(str, end - 1))) end--;
  if (start == 0 && end == str->length) return s;
  return str_slice(rt, s, start, end);
}
NATIVE(string_trim_native) {
  THIS_STRING("trim");
  return string_trim(rt, s, MAGIC);
}

NATIVE(string_pad) {
  THIS_STRING("padStart");
  double target;
  if (!to_integer(rt, ARG(0), &target)) return V_EXCEPTION;
  if (target <= str->length) return s;
  value filler = ARG(1) == V_UNDEFINED ? str_from_ascii(rt, " ") : to_string(rt, ARG(1));
  if (filler == V_EXCEPTION) return filler;
  string *f = as_string(filler);
  if (!f->length) return s;
  if (target > (1 << 29)) return throw_error(rt, E_RANGE, "Out of memory");
  builder b;
  sb_init(&b);
  uint32_t fill = (uint32_t)target - str->length;
  if (!MAGIC) sb_string(&b, str);
  for (uint32_t i = 0; i < fill; i++) sb_char(&b, str_at(f, i % f->length));
  if (MAGIC) sb_string(&b, str);
  return sb_finish(rt, &b);
}

NATIVE(string_repeat) {
  THIS_STRING("repeat");
  double n;
  if (!to_integer(rt, ARG(0), &n)) return V_EXCEPTION;
  if (n < 0 || n == INFINITY) return throw_error(rt, E_RANGE, "String.prototype.repeat argument must be greater than or equal to 0 and not be Infinity");
  if (n * str->length > (1 << 29)) return throw_error(rt, E_RANGE, "Out of memory");
  builder b;
  sb_init(&b);
  for (double i = 0; i < n; i++) sb_string(&b, str);
  return sb_finish(rt, &b);
}

NATIVE(string_case) {
  THIS_STRING("toLowerCase");
  return unicode_case(rt, s, MAGIC);
}

NATIVE(string_normalize) {
  THIS_STRING("normalize");
  int form = 0;
  if (ARG(0) != V_UNDEFINED) {
    value f = to_string(rt, ARG(0));
    if (f == V_EXCEPTION) return f;
    size_t n;
    char *t = str_to_utf8(as_string(f), &n);
    form = !strcmp(t, "NFC") ? 0 : !strcmp(t, "NFD") ? 1 : !strcmp(t, "NFKC") ? 2 : !strcmp(t, "NFKD") ? 3 : -1;
    free(t);
    if (form < 0) return throw_error(rt, E_RANGE, "argument does not match any normalization form");
  }
  value r = unicode_normalize(rt, s, form);
  return r == V_EMPTY ? s : r;
}

NATIVE(string_locale_compare) {
  THIS_STRING("localeCompare");
  value t = to_string(rt, ARG(0));
  if (t == V_EXCEPTION) return t;
  return make_int(unicode_compare(str, as_string(t)));
}

NATIVE(string_is_well_formed) {
  THIS_STRING("isWellFormed");
  builder b;
  bool fix = MAGIC;
  if (fix) sb_init(&b);
  for (uint32_t i = 0; i < str->length; i++) {
    uint16_t c = str_at(str, i);
    bool lone = false;
    if (c >= 0xD800 && c <= 0xDBFF) {
      if (i + 1 < str->length && str_at(str, i + 1) >= 0xDC00 && str_at(str, i + 1) <= 0xDFFF) {
        if (fix) sb_char(&b, c), sb_char(&b, str_at(str, i + 1));
        i++;
        continue;
      }
      lone = true;
    } else if (c >= 0xDC00 && c <= 0xDFFF) {
      lone = true;
    }
    if (lone && !fix) return V_FALSE;
    if (fix) sb_char(&b, lone ? 0xFFFD : c);
  }
  return fix ? sb_finish(rt, &b) : V_TRUE;
}

NATIVE(string_value_of) {
  if (is_string(this_value)) return this_value;
  if (has_class(this_value, CL_STRING)) return ((wrapper *)as_object(this_value))->inner;
  return throw_error(rt, E_TYPE, "String.prototype.valueOf called on an incompatible receiver");
}

// ---- Patterns: delegated to RegExp through the well-known symbols, or done here for a string pattern.
// The replacement of a match: $$, $&, $`, $', $n, $nn and $<name>.
value get_substitution(runtime *rt, value matched, value s, double position, value *captures, uint32_t count,
                       value groups, value replacement) {
  string *str = as_string(s), *rep = as_string(replacement), *m = as_string(matched);
  builder b;
  sb_init(&b);
  uint32_t tail = (uint32_t)position + m->length;
  for (uint32_t i = 0; i < rep->length; i++) {
    uint16_t c = str_at(rep, i);
    if (c != '$' || i + 1 >= rep->length) { sb_char(&b, c); continue; }
    uint16_t d = str_at(rep, i + 1);
    if (d == '$') { sb_char(&b, '$'), i++; continue; }
    if (d == '&') { sb_string(&b, m), i++; continue; }
    if (d == '`') { sb_slice(&b, str, 0, (uint32_t)position), i++; continue; }
    if (d == '\'') { if (tail < str->length) sb_slice(&b, str, tail, str->length); i++; continue; }
    if (d >= '0' && d <= '9') {
      uint32_t n = d - '0', used = 1;
      if (i + 2 < rep->length && str_at(rep, i + 2) >= '0' && str_at(rep, i + 2) <= '9') {
        uint32_t two = n * 10 + (str_at(rep, i + 2) - '0');
        if (two >= 1 && two <= count) n = two, used = 2;
      }
      if (n >= 1 && n <= count) {
        value cap = captures[n - 1];
        if (cap != V_UNDEFINED) sb_string(&b, as_string(cap));
        i += used;
        continue;
      }
      sb_char(&b, '$');
      continue;
    }
    if (d == '<' && groups != V_UNDEFINED) {
      uint32_t close = i + 2;
      while (close < rep->length && str_at(rep, close) != '>') close++;
      if (close >= rep->length) { sb_char(&b, '$'); continue; }
      value name = str_slice(rt, replacement, i + 2, close);
      value v = obj_get(rt, groups, key_from_string(rt, name));
      if (v == V_EXCEPTION) { sb_free(&b); return v; }
      if (v != V_UNDEFINED) {
        if ((v = to_string(rt, v)) == V_EXCEPTION) { sb_free(&b); return v; }
        sb_string(&b, as_string(v));
      }
      i = close;
      continue;
    }
    sb_char(&b, '$');
  }
  return sb_finish(rt, &b);
}

static value delegate(runtime *rt, value pattern, int symbol_id, value receiver, int argc, value *argv, bool *done) {
  *done = false;
  if (is_nullish(pattern)) return V_UNDEFINED;
  value m = obj_get_method(rt, pattern, rt->symbols[symbol_id]);
  if (m == V_EXCEPTION) { *done = true; return m; }
  if (m == V_UNDEFINED) return V_UNDEFINED;
  *done = true;
  value args[2] = { receiver, argc > 1 ? argv[1] : V_UNDEFINED };
  return call(rt, m, pattern, argc > 1 ? 2 : 1, args);
}

enum { RP_REPLACE, RP_REPLACE_ALL };
NATIVE(string_replace) {
  if (is_nullish(this_value)) return throw_error(rt, E_TYPE, "String.prototype.replace called on null or undefined");
  value pattern = ARG(0), replacement = ARG(1);
  if (MAGIC == RP_REPLACE_ALL && is_object(pattern)) {
    bool ok;
    if (is_regexp(rt, pattern, &ok)) {
      value flags = obj_get(rt, pattern, ATOM(rt, flags));
      if (flags == V_EXCEPTION || (flags = to_string(rt, flags)) == V_EXCEPTION) return V_EXCEPTION;
      bool global = false;
      for (uint32_t i = 0; i < as_string(flags)->length; i++) global |= str_at(as_string(flags), i) == 'g';
      if (!global) return throw_error(rt, E_TYPE, "replaceAll must be called with a global RegExp");
    } else if (!ok) return V_EXCEPTION;
  }
  bool done;
  value args[2] = { pattern, replacement };
  value r = delegate(rt, pattern, S_replace, this_value, 2, args, &done);
  if (done) return r;
  value s = to_string(rt, this_value);
  if (s == V_EXCEPTION) return s;
  value search = to_string(rt, pattern);
  if (search == V_EXCEPTION) return search;
  bool functional = is_callable(replacement);
  if (!functional && (replacement = to_string(rt, replacement)) == V_EXCEPTION) return V_EXCEPTION;
  string *str = as_string(s), *needle = as_string(search);
  builder b;
  sb_init(&b);
  uint32_t last = 0;
  int64_t at = str_index_of(str, needle, 0);
  while (at >= 0) {
    sb_slice(&b, str, last, (uint32_t)at);
    value piece;
    if (functional) {
      value fargs[3] = { search, make_number((double)at), s };
      piece = call(rt, replacement, V_UNDEFINED, 3, fargs);
      if (piece != V_EXCEPTION) piece = to_string(rt, piece);
    } else {
      piece = get_substitution(rt, search, s, (double)at, NULL, 0, V_UNDEFINED, replacement);
    }
    if (piece == V_EXCEPTION) { sb_free(&b); return piece; }
    sb_string(&b, as_string(piece));
    last = (uint32_t)at + needle->length;
    if (MAGIC != RP_REPLACE_ALL) break;
    uint32_t next = (uint32_t)at + (needle->length ? needle->length : 1);
    at = next > str->length ? -1 : str_index_of(str, needle, next);
  }
  if (last == 0 && at < 0 && str_index_of(str, needle, 0) < 0) { sb_free(&b); return s; }
  sb_slice(&b, str, last, str->length);
  return sb_finish(rt, &b);
}

static value with_regexp(runtime *rt, value this_value, value pattern, int symbol_id, value flags) {
  value s = to_string(rt, this_value);
  if (s == V_EXCEPTION) return s;
  value re = regexp_create(rt, pattern == V_UNDEFINED ? V_UNDEFINED : pattern, flags);
  if (re == V_EXCEPTION) return re;
  return call_method(rt, re, rt->symbols[symbol_id], 1, &s);
}

NATIVE(string_match) {
  if (is_nullish(this_value)) return throw_error(rt, E_TYPE, "String.prototype.match called on null or undefined");
  bool done;
  value r = delegate(rt, ARG(0), MAGIC, this_value, 1, argv, &done);
  if (done) return r;
  if (MAGIC == S_matchAll) return with_regexp(rt, this_value, ARG(0), S_matchAll, str_from_ascii(rt, "g"));
  return with_regexp(rt, this_value, ARG(0), MAGIC, V_UNDEFINED);
}

NATIVE(string_match_all) {
  if (is_nullish(this_value)) return throw_error(rt, E_TYPE, "String.prototype.matchAll called on null or undefined");
  value pattern = ARG(0);
  bool ok;
  if (is_regexp(rt, pattern, &ok)) {
    value flags = obj_get(rt, pattern, ATOM(rt, flags));
    if (flags == V_EXCEPTION || (flags = to_string(rt, flags)) == V_EXCEPTION) return V_EXCEPTION;
    bool global = false;
    for (uint32_t i = 0; i < as_string(flags)->length; i++) global |= str_at(as_string(flags), i) == 'g';
    if (!global) return throw_error(rt, E_TYPE, "matchAll must be called with a global RegExp");
  } else if (!ok) return V_EXCEPTION;
  bool done;
  value r = delegate(rt, pattern, S_matchAll, this_value, 1, argv, &done);
  if (done) return r;
  return with_regexp(rt, this_value, pattern, S_matchAll, str_from_ascii(rt, "g"));
}

NATIVE(string_split) {
  if (is_nullish(this_value)) return throw_error(rt, E_TYPE, "String.prototype.split called on null or undefined");
  bool done;
  value split_args[2] = { ARG(0), ARG(1) };
  value r = delegate(rt, ARG(0), S_split, this_value, 2, split_args, &done);
  if (done) return r;
  value s = to_string(rt, this_value);
  if (s == V_EXCEPTION) return s;
  uint32_t limit = UINT32_MAX;
  if (ARG(1) != V_UNDEFINED && !to_uint32(rt, ARG(1), &limit)) return V_EXCEPTION;
  value sep = to_string(rt, ARG(0));
  if (sep == V_EXCEPTION) return sep;
  value out = array_new(rt, 0);
  object *a = as_object(out);
  if (!limit) return out;
  if (ARG(0) == V_UNDEFINED) { array_push(rt, a, s); return out; }
  string *str = as_string(s), *needle = as_string(sep);
  if (!needle->length) {
    for (uint32_t i = 0; i < str->length && a->length < limit; i++) array_push(rt, a, str_slice(rt, s, i, i + 1));
    return out;
  }
  if (!str->length) { array_push(rt, a, s); return out; }
  uint32_t last = 0;
  int64_t at;
  while ((at = str_index_of(str, needle, last)) >= 0) {
    array_push(rt, a, str_slice(rt, s, last, (uint32_t)at));
    if (a->length >= limit) return out;
    last = (uint32_t)at + needle->length;
  }
  array_push(rt, a, str_slice(rt, s, last, str->length));
  return out;
}

// ---- The string iterator: by code point.
NATIVE(string_iterator) {
  THIS_STRING("[Symbol.iterator]");
  return iter_new(rt, I_StringIteratorPrototype, s, 0);
}

NATIVE(string_iterator_next) {
  if (!has_class(this_value, CL_ITERATOR)) return throw_error(rt, E_TYPE, "String Iterator next called on an incompatible receiver");
  iter_object *it = (iter_object *)as_object(this_value);
  if (it->done) return iterator_result(rt, V_UNDEFINED, true);
  string *s = as_string(it->target);
  if (it->index >= s->length) {
    it->done = true;
    return iterator_result(rt, V_UNDEFINED, true);
  }
  uint32_t size;
  code_point_at(s, it->index, &size);
  value piece = str_slice(rt, it->target, it->index, it->index + size);
  it->index += size;
  return iterator_result(rt, piece, false);
}

void init_string(runtime *rt) {
  value ctor = define_class(rt, "String", string_ctor, 1, I_StringPrototype, 0);
  object *c = as_object(ctor), *p = intrinsic(rt, I_StringPrototype);
  define_native(rt, c, "fromCharCode", string_from_char_code, 1, 0);
  define_native(rt, c, "fromCodePoint", string_from_code_point, 1, 0);
  define_native(rt, c, "raw", string_raw, 1, 0);
  define_native(rt, p, "at", string_at, 1, 0);
  define_native(rt, p, "charAt", string_char_at, 1, 0);
  define_native(rt, p, "charCodeAt", string_char_code_at, 1, 0);
  define_native(rt, p, "codePointAt", string_code_point_at, 1, 0);
  define_native(rt, p, "concat", string_concat, 1, 0);
  define_native(rt, p, "endsWith", string_starts_with, 1, SW_ENDS);
  define_native(rt, p, "includes", string_starts_with, 1, SW_INCLUDES);
  define_native(rt, p, "indexOf", string_index_of, 1, 0);
  define_native(rt, p, "lastIndexOf", string_last_index_of, 1, 0);
  define_native(rt, p, "localeCompare", string_locale_compare, 1, 0);
  define_native(rt, p, "match", string_match, 1, S_match);
  define_native(rt, p, "matchAll", string_match_all, 1, 0);
  define_native(rt, p, "normalize", string_normalize, 0, 0);
  define_native(rt, p, "padEnd", string_pad, 1, 0);
  define_native(rt, p, "padStart", string_pad, 1, 1);
  define_native(rt, p, "repeat", string_repeat, 1, 0);
  define_native(rt, p, "replace", string_replace, 2, RP_REPLACE);
  define_native(rt, p, "replaceAll", string_replace, 2, RP_REPLACE_ALL);
  define_native(rt, p, "search", string_match, 1, S_search);
  define_native(rt, p, "slice", string_slice, 2, 0);
  define_native(rt, p, "split", string_split, 2, 0);
  define_native(rt, p, "startsWith", string_starts_with, 1, SW_STARTS);
  define_native(rt, p, "substring", string_substring, 2, 0);
  define_native(rt, p, "substr", string_substr, 2, 0);
  define_native(rt, p, "toLowerCase", string_case, 0, 0);
  define_native(rt, p, "toUpperCase", string_case, 0, 1);
  define_native(rt, p, "toLocaleLowerCase", string_case, 0, 0);
  define_native(rt, p, "toLocaleUpperCase", string_case, 0, 1);
  define_native(rt, p, "toString", string_value_of, 0, 0);
  define_native(rt, p, "valueOf", string_value_of, 0, 0);
  define_native(rt, p, "trim", string_trim_native, 0, TRIM_BOTH);
  value start = define_native(rt, p, "trimStart", string_trim_native, 0, TRIM_START);
  value end = define_native(rt, p, "trimEnd", string_trim_native, 0, TRIM_END);
  obj_define(rt, p, name_key(rt, "trimLeft"), start, P_WRITABLE | P_CONFIGURABLE);
  obj_define(rt, p, name_key(rt, "trimRight"), end, P_WRITABLE | P_CONFIGURABLE);
  define_native(rt, p, "isWellFormed", string_is_well_formed, 0, 0);
  define_native(rt, p, "toWellFormed", string_is_well_formed, 0, 1);
  value it = native_new(rt, string_iterator, "[Symbol.iterator]", 0, 0);
  obj_define(rt, p, rt->symbols[S_iterator], it, P_WRITABLE | P_CONFIGURABLE);
  object *ip = intrinsic(rt, I_StringIteratorPrototype);
  define_native(rt, ip, "next", string_iterator_next, 0, 0);
  define_tag(rt, ip, "String Iterator");
}
