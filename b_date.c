// Date: time values in milliseconds since 1970 UTC, the local time zone from the C library.
#define _DEFAULT_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#endif
#include "builtins.h"

#define MS_PER_DAY 86400000.0

double date_now(void) {
#ifdef _WIN32
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  uint64_t t = (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;  // 100 ns since 1601
  return (double)(t / 10000) - 11644473600000.0;
#else
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (double)tv.tv_sec * 1000 + (double)(tv.tv_usec / 1000);
#endif
}

value date_now_value(void) { return make_number(date_now()); }

// ---- The calendar arithmetic of the standard.
static double day_of(double t) { return floor(t / MS_PER_DAY); }
static double time_within_day(double t) { double r = fmod(t, MS_PER_DAY); return r < 0 ? r + MS_PER_DAY : r; }
static double days_from_year(double y) { return 365 * (y - 1970) + floor((y - 1969) / 4) - floor((y - 1901) / 100) + floor((y - 1601) / 400); }
static bool leap(double y) { return fmod(y, 4) == 0 && (fmod(y, 100) != 0 || fmod(y, 400) == 0); }

static double year_from_time(double t) {
  double y = floor(day_of(t) / 365.2425) + 1970;
  while (days_from_year(y) * MS_PER_DAY > t) y--;
  while (days_from_year(y + 1) * MS_PER_DAY <= t) y++;
  return y;
}

static const int month_start[2][13] = { { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365 },
                                        { 0, 31, 60, 91, 121, 152, 182, 213, 244, 274, 305, 335, 366 } };

typedef struct { double year; int month, day, hours, minutes, seconds, ms, weekday; } fields;

static fields split(double t) {
  fields f;
  f.year = year_from_time(t);
  int within = (int)(day_of(t) - days_from_year(f.year));
  int l = leap(f.year);
  f.month = 0;
  while (f.month < 11 && within >= month_start[l][f.month + 1]) f.month++;
  f.day = within - month_start[l][f.month] + 1;
  double ms = time_within_day(t);
  f.hours = (int)(ms / 3600000), f.minutes = (int)fmod(ms / 60000, 60), f.seconds = (int)fmod(ms / 1000, 60), f.ms = (int)fmod(ms, 1000);
  double wd = fmod(day_of(t) + 4, 7);
  f.weekday = (int)(wd < 0 ? wd + 7 : wd);
  return f;
}

static double make_day(double year, double month, double date) {
  if (!isfinite(year) || !isfinite(month) || !isfinite(date)) return NAN;
  double y = year + floor(month / 12), m = fmod(month, 12);
  if (m < 0) m += 12;
  if (fabs(y) > 400000) return NAN;
  return days_from_year(y) + month_start[leap(y)][(int)m] + date - 1;
}

static double make_time(double h, double m, double s, double ms) {
  if (!isfinite(h) || !isfinite(m) || !isfinite(s) || !isfinite(ms)) return NAN;
  return trunc(h) * 3600000 + trunc(m) * 60000 + trunc(s) * 1000 + trunc(ms);
}

static double make_date(double day, double time) {
  if (!isfinite(day) || !isfinite(time)) return NAN;
  return day * MS_PER_DAY + time;
}

static double time_clip(double t) {
  if (!isfinite(t) || fabs(t) > 8.64e15) return NAN;
  return trunc(t) + 0;
}

// ---- The local time zone: the offset in milliseconds east of UTC at a UTC time.
static double local_offset(double utc) {
  if (!isfinite(utc)) return 0;
  // Years outside what time_t covers well are mapped into an equivalent year near 2000 with the same leap-ness
  // and weekday of the first of January, as JavaScriptCore does.
  double t = utc;
  double y = year_from_time(t);
  if (y < 1971 || y > 2037) {
    double equivalent = 2000 + fmod(fmod(y, 28) + 28, 28);
    if (leap(y) != leap(equivalent)) equivalent = leap(y) ? 2008 : 2001;
    t = utc - days_from_year(y) * MS_PER_DAY + days_from_year(equivalent) * MS_PER_DAY;
  }
  time_t s = (time_t)floor(t / 1000);
#ifdef _WIN32
  struct tm lt;
  if (localtime_s(&lt, &s)) return 0;
  struct tm gt;
  if (gmtime_s(&gt, &s)) return 0;
  gt.tm_isdst = lt.tm_isdst;
  time_t back = _mkgmtime(&lt);
  return ((double)back - (double)s) * 1000;
#else
  struct tm lt;
  if (!localtime_r(&s, &lt)) return 0;
  return (double)lt.tm_gmtoff * 1000;
#endif
}

static double local_time(double utc) { return utc + local_offset(utc); }

// From local time to UTC: try the offset at the guess, then correct once (gaps and overlaps resolve as the
// standard's "earlier" rule would for overlaps).
static double utc_from_local(double local) {
  if (!isfinite(local)) return NAN;
  double o1 = local_offset(local - local_offset(local));
  double guess = local - o1;
  double o2 = local_offset(guess);
  if (o2 != o1) {
    double alt = local - o2;
    if (local_offset(alt) == o2) return alt;
  }
  return guess;
}

static const char *zone_name(double utc, char *out, size_t size) {
  time_t s = (time_t)floor(utc / 1000);
  struct tm lt;
#ifdef _WIN32
  localtime_s(&lt, &s);
  TIME_ZONE_INFORMATION z;
  DWORD r = GetTimeZoneInformation(&z);
  const WCHAR *w = (r == TIME_ZONE_ID_DAYLIGHT) ? z.DaylightName : z.StandardName;
  WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)size, NULL, NULL);
