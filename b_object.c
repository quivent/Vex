// Object and Function: their constructors, statics and prototypes.
#include <math.h>
#include <stdlib.h>
#include "builtins.h"

// ---- Descriptors.
value from_descriptor(runtime *rt, value v, int flags, bool accessor, value getter, value setter) {
  value d = obj_new(rt);
  object *o = as_object(d);
  if (accessor) {
    obj_define(rt, o, ATOM(rt, get), getter, P_DEFAULT);
    obj_define(rt, o, ATOM(rt, set), setter, P_DEFAULT);
  } else {
    obj_define(rt, o, ATOM(rt, value), v, P_DEFAULT);
    obj_define(rt, o, ATOM(rt, writable), make_bool(flags & P_WRITABLE), P_DEFAULT);
  }
  obj_define(rt, o, ATOM(rt, enumerable), make_bool(flags & P_ENUMERABLE), P_DEFAULT);
  obj_define(rt, o, ATOM(rt, configurable), make_bool(flags & P_CONFIGURABLE), P_DEFAULT);
  return d;
}

static value own_descriptor(runtime *rt, object *o, key k) {
  value v;
  int flags = 0;
  int found = obj_get_own(rt, o, k, &v, &flags);
  if (found < 0) return V_EXCEPTION;
  if (!found) return V_UNDEFINED;
  if (flags & P_ACCESSOR) {
    accessor *a = (accessor *)as_cell(v);
    return from_descriptor(rt, V_UNDEFINED, flags, true, a->getter, a->setter);
  }
  return from_descriptor(rt, v, flags, false, V_UNDEFINED, V_UNDEFINED);
}

static value object_arg(runtime *rt, value v) {
  if (is_object(v)) return v;
  return to_object(rt, v);
}

// ---- Object.
NATIVE(object_ctor) {
  if (new_target != V_UNDEFINED && new_target != fn) {
    object *proto = proto_from_ctor(rt, new_target, I_ObjectPrototype);
    if (!proto) return V_EXCEPTION;
    return obj_new_proto(rt, proto);
  }
  value v = ARG(0);
  if (is_nullish(v)) return obj_new(rt);
  return to_object(rt, v);
}

enum { KV_KEYS, KV_VALUES, KV_ENTRIES };
NATIVE(object_keys) {
  value o = object_arg(rt, ARG(0));
  if (o == V_EXCEPTION) return o;
  value keys = obj_own_keys(rt, as_object(o), KEYS_STRINGS);
  if (keys == V_EXCEPTION) return keys;
  object *ks = as_object(keys);
  value out = array_new(rt, 0);
  for (uint32_t i = 0; i < ks->length; i++) {
    key k = to_key(rt, ks->elements[i]);
    value v;
    int flags = 0;
    int found = obj_get_own(rt, as_object(o), k, &v, &flags);
    if (found < 0) return V_EXCEPTION;
    if (!found || !(flags & P_ENUMERABLE)) continue;
    if (MAGIC == KV_KEYS) { array_push(rt, as_object(out), ks->elements[i]); continue; }
    v = obj_get(rt, o, k);
    if (v == V_EXCEPTION) return v;
    if (MAGIC == KV_VALUES) array_push(rt, as_object(out), v);
    else {
      value pair[2] = { ks->elements[i], v };
      array_push(rt, as_object(out), array_from(rt, pair, 2));
    }
  }
  return out;
}

NATIVE(object_assign) {
  value target = to_object(rt, ARG(0));
  if (target == V_EXCEPTION) return target;
  for (int i = 1; i < argc; i++) {
    if (is_nullish(argv[i])) continue;
    value from = to_object(rt, argv[i]);
    value keys = obj_own_keys(rt, as_object(from), KEYS_STRINGS | KEYS_SYMBOLS);
    if (keys == V_EXCEPTION) return keys;
    object *ks = as_object(keys);
    for (uint32_t j = 0; j < ks->length; j++) {
      key k = to_key(rt, ks->elements[j]);
      value v;
      int flags = 0;
      int found = obj_get_own(rt, as_object(from), k, &v, &flags);
      if (found < 0) return V_EXCEPTION;
      if (!found || !(flags & P_ENUMERABLE)) continue;
      v = obj_get(rt, from, k);
      if (v == V_EXCEPTION) return v;
      if (!obj_set(rt, target, k, v, true)) return V_EXCEPTION;
    }
  }
  return target;
}

