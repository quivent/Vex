// Objects: shapes, properties and elements, and the ordinary internal methods. Exotic objects (proxies, typed
// arrays, string wrappers, arrays' length, the API's classes) branch off here.
#include <math.h>
#include <stdlib.h>
#include "engine.h"

#define DICTIONARY_AT 64       // a shape with this many properties becomes its object's own

// ---- Shapes.
static uint32_t key_hash(key k) {
  uint64_t x = k;
  x ^= x >> 33, x *= 0xFF51AFD7ED558CCDull, x ^= x >> 33;
  return (uint32_t)x;
}

static shape *shape_alloc(runtime *rt) { return gc_alloc(rt, C_SHAPE, sizeof(shape)); }

shape *shape_empty(runtime *rt) { return shape_alloc(rt); }

static void table_build(shape *s) {
  uint32_t total = s->count + s->deleted;
  uint32_t size = 8;
  while (size < total * 2 + 2) size *= 2;
  free(s->table);
  s->table = calloc(size, sizeof *s->table);
  if (!s->table) abort();
  s->table_size = size;
  for (uint32_t i = 0; i < total; i++) {
    if (s->entries[i].k == KEY_NONE) continue;
    uint32_t j = key_hash(s->entries[i].k) & (size - 1);
    while (s->table[j]) j = (j + 1) & (size - 1);
    s->table[j] = i + 1;
  }
}

// A shared shape's entries come from its ancestors, built the first time they are needed.
static void shape_materialize(shape *s) {
  if (s->entries || !s->count) return;
  s->entries = malloc(s->count * sizeof *s->entries);
  if (!s->entries) abort();
  uint32_t i = s->count;
  for (shape *t = s; t && t->parent; t = t->parent) s->entries[--i] = (shape_entry){ t->added, t->added_flags };
  table_build(s);
}

const shape_entry *shape_entries(shape *s, uint32_t *total) {
  shape_materialize(s);
  *total = s->dictionary ? s->count + s->deleted : s->count;
  return s->entries;
}

int32_t shape_find(shape *s, key k) {
  if (!s->count) return -1;
  shape_materialize(s);
  uint32_t mask = s->table_size - 1, j = key_hash(k) & mask;
  while (s->table[j]) {
    uint32_t e = s->table[j] - 1;
    if (e != UINT32_MAX - 1 && s->entries[e].k == k) return (int32_t)e;
    j = (j + 1) & mask;
  }
  return -1;
}

void shape_mark(runtime *rt, shape *s) {
  if (s->parent) gc_mark_cell(rt, &s->parent->h);
  gc_mark_value(rt, s->added);
  if (s->entries) {
    uint32_t total = s->count + s->deleted;
    for (uint32_t i = 0; i < total; i++) gc_mark_value(rt, s->entries[i].k);
  }
}

static shape *shape_child(runtime *rt, shape *s, key k, uint8_t flags) {
  for (uint32_t i = 0; i < s->child_count; i++) {
    shape *c = s->children[i];
    if (c->added == k && c->added_flags == flags) return c;
  }
  shape *c = shape_alloc(rt);
  c->parent = s, c->added = k, c->added_flags = flags, c->count = s->count + 1;
  if (s->child_count == s->child_capacity) {
    s->child_capacity = s->child_capacity ? s->child_capacity * 2 : 2;
    s->children = realloc(s->children, s->child_capacity * sizeof *s->children);
    if (!s->children) abort();
  }
  s->children[s->child_count++] = c;
  return c;
}

// The object's own dictionary shape, a copy of its shared one.
static void make_dictionary(runtime *rt, object *o) {
  if (o->shape->dictionary) return;
  shape *old = o->shape;
  shape_materialize(old);
  shape *d = shape_alloc(rt);
  d->dictionary = true, d->count = old->count, d->entry_capacity = old->count;
  if (old->count) {
    d->entries = malloc(old->count * sizeof *d->entries);
    if (!d->entries) abort();
    memcpy(d->entries, old->entries, old->count * sizeof *d->entries);
  }
  table_build(d);
  o->shape = d;
}

static void slots_reserve(runtime *rt, object *o, uint32_t needed) {
  if (needed <= o->slot_capacity) return;
  uint32_t capacity = o->slot_capacity ? o->slot_capacity * 2 : 4;
  while (capacity < needed) capacity *= 2;
  value *slots;
  if (o->flags & O_INLINE_SLOTS) {  // out of the cell: the inline storage stays where it is
    if ((slots = malloc(capacity * sizeof *slots))) memcpy(slots, o->slots, o->slot_capacity * sizeof *slots);
    o->flags &= (uint16_t)~O_INLINE_SLOTS;
  } else {
    slots = realloc(o->slots, capacity * sizeof *slots);
  }
  if (!slots) abort();
  for (uint32_t i = o->slot_capacity; i < capacity; i++) slots[i] = V_UNDEFINED;
  gc_account(rt, (ptrdiff_t)(capacity - o->slot_capacity) * (ptrdiff_t)sizeof *slots);
  o->slots = slots, o->slot_capacity = capacity;
  gc_note_storage(&o->h);
}

// The global object's and the top-level lexicals' layouts are watched: a change voids the global caches.
static inline void layout_changing(runtime *rt, object *o) { if (o->flags & O_WATCHED) rt->global_version++; }

// A new property at the end of the object's layout. Returns its slot.
static uint32_t add_property(runtime *rt, object *o, key k, int flags, value v) {
  layout_changing(rt, o);
  shape *s = o->shape;
  uint32_t slot;
  if (s->dictionary) {
    uint32_t total = s->count + s->deleted;
    if (total + 1 > s->entry_capacity) {
      s->entry_capacity = s->entry_capacity ? s->entry_capacity * 2 : 8;
      s->entries = realloc(s->entries, s->entry_capacity * sizeof *s->entries);
      if (!s->entries) abort();
    }
    s->entries[total] = (shape_entry){ k, (uint8_t)flags };
    s->count++;
    if ((total + 1) * 2 + 2 > s->table_size) table_build(s);
    else {
      uint32_t mask = s->table_size - 1, j = key_hash(k) & mask;
      while (s->table[j] && s->table[j] != UINT32_MAX) j = (j + 1) & mask;
      s->table[j] = total + 1;
    }
    slot = total;
  } else if (s->count + 1 >= DICTIONARY_AT) {
    make_dictionary(rt, o);
    return add_property(rt, o, k, flags, v);
  } else {
    o->shape = shape_child(rt, s, k, (uint8_t)flags);
    slot = s->count;
  }
  slots_reserve(rt, o, slot + 1);
  o->slots[slot] = v;
  return slot;
}

