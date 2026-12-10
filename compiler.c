// The compiler: a syntax tree to bytecode, one code object per function. Two passes over each tree. The first
// (analysis) makes every scope, declares every binding and resolves every reference, marking the bindings an inner
// function captures. The second (emission) gives each binding a frame slot, keeps captured ones in boxes, and writes
// the code. The collector is paused while a tree compiles: constants live only in the compiler's buffers until then.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"
#include "lexer.h"
#include "syntax.h"

// ---- Scopes and bindings.
enum { B_VAR, B_LET, B_CONST, B_CLASS, B_FUNCTION, B_PARAM, B_CATCH, B_SELF, B_INTERNAL };
enum { I_NONE, I_THIS, I_NEW_TARGET, I_CALLEE, I_ARGUMENTS, I_WITH, I_TEMP, I_PRIVATE, I_FIELD_KEY };

typedef struct binding {
  span name;
  int kind, internal;
  bool captured;
  bool initialized;        // its declaration has been emitted in this entry of its scope: later reads need no TDZ check
  int slot;
  node *field;             // I_FIELD_KEY: the field whose computed key this holds
  struct binding *next;
} binding;

enum { SC_FUNCTION, SC_BLOCK, SC_WITH, SC_CLASS };
typedef struct fninfo fninfo;
typedef struct scope {
  struct scope *parent;
  fninfo *fn;
  int kind;
  bool is_switch;          // cases jump past declarations: every read keeps its check
  binding *bindings;
  binding *with_object;    // SC_WITH
  fninfo *fields, *statics; // SC_CLASS: the synthetic initializers
  struct scope *next_in_fn;
} scope;

struct fninfo {
  fninfo *parent;
  node *node;
  scope *scope;            // the function's own scope
  scope *scopes;           // every scope in the function
  uint32_t flags;          // CODE_*
  bool arrow, program, synthetic;
  binding *this_b, *new_target_b, *callee_b, *arguments_b;
  int slot_count;
  bool slots_assigned;
};

typedef struct {
  runtime *rt;
  arena *arena;
  scope *scope;
  fninfo *fn;
  jmp_buf *fail;
  char *message;
  uint32_t *line, *column;
} analyzer;

static bool span_eq(span a, span b) { return a.n == b.n && !memcmp(a.p, b.p, a.n); }
static bool span_is(span a, const char *text) { return a.n == strlen(text) && !memcmp(a.p, text, a.n); }

static scope *new_scope(analyzer *A, int kind) {
  scope *s = arena_alloc(A->arena, sizeof *s);
  s->parent = A->scope, s->fn = A->fn, s->kind = kind;
  s->next_in_fn = A->fn->scopes, A->fn->scopes = s;
  return s;
}

static binding *find_here(scope *s, span name, int internal) {
  for (binding *b = s->bindings; b; b = b->next)
    if (b->internal == internal &&
        (internal == I_THIS || internal == I_NEW_TARGET || internal == I_CALLEE ||
         ((internal == I_WITH || internal == I_FIELD_KEY) ? b->name.p == name.p : span_eq(b->name, name))))
      return b;
  return NULL;
}

static binding *declare(analyzer *A, scope *s, span name, int kind, int internal) {
  binding *b = find_here(s, name, internal);
  if (b) {
    if (kind == B_PARAM || (b->kind == B_SELF && kind != B_SELF)) b->kind = kind;
    return b;
  }
  b = arena_alloc(A->arena, sizeof *b);
  b->name = name, b->kind = kind, b->internal = internal, b->slot = -1;
  b->next = s->bindings, s->bindings = b;
  return b;
}

// The nearest scope of the nearest function that is not an arrow: where this, new.target and arguments live.
static fninfo *non_arrow(fninfo *f) {
  while (f->arrow) f = f->parent;
  return f;
}

// Marks a binding found from function `from` as captured if it belongs to another function.
static void note_use(fninfo *from, binding *b, scope *owner) {
  if (owner->fn != from) b->captured = true;
}

static binding *resolve(analyzer *A, span name, int internal, scope **owner) {
  for (scope *s = A->scope; s; s = s->parent) {
    binding *b = find_here(s, name, internal);
    if (b) {
      if (owner) *owner = s;
      note_use(A->fn, b, s);
      return b;
    }
  }
  return NULL;
}

// this, new.target, the running function (for super()), arguments: declared in the nearest non-arrow function on
// first use. An arrow's home object is its maker's, set when the closure is made, so super.x needs no binding.
static binding *special(analyzer *A, int internal) {
  fninfo *f = non_arrow(A->fn);
  binding **slot = internal == I_THIS ? &f->this_b : internal == I_NEW_TARGET ? &f->new_target_b : internal == I_CALLEE ? &f->callee_b : &f->arguments_b;
  if (!*slot) {
    span name = internal == I_ARGUMENTS ? (span){ "arguments", 9 } : (span){ "", 0 };
    *slot = declare(A, f->scope, name, B_INTERNAL, internal == I_ARGUMENTS ? I_NONE : internal);
    if (internal == I_ARGUMENTS) (*slot)->kind = B_VAR;
  }
  if (f != A->fn) (*slot)->captured = true;
  return *slot;
}

static void an(analyzer *A, node *n);
static void an_list(analyzer *A, node_list l) { for (uint32_t i = 0; i < l.count; i++) an(A, l.items[i]); }

// Binding names in a pattern.
static void pattern_names(analyzer *A, node *p, scope *s, int kind) {
  if (!p) return;
  switch (p->kind) {
  case N_Identifier: declare(A, s, p->name, kind, I_NONE); break;
  case N_AssignmentPattern: pattern_names(A, p->a, s, kind); break;
  case N_RestElement: pattern_names(A, p->a, s, kind); break;
  case N_ArrayPattern: for (uint32_t i = 0; i < p->list.count; i++) pattern_names(A, p->list.items[i], s, kind); break;
  case N_ObjectPattern:
    for (uint32_t i = 0; i < p->list.count; i++) {
      node *q = p->list.items[i];
      pattern_names(A, q->kind == N_Property ? q->b : q, s, kind);
    }
    break;
  }
}

// var declarations anywhere in a function body, and function declarations at its top: hoisted to the function.
static void hoist_vars(analyzer *A, node *n, scope *fs) {
  if (!n) return;
  switch (n->kind) {
  case N_VariableDeclaration:
    if (n->op == DECL_VAR) for (uint32_t i = 0; i < n->list.count; i++) pattern_names(A, n->list.items[i]->a, fs, B_VAR);
    return;
  case N_FunctionDeclaration: case N_FunctionExpression: case N_ArrowFunctionExpression: case N_ClassDeclaration:
  case N_ClassExpression:
    return;
  case N_BlockStatement: case N_StaticBlock: for (uint32_t i = 0; i < n->list.count; i++) hoist_vars(A, n->list.items[i], fs); return;
  case N_IfStatement: hoist_vars(A, n->b, fs), hoist_vars(A, n->c, fs); return;
  case N_ForStatement: hoist_vars(A, n->a, fs), hoist_vars(A, n->d, fs); return;
  case N_ForInStatement: case N_ForOfStatement: hoist_vars(A, n->a, fs), hoist_vars(A, n->c, fs); return;
  case N_WhileStatement: hoist_vars(A, n->b, fs); return;
  case N_DoWhileStatement: hoist_vars(A, n->a, fs); return;
  case N_TryStatement: hoist_vars(A, n->a, fs), hoist_vars(A, n->b, fs), hoist_vars(A, n->c, fs); return;
  case N_CatchClause: hoist_vars(A, n->b, fs); return;
  case N_LabeledStatement: hoist_vars(A, n->b, fs); return;
  case N_WithStatement: hoist_vars(A, n->b, fs); return;
  case N_SwitchStatement:
    for (uint32_t i = 0; i < n->list.count; i++) for (uint32_t k = 0; k < n->list.items[i]->list.count; k++) hoist_vars(A, n->list.items[i]->list.items[k], fs);
    return;
  case N_ExportNamedDeclaration: case N_ExportDefaultDeclaration: hoist_vars(A, n->a, fs); return;
  default: return;
  }
}

// let, const, class and (in blocks) function declarations directly in a statement list.
static void declare_lexicals(analyzer *A, node_list body, scope *s, bool functions_are_vars) {
  for (uint32_t i = 0; i < body.count; i++) {
    node *st = body.items[i];
    if (st->kind == N_ExportNamedDeclaration || st->kind == N_ExportDefaultDeclaration) st = st->a;
    if (!st) continue;
    if (st->kind == N_VariableDeclaration && st->op != DECL_VAR)
      for (uint32_t k = 0; k < st->list.count; k++) pattern_names(A, st->list.items[k]->a, s, st->op == DECL_CONST ? B_CONST : B_LET);
    else if (st->kind == N_ClassDeclaration && st->a) declare(A, s, st->a->name, B_CLASS, I_NONE);
    else if (st->kind == N_FunctionDeclaration && st->a) declare(A, s, st->a->name, functions_are_vars ? B_VAR : B_LET, I_NONE);
  }
}

static fninfo *new_fn(analyzer *A, node *n, bool arrow) {
  fninfo *f = arena_alloc(A->arena, sizeof *f);
  f->parent = A->fn, f->node = n, f->arrow = arrow;
  return f;
}

static void an_function(analyzer *A, node *n, uint32_t extra_flags) {
  scope *saved_scope = A->scope;
  fninfo *saved_fn = A->fn;
  fninfo *f = new_fn(A, n, n->kind == N_ArrowFunctionExpression);
  A->fn = f;
  f->flags = extra_flags | ((n->flags & F_ASYNC) ? CODE_ASYNC : 0) | ((n->flags & F_GENERATOR) ? CODE_GENERATOR : 0) |
             (f->arrow ? CODE_ARROW : 0);
  scope *s = new_scope(A, SC_FUNCTION);
  f->scope = s;
  n->scope = f;
  A->scope = s;
  if (n->kind == N_FunctionExpression && n->a && !(extra_flags & CODE_METHOD)) declare(A, s, n->a->name, B_SELF, I_NONE);
  for (uint32_t i = 0; i < n->list.count; i++) pattern_names(A, n->list.items[i], s, B_PARAM);
  if (n->b->kind == N_BlockStatement) {
    hoist_vars(A, n->b, s);
    for (uint32_t i = 0; i < n->b->list.count; i++) {
      node *st = n->b->list.items[i];
      if (st->kind == N_FunctionDeclaration && st->a) declare(A, s, st->a->name, B_FUNCTION, I_NONE);
    }
    declare_lexicals(A, n->b->list, s, true);
  }
  an_list(A, n->list);
  if (n->b->kind == N_BlockStatement) an_list(A, n->b->list);
  else an(A, n->b);
  A->scope = saved_scope, A->fn = saved_fn;
}

static void an_block(analyzer *A, node *n, node_list body) {
  scope *saved = A->scope;
  scope *s = new_scope(A, SC_BLOCK);
  n->scope = s;
  A->scope = s;
  declare_lexicals(A, body, s, false);
  an_list(A, body);
  A->scope = saved;
}

static void an_class(analyzer *A, node *n) {
  scope *saved_scope = A->scope;
  scope *s = new_scope(A, SC_CLASS);
  n->scope = s;
  A->scope = s;
  if (n->a) declare(A, s, n->a->name, B_CONST, I_NONE);
  node *body = n->c;
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if ((m->kind == N_MethodDefinition || m->kind == N_PropertyDefinition) && m->a->kind == N_PrivateIdentifier)
      declare(A, s, m->a->name, B_CONST, I_PRIVATE);
  }
  if (n->b) an(A, n->b);
  // The synthetic initializers: instance fields (and private methods), then static fields and blocks.
  fninfo *saved_fn = A->fn;
  fninfo *fields = new_fn(A, NULL, false), *statics = new_fn(A, NULL, false);
  fields->synthetic = statics->synthetic = true;
  fields->flags = CODE_METHOD | CODE_FIELDS | CODE_STRICT, statics->flags = CODE_METHOD | CODE_STRICT;
  s->fields = fields, s->statics = statics;
  for (int pass = 0; pass < 2; pass++) {
    fninfo *f = pass ? statics : fields;
    A->fn = f;
    A->scope = s;
    f->scope = new_scope(A, SC_FUNCTION);
    A->scope = f->scope;
    A->fn = saved_fn, A->scope = s;
  }
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if ((m->kind == N_MethodDefinition || m->kind == N_PropertyDefinition) && (m->flags & F_COMPUTED)) {
      an(A, m->a);  // evaluated once, at class definition
      if (m->kind == N_PropertyDefinition) {
        binding *b = declare(A, s, (span){ (const char *)m, sizeof(void *) }, B_INTERNAL, I_FIELD_KEY);
        b->field = m;
      }
    }
    if (m->kind == N_MethodDefinition) {
      if (m->a->kind == N_PrivateIdentifier) {
        // Private methods are made per instance (or on the class) by the initializers.
        fninfo *f = (m->flags & F_STATIC) ? statics : fields;
        A->fn = f, A->scope = f->scope;
        resolve(A, m->a->name, I_PRIVATE, NULL);
        an_function(A, m->b, CODE_METHOD | CODE_STRICT);
        A->fn = saved_fn, A->scope = s;
      } else {
        uint32_t flags = CODE_METHOD | CODE_STRICT;
        if (m->op == PROP_CONSTRUCTOR) flags |= CODE_CLASS_CTOR | CODE_CONSTRUCTOR | (n->b ? CODE_DERIVED : 0);
        an_function(A, m->b, flags);
      }
    } else if (m->kind == N_PropertyDefinition || m->kind == N_StaticBlock) {
      fninfo *f = (m->kind == N_StaticBlock || (m->flags & F_STATIC)) ? statics : fields;
      A->fn = f, A->scope = f->scope;
      if (m->kind == N_StaticBlock) an_block(A, m, m->list);
      else {
        if (m->a->kind == N_PrivateIdentifier) resolve(A, m->a->name, I_PRIVATE, NULL);
        if (m->flags & F_COMPUTED) {
          binding *b = NULL;
          for (binding *x = s->bindings; x; x = x->next) if (x->internal == I_FIELD_KEY && x->field == m) b = x;
          if (b) b->captured = true;
        }
        if (m->b) an(A, m->b);
      }
      A->fn = saved_fn, A->scope = s;
    }
  }
  A->fn = saved_fn;
  A->scope = saved_scope;
}

