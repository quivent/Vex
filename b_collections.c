// Map, Set, WeakMap, WeakSet, WeakRef and FinalizationRegistry.
// A Map or Set keeps its entries in insertion order, deleted ones as holes until compaction, with a hash index over
// them. Its live iterators are registered with it, so compaction can move their positions with the entries.
#include <math.h>
#include <stdlib.h>
#include "builtins.h"

typedef struct { value k, v; } pair;  // a deleted entry's k is V_EMPTY
typedef struct {
  object o;
  pair *entries;
  uint32_t used, capacity, size;
  uint32_t *index;  // entry + 1; 0 empty; UINT32_MAX deleted
  uint32_t index_size;
  iter_object **iterators;
  uint32_t iterator_count, iterator_capacity;
} map_object;

static uint32_t mix(uint64_t x) {
  x ^= x >> 33, x *= 0xff51afd7ed558ccdull, x ^= x >> 33, x *= 0xc4ceb9fe1a85ec53ull, x ^= x >> 33;
  return (uint32_t)x;
}

static value normalize_key(value k) {
  if (is_number(k) && !is_int(k)) {
    double d = as_double(k);
    if (d == 0) return make_int(0);
    return make_number(d);
  }
  return k;
}

static uint32_t hash_value(value k) {
  if (is_string(k)) return mix(str_hash(as_string(k)));  // FNV's low bits cluster for short, similar keys
  if (is_bigint(k)) {
    bigint *b = (bigint *)as_cell(k);
    uint64_t h = b->negative;
    for (uint32_t i = 0; i < b->count; i++) h = h * 31 + b->limbs[i];
    return mix(h);
  }
  return mix(k);
}

static bool keys_equal(value a, value b) {
  if (a == b) return true;
  if (is_string(a) && is_string(b)) {
    // Lengths and cached hashes first, then a short 8-bit key's bytes in line; anything else through str_equal.
    const string *x = as_string(a), *y = as_string(b);
    if (x->length != y->length || (x->hash && y->hash && x->hash != y->hash)) return false;
    if (!((x->h.bits | y->h.bits) & STR_WIDE) && x->length <= 16) {
      for (uint32_t i = 0; i < x->length; i++) if (x->u.narrow[i] != y->u.narrow[i]) return false;
      return true;
    }
    return str_equal(x, y);
  }
  if (is_bigint(a) && is_bigint(b)) return bigint_compare(a, b) == 0;
  return false;
}

static void trace_map(runtime *rt, object *o) {
  map_object *m = (map_object *)o;
  for (uint32_t i = 0; i < m->used; i++) {
    if (m->entries[i].k == V_EMPTY) continue;
    gc_mark_value(rt, m->entries[i].k), gc_mark_value(rt, m->entries[i].v);
  }
}

static void finalize_map(runtime *rt, object *o) {
  map_object *m = (map_object *)o;
  free(m->entries), free(m->index), free(m->iterators);
}

static void index_rebuild(map_object *m, uint32_t size) {
  free(m->index);
  m->index_size = size;
  m->index = calloc(size, sizeof(uint32_t));
  for (uint32_t i = 0; i < m->used; i++) {
    if (m->entries[i].k == V_EMPTY) continue;
    uint32_t j = hash_value(m->entries[i].k) & (size - 1);
    while (m->index[j]) j = (j + 1) & (size - 1);
    m->index[j] = i + 1;
  }
}

static int32_t map_find(map_object *m, value k) {
  if (!m->index_size) return -1;
  uint32_t mask = m->index_size - 1, j = hash_value(k) & mask;
  while (m->index[j]) {
    uint32_t e = m->index[j];
    if (e != UINT32_MAX && keys_equal(m->entries[e - 1].k, k)) return (int32_t)(e - 1);
    j = (j + 1) & mask;
  }
  return -1;
}

static void compact(map_object *m) {
  uint32_t kept = 0;
  uint32_t *moved = malloc((m->used + 1) * sizeof(uint32_t));  // live entries before each old position
  for (uint32_t i = 0; i < m->used; i++) {
    moved[i] = kept;
    if (m->entries[i].k != V_EMPTY) m->entries[kept++] = m->entries[i];
  }
  moved[m->used] = kept;
  for (uint32_t i = 0; i < m->iterator_count; i++) {
    iter_object *it = m->iterators[i];
    it->index = moved[it->index < m->used ? it->index : m->used];
  }
  free(moved);
  m->used = kept;
}

