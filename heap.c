// The heap: allocation and a mark-and-sweep collector that never moves a cell. Roots are the runtime's own values,
// the value stack, protected values, and every word on the host thread's C stack that is the address of a cell: C
// code (the engine's and the host's) may hold values in locals across a collection, as JavaScriptCore allows.
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

void (*class_trace[CL_COUNT])(runtime *rt, object *o);
void (*class_finalize[CL_COUNT])(runtime *rt, object *o);
bool (*class_weak_propagate[CL_COUNT])(runtime *rt, object *o);  // marks what a live key keeps; true if any
void (*class_weak_clear[CL_COUNT])(runtime *rt, object *o);      // drops what died

typedef struct { cell **items; size_t count, capacity; } cell_stack;
static _Thread_local cell_stack marking, weak_seen;
static _Thread_local cell_stack fixups;  // the live shapes and code met while marking: their caches are checked

static void stack_push(cell_stack *s, cell *c) {
  if (s->count == s->capacity) {
    s->capacity = s->capacity ? s->capacity * 2 : 1024;
    s->items = realloc(s->items, s->capacity * sizeof *s->items);
    if (!s->items) abort();
  }
  s->items[s->count++] = c;
}

// ---- Allocation. A cell of up to 512 bytes lives in a 64 KiB block of cells of one size class (16-byte steps),
// allocated from the class's free list or else bumped from its newest block; a larger cell is its own allocation.
// Whether a word names a cell, for the conservative scan, is a lookup of its block (or of the large cell) in a small
// set and a check of its offset, not a set of every cell.
#define BLOCK_SIZE ((uintptr_t)64 * 1024)
#define CLASSES 32
#define CELL_FREE 0xFF

typedef struct block {
  struct block *next;
  uint32_t cell_size, capacity, bump, live;
  int cls;
  uint32_t marks;  // cells marked in this collection
  bool owns;       // a cell here owns memory outside the heap (a shape, code, an object's storage): the sweep visits
} block;

// A cell in a block (not a large one, which has a size past the classes) and its block.
static inline block *block_of(const cell *c) { return (block *)((uintptr_t)c & ~(BLOCK_SIZE - 1)); }
#define BLOCK_START ((sizeof(block) + 15) & ~(size_t)15)

typedef struct { void **items; size_t size, count; } pointer_set;

#define SPARE_BLOCKS 160  // empty blocks kept for reuse (10 MiB, more than one collection's 8 MiB of garbage):
                          // as JavaScriptCore keeps its blocks, rather than returning each to malloc

struct heap {
  block *blocks;
  void *spare[SPARE_BLOCKS];
  int spare_count;
  block *current[CLASSES];
  cell *free[CLASSES];
  cell *large;
  pointer_set block_set, large_set;
  cell_stack finalizable;  // objects whose class has a finalizer: only these are visited for it
};

static size_t hash_pointer(const void *p) {
  uint64_t x = (uint64_t)(uintptr_t)p >> 3;
  x ^= x >> 31, x *= 0x9E3779B97F4A7C15ull, x ^= x >> 29;
  return (size_t)x;
}
static void set_add(pointer_set *s, void *p) {
  if ((s->count + 1) * 2 > s->size) {
    void **old = s->items;
    size_t old_size = s->size;
    s->size = old_size ? old_size * 2 : 256;
    s->items = calloc(s->size, sizeof *s->items);
    if (!s->items) abort();
    s->count = 0;
    for (size_t i = 0; i < old_size; i++) if (old[i]) set_add(s, old[i]);
    free(old);
  }
  size_t mask = s->size - 1, i = hash_pointer(p) & mask;
  while (s->items[i]) i = (i + 1) & mask;
  s->items[i] = p, s->count++;
}
static bool set_has(const pointer_set *s, const void *p) {
  if (!s->size) return false;
  size_t mask = s->size - 1, i = hash_pointer(p) & mask;
  while (s->items[i]) {
    if (s->items[i] == p) return true;
    i = (i + 1) & mask;
  }
  return false;
}
static void set_clear(pointer_set *s) { free(s->items); s->items = NULL, s->size = s->count = 0; }

static struct heap *heap_of(runtime *rt) {
  if (!rt->heap && !(rt->heap = calloc(1, sizeof *rt->heap))) abort();
  return rt->heap;
}

