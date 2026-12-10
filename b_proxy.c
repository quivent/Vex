// Proxy and Reflect.
#include <stdlib.h>
#include "builtins.h"

// An array-like as an engine array.
static value list_array(runtime *rt, value v) {
  uint32_t n;
  root_range range;
  value *list = list_from_array_like(rt, v, &n, &range);
  if (list == (value *)-1) return V_EXCEPTION;
  value a = array_from(rt, list, n);
  if (list) gc_pop_roots(rt, &range), free(list);
  return a;
}

static bool live(runtime *rt, object *p, value *target, value *handler) {
  proxy_object *x = (proxy_object *)p;
  if (x->handler == V_NULL) { throw_error(rt, E_TYPE, "Proxy has already been revoked. No more operations are allowed to be performed on it"); return false; }
  *target = x->target, *handler = x->handler;
  return true;
}

// The trap, V_UNDEFINED when the handler has none, V_EXCEPTION on error.
static value trap(runtime *rt, value handler, const char *name) {
  value t = obj_get(rt, handler, name_key(rt, name));
  if (t == V_EXCEPTION || is_nullish(t)) return t == V_EXCEPTION ? t : V_UNDEFINED;
  if (!is_callable(t)) return throw_error(rt, E_TYPE, "'%s' on proxy: trap is not a function", name);
  return t;
}

#define PROLOGUE(name)                                                                                              \
  value target, handler;                                                                                            \
  if (!live(rt, p, &target, &handler)) return FAILED;                                                               \
  value t = trap(rt, handler, name);                                                                                \
  if (t == V_EXCEPTION) return FAILED;

// Reads a descriptor object into a value and flags; accessor descriptors make an accessor cell. Fields not present
// are left as defaults, as complete_descriptor would.
static bool read_descriptor(runtime *rt, value d, value *v, int *flags, int *present) {
  if (!is_object(d)) { throw_error(rt, E_TYPE, "Property description must be an object"); return false; }
  static const int names[6] = { A_enumerable, A_configurable, A_value, A_writable, A_get, A_set };
  value field[6];
  *present = 0;
  for (int i = 0; i < 6; i++) {
    key name = cell_value(rt->atoms[names[i]]);
    int has = obj_has(rt, as_object(d), name);
    if (has < 0) return false;
    field[i] = V_UNDEFINED;
    if (has) {
      *present |= 1 << i;
      if ((field[i] = obj_get(rt, d, name)) == V_EXCEPTION) return false;
    }
  }
  *flags = (to_boolean(field[0]) ? P_ENUMERABLE : 0) | (to_boolean(field[1]) ? P_CONFIGURABLE : 0);
  if (*present & (16 | 32)) {
    if (*present & (4 | 8)) { throw_error(rt, E_TYPE, "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute"); return false; }
    accessor *a = gc_alloc(rt, C_ACCESSOR, sizeof(accessor));
    a->getter = field[4], a->setter = field[5];
    *flags |= P_ACCESSOR;
    *v = cell_value(a);
  } else {
    if (to_boolean(field[3])) *flags |= P_WRITABLE;
    *v = field[2];
  }
  return true;
}

// ---- The internal methods.
#define FAILED (-1)
int proxy_get_own(runtime *rt, object *p, key k, value *v, int *flags) {
  PROLOGUE("getOwnPropertyDescriptor");
  if (t == V_UNDEFINED) return obj_get_own(rt, as_object(target), k, v, flags);
  value args[2] = { target, key_to_value(rt, k) };
  value d = call(rt, t, handler, 2, args);
  if (d == V_EXCEPTION) return -1;
  value tv;
  int tflags;
  int has = obj_get_own(rt, as_object(target), k, &tv, &tflags);
  if (has < 0) return -1;
  if (d == V_UNDEFINED) {
    if (has && !(tflags & P_CONFIGURABLE)) { throw_error(rt, E_TYPE, "'getOwnPropertyDescriptor' on proxy: trap returned undefined for a non-configurable property"); return -1; }
    if (has) {
      int ext = is_extensible(rt, as_object(target));
      if (ext < 0) return -1;
      if (!ext) { throw_error(rt, E_TYPE, "'getOwnPropertyDescriptor' on proxy: trap returned undefined for a property of a non-extensible target"); return -1; }
    }
    return 0;
  }
  if (!is_object(d)) { throw_error(rt, E_TYPE, "'getOwnPropertyDescriptor' on proxy: trap returned neither object nor undefined"); return -1; }
  int present;
  if (!read_descriptor(rt, d, v, flags, &present)) return -1;
  if (!(*flags & P_CONFIGURABLE) && (!has || (tflags & P_CONFIGURABLE))) {
    throw_error(rt, E_TYPE, "'getOwnPropertyDescriptor' on proxy: trap reported non-configurability for a configurable or absent property");
    return -1;
  }
  return 1;
}
#undef FAILED

