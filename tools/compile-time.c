// How long the engine takes to turn source into something it can run, for each file named. Each figure is the
// best of 5 tries, in microseconds:
//   parse: the source to a syntax tree, as a module, or as a classic script if that fails (a .cjs file only as a
//          script).
//   compile: the source to bytecode with compile_script, parsing included. This covers classic scripts only:
//            a module's import and export are rewritten by the host's module linker before the engine compiles it.
//   jit: every function of the compiled script to machine code. This needs VEX_JIT=all, and it is 0 where
//        there is no JIT, on anything but arm64.
// It prints one line per file, "file<TAB>bytes<TAB>parse<TAB>compile<TAB>jit<TAB>functions<TAB>machine bytes", with
// "-" for a stage that does not apply, then the totals.
//   cc -std=c11 -O2 -o compile-time tools/compile-time.c *.c -lm [-framework CoreFoundation]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../syntax.h"
#include "../builtins.h"

static double now_us(void) {
  struct timespec t;
  timespec_get(&t, TIME_UTC);
  return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

// Compiles every function under c that the JIT takes; counts them and returns how many it compiled.
static unsigned jit_all(runtime *rt, code *c) {
  unsigned n = jit_ready(rt, c, false) ? 1 : 0;
  for (uint32_t i = 0; i < c->constant_count; i++)
    if (is_type(c->constants[i], C_CODE)) n += jit_all(rt, (code *)as_cell(c->constants[i]));
  return n;
}

int main(int argc, char **argv) {
  enum { TRIES = 5 };
  runtime *rt = runtime_new();
  double total_parse = 0, total_compile = 0, total_jit = 0;
  size_t total_bytes = 0, compiled_bytes = 0, parsed = 0, compiled = 0, functions = 0;
  for (int i = 1; i < argc; i++) {
    FILE *f = fopen(argv[i], "rb");
    if (!f) { fprintf(stderr, "%s: unreadable\n", argv[i]); continue; }
    fseek(f, 0, SEEK_END);
    long length = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *source = malloc((size_t)length + 1);
    size_t got = fread(source, 1, (size_t)length, f);
    fclose(f);
    source[got] = 0;
    size_t name = strlen(argv[i]);
    int script_only = name > 4 && !strcmp(argv[i] + name - 4, ".cjs");

    double parse = -1;
    for (int t = 0; t < TRIES; t++) {
      arena a = { 0 };
      double t0 = now_us();
      parse_result r = { 0 };
      if (!script_only) r = parse_source(&a, source, got, 1);
      if (!r.program) { arena_free(&a); r = parse_source(&a, source, got, 0); }
      double t1 = now_us();
      int ok = r.program != NULL;
      arena_free(&a);
      if (!ok) { parse = -1; break; }
      if (parse < 0 || t1 - t0 < parse) parse = t1 - t0;
    }

    double compile = -1, jit = -1;
    unsigned fns = 0;
    value url = str_from_utf8(rt, argv[i], name);
    for (int t = 0; t < TRIES && parse >= 0; t++) {
      double t0 = now_us();
      value c = compile_script(rt, source, got, url, 1, false);
      double t1 = now_us();
      if (c == V_EXCEPTION) { take_exception(rt); compile = -1; break; }
      if (compile < 0 || t1 - t0 < compile) compile = t1 - t0;
      double t2 = now_us();
      fns = jit_all(rt, (code *)as_cell(c));
      double t3 = now_us();
      if (jit < 0 || t3 - t2 < jit) jit = t3 - t2;
    }

    total_bytes += got;
    if (parse >= 0) parsed++, total_parse += parse;
    if (compile >= 0) compiled++, compiled_bytes += got, total_compile += compile, total_jit += jit, functions += fns;
    printf("%s\t%zu\t", argv[i], got);
    if (parse >= 0) printf("%.1f\t", parse); else printf("-\t");
    if (compile >= 0) printf("%.1f\t%.1f\t%u\n", compile, jit, fns); else printf("-\t-\t-\n");
    free(source);
  }
  printf("total\t%d files, %zu bytes\tparsed %zu in %.1f us\tcompiled %zu (%zu bytes) in %.1f us\tjit %zu functions in %.1f us\n",
         argc - 1, total_bytes, parsed, total_parse, compiled, compiled_bytes, total_compile, functions, total_jit);
  runtime_free(rt);
  return 0;
}
