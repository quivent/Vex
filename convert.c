// The abstract operations that convert and compare values.
#include <math.h>
#include <stdlib.h>
#include "engine.h"

bool to_boolean(value v) {
  if (v == V_TRUE) return true;
  if (v == V_FALSE || is_nullish(v)) return false;
  if (is_int(v)) return as_int(v) != 0;
  if (is_number(v)) { double d = as_double(v); return d == d && d != 0; }
  if (is_string(v)) return as_string(v)->length != 0;
  if (is_bigint(v)) return !bigint_is_zero(v);
  return true;
}

static value ordinary_to_primitive(runtime *rt, value v, int hint) {
  key order[2] = { ATOM(rt, valueOf), ATOM(rt, toString) };
  if (hint == 2) order[0] = ATOM(rt, toString), order[1] = ATOM(rt, valueOf);
  for (int i = 0; i < 2; i++) {
    value method = obj_get(rt, v, order[i]);
    if (method == V_EXCEPTION) return V_EXCEPTION;
    if (is_callable(method)) {
      value r = call(rt, method, v, 0, NULL);
      if (r == V_EXCEPTION || !is_object(r)) return r;
    }
  }
  return throw_error(rt, E_TYPE, "Cannot convert object to primitive value");
}

value to_primitive(runtime *rt, value v, int hint) {
  if (!is_object(v)) return v;
  value exotic = obj_get_method(rt, v, rt->symbols[S_toPrimitive]);
  if (exotic == V_EXCEPTION) return V_EXCEPTION;
  if (exotic != V_UNDEFINED) {
    value h = str_from_ascii(rt, hint == 1 ? "number" : hint == 2 ? "string" : "default");
    value r = call(rt, exotic, v, 1, &h);
    if (r == V_EXCEPTION) return r;
    if (is_object(r)) return throw_error(rt, E_TYPE, "Cannot convert object to primitive value");
    return r;
  }
  return ordinary_to_primitive(rt, v, hint ? hint : 1);
}

value to_string(runtime *rt, value v) {
  for (;;) {
    if (is_string(v)) return v;
    if (is_int(v)) return str_from_int(rt, as_int(v));
    if (is_number(v)) return str_from_number(rt, as_double(v));
    switch (v) {
    case V_UNDEFINED: return ATOM(rt, undefined);
    case V_NULL: return ATOM(rt, null_);
    case V_TRUE: return ATOM(rt, true_);
    case V_FALSE: return ATOM(rt, false_);
    }
    if (is_symbol(v)) return throw_error(rt, E_TYPE, "Cannot convert a symbol to a string");
    if (is_bigint(v)) return bigint_to_string(rt, v, 10);
    v = to_primitive(rt, v, 2);
    if (v == V_EXCEPTION) return v;
  }
}

bool to_number(runtime *rt, value v, double *out) {
  for (;;) {
    if (is_number(v)) { *out = as_double(v); return true; }
    if (is_string(v)) { *out = str_to_number(as_string(v)); return true; }
    switch (v) {
    case V_UNDEFINED: *out = NAN; return true;
    case V_NULL: case V_FALSE: *out = 0; return true;
    case V_TRUE: *out = 1; return true;
    }
    if (is_symbol(v)) { throw_error(rt, E_TYPE, "Cannot convert a symbol to a number"); return false; }
    if (is_bigint(v)) { throw_error(rt, E_TYPE, "Cannot convert a BigInt value to a number"); return false; }
    v = to_primitive(rt, v, 1);
    if (v == V_EXCEPTION) return false;
  }
}

value to_numeric(runtime *rt, value v) {
  if (is_number(v) || is_bigint(v)) return v;
  if (is_object(v)) {
    v = to_primitive(rt, v, 1);
    if (v == V_EXCEPTION || is_bigint(v)) return v;
  }
  double d;
  if (!to_number(rt, v, &d)) return V_EXCEPTION;
  return make_number(d);
}

