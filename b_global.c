// The global functions: isNaN, isFinite, the URI functions, escape and unescape, queueMicrotask, structuredClone.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "builtins.h"

NATIVE(global_is) {  // magic 0 isNaN, 1 isFinite
  double d;
  if (!to_number(rt, ARG(0), &d)) return V_EXCEPTION;
  return make_bool(MAGIC ? isfinite(d) : d != d);
}

// ---- URIs.
static const char *const unreserved_marks = "-_.!~*'()";
static const char *const reserved = ";/?:@&=+$,#";

static bool keep(uint16_t c, bool component) {
  if (c >= 128) return false;
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
  if (c && strchr(unreserved_marks, c)) return true;
  return !component && c && strchr(reserved, c);
}

NATIVE(global_encode) {  // magic 1: component
  value sv = to_string(rt, ARG(0));
  if (sv == V_EXCEPTION) return sv;
  string *s = as_string(sv);
  builder b;
  sb_init(&b);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (keep(c, MAGIC)) { sb_char(&b, c); continue; }
    uint32_t cp = c;
    if (c >= 0xDC00 && c <= 0xDFFF) { sb_free(&b); return throw_error(rt, E_URI, "URI error"); }
    if (c >= 0xD800 && c <= 0xDBFF) {
      if (i + 1 >= s->length || str_at(s, i + 1) < 0xDC00 || str_at(s, i + 1) > 0xDFFF) { sb_free(&b); return throw_error(rt, E_URI, "URI error"); }
      cp = 0x10000 + ((c - 0xD800) << 10) + (str_at(s, ++i) - 0xDC00);
    }
    uint8_t bytes[4];
    int n;
    if (cp < 0x80) bytes[0] = (uint8_t)cp, n = 1;
    else if (cp < 0x800) bytes[0] = (uint8_t)(0xC0 | cp >> 6), bytes[1] = (uint8_t)(0x80 | (cp & 63)), n = 2;
    else if (cp < 0x10000) bytes[0] = (uint8_t)(0xE0 | cp >> 12), bytes[1] = (uint8_t)(0x80 | ((cp >> 6) & 63)), bytes[2] = (uint8_t)(0x80 | (cp & 63)), n = 3;
    else bytes[0] = (uint8_t)(0xF0 | cp >> 18), bytes[1] = (uint8_t)(0x80 | ((cp >> 12) & 63)), bytes[2] = (uint8_t)(0x80 | ((cp >> 6) & 63)), bytes[3] = (uint8_t)(0x80 | (cp & 63)), n = 4;
    for (int k = 0; k < n; k++) {
      char hex[4];
      snprintf(hex, sizeof hex, "%%%02X", bytes[k]);
      sb_ascii(&b, hex);
    }
  }
  return sb_finish(rt, &b);
}

static int hex_digit(uint16_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if ((c | 32) >= 'a' && (c | 32) <= 'f') return (c | 32) - 'a' + 10;
  return -1;
}

static int hex_byte(const string *s, uint32_t i) {
  if (i + 2 >= s->length) return -1;
  if (str_at(s, i) != '%') return -1;
  int a = hex_digit(str_at(s, i + 1)), b = hex_digit(str_at(s, i + 2));
  return a < 0 || b < 0 ? -1 : a * 16 + b;
}

