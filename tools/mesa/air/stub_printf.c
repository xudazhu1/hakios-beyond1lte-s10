#include <stdarg.h>
#include <stdio.h>
#include <stddef.h>

size_t
u_printf_length(const char *fmt, va_list untouched_args)
{
   va_list ap;
   int n;

   va_copy(ap, untouched_args);
   n = vsnprintf(NULL, 0, fmt, ap);
   va_end(ap);
   return n < 0 ? 0 : (size_t) n;
}
