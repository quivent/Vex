// The parser: tokens to a syntax tree. Recursive descent, one token of lookahead plus a peek where the grammar needs
// two. Arrow parameters and destructuring assignments are parsed as expressions first and converted once the token
// after them says what they are.
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "lexer.h"

const char *const node_kind_names[N_COUNT] = {
#define NODE_KIND(name) #name,
  NODE_KINDS(NODE_KIND)
#undef NODE_KIND
};

struct arena_block { arena_block *next; size_t used, size; _Alignas(16) char data[]; };

void *arena_alloc(arena *a, size_t size) {
  size = (size + 15) & ~(size_t)15;
  arena_block *b = a->head;
  if (!b || b->used + size > b->size) {
    size_t capacity = size > (1u << 20) ? size : (1u << 20);
    b = malloc(sizeof *b + capacity);
    b->next = a->head, b->used = 0, b->size = capacity, a->head = b;
  }
  void *p = b->data + b->used;
  b->used += size;
  memset(p, 0, size);
  return p;
}

void arena_free(arena *a) {
  while (a->head) {
    arena_block *next = a->head->next;
    free(a->head);
    a->head = next;
  }
}

#define F_PARENS (1 << 14) // an expression written in parentheses

typedef struct {
  lexer lx;
  arena *arena;
  int module;
  int in_function, in_async, in_generator;
  int no_in;          // `in` is not an operator here (a for head)
  uint32_t last_end;  // where the previous token ended
} parser;

typedef struct { uint32_t start, line, column; } mark;
typedef struct { node **items; uint32_t count, capacity; } list_builder;

#define CUR (p->lx.token)

static node *statement(parser *p);
static node *expression(parser *p);
static node *assignment(parser *p);
static node *lhs(parser *p);
static node *unary(parser *p);
static node *binding_target(parser *p);
static node *class_(parser *p, int kind);
static node *template_literal(parser *p, int tagged);

static mark here(parser *p) { return (mark){ CUR.start, CUR.line, CUR.column }; }

static node *make(parser *p, int kind, mark m) {
  node *n = arena_alloc(p->arena, sizeof *n);
  n->kind = (uint8_t)kind, n->start = m.start, n->line = m.line, n->column = m.column;
  return n;
}
static node *finish(parser *p, node *n) { n->end = p->last_end; return n; }

static void push(list_builder *b, node *n) {
  if (b->count == b->capacity) b->capacity = b->capacity ? b->capacity * 2 : 8, b->items = realloc(b->items, b->capacity * sizeof *b->items);
  b->items[b->count++] = n;
}
static node_list done(parser *p, list_builder *b) {
  node_list l = { NULL, b->count };
  if (b->count) l.items = arena_alloc(p->arena, b->count * sizeof *l.items), memcpy(l.items, b->items, b->count * sizeof *l.items);
  free(b->items);
  return l;
}

_Noreturn static void fail_at(parser *p, uint32_t at, const char *message) { lex_fail(&p->lx, at, "%s", message); }
_Noreturn static void unexpected(parser *p) {
  if (CUR.type == T_NAME) lex_fail(&p->lx, CUR.start, "unexpected '%.*s'", (int)CUR.name.n, CUR.name.p);
  lex_fail(&p->lx, CUR.start, "unexpected %s", token_spellings[CUR.type]);
}

static void next(parser *p) { p->last_end = CUR.end, lex_next(&p->lx); }
static int is(parser *p, int type) { return CUR.type == type; }
static int is_kw(parser *p, int keyword) { return CUR.type == T_NAME && CUR.keyword == keyword; }
static int eat(parser *p, int type) { if (CUR.type != type) return 0; next(p); return 1; }
static int eat_kw(parser *p, int keyword) { if (!is_kw(p, keyword)) return 0; next(p); return 1; }
static void expect(parser *p, int type) {
  if (CUR.type != type) lex_fail(&p->lx, CUR.start, "expected %s", token_spellings[type]);
  next(p);
}
static void expect_kw(parser *p, int keyword, const char *spelling) {
  if (!is_kw(p, keyword)) lex_fail(&p->lx, CUR.start, "expected %s", spelling);
  next(p);
}
static token peek(parser *p) {
  lexer saved = p->lx;
  lex_next(&p->lx);
  token t = p->lx.token;
  p->lx = saved;
  return t;
}
static void semicolon(parser *p) {
  if (eat(p, T_SEMI) || is(p, T_RBRACE) || is(p, T_EOF) || CUR.newline_before) return;
  unexpected(p);
}

static int reserved(int k) {
  switch (k) {
  case K_break: case K_case: case K_catch: case K_class: case K_const: case K_continue: case K_debugger:
  case K_default: case K_delete: case K_do: case K_else: case K_export: case K_extends: case K_false:
  case K_finally: case K_for: case K_function: case K_if: case K_import: case K_in: case K_instanceof:
  case K_new: case K_null: case K_return: case K_super: case K_switch: case K_this: case K_throw: case K_true:
  case K_try: case K_typeof: case K_var: case K_void: case K_while: case K_with: case K_enum:
    return 1;
  default:
    return 0;
  }
}
static int await_here(parser *p) { return p->in_async || (p->module && !p->in_function); }

static node *identifier(parser *p) {
  if (CUR.type != T_NAME) unexpected(p);
  node *n = make(p, N_Identifier, here(p));
  n->name = CUR.name;
  next(p);
  return finish(p, n);
}
static node *binding_identifier(parser *p) {
  if (CUR.type != T_NAME || reserved(CUR.keyword)) unexpected(p);
  return identifier(p);
}

static node *string_literal(parser *p) {
  if (CUR.type != T_STRING) unexpected(p);
  node *n = make(p, N_Literal, here(p));
  n->op = LIT_STRING, n->text = CUR.text;
  next(p);
  return finish(p, n);
}

static node *literal(parser *p) {
  node *n = make(p, N_Literal, here(p));
  switch (CUR.type) {
  case T_STRING: n->op = LIT_STRING, n->text = CUR.text; break;
  case T_NUMBER: n->op = LIT_NUMBER, n->number = CUR.number; break;
  case T_BIGINT: n->op = LIT_BIGINT, n->name = CUR.name; break;
  case T_REGEX: n->op = LIT_REGEX, n->name = CUR.name, n->extra = CUR.extra; break;
  default:
    n->op = CUR.keyword == K_null ? LIT_NULL : CUR.keyword == K_true ? LIT_TRUE : LIT_FALSE;
  }
  next(p);
  return finish(p, n);
}

