// Intl, as far as the corpus asks: en-US NumberFormat, DateTimeFormat with a time zone, and Collator.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "builtins.h"
#include "unicode.h"

extern value number_locale_string(runtime *rt, double x, int min_fraction, int max_fraction, bool grouping);
extern void date_fields_at(double t, double offset_ms, int *year, int *month, int *day, int *weekday, int *hours, int *minutes, int *seconds);
extern const char *date_month_name(int month, bool long_form);
extern const char *date_day_name(int day, bool long_form);
extern double date_local_offset(double t);

// Options are read into a plain record kept as the format object's own internal values.
typedef struct {
  object o;
  int kind;  // 0 NumberFormat, 1 DateTimeFormat, 2 Collator
  // NumberFormat
  int min_fraction, max_fraction, min_integer;
  bool grouping;
  int style;  // 0 decimal, 1 percent, 2 currency, 3 unit
  value currency, unit;
  // DateTimeFormat
  int year, month, day, weekday, hour, minute, second, era;  // 0 absent; 1 numeric; 2 2-digit; 3 short; 4 long; 5 narrow
  int hour12;  // -1 default
  value time_zone;  // a string, or undefined for the local zone
  int time_zone_name;  // 0 none, 1 short, 2 long
  int date_style, time_style;  // 0 none, 1 full, 2 long, 3 medium, 4 short
  value bound;
} format_object;

static void trace_format(runtime *rt, object *o) {
  format_object *f = (format_object *)o;
  gc_mark_value(rt, f->currency), gc_mark_value(rt, f->unit), gc_mark_value(rt, f->time_zone), gc_mark_value(rt, f->bound);
}

static bool option_string(runtime *rt, value options, const char *name, value *out) {
  *out = V_UNDEFINED;
  if (!is_object(options)) return true;
  value v = obj_get(rt, options, name_key(rt, name));
  if (v == V_EXCEPTION) return false;
  if (v != V_UNDEFINED && (v = to_string(rt, v)) == V_EXCEPTION) return false;
  *out = v;
  return true;
}

static bool option_is(value v, const char *text) {
  if (!is_string(v)) return false;
  string *s = as_string(v);
  size_t n = strlen(text);
  if (s->length != n) return false;
  for (size_t i = 0; i < n; i++) if (str_at(s, (uint32_t)i) != (uint8_t)text[i]) return false;
  return true;
}

static bool option_number(runtime *rt, value options, const char *name, int lo, int hi, int fallback, int *out) {
  *out = fallback;
  if (!is_object(options)) return true;
  value v = obj_get(rt, options, name_key(rt, name));
  if (v == V_EXCEPTION) return false;
  if (v == V_UNDEFINED) return true;
  double d;
  if (!to_number(rt, v, &d)) return false;
  if (d != d || d < lo || d > hi) { throw_error(rt, E_RANGE, "%s value is out of range.", name); return false; }
  *out = (int)floor(d);
  return true;
}

static int style_of(value v) {
  if (option_is(v, "numeric")) return 1;
  if (option_is(v, "2-digit")) return 2;
  if (option_is(v, "short")) return 3;
  if (option_is(v, "long")) return 4;
  if (option_is(v, "narrow")) return 5;
  return 0;
}

static int date_style_of(value v) {
  if (option_is(v, "full")) return 1;
  if (option_is(v, "long")) return 2;
  if (option_is(v, "medium")) return 3;
  if (option_is(v, "short")) return 4;
  return 0;
}

static format_object *make_format(runtime *rt, value new_target, int kind, const char *name) {
  value proto_v = obj_get(rt, cell_value(rt->global), name_key(rt, "Intl"));
  if (proto_v == V_EXCEPTION) return NULL;
  value ctor = obj_get(rt, proto_v, name_key(rt, name));
  if (ctor == V_EXCEPTION) return NULL;
  value proto = obj_get(rt, new_target == V_UNDEFINED ? ctor : new_target, ATOM(rt, prototype));
  if (proto == V_EXCEPTION) return NULL;
  format_object *f = (format_object *)obj_alloc(rt, CL_INTL, is_object(proto) ? as_object(proto) : intrinsic(rt, I_ObjectPrototype), sizeof(format_object));
  f->kind = kind, f->currency = f->unit = f->time_zone = f->bound = V_UNDEFINED, f->hour12 = -1;
  return f;
}

