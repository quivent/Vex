// ArrayBuffer, SharedArrayBuffer, the typed arrays, DataView and Atomics.wait.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif
#include "builtins.h"

// ---- Buffers (buffer_object, typed_object, and TA_* live in engine.h for jit.c fast paths).
enum { K_INT8 = TA_INT8, K_UINT8 = TA_UINT8, K_UINT8C = TA_UINT8C, K_INT16 = TA_INT16, K_UINT16 = TA_UINT16,
       K_INT32 = TA_INT32, K_UINT32 = TA_UINT32, K_FLOAT16 = TA_FLOAT16, K_FLOAT32 = TA_FLOAT32,
       K_FLOAT64 = TA_FLOAT64, K_BIGINT64 = TA_BIGINT64, K_BIGUINT64 = TA_BIGUINT64, K_COUNT = TA_COUNT };
static const uint8_t kind_size[K_COUNT] = { 1, 1, 1, 2, 2, 4, 4, 2, 4, 8, 8, 8 };
static const char *const kind_name[K_COUNT] = { "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array",
  "Uint16Array", "Int32Array", "Uint32Array", "Float16Array", "Float32Array", "Float64Array", "BigInt64Array",
  "BigUint64Array" };
static const int kind_proto[K_COUNT] = { I_Int8ArrayPrototype, I_Uint8ArrayPrototype, I_Uint8ClampedArrayPrototype,
  I_Int16ArrayPrototype, I_Uint16ArrayPrototype, I_Int32ArrayPrototype, I_Uint32ArrayPrototype,
  I_Float16ArrayPrototype, I_Float32ArrayPrototype, I_Float64ArrayPrototype, I_BigInt64ArrayPrototype,
  I_BigUint64ArrayPrototype };
static value kind_ctor[K_COUNT];  // per process; set at init

typedef struct {
  object o;
  value buffer;
  size_t offset, fixed_length;  // bytes
  bool tracking;
} view_object;

static buffer_object *buf(value v) { return (buffer_object *)as_object(v); }

static void trace_typed(runtime *rt, object *o) { gc_mark_value(rt, ((typed_object *)o)->buffer); }
static void trace_view(runtime *rt, object *o) { gc_mark_value(rt, ((view_object *)o)->buffer); }
static void finalize_buffer(runtime *rt, object *o) {
  buffer_object *b = (buffer_object *)o;
  if (b->release) b->release(b->data, b->context);
  else free(b->data);
  b->data = NULL;
}

static value buffer_alloc(runtime *rt, object *proto, size_t length, size_t max_length, bool resizable, bool shared) {
  if (length > ((size_t)1 << 32) * 4 || max_length > ((size_t)1 << 32) * 4) return throw_error(rt, E_RANGE, "Out of memory");
  uint8_t *data = calloc(resizable ? (max_length ? max_length : 1) : (length ? length : 1), 1);
  if (!data) return throw_error(rt, E_RANGE, "Out of memory");
  buffer_object *b = (buffer_object *)obj_alloc(rt, shared ? CL_ARRAY_BUFFER : CL_ARRAY_BUFFER, proto, sizeof(buffer_object));
  b->data = data, b->length = length, b->max_length = resizable ? max_length : length;
  b->resizable = resizable, b->shared = shared;
  gc_account(rt, (ptrdiff_t)length);
  return cell_value(b);
}

// For the embedding API.
value array_buffer_external(runtime *rt, void *bytes, size_t length, void (*release)(void *, void *), void *context) {
  buffer_object *b = (buffer_object *)obj_alloc(rt, CL_ARRAY_BUFFER, intrinsic(rt, I_ArrayBufferPrototype), sizeof(buffer_object));
  b->data = bytes, b->length = b->max_length = length, b->release = release, b->context = context;
  if (!release) b->release = NULL;
  return cell_value(b);
}

uint8_t *buffer_bytes(value v, size_t *length) {
  if (!has_class(v, CL_ARRAY_BUFFER)) { *length = 0; return NULL; }
  buffer_object *b = buf(v);
  *length = b->detached ? 0 : b->length;
  return b->data;
}

// ---- Typed array geometry.
static bool out_of_bounds(typed_object *t) {
  buffer_object *b = buf(t->buffer);
  if (b->detached) return true;
  if (t->offset > b->length) return true;
  if (!t->tracking && t->offset + t->fixed_length * kind_size[t->kind] > b->length) return true;
  return false;
}

static size_t ta_length(typed_object *t) {
  if (out_of_bounds(t)) return 0;
  if (t->tracking) return (buf(t->buffer)->length - t->offset) / kind_size[t->kind];
  return t->fixed_length;
}

uint32_t typed_array_length(object *o) { return (uint32_t)ta_length((typed_object *)o); }

static uint8_t *ta_bytes(typed_object *t) { return buf(t->buffer)->data + t->offset; }

// Float16.
static double half_to_double(uint16_t h) {
  int s = h >> 15, e = (h >> 10) & 31, m = h & 1023;
  double v = e == 0 ? ldexp(m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexp(m + 1024, e - 25);
  return s ? -v : v;
}

static uint16_t double_to_half(double d) {
  uint16_t sign = signbit(d) ? 0x8000 : 0;
  if (d != d) return 0x7E00;
  d = fabs(d);
  if (isinf(d) || d >= 65520) return sign | 0x7C00;
  if (d < ldexp(1, -25)) {
    if (d > ldexp(1, -25)) return sign | 1;
    return sign;
  }
  int e;
  frexp(d, &e);  // d = f * 2^e, f in [0.5, 1)
  int exp = e - 1;  // d = 1.x * 2^exp
  if (exp < -14) {  // subnormal: units of 2^-24
    double units = d / ldexp(1, -24);
    double r = nearbyint(units);  // ties to even under the default rounding mode
    return sign | (uint16_t)r;
  }
  double mant = d / ldexp(1, exp) - 1;  // [0, 1)
  double r = nearbyint(mant * 1024);
  if (r == 1024) { r = 0; exp++; }
  if (exp > 15) return sign | 0x7C00;
  return sign | (uint16_t)((exp + 15) << 10) | (uint16_t)r;
}

static int64_t bigint_to_int64(value b) {
  bigint *x = (bigint *)as_cell(b);
  uint64_t m = x->count ? x->limbs[0] : 0;
  if (x->count > 1) m |= (uint64_t)x->limbs[1] << 32;
  return x->negative ? (int64_t)(0 - m) : (int64_t)m;
}

static value bigint_from_u64(runtime *rt, uint64_t u, bool is_signed) {
  if (is_signed && (int64_t)u < 0) {
    value v = bigint_from_double(rt, 0);
    (void)v;
    uint64_t m = 0 - u;
    value hi = bigint_from_double(rt, (double)(m >> 32));
    value shifted = bigint_binary(rt, OP_SHL, hi, bigint_from_double(rt, 32));
    value r = bigint_binary(rt, OP_ADD, shifted, bigint_from_double(rt, (double)(m & 0xFFFFFFFFu)));
    return bigint_negate(rt, r);
  }
  value hi = bigint_from_double(rt, (double)(u >> 32));
  value shifted = bigint_binary(rt, OP_SHL, hi, bigint_from_double(rt, 32));
  return bigint_binary(rt, OP_ADD, shifted, bigint_from_double(rt, (double)(u & 0xFFFFFFFFu)));
}

static value read_raw(runtime *rt, const uint8_t *p, int kind, bool little) {
  uint8_t bytes[8];
  int n = kind_size[kind];
  for (int i = 0; i < n; i++) bytes[i] = p[little ? i : n - 1 - i];
  switch (kind) {
  case K_INT8: return make_int((int8_t)bytes[0]);
  case K_UINT8: case K_UINT8C: return make_int(bytes[0]);
  case K_INT16: { int16_t v; memcpy(&v, bytes, 2); return make_int(v); }
  case K_UINT16: { uint16_t v; memcpy(&v, bytes, 2); return make_int(v); }
  case K_INT32: { int32_t v; memcpy(&v, bytes, 4); return make_int(v); }
  case K_UINT32: { uint32_t v; memcpy(&v, bytes, 4); return make_number(v); }
  case K_FLOAT16: { uint16_t v; memcpy(&v, bytes, 2); return make_number(half_to_double(v)); }
  case K_FLOAT32: { float v; memcpy(&v, bytes, 4); return make_number(v); }
  case K_FLOAT64: { double v; memcpy(&v, bytes, 8); return make_number(v); }
  case K_BIGINT64: { uint64_t v; memcpy(&v, bytes, 8); return bigint_from_u64(rt, v, true); }
  default: { uint64_t v; memcpy(&v, bytes, 8); return bigint_from_u64(rt, v, false); }
  }
}

// v is already a number (or a BigInt for the 64-bit kinds).
static void write_raw(uint8_t *p, int kind, value v, bool little) {
  uint8_t bytes[8];
  double d = is_number(v) ? as_double(v) : 0;
  switch (kind) {
  case K_INT8: case K_UINT8: bytes[0] = (uint8_t)double_to_int32(d); break;
  case K_UINT8C: bytes[0] = d != d || d <= 0 ? 0 : d >= 255 ? 255 : (uint8_t)nearbyint(d); break;
  case K_INT16: case K_UINT16: { uint16_t x = (uint16_t)double_to_int32(d); memcpy(bytes, &x, 2); break; }
  case K_INT32: case K_UINT32: { uint32_t x = (uint32_t)double_to_int32(d); memcpy(bytes, &x, 4); break; }
  case K_FLOAT16: { uint16_t x = double_to_half(d); memcpy(bytes, &x, 2); break; }
  case K_FLOAT32: { float x = (float)d; memcpy(bytes, &x, 4); break; }
  case K_FLOAT64: memcpy(bytes, &d, 8); break;
  default: { int64_t x = bigint_to_int64(v); memcpy(bytes, &x, 8); break; }
  }
  int n = kind_size[kind];
  for (int i = 0; i < n; i++) p[little ? i : n - 1 - i] = bytes[i];
}

static bool is_big_kind(int kind) { return kind >= K_BIGINT64; }

// The conversion the kind needs: ToNumber or ToBigInt.
static value convert_for(runtime *rt, int kind, value v) {
  if (is_big_kind(kind)) {
    value p = to_primitive(rt, v, 1);
    if (p == V_EXCEPTION) return p;
    if (is_bigint(p)) return p;
    if (p == V_TRUE || p == V_FALSE) return bigint_from_double(rt, p == V_TRUE);
    if (is_string(p)) {
      value b = bigint_from_string(rt, as_string(p));
      if (b == V_EMPTY) return throw_error(rt, E_SYNTAX, "Failed to parse String to BigInt");
      return b;
    }
    return throw_error(rt, E_TYPE, "Invalid argument type in ToBigInt operation");
  }
  if (is_number(v)) return v;
  double d;
  if (!to_number(rt, v, &d)) return V_EXCEPTION;
  return make_number(d);
}

bool typed_array_index(object *o, key k, uint32_t *index, bool *valid) {
  if (!key_is_index(k)) return false;
  *index = key_index(k);
  *valid = *index < ta_length((typed_object *)o);
  return true;
}

value typed_array_get(runtime *rt, object *o, uint32_t index) {
  typed_object *t = (typed_object *)o;
  if (index >= ta_length(t)) return V_UNDEFINED;
  return read_raw(rt, ta_bytes(t) + (size_t)index * kind_size[t->kind], t->kind, true);
}

bool typed_array_set(runtime *rt, object *o, uint32_t index, value v) {
  typed_object *t = (typed_object *)o;
  v = convert_for(rt, t->kind, v);
  if (v == V_EXCEPTION) return false;
  if (index < ta_length(t)) write_raw(ta_bytes(t) + (size_t)index * kind_size[t->kind], t->kind, v, true);
  return true;
}

// For the embedding API: the kind, the bytes, the byte offset and length.
bool typed_array_info(value v, int *kind, uint8_t **bytes, size_t *byte_offset, size_t *byte_length, value *buffer) {
  if (!has_class(v, CL_TYPED_ARRAY)) return false;
  typed_object *t = (typed_object *)as_object(v);
  *kind = t->kind;
  *bytes = buf(t->buffer)->data;
  *byte_offset = t->offset;
  *byte_length = ta_length(t) * kind_size[t->kind];
  if (buffer) *buffer = t->buffer;
  return true;
}

static value ta_new(runtime *rt, object *proto, int kind, value buffer, size_t offset, size_t length, bool tracking) {
  typed_object *t = (typed_object *)obj_alloc(rt, CL_TYPED_ARRAY, proto, sizeof(typed_object));
  t->buffer = buffer, t->offset = offset, t->fixed_length = length, t->tracking = tracking, t->kind = kind;
  t->o.length = (uint32_t)length;
  return cell_value(t);
}

value typed_array_new(runtime *rt, int kind, value buffer, size_t byte_offset, size_t length) {
  return ta_new(rt, intrinsic(rt, kind_proto[kind]), kind, buffer, byte_offset, length, false);
}

static value ta_alloc(runtime *rt, int kind, size_t length) {
  value b = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), length * kind_size[kind], 0, false, false);
  if (b == V_EXCEPTION) return b;
  return typed_array_new(rt, kind, b, 0, length);
}

