#ifndef __MDFN_TYPES
#define __MDFN_TYPES

#include <stdint.h>

typedef int8_t int8;
typedef int16_t int16;
typedef int32_t int32; 
typedef int64_t int64;

typedef uint8_t uint8;  
typedef uint16_t uint16;
typedef uint32_t uint32;
typedef uint64_t uint64;

/* Marks globals shared between files. Without this, position-independent code
 * looks up their addresses in the GOT on every access. */
#if defined(__PIC__) && defined(__GNUC__) && (__GNUC__ >= 4) && !defined(_WIN32) && !defined(__CYGWIN__)
#define MDFN_HIDDEN __attribute__((visibility("hidden")))
#else
#define MDFN_HIDDEN
#endif

#endif