int32_t double_to_int32(double d) {
  if (d != d || isinf(d)) return 0;
  if (d >= -2147483648.0 && d <= 2147483647.0) return (int32_t)d;
  double m = fmod(trunc(d), 4294967296.0);
  if (m < 0) m += 4294967296.0;
  return (int32_t)(uint32_t)m;
}

bool to_int32(runtime *rt, value v, int32_t *out) {
  if (is_int(v)) { *out = as_int(v); return true; }
  double d;
  if (!to_number(rt, v, &d)) return false;
  *out = double_to_int32(d);
  return true;
}

bool to_uint32(runtime *rt, value v, uint32_t *out) {
  int32_t i;
  if (!to_int32(rt, v, &i)) return false;
  *out = (uint32_t)i;
  return true;
}

bool to_integer(runtime *rt, value v, double *out) {
  if (is_int(v)) { *out = as_int(v); return true; }
  double d;
  if (!to_number(rt, v, &d)) return false;
  *out = d != d ? 0 : isinf(d) ? d : trunc(d) + 0.0;
  return true;
}

bool to_length(runtime *rt, value v, uint64_t *out) {
  double d;
  if (!to_integer(rt, v, &d)) return false;
  *out = d <= 0 ? 0 : d >= 9007199254740991.0 ? 9007199254740991ull : (uint64_t)d;
  return true;
}

bool to_index(runtime *rt, value v, uint64_t *out) {
  if (v == V_UNDEFINED) { *out = 0; return true; }
  double d;
  if (!to_integer(rt, v, &d)) return false;
  if (d < 0 || d > 9007199254740991.0) { throw_error(rt, E_RANGE, "Invalid index"); return false; }
  *out = (uint64_t)d;
  return true;
}

value to_object(runtime *rt, value v) {
  if (is_object(v)) return v;
  if (is_nullish(v)) return throw_error(rt, E_TYPE, "Cannot convert undefined or null to object");
  int class_id, proto;
  if (is_string(v)) class_id = CL_STRING, proto = I_StringPrototype;
  else if (is_number(v)) class_id = CL_NUMBER, proto = I_NumberPrototype;
  else if (is_bool(v)) class_id = CL_BOOLEAN, proto = I_BooleanPrototype;
  else if (is_symbol(v)) class_id = CL_SYMBOL, proto = I_SymbolPrototype;
  else class_id = CL_BIGINT, proto = I_BigIntPrototype;
  wrapper *w = (wrapper *)obj_alloc(rt, class_id, as_object(rt->intrinsics[proto]), sizeof(wrapper));
  w->inner = v;
  return cell_value(w);
}

key to_key(runtime *rt, value v) {
  if (is_int(v) && as_int(v) >= 0) return index_key((uint32_t)as_int(v));
  if (is_string(v)) return key_from_string(rt, v);
  if (is_symbol(v)) return v;
  if (is_number(v)) {
    double d = as_double(v);
    if (d >= 0 && d < 4294967295.0 && d == (double)(uint32_t)d) return index_key((uint32_t)d);
  }
  if (is_object(v)) {
    v = to_primitive(rt, v, 2);
    if (v == V_EXCEPTION) return KEY_NONE;
    if (is_symbol(v)) return v;
  }
  value s = to_string(rt, v);
  if (s == V_EXCEPTION) return KEY_NONE;
  return key_from_string(rt, s);
}

value type_of(runtime *rt, value v) {
  if (is_number(v)) return ATOM(rt, number);
  if (is_string(v)) return ATOM(rt, string);
  if (is_bool(v)) return ATOM(rt, boolean);
  if (v == V_UNDEFINED) return ATOM(rt, undefined);
  if (v == V_NULL) return ATOM(rt, object);
  if (is_symbol(v)) return ATOM(rt, symbol);
  if (is_bigint(v)) return ATOM(rt, bigint);
  return is_callable(v) ? ATOM(rt, function) : ATOM(rt, object);
}

bool strict_equal(value a, value b) {
  if (is_number(a) && is_number(b)) {
    if (is_int(a) && is_int(b)) return a == b;
    return as_double(a) == as_double(b);
  }
  if (a == b) return true;
  if (is_string(a) && is_string(b)) return str_equal(as_string(a), as_string(b));
  if (is_bigint(a) && is_bigint(b)) return bigint_compare(a, b) == 0;
  return false;
}

