// Promise: states, reactions as jobs, the constructor, then/catch/finally and the combinators.
#include "builtins.h"

enum { PENDING, FULFILLED, REJECTED };
typedef struct {
  object o;
  int state;
  bool settling;      // resolve or reject has been called: later calls do nothing
  bool handled;
  value result;
  value reactions;    // an array of reaction records while pending
} promise_object;

// A reaction: [handler, target, kind]. The target is an engine promise, a capability [promise, resolve, reject],
// or undefined (an await, whose handler does the rest).
enum { R_FULFILL, R_REJECT };

static void trace_promise(runtime *rt, object *o) {
  promise_object *p = (promise_object *)o;
  gc_mark_value(rt, p->result), gc_mark_value(rt, p->reactions);
}

bool is_promise(value v) { return has_class(v, CL_PROMISE); }

static value promise_alloc(runtime *rt, object *proto) {
  promise_object *p = (promise_object *)obj_alloc(rt, CL_PROMISE, proto, sizeof(promise_object));
  p->state = PENDING, p->result = V_UNDEFINED, p->reactions = array_new(rt, 0);
  return cell_value(p);
}

static void trigger(runtime *rt, value reactions, value result, int kind) {
  object *list = as_object(reactions);
  for (uint32_t i = 0; i < list->length; i++) {
    object *r = as_object(list->elements[i]);
    value handler = r->elements[kind == FULFILLED ? 0 : 1];
    value job = array_from(rt, (value[]){ handler, r->elements[2] }, 2);
    enqueue_job(rt, JOB_PROMISE_REACTION, job, result, make_int(kind == FULFILLED ? R_FULFILL : R_REJECT));
  }
}

static void settle(runtime *rt, value pv, int state, value result) {
  promise_object *p = (promise_object *)as_object(pv);
  if (p->state != PENDING) return;
  value reactions = p->reactions;
  p->state = state, p->result = result, p->reactions = V_UNDEFINED;
  trigger(rt, reactions, result, state);
}

// Resolve: a thenable is followed through a job; anything else fulfills.
static void resolve_value(runtime *rt, value pv, value v) {
  if (v == pv) {
    settle(rt, pv, REJECTED, make_error(rt, E_TYPE, "Cannot resolve a promise with itself"));
    return;
  }
  if (!is_object(v)) { settle(rt, pv, FULFILLED, v); return; }
  value then = obj_get(rt, v, ATOM(rt, then));
  if (then == V_EXCEPTION) { settle(rt, pv, REJECTED, take_exception(rt)); return; }
  if (!is_callable(then)) { settle(rt, pv, FULFILLED, v); return; }
  enqueue_job(rt, JOB_THENABLE, then, v, pv);
}

void promise_resolve_with(runtime *rt, value pv, value v) {
  promise_object *p = (promise_object *)as_object(pv);
  if (p->settling) return;
  p->settling = true;
  resolve_value(rt, pv, v);
}

void promise_reject_with(runtime *rt, value pv, value reason) {
  promise_object *p = (promise_object *)as_object(pv);
  if (p->settling) return;
  p->settling = true;
  settle(rt, pv, REJECTED, reason);
}

// The resolving functions of an engine promise: data[0] the promise, data[1] a flag the pair shares, so only the
// first call of either counts; magic 0 resolve, 1 reject.
static value resolving_function(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  native *n = (native *)as_object(fn);
  object *flag = as_object(n->data[1]);
  if (flag->elements[0] == V_TRUE) return V_UNDEFINED;
  flag->elements[0] = V_TRUE;
  ((promise_object *)as_object(n->data[0]))->settling = true;
  if (n->magic) settle(rt, n->data[0], REJECTED, ARG(0));
  else resolve_value(rt, n->data[0], ARG(0));
  return V_UNDEFINED;
}

static void resolving_functions(runtime *rt, value p, value *resolve, value *reject) {
  value flag = array_from(rt, (value[]){ V_FALSE }, 1);
  *resolve = native_new(rt, resolving_function, "", 1, 0);
  ((native *)as_object(*resolve))->data[0] = p, ((native *)as_object(*resolve))->data[1] = flag;
  *reject = native_new(rt, resolving_function, "", 1, 1);
  ((native *)as_object(*reject))->data[0] = p, ((native *)as_object(*reject))->data[1] = flag;
}

