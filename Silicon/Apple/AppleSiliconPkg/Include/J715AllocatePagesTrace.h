/** SPDX-License-Identifier: BSD-2-Clause-Patent **/
#ifndef J715_ALLOCATE_PAGES_TRACE_H
#define J715_ALLOCATE_PAGES_TRACE_H

// Keep in sync with the Aura J715 DXE smoke launcher and its emulator.
#define J715_ALLOC_TRACE_OFFSET  0x2400
#define J715_ALLOC_TRACE_MAGIC   SIGNATURE_64 ('J', '7', '1', '5', 'A', 'L', 'C', '1')
#define J715_ALLOC_TRACE_COUNT   8

typedef struct {
  UINT64    Caller;
  UINT64    Requested;
  UINT64    Allocated;
  UINT64    Pages;
  UINT64    Status;
  UINT32    Type;
  UINT32    MemoryType;
} J715_ALLOCATE_PAGES_CALL;

typedef struct {
  UINT64                      Magic;
  UINT64                      DxeBase;
  UINT64                      DxeSize;
  UINT32                      Calls;
  UINT32                      ExactFailures;
  J715_ALLOCATE_PAGES_CALL    Recent[J715_ALLOC_TRACE_COUNT];
  J715_ALLOCATE_PAGES_CALL    FailedExact[J715_ALLOC_TRACE_COUNT];
} J715_ALLOCATE_PAGES_TRACE;

STATIC_ASSERT (sizeof (J715_ALLOCATE_PAGES_CALL) == 48, "J715 AllocatePages call layout");
STATIC_ASSERT (sizeof (J715_ALLOCATE_PAGES_TRACE) == 800, "J715 AllocatePages trace layout");

VOID
CoreStartJ715AllocatePagesTrace (
  VOID
  );

#endif