#define FAILED V_EXCEPTION
value proxy_get(runtime *rt, object *p, key k, value receiver) {
  PROLOGUE("get");
  if (t == V_UNDEFINED) return obj_get_with(rt, as_object(target), k, receiver);
  value args[3] = { target, key_to_value(rt, k), receiver };
  value v = call(rt, t, handler, 3, args);
  if (v == V_EXCEPTION) return v;
  value tv;
  int flags;
  int has = obj_get_own(rt, as_object(target), k, &tv, &flags);
  if (has < 0) return V_EXCEPTION;
  if (has && !(flags & P_CONFIGURABLE)) {
    if (!(flags & P_ACCESSOR) && !(flags & P_WRITABLE) && !same_value(v, tv))
      return throw_error(rt, E_TYPE, "'get' on proxy: property is a read-only and non-configurable data property on the proxy target but the proxy did not return its actual value");
    if ((flags & P_ACCESSOR) && ((accessor *)as_cell(tv))->getter == V_UNDEFINED && v != V_UNDEFINED)
      return throw_error(rt, E_TYPE, "'get' on proxy: property is a non-configurable accessor property on the proxy target and does not have a getter function, but the trap did not return 'undefined'");
  }
  return v;
}
#undef FAILED

#define FAILED false
bool proxy_set(runtime *rt, object *p, key k, value v, value receiver, bool *ok) {
  *ok = false;
  PROLOGUE("set");
  if (t == V_UNDEFINED) return obj_set_with(rt, as_object(target), k, v, receiver, false, ok);
  value args[4] = { target, key_to_value(rt, k), v, receiver };
  value r = call(rt, t, handler, 4, args);
  if (r == V_EXCEPTION) return false;
  if (!to_boolean(r)) return false;
  value tv;
  int flags;
  int has = obj_get_own(rt, as_object(target), k, &tv, &flags);
  if (has < 0) return false;
  if (has && !(flags & P_CONFIGURABLE)) {
    if (!(flags & P_ACCESSOR) && !(flags & P_WRITABLE) && !same_value(v, tv)) {
      throw_error(rt, E_TYPE, "'set' on proxy: trap returned truish for property which exists in the proxy target as a non-configurable and non-writable data property with a different value");
      return false;
    }
    if ((flags & P_ACCESSOR) && ((accessor *)as_cell(tv))->setter == V_UNDEFINED) {
      throw_error(rt, E_TYPE, "'set' on proxy: trap returned truish for property which exists in the proxy target as a non-configurable and non-writable accessor property without a setter");
      return false;
    }
  }
  *ok = true;
  return true;
}

bool proxy_define(runtime *rt, object *p, key k, value descriptor, bool should_throw) {
  PROLOGUE("defineProperty");
  if (t == V_UNDEFINED) return obj_define_own(rt, as_object(target), k, descriptor, should_throw);
  value args[3] = { target, key_to_value(rt, k), descriptor };
  value r = call(rt, t, handler, 3, args);
  if (r == V_EXCEPTION) return false;
  if (!to_boolean(r)) {
    if (should_throw) throw_error(rt, E_TYPE, "'defineProperty' on proxy: trap returned falsish");
    return false;
  }
  value tv;
  int flags;
  int has = obj_get_own(rt, as_object(target), k, &tv, &flags);
  if (has < 0) return false;
  value configurable = is_object(descriptor) ? obj_get(rt, descriptor, ATOM(rt, configurable)) : V_UNDEFINED;
  if (configurable == V_EXCEPTION) return false;
  bool setting_nonconfigurable = configurable != V_UNDEFINED && !to_boolean(configurable);
  if (!has) {
    int ext = is_extensible(rt, as_object(target));
    if (ext < 0) return false;
    if (!ext) { throw_error(rt, E_TYPE, "'defineProperty' on proxy: trap returned truish for adding property to the non-extensible proxy target"); return false; }
    if (setting_nonconfigurable) { throw_error(rt, E_TYPE, "'defineProperty' on proxy: trap returned truish for defining non-configurable property which is either non-existent or configurable in the proxy target"); return false; }
  } else if (setting_nonconfigurable && (flags & P_CONFIGURABLE)) {
    throw_error(rt, E_TYPE, "'defineProperty' on proxy: trap returned truish for defining non-configurable property which is either non-existent or configurable in the proxy target");
    return false;
  }
  return true;
}
#undef FAILED