#else
  localtime_r(&s, &lt);
  // The long name as JavaScriptCore prints it ("Pacific Standard Time"); the C library gives an abbreviation.
  strftime(out, size, "%Z", &lt);
  static const struct { const char *abbreviation, *name; } names[] = {
    { "PST", "Pacific Standard Time" }, { "PDT", "Pacific Daylight Time" }, { "MST", "Mountain Standard Time" },
    { "MDT", "Mountain Daylight Time" }, { "CST", "Central Standard Time" }, { "CDT", "Central Daylight Time" },
    { "EST", "Eastern Standard Time" }, { "EDT", "Eastern Daylight Time" }, { "UTC", "Coordinated Universal Time" },
    { "GMT", "Greenwich Mean Time" }, { "BST", "British Summer Time" }, { "CET", "Central European Standard Time" },
    { "CEST", "Central European Summer Time" }, { "AKST", "Alaska Standard Time" }, { "AKDT", "Alaska Daylight Time" },
    { "HST", "Hawaii-Aleutian Standard Time" }, { "JST", "Japan Standard Time" },
  };
  for (size_t i = 0; i < sizeof names / sizeof *names; i++)
    if (!strcmp(out, names[i].abbreviation)) { snprintf(out, size, "%s", names[i].name); break; }
#endif
  return out;
}

// ---- Parsing: the ISO format, then the forms JavaScriptCore's fallback reads.
static bool digits(const char **p, int n, int *out) {
  int v = 0;
  for (int i = 0; i < n; i++) {
    if ((*p)[i] < '0' || (*p)[i] > '9') return false;
    v = v * 10 + ((*p)[i] - '0');
  }
  *p += n;
  *out = v;
  return true;
}

static double parse_iso(const char *s) {
  const char *p = s;
  int sign = 1, year, month = 1, day = 1, h = 0, m = 0, sec = 0, ms = 0;
  if (*p == '+' || *p == '-') {
    sign = *p == '-' ? -1 : 1;
    p++;
    if (!digits(&p, 6, &year)) return NAN;
    if (sign < 0 && year == 0) return NAN;
  } else if (!digits(&p, 4, &year)) return NAN;
  bool date_only = true, has_zone = false;
  double offset = 0;
  if (*p == '-') {
    p++;
    if (!digits(&p, 2, &month)) return NAN;
    if (*p == '-') { p++; if (!digits(&p, 2, &day)) return NAN; }
  }
  if (*p == 'T' || *p == 't' || (*p == ' ' && p[1] >= '0' && p[1] <= '9')) {
    date_only = false;
    p++;
    if (!digits(&p, 2, &h) || *p++ != ':' || !digits(&p, 2, &m)) return NAN;
    if (*p == ':') {
      p++;
      if (!digits(&p, 2, &sec)) return NAN;
      if (*p == '.' || *p == ',') {
        p++;
        int n = 0, frac = 0;
        while (*p >= '0' && *p <= '9') { if (n < 3) frac = frac * 10 + (*p - '0'); n++; p++; }
        if (!n) return NAN;
        while (n < 3) frac *= 10, n++;
        ms = frac;
      }
    }
    if (*p == 'Z' || *p == 'z') { has_zone = true; p++; }
    else if (*p == '+' || *p == '-') {
      int zs = *p++ == '-' ? -1 : 1, zh, zm = 0;
      if (!digits(&p, 2, &zh)) return NAN;
      if (*p == ':') p++;
      if (*p) { if (!digits(&p, 2, &zm)) return NAN; }
      has_zone = true;
      offset = zs * (zh * 60 + zm) * 60000.0;
    }
  }
  if (*p) return NAN;
  if (month < 1 || month > 12 || day < 1 || day > 31 || h > 24 || m > 59 || sec > 59) return NAN;
  if (h == 24 && (m || sec || ms)) return NAN;
  int l = leap(sign * (double)year);
  if (day > month_start[l][month] - month_start[l][month - 1]) return NAN;
  double t = make_date(make_day(sign * (double)year, month - 1, day), make_time(h, m, sec, ms));
  if (date_only || has_zone) return t - offset;
  return utc_from_local(t);
}

