// The engine's core: values, heap cells, strings, objects, functions, the runtime and the bytecode. Every part of the
// engine includes this; the host does not (it includes api/JavaScriptCore/JavaScriptCore.h).
#ifndef VEX_ENGINE_H
#define VEX_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// ---- Values: JavaScriptCore's 64-bit encoding, so a value, a JSValueRef and (for an object) a JSObjectRef are the
// same bits. A cell pointer is stored as is; an int32 under the number tag; a double offset by 2^49; the others have
// bit 1 set. Zero is never a value.
typedef uint64_t value;

#define TAG_NUMBER 0xFFFE000000000000ull
#define DOUBLE_OFFSET (1ull << 49)
#define TAG_OTHER 0x2ull
#define V_EMPTY 0x00ull       // a hole in an array, an absent value; never seen by JavaScript
#define V_NULL 0x02ull
#define V_FALSE 0x06ull
#define V_TRUE 0x07ull
#define V_UNDEFINED 0x0Aull
#define V_UNINIT 0x12ull      // a let, const or class binding before its declaration has run
#define V_EXCEPTION 0x16ull   // returned when an exception is pending in the runtime
#define V_STEP 0x1Aull        // interp_step ran one instruction: the frame's pc and sp say where it stands

static inline bool is_int(value v) { return (v & TAG_NUMBER) == TAG_NUMBER; }
static inline bool is_number(value v) { return (v & TAG_NUMBER) != 0; }
static inline bool is_cell(value v) { return v && !(v & (TAG_NUMBER | TAG_OTHER)); }
static inline bool is_undefined(value v) { return v == V_UNDEFINED; }
static inline bool is_nullish(value v) { return v == V_UNDEFINED || v == V_NULL; }
static inline bool is_bool(value v) { return v == V_TRUE || v == V_FALSE; }
static inline int32_t as_int(value v) { return (int32_t)(uint32_t)v; }
static inline value make_int(int32_t i) { return TAG_NUMBER | (uint32_t)i; }
static inline value make_bool(bool b) { return b ? V_TRUE : V_FALSE; }
static inline double as_double(value v) {
  if (is_int(v)) return (double)as_int(v);
  union { uint64_t u; double d; } x = { v - DOUBLE_OFFSET };
  return x.d;
}
static inline value make_double(double d) {
  union { double d; uint64_t u; } x = { d };
  if (d != d) x.u = 0x7FF8000000000000ull;
  return x.u + DOUBLE_OFFSET;
}
static inline value make_number(double d) {
  if (d >= -2147483648.0 && d <= 2147483647.0) {
    int32_t i = (int32_t)d;
    if ((double)i == d && !(i == 0 && 1 / d < 0)) return make_int(i);
  }
  return make_double(d);
}

// ---- Cells: everything the collector manages starts with this header.
enum cell_type { C_STRING, C_SYMBOL, C_BIGINT, C_OBJECT, C_SHAPE, C_CODE, C_BOX, C_FRAME, C_ACCESSOR, C_HOLDER };

typedef struct cell {
  uint8_t type;
  uint8_t marked;
  uint16_t bits;      // per type
  uint32_t size;      // bytes, for accounting
  struct cell *next;  // every cell, for the sweep
} cell;

static inline cell *as_cell(value v) { return (cell *)(uintptr_t)v; }
static inline value cell_value(const void *c) { return (value)(uintptr_t)c; }
static inline bool is_type(value v, int type) { return is_cell(v) && as_cell(v)->type == type; }

typedef struct runtime runtime;

// ---- Strings: Latin-1 when every unit fits, UTF-16 otherwise. An interned string (an atom) is also a property key.
enum { STR_WIDE = 1, STR_ATOM = 2, STR_INDEX = 4 /* an atom that spells an array index: index holds it */ };
typedef struct string {
  cell h;
  uint32_t length;
  uint32_t hash;      // 0 until computed
  uint32_t index;     // with STR_INDEX
  union { uint8_t narrow[1]; uint16_t wide[1]; } u;
} string;

static inline bool is_string(value v) { return is_type(v, C_STRING); }
static inline string *as_string(value v) { return (string *)as_cell(v); }
static inline uint16_t str_at(const string *s, uint32_t i) { return (s->h.bits & STR_WIDE) ? s->u.wide[i] : s->u.narrow[i]; }

typedef struct symbol {
  cell h;
  value description;  // a string or undefined
  value registered;   // Symbol.for's key, or V_EMPTY
  bool is_private;    // a class's #name
} symbol;
static inline bool is_symbol(value v) { return is_type(v, C_SYMBOL); }

typedef struct bigint {
  cell h;
  uint32_t count;     // limbs, least significant first, no high zero limb
  bool negative;
  uint32_t limbs[];
} bigint;
static inline bool is_bigint(value v) { return is_type(v, C_BIGINT); }

// A property key: an atom (an interned string that is not an index), a symbol, or an array index as an int value.
typedef value key;
#define KEY_NONE V_EMPTY
static inline bool key_is_index(key k) { return is_int(k); }
static inline uint32_t key_index(key k) { return (uint32_t)k; }
static inline key index_key(uint32_t i) { return TAG_NUMBER | i; }