static void *block_memory(void) {
#if defined(_WIN32)
  return _aligned_malloc(BLOCK_SIZE, BLOCK_SIZE);
#else
  void *p = NULL;
  return posix_memalign(&p, BLOCK_SIZE, BLOCK_SIZE) ? NULL : p;
#endif
}
static void block_release(void *p) {
#if defined(_WIN32)
  _aligned_free(p);
#else
  free(p);
#endif
}

static block *block_new(runtime *rt, struct heap *h, int cls) {
  block *b = h->spare_count ? h->spare[--h->spare_count] : block_memory();
  if (!b) {
    gc_collect(rt);
    if (!(b = block_memory())) { fputs("vex: out of memory\n", stderr); abort(); }
  }
  b->cell_size = (uint32_t)(cls + 1) * 16;
  b->capacity = (uint32_t)((BLOCK_SIZE - BLOCK_START) / b->cell_size);
  b->bump = 0, b->live = 0, b->cls = cls, b->marks = 0, b->owns = false;
  b->next = h->blocks, h->blocks = b;
  h->current[cls] = b;
  set_add(&h->block_set, b);
  return b;
}

static inline cell *block_cell(block *b, uint32_t i) { return (cell *)((char *)b + BLOCK_START + (size_t)i * b->cell_size); }

// Does this word name a cell?
static bool is_cell_address(struct heap *h, uintptr_t p) {
  if (!p || (p & 7)) return false;
  block *b = (block *)(p & ~(BLOCK_SIZE - 1));
  if (set_has(&h->block_set, b)) {
    uintptr_t first = (uintptr_t)b + BLOCK_START;
    if (p < first || (p - first) % b->cell_size) return false;
    if ((p - first) / b->cell_size >= b->bump) return false;
    return ((cell *)p)->type != CELL_FREE;
  }
  return set_has(&h->large_set, (void *)p);
}

// A cell whose first `zeroed` bytes are zero; the caller writes the rest (a string's text).
static void *alloc_cell(runtime *rt, int type, size_t size, size_t zeroed);
void *gc_alloc(runtime *rt, int type, size_t size) { return alloc_cell(rt, type, size, size); }
void *gc_alloc_filled(runtime *rt, int type, size_t size, size_t header) { return alloc_cell(rt, type, size, header); }

static void *alloc_cell(runtime *rt, int type, size_t size, size_t zeroed) {
  if (rt->allocated > rt->threshold && !rt->gc_paused) gc_collect(rt);
  struct heap *h = heap_of(rt);
  cell *c;
  if (size <= CLASSES * 16) {
    int cls = (int)((size + 15) / 16) - 1;
    if (cls < 0) cls = 0;
    if ((c = h->free[cls])) {
      h->free[cls] = c->next;
    } else {
      block *b = h->current[cls];
      if (!b || b->bump == b->capacity) b = block_new(rt, h, cls);
      c = block_cell(b, b->bump++);
    }
    // Inline 16-byte stores (cells are 16-byte multiples): a call to bzero costs more than these few.
    uint64_t *w = (uint64_t *)(void *)c;
    for (size_t i = 0, n = (zeroed + 15) / 16; i < n; i++) {
      w[2 * i] = 0, w[2 * i + 1] = 0;
#if defined(__GNUC__)
      __asm__ volatile("" ::: "memory");  // kept as stores, not turned back into a call
#endif
    }
  } else {
    if (!(c = calloc(1, size))) {
      gc_collect(rt);
      if (!(c = calloc(1, size))) { fputs("vex: out of memory\n", stderr); abort(); }
    }
    c->next = h->large, h->large = c;
    set_add(&h->large_set, c);
  }
  c->type = (uint8_t)type, c->size = (uint32_t)size;
  if ((type == C_SHAPE || type == C_CODE) && size <= CLASSES * 16) block_of(c)->owns = true;
  rt->allocated += size;
  return c;
}

