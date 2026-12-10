// RegExp: a pattern is parsed to a tree, compiled to a small program and run by a backtracking matcher whose
// choice points and undo records live on a heap stack, so a long subject cannot overflow the C stack.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "builtins.h"
#include "unicode.h"

enum { F_D = 1, F_G = 2, F_I = 4, F_M = 8, F_S = 16, F_U = 32, F_V = 64, F_Y = 128 };

// ---- Classes.
typedef struct { uint32_t lo, hi; } range;
enum { PT_CATEGORY, PT_BINARY, PT_SCRIPT, PT_SCRIPT_EXT, PT_DIGIT, PT_WORD, PT_SPACE, PT_ANY, PT_ASCII, PT_ASSIGNED };
typedef struct { int kind; int32_t value; bool negate; } prop_test;
typedef struct {
  range *ranges;
  uint32_t nranges, rcap;
  prop_test *props;
  uint32_t nprops, pcap;
  uint64_t ascii[2];
  uint8_t latin1[256];
  uint8_t neon_tbl[16];
  int16_t range_lo, range_hi;  // >= 0 if latin1[0..255] is a single contiguous range [lo..hi]
  bool negate;
} class_set;

static void class_add(class_set *c, uint32_t lo, uint32_t hi) {
  if (c->nranges == c->rcap) {
    c->rcap = c->rcap ? c->rcap * 2 : 8;
    c->ranges = realloc(c->ranges, c->rcap * sizeof(range));
  }
  c->ranges[c->nranges++] = (range){ lo, hi };
}

static void class_prop(class_set *c, int kind, int32_t v, bool negate) {
  if (c->nprops == c->pcap) {
    c->pcap = c->pcap ? c->pcap * 2 : 4;
    c->props = realloc(c->props, c->pcap * sizeof(prop_test));
  }
  c->props[c->nprops++] = (prop_test){ kind, v, negate };
}