// ---- Shapes: the layout of an object's properties, shared by objects built the same way.
enum { P_WRITABLE = 1, P_ENUMERABLE = 2, P_CONFIGURABLE = 4, P_ACCESSOR = 8, P_DEFAULT = 7 };
typedef struct { key k; uint8_t flags; } shape_entry;
typedef struct shape {
  cell h;
  struct shape *parent;     // the shape this one adds a property to; NULL for an empty or a dictionary shape
  key added;
  uint8_t added_flags;
  bool dictionary;          // owned by one object and changed in place
  uint32_t count;           // properties
  shape_entry *entries;     // in order; built on first lookup for a shared shape
  uint32_t *table;          // open-addressed: entry index + 1, 0 empty, UINT32_MAX deleted
  uint32_t table_size;      // a power of two
  struct shape **children;  // transitions
  uint32_t child_count, child_capacity;
  uint32_t deleted;         // dictionary entries removed (their k is KEY_NONE)
  uint32_t entry_capacity;  // a dictionary's entries
} shape;

typedef struct accessor { cell h; value getter, setter; } accessor;
typedef struct box { cell h; value v; } box;

// ---- Objects.
enum class_id {
  CL_OBJECT, CL_ARRAY, CL_FUNCTION, CL_NATIVE, CL_BOUND, CL_ERROR, CL_BOOLEAN, CL_NUMBER, CL_STRING, CL_SYMBOL,
  CL_BIGINT, CL_DATE, CL_REGEXP, CL_ARGUMENTS, CL_MAP, CL_SET, CL_WEAKMAP, CL_WEAKSET, CL_WEAKREF, CL_REGISTRY,
  CL_PROMISE, CL_ARRAY_BUFFER, CL_TYPED_ARRAY, CL_DATA_VIEW, CL_GENERATOR, CL_ASYNC_GENERATOR, CL_PROXY,
  CL_ITERATOR, CL_API, CL_INTL, CL_COUNT
};
enum {
  O_EXTENSIBLE = 1, O_CALLABLE = 2, O_CONSTRUCTOR = 4, O_FROZEN_ELEMENTS = 8, O_SPARSE = 16, O_CLASS_CTOR = 32,
  O_LENGTH_READONLY = 64, O_SEALED_ELEMENTS = 128, O_ACCESS_HOOKS = 256 /* get/set go through the class */,
  O_LAZY_PROTOTYPE = 512 /* a function whose prototype object is made on first use */,
  O_WATCHED = 1024 /* a change to its layout moves rt->global_version: the global object, the top-level lexicals */,
  O_INLINE_SLOTS = 2048, O_INLINE_ELEMENTS = 4096 /* the storage is in the cell itself: never freed or grown in place */
};

typedef struct object {
  cell h;
  uint16_t class_id;
  uint16_t flags;
  uint32_t slot_capacity;
  shape *shape;
  value *slots;
  struct object *proto;
  // Dense elements, for arrays and arguments: values, V_EMPTY for holes.
  value *elements;
  uint32_t length, capacity;
} object;

static inline bool is_object(value v) { return is_type(v, C_OBJECT); }
static inline object *as_object(value v) { return (object *)as_cell(v); }
static inline bool is_callable(value v) { return is_object(v) && (as_object(v)->flags & O_CALLABLE); }
static inline bool is_constructor(value v) { return is_object(v) && (as_object(v)->flags & O_CONSTRUCTOR); }
static inline bool has_class(value v, int id) { return is_object(v) && as_object(v)->class_id == id; }

// A primitive wrapper, an Error, a Date: one value inside.
typedef struct { object o; value inner; } wrapper;

typedef struct code code;
typedef struct function {
  object o;
  code *code;
  value home;         // a method's home object, for super
  value fields;       // a class constructor's field initializer, or V_EMPTY
  value this_value;   // unused by functions; kept for bound functions' layout
  uint32_t box_count;
  box *boxes[];       // captured variables
} function;

typedef value (*native_fn)(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target);
typedef struct native {
  object o;
  native_fn call;
  int magic;
  value data[2];      // per function: a bound promise's state, a resolving function's target
  // A built-in iterator's next: one step without the result object, for for-of and spreading. False on an exception.
  bool (*step)(runtime *rt, value self, value *out, bool *done);
} native;

typedef struct { object o; value target, handler; } proxy_object;  // a revoked proxy's are null

typedef struct bound {
  object o;
  value target, this_value;
  uint32_t argc;
  value argv[];
} bound;

// ---- Code: one compiled function.
typedef struct { uint32_t pc, line, column; } line_entry;
// The source of an access, a call or a new at a pc, for JavaScriptCore's error messages; inner is the callee.
typedef struct { uint32_t pc, start, end, inner_start, inner_end; } span_entry;
// A property's place: an object of this shape holds it at this slot. A global's is the address of its value (a
// top-level lexical's box, or the global object's slot), good while rt->global_version is the version it was found
// at; its slot then says GLOBAL_LEXICAL and GLOBAL_READONLY.
// A property found on a prototype, one or two levels up: the receiver's shape, its prototype and that one's
// shape, and the holder and its shape (the prototype itself when one level up), the slot then the holder's.
typedef struct {
  shape *shape;
  uint32_t slot, version;
  value *where;
  struct object *proto, *holder;
  shape *proto_shape, *holder_shape;
  shape *to;            // a field definition's transition: from shape to this one, the new property at slot
} inline_cache;
enum { GLOBAL_LEXICAL = 1, GLOBAL_READONLY = 2 };
typedef struct { bool from_local; uint32_t index; } capture;

enum {
  CODE_STRICT = 1, CODE_ARROW = 2, CODE_GENERATOR = 4, CODE_ASYNC = 8, CODE_METHOD = 16, CODE_CLASS_CTOR = 32,
  CODE_DERIVED = 64, CODE_ARGUMENTS = 128, CODE_CONSTRUCTOR = 256, CODE_PROGRAM = 512, CODE_FIELDS = 1024,
  CODE_SIMPLE_PARAMS = 2048
};

