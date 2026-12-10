// Unicode beyond Latin-1: case mapping, normalization, collation and character properties come from the operating
// system's ICU (libicucore on macOS, icu.dll on Windows, libicuuc on Linux), found when first needed. Nothing is
// linked at build time. Without ICU, case mapping and properties fall back to Latin-1 and the rest to code units.
#include <stdio.h>
#include <stdlib.h>
#include "engine.h"
#include "unicode.h"
#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

typedef int32_t (*case_fn)(uint16_t *, int32_t, const uint16_t *, int32_t, const char *, int *);
typedef const void *(*norm_instance_fn)(int *);
typedef int32_t (*normalize_fn)(const void *, const uint16_t *, int32_t, uint16_t *, int32_t, int *);
typedef void *(*collator_open_fn)(const char *, int *);
typedef int (*collate_fn)(const void *, const uint16_t *, int32_t, const uint16_t *, int32_t);
typedef int8_t (*bool_property_fn)(int32_t, int);
typedef int32_t (*int_property_fn)(int32_t, int);
typedef int8_t (*char_type_fn)(int32_t);
typedef int32_t (*char_map_fn)(int32_t);
typedef int32_t (*fold_fn)(int32_t, uint32_t);
typedef int (*property_enum_fn)(const char *);
typedef int32_t (*property_value_enum_fn)(int, const char *);
typedef int8_t (*has_script_fn)(int32_t, int);
typedef void *(*cal_open_fn)(const uint16_t *, int32_t, const char *, int, int *);
typedef void (*cal_close_fn)(void *);
typedef void (*cal_set_millis_fn)(void *, double, int *);
typedef int32_t (*cal_get_fn)(const void *, int, int *);

static struct {
  bool tried, found;
  case_fn upper, lower;
  norm_instance_fn nfc, nfd, nfkc, nfkd;
  normalize_fn normalize;
  collator_open_fn collator_open;
  collate_fn collate;
  bool_property_fn has_binary_property;
  int_property_fn int_property;
  char_type_fn char_type;
  char_map_fn to_upper, to_lower;
  fold_fn fold;
  property_enum_fn property_enum;
  property_value_enum_fn property_value_enum;
  has_script_fn has_script;
  cal_open_fn cal_open;
  cal_close_fn cal_close;
  cal_set_millis_fn cal_set_millis;
  cal_get_fn cal_get;
  void *collator;
} icu;

static void *library;

static void *find(const char *name) {
  char versioned[64];
#if defined(_WIN32)
  void *p = (void *)GetProcAddress((HMODULE)library, name);
#else
  void *p = dlsym(library, name);
#endif
  if (p) return p;
  for (int v = 80; v >= 50 && !p; v--) {  // Linux builds suffix each name with the ICU version
    snprintf(versioned, sizeof versioned, "%s_%d", name, v);
#if defined(_WIN32)
    p = (void *)GetProcAddress((HMODULE)library, versioned);
#else
    p = dlsym(library, versioned);
#endif
  }
  return p;
}