static bool define_properties(runtime *rt, object *o, value props) {
  value from = to_object(rt, props);
  if (from == V_EXCEPTION) return false;
  value keys = obj_own_keys(rt, as_object(from), KEYS_STRINGS | KEYS_SYMBOLS);
  if (keys == V_EXCEPTION) return false;
  object *ks = as_object(keys);
  for (uint32_t i = 0; i < ks->length; i++) {
    key k = to_key(rt, ks->elements[i]);
    value v;
    int flags = 0;
    int found = obj_get_own(rt, as_object(from), k, &v, &flags);
    if (found < 0) return false;
    if (!found || !(flags & P_ENUMERABLE)) continue;
    value d = obj_get(rt, from, k);
    if (d == V_EXCEPTION) return false;
    if (!is_object(d)) { throw_error(rt, E_TYPE, "Property description must be an object"); return false; }
    if (!obj_define_own(rt, o, k, d, true)) return false;
  }
  return true;
}

NATIVE(object_create) {
  value proto = ARG(0);
  if (!is_object(proto) && proto != V_NULL) return throw_error(rt, E_TYPE, "Object prototype may only be an Object or null.");
  value o = obj_new_proto(rt, proto == V_NULL ? NULL : as_object(proto));
  if (ARG(1) != V_UNDEFINED && !define_properties(rt, as_object(o), ARG(1))) return V_EXCEPTION;
  return o;
}

NATIVE(object_define_property) {
  value o = ARG(0);
  if (!is_object(o)) return throw_error(rt, E_TYPE, "Properties can only be defined on Objects.");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  if (!is_object(ARG(2))) return throw_error(rt, E_TYPE, "Property description must be an object");
  if (!obj_define_own(rt, as_object(o), k, ARG(2), true)) return V_EXCEPTION;
  return o;
}

NATIVE(object_define_properties) {
  value o = ARG(0);
  if (!is_object(o)) return throw_error(rt, E_TYPE, "Properties can only be defined on Objects.");
  if (!define_properties(rt, as_object(o), ARG(1))) return V_EXCEPTION;
  return o;
}

NATIVE(object_get_own_property_descriptor) {
  value o = object_arg(rt, ARG(0));
  if (o == V_EXCEPTION) return o;
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  return own_descriptor(rt, as_object(o), k);
}

NATIVE(object_get_own_property_descriptors) {
  value o = object_arg(rt, ARG(0));
  if (o == V_EXCEPTION) return o;
  value keys = obj_own_keys(rt, as_object(o), KEYS_STRINGS | KEYS_SYMBOLS);
  if (keys == V_EXCEPTION) return keys;
  value out = obj_new(rt);
  object *ks = as_object(keys);
  for (uint32_t i = 0; i < ks->length; i++) {
    key k = to_key(rt, ks->elements[i]);
    value d = own_descriptor(rt, as_object(o), k);
    if (d == V_EXCEPTION) return d;
    if (d != V_UNDEFINED) obj_define(rt, as_object(out), k, d, P_DEFAULT);
  }
  return out;
}

NATIVE(object_own_names) {
  value o = object_arg(rt, ARG(0));
  if (o == V_EXCEPTION) return o;
  return obj_own_keys(rt, as_object(o), MAGIC);
}

NATIVE(object_get_prototype_of) {
  value o = object_arg(rt, ARG(0));
  if (o == V_EXCEPTION) return o;
  bool ok;
  object *p = get_proto(rt, as_object(o), &ok);
  if (!ok) return V_EXCEPTION;
  return p ? cell_value(p) : V_NULL;
}

NATIVE(object_set_prototype_of) {
  value o = ARG(0), proto = ARG(1);
  if (is_nullish(o)) return throw_error(rt, E_TYPE, "Object.setPrototypeOf called on null or undefined");
  if (!is_object(proto) && proto != V_NULL) return throw_error(rt, E_TYPE, "Object prototype may only be an Object or null.");
  if (!is_object(o)) return o;
  if (!obj_set_proto(rt, as_object(o), proto == V_NULL ? NULL : as_object(proto), true)) return V_EXCEPTION;
  return o;
}

