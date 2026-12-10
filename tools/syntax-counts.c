// Prints, for each file named, how many nodes of each kind its syntax tree has: "file<TAB>kind<TAB>count", or
// "file<TAB>error<TAB>line:column message". A file is read as a module, then as a classic script if that fails;
// a .cjs file is read as a script only. Used to check the parser against a reference parser.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../syntax.h"

static void count(const node *n, unsigned *counts) {
  if (!n) return;
  counts[n->kind]++;
  count(n->a, counts), count(n->b, counts), count(n->c, counts), count(n->d, counts);
  for (uint32_t i = 0; i < n->list.count; i++) count(n->list.items[i], counts);
  for (uint32_t i = 0; i < n->list2.count; i++) count(n->list2.items[i], counts);
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    FILE *f = fopen(argv[i], "rb");
    if (!f) { printf("%s\terror\tunreadable\n", argv[i]); continue; }
    fseek(f, 0, SEEK_END);
    long length = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *source = malloc((size_t)length + 1);
    size_t got = fread(source, 1, (size_t)length, f);
    fclose(f);
    source[got] = 0;
    size_t name = strlen(argv[i]);
    int script_only = name > 4 && !strcmp(argv[i] + name - 4, ".cjs");
    arena a = { 0 };
    parse_result r = { 0 };
    if (!script_only) r = parse_source(&a, source, got, 1);
    if (!r.program) {
      parse_result module = r;
      arena_free(&a);
      r = parse_source(&a, source, got, 0);
      if (!r.program && !script_only) r = module;
    }
    if (!r.program) {
      printf("%s\terror\t%u:%u %s\n", argv[i], r.line, r.column, r.message);
    } else {
      unsigned counts[N_COUNT] = { 0 };
      count(r.program, counts);
      for (int k = 0; k < N_COUNT; k++)
        if (counts[k]) printf("%s\t%s\t%u\n", argv[i], node_kind_names[k], counts[k]);
    }
    arena_free(&a);
    free(source);
  }
  return 0;
}
