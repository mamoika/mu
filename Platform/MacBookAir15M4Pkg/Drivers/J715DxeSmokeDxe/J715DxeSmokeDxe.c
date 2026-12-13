/** @file
  J715 DXE + UEFI console smoke under the Aura hypervisor.

  Proves three things on the MacBook Air 15" M4 (J715, T8132) and leaves a
  record Aura reads back after the guest powers off:

    0x20  this driver was dispatched by the DXE core
    0x30  GraphicsConsole bound to the SimpleFb GOP and printed on the panel
    0x40  a periodic timer event fired: AIC3 + architectural timer delivery
    0x5a  PASS, about to request PSCI SYSTEM_OFF through ResetSystem

  The record lives in the boot_args page that MemoryInitPeiLib reserves, at
  PcdBootArgsPointer + J715_DXE_SMOKE_RECORD_OFFSET, past the copied boot_args.

  Copyright (c) 2026 Aurora Silicon
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#if defined (J715_WBM_SMOKE)
#include <Library/ArmHvcLib.h>
#endif
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>
#include <IndustryStandard/PeImage.h>
#include <Protocol/SimpleTextOut.h>
#include <Protocol/Timer.h>

#include "../../Include/J715SmokeRecord.h"

#define J715_DXE_SMOKE_RECORD_OFFSET  J715_SMOKE_RECORD_OFFSET
#define J715_DXE_STAGE_ENTRY          J715_STAGE_ENTRY
#define J715_DXE_STAGE_CONSOLE        J715_STAGE_CONSOLE
#define J715_DXE_STAGE_TIMER          J715_STAGE_TIMER
#define J715_DXE_STAGE_PASS           J715_STAGE_PASS

#define J715_DXE_TICK_PERIOD    (10 * 1000 * 10)        // 10 ms in 100 ns units
#define J715_DXE_TIMER_WINDOW   (2 * 1000 * 1000 * 10)  // 2 s in 100 ns units
#define J715_DXE_RESULT_STALL   (8 * 1000 * 1000)       // 8 s in microseconds

typedef J715_SMOKE_RECORD J715_DXE_SMOKE_RECORD;

STATIC volatile J715_DXE_SMOKE_RECORD  *mRecord;
STATIC volatile UINT64                 mTicks;
STATIC EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *mConsole;
STATIC EFI_EVENT                       mTickEvent;
STATIC EFI_EVENT                       mWindowEvent;
STATIC EFI_EVENT                       mConsoleEvent;
STATIC VOID                            *mConsoleRegistration;
#if defined (J715_WBM_SMOKE)
STATIC BOOLEAN                         mHeartbeat;
STATIC VOID                            *mImageRegistration;
STATIC EFI_TEXT_STRING                 mOrigOutputString;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL_SET_MODE  mOrigSetMode;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL    *mHookedGop;
STATIC EFI_EVENT                       mImageEvent;
STATIC EFI_EVENT                       mEbsEvent;
#endif

STATIC
VOID
J715RecordFlush (
  VOID
  )
{
  WriteBackDataCacheRange ((VOID *)mRecord, sizeof (*mRecord));
}

STATIC
VOID
J715SetStage (
  IN UINT64  Stage
  )
{
  mRecord->Stage      = Stage;
  mRecord->TimerTicks = mTicks;
  J715RecordFlush ();
  DEBUG ((DEBUG_ERROR, "J715 DXE SMOKE: stage 0x%lx ticks %lu\n", Stage, mTicks));
}

STATIC
VOID
J715Print (
  IN CONST CHAR16  *Format,
  ...
  )
{
  CHAR16   Buffer[160];
  VA_LIST  Marker;

  VA_START (Marker, Format);
  UnicodeVSPrint (Buffer, sizeof (Buffer), Format, Marker);
  VA_END (Marker);

  if (mConsole != NULL) {
    mConsole->OutputString (mConsole, Buffer);
  }
}

STATIC
VOID
EFIAPI
J715TickNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mTicks++;
 #if defined (J715_WBM_SMOKE)
  //
  // After the timer stage, keep a heartbeat in the record: when bootmgr sits
  // on an error screen, a growing heartbeat at Aura's deadline says the
  // firmware (timer, events) was still alive, not hung.
  //
  if (mHeartbeat && ((mTicks & 15) == 0)) {
    mRecord->Heartbeat = (UINT32)mTicks;
    WriteBackDataCacheRange ((VOID *)&mRecord->Heartbeat, sizeof (UINT32));
  }
 #endif
}

#if defined (J715_WBM_SMOKE)

STATIC
VOID
J715WbmFlush (
  VOID
  )
{
  WriteBackDataCacheRange ((VOID *)mRecord, sizeof (*mRecord));
}

STATIC
EFI_STATUS
EFIAPI
J715WbmOutputString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  UINTN  Index;
  UINTN  Out;

  mRecord->TextWrites++;
  //
  // Keep the last non-empty line: skip pure CR/LF writes.
  //
  for (Index = 0, Out = 0; String != NULL && String[Index] != 0 && Out < J715_WBM_TEXT_SIZE - 1; Index++) {
    if ((String[Index] >= 0x20) && (String[Index] < 0x7F)) {
      if (Out == 0) {
        ZeroMem ((VOID *)mRecord->LastText, J715_WBM_TEXT_SIZE);
      }

      mRecord->LastText[Out++] = (CHAR8)String[Index];
    }
  }

  J715WbmFlush ();
  return mOrigOutputString (This, String);
}

STATIC
EFI_STATUS
EFIAPI
J715WbmSetMode (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN UINT32                        ModeNumber
  )
{
  mRecord->GopSetModes++;
  J715WbmFlush ();
  return mOrigSetMode (This, ModeNumber);
}

STATIC
BOOLEAN
J715WbmIsBootFile (
  IN EFI_DEVICE_PATH_PROTOCOL  *Path
  )
{
  STATIC CONST CHAR16 *CONST  Wants[] = {
    L"\\EFI\\BOOT\\BOOTAA64.EFI",
    L"\\EFI\\MICROSOFT\\BOOT\\BOOTMGFW.EFI",
  };
  CHAR16        *Name;
  UINTN         Chars;
  UINTN         Index;
  UINTN         W;

  for ( ; Path != NULL && !IsDevicePathEnd (Path); Path = NextDevicePathNode (Path)) {
    if ((DevicePathType (Path) != MEDIA_DEVICE_PATH) || (DevicePathSubType (Path) != MEDIA_FILEPATH_DP)) {
      continue;
    }

    Name  = ((FILEPATH_DEVICE_PATH *)Path)->PathName;
    Chars = (DevicePathNodeLength (Path) - sizeof (EFI_DEVICE_PATH_PROTOCOL)) / sizeof (CHAR16);
    for (W = 0; W < ARRAY_SIZE (Wants); W++) {
      CONST CHAR16  *Want = Wants[W];
      for (Index = 0; Index < Chars && Want[Index] != 0; Index++) {
        if (CharToUpper (Name[Index]) != Want[Index]) {
          break;
        }
      }

      if ((Want[Index] == 0) && ((Index == Chars) || (Name[Index] == 0))) {
        return TRUE;
      }
    }
  }

  return FALSE;
}

STATIC
VOID
J715WbmHookConsole (
  VOID
  )
{
  EFI_STATUS  Status;

  if ((mOrigOutputString == NULL) && (gST->ConOut != NULL)) {
    mOrigOutputString          = gST->ConOut->OutputString;
    gST->ConOut->OutputString  = J715WbmOutputString;
  }

  if (mHookedGop == NULL) {
    Status = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID **)&mHookedGop);
    if (EFI_ERROR (Status)) {
      Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mHookedGop);
    }

    if (!EFI_ERROR (Status) && (mHookedGop != NULL)) {
      mOrigSetMode         = mHookedGop->SetMode;
      mHookedGop->SetMode  = J715WbmSetMode;
    } else {
      mHookedGop = NULL;
    }
  }
}

STATIC
VOID
EFIAPI
J715WbmImageNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 Handle;
  UINTN                      Size;
  EFI_LOADED_IMAGE_PROTOCOL  *Image;
  EFI_IMAGE_DOS_HEADER       *Dos;
  UINT32                     PeOffset;
  UINT8                      *Pe;
  ARM_HVC_ARGS               Pmu;

  for ( ; ; ) {
    Size   = sizeof (Handle);
    Status = gBS->LocateHandle (ByRegisterNotify, NULL, mImageRegistration, &Size, &Handle);
    if (EFI_ERROR (Status)) {
      break;
    }

    mRecord->LoadedImages++;
    Status = gBS->HandleProtocol (Handle, &gEfiLoadedImageProtocolGuid, (VOID **)&Image);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (mRecord->BootImageLoads != 0) {
      mRecord->ImagesAfterBoot++;
    }

    if (!J715WbmIsBootFile (Image->FilePath)) {
      continue;
    }

    mRecord->BootImageLoads++;
    mRecord->BootImageBase   = (UINT64)(UINTN)Image->ImageBase;
    mRecord->BootImageSize   = Image->ImageSize;
    mRecord->HeartbeatAtBoot = (UINT32)mTicks;
    Dos                      = (EFI_IMAGE_DOS_HEADER *)Image->ImageBase;
    if ((Dos != NULL) && (Dos->e_magic == EFI_IMAGE_DOS_SIGNATURE)) {
      PeOffset = Dos->e_lfanew;
      Pe       = (UINT8 *)Image->ImageBase + PeOffset;
      if ((PeOffset + 12 <= Image->ImageSize) && (*(UINT32 *)Pe == EFI_IMAGE_NT_SIGNATURE)) {
        mRecord->BootImageMachine = *(UINT16 *)(Pe + 4);
        mRecord->BootImageStamp   = *(UINT32 *)(Pe + 8);
      }
    }

    J715WbmHookConsole ();
    if (mRecord->BootImageMachine == IMAGE_FILE_MACHINE_ARM64) {
      ZeroMem (&Pmu, sizeof (Pmu));
      Pmu.Arg0 = 0x4a373135504d55ULL; // J715PMU
      Pmu.Arg1 = (UINTN)Image->ImageBase;
      Pmu.Arg2 = Image->ImageSize;
      ArmCallHvc (&Pmu);
      DEBUG ((DEBUG_ERROR, "J715 WBM SMOKE: Aura PMU vector armed=%u\n", Pmu.Arg0 == 1));
    }
    DEBUG ((DEBUG_ERROR, "J715 WBM SMOKE: BOOTAA64.EFI loaded at 0x%lx size 0x%lx machine 0x%x stamp 0x%x\n",
            mRecord->BootImageBase, mRecord->BootImageSize, mRecord->BootImageMachine, mRecord->BootImageStamp));
  }

  J715WbmFlush ();
}

STATIC
VOID
EFIAPI
J715WbmEbsNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mRecord->EbsSignaled++;
  WriteBackDataCacheRange ((VOID *)mRecord, sizeof (*mRecord));
}

#endif

STATIC
VOID
EFIAPI
J715WindowNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT64  Ticks;

  gBS->CloseEvent (Event);
  Ticks = mTicks;
  gBS->SetTimer (mTickEvent, TimerCancel, 0);

  //
  // A relative timer event can only fire if timer interrupts reach DXE, so
  // getting here at all is the proof; the tick count says how regular it was.
  //
  J715SetStage (J715_DXE_STAGE_TIMER);
  J715Print (L"Timer interrupts: %lu ticks of 10 ms in a 2 s window (AIC3 + ARM timer)\r\n", Ticks);

 #if defined (J715_BDS_SMOKE)
  //
  // BDS smoke: the driver's part is done. Return so BDS can finish and boot
  // J715BdsSmokeApp through its priority boot option; the app records PASS
  // and powers the guest off.
  //
  J715Print (L"Timer stage done; handing over to the BDS boot manager.\r\n");
  #if defined (J715_WBM_SMOKE)
  //
  // Keep ticking for the heartbeat (100 Hz, TPL_NOTIFY, cheap).
  //
  mHeartbeat = TRUE;
  gBS->SetTimer (mTickEvent, TimerPeriodic, J715_DXE_TICK_PERIOD);
  J715Print (L"WBM smoke: the next screen is Windows Boot Manager's own; Aura judges at its deadline.\r\n");
  #endif
  return;
 #endif

  J715Print (L"\r\nJ715 DXE SMOKE: PASS (DXE core, UEFI console, timer interrupts)\r\n");
  J715Print (L"Powering the guest off in 8 seconds; Aura returns to macOS.\r\n");

  gBS->Stall (J715_DXE_RESULT_STALL);

  J715SetStage (J715_DXE_STAGE_PASS);
  gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
  CpuDeadLoop ();
}

STATIC
VOID
EFIAPI
J715ConsoleNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       Handle;
  UINTN                            Size;
  EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *TextOut;
  EFI_GRAPHICS_OUTPUT_PROTOCOL     *Gop;
  UINTN                            Columns;
  UINTN                            Rows;
  EFI_TPL                          OldTpl;

  while (mConsole == NULL) {
    Size   = sizeof (Handle);
    Status = gBS->LocateHandle (ByRegisterNotify, NULL, mConsoleRegistration, &Size, &Handle);
    if (EFI_ERROR (Status)) {
      return;
    }

    //
    // ConSplitter's virtual console also produces SimpleTextOut. Only the
    // instance GraphicsConsole installs on the GOP handle draws on the panel.
    //
    Status = gBS->HandleProtocol (Handle, &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);
    if (EFI_ERROR (Status)) {
      continue;
    }

    Status = gBS->HandleProtocol (Handle, &gEfiSimpleTextOutProtocolGuid, (VOID **)&TextOut);
    if (EFI_ERROR (Status)) {
      continue;
    }

    mConsole = TextOut;
    gBS->CloseEvent (Event);

    Columns = 0;
    Rows    = 0;
    TextOut->QueryMode (TextOut, TextOut->Mode->Mode, &Columns, &Rows);
    mRecord->GopBase = Gop->Mode->FrameBufferBase;
    mRecord->Width   = Gop->Mode->Info->HorizontalResolution;
    mRecord->Height  = Gop->Mode->Info->VerticalResolution;
    mRecord->Columns = (UINT32)Columns;
    mRecord->Rows    = (UINT32)Rows;

    TextOut->EnableCursor (TextOut, FALSE);
    TextOut->SetAttribute (TextOut, EFI_TEXT_ATTR (EFI_LIGHTGREEN, EFI_BLACK));
    TextOut->ClearScreen (TextOut);
    J715Print (L"Aurora Mu UEFI - MacBook Air 15\" M4 (J715, T8132) under Aura\r\n\r\n");
    TextOut->SetAttribute (TextOut, EFI_TEXT_ATTR (EFI_WHITE, EFI_BLACK));
    J715Print (L"DXE core: running (UEFI %d.%d, %s)\r\n",
               gST->Hdr.Revision >> 16, (gST->Hdr.Revision & 0xffff) / 10, gST->FirmwareVendor);
    J715Print (L"UEFI console: GraphicsConsole on SimpleFb %ux%u, %ux%u text, fb 0x%lx\r\n",
               mRecord->Width, mRecord->Height, Columns, Rows, mRecord->GopBase);
    J715SetStage (J715_DXE_STAGE_CONSOLE);

    J715Print (L"Measuring timer interrupts for 2 seconds...\r\n");
    Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, J715WindowNotify, NULL, &mWindowEvent);
    if (!EFI_ERROR (Status)) {
      //
      // The periodic tick event has been running since the driver entry
      // point, so without this reset the count also includes the time BDS
      // took to bring up the console (~250 ms on J715: 225 ticks reported
      // for a 2 s window). Zero it and arm the window atomically with
      // respect to J715TickNotify, which runs at TPL_NOTIFY.
      //
      OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
      mTicks = 0;
      Status = gBS->SetTimer (mWindowEvent, TimerRelative, J715_DXE_TIMER_WINDOW);
      gBS->RestoreTPL (OldTpl);
    }

    if (EFI_ERROR (Status)) {
      J715Print (L"J715 DXE SMOKE: FAIL (cannot arm timer window: %r)\r\n", Status);
    }
  }
}

EFI_STATUS
EFIAPI
J715DxeSmokeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *Timer;

  mRecord = (volatile J715_DXE_SMOKE_RECORD *)(UINTN)(FixedPcdGet64 (PcdBootArgsPointer) +
                                                     J715_DXE_SMOKE_RECORD_OFFSET);
  ZeroMem ((VOID *)mRecord, sizeof (*mRecord));
  mRecord->Magic = J715_DXE_SMOKE_MAGIC;
#if defined (J715_BDS_SMOKE)
  mRecord->Profile |= J715_PROFILE_BDS;
#endif
#if defined (J715_RAMDISK_SMOKE)
  mRecord->Profile |= J715_PROFILE_RAMDISK;
#endif
#if defined (J715_EBS_SMOKE)
  mRecord->Profile |= J715_PROFILE_EBS;
#endif
#if defined (J715_WBM_SMOKE)
  mRecord->Profile |= J715_PROFILE_WBM;
  mRecord->WbmMagic = J715_WBM_SMOKE_MAGIC;
  mImageEvent       = EfiCreateProtocolNotifyEvent (
                        &gEfiLoadedImageProtocolGuid,
                        TPL_CALLBACK,
                        J715WbmImageNotify,
                        NULL,
                        &mImageRegistration
                        );
  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  J715WbmEbsNotify,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &mEbsEvent
                  );
  DEBUG ((DEBUG_ERROR, "J715 WBM SMOKE: image notify %p, EBS event %r\n", mImageEvent, Status));
#endif
  J715SetStage (J715_DXE_STAGE_ENTRY);

  Status = gBS->LocateProtocol (&gEfiTimerArchProtocolGuid, NULL, &Timer);
  DEBUG ((DEBUG_ERROR, "J715 DXE SMOKE: timer arch protocol %r\n", Status));

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_NOTIFY, J715TickNotify, NULL, &mTickEvent);
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (mTickEvent, TimerPeriodic, J715_DXE_TICK_PERIOD);
  }

  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "J715 DXE SMOKE: periodic timer event failed: %r\n", Status));
    return Status;
  }

  //
  // BDS connects the consoles; GraphicsConsole then installs SimpleTextOut on
  // the SimpleFb GOP handle, which is what this notify waits for.
  //
  mConsoleEvent = EfiCreateProtocolNotifyEvent (
                    &gEfiSimpleTextOutProtocolGuid,
                    TPL_CALLBACK,
                    J715ConsoleNotify,
                    NULL,
                    &mConsoleRegistration
                    );
  if (mConsoleEvent == NULL) {
    DEBUG ((DEBUG_ERROR, "J715 DXE SMOKE: console notify registration failed\n"));
    return EFI_OUT_OF_RESOURCES;
  }

  return EFI_SUCCESS;
}