NATIVE(global_decode) {  // magic 1: component
  value sv = to_string(rt, ARG(0));
  if (sv == V_EXCEPTION) return sv;
  string *s = as_string(sv);
  builder b;
  sb_init(&b);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (c != '%') { sb_char(&b, c); continue; }
    int first = hex_byte(s, i);
    if (first < 0) goto error;
    if (first < 0x80) {
      if (!MAGIC && strchr(reserved, first) && first) { sb_slice(&b, s, i, i + 3); }
      else sb_char(&b, (uint16_t)first);
      i += 2;
      continue;
    }
    int n = (first & 0xE0) == 0xC0 ? 2 : (first & 0xF0) == 0xE0 ? 3 : (first & 0xF8) == 0xF0 ? 4 : 0;
    if (!n) goto error;
    uint32_t cp = (uint32_t)first & (n == 2 ? 0x1F : n == 3 ? 0x0F : 0x07);
    uint32_t at = i + 3;
    for (int k = 1; k < n; k++, at += 3) {
      int byte = hex_byte(s, at);
      if (byte < 0 || (byte & 0xC0) != 0x80) goto error;
      cp = cp << 6 | (uint32_t)(byte & 63);
    }
    static const uint32_t least[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    if (cp < least[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) goto error;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      sb_char(&b, (uint16_t)(0xD800 + (cp >> 10)));
      sb_char(&b, (uint16_t)(0xDC00 + (cp & 0x3FF)));
    } else {
      sb_char(&b, (uint16_t)cp);
    }
    i = at - 1;
  }
  return sb_finish(rt, &b);
error:
  sb_free(&b);
  return throw_error(rt, E_URI, "URI error");
}

NATIVE(global_escape) {
  value sv = to_string(rt, ARG(0));
  if (sv == V_EXCEPTION) return sv;
  string *s = as_string(sv);
  builder b;
  sb_init(&b);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && c < 128 && strchr("@*_+-./", c))) { sb_char(&b, c); continue; }
    char hex[8];
    snprintf(hex, sizeof hex, c < 256 ? "%%%02X" : "%%u%04X", c);
    sb_ascii(&b, hex);
  }
  return sb_finish(rt, &b);
}

NATIVE(global_unescape) {
  value sv = to_string(rt, ARG(0));
  if (sv == V_EXCEPTION) return sv;
  string *s = as_string(sv);
  builder b;
  sb_init(&b);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (c == '%') {
      if (i + 5 < s->length && str_at(s, i + 1) == 'u') {
        int v = 0, k;
        for (k = 2; k < 6; k++) { int h = hex_digit(str_at(s, i + k)); if (h < 0) break; v = v * 16 + h; }
        if (k == 6) { sb_char(&b, (uint16_t)v); i += 5; continue; }
      }
      if (i + 2 < s->length) {
        int a = hex_digit(str_at(s, i + 1)), d = hex_digit(str_at(s, i + 2));
        if (a >= 0 && d >= 0) { sb_char(&b, (uint16_t)(a * 16 + d)); i += 2; continue; }
      }
    }
    sb_char(&b, c);
  }
  return sb_finish(rt, &b);
}

NATIVE(queue_microtask) {
  if (!is_callable(ARG(0))) return throw_error(rt, E_TYPE, "queueMicrotask requires a function");
  enqueue_job(rt, JOB_CALL, ARG(0), V_UNDEFINED, V_UNDEFINED);
  return V_UNDEFINED;
}

// ---- structuredClone: the structured serialize and deserialize steps in one pass, with a memory of what was copied.
typedef struct { runtime *rt; value from, to; } clone_state;  // from, to: arrays in step

static value clone_error(runtime *rt, const char *what) {
  value e = make_error(rt, E_ERROR, "The object can not be cloned.");
  (void)what;
  obj_define(rt, as_object(e), ATOM(rt, name), str_from_ascii(rt, "DataCloneError"), P_WRITABLE | P_CONFIGURABLE);
  return throw_value(rt, e);
}

static value clone(clone_state *cs, value v);

typedef struct { clone_state *cs; value target; bool map; } entries_context;
static bool clone_entry(runtime *rt, value e, void *context) {
  entries_context *ec = context;
  if (ec->map) {
    value k = obj_get(rt, e, index_key(0)), v = obj_get(rt, e, index_key(1));
    if (k == V_EXCEPTION || v == V_EXCEPTION) return false;
    if ((k = clone(ec->cs, k)) == V_EXCEPTION || (v = clone(ec->cs, v)) == V_EXCEPTION) return false;
    value args[2] = { k, v };
    return call_method(rt, ec->target, name_key(rt, "set"), 2, args) != V_EXCEPTION;
  }
  value k = clone(ec->cs, e);
  if (k == V_EXCEPTION) return false;
  return call_method(rt, ec->target, name_key(rt, "add"), 1, &k) != V_EXCEPTION;
}

