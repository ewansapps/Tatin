#pragma once
#include <sys/types.h>
void *memcpy(void *, const void *, size_t); void *memmove(void *, const void *, size_t); void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t); size_t strlen(const char *); int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t); int strcasecmp(const char *, const char *); char *strcpy(char *, const char *);
char *strncpy(char *, const char *, size_t); char *strcat(char *, const char *); char *strchr(const char *, int);
char *strrchr(const char *, int); char *strstr(const char *, const char *); char *strdup(const char *); char *strerror(int);
size_t strlcpy(char *, const char *, size_t); size_t strlcat(char *, const char *, size_t); void bzero(void *, size_t);
