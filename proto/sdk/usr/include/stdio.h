#pragma once
#include <sys/types.h>
#include <stdarg.h>
typedef struct __sFILE FILE;
extern FILE *__stdinp, *__stdoutp, *__stderrp;
#define stdin __stdinp
#define stdout __stdoutp
#define stderr __stderrp
#define EOF (-1)
#define _IOFBF 0
#define _IOLBF 1
#define _IONBF 2
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
int printf(const char *, ...); int fprintf(FILE *, const char *, ...); int dprintf(int, const char *, ...);
int snprintf(char *, size_t, const char *, ...); int sprintf(char *, const char *, ...); int sscanf(const char *, const char *, ...);
int vprintf(const char *, va_list); int vfprintf(FILE *, const char *, va_list); int vsnprintf(char *, size_t, const char *, va_list);
int rename(const char *, const char *); int puts(const char *); int putchar(int); int fputs(const char *, FILE *); int fflush(FILE *); void perror(const char *);
FILE *fopen(const char *, const char *); int fclose(FILE *); size_t fread(void *, size_t, size_t, FILE *);
size_t fwrite(const void *, size_t, size_t, FILE *); char *fgets(char *, int, FILE *); int setvbuf(FILE *, char *, int, size_t);