static void an(analyzer *A, node *n) {
  if (!n) return;
  switch (n->kind) {
  case N_Identifier:
    if (span_is(n->name, "arguments")) {
      scope *owner;
      binding *b = NULL;
      for (scope *s = A->scope; s; s = s->parent) {
        if ((b = find_here(s, n->name, I_NONE))) { owner = s; note_use(A->fn, b, owner); break; }
        if (s->kind == SC_FUNCTION && !s->fn->arrow && !s->fn->program && !s->fn->synthetic) break;
      }
      if (!b && !non_arrow(A->fn)->program) special(A, I_ARGUMENTS);
      return;
    }
    resolve(A, n->name, I_NONE, NULL);
    return;
  case N_ThisExpression: special(A, I_THIS); return;
  case N_Super: special(A, I_THIS); return;
  case N_MetaProperty: if (span_is(n->a->name, "new")) special(A, I_NEW_TARGET); return;
  case N_PrivateIdentifier: resolve(A, n->name, I_PRIVATE, NULL); return;
  case N_Literal: case N_TemplateElement: case N_EmptyStatement: case N_DebuggerStatement: return;
  case N_MemberExpression: an(A, n->a); if (n->flags & F_COMPUTED) an(A, n->b); else if (n->b->kind == N_PrivateIdentifier) an(A, n->b); return;
  case N_Property: if (n->flags & F_COMPUTED) an(A, n->a); an(A, n->b); return;
  case N_FunctionExpression: case N_FunctionDeclaration: case N_ArrowFunctionExpression: an_function(A, n, 0); return;
  case N_ClassDeclaration: case N_ClassExpression: an_class(A, n); return;
  case N_BlockStatement: an_block(A, n, n->list); return;
  case N_StaticBlock: an_block(A, n, n->list); return;
  case N_LabeledStatement: an(A, n->b); return;
  case N_BreakStatement: case N_ContinueStatement: return;
  case N_CallExpression:
    if (n->a->kind == N_Super) special(A, I_THIS), special(A, I_NEW_TARGET), special(A, I_CALLEE);
    an(A, n->a), an_list(A, n->list);
    return;
  case N_ForStatement: case N_ForInStatement: case N_ForOfStatement: {
    scope *saved = A->scope;
    scope *s = new_scope(A, SC_BLOCK);
    n->scope = s;
    A->scope = s;
    if (n->a && n->a->kind == N_VariableDeclaration && n->a->op != DECL_VAR)
      for (uint32_t i = 0; i < n->a->list.count; i++) pattern_names(A, n->a->list.items[i]->a, s, n->a->op == DECL_CONST ? B_CONST : B_LET);
    an(A, n->a), an(A, n->b), an(A, n->c), an(A, n->d);
    A->scope = saved;
    return;
  }
  case N_SwitchStatement: {
    an(A, n->a);
    scope *saved = A->scope;
    scope *s = new_scope(A, SC_BLOCK);
    s->is_switch = true;
    n->scope = s;
    A->scope = s;
    for (uint32_t i = 0; i < n->list.count; i++) declare_lexicals(A, n->list.items[i]->list, s, false);
    for (uint32_t i = 0; i < n->list.count; i++) an(A, n->list.items[i]->a), an_list(A, n->list.items[i]->list);
    A->scope = saved;
    return;
  }
  case N_CatchClause: {
    scope *saved = A->scope;
    scope *s = new_scope(A, SC_BLOCK);
    n->scope = s;
    A->scope = s;
    pattern_names(A, n->a, s, B_CATCH);
    an(A, n->a);
    an(A, n->b);
    A->scope = saved;
    return;
  }
  case N_WithStatement: {
    an(A, n->a);
    scope *saved = A->scope;
    // The object lives in a binding of the enclosing scope, so code inside (and closures) can read it.
    binding *holder = declare(A, A->scope, (span){ (const char *)n, sizeof(void *) }, B_INTERNAL, I_WITH);
    scope *s = new_scope(A, SC_WITH);
    s->with_object = holder;
    n->scope = s;
    A->scope = s;
    an(A, n->b);
    A->scope = saved;
    return;
  }
  default:
    an(A, n->a), an(A, n->b), an(A, n->c), an(A, n->d);
    an_list(A, n->list), an_list(A, n->list2);
    return;
  }
}

// ---- Emission.
typedef struct label_patch { uint32_t at; struct label_patch *next; } label_patch;

enum { CT_LOOP, CT_SWITCH, CT_LABEL, CT_HANDLER, CT_FINALLY, CT_FOR_OF, CT_FOR_IN, CT_ASYNC_FOR_OF };
typedef struct control {
  struct control *outer;
  int kind;
  span labels[4];
  int label_count;
  label_patch *breaks, *continues;
  node *finally_body;
  int depth;               // the stack depth when the construct began
} control;

typedef struct emitter emitter;
struct emitter {
  runtime *rt;
  emitter *parent;
  fninfo *info;
  uint8_t *code;
  uint32_t length, capacity;
  value *constants;
  uint32_t constant_count, constant_capacity;
  uint32_t cache_count;
  capture *captures;
  binding **capture_of;
  uint32_t capture_count, capture_capacity;
  int depth, max_depth;
  int handlers, max_handlers;
  line_entry *lines;
  uint32_t line_count, line_capacity;
  span_entry *spans;
  uint32_t span_count, span_capacity;
  control *control;
  scope *scope;
  int completion;          // a program's completion value: a local, or -1
  value source_url;
  jmp_buf *fail;
  char *message;
  uint32_t *fail_line, *fail_column;
  arena *arena;
  struct chain *chain;
  bool strict;
  uint32_t line_offset;
  source_text *source;
};

typedef struct chain { uint32_t patches[64]; int extra[64]; int count; int base_depth; } chain;

_Noreturn static void compile_error(emitter *e, node *n, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vsnprintf(e->message, 256, format, args);
  va_end(args);
  *e->fail_line = n ? n->line : 0, *e->fail_column = n ? n->column + 1 : 0;
  longjmp(*e->fail, 1);
}

static void grow(void **p, uint32_t *capacity, uint32_t needed, size_t item) {
  if (needed <= *capacity) return;
  uint32_t c = *capacity ? *capacity * 2 : 64;
  while (c < needed) c *= 2;
  *p = realloc(*p, c * item);
  if (!*p) abort();
  *capacity = c;
}

static void byte(emitter *e, uint8_t b) {
  grow((void **)&e->code, &e->capacity, e->length + 1, 1);
  e->code[e->length++] = b;
}
static void u32(emitter *e, uint32_t v) { for (int i = 0; i < 4; i++) byte(e, (uint8_t)(v >> (8 * i))); }
static void patch32(emitter *e, uint32_t at, uint32_t v) { for (int i = 0; i < 4; i++) e->code[at + i] = (uint8_t)(v >> (8 * i)); }

// The stack effect of each op with a fixed one; 99 marks those whose effect the caller gives.
static const int8_t effects[OP_COUNT] = {
  [OP_UNDEFINED] = 1, [OP_NULL_] = 1, [OP_TRUE_] = 1, [OP_FALSE_] = 1, [OP_UNINIT] = 1, [OP_EMPTY] = 1, [OP_INT] = 1,
  [OP_CONST] = 1, [OP_DUP] = 1, [OP_DUP2] = 2, [OP_DROP] = -1, [OP_OVER] = 1, [OP_ARG] = 1, [OP_REST] = 1,
  [OP_GET_LOCAL] = 1, [OP_GET_LOCAL_CHECK] = 1, [OP_NEW_BOX] = -1, [OP_GET_BOX] = 1, [OP_GET_BOX_CHECK] = 1,
  [OP_GET_CAPTURE] = 1, [OP_GET_CAPTURE_CHECK] = 1, [OP_GET_GLOBAL] = 1, [OP_TYPEOF_GLOBAL] = 1,
  [OP_DECLARE_FUNCTION] = -1, [OP_GLOBAL_OBJECT] = 1, [OP_SET_FIELD] = -1, [OP_GET_ELEM] = -1, [OP_SET_ELEM] = -2,
  [OP_DEFINE_FIELD] = -1, [OP_DEFINE_ELEM] = -2, [OP_DEFINE_METHOD] = -1, [OP_DEFINE_METHOD_ELEM] = -2,
  [OP_COPY_DATA] = 99, [OP_SET_PROTO] = -1, [OP_DELETE_ELEM] = -1, [OP_GET_SUPER] = -1, [OP_SET_SUPER] = -2,
  [OP_GET_PRIVATE] = -1, [OP_SET_PRIVATE] = -2, [OP_DEFINE_PRIVATE] = -2, [OP_DEFINE_PRIVATE_ACCESSOR] = -2,
  [OP_PRIVATE_IN] = -1, [OP_NEW_PRIVATE] = 1, [OP_CALL] = 99, [OP_CALL_SPREAD] = -2, [OP_NEW] = 99,
  [OP_NEW_SPREAD] = -1, [OP_SUPER_CALL] = 99, [OP_RETURN] = -1, [OP_JUMP_FALSE] = -1, [OP_JUMP_TRUE] = -1,
  [OP_JUMP_FALSE_KEEP] = -1, [OP_JUMP_TRUE_KEEP] = -1, [OP_JUMP_NULLISH] = -1, [OP_JUMP_NOT_NULLISH_KEEP] = -1,
  [OP_JUMP_UNDEFINED] = -1, [OP_THROW] = -1, [OP_ADD] = -1, [OP_SUB] = -1, [OP_MUL] = -1, [OP_DIV] = -1,
  [OP_MOD] = -1, [OP_POW] = -1, [OP_BIT_AND] = -1, [OP_BIT_OR] = -1, [OP_BIT_XOR] = -1, [OP_SHL] = -1, [OP_SAR] = -1,
  [OP_SHR] = -1, [OP_EQ] = -1, [OP_NE] = -1, [OP_SEQ] = -1, [OP_SNE] = -1, [OP_LT] = -1, [OP_GT] = -1, [OP_LE] = -1,
  [OP_GE] = -1, [OP_IN] = -1, [OP_INSTANCEOF] = -1, [OP_NEW_OBJECT] = 1, [OP_NEW_ARRAY] = 99, [OP_APPEND] = -1,
  [OP_APPEND_SPREAD] = -1, [OP_REGEXP] = 1, [OP_TEMPLATE] = 1, [OP_CLOSURE] = 1, [OP_CLASS] = 99, [OP_INIT_FIELDS] = -1,
  [OP_SUPER_CALL_SPREAD] = -2, [OP_CHECK_RETURN] = -1, [OP_ITER_REST] = 1, [OP_THIS_CHECK_UNINIT] = -1,
  [OP_SET_FIELDS] = -1, [OP_THIS] = 1, [OP_NEW_TARGET] = 1, [OP_FUNCTION_SELF] = 1, [OP_HOME] = 1,
  [OP_ARGUMENTS] = 1, [OP_GET_ITERATOR] = 1, [OP_GET_ASYNC_ITERATOR] = 1, [OP_ITER_NEXT] = 2, [OP_ITER_CALL] = 1,
  [OP_ITER_RESULT] = 1, [OP_ITER_CLOSE] = -2, [OP_ITER_CLOSE_THROW] = -3, [OP_ITER_RETURN] = -1,
  [OP_ITER_DESTRUCTURE] = 1, [OP_FOR_IN_NEXT] = 2, [OP_YIELD_STAR] = -2, [OP_DELETE_FIELD] = 0, [OP_WITH_GET] = -1, [OP_WITH_SET] = -1,
  [OP_WITH_CALL] = -1,
};

static void adjust(emitter *e, int delta) {
  e->depth += delta;
  if (e->depth > e->max_depth) e->max_depth = e->depth;
}

static void op(emitter *e, int o) {
  byte(e, (uint8_t)o);
  if (effects[o] != 99) adjust(e, effects[o]);
}
static void op_u32(emitter *e, int o, uint32_t v) { op(e, o), u32(e, v); }

static void mark_line(emitter *e, node *n) {
  if (!n) return;
  if (e->line_count && e->lines[e->line_count - 1].pc == e->length) {
    e->lines[e->line_count - 1].line = n->line, e->lines[e->line_count - 1].column = n->column + 1;
    return;
  }
  if (e->line_count && e->lines[e->line_count - 1].line == n->line && e->lines[e->line_count - 1].column == n->column + 1) return;
  grow((void **)&e->lines, &e->line_capacity, e->line_count + 1, sizeof *e->lines);
  e->lines[e->line_count++] = (line_entry){ e->length, n->line, n->column + 1 };
}

static void mark_span(emitter *e, node *n, node *inner) {
  if (!n) return;
  if (!(e->span_count && e->spans[e->span_count - 1].pc == e->length)) {
    grow((void **)&e->spans, &e->span_capacity, e->span_count + 1, sizeof *e->spans);
    e->span_count++;
  }
  e->spans[e->span_count - 1] = (span_entry){ e->length, n->start, n->end, inner ? inner->start : 0, inner ? inner->end : 0 };
}