value typed_array_alloc(runtime *rt, int kind, size_t length) { return ta_alloc(rt, kind, length); }

// ---- ArrayBuffer.
NATIVE(buffer_ctor) {
  bool shared = MAGIC;
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling %s constructor without new is invalid", shared ? "SharedArrayBuffer" : "ArrayBuffer");
  uint64_t length, max = 0;
  if (!to_index(rt, ARG(0), &length)) return V_EXCEPTION;
  bool resizable = false;
  if (is_object(ARG(1))) {
    value m = obj_get(rt, ARG(1), name_key(rt, shared ? "maxByteLength" : "maxByteLength"));
    if (m == V_EXCEPTION) return m;
    if (m != V_UNDEFINED) {
      if (!to_index(rt, m, &max)) return V_EXCEPTION;
      resizable = true;
      if (length > max) return throw_error(rt, E_RANGE, "byteLength exceeds maxByteLength");
    }
  }
  object *proto = proto_from_ctor(rt, new_target, shared ? I_SharedArrayBufferPrototype : I_ArrayBufferPrototype);
  if (!proto) return V_EXCEPTION;
  return buffer_alloc(rt, proto, (size_t)length, (size_t)max, resizable, shared);
}

static buffer_object *this_buffer(runtime *rt, value v, bool shared, const char *method) {
  if (!has_class(v, CL_ARRAY_BUFFER) || buf(v)->shared != shared) {
    throw_error(rt, E_TYPE, "%s.prototype.%s called on an incompatible receiver", shared ? "SharedArrayBuffer" : "ArrayBuffer", method);
    return NULL;
  }
  return buf(v);
}

enum { BG_LENGTH, BG_MAX, BG_RESIZABLE, BG_DETACHED, BG_GROWABLE };
NATIVE(buffer_getter) {
  bool shared = MAGIC >> 4;
  buffer_object *b = this_buffer(rt, this_value, shared, "byteLength");
  if (!b) return V_EXCEPTION;
  switch (MAGIC & 15) {
  case BG_LENGTH: return make_number(b->detached ? 0 : (double)b->length);
  case BG_MAX: return make_number(b->detached ? 0 : (double)b->max_length);
  case BG_RESIZABLE: case BG_GROWABLE: return make_bool(b->resizable);
  default: return make_bool(b->detached);
  }
}

NATIVE(buffer_is_view) { return make_bool(has_class(ARG(0), CL_TYPED_ARRAY) || has_class(ARG(0), CL_DATA_VIEW)); }

NATIVE(buffer_slice) {
  bool shared = MAGIC;
  buffer_object *b = this_buffer(rt, this_value, shared, "slice");
  if (!b) return V_EXCEPTION;
  if (b->detached) return throw_error(rt, E_TYPE, "Receiver is detached");
  double len = (double)b->length, start, end = len;
  if (!to_integer(rt, ARG(0), &start)) return V_EXCEPTION;
  if (ARG(1) != V_UNDEFINED && !to_integer(rt, ARG(1), &end)) return V_EXCEPTION;
  start = clamp_index(start, len), end = clamp_index(end, len);
  size_t n = end > start ? (size_t)(end - start) : 0;
  value out = buffer_alloc(rt, intrinsic(rt, shared ? I_SharedArrayBufferPrototype : I_ArrayBufferPrototype), n, 0, false, shared);
  if (out == V_EXCEPTION) return out;
  if (b->detached) return throw_error(rt, E_TYPE, "Receiver is detached");
  size_t available = b->length > (size_t)start ? b->length - (size_t)start : 0;
  memcpy(buf(out)->data, b->data + (size_t)start, n < available ? n : available);
  return out;
}

NATIVE(buffer_resize) {
  bool shared = MAGIC;
  buffer_object *b = this_buffer(rt, this_value, shared, shared ? "grow" : "resize");
  if (!b) return V_EXCEPTION;
  if (!b->resizable) return throw_error(rt, E_TYPE, "%s is not resizable", shared ? "SharedArrayBuffer" : "ArrayBuffer");
  uint64_t n;
  if (!to_index(rt, ARG(0), &n)) return V_EXCEPTION;
  if (b->detached) return throw_error(rt, E_TYPE, "Receiver is detached");
  if (n > b->max_length) return throw_error(rt, E_RANGE, "new length exceeds maxByteLength");
  if (shared && n < b->length) return throw_error(rt, E_RANGE, "SharedArrayBuffer cannot shrink");
  if (n > b->length) memset(b->data + b->length, 0, (size_t)n - b->length);
  b->length = (size_t)n;
  return V_UNDEFINED;
}

