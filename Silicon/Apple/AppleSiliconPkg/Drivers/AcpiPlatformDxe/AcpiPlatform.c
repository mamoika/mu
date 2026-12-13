/** @file
 * Copyright (c) 2023, amarioguy (AppleWOA authors).
 * 
 * Module Name:
 *  AcpiPlatformDxe.c
 * 
 * Abstract:
 *  ACPI platform driver. Installs ACPI tables for the platform (device specific and SoC general)
 *  Based off the sample driver in MdeModulePkg.
 * 
 * Environment:
 *  UEFI Driver Execution Environment (DXE)/UEFI boot services
 * 
 * License:
 *  Copyright (c) 2026 Aurora Silicon
 *  SPDX-License-Identifier: BSD-2-Clause-Patent OR MIT
 * 
**/

#include <PiDxe.h>

#include <Protocol/AcpiTable.h>
#include <Protocol/FirmwareVolume2.h>

#include <Library/BaseLib.h>
#include <Library/ArmHvcLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/AppleDTLib.h>
#include <Library/AmlLib/AmlLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>

#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/Acpi63.h>
#include <IndustryStandard/WirelessHandoff.h>
#include <Drivers/NtasiMadtTrim.h>
#include <IndustryStandard/WirelessHandoff.h>
#include <IndustryStandard/GpuBackingPool.h>
#include <IndustryStandard/AuraN1Handoff.h>
#include <Library/IoLib.h>
#include <Drivers/AppleAnsHardware.h>
//
// Moved out of this directory on 2026-07-30 so AppleNANDStorageDxe can share
// the one copy instead of a second module growing its own PMGR resolution.
// AppleAnsPmgrDomain.h is the EDK2-side wrapper; it includes the
// dependency-free arithmetic header the host test compiles verbatim.
//
#include <Drivers/AppleAnsPmgrDomain.h>
#include <Drivers/NtasiMemoryMapDump.h>
#include "AuraG17GpuDevice.h"
#include "AuraJ813DisplayDevice.h"
#include "AuraJ516cGpuDevice.h"
#include "AuraJ313GpuDevice.h"
#include "AuraUsbAcpiPublisher.h"

#include <AuroraNv2Ctl.h>

#define APPLE_ANS_ACPI_OEM_ID        "NTASP "

STATIC
VOID
AppleAcpiStripMadtGicMsiFrames (
  IN OUT EFI_ACPI_DESCRIPTION_HEADER  *Table,
  IN OUT UINTN                        *TableSize
  )
{
  UINT8   *Bytes;
  UINTN   ReadOff;
  UINTN   WriteOff;
  UINTN   OrigLen;
  UINT32  Removed = 0;

  if (Table == NULL || TableSize == NULL || *TableSize < sizeof (EFI_ACPI_6_3_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER)) {
    return;
  }

  Bytes    = (UINT8 *)Table;
  OrigLen  = *TableSize;
  ReadOff  = sizeof (EFI_ACPI_6_3_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER);
  WriteOff = ReadOff;

  while (ReadOff + 2 <= OrigLen) {
    UINT8  Type = Bytes[ReadOff];
    UINT8  Len  = Bytes[ReadOff + 1];
    if (Len < 2 || ReadOff + Len > OrigLen) {
      return;
    }
    if (Type == EFI_ACPI_6_3_GIC_MSI_FRAME) {
      Removed++;
    } else {
      if (WriteOff != ReadOff) {
        CopyMem (Bytes + WriteOff, Bytes + ReadOff, Len);
      }
      WriteOff += Len;
    }
    ReadOff += Len;
  }

  if (Removed > 0) {
    Table->Length = (UINT32)WriteOff;
    *TableSize    = WriteOff;
    DEBUG ((
      DEBUG_ERROR,
      "AcpiPlatformEntryPoint: bare-metal EL1 -> stripped %u GICv2m MADT subtable(s) (len %u -> %u)\n",
      Removed,
      (UINT32)OrigLen,
      (UINT32)WriteOff
      ));
  }
}

STATIC
BOOLEAN
AuroraNv2IsArmed (
  VOID
  )
{
  ARM_HVC_ARGS  Call;

  ZeroMem (&Call, sizeof (Call));
  Call.Arg0 = AURORA_NV2_CTL_MAGIC;
  Call.Arg1 = AURORA_NV2_CTL_OP_QUERY;
  ArmCallHvc (&Call);
  return (Call.Arg0 == AURORA_NV2_CTL_ACK) &&
         ((Call.Arg1 & AURORA_NV2_CTL_CAP_ARMED) != 0ULL);
}
#include "AcpiPlatformInternal.h"

//
// ACPI 6.4 s6.2.5 device-properties UUID, daffd814-6eba-4d8c-8a91-bc9bbf4aa301.
//
CONST EFI_GUID  gAppleAnsDsdPropertiesGuid = {
  0xdaffd814, 0x6eba, 0x4d8c,
  { 0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01 }
};

EFI_STATUS
AppleAnsAddMemoryResource (
  IN AML_OBJECT_NODE_HANDLE  CrsNode,
  IN UINT64                  Base,
  IN UINT64                  Length
  )
{
  if ((Length == 0) || (Base > MAX_UINT64 - (Length - 1))) {
    return EFI_INVALID_PARAMETER;
  }

  return AmlCodeGenRdQWordMemory (
           TRUE,                       // ResourceConsumer
           TRUE,                       // PosDecode
           TRUE,                       // MinFixed
           TRUE,                       // MaxFixed
           AmlMemoryNonCacheable,
           TRUE,                       // ReadWrite
           0,
           Base,
           Base + Length - 1,
           0,
           Length,
           0,
           NULL,
           AmlAddressRangeMemory,
           TRUE,
           CrsNode,
           NULL
           );
}