static void map_set(runtime *rt, map_object *m, value k, value v) {
  k = normalize_key(k);
  int32_t e = map_find(m, k);
  if (e >= 0) { m->entries[e].v = v; return; }
  if (m->used == m->capacity) {
    if (m->size * 2 < m->used && m->used >= 16) compact(m);
    if (m->used == m->capacity) {
      m->capacity = m->capacity ? m->capacity * 2 : 8;
      m->entries = realloc(m->entries, m->capacity * sizeof(pair));
      gc_account(rt, (ptrdiff_t)(m->capacity / 2 * sizeof(pair)));
    }
    index_rebuild(m, m->index_size < m->capacity * 2 ? m->capacity * 2 : m->index_size);
  }
  m->entries[m->used] = (pair){ k, v };
  uint32_t mask = m->index_size - 1, j = hash_value(k) & mask;
  while (m->index[j] && m->index[j] != UINT32_MAX) j = (j + 1) & mask;
  m->index[j] = ++m->used;
  m->size++;
}

static bool map_delete(map_object *m, value k) {
  k = normalize_key(k);
  if (!m->index_size) return false;
  uint32_t mask = m->index_size - 1, j = hash_value(k) & mask;
  while (m->index[j]) {
    uint32_t e = m->index[j];
    if (e != UINT32_MAX && keys_equal(m->entries[e - 1].k, k)) {
      m->entries[e - 1].k = V_EMPTY, m->entries[e - 1].v = V_UNDEFINED;
      m->index[j] = UINT32_MAX;
      m->size--;
      return true;
    }
    j = (j + 1) & mask;
  }
  return false;
}

static void map_clear(map_object *m) {
  for (uint32_t i = 0; i < m->used; i++) m->entries[i].k = V_EMPTY, m->entries[i].v = V_UNDEFINED;
  m->size = 0;
  if (m->index) memset(m->index, 0, m->index_size * sizeof(uint32_t));
  compact(m);
}

// ---- Constructors.
typedef struct { value target, adder; bool is_map; } fill_context;
static bool fill_each(runtime *rt, value v, void *context) {
  fill_context *f = context;
  if (!f->is_map) return call(rt, f->adder, f->target, 1, &v) != V_EXCEPTION;
  if (!is_object(v)) { throw_error(rt, E_TYPE, "Iterator value is not an entry object"); return false; }
  value args[2];
  if ((args[0] = obj_get(rt, v, index_key(0))) == V_EXCEPTION) return false;
  if ((args[1] = obj_get(rt, v, index_key(1))) == V_EXCEPTION) return false;
  return call(rt, f->adder, f->target, 2, args) != V_EXCEPTION;
}

static value collection_ctor(runtime *rt, value fn, value new_target, int class_id, int proto_id, size_t size,
                             value iterable, const char *adder_name, bool is_map, const char *name) {
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling %s constructor without new is invalid", name);
  object *proto = proto_from_ctor(rt, new_target, proto_id);
  if (!proto) return V_EXCEPTION;
  value o = cell_value(obj_alloc(rt, class_id, proto, size));
  if (is_nullish(iterable)) return o;
  value adder = obj_get(rt, o, name_key(rt, adder_name));
  if (adder == V_EXCEPTION) return adder;
  if (!is_callable(adder)) return throw_error(rt, E_TYPE, "'%s' is not a function", adder_name);
  fill_context f = { o, adder, is_map };
  if (!iterate(rt, iterable, fill_each, &f)) return V_EXCEPTION;
  return o;
}

NATIVE(map_ctor) { return collection_ctor(rt, fn, new_target, CL_MAP, I_MapPrototype, sizeof(map_object), ARG(0), "set", true, "Map"); }
NATIVE(set_ctor) { return collection_ctor(rt, fn, new_target, CL_SET, I_SetPrototype, sizeof(map_object), ARG(0), "add", false, "Set"); }

#define THIS_MAP(cls, method)                                                                                       \
  if (!has_class(this_value, cls)) return throw_error(rt, E_TYPE, method " called on an incompatible receiver");    \
  map_object *m = (map_object *)as_object(this_value);

