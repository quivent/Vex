// Array: the constructor, its statics, its prototype, and the array iterator. Each method works on any array-like,
// as the language says, with a direct path for dense arrays.
#include <math.h>
#include <stdlib.h>
#include "builtins.h"

// ---- Index access on any object.
static key big_index_key(runtime *rt, double i) {
  if (i < 4294967295.0) return index_key((uint32_t)i);
  return key_from_string(rt, str_from_number(rt, i));
}

static inline bool dense(value o) {
  return has_class(o, CL_ARRAY) && !(as_object(o)->flags & O_SPARSE);
}

static value get_at(runtime *rt, value o, double i) {
  if (dense(o)) {
    object *a = as_object(o);
    if (i < a->length && i < a->capacity && a->elements[(uint32_t)i] != V_EMPTY) return a->elements[(uint32_t)i];
  }
  return obj_get(rt, o, big_index_key(rt, i));
}

static int has_at(runtime *rt, value o, double i) {
  if (dense(o)) {
    object *a = as_object(o);
    if (i < a->length && i < a->capacity && a->elements[(uint32_t)i] != V_EMPTY) return 1;
  }
  return obj_has(rt, as_object(o), big_index_key(rt, i));
}

static bool set_at(runtime *rt, value o, double i, value v) { return obj_set(rt, o, big_index_key(rt, i), v, true); }

static bool create_at(runtime *rt, value o, double i, value v) {
  if (!obj_define(rt, as_object(o), big_index_key(rt, i), v, P_DEFAULT)) {
    if (!rt->has_exception) throw_error(rt, E_TYPE, "Cannot add property %.0f, object is not extensible", i);
    return false;
  }
  return true;
}

static bool delete_at(runtime *rt, value o, double i) { return obj_delete(rt, as_object(o), big_index_key(rt, i), true) >= 0; }

static bool set_length(runtime *rt, value o, double n) { return obj_set(rt, o, ATOM(rt, length), make_number(n), true); }

static double relative(runtime *rt, value v, double length, double fallback, bool *ok) {
  *ok = true;
  if (v == V_UNDEFINED) return fallback;
  double d;
  if (!to_integer(rt, v, &d)) { *ok = false; return 0; }
  return clamp_index(d, length);
}

// The object and its length, as every generic method starts.
#define START()                                                                                                     \
  value o = to_object(rt, this_value);                                                                              \
  if (o == V_EXCEPTION) return o;                                                                                   \
  bool ok_;                                                                                                         \
  double len = length_of(rt, o, &ok_);                                                                              \
  if (!ok_) return V_EXCEPTION;

static value array_species_create(runtime *rt, value original, double length) {
  bool ok;
  bool array = is_array(rt, original, &ok);
  if (!ok) return V_EXCEPTION;
  if (!array) {
    if (length > 4294967295.0) return throw_error(rt, E_RANGE, "Invalid array length");
    return array_new(rt, (uint32_t)length);
  }
  value c = obj_get(rt, original, ATOM(rt, constructor));
  if (c == V_EXCEPTION) return c;
  if (is_object(c)) {
    c = obj_get(rt, c, rt->symbols[S_species]);
    if (c == V_EXCEPTION) return c;
    if (c == V_NULL) c = V_UNDEFINED;
  }
  if (c == V_UNDEFINED || c == rt->intrinsics[I_Array]) {
    if (length > 4294967295.0) return throw_error(rt, E_RANGE, "Invalid array length");
    return array_new(rt, (uint32_t)length);
  }
  if (!is_constructor(c)) return throw_error(rt, E_TYPE, "species is not a constructor");
  value n = make_number(length);
  return construct(rt, c, 1, &n, c);
}

// ---- Array.
NATIVE(array_ctor) {
  object *proto = proto_from_ctor(rt, new_target == V_UNDEFINED ? fn : new_target, I_ArrayPrototype);
  if (!proto) return V_EXCEPTION;
  value a;
  if (argc == 1 && is_number(argv[0])) {
    double n = as_double(argv[0]);
    if (n < 0 || n != (double)(uint32_t)n) return throw_error(rt, E_RANGE, "Array length must be a positive integer of safe magnitude.");
    a = array_new(rt, (uint32_t)n);
  } else {
    a = array_from(rt, argv, (uint32_t)argc);
  }
  as_object(a)->proto = proto;
  return a;
}

NATIVE(array_is_array) {
  bool ok;
  bool r = is_array(rt, ARG(0), &ok);
  return ok ? make_bool(r) : V_EXCEPTION;
}

NATIVE(array_of) {
  value c = this_value, a;
  value n = make_int(argc);
  if (is_constructor(c) && c != rt->intrinsics[I_Array]) a = construct(rt, c, 1, &n, c);
  else a = array_new(rt, 0);
  if (a == V_EXCEPTION) return a;
  for (int i = 0; i < argc; i++) if (!create_at(rt, a, i, argv[i])) return V_EXCEPTION;
  if (!set_length(rt, a, argc)) return V_EXCEPTION;
  return a;
}