static bool is_word(uint32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

static bool prop_holds(const prop_test *p, uint32_t c) {
  bool r;
  switch (p->kind) {
  case PT_DIGIT: r = c >= '0' && c <= '9'; break;
  case PT_WORD: r = is_word(c); break;
  case PT_SPACE: r = unicode_is_space(c); break;
  case PT_ANY: r = true; break;
  case PT_ASCII: r = c < 128; break;
  case PT_ASSIGNED: { int g = unicode_general_category(c); r = g != 0; break; }
  case PT_CATEGORY: { int g = unicode_general_category(c); r = g >= 0 && ((1u << g) & (uint32_t)p->value); break; }
  case PT_BINARY: r = unicode_has_property(c, p->value) == 1; break;
  case PT_SCRIPT: r = unicode_int_property(c, 0x100A) == p->value; break;  // UCHAR_SCRIPT
  default: r = unicode_has_script(c, p->value) == 1; break;
  }
  return r != p->negate;
}

static bool class_has_raw(const class_set *c, uint32_t ch) {
  for (uint32_t i = 0; i < c->nranges; i++) if (ch >= c->ranges[i].lo && ch <= c->ranges[i].hi) return true;
  for (uint32_t i = 0; i < c->nprops; i++) if (prop_holds(&c->props[i], ch)) return true;
  return false;
}

// ---- Programs.
enum { R_CHAR, R_CHAR_I, R_ANY, R_ANY_ALL, R_CLASS, R_BOL, R_EOL, R_WORDB, R_NWORDB, R_BACKREF, R_SPLIT, R_JMP,
       R_SAVE, R_RESET, R_REG_ZERO, R_REG_POS, R_LOOP, R_LOOP_END, R_SPAN, R_LOOK, R_LOOK_END, R_MATCH };
typedef struct { uint8_t op, back, flag; int32_t a, b, c, d; } insn;

typedef int (*re_jit_fn)(const uint8_t *buf, uint32_t len, uint32_t pos, int32_t *caps);

typedef struct program {
  insn *code;
  uint32_t count, cap;
  class_set *classes;
  uint32_t nclasses;
  uint32_t ncaps;  // including group 0
  uint32_t nregs;
  uint32_t flags;
  int32_t first_char;  // a literal every match starts with, or -1
  re_jit_fn jit;
  bool jit_no_bt;      // true if jit never backtracks (needs no caps pre-init for test())
  bool anchored;       // true if non-multiline ^ at code[1]
} program;

static re_jit_fn re_jit_compile(program *p);

static void program_free(program *p) {
  if (!p) return;
  for (uint32_t i = 0; i < p->nclasses; i++) free(p->classes[i].ranges), free(p->classes[i].props);
  free(p->classes), free(p->code), free(p);
}

static uint32_t canonicalize(uint32_t c, uint32_t flags) {
  if (flags & (F_U | F_V)) {
    if (c < 128) return c >= 'A' && c <= 'Z' ? c + 32 : c;
    return unicode_simple_case(c, 2);
  }
  if (c < 128) return c >= 'a' && c <= 'z' ? c - 32 : c;
  uint32_t u = unicode_simple_case(c, 0);
  if (u > 0xFFFF || u < 128) return c;
  return u;
}

static bool class_has_slow(const program *p, const class_set *c, uint32_t ch) {
  bool r = class_has_raw(c, ch);
  if (!r && (p->flags & F_I)) {
    uint32_t forms[3] = { unicode_simple_case(ch, 0), unicode_simple_case(ch, 1), unicode_simple_case(ch, 2) };
    for (int i = 0; i < 3 && !r; i++) if (forms[i] != ch) r = class_has_raw(c, forms[i]);
  }
  return r != c->negate;
}

static inline bool class_has(const program *p, const class_set *c, uint32_t ch) {
  if (ch < 256) return c->latin1[ch] != 0;
  return class_has_slow(p, c, ch);
}

// ---- The tree.
enum { N_EMPTY, N_CHAR, N_ANY, N_CLASS, N_SEQ, N_ALT, N_GROUP, N_REPEAT, N_BOL, N_EOL, N_WORDB, N_BACKREF, N_LOOK };
typedef struct node {
  int kind;
  uint32_t c;           // N_CHAR: the code point; N_CLASS: the class; N_BACKREF: the group
  int32_t group;        // N_GROUP: the capture index, or -1; N_BACKREF by name: resolved later
  int32_t min, max;     // N_REPEAT; max -1 for no limit
  bool greedy, negate, behind;
  struct node **kids;
  uint32_t nkids, kcap;
  int32_t first_cap, last_cap;  // the captures inside, for N_REPEAT's reset
  const uint16_t *name;  // N_BACKREF by name
  uint32_t name_length;
} node;

typedef struct {
  runtime *rt;
  const uint16_t *src;
  uint32_t length, at;
  uint32_t flags;
  program *prog;
  uint32_t ncaps;
  const uint16_t **names;   // per capture: its name in src, or NULL
  uint32_t *name_lengths;
  uint32_t total_caps;      // from the prescan
  bool has_named;
  const char *error;
  node **all;               // every node, freed at the end
  uint32_t nall, acap;
} parser;

static node *new_node(parser *ps, int kind) {
  node *n = calloc(1, sizeof(node));
  n->kind = kind, n->group = -1, n->first_cap = -1, n->last_cap = -1;
  if (ps->nall == ps->acap) {
    ps->acap = ps->acap ? ps->acap * 2 : 32;
    ps->all = realloc(ps->all, ps->acap * sizeof(node *));
  }
  ps->all[ps->nall++] = n;
  return n;
}

static void add_kid(node *n, node *k) {
  if (n->nkids == n->kcap) {
    n->kcap = n->kcap ? n->kcap * 2 : 4;
    n->kids = realloc(n->kids, n->kcap * sizeof(node *));
  }
  n->kids[n->nkids++] = k;
}

static bool unicode_mode(parser *ps) { return ps->flags & (F_U | F_V); }
static bool more(parser *ps) { return ps->at < ps->length; }
static uint32_t peek(parser *ps) { return ps->at < ps->length ? ps->src[ps->at] : 0xFFFFFFFF; }
static uint32_t peek_at(parser *ps, uint32_t k) { return ps->at + k < ps->length ? ps->src[ps->at + k] : 0xFFFFFFFF; }

// The next source character: a code point in Unicode mode.
static uint32_t next_char(parser *ps) {
  uint32_t c = ps->src[ps->at++];
  if (unicode_mode(ps) && c >= 0xD800 && c <= 0xDBFF && ps->at < ps->length && ps->src[ps->at] >= 0xDC00 && ps->src[ps->at] <= 0xDFFF)
    c = 0x10000 + ((c - 0xD800) << 10) + (ps->src[ps->at++] - 0xDC00);
  return c;
}

static node *fail(parser *ps, const char *message) {
  if (!ps->error) ps->error = message;
  return NULL;
}

static int hex_value(uint32_t c) {
  if (c >= '0' && c <= '9') return (int)(c - '0');
  if ((c | 32) >= 'a' && (c | 32) <= 'f') return (int)((c | 32) - 'a' + 10);
  return -1;
}

static bool read_hex(parser *ps, int n, uint32_t *out) {
  uint32_t v = 0;
  for (int i = 0; i < n; i++) {
    int h = hex_value(peek_at(ps, (uint32_t)i));
    if (h < 0) return false;
    v = v * 16 + (uint32_t)h;
  }
  ps->at += (uint32_t)n;
  *out = v;
  return true;
}

// \u escapes: four digits (a surrogate pair joined in Unicode mode), or {…} in Unicode mode.
static bool read_unicode_escape(parser *ps, uint32_t *out) {
  if (peek(ps) == '{' && unicode_mode(ps)) {
    ps->at++;
    uint32_t v = 0;
    int n = 0;
    while (hex_value(peek(ps)) >= 0) { v = v * 16 + (uint32_t)hex_value(peek(ps)); ps->at++; n++; if (v > 0x10FFFF) return false; }
    if (!n || peek(ps) != '}') return false;
    ps->at++;
    *out = v;
    return true;
  }
  uint32_t v;
  if (!read_hex(ps, 4, &v)) return false;
  if (unicode_mode(ps) && v >= 0xD800 && v <= 0xDBFF && peek(ps) == '\\' && peek_at(ps, 1) == 'u') {
    uint32_t saved = ps->at, lo;
    ps->at += 2;
    if (read_hex(ps, 4, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
    else ps->at = saved;
  }
  *out = v;
  return true;
}

// \p{…} and \P{…}: a property test into the class.
static bool read_property(parser *ps, class_set *c, bool negate) {
  if (peek(ps) != '{') return false;
  ps->at++;
  char name[64], value_name[64];
  int n = 0;
  while (more(ps) && peek(ps) != '}' && peek(ps) != '=') { if (n < 63) name[n++] = (char)peek(ps); ps->at++; }
  name[n] = 0;
  value_name[0] = 0;
  if (peek(ps) == '=') {
    ps->at++;
    int m = 0;
    while (more(ps) && peek(ps) != '}') { if (m < 63) value_name[m++] = (char)peek(ps); ps->at++; }
    value_name[m] = 0;
  }
  if (peek(ps) != '}') return false;
  ps->at++;
  if (value_name[0]) {
    if (!strcmp(name, "General_Category") || !strcmp(name, "gc")) {
      int mask = unicode_property_value_enum(0x2000, value_name);  // UCHAR_GENERAL_CATEGORY_MASK
      if (mask <= 0) return false;
      class_prop(c, PT_CATEGORY, mask, negate);
      return true;
    }
    bool extensions = !strcmp(name, "Script_Extensions") || !strcmp(name, "scx");
    if (extensions || !strcmp(name, "Script") || !strcmp(name, "sc")) {
      int script = unicode_property_value_enum(0x100A, value_name);  // UCHAR_SCRIPT
      if (script < 0) return false;
      class_prop(c, extensions ? PT_SCRIPT_EXT : PT_SCRIPT, script, negate);
      return true;
    }
    return false;
  }
  if (!strcmp(name, "Any")) { class_prop(c, PT_ANY, 0, negate); return true; }
  if (!strcmp(name, "ASCII")) { class_prop(c, PT_ASCII, 0, negate); return true; }
  if (!strcmp(name, "Assigned")) { class_prop(c, PT_ASSIGNED, 0, negate); return true; }
  int mask = unicode_property_value_enum(0x2000, name);
  if (mask > 0) { class_prop(c, PT_CATEGORY, mask, negate); return true; }
  int property = unicode_property_enum(name);
  if (property >= 0 && property < 0x1000) { class_prop(c, PT_BINARY, property, negate); return true; }
  return false;
}

// A class escape (\d \w \s and their negations, \p) into a class; false when it is not one.
static bool class_escape(parser *ps, uint32_t e, class_set *c) {
  switch (e) {
  case 'd': class_prop(c, PT_DIGIT, 0, false); return true;
  case 'D': class_prop(c, PT_DIGIT, 0, true); return true;
  case 'w': class_prop(c, PT_WORD, 0, false); return true;
  case 'W': class_prop(c, PT_WORD, 0, true); return true;
  case 's': class_prop(c, PT_SPACE, 0, false); return true;
  case 'S': class_prop(c, PT_SPACE, 0, true); return true;
  }
  return false;
}

// A character escape after the backslash; *ok false on a syntax error.
static uint32_t char_escape(parser *ps, uint32_t e, bool in_class, bool *ok) {
  *ok = true;
  switch (e) {
  case 't': return 9;
  case 'n': return 10;
  case 'v': return 11;
  case 'f': return 12;
  case 'r': return 13;
  case '0':
    if (!(peek(ps) >= '0' && peek(ps) <= '9')) return 0;
    if (unicode_mode(ps)) { *ok = false; return 0; }
    // Annex B: a legacy octal escape.
    {
      uint32_t v = 0;
      ps->at--;
      for (int i = 0; i < 3 && peek(ps) >= '0' && peek(ps) <= '7'; i++) { v = v * 8 + (peek(ps) - '0'); ps->at++; if (v > 0377 / 8 && i == 1 && v * 8 > 0377) break; }
      return v;
    }
  case 'c': {
    uint32_t l = peek(ps);
    if ((l | 32) >= 'a' && (l | 32) <= 'z') { ps->at++; return l % 32; }
    if (in_class && !unicode_mode(ps) && ((l >= '0' && l <= '9') || l == '_')) { ps->at++; return l % 32; }
    if (unicode_mode(ps)) { *ok = false; return 0; }
    ps->at--;
    return '\\';
  }
  case 'x': {
    uint32_t v;
    if (read_hex(ps, 2, &v)) return v;
    if (unicode_mode(ps)) { *ok = false; return 0; }
    return 'x';
  }
  case 'u': {
    uint32_t v;
    if (read_unicode_escape(ps, &v)) return v;
    if (unicode_mode(ps)) { *ok = false; return 0; }
    return 'u';
  }
  case '-':
    if (in_class) return '-';
    break;
  case 'b':
    if (in_class) return 8;
    break;
  }
  if (unicode_mode(ps)) {
    if (e == '^' || e == '$' || e == '\\' || e == '.' || e == '*' || e == '+' || e == '?' || e == '(' || e == ')' ||
        e == '[' || e == ']' || e == '{' || e == '}' || e == '|' || e == '/')
      return e;
    *ok = false;
    return 0;
  }
  if (!in_class && e >= '1' && e <= '9') {  // Annex B: an octal escape when it is no backreference
    if (e >= '8') return e;
    uint32_t v = e - '0';
    for (int i = 0; i < 2 && peek(ps) >= '0' && peek(ps) <= '7' && v * 8 + (peek(ps) - '0') <= 0377; i++) { v = v * 8 + (peek(ps) - '0'); ps->at++; }
    return v;
  }
  if (in_class && e >= '1' && e <= '9') {
    if (e >= '8') return e;
    uint32_t v = e - '0';
    for (int i = 0; i < 2 && peek(ps) >= '0' && peek(ps) <= '7' && v * 8 + (peek(ps) - '0') <= 0377; i++) { v = v * 8 + (peek(ps) - '0'); ps->at++; }
    return v;
  }
  if (e == 'k' && ps->has_named) { *ok = false; return 0; }
  return e;  // an identity escape
}

static uint32_t new_class(parser *ps) {
  program *p = ps->prog;
  p->classes = realloc(p->classes, (p->nclasses + 1) * sizeof(class_set));
  memset(&p->classes[p->nclasses], 0, sizeof(class_set));
  return p->nclasses++;
}

// [ … ]: the class's index.
static node *parse_class(parser *ps) {
  uint32_t idx = new_class(ps);
  class_set *c = &ps->prog->classes[idx];
  if (peek(ps) == '^') { ps->at++; c->negate = true; }
  for (;;) {
    if (!more(ps)) return fail(ps, "missing terminating ] for character class");
    if (peek(ps) == ']') { ps->at++; break; }
    // One atom: a character, or a class escape (which cannot start or end a range).
    uint32_t lo;
    bool lo_is_class = false;
    uint32_t ch = next_char(ps);
    if (ch == '\\') {
      if (!more(ps)) return fail(ps, "\\ at end of pattern");
      uint32_t e = next_char(ps);
      c = &ps->prog->classes[idx];
      if (class_escape(ps, e, c)) lo_is_class = true;
      else if ((e == 'p' || e == 'P') && unicode_mode(ps)) {
        if (!read_property(ps, c, e == 'P')) return fail(ps, "invalid property name in character class");
        lo_is_class = true;
      } else {
        bool ok;
        lo = char_escape(ps, e, true, &ok);
        if (!ok) return fail(ps, "invalid escape");
      }
    } else {
      lo = ch;
    }
    if (peek(ps) == '-' && peek_at(ps, 1) != ']' && peek_at(ps, 1) != 0xFFFFFFFF) {
      ps->at++;
      uint32_t hi;
      bool hi_is_class = false;
      uint32_t ch2 = next_char(ps);
      if (ch2 == '\\') {
        uint32_t e = next_char(ps);
        class_set probe = { 0 };
        if (class_escape(ps, e, &probe) || ((e == 'p' || e == 'P') && unicode_mode(ps))) {
          free(probe.props);
          if (unicode_mode(ps)) return fail(ps, "invalid character class");
          // Annex B: a class escape after '-' makes '-' a literal.
          c = &ps->prog->classes[idx];
          if (!lo_is_class) class_add(c, lo, lo);
          class_add(c, '-', '-');
          class_escape(ps, e, c);
          continue;
        }
        bool ok;
        hi = char_escape(ps, e, true, &ok);
        if (!ok) return fail(ps, "invalid escape");
      } else {
        hi = ch2;
      }
      c = &ps->prog->classes[idx];
      if (lo_is_class || hi_is_class) {
        if (unicode_mode(ps)) return fail(ps, "invalid character class");
        class_add(c, '-', '-');
        class_add(c, hi, hi);
        continue;
      }
      if (lo > hi) return fail(ps, "range out of order in character class");
      class_add(c, lo, hi);
      continue;
    }
    c = &ps->prog->classes[idx];
    if (!lo_is_class) class_add(c, lo, lo);
  }
  node *n = new_node(ps, N_CLASS);
  n->c = idx;
  return n;
}

static node *parse_disjunction(parser *ps);

static bool read_name(parser *ps, const uint16_t **name, uint32_t *length) {
  // after "<": up to ">"
  uint32_t start = ps->at;
  while (more(ps) && peek(ps) != '>') ps->at++;
  if (!more(ps) || ps->at == start) return false;
  *name = ps->src + start;
  *length = ps->at - start;
  ps->at++;
  return true;
}

static bool parse_braces(parser *ps, int32_t *min, int32_t *max) {
  // at "{": {n}, {n,}, {n,m}; false (with at unchanged) when it is not a quantifier
  uint32_t saved = ps->at;
  ps->at++;
  double a = 0, b;
  int digits = 0;
  while (peek(ps) >= '0' && peek(ps) <= '9') { a = a * 10 + (peek(ps) - '0'); ps->at++; digits++; }
  if (!digits) { ps->at = saved; return false; }
  b = a;
  if (peek(ps) == ',') {
    ps->at++;
    int d2 = 0;
    b = 0;
    while (peek(ps) >= '0' && peek(ps) <= '9') { b = b * 10 + (peek(ps) - '0'); ps->at++; d2++; }
    if (!d2) b = -1;
  }
  if (peek(ps) != '}') { ps->at = saved; return false; }
  ps->at++;
  *min = a > 0x7FFFFFFF ? 0x7FFFFFFF : (int32_t)a;
  *max = b < 0 ? -1 : b > 0x7FFFFFFF ? 0x7FFFFFFF : (int32_t)b;
  return true;
}

static node *parse_term(parser *ps) {
  uint32_t c = peek(ps);
  node *atom = NULL;
  bool quantifiable = true;
  switch (c) {
  case '^': ps->at++; return new_node(ps, N_BOL);
  case '$': ps->at++; return new_node(ps, N_EOL);
  case '.': ps->at++; atom = new_node(ps, N_ANY); break;
  case '[': ps->at++; atom = parse_class(ps); if (!atom) return NULL; break;
  case '(': {
    ps->at++;
    if (peek(ps) == '?') {
      uint32_t k = peek_at(ps, 1);
      if (k == ':') {
        ps->at += 2;
        atom = parse_disjunction(ps);
        if (!atom) return NULL;
      } else if (k == '=' || k == '!' || (k == '<' && (peek_at(ps, 2) == '=' || peek_at(ps, 2) == '!'))) {
        bool behind = k == '<';
        ps->at += behind ? 3 : 2;
        node *look = new_node(ps, N_LOOK);
        look->behind = behind;
        look->negate = ps->src[ps->at - 1] == '!';
        node *body = parse_disjunction(ps);
        if (!body) return NULL;
        add_kid(look, body);
        atom = look;
        quantifiable = !behind && !unicode_mode(ps);
      } else if (k == '<') {
        ps->at += 2;
        const uint16_t *name;
        uint32_t length;
        if (!read_name(ps, &name, &length)) return fail(ps, "invalid capture group name");
        uint32_t index = ++ps->ncaps;
        for (uint32_t i = 1; i < index; i++)
          if (ps->names[i] && ps->name_lengths[i] == length && !memcmp(ps->names[i], name, length * 2)) return fail(ps, "duplicate capture group name");
        ps->names[index] = name, ps->name_lengths[index] = length;
        node *g = new_node(ps, N_GROUP);
        g->group = (int32_t)index;
        node *body = parse_disjunction(ps);
        if (!body) return NULL;
        add_kid(g, body);
        atom = g;
      } else {
        return fail(ps, "invalid group");
      }
    } else {
      uint32_t index = ++ps->ncaps;
      node *g = new_node(ps, N_GROUP);
      g->group = (int32_t)index;
      node *body = parse_disjunction(ps);
      if (!body) return NULL;
      add_kid(g, body);
      atom = g;
    }
    if (peek(ps) != ')') return fail(ps, "missing )");
    ps->at++;
    if (!quantifiable) return atom;
    break;
  }
  case ')': return fail(ps, "unmatched parentheses");
  case '*': case '+': case '?': return fail(ps, "nothing to repeat");
  case '{':
    if (unicode_mode(ps)) return fail(ps, "nothing to repeat");
    { int32_t a, b; if (parse_braces(ps, &a, &b)) return fail(ps, "nothing to repeat"); }
    ps->at++;
    atom = new_node(ps, N_CHAR);
    atom->c = '{';
    break;
  case '}': case ']':
    if (unicode_mode(ps)) return fail(ps, "lone quantifier brackets");
    ps->at++;
    atom = new_node(ps, N_CHAR);
    atom->c = c;
    break;
  case '\\': {
    ps->at++;
    if (!more(ps)) return fail(ps, "\\ at end of pattern");
    uint32_t e = next_char(ps);
    if (e == 'b' || e == 'B') { node *w = new_node(ps, N_WORDB); w->negate = e == 'B'; return w; }
    if (e >= '1' && e <= '9') {
      uint32_t save = ps->at, v = e - '0';
      while (peek(ps) >= '0' && peek(ps) <= '9') { v = v * 10 + (peek(ps) - '0'); ps->at++; if (v > 100000) break; }
      if (v <= ps->total_caps) {
        atom = new_node(ps, N_BACKREF);
        atom->c = v;
        break;
      }
      if (unicode_mode(ps)) return fail(ps, "invalid escape");
      ps->at = save;
    }
    if (e == 'k' && (unicode_mode(ps) || ps->has_named)) {
      if (peek(ps) != '<') return fail(ps, "invalid named reference");
      ps->at++;
      atom = new_node(ps, N_BACKREF);
      if (!read_name(ps, &atom->name, &atom->name_length)) return fail(ps, "invalid named reference");
      break;
    }
    uint32_t idx = new_class(ps);
    class_set *cs = &ps->prog->classes[idx];
    if (class_escape(ps, e, cs) || ((e == 'p' || e == 'P') && unicode_mode(ps) && read_property(ps, cs, e == 'P'))) {
      atom = new_node(ps, N_CLASS);
      atom->c = idx;
      break;
    }
    ps->prog->nclasses--;
    if ((e == 'p' || e == 'P') && unicode_mode(ps)) return fail(ps, "invalid property name");
    bool ok;
    uint32_t ch = char_escape(ps, e, false, &ok);
    if (!ok) return fail(ps, "invalid escape");
    atom = new_node(ps, N_CHAR);
    atom->c = ch;
    break;
  }
  default:
    atom = new_node(ps, N_CHAR);
    atom->c = next_char(ps);
  }
  // A quantifier.
  int32_t min, max;
  uint32_t q = peek(ps);
  if (q == '*') { ps->at++; min = 0, max = -1; }
  else if (q == '+') { ps->at++; min = 1, max = -1; }
  else if (q == '?') { ps->at++; min = 0, max = 1; }
  else if (q == '{' && parse_braces(ps, &min, &max)) {
    if (max >= 0 && max < min) return fail(ps, "numbers out of order in {} quantifier");
  } else {
    return atom;
  }
  node *r = new_node(ps, N_REPEAT);
  r->min = min, r->max = max, r->greedy = true;
  if (peek(ps) == '?') { ps->at++; r->greedy = false; }
  add_kid(r, atom);
  return r;
}

static node *parse_alternative(parser *ps) {
  node *seq = new_node(ps, N_SEQ);
  while (more(ps) && peek(ps) != '|' && peek(ps) != ')') {
    node *t = parse_term(ps);
    if (!t) return NULL;
    add_kid(seq, t);
  }
  return seq;
}

static node *parse_disjunction(parser *ps) {
  node *first = parse_alternative(ps);
  if (!first) return NULL;
  if (peek(ps) != '|') return first;
  node *alt = new_node(ps, N_ALT);
  add_kid(alt, first);
  while (peek(ps) == '|') {
    ps->at++;
    node *next = parse_alternative(ps);
    if (!next) return NULL;
    add_kid(alt, next);
  }
  return alt;
}

// Counts the capture groups and sees whether any is named, before parsing (for \N and \k).
static void prescan(parser *ps) {
  bool in_class = false;
  for (uint32_t i = 0; i < ps->length; i++) {
    uint16_t c = ps->src[i];
    if (c == '\\') { i++; continue; }
    if (in_class) { if (c == ']') in_class = false; continue; }
    if (c == '[') { in_class = true; continue; }
    if (c != '(') continue;
    if (i + 1 < ps->length && ps->src[i + 1] == '?') {
      if (i + 2 < ps->length && ps->src[i + 2] == '<' && i + 3 < ps->length && ps->src[i + 3] != '=' && ps->src[i + 3] != '!') {
        ps->total_caps++;
        ps->has_named = true;
      }
      continue;
    }
    ps->total_caps++;
  }
}

// ---- Emission.
static uint32_t emit(program *p, insn x) {
  if (p->count == p->cap) {
    p->cap = p->cap ? p->cap * 2 : 32;
    p->code = realloc(p->code, p->cap * sizeof(insn));
  }
  p->code[p->count] = x;
  return p->count++;
}

static void mark_caps(node *n, int32_t *first, int32_t *last) {
  if (n->kind == N_GROUP && n->group > 0) {
    if (*first < 0 || n->group < *first) *first = n->group;
    if (n->group > *last) *last = n->group;
  }
  for (uint32_t i = 0; i < n->nkids; i++) mark_caps(n->kids[i], first, last);
}

static bool single_unit(parser *ps, node *n) {
  return n->kind == N_CHAR || n->kind == N_ANY || n->kind == N_CLASS;
}

static void emit_node(parser *ps, node *n, bool back);

static void emit_atom(parser *ps, node *n, bool back) {
  program *p = ps->prog;
  uint32_t flags = ps->flags;
  switch (n->kind) {
  case N_CHAR:
    if (flags & F_I) emit(p, (insn){ R_CHAR_I, back, 0, (int32_t)canonicalize(n->c, flags), 0, 0, 0 });
    else emit(p, (insn){ R_CHAR, back, 0, (int32_t)n->c, 0, 0, 0 });
    break;
  case N_ANY: emit(p, (insn){ (flags & F_S) ? R_ANY_ALL : R_ANY, back, 0, 0, 0, 0, 0 }); break;
  case N_CLASS: emit(p, (insn){ R_CLASS, back, 0, (int32_t)n->c, 0, 0, 0 }); break;
  }
}

static void emit_node(parser *ps, node *n, bool back) {
  program *p = ps->prog;
  switch (n->kind) {
  case N_EMPTY: break;
  case N_CHAR: case N_ANY: case N_CLASS: emit_atom(ps, n, back); break;
  case N_SEQ:
    if (back) for (uint32_t i = n->nkids; i-- > 0;) emit_node(ps, n->kids[i], back);
    else for (uint32_t i = 0; i < n->nkids; i++) emit_node(ps, n->kids[i], back);
    break;
  case N_ALT: {
    uint32_t *jumps = malloc(n->nkids * sizeof(uint32_t));
    for (uint32_t i = 0; i < n->nkids; i++) {
      uint32_t split = 0;
      bool last = i + 1 == n->nkids;
      if (!last) split = emit(p, (insn){ R_SPLIT, 0, 0, 0, 0, 0, 0 });
      if (!last) p->code[split].a = (int32_t)p->count;
      emit_node(ps, n->kids[i], back);
      if (!last) {
        jumps[i] = emit(p, (insn){ R_JMP, 0, 0, 0, 0, 0, 0 });
        p->code[split].b = (int32_t)p->count;
      }
    }
    for (uint32_t i = 0; i + 1 < n->nkids; i++) p->code[jumps[i]].a = (int32_t)p->count;
    free(jumps);
    break;
  }
  case N_GROUP:
    if (n->group > 0) emit(p, (insn){ R_SAVE, back, 0, n->group * 2 + (back ? 1 : 0), 0, 0, 0 });
    emit_node(ps, n->kids[0], back);
    if (n->group > 0) emit(p, (insn){ R_SAVE, back, 0, n->group * 2 + (back ? 0 : 1), 0, 0, 0 });
    break;
  case N_BOL: emit(p, (insn){ R_BOL, back, 0, 0, 0, 0, 0 }); break;
  case N_EOL: emit(p, (insn){ R_EOL, back, 0, 0, 0, 0, 0 }); break;
  case N_WORDB: emit(p, (insn){ n->negate ? R_NWORDB : R_WORDB, back, 0, 0, 0, 0, 0 }); break;
  case N_BACKREF: emit(p, (insn){ R_BACKREF, back, 0, (int32_t)n->c, 0, 0, 0 }); break;
  case N_LOOK: {
    uint32_t look = emit(p, (insn){ R_LOOK, n->behind, n->negate, 0, 0, 0, 0 });
    emit_node(ps, n->kids[0], n->behind);
    emit(p, (insn){ R_LOOK_END, 0, 0, 0, 0, 0, 0 });
    p->code[look].a = (int32_t)p->count;
    break;
  }
  case N_REPEAT: {
    node *k = n->kids[0];
    if (n->max == 0) break;
    int32_t first = -1, last = -1;
    mark_caps(k, &first, &last);
    if (n->greedy && single_unit(ps, k)) {
      emit(p, (insn){ R_SPAN, back, 0, n->min, n->max, 0, 0 });
      emit_atom(ps, k, back);
      break;
    }
    if (n->min == 1 && n->max == 1) { emit_node(ps, k, back); break; }
    if (n->min == 0 && n->max == 1 &&
        (first < 0 || k->kind == N_CHAR || k->kind == N_CLASS || k->kind == N_ANY ||
         (k->kind == N_SEQ && k->nkids > 0 && (k->kids[0]->kind == N_CHAR || k->kids[0]->kind == N_CLASS || k->kids[0]->kind == N_ANY)))) {
      uint32_t split = emit(p, (insn){ R_SPLIT, 0, 0, 0, 0, 0, 0 });
      uint32_t body = p->count;
      if (first > 0) emit(p, (insn){ R_RESET, 0, 0, first, last, 0, 0 });
      emit_node(ps, k, back);
      uint32_t end = p->count;
      if (n->greedy) p->code[split].a = (int32_t)body, p->code[split].b = (int32_t)end;
      else p->code[split].a = (int32_t)end, p->code[split].b = (int32_t)body;
      break;
    }
    int32_t counter = (int32_t)p->nregs++, position = (int32_t)p->nregs++;
    emit(p, (insn){ R_REG_ZERO, 0, 0, counter, 0, 0, 0 });
    uint32_t loop = emit(p, (insn){ R_LOOP, back, n->greedy, counter, n->min, n->max, 0 });
    emit(p, (insn){ R_REG_POS, 0, 0, position, 0, 0, 0 });
    if (first > 0) emit(p, (insn){ R_RESET, 0, 0, first, last, 0, 0 });
    emit_node(ps, k, back);
    emit(p, (insn){ R_LOOP_END, 0, 0, counter, position, n->min, (int32_t)loop });
    p->code[loop].d = (int32_t)p->count;
    break;
  }
  }
}

// Resolves \k<name> references to group numbers.
static bool resolve_names(parser *ps, node *n) {
  if (n->kind == N_BACKREF && n->name) {
    for (uint32_t i = 1; i <= ps->ncaps; i++)
      if (ps->names[i] && ps->name_lengths[i] == n->name_length && !memcmp(ps->names[i], n->name, n->name_length * 2)) { n->c = i; return true; }
    ps->error = "invalid named capture referenced";
    return false;
  }
  for (uint32_t i = 0; i < n->nkids; i++) if (!resolve_names(ps, n->kids[i])) return false;
  return true;
}

// A literal every match must start with, so the search can skip ahead.
static int32_t first_char_of(node *n) {
  switch (n->kind) {
  case N_CHAR: return (int32_t)n->c;
  case N_SEQ: return n->nkids ? first_char_of(n->kids[0]) : -1;
  case N_GROUP: return first_char_of(n->kids[0]);
  case N_REPEAT: return n->min > 0 ? first_char_of(n->kids[0]) : -1;
  default: return -1;
  }
}

// ---- The RegExp object.
typedef struct {
  object o;
  value source, flags;
  value names;   // an array: per capture, its name or undefined; undefined when no group is named
  program *prog;
} regexp_object;

static void trace_regexp(runtime *rt, object *o) {
  regexp_object *r = (regexp_object *)o;
  gc_mark_value(rt, r->source), gc_mark_value(rt, r->flags), gc_mark_value(rt, r->names);
}
static void finalize_regexp(runtime *rt, object *o) { program_free(((regexp_object *)o)->prog), ((regexp_object *)o)->prog = NULL; }

static bool parse_flags(runtime *rt, value text, uint32_t *flags) {
  *flags = 0;
  string *s = as_string(text);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    const char *all = "dgimsuvy";
    const char *at = c < 128 ? strchr(all, c) : NULL;
    if (!at || !c) goto bad;
    uint32_t bit = 1u << (at - all);
    if (*flags & bit) goto bad;
    *flags |= bit;
  }
  if ((*flags & F_U) && (*flags & F_V)) goto bad;
  return true;
bad:;
  size_t len;
  char *t = str_to_utf8(s, &len);
  throw_error(rt, E_SYNTAX, "Invalid flags supplied to RegExp constructor '%s'", t);
  free(t);
  return false;
}

// Compiles; on a syntax error throws and returns NULL.
static program *compile(runtime *rt, value source, uint32_t flags, value *names) {
  string *s = as_string(source);
  uint16_t *units = malloc((s->length + 1) * sizeof(uint16_t));
  for (uint32_t i = 0; i < s->length; i++) units[i] = str_at(s, i);
  parser ps = { 0 };
  ps.rt = rt, ps.src = units, ps.length = s->length, ps.flags = flags;
  ps.prog = calloc(1, sizeof(program));
  ps.prog->flags = flags;
  prescan(&ps);
  ps.names = calloc(ps.total_caps + 2, sizeof(uint16_t *));
  ps.name_lengths = calloc(ps.total_caps + 2, sizeof(uint32_t));
  node *root = parse_disjunction(&ps);
  if (root && ps.at < ps.length) root = fail(&ps, "unmatched parentheses");
  if (root && !resolve_names(&ps, root)) root = NULL;
  program *p = ps.prog;
  if (root) {
    p->ncaps = ps.ncaps + 1;
    emit(p, (insn){ R_SAVE, 0, 0, 0, 0, 0, 0 });
    emit_node(&ps, root, false);
    emit(p, (insn){ R_SAVE, 0, 0, 1, 0, 0, 0 });
    emit(p, (insn){ R_MATCH, 0, 0, 0, 0, 0, 0 });
    for (uint32_t i = 0; i < p->nclasses; i++) {
      class_set *cs = &p->classes[i];
      uint64_t lo = 0, hi = 0;
      memset(cs->neon_tbl, 0, sizeof cs->neon_tbl);
      int rlo = -1, rhi = -1, runs = 0;
      bool prev = false;
      for (uint32_t ch = 0; ch < 256; ch++) {
        bool hit = class_has_slow(p, cs, ch);
        cs->latin1[ch] = hit ? 1 : 0;
        if (hit && !prev) { runs++; rlo = (int)ch; }
        if (hit) rhi = (int)ch;
        prev = hit;
        if (hit && ch < 128) {
          cs->neon_tbl[ch & 15] |= (uint8_t)(1u << (ch >> 4));
          if (ch < 64) lo |= 1ULL << ch;
          else hi |= 1ULL << (ch - 64);
        }
      }
      cs->ascii[0] = lo, cs->ascii[1] = hi;
      cs->range_lo = (int16_t)(runs == 1 ? rlo : -1);
      cs->range_hi = (int16_t)(runs == 1 ? rhi : -1);
    }
    p->first_char = (flags & F_I) ? -1 : first_char_of(root);
    if (p->first_char > 0xFFFF) p->first_char = -1;
    p->anchored = !(flags & F_M) && p->count > 1 && p->code[1].op == R_BOL;
    p->jit = re_jit_compile(p);
    *names = V_UNDEFINED;
    if (ps.has_named) {
      value list = array_new(rt, 0);
      array_push(rt, as_object(list), V_UNDEFINED);
      for (uint32_t i = 1; i <= ps.ncaps; i++)
        array_push(rt, as_object(list), ps.names[i] ? str_from_units(rt, ps.names[i], ps.name_lengths[i]) : V_UNDEFINED);
      *names = list;
    }
  } else {
    size_t len;
    char *t = str_to_utf8(s, &len);
    throw_error(rt, E_SYNTAX, "Invalid regular expression: %s", ps.error ? ps.error : "syntax error");
    free(t);
    program_free(p);
    p = NULL;
  }
  for (uint32_t i = 0; i < ps.nall; i++) free(ps.all[i]->kids), free(ps.all[i]);
  free(ps.all), free(ps.names), free(ps.name_lengths), free(units);
  return p;
}

// ---- The matcher.
enum { B_CHOICE, B_CAP, B_REG, B_SPAN };
typedef struct { int32_t kind, pc, pos, idx, old; } track;

typedef struct {
  const program *p;
  const string *s;
  uint32_t length;
  bool unicode;
  int32_t *caps, *regs;
  track *stack;
  track inline_stack[64];
  uint32_t sp, cap;
  bool overflow;
} matcher;

static bool push(matcher *m, track t) {
  if (m->sp == m->cap) {
    if (m->cap >= (1u << 26)) { m->overflow = true; return false; }
    uint32_t next_cap = m->cap ? m->cap * 2 : 256;
    if (m->stack == m->inline_stack) {
      track *heap = malloc(next_cap * sizeof(track));
      memcpy(heap, m->inline_stack, m->sp * sizeof(track));
      m->stack = heap;
    } else {
      m->stack = realloc(m->stack, next_cap * sizeof(track));
    }
    m->cap = next_cap;
  }
  m->stack[m->sp++] = t;
  return true;
}

static void set_cap(matcher *m, int32_t i, int32_t v) {
  if (m->caps[i] == v) return;
  push(m, (track){ B_CAP, 0, 0, i, m->caps[i] });
  m->caps[i] = v;
}

static void set_reg(matcher *m, int32_t i, int32_t v) {
  if (m->regs[i] == v) return;
  push(m, (track){ B_REG, 0, 0, i, m->regs[i] });
  m->regs[i] = v;
}

// Reads one character forward from pos (or backward, ending at pos); -1 at the edge.
static int64_t read_char(const matcher *m, int32_t pos, bool back, int32_t *next) {
  const string *s = m->s;
  if (!back) {
    if ((uint32_t)pos >= m->length) return -1;
    uint32_t c = str_at(s, (uint32_t)pos);
    *next = pos + 1;
    if (m->unicode && c >= 0xD800 && c <= 0xDBFF && (uint32_t)pos + 1 < m->length) {
      uint32_t lo = str_at(s, (uint32_t)pos + 1);
      if (lo >= 0xDC00 && lo <= 0xDFFF) { *next = pos + 2; return 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); }
    }
    return c;
  }
  if (pos <= 0) return -1;
  uint32_t c = str_at(s, (uint32_t)pos - 1);
  *next = pos - 1;
  if (m->unicode && c >= 0xDC00 && c <= 0xDFFF && pos >= 2) {
    uint32_t hi = str_at(s, (uint32_t)pos - 2);
    if (hi >= 0xD800 && hi <= 0xDBFF) { *next = pos - 2; return 0x10000 + ((hi - 0xD800) << 10) + (c - 0xDC00); }
  }
  return c;
}

static bool line_terminator(int64_t c) { return c == 10 || c == 13 || c == 0x2028 || c == 0x2029; }

static bool match_one(const matcher *m, const insn *x, int32_t pos, int32_t *next) {
  int64_t c = read_char(m, pos, x->back, next);
  if (c < 0) return false;
  switch (x->op) {
  case R_CHAR: return c == x->a;
  case R_CHAR_I: return canonicalize((uint32_t)c, m->p->flags) == (uint32_t)x->a;
  case R_ANY: return !line_terminator(c);
  case R_ANY_ALL: return true;
  default: return class_has(m->p, &m->p->classes[x->a], (uint32_t)c);
  }
}

static bool word_at(const matcher *m, int32_t pos) {
  if (pos < 0 || (uint32_t)pos >= m->length) return false;
  uint32_t c = str_at(m->s, (uint32_t)pos);
  if (is_word(c)) return true;
  if ((m->p->flags & F_I) && m->unicode) return c == 0x17F || c == 0x212A;
  return false;
}

// Runs from pc; returns 1 on reaching R_MATCH or R_LOOK_END (*end the position), 0 on failure with the stack back
// at base, -1 when the backtracking stack is exhausted.
static int run(matcher *m, int32_t pc, int32_t pos, uint32_t base, int32_t *end) {
  const insn *code = m->p->code;
  const bool narrow = !(m->s->h.bits & STR_WIDE) && !m->unicode;
  const uint8_t *nbuf = narrow ? m->s->u.narrow : NULL;
  for (;;) {
    const insn *x = &code[pc];
    int32_t next;
    switch (x->op) {
    case R_CHAR:
      if (narrow && !x->back) {
        if ((uint32_t)pos >= m->length || nbuf[pos] != (uint32_t)x->a) goto backtrack;
        pos++, pc++;
        continue;
      }
      if (!match_one(m, x, pos, &next)) goto backtrack;
      pos = next, pc++;
      continue;
    case R_CLASS:
      if (narrow && !x->back) {
        if ((uint32_t)pos >= m->length) goto backtrack;
        uint8_t ch = nbuf[pos];
        const class_set *cs = &m->p->classes[x->a];
        if (ch < 128 ? !((cs->ascii[ch >> 6] >> (ch & 63)) & 1) : !class_has_slow(m->p, cs, ch)) goto backtrack;
        pos++, pc++;
        continue;
      }
      if (!match_one(m, x, pos, &next)) goto backtrack;
      pos = next, pc++;
      continue;
    case R_CHAR_I: case R_ANY: case R_ANY_ALL:
      if (!match_one(m, x, pos, &next)) goto backtrack;
      pos = next, pc++;
      continue;
    case R_BOL:
      if (pos == 0 || ((m->p->flags & F_M) && line_terminator(str_at(m->s, (uint32_t)pos - 1)))) { pc++; continue; }
      goto backtrack;
    case R_EOL:
      if ((uint32_t)pos == m->length || ((m->p->flags & F_M) && line_terminator(str_at(m->s, (uint32_t)pos)))) { pc++; continue; }
      goto backtrack;
    case R_WORDB: case R_NWORDB: {
      bool boundary = word_at(m, pos - 1) != word_at(m, pos);
      if (boundary != (x->op == R_WORDB)) goto backtrack;
      pc++;
      continue;
    }
    case R_BACKREF: {
      int32_t s0 = m->caps[x->a * 2], s1 = m->caps[x->a * 2 + 1];
      if (s0 < 0 || s1 < 0) { pc++; continue; }
      int32_t n = s1 - s0;
      if (x->back) {
        if (pos - n < 0) goto backtrack;
        int32_t from = pos - n;
        for (int32_t i = 0; i < n; i++) {
          uint32_t a = str_at(m->s, (uint32_t)(s0 + i)), b = str_at(m->s, (uint32_t)(from + i));
          if (a != b && (!(m->p->flags & F_I) || canonicalize(a, m->p->flags) != canonicalize(b, m->p->flags))) goto backtrack;
        }
        pos = from;
      } else {
        if ((uint32_t)(pos + n) > m->length) goto backtrack;
        for (int32_t i = 0; i < n; i++) {
          uint32_t a = str_at(m->s, (uint32_t)(s0 + i)), b = str_at(m->s, (uint32_t)(pos + i));
          if (a != b && (!(m->p->flags & F_I) || canonicalize(a, m->p->flags) != canonicalize(b, m->p->flags))) goto backtrack;
        }
        pos += n;
      }
      pc++;
      continue;
    }
    case R_SPLIT:
      if (!push(m, (track){ B_CHOICE, x->b, pos, 0, 0 })) return -1;
      pc = x->a;
      continue;
    case R_JMP: pc = x->a; continue;
    case R_SAVE: set_cap(m, x->a, pos); pc++; continue;
    case R_RESET:
      for (int32_t g = x->a; g <= x->b; g++) set_cap(m, g * 2, -1), set_cap(m, g * 2 + 1, -1);
      pc++;
      continue;
    case R_REG_ZERO: set_reg(m, x->a, 0); pc++; continue;
    case R_REG_POS: set_reg(m, x->a, pos); pc++; continue;
    case R_LOOP: {
      int32_t count = m->regs[x->a];
      if (count < x->b) { pc++; continue; }
      if (x->c >= 0 && count >= x->c) { pc = x->d; continue; }
      if (x->flag) {
        if (!push(m, (track){ B_CHOICE, x->d, pos, 0, 0 })) return -1;
        pc++;
      } else {
        if (!push(m, (track){ B_CHOICE, pc + 1, pos, 0, 0 })) return -1;
        pc = x->d;
      }
      continue;
    }
    case R_LOOP_END:
      if (pos == m->regs[x->b] && m->regs[x->a] >= x->c) goto backtrack;
      set_reg(m, x->a, m->regs[x->a] + 1);
      pc = x->d;
      continue;
    case R_SPAN: {
      const insn *atom = &code[pc + 1];
      if (narrow && !atom->back) {
        uint32_t p0 = (uint32_t)pos, p1 = p0, limit = m->length;
        if (x->b >= 0 && (uint32_t)x->b < limit - p0) limit = p0 + (uint32_t)x->b;
        switch (atom->op) {
        case R_CLASS: {
          const class_set *cs = &m->p->classes[atom->a];
          uint64_t a0 = cs->ascii[0], a1 = cs->ascii[1];
          while (p1 < limit) {
            uint8_t ch = nbuf[p1];
            if (ch < 128) {
              if (!(((ch < 64 ? a0 : a1) >> (ch & 63)) & 1)) break;
            } else {
              if (!class_has_slow(m->p, cs, ch)) break;
            }
            p1++;
          }
          break;
        }
        case R_ANY:
          while (p1 < limit && nbuf[p1] != 10 && nbuf[p1] != 13) p1++;
          break;
        case R_ANY_ALL:
          p1 = limit;
          break;
        case R_CHAR:
          if ((uint32_t)atom->a <= 0xFF) {
            uint8_t target = (uint8_t)atom->a;
            while (p1 < limit && nbuf[p1] == target) p1++;
          }
          break;
        case R_CHAR_I: {
          uint32_t target = (uint32_t)atom->a;
          uint32_t flags = m->p->flags;
          while (p1 < limit) {
            uint8_t ch = nbuf[p1];
            uint32_t cc = ch < 128 ? (ch >= 'a' && ch <= 'z' ? (uint32_t)(ch - 32) : (uint32_t)ch) : canonicalize(ch, flags);
            if (cc != target) break;
            p1++;
          }
          break;
        }
        default: break;
        }
        int32_t count = (int32_t)(p1 - p0);
        if (count < x->a) goto backtrack;
        pos = (int32_t)p1;
        int32_t min_pos = (int32_t)p0 + x->a;
        if (count > x->a && !push(m, (track){ B_SPAN, pc, pos, 0, min_pos })) return -1;
        pc += 2;
        continue;
      }
      int32_t count = 0, min_pos = pos;
      while (x->b < 0 || count < x->b) {
        if (!match_one(m, atom, pos, &next)) break;
        pos = next;
        if (++count == x->a) min_pos = pos;
      }
      if (count < x->a) goto backtrack;
      if (x->a == 0) min_pos = count ? min_pos : pos;
      if (count > x->a && !push(m, (track){ B_SPAN, pc, pos, 0, min_pos })) return -1;
      pc += 2;
      continue;
    }
    case R_LOOK: {
      uint32_t height = m->sp;
      int32_t ignored;
      int r = run(m, pc + 1, pos, height, &ignored);
      if (r < 0) return -1;
      if (x->flag) {  // negative
        if (r) {
          // Undo what the body did, then fail.
          while (m->sp > height) {
            track t = m->stack[--m->sp];
            if (t.kind == B_CAP) m->caps[t.idx] = t.old;
            else if (t.kind == B_REG) m->regs[t.idx] = t.old;
          }
          goto backtrack;
        }
        pc = x->a;
        continue;
      }
      if (!r) goto backtrack;
      // Positive: keep the captures, drop the body's choice points.
      uint32_t w = height;
      for (uint32_t i = height; i < m->sp; i++) if (m->stack[i].kind == B_CAP || m->stack[i].kind == B_REG) m->stack[w++] = m->stack[i];
      m->sp = w;
      pc = x->a;
      continue;
    }
    case R_LOOK_END: case R_MATCH:
      *end = pos;
      return 1;
    }
  backtrack:
    for (;;) {
      if (m->sp <= base) return 0;
      track t = m->stack[--m->sp];
      if (t.kind == B_CAP) { m->caps[t.idx] = t.old; continue; }
      if (t.kind == B_REG) { m->regs[t.idx] = t.old; continue; }
      if (t.kind == B_CHOICE) { pc = t.pc, pos = t.pos; break; }
      // B_SPAN: give back one character.
      const insn *span = &code[t.pc];
      const insn *atom = &code[t.pc + 1];
      int32_t back_pos;
      read_char(m, t.pos, !atom->back, &back_pos);
      pos = back_pos;
      if (span->back ? pos < t.old : pos > t.old) {
        if (!push(m, (track){ B_SPAN, t.pc, pos, 0, t.old })) return -1;
      }
      pc = t.pc + 2;
      break;
    }
  }
}

#if defined(__aarch64__) || defined(__arm64__)
static const uint8_t re_neon_bit[16] = { 1, 2, 4, 8, 16, 32, 64, 128, 0, 0, 0, 0, 0, 0, 0, 0 };
// ---- Arm64 RegExp JIT (narrow Latin-1 non-unicode strings, zero malloc).
// ABI: int fn(const uint8_t *buf [x0], uint32_t len [x1], uint32_t pos [x2], int32_t *caps [x3])
// Returns: 1 match, 0 no match, -1 backtrack stack overflow, -2 bail to C.
typedef struct {
  uint32_t *w;
  uint32_t n, cap;
  uint32_t *fix_at, *fix_tgt;
  uint8_t *fix_kind;  // 0: b, 1: b.cond/cbz/cbnz, 2: tbz/tbnz, 3: adr
  uint32_t nfix, fcap;
} re_emit;

static void re_put(re_emit *e, uint32_t word) {
  if (e->n == e->cap) { e->cap = e->cap ? e->cap * 2 : 256; e->w = realloc(e->w, e->cap * 4); }
  e->w[e->n++] = word;
}
static void re_fix(re_emit *e, uint32_t at, uint32_t tgt, uint8_t kind) {
  if (e->nfix == e->fcap) {
    e->fcap = e->fcap ? e->fcap * 2 : 64;
    e->fix_at = realloc(e->fix_at, e->fcap * 4);
    e->fix_tgt = realloc(e->fix_tgt, e->fcap * 4);
    e->fix_kind = realloc(e->fix_kind, e->fcap);
  }
  e->fix_at[e->nfix] = at, e->fix_tgt[e->nfix] = tgt, e->fix_kind[e->nfix++] = kind;
}
static void re_mov64(re_emit *e, int r, uint64_t v) {
  re_put(e, 0xD2800000u | ((uint32_t)(v & 0xFFFF) << 5) | (uint32_t)r);
  if ((v >> 16) & 0xFFFF) re_put(e, 0xF2A00000u | ((uint32_t)((v >> 16) & 0xFFFF) << 5) | (uint32_t)r);
  if ((v >> 32) & 0xFFFF) re_put(e, 0xF2C00000u | ((uint32_t)((v >> 32) & 0xFFFF) << 5) | (uint32_t)r);
  if ((v >> 48) & 0xFFFF) re_put(e, 0xF2E00000u | ((uint32_t)((v >> 48) & 0xFFFF) << 5) | (uint32_t)r);
}
static void re_mov32(re_emit *e, int r, uint32_t v) {
  re_put(e, 0x52800000u | ((v & 0xFFFF) << 5) | (uint32_t)r);
  if (v >> 16) re_put(e, 0x72A00000u | (((v >> 16) & 0xFFFF) << 5) | (uint32_t)r);
}
static void re_b(re_emit *e, uint32_t lbl) { re_fix(e, e->n, lbl, 0); re_put(e, 0x14000000u); }
static void re_bcond(re_emit *e, int cc, uint32_t lbl) { re_fix(e, e->n, lbl, 1); re_put(e, 0x54000000u | (uint32_t)cc); }
static void re_adr(re_emit *e, int r, uint32_t lbl) { re_fix(e, e->n, lbl, 3); re_put(e, 0x10000000u | (uint32_t)r); }
static void re_push(re_emit *e, uint32_t ovf_lbl) {
  re_put(e, 0xEB06009Fu);          // cmp x4, x6
  re_bcond(e, 2, ovf_lbl);         // b.hs ovf_lbl
  re_put(e, 0xA8812087u);          // stp x7, x8, [x4], #16
}
static void re_save_cap(re_emit *e, uint32_t idx, int new_reg, bool may_bt, uint32_t ovf_lbl) {
  if (idx > 4095) return;
  if (!may_bt) {
    re_put(e, 0xB9000060u | (idx << 10) | (uint32_t)new_reg); // str wnew, [x3, #idx*4]
    return;
  }
  re_put(e, 0xB9400067u | (idx << 10));          // ldr w7, [x3, #idx*4]
  re_put(e, 0x6B0000FFu | ((uint32_t)new_reg << 16)); // cmp w7, wnew
  uint32_t skip1 = e->n; re_put(e, 0x54000000u); // b.eq done
  re_put(e, 0xEB05009Fu);                        // cmp x4, x5
  uint32_t skip2 = e->n; re_put(e, 0x54000000u); // b.eq store_only
  re_mov32(e, 8, idx);
  re_put(e, 0xAA0880E8u);                        // orr x8, x7, x8, lsl #32
  re_put(e, 0xD2800027u);                        // mov x7, #1 (B_CAP tag)
  re_push(e, ovf_lbl);
  uint32_t store_at = e->n;
  e->w[skip2] |= ((store_at - skip2) & 0x7FFFFu) << 5;
  re_put(e, 0xB9000060u | (idx << 10) | (uint32_t)new_reg); // str wnew, [x3, #idx*4]
  uint32_t done_at = e->n;
  e->w[skip1] |= ((done_at - skip1) & 0x7FFFFu) << 5;
}

static bool re_span_is_possessive(const program *p, uint32_t i) {
  const insn *atom = &p->code[i + 1];
  uint32_t nxt = i + 2;
  while (nxt < p->count && p->code[nxt].op == R_SAVE) nxt++;
  if (nxt >= p->count) return false;
  const insn *nx = &p->code[nxt];
  if (nx->op == R_EOL && !(p->flags & F_M)) return true;
  if (nx->op == R_CHAR && nx->a >= 0 && nx->a < 256) {
    if (atom->op == R_CHAR && atom->a != nx->a) return true;
    if (atom->op == R_CLASS && !p->classes[atom->a].latin1[nx->a]) return true;
  } else if (nx->op == R_CLASS && atom->op == R_CLASS) {
    const uint8_t *t1 = p->classes[atom->a].latin1, *t2 = p->classes[nx->a].latin1;
    for (int k = 0; k < 256; k++) if (t1[k] && t2[k]) return false;
    return true;
  }
  return false;
}

static re_jit_fn re_jit_compile(program *p) {
  if (p->flags & (F_U | F_V)) return NULL;
  if (p->count == 0 || p->count > 256 || p->ncaps > 32) return NULL;
  uint8_t is_target[256] = { 0 };
  uint32_t nspans = 0;
  bool any_bt = false, has_back_jmp = false;
  for (uint32_t i = 0; i < p->count; i++) {
    const insn *x = &p->code[i];
    if (x->back) return NULL;
    switch (x->op) {
    case R_BOL: case R_EOL: case R_SAVE: case R_RESET: case R_MATCH:
    case R_ANY: case R_ANY_ALL: case R_CLASS:
      break;
    case R_SPLIT:
      any_bt = true;
      if (x->a >= 0 && (uint32_t)x->a < p->count) { is_target[x->a] = 1; if ((uint32_t)x->a <= i) has_back_jmp = true; }
      if (x->b >= 0 && (uint32_t)x->b < p->count) { is_target[x->b] = 1; if ((uint32_t)x->b <= i) has_back_jmp = true; }
      break;
    case R_JMP:
      if (x->a >= 0 && (uint32_t)x->a < p->count) { is_target[x->a] = 1; if ((uint32_t)x->a <= i) has_back_jmp = true; }
      break;
    case R_CHAR:
      if (x->a < 0 || x->a >= 256) return NULL;
      break;
    case R_CHAR_I:
      if (x->a < 0 || x->a >= 128) return NULL;
      break;
    case R_SPAN: {
      if (i + 1 >= p->count) return NULL;
      const insn *atom = &p->code[i + 1];
      if (atom->back) return NULL;
      if (atom->op != R_CLASS && atom->op != R_ANY && atom->op != R_ANY_ALL && atom->op != R_CHAR) return NULL;
      if (atom->op == R_CHAR && (atom->a < 0 || atom->a >= 256)) return NULL;
      if (!re_span_is_possessive(p, i)) { any_bt = true; nspans++; }
      i++;
      break;
    }
    default:
      return NULL;
    }
  }
  uint32_t L_BT = p->count, L_MATCH = p->count + 1, L_FAIL = p->count + 2, L_OVF = p->count + 3, L_BAIL = p->count + 4;
  uint32_t L_SPAN0 = p->count + 5;
  uint32_t nlbl = L_SPAN0 + nspans;
  uint32_t *lbl = calloc(nlbl, sizeof(uint32_t));
  uint32_t *span_pc = calloc(nspans + 1, sizeof(uint32_t));
  re_emit e = { 0 };
  if (any_bt) {
    re_put(&e, 0xD12003FFu); // sub sp, sp, #2048
    re_put(&e, 0x910003E4u); // mov x4, sp
    re_put(&e, 0xAA0403E5u); // mov x5, x4
    re_put(&e, 0x91200086u); // add x6, x4, #2048
  }
  uint32_t fail_lbl = any_bt ? L_BT : L_FAIL;
  bool may_bt = has_back_jmp;
  uint32_t si = 0;

  for (uint32_t i = 0; i < p->count; i++) {
    lbl[i] = e.n;
    const insn *x = &p->code[i];
    switch (x->op) {
    case R_BOL:
      if (!(p->flags & F_M)) {
        re_fix(&e, e.n, fail_lbl, 1); re_put(&e, 0x35000002u); // cbnz w2, fail
      } else {
        uint32_t ok1 = e.n; re_put(&e, 0x34000002u);       // cbz w2, ok
        re_put(&e, 0x51000447u);                           // sub w7, w2, #1
        re_put(&e, 0x38674807u);                           // ldrb w7, [x0, w7, uxtw]
        re_put(&e, 0x710028FFu);                           // cmp w7, #10
        uint32_t ok2 = e.n; re_put(&e, 0x54000000u);       // b.eq ok
        re_put(&e, 0x710034FFu);                           // cmp w7, #13
        re_bcond(&e, 1, fail_lbl);                         // b.ne fail
        uint32_t ok = e.n;
        e.w[ok1] |= ((ok - ok1) & 0x7FFFFu) << 5;
        e.w[ok2] |= ((ok - ok2) & 0x7FFFFu) << 5;
      }
      break;
    case R_EOL:
      if (!(p->flags & F_M)) {
        re_put(&e, 0x6B01005Fu);                           // cmp w2, w1
        re_bcond(&e, 1, fail_lbl);                         // b.ne fail
      } else {
        re_put(&e, 0x6B01005Fu);                           // cmp w2, w1
        uint32_t ok1 = e.n; re_put(&e, 0x54000000u);       // b.eq ok
        re_put(&e, 0x38624807u);                           // ldrb w7, [x0, w2, uxtw]
        re_put(&e, 0x710028FFu);                           // cmp w7, #10
        uint32_t ok2 = e.n; re_put(&e, 0x54000000u);       // b.eq ok
        re_put(&e, 0x710034FFu);                           // cmp w7, #13
        re_bcond(&e, 1, fail_lbl);                         // b.ne fail
        uint32_t ok = e.n;
        e.w[ok1] |= ((ok - ok1) & 0x7FFFFu) << 5;
        e.w[ok2] |= ((ok - ok2) & 0x7FFFFu) << 5;
      }
      break;
    case R_SAVE:
      re_save_cap(&e, (uint32_t)x->a, 2, may_bt, L_OVF);
      break;
    case R_RESET:
      re_put(&e, 0x1280000Cu); // mov w12, #-1
      for (int32_t g = x->a; g <= x->b; g++) {
        re_save_cap(&e, (uint32_t)(g * 2), 12, may_bt, L_OVF);
        re_save_cap(&e, (uint32_t)(g * 2 + 1), 12, may_bt, L_OVF);
      }
      break;
    case R_CHAR: {
      // Fuse consecutive R_CHAR literals (not jump targets) into one bounds check + 4B/2B/1B loads.
      uint32_t run = 1;
      while (i + run < p->count && run < 16 && !is_target[i + run] && p->code[i + run].op == R_CHAR) run++;
      if (run == 1) {
        re_put(&e, 0x6B01005Fu);                           // cmp w2, w1
        re_bcond(&e, 2, fail_lbl);                         // b.hs fail
        re_put(&e, 0x38624807u);                           // ldrb w7, [x0, w2, uxtw]
        re_put(&e, 0x710000FFu | ((uint32_t)x->a << 10));  // cmp w7, #a
        re_bcond(&e, 1, fail_lbl);                         // b.ne fail
        re_put(&e, 0x11000442u);                           // add w2, w2, #1
      } else {
        re_put(&e, 0x11000047u | (run << 10));             // add w7, w2, #run
        re_put(&e, 0x6B0100FFu);                           // cmp w7, w1
        re_bcond(&e, 8, fail_lbl);                         // b.hi fail
        re_put(&e, 0x8B22400Au);                           // add x10, x0, w2, uxtw
        uint32_t off = 0;
        while (off + 4 <= run) {
          uint32_t lit = (uint32_t)p->code[i + off].a | ((uint32_t)p->code[i + off + 1].a << 8) |
                         ((uint32_t)p->code[i + off + 2].a << 16) | ((uint32_t)p->code[i + off + 3].a << 24);
          re_put(&e, 0xB8400147u | (off << 12));           // ldur w7, [x10, #off]
          re_mov32(&e, 8, lit);
          re_put(&e, 0x6B0800FFu);                         // cmp w7, w8
          re_bcond(&e, 1, fail_lbl);                       // b.ne fail
          off += 4;
        }
        while (off < run) {
          re_put(&e, 0x39400147u | (off << 10));           // ldrb w7, [x10, #off]
          re_put(&e, 0x710000FFu | ((uint32_t)p->code[i + off].a << 10));
          re_bcond(&e, 1, fail_lbl);                       // b.ne fail
          off++;
        }
        re_put(&e, 0x11000042u | (run << 10));             // add w2, w2, #run
        i += run - 1;
      }
      break;
    }
    case R_CHAR_I:
      re_put(&e, 0x6B01005Fu);                             // cmp w2, w1
      re_bcond(&e, 2, fail_lbl);                           // b.hs fail
      re_put(&e, 0x38624807u);                             // ldrb w7, [x0, w2, uxtw]
      re_put(&e, 0x710200FFu);                             // cmp w7, #128
      re_bcond(&e, 2, L_BAIL);                             // b.hs L_BAIL
      re_put(&e, 0x510184E8u);                             // sub w8, w7, #'a'
      re_put(&e, 0x7100651Fu);                             // cmp w8, #25
      re_put(&e, 0x54000048u);                             // b.hi +2
      re_put(&e, 0x510080E7u);                             // sub w7, w7, #32
      re_put(&e, 0x710000FFu | ((uint32_t)x->a << 10));    // cmp w7, #a
      re_bcond(&e, 1, fail_lbl);                           // b.ne fail
      re_put(&e, 0x11000442u);                             // add w2, w2, #1
      break;
    case R_ANY:
      re_put(&e, 0x6B01005Fu);                             // cmp w2, w1
      re_bcond(&e, 2, fail_lbl);                           // b.hs fail
      re_put(&e, 0x38624807u);                             // ldrb w7, [x0, w2, uxtw]
      re_put(&e, 0x710028FFu);                             // cmp w7, #10
      re_bcond(&e, 0, fail_lbl);                           // b.eq fail
      re_put(&e, 0x710034FFu);                             // cmp w7, #13
      re_bcond(&e, 0, fail_lbl);                           // b.eq fail
      re_put(&e, 0x11000442u);                             // add w2, w2, #1
      break;
    case R_ANY_ALL:
      re_put(&e, 0x6B01005Fu);                             // cmp w2, w1
      re_bcond(&e, 2, fail_lbl);                           // b.hs fail
      re_put(&e, 0x11000442u);                             // add w2, w2, #1
      break;
    case R_CLASS: {
      const class_set *cs = &p->classes[x->a];
      re_put(&e, 0x6B01005Fu);                             // cmp w2, w1
      re_bcond(&e, 2, fail_lbl);                           // b.hs fail
      re_put(&e, 0x38624807u);                             // ldrb w7, [x0, w2, uxtw]
      if (cs->range_lo >= 0) {
        if (cs->range_lo > 0) re_put(&e, 0x510000E7u | ((uint32_t)cs->range_lo << 10)); // sub w7, w7, #lo
        re_put(&e, 0x710000FFu | ((uint32_t)(cs->range_hi - cs->range_lo) << 10));      // cmp w7, #(hi-lo)
        re_bcond(&e, 8, fail_lbl);                         // b.hi fail
      } else {
        re_mov64(&e, 9, (uint64_t)(uintptr_t)cs->latin1);
        re_put(&e, 0x38674927u);                           // ldrb w7, [x9, w7, uxtw]
        re_fix(&e, e.n, fail_lbl, 1); re_put(&e, 0x34000007u); // cbz w7, fail
      }
      re_put(&e, 0x11000442u);                             // add w2, w2, #1
      break;
    }
    case R_SPAN: {
      const insn *atom = &p->code[i + 1];
      bool possessive = re_span_is_possessive(p, i);
      uint32_t span_lbl = possessive ? 0 : L_SPAN0 + si;
      if (!possessive) { span_pc[si++] = i; may_bt = true; }
      re_put(&e, 0x2A0203ECu);                             // mov w12, w2
      if (x->b >= 0) {
        re_mov32(&e, 8, (uint32_t)x->b);
        re_put(&e, 0x0B020108u);                           // add w8, w8, w2
        re_put(&e, 0x6B01011Fu);                           // cmp w8, w1
        re_put(&e, 0x1A813108u);                           // csel w8, w8, w1, lo
      } else {
        re_put(&e, 0x2A0103E8u);                           // mov w8, w1
      }
      if (atom->op == R_CLASS) {
        const class_set *cs = &p->classes[atom->a];
        // Fast scalar probe: only pay NEON setup when the span actually advances past 1 byte and >= 16 bytes remain.
        if (cs->range_lo >= 0) {
          re_put(&e, 0x6B08005Fu);                         // cmp w2, w8
          uint32_t d0 = e.n; re_put(&e, 0x54000002u);      // b.hs done
          re_put(&e, 0x38624807u);                         // ldrb w7, [x0, w2, uxtw]
          if (cs->range_lo > 0) re_put(&e, 0x510000E7u | ((uint32_t)cs->range_lo << 10));
          re_put(&e, 0x710000FFu | ((uint32_t)(cs->range_hi - cs->range_lo) << 10));
          uint32_t d0b = e.n; re_put(&e, 0x54000008u);     // b.hi done
          re_put(&e, 0x11000442u);                         // add w2, w2, #1
          // Only enter NEON if >= 16 bytes remain AND next byte also matches.
          re_put(&e, 0x11004047u);                         // add w7, w2, #16
          re_put(&e, 0x6B0800FFu);                         // cmp w7, w8
          uint32_t to_sc0 = e.n; re_put(&e, 0x54000008u);  // b.hi scalar
          re_put(&e, 0x38624807u);                         // ldrb w7, [x0, w2, uxtw]
          if (cs->range_lo > 0) re_put(&e, 0x510000E7u | ((uint32_t)cs->range_lo << 10));
          re_put(&e, 0x710000FFu | ((uint32_t)(cs->range_hi - cs->range_lo) << 10));
          uint32_t d0c = e.n; re_put(&e, 0x54000008u);     // b.hi done
          re_put(&e, 0x11000442u);                         // add w2, w2, #1
          re_put(&e, 0x11004047u);                         // add w7, w2, #16
          re_put(&e, 0x6B0800FFu);                         // cmp w7, w8
          uint32_t to_sc0b = e.n; re_put(&e, 0x54000008u); // b.hi scalar
          re_mov64(&e, 9, (uint64_t)(uintptr_t)cs->neon_tbl);
          re_mov64(&e, 11, (uint64_t)(uintptr_t)re_neon_bit);
          re_put(&e, 0x3DC00124u);                         // ldr q4, [x9]
          re_put(&e, 0x3DC00165u);                         // ldr q5, [x11]
          re_put(&e, 0x4F00E5E6u);                         // movi v6.16b, #0x0f
          uint32_t vlp = e.n;
          re_put(&e, 0x8B22400Au);                         // add x10, x0, w2, uxtw
          re_put(&e, 0x3DC00140u);                         // ldr q0, [x10]
          re_put(&e, 0x4E261C01u);                         // and v1.16b, v0.16b, v6.16b
          re_put(&e, 0x6F0C0402u);                         // ushr v2.16b, v0.16b, #4
          re_put(&e, 0x4E010081u);                         // tbl v1.16b, {v4.16b}, v1.16b
          re_put(&e, 0x4E0200A2u);                         // tbl v2.16b, {v5.16b}, v2.16b
          re_put(&e, 0x4E221C21u);                         // and v1.16b, v1.16b, v2.16b
          re_put(&e, 0x4E209821u);                         // cmeq v1.16b, v1.16b, #0
          re_put(&e, 0x6E30A821u);                         // umaxv b1, v1.16b
          re_put(&e, 0x1E260027u);                         // fmov w7, s1
          uint32_t to_sc1 = e.n; re_put(&e, 0x35000007u);  // cbnz w7, scalar
          re_put(&e, 0x11004042u);                         // add w2, w2, #16
          re_put(&e, 0x11004047u);                         // add w7, w2, #16
          re_put(&e, 0x6B0800FFu);                         // cmp w7, w8
          re_put(&e, 0x54000009u | (((vlp - e.n) & 0x7FFFFu) << 5));
          uint32_t sc = e.n;
          e.w[to_sc0] |= ((sc - to_sc0) & 0x7FFFFu) << 5;
          e.w[to_sc0b] |= ((sc - to_sc0b) & 0x7FFFFu) << 5;
          e.w[to_sc1] |= ((sc - to_sc1) & 0x7FFFFu) << 5;
          uint32_t lp = e.n;
          re_put(&e, 0x6B08005Fu);                         // cmp w2, w8
          uint32_t d1 = e.n; re_put(&e, 0x54000002u);      // b.hs done
          re_put(&e, 0x38624807u);                         // ldrb w7, [x0, w2, uxtw]
          if (cs->range_lo > 0) re_put(&e, 0x510000E7u | ((uint32_t)cs->range_lo << 10));
          re_put(&e, 0x710000FFu | ((uint32_t)(cs->range_hi - cs->range_lo) << 10));
          uint32_t d2 = e.n; re_put(&e, 0x54000008u);      // b.hi done
          re_put(&e, 0x11000442u);                         // add w2, w2, #1
          re_put(&e, 0x14000000u | ((lp - e.n) & 0x3FFFFFFu));
          uint32_t dn = e.n;
          e.w[d0] |= ((dn - d0) & 0x7FFFFu) << 5;
          e.w[d0b] |= ((dn - d0b) & 0x7FFFFu) << 5;
          e.w[d0c] |= ((dn - d0c) & 0x7FFFFu) << 5;
          e.w[d1] |= ((dn - d1) & 0x7FFFFu) << 5;
          e.w[d2] |= ((dn - d2) & 0x7FFFFu) << 5;
        } else {
          re_mov64(&e, 9, (uint64_t)(uintptr_t)cs->latin1);
          // Probe 4 bytes in scalar before paying NEON setup (avoids NEON setup on short spans like "Host" or "\s+").
          uint32_t probe_end = 0;
          uint32_t pd[8]; uint32_t npd = 0;
          for (int k = 0; k < 4; k++) {
            re_put(&e, 0x6B08005Fu);                       // cmp w2, w8
            pd[npd++] = e.n; re_put(&e, 0x54000002u);      // b.hs done
            re_put(&e, 0x38624807u);                       // ldrb w7, [x0, w2, uxtw]
            re_put(&e, 0x38674927u);                       // ldrb w7, [x9, w7, uxtw]
            pd[npd++] = e.n; re_put(&e, 0x34000007u);      // cbz w7, done
            re_put(&e, 0x11000442u);                       // add w2, w2, #1
          }
          (void)probe_end;
          re_put(&e, 0x11004047u);                         // add w7, w2, #16
          re_put(&e, 0x6B0800FFu);                         // cmp w7, w8
          uint32_t to_sc0 = e.n; re_put(&e, 0x54000008u);  // b.hi scalar
          re_mov64(&e, 11, (uint64_t)(uintptr_t)cs->neon_tbl);
          re_put(&e, 0x3DC00164u);                         // ldr q4, [x11]
          re_mov64(&e, 11, (uint64_t)(uintptr_t)re_neon_bit);
          re_put(&e, 0x3DC00165u);                         // ldr q5, [x11]
          re_put(&e, 0x4F00E5E6u);                         // movi v6.16b, #0x0f
          uint32_t vlp = e.n;
          re_put(&e, 0x8B22400Au);                         // add x10, x0, w2, uxtw
          re_put(&e, 0x3DC00140u);                         // ldr q0, [x10]
          re_put(&e, 0x4E261C01u);                         // and v1.16b, v0.16b, v6.16b
          re_put(&e, 0x6F0C0402u);                         // ushr v2.16b, v0.16b, #4
          re_put(&e, 0x4E010081u);                         // tbl v1.16b, {v4.16b}, v1.16b
          re_put(&e, 0x4E0200A2u);                         // tbl v2.16b, {v5.16b}, v2.16b
          re_put(&e, 0x4E221C21u);                         // and v1.16b, v1.16b, v2.16b
          re_put(&e, 0x4E209821u);                         // cmeq v1.16b, v1.16b, #0
          re_put(&e, 0x6E30A821u);                         // umaxv b1, v1.16b
          re_put(&e, 0x1E260027u);                         // fmov w7, s1
          uint32_t to_sc1 = e.n; re_put(&e, 0x35000007u);  // cbnz w7, scalar
          re_put(&e, 0x11004042u);                         // add w2, w2, #16
          re_put(&e, 0x11004047u);                         // add w7, w2, #16
          re_put(&e, 0x6B0800FFu);                         // cmp w7, w8
          re_put(&e, 0x54000009u | (((vlp - e.n) & 0x7FFFFu) << 5));
          uint32_t sc = e.n;
          e.w[to_sc0] |= ((sc - to_sc0) & 0x7FFFFu) << 5;
          e.w[to_sc1] |= ((sc - to_sc1) & 0x7FFFFu) << 5;
          uint32_t lp = e.n;
          re_put(&e, 0x6B08005Fu);                         // cmp w2, w8
          uint32_t d1 = e.n; re_put(&e, 0x54000002u);      // b.hs done
          re_put(&e, 0x38624807u);                         // ldrb w7, [x0, w2, uxtw]
          re_put(&e, 0x38674927u);                         // ldrb w7, [x9, w7, uxtw]
          uint32_t d2 = e.n; re_put(&e, 0x34000007u);      // cbz w7, done
          re_put(&e, 0x11000442u);                         // add w2, w2, #1
          re_put(&e, 0x14000000u | ((lp - e.n) & 0x3FFFFFFu));
          uint32_t dn = e.n;
          for (uint32_t k = 0; k < npd; k++) e.w[pd[k]] |= ((dn - pd[k]) & 0x7FFFFu) << 5;
          e.w[d1] |= ((dn - d1) & 0x7FFFFu) << 5;
          e.w[d2] |= ((dn - d2) & 0x7FFFFu) << 5;
        }
      } else if (atom->op == R_ANY) {
        // NEON 16-byte scan for non-newline bytes.
        re_put(&e, 0x11004047u);                           // add w7, w2, #16
        re_put(&e, 0x6B0800FFu);                           // cmp w7, w8
        uint32_t to_sc0 = e.n; re_put(&e, 0x54000008u);    // b.hi scalar
        re_put(&e, 0x4F00E541u);                           // movi v1.16b, #10
        re_put(&e, 0x4F00E5A2u);                           // movi v2.16b, #13
        uint32_t vlp = e.n;
        re_put(&e, 0x8B22400Au);                           // add x10, x0, w2, uxtw
        re_put(&e, 0x3DC00140u);                           // ldr q0, [x10]
        re_put(&e, 0x6E218C03u);                           // cmeq v3.16b, v0.16b, v1.16b
        re_put(&e, 0x6E228C04u);                           // cmeq v4.16b, v0.16b, v2.16b
        re_put(&e, 0x4EA41C63u);                           // orr v3.16b, v3.16b, v4.16b
        re_put(&e, 0x6E30A863u);                           // umaxv b3, v3.16b
        re_put(&e, 0x1E260067u);                           // fmov w7, s3
        uint32_t to_sc1 = e.n; re_put(&e, 0x35000007u);    // cbnz w7, scalar
        re_put(&e, 0x11004042u);                           // add w2, w2, #16
        re_put(&e, 0x11004047u);                           // add w7, w2, #16
        re_put(&e, 0x6B0800FFu);                           // cmp w7, w8
        re_put(&e, 0x54000009u | (((vlp - e.n) & 0x7FFFFu) << 5)); // b.ls vlp
        uint32_t sc = e.n;
        e.w[to_sc0] |= ((sc - to_sc0) & 0x7FFFFu) << 5;
        e.w[to_sc1] |= ((sc - to_sc1) & 0x7FFFFu) << 5;
        uint32_t lp = e.n;
        re_put(&e, 0x6B08005Fu);                           // cmp w2, w8
        uint32_t d1 = e.n; re_put(&e, 0x54000002u);        // b.hs done
        re_put(&e, 0x38624807u);                           // ldrb w7, [x0, w2, uxtw]
        re_put(&e, 0x710028FFu);                           // cmp w7, #10
        uint32_t d2 = e.n; re_put(&e, 0x54000000u);        // b.eq done
        re_put(&e, 0x710034FFu);                           // cmp w7, #13
        uint32_t d3 = e.n; re_put(&e, 0x54000000u);        // b.eq done
        re_put(&e, 0x11000442u);                           // add w2, w2, #1
        re_put(&e, 0x14000000u | ((lp - e.n) & 0x3FFFFFFu));
        uint32_t dn = e.n;
        e.w[d1] |= ((dn - d1) & 0x7FFFFu) << 5;
        e.w[d2] |= ((dn - d2) & 0x7FFFFu) << 5;
        e.w[d3] |= ((dn - d3) & 0x7FFFFu) << 5;
      } else if (atom->op == R_ANY_ALL) {
        re_put(&e, 0x2A0803E2u);                           // mov w2, w8
      } else {
        uint32_t lp = e.n;
        re_put(&e, 0x6B08005Fu);                           // cmp w2, w8
        uint32_t d1 = e.n; re_put(&e, 0x54000002u);        // b.hs done
        re_put(&e, 0x38624807u);                           // ldrb w7, [x0, w2, uxtw]
        re_put(&e, 0x710000FFu | ((uint32_t)atom->a << 10));
        uint32_t d2 = e.n; re_put(&e, 0x54000001u);        // b.ne done
        re_put(&e, 0x11000442u);                           // add w2, w2, #1
        re_put(&e, 0x14000000u | ((lp - e.n) & 0x3FFFFFFu));
        uint32_t dn = e.n;
        e.w[d1] |= ((dn - d1) & 0x7FFFFu) << 5;
        e.w[d2] |= ((dn - d2) & 0x7FFFFu) << 5;
      }
      if (x->a > 0) {
        re_mov32(&e, 7, (uint32_t)x->a);
        re_put(&e, 0x0B07018Cu);                           // add w12, w12, w7
      }
      re_put(&e, 0x6B0C005Fu);                             // cmp w2, w12
      re_bcond(&e, 3, fail_lbl);                           // b.lo fail
      if (!possessive) {
        uint32_t nopush = e.n; re_put(&e, 0x54000000u);    // b.eq skip_push
        re_adr(&e, 7, span_lbl);
        re_put(&e, 0xAA0C8048u);                           // orr x8, x2, x12, lsl #32
        re_push(&e, L_OVF);
        uint32_t after = e.n;
        e.w[nopush] |= ((after - nopush) & 0x7FFFFu) << 5;
      }
      i++;
      break;
    }
    case R_SPLIT:
      may_bt = true;
      re_adr(&e, 7, (uint32_t)x->b);
      re_put(&e, 0x2A0203E8u);                             // mov w8, w2
      re_push(&e, L_OVF);
      if ((uint32_t)x->a != i + 1) re_b(&e, (uint32_t)x->a);
      break;
    case R_JMP:
      re_b(&e, (uint32_t)x->a);
      break;
    case R_MATCH:
      re_b(&e, L_MATCH);
      break;
    }
  }
  for (uint32_t k = 0; k < nspans; k++) {
    lbl[L_SPAN0 + k] = e.n;
    re_put(&e, 0x51000442u);                               // sub w2, w2, #1
    re_put(&e, 0xD360FD0Cu);                               // lsr x12, x8, #32
    re_put(&e, 0x6B0C005Fu);                               // cmp w2, w12
    uint32_t np = e.n; re_put(&e, 0x54000009u);            // b.ls skip_push
    re_adr(&e, 7, L_SPAN0 + k);
    re_put(&e, 0xAA0C8048u);                               // orr x8, x2, x12, lsl #32
    re_push(&e, L_OVF);
    uint32_t go = e.n;
    e.w[np] |= ((go - np) & 0x7FFFFu) << 5;
    re_b(&e, span_pc[k] + 2);
  }
  if (any_bt) {
    lbl[L_BT] = e.n;
    re_put(&e, 0xEB05009Fu);                               // cmp x4, x5
    re_bcond(&e, 0, L_FAIL);                               // b.eq L_FAIL
    re_put(&e, 0xD1004084u);                               // sub x4, x4, #16
    re_put(&e, 0xA9402087u);                               // ldp x7, x8, [x4]
    re_put(&e, 0x37000067u);                               // tbnz w7, #0, +3 (L_undo_cap)
    re_put(&e, 0x2A0803E2u);                               // mov w2, w8
    re_put(&e, 0xD61F00E0u);                               // br x7
    re_put(&e, 0xD360FD09u);                               // lsr x9, x8, #32
    re_put(&e, 0xB8297868u);                               // str w8, [x3, x9, lsl #2]
    re_b(&e, L_BT);
  }

  lbl[L_MATCH] = e.n;
  if (any_bt) re_put(&e, 0x912003FFu);
  re_put(&e, 0x52800020u); re_put(&e, 0xD65F03C0u);
  lbl[L_FAIL] = e.n;
  if (any_bt) re_put(&e, 0x912003FFu);
  re_put(&e, 0x52800000u); re_put(&e, 0xD65F03C0u);
  lbl[L_OVF] = e.n;
  if (any_bt) re_put(&e, 0x912003FFu);
  re_put(&e, 0x12800000u); re_put(&e, 0xD65F03C0u);
  lbl[L_BAIL] = e.n;
  if (any_bt) re_put(&e, 0x912003FFu);
  re_put(&e, 0x12800020u); re_put(&e, 0xD65F03C0u);

  bool ok = true;
  for (uint32_t f = 0; f < e.nfix; f++) {
    int32_t d = (int32_t)lbl[e.fix_tgt[f]] - (int32_t)e.fix_at[f];
    uint32_t at = e.fix_at[f];
    if (e.fix_kind[f] == 0) e.w[at] |= (uint32_t)d & 0x3FFFFFFu;
    else if (e.fix_kind[f] == 1) { if (d < -(1 << 18) || d >= (1 << 18)) ok = false; else e.w[at] |= ((uint32_t)d & 0x7FFFFu) << 5; }
    else if (e.fix_kind[f] == 2) { if (d < -(1 << 13) || d >= (1 << 13)) ok = false; else e.w[at] |= ((uint32_t)d & 0x3FFFu) << 5; }
    else { int32_t boff = d * 4; e.w[at] |= (((uint32_t)boff & 3u) << 29) | ((((uint32_t)boff >> 2) & 0x7FFFFu) << 5); }
  }
  re_jit_fn fn = ok ? (re_jit_fn)jit_place(e.w, e.n) : NULL;
  if (fn && !any_bt) p->jit_no_bt = true;
  free(e.w), free(e.fix_at), free(e.fix_tgt), free(e.fix_kind), free(lbl), free(span_pc);
  return fn;
}
#else
static re_jit_fn re_jit_compile(program *p) { (void)p; return NULL; }
#endif

// Matches at `start` (or searches from it unless sticky). Fills caps (2 * ncaps); returns 1, 0 or -1.
static int match(const program *p, const string *s, uint32_t start, bool sticky, int32_t *caps) {
  bool anchored = !sticky && !(p->flags & F_M) && p->count > 1 && p->code[1].op == R_BOL;
  if (anchored && start > 0) return 0;
  if (p->jit && !(s->h.bits & STR_WIDE) && !(p->flags & (F_U | F_V))) {
    const uint8_t *buf = s->u.narrow;
    uint32_t len = s->length;
    for (uint32_t at = start; at <= len; at++) {
      if (!sticky && p->first_char >= 0) {
        if (p->first_char > 0xFF || at >= len) return 0;
        const uint8_t *hit = memchr(buf + at, p->first_char, len - at);
        if (!hit) return 0;
        at = (uint32_t)(hit - buf);
      }
      for (uint32_t i = 0; i < p->ncaps * 2; i++) caps[i] = -1;
      int r = p->jit(buf, len, at, caps);
      if (r == 1) return 1;
      if (r == -1) return -1;
      if (r == -2) goto fallback_c;
      if (sticky || anchored) return 0;
    }
    return 0;
  }
fallback_c:;
  matcher m;
  m.p = p, m.s = s, m.length = s->length, m.unicode = p->flags & (F_U | F_V), m.caps = caps;
  m.stack = m.inline_stack, m.sp = 0, m.cap = 64, m.overflow = false;
  int32_t inline_regs[16];
  if (p->nregs < 16) {
    memset(inline_regs, 0, (p->nregs + 1) * sizeof(int32_t));
    m.regs = inline_regs;
  } else {
    m.regs = calloc(p->nregs + 1, sizeof(int32_t));
  }
  int result = 0;
  for (uint32_t at = start; at <= s->length; at++) {
    if (!sticky && p->first_char >= 0) {
      if (!(s->h.bits & STR_WIDE)) {
        if (p->first_char > 0xFF) break;
        if (at >= s->length) break;
        const uint8_t *hit = memchr(s->u.narrow + at, p->first_char, s->length - at);
        if (!hit) break;
        at = (uint32_t)(hit - s->u.narrow);
      } else {
        while (at < s->length && str_at(s, at) != (uint32_t)p->first_char) at++;
        if (at >= s->length) break;
      }
    }
    for (uint32_t i = 0; i < p->ncaps * 2; i++) caps[i] = -1;
    m.sp = 0;
    int32_t end;
    int r = run(&m, 0, (int32_t)at, 0, &end);
    if (r) { result = r; break; }
    if (sticky || anchored) break;
    // In Unicode mode a search does not start inside a surrogate pair.
    if (m.unicode && at < s->length && str_at(s, at) >= 0xD800 && str_at(s, at) <= 0xDBFF && at + 1 < s->length &&
        str_at(s, at + 1) >= 0xDC00 && str_at(s, at + 1) <= 0xDFFF)
      at++;
  }
  if (m.regs != inline_regs) free(m.regs);
  if (m.stack != m.inline_stack) free(m.stack);
  return result;
}

// ---- Creation.
static value regexp_alloc(runtime *rt, object *proto) {
  regexp_object *r = (regexp_object *)obj_alloc(rt, CL_REGEXP, proto, sizeof(regexp_object));
  r->source = r->flags = r->names = V_UNDEFINED;
  obj_define(rt, &r->o, ATOM(rt, lastIndex), make_int(0), P_WRITABLE);
  return cell_value(r);
}

static value regexp_initialize(runtime *rt, value obj, value pattern, value flags) {
  value p = pattern == V_UNDEFINED ? ATOM(rt, empty) : to_string(rt, pattern);
  if (p == V_EXCEPTION) return p;
  value f = flags == V_UNDEFINED ? ATOM(rt, empty) : to_string(rt, flags);
  if (f == V_EXCEPTION) return f;
  uint32_t bits;
  if (!parse_flags(rt, f, &bits)) return V_EXCEPTION;
  value names;
  program *prog = compile(rt, p, bits, &names);
  if (!prog) return V_EXCEPTION;
  regexp_object *r = (regexp_object *)as_object(obj);
  program_free(r->prog);
  r->prog = prog, r->source = p, r->flags = f, r->names = names;
  if (!obj_set(rt, obj, ATOM(rt, lastIndex), make_int(0), true)) return V_EXCEPTION;
  return obj;
}

value regexp_create(runtime *rt, value pattern, value flags) {
  value obj = regexp_alloc(rt, intrinsic(rt, I_RegExpPrototype));
  return regexp_initialize(rt, obj, pattern, flags);
}

static bool is_regexp_value(runtime *rt, value v, bool *ok) {
  *ok = true;
  if (!is_object(v)) return false;
  value m = obj_get(rt, v, rt->symbols[S_match]);
  if (m == V_EXCEPTION) { *ok = false; return false; }
  if (m != V_UNDEFINED) return to_boolean(m);
  return has_class(v, CL_REGEXP);
}

NATIVE(regexp_ctor) {
  value pattern = ARG(0), flags = ARG(1);
  bool ok;
  bool pattern_is_regexp = is_regexp_value(rt, pattern, &ok);
  if (!ok) return V_EXCEPTION;
  value nt = new_target;
  if (nt == V_UNDEFINED) {
    nt = fn;
    if (pattern_is_regexp && flags == V_UNDEFINED) {
      value c = obj_get(rt, pattern, ATOM(rt, constructor));
      if (c == V_EXCEPTION) return c;
      if (c == nt) return pattern;
    }
  }
  value p, f;
  if (has_class(pattern, CL_REGEXP)) {
    regexp_object *r = (regexp_object *)as_object(pattern);
    p = r->source;
    f = flags == V_UNDEFINED ? r->flags : flags;
  } else if (pattern_is_regexp) {
    if ((p = obj_get(rt, pattern, ATOM(rt, source))) == V_EXCEPTION) return p;
    f = flags;
    if (f == V_UNDEFINED && (f = obj_get(rt, pattern, ATOM(rt, flags))) == V_EXCEPTION) return f;
  } else {
    p = pattern, f = flags;
  }
  object *proto = proto_from_ctor(rt, nt, I_RegExpPrototype);
  if (!proto) return V_EXCEPTION;
  value obj = regexp_alloc(rt, proto);
  return regexp_initialize(rt, obj, p, f);
}

NATIVE(regexp_compile) {
  if (!has_class(this_value, CL_REGEXP)) return throw_error(rt, E_TYPE, "RegExp.prototype.compile called on an incompatible receiver");
  value p = ARG(0), f = ARG(1);
  if (has_class(p, CL_REGEXP)) {
    if (f != V_UNDEFINED) return throw_error(rt, E_TYPE, "Cannot supply flags when constructing one RegExp from another");
    regexp_object *r = (regexp_object *)as_object(p);
    p = r->source, f = r->flags;
  }
  return regexp_initialize(rt, this_value, p, f);
}

// ---- exec.
static inline bool regexp_fast_last_index(runtime *rt, object *ro) {
  shape *sh = ro->shape;
  return sh && !sh->dictionary && sh->count == 1 && sh->parent == rt->empty_shapes[0] &&
         sh->added == ATOM(rt, lastIndex) && !(sh->added_flags & P_ACCESSOR);
}

static bool get_last_index(runtime *rt, value re, double *out) {
  object *ro = as_object(re);
  if (regexp_fast_last_index(rt, ro) && is_int(ro->slots[0])) {
    *out = as_int(ro->slots[0]);
    return true;
  }
  value v = obj_get(rt, re, ATOM(rt, lastIndex));
  if (v == V_EXCEPTION) return false;
  if (is_int(v)) { *out = as_int(v); return true; }
  double d;
  if (!to_number(rt, v, &d)) return false;  // ToLength
  d = d != d ? 0 : trunc(d);
  *out = d < 0 ? 0 : d > 9007199254740991.0 ? 9007199254740991.0 : d;
  return true;
}

static bool set_last_index(runtime *rt, value re, double v) {
  object *ro = as_object(re);
  if (regexp_fast_last_index(rt, ro) && (ro->shape->added_flags & P_WRITABLE) && v >= 0 && v <= INT32_MAX) {
    ro->slots[0] = make_int((int32_t)v);
    return true;
  }
  return obj_set(rt, re, ATOM(rt, lastIndex), make_number(v), true) || !rt->has_exception;
}

// The built-in exec: a result array or null.
static value builtin_exec(runtime *rt, value re, value s) {
  regexp_object *r = (regexp_object *)as_object(re);
  double last;
  if (!get_last_index(rt, re, &last)) return V_EXCEPTION;
  program *p = r->prog;
  uint32_t flags = p->flags;
  bool global = flags & F_G, sticky = flags & F_Y;
  if (!global && !sticky) last = 0;
  string *str = as_string(s);
  if (last > str->length) {
    if ((global || sticky) && !set_last_index(rt, re, 0)) return V_EXCEPTION;
    return V_NULL;
  }
  int32_t inline_caps[32];
  int32_t *caps = p->ncaps <= 16 ? inline_caps : malloc(p->ncaps * 2 * sizeof(int32_t));
  int found = match(p, str, (uint32_t)last, sticky, caps);
  if (found < 0) { if (caps != inline_caps) free(caps); return throw_error(rt, E_RANGE, "Maximum call stack size exceeded."); }
  if (!found) {
    if (caps != inline_caps) free(caps);
    if ((global || sticky) && !set_last_index(rt, re, 0)) return V_EXCEPTION;
    return V_NULL;
  }
  uint32_t ncaps = p->ncaps;
  if ((global || sticky) && !set_last_index(rt, re, caps[1])) { if (caps != inline_caps) free(caps); return V_EXCEPTION; }
  value groups = V_UNDEFINED, index_groups = V_UNDEFINED;
  value a = regexp_result_new(rt, ncaps, caps[0], s, V_UNDEFINED);
  object *ao = as_object(a);
  for (uint32_t i = 0; i < ncaps; i++) {
    int32_t s0 = caps[i * 2], s1 = caps[i * 2 + 1];
    ao->elements[i] = s0 < 0 || s1 < 0 ? V_UNDEFINED : str_slice(rt, s, (uint32_t)s0, (uint32_t)s1);
  }
  if (r->names != V_UNDEFINED) {
    groups = obj_new_proto(rt, NULL);
    if (flags & F_D) index_groups = obj_new_proto(rt, NULL);
    object *names = as_object(r->names);
    for (uint32_t i = 1; i < ncaps; i++) {
      value name = names->elements[i];
      if (name == V_UNDEFINED) continue;
      obj_define(rt, as_object(groups), key_from_string(rt, name), ao->elements[i], P_DEFAULT);
    }
    ao->slots[2] = groups;
  }
  if (flags & F_D) {
    value indices = array_new(rt, 0);
    for (uint32_t i = 0; i < ncaps; i++) {
      int32_t s0 = caps[i * 2], s1 = caps[i * 2 + 1];
      value pair = V_UNDEFINED;
      if (s0 >= 0 && s1 >= 0) pair = array_from(rt, (value[]){ make_int(s0), make_int(s1) }, 2);
      array_push(rt, as_object(indices), pair);
      if (index_groups != V_UNDEFINED && i > 0) {
        value name = as_object(r->names)->elements[i];
        if (name != V_UNDEFINED) obj_define(rt, as_object(index_groups), key_from_string(rt, name), pair, P_DEFAULT);
      }
    }
    obj_define(rt, as_object(indices), ATOM(rt, groups), index_groups, P_DEFAULT);
    obj_define(rt, ao, ATOM(rt, indices), indices, P_DEFAULT);
  }
  if (caps != inline_caps) free(caps);
  return a;
}

static value regexp_exec_native(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target);

// RegExpExec: a user exec if there is one.
static value regexp_exec(runtime *rt, value re, value s) {
  value exec = obj_get(rt, re, ATOM(rt, exec));
  if (exec == V_EXCEPTION) return exec;
  if (is_callable(exec) && !(has_class(re, CL_REGEXP) && is_object(exec) && as_object(exec)->class_id == CL_NATIVE &&
                             ((native *)as_object(exec))->call == regexp_exec_native)) {
    value r = call(rt, exec, re, 1, &s);
    if (r == V_EXCEPTION) return r;
    if (r != V_NULL && !is_object(r)) return throw_error(rt, E_TYPE, "The result of RegExp exec must be an object or null");
    return r;
  }
  if (!has_class(re, CL_REGEXP)) return throw_error(rt, E_TYPE, "RegExp exec called on an incompatible receiver");
  return builtin_exec(rt, re, s);
}

NATIVE(regexp_exec_native) {
  if (!has_class(this_value, CL_REGEXP)) return throw_error(rt, E_TYPE, "RegExp.prototype.exec called on an incompatible receiver");
  value arg0 = ARG(0);
  value s = is_string(arg0) ? arg0 : to_string(rt, arg0);
  if (s == V_EXCEPTION) return s;
  return builtin_exec(rt, this_value, s);
}

static inline bool regexp_has_builtin_exec(runtime *rt, value re) {
  if (!has_class(re, CL_REGEXP)) return false;
  object *ro = as_object(re);
  if (!regexp_fast_last_index(rt, ro)) return false;
  object *proto = intrinsic(rt, I_RegExpPrototype);
  if (ro->proto != proto || proto->shape->dictionary) return false;
  static shape *cached_shape;
  static int32_t cached_slot = -1;
  if (proto->shape != cached_shape) {
    cached_slot = shape_find(proto->shape, ATOM(rt, exec));
    cached_shape = proto->shape;
  }
  if (cached_slot < 0 || (proto->shape->entries[cached_slot].flags & P_ACCESSOR)) return false;
  value ex = proto->slots[cached_slot];
  return is_object(ex) && as_object(ex)->class_id == CL_NATIVE && ((native *)as_object(ex))->call == regexp_exec_native;
}

NATIVE(regexp_test) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype.test requires that |this| be an Object");
  value arg0 = ARG(0);
  value s = is_string(arg0) ? arg0 : to_string(rt, arg0);
  if (s == V_EXCEPTION) return s;
  bool fast_exec = regexp_has_builtin_exec(rt, this_value);
  if (!fast_exec) {
    value exec = obj_get(rt, this_value, ATOM(rt, exec));
    if (exec == V_EXCEPTION) return exec;
    fast_exec = has_class(this_value, CL_REGEXP) && is_object(exec) && as_object(exec)->class_id == CL_NATIVE &&
                ((native *)as_object(exec))->call == regexp_exec_native;
    if (!fast_exec) {
      if (is_callable(exec)) {
        value r = call(rt, exec, this_value, 1, &s);
        if (r == V_EXCEPTION) return r;
        if (r != V_NULL && !is_object(r)) return throw_error(rt, E_TYPE, "The result of RegExp exec must be an object or null");
        return make_bool(r != V_NULL);
      }
      if (!has_class(this_value, CL_REGEXP)) return throw_error(rt, E_TYPE, "RegExp exec called on an incompatible receiver");
      fast_exec = true;
    }
  }
  if (fast_exec) {
    regexp_object *r = (regexp_object *)as_object(this_value);
    program *p = r->prog;
    uint32_t flags = p->flags;
    bool global = flags & F_G, sticky = flags & F_Y;
    string *str = as_string(s);
    if (!global && !sticky && p->jit && p->anchored && !(str->h.bits & STR_WIDE)) {
      int32_t inline_caps[64];
      if (!p->jit_no_bt) for (uint32_t i = 0; i < p->ncaps * 2; i++) inline_caps[i] = -1;
      int res = p->jit(str->u.narrow, str->length, 0, inline_caps);
      if (res == 1) return V_TRUE;
      if (res == 0) return V_FALSE;
      if (res == -1) return throw_error(rt, E_RANGE, "Maximum call stack size exceeded.");
    }
    double last;
    if (!get_last_index(rt, this_value, &last)) return V_EXCEPTION;
    if (!global && !sticky) last = 0;
    if (last > str->length) {
      if ((global || sticky) && !set_last_index(rt, this_value, 0)) return V_EXCEPTION;
      return V_FALSE;
    }
    int32_t inline_caps[32];
    int32_t *caps = p->ncaps <= 16 ? inline_caps : malloc(p->ncaps * 2 * sizeof(int32_t));
    int found = match(p, str, (uint32_t)last, sticky, caps);
    int32_t end_pos = found > 0 ? caps[1] : 0;
    if (caps != inline_caps) free(caps);
    if (found < 0) return throw_error(rt, E_RANGE, "Maximum call stack size exceeded.");
    if (!found) {
      if ((global || sticky) && !set_last_index(rt, this_value, 0)) return V_EXCEPTION;
      return V_FALSE;
    }
    if ((global || sticky) && !set_last_index(rt, this_value, end_pos)) return V_EXCEPTION;
    return V_TRUE;
  }
  return V_FALSE;
}