static format_object *this_format(runtime *rt, value v, int kind, const char *method) {
  if (has_class(v, CL_INTL) && ((format_object *)as_object(v))->kind == kind) return (format_object *)as_object(v);
  throw_error(rt, E_TYPE, "%s called on an incompatible receiver", method);
  return NULL;
}

// ---- NumberFormat.
NATIVE(number_format_ctor) {
  format_object *f = make_format(rt, new_target, 0, "NumberFormat");
  if (!f) return V_EXCEPTION;
  value options = ARG(1), style, currency, grouping;
  if (!option_string(rt, options, "style", &style) || !option_string(rt, options, "currency", &currency)) return V_EXCEPTION;
  f->style = option_is(style, "percent") ? 1 : option_is(style, "currency") ? 2 : option_is(style, "unit") ? 3 : 0;
  if (f->style == 2 && currency == V_UNDEFINED) return throw_error(rt, E_TYPE, "Currency code is required with currency style.");
  f->currency = currency;
  int default_min = f->style == 2 ? 2 : 0, default_max = f->style == 2 ? 2 : f->style == 1 ? 0 : 3;
  if (!option_number(rt, options, "minimumIntegerDigits", 1, 21, 1, &f->min_integer)) return V_EXCEPTION;
  if (!option_number(rt, options, "minimumFractionDigits", 0, 100, -1, &f->min_fraction)) return V_EXCEPTION;
  if (!option_number(rt, options, "maximumFractionDigits", 0, 100, -1, &f->max_fraction)) return V_EXCEPTION;
  if (f->min_fraction < 0) f->min_fraction = f->max_fraction >= 0 && f->max_fraction < default_min ? f->max_fraction : default_min;
  if (f->max_fraction < 0) f->max_fraction = f->min_fraction > default_max ? f->min_fraction : default_max;
  if (f->min_fraction > f->max_fraction) return throw_error(rt, E_RANGE, "maximumFractionDigits is out of range.");
  if (!is_object(options)) grouping = V_UNDEFINED;
  else if ((grouping = obj_get(rt, options, name_key(rt, "useGrouping"))) == V_EXCEPTION) return V_EXCEPTION;
  f->grouping = grouping == V_UNDEFINED || (to_boolean(grouping) && !option_is(grouping, "false"));
  return cell_value(f);
}

static value format_number(runtime *rt, format_object *f, value v) {
  double x;
  value n = to_numeric(rt, v);
  if (n == V_EXCEPTION) return n;
  if (is_bigint(n)) x = bigint_to_double(n);
  else x = as_double(n);
  if (f->style == 1) x *= 100;
  value body = number_locale_string(rt, x, f->min_fraction, f->max_fraction, f->grouping);
  if (f->min_integer > 1 && isfinite(x)) {
    string *s = as_string(body);
    uint32_t start = s->length && str_at(s, 0) == '-' ? 1 : 0, digits = 0;
    for (uint32_t i = start; i < s->length && str_at(s, i) != '.'; i++) if (str_at(s, i) != ',') digits++;
    if ((int)digits < f->min_integer) {
      builder b;
      sb_init(&b);
      if (start) sb_char(&b, '-');
      for (int i = (int)digits; i < f->min_integer; i++) sb_char(&b, '0');
      sb_slice(&b, s, start, s->length);
      body = sb_finish(rt, &b);
    }
  }
  if (f->style == 1) return str_concat(rt, body, str_from_ascii(rt, "%"));
  if (f->style == 2) {
    builder b;
    sb_init(&b);
    string *s = as_string(body);
    bool negative = s->length && str_at(s, 0) == '-';
    if (negative) sb_char(&b, '-');
    if (option_is(f->currency, "USD")) sb_char(&b, '$');
    else if (option_is(f->currency, "EUR")) sb_char(&b, 0x20AC);
    else if (option_is(f->currency, "GBP")) sb_char(&b, 0xA3);
    else if (option_is(f->currency, "JPY")) sb_char(&b, 0xA5);
    else { sb_string(&b, as_string(f->currency)); sb_char(&b, 0xA0); }
    sb_slice(&b, s, negative ? 1 : 0, s->length);
    return sb_finish(rt, &b);
  }
  return body;
}

