/** @file
  J715 (Mac16,13 / T8132 / M4) internal keyboard backlight (FPWM1) ACPI device.

  Verified from live J715 IODeviceTree:
    /arm-io/ranges[0]        = 0x200000000
    /arm-io/fpwm1 reg        = <0x1AD044000 0x4000> -> 0x3AD044000
    /arm-io/fpwm1 clock-gate = <0x3C> (FPWM1, parent SIO 0x39)
    /arm-io/pmgr psreg[2]    = 0x380700200 + (0x0F << 3) -> PS_FPWM1 = 0x380700278

  SPDX-License-Identifier: MIT
**/

DefinitionBlock ("KBL.aml", "SSDT", 0x02, "Apple", "J715KBL ", 0x00000001)
{
    Scope (\_SB)
    {
        Device (KBL0)
        {
            Name (_HID, "NTAS0051")
            Name (_UID, Zero)
            Name (_CCA, One)

            Name (_CRS, ResourceTemplate ()
            {
                // Window 0: fpwm1 register block
                QWordMemory (
                    ResourceConsumer,
                    PosDecode,
                    MinFixed,
                    MaxFixed,
                    NonCacheable,
                    ReadWrite,
                    0x0000000000000000,
                    0x00000003AD044000,
                    0x00000003AD047FFF,
                    0x0000000000000000,
                    0x0000000000004000
                    )
                // Window 1: PMGR exact PS_FPWM1 register (4 bytes)
                QWordMemory (
                    ResourceConsumer,
                    PosDecode,
                    MinFixed,
                    MaxFixed,
                    NonCacheable,
                    ReadWrite,
                    0x0000000000000000,
                    0x0000000380700278,
                    0x000000038070027B,
                    0x0000000000000000,
                    0x0000000000000004
                    )
            })

            Name (_DSD, Package ()
            {
                ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                Package ()
                {
                    Package () { "ntasp,kbl-pwm-clock-hz", 24000000 },
                    Package () { "ntasp,kbl-pwm-period-ns", 40000 },
                    Package () { "ntasp,kbl-max-brightness", 255 },
                    Package () { "ntasp,preboot-owner", "none" },
                    Package () { "ntasp,preboot-handoff-required", Zero }
                }
            })

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }
        }
    }
}