static void remove_property(runtime *rt, object *o, uint32_t entry) {
  layout_changing(rt, o);
  make_dictionary(rt, o);
  shape *s = o->shape;
  s->entries[entry].k = KEY_NONE;
  s->count--, s->deleted++;
  o->slots[entry] = V_UNDEFINED;
  // Compact when half the entries are gone: the slots move with the entries.
  if (s->deleted > 8 && s->deleted > s->count) {
    uint32_t total = s->count + s->deleted, kept = 0;
    for (uint32_t i = 0; i < total; i++) {
      if (s->entries[i].k == KEY_NONE) continue;
      s->entries[kept] = s->entries[i], o->slots[kept] = o->slots[i], kept++;
    }
    for (uint32_t i = kept; i < total && i < o->slot_capacity; i++) o->slots[i] = V_UNDEFINED;
    s->deleted = 0;
  }
  table_build(s);
}

static void set_flags(runtime *rt, object *o, uint32_t entry, int flags) {
  shape *s = o->shape;
  shape_materialize(s);
  if (s->entries[entry].flags == flags) return;
  layout_changing(rt, o);
  make_dictionary(rt, o);
  o->shape->entries[entry].flags = (uint8_t)flags;
}

// ---- Allocation.
object *obj_alloc(runtime *rt, int class_id, object *proto, size_t size) {
  object *o = gc_alloc(rt, C_OBJECT, size);
  o->class_id = (uint16_t)class_id, o->flags = O_EXTENSIBLE, o->proto = proto;
  if (class_finalize[class_id] || class_id == CL_API) gc_note_finalizable(rt, o);
  if (!rt->empty_shapes[0]) rt->empty_shapes[0] = shape_empty(rt);
  o->shape = rt->empty_shapes[0];
  return o;
}

// An object with room in its own cell: up to `slots` properties and `elements` elements need no other allocation,
// as JavaScriptCore's inline storage.
static object *obj_alloc_inline(runtime *rt, int class_id, object *proto, uint32_t slots, uint32_t elements) {
  object *o = obj_alloc(rt, class_id, proto, sizeof(object) + (size_t)(slots + elements) * sizeof(value));
  value *room = (value *)(void *)(o + 1);
  if (slots) {
    // Left zero: no slot is read past the shape's count, and a property's first store writes its slot.
    o->slots = room, o->slot_capacity = slots, o->flags |= O_INLINE_SLOTS;
  }
  if (elements) o->elements = room + slots, o->capacity = elements, o->flags |= O_INLINE_ELEMENTS;  // V_EMPTY: zeroed
  return o;
}

value obj_new_proto(runtime *rt, object *proto) { return cell_value(obj_alloc_inline(rt, CL_OBJECT, proto, 4, 0)); }
value obj_new(runtime *rt) { return obj_new_proto(rt, as_object(rt->intrinsics[I_ObjectPrototype])); }

bool elements_reserve(runtime *rt, object *o, uint32_t capacity) {
  if (capacity <= o->capacity) return true;
  uint32_t grown = o->capacity < 4 ? 4 : o->capacity + o->capacity / 2;
  if (grown < capacity) grown = capacity;
  value *e;
  if (o->flags & O_INLINE_ELEMENTS) {
    if ((e = malloc((size_t)grown * sizeof *e))) memcpy(e, o->elements, (size_t)o->capacity * sizeof *e);
    if (e) o->flags &= (uint16_t)~O_INLINE_ELEMENTS;
  } else {
    e = realloc(o->elements, (size_t)grown * sizeof *e);
  }
  if (!e) return false;
  for (uint32_t i = o->capacity; i < grown; i++) e[i] = V_EMPTY;
  gc_account(rt, (ptrdiff_t)(grown - o->capacity) * (ptrdiff_t)sizeof *e);
  o->elements = e, o->capacity = grown;
  gc_note_storage(&o->h);
  return true;
}

value array_new(runtime *rt, uint32_t length) {
  object *a = obj_alloc_inline(rt, CL_ARRAY, as_object(rt->intrinsics[I_ArrayPrototype]), 0, length <= 8 ? (length < 4 ? 4 : length) : 0);
  if (length > 8 && length <= (1u << 24)) elements_reserve(rt, a, length);
  else if (length > (1u << 24)) a->flags |= O_SPARSE;
  a->length = length;
  return cell_value(a);
}

value regexp_result_new(runtime *rt, uint32_t ncaps, int32_t index, value input, value groups) {
  object *a = obj_alloc_inline(rt, CL_ARRAY, as_object(rt->intrinsics[I_ArrayPrototype]), 3, ncaps <= 8 ? (ncaps < 4 ? 4 : ncaps) : 0);
  if (ncaps > 8 && ncaps <= (1u << 24)) elements_reserve(rt, a, ncaps);
  a->length = ncaps;
  if (!rt->regexp_result_shape) {
    obj_define(rt, a, ATOM(rt, index), make_int(index), P_DEFAULT);
    obj_define(rt, a, ATOM(rt, input), input, P_DEFAULT);
    obj_define(rt, a, ATOM(rt, groups), groups, P_DEFAULT);
    rt->regexp_result_shape = a->shape;
    return cell_value(a);
  }
  a->shape = rt->regexp_result_shape;
  a->slots[0] = make_int(index);
  a->slots[1] = input;
  a->slots[2] = groups;
  return cell_value(a);
}

value array_from(runtime *rt, const value *items, uint32_t count) {
  value a = array_new(rt, count);
  object *o = as_object(a);
  for (uint32_t i = 0; i < count; i++) o->elements[i] = items[i];
  return a;
}

