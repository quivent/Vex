// The interpreter: calls, frames and the bytecode loop. A call's frame is a C local whose locals and operand stack are
// a slice of the runtime's value stack; a generator's or an async function's frame is a heap cell holding its own.
// Every slot of either is initialized before it can be scanned, so the collector marks them whole.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"

static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static key constant_key(runtime *rt, code *c, uint32_t i) { return key_from_string(rt, c->constants[i]); }

// ---- Functions.
value closure_new(runtime *rt, code *c, box **boxes, value home) {
  int proto_id = (c->flags & CODE_GENERATOR) ? ((c->flags & CODE_ASYNC) ? I_AsyncGeneratorFunctionPrototype : I_GeneratorFunctionPrototype)
               : (c->flags & CODE_ASYNC) ? I_AsyncFunctionPrototype : I_FunctionPrototype;
  object *o = obj_alloc(rt, CL_FUNCTION, as_object(rt->intrinsics[proto_id]), sizeof(function) + c->capture_count * sizeof(box *));
  function *f = (function *)o;
  f->code = c, f->home = home, f->fields = V_EMPTY, f->this_value = V_UNDEFINED, f->box_count = c->capture_count;
  if (boxes) memcpy(f->boxes, boxes, c->capture_count * sizeof(box *));
  o->flags |= O_CALLABLE;
  bool ordinary = !(c->flags & (CODE_ARROW | CODE_METHOD | CODE_GENERATOR | CODE_ASYNC));
  if (ordinary || (c->flags & CODE_CLASS_CTOR)) o->flags |= O_CONSTRUCTOR;
  if ((ordinary || (c->flags & CODE_GENERATOR)) && !(c->flags & CODE_CLASS_CTOR)) o->flags |= O_LAZY_PROTOTYPE;
  if (c->flags & CODE_CLASS_CTOR) o->flags |= O_CLASS_CTOR;
  obj_define(rt, o, ATOM(rt, length), make_int((int32_t)c->param_count), P_CONFIGURABLE);
  obj_define(rt, o, ATOM(rt, name), c->name, P_CONFIGURABLE);
  return cell_value(o);
}

// A closure of `c` made in frame `f`: its captured boxes come from f's locals or f's own captures.
value make_closure(runtime *rt, frame *f, code *c) {
  box *local[16];
  box **boxes = c->capture_count <= 16 ? local : malloc(c->capture_count * sizeof(box *));
  for (uint32_t i = 0; i < c->capture_count; i++) {
    capture k = c->captures[i];
    boxes[i] = k.from_local ? (box *)as_cell(f->locals[k.index]) : f->fn->boxes[k.index];
  }
  value home = (c->flags & (CODE_ARROW | CODE_METHOD)) && f->fn ? f->fn->home : V_UNDEFINED;
  value r = closure_new(rt, c, boxes, home);
  if (boxes != local) free(boxes);
  return r;
}

static box *box_new(runtime *rt, value v) {
  box *b = gc_alloc(rt, C_BOX, sizeof(box));
  b->v = v;
  return b;
}

#if defined(_MSC_VER)
#include <intrin.h>
uintptr_t stack_pointer(void) { return (uintptr_t)_AddressOfReturnAddress(); }
#else
uintptr_t stack_pointer(void) { return (uintptr_t)__builtin_frame_address(0); }
#endif

// x % y: for integral operands within 2^53, the remainder of integer division, its sign the dividend's as fmod's
// is (and -0 for a zero remainder of a negative or -0 dividend); otherwise fmod.
static inline double js_mod(double x, double y) {
  if (x >= -9007199254740992.0 && x <= 9007199254740992.0 && y >= -9007199254740992.0 && y <= 9007199254740992.0 &&
      y != 0 && x == trunc(x) && y == trunc(y)) {
    int64_t r = (int64_t)x % (int64_t)y;
    if (r) return (double)r;
    return signbit(x) ? -0.0 : 0.0;
  }
  return fmod(x, y);
}

bool stack_check(runtime *rt) {
  if (rt->stack_limit && stack_pointer() < rt->stack_limit) {
    throw_error(rt, E_RANGE, "Maximum call stack size exceeded.");
    return false;
  }
  return true;
}

static value describe(runtime *rt, value v) {
  if (is_string(v)) return v;
  if (is_object(v)) return is_callable(v) ? str_from_ascii(rt, "function") : str_from_ascii(rt, "object");
  if (is_symbol(v)) return str_from_ascii(rt, "symbol");
  value s = to_string(rt, v);
  if (s == V_EXCEPTION) { take_exception(rt); return str_from_ascii(rt, "value"); }
  return s;
}
static void utf8_of(runtime *rt, value s, char *out, size_t size) {
  size_t n = 0;
  char *t = str_to_utf8(as_string(s), &n);
  snprintf(out, size, "%.*s", (int)(n > size - 1 ? size - 1 : n), t ? t : "");
  free(t);
}

static value not_function(runtime *rt, value v) {
  char text[96];
  utf8_of(rt, describe(rt, v), text, sizeof text);
  return throw_error(rt, E_TYPE, "%s is not a function", text);
}

// ---- JavaScriptCore's wording for a failed access, call or new: the source of the site, from the code's spans.
value symbol_descriptive_string(runtime *rt, value s);

static bool site_text(const frame *f, char *whole, size_t whole_size, char *inner, size_t inner_size) {
  const code *c = f->fn->code;
  if (!c->source) return false;
  for (uint32_t i = 0; i < c->span_count; i++) {
    const span_entry *s = &c->spans[i];
    if (s->pc != f->pc) continue;
    if (s->end > c->source->length || s->start > s->end) return false;
    snprintf(whole, whole_size, "%.*s", (int)(s->end - s->start), c->source->bytes + s->start);
    if (inner) {
      if (s->inner_end > s->inner_start && s->inner_end <= c->source->length) {
        // A parenthesized callee is quoted with its parentheses, as the source has it.
        uint32_t a = s->inner_start, b = s->inner_end;
        while (a > s->start && b < s->end && c->source->bytes[a - 1] == '(' && c->source->bytes[b] == ')') a--, b++;
        snprintf(inner, inner_size, "%.*s", (int)(b - a), c->source->bytes + a);
      }
      else
        inner[0] = 0;
    }
    return true;
  }
  return false;
}

// The name of an object's class, as JavaScriptCore reports it: its constructor's name, read without running code.
static void class_name_of(runtime *rt, value v, char *out, size_t size) {
  snprintf(out, size, "Object");
  for (object *o = as_object(v); o; o = o->proto) {
    if (o->class_id == CL_PROXY) return;
    int32_t e = shape_find(o->shape, ATOM(rt, constructor));
    if (e < 0) continue;
    if (o->shape->entries[e].flags & P_ACCESSOR) return;
    value c = o->slots[e];
    if (!is_object(c)) return;
    object *co = as_object(c);
    int32_t n = shape_find(co->shape, ATOM(rt, name));
    if (n >= 0 && !(co->shape->entries[n].flags & P_ACCESSOR) && is_string(co->slots[n]) && as_string(co->slots[n])->length) utf8_of(rt, co->slots[n], out, size);
    return;
  }
}

static void value_text(runtime *rt, value v, bool for_call, char *out, size_t size) {
  if (is_string(v)) {
    char inner[80];
    utf8_of(rt, v, inner, sizeof inner);
    snprintf(out, size, "\"%s\"", inner);
  } else if (is_symbol(v)) {
    if (for_call) snprintf(out, size, "a Symbol");
    else utf8_of(rt, symbol_descriptive_string(rt, v), out, size);
  } else if (is_object(v)) {
    if (is_callable(v)) { snprintf(out, size, "function"); return; }
    char name[64];
    class_name_of(rt, v, name, sizeof name);
    if (for_call) snprintf(out, size, "an instance of %s", name);
    else snprintf(out, size, "%s", name);
  } else {
    value s = to_string(rt, v);
    if (s == V_EXCEPTION) { take_exception(rt); snprintf(out, size, "value"); return; }
    utf8_of(rt, s, out, size);
  }
}

static value not_object_at(runtime *rt, const frame *f, value base) {
  char whole[200];
  const char *what = base == V_NULL ? "null" : "undefined";
  if (site_text(f, whole, sizeof whole, NULL, 0)) return throw_error(rt, E_TYPE, "%s is not an object (evaluating '%s')", what, whole);
  return throw_error(rt, E_TYPE, "%s is not an object", what);
}

static value not_callable_at(runtime *rt, const frame *f, value fn) {
  char whole[200], inner[160], text[96];
  value_text(rt, fn, true, text, sizeof text);
  if (site_text(f, whole, sizeof whole, inner, sizeof inner) && inner[0])
    return throw_error(rt, E_TYPE, "%s is not a function. (In '%s', '%s' is %s)", inner, whole, inner, text);
  return not_function(rt, fn);
}

static value not_constructor_at(runtime *rt, const frame *f, value fn) {
  char whole[200], text[96];
  value_text(rt, fn, false, text, sizeof text);
  if (site_text(f, whole, sizeof whole, NULL, 0)) return throw_error(rt, E_TYPE, "%s is not a constructor (evaluating '%s')", text, whole);
  return throw_error(rt, E_TYPE, "%s is not a constructor", text);
}

// ---- Globals through their caches: the address of the value, while the layouts it was found in stand.
static inline value *global_cached(runtime *rt, const inline_cache *ic) {
  return ic->version == rt->global_version ? ic->where : NULL;
}

// ---- Properties found on a prototype, as JavaScriptCore's inline caches find them: good while the receiver's
// shape, its prototype, and the shapes up to the holder are those cached.
static inline bool proto_cached(const object *obj, const inline_cache *ic) {
  object *p = ic->proto;
  return obj->proto == p && p->shape == ic->proto_shape &&
         (ic->holder == p || (p->proto == ic->holder && ic->holder->shape == ic->holder_shape));
}

static bool plain_for_cache(const object *o) {
  return !o->shape->dictionary && !(o->flags & O_ACCESS_HOOKS) && o->class_id != CL_PROXY &&
         o->class_id != CL_TYPED_ARRAY && o->class_id != CL_STRING;
}

// obj (plain, its own shape without name) finds name one or two prototypes up: the cache is filled; true if so.
static bool proto_cache_fill(runtime *rt, object *obj, key name, inline_cache *ic) {
  if (name == ATOM(rt, length) || name == ATOM(rt, prototype) || obj->class_id == CL_STRING) return false;
  object *p = obj->proto;
  if (!p || !plain_for_cache(p)) return false;
  int32_t e = shape_find(p->shape, name);
  object *holder = p;
  if (e < 0) {
    holder = p->proto;
    if (!holder || !plain_for_cache(holder) || (e = shape_find(holder->shape, name)) < 0) return false;
  }
  if (holder->shape->entries[e].flags & P_ACCESSOR) return false;
  ic->shape = obj->shape, ic->slot = (uint32_t)e;
  ic->proto = p, ic->proto_shape = p->shape, ic->holder = holder, ic->holder_shape = holder->shape;
  return true;
}