NATIVE(number_format_format_bound) {
  format_object *f = (format_object *)as_object(DATA(0));
  return format_number(rt, f, ARG(0));
}

NATIVE(number_format_format) {
  format_object *f = this_format(rt, this_value, 0, "Intl.NumberFormat.prototype.format");
  if (!f) return V_EXCEPTION;
  if (f->bound == V_UNDEFINED) {
    f->bound = native_new(rt, number_format_format_bound, "", 1, 0);
    ((native *)as_object(f->bound))->data[0] = this_value;
  }
  return f->bound;
}

NATIVE(number_format_resolved) {
  format_object *f = this_format(rt, this_value, 0, "Intl.NumberFormat.prototype.resolvedOptions");
  if (!f) return V_EXCEPTION;
  value o = obj_new(rt);
  obj_define(rt, as_object(o), name_key(rt, "locale"), str_from_ascii(rt, "en-US"), P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "numberingSystem"), str_from_ascii(rt, "latn"), P_DEFAULT);
  static const char *const styles[] = { "decimal", "percent", "currency", "unit" };
  obj_define(rt, as_object(o), name_key(rt, "style"), str_from_ascii(rt, styles[f->style]), P_DEFAULT);
  if (f->style == 2) obj_define(rt, as_object(o), name_key(rt, "currency"), f->currency, P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "minimumIntegerDigits"), make_int(f->min_integer), P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "minimumFractionDigits"), make_int(f->min_fraction), P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "maximumFractionDigits"), make_int(f->max_fraction), P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "useGrouping"), f->grouping ? str_from_ascii(rt, "auto") : V_FALSE, P_DEFAULT);
  return o;
}

// ---- DateTimeFormat.
NATIVE(date_format_ctor) {
  format_object *f = make_format(rt, new_target, 1, "DateTimeFormat");
  if (!f) return V_EXCEPTION;
  value options = ARG(1);
  static const char *const fields[] = { "year", "month", "day", "weekday", "hour", "minute", "second", "era" };
  int *slots[] = { &f->year, &f->month, &f->day, &f->weekday, &f->hour, &f->minute, &f->second, &f->era };
  bool any = false;
  for (int i = 0; i < 8; i++) {
    value v;
    if (!option_string(rt, options, fields[i], &v)) return V_EXCEPTION;
    *slots[i] = style_of(v);
    if (*slots[i]) any = true;
  }
  value zone, zone_name, h12, date_style, time_style, cycle;
  if (!option_string(rt, options, "timeZone", &zone) || !option_string(rt, options, "timeZoneName", &zone_name) ||
      !option_string(rt, options, "dateStyle", &date_style) || !option_string(rt, options, "timeStyle", &time_style) ||
      !option_string(rt, options, "hourCycle", &cycle))
    return V_EXCEPTION;
  if (is_object(options)) {
    if ((h12 = obj_get(rt, options, name_key(rt, "hour12"))) == V_EXCEPTION) return V_EXCEPTION;
    if (h12 != V_UNDEFINED) f->hour12 = to_boolean(h12);
  }
  if (f->hour12 < 0 && cycle != V_UNDEFINED) f->hour12 = option_is(cycle, "h12") || option_is(cycle, "h11");
  f->date_style = date_style_of(date_style), f->time_style = date_style_of(time_style);
  f->time_zone_name = option_is(zone_name, "long") ? 2 : zone_name != V_UNDEFINED ? 1 : 0;
  if (zone != V_UNDEFINED) {
    size_t len;
    char *z = str_to_utf8(as_string(zone), &len);
    double offset;
    bool ok = !strcmp(z, "UTC") || !strcmp(z, "Etc/UTC") || !strcmp(z, "GMT") || unicode_zone_offset(z, 0, &offset);
    free(z);
    if (!ok) return throw_error(rt, E_RANGE, "invalid time zone");
    f->time_zone = zone;
  }
  if (!any && !f->date_style && !f->time_style) f->year = f->month = f->day = 1;
  return cell_value(f);
}

