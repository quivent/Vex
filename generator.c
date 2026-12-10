// Generators, async functions and async generators: each runs in a heap frame that suspends at yield and await.
#include <stdlib.h>
#include "engine.h"

value frame_resume(runtime *rt, frame *f, value v, int mode);

static void trace_generator(runtime *rt, object *o) {
  generator_object *g = (generator_object *)o;
  if (g->f) gc_mark_cell(rt, &g->f->h);
  gc_mark_value(rt, g->queue);
}

// ---- Generators.
value generator_start(runtime *rt, frame *f) {
  bool async = f->fn->code->flags & CODE_ASYNC;
  f->state = FS_START;
  value r = frame_resume(rt, f, V_UNDEFINED, RESUME_NEXT);  // the prologue, up to the initial yield
  if (r == V_EXCEPTION) return r;
  value proto = obj_get(rt, cell_value(f->fn), ATOM(rt, prototype));
  if (proto == V_EXCEPTION) return proto;
  if (!is_object(proto)) proto = rt->intrinsics[async ? I_AsyncGeneratorPrototype : I_GeneratorPrototype];
  generator_object *g = (generator_object *)obj_alloc(rt, async ? CL_ASYNC_GENERATOR : CL_GENERATOR, as_object(proto), sizeof(generator_object));
  g->f = f, g->queue = async ? array_new(rt, 0) : V_UNDEFINED;
  if (async) f->aux = cell_value(g);
  return cell_value(g);
}

value generator_resume(runtime *rt, value gen, value v, int mode) {
  if (!has_class(gen, CL_GENERATOR)) return throw_error(rt, E_TYPE, "%s method called on an object that is not a generator",
                                                        mode == RESUME_NEXT ? "next" : mode == RESUME_THROW ? "throw" : "return");
  generator_object *g = (generator_object *)as_object(gen);
  if (g->executing) return throw_error(rt, E_TYPE, "Generator is already running");
  if (g->f && g->f->state == FS_START && mode != RESUME_NEXT) g->f = NULL;
  if (!g->f) {
    if (mode == RESUME_THROW) return throw_value(rt, v);
    return iterator_result(rt, mode == RESUME_RETURN ? v : V_UNDEFINED, true);
  }
  frame *f = g->f;
  g->executing = true;
  value r = frame_resume(rt, f, v, mode);
  g->executing = false;
  if (r == V_EXCEPTION) { g->f = NULL; return r; }
  if (f->state == FS_DELEGATE) return r;
  if (f->state == FS_YIELD) return iterator_result(rt, r, false);
  g->f = NULL;
  return iterator_result(rt, r, true);
}

static value generator_method(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  return generator_resume(rt, this_value, argc ? argv[0] : V_UNDEFINED, ((native *)as_object(fn))->magic);
}

// ---- Awaiting.
static void continue_frame(runtime *rt, frame *f, value v, int mode);

static value await_settled(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  native *n = (native *)as_object(fn);
  continue_frame(rt, (frame *)as_cell(n->data[0]), argc ? argv[0] : V_UNDEFINED, n->magic);
  return V_UNDEFINED;
}

void await_resume_job(runtime *rt, job *j) {
  continue_frame(rt, (frame *)as_cell(j->fn), j->argument, as_int(j->extra) ? RESUME_THROW : RESUME_NEXT);
}

static void await_on(runtime *rt, frame *f, value v) {
  value p = promise_resolved(rt, v);
  if (p == V_EXCEPTION) {
    continue_frame(rt, f, take_exception(rt), RESUME_THROW);
    return;
  }
  if (promise_await_fast(rt, p, f)) return;
  value fulfilled = native_new(rt, await_settled, "", 1, RESUME_NEXT);
  ((native *)as_object(fulfilled))->data[0] = cell_value(f);
  value rejected = native_new(rt, await_settled, "", 1, RESUME_THROW);
  ((native *)as_object(rejected))->data[0] = cell_value(f);
  promise_then_void(rt, p, fulfilled, rejected);
}

// ---- Async functions.
static void async_step(runtime *rt, frame *f, value v, int mode) {
  value r = frame_resume(rt, f, v, mode);
  if (r == V_EXCEPTION) promise_reject_with(rt, f->aux, take_exception(rt));
  else if (f->state == FS_AWAIT) await_on(rt, f, r);
  else promise_resolve_with(rt, f->aux, r);
}

value async_start(runtime *rt, frame *f) {
  value p = promise_create_pending(rt);
  f->aux = p;
  f->state = FS_START;
  async_step(rt, f, V_UNDEFINED, RESUME_NEXT);
  return p;
}

// ---- Async generators: requests queue up; each settles its promise when the body yields, returns or throws.
static void async_generator_drain(runtime *rt, generator_object *g);