static void global_cache_fill(runtime *rt, key name, inline_cache *ic) {
  object *lex = rt->global_lexicals, *g = rt->global;
  ic->version = 0;
  int32_t e = shape_find(lex->shape, name);
  if (e >= 0) {
    box *x = (box *)as_cell(lex->slots[e]);
    ic->where = &x->v, ic->slot = GLOBAL_LEXICAL | (x->h.bits ? GLOBAL_READONLY : 0), ic->version = rt->global_version;
    return;
  }
  if (g->flags & O_ACCESS_HOOKS) return;
  e = shape_find(g->shape, name);
  if (e < 0) return;
  int flags = g->shape->entries[e].flags;
  if (flags & P_ACCESSOR) return;
  ic->where = &g->slots[e], ic->slot = (flags & P_WRITABLE) ? 0 : GLOBAL_READONLY, ic->version = rt->global_version;
}

// OP_CALL for compiled code: the frame's pc and sp are stored; V_EXCEPTION leaves the exception pending.
// OP_ITER_NEXT for compiled code: a built-in iterator steps here, its value and done written at sp[0] and sp[1].
// V_TRUE when done so, V_EMPTY when the iterator is not one (nothing happened), V_EXCEPTION on a throw.
value jit_iter_next(runtime *rt, value *sp) {
  if (!has_class(sp[-1], CL_NATIVE) || !((native *)as_object(sp[-1]))->step) return V_EMPTY;
  value v;
  bool done;
  if (!((native *)as_object(sp[-1]))->step(rt, sp[-2], &v, &done)) return V_EXCEPTION;
  sp[0] = v, sp[1] = make_bool(done);
  return V_TRUE;
}

value jit_call(runtime *rt, frame *f, value *sp, uint32_t n) {
  value *argv = sp - n;
  value fn = argv[-1];
  if (!is_callable(fn)) { not_callable_at(rt, f, fn); return V_EXCEPTION; }
  return call(rt, fn, argv[-2], (int)n, argv);
}

static frame *heap_frame(runtime *rt, function *fn, value this_value, int argc, value *argv, value new_target);
value async_start(runtime *rt, frame *f);
value generator_start(runtime *rt, frame *f);

static value call_function(runtime *rt, function *fn, value this_value, int argc, value *argv, value new_target) {
  code *c = fn->code;
  if ((c->flags & CODE_CLASS_CTOR) && new_target == V_UNDEFINED)
    return throw_error(rt, E_TYPE, "Cannot call a class constructor without |new|");
  if (!(c->flags & (CODE_STRICT | CODE_ARROW))) {
    if (is_nullish(this_value)) this_value = cell_value(rt->global);
    else if (!is_object(this_value)) this_value = to_object(rt, this_value);
  }
  if (c->flags & (CODE_GENERATOR | CODE_ASYNC)) {
    frame *f = heap_frame(rt, fn, this_value, argc, argv, new_target);
    if (!f) return V_EXCEPTION;
    return (c->flags & CODE_GENERATOR) ? generator_start(rt, f) : async_start(rt, f);
  }
  if (!stack_check(rt)) return V_EXCEPTION;
  size_t need = c->local_count + c->stack_size;
  if (rt->stack_top + need > rt->stack_end) return throw_error(rt, E_RANGE, "Maximum call stack size exceeded.");
  frame f;
  f.fn = fn, f.this_value = this_value, f.new_target = new_target, f.args = argv, f.argc = (uint32_t)argc;
  f.locals = rt->stack_top, f.stack = f.locals + c->local_count, f.sp = f.stack, f.pc = 0;
  f.handler_count = 0, f.delegate_phase = 0, f.resume_mode = RESUME_NEXT, f.state = FS_RUNNING, f.completion = V_UNDEFINED, f.aux = V_UNDEFINED;
  uint32_t direct = c->arg_slots < (uint32_t)argc ? c->arg_slots : (uint32_t)argc, i = 0;
  for (; i < direct; i++) f.locals[i] = argv[i];
  for (; i < c->local_count; i++) f.locals[i] = V_UNDEFINED;  // the stack slots are not cleared: see mark_roots
  rt->stack_top += need;
  handler local[8];
  f.handlers = c->handler_depth <= 8 ? local : malloc(c->handler_depth * sizeof(handler));
  f.caller = rt->current;
  rt->current = &f;
  value r = jit_ready(rt, c, false) ? jit_run(rt, &f) : interpret(rt, &f);
  rt->current = f.caller;
  rt->stack_top = f.locals;
  if (f.handlers != local) free(f.handlers);
  return r;
}

void cached_call_begin(runtime *rt, cached_call *k, value fn, value this_value) {
  k->rt = rt, k->fn = fn, k->this_value = this_value, k->prepared = false;
  if (!has_class(fn, CL_FUNCTION)) return;
  function *f = (function *)as_object(fn);
  code *c = f->code;
  if ((c->flags & (CODE_CLASS_CTOR | CODE_GENERATOR | CODE_ASYNC)) || c->handler_depth > 8) return;
  if (!(c->flags & (CODE_STRICT | CODE_ARROW))) {
    if (is_nullish(this_value)) this_value = cell_value(rt->global);
    else if (!is_object(this_value)) return;
  }
  size_t need = c->local_count + c->stack_size;
  if (rt->stack_top + need > rt->stack_end) return;
  frame *fr = (frame *)(void *)k->room;
  fr->fn = f, fr->this_value = this_value, fr->new_target = V_UNDEFINED;
  fr->locals = rt->stack_top, fr->stack = fr->locals + c->local_count, fr->handlers = k->local;
  rt->stack_top += need;
  k->c = c, k->prepared = true;
}

value cached_call_run(cached_call *k, int argc, value *argv) {
  runtime *rt = k->rt;
  if (!k->prepared) return call(rt, k->fn, k->this_value, argc, argv);
  frame *f = (frame *)(void *)k->room;
  code *c = k->c;
  f->args = argv, f->argc = (uint32_t)argc, f->sp = f->stack, f->pc = 0;
  f->handler_count = 0, f->delegate_phase = 0, f->resume_mode = RESUME_NEXT, f->state = FS_RUNNING;
  f->completion = V_UNDEFINED, f->aux = V_UNDEFINED;
  uint32_t direct = c->arg_slots < (uint32_t)argc ? c->arg_slots : (uint32_t)argc, i = 0;
  for (; i < direct; i++) f->locals[i] = argv[i];
  for (; i < c->local_count; i++) f->locals[i] = V_UNDEFINED;
  value *top = f->locals + c->local_count + c->stack_size;
  rt->stack_top = top;
  f->caller = rt->current;
  rt->current = f;
  value r = jit_ready(rt, c, false) ? jit_run(rt, f) : interpret(rt, f);
  rt->current = f->caller;
  rt->stack_top = top;
  return r;
}

void cached_call_end(cached_call *k) {
  if (k->prepared) k->rt->stack_top = ((frame *)(void *)k->room)->locals;
}

static frame *heap_frame(runtime *rt, function *fn, value this_value, int argc, value *argv, value new_target) {
  code *c = fn->code;
  size_t values = (size_t)argc + c->local_count + c->stack_size;
  size_t size = sizeof(frame) + values * sizeof(value) + c->handler_depth * sizeof(handler);
  frame *f = gc_alloc(rt, C_FRAME, size);
  f->fn = fn, f->this_value = this_value, f->new_target = new_target, f->argc = (uint32_t)argc;
  f->args = f->storage;
  memcpy(f->args, argv, (size_t)argc * sizeof(value));
  f->locals = f->args + argc, f->stack = f->locals + c->local_count, f->sp = f->stack;
  uint32_t direct = c->arg_slots < (uint32_t)argc ? c->arg_slots : (uint32_t)argc, i = 0;
  for (; i < direct; i++) f->locals[i] = argv[i];
  for (; i < c->local_count + c->stack_size; i++) f->locals[i] = V_UNDEFINED;
  f->handlers = (handler *)(f->stack + c->stack_size);
  f->state = FS_RUNNING, f->completion = V_UNDEFINED, f->aux = V_UNDEFINED;
  return f;
}

void frame_mark(runtime *rt, frame *f) {
  if (f->fn) gc_mark_cell(rt, &f->fn->o.h);
  gc_mark_value(rt, f->this_value), gc_mark_value(rt, f->new_target);
  gc_mark_value(rt, f->completion), gc_mark_value(rt, f->aux);
  if (!f->fn) return;
  code *c = f->fn->code;
  size_t values = (size_t)f->argc + c->local_count + c->stack_size;
  for (size_t i = 0; i < values; i++) gc_mark_value(rt, f->storage[i]);
}

// Resumes a heap frame: `v` is what the suspended yield or await receives, or what it throws or returns.
value frame_resume(runtime *rt, frame *f, value v, int mode) {
  int state = f->state;
  f->resume_mode = mode;
  if (state == FS_DELEGATE) {
    f->sp[-1] = v;
  } else if (mode == RESUME_NEXT) {
    if (state != FS_START) *f->sp++ = v;
  } else if (mode == RESUME_THROW) {
    throw_value(rt, v);
  } else {
    f->completion = v;
    rt->exception = V_EMPTY, rt->has_exception = true;  // the return token: passes catch blocks, runs finally ones
  }
  f->state = FS_RUNNING;
  if (!stack_check(rt)) return V_EXCEPTION;
  f->caller = rt->current;
  rt->current = f;
  value r = interpret(rt, f);
  rt->current = f->caller;
  if (f->state == FS_RUNNING) f->state = FS_DONE;
  return r;
}

value call(runtime *rt, value fn, value this_value, int argc, value *argv) {
  if (!is_object(fn)) return not_function(rt, fn);
  object *o = as_object(fn);
  switch (o->class_id) {
  case CL_FUNCTION: return call_function(rt, (function *)o, this_value, argc, argv, V_UNDEFINED);
  case CL_NATIVE:
    if (!stack_check(rt)) return V_EXCEPTION;
    return ((native *)o)->call(rt, this_value, argc, argv, fn, V_UNDEFINED);
  case CL_BOUND: {
    bound *b = (bound *)o;
    if (!b->argc) return call(rt, b->target, b->this_value, argc, argv);
    value local[16];
    size_t n = b->argc + (size_t)argc;
    value *all = n <= 16 ? local : malloc(n * sizeof(value));
    memcpy(all, b->argv, b->argc * sizeof(value));
    memcpy(all + b->argc, argv, (size_t)argc * sizeof(value));
    root_range range;
    if (all != local) gc_push_roots(rt, &range, all, n);
    value r = call(rt, b->target, b->this_value, (int)n, all);
    if (all != local) gc_pop_roots(rt, &range), free(all);
    return r;
  }
  case CL_PROXY: return proxy_call(rt, o, this_value, argc, argv);
  case CL_API:
    if (rt->api_call && (o->flags & O_CALLABLE)) return rt->api_call(rt, o, this_value, argc, argv, V_UNDEFINED);
    break;
  }
  return not_function(rt, fn);
}