NATIVE(buffer_transfer) {  // magic 0 transfer, 1 transferToFixedLength
  buffer_object *b = this_buffer(rt, this_value, false, "transfer");
  if (!b) return V_EXCEPTION;
  uint64_t n = b->length;
  if (ARG(0) != V_UNDEFINED && !to_index(rt, ARG(0), &n)) return V_EXCEPTION;
  if (b->detached) return throw_error(rt, E_TYPE, "Receiver is detached");
  bool resizable = MAGIC == 0 && b->resizable;
  if (resizable && n > b->max_length) return throw_error(rt, E_RANGE, "new length exceeds maxByteLength");
  value out = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), (size_t)n, resizable ? b->max_length : 0, resizable, false);
  if (out == V_EXCEPTION) return out;
  memcpy(buf(out)->data, b->data, n < b->length ? (size_t)n : b->length);
  if (b->release) b->release(b->data, b->context);
  else free(b->data);
  b->data = NULL, b->release = NULL, b->length = 0, b->max_length = 0, b->detached = true;
  return out;
}

// ---- %TypedArray%.
static typed_object *this_ta(runtime *rt, value v, const char *method) {
  if (!has_class(v, CL_TYPED_ARRAY)) { throw_error(rt, E_TYPE, "%%TypedArray%%.prototype.%s called on an incompatible receiver", method); return NULL; }
  return (typed_object *)as_object(v);
}

static typed_object *valid_ta(runtime *rt, value v, const char *method) {
  typed_object *t = this_ta(rt, v, method);
  if (t && out_of_bounds(t)) { throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds"); return NULL; }
  return t;
}

// Creates a typed array of the constructor `c` (by species) with `length`, checked.
static value ta_create(runtime *rt, value c, int argc, value *argv, size_t min_length) {
  value r = construct(rt, c, argc, argv, c);
  if (r == V_EXCEPTION) return r;
  typed_object *t = valid_ta(rt, r, "constructor");
  if (!t) return V_EXCEPTION;
  if (argc == 1 && is_number(argv[0]) && ta_length(t) < min_length) return throw_error(rt, E_TYPE, "TypedArray is too small");
  return r;
}

static value ta_species_create(runtime *rt, typed_object *exemplar, int argc, value *argv, size_t min_length) {
  value fallback = kind_ctor[exemplar->kind];
  value c = species_constructor(rt, cell_value(exemplar), fallback);
  if (c == V_EXCEPTION) return c;
  value r = ta_create(rt, c, argc, argv, min_length);
  if (r == V_EXCEPTION) return r;
  if (is_big_kind(((typed_object *)as_object(r))->kind) != is_big_kind(exemplar->kind))
    return throw_error(rt, E_TYPE, "TypedArray content types differ");
  return r;
}

static value ta_get(runtime *rt, typed_object *t, size_t i) { return typed_array_get(rt, &t->o, (uint32_t)i); }

// Fills a new typed array from a list of values.
static value ta_from_list(runtime *rt, object *proto, int kind, value *items, uint32_t n) {
  value b = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), (size_t)n * kind_size[kind], 0, false, false);
  if (b == V_EXCEPTION) return b;
  value r = ta_new(rt, proto, kind, b, 0, n, false);
  for (uint32_t i = 0; i < n; i++) if (!typed_array_set(rt, as_object(r), i, items[i])) return V_EXCEPTION;
  return r;
}

typedef struct { value list; } collect_context;
static bool collect_each(runtime *rt, value v, void *context) { return array_push(rt, as_object(((collect_context *)context)->list), v); }

NATIVE(typed_ctor) {
  int kind = MAGIC;
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling %s constructor without new is invalid", kind_name[kind]);
  object *proto = proto_from_ctor(rt, new_target, kind_proto[kind]);
  if (!proto) return V_EXCEPTION;
  value a = ARG(0);
  if (!is_object(a)) {
    uint64_t n;
    if (!to_index(rt, a, &n)) return V_EXCEPTION;
    value b = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), (size_t)n * kind_size[kind], 0, false, false);
    if (b == V_EXCEPTION) return b;
    return ta_new(rt, proto, kind, b, 0, (size_t)n, false);
  }
  if (has_class(a, CL_ARRAY_BUFFER)) {
    buffer_object *b = buf(a);
    uint64_t offset = 0;
    if (!to_index(rt, ARG(1), &offset)) return V_EXCEPTION;
    if (offset % kind_size[kind]) return throw_error(rt, E_RANGE, "Start offset of %s should be a multiple of %d", kind_name[kind], kind_size[kind]);
    uint64_t length = 0;
    bool has_length = ARG(2) != V_UNDEFINED;
    if (has_length && !to_index(rt, ARG(2), &length)) return V_EXCEPTION;
    if (b->detached) return throw_error(rt, E_TYPE, "Buffer is detached");
    if (!has_length && b->resizable && !b->shared) {
      if (offset > b->length) return throw_error(rt, E_RANGE, "Start offset is outside the bounds of the buffer");
      return ta_new(rt, proto, kind, a, (size_t)offset, 0, true);
    }
    if (!has_length) {
      if (b->length % kind_size[kind]) return throw_error(rt, E_RANGE, "Byte length of %s should be a multiple of %d", kind_name[kind], kind_size[kind]);
      if (offset > b->length) return throw_error(rt, E_RANGE, "Start offset is outside the bounds of the buffer");
      length = (b->length - offset) / kind_size[kind];
    } else if (offset + length * kind_size[kind] > b->length) {
      return throw_error(rt, E_RANGE, "Length out of range of buffer");
    }
    return ta_new(rt, proto, kind, a, (size_t)offset, (size_t)length, false);
  }
  if (has_class(a, CL_TYPED_ARRAY)) {
    typed_object *src = (typed_object *)as_object(a);
    if (out_of_bounds(src)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
    if (is_big_kind(src->kind) != is_big_kind(kind)) return throw_error(rt, E_TYPE, "Content types differ");
    size_t n = ta_length(src);
    value b = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), n * kind_size[kind], 0, false, false);
    if (b == V_EXCEPTION) return b;
    value r = ta_new(rt, proto, kind, b, 0, n, false);
    if (src->kind == kind) memcpy(ta_bytes((typed_object *)as_object(r)), ta_bytes(src), n * kind_size[kind]);
    else for (size_t i = 0; i < n; i++) typed_array_set(rt, as_object(r), (uint32_t)i, ta_get(rt, src, i));
    return r;
  }
  // An iterable or an array-like.
  value using = obj_get(rt, a, rt->symbols[S_iterator]);
  if (using == V_EXCEPTION) return using;
  value list;
  if (!is_nullish(using)) {
    collect_context cc = { array_new(rt, 0) };
    if (!iterate(rt, a, collect_each, &cc)) return V_EXCEPTION;
    list = cc.list;
  } else {
    bool ok;
    double n = length_of(rt, a, &ok);
    if (!ok) return V_EXCEPTION;
    list = array_new(rt, 0);
    for (double i = 0; i < n; i++) {
      value v = obj_get(rt, a, index_key((uint32_t)i));
      if (v == V_EXCEPTION) return v;
      array_push(rt, as_object(list), v);
    }
  }
  object *l = as_object(list);
  return ta_from_list(rt, proto, kind, l->elements, l->length);
}

NATIVE(typed_abstract) { return throw_error(rt, E_TYPE, "Abstract class TypedArray not directly constructable"); }

NATIVE(typed_from) {
  value c = this_value;
  if (!is_constructor(c)) return throw_error(rt, E_TYPE, "TypedArray.from: this is not a constructor");
  value mapper = ARG(1);
  if (mapper != V_UNDEFINED && !is_callable(mapper)) return throw_error(rt, E_TYPE, "TypedArray.from: mapper is not a function");
  value src = ARG(0);
  value using = is_object(src) || is_string(src) ? obj_get(rt, src, rt->symbols[S_iterator]) : V_UNDEFINED;
  if (using == V_EXCEPTION) return using;
  value list;
  if (!is_nullish(using)) {
    collect_context cc = { array_new(rt, 0) };
    if (!iterate(rt, src, collect_each, &cc)) return V_EXCEPTION;
    list = cc.list;
  } else {
    value o = to_object(rt, src);
    if (o == V_EXCEPTION) return o;
    bool ok;
    double n = length_of(rt, o, &ok);
    if (!ok) return V_EXCEPTION;
    list = array_new(rt, 0);
    for (double i = 0; i < n; i++) {
      value v = obj_get(rt, o, index_key((uint32_t)i));
      if (v == V_EXCEPTION) return v;
      array_push(rt, as_object(list), v);
    }
  }
  object *l = as_object(list);
  value len = make_number(l->length);
  value r = ta_create(rt, c, 1, &len, l->length);
  if (r == V_EXCEPTION) return r;
  for (uint32_t i = 0; i < l->length; i++) {
    value v = l->elements[i];
    if (mapper != V_UNDEFINED) {
      value args[2] = { v, make_number(i) };
      if ((v = call(rt, mapper, ARG(2), 2, args)) == V_EXCEPTION) return v;
    }
    if (!obj_set(rt, r, index_key(i), v, true)) return V_EXCEPTION;
  }
  return r;
}

NATIVE(typed_of) {
  value c = this_value;
  if (!is_constructor(c)) return throw_error(rt, E_TYPE, "TypedArray.of: this is not a constructor");
  value len = make_number(argc);
  value r = ta_create(rt, c, 1, &len, (size_t)argc);
  if (r == V_EXCEPTION) return r;
  for (int i = 0; i < argc; i++) if (!obj_set(rt, r, index_key((uint32_t)i), argv[i], true)) return V_EXCEPTION;
  return r;
}