static double zone_offset(format_object *f, double t) {
  if (f->time_zone == V_UNDEFINED) return date_local_offset(t);
  size_t len;
  char *z = str_to_utf8(as_string(f->time_zone), &len);
  double offset = 0;
  if (strcmp(z, "UTC") && strcmp(z, "Etc/UTC") && strcmp(z, "GMT")) unicode_zone_offset(z, t, &offset);
  free(z);
  return offset;
}

typedef struct { const char *type; char text[48]; } part;

static int date_parts(runtime *rt, format_object *f, double t, part *parts) {
  int n = 0;
  double offset = zone_offset(f, t);
  int year, month, day, weekday, hours, minutes, seconds;
  date_fields_at(t, offset, &year, &month, &day, &weekday, &hours, &minutes, &seconds);
  int y = f->year, mo = f->month, d = f->day, wd = f->weekday, h = f->hour, mi = f->minute, s = f->second;
  if (f->date_style) {
    switch (f->date_style) {
    case 1: wd = 4, mo = 4, d = 1, y = 1; break;
    case 2: mo = 4, d = 1, y = 1; break;
    case 3: mo = 3, d = 1, y = 1; break;
    default: mo = 1, d = 1, y = 2; break;
    }
  }
  if (f->time_style) { h = 1, mi = 2; if (f->time_style <= 3) s = 2; }
#define PART(kind, ...) do { parts[n].type = kind; snprintf(parts[n].text, sizeof parts[n].text, __VA_ARGS__); n++; } while (0)
  bool textual_month = mo >= 3;
  if (wd) {
    PART("weekday", "%s", date_day_name(weekday, wd == 4));
    if (mo || d || y) PART("literal", ", ");
  }
  if (textual_month) {
    PART("month", "%s", date_month_name(month, mo == 4));
    if (d) { PART("literal", " "); PART("day", d == 2 ? "%02d" : "%d", day); }
    if (y) { PART("literal", d ? ", " : " "); PART("year", y == 2 ? "%02d" : "%d", y == 2 ? year % 100 : year); }
  } else {
    bool first = true;
    if (mo) { PART("month", mo == 2 ? "%02d" : "%d", month + 1); first = false; }
    if (d) { if (!first) PART("literal", "/"); PART("day", d == 2 ? "%02d" : "%d", day); first = false; }
    if (y) { if (!first) PART("literal", "/"); PART("year", y == 2 ? "%02d" : "%d", y == 2 ? year % 100 : year); }
  }
  if (h || mi || s) {
    if (n) PART("literal", ", ");
    bool twelve = f->hour12 != 0;
    int shown = twelve ? (hours % 12 == 0 ? 12 : hours % 12) : hours;
    bool first = true;
    if (h) { PART("hour", (h == 2 || !twelve) ? "%02d" : "%d", shown); first = false; }
    if (mi) { if (!first) PART("literal", ":"); PART("minute", "%02d", minutes); first = false; }
    if (s) { if (!first) PART("literal", ":"); PART("second", "%02d", seconds); }
    if (h && twelve) { PART("literal", "\xE2\x80\xAF"); PART("dayPeriod", "%s", hours < 12 ? "AM" : "PM"); }
  }
  if (f->time_zone_name) {
    PART("literal", " ");
    int minutes_east = (int)(offset / 60000);
    if (f->time_zone == V_UNDEFINED || !minutes_east) {
      if (!minutes_east && (f->time_zone == V_UNDEFINED || option_is(f->time_zone, "UTC") || option_is(f->time_zone, "Etc/UTC"))) PART("timeZoneName", f->time_zone_name == 2 ? "Coordinated Universal Time" : "UTC");
      else if (!minutes_east) PART("timeZoneName", "GMT");
      else PART("timeZoneName", "GMT%c%d", minutes_east < 0 ? '-' : '+', abs(minutes_east) / 60);
    } else if (minutes_east % 60) {
      PART("timeZoneName", "GMT%c%d:%02d", minutes_east < 0 ? '-' : '+', abs(minutes_east) / 60, abs(minutes_east) % 60);
    } else {
      PART("timeZoneName", "GMT%c%d", minutes_east < 0 ? '-' : '+', abs(minutes_east) / 60);
    }
  }
#undef PART
  return n;
}