enum { FR_FREEZE, FR_SEAL, FR_PREVENT, FR_IS_FROZEN, FR_IS_SEALED, FR_IS_EXTENSIBLE };
NATIVE(object_integrity) {
  value o = ARG(0);
  if (!is_object(o)) return MAGIC >= FR_IS_FROZEN ? make_bool(MAGIC != FR_IS_EXTENSIBLE) : o;
  object *x = as_object(o);
  switch (MAGIC) {
  case FR_FREEZE: case FR_SEAL:
    if (!obj_freeze(rt, x, MAGIC == FR_FREEZE)) return V_EXCEPTION;
    return o;
  case FR_PREVENT:
    if (x->class_id == CL_PROXY) { if (!proxy_prevent_extensions(rt, x, true)) return V_EXCEPTION; }
    else obj_prevent_extensions(rt, x);
    return o;
  case FR_IS_FROZEN: case FR_IS_SEALED: {
    int r = obj_is_frozen(rt, x, MAGIC == FR_IS_FROZEN);
    return r < 0 ? V_EXCEPTION : make_bool(r);
  }
  default: {
    int r = is_extensible(rt, x);
    return r < 0 ? V_EXCEPTION : make_bool(r);
  }
  }
}

NATIVE(object_is) { return make_bool(same_value(ARG(0), ARG(1))); }

NATIVE(object_has_own) {
  value o = to_object(rt, ARG(0));
  if (o == V_EXCEPTION) return o;
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  int r = obj_has_own(rt, as_object(o), k);
  return r < 0 ? V_EXCEPTION : make_bool(r);
}

// Iterates an iterable, calling `each` with every value; false with an exception, the iterator closed.
bool iterate(runtime *rt, value iterable, bool (*each)(runtime *rt, value v, void *context), void *context) {
  value method = obj_get_method(rt, iterable, rt->symbols[S_iterator]);
  if (method == V_EXCEPTION) return false;
  if (method == V_UNDEFINED) { throw_error(rt, E_TYPE, "Value is not iterable"); return false; }
  value it = call(rt, method, iterable, 0, NULL);
  if (it == V_EXCEPTION) return false;
  if (!is_object(it)) { throw_error(rt, E_TYPE, "Result of the Symbol.iterator method is not an object"); return false; }
  value next = obj_get(rt, it, ATOM(rt, next));
  if (next == V_EXCEPTION) return false;
  for (;;) {
    value r = call(rt, next, it, 0, NULL);
    if (r == V_EXCEPTION) return false;
    if (!is_object(r)) { throw_error(rt, E_TYPE, "Iterator result is not an object"); return false; }
    value done = obj_get(rt, r, ATOM(rt, done));
    if (done == V_EXCEPTION) return false;
    if (to_boolean(done)) return true;
    value v = obj_get(rt, r, ATOM(rt, value));
    if (v == V_EXCEPTION) return false;
    if (!each(rt, v, context)) {
      value e = take_exception(rt);
      value m = obj_get_method(rt, it, ATOM(rt, return_));
      if (m != V_EXCEPTION && m != V_UNDEFINED) call(rt, m, it, 0, NULL);
      throw_value(rt, e);
      return false;
    }
  }
}

static bool entry_into(runtime *rt, value entry, void *context) {
  if (!is_object(entry)) { throw_error(rt, E_TYPE, "Iterator value is not an entry object"); return false; }
  value k = obj_get(rt, entry, index_key(0));
  if (k == V_EXCEPTION) return false;
  value v = obj_get(rt, entry, index_key(1));
  if (v == V_EXCEPTION) return false;
  key kk;
  if (!to_property_key(rt, k, &kk)) return false;
  return obj_define(rt, as_object(*(value *)context), kk, v, P_DEFAULT);
}

NATIVE(object_from_entries) {
  if (is_nullish(ARG(0))) return throw_error(rt, E_TYPE, "Object.fromEntries requires an iterable");
  value out = obj_new(rt);
  if (!iterate(rt, ARG(0), entry_into, &out)) return V_EXCEPTION;
  return out;
}

typedef struct { value fn, out; double index; bool map; } group_context;
static bool group_into(runtime *rt, value v, void *context) {
  group_context *g = context;
  value args[2] = { v, make_number(g->index++) };
  value k = call(rt, g->fn, V_UNDEFINED, 2, args);
  if (k == V_EXCEPTION) return false;
  key kk;
  if (!to_property_key(rt, k, &kk)) return false;
  value list = obj_get(rt, g->out, kk);
  if (list == V_EXCEPTION) return false;
  if (list == V_UNDEFINED) {
    list = array_new(rt, 0);
    obj_define(rt, as_object(g->out), kk, list, P_DEFAULT);
  }
  return array_push(rt, as_object(list), v);
}

