// Error and its kinds, Symbol, Boolean, and the iterator prototypes.
#include "builtins.h"

// ---- Errors.
static const int error_prototypes[] = {
  I_ErrorPrototype, I_TypeErrorPrototype, I_RangeErrorPrototype, I_SyntaxErrorPrototype, I_ReferenceErrorPrototype,
  I_EvalErrorPrototype, I_URIErrorPrototype, I_AggregateErrorPrototype,
};
static const char *const error_names[] = {
  "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError", "EvalError", "URIError", "AggregateError",
};

static bool install_cause(runtime *rt, object *e, value options) {
  if (!is_object(options)) return true;
  int has = obj_has(rt, as_object(options), ATOM(rt, cause));
  if (has < 0) return false;
  if (!has) return true;
  value cause = obj_get(rt, options, ATOM(rt, cause));
  if (cause == V_EXCEPTION) return false;
  obj_define(rt, e, ATOM(rt, cause), cause, P_WRITABLE | P_CONFIGURABLE);
  return true;
}

NATIVE(error_ctor) {
  int kind = MAGIC;
  object *proto = proto_from_ctor(rt, new_target == V_UNDEFINED ? fn : new_target, error_prototypes[kind]);
  if (!proto) return V_EXCEPTION;
  object *e = obj_alloc(rt, CL_ERROR, proto, sizeof(wrapper));
  ((wrapper *)e)->inner = V_UNDEFINED;
  int message_at = kind == E_AGGREGATE ? 1 : 0;
  value message = ARG(message_at);
  if (message != V_UNDEFINED) {
    value s = to_string(rt, message);
    if (s == V_EXCEPTION) return s;
    obj_define(rt, e, ATOM(rt, message), s, P_WRITABLE | P_CONFIGURABLE);
  }
  if (!install_cause(rt, e, ARG(message_at + 1))) return V_EXCEPTION;
  if (kind == E_AGGREGATE) {
    value list = array_new(rt, 0);
    if (!iterate(rt, ARG(0), push_into, &list)) return V_EXCEPTION;
    obj_define(rt, e, ATOM(rt, errors), list, P_WRITABLE | P_CONFIGURABLE);
  }
  error_capture_stack(rt, e);
  return cell_value(e);
}

bool push_into(runtime *rt, value v, void *context) { return array_push(rt, as_object(*(value *)context), v); }

NATIVE(error_to_string) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "Error.prototype.toString called on a non-object");
  value name = obj_get(rt, this_value, ATOM(rt, name));
  if (name == V_EXCEPTION) return name;
  name = name == V_UNDEFINED ? str_from_ascii(rt, "Error") : to_string(rt, name);
  if (name == V_EXCEPTION) return name;
  value message = obj_get(rt, this_value, ATOM(rt, message));
  if (message == V_EXCEPTION) return message;
  message = message == V_UNDEFINED ? ATOM(rt, empty) : to_string(rt, message);
  if (message == V_EXCEPTION) return message;
  if (!as_string(name)->length) return message;
  if (!as_string(message)->length) return name;
  builder b;
  sb_init(&b);
  sb_string(&b, as_string(name));
  sb_ascii(&b, ": ");
  sb_string(&b, as_string(message));
  return sb_finish(rt, &b);
}

NATIVE(error_capture_stack_trace) {
  if (!is_object(ARG(0))) return throw_error(rt, E_TYPE, "Invalid argument");
  error_capture_stack(rt, as_object(ARG(0)));
  return V_UNDEFINED;
}

void init_error(runtime *rt) {
  value base = V_UNDEFINED;
  for (int kind = 0; kind <= E_AGGREGATE; kind++) {
    value ctor = define_class(rt, error_names[kind], error_ctor, kind == E_AGGREGATE ? 2 : 1, error_prototypes[kind], kind);
    object *proto = intrinsic(rt, error_prototypes[kind]);
    define_value(rt, proto, "name", str_from_ascii(rt, error_names[kind]));
    define_value(rt, proto, "message", ATOM(rt, empty));
    if (kind == E_ERROR) {
      base = ctor;
      define_native(rt, proto, "toString", error_to_string, 0, 0);
      define_native(rt, as_object(ctor), "captureStackTrace", error_capture_stack_trace, 1, 0);
      define_value(rt, as_object(ctor), "stackTraceLimit", make_int(100));
    } else {
      as_object(ctor)->proto = as_object(base);
    }
  }
}

// ---- Symbol.
static value symbol_of(runtime *rt, value v) {
  if (is_symbol(v)) return v;
  if (has_class(v, CL_SYMBOL)) return ((wrapper *)as_object(v))->inner;
  return throw_error(rt, E_TYPE, "Symbol.prototype method called on an incompatible receiver");
}

NATIVE(symbol_ctor) {
  if (new_target != V_UNDEFINED) return throw_error(rt, E_TYPE, "Symbol is not a constructor");
  value d = ARG(0);
  if (d != V_UNDEFINED && (d = to_string(rt, d)) == V_EXCEPTION) return d;
  return symbol_new(rt, d);
}