typedef struct { value target, fn, this_arg; double index; } from_context;
static bool from_each(runtime *rt, value v, void *context) {
  from_context *f = context;
  if (f->fn != V_UNDEFINED) {
    value args[2] = { v, make_number(f->index) };
    v = call(rt, f->fn, f->this_arg, 2, args);
    if (v == V_EXCEPTION) return false;
  }
  return create_at(rt, f->target, f->index++, v);
}

NATIVE(array_from_native) {
  value items = ARG(0), mapper = ARG(1);
  if (mapper != V_UNDEFINED && !is_callable(mapper)) return throw_error(rt, E_TYPE, "Array.from: the mapper is not a function");
  bool custom = is_constructor(this_value) && this_value != rt->intrinsics[I_Array];
  if (is_nullish(items)) return throw_error(rt, E_TYPE, "Array.from requires an array-like object");
  value method = obj_get(rt, items, rt->symbols[S_iterator]);
  if (method == V_EXCEPTION) return method;
  if (method == V_NULL) method = V_UNDEFINED;
  if (method != V_UNDEFINED && !is_callable(method))
    return throw_error(rt, E_TYPE, "Array.from requires that the property of the first argument, items[Symbol.iterator], when exists, be a function");
  if (method == V_EXCEPTION) return method;
  if (method != V_UNDEFINED) {
    value a = custom ? construct(rt, this_value, 0, NULL, this_value) : array_new(rt, 0);
    if (a == V_EXCEPTION) return a;
    from_context f = { a, mapper, ARG(2), 0 };
    if (!iterate(rt, items, from_each, &f)) return V_EXCEPTION;
    if (!set_length(rt, a, f.index)) return V_EXCEPTION;
    return a;
  }
  value src = to_object(rt, items);
  bool ok;
  double len = length_of(rt, src, &ok);
  if (!ok) return V_EXCEPTION;
  value n = make_number(len);
  value a = custom ? construct(rt, this_value, 1, &n, this_value) : array_new(rt, 0);
  if (a == V_EXCEPTION) return a;
  from_context f = { a, mapper, ARG(2), 0 };
  for (double i = 0; i < len; i++) {
    value v = get_at(rt, src, i);
    if (v == V_EXCEPTION || !from_each(rt, v, &f)) return V_EXCEPTION;
  }
  if (!set_length(rt, a, len)) return V_EXCEPTION;
  return a;
}

// ---- Mutators.
NATIVE(array_push_native) {
  if (dense(this_value) && (as_object(this_value)->flags & O_EXTENSIBLE) &&
      !(as_object(this_value)->flags & (O_LENGTH_READONLY | O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS))) {
    object *a = as_object(this_value);
    for (int i = 0; i < argc; i++) if (!array_push(rt, a, argv[i])) return V_EXCEPTION;
    return make_number(a->length);
  }
  START();
  if (len + argc > 9007199254740991.0) return throw_error(rt, E_TYPE, "Pushing past the largest array length");
  for (int i = 0; i < argc; i++) if (!set_at(rt, o, len + i, argv[i])) return V_EXCEPTION;
  if (!set_length(rt, o, len + argc)) return V_EXCEPTION;
  return make_number(len + argc);
}

NATIVE(array_pop) {
  START();
  if (len == 0) { if (!set_length(rt, o, 0)) return V_EXCEPTION; return V_UNDEFINED; }
  value v = get_at(rt, o, len - 1);
  if (v == V_EXCEPTION || !delete_at(rt, o, len - 1) || !set_length(rt, o, len - 1)) return V_EXCEPTION;
  return v;
}

NATIVE(array_shift) {
  START();
  if (len == 0) { if (!set_length(rt, o, 0)) return V_EXCEPTION; return V_UNDEFINED; }
  object *a = as_object(o);
  if (dense(o) && !(a->flags & (O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS | O_LENGTH_READONLY)) && a->length <= a->capacity) {
    bool holes = false;
    for (uint32_t i = 0; i < a->length && !holes; i++) holes = a->elements[i] == V_EMPTY;
    if (!holes) {
      value first = a->elements[0];
      memmove(a->elements, a->elements + 1, (a->length - 1) * sizeof(value));
      a->elements[--a->length] = V_EMPTY;
      return first;
    }
  }
  value first = get_at(rt, o, 0);
  if (first == V_EXCEPTION) return first;
  for (double k = 1; k < len; k++) {
    int has = has_at(rt, o, k);
    if (has < 0) return V_EXCEPTION;
    if (has) {
      value v = get_at(rt, o, k);
      if (v == V_EXCEPTION || !set_at(rt, o, k - 1, v)) return V_EXCEPTION;
    } else if (!delete_at(rt, o, k - 1)) return V_EXCEPTION;
  }
  if (!delete_at(rt, o, len - 1) || !set_length(rt, o, len - 1)) return V_EXCEPTION;
  return first;
}