NATIVE(map_get) {
  THIS_MAP(CL_MAP, "Map.prototype.get");
  int32_t e = map_find(m, normalize_key(ARG(0)));
  return e < 0 ? V_UNDEFINED : m->entries[e].v;
}
NATIVE(map_set_native) {
  THIS_MAP(CL_MAP, "Map.prototype.set");
  map_set(rt, m, ARG(0), ARG(1));
  return this_value;
}
NATIVE(set_add) {
  THIS_MAP(CL_SET, "Set.prototype.add");
  map_set(rt, m, ARG(0), ARG(0));
  return this_value;
}
NATIVE(collection_has) {
  THIS_MAP(MAGIC, "has");
  return make_bool(map_find(m, normalize_key(ARG(0))) >= 0);
}
NATIVE(collection_delete) {
  THIS_MAP(MAGIC, "delete");
  return make_bool(map_delete(m, ARG(0)));
}
NATIVE(collection_clear) {
  THIS_MAP(MAGIC, "clear");
  map_clear(m);
  return V_UNDEFINED;
}
NATIVE(collection_size) {
  THIS_MAP(MAGIC, "size");
  return make_int((int32_t)m->size);
}
NATIVE(collection_for_each) {
  THIS_MAP(MAGIC & 0xFF, "forEach");
  value callback = ARG(0);
  if (!is_callable(callback)) return throw_error(rt, E_TYPE, "forEach requires a function");
  for (uint32_t i = 0; i < m->used; i++) {
    pair p = m->entries[i];
    if (p.k == V_EMPTY) continue;
    value args[3] = { p.v, p.k, this_value };
    if (call(rt, callback, ARG(1), 3, args) == V_EXCEPTION) return V_EXCEPTION;
  }
  return V_UNDEFINED;
}

// Map.groupBy.
typedef struct { value fn, out; double index; } group_context;
static bool group_each(runtime *rt, value v, void *context) {
  group_context *g = context;
  value args[2] = { v, make_number(g->index++) };
  value k = call(rt, g->fn, V_UNDEFINED, 2, args);
  if (k == V_EXCEPTION) return false;
  map_object *m = (map_object *)as_object(g->out);
  int32_t e = map_find(m, normalize_key(k));
  value list;
  if (e < 0) {
    list = array_new(rt, 0);
    map_set(rt, m, k, list);
  } else {
    list = m->entries[e].v;
  }
  return array_push(rt, as_object(list), v);
}
NATIVE(map_group_by) {
  if (!is_callable(ARG(1))) return throw_error(rt, E_TYPE, "Map.groupBy requires a callback");
  group_context g = { ARG(1), cell_value(obj_alloc(rt, CL_MAP, intrinsic(rt, I_MapPrototype), sizeof(map_object))), 0 };
  if (!iterate(rt, ARG(0), group_each, &g)) return V_EXCEPTION;
  return g.out;
}

// ---- Iterators: kind 0 keys, 1 values, 2 entries.
static void register_iterator(map_object *m, iter_object *it) {
  if (m->iterator_count == m->iterator_capacity) {
    m->iterator_capacity = m->iterator_capacity ? m->iterator_capacity * 2 : 4;
    m->iterators = realloc(m->iterators, m->iterator_capacity * sizeof *m->iterators);
  }
  m->iterators[m->iterator_count++] = it;
}

static void unregister_iterator(map_object *m, iter_object *it) {
  for (uint32_t i = 0; i < m->iterator_count; i++)
    if (m->iterators[i] == it) { m->iterators[i] = m->iterators[--m->iterator_count]; return; }
}

static void finalize_iterator(runtime *rt, object *o) {
  iter_object *it = (iter_object *)o;
  if (it->extra != V_TRUE || !is_object(it->target)) return;
  if (!as_cell(it->target)->marked) return;  // the collection dies too
  unregister_iterator((map_object *)as_object(it->target), it);
}

NATIVE(collection_iterator) {
  int class_id = MAGIC >> 8, kind = MAGIC & 0xFF;
  THIS_MAP(class_id, "iterator");
  value v = iter_new(rt, class_id == CL_MAP ? I_MapIteratorPrototype : I_SetIteratorPrototype, this_value, kind);
  iter_object *it = (iter_object *)as_object(v);
  it->extra = V_TRUE;
  register_iterator(m, it);
  return v;
}

// One step of a Map or Set iterator: what next() returns, without its result object.
static bool collection_iterator_step(runtime *rt, value self, value *out, bool *done) {
  if (!has_class(self, CL_ITERATOR)) return throw_error(rt, E_TYPE, "Iterator next called on an incompatible receiver"), false;
  iter_object *it = (iter_object *)as_object(self);
  *out = V_UNDEFINED, *done = true;
  if (it->done) return true;
  map_object *m = (map_object *)as_object(it->target);
  while (it->index < m->used && m->entries[it->index].k == V_EMPTY) it->index++;
  if (it->index >= m->used) {
    it->done = true;
    unregister_iterator(m, it);
    it->extra = V_UNDEFINED;
    return true;
  }
  pair p = m->entries[it->index++];
  *done = false;
  if (it->kind == 0) *out = p.k;
  else if (it->kind == 1) *out = p.v;
  else { value both[2] = { p.k, p.v }; *out = array_from(rt, both, 2); }
  return true;
}

NATIVE(collection_iterator_next) {
  value v;
  bool done;
  if (!collection_iterator_step(rt, this_value, &v, &done)) return V_EXCEPTION;
  return iterator_result(rt, v, done);
}