value construct(runtime *rt, value fn, int argc, value *argv, value new_target) {
  if (!is_constructor(fn)) {
    char text[96];
    utf8_of(rt, describe(rt, fn), text, sizeof text);
    return throw_error(rt, E_TYPE, "%s is not a constructor", text);
  }
  object *o = as_object(fn);
  switch (o->class_id) {
  case CL_FUNCTION: {
    function *f = (function *)o;
    value this_value = V_UNINIT;
    if (!(f->code->flags & CODE_DERIVED)) {
      object *proto = proto_from_ctor(rt, new_target, I_ObjectPrototype);
      if (!proto) return V_EXCEPTION;
      this_value = obj_new_proto(rt, proto);
    }
    value r = call_function(rt, f, this_value, argc, argv, new_target);
    if (r == V_EXCEPTION || is_object(r)) return r;
    return this_value;
  }
  case CL_NATIVE:
    if (!stack_check(rt)) return V_EXCEPTION;
    return ((native *)o)->call(rt, V_UNDEFINED, argc, argv, fn, new_target);
  case CL_BOUND: {
    bound *b = (bound *)o;
    if (new_target == fn) new_target = b->target;
    value local[16];
    size_t n = b->argc + (size_t)argc;
    value *all = n <= 16 ? local : malloc(n * sizeof(value));
    memcpy(all, b->argv, b->argc * sizeof(value));
    memcpy(all + b->argc, argv, (size_t)argc * sizeof(value));
    root_range range;
    if (all != local) gc_push_roots(rt, &range, all, n);
    value r = construct(rt, b->target, (int)n, all, new_target);
    if (all != local) gc_pop_roots(rt, &range), free(all);
    return r;
  }
  case CL_PROXY: return proxy_construct(rt, o, argc, argv, new_target);
  case CL_API:
    if (rt->api_call) return rt->api_call(rt, o, V_UNDEFINED, argc, argv, new_target);
    break;
  }
  return throw_error(rt, E_TYPE, "not a constructor");
}

value call_method(runtime *rt, value obj, key k, int argc, value *argv) {
  value fn = obj_get(rt, obj, k);
  if (fn == V_EXCEPTION) return fn;
  return call(rt, fn, obj, argc, argv);
}

value run_script(runtime *rt, value code_value, value this_value) {
  code *c = (code *)as_cell(code_value);
  value fn = closure_new(rt, c, NULL, V_UNDEFINED);
  return call_function(rt, (function *)as_object(fn), this_value, 0, NULL, V_UNDEFINED);
}

// ---- Helpers for the loop.
// Appends every value an iterable yields to array `a`.
static bool spread_into(runtime *rt, object *a, value iterable) {
  if (has_class(iterable, CL_ARRAY) && !(as_object(iterable)->flags & O_SPARSE)) {
    object *src = as_object(iterable);
    value m = obj_get(rt, iterable, rt->symbols[S_iterator]);
    if (m == V_EXCEPTION) return false;
    if (m == rt->intrinsics[I_ArrayProtoValues]) {
      for (uint32_t i = 0; i < src->length; i++) {
        value v = i < src->capacity ? src->elements[i] : V_EMPTY;
        if (v == V_EMPTY) {
          v = obj_get(rt, iterable, index_key(i));
          if (v == V_EXCEPTION) return false;
        }
        if (!array_push(rt, a, v)) return false;
      }
      return true;
    }
  }
  if (is_nullish(iterable)) { throw_error(rt, E_TYPE, "Spread syntax requires ...iterable not be null or undefined"); return false; }
  value method = obj_get_method(rt, iterable, rt->symbols[S_iterator]);
  if (method == V_EXCEPTION) return false;
  if (method == V_UNDEFINED) { throw_error(rt, E_TYPE, "Spread syntax requires ...iterable[Symbol.iterator] to be a function"); return false; }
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
    if (v == V_EXCEPTION || !array_push(rt, a, v)) return false;
  }
}

static value get_iterator(runtime *rt, value obj, bool async, value *next, const frame *site) {
  value method = obj_get_method(rt, obj, rt->symbols[async ? S_asyncIterator : S_iterator]);
  if (method == V_EXCEPTION) return method;
  if (method == V_UNDEFINED && async) {
    value sync_next;
    value it = get_iterator(rt, obj, false, &sync_next, site);
    if (it == V_EXCEPTION) return it;
    // The async-from-sync wrapper: a next that awaits each value. return and throw go to the sync iterator.
    value wrapper = native_new(rt, NULL, "next", 0, 0);
    extern value async_from_sync_next(runtime *, value, int, value *, value, value);
    ((native *)as_object(wrapper))->call = async_from_sync_next;
    ((native *)as_object(wrapper))->data[0] = it, ((native *)as_object(wrapper))->data[1] = sync_next;
    *next = wrapper;
    return it;
  }
  if (method == V_UNDEFINED) {
    char near[200];
    if (site && site_text(site, near, sizeof near, NULL, 0)) return throw_error(rt, E_TYPE, "undefined is not a function (near '...%s...')", near);
    return throw_error(rt, E_TYPE, "undefined is not a function");
  }
  value it = call(rt, method, obj, 0, NULL);
  if (it == V_EXCEPTION) return it;
  if (!is_object(it)) return throw_error(rt, E_TYPE, "Result of the Symbol.iterator method is not an object");
  *next = obj_get(rt, it, ATOM(rt, next));
  if (*next == V_EXCEPTION) return V_EXCEPTION;
  return it;
}

// A result object's value and done, as IteratorStep and IteratorValue read them.
static bool result_parts(runtime *rt, value r, value *v, bool *done) {
  if (!is_object(r)) { throw_error(rt, E_TYPE, "Iterator result is not an object"); return false; }
  value d = obj_get(rt, r, ATOM(rt, done));
  if (d == V_EXCEPTION) return false;
  *done = to_boolean(d);
  if (*done) { *v = V_UNDEFINED; return true; }
  *v = obj_get(rt, r, ATOM(rt, value));
  return *v != V_EXCEPTION;
}

static bool iterator_close(runtime *rt, value it) {
  value m = obj_get_method(rt, it, ATOM(rt, return_));
  if (m == V_EXCEPTION) return false;
  if (m == V_UNDEFINED) return true;
  value r = call(rt, m, it, 0, NULL);
  if (r == V_EXCEPTION) return false;
  if (!is_object(r)) { throw_error(rt, E_TYPE, "Iterator result is not an object"); return false; }
  return true;
}

// for-in: an array of [target, cursor, keys...], the enumerable string keys of the object and its prototypes.
static value for_in_start(runtime *rt, value v) {
  value e = array_new(rt, 0);
  object *a = as_object(e);
  array_push(rt, a, v), array_push(rt, a, make_int(2));
  if (is_nullish(v)) return e;
  value o = to_object(rt, v);
  if (o == V_EXCEPTION) return o;
  a->elements[0] = o;
  value seen = obj_new_proto(rt, NULL);
  for (object *p = as_object(o); p;) {
    value keys = obj_own_keys(rt, p, KEYS_STRINGS);
    if (keys == V_EXCEPTION) return keys;
    object *k = as_object(keys);
    for (uint32_t i = 0; i < k->length; i++) {
      key kk = to_key(rt, k->elements[i]);
      value pv;
      int flags = 0;
      if (obj_get_own(rt, as_object(seen), kk, &pv, &flags) == 1) continue;
      obj_define(rt, as_object(seen), kk, V_TRUE, P_DEFAULT);
      int found = obj_get_own(rt, p, kk, &pv, &flags);
      if (found < 0) return V_EXCEPTION;
      if (found && (flags & P_ENUMERABLE)) array_push(rt, a, k->elements[i]);
    }
    bool ok;
    p = get_proto(rt, p, &ok);
    if (!ok) return V_EXCEPTION;
  }
  return e;
}

static int for_in_next(runtime *rt, value e, value *out) {
  object *a = as_object(e);
  for (;;) {
    uint32_t i = (uint32_t)as_int(a->elements[1]);
    if (i >= a->length) return 0;
    a->elements[1] = make_int((int32_t)i + 1);
    value k = a->elements[i];
    int has = obj_has(rt, as_object(a->elements[0]), to_key(rt, k));
    if (has < 0) return -1;
    if (has) { *out = k; return 1; }
  }
}

// with: is the name a binding of the object (and not hidden by @@unscopables)?
static int with_has(runtime *rt, value obj, key k) {
  int has = obj_has(rt, as_object(obj), k);
  if (has <= 0) return has;
  value u = obj_get(rt, obj, rt->symbols[S_unscopables]);
  if (u == V_EXCEPTION) return -1;
  if (is_object(u)) {
    value blocked = obj_get(rt, u, k);
    if (blocked == V_EXCEPTION) return -1;
    if (to_boolean(blocked)) return 0;
  }
  return 1;
}

static value make_arguments(runtime *rt, frame *f) {
  object *o = obj_alloc(rt, CL_ARGUMENTS, as_object(rt->intrinsics[I_ObjectPrototype]), sizeof(object));
  if (f->argc) {
    elements_reserve(rt, o, f->argc);
    memcpy(o->elements, f->args, f->argc * sizeof(value));
  }
  o->length = f->argc;
  obj_define(rt, o, ATOM(rt, length), make_int((int32_t)f->argc), P_WRITABLE | P_CONFIGURABLE);
  obj_define(rt, o, rt->symbols[S_iterator], rt->intrinsics[I_ArrayProtoValues], P_WRITABLE | P_CONFIGURABLE);
  if (!(f->fn->code->flags & CODE_STRICT)) obj_define(rt, o, ATOM(rt, callee), cell_value(f->fn), P_WRITABLE | P_CONFIGURABLE);
  return cell_value(o);
}

static value private_name_text(runtime *rt, value name, char *out, size_t size) {
  symbol *s = (symbol *)as_cell(name);
  if (is_string(s->description)) utf8_of(rt, s->description, out, size);
  else snprintf(out, size, "#private");
  return V_UNDEFINED;
}

