#pragma once

#include <stdint.h>

#define IGFX_GEN9_PCI_VENDOR_INTEL 0x8086u
#define IGFX_GEN9_PCI_CLASS_DISPLAY 0x03u
#define IGFX_GEN9_PCI_ECAM_BUS_BYTES 0x100000u
#define IGFX_GEN9_PCI_ECAM_DEVICE_BYTES 0x8000u
#define IGFX_GEN9_PCI_ECAM_FUNCTION_BYTES 0x1000u

#define IGFX_GEN9_PCI_CONFIG_COMMAND 0x04u
#define IGFX_GEN9_PCI_CONFIG_BAR0 0x10u
#define IGFX_GEN9_PCI_CONFIG_BAR2 0x18u
#define IGFX_GEN9_PCI_CONFIG_GGC 0x50u
#define IGFX_GEN9_PCI_CONFIG_BSM 0x5cu
#define IGFX_GEN9_PCI_CONFIG_TOLUD 0xbcu
#define IGFX_GEN9_PCI_CONFIG_ASLS 0xfcu

typedef struct igfx_gen9_pci_device {
    uint8_t bus;
    uint8_t device;
    uint8_t function;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t class_code;
    uint16_t command;
    uint64_t bar0;
    uint64_t bar2;
    uint32_t ggc;
    uint32_t bsm;
    uint32_t asls;
    uint64_t tolud;
} igfx_gen9_pci_device_t;

/* 从 bus 0 枚举 Intel 显示控制器；ECAM 由调用者映射并拥有。 */
int igfx_gen9_pci_find_display(volatile uint32_t *ecam, uint8_t bus,
        igfx_gen9_pci_device_t *out);

uint64_t igfx_gen9_pci_bar_base(uint32_t low, uint32_t high);
