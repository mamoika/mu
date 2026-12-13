/** @file
  J715 BDS + EFI application smoke under the Aura hypervisor.

  A separate ARM64 UEFI application, stored as its own file in the firmware
  volume. Nothing calls it directly: the BDS boot manager boots it through
  the J715_BDS_SMOKE priority boot option in DeviceBootManagerLib, so getting
  here at all proves BdsDxe, EfiBootManagerBoot, LoadImage and StartImage.

  It then checks, at TPL_APPLICATION as a real OS loader would run:

    - gST/gBS/gRT table signatures, pool and page allocation
    - GetMemoryMap: well-formed, non-empty, with conventional memory, and
      containing the app's own image
    - a 100 ms timer event through WaitForEvent (blocking wait needs timer
      interrupts and the TPL machinery)
    - its own EFI_LOADED_IMAGE_PROTOCOL
    - a census of Block I/O and Simple File System handles and of the ACPI
      2.0 XSDT, which says what a Windows Boot Manager would find today

  The results go to the shared record (J715SmokeRecord.h); Aura reads it after
  PSCI SYSTEM_OFF and prints the verdict. Block I/O and Simple File System
  counts are reported, not required: the smoke firmware carries no storage
  driver yet.

  Built a second time as J715RamDiskBootApp (J715_RAMDISK_BOOT_APP): that
  copy is not in the firmware volume but is \EFI\BOOT\BOOTAA64.EFI on a
  GPT + FAT32 RAM disk (Tools/j715-ramdisk-smoke.py), which
  BootRamdiskHelperDxe registers and selects with BootNext, the same way it
  will boot Windows media. Before the checks above it also proves where it
  came from: the VirtualDisk/HD(1,GPT) device path, its own file path, the
  partition's Block I/O, and a multi-cluster file read through the FAT
  driver.

  Copyright (c) 2026 Aurora Silicon
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <Guid/Acpi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#if defined (J715_RAMDISK_BOOT_APP)
  #include <Guid/FileInfo.h>
  #include <Library/DevicePathLib.h>
  #include <Protocol/DevicePath.h>
#endif
#include <Protocol/BlockIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#include "../../Include/J715SmokeRecord.h"

#define J715_APP_TIMER_WAIT_US    (5 * 1000 * 1000)   // wait for the driver's timer stage
#define J715_APP_RESULT_STALL     (8 * 1000 * 1000)   // keep the verdict on screen
#define J715_APP_WAIT_EVENT_100NS (100 * 1000 * 10)   // 100 ms

STATIC volatile J715_SMOKE_RECORD  *mRecord;

STATIC
VOID
J715AppFlush (
  VOID
  )
{
  WriteBackDataCacheRange ((VOID *)mRecord, sizeof (*mRecord));
}

STATIC
VOID
J715AppSetStage (
  IN UINT64  Stage
  )
{
  mRecord->Stage = Stage;
  J715AppFlush ();
  DEBUG ((DEBUG_ERROR, "J715 BDS SMOKE: stage 0x%lx failures 0x%lx\n", Stage, mRecord->BdsFailures));
}

STATIC
VOID
J715AppFail (
  IN UINT64        Bit,
  IN CONST CHAR16  *What
  )
{
  mRecord->BdsFailures |= Bit;
  J715AppFlush ();
  Print (L"  FAIL: %s\r\n", What);
}

/**
  Elapsed milliseconds of the architectural counter, independent of the
  timer interrupt path being tested.
**/
STATIC
UINT64
J715AppCounterMs (
  VOID
  )
{
  return DivU64x32 (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000 * 1000);
}