struct code {
  cell h;
  uint32_t flags;
  uint8_t *bytes;
  uint32_t length;
  value *constants;
  uint32_t constant_count;
  inline_cache *caches;
  uint32_t cache_count;
  capture *captures;
  uint32_t capture_count;
  uint32_t param_count;     // the function's `length`
  uint32_t arg_slots;       // locals that receive arguments in order
  uint32_t local_count;     // all locals, the arguments' first
  uint32_t stack_size;
  uint32_t handler_depth;   // try blocks nested at most
  value name;               // a string
  value source_url;         // a string or undefined
  line_entry *lines;
  uint32_t line_count;
  span_entry *spans;
  uint32_t span_count;
  uint32_t start_line, start_column;
  struct source_text *source;  // the compiled text, shared by its functions: Function.prototype.toString
  uint32_t source_start, source_end;
  struct jit_code *jit;      // its compiled cells, or NULL
  uint32_t heat;            // calls and backward jumps, toward compiling
  bool jit_refused;
};
// A compiled source's UTF-8 text, kept for Function.prototype.toString.
typedef struct source_text { cell h; size_t length; char bytes[]; } source_text;

// A running or suspended function's activation. A generator's lives on the heap; a call's on the value stack.
typedef struct { uint32_t catch_pc, stack_depth, kind; } handler;  // kind: 0 catch, 1 finally
typedef struct frame {
  cell h;                   // used only when the frame is a heap cell (a generator's)
  function *fn;
  value this_value, new_target;
  value *args;
  uint32_t argc;
  value *locals;            // code->local_count values
  value *stack;             // code->stack_size values
  value *sp;
  uint32_t pc;
  uint32_t handler_count;
  int resume_mode;          // how a suspended generator was resumed: RESUME_*
  int delegate_phase;       // an async yield*: 0 to call the inner iterator, 1 + mode when its result is awaited
  int state;                // FS_*: a heap frame's
  value completion;         // the value a generator's return carries through its finally blocks
  value aux;                // an async function's promise, an async generator's object
  handler *handlers;        // code->handler_depth entries
  struct frame *caller;
  value storage[];          // a heap frame's args, locals, stack and handlers
} frame;

// ---- The runtime: one heap, one global object, one job queue. One thread uses it at a time.
typedef struct { value fn, argument, extra; int kind; } job;

enum atom_id {
#define ATOMS(X) \
  X(length, "length") X(prototype, "prototype") X(constructor, "constructor") X(name, "name") \
  X(message, "message") X(stack, "stack") X(cause, "cause") X(value, "value") X(done, "done") X(next, "next") \
  X(return_, "return") X(throw_, "throw") X(get, "get") X(set, "set") X(writable, "writable") \
  X(enumerable, "enumerable") X(configurable, "configurable") X(toString, "toString") X(valueOf, "valueOf") \
  X(then, "then") X(callee, "callee") X(caller, "caller") X(arguments, "arguments") X(lastIndex, "lastIndex") \
  X(index, "index") X(input, "input") X(groups, "groups") X(raw, "raw") X(join, "join") X(default_, "default") \
  X(errors, "errors") X(toJSON, "toJSON") X(source, "source") X(flags, "flags") X(global, "global") \
  X(unicode, "unicode") X(sticky, "sticky") X(multiline, "multiline") X(ignoreCase, "ignoreCase") \
  X(dotAll, "dotAll") X(hasIndices, "hasIndices") X(unicodeSets, "unicodeSets") X(proto, "__proto__") \
  X(empty, "") X(undefined, "undefined") X(null_, "null") X(true_, "true") X(false_, "false") \
  X(number, "number") X(string, "string") X(boolean, "boolean") X(symbol, "symbol") X(bigint, "bigint") \
  X(object, "object") X(function, "function") X(anonymous, "anonymous") X(async, "async") X(code, "code") \
  X(errno_, "errno") X(size, "size") X(add, "add") X(has, "has") X(indices, "indices") X(reason, "reason") \
  X(status, "status") X(fulfilled, "fulfilled") X(rejected, "rejected") X(resolve, "resolve") \
  X(reject, "reject") X(promise, "promise") X(pending, "pending") X(delete_, "delete") X(exec, "exec")
#define ATOM_ID(name, text) A_##name,
  ATOMS(ATOM_ID)
#undef ATOM_ID
  A_COUNT
};

enum symbol_id {
  S_iterator, S_asyncIterator, S_hasInstance, S_toPrimitive, S_toStringTag, S_species, S_isConcatSpreadable,
  S_unscopables, S_match, S_matchAll, S_replace, S_search, S_split, S_dispose, S_asyncDispose, S_COUNT
};