// An expression in a place that becomes a pattern: [a, b] = …, ({a} = …), (a, b) => …, for (x of …).
static node *to_pattern(parser *p, node *e) {
  if (!e) return e;
  switch (e->kind) {
  case N_Identifier: case N_MemberExpression: case N_ObjectPattern: case N_ArrayPattern: case N_AssignmentPattern:
  case N_RestElement:
    return e;
  case N_ObjectExpression:
    e->kind = N_ObjectPattern;
    for (uint32_t i = 0; i < e->list.count; i++) {
      node *prop = e->list.items[i];
      if (prop->kind == N_SpreadElement) prop->kind = N_RestElement, prop->a = to_pattern(p, prop->a);
      else if (prop->b != prop->a) prop->b = to_pattern(p, prop->b);
    }
    return e;
  case N_ArrayExpression:
    e->kind = N_ArrayPattern;
    for (uint32_t i = 0; i < e->list.count; i++) {
      node *item = e->list.items[i];
      if (!item) continue;
      if (item->kind == N_SpreadElement) item->kind = N_RestElement, item->a = to_pattern(p, item->a);
      else e->list.items[i] = to_pattern(p, item);
    }
    return e;
  case N_AssignmentExpression:
    if (e->op != T_ASSIGN) break;
    e->kind = N_AssignmentPattern, e->op = 0;
    return e;
  }
  fail_at(p, e->start, "not something that can be assigned to");
}

// The parameters of a function, from (.
static void parameters(parser *p, node *f) {
  list_builder params = { 0 };
  expect(p, T_LPAREN);
  while (!is(p, T_RPAREN)) {
    if (is(p, T_ELLIPSIS)) {
      node *rest = make(p, N_RestElement, here(p));
      next(p);
      rest->a = binding_target(p);
      push(&params, finish(p, rest));
    } else {
      mark m = here(p);
      node *target = binding_target(p);
      if (eat(p, T_ASSIGN)) {
        node *d = make(p, N_AssignmentPattern, m);
        d->a = target, d->b = assignment(p);
        target = finish(p, d);
      }
      push(&params, target);
    }
    if (!is(p, T_RPAREN)) expect(p, T_COMMA);
  }
  next(p);
  f->list = done(p, &params);
}

// A directive prologue with "use strict" (written exactly so, without escapes).
static bool use_strict(parser *p, node_list list) {
  for (uint32_t i = 0; i < list.count; i++) {
    node *s = list.items[i];
    if (!s || s->kind != N_ExpressionStatement || !s->a || s->a->kind != N_Literal || s->a->op != LIT_STRING) return false;
    const char *raw = p->lx.source + s->a->start;
    if (s->a->end - s->a->start == 12 && (!strncmp(raw, "'use strict'", 12) || !strncmp(raw, "\"use strict\"", 12))) return true;
  }
  return false;
}

static node *function_body(parser *p) {
  node *body = make(p, N_BlockStatement, here(p));
  list_builder statements = { 0 };
  expect(p, T_LBRACE);
  while (!is(p, T_RBRACE)) push(&statements, statement(p));
  next(p);
  body->list = done(p, &statements);
  return finish(p, body);
}

// Parameters and body, in the function's own context.
static void function_rest(parser *p, node *f) {
  int in_function = p->in_function, in_async = p->in_async, in_generator = p->in_generator, no_in = p->no_in;
  p->in_function = 1, p->in_async = !!(f->flags & F_ASYNC), p->in_generator = !!(f->flags & F_GENERATOR), p->no_in = 0;
  parameters(p, f);
  f->b = function_body(p);
  if (use_strict(p, f->b->list)) f->flags |= F_STRICT;
  p->in_function = in_function, p->in_async = in_async, p->in_generator = in_generator, p->no_in = no_in;
  finish(p, f);
}

// After `function` (and `async` before it). A declaration's name may be missing only after `export default`.
static node *function(parser *p, int kind, mark m, uint16_t flags, int name_required) {
  if (eat(p, T_STAR)) flags |= F_GENERATOR;
  node *f = make(p, kind, m);
  f->flags = flags;
  if (is(p, T_NAME)) {
    // The name of a generator or async function expression is bound inside it, but its own context reads it.
    f->a = binding_identifier(p);
  } else if (name_required) {
    unexpected(p);
  }
  function_rest(p, f);
  return f;
}

static node *method(parser *p, uint16_t flags) {
  node *f = make(p, N_FunctionExpression, here(p));
  f->flags = flags & (F_ASYNC | F_GENERATOR);
  function_rest(p, f);
  return f;
}

static node *arrow(parser *p, mark m, node_list params, int async) {
  node *f = make(p, N_ArrowFunctionExpression, m);
  f->list = params;
  if (async) f->flags |= F_ASYNC;
  expect(p, T_ARROW);
  int in_function = p->in_function, in_async = p->in_async, in_generator = p->in_generator;
  p->in_function = 1, p->in_async = async, p->in_generator = 0;
  if (is(p, T_LBRACE)) {
    int no_in = p->no_in;
    p->no_in = 0;
    f->b = function_body(p);
    if (use_strict(p, f->b->list)) f->flags |= F_STRICT;
    p->no_in = no_in;
  } else {
    f->flags |= F_EXPRESSION;
    f->b = assignment(p);
  }
  p->in_function = in_function, p->in_async = in_async, p->in_generator = in_generator;
  return finish(p, f);
}

static node_list single(parser *p, node *n) {
  list_builder b = { 0 };
  push(&b, n);
  return done(p, &b);
}

// Arguments, from (.
static node_list arguments(parser *p) {
  list_builder args = { 0 };
  int no_in = p->no_in;
  p->no_in = 0;
  expect(p, T_LPAREN);
  while (!is(p, T_RPAREN)) {
    if (is(p, T_ELLIPSIS)) {
      node *spread = make(p, N_SpreadElement, here(p));
      next(p);
      spread->a = assignment(p);
      push(&args, finish(p, spread));
    } else {
      push(&args, assignment(p));
    }
    if (!is(p, T_RPAREN)) expect(p, T_COMMA);
  }
  next(p);
  p->no_in = no_in;
  return done(p, &args);
}