#define FAILED (-1)
int proxy_has(runtime *rt, object *p, key k) {
  PROLOGUE("has");
  if (t == V_UNDEFINED) return obj_has(rt, as_object(target), k);
  value args[2] = { target, key_to_value(rt, k) };
  value r = call(rt, t, handler, 2, args);
  if (r == V_EXCEPTION) return -1;
  if (to_boolean(r)) return 1;
  value tv;
  int flags;
  int has = obj_get_own(rt, as_object(target), k, &tv, &flags);
  if (has < 0) return -1;
  if (has) {
    if (!(flags & P_CONFIGURABLE)) { throw_error(rt, E_TYPE, "'has' on proxy: trap returned falsish for property which exists in the proxy target as non-configurable"); return -1; }
    int ext = is_extensible(rt, as_object(target));
    if (ext < 0) return -1;
    if (!ext) { throw_error(rt, E_TYPE, "'has' on proxy: trap returned falsish for property but the proxy target is not extensible"); return -1; }
  }
  return 0;
}

int proxy_delete(runtime *rt, object *p, key k) {
  PROLOGUE("deleteProperty");
  if (t == V_UNDEFINED) return obj_delete(rt, as_object(target), k, false);
  value args[2] = { target, key_to_value(rt, k) };
  value r = call(rt, t, handler, 2, args);
  if (r == V_EXCEPTION) return -1;
  if (!to_boolean(r)) return 0;
  value tv;
  int flags;
  int has = obj_get_own(rt, as_object(target), k, &tv, &flags);
  if (has < 0) return -1;
  if (has && !(flags & P_CONFIGURABLE)) { throw_error(rt, E_TYPE, "'deleteProperty' on proxy: trap returned truish for property which is non-configurable in the proxy target"); return -1; }
  if (has) {
    int ext = is_extensible(rt, as_object(target));
    if (ext < 0) return -1;
    if (!ext) { throw_error(rt, E_TYPE, "'deleteProperty' on proxy: trap returned truish for property but the proxy target is non-extensible"); return -1; }
  }
  return 1;
}

int proxy_is_extensible(runtime *rt, object *p) {
  PROLOGUE("isExtensible");
  if (t == V_UNDEFINED) return is_extensible(rt, as_object(target));
  value r = call(rt, t, handler, 1, &target);
  if (r == V_EXCEPTION) return -1;
  int ext = is_extensible(rt, as_object(target));
  if (ext < 0) return -1;
  if (to_boolean(r) != (bool)ext) { throw_error(rt, E_TYPE, "'isExtensible' on proxy: trap result does not reflect extensibility of proxy target (which is '%s')", ext ? "true" : "false"); return -1; }
  return ext;
}
#undef FAILED

#define FAILED false
bool proxy_prevent_extensions(runtime *rt, object *p, bool should_throw) {
  PROLOGUE("preventExtensions");
  if (t == V_UNDEFINED) return obj_prevent_extensions(rt, as_object(target));
  value r = call(rt, t, handler, 1, &target);
  if (r == V_EXCEPTION) return false;
  if (to_boolean(r)) {
    int ext = is_extensible(rt, as_object(target));
    if (ext < 0) return false;
    if (ext) { throw_error(rt, E_TYPE, "'preventExtensions' on proxy: trap returned truish but the proxy target is extensible"); return false; }
    return true;
  }
  if (should_throw) throw_error(rt, E_TYPE, "'preventExtensions' on proxy: trap returned falsish");
  return false;
}

bool proxy_set_proto(runtime *rt, object *p, object *proto, bool should_throw) {
  PROLOGUE("setPrototypeOf");
  if (t == V_UNDEFINED) return obj_set_proto(rt, as_object(target), proto, should_throw);
  value args[2] = { target, proto ? cell_value(proto) : V_NULL };
  value r = call(rt, t, handler, 2, args);
  if (r == V_EXCEPTION) return false;
  if (!to_boolean(r)) {
    if (should_throw) throw_error(rt, E_TYPE, "'setPrototypeOf' on proxy: trap returned falsish");
    return false;
  }
  int ext = is_extensible(rt, as_object(target));
  if (ext < 0) return false;
  if (!ext) {
    bool ok;
    object *tp = get_proto(rt, as_object(target), &ok);
    if (!ok) return false;
    if (tp != proto) { throw_error(rt, E_TYPE, "'setPrototypeOf' on proxy: trap returned truish for setting a new prototype on the non-extensible proxy target"); return false; }
  }
  return true;
}
#undef FAILED

