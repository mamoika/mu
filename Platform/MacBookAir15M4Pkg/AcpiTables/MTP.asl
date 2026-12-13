/** @file
  J715 MTP transport for the built-in keyboard and trackpad.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

DefinitionBlock ("MTP.aml", "SSDT", 0x02, "Apple", "J715MTP", 0x00000001) {
    Scope (\_SB) {
        Device (MTP0) {
            Name (_HID, "NTAS0050")
            Name (_UID, Zero)
            Name (_CCA, One)
            Name (_STA, 0x0F)

            // AppleMtpHid expects DockChannel IRQ, FIFO configuration and
            // FIFO data before the staging resource, followed by one IRQ.
            Name (_CRS, ResourceTemplate () {
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite, 0,
                    0x394B14000, 0x394B14FFF, 0, 0x1000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite, 0,
                    0x394B30000, 0x394B30FFF, 0, 0x1000)
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite, 0,
                    0x394B34000, 0x394B34FFF, 0, 0x1000)
                // Aura maps guest IPA and MTP DART address 0x01800000
                // to the same host backing. Windows uses the IPA for CPU access.
                QWordMemory (ResourceConsumer, PosDecode, MinFixed, MaxFixed,
                    NonCacheable, ReadWrite, 0,
                    0x01800000, 0x018FFFFF, 0, 0x100000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) {991}
            })
        }
    }
}