// A property's key: a name, a string, a number, a #name, or [computed].
static node *property_key(parser *p, uint16_t *flags) {
  if (is(p, T_LBRACKET)) {
    int no_in = p->no_in;
    p->no_in = 0;
    next(p);
    node *key = assignment(p);
    expect(p, T_RBRACKET);
    p->no_in = no_in;
    *flags |= F_COMPUTED;
    return key;
  }
  if (is(p, T_STRING) || is(p, T_NUMBER) || is(p, T_BIGINT)) return literal(p);
  if (is(p, T_PRIVATE)) {
    node *n = make(p, N_PrivateIdentifier, here(p));
    n->name = CUR.name;
    next(p);
    return finish(p, n);
  }
  return identifier(p);
}

// Is the name at the cursor a modifier (get, set, async, static), or the key itself?
static int modifier(parser *p) {
  token t = peek(p);
  return !(t.type == T_LPAREN || t.type == T_ASSIGN || t.type == T_SEMI || t.type == T_RBRACE || t.type == T_COMMA ||
           t.type == T_COLON || t.type == T_EOF);
}

static node *object_literal(parser *p) {
  node *o = make(p, N_ObjectExpression, here(p));
  list_builder props = { 0 };
  int no_in = p->no_in;
  p->no_in = 0;
  next(p);
  while (!is(p, T_RBRACE)) {
    mark m = here(p);
    if (is(p, T_ELLIPSIS)) {
      node *spread = make(p, N_SpreadElement, m);
      next(p);
      spread->a = assignment(p);
      push(&props, finish(p, spread));
    } else {
      node *prop = make(p, N_Property, m);
      uint16_t flags = 0;
      int kind = PROP_INIT;
      if (is_kw(p, K_async) && modifier(p) && !peek(p).newline_before) flags |= F_ASYNC, next(p);
      if (eat(p, T_STAR)) flags |= F_GENERATOR;
      if (!flags && (is_kw(p, K_get) || is_kw(p, K_set)) && modifier(p)) kind = CUR.keyword == K_get ? PROP_GET : PROP_SET, next(p);
      prop->a = property_key(p, &flags);
      if (kind != PROP_INIT || (flags & (F_ASYNC | F_GENERATOR)) || is(p, T_LPAREN)) {
        prop->b = method(p, flags);
        if (kind == PROP_INIT) kind = PROP_METHOD;
      } else if (eat(p, T_COLON)) {
        prop->b = assignment(p);
      } else {
        if (prop->a->kind != N_Identifier || (flags & F_COMPUTED)) unexpected(p);
        flags |= F_SHORTHAND;
        if (is(p, T_ASSIGN)) {
          // {a = 1}: valid only once this object becomes a pattern.
          node *d = make(p, N_AssignmentPattern, m);
          next(p);
          d->a = prop->a, d->b = assignment(p);
          prop->b = finish(p, d);
          flags |= F_COVER;
        } else {
          prop->b = prop->a;
        }
      }
      prop->op = (uint8_t)kind, prop->flags = flags & (uint16_t)~(F_ASYNC | F_GENERATOR);
      push(&props, finish(p, prop));
    }
    if (!is(p, T_RBRACE)) expect(p, T_COMMA);
  }
  next(p);
  p->no_in = no_in;
  o->list = done(p, &props);
  return finish(p, o);
}

static node *array_literal(parser *p) {
  node *a = make(p, N_ArrayExpression, here(p));
  list_builder items = { 0 };
  int no_in = p->no_in;
  p->no_in = 0;
  next(p);
  while (!is(p, T_RBRACKET)) {
    if (is(p, T_COMMA)) { next(p), push(&items, NULL); continue; }
    if (is(p, T_ELLIPSIS)) {
      node *spread = make(p, N_SpreadElement, here(p));
      next(p);
      spread->a = assignment(p);
      push(&items, finish(p, spread));
    } else {
      push(&items, assignment(p));
    }
    if (!is(p, T_RBRACKET)) expect(p, T_COMMA);
  }
  next(p);
  p->no_in = no_in;
  a->list = done(p, &items);
  return finish(p, a);
}

// ( … ): a parenthesized expression, or an arrow's parameters.
static node *parenthesized(parser *p) {
  mark m = here(p);
  list_builder items = { 0 };
  int no_in = p->no_in, rest = 0, trailing = 0;
  p->no_in = 0;
  next(p);
  while (!is(p, T_RPAREN)) {
    if (is(p, T_ELLIPSIS)) {
      node *r = make(p, N_RestElement, here(p));
      next(p);
      r->a = binding_target(p);
      push(&items, finish(p, r));
      rest = 1;
    } else {
      push(&items, assignment(p));
    }
    if (!is(p, T_RPAREN)) {
      expect(p, T_COMMA);
      if (is(p, T_RPAREN)) trailing = 1;
    }
  }
  next(p);
  p->no_in = no_in;
  if (is(p, T_ARROW) && !CUR.newline_before) {
    for (uint32_t i = 0; i < items.count; i++) items.items[i] = to_pattern(p, items.items[i]);
    return arrow(p, m, done(p, &items), 0);
  }
  if (!items.count || rest || trailing) free(items.items), fail_at(p, m.start, "malformed parenthesized expression");
  node *e;
  if (items.count == 1) {
    e = items.items[0];
    free(items.items);
  } else {
    e = make(p, N_SequenceExpression, (mark){ items.items[0]->start, items.items[0]->line, items.items[0]->column });
    e->list = done(p, &items);
    e->end = e->list.items[e->list.count - 1]->end;
  }
  e->flags |= F_PARENS;
  return e;
}