NATIVE(array_unshift) {
  START();
  if (argc) {
    object *a = as_object(o);
    if (dense(o) && !(a->flags & (O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS | O_LENGTH_READONLY)) && (a->flags & O_EXTENSIBLE) && a->length <= a->capacity) {
      if (!elements_reserve(rt, a, a->length + (uint32_t)argc)) return V_EXCEPTION;
      memmove(a->elements + argc, a->elements, a->length * sizeof(value));
      memcpy(a->elements, argv, (size_t)argc * sizeof(value));
      a->length += (uint32_t)argc;
      return make_number(a->length);
    }
    for (double k = len; k > 0; k--) {
      int has = has_at(rt, o, k - 1);
      if (has < 0) return V_EXCEPTION;
      if (has) {
        value v = get_at(rt, o, k - 1);
        if (v == V_EXCEPTION || !set_at(rt, o, k - 1 + argc, v)) return V_EXCEPTION;
      } else if (!delete_at(rt, o, k - 1 + argc)) return V_EXCEPTION;
    }
    for (int i = 0; i < argc; i++) if (!set_at(rt, o, i, argv[i])) return V_EXCEPTION;
  }
  if (!set_length(rt, o, len + argc)) return V_EXCEPTION;
  return make_number(len + argc);
}

NATIVE(array_splice) {
  START();
  bool ok;
  double start = relative(rt, ARG(0), len, 0, &ok);
  if (!ok) return V_EXCEPTION;
  double remove;
  int items = argc > 2 ? argc - 2 : 0;
  if (argc == 0) remove = 0;
  else if (argc == 1) remove = len - start;
  else {
    double d;
    if (!to_integer(rt, argv[1], &d)) return V_EXCEPTION;
    remove = d < 0 ? 0 : d > len - start ? len - start : d;
  }
  value removed = array_species_create(rt, o, remove);
  if (removed == V_EXCEPTION) return removed;
  for (double k = 0; k < remove; k++) {
    int has = has_at(rt, o, start + k);
    if (has < 0) return V_EXCEPTION;
    if (has) {
      value v = get_at(rt, o, start + k);
      if (v == V_EXCEPTION || !create_at(rt, removed, k, v)) return V_EXCEPTION;
    }
  }
  if (!set_length(rt, removed, remove)) return V_EXCEPTION;
  if (items < remove) {
    for (double k = start; k < len - remove; k++) {
      int has = has_at(rt, o, k + remove);
      if (has < 0) return V_EXCEPTION;
      if (has) {
        value v = get_at(rt, o, k + remove);
        if (v == V_EXCEPTION || !set_at(rt, o, k + items, v)) return V_EXCEPTION;
      } else if (!delete_at(rt, o, k + items)) return V_EXCEPTION;
    }
    for (double k = len; k > len - remove + items; k--) if (!delete_at(rt, o, k - 1)) return V_EXCEPTION;
  } else if (items > remove) {
    for (double k = len - remove; k > start; k--) {
      int has = has_at(rt, o, k + remove - 1);
      if (has < 0) return V_EXCEPTION;
      if (has) {
        value v = get_at(rt, o, k + remove - 1);
        if (v == V_EXCEPTION || !set_at(rt, o, k + items - 1, v)) return V_EXCEPTION;
      } else if (!delete_at(rt, o, k + items - 1)) return V_EXCEPTION;
    }
  }
  for (int i = 0; i < items; i++) if (!set_at(rt, o, start + i, argv[i + 2])) return V_EXCEPTION;
  if (!set_length(rt, o, len - remove + items)) return V_EXCEPTION;
  return removed;
}

NATIVE(array_reverse) {
  START();
  for (double lower = 0, upper = len - 1; lower < upper; lower++, upper--) {
    int has_lower = has_at(rt, o, lower), has_upper = has_lower < 0 ? -1 : has_at(rt, o, upper);
    if (has_lower < 0 || has_upper < 0) return V_EXCEPTION;
    value lv = has_lower ? get_at(rt, o, lower) : V_UNDEFINED, uv = has_upper ? get_at(rt, o, upper) : V_UNDEFINED;
    if (lv == V_EXCEPTION || uv == V_EXCEPTION) return V_EXCEPTION;
    if (has_upper) { if (!set_at(rt, o, lower, uv)) return V_EXCEPTION; }
    else if (!delete_at(rt, o, lower)) return V_EXCEPTION;
    if (has_lower) { if (!set_at(rt, o, upper, lv)) return V_EXCEPTION; }
    else if (!delete_at(rt, o, upper)) return V_EXCEPTION;
  }
  return o;
}

NATIVE(array_fill) {
  START();
  bool ok;
  double k = relative(rt, ARG(1), len, 0, &ok);
  if (!ok) return V_EXCEPTION;
  double end = relative(rt, ARG(2), len, len, &ok);
  if (!ok) return V_EXCEPTION;
  for (; k < end; k++) if (!set_at(rt, o, k, ARG(0))) return V_EXCEPTION;
  return o;
}

NATIVE(array_copy_within) {
  START();
  bool ok;
  double to = relative(rt, ARG(0), len, 0, &ok);
  if (!ok) return V_EXCEPTION;
  double from = relative(rt, ARG(1), len, 0, &ok);
  if (!ok) return V_EXCEPTION;
  double end = relative(rt, ARG(2), len, len, &ok);
  if (!ok) return V_EXCEPTION;
  double count = fmin(end - from, len - to);
  int direction = 1;
  if (from < to && to < from + count) direction = -1, from += count - 1, to += count - 1;
  for (; count > 0; count--, from += direction, to += direction) {
    int has = has_at(rt, o, from);
    if (has < 0) return V_EXCEPTION;
    if (has) {
      value v = get_at(rt, o, from);
      if (v == V_EXCEPTION || !set_at(rt, o, to, v)) return V_EXCEPTION;
    } else if (!delete_at(rt, o, to)) return V_EXCEPTION;
  }
  return o;
}

