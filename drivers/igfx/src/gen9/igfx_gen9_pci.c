#include "igfx_gen9_pci.h"

#include <stddef.h>

static uint32_t pci_read32(volatile uint32_t *ecam, uint8_t bus, uint8_t device,
        uint8_t function, uint16_t offset)
{
    uint64_t index = (uint64_t)bus * IGFX_GEN9_PCI_ECAM_BUS_BYTES
        + (uint64_t)device * IGFX_GEN9_PCI_ECAM_DEVICE_BYTES
        + (uint64_t)function * IGFX_GEN9_PCI_ECAM_FUNCTION_BYTES
        + offset;
    return ecam[index / 4u];
}

uint64_t igfx_gen9_pci_bar_base(uint32_t low, uint32_t high)
{
    uint64_t base = (uint64_t)(low & ~UINT32_C(0xf));
    if (((low >> 1) & 3u) == 2u)
        base |= ((uint64_t)high) << 32;
    return base;
}

int igfx_gen9_pci_find_display(volatile uint32_t *ecam, uint8_t bus,
        igfx_gen9_pci_device_t *out)
{
    if (!ecam || !out)
        return -1;

    /* Gen9 显示 device ID 表；未列出的设备直接跳过。
     * 不按 vendor+class 兜底：不支持或未验证的代数不能假装寄存器语义通用。 */
    static const uint16_t gen9_ids[] = {
        0x1902u, 0x1906u, 0x190bu, 0x190eu, 0x1912u, 0x1913u, 0x1916u,
        0x191bu, 0x191du, 0x191eu, 0x1921u, 0x1923u, 0x1926u, 0x1927u,
        0x192bu, 0x192du, 0x1932u, 0x193au, 0x193bu, 0x193du,
        0x5902u, 0x5906u, 0x5908u, 0x590au, 0x590bu, 0x590eu, 0x5912u,
        0x5913u, 0x5915u, 0x5916u, 0x5917u, 0x591au, 0x591bu, 0x591du,
        0x591eu, 0x5921u, 0x5923u, 0x5926u, 0x5927u, 0x593bu,
    };

    uint64_t tolud = 0;
    if ((pci_read32(ecam, 0, 0, 0, 0) & 0xffffu) == IGFX_GEN9_PCI_VENDOR_INTEL) {
        uint32_t tolud_reg = pci_read32(ecam, 0, 0, 0,
                IGFX_GEN9_PCI_CONFIG_TOLUD);
        tolud = (uint64_t)(tolud_reg & UINT32_C(0xfff00000));
    }

    for (uint8_t device = 0; device < 32; device++) {
        for (uint8_t function = 0; function < 8; function++) {
            uint32_t id = pci_read32(ecam, bus, device, function, 0);
            uint16_t vendor = (uint16_t)(id & 0xffffu);
            if (vendor == 0xffffu)
                continue;
            uint32_t class_rev = pci_read32(ecam, bus, device, function, 8);
            uint8_t class_code = (uint8_t)(class_rev >> 24);
            if (vendor != IGFX_GEN9_PCI_VENDOR_INTEL
                    || class_code != IGFX_GEN9_PCI_CLASS_DISPLAY)
                continue;
            uint16_t device_id = (uint16_t)(id >> 16);
            int supported = 0;
            for (size_t i = 0; i < sizeof(gen9_ids) / sizeof(gen9_ids[0]); i++) {
                if (gen9_ids[i] == device_id) {
                    supported = 1;
                    break;
                }
            }
            if (!supported)
                continue;

            uint32_t bar0_low = pci_read32(ecam, bus, device, function,
                    IGFX_GEN9_PCI_CONFIG_BAR0);
            uint32_t bar0_high = pci_read32(ecam, bus, device, function,
                    IGFX_GEN9_PCI_CONFIG_BAR0 + 4);
            uint32_t bar2_low = pci_read32(ecam, bus, device, function,
                    IGFX_GEN9_PCI_CONFIG_BAR2);
            uint32_t bar2_high = pci_read32(ecam, bus, device, function,
                    IGFX_GEN9_PCI_CONFIG_BAR2 + 4);
            uint32_t command = pci_read32(ecam, bus, device, function,
                    IGFX_GEN9_PCI_CONFIG_COMMAND);

            *out = (igfx_gen9_pci_device_t) {
                .bus = bus,
                .device = device,
                .function = function,
                .vendor_id = vendor,
                .device_id = (uint16_t)(id >> 16),
                .class_code = class_code,
                .command = (uint16_t)(command & 0xffffu),
                .bar0 = igfx_gen9_pci_bar_base(bar0_low, bar0_high),
                .bar2 = igfx_gen9_pci_bar_base(bar2_low, bar2_high),
                .ggc = pci_read32(ecam, bus, device, function,
                        IGFX_GEN9_PCI_CONFIG_GGC),
                .bsm = pci_read32(ecam, bus, device, function,
                        IGFX_GEN9_PCI_CONFIG_BSM),
                .asls = pci_read32(ecam, bus, device, function,
                        IGFX_GEN9_PCI_CONFIG_ASLS),
                .tolud = tolud,
            };
            return 0;
        }
    }
    return -1;
}
