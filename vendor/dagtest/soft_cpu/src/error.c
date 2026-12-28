#include <stdarg.h>
#include <stdio.h>
int soft_numeric_errorf(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fputs("[SoftEO CPU] ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    return -1;
}