bool same_value_zero(value a, value b) {
  if (is_number(a) && is_number(b)) {
    double x = as_double(a), y = as_double(b);
    return x == y || (x != x && y != y);
  }
  return strict_equal(a, b);
}

bool same_value(value a, value b) {
  if (is_number(a) && is_number(b)) {
    double x = as_double(a), y = as_double(b);
    if (x != x) return y != y;
    if (x == 0 && y == 0) return signbit(x) == signbit(y);
    return x == y;
  }
  return strict_equal(a, b);
}

int loose_equal(runtime *rt, value a, value b) {
  for (;;) {
    if (is_number(a) && is_number(b)) return as_double(a) == as_double(b);
    if (is_string(a) && is_string(b)) return str_equal(as_string(a), as_string(b));
    if (is_nullish(a) && is_nullish(b)) return 1;
    if (is_nullish(a) || is_nullish(b)) return 0;
    if (is_bool(a) && is_bool(b)) return a == b;
    if (is_symbol(a) || is_symbol(b)) {
      if (is_object(a) || is_object(b)) {
        value *o = is_object(a) ? &a : &b;
        *o = to_primitive(rt, *o, 0);
        if (*o == V_EXCEPTION) return -1;
        continue;
      }
      return a == b;
    }
    if (is_object(a) && is_object(b)) return a == b;
    if (is_bigint(a) && is_bigint(b)) return bigint_compare(a, b) == 0;
    if (is_number(a) && is_string(b)) return as_double(a) == str_to_number(as_string(b));
    if (is_string(a) && is_number(b)) return str_to_number(as_string(a)) == as_double(b);
    if (is_bigint(a) && is_string(b)) {
      value n = bigint_from_string(rt, as_string(b));
      return n != V_EMPTY && bigint_compare(a, n) == 0;
    }
    if (is_string(a) && is_bigint(b)) { value t = a; a = b, b = t; continue; }
    if (is_bool(a)) { a = make_int(a == V_TRUE); continue; }
    if (is_bool(b)) { b = make_int(b == V_TRUE); continue; }
    if (is_object(a)) { a = to_primitive(rt, a, 0); if (a == V_EXCEPTION) return -1; continue; }
    if (is_object(b)) { b = to_primitive(rt, b, 0); if (b == V_EXCEPTION) return -1; continue; }
    if (is_bigint(a) && is_number(b)) { double d = as_double(b); return d == d && !isinf(d) && bigint_compare_double(a, d) == 0; }
    if (is_number(a) && is_bigint(b)) { double d = as_double(a); return d == d && !isinf(d) && bigint_compare_double(b, d) == 0; }
    return 0;
  }
}

// a < b: 1 true, 0 false, 2 undefined (a NaN), -1 an exception.
int less_than(runtime *rt, value a, value b, bool left_first) {
  if (is_int(a) && is_int(b)) return as_int(a) < as_int(b);
  value pa, pb;
  if (left_first) {
    if ((pa = to_primitive(rt, a, 1)) == V_EXCEPTION || (pb = to_primitive(rt, b, 1)) == V_EXCEPTION) return -1;
  } else {
    if ((pb = to_primitive(rt, b, 1)) == V_EXCEPTION || (pa = to_primitive(rt, a, 1)) == V_EXCEPTION) return -1;
  }
  if (is_string(pa) && is_string(pb)) return str_compare(as_string(pa), as_string(pb)) < 0;
  if (is_bigint(pa) && is_string(pb)) {
    value n = bigint_from_string(rt, as_string(pb));
    if (n == V_EMPTY) return 2;
    return bigint_compare(pa, n) < 0;
  }
  if (is_string(pa) && is_bigint(pb)) {
    value n = bigint_from_string(rt, as_string(pa));
    if (n == V_EMPTY) return 2;
    return bigint_compare(n, pb) < 0;
  }
  value na = to_numeric(rt, pa);
  if (na == V_EXCEPTION) return -1;
  value nb = to_numeric(rt, pb);
  if (nb == V_EXCEPTION) return -1;
  if (is_bigint(na) && is_bigint(nb)) return bigint_compare(na, nb) < 0;
  if (is_bigint(na)) {
    double d = as_double(nb);
    if (d != d) return 2;
    if (isinf(d)) return d > 0;
    return bigint_compare_double(na, d) < 0;
  }
  if (is_bigint(nb)) {
    double d = as_double(na);
    if (d != d) return 2;
    if (isinf(d)) return d < 0;
    return bigint_compare_double(nb, d) > 0;
  }
  double x = as_double(na), y = as_double(nb);
  if (x != x || y != y) return 2;
  return x < y;
}