// Every allocated cell: in the blocks, then the large ones. `c` is the cell; `body` may not free blocks.
#define EACH_CELL(h, c, body)                                                        \
  do {                                                                               \
    for (block *b_ = (h)->blocks; b_; b_ = b_->next)                                 \
      for (uint32_t i_ = 0; i_ < b_->bump; i_++) {                                   \
        cell *c = block_cell(b_, i_);                                                \
        if (c->type == CELL_FREE) continue;                                          \
        body                                                                         \
      }                                                                              \
    for (cell *c = (h)->large; c; c = c->next) { body }                              \
  } while (0)

void gc_account(runtime *rt, ptrdiff_t bytes) {
  if (bytes > 0) rt->allocated += (size_t)bytes;
}

// ---- Marking.
void gc_mark_cell(runtime *rt, cell *c) {
  (void)rt;
  if (!c || c->marked) return;
  c->marked = 1;
  if (c->size <= CLASSES * 16) block_of(c)->marks++;
  stack_push(&marking, c);
}
void gc_mark_value(runtime *rt, value v) { if (is_cell(v)) gc_mark_cell(rt, as_cell(v)); }
static void mark_values(runtime *rt, const value *v, size_t count) {
  for (size_t i = 0; i < count; i++) if (is_cell(v[i])) gc_mark_cell(rt, as_cell(v[i]));
}
void gc_note_finalizable(runtime *rt, object *o) { stack_push(&heap_of(rt)->finalizable, &o->h); }
void gc_note_storage(cell *c) { if (c->size <= CLASSES * 16) block_of(c)->owns = true; }

void gc_note_weak(runtime *rt, object *o) { (void)rt; stack_push(&weak_seen, &o->h); }
bool gc_is_marked(value v) { return !is_cell(v) || as_cell(v)->marked; }

static void trace_object(runtime *rt, object *o) {
  gc_mark_cell(rt, &o->shape->h);
  if (o->proto) gc_mark_cell(rt, &o->proto->h);
  uint32_t count = o->shape->dictionary ? o->shape->count + o->shape->deleted : o->shape->count;
  if (count > o->slot_capacity) count = o->slot_capacity;
  mark_values(rt, o->slots, count);
  if (o->elements && o->class_id != CL_TYPED_ARRAY) mark_values(rt, o->elements, o->length < o->capacity ? o->length : o->capacity);
  switch (o->class_id) {
  case CL_FUNCTION: {
    function *f = (function *)o;
    gc_mark_cell(rt, &f->code->h);
    gc_mark_value(rt, f->home), gc_mark_value(rt, f->fields);
    for (uint32_t i = 0; i < f->box_count; i++) if (f->boxes[i]) gc_mark_cell(rt, &f->boxes[i]->h);
    break;
  }
  case CL_NATIVE: {
    native *n = (native *)o;
    gc_mark_value(rt, n->data[0]), gc_mark_value(rt, n->data[1]);
    break;
  }
  case CL_BOUND: {
    bound *b = (bound *)o;
    gc_mark_value(rt, b->target), gc_mark_value(rt, b->this_value);
    mark_values(rt, b->argv, b->argc);
    break;
  }
  case CL_ERROR: case CL_BOOLEAN: case CL_NUMBER: case CL_STRING: case CL_SYMBOL: case CL_BIGINT: case CL_DATE:
    gc_mark_value(rt, ((wrapper *)o)->inner);
    break;
  default:
    break;
  }
  if (class_trace[o->class_id]) class_trace[o->class_id](rt, o);
  if (o->class_id == CL_API && rt->trace_api) rt->trace_api(rt, o);
}

static void trace(runtime *rt, cell *c) {
  switch (c->type) {
  case C_STRING: case C_BIGINT: break;
  case C_SYMBOL: gc_mark_value(rt, ((symbol *)c)->description), gc_mark_value(rt, ((symbol *)c)->registered); break;
  case C_OBJECT: trace_object(rt, (object *)c); break;
  case C_SHAPE: shape_mark(rt, (shape *)c); stack_push(&fixups, c); break;
  case C_CODE: {
    stack_push(&fixups, c);
    code *k = (code *)c;
    mark_values(rt, k->constants, k->constant_count);
    gc_mark_value(rt, k->name), gc_mark_value(rt, k->source_url);
    if (k->source) gc_mark_cell(rt, &k->source->h);
    jit_mark(rt, k);
    break;
  }
  case C_BOX: gc_mark_value(rt, ((box *)c)->v); break;
  case C_ACCESSOR: gc_mark_value(rt, ((accessor *)c)->getter), gc_mark_value(rt, ((accessor *)c)->setter); break;
  case C_FRAME: frame_mark(rt, (frame *)c); break;
  case C_HOLDER: break;
  }
}

