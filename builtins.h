// What the built-in library's files share: argument access, names, and the constructors' wiring.
#ifndef VEX_BUILTINS_H
#define VEX_BUILTINS_H

#include "engine.h"

#define ARG(i) ((i) < argc ? argv[(i)] : V_UNDEFINED)
#define NATIVE(name) static value name(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target)
#define MAGIC (((native *)as_object(fn))->magic)
#define DATA(i) (((native *)as_object(fn))->data[(i)])

key name_key(runtime *rt, const char *name);          // an atom for an ASCII name
value symbol_new(runtime *rt, value description);
static inline object *intrinsic(runtime *rt, int id) { return as_object(rt->intrinsics[id]); }

// A constructor on the global object, joined to its prototype intrinsic (made here when it does not exist yet).
value define_class(runtime *rt, const char *name, native_fn fn, int length, int proto_id, int magic);
void define_value(runtime *rt, object *target, const char *name, value v);  // writable, configurable
void define_tag(runtime *rt, object *target, const char *tag);              // Symbol.toStringTag

value this_object(runtime *rt, value this_value, int class_id, const char *method);  // the receiver, or a TypeError
bool to_property_key(runtime *rt, value v, key *k);
value string_value(runtime *rt, value v);  // ToString, as a string value or V_EXCEPTION
double clamp_index(double relative, double length);  // a relative index (negative counts back) in [0, length]

// The iterators the library makes (array, string, map, set, regexp-string): one layout, class CL_ITERATOR.
typedef struct { object o; value target, extra; uint32_t index; int kind; bool done; void *cursor; } iter_object;
value iter_new(runtime *rt, int proto_id, value target, int kind);

// Calls `each` with every value an iterable yields; false with an exception, the iterator then closed.
bool iterate(runtime *rt, value iterable, bool (*each)(runtime *rt, value v, void *context), void *context);
bool push_into(runtime *rt, value v, void *context);  // context: a value * holding an array
value *list_from_array_like(runtime *rt, value v, uint32_t *count, root_range *range);  // (value *)-1 on exception
value object_to_string(runtime *rt, value v);
value symbol_descriptive_string(runtime *rt, value s);

// Each file's part of builtins_init.
void init_object(runtime *rt);
void init_function(runtime *rt);
void init_error(runtime *rt);
void init_symbol(runtime *rt);
void init_iterator(runtime *rt);
void init_array(runtime *rt);
void init_string(runtime *rt);
void init_number(runtime *rt);
void init_math(runtime *rt);
bool sort_values(runtime *rt, value *items, uint32_t n, value comparator);
value array_join(runtime *rt, value o, value separator);
void init_bigint(runtime *rt);
void init_promise(runtime *rt);
void init_collections(runtime *rt);
void init_json(runtime *rt);
void init_regexp(runtime *rt);
void init_date(runtime *rt);
void init_typed(runtime *rt);
void init_proxy(runtime *rt);
void init_global(runtime *rt);
void init_intl(runtime *rt);

void promise_run_job(runtime *rt, job *j);
void registry_cleanup_job(runtime *rt, job *j);

#endif