// ---- Accessors.
enum { RF_HAS_INDICES, RF_GLOBAL, RF_IGNORE_CASE, RF_MULTILINE, RF_DOT_ALL, RF_UNICODE, RF_UNICODE_SETS, RF_STICKY };
NATIVE(regexp_flag) {
  if (!has_class(this_value, CL_REGEXP)) {
    if (this_value == rt->intrinsics[I_RegExpPrototype]) return V_UNDEFINED;
    return throw_error(rt, E_TYPE, "RegExp flag getter called on an incompatible receiver");
  }
  return make_bool(((regexp_object *)as_object(this_value))->prog->flags & (1u << MAGIC));
}

NATIVE(regexp_flags) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype.flags getter called on a non-object");
  static const char *const names[] = { "hasIndices", "global", "ignoreCase", "multiline", "dotAll", "unicode", "unicodeSets", "sticky" };
  static const char letters[] = "dgimsuvy";
  char out[9];
  int n = 0;
  for (int i = 0; i < 8; i++) {
    value v = obj_get(rt, this_value, name_key(rt, names[i]));
    if (v == V_EXCEPTION) return v;
    if (to_boolean(v)) out[n++] = letters[i];
  }
  return str_from_latin1(rt, out, (size_t)n);
}

NATIVE(regexp_source) {
  if (!has_class(this_value, CL_REGEXP)) {
    if (this_value == rt->intrinsics[I_RegExpPrototype]) return str_from_ascii(rt, "(?:)");
    return throw_error(rt, E_TYPE, "RegExp.prototype.source getter called on an incompatible receiver");
  }
  string *s = as_string(((regexp_object *)as_object(this_value))->source);
  if (!s->length) return str_from_ascii(rt, "(?:)");
  builder b;
  sb_init(&b);
  bool in_class = false;
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (c == '\\' && i + 1 < s->length) { sb_char(&b, c); sb_char(&b, str_at(s, ++i)); continue; }
    if (c == '[') in_class = true;
    else if (c == ']') in_class = false;
    if (c == '/' && !in_class) { sb_ascii(&b, "\\/"); continue; }
    if (c == '\n') { sb_ascii(&b, "\\n"); continue; }
    if (c == '\r') { sb_ascii(&b, "\\r"); continue; }
    if (c == 0x2028) { sb_ascii(&b, "\\u2028"); continue; }
    if (c == 0x2029) { sb_ascii(&b, "\\u2029"); continue; }
    sb_char(&b, c);
  }
  return sb_finish(rt, &b);
}

