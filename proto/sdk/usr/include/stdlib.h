#pragma once
#include <sys/types.h>
void *malloc(size_t); void *calloc(size_t, size_t); void *realloc(void *, size_t); void free(void *);
void exit(int) __attribute__((noreturn)); void abort(void) __attribute__((noreturn));
int atexit(void (*)(void)); int unsetenv(const char *); char *getenv(const char *); int setenv(const char *, const char *, int); int atoi(const char *); double atof(const char *);
long strtol(const char *, char **, int); unsigned long strtoul(const char *, char **, int);
long long strtoll(const char *, char **, int); unsigned long long strtoull(const char *, char **, int); double strtod(const char *, char **);