STATIC
VOID
J715AppCheckServices (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                 Status;
  VOID                       *Pool;
  EFI_PHYSICAL_ADDRESS       Pages;
  UINTN                      MapSize;
  EFI_MEMORY_DESCRIPTOR      *Map;
  EFI_MEMORY_DESCRIPTOR      *Desc;
  UINTN                      MapKey;
  UINTN                      DescSize;
  UINT32                     DescVersion;
  UINTN                      Index;
  UINTN                      Entries;
  UINT64                     Conventional;
  BOOLEAN                    ImageMapped;
  EFI_LOADED_IMAGE_PROTOCOL  *LoadedImage;
  EFI_EVENT                  Event;
  UINT64                     Start;
  UINT64                     Elapsed;

  //
  // Table headers.
  //
  if ((gST->Hdr.Signature != EFI_SYSTEM_TABLE_SIGNATURE) ||
      (gBS->Hdr.Signature != EFI_BOOT_SERVICES_SIGNATURE) ||
      (gRT->Hdr.Signature != EFI_RUNTIME_SERVICES_SIGNATURE))
  {
    J715AppFail (J715_BDS_FAIL_TABLE_HEADERS, L"system/boot/runtime table signature");
  }

  //
  // Pool and pages.
  //
  Pool = AllocatePool (64 * 1024);
  if (Pool == NULL) {
    J715AppFail (J715_BDS_FAIL_POOL, L"AllocatePool(64 KiB)");
  } else {
    SetMem (Pool, 64 * 1024, 0xA5);
    FreePool (Pool);
  }

  Status = gBS->AllocatePages (AllocateAnyPages, EfiLoaderData, 16, &Pages);
  if (EFI_ERROR (Status)) {
    J715AppFail (J715_BDS_FAIL_PAGES, L"AllocatePages(16)");
  } else {
    ZeroMem ((VOID *)(UINTN)Pages, EFI_PAGES_TO_SIZE (16));
    gBS->FreePages (Pages, 16);
  }

  //
  // Loaded image: BDS must have handed us a real image handle.
  //
  LoadedImage = NULL;
  Status      = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (EFI_ERROR (Status) || (LoadedImage == NULL) || (LoadedImage->ImageBase == NULL) ||
      (LoadedImage->ImageCodeType != EfiLoaderCode))
  {
    J715AppFail (J715_BDS_FAIL_LOADED_IMAGE, L"EFI_LOADED_IMAGE_PROTOCOL");
    LoadedImage = NULL;
  } else {
    mRecord->ImageBase = (UINT64)(UINTN)LoadedImage->ImageBase;
    Print (L"  Loaded image: 0x%lx, %lu bytes, code type %u\r\n",
           mRecord->ImageBase, LoadedImage->ImageSize, LoadedImage->ImageCodeType);
  }

  //
  // Memory map, the way an OS loader reads it: size probe, then a buffer
  // with slack because the allocation itself can add a descriptor.
  //
  MapSize = 0;
  Map     = NULL;
  Status  = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVersion);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    MapSize += 8 * DescSize;
    Map      = AllocatePool (MapSize);
    if (Map != NULL) {
      Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVersion);
    }
  }

  if (EFI_ERROR (Status) || (Map == NULL) || (DescSize < sizeof (EFI_MEMORY_DESCRIPTOR)) ||
      (DescVersion != EFI_MEMORY_DESCRIPTOR_VERSION))
  {
    J715AppFail (J715_BDS_FAIL_MEMORY_MAP, L"GetMemoryMap");
  } else {
    Entries      = MapSize / DescSize;
    Conventional = 0;
    ImageMapped  = FALSE;
    for (Index = 0, Desc = Map; Index < Entries; Index++, Desc = NEXT_MEMORY_DESCRIPTOR (Desc, DescSize)) {
      if (Desc->Type == EfiConventionalMemory) {
        Conventional += Desc->NumberOfPages;
      }

      if ((LoadedImage != NULL) &&
          ((UINT64)(UINTN)LoadedImage->ImageBase >= Desc->PhysicalStart) &&
          ((UINT64)(UINTN)LoadedImage->ImageBase < Desc->PhysicalStart + EFI_PAGES_TO_SIZE (Desc->NumberOfPages)))
      {
        ImageMapped = (Desc->Type == EfiLoaderCode);
      }
    }

    mRecord->MemoryMapEntries  = (UINT32)Entries;
    mRecord->ConventionalPages = Conventional;
    Print (L"  Memory map: %u descriptors (v%u, %u bytes each), %lu MiB conventional\r\n",
           (UINT32)Entries, DescVersion, (UINT32)DescSize, Conventional / 256);
    if ((Entries == 0) || (Conventional == 0) || ((LoadedImage != NULL) && !ImageMapped)) {
      J715AppFail (J715_BDS_FAIL_MEMORY_MAP, L"memory map contents (empty, no free memory, or image not LoaderCode)");
    }
  }

  if (Map != NULL) {
    FreePool (Map);
  }

  //
  // Blocking wait on a timer event: what every boot manager UI and OS loader
  // timeout does. Measured with the counter, not with the timer under test.
  //
  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Event);
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (Event, TimerRelative, J715_APP_WAIT_EVENT_100NS);
    if (!EFI_ERROR (Status)) {
      Start   = J715AppCounterMs ();
      Status  = gBS->WaitForEvent (1, &Event, &Index);
      Elapsed = J715AppCounterMs () - Start;
      mRecord->WaitEventMs = (UINT32)Elapsed;
      Print (L"  WaitForEvent(100 ms timer): %r after %lu ms\r\n", Status, Elapsed);
      if (EFI_ERROR (Status) || (Elapsed < 90) || (Elapsed > 1000)) {
        J715AppFail (J715_BDS_FAIL_WAIT_EVENT, L"WaitForEvent timing");
      }
    }

    gBS->CloseEvent (Event);
  }

  if (EFI_ERROR (Status)) {
    J715AppFail (J715_BDS_FAIL_WAIT_EVENT, L"CreateEvent/SetTimer/WaitForEvent");
  }
}