/**
  Locate the first Firmware Volume instance that contains the given ACPI table
  storage file GUID.

  @param  TableStorageFileGuid  GUID of the FFS file holding ACPI tables
  @param  Instance              Return pointer to the matching FV protocol

  @return EFI_SUCCESS           The matching FV instance was located.
  @return EFI_NOT_FOUND         No FV contained the requested storage file.
  @return EFI_OUT_OF_RESOURCES  Not enough resources to enumerate FVs.

**/
STATIC
EFI_STATUS
LocateFvInstanceWithTables (
  IN  CONST EFI_GUID                 *TableStorageFileGuid,
  OUT EFI_FIRMWARE_VOLUME2_PROTOCOL  **Instance
  )
{
  EFI_STATUS                     Status;
  EFI_HANDLE                     *HandleBuffer;
  UINTN                          NumberOfHandles;
  EFI_FV_FILETYPE                FileType;
  UINT32                         FvStatus;
  EFI_FV_FILE_ATTRIBUTES         Attributes;
  UINTN                          Size;
  UINTN                          Index;
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *FvInstance;

  FvStatus = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiFirmwareVolume2ProtocolGuid,
                  NULL,
                  &NumberOfHandles,
                  &HandleBuffer
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < NumberOfHandles; Index++) {
    Status = gBS->HandleProtocol (
                    HandleBuffer[Index],
                    &gEfiFirmwareVolume2ProtocolGuid,
                    (VOID **)&FvInstance
                    );
    ASSERT_EFI_ERROR (Status);

    Status = FvInstance->ReadFile (
                           FvInstance,
                           TableStorageFileGuid,
                           NULL,
                           &Size,
                           &FileType,
                           &Attributes,
                           &FvStatus
                           );
    if (Status == EFI_SUCCESS) {
      *Instance = FvInstance;
      break;
    }
  }

  gBS->FreePool (HandleBuffer);

  return Status;
}

/**
  This function calculates and updates an UINT8 checksum.

  @param  Buffer          Pointer to buffer to checksum
  @param  Size            Number of bytes to checksum

**/
VOID
AppleAcpiPlatformChecksum (
  IN UINT8  *Buffer,
  IN UINTN  Size
  )
{
  UINTN  ChecksumOffset;

  ChecksumOffset = OFFSET_OF (EFI_ACPI_DESCRIPTION_HEADER, Checksum);

  //
  // Set checksum to 0 first
  //
  Buffer[ChecksumOffset] = 0;

  //
  // Update checksum value
  //
  Buffer[ChecksumOffset] = CalculateCheckSum8 (Buffer, Size);
}

//
// -------------------------------------------------------------------------
// MADT trimming
// -------------------------------------------------------------------------
//
// The SoC packages' MADT is sized to the die; a binned machine has fewer cores
// than that. Publishing a GICC for a core that is not there makes Windows issue
// PSCI CPU_ON for it and answer the failure with SYSTEM_RESET.
//
// The arithmetic and the table surgery live in Include/Drivers/NtasiMadtTrim.h
// so they can be tested without an ADT (Tests/test_madt_adt_trim.c). All that
// is left here is the ADT lookup itself.
//

//
// PcdCoreCount is the die's core count and therefore an upper bound on the ADT
// index. Scanning a little past it costs nothing and absorbs a machine whose
// ADT numbers its cores less densely than we assume.
//
#define APPLE_ADT_CPU_SCAN_LIMIT(CoreCount)  ((CoreCount) + 8)

/**
  Whether the live ADT lists this core.

  @param[in] Id       The core, as decomposed from a GICC's MPIDR.
  @param[in] Context  Unused.

  @retval NTASI_MADT_TRUE   The ADT has a /cpus/cpuN node naming this core.
  @retval NTASI_MADT_FALSE  It does not.
**/
STATIC
NTASI_MADT_BOOL
AppleAcpiAdtHasCpu (
  IN NTASI_MADT_CPU_ID  Id,
  IN VOID               *Context
  )
{
  UINTN  Index;

  (VOID)Context;

  for (Index = 0; Index < APPLE_ADT_CPU_SCAN_LIMIT (PcdGet32 (PcdCoreCount)); Index++) {
    CHAR8      NodeName[24];
    dt_node_t  *Node;
    UINTN      PropSize;
    UINT32     *Reg;

    AsciiSPrint (NodeName, ARRAY_SIZE (NodeName), "/cpus/cpu%d", Index);
    Node = dt_get (NodeName);
    if (Node == NULL) {
      //
      // A hole is ordinary: m1n1's run_guest.py deletes /cpus/cpuN outright for
      // every core not passed to -C, so a single-core hypervisor boot leaves
      // only cpu0. Keep scanning rather than stopping at the first gap.
      //
      continue;
    }

    Reg = (UINT32 *)dt_node_prop (Node, "reg", &PropSize);
    if ((Reg == NULL) || (PropSize < sizeof (UINT32))) {
      continue;
    }

    if (NtasiMadtCpuIdEquals (NtasiMadtCpuIdFromAdtReg (*Reg), Id)) {
      return NTASI_MADT_TRUE;
    }
  }

  return NTASI_MADT_FALSE;
}