// ---- Set methods: union, intersection and the rest, over a set-like (size, has, keys).
typedef struct { value obj, has, keys; double size; } set_record;

static bool get_set_record(runtime *rt, value v, set_record *r) {
  if (!is_object(v)) { throw_error(rt, E_TYPE, "The argument must be a set-like object"); return false; }
  value size = obj_get(rt, v, ATOM(rt, size));
  if (size == V_EXCEPTION) return false;
  double n;
  if (!to_number(rt, size, &n)) return false;
  if (n != n) { throw_error(rt, E_TYPE, "The size of a set-like object must be a number"); return false; }
  r->obj = v, r->size = n;
  if ((r->has = obj_get(rt, v, ATOM(rt, has))) == V_EXCEPTION) return false;
  if (!is_callable(r->has)) { throw_error(rt, E_TYPE, "The set-like object's has is not a function"); return false; }
  if ((r->keys = obj_get(rt, v, name_key(rt, "keys"))) == V_EXCEPTION) return false;
  if (!is_callable(r->keys)) { throw_error(rt, E_TYPE, "The set-like object's keys is not a function"); return false; }
  return true;
}

static value new_set(runtime *rt) { return cell_value(obj_alloc(rt, CL_SET, intrinsic(rt, I_SetPrototype), sizeof(map_object))); }

static value copy_set(runtime *rt, map_object *m) {
  value out = new_set(rt);
  for (uint32_t i = 0; i < m->used; i++) if (m->entries[i].k != V_EMPTY) map_set(rt, (map_object *)as_object(out), m->entries[i].k, m->entries[i].k);
  return out;
}

// Calls `each` with every key of a set-like's keys().
static bool each_key(runtime *rt, set_record *r, bool (*each)(runtime *, value, void *), void *context) {
  value it = call(rt, r->keys, r->obj, 0, NULL);
  if (it == V_EXCEPTION) return false;
  if (!is_object(it)) { throw_error(rt, E_TYPE, "keys() did not return an object"); return false; }
  value next = obj_get(rt, it, ATOM(rt, next));
  if (next == V_EXCEPTION) return false;
  for (;;) {
    value res = call(rt, next, it, 0, NULL);
    if (res == V_EXCEPTION) return false;
    if (!is_object(res)) { throw_error(rt, E_TYPE, "Iterator result is not an object"); return false; }
    value done = obj_get(rt, res, ATOM(rt, done));
    if (done == V_EXCEPTION) return false;
    if (to_boolean(done)) return true;
    value v = obj_get(rt, res, ATOM(rt, value));
    if (v == V_EXCEPTION) return false;
    if (!each(rt, v, context)) return false;
  }
}

static int record_has(runtime *rt, set_record *r, value k) {
  value h = call(rt, r->has, r->obj, 1, &k);
  if (h == V_EXCEPTION) return -1;
  return to_boolean(h);
}

typedef struct { map_object *out, *self; int mode; } set_op;
static bool add_key(runtime *rt, value k, void *context) { set_op *s = context; map_set(rt, s->out, k, normalize_key(k)); return true; }
static bool keep_common(runtime *rt, value k, void *context) {
  set_op *s = context;
  if (map_find(s->self, normalize_key(k)) >= 0) map_set(rt, s->out, k, normalize_key(k));
  return true;
}
static bool remove_key(runtime *rt, value k, void *context) { set_op *s = context; map_delete(s->out, k); return true; }
static bool toggle_key(runtime *rt, value k, void *context) {
  set_op *s = context;
  k = normalize_key(k);
  if (map_find(s->self, k) >= 0) map_delete(s->out, k);
  else map_set(rt, s->out, k, k);
  return true;
}
static bool found_in_self(runtime *rt, value k, void *context) {
  set_op *s = context;
  if (map_find(s->self, normalize_key(k)) >= 0) { s->mode = 1; return false; }
  return true;
}
static bool missing_in_self(runtime *rt, value k, void *context) {
  set_op *s = context;
  if (map_find(s->self, normalize_key(k)) < 0) { s->mode = 1; return false; }
  return true;
}