NATIVE(regexp_to_string) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype.toString called on a non-object");
  value src = obj_get(rt, this_value, name_key(rt, "source"));
  if (src == V_EXCEPTION || (src = to_string(rt, src)) == V_EXCEPTION) return V_EXCEPTION;
  value flags = obj_get(rt, this_value, name_key(rt, "flags"));
  if (flags == V_EXCEPTION || (flags = to_string(rt, flags)) == V_EXCEPTION) return V_EXCEPTION;
  builder b;
  sb_init(&b);
  sb_char(&b, '/');
  sb_string(&b, as_string(src));
  sb_char(&b, '/');
  sb_string(&b, as_string(flags));
  return sb_finish(rt, &b);
}

// ---- The symbol methods.
static double advance(const string *s, double index, bool unicode) {
  if (!unicode || index + 1 >= s->length) return index + 1;
  uint16_t c = str_at(s, (uint32_t)index);
  if (c >= 0xD800 && c <= 0xDBFF) {
    uint16_t d = str_at(s, (uint32_t)index + 1);
    if (d >= 0xDC00 && d <= 0xDFFF) return index + 2;
  }
  return index + 1;
}

static bool flag_of(runtime *rt, value re, char letter, bool *out) {
  value f = obj_get(rt, re, name_key(rt, "flags"));
  if (f == V_EXCEPTION || (f = to_string(rt, f)) == V_EXCEPTION) return false;
  string *s = as_string(f);
  *out = false;
  for (uint32_t i = 0; i < s->length; i++) if (str_at(s, i) == (uint16_t)letter) *out = true;
  return true;
}