// ---- Sorting: a stable merge sort; undefined last, holes removed.
typedef struct { runtime *rt; value comparator; bool failed; cached_call *call; } sort_context;

static int compare_values(sort_context *s, value a, value b) {
  if (s->failed) return 0;
  if (a == V_UNDEFINED) return b == V_UNDEFINED ? 0 : 1;
  if (b == V_UNDEFINED) return -1;
  runtime *rt = s->rt;
  if (s->comparator != V_UNDEFINED) {
    value args[2] = { a, b };
    value r = cached_call_run(s->call, 2, args);
    if (r == V_EXCEPTION) { s->failed = true; return 0; }
    if (is_int(r)) return as_int(r) < 0 ? -1 : as_int(r) > 0;
    double d;
    if (!to_number(rt, r, &d)) { s->failed = true; return 0; }
    return d < 0 ? -1 : d > 0 ? 1 : 0;
  }
  if (is_int(a) && is_int(b) && as_int(a) >= 0 && as_int(b) >= 0 && (as_int(a) < 10) == (as_int(b) < 10) && as_int(a) < 10)
    return as_int(a) < as_int(b) ? -1 : as_int(a) > as_int(b);
  value x = is_string(a) ? a : to_string(rt, a);
  if (x == V_EXCEPTION) { s->failed = true; return 0; }
  value y = is_string(b) ? b : to_string(rt, b);
  if (y == V_EXCEPTION) { s->failed = true; return 0; }
  return str_compare(as_string(x), as_string(y));
}

static void merge_sort(sort_context *s, value *items, value *scratch, uint32_t n) {
  if (n < 2 || s->failed) return;
  if (n <= 8) {
    for (uint32_t i = 1; i < n; i++) {
      value v = items[i];
      uint32_t j = i;
      while (j > 0 && compare_values(s, items[j - 1], v) > 0) items[j] = items[j - 1], j--;
      items[j] = v;
    }
    return;
  }
  uint32_t half = n / 2;
  merge_sort(s, items, scratch, half);
  merge_sort(s, items + half, scratch, n - half);
  if (compare_values(s, items[half - 1], items[half]) <= 0) return;
  memcpy(scratch, items, n * sizeof(value));
  uint32_t i = 0, j = half, k = 0;
  while (i < half && j < n) items[k++] = compare_values(s, scratch[j], scratch[i]) < 0 ? scratch[j++] : scratch[i++];
  while (i < half) items[k++] = scratch[i++];
  while (j < n) items[k++] = scratch[j++];
}

// Sorts a list of values in place: false with an exception from the comparator.
bool sort_values(runtime *rt, value *items, uint32_t n, value comparator) {
  cached_call k;
  sort_context s = { rt, comparator, false, &k };
  value *scratch = malloc((n ? n : 1) * sizeof(value));
  root_range range;
  gc_push_roots(rt, &range, scratch, 0);
  if (comparator != V_UNDEFINED) cached_call_begin(rt, &k, comparator, V_UNDEFINED);
  merge_sort(&s, items, scratch, n);
  if (comparator != V_UNDEFINED) cached_call_end(&k);
  gc_pop_roots(rt, &range);
  free(scratch);
  return !s.failed;
}

static value collect(runtime *rt, value o, double len, uint32_t *count, bool skip_holes, root_range *range) {
  value list = array_new(rt, 0);
  object *l = as_object(list);
  for (double i = 0; i < len; i++) {
    if (skip_holes) {
      int has = has_at(rt, o, i);
      if (has < 0) return V_EXCEPTION;
      if (!has) continue;
    }
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION || !array_push(rt, l, v)) return V_EXCEPTION;
  }
  *count = l->length;
  (void)range;
  return list;
}

NATIVE(array_sort) {
  value comparator = ARG(0);
  if (comparator != V_UNDEFINED && !is_callable(comparator)) return throw_error(rt, E_TYPE, "The comparator must be a function or undefined");
  START();
  uint32_t n;
  value list = collect(rt, o, len, &n, true, NULL);
  if (list == V_EXCEPTION) return list;
  if (!sort_values(rt, as_object(list)->elements, n, comparator)) return V_EXCEPTION;
  for (uint32_t i = 0; i < n; i++) if (!set_at(rt, o, i, as_object(list)->elements[i])) return V_EXCEPTION;
  for (double i = n; i < len; i++) if (!delete_at(rt, o, i)) return V_EXCEPTION;
  return o;
}

NATIVE(array_to_sorted) {
  value comparator = ARG(0);
  if (comparator != V_UNDEFINED && !is_callable(comparator)) return throw_error(rt, E_TYPE, "The comparator must be a function or undefined");
  START();
  uint32_t n;
  value list = collect(rt, o, len, &n, false, NULL);
  if (list == V_EXCEPTION) return list;
  if (!sort_values(rt, as_object(list)->elements, n, comparator)) return V_EXCEPTION;
  return list;
}

