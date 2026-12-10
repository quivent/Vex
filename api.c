// The JavaScriptCore C API on Vex: include/JavaScriptCore/JavaScript.h, implemented here.
//
// A JSValueRef is the engine's value itself, its 64 bits as a pointer (NULL is V_EMPTY: no value), and a JSObjectRef
// is an object value. A JSContextRef is the runtime. Values a host keeps in C locals stay alive as they do under
// JavaScriptCore: the collector scans the C stack. Values kept anywhere else are JSValueProtect'ed.
// A JSStringRef is a counted UTF-16 copy, independent of any runtime, as JavaScriptCore's is.
// Jobs (promise reactions and queued microtasks) run when the outermost call into JavaScript returns.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "engine.h"
#include "builtins.h"
#include "include/JavaScriptCore/JavaScriptCore.h"

#define RT(ctx) ((runtime *)(ctx))
#define V(x) ((value)(uintptr_t)(x))
#define R(v) ((JSValueRef)(uintptr_t)(v))
#define O(v) ((JSObjectRef)(uintptr_t)(v))
// A JSValueRef argument: NULL reads as undefined.
#define ARG_V(x) ((x) ? V(x) : V_UNDEFINED)

const JSClassDefinition kJSClassDefinitionEmpty = { 0 };

// ---- Strings.
struct OpaqueJSString {
  size_t refs;
  size_t length;
  JSChar chars[];
};

static JSStringRef string_alloc(size_t length) {
  JSStringRef s = malloc(sizeof *s + (length ? length : 1) * sizeof(JSChar));
  if (!s) abort();
  s->refs = 1, s->length = length;
  return s;
}

JSStringRef JSStringCreateWithCharacters(const JSChar *chars, size_t count) {
  JSStringRef s = string_alloc(count);
  if (count) memcpy(s->chars, chars, count * sizeof(JSChar));
  return s;
}

// UTF-8 to UTF-16; a malformed sequence becomes U+FFFD.
static size_t utf16_from_utf8(const uint8_t *p, size_t n, JSChar *out) {
  size_t i = 0, k = 0;
  while (i < n) {
    uint32_t c = p[i], cp = 0xFFFD;
    size_t need = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : 4;
    if (need == 0) cp = c, i++;
    else if (need == 4 || i + need >= n) i++;
    else {
      uint32_t v = c & (0x3F >> need);
      bool ok = true;
      for (size_t j = 1; j <= need; j++) {
        if ((p[i + j] & 0xC0) != 0x80) { ok = false; break; }
        v = (v << 6) | (p[i + j] & 0x3F);
      }
      static const uint32_t least[] = { 0, 0x80, 0x800, 0x10000 };
      if (ok && v >= least[need] && v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF)) cp = v, i += need + 1;
      else i++;
    }
    if (cp >= 0x10000) {
      if (out) out[k] = (JSChar)(0xD800 + ((cp - 0x10000) >> 10)), out[k + 1] = (JSChar)(0xDC00 + ((cp - 0x10000) & 0x3FF));
      k += 2;
    } else {
      if (out) out[k] = (JSChar)cp;
      k++;
    }
  }
  return k;
}

JSStringRef JSStringCreateWithUTF8CString(const char *text) {
  if (!text) text = "";
  size_t n = strlen(text);
  JSStringRef s = string_alloc(utf16_from_utf8((const uint8_t *)text, n, NULL));
  utf16_from_utf8((const uint8_t *)text, n, s->chars);
  return s;
}

JSStringRef JSStringRetain(JSStringRef s) { s->refs++; return s; }
void JSStringRelease(JSStringRef s) { if (s && !--s->refs) free(s); }
size_t JSStringGetLength(JSStringRef s) { return s->length; }
const JSChar *JSStringGetCharactersPtr(JSStringRef s) { return s->chars; }
size_t JSStringGetMaximumUTF8CStringSize(JSStringRef s) { return s->length * 3 + 1; }

// UTF-16 to UTF-8 with a NUL, within size bytes; a lone surrogate becomes U+FFFD. Returns the bytes written, NUL
// included, as JavaScriptCore does.
size_t JSStringGetUTF8CString(JSStringRef s, char *buffer, size_t size) {
  if (!size) return 0;
  size_t k = 0;
  for (size_t i = 0; i < s->length; i++) {
    uint32_t c = s->chars[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s->length && s->chars[i + 1] >= 0xDC00 && s->chars[i + 1] <= 0xDFFF)
      c = 0x10000 + ((c - 0xD800) << 10) + (s->chars[++i] - 0xDC00);
    else if (c >= 0xD800 && c <= 0xDFFF)
      c = 0xFFFD;
    uint8_t b[4];
    size_t n;
    if (c < 0x80) b[0] = (uint8_t)c, n = 1;
    else if (c < 0x800) b[0] = (uint8_t)(0xC0 | c >> 6), b[1] = (uint8_t)(0x80 | (c & 0x3F)), n = 2;
    else if (c < 0x10000) b[0] = (uint8_t)(0xE0 | c >> 12), b[1] = (uint8_t)(0x80 | (c >> 6 & 0x3F)), b[2] = (uint8_t)(0x80 | (c & 0x3F)), n = 3;
    else b[0] = (uint8_t)(0xF0 | c >> 18), b[1] = (uint8_t)(0x80 | (c >> 12 & 0x3F)), b[2] = (uint8_t)(0x80 | (c >> 6 & 0x3F)), b[3] = (uint8_t)(0x80 | (c & 0x3F)), n = 4;
    if (k + n + 1 > size) break;
    memcpy(buffer + k, b, n), k += n;
  }
  buffer[k++] = 0;
  return k;
}