object *proxy_get_proto(runtime *rt, object *p, bool *ok) {
  *ok = false;
  value target, handler;
  if (!live(rt, p, &target, &handler)) return NULL;
  value t = trap(rt, handler, "getPrototypeOf");
  if (t == V_EXCEPTION) return NULL;
  if (t == V_UNDEFINED) return get_proto(rt, as_object(target), ok);
  value r = call(rt, t, handler, 1, &target);
  if (r == V_EXCEPTION) return NULL;
  if (r != V_NULL && !is_object(r)) { throw_error(rt, E_TYPE, "'getPrototypeOf' on proxy: trap returned neither object nor null"); return NULL; }
  object *proto = r == V_NULL ? NULL : as_object(r);
  int ext = is_extensible(rt, as_object(target));
  if (ext < 0) return NULL;
  if (!ext) {
    bool tok;
    object *tp = get_proto(rt, as_object(target), &tok);
    if (!tok) return NULL;
    if (tp != proto) { throw_error(rt, E_TYPE, "'getPrototypeOf' on proxy: proxy target is non-extensible but the trap did not return its actual prototype"); return NULL; }
  }
  *ok = true;
  return proto;
}

#define FAILED V_EXCEPTION
value proxy_own_keys(runtime *rt, object *p) {
  PROLOGUE("ownKeys");
  if (t == V_UNDEFINED) return obj_own_keys(rt, as_object(target), KEYS_STRINGS | KEYS_SYMBOLS);
  value r = call(rt, t, handler, 1, &target);
  if (r == V_EXCEPTION) return r;
  if (!is_object(r)) return throw_error(rt, E_TYPE, "CreateListFromArrayLike called on non-object");
  value list = list_array(rt, r);
  if (list == V_EXCEPTION) return list;
  object *l = as_object(list);
  value seen = obj_new_proto(rt, NULL);
  for (uint32_t i = 0; i < l->length; i++) {
    value k = l->elements[i];
    if (!is_string(k) && !is_symbol(k)) return throw_error(rt, E_TYPE, "%s is not a valid property name", "Proxy [[OwnPropertyKeys]] result element");
    key kk = is_symbol(k) ? k : key_from_string(rt, k);
    if (obj_has_own(rt, as_object(seen), kk) == 1) return throw_error(rt, E_TYPE, "Proxy handler's ownKeys trap result must not contain any duplicate names");
    obj_define(rt, as_object(seen), kk, V_TRUE, P_DEFAULT);
  }
  int ext = is_extensible(rt, as_object(target));
  if (ext < 0) return V_EXCEPTION;
  value tkeys = obj_own_keys(rt, as_object(target), KEYS_STRINGS | KEYS_SYMBOLS);
  if (tkeys == V_EXCEPTION) return tkeys;
  object *tk = as_object(tkeys);
  for (uint32_t i = 0; i < tk->length; i++) {
    value k = tk->elements[i];
    key kk = is_symbol(k) ? k : key_from_string(rt, k);
    value tv;
    int flags;
    int has = obj_get_own(rt, as_object(target), kk, &tv, &flags);
    if (has < 0) return V_EXCEPTION;
    bool required = !ext || (has && !(flags & P_CONFIGURABLE));
    if (required && obj_has_own(rt, as_object(seen), kk) != 1)
      return throw_error(rt, E_TYPE, "Proxy handler's ownKeys trap result must contain all of the target's non-configurable keys");
  }
  if (!ext && l->length != tk->length) return throw_error(rt, E_TYPE, "Proxy handler's ownKeys trap result must contain all and only the keys of a non-extensible target");
  return list;
}

value proxy_call(runtime *rt, object *p, value this_value, int argc, value *argv) {
  PROLOGUE("apply");
  if (t == V_UNDEFINED) return call(rt, target, this_value, argc, argv);
  value args[3] = { target, this_value, array_from(rt, argv, (uint32_t)argc) };
  return call(rt, t, handler, 3, args);
}