enum intrinsic_id {
  I_ObjectPrototype, I_FunctionPrototype, I_ArrayPrototype, I_StringPrototype, I_NumberPrototype,
  I_BooleanPrototype, I_SymbolPrototype, I_BigIntPrototype, I_ErrorPrototype, I_TypeErrorPrototype,
  I_RangeErrorPrototype, I_SyntaxErrorPrototype, I_ReferenceErrorPrototype, I_EvalErrorPrototype,
  I_URIErrorPrototype, I_AggregateErrorPrototype, I_IteratorPrototype, I_AsyncIteratorPrototype,
  I_ArrayIteratorPrototype, I_StringIteratorPrototype, I_MapIteratorPrototype, I_SetIteratorPrototype,
  I_RegExpStringIteratorPrototype, I_GeneratorPrototype, I_GeneratorFunctionPrototype,
  I_AsyncGeneratorPrototype, I_AsyncGeneratorFunctionPrototype, I_AsyncFunctionPrototype,
  I_AsyncFromSyncIteratorPrototype, I_PromisePrototype, I_Promise, I_RegExpPrototype, I_DatePrototype,
  I_MapPrototype, I_SetPrototype, I_WeakMapPrototype, I_WeakSetPrototype, I_WeakRefPrototype,
  I_RegistryPrototype, I_ArrayBufferPrototype, I_SharedArrayBufferPrototype, I_DataViewPrototype,
  I_TypedArrayPrototype, I_TypedArray, I_Int8ArrayPrototype, I_Uint8ArrayPrototype,
  I_Uint8ClampedArrayPrototype, I_Int16ArrayPrototype, I_Uint16ArrayPrototype, I_Int32ArrayPrototype,
  I_Uint32ArrayPrototype, I_Float16ArrayPrototype, I_Float32ArrayPrototype, I_Float64ArrayPrototype,
  I_BigInt64ArrayPrototype, I_BigUint64ArrayPrototype, I_Array, I_Object, I_Function, I_ThrowTypeError,
  I_ArrayProtoValues, I_COUNT
};

typedef struct protect_entry { value v; uint32_t count; } protect_entry;
typedef struct root_range { value *start; size_t count; struct root_range *next; } root_range;

struct runtime {
  // The heap.
  struct heap *heap;        // the allocator's blocks, free lists and large cells (heap.c)
  size_t allocated, threshold, live;
  uintptr_t stack_base;     // the top of the host thread's stack
  int gc_paused;
  protect_entry *protects;  // JSValueProtect counts, open-addressed
  size_t protect_size, protect_count;
  root_range *roots;
  // Values the collector finds through the runtime.
  value intrinsics[I_COUNT];
  value symbols[S_COUNT];
  string *atoms[A_COUNT];
  string **atom_table;      // every atom, open-addressed
  size_t atom_size, atom_count;
  value symbol_registry;    // Symbol.for: a Map object
  object *global;
  object *global_lexicals;  // let, const and class at the top of scripts: a dictionary object of boxes
  shape *empty_shapes[CL_COUNT];
  shape *array_shape;       // an array's own `length` is virtual; arrays share this empty shape
  shape *regexp_result_shape; // shape for RegExp exec result arrays: index, input, groups
  // The value stack calls run on.
  value *stack, *stack_top, *stack_end;
  frame *current;
  uintptr_t stack_limit;    // the C stack's lowest safe address
  uintptr_t jit_stack_floor;  // stack_limit with room for a direct call's frame: compiled code compares sp to it
  // Exceptions and jobs.
  value exception;
  bool has_exception;
  job *jobs;
  size_t job_head, job_tail, job_capacity;
  int depth;                // API entries in progress: jobs drain when it returns to zero
  uint32_t global_version;  // moves at every change to the layout of the global object or the top-level lexicals
  value json_keys[256];     // JSON.parse's recent object keys (atoms), by their text; emptied at each collection
  // Weak references, found during marking and settled after it.
  value weak_maps, weak_refs, registries;
  // Hooks the API installs.
  void *api;
  void (*finalize_api)(runtime *rt, object *o);
  void (*trace_api)(runtime *rt, object *o);
  value (*api_get)(runtime *rt, object *o, key k, value receiver, bool *handled);
  bool (*api_set)(runtime *rt, object *o, key k, value v, bool *handled);
  value (*api_call)(runtime *rt, object *o, value this_value, int argc, value *argv, value new_target);
  // The date when the runtime started, for performance clocks.
  double time_origin;
};

// ---- heap.c
// Per class: what an object of the class holds beyond the common layout, and what it frees.
extern void (*class_trace[CL_COUNT])(runtime *rt, object *o);
extern void (*class_finalize[CL_COUNT])(runtime *rt, object *o);
void gc_note_finalizable(runtime *rt, object *o);  // obj_alloc: an object of a class with a finalizer
void gc_note_storage(cell *c);  // the cell now owns memory outside the heap: its block is swept cell by cell
void jit_sweep(code *c);  // compiled code's call links to functions that died are cleared
void jit_mark(runtime *rt, code *c);   // what compiled code holds as immediates, marked with it
void gc_mark_cell(runtime *rt, cell *c);
extern bool (*class_weak_propagate[CL_COUNT])(runtime *rt, object *o);
extern void (*class_weak_clear[CL_COUNT])(runtime *rt, object *o);
void gc_note_weak(runtime *rt, object *o);  // a WeakMap, WeakSet, WeakRef or registry seen while marking
bool gc_is_marked(value v);                 // during the weak phase: is the target alive
void *gc_alloc(runtime *rt, int type, size_t size);
void gc_collect(runtime *rt);
void gc_mark_value(runtime *rt, value v);
void gc_account(runtime *rt, ptrdiff_t bytes);  // memory a cell owns outside itself
void gc_protect(runtime *rt, value v);
void gc_unprotect(runtime *rt, value v);
void gc_push_roots(runtime *rt, root_range *range, value *start, size_t count);
void gc_pop_roots(runtime *rt, root_range *range);
void gc_free_all(runtime *rt);

