// The lexer, shared by the parser only. It reads one token at a time; the parser asks it to read a `/` as a regular
// expression, or a `}` as the next piece of a template, where the grammar says so.
#ifndef VEX_LEXER_H
#define VEX_LEXER_H

#include <setjmp.h>
#include "syntax.h"

enum {
  T_EOF, T_NAME, T_PRIVATE, T_NUMBER, T_BIGINT, T_STRING, T_TEMPLATE, T_REGEX,
  T_LBRACE, T_RBRACE, T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET, T_SEMI, T_COMMA, T_DOT, T_ELLIPSIS,
  T_QUESTION, T_OPTIONAL, T_COLON, T_ARROW,
  T_LT, T_GT, T_LE, T_GE, T_EQ, T_NE, T_SEQ, T_SNE,
  T_PLUS, T_MINUS, T_STAR, T_SLASH, T_PERCENT, T_POW, T_INC, T_DEC,
  T_SHL, T_SAR, T_SHR, T_AMP, T_BAR, T_CARET, T_NOT, T_TILDE, T_AND, T_OR, T_NULLISH,
  T_ASSIGN, T_PLUS_ASSIGN, T_MINUS_ASSIGN, T_STAR_ASSIGN, T_SLASH_ASSIGN, T_PERCENT_ASSIGN, T_POW_ASSIGN,
  T_SHL_ASSIGN, T_SAR_ASSIGN, T_SHR_ASSIGN, T_AMP_ASSIGN, T_BAR_ASSIGN, T_CARET_ASSIGN,
  T_AND_ASSIGN, T_OR_ASSIGN, T_NULLISH_ASSIGN,
  // Operators the parser makes from names: they share the token space so a node's `op` is one number.
  T_IN, T_INSTANCEOF, T_TYPEOF, T_VOID, T_DELETE,
  T_COUNT
};

extern const char *const token_spellings[T_COUNT];

// Names that the grammar treats specially. A name that spells one with an escape in it is not one.
#define KEYWORDS(X) \
  X(break) X(case) X(catch) X(class) X(const) X(continue) X(debugger) X(default) X(delete) X(do) X(else) \
  X(export) X(extends) X(false) X(finally) X(for) X(function) X(if) X(import) X(in) X(instanceof) X(new) \
  X(null) X(return) X(super) X(switch) X(this) X(throw) X(true) X(try) X(typeof) X(var) X(void) X(while) \
  X(with) X(yield) X(let) X(static) X(await) X(async) X(of) X(get) X(set) X(from) X(as) X(target) X(meta) \
  X(constructor) X(enum)

enum {
  K_NONE,
#define KEYWORD(name) K_##name,
  KEYWORDS(KEYWORD)
#undef KEYWORD
  K_COUNT
};

typedef struct {
  int type;
  int keyword;          // K_*, for a name written without escapes
  uint32_t start, end;  // byte offsets
  uint32_t line, column;
  int newline_before;   // a line terminator lies between this token and the one before
  span name;            // a name (decoded), a regex's body, a template piece's raw text, a BigInt's digits
  span extra;           // a regex's flags
  units text;           // a string's value, a template piece's cooked value
  double number;
  int tail;             // a template piece that ends the template
  int bad_escape;       // a template piece with an escape that has no cooked value
} token;

typedef struct {
  const char *source;
  size_t length, pos;
  uint32_t line;
  size_t line_start;
  arena *arena;
  token token;
  jmp_buf *fail;
  char *message;        // 256 bytes, written before a failure
  uint32_t *fail_line, *fail_column;
} lexer;

void lex_init(lexer *lx, arena *a, const char *source, size_t length);
void lex_next(lexer *lx);
void lex_regex(lexer *lx);              // the current token is / or /=: read it as a regular expression
void lex_template_continue(lexer *lx);  // the current token is }: read the template piece after it
_Noreturn void lex_fail(lexer *lx, uint32_t at, const char *format, ...);

#endif