static void mark_range(emitter *e, uint32_t start, uint32_t end) {
  if (!(e->span_count && e->spans[e->span_count - 1].pc == e->length)) {
    grow((void **)&e->spans, &e->span_capacity, e->span_count + 1, sizeof *e->spans);
    e->span_count++;
  }
  e->spans[e->span_count - 1] = (span_entry){ e->length, start, end, 0, 0 };
}

// ---- Constants.
static uint32_t constant(emitter *e, value v) {
  if (is_string(v) && (as_string(v)->h.bits & STR_ATOM))
    for (uint32_t i = 0; i < e->constant_count; i++) if (e->constants[i] == v) return i;
  grow((void **)&e->constants, &e->constant_capacity, e->constant_count + 1, sizeof *e->constants);
  e->constants[e->constant_count] = v;
  return e->constant_count++;
}

static value atom_of(emitter *e, span name) {
  value s = str_from_utf8(e->rt, name.p, name.n);
  return cell_value(atom_intern(e->rt, as_string(s)));
}
static uint32_t atom_constant(emitter *e, span name) { return constant(e, atom_of(e, name)); }

// A property key known when compiling: an atom, or an index (as a string atom the interpreter turns back).
static uint32_t key_constant(emitter *e, node *k) {
  if (k->kind == N_Identifier) return atom_constant(e, k->name);
  if (k->kind == N_Literal && k->op == LIT_STRING) return constant(e, cell_value(atom_intern(e->rt, as_string(str_from_units(e->rt, k->text.p, k->text.n)))));
  if (k->kind == N_Literal && k->op == LIT_NUMBER) return constant(e, cell_value(atom_intern(e->rt, as_string(str_from_number(e->rt, k->number)))));
  if (k->kind == N_Literal && k->op == LIT_BIGINT) {
    value b = bigint_from_literal(e->rt, k->name.p, k->name.n);
    return constant(e, cell_value(atom_intern(e->rt, as_string(bigint_to_string(e->rt, b, 10)))));
  }
  compile_error(e, k, "unsupported property key");
}

static void field_op(emitter *e, int o, uint32_t constant_index) {
  op(e, o);
  u32(e, constant_index);
  u32(e, e->cache_count++);
}

// ---- Jumps.
static uint32_t jump(emitter *e, int o) {
  op(e, o);
  uint32_t at = e->length;
  u32(e, 0);
  return at;
}
static void land(emitter *e, uint32_t at) { patch32(e, at, e->length - (at + 4)); }
static void jump_to(emitter *e, int o, uint32_t target) {
  op(e, o);
  u32(e, (uint32_t)((int32_t)target - (int32_t)(e->length + 4)));
}
static void patch_list(emitter *e, label_patch *p, uint32_t target) {
  for (; p; p = p->next) patch32(e, p->at, (uint32_t)((int32_t)target - (int32_t)(p->at + 4)));
}
static void add_patch(emitter *e, label_patch **list, uint32_t at) {
  label_patch *p = arena_alloc(e->arena, sizeof *p);
  p->at = at, p->next = *list, *list = p;
}

// ---- Slots and binding access.
static void assign_slots(emitter *e, fninfo *f) {
  if (f->slots_assigned) return;
  f->slots_assigned = true;
  int next = 0;
  // Simple parameters take the first slots, in order, so a call's arguments land in place.
  node *fnode = f->node;
  if (fnode && fnode->kind != N_Program && (f->flags & CODE_SIMPLE_PARAMS)) {
    for (uint32_t i = 0; i < fnode->list.count; i++) {
      binding *b = find_here(f->scope, fnode->list.items[i]->name, I_NONE);
      if (b && b->slot < 0) b->slot = next;
      next++;
    }
  }
  for (scope *s = f->scopes; s; s = s->next_in_fn)
    for (binding *b = s->bindings; b; b = b->next)
      if (b->slot < 0 && !(b->internal == I_PRIVATE && false)) b->slot = next++;
  f->slot_count = next;
}

static int temp(emitter *e) { return e->info->slot_count++; }

// Is this binding a global one: a declaration at the top of a script.
static bool global_binding(scope *s, binding *b) {
  return s->kind == SC_FUNCTION && s->fn->program && b->internal == I_NONE &&
         (b->kind == B_VAR || b->kind == B_FUNCTION || b->kind == B_LET || b->kind == B_CONST || b->kind == B_CLASS);
}

// The capture index of `b` (declared in an outer function) in emitter e, adding it on first use.
static uint32_t capture_index(emitter *e, binding *b, scope *owner) {
  for (uint32_t i = 0; i < e->capture_count; i++) if (e->capture_of[i] == b) return i;
  capture c;
  if (owner->fn == e->parent->info) c = (capture){ true, (uint32_t)b->slot };
  else c = (capture){ false, capture_index(e->parent, b, owner) };
  grow((void **)&e->captures, &e->capture_capacity, e->capture_count + 1, sizeof *e->captures);
  e->capture_of = realloc(e->capture_of, e->capture_capacity * sizeof *e->capture_of);
  e->captures[e->capture_count] = c;
  e->capture_of[e->capture_count] = b;
  return e->capture_count++;
}

typedef struct {
  int kind;          // 0 local, 1 box, 2 capture, 3 global
  binding *b;
  uint32_t index;    // slot or capture index
  bool tdz, constant;
  scope *withs[8];   // with scopes between the reference and the binding, innermost first
  int with_count;
} location;

static location locate(emitter *e, span name, int internal) {
  location l = { 3, NULL, 0, false, false, { 0 }, 0 };
  for (scope *s = e->scope; s; s = s->parent) {
    if (s->kind == SC_WITH && internal == I_NONE && l.with_count < 8) l.withs[l.with_count++] = s;
    binding *b = find_here(s, name, internal);
    if (!b) continue;
    if (global_binding(s, b)) return l;
    assign_slots(e, s->fn);
    l.b = b;
    // As JavaScriptCore's liftTDZCheckIfPossible: once the declaration has run, a read later in the same function and
    // scope entry cannot see it uninitialized (a nested function's read keeps the check; so does a switch's).
    l.tdz = (b->kind == B_LET || b->kind == B_CONST || b->kind == B_CLASS ||
             (b->internal == I_THIS && (s->fn->flags & CODE_DERIVED))) &&
            !(b->initialized && s->fn == e->info && !s->is_switch);
    l.constant = b->kind == B_CONST || b->kind == B_CLASS || b->kind == B_SELF;
    if (s->fn == e->info) l.kind = b->captured ? 1 : 0, l.index = (uint32_t)b->slot;
    else l.kind = 2, l.index = capture_index(e, b, s);
    return l;
  }
  return l;
}

static void load_with_object(emitter *e, scope *w) {
  location l = locate(e, w->with_object->name, I_WITH);
  op_u32(e, l.kind == 0 ? OP_GET_LOCAL : l.kind == 1 ? OP_GET_BOX : OP_GET_CAPTURE, l.index);
}

static void load_location(emitter *e, location *l, span name, bool for_typeof) {
  switch (l->kind) {
  case 0: op_u32(e, l->tdz ? OP_GET_LOCAL_CHECK : OP_GET_LOCAL, l->index); break;
  case 1: op_u32(e, l->tdz ? OP_GET_BOX_CHECK : OP_GET_BOX, l->index); break;
  case 2: op_u32(e, l->tdz ? OP_GET_CAPTURE_CHECK : OP_GET_CAPTURE, l->index); break;
  default: field_op(e, for_typeof ? OP_TYPEOF_GLOBAL : OP_GET_GLOBAL, atom_constant(e, name)); break;
  }
}

static void load_name(emitter *e, span name, bool for_typeof) {
  location l = locate(e, name, I_NONE);
  uint32_t found[8];
  for (int i = 0; i < l.with_count; i++) {
    load_with_object(e, l.withs[i]);
    op(e, OP_WITH_GET);
    u32(e, atom_constant(e, name)), u32(e, 0);
    found[i] = e->length;
    u32(e, 0);
  }
  load_location(e, &l, name, for_typeof);
  for (int i = 0; i < l.with_count; i++) land(e, found[i]);
}

// this in a function that is no derived constructor, and that no arrow reads it from: always the frame's own, so it
// is read from there, as JavaScriptCore reads its this register, and the binding is never filled.
static bool this_is_frames(emitter *e, binding *b) {
  return b && b->internal == I_THIS && !b->captured && !(e->info->flags & CODE_DERIVED) && b == e->info->this_b;
}

static void load_internal(emitter *e, int internal) {
  location l = locate(e, (span){ "", 0 }, internal);
  if (!l.b) compile_error(e, NULL, "internal binding missing");
  if (this_is_frames(e, l.b)) { op(e, OP_THIS); return; }
  if (internal == I_THIS && l.tdz) {
    // A derived constructor's this before super(): JavaScriptCore's own message.
    l.tdz = false;
    load_location(e, &l, (span){ "", 0 }, false);
    op(e, OP_CHECK_THIS);
    return;
  }
  load_location(e, &l, (span){ "", 0 }, false);
}

// The value on top of the stack into a binding; it stays on the stack. `init` is a declaration's first store.
static void store_location(emitter *e, location *l, span name, bool init) {
  if (!init && l->constant && l->b && l->b->kind != B_SELF) { op_u32(e, OP_CONST_ERROR, atom_constant(e, name)); return; }
  if (!init && l->b && l->b->kind == B_SELF) {
    if (e->strict) op_u32(e, OP_CONST_ERROR, atom_constant(e, name));
    return;
  }
  bool check = l->tdz && !init;
  if (init && l->b && (l->kind == 0 || l->kind == 1) && l->b->internal == I_NONE) l->b->initialized = true;
  switch (l->kind) {
  case 0: op_u32(e, check ? OP_SET_LOCAL_CHECK : OP_SET_LOCAL, l->index); break;
  case 1: op_u32(e, init ? OP_INIT_BOX : check ? OP_SET_BOX_CHECK : OP_SET_BOX, l->index); break;
  case 2: op_u32(e, init ? OP_INIT_CAPTURE : check ? OP_SET_CAPTURE_CHECK : OP_SET_CAPTURE, l->index); break;
  default: field_op(e, init ? OP_INIT_LEX : OP_SET_GLOBAL, atom_constant(e, name)); break;
  }
}

static void store_name(emitter *e, span name, bool init, bool keep) {
  location l = locate(e, name, I_NONE);
  if (init && l.kind == 3) {
    // A global declaration: a lexical one initializes its binding; a var assigns the global property.
    for (scope *s = e->scope; s; s = s->parent) {
      binding *b = find_here(s, name, I_NONE);
      if (b) {
        if (b->kind == B_VAR || b->kind == B_FUNCTION) field_op(e, OP_SET_GLOBAL, atom_constant(e, name));
        else op_u32(e, OP_INIT_LEX, atom_constant(e, name));
        if (!keep) op(e, OP_DROP);
        return;
      }
    }
  }
  uint32_t done[8];
  for (int i = 0; i < l.with_count && !init; i++) {
    load_with_object(e, l.withs[i]);
    op(e, OP_WITH_SET);
    u32(e, atom_constant(e, name)), u32(e, 0);
    done[i] = e->length;
    u32(e, 0);
  }
  store_location(e, &l, name, init);
  for (int i = 0; i < l.with_count && !init; i++) land(e, done[i]);
  if (!keep) op(e, OP_DROP);
}

static void store_internal(emitter *e, binding *b) {
  location l = locate(e, b->name, b->internal);
  l.constant = false;
  store_location(e, &l, b->name, true);
}

// ---- Scope entry: boxes for captured bindings, TDZ for lexical ones. Simple parameters arrive in their slots and
// are boxed by the prologue; a program's own bindings are global.
static void enter_scope(emitter *e, scope *s) {
  if (!s) return;
  e->scope = s;
  assign_slots(e, s->fn);
  for (binding *b = s->bindings; b; b = b->next) b->initialized = false;  // a finally block is compiled once per exit
  for (binding *b = s->bindings; b; b = b->next) {
    if (s->kind == SC_FUNCTION && s->fn->program && global_binding(s, b)) continue;
    if (b->kind == B_PARAM && (s->fn->flags & CODE_SIMPLE_PARAMS)) continue;
    bool lexical = b->kind == B_LET || b->kind == B_CONST || b->kind == B_CLASS;
    if (b->captured) {
      op(e, lexical ? OP_UNINIT : OP_UNDEFINED);
      op_u32(e, OP_NEW_BOX, (uint32_t)b->slot);
    } else if (lexical) {
      op(e, OP_UNINIT);
      op_u32(e, OP_SET_LOCAL, (uint32_t)b->slot);
      op(e, OP_DROP);
    }
  }
}

// Fresh boxes for a loop's captured lexical bindings, carrying their values: one environment per iteration.
static void renew_scope(emitter *e, scope *s) {
  for (binding *b = s->bindings; b; b = b->next) {
    if (!b->captured) continue;
    op_u32(e, OP_GET_BOX, (uint32_t)b->slot);
    op_u32(e, OP_NEW_BOX, (uint32_t)b->slot);
  }
}

// ---- Forward declarations.
static void expr(emitter *e, node *n);
static void statement(emitter *e, node *n);
static void discarded(emitter *e, node *n);
static void statements(emitter *e, node_list l);
static code *compile_fn(emitter *parent, node *n, value name, uint32_t flags, fninfo *info);
static void bind_pattern(emitter *e, node *p, bool init);
static void class_(emitter *e, node *n, value name);