// ---- string.c
string *str_alloc(runtime *rt, uint32_t length, bool wide);
value str_from_latin1(runtime *rt, const char *bytes, size_t length);
value str_from_ascii(runtime *rt, const char *text);
value str_from_utf8(runtime *rt, const char *bytes, size_t length);
value str_from_units(runtime *rt, const uint16_t *units, size_t length);
value str_concat(runtime *rt, value a, value b);
value str_slice(runtime *rt, value s, uint32_t start, uint32_t end);
bool str_equal(const string *a, const string *b);
int str_compare(const string *a, const string *b);
uint32_t str_hash(string *s);
int64_t str_index_of(const string *s, const string *needle, uint32_t from);
char *str_to_utf8(const string *s, size_t *length);  // malloc'd; lone surrogates as U+FFFD
bool str_is_index(const string *s, uint32_t *index);
value str_from_number(runtime *rt, double d);
size_t number_text(double d, char out[40]);       // Number::toString's text, unterminated; its length
int number_shortest(double d, char digits[24], int *exponent);  // finite d > 0: shortest digits, leading digit's exponent (dtoa.c)
value str_from_int(runtime *rt, int64_t i);
value str_from_radix(runtime *rt, double d, int radix);
double str_to_number(const string *s);   // StringToNumber: NaN when it is not a number
string *atom_intern(runtime *rt, string *s);
key atom_from_ascii(runtime *rt, const char *text);
key key_from_string(runtime *rt, value s);
value key_to_value(runtime *rt, key k);  // an index key becomes its string
void atoms_sweep(runtime *rt);
void atoms_init(runtime *rt);
#define ATOM(rt, id) cell_value((rt)->atoms[A_##id])

// A growable buffer of UTF-16 units that becomes a string.
typedef struct { uint16_t *units; uint8_t *narrow; uint32_t length, capacity; bool wide; } builder;
void sb_init(builder *b);
void sb_char(builder *b, uint32_t unit);
void sb_code_point(builder *b, uint32_t cp);
void sb_ascii(builder *b, const char *text);
void sb_bytes(builder *b, const char *text, size_t n);  // Latin-1 bytes
static inline void sb_put(builder *b, uint8_t c) {       // one Latin-1 unit, inline when there is room
  if (!b->wide && b->length < b->capacity) b->narrow[b->length++] = c;
  else sb_char(b, c);
}
void sb_reserve(builder *b, uint32_t more);             // room for `more` units
void sb_string(builder *b, const string *s);
void sb_slice(builder *b, const string *s, uint32_t start, uint32_t end);
value sb_finish(runtime *rt, builder *b);
void sb_free(builder *b);

// ---- object.c
shape *shape_empty(runtime *rt);
object *obj_alloc(runtime *rt, int class_id, object *proto, size_t size);
value obj_new(runtime *rt);                           // a plain object with Object.prototype
value obj_new_proto(runtime *rt, object *proto);
value array_new(runtime *rt, uint32_t length);
value regexp_result_new(runtime *rt, uint32_t ncaps, int32_t index, value input, value groups);
value array_from(runtime *rt, const value *items, uint32_t count);
bool array_push(runtime *rt, object *a, value v);
int32_t shape_find(shape *s, key k);                  // the entry index, or -1
const shape_entry *shape_entries(shape *s, uint32_t *total);  // in order, KEY_NONE where deleted; slot = index
value obj_get(runtime *rt, value obj, key k);          // [[Get]] with obj as the receiver
value obj_get_with(runtime *rt, object *o, key k, value receiver);
bool obj_set(runtime *rt, value obj, key k, value v, bool strict);   // false with an exception, or a silent failure
bool obj_set_with(runtime *rt, object *o, key k, value v, value receiver, bool strict, bool *ok);
bool obj_define(runtime *rt, object *o, key k, value v, int flags);   // a data property, made or replaced
bool obj_define_accessor(runtime *rt, object *o, key k, value getter, value setter, int flags);
bool obj_define_own(runtime *rt, object *o, key k, value descriptor, bool should_throw);  // Object.defineProperty
int obj_get_own(runtime *rt, object *o, key k, value *v, int *flags);  // 1 found, 0 absent, -1 exception
int obj_has(runtime *rt, object *o, key k);           // [[HasProperty]]: 1, 0, -1
int obj_has_own(runtime *rt, object *o, key k);
int obj_delete(runtime *rt, object *o, key k, bool strict);
value obj_own_keys(runtime *rt, object *o, int which);  // an array; which: KEYS_STRINGS | KEYS_SYMBOLS | KEYS_ENUMERABLE
enum { KEYS_STRINGS = 1, KEYS_SYMBOLS = 2, KEYS_ENUMERABLE = 4 };
bool obj_prevent_extensions(runtime *rt, object *o);
bool obj_set_proto(runtime *rt, object *o, object *proto, bool should_throw);
bool obj_freeze(runtime *rt, object *o, bool freeze);  // freeze, or seal
int obj_is_frozen(runtime *rt, object *o, bool frozen);
bool array_set_length(runtime *rt, object *a, double length, bool strict);
bool elements_reserve(runtime *rt, object *o, uint32_t capacity);
void obj_make_sparse(runtime *rt, object *o);
value obj_get_method(runtime *rt, value v, key k);    // undefined when absent; V_EXCEPTION
void shape_mark(runtime *rt, shape *s);
void obj_free_storage(runtime *rt, object *o);

