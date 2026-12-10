// The runtime: its creation, native functions, the job queue, and the helpers the built-in library shares.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "builtins.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

// ---- Names and symbols.
key name_key(runtime *rt, const char *name) { return key_from_string(rt, str_from_ascii(rt, name)); }

value symbol_new(runtime *rt, value description) {
  symbol *s = gc_alloc(rt, C_SYMBOL, sizeof(symbol));
  s->description = description, s->registered = V_EMPTY, s->is_private = false;
  return cell_value(s);
}

// ---- Native functions.
static void set_name_and_length(runtime *rt, object *o, const char *name, int length) {
  obj_define(rt, o, ATOM(rt, length), make_int(length), P_CONFIGURABLE);
  obj_define(rt, o, ATOM(rt, name), str_from_ascii(rt, name), P_CONFIGURABLE);
}

value native_new(runtime *rt, native_fn fn, const char *name, int length, int magic) {
  object *o = obj_alloc(rt, CL_NATIVE, intrinsic(rt, I_FunctionPrototype), sizeof(native));
  native *n = (native *)o;
  n->call = fn, n->magic = magic, n->data[0] = n->data[1] = V_UNDEFINED;
  o->flags |= O_CALLABLE;
  set_name_and_length(rt, o, name, length);
  return cell_value(o);
}

value native_new_ctor(runtime *rt, native_fn fn, const char *name, int length, int magic, object *proto_of_function) {
  value v = native_new(rt, fn, name, length, magic);
  object *o = as_object(v);
  o->flags |= O_CONSTRUCTOR;
  if (proto_of_function) o->proto = proto_of_function;
  return v;
}

value define_native(runtime *rt, object *target, const char *name, native_fn fn, int length, int magic) {
  value f = native_new(rt, fn, name, length, magic);
  obj_define(rt, target, name_key(rt, name), f, P_WRITABLE | P_CONFIGURABLE);
  return f;
}

value define_getter(runtime *rt, object *target, key k, native_fn fn, int magic) {
  value f = native_new(rt, fn, "", 0, magic);
  set_function_name(rt, as_object(f), k, "get");
  obj_define_accessor(rt, target, k, f, V_UNDEFINED, P_CONFIGURABLE);
  return f;
}

void set_function_name(runtime *rt, object *fn, key k, const char *prefix) {
  value name;
  if (is_symbol(k)) {
    value d = ((symbol *)as_cell(k))->description;
    if (is_string(d)) {
      builder b;
      sb_init(&b);
      sb_char(&b, '[');
      sb_string(&b, as_string(d));
      sb_char(&b, ']');
      name = sb_finish(rt, &b);
    } else {
      name = ATOM(rt, empty);
    }
  } else {
    name = key_to_value(rt, k);
  }
  if (prefix) {
    builder b;
    sb_init(&b);
    sb_ascii(&b, prefix);
    sb_char(&b, ' ');
    sb_string(&b, as_string(name));
    name = sb_finish(rt, &b);
  }
  obj_define(rt, fn, ATOM(rt, name), name, P_CONFIGURABLE);
}

void set_function_length(runtime *rt, object *fn, double length) {
  obj_define(rt, fn, ATOM(rt, length), make_number(length), P_CONFIGURABLE);
}

void define_value(runtime *rt, object *target, const char *name, value v) {
  obj_define(rt, target, name_key(rt, name), v, P_WRITABLE | P_CONFIGURABLE);
}

void define_tag(runtime *rt, object *target, const char *tag) {
  obj_define(rt, target, rt->symbols[S_toStringTag], str_from_ascii(rt, tag), P_CONFIGURABLE);
}

value define_class(runtime *rt, const char *name, native_fn fn, int length, int proto_id, int magic) {
  value ctor = native_new_ctor(rt, fn, name, length, magic, NULL);
  if (proto_id >= 0) {
    if (!rt->intrinsics[proto_id]) rt->intrinsics[proto_id] = obj_new(rt);
    object *proto = intrinsic(rt, proto_id);
    obj_define(rt, as_object(ctor), ATOM(rt, prototype), cell_value(proto), 0);
    obj_define(rt, proto, ATOM(rt, constructor), ctor, P_WRITABLE | P_CONFIGURABLE);
  }
  obj_define(rt, rt->global, name_key(rt, name), ctor, P_WRITABLE | P_CONFIGURABLE);
  return ctor;
}

value this_object(runtime *rt, value this_value, int class_id, const char *method) {
  if (has_class(this_value, class_id)) return this_value;
  return throw_error(rt, E_TYPE, "%s called on an incompatible receiver", method);
}