static void closure(emitter *e, node *fn, value name, uint32_t flags) {
  code *c = compile_fn(e, fn, name, flags, NULL);
  op_u32(e, OP_CLOSURE, constant(e, cell_value(c)));
}

// The name an anonymous function or class gets from where it is written.
static bool anonymous_fn(node *n) {
  return (n->kind == N_FunctionExpression || n->kind == N_ArrowFunctionExpression || n->kind == N_ClassExpression) && !n->a;
}
static void named_expr(emitter *e, node *n, value name) {
  if (anonymous_fn(n)) {
    if (n->kind == N_ClassExpression) class_(e, n, name);
    else closure(e, n, name, 0);
  } else {
    expr(e, n);
  }
}
static value span_string(emitter *e, span s) { return str_from_utf8(e->rt, s.p, s.n); }
static value key_name(emitter *e, node *k) {
  if (k->kind == N_Identifier) return span_string(e, k->name);
  if (k->kind == N_Literal && k->op == LIT_STRING) return str_from_units(e->rt, k->text.p, k->text.n);
  if (k->kind == N_Literal && k->op == LIT_NUMBER) return str_from_number(e->rt, k->number);
  if (k->kind == N_PrivateIdentifier) {
    builder b;
    sb_init(&b);
    sb_char(&b, '#');
    sb_string(&b, as_string(span_string(e, k->name)));
    return sb_finish(e->rt, &b);
  }
  return ATOM(e->rt, empty);
}

// ---- Expressions.
static void args(emitter *e, node_list l, bool *spread) {
  *spread = false;
  for (uint32_t i = 0; i < l.count; i++) if (l.items[i]->kind == N_SpreadElement) *spread = true;
  if (!*spread) {
    for (uint32_t i = 0; i < l.count; i++) expr(e, l.items[i]);
    return;
  }
  op_u32(e, OP_NEW_ARRAY, 0), adjust(e, 1);
  for (uint32_t i = 0; i < l.count; i++) {
    node *a = l.items[i];
    if (a->kind == N_SpreadElement) expr(e, a->a), op(e, OP_APPEND_SPREAD);
    else expr(e, a), op(e, OP_APPEND);
  }
}

static void chain_jump(emitter *e, int extra) {
  chain *c = e->chain;
  if (!c || c->count >= 64) compile_error(e, NULL, "optional chain too long");
  op(e, OP_DUP);
  c->patches[c->count] = jump(e, OP_JUMP_NULLISH);
  c->extra[c->count++] = extra;
}

static void private_load(emitter *e, node *p) {
  location l = locate(e, p->name, I_PRIVATE);
  if (!l.b) compile_error(e, p, "Private field '#%.*s' must be declared in an enclosing class", (int)p->name.n, p->name.p);
  load_location(e, &l, p->name, false);
}

// obj.prop / obj[expr] / obj.#p with the object already on the stack: the value replaces it.
static void member_get(emitter *e, node *n) {
  if (n->flags & F_COMPUTED) {
    expr(e, n->b);
    mark_span(e, n, NULL);
    op(e, OP_GET_ELEM);
  } else if (n->b->kind == N_PrivateIdentifier) {
    private_load(e, n->b);
    op(e, OP_GET_PRIVATE);
  } else {
    mark_span(e, n, NULL);
    field_op(e, OP_GET_FIELD, atom_constant(e, n->b->name));
  }
}

static void super_key(emitter *e, node *n) {
  if (n->flags & F_COMPUTED) expr(e, n->b), op(e, OP_TO_KEY);
  else op_u32(e, OP_CONST, atom_constant(e, n->b->name));
}

// A callee and its this: [this, fn].
static void callee(emitter *e, node *c) {
  if (c->kind == N_MemberExpression) {
    if (c->a->kind == N_Super) {
      load_internal(e, I_THIS);
      op(e, OP_DUP);
      super_key(e, c);
      op(e, OP_GET_SUPER);
      return;
    }
    expr(e, c->a);
    if (c->flags & F_OPTIONAL) chain_jump(e, 0);
    op(e, OP_DUP);
    member_get(e, c);
    return;
  }
  if (c->kind == N_Identifier) {
    location l = locate(e, c->name, I_NONE);
    if (l.with_count) {
      uint32_t found[8];
      for (int i = 0; i < l.with_count; i++) {
        load_with_object(e, l.withs[i]);
        op(e, OP_WITH_CALL);
        u32(e, atom_constant(e, c->name)), u32(e, 0);
        found[i] = e->length;
        u32(e, 0);
      }
      op(e, OP_UNDEFINED);
      load_location(e, &l, c->name, false);
      for (int i = 0; i < l.with_count; i++) land(e, found[i]);
      adjust(e, 0);
      return;
    }
  }
  if (c->kind == N_ChainExpression && c->a->kind == N_MemberExpression) {
    // (a?.b)() keeps its this.
    chain ch = { .count = 0 };
    chain *saved = e->chain;
    e->chain = &ch;
    int base = e->depth;
    callee(e, c->a);
    e->chain = saved;
    uint32_t over = jump(e, OP_JUMP);
    uint32_t empty_path = e->length;
    for (int i = 0; i < ch.count; i++) land(e, ch.patches[i]);
    (void)empty_path;
    e->depth = base;
    op(e, OP_UNDEFINED), op(e, OP_UNDEFINED);
    land(e, over);
    return;
  }
  op(e, OP_UNDEFINED);
  expr(e, c);
}

static void call_expr(emitter *e, node *n) {
  if (n->a->kind == N_Super) {
    // [callee, new.target, args...] → this; then this is bound once and the class's fields run on it.
    load_internal(e, I_CALLEE);
    load_internal(e, I_NEW_TARGET);
    bool spread;
    args(e, n->list, &spread);
    mark_line(e, n);
    if (spread) op(e, OP_SUPER_CALL_SPREAD);
    else op_u32(e, OP_SUPER_CALL, n->list.count), adjust(e, -1 - (int)n->list.count);
    location l = locate(e, (span){ "", 0 }, I_THIS);
    l.tdz = false, l.constant = false;
    load_location(e, &l, (span){ "", 0 }, false);
    op(e, OP_THIS_CHECK_UNINIT);
    store_location(e, &l, (span){ "", 0 }, true);
    load_internal(e, I_CALLEE);
    op(e, OP_INIT_FIELDS);
    return;
  }
  int base = e->depth;
  callee(e, n->a);
  if (n->flags & F_OPTIONAL) chain_jump(e, 1);
  bool spread;
  args(e, n->list, &spread);
  mark_line(e, n), mark_span(e, n, n->a);
  if (spread) op(e, OP_CALL_SPREAD);
  else op_u32(e, OP_CALL, n->list.count), adjust(e, -(int)n->list.count - 1);
  e->depth = base + 1;
}

static void template_(emitter *e, node *n) {
  op_u32(e, OP_CONST, constant(e, str_from_units(e->rt, n->list.items[0]->text.p, n->list.items[0]->text.n)));
  for (uint32_t i = 0; i < n->list2.count; i++) {
    expr(e, n->list2.items[i]);
    op(e, OP_TO_STRING);
    op(e, OP_ADD);
    node *q = n->list.items[i + 1];
    if (q->text.n) op_u32(e, OP_CONST, constant(e, str_from_units(e->rt, q->text.p, q->text.n))), op(e, OP_ADD);
  }
}

static value template_object(emitter *e, node *t) {
  runtime *rt = e->rt;
  uint32_t n = t->list.count;
  value cooked = array_new(rt, n), raw = array_new(rt, n);
  for (uint32_t i = 0; i < n; i++) {
    node *q = t->list.items[i];
    as_object(cooked)->elements[i] = (q->flags & F_BAD_ESCAPE) ? V_UNDEFINED : str_from_units(rt, q->text.p, q->text.n);
    as_object(raw)->elements[i] = str_from_utf8(rt, q->name.p, q->name.n);
  }
  obj_freeze(rt, as_object(raw), true);
  obj_define(rt, as_object(cooked), ATOM(rt, raw), raw, 0);
  obj_freeze(rt, as_object(cooked), true);
  return cooked;
}

static void object_literal(emitter *e, node *n) {
  op(e, OP_NEW_OBJECT);
  for (uint32_t i = 0; i < n->list.count; i++) {
    node *p = n->list.items[i];
    if (p->kind == N_SpreadElement) {
      expr(e, p->a);
      op_u32(e, OP_COPY_DATA, 0), adjust(e, -1);
      continue;
    }
    bool computed = p->flags & F_COMPUTED;
    if (!computed && p->op == PROP_INIT && !(p->flags & F_SHORTHAND) && p->a->kind == N_Identifier && span_is(p->a->name, "__proto__")) {
      expr(e, p->b);
      op(e, OP_SET_PROTO);
      continue;
    }
    if (!computed && p->op == PROP_INIT && p->a->kind == N_Literal && p->a->op == LIT_STRING && p->a->text.n == 9 && !(p->flags & F_SHORTHAND)) {
      static const uint16_t proto[9] = { '_', '_', 'p', 'r', 'o', 't', 'o', '_', '_' };
      if (!memcmp(p->a->text.p, proto, sizeof proto)) { expr(e, p->b); op(e, OP_SET_PROTO); continue; }
    }
    if (computed) expr(e, p->a), op(e, OP_TO_KEY);
    value name = computed ? ATOM(e->rt, empty) : key_name(e, p->a);
    if (p->op == PROP_INIT) {
      if (p->flags & F_COVER) compile_error(e, p, "Invalid shorthand property initializer");
      named_expr(e, p->b, name);
      if (computed) op(e, OP_DEFINE_ELEM), byte(e, anonymous_fn(p->b));
      else field_op(e, OP_DEFINE_FIELD, key_constant(e, p->a));
    } else {
      int kind = p->op == PROP_GET ? 1 : p->op == PROP_SET ? 2 : 0;
      if (kind) {
        builder b;
        sb_init(&b);
        sb_ascii(&b, kind == 1 ? "get " : "set ");
        sb_string(&b, as_string(name));
        name = sb_finish(e->rt, &b);
      }
      closure(e, p->b, name, CODE_METHOD);
      if (computed) op(e, OP_DEFINE_METHOD_ELEM), byte(e, (uint8_t)kind);
      else op_u32(e, OP_DEFINE_METHOD, key_constant(e, p->a)), byte(e, (uint8_t)kind);
    }
  }
}

static void array_literal(emitter *e, node *n) {
  bool simple = true;
  for (uint32_t i = 0; i < n->list.count; i++) if (!n->list.items[i] || n->list.items[i]->kind == N_SpreadElement) simple = false;
  if (simple && n->list.count < 1024) {
    for (uint32_t i = 0; i < n->list.count; i++) expr(e, n->list.items[i]);
    op_u32(e, OP_NEW_ARRAY, n->list.count), adjust(e, 1 - (int)n->list.count);
    return;
  }
  op_u32(e, OP_NEW_ARRAY, 0), adjust(e, 1);
  for (uint32_t i = 0; i < n->list.count; i++) {
    node *item = n->list.items[i];
    if (!item) op(e, OP_APPEND_HOLE);
    else if (item->kind == N_SpreadElement) expr(e, item->a), op(e, OP_APPEND_SPREAD);
    else expr(e, item), op(e, OP_APPEND);
  }
}

// An assignment's target with the value on top of the stack; the value stays when `keep`.
static void assign_to(emitter *e, node *t, bool keep) {
  switch (t->kind) {
  case N_Identifier: store_name(e, t->name, false, keep); return;
  case N_MemberExpression:
    if (t->a->kind == N_Super) {
      load_internal(e, I_THIS);
      super_key(e, t);
      op(e, OP_ROT3);
      op(e, OP_SET_SUPER);
    } else if (t->flags & F_COMPUTED) {
      expr(e, t->a), expr(e, t->b);
      op(e, OP_ROT3);
      mark_span(e, t, NULL), op(e, OP_SET_ELEM);
    } else if (t->b->kind == N_PrivateIdentifier) {
      expr(e, t->a), private_load(e, t->b);
      op(e, OP_ROT3);
      op(e, OP_SET_PRIVATE);
    } else {
      expr(e, t->a);
      op(e, OP_SWAP);
      mark_span(e, t, NULL), field_op(e, OP_SET_FIELD, atom_constant(e, t->b->name));
    }
    if (!keep) op(e, OP_DROP);
    return;
  case N_ObjectPattern: case N_ArrayPattern: case N_AssignmentPattern:
    if (keep) op(e, OP_DUP);
    bind_pattern(e, t, false);
    return;
  default:
    compile_error(e, t, "Invalid assignment target");
  }
}

static int binary_op(int token) {
  switch (token) {
  case T_PLUS: case T_PLUS_ASSIGN: return OP_ADD;
  case T_MINUS: case T_MINUS_ASSIGN: return OP_SUB;
  case T_STAR: case T_STAR_ASSIGN: return OP_MUL;
  case T_SLASH: case T_SLASH_ASSIGN: return OP_DIV;
  case T_PERCENT: case T_PERCENT_ASSIGN: return OP_MOD;
  case T_POW: case T_POW_ASSIGN: return OP_POW;
  case T_AMP: case T_AMP_ASSIGN: return OP_BIT_AND;
  case T_BAR: case T_BAR_ASSIGN: return OP_BIT_OR;
  case T_CARET: case T_CARET_ASSIGN: return OP_BIT_XOR;
  case T_SHL: case T_SHL_ASSIGN: return OP_SHL;
  case T_SAR: case T_SAR_ASSIGN: return OP_SAR;
  case T_SHR: case T_SHR_ASSIGN: return OP_SHR;
  case T_EQ: return OP_EQ;
  case T_NE: return OP_NE;
  case T_SEQ: return OP_SEQ;
  case T_SNE: return OP_SNE;
  case T_LT: return OP_LT;
  case T_GT: return OP_GT;
  case T_LE: return OP_LE;
  case T_GE: return OP_GE;
  case T_IN: return OP_IN;
  case T_INSTANCEOF: return OP_INSTANCEOF;
  }
  return -1;
}