static void drain(runtime *rt) {
  while (marking.count) trace(rt, marking.items[--marking.count]);
}

// Every word between here and the top of the thread's stack that names a cell. Registers are spilled first.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
// Reading the whole stack, other frames' redzones included, is the point: exempt from the address sanitizer.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
__attribute__((no_sanitize("address")))
#endif
#endif
static void scan_c_stack(runtime *rt) {
  struct heap *h = heap_of(rt);
  jmp_buf registers;
  setjmp(registers);
  volatile uintptr_t here = (uintptr_t)&registers;
  uintptr_t top = rt->stack_base;
#if defined(_WIN32)
  ULONG_PTR low, high;
  GetCurrentThreadStackLimits(&low, &high);
  top = (uintptr_t)high;
#elif defined(__APPLE__)
  top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
#else
  pthread_attr_t attributes;
  void *address;
  size_t size;
  if (!pthread_getattr_np(pthread_self(), &attributes)) {
    pthread_attr_getstack(&attributes, &address, &size);
    top = (uintptr_t)address + size;
    pthread_attr_destroy(&attributes);
  }
#endif
  for (uintptr_t p = here & ~(uintptr_t)7; p < top; p += sizeof(uintptr_t)) {
    uintptr_t word = *(uintptr_t *)p;
    if (is_cell_address(h, word)) gc_mark_cell(rt, (cell *)word);
  }
  // The registers, in case the jmp_buf lies above `here` on this platform.
  const uintptr_t *saved = (const uintptr_t *)(const void *)&registers;
  for (size_t i = 0; i < sizeof(registers) / (sizeof(uintptr_t)); i++)
    if (is_cell_address(h, saved[i])) gc_mark_cell(rt, (cell *)saved[i]);
}

static void mark_roots(runtime *rt) {
  mark_values(rt, rt->intrinsics, I_COUNT);
  mark_values(rt, rt->symbols, S_COUNT);
  for (int i = 0; i < A_COUNT; i++) if (rt->atoms[i]) gc_mark_cell(rt, &rt->atoms[i]->h);
  gc_mark_value(rt, rt->symbol_registry);
  if (rt->global) gc_mark_cell(rt, &rt->global->h);
  if (rt->global_lexicals) gc_mark_cell(rt, &rt->global_lexicals->h);
  for (int i = 0; i < CL_COUNT; i++) if (rt->empty_shapes[i]) gc_mark_cell(rt, &rt->empty_shapes[i]->h);
  if (rt->array_shape) gc_mark_cell(rt, &rt->array_shape->h);
  if (rt->regexp_result_shape) gc_mark_cell(rt, &rt->regexp_result_shape->h);
  if (rt->has_exception) gc_mark_value(rt, rt->exception);
  for (size_t i = rt->job_head; i != rt->job_tail; i = (i + 1) % rt->job_capacity) {
    job *j = &rt->jobs[i];
    gc_mark_value(rt, j->fn), gc_mark_value(rt, j->argument), gc_mark_value(rt, j->extra);
  }
  for (size_t i = 0; i < rt->protect_size; i++) if (rt->protects[i].count) gc_mark_value(rt, rt->protects[i].v);
  for (root_range *r = rt->roots; r; r = r->next) mark_values(rt, r->start, r->count);
  // The value stack: a frame's stack slots are not cleared when it is entered, so a slot above a frame's top may
  // hold a value from an earlier call. Its words count as the C stack's do: only those naming a cell.
  if (rt->stack) {
    struct heap *h = heap_of(rt);
    for (value *v = rt->stack; v < rt->stack_top; v++)
      if (is_cell(*v) && is_cell_address(h, (uintptr_t)*v)) gc_mark_cell(rt, as_cell(*v));
  }
  scan_c_stack(rt);
}