bool array_push(runtime *rt, object *a, value v) {
  if (a->flags & O_SPARSE) return obj_set(rt, cell_value(a), index_key(a->length), v, true);
  if (!elements_reserve(rt, a, a->length + 1)) return false;
  a->elements[a->length++] = v;
  return true;
}

void obj_free_storage(runtime *rt, object *o) {
  (void)rt;
  if (o->slots && !(o->flags & O_INLINE_SLOTS)) free(o->slots);
  if (o->elements && o->class_id != CL_TYPED_ARRAY && !(o->flags & O_INLINE_ELEMENTS)) free(o->elements);
  o->slots = NULL, o->elements = NULL;
}

// Arrays' and arguments' elements past a reasonable density move into the shape as index keys.
void obj_make_sparse(runtime *rt, object *o) {
  if (o->flags & O_SPARSE) return;
  value *elements = o->elements;
  uint32_t count = o->length < o->capacity ? o->length : o->capacity;
  o->elements = NULL, o->capacity = 0, o->flags |= O_SPARSE;
  int flags = (o->flags & O_FROZEN_ELEMENTS) ? P_ENUMERABLE : (o->flags & O_SEALED_ELEMENTS) ? P_ENUMERABLE | P_WRITABLE : P_DEFAULT;
  make_dictionary(rt, o);
  for (uint32_t i = 0; i < count; i++)
    if (elements[i] != V_EMPTY) add_property(rt, o, index_key(i), flags, elements[i]);
  if (!(o->flags & O_INLINE_ELEMENTS)) free(elements);
  o->flags &= (uint16_t)~O_INLINE_ELEMENTS;
}

static bool has_elements(const object *o) {
  return (o->class_id == CL_ARRAY || o->class_id == CL_ARGUMENTS) && !(o->flags & O_SPARSE);
}

// ---- Functions' lazy prototype objects.
static void materialize_prototype(runtime *rt, object *o) {
  o->flags &= (uint16_t)~O_LAZY_PROTOTYPE;
  function *f = (function *)o;
  int generator = f->code->flags & CODE_GENERATOR, async = f->code->flags & CODE_ASYNC;
  object *proto_of_proto = as_object(rt->intrinsics[!generator ? I_ObjectPrototype : async ? I_AsyncGeneratorPrototype : I_GeneratorPrototype]);
  value proto = obj_new_proto(rt, proto_of_proto);
  if (!generator) obj_define(rt, as_object(proto), ATOM(rt, constructor), cell_value(o), P_WRITABLE | P_CONFIGURABLE);
  obj_define(rt, o, ATOM(rt, prototype), proto, P_WRITABLE);
}

static inline void own_ready(runtime *rt, object *o, key k) {
  if ((o->flags & O_LAZY_PROTOTYPE) && (k == KEY_NONE || k == ATOM(rt, prototype))) materialize_prototype(rt, o);
}

// ---- Own properties.
static bool exotic(const object *o) {
  return o->class_id == CL_PROXY || o->class_id == CL_TYPED_ARRAY || o->class_id == CL_STRING ||
         (o->flags & O_ACCESS_HOOKS);
}

int obj_get_own(runtime *rt, object *o, key k, value *v, int *flags) {
  own_ready(rt, o, k);
  if (exotic(o)) {
    if (o->class_id == CL_PROXY) return proxy_get_own(rt, o, k, v, flags);
    if (o->class_id == CL_TYPED_ARRAY) {
      uint32_t index;
      bool valid;
      if (typed_array_index(o, k, &index, &valid)) {
        if (!valid) return 0;
        *v = typed_array_get(rt, o, index);
        if (*v == V_EXCEPTION) return -1;
        *flags = P_WRITABLE | P_ENUMERABLE | P_CONFIGURABLE;
        return 1;
      }
    }
    if (o->class_id == CL_STRING) {
      string *s = as_string(((wrapper *)o)->inner);
      if (key_is_index(k) && key_index(k) < s->length) {
        uint16_t unit = str_at(s, key_index(k));
        *v = str_from_units(rt, &unit, 1), *flags = P_ENUMERABLE;
        return 1;
      }
      if (k == ATOM(rt, length)) { *v = make_int((int32_t)s->length), *flags = 0; return 1; }
    }
  }
  if (key_is_index(k) && has_elements(o)) {
    uint32_t i = key_index(k);
    if (i < o->length && i < o->capacity && o->elements[i] != V_EMPTY) {
      *v = o->elements[i];
      *flags = (o->flags & O_FROZEN_ELEMENTS) ? P_ENUMERABLE : (o->flags & O_SEALED_ELEMENTS) ? P_ENUMERABLE | P_WRITABLE : P_DEFAULT;
      return 1;
    }
    if (o->class_id == CL_ARRAY) return 0;
  }
  if (o->class_id == CL_ARRAY && k == ATOM(rt, length)) {
    *v = make_number(o->length), *flags = (o->flags & O_LENGTH_READONLY) ? 0 : P_WRITABLE;
    return 1;
  }
  int32_t e = shape_find(o->shape, k);
  if (e < 0) return 0;
  int f = o->shape->entries[e].flags;
  *flags = f;
  *v = o->slots[e];
  if (f & P_ACCESSOR) *flags |= P_ACCESSOR;
  return 1;
}

int obj_has_own(runtime *rt, object *o, key k) {
  value v;
  int flags;
  return obj_get_own(rt, o, k, &v, &flags);
}

object *get_proto(runtime *rt, object *o, bool *ok) {
  *ok = true;
  if (o->class_id == CL_PROXY) return proxy_get_proto(rt, o, ok);
  return o->proto;
}

int is_extensible(runtime *rt, object *o) {
  if (o->class_id == CL_PROXY) return proxy_is_extensible(rt, o);
  return (o->flags & O_EXTENSIBLE) ? 1 : 0;
}