value promise_create_pending(runtime *rt) {
  return promise_alloc(rt, intrinsic(rt, I_PromisePrototype));
}

bool promise_await_fast(runtime *rt, value pv, frame *f) {
  if (!is_promise(pv)) return false;
  promise_object *p = (promise_object *)as_object(pv);
  if (p->state == PENDING) return false;
  p->handled = true;
  enqueue_job(rt, JOB_AWAIT_RESUME, cell_value(f), p->result, make_int(p->state == FULFILLED ? 0 : 1));
  return true;
}

value promise_new(runtime *rt, value *resolve, value *reject) {
  value p = promise_alloc(rt, intrinsic(rt, I_PromisePrototype));
  resolving_functions(rt, p, resolve, reject);
  return p;
}

// Settles a reaction's target with a value or a reason.
static void settle_target(runtime *rt, value target, value v, bool rejected) {
  if (target == V_UNDEFINED) return;
  if (is_promise(target)) {
    if (rejected) promise_reject_with(rt, target, v);
    else promise_resolve_with(rt, target, v);
    return;
  }
  value fn = as_object(target)->elements[rejected ? 2 : 1];
  if (call(rt, fn, V_UNDEFINED, 1, &v) == V_EXCEPTION) take_exception(rt);
}

void promise_run_job(runtime *rt, job *j) {
  if (j->kind == JOB_THENABLE) {
    // j->fn: then, j->argument: the thenable, j->extra: the promise it resolves.
    value p = j->extra;
    value args[2];
    resolving_functions(rt, p, &args[0], &args[1]);
    if (call(rt, j->fn, j->argument, 2, args) == V_EXCEPTION) {
      value e = take_exception(rt);
      call(rt, args[1], V_UNDEFINED, 1, &e);
    }
    return;
  }
  object *r = as_object(j->fn);
  value handler = r->elements[0], target = r->elements[1];
  bool rejected = as_int(j->extra) == R_REJECT;
  if (!is_callable(handler)) {
    settle_target(rt, target, j->argument, rejected);
    return;
  }
  value v = call(rt, handler, V_UNDEFINED, 1, &j->argument);
  if (v == V_EXCEPTION) settle_target(rt, target, take_exception(rt), true);
  else settle_target(rt, target, v, false);
}

static void perform_then(runtime *rt, value pv, value on_fulfilled, value on_rejected, value target) {
  promise_object *p = (promise_object *)as_object(pv);
  p->handled = true;
  if (p->state == PENDING) {
    value record = array_from(rt, (value[]){ is_callable(on_fulfilled) ? on_fulfilled : V_UNDEFINED,
                                              is_callable(on_rejected) ? on_rejected : V_UNDEFINED, target }, 3);
    array_push(rt, as_object(p->reactions), record);
    return;
  }
  value handler = p->state == FULFILLED ? (is_callable(on_fulfilled) ? on_fulfilled : V_UNDEFINED)
                                        : (is_callable(on_rejected) ? on_rejected : V_UNDEFINED);
  value job = array_from(rt, (value[]){ handler, target }, 2);
  enqueue_job(rt, JOB_PROMISE_REACTION, job, p->result, make_int(p->state == FULFILLED ? R_FULFILL : R_REJECT));
}

void promise_then_void(runtime *rt, value pv, value on_fulfilled, value on_rejected) {
  perform_then(rt, pv, on_fulfilled, on_rejected, V_UNDEFINED);
}

value promise_then(runtime *rt, value promise, value on_fulfilled, value on_rejected) {
  value derived = promise_alloc(rt, intrinsic(rt, I_PromisePrototype));
  perform_then(rt, promise, on_fulfilled, on_rejected, derived);
  return derived;
}

value promise_resolved(runtime *rt, value v) {
  if (is_promise(v) && as_object(v)->proto == intrinsic(rt, I_PromisePrototype)) {
    value c = obj_get(rt, v, ATOM(rt, constructor));
    if (c == V_EXCEPTION) return c;
    if (c == rt->intrinsics[I_Promise]) return v;
  }
  value p = promise_alloc(rt, intrinsic(rt, I_PromisePrototype));
  promise_resolve_with(rt, p, v);
  return p;
}

