DefinitionBlock ("", "DSDT", 2, "ONES", "DEVTEST", 1)
{
    Scope (\_SB)
    {
        Device (COM2)
        {
            Name (_HID, "PNP0501")
            Name (_UID, 2)
            Name (_CRS, ResourceTemplate ()
            {
                IO (Decode16, 0x2F8, 0x2F8, 0x1, 0x8)
                IRQ (Level, ActiveHigh, Exclusive) { 3 }
            })
        }
    }
}