STATIC
VOID
J715AppCensus (
  VOID
  )
{
  UINTN                                         Count;
  EFI_HANDLE                                    *Handles;
  UINTN                                         Index;
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt;
  EFI_ACPI_DESCRIPTION_HEADER                   *Table;
  UINT64                                        Entry;
  UINTN                                         Entries;
  CHAR16                                        Line[160];
  UINTN                                         Used;

  Count = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    FreePool (Handles);
  }

  mRecord->BlockIoHandles = (UINT32)Count;

  Count = 0;
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    FreePool (Handles);
  }

  mRecord->FileSystemHandles = (UINT32)Count;
#if defined (J715_RAMDISK_BOOT_APP)
  Print (L"  Block I/O handles: %u, Simple File System handles: %u\r\n",
         mRecord->BlockIoHandles, mRecord->FileSystemHandles);
#else
  Print (L"  Block I/O handles: %u, Simple File System handles: %u (no storage driver in this firmware)\r\n",
         mRecord->BlockIoHandles, mRecord->FileSystemHandles);
#endif

  Rsdp = NULL;
  for (Index = 0; Index < gST->NumberOfTableEntries; Index++) {
    if (CompareGuid (&gST->ConfigurationTable[Index].VendorGuid, &gEfiAcpi20TableGuid)) {
      Rsdp = gST->ConfigurationTable[Index].VendorTable;
      break;
    }
  }

  if ((Rsdp == NULL) || (Rsdp->Signature != EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_SIGNATURE) ||
      (Rsdp->Revision < EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER_REVISION) || (Rsdp->XsdtAddress == 0))
  {
    J715AppFail (J715_BDS_FAIL_ACPI, L"ACPI 2.0 RSDP with an XSDT");
    return;
  }

  Xsdt = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
  if ((Xsdt->Signature != EFI_ACPI_2_0_EXTENDED_SYSTEM_DESCRIPTION_TABLE_SIGNATURE) ||
      (Xsdt->Length < sizeof (*Xsdt)))
  {
    J715AppFail (J715_BDS_FAIL_ACPI, L"XSDT signature");
    return;
  }

  Entries              = (Xsdt->Length - sizeof (*Xsdt)) / sizeof (UINT64);
  mRecord->AcpiTables  = (UINT32)Entries;
  Used                 = UnicodeSPrint (Line, sizeof (Line), L"  ACPI: XSDT with %u tables:", (UINT32)Entries);
  for (Index = 0; Index < Entries; Index++) {
    CopyMem (&Entry, (UINT8 *)(Xsdt + 1) + Index * sizeof (UINT64), sizeof (Entry));
    Table = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Entry;
    if ((Table == NULL) || (Used + 6 >= ARRAY_SIZE (Line))) {
      continue;
    }

    Used += UnicodeSPrint (
              Line + Used,
              sizeof (Line) - Used * sizeof (CHAR16),
              L" %c%c%c%c",
              ((CHAR8 *)&Table->Signature)[0],
              ((CHAR8 *)&Table->Signature)[1],
              ((CHAR8 *)&Table->Signature)[2],
              ((CHAR8 *)&Table->Signature)[3]
              );
  }

  Print (L"%s\r\n", Line);
  if (Entries == 0) {
    J715AppFail (J715_BDS_FAIL_ACPI, L"empty XSDT");
  }
}

