#include "log.h"
#include <stdarg.h>
#include <stdio.h>

std::stringstream debugLogStream;

void boot_log(const char *fmt, ...)
{
    FILE *f = fopen("/data/dl_boot.log", "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fflush(f);
    fclose(f);
}