NATIVE(array_to_reversed) {
  START();
  uint32_t n;
  value list = collect(rt, o, len, &n, false, NULL);
  if (list == V_EXCEPTION) return list;
  value *e = as_object(list)->elements;
  for (uint32_t i = 0; i < n / 2; i++) { value t = e[i]; e[i] = e[n - 1 - i]; e[n - 1 - i] = t; }
  return list;
}

NATIVE(array_with) {
  START();
  double i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0) i += len;
  if (i < 0 || i >= len) return throw_error(rt, E_RANGE, "Array index out of range");
  uint32_t n;
  value list = collect(rt, o, len, &n, false, NULL);
  if (list == V_EXCEPTION) return list;
  as_object(list)->elements[(uint32_t)i] = ARG(1);
  return list;
}

NATIVE(array_to_spliced) {
  START();
  bool ok;
  double start = relative(rt, ARG(0), len, 0, &ok);
  if (!ok) return V_EXCEPTION;
  double skip = 0;
  if (argc == 1) skip = len - start;
  else if (argc > 1) {
    double d;
    if (!to_integer(rt, argv[1], &d)) return V_EXCEPTION;
    skip = d < 0 ? 0 : d > len - start ? len - start : d;
  }
  value out = array_new(rt, 0);
  for (double i = 0; i < start; i++) {
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION || !array_push(rt, as_object(out), v)) return V_EXCEPTION;
  }
  for (int i = 2; i < argc; i++) array_push(rt, as_object(out), argv[i]);
  for (double i = start + skip; i < len; i++) {
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION || !array_push(rt, as_object(out), v)) return V_EXCEPTION;
  }
  return out;
}

// ---- Readers.
NATIVE(array_at) {
  START();
  double i;
  if (!to_integer(rt, ARG(0), &i)) return V_EXCEPTION;
  if (i < 0) i += len;
  if (i < 0 || i >= len) return V_UNDEFINED;
  return get_at(rt, o, i);
}

NATIVE(array_slice) {
  START();
  bool ok;
  double k = relative(rt, ARG(0), len, 0, &ok);
  if (!ok) return V_EXCEPTION;
  double end = relative(rt, ARG(1), len, len, &ok);
  if (!ok) return V_EXCEPTION;
  double count = end > k ? end - k : 0;
  value a = array_species_create(rt, o, count);
  if (a == V_EXCEPTION) return a;
  if (dense(o) && dense(a) && end <= as_object(o)->capacity) {
    object *src = as_object(o), *dst = as_object(a);
    bool holes = false;
    for (double i = k; i < end && !holes; i++) holes = src->elements[(uint32_t)i] == V_EMPTY;
    if (!holes) {
      if (!elements_reserve(rt, dst, (uint32_t)count)) return V_EXCEPTION;
      memcpy(dst->elements, src->elements + (uint32_t)k, (size_t)count * sizeof(value));
      dst->length = (uint32_t)count;
      return a;
    }
  }
  double n = 0;
  for (; k < end; k++, n++) {
    int has = has_at(rt, o, k);
    if (has < 0) return V_EXCEPTION;
    if (has) {
      value v = get_at(rt, o, k);
      if (v == V_EXCEPTION || !create_at(rt, a, n, v)) return V_EXCEPTION;
    }
  }
  if (!set_length(rt, a, n)) return V_EXCEPTION;
  return a;
}

static int spreadable(runtime *rt, value v) {
  if (!is_object(v)) return 0;
  value s = obj_get(rt, v, rt->symbols[S_isConcatSpreadable]);
  if (s == V_EXCEPTION) return -1;
  if (s != V_UNDEFINED) return to_boolean(s);
  bool ok;
  bool r = is_array(rt, v, &ok);
  return ok ? r : -1;
}

NATIVE(array_concat) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  value a = array_species_create(rt, o, 0);
  if (a == V_EXCEPTION) return a;
  double n = 0;
  for (int i = -1; i < argc; i++) {
    value item = i < 0 ? o : argv[i];
    int spread = spreadable(rt, item);
    if (spread < 0) return V_EXCEPTION;
    if (!spread) {
      if (!create_at(rt, a, n++, item)) return V_EXCEPTION;
      continue;
    }
    bool ok;
    double len = length_of(rt, item, &ok);
    if (!ok) return V_EXCEPTION;
    for (double k = 0; k < len; k++, n++) {
      int has = has_at(rt, item, k);
      if (has < 0) return V_EXCEPTION;
      if (!has) continue;
      value v = get_at(rt, item, k);
      if (v == V_EXCEPTION || !create_at(rt, a, n, v)) return V_EXCEPTION;
    }
  }
  if (!set_length(rt, a, n)) return V_EXCEPTION;
  return a;
}

// join, with cycles read as empty, as JavaScriptCore does.
static value join_stack[64];
static int join_depth;

value array_join(runtime *rt, value o, value separator) {
  bool ok;
  double len = length_of(rt, o, &ok);
  if (!ok) return V_EXCEPTION;
  value sep = separator == V_UNDEFINED ? str_from_ascii(rt, ",") : to_string(rt, separator);
  if (sep == V_EXCEPTION) return sep;
  for (int i = 0; i < join_depth; i++) if (join_stack[i] == o) return ATOM(rt, empty);
  if (join_depth >= 64) return throw_error(rt, E_RANGE, "Maximum call stack size exceeded.");
  join_stack[join_depth++] = o;
  builder b;
  sb_init(&b);
  value result = V_EXCEPTION;
  for (double i = 0; i < len; i++) {
    if (i > 0) sb_string(&b, as_string(sep));
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION) goto done;
    if (is_nullish(v)) continue;
    value s = is_string(v) ? v : to_string(rt, v);
    if (s == V_EXCEPTION) goto done;
    sb_string(&b, as_string(s));
  }
  result = sb_finish(rt, &b);