bool to_property_key(runtime *rt, value v, key *k) {
  *k = to_key(rt, v);
  return *k != KEY_NONE;
}

value string_value(runtime *rt, value v) { return is_string(v) ? v : to_string(rt, v); }

double clamp_index(double relative, double length) {
  if (relative < 0) return relative + length < 0 ? 0 : relative + length;
  return relative > length ? length : relative;
}

// ---- Jobs: promise reactions and finalization callbacks, run when the outermost entry into the engine returns.
void enqueue_job(runtime *rt, int kind, value fn, value argument, value extra) {
  size_t count = rt->job_capacity ? (rt->job_tail + rt->job_capacity - rt->job_head) % rt->job_capacity : 0;
  if (count + 1 >= rt->job_capacity) {
    size_t capacity = rt->job_capacity ? rt->job_capacity * 2 : 64;
    job *jobs = malloc(capacity * sizeof *jobs);
    if (!jobs) abort();
    for (size_t i = 0; i < count; i++) jobs[i] = rt->jobs[(rt->job_head + i) % rt->job_capacity];
    free(rt->jobs);
    rt->jobs = jobs, rt->job_capacity = capacity, rt->job_head = 0, rt->job_tail = count;
  }
  rt->jobs[rt->job_tail] = (job){ fn, argument, extra, kind };
  rt->job_tail = (rt->job_tail + 1) % rt->job_capacity;
}

value run_jobs(runtime *rt) {
  while (rt->job_head != rt->job_tail) {
    job j = rt->jobs[rt->job_head];
    rt->job_head = (rt->job_head + 1) % rt->job_capacity;
    switch (j.kind) {
    case JOB_CALL:
      if (call(rt, j.fn, V_UNDEFINED, 1, &j.argument) == V_EXCEPTION) take_exception(rt);
      break;
    case JOB_PROMISE_REACTION: case JOB_THENABLE: promise_run_job(rt, &j); break;
    case JOB_REGISTRY_CLEANUP: registry_cleanup_job(rt, &j); break;
    case JOB_AWAIT_RESUME: await_resume_job(rt, &j); break;
    }
    if (rt->has_exception) take_exception(rt);
  }
  return V_UNDEFINED;
}

// ---- Creation.
static void find_stack(runtime *rt) {
  uintptr_t high = stack_pointer(), size = 1u << 20;
#if defined(_WIN32)
  ULONG_PTR low_limit, high_limit;
  GetCurrentThreadStackLimits(&low_limit, &high_limit);
  high = (uintptr_t)high_limit, size = (uintptr_t)(high_limit - low_limit);
#elif defined(__APPLE__)
  high = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
  size = pthread_get_stacksize_np(pthread_self());
#else
  pthread_attr_t attributes;
  void *address;
  size_t length;
  if (!pthread_getattr_np(pthread_self(), &attributes)) {
    pthread_attr_getstack(&attributes, &address, &length);
    high = (uintptr_t)address + length, size = length;
    pthread_attr_destroy(&attributes);
  }
#endif
  rt->stack_base = high;
  uintptr_t margin = size > (1u << 20) ? 256u << 10 : size / 4;
  rt->stack_limit = high - size + margin;
  rt->jit_stack_floor = rt->stack_limit + 4096;
}

static const char *const symbol_names[S_COUNT] = {
  "Symbol.iterator", "Symbol.asyncIterator", "Symbol.hasInstance", "Symbol.toPrimitive", "Symbol.toStringTag",
  "Symbol.species", "Symbol.isConcatSpreadable", "Symbol.unscopables", "Symbol.match", "Symbol.matchAll",
  "Symbol.replace", "Symbol.search", "Symbol.split", "Symbol.dispose", "Symbol.asyncDispose",
};

static value nothing(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) { return V_UNDEFINED; }