// The arithmetic and comparison operators beyond the int32 fast paths.
static value arithmetic(runtime *rt, int o, value a, value b) {
  if (o == OP_ADD) {
    a = to_primitive(rt, a, 0);
    if (a == V_EXCEPTION) return a;
    b = to_primitive(rt, b, 0);
    if (b == V_EXCEPTION) return b;
    if (is_string(a) || is_string(b)) {
      if (!is_string(a) && (a = to_string(rt, a)) == V_EXCEPTION) return a;
      if (!is_string(b) && (b = to_string(rt, b)) == V_EXCEPTION) return b;
      return str_concat(rt, a, b);
    }
  }
  a = to_numeric(rt, a);
  if (a == V_EXCEPTION) return a;
  b = to_numeric(rt, b);
  if (b == V_EXCEPTION) return b;
  if (is_bigint(a) || is_bigint(b)) {
    if (!is_bigint(a) || !is_bigint(b)) return throw_error(rt, E_TYPE, "Invalid mix of BigInt and other type in %s.", o == OP_ADD ? "addition" : "operation");
    if (o == OP_SHR) return throw_error(rt, E_TYPE, "BigInts have no unsigned right shift, use >> instead");
    return bigint_binary(rt, o, a, b);
  }
  double x = as_double(a), y = as_double(b);
  switch (o) {
  case OP_ADD: return make_number(x + y);
  case OP_SUB: return make_number(x - y);
  case OP_MUL: return make_number(x * y);
  case OP_DIV: return make_number(x / y);
  case OP_MOD: return make_number(js_mod(x, y));
  case OP_POW: {
    if (isnan(y) || ((x == 1 || x == -1) && isinf(y))) return make_double(NAN);
    return make_number(pow(x, y));
  }
  case OP_BIT_AND: return make_int(double_to_int32(x) & double_to_int32(y));
  case OP_BIT_OR: return make_int(double_to_int32(x) | double_to_int32(y));
  case OP_BIT_XOR: return make_int(double_to_int32(x) ^ double_to_int32(y));
  case OP_SHL: return make_int((int32_t)((uint32_t)double_to_int32(x) << (double_to_int32(y) & 31)));
  case OP_SAR: return make_int(double_to_int32(x) >> (double_to_int32(y) & 31));
  case OP_SHR: return make_number((double)((uint32_t)double_to_int32(x) >> (double_to_int32(y) & 31)));
  }
  return V_UNDEFINED;
}

static value increment(runtime *rt, value v, int delta) {
  if (is_int(v)) {
    int64_t r = (int64_t)as_int(v) + delta;
    if (r >= INT32_MIN && r <= INT32_MAX) return make_int((int32_t)r);
    return make_double((double)r);
  }
  v = to_numeric(rt, v);
  if (v == V_EXCEPTION) return v;
  if (is_bigint(v)) return bigint_binary(rt, delta > 0 ? OP_ADD : OP_SUB, v, bigint_from_double(rt, 1));
  return make_number(as_double(v) + delta);
}

static value get_super_base(runtime *rt, frame *f) {
  value home = f->fn->home;
  if (!is_object(home)) return throw_error(rt, E_SYNTAX, "'super' is not valid here");
  bool ok;
  object *p = get_proto(rt, as_object(home), &ok);
  if (!ok) return V_EXCEPTION;
  if (!p) return V_NULL;
  return cell_value(p);
}

static value new_private_symbol(runtime *rt, value description) {
  symbol *s = gc_alloc(rt, C_SYMBOL, sizeof(symbol));
  s->description = description, s->registered = V_EMPTY, s->is_private = true;
  return cell_value(s);
}

static value array_of_stack(runtime *rt, value *items, uint32_t n) { return array_from(rt, items, n); }