NATIVE(symbol_for) {
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  if (!is_object(rt->symbol_registry)) rt->symbol_registry = obj_new_proto(rt, NULL);
  key k = key_from_string(rt, s);
  value v;
  int flags;
  if (obj_get_own(rt, as_object(rt->symbol_registry), k, &v, &flags) == 1) return v;
  v = symbol_new(rt, s);
  ((symbol *)as_cell(v))->registered = s;
  obj_define(rt, as_object(rt->symbol_registry), k, v, P_DEFAULT);
  return v;
}

NATIVE(symbol_key_for) {
  if (!is_symbol(ARG(0))) return throw_error(rt, E_TYPE, "Symbol.keyFor requires a symbol");
  value r = ((symbol *)as_cell(ARG(0)))->registered;
  return r == V_EMPTY ? V_UNDEFINED : r;
}

value symbol_descriptive_string(runtime *rt, value s) {
  builder b;
  sb_init(&b);
  sb_ascii(&b, "Symbol(");
  value d = ((symbol *)as_cell(s))->description;
  if (is_string(d)) sb_string(&b, as_string(d));
  sb_char(&b, ')');
  return sb_finish(rt, &b);
}

NATIVE(symbol_to_string) {
  value s = symbol_of(rt, this_value);
  if (s == V_EXCEPTION) return s;
  return symbol_descriptive_string(rt, s);
}
NATIVE(symbol_value_of) { return symbol_of(rt, this_value); }
NATIVE(symbol_description) {
  value s = symbol_of(rt, this_value);
  if (s == V_EXCEPTION) return s;
  return ((symbol *)as_cell(s))->description;
}

void init_symbol(runtime *rt) {
  value ctor = define_class(rt, "Symbol", symbol_ctor, 0, I_SymbolPrototype, 0);
  object *c = as_object(ctor), *proto = intrinsic(rt, I_SymbolPrototype);
  static const char *const names[S_COUNT] = { "iterator", "asyncIterator", "hasInstance", "toPrimitive", "toStringTag",
                                              "species", "isConcatSpreadable", "unscopables", "match", "matchAll",
                                              "replace", "search", "split", "dispose", "asyncDispose" };
  for (int i = 0; i < S_COUNT; i++) obj_define(rt, c, name_key(rt, names[i]), rt->symbols[i], 0);
  define_native(rt, c, "for", symbol_for, 1, 0);
  define_native(rt, c, "keyFor", symbol_key_for, 1, 0);
  define_native(rt, proto, "toString", symbol_to_string, 0, 0);
  define_native(rt, proto, "valueOf", symbol_value_of, 0, 0);
  define_getter(rt, proto, name_key(rt, "description"), symbol_description, 0);
  value to_prim = native_new(rt, symbol_value_of, "[Symbol.toPrimitive]", 1, 0);
  obj_define(rt, proto, rt->symbols[S_toPrimitive], to_prim, P_CONFIGURABLE);
  define_tag(rt, proto, "Symbol");
}

// ---- Boolean.
NATIVE(boolean_ctor) {
  bool b = to_boolean(ARG(0));
  if (new_target == V_UNDEFINED) return make_bool(b);
  object *proto = proto_from_ctor(rt, new_target, I_BooleanPrototype);
  if (!proto) return V_EXCEPTION;
  object *o = obj_alloc(rt, CL_BOOLEAN, proto, sizeof(wrapper));
  ((wrapper *)o)->inner = make_bool(b);
  return cell_value(o);
}

static value boolean_of(runtime *rt, value v) {
  if (is_bool(v)) return v;
  if (has_class(v, CL_BOOLEAN)) return ((wrapper *)as_object(v))->inner;
  if (is_object(v) && as_object(v) == intrinsic(rt, I_BooleanPrototype)) return V_FALSE;
  return throw_error(rt, E_TYPE, "Boolean.prototype method called on an incompatible receiver");
}
NATIVE(boolean_to_string) {
  value b = boolean_of(rt, this_value);
  if (b == V_EXCEPTION) return b;
  return b == V_TRUE ? ATOM(rt, true_) : ATOM(rt, false_);
}
NATIVE(boolean_value_of) { return boolean_of(rt, this_value); }

// ---- Iterators.
value iterator_result(runtime *rt, value v, bool done) {
  value r = obj_new(rt);
  obj_define(rt, as_object(r), ATOM(rt, value), v, P_DEFAULT);
  obj_define(rt, as_object(r), ATOM(rt, done), make_bool(done), P_DEFAULT);
  return r;
}

NATIVE(return_this) { return this_value; }

void init_iterator(runtime *rt) {
  value ctor = define_class(rt, "Boolean", boolean_ctor, 1, I_BooleanPrototype, 0);
  (void)ctor;
  define_native(rt, intrinsic(rt, I_BooleanPrototype), "toString", boolean_to_string, 0, 0);
  define_native(rt, intrinsic(rt, I_BooleanPrototype), "valueOf", boolean_value_of, 0, 0);
  value it = native_new(rt, return_this, "[Symbol.iterator]", 0, 0);
  obj_define(rt, intrinsic(rt, I_IteratorPrototype), rt->symbols[S_iterator], it, P_WRITABLE | P_CONFIGURABLE);
  value ait = native_new(rt, return_this, "[Symbol.asyncIterator]", 0, 0);
  obj_define(rt, intrinsic(rt, I_AsyncIteratorPrototype), rt->symbols[S_asyncIterator], ait, P_WRITABLE | P_CONFIGURABLE);
}
