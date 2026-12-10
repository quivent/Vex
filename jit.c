// The baseline JIT: each bytecode instruction becomes a cell of machine code,
// the cells are laid end to end with their branches patched, the page is made executable, the instruction cache is
// cleared, and the code is entered directly.
//
// A cell either does its instruction itself (the common ones: locals, constants, the stack, integer arithmetic and
// comparison, jumps, returns, a field read through its inline cache) with a guard that falls to a slow stub out of
// line, or calls interp_step, which runs exactly that one instruction in the interpreter. After a step the cell goes
// on to the next cell, or, when the step moved the pc elsewhere (a jump, a caught exception), through the table that
// maps every pc to its cell. A step that returns, throws out or suspends leaves the code with its value. Frames are
// the interpreter's own, so the two hand a frame back and forth at any instruction: a function is compiled at its
// second call, and a hot loop moves from the interpreter into its compiled code at the backward jump.
//
// VEX_JIT=0 turns it off; VEX_JIT=all compiles every eligible function at its first call (for proving that
// the corpus answers the same bytes with it on and off). arm64 here; on other machines everything is interpreted.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "engine.h"

static int jit_mode = -1;  // 0 off, 1 on, 2 all

static int mode(void) {
  if (jit_mode < 0) {
    const char *e = getenv("VEX_JIT");
    jit_mode = e && !strcmp(e, "0") ? 0 : e && !strcmp(e, "all") ? 2 : 1;
  }
  return jit_mode;
}

#if defined(__aarch64__) || defined(__arm64__)
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

typedef struct jit_code {
  void *entry;           // value entry(runtime *rt, frame *f, void *target)
  uint64_t *table;       // pc → address of its cell; 0 between instructions
  uint32_t length;
  // For a direct call from compiled code: 0 none (the call goes through C), 1 this as given, 2 sloppy this
  // (undefined and null become the global object); and the frame's sizes.
  uint32_t direct, arg_slots, local_count, need;
  void *start;              // the first cell
  void *direct_entry;       // entry for a direct call: frame, sp and locals in x19, x21 and x22
  struct call_link *links;  // one per CALL: the function it last entered directly
  uint32_t link_count;
  cell **held;              // what the code compares against as immediates: marked with the code
  uint32_t held_n;
} jit_code;

// A call site's link to the function it last entered, as JavaScriptCore's CallLinkInfo: a hit is one compare. The
// collector clears a link whose function died (jit_sweep), so a reused address never matches.
// What the call needs of the callee is copied into the link, so a hit reads it at one remove.
typedef struct call_link {
  function *fn;
  jit_code *callee;
  value undefined_this;     // this for a call whose this is undefined
  void *entry;              // the callee's direct entry
  uint32_t direct, need, local_count;
} call_link;

static const uint8_t operand_bytes[] = {
#define X(name, n) n,
  OPCODES(X)
#undef X
};

// ---- Executable memory: chunks mapped once, written while this thread may not execute them, then made executable.
static uint8_t *chunk;
static size_t chunk_size, chunk_used;

static void *place(const uint32_t *words, size_t count) {
  size_t bytes = count * 4, need = (bytes + 15) & ~(size_t)15;
  if (!chunk || chunk_used + need > chunk_size) {
    size_t size = need > (4u << 20) ? (need + 0xFFFF) & ~(size_t)0xFFFF : (4u << 20);
#if defined(__APPLE__)
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (m == MAP_FAILED) return NULL;
    chunk = m, chunk_size = size, chunk_used = 0;
  }
  uint8_t *at = chunk + chunk_used;
#if defined(__APPLE__)
  pthread_jit_write_protect_np(0);
  memcpy(at, words, bytes);
  pthread_jit_write_protect_np(1);
  sys_icache_invalidate(at, bytes);
#else
  mprotect(chunk, chunk_size, PROT_READ | PROT_WRITE);
  memcpy(at, words, bytes);
  mprotect(chunk, chunk_size, PROT_READ | PROT_EXEC);
  __builtin___clear_cache((char *)at, (char *)at + bytes);
#endif
  chunk_used += need;
  return at;
}

void *jit_place(const uint32_t *words, size_t count) {
  return place(words, count);
}

// ---- The arm64 words.
enum { X0 = 0, X1, X2, X3, X4, X5, X9 = 9, X10, X11, X12, X13, X14, X16 = 16, X17, FRAME = 19, RT, SP_, LOCALS, TABLE, CONSTS, TAG,
       X29 = 29, X30, XZR = 31, SP = 31 };
enum { EQ = 0, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE };

typedef struct { uint32_t at; int kind; uint32_t target; } fixup;  // kind: 0 to a cell (target pc), 1 exit, 2 slow stub
enum { TO_CELL, TO_EXIT, TO_SLOW };

typedef struct {
  uint32_t *w;
  size_t n, cap;
  fixup *fix;
  size_t fix_n, fix_cap;
  uint32_t *cell;        // pc → word index of its cell
  uint32_t exit;         // word index of the exit
  bool failed;
  uint64_t table;        // the pc → cell table's address, a constant of the code
  const value *consts;   // the code's constants: never rewritten after compiling, and the collector moves nothing
  uint32_t need;         // local_count + stack_size: the frame's extent on the value stack
  // 64-bit constants loaded from a pool after the code, one PC-relative ldr each, instead of three or four
  // instructions building them: the word index of each ldr, and its value.
  bool pool;
  uint32_t *lit_at;
  uint64_t *lit;
  size_t lit_n, lit_cap;
} emitter;

// Compiled code keeps its frame in registers; rt->current and rt->stack_top are written only on the way into C, as
// JavaScriptCore records its top call frame when leaving JS. Every C call from compiled code is preceded by this.
static void sync_rt(emitter *e);

static void put(emitter *e, uint32_t word) {
  if (e->n == e->cap) {
    e->cap = e->cap ? e->cap * 2 : 1024;
    e->w = realloc(e->w, e->cap * 4);
    if (!e->w) abort();
  }
  e->w[e->n++] = word;
}

static void branch(emitter *e, uint32_t word, int kind, uint32_t target) {
  if (e->fix_n == e->fix_cap) {
    e->fix_cap = e->fix_cap ? e->fix_cap * 2 : 256;
    e->fix = realloc(e->fix, e->fix_cap * sizeof *e->fix);
    if (!e->fix) abort();
  }
  e->fix[e->fix_n++] = (fixup){ (uint32_t)e->n, kind, target };
  put(e, word);
}

#define B 0x14000000u
#define BCOND(c) (0x54000000u | (c))
static void b_to(emitter *e, int kind, uint32_t target) { branch(e, B, kind, target); }
static void bc_to(emitter *e, int cond, int kind, uint32_t target) { branch(e, BCOND(cond), kind, target); }

static void mov64(emitter *e, int d, uint64_t v) {
  int parts = 1;
  for (int hw = 1; hw < 4; hw++) parts += ((v >> (16 * hw)) & 0xFFFF) != 0;
  if (e->pool && parts >= 3) {
    if (e->lit_n == e->lit_cap) {
      e->lit_cap = e->lit_cap ? 2 * e->lit_cap : 64;
      if (!(e->lit_at = realloc(e->lit_at, e->lit_cap * sizeof *e->lit_at)) || !(e->lit = realloc(e->lit, e->lit_cap * sizeof *e->lit))) abort();
    }
    e->lit_at[e->lit_n] = (uint32_t)e->n, e->lit[e->lit_n++] = v;
    put(e, 0x58000000u | (uint32_t)d);           // ldr xd, <literal>: its offset written with the pool
    return;
  }
  put(e, 0xD2800000u | ((uint32_t)(v & 0xFFFF) << 5) | d);
  for (int hw = 1; hw < 4; hw++)
    if ((v >> (16 * hw)) & 0xFFFF) put(e, 0xF2800000u | (uint32_t)hw << 21 | ((uint32_t)((v >> (16 * hw)) & 0xFFFF) << 5) | d);
}
static void mov32(emitter *e, int d, uint32_t v) {
  put(e, 0x52800000u | ((v & 0xFFFF) << 5) | d);
  if (v >> 16) put(e, 0x72A00000u | ((v >> 16) << 5) | d);
}
static void ldr_x(emitter *e, int t, int n, uint32_t off) { put(e, 0xF9400000u | (off / 8) << 10 | n << 5 | t); }
static void str_x(emitter *e, int t, int n, uint32_t off) { put(e, 0xF9000000u | (off / 8) << 10 | n << 5 | t); }
// Two adjacent 8-byte fields in one store when they are adjacent; otherwise two.
static void str_pair(emitter *e, int a, uint32_t off_a, int b, uint32_t off_b, int n) {
  if (off_b == off_a + 8 && off_a % 8 == 0 && off_a / 8 < 64) put(e, 0xA9000000u | (off_a / 8) << 15 | (uint32_t)b << 10 | (uint32_t)n << 5 | (uint32_t)a);
  else str_x(e, a, n, off_a), str_x(e, b, n, off_b);
}
static void ldr_w(emitter *e, int t, int n, uint32_t off) { put(e, 0xB9400000u | (off / 4) << 10 | n << 5 | t); }
static void str_w(emitter *e, int t, int n, uint32_t off) { put(e, 0xB9000000u | (off / 4) << 10 | n << 5 | t); }
static void pop(emitter *e, int t) { put(e, 0xF8400C00u | ((uint32_t)-8 & 0x1FF) << 12 | SP_ << 5 | t); }  // ldr t,[sp_,#-8]!
static void add_i(emitter *e, int d, int n, uint32_t imm) { put(e, 0x91000000u | imm << 10 | n << 5 | d); }
static void sub_i(emitter *e, int d, int n, uint32_t imm) { put(e, 0xD1000000u | imm << 10 | n << 5 | d); }
static void add_x(emitter *e, int d, int n, int m) { put(e, 0x8B000000u | m << 16 | n << 5 | d); }
static void and_x(emitter *e, int d, int n, int m) { put(e, 0x8A000000u | m << 16 | n << 5 | d); }
static void orr_x(emitter *e, int d, int n, int m) { put(e, 0xAA000000u | m << 16 | n << 5 | d); }
static void mov_x(emitter *e, int d, int m) { put(e, 0xAA0003E0u | m << 16 | d); }
static void cmp_x(emitter *e, int n, int m) { put(e, 0xEB00001Fu | m << 16 | n << 5); }
static void cmp_xi(emitter *e, int n, uint32_t imm) { put(e, 0xF100001Fu | imm << 10 | n << 5); }
static void cmp_w(emitter *e, int n, int m) { put(e, 0x6B00001Fu | m << 16 | n << 5); }
static void cinc(emitter *e, int d, int n, int cond) { put(e, 0x9A800400u | n << 16 | (uint32_t)(cond ^ 1) << 12 | n << 5 | d); }
static void blr(emitter *e, int n) { put(e, 0xD63F0000u | n << 5); }
static void br(emitter *e, int n) { put(e, 0xD61F0000u | n << 5); }
static void ldrb(emitter *e, int t, int n, uint32_t off) { put(e, 0x39400000u | off << 10 | n << 5 | t); }
static void ldrh(emitter *e, int t, int n, uint32_t off) { put(e, 0x79400000u | (off / 2) << 10 | n << 5 | t); }
static void add_lsl3(emitter *e, int d, int n, int m) { put(e, 0x8B000C00u | m << 16 | n << 5 | d); }  // d = n + m*8
static void str_post8(emitter *e, int t, int n) { put(e, 0xF8008400u | n << 5 | t); }               // str t,[n],#8
#define DIRECT_HANDLERS 8
// A directly called function's frame and its try handlers, on the machine stack.
#define DIRECT_SAVE (((sizeof(frame) + DIRECT_HANDLERS * sizeof(handler)) + 15) & ~(size_t)15)  // the caller's stack_top
#define DIRECT_FRAME (DIRECT_SAVE + 32)  // and the caller's x21, x22
_Static_assert((DIRECT_SAVE + 16) % 8 == 0 && (DIRECT_SAVE + 16) / 8 < 64, "the saved registers within an ldp's reach");
static void ldr_index(emitter *e, int t, int n, int m) { put(e, 0xF8607800u | m << 16 | n << 5 | t); }  // ldr t,[n,m,lsl #3]