static bool load(void) {
  if (icu.tried) return icu.found;
  icu.tried = true;
#if defined(_WIN32)
  library = LoadLibraryA("icu.dll");
  if (!library) library = LoadLibraryA("icuuc.dll");
#elif defined(__APPLE__)
  library = dlopen("/usr/lib/libicucore.A.dylib", RTLD_LAZY | RTLD_LOCAL);
#else
  static const char *const names[] = { "libicuuc.so", "libicuuc.so.74", "libicuuc.so.72", "libicuuc.so.70", "libicuuc.so.67", "libicuuc.so.66" };
  for (size_t i = 0; i < sizeof names / sizeof *names && !library; i++) library = dlopen(names[i], RTLD_LAZY | RTLD_LOCAL);
#endif
  if (!library) return false;
  icu.upper = (case_fn)find("u_strToUpper");
  icu.lower = (case_fn)find("u_strToLower");
  icu.nfc = (norm_instance_fn)find("unorm2_getNFCInstance");
  icu.nfd = (norm_instance_fn)find("unorm2_getNFDInstance");
  icu.nfkc = (norm_instance_fn)find("unorm2_getNFKCInstance");
  icu.nfkd = (norm_instance_fn)find("unorm2_getNFKDInstance");
  icu.normalize = (normalize_fn)find("unorm2_normalize");
  icu.has_binary_property = (bool_property_fn)find("u_hasBinaryProperty");
  icu.int_property = (int_property_fn)find("u_getIntPropertyValue");
  icu.char_type = (char_type_fn)find("u_charType");
  icu.to_upper = (char_map_fn)find("u_toupper");
  icu.to_lower = (char_map_fn)find("u_tolower");
  icu.fold = (fold_fn)find("u_foldCase");
  icu.property_enum = (property_enum_fn)find("u_getPropertyEnum");
  icu.property_value_enum = (property_value_enum_fn)find("u_getPropertyValueEnum");
  icu.has_script = (has_script_fn)find("uscript_hasScript");
#if defined(__APPLE__) || defined(_WIN32)
  icu.cal_open = (cal_open_fn)find("ucal_open");
  icu.cal_close = (cal_close_fn)find("ucal_close");
  icu.cal_set_millis = (cal_set_millis_fn)find("ucal_setMillis");
  icu.cal_get = (cal_get_fn)find("ucal_get");
#endif
#if !defined(__APPLE__) && !defined(_WIN32)
  // Collation lives in libicui18n on Linux.
  void *i18n = dlopen("libicui18n.so", RTLD_LAZY | RTLD_LOCAL);
  if (i18n) {
    void *saved = library;
    library = i18n;
    icu.collator_open = (collator_open_fn)find("ucol_open");
    icu.collate = (collate_fn)find("ucol_strcoll");
    icu.cal_open = (cal_open_fn)find("ucal_open");
    icu.cal_close = (cal_close_fn)find("ucal_close");
    icu.cal_set_millis = (cal_set_millis_fn)find("ucal_setMillis");
    icu.cal_get = (cal_get_fn)find("ucal_get");
    library = saved;
  }
#else
  icu.collator_open = (collator_open_fn)find("ucol_open");
  icu.collate = (collate_fn)find("ucol_strcoll");
#endif
  icu.found = icu.upper && icu.lower;
  return icu.found;
}

static uint16_t *units_of(const string *s, uint16_t *local, size_t room) {
  uint16_t *u = s->length <= room ? local : malloc(s->length * sizeof(uint16_t));
  for (uint32_t i = 0; i < s->length; i++) u[i] = str_at(s, i);
  return u;
}

static value latin1_case(runtime *rt, const string *s, bool upper) {
  builder b;
  sb_init(&b);
  for (uint32_t i = 0; i < s->length; i++) {
    uint16_t c = str_at(s, i);
    if (upper) {
      if (c == 0xDF) { sb_ascii(&b, "SS"); continue; }
      if (c == 0xB5) { sb_char(&b, 0x39C); continue; }
      if (c == 0xFF) { sb_char(&b, 0x178); continue; }
      if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) c -= 32;
    } else if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) {
      c += 32;
    }
    sb_char(&b, c);
  }
  return sb_finish(rt, &b);
}

value unicode_case(runtime *rt, value v, bool upper) {
  const string *s = as_string(v);
  bool ascii = true, narrow = !(s->h.bits & STR_WIDE);
  for (uint32_t i = 0; i < s->length && ascii; i++) ascii = str_at(s, i) < 128;
  if (ascii) {
    bool changes = false;
    for (uint32_t i = 0; i < s->length && !changes; i++) {
      uint16_t c = str_at(s, i);
      changes = upper ? (c >= 'a' && c <= 'z') : (c >= 'A' && c <= 'Z');
    }
    if (!changes) return v;
    return latin1_case(rt, s, upper);
  }
  if (!load()) return narrow ? latin1_case(rt, s, upper) : v;
  uint16_t local[256], out_local[512];
  uint16_t *in = units_of(s, local, 256);
  int32_t room = (int32_t)s->length * 3 + 16;
  uint16_t *out = room <= 512 ? out_local : malloc((size_t)room * sizeof(uint16_t));
  int error = 0;
  int32_t n = (upper ? icu.upper : icu.lower)(out, room, in, (int32_t)s->length, "", &error);
  value r = error > 0 ? v : str_from_units(rt, out, (size_t)n);
  if (in != local) free(in);
  if (out != out_local) free(out);
  return r;
}