enum { SO_UNION, SO_INTERSECTION, SO_DIFFERENCE, SO_SYMMETRIC, SO_SUBSET, SO_SUPERSET, SO_DISJOINT };
NATIVE(set_operation) {
  THIS_MAP(CL_SET, "Set method");
  set_record r;
  if (!get_set_record(rt, ARG(0), &r)) return V_EXCEPTION;
  set_op s = { NULL, m, 0 };
  switch (MAGIC) {
  case SO_UNION: {
    value out = copy_set(rt, m);
    s.out = (map_object *)as_object(out);
    return each_key(rt, &r, add_key, &s) ? out : V_EXCEPTION;
  }
  case SO_INTERSECTION: {
    value out = new_set(rt);
    s.out = (map_object *)as_object(out);
    if (m->size <= r.size) {
      for (uint32_t i = 0; i < m->used; i++) {
        value k = m->entries[i].k;
        if (k == V_EMPTY) continue;
        int has = record_has(rt, &r, k);
        if (has < 0) return V_EXCEPTION;
        if (has) map_set(rt, s.out, k, k);
      }
      return out;
    }
    return each_key(rt, &r, keep_common, &s) ? out : V_EXCEPTION;
  }
  case SO_DIFFERENCE: {
    value out = copy_set(rt, m);
    s.out = (map_object *)as_object(out);
    if (m->size <= r.size) {
      for (uint32_t i = 0; i < m->used; i++) {
        value k = m->entries[i].k;
        if (k == V_EMPTY) continue;
        int has = record_has(rt, &r, k);
        if (has < 0) return V_EXCEPTION;
        if (has) map_delete(s.out, k);
      }
      return out;
    }
    return each_key(rt, &r, remove_key, &s) ? out : V_EXCEPTION;
  }
  case SO_SYMMETRIC: {
    value out = copy_set(rt, m);
    s.out = (map_object *)as_object(out);
    return each_key(rt, &r, toggle_key, &s) ? out : V_EXCEPTION;
  }
  case SO_SUBSET:
    if (m->size > r.size) return V_FALSE;
    for (uint32_t i = 0; i < m->used; i++) {
      if (m->entries[i].k == V_EMPTY) continue;
      int has = record_has(rt, &r, m->entries[i].k);
      if (has < 0) return V_EXCEPTION;
      if (!has) return V_FALSE;
    }
    return V_TRUE;
  case SO_SUPERSET:
    if (m->size < r.size) return V_FALSE;
    if (!each_key(rt, &r, missing_in_self, &s) && !s.mode) return V_EXCEPTION;
    return make_bool(!s.mode);
  default:
    if (m->size <= r.size) {
      for (uint32_t i = 0; i < m->used; i++) {
        if (m->entries[i].k == V_EMPTY) continue;
        int has = record_has(rt, &r, m->entries[i].k);
        if (has < 0) return V_EXCEPTION;
        if (has) return V_FALSE;
      }
      return V_TRUE;
    }
    if (!each_key(rt, &r, found_in_self, &s) && !s.mode) return V_EXCEPTION;
    return make_bool(!s.mode);
  }
}

// ---- Weak collections: entries whose keys are held weakly, settled after marking (ephemerons).
typedef struct { value k, v; } weak_entry;  // k V_EMPTY: free; V_UNDEFINED: deleted
typedef struct { object o; weak_entry *table; uint32_t size, count, deleted; } weak_object;  // deleted: tombstones

static bool can_be_held_weakly(value v) {
  return is_object(v) || (is_symbol(v) && ((symbol *)as_cell(v))->registered == V_EMPTY);
}

static void trace_weak(runtime *rt, object *o) { gc_note_weak(rt, o); }

static bool propagate_weak(runtime *rt, object *o) {
  weak_object *w = (weak_object *)o;
  bool changed = false;
  for (uint32_t i = 0; i < w->size; i++) {
    weak_entry *e = &w->table[i];
    if (!is_cell(e->k) || !gc_is_marked(e->k)) continue;
    if (is_cell(e->v) && !gc_is_marked(e->v)) { gc_mark_value(rt, e->v); changed = true; }
  }
  return changed;
}

static void clear_weak(runtime *rt, object *o) {
  weak_object *w = (weak_object *)o;
  for (uint32_t i = 0; i < w->size; i++) {
    weak_entry *e = &w->table[i];
    if (is_cell(e->k) && !gc_is_marked(e->k)) e->k = V_UNDEFINED, e->v = V_UNDEFINED, w->count--, w->deleted++;
  }
}

static void finalize_weak(runtime *rt, object *o) { free(((weak_object *)o)->table); }

static weak_entry *weak_slot(weak_object *w, value k, bool insert) {
  if (!w->size) return NULL;
  uint32_t mask = w->size - 1, j = mix(k) & mask;
  weak_entry *tomb = NULL;
  while (w->table[j].k != V_EMPTY) {
    if (w->table[j].k == k) return &w->table[j];
    if (w->table[j].k == V_UNDEFINED && !tomb) tomb = &w->table[j];
    j = (j + 1) & mask;
  }
  if (!insert) return NULL;
  return tomb ? tomb : &w->table[j];
}