// ---- One instruction through the interpreter at pc P: the frame's sp and pc stored, interp_step called, and any
// value but V_STEP leaves the code. After it the frame's sp is back in its register and its pc in x9.
static void call_step(emitter *e, uint32_t P) {
  str_x(e, SP_, FRAME, offsetof(frame, sp));
  mov32(e, X9, P);
  str_w(e, X9, FRAME, offsetof(frame, pc));
  mov_x(e, X0, RT);
  mov_x(e, X1, FRAME);
  mov64(e, X16, (uint64_t)(uintptr_t)interp_step);
  sync_rt(e);
  blr(e, X16);
  cmp_xi(e, X0, (uint32_t)V_STEP);
  bc_to(e, NE, TO_EXIT, 0);
  ldr_x(e, SP_, FRAME, offsetof(frame, sp));
  ldr_w(e, X9, FRAME, offsetof(frame, pc));
}

static void sync_rt(emitter *e) {
  str_x(e, FRAME, RT, offsetof(runtime, current));
  mov32(e, X17, e->need);
  add_lsl3(e, X17, LOCALS, X17);
  str_x(e, X17, RT, offsetof(runtime, stack_top));
}

static void dispatch(emitter *e) { mov64(e, X16, e->table); ldr_index(e, X10, X16, X9); br(e, X10); }

// A step in line: on to the next cell, which follows, or through the table when the step moved the pc.
static void emit_step(emitter *e, uint32_t P, uint32_t N) {
  call_step(e, P);
  mov32(e, X10, N);
  cmp_w(e, X9, X10);
  uint32_t skip = (uint32_t)e->n;
  put(e, BCOND(EQ));
  dispatch(e);
  e->w[skip] |= ((uint32_t)(e->n - skip) & 0x7FFFF) << 5;  // past the dispatch, whatever its length
}

// Local branches, patched once their target is emitted.
static uint32_t here_bcond(emitter *e, int cond) { put(e, BCOND(cond)); return (uint32_t)e->n - 1; }
static uint32_t here_b(emitter *e) { put(e, B); return (uint32_t)e->n - 1; }
static void land(emitter *e, uint32_t at) {
  uint32_t d = (uint32_t)e->n - at;
  if ((e->w[at] & 0xFC000000u) == B) e->w[at] = B | (d & 0x3FFFFFF);
  else e->w[at] |= (d & 0x7FFFF) << 5;
}

// ---- The stack while compiling: entries above the frame's sp that are not yet written to it. An entry is a value
// in a register, a local's value, an immediate value or a constant. They are written out before a step, at a jump
// target and in a slow stub; within straight-line code values stay in registers. x0 to x15 hold values; x16 and
// x17 are scratch.
enum { VK_REG, VK_LOCAL, VK_IMM, VK_CONST };
typedef struct { uint8_t kind, reg; uint32_t index; uint64_t imm; } ventry;

// A slow stub: the stack as it stood before the instruction (written out, then the instruction is stepped) and as
// it stands after it in the fast path (its registers reloaded when the step goes on to the next cell).
typedef struct {
  ventry *pre, *post;
  uint32_t pre_n, post_n, pc, next, at;
  uint8_t fp_op, ra, rb, rr, has_k;
  uint32_t k;
} slow;

typedef struct {
  emitter e;
  ventry *v;
  uint32_t vn, used;
  slow *slows;
  size_t slow_n, slow_cap;
  call_link *links;
  uint32_t link_n;
  cell **held;              // shapes and objects written into the code as immediates
  uint32_t held_n, held_cap;
} cstate;

// The code compares against c: the collector keeps c alive while the code lives (jit_mark), so its address is
// never reused for another shape or object.
static void hold(cstate *s, void *c) {
  if (s->held_n == s->held_cap) {
    s->held_cap = s->held_cap ? 2 * s->held_cap : 8;
    if (!(s->held = realloc(s->held, s->held_cap * sizeof *s->held))) abort();
  }
  s->held[s->held_n++] = c;
}

// rr = [base + 8 * slot]
static void ldr_slot(emitter *e, int rr, int base, uint32_t slot) {
  if (slot < 4096) ldr_x(e, rr, base, 8 * slot);
  else mov32(e, X16, slot), ldr_index(e, rr, base, X16);
}

static int ralloc(cstate *s) {
  for (int r = 0; r < 16; r++) if (!(s->used & 1u << r)) { s->used |= 1u << r; return r; }
  abort();  // never: an instruction starts with at least five free
}
static int rfree_count(cstate *s) { return 16 - __builtin_popcount(s->used); }

static void load_entry(emitter *e, const ventry *x, int t) {
  switch (x->kind) {
  case VK_REG: if (x->reg != t) mov_x(e, t, x->reg); break;
  case VK_LOCAL: ldr_x(e, t, LOCALS, x->index * 8); break;
  case VK_CONST: mov64(e, t, e->consts[x->index]); break;  // as an immediate
  default: mov64(e, t, x->imm); break;
  }
}

// The entries written to [sp + 8j], and sp past them. Only stores, loads and moves: the flags stay.
static void write_out(emitter *e, const ventry *v, uint32_t n) {
  for (uint32_t j = 0; j < n; j++) {
    if (v[j].kind == VK_REG) str_x(e, v[j].reg, SP_, 8 * j);
    else { load_entry(e, &v[j], X16); str_x(e, X16, SP_, 8 * j); }
  }
  if (n) add_i(e, SP_, SP_, 8 * n);
}

static void vflush(cstate *s) {
  write_out(&s->e, s->v, s->vn);
  s->vn = 0, s->used = 0;
}

static void vdead(cstate *s) { s->vn = 0, s->used = 0; }

static void vpush(cstate *s, ventry x) { s->v[s->vn++] = x; }
static void push_reg(cstate *s, int r) { vpush(s, (ventry){ VK_REG, (uint8_t)r, 0, 0 }); }
static void push_imm(cstate *s, uint64_t imm) { vpush(s, (ventry){ VK_IMM, 0, 0, imm }); }
static void vpop(cstate *s) {
  ventry x = s->v[--s->vn];
  if (x.kind == VK_REG) s->used &= ~(1u << x.reg);
}

// At least k entries: the rest come back from the frame's stack into registers.
static void pull(cstate *s, uint32_t k) {
  while (s->vn < k) {
    int r = ralloc(s);
    pop(&s->e, r);
    memmove(s->v + 1, s->v, s->vn * sizeof *s->v);
    s->v[0] = (ventry){ VK_REG, (uint8_t)r, 0, 0 };
    s->vn++;
  }
}

static int to_reg(cstate *s, uint32_t j) {
  if (s->v[j].kind == VK_REG) return s->v[j].reg;
  int r = ralloc(s);
  load_entry(&s->e, &s->v[j], r);
  s->v[j] = (ventry){ VK_REG, (uint8_t)r, 0, 0 };
  return r;
}

static ventry *snapshot(cstate *s) {
  ventry *copy = malloc((s->vn + 1) * sizeof *copy);
  if (!copy) abort();
  memcpy(copy, s->v, s->vn * sizeof *copy);
  return copy;
}

static uint32_t slow_open(cstate *s, uint32_t pc, uint32_t next) {
  if (s->slow_n == s->slow_cap) {
    s->slow_cap = s->slow_cap ? s->slow_cap * 2 : 64;
    s->slows = realloc(s->slows, s->slow_cap * sizeof *s->slows);
    if (!s->slows) abort();
  }
  s->slows[s->slow_n] = (slow){ snapshot(s), NULL, s->vn, 0, pc, next, 0, 0, 0, 0, 0, 0, 0 };
  return (uint32_t)s->slow_n++;
}

static void slow_close(cstate *s, uint32_t id) { s->slows[id].post = snapshot(s), s->slows[id].post_n = s->vn; }

static void to_slow(cstate *s, int cond, uint32_t id) { bc_to(&s->e, cond, TO_SLOW, id); }
static void cb_slow(cstate *s, uint32_t word, uint32_t id) { branch(&s->e, word, TO_SLOW, id); }