bool JSStringIsEqual(JSStringRef a, JSStringRef b) {
  return a->length == b->length && !memcmp(a->chars, b->chars, a->length * sizeof(JSChar));
}

bool JSStringIsEqualToUTF8CString(JSStringRef a, const char *b) {
  JSStringRef s = JSStringCreateWithUTF8CString(b);
  bool equal = JSStringIsEqual(a, s);
  JSStringRelease(s);
  return equal;
}

#if defined(__APPLE__)
JSStringRef JSStringCreateWithCFString(CFStringRef text) {
  CFIndex n = CFStringGetLength(text);
  JSStringRef s = string_alloc((size_t)n);
  CFStringGetCharacters(text, CFRangeMake(0, n), (UniChar *)s->chars);
  return s;
}

CFStringRef JSStringCopyCFString(CFAllocatorRef allocator, JSStringRef s) {
  return CFStringCreateWithCharacters(allocator, (const UniChar *)s->chars, (CFIndex)s->length);
}
#endif

static value engine_string(runtime *rt, JSStringRef s) {
  return s ? str_from_units(rt, s->chars, s->length) : str_from_ascii(rt, "");
}

static JSStringRef api_string(value v) {
  string *s = as_string(v);
  JSStringRef r = string_alloc(s->length);
  if (s->h.bits & STR_WIDE) memcpy(r->chars, s->u.wide, s->length * sizeof(JSChar));
  else for (uint32_t i = 0; i < s->length; i++) r->chars[i] = s->u.narrow[i];
  return r;
}

static key name_of(runtime *rt, JSStringRef name) { return key_from_string(rt, engine_string(rt, name)); }

// UTF-8 of a JSStringRef, malloc'd, for the compiler and for native names.
static char *utf8_copy(JSStringRef s, size_t *length) {
  size_t size = s ? JSStringGetMaximumUTF8CStringSize(s) : 1;
  char *text = malloc(size);
  if (!text) abort();
  size_t n = s ? JSStringGetUTF8CString(s, text, size) : (text[0] = 0, 1);
  if (length) *length = n - 1;
  return text;
}

// ---- Entering JavaScript: jobs drain when the outermost entry returns, as JavaScriptCore drains microtasks.
static void enter(runtime *rt) { rt->depth++; }

static void leave(runtime *rt) {
  if (--rt->depth) return;
  bool had = rt->has_exception;
  value pending = had ? take_exception(rt) : V_EMPTY;
  root_range range;
  gc_push_roots(rt, &range, &pending, 1);
  rt->depth++;
  run_jobs(rt);
  rt->depth--;
  gc_pop_roots(rt, &range);
  if (had) throw_value(rt, pending);
}

// The pending exception into *exception (or dropped), and NULL for the caller to return.
static void *failed(runtime *rt, JSValueRef *exception) {
  value e = take_exception(rt);
  if (exception) *exception = R(e);
  return NULL;
}

// ---- Contexts.
static void api_finalize(runtime *rt, object *o);
static value api_call(runtime *rt, object *o, value this_value, int argc, value *argv, value new_target);

JSGlobalContextRef JSGlobalContextCreate(JSClassRef global_class) {
  (void)global_class;
  runtime *rt = runtime_new();
  rt->finalize_api = api_finalize;
  rt->api_call = api_call;
  return (JSGlobalContextRef)rt;
}

JSGlobalContextRef JSGlobalContextRetain(JSGlobalContextRef ctx) { return ctx; }
void JSGlobalContextRelease(JSGlobalContextRef ctx) { (void)ctx; }
JSObjectRef JSContextGetGlobalObject(JSContextRef ctx) { return O(cell_value(RT(ctx)->global)); }
JSGlobalContextRef JSContextGetGlobalContext(JSContextRef ctx) { return (JSGlobalContextRef)ctx; }
void JSGarbageCollect(JSContextRef ctx) { gc_collect(RT(ctx)); }

JSValueRef JSEvaluateScript(JSContextRef ctx, JSStringRef script, JSObjectRef this_object, JSStringRef url, int line,
                            JSValueRef *exception) {
  runtime *rt = RT(ctx);
  size_t length;
  char *source = utf8_copy(script, &length);
  value name = url ? engine_string(rt, url) : V_UNDEFINED;
  enter(rt);
  value code = compile_script(rt, source, length, name, line > 0 ? line : 1, false);
  free(source);
  value r = code == V_EXCEPTION ? code : run_script(rt, code, this_object ? V(this_object) : cell_value(rt->global));
  leave(rt);
  if (r == V_EXCEPTION || rt->has_exception) return failed(rt, exception);
  return R(r);
}