static bool time_of(runtime *rt, value v, double *t) {
  if (v == V_UNDEFINED) { *t = date_now(); return true; }
  if (has_class(v, CL_DATE)) { *t = as_double(((wrapper *)as_object(v))->inner); }
  else if (!to_number(rt, v, t)) return false;
  if (!isfinite(*t)) { throw_error(rt, E_RANGE, "Invalid time value"); return false; }
  return true;
}

static value format_date(runtime *rt, format_object *f, value v) {
  double t;
  if (!time_of(rt, v, &t)) return V_EXCEPTION;
  part parts[32];
  int n = date_parts(rt, f, t, parts);
  builder b;
  sb_init(&b);
  for (int i = 0; i < n; i++) sb_string(&b, as_string(str_from_utf8(rt, parts[i].text, strlen(parts[i].text))));
  return sb_finish(rt, &b);
}

NATIVE(date_format_format_bound) { return format_date(rt, (format_object *)as_object(DATA(0)), ARG(0)); }

NATIVE(date_format_format) {
  format_object *f = this_format(rt, this_value, 1, "Intl.DateTimeFormat.prototype.format");
  if (!f) return V_EXCEPTION;
  if (f->bound == V_UNDEFINED) {
    f->bound = native_new(rt, date_format_format_bound, "", 1, 0);
    ((native *)as_object(f->bound))->data[0] = this_value;
  }
  return f->bound;
}

NATIVE(date_format_to_parts) {
  format_object *f = this_format(rt, this_value, 1, "Intl.DateTimeFormat.prototype.formatToParts");
  if (!f) return V_EXCEPTION;
  double t;
  if (!time_of(rt, ARG(0), &t)) return V_EXCEPTION;
  part parts[32];
  int n = date_parts(rt, f, t, parts);
  value list = array_new(rt, 0);
  for (int i = 0; i < n; i++) {
    value o = obj_new(rt);
    obj_define(rt, as_object(o), name_key(rt, "type"), str_from_ascii(rt, parts[i].type), P_DEFAULT);
    obj_define(rt, as_object(o), ATOM(rt, value), str_from_utf8(rt, parts[i].text, strlen(parts[i].text)), P_DEFAULT);
    array_push(rt, as_object(list), o);
  }
  return list;
}