// ---- [[Get]]
value obj_get_with(runtime *rt, object *o, key k, value receiver) {
  for (;;) {
    if (o->class_id == CL_PROXY) return proxy_get(rt, o, k, receiver);
    if ((o->flags & O_ACCESS_HOOKS) && rt->api_get) {
      bool handled = false;
      value v = rt->api_get(rt, o, k, receiver, &handled);
      if (handled) return v;
    }
    if (key_is_index(k) && has_elements(o)) {
      uint32_t i = key_index(k);
      if (i < o->length && i < o->capacity && o->elements[i] != V_EMPTY) return o->elements[i];
    } else if (o->class_id == CL_TYPED_ARRAY) {
      uint32_t index;
      bool valid;
      if (typed_array_index(o, k, &index, &valid)) return valid ? typed_array_get(rt, o, index) : V_UNDEFINED;
    } else if (o->class_id == CL_ARRAY && k == ATOM(rt, length)) {
      return make_number(o->length);
    } else if (o->class_id == CL_STRING) {
      value v;
      int flags;
      if (obj_get_own(rt, o, k, &v, &flags)) return v;
    }
    own_ready(rt, o, k);
    int32_t e = shape_find(o->shape, k);
    if (e >= 0) {
      value v = o->slots[e];
      if (!(o->shape->entries[e].flags & P_ACCESSOR)) return v;
      value getter = ((accessor *)as_cell(v))->getter;
      if (getter == V_UNDEFINED) return V_UNDEFINED;
      return call(rt, getter, receiver, 0, NULL);
    }
    if (!o->proto) return V_UNDEFINED;
    o = o->proto;
  }
}

value obj_get(runtime *rt, value obj, key k) {
  if (is_object(obj)) return obj_get_with(rt, as_object(obj), k, obj);
  if (is_string(obj)) {
    string *s = as_string(obj);
    if (k == ATOM(rt, length)) return make_int((int32_t)s->length);
    if (key_is_index(k)) {
      if (key_index(k) < s->length) {
        uint16_t unit = str_at(s, key_index(k));
        return str_from_units(rt, &unit, 1);
      }
      return V_UNDEFINED;
    }
    return obj_get_with(rt, as_object(rt->intrinsics[I_StringPrototype]), k, obj);
  }
  int proto;
  if (is_number(obj)) proto = I_NumberPrototype;
  else if (is_bool(obj)) proto = I_BooleanPrototype;
  else if (is_symbol(obj)) proto = I_SymbolPrototype;
  else if (is_bigint(obj)) proto = I_BigIntPrototype;
  else {
    value name = key_to_value(rt, k);
    char *text = is_string(name) ? str_to_utf8(as_string(name), NULL) : NULL;
    throw_error(rt, E_TYPE, "Cannot read properties of %s (reading '%s')", obj == V_NULL ? "null" : "undefined", text ? text : "symbol");
    free(text);
    return V_EXCEPTION;
  }
  return obj_get_with(rt, as_object(rt->intrinsics[proto]), k, obj);
}

value obj_get_method(runtime *rt, value v, key k) {
  value m = obj_get(rt, v, k);
  if (m == V_EXCEPTION || is_nullish(m)) return m == V_EXCEPTION ? m : V_UNDEFINED;
  if (!is_callable(m)) return throw_error(rt, E_TYPE, "undefined is not a function");
  return m;
}

// ---- [[Set]]
static bool fail_set(runtime *rt, bool strict, const char *message) {
  if (strict) throw_error(rt, E_TYPE, "%s", message);
  return false;
}

// A data property's value written on the receiver itself (the end of OrdinarySet).
static bool set_on_receiver(runtime *rt, value receiver, key k, value v, bool strict, bool *ok) {
  if (!is_object(receiver)) { *ok = false; return !strict || (fail_set(rt, strict, "Cannot create a property on a primitive"), false); }
  object *r = as_object(receiver);
  value existing;
  int flags;
  int found = obj_get_own(rt, r, k, &existing, &flags);
  if (found < 0) return false;
  if (found) {
    if ((flags & P_ACCESSOR) || !(flags & P_WRITABLE)) { *ok = false; return !strict || (fail_set(rt, strict, "Attempted to assign to readonly property."), false); }
    if (r->class_id == CL_PROXY) {
      value d = obj_new(rt);
      obj_define(rt, as_object(d), ATOM(rt, value), v, P_DEFAULT);
      *ok = proxy_define(rt, r, k, d, strict);
      return *ok || !strict;
    }
    return obj_define(rt, r, k, v, flags) || (*ok = false, !strict);
  }
  if (r->class_id == CL_PROXY) {
    value d = obj_new(rt);
    obj_define(rt, as_object(d), ATOM(rt, value), v, P_DEFAULT);
    obj_define(rt, as_object(d), ATOM(rt, writable), V_TRUE, P_DEFAULT);
    obj_define(rt, as_object(d), ATOM(rt, enumerable), V_TRUE, P_DEFAULT);
    obj_define(rt, as_object(d), ATOM(rt, configurable), V_TRUE, P_DEFAULT);
    *ok = proxy_define(rt, r, k, d, strict);
    return *ok || !strict;
  }
  if (!(r->flags & O_EXTENSIBLE)) {
    *ok = false;
    return !strict || (fail_set(rt, strict, key_is_index(k) ? "Attempted to assign to readonly property." : "Attempting to define property on object that is not extensible."), false);
  }
  if (!obj_define(rt, r, k, v, P_DEFAULT)) { *ok = false; return !strict && !rt->has_exception; }
  return true;
}

