#ifndef _STRING_H
#define _STRING_H

#include <nucleus/kernel.h>

void *memcpy(void *dest, const void *src, usize n);
void *memmove(void *dest, const void *src, usize n);
void *memset(void *s, int c, usize n);
int memcmp(const void *s1, const void *s2, usize n);
void *memchr(const void *s, int c, usize n);
void *memccpy(void *dest, const void *src, int c, usize n);

char *strrchr(cstr s, int c);

usize strlen(cstr str);
void strcpy(char* dst, cstr src);
int strcmp(cstr a, cstr b);
char* strstr(cstr haystack, cstr needle);
char *strchr(cstr s, int c);
char *strncpy(char *dest, cstr src, usize n);
int strncmp(cstr s1, cstr s2, usize n);
char* strtok(char* str, cstr delim);
char* strtok_r(char* str, cstr delim, char** save);
usize strnlen(cstr s, usize maxlen);

void append(char *dest, cstr src);

// The number in a text, which may end with a newline. The base is 10, 16 or 8, or
// 0 to go by a prefix 0x or 0. Returns 0, -EINVAL or -ERANGE.
int kstrtou32(cstr text, u32 base, u32* out);

#endif // _STRING_H