static void settle_weak(runtime *rt) {
  // Ephemerons: a WeakMap value lives while its key does, which marking may change; repeat until nothing does.
  bool changed;
  do {
    changed = false;
    for (size_t i = 0; i < weak_seen.count; i++) {
      object *o = (object *)weak_seen.items[i];
      if (class_weak_propagate[o->class_id] && class_weak_propagate[o->class_id](rt, o)) changed = true;
    }
    drain(rt);
  } while (changed);
  for (size_t i = 0; i < weak_seen.count; i++) {
    object *o = (object *)weak_seen.items[i];
    if (class_weak_clear[o->class_id]) class_weak_clear[o->class_id](rt, o);
  }
  drain(rt);  // a registry's held values, queued for cleanup, are kept
  weak_seen.count = 0;
}

static void finalize(runtime *rt, object *o) {
  if (class_finalize[o->class_id]) class_finalize[o->class_id](rt, o);
  if (o->class_id == CL_API && rt->finalize_api) rt->finalize_api(rt, o);
}

static void free_cell(runtime *rt, cell *c) {
  switch (c->type) {
  case C_OBJECT: {
    // Only an object whose slots or elements were allocated apart owns anything to free.
    object *o = (object *)c;
    if ((o->slots && !(o->flags & O_INLINE_SLOTS)) || (o->elements && !(o->flags & O_INLINE_ELEMENTS))) obj_free_storage(rt, o);
    break;
  }
  case C_SHAPE: {
    shape *s = (shape *)c;
    free(s->entries), free(s->table), free(s->children);
    break;
  }
  case C_CODE: {
    code *k = (code *)c;
    free(k->bytes), free(k->constants), free(k->caches), free(k->captures), free(k->lines), free(k->spans);
    jit_free(k);
    break;
  }
  default:
    break;
  }
}

void gc_collect(runtime *rt) {
  if (rt->gc_paused) return;
  memset(rt->json_keys, 0, sizeof rt->json_keys);  // a cached key may be an atom about to be swept
  rt->gc_paused = 1;
  mark_roots(rt);
  drain(rt);
  settle_weak(rt);
  atoms_sweep(rt);
  // Shapes' transitions to dead shapes, and inline caches of dead shapes, are dropped before the sweep frees them.
  struct heap *h = heap_of(rt);
  for (size_t f = 0; f < fixups.count; f++) {
    cell *c = fixups.items[f];
    if (c->type == C_SHAPE) {
      shape *s = (shape *)c;
      uint32_t kept = 0;
      for (uint32_t i = 0; i < s->child_count; i++) if (s->children[i]->h.marked) s->children[kept++] = s->children[i];
      s->child_count = kept;
    } else if (c->type == C_CODE) {
      code *k = (code *)c;
      jit_sweep(k);
      for (uint32_t i = 0; i < k->cache_count; i++)
      {
        inline_cache *x = &k->caches[i];
        bool dead = (x->shape && !x->shape->h.marked) ||
                    (x->holder && (!x->holder->h.marked || !x->proto->h.marked || !x->proto_shape->h.marked ||
                                   !x->holder_shape->h.marked)) ||
                    (x->to && !x->to->h.marked);
        if (dead) { x->shape = NULL; x->holder = NULL; x->to = NULL; }
      }
    }
  }
  fixups.count = 0;
  // Finalizers run before anything is freed, with the marks still in place: one may look at another cell and
  // ask whether it lives. Only objects of classes with a finalizer are visited, recorded when they were made.
  size_t kept = 0;
  for (size_t f = 0; f < h->finalizable.count; f++) {
    cell *c = h->finalizable.items[f];
    if (c->marked) h->finalizable.items[kept++] = c;
    else finalize(rt, (object *)c);
  }
  h->finalizable.count = kept;
  // The sweep: dead cells release what they own and join their class's free list, rebuilt here; a block left
  // empty goes back to the system.
  size_t live = 0;
  for (int i = 0; i < CLASSES; i++) h->free[i] = NULL;
  // One pass over each block, from its end, so its free cells join the list in address order. A block with nothing
  // marked and nothing owning memory apart is emptied whole, its cells untouched, as JavaScriptCore frees a block
  // whose mark bits are all clear.
  for (block **link = &h->blocks; *link;) {
    block *b = *link;
    if (!b->marks && !b->owns && h->current[b->cls] != b) {
      *link = b->next;
      if (h->spare_count < SPARE_BLOCKS) h->spare[h->spare_count++] = b;
      else block_release(b);
      continue;
    }
    b->marks = 0;
    uint32_t count = 0;
    cell *list = h->free[b->cls];
    for (uint32_t i = b->bump; i-- > 0;) {
      cell *c = block_cell(b, i);
      if (c->type != CELL_FREE) {
        if (c->marked) { c->marked = 0, live += c->size, count++; continue; }
        free_cell(rt, c);
        c->type = CELL_FREE;
      }
      c->next = list, list = c;
    }
    b->live = count;
    if (!count && h->current[b->cls] != b) {
      *link = b->next;
      if (h->spare_count < SPARE_BLOCKS) h->spare[h->spare_count++] = b;
      else block_release(b);
      continue;
    }
    h->free[b->cls] = list;
    link = &b->next;
  }
  set_clear(&h->block_set);
  for (block *b = h->blocks; b; b = b->next) set_add(&h->block_set, b);
  set_clear(&h->large_set);
  for (cell **link = &h->large; *link;) {
    cell *c = *link;
    if (c->marked) {
      c->marked = 0, live += c->size;
      set_add(&h->large_set, c);
      link = &c->next;
    } else {
      *link = c->next;
      free_cell(rt, c);
      free(c);
    }
  }
  rt->live = live, rt->allocated = 0;
  rt->threshold = live > (8u << 20) ? live : (8u << 20);
  rt->gc_paused = 0;
}