bool obj_set_with(runtime *rt, object *o, key k, value v, value receiver, bool strict, bool *ok) {
  *ok = true;
  for (;;) {
    if (o->class_id == CL_PROXY) {
      bool r = proxy_set(rt, o, k, v, receiver, ok);
      if (!r && rt->has_exception) return false;
      if (!*ok && strict) return fail_set(rt, strict, "'set' on proxy: trap returned falsish");
      return true;
    }
    if ((o->flags & O_ACCESS_HOOKS) && rt->api_set) {
      bool handled = false;
      bool r = rt->api_set(rt, o, k, v, &handled);
      if (handled) return r;
    }
    bool self = is_object(receiver) && as_object(receiver) == o;
    if (key_is_index(k) && has_elements(o)) {
      uint32_t i = key_index(k);
      if (i < o->length && i < o->capacity && o->elements[i] != V_EMPTY) {
        if (o->flags & O_FROZEN_ELEMENTS) { *ok = false; return !strict || fail_set(rt, strict, "Attempted to assign to readonly property."); }
        if (self) { o->elements[i] = v; return true; }
        return set_on_receiver(rt, receiver, k, v, strict, ok);
      }
    } else if (o->class_id == CL_TYPED_ARRAY) {
      uint32_t index;
      bool valid;
      if (typed_array_index(o, k, &index, &valid)) {
        if (self) return !valid || typed_array_set(rt, o, index, v);
        if (!valid) return true;
        return set_on_receiver(rt, receiver, k, v, strict, ok);
      }
    } else if (o->class_id == CL_ARRAY && k == ATOM(rt, length)) {
      if (o->flags & O_LENGTH_READONLY) { *ok = false; return !strict || fail_set(rt, strict, "Array length is not writable"); }
      if (self) {
        double length;
        if (!to_number(rt, v, &length)) return false;
        uint32_t n;
        if (!to_uint32(rt, v, &n)) return false;
        if ((double)n != length) { throw_error(rt, E_RANGE, "Invalid array length"); return false; }
        return array_set_length(rt, o, n, strict);
      }
      return set_on_receiver(rt, receiver, k, v, strict, ok);
    } else if (o->class_id == CL_STRING) {
      value existing;
      int flags;
      if (obj_get_own(rt, o, k, &existing, &flags) > 0) { *ok = false; return !strict || fail_set(rt, strict, "Attempted to assign to readonly property."); }
    }
    own_ready(rt, o, k);
    int32_t e = shape_find(o->shape, k);
    if (e >= 0) {
      int flags = o->shape->entries[e].flags;
      if (flags & P_ACCESSOR) {
        value setter = ((accessor *)as_cell(o->slots[e]))->setter;
        if (setter == V_UNDEFINED) { *ok = false; return !strict || fail_set(rt, strict, "Cannot set property which has only a getter"); }
        return call(rt, setter, receiver, 1, &v) != V_EXCEPTION;
      }
      if (!(flags & P_WRITABLE)) { *ok = false; return !strict || fail_set(rt, strict, "Attempted to assign to readonly property."); }
      if (self) { o->slots[e] = v; return true; }
      return set_on_receiver(rt, receiver, k, v, strict, ok);
    }
    if (!o->proto) return set_on_receiver(rt, receiver, k, v, strict, ok);
    o = o->proto;
  }
}

bool obj_set(runtime *rt, value obj, key k, value v, bool strict) {
  bool ok;
  if (is_object(obj)) return obj_set_with(rt, as_object(obj), k, v, obj, strict, &ok);
  if (is_nullish(obj)) {
    value name = key_to_value(rt, k);
    char *text = is_string(name) ? str_to_utf8(as_string(name), NULL) : NULL;
    throw_error(rt, E_TYPE, "Cannot set properties of %s (setting '%s')", obj == V_NULL ? "null" : "undefined", text ? text : "symbol");
    free(text);
    return false;
  }
  int proto = is_string(obj) ? I_StringPrototype : is_number(obj) ? I_NumberPrototype : is_bool(obj) ? I_BooleanPrototype
            : is_symbol(obj) ? I_SymbolPrototype : I_BigIntPrototype;
  if (is_string(obj) && (k == ATOM(rt, length) || (key_is_index(k) && key_index(k) < as_string(obj)->length)))
    return !strict || fail_set(rt, strict, "Attempted to assign to readonly property.");
  return obj_set_with(rt, as_object(rt->intrinsics[proto]), k, v, obj, strict, &ok) || (!strict && !rt->has_exception);
}

// ---- Definitions.
bool obj_define(runtime *rt, object *o, key k, value v, int flags) {
  own_ready(rt, o, k);
  if (o->class_id == CL_PROXY) {
    value d = obj_new(rt);
    object *desc = as_object(d);
    obj_define(rt, desc, ATOM(rt, value), v, P_DEFAULT);
    obj_define(rt, desc, ATOM(rt, writable), make_bool(flags & P_WRITABLE), P_DEFAULT);
    obj_define(rt, desc, ATOM(rt, enumerable), make_bool(flags & P_ENUMERABLE), P_DEFAULT);
    obj_define(rt, desc, ATOM(rt, configurable), make_bool(flags & P_CONFIGURABLE), P_DEFAULT);
    return proxy_define(rt, o, k, d, true);
  }
  if (o->class_id == CL_TYPED_ARRAY) {
    uint32_t index;
    bool valid;
    if (typed_array_index(o, k, &index, &valid)) return valid && typed_array_set(rt, o, index, v);
  }
  if (key_is_index(k) && has_elements(o)) {
    uint32_t i = key_index(k);
    bool plain = flags == P_DEFAULT && !(o->flags & (O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS));
    if (plain && i < o->length && i < o->capacity) { o->elements[i] = v; return true; }
    if (plain && (o->flags & O_EXTENSIBLE) && (i <= o->length + 64 || i < o->capacity * 2u)) {
      if (o->class_id == CL_ARRAY && i >= o->length && (o->flags & O_LENGTH_READONLY)) return false;
      if (!elements_reserve(rt, o, i + 1)) return false;
      o->elements[i] = v;
      if (i >= o->length) o->length = i + 1;
      return true;
    }
    obj_make_sparse(rt, o);
  }
  if (o->class_id == CL_ARRAY && k == ATOM(rt, length)) {
    uint32_t n;
    if (!to_uint32(rt, v, &n)) return false;
    if (!array_set_length(rt, o, n, false)) return false;
    if (!(flags & P_WRITABLE)) o->flags |= O_LENGTH_READONLY;
    return true;
  }
  int32_t e = shape_find(o->shape, k);
  if (e >= 0) {
    set_flags(rt, o, (uint32_t)e, flags);
    o->slots[e] = v;
    return true;
  }
  if (o->class_id == CL_ARRAY && key_is_index(k) && key_index(k) >= o->length) {
    if (o->flags & O_LENGTH_READONLY) return false;
    o->length = key_index(k) + 1;
  }
  add_property(rt, o, k, flags, v);
  return true;
}

