/* libc (docs/libs/LIBC.md 6): <string.h>. strtok_r is ours too (docs/libs/LIBRARIES.md
 * L31); memrchr, strnlen, stpcpy and strcasecmp are libcompat's. strtok
 * keeps its place per thread. gcc gets the five functions it inlines best
 * as builtins (L32); pecc calls them. */
#ifndef _STRING_H
#define _STRING_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>

void *memset(void *d, int c, size_t n);
void *memcpy(void *__restrict d, const void *__restrict s, size_t n);
void *memmove(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
void *memchr(const void *s, int c, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
char *strstr(const char *haystack, const char *needle);
char *strcpy(char *__restrict d, const char *__restrict s);
char *strncpy(char *__restrict d, const char *__restrict s, size_t n);
char *strcat(char *__restrict d, const char *__restrict s);
char *strncat(char *__restrict d, const char *__restrict s, size_t n);
char *strdup(const char *s);
char *strndup(const char *s, size_t n);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
char *strpbrk(const char *s, const char *accept);
char *strtok(char *__restrict s, const char *__restrict delim);
char *strtok_r(char *__restrict s, const char *__restrict delim, char **__restrict save);
int strcoll(const char *a, const char *b);
size_t strxfrm(char *__restrict d, const char *__restrict s, size_t n);
char *strerror(int err);

/* (not in C++: std::memcpy would become std::__builtin_memcpy; clang and gcc
 * treat the calls as builtins there anyway) */
#if defined __GNUC__ && !defined __PECC__ && !defined __cplusplus
#define memcpy(d, s, n)  __builtin_memcpy(d, s, n)
#define memmove(d, s, n) __builtin_memmove(d, s, n)
#define memset(d, c, n)  __builtin_memset(d, c, n)
#define memcmp(a, b, n)  __builtin_memcmp(a, b, n)
#define strlen(s)        __builtin_strlen(s)
#endif

#ifdef __cplusplus
}
#endif

#endif