NATIVE(object_group_by) {
  if (!is_callable(ARG(1))) return throw_error(rt, E_TYPE, "Object.groupBy requires a callback");
  group_context g = { ARG(1), obj_new_proto(rt, NULL), 0, false };
  if (!iterate(rt, ARG(0), group_into, &g)) return V_EXCEPTION;
  return g.out;
}

// ---- Object.prototype.
NATIVE(proto_has_own_property) {
  key k;
  if (!to_property_key(rt, ARG(0), &k)) return V_EXCEPTION;
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  int r = obj_has_own(rt, as_object(o), k);
  return r < 0 ? V_EXCEPTION : make_bool(r);
}

NATIVE(proto_is_prototype_of) {
  if (!is_object(ARG(0))) return V_FALSE;
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  bool ok;
  for (object *p = get_proto(rt, as_object(ARG(0)), &ok); ok && p; p = get_proto(rt, p, &ok))
    if (p == as_object(o)) return V_TRUE;
  return ok ? V_FALSE : V_EXCEPTION;
}

NATIVE(proto_property_is_enumerable) {
  key k;
  if (!to_property_key(rt, ARG(0), &k)) return V_EXCEPTION;
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  value v;
  int flags = 0;
  int found = obj_get_own(rt, as_object(o), k, &v, &flags);
  if (found < 0) return V_EXCEPTION;
  return make_bool(found && (flags & P_ENUMERABLE));
}

value object_to_string(runtime *rt, value v) {
  if (v == V_UNDEFINED) return str_from_ascii(rt, "[object Undefined]");
  if (v == V_NULL) return str_from_ascii(rt, "[object Null]");
  value o = to_object(rt, v);
  if (o == V_EXCEPTION) return o;
  bool ok;
  const char *tag = "Object";
  if (is_array(rt, o, &ok)) tag = "Array";
  else if (!ok) return V_EXCEPTION;
  else if (is_callable(o)) tag = "Function";
  else switch (as_object(o)->class_id) {
    case CL_ERROR: tag = "Error"; break;
    case CL_BOOLEAN: tag = "Boolean"; break;
    case CL_NUMBER: tag = "Number"; break;
    case CL_STRING: tag = "String"; break;
    case CL_DATE: tag = "Date"; break;
    case CL_REGEXP: tag = "RegExp"; break;
    case CL_ARGUMENTS: tag = "Arguments"; break;
    }
  value t = obj_get(rt, o, rt->symbols[S_toStringTag]);
  if (t == V_EXCEPTION) return t;
  builder b;
  sb_init(&b);
  sb_ascii(&b, "[object ");
  if (is_string(t)) sb_string(&b, as_string(t));
  else sb_ascii(&b, tag);
  sb_char(&b, ']');
  return sb_finish(rt, &b);
}

NATIVE(proto_to_string) { return object_to_string(rt, this_value); }
NATIVE(proto_to_locale_string) { return call_method(rt, this_value, ATOM(rt, toString), 0, NULL); }
NATIVE(proto_value_of) { return to_object(rt, this_value); }

NATIVE(proto_get_proto) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  bool ok;
  object *p = get_proto(rt, as_object(o), &ok);
  if (!ok) return V_EXCEPTION;
  return p ? cell_value(p) : V_NULL;
}

NATIVE(proto_set_proto) {
  if (is_nullish(this_value)) return throw_error(rt, E_TYPE, "Object.prototype.__proto__ called on null or undefined");
  value proto = ARG(0);
  if ((!is_object(proto) && proto != V_NULL) || !is_object(this_value)) return V_UNDEFINED;
  if (!obj_set_proto(rt, as_object(this_value), proto == V_NULL ? NULL : as_object(proto), true)) return V_EXCEPTION;
  return V_UNDEFINED;
}