static node *primary(parser *p) {
  mark m = here(p);
  switch (CUR.type) {
  case T_NUMBER: case T_STRING: case T_BIGINT:
    return literal(p);
  case T_SLASH: case T_SLASH_ASSIGN:
    lex_regex(&p->lx);
    return literal(p);
  case T_TEMPLATE:
    return template_literal(p, 0);
  case T_LBRACKET:
    return array_literal(p);
  case T_LBRACE:
    return object_literal(p);
  case T_LPAREN:
    return parenthesized(p);
  case T_PRIVATE: {
    // Only `#name in object` reaches here.
    node *n = make(p, N_PrivateIdentifier, m);
    n->name = CUR.name;
    next(p);
    if (!is_kw(p, K_in)) unexpected(p);
    return finish(p, n);
  }
  case T_NAME:
    switch (CUR.keyword) {
    case K_this: { node *n = make(p, N_ThisExpression, m); next(p); return finish(p, n); }
    case K_null: case K_true: case K_false: return literal(p);
    case K_function: next(p); return function(p, N_FunctionExpression, m, 0, 0);
    case K_class: return class_(p, N_ClassExpression);
    case K_async: {
      token t = peek(p);
      if (t.type == T_NAME && t.keyword == K_function && !t.newline_before) {
        next(p), next(p);
        return function(p, N_FunctionExpression, m, F_ASYNC, 0);
      }
      return identifier(p);
    }
    case K_import: {
      next(p);
      if (eat(p, T_DOT)) {
        node *meta = make(p, N_MetaProperty, m);
        meta->a = make(p, N_Identifier, m);
        meta->a->name = (span){ "import", 6 }, meta->a->end = m.start + 6;
        if (!is_kw(p, K_meta)) unexpected(p);
        meta->b = identifier(p);
        return finish(p, meta);
      }
      node *call = make(p, N_ImportExpression, m);
      int no_in = p->no_in;
      p->no_in = 0;
      expect(p, T_LPAREN);
      call->a = assignment(p);
      if (eat(p, T_COMMA) && !is(p, T_RPAREN)) {
        call->b = assignment(p);
        eat(p, T_COMMA);
      }
      expect(p, T_RPAREN);
      p->no_in = no_in;
      return finish(p, call);
    }
    default:
      if (reserved(CUR.keyword)) unexpected(p);
      return identifier(p);
    }
  default:
    unexpected(p);
  }
}

static node *template_literal(parser *p, int tagged) {
  node *t = make(p, N_TemplateLiteral, here(p));
  list_builder quasis = { 0 }, expressions = { 0 };
  int no_in = p->no_in;
  p->no_in = 0;
  for (;;) {
    if (CUR.type != T_TEMPLATE) unexpected(p);
    node *piece = make(p, N_TemplateElement, here(p));
    piece->name = CUR.name, piece->text = CUR.text;
    if (CUR.bad_escape) {
      if (!tagged) fail_at(p, CUR.start, "malformed escape in a template");
      piece->flags |= F_BAD_ESCAPE;
    }
    piece->end = CUR.end;
    push(&quasis, piece);
    if (CUR.tail) { next(p); break; }
    next(p);
    push(&expressions, expression(p));
    if (!is(p, T_RBRACE)) unexpected(p);
    lex_template_continue(&p->lx);
  }
  p->no_in = no_in;
  t->list = done(p, &quasis), t->list2 = done(p, &expressions);
  return finish(p, t);
}

static node *member_name(parser *p) {
  if (is(p, T_PRIVATE)) {
    node *n = make(p, N_PrivateIdentifier, here(p));
    n->name = CUR.name;
    next(p);
    return finish(p, n);
  }
  return identifier(p);
}

// Members, calls, tagged templates and optional chains after `e`.
static node *subscripts(parser *p, node *e, mark m, int no_calls) {
  if (e->kind == N_ArrowFunctionExpression && !(e->flags & F_PARENS)) return e;
  int chained = 0;
  node *base = e;
  for (;;) {
    int optional = 0;
    if (is(p, T_OPTIONAL)) {
      if (no_calls) break;
      next(p);
      chained = optional = 1;
      if (!is(p, T_LPAREN) && !is(p, T_LBRACKET)) {
        node *member = make(p, N_MemberExpression, m);
        member->a = e, member->b = member_name(p), member->flags = F_OPTIONAL;
        e = finish(p, member);
        continue;
      }
    }
    if (!optional && eat(p, T_DOT)) {
      node *member = make(p, N_MemberExpression, m);
      member->a = e, member->b = member_name(p);
      e = finish(p, member);
    } else if (is(p, T_LBRACKET)) {
      node *member = make(p, N_MemberExpression, m);
      int no_in = p->no_in;
      p->no_in = 0;
      next(p);
      member->a = e, member->b = expression(p), member->flags = F_COMPUTED | (optional ? F_OPTIONAL : 0);
      expect(p, T_RBRACKET);
      p->no_in = no_in;
      e = finish(p, member);
    } else if (!no_calls && is(p, T_LPAREN)) {
      int async_arrow = e == base && e->kind == N_Identifier && !(e->flags & F_PARENS) && e->name.n == 5 &&
                        !memcmp(e->name.p, "async", 5) && e->end == e->start + 5 && !CUR.newline_before;
      node_list args = arguments(p);
      if (async_arrow && is(p, T_ARROW) && !CUR.newline_before) {
        for (uint32_t i = 0; i < args.count; i++) {
          node *a = args.items[i];
          if (a->kind == N_SpreadElement) a->kind = N_RestElement, a->a = to_pattern(p, a->a);
          else args.items[i] = to_pattern(p, a);
        }
        return arrow(p, m, args, 1);
      }
      node *call = make(p, N_CallExpression, m);
      call->a = e, call->list = args, call->flags = optional ? F_OPTIONAL : 0;
      e = finish(p, call);
    } else if (is(p, T_TEMPLATE) && !optional) {
      if (chained) fail_at(p, CUR.start, "a tagged template in an optional chain");
      node *tagged = make(p, N_TaggedTemplateExpression, m);
      tagged->a = e, tagged->b = template_literal(p, 1);
      e = finish(p, tagged);
    } else {
      if (optional) unexpected(p);
      break;
    }
  }
  if (chained) {
    node *chain = make(p, N_ChainExpression, m);
    chain->a = e;
    e = finish(p, chain);
  }
  return e;
}

static node *new_expression(parser *p) {
  mark m = here(p);
  next(p);
  if (eat(p, T_DOT)) {
    node *meta = make(p, N_MetaProperty, m);
    meta->a = make(p, N_Identifier, m);
    meta->a->name = (span){ "new", 3 }, meta->a->end = m.start + 3;
    if (!is_kw(p, K_target)) unexpected(p);
    meta->b = identifier(p);
    return finish(p, meta);
  }
  mark callee_mark = here(p);
  node *callee = is_kw(p, K_new) ? new_expression(p) : primary(p);
  callee = subscripts(p, callee, callee_mark, 1);
  node *n = make(p, N_NewExpression, m);
  n->a = callee;
  if (is(p, T_LPAREN)) n->list = arguments(p);
  return finish(p, n);
}