// Compound assignment and updates: read the target, combine, write back. `update` is ++/--, prefix or not.
static void read_modify_write(emitter *e, node *t, void (*combine)(emitter *, void *), void *context, bool postfix) {
  switch (t->kind) {
  case N_Identifier:
    load_name(e, t->name, false);
    if (postfix) op(e, OP_TO_NUMERIC), op(e, OP_DUP);
    combine(e, context);
    store_name(e, t->name, false, true);
    if (postfix) op(e, OP_DROP);
    return;
  case N_MemberExpression:
    if (t->a->kind == N_Super) {
      load_internal(e, I_THIS);
      super_key(e, t);
      op(e, OP_DUP2);
      op(e, OP_GET_SUPER);
      if (postfix) op(e, OP_TO_NUMERIC), op(e, OP_DUP), op(e, OP_ROT4);
      combine(e, context);
      op(e, OP_SET_SUPER);
    } else if (t->flags & F_COMPUTED) {
      expr(e, t->a), expr(e, t->b), op(e, OP_TO_KEY);
      op(e, OP_DUP2);
      mark_span(e, t, NULL), op(e, OP_GET_ELEM);
      if (postfix) op(e, OP_TO_NUMERIC), op(e, OP_DUP), op(e, OP_ROT4);
      combine(e, context);
      op(e, OP_SET_ELEM);
    } else if (t->b->kind == N_PrivateIdentifier) {
      expr(e, t->a), private_load(e, t->b);
      op(e, OP_DUP2);
      op(e, OP_GET_PRIVATE);
      if (postfix) op(e, OP_TO_NUMERIC), op(e, OP_DUP), op(e, OP_ROT4);
      combine(e, context);
      op(e, OP_SET_PRIVATE);
    } else {
      expr(e, t->a);
      op(e, OP_DUP);
      mark_span(e, t, NULL), field_op(e, OP_GET_FIELD, atom_constant(e, t->b->name));
      if (postfix) op(e, OP_TO_NUMERIC), op(e, OP_DUP), op(e, OP_ROT3);
      combine(e, context);
      field_op(e, OP_SET_FIELD, atom_constant(e, t->b->name));
    }
    if (postfix) op(e, OP_DROP);
    return;
  default:
    compile_error(e, t, "Invalid left-hand side in assignment");
  }
}

static void combine_update(emitter *e, void *context) { op(e, *(int *)context); }
static void combine_binary(emitter *e, void *context) {
  node *n = context;
  expr(e, n->b);
  op(e, binary_op(n->op));
}

static void logical_assign(emitter *e, node *n) {
  int o = n->op == T_AND_ASSIGN ? OP_JUMP_FALSE_KEEP : n->op == T_OR_ASSIGN ? OP_JUMP_TRUE_KEEP : OP_JUMP_NOT_NULLISH_KEEP;
  node *t = n->a;
  value name = t->kind == N_Identifier ? span_string(e, t->name) : ATOM(e->rt, empty);
  if (t->kind == N_Identifier) {
    load_name(e, t->name, false);
    uint32_t done = jump(e, o);
    named_expr(e, n->b, name);
    store_name(e, t->name, false, true);
    land(e, done);
    adjust(e, 0);
    return;
  }
  if (t->kind != N_MemberExpression) compile_error(e, t, "Invalid left-hand side in assignment");
  // [obj] DUP GET → [obj, v]; keep → jump; else DROP, value, SET.
  if (t->flags & F_COMPUTED) {
    expr(e, t->a), expr(e, t->b), op(e, OP_TO_KEY);
    op(e, OP_DUP2), mark_span(e, t, NULL), op(e, OP_GET_ELEM);
    uint32_t done = jump(e, o);
    named_expr(e, n->b, name);
    op(e, OP_SET_ELEM);
    uint32_t over = jump(e, OP_JUMP);
    land(e, done);
    adjust(e, 1);
    op(e, OP_ROT3), op(e, OP_DROP), op(e, OP_DROP);
    land(e, over);
  } else if (t->b->kind == N_PrivateIdentifier) {
    expr(e, t->a), private_load(e, t->b);
    op(e, OP_DUP2), op(e, OP_GET_PRIVATE);
    uint32_t done = jump(e, o);
    named_expr(e, n->b, name);
    op(e, OP_SET_PRIVATE);
    uint32_t over = jump(e, OP_JUMP);
    land(e, done);
    adjust(e, 1);
    op(e, OP_ROT3), op(e, OP_DROP), op(e, OP_DROP);
    land(e, over);
  } else {
    expr(e, t->a);
    op(e, OP_DUP), mark_span(e, t, NULL), field_op(e, OP_GET_FIELD, atom_constant(e, t->b->name));
    uint32_t done = jump(e, o);
    named_expr(e, n->b, name);
    field_op(e, OP_SET_FIELD, atom_constant(e, t->b->name));
    uint32_t over = jump(e, OP_JUMP);
    land(e, done);
    adjust(e, 1);
    op(e, OP_SWAP), op(e, OP_DROP);
    land(e, over);
  }
}

static void chain_expr(emitter *e, node *n) {
  chain ch = { .count = 0 };
  chain *saved = e->chain;
  e->chain = &ch;
  int base = e->depth;
  expr(e, n->a);
  e->chain = saved;
  if (!ch.count) return;
  uint32_t over = jump(e, OP_JUMP);
  // Each nullish exit leaves its own extra items: drop them, then the chain is undefined.
  uint32_t to_undefined[64];
  int exits = 0;
  for (int i = 0; i < ch.count; i++) {
    land(e, ch.patches[i]);
    for (int k = 0; k < ch.extra[i]; k++) byte(e, OP_DROP);
    byte(e, OP_DROP);  // the nullish value itself, still on the stack under DUP's copy
    byte(e, OP_JUMP);
    to_undefined[exits++] = e->length;
    u32(e, 0);
  }
  for (int i = 0; i < exits; i++) land(e, to_undefined[i]);
  e->depth = base;
  op(e, OP_UNDEFINED);
  land(e, over);
}

static void expr(emitter *e, node *n) {
  switch (n->kind) {
  case N_Literal:
    switch (n->op) {
    case LIT_NULL: op(e, OP_NULL_); return;
    case LIT_TRUE: op(e, OP_TRUE_); return;
    case LIT_FALSE: op(e, OP_FALSE_); return;
    case LIT_NUMBER:
      if (n->number >= -2147483648.0 && n->number <= 2147483647.0 && n->number == (double)(int32_t)n->number &&
          !(n->number == 0 && signbit(n->number)))
        op_u32(e, OP_INT, (uint32_t)(int32_t)n->number);
      else op_u32(e, OP_CONST, constant(e, make_double(n->number)));
      return;
    case LIT_STRING: op_u32(e, OP_CONST, constant(e, str_from_units(e->rt, n->text.p, n->text.n))); return;
    case LIT_BIGINT: op_u32(e, OP_CONST, constant(e, bigint_from_literal(e->rt, n->name.p, n->name.n))); return;
    case LIT_REGEX: {
      uint32_t at = constant(e, str_from_utf8(e->rt, n->name.p, n->name.n));
      constant(e, str_from_utf8(e->rt, n->extra.p, n->extra.n));
      mark_line(e, n);
      op_u32(e, OP_REGEXP, at);
      return;
    }
    }
    return;
  case N_Identifier:
    if (span_is(n->name, "undefined") && locate(e, n->name, I_NONE).kind == 3) { op(e, OP_UNDEFINED); return; }
    mark_line(e, n);
    load_name(e, n->name, false);
    return;
  case N_ThisExpression: load_internal(e, I_THIS); return;
  case N_TemplateLiteral: template_(e, n); return;
  case N_TaggedTemplateExpression: {
    int base = e->depth;
    callee(e, n->a);
    op_u32(e, OP_TEMPLATE, constant(e, template_object(e, n->b)));
    for (uint32_t i = 0; i < n->b->list2.count; i++) expr(e, n->b->list2.items[i]);
    mark_line(e, n);
    op_u32(e, OP_CALL, n->b->list2.count + 1), adjust(e, -(int)n->b->list2.count - 2);
    e->depth = base + 1;
    return;
  }
  case N_ArrayExpression: array_literal(e, n); return;
  case N_ObjectExpression: object_literal(e, n); return;
  case N_FunctionExpression: case N_ArrowFunctionExpression:
    closure(e, n, n->a ? span_string(e, n->a->name) : ATOM(e->rt, empty), 0);
    return;
  case N_ClassExpression: class_(e, n, n->a ? span_string(e, n->a->name) : ATOM(e->rt, empty)); return;
  case N_SequenceExpression:
    for (uint32_t i = 0; i < n->list.count; i++) {
      expr(e, n->list.items[i]);
      if (i + 1 < n->list.count) op(e, OP_DROP);
    }
    return;
  case N_UnaryExpression:
    if (n->op == T_TYPEOF && n->a->kind == N_Identifier) {
      load_name(e, n->a->name, true);
      op(e, OP_TYPEOF);
      return;
    }
    if (n->op == T_DELETE) {
      node *t = n->a;
      if (t->kind == N_ChainExpression) t = t->a;
      if (t->kind == N_MemberExpression && t->a->kind != N_Super) {
        expr(e, t->a);
        if (t->flags & F_COMPUTED) expr(e, t->b), op(e, OP_DELETE_ELEM);
        else op_u32(e, OP_DELETE_FIELD, atom_constant(e, t->b->name));
      } else if (t->kind == N_Identifier) {
        if (locate(e, t->name, I_NONE).kind == 3) op(e, OP_GLOBAL_OBJECT), op_u32(e, OP_DELETE_FIELD, atom_constant(e, t->name));
        else op(e, OP_FALSE_);
      } else {
        expr(e, t), op(e, OP_DROP), op(e, OP_TRUE_);
      }
      return;
    }
    expr(e, n->a);
    switch (n->op) {
    case T_NOT: op(e, OP_NOT); break;
    case T_TILDE: op(e, OP_BIT_NOT); break;
    case T_PLUS: op(e, OP_PLUS); break;
    case T_MINUS: op(e, OP_NEG); break;
    case T_TYPEOF: op(e, OP_TYPEOF); break;
    case T_VOID: op(e, OP_DROP), op(e, OP_UNDEFINED); break;
    }
    return;
  case N_UpdateExpression: {
    int o = n->op == T_INC ? OP_INC : OP_DEC;
    read_modify_write(e, n->a, combine_update, &o, !(n->flags & F_PREFIX));
    return;
  }
  case N_BinaryExpression:
    if (n->op == T_IN && n->a->kind == N_PrivateIdentifier) {
      private_load(e, n->a);
      expr(e, n->b);
      op(e, OP_PRIVATE_IN);
      return;
    }
    expr(e, n->a), expr(e, n->b);
    mark_line(e, n);
    op(e, binary_op(n->op));
    return;
  case N_LogicalExpression: {
    expr(e, n->a);
    uint32_t done = jump(e, n->op == T_AND ? OP_JUMP_FALSE_KEEP : n->op == T_OR ? OP_JUMP_TRUE_KEEP : OP_JUMP_NOT_NULLISH_KEEP);
    expr(e, n->b);
    land(e, done);
    return;
  }
  case N_ConditionalExpression: {
    expr(e, n->a);
    uint32_t otherwise = jump(e, OP_JUMP_FALSE);
    int base = e->depth;
    expr(e, n->b);
    uint32_t done = jump(e, OP_JUMP);
    e->depth = base;
    land(e, otherwise);
    expr(e, n->c);
    land(e, done);
    return;
  }
  case N_AssignmentExpression:
    if (n->op == T_ASSIGN) {
      node *t = n->a;
      if (t->kind == N_MemberExpression && t->a->kind != N_Super) {
        expr(e, t->a);
        if (t->flags & F_COMPUTED) {
          expr(e, t->b), op(e, OP_TO_KEY);
          expr(e, n->b);
          mark_line(e, n), mark_span(e, n, NULL);
          op(e, OP_SET_ELEM);
        } else if (t->b->kind == N_PrivateIdentifier) {
          private_load(e, t->b);
          expr(e, n->b);
          op(e, OP_SET_PRIVATE);
        } else {
          expr(e, n->b);
          mark_line(e, n), mark_span(e, n, NULL);
          field_op(e, OP_SET_FIELD, atom_constant(e, t->b->name));
        }
        return;
      }
      if (t->kind == N_Identifier) named_expr(e, n->b, span_string(e, t->name));
      else expr(e, n->b);
      assign_to(e, t, true);
      return;
    }
    if (n->op == T_AND_ASSIGN || n->op == T_OR_ASSIGN || n->op == T_NULLISH_ASSIGN) { logical_assign(e, n); return; }
    read_modify_write(e, n->a, combine_binary, n, false);
    return;
  case N_CallExpression: call_expr(e, n); return;
  case N_NewExpression: {
    expr(e, n->a);
    bool spread;
    args(e, n->list, &spread);
    mark_line(e, n), mark_span(e, n, n->a);
    if (spread) op(e, OP_NEW_SPREAD);
    else op_u32(e, OP_NEW, n->list.count), adjust(e, -(int)n->list.count);
    return;
  }
  case N_MemberExpression:
    if (n->a->kind == N_Super) {
      load_internal(e, I_THIS);
      super_key(e, n);
      op(e, OP_GET_SUPER);
      return;
    }
    expr(e, n->a);
    if (n->flags & F_OPTIONAL) chain_jump(e, 0);
    mark_line(e, n);
    member_get(e, n);
    return;
  case N_ChainExpression: chain_expr(e, n); return;
  case N_SpreadElement: compile_error(e, n, "unexpected spread");
  case N_YieldExpression:
    if (n->flags & F_DELEGATE) {
      expr(e, n->a);
      op(e, (e->info->flags & CODE_ASYNC) ? OP_GET_ASYNC_ITERATOR : OP_GET_ITERATOR);
      op(e, OP_UNDEFINED);
      adjust(e, 1), adjust(e, -1);  // an async yield* resumes with the awaited result above its three slots
      op(e, OP_YIELD_STAR);
      return;
    }
    if (n->a) expr(e, n->a);
    else op(e, OP_UNDEFINED);
    if (e->info->flags & CODE_ASYNC) op(e, OP_AWAIT);
    op(e, OP_YIELD);
    return;
  case N_AwaitExpression: expr(e, n->a); op(e, OP_AWAIT); return;
  case N_ImportExpression: expr(e, n->a); op(e, OP_IMPORT); return;
  case N_MetaProperty:
    if (span_is(n->a->name, "new")) load_internal(e, I_NEW_TARGET);
    else compile_error(e, n, "import.meta is only valid inside modules.");
    return;
  case N_PrivateIdentifier: compile_error(e, n, "unexpected private name");
  case N_Super: compile_error(e, n, "'super' keyword unexpected here");
  default:
    compile_error(e, n, "unsupported expression: %s", node_kind_names[n->kind]);
  }
}