// ---- convert.c
value to_primitive(runtime *rt, value v, int hint);   // hint: 0 default, 1 number, 2 string
value to_string(runtime *rt, value v);                // a string, or V_EXCEPTION
value to_numeric(runtime *rt, value v);               // a number or a bigint
bool to_number(runtime *rt, value v, double *out);
bool to_int32(runtime *rt, value v, int32_t *out);
bool to_uint32(runtime *rt, value v, uint32_t *out);
bool to_integer(runtime *rt, value v, double *out);   // ToIntegerOrInfinity
bool to_index(runtime *rt, value v, uint64_t *out);
bool to_length(runtime *rt, value v, uint64_t *out);
value to_object(runtime *rt, value v);
key to_key(runtime *rt, value v);                     // KEY_NONE with an exception
bool to_boolean(value v);
int32_t double_to_int32(double d);
value type_of(runtime *rt, value v);
bool strict_equal(value a, value b);
int loose_equal(runtime *rt, value a, value b);       // 1, 0, -1
bool same_value(value a, value b);
bool same_value_zero(value a, value b);
int less_than(runtime *rt, value a, value b, bool left_first);  // 1, 0, -1 exception, 2 undefined (NaN)
value number_value(value v);                          // a number as itself; for wrappers
double length_of(runtime *rt, value obj, bool *ok);   // ToLength(obj.length)
bool is_array(runtime *rt, value v, bool *ok);
value species_constructor(runtime *rt, value obj, value fallback);
bool instance_of(runtime *rt, value v, value target, bool *result);
bool ordinary_has_instance(runtime *rt, value c, value v, bool *result);
object *proto_from_ctor(runtime *rt, value new_target, int fallback);

// ---- errors (builtins/error.c)
enum error_kind { E_ERROR, E_TYPE, E_RANGE, E_SYNTAX, E_REFERENCE, E_EVAL, E_URI, E_AGGREGATE };
value throw_error(runtime *rt, int kind, const char *format, ...);  // returns V_EXCEPTION
value throw_value(runtime *rt, value v);
value make_error(runtime *rt, int kind, const char *format, ...);
value take_exception(runtime *rt);
void error_capture_stack(runtime *rt, object *error);

// ---- functions (interp.c, builtins)
value call(runtime *rt, value fn, value this_value, int argc, value *argv);

// One function called many times from C with the same this (a sort's comparator), as JavaScriptCore's CachedCall:
// its frame is made once, and each call writes the arguments and enters. Anything that is no plain function, or
// whose this needs converting, goes through call() each time.
typedef struct cached_call {
  runtime *rt;
  value fn, this_value;
  code *c;
  bool prepared;
  _Alignas(16) unsigned char room[sizeof(frame)];  // the frame (its variable part unused)
  handler local[8];
} cached_call;
void cached_call_begin(runtime *rt, cached_call *k, value fn, value this_value);
value cached_call_run(cached_call *k, int argc, value *argv);
void cached_call_end(cached_call *k);
value construct(runtime *rt, value fn, int argc, value *argv, value new_target);
value call_method(runtime *rt, value obj, key k, int argc, value *argv);
value native_new(runtime *rt, native_fn fn, const char *name, int length, int magic);
value native_new_ctor(runtime *rt, native_fn fn, const char *name, int length, int magic, object *proto_of_function);
value define_native(runtime *rt, object *target, const char *name, native_fn fn, int length, int magic);
value define_getter(runtime *rt, object *target, key k, native_fn fn, int magic);
void set_function_name(runtime *rt, object *fn, key k, const char *prefix);
void set_function_length(runtime *rt, object *fn, double length);
value run_jobs(runtime *rt);
void enqueue_job(runtime *rt, int kind, value fn, value argument, value extra);
enum { JOB_CALL, JOB_PROMISE_REACTION, JOB_THENABLE, JOB_REGISTRY_CLEANUP, JOB_AWAIT_RESUME };
void await_resume_job(runtime *rt, job *j);
value promise_create_pending(runtime *rt);
bool promise_await_fast(runtime *rt, value pv, frame *f);
void promise_then_void(runtime *rt, value pv, value on_fulfilled, value on_rejected);
uintptr_t stack_pointer(void);
bool stack_check(runtime *rt);  // false with a RangeError thrown

// ---- compiler.c: source to code. A script's code runs with this = the global object.
value compile_script(runtime *rt, const char *source, size_t length, value source_url, int start_line, bool strict);
// The body of new Function / a module's generator: parameters and body as source.
value compile_function(runtime *rt, const char *params, size_t params_length, const char *body,
                       size_t body_length, value source_url, int kind);
value run_script(runtime *rt, value code_value, value this_value);

// ---- interp.c
value closure_new(runtime *rt, code *c, box **boxes, value home);
value interpret(runtime *rt, frame *f);
// Runs the one instruction at f->pc and returns V_STEP with f->pc and f->sp updated (a jump, or a handler that caught
// an exception, shows as the new pc), or what the frame returns or suspends with, or V_EXCEPTION. The JIT calls it
// for every instruction it has no cell for.
value interp_step(runtime *rt, frame *f);
bool jit_ready(runtime *rt, code *c, bool loop);  // compiled, or compiled now because it is hot
value jit_run(runtime *rt, frame *f);            // runs a frame from its pc in its compiled code
value jit_call(runtime *rt, frame *f, value *sp, uint32_t n);  // OP_CALL's work, for compiled code
value jit_iter_next(runtime *rt, value *sp);                    // OP_ITER_NEXT's, for a built-in iterator
void *gc_alloc_filled(runtime *rt, int type, size_t size, size_t header);  // only the header zeroed
void *jit_place(const uint32_t *words, size_t count);
void jit_free(code *c);
value generator_resume(runtime *rt, value gen, value v, int mode);  // mode: 0 next, 1 throw, 2 return
enum { RESUME_NEXT, RESUME_THROW, RESUME_RETURN };
enum { FS_RUNNING, FS_START, FS_YIELD, FS_DELEGATE, FS_AWAIT, FS_DONE };
// A generator object: its frame, until it completes.
typedef struct { object o; frame *f; value queue; bool executing; } generator_object;
value make_closure(runtime *rt, frame *f, code *c);
void interp_init(runtime *rt);  // generator, async generator and async-from-sync methods
void frame_mark(runtime *rt, frame *f);