static int month_index(const char *word) {
  static const char *const months[] = { "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec" };
  for (int i = 0; i < 12; i++) if (!strncmp(word, months[i], 3)) return i;
  return -1;
}

// "Tue Mar 01 2022 10:00:00 GMT+0100 (…)", "March 1, 2022", "1 March 2022 10:00 UTC", "2022/03/01 10:00:00",
// "03/01/2022", "Tue, 01 Mar 2022 10:00:00 GMT".
static double parse_fallback(const char *s) {
  int year = -1, month = -1, day = -1, h = 0, m = 0, sec = 0, ms = 0;
  bool has_zone = false, pm = false, am = false;
  double offset = 0;
  int numbers[3], count = 0;
  const char *p = s;
  while (*p) {
    char c = *p;
    if (c == '(') { while (*p && *p != ')') p++; if (*p) p++; continue; }
    if ((c | 32) >= 'a' && (c | 32) <= 'z') {
      char word[16];
      int n = 0;
      while (((*p | 32) >= 'a' && (*p | 32) <= 'z') || *p == '.') { if (n < 15) word[n++] = (char)(*p | 32); p++; }
      word[n] = 0;
      if (!strcmp(word, "am") || !strcmp(word, "a.m.")) am = true;
      else if (!strcmp(word, "pm") || !strcmp(word, "p.m.")) pm = true;
      else if (!strcmp(word, "gmt") || !strcmp(word, "utc") || !strcmp(word, "ut") || !strcmp(word, "z")) has_zone = true;
      else if (!strcmp(word, "est") || !strcmp(word, "edt") || !strcmp(word, "cst") || !strcmp(word, "cdt") ||
               !strcmp(word, "mst") || !strcmp(word, "mdt") || !strcmp(word, "pst") || !strcmp(word, "pdt")) {
        static const char *const zones[] = { "est", "edt", "cst", "cdt", "mst", "mdt", "pst", "pdt" };
        static const int hours[] = { -5, -4, -6, -5, -7, -6, -8, -7 };
        for (int i = 0; i < 8; i++) if (!strcmp(word, zones[i])) offset = hours[i] * 3600000.0;
        has_zone = true;
      } else if (n >= 3 && month_index(word) >= 0 && month < 0) month = month_index(word);
      else if (n >= 3 && (!strncmp(word, "mon", 3) || !strncmp(word, "tue", 3) || !strncmp(word, "wed", 3) ||
                          !strncmp(word, "thu", 3) || !strncmp(word, "fri", 3) || !strncmp(word, "sat", 3) || !strncmp(word, "sun", 3))) {}
      else if (n == 1 && word[0] == 't') {}
      else return NAN;
      continue;
    }
    if ((c == '+' || c == '-') && has_zone && p[1] >= '0' && p[1] <= '9') {
      int zs = c == '-' ? -1 : 1;
      p++;
      int v = 0, n = 0;
      while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0'), n++;
      if (*p == ':') { p++; int mm = 0; while (*p >= '0' && *p <= '9') mm = mm * 10 + (*p++ - '0'); v = v * 100 + mm; n = 4; }
      int zh = n <= 2 ? v : v / 100, zm = n <= 2 ? 0 : v % 100;
      offset = zs * (zh * 60 + zm) * 60000.0;
      continue;
    }
    if (c >= '0' && c <= '9') {
      int v = 0;
      const char *start = p;
      while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
      if (*p == ':') {  // a time
        h = v;
        p++;
        m = 0;
        while (*p >= '0' && *p <= '9') m = m * 10 + (*p++ - '0');
        if (*p == ':') {
          p++;
          sec = 0;
          while (*p >= '0' && *p <= '9') sec = sec * 10 + (*p++ - '0');
          if (*p == '.') {
            p++;
            int n = 0, frac = 0;
            while (*p >= '0' && *p <= '9') { if (n < 3) frac = frac * 10 + (*p - '0'); n++; p++; }
            while (n < 3) frac *= 10, n++;
            ms = frac;
          }
        }
        continue;
      }
      if ((*p == '/' || *p == '-') && count == 0 && p[1] >= '0' && p[1] <= '9') {
        // a numeric date: y/m/d when the first part has four digits, else m/d/y
        int a = v, b = 0, c3 = 0;
        char sep = *p++;
        while (*p >= '0' && *p <= '9') b = b * 10 + (*p++ - '0');
        if (*p == sep) { p++; while (*p >= '0' && *p <= '9') c3 = c3 * 10 + (*p++ - '0'); }
        else return NAN;
        if (p - start > 0 && (a > 31 || (start[0] && start[1] && start[2] && start[3] >= '0' && start[3] <= '9' && start + 4 <= p))) {
          year = a, month = b - 1, day = c3;
        } else {
          month = a - 1, day = b, year = c3;
        }
        continue;
      }
      if (count < 3) numbers[count++] = v;
      if (*p == ',' || *p == '-' || *p == '/') p++;
      continue;
    }
    p++;
  }
  for (int i = 0; i < count; i++) {
    int v = numbers[i];
    if (day < 0 && v >= 1 && v <= 31 && (month >= 0 || i == 0)) day = v;
    else if (year < 0) year = v;
    else if (day < 0) day = v;
    else return NAN;
  }
  if (year < 0 || month < 0 || day < 0) return NAN;
  if (year < 50 && count) year += 2000;
  else if (year < 100 && count) year += 1900;
  if (pm && h < 12) h += 12;
  if (am && h == 12) h = 0;
  double t = make_date(make_day(year, month, day), make_time(h, m, sec, ms));
  if (has_zone) return t - offset;
  return utc_from_local(t);
}