// ---- Patterns: the value on top of the stack is bound and consumed.
static void bind_target(emitter *e, node *t, bool init) {
  if (t->kind == N_Identifier) { store_name(e, t->name, init, false); return; }
  if (t->kind == N_MemberExpression) { assign_to(e, t, false); return; }
  bind_pattern(e, t, init);
}

static void with_default(emitter *e, node *d, value name) {
  op(e, OP_DUP);
  uint32_t use_default = jump(e, OP_JUMP_UNDEFINED);
  uint32_t done = jump(e, OP_JUMP);
  land(e, use_default);
  op(e, OP_DROP);
  named_expr(e, d, name);
  land(e, done);
}

static void bind_pattern(emitter *e, node *p, bool init) {
  switch (p->kind) {
  case N_Identifier: case N_MemberExpression: bind_target(e, p, init); return;
  case N_AssignmentPattern:
    with_default(e, p->b, p->a->kind == N_Identifier ? span_string(e, p->a->name) : ATOM(e->rt, empty));
    bind_target(e, p->a, init);
    return;
  case N_ObjectPattern: {
    if (!p->list.count) { op(e, OP_CHECK_OBJECT_COERCIBLE), op(e, OP_DROP); return; }
    op(e, OP_CHECK_OBJECT_COERCIBLE);
    for (uint32_t i = 0; i < p->list.count; i++) {
      node *q = p->list.items[i];
      if (q->kind == N_RestElement) {
        // [v] → [v, rest]: a copy of v without the keys named before.
        op(e, OP_DUP);
        op(e, OP_NEW_OBJECT);
        op(e, OP_SWAP);
        uint32_t excluded = 0;
        for (uint32_t k = 0; k < i; k++) {
          node *prior = p->list.items[k];
          if (prior->flags & F_COMPUTED) continue;
          op_u32(e, OP_CONST, key_constant(e, prior->a)), excluded++;
        }
        op_u32(e, OP_COPY_DATA, excluded), adjust(e, -1 - (int)excluded);
        bind_target(e, q->a, init);
        continue;
      }
      op(e, OP_DUP);
      if (q->flags & F_COMPUTED) expr(e, q->a), op(e, OP_GET_ELEM);
      else field_op(e, OP_GET_FIELD, key_constant(e, q->a));
      bind_pattern(e, q->b, init);
    }
    op(e, OP_DROP);
    return;
  }
  case N_ArrayPattern: {
    mark_range(e, p->start, p->end);
    op(e, OP_GET_ITERATOR);
    op(e, OP_FALSE_);  // done
    for (uint32_t i = 0; i < p->list.count; i++) {
      node *q = p->list.items[i];
      if (q && q->kind == N_RestElement) {
        op(e, OP_ITER_REST);  // [iter, next, true, array]
        bind_pattern(e, q->a, init);
        continue;
      }
      op(e, OP_ITER_DESTRUCTURE);  // [iter, next, done, value]
      if (!q) { op(e, OP_DROP); continue; }
      bind_pattern(e, q, init);
    }
    // Close the iterator unless it finished: [iter, next, done].
    uint32_t finished = jump(e, OP_JUMP_TRUE);
    op(e, OP_ITER_CLOSE);
    uint32_t over = jump(e, OP_JUMP);
    land(e, finished);
    adjust(e, 2);
    op(e, OP_DROP), op(e, OP_DROP);
    land(e, over);
    return;
  }
  default:
    compile_error(e, p, "Invalid destructuring target");
  }
}

// ---- Control flow. Leaving a construct early (break, continue, return) undoes what it holds: a try's handler,
// a for-of's iterator, a for-in's enumeration, a switch's value; a finally block is compiled again on each way out.
static uint32_t try_(emitter *e, int kind) {
  op(e, OP_TRY);
  byte(e, (uint8_t)kind);  // 0 catch, 1 finally: a generator's return passes catch blocks and runs finally ones
  uint32_t at = e->length;
  u32(e, 0);
  if (++e->handlers > e->max_handlers) e->max_handlers = e->handlers;
  return at;
}

typedef struct pending_labels { span labels[4]; int count; } pending_labels;
static pending_labels pending;

static void push_control(emitter *e, control *c, int kind) {
  memset(c, 0, sizeof *c);
  c->outer = e->control, c->kind = kind, c->depth = e->depth;
  if (kind == CT_LOOP || kind == CT_FOR_OF || kind == CT_FOR_IN || kind == CT_ASYNC_FOR_OF || kind == CT_SWITCH || kind == CT_LABEL) {
    memcpy(c->labels, pending.labels, sizeof c->labels);
    c->label_count = pending.count;
    pending.count = 0;
  }
  e->control = c;
}

typedef struct { control c; scope *scope; } finally_control;

static void leave(emitter *e, control *c, bool keep) {
  int own = c->kind == CT_FOR_OF || c->kind == CT_ASYNC_FOR_OF ? 2 : c->kind == CT_FOR_IN || c->kind == CT_SWITCH ? 1 : 0;
  while (e->depth - (keep ? 1 : 0) > c->depth) {
    if (keep) op(e, OP_SWAP);
    op(e, OP_DROP);
  }
  switch (c->kind) {
  case CT_HANDLER: op(e, OP_END_TRY); break;
  case CT_FINALLY: {
    op(e, OP_END_TRY);
    control *saved_control = e->control;
    scope *saved_scope = e->scope;
    e->control = c->outer;
    e->scope = ((finally_control *)c)->scope;
    statement(e, c->finally_body);
    e->control = saved_control, e->scope = saved_scope;
    break;
  }
  case CT_FOR_OF: case CT_ASYNC_FOR_OF:
    op(e, OP_END_TRY);
    if (keep) op(e, OP_ROT3);
    if (c->kind == CT_FOR_OF) op(e, OP_ITER_CLOSE);
    else op(e, OP_ITER_RETURN), op(e, OP_AWAIT), op(e, OP_DROP);
    break;
  default:
    for (int i = 0; i < own; i++) {
      if (keep) op(e, OP_SWAP);
      op(e, OP_DROP);
    }
  }
}

static bool has_label(control *c, span label) {
  for (int i = 0; i < c->label_count; i++) if (span_eq(c->labels[i], label)) return true;
  return false;
}

static void jump_out(emitter *e, node *n, bool is_continue) {
  control *target = NULL;
  for (control *c = e->control; c; c = c->outer) {
    bool loop = c->kind == CT_LOOP || c->kind == CT_FOR_OF || c->kind == CT_FOR_IN || c->kind == CT_ASYNC_FOR_OF;
    if (n->a) {
      if (has_label(c, n->a->name) && (!is_continue || loop)) { target = c; break; }
    } else if (loop || (!is_continue && c->kind == CT_SWITCH)) {
      target = c;
      break;
    }
  }
  if (!target) compile_error(e, n, is_continue ? "Illegal continue statement" : "Illegal break statement");
  int saved = e->depth;
  for (control *c = e->control; c != target; c = c->outer) leave(e, c, false);
  while (e->depth > target->depth) op(e, OP_DROP);
  bool iterates = target->kind == CT_FOR_OF || target->kind == CT_ASYNC_FOR_OF;
  if (!is_continue && iterates) op(e, OP_END_TRY);  // the loop's own handler; continue ends it at its target
  add_patch(e, is_continue ? &target->continues : &target->breaks, jump(e, OP_JUMP));
  e->depth = saved;
}

static void load_this_raw(emitter *e) {
  location l = locate(e, (span){ "", 0 }, I_THIS);
  if (!l.b || this_is_frames(e, l.b)) { op(e, OP_THIS); return; }
  l.tdz = false;
  load_location(e, &l, (span){ "", 0 }, false);
}

static void return_(emitter *e, node *value) {
  int saved = e->depth;
  if (value) expr(e, value);
  else op(e, OP_UNDEFINED);
  for (control *c = e->control; c; c = c->outer) leave(e, c, true);
  if (e->info->flags & CODE_DERIVED) {
    load_this_raw(e);
    op(e, OP_CHECK_RETURN);
  }
  op(e, OP_RETURN);
  e->depth = saved;
}

// ---- Statements.
static void hoist_functions(emitter *e, node_list body) {
  for (uint32_t i = 0; i < body.count; i++) {
    node *st = body.items[i];
    if (st->kind == N_ExportNamedDeclaration || st->kind == N_ExportDefaultDeclaration) st = st->a;
    if (!st || st->kind != N_FunctionDeclaration || !st->a) continue;
    closure(e, st, span_string(e, st->a->name), 0);
    store_name(e, st->a->name, true, false);
  }
}

static void block(emitter *e, node *n, node_list body) {
  scope *saved = e->scope;
  enter_scope(e, n->scope);
  hoist_functions(e, body);
  statements(e, body);
  e->scope = saved;
}

static void declaration(emitter *e, node *n) {
  for (uint32_t i = 0; i < n->list.count; i++) {
    node *d = n->list.items[i];
    mark_line(e, d);
    if (d->b) {
      named_expr(e, d->b, d->a->kind == N_Identifier ? span_string(e, d->a->name) : ATOM(e->rt, empty));
      bind_pattern(e, d->a, n->op != DECL_VAR);
    } else if (n->op != DECL_VAR) {
      op(e, OP_UNDEFINED);
      bind_pattern(e, d->a, true);
    }
  }
}

static void while_(emitter *e, node *n) {
  uint32_t top = e->length;
  control c;
  expr(e, n->a);
  uint32_t exit = jump(e, OP_JUMP_FALSE);
  push_control(e, &c, CT_LOOP);
  statement(e, n->b);
  e->control = c.outer;
  patch_list(e, c.continues, top);
  jump_to(e, OP_JUMP, top);
  land(e, exit);
  patch_list(e, c.breaks, e->length);
}

static void do_while(emitter *e, node *n) {
  control c;
  push_control(e, &c, CT_LOOP);
  uint32_t top = e->length;
  statement(e, n->a);
  e->control = c.outer;
  patch_list(e, c.continues, e->length);
  expr(e, n->b);
  jump_to(e, OP_JUMP_TRUE, top);
  patch_list(e, c.breaks, e->length);
}

static void for_(emitter *e, node *n) {
  scope *saved = e->scope;
  pending_labels labels = pending;
  pending.count = 0;
  enter_scope(e, n->scope);
  if (n->a) {
    if (n->a->kind == N_VariableDeclaration) declaration(e, n->a);
    else expr(e, n->a), op(e, OP_DROP);
  }
  pending = labels;
  control c;
  push_control(e, &c, CT_LOOP);
  renew_scope(e, n->scope);
  uint32_t top = e->length;
  uint32_t exit = 0;
  if (n->b) expr(e, n->b), exit = jump(e, OP_JUMP_FALSE);
  statement(e, n->d);
  e->control = c.outer;
  patch_list(e, c.continues, e->length);
  renew_scope(e, n->scope);
  if (n->c) discarded(e, n->c), op(e, OP_DROP);
  jump_to(e, OP_JUMP, top);
  if (n->b) land(e, exit);
  patch_list(e, c.breaks, e->length);
  e->scope = saved;
}

// The left side of for-in and for-of, with the value on top of the stack.
static void for_target(emitter *e, node *left) {
  if (left->kind == N_VariableDeclaration) bind_pattern(e, left->list.items[0]->a, left->op != DECL_VAR);
  else bind_pattern(e, left, false);
}

static void for_in(emitter *e, node *n) {
  scope *saved = e->scope;
  pending_labels labels = pending;
  pending.count = 0;
  enter_scope(e, n->scope);
  expr(e, n->b);
  op(e, OP_FOR_IN);  // [enumeration]
  pending = labels;
  control c;
  push_control(e, &c, CT_FOR_IN);
  uint32_t top = e->length;
  op(e, OP_FOR_IN_NEXT);  // [enumeration, key, done]
  uint32_t exit = jump(e, OP_JUMP_TRUE);
  enter_scope(e, n->scope);
  for_target(e, n->a);
  statement(e, n->c);
  e->control = c.outer;
  patch_list(e, c.continues, top);
  jump_to(e, OP_JUMP, top);
  land(e, exit);
  adjust(e, 1);
  op(e, OP_DROP);  // the key
  patch_list(e, c.breaks, e->length);
  op(e, OP_DROP);  // the enumeration
  e->scope = saved;
}

