// The baseline JIT for x86-64, the same design as jit.c's for arm64: each bytecode instruction becomes a cell of machine
// code, the cells are laid end to end with their branches patched, the page is made executable, and the code is
// entered directly. A cell does its instruction itself (locals, constants, the stack, integer arithmetic and
// comparison, jumps, returns, fields and globals through their inline caches, dense array and Uint8Array elements,
// calls) with a guard that falls to a slow stub out of line, or calls interp_step for exactly that one instruction.
// Frames are the interpreter's own, so the two hand a frame back and forth at any instruction.
//
// One file for both calling conventions: System V (macOS, Linux) and Windows x64, which differ in the argument
// registers, the 32 bytes of shadow space a callee may use, and rsi and rdi being the callee's to keep on Windows.
// Compiled code calls C only with the stack written out to the frame, so no value is held in a register across a
// call, and every entry reserves the space a C call needs: 32 bytes of shadow space and two stack arguments.
//
// Registers. Pinned, callee-saved in both conventions: rbx the frame, r12 the runtime, r13 the frame's sp, r14 its
// locals, r15 the number tag. r10 and r11 are scratch (r11 also holds the pc after a step). rax, rcx, rdx, rsi, rdi,
// r8, r9 and rbp hold the stack's values within straight-line code. Branches are all rel32, so nothing is out of
// range and no compile is refused for distance.
//
// VEX_JIT=0 turns it off; VEX_JIT=all compiles every eligible function at its first call.
#if defined(__x86_64__) || defined(_M_X64)
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "engine.h"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define WIN64_ABI 1
#else
#include <sys/mman.h>
#define WIN64_ABI 0
#endif

static int jit_mode = -1;  // 0 off, 1 on, 2 all

static int mode(void) {
  if (jit_mode < 0) {
    const char *e = getenv("VEX_JIT");
    jit_mode = e && !strcmp(e, "0") ? 0 : e && !strcmp(e, "all") ? 2 : 1;
  }
  return jit_mode;
}

typedef struct jit_code {
  void *entry;           // value entry: rbx the frame, r10 the cell to start at, r12 and r15 already set
  uint64_t *table;       // pc → address of its cell; 0 between instructions
  uint32_t length;
  // For a direct call from compiled code: 0 none (the call goes through C), 1 this as given, 2 sloppy this
  // (undefined and null become the global object); and the frame's sizes.
  uint32_t direct, arg_slots, local_count, need;
  void *start;              // the first cell
  void *direct_entry;       // entry for a direct call: frame, sp and locals in rbx, r13 and r14
  struct call_link *links;  // one per CALL: the function it last entered directly
  uint32_t link_count;
  cell **held;              // what the code compares against as immediates: marked with the code
  uint32_t held_n;
} jit_code;

// A call site's link to the function it last entered: a hit is one compare. The collector clears a link whose
// function died (jit_sweep), so a reused address never matches.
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

// ---- Executable memory: chunks mapped once, written while not executable, then made executable. x86 keeps its
// instruction cache coherent with stores; Windows is told anyway, as its documentation asks.
static uint8_t *chunk;
static size_t chunk_size, chunk_used;

static void *place(const uint8_t *code_bytes, size_t bytes) {
  size_t need = (bytes + 15) & ~(size_t)15;
  if (!chunk || chunk_used + need > chunk_size) {
    size_t size = need > (4u << 20) ? (need + 0xFFFF) & ~(size_t)0xFFFF : (4u << 20);
#if WIN64_ABI
    void *m = VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!m) return NULL;
#else
    void *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED) return NULL;
#endif
    chunk = m, chunk_size = size, chunk_used = 0;
  }
  uint8_t *at = chunk + chunk_used;
#if WIN64_ABI
  DWORD old;
  VirtualProtect(chunk, chunk_size, PAGE_READWRITE, &old);
  memcpy(at, code_bytes, bytes);
  VirtualProtect(chunk, chunk_size, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), at, bytes);
#else
  mprotect(chunk, chunk_size, PROT_READ | PROT_WRITE);
  memcpy(at, code_bytes, bytes);
  mprotect(chunk, chunk_size, PROT_READ | PROT_EXEC);
#endif
  chunk_used += need;
  return at;
}