static void weak_put(runtime *rt, weak_object *w, value k, value v) {
  weak_entry *e = weak_slot(w, k, false);
  if (e) { e->v = v; return; }
  // Live entries and tombstones together stay under half the table; a rebuild drops the tombstones, and grows the
  // table only when the live entries need it.
  if ((w->count + w->deleted + 1) * 2 > w->size) {
    weak_entry *old = w->table;
    uint32_t old_size = w->size;
    if (!w->size) w->size = 16;
    else if ((w->count + 1) * 4 > w->size) w->size *= 2;
    w->deleted = 0;
    w->table = malloc(w->size * sizeof(weak_entry));
    for (uint32_t i = 0; i < w->size; i++) w->table[i].k = V_EMPTY, w->table[i].v = V_UNDEFINED;
    w->count = 0;
    for (uint32_t i = 0; i < old_size; i++)
      if (is_cell(old[i].k)) *weak_slot(w, old[i].k, true) = old[i], w->count++;
    free(old);
  }
  e = weak_slot(w, k, true);
  if (e->k == V_UNDEFINED) w->deleted--;
  e->k = k, e->v = v;
  w->count++;
}

NATIVE(weakmap_ctor) { return collection_ctor(rt, fn, new_target, CL_WEAKMAP, I_WeakMapPrototype, sizeof(weak_object), ARG(0), "set", true, "WeakMap"); }
NATIVE(weakset_ctor) { return collection_ctor(rt, fn, new_target, CL_WEAKSET, I_WeakSetPrototype, sizeof(weak_object), ARG(0), "add", false, "WeakSet"); }

#define THIS_WEAK(cls, method)                                                                                      \
  if (!has_class(this_value, cls)) return throw_error(rt, E_TYPE, method " called on an incompatible receiver");    \
  weak_object *w = (weak_object *)as_object(this_value);

NATIVE(weak_get) {
  THIS_WEAK(CL_WEAKMAP, "WeakMap.prototype.get");
  weak_entry *e = weak_slot(w, ARG(0), false);
  return e ? e->v : V_UNDEFINED;
}
NATIVE(weak_set) {
  int cls = MAGIC;
  THIS_WEAK(cls, "WeakMap.prototype.set");
  if (!can_be_held_weakly(ARG(0))) return throw_error(rt, E_TYPE, "%s", cls == CL_WEAKMAP ? "WeakMap keys must be objects or non-registered symbols" : "WeakSet values must be objects or non-registered symbols");
  weak_put(rt, w, ARG(0), cls == CL_WEAKMAP ? ARG(1) : V_TRUE);
  return this_value;
}
NATIVE(weak_has) {
  THIS_WEAK(MAGIC, "has");
  return make_bool(weak_slot(w, ARG(0), false) != NULL);
}
NATIVE(weak_delete) {
  THIS_WEAK(MAGIC, "delete");
  weak_entry *e = weak_slot(w, ARG(0), false);
  if (!e) return V_FALSE;
  e->k = V_UNDEFINED, e->v = V_UNDEFINED, w->count--, w->deleted++;
  return V_TRUE;
}

// ---- WeakRef.
typedef struct { object o; value target; } weakref_object;
static void trace_weakref(runtime *rt, object *o) { gc_note_weak(rt, o); }
static void clear_weakref(runtime *rt, object *o) {
  weakref_object *r = (weakref_object *)o;
  if (is_cell(r->target) && !gc_is_marked(r->target)) r->target = V_UNDEFINED;
}
NATIVE(weakref_ctor) {
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling WeakRef constructor without new is invalid");
  if (!can_be_held_weakly(ARG(0))) return throw_error(rt, E_TYPE, "WeakRef: invalid target");
  object *proto = proto_from_ctor(rt, new_target, I_WeakRefPrototype);
  if (!proto) return V_EXCEPTION;
  weakref_object *r = (weakref_object *)obj_alloc(rt, CL_WEAKREF, proto, sizeof(weakref_object));
  r->target = ARG(0);
  return cell_value(r);
}
NATIVE(weakref_deref) {
  if (!has_class(this_value, CL_WEAKREF)) return throw_error(rt, E_TYPE, "WeakRef.prototype.deref called on an incompatible receiver");
  return ((weakref_object *)as_object(this_value))->target;
}

// ---- FinalizationRegistry: cells [target (weak), held, token (weak)].
typedef struct { value target, held, token; } registry_cell;
typedef struct { object o; value cleanup; registry_cell *cells; uint32_t count, capacity; } registry_object;