// form: 0 NFC, 1 NFD, 2 NFKC, 3 NFKD. V_EMPTY when ICU is missing.
value unicode_normalize(runtime *rt, value v, int form) {
  const string *s = as_string(v);
  bool ascii = true;
  for (uint32_t i = 0; i < s->length && ascii; i++) ascii = str_at(s, i) < 128;
  if (ascii) return v;
  if (!load() || !icu.normalize) return V_EMPTY;
  norm_instance_fn get = form == 0 ? icu.nfc : form == 1 ? icu.nfd : form == 2 ? icu.nfkc : icu.nfkd;
  int error = 0;
  const void *n = get ? get(&error) : NULL;
  if (!n || error > 0) return V_EMPTY;
  uint16_t local[256];
  uint16_t *in = units_of(s, local, 256);
  int32_t room = (int32_t)s->length * 4 + 16;
  uint16_t *out = malloc((size_t)room * sizeof(uint16_t));
  int32_t length = icu.normalize(n, in, (int32_t)s->length, out, room, &error);
  value r = error > 0 ? V_EMPTY : str_from_units(rt, out, (size_t)length);
  if (in != local) free(in);
  free(out);
  return r;
}

int unicode_compare(const string *a, const string *b) {
  if (load() && icu.collator_open && icu.collate) {
    if (!icu.collator) {
      int error = 0;
      icu.collator = icu.collator_open("", &error);
      if (error > 0) icu.collator = NULL;
    }
    if (icu.collator) {
      uint16_t la[256], lb[256];
      uint16_t *x = units_of(a, la, 256), *y = units_of(b, lb, 256);
      int r = icu.collate(icu.collator, x, (int32_t)a->length, y, (int32_t)b->length);
      if (x != la) free(x);
      if (y != lb) free(y);
      return r;
    }
  }
  int r = str_compare(a, b);
  return r < 0 ? -1 : r > 0;
}

// A binary property by ICU's UProperty number; -1 when unknown here.
int unicode_has_property(uint32_t cp, int property) {
  if (!load() || !icu.has_binary_property) return -1;
  return icu.has_binary_property((int32_t)cp, property) != 0;
}

int unicode_general_category(uint32_t cp) {
  if (!load() || !icu.char_type) return -1;
  return icu.char_type((int32_t)cp);
}

int unicode_int_property(uint32_t cp, int property) {
  if (!load() || !icu.int_property) return -1;
  return icu.int_property((int32_t)cp, property);
}

bool unicode_is_space(uint32_t c) {
  switch (c) {
  case 9: case 10: case 11: case 12: case 13: case 32: case 0xA0: case 0x1680: case 0x2028: case 0x2029:
  case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
    return true;
  }
  return c >= 0x2000 && c <= 0x200A;
}

// One code point's simple mapping: 0 upper, 1 lower, 2 the simple case fold. Latin-1 without ICU.
uint32_t unicode_simple_case(uint32_t cp, int kind) {
  if (load()) {
    if (kind == 0 && icu.to_upper) return (uint32_t)icu.to_upper((int32_t)cp);
    if (kind == 1 && icu.to_lower) return (uint32_t)icu.to_lower((int32_t)cp);
    if (kind == 2 && icu.fold) return (uint32_t)icu.fold((int32_t)cp, 0);
  }
  if (kind == 0) {
    if ((cp >= 'a' && cp <= 'z') || (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7)) return cp - 32;
    if (cp == 0xB5) return 0x39C;
    if (cp == 0xFF) return 0x178;
    return cp;
  }
  if ((cp >= 'A' && cp <= 'Z') || (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7)) return cp + 32;
  return cp;
}

// ICU's names for properties and their values: -1 when unknown or without ICU.
int unicode_property_enum(const char *name) {
  if (!load() || !icu.property_enum) return -1;
  return icu.property_enum(name);
}

int unicode_property_value_enum(int property, const char *name) {
  if (!load() || !icu.property_value_enum) return -1;
  return icu.property_value_enum(property, name);
}

int unicode_has_script(uint32_t cp, int script) {
  if (!load() || !icu.has_script) return -1;
  return icu.has_script((int32_t)cp, script) != 0;
}

// The offset of a named time zone from UTC at a time, in milliseconds; false when the zone or ICU is unknown.
bool unicode_zone_offset(const char *zone, double t, double *offset) {
  if (!load() || !icu.cal_open || !icu.cal_get) return false;
  uint16_t id[64];
  int32_t n = 0;
  for (; zone[n] && n < 63; n++) id[n] = (uint8_t)zone[n];
  int status = 0;
  void *cal = icu.cal_open(id, n, "en_US", 1 /* UCAL_GREGORIAN */, &status);
  if (status > 0 || !cal) return false;
  icu.cal_set_millis(cal, t, &status);
  int32_t zone_offset = icu.cal_get(cal, 15 /* UCAL_ZONE_OFFSET */, &status);
  int32_t dst = icu.cal_get(cal, 16 /* UCAL_DST_OFFSET */, &status);
  icu.cal_close(cal);
  if (status > 0) return false;
  *offset = (double)zone_offset + dst;
  return true;
}