#if defined (J715_RAMDISK_BOOT_APP)

STATIC
VOID
J715AppRamDiskFail (
  IN UINT64        Bit,
  IN CONST CHAR16  *What
  )
{
  mRecord->RamDiskFailures |= Bit;
  J715AppFlush ();
  Print (L"  FAIL: %s\r\n", What);
}

/**
  Read a whole file through EFI_FILE_PROTOCOL, as an OS loader reads BCD or
  boot.sdi. The caller frees *Buffer.
**/
STATIC
EFI_STATUS
J715AppReadFile (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CHAR16             *Path,
  OUT UINT8              **Buffer,
  OUT UINTN              *Size
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File;
  EFI_FILE_INFO      *Info;
  UINTN              InfoSize;
  UINTN              Read;

  *Buffer = NULL;
  *Size   = 0;
  Status  = Root->Open (Root, &File, Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  InfoSize = 0;
  Info     = NULL;
  Status   = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, NULL);
  if (Status == EFI_BUFFER_TOO_SMALL) {
    Info = AllocatePool (InfoSize);
    if (Info == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    } else {
      Status = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info);
    }
  }

  if (!EFI_ERROR (Status) && (Info == NULL)) {
    Status = EFI_DEVICE_ERROR;
  }

  if (!EFI_ERROR (Status) && ((Info->Attribute & EFI_FILE_DIRECTORY) != 0)) {
    Status = EFI_INVALID_PARAMETER;
  }

  if (!EFI_ERROR (Status)) {
    *Size   = (UINTN)Info->FileSize;
    *Buffer = AllocatePool (*Size + 1);
    if (*Buffer == NULL) {
      Status = EFI_OUT_OF_RESOURCES;
    } else {
      //
      // Ask for one byte more than the size: a correct driver returns exactly
      // FileSize bytes and stops at end of file.
      //
      Read   = *Size + 1;
      Status = File->Read (File, &Read, *Buffer);
      if (!EFI_ERROR (Status) && (Read != *Size)) {
        Status = EFI_VOLUME_CORRUPTED;
      }
    }
  }

  if (EFI_ERROR (Status) && (*Buffer != NULL)) {
    FreePool (*Buffer);
    *Buffer = NULL;
  }

  if (Info != NULL) {
    FreePool (Info);
  }

  File->Close (File);
  return Status;
}

STATIC
BOOLEAN
J715AppPathIs (
  IN CONST CHAR16  *Path,
  IN CONST CHAR16  *Expected
  )
{
  while ((*Path != L'\0') && (CharToUpper (*Path) == CharToUpper (*Expected))) {
    Path++;
    Expected++;
  }

  return (BOOLEAN)(*Path == L'\0' && *Expected == L'\0');
}

