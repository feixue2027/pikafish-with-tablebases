/* 7zTypes.h -- minimal types header for the LZMA decoder only.
   Based on the public-domain LZMA SDK by Igor Pavlov. Contains just the
   definitions required by LzmaDec.h / LzmaDec.c. */

#ifndef __7Z_TYPES_H
#define __7Z_TYPES_H

#include <stddef.h>

typedef unsigned char Byte;
typedef unsigned short UInt16;
typedef unsigned int UInt32;
typedef unsigned long long UInt64;
typedef int Int32;
typedef long long Int64;

typedef size_t SizeT;

/* Boolean type used by the LZMA SDK C sources */
#ifndef _7Z_TYPES_BOOL
  #define _7Z_TYPES_BOOL
  typedef int Bool;
#endif

/* SRes result codes */
#define SZ_OK 0
#define SZ_ERROR_DATA 1
#define SZ_ERROR_MEM 2
#define SZ_ERROR_CRC 3
#define SZ_ERROR_UNSUPPORTED 4
#define SZ_ERROR_PARAM 5
#define SZ_ERROR_INPUT_EOF 6
#define SZ_ERROR_OUTPUT_EOF 7
#define SZ_ERROR_READ 8
#define SZ_ERROR_WRITE 9
#define SZ_ERROR_PROGRESS 10
#define SZ_ERROR_FAIL 11
#define SZ_ERROR_THREAD 12
#define SZ_ERROR_ARCHIVE 16
#define SZ_ERROR_NO_ARCHIVE 17

typedef int SRes;

#ifndef MY_CDECL
  #if defined(_MSC_VER) && defined(_WIN32)
    #define MY_CDECL __cdecl
  #else
    #define MY_CDECL
  #endif
#endif

/* Boolean constants used by the LZMA SDK C sources */
#ifndef True
  #define True 1
#endif
#ifndef False
  #define False 0
#endif

/* Calling convention used by the decoder hot path */
#ifndef MY_FAST_CALL
  #if defined(_MSC_VER) && defined(_WIN32) && !defined(__GNUC__)
    #define MY_FAST_CALL __fastcall
  #else
    #define MY_FAST_CALL
  #endif
#endif

#ifndef EXTERN_C_BEGIN
  #ifdef __cplusplus
    #define EXTERN_C_BEGIN extern "C" {
    #define EXTERN_C_END }
  #else
    #define EXTERN_C_BEGIN
    #define EXTERN_C_END
  #endif
#endif

/* Allocation interface */
typedef struct ISzAlloc ISzAlloc;
typedef const ISzAlloc *ISzAllocPtr;

struct ISzAlloc {
  void *(*Alloc)(ISzAllocPtr p, size_t size);
  void (*Free)(ISzAllocPtr p, void *address);
};

#ifndef ISzAlloc_Alloc
  #define ISzAlloc_Alloc(p, size) (p)->Alloc((p), size)
#endif
#ifndef ISzAlloc_Free
  #define ISzAlloc_Free(p, a) (p)->Free((p), a)
#endif

/* RINOK - check result and return on error */
#ifndef RINOK
  #define RINOK(x) { int __result_ = (x); if (__result_ != 0) return __result_; }
#endif

#endif  /* __7Z_TYPES_H */