// ---- Capabilities for other constructors: [promise, resolve, reject].
static value capability_executor(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  object *holder = as_object(DATA(0));
  if (holder->elements[1] != V_UNDEFINED || holder->elements[2] != V_UNDEFINED)
    return throw_error(rt, E_TYPE, "Promise executor has already been invoked with non-undefined arguments");
  holder->elements[1] = ARG(0), holder->elements[2] = ARG(1);
  return V_UNDEFINED;
}

static value new_capability(runtime *rt, value c) {
  if (c == rt->intrinsics[I_Promise]) {
    value resolve, reject;
    value p = promise_new(rt, &resolve, &reject);
    return array_from(rt, (value[]){ p, resolve, reject }, 3);
  }
  if (!is_constructor(c)) return throw_error(rt, E_TYPE, "Promise capability requires a constructor");
  value holder = array_from(rt, (value[]){ V_UNDEFINED, V_UNDEFINED, V_UNDEFINED }, 3);
  value executor = native_new(rt, capability_executor, "", 2, 0);
  ((native *)as_object(executor))->data[0] = holder;
  value p = construct(rt, c, 1, &executor, c);
  if (p == V_EXCEPTION) return p;
  object *h = as_object(holder);
  if (!is_callable(h->elements[1]) || !is_callable(h->elements[2])) return throw_error(rt, E_TYPE, "Promise resolve or reject function is not callable");
  h->elements[0] = p;
  return holder;
}

#define CAP_PROMISE(c) (as_object(c)->elements[0])
#define CAP_RESOLVE(c) (as_object(c)->elements[1])
#define CAP_REJECT(c) (as_object(c)->elements[2])

// ---- Promise.
NATIVE(promise_ctor) {
  if (new_target == V_UNDEFINED) return throw_error(rt, E_TYPE, "Cannot call a constructor without |new|");
  value executor = ARG(0);
  if (!is_callable(executor)) return throw_error(rt, E_TYPE, "Promise constructor takes a function argument");
  object *proto = proto_from_ctor(rt, new_target, I_PromisePrototype);
  if (!proto) return V_EXCEPTION;
  value p = promise_alloc(rt, proto);
  value args[2];
  resolving_functions(rt, p, &args[0], &args[1]);
  if (call(rt, executor, V_UNDEFINED, 2, args) == V_EXCEPTION) promise_reject_with(rt, p, take_exception(rt));
  return p;
}

NATIVE(promise_proto_then) {
  if (!is_promise(this_value)) return throw_error(rt, E_TYPE, "Promise.prototype.then called on an incompatible receiver");
  value c = species_constructor(rt, this_value, rt->intrinsics[I_Promise]);
  if (c == V_EXCEPTION) return c;
  if (c == rt->intrinsics[I_Promise]) return promise_then(rt, this_value, ARG(0), ARG(1));
  value cap = new_capability(rt, c);
  if (cap == V_EXCEPTION) return cap;
  perform_then(rt, this_value, ARG(0), ARG(1), cap);
  return CAP_PROMISE(cap);
}

NATIVE(promise_proto_catch) {
  value args[2] = { V_UNDEFINED, ARG(0) };
  return call_method(rt, this_value, ATOM(rt, then), 2, args);
}

// finally: data[0] the callback, data[1] the constructor; magic 0 passes the value on, 1 rethrows it.
static value finally_value(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  return MAGIC ? throw_value(rt, DATA(0)) : DATA(0);
}

static value finally_step(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  value r = call(rt, DATA(0), V_UNDEFINED, 0, NULL);
  if (r == V_EXCEPTION) return r;
  value c = DATA(1);
  value resolve = obj_get(rt, c, ATOM(rt, resolve));
  if (resolve == V_EXCEPTION) return resolve;
  value p = call(rt, resolve, c, 1, &r);
  if (p == V_EXCEPTION) return p;
  value pass = native_new(rt, finally_value, "", 0, MAGIC);
  ((native *)as_object(pass))->data[0] = ARG(0);
  return call_method(rt, p, ATOM(rt, then), 1, &pass);
}