double date_parse_text(runtime *rt, value s) {
  size_t len;
  char *text = str_to_utf8(as_string(s), &len);
  char *start = text;
  while (*start == ' ') start++;
  double t = parse_iso(start);
  if (t != t) t = parse_fallback(start);
  free(text);
  return time_clip(t);
}

// ---- The Date object.
static bool this_time(runtime *rt, value v, double *t) {
  if (!has_class(v, CL_DATE)) { throw_error(rt, E_TYPE, "Type error"); return false; }
  *t = as_double(((wrapper *)as_object(v))->inner);
  return true;
}

static void set_time(value v, double t) { ((wrapper *)as_object(v))->inner = make_number(t); }

NATIVE(date_ctor) {
  double t;
  if (new_target == V_UNDEFINED) {
    // Date() is the string of now.
    t = date_now();
    value d = cell_value(obj_alloc(rt, CL_DATE, intrinsic(rt, I_DatePrototype), sizeof(wrapper)));
    set_time(d, t);
    return call_method(rt, d, ATOM(rt, toString), 0, NULL);
  }
  if (argc == 0) t = date_now();
  else if (argc == 1) {
    value v = argv[0];
    if (has_class(v, CL_DATE)) t = as_double(((wrapper *)as_object(v))->inner);
    else {
      v = to_primitive(rt, v, 0);
      if (v == V_EXCEPTION) return v;
      if (is_string(v)) t = date_parse_text(rt, v);
      else if (!to_number(rt, v, &t)) return V_EXCEPTION;
    }
    t = time_clip(t);
  } else {
    double f[7] = { 0, 0, 1, 0, 0, 0, 0 };
    for (int i = 0; i < 7 && i < argc; i++) if (!to_number(rt, argv[i], &f[i])) return V_EXCEPTION;
    if (f[0] == f[0]) { double y = trunc(f[0]); if (y >= 0 && y <= 99) f[0] = 1900 + y; }
    t = time_clip(utc_from_local(make_date(make_day(f[0], f[1], f[2]), make_time(f[3], f[4], f[5], f[6]))));
  }
  object *proto = proto_from_ctor(rt, new_target, I_DatePrototype);
  if (!proto) return V_EXCEPTION;
  value d = cell_value(obj_alloc(rt, CL_DATE, proto, sizeof(wrapper)));
  set_time(d, t);
  return d;
}