void gc_free_all(runtime *rt) {
  struct heap *h = heap_of(rt);
  EACH_CELL(h, c, { if (c->type == C_OBJECT) finalize(rt, (object *)c); });
  EACH_CELL(h, c, { free_cell(rt, c); });
  for (block *b = h->blocks, *next; b; b = next) next = b->next, block_release(b);
  while (h->spare_count) block_release(h->spare[--h->spare_count]);
  for (cell *c = h->large, *next; c; c = next) next = c->next, free(c);
  set_clear(&h->block_set), set_clear(&h->large_set);
  free(h->finalizable.items);
  free(h), rt->heap = NULL;
  free(rt->protects), rt->protects = NULL, rt->protect_size = rt->protect_count = 0;
}

// ---- Protected values: JSValueProtect counts, kept until the count returns to zero.
static protect_entry *protect_slot(runtime *rt, value v, bool insert) {
  if (insert && (rt->protect_count + 1) * 2 > rt->protect_size) {
    protect_entry *old = rt->protects;
    size_t old_size = rt->protect_size;
    rt->protect_size = old_size ? old_size * 2 : 256;
    rt->protects = calloc(rt->protect_size, sizeof *rt->protects);
    rt->protect_count = 0;
    for (size_t i = 0; i < old_size; i++)
      if (old[i].count) {
        protect_entry *e = protect_slot(rt, old[i].v, true);
        *e = old[i];
        rt->protect_count++;
      }
    free(old);
  }
  if (!rt->protect_size) return NULL;
  size_t mask = rt->protect_size - 1, i = hash_pointer((void *)(uintptr_t)v) & mask;
  protect_entry *tombstone = NULL;
  while (rt->protects[i].v) {
    if (rt->protects[i].v == v && rt->protects[i].count) return &rt->protects[i];
    if (!rt->protects[i].count && !tombstone) tombstone = &rt->protects[i];
    i = (i + 1) & mask;
  }
  if (!insert) return NULL;
  return tombstone ? tombstone : &rt->protects[i];
}

void gc_protect(runtime *rt, value v) {
  if (!is_cell(v)) return;
  protect_entry *e = protect_slot(rt, v, true);
  if (!e->v) rt->protect_count++;  // a fresh slot; a released one is reused without counting again
  e->v = v, e->count++;
}

void gc_unprotect(runtime *rt, value v) {
  if (!is_cell(v)) return;
  protect_entry *e = protect_slot(rt, v, false);
  if (e && e->count) e->count--;
}

void gc_push_roots(runtime *rt, root_range *range, value *start, size_t count) {
  range->start = start, range->count = count, range->next = rt->roots;
  rt->roots = range;
}
void gc_pop_roots(runtime *rt, root_range *range) { rt->roots = range->next; }
