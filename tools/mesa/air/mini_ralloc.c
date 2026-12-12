#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ralloc.h"

void *
ralloc_context(const void *parent)
{
   (void) parent;
   return NULL;
}

void *
ralloc_array_size(const void *ctx, size_t size, unsigned count)
{
   (void) ctx;
   return calloc(count ? count : 1, size);
}

void *
rzalloc_array_size(const void *ctx, size_t size, unsigned count)
{
   (void) ctx;
   return calloc(count ? count : 1, size);
}

void *
reralloc_array_size(const void *ctx, void *ptr, size_t size, unsigned count)
{
   (void) ctx;
   return realloc(ptr, size * (count ? count : 1));
}

void *
rerzalloc_array_size(const void *ctx, void *ptr, size_t size, unsigned count,
                     unsigned old_count)
{
   (void) ctx;
   void *out = realloc(ptr, size * (count ? count : 1));

   if (out && count > old_count)
      memset((char *) out + size * old_count, 0, size * (count - old_count));
   return out;
}

void *
ralloc_parent(const void *ptr)
{
   (void) ptr;
   return NULL;
}

void *
ralloc_size(const void *ctx, size_t size)
{
   (void) ctx;
   return malloc(size);
}

void *
rzalloc_size(const void *ctx, size_t size)
{
   (void) ctx;
   return calloc(1, size);
}

void
ralloc_free(void *ptr)
{
   free(ptr);
}

void
ralloc_steal(const void *new_ctx, void *ptr)
{
   (void) new_ctx;
   (void) ptr;
}

char *
ralloc_strdup(const void *ctx, const char *str)
{
   (void) ctx;
   return str ? strdup(str) : NULL;
}

char *
ralloc_strndup(const void *ctx, const char *str, size_t max)
{
   (void) ctx;
   return str ? strndup(str, max) : NULL;
}

bool
ralloc_strcat(char **dest, const char *src)
{
   size_t d = *dest ? strlen(*dest) : 0;
   size_t n = src ? strlen(src) : 0;
   char *out = realloc(*dest, d + n + 1);

   if (!out)
      return false;
   if (src)
      memcpy(out + d, src, n + 1);
   else
      out[d] = '\0';
   *dest = out;
   return true;
}

char *
ralloc_asprintf(const void *ctx, const char *fmt, ...)
{
   va_list ap;
   char *out;
   int n;

   (void) ctx;
   va_start(ap, fmt);
   n = vsnprintf(NULL, 0, fmt, ap);
   va_end(ap);
   if (n < 0)
      return NULL;
   out = malloc((size_t) n + 1);
   if (!out)
      return NULL;
   va_start(ap, fmt);
   vsnprintf(out, (size_t) n + 1, fmt, ap);
   va_end(ap);
   return out;
}

bool
ralloc_asprintf_append(char **prev, const char *fmt, ...)
{
   va_list ap;
   char *add;
   char *out;
   int n;

   va_start(ap, fmt);
   n = vsnprintf(NULL, 0, fmt, ap);
   va_end(ap);
   if (n < 0)
      return false;
   add = malloc((size_t) n + 1);
   if (!add)
      return false;
   va_start(ap, fmt);
   vsnprintf(add, (size_t) n + 1, fmt, ap);
   va_end(ap);
   if (!ralloc_strcat(prev, add)) {
      free(add);
      return false;
   }
   free(add);
   return true;
}

void
ralloc_check_leaks(const void *ctx)
{
   (void) ctx;
}