STATIC
VOID
J715AppRamDiskChecks (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *LoadedImage;
  EFI_DEVICE_PATH_PROTOCOL         *DevicePath;
  EFI_DEVICE_PATH_PROTOCOL         *Node;
  MEDIA_RAM_DISK_DEVICE_PATH       *RamDisk;
  HARDDRIVE_DEVICE_PATH            *HardDrive;
  FILEPATH_DEVICE_PATH             *FileNode;
  CHAR16                           *Text;
  EFI_BLOCK_IO_PROTOCOL            *BlockIo;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  UINT8                            *Buffer;
  UINTN                            Size;
  UINTN                            Index;
  UINT64                           Start;
  UINT64                           End;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&LoadedImage);
  if (EFI_ERROR (Status) || (LoadedImage == NULL) || (LoadedImage->DeviceHandle == NULL)) {
    J715AppRamDiskFail (J715_RDK_FAIL_DEVICE_PATH, L"loaded image has no device handle");
    return;
  }

  //
  // Where BDS loaded us from: the RAM disk (VirtualDisk) node, then the GPT
  // partition PartitionDxe produced, exactly the path Windows media will take.
  //
  RamDisk    = NULL;
  HardDrive  = NULL;
  DevicePath = DevicePathFromHandle (LoadedImage->DeviceHandle);
  for (Node = DevicePath; (Node != NULL) && !IsDevicePathEnd (Node); Node = NextDevicePathNode (Node)) {
    if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) && (DevicePathSubType (Node) == MEDIA_RAM_DISK_DP)) {
      RamDisk = (MEDIA_RAM_DISK_DEVICE_PATH *)Node;
    } else if ((DevicePathType (Node) == MEDIA_DEVICE_PATH) && (DevicePathSubType (Node) == MEDIA_HARDDRIVE_DP)) {
      HardDrive = (HARDDRIVE_DEVICE_PATH *)Node;
    }
  }

  Text = (DevicePath != NULL) ? ConvertDevicePathToText (DevicePath, FALSE, FALSE) : NULL;
  Print (L"  Boot device: %s\r\n", (Text != NULL) ? Text : L"(no device path)");
  if (Text != NULL) {
    FreePool (Text);
  }

  if (RamDisk != NULL) {
    Start                = RamDisk->StartingAddr[0] | LShiftU64 (RamDisk->StartingAddr[1], 32);
    End                  = RamDisk->EndingAddr[0] | LShiftU64 (RamDisk->EndingAddr[1], 32);
    mRecord->RamDiskBase = Start;
    mRecord->RamDiskSize = End - Start + 1;
  }

  if ((RamDisk == NULL) || !CompareGuid (&RamDisk->TypeGuid, &gEfiVirtualDiskGuid) ||
      (HardDrive == NULL) || (HardDrive->PartitionNumber != 1) ||
      (HardDrive->MBRType != MBR_TYPE_EFI_PARTITION_TABLE_HEADER) ||
      (HardDrive->SignatureType != SIGNATURE_TYPE_GUID))
  {
    J715AppRamDiskFail (J715_RDK_FAIL_DEVICE_PATH, L"boot device is not VirtualDisk/HD(1,GPT)");
  }

  FileNode = (FILEPATH_DEVICE_PATH *)LoadedImage->FilePath;
  if ((FileNode == NULL) || (DevicePathType (&FileNode->Header) != MEDIA_DEVICE_PATH) ||
      (DevicePathSubType (&FileNode->Header) != MEDIA_FILEPATH_DP) ||
      !J715AppPathIs (FileNode->PathName, L"\\EFI\\BOOT\\BOOTAA64.EFI"))
  {
    J715AppRamDiskFail (J715_RDK_FAIL_FILE_PATH, L"image file path is not \\EFI\\BOOT\\BOOTAA64.EFI");
    FileNode = NULL;
  }

  //
  // The partition's Block I/O: LBA 0 of partition 1 is the FAT32 boot sector.
  //
  Status = gBS->HandleProtocol (LoadedImage->DeviceHandle, &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
  if (EFI_ERROR (Status) || (BlockIo->Media->BlockSize != 512)) {
    J715AppRamDiskFail (J715_RDK_FAIL_BLOCK_IO, L"partition Block I/O (512-byte blocks)");
  } else {
    Buffer = AllocatePool (512);
    Status = (Buffer == NULL) ? EFI_OUT_OF_RESOURCES :
             BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, 512, Buffer);
    if (EFI_ERROR (Status) || (Buffer[510] != 0x55) || (Buffer[511] != 0xAA) ||
        (CompareMem (Buffer + 82, "FAT32   ", 8) != 0))
    {
      J715AppRamDiskFail (J715_RDK_FAIL_BLOCK_IO, L"partition LBA 0 is not a FAT32 boot sector");
    } else {
      Print (L"  Partition 1: %lu blocks of 512 bytes, LBA 0 = FAT32 boot sector\r\n",
             BlockIo->Media->LastBlock + 1);
    }

    if (Buffer != NULL) {
      FreePool (Buffer);
    }
  }

  Status = gBS->HandleProtocol (LoadedImage->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (!EFI_ERROR (Status)) {
    Status = Fs->OpenVolume (Fs, &Root);
  }

  if (EFI_ERROR (Status)) {
    J715AppRamDiskFail (J715_RDK_FAIL_VOLUME, L"SimpleFileSystem OpenVolume");
    return;
  }

  //
  // A file that spans several clusters: the FAT chain has to be right.
  //
  Status = J715AppReadFile (Root, L"\\J715\\MARKER.BIN", &Buffer, &Size);
  if (!EFI_ERROR (Status)) {
    for (Index = 0; (Index < Size) && (Buffer[Index] == (UINT8)(Index * 31 + 7)); Index++) {
    }

    mRecord->MarkerBytes = (UINT32)Index;
    FreePool (Buffer);
  }

  if (EFI_ERROR (Status) || (Size != J715_RDK_MARKER_SIZE) || (mRecord->MarkerBytes != J715_RDK_MARKER_SIZE)) {
    J715AppRamDiskFail (J715_RDK_FAIL_MARKER, L"\\J715\\MARKER.BIN size or contents");
  }

  //
  // Our own file, as the file system (not LoadImage) sees it.
  //
  Status = J715AppReadFile (Root, L"\\EFI\\BOOT\\BOOTAA64.EFI", &Buffer, &Size);
  if (!EFI_ERROR (Status)) {
    mRecord->BootFileSize = (UINT32)Size;
    if ((Size < 2) || (Buffer[0] != 'M') || (Buffer[1] != 'Z')) {
      Status = EFI_VOLUME_CORRUPTED;
    }

    FreePool (Buffer);
  }

  if (EFI_ERROR (Status)) {
    J715AppRamDiskFail (J715_RDK_FAIL_SELF_FILE, L"\\EFI\\BOOT\\BOOTAA64.EFI through the file system");
  }

  Root->Close (Root);
  Print (L"  RAM disk 0x%lx (%lu MiB); \\EFI\\BOOT\\BOOTAA64.EFI %u bytes; \\J715\\MARKER.BIN %u/%u bytes match\r\n",
         mRecord->RamDiskBase, RShiftU64 (mRecord->RamDiskSize, 20), mRecord->BootFileSize,
         mRecord->MarkerBytes, J715_RDK_MARKER_SIZE);
}