// ---- builtins
void builtins_init(runtime *rt);
value promise_new(runtime *rt, value *resolve, value *reject);    // resolve and reject: native functions
value promise_resolved(runtime *rt, value v);                     // Promise.resolve(v)
value promise_then(runtime *rt, value promise, value on_fulfilled, value on_rejected);
void promise_resolve_with(runtime *rt, value promise, value v);
void promise_reject_with(runtime *rt, value promise, value reason);
bool is_promise(value v);
value iterator_result(runtime *rt, value v, bool done);
value create_array_iterator(runtime *rt, value obj, int kind);
value array_iterator_values(runtime *rt);
value json_stringify(runtime *rt, value v, value replacer, value space);
value json_parse(runtime *rt, value text, value reviver);
value regexp_create(runtime *rt, value pattern, value flags);
value bigint_from_literal(runtime *rt, const char *text, size_t length);
value bigint_from_double(runtime *rt, double d);
value bigint_to_string(runtime *rt, value b, int radix);
double bigint_to_double(value b);
int bigint_compare(value a, value b);
int bigint_compare_double(value a, double d);
value bigint_binary(runtime *rt, int op, value a, value b);
value bigint_negate(runtime *rt, value a);
value bigint_from_string(runtime *rt, const string *s);  // V_EMPTY when it does not parse
bool bigint_is_zero(value a);
// Buffers and typed arrays (shared with jit.c for inline fast paths).
typedef struct {
  object o;
  uint8_t *data;
  size_t length, max_length;
  bool shared, detached, resizable;
  void (*release)(void *bytes, void *context);  // external bytes: who frees them
  void *context;
} buffer_object;

enum { TA_INT8, TA_UINT8, TA_UINT8C, TA_INT16, TA_UINT16, TA_INT32, TA_UINT32, TA_FLOAT16, TA_FLOAT32, TA_FLOAT64,
       TA_BIGINT64, TA_BIGUINT64, TA_COUNT };

typedef struct {
  object o;
  value buffer;
  size_t offset, fixed_length;  // fixed_length in elements, unless tracking
  bool tracking;                // a length-tracking view of a resizable buffer
  int kind;
} typed_object;

value typed_array_get(runtime *rt, object *o, uint32_t index);
bool typed_array_set(runtime *rt, object *o, uint32_t index, value v);
bool typed_array_index(object *o, key k, uint32_t *index, bool *valid);
uint32_t typed_array_length(object *o);
// For the embedding API.
value array_buffer_external(runtime *rt, void *bytes, size_t length, void (*release)(void *, void *), void *context);
uint8_t *buffer_bytes(value buffer, size_t *length);
value typed_array_new(runtime *rt, int kind, value buffer, size_t byte_offset, size_t length);
value typed_array_alloc(runtime *rt, int kind, size_t length);
bool typed_array_info(value v, int *kind, uint8_t **bytes, size_t *byte_offset, size_t *byte_length, value *buffer);
value proxy_get(runtime *rt, object *p, key k, value receiver);
bool proxy_set(runtime *rt, object *p, key k, value v, value receiver, bool *ok);
int proxy_has(runtime *rt, object *p, key k);
int proxy_delete(runtime *rt, object *p, key k);
int proxy_get_own(runtime *rt, object *p, key k, value *v, int *flags);
bool proxy_define(runtime *rt, object *p, key k, value descriptor, bool should_throw);
value proxy_own_keys(runtime *rt, object *p);
object *proxy_get_proto(runtime *rt, object *p, bool *ok);
bool proxy_set_proto(runtime *rt, object *p, object *proto, bool should_throw);
bool proxy_prevent_extensions(runtime *rt, object *p, bool should_throw);
int proxy_is_extensible(runtime *rt, object *p);
value proxy_call(runtime *rt, object *p, value this_value, int argc, value *argv);
value proxy_construct(runtime *rt, object *p, int argc, value *argv, value new_target);
value date_now_value(void);
double date_now(void);
object *get_proto(runtime *rt, object *o, bool *ok);  // [[GetPrototypeOf]]
int is_extensible(runtime *rt, object *o);
value from_descriptor(runtime *rt, value v, int flags, bool accessor, value getter, value setter);
value structured_trace_hook(runtime *rt);

// ---- api.c
runtime *runtime_new(void);
void runtime_free(runtime *rt);

