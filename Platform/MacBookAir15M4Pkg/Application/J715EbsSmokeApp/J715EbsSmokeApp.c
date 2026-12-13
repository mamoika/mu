/** @file
  J715 ExitBootServices + Runtime Services smoke under the Aura hypervisor.

  \EFI\BOOT\BOOTAA64.EFI of the EBS smoke RAM disk (Tools/j715-ramdisk-smoke.py
  --efi J715EbsSmokeApp.efi), booted by BDS through BootNext like the RAM disk
  smoke. It does what an OS loader such as winload does at the hand-off:

    1. before EBS: GetTime, a memory map census of the EFI_MEMORY_RUNTIME
       ranges, and the GOP framebuffer address for progress bars
    2. GetMemoryMap + ExitBootServices with a bounded retry on a stale map key
       (no allocation between the two, as the specification requires)
    3. after EBS: GetTime and GetVariable through the runtime table
    4. SetVirtualAddressMap with an identity map of the runtime ranges
    5. after SVAM: GetTime again, then ResetSystem(EfiResetShutdown); if that
       returns, PSCI SYSTEM_OFF directly so Aura still gets its verdict

  Every step writes the shared record (J715SmokeRecord.h) with a cache clean,
  and from step 2 on draws a white bar per stage into the framebuffer, so a
  hang shows on the panel and in the record's stage.

  Copyright (c) 2026 Aurora Silicon
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/GlobalVariable.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/GraphicsOutput.h>

#include "../../Include/J715SmokeRecord.h"

#define J715_EBS_TIMER_WAIT_US   (5 * 1000 * 1000)
#define J715_EBS_SCREEN_STALL    (4 * 1000 * 1000)   // let the pre-EBS text be photographed
#define J715_EBS_MAX_ATTEMPTS    4
#define J715_EBS_MAP_SLACK       16                  // descriptors of headroom
#define J715_EBS_BAR_WIDTH       160
#define J715_EBS_BAR_HEIGHT      48
#define J715_PSCI_SYSTEM_OFF     0x84000008ULL

STATIC volatile J715_SMOKE_RECORD  *mRecord;
STATIC UINT32                      *mFb;
STATIC UINTN                       mFbStride;     // pixels per scan line
STATIC UINTN                       mFbWidth;
STATIC UINTN                       mFbHeight;

STATIC
VOID
J715EbsFlush (
  VOID
  )
{
  WriteBackDataCacheRange ((VOID *)mRecord, sizeof (*mRecord));
}

/**
  One white bar per stage, bottom left of the panel. Plain stores: valid
  before and after ExitBootServices, and white (all ones) in any 32-bit
  pixel format.
**/
STATIC
VOID
J715EbsBar (
  IN UINTN  Index
  )
{
  UINTN   X0;
  UINTN   Y0;
  UINTN   X;
  UINTN   Y;

  if (mFb == NULL) {
    return;
  }

  X0 = 40 + Index * (J715_EBS_BAR_WIDTH + 24);
  Y0 = mFbHeight - 120;
  if ((X0 + J715_EBS_BAR_WIDTH > mFbWidth) || (Y0 + J715_EBS_BAR_HEIGHT > mFbHeight)) {
    return;
  }

  for (Y = Y0; Y < Y0 + J715_EBS_BAR_HEIGHT; Y++) {
    for (X = X0; X < X0 + J715_EBS_BAR_WIDTH; X++) {
      mFb[Y * mFbStride + X] = 0xFFFFFFFF;
    }
  }

  WriteBackDataCacheRange (&mFb[Y0 * mFbStride], J715_EBS_BAR_HEIGHT * mFbStride * sizeof (UINT32));
}

STATIC
VOID
J715EbsStage (
  IN UINT64  Stage
  )
{
  mRecord->Stage = Stage;
  J715EbsFlush ();
  if (Stage >= J715_STAGE_EBS_CALL) {
    J715EbsBar ((UINTN)(Stage - J715_STAGE_EBS_CALL));
  }
}

STATIC
VOID
J715EbsFail (
  IN UINT64  Bit
  )
{
  mRecord->EbsFailures |= Bit;
  J715EbsFlush ();
}

STATIC
UINT64
J715EbsMs (
  VOID
  )
{
  return DivU64x32 (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000 * 1000);
}

STATIC
UINT64
J715EbsStamp (
  IN EFI_TIME  *Time
  )
{
  return ((((Time->Year * 100ULL + Time->Month) * 100 + Time->Day) * 100 + Time->Hour) * 100 +
          Time->Minute) * 100 + Time->Second;
}

STATIC
VOID
J715EbsPsciOff (
  VOID
  )
{
  register UINT64  X0 __asm__ ("x0") = J715_PSCI_SYSTEM_OFF;

  __asm__ volatile ("smc #0" : "+r" (X0) : : "x1", "x2", "x3", "memory");
}