static void for_of(emitter *e, node *n) {
  bool async = n->flags & F_AWAIT;
  scope *saved = e->scope;
  pending_labels labels = pending;
  pending.count = 0;
  enter_scope(e, n->scope);
  expr(e, n->b);
  node *left = n->a->kind == N_VariableDeclaration && n->a->list.count ? n->a->list.items[0] : n->a;
  mark_range(e, left->start, n->b->end);
  op(e, async ? OP_GET_ASYNC_ITERATOR : OP_GET_ITERATOR);  // [iterator, next]
  pending = labels;
  control c;
  push_control(e, &c, async ? CT_ASYNC_FOR_OF : CT_FOR_OF);
  uint32_t top = e->length;
  if (async) op(e, OP_ITER_CALL), op(e, OP_AWAIT), op(e, OP_ITER_RESULT);
  else op(e, OP_ITER_NEXT);  // [iterator, next, value, done]
  uint32_t exit = jump(e, OP_JUMP_TRUE);
  // An exception in the binding or the body closes the iterator; so does a generator's return passing through.
  uint32_t handler = try_(e, 1);
  enter_scope(e, n->scope);
  for_target(e, n->a);
  statement(e, n->c);
  e->control = c.outer;
  patch_list(e, c.continues, e->length);
  op(e, OP_END_TRY);
  jump_to(e, OP_JUMP, top);
  land(e, handler);
  adjust(e, 1);  // [iterator, next, exception]
  op(e, OP_ITER_CLOSE_THROW);
  e->handlers--;
  land(e, exit);
  e->depth = c.depth + 1;
  op(e, OP_DROP);  // the last value
  uint32_t done = jump(e, OP_JUMP);
  patch_list(e, c.breaks, e->length);
  if (async) op(e, OP_ITER_RETURN), op(e, OP_AWAIT), op(e, OP_DROP), adjust(e, 1);
  else op(e, OP_ITER_CLOSE), adjust(e, 2);
  land(e, done);
  op(e, OP_DROP), op(e, OP_DROP);
  e->scope = saved;
}

static void switch_(emitter *e, node *n) {
  expr(e, n->a);
  scope *saved = e->scope;
  pending_labels labels = pending;
  pending.count = 0;
  enter_scope(e, n->scope);
  for (uint32_t i = 0; i < n->list.count; i++) hoist_functions(e, n->list.items[i]->list);
  pending = labels;
  control c;
  push_control(e, &c, CT_SWITCH);
  uint32_t *to_case = arena_alloc(e->arena, (n->list.count + 1) * sizeof *to_case);
  int default_case = -1;
  for (uint32_t i = 0; i < n->list.count; i++) {
    node *k = n->list.items[i];
    if (!k->a) { default_case = (int)i; continue; }
    op(e, OP_DUP);
    expr(e, k->a);
    op(e, OP_SEQ);
    to_case[i] = jump(e, OP_JUMP_TRUE);
  }
  uint32_t to_default = jump(e, OP_JUMP);
  for (uint32_t i = 0; i < n->list.count; i++) {
    node *k = n->list.items[i];
    if ((int)i == default_case) land(e, to_default);
    else land(e, to_case[i]);
    statements(e, k->list);
  }
  e->control = c.outer;
  if (default_case < 0) land(e, to_default);
  patch_list(e, c.breaks, e->length);
  op(e, OP_DROP);
  e->scope = saved;
}

static void try_statement(emitter *e, node *n) {
  int base = e->depth;
  finally_control f;
  uint32_t finally_handler = 0;
  if (n->c) {
    finally_handler = try_(e, 1);
    push_control(e, &f.c, CT_FINALLY);
    f.c.finally_body = n->c;
    f.scope = e->scope;
  }
  if (n->b) {
    uint32_t catch_handler = try_(e, 0);
    control h;
    push_control(e, &h, CT_HANDLER);
    statement(e, n->a);
    e->control = h.outer;
    op(e, OP_END_TRY);
    e->handlers--;
    uint32_t over = jump(e, OP_JUMP);
    land(e, catch_handler);
    e->depth = base + 1;  // the exception
    node *k = n->b;
    scope *saved = e->scope;
    enter_scope(e, k->scope);
    if (k->a) bind_pattern(e, k->a, true);
    else op(e, OP_DROP);
    statement(e, k->b);
    e->scope = saved;
    land(e, over);
  } else {
    statement(e, n->a);
  }
  if (n->c) {
    e->control = f.c.outer;
    op(e, OP_END_TRY);
    e->handlers--;
    statement(e, n->c);
    uint32_t over = jump(e, OP_JUMP);
    land(e, finally_handler);
    e->depth = base + 1;
    int t = temp(e);
    op_u32(e, OP_SET_LOCAL, (uint32_t)t), op(e, OP_DROP);
    statement(e, n->c);
    op_u32(e, OP_GET_LOCAL, (uint32_t)t);
    op(e, OP_THROW);
    land(e, over);
  }
}

static bool labelable(node *n) {
  return n->kind == N_ForStatement || n->kind == N_ForInStatement || n->kind == N_ForOfStatement ||
         n->kind == N_WhileStatement || n->kind == N_DoWhileStatement || n->kind == N_SwitchStatement ||
         n->kind == N_LabeledStatement;
}

// An expression whose value is dropped: x++ there is ++x, without keeping the old value (JavaScriptCore's
// ignoredResult). A value is still left for the caller's DROP.
static void discarded(emitter *e, node *n) {
  if (n->kind == N_UpdateExpression && !(n->flags & F_PREFIX) && n->a->kind == N_Identifier) {
    int o = n->op == T_INC ? OP_INC : OP_DEC;
    read_modify_write(e, n->a, combine_update, &o, false);
    return;
  }
  expr(e, n);
}

static void statement(emitter *e, node *n) {
  if (!n) return;
  switch (n->kind) {
  case N_ExpressionStatement:
    mark_line(e, n);
    if (e->completion < 0) { discarded(e, n->a); op(e, OP_DROP); return; }
    expr(e, n->a);
    if (e->completion >= 0) op_u32(e, OP_SET_LOCAL, (uint32_t)e->completion);
    op(e, OP_DROP);
    return;
  case N_VariableDeclaration: declaration(e, n); return;
  case N_FunctionDeclaration: case N_EmptyStatement: return;
  case N_ClassDeclaration:
    mark_line(e, n);
    class_(e, n, span_string(e, n->a->name));
    store_name(e, n->a->name, true, false);
    return;
  case N_BlockStatement: block(e, n, n->list); return;
  case N_ReturnStatement: mark_line(e, n); return_(e, n->a); return;
  case N_IfStatement: {
    mark_line(e, n);
    expr(e, n->a);
    uint32_t otherwise = jump(e, OP_JUMP_FALSE);
    statement(e, n->b);
    if (n->c) {
      uint32_t done = jump(e, OP_JUMP);
      land(e, otherwise);
      statement(e, n->c);
      land(e, done);
    } else {
      land(e, otherwise);
    }
    return;
  }
  case N_WhileStatement: mark_line(e, n); while_(e, n); return;
  case N_DoWhileStatement: do_while(e, n); return;
  case N_ForStatement: mark_line(e, n); for_(e, n); return;
  case N_ForInStatement: mark_line(e, n); for_in(e, n); return;
  case N_ForOfStatement: mark_line(e, n); for_of(e, n); return;
  case N_BreakStatement: jump_out(e, n, false); return;
  case N_ContinueStatement: jump_out(e, n, true); return;
  case N_ThrowStatement: mark_line(e, n); expr(e, n->a); op(e, OP_THROW); return;
  case N_TryStatement: try_statement(e, n); return;
  case N_SwitchStatement: mark_line(e, n); switch_(e, n); return;
  case N_LabeledStatement: {
    if (pending.count < 4) pending.labels[pending.count++] = n->a->name;
    if (labelable(n->b)) { statement(e, n->b); return; }
    control c;
    push_control(e, &c, CT_LABEL);
    statement(e, n->b);
    e->control = c.outer;
    patch_list(e, c.breaks, e->length);
    return;
  }
  case N_DebuggerStatement: op(e, OP_DEBUGGER); return;
  case N_WithStatement: {
    mark_line(e, n);
    expr(e, n->a);
    scope *w = n->scope;
    store_internal(e, w->with_object);
    op(e, OP_DROP);
    scope *saved = e->scope;
    e->scope = w;
    statement(e, n->b);
    e->scope = saved;
    return;
  }
  default:
    compile_error(e, n, "unsupported statement: %s", node_kind_names[n->kind]);
  }
}

static void statements(emitter *e, node_list l) { for (uint32_t i = 0; i < l.count; i++) statement(e, l.items[i]); }

// ---- Functions.
static void emitter_init(emitter *e, emitter *parent, fninfo *info) {
  memset(e, 0, sizeof *e);
  e->rt = parent->rt, e->parent = parent, e->info = info, e->arena = parent->arena;
  e->fail = parent->fail, e->message = parent->message, e->fail_line = parent->fail_line, e->fail_column = parent->fail_column;
  e->source_url = parent->source_url, e->completion = -1;
  e->line_offset = parent->line_offset, e->source = parent->source;
  e->strict = parent->strict || (info->flags & CODE_STRICT);
  if (e->strict) info->flags |= CODE_STRICT;
}

static code *emitter_finish(emitter *e, value name, uint32_t param_count, uint32_t arg_slots, node *at) {
  code *c = gc_alloc(e->rt, C_CODE, sizeof(code));
  c->flags = e->info->flags;
  c->bytes = realloc(e->code, e->length ? e->length : 1);
  c->length = e->length;
  c->constants = e->constants, c->constant_count = e->constant_count;
  c->cache_count = e->cache_count;
  c->caches = calloc(e->cache_count ? e->cache_count : 1, sizeof *c->caches);
  c->captures = e->captures, c->capture_count = e->capture_count;
  free(e->capture_of);
  c->param_count = param_count, c->arg_slots = arg_slots;
  c->local_count = (uint32_t)e->info->slot_count;
  c->stack_size = (uint32_t)e->max_depth + 4;
  c->handler_depth = (uint32_t)e->max_handlers;
  c->name = name, c->source_url = e->source_url;
  for (uint32_t i = 0; i < e->line_count; i++) e->lines[i].line += e->line_offset;
  c->lines = e->lines, c->line_count = e->line_count;
  c->spans = e->spans, c->span_count = e->span_count;
  c->start_line = at ? at->line + e->line_offset : 0, c->start_column = at ? at->column + 1 : 0;
  c->source = e->source;
  if (at && !(c->flags & CODE_PROGRAM)) c->source_start = at->start, c->source_end = at->end;
  gc_account(e->rt, (ptrdiff_t)(c->length + c->constant_count * sizeof(value) + c->cache_count * sizeof(inline_cache)));
  return c;
}

// A value on top of the stack into a binding of the running function, at its first store.
static void init_binding(emitter *e, binding *b) {
  location l = locate(e, b->name, b->internal);
  l.constant = false, l.tdz = false;
  store_location(e, &l, b->name, true);
  op(e, OP_DROP);
}

static void prologue(emitter *e, node *fn) {
  fninfo *f = e->info;
  if (f->this_b && !this_is_frames(e, f->this_b)) {
    op(e, (f->flags & CODE_DERIVED) ? OP_UNINIT : OP_THIS);
    init_binding(e, f->this_b);
  }
  if (f->new_target_b) op(e, OP_NEW_TARGET), init_binding(e, f->new_target_b);
  if (f->callee_b) op(e, OP_FUNCTION_SELF), init_binding(e, f->callee_b);
  if (f->arguments_b) op(e, OP_ARGUMENTS), init_binding(e, f->arguments_b);
  if (!fn) return;
  for (binding *b = f->scope->bindings; b; b = b->next)
    if (b->kind == B_SELF) op(e, OP_FUNCTION_SELF), init_binding(e, b);
  if (f->flags & CODE_SIMPLE_PARAMS) {
    for (uint32_t i = 0; i < fn->list.count; i++) {
      binding *b = find_here(f->scope, fn->list.items[i]->name, I_NONE);
      if (b && b->captured && b->slot == (int)i) op_u32(e, OP_GET_LOCAL, i), op_u32(e, OP_NEW_BOX, i);
    }
  } else {
    for (uint32_t i = 0; i < fn->list.count; i++) {
      node *p = fn->list.items[i];
      if (p->kind == N_RestElement) {
        op_u32(e, OP_REST, i);
        bind_pattern(e, p->a, true);
      } else {
        op_u32(e, OP_ARG, i);
        bind_pattern(e, p, true);
      }
    }
  }
  if ((f->flags & CODE_CLASS_CTOR) && !(f->flags & CODE_DERIVED)) {
    op(e, OP_THIS), op(e, OP_FUNCTION_SELF), op(e, OP_INIT_FIELDS), op(e, OP_DROP);
  }
}