enum { TG_BUFFER, TG_BYTE_LENGTH, TG_BYTE_OFFSET, TG_LENGTH, TG_TAG };
NATIVE(typed_getter) {
  if (MAGIC == TG_TAG) {
    if (!has_class(this_value, CL_TYPED_ARRAY)) return V_UNDEFINED;
    return str_from_ascii(rt, kind_name[((typed_object *)as_object(this_value))->kind]);
  }
  typed_object *t = this_ta(rt, this_value, "getter");
  if (!t) return V_EXCEPTION;
  switch (MAGIC) {
  case TG_BUFFER: return t->buffer;
  case TG_BYTE_LENGTH: return make_number((double)(ta_length(t) * kind_size[t->kind]));
  case TG_BYTE_OFFSET: return make_number(out_of_bounds(t) ? 0 : (double)t->offset);
  default: return make_number((double)ta_length(t));
  }
}

// The callback methods: every, some, find, findIndex, findLast, findLastIndex, forEach, map, filter.
enum { TC_EVERY, TC_SOME, TC_FIND, TC_FIND_INDEX, TC_FIND_LAST, TC_FIND_LAST_INDEX, TC_FOR_EACH, TC_MAP, TC_FILTER };
NATIVE(typed_callback) {
  typed_object *t = valid_ta(rt, this_value, "callback method");
  if (!t) return V_EXCEPTION;
  value fnv = ARG(0);
  if (!is_callable(fnv)) return throw_error(rt, E_TYPE, "TypedArray method requires a function");
  size_t n = ta_length(t);
  bool backwards = MAGIC == TC_FIND_LAST || MAGIC == TC_FIND_LAST_INDEX;
  value kept = MAGIC == TC_FILTER ? array_new(rt, 0) : V_UNDEFINED;
  value out = V_UNDEFINED;
  if (MAGIC == TC_MAP) {
    value len = make_number((double)n);
    if ((out = ta_species_create(rt, t, 1, &len, n)) == V_EXCEPTION) return out;
  }
  for (size_t j = 0; j < n; j++) {
    size_t i = backwards ? n - 1 - j : j;
    value v = ta_get(rt, t, i);
    value args[3] = { v, make_number((double)i), this_value };
    value r = call(rt, fnv, ARG(1), 3, args);
    if (r == V_EXCEPTION) return r;
    switch (MAGIC) {
    case TC_EVERY: if (!to_boolean(r)) return V_FALSE; break;
    case TC_SOME: if (to_boolean(r)) return V_TRUE; break;
    case TC_FIND: case TC_FIND_LAST: if (to_boolean(r)) return v; break;
    case TC_FIND_INDEX: case TC_FIND_LAST_INDEX: if (to_boolean(r)) return make_number((double)i); break;
    case TC_MAP: if (!obj_set(rt, out, index_key((uint32_t)i), r, true)) return V_EXCEPTION; break;
    case TC_FILTER: if (to_boolean(r)) array_push(rt, as_object(kept), v); break;
    }
  }
  switch (MAGIC) {
  case TC_EVERY: return V_TRUE;
  case TC_SOME: return V_FALSE;
  case TC_FIND_INDEX: case TC_FIND_LAST_INDEX: return make_int(-1);
  case TC_MAP: return out;
  case TC_FILTER: {
    object *k = as_object(kept);
    value len = make_number(k->length);
    value r = ta_species_create(rt, t, 1, &len, k->length);
    if (r == V_EXCEPTION) return r;
    for (uint32_t i = 0; i < k->length; i++) if (!obj_set(rt, r, index_key(i), k->elements[i], true)) return V_EXCEPTION;
    return r;
  }
  default: return V_UNDEFINED;
  }
}

NATIVE(typed_reduce) {  // magic 1: reduceRight
  typed_object *t = valid_ta(rt, this_value, "reduce");
  if (!t) return V_EXCEPTION;
  if (!is_callable(ARG(0))) return throw_error(rt, E_TYPE, "TypedArray.prototype.reduce requires a function");
  size_t n = ta_length(t), j = 0;
  value acc;
  if (argc > 1) acc = argv[1];
  else {
    if (!n) return throw_error(rt, E_TYPE, "Reduce of empty array with no initial value");
    acc = ta_get(rt, t, MAGIC ? n - 1 : 0);
    j = 1;
  }
  for (; j < n; j++) {
    size_t i = MAGIC ? n - 1 - j : j;
    value args[4] = { acc, ta_get(rt, t, i), make_number((double)i), this_value };
    if ((acc = call(rt, ARG(0), V_UNDEFINED, 4, args)) == V_EXCEPTION) return acc;
  }
  return acc;
}

NATIVE(typed_at) {
  typed_object *t = valid_ta(rt, this_value, "at");
  if (!t) return V_EXCEPTION;
  double i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  double n = (double)ta_length(t);
  if (i < 0) i += n;
  if (i < 0 || i >= n) return V_UNDEFINED;
  return ta_get(rt, t, (size_t)i);
}