// ---- Registers and condition codes.
enum { RAX = 0, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { FRAME = RBX, RT = R12, SP_ = R13, LOCALS = R14, TAG = R15, S0 = R10, S1 = R11, PCR = R11 };
enum { CC_O = 0, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };
#if WIN64_ABI
enum { A0 = RCX, A1 = RDX, A2 = R8, A3 = R9 };
#define SHADOW 32u
#else
enum { A0 = RDI, A1 = RSI, A2 = RDX, A3 = RCX, A4 = R8, A5 = R9 };
#define SHADOW 0u
#endif
// Every entry's own stack: shadow space, two stack arguments (Windows' fifth and sixth) and the pad that keeps rsp
// 16-byte aligned at each call it makes (an entry is called with rsp 8 past a multiple of 16).
#define RESERVE 56u

// The registers that hold stack values, in the order they are taken.
static const int value_regs[] = { RSI, RDI, R8, R9, RBP, RDX, RCX, RAX };
#define VALUE_REGS 8

typedef struct { uint32_t at; int kind; uint32_t target; } fixup;  // at: the rel32's offset
enum { TO_CELL, TO_EXIT, TO_SLOW, TO_COLD, TO_AT };  // TO_COLD: an offset in the cold code; TO_AT: in the main code

typedef struct {
  uint8_t *b;
  size_t n, cap;
  fixup *fix;
  size_t fix_n, fix_cap;
  uint32_t *cell;        // pc → byte offset of its cell
  uint32_t exit;         // byte offset of the exit
  uint64_t table;        // the pc → cell table's address, a constant of the code
  const value *consts;   // the code's constants: never rewritten after compiling, and the collector moves nothing
  uint32_t need;         // local_count + stack_size: the frame's extent on the value stack
} emitter;

static void sync_rt(emitter *e);

static void byte(emitter *e, uint8_t v) {
  if (e->n == e->cap) {
    e->cap = e->cap ? e->cap * 2 : 4096;
    e->b = realloc(e->b, e->cap);
    if (!e->b) abort();
  }
  e->b[e->n++] = v;
}
static void i32(emitter *e, uint32_t v) { for (int k = 0; k < 4; k++) byte(e, (uint8_t)(v >> (8 * k))); }
static void i64(emitter *e, uint64_t v) { for (int k = 0; k < 8; k++) byte(e, (uint8_t)(v >> (8 * k))); }
static bool fits8(int64_t v) { return v >= -128 && v <= 127; }
static bool fits32(int64_t v) { return v >= INT32_MIN && v <= INT32_MAX; }

// ---- The encoder. reg is a register or an opcode extension; a memory operand is [base + index*scale + disp], with
// index -1 for none. force_rex makes spl, bpl, sil and dil the byte registers (not ah, ch, dh, bh).
static void op_mem(emitter *e, int w, bool force_rex, const uint8_t *opc, int opn, int reg, int base, int index, int scale,
                   int32_t disp) {
  int rex = (w ? 8 : 0) | ((reg >> 3) & 1) << 2 | (index >= 0 ? ((index >> 3) & 1) << 1 : 0) | ((base >> 3) & 1);
  if (rex || force_rex) byte(e, (uint8_t)(0x40 | rex));
  for (int k = 0; k < opn; k++) byte(e, opc[k]);
  int mod = disp == 0 && (base & 7) != RBP ? 0 : fits8(disp) ? 1 : 2;
  if (index < 0 && (base & 7) != RSP) {
    byte(e, (uint8_t)(mod << 6 | (reg & 7) << 3 | (base & 7)));
  } else {
    byte(e, (uint8_t)(mod << 6 | (reg & 7) << 3 | 4));
    int sc = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
    byte(e, (uint8_t)(sc << 6 | (index < 0 ? 4 : (index & 7)) << 3 | (base & 7)));
  }
  if (mod == 1) byte(e, (uint8_t)(int8_t)disp);
  else if (mod == 2) i32(e, (uint32_t)disp);
}
static void op_rr(emitter *e, int w, bool force_rex, const uint8_t *opc, int opn, int reg, int rm) {
  int rex = (w ? 8 : 0) | ((reg >> 3) & 1) << 2 | ((rm >> 3) & 1);
  if (rex || force_rex) byte(e, (uint8_t)(0x40 | rex));
  for (int k = 0; k < opn; k++) byte(e, opc[k]);
  byte(e, (uint8_t)(0xC0 | (reg & 7) << 3 | (rm & 7)));
}
#define OPC(...) (const uint8_t[]){ __VA_ARGS__ }, (int)sizeof((const uint8_t[]){ __VA_ARGS__ })

// Loads and stores.
static void ld64(emitter *e, int d, int base, int32_t disp) { op_mem(e, 1, false, OPC(0x8B), d, base, -1, 0, disp); }
static void st64(emitter *e, int s, int base, int32_t disp) { op_mem(e, 1, false, OPC(0x89), s, base, -1, 0, disp); }
static void ld32(emitter *e, int d, int base, int32_t disp) { op_mem(e, 0, false, OPC(0x8B), d, base, -1, 0, disp); }
static void st32(emitter *e, int s, int base, int32_t disp) { op_mem(e, 0, false, OPC(0x89), s, base, -1, 0, disp); }
static void ld8(emitter *e, int d, int base, int32_t disp) { op_mem(e, 0, false, OPC(0x0F, 0xB6), d, base, -1, 0, disp); }
static void ld16(emitter *e, int d, int base, int32_t disp) { op_mem(e, 0, false, OPC(0x0F, 0xB7), d, base, -1, 0, disp); }
static void st32i(emitter *e, int base, int32_t disp, uint32_t imm) { op_mem(e, 0, false, OPC(0xC7), 0, base, -1, 0, disp); i32(e, imm); }
static void ld64x(emitter *e, int d, int base, int index) { op_mem(e, 1, false, OPC(0x8B), d, base, index, 8, 0); }
static void st64x(emitter *e, int s, int base, int index) { op_mem(e, 1, false, OPC(0x89), s, base, index, 8, 0); }
static void ld8x(emitter *e, int d, int base, int index) { op_mem(e, 0, false, OPC(0x0F, 0xB6), d, base, index, 1, 0); }
static void st8x(emitter *e, int s, int base, int index) { op_mem(e, 0, true, OPC(0x88), s, base, index, 1, 0); }
static void add64m(emitter *e, int d, int base, int32_t disp) { op_mem(e, 1, false, OPC(0x03), d, base, -1, 0, disp); }
static void sub64m(emitter *e, int d, int base, int32_t disp) { op_mem(e, 1, false, OPC(0x2B), d, base, -1, 0, disp); }
static void cmp64m(emitter *e, int r, int base, int32_t disp) { op_mem(e, 1, false, OPC(0x3B), r, base, -1, 0, disp); }
static void cmp32mi(emitter *e, int base, int32_t disp, uint32_t imm) { op_mem(e, 0, false, OPC(0x81), 7, base, -1, 0, disp); i32(e, imm); }
static void lea(emitter *e, int d, int base, int32_t disp) { op_mem(e, 1, false, OPC(0x8D), d, base, -1, 0, disp); }
static void lea32(emitter *e, int d, int base, int32_t disp) { op_mem(e, 0, false, OPC(0x8D), d, base, -1, 0, disp); }
static void lea_x(emitter *e, int d, int base, int index, int scale, int32_t disp) { op_mem(e, 1, false, OPC(0x8D), d, base, index, scale, disp); }

// Register to register. ALU opcodes in their r/m, reg form.
enum { ADD = 0x01, OR = 0x09, AND = 0x21, SUB = 0x29, XOR = 0x31, CMP = 0x39, TEST = 0x85, MOV = 0x89 };
static void alu(emitter *e, int op, int w, int d, int s) { op_rr(e, w, false, (const uint8_t[]){ (uint8_t)op }, 1, s, d); }
static void mov(emitter *e, int d, int s) { if (d != s) alu(e, MOV, 1, d, s); }
static void mov32r(emitter *e, int d, int s) { alu(e, MOV, 0, d, s); }  // zero-extends: the low 32 bits alone
// ALU with an immediate: extension 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp.
static void alu_i(emitter *e, int ext, int w, int d, int32_t imm) {
  if (fits8(imm)) { op_rr(e, w, false, OPC(0x83), ext, d); byte(e, (uint8_t)(int8_t)imm); }
  else { op_rr(e, w, false, OPC(0x81), ext, d); i32(e, (uint32_t)imm); }
}
enum { I_ADD = 0, I_OR = 1, I_AND = 4, I_SUB = 5, I_XOR = 6, I_CMP = 7 };
static void cmp_i(emitter *e, int r, uint32_t imm) { alu_i(e, I_CMP, 1, r, (int32_t)imm); }
static void cmp32_i(emitter *e, int r, uint32_t imm) { alu_i(e, I_CMP, 0, r, (int32_t)imm); }
static void test_i(emitter *e, int w, int r, uint32_t imm) { op_rr(e, w, false, OPC(0xF7), 0, r); i32(e, imm); }
// Without the flags (mov never sets them): a 32-bit move zero-extends, a sign-extended 32-bit one, or the whole 64.
static void mov_i(emitter *e, int d, uint64_t v) {
  if (v <= 0xFFFFFFFFull) {
    if (d >= 8) byte(e, 0x41);
    byte(e, (uint8_t)(0xB8 | (d & 7)));
    i32(e, (uint32_t)v);
  } else if (fits32((int64_t)v)) {
    op_rr(e, 1, false, OPC(0xC7), 0, d);
    i32(e, (uint32_t)v);
  } else {
    byte(e, (uint8_t)(0x48 | (d >> 3)));
    byte(e, (uint8_t)(0xB8 | (d & 7)));
    i64(e, v);
  }
}
static void setcc(emitter *e, int cc, int r) { op_rr(e, 0, r >= 4, (const uint8_t[]){ 0x0F, (uint8_t)(0x90 | cc) }, 2, 0, r); }
static void movzx8(emitter *e, int d, int s) { op_rr(e, 0, s >= 4, OPC(0x0F, 0xB6), d, s); }
static void cmov(emitter *e, int cc, int d, int s) { op_rr(e, 1, false, (const uint8_t[]){ 0x0F, (uint8_t)(0x40 | cc) }, 2, d, s); }
static void movsxd(emitter *e, int d, int s) { op_rr(e, 1, false, OPC(0x63), d, s); }
static void imul64(emitter *e, int d, int s) { op_rr(e, 1, false, OPC(0x0F, 0xAF), d, s); }
static void imul_i(emitter *e, int d, int s, int32_t imm) { op_rr(e, 1, false, OPC(0x69), d, s); i32(e, (uint32_t)imm); }
static void shift_cl32(emitter *e, int ext, int r) { op_rr(e, 0, false, OPC(0xD3), ext, r); }  // 4 shl, 5 shr, 7 sar
// BMI2's shifts, 32-bit: d = s shifted by c (masked to 31), the flags untouched. VEX.LZ.0F38.W0 F7, the prefix in pp:
// 66 shlx, F3 sarx, F2 shrx.
static void shiftx32(emitter *e, int pp, int d, int src, int c) {
  byte(e, 0xC4);
  byte(e, (uint8_t)((!(d & 8)) << 7 | 1 << 6 | (!(src & 8)) << 5 | 0x02));
  byte(e, (uint8_t)((~c & 15) << 3 | pp));
  byte(e, 0xF7);
  byte(e, (uint8_t)(0xC0 | (d & 7) << 3 | (src & 7)));
}
enum { PP_66 = 1, PP_F3 = 2, PP_F2 = 3 };
// The processor's extensions past SSE2 (simd_x64.c).
unsigned x64_features(void);
enum { X64_AVX2 = 1, X64_BMI2 = 2, X64_LZCNT = 4, X64_POPCNT = 8 };
static void shr64_i(emitter *e, int r, uint8_t k) { op_rr(e, 1, false, OPC(0xC1), 5, r); byte(e, k); }
static void div32(emitter *e, int r) { op_rr(e, 0, false, OPC(0xF7), 6, r); }
static void push(emitter *e, int r) { if (r >= 8) byte(e, 0x41); byte(e, (uint8_t)(0x50 | (r & 7))); }
static void pop_r(emitter *e, int r) { if (r >= 8) byte(e, 0x41); byte(e, (uint8_t)(0x58 | (r & 7))); }
static void call_r(emitter *e, int r) { op_rr(e, 0, false, OPC(0xFF), 2, r); }
static void jmp_r(emitter *e, int r) { op_rr(e, 0, false, OPC(0xFF), 4, r); }
static void ret(emitter *e) { byte(e, 0xC3); }

// SSE2, for doubles: xmm0 and xmm1 only, scratch in both conventions and never live across anything. A mandatory
// prefix (66, F2, F3) goes before the REX byte.
static void sse_rr(emitter *e, uint8_t pre, int w, uint8_t op, int reg, int rm) {
  byte(e, pre);
  op_rr(e, w, false, (const uint8_t[]){ 0x0F, op }, 2, reg, rm);
}
static void sse_mem(emitter *e, uint8_t pre, int w, uint8_t op, int reg, int base, int index, int scale) {
  byte(e, pre);
  op_mem(e, w, false, (const uint8_t[]){ 0x0F, op }, 2, reg, base, index, scale, 0);
}
static void movq_xr(emitter *e, int x, int r) { sse_rr(e, 0x66, 1, 0x6E, x, r); }      // xmm ← r64
static void movq_rx(emitter *e, int r, int x) { sse_rr(e, 0x66, 1, 0x7E, x, r); }      // r64 ← xmm
static void cvtsi2sd(emitter *e, int x, int r) { sse_rr(e, 0xF2, 0, 0x2A, x, r); }    // from an int32
static void cvtsi2sd64(emitter *e, int x, int r) { sse_rr(e, 0xF2, 1, 0x2A, x, r); }  // from an int64
static void cvttsd2si(emitter *e, int r, int x) { sse_rr(e, 0xF2, 0, 0x2C, r, x); }   // to an int32, truncated
static void ucomisd(emitter *e, int a, int b) { sse_rr(e, 0x66, 0, 0x2E, a, b); }
enum { SD_ADD = 0x58, SD_MUL = 0x59, SD_SUB = 0x5C, SD_DIV = 0x5E };
static void sd_op(emitter *e, uint8_t op, int a, int b) { sse_rr(e, 0xF2, 0, op, a, b); }

// Branches: rel32, patched when their target is known.
static void fix_add(emitter *e, int kind, uint32_t target) {
  if (e->fix_n == e->fix_cap) {
    e->fix_cap = e->fix_cap ? e->fix_cap * 2 : 256;
    e->fix = realloc(e->fix, e->fix_cap * sizeof *e->fix);
    if (!e->fix) abort();
  }
  e->fix[e->fix_n++] = (fixup){ (uint32_t)e->n, kind, target };
  i32(e, 0);
}
static void jmp_to(emitter *e, int kind, uint32_t target) { byte(e, 0xE9); fix_add(e, kind, target); }
static void jcc_to(emitter *e, int cc, int kind, uint32_t target) { byte(e, 0x0F); byte(e, (uint8_t)(0x80 | cc)); fix_add(e, kind, target); }
// Local branches, landed once their target is emitted: the offset of the rel32.
static uint32_t here_jcc(emitter *e, int cc) { byte(e, 0x0F); byte(e, (uint8_t)(0x80 | cc)); i32(e, 0); return (uint32_t)e->n - 4; }
static uint32_t here_jmp(emitter *e) { byte(e, 0xE9); i32(e, 0); return (uint32_t)e->n - 4; }
static void land_at(emitter *e, uint32_t at, uint32_t to) {
  uint32_t d = to - (at + 4);
  memcpy(e->b + at, &d, 4);
}
static void land(emitter *e, uint32_t at) { land_at(e, at, (uint32_t)e->n); }

#define DIRECT_HANDLERS 8
// A directly called function's frame and its try handlers, on the machine stack, then the caller's sp and locals.
#define DIRECT_SAVE (((sizeof(frame) + DIRECT_HANDLERS * sizeof(handler)) + 15) & ~(size_t)15)
#define DIRECT_FRAME (DIRECT_SAVE + 32)
_Static_assert(DIRECT_FRAME % 16 == 0 && DIRECT_FRAME < 4096, "a direct frame keeps the alignment and stays within a page");

// ---- One instruction through the interpreter at pc P: the frame's sp and pc stored, interp_step called, and any
// value but V_STEP leaves the code. After it the frame's sp is back in its register and its pc in r11.
static void call_step(emitter *e, uint32_t P) {
  st64(e, SP_, FRAME, offsetof(frame, sp));
  st32i(e, FRAME, offsetof(frame, pc), P);
  mov(e, A0, RT);
  mov(e, A1, FRAME);
  mov_i(e, S0, (uint64_t)(uintptr_t)interp_step);
  sync_rt(e);
  call_r(e, S0);
  cmp_i(e, RAX, (uint32_t)V_STEP);
  jcc_to(e, CC_NE, TO_EXIT, 0);
  ld64(e, SP_, FRAME, offsetof(frame, sp));
  ld32(e, PCR, FRAME, offsetof(frame, pc));
}

// The runtime's current frame and stack top, written only on the way into C. Uses r11.
static void sync_rt(emitter *e) {
  st64(e, FRAME, RT, offsetof(runtime, current));
  lea(e, S1, LOCALS, (int32_t)(8 * e->need));
  st64(e, S1, RT, offsetof(runtime, stack_top));
}

// Through the pc → cell table, with the pc in r11.
static void dispatch(emitter *e) {
  mov_i(e, S0, e->table);
  op_mem(e, 0, false, OPC(0xFF), 4, S0, PCR, 8, 0);  // jmp [r10 + r11*8]
}

// A step in line: on to the next cell, which follows, or through the table when the step moved the pc.
static void emit_step(emitter *e, uint32_t P, uint32_t N) {
  call_step(e, P);
  cmp32_i(e, PCR, N);
  uint32_t next = here_jcc(e, CC_E);
  dispatch(e);
  land(e, next);
}

// ---- The stack while compiling: entries above the frame's sp that are not yet written to it. An entry is a value
// in a register, a local's value, an immediate value or a constant. They are written out before a step, at a jump
// target and in a slow stub; within straight-line code values stay in registers.
enum { VK_REG, VK_LOCAL, VK_IMM, VK_CONST };
typedef struct { uint8_t kind, reg; uint32_t index; uint64_t imm; } ventry;

// A slow stub: the stack as it stood before the instruction (written out, then the instruction is stepped) and as
// it stands after it in the fast path (its registers reloaded when the step goes on to the next cell).
// A number stub (op set) first tries the instruction on doubles, the operands ra and rb (or the integer k when rb is
// -1) still in their registers, and goes back to the fast path at resume: rr holding the result, or for a compare
// the flags set as the integer compare would set them for cond.
typedef struct {
  ventry *pre, *post;
  uint32_t pre_n, post_n, pc, next, at;
  uint8_t op;
  int8_t ra, rb, rr, cond;
  uint32_t k, resume;
} slow;

// A DROP; GET_LOCAL pair left out: the DROP's pc, the local, and the stack after the SET_LOCAL before it.
typedef struct skipped { uint32_t pc, local; ventry *post; uint32_t post_n; } skipped;

// A cell compiled out of line: its pc and the stack as it stands on the way in.
typedef struct deferred { uint32_t pc; ventry *v; uint32_t vn, used; } deferred;

typedef struct {
  emitter e;
  emitter cold;             // code for the rare cases, appended after the main code so the fast path runs straight
  ventry *v;
  uint32_t vn, used;
  slow *slows;
  size_t slow_n, slow_cap;
  call_link *links;
  uint32_t link_n;
  cell **held;              // shapes and objects written into the code as immediates
  uint32_t held_n, held_cap;
  struct deferred *defer;   // cells compiled out of line, after the straight line
  uint32_t defer_n, defer_cap;
  struct skipped *skips;    // DROP; GET_LOCAL pairs left out after a SET_LOCAL of the same local
  uint32_t skip_n, skip_cap;
} cstate;

static void hold(cstate *s, void *c) {
  if (s->held_n == s->held_cap) {
    s->held_cap = s->held_cap ? 2 * s->held_cap : 8;
    if (!(s->held = realloc(s->held, s->held_cap * sizeof *s->held))) abort();
  }
  s->held[s->held_n++] = c;
}

static int ralloc(cstate *s) {
  for (int k = 0; k < VALUE_REGS; k++) {
    int r = value_regs[k];
    if (!(s->used & 1u << r)) { s->used |= 1u << r; return r; }
  }
  abort();  // never: an instruction starts with at least five free
}
static int rfree_count(cstate *s) {
  int n = 0;
  for (int k = 0; k < VALUE_REGS; k++) n += !(s->used & 1u << value_regs[k]);
  return n;
}

static void load_entry(emitter *e, const ventry *x, int t) {
  switch (x->kind) {
  case VK_REG: mov(e, t, x->reg); break;
  case VK_LOCAL: ld64(e, t, LOCALS, (int32_t)(x->index * 8)); break;
  case VK_CONST: mov_i(e, t, e->consts[x->index]); break;
  default: mov_i(e, t, x->imm); break;
  }
}

// The entries written to [sp + 8j], and sp past them. Only moves and lea: the flags stay.
static void write_out(emitter *e, const ventry *v, uint32_t n) {
  for (uint32_t j = 0; j < n; j++) {
    if (v[j].kind == VK_REG) st64(e, v[j].reg, SP_, (int32_t)(8 * j));
    else { load_entry(e, &v[j], S0); st64(e, S0, SP_, (int32_t)(8 * j)); }
  }
  if (n) lea(e, SP_, SP_, (int32_t)(8 * n));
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
    lea(&s->e, SP_, SP_, -8);
    ld64(&s->e, r, SP_, 0);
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
  s->slows[s->slow_n] = (slow){ snapshot(s), NULL, s->vn, 0, pc, next, 0, 0, -1, -1, -1, -1, 0, 0 };
  return (uint32_t)s->slow_n++;
}
static void slow_close(cstate *s, uint32_t id) { s->slows[id].post = snapshot(s), s->slows[id].post_n = s->vn; }
static void to_slow(cstate *s, int cc, uint32_t id) { jcc_to(&s->e, cc, TO_SLOW, id); }

// Into and out of the cold code. cold_jcc branches from the main code to where the cold code stands now; between
// cold_begin and cold_end everything emitted goes to the cold code (s->e is swapped with it), and back_to branches
// from there to an offset in the main code.
static void cold_swap(cstate *s) {
  emitter t = s->e;
  s->e.b = s->cold.b, s->e.n = s->cold.n, s->e.cap = s->cold.cap;
  s->e.fix = s->cold.fix, s->e.fix_n = s->cold.fix_n, s->e.fix_cap = s->cold.fix_cap;
  s->cold.b = t.b, s->cold.n = t.n, s->cold.cap = t.cap;
  s->cold.fix = t.fix, s->cold.fix_n = t.fix_n, s->cold.fix_cap = t.fix_cap;
}
static uint32_t cold_jcc(cstate *s, int cc) {
  uint32_t at = (uint32_t)s->cold.n;
  if (cc < 0) jmp_to(&s->e, TO_COLD, at);
  else jcc_to(&s->e, cc, TO_COLD, at);
  return at;
}
static void cold_begin(cstate *s) { cold_swap(s); }
static void cold_end(cstate *s) { cold_swap(s); }
static void back_to(cstate *s, int cc, uint32_t main_at) {
  if (cc < 0) jmp_to(&s->e, TO_AT, main_at);
  else jcc_to(&s->e, cc, TO_AT, main_at);
}

static uint32_t rd32_at(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

// A small non-negative integer immediate, as jit.c takes for its immediate forms.
static bool small_int(const ventry *x, uint32_t *k) {
  if (x->kind != VK_IMM || (x->imm & TAG_NUMBER) != TAG_NUMBER) return false;
  int32_t i = (int32_t)(uint32_t)x->imm;
  if (i < 0 || i > 4095) return false;
  *k = (uint32_t)i;
  return true;
}

// r a small integer: its tag bits all set.
// The tag is the top 15 bits, so "all of them set" is "at least the tag", unsigned: one compare.
static void guard_int(cstate *s, int r, uint32_t id) {
  alu(&s->e, CMP, 1, r, TAG);
  to_slow(s, CC_B, id);
}

// r an object: not a number, a cell, not empty, of type C_OBJECT.
static void guard_object(cstate *s, int r, uint32_t id) {
  emitter *e = &s->e;
  mov(e, S0, r);
  alu(e, AND, 1, S0, TAG);
  to_slow(s, CC_NE, id);                       // a number
  test_i(e, 1, r, 2);
  to_slow(s, CC_NE, id);                       // not a cell
  alu(e, TEST, 1, r, r);
  to_slow(s, CC_E, id);                        // empty
  ld8(e, S0, r, offsetof(cell, type));
  cmp32_i(e, S0, C_OBJECT);
  to_slow(s, CC_NE, id);
}

static bool is_jump(int o) {
  return o == OP_JUMP || o == OP_JUMP_FALSE || o == OP_JUMP_TRUE || o == OP_JUMP_FALSE_KEEP || o == OP_JUMP_TRUE_KEEP ||
         o == OP_JUMP_NULLISH || o == OP_JUMP_NOT_NULLISH_KEEP || o == OP_JUMP_UNDEFINED;
}

// The two operands of a binary integer instruction both small integers.
static void guard_ints(cstate *s, int ra, int rb, uint32_t id) {
  guard_int(s, ra, id);
  guard_int(s, rb, id);
}

// A number into xmm x: an integer converted, a double's bits taken back from the encoding. Anything else goes to
// the slow stub id, or, with id UINT32_MAX, to a local branch whose offset is left in *fail.
static void number_to_xmm(cstate *s, int x, int r, uint32_t id, uint32_t *fail) {
  emitter *e = &s->e;
  mov(e, S0, r);
  shr64_i(e, S0, 49);                          // no number bit
  if (id != UINT32_MAX) to_slow(s, CC_E, id);
  else *fail = here_jcc(e, CC_E);
  alu(e, CMP, 1, r, TAG);
  uint32_t dbl = here_jcc(e, CC_B);
  cvtsi2sd(e, x, r);
  uint32_t done = here_jmp(e);
  land(e, dbl);
  mov_i(e, S0, (uint64_t)0 - DOUBLE_OFFSET);
  alu(e, ADD, 1, S0, r);
  movq_xr(e, x, S0);
  land(e, done);
}

// make_number of xmm0 into rr: an integer when it is one (but not -0), else the double, NaN made canonical.
static void number_from_xmm0(emitter *e, int rr) {
  cvttsd2si(e, S0, 0);
  cvtsi2sd(e, 1, S0);
  ucomisd(e, 0, 1);
  uint32_t ne = here_jcc(e, CC_NE), un = here_jcc(e, CC_P);
  alu(e, TEST, 0, S0, S0);
  uint32_t nonzero = here_jcc(e, CC_NE);
  movq_rx(e, S1, 0);
  alu(e, TEST, 1, S1, S1);
  uint32_t negative_zero = here_jcc(e, CC_S);
  land(e, nonzero);
  mov32r(e, rr, S0);
  alu(e, OR, 1, rr, TAG);
  uint32_t done = here_jmp(e);
  land(e, ne), land(e, un), land(e, negative_zero);
  movq_rx(e, rr, 0);
  ucomisd(e, 0, 0);
  uint32_t ordered = here_jcc(e, CC_NP);
  mov_i(e, rr, 0x7FF8000000000000ull);
  land(e, ordered);
  mov_i(e, S0, DOUBLE_OFFSET);
  alu(e, ADD, 1, rr, S0);
  land(e, done);
}

// A boolean in r10 (0 or 1) made into flags that a signed integer compare would leave for cond: true exactly when b.
static void flags_for(emitter *e, int cond) {
  switch (cond) {
  case CC_L: mov(e, S1, S0); alu_i(e, I_XOR, 0, S0, 1); alu(e, CMP, 0, S0, S1); break;   // (1-b) < b
  case CC_G: mov(e, S1, S0); alu_i(e, I_XOR, 0, S1, 1); alu(e, CMP, 0, S0, S1); break;   // b > (1-b)
  case CC_LE: alu_i(e, I_XOR, 0, S0, 1); alu_i(e, I_CMP, 0, S0, 0); break;              // (1-b) <= 0
  case CC_NE: mov_i(e, S1, 0); alu(e, CMP, 0, S1, S0); break;                            // 0 != b
  default: mov_i(e, S1, 0); alu_i(e, I_XOR, 0, S0, 1); alu(e, CMP, 0, S1, S0); break;    // GE, E: 0 >= (1-b), 0 == (1-b)
  }
}

// The number stub's fast attempt; anything it cannot do falls to the step after it.
static void number_stub(cstate *s, slow *x) {
  emitter *e = &s->e;
  // Between two numbers == is ===; but undefined == null, so the shortcut for those is ==='s alone.
  bool loose = x->op == OP_EQ || x->op == OP_NE;
  int op = x->op == OP_EQ ? OP_SEQ : x->op == OP_NE ? OP_SNE : x->op;
  uint32_t fails[4], nf = 0;
  int rb = x->rb;
  if (rb < 0) mov_i(e, S1, TAG_NUMBER | x->k), rb = S1;
  if (!loose && (op == OP_SEQ || op == OP_SNE)) {
    // Either side undefined, null, true or false: equal exactly when the bits are.
    int sides[2] = { x->ra, rb };
    uint32_t other[2];
    for (int k = 0; k < 2; k++) {
      if (sides[k] == S1) { other[k] = UINT32_MAX; continue; }  // the integer k
      test_i(e, 1, sides[k], 2);
      uint32_t not_other = here_jcc(e, CC_E);
      mov(e, S0, sides[k]);
      shr64_i(e, S0, 49);
      other[k] = here_jcc(e, CC_E);
      land(e, not_other);
    }
    uint32_t numbers = here_jmp(e);
    for (int k = 0; k < 2; k++) if (other[k] != UINT32_MAX) land(e, other[k]);
    alu(e, CMP, 1, x->ra, rb);
    setcc(e, op == OP_SEQ ? CC_E : CC_NE, S0);
    movzx8(e, S0, S0);
    flags_for(e, x->cond);
    uint32_t back = here_jmp(e);
    land_at(e, back, x->resume);
    land(e, numbers);
  }
  if (rb == S1) mov32r(e, S0, S1), cvtsi2sd(e, 1, S0);
  number_to_xmm(s, 0, x->ra, UINT32_MAX, &fails[nf++]);
  if (rb != S1) number_to_xmm(s, 1, rb, UINT32_MAX, &fails[nf++]);
  switch (x->op) {
  case OP_ADD: case OP_SUB: case OP_MUL:
    sd_op(e, op == OP_ADD ? SD_ADD : op == OP_SUB ? SD_SUB : SD_MUL, 0, 1);
    number_from_xmm0(e, x->rr);
    break;
  default: {
    // Unordered (NaN) leaves CF and ZF set: above and above-or-equal are false, and equal needs parity clear.
    if (op == OP_LT || op == OP_LE) ucomisd(e, 1, 0);
    else ucomisd(e, 0, 1);
    if (op == OP_LT || op == OP_GT) setcc(e, CC_A, S0);
    else if (op == OP_LE || op == OP_GE) setcc(e, CC_AE, S0);
    else {
      setcc(e, op == OP_SEQ ? CC_E : CC_NE, S0);
      setcc(e, op == OP_SEQ ? CC_NP : CC_P, S1);
      alu(e, op == OP_SEQ ? AND : OR, 0, S0, S1);
    }
    movzx8(e, S0, S0);
    flags_for(e, x->cond);
    break;
  }
  }
  uint32_t back = here_jmp(e);
  land_at(e, back, x->resume);
  for (uint32_t i = 0; i < nf; i++) land(e, fails[i]);
}

// A typed array's element: a fixed-length view whose buffer is attached, the index inside it. After it r11 is the
// first element's address and r10 the index.
static void typed_base(cstate *s, int ra, int rb, uint32_t id) {
  emitter *e = &s->e;
  cmp32_i(e, S0, CL_TYPED_ARRAY);
  to_slow(s, CC_NE, id);
  ld8(e, S0, ra, offsetof(typed_object, tracking));
  alu(e, TEST, 0, S0, S0);
  to_slow(s, CC_NE, id);                       // length-tracking
  ld64(e, S1, ra, offsetof(typed_object, fixed_length));
  mov32r(e, S0, rb);
  alu(e, CMP, 1, S1, S0);
  to_slow(s, CC_BE, id);                       // fixed_length <= index
  ld64(e, S1, ra, offsetof(typed_object, buffer));
  ld8(e, S0, S1, offsetof(buffer_object, detached));
  alu(e, TEST, 0, S0, S0);
  to_slow(s, CC_NE, id);                       // detached
  ld64(e, S1, S1, offsetof(buffer_object, data));
  add64m(e, S1, ra, offsetof(typed_object, offset));
  mov32r(e, S0, rb);
}

// A C call's two stack arguments on Windows, or its fifth and sixth registers on System V.
static void arg5(emitter *e, int r) {
#if WIN64_ABI
  st64(e, r, RSP, 32);
#else
  mov(e, A4, r);
#endif
}
static void arg6_imm(emitter *e, uint64_t v) {
#if WIN64_ABI
  mov_i(e, S1, v);
  st64(e, S1, RSP, 40);
#else
  mov_i(e, A5, v);
#endif
}

static size_t compiled_bytes;  // the machine code of the last compile, for VEX_JIT_STATS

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
  e->table = (uint64_t)(uintptr_t)table, e->consts = c->constants, e->need = c->local_count + c->stack_size;
  s->cold.table = e->table, s->cold.consts = e->consts, s->cold.need = e->need, s->cold.cell = e->cell;

  // Entry, from the trampoline: rbx the frame, r10 the cell to start at; r12 the runtime and r15 the tag set.
  alu_i(e, I_SUB, 1, RSP, RESERVE);
  ld64(e, SP_, FRAME, offsetof(frame, sp));
  ld64(e, LOCALS, FRAME, offsetof(frame, locals));
  jmp_r(e, S0);
  // Exit: the value in rax.
  e->exit = (uint32_t)e->n;
  alu_i(e, I_ADD, 1, RSP, RESERVE);
  ret(e);
  // The direct entry, from a call in compiled code: rbx the frame, r13 its sp and r14 its locals already set by the
  // caller. It runs on into the first cell.
  uint32_t direct_entry = (uint32_t)e->n;
  alu_i(e, I_SUB, 1, RSP, RESERVE);

  // The instructions in order, then the cells deferred out of line, each from the stack it was deferred with.
  uint32_t defer_next = 0;
  bool ool = false;
  for (uint32_t P = 0;;) {
    if (P >= c->length) {
      if (!ool) {
        e->cell[c->length] = (uint32_t)e->n;
        byte(e, 0x0F), byte(e, 0x0B);  // ud2: compiled code never runs past its last instruction
      }
      if (defer_next == s->defer_n) break;
      deferred *d = &s->defer[defer_next++];
      memcpy(s->v, d->v, d->vn * sizeof *d->v);
      s->vn = d->vn, s->used = d->used;
      free(d->v);
      P = d->pc, ool = true;
    }
    int o = bytes[P];
    uint32_t N = P + 1 + operand_bytes[o], resume = UINT32_MAX;
    const uint8_t *arg = bytes + P + 1;
    if (target[P]) vflush(s);                    // the way in from the instruction before
    e->cell[P] = (uint32_t)e->n;
    if (rfree_count(s) < 5) vflush(s);
    bool stepped = false;
    if (off) {
      char name[40];
      snprintf(name, sizeof name, ",%s,", opcode_names[o]);
      if (strstr(off, name)) {
        vflush(s);
        emit_step(e, P, N);
        if (ool) jmp_to(e, TO_CELL, N);
        P = ool ? c->length : N;
        continue;
      }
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
    case OP_CONST: vpush(s, (ventry){ VK_CONST, 0, rd32_at(arg), 0 }); break;
    case OP_DUP: case OP_OVER: {
      uint32_t from = o == OP_DUP ? 1 : 2;
      pull(s, from);
      ventry x = s->v[s->vn - from];
      if (x.kind == VK_REG) { int r = ralloc(s); mov(e, r, x.reg); x.reg = (uint8_t)r; }
      vpush(s, x);
      break;
    }
    case OP_DROP:
      if (s->vn) vpop(s);
      else lea(e, SP_, SP_, -8);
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
    case OP_GET_LOCAL: vpush(s, (ventry){ VK_LOCAL, 0, rd32_at(arg), 0 }); break;
    case OP_GET_LOCAL_CHECK: {
      uint32_t i = rd32_at(arg);
      uint32_t id = slow_open(s, P, N);
      int r = ralloc(s);
      ld64(e, r, LOCALS, (int32_t)(i * 8));
      cmp_i(e, r, (uint32_t)V_UNINIT);
      to_slow(s, CC_E, id);
      push_reg(s, r);
      slow_close(s, id);
      break;
    }
    case OP_SET_LOCAL: case OP_SET_LOCAL_CHECK: {
      uint32_t i = rd32_at(arg);
      pull(s, 1);
      // Entries that read this local take its value before the store.
      for (uint32_t j = 0; j + 1 < s->vn; j++)
        if (s->v[j].kind == VK_LOCAL && s->v[j].index == i) to_reg(s, j);
      uint32_t id = 0;
      if (o == OP_SET_LOCAL_CHECK) {
        id = slow_open(s, P, N);
        ld64(e, S0, LOCALS, (int32_t)(i * 8));
        cmp_i(e, S0, (uint32_t)V_UNINIT);
        to_slow(s, CC_E, id);
      }
      ventry *top = &s->v[s->vn - 1];
      if (top->kind == VK_REG) st64(e, top->reg, LOCALS, (int32_t)(i * 8));
      else if (!(top->kind == VK_LOCAL && top->index == i)) { load_entry(e, top, S1); st64(e, S1, LOCALS, (int32_t)(i * 8)); }
      if (o == OP_SET_LOCAL_CHECK) slow_close(s, id);
      // SET_LOCAL i; DROP; GET_LOCAL i: the value stays where it is, and the two instructions are not compiled in
      // line. They get their own cells out of line, for a dispatch to them, which rejoin with the stack reloaded.
      if (o == OP_SET_LOCAL && N + 6 <= c->length && bytes[N] == OP_DROP && !target[N] && bytes[N + 1] == OP_GET_LOCAL &&
          rd32_at(bytes + N + 2) == i && !target[N + 1]) {
        if (s->skip_n == s->skip_cap) {
          s->skip_cap = s->skip_cap ? 2 * s->skip_cap : 16;
          if (!(s->skips = realloc(s->skips, s->skip_cap * sizeof *s->skips))) abort();
        }
        s->skips[s->skip_n++] = (skipped){ N, i, snapshot(s), s->vn };
        resume = N + 6;
      }
      break;
    }
    case OP_JUMP:
      vflush(s);
      jmp_to(e, TO_CELL, N + rd32_at(arg));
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
      cmp_i(e, r, (uint32_t)V_TRUE);
      uint32_t t1 = here_jcc(e, CC_E);
      cmp_i(e, r, (uint32_t)V_FALSE);
      uint32_t f1 = here_jcc(e, CC_E);
      cmp_i(e, r, (uint32_t)V_UNDEFINED);
      uint32_t f2 = here_jcc(e, CC_E);
      cmp_i(e, r, (uint32_t)V_NULL);
      uint32_t f3 = here_jcc(e, CC_E);
      guard_int(s, r, id);                       // not a small integer: steps
      alu(e, TEST, 0, r, r);
      uint32_t f4 = here_jcc(e, CC_E);           // zero
      uint32_t t2 = here_jmp(e);
      // Falsy.
      land(e, f1), land(e, f2), land(e, f3), land(e, f4);
      if (!on_true) write_out(e, keep ? all : rest, keep ? all_n : rest_n), jmp_to(e, TO_CELL, to);
      else write_out(e, rest, rest_n), jmp_to(e, TO_CELL, N);
      // Truthy.
      land(e, t1), land(e, t2);
      if (on_true) write_out(e, keep ? all : rest, keep ? all_n : rest_n), jmp_to(e, TO_CELL, to);
      else write_out(e, rest, rest_n), jmp_to(e, TO_CELL, N);
      free(rest), free(all);
      vdead(s);
      slow_close(s, id);
      break;
    }
    case OP_TRY: {
      // A handler pushed on the frame's list, as the interpreter pushes it: where to go and the stack's depth then.
      vflush(s);
      uint32_t to = N + rd32_at(arg + 1);
      ld32(e, S0, FRAME, offsetof(frame, handler_count));
      ld64(e, S1, FRAME, offsetof(frame, handlers));
      lea32(e, RAX, S0, 1);
      st32(e, RAX, FRAME, offsetof(frame, handler_count));
      imul_i(e, S0, S0, (int32_t)sizeof(handler));
      alu(e, ADD, 1, S1, S0);
      st32i(e, S1, offsetof(handler, catch_pc), to);
      mov(e, RAX, SP_);
      sub64m(e, RAX, FRAME, offsetof(frame, stack));
      shr64_i(e, RAX, 3);
      st32(e, RAX, S1, offsetof(handler, stack_depth));
      st32i(e, S1, offsetof(handler, kind), arg[0]);
      break;
    }
    case OP_END_TRY:
      ld32(e, S0, FRAME, offsetof(frame, handler_count));
      lea32(e, S0, S0, -1);
      st32(e, S0, FRAME, offsetof(frame, handler_count));
      break;
    case OP_ITER_NEXT: {
      // A built-in iterator's step function called straight from here (jit_iter_next); any other iterator, and
      // an exception, go through a step at this pc.
      vflush(s);
      uint32_t id = slow_open(s, P, N);
      mov(e, A0, RT);
      mov(e, A1, SP_);
      mov_i(e, S0, (uint64_t)(uintptr_t)jit_iter_next);
      sync_rt(e);
      call_r(e, S0);
      cmp_i(e, RAX, (uint32_t)V_TRUE);
      to_slow(s, CC_NE, id);
      lea(e, SP_, SP_, 16);
      slow_close(s, id);
      break;
    }
    case OP_ADD: case OP_SUB: case OP_LT: case OP_GT: case OP_LE: case OP_GE: case OP_SEQ: case OP_SNE: case OP_EQ: case OP_NE: {
      pull(s, 2);
      uint32_t k;
      bool imm = small_int(&s->v[s->vn - 1], &k);
      // Any other integer constant: only the other side is checked, and the constant is a 32-bit immediate.
      ventry *right = &s->v[s->vn - 1];
      bool wide = !imm && right->kind == VK_IMM && (right->imm & TAG_NUMBER) == TAG_NUMBER;
      if (wide) k = (uint32_t)right->imm;
      int ra = to_reg(s, s->vn - 2), rb = imm || wide ? -1 : to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      if (imm || wide) guard_int(s, ra, id);
      else guard_ints(s, ra, rb, id);
      int rr = ralloc(s);
      slow *x = &s->slows[id];
      x->op = (uint8_t)o, x->ra = (int8_t)ra, x->rb = (int8_t)rb, x->rr = (int8_t)rr, x->k = k;
      if (o == OP_ADD || o == OP_SUB) {
        mov32r(e, rr, ra);
        if (imm || wide) alu_i(e, o == OP_ADD ? I_ADD : I_SUB, 0, rr, (int32_t)k);
        else alu(e, o == OP_ADD ? ADD : SUB, 0, rr, rb);
        to_slow(s, CC_O, id);
        alu(e, OR, 1, rr, TAG);
        s->slows[id].resume = (uint32_t)e->n;
        vpop(s), vpop(s);
        push_reg(s, rr);
        slow_close(s, id);
        break;
      }
      int cond = o == OP_LT ? CC_L : o == OP_GT ? CC_G : o == OP_LE ? CC_LE : o == OP_GE ? CC_GE : o == OP_SEQ || o == OP_EQ ? CC_E : CC_NE;
      if (imm || wide) alu_i(e, I_CMP, 0, ra, (int32_t)k);
      else alu(e, CMP, 0, ra, rb);
      s->slows[id].cond = (int8_t)cond, s->slows[id].resume = (uint32_t)e->n;
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      int next = N < c->length ? bytes[N] : -1;
      if ((next == OP_JUMP_FALSE || next == OP_JUMP_TRUE) && !target[N]) {
        // Compare and branch: the boolean is never made, and the fast path falls through to the instruction after
        // the jump. The jump's own cell, for the slow way, is compiled out of line after the others.
        uint32_t N2 = N + 5, to = N2 + rd32_at(bytes + N + 1);
        if (s->defer_n == s->defer_cap) {
          s->defer_cap = s->defer_cap ? 2 * s->defer_cap : 16;
          if (!(s->defer = realloc(s->defer, s->defer_cap * sizeof *s->defer))) abort();
        }
        s->defer[s->defer_n++] = (deferred){ N, snapshot(s), s->vn, s->used };
        write_out(e, s->v, s->vn - 1);
        jcc_to(e, next == OP_JUMP_TRUE ? cond : cond ^ 1, TO_CELL, to);
        vdead(s);
        resume = N2;
        break;
      }
      setcc(e, cond, S0);
      movzx8(e, S0, S0);
      lea(e, rr, S0, (int32_t)V_FALSE);          // false, or true one past it
      break;
    }
    case OP_INC: case OP_DEC: {
      pull(s, 1);
      int ra = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, ra, id);
      int rr = ralloc(s);
      mov32r(e, rr, ra);
      alu_i(e, o == OP_INC ? I_ADD : I_SUB, 0, rr, 1);
      to_slow(s, CC_O, id);
      alu(e, OR, 1, rr, TAG);
      vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_TO_NUMERIC: {
      pull(s, 1);
      ventry *top = &s->v[s->vn - 1];
      if (top->kind == VK_IMM && (top->imm & TAG_NUMBER)) break;
      int ra = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      mov(e, S0, ra);
      alu(e, AND, 1, S0, TAG);
      to_slow(s, CC_E, id);                      // not a number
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
        ld16(e, S0, ra, offsetof(object, class_id));
        cmp32_i(e, S0, CL_ARRAY);
        cold_jcc(s, CC_NE);                      // a typed array's, in the cold code
        ld32(e, rr, ra, offsetof(object, length));
        alu(e, TEST, 0, rr, rr);
        to_slow(s, CC_S, id);                    // past an int
        alu(e, OR, 1, rr, TAG);
        uint32_t merge = (uint32_t)e->n;
        cold_begin(s);
        cmp32_i(e, S0, CL_TYPED_ARRAY);
        to_slow(s, CC_NE, id);
        ld64(e, S0, ra, offsetof(object, shape));
        cmp64m(e, S0, RT, offsetof(runtime, empty_shapes));
        to_slow(s, CC_NE, id);
        ld8(e, S0, ra, offsetof(typed_object, tracking));
        alu(e, TEST, 0, S0, S0);
        to_slow(s, CC_NE, id);                   // a tracking view
        ld64(e, S1, ra, offsetof(typed_object, buffer));
        ld8(e, S0, S1, offsetof(buffer_object, detached));
        alu(e, TEST, 0, S0, S0);
        to_slow(s, CC_NE, id);                   // a detached buffer
        ld64(e, rr, ra, offsetof(typed_object, fixed_length));
        mov(e, S0, rr);
        shr64_i(e, S0, 31);
        to_slow(s, CC_NE, id);                   // past INT32_MAX
        alu(e, OR, 1, rr, TAG);
        back_to(s, -1, merge);
        cold_end(s);
        vpop(s);
        push_reg(s, rr);
        slow_close(s, id);
        break;
      }
      // What the cache holds now, written into the code: the receiver's shape, and for a prototype's property the
      // chain's objects and shapes. Anything else tries the cache as it stands then, below.
      // With the shape written in, the cache as it stands is the cold code's.
      bool fast = ic->shape && (!ic->holder || ic->holder == ic->proto || ic->proto->proto == ic->holder);
      uint32_t merge = 0;
      if (fast) {
        hold(s, ic->shape);
        ld64(e, S0, ra, offsetof(object, shape));
        mov_i(e, S1, (uint64_t)(uintptr_t)ic->shape);
        alu(e, CMP, 1, S0, S1);
        cold_jcc(s, CC_NE);
        if (!ic->holder) {
          ld64(e, S1, ra, offsetof(object, slots));
          ld64(e, rr, S1, (int32_t)(8 * ic->slot));
        } else {
          object *p = ic->proto, *h = ic->holder;
          hold(s, p), hold(s, ic->proto_shape);
          ld64(e, S0, ra, offsetof(object, proto));
          mov_i(e, S1, (uint64_t)(uintptr_t)p);
          alu(e, CMP, 1, S0, S1);
          to_slow(s, CC_NE, id);
          ld64(e, S0, S1, offsetof(object, shape));
          mov_i(e, rr, (uint64_t)(uintptr_t)ic->proto_shape);
          alu(e, CMP, 1, S0, rr);
          to_slow(s, CC_NE, id);
          if (h != p) {
            hold(s, h), hold(s, ic->holder_shape);
            ld64(e, S0, S1, offsetof(object, proto));
            mov_i(e, S1, (uint64_t)(uintptr_t)h);
            alu(e, CMP, 1, S0, S1);
            to_slow(s, CC_NE, id);
            ld64(e, S0, S1, offsetof(object, shape));
            mov_i(e, rr, (uint64_t)(uintptr_t)ic->holder_shape);
            alu(e, CMP, 1, S0, rr);
            to_slow(s, CC_NE, id);
          }
          ld64(e, S1, S1, offsetof(object, slots));
          ld64(e, rr, S1, (int32_t)(8 * ic->slot));
        }
        merge = (uint32_t)e->n;
        cold_begin(s);
      }
      mov_i(e, S1, (uint64_t)(uintptr_t)ic);
      ld64(e, S0, ra, offsetof(object, shape));
      ld64(e, rr, S1, offsetof(inline_cache, shape));
      alu(e, CMP, 1, S0, rr);
      to_slow(s, CC_NE, id);
      // On the receiver, or on a prototype one or two levels up while the chain's shapes stand.
      ld64(e, rr, S1, offsetof(inline_cache, holder));
      alu(e, TEST, 1, rr, rr);
      uint32_t own = here_jcc(e, CC_E);          // on the receiver
      int t = ralloc(s);
      ld64(e, S0, ra, offsetof(object, proto));
      ld64(e, t, S1, offsetof(inline_cache, proto));
      alu(e, CMP, 1, S0, t);
      to_slow(s, CC_NE, id);
      ld64(e, S0, t, offsetof(object, shape));
      ld64(e, t, S1, offsetof(inline_cache, proto_shape));
      alu(e, CMP, 1, S0, t);
      to_slow(s, CC_NE, id);
      ld64(e, t, S1, offsetof(inline_cache, proto));
      alu(e, CMP, 1, t, rr);
      uint32_t one_up = here_jcc(e, CC_E);
      ld64(e, S0, t, offsetof(object, proto));
      alu(e, CMP, 1, S0, rr);
      to_slow(s, CC_NE, id);
      ld64(e, S0, rr, offsetof(object, shape));
      ld64(e, t, S1, offsetof(inline_cache, holder_shape));
      alu(e, CMP, 1, S0, t);
      to_slow(s, CC_NE, id);
      land(e, one_up);
      s->used &= ~(1u << t);
      ld32(e, S0, S1, offsetof(inline_cache, slot));
      ld64(e, S1, rr, offsetof(object, slots));
      ld64x(e, rr, S1, S0);
      uint32_t done = here_jmp(e);
      land(e, own);
      ld32(e, S0, S1, offsetof(inline_cache, slot));
      ld64(e, S1, ra, offsetof(object, slots));
      ld64x(e, rr, S1, S0);
      land(e, done);
      if (fast) back_to(s, -1, merge), cold_end(s);
      vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_GET_ELEM: {
      // A dense array read, or a fixed typed array's read of any kind but Float16 and the BigInt kinds, at a
      // non-negative int32 index. The array in line; the typed array in the cold code, by kind, the likeliest first.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, rb, id);
      alu(e, TEST, 0, rb, rb);
      to_slow(s, CC_S, id);                      // negative
      guard_object(s, ra, id);
      int rr = ralloc(s);
      ld16(e, S0, ra, offsetof(object, class_id));
      cmp32_i(e, S0, CL_ARRAY);
      cold_jcc(s, CC_NE);
      ld16(e, S1, ra, offsetof(object, flags));
      test_i(e, 0, S1, O_SPARSE);
      to_slow(s, CC_NE, id);
      ld32(e, S0, ra, offsetof(object, length));
      alu(e, CMP, 0, rb, S0);
      to_slow(s, CC_AE, id);
      ld32(e, S0, ra, offsetof(object, capacity));
      alu(e, CMP, 0, rb, S0);
      to_slow(s, CC_AE, id);
      ld64(e, S1, ra, offsetof(object, elements));
      mov32r(e, S0, rb);
      ld64x(e, rr, S1, S0);
      alu(e, TEST, 1, rr, rr);
      to_slow(s, CC_E, id);                      // a hole
      uint32_t merge = (uint32_t)e->n;
      cold_begin(s);
      typed_base(s, ra, rb, id);
      ld32(e, rr, ra, offsetof(typed_object, kind));
      static const int order[] = { TA_UINT8, TA_FLOAT64, TA_INT32, TA_UINT8C, TA_FLOAT32, TA_INT8, TA_INT16, TA_UINT16, TA_UINT32 };
      for (int k = 0; k < 9; k++) {
        cmp32_i(e, rr, (uint32_t)order[k]);
        uint32_t next = here_jcc(e, CC_NE);
        switch (order[k]) {
        case TA_UINT8: case TA_UINT8C: ld8x(e, rr, S1, S0); break;
        case TA_INT8: op_mem(e, 0, false, OPC(0x0F, 0xBE), rr, S1, S0, 1, 0); break;
        case TA_INT16: op_mem(e, 0, false, OPC(0x0F, 0xBF), rr, S1, S0, 2, 0); break;
        case TA_UINT16: op_mem(e, 0, false, OPC(0x0F, 0xB7), rr, S1, S0, 2, 0); break;
        case TA_INT32: op_mem(e, 0, false, OPC(0x8B), rr, S1, S0, 4, 0); break;
        case TA_UINT32: {
          op_mem(e, 0, false, OPC(0x8B), rr, S1, S0, 4, 0);
          alu(e, TEST, 0, rr, rr);
          uint32_t small = here_jcc(e, CC_NS);
          cvtsi2sd64(e, 0, rr);                  // past 2^31 - 1: a double
          number_from_xmm0(e, rr);
          back_to(s, -1, merge);
          land(e, small);
          break;
        }
        case TA_FLOAT32:
          sse_mem(e, 0xF3, 0, 0x10, 0, S1, S0, 4);  // movss
          sse_rr(e, 0xF3, 0, 0x5A, 0, 0);           // cvtss2sd
          number_from_xmm0(e, rr);
          break;
        case TA_FLOAT64:
          sse_mem(e, 0xF2, 0, 0x10, 0, S1, S0, 8);  // movsd
          number_from_xmm0(e, rr);
          break;
        }
        if (order[k] != TA_FLOAT32 && order[k] != TA_FLOAT64) alu(e, OR, 1, rr, TAG);
        back_to(s, -1, merge);
        land(e, next);
      }
      jmp_to(e, TO_SLOW, id);                    // Float16 and the BigInt kinds
      cold_end(s);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_SET_ELEM: {
      // A dense array write (existing non-hole slot), or a fixed typed array's write: an integer to an integer kind
      // (Uint8Clamped clamped), any number to Float32 or Float64. The typed array in the cold code.
      pull(s, 3);
      int ra = to_reg(s, s->vn - 3), rb = to_reg(s, s->vn - 2), rv = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, rb, id);
      alu(e, TEST, 0, rb, rb);
      to_slow(s, CC_S, id);                      // negative
      guard_object(s, ra, id);
      int t = ralloc(s);
      ld16(e, S0, ra, offsetof(object, class_id));
      cmp32_i(e, S0, CL_ARRAY);
      cold_jcc(s, CC_NE);
      ld16(e, S1, ra, offsetof(object, flags));
      test_i(e, 0, S1, O_SPARSE | O_FROZEN_ELEMENTS | O_SEALED_ELEMENTS);
      to_slow(s, CC_NE, id);
      ld32(e, S0, ra, offsetof(object, length));
      alu(e, CMP, 0, rb, S0);
      to_slow(s, CC_AE, id);
      ld32(e, S0, ra, offsetof(object, capacity));
      alu(e, CMP, 0, rb, S0);
      to_slow(s, CC_AE, id);
      ld64(e, S1, ra, offsetof(object, elements));
      mov32r(e, S0, rb);
      op_mem(e, 1, false, OPC(0x83), 7, S1, S0, 8, 0); byte(e, 0);  // cmp qword [r11 + r10*8], 0
      to_slow(s, CC_E, id);                      // a hole
      st64x(e, rv, S1, S0);
      uint32_t merge = (uint32_t)e->n;
      cold_begin(s);
      typed_base(s, ra, rb, id);
      ld32(e, t, ra, offsetof(typed_object, kind));
      static const int order[] = { TA_UINT8, TA_FLOAT64, TA_INT32, TA_UINT8C, TA_FLOAT32, TA_INT8, TA_INT16, TA_UINT16, TA_UINT32 };
      for (int k = 0; k < 9; k++) {
        int kind = order[k];
        cmp32_i(e, t, (uint32_t)kind);
        uint32_t next = here_jcc(e, CC_NE);
        if (kind == TA_FLOAT32 || kind == TA_FLOAT64) {
          number_to_xmm(s, 0, rv, id, NULL);     // any number
          mov32r(e, S0, rb);
          if (kind == TA_FLOAT32) {
            sse_rr(e, 0xF2, 0, 0x5A, 0, 0);     // cvtsd2ss
            sse_mem(e, 0xF3, 0, 0x11, 0, S1, S0, 4);
          } else {
            sse_mem(e, 0xF2, 0, 0x11, 0, S1, S0, 8);
          }
        } else {
          guard_int(s, rv, id);                  // a double's ToInt32 steps
          switch (kind) {
          case TA_UINT8C: {
            mov32r(e, t, rv);
            cmp32_i(e, t, 255);
            uint32_t in_range = here_jcc(e, CC_BE);
            op_rr(e, 0, false, OPC(0xC1), 7, t), byte(e, 31);   // sar t, 31: -1 below 0, else 0
            op_rr(e, 0, false, OPC(0xF7), 2, t);                 // not
            alu_i(e, I_AND, 0, t, 255);
            land(e, in_range);
            st8x(e, t, S1, S0);
            break;
          }
          case TA_UINT8: case TA_INT8: st8x(e, rv, S1, S0); break;
          case TA_INT16: case TA_UINT16: byte(e, 0x66); op_mem(e, 0, false, OPC(0x89), rv, S1, S0, 2, 0); break;
          default: op_mem(e, 0, false, OPC(0x89), rv, S1, S0, 4, 0); break;
          }
        }
        back_to(s, -1, merge);
        land(e, next);
      }
      jmp_to(e, TO_SLOW, id);
      cold_end(s);
      s->used &= ~(1u << t);
      // OP_SET_ELEM leaves v on top of the stack: a and b popped, rv kept.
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
      uint32_t fast_done = UINT32_MAX;  // set: the cache as it stands is the cold code's
      if (ic->version && ic->version == rt->global_version && ic->where &&
          !(o == OP_SET_GLOBAL && (ic->slot & GLOBAL_READONLY))) {
        bool lexical = ic->slot & GLOBAL_LEXICAL;
        cmp32mi(e, RT, offsetof(runtime, global_version), ic->version);
        cold_jcc(s, CC_NE);
        mov_i(e, S1, (uint64_t)(uintptr_t)ic->where);
        if (o != OP_SET_GLOBAL || lexical) ld64(e, rr, S1, 0);
        if (lexical) {
          cmp_i(e, rr, (uint32_t)V_UNINIT);
          to_slow(s, CC_E, id);
        }
        if (o == OP_SET_GLOBAL) st64(e, s->v[s->vn - 1].reg, S1, 0);
        fast_done = (uint32_t)e->n;
        cold_begin(s);
      }
      mov_i(e, S1, (uint64_t)(uintptr_t)ic);
      ld32(e, S0, S1, offsetof(inline_cache, version));
      ld32(e, rr, RT, offsetof(runtime, global_version));
      alu(e, CMP, 0, S0, rr);
      to_slow(s, CC_NE, id);
      if (o == OP_SET_GLOBAL) {
        ld32(e, S0, S1, offsetof(inline_cache, slot));
        test_i(e, 0, S0, GLOBAL_READONLY);
        to_slow(s, CC_NE, id);
      }
      ld64(e, S1, S1, offsetof(inline_cache, where));
      ld64(e, rr, S1, 0);
      cmp_i(e, rr, (uint32_t)V_UNINIT);
      to_slow(s, CC_E, id);
      if (o == OP_SET_GLOBAL) st64(e, s->v[s->vn - 1].reg, S1, 0);
      if (fast_done != UINT32_MAX) back_to(s, -1, fast_done), cold_end(s);
      if (o == OP_SET_GLOBAL) s->used &= ~(1u << rr);
      else push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_CALL: {
      // A compiled function is entered directly: its frame built on the machine stack, as call_function builds it,
      // and its code entered at its first cell. A built-in is called through its C entry; anything else goes
      // through jit_call. A throw goes to the interpreter's handlers through a step at this pc.
      // Registers here (the stack is written out): rax the function, r11 the link, rcx its code, rdx its compiled
      // code, esi its mode, rdi this, r8 the arguments (the callee's locals), r9 and rbp temporaries.
      uint32_t n = rd32_at(arg);
      bool this_undefined = s->vn >= n + 2 && s->v[s->vn - n - 2].kind == VK_IMM && s->v[s->vn - n - 2].imm == V_UNDEFINED;
      vflush(s);
      st32i(e, FRAME, offsetof(frame, pc), P);   // the pc, for a stack trace made below
      uint32_t to_c[24], to_c_n = 0, not_function = UINT32_MAX;
      if (n <= 8) {
        call_link *link = &s->links[s->link_n++];
        ld64(e, RAX, SP_, -8 * (int32_t)(n + 1));
        mov_i(e, S1, (uint64_t)(uintptr_t)link);
        cmp64m(e, RAX, S1, offsetof(call_link, fn));
        uint32_t unlinked = here_jcc(e, CC_NE);
        if (this_undefined) ld64(e, RDI, S1, offsetof(call_link, undefined_this));
        else ld32(e, RSI, S1, offsetof(call_link, direct));
        uint32_t linked = here_jmp(e);
        land(e, unlinked);
        mov(e, S0, RAX);
        alu(e, AND, 1, S0, TAG);
        to_c[to_c_n++] = here_jcc(e, CC_NE);                                  // a number
        test_i(e, 1, RAX, 2);
        to_c[to_c_n++] = here_jcc(e, CC_NE);                                  // not a cell
        alu(e, TEST, 1, RAX, RAX);
        to_c[to_c_n++] = here_jcc(e, CC_E);                                   // empty
        ld8(e, S0, RAX, offsetof(cell, type));
        cmp32_i(e, S0, C_OBJECT);
        to_c[to_c_n++] = here_jcc(e, CC_NE);
        ld16(e, S0, RAX, offsetof(object, class_id));
        cmp32_i(e, S0, CL_FUNCTION);
        not_function = here_jcc(e, CC_NE);
        ld64(e, RCX, RAX, offsetof(function, code));
        ld64(e, RDX, RCX, offsetof(code, jit));
        alu(e, TEST, 1, RDX, RDX);
        to_c[to_c_n++] = here_jcc(e, CC_E);                                   // not compiled
        ld32(e, RSI, RDX, offsetof(jit_code, direct));
        alu(e, TEST, 0, RSI, RSI);
        to_c[to_c_n++] = here_jcc(e, CC_E);                                   // not direct
        cmp32mi(e, RDX, offsetof(jit_code, arg_slots), n);
        to_c[to_c_n++] = here_jcc(e, CC_B);                                   // fewer argument slots than arguments
        st64(e, RAX, S1, offsetof(call_link, fn));                            // linked from now on
        st64(e, RDX, S1, offsetof(call_link, callee));
        st32(e, RSI, S1, offsetof(call_link, direct));
        ld32(e, S0, RDX, offsetof(jit_code, need));
        st32(e, S0, S1, offsetof(call_link, need));
        ld32(e, S0, RDX, offsetof(jit_code, local_count));
        st32(e, S0, S1, offsetof(call_link, local_count));
        ld64(e, S0, RDX, offsetof(jit_code, direct_entry));
        st64(e, S0, S1, offsetof(call_link, entry));
        uint32_t this_known = 0;
        if (this_undefined) {
          mov_i(e, RDI, cell_value(rt->global));
          mov_i(e, S0, V_UNDEFINED);
          cmp32_i(e, RSI, 1);
          cmov(e, CC_E, RDI, S0);
          st64(e, RDI, S1, offsetof(call_link, undefined_this));
          this_known = here_jmp(e);
        }
        land(e, linked);
        if (!this_undefined) {
          ld64(e, RDI, SP_, -8 * (int32_t)(n + 2));
          // A sloppy function's this: undefined or null is the global object; an object is itself; else through C.
          cmp32_i(e, RSI, 1);
          uint32_t this_done = here_jcc(e, CC_E);
          cmp_i(e, RDI, (uint32_t)V_UNDEFINED);
          uint32_t global1 = here_jcc(e, CC_E);
          cmp_i(e, RDI, (uint32_t)V_NULL);
          uint32_t global2 = here_jcc(e, CC_E);
          mov(e, S0, RDI);
          alu(e, AND, 1, S0, TAG);
          to_c[to_c_n++] = here_jcc(e, CC_NE);
          test_i(e, 1, RDI, 2);
          to_c[to_c_n++] = here_jcc(e, CC_NE);
          ld8(e, S0, RDI, offsetof(cell, type));
          cmp32_i(e, S0, C_OBJECT);
          to_c[to_c_n++] = here_jcc(e, CC_NE);
          uint32_t this_done2 = here_jmp(e);
          land(e, global1), land(e, global2);
          mov_i(e, RDI, cell_value(rt->global));
          land(e, this_done), land(e, this_done2);
        } else {
          land(e, this_known);
        }
        // Room on the value stack and on the machine stack. The callee's locals begin at the arguments, where the
        // caller pushed them: no copy.
        lea(e, R8, SP_, -8 * (int32_t)n);
        ld32(e, R9, S1, offsetof(call_link, need));
        lea_x(e, RBP, R8, R9, 8, 0);
        cmp64m(e, RBP, RT, offsetof(runtime, stack_end));
        to_c[to_c_n++] = here_jcc(e, CC_A);
        cmp64m(e, RSP, RT, offsetof(runtime, jit_stack_floor));
        to_c[to_c_n++] = here_jcc(e, CC_B);
        // The frame, on the machine stack, and the caller's sp and locals above it.
        alu_i(e, I_SUB, 1, RSP, (int32_t)DIRECT_FRAME);
        st64(e, SP_, RSP, (int32_t)DIRECT_SAVE + 16);
        st64(e, LOCALS, RSP, (int32_t)DIRECT_SAVE + 24);
        mov_i(e, S0, V_UNDEFINED);
        ld32(e, R9, S1, offsetof(call_link, local_count));
        lea_x(e, RCX, R8, R9, 8, 0);                                            // the callee's stack
        lea(e, RDX, RSP, (int32_t)sizeof(frame));                              // its handlers
        st64(e, RAX, RSP, offsetof(frame, fn));
        st64(e, RDI, RSP, offsetof(frame, this_value));
        st64(e, S0, RSP, offsetof(frame, new_target));
        st64(e, R8, RSP, offsetof(frame, args));
        st32i(e, RSP, offsetof(frame, argc), n);
        st64(e, R8, RSP, offsetof(frame, locals));
        st64(e, RCX, RSP, offsetof(frame, stack));
        st64(e, RCX, RSP, offsetof(frame, sp));
        st32i(e, RSP, offsetof(frame, pc), 0);
        st32i(e, RSP, offsetof(frame, handler_count), 0);
        st32i(e, RSP, offsetof(frame, resume_mode), 0);
        st32i(e, RSP, offsetof(frame, delegate_phase), 0);
        st32i(e, RSP, offsetof(frame, state), 0);                             // FS_RUNNING
        st64(e, S0, RSP, offsetof(frame, completion));
        st64(e, S0, RSP, offsetof(frame, aux));
        st64(e, RDX, RSP, offsetof(frame, handlers));
        st64(e, FRAME, RSP, offsetof(frame, caller));
        // The arguments are the first locals already; the rest of the locals undefined (stack slots not cleared).
        lea(e, R9, R8, 8 * (int32_t)n);
        uint32_t loop = (uint32_t)e->n;
        alu(e, CMP, 1, R9, RCX);
        uint32_t filled = here_jcc(e, CC_AE);
        st64(e, S0, R9, 0);
        lea(e, R9, R9, 8);
        byte(e, 0xE9), i32(e, 0), land_at(e, (uint32_t)e->n - 4, loop);
        land(e, filled);
        ld64(e, S1, S1, offsetof(call_link, entry));
        mov(e, FRAME, RSP);
        mov(e, SP_, RCX);
        mov(e, LOCALS, R8);
        call_r(e, S1);
        // Out: the caller's frame current again, the value stack back, and this code's registers reloaded.
        ld64(e, FRAME, RSP, offsetof(frame, caller));
        ld64(e, SP_, RSP, (int32_t)DIRECT_SAVE + 16);
        ld64(e, LOCALS, RSP, (int32_t)DIRECT_SAVE + 24);
        alu_i(e, I_ADD, 1, RSP, (int32_t)DIRECT_FRAME);
      }
      uint32_t called = n <= 8 ? here_jmp(e) : 0, native_called = UINT32_MAX;
      if (not_function != UINT32_MAX) {
        // A built-in function: its C entry called from here with the arguments in place, as call() would.
        land(e, not_function);
        cmp32_i(e, S0, CL_NATIVE);
        to_c[to_c_n++] = here_jcc(e, CC_NE);
        cmp64m(e, RSP, RT, offsetof(runtime, jit_stack_floor));
        to_c[to_c_n++] = here_jcc(e, CC_B);                                   // C's own check will throw
        ld64(e, S0, RAX, offsetof(native, call));
        arg5(e, RAX);                                                          // fn
        arg6_imm(e, V_UNDEFINED);                                              // new_target
        ld64(e, A1, SP_, -8 * (int32_t)(n + 2));                               // this
        mov_i(e, A2, n);
        lea(e, A3, SP_, -8 * (int32_t)n);
        mov(e, A0, RT);
        sync_rt(e);
        call_r(e, S0);
        native_called = here_jmp(e);
      }
      for (uint32_t i = 0; i < to_c_n; i++) land(e, to_c[i]);
      mov(e, A0, RT);
      mov(e, A1, FRAME);
      mov(e, A2, SP_);
      mov_i(e, A3, n);
      mov_i(e, S0, (uint64_t)(uintptr_t)jit_call);
      sync_rt(e);
      call_r(e, S0);
      if (n <= 8) land(e, called);
      if (native_called != UINT32_MAX) land(e, native_called);
      uint32_t id = slow_open(s, P, UINT32_MAX);   // never "next": after a throw the pc is a handler's
      slow_close(s, id);
      cmp_i(e, RAX, (uint32_t)V_EXCEPTION);
      to_slow(s, CC_E, id);
      lea(e, SP_, SP_, -8 * (int32_t)(n + 2));
      int rr = ralloc(s);
      mov(e, rr, RAX);
      push_reg(s, rr);
      break;
    }
    case OP_TO_KEY: {
      // A non-negative integer is its own key; anything else steps.
      pull(s, 1);
      int r = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_int(s, r, id);
      alu(e, TEST, 0, r, r);
      to_slow(s, CC_S, id);
      slow_close(s, id);
      break;
    }
    case OP_GET_BOX: case OP_GET_BOX_CHECK: case OP_GET_CAPTURE: case OP_GET_CAPTURE_CHECK: {
      // A boxed local's value, or a captured variable's: the box from the local, or from the function's boxes.
      // The checked forms step when the variable is not yet initialized, for the interpreter's error.
      uint32_t i = rd32_at(arg);
      bool check = o == OP_GET_BOX_CHECK || o == OP_GET_CAPTURE_CHECK;
      uint32_t id = check ? slow_open(s, P, N) : 0;
      int r = ralloc(s);
      if (o == OP_GET_BOX || o == OP_GET_BOX_CHECK) ld64(e, S0, LOCALS, (int32_t)(8 * i));
      else ld64(e, S0, FRAME, offsetof(frame, fn)), ld64(e, S0, S0, (int32_t)(offsetof(function, boxes) + 8 * i));
      ld64(e, r, S0, offsetof(box, v));
      if (check) {
        cmp_i(e, r, (uint32_t)V_UNINIT);
        to_slow(s, CC_E, id);
      }
      push_reg(s, r);
      if (check) slow_close(s, id);
      break;
    }
    case OP_SET_BOX: case OP_INIT_BOX: case OP_SET_BOX_CHECK:
    case OP_SET_CAPTURE: case OP_INIT_CAPTURE: case OP_SET_CAPTURE_CHECK: {
      // The value stays on the stack.
      uint32_t i = rd32_at(arg);
      bool check = o == OP_SET_BOX_CHECK || o == OP_SET_CAPTURE_CHECK;
      pull(s, 1);
      int r = to_reg(s, s->vn - 1);
      uint32_t id = check ? slow_open(s, P, N) : 0;
      if (o == OP_SET_BOX || o == OP_INIT_BOX || o == OP_SET_BOX_CHECK) ld64(e, S0, LOCALS, (int32_t)(8 * i));
      else ld64(e, S0, FRAME, offsetof(frame, fn)), ld64(e, S0, S0, (int32_t)(offsetof(function, boxes) + 8 * i));
      if (check) {
        ld64(e, S1, S0, offsetof(box, v));
        cmp_i(e, S1, (uint32_t)V_UNINIT);
        to_slow(s, CC_E, id);
      }
      st64(e, r, S0, offsetof(box, v));
      if (check) slow_close(s, id);
      break;
    }
    case OP_THIS: {
      int rr = ralloc(s);
      ld64(e, rr, FRAME, offsetof(frame, this_value));
      push_reg(s, rr);
      break;
    }
    case OP_TO_STRING: {
      // A string stays; a small integer becomes its digits through str_from_int; anything else steps.
      vflush(s);
      uint32_t id = slow_open(s, P, N);
      ld64(e, S0, SP_, -8);
      mov(e, S1, S0);
      alu(e, AND, 1, S1, TAG);
      uint32_t number = here_jcc(e, CC_NE);
      test_i(e, 1, S0, 2);
      to_slow(s, CC_NE, id);                     // not a cell
      alu(e, TEST, 1, S0, S0);
      to_slow(s, CC_E, id);                      // empty
      ld8(e, S1, S0, offsetof(cell, type));
      cmp32_i(e, S1, C_STRING);
      to_slow(s, CC_NE, id);
      uint32_t done = here_jmp(e);
      land(e, number);
      alu(e, CMP, 1, S1, TAG);
      to_slow(s, CC_NE, id);                     // a double
      movsxd(e, A1, S0);
      mov(e, A0, RT);
      mov_i(e, S0, (uint64_t)(uintptr_t)str_from_int);
      sync_rt(e);
      call_r(e, S0);
      st64(e, RAX, SP_, -8);
      land(e, done);
      slow_close(s, id);
      break;
    }
    case OP_MOD: {
      // A non-negative small integer by a positive one: an unsigned divide. Anything else (a negative dividend's -0
      // included) steps. div takes edx:eax, so both are kept around it.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_ints(s, ra, rb, id);
      alu(e, TEST, 0, rb, rb);
      to_slow(s, CC_LE, id);
      alu(e, TEST, 0, ra, ra);
      to_slow(s, CC_S, id);
      int rr = ralloc(s);
      mov32r(e, S0, ra);
      mov32r(e, S1, rb);
      push(e, RAX), push(e, RDX);
      mov32r(e, RAX, S0);
      alu(e, XOR, 0, RDX, RDX);
      div32(e, S1);
      mov32r(e, S0, RDX);
      pop_r(e, RDX), pop_r(e, RAX);
      mov32r(e, rr, S0);
      alu(e, OR, 1, rr, TAG);
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_BIT_AND: case OP_BIT_OR: case OP_BIT_XOR: case OP_SHL: case OP_SAR: case OP_SHR: case OP_MUL: {
      // Both small integers: the 32-bit operation, tagged. >>> past 2^31 - 1, and a product that overflows or is
      // a negative zero, step. A shift's count is in cl, so rcx is kept around it.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      guard_ints(s, ra, rb, id);
      int rr = ralloc(s);
      if (o == OP_MUL) {
        slow *x = &s->slows[id];
        x->op = OP_MUL, x->ra = (int8_t)ra, x->rb = (int8_t)rb, x->rr = (int8_t)rr;
        movsxd(e, S0, ra);
        movsxd(e, S1, rb);
        imul64(e, S0, S1);
        movsxd(e, S1, S0);
        alu(e, CMP, 1, S1, S0);
        to_slow(s, CC_NE, id);                   // past an int32
        alu(e, TEST, 0, S0, S0);
        uint32_t nonzero = here_jcc(e, CC_NE);
        mov32r(e, S1, ra);
        alu(e, OR, 0, S1, rb);
        to_slow(s, CC_S, id);                    // -0
        land(e, nonzero);
        mov32r(e, rr, S0);
      } else if (o == OP_SHL || o == OP_SAR || o == OP_SHR) {
        if (x64_features() & X64_BMI2) {
          shiftx32(e, o == OP_SHL ? PP_66 : o == OP_SHR ? PP_F2 : PP_F3, S0, ra, rb);
        } else {
          mov32r(e, S0, ra);
          mov32r(e, S1, rb);
          push(e, RCX);
          mov32r(e, RCX, S1);
          shift_cl32(e, o == OP_SHL ? 4 : o == OP_SHR ? 5 : 7, S0);
          pop_r(e, RCX);
        }
        if (o == OP_SHR) {
          alu(e, TEST, 0, S0, S0);
          to_slow(s, CC_S, id);
        }
        mov32r(e, rr, S0);
      } else {
        mov32r(e, rr, ra);
        alu(e, o == OP_BIT_AND ? AND : o == OP_BIT_OR ? OR : XOR, 0, rr, rb);
      }
      alu(e, OR, 1, rr, TAG);
      s->slows[id].resume = (uint32_t)e->n;
      vpop(s), vpop(s);
      push_reg(s, rr);
      slow_close(s, id);
      break;
    }
    case OP_DIV: {
      // Two numbers: divided as doubles, the quotient an integer when it is one. Anything else steps.
      pull(s, 2);
      int ra = to_reg(s, s->vn - 2), rb = to_reg(s, s->vn - 1);
      uint32_t id = slow_open(s, P, N);
      number_to_xmm(s, 0, ra, id, NULL);
      number_to_xmm(s, 1, rb, id, NULL);
      sd_op(e, SD_DIV, 0, 1);
      int rr = ralloc(s);
      number_from_xmm0(e, rr);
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
      uint32_t fast_done = UINT32_MAX;  // set: the cache as it stands is the cold code's
      if (ic->shape && !ic->to) {
        hold(s, ic->shape);
        ld64(e, S0, ro, offsetof(object, shape));
        mov_i(e, S1, (uint64_t)(uintptr_t)ic->shape);
        alu(e, CMP, 1, S0, S1);
        cold_jcc(s, CC_NE);
        ld64(e, t, ro, offsetof(object, slots));
        st64(e, rv, t, (int32_t)(8 * ic->slot));
        fast_done = (uint32_t)e->n;
        cold_begin(s);
      }
      mov_i(e, S1, (uint64_t)(uintptr_t)ic);
      ld64(e, S0, ro, offsetof(object, shape));
      ld64(e, t, S1, offsetof(inline_cache, shape));
      alu(e, CMP, 1, S0, t);
      to_slow(s, CC_NE, id);
      ld32(e, S0, S1, offsetof(inline_cache, slot));
      ld64(e, t, ro, offsetof(object, slots));
      st64x(e, rv, t, S0);
      if (fast_done != UINT32_MAX) back_to(s, -1, fast_done), cold_end(s);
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
      vflush(s);
      mov(e, A0, RT);
      if (o == OP_NEW_OBJECT) {
        mov_i(e, S0, (uint64_t)(uintptr_t)obj_new);
      } else {
        lea(e, A1, SP_, -8 * (int32_t)n);
        mov_i(e, A2, n);
        mov_i(e, S0, (uint64_t)(uintptr_t)array_from);
      }
      sync_rt(e);
      call_r(e, S0);
      if (n) lea(e, SP_, SP_, -8 * (int32_t)n);
      int rr = ralloc(s);
      mov(e, rr, RAX);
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
      mov_i(e, S1, (uint64_t)(uintptr_t)ic);
      ld64(e, S0, ro, offsetof(object, shape));
      ld64(e, t, S1, offsetof(inline_cache, shape));
      alu(e, CMP, 1, S0, t);
      to_slow(s, CC_NE, id);
      ld64(e, S0, S1, offsetof(inline_cache, to));
      alu(e, TEST, 1, S0, S0);
      to_slow(s, CC_E, id);                      // no transition cached
      ld32(e, t, S1, offsetof(inline_cache, slot));
      ld32(e, S1, ro, offsetof(object, slot_capacity));
      alu(e, CMP, 0, t, S1);
      to_slow(s, CC_AE, id);
      ld64(e, S1, ro, offsetof(object, slots));
      st64x(e, rv, S1, t);
      st64(e, S0, ro, offsetof(object, shape));
      s->used &= ~(1u << t);
      vpop(s);
      slow_close(s, id);
      break;
    }
    case OP_RETURN:
      pull(s, 1);
      load_entry(e, &s->v[s->vn - 1], RAX);
      jmp_to(e, TO_EXIT, 0);
      vdead(s);
      break;
    case OP_RETURN_UNDEFINED:
      mov_i(e, RAX, V_UNDEFINED);
      jmp_to(e, TO_EXIT, 0);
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
    // A deferred cell never falls through: whatever it left goes on at the next instruction's cell.
    if (ool) { vflush(s); jmp_to(e, TO_CELL, N); P = c->length; }
    else P = resume != UINT32_MAX ? resume : N;
  }
  free(s->defer);
  // The left-out pairs' cells: entered only through the table, with the stack all in the frame.
  for (uint32_t k = 0; k < s->skip_n; k++) {
    skipped *x = &s->skips[k];
    e->cell[x->pc] = (uint32_t)e->n;
    lea(e, SP_, SP_, -8);
    e->cell[x->pc + 1] = (uint32_t)e->n;
    ld64(e, S0, LOCALS, (int32_t)(8 * x->local));
    st64(e, S0, SP_, 0);
    lea(e, SP_, SP_, 8);
    uint32_t to = x->pc + 6, post_n = target[to] ? 0 : x->post_n;
    if (post_n) lea(e, SP_, SP_, -8 * (int32_t)post_n);
    for (uint32_t j = 0; j < post_n; j++) if (x->post[j].kind == VK_REG) ld64(e, x->post[j].reg, SP_, (int32_t)(8 * j));
    jmp_to(e, TO_CELL, to);
    free(x->post);
  }
  free(s->skips);

  // The cold code after the main code: its branches to the main code, and the main code's to it, resolved.
  uint32_t cold_base = (uint32_t)e->n;
  for (size_t i = 0; i < s->cold.n; i++) byte(e, s->cold.b[i]);
  for (size_t i = 0; i < s->cold.fix_n; i++) {
    fixup x = s->cold.fix[i];
    if (e->fix_n == e->fix_cap) {
      e->fix_cap = e->fix_cap ? e->fix_cap * 2 : 256;
      if (!(e->fix = realloc(e->fix, e->fix_cap * sizeof *e->fix))) abort();
    }
    x.at += cold_base;
    e->fix[e->fix_n++] = x;
  }
  free(s->cold.b), free(s->cold.fix);

  // The slow stubs, out of line.
  for (size_t i = 0; i < s->slow_n; i++) {
    slow *x = &s->slows[i];
    x->at = (uint32_t)e->n;
    if (x->op) number_stub(s, x);
    write_out(e, x->pre, x->pre_n);
    call_step(e, x->pc);
    if (x->next == UINT32_MAX) { dispatch(e); continue; }  // a throw: on at the handler's pc
    cmp32_i(e, PCR, x->next);
    uint32_t elsewhere = here_jcc(e, CC_NE);
    // The next cell takes the stack in registers, unless it is a jump target: there it is all in the frame.
    uint32_t post_n = target[x->next] ? 0 : x->post_n;
    if (post_n) lea(e, SP_, SP_, -8 * (int32_t)post_n);
    for (uint32_t j = 0; j < post_n; j++) if (x->post[j].kind == VK_REG) ld64(e, x->post[j].reg, SP_, (int32_t)(8 * j));
    jmp_to(e, TO_CELL, x->next);
    land(e, elsewhere);
    dispatch(e);
  }

  for (size_t i = 0; i < e->fix_n; i++) {
    fixup *x = &e->fix[i];
    uint32_t to = x->kind == TO_EXIT ? e->exit : x->kind == TO_SLOW ? s->slows[x->target].at
                : x->kind == TO_COLD ? cold_base + x->target : x->kind == TO_AT ? x->target : e->cell[x->target];
    land_at(e, x->at, to);
  }

  jit_code *j = NULL;
  uint8_t *at = place(e->b, e->n);
  compiled_bytes = e->n;
  // VEX_JIT_BYTES=dir: each compile's machine code to dir/<n>.bin, to read with a disassembler.
  static const char *bytes_dir = (const char *)1;
  static unsigned bytes_n;
  if (bytes_dir == (const char *)1) bytes_dir = getenv("VEX_JIT_BYTES");
  if (bytes_dir) {
    char path[512];
    snprintf(path, sizeof path, "%s/%u.bin", bytes_dir, bytes_n++);
    FILE *fp = fopen(path, "wb");
    if (fp) fwrite(e->b, 1, e->n, fp), fclose(fp);
  }
  if (!at) {
    free(table), free(s->links), free(s->held);
  } else {
    if (!(j = calloc(1, sizeof *j))) abort();
    j->table = table;
    j->links = s->links, j->link_count = s->link_n;
    j->held = s->held, j->held_n = s->held_n;
    for (uint32_t P = 0; P < c->length; P += 1 + operand_bytes[bytes[P]])
      table[P] = (uint64_t)(uintptr_t)(at + e->cell[P]);
    j->entry = at, j->length = c->length, j->start = (void *)(uintptr_t)table[0];
    j->direct_entry = at + direct_entry;
    if (!(c->flags & (CODE_CLASS_CTOR | CODE_GENERATOR | CODE_ASYNC)) && c->handler_depth <= DIRECT_HANDLERS)
      j->direct = (c->flags & (CODE_STRICT | CODE_ARROW)) ? 1 : 2;
    j->arg_slots = c->arg_slots, j->local_count = c->local_count, j->need = c->local_count + c->stack_size;
  }
  for (size_t i = 0; i < s->slow_n; i++) free(s->slows[i].pre), free(s->slows[i].post);
  free(s->slows), free(s->v), free(target), free(e->b), free(e->fix), free(e->cell);
  return j;
}

// VEX_JIT_STATS=1: at exit, to stderr, what the JIT compiled and how long compiling took.
static int stats = -1;
static uint64_t stat_ns, stat_bytecode, stat_machine, stat_functions, stat_refused;
static void print_stats(void) {
  unsigned f = x64_features();
  fprintf(stderr, "jit: x86-64%s%s%s%s\n", f & X64_AVX2 ? " avx2" : "", f & X64_BMI2 ? " bmi2" : "", f & X64_LZCNT ? " lzcnt" : "",
          f & X64_POPCNT ? " popcnt" : "");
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

// From C into compiled code: the callee-saved registers saved once (rsi and rdi too on Windows), the runtime and
// the tag set, the code's entry called with the frame and the cell to start at.
typedef value (*trampoline_fn)(runtime *rt, frame *f, void *cell, void *entry);
static trampoline_fn trampoline;

static trampoline_fn make_trampoline(void) {
  emitter t = { 0 };
  static const int saved[] = { RBX, RBP, R12, R13, R14, R15
#if WIN64_ABI
    , RSI, RDI
#endif
  };
  int count = (int)(sizeof saved / sizeof *saved);
  for (int k = 0; k < count; k++) push(&t, saved[k]);
  // In: rsp 8 past a multiple of 16; an even count of pushes keeps that, and 8 more makes the call's rsp aligned.
  alu_i(&t, I_SUB, 1, RSP, 8);
#if WIN64_ABI
  mov(&t, RT, RCX), mov(&t, FRAME, RDX), mov(&t, S0, R8), mov(&t, S1, R9);
#else
  mov(&t, RT, RDI), mov(&t, FRAME, RSI), mov(&t, S0, RDX), mov(&t, S1, RCX);
#endif
  mov_i(&t, TAG, TAG_NUMBER);
  call_r(&t, S1);
  alu_i(&t, I_ADD, 1, RSP, 8);
  for (int k = count - 1; k >= 0; k--) pop_r(&t, saved[k]);
  ret(&t);
  void *at = place(t.b, t.n);
  free(t.b);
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

#endif
