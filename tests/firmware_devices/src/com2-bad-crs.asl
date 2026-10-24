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
                Memory32Fixed (ReadOnly, 0xFEB00000, 0x1000)
            })
        }
    }
}