NATIVE(regexp_match) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype[Symbol.match] called on a non-object");
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  bool global, unicode, v_flag;
  if (!flag_of(rt, this_value, 'g', &global)) return V_EXCEPTION;
  if (!global) return regexp_exec(rt, this_value, s);
  if (!flag_of(rt, this_value, 'u', &unicode) || !flag_of(rt, this_value, 'v', &v_flag)) return V_EXCEPTION;
  if (!set_last_index(rt, this_value, 0)) return V_EXCEPTION;
  value list = array_new(rt, 0);
  for (;;) {
    value r = regexp_exec(rt, this_value, s);
    if (r == V_EXCEPTION) return r;
    if (r == V_NULL) return as_object(list)->length ? list : V_NULL;
    value m = obj_get(rt, r, index_key(0));
    if (m == V_EXCEPTION || (m = to_string(rt, m)) == V_EXCEPTION) return V_EXCEPTION;
    array_push(rt, as_object(list), m);
    if (!as_string(m)->length) {
      double last;
      if (!get_last_index(rt, this_value, &last)) return V_EXCEPTION;
      if (!set_last_index(rt, this_value, advance(as_string(s), last, unicode || v_flag))) return V_EXCEPTION;
    }
  }
}

NATIVE(regexp_search) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype[Symbol.search] called on a non-object");
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  value previous = obj_get(rt, this_value, ATOM(rt, lastIndex));
  if (previous == V_EXCEPTION) return previous;
  if (!same_value(previous, make_int(0)) && !obj_set(rt, this_value, ATOM(rt, lastIndex), make_int(0), true)) return V_EXCEPTION;
  value r = regexp_exec(rt, this_value, s);
  if (r == V_EXCEPTION) return r;
  value current = obj_get(rt, this_value, ATOM(rt, lastIndex));
  if (current == V_EXCEPTION) return current;
  if (!same_value(current, previous) && !obj_set(rt, this_value, ATOM(rt, lastIndex), previous, true)) return V_EXCEPTION;
  if (r == V_NULL) return make_int(-1);
  return obj_get(rt, r, name_key(rt, "index"));
}