value proxy_construct(runtime *rt, object *p, int argc, value *argv, value new_target) {
  PROLOGUE("construct");
  if (t == V_UNDEFINED) return construct(rt, target, argc, argv, new_target);
  value args[3] = { target, array_from(rt, argv, (uint32_t)argc), new_target };
  value r = call(rt, t, handler, 3, args);
  if (r == V_EXCEPTION) return r;
  if (!is_object(r)) return throw_error(rt, E_TYPE, "'construct' on proxy: trap returned non-object");
  return r;
}
#undef FAILED

// ---- The Proxy constructor.
static void trace_proxy(runtime *rt, object *o) {
  proxy_object *x = (proxy_object *)o;
  gc_mark_value(rt, x->target), gc_mark_value(rt, x->handler);
}

static value proxy_create(runtime *rt, value target, value handler) {
  if (!is_object(target)) return throw_error(rt, E_TYPE, "A Proxy's 'target' should be an Object");
  if (!is_object(handler)) return throw_error(rt, E_TYPE, "A Proxy's 'handler' should be an Object");
  proxy_object *x = (proxy_object *)obj_alloc(rt, CL_PROXY, NULL, sizeof(proxy_object));
  x->target = target, x->handler = handler;
  x->o.flags = (uint16_t)(as_object(target)->flags & (O_CALLABLE | O_CONSTRUCTOR)) | O_EXTENSIBLE;
  return cell_value(x);
}

NATIVE(proxy_ctor) {
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "calling Proxy constructor without new is invalid");
  return proxy_create(rt, ARG(0), ARG(1));
}

NATIVE(proxy_revoke) {
  native *n = (native *)as_object(fn);
  value px = n->data[0];
  if (px == V_NULL) return V_UNDEFINED;
  n->data[0] = V_NULL;
  proxy_object *x = (proxy_object *)as_object(px);
  x->target = V_NULL, x->handler = V_NULL;
  return V_UNDEFINED;
}

NATIVE(proxy_revocable) {
  value px = proxy_create(rt, ARG(0), ARG(1));
  if (px == V_EXCEPTION) return px;
  value revoke = native_new(rt, proxy_revoke, "", 0, 0);
  ((native *)as_object(revoke))->data[0] = px;
  value o = obj_new(rt);
  obj_define(rt, as_object(o), name_key(rt, "proxy"), px, P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "revoke"), revoke, P_DEFAULT);
  return o;
}

// ---- Reflect.
static object *target_of(runtime *rt, value v, const char *method) {
  if (!is_object(v)) { throw_error(rt, E_TYPE, "Reflect.%s requires the first argument be an object", method); return NULL; }
  return as_object(v);
}

#define TARGET(name) object *o = target_of(rt, ARG(0), name); if (!o) return V_EXCEPTION;

NATIVE(reflect_apply) {
  if (!is_callable(ARG(0))) return throw_error(rt, E_TYPE, "Reflect.apply requires the first argument be a function");
  if (!is_object(ARG(2))) return throw_error(rt, E_TYPE, "Reflect.apply requires the third argument be an object");
  value list = list_array(rt, ARG(2));
  if (list == V_EXCEPTION) return list;
  object *l = as_object(list);
  return call(rt, ARG(0), ARG(1), (int)l->length, l->elements);
}

NATIVE(reflect_construct) {
  if (!is_constructor(ARG(0))) return throw_error(rt, E_TYPE, "Reflect.construct requires the first argument be a constructor");
  value nt = argc > 2 ? argv[2] : ARG(0);
  if (!is_constructor(nt)) return throw_error(rt, E_TYPE, "Reflect.construct requires the third argument be a constructor if present");
  if (!is_object(ARG(1))) return throw_error(rt, E_TYPE, "Reflect.construct requires the second argument be an object");
  value list = list_array(rt, ARG(1));
  if (list == V_EXCEPTION) return list;
  object *l = as_object(list);
  return construct(rt, ARG(0), (int)l->length, l->elements, nt);
}

NATIVE(reflect_define_property) {
  TARGET("defineProperty");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  bool r = obj_define_own(rt, o, k, ARG(2), false);
  if (!r && rt->has_exception) return V_EXCEPTION;
  return make_bool(r);
}

NATIVE(reflect_delete_property) {
  TARGET("deleteProperty");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  int r = obj_delete(rt, o, k, false);
  return r < 0 ? V_EXCEPTION : make_bool(r);
}