NATIVE(date_now_native) { return make_number(date_now()); }

NATIVE(date_parse) {
  value s = to_string(rt, ARG(0));
  if (s == V_EXCEPTION) return s;
  return make_number(date_parse_text(rt, s));
}

NATIVE(date_utc) {
  double f[7] = { NAN, 0, 1, 0, 0, 0, 0 };
  for (int i = 0; i < 7 && i < argc; i++) if (!to_number(rt, argv[i], &f[i])) return V_EXCEPTION;
  if (f[0] == f[0]) { double y = trunc(f[0]); if (y >= 0 && y <= 99) f[0] = 1900 + y; }
  return make_number(time_clip(make_date(make_day(f[0], f[1], f[2]), make_time(f[3], f[4], f[5], f[6]))));
}

enum { G_YEAR, G_MONTH, G_DATE, G_DAY, G_HOURS, G_MINUTES, G_SECONDS, G_MS, G_TIME, G_OFFSET, G_YEAR_OLD };
NATIVE(date_get) {  // magic: field | 16 for UTC
  double t;
  if (!this_time(rt, this_value, &t)) return V_EXCEPTION;
  int field = MAGIC & 15;
  if (field == G_TIME) return make_number(t);
  if (t != t) return make_double(NAN);
  if (field == G_OFFSET) return make_number((t - local_time(t)) / 60000);
  fields f = split(MAGIC & 16 ? t : local_time(t));
  switch (field) {
  case G_YEAR: return make_number(f.year);
  case G_YEAR_OLD: return make_number(f.year - 1900);
  case G_MONTH: return make_int(f.month);
  case G_DATE: return make_int(f.day);
  case G_DAY: return make_int(f.weekday);
  case G_HOURS: return make_int(f.hours);
  case G_MINUTES: return make_int(f.minutes);
  case G_SECONDS: return make_int(f.seconds);
  default: return make_int(f.ms);
  }
}

// Setters: magic is the first field it sets, | 16 for UTC; the arguments set that field and the ones after it.
enum { S_YEAR, S_MONTH, S_DATE, S_HOURS, S_MINUTES, S_SECONDS, S_MS, S_TIME, S_YEAR_OLD };
NATIVE(date_set) {
  double t;
  if (!this_time(rt, this_value, &t)) return V_EXCEPTION;
  int first = MAGIC & 15;
  bool utc = MAGIC & 16;
  if (first == S_TIME) {
    double v;
    if (!to_number(rt, ARG(0), &v)) return V_EXCEPTION;
    v = time_clip(v);
    set_time(this_value, v);
    return make_number(v);
  }
  static const int most[] = { 3, 2, 1, 4, 3, 2, 1 };
  int limit = first == S_YEAR_OLD ? 1 : most[first];
  double args[4];
  int n = argc < limit ? argc : limit;
  if (n == 0) n = 1;
  for (int i = 0; i < n; i++) if (!to_number(rt, ARG(i), &args[i])) return V_EXCEPTION;
  double base = t;
  if (t != t) {
    if (first != S_YEAR && first != S_YEAR_OLD) return make_double(NAN);
    base = 0;
  } else if (!utc) base = local_time(t);
  fields f = split(base);
  double v[7] = { f.year, f.month, f.day, f.hours, f.minutes, f.seconds, f.ms };
  if (first == S_YEAR_OLD) {
    double y = args[0];
    if (y != y) { set_time(this_value, NAN); return make_double(NAN); }
    y = trunc(y);
    v[0] = y >= 0 && y <= 99 ? 1900 + y : y;
  } else {
    for (int i = 0; i < n; i++) v[first + i] = args[i];
  }
  double r = make_date(make_day(v[0], v[1], v[2]), make_time(v[3], v[4], v[5], v[6]));
  if (!utc) r = utc_from_local(r);
  r = time_clip(r);
  set_time(this_value, r);
  return make_number(r);
}