/**
  Cut the MADT down to the cores this unit actually has.

  Does nothing when the ADT is unavailable, on the principle that a table sized
  to the die is a better failure than an empty one.

  @param[in,out] Table      The MADT.
  @param[in,out] TableSize  Its length; updated on return.
**/
STATIC
VOID
AppleAcpiTrimMadtToAdt (
  IN OUT EFI_ACPI_DESCRIPTION_HEADER  *Table,
  IN OUT UINTN                        *TableSize
  )
{
  NTASI_MADT_TRIM_RESULT  Result;
  NTASI_MADT_U64          Size = (NTASI_MADT_U64)*TableSize;

  if (dt_get ("/cpus") == NULL) {
    DEBUG ((DEBUG_WARN, "%a: no /cpus in the ADT; publishing the die-sized MADT\n",
            __FUNCTION__));
    return;
  }

  Result = NtasiMadtTrim ((NTASI_MADT_U8 *)Table, &Size, AppleAcpiAdtHasCpu, NULL);

  if (!Result.Rewritten) {
    if (Result.Dropped != 0) {
      DEBUG ((DEBUG_ERROR, "%a: %d CPU(s) absent from the ADT but none matched; "
              "keeping the die-sized MADT\n", __FUNCTION__, Result.Dropped));
    }

    return;
  }

  *TableSize = (UINTN)Size;
  DEBUG ((DEBUG_ERROR, "%a: MADT trimmed to %d CPU(s), %d absent from the ADT\n",
          __FUNCTION__, Result.Kept, Result.Dropped));
}

// EFI_STATUS AcpiPlatformInstallMadtTable(VOID) {
//   //
//   // We need to install an MADT - we can use the same table regardless of
//   // whether we're using a vGIC or not.
//   //
  
//   return EFI_UNSUPPORTED;
// }

STATIC
EFI_STATUS
AppleApplyUsbDisabledPolicy (
  IN OUT EFI_ACPI_COMMON_HEADER  **Table
  )
{
  EFI_ACPI_DESCRIPTION_HEADER  *Header = (EFI_ACPI_DESCRIPTION_HEADER *)*Table;
  EFI_ACPI_DESCRIPTION_HEADER  *Updated = NULL;
  AML_ROOT_NODE_HANDLE          Root = NULL;
  AML_NODE_HANDLE               Policy = NULL;
  CONST VOID                   *Property;
  UINTN                        Length;
  UINT32                        Disabled;
  EFI_STATUS                    Status;

  // Board packages whose DSDT defines \_SB.AUSD opt in via PcdAppleUsbDisabledAcpiPolicy.
  if (!FixedPcdGetBool (PcdAppleUsbDisabledAcpiPolicy) ||
      (Header->Signature != SIGNATURE_32 ('D', 'S', 'D', 'T')))
  {
    return EFI_SUCCESS;
  }

  Property = dt_get_prop ("/chosen", "aura,windows-usb-disabled", &Length);
  if (Property != NULL) {
    if (Length != sizeof (Disabled)) {
      return EFI_COMPROMISED_DATA;
    }
    CopyMem (&Disabled, Property, sizeof (Disabled));
    if (Disabled != 1) {
      return EFI_COMPROMISED_DATA;
    }
  } else {
    Disabled = 0;
  }

  Status = AmlParseDefinitionBlock (Header, &Root);
  if (EFI_ERROR (Status)) {
    goto Done;
  }
  Status = AmlFindNode (Root, "\\_SB.AUSD", &Policy);
  if (EFI_ERROR (Status) || (Policy == NULL)) {
    Status = EFI_COMPROMISED_DATA;
    goto Done;
  }
  Status = AmlNameOpUpdateInteger ((AML_OBJECT_NODE_HANDLE)Policy, Disabled ? 1 : 0);
  if (EFI_ERROR (Status)) {
    goto Done;
  }
  {
    AML_NODE_HANDLE  X0Node = NULL;
    AML_NODE_HANDLE  X1Node = NULL;
    AML_NODE_HANDLE  X2Node = NULL;
    UINT64           X0En   = (!Disabled && (dt_get ("usb-drd0") != NULL)) ? 1 : 0;
    UINT64           X1En   = (!Disabled && (dt_get ("usb-drd1") != NULL)) ? 1 : 0;
    UINT64           X2En   = (!Disabled && (dt_get ("usb-drd2") != NULL)) ? 1 : 0;

    if (!EFI_ERROR (AmlFindNode (Root, "\\_SB.X0EN", &X0Node)) && (X0Node != NULL)) {
      Status = AmlNameOpUpdateInteger ((AML_OBJECT_NODE_HANDLE)X0Node, X0En);
      if (EFI_ERROR (Status)) {
        goto Done;
      }
    }
    if (!EFI_ERROR (AmlFindNode (Root, "\\_SB.X1EN", &X1Node)) && (X1Node != NULL)) {
      Status = AmlNameOpUpdateInteger ((AML_OBJECT_NODE_HANDLE)X1Node, X1En);
      if (EFI_ERROR (Status)) {
        goto Done;
      }
    }
    if (!EFI_ERROR (AmlFindNode (Root, "\\_SB.X2EN", &X2Node)) && (X2Node != NULL)) {
      Status = AmlNameOpUpdateInteger ((AML_OBJECT_NODE_HANDLE)X2Node, X2En);
      if (EFI_ERROR (Status)) {
        goto Done;
      }
    }
    Status = AmlSerializeDefinitionBlock (Root, &Updated);
    if (!EFI_ERROR (Status)) {
      gBS->FreePool (*Table);
      *Table  = (EFI_ACPI_COMMON_HEADER *)Updated;
      Updated = NULL;
      DEBUG ((
        DEBUG_INIT | DEBUG_INFO,
        "Aura USB: policy applied (AUSD=%u X0EN=%llu X1EN=%llu X2EN=%llu)\n",
        Disabled, X0En, X1En, X2En
        ));
    }
  }

Done:
  if (Updated != NULL) {
    gBS->FreePool (Updated);
  }
  if (Root != NULL) {
    AmlDeleteTree (Root);
  }
  return Status;
}