static void remember(clone_state *cs, value from, value to) {
  array_push(cs->rt, as_object(cs->from), from);
  array_push(cs->rt, as_object(cs->to), to);
}

static value clone(clone_state *cs, value v) {
  runtime *rt = cs->rt;
  if (is_symbol(v)) return clone_error(rt, "Symbol");
  if (!is_object(v)) return v;
  object *seen = as_object(cs->from);
  for (uint32_t i = 0; i < seen->length; i++) if (seen->elements[i] == v) return as_object(cs->to)->elements[i];
  object *o = as_object(v);
  value out;
  switch (o->class_id) {
  case CL_BOOLEAN: case CL_NUMBER: case CL_STRING: case CL_BIGINT: case CL_DATE: {
    out = cell_value(obj_alloc(rt, o->class_id, o->proto, sizeof(wrapper)));
    ((wrapper *)as_object(out))->inner = ((wrapper *)o)->inner;
    remember(cs, v, out);
    return out;
  }
  case CL_REGEXP: {
    value src = obj_get(rt, v, name_key(rt, "source")), flags = obj_get(rt, v, name_key(rt, "flags"));
    if (src == V_EXCEPTION || flags == V_EXCEPTION) return V_EXCEPTION;
    out = regexp_create(rt, src, flags);
    if (out != V_EXCEPTION) remember(cs, v, out);
    return out;
  }
  case CL_ARRAY_BUFFER: {
    size_t length;
    uint8_t *bytes = buffer_bytes(v, &length);
    out = typed_array_alloc(rt, 1, length);  // a Uint8Array's fresh buffer
    if (out == V_EXCEPTION) return out;
    out = obj_get(rt, out, name_key(rt, "buffer"));
    size_t got;
    uint8_t *dst = buffer_bytes(out, &got);
    if (length) memcpy(dst, bytes, length);
    remember(cs, v, out);
    return out;
  }
  case CL_TYPED_ARRAY: case CL_DATA_VIEW: {
    value buffer = obj_get(rt, v, name_key(rt, "buffer"));
    if (buffer == V_EXCEPTION || (buffer = clone(cs, buffer)) == V_EXCEPTION) return V_EXCEPTION;
    value offset = obj_get(rt, v, name_key(rt, "byteOffset"));
    value length = obj_get(rt, v, ATOM(rt, length));
    if (o->class_id == CL_DATA_VIEW) length = obj_get(rt, v, name_key(rt, "byteLength"));
    value ctor = obj_get(rt, v, ATOM(rt, constructor));
    if (offset == V_EXCEPTION || length == V_EXCEPTION || ctor == V_EXCEPTION) return V_EXCEPTION;
    value args[3] = { buffer, offset, length };
    out = construct(rt, ctor, 3, args, ctor);
    if (out != V_EXCEPTION) remember(cs, v, out);
    return out;
  }
  case CL_MAP: case CL_SET: {
    bool map = o->class_id == CL_MAP;
    value ctor = obj_get(rt, cell_value(rt->global), name_key(rt, map ? "Map" : "Set"));
    if (ctor == V_EXCEPTION) return ctor;
    out = construct(rt, ctor, 0, NULL, ctor);
    if (out == V_EXCEPTION) return out;
    remember(cs, v, out);
    entries_context ec = { cs, out, map };
    value it = call_method(rt, v, name_key(rt, map ? "entries" : "values"), 0, NULL);
    if (it == V_EXCEPTION) return it;
    if (!iterate(rt, it, clone_entry, &ec)) return V_EXCEPTION;
    return out;
  }
  case CL_ERROR: {
    value name = obj_get(rt, v, ATOM(rt, name)), message = obj_get(rt, v, ATOM(rt, message));
    if (name == V_EXCEPTION || message == V_EXCEPTION) return V_EXCEPTION;
    value ctor = obj_get(rt, cell_value(rt->global), is_string(name) ? key_from_string(rt, name) : name_key(rt, "Error"));
    if (ctor == V_EXCEPTION) return ctor;
    if (!is_constructor(ctor)) ctor = obj_get(rt, cell_value(rt->global), name_key(rt, "Error"));
    value m = message == V_UNDEFINED ? V_UNDEFINED : to_string(rt, message);
    if (m == V_EXCEPTION) return m;
    out = construct(rt, ctor, message == V_UNDEFINED ? 0 : 1, &m, ctor);
    if (out == V_EXCEPTION) return out;
    remember(cs, v, out);
    value stack = obj_get(rt, v, name_key(rt, "stack"));
    if (stack == V_EXCEPTION) return stack;
    if (is_string(stack)) obj_define(rt, as_object(out), name_key(rt, "stack"), stack, P_WRITABLE | P_CONFIGURABLE);
    value cause;
    int flags;
    int has = obj_get_own(rt, o, name_key(rt, "cause"), &cause, &flags);
    if (has < 0) return V_EXCEPTION;
    if (has && !(flags & P_ACCESSOR)) {
      if ((cause = clone(cs, cause)) == V_EXCEPTION) return V_EXCEPTION;
      obj_define(rt, as_object(out), name_key(rt, "cause"), cause, P_WRITABLE | P_CONFIGURABLE);
    }
    return out;
  }
  case CL_ARRAY: {
    bool ok;
    double n = length_of(rt, v, &ok);
    if (!ok) return V_EXCEPTION;
    out = array_new(rt, (uint32_t)n);
    remember(cs, v, out);
    break;
  }
  case CL_OBJECT: case CL_ARGUMENTS:
    out = obj_new(rt);
    remember(cs, v, out);
    break;
  default:
    if (is_callable(v)) return clone_error(rt, "function");
    return clone_error(rt, "object");
  }
  // Own enumerable string keys, in order.
  value keys = obj_own_keys(rt, o, KEYS_STRINGS | KEYS_ENUMERABLE);
  if (keys == V_EXCEPTION) return keys;
  object *ks = as_object(keys);
  for (uint32_t i = 0; i < ks->length; i++) {
    key k = key_from_string(rt, ks->elements[i]);
    int has = obj_has_own(rt, o, k);
    if (has < 0) return V_EXCEPTION;
    if (!has) continue;
    value pv = obj_get(rt, v, k);
    if (pv == V_EXCEPTION || (pv = clone(cs, pv)) == V_EXCEPTION) return V_EXCEPTION;
    obj_define(rt, as_object(out), k, pv, P_DEFAULT);
  }
  return out;
}

