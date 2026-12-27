#ifndef _N_TYPES_H
#define _N_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long      usize;
typedef unsigned long      uptr;
typedef unsigned long long u64;

typedef char      i8;
typedef short     i16;
typedef int       i32;
typedef int       isize;
typedef int       iptr;
typedef long long i64;

typedef float  f32;
typedef double f64;

typedef i32 fd_t;
typedef u32 uid_t;
typedef u32 gid_t;
typedef i32 pid_t;

typedef bool b8;
typedef const char *cstr;
typedef i64 ssize_t;
typedef i64 off_t;

#endif // _N_TYPES_H