static node *lhs(parser *p) {
  mark m = here(p);
  node *e;
  if (is_kw(p, K_new)) {
    e = new_expression(p);
  } else if (is_kw(p, K_super)) {
    e = make(p, N_Super, m);
    next(p);
    finish(p, e);
  } else {
    e = primary(p);
  }
  return subscripts(p, e, m, 0);
}

static node *unary(parser *p) {
  mark m = here(p);
  if (is_kw(p, K_await) && await_here(p)) {
    node *n = make(p, N_AwaitExpression, m);
    next(p);
    n->a = unary(p);
    return finish(p, n);
  }
  int op = -1;
  switch (CUR.type) {
  case T_NOT: case T_TILDE: case T_PLUS: case T_MINUS: op = CUR.type; break;
  case T_NAME:
    op = CUR.keyword == K_typeof ? T_TYPEOF : CUR.keyword == K_void ? T_VOID : CUR.keyword == K_delete ? T_DELETE : -1;
    break;
  case T_INC: case T_DEC: {
    node *n = make(p, N_UpdateExpression, m);
    n->op = (uint8_t)CUR.type, n->flags = F_PREFIX;
    next(p);
    n->a = unary(p);
    return finish(p, n);
  }
  }
  if (op >= 0) {
    node *n = make(p, N_UnaryExpression, m);
    n->op = (uint8_t)op;
    next(p);
    n->a = unary(p);
    return finish(p, n);
  }
  node *e = lhs(p);
  if ((is(p, T_INC) || is(p, T_DEC)) && !CUR.newline_before) {
    node *n = make(p, N_UpdateExpression, m);
    n->op = (uint8_t)CUR.type, n->a = e;
    next(p);
    return finish(p, n);
  }
  return e;
}

static int precedence(parser *p, int *op) {
  *op = CUR.type;
  switch (CUR.type) {
  case T_NULLISH: case T_OR: return 1;
  case T_AND: return 2;
  case T_BAR: return 3;
  case T_CARET: return 4;
  case T_AMP: return 5;
  case T_EQ: case T_NE: case T_SEQ: case T_SNE: return 6;
  case T_LT: case T_GT: case T_LE: case T_GE: return 7;
  case T_SHL: case T_SAR: case T_SHR: return 8;
  case T_PLUS: case T_MINUS: return 9;
  case T_STAR: case T_SLASH: case T_PERCENT: return 10;
  case T_POW: return 11;
  case T_NAME:
    if (CUR.keyword == K_instanceof) return *op = T_INSTANCEOF, 7;
    if (CUR.keyword == K_in && !p->no_in) return *op = T_IN, 7;
    return 0;
  default:
    return 0;
  }
}

static node *binary(parser *p, int minimum) {
  mark m = here(p);
  // A unary operator's operand may not be the base of **: -a ** b must be written (-a) ** b or -(a ** b).
  bool bare_unary = CUR.type == T_NOT || CUR.type == T_TILDE || CUR.type == T_PLUS || CUR.type == T_MINUS ||
                    (CUR.type == T_NAME && (CUR.keyword == K_typeof || CUR.keyword == K_void || CUR.keyword == K_delete));
  node *left = unary(p);
  for (;;) {
    int op, level = precedence(p, &op);
    if (!level || level <= minimum) return left;
    if (op == T_POW && bare_unary)
      fail_at(p, CUR.start, "Unexpected token '**'. Ambiguous unary expression in the left hand side of the exponentiation "
                            "expression; parentheses must be used to disambiguate the expression.");
    bare_unary = false;
    next(p);
    node *right = binary(p, op == T_POW ? level - 1 : level);
    node *n = make(p, op == T_OR || op == T_AND || op == T_NULLISH ? N_LogicalExpression : N_BinaryExpression, m);
    n->op = (uint8_t)op, n->a = left, n->b = right;
    left = finish(p, n);
  }
}

static node *conditional(parser *p) {
  mark m = here(p);
  node *test = binary(p, 0);
  if (!is(p, T_QUESTION)) return test;
  next(p);
  node *n = make(p, N_ConditionalExpression, m);
  int no_in = p->no_in;
  p->no_in = 0;
  n->a = test, n->b = assignment(p);
  p->no_in = no_in;
  expect(p, T_COLON);
  n->c = assignment(p);
  return finish(p, n);
}

static int assignment_operator(int type) { return type >= T_ASSIGN && type <= T_NULLISH_ASSIGN; }

static node *assignment(parser *p) {
  mark m = here(p);
  if (is_kw(p, K_yield) && p->in_generator) {
    node *y = make(p, N_YieldExpression, m);
    next(p);
    if (!CUR.newline_before) {
      if (eat(p, T_STAR)) y->flags = F_DELEGATE, y->a = assignment(p);
      else if (!is(p, T_RPAREN) && !is(p, T_RBRACKET) && !is(p, T_RBRACE) && !is(p, T_COMMA) && !is(p, T_SEMI) &&
               !is(p, T_COLON) && !is(p, T_EOF) && !(is_kw(p, K_in)))
        y->a = assignment(p);
    }
    return finish(p, y);
  }
  if (is(p, T_NAME) && !reserved(CUR.keyword)) {
    token t = peek(p);
    if (t.type == T_ARROW && !t.newline_before) return arrow(p, m, single(p, binding_identifier(p)), 0);
    if (CUR.keyword == K_async && t.type == T_NAME && t.keyword != K_function && !t.newline_before) {
      next(p);
      return arrow(p, m, single(p, binding_identifier(p)), 1);
    }
  }
  node *left = conditional(p);
  if (!assignment_operator(CUR.type)) return left;
  int op = CUR.type;
  if (op == T_ASSIGN) left = to_pattern(p, left);
  next(p);
  node *n = make(p, N_AssignmentExpression, m);
  n->op = (uint8_t)op, n->a = left, n->b = assignment(p);
  return finish(p, n);
}

static node *expression(parser *p) {
  mark m = here(p);
  node *e = assignment(p);
  if (!is(p, T_COMMA)) return e;
  list_builder items = { 0 };
  push(&items, e);
  while (eat(p, T_COMMA)) push(&items, assignment(p));
  node *s = make(p, N_SequenceExpression, m);
  s->list = done(p, &items);
  return finish(p, s);
}

// ---- Patterns written as patterns: declarations and parameters.

static node *binding_element(parser *p) {
  mark m = here(p);
  node *target = binding_target(p);
  if (!is(p, T_ASSIGN)) return target;
  next(p);
  node *d = make(p, N_AssignmentPattern, m);
  d->a = target, d->b = assignment(p);
  return finish(p, d);
}

static node *binding_target(parser *p) {
  mark m = here(p);
  if (is(p, T_LBRACKET)) {
    node *a = make(p, N_ArrayPattern, m);
    list_builder items = { 0 };
    next(p);
    while (!is(p, T_RBRACKET)) {
      if (is(p, T_COMMA)) { next(p), push(&items, NULL); continue; }
      if (is(p, T_ELLIPSIS)) {
        node *rest = make(p, N_RestElement, here(p));
        next(p);
        rest->a = binding_target(p);
        push(&items, finish(p, rest));
      } else {
        push(&items, binding_element(p));
      }
      if (!is(p, T_RBRACKET)) expect(p, T_COMMA);
    }
    next(p);
    a->list = done(p, &items);
    return finish(p, a);
  }
  if (is(p, T_LBRACE)) {
    node *o = make(p, N_ObjectPattern, m);
    list_builder props = { 0 };
    next(p);
    while (!is(p, T_RBRACE)) {
      mark pm = here(p);
      if (is(p, T_ELLIPSIS)) {
        node *rest = make(p, N_RestElement, pm);
        next(p);
        rest->a = binding_target(p);
        push(&props, finish(p, rest));
      } else {
        node *prop = make(p, N_Property, pm);
        uint16_t flags = 0;
        prop->a = property_key(p, &flags);
        if (eat(p, T_COLON)) {
          prop->b = binding_element(p);
        } else {
          if (prop->a->kind != N_Identifier || (flags & F_COMPUTED)) unexpected(p);
          flags |= F_SHORTHAND;
          prop->b = prop->a;
          if (is(p, T_ASSIGN)) {
            node *d = make(p, N_AssignmentPattern, pm);
            next(p);
            d->a = prop->a, d->b = assignment(p);
            prop->b = finish(p, d);
          }
        }
        prop->flags = flags;
        push(&props, finish(p, prop));
      }
      if (!is(p, T_RBRACE)) expect(p, T_COMMA);
    }
    next(p);
    o->list = done(p, &props);
    return finish(p, o);
  }
  return binding_identifier(p);
}

// ---- Classes

static node *class_(parser *p, int kind) {
  mark m = here(p);
  next(p);
  node *c = make(p, kind, m);
  if (is(p, T_NAME) && CUR.keyword != K_extends) c->a = binding_identifier(p);
  if (eat_kw(p, K_extends)) c->b = lhs(p);
  node *body = make(p, N_ClassBody, here(p));
  list_builder members = { 0 };
  int no_in = p->no_in;
  p->no_in = 0;
  expect(p, T_LBRACE);
  while (!is(p, T_RBRACE)) {
    if (eat(p, T_SEMI)) continue;
    mark mm = here(p);
    uint16_t flags = 0;
    int kind_ = PROP_METHOD;
    if (is_kw(p, K_static) && modifier(p)) {
      next(p);
      if (is(p, T_LBRACE)) {
        node *block = make(p, N_StaticBlock, mm);
        list_builder statements = { 0 };
        int in_function = p->in_function, in_async = p->in_async, in_generator = p->in_generator;
        p->in_function = 1, p->in_async = 0, p->in_generator = 0;
        next(p);
        while (!is(p, T_RBRACE)) push(&statements, statement(p));
        next(p);
        p->in_function = in_function, p->in_async = in_async, p->in_generator = in_generator;
        block->list = done(p, &statements);
        push(&members, finish(p, block));
        continue;
      }
      flags |= F_STATIC;
    }
    uint16_t fn = 0;
    if (is_kw(p, K_async) && modifier(p) && !peek(p).newline_before) fn |= F_ASYNC, next(p);
    if (eat(p, T_STAR)) fn |= F_GENERATOR;
    if (!fn && (is_kw(p, K_get) || is_kw(p, K_set)) && modifier(p) && !peek(p).newline_before)
      kind_ = CUR.keyword == K_get ? PROP_GET : PROP_SET, next(p);
    node *key = property_key(p, &flags);
    if (is(p, T_LPAREN) || fn || kind_ != PROP_METHOD) {
      node *def = make(p, N_MethodDefinition, mm);
      int named_constructor = !(flags & (F_COMPUTED | F_STATIC)) &&
        ((key->kind == N_Identifier && key->name.n == 11 && !memcmp(key->name.p, "constructor", 11)) ||
         (key->kind == N_Literal && key->op == LIT_STRING && key->text.n == 11 &&
          !memcmp((const char *)key->text.p, "c\0o\0n\0s\0t\0r\0u\0c\0t\0o\0r\0", 22)));
      if (named_constructor && kind_ == PROP_METHOD) kind_ = PROP_CONSTRUCTOR;
      def->a = key, def->b = method(p, fn), def->op = (uint8_t)kind_, def->flags = flags;
      push(&members, finish(p, def));
    } else {
      node *field = make(p, N_PropertyDefinition, mm);
      field->a = key, field->flags = flags;
      if (eat(p, T_ASSIGN)) {
        int in_function = p->in_function, in_async = p->in_async, in_generator = p->in_generator;
        p->in_function = 1, p->in_async = 0, p->in_generator = 0;
        field->b = assignment(p);
        p->in_function = in_function, p->in_async = in_async, p->in_generator = in_generator;
      }
      semicolon(p);
      push(&members, finish(p, field));
    }
  }
  next(p);
  p->no_in = no_in;
  body->list = done(p, &members);
  c->c = finish(p, body);
  return finish(p, c);
}

// ---- Statements

static node *block(parser *p) {
  node *b = make(p, N_BlockStatement, here(p));
  list_builder statements = { 0 };
  expect(p, T_LBRACE);
  while (!is(p, T_RBRACE)) push(&statements, statement(p));
  next(p);
  b->list = done(p, &statements);
  return finish(p, b);
}

// var, let or const, and its declarators. In a for head, `in` is not an operator and no semicolon follows.
static node *variables(parser *p, int head) {
  node *d = make(p, N_VariableDeclaration, here(p));
  d->op = CUR.keyword == K_var ? DECL_VAR : CUR.keyword == K_let ? DECL_LET : DECL_CONST;
  next(p);
  list_builder declarators = { 0 };
  do {
    node *v = make(p, N_VariableDeclarator, here(p));
    v->a = binding_target(p);
    if (eat(p, T_ASSIGN)) v->b = assignment(p);
    push(&declarators, finish(p, v));
  } while (eat(p, T_COMMA));
  d->list = done(p, &declarators);
  if (!head) semicolon(p);
  return finish(p, d);
}