static uint32_t rd32_at(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

// A small non-negative integer immediate, for the immediate forms of add, subtract and compare.
static bool small_int(const ventry *x, uint32_t *k) {
  if (x->kind != VK_IMM || (x->imm & TAG_NUMBER) != TAG_NUMBER) return false;
  int32_t i = (int32_t)(uint32_t)x->imm;
  if (i < 0 || i > 4095) return false;
  *k = (uint32_t)i;
  return true;
}

static void guard_int(cstate *s, int r, uint32_t id) {
  and_x(&s->e, X16, r, TAG);
  cmp_x(&s->e, X16, TAG);
  to_slow(s, NE, id);
}

static void guard_object(cstate *s, int r, uint32_t id) {
  and_x(&s->e, X16, r, TAG);
  cb_slow(s, 0xB5000000u | X16, id);            // cbnz x16: a number
  cb_slow(s, 0x37080000u | (uint32_t)r, id);    // tbnz r, #1: not a cell
  cb_slow(s, 0xB4000000u | (uint32_t)r, id);    // cbz r: empty
  ldrb(&s->e, X16, r, offsetof(cell, type));
  cmp_xi(&s->e, X16, C_OBJECT);
  to_slow(s, NE, id);
}

static bool is_jump(int o) {
  return o == OP_JUMP || o == OP_JUMP_FALSE || o == OP_JUMP_TRUE || o == OP_JUMP_FALSE_KEEP || o == OP_JUMP_TRUE_KEEP ||
         o == OP_JUMP_NULLISH || o == OP_JUMP_NOT_NULLISH_KEEP || o == OP_JUMP_UNDEFINED;
}

static size_t compiled_bytes;  // the machine code of the last compile, for VEX_JIT_STATS

// r a number into d (0..3): int32 via scvtf, double via (r - DOUBLE_OFFSET) -> fmov. Non-number goes to slow stub id.
static void number_to_d(cstate *s, int d, int r, uint32_t id) {
  emitter *e = &s->e;
  put(e, 0xD371FC10u | ((uint32_t)r << 5));                                // lsr x16, xr, #49
  cb_slow(s, 0xB4000000u | X16, id);                                       // cbz x16: not a number
  cmp_x(e, r, TAG);
  uint32_t is_dbl = here_bcond(e, LO);
  put(e, 0x1E620000u | ((uint32_t)r << 5) | (uint32_t)d);                  // scvtf dd, wr
  uint32_t done = here_b(e);
  land(e, is_dbl);
  put(e, 0xD2E00050u);                                                     // mov x16, #DOUBLE_OFFSET (1<<49)
  put(e, 0xCB100010u | ((uint32_t)r << 5));                                // sub x16, xr, x16
  put(e, 0x9E670200u | (uint32_t)d);                                       // fmov dd, x16
  land(e, done);
}

// make_number(d0) into rr: int32 when exact (excluding -0.0), else double with canonical NaN.
static void number_from_d0(emitter *e, int rr) {
  put(e, 0x1E780010u);                                                     // fcvtzs w16, d0
  put(e, 0x1E620201u);                                                     // scvtf d1, w16
  put(e, 0x1E612000u);                                                     // fcmp d0, d1
  uint32_t ne = here_bcond(e, NE);                                         // unequal or NaN
  uint32_t nz = (uint32_t)e->n; put(e, 0x35000000u | X16);                 // cbnz w16, int_ok
  put(e, 0x9E660011u);                                                     // fmov x17, d0
  uint32_t neg0 = (uint32_t)e->n; put(e, 0xB7F80000u | X17);               // tbnz x17, #63, as_dbl (-0.0)
  land(e, nz);
  orr_x(e, rr, X16, TAG);
  uint32_t done = here_b(e);
  land(e, ne), land(e, neg0);
  put(e, 0x9E660000u | (uint32_t)rr);                                      // fmov xrr, d0
  put(e, 0x1E602000u);                                                     // fcmp d0, d0
  uint32_t ord = here_bcond(e, 7);                                         // b.vc ordered
  mov64(e, rr, 0x7FF8000000000000ull);
  land(e, ord);
  put(e, 0xD2E00050u);                                                     // mov x16, #DOUBLE_OFFSET (1<<49)
  put(e, 0x8B100000u | ((uint32_t)rr << 5) | (uint32_t)rr);                // add xrr, xrr, x16
  land(e, done);
}

static jit_code *compile(runtime *rt, code *c) {
  // VEX_JIT_DUMP=1: each compiled instruction to stderr, marked when it goes through the interpreter.
  static int dump = -1;
  if (dump < 0) dump = getenv("VEX_JIT_DUMP") != NULL;
  // VEX_JIT_OFF=,GET_FIELD,ADD,: these instructions go through the interpreter, to find a cell at fault.
  static const char *off = (const char *)1;
  if (off == (const char *)1) off = getenv("VEX_JIT_OFF");
  cstate S = { 0 }, *s = &S;
  emitter *e = &s->e;
  uint64_t *table = calloc(c->length + 1, sizeof *table);  // pc → its cell, filled once the code is placed
  if (!table) abort();
  const uint8_t *bytes = c->bytes;
  e->cell = calloc(c->length + 1, sizeof *e->cell);
  uint8_t *target = calloc(c->length + 1, 1);
  s->v = malloc((c->stack_size + 8) * sizeof *s->v);
  if (!e->cell || !target || !s->v) abort();

  // Where control arrives other than by falling through: there the stack is all in the frame.
  for (uint32_t P = 0; P < c->length;) {
    int o = bytes[P];
    if (o >= (int)sizeof operand_bytes) { free(e->cell), free(target), free(s->v), free(table); return NULL; }
    uint32_t N = P + 1 + operand_bytes[o], t = UINT32_MAX;
    if (is_jump(o)) t = N + rd32_at(bytes + P + 1);
    else if (o == OP_TRY) t = N + rd32_at(bytes + P + 2);
    else if (o == OP_WITH_GET || o == OP_WITH_SET || o == OP_WITH_CALL) t = N + rd32_at(bytes + P + 9);
    if (t <= c->length) target[t] = 1;
    if (o == OP_CALL) s->link_n++;
    P = N;
  }
  if (!(s->links = calloc(s->link_n + 1, sizeof *s->links))) abort();
  s->link_n = 0;

  // Entry, from the trampoline or a direct call: x1 frame, x2 the cell to start at; x20 the runtime and x25 the tag
  // already set. Only the link is saved: a caller in compiled code reloads its own registers after the call.
  put(e, 0xA9BF7BFDu);                          // stp x29, x30, [sp, #-16]!
  put(e, 0x910003FDu);                          // mov x29, sp
  mov_x(e, FRAME, X1);
  ldr_x(e, SP_, FRAME, offsetof(frame, sp));
  ldr_x(e, LOCALS, FRAME, offsetof(frame, locals));
  e->table = (uint64_t)(uintptr_t)table, e->consts = c->constants, e->need = c->local_count + c->stack_size;
  e->pool = true;
  br(e, X2);
  // Exit: the value in x0.
  e->exit = (uint32_t)e->n;
  put(e, 0xA8C17BFDu);                          // ldp x29, x30, [sp], #16
  put(e, 0xD65F03C0u);                          // ret
  // The direct entry, from a call in compiled code: x19 frame, x21 its sp and x22 its locals already set by the
  // caller (as JavaScriptCore's callee finds its frame in registers). It runs on into the first cell.
  uint32_t direct_entry = (uint32_t)e->n;
  put(e, 0xA9BF7BFDu);                          // stp x29, x30, [sp, #-16]!
  put(e, 0x910003FDu);                          // mov x29, sp

  for (uint32_t P = 0; P < c->length;) {
    int o = bytes[P];
    uint32_t N = P + 1 + operand_bytes[o];
    const uint8_t *arg = bytes + P + 1;
    if (target[P]) vflush(s);                    // the way in from the instruction before
    e->cell[P] = (uint32_t)e->n;
    if (rfree_count(s) < 5) vflush(s);
    bool stepped = false;
    if (off) {
      char name[40];
      snprintf(name, sizeof name, ",%s,", opcode_names[o]);
      if (strstr(off, name)) { vflush(s); emit_step(e, P, N); P = N; continue; }
    }
    if (dump) fprintf(stderr, "%5u %s %d  @%zu\n", P, opcode_names[o], operand_bytes[o] >= 4 ? (int32_t)rd32_at(arg) : 0, e->n);
    switch (o) {
    case OP_NOP: break;
    case OP_UNDEFINED: push_imm(s, V_UNDEFINED); break;
    case OP_NULL_: push_imm(s, V_NULL); break;
    case OP_TRUE_: push_imm(s, V_TRUE); break;
    case OP_FALSE_: push_imm(s, V_FALSE); break;
    case OP_UNINIT: push_imm(s, V_UNINIT); break;
    case OP_EMPTY: push_imm(s, V_EMPTY); break;
    case OP_INT: push_imm(s, TAG_NUMBER | rd32_at(arg)); break;
    case OP_CONST: {
      uint32_t k = rd32_at(arg);
      if (k * 8 > 32760) { stepped = true; break; }
      vpush(s, (ventry){ VK_CONST, 0, k, 0 });
      break;
    }
    case OP_DUP: case OP_OVER: {
      uint32_t from = o == OP_DUP ? 1 : 2;
      pull(s, from);
      ventry x = s->v[s->vn - from];
      if (x.kind == VK_REG) { int r = ralloc(s); mov_x(e, r, x.reg); x.reg = (uint8_t)r; }
      vpush(s, x);
      break;
    }
    case OP_DROP:
      if (s->vn) vpop(s);
      else sub_i(e, SP_, SP_, 8);
      break;
    case OP_SWAP: {
      pull(s, 2);
      ventry t = s->v[s->vn - 1];
      s->v[s->vn - 1] = s->v[s->vn - 2], s->v[s->vn - 2] = t;
      break;
    }
    case OP_ROT3: case OP_ROT4: {
      uint32_t k = o == OP_ROT3 ? 3 : 4;
      pull(s, k);
      ventry *v = s->v + s->vn - k, t = v[k - 1];
      memmove(v + 1, v, (k - 1) * sizeof *v);
      v[0] = t;
      break;
    }
    case OP_GET_LOCAL: {
      uint32_t i = rd32_at(arg);
      if (i * 8 > 32760) { stepped = true; break; }
      vpush(s, (ventry){ VK_LOCAL, 0, i, 0 });
      break;
    }
    case OP_GET_LOCAL_CHECK: {
      uint32_t i = rd32_at(arg);
      if (i * 8 > 32760) { stepped = true; break; }
      uint32_t id = slow_open(s, P, N);
      int r = ralloc(s);
      ldr_x(e, r, LOCALS, i * 8);
      cmp_xi(e, r, (uint32_t)V_UNINIT);
      to_slow(s, EQ, id);
      push_reg(s, r);
      slow_close(s, id);
      break;
    }
    case OP_SET_LOCAL: case OP_SET_LOCAL_CHECK: {
      uint32_t i = rd32_at(arg);
      if (i * 8 > 32760) { stepped = true; break; }
      pull(s, 1);
      // Entries that read this local take its value before the store.
      for (uint32_t j = 0; j + 1 < s->vn; j++)
        if (s->v[j].kind == VK_LOCAL && s->v[j].index == i) to_reg(s, j);
      uint32_t id = 0;
      if (o == OP_SET_LOCAL_CHECK) {
        id = slow_open(s, P, N);
        ldr_x(e, X16, LOCALS, i * 8);
        cmp_xi(e, X16, (uint32_t)V_UNINIT);
        to_slow(s, EQ, id);
      }
      ventry *top = &s->v[s->vn - 1];
      if (top->kind == VK_REG) str_x(e, top->reg, LOCALS, i * 8);
      else if (!(top->kind == VK_LOCAL && top->index == i)) { load_entry(e, top, X17); str_x(e, X17, LOCALS, i * 8); }
      if (o == OP_SET_LOCAL_CHECK) slow_close(s, id);
      break;
    }
    case OP_JUMP:
      vflush(s);
      b_to(e, TO_CELL, N + rd32_at(arg));
      vdead(s);
      break;
    case OP_JUMP_FALSE: case OP_JUMP_TRUE: case OP_JUMP_FALSE_KEEP: case OP_JUMP_TRUE_KEEP: {
      // Truthiness decided in line for booleans, undefined, null and small integers; anything else steps. The KEEP
      // forms leave the value when they jump (a || b, a && b) and drop it when they fall through.
      bool keep = o == OP_JUMP_FALSE_KEEP || o == OP_JUMP_TRUE_KEEP, on_true = o == OP_JUMP_TRUE || o == OP_JUMP_TRUE_KEEP;
      uint32_t to = N + rd32_at(arg);
      pull(s, 1);
      int r = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      ventry *all = snapshot(s);
      uint32_t all_n = s->vn;
      vpop(s);
      ventry *rest = snapshot(s);
      uint32_t rest_n = s->vn;
      uint32_t t1, t2, f1, f2, f3, f4;
      cmp_xi(e, r, (uint32_t)V_TRUE);
      t1 = here_bcond(e, EQ);
      cmp_xi(e, r, (uint32_t)V_FALSE);
      f1 = here_bcond(e, EQ);
      cmp_xi(e, r, (uint32_t)V_UNDEFINED);
      f2 = here_bcond(e, EQ);
      cmp_xi(e, r, (uint32_t)V_NULL);
      f3 = here_bcond(e, EQ);
      and_x(e, X16, r, TAG);
      cmp_x(e, X16, TAG);
      to_slow(s, NE, id);                        // not a small integer
      f4 = (uint32_t)e->n;
      put(e, 0x34000000u | (uint32_t)r);         // cbz wr: zero
      t2 = here_b(e);
      // Falsy.
      land(e, f1), land(e, f2), land(e, f3), land(e, f4);
      if (!on_true) write_out(e, keep ? all : rest, keep ? all_n : rest_n), b_to(e, TO_CELL, to);
      else write_out(e, rest, rest_n), b_to(e, TO_CELL, N);
      // Truthy.
      land(e, t1), land(e, t2);
      if (on_true) write_out(e, keep ? all : rest, keep ? all_n : rest_n), b_to(e, TO_CELL, to);
      else write_out(e, rest, rest_n), b_to(e, TO_CELL, N);
      free(rest), free(all);
      vdead(s);
      slow_close(s, id);
      break;
    }
    case OP_TRY: {
      // A handler pushed on the frame's list, as the interpreter pushes it: where to go and the stack's depth then.
      vflush(s);
      uint32_t to = N + rd32_at(arg + 1);
      ldr_w(e, X16, FRAME, offsetof(frame, handler_count));
      ldr_x(e, X17, FRAME, offsetof(frame, handlers));
      add_i(e, X10, X16, 1);
      str_w(e, X10, FRAME, offsetof(frame, handler_count));
      mov32(e, X10, (uint32_t)sizeof(handler));
      put(e, 0x9B000000u | X10 << 16 | X17 << 10 | X16 << 5 | X17);                 // madd x17, x16, x10, x17
      mov32(e, X10, to);
      str_w(e, X10, X17, offsetof(handler, catch_pc));
      ldr_x(e, X10, FRAME, offsetof(frame, stack));
      put(e, 0xCB000000u | X10 << 16 | (uint32_t)SP_ << 5 | X10);                  // sub x10, sp_, x10
      put(e, 0xD343FC00u | X10 << 5 | X10);                                         // lsr x10, x10, #3
      str_w(e, X10, X17, offsetof(handler, stack_depth));
      mov32(e, X10, arg[0]);
      str_w(e, X10, X17, offsetof(handler, kind));
      break;
    }
    case OP_END_TRY:
      ldr_w(e, X16, FRAME, offsetof(frame, handler_count));
      put(e, 0x51000400u | X16 << 5 | X16);                                         // sub w16, w16, #1
      str_w(e, X16, FRAME, offsetof(frame, handler_count));
      break;
    case OP_ITER_NEXT: {
      // A built-in iterator's step function called straight from here (jit_iter_next); any other iterator, and
      // an exception, go through a step at this pc.
      vflush(s);
      uint32_t id = slow_open(s, P, N);
      mov_x(e, X0, RT);
      mov_x(e, X1, SP_);
      mov64(e, X16, (uint64_t)(uintptr_t)jit_iter_next);
      sync_rt(e);
      blr(e, X16);
      cmp_xi(e, X0, (uint32_t)V_TRUE);
      to_slow(s, NE, id);
      add_i(e, SP_, SP_, 16);
      slow_close(s, id);
      break;
    }
    case OP_ADD: case OP_SUB: case OP_LT: case OP_GT: case OP_LE: case OP_GE: case OP_SEQ: case OP_SNE: {
      pull(s, 2);
      uint32_t k;
      bool imm = small_int(&s->v[s->vn - 1], &k);
      // Any other integer constant: only the other side is checked, and the constant is a 32-bit immediate.
      ventry *right = &s->v[s->vn - 1];
      bool wide = !imm && right->kind == VK_IMM && (right->imm & TAG_NUMBER) == TAG_NUMBER;
      if (wide) k = (uint32_t)right->imm;
      int ra = to_reg(s, s->vn - 2), rb = imm || wide ? -1 : to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      if (wide) mov32(e, X17, k), rb = X17;
      if (imm || wide) guard_int(s, ra, id);
      else {
        and_x(e, X16, ra, rb);
        and_x(e, X16, X16, TAG);
        cmp_x(e, X16, TAG);
        to_slow(s, NE, id);
      }
      int rr = ralloc(s);
      if (o == OP_ADD || o == OP_SUB) {
        if (imm) put(e, (o == OP_ADD ? 0x31000000u : 0x71000000u) | k << 10 | (uint32_t)ra << 5 | (uint32_t)rr);
        else put(e, (o == OP_ADD ? 0x2B000000u : 0x6B000000u) | (uint32_t)rb << 16 | (uint32_t)ra << 5 | (uint32_t)rr);
        to_slow(s, VS, id);
        orr_x(e, rr, rr, TAG);
        vpop(s), vpop(s);
        push_reg(s, rr);
        slow *sl = &s->slows[id];
        sl->fp_op = (uint8_t)o, sl->ra = (uint8_t)ra, sl->rb = (uint8_t)(imm || wide ? 0 : rb), sl->rr = (uint8_t)rr;
        sl->has_k = (uint8_t)(imm || wide), sl->k = k;
        slow_close(s, id);
        break;
      }
      int cond = o == OP_LT ? LT : o == OP_GT ? GT : o == OP_LE ? LE : o == OP_GE ? GE : o == OP_SEQ ? EQ : NE;
      if (imm) put(e, 0x7100001Fu | k << 10 | (uint32_t)ra << 5);  // cmp wa, #k
      else cmp_w(e, ra, rb);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      int next = N < c->length ? bytes[N] : -1;
      if ((next == OP_JUMP_FALSE || next == OP_JUMP_TRUE) && !target[N]) {
        // Compare and branch: the boolean is never made. The jump's own cell follows, for the slow way.
        uint32_t N2 = N + 5, to = N2 + rd32_at(bytes + N + 1);
        ventry *after = snapshot(s);
        uint32_t after_n = s->vn, after_used = s->used;
        write_out(e, s->v, s->vn - 1);
        bc_to(e, next == OP_JUMP_TRUE ? cond : cond ^ 1, TO_CELL, to);
        b_to(e, TO_CELL, N2);
        memcpy(s->v, after, after_n * sizeof *after);
        s->vn = after_n, s->used = after_used;
        free(after);
        break;
      }
      mov64(e, rr, V_FALSE);
      cinc(e, rr, rr, cond);
      break;
    }
    case OP_INC: case OP_DEC: {
      pull(s, 1);
      int ra = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, ra, id);
      int rr = ralloc(s);
      put(e, (o == OP_INC ? 0x31000000u : 0x71000000u) | 1u << 10 | (uint32_t)ra << 5 | (uint32_t)rr);
      to_slow(s, VS, id);
      orr_x(e, rr, rr, TAG);
      vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_TO_KEY: {
      pull(s, 1);
      int ra = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, ra, id);
      cb_slow(s, 0x37000000u | 31u << 19 | (uint32_t)ra, id);  // tbnz w, #31: negative
      slow_close(s, id);
      break;
    }
    case OP_TO_NUMERIC: {
      pull(s, 1);
      ventry *top = &s->v[s->vn - 1];
      if (top->kind == VK_IMM && (top->imm & TAG_NUMBER)) break;
      int ra = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      and_x(e, X16, ra, TAG);
      cb_slow(s, 0xB4000000u | X16, id);         // cbz x16: not a number
      slow_close(s, id);
      break;
    }
    case OP_GET_FIELD: {
      // The inline cache: an object of the cached shape holds the property in the cached slot. An array's length
      // is no slot: it is read from the array.
      inline_cache *ic = &c->caches[rd32_at(arg + 4)];
      bool length = str_equal(as_string(c->constants[rd32_at(arg)]), as_string(key_to_value(rt, ATOM(rt, length))));
      pull(s, 1);
      int ra = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_object(s, ra, id);
      int rr = ralloc(s);
      if (length) {
        ldrh(e, X16, ra, offsetof(object, class_id));
        cmp_xi(e, X16, CL_ARRAY);
        uint32_t not_arr = here_bcond(e, NE);
        ldr_w(e, rr, ra, offsetof(object, length));
        cb_slow(s, 0x37000000u | 31u << 19 | (uint32_t)rr, id);  // tbnz w, #31: past an int
        uint32_t len_done = here_b(e);
        land(e, not_arr);
        cmp_xi(e, X16, CL_TYPED_ARRAY);
        to_slow(s, NE, id);
        ldr_x(e, X16, ra, offsetof(object, shape));
        ldr_x(e, X17, RT, offsetof(runtime, empty_shapes));
        cmp_x(e, X16, X17);
        to_slow(s, NE, id);
        ldrb(e, X16, ra, offsetof(typed_object, tracking));
        cb_slow(s, 0x35000000u | X16, id);                       // cbnz w16: tracking view
        ldr_x(e, X17, ra, offsetof(typed_object, buffer));
        ldrb(e, X16, X17, offsetof(buffer_object, detached));
        cb_slow(s, 0x35000000u | X16, id);                       // cbnz w16: detached buffer
        ldr_x(e, rr, ra, offsetof(typed_object, fixed_length));
        put(e, 0xD35FFC00u | (uint32_t)rr << 5 | X16);           // lsr x16, rr, #31
        cb_slow(s, 0xB5000000u | X16, id);                       // cbnz x16: > INT32_MAX
        land(e, len_done);
        orr_x(e, rr, rr, TAG);
        vpop(s);
        push_reg(s, rr);
        slow_close(s, id);
        break;
      }
      // What the cache holds now, written into the code as JavaScriptCore's baseline patches a structure into its
      // inline cache: the receiver's shape, and for a prototype's property the chain's objects and shapes.
      // Anything else tries the cache as it stands then, below.
      uint32_t generic = UINT32_MAX, fast_done = UINT32_MAX;
      if (ic->shape && (!ic->holder || ic->holder == ic->proto || ic->proto->proto == ic->holder)) {
        hold(s, ic->shape);
        ldr_x(e, X16, ra, offsetof(object, shape));
        mov64(e, X17, (uint64_t)(uintptr_t)ic->shape);
        cmp_x(e, X16, X17);
        generic = here_bcond(e, NE);
        if (!ic->holder) {
          ldr_x(e, X17, ra, offsetof(object, slots));
          ldr_slot(e, rr, X17, ic->slot);
        } else {
          object *p = ic->proto, *h = ic->holder;
          hold(s, p), hold(s, ic->proto_shape);
          ldr_x(e, X16, ra, offsetof(object, proto));
          mov64(e, X17, (uint64_t)(uintptr_t)p);
          cmp_x(e, X16, X17);
          to_slow(s, NE, id);
          ldr_x(e, X16, X17, offsetof(object, shape));
          mov64(e, rr, (uint64_t)(uintptr_t)ic->proto_shape);
          cmp_x(e, X16, rr);
          to_slow(s, NE, id);
          if (h != p) {
            hold(s, h), hold(s, ic->holder_shape);
            ldr_x(e, X16, X17, offsetof(object, proto));
            mov64(e, X17, (uint64_t)(uintptr_t)h);
            cmp_x(e, X16, X17);
            to_slow(s, NE, id);
            ldr_x(e, X16, X17, offsetof(object, shape));
            mov64(e, rr, (uint64_t)(uintptr_t)ic->holder_shape);
            cmp_x(e, X16, rr);
            to_slow(s, NE, id);
          }
          ldr_x(e, X17, X17, offsetof(object, slots));
          ldr_slot(e, rr, X17, ic->slot);
        }
        fast_done = here_b(e);
        land(e, generic);
      }
      mov64(e, X17, (uint64_t)(uintptr_t)ic);
      ldr_x(e, X16, ra, offsetof(object, shape));
      ldr_x(e, rr, X17, offsetof(inline_cache, shape));
      cmp_x(e, X16, rr);
      to_slow(s, NE, id);
      // On the receiver, or on a prototype one or two levels up while the chain's shapes stand.
      ldr_x(e, rr, X17, offsetof(inline_cache, holder));
      uint32_t own = (uint32_t)e->n;
      put(e, 0xB4000000u | (uint32_t)rr);                       // cbz rr: on the receiver
      int t = ralloc(s);
      ldr_x(e, X16, ra, offsetof(object, proto));
      ldr_x(e, t, X17, offsetof(inline_cache, proto));
      cmp_x(e, X16, t);
      to_slow(s, NE, id);
      ldr_x(e, X16, t, offsetof(object, shape));
      ldr_x(e, t, X17, offsetof(inline_cache, proto_shape));
      cmp_x(e, X16, t);
      to_slow(s, NE, id);
      ldr_x(e, t, X17, offsetof(inline_cache, proto));
      cmp_x(e, t, rr);
      uint32_t one_up = here_bcond(e, EQ);
      ldr_x(e, X16, t, offsetof(object, proto));
      cmp_x(e, X16, rr);
      to_slow(s, NE, id);
      ldr_x(e, X16, rr, offsetof(object, shape));
      ldr_x(e, t, X17, offsetof(inline_cache, holder_shape));
      cmp_x(e, X16, t);
      to_slow(s, NE, id);
      land(e, one_up);
      s->used &= ~(1u << t);
      ldr_w(e, X16, X17, offsetof(inline_cache, slot));
      ldr_x(e, X17, rr, offsetof(object, slots));
      ldr_index(e, rr, X17, X16);
      uint32_t done = here_b(e);
      land(e, own);
      ldr_w(e, X16, X17, offsetof(inline_cache, slot));
      ldr_x(e, X17, ra, offsetof(object, slots));
      ldr_index(e, rr, X17, X16);
      land(e, done);
      if (fast_done != UINT32_MAX) land(e, fast_done);
      vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_GET_ELEM: {
      // A dense array read or fixed Uint8Array/Uint8ClampedArray read at a non-negative int32 index.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, rb, id);
      cb_slow(s, 0x37000000u | 31u << 19 | (uint32_t)rb, id);  // tbnz wb, #31: negative
      guard_object(s, ra, id);
      int rr = ralloc(s);
      ldrh(e, X16, ra, offsetof(object, class_id));
      cmp_xi(e, X16, CL_ARRAY);
      uint32_t not_arr = here_bcond(e, NE);
      ldrh(e, X16, ra, offsetof(object, flags));
      cb_slow(s, 0x37000000u | 4u << 19 | X16, id);            // tbnz w16, #4: O_SPARSE
      ldr_w(e, X16, ra, offsetof(object, length));
      cmp_w(e, rb, X16);
      to_slow(s, HS, id);
      ldr_w(e, X16, ra, offsetof(object, capacity));
      cmp_w(e, rb, X16);
      to_slow(s, HS, id);
      ldr_x(e, X17, ra, offsetof(object, elements));
      put(e, 0xF8605800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldr rr, [x17, wb, uxtw #3]
      cb_slow(s, 0xB4000000u | (uint32_t)rr, id);                       // cbz rr: a hole
      uint32_t elem_done = here_b(e);
      land(e, not_arr);
      cmp_xi(e, X16, CL_TYPED_ARRAY);
      to_slow(s, NE, id);
      ldrb(e, X16, ra, offsetof(typed_object, tracking));
      cb_slow(s, 0x35000000u | X16, id);                                // cbnz w16: tracking
      ldr_x(e, X17, ra, offsetof(typed_object, fixed_length));
      put(e, 0xEB20401Fu | (uint32_t)rb << 16 | X17 << 5);              // cmp x17, wb, uxtw
      to_slow(s, LS, id);                                               // fixed_length <= idx
      ldr_x(e, X17, ra, offsetof(typed_object, buffer));
      ldrb(e, X16, X17, offsetof(buffer_object, detached));
      cb_slow(s, 0x35000000u | X16, id);                                // cbnz w16: detached
      ldr_x(e, X17, X17, offsetof(buffer_object, data));
      ldr_x(e, X16, ra, offsetof(typed_object, offset));
      add_x(e, X17, X17, X16);
      ldr_w(e, X16, ra, offsetof(typed_object, kind));
      // Dispatch all standard TypedArray kinds (TA_INT8..TA_FLOAT64 except TA_FLOAT16).
      uint32_t ta_done[8]; int n_ta = 0;
      // TA_UINT8 (1) / TA_UINT8C (2)
      cmp_xi(e, X16, TA_UINT8); uint32_t u8a = here_bcond(e, EQ);
      cmp_xi(e, X16, TA_UINT8C); uint32_t not_u8 = here_bcond(e, NE);
      land(e, u8a);
      put(e, 0x38604800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldrb wrr, [x17, wb, uxtw]
      orr_x(e, rr, rr, TAG);
      ta_done[n_ta++] = here_b(e);
      land(e, not_u8);
      // TA_INT32 (5)
      cmp_xi(e, X16, TA_INT32); uint32_t not_i32 = here_bcond(e, NE);
      put(e, 0xB8605800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldr wrr, [x17, wb, uxtw #2]
      orr_x(e, rr, rr, TAG);
      ta_done[n_ta++] = here_b(e);
      land(e, not_i32);
      // TA_FLOAT64 (9)
      cmp_xi(e, X16, TA_FLOAT64); uint32_t not_f64 = here_bcond(e, NE);
      put(e, 0xFC605800u | (uint32_t)rb << 16 | X17 << 5);                 // ldr d0, [x17, wb, uxtw #3]
      number_from_d0(e, rr);
      ta_done[n_ta++] = here_b(e);
      land(e, not_f64);
      // TA_FLOAT32 (8)
      cmp_xi(e, X16, TA_FLOAT32); uint32_t not_f32 = here_bcond(e, NE);
      put(e, 0xBC605800u | (uint32_t)rb << 16 | X17 << 5);                 // ldr s0, [x17, wb, uxtw #2]
      put(e, 0x1E22C000u);                                                 // fcvt d0, s0
      number_from_d0(e, rr);
      ta_done[n_ta++] = here_b(e);
      land(e, not_f32);
      // TA_UINT32 (6)
      cmp_xi(e, X16, TA_UINT32); uint32_t not_u32 = here_bcond(e, NE);
      put(e, 0xB8605800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldr wrr, [x17, wb, uxtw #2]
      uint32_t u32_hi = (uint32_t)e->n; put(e, 0x37F80000u | (uint32_t)rr); // tbnz wrr, #31, u32_dbl
      orr_x(e, rr, rr, TAG);
      ta_done[n_ta++] = here_b(e);
      land(e, u32_hi);
      put(e, 0x1E630000u | ((uint32_t)rr << 5));                           // ucvtf d0, wrr
      number_from_d0(e, rr);
      ta_done[n_ta++] = here_b(e);
      land(e, not_u32);
      // TA_INT16 (3) / TA_UINT16 (4) / TA_INT8 (0)
      cmp_xi(e, X16, TA_INT16); uint32_t not_i16 = here_bcond(e, NE);
      put(e, 0x78E05800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldrsh wrr, [x17, wb, uxtw #1]
      orr_x(e, rr, rr, TAG);
      ta_done[n_ta++] = here_b(e);
      land(e, not_i16);
      cmp_xi(e, X16, TA_UINT16); uint32_t not_u16 = here_bcond(e, NE);
      put(e, 0x78605800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldrh wrr, [x17, wb, uxtw #1]
      orr_x(e, rr, rr, TAG);
      ta_done[n_ta++] = here_b(e);
      land(e, not_u16);
      cmp_xi(e, X16, TA_INT8);
      to_slow(s, NE, id);
      put(e, 0x38E04800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rr);  // ldrsb wrr, [x17, wb, uxtw]
      orr_x(e, rr, rr, TAG);
      for (int k = 0; k < n_ta; k++) land(e, ta_done[k]);
      land(e, elem_done);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_SET_ELEM: {
      // A dense array write (existing non-hole slot) or fixed Uint8Array write with an int value.
      pull(s, 3);
      int ra = to_reg(s, s->vn - 3), rb = to_reg(s, s->vn - 2), rv = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, rb, id);
      cb_slow(s, 0x37000000u | 31u << 19 | (uint32_t)rb, id);  // tbnz wb, #31: negative
      guard_object(s, ra, id);
      ldrh(e, X16, ra, offsetof(object, class_id));
      cmp_xi(e, X16, CL_ARRAY);
      uint32_t not_arr = here_bcond(e, NE);
      ldrh(e, X16, ra, offsetof(object, flags));
      mov32(e, X17, O_SPARSE | O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS);
      put(e, 0x6A00001Fu | X17 << 16 | X16 << 5);                       // tst w16, w17
      to_slow(s, NE, id);
      ldr_w(e, X16, ra, offsetof(object, length));
      cmp_w(e, rb, X16);
      to_slow(s, HS, id);
      ldr_w(e, X16, ra, offsetof(object, capacity));
      cmp_w(e, rb, X16);
      to_slow(s, HS, id);
      ldr_x(e, X17, ra, offsetof(object, elements));
      put(e, 0xF8605800u | (uint32_t)rb << 16 | X17 << 5 | X16);        // ldr x16, [x17, wb, uxtw #3]
      cb_slow(s, 0xB4000000u | X16, id);                                // cbz x16: hole
      put(e, 0xF8205800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rv);  // str rv, [x17, wb, uxtw #3]
      uint32_t set_done = here_b(e);
      land(e, not_arr);
      cmp_xi(e, X16, CL_TYPED_ARRAY);
      to_slow(s, NE, id);
      ldrb(e, X16, ra, offsetof(typed_object, tracking));
      cb_slow(s, 0x35000000u | X16, id);
      ldr_x(e, X17, ra, offsetof(typed_object, fixed_length));
      put(e, 0xEB20401Fu | (uint32_t)rb << 16 | X17 << 5);              // cmp x17, wb, uxtw
      to_slow(s, LS, id);
      ldr_x(e, X17, ra, offsetof(typed_object, buffer));
      ldrb(e, X16, X17, offsetof(buffer_object, detached));
      cb_slow(s, 0x35000000u | X16, id);
      ldr_x(e, X17, X17, offsetof(buffer_object, data));
      ldr_x(e, X16, ra, offsetof(typed_object, offset));
      add_x(e, X17, X17, X16);
      ldr_w(e, X16, ra, offsetof(typed_object, kind));
      uint32_t st_done[6]; int n_st = 0;
      // TA_UINT8 (1) / TA_INT8 (0) first (most common).
      cmp_xi(e, X16, TA_UINT8); uint32_t su8 = here_bcond(e, EQ);
      cmp_xi(e, X16, TA_INT8); uint32_t not_sb = here_bcond(e, NE);
      land(e, su8);
      guard_int(s, rv, id);
      put(e, 0x38204800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rv);  // strb wrv, [x17, wb, uxtw]
      st_done[n_st++] = here_b(e);
      land(e, not_sb);
      // TA_INT32 (5) / TA_UINT32 (6)
      cmp_xi(e, X16, TA_INT32); uint32_t si32 = here_bcond(e, EQ);
      cmp_xi(e, X16, TA_UINT32); uint32_t not_sw = here_bcond(e, NE);
      land(e, si32);
      guard_int(s, rv, id);
      put(e, 0xB8205800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rv);  // str wrv, [x17, wb, uxtw #2]
      st_done[n_st++] = here_b(e);
      land(e, not_sw);
      // TA_FLOAT64 (9) / TA_FLOAT32 (8): accept any number (int or double).
      cmp_xi(e, X16, TA_FLOAT64); uint32_t not_sf64 = here_bcond(e, NE);
      number_to_d(s, 0, rv, id);
      put(e, 0xFC205800u | (uint32_t)rb << 16 | X17 << 5);                 // str d0, [x17, wb, uxtw #3]
      st_done[n_st++] = here_b(e);
      land(e, not_sf64);
      cmp_xi(e, X16, TA_FLOAT32); uint32_t not_sf32 = here_bcond(e, NE);
      number_to_d(s, 0, rv, id);
      put(e, 0x1E624000u);                                                 // fcvt s0, d0
      put(e, 0xBC205800u | (uint32_t)rb << 16 | X17 << 5);                 // str s0, [x17, wb, uxtw #2]
      st_done[n_st++] = here_b(e);
      land(e, not_sf32);
      // TA_INT16 (3) / TA_UINT16 (4) / TA_UINT8C (2)
      guard_int(s, rv, id);
      cmp_xi(e, X16, TA_INT16); uint32_t si16 = here_bcond(e, EQ);
      cmp_xi(e, X16, TA_UINT16); uint32_t not_sh = here_bcond(e, NE);
      land(e, si16);
      put(e, 0x78205800u | (uint32_t)rb << 16 | X17 << 5 | (uint32_t)rv);  // strh wrv, [x17, wb, uxtw #1]
      st_done[n_st++] = here_b(e);
      land(e, not_sh);
      cmp_xi(e, X16, TA_UINT8C);
      to_slow(s, NE, id);
      put(e, 0x7100001Fu | ((uint32_t)rv << 5));                           // cmp wrv, #0
      put(e, 0x1A80B3F0u | ((uint32_t)rv << 16));                          // csel w16, wzr, wrv, lt
      put(e, 0x7103FE1Fu);                                                 // cmp w16, #255
      uint32_t u8c_ok = here_bcond(e, LE);
      mov32(e, X16, 255);
      land(e, u8c_ok);
      put(e, 0x38204800u | (uint32_t)rb << 16 | X17 << 5 | X16);           // strb w16, [x17, wb, uxtw]
      for (int k = 0; k < n_st; k++) land(e, st_done[k]);
      land(e, set_done);
      // OP_SET_ELEM leaves v on top of the stack; pop a and b while keeping rv.
      s->v[s->vn - 3] = s->v[s->vn - 1];
      s->used &= ~((1u << ra) | (1u << rb));
      s->vn -= 2;
      slow_close(s, id);
      break;
    }
    case OP_GET_GLOBAL: case OP_TYPEOF_GLOBAL: case OP_SET_GLOBAL: {
      // Through the global's cache: while the layouts stand, the value is at the cached address. A miss, a binding
      // before its declaration or a read-only one steps, and the step fills the cache.
      inline_cache *ic = &c->caches[rd32_at(arg + 4)];
      if (o == OP_SET_GLOBAL) pull(s, 1), to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      int rr = ralloc(s);
      // What the cache holds when compiling, as immediates: its version, and the value's address. A var or a
      // function (no lexical binding) is never uninitialized. Another version tries the cache as it stands.
      uint32_t fast_done = UINT32_MAX;
      if (ic->version && ic->version == rt->global_version && ic->where &&
          !(o == OP_SET_GLOBAL && (ic->slot & GLOBAL_READONLY))) {
        bool lexical = ic->slot & GLOBAL_LEXICAL;
        ldr_w(e, X16, RT, offsetof(runtime, global_version));
        mov32(e, X17, ic->version);
        cmp_w(e, X16, X17);
        uint32_t generic = here_bcond(e, NE);
        mov64(e, X17, (uint64_t)(uintptr_t)ic->where);
        if (o != OP_SET_GLOBAL || lexical) ldr_x(e, rr, X17, 0);
        if (lexical) {
          cmp_xi(e, rr, (uint32_t)V_UNINIT);
          to_slow(s, EQ, id);
        }
        if (o == OP_SET_GLOBAL) str_x(e, s->v[s->vn - 1].reg, X17, 0);
        fast_done = here_b(e);
        land(e, generic);
      }
      mov64(e, X17, (uint64_t)(uintptr_t)ic);
      ldr_w(e, X16, X17, offsetof(inline_cache, version));
      ldr_w(e, rr, RT, offsetof(runtime, global_version));
      cmp_w(e, X16, rr);
      to_slow(s, NE, id);
      if (o == OP_SET_GLOBAL) {
        ldr_w(e, X16, X17, offsetof(inline_cache, slot));
        cb_slow(s, 0x37000000u | 1u << 19 | X16, id);       // tbnz w16, #1: GLOBAL_READONLY
      }
      ldr_x(e, X17, X17, offsetof(inline_cache, where));
      ldr_x(e, rr, X17, 0);
      cmp_xi(e, rr, (uint32_t)V_UNINIT);
      to_slow(s, EQ, id);
      if (o == OP_SET_GLOBAL) str_x(e, s->v[s->vn - 1].reg, X17, 0);
      if (fast_done != UINT32_MAX) land(e, fast_done);
      if (o == OP_SET_GLOBAL) s->used &= ~(1u << rr);
      else push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_CALL: {
      // A compiled function is entered directly: its frame built on the machine stack, as call_function builds it,
      // and its code entered at its first cell. Anything else goes through C. A throw goes to the interpreter's
      // handlers through a step at this pc.
      uint32_t n = rd32_at(arg);
      if ((n + 2) * 8 > 4095) { stepped = true; break; }
      // A plain call f(x) passes undefined as this, known here: the link then holds the callee's this for it.
      bool this_undefined = s->vn >= n + 2 && s->v[s->vn - n - 2].kind == VK_IMM && s->v[s->vn - n - 2].imm == V_UNDEFINED;
      vflush(s);
      // The pc, for a stack trace made below; the sp is stored by the step that follows a throw, if one does.
      mov32(e, X9, P);
      str_w(e, X9, FRAME, offsetof(frame, pc));
      uint32_t to_c[16], to_c_n = 0, not_function = UINT32_MAX;
      if (n <= 8) {
        call_link *link = &s->links[s->link_n++];
        ldr_x(e, X0, SP_, 0), e->w[e->n - 1] = 0xF8400000u | ((uint32_t)(-8 * (int)(n + 1)) & 0x1FF) << 12 | SP_ << 5 | X0;  // ldur fn
        // The linked function: its code and mode straight from the link.
        mov64(e, X17, (uint64_t)(uintptr_t)link);
        ldr_x(e, X16, X17, offsetof(call_link, fn));
        cmp_x(e, X0, X16);
        uint32_t unlinked = here_bcond(e, NE);
        if (this_undefined) ldr_x(e, X4, X17, offsetof(call_link, undefined_this));
        else ldr_w(e, X3, X17, offsetof(call_link, direct));
        uint32_t linked = here_b(e);
        land(e, unlinked);
        and_x(e, X16, X0, TAG);
        put(e, 0xB5000000u | X16), to_c[to_c_n++] = (uint32_t)e->n - 1;          // cbnz: a number
        put(e, 0x37080000u | X0), to_c[to_c_n++] = (uint32_t)e->n - 1;           // tbnz #1: not a cell
        put(e, 0xB4000000u | X0), to_c[to_c_n++] = (uint32_t)e->n - 1;           // cbz: empty
        ldrb(e, X16, X0, offsetof(cell, type));
        cmp_xi(e, X16, C_OBJECT);
        to_c[to_c_n++] = here_bcond(e, NE);
        ldrh(e, X16, X0, offsetof(object, class_id));
        cmp_xi(e, X16, CL_FUNCTION);
        not_function = here_bcond(e, NE);
        ldr_x(e, X1, X0, offsetof(function, code));
        ldr_x(e, X2, X1, offsetof(code, jit));
        put(e, 0xB4000000u | X2), to_c[to_c_n++] = (uint32_t)e->n - 1;           // cbz: not compiled
        ldr_w(e, X3, X2, offsetof(jit_code, direct));
        put(e, 0x34000000u | X3), to_c[to_c_n++] = (uint32_t)e->n - 1;           // cbz w3: not direct
        ldr_w(e, X16, X2, offsetof(jit_code, arg_slots));
        cmp_xi(e, X16, n);
        to_c[to_c_n++] = here_bcond(e, LO);                                     // fewer argument slots than arguments
        str_x(e, X0, X17, offsetof(call_link, fn));                             // linked from now on
        str_x(e, X2, X17, offsetof(call_link, callee));
        str_w(e, X3, X17, offsetof(call_link, direct));
        ldr_w(e, X16, X2, offsetof(jit_code, need));
        str_w(e, X16, X17, offsetof(call_link, need));
        ldr_w(e, X16, X2, offsetof(jit_code, local_count));
        str_w(e, X16, X17, offsetof(call_link, local_count));
        ldr_x(e, X16, X2, offsetof(jit_code, direct_entry));
        str_x(e, X16, X17, offsetof(call_link, entry));
        uint32_t this_known = 0;
        if (this_undefined) {
          mov64(e, X4, cell_value(rt->global));
          mov64(e, X16, V_UNDEFINED);
          cmp_xi(e, X3, 1);
          put(e, 0x9A800000u | X4 << 16 | (uint32_t)EQ << 12 | X16 << 5 | X4);   // csel x4, x16, x4, eq
          str_x(e, X4, X17, offsetof(call_link, undefined_this));
          this_known = here_b(e);
        }
        land(e, linked);
        if (this_undefined) goto this_resolved;
        ldr_x(e, X4, SP_, 0), e->w[e->n - 1] = 0xF8400000u | ((uint32_t)(-8 * (int)(n + 2)) & 0x1FF) << 12 | SP_ << 5 | X4;  // ldur this
        // A sloppy function's this: undefined or null is the global object; an object is itself; else through C.
        cmp_xi(e, X3, 1);
        uint32_t this_done = here_bcond(e, EQ);
        cmp_xi(e, X4, (uint32_t)V_UNDEFINED);
        uint32_t global1 = here_bcond(e, EQ);
        cmp_xi(e, X4, (uint32_t)V_NULL);
        uint32_t global2 = here_bcond(e, EQ);
        and_x(e, X16, X4, TAG);
        put(e, 0xB5000000u | X16), to_c[to_c_n++] = (uint32_t)e->n - 1;
        put(e, 0x37080000u | X4), to_c[to_c_n++] = (uint32_t)e->n - 1;
        ldrb(e, X16, X4, offsetof(cell, type));
        cmp_xi(e, X16, C_OBJECT);
        to_c[to_c_n++] = here_bcond(e, NE);
        uint32_t this_done2 = here_b(e);
        land(e, global1), land(e, global2);
        mov64(e, X4, cell_value(rt->global));
        land(e, this_done), land(e, this_done2);
      this_resolved:
        if (this_undefined) land(e, this_known);
        // Room on the value stack and on the machine stack.
        // The callee's locals begin at the arguments, where the caller pushed them (as JavaScriptCore's frame
        // overlaps its caller's outgoing arguments): no copy. The caller's stack_top is kept to restore.
        sub_i(e, X5, SP_, 8 * n);
        ldr_w(e, X0 + 6, X17, offsetof(call_link, need));
        add_lsl3(e, X0 + 7, X5, X0 + 6);
        ldr_x(e, X0 + 8, RT, offsetof(runtime, stack_end));
        cmp_x(e, X0 + 7, X0 + 8);
        to_c[to_c_n++] = here_bcond(e, HI);
        ldr_x(e, X0 + 8, RT, offsetof(runtime, jit_stack_floor));
        put(e, 0xEB2063FFu | (uint32_t)(X0 + 8) << 16);                           // cmp sp, x8
        to_c[to_c_n++] = here_bcond(e, LO);
        // The frame.
        // The frame addressed from sp itself (sp is a base register for loads and stores).
        sub_i(e, SP, SP, (uint32_t)DIRECT_FRAME);
        str_pair(e, SP_, (uint32_t)DIRECT_SAVE + 16, LOCALS, (uint32_t)DIRECT_SAVE + 24, SP);
        // Paired stores where the fields are adjacent, as JavaScriptCore's call frame header is written.
        mov64(e, X16, V_UNDEFINED);
        mov_x(e, X11, X5);
        mov32(e, X12, n);
        ldr_w(e, X0 + 6, X17, offsetof(call_link, local_count));
        add_lsl3(e, X13, X5, X0 + 6);
        add_i(e, X14, SP, (uint32_t)sizeof(frame));
        str_pair(e, X0, offsetof(frame, fn), X4, offsetof(frame, this_value), SP);
        str_pair(e, X16, offsetof(frame, new_target), X11, offsetof(frame, args), SP);
        str_w(e, X12, SP, offsetof(frame, argc));
        str_x(e, X5, SP, offsetof(frame, locals));
        str_pair(e, X13, offsetof(frame, stack), X13, offsetof(frame, sp), SP);
        if (offsetof(frame, handler_count) == offsetof(frame, pc) + 4 && offsetof(frame, resume_mode) == offsetof(frame, pc) + 8 &&
            offsetof(frame, delegate_phase) == offsetof(frame, pc) + 12) {
          str_pair(e, XZR, offsetof(frame, pc), XZR, offsetof(frame, pc) + 8, SP);  // pc, handler_count, RESUME_NEXT, 0
        } else {
          str_w(e, XZR, SP, offsetof(frame, pc));
          str_w(e, XZR, SP, offsetof(frame, handler_count));
          str_w(e, XZR, SP, offsetof(frame, resume_mode));
          str_w(e, XZR, SP, offsetof(frame, delegate_phase));
        }
        str_w(e, XZR, SP, offsetof(frame, state));           // FS_RUNNING
        str_pair(e, X16, offsetof(frame, completion), X16, offsetof(frame, aux), SP);
        str_pair(e, X14, offsetof(frame, handlers), FRAME, offsetof(frame, caller), SP);
        // The arguments are the first locals already; the rest of the locals undefined (stack slots not cleared).
        add_i(e, X0 + 15, X5, 8 * n);
        uint32_t loop = (uint32_t)e->n;
        cmp_x(e, X0 + 15, X13);
        uint32_t filled = here_bcond(e, HS);
        str_post8(e, X16, X0 + 15);
        put(e, B | ((loop - (uint32_t)e->n) & 0x3FFFFFF));
        land(e, filled);
        ldr_x(e, X17, X17, offsetof(call_link, entry));
        add_i(e, FRAME, SP, 0);                                                  // mov x19, sp
        mov_x(e, SP_, X13);
        mov_x(e, LOCALS, X5);
        blr(e, X17);
        // Out: the caller's frame current again, the value stack back to the callee's locals, and this code's
        // registers reloaded.
        ldr_x(e, FRAME, SP, offsetof(frame, caller));
        put(e, 0xA9400000u | ((uint32_t)(DIRECT_SAVE + 16) / 8) << 15 | (uint32_t)LOCALS << 10 | (uint32_t)SP << 5 | (uint32_t)SP_);  // ldp x21, x22
        add_i(e, SP, SP, (uint32_t)DIRECT_FRAME);
      }
      uint32_t called = n <= 8 ? here_b(e) : 0, native_called = UINT32_MAX;
      if (not_function != UINT32_MAX) {
        // A built-in function: its C entry called from here with the arguments in place, as call() would.
        land(e, not_function);
        cmp_xi(e, X16, CL_NATIVE);
        to_c[to_c_n++] = here_bcond(e, NE);
        ldr_x(e, X0 + 8, RT, offsetof(runtime, jit_stack_floor));
        put(e, 0xEB2063FFu | (uint32_t)(X0 + 8) << 16);                         // cmp sp, x8
        to_c[to_c_n++] = here_bcond(e, LO);                                     // C's own check will throw
        mov_x(e, X4, X0);
        ldr_x(e, X1, SP_, 0), e->w[e->n - 1] = 0xF8400000u | ((uint32_t)(-8 * (int)(n + 2)) & 0x1FF) << 12 | SP_ << 5 | X1;  // ldur this
        mov32(e, X2, n);
        sub_i(e, X3, SP_, 8 * n);
        mov64(e, X5, V_UNDEFINED);
        ldr_x(e, X16, X4, offsetof(native, call));
        mov_x(e, X0, RT);
        sync_rt(e);
        blr(e, X16);
        native_called = here_b(e);
      }
      for (uint32_t i = 0; i < to_c_n; i++) land(e, to_c[i]);
      mov_x(e, X0, RT);
      mov_x(e, X1, FRAME);
      mov_x(e, X2, SP_);
      mov32(e, X0 + 3, n);
      mov64(e, X16, (uint64_t)(uintptr_t)jit_call);
      sync_rt(e);
      blr(e, X16);
      if (n <= 8) land(e, called);
      if (native_called != UINT32_MAX) land(e, native_called);
      uint32_t id = slow_open(s, P, UINT32_MAX);   // never "next": after a throw the pc is a handler's
      slow_close(s, id);
      cmp_xi(e, X0, (uint32_t)V_EXCEPTION);
      to_slow(s, EQ, id);
      sub_i(e, SP_, SP_, 8 * (n + 2));
      int rr = ralloc(s);
      mov_x(e, rr, X0);
      push_reg(s, rr);
      break;
    }
    case OP_THIS: {
      int rr = ralloc(s);
      ldr_x(e, rr, FRAME, offsetof(frame, this_value));
      push_reg(s, rr);
      break;
    }
    case OP_TO_STRING: {
      // A string stays; a small integer becomes its digits through str_from_int; anything else steps.
      vflush(s);
      uint32_t id = slow_open(s, P, N);
      ldr_x(e, X1, SP_, 0), e->w[e->n - 1] = 0xF8400000u | ((uint32_t)-8 & 0x1FF) << 12 | SP_ << 5 | X1;  // ldur x1, [sp_, #-8]
      and_x(e, X16, X1, TAG);
      uint32_t number = (uint32_t)e->n;
      put(e, 0xB5000000u | X16);                                         // cbnz x16: a number
      cb_slow(s, 0x37080000u | X1, id);                                  // tbnz #1: not a cell
      cb_slow(s, 0xB4000000u | X1, id);                                  // cbz: empty
      ldrb(e, X16, X1, offsetof(cell, type));
      cmp_xi(e, X16, C_STRING);
      to_slow(s, NE, id);
      uint32_t done = here_b(e);
      land(e, number);
      cmp_x(e, X16, TAG);
      to_slow(s, NE, id);                                                // a double
      mov_x(e, X0, RT);
      put(e, 0x93407C21u);                                               // sxtw x1, w1
      mov64(e, X16, (uint64_t)(uintptr_t)str_from_int);
      sync_rt(e);
      blr(e, X16);
      str_x(e, X0, SP_, 0), e->w[e->n - 1] = 0xF8000000u | ((uint32_t)-8 & 0x1FF) << 12 | SP_ << 5 | X0;  // stur x0, [sp_, #-8]
      land(e, done);
      slow_close(s, id);
      break;
    }
    case OP_MOD: {
      // A non-negative small integer by a positive one: udiv and msub. Anything else (a negative dividend's -0
      // included) steps.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      and_x(e, X16, ra, rb);
      and_x(e, X16, X16, TAG);
      cmp_x(e, X16, TAG);
      to_slow(s, NE, id);
      put(e, 0x7100001Fu | (uint32_t)rb << 5);                           // cmp wb, #0
      to_slow(s, LE, id);
      cb_slow(s, 0x37000000u | 31u << 19 | (uint32_t)ra, id);            // tbnz wa, #31
      int rr = ralloc(s);
      put(e, 0x1AC00800u | (uint32_t)rb << 16 | (uint32_t)ra << 5 | X16);                       // udiv w16, wa, wb
      put(e, 0x1B008000u | (uint32_t)rb << 16 | (uint32_t)ra << 10 | X16 << 5 | (uint32_t)rr);  // msub wrr, w16, wb, wa
      orr_x(e, rr, rr, TAG);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_DIV: {
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      int rr = ralloc(s);
      number_to_d(s, 0, ra, id);
      number_to_d(s, 1, rb, id);
      put(e, 0x1E611800u);                                                 // fdiv d0, d0, d1
      number_from_d0(e, rr);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR: case OP_SHL: case OP_SAR: case OP_SHR: case OP_MUL: {
      // Both small integers: the 32-bit operation, tagged. MUL falls through to FP64 for doubles/overflow.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      if (o == OP_MUL) {
        and_x(e, X16, ra, rb);
        and_x(e, X16, X16, TAG);
        cmp_x(e, X16, TAG);
        to_slow(s, NE, id);
        int rr = ralloc(s);
        put(e, 0x9B207C00u | (uint32_t)rb << 16 | (uint32_t)ra << 5 | (uint32_t)rr);   // smull rr, wa, wb
        put(e, 0xEB20C01Fu | (uint32_t)rr << 16 | (uint32_t)rr << 5);                   // cmp rr, wrr, sxtw
        to_slow(s, NE, id);
        uint32_t nonzero = (uint32_t)e->n;
        put(e, 0x35000000u | (uint32_t)rr);                                              // cbnz wrr
        put(e, 0x2A000000u | (uint32_t)rb << 16 | (uint32_t)ra << 5 | X16);              // orr w16, wa, wb
        cb_slow(s, 0x37000000u | 31u << 19 | X16, id);                                   // tbnz w16, #31: -0
        land(e, nonzero);
        put(e, 0x2A0003E0u | (uint32_t)rr << 16 | (uint32_t)rr);                         // mov wrr, wrr
        orr_x(e, rr, rr, TAG);
        vpop(s), vpop(s);
        push_reg(s, rr);
        slow *sl = &s->slows[id];
        sl->fp_op = OP_MUL, sl->ra = (uint8_t)ra, sl->rb = (uint8_t)rb, sl->rr = (uint8_t)rr;
        slow_close(s, id);
        break;
      }
      and_x(e, X16, ra, rb);
      and_x(e, X16, X16, TAG);
      cmp_x(e, X16, TAG);
      to_slow(s, NE, id);
      int rr = ralloc(s);
      uint32_t base = o == OP_BIT_AND ? 0x0A000000u : o == OP_BIT_OR ? 0x2A000000u : o == OP_BIT_XOR ? 0x4A000000u :
                      o == OP_SHL ? 0x1AC02000u : o == OP_SAR ? 0x1AC02800u : 0x1AC02400u;
      put(e, base | (uint32_t)rb << 16 | (uint32_t)ra << 5 | (uint32_t)rr);
      if (o == OP_SHR) cb_slow(s, 0x37000000u | 31u << 19 | (uint32_t)rr, id);           // tbnz wrr, #31
      orr_x(e, rr, rr, TAG);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_SET_FIELD: {
      // An own data property of the cached shape: a store into its slot. The value stays on the stack.
      inline_cache *ic = &c->caches[rd32_at(arg + 4)];
      pull(s, 2);
      int ro = to_reg(s, s->vn - 2), rv = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_object(s, ro, id);
      int t = ralloc(s);
      uint32_t generic = UINT32_MAX, fast_done = UINT32_MAX;
      if (ic->shape && !ic->to && ic->slot < 4096) {
        // The cached shape and slot as immediates, as for GET_FIELD; anything else tries the cache as it stands.
        hold(s, ic->shape);
        ldr_x(e, X16, ro, offsetof(object, shape));
        mov64(e, X17, (uint64_t)(uintptr_t)ic->shape);
        cmp_x(e, X16, X17);
        generic = here_bcond(e, NE);
        ldr_x(e, t, ro, offsetof(object, slots));
        str_x(e, rv, t, 8 * ic->slot);
        fast_done = here_b(e);
        land(e, generic);
      }
      mov64(e, X17, (uint64_t)(uintptr_t)ic);
      ldr_x(e, X16, ro, offsetof(object, shape));
      ldr_x(e, t, X17, offsetof(inline_cache, shape));
      cmp_x(e, X16, t);
      to_slow(s, NE, id);
      ldr_w(e, X16, X17, offsetof(inline_cache, slot));
      ldr_x(e, t, ro, offsetof(object, slots));
      put(e, 0xF8207800u | X16 << 16 | (uint32_t)t << 5 | (uint32_t)rv);  // str rv, [t, x16, lsl #3]
      if (fast_done != UINT32_MAX) land(e, fast_done);
      s->used &= ~(1u << t);
      ventry value_entry = s->v[s->vn - 1];
      vpop(s), vpop(s);
      s->used |= 1u << value_entry.reg;
      vpush(s, value_entry);
      slow_close(s, id);
      break;
    }
    case OP_NEW_OBJECT: case OP_NEW_ARRAY: {
      // Straight to the allocator: the stack written out first, since a collection may run.
      uint32_t n = o == OP_NEW_ARRAY ? rd32_at(arg) : 0;
      if (8 * n > 4095) { stepped = true; break; }
      vflush(s);
      mov_x(e, X0, RT);
      if (o == OP_NEW_OBJECT) {
        mov64(e, X16, (uint64_t)(uintptr_t)obj_new);
      } else {
        sub_i(e, X1, SP_, 8 * n);
        mov32(e, X2, n);
        mov64(e, X16, (uint64_t)(uintptr_t)array_from);
      }
      sync_rt(e);
      blr(e, X16);
      if (n) sub_i(e, SP_, SP_, 8 * n);
      int rr = ralloc(s);
      mov_x(e, rr, X0);
      push_reg(s, rr);
      break;
    }
    case OP_DEFINE_FIELD: {
      // The site's transition: an object of the cached shape gains the property at the cached slot.
      inline_cache *ic = &c->caches[rd32_at(arg + 4)];
      pull(s, 2);
      int ro = to_reg(s, s->vn - 2), rv = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      int t = ralloc(s);
      mov64(e, X17, (uint64_t)(uintptr_t)ic);
      ldr_x(e, X16, ro, offsetof(object, shape));
      ldr_x(e, t, X17, offsetof(inline_cache, shape));
      cmp_x(e, X16, t);
      to_slow(s, NE, id);
      ldr_x(e, X16, X17, offsetof(inline_cache, to));
      cb_slow(s, 0xB4000000u | X16, id);                              // cbz: no transition cached
      ldr_w(e, t, X17, offsetof(inline_cache, slot));
      ldr_w(e, X17, ro, offsetof(object, slot_capacity));
      cmp_w(e, t, X17);
      to_slow(s, HS, id);
      ldr_x(e, X17, ro, offsetof(object, slots));
      put(e, 0xF8207800u | (uint32_t)t << 16 | X17 << 5 | (uint32_t)rv);  // str rv, [x17, t, lsl #3]
      str_x(e, X16, ro, offsetof(object, shape));
      s->used &= ~(1u << t);
      vpop(s);
      slow_close(s, id);
      break;
    }
    case OP_RETURN:
      pull(s, 1);
      load_entry(e, &s->v[s->vn - 1], X0);
      b_to(e, TO_EXIT, 0);
      vdead(s);
      break;
    case OP_RETURN_UNDEFINED:
      mov64(e, X0, V_UNDEFINED);
      b_to(e, TO_EXIT, 0);
      vdead(s);
      break;
    default:
      stepped = true;
      break;
    }
    if (stepped) {
      if (dump) fprintf(stderr, "      (through interp_step)\n");
      vflush(s);
      emit_step(e, P, N);
    }
    P = N;
  }
  e->cell[c->length] = (uint32_t)e->n;
  put(e, 0xD4200000u);  // brk #0: compiled code never runs past its last instruction

  // The slow stubs, out of line.
  for (size_t i = 0; i < s->slow_n; i++) {
    slow *x = &s->slows[i];
    x->at = (uint32_t)e->n;
    if (x->fp_op) {
      // Out-of-line FP64 path for ADD/SUB/MUL: zero hot-path bloat, handles doubles & int32 overflow natively.
      uint32_t not_num1 = UINT32_MAX, not_num2 = UINT32_MAX;
      put(e, 0xD371FC10u | ((uint32_t)x->ra << 5));                              // lsr x16, xra, #49
      not_num1 = (uint32_t)e->n; put(e, 0xB4000000u | X16);                      // cbz x16, step
      if (!x->has_k) {
        put(e, 0xD371FC10u | ((uint32_t)x->rb << 5));                            // lsr x16, xrb, #49
        not_num2 = (uint32_t)e->n; put(e, 0xB4000000u | X16);                    // cbz x16, step
      }
      cmp_x(e, x->ra, TAG);
      uint32_t a_dbl = here_bcond(e, LO);
      put(e, 0x1E620000u | ((uint32_t)x->ra << 5) | 0u);                         // scvtf d0, wra
      uint32_t a_ok = here_b(e);
      land(e, a_dbl);
      put(e, 0xD2E00050u);                                                       // mov x16, #DOUBLE_OFFSET
      put(e, 0xCB100010u | ((uint32_t)x->ra << 5));                              // sub x16, xra, x16
      put(e, 0x9E670200u);                                                       // fmov d0, x16
      land(e, a_ok);
      if (x->has_k) {
        mov32(e, X17, x->k);
        put(e, 0x1E620221u);                                                     // scvtf d1, w17
      } else {
        cmp_x(e, x->rb, TAG);
        uint32_t b_dbl = here_bcond(e, LO);
        put(e, 0x1E620001u | ((uint32_t)x->rb << 5));                            // scvtf d1, wrb
        uint32_t b_ok = here_b(e);
        land(e, b_dbl);
        put(e, 0xD2E00050u);
        put(e, 0xCB100010u | ((uint32_t)x->rb << 5));
        put(e, 0x9E670201u);                                                     // fmov d1, x16
        land(e, b_ok);
      }
      put(e, x->fp_op == OP_ADD ? 0x1E612800u : x->fp_op == OP_SUB ? 0x1E613800u : 0x1E610800u);
      number_from_d0(e, x->rr);
      if (target[x->next]) write_out(e, x->post, x->post_n);
      b_to(e, TO_CELL, x->next);
      land(e, not_num1);
      if (not_num2 != UINT32_MAX) land(e, not_num2);
    }
    write_out(e, x->pre, x->pre_n);
    call_step(e, x->pc);
    if (x->next == UINT32_MAX) { dispatch(e); continue; }  // a throw: on at the handler's pc
    mov32(e, X10, x->next);
    cmp_w(e, X9, X10);
    uint32_t elsewhere = here_bcond(e, NE);
    // The next cell takes the stack in registers, unless it is a jump target: there it is all in the frame.
    uint32_t post_n = target[x->next] ? 0 : x->post_n;
    if (post_n) sub_i(e, SP_, SP_, 8 * post_n);
    for (uint32_t j = 0; j < post_n; j++) if (x->post[j].kind == VK_REG) ldr_x(e, x->post[j].reg, SP_, 8 * j);
    b_to(e, TO_CELL, x->next);
    land(e, elsewhere);
    dispatch(e);
  }

  bool refused = false;
  // The constant pool, 8-byte aligned (the code starts 16-byte aligned), each value once.
  if (e->lit_n) {
    if (e->n & 1) put(e, 0xD503201Fu);           // nop
    uint32_t base = (uint32_t)e->n, unique = 0;
    uint64_t *vals = malloc(e->lit_n * sizeof *vals);
    if (!vals) abort();
    for (size_t i = 0; i < e->lit_n && !refused; i++) {
      uint32_t k = 0;
      if (e->lit_n <= 4096) while (k < unique && vals[k] != e->lit[i]) k++;
      else k = unique;
      if (k == unique) vals[unique++] = e->lit[i];
      int64_t d = (int64_t)(base + 2 * k) - (int64_t)e->lit_at[i];
      if (d >= (1 << 18)) refused = true;
      else e->w[e->lit_at[i]] |= ((uint32_t)d & 0x7FFFF) << 5;
    }
    for (uint32_t k = 0; k < unique; k++) put(e, (uint32_t)vals[k]), put(e, (uint32_t)(vals[k] >> 32));
    free(vals);
  }
  for (size_t i = 0; i < e->fix_n && !refused; i++) {
    fixup *x = &e->fix[i];
    uint32_t to = x->kind == TO_EXIT ? e->exit : x->kind == TO_SLOW ? s->slows[x->target].at : e->cell[x->target];
    int64_t d = (int64_t)to - (int64_t)x->at;
    uint32_t w = e->w[x->at];
    if ((w & 0xFC000000u) == B) e->w[x->at] = B | ((uint32_t)d & 0x3FFFFFF);
    else if ((w & 0x7E000000u) == 0x36000000u) {  // tbz/tbnz: 14 bits
      if (d < -(1 << 13) || d >= (1 << 13)) refused = true;
      else e->w[x->at] = w | ((uint32_t)d & 0x3FFF) << 5;
    } else {                                        // b.cond, cbz/cbnz: 19 bits
      if (d < -(1 << 18) || d >= (1 << 18)) refused = true;
      else e->w[x->at] = w | ((uint32_t)d & 0x7FFFF) << 5;
    }
  }

  jit_code *j = NULL;
  uint8_t *at = refused ? NULL : place(e->w, e->n);
  compiled_bytes = 4 * e->n;
  if (!at) {
    free(table), free(s->links), free(s->held);
  } else {
    if (!(j = calloc(1, sizeof *j))) abort();
    j->table = table;
    j->links = s->links, j->link_count = s->link_n;
    j->held = s->held, j->held_n = s->held_n;
    for (uint32_t P = 0; P < c->length; P += 1 + operand_bytes[bytes[P]])
      table[P] = (uint64_t)(uintptr_t)(at + 4 * (size_t)e->cell[P]);
    j->entry = at, j->length = c->length, j->start = (void *)(uintptr_t)table[0];
    j->direct_entry = at + 4 * (size_t)direct_entry;
    if (!(c->flags & (CODE_CLASS_CTOR | CODE_GENERATOR | CODE_ASYNC)) && c->handler_depth <= DIRECT_HANDLERS)
      j->direct = (c->flags & (CODE_STRICT | CODE_ARROW)) ? 1 : 2;
    j->arg_slots = c->arg_slots, j->local_count = c->local_count, j->need = c->local_count + c->stack_size;
  }
  for (size_t i = 0; i < s->slow_n; i++) free(s->slows[i].pre), free(s->slows[i].post);
  free(s->slows), free(s->v), free(target), free(e->w), free(e->fix), free(e->cell), free(e->lit), free(e->lit_at);
  (void)rt;
  return j;
}


// VEX_JIT_STATS=1: at exit, to stderr, what the JIT compiled and how long compiling took.
static int stats = -1;
static uint64_t stat_ns, stat_bytecode, stat_machine, stat_functions, stat_refused;
static void print_stats(void) {
  fprintf(stderr, "jit: %llu functions compiled (%llu refused), %llu bytes of bytecode to %llu of machine code, %.3f ms\n",
          (unsigned long long)stat_functions, (unsigned long long)stat_refused, (unsigned long long)stat_bytecode,
          (unsigned long long)stat_machine, stat_ns / 1e6);
}

bool jit_ready(runtime *rt, code *c, bool loop) {
  if (c->jit) return true;
  if (c->jit_refused || (c->flags & (CODE_GENERATOR | CODE_ASYNC))) return false;
  int m = mode();
  if (!m) return false;
  c->heat++;
  if (m == 1 && c->heat < (loop ? 200u : 2u)) return false;
  if (stats < 0) {
    stats = getenv("VEX_JIT_STATS") != NULL;
    if (stats) atexit(print_stats);
  }
  struct timespec t0, t1;
  if (stats) timespec_get(&t0, TIME_UTC);
  c->jit = compile(rt, c);
  if (stats) {
    timespec_get(&t1, TIME_UTC);
    stat_ns += (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000000u + (uint64_t)t1.tv_nsec - (uint64_t)t0.tv_nsec;
    stat_bytecode += c->length;
    if (c->jit) stat_functions++, stat_machine += compiled_bytes; else stat_refused++;
  }
  if (!c->jit) c->jit_refused = true;
  return c->jit != NULL;
}

// From C into compiled code: the C callee-saved registers saved once, the runtime and the tag set, the code's
// entry called with the frame and the cell to start at.
typedef value (*trampoline_fn)(runtime *rt, frame *f, void *cell, void *entry);
static trampoline_fn trampoline;

static trampoline_fn make_trampoline(void) {
  emitter t = { 0 };
  put(&t, 0xA9BA7BFDu);                          // stp x29, x30, [sp, #-96]!
  put(&t, 0x910003FDu);                          // mov x29, sp
  put(&t, 0xA90153F3u);                          // stp x19, x20, [sp, #16]
  put(&t, 0xA9025BF5u);                          // stp x21, x22, [sp, #32]
  put(&t, 0xA90363F7u);                          // stp x23, x24, [sp, #48]
  put(&t, 0xA9046BF9u);                          // stp x25, x26, [sp, #64]
  mov_x(&t, RT, X0);
  mov64(&t, TAG, TAG_NUMBER);
  blr(&t, X3);
  put(&t, 0xA9446BF9u);                          // ldp x25, x26, [sp, #64]
  put(&t, 0xA94363F7u);                          // ldp x23, x24, [sp, #48]
  put(&t, 0xA9425BF5u);                          // ldp x21, x22, [sp, #32]
  put(&t, 0xA94153F3u);                          // ldp x19, x20, [sp, #16]
  put(&t, 0xA8C67BFDu);                          // ldp x29, x30, [sp], #96
  put(&t, 0xD65F03C0u);                          // ret
  void *at = place(t.w, t.n);
  free(t.w);
  if (!at) abort();
  return (trampoline_fn)at;
}

value jit_run(runtime *rt, frame *f) {
  jit_code *j = f->fn->code->jit;
  if (!trampoline) trampoline = make_trampoline();
  return trampoline(rt, f, (void *)(uintptr_t)j->table[f->pc], j->entry);
}

void jit_free(code *c) {
  jit_code *j = c->jit;
  if (!j) return;
  // The cells stay in their chunk: code is compiled once per function source, so the chunk is not reclaimed.
  free(j->table), free(j->links), free(j->held), free(j);
  c->jit = NULL;
}

void jit_mark(runtime *rt, code *c) {
  jit_code *j = c->jit;
  if (j) for (uint32_t i = 0; i < j->held_n; i++) gc_mark_cell(rt, j->held[i]);
}

void jit_sweep(code *c) {
  jit_code *j = c->jit;
  if (!j) return;
  for (uint32_t i = 0; i < j->link_count; i++)
    if (j->links[i].fn && !j->links[i].fn->o.h.marked) j->links[i].fn = NULL, j->links[i].callee = NULL;
}

#elif !defined(__x86_64__) && !defined(_M_X64)  // x86-64: jit_x64.c

bool jit_ready(runtime *rt, code *c, bool loop) { (void)rt, (void)c, (void)loop, (void)mode; return false; }
value jit_run(runtime *rt, frame *f) { return interpret(rt, f); }
void *jit_place(const uint32_t *words, size_t count) { (void)words, (void)count; return NULL; }
void jit_free(code *c) { (void)c; }
void jit_sweep(code *c) { (void)c; }
void jit_mark(runtime *rt, code *c) { (void)rt, (void)c; }

#endif