extern value get_substitution(runtime *rt, value matched, value s, double position, value *captures, uint32_t count,
                              value groups, value replacement);

NATIVE(regexp_replace) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype[Symbol.replace] called on a non-object");
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  value replacement = ARG(1);
  bool functional = is_callable(replacement);
  if (!functional && (replacement = to_string(rt, replacement)) == V_EXCEPTION) return V_EXCEPTION;
  bool global, unicode = false, v_flag = false;
  if (!flag_of(rt, this_value, 'g', &global)) return V_EXCEPTION;
  if (global) {
    if (!flag_of(rt, this_value, 'u', &unicode) || !flag_of(rt, this_value, 'v', &v_flag)) return V_EXCEPTION;
    if (!set_last_index(rt, this_value, 0)) return V_EXCEPTION;
  }
  value results = array_new(rt, 0);
  for (;;) {
    value r = regexp_exec(rt, this_value, s);
    if (r == V_EXCEPTION) return r;
    if (r == V_NULL) break;
    array_push(rt, as_object(results), r);
    if (!global) break;
    value m = obj_get(rt, r, index_key(0));
    if (m == V_EXCEPTION || (m = to_string(rt, m)) == V_EXCEPTION) return V_EXCEPTION;
    if (!as_string(m)->length) {
      double last;
      if (!get_last_index(rt, this_value, &last)) return V_EXCEPTION;
      if (!set_last_index(rt, this_value, advance(as_string(s), last, unicode || v_flag))) return V_EXCEPTION;
    }
  }
  builder b;
  sb_init(&b);
  double next = 0;
  string *str = as_string(s);
  object *list = as_object(results);
  for (uint32_t i = 0; i < list->length; i++) {
    value r = list->elements[i];
    bool ok;
    double n = length_of(rt, r, &ok);
    if (!ok) goto failed;
    double ncaps = fmax(n - 1, 0);
    value matched = obj_get(rt, r, index_key(0));
    if (matched == V_EXCEPTION || (matched = to_string(rt, matched)) == V_EXCEPTION) goto failed;
    value pv = obj_get(rt, r, name_key(rt, "index"));
    double position;
    if (pv == V_EXCEPTION || !to_integer(rt, pv, &position)) goto failed;
    position = fmax(fmin(position, str->length), 0);
    value caps = array_new(rt, 0);
    for (double k = 1; k <= ncaps; k++) {
      value c = obj_get(rt, r, index_key((uint32_t)k));
      if (c == V_EXCEPTION) goto failed;
      if (c != V_UNDEFINED && (c = to_string(rt, c)) == V_EXCEPTION) goto failed;
      array_push(rt, as_object(caps), c);
    }
    value groups = obj_get(rt, r, name_key(rt, "groups"));
    if (groups == V_EXCEPTION) goto failed;
    value piece;
    object *co = as_object(caps);
    if (functional) {
      uint32_t argc2 = co->length + 3 + (groups != V_UNDEFINED);
      value *args = malloc(argc2 * sizeof(value));
      args[0] = matched;
      for (uint32_t k = 0; k < co->length; k++) args[k + 1] = co->elements[k];
      args[co->length + 1] = make_number(position);
      args[co->length + 2] = s;
      if (groups != V_UNDEFINED) args[co->length + 3] = groups;
      root_range range;
      gc_push_roots(rt, &range, args, argc2);
      piece = call(rt, replacement, V_UNDEFINED, (int)argc2, args);
      gc_pop_roots(rt, &range);
      free(args);
      if (piece == V_EXCEPTION || (piece = to_string(rt, piece)) == V_EXCEPTION) goto failed;
    } else {
      if (groups != V_UNDEFINED && (groups = to_object(rt, groups)) == V_EXCEPTION) goto failed;
      piece = get_substitution(rt, matched, s, position, co->elements, co->length, groups, replacement);
      if (piece == V_EXCEPTION) goto failed;
    }
    if (position >= next) {
      sb_slice(&b, str, (uint32_t)next, (uint32_t)position);
      sb_string(&b, as_string(piece));
      next = position + as_string(matched)->length;
    }
  }
  if (next < str->length) sb_slice(&b, str, (uint32_t)next, str->length);
  return sb_finish(rt, &b);
