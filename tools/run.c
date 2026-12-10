// Runs each file named as a classic script on the engine, then its jobs; print(...) and console.log(...) write a
// line to standard output. An uncaught exception prints its stack and exits 1. Used to prove the engine by running
// programs.
//   cc -std=c11 -O2 -o vex tools/run.c *.c -lm
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../builtins.h"

static value print(runtime *rt, value this_value, int argc, value *argv, value fn, value new_target) {
  for (int i = 0; i < argc; i++) {
    value s = to_string(rt, argv[i]);
    if (s == V_EXCEPTION) return s;
    size_t len;
    char *t = str_to_utf8(as_string(s), &len);
    if (i) fputc(' ', stdout);
    fwrite(t, 1, len, stdout);
    free(t);
  }
  fputc('\n', stdout);
  return V_UNDEFINED;
}

static void report(runtime *rt) {
  value e = take_exception(rt);
  value text = V_UNDEFINED;
  if (is_object(e)) {
    value stack = obj_get(rt, e, name_key(rt, "stack"));
    if (stack == V_EXCEPTION) take_exception(rt);
    value s = to_string(rt, e);
    if (s == V_EXCEPTION) take_exception(rt), s = str_from_ascii(rt, "(an exception)");
    text = s;
    size_t len;
    char *t = str_to_utf8(as_string(s), &len);
    fprintf(stderr, "uncaught %s\n", t);
    free(t);
    if (is_string(stack)) {
      t = str_to_utf8(as_string(stack), &len);
      fprintf(stderr, "%s\n", t);
      free(t);
    }
    return;
  }
  text = to_string(rt, e);
  if (text == V_EXCEPTION) { take_exception(rt); fprintf(stderr, "uncaught (an exception)\n"); return; }
  size_t len;
  char *t = str_to_utf8(as_string(text), &len);
  fprintf(stderr, "uncaught %s\n", t);
  free(t);
}

int main(int argc, char **argv) {
  runtime *rt = runtime_new();
  define_native(rt, rt->global, "print", print, 1, 0);
  value console = obj_new(rt);
  define_value(rt, rt->global, "console", console);
  define_native(rt, as_object(console), "log", print, 1, 0);
  define_native(rt, as_object(console), "error", print, 1, 0);
  int status = 0;
  for (int i = 1; i < argc && !status; i++) {
    FILE *f = fopen(argv[i], "rb");
    if (!f) { fprintf(stderr, "%s: unreadable\n", argv[i]); status = 2; break; }
    fseek(f, 0, SEEK_END);
    long length = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *source = malloc((size_t)length + 1);
    size_t got = fread(source, 1, (size_t)length, f);
    fclose(f);
    source[got] = 0;
    value code = compile_script(rt, source, got, str_from_utf8(rt, argv[i], strlen(argv[i])), 1, false);
    free(source);
    if (code == V_EXCEPTION) { report(rt); status = 1; break; }
    value r = run_script(rt, code, cell_value(rt->global));
    if (r == V_EXCEPTION) { report(rt); status = 1; break; }
    if (run_jobs(rt) == V_EXCEPTION) { report(rt); status = 1; break; }
  }
  fflush(stdout);
  runtime_free(rt);
  return status;
}