// ---- The loop.
#ifdef _MSC_VER
#define ALWAYS_INLINE __forceinline
#else
#define ALWAYS_INLINE inline __attribute__((always_inline))
#endif
static ALWAYS_INLINE value run(runtime *rt, frame *f, bool step) {
  code *c = f->fn->code;
  const uint8_t *bytes = c->bytes, *pc = bytes + f->pc;
  value *sp = f->sp, *locals = f->locals;
  const value *constants = c->constants;
  bool strict = c->flags & CODE_STRICT;
  value a, b, v, r;

#define U32() (pc += 4, rd32(pc - 4))
#define U8() (*pc++)
#define PUSH(x) (*sp++ = (x))
#define POP() (*--sp)
#define TOP() (sp[-1])
#define CHECK(x) do { if ((x) == V_EXCEPTION) goto exception; } while (0)
#define FAIL(...) do { throw_error(rt, __VA_ARGS__); goto exception; } while (0)
#define SUSPEND(state_value, result) do { f->sp = sp, f->pc = (uint32_t)(pc - bytes), f->state = (state_value); return (result); } while (0)

  if (rt->has_exception) goto exception;  // a generator resumed with throw or return
  if (f->state == FS_DELEGATE) f->state = FS_RUNNING;

  bool stepped = false;
  for (;;) {
    f->pc = (uint32_t)(pc - bytes);
    if (step) {
      if (stepped) { f->sp = sp; return V_STEP; }
      stepped = true;
    }
    int o = *pc++;
    switch (o) {
    case OP_NOP: case OP_DEBUGGER: break;
    case OP_UNDEFINED: PUSH(V_UNDEFINED); break;
    case OP_NULL_: PUSH(V_NULL); break;
    case OP_TRUE_: PUSH(V_TRUE); break;
    case OP_FALSE_: PUSH(V_FALSE); break;
    case OP_UNINIT: PUSH(V_UNINIT); break;
    case OP_EMPTY: PUSH(V_EMPTY); break;
    case OP_INT: PUSH(make_int((int32_t)U32())); break;
    case OP_CONST: case OP_TEMPLATE: PUSH(constants[U32()]); break;
    case OP_DUP: v = TOP(); PUSH(v); break;
    case OP_DUP2: a = sp[-2], b = sp[-1]; PUSH(a); PUSH(b); break;
    case OP_DROP: sp--; break;
    case OP_SWAP: v = sp[-1], sp[-1] = sp[-2], sp[-2] = v; break;
    case OP_ROT3: v = sp[-1], sp[-1] = sp[-2], sp[-2] = sp[-3], sp[-3] = v; break;
    case OP_ROT4: v = sp[-1], sp[-1] = sp[-2], sp[-2] = sp[-3], sp[-3] = sp[-4], sp[-4] = v; break;
    case OP_OVER: v = sp[-2]; PUSH(v); break;
    case OP_ARG: { uint32_t i = U32(); PUSH(i < f->argc ? f->args[i] : V_UNDEFINED); break; }
    case OP_REST: {
      uint32_t i = U32();
      PUSH(array_of_stack(rt, f->args + (i < f->argc ? i : f->argc), i < f->argc ? f->argc - i : 0));
      break;
    }
    case OP_GET_LOCAL: PUSH(locals[U32()]); break;
    case OP_SET_LOCAL: locals[U32()] = TOP(); break;
    case OP_GET_LOCAL_CHECK:
      v = locals[U32()];
      if (v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
      PUSH(v);
      break;
    case OP_SET_LOCAL_CHECK: {
      uint32_t i = U32();
      if (locals[i] == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
      locals[i] = TOP();
      break;
    }
    case OP_BOX_LOCAL: { uint32_t i = U32(); locals[i] = cell_value(box_new(rt, locals[i])); break; }
    case OP_NEW_BOX: { uint32_t i = U32(); v = POP(); locals[i] = cell_value(box_new(rt, v)); break; }
    case OP_GET_BOX: PUSH(((box *)as_cell(locals[U32()]))->v); break;
    case OP_SET_BOX: case OP_INIT_BOX: ((box *)as_cell(locals[U32()]))->v = TOP(); break;
    case OP_GET_BOX_CHECK:
      v = ((box *)as_cell(locals[U32()]))->v;
      if (v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
      PUSH(v);
      break;
    case OP_SET_BOX_CHECK: {
      box *x = (box *)as_cell(locals[U32()]);
      if (x->v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
      x->v = TOP();
      break;
    }
    case OP_GET_CAPTURE: PUSH(f->fn->boxes[U32()]->v); break;
    case OP_SET_CAPTURE: case OP_INIT_CAPTURE: f->fn->boxes[U32()]->v = TOP(); break;
    case OP_GET_CAPTURE_CHECK:
      v = f->fn->boxes[U32()]->v;
      if (v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
      PUSH(v);
      break;
    case OP_SET_CAPTURE_CHECK: {
      box *x = f->fn->boxes[U32()];
      if (x->v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
      x->v = TOP();
      break;
    }
    case OP_CONST_ERROR: {
      U32();
      FAIL(E_TYPE, "Attempted to assign to readonly property.");
    }

    // ---- Globals.
    case OP_GET_GLOBAL: case OP_TYPEOF_GLOBAL: {
      uint32_t k = U32();
      inline_cache *ic = &c->caches[U32()];
      key name = constant_key(rt, c, k);
      value *at = global_cached(rt, ic);
      if (at && *at != V_UNINIT) { PUSH(*at); break; }
      global_cache_fill(rt, name, ic);
      int flags;
      if (obj_get_own(rt, rt->global_lexicals, name, &v, &flags) == 1) {
        v = ((box *)as_cell(v))->v;
        if (v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
        PUSH(v);
        break;
      }
      int found = obj_get_own(rt, rt->global, name, &v, &flags);
      if (found < 0) goto exception;
      if (found && !(flags & P_ACCESSOR) && !(rt->global->flags & O_ACCESS_HOOKS)) { PUSH(v); break; }
      found = obj_has(rt, rt->global, name);
      if (found < 0) goto exception;
      if (!found) {
        if (o == OP_TYPEOF_GLOBAL) { PUSH(V_UNDEFINED); break; }
        char text[96];
        utf8_of(rt, constants[k], text, sizeof text);
        FAIL(E_REFERENCE, "Can't find variable: %s", text);
      }
      v = obj_get(rt, cell_value(rt->global), name);
      CHECK(v);
      PUSH(v);
      break;
    }
    case OP_SET_GLOBAL: {
      uint32_t k = U32();
      inline_cache *ic = &c->caches[U32()];
      key name = constant_key(rt, c, k);
      value *at = global_cached(rt, ic);
      if (at && *at != V_UNINIT && !(ic->slot & GLOBAL_READONLY)) { *at = TOP(); break; }
      global_cache_fill(rt, name, ic);
      int flags;
      if (obj_get_own(rt, rt->global_lexicals, name, &v, &flags) == 1) {
        box *x = (box *)as_cell(v);
        if (x->v == V_UNINIT) FAIL(E_REFERENCE, "Cannot access uninitialized variable.");
        if (x->h.bits) FAIL(E_TYPE, "Attempted to assign to readonly property.");
        x->v = TOP();
        break;
      }
      if (strict) {
        int found = obj_has(rt, rt->global, name);
        if (found < 0) goto exception;
        if (!found) {
          char text[96];
          utf8_of(rt, constants[k], text, sizeof text);
          FAIL(E_REFERENCE, "Can't find variable: %s", text);
        }
      }
      if (!obj_set(rt, cell_value(rt->global), name, TOP(), strict) && rt->has_exception) goto exception;
      break;
    }
    case OP_DECLARE_VAR: {
      key name = constant_key(rt, c, U32());
      int found = obj_has_own(rt, rt->global, name);
      if (found < 0) goto exception;
      if (!found) obj_define(rt, rt->global, name, V_UNDEFINED, P_WRITABLE | P_ENUMERABLE);
      break;
    }
    case OP_DECLARE_FUNCTION: {
      key name = constant_key(rt, c, U32());
      v = POP();
      if (!obj_define(rt, rt->global, name, v, P_WRITABLE | P_ENUMERABLE)) goto exception;
      break;
    }
    case OP_DECLARE_LEX: {
      uint32_t k = U32();
      int is_const = U8();
      key name = constant_key(rt, c, k);
      int flags;
      if (obj_get_own(rt, rt->global_lexicals, name, &v, &flags) == 1) {
        char text[96];
        utf8_of(rt, constants[k], text, sizeof text);
        FAIL(E_SYNTAX, "Can't create duplicate variable: '%s'", text);
      }
      box *x = box_new(rt, V_UNINIT);
      x->h.bits = (uint16_t)is_const;
      obj_define(rt, rt->global_lexicals, name, cell_value(x), P_WRITABLE);
      break;
    }
    case OP_INIT_LEX: {
      key name = constant_key(rt, c, U32());
      int flags;
      if (obj_get_own(rt, rt->global_lexicals, name, &v, &flags) == 1) ((box *)as_cell(v))->v = TOP();
      break;
    }
    case OP_GLOBAL_OBJECT: PUSH(cell_value(rt->global)); break;

    // ---- Properties.
    case OP_GET_FIELD: {
      uint32_t k = U32();
      inline_cache *ic = &c->caches[U32()];
      a = TOP();
      if (is_object(a) && as_object(a)->shape == ic->shape) {
        object *obj = as_object(a);
        if (!ic->holder) { TOP() = obj->slots[ic->slot]; break; }
        if (proto_cached(obj, ic)) { TOP() = ic->holder->slots[ic->slot]; break; }
      }
      key name = constant_key(rt, c, k);
      if (is_object(a) && !key_is_index(name)) {
        object *obj = as_object(a);
        if (obj->class_id == CL_TYPED_ARRAY && name == ATOM(rt, length) && obj->shape == rt->empty_shapes[0]) {
          typed_object *ta = (typed_object *)obj;
          buffer_object *bo = (buffer_object *)as_object(ta->buffer);
          if (!ta->tracking && !bo->detached && ta->fixed_length <= INT32_MAX) {
            TOP() = make_int((int32_t)ta->fixed_length);
            break;
          }
        }
        if (!obj->shape->dictionary && !(obj->flags & (O_ACCESS_HOOKS | O_LAZY_PROTOTYPE)) && obj->class_id != CL_PROXY) {
          int32_t e = shape_find(obj->shape, name);
          if (e >= 0 && !(obj->shape->entries[e].flags & P_ACCESSOR)) {
            ic->shape = obj->shape, ic->slot = (uint32_t)e, ic->holder = NULL;
            TOP() = obj->slots[e];
            break;
          }
          if (e < 0 && proto_cache_fill(rt, obj, name, ic)) { TOP() = ic->holder->slots[ic->slot]; break; }
        }
      }
      if (is_nullish(a)) { not_object_at(rt, f, a); goto exception; }
      v = obj_get(rt, a, name);
      CHECK(v);
      TOP() = v;
      break;
    }
    case OP_SET_FIELD: {
      uint32_t k = U32();
      inline_cache *ic = &c->caches[U32()];
      a = sp[-2], v = sp[-1];
      if (is_object(a) && as_object(a)->shape == ic->shape && (as_object(a)->shape->entries[ic->slot].flags & P_WRITABLE)) {
        as_object(a)->slots[ic->slot] = v;
        sp[-2] = v, sp--;
        break;
      }
      key name = constant_key(rt, c, k);
      if (is_nullish(a)) { not_object_at(rt, f, a); goto exception; }
      if (!obj_set(rt, a, name, v, strict) && rt->has_exception) goto exception;
      if (is_object(a) && !key_is_index(name)) {
        object *obj = as_object(a);
        if (!obj->shape->dictionary && !(obj->flags & O_ACCESS_HOOKS) && obj->class_id != CL_PROXY) {
          int32_t e = shape_find(obj->shape, name);
          if (e >= 0 && (obj->shape->entries[e].flags & (P_ACCESSOR | P_WRITABLE)) == P_WRITABLE) ic->shape = obj->shape, ic->slot = (uint32_t)e;
        }
      }
      sp[-2] = v, sp--;
      break;
    }
    case OP_GET_ELEM: {
      a = sp[-2], b = sp[-1];
      if (is_int(b) && as_int(b) >= 0) {
        if (has_class(a, CL_ARRAY)) {
          object *arr = as_object(a);
          uint32_t i = (uint32_t)as_int(b);
          if (i < arr->length && i < arr->capacity && arr->elements[i] != V_EMPTY && !(arr->flags & O_SPARSE)) {
            sp[-2] = arr->elements[i], sp--;
            break;
          }
        } else if (has_class(a, CL_TYPED_ARRAY)) {
          typed_object *ta = (typed_object *)as_object(a);
          uint32_t i = (uint32_t)as_int(b);
          if (!ta->tracking && (ta->kind == TA_UINT8 || ta->kind == TA_UINT8C) && i < ta->fixed_length) {
            buffer_object *bo = (buffer_object *)as_object(ta->buffer);
            if (!bo->detached) {
              sp[-2] = make_int(bo->data[ta->offset + i]), sp--;
              break;
            }
          }
        }
      }
      if (is_nullish(a)) { not_object_at(rt, f, a); goto exception; }
      key k = to_key(rt, b);
      if (k == KEY_NONE) goto exception;
      v = obj_get(rt, a, k);
      CHECK(v);
      sp[-2] = v, sp--;
      break;
    }
    case OP_SET_ELEM: {
      a = sp[-3], b = sp[-2], v = sp[-1];
      if (is_int(b) && as_int(b) >= 0) {
        if (has_class(a, CL_ARRAY)) {
          object *arr = as_object(a);
          uint32_t i = (uint32_t)as_int(b);
          if (!(arr->flags & (O_SPARSE | O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS)) && i < arr->length && i < arr->capacity && arr->elements[i] != V_EMPTY) {
            arr->elements[i] = v;
            sp[-3] = v, sp -= 2;
            break;
          }
        } else if (is_int(v) && has_class(a, CL_TYPED_ARRAY)) {
          typed_object *ta = (typed_object *)as_object(a);
          uint32_t i = (uint32_t)as_int(b);
          if (!ta->tracking && ta->kind == TA_UINT8 && i < ta->fixed_length) {
            buffer_object *bo = (buffer_object *)as_object(ta->buffer);
            if (!bo->detached) {
              bo->data[ta->offset + i] = (uint8_t)as_int(v);
              sp[-3] = v, sp -= 2;
              break;
            }
          }
        }
      }
      if (is_nullish(a)) { not_object_at(rt, f, a); goto exception; }
      key k = to_key(rt, b);
      if (k == KEY_NONE) goto exception;
      if (!obj_set(rt, a, k, v, strict) && rt->has_exception) goto exception;
      sp[-3] = v, sp -= 2;
      break;
    }
    case OP_DEFINE_FIELD: {
      uint32_t k = U32();
      inline_cache *ic = &c->caches[U32()];
      v = POP();
      object *obj = as_object(TOP());
      // The transition this site made before: the same shape gains the same property at the same slot.
      if (obj->shape == ic->shape && ic->to && ic->slot < obj->slot_capacity) {
        obj->slots[ic->slot] = v, obj->shape = ic->to;
        break;
      }
      key name = constant_key(rt, c, k);
      shape *from = obj->shape;
      if (!obj_define(rt, obj, name, v, P_DEFAULT)) FAIL(E_TYPE, "Cannot define property");
      shape *to = obj->shape;
      if (obj->class_id == CL_OBJECT && !(obj->flags & (O_WATCHED | O_ACCESS_HOOKS)) && (obj->flags & O_EXTENSIBLE) &&
          !key_is_index(name) && !from->dictionary && to != from && !to->dictionary && to->parent == from &&
          to->added == name && to->added_flags == P_DEFAULT)
        ic->shape = from, ic->to = to, ic->slot = from->count, ic->holder = NULL;
      break;
    }
    case OP_DEFINE_ELEM: {
      int name_it = U8();
      v = POP(), b = POP();
      key k = to_key(rt, b);
      if (k == KEY_NONE) goto exception;
      if (name_it && is_object(v)) set_function_name(rt, as_object(v), k, NULL);
      if (!obj_define(rt, as_object(TOP()), k, v, P_DEFAULT)) FAIL(E_TYPE, "Cannot define property");
      break;
    }
    case OP_DEFINE_METHOD: case OP_DEFINE_METHOD_ELEM: {
      key k = o == OP_DEFINE_METHOD ? constant_key(rt, c, U32()) : KEY_NONE;
      int kind = U8();
      value fn = POP();
      if (o == OP_DEFINE_METHOD_ELEM) {
        b = POP();
        k = to_key(rt, b);
        if (k == KEY_NONE) goto exception;
        set_function_name(rt, as_object(fn), k, (kind & 3) == 1 ? "get" : (kind & 3) == 2 ? "set" : NULL);
      }
      object *target = as_object(TOP());
      ((function *)as_object(fn))->home = TOP();
      int enumerable = (kind & 4) ? 0 : P_ENUMERABLE;
      if ((kind & 3) == 0) {
        obj_define(rt, target, k, fn, P_WRITABLE | P_CONFIGURABLE | enumerable);
      } else {
        value getter = V_UNDEFINED, setter = V_UNDEFINED, old;
        int flags;
        if (obj_get_own(rt, target, k, &old, &flags) == 1 && (flags & P_ACCESSOR)) {
          getter = ((accessor *)as_cell(old))->getter, setter = ((accessor *)as_cell(old))->setter;
        }
        if ((kind & 3) == 1) getter = fn;
        else setter = fn;
        obj_define_accessor(rt, target, k, getter, setter, P_CONFIGURABLE | enumerable);
      }
      break;
    }
    case OP_COPY_DATA: {
      uint32_t n = U32();
      value *excluded = sp - n;
      value source = sp[-(int)n - 1];
      value target = sp[-(int)n - 2];
      if (!is_nullish(source)) {
        value from = to_object(rt, source);
        CHECK(from);
        value keys = obj_own_keys(rt, as_object(from), KEYS_STRINGS | KEYS_SYMBOLS);
        CHECK(keys);
        object *ks = as_object(keys);
        for (uint32_t i = 0; i < ks->length; i++) {
          key k = to_key(rt, ks->elements[i]);
          bool skip = false;
          for (uint32_t x = 0; x < n && !skip; x++) if (to_key(rt, excluded[x]) == k) skip = true;
          if (skip) continue;
          int flags;
          int found = obj_get_own(rt, as_object(from), k, &v, &flags);
          if (found < 0) goto exception;
          if (!found || !(flags & P_ENUMERABLE)) continue;
          v = obj_get(rt, from, k);
          CHECK(v);
          obj_define(rt, as_object(target), k, v, P_DEFAULT);
        }
      }
      sp -= n + 1;
      break;
    }
    case OP_SET_PROTO:
      v = POP();
      if (is_object(v) || v == V_NULL) obj_set_proto(rt, as_object(TOP()), v == V_NULL ? NULL : as_object(v), false);
      break;
    case OP_DELETE_FIELD: case OP_DELETE_ELEM: {
      key k;
      if (o == OP_DELETE_FIELD) k = constant_key(rt, c, U32());
      else {
        b = POP();
        if (is_nullish(TOP())) FAIL(E_TYPE, "Cannot convert undefined or null to object");
        k = to_key(rt, b);
        if (k == KEY_NONE) goto exception;
      }
      a = to_object(rt, TOP());
      CHECK(a);
      int r2 = obj_delete(rt, as_object(a), k, strict);
      if (r2 < 0) goto exception;
      TOP() = make_bool(r2);
      break;
    }
    case OP_GET_SUPER: {
      value base = get_super_base(rt, f);
      CHECK(base);
      key k = to_key(rt, sp[-1]);
      if (k == KEY_NONE) goto exception;
      if (base == V_NULL) FAIL(E_TYPE, "Cannot read properties of null");
      v = obj_get_with(rt, as_object(base), k, sp[-2]);
      CHECK(v);
      sp[-2] = v, sp--;
      break;
    }
    case OP_SET_SUPER: {
      value base = get_super_base(rt, f);
      CHECK(base);
      key k = to_key(rt, sp[-2]);
      if (k == KEY_NONE) goto exception;
      if (base == V_NULL) FAIL(E_TYPE, "Cannot set properties of null");
      bool ok = true;
      if (!obj_set_with(rt, as_object(base), k, sp[-1], sp[-3], strict, &ok) && rt->has_exception) goto exception;
      sp[-3] = sp[-1], sp -= 2;
      break;
    }
    case OP_GET_PRIVATE: case OP_SET_PRIVATE: {
      bool set = o == OP_SET_PRIVATE;
      value obj = set ? sp[-3] : sp[-2], name = set ? sp[-2] : sp[-1];
      char text[96];
      int flags = 0;
      int found = is_object(obj) ? obj_get_own(rt, as_object(obj), name, &v, &flags) : 0;
      if (found < 0) goto exception;
      if (!found) {
        private_name_text(rt, name, text, sizeof text);
        FAIL(E_TYPE, "Cannot %s private member %s %s an object whose class did not declare it", set ? "write" : "read", text, set ? "to" : "from");
      }
      if (!set) {
        if (flags & P_ACCESSOR) {
          value getter = ((accessor *)as_cell(v))->getter;
          if (getter == V_UNDEFINED) { private_name_text(rt, name, text, sizeof text); FAIL(E_TYPE, "'%s' was defined without a getter", text); }
          v = call(rt, getter, obj, 0, NULL);
          CHECK(v);
        }
        sp[-2] = v, sp--;
      } else {
        value nv = sp[-1];
        if (flags & P_ACCESSOR) {
          value setter = ((accessor *)as_cell(v))->setter;
          if (setter == V_UNDEFINED) { private_name_text(rt, name, text, sizeof text); FAIL(E_TYPE, "'%s' was defined without a setter", text); }
          r = call(rt, setter, obj, 1, &nv);
          CHECK(r);
        } else if (!(flags & P_WRITABLE)) {
          private_name_text(rt, name, text, sizeof text);
          FAIL(E_TYPE, "Cannot assign to private method %s", text);
        } else {
          obj_define(rt, as_object(obj), name, nv, flags);
        }
        sp[-3] = nv, sp -= 2;
      }
      break;
    }
    case OP_DEFINE_PRIVATE: case OP_DEFINE_PRIVATE_ACCESSOR: {
      int kind = o == OP_DEFINE_PRIVATE_ACCESSOR ? U8() : 0;
      value obj = sp[-3], name = sp[-2], fn = sp[-1];
      int flags = 0;
      int found = obj_get_own(rt, as_object(obj), name, &v, &flags);
      if (found < 0) goto exception;
      if (!kind) {
        if (found) {
          char text[96];
          private_name_text(rt, name, text, sizeof text);
          FAIL(E_TYPE, "Cannot initialize %s twice on the same object", text);
        }
        bool method = is_object(fn) && has_class(fn, CL_FUNCTION) && (((function *)as_object(fn))->code->flags & CODE_METHOD) &&
                      !(((function *)as_object(fn))->code->flags & CODE_ARROW);
        obj_define(rt, as_object(obj), name, fn, method ? 0 : P_WRITABLE);
      } else {
        value getter = V_UNDEFINED, setter = V_UNDEFINED;
        if (found && (flags & P_ACCESSOR)) getter = ((accessor *)as_cell(v))->getter, setter = ((accessor *)as_cell(v))->setter;
        if (kind == 1) getter = fn;
        else setter = fn;
        obj_define_accessor(rt, as_object(obj), name, getter, setter, 0);
      }
      sp -= 2;
      break;
    }
    case OP_PRIVATE_IN: {
      a = sp[-2], b = sp[-1];
      if (!is_object(b)) FAIL(E_TYPE, "Cannot use 'in' operator to search for a private field in a non-object");
      int flags;
      int found = obj_get_own(rt, as_object(b), a, &v, &flags);
      if (found < 0) goto exception;
      sp[-2] = make_bool(found), sp--;
      break;
    }
    case OP_NEW_PRIVATE: PUSH(new_private_symbol(rt, constants[U32()])); break;

    // ---- Calls.
    case OP_CALL: {
      uint32_t n = U32();
      value *argv = sp - n;
      value fn = argv[-1], this_value = argv[-2];
      if (!is_callable(fn)) { not_callable_at(rt, f, fn); goto exception; }
      r = call(rt, fn, this_value, (int)n, argv);
      CHECK(r);
      sp -= n + 2;
      PUSH(r);
      break;
    }
    case OP_CALL_SPREAD: {
      object *arr = as_object(sp[-1]);
      if (!is_callable(sp[-2])) { not_callable_at(rt, f, sp[-2]); goto exception; }
      r = call(rt, sp[-2], sp[-3], (int)arr->length, arr->elements);
      CHECK(r);
      sp -= 3;
      PUSH(r);
      break;
    }
    case OP_NEW: {
      uint32_t n = U32();
      value *argv = sp - n;
      value fn = argv[-1];
      if (!is_constructor(fn)) { not_constructor_at(rt, f, fn); goto exception; }
      r = construct(rt, fn, (int)n, argv, fn);
      CHECK(r);
      sp -= n + 1;
      PUSH(r);
      break;
    }
    case OP_NEW_SPREAD: {
      object *arr = as_object(sp[-1]);
      if (!is_constructor(sp[-2])) { not_constructor_at(rt, f, sp[-2]); goto exception; }
      r = construct(rt, sp[-2], (int)arr->length, arr->elements, sp[-2]);
      CHECK(r);
      sp -= 2;
      PUSH(r);
      break;
    }
    case OP_SUPER_CALL: case OP_SUPER_CALL_SPREAD: {
      uint32_t n;
      value *argv;
      if (o == OP_SUPER_CALL) n = U32(), argv = sp - n;
      else n = as_object(sp[-1])->length, argv = as_object(sp[-1])->elements;
      value *base = o == OP_SUPER_CALL ? sp - n : sp - 1;
      value callee = base[-2], new_target = base[-1];
      bool ok;
      object *parent = get_proto(rt, as_object(callee), &ok);
      if (!ok) goto exception;
      if (!parent || !is_constructor(cell_value(parent))) FAIL(E_TYPE, "Super constructor is not a constructor");
      r = construct(rt, cell_value(parent), (int)n, argv, new_target);
      CHECK(r);
      sp = base - 2;
      PUSH(r);
      break;
    }
    case OP_RETURN: v = POP(); f->sp = sp; return v;
    case OP_RETURN_UNDEFINED: f->sp = sp; return V_UNDEFINED;

    // ---- Jumps.
    case OP_JUMP: {
      int32_t d = (int32_t)U32();
      pc += d;
      // A hot loop moves into compiled code at its backward jump: the frame goes on there from this pc.
      if (d < 0 && !step && f->state == FS_RUNNING && jit_ready(rt, c, true)) {
        f->pc = (uint32_t)(pc - bytes), f->sp = sp;
        return jit_run(rt, f);
      }
      break;
    }
    case OP_JUMP_FALSE: { int32_t d = (int32_t)U32(); v = POP(); if (!to_boolean(v)) pc += d; break; }
    case OP_JUMP_TRUE: { int32_t d = (int32_t)U32(); v = POP(); if (to_boolean(v)) pc += d; break; }
    case OP_JUMP_FALSE_KEEP: { int32_t d = (int32_t)U32(); if (!to_boolean(TOP())) pc += d; else sp--; break; }
    case OP_JUMP_TRUE_KEEP: { int32_t d = (int32_t)U32(); if (to_boolean(TOP())) pc += d; else sp--; break; }
    case OP_JUMP_NULLISH: { int32_t d = (int32_t)U32(); v = POP(); if (is_nullish(v)) pc += d; break; }
    case OP_JUMP_NOT_NULLISH_KEEP: { int32_t d = (int32_t)U32(); if (!is_nullish(TOP())) pc += d; else sp--; break; }
    case OP_JUMP_UNDEFINED: { int32_t d = (int32_t)U32(); v = POP(); if (v == V_UNDEFINED) pc += d; break; }

    // ---- Exceptions.
    case OP_TRY: {
      int kind = U8();
      int32_t d = (int32_t)U32();
      handler *h = &f->handlers[f->handler_count++];
      h->catch_pc = (uint32_t)(pc - bytes) + (uint32_t)d, h->stack_depth = (uint32_t)(sp - f->stack), h->kind = (uint32_t)kind;
      break;
    }
    case OP_END_TRY: f->handler_count--; break;
    case OP_THROW:
      v = POP();
      if (v == V_EMPTY) rt->exception = V_EMPTY, rt->has_exception = true;  // a generator's return, passing on
      else throw_value(rt, v);
      goto exception;
    case OP_THROW_ERROR: {
      uint32_t k = U32();
      int kind = U8();
      char text[256];
      utf8_of(rt, constants[k], text, sizeof text);
      FAIL(kind, "%s", text);
    }
    case OP_CHECK_RETURN: {
      value this_value = POP();
      v = TOP();
      if (is_object(v)) break;
      if (v != V_UNDEFINED) FAIL(E_TYPE, "Cannot return a non-object type in the constructor");
      if (this_value == V_UNINIT) FAIL(E_REFERENCE, "'super()' must be called in derived constructor before accessing |this| or returning non-object.");
      TOP() = this_value;
      break;
    }
    case OP_CHECK_THIS:
      if (TOP() == V_UNINIT) FAIL(E_REFERENCE, "'super()' must be called in derived constructor before accessing |this| or returning non-object.");
      break;
    case OP_THIS_CHECK_UNINIT:
      v = POP();
      if (v != V_UNINIT) FAIL(E_REFERENCE, "'super()' can't be called more than once in a constructor.");
      break;

    // ---- Operators.
    case OP_ADD:
      a = sp[-2], b = sp[-1];
      if (is_int(a) && is_int(b)) {
        int64_t s = (int64_t)as_int(a) + as_int(b);
        sp[-2] = (s >= INT32_MIN && s <= INT32_MAX) ? make_int((int32_t)s) : make_double((double)s);
      } else if (is_number(a) && is_number(b)) {
        sp[-2] = make_number(as_double(a) + as_double(b));
      } else if (is_string(a) && is_string(b)) {
        sp[-2] = str_concat(rt, a, b);
      } else {
        v = arithmetic(rt, o, a, b);
        CHECK(v);
        sp[-2] = v;
      }
      sp--;
      break;
    case OP_SUB:
      a = sp[-2], b = sp[-1];
      if (is_int(a) && is_int(b)) {
        int64_t s = (int64_t)as_int(a) - as_int(b);
        sp[-2] = (s >= INT32_MIN && s <= INT32_MAX) ? make_int((int32_t)s) : make_double((double)s);
      } else if (is_number(a) && is_number(b)) {
        sp[-2] = make_number(as_double(a) - as_double(b));
      } else {
        v = arithmetic(rt, o, a, b);
        CHECK(v);
        sp[-2] = v;
      }
      sp--;
      break;
    case OP_MUL: case OP_DIV: case OP_MOD: case OP_POW: case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR:
    case OP_SHL: case OP_SAR: case OP_SHR:
      a = sp[-2], b = sp[-1];
      if (is_int(a) && is_int(b)) {
        int32_t x = as_int(a), y = as_int(b);
        switch (o) {
        case OP_BIT_AND: sp[-2] = make_int(x & y), sp--; continue;
        case OP_BIT_OR: sp[-2] = make_int(x | y), sp--; continue;
        case OP_BIT_XOR: sp[-2] = make_int(x ^ y), sp--; continue;
        case OP_SHL: sp[-2] = make_int((int32_t)((uint32_t)x << (y & 31))), sp--; continue;
        case OP_SAR: sp[-2] = make_int(x >> (y & 31)), sp--; continue;
        case OP_SHR: sp[-2] = make_number((double)((uint32_t)x >> (y & 31))), sp--; continue;
        case OP_MUL: sp[-2] = make_number((double)x * (double)y), sp--; continue;
        case OP_MOD:
          if (y > 0 && x >= 0) { sp[-2] = make_int(x % y), sp--; continue; }
          break;
        }
      }
      if (is_number(a) && is_number(b) && o != OP_POW) {
        double x = as_double(a), y = as_double(b);
        switch (o) {
        case OP_MUL: sp[-2] = make_number(x * y), sp--; continue;
        case OP_DIV: sp[-2] = make_number(x / y), sp--; continue;
        case OP_MOD: sp[-2] = make_number(js_mod(x, y)), sp--; continue;
        }
      }
      v = arithmetic(rt, o, a, b);
      CHECK(v);
      sp[-2] = v, sp--;
      break;
    case OP_NEG:
      a = TOP();
      if (is_int(a) && as_int(a) != 0 && as_int(a) != INT32_MIN) { TOP() = make_int(-as_int(a)); break; }
      v = to_numeric(rt, a);
      CHECK(v);
      if (is_bigint(v)) { v = bigint_negate(rt, v); CHECK(v); TOP() = v; break; }
      TOP() = make_number(-as_double(v));
      break;
    case OP_PLUS: case OP_TO_NUMERIC:
      a = TOP();
      if (is_number(a)) break;
      if (o == OP_PLUS) {
        double d;
        if (!to_number(rt, a, &d)) goto exception;
        TOP() = make_number(d);
      } else {
        v = to_numeric(rt, a);
        CHECK(v);
        TOP() = v;
      }
      break;
    case OP_NOT: TOP() = make_bool(!to_boolean(TOP())); break;
    case OP_BIT_NOT:
      a = TOP();
      if (is_int(a)) { TOP() = make_int(~as_int(a)); break; }
      v = to_numeric(rt, a);
      CHECK(v);
      if (is_bigint(v)) {
        v = bigint_negate(rt, v);
        CHECK(v);
        v = bigint_binary(rt, OP_SUB, v, bigint_from_double(rt, 1));
        CHECK(v);
        TOP() = v;
        break;
      }
      TOP() = make_int(~double_to_int32(as_double(v)));
      break;
    case OP_TYPEOF: TOP() = type_of(rt, TOP()); break;
    case OP_INC: case OP_DEC:
      v = increment(rt, TOP(), o == OP_INC ? 1 : -1);
      CHECK(v);
      TOP() = v;
      break;
    case OP_EQ: case OP_NE: {
      a = sp[-2], b = sp[-1];
      int eq = (is_int(a) && is_int(b)) ? a == b : loose_equal(rt, a, b);
      if (eq < 0) goto exception;
      sp[-2] = make_bool(o == OP_EQ ? eq : !eq), sp--;
      break;
    }
    case OP_SEQ: sp[-2] = make_bool(strict_equal(sp[-2], sp[-1])), sp--; break;
    case OP_SNE: sp[-2] = make_bool(!strict_equal(sp[-2], sp[-1])), sp--; break;
    case OP_LT: case OP_GT: case OP_LE: case OP_GE: {
      a = sp[-2], b = sp[-1];
      bool result;
      if (is_int(a) && is_int(b)) {
        int32_t x = as_int(a), y = as_int(b);
        result = o == OP_LT ? x < y : o == OP_GT ? x > y : o == OP_LE ? x <= y : x >= y;
      } else if (is_number(a) && is_number(b)) {
        double x = as_double(a), y = as_double(b);
        result = o == OP_LT ? x < y : o == OP_GT ? x > y : o == OP_LE ? x <= y : x >= y;
      } else {
        int lt;
        if (o == OP_LT) lt = less_than(rt, a, b, true), result = lt == 1;
        else if (o == OP_GT) lt = less_than(rt, b, a, false), result = lt == 1;
        else if (o == OP_LE) lt = less_than(rt, b, a, false), result = lt == 0;
        else lt = less_than(rt, a, b, true), result = lt == 0;
        if (lt < 0) goto exception;
      }
      sp[-2] = make_bool(result), sp--;
      break;
    }
    case OP_IN: {
      a = sp[-2], b = sp[-1];
      if (!is_object(b)) FAIL(E_TYPE, "Cannot use 'in' operator to search for a key in a non-object");
      key k = to_key(rt, a);
      if (k == KEY_NONE) goto exception;
      int has = obj_has(rt, as_object(b), k);
      if (has < 0) goto exception;
      sp[-2] = make_bool(has), sp--;
      break;
    }
    case OP_INSTANCEOF: {
      bool result;
      if (!instance_of(rt, sp[-2], sp[-1], &result)) goto exception;
      sp[-2] = make_bool(result), sp--;
      break;
    }
    case OP_TO_KEY: {
      a = TOP();
      if (is_int(a) && as_int(a) >= 0) break;
      key k = to_key(rt, a);
      if (k == KEY_NONE) goto exception;
      TOP() = k;
      break;
    }
    case OP_TO_STRING:
      if (!is_string(TOP())) {
        if (is_symbol(TOP())) FAIL(E_TYPE, "Cannot convert a symbol to a string");
        v = to_string(rt, TOP());
        CHECK(v);
        TOP() = v;
      }
      break;
    case OP_CHECK_OBJECT_COERCIBLE:
      if (is_nullish(TOP())) FAIL(E_TYPE, "Right side of assignment cannot be destructured");
      break;

    // ---- Literals.
    case OP_NEW_OBJECT: PUSH(obj_new(rt)); break;
    case OP_NEW_ARRAY: {
      uint32_t n = U32();
      v = array_of_stack(rt, sp - n, n);
      sp -= n;
      PUSH(v);
      break;
    }
    case OP_APPEND: v = POP(); if (!array_push(rt, as_object(TOP()), v)) goto exception; break;
    case OP_APPEND_SPREAD: v = POP(); if (!spread_into(rt, as_object(TOP()), v)) goto exception; break;
    case OP_APPEND_HOLE: {
      object *arr = as_object(TOP());
      if (!elements_reserve(rt, arr, arr->length + 1)) goto exception;
      arr->elements[arr->length++] = V_EMPTY;
      break;
    }
    case OP_REGEXP: { uint32_t k = U32(); v = regexp_create(rt, constants[k], constants[k + 1]); CHECK(v); PUSH(v); break; }
    case OP_CLOSURE: PUSH(make_closure(rt, f, (code *)as_cell(constants[U32()]))); break;
    case OP_CLASS: {
      code *ctor_code = (code *)as_cell(constants[U32()]);
      int heritage = U8();
      object *proto_parent = as_object(rt->intrinsics[I_ObjectPrototype]);
      object *ctor_parent = as_object(rt->intrinsics[I_FunctionPrototype]);
      if (heritage) {
        value parent = POP();
        if (parent == V_NULL) proto_parent = NULL;
        else {
          if (!is_constructor(parent)) FAIL(E_TYPE, "The superclass is not a constructor.");
          value pp = obj_get(rt, parent, ATOM(rt, prototype));
          CHECK(pp);
          if (!is_object(pp) && pp != V_NULL) FAIL(E_TYPE, "The value of the superclass's prototype property is not an object or null.");
          proto_parent = pp == V_NULL ? NULL : as_object(pp);
          ctor_parent = as_object(parent);
        }
      }
      value proto = obj_new_proto(rt, proto_parent);
      PUSH(proto);  // held while the constructor is made
      value ctor = make_closure(rt, f, ctor_code);
      object *co = as_object(ctor);
      ((function *)co)->home = proto;
      co->proto = ctor_parent;
      co->flags |= O_CLASS_CTOR | O_CONSTRUCTOR;
      co->flags &= (uint16_t)~O_LAZY_PROTOTYPE;
      obj_define(rt, co, ATOM(rt, prototype), proto, 0);
      obj_define(rt, as_object(proto), ATOM(rt, constructor), ctor, P_WRITABLE | P_CONFIGURABLE);
      sp[-1] = ctor;
      PUSH(proto);
      break;
    }
    case OP_SET_FIELDS: {
      value fn = POP();
      ((function *)as_object(fn))->home = sp[-1];
      ((function *)as_object(sp[-2]))->fields = fn;
      break;
    }
    case OP_SET_HOME: ((function *)as_object(sp[-1]))->home = sp[-2]; break;
    case OP_INIT_FIELDS: {
      value ctor = POP();
      if (has_class(ctor, CL_FUNCTION)) {
        value fields = ((function *)as_object(ctor))->fields;
        if (fields != V_EMPTY) {
          r = call(rt, fields, TOP(), 0, NULL);
          CHECK(r);
        }
      }
      break;
    }
    case OP_THIS: PUSH(f->this_value); break;
    case OP_NEW_TARGET: PUSH(f->new_target); break;
    case OP_FUNCTION_SELF: PUSH(cell_value(f->fn)); break;
    case OP_HOME: PUSH(f->fn->home); break;
    case OP_ARGUMENTS: PUSH(make_arguments(rt, f)); break;

    // ---- Iteration.
    case OP_GET_ITERATOR: case OP_GET_ASYNC_ITERATOR: {
      value next;
      v = get_iterator(rt, TOP(), o == OP_GET_ASYNC_ITERATOR, &next, f);
      CHECK(v);
      TOP() = v;
      PUSH(next);
      break;
    }
    case OP_ITER_NEXT: {
      bool done;
      // A built-in iterator steps without its result object, as JavaScriptCore's iterator_next does.
      if (has_class(sp[-1], CL_NATIVE) && ((native *)as_object(sp[-1]))->step) {
        if (!((native *)as_object(sp[-1]))->step(rt, sp[-2], &v, &done)) goto exception;
        PUSH(v);
        PUSH(make_bool(done));
        break;
      }
      r = call(rt, sp[-1], sp[-2], 0, NULL);
      CHECK(r);
      if (!result_parts(rt, r, &v, &done)) goto exception;
      PUSH(v);
      PUSH(make_bool(done));
      break;
    }
    case OP_ITER_CALL: r = call(rt, sp[-1], sp[-2], 0, NULL); CHECK(r); PUSH(r); break;
    case OP_ITER_RESULT: {
      bool done;
      if (!result_parts(rt, TOP(), &v, &done)) goto exception;
      TOP() = v;
      PUSH(make_bool(done));
      break;
    }
    case OP_ITER_CLOSE: if (!iterator_close(rt, sp[-2])) goto exception; sp -= 2; break;
    case OP_ITER_CLOSE_THROW: {
      value exc = POP();
      value it = sp[-2];
      sp -= 2;
      if (exc == V_EMPTY) {
        if (!iterator_close(rt, it)) goto exception;
        rt->exception = V_EMPTY, rt->has_exception = true;
        goto exception;
      }
      value m = obj_get_method(rt, it, ATOM(rt, return_));
      if (m == V_EXCEPTION) take_exception(rt);
      else if (m != V_UNDEFINED && call(rt, m, it, 0, NULL) == V_EXCEPTION) take_exception(rt);
      throw_value(rt, exc);
      goto exception;
    }
    case OP_ITER_RETURN: {
      value it = sp[-2];
      value m = obj_get_method(rt, it, ATOM(rt, return_));
      CHECK(m);
      sp -= 2;
      if (m == V_UNDEFINED) { PUSH(V_UNDEFINED); break; }
      r = call(rt, m, it, 0, NULL);
      CHECK(r);
      PUSH(r);
      break;
    }
    case OP_ITER_DESTRUCTURE: {
      if (TOP() == V_TRUE) { PUSH(V_UNDEFINED); break; }
      TOP() = V_TRUE;  // an exception from next leaves the iterator done: it is not closed
      r = call(rt, sp[-2], sp[-3], 0, NULL);
      CHECK(r);
      bool done;
      if (!result_parts(rt, r, &v, &done)) goto exception;
      TOP() = make_bool(done);
      PUSH(v);
      break;
    }
    case OP_ITER_REST: {
      value arr = array_new(rt, 0);
      bool done = TOP() == V_TRUE;
      TOP() = V_TRUE;
      PUSH(arr);
      while (!done) {
        r = call(rt, sp[-3], sp[-4], 0, NULL);
        CHECK(r);
        if (!result_parts(rt, r, &v, &done)) goto exception;
        if (!done) array_push(rt, as_object(arr), v);
      }
      break;
    }
    case OP_FOR_IN: v = for_in_start(rt, TOP()); CHECK(v); TOP() = v; break;
    case OP_FOR_IN_NEXT: {
      int got = for_in_next(rt, TOP(), &v);
      if (got < 0) goto exception;
      PUSH(got ? v : V_UNDEFINED);
      PUSH(make_bool(!got));
      break;
    }

    // ---- Generators and async functions.
    case OP_INITIAL_YIELD: SUSPEND(FS_START, V_UNDEFINED);
    case OP_YIELD: v = POP(); SUSPEND(FS_YIELD, v);
    case OP_AWAIT: v = POP(); SUSPEND(FS_AWAIT, v);
    case OP_YIELD_STAR: {
      // [iterator, next, received]: forwards next, throw or return to the inner iterator until it is done.
      bool async = c->flags & CODE_ASYNC;
      int mode;
      if (async && f->delegate_phase) {
        // The inner iterator's result has been awaited: it is on top of the stack.
        mode = f->delegate_phase - 1;
        f->delegate_phase = 0;
        r = POP();
        goto delegate_result;
      }
      value it = sp[-3], next = sp[-2], received = sp[-1];
      mode = f->resume_mode;
      f->resume_mode = RESUME_NEXT;
      if (mode == RESUME_NEXT) {
        r = call(rt, next, it, 1, &received);
      } else {
        value m = obj_get_method(rt, it, mode == RESUME_THROW ? ATOM(rt, throw_) : ATOM(rt, return_));
        CHECK(m);
        if (m == V_UNDEFINED) {
          if (mode == RESUME_THROW) {
            if (!iterator_close(rt, it)) goto exception;
            FAIL(E_TYPE, "The iterator does not provide a 'throw' method");
          }
          f->completion = received;
          rt->exception = V_EMPTY, rt->has_exception = true;
          goto exception;
        }
        r = call(rt, m, it, 1, &received);
      }
      CHECK(r);
      if (async) {
        f->delegate_phase = 1 + mode;
        pc--;
        SUSPEND(FS_AWAIT, r);
      }
    delegate_result:
      if (!is_object(r)) FAIL(E_TYPE, "Iterator result is not an object");
      value d = obj_get(rt, r, ATOM(rt, done));
      CHECK(d);
      if (to_boolean(d)) {
        v = obj_get(rt, r, ATOM(rt, value));
        CHECK(v);
        if (mode == RESUME_RETURN) {
          f->completion = v;
          rt->exception = V_EMPTY, rt->has_exception = true;
          goto exception;
        }
        sp -= 3;
        PUSH(v);
        break;
      }
      pc--;  // resume at this instruction
      if (async) {
        // An async generator yields the inner value itself; the next request comes back here.
        v = obj_get(rt, r, ATOM(rt, value));
        CHECK(v);
        SUSPEND(FS_DELEGATE, v);
      }
      SUSPEND(FS_DELEGATE, r);
    }

    // ---- with.
    case OP_WITH_GET: case OP_WITH_SET: case OP_WITH_CALL: {
      uint32_t k = U32();
      U32();
      int32_t d = (int32_t)U32();
      key name = constant_key(rt, c, k);
      value obj = POP();
      if (!is_object(obj)) { obj = to_object(rt, obj); CHECK(obj); }
      int has = with_has(rt, obj, name);
      if (has < 0) goto exception;
      if (!has) break;
      if (o == OP_WITH_GET || o == OP_WITH_CALL) {
        v = obj_get(rt, obj, name);
        CHECK(v);
        if (o == OP_WITH_CALL) PUSH(obj);
        PUSH(v);
      } else {
        if (!obj_set(rt, obj, name, TOP(), strict) && rt->has_exception) goto exception;
      }
      pc += d;
      break;
    }
    case OP_IMPORT: {
      value reject;
      value resolve;
      value p = promise_new(rt, &resolve, &reject);
      value e = make_error(rt, E_TYPE, "Dynamic import is not supported here");
      call(rt, reject, V_UNDEFINED, 1, &e);
      TOP() = p;
      break;
    }
    default:
      FAIL(E_ERROR, "bad instruction %d", o);
    }
    continue;

  exception:
    f->delegate_phase = 0;
    while (f->handler_count) {
      handler *h = &f->handlers[--f->handler_count];
      bool returning = rt->exception == V_EMPTY;
      if (returning && h->kind == 0) continue;
      sp = f->stack + h->stack_depth;
      PUSH(returning ? V_EMPTY : rt->exception);
      rt->exception = V_UNDEFINED, rt->has_exception = false;
      pc = bytes + h->catch_pc;
      break;
    }
    if (rt->has_exception) {
      f->sp = sp;
      if (rt->exception == V_EMPTY) {
        rt->exception = V_UNDEFINED, rt->has_exception = false;
        return f->completion;
      }
      return V_EXCEPTION;
    }
  }
#undef U32
#undef U8
#undef PUSH
#undef POP
#undef TOP
#undef CHECK
#undef FAIL
#undef SUSPEND
}

value interpret(runtime *rt, frame *f) { return run(rt, f, false); }
value interp_step(runtime *rt, frame *f) { return run(rt, f, true); }
