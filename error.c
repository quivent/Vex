// Errors and the pending exception. An error made by the engine carries a stack in JavaScriptCore's form, one
// "name@url:line:column" line per frame, and the line, column and sourceURL of the frame that made it.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"

static const int prototypes[] = {
  [E_ERROR] = I_ErrorPrototype, [E_TYPE] = I_TypeErrorPrototype, [E_RANGE] = I_RangeErrorPrototype,
  [E_SYNTAX] = I_SyntaxErrorPrototype, [E_REFERENCE] = I_ReferenceErrorPrototype, [E_EVAL] = I_EvalErrorPrototype,
  [E_URI] = I_URIErrorPrototype, [E_AGGREGATE] = I_AggregateErrorPrototype,
};

static void position(const frame *f, uint32_t *line, uint32_t *column) {
  code *c = f->fn->code;
  *line = c->start_line, *column = c->start_column;
  for (uint32_t i = 0; i < c->line_count && c->lines[i].pc <= f->pc; i++) *line = c->lines[i].line, *column = c->lines[i].column;
}

void error_capture_stack(runtime *rt, object *error) {
  builder b;
  sb_init(&b);
  bool first = true;
  int count = 0;
  for (frame *f = rt->current; f && count < 100; f = f->caller, count++) {
    if (!f->fn) continue;
    code *c = f->fn->code;
    uint32_t line, column;
    position(f, &line, &column);
    if (first) {
      obj_define(rt, error, key_from_string(rt, str_from_ascii(rt, "line")), make_int((int32_t)line), P_WRITABLE | P_CONFIGURABLE);
      obj_define(rt, error, key_from_string(rt, str_from_ascii(rt, "column")), make_int((int32_t)column), P_WRITABLE | P_CONFIGURABLE);
      if (is_string(c->source_url))
        obj_define(rt, error, key_from_string(rt, str_from_ascii(rt, "sourceURL")), c->source_url, P_WRITABLE | P_CONFIGURABLE);
    } else {
      sb_char(&b, '\n');
    }
    first = false;
    if (c->flags & CODE_PROGRAM) sb_ascii(&b, "global code");
    else if (is_string(c->name)) sb_string(&b, as_string(c->name));
    sb_char(&b, '@');
    if (is_string(c->source_url)) sb_string(&b, as_string(c->source_url));
    char at[32];
    snprintf(at, sizeof at, ":%u:%u", line, column);
    sb_ascii(&b, at);
  }
  obj_define(rt, error, ATOM(rt, stack), sb_finish(rt, &b), P_WRITABLE | P_CONFIGURABLE);
}

static value error_from_message(runtime *rt, int kind, value message) {
  object *e = obj_alloc(rt, CL_ERROR, as_object(rt->intrinsics[prototypes[kind]]), sizeof(wrapper));
  ((wrapper *)e)->inner = V_UNDEFINED;
  obj_define(rt, e, ATOM(rt, message), message, P_WRITABLE | P_CONFIGURABLE);
  error_capture_stack(rt, e);
  return cell_value(e);
}

static value vmake(runtime *rt, int kind, const char *format, va_list args) {
  char text[512];
  vsnprintf(text, sizeof text, format, args);
  rt->gc_paused++;
  value r = error_from_message(rt, kind, str_from_utf8(rt, text, strlen(text)));
  rt->gc_paused--;
  return r;
}

value make_error(runtime *rt, int kind, const char *format, ...) {
  va_list args;
  va_start(args, format);
  value e = vmake(rt, kind, format, args);
  va_end(args);
  return e;
}

value throw_error(runtime *rt, int kind, const char *format, ...) {
  va_list args;
  va_start(args, format);
  value e = vmake(rt, kind, format, args);
  va_end(args);
  return throw_value(rt, e);
}

value throw_value(runtime *rt, value v) {
  rt->exception = v, rt->has_exception = true;
  return V_EXCEPTION;
}

value take_exception(runtime *rt) {
  value v = rt->exception;
  rt->exception = V_UNDEFINED, rt->has_exception = false;
  return v;
}