bool JSCheckScriptSyntax(JSContextRef ctx, JSStringRef script, JSStringRef url, int line, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  size_t length;
  char *source = utf8_copy(script, &length);
  value code = compile_script(rt, source, length, url ? engine_string(rt, url) : V_UNDEFINED, line > 0 ? line : 1, false);
  free(source);
  if (code == V_EXCEPTION) return failed(rt, exception), false;
  return true;
}

// ---- Values.
JSType JSValueGetType(JSContextRef ctx, JSValueRef x) {
  value v = ARG_V(x);
  if (v == V_UNDEFINED) return kJSTypeUndefined;
  if (v == V_NULL) return kJSTypeNull;
  if (is_bool(v)) return kJSTypeBoolean;
  if (is_number(v)) return kJSTypeNumber;
  if (is_string(v)) return kJSTypeString;
  if (is_symbol(v)) return kJSTypeSymbol;
  if (is_bigint(v)) return kJSTypeBigInt;
  return kJSTypeObject;
}

bool JSValueIsUndefined(JSContextRef ctx, JSValueRef x) { return ARG_V(x) == V_UNDEFINED; }
bool JSValueIsNull(JSContextRef ctx, JSValueRef x) { return ARG_V(x) == V_NULL; }
bool JSValueIsBoolean(JSContextRef ctx, JSValueRef x) { return is_bool(ARG_V(x)); }
bool JSValueIsNumber(JSContextRef ctx, JSValueRef x) { return is_number(ARG_V(x)); }
bool JSValueIsString(JSContextRef ctx, JSValueRef x) { return is_string(ARG_V(x)); }
bool JSValueIsSymbol(JSContextRef ctx, JSValueRef x) { return is_symbol(ARG_V(x)); }
bool JSValueIsObject(JSContextRef ctx, JSValueRef x) { return is_object(ARG_V(x)); }
bool JSValueIsArray(JSContextRef ctx, JSValueRef x) { return has_class(ARG_V(x), CL_ARRAY); }
bool JSValueIsDate(JSContextRef ctx, JSValueRef x) { return has_class(ARG_V(x), CL_DATE); }
bool JSValueIsStrictEqual(JSContextRef ctx, JSValueRef a, JSValueRef b) { return strict_equal(ARG_V(a), ARG_V(b)); }

bool JSValueIsEqual(JSContextRef ctx, JSValueRef a, JSValueRef b, JSValueRef *exception) {
  int r = loose_equal(RT(ctx), ARG_V(a), ARG_V(b));
  if (r < 0) return failed(RT(ctx), exception), false;
  return r;
}

bool JSValueIsInstanceOfConstructor(JSContextRef ctx, JSValueRef x, JSObjectRef c, JSValueRef *exception) {
  bool result = false;
  if (!instance_of(RT(ctx), ARG_V(x), V(c), &result)) return failed(RT(ctx), exception), false;
  return result;
}

JSValueRef JSValueMakeUndefined(JSContextRef ctx) { return R(V_UNDEFINED); }
JSValueRef JSValueMakeNull(JSContextRef ctx) { return R(V_NULL); }
JSValueRef JSValueMakeBoolean(JSContextRef ctx, bool b) { return R(make_bool(b)); }
JSValueRef JSValueMakeNumber(JSContextRef ctx, double d) { return R(make_number(d)); }
JSValueRef JSValueMakeString(JSContextRef ctx, JSStringRef s) { return R(engine_string(RT(ctx), s)); }

JSValueRef JSValueMakeFromJSONString(JSContextRef ctx, JSStringRef s) {
  runtime *rt = RT(ctx);
  value r = json_parse(rt, engine_string(rt, s), V_UNDEFINED);
  if (r == V_EXCEPTION) { take_exception(rt); return NULL; }
  return R(r);
}

JSStringRef JSValueCreateJSONString(JSContextRef ctx, JSValueRef x, unsigned indent, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value r = json_stringify(rt, ARG_V(x), V_UNDEFINED, make_int((int32_t)(indent > 10 ? 10 : indent)));
  if (r == V_EXCEPTION) return failed(rt, exception);
  if (!is_string(r)) return NULL;
  return api_string(r);
}

bool JSValueToBoolean(JSContextRef ctx, JSValueRef x) { return to_boolean(ARG_V(x)); }

double JSValueToNumber(JSContextRef ctx, JSValueRef x, JSValueRef *exception) {
  double d;
  if (!to_number(RT(ctx), ARG_V(x), &d)) return failed(RT(ctx), exception), NAN;
  return d;
}

JSStringRef JSValueToStringCopy(JSContextRef ctx, JSValueRef x, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value s = to_string(rt, ARG_V(x));
  if (s == V_EXCEPTION) return failed(rt, exception);
  return api_string(s);
}