static code *compile_fn(emitter *parent, node *n, value name, uint32_t flags, fninfo *info) {
  if (!info) info = n->scope;
  info->flags |= flags;
  if (n->flags & F_STRICT) info->flags |= CODE_STRICT;
  bool simple = true;
  uint32_t param_count = 0;
  for (uint32_t i = 0; i < n->list.count; i++) {
    node *p = n->list.items[i];
    if (p->kind != N_Identifier) simple = false;
    if (p->kind == N_AssignmentPattern || p->kind == N_RestElement) break;
    param_count++;
  }
  for (uint32_t i = 0; i < n->list.count; i++) if (n->list.items[i]->kind != N_Identifier) simple = false;
  if (simple) info->flags |= CODE_SIMPLE_PARAMS;
  emitter e;
  emitter_init(&e, parent, info);
  e.scope = info->scope;
  enter_scope(&e, info->scope);
  prologue(&e, n);
  bool expression_body = n->kind == N_ArrowFunctionExpression && n->b->kind != N_BlockStatement;
  if (!expression_body) hoist_functions(&e, n->b->list);
  if ((info->flags & CODE_GENERATOR)) op(&e, OP_INITIAL_YIELD);
  if (expression_body) {
    mark_line(&e, n->b);
    expr(&e, n->b);
    op(&e, OP_RETURN);
  } else {
    statements(&e, n->b->list);
    if (info->flags & CODE_DERIVED) {
      op(&e, OP_UNDEFINED);
      load_this_raw(&e);
      op(&e, OP_CHECK_RETURN);
      op(&e, OP_RETURN);
    } else {
      op(&e, OP_RETURN_UNDEFINED);
    }
  }
  return emitter_finish(&e, name, param_count, simple ? n->list.count : 0, n);
}

// ---- Classes.
static code *default_constructor(emitter *parent, value name, bool derived, node *at) {
  fninfo *f = arena_alloc(parent->arena, sizeof *f);
  f->parent = parent->info;
  f->flags = CODE_STRICT | CODE_METHOD | CODE_CLASS_CTOR | CODE_CONSTRUCTOR | (derived ? CODE_DERIVED : 0);
  f->slots_assigned = true;
  emitter e;
  emitter_init(&e, parent, f);
  if (derived) {
    op(&e, OP_FUNCTION_SELF), op(&e, OP_NEW_TARGET), op_u32(&e, OP_REST, 0);
    op(&e, OP_SUPER_CALL_SPREAD);
    op(&e, OP_FUNCTION_SELF), op(&e, OP_INIT_FIELDS);
    op(&e, OP_RETURN);
  } else {
    op(&e, OP_THIS), op(&e, OP_FUNCTION_SELF), op(&e, OP_INIT_FIELDS), op(&e, OP_DROP);
    op(&e, OP_RETURN_UNDEFINED);
  }
  return emitter_finish(&e, name, 0, 0, at);
}

static bool is_private(node *m) { return m->a && m->a->kind == N_PrivateIdentifier; }
static bool is_static(node *m) { return m->kind == N_StaticBlock || (m->flags & F_STATIC); }

static value method_name(emitter *e, node *m) {
  value name = key_name(e, m->a);
  if (m->op == PROP_GET || m->op == PROP_SET) {
    builder b;
    sb_init(&b);
    sb_ascii(&b, m->op == PROP_GET ? "get " : "set ");
    sb_string(&b, as_string(name));
    name = sb_finish(e->rt, &b);
  }
  return name;
}

// The instance initializer (private methods, then fields) or the static one (static private methods, then static
// fields and blocks in order). Null when there is nothing for it to do.
static code *initializer(emitter *parent, node *cls, fninfo *f, bool statics) {
  node *body = cls->c;
  bool any = false;
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if (is_static(m) != statics) continue;
    if (m->kind == N_PropertyDefinition || m->kind == N_StaticBlock || (m->kind == N_MethodDefinition && is_private(m))) any = true;
  }
  if (!any) return NULL;
  emitter e;
  emitter_init(&e, parent, f);
  e.scope = f->scope;
  enter_scope(&e, f->scope);
  prologue(&e, NULL);
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if (m->kind != N_MethodDefinition || !is_private(m) || is_static(m) != statics) continue;
    op(&e, OP_THIS);
    private_load(&e, m->a);
    closure(&e, m->b, method_name(&e, m), CODE_METHOD);
    if (m->op == PROP_GET || m->op == PROP_SET) op(&e, OP_DEFINE_PRIVATE_ACCESSOR), byte(&e, m->op == PROP_GET ? 1 : 2);
    else op(&e, OP_DEFINE_PRIVATE);
    op(&e, OP_DROP);
  }
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if (is_static(m) != statics) continue;
    if (m->kind == N_StaticBlock) { block(&e, m, m->list); continue; }
    if (m->kind != N_PropertyDefinition) continue;
    mark_line(&e, m);
    op(&e, OP_THIS);
    if (is_private(m)) {
      private_load(&e, m->a);
      if (m->b) named_expr(&e, m->b, key_name(&e, m->a));
      else op(&e, OP_UNDEFINED);
      op(&e, OP_DEFINE_PRIVATE);
    } else if (m->flags & F_COMPUTED) {
      location l = locate(&e, (span){ (const char *)m, sizeof(void *) }, I_FIELD_KEY);
      load_location(&e, &l, l.b->name, false);
      if (m->b) named_expr(&e, m->b, ATOM(e.rt, empty));
      else op(&e, OP_UNDEFINED);
      op(&e, OP_DEFINE_ELEM), byte(&e, m->b && anonymous_fn(m->b));
    } else {
      if (m->b) named_expr(&e, m->b, key_name(&e, m->a));
      else op(&e, OP_UNDEFINED);
      field_op(&e, OP_DEFINE_FIELD, key_constant(&e, m->a));
    }
    op(&e, OP_DROP);
  }
  op(&e, OP_RETURN_UNDEFINED);
  return emitter_finish(&e, ATOM(e.rt, empty), 0, 0, cls);
}

static void class_(emitter *e, node *n, value name) {
  mark_line(e, n);
  scope *saved = e->scope;
  scope *cs = n->scope;
  enter_scope(e, cs);
  for (binding *b = cs->bindings; b; b = b->next) {
    if (b->internal != I_PRIVATE) continue;
    builder sb;
    sb_init(&sb);
    sb_char(&sb, '#');
    sb_string(&sb, as_string(span_string(e, b->name)));
    op_u32(e, OP_NEW_PRIVATE, constant(e, sb_finish(e->rt, &sb)));
    init_binding(e, b);
  }
  if (n->b) expr(e, n->b);
  node *body = n->c, *ctor = NULL;
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if (m->kind == N_MethodDefinition && m->op == PROP_CONSTRUCTOR) ctor = m;
  }
  code *c = ctor ? compile_fn(e, ctor->b, name, 0, NULL) : default_constructor(e, name, n->b != NULL, n);
  c->source_start = n->start, c->source_end = n->end;  // a class's constructor reads as the whole class
  op_u32(e, OP_CLASS, constant(e, cell_value(c)));
  byte(e, n->b != NULL);
  adjust(e, n->b ? 1 : 2);  // [constructor, prototype]
  for (uint32_t i = 0; i < body->list.count; i++) {
    node *m = body->list.items[i];
    if (m->kind == N_MethodDefinition && m->op != PROP_CONSTRUCTOR && !is_private(m)) {
      op(e, is_static(m) ? OP_OVER : OP_DUP);
      int kind = (m->op == PROP_GET ? 1 : m->op == PROP_SET ? 2 : 0) | 4;
      if (m->flags & F_COMPUTED) {
        expr(e, m->a), op(e, OP_TO_KEY);
        closure(e, m->b, ATOM(e->rt, empty), CODE_METHOD);
        op(e, OP_DEFINE_METHOD_ELEM), byte(e, (uint8_t)kind);
      } else {
        closure(e, m->b, method_name(e, m), CODE_METHOD);
        op_u32(e, OP_DEFINE_METHOD, key_constant(e, m->a)), byte(e, (uint8_t)kind);
      }
      op(e, OP_DROP);
    } else if (m->kind == N_PropertyDefinition && (m->flags & F_COMPUTED) && !is_private(m)) {
      expr(e, m->a), op(e, OP_TO_KEY);
      binding *b = find_here(cs, (span){ (const char *)m, sizeof(void *) }, I_FIELD_KEY);
      init_binding(e, b);
    }
  }
  if (n->a) {
    op(e, OP_OVER);
    location l = locate(e, n->a->name, I_NONE);
    l.constant = false;
    store_location(e, &l, n->a->name, true);
    op(e, OP_DROP);
  }
  code *fields = initializer(e, n, cs->fields, false);
  if (fields) op_u32(e, OP_CLOSURE, constant(e, cell_value(fields))), op(e, OP_SET_FIELDS);
  code *statics = initializer(e, n, cs->statics, true);
  if (statics) {
    op(e, OP_OVER);
    op_u32(e, OP_CLOSURE, constant(e, cell_value(statics)));
    op(e, OP_SET_HOME);
    op_u32(e, OP_CALL, 0), adjust(e, -1);
    op(e, OP_DROP);
  }
  op(e, OP_DROP);  // the prototype
  e->scope = saved;
}

// ---- Programs.
const uint8_t opcode_sizes[OP_COUNT] = {
#define OPCODE_SIZE(name, size) size,
  OPCODES(OPCODE_SIZE)
#undef OPCODE_SIZE
};
const char *const opcode_names[OP_COUNT] = {
#define OPCODE_NAME(name, size) #name,
  OPCODES(OPCODE_NAME)
#undef OPCODE_NAME
};

static void free_emitter(emitter *e) {
  free(e->code), free(e->constants), free(e->captures), free(e->capture_of), free(e->lines);
}

value compile_script(runtime *rt, const char *source, size_t length, value source_url, int start_line, bool strict) {
  arena a = { 0 };
  parse_result r = parse_source(&a, source, length, 0);
  if (!r.program) {
    arena_free(&a);
    return throw_error(rt, E_SYNTAX, "%s", r.message);
  }
  if (strict) r.program->flags |= F_STRICT;
  jmp_buf fail;
  char message[256];
  uint32_t line = 0, column = 0;
  rt->gc_paused++;
  emitter top;
  memset(&top, 0, sizeof top);
  if (setjmp(fail)) {
    free_emitter(&top);
    rt->gc_paused--;
    arena_free(&a);
    return throw_error(rt, E_SYNTAX, "%s", message);
  }
  analyzer A = { rt, &a, NULL, NULL, &fail, message, &line, &column };
  fninfo *f = arena_alloc(&a, sizeof *f);
  f->node = r.program, f->program = true;
  f->flags = CODE_PROGRAM | ((r.program->flags & F_STRICT) ? CODE_STRICT : 0);
  A.fn = f;
  f->scope = new_scope(&A, SC_FUNCTION);
  A.scope = f->scope;
  r.program->scope = f;
  for (uint32_t i = 0; i < r.program->list.count; i++) {
    node *st = r.program->list.items[i];
    hoist_vars(&A, st, f->scope);
    if (st->kind == N_FunctionDeclaration && st->a) declare(&A, f->scope, st->a->name, B_FUNCTION, I_NONE);
  }
  declare_lexicals(&A, r.program->list, f->scope, true);
  an_list(&A, r.program->list);

  top.rt = rt, top.info = f, top.arena = &a, top.fail = &fail, top.message = message;
  top.fail_line = &line, top.fail_column = &column, top.source_url = source_url;
  top.line_offset = start_line > 0 ? (uint32_t)start_line - 1 : 0;
  top.strict = f->flags & CODE_STRICT;
  top.source = gc_alloc(rt, C_HOLDER, sizeof(source_text) + length + 1);
  top.source->length = length;
  memcpy(top.source->bytes, source, length);
  top.scope = f->scope;
  enter_scope(&top, f->scope);
  top.completion = temp(&top);
  for (binding *b = f->scope->bindings; b; b = b->next) {
    if (!global_binding(f->scope, b)) continue;
    if (b->kind == B_VAR) op_u32(&top, OP_DECLARE_VAR, atom_constant(&top, b->name));
    else if (b->kind != B_FUNCTION) op_u32(&top, OP_DECLARE_LEX, atom_constant(&top, b->name)), byte(&top, b->kind == B_CONST);
  }
  for (uint32_t i = 0; i < r.program->list.count; i++) {
    node *st = r.program->list.items[i];
    if (st->kind != N_FunctionDeclaration || !st->a) continue;
    closure(&top, st, span_string(&top, st->a->name), 0);
    op_u32(&top, OP_DECLARE_FUNCTION, atom_constant(&top, st->a->name));
  }
  prologue(&top, NULL);
  statements(&top, r.program->list);
  op_u32(&top, OP_GET_LOCAL, (uint32_t)top.completion);
  op(&top, OP_RETURN);
  code *c = emitter_finish(&top, ATOM(rt, empty), 0, 0, r.program);
  rt->gc_paused--;
  arena_free(&a);
  return cell_value(c);
}

// new Function(...) and its async and generator kinds: the source of a function expression, compiled and run.
value compile_function(runtime *rt, const char *params, size_t params_length, const char *body, size_t body_length,
                       value source_url, int kind) {
  static const char *const heads[] = { "(function anonymous(", "(async function anonymous(", "(function* anonymous(",
                                       "(async function* anonymous(" };
  const char *head = heads[kind & 3];
  size_t n = strlen(head) + params_length + body_length + 16;
  char *text = malloc(n);
  if (!text) return throw_error(rt, E_RANGE, "Out of memory");
  size_t at = 0;
  memcpy(text + at, head, strlen(head)), at += strlen(head);
  memcpy(text + at, params, params_length), at += params_length;
  memcpy(text + at, "\n) {\n", 5), at += 5;
  memcpy(text + at, body, body_length), at += body_length;
  memcpy(text + at, "\n})", 3), at += 3;
  value c = compile_script(rt, text, at, source_url, 0, false);
  free(text);
  if (c == V_EXCEPTION) return c;
  return run_script(rt, c, cell_value(rt->global));
}
