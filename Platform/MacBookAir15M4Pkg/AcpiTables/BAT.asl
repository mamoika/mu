/** @file
  J715 (Mac16,13 / T8132 / M4) SMC-backed battery ACPI device (BAT0 / NTAS0053).

  Empty _CRS by design: SMC MMIO windows stay exclusively owned by \_SB.SMCG
  (NTAS0052). AppleSmcBattery opens SMCG's device interface to query read-only
  battery and charger keys (B0xx / BNCB).

  SPDX-License-Identifier: MIT
**/

DefinitionBlock ("BAT.aml", "SSDT", 2, "NTASI ", "J715BAT ", 0x00000001)
{
    Scope (\_SB)
    {
        Device (BAT0)
        {
            Name (_HID, "NTAS0053")
            Name (_UID, Zero)
            Name (_CCA, Zero)

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Name (_CRS, ResourceTemplate ()
            {
            })

            Name (_DSD, Package ()
            {
                ToUUID ("daffd814-6eba-4d8c-8a91-bc9bbf4aa301"),
                Package ()
                {
                    Package () { "ntasp,battery-index", 0 },
                    Package () { "ntasp,smc-transport-owner-hid", 0x52 },
                    Package () { "ntasp,smc-rtkit-endpoint", 0x20 },
                    Package () { "ntasp,battery-nominal-cell-mv", 3800 },
                    Package () { "ntasp,battery-poll-idle-ms", 30000 },
                    Package () { "ntasp,battery-poll-active-ms", 10000 },
                    Package () { "ntasp,battery-poll-low-ms", 5000 },
                    Package () { "ntasp,battery-interrupt-count", 0 },
                    Package () { "ntasp,battery-memory-windows", 0 },
                    Package () { "ntasp,battery-write-keys-allowed", 0 }
                }
            })
        }
    }
}