static const char *const day_names[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const month_names[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static const char *const long_months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static const char *const long_days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };

static void year_text(char *out, size_t size, double y) {
  if (y < 0) snprintf(out, size, "-%06.0f", -y);
  else snprintf(out, size, "%04.0f", y);
}

enum { T_STRING, T_DATE, T_TIME, T_ISO, T_UTC, T_LOCALE, T_LOCALE_DATE, T_LOCALE_TIME };
NATIVE(date_text) {
  double t;
  if (!this_time(rt, this_value, &t)) return V_EXCEPTION;
  if (t != t) {
    if (MAGIC == T_ISO) return throw_error(rt, E_RANGE, "Invalid Date");
    return str_from_ascii(rt, "Invalid Date");
  }
  char out[160], year[16], zone[80];
  if (MAGIC == T_ISO) {
    fields f = split(t);
    if (f.year >= 0 && f.year <= 9999) snprintf(year, sizeof year, "%04.0f", f.year);
    else snprintf(year, sizeof year, "%c%06.0f", f.year < 0 ? '-' : '+', fabs(f.year));
    snprintf(out, sizeof out, "%s-%02d-%02dT%02d:%02d:%02d.%03dZ", year, f.month + 1, f.day, f.hours, f.minutes, f.seconds, f.ms);
    return str_from_ascii(rt, out);
  }
  if (MAGIC == T_UTC) {
    fields f = split(t);
    year_text(year, sizeof year, f.year);
    snprintf(out, sizeof out, "%s, %02d %s %s %02d:%02d:%02d GMT", day_names[f.weekday], f.day, month_names[f.month], year, f.hours, f.minutes, f.seconds);
    return str_from_ascii(rt, out);
  }
  double local = local_time(t);
  fields f = split(local);
  year_text(year, sizeof year, f.year);
  int offset = (int)((local - t) / 60000);
  char date[64], time_part[120];
  snprintf(date, sizeof date, "%s %s %02d %s", day_names[f.weekday], month_names[f.month], f.day, year);
  snprintf(time_part, sizeof time_part, "%02d:%02d:%02d GMT%c%02d%02d (%s)", f.hours, f.minutes, f.seconds,
           offset < 0 ? '-' : '+', abs(offset) / 60, abs(offset) % 60, zone_name(t, zone, sizeof zone));
  int hour12 = f.hours % 12 == 0 ? 12 : f.hours % 12;
  const char *meridiem = f.hours < 12 ? "AM" : "PM";
  switch (MAGIC) {
  case T_DATE: return str_from_ascii(rt, date);
  case T_TIME: return str_from_utf8(rt, time_part, strlen(time_part));
  case T_LOCALE:
    snprintf(out, sizeof out, "%d/%d/%.0f, %d:%02d:%02d\xE2\x80\xAF%s", f.month + 1, f.day, f.year, hour12, f.minutes, f.seconds, meridiem);
    return str_from_utf8(rt, out, strlen(out));
  case T_LOCALE_DATE:
    snprintf(out, sizeof out, "%d/%d/%.0f", f.month + 1, f.day, f.year);
    return str_from_ascii(rt, out);
  case T_LOCALE_TIME:
    snprintf(out, sizeof out, "%d:%02d:%02d\xE2\x80\xAF%s", hour12, f.minutes, f.seconds, meridiem);
    return str_from_utf8(rt, out, strlen(out));
  default:
    snprintf(out, sizeof out, "%s %s", date, time_part);
    return str_from_utf8(rt, out, strlen(out));
  }
}

// en-US parts for Intl.DateTimeFormat: the fields of a time in a zone given by its offset at that time.
void date_fields_at(double t, double offset_ms, int *year, int *month, int *day, int *weekday, int *hours, int *minutes, int *seconds) {
  fields f = split(t + offset_ms);
  *year = (int)f.year, *month = f.month, *day = f.day, *weekday = f.weekday;
  *hours = f.hours, *minutes = f.minutes, *seconds = f.seconds;
}
const char *date_month_name(int month, bool long_form) { return long_form ? long_months[month] : month_names[month]; }
const char *date_day_name(int day, bool long_form) { return long_form ? long_days[day] : day_names[day]; }
double date_local_offset(double t) { return local_offset(t); }

NATIVE(date_to_json) {
  value o = to_object(rt, this_value);
  if (o == V_EXCEPTION) return o;
  value p = to_primitive(rt, o, 1);
  if (p == V_EXCEPTION) return p;
  if (is_number(p) && !isfinite(as_double(p))) return V_NULL;
  return call_method(rt, o, name_key(rt, "toISOString"), 0, NULL);
}

NATIVE(date_value_of) {
  double t;
  if (!this_time(rt, this_value, &t)) return V_EXCEPTION;
  return make_number(t);
}

NATIVE(date_to_primitive) {
  if (!is_object(this_value)) return throw_error(rt, E_TYPE, "Date.prototype[Symbol.toPrimitive] called on a non-object");
  value hint = ARG(0);
  int which;
  if (is_string(hint) && (str_equal(as_string(hint), as_string(ATOM(rt, string))) || str_equal(as_string(hint), as_string(name_key(rt, "default"))))) which = 0;
  else if (is_string(hint) && str_equal(as_string(hint), as_string(ATOM(rt, number)))) which = 1;
  else return throw_error(rt, E_TYPE, "Invalid hint");
  static const char *const orders[2][2] = { { "toString", "valueOf" }, { "valueOf", "toString" } };
  for (int i = 0; i < 2; i++) {
    value m = obj_get(rt, this_value, name_key(rt, orders[which][i]));
    if (m == V_EXCEPTION) return m;
    if (is_callable(m)) {
      value r = call(rt, m, this_value, 0, NULL);
      if (r == V_EXCEPTION || !is_object(r)) return r;
    }
  }
  return throw_error(rt, E_TYPE, "Cannot convert object to primitive value");
}

void init_date(runtime *rt) {
#ifndef _WIN32
  tzset();
#else
  _tzset();
#endif
  value ctor = define_class(rt, "Date", date_ctor, 7, I_DatePrototype, 0);
  object *c = as_object(ctor), *p = intrinsic(rt, I_DatePrototype);
  define_native(rt, c, "now", date_now_native, 0, 0);
  define_native(rt, c, "parse", date_parse, 1, 0);
  define_native(rt, c, "UTC", date_utc, 7, 0);
  static const char *const getters[] = { "FullYear", "Month", "Date", "Day", "Hours", "Minutes", "Seconds", "Milliseconds" };
  for (int i = 0; i <= G_MS; i++) {
    char name[32];
    snprintf(name, sizeof name, "get%s", getters[i]);
    define_native(rt, p, name, date_get, 0, i);
    snprintf(name, sizeof name, "getUTC%s", getters[i]);
    define_native(rt, p, name, date_get, 0, i | 16);
  }
  define_native(rt, p, "getTime", date_get, 0, G_TIME);
  define_native(rt, p, "getTimezoneOffset", date_get, 0, G_OFFSET);
  define_native(rt, p, "getYear", date_get, 0, G_YEAR_OLD);
  static const char *const setters[] = { "FullYear", "Month", "Date", "Hours", "Minutes", "Seconds", "Milliseconds" };
  static const int lengths[] = { 3, 2, 1, 4, 3, 2, 1 };
  for (int i = 0; i <= S_MS; i++) {
    char name[32];
    snprintf(name, sizeof name, "set%s", setters[i]);
    define_native(rt, p, name, date_set, lengths[i], i);
    snprintf(name, sizeof name, "setUTC%s", setters[i]);
    define_native(rt, p, name, date_set, lengths[i], i | 16);
  }
  define_native(rt, p, "setTime", date_set, 1, S_TIME);
  define_native(rt, p, "setYear", date_set, 1, S_YEAR_OLD);
  define_native(rt, p, "toString", date_text, 0, T_STRING);
  define_native(rt, p, "toDateString", date_text, 0, T_DATE);
  define_native(rt, p, "toTimeString", date_text, 0, T_TIME);
  define_native(rt, p, "toISOString", date_text, 0, T_ISO);
  value utc = define_native(rt, p, "toUTCString", date_text, 0, T_UTC);
  obj_define(rt, p, name_key(rt, "toGMTString"), utc, P_WRITABLE | P_CONFIGURABLE);
  define_native(rt, p, "toLocaleString", date_text, 0, T_LOCALE);
  define_native(rt, p, "toLocaleDateString", date_text, 0, T_LOCALE_DATE);
  define_native(rt, p, "toLocaleTimeString", date_text, 0, T_LOCALE_TIME);
  define_native(rt, p, "toJSON", date_to_json, 1, 0);
  define_native(rt, p, "valueOf", date_value_of, 0, 0);
  value prim = native_new(rt, date_to_primitive, "[Symbol.toPrimitive]", 1, 0);
  obj_define(rt, p, rt->symbols[S_toPrimitive], prim, P_CONFIGURABLE);
}