// The manual-DVFS owner SSDT is absent unless Aura explicitly transfers
// ownership. Legacy and malformed markers never enable it.
STATIC
BOOLEAN
AppleCpuFreqTableAdmitted (
  IN CONST EFI_ACPI_DESCRIPTION_HEADER  *Table,
  IN UINTN                              Size
  )
{
  CONST VOID  *Property;
  UINTN       Length;
  UINT32       Value;

  if (Size < sizeof (*Table)) {
    return FALSE;
  }
  if ((Table->Signature != SIGNATURE_32 ('S', 'S', 'D', 'T')) ||
      !FixedPcdGetBool (PcdAppleCpuFreqAcpiPolicy) ||
      (CompareMem ((CONST CHAR8 *)&Table->OemTableId + 4, "CPUF", 4) != 0))
  {
    return TRUE;
  }
  Property = dt_get_prop ("/chosen", "aura,windows-cpufreq-v1", &Length);
  if ((Property == NULL) || (Length != sizeof (Value))) {
    return FALSE;
  }
  CopyMem (&Value, Property, sizeof (Value));
  if (Value != 1) {
    return FALSE;
  }
  Property = dt_get_prop ("/chosen", "chip-id", &Length);
  if ((Property == NULL) || (Length != sizeof (Value))) {
    return FALSE;
  }
  CopyMem (&Value, Property, sizeof (Value));
  if (Value != FixedPcdGet32 (PcdAppleSocIdentifier)) {
    return FALSE;
  }
  DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura CPU frequency: SoC 0x%x manual ownership; publishing AURA8142\n", Value));
  return TRUE;
}

//
// TRUE when PEI published the wireless DART reservation HOB. It does so only
// after authenticating the NWH2 v2 descriptor, which Aura writes once it has
// powered apcie and armed its DART: the root complex behind PCI0 is up.
//
STATIC
BOOLEAN
ApplePcieHandoffPresent (
  VOID
  )
{
  STATIC CONST EFI_GUID                      HobGuid = NTASI_WIRELESS_DART_RESERVATION_HOB_GUID;
  VOID                                       *GuidHob;
  CONST NTASI_WIRELESS_DART_RESERVATION_HOB  *Reservation;

  GuidHob = GetFirstGuidHob (&HobGuid);
  if (GuidHob == NULL) {
    return FALSE;
  }
  Reservation = GET_GUID_HOB_DATA (GuidHob);
  return (GET_GUID_HOB_DATA_SIZE (GuidHob) >= sizeof (*Reservation)) &&
         (Reservation->Signature == NTASI_WIRELESS_DART_RESERVATION_HOB_SIGNATURE) &&
         (Reservation->Version == NTASI_WIRELESS_DART_RESERVATION_HOB_VERSION) &&
         (Reservation->StructureSize == sizeof (*Reservation));
}

//
// Boards that opt in via PcdApplePcieHandoffAcpiPolicy define \_SB.PCEN and
// gate PCI0's _STA on it. Set it from ApplePcieHandoffPresent().
//
STATIC
EFI_STATUS
AppleApplyPcieHandoffPolicy (
  IN OUT EFI_ACPI_COMMON_HEADER  **Table
  )
{
  EFI_ACPI_DESCRIPTION_HEADER  *Header  = (EFI_ACPI_DESCRIPTION_HEADER *)*Table;
  EFI_ACPI_DESCRIPTION_HEADER  *Updated = NULL;
  AML_ROOT_NODE_HANDLE         Root     = NULL;
  AML_NODE_HANDLE              Enable   = NULL;
  BOOLEAN                      Present;
  EFI_STATUS                   Status;

  if (!FixedPcdGetBool (PcdApplePcieHandoffAcpiPolicy) ||
      (Header->Signature != SIGNATURE_32 ('D', 'S', 'D', 'T')))
  {
    return EFI_SUCCESS;
  }

  Present = ApplePcieHandoffPresent ();
  Status  = AmlParseDefinitionBlock (Header, &Root);
  if (EFI_ERROR (Status)) {
    goto Done;
  }
  Status = AmlFindNode (Root, "\\_SB.PCEN", &Enable);
  if (EFI_ERROR (Status) || (Enable == NULL)) {
    Status = EFI_COMPROMISED_DATA;
    goto Done;
  }
  Status = AmlNameOpUpdateInteger ((AML_OBJECT_NODE_HANDLE)Enable, Present ? 1 : 0);
  if (EFI_ERROR (Status)) {
    goto Done;
  }
  Status = AmlSerializeDefinitionBlock (Root, &Updated);
  if (!EFI_ERROR (Status)) {
    gBS->FreePool (*Table);
    *Table  = (EFI_ACPI_COMMON_HEADER *)Updated;
    Updated = NULL;
    DEBUG ((
      DEBUG_INIT | DEBUG_INFO,
      "Aura PCIe: %a (PCEN=%u)\n",
      Present ? "handoff present; PCI0 published" : "no handoff from Aura this boot; PCI0 hidden",
      Present ? 1U : 0U
      ));
  }

Done:
  if (Updated != NULL) {
    gBS->FreePool (Updated);
  }
  if (Root != NULL) {
    AmlDeleteTree (Root);
  }
  return Status;
}

STATIC
BOOLEAN
AppleMcfgTableAdmitted (
  IN CONST EFI_ACPI_DESCRIPTION_HEADER  *Table,
  IN UINTN                              Size
  )
{
  if (Size < sizeof (*Table)) {
    return FALSE;
  }
  if ((Table->Signature != SIGNATURE_32 ('M', 'C', 'F', 'G')) ||
      !FixedPcdGetBool (PcdApplePcieHandoffAcpiPolicy))
  {
    return TRUE;
  }
  if (!ApplePcieHandoffPresent ()) {
    DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura PCIe: no handoff from Aura this boot; MCFG withheld\n"));
    return FALSE;
  }
  return TRUE;
}