NATIVE(proto_define_accessor) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  if (!is_callable(ARG(1))) return throw_error(rt, E_TYPE, "Accessor must be a function");
  key k;
  if (!to_property_key(rt, ARG(0), &k)) return V_EXCEPTION;
  value getter = V_UNDEFINED, setter = V_UNDEFINED, old;
  int flags = 0;
  if (obj_get_own(rt, as_object(o), k, &old, &flags) == 1 && (flags & P_ACCESSOR))
    getter = ((accessor *)as_cell(old))->getter, setter = ((accessor *)as_cell(old))->setter;
  if (MAGIC) setter = ARG(1);
  else getter = ARG(1);
  obj_define_accessor(rt, as_object(o), k, getter, setter, P_ENUMERABLE | P_CONFIGURABLE);
  return V_UNDEFINED;
}

void init_object(runtime *rt) {
  object *proto = intrinsic(rt, I_ObjectPrototype);
  value ctor = define_class(rt, "Object", object_ctor, 1, I_ObjectPrototype, 0);
  rt->intrinsics[I_Object] = ctor;
  object *c = as_object(ctor);
  define_native(rt, c, "keys", object_keys, 1, KV_KEYS);
  define_native(rt, c, "values", object_keys, 1, KV_VALUES);
  define_native(rt, c, "entries", object_keys, 1, KV_ENTRIES);
  define_native(rt, c, "assign", object_assign, 2, 0);
  define_native(rt, c, "create", object_create, 2, 0);
  define_native(rt, c, "defineProperty", object_define_property, 3, 0);
  define_native(rt, c, "defineProperties", object_define_properties, 2, 0);
  define_native(rt, c, "getOwnPropertyDescriptor", object_get_own_property_descriptor, 2, 0);
  define_native(rt, c, "getOwnPropertyDescriptors", object_get_own_property_descriptors, 1, 0);
  define_native(rt, c, "getOwnPropertyNames", object_own_names, 1, KEYS_STRINGS);
  define_native(rt, c, "getOwnPropertySymbols", object_own_names, 1, KEYS_SYMBOLS);
  define_native(rt, c, "getPrototypeOf", object_get_prototype_of, 1, 0);
  define_native(rt, c, "setPrototypeOf", object_set_prototype_of, 2, 0);
  define_native(rt, c, "freeze", object_integrity, 1, FR_FREEZE);
  define_native(rt, c, "seal", object_integrity, 1, FR_SEAL);
  define_native(rt, c, "preventExtensions", object_integrity, 1, FR_PREVENT);
  define_native(rt, c, "isFrozen", object_integrity, 1, FR_IS_FROZEN);
  define_native(rt, c, "isSealed", object_integrity, 1, FR_IS_SEALED);
  define_native(rt, c, "isExtensible", object_integrity, 1, FR_IS_EXTENSIBLE);
  define_native(rt, c, "is", object_is, 2, 0);
  define_native(rt, c, "hasOwn", object_has_own, 2, 0);
  define_native(rt, c, "fromEntries", object_from_entries, 1, 0);
  define_native(rt, c, "groupBy", object_group_by, 2, 0);
  define_native(rt, proto, "hasOwnProperty", proto_has_own_property, 1, 0);
  define_native(rt, proto, "isPrototypeOf", proto_is_prototype_of, 1, 0);
  define_native(rt, proto, "propertyIsEnumerable", proto_property_is_enumerable, 1, 0);
  define_native(rt, proto, "toString", proto_to_string, 0, 0);
  define_native(rt, proto, "toLocaleString", proto_to_locale_string, 0, 0);
  define_native(rt, proto, "valueOf", proto_value_of, 0, 0);
  define_native(rt, proto, "__defineGetter__", proto_define_accessor, 2, 0);
  define_native(rt, proto, "__defineSetter__", proto_define_accessor, 2, 1);
  value getter = native_new(rt, proto_get_proto, "get __proto__", 0, 0);
  value setter = native_new(rt, proto_set_proto, "set __proto__", 1, 0);
  obj_define_accessor(rt, proto, ATOM(rt, proto), getter, setter, P_CONFIGURABLE);
}

// ---- Function.
NATIVE(function_ctor) {
  builder params;
  sb_init(&params);
  for (int i = 0; i + 1 < argc; i++) {
    if (i) sb_char(&params, ',');
    value s = to_string(rt, argv[i]);
    if (s == V_EXCEPTION) { sb_free(&params); return s; }
    sb_string(&params, as_string(s));
  }
  value p = sb_finish(rt, &params);
  value body = argc ? to_string(rt, argv[argc - 1]) : ATOM(rt, empty);
  if (body == V_EXCEPTION) return body;
  size_t pn, bn;
  char *pt = str_to_utf8(as_string(p), &pn), *bt = str_to_utf8(as_string(body), &bn);
  value r = compile_function(rt, pt, pn, bt, bn, V_UNDEFINED, MAGIC);
  free(pt), free(bt);
  return r;
}

