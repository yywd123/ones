DefinitionBlock ("", "DSDT", 2, "ONES", "BOOTTEST", 1)
{
    Name (ANSW, 42)
    DataTableRegion (DREG, "DSDT", "ONES", "BOOTTEST")
    Field (DREG, DWordAcc, NoLock, Preserve)
    {
        Offset (24),
        OREV, 32
    }
    Method (COPY, 0, NotSerialized)
    {
        Store (0x12345678, OREV)
        Return (OREV)
    }
    OperationRegion (HREG, SystemMemory, 0x0DEAD000, 4)
    Field (HREG, DWordAcc, NoLock, Preserve) { HVAL, 32 }
    Method (HWRD, 0, NotSerialized) { Return (HVAL) }
}