EFI_STATUS
EFIAPI
J715EbsSmokeAppEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  EFI_TIME                      Time;
  UINTN                         Waited;
  UINTN                         MapSize;
  UINTN                         MapCapacity;
  EFI_MEMORY_DESCRIPTOR         *Map;
  EFI_MEMORY_DESCRIPTOR         *Desc;
  EFI_MEMORY_DESCRIPTOR         *Out;
  UINTN                         MapKey;
  UINTN                         DescSize;
  UINT32                        DescVersion;
  UINTN                         Index;
  UINTN                         Entries;
  UINTN                         RuntimeCount;
  UINT64                        EbsMs;
  UINT8                         Byte;
  UINTN                         ByteSize;
  EFI_RUNTIME_SERVICES          *Rt;

  mRecord = (volatile J715_SMOKE_RECORD *)(UINTN)(FixedPcdGet64 (PcdBootArgsPointer) + J715_SMOKE_RECORD_OFFSET);
  if (mRecord->Magic != J715_DXE_SMOKE_MAGIC) {
    Print (L"J715 EBS SMOKE: FAIL (no DXE smoke record)\r\n");
    return EFI_NOT_READY;
  }

  mRecord->EbsMagic    = J715_EBS_SMOKE_MAGIC;
  mRecord->EbsFailures = 0;
  J715EbsFlush ();
  Rt = gRT;

  Print (L"\r\nJ715 EBS SMOKE: \\EFI\\BOOT\\BOOTAA64.EFI started from the RAM disk by BDS\r\n");

  for (Waited = 0; (mRecord->Stage < J715_STAGE_TIMER) && (Waited < J715_EBS_TIMER_WAIT_US); Waited += 10000) {
    gBS->Stall (10000);
  }

  if (mRecord->Stage < J715_STAGE_TIMER) {
    J715EbsFail (J715_EBS_FAIL_TIMER_STAGE);
    Print (L"  FAIL: DXE smoke driver never reached the timer stage\r\n");
  }

  //
  // Only now: the driver must not overwrite the stage after this.
  //
  J715EbsStage (J715_STAGE_EBS_ENTRY);

  //
  // 1. Before EBS.
  //
  Status                     = Rt->GetTime (&Time, NULL);
  mRecord->StatusGetTimeBoot = Status;
  if (EFI_ERROR (Status)) {
    J715EbsFail (J715_EBS_FAIL_GETTIME_BOOT);
  }

  Print (L"  GetTime (boot): %r, %04u-%02u-%02u %02u:%02u:%02u\r\n", Status,
         Time.Year, Time.Month, Time.Day, Time.Hour, Time.Minute, Time.Second);

  Gop    = NULL;
  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (!EFI_ERROR (Status) && (Gop->Mode->FrameBufferBase != 0)) {
    mFb       = (UINT32 *)(UINTN)Gop->Mode->FrameBufferBase;
    mFbStride = Gop->Mode->Info->PixelsPerScanLine;
    mFbWidth  = Gop->Mode->Info->HorizontalResolution;
    mFbHeight = Gop->Mode->Info->VerticalResolution;
  }

  //
  // Size probe, then one buffer with headroom: between the last GetMemoryMap
  // and ExitBootServices nothing may allocate, retries included.
  //
  MapSize = 0;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVersion);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    J715EbsFail (J715_EBS_FAIL_MEMORY_MAP);
  }

  MapCapacity = MapSize + J715_EBS_MAP_SLACK * DescSize;
  Map         = AllocatePool (MapCapacity);
  if (Map == NULL) {
    J715EbsFail (J715_EBS_FAIL_MEMORY_MAP);
    Print (L"  FAIL: no memory-map buffer\r\n");
    goto Shutdown;
  }

  MapSize = MapCapacity;
  Status  = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion);
  if (EFI_ERROR (Status)) {
    J715EbsFail (J715_EBS_FAIL_MEMORY_MAP);
  } else {
    RuntimeCount = 0;
    for (Index = 0, Desc = Map; Index < MapSize / DescSize; Index++, Desc = NEXT_MEMORY_DESCRIPTOR (Desc, DescSize)) {
      if ((Desc->Attribute & EFI_MEMORY_RUNTIME) != 0) {
        RuntimeCount++;
        mRecord->RuntimePages += Desc->NumberOfPages;
      }
    }

    mRecord->RuntimeDescriptors = (UINT32)RuntimeCount;
    if (RuntimeCount == 0) {
      J715EbsFail (J715_EBS_FAIL_MEMORY_MAP);
    }

    Print (L"  Memory map: %u descriptors, %u runtime (%lu KiB)\r\n",
           (UINT32)(MapSize / DescSize), (UINT32)RuntimeCount, mRecord->RuntimePages * 4);
  }

  Print (L"  Framebuffer for post-EBS progress: 0x%p, %ux%u, stride %u\r\n", mFb, mFbWidth, mFbHeight, mFbStride);
  Print (L"  Calling ExitBootServices in 4 s. After it there is no console: one white bar per\r\n");
  Print (L"  stage appears at the bottom left (EBS call, EBS done, runtime, SVAM, virtual runtime).\r\n");
  gBS->Stall (J715_EBS_SCREEN_STALL);

  //
  // 2. GetMemoryMap + ExitBootServices. Only GetMemoryMap may be called
  //    between failed attempts.
  //
  J715EbsStage (J715_STAGE_EBS_CALL);
  Status = EFI_NOT_STARTED;
  for (Index = 1; Index <= J715_EBS_MAX_ATTEMPTS; Index++) {
    mRecord->EbsAttempts = (UINT32)Index;
    MapSize              = MapCapacity;
    Status               = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion);
    if (EFI_ERROR (Status)) {
      break;
    }

    Status = gBS->ExitBootServices (ImageHandle, MapKey);
    if (Status != EFI_INVALID_PARAMETER) {
      break;
    }
  }

  mRecord->StatusExit = Status;
  J715EbsFlush ();
  if (EFI_ERROR (Status)) {
    J715EbsFail (J715_EBS_FAIL_EXIT);
    goto Shutdown;
  }

  //
  // Boot Services are gone. From here: gRT through our own copy, the
  // record, the framebuffer and the architectural counter only.
  //
  EbsMs = J715EbsMs ();
  J715EbsStage (J715_STAGE_EBS_DONE);

  //
  // 3. Runtime services after EBS.
  //
  Status                        = Rt->GetTime (&Time, NULL);
  mRecord->StatusGetTimeRuntime = Status;
  if (EFI_ERROR (Status)) {
    J715EbsFail (J715_EBS_FAIL_GETTIME_RUNTIME);
  }

  ByteSize                          = sizeof (Byte);
  Status                            = Rt->GetVariable (L"BootCurrent", &gEfiGlobalVariableGuid, NULL, &ByteSize, &Byte);
  mRecord->StatusGetVariableRuntime = Status;
  J715EbsStage (J715_STAGE_EBS_RT);

  //
  // 4. SetVirtualAddressMap: identity-map every runtime range (VirtualStart =
  //    PhysicalStart) and hand over only those descriptors, compacted in place.
  //
  Entries = MapSize / DescSize;
  Out     = Map;
  for (Index = 0, Desc = Map; Index < Entries; Index++, Desc = NEXT_MEMORY_DESCRIPTOR (Desc, DescSize)) {
    if ((Desc->Attribute & EFI_MEMORY_RUNTIME) != 0) {
      Desc->VirtualStart = Desc->PhysicalStart;
      if (Out != Desc) {
        CopyMem (Out, Desc, DescSize);
      }

      Out = NEXT_MEMORY_DESCRIPTOR (Out, DescSize);
    }
  }

  Status = Rt->SetVirtualAddressMap (
                 (UINTN)Out - (UINTN)Map,
                 DescSize,
                 DescVersion,
                 Map
                 );
  mRecord->StatusSvam = Status;
  if (EFI_ERROR (Status)) {
    J715EbsFail (J715_EBS_FAIL_SVAM);
  }

  J715EbsStage (J715_STAGE_EBS_SVAM);

  //
  // 5. Runtime services through the (identity) virtual map.
  //
  Status                        = Rt->GetTime (&Time, NULL);
  mRecord->StatusGetTimeVirtual = Status;
  if (EFI_ERROR (Status)) {
    J715EbsFail (J715_EBS_FAIL_GETTIME_VIRTUAL);
  } else {
    mRecord->RtcStamp = J715EbsStamp (&Time);
  }

  J715EbsStage (J715_STAGE_EBS_RT_VIRTUAL);
  mRecord->PostEbsMs = (UINT32)(J715EbsMs () - EbsMs);

  //
  // Stage PASS = the app finished; the failure bits decide the verdict.
  //
  J715EbsStage (J715_STAGE_PASS);
  Rt->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
  mRecord->ResetVia = 1;
  J715EbsFlush ();
  J715EbsPsciOff ();
  CpuDeadLoop ();
  return EFI_SUCCESS;

Shutdown:
  //
  // EBS was not reached or failed: Boot Services may still be up. Report and
  // power off the normal way.
  //
  Print (L"J715 EBS SMOKE: FAIL before or at ExitBootServices (0x%lx)\r\n", mRecord->EbsFailures);
  J715EbsStage (J715_STAGE_PASS);
  Rt->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
  mRecord->ResetVia = 1;
  J715EbsFlush ();
  J715EbsPsciOff ();
  CpuDeadLoop ();
  return EFI_SUCCESS;
}