failed:
  sb_free(&b);
  return V_EXCEPTION;
}

NATIVE(regexp_split) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype[Symbol.split] called on a non-object");
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  value c = species_constructor(rt, this_value, rt->intrinsics[I_RegExpPrototype] == V_UNDEFINED ? V_UNDEFINED : obj_get(rt, rt->intrinsics[I_RegExpPrototype], ATOM(rt, constructor)));
  if (c == V_EXCEPTION) return c;
  value flags = obj_get(rt, this_value, name_key(rt, "flags"));
  if (flags == V_EXCEPTION || (flags = to_string(rt, flags)) == V_EXCEPTION) return V_EXCEPTION;
  string *fs = as_string(flags);
  bool unicode = false, sticky = false;
  for (uint32_t i = 0; i < fs->length; i++) {
    if (str_at(fs, i) == 'u' || str_at(fs, i) == 'v') unicode = true;
    if (str_at(fs, i) == 'y') sticky = true;
  }
  value new_flags = sticky ? flags : str_concat(rt, flags, str_from_ascii(rt, "y"));
  value args[2] = { this_value, new_flags };
  value splitter = construct(rt, c, 2, args, c);
  if (splitter == V_EXCEPTION) return splitter;
  value out = array_new(rt, 0);
  uint32_t limit = UINT32_MAX;
  if (ARG(1) != V_UNDEFINED && !to_uint32(rt, ARG(1), &limit)) return V_EXCEPTION;
  if (limit == 0) return out;
  string *str = as_string(s);
  if (!str->length) {
    value z = regexp_exec(rt, splitter, s);
    if (z == V_EXCEPTION) return z;
    if (z == V_NULL) array_push(rt, as_object(out), s);
    return out;
  }
  double p = 0, q = 0;
  while (q < str->length) {
    if (!set_last_index(rt, splitter, q)) return V_EXCEPTION;
    value z = regexp_exec(rt, splitter, s);
    if (z == V_EXCEPTION) return z;
    if (z == V_NULL) { q = advance(str, q, unicode); continue; }
    double e;
    if (!get_last_index(rt, splitter, &e)) return V_EXCEPTION;
    e = fmin(e, str->length);
    if (e == p) { q = advance(str, q, unicode); continue; }
    array_push(rt, as_object(out), str_slice(rt, s, (uint32_t)p, (uint32_t)q));
    if (as_object(out)->length == limit) return out;
    p = e;
    bool ok;
    double n = length_of(rt, z, &ok);
    if (!ok) return V_EXCEPTION;
    for (double i = 1; i < n; i++) {
      value cap = obj_get(rt, z, index_key((uint32_t)i));
      if (cap == V_EXCEPTION) return cap;
      array_push(rt, as_object(out), cap);
      if (as_object(out)->length == limit) return out;
    }
    q = p;
  }
  array_push(rt, as_object(out), str_slice(rt, s, (uint32_t)p, str->length));
  return out;
}

