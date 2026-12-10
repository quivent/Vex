// The lexer: source text to tokens. Source is UTF-8; string values are UTF-16, as JavaScript sees them.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lexer.h"

const char *const token_spellings[T_COUNT] = {
  [T_EOF] = "end of input", [T_NAME] = "name", [T_PRIVATE] = "#name", [T_NUMBER] = "number", [T_BIGINT] = "bigint",
  [T_STRING] = "string", [T_TEMPLATE] = "template", [T_REGEX] = "regular expression",
  [T_LBRACE] = "{", [T_RBRACE] = "}", [T_LPAREN] = "(", [T_RPAREN] = ")", [T_LBRACKET] = "[", [T_RBRACKET] = "]",
  [T_SEMI] = ";", [T_COMMA] = ",", [T_DOT] = ".", [T_ELLIPSIS] = "...", [T_QUESTION] = "?", [T_OPTIONAL] = "?.",
  [T_COLON] = ":", [T_ARROW] = "=>", [T_LT] = "<", [T_GT] = ">", [T_LE] = "<=", [T_GE] = ">=", [T_EQ] = "==",
  [T_NE] = "!=", [T_SEQ] = "===", [T_SNE] = "!==", [T_PLUS] = "+", [T_MINUS] = "-", [T_STAR] = "*", [T_SLASH] = "/",
  [T_PERCENT] = "%", [T_POW] = "**", [T_INC] = "++", [T_DEC] = "--", [T_SHL] = "<<", [T_SAR] = ">>", [T_SHR] = ">>>",
  [T_AMP] = "&", [T_BAR] = "|", [T_CARET] = "^", [T_NOT] = "!", [T_TILDE] = "~", [T_AND] = "&&", [T_OR] = "||",
  [T_NULLISH] = "??", [T_ASSIGN] = "=", [T_PLUS_ASSIGN] = "+=", [T_MINUS_ASSIGN] = "-=", [T_STAR_ASSIGN] = "*=",
  [T_SLASH_ASSIGN] = "/=", [T_PERCENT_ASSIGN] = "%=", [T_POW_ASSIGN] = "**=", [T_SHL_ASSIGN] = "<<=",
  [T_SAR_ASSIGN] = ">>=", [T_SHR_ASSIGN] = ">>>=", [T_AMP_ASSIGN] = "&=", [T_BAR_ASSIGN] = "|=",
  [T_CARET_ASSIGN] = "^=", [T_AND_ASSIGN] = "&&=", [T_OR_ASSIGN] = "||=", [T_NULLISH_ASSIGN] = "?\?=",
  [T_IN] = "in", [T_INSTANCEOF] = "instanceof", [T_TYPEOF] = "typeof", [T_VOID] = "void", [T_DELETE] = "delete",
};

static const char *const keyword_names[K_COUNT] = {
  [K_NONE] = "",
#define KEYWORD(name) [K_##name] = #name,
  KEYWORDS(KEYWORD)
#undef KEYWORD
};

_Noreturn void lex_fail(lexer *lx, uint32_t at, const char *format, ...) {
  uint32_t line = 1;
  size_t line_start = 0;
  for (size_t i = 0; i < at && i < lx->length; i++)
    if (lx->source[i] == '\n') line++, line_start = i + 1;
  va_list args;
  va_start(args, format);
  vsnprintf(lx->message, 256, format, args);
  va_end(args);
  *lx->fail_line = line;
  *lx->fail_column = (uint32_t)(at - line_start + 1);
  longjmp(*lx->fail, 1);
}

static uint32_t decode(const char *s, size_t length, size_t pos, size_t *size) {
  unsigned char c = (unsigned char)s[pos];
  if (c < 0x80) return *size = 1, c;
  int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 0;
  if (!n || pos + n > length) return *size = 1, 0xFFFD;
  uint32_t cp = c & (0x7F >> n);
  for (int i = 1; i < n; i++) {
    unsigned char d = (unsigned char)s[pos + i];
    if ((d & 0xC0) != 0x80) return *size = 1, 0xFFFD;
    cp = cp << 6 | (d & 0x3F);
  }
  return *size = n, cp;
}

