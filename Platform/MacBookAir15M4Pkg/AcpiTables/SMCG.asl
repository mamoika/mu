/** @file
  J715 (Mac16,13 / T8132 / M4) SMC GPIO & RTKit SMC transport (NTAS0052).

  Verified from live J715 IODeviceTree:
    /arm-io/ranges[0]       = 0x200000000
    /arm-io/smc reg[0]      = 0x18C600000 -> 0x38C600000 (ASC + mailbox at +0x8000)
    /arm-io/smc/iop-smc-nub = region-base 0x38DE00000, region-size 0x100000

  Polled transport (no interrupts published) so AppleSmcGpio and AppleSmcBattery
  (BAT0 / NTAS0053) can query the live iBoot-owned SMC safely.

  SPDX-License-Identifier: MIT
**/

DefinitionBlock ("SMCG.aml", "SSDT", 2, "NTASI ", "SMCGPIO ", 0x00000001)
{
    Scope (\_SB)
    {
        Device (SMCG)
        {
            Name (_HID, "NTAS0052")
            Name (_UID, Zero)
            Name (_CCA, Zero)

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Name (_CRS, ResourceTemplate ()
            {
                // SMC ASC CPU block plus its mailbox at +0x8000.
                QWordMemory (
                    ResourceConsumer,
                    PosDecode,
                    MinFixed,
                    MaxFixed,
                    NonCacheable,
                    ReadWrite,
                    0x0000000000000000,
                    0x000000038C600000,
                    0x000000038C60BFFF,
                    0x0000000000000000,
                    0x000000000000C000
                    )
                // SMC coprocessor SRAM (1 MiB on J715).
                QWordMemory (
                    ResourceConsumer,
                    PosDecode,
                    MinFixed,
                    MaxFixed,
                    NonCacheable,
                    ReadWrite,
                    0x0000000000000000,
                    0x000000038DE00000,
                    0x000000038DEFFFFF,
                    0x0000000000000000,
                    0x0000000000100000
                    )
            })

            Name (_DSD, Package ()
            {
                ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                Package ()
                {
                    Package () { "ntasp,smc-asc-base", 0x000000038C600000 },
                    Package () { "ntasp,smc-asc-size", 0x4000 },
                    Package () { "ntasp,smc-mailbox-base", 0x000000038C608000 },
                    Package () { "ntasp,smc-mailbox-size", 0x4000 },
                    Package () { "ntasp,smc-sram-base", 0x000000038DE00000 },
                    Package () { "ntasp,smc-sram-size", 0x100000 },
                    Package () { "ntasp,smc-rtkit-endpoint", 0x20 },
                    Package () { "ntasp,smc-gpio-key-format", "gP%02x" },
                    Package () { "ntasp,smc-gpio-cmd-output", 0x01000000 },
                    Package () { "ntasp,smc-gpio-pin-afe-reset", 28 },
                    Package () { "ntasp,smc-gpio-pin-stm-reset", 29 },
                    Package () { "ntasp,preboot-owner", "iBoot" }
                }
            })
        }
    }
}