static int lexical_declaration(parser *p) {
  if (is_kw(p, K_const)) return 1;
  if (!is_kw(p, K_let)) return 0;
  token t = peek(p);
  return t.type == T_LBRACKET || t.type == T_LBRACE || (t.type == T_NAME && t.keyword != K_in && t.keyword != K_instanceof);
}

static node *for_statement(parser *p) {
  mark m = here(p);
  next(p);
  uint16_t flags = 0;
  if (is_kw(p, K_await) && await_here(p)) next(p), flags |= F_AWAIT;
  expect(p, T_LPAREN);
  node *init = NULL;
  if (!is(p, T_SEMI)) {
    int no_in = p->no_in;
    p->no_in = 1;
    init = is_kw(p, K_var) || lexical_declaration(p) ? variables(p, 1) : expression(p);
    p->no_in = no_in;
    if (is_kw(p, K_of) || is_kw(p, K_in)) {
      int of = CUR.keyword == K_of;
      next(p);
      node *n = make(p, of ? N_ForOfStatement : N_ForInStatement, m);
      n->flags = flags;
      n->a = init->kind == N_VariableDeclaration ? init : to_pattern(p, init);
      n->b = of ? assignment(p) : expression(p);
      expect(p, T_RPAREN);
      n->c = statement(p);
      return finish(p, n);
    }
  }
  node *n = make(p, N_ForStatement, m);
  n->a = init;
  expect(p, T_SEMI);
  if (!is(p, T_SEMI)) n->b = expression(p);
  expect(p, T_SEMI);
  if (!is(p, T_RPAREN)) n->c = expression(p);
  expect(p, T_RPAREN);
  n->d = statement(p);
  return finish(p, n);
}

static node *module_export_name(parser *p) { return is(p, T_STRING) ? string_literal(p) : identifier(p); }

static node_list import_attributes(parser *p) {
  list_builder attributes = { 0 };
  if (!is_kw(p, K_with)) return done(p, &attributes);
  next(p);
  expect(p, T_LBRACE);
  while (!is(p, T_RBRACE)) {
    node *a = make(p, N_ImportAttribute, here(p));
    a->a = module_export_name(p);
    expect(p, T_COLON);
    a->b = string_literal(p);
    push(&attributes, finish(p, a));
    if (!is(p, T_RBRACE)) expect(p, T_COMMA);
  }
  next(p);
  return done(p, &attributes);
}

static node *import_declaration(parser *p) {
  node *n = make(p, N_ImportDeclaration, here(p));
  list_builder specifiers = { 0 };
  next(p);
  if (!is(p, T_STRING)) {
    if (is(p, T_NAME)) {
      node *s = make(p, N_ImportDefaultSpecifier, here(p));
      s->a = binding_identifier(p);
      push(&specifiers, finish(p, s));
    }
    if (!specifiers.count || eat(p, T_COMMA)) {
      if (is(p, T_STAR)) {
        node *s = make(p, N_ImportNamespaceSpecifier, here(p));
        next(p);
        expect_kw(p, K_as, "as");
        s->a = binding_identifier(p);
        push(&specifiers, finish(p, s));
      } else {
        expect(p, T_LBRACE);
        while (!is(p, T_RBRACE)) {
          node *s = make(p, N_ImportSpecifier, here(p));
          s->a = module_export_name(p);
          s->b = eat_kw(p, K_as) ? binding_identifier(p) : s->a;
          push(&specifiers, finish(p, s));
          if (!is(p, T_RBRACE)) expect(p, T_COMMA);
        }
        next(p);
      }
    }
    expect_kw(p, K_from, "from");
  }
  n->list = done(p, &specifiers);
  n->a = string_literal(p);
  n->list2 = import_attributes(p);
  semicolon(p);
  return finish(p, n);
}

static node *declaration_after_export(parser *p) {
  mark m = here(p);
  if (is_kw(p, K_var) || lexical_declaration(p)) return variables(p, 0);
  if (is_kw(p, K_function)) { next(p); return function(p, N_FunctionDeclaration, m, 0, 1); }
  if (is_kw(p, K_async)) { next(p), expect_kw(p, K_function, "function"); return function(p, N_FunctionDeclaration, m, F_ASYNC, 1); }
  if (is_kw(p, K_class)) {
    node *c = class_(p, N_ClassDeclaration);
    if (!c->a) fail_at(p, c->start, "a class declaration needs a name");
    return c;
  }
  unexpected(p);
}

static node *export_declaration(parser *p) {
  mark m = here(p);
  next(p);
  if (eat(p, T_STAR)) {
    node *n = make(p, N_ExportAllDeclaration, m);
    if (eat_kw(p, K_as)) n->a = module_export_name(p);
    expect_kw(p, K_from, "from");
    n->b = string_literal(p);
    n->list2 = import_attributes(p);
    semicolon(p);
    return finish(p, n);
  }
  if (eat_kw(p, K_default)) {
    node *n = make(p, N_ExportDefaultDeclaration, m);
    mark dm = here(p);
    token t = peek(p);
    if (is_kw(p, K_function)) {
      next(p);
      n->a = function(p, N_FunctionDeclaration, dm, 0, 0);
    } else if (is_kw(p, K_async) && t.type == T_NAME && t.keyword == K_function && !t.newline_before) {
      next(p), next(p);
      n->a = function(p, N_FunctionDeclaration, dm, F_ASYNC, 0);
    } else if (is_kw(p, K_class)) {
      n->a = class_(p, N_ClassDeclaration);
    } else {
      n->a = assignment(p);
      semicolon(p);
    }
    return finish(p, n);
  }
  node *n = make(p, N_ExportNamedDeclaration, m);
  if (eat(p, T_LBRACE)) {
    list_builder specifiers = { 0 };
    while (!is(p, T_RBRACE)) {
      node *s = make(p, N_ExportSpecifier, here(p));
      s->a = module_export_name(p);
      s->b = eat_kw(p, K_as) ? module_export_name(p) : s->a;
      push(&specifiers, finish(p, s));
      if (!is(p, T_RBRACE)) expect(p, T_COMMA);
    }
    next(p);
    n->list = done(p, &specifiers);
    if (eat_kw(p, K_from)) n->b = string_literal(p), n->list2 = import_attributes(p);
    semicolon(p);
    return finish(p, n);
  }
  n->a = declaration_after_export(p);
  return finish(p, n);
}