done:
  if (result == V_EXCEPTION) sb_free(&b);
  join_depth--;
  return result;
}

NATIVE(array_join_native) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  return array_join(rt, o, ARG(0));
}

NATIVE(array_to_string) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  value join = obj_get(rt, o, ATOM(rt, join));
  if (join == V_EXCEPTION) return join;
  if (!is_callable(join)) return object_to_string(rt, o);
  return call(rt, join, o, 0, NULL);
}

NATIVE(array_to_locale_string) {
  START();
  builder b;
  sb_init(&b);
  for (double i = 0; i < len; i++) {
    if (i > 0) sb_char(&b, ',');
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION) { sb_free(&b); return v; }
    if (is_nullish(v)) continue;
    value s = call_method(rt, v, name_key(rt, "toLocaleString"), 0, NULL);
    if (s == V_EXCEPTION || (s = to_string(rt, s)) == V_EXCEPTION) { sb_free(&b); return V_EXCEPTION; }
    sb_string(&b, as_string(s));
  }
  return sb_finish(rt, &b);
}

enum { IX_INDEX_OF, IX_LAST_INDEX_OF, IX_INCLUDES };
NATIVE(array_index_of) {
  START();
  if (len == 0) return MAGIC == IX_INCLUDES ? V_FALSE : make_int(-1);
  double from;
  if (MAGIC == IX_LAST_INDEX_OF) {
    from = len - 1;
    if (argc > 1) {
      if (!to_integer(rt, argv[1], &from)) return V_EXCEPTION;
      from = from < 0 ? len + from : fmin(from, len - 1);
    }
    for (double i = from; i >= 0; i--) {
      int has = has_at(rt, o, i);
      if (has < 0) return V_EXCEPTION;
      if (!has) continue;
      value v = get_at(rt, o, i);
      if (v == V_EXCEPTION) return v;
      if (strict_equal(v, ARG(0))) return make_number(i);
    }
    return make_int(-1);
  }
  if (!to_integer(rt, ARG(1), &from)) return V_EXCEPTION;
  if (from < 0) from = fmax(len + from, 0);
  for (double i = from; i < len; i++) {
    if (MAGIC == IX_INCLUDES) {
      value v = get_at(rt, o, i);
      if (v == V_EXCEPTION) return v;
      if (same_value_zero(v, ARG(0))) return V_TRUE;
      continue;
    }
    if (dense(o)) {
      object *a = as_object(o);
      if (i < a->capacity && a->elements[(uint32_t)i] == V_EMPTY) continue;
    }
    int has = has_at(rt, o, i);
    if (has < 0) return V_EXCEPTION;
    if (!has) continue;
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION) return v;
    if (strict_equal(v, ARG(0))) return make_number(i);
  }
  return MAGIC == IX_INCLUDES ? V_FALSE : make_int(-1);
}

// ---- Callbacks: forEach, map, filter, some, every, find and its kinds, reduce.
enum { CB_FOR_EACH, CB_MAP, CB_FILTER, CB_SOME, CB_EVERY, CB_FIND, CB_FIND_INDEX, CB_FIND_LAST, CB_FIND_LAST_INDEX };
NATIVE(array_iterate) {
  START();
  value fn_arg = ARG(0), this_arg = ARG(1);
  if (!is_callable(fn_arg)) return throw_error(rt, E_TYPE, "Array.prototype method requires that the callback be a function");
  int kind = MAGIC;
  value out = V_UNDEFINED;
  double count = 0;
  if (kind == CB_MAP) out = array_species_create(rt, o, len);
  else if (kind == CB_FILTER) out = array_species_create(rt, o, 0);
  if (out == V_EXCEPTION) return out;
  bool backwards = kind == CB_FIND_LAST || kind == CB_FIND_LAST_INDEX;
  bool finds = kind >= CB_FIND;
  for (double step = 0; step < len; step++) {
    double i = backwards ? len - 1 - step : step;
    if (!finds) {
      int has = has_at(rt, o, i);
      if (has < 0) return V_EXCEPTION;
      if (!has) continue;
    }
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION) return v;
    value args[3] = { v, make_number(i), o };
    value r = call(rt, fn_arg, this_arg, 3, args);
    if (r == V_EXCEPTION) return r;
    switch (kind) {
    case CB_MAP: if (!create_at(rt, out, i, r)) return V_EXCEPTION; break;
    case CB_FILTER: if (to_boolean(r) && !create_at(rt, out, count++, v)) return V_EXCEPTION; break;
    case CB_SOME: if (to_boolean(r)) return V_TRUE; break;
    case CB_EVERY: if (!to_boolean(r)) return V_FALSE; break;
    case CB_FIND: case CB_FIND_LAST: if (to_boolean(r)) return v; break;
    case CB_FIND_INDEX: case CB_FIND_LAST_INDEX: if (to_boolean(r)) return make_number(i); break;
    }
  }
  switch (kind) {
  case CB_MAP: case CB_FILTER: return out;
  case CB_SOME: return V_FALSE;
  case CB_EVERY: return V_TRUE;
  case CB_FIND_INDEX: case CB_FIND_LAST_INDEX: return make_int(-1);
  default: return V_UNDEFINED;
  }
}