static int is_space(uint32_t c) {
  return c == 9 || c == 11 || c == 12 || c == 32 || c == 0xA0 || c == 0xFEFF || c == 0x1680 ||
         (c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x3000;
}
static int is_newline(uint32_t c) { return c == 10 || c == 13 || c == 0x2028 || c == 0x2029; }
// Outside ASCII, any letter-like code point is taken; the exact Unicode classes come with the system's ICU.
static int id_start(uint32_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '$' || c == '_' ||
         (c >= 0x80 && !is_space(c) && !is_newline(c));
}
static int id_part(uint32_t c) { return id_start(c) || (c >= '0' && c <= '9') || c == 0x200C || c == 0x200D; }
static int hex_value(int c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// Growable buffers, copied into the arena when done.
typedef struct { uint16_t *p; uint32_t n, cap; } unit_buffer;
typedef struct { char *p; uint32_t n, cap; } byte_buffer;
static void push_unit(unit_buffer *b, uint32_t u) {
  if (b->n == b->cap) b->cap = b->cap ? b->cap * 2 : 64, b->p = realloc(b->p, b->cap * sizeof *b->p);
  b->p[b->n++] = (uint16_t)u;
}
static void push_code_point(unit_buffer *b, uint32_t cp) {
  if (cp >= 0x10000) cp -= 0x10000, push_unit(b, 0xD800 + (cp >> 10)), push_unit(b, 0xDC00 + (cp & 0x3FF));
  else push_unit(b, cp);
}
static units finish_units(lexer *lx, unit_buffer *b) {
  units u = { arena_alloc(lx->arena, b->n * sizeof(uint16_t) + 2), b->n };
  if (b->n) memcpy(u.p, b->p, b->n * sizeof(uint16_t));
  free(b->p);
  return u;
}
static void push_byte(byte_buffer *b, char c) {
  if (b->n == b->cap) b->cap = b->cap ? b->cap * 2 : 64, b->p = realloc(b->p, b->cap);
  b->p[b->n++] = c;
}
static void push_utf8(byte_buffer *b, uint32_t cp) {
  if (cp < 0x80) push_byte(b, (char)cp);
  else if (cp < 0x800) push_byte(b, (char)(0xC0 | cp >> 6)), push_byte(b, (char)(0x80 | (cp & 0x3F)));
  else if (cp < 0x10000)
    push_byte(b, (char)(0xE0 | cp >> 12)), push_byte(b, (char)(0x80 | (cp >> 6 & 0x3F))), push_byte(b, (char)(0x80 | (cp & 0x3F)));
  else
    push_byte(b, (char)(0xF0 | cp >> 18)), push_byte(b, (char)(0x80 | (cp >> 12 & 0x3F))),
    push_byte(b, (char)(0x80 | (cp >> 6 & 0x3F))), push_byte(b, (char)(0x80 | (cp & 0x3F)));
}
static span finish_bytes(lexer *lx, byte_buffer *b) {
  char *p = arena_alloc(lx->arena, b->n + 1);
  if (b->n) memcpy(p, b->p, b->n);
  p[b->n] = 0;
  free(b->p);
  return (span){ p, b->n };
}

static void line_at(lexer *lx, size_t next) { lx->line++, lx->line_start = next; }

void lex_init(lexer *lx, arena *a, const char *source, size_t length) {
  memset(lx, 0, sizeof *lx);
  lx->source = source, lx->length = length, lx->arena = a, lx->line = 1;
  if (length >= 2 && source[0] == '#' && source[1] == '!')
    while (lx->pos < length && source[lx->pos] != '\n' && source[lx->pos] != '\r') lx->pos++;
}

static void skip_trivia(lexer *lx) {
  const char *s = lx->source;
  size_t n = lx->length;
  while (lx->pos < n) {
    unsigned char c = (unsigned char)s[lx->pos];
    if (c == '\n' || c == '\r') {
      size_t next = lx->pos + 1;
      if (c == '\r' && next < n && s[next] == '\n') next++;
      lx->pos = next, line_at(lx, next), lx->token.newline_before = 1;
    } else if (c == ' ' || c == '\t' || c == 11 || c == 12) {
      lx->pos++;
    } else if (c == '/' && lx->pos + 1 < n && s[lx->pos + 1] == '/') {
      while (lx->pos < n && s[lx->pos] != '\n' && s[lx->pos] != '\r') {
        size_t size;
        if ((unsigned char)s[lx->pos] >= 0x80 && is_newline(decode(s, n, lx->pos, &size))) break;
        lx->pos++;
      }
    } else if (c == '/' && lx->pos + 1 < n && s[lx->pos + 1] == '*') {
      size_t start = lx->pos;
      lx->pos += 2;
      for (;;) {
        if (lx->pos + 1 >= n) lex_fail(lx, (uint32_t)start, "unterminated comment");
        if (s[lx->pos] == '*' && s[lx->pos + 1] == '/') break;
        if (s[lx->pos] == '\n') line_at(lx, lx->pos + 1), lx->token.newline_before = 1;
        else if (s[lx->pos] == '\r') lx->token.newline_before = 1;
        lx->pos++;
      }
      lx->pos += 2;
    } else if (c >= 0x80) {
      size_t size;
      uint32_t cp = decode(s, n, lx->pos, &size);
      if (is_space(cp)) lx->pos += size;
      else if (cp == 0x2028 || cp == 0x2029) lx->pos += size, line_at(lx, lx->pos), lx->token.newline_before = 1;
      else return;
    } else {
      return;
    }
  }
}

static uint32_t read_hex(lexer *lx, int digits) {
  uint32_t value = 0;
  for (int i = 0; i < digits; i++) {
    int h = lx->pos < lx->length ? hex_value((unsigned char)lx->source[lx->pos]) : -1;
    if (h < 0) return UINT32_MAX;
    value = value * 16 + (uint32_t)h, lx->pos++;
  }
  return value;
}

// A or \u{41}, after the u. UINT32_MAX when malformed.
static uint32_t read_unicode_escape(lexer *lx) {
  if (lx->pos < lx->length && lx->source[lx->pos] == '{') {
    lx->pos++;
    uint32_t value = 0;
    int digits = 0;
    while (lx->pos < lx->length && lx->source[lx->pos] != '}') {
      int h = hex_value((unsigned char)lx->source[lx->pos]);
      if (h < 0 || (value = value * 16 + (uint32_t)h) > 0x10FFFF) return UINT32_MAX;
      lx->pos++, digits++;
    }
    if (lx->pos >= lx->length || !digits) return UINT32_MAX;
    lx->pos++;
    return value;
  }
  return read_hex(lx, 4);
}

// After a backslash in a string or template. Returns 0 when the escape has no value (allowed only in a tagged
// template); a string fails instead.
static int read_escape(lexer *lx, unit_buffer *b, int template) {
  const char *s = lx->source;
  size_t at = lx->pos - 1;
  if (lx->pos >= lx->length) lex_fail(lx, (uint32_t)at, "unterminated string");
  unsigned char c = (unsigned char)s[lx->pos++];
  switch (c) {
  case 'n': push_unit(b, '\n'); return 1;
  case 't': push_unit(b, '\t'); return 1;
  case 'r': push_unit(b, '\r'); return 1;
  case 'b': push_unit(b, '\b'); return 1;
  case 'f': push_unit(b, '\f'); return 1;
  case 'v': push_unit(b, '\v'); return 1;
  case '\r':
    if (lx->pos < lx->length && s[lx->pos] == '\n') lx->pos++;
    line_at(lx, lx->pos);
    return 1;
  case '\n': line_at(lx, lx->pos); return 1;
  case 'x': {
    uint32_t v = read_hex(lx, 2);
    if (v == UINT32_MAX) {
      if (template) return 0;
      lex_fail(lx, (uint32_t)at, "malformed \\x escape");
    }
    push_unit(b, v);
    return 1;
  }
  case 'u': {
    uint32_t v = read_unicode_escape(lx);
    if (v == UINT32_MAX) {
      if (template) return 0;
      lex_fail(lx, (uint32_t)at, "malformed \\u escape");
    }
    push_code_point(b, v);
    return 1;
  }
  default:
    if (c >= '0' && c <= '7') {
      int next = lx->pos < lx->length ? (unsigned char)s[lx->pos] : 0;
      if (c == '0' && !(next >= '0' && next <= '9')) { push_unit(b, 0); return 1; }
      if (template) return 0;
      // A legacy octal escape: up to three digits, at most 0377.
      uint32_t v = c - '0';
      for (int i = 0; i < 2 && lx->pos < lx->length; i++) {
        int d = (unsigned char)s[lx->pos];
        if (d < '0' || d > '7' || v * 8 + (uint32_t)(d - '0') > 255) break;
        v = v * 8 + (uint32_t)(d - '0'), lx->pos++;
      }
      push_unit(b, v);
      return 1;
    }
    if ((c == '8' || c == '9') && template) return 0;
    if (c >= 0x80) {
      size_t size;
      uint32_t cp = decode(s, lx->length, lx->pos - 1, &size);
      lx->pos += size - 1;
      if (cp == 0x2028 || cp == 0x2029) { line_at(lx, lx->pos); return 1; }
      push_code_point(b, cp);
      return 1;
    }
    push_unit(b, c);
    return 1;
  }
}

static void scan_string(lexer *lx, char quote) {
  const char *s = lx->source;
  unit_buffer b = { 0 };
  lx->pos++;
  for (;;) {
    if (lx->pos >= lx->length) free(b.p), lex_fail(lx, lx->token.start, "unterminated string");
    unsigned char c = (unsigned char)s[lx->pos];
    if (c == (unsigned char)quote) { lx->pos++; break; }
    if (c == '\\') { lx->pos++, read_escape(lx, &b, 0); continue; }
    if (c == '\n' || c == '\r') free(b.p), lex_fail(lx, lx->token.start, "unterminated string");
    if (c < 0x80) { push_unit(&b, c), lx->pos++; continue; }
    size_t size;
    push_code_point(&b, decode(s, lx->length, lx->pos, &size));
    lx->pos += size;
  }
  lx->token.type = T_STRING;
  lx->token.text = finish_units(lx, &b);
}

// A template piece, from just after ` or }, to just after ` or ${.
static void scan_template(lexer *lx) {
  const char *s = lx->source;
  unit_buffer cooked = { 0 };
  size_t raw_start = lx->pos, raw_end;
  int bad = 0;
  for (;;) {
    if (lx->pos >= lx->length) free(cooked.p), lex_fail(lx, lx->token.start, "unterminated template");
    unsigned char c = (unsigned char)s[lx->pos];
    if (c == '`') { raw_end = lx->pos++, lx->token.tail = 1; break; }
    if (c == '$' && lx->pos + 1 < lx->length && s[lx->pos + 1] == '{') { raw_end = lx->pos, lx->pos += 2; break; }
    if (c == '\\') { lx->pos++; if (!read_escape(lx, &cooked, 1)) bad = 1; continue; }
    if (c == '\r') {
      lx->pos++;
      if (lx->pos < lx->length && s[lx->pos] == '\n') lx->pos++;
      push_unit(&cooked, '\n'), line_at(lx, lx->pos);
      continue;
    }
    if (c == '\n') { push_unit(&cooked, '\n'), lx->pos++, line_at(lx, lx->pos); continue; }
    if (c < 0x80) { push_unit(&cooked, c), lx->pos++; continue; }
    size_t size;
    push_code_point(&cooked, decode(s, lx->length, lx->pos, &size));
    lx->pos += size;
  }
  lx->token.type = T_TEMPLATE;
  lx->token.name = (span){ s + raw_start, (uint32_t)(raw_end - raw_start) };
  lx->token.text = finish_units(lx, &cooked);
  lx->token.bad_escape = bad;
}

static int keyword_of(span name) {
  for (int k = 1; k < K_COUNT; k++)
    if (strlen(keyword_names[k]) == name.n && !memcmp(keyword_names[k], name.p, name.n)) return k;
  return K_NONE;
}

// A name from lx->pos; escapes are decoded.
static void scan_name(lexer *lx) {
  const char *s = lx->source;
  size_t start = lx->pos;
  byte_buffer decoded = { 0 };
  int escaped = 0;
  for (;;) {
    if (lx->pos >= lx->length) break;
    unsigned char c = (unsigned char)s[lx->pos];
    uint32_t cp;
    size_t size = 1;
    if (c == '\\') {
      if (!escaped) {
        escaped = 1;
        for (size_t i = start; i < lx->pos; i++) push_byte(&decoded, s[i]);
      }
      size_t at = lx->pos;
      lx->pos++;
      if (lx->pos >= lx->length || s[lx->pos] != 'u') lex_fail(lx, (uint32_t)at, "malformed escape in a name");
      lx->pos++;
      cp = read_unicode_escape(lx);
      if (cp == UINT32_MAX || !(at == start ? id_start(cp) : id_part(cp)))
        lex_fail(lx, (uint32_t)at, "malformed escape in a name");
      push_utf8(&decoded, cp);
      continue;
    }
    cp = c < 0x80 ? c : decode(s, lx->length, lx->pos, &size);
    if (!(lx->pos == start ? id_start(cp) : id_part(cp))) break;
    if (escaped) for (size_t i = 0; i < size; i++) push_byte(&decoded, s[lx->pos + i]);
    lx->pos += size;
  }
  if (escaped) {
    lx->token.name = finish_bytes(lx, &decoded);
  } else {
    lx->token.name = (span){ s + start, (uint32_t)(lx->pos - start) };
    lx->token.keyword = keyword_of(lx->token.name);
  }
}

static int digit_in(int c, int base) {
  if (base == 16) return hex_value(c) >= 0;
  return c >= '0' && c < '0' + base;
}

static void scan_number(lexer *lx) {
  const char *s = lx->source;
  size_t start = lx->pos, n = lx->length;
  int base = 10;
  if (s[start] == '0' && start + 1 < n) {
    char p = s[start + 1];
    base = p == 'x' || p == 'X' ? 16 : p == 'o' || p == 'O' ? 8 : p == 'b' || p == 'B' ? 2 : 10;
  }
  if (base != 10) {
    lx->pos += 2;
    double value = 0;
    size_t digits = lx->pos;
    while (lx->pos < n && (digit_in((unsigned char)s[lx->pos], base) || s[lx->pos] == '_')) {
      if (s[lx->pos] != '_') value = value * base + hex_value((unsigned char)s[lx->pos]);
      lx->pos++;
    }
    if (lx->pos == digits) lex_fail(lx, (uint32_t)start, "malformed number");
    if (lx->pos < n && s[lx->pos] == 'n') {
      lx->token.type = T_BIGINT, lx->token.name = (span){ s + start, (uint32_t)(lx->pos - start) }, lx->pos++;
      return;
    }
    lx->token.type = T_NUMBER, lx->token.number = value;
    return;
  }
  // A legacy octal integer: 0 then octal digits only.
  if (s[start] == '0' && start + 1 < n && s[start + 1] >= '0' && s[start + 1] <= '9') {
    size_t i = start + 1;
    int octal = 1;
    while (i < n && s[i] >= '0' && s[i] <= '9') octal &= s[i] < '8', i++;
    if (octal) {
      double value = 0;
      for (size_t j = start + 1; j < i; j++) value = value * 8 + (s[j] - '0');
      lx->pos = i, lx->token.type = T_NUMBER, lx->token.number = value;
      return;
    }
  }
  int integer = 1;
  while (lx->pos < n && ((s[lx->pos] >= '0' && s[lx->pos] <= '9') || s[lx->pos] == '_')) lx->pos++;
  if (lx->pos < n && s[lx->pos] == '.') {
    integer = 0, lx->pos++;
    while (lx->pos < n && ((s[lx->pos] >= '0' && s[lx->pos] <= '9') || s[lx->pos] == '_')) lx->pos++;
  }
  if (lx->pos < n && (s[lx->pos] == 'e' || s[lx->pos] == 'E')) {
    integer = 0, lx->pos++;
    if (lx->pos < n && (s[lx->pos] == '+' || s[lx->pos] == '-')) lx->pos++;
    size_t digits = lx->pos;
    while (lx->pos < n && ((s[lx->pos] >= '0' && s[lx->pos] <= '9') || s[lx->pos] == '_')) lx->pos++;
    if (lx->pos == digits) lex_fail(lx, (uint32_t)start, "malformed number");
  }
  if (integer && lx->pos < n && s[lx->pos] == 'n') {
    lx->token.type = T_BIGINT, lx->token.name = (span){ s + start, (uint32_t)(lx->pos - start) }, lx->pos++;
    return;
  }
  // The decimal text without separators, read by the C library for now; number.c will read it exactly.
  char small[64], *text = lx->pos - start < sizeof small ? small : malloc(lx->pos - start + 1);
  size_t length = 0;
  for (size_t i = start; i < lx->pos; i++) if (s[i] != '_') text[length++] = s[i];
  text[length] = 0;
  lx->token.type = T_NUMBER, lx->token.number = strtod(text, NULL);
  if (text != small) free(text);
}

static int at(lexer *lx, const char *text) {
  size_t length = strlen(text);
  return lx->pos + length <= lx->length && !memcmp(lx->source + lx->pos, text, length);
}

// The longest punctuator at lx->pos among the candidates, listed longest first.
static int punctuator(lexer *lx, int count, ...) {
  va_list args;
  va_start(args, count);
  for (int i = 0; i < count; i++) {
    const char *text = va_arg(args, const char *);
    int type = va_arg(args, int);
    if (at(lx, text)) { lx->pos += strlen(text); va_end(args); return type; }
  }
  va_end(args);
  return T_EOF;
}

void lex_next(lexer *lx) {
  memset(&lx->token, 0, sizeof lx->token);
  skip_trivia(lx);
  token *t = &lx->token;
  t->start = (uint32_t)lx->pos, t->line = lx->line, t->column = (uint32_t)(lx->pos - lx->line_start);
  if (lx->pos >= lx->length) { t->type = T_EOF, t->end = t->start; return; }
  const char *s = lx->source;
  unsigned char c = (unsigned char)s[lx->pos];
  unsigned char next = lx->pos + 1 < lx->length ? (unsigned char)s[lx->pos + 1] : 0;
  switch (c) {
  case '{': t->type = T_LBRACE, lx->pos++; break;
  case '}': t->type = T_RBRACE, lx->pos++; break;
  case '(': t->type = T_LPAREN, lx->pos++; break;
  case ')': t->type = T_RPAREN, lx->pos++; break;
  case '[': t->type = T_LBRACKET, lx->pos++; break;
  case ']': t->type = T_RBRACKET, lx->pos++; break;
  case ';': t->type = T_SEMI, lx->pos++; break;
  case ',': t->type = T_COMMA, lx->pos++; break;
  case ':': t->type = T_COLON, lx->pos++; break;
  case '~': t->type = T_TILDE, lx->pos++; break;
  case '.':
    if (next >= '0' && next <= '9') scan_number(lx);
    else t->type = punctuator(lx, 2, "...", T_ELLIPSIS, ".", T_DOT);
    break;
  case '?': {
    unsigned char after = lx->pos + 2 < lx->length ? (unsigned char)s[lx->pos + 2] : 0;
    if (next == '.' && !(after >= '0' && after <= '9')) t->type = T_OPTIONAL, lx->pos += 2;
    else t->type = punctuator(lx, 3, "?\?=", T_NULLISH_ASSIGN, "??", T_NULLISH, "?", T_QUESTION);
    break;
  }
  case '=': t->type = punctuator(lx, 4, "===", T_SEQ, "==", T_EQ, "=>", T_ARROW, "=", T_ASSIGN); break;
  case '!': t->type = punctuator(lx, 3, "!==", T_SNE, "!=", T_NE, "!", T_NOT); break;
  case '<': t->type = punctuator(lx, 4, "<<=", T_SHL_ASSIGN, "<<", T_SHL, "<=", T_LE, "<", T_LT); break;
  case '>':
    t->type = punctuator(lx, 6, ">>>=", T_SHR_ASSIGN, ">>>", T_SHR, ">>=", T_SAR_ASSIGN, ">>", T_SAR, ">=", T_GE, ">", T_GT);
    break;
  case '+': t->type = punctuator(lx, 3, "++", T_INC, "+=", T_PLUS_ASSIGN, "+", T_PLUS); break;
  case '-': t->type = punctuator(lx, 3, "--", T_DEC, "-=", T_MINUS_ASSIGN, "-", T_MINUS); break;
  case '*': t->type = punctuator(lx, 4, "**=", T_POW_ASSIGN, "**", T_POW, "*=", T_STAR_ASSIGN, "*", T_STAR); break;
  case '/': t->type = punctuator(lx, 2, "/=", T_SLASH_ASSIGN, "/", T_SLASH); break;
  case '%': t->type = punctuator(lx, 2, "%=", T_PERCENT_ASSIGN, "%", T_PERCENT); break;
  case '&': t->type = punctuator(lx, 4, "&&=", T_AND_ASSIGN, "&&", T_AND, "&=", T_AMP_ASSIGN, "&", T_AMP); break;
  case '|': t->type = punctuator(lx, 4, "||=", T_OR_ASSIGN, "||", T_OR, "|=", T_BAR_ASSIGN, "|", T_BAR); break;
  case '^': t->type = punctuator(lx, 2, "^=", T_CARET_ASSIGN, "^", T_CARET); break;
  case '"': case '\'': scan_string(lx, (char)c); break;
  case '`': lx->pos++, scan_template(lx); break;
  case '#':
    lx->pos++;
    scan_name(lx);
    if (!t->name.n) lex_fail(lx, t->start, "a # with no name");
    t->type = T_PRIVATE, t->keyword = K_NONE;
    break;
  default:
    if (c >= '0' && c <= '9') { scan_number(lx); break; }
    size_t size;
    uint32_t cp = c < 0x80 ? c : decode(s, lx->length, lx->pos, &size);
    if (c == '\\' || id_start(cp)) { scan_name(lx), t->type = T_NAME; break; }
    lex_fail(lx, t->start, "unexpected character");
  }
  t->end = (uint32_t)lx->pos;
}

void lex_regex(lexer *lx) {
  const char *s = lx->source;
  token *t = &lx->token;
  size_t pos = t->start + 1;
  int in_class = 0;
  for (;;) {
    if (pos >= lx->length || s[pos] == '\n' || s[pos] == '\r') lex_fail(lx, t->start, "unterminated regular expression");
    char c = s[pos];
    if (c == '\\') { pos += 2; continue; }
    if (c == '[') in_class = 1;
    else if (c == ']') in_class = 0;
    else if (c == '/' && !in_class) break;
    pos++;
  }
  t->type = T_REGEX;
  t->name = (span){ s + t->start + 1, (uint32_t)(pos - t->start - 1) };
  size_t flags = ++pos;
  while (pos < lx->length && ((s[pos] >= 'a' && s[pos] <= 'z') || (s[pos] >= 'A' && s[pos] <= 'Z'))) pos++;
  t->extra = (span){ s + flags, (uint32_t)(pos - flags) };
  lx->pos = pos, t->end = (uint32_t)pos;
}

void lex_template_continue(lexer *lx) {
  lx->pos = lx->token.start + 1;
  lx->token.tail = 0, lx->token.bad_escape = 0;
  scan_template(lx);
  lx->token.end = (uint32_t)lx->pos;
}