JSObjectRef JSValueToObject(JSContextRef ctx, JSValueRef x, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value o = to_object(rt, ARG_V(x));
  if (o == V_EXCEPTION) return failed(rt, exception);
  return O(o);
}

void JSValueProtect(JSContextRef ctx, JSValueRef x) { if (x) gc_protect(RT(ctx), V(x)); }
void JSValueUnprotect(JSContextRef ctx, JSValueRef x) { if (x) gc_unprotect(RT(ctx), V(x)); }

// ---- Classes: an object of a class is CL_API with the host's private data; the class's static functions live on
// one prototype per class, made at the class's first object.
struct OpaqueJSClass {
  size_t refs;
  JSClassDefinition definition;
  char *name;
  runtime *rt;
  value proto;  // protected
};

typedef struct {
  object o;
  void *data;
  JSClassRef cls;
} api_object;

JSClassRef JSClassCreate(const JSClassDefinition *definition) {
  JSClassRef c = calloc(1, sizeof *c);
  if (!c) abort();
  c->refs = 1, c->definition = *definition;
  c->name = strdup(definition->className ? definition->className : "Object");
  c->definition.className = c->name;
  c->proto = V_UNDEFINED;
  return c;
}

JSClassRef JSClassRetain(JSClassRef c) { c->refs++; return c; }

void JSClassRelease(JSClassRef c) {
  if (!c || --c->refs) return;
  if (c->rt && is_object(c->proto)) gc_unprotect(c->rt, c->proto);
  free(c->name), free(c);
}

static void api_finalize(runtime *rt, object *o) {
  api_object *a = (api_object *)o;
  for (JSClassRef c = a->cls; c; c = c->definition.parentClass)
    if (c->definition.finalize) c->definition.finalize(O(cell_value(o)));
}

static value api_call(runtime *rt, object *o, value this_value, int argc, value *argv, value new_target) {
  api_object *a = (api_object *)o;
  JSValueRef exception = NULL;
  if (new_target != V_UNDEFINED) {
    for (JSClassRef c = a->cls; c; c = c->definition.parentClass) {
      if (c->definition.callAsConstructor) {
        JSObjectRef r = c->definition.callAsConstructor((JSContextRef)rt, O(cell_value(o)), (size_t)argc,
                                                        (const JSValueRef *)argv, &exception);
        if (exception) return throw_value(rt, V(exception));
        if (rt->has_exception) return V_EXCEPTION;
        return r ? V(r) : V_UNDEFINED;
      }
    }
    return throw_error(rt, E_TYPE, "not a constructor");
  }
  value self = this_value;
  if (is_nullish(self)) self = cell_value(rt->global);
  else if (!is_object(self)) { self = to_object(rt, self); if (self == V_EXCEPTION) return self; }
  for (JSClassRef c = a->cls; c; c = c->definition.parentClass) {
    if (c->definition.callAsFunction) {
      JSValueRef r = c->definition.callAsFunction((JSContextRef)rt, O(cell_value(o)), O(self), (size_t)argc,
                                                  (const JSValueRef *)argv, &exception);
      if (exception) return throw_value(rt, V(exception));
      if (rt->has_exception) return V_EXCEPTION;
      return r ? V(r) : V_UNDEFINED;
    }
  }
  return throw_error(rt, E_TYPE, "not a function");
}

// A host callback as a native function: the callback's address rides in data[0] as a number.
static value callback_trampoline(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  native *n = (native *)as_object(fn);
  JSObjectCallAsFunctionCallback cb = (JSObjectCallAsFunctionCallback)(uintptr_t)as_double(n->data[0]);
  // A sloppy callee's this: the global object for undefined or null, a wrapper for a primitive.
  value self = this_value;
  if (is_nullish(self)) self = cell_value(rt->global);
  else if (!is_object(self)) { self = to_object(rt, self); if (self == V_EXCEPTION) return self; }
  JSValueRef exception = NULL;
  JSValueRef r = cb((JSContextRef)rt, O(fn), O(self), (size_t)argc, (const JSValueRef *)argv, &exception);
  if (exception) return throw_value(rt, V(exception));
  if (rt->has_exception) return V_EXCEPTION;
  return r ? V(r) : V_UNDEFINED;
}

static value callback_function(runtime *rt, const char *name, JSObjectCallAsFunctionCallback cb) {
  value f = native_new(rt, callback_trampoline, name, 0, 0);
  ((native *)as_object(f))->data[0] = make_double((double)(uintptr_t)cb);
  return f;
}