#endif

EFI_STATUS
EFIAPI
J715BdsSmokeAppEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINTN  Waited;

  mRecord = (volatile J715_SMOKE_RECORD *)(UINTN)(FixedPcdGet64 (PcdBootArgsPointer) + J715_SMOKE_RECORD_OFFSET);

  //
  // The driver's record header must already be there; only the BDS
  // extension belongs to the app.
  //
  if (mRecord->Magic != J715_DXE_SMOKE_MAGIC) {
    Print (L"J715 BDS SMOKE: FAIL (no DXE smoke record)\r\n");
    return EFI_NOT_READY;
  }

  mRecord->BdsMagic    = J715_BDS_SMOKE_MAGIC;
  mRecord->BdsFailures = 0;
#if defined (J715_RAMDISK_BOOT_APP)
  mRecord->RamDiskMagic    = J715_RAMDISK_SMOKE_MAGIC;
  mRecord->RamDiskFailures = 0;
  J715AppFlush ();

  Print (L"\r\nJ715 RAM DISK SMOKE: \\EFI\\BOOT\\BOOTAA64.EFI started by the BDS boot manager\r\n");
  Print (L"  (BootNext -> RamDiskDxe -> PartitionDxe GPT -> FAT32 -> LoadImage + StartImage)\r\n");