NATIVE(reflect_get) {
  TARGET("get");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  return obj_get_with(rt, o, k, argc > 2 ? argv[2] : ARG(0));
}

NATIVE(reflect_get_own_property_descriptor) {
  TARGET("getOwnPropertyDescriptor");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  value v;
  int flags;
  int found = obj_get_own(rt, o, k, &v, &flags);
  if (found <= 0) return found < 0 ? V_EXCEPTION : V_UNDEFINED;
  if (flags & P_ACCESSOR) {
    accessor *a = (accessor *)as_cell(v);
    return from_descriptor(rt, V_UNDEFINED, flags, true, a->getter, a->setter);
  }
  return from_descriptor(rt, v, flags, false, V_UNDEFINED, V_UNDEFINED);
}

NATIVE(reflect_get_prototype_of) {
  TARGET("getPrototypeOf");
  bool ok;
  object *p = get_proto(rt, o, &ok);
  if (!ok) return V_EXCEPTION;
  return p ? cell_value(p) : V_NULL;
}

NATIVE(reflect_has) {
  TARGET("has");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  int r = obj_has(rt, o, k);
  return r < 0 ? V_EXCEPTION : make_bool(r);
}

NATIVE(reflect_is_extensible) {
  TARGET("isExtensible");
  int r = is_extensible(rt, o);
  return r < 0 ? V_EXCEPTION : make_bool(r);
}

NATIVE(reflect_own_keys) {
  TARGET("ownKeys");
  return obj_own_keys(rt, o, KEYS_STRINGS | KEYS_SYMBOLS);
}

NATIVE(reflect_prevent_extensions) {
  TARGET("preventExtensions");
  if (o->class_id == CL_PROXY) {
    bool r = proxy_prevent_extensions(rt, o, false);
    if (!r && rt->has_exception) return V_EXCEPTION;
    return make_bool(r);
  }
  return make_bool(obj_prevent_extensions(rt, o));
}

NATIVE(reflect_set) {
  TARGET("set");
  key k;
  if (!to_property_key(rt, ARG(1), &k)) return V_EXCEPTION;
  bool ok;
  bool r = obj_set_with(rt, o, k, ARG(2), argc > 3 ? argv[3] : ARG(0), false, &ok);
  if (!r && rt->has_exception) return V_EXCEPTION;
  return make_bool(r && ok);
}

NATIVE(reflect_set_prototype_of) {
  TARGET("setPrototypeOf");
  value proto = ARG(1);
  if (proto != V_NULL && !is_object(proto)) return throw_error(rt, E_TYPE, "Object prototype may only be an Object or null");
  bool r = obj_set_proto(rt, o, proto == V_NULL ? NULL : as_object(proto), false);
  if (!r && rt->has_exception) return V_EXCEPTION;
  return make_bool(r);
}

void init_proxy(runtime *rt) {
  class_trace[CL_PROXY] = trace_proxy;
  value ctor = native_new_ctor(rt, proxy_ctor, "Proxy", 2, 0, NULL);
  define_value(rt, rt->global, "Proxy", ctor);
  define_native(rt, as_object(ctor), "revocable", proxy_revocable, 2, 0);

  value reflect = obj_new(rt);
  object *r = as_object(reflect);
  define_value(rt, rt->global, "Reflect", reflect);
  define_tag(rt, r, "Reflect");
  define_native(rt, r, "apply", reflect_apply, 3, 0);
  define_native(rt, r, "construct", reflect_construct, 2, 0);
  define_native(rt, r, "defineProperty", reflect_define_property, 3, 0);
  define_native(rt, r, "deleteProperty", reflect_delete_property, 2, 0);
  define_native(rt, r, "get", reflect_get, 2, 0);
  define_native(rt, r, "getOwnPropertyDescriptor", reflect_get_own_property_descriptor, 2, 0);
  define_native(rt, r, "getPrototypeOf", reflect_get_prototype_of, 1, 0);
  define_native(rt, r, "has", reflect_has, 2, 0);
  define_native(rt, r, "isExtensible", reflect_is_extensible, 1, 0);
  define_native(rt, r, "ownKeys", reflect_own_keys, 1, 0);
  define_native(rt, r, "preventExtensions", reflect_prevent_extensions, 1, 0);
  define_native(rt, r, "set", reflect_set, 3, 0);
  define_native(rt, r, "setPrototypeOf", reflect_set_prototype_of, 2, 0);
}