static value class_proto(runtime *rt, JSClassRef c) {
  if (c->rt == rt && is_object(c->proto)) return c->proto;
  object *parent = c->definition.parentClass ? as_object(class_proto(rt, c->definition.parentClass)) : as_object(rt->intrinsics[I_ObjectPrototype]);
  value proto = obj_new_proto(rt, parent);
  root_range range;
  gc_push_roots(rt, &range, &proto, 1);
  for (const JSStaticFunction *f = c->definition.staticFunctions; f && f->name; f++) {
    value fn = callback_function(rt, f->name, f->callAsFunction);
    int flags = P_CONFIGURABLE | ((f->attributes & kJSPropertyAttributeReadOnly) ? 0 : P_WRITABLE) |
                ((f->attributes & kJSPropertyAttributeDontEnum) ? 0 : P_ENUMERABLE);
    obj_define(rt, as_object(proto), atom_from_ascii(rt, f->name), fn, flags);
  }
  obj_define(rt, as_object(proto), rt->symbols[S_toStringTag], str_from_ascii(rt, c->name), P_CONFIGURABLE);
  gc_pop_roots(rt, &range);
  if (c->rt && is_object(c->proto)) gc_unprotect(c->rt, c->proto);
  c->rt = rt, c->proto = proto;
  gc_protect(rt, proto);
  return proto;
}

JSObjectRef JSObjectMake(JSContextRef ctx, JSClassRef c, void *data) {
  runtime *rt = RT(ctx);
  if (!c) return O(obj_new(rt));
  object *proto = as_object(class_proto(rt, c));
  api_object *a = (api_object *)obj_alloc(rt, CL_API, proto, sizeof(api_object));
  a->data = data, a->cls = c;
  for (JSClassRef k = c; k; k = k->definition.parentClass) {
    if (k->definition.callAsFunction) a->o.flags |= O_CALLABLE;
    if (k->definition.callAsConstructor) a->o.flags |= O_CONSTRUCTOR;
    if (k->definition.initialize) k->definition.initialize(ctx, O(cell_value(&a->o)));
  }
  return O(cell_value(&a->o));
}

void *JSObjectGetPrivate(JSObjectRef x) {
  value v = V(x);
  return has_class(v, CL_API) ? ((api_object *)as_object(v))->data : NULL;
}

bool JSObjectSetPrivate(JSObjectRef x, void *data) {
  value v = V(x);
  if (!has_class(v, CL_API)) return false;
  ((api_object *)as_object(v))->data = data;
  return true;
}

bool JSValueIsObjectOfClass(JSContextRef ctx, JSValueRef x, JSClassRef c) {
  value v = ARG_V(x);
  if (!has_class(v, CL_API)) return false;
  for (JSClassRef k = ((api_object *)as_object(v))->cls; k; k = k->definition.parentClass) if (k == c) return true;
  return false;
}

// ---- Objects.
JSObjectRef JSObjectMakeFunctionWithCallback(JSContextRef ctx, JSStringRef name, JSObjectCallAsFunctionCallback cb) {
  char *text = utf8_copy(name, NULL);
  value f = callback_function(RT(ctx), name ? text : "anonymous", cb);
  free(text);
  return O(f);
}

JSObjectRef JSObjectMakeFunction(JSContextRef ctx, JSStringRef name, unsigned count, const JSStringRef names[],
                                 JSStringRef body, JSStringRef url, int line, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  builder b;
  sb_init(&b);
  for (unsigned i = 0; i < count; i++) {
    if (i) sb_char(&b, ',');
    for (size_t j = 0; j < names[i]->length; j++) sb_char(&b, names[i]->chars[j]);
  }
  value params = sb_finish(rt, &b);
  JSStringRef p = api_string(params);
  size_t params_length, body_length;
  char *params_text = utf8_copy(p, &params_length), *body_text = utf8_copy(body, &body_length);
  JSStringRelease(p);
  enter(rt);
  value f = compile_function(rt, params_text, params_length, body_text, body_length, url ? engine_string(rt, url) : V_UNDEFINED, 0);
  leave(rt);
  free(params_text), free(body_text);
  if (f == V_EXCEPTION || rt->has_exception) return failed(rt, exception);
  if (name) {
    obj_define(rt, as_object(f), ATOM(rt, name), engine_string(rt, name), P_CONFIGURABLE);
  }
  (void)line;
  return O(f);
}

JSObjectRef JSObjectMakeArray(JSContextRef ctx, size_t count, const JSValueRef items[], JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value a = array_new(rt, 0);
  for (size_t i = 0; i < count; i++) array_push(rt, as_object(a), ARG_V(items[i]));
  return O(a);
}

static JSObjectRef construct_global(JSContextRef ctx, const char *name, size_t count, const JSValueRef items[],
                                    JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value c = obj_get(rt, cell_value(rt->global), atom_from_ascii(rt, name));
  if (c == V_EXCEPTION) return failed(rt, exception);
  value args[8];
  int n = count > 8 ? 8 : (int)count;
  for (int i = 0; i < n; i++) args[i] = ARG_V(items[i]);
  enter(rt);
  value r = construct(rt, c, n, args, c);
  leave(rt);
  if (r == V_EXCEPTION || rt->has_exception) return failed(rt, exception);
  return O(r);
}

JSObjectRef JSObjectMakeError(JSContextRef ctx, size_t count, const JSValueRef items[], JSValueRef *exception) {
  return construct_global(ctx, "Error", count, items, exception);
}