STATIC
BOOLEAN
AppleMtpTableAdmitted (
  IN CONST EFI_ACPI_DESCRIPTION_HEADER  *Table,
  IN UINTN                              Size
  )
{
  CONST VOID  *Property;
  UINTN       Length;
  UINT32       Disabled;

  if (Size < sizeof (*Table)) {
    return FALSE;
  }
  if ((Table->Signature != SIGNATURE_32 ('S', 'S', 'D', 'T')) ||
      !FixedPcdGetBool (PcdAppleMtpAcpiPolicy) ||
      (CompareMem ((CONST CHAR8 *)&Table->OemTableId + 4, "MTP\0", 4) != 0))
  {
    return TRUE;
  }

  Property = dt_get_prop ("/chosen", "aura,windows-mtp-disabled", &Length);
  if (Property == NULL) {
    if (CompareMem (&Table->OemTableId, "J715MTP\0", 8) == 0) {
      DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura MTP: J715 handoff marker missing; MTP0 withheld\n"));
      return FALSE;
    }
    // Legacy m1n1 provides the established handoff without an Aura marker.
    return TRUE;
  }
  if (Length != sizeof (Disabled)) {
    DEBUG ((DEBUG_ERROR, "Aura MTP: malformed handoff policy; MTP0 withheld\n"));
    return FALSE;
  }
  CopyMem (&Disabled, Property, sizeof (Disabled));
  if (Disabled != 0) {
    DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura MTP: handoff unavailable (%u); MTP0 withheld\n", Disabled));
    return FALSE;
  }
  DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura MTP: prepared handoff; publishing MTP0\n"));
  return TRUE;
}