static void trace_registry(runtime *rt, object *o) {
  registry_object *r = (registry_object *)o;
  gc_mark_value(rt, r->cleanup);
  for (uint32_t i = 0; i < r->count; i++) gc_mark_value(rt, r->cells[i].held);
  gc_note_weak(rt, o);
}
static void clear_registry(runtime *rt, object *o) {
  registry_object *r = (registry_object *)o;
  uint32_t kept = 0;
  for (uint32_t i = 0; i < r->count; i++) {
    registry_cell c = r->cells[i];
    if (is_cell(c.target) && !gc_is_marked(c.target)) {
      enqueue_job(rt, JOB_REGISTRY_CLEANUP, r->cleanup, c.held, V_UNDEFINED);
      continue;
    }
    if (is_cell(c.token) && !gc_is_marked(c.token)) c.token = V_UNDEFINED;
    r->cells[kept++] = c;
  }
  r->count = kept;
}
static void finalize_registry(runtime *rt, object *o) { free(((registry_object *)o)->cells); }

void registry_cleanup_job(runtime *rt, job *j) {
  if (call(rt, j->fn, V_UNDEFINED, 1, &j->argument) == V_EXCEPTION) take_exception(rt);
}

NATIVE(registry_ctor) {
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling FinalizationRegistry constructor without new is invalid");
  if (!is_callable(ARG(0))) return throw_error(rt, E_TYPE, "FinalizationRegistry: cleanup must be callable");
  object *proto = proto_from_ctor(rt, new_target, I_RegistryPrototype);
  if (!proto) return V_EXCEPTION;
  registry_object *r = (registry_object *)obj_alloc(rt, CL_REGISTRY, proto, sizeof(registry_object));
  r->cleanup = ARG(0);
  return cell_value(r);
}
NATIVE(registry_register) {
  if (!has_class(this_value, CL_REGISTRY)) return throw_error(rt, E_TYPE, "register called on an incompatible receiver");
  registry_object *r = (registry_object *)as_object(this_value);
  value target = ARG(0), held = ARG(1), token = ARG(2);
  if (!can_be_held_weakly(target)) return throw_error(rt, E_TYPE, "FinalizationRegistry.prototype.register: invalid target");
  if (same_value(target, held)) return throw_error(rt, E_TYPE, "FinalizationRegistry.prototype.register: target and holdings must not be same");
  if (token != V_UNDEFINED && !can_be_held_weakly(token)) return throw_error(rt, E_TYPE, "FinalizationRegistry.prototype.register: invalid unregister token");
  if (r->count == r->capacity) {
    r->capacity = r->capacity ? r->capacity * 2 : 8;
    r->cells = realloc(r->cells, r->capacity * sizeof(registry_cell));
  }
  r->cells[r->count++] = (registry_cell){ target, held, token };
  return V_UNDEFINED;
}
NATIVE(registry_unregister) {
  if (!has_class(this_value, CL_REGISTRY)) return throw_error(rt, E_TYPE, "unregister called on an incompatible receiver");
  if (!can_be_held_weakly(ARG(0))) return throw_error(rt, E_TYPE, "Invalid unregister token");
  registry_object *r = (registry_object *)as_object(this_value);
  uint32_t kept = 0;
  bool removed = false;
  for (uint32_t i = 0; i < r->count; i++) {
    if (r->cells[i].token == ARG(0)) { removed = true; continue; }
    r->cells[kept++] = r->cells[i];
  }
  r->count = kept;
  return make_bool(removed);
}

NATIVE(species_getter) { return this_value; }

