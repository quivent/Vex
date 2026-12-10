// Unicode services from the operating system's ICU, loaded when first needed (unicode.c).
#ifndef VEX_UNICODE_H
#define VEX_UNICODE_H

#include "engine.h"

value unicode_case(runtime *rt, value s, bool upper);
value unicode_normalize(runtime *rt, value s, int form);  // 0 NFC, 1 NFD, 2 NFKC, 3 NFKD; V_EMPTY without ICU
int unicode_compare(const string *a, const string *b);    // the root locale's collation
int unicode_has_property(uint32_t cp, int property);      // ICU UProperty; -1 when unavailable
int unicode_general_category(uint32_t cp);                // ICU UCharCategory; -1 when unavailable
int unicode_int_property(uint32_t cp, int property);
bool unicode_is_space(uint32_t c);
uint32_t unicode_simple_case(uint32_t cp, int kind);  // 0 upper, 1 lower, 2 simple fold
int unicode_property_enum(const char *name);              // u_getPropertyEnum
int unicode_property_value_enum(int property, const char *name);  // u_getPropertyValueEnum
int unicode_has_script(uint32_t cp, int script);          // uscript_hasScript
bool unicode_zone_offset(const char *zone, double t, double *offset);  // ms east of UTC                        // WhiteSpace or LineTerminator

#endif