static node *statement(parser *p) {
  mark m = here(p);
  switch (CUR.type) {
  case T_LBRACE: return block(p);
  case T_SEMI: { node *n = make(p, N_EmptyStatement, m); next(p); return finish(p, n); }
  case T_NAME: break;
  default: goto expression_statement;
  }
  switch (CUR.keyword) {
  case K_var: return variables(p, 0);
  case K_let: if (lexical_declaration(p)) return variables(p, 0); break;
  case K_const: return variables(p, 0);
  case K_function: next(p); return function(p, N_FunctionDeclaration, m, 0, 1);
  case K_async: {
    token t = peek(p);
    if (t.type == T_NAME && t.keyword == K_function && !t.newline_before) {
      next(p), next(p);
      return function(p, N_FunctionDeclaration, m, F_ASYNC, 1);
    }
    break;
  }
  case K_class: {
    node *c = class_(p, N_ClassDeclaration);
    if (!c->a) fail_at(p, c->start, "a class declaration needs a name");
    return c;
  }
  case K_if: {
    node *n = make(p, N_IfStatement, m);
    next(p), expect(p, T_LPAREN);
    n->a = expression(p);
    expect(p, T_RPAREN);
    n->b = statement(p);
    if (eat_kw(p, K_else)) n->c = statement(p);
    return finish(p, n);
  }
  case K_for: return for_statement(p);
  case K_while: {
    node *n = make(p, N_WhileStatement, m);
    next(p), expect(p, T_LPAREN);
    n->a = expression(p);
    expect(p, T_RPAREN);
    n->b = statement(p);
    return finish(p, n);
  }
  case K_do: {
    node *n = make(p, N_DoWhileStatement, m);
    next(p);
    n->a = statement(p);
    expect_kw(p, K_while, "while");
    expect(p, T_LPAREN);
    n->b = expression(p);
    expect(p, T_RPAREN);
    eat(p, T_SEMI);
    return finish(p, n);
  }
  case K_return: {
    node *n = make(p, N_ReturnStatement, m);
    next(p);
    if (!is(p, T_SEMI) && !is(p, T_RBRACE) && !is(p, T_EOF) && !CUR.newline_before) n->a = expression(p);
    semicolon(p);
    return finish(p, n);
  }
  case K_break: case K_continue: {
    node *n = make(p, CUR.keyword == K_break ? N_BreakStatement : N_ContinueStatement, m);
    next(p);
    if (is(p, T_NAME) && !reserved(CUR.keyword) && !CUR.newline_before) n->a = identifier(p);
    semicolon(p);
    return finish(p, n);
  }
  case K_throw: {
    node *n = make(p, N_ThrowStatement, m);
    next(p);
    if (CUR.newline_before) fail_at(p, CUR.start, "a line break after throw");
    n->a = expression(p);
    semicolon(p);
    return finish(p, n);
  }
  case K_try: {
    node *n = make(p, N_TryStatement, m);
    next(p);
    n->a = block(p);
    if (is_kw(p, K_catch)) {
      node *c = make(p, N_CatchClause, here(p));
      next(p);
      if (eat(p, T_LPAREN)) c->a = binding_target(p), expect(p, T_RPAREN);
      c->b = block(p);
      n->b = finish(p, c);
    }
    if (eat_kw(p, K_finally)) n->c = block(p);
    if (!n->b && !n->c) unexpected(p);
    return finish(p, n);
  }
  case K_switch: {
    node *n = make(p, N_SwitchStatement, m);
    next(p), expect(p, T_LPAREN);
    n->a = expression(p);
    expect(p, T_RPAREN), expect(p, T_LBRACE);
    list_builder cases = { 0 };
    while (!is(p, T_RBRACE)) {
      node *c = make(p, N_SwitchCase, here(p));
      if (eat_kw(p, K_case)) c->a = expression(p);
      else expect_kw(p, K_default, "case or default");
      expect(p, T_COLON);
      list_builder body = { 0 };
      while (!is(p, T_RBRACE) && !is_kw(p, K_case) && !is_kw(p, K_default)) push(&body, statement(p));
      c->list = done(p, &body);
      push(&cases, finish(p, c));
    }
    next(p);
    n->list = done(p, &cases);
    return finish(p, n);
  }
  case K_with: {
    node *n = make(p, N_WithStatement, m);
    next(p), expect(p, T_LPAREN);
    n->a = expression(p);
    expect(p, T_RPAREN);
    n->b = statement(p);
    return finish(p, n);
  }
  case K_debugger: { node *n = make(p, N_DebuggerStatement, m); next(p), semicolon(p); return finish(p, n); }
  case K_import: {
    token t = peek(p);
    if (t.type != T_LPAREN && t.type != T_DOT) return import_declaration(p);
    break;
  }
  case K_export: return export_declaration(p);
  default:
    if (!reserved(CUR.keyword) && peek(p).type == T_COLON) {
      node *n = make(p, N_LabeledStatement, m);
      n->a = identifier(p);
      next(p);
      n->b = statement(p);
      return finish(p, n);
    }
  }
expression_statement: {
    node *n = make(p, N_ExpressionStatement, m);
    n->a = expression(p);
    semicolon(p);
    return finish(p, n);
  }
}

parse_result parse_source(arena *a, const char *source, size_t length, int module) {
  parse_result result = { 0 };
  parser *p = calloc(1, sizeof *p);
  jmp_buf fail;
  p->arena = a, p->module = module;
  lex_init(&p->lx, a, source, length);
  p->lx.fail = &fail, p->lx.message = result.message, p->lx.fail_line = &result.line, p->lx.fail_column = &result.column;
  if (setjmp(fail)) {
    free(p);
    return result;
  }
  lex_next(&p->lx);
  node *program = make(p, N_Program, here(p));
  program->flags = module ? F_MODULE | F_STRICT : 0;
  list_builder body = { 0 };
  while (!is(p, T_EOF)) push(&body, statement(p));
  program->list = done(p, &body);
  if (use_strict(p, program->list)) program->flags |= F_STRICT;
  program->start = 0, program->end = (uint32_t)length;
  result.program = program;
  free(p);
  return result;
}