JSObjectRef JSObjectMakeDate(JSContextRef ctx, size_t count, const JSValueRef items[], JSValueRef *exception) {
  return construct_global(ctx, "Date", count, items, exception);
}

JSValueRef JSObjectGetPrototype(JSContextRef ctx, JSObjectRef x) {
  object *p = as_object(V(x))->proto;
  return R(p ? cell_value(p) : V_NULL);
}

void JSObjectSetPrototype(JSContextRef ctx, JSObjectRef x, JSValueRef proto) {
  value p = ARG_V(proto);
  if (!is_object(p) && p != V_NULL) return;
  obj_set_proto(RT(ctx), as_object(V(x)), p == V_NULL ? NULL : as_object(p), false);
  if (RT(ctx)->has_exception) take_exception(RT(ctx));
}

bool JSObjectHasProperty(JSContextRef ctx, JSObjectRef x, JSStringRef name) {
  runtime *rt = RT(ctx);
  int r = obj_has(rt, as_object(V(x)), name_of(rt, name));
  if (r < 0) { take_exception(rt); return false; }
  return r;
}

JSValueRef JSObjectGetProperty(JSContextRef ctx, JSObjectRef x, JSStringRef name, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value r = obj_get(rt, V(x), name_of(rt, name));
  if (r == V_EXCEPTION) return failed(rt, exception);
  return R(r);
}

static int define_flags(JSPropertyAttributes a) {
  return ((a & kJSPropertyAttributeReadOnly) ? 0 : P_WRITABLE) | ((a & kJSPropertyAttributeDontEnum) ? 0 : P_ENUMERABLE) |
         ((a & kJSPropertyAttributeDontDelete) ? 0 : P_CONFIGURABLE);
}

static void set_property(runtime *rt, value obj, key k, value v, JSPropertyAttributes attributes, JSValueRef *exception) {
  bool ok = attributes == kJSPropertyAttributeNone ? obj_set(rt, obj, k, v, false)
                                                   : obj_define(rt, as_object(obj), k, v, define_flags(attributes));
  if (!ok && rt->has_exception) failed(rt, exception);
}

void JSObjectSetProperty(JSContextRef ctx, JSObjectRef x, JSStringRef name, JSValueRef v, JSPropertyAttributes attributes,
                         JSValueRef *exception) {
  runtime *rt = RT(ctx);
  set_property(rt, V(x), name_of(rt, name), ARG_V(v), attributes, exception);
}

bool JSObjectDeleteProperty(JSContextRef ctx, JSObjectRef x, JSStringRef name, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  int r = obj_delete(rt, as_object(V(x)), name_of(rt, name), false);
  if (r < 0) return failed(rt, exception), false;
  return r;
}

JSValueRef JSObjectGetPropertyAtIndex(JSContextRef ctx, JSObjectRef x, unsigned index, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value obj = V(x);
  if (has_class(obj, CL_ARRAY)) {
    object *a = as_object(obj);
    if (index < a->length && index < a->capacity && a->elements[index] != V_EMPTY && !(a->flags & O_SPARSE))
      return R(a->elements[index]);
  }
  value r = obj_get(rt, obj, index <= 0x7FFFFFFE ? index_key(index) : key_from_string(rt, str_from_number(rt, index)));
  if (r == V_EXCEPTION) return failed(rt, exception);
  return R(r);
}

void JSObjectSetPropertyAtIndex(JSContextRef ctx, JSObjectRef x, unsigned index, JSValueRef v, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  set_property(rt, V(x), index <= 0x7FFFFFFE ? index_key(index) : key_from_string(rt, str_from_number(rt, index)),
               ARG_V(v), kJSPropertyAttributeNone, exception);
}

JSValueRef JSObjectGetPropertyForKey(JSContextRef ctx, JSObjectRef x, JSValueRef k, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  key name = to_key(rt, ARG_V(k));
  if (name == KEY_NONE) return failed(rt, exception);
  value r = obj_get(rt, V(x), name);
  if (r == V_EXCEPTION) return failed(rt, exception);
  return R(r);
}

void JSObjectSetPropertyForKey(JSContextRef ctx, JSObjectRef x, JSValueRef k, JSValueRef v, JSPropertyAttributes attributes,
                               JSValueRef *exception) {
  runtime *rt = RT(ctx);
  key name = to_key(rt, ARG_V(k));
  if (name == KEY_NONE) { failed(rt, exception); return; }
  set_property(rt, V(x), name, ARG_V(v), attributes, exception);
}

bool JSObjectIsFunction(JSContextRef ctx, JSObjectRef x) { return x && is_callable(V(x)); }
bool JSObjectIsConstructor(JSContextRef ctx, JSObjectRef x) { return x && is_constructor(V(x)); }

