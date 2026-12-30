/* Minimal freestanding EDK2 type shim for compiling unmodified AuroraCsm in EL1. */
#ifndef BRICK_UEFI_SHIM_UEFI_H_
#define BRICK_UEFI_SHIM_UEFI_H_

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef int8_t    INT8;
typedef int16_t   INT16;
typedef int32_t   INT32;
typedef int64_t   INT64;
typedef uintptr_t UINTN;
typedef intptr_t  INTN;
typedef uint8_t   BOOLEAN;
typedef char      CHAR8;
typedef uint16_t  CHAR16;
typedef void      VOID;

#ifndef TRUE
#define TRUE  ((BOOLEAN)1)
#endif
#ifndef FALSE
#define FALSE ((BOOLEAN)0)
#endif

#define STATIC static
#define CONST  const
#define IN
#define OUT
#define OPTIONAL

#define VA_LIST        va_list
#define VA_START(a, f) va_start(a, f)
#define VA_ARG(a, t)   va_arg(a, t)
#define VA_END(a)      va_end(a)

#define OFFSET_OF(Type, Field) __builtin_offsetof(Type, Field)

#endif /* BRICK_UEFI_SHIM_UEFI_H_ */
