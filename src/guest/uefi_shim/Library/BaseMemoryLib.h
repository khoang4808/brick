#ifndef BRICK_UEFI_SHIM_BASEMEMORYLIB_H_
#define BRICK_UEFI_SHIM_BASEMEMORYLIB_H_

#include <Uefi.h>

void *ZeroMem(void *dst, UINTN len);
void *CopyMem(void *dst, const void *src, UINTN len);
void *SetMem(void *dst, UINTN len, UINT8 val);
INTN  CompareMem(const void *a, const void *b, UINTN len);

#endif
