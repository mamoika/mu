/** @file
  Telemetry record shared by J715DxeSmokeDxe, J715BdsSmokeApp and Aura
  (src/hv/windows/hv_j715_mu_dxe_smoke.c, struct j715_dxe_record). Keep all
  three in step: Aura reads this layout back after the guest powers off.

  The record lives in the boot_args page that MemoryInitPeiLib reserves, at
  PcdBootArgsPointer + J715_SMOKE_RECORD_OFFSET, past the copied boot_args.

  Stages, in the order they are reached:

    0x20  J715DxeSmokeDxe dispatched by the DXE core
    0x30  GraphicsConsole bound to the SimpleFb GOP and printed on the panel
    0x40  periodic timer event fired: AIC3 + architectural timer delivery
          (DXE smoke: then PASS; BDS smoke: control continues into BDS)
    0x50  J715BdsSmokeApp entered: BDS boot manager LoadImage + StartImage
    0x51  Boot Services, memory map and WaitForEvent checks done
    0x52  Block I/O, Simple File System and ACPI census done
    0x5a  PASS, about to request PSCI SYSTEM_OFF through ResetSystem

  Copyright (c) 2026 Aurora Silicon
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef J715_SMOKE_RECORD_H_
#define J715_SMOKE_RECORD_H_

#define J715_SMOKE_RECORD_OFFSET  0x2000
#define J715_DXE_SMOKE_MAGIC      0x314558443531374AULL     // "J715DXE1"
#define J715_BDS_SMOKE_MAGIC      0x315344423531374AULL     // "J715BDS1"
#define J715_RAMDISK_SMOKE_MAGIC  0x314B44523531374AULL     // "J715RDK1"
#define J715_EBS_SMOKE_MAGIC      0x315342453531374AULL     // "J715EBS1"

//
// J715_SMOKE_RECORD.Profile, set by the DXE smoke driver from its build
// defines, so Aura knows which extensions it must find. 0 = DXE-only image
// (and every image built before this field existed).
//
#define J715_PROFILE_BDS      BIT0
#define J715_PROFILE_RAMDISK  BIT1
#define J715_PROFILE_EBS      BIT2
#define J715_PROFILE_WBM      BIT3   // original Windows Boot Manager as BOOTAA64.EFI

//
// WBM smoke ("J715WBM1"): bootmgr never powers the guest off, so the DXE
// driver observes it (LoadImage, ConOut, ExitBootServices) and Aura judges
// at its deadline, then returns to macOS as for every other failure.
//
#define J715_WBM_SMOKE_MAGIC  0x314D42573531374AULL
#define J715_WBM_TEXT_SIZE    64

#define J715_STAGE_ENTRY        0x20
#define J715_STAGE_CONSOLE      0x30
#define J715_STAGE_TIMER        0x40
#define J715_STAGE_APP_ENTRY    0x50
#define J715_STAGE_APP_SERVICES 0x51
#define J715_STAGE_APP_CENSUS   0x52
#define J715_STAGE_APP_RAMDISK  0x53
//
// J715EbsSmokeApp (\EFI\BOOT\BOOTAA64.EFI of the EBS smoke image).
//
#define J715_STAGE_EBS_ENTRY      0x60    // app started, Boot Services checks
#define J715_STAGE_EBS_CALL       0x61    // final memory map read, calling ExitBootServices
#define J715_STAGE_EBS_DONE       0x62    // ExitBootServices returned EFI_SUCCESS
#define J715_STAGE_EBS_RT         0x63    // runtime services after EBS checked
#define J715_STAGE_EBS_SVAM       0x64    // SetVirtualAddressMap returned
#define J715_STAGE_EBS_RT_VIRTUAL 0x65    // runtime services after SVAM checked
#define J715_STAGE_PASS         0x5a

//
// J715_SMOKE_RECORD.BdsFailures: one bit per failed J715BdsSmokeApp check.
//
#define J715_BDS_FAIL_TABLE_HEADERS  BIT0     // gST/gBS/gRT signature
#define J715_BDS_FAIL_POOL           BIT1     // AllocatePool/FreePool
#define J715_BDS_FAIL_PAGES          BIT2     // AllocatePages/FreePages
#define J715_BDS_FAIL_MEMORY_MAP     BIT3     // GetMemoryMap or its contents
#define J715_BDS_FAIL_WAIT_EVENT     BIT4     // CreateEvent/SetTimer/WaitForEvent
#define J715_BDS_FAIL_LOADED_IMAGE   BIT5     // own EFI_LOADED_IMAGE_PROTOCOL
#define J715_BDS_FAIL_ACPI           BIT6     // no ACPI 2.0 RSDP/XSDT
#define J715_BDS_FAIL_TIMER_STAGE    BIT7     // driver never reached stage 0x40

//
// J715_SMOKE_RECORD.RamDiskFailures: one bit per failed RAM disk check of the
// \EFI\BOOT\BOOTAA64.EFI build of the app (J715RamDiskBootApp).
//
#define J715_RDK_FAIL_DEVICE_PATH  BIT0     // not booted from VirtualDisk/HD(1,GPT)
#define J715_RDK_FAIL_FILE_PATH    BIT1     // FilePath is not \EFI\BOOT\BOOTAA64.EFI
#define J715_RDK_FAIL_BLOCK_IO     BIT2     // partition Block I/O or LBA 0 contents
#define J715_RDK_FAIL_VOLUME       BIT3     // SimpleFileSystem OpenVolume
#define J715_RDK_FAIL_MARKER       BIT4     // \J715\MARKER.BIN size or contents
#define J715_RDK_FAIL_SELF_FILE    BIT5     // own file through the file system

//
// \J715\MARKER.BIN: J715_RDK_MARKER_SIZE bytes, byte i = (UINT8)(i * 31 + 7).
// Larger than eight 512-byte clusters, so reading it walks a FAT chain.
// Tools/j715-ramdisk-smoke.py writes the same bytes.
//
#define J715_RDK_MARKER_SIZE  4100

//
// J715_SMOKE_RECORD.EbsFailures.
//
#define J715_EBS_FAIL_GETTIME_BOOT     BIT0   // GetTime before EBS
#define J715_EBS_FAIL_MEMORY_MAP       BIT1   // map read / no EFI_MEMORY_RUNTIME descriptor
#define J715_EBS_FAIL_EXIT             BIT2   // ExitBootServices never succeeded
#define J715_EBS_FAIL_GETTIME_RUNTIME  BIT3   // GetTime after EBS
#define J715_EBS_FAIL_SVAM             BIT4   // SetVirtualAddressMap
#define J715_EBS_FAIL_GETTIME_VIRTUAL  BIT5   // GetTime after SVAM
#define J715_EBS_FAIL_TIMER_STAGE      BIT6   // DXE driver never reached stage 0x40

#pragma pack(1)
typedef struct {
  UINT64    Magic;              // J715_DXE_SMOKE_MAGIC
  UINT64    Stage;
  UINT64    TimerTicks;         // ticks in the 2 s window (driver)
  UINT64    GopBase;
  UINT32    Width;
  UINT32    Height;
  UINT32    Columns;
  UINT32    Rows;
  //
  // BDS smoke extension, written only by J715BdsSmokeApp.
  //
  UINT64    BdsMagic;           // J715_BDS_SMOKE_MAGIC once the app ran
  UINT64    BdsFailures;        // J715_BDS_FAIL_* bits, 0 = all checks passed
  UINT64    ImageBase;          // where LoadImage placed the app
  UINT64    ConventionalPages;  // EfiConventionalMemory pages in the memory map
  UINT32    MemoryMapEntries;
  UINT32    BlockIoHandles;
  UINT32    FileSystemHandles;
  UINT32    AcpiTables;         // XSDT entries
  UINT32    WaitEventMs;        // measured WaitForEvent of a 100 ms timer
  UINT32    Profile;            // J715_PROFILE_* (driver)
  //
  // RAM disk smoke extension, written only by J715RamDiskBootApp.
  //
  UINT64    RamDiskMagic;       // J715_RAMDISK_SMOKE_MAGIC once BOOTAA64.EFI ran
  UINT64    RamDiskFailures;    // J715_RDK_FAIL_* bits
  UINT64    RamDiskBase;        // RAM disk node of the boot device path
  UINT64    RamDiskSize;
  UINT32    BootFileSize;       // \EFI\BOOT\BOOTAA64.EFI as the file system reports it
  UINT32    MarkerBytes;        // marker bytes read and matched
  //
  // ExitBootServices + Runtime Services extension, written only by
  // J715EbsSmokeApp. After EBS these are plain stores plus a cache clean.
  //
  UINT64    EbsMagic;           // J715_EBS_SMOKE_MAGIC
  UINT64    EbsFailures;        // J715_EBS_FAIL_* bits
  UINT64    RuntimePages;       // pages in EFI_MEMORY_RUNTIME descriptors
  UINT64    StatusGetTimeBoot;  // EFI_STATUS of each call, in call order
  UINT64    StatusExit;
  UINT64    StatusGetTimeRuntime;
  UINT64    StatusGetVariableRuntime;   // informational: RAM-only variable store
  UINT64    StatusSvam;
  UINT64    StatusGetTimeVirtual;
  UINT64    RtcStamp;           // GetTime after SVAM as YYYYMMDDhhmmss
  UINT32    EbsAttempts;        // ExitBootServices calls until success
  UINT32    RuntimeDescriptors;
  UINT32    PostEbsMs;          // EBS -> shutdown, architectural counter
  UINT32    ResetVia;           // 1 = ResetSystem returned, direct PSCI SYSTEM_OFF used
  //
  // WBM extension (driver, J715_WBM_SMOKE), offset 240.
  //
  UINT64    WbmMagic;           // J715_WBM_SMOKE_MAGIC
  UINT32    Heartbeat;          // 10 ms ticks since the timer stage (firmware alive)
  UINT32    LoadedImages;       // LoadImage calls after the driver started
  UINT64    BootImageBase;      // \EFI\BOOT\BOOTAA64.EFI as loaded
  UINT64    BootImageSize;
  UINT32    BootImageStamp;     // PE TimeDateStamp
  UINT32    BootImageMachine;   // PE Machine (0xAA64)
  UINT32    BootImageLoads;     // times BOOTAA64.EFI was loaded
  UINT32    ImagesAfterBoot;    // images loaded by BOOTAA64.EFI (winload, ...)
  UINT32    TextWrites;         // ConOut OutputString calls after BOOTAA64.EFI loaded
  UINT32    EbsSignaled;        // ExitBootServices reached (by bootmgr/winload)
  UINT32    GopSetModes;        // GOP SetMode calls after BOOTAA64.EFI loaded
  UINT32    HeartbeatAtBoot;    // Heartbeat when BOOTAA64.EFI was loaded
  CHAR8     LastText[J715_WBM_TEXT_SIZE]; // last ConOut text, ASCII-folded
} J715_SMOKE_RECORD;
#pragma pack()

#endif