JSValueRef JSObjectCallAsFunction(JSContextRef ctx, JSObjectRef fn, JSObjectRef this_object, size_t count,
                                  const JSValueRef items[], JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value local[16], *args = count <= 16 ? local : malloc(count * sizeof(value));
  if (!args) abort();
  for (size_t i = 0; i < count; i++) args[i] = ARG_V(items[i]);
  root_range range;
  gc_push_roots(rt, &range, args, count);
  enter(rt);
  value r = call(rt, V(fn), this_object ? V(this_object) : cell_value(rt->global), (int)count, args);
  leave(rt);
  gc_pop_roots(rt, &range);
  if (args != local) free(args);
  if (r == V_EXCEPTION || rt->has_exception) return failed(rt, exception);
  return R(r);
}

JSObjectRef JSObjectCallAsConstructor(JSContextRef ctx, JSObjectRef fn, size_t count, const JSValueRef items[],
                                      JSValueRef *exception) {
  runtime *rt = RT(ctx);
  if (!is_constructor(V(fn))) {
    throw_error(rt, E_TYPE, "not a constructor");
    return failed(rt, exception);
  }
  value local[16], *args = count <= 16 ? local : malloc(count * sizeof(value));
  if (!args) abort();
  for (size_t i = 0; i < count; i++) args[i] = ARG_V(items[i]);
  root_range range;
  gc_push_roots(rt, &range, args, count);
  enter(rt);
  value r = construct(rt, V(fn), (int)count, args, V(fn));
  leave(rt);
  gc_pop_roots(rt, &range);
  if (args != local) free(args);
  if (r == V_EXCEPTION || rt->has_exception) return failed(rt, exception);
  return O(r);
}

JSObjectRef JSObjectGetProxyTarget(JSObjectRef x) {
  value v = V(x);
  if (!has_class(v, CL_PROXY)) return NULL;
  value target = ((proxy_object *)as_object(v))->target;
  return is_object(target) ? O(target) : NULL;
}

// ---- Property names: the enumerable string-keyed properties, the object's own and then its prototypes', as for-in.
struct OpaqueJSPropertyNameArray {
  size_t refs, count;
  JSStringRef names[];
};

JSPropertyNameArrayRef JSObjectCopyPropertyNames(JSContextRef ctx, JSObjectRef x) {
  runtime *rt = RT(ctx);
  value keys = array_new(rt, 0);
  root_range range;
  gc_push_roots(rt, &range, &keys, 1);
  for (object *o = as_object(V(x)); o; o = o->proto) {
    value own = obj_own_keys(rt, o, KEYS_STRINGS | KEYS_ENUMERABLE);
    if (own == V_EXCEPTION) { take_exception(rt); break; }
    object *a = as_object(own), *all = as_object(keys);
    for (uint32_t i = 0; i < a->length; i++) {
      bool seen = false;
      for (uint32_t j = 0; j < all->length && !seen; j++) seen = strict_equal(all->elements[j], a->elements[i]);
      if (!seen) array_push(rt, all, a->elements[i]);
    }
    if (o->class_id == CL_PROXY) break;
  }
  object *all = as_object(keys);
  JSPropertyNameArrayRef r = malloc(sizeof *r + all->length * sizeof(JSStringRef));
  if (!r) abort();
  r->refs = 1, r->count = all->length;
  for (uint32_t i = 0; i < all->length; i++) {
    value s = to_string(rt, all->elements[i]);
    r->names[i] = api_string(s == V_EXCEPTION ? (take_exception(rt), str_from_ascii(rt, "")) : s);
  }
  gc_pop_roots(rt, &range);
  return r;
}

JSPropertyNameArrayRef JSPropertyNameArrayRetain(JSPropertyNameArrayRef a) { a->refs++; return a; }

void JSPropertyNameArrayRelease(JSPropertyNameArrayRef a) {
  if (!a || --a->refs) return;
  for (size_t i = 0; i < a->count; i++) JSStringRelease(a->names[i]);
  free(a);
}

size_t JSPropertyNameArrayGetCount(JSPropertyNameArrayRef a) { return a->count; }
JSStringRef JSPropertyNameArrayGetNameAtIndex(JSPropertyNameArrayRef a, size_t i) { return a->names[i]; }

// ---- Typed arrays. The engine's kinds: Int8, Uint8, Uint8Clamped, Int16, Uint16, Int32, Uint32, Float16, Float32,
// Float64, BigInt64, BigUint64.
static const int engine_kind[] = { 0, 3, 5, 1, 2, 4, 6, 8, 9, -1, -1, 10, 11 };
static const JSTypedArrayType api_kind[] = {
  kJSTypedArrayTypeInt8Array, kJSTypedArrayTypeUint8Array, kJSTypedArrayTypeUint8ClampedArray, kJSTypedArrayTypeInt16Array,
  kJSTypedArrayTypeUint16Array, kJSTypedArrayTypeInt32Array, kJSTypedArrayTypeUint32Array, kJSTypedArrayTypeNone,
  kJSTypedArrayTypeFloat32Array, kJSTypedArrayTypeFloat64Array, kJSTypedArrayTypeBigInt64Array,
  kJSTypedArrayTypeBigUint64Array };
static const uint8_t kind_bytes[] = { 1, 1, 1, 2, 2, 4, 4, 2, 4, 8, 8, 8 };