NATIVE(function_call) {
  if (!is_callable(this_value)) return throw_error(rt, E_TYPE, "Function.prototype.call called on a non-function");
  return call(rt, this_value, ARG(0), argc > 1 ? argc - 1 : 0, argv + 1);
}

// The values of an array-like, for apply and Reflect.
value *list_from_array_like(runtime *rt, value v, uint32_t *count, root_range *range) {
  *count = 0;
  if (is_nullish(v)) return NULL;
  if (!is_object(v)) { throw_error(rt, E_TYPE, "Argument list must be an object"); return (value *)-1; }
  bool ok;
  double n = length_of(rt, v, &ok);
  if (!ok) return (value *)-1;
  if (n > 1e7) { throw_error(rt, E_RANGE, "Too many arguments"); return (value *)-1; }
  value *list = calloc((size_t)n + 1, sizeof(value));
  gc_push_roots(rt, range, list, (size_t)n);
  object *o = as_object(v);
  for (uint32_t i = 0; i < (uint32_t)n; i++) {
    if ((o->class_id == CL_ARRAY || o->class_id == CL_ARGUMENTS) && !(o->flags & O_SPARSE) && i < o->capacity && o->elements[i] != V_EMPTY)
      list[i] = o->elements[i];
    else if ((list[i] = obj_get(rt, v, index_key(i))) == V_EXCEPTION) {
      gc_pop_roots(rt, range);
      free(list);
      return (value *)-1;
    }
  }
  *count = (uint32_t)n;
  return list;
}

NATIVE(function_apply) {
  if (!is_callable(this_value)) return throw_error(rt, E_TYPE, "Function.prototype.apply was called on a non-function");
  uint32_t n;
  root_range range;
  value *list = list_from_array_like(rt, ARG(1), &n, &range);
  if (list == (value *)-1) return V_EXCEPTION;
  value r = call(rt, this_value, ARG(0), (int)n, list);
  if (list) gc_pop_roots(rt, &range), free(list);
  return r;
}

NATIVE(function_bind) {
  if (!is_callable(this_value)) return throw_error(rt, E_TYPE, "Function.prototype.bind called on a non-function");
  uint32_t n = argc > 1 ? (uint32_t)argc - 1 : 0;
  object *target = as_object(this_value);
  bool ok;
  object *proto = get_proto(rt, target, &ok);
  if (!ok) return V_EXCEPTION;
  bound *b = (bound *)obj_alloc(rt, CL_BOUND, proto, sizeof(bound) + n * sizeof(value));
  b->target = this_value, b->this_value = ARG(0), b->argc = n;
  if (n) memcpy(b->argv, argv + 1, n * sizeof(value));
  b->o.flags |= O_CALLABLE | (target->flags & O_CONSTRUCTOR);
  double length = 0;
  int has = obj_has_own(rt, target, ATOM(rt, length));
  if (has < 0) return V_EXCEPTION;
  if (has) {
    value l = obj_get(rt, this_value, ATOM(rt, length));
    if (l == V_EXCEPTION) return l;
    if (is_number(l)) {
      double d = as_double(l);
      if (d == INFINITY) length = d;
      else if (d == d && d != -INFINITY) {
        d = d < 0 ? -floor(-d) : floor(d);
        length = d - n > 0 ? d - n : 0;
      }
    }
  }
  set_function_length(rt, &b->o, length);
  value name = obj_get(rt, this_value, ATOM(rt, name));
  if (name == V_EXCEPTION) return name;
  builder s;
  sb_init(&s);
  sb_ascii(&s, "bound ");
  if (is_string(name)) sb_string(&s, as_string(name));
  obj_define(rt, &b->o, ATOM(rt, name), sb_finish(rt, &s), P_CONFIGURABLE);
  return cell_value(b);
}