void init_collections(runtime *rt) {
  class_trace[CL_MAP] = class_trace[CL_SET] = trace_map;
  class_finalize[CL_MAP] = class_finalize[CL_SET] = finalize_map;
  class_finalize[CL_ITERATOR] = finalize_iterator;
  class_trace[CL_WEAKMAP] = class_trace[CL_WEAKSET] = trace_weak;
  class_weak_propagate[CL_WEAKMAP] = propagate_weak;
  class_weak_clear[CL_WEAKMAP] = class_weak_clear[CL_WEAKSET] = clear_weak;
  class_finalize[CL_WEAKMAP] = class_finalize[CL_WEAKSET] = finalize_weak;
  class_trace[CL_WEAKREF] = trace_weakref;
  class_weak_clear[CL_WEAKREF] = clear_weakref;
  class_trace[CL_REGISTRY] = trace_registry;
  class_weak_clear[CL_REGISTRY] = clear_registry;
  class_finalize[CL_REGISTRY] = finalize_registry;

  value map = define_class(rt, "Map", map_ctor, 0, I_MapPrototype, 0);
  object *mp = intrinsic(rt, I_MapPrototype);
  define_native(rt, as_object(map), "groupBy", map_group_by, 2, 0);
  define_getter(rt, as_object(map), rt->symbols[S_species], species_getter, 0);
  define_native(rt, mp, "get", map_get, 1, 0);
  define_native(rt, mp, "set", map_set_native, 2, 0);
  define_native(rt, mp, "has", collection_has, 1, CL_MAP);
  define_native(rt, mp, "delete", collection_delete, 1, CL_MAP);
  define_native(rt, mp, "clear", collection_clear, 0, CL_MAP);
  define_native(rt, mp, "forEach", collection_for_each, 1, CL_MAP);
  define_getter(rt, mp, ATOM(rt, size), collection_size, CL_MAP);
  define_native(rt, mp, "keys", collection_iterator, 0, CL_MAP << 8 | 0);
  define_native(rt, mp, "values", collection_iterator, 0, CL_MAP << 8 | 1);
  value entries = define_native(rt, mp, "entries", collection_iterator, 0, CL_MAP << 8 | 2);
  obj_define(rt, mp, rt->symbols[S_iterator], entries, P_WRITABLE | P_CONFIGURABLE);
  define_tag(rt, mp, "Map");

  value set = define_class(rt, "Set", set_ctor, 0, I_SetPrototype, 0);
  object *sp = intrinsic(rt, I_SetPrototype);
  define_getter(rt, as_object(set), rt->symbols[S_species], species_getter, 0);
  define_native(rt, sp, "add", set_add, 1, 0);
  define_native(rt, sp, "has", collection_has, 1, CL_SET);
  define_native(rt, sp, "delete", collection_delete, 1, CL_SET);
  define_native(rt, sp, "clear", collection_clear, 0, CL_SET);
  define_native(rt, sp, "forEach", collection_for_each, 1, CL_SET);
  define_getter(rt, sp, ATOM(rt, size), collection_size, CL_SET);
  define_native(rt, sp, "entries", collection_iterator, 0, CL_SET << 8 | 2);
  value values = define_native(rt, sp, "values", collection_iterator, 0, CL_SET << 8 | 1);
  obj_define(rt, sp, name_key(rt, "keys"), values, P_WRITABLE | P_CONFIGURABLE);
  obj_define(rt, sp, rt->symbols[S_iterator], values, P_WRITABLE | P_CONFIGURABLE);
  static const char *const operations[] = { "union", "intersection", "difference", "symmetricDifference", "isSubsetOf", "isSupersetOf", "isDisjointFrom" };
  for (int i = 0; i <= SO_DISJOINT; i++) define_native(rt, sp, operations[i], set_operation, 1, i);
  define_tag(rt, sp, "Set");

  object *mip = intrinsic(rt, I_MapIteratorPrototype), *sip = intrinsic(rt, I_SetIteratorPrototype);
  ((native *)as_object(define_native(rt, mip, "next", collection_iterator_next, 0, 0)))->step = collection_iterator_step;
  define_tag(rt, mip, "Map Iterator");
  ((native *)as_object(define_native(rt, sip, "next", collection_iterator_next, 0, 0)))->step = collection_iterator_step;
  define_tag(rt, sip, "Set Iterator");

  define_class(rt, "WeakMap", weakmap_ctor, 0, I_WeakMapPrototype, 0);
  object *wmp = intrinsic(rt, I_WeakMapPrototype);
  define_native(rt, wmp, "get", weak_get, 1, 0);
  define_native(rt, wmp, "set", weak_set, 2, CL_WEAKMAP);
  define_native(rt, wmp, "has", weak_has, 1, CL_WEAKMAP);
  define_native(rt, wmp, "delete", weak_delete, 1, CL_WEAKMAP);
  define_tag(rt, wmp, "WeakMap");
  define_class(rt, "WeakSet", weakset_ctor, 0, I_WeakSetPrototype, 0);
  object *wsp = intrinsic(rt, I_WeakSetPrototype);
  define_native(rt, wsp, "add", weak_set, 1, CL_WEAKSET);
  define_native(rt, wsp, "has", weak_has, 1, CL_WEAKSET);
  define_native(rt, wsp, "delete", weak_delete, 1, CL_WEAKSET);
  define_tag(rt, wsp, "WeakSet");
  define_class(rt, "WeakRef", weakref_ctor, 1, I_WeakRefPrototype, 0);
  define_native(rt, intrinsic(rt, I_WeakRefPrototype), "deref", weakref_deref, 0, 0);
  define_tag(rt, intrinsic(rt, I_WeakRefPrototype), "WeakRef");
  define_class(rt, "FinalizationRegistry", registry_ctor, 1, I_RegistryPrototype, 0);
  object *rp = intrinsic(rt, I_RegistryPrototype);
  define_native(rt, rp, "register", registry_register, 2, 0);
  define_native(rt, rp, "unregister", registry_unregister, 1, 0);
  define_tag(rt, rp, "FinalizationRegistry");
}