// matchAll: an iterator over [regexp, string]; extra holds the flags (bit 0 global, bit 1 unicode).
NATIVE(regexp_match_all) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "RegExp.prototype[Symbol.matchAll] called on a non-object");
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  value c = species_constructor(rt, this_value, obj_get(rt, rt->intrinsics[I_RegExpPrototype], ATOM(rt, constructor)));
  if (c == V_EXCEPTION) return c;
  value flags = obj_get(rt, this_value, name_key(rt, "flags"));
  if (flags == V_EXCEPTION || (flags = to_string(rt, flags)) == V_EXCEPTION) return V_EXCEPTION;
  value args[2] = { this_value, flags };
  value matcher_re = construct(rt, c, 2, args, c);
  if (matcher_re == V_EXCEPTION) return matcher_re;
  double last;
  if (!get_last_index(rt, this_value, &last) || !set_last_index(rt, matcher_re, last)) return V_EXCEPTION;
  string *fs = as_string(flags);
  int bits = 0;
  for (uint32_t i = 0; i < fs->length; i++) {
    if (str_at(fs, i) == 'g') bits |= 1;
    if (str_at(fs, i) == 'u' || str_at(fs, i) == 'v') bits |= 2;
  }
  value it = iter_new(rt, I_RegExpStringIteratorPrototype, matcher_re, bits);
  ((iter_object *)as_object(it))->extra = s;
  return it;
}

NATIVE(regexp_string_iterator_next) {
  if (!has_class(this_value, CL_ITERATOR)) return throw_error(rt, E_TYPE, "RegExp String Iterator next called on an incompatible receiver");
  iter_object *it = (iter_object *)as_object(this_value);
  if (it->done) return iterator_result(rt, V_UNDEFINED, true);
  value r = regexp_exec(rt, it->target, it->extra);
  if (r == V_EXCEPTION) return r;
  if (r == V_NULL) { it->done = true; return iterator_result(rt, V_UNDEFINED, true); }
  if (!(it->kind & 1)) { it->done = true; return iterator_result(rt, r, false); }
  value m = obj_get(rt, r, index_key(0));
  if (m == V_EXCEPTION || (m = to_string(rt, m)) == V_EXCEPTION) return V_EXCEPTION;
  if (!as_string(m)->length) {
    double last;
    if (!get_last_index(rt, it->target, &last)) return V_EXCEPTION;
    if (!set_last_index(rt, it->target, advance(as_string(it->extra), last, it->kind & 2))) return V_EXCEPTION;
  }
  return iterator_result(rt, r, false);
}

NATIVE(regexp_escape) {
  if (!is_string(ARG(0))) return throw_error(rt, E_TYPE, "RegExp.escape requires a string");
  string *s = as_string(ARG(0));
  builder b;
  sb_init(&b);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (i == 0 && ((c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z'))) {
      char hex[8];
      snprintf(hex, sizeof hex, "\\x%02x", c);
      sb_ascii(&b, hex);
      continue;
    }
    if (strchr("^$\\.*+?()[]{}|/", c) && c) { sb_char(&b, '\\'); sb_char(&b, c); continue; }
    if (strchr(",-=<>#&!%:;@~'`\"", c) && c) {
      char hex[8];
      snprintf(hex, sizeof hex, "\\x%02x", c);
      sb_ascii(&b, hex);
      continue;
    }
    switch (c) {
    case '\t': sb_ascii(&b, "\\t"); continue;
    case '\n': sb_ascii(&b, "\\n"); continue;
    case 11: sb_ascii(&b, "\\v"); continue;
    case '\f': sb_ascii(&b, "\\f"); continue;
    case '\r': sb_ascii(&b, "\\r"); continue;
    }
    if (c == ' ' || unicode_is_space(c)) {
      char hex[10];
      snprintf(hex, sizeof hex, c <= 0xFF ? "\\x%02x" : "\\u%04x", c);
      sb_ascii(&b, hex);
      continue;
    }
    sb_char(&b, c);
  }
  return sb_finish(rt, &b);
}

NATIVE(species_getter) { return this_value; }

void init_regexp(runtime *rt) {
  class_trace[CL_REGEXP] = trace_regexp;
  class_finalize[CL_REGEXP] = finalize_regexp;
  value ctor = define_class(rt, "RegExp", regexp_ctor, 2, I_RegExpPrototype, 0);
  object *c = as_object(ctor), *p = intrinsic(rt, I_RegExpPrototype);
  define_getter(rt, c, rt->symbols[S_species], species_getter, 0);
  define_native(rt, c, "escape", regexp_escape, 1, 0);
  define_native(rt, p, "exec", regexp_exec_native, 1, 0);
  define_native(rt, p, "test", regexp_test, 1, 0);
  define_native(rt, p, "toString", regexp_to_string, 0, 0);
  define_native(rt, p, "compile", regexp_compile, 2, 0);
  static const char *const flag_names[] = { "hasIndices", "global", "ignoreCase", "multiline", "dotAll", "unicode", "unicodeSets", "sticky" };
  for (int i = 0; i <= RF_STICKY; i++) define_getter(rt, p, name_key(rt, flag_names[i]), regexp_flag, i);
  define_getter(rt, p, name_key(rt, "flags"), regexp_flags, 0);
  define_getter(rt, p, name_key(rt, "source"), regexp_source, 0);
  static const struct { int symbol; native_fn fn; const char *name; int length; } methods[] = {
    { S_match, regexp_match, "[Symbol.match]", 1 }, { S_matchAll, regexp_match_all, "[Symbol.matchAll]", 1 },
    { S_replace, regexp_replace, "[Symbol.replace]", 2 }, { S_search, regexp_search, "[Symbol.search]", 1 },
    { S_split, regexp_split, "[Symbol.split]", 2 },
  };
  for (size_t i = 0; i < sizeof methods / sizeof *methods; i++) {
    value f = native_new(rt, methods[i].fn, methods[i].name, methods[i].length, 0);
    obj_define(rt, p, rt->symbols[methods[i].symbol], f, P_WRITABLE | P_CONFIGURABLE);
  }
  object *ip = intrinsic(rt, I_RegExpStringIteratorPrototype);
  define_native(rt, ip, "next", regexp_string_iterator_next, 0, 0);
  define_tag(rt, ip, "RegExp String Iterator");
}