NATIVE(function_to_string) {
  if (!is_callable(this_value)) return throw_error(rt, E_TYPE, "Function.prototype.toString requires that 'this' be a Function");
  object *o = as_object(this_value);
  if (o->class_id == CL_FUNCTION) {
    code *c = ((function *)o)->code;
    if (c->source && c->source_end > c->source_start) return str_from_utf8(rt, c->source->bytes + c->source_start, c->source_end - c->source_start);
  }
  value name = obj_get(rt, this_value, ATOM(rt, name));
  if (name == V_EXCEPTION) return name;
  builder b;
  sb_init(&b);
  sb_ascii(&b, "function ");
  if (is_string(name)) sb_string(&b, as_string(name));
  sb_ascii(&b, "() {\n    [native code]\n}");
  return sb_finish(rt, &b);
}

NATIVE(function_has_instance) {
  bool result;
  if (!ordinary_has_instance(rt, this_value, ARG(0), &result)) return V_EXCEPTION;
  return make_bool(result);
}

NATIVE(throw_type_error) { return throw_error(rt, E_TYPE, "'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them"); }

void init_function(runtime *rt) {
  object *proto = intrinsic(rt, I_FunctionPrototype);
  obj_define(rt, proto, ATOM(rt, length), make_int(0), P_CONFIGURABLE);
  obj_define(rt, proto, ATOM(rt, name), ATOM(rt, empty), P_CONFIGURABLE);
  value ctor = define_class(rt, "Function", function_ctor, 1, I_FunctionPrototype, 0);
  rt->intrinsics[I_Function] = ctor;
  define_native(rt, proto, "call", function_call, 1, 0);
  define_native(rt, proto, "apply", function_apply, 2, 0);
  define_native(rt, proto, "bind", function_bind, 1, 0);
  define_native(rt, proto, "toString", function_to_string, 0, 0);
  value has_instance = native_new(rt, function_has_instance, "[Symbol.hasInstance]", 1, 0);
  obj_define(rt, proto, rt->symbols[S_hasInstance], has_instance, 0);
  value thrower = native_new(rt, throw_type_error, "", 0, 0);
  obj_prevent_extensions(rt, as_object(thrower));
  rt->intrinsics[I_ThrowTypeError] = thrower;
  obj_define_accessor(rt, proto, ATOM(rt, caller), thrower, thrower, P_CONFIGURABLE);
  obj_define_accessor(rt, proto, ATOM(rt, arguments), thrower, thrower, P_CONFIGURABLE);
  // The constructors of async and generator functions: not globals, reached through their prototypes.
  static const struct { const char *name; int proto; int kind; } kinds[] = {
    { "AsyncFunction", I_AsyncFunctionPrototype, 1 },
    { "GeneratorFunction", I_GeneratorFunctionPrototype, 2 },
    { "AsyncGeneratorFunction", I_AsyncGeneratorFunctionPrototype, 3 },
  };
  value function_ctor_value = ctor;
  for (int i = 0; i < 3; i++) {
    value k = native_new_ctor(rt, function_ctor, kinds[i].name, 1, kinds[i].kind, as_object(function_ctor_value));
    object *p = intrinsic(rt, kinds[i].proto);
    obj_define(rt, as_object(k), ATOM(rt, prototype), cell_value(p), 0);
    obj_define(rt, p, ATOM(rt, constructor), k, P_CONFIGURABLE);
    define_tag(rt, p, kinds[i].name);
  }
  object *gfp = intrinsic(rt, I_GeneratorFunctionPrototype), *agfp = intrinsic(rt, I_AsyncGeneratorFunctionPrototype);
  obj_define(rt, gfp, ATOM(rt, prototype), rt->intrinsics[I_GeneratorPrototype], P_CONFIGURABLE);
  obj_define(rt, intrinsic(rt, I_GeneratorPrototype), ATOM(rt, constructor), cell_value(gfp), P_CONFIGURABLE);
  define_tag(rt, intrinsic(rt, I_GeneratorPrototype), "Generator");
  obj_define(rt, agfp, ATOM(rt, prototype), rt->intrinsics[I_AsyncGeneratorPrototype], P_CONFIGURABLE);
  obj_define(rt, intrinsic(rt, I_AsyncGeneratorPrototype), ATOM(rt, constructor), cell_value(agfp), P_CONFIGURABLE);
  define_tag(rt, intrinsic(rt, I_AsyncGeneratorPrototype), "AsyncGenerator");
}