JSTypedArrayType JSValueGetTypedArrayType(JSContextRef ctx, JSValueRef x, JSValueRef *exception) {
  value v = ARG_V(x);
  if (has_class(v, CL_ARRAY_BUFFER)) return kJSTypedArrayTypeArrayBuffer;
  int kind;
  uint8_t *bytes;
  size_t offset, length;
  if (!typed_array_info(v, &kind, &bytes, &offset, &length, NULL)) return kJSTypedArrayTypeNone;
  return api_kind[kind];
}

JSObjectRef JSObjectMakeTypedArray(JSContextRef ctx, JSTypedArrayType type, size_t length, JSValueRef *exception) {
  runtime *rt = RT(ctx);
  if ((unsigned)type > kJSTypedArrayTypeBigUint64Array || engine_kind[type] < 0) {
    throw_error(rt, E_TYPE, "Invalid typed array type");
    return failed(rt, exception);
  }
  value r = typed_array_alloc(rt, engine_kind[type], length);
  if (r == V_EXCEPTION) return failed(rt, exception);
  return O(r);
}

JSObjectRef JSObjectMakeArrayBufferWithBytesNoCopy(JSContextRef ctx, void *bytes, size_t length,
                                                   JSTypedArrayBytesDeallocator release, void *context,
                                                   JSValueRef *exception) {
  runtime *rt = RT(ctx);
  value r = array_buffer_external(rt, bytes, length, release, context);
  if (r == V_EXCEPTION) return failed(rt, exception);
  return O(r);
}

JSObjectRef JSObjectMakeTypedArrayWithBytesNoCopy(JSContextRef ctx, JSTypedArrayType type, void *bytes, size_t length,
                                                  JSTypedArrayBytesDeallocator release, void *context,
                                                  JSValueRef *exception) {
  runtime *rt = RT(ctx);
  if ((unsigned)type > kJSTypedArrayTypeBigUint64Array || engine_kind[type] < 0) {
    throw_error(rt, E_TYPE, "Invalid typed array type");
    return failed(rt, exception);
  }
  int kind = engine_kind[type];
  value buffer = array_buffer_external(rt, bytes, length, release, context);
  if (buffer == V_EXCEPTION) return failed(rt, exception);
  root_range range;
  gc_push_roots(rt, &range, &buffer, 1);
  value r = typed_array_new(rt, kind, buffer, 0, length / kind_bytes[kind]);
  gc_pop_roots(rt, &range);
  if (r == V_EXCEPTION) return failed(rt, exception);
  return O(r);
}

JSObjectRef JSObjectMakeTypedArrayWithArrayBuffer(JSContextRef ctx, JSTypedArrayType type, JSObjectRef buffer,
                                                  JSValueRef *exception) {
  runtime *rt = RT(ctx);
  if ((unsigned)type > kJSTypedArrayTypeBigUint64Array || engine_kind[type] < 0) {
    throw_error(rt, E_TYPE, "Invalid typed array type");
    return failed(rt, exception);
  }
  size_t length = 0;
  buffer_bytes(V(buffer), &length);
  int kind = engine_kind[type];
  value r = typed_array_new(rt, kind, V(buffer), 0, length / kind_bytes[kind]);
  if (r == V_EXCEPTION) return failed(rt, exception);
  return O(r);
}

void *JSObjectGetTypedArrayBytesPtr(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  int kind;
  uint8_t *bytes;
  size_t offset, length;
  if (!typed_array_info(V(x), &kind, &bytes, &offset, &length, NULL)) return NULL;
  return bytes;
}

size_t JSObjectGetTypedArrayLength(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  int kind;
  uint8_t *bytes;
  size_t offset, length;
  if (!typed_array_info(V(x), &kind, &bytes, &offset, &length, NULL)) return 0;
  return length / kind_bytes[kind];
}

size_t JSObjectGetTypedArrayByteLength(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  int kind;
  uint8_t *bytes;
  size_t offset, length;
  if (!typed_array_info(V(x), &kind, &bytes, &offset, &length, NULL)) return 0;
  return length;
}

size_t JSObjectGetTypedArrayByteOffset(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  int kind;
  uint8_t *bytes;
  size_t offset, length;
  if (!typed_array_info(V(x), &kind, &bytes, &offset, &length, NULL)) return 0;
  return offset;
}

JSObjectRef JSObjectGetTypedArrayBuffer(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  int kind;
  uint8_t *bytes;
  size_t offset, length;
  value buffer;
  if (!typed_array_info(V(x), &kind, &bytes, &offset, &length, &buffer)) return NULL;
  return O(buffer);
}

void *JSObjectGetArrayBufferBytesPtr(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  size_t length;
  return has_class(V(x), CL_ARRAY_BUFFER) ? buffer_bytes(V(x), &length) : NULL;
}

size_t JSObjectGetArrayBufferByteLength(JSContextRef ctx, JSObjectRef x, JSValueRef *exception) {
  size_t length = 0;
  if (has_class(V(x), CL_ARRAY_BUFFER)) buffer_bytes(V(x), &length);
  return length;
}