NATIVE(typed_fill) {
  typed_object *t = valid_ta(rt, this_value, "fill");
  if (!t) return V_EXCEPTION;
  value v = convert_for(rt, t->kind, ARG(0));
  if (v == V_EXCEPTION) return v;
  double n = (double)ta_length(t), start, end = n;
  if (!to_integer(rt, ARG(1), &start)) return V_EXCEPTION;
  if (ARG(2) != V_UNDEFINED && !to_integer(rt, ARG(2), &end)) return V_EXCEPTION;
  if (out_of_bounds(t)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
  start = clamp_index(start, n), end = clamp_index(end, n);
  size_t limit = ta_length(t);
  for (size_t i = (size_t)start; i < (size_t)end && i < limit; i++) write_raw(ta_bytes(t) + i * kind_size[t->kind], t->kind, v, true);
  return this_value;
}

enum { TS_INCLUDES, TS_INDEX_OF, TS_LAST_INDEX_OF };
NATIVE(typed_search) {
  typed_object *t = valid_ta(rt, this_value, "indexOf");
  if (!t) return V_EXCEPTION;
  double n = (double)ta_length(t);
  if (n == 0) return MAGIC == TS_INCLUDES ? V_FALSE : make_int(-1);
  double from = MAGIC == TS_LAST_INDEX_OF ? n - 1 : 0;
  if (argc > 1 && !to_integer(rt, argv[1], &from)) return V_EXCEPTION;
  if (MAGIC == TS_LAST_INDEX_OF) {
    from = from < 0 ? n + from : fmin(from, n - 1);
    for (double i = from; i >= 0; i--) {
      value v = ta_get(rt, t, (size_t)i);
      if (v != V_UNDEFINED && strict_equal(v, ARG(0))) return make_number(i);
    }
    return make_int(-1);
  }
  from = from < 0 ? fmax(0, n + from) : from;
  for (double i = from; i < n; i++) {
    value v = ta_get(rt, t, (size_t)i);
    if (MAGIC == TS_INCLUDES ? same_value_zero(v, ARG(0)) : (v != V_UNDEFINED && strict_equal(v, ARG(0))))
      return MAGIC == TS_INCLUDES ? V_TRUE : make_number(i);
  }
  return MAGIC == TS_INCLUDES ? V_FALSE : make_int(-1);
}

NATIVE(typed_join) {
  typed_object *t = valid_ta(rt, this_value, "join");
  if (!t) return V_EXCEPTION;
  value sep = ARG(0) == V_UNDEFINED ? str_from_ascii(rt, ",") : to_string(rt, ARG(0));
  if (sep == V_EXCEPTION) return sep;
  builder b;
  sb_init(&b);
  size_t n = ta_length(t);
  for (size_t i = 0; i < n; i++) {
    if (i) sb_string(&b, as_string(sep));
    value v = ta_get(rt, t, i);
    if (v == V_UNDEFINED) continue;
    value s = to_string(rt, v);
    if (s == V_EXCEPTION) { sb_free(&b); return s; }
    sb_string(&b, as_string(s));
  }
  return sb_finish(rt, &b);
}

NATIVE(typed_reverse) {
  typed_object *t = valid_ta(rt, this_value, "reverse");
  if (!t) return V_EXCEPTION;
  size_t n = ta_length(t), w = kind_size[t->kind];
  uint8_t *p = ta_bytes(t), tmp[8];
  for (size_t i = 0; i < n / 2; i++) {
    memcpy(tmp, p + i * w, w);
    memcpy(p + i * w, p + (n - 1 - i) * w, w);
    memcpy(p + (n - 1 - i) * w, tmp, w);
  }
  return this_value;
}

NATIVE(typed_set) {
  typed_object *t = this_ta(rt, this_value, "set");
  if (!t) return V_EXCEPTION;
  double offset;
  if (!to_integer(rt, ARG(1), &offset)) return V_EXCEPTION;
  if (offset < 0) return throw_error(rt, E_RANGE, "offset is out of bounds");
  if (out_of_bounds(t)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
  size_t n = ta_length(t);
  value src = ARG(0);
  if (has_class(src, CL_TYPED_ARRAY)) {
    typed_object *s = (typed_object *)as_object(src);
    if (out_of_bounds(s)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
    if (is_big_kind(s->kind) != is_big_kind(t->kind)) return throw_error(rt, E_TYPE, "Content types differ");
    size_t m = ta_length(s);
    if (m + offset > n) return throw_error(rt, E_RANGE, "offset is out of bounds");
    if (s->kind == t->kind) { memmove(ta_bytes(t) + (size_t)offset * kind_size[t->kind], ta_bytes(s), m * kind_size[t->kind]); return V_UNDEFINED; }
    // Different kinds over possibly the same memory: read everything first.
    value list = array_new(rt, 0);
    for (size_t i = 0; i < m; i++) array_push(rt, as_object(list), ta_get(rt, s, i));
    for (size_t i = 0; i < m; i++) typed_array_set(rt, &t->o, (uint32_t)(offset + i), as_object(list)->elements[i]);
    return V_UNDEFINED;
  }
  value o = to_object(rt, src);
  if (o == V_EXCEPTION) return o;
  bool ok;
  double m = length_of(rt, o, &ok);
  if (!ok) return V_EXCEPTION;
  if (m + offset > n) return throw_error(rt, E_RANGE, "offset is out of bounds");
  for (double i = 0; i < m; i++) {
    value v = obj_get(rt, o, index_key((uint32_t)i));
    if (v == V_EXCEPTION) return v;
    if (!typed_array_set(rt, &t->o, (uint32_t)(offset + i), v)) return V_EXCEPTION;
  }
  return V_UNDEFINED;
}

NATIVE(typed_slice) {
  typed_object *t = valid_ta(rt, this_value, "slice");
  if (!t) return V_EXCEPTION;
  double n = (double)ta_length(t), start, end = n;
  if (!to_integer(rt, ARG(0), &start)) return V_EXCEPTION;
  if (ARG(1) != V_UNDEFINED && !to_integer(rt, ARG(1), &end)) return V_EXCEPTION;
  start = clamp_index(start, n), end = clamp_index(end, n);
  size_t count = end > start ? (size_t)(end - start) : 0;
  value len = make_number((double)count);
  value r = ta_species_create(rt, t, 1, &len, count);
  if (r == V_EXCEPTION) return r;
  if (!count) return r;
  if (out_of_bounds(t)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
  typed_object *d = (typed_object *)as_object(r);
  size_t limit = ta_length(t);
  if (end > (double)limit) end = (double)limit;
  if (d->kind == t->kind) {
    size_t w = kind_size[t->kind];
    memmove(ta_bytes(d), ta_bytes(t) + (size_t)start * w, (size_t)(end - start) * w);
  } else {
    for (size_t i = 0; i < (size_t)(end - start); i++) typed_array_set(rt, &d->o, (uint32_t)i, ta_get(rt, t, (size_t)start + i));
  }
  return r;
}

NATIVE(typed_subarray) {
  typed_object *t = this_ta(rt, this_value, "subarray");
  if (!t) return V_EXCEPTION;
  double n = (double)ta_length(t), start, end = n;
  if (!to_integer(rt, ARG(0), &start)) return V_EXCEPTION;
  bool open = ARG(1) == V_UNDEFINED;
  if (!open && !to_integer(rt, ARG(1), &end)) return V_EXCEPTION;
  start = clamp_index(start, n), end = clamp_index(end, n);
  double offset = (double)t->offset + start * kind_size[t->kind];
  value args[3] = { t->buffer, make_number(offset), make_number(end > start ? end - start : 0) };
  value fallback = kind_ctor[t->kind];
  value c = species_constructor(rt, this_value, fallback);
  if (c == V_EXCEPTION) return c;
  int count = t->tracking && open ? 2 : 3;
  value r = construct(rt, c, count, args, c);
  if (r == V_EXCEPTION) return r;
  if (!valid_ta(rt, r, "subarray")) return V_EXCEPTION;
  return r;
}

static int compare_numbers(runtime *rt, value a, value b) {
  if (is_bigint(a)) return bigint_compare(a, b);
  double x = as_double(a), y = as_double(b);
  if (x != x) return y != y ? 0 : 1;
  if (y != y) return -1;
  if (x < y) return -1;
  if (x > y) return 1;
  if (x == 0 && y == 0) return signbit(x) && !signbit(y) ? -1 : !signbit(x) && signbit(y) ? 1 : 0;
  return 0;
}

static runtime *sort_rt;
static int qsort_numbers(const void *a, const void *b) { return compare_numbers(sort_rt, *(const value *)a, *(const value *)b); }

static bool sort_into(runtime *rt, typed_object *t, value comparator, value *items, size_t n) {
  if (comparator == V_UNDEFINED) {
    // A stable merge is not needed: equal numbers are indistinguishable.
    sort_rt = rt;
    qsort(items, n, sizeof(value), qsort_numbers);
    return true;
  }
  return sort_values(rt, items, (uint32_t)n, comparator);
}

NATIVE(typed_sort) {  // magic 1: toSorted
  if (ARG(0) != V_UNDEFINED && !is_callable(ARG(0))) return throw_error(rt, E_TYPE, "The comparison function must be either a function or undefined");
  typed_object *t = valid_ta(rt, this_value, "sort");
  if (!t) return V_EXCEPTION;
  size_t n = ta_length(t);
  value list = array_new(rt, 0);
  for (size_t i = 0; i < n; i++) array_push(rt, as_object(list), ta_get(rt, t, i));
  if (!sort_into(rt, t, ARG(0), as_object(list)->elements, n)) return V_EXCEPTION;
  value target = this_value;
  if (MAGIC) {
    if ((target = ta_alloc(rt, t->kind, n)) == V_EXCEPTION) return target;
  }
  for (size_t i = 0; i < n; i++) typed_array_set(rt, as_object(target), (uint32_t)i, as_object(list)->elements[i]);
  return target;
}

NATIVE(typed_to_reversed) {
  typed_object *t = valid_ta(rt, this_value, "toReversed");
  if (!t) return V_EXCEPTION;
  size_t n = ta_length(t);
  value r = ta_alloc(rt, t->kind, n);
  if (r == V_EXCEPTION) return r;
  for (size_t i = 0; i < n; i++) typed_array_set(rt, as_object(r), (uint32_t)i, ta_get(rt, t, n - 1 - i));
  return r;
}

NATIVE(typed_with) {
  typed_object *t = valid_ta(rt, this_value, "with");
  if (!t) return V_EXCEPTION;
  double n = (double)ta_length(t), i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0) i += n;
  value v = convert_for(rt, t->kind, ARG(1));
  if (v == V_EXCEPTION) return v;
  if (i < 0 || i >= (double)ta_length(t)) return throw_error(rt, E_RANGE, "Invalid typed array index");
  value r = ta_alloc(rt, t->kind, (size_t)n);
  if (r == V_EXCEPTION) return r;
  for (size_t k = 0; k < (size_t)n; k++) typed_array_set(rt, as_object(r), (uint32_t)k, k == (size_t)i ? v : ta_get(rt, t, k));
  return r;
}

NATIVE(typed_copy_within) {
  typed_object *t = valid_ta(rt, this_value, "copyWithin");
  if (!t) return V_EXCEPTION;
  double n = (double)ta_length(t), target, start, end = n;
  if (!to_integer(rt, ARG(0), &target) || !to_integer(rt, ARG(1), &start)) return V_EXCEPTION;
  if (ARG(2) != V_UNDEFINED && !to_integer(rt, ARG(2), &end)) return V_EXCEPTION;
  target = clamp_index(target, n), start = clamp_index(start, n), end = clamp_index(end, n);
  double count = fmin(end - start, n - target);
  if (count > 0) {
    if (out_of_bounds(t)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
    size_t limit = ta_length(t), w = kind_size[t->kind];
    if (target + count > (double)limit) count = (double)limit - target;
    if (start + count > (double)limit) count = (double)limit - start;
    if (count > 0) memmove(ta_bytes(t) + (size_t)target * w, ta_bytes(t) + (size_t)start * w, (size_t)count * w);
  }
  return this_value;
}

NATIVE(typed_iterator) {  // magic: 0 keys, 1 values, 2 entries
  if (!valid_ta(rt, this_value, "iterator")) return V_EXCEPTION;
  return create_array_iterator(rt, this_value, MAGIC);
}

NATIVE(typed_to_locale_string) {
  typed_object *t = valid_ta(rt, this_value, "toLocaleString");
  if (!t) return V_EXCEPTION;
  builder b;
  sb_init(&b);
  size_t n = ta_length(t);
  for (size_t i = 0; i < n; i++) {
    if (i) sb_char(&b, ',');
    value s = call_method(rt, ta_get(rt, t, i), name_key(rt, "toLocaleString"), 0, NULL);
    if (s == V_EXCEPTION || (s = to_string(rt, s)) == V_EXCEPTION) { sb_free(&b); return V_EXCEPTION; }
    sb_string(&b, as_string(s));
  }
  return sb_finish(rt, &b);
}

// ---- DataView.
NATIVE(view_ctor) {
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling DataView constructor without new is invalid");
  if (!has_class(ARG(0), CL_ARRAY_BUFFER)) return throw_error(rt, E_TYPE, "First argument to DataView constructor must be an ArrayBuffer");
  buffer_object *b = buf(ARG(0));
  uint64_t offset;
  if (!to_index(rt, ARG(1), &offset)) return V_EXCEPTION;
  if (b->detached) return throw_error(rt, E_TYPE, "Buffer is detached");
  if (offset > b->length) return throw_error(rt, E_RANGE, "Start offset is outside the bounds of the buffer");
  bool tracking = ARG(2) == V_UNDEFINED && b->resizable && !b->shared;
  uint64_t length = b->length - offset;
  if (ARG(2) != V_UNDEFINED) {
    if (!to_index(rt, ARG(2), &length)) return V_EXCEPTION;
    if (offset + length > b->length) return throw_error(rt, E_RANGE, "Invalid DataView length");
  }
  object *proto = proto_from_ctor(rt, new_target, I_DataViewPrototype);
  if (!proto) return V_EXCEPTION;
  if (b->detached) return throw_error(rt, E_TYPE, "Buffer is detached");
  view_object *v = (view_object *)obj_alloc(rt, CL_DATA_VIEW, proto, sizeof(view_object));
  v->buffer = ARG(0), v->offset = (size_t)offset, v->fixed_length = (size_t)length, v->tracking = tracking;
  return cell_value(v);
}

static bool view_bounds(view_object *v, size_t *length) {
  buffer_object *b = buf(v->buffer);
  if (b->detached || v->offset > b->length) return false;
  if (v->tracking) *length = b->length - v->offset;
  else {
    if (v->offset + v->fixed_length > b->length) return false;
    *length = v->fixed_length;
  }
  return true;
}

enum { VG_BUFFER, VG_BYTE_LENGTH, VG_BYTE_OFFSET };
NATIVE(view_getter) {
  if (!has_class(this_value, CL_DATA_VIEW)) return throw_error(rt, E_TYPE, "DataView getter called on an incompatible receiver");
  view_object *v = (view_object *)as_object(this_value);
  if (MAGIC == VG_BUFFER) return v->buffer;
  size_t length;
  if (!view_bounds(v, &length)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
  return make_number(MAGIC == VG_BYTE_LENGTH ? (double)length : (double)v->offset);
}

NATIVE(view_access) {  // magic: kind | 16 for set
  int kind = MAGIC & 15;
  bool set = MAGIC & 16;
  if (!has_class(this_value, CL_DATA_VIEW)) return throw_error(rt, E_TYPE, "DataView method called on an incompatible receiver");
  view_object *v = (view_object *)as_object(this_value);
  uint64_t index;
  if (!to_index(rt, ARG(0), &index)) return V_EXCEPTION;
  value x = V_UNDEFINED;
  if (set && (x = convert_for(rt, kind, ARG(1))) == V_EXCEPTION) return x;
  bool little = to_boolean(set ? ARG(2) : ARG(1));
  size_t length;
  if (!view_bounds(v, &length)) return throw_error(rt, E_TYPE, "Underlying ArrayBuffer has been detached from the view or out-of-bounds");
  if (index + kind_size[kind] > length) return throw_error(rt, E_RANGE, "Out of bounds access");
  uint8_t *p = buf(v->buffer)->data + v->offset + index;
  if (set) { write_raw(p, kind, x, little); return V_UNDEFINED; }
  return read_raw(rt, p, kind, little);
}

// ---- Atomics: wait, as a sleep (the one use in the corpus), and notify, which wakes no one.
NATIVE(atomics_wait) {
  if (!has_class(ARG(0), CL_TYPED_ARRAY)) return throw_error(rt, E_TYPE, "Atomics.wait requires an Int32Array or BigInt64Array");
  typed_object *t = (typed_object *)as_object(ARG(0));
  if (t->kind != K_INT32 && t->kind != K_BIGINT64) return throw_error(rt, E_TYPE, "Atomics.wait requires an Int32Array or BigInt64Array");
  uint64_t index;
  if (!to_index(rt, ARG(1), &index)) return V_EXCEPTION;
  if (index >= ta_length(t)) return throw_error(rt, E_RANGE, "Invalid atomic access index");
  value expected = convert_for(rt, t->kind, ARG(2));
  if (expected == V_EXCEPTION) return expected;
  double timeout = INFINITY;
  if (ARG(3) != V_UNDEFINED && !to_number(rt, ARG(3), &timeout)) return V_EXCEPTION;
  if (timeout != timeout) timeout = INFINITY;
  value current = ta_get(rt, t, (size_t)index);
  bool equal = is_bigint(current) ? bigint_compare(current, expected) == 0 : as_double(current) == as_double(expected);
  if (!equal) return str_from_ascii(rt, "not-equal");
  if (isinf(timeout)) return throw_error(rt, E_TYPE, "Atomics.wait with no timeout would block forever");
  if (timeout > 0) {
#ifdef _WIN32
    Sleep((DWORD)timeout);
#else
    struct timespec ts = { (time_t)(timeout / 1000), (long)(fmod(timeout, 1000) * 1e6) };
    nanosleep(&ts, NULL);
#endif
  }
  return str_from_ascii(rt, "timed-out");
}

NATIVE(atomics_notify) { return make_int(0); }

NATIVE(species_getter) { return this_value; }

// ---- ES2025 Uint8Array Hex & Base64 (toHex, fromHex, setFromHex, toBase64, fromBase64, setFromBase64).
static typed_object *require_uint8(runtime *rt, value v, const char *name) {
  if (!has_class(v, CL_TYPED_ARRAY) || ((typed_object *)as_object(v))->kind != K_UINT8) {
    throw_error(rt, E_TYPE, "%s requires a Uint8Array", name);
    return NULL;
  }
  typed_object *t = (typed_object *)as_object(v);
  if (out_of_bounds(t)) {
    throw_error(rt, E_TYPE, "TypedArray buffer is detached");
    return NULL;
  }
  return t;
}

static int hex_val(uint32_t c) {
  if (c >= '0' && c <= '9') return (int)(c - '0');
  if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
  if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
  return -1;
}

static value make_rw_result(runtime *rt, size_t read, size_t written) {
  value o = obj_new(rt);
  root_range range;
  gc_push_roots(rt, &range, &o, 1);
  obj_define(rt, as_object(o), name_key(rt, "read"), make_number((double)read), P_WRITABLE | P_ENUMERABLE | P_CONFIGURABLE);
  obj_define(rt, as_object(o), name_key(rt, "written"), make_number((double)written), P_WRITABLE | P_ENUMERABLE | P_CONFIGURABLE);
  gc_pop_roots(rt, &range);
  return o;
}

NATIVE(uint8_to_hex) {
  typed_object *t = require_uint8(rt, this_value, "Uint8Array.prototype.toHex");
  if (!t) return V_EXCEPTION;
  size_t n = ta_length(t);
  if (!n) return str_from_latin1(rt, "", 0);
  static const char hex[] = "0123456789abcdef";
  const uint8_t *src = ta_bytes(t);
  char *out = malloc(n * 2);
  if (!out) return throw_error(rt, E_RANGE, "Out of memory");
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = hex[src[i] >> 4];
    out[i * 2 + 1] = hex[src[i] & 15];
  }
  value r = str_from_latin1(rt, out, n * 2);
  free(out);
  return r;
}

NATIVE(uint8_from_hex) {
  value s = ARG(0);
  if (!is_string(s)) return throw_error(rt, E_TYPE, "Uint8Array.fromHex requires a string");
  string *st = as_string(s);
  if (st->length & 1) return throw_error(rt, E_SYNTAX, "Hex string must have an even length");
  size_t out_len = st->length / 2;
  value ab = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), out_len, out_len, false, false);
  if (ab == V_EXCEPTION) return V_EXCEPTION;
  uint8_t *dst = buf(ab)->data;
  for (size_t i = 0; i < out_len; i++) {
    int hi = hex_val(str_at(st, (uint32_t)(i * 2)));
    int lo = hex_val(str_at(st, (uint32_t)(i * 2 + 1)));
    if (hi < 0 || lo < 0) return throw_error(rt, E_SYNTAX, "Invalid hex character");
    dst[i] = (uint8_t)((hi << 4) | lo);
  }
  return ta_new(rt, intrinsic(rt, I_Uint8ArrayPrototype), K_UINT8, ab, 0, out_len, false);
}

NATIVE(uint8_set_from_hex) {
  typed_object *t = require_uint8(rt, this_value, "Uint8Array.prototype.setFromHex");
  if (!t) return V_EXCEPTION;
  value s = ARG(0);
  if (!is_string(s)) return throw_error(rt, E_TYPE, "Uint8Array.prototype.setFromHex requires a string");
  string *st = as_string(s);
  if (st->length & 1) return throw_error(rt, E_SYNTAX, "Hex string must have an even length");
  size_t max_bytes = ta_length(t), avail = st->length / 2, count = avail < max_bytes ? avail : max_bytes;
  uint8_t *dst = ta_bytes(t);
  size_t i = 0;
  for (; i < count; i++) {
    int hi = hex_val(str_at(st, (uint32_t)(i * 2)));
    int lo = hex_val(str_at(st, (uint32_t)(i * 2 + 1)));
    if (hi < 0 || lo < 0) return throw_error(rt, E_SYNTAX, "Invalid hex character");
    dst[i] = (uint8_t)((hi << 4) | lo);
  }
  return make_rw_result(rt, i * 2, i);
}

static bool parse_b64_options(runtime *rt, value opts, bool *url_safe, bool *omit_padding, int *last_chunk, bool for_encode) {
  *url_safe = false;
  if (omit_padding) *omit_padding = false;
  if (last_chunk) *last_chunk = 0;  // 0=loose, 1=strict, 2=stop-before-partial
  if (is_undefined(opts)) return true;
  if (!is_object(opts)) { throw_error(rt, E_TYPE, "options must be an object"); return false; }
  value alpha = obj_get(rt, opts, name_key(rt, "alphabet"));
  if (alpha == V_EXCEPTION) return false;
  if (!is_undefined(alpha)) {
    if (!is_string(alpha)) { throw_error(rt, E_TYPE, "alphabet must be 'base64' or 'base64url'"); return false; }
    string *a = as_string(alpha);
    if (a->length == 6 && !(a->h.bits & STR_WIDE) && memcmp(a->u.narrow, "base64", 6) == 0) *url_safe = false;
    else if (a->length == 9 && !(a->h.bits & STR_WIDE) && memcmp(a->u.narrow, "base64url", 9) == 0) *url_safe = true;
    else { throw_error(rt, E_TYPE, "alphabet must be 'base64' or 'base64url'"); return false; }
  }
  if (for_encode && omit_padding) {
    value op = obj_get(rt, opts, name_key(rt, "omitPadding"));
    if (op == V_EXCEPTION) return false;
    *omit_padding = to_boolean(op);
  }
  if (!for_encode && last_chunk) {
    value lc = obj_get(rt, opts, name_key(rt, "lastChunkHandling"));
    if (lc == V_EXCEPTION) return false;
    if (!is_undefined(lc)) {
      if (!is_string(lc)) { throw_error(rt, E_TYPE, "invalid lastChunkHandling"); return false; }
      string *l = as_string(lc);
      if (l->length == 5 && !(l->h.bits & STR_WIDE) && memcmp(l->u.narrow, "loose", 5) == 0) *last_chunk = 0;
      else if (l->length == 6 && !(l->h.bits & STR_WIDE) && memcmp(l->u.narrow, "strict", 6) == 0) *last_chunk = 1;
      else if (l->length == 19 && !(l->h.bits & STR_WIDE) && memcmp(l->u.narrow, "stop-before-partial", 19) == 0) *last_chunk = 2;
      else { throw_error(rt, E_TYPE, "invalid lastChunkHandling"); return false; }
    }
  }
  return true;
}

NATIVE(uint8_to_base64) {
  typed_object *t = require_uint8(rt, this_value, "Uint8Array.prototype.toBase64");
  if (!t) return V_EXCEPTION;
  bool url_safe = false, omit_padding = false;
  if (!parse_b64_options(rt, ARG(0), &url_safe, &omit_padding, NULL, true)) return V_EXCEPTION;
  size_t n = ta_length(t);
  if (!n) return str_from_latin1(rt, "", 0);
  const char *tbl = url_safe
    ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
    : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const uint8_t *src = ta_bytes(t);
  size_t cap = ((n + 2) / 3) * 4;
  char *out = malloc(cap);
  if (!out) return throw_error(rt, E_RANGE, "Out of memory");
  size_t i = 0, o = 0;
  for (; i + 3 <= n; i += 3) {
    uint32_t v = ((uint32_t)src[i] << 16) | ((uint32_t)src[i + 1] << 8) | src[i + 2];
    out[o++] = tbl[(v >> 18) & 63];
    out[o++] = tbl[(v >> 12) & 63];
    out[o++] = tbl[(v >> 6) & 63];
    out[o++] = tbl[v & 63];
  }
  if (i < n) {
    uint32_t v = (uint32_t)src[i] << 16;
    if (i + 1 < n) v |= (uint32_t)src[i + 1] << 8;
    out[o++] = tbl[(v >> 18) & 63];
    out[o++] = tbl[(v >> 12) & 63];
    if (i + 1 < n) {
      out[o++] = tbl[(v >> 6) & 63];
      if (!omit_padding) out[o++] = '=';
    } else if (!omit_padding) {
      out[o++] = '=';
      out[o++] = '=';
    }
  }
  value r = str_from_latin1(rt, out, o);
  free(out);
  return r;
}

static int b64_val(uint32_t c, bool url_safe) {
  if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
  if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 26);
  if (c >= '0' && c <= '9') return (int)(c - '0' + 52);
  if (!url_safe) {
    if (c == '+') return 62;
    if (c == '/') return 63;
  } else {
    if (c == '-') return 62;
    if (c == '_') return 63;
  }
  return -1;
}

static bool b64_space(uint32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

static bool b64_decode(runtime *rt, string *st, bool url_safe, int last_chunk, uint8_t *dst, size_t max_bytes,
                       size_t *out_read, size_t *out_written) {
  size_t len = st->length, pos = 0, written = 0, last_chunk_end = 0;
  int vals[4];
  size_t count = 0;
  while (pos < len) {
    uint32_t c = str_at(st, (uint32_t)pos);
    if (b64_space(c)) { pos++; continue; }
    if (c == '=') {
      if (count < 2) { throw_error(rt, E_SYNTAX, "Unexpected '=' in base64"); return false; }
      pos++;
      if (count == 2) {
        while (pos < len && b64_space(str_at(st, (uint32_t)pos))) pos++;
        if (pos >= len || str_at(st, (uint32_t)pos) != '=') { throw_error(rt, E_SYNTAX, "Incomplete base64 padding"); return false; }
        pos++;
      }
      while (pos < len && b64_space(str_at(st, (uint32_t)pos))) pos++;
      if (pos < len) { throw_error(rt, E_SYNTAX, "Trailing characters after base64 padding"); return false; }
      size_t need = count == 2 ? 1 : 2;
      if (written + need > max_bytes) { *out_read = last_chunk_end; *out_written = written; return true; }
      if (count == 2) {
        if (last_chunk == 1 && (vals[1] & 15)) { throw_error(rt, E_SYNTAX, "Non-zero padding bits in base64"); return false; }
        dst[written++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
      } else {
        if (last_chunk == 1 && (vals[2] & 3)) { throw_error(rt, E_SYNTAX, "Non-zero padding bits in base64"); return false; }
        dst[written++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
        dst[written++] = (uint8_t)(((vals[1] & 15) << 4) | (vals[2] >> 2));
      }
      *out_read = pos;
      *out_written = written;
      return true;
    }
    int v = b64_val(c, url_safe);
    if (v < 0) { throw_error(rt, E_SYNTAX, "Invalid base64 character"); return false; }
    vals[count++] = v;
    pos++;
    if (count == 4) {
      if (written + 3 > max_bytes) { *out_read = last_chunk_end; *out_written = written; return true; }
      dst[written++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
      dst[written++] = (uint8_t)(((vals[1] & 15) << 4) | (vals[2] >> 2));
      dst[written++] = (uint8_t)(((vals[2] & 3) << 6) | vals[3]);
      count = 0;
      last_chunk_end = pos;
    }
  }
  if (count == 0) { *out_read = pos; *out_written = written; return true; }
  if (last_chunk == 2) { *out_read = last_chunk_end; *out_written = written; return true; }
  if (count == 1 || last_chunk == 1) { throw_error(rt, E_SYNTAX, "Invalid trailing base64 chunk"); return false; }
  size_t need = count == 2 ? 1 : 2;
  if (written + need > max_bytes) { *out_read = last_chunk_end; *out_written = written; return true; }
  if (count == 2) dst[written++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
  else {
    dst[written++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
    dst[written++] = (uint8_t)(((vals[1] & 15) << 4) | (vals[2] >> 2));
  }
  *out_read = pos;
  *out_written = written;
  return true;
}

NATIVE(uint8_from_base64) {
  value s = ARG(0);
  if (!is_string(s)) return throw_error(rt, E_TYPE, "Uint8Array.fromBase64 requires a string");
  bool url_safe = false;
  int last_chunk = 0;
  if (!parse_b64_options(rt, ARG(1), &url_safe, NULL, &last_chunk, false)) return V_EXCEPTION;
  string *st = as_string(s);
  size_t max_bytes = (st->length / 4) * 3 + 3;
  uint8_t *tmp = malloc(max_bytes ? max_bytes : 1);
  if (!tmp) return throw_error(rt, E_RANGE, "Out of memory");
  size_t read = 0, written = 0;
  if (!b64_decode(rt, st, url_safe, last_chunk, tmp, max_bytes, &read, &written)) { free(tmp); return V_EXCEPTION; }
  value ab = buffer_alloc(rt, intrinsic(rt, I_ArrayBufferPrototype), written, written, false, false);
  if (ab == V_EXCEPTION) { free(tmp); return V_EXCEPTION; }
  if (written) memcpy(buf(ab)->data, tmp, written);
  free(tmp);
  return ta_new(rt, intrinsic(rt, I_Uint8ArrayPrototype), K_UINT8, ab, 0, written, false);
}

NATIVE(uint8_set_from_base64) {
  typed_object *t = require_uint8(rt, this_value, "Uint8Array.prototype.setFromBase64");
  if (!t) return V_EXCEPTION;
  value s = ARG(0);
  if (!is_string(s)) return throw_error(rt, E_TYPE, "Uint8Array.prototype.setFromBase64 requires a string");
  bool url_safe = false;
  int last_chunk = 0;
  if (!parse_b64_options(rt, ARG(1), &url_safe, NULL, &last_chunk, false)) return V_EXCEPTION;
  size_t read = 0, written = 0;
  if (!b64_decode(rt, as_string(s), url_safe, last_chunk, ta_bytes(t), ta_length(t), &read, &written))
    return V_EXCEPTION;
  return make_rw_result(rt, read, written);
}

void init_typed(runtime *rt) {
  class_trace[CL_TYPED_ARRAY] = trace_typed;
  class_trace[CL_DATA_VIEW] = trace_view;
  class_finalize[CL_ARRAY_BUFFER] = finalize_buffer;

  for (int shared = 0; shared < 2; shared++) {
    const char *name = shared ? "SharedArrayBuffer" : "ArrayBuffer";
    value c = define_class(rt, name, buffer_ctor, 1, shared ? I_SharedArrayBufferPrototype : I_ArrayBufferPrototype, shared);
    object *p = intrinsic(rt, shared ? I_SharedArrayBufferPrototype : I_ArrayBufferPrototype);
    define_getter(rt, as_object(c), rt->symbols[S_species], species_getter, 0);
    if (!shared) define_native(rt, as_object(c), "isView", buffer_is_view, 1, 0);
    define_getter(rt, p, name_key(rt, "byteLength"), buffer_getter, shared << 4 | BG_LENGTH);
    define_getter(rt, p, name_key(rt, "maxByteLength"), buffer_getter, shared << 4 | BG_MAX);
    define_getter(rt, p, name_key(rt, shared ? "growable" : "resizable"), buffer_getter, shared << 4 | BG_RESIZABLE);
    define_native(rt, p, "slice", buffer_slice, 2, shared);
    define_native(rt, p, shared ? "grow" : "resize", buffer_resize, 1, shared);
    if (!shared) {
      define_getter(rt, p, name_key(rt, "detached"), buffer_getter, BG_DETACHED);
      define_native(rt, p, "transfer", buffer_transfer, 0, 0);
      define_native(rt, p, "transferToFixedLength", buffer_transfer, 0, 1);
    }
    define_tag(rt, p, name);
  }

  // %TypedArray% and its prototype.
  object *tap = intrinsic(rt, I_TypedArrayPrototype);
  value ta = native_new_ctor(rt, typed_abstract, "TypedArray", 0, 0, NULL);
  rt->intrinsics[I_TypedArray] = ta;
  obj_define(rt, as_object(ta), ATOM(rt, prototype), cell_value(tap), 0);
  obj_define(rt, tap, ATOM(rt, constructor), ta, P_WRITABLE | P_CONFIGURABLE);
  define_native(rt, as_object(ta), "from", typed_from, 1, 0);
  define_native(rt, as_object(ta), "of", typed_of, 0, 0);
  define_getter(rt, as_object(ta), rt->symbols[S_species], species_getter, 0);
  define_getter(rt, tap, name_key(rt, "buffer"), typed_getter, TG_BUFFER);
  define_getter(rt, tap, name_key(rt, "byteLength"), typed_getter, TG_BYTE_LENGTH);
  define_getter(rt, tap, name_key(rt, "byteOffset"), typed_getter, TG_BYTE_OFFSET);
  define_getter(rt, tap, ATOM(rt, length), typed_getter, TG_LENGTH);
  define_getter(rt, tap, rt->symbols[S_toStringTag], typed_getter, TG_TAG);
  static const char *const callbacks[] = { "every", "some", "find", "findIndex", "findLast", "findLastIndex", "forEach", "map", "filter" };
  for (int i = 0; i <= TC_FILTER; i++) define_native(rt, tap, callbacks[i], typed_callback, 1, i);
  define_native(rt, tap, "reduce", typed_reduce, 1, 0);
  define_native(rt, tap, "reduceRight", typed_reduce, 1, 1);
  define_native(rt, tap, "at", typed_at, 1, 0);
  define_native(rt, tap, "fill", typed_fill, 1, 0);
  define_native(rt, tap, "includes", typed_search, 1, TS_INCLUDES);
  define_native(rt, tap, "indexOf", typed_search, 1, TS_INDEX_OF);
  define_native(rt, tap, "lastIndexOf", typed_search, 1, TS_LAST_INDEX_OF);
  define_native(rt, tap, "join", typed_join, 1, 0);
  define_native(rt, tap, "reverse", typed_reverse, 0, 0);
  define_native(rt, tap, "set", typed_set, 1, 0);
  define_native(rt, tap, "slice", typed_slice, 2, 0);
  define_native(rt, tap, "subarray", typed_subarray, 2, 0);
  define_native(rt, tap, "sort", typed_sort, 1, 0);
  define_native(rt, tap, "toSorted", typed_sort, 1, 1);
  define_native(rt, tap, "toReversed", typed_to_reversed, 0, 0);
  define_native(rt, tap, "with", typed_with, 2, 0);
  define_native(rt, tap, "copyWithin", typed_copy_within, 2, 0);
  define_native(rt, tap, "toLocaleString", typed_to_locale_string, 0, 0);
  define_native(rt, tap, "keys", typed_iterator, 0, 0);
  define_native(rt, tap, "entries", typed_iterator, 0, 2);
  value values = define_native(rt, tap, "values", typed_iterator, 0, 1);
  obj_define(rt, tap, rt->symbols[S_iterator], values, P_WRITABLE | P_CONFIGURABLE);
  value to_string = obj_get(rt, rt->intrinsics[I_ArrayPrototype], ATOM(rt, toString));
  obj_define(rt, tap, ATOM(rt, toString), to_string, P_WRITABLE | P_CONFIGURABLE);

  for (int k = 0; k < K_COUNT; k++) {
    object *p = intrinsic(rt, kind_proto[k]);
    p->proto = tap;
    value c = native_new_ctor(rt, typed_ctor, kind_name[k], 3, k, as_object(ta));
    kind_ctor[k] = c;
    obj_define(rt, as_object(c), ATOM(rt, prototype), cell_value(p), 0);
    obj_define(rt, p, ATOM(rt, constructor), c, P_WRITABLE | P_CONFIGURABLE);
    obj_define(rt, as_object(c), name_key(rt, "BYTES_PER_ELEMENT"), make_int(kind_size[k]), 0);
    obj_define(rt, p, name_key(rt, "BYTES_PER_ELEMENT"), make_int(kind_size[k]), 0);
    if (k == K_UINT8) {
      define_native(rt, as_object(c), "fromHex", uint8_from_hex, 1, 0);
      define_native(rt, as_object(c), "fromBase64", uint8_from_base64, 1, 0);
      define_native(rt, p, "toHex", uint8_to_hex, 0, 0);
      define_native(rt, p, "setFromHex", uint8_set_from_hex, 1, 0);
      define_native(rt, p, "toBase64", uint8_to_base64, 0, 0);
      define_native(rt, p, "setFromBase64", uint8_set_from_base64, 1, 0);
    }
    define_value(rt, rt->global, kind_name[k], c);
  }

  value dv = define_class(rt, "DataView", view_ctor, 1, I_DataViewPrototype, 0);
  (void)dv;
  object *dvp = intrinsic(rt, I_DataViewPrototype);
  define_getter(rt, dvp, name_key(rt, "buffer"), view_getter, VG_BUFFER);
  define_getter(rt, dvp, name_key(rt, "byteLength"), view_getter, VG_BYTE_LENGTH);
  define_getter(rt, dvp, name_key(rt, "byteOffset"), view_getter, VG_BYTE_OFFSET);
  static const char *const view_names[K_COUNT] = { "Int8", "Uint8", NULL, "Int16", "Uint16", "Int32", "Uint32", "Float16", "Float32", "Float64", "BigInt64", "BigUint64" };
  for (int k = 0; k < K_COUNT; k++) {
    if (!view_names[k]) continue;
    char name[24];
    snprintf(name, sizeof name, "get%s", view_names[k]);
    define_native(rt, dvp, name, view_access, 1, k);
    snprintf(name, sizeof name, "set%s", view_names[k]);
    define_native(rt, dvp, name, view_access, 2, k | 16);
  }
  define_tag(rt, dvp, "DataView");

  value atomics = obj_new(rt);
  define_value(rt, rt->global, "Atomics", atomics);
  define_native(rt, as_object(atomics), "wait", atomics_wait, 4, 0);
  define_native(rt, as_object(atomics), "notify", atomics_notify, 3, 0);
  define_tag(rt, as_object(atomics), "Atomics");
}