bool obj_define_accessor(runtime *rt, object *o, key k, value getter, value setter, int flags) {
  own_ready(rt, o, k);
  if (key_is_index(k) && has_elements(o)) obj_make_sparse(rt, o);
  accessor *a = gc_alloc(rt, C_ACCESSOR, sizeof(accessor));
  a->getter = getter, a->setter = setter;
  flags = (flags & (P_ENUMERABLE | P_CONFIGURABLE)) | P_ACCESSOR;
  int32_t e = shape_find(o->shape, k);
  if (e >= 0) {
    set_flags(rt, o, (uint32_t)e, flags);
    o->slots[e] = cell_value(a);
    return true;
  }
  if (o->class_id == CL_ARRAY && key_is_index(k) && key_index(k) >= o->length) o->length = key_index(k) + 1;
  add_property(rt, o, k, flags, cell_value(a));
  return true;
}

// Object.defineProperty's [[DefineOwnProperty]]: ValidateAndApplyPropertyDescriptor.
bool obj_define_own(runtime *rt, object *o, key k, value descriptor, bool should_throw) {
  if (o->class_id == CL_PROXY) return proxy_define(rt, o, k, descriptor, should_throw);
  if (!is_object(descriptor)) { throw_error(rt, E_TYPE, "Property description must be an object"); return false; }
  object *d = as_object(descriptor);
  value field[6];
  bool present[6];
  static const int names[6] = { A_enumerable, A_configurable, A_value, A_writable, A_get, A_set };
  for (int i = 0; i < 6; i++) {
    key name = cell_value(rt->atoms[names[i]]);
    int has = obj_has(rt, d, name);
    if (has < 0) return false;
    present[i] = has;
    field[i] = V_UNDEFINED;
    if (has && (field[i] = obj_get(rt, descriptor, name)) == V_EXCEPTION) return false;
  }
  enum { EN, CO, VA, WR, GE, SE };
  if ((present[GE] && field[GE] != V_UNDEFINED && !is_callable(field[GE])) ||
      (present[SE] && field[SE] != V_UNDEFINED && !is_callable(field[SE]))) {
    throw_error(rt, E_TYPE, "Getter or setter must be a function");
    return false;
  }
  bool is_accessor = present[GE] || present[SE], is_data = present[VA] || present[WR];
  if (is_accessor && is_data) {
    throw_error(rt, E_TYPE, "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute");
    return false;
  }
  value current;
  int flags;
  int found = obj_get_own(rt, o, k, &current, &flags);
  if (found < 0) return false;
#define REJECT() do { if (should_throw) throw_error(rt, E_TYPE, "Cannot redefine property"); return false; } while (0)
  if (o->class_id == CL_ARRAY && k == ATOM(rt, length) && !is_accessor) {
    if (present[CO] && to_boolean(field[CO])) REJECT();
    if (present[EN] && to_boolean(field[EN])) REJECT();
    if (present[VA]) {
      uint32_t n;
      double number;
      if (!to_uint32(rt, field[VA], &n) || !to_number(rt, field[VA], &number)) return false;
      if ((double)n != number) { throw_error(rt, E_RANGE, "Invalid array length"); return false; }
      if (n != o->length) {
        if (o->flags & O_LENGTH_READONLY) REJECT();
        if (!array_set_length(rt, o, n, should_throw)) return false;
      }
    }
    if (present[WR]) {
      if (to_boolean(field[WR]) && (o->flags & O_LENGTH_READONLY)) REJECT();
      if (!to_boolean(field[WR])) o->flags |= O_LENGTH_READONLY;
    }
    return true;
  }
  if (!found) {
    if (!is_extensible(rt, o)) REJECT();
    int f = (present[EN] && to_boolean(field[EN]) ? P_ENUMERABLE : 0) | (present[CO] && to_boolean(field[CO]) ? P_CONFIGURABLE : 0);
    if (is_accessor) return obj_define_accessor(rt, o, k, field[GE], field[SE], f);
    if (present[WR] && to_boolean(field[WR])) f |= P_WRITABLE;
    if (!obj_define(rt, o, k, field[VA], f)) REJECT();
    return true;
  }
  bool was_accessor = flags & P_ACCESSOR;
  if (!(flags & P_CONFIGURABLE)) {
    if (present[CO] && to_boolean(field[CO])) REJECT();
    if (present[EN] && to_boolean(field[EN]) != !!(flags & P_ENUMERABLE)) REJECT();
    if ((is_accessor && !was_accessor) || (is_data && was_accessor)) REJECT();
    if (was_accessor) {
      accessor *a = (accessor *)as_cell(current);
      if (present[GE] && !same_value(field[GE], a->getter)) REJECT();
      if (present[SE] && !same_value(field[SE], a->setter)) REJECT();
    } else if (!(flags & P_WRITABLE)) {
      if (present[WR] && to_boolean(field[WR])) REJECT();
      if (present[VA] && !same_value(field[VA], current)) REJECT();
    }
  }
#undef REJECT
  int f = flags & (P_ENUMERABLE | P_CONFIGURABLE);
  if (present[EN]) f = (f & ~P_ENUMERABLE) | (to_boolean(field[EN]) ? P_ENUMERABLE : 0);
  if (present[CO]) f = (f & ~P_CONFIGURABLE) | (to_boolean(field[CO]) ? P_CONFIGURABLE : 0);
  if (is_accessor || (was_accessor && !is_data)) {
    value getter = V_UNDEFINED, setter = V_UNDEFINED;
    if (was_accessor) getter = ((accessor *)as_cell(current))->getter, setter = ((accessor *)as_cell(current))->setter;
    if (present[GE]) getter = field[GE];
    if (present[SE]) setter = field[SE];
    return obj_define_accessor(rt, o, k, getter, setter, f);
  }
  bool writable = was_accessor ? false : !!(flags & P_WRITABLE);
  if (present[WR]) writable = to_boolean(field[WR]);
  value v = present[VA] ? field[VA] : was_accessor ? V_UNDEFINED : current;
  if (writable) f |= P_WRITABLE;
  // A frozen array's element, or a typed array's, may not become anything else.
  if (key_is_index(k) && has_elements(o) && f != P_DEFAULT) obj_make_sparse(rt, o);
  return obj_define(rt, o, k, v, f);
}