// ---- The bytecode. Operands are little-endian: 4 is an int32 or a u32 (a constant, a local, a jump's offset from
// the end of the instruction); 5 adds a byte; 8 is a constant and an inline cache; 12 a constant, a cache and a jump.
#define OPCODES(X) \
  X(NOP, 0) X(UNDEFINED, 0) X(NULL_, 0) X(TRUE_, 0) X(FALSE_, 0) X(UNINIT, 0) X(EMPTY, 0) X(INT, 4) X(CONST, 4) \
  X(DUP, 0) X(DUP2, 0) X(DROP, 0) X(SWAP, 0) X(ROT3, 0) X(ROT4, 0) X(OVER, 0) X(ARG, 4) X(REST, 4) \
  X(GET_LOCAL, 4) X(SET_LOCAL, 4) X(GET_LOCAL_CHECK, 4) X(SET_LOCAL_CHECK, 4) X(BOX_LOCAL, 4) X(NEW_BOX, 4) \
  X(GET_BOX, 4) X(SET_BOX, 4) X(GET_BOX_CHECK, 4) X(SET_BOX_CHECK, 4) X(INIT_BOX, 4) X(GET_CAPTURE, 4) \
  X(SET_CAPTURE, 4) X(GET_CAPTURE_CHECK, 4) X(SET_CAPTURE_CHECK, 4) X(INIT_CAPTURE, 4) X(CONST_ERROR, 4) \
  X(GET_GLOBAL, 8) X(TYPEOF_GLOBAL, 8) X(SET_GLOBAL, 8) X(DECLARE_VAR, 4) X(DECLARE_FUNCTION, 4) \
  X(DECLARE_LEX, 5) X(INIT_LEX, 4) X(GLOBAL_OBJECT, 0) X(GET_FIELD, 8) X(SET_FIELD, 8) X(GET_ELEM, 0) \
  X(SET_ELEM, 0) X(DEFINE_FIELD, 8) X(DEFINE_ELEM, 1) X(DEFINE_METHOD, 5) X(DEFINE_METHOD_ELEM, 1) \
  X(COPY_DATA, 4) X(SET_PROTO, 0) X(DELETE_FIELD, 4) X(DELETE_ELEM, 0) X(GET_SUPER, 0) X(SET_SUPER, 0) \
  X(GET_PRIVATE, 0) X(SET_PRIVATE, 0) X(DEFINE_PRIVATE, 0) X(DEFINE_PRIVATE_ACCESSOR, 1) X(PRIVATE_IN, 0) \
  X(NEW_PRIVATE, 4) X(CALL, 4) X(CALL_SPREAD, 0) X(NEW, 4) X(NEW_SPREAD, 0) X(SUPER_CALL, 4) \
  X(SUPER_CALL_SPREAD, 0) X(RETURN, 0) X(RETURN_UNDEFINED, 0) X(JUMP, 4) X(JUMP_FALSE, 4) X(JUMP_TRUE, 4) \
  X(JUMP_FALSE_KEEP, 4) X(JUMP_TRUE_KEEP, 4) X(JUMP_NULLISH, 4) X(JUMP_NOT_NULLISH_KEEP, 4) \
  X(JUMP_UNDEFINED, 4) X(TRY, 5) X(END_TRY, 0) X(THROW, 0) X(THROW_ERROR, 5) X(CHECK_RETURN, 0) X(ADD, 0) \
  X(SUB, 0) X(MUL, 0) X(DIV, 0) X(MOD, 0) X(POW, 0) X(BIT_AND, 0) X(BIT_OR, 0) X(BIT_XOR, 0) X(SHL, 0) \
  X(SAR, 0) X(SHR, 0) X(NEG, 0) X(PLUS, 0) X(NOT, 0) X(BIT_NOT, 0) X(TYPEOF, 0) X(INC, 0) X(DEC, 0) \
  X(TO_NUMERIC, 0) X(EQ, 0) X(NE, 0) X(SEQ, 0) X(SNE, 0) X(LT, 0) X(GT, 0) X(LE, 0) X(GE, 0) X(IN, 0) \
  X(INSTANCEOF, 0) X(TO_KEY, 0) X(TO_STRING, 0) X(CHECK_OBJECT_COERCIBLE, 0) X(NEW_OBJECT, 0) X(NEW_ARRAY, 4) \
  X(APPEND, 0) X(APPEND_SPREAD, 0) X(APPEND_HOLE, 0) X(REGEXP, 4) X(TEMPLATE, 4) X(CLOSURE, 4) X(CLASS, 5) \
  X(SET_FIELDS, 0) X(INIT_FIELDS, 0) X(THIS, 0) X(NEW_TARGET, 0) X(FUNCTION_SELF, 0) X(HOME, 0) X(ARGUMENTS, 0) \
  X(GET_ITERATOR, 0) X(GET_ASYNC_ITERATOR, 0) X(ITER_NEXT, 0) X(ITER_CALL, 0) X(ITER_RESULT, 0) \
  X(ITER_CLOSE, 0) X(ITER_CLOSE_THROW, 0) X(ITER_RETURN, 0) X(ITER_DESTRUCTURE, 0) X(FOR_IN, 0) \
  X(FOR_IN_NEXT, 0) X(INITIAL_YIELD, 0) X(YIELD, 0) X(YIELD_STAR, 0) X(AWAIT, 0) X(WITH_GET, 12) \
  X(WITH_SET, 12) X(WITH_CALL, 12) X(IMPORT, 0) X(DEBUGGER, 0) X(ITER_REST, 0) X(SET_HOME, 0) X(THIS_CHECK_UNINIT, 0) X(CHECK_THIS, 0)

enum opcode {
#define OPCODE_ENUM(name, size) OP_##name,
  OPCODES(OPCODE_ENUM)
#undef OPCODE_ENUM
  OP_COUNT
};
extern const uint8_t opcode_sizes[OP_COUNT];
extern const char *const opcode_names[OP_COUNT];

#endif