runtime *runtime_new(void) {
  runtime *rt = calloc(1, sizeof *rt);
  if (!rt) return NULL;
  rt->threshold = 8u << 20;
  size_t values = 1u << 20;
  rt->stack = calloc(values, sizeof(value));
  rt->stack_top = rt->stack, rt->stack_end = rt->stack + values;
  rt->exception = V_UNDEFINED;
  rt->symbol_registry = V_UNDEFINED;
  rt->weak_maps = rt->weak_refs = rt->registries = V_UNDEFINED;
  rt->time_origin = date_now();
  find_stack(rt);
  rt->gc_paused++;
  for (int i = 0; i < I_COUNT; i++) rt->intrinsics[i] = 0;
  atoms_init(rt);
  for (int i = 0; i < S_COUNT; i++) rt->symbols[i] = symbol_new(rt, str_from_ascii(rt, symbol_names[i]));
  // The prototypes every object kind starts from; the files that fill them in find them here.
  rt->intrinsics[I_ObjectPrototype] = obj_new_proto(rt, NULL);
  object *op = intrinsic(rt, I_ObjectPrototype);
  object *fpo = obj_alloc(rt, CL_NATIVE, op, sizeof(native));  // Function.prototype is a function that does nothing
  ((native *)fpo)->call = nothing, ((native *)fpo)->data[0] = ((native *)fpo)->data[1] = V_UNDEFINED;
  fpo->flags |= O_CALLABLE;
  rt->intrinsics[I_FunctionPrototype] = cell_value(fpo);
  for (int i = 0; i < I_COUNT; i++) {
    if (rt->intrinsics[i] || i == I_Promise || i == I_TypedArray || i == I_Array || i == I_Object || i == I_Function ||
        i == I_ThrowTypeError || i == I_ArrayProtoValues)
      continue;
    rt->intrinsics[i] = obj_new_proto(rt, op);
  }
  // Prototype chains among them.
  object *fp = intrinsic(rt, I_FunctionPrototype);
  object *ep = intrinsic(rt, I_ErrorPrototype);
  object *ip = intrinsic(rt, I_IteratorPrototype);
  object *aip = intrinsic(rt, I_AsyncIteratorPrototype);
  int errors[] = { I_TypeErrorPrototype, I_RangeErrorPrototype, I_SyntaxErrorPrototype, I_ReferenceErrorPrototype,
                   I_EvalErrorPrototype, I_URIErrorPrototype, I_AggregateErrorPrototype };
  for (size_t i = 0; i < sizeof errors / sizeof *errors; i++) intrinsic(rt, errors[i])->proto = ep;
  int iterators[] = { I_ArrayIteratorPrototype, I_StringIteratorPrototype, I_MapIteratorPrototype, I_SetIteratorPrototype,
                      I_RegExpStringIteratorPrototype, I_GeneratorPrototype };
  for (size_t i = 0; i < sizeof iterators / sizeof *iterators; i++) intrinsic(rt, iterators[i])->proto = ip;
  intrinsic(rt, I_AsyncGeneratorPrototype)->proto = aip;
  intrinsic(rt, I_AsyncFromSyncIteratorPrototype)->proto = aip;
  intrinsic(rt, I_GeneratorFunctionPrototype)->proto = fp;
  intrinsic(rt, I_AsyncGeneratorFunctionPrototype)->proto = fp;
  intrinsic(rt, I_AsyncFunctionPrototype)->proto = fp;
  int typed[] = { I_Int8ArrayPrototype, I_Uint8ArrayPrototype, I_Uint8ClampedArrayPrototype, I_Int16ArrayPrototype,
                  I_Uint16ArrayPrototype, I_Int32ArrayPrototype, I_Uint32ArrayPrototype, I_Float16ArrayPrototype,
                  I_Float32ArrayPrototype, I_Float64ArrayPrototype, I_BigInt64ArrayPrototype, I_BigUint64ArrayPrototype };
  for (size_t i = 0; i < sizeof typed / sizeof *typed; i++) intrinsic(rt, typed[i])->proto = intrinsic(rt, I_TypedArrayPrototype);
  // The function prototype is itself callable; arrays' prototype is an array.
  intrinsic(rt, I_ArrayPrototype)->class_id = CL_ARRAY;
  rt->global = as_object(obj_new_proto(rt, op));
  rt->global_lexicals = as_object(obj_new_proto(rt, NULL));
  rt->global->flags |= O_WATCHED, rt->global_lexicals->flags |= O_WATCHED;
  rt->global_version = 1;  // a zeroed cache never matches
  builtins_init(rt);
  rt->gc_paused--;
  return rt;
}

void runtime_free(runtime *rt) {
  if (!rt) return;
  gc_free_all(rt);
  free(rt->stack), free(rt->jobs), free(rt->atom_table);
  free(rt);
}

void builtins_init(runtime *rt) {
  init_object(rt);
  init_function(rt);
  init_symbol(rt);
  init_error(rt);
  init_iterator(rt);
  init_array(rt);
  init_string(rt);
  init_number(rt);
  init_math(rt);
  init_bigint(rt);
  init_promise(rt);
  init_collections(rt);
  init_json(rt);
  init_regexp(rt);
  init_date(rt);
  init_typed(rt);
  init_proxy(rt);
  init_global(rt);
  init_intl(rt);
  interp_init(rt);
  define_value(rt, rt->global, "globalThis", cell_value(rt->global));
}