// ---- [[HasProperty]], [[Delete]]
int obj_has(runtime *rt, object *o, key k) {
  for (;;) {
    if (o->class_id == CL_PROXY) return proxy_has(rt, o, k);
    if (o->class_id == CL_TYPED_ARRAY) {
      uint32_t index;
      bool valid;
      if (typed_array_index(o, k, &index, &valid)) return valid;
    }
    int found = obj_has_own(rt, o, k);
    if (found) return found;
    if (!o->proto) return 0;
    o = o->proto;
  }
}

int obj_delete(runtime *rt, object *o, key k, bool strict) {
  own_ready(rt, o, k);
  if (o->class_id == CL_PROXY) {
    int r = proxy_delete(rt, o, k);
    if (r == 0 && strict) { throw_error(rt, E_TYPE, "'deleteProperty' on proxy: trap returned falsish"); return -1; }
    return r;
  }
  if (key_is_index(k) && has_elements(o)) {
    uint32_t i = key_index(k);
    if (i < o->length && i < o->capacity && o->elements[i] != V_EMPTY) {
      if (o->flags & (O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS)) {
        if (strict) { throw_error(rt, E_TYPE, "Cannot delete property"); return -1; }
        return 0;
      }
      o->elements[i] = V_EMPTY;
    }
    return 1;
  }
  value v;
  int flags;
  int found = obj_get_own(rt, o, k, &v, &flags);
  if (found <= 0) return found < 0 ? -1 : 1;
  if (!(flags & P_CONFIGURABLE)) {
    if (strict) { throw_error(rt, E_TYPE, "Cannot delete property"); return -1; }
    return 0;
  }
  int32_t e = shape_find(o->shape, k);
  if (e >= 0) remove_property(rt, o, (uint32_t)e);
  return 1;
}

// ---- Keys, in the order the language defines: indices ascending, then strings, then symbols, as added.
static int compare_index(const void *a, const void *b) {
  uint32_t x = key_index(*(const key *)a), y = key_index(*(const key *)b);
  return x < y ? -1 : x > y;
}

value obj_own_keys(runtime *rt, object *o, int which) {
  if (o->class_id == CL_PROXY) {
    value keys = proxy_own_keys(rt, o);
    if (keys == V_EXCEPTION || (which & (KEYS_STRINGS | KEYS_SYMBOLS | KEYS_ENUMERABLE)) == (KEYS_STRINGS | KEYS_SYMBOLS)) return keys;
    object *all = as_object(keys);
    value result = array_new(rt, 0);
    for (uint32_t i = 0; i < all->length; i++) {
      value k = all->elements[i];
      if (is_symbol(k) ? !(which & KEYS_SYMBOLS) : !(which & KEYS_STRINGS)) continue;
      if (which & KEYS_ENUMERABLE) {
        value v;
        int flags;
        key kk = is_symbol(k) ? k : key_from_string(rt, k);
        int found = proxy_get_own(rt, o, kk, &v, &flags);
        if (found < 0) return V_EXCEPTION;
        if (!found || !(flags & P_ENUMERABLE)) continue;
      }
      array_push(rt, as_object(result), k);
    }
    return result;
  }
  own_ready(rt, o, KEY_NONE);
  value result = array_new(rt, 0);
  object *r = as_object(result);
  if (which & KEYS_STRINGS) {
    if (o->class_id == CL_STRING) {
      uint32_t n = as_string(((wrapper *)o)->inner)->length;
      for (uint32_t i = 0; i < n; i++) array_push(rt, r, str_from_int(rt, i));
    }
    if (o->class_id == CL_TYPED_ARRAY) {
      uint32_t n = typed_array_length(o);
      for (uint32_t i = 0; i < n; i++) array_push(rt, r, str_from_int(rt, i));
    }
    if (has_elements(o)) {
      uint32_t n = o->length < o->capacity ? o->length : o->capacity;
      for (uint32_t i = 0; i < n; i++) if (o->elements[i] != V_EMPTY) array_push(rt, r, str_from_int(rt, i));
    }
  }
  shape *s = o->shape;
  shape_materialize(s);
  uint32_t total = s->count + s->deleted;
  if (which & KEYS_STRINGS) {
    uint32_t indices = 0;
    for (uint32_t i = 0; i < total; i++) if (s->entries && key_is_index(s->entries[i].k)) indices++;
    if (indices) {
      key *sorted = malloc(indices * sizeof *sorted);
      uint32_t n = 0;
      for (uint32_t i = 0; i < total; i++) {
        shape_entry *e = &o->shape->entries[i];
        if (!key_is_index(e->k)) continue;
        if ((which & KEYS_ENUMERABLE) && !(e->flags & P_ENUMERABLE)) continue;
        sorted[n++] = e->k;
      }
      qsort(sorted, n, sizeof *sorted, compare_index);
      for (uint32_t i = 0; i < n; i++) array_push(rt, r, str_from_int(rt, key_index(sorted[i])));
      free(sorted);
    }
    if (o->class_id == CL_ARRAY && !(which & KEYS_ENUMERABLE)) array_push(rt, r, ATOM(rt, length));
    if (o->class_id == CL_STRING && !(which & KEYS_ENUMERABLE)) array_push(rt, r, ATOM(rt, length));
    for (uint32_t i = 0; i < total; i++) {
      shape_entry *e = &o->shape->entries[i];
      if (e->k == KEY_NONE || key_is_index(e->k) || is_symbol(e->k)) continue;
      if ((which & KEYS_ENUMERABLE) && !(e->flags & P_ENUMERABLE)) continue;
      array_push(rt, r, e->k);
    }
  }
  if (which & KEYS_SYMBOLS) {
    for (uint32_t i = 0; i < total; i++) {
      shape_entry *e = &o->shape->entries[i];
      if (!is_symbol(e->k) || ((symbol *)as_cell(e->k))->is_private) continue;
      if ((which & KEYS_ENUMERABLE) && !(e->flags & P_ENUMERABLE)) continue;
      array_push(rt, r, e->k);
    }
  }
  return result;
}