NATIVE(promise_proto_finally) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "Promise.prototype.finally called on a non-object");
  value c = species_constructor(rt, this_value, rt->intrinsics[I_Promise]);
  if (c == V_EXCEPTION) return c;
  value on_finally = ARG(0);
  value args[2] = { on_finally, on_finally };
  if (is_callable(on_finally)) {
    for (int i = 0; i < 2; i++) {
      args[i] = native_new(rt, finally_step, "", 1, i);
      ((native *)as_object(args[i]))->data[0] = on_finally;
      ((native *)as_object(args[i]))->data[1] = c;
    }
  }
  return call_method(rt, this_value, ATOM(rt, then), 2, args);
}

NATIVE(promise_resolve) {
  value c = this_value;
  if (!is_object(c)) return throw_error(rt, E_TYPE, "Promise.resolve called on a non-object");
  value v = ARG(0);
  if (is_promise(v)) {
    value vc = obj_get(rt, v, ATOM(rt, constructor));
    if (vc == V_EXCEPTION) return vc;
    if (vc == c) return v;
  }
  value cap = new_capability(rt, c);
  if (cap == V_EXCEPTION) return cap;
  if (call(rt, CAP_RESOLVE(cap), V_UNDEFINED, 1, &v) == V_EXCEPTION) return V_EXCEPTION;
  return CAP_PROMISE(cap);
}

NATIVE(promise_reject) {
  value cap = new_capability(rt, this_value);
  if (cap == V_EXCEPTION) return cap;
  value v = ARG(0);
  if (call(rt, CAP_REJECT(cap), V_UNDEFINED, 1, &v) == V_EXCEPTION) return V_EXCEPTION;
  return CAP_PROMISE(cap);
}

NATIVE(promise_with_resolvers) {
  value cap = new_capability(rt, this_value);
  if (cap == V_EXCEPTION) return cap;
  value o = obj_new(rt);
  obj_define(rt, as_object(o), ATOM(rt, promise), CAP_PROMISE(cap), P_DEFAULT);
  obj_define(rt, as_object(o), ATOM(rt, resolve), CAP_RESOLVE(cap), P_DEFAULT);
  obj_define(rt, as_object(o), ATOM(rt, reject), CAP_REJECT(cap), P_DEFAULT);
  return o;
}

NATIVE(promise_try) {
  value cap = new_capability(rt, this_value);
  if (cap == V_EXCEPTION) return cap;
  value r = call(rt, ARG(0), V_UNDEFINED, argc > 1 ? argc - 1 : 0, argv + 1);
  if (r == V_EXCEPTION) {
    value e = take_exception(rt);
    if (call(rt, CAP_REJECT(cap), V_UNDEFINED, 1, &e) == V_EXCEPTION) return V_EXCEPTION;
  } else if (call(rt, CAP_RESOLVE(cap), V_UNDEFINED, 1, &r) == V_EXCEPTION) {
    return V_EXCEPTION;
  }
  return CAP_PROMISE(cap);
}

// ---- The combinators. Their shared state: [values, remaining, capability].
enum { ALL, ALL_SETTLED, ANY, RACE };
enum { EL_FULFILLED, EL_REJECTED };

static void finish_combinator(runtime *rt, value state, int kind) {
  object *s = as_object(state);
  int remaining = as_int(s->elements[1]) - 1;
  s->elements[1] = make_int(remaining);
  if (remaining) return;
  value cap = s->elements[2];
  value values = s->elements[0];
  if (kind == ANY) {
    value e = make_error(rt, E_AGGREGATE, "");
    obj_define(rt, as_object(e), ATOM(rt, errors), values, P_WRITABLE | P_CONFIGURABLE);
    if (call(rt, CAP_REJECT(cap), V_UNDEFINED, 1, &e) == V_EXCEPTION) take_exception(rt);
  } else if (call(rt, CAP_RESOLVE(cap), V_UNDEFINED, 1, &values) == V_EXCEPTION) {
    take_exception(rt);
  }
}

// An element function: data[0] the state, data[1] whether it has run; magic: index * 8 + kind * 2 + settled kind.
static value element_function(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  native *n = (native *)as_object(fn);
  if (n->data[1] == V_TRUE) return V_UNDEFINED;
  n->data[1] = V_TRUE;
  int index = n->magic >> 3, kind = (n->magic >> 1) & 3, which = n->magic & 1;
  object *s = as_object(n->data[0]);
  value v = ARG(0);
  if (kind == ALL_SETTLED) {
    value o = obj_new(rt);
    obj_define(rt, as_object(o), ATOM(rt, status), which == EL_FULFILLED ? ATOM(rt, fulfilled) : ATOM(rt, rejected), P_DEFAULT);
    obj_define(rt, as_object(o), which == EL_FULFILLED ? ATOM(rt, value) : ATOM(rt, reason), v, P_DEFAULT);
    v = o;
  }
  as_object(s->elements[0])->elements[index] = v;
  finish_combinator(rt, n->data[0], kind);
  return V_UNDEFINED;
}