NATIVE(structured_clone) {
  clone_state cs = { rt, array_new(rt, 0), array_new(rt, 0) };
  root_range range;
  gc_push_roots(rt, &range, &cs.from, 2);
  value r = clone(&cs, ARG(0));
  gc_pop_roots(rt, &range);
  return r;
}

void init_global(runtime *rt) {
  object *g = rt->global;
  define_native(rt, g, "isNaN", global_is, 1, 0);
  define_native(rt, g, "isFinite", global_is, 1, 1);
  define_native(rt, g, "encodeURI", global_encode, 1, 0);
  define_native(rt, g, "encodeURIComponent", global_encode, 1, 1);
  define_native(rt, g, "decodeURI", global_decode, 1, 0);
  define_native(rt, g, "decodeURIComponent", global_decode, 1, 1);
  define_native(rt, g, "escape", global_escape, 1, 0);
  define_native(rt, g, "unescape", global_unescape, 1, 0);
  define_native(rt, g, "queueMicrotask", queue_microtask, 1, 0);
  define_native(rt, g, "structuredClone", structured_clone, 1, 0);
  obj_define(rt, g, name_key(rt, "NaN"), make_double(NAN), 0);
  obj_define(rt, g, name_key(rt, "Infinity"), make_double(INFINITY), 0);
  obj_define(rt, g, name_key(rt, "undefined"), V_UNDEFINED, 0);
}