NATIVE(date_format_resolved) {
  format_object *f = this_format(rt, this_value, 1, "Intl.DateTimeFormat.prototype.resolvedOptions");
  if (!f) return V_EXCEPTION;
  value o = obj_new(rt);
  obj_define(rt, as_object(o), name_key(rt, "locale"), str_from_ascii(rt, "en-US"), P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "calendar"), str_from_ascii(rt, "gregory"), P_DEFAULT);
  obj_define(rt, as_object(o), name_key(rt, "numberingSystem"), str_from_ascii(rt, "latn"), P_DEFAULT);
  value zone = f->time_zone;
  if (zone == V_UNDEFINED) {
    const char *tz = getenv("TZ");
    zone = str_from_ascii(rt, tz && *tz ? (tz[0] == ':' ? tz + 1 : tz) : "UTC");
#ifdef __APPLE__
    if (!(tz && *tz)) {
      char path[256];
      ssize_t len = 0;
      extern ssize_t readlink(const char *, char *, size_t);
      len = readlink("/etc/localtime", path, sizeof path - 1);
      if (len > 0) {
        path[len] = 0;
        const char *z = strstr(path, "zoneinfo/");
        if (z) zone = str_from_ascii(rt, z + 9);
      }
    }
#endif
  }
  obj_define(rt, as_object(o), name_key(rt, "timeZone"), zone, P_DEFAULT);
  return o;
}

// ---- Collator.
NATIVE(collator_ctor) {
  format_object *f = make_format(rt, new_target, 2, "Collator");
  if (!f) return V_EXCEPTION;
  return cell_value(f);
}

NATIVE(collator_compare_bound) {
  value a = to_string(rt, ARG(0));
  if (a == V_EXCEPTION) return a;
  value b = to_string(rt, ARG(1));
  if (b == V_EXCEPTION) return b;
  return make_int(unicode_compare(as_string(a), as_string(b)));
}

NATIVE(collator_compare) {
  format_object *f = this_format(rt, this_value, 2, "Intl.Collator.prototype.compare");
  if (!f) return V_EXCEPTION;
  if (f->bound == V_UNDEFINED) f->bound = native_new(rt, collator_compare_bound, "", 2, 0);
  return f->bound;
}

NATIVE(supported_locales) { return array_from(rt, (value[]){ str_from_ascii(rt, "en-US") }, 1); }
NATIVE(get_canonical_locales) { return array_from(rt, (value[]){ str_from_ascii(rt, "en-US") }, 1); }

static value define_format(runtime *rt, object *intl, const char *name, native_fn ctor, int length) {
  value c = native_new_ctor(rt, ctor, name, length, 0, NULL);
  value proto = obj_new(rt);
  obj_define(rt, as_object(c), ATOM(rt, prototype), proto, 0);
  obj_define(rt, as_object(proto), ATOM(rt, constructor), c, P_WRITABLE | P_CONFIGURABLE);
  char tag[48];
  snprintf(tag, sizeof tag, "Intl.%s", name);
  define_tag(rt, as_object(proto), tag);
  define_native(rt, as_object(c), "supportedLocalesOf", supported_locales, 1, 0);
  obj_define(rt, intl, name_key(rt, name), c, P_WRITABLE | P_CONFIGURABLE);
  return proto;
}

void init_intl(runtime *rt) {
  class_trace[CL_INTL] = trace_format;
  value intl = obj_new(rt);
  object *i = as_object(intl);
  define_value(rt, rt->global, "Intl", intl);
  define_tag(rt, i, "Intl");
  define_native(rt, i, "getCanonicalLocales", get_canonical_locales, 1, 0);
  value nf = define_format(rt, i, "NumberFormat", number_format_ctor, 0);
  define_getter(rt, as_object(nf), name_key(rt, "format"), number_format_format, 0);
  define_native(rt, as_object(nf), "resolvedOptions", number_format_resolved, 0, 0);
  value df = define_format(rt, i, "DateTimeFormat", date_format_ctor, 0);
  define_getter(rt, as_object(df), name_key(rt, "format"), date_format_format, 0);
  define_native(rt, as_object(df), "formatToParts", date_format_to_parts, 1, 0);
  define_native(rt, as_object(df), "resolvedOptions", date_format_resolved, 0, 0);
  value co = define_format(rt, i, "Collator", collator_ctor, 0);
  define_getter(rt, as_object(co), name_key(rt, "compare"), collator_compare, 0);
}