typedef struct { value c, resolve, state, cap; int kind; int index; } combinator;

static value element(runtime *rt, combinator *k, int which) {
  value f = native_new(rt, element_function, "", 1, (k->index << 3) | (k->kind << 1) | which);
  ((native *)as_object(f))->data[0] = k->state;
  ((native *)as_object(f))->data[1] = V_FALSE;
  return f;
}

static bool combinator_each(runtime *rt, value item, void *context) {
  combinator *k = context;
  value next = call(rt, k->resolve, k->c, 1, &item);
  if (next == V_EXCEPTION) return false;
  value args[2];
  if (k->kind == RACE) {
    args[0] = CAP_RESOLVE(k->cap), args[1] = CAP_REJECT(k->cap);
  } else {
    object *s = as_object(k->state);
    array_push(rt, as_object(s->elements[0]), V_UNDEFINED);
    s->elements[1] = make_int(as_int(s->elements[1]) + 1);
    args[0] = k->kind == ANY ? CAP_RESOLVE(k->cap) : element(rt, k, EL_FULFILLED);
    args[1] = k->kind == ALL ? CAP_REJECT(k->cap) : element(rt, k, EL_REJECTED);
    k->index++;
  }
  return call_method(rt, next, ATOM(rt, then), 2, args) != V_EXCEPTION;
}

NATIVE(promise_combinator) {
  value c = this_value;
  value cap = new_capability(rt, c);
  if (cap == V_EXCEPTION) return cap;
  combinator k = { c, V_UNDEFINED, V_UNDEFINED, cap, MAGIC, 0 };
  k.resolve = obj_get(rt, c, ATOM(rt, resolve));
  bool ok = k.resolve != V_EXCEPTION;
  if (ok && !is_callable(k.resolve)) ok = throw_error(rt, E_TYPE, "Promise resolve is not a function") != V_EXCEPTION;
  if (ok) {
    k.state = array_from(rt, (value[]){ array_new(rt, 0), make_int(1), cap }, 3);
    ok = iterate(rt, ARG(0), combinator_each, &k);
  }
  if (!ok) {
    value e = take_exception(rt);
    if (call(rt, CAP_REJECT(cap), V_UNDEFINED, 1, &e) == V_EXCEPTION) return V_EXCEPTION;
    return CAP_PROMISE(cap);
  }
  if (MAGIC != RACE) finish_combinator(rt, k.state, MAGIC);
  return CAP_PROMISE(cap);
}

NATIVE(species_getter) { return this_value; }

void init_promise(runtime *rt) {
  class_trace[CL_PROMISE] = trace_promise;
  value ctor = define_class(rt, "Promise", promise_ctor, 1, I_PromisePrototype, 0);
  rt->intrinsics[I_Promise] = ctor;
  object *c = as_object(ctor), *p = intrinsic(rt, I_PromisePrototype);
  define_native(rt, c, "all", promise_combinator, 1, ALL);
  define_native(rt, c, "allSettled", promise_combinator, 1, ALL_SETTLED);
  define_native(rt, c, "any", promise_combinator, 1, ANY);
  define_native(rt, c, "race", promise_combinator, 1, RACE);
  define_native(rt, c, "resolve", promise_resolve, 1, 0);
  define_native(rt, c, "reject", promise_reject, 1, 0);
  define_native(rt, c, "withResolvers", promise_with_resolvers, 0, 0);
  define_native(rt, c, "try", promise_try, 1, 0);
  define_getter(rt, c, rt->symbols[S_species], species_getter, 0);
  define_native(rt, p, "then", promise_proto_then, 2, 0);
  define_native(rt, p, "catch", promise_proto_catch, 1, 0);
  define_native(rt, p, "finally", promise_proto_finally, 1, 0);
  define_tag(rt, p, "Promise");
}