static void settle_head(runtime *rt, generator_object *g, value v, bool done, bool rejected) {
  object *q = as_object(g->queue);
  value request = q->elements[0];
  memmove(q->elements, q->elements + 1, (q->length - 1) * sizeof(value));
  q->length--;
  value p = as_object(request)->elements[2];
  if (rejected) promise_reject_with(rt, p, v);
  else promise_resolve_with(rt, p, iterator_result(rt, v, done));
}

static void async_generator_run(runtime *rt, generator_object *g, value v, int mode) {
  frame *f = g->f;
  value r = frame_resume(rt, f, v, mode);
  if (r == V_EXCEPTION) {
    value e = take_exception(rt);
    g->f = NULL, g->executing = false;
    settle_head(rt, g, e, true, true);
  } else if (f->state == FS_AWAIT) {
    await_on(rt, f, r);
    return;
  } else if (f->state == FS_YIELD || f->state == FS_DELEGATE) {
    g->executing = false;
    settle_head(rt, g, r, false, false);
  } else {
    g->f = NULL, g->executing = false;
    settle_head(rt, g, r, true, false);
  }
  async_generator_drain(rt, g);
}

static void async_generator_drain(runtime *rt, generator_object *g) {
  object *q = as_object(g->queue);
  while (q->length && !g->executing) {
    object *request = as_object(q->elements[0]);
    int mode = as_int(request->elements[0]);
    value v = request->elements[1];
    if (g->f && g->f->state == FS_START && mode != RESUME_NEXT) g->f = NULL;
    if (!g->f) {
      if (mode == RESUME_THROW) settle_head(rt, g, v, true, true);
      else settle_head(rt, g, mode == RESUME_RETURN ? v : V_UNDEFINED, true, false);
      continue;
    }
    g->executing = true;
    async_generator_run(rt, g, v, mode);
  }
}

static value async_generator_method(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  value resolve, reject;
  value p = promise_new(rt, &resolve, &reject);
  if (!has_class(this_value, CL_ASYNC_GENERATOR)) {
    value e = make_error(rt, E_TYPE, "AsyncGenerator method called on an incompatible receiver");
    call(rt, reject, V_UNDEFINED, 1, &e);
    return p;
  }
  generator_object *g = (generator_object *)as_object(this_value);
  value items[3] = { make_int(((native *)as_object(fn))->magic), argc ? argv[0] : V_UNDEFINED, p };
  array_push(rt, as_object(g->queue), array_from(rt, items, 3));
  async_generator_drain(rt, g);
  return p;
}

static void continue_frame(runtime *rt, frame *f, value v, int mode) {
  if (f->fn->code->flags & CODE_GENERATOR) async_generator_run(rt, (generator_object *)as_object(f->aux), v, mode);
  else async_step(rt, f, v, mode);
}

// ---- for await over a sync iterator: each step's value is awaited.
static value unwrap_step(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  return iterator_result(rt, argc ? argv[0] : V_UNDEFINED, ((native *)as_object(fn))->magic);
}

value async_from_sync_next(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  native *n = (native *)as_object(fn);
  value resolve, reject;
  value p = promise_new(rt, &resolve, &reject);
  value r = call(rt, n->data[1], n->data[0], argc, argv);
  value v = V_UNDEFINED, d = V_FALSE;
  if (r != V_EXCEPTION && !is_object(r)) r = throw_error(rt, E_TYPE, "Iterator result is not an object");
  if (r != V_EXCEPTION) d = obj_get(rt, r, ATOM(rt, done));
  if (r != V_EXCEPTION && d != V_EXCEPTION) v = obj_get(rt, r, ATOM(rt, value));
  if (r == V_EXCEPTION || d == V_EXCEPTION || v == V_EXCEPTION) {
    value e = take_exception(rt);
    call(rt, reject, V_UNDEFINED, 1, &e);
    return p;
  }
  value awaited = promise_resolved(rt, v);
  if (awaited == V_EXCEPTION) {
    value e = take_exception(rt);
    call(rt, reject, V_UNDEFINED, 1, &e);
    return p;
  }
  value step = native_new(rt, unwrap_step, "", 1, to_boolean(d));
  return promise_then(rt, awaited, step, V_UNDEFINED);
}

void interp_init(runtime *rt) {
  class_trace[CL_GENERATOR] = trace_generator;
  class_trace[CL_ASYNC_GENERATOR] = trace_generator;
  object *gp = as_object(rt->intrinsics[I_GeneratorPrototype]);
  define_native(rt, gp, "next", generator_method, 1, RESUME_NEXT);
  define_native(rt, gp, "return", generator_method, 1, RESUME_RETURN);
  define_native(rt, gp, "throw", generator_method, 1, RESUME_THROW);
  object *ap = as_object(rt->intrinsics[I_AsyncGeneratorPrototype]);
  define_native(rt, ap, "next", async_generator_method, 1, RESUME_NEXT);
  define_native(rt, ap, "return", async_generator_method, 1, RESUME_RETURN);
  define_native(rt, ap, "throw", async_generator_method, 1, RESUME_THROW);
}