#else
  J715AppFlush ();

  Print (L"\r\nJ715 BDS SMOKE: EFI application started by the BDS boot manager\r\n");
  Print (L"  (BdsDxe -> EfiBootManagerBoot -> LoadImage + StartImage from the firmware volume)\r\n");
#endif

  //
  // BDS waits its 3 s boot timeout first, so the driver's 2 s timer window
  // has normally closed by now. Allow a little longer before calling it.
  //
  for (Waited = 0; (mRecord->Stage < J715_STAGE_TIMER) && (Waited < J715_APP_TIMER_WAIT_US); Waited += 10000) {
    gBS->Stall (10000);
  }

  if (mRecord->Stage < J715_STAGE_TIMER) {
    J715AppFail (J715_BDS_FAIL_TIMER_STAGE, L"DXE smoke driver never reached the timer stage");
  }

  J715AppSetStage (J715_STAGE_APP_ENTRY);

#if defined (J715_RAMDISK_BOOT_APP)
  //
  // Before WaitForEvent: these need no timer interrupts, so the emulator
  // can check them too.
  //
  J715AppRamDiskChecks (ImageHandle);
  J715AppSetStage (J715_STAGE_APP_RAMDISK);
#endif

  J715AppCheckServices (ImageHandle);
  J715AppSetStage (J715_STAGE_APP_SERVICES);

  J715AppCensus ();
  J715AppSetStage (J715_STAGE_APP_CENSUS);

#if defined (J715_RAMDISK_BOOT_APP)
  if ((mRecord->BdsFailures != 0) || (mRecord->RamDiskFailures != 0)) {
    Print (L"\r\nJ715 RAM DISK SMOKE: FAIL (RAM disk checks 0x%lx, service checks 0x%lx)\r\n",
           mRecord->RamDiskFailures, mRecord->BdsFailures);
  } else {
    Print (L"\r\nJ715 RAM DISK SMOKE: PASS (RAM disk, GPT, FAT32, \\EFI\\BOOT\\BOOTAA64.EFI, Boot Services)\r\n");
  }
#else
  if (mRecord->BdsFailures != 0) {
    Print (L"\r\nJ715 BDS SMOKE: FAIL (checks 0x%lx)\r\n", mRecord->BdsFailures);
  } else {
    Print (L"\r\nJ715 BDS SMOKE: PASS (BDS boot manager, EFI application, Boot Services, memory map)\r\n");
  }
#endif

  Print (L"Powering the guest off in 8 seconds; Aura returns to macOS.\r\n");
  gBS->Stall (J715_APP_RESULT_STALL);

  //
  // Stage PASS means "the app finished"; the failure bits decide the verdict.
  //
  J715AppSetStage (J715_STAGE_PASS);
  gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
  CpuDeadLoop ();
  return EFI_SUCCESS;
}