NATIVE(array_reduce) {
  START();
  value fn_arg = ARG(0);
  if (!is_callable(fn_arg)) return throw_error(rt, E_TYPE, "Array.prototype.reduce requires that the callback be a function");
  bool right = MAGIC;
  double step = 0;
  value acc;
  if (argc > 1) acc = argv[1];
  else {
    for (;; step++) {
      if (step >= len) return throw_error(rt, E_TYPE, "reduce of empty array with no initial value");
      double i = right ? len - 1 - step : step;
      int has = has_at(rt, o, i);
      if (has < 0) return V_EXCEPTION;
      if (has) {
        acc = get_at(rt, o, i);
        if (acc == V_EXCEPTION) return acc;
        step++;
        break;
      }
    }
  }
  for (; step < len; step++) {
    double i = right ? len - 1 - step : step;
    int has = has_at(rt, o, i);
    if (has < 0) return V_EXCEPTION;
    if (!has) continue;
    value v = get_at(rt, o, i);
    if (v == V_EXCEPTION) return v;
    value args[4] = { acc, v, make_number(i), o };
    acc = call(rt, fn_arg, V_UNDEFINED, 4, args);
    if (acc == V_EXCEPTION) return acc;
  }
  return acc;
}

static bool flatten(runtime *rt, value target, double *n, value source, double len, double depth, value mapper, value this_arg) {
  for (double i = 0; i < len; i++) {
    int has = has_at(rt, source, i);
    if (has < 0) return false;
    if (!has) continue;
    value v = get_at(rt, source, i);
    if (v == V_EXCEPTION) return false;
    if (mapper != V_UNDEFINED) {
      value args[3] = { v, make_number(i), source };
      v = call(rt, mapper, this_arg, 3, args);
      if (v == V_EXCEPTION) return false;
    }
    bool ok = true;
    if (depth > 0 && is_array(rt, v, &ok)) {
      double inner = length_of(rt, v, &ok);
      if (!ok || !flatten(rt, target, n, v, inner, depth - 1, V_UNDEFINED, V_UNDEFINED)) return false;
      continue;
    }
    if (!ok) return false;
    if (!create_at(rt, target, (*n)++, v)) return false;
  }
  return true;
}

NATIVE(array_flat) {
  START();
  double depth = 1;
  if (ARG(0) != V_UNDEFINED && !to_integer(rt, ARG(0), &depth)) return V_EXCEPTION;
  value a = array_species_create(rt, o, 0);
  if (a == V_EXCEPTION) return a;
  double n = 0;
  if (!flatten(rt, a, &n, o, len, depth, V_UNDEFINED, V_UNDEFINED)) return V_EXCEPTION;
  return a;
}

NATIVE(array_flat_map) {
  START();
  if (!is_callable(ARG(0))) return throw_error(rt, E_TYPE, "Array.prototype.flatMap requires a function");
  value a = array_species_create(rt, o, 0);
  if (a == V_EXCEPTION) return a;
  double n = 0;
  if (!flatten(rt, a, &n, o, len, 1, ARG(0), ARG(1))) return V_EXCEPTION;
  return a;
}

// ---- Iterators.
static void trace_iter(runtime *rt, object *o) {
  iter_object *it = (iter_object *)o;
  gc_mark_value(rt, it->target), gc_mark_value(rt, it->extra);
}

value iter_new(runtime *rt, int proto_id, value target, int kind) {
  iter_object *it = (iter_object *)obj_alloc(rt, CL_ITERATOR, intrinsic(rt, proto_id), sizeof(iter_object));
  it->target = target, it->extra = V_UNDEFINED, it->index = 0, it->kind = kind, it->done = false, it->cursor = NULL;
  return cell_value(it);
}

value create_array_iterator(runtime *rt, value obj, int kind) { return iter_new(rt, I_ArrayIteratorPrototype, obj, kind); }
value array_iterator_values(runtime *rt) { return rt->intrinsics[I_ArrayProtoValues]; }

NATIVE(array_entries) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  return create_array_iterator(rt, o, MAGIC);
}

// One step of an array iterator: what next() returns, without its result object.
static bool array_iterator_step(runtime *rt, value self, value *out, bool *done) {
  if (!has_class(self, CL_ITERATOR)) return throw_error(rt, E_TYPE, "Array Iterator next called on an incompatible receiver"), false;
  iter_object *it = (iter_object *)as_object(self);
  *out = V_UNDEFINED, *done = true;
  if (it->done) return true;
  value o = it->target;
  uint32_t i = it->index;
  double len;
  if (dense(o)) len = as_object(o)->length;
  else {
    bool ok;
    len = length_of(rt, o, &ok);
    if (!ok) return false;
  }
  if (i >= len) {
    it->done = true, it->target = V_UNDEFINED;
    return true;
  }
  it->index = i + 1;
  *done = false;
  if (it->kind == 0) { *out = make_number(i); return true; }
  value v = get_at(rt, o, i);
  if (v == V_EXCEPTION) return false;
  if (it->kind == 1) { *out = v; return true; }
  value pair[2] = { make_number(i), v };
  *out = array_from(rt, pair, 2);
  return true;
}