// ---- Integrity.
bool obj_prevent_extensions(runtime *rt, object *o) {
  if (o->class_id == CL_PROXY) return proxy_prevent_extensions(rt, o, true);
  o->flags &= (uint16_t)~O_EXTENSIBLE;
  return true;
}

bool obj_set_proto(runtime *rt, object *o, object *proto, bool should_throw) {
  if (o->class_id == CL_PROXY) return proxy_set_proto(rt, o, proto, should_throw);
  if (o->proto == proto) return true;
  if (!(o->flags & O_EXTENSIBLE) || o == as_object(rt->intrinsics[I_ObjectPrototype])) {
    if (should_throw) throw_error(rt, E_TYPE, "Attempted to assign to readonly property.");
    return false;
  }
  for (object *p = proto; p; p = p->proto) {
    if (p == o) {
      if (should_throw) throw_error(rt, E_TYPE, "cyclic __proto__ value");
      return false;
    }
    if (p->class_id == CL_PROXY) break;
  }
  o->proto = proto;
  return true;
}

bool obj_freeze(runtime *rt, object *o, bool freeze) {
  if (o->class_id == CL_PROXY || o->class_id == CL_TYPED_ARRAY) {
    if (!obj_prevent_extensions(rt, o)) return false;
    value keys = obj_own_keys(rt, o, KEYS_STRINGS | KEYS_SYMBOLS);
    if (keys == V_EXCEPTION) return false;
    object *list = as_object(keys);
    for (uint32_t i = 0; i < list->length; i++) {
      value kv = list->elements[i];
      key k = is_symbol(kv) ? kv : key_from_string(rt, kv);
      value d = obj_new(rt);
      obj_define(rt, as_object(d), ATOM(rt, configurable), V_FALSE, P_DEFAULT);
      if (freeze) {
        value v;
        int flags;
        int found = obj_get_own(rt, o, k, &v, &flags);
        if (found < 0) return false;
        if (found && !(flags & P_ACCESSOR)) obj_define(rt, as_object(d), ATOM(rt, writable), V_FALSE, P_DEFAULT);
      }
      if (!obj_define_own(rt, o, k, d, true)) return false;
    }
    return true;
  }
  own_ready(rt, o, KEY_NONE);
  o->flags &= (uint16_t)~O_EXTENSIBLE;
  o->flags |= freeze ? O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS : O_SEALED_ELEMENTS;
  if (freeze && o->class_id == CL_ARRAY) o->flags |= O_LENGTH_READONLY;
  shape *s = o->shape;
  shape_materialize(s);
  if (s->count) {
    layout_changing(rt, o);
    make_dictionary(rt, o);
    s = o->shape;
    uint32_t total = s->count + s->deleted;
    for (uint32_t i = 0; i < total; i++) {
      if (s->entries[i].k == KEY_NONE) continue;
      uint8_t f = s->entries[i].flags & (uint8_t)~P_CONFIGURABLE;
      if (freeze && !(f & P_ACCESSOR)) f &= (uint8_t)~P_WRITABLE;
      s->entries[i].flags = f;
    }
  }
  return true;
}

int obj_is_frozen(runtime *rt, object *o, bool frozen) {
  int extensible = is_extensible(rt, o);
  if (extensible) return extensible < 0 ? -1 : 0;
  value keys = obj_own_keys(rt, o, KEYS_STRINGS | KEYS_SYMBOLS);
  if (keys == V_EXCEPTION) return -1;
  object *list = as_object(keys);
  for (uint32_t i = 0; i < list->length; i++) {
    value kv = list->elements[i];
    key k = is_symbol(kv) ? kv : key_from_string(rt, kv);
    value v;
    int flags;
    int found = obj_get_own(rt, o, k, &v, &flags);
    if (found < 0) return -1;
    if (!found) continue;
    if (flags & P_CONFIGURABLE) return 0;
    if (frozen && !(flags & P_ACCESSOR) && (flags & P_WRITABLE)) return 0;
  }
  return 1;
}

bool array_set_length(runtime *rt, object *a, double length, bool strict) {
  uint32_t n = (uint32_t)length;
  if (n >= a->length) {
    if (!(a->flags & O_SPARSE) && n > a->capacity && n - a->length > (1u << 20)) obj_make_sparse(rt, a);
    a->length = n;
    return true;
  }
  if (a->flags & O_SPARSE) {
    // Delete index keys from the end down; a non-configurable one stops the shrink there.
    shape *s = a->shape;
    shape_materialize(s);
    uint32_t total = s->count + s->deleted, floor_ = n;
    for (uint32_t i = 0; i < total; i++) {
      shape_entry *e = &a->shape->entries[i];
      if (key_is_index(e->k) && key_index(e->k) >= n && !(e->flags & P_CONFIGURABLE) && key_index(e->k) + 1 > floor_)
        floor_ = key_index(e->k) + 1;
    }
    for (uint32_t i = 0; i < total; i++) {
      shape_entry *e = &a->shape->entries[i];
      if (key_is_index(e->k) && key_index(e->k) >= floor_) {
        remove_property(rt, a, i);
        total = a->shape->count + a->shape->deleted;
        i = (uint32_t)-1;
      }
    }
    a->length = floor_;
    if (floor_ != n) {
      if (strict) throw_error(rt, E_TYPE, "Cannot delete array element");
      return false;
    }
    return true;
  }
  if (a->flags & O_SEALED_ELEMENTS) {
    if (strict) throw_error(rt, E_TYPE, "Cannot delete array element");
    return false;
  }
  for (uint32_t i = n; i < a->length && i < a->capacity; i++) a->elements[i] = V_EMPTY;
  a->length = n;
  if (a->capacity > 64 && n < a->capacity / 4 && !(a->flags & O_INLINE_ELEMENTS)) {
    uint32_t capacity = n < 8 ? 8 : n;
    value *e = realloc(a->elements, capacity * sizeof *e);
    if (e) a->elements = e, a->capacity = capacity;
  }
  return true;
}