double length_of(runtime *rt, value obj, bool *ok) {
  *ok = true;
  if (has_class(obj, CL_ARRAY)) return as_object(obj)->length;
  value v = obj_get(rt, obj, ATOM(rt, length));
  uint64_t n;
  if (v == V_EXCEPTION || !to_length(rt, v, &n)) { *ok = false; return 0; }
  return (double)n;
}

bool is_array(runtime *rt, value v, bool *ok) {
  *ok = true;
  while (has_class(v, CL_PROXY)) {
    value target = ((proxy_object *)as_object(v))->target;
    if (target == V_NULL) { throw_error(rt, E_TYPE, "Cannot perform 'IsArray' on a proxy that has been revoked"); *ok = false; return false; }
    v = target;
  }
  return has_class(v, CL_ARRAY);
}

value species_constructor(runtime *rt, value obj, value fallback) {
  value c = obj_get(rt, obj, ATOM(rt, constructor));
  if (c == V_EXCEPTION) return c;
  if (c == V_UNDEFINED) return fallback;
  if (!is_object(c)) return throw_error(rt, E_TYPE, "object.constructor is not an object");
  value s = obj_get(rt, c, rt->symbols[S_species]);
  if (s == V_EXCEPTION) return s;
  if (is_nullish(s)) return fallback;
  if (is_constructor(s)) return s;
  return throw_error(rt, E_TYPE, "object.constructor[Symbol.species] is not a constructor");
}

bool ordinary_has_instance(runtime *rt, value c, value v, bool *result) {
  *result = false;
  if (!is_callable(c)) return true;
  if (has_class(c, CL_BOUND)) return instance_of(rt, v, ((bound *)as_object(c))->target, result);
  if (!is_object(v)) return true;
  value p = obj_get(rt, c, ATOM(rt, prototype));
  if (p == V_EXCEPTION) return false;
  if (!is_object(p)) { throw_error(rt, E_TYPE, "Function has non-object prototype in instanceof check"); return false; }
  object *o = as_object(v);
  for (;;) {
    bool ok;
    o = get_proto(rt, o, &ok);
    if (!ok) return false;
    if (!o) return true;
    if (o == as_object(p)) { *result = true; return true; }
  }
}

bool instance_of(runtime *rt, value v, value target, bool *result) {
  if (!is_object(target)) { throw_error(rt, E_TYPE, "Right-hand side of 'instanceof' is not an object"); return false; }
  value h = obj_get_method(rt, target, rt->symbols[S_hasInstance]);
  if (h == V_EXCEPTION) return false;
  if (h != V_UNDEFINED) {
    value r = call(rt, h, target, 1, &v);
    if (r == V_EXCEPTION) return false;
    *result = to_boolean(r);
    return true;
  }
  if (!is_callable(target)) { throw_error(rt, E_TYPE, "Right-hand side of 'instanceof' is not callable"); return false; }
  return ordinary_has_instance(rt, target, v, result);
}

object *proto_from_ctor(runtime *rt, value new_target, int fallback) {
  if (is_object(new_target)) {
    value p = obj_get(rt, new_target, ATOM(rt, prototype));
    if (p == V_EXCEPTION) return NULL;
    if (is_object(p)) return as_object(p);
  }
  return as_object(rt->intrinsics[fallback]);
}