NATIVE(array_iterator_next) {
  value v;
  bool done;
  if (!array_iterator_step(rt, this_value, &v, &done)) return V_EXCEPTION;
  return iterator_result(rt, v, done);
}

NATIVE(species_getter) { return this_value; }

void init_array(runtime *rt) {
  class_trace[CL_ITERATOR] = trace_iter;
  value ctor = define_class(rt, "Array", array_ctor, 1, I_ArrayPrototype, 0);
  rt->intrinsics[I_Array] = ctor;
  object *c = as_object(ctor), *p = intrinsic(rt, I_ArrayPrototype);
  define_native(rt, c, "isArray", array_is_array, 1, 0);
  define_native(rt, c, "of", array_of, 0, 0);
  define_native(rt, c, "from", array_from_native, 1, 0);
  define_getter(rt, c, rt->symbols[S_species], species_getter, 0);
  define_native(rt, p, "at", array_at, 1, 0);
  define_native(rt, p, "concat", array_concat, 1, 0);
  define_native(rt, p, "copyWithin", array_copy_within, 2, 0);
  define_native(rt, p, "fill", array_fill, 1, 0);
  define_native(rt, p, "find", array_iterate, 1, CB_FIND);
  define_native(rt, p, "findIndex", array_iterate, 1, CB_FIND_INDEX);
  define_native(rt, p, "findLast", array_iterate, 1, CB_FIND_LAST);
  define_native(rt, p, "findLastIndex", array_iterate, 1, CB_FIND_LAST_INDEX);
  define_native(rt, p, "lastIndexOf", array_index_of, 1, IX_LAST_INDEX_OF);
  define_native(rt, p, "pop", array_pop, 0, 0);
  define_native(rt, p, "push", array_push_native, 1, 0);
  define_native(rt, p, "reverse", array_reverse, 0, 0);
  define_native(rt, p, "shift", array_shift, 0, 0);
  define_native(rt, p, "unshift", array_unshift, 1, 0);
  define_native(rt, p, "slice", array_slice, 2, 0);
  define_native(rt, p, "sort", array_sort, 1, 0);
  define_native(rt, p, "splice", array_splice, 2, 0);
  define_native(rt, p, "includes", array_index_of, 1, IX_INCLUDES);
  define_native(rt, p, "indexOf", array_index_of, 1, IX_INDEX_OF);
  define_native(rt, p, "join", array_join_native, 1, 0);
  define_native(rt, p, "keys", array_entries, 0, 0);
  define_native(rt, p, "entries", array_entries, 0, 2);
  value values = define_native(rt, p, "values", array_entries, 0, 1);
  rt->intrinsics[I_ArrayProtoValues] = values;
  obj_define(rt, p, rt->symbols[S_iterator], values, P_WRITABLE | P_CONFIGURABLE);
  define_native(rt, p, "forEach", array_iterate, 1, CB_FOR_EACH);
  define_native(rt, p, "filter", array_iterate, 1, CB_FILTER);
  define_native(rt, p, "flat", array_flat, 0, 0);
  define_native(rt, p, "flatMap", array_flat_map, 1, 0);
  define_native(rt, p, "map", array_iterate, 1, CB_MAP);
  define_native(rt, p, "every", array_iterate, 1, CB_EVERY);
  define_native(rt, p, "some", array_iterate, 1, CB_SOME);
  define_native(rt, p, "reduce", array_reduce, 1, 0);
  define_native(rt, p, "reduceRight", array_reduce, 1, 1);
  define_native(rt, p, "toLocaleString", array_to_locale_string, 0, 0);
  define_native(rt, p, "toString", array_to_string, 0, 0);
  define_native(rt, p, "toReversed", array_to_reversed, 0, 0);
  define_native(rt, p, "toSorted", array_to_sorted, 1, 0);
  define_native(rt, p, "toSpliced", array_to_spliced, 2, 0);
  define_native(rt, p, "with", array_with, 2, 0);
  value unscopables = obj_new_proto(rt, NULL);
  static const char *const hidden[] = { "at", "copyWithin", "entries", "fill", "find", "findIndex", "findLast",
                                        "findLastIndex", "flat", "flatMap", "includes", "keys", "toReversed",
                                        "toSorted", "toSpliced", "values" };
  for (size_t i = 0; i < sizeof hidden / sizeof *hidden; i++) obj_define(rt, as_object(unscopables), name_key(rt, hidden[i]), V_TRUE, P_DEFAULT);
  obj_define(rt, p, rt->symbols[S_unscopables], unscopables, P_CONFIGURABLE);
  object *ip = intrinsic(rt, I_ArrayIteratorPrototype);
  ((native *)as_object(define_native(rt, ip, "next", array_iterator_next, 0, 0)))->step = array_iterator_step;
  define_tag(rt, ip, "Array Iterator");
}
