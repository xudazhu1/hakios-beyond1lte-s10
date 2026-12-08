#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_module.h"

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s <bitcode>\n", argv[0]);
      return 1;
   }
   FILE *f = fopen(argv[1], "rb");
   if (!f) {
      perror(argv[1]);
      return 1;
   }
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   if (n <= 0) {
      fprintf(stderr, "empty\n");
      return 1;
   }
   void *buf = malloc((size_t) n);
   if (fread(buf, 1, (size_t) n, f) != (size_t) n) {
      fprintf(stderr, "short read\n");
      return 1;
   }
   fclose(f);

   const char *err = NULL;
   struct air_module *m = air_module_read(NULL, buf, (size_t) n, &err);
   if (!m) {
      fprintf(stderr, "read: %s\n", err ? err : "?");
      return 1;
   }
   air_module_print(m, stdout);
   return 0;
}