STATIC
BOOLEAN
AppleN1TableAdmitted (
  IN CONST EFI_ACPI_DESCRIPTION_HEADER  *Table,
  IN UINTN                              Size
  )
{
  CONST VOID             *Record;
  CONST VOID             *Property;
  UINTN                  Length;
  UINT32                  Chip;
  UINT32                  Board;
  struct aura_n1_reader   Reader = { NULL, AuraN1Read32 };
  int                     Result;

  if ((Size < sizeof (*Table)) ||
      (CompareMem (&Table->OemTableId, AURA_N1_ACPI_TABLE_ID, 8) != 0))
  {
    return TRUE;
  }

  if (!FixedPcdGetBool (PcdAppleN1BusHandoff)) {
    DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura N1: profile disabled; AURA8130 withheld\n"));
    return FALSE;
  }

  // Property lookup and byte validation happen before the first MMIO read.
  // Absence of the record never authorizes probing a powered-down controller.
  Record = dt_get_prop ("/chosen", AURA_N1_HANDOFF_PROPERTY, &Length);
  if ((Record == NULL) || (Length != AURA_N1_HANDOFF_BYTES)) {
    DEBUG ((DEBUG_ERROR, "Aura N1: no valid-sized handoff; AURA8130 withheld\n"));
    return FALSE;
  }

  Property = dt_get_prop ("/chosen", "chip-id", &Length);
  if ((Property == NULL) || (Length != sizeof (Chip))) {
    return FALSE;
  }
  CopyMem (&Chip, Property, sizeof (Chip));
  Property = dt_get_prop ("/chosen", "board-id", &Length);
  if ((Property == NULL) || (Length != sizeof (Board))) {
    return FALSE;
  }
  CopyMem (&Board, Property, sizeof (Board));

  Result = aura_n1_validate (Record, AURA_N1_HANDOFF_BYTES, Chip, Board, &Reader);
  if (Result != 0) {
    DEBUG ((DEBUG_ERROR, "Aura N1: handoff/readback rejected (%d); AURA8130 withheld\n", Result));
    return FALSE;
  }

  DEBUG ((DEBUG_INIT | DEBUG_INFO, "Aura N1: cold ROM and clean SID0 verified; publishing AURA8130\n"));
  return TRUE;
}
/**
  Entrypoint of Acpi Platform driver.

  @param  ImageHandle
  @param  SystemTable

  @return EFI_SUCCESS
  @return EFI_LOAD_ERROR
  @return EFI_OUT_OF_RESOURCES

**/
EFI_STATUS
EFIAPI
AcpiPlatformEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                     Status;
  EFI_ACPI_TABLE_PROTOCOL        *AcpiTable;
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *FwVol;
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *FwVol2;
  INTN                           Instance;
  EFI_ACPI_COMMON_HEADER         *CurrentTable;
  UINTN                          TableHandle;
  UINT32                         FvStatus;
  UINTN                          TableSize;
  UINTN                          Size;
  UINT32                         Signature;
  BOOLEAN                        BoardFadtInstalled;
  BOOLEAN                        Nv2Armed;

  Instance           = 0;
  CurrentTable       = NULL;
  TableHandle        = 0;
  BoardFadtInstalled = FALSE;
  Nv2Armed           = FALSE;

  DEBUG((DEBUG_ERROR, "%a: AcpiPlatform driver started\n", __FUNCTION__));

  //
  // Find the AcpiTable protocol
  //
  DEBUG((DEBUG_ERROR, "%a: Locating ACPI table protocol\n", __FUNCTION__));
  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  if (EFI_ERROR (Status)) {
    DEBUG((DEBUG_ERROR, "%a: Failed to locate ACPI protocol, status %r (error code %llx)\n", __FUNCTION__, Status, Status));
    ASSERT(FALSE);
    return EFI_ABORTED;
  }

  //
  // Locate the firmware volume protocol
  //
  DEBUG((DEBUG_ERROR, "%a: Locating device specific ACPI tables\n", __FUNCTION__));
  Status = LocateFvInstanceWithTables ((EFI_GUID *)PcdGetPtr (PcdDeviceAcpiTableStorageFile), &FwVol);
  if (EFI_ERROR (Status)) {
    DEBUG((DEBUG_ERROR, "%a: Failed to locate device specific tables, status %r (error code %llx)\n", __FUNCTION__, Status, Status));
    ASSERT(FALSE);
    return EFI_ABORTED;
  }

  //
  // Read tables from the storage file.
  //
  while (Status == EFI_SUCCESS) {
    Status = FwVol->ReadSection (
                      FwVol,
                      (EFI_GUID *)PcdGetPtr (PcdDeviceAcpiTableStorageFile),
                      EFI_SECTION_RAW,
                      Instance,
                      (VOID **)&CurrentTable,
                      &Size,
                      &FvStatus
                      );
    if (!EFI_ERROR (Status)) {
      //
      // Add the table
      //
      TableHandle = 0;

      TableSize = ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Length;
      ASSERT (Size >= TableSize);
      Signature = ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Signature;

      // A withheld table is released and skipped like any other: the next
      // ReadSection must allocate afresh (CurrentTable == NULL) and read the
      // next instance.  Without both it re-read this instance into the freed
      // buffer and freed it again (boot 145, DxeCore Pool.c assert).
      if (!AppleCpuFreqTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size)) {
        gBS->FreePool (CurrentTable);
        CurrentTable = NULL;
        Instance++;
        continue;
      }
      if (!AppleN1TableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size) ||
          !AppleMtpTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size) ||
          !AppleMcfgTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size) ||
          !AppleG17GpuTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size) ||
          !AppleJ813DisplayTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size) ||
          !AppleJ516cGpuTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size) ||
          !AppleJ313GpuTableAdmitted ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, Size))
      {
        gBS->FreePool (CurrentTable);
        CurrentTable = NULL;
        Instance++;
        continue;
      }
      Status = AppleApplyUsbDisabledPolicy (&CurrentTable);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Aura USB: policy rejected; DSDT publication aborted: %r\n", Status));
        gBS->FreePool (CurrentTable);
        return EFI_ABORTED;
      }
      Status = AppleApplyPcieHandoffPolicy (&CurrentTable);
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_ERROR, "Aura PCIe: policy rejected; DSDT publication aborted: %r\n", Status));
        gBS->FreePool (CurrentTable);
        return EFI_ABORTED;
      }
      TableSize = ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Length;

      //
      // Checksum ACPI table
      //
      AppleAcpiPlatformChecksum ((UINT8 *)CurrentTable, TableSize);

      //
      // Install ACPI table
      //
      Status = AcpiTable->InstallAcpiTable (
                            AcpiTable,
                            CurrentTable,
                            TableSize,
                            &TableHandle
                            );

      //
      // Free memory allocated by ReadSection
      //
      gBS->FreePool (CurrentTable);

      if (EFI_ERROR (Status)) {
        return EFI_ABORTED;
      }

      //
      // A board that carries its own FADT keeps it: the device-family loop
      // below skips the family FADT when this is set.
      //
      if (Signature == EFI_ACPI_1_0_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) {
        BoardFadtInstalled = TRUE;
      }

      //
      // Increment the instance
      //
      Instance++;
      CurrentTable = NULL;
    }
  }

  Instance     = 0;
  CurrentTable = NULL;
  TableHandle  = 0;
  //
  // Locate the firmware volume protocol
  //
  DEBUG((DEBUG_ERROR, "%a: Locating SoC specific ACPI tables\n", __FUNCTION__));
  Status = LocateFvInstanceWithTables ((EFI_GUID *)PcdGetPtr (PcdSocAcpiTableStorageFile), &FwVol2);
  if (EFI_ERROR (Status)) {
    DEBUG((DEBUG_ERROR, "%a: Failed to locate SoC specific tables, status %r (error code %llx)\n", __FUNCTION__, Status, Status));
    ASSERT(FALSE);
    return EFI_ABORTED;
  }

  //
  // Read tables from the storage file.
  //
  Nv2Armed = AuroraNv2IsArmed ();
  while (Status == EFI_SUCCESS) {
    Status = FwVol2->ReadSection (
                      FwVol2,
                      (EFI_GUID *)PcdGetPtr (PcdSocAcpiTableStorageFile),
                      EFI_SECTION_RAW,
                      Instance,
                      (VOID **)&CurrentTable,
                      &Size,
                      &FvStatus
                      );
    if (!EFI_ERROR (Status)) {
      //
      // Under FEAT_NV2 Virtual EL2, Hyper-V (hvaa64.exe) owns the MADT GICv3
      // controller and Aura emulates GICD/GICR/CPUIF. Suppress CSRT so Windows
      // does not bind HalExtAppleInterruptController (AicHal) against AIC3.
      // Bare-metal EL1 boots (Nv2Armed == FALSE) keep CSRT unchanged.
      //
      if (Nv2Armed &&
          (((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Signature ==
           SIGNATURE_32 ('C', 'S', 'R', 'T')))
      {
        DEBUG ((DEBUG_ERROR, "%a: FEAT_NV2 armed -> skipping CSRT (Hyper-V uses MADT GICv3)\n", __FUNCTION__));
        gBS->FreePool (CurrentTable);
        Instance++;
        CurrentTable = NULL;
        continue;
      }

      //
      // Add the table
      //
      TableHandle = 0;

      TableSize = ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Length;
      ASSERT (Size >= TableSize);

      //
      // The SoC packages' MADT is sized to the die. Cut it down to the cores
      // this unit actually has before anything reads it -- see
      // AppleAcpiTrimMadtToAdt. This must happen before the checksum, which is
      // computed over the final length.
      //
      if (((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Signature ==
          EFI_ACPI_6_3_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE)
      {
        AppleAcpiTrimMadtToAdt ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, &TableSize);
        if (!Nv2Armed) {
          AppleAcpiStripMadtGicMsiFrames ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable, &TableSize);
        }
      }

      //
      // Checksum ACPI table
      //
      AppleAcpiPlatformChecksum ((UINT8 *)CurrentTable, TableSize);

      //
      // Install ACPI table
      //
      Status = AcpiTable->InstallAcpiTable (
                            AcpiTable,
                            CurrentTable,
                            TableSize,
                            &TableHandle
                            );

      //
      // Free memory allocated by ReadSection
      //
      gBS->FreePool (CurrentTable);

      if (EFI_ERROR (Status)) {
        return EFI_ABORTED;
      }

      //
      // Increment the instance
      //
      Instance++;
      CurrentTable = NULL;
    }
  }


  //
  // Locate the firmware volume protocol
  //
  DEBUG((DEBUG_ERROR, "%a: Locating generic ACPI tables\n", __FUNCTION__));
  Status = LocateFvInstanceWithTables ((EFI_GUID *)PcdGetPtr (PcdGenericAcpiTableStorageFile), &FwVol2);
  if (EFI_ERROR (Status)) {
    DEBUG((DEBUG_ERROR, "%a: Failed to locate generic tables, status %r (error code %llx)\n", __FUNCTION__, Status, Status));
    ASSERT(FALSE);
    return EFI_ABORTED;
  }

  //
  // Read tables from the storage file.
  //
  while (Status == EFI_SUCCESS) {
    Status = FwVol2->ReadSection (
                      FwVol2,
                      (EFI_GUID *)PcdGetPtr (PcdGenericAcpiTableStorageFile),
                      EFI_SECTION_RAW,
                      Instance,
                      (VOID **)&CurrentTable,
                      &Size,
                      &FvStatus
                      );
    if (!EFI_ERROR (Status)) {
      //
      // Add the table
      //
      TableHandle = 0;

      TableSize = ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Length;
      ASSERT (Size >= TableSize);

      //
      // Checksum ACPI table
      //
      AppleAcpiPlatformChecksum ((UINT8 *)CurrentTable, TableSize);

      //
      // Install ACPI table
      //
      Status = AcpiTable->InstallAcpiTable (
                            AcpiTable,
                            CurrentTable,
                            TableSize,
                            &TableHandle
                            );

      //
      // Free memory allocated by ReadSection
      //
      gBS->FreePool (CurrentTable);

      if (EFI_ERROR (Status)) {
        return EFI_ABORTED;
      }

      //
      // Increment the instance
      //
      Instance++;
      CurrentTable = NULL;
    }
  }

  //
  // Locate the firmware volume protocol
  //
  DEBUG((DEBUG_ERROR, "%a: Locating device family ACPI tables\n", __FUNCTION__));
  Status = LocateFvInstanceWithTables ((EFI_GUID *)PcdGetPtr (PcdDeviceFamilyAcpiTableStorageFile), &FwVol2);
  if (EFI_ERROR (Status)) {
    DEBUG((DEBUG_ERROR, "%a: Failed to locate device family tables, status %r (error code %llx)\n", __FUNCTION__, Status, Status));
    ASSERT(FALSE);
    return EFI_ABORTED;
  }

  //
  // Each storage file's RAW sections are numbered from 0. Without this reset
  // the family loop starts at the SoC file's table count and never reads the
  // family FADT.
  //
  Instance     = 0;
  CurrentTable = NULL;
  TableHandle  = 0;

  //
  // Read tables from the storage file.
  //
  while (Status == EFI_SUCCESS) {
    Status = FwVol2->ReadSection (
                      FwVol2,
                      (EFI_GUID *)PcdGetPtr (PcdDeviceFamilyAcpiTableStorageFile),
                      EFI_SECTION_RAW,
                      Instance,
                      (VOID **)&CurrentTable,
                      &Size,
                      &FvStatus
                      );
    if (!EFI_ERROR (Status)) {
      //
      // A board FADT installed by the device-specific loop wins over the
      // family FADT. Installing both would make AcpiTableDxe refuse the second
      // with EFI_ACCESS_DENIED, and this loop would then return EFI_ABORTED
      // before the storage table.
      //
      if (BoardFadtInstalled &&
          (((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Signature ==
           EFI_ACPI_1_0_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE))
      {
        DEBUG ((DEBUG_INFO, "%a: board FADT installed; skipping the device-family FADT\n", __FUNCTION__));
        gBS->FreePool (CurrentTable);
        CurrentTable = NULL;
        Instance++;
        continue;
      }

      //
      // Add the table
      //
      TableHandle = 0;

      TableSize = ((EFI_ACPI_DESCRIPTION_HEADER *)CurrentTable)->Length;
      ASSERT (Size >= TableSize);

      //
      // Checksum ACPI table
      //
      AppleAcpiPlatformChecksum ((UINT8 *)CurrentTable, TableSize);

      //
      // Install ACPI table
      //
      Status = AcpiTable->InstallAcpiTable (
                            AcpiTable,
                            CurrentTable,
                            TableSize,
                            &TableHandle
                            );

      //
      // Free memory allocated by ReadSection
      //
      gBS->FreePool (CurrentTable);

      if (EFI_ERROR (Status)) {
        return EFI_ABORTED;
      }

      //
      // Increment the instance
      //
      Instance++;
      CurrentTable = NULL;
    }
  }

  //
  // Dynamically generate and install the MADT table.
  // We have to do this because we will only know the number of cores
  // (which is needed to allocate for redistributors correctly) at runtime.
  //

  // Temporarily disabled - using a static MADT for now

  // Status = AcpiPlatformInstallMadtTable();

#if NTASI_ENABLE_DISPLAY_ACPI_PUBLICATION && (NTASI_GPU_ACPI_HID != 24)
  // NTAS0070 must be generated from the live boot framebuffer. dxgkrnl marks
  // a POST display PDO only when one translated memory resource contains the
  // boot framebuffer interval; a static ASL table cannot satisfy that rule.
  Status = NtasiInstallDisplayTable (AcpiTable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AppleDisplay ACPI: SSDT installation failed: %r\n", Status));
    return EFI_ABORTED;
  }
#endif

  // Publish ANS after the static namespace has been installed.  Failure is
  // fatal when the ADT contains ANS: silently omitting the boot controller
  // would make the Windows storage driver impossible to bind.
  Status = AcpiPlatformInstallAppleAnsTable (AcpiTable);
  if (EFI_ERROR (Status) && (Status != EFI_NOT_FOUND)) {
    DEBUG ((DEBUG_ERROR, "AppleANS ACPI: SSDT installation failed: %r\n", Status));
    return EFI_ABORTED;
  }

#if NTASI_GPU_RESOURCE_PROFILE
  NtasiPublishGpuIfEnabled (AcpiTable);
#endif

#if NTASI_ENABLE_WIRELESS_DART_HANDOFF
  //
  // Publish DRT0 so AppleDart/AppleBcmWifi can adopt the SID-1 page-table
  // reservation m1n1 built and PEI authenticated. EFI_NOT_FOUND (no
  // reservation published this boot -- PEI withheld it) is expected and not
  // fatal: wireless then simply behaves as if the build had this feature
  // off. Any other failure is logged but still non-fatal -- consistent
  // with "never let a firmware bug here take down a boot that would
  // otherwise reach Windows" for everything after the mandatory ANS table.
  //
  Status = NtasiInstallWirelessDartTable (AcpiTable);
  if (EFI_ERROR (Status) && (Status != EFI_NOT_FOUND)) {
    DEBUG ((DEBUG_ERROR, "WirelessDART ACPI: SSDT installation failed: %r\n", Status));
  }

#endif

#if NTASI_ENABLE_MCA_PUBLICATION || NTASI_ENABLE_AOP_PUBLICATION || NTASI_ENABLE_ISP_PUBLICATION
  //
  // Publish whichever of MCA0/AOPA/ISP0 this build selected.  The three are
  // independent flags, so this call site must be guarded by the SAME condition
  // as the definition above -- a narrower guard here would leave the function
  // defined and uncalled, and a wider one would call an undefined function.
  //
  // Non-fatal by construction: NtasiInstallMediaTables() logs and continues,
  // consistent with "never let a firmware bug here take down a boot that would
  // otherwise reach Windows" for everything after the mandatory ANS table.  The
  // matching CSRT ALI2 entries for MCA0's published GSIVs come from CSRT.aslc,
  // gated on NTASI_ENABLE_MCA_PUBLICATION alone -- AOPA and ISP0 publish AIC
  // 631 and 569, both below the carrier's 1019 limit, so they are identity
  // mapped and touch no CSRT byte.
  //
  NtasiInstallMediaTables (AcpiTable);
#endif

//
  // Publish BAT0 (NTAS0053), the devnode AppleSmcBattery.sys binds to.
  // Non-fatal by construction, like DRT0, the GPU and the media tables: a
  // machine that reaches Windows without a battery icon is strictly better
  // than one that does not reach Windows.  This publication allocates no GSIV
  // and claims no memory window, so unlike the media tables it cannot take a
  // resource away from a devnode that boots -- see the block comment on
  // NtasiInstallBatteryTable for why the SMC windows stay with SMCG.
  //
  // Unconditional: every build publishes BAT0. The publication is empty-_CRS
  // and read-only, so it cannot take a resource from a devnode that boots or
  // touch power hardware; see the block comment on NtasiInstallBatteryTable.
  //
  Status = NtasiInstallBatteryTable (AcpiTable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "AppleBattery ACPI: SSDT installation failed: %r\n", Status));
  }

  // Publish board-configured USB-C (TYPC) and USB4 devices with live ADT
  // tunables when guest USB-C ports are active. Non-fatal.
  EFI_STATUS  UsbAcpiStatus = AuraInstallUsbTables (AcpiTable);
  if (EFI_ERROR (UsbAcpiStatus) && (UsbAcpiStatus != EFI_NOT_FOUND)) {
    DEBUG ((DEBUG_ERROR, "Aura USB-C/USB4 ACPI: SSDT installation failed: %r\n", UsbAcpiStatus));
  }

  //
  // Dump every non-conventional memory region, in EVERY build.
  //
  // Added 2026-07-30 for the BUGCODE_USB3_DRIVER 0x144 investigation. XHC1 was
  // captured halted on USBSTS.HSE (Host System Error -- the host bus rejected
  // its DMA) with DWC3 buserr_valid=1, and the failure correlated with
  // firmware builds. Firmware's most plausible route to another master's DMA
  // fault is the memory map it hands the OS, so every build now states
  // exactly what it asked the OS to treat specially. AcpiPlatformDxe is the
  // right home because it is in EVERY build -- including baseline (which
  // boots) and wireless (which does not, and carries no ANS driver at all) --
  // so the maps can be diffed directly against each other.
  //
  // Purely observational. The ans builds dump again from
  // AppleNANDStorageDxe after its own reserved buffers exist.
  //
  NtasiDumpReservedMemoryMap ("AcpiPlatform");

  // Keep resident when AuraUsb4PolicyProtocol was installed so BDS/AuroraBios
  // can synchronize Thunderbolt IOMMU / Resizable BAR policy before OS boot.
  if (!EFI_ERROR (UsbAcpiStatus)) {
    return EFI_SUCCESS;
  }

  return EFI_REQUEST_UNLOAD_IMAGE;
}
