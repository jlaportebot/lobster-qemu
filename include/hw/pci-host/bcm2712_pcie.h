/*
 * BCM2712 PCIe root complex (brcm,bcm2712-pcie)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_PCI_HOST_BCM2712_PCIE_H
#define HW_PCI_HOST_BCM2712_PCIE_H

#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_host.h"
#include "qom/object.h"

#define TYPE_BCM2712_PCIE "bcm2712-pcie"
OBJECT_DECLARE_SIMPLE_TYPE(BCM2712PCIeState, BCM2712_PCIE)

#define TYPE_BCM2712_ROOT_PORT "bcm2712-root-port"

/* size of the register block in the device tree */
#define BCM2712_PCIE_REGS_SIZE 0x9310
#define BCM2712_PCIE_NUM_OUTBOUND 4

struct BCM2712PCIeState {
    PCIHostState parent_obj;

    MemoryRegion iomem;
    MemoryRegion pci_mem;       /* PCI memory space behind the windows */
    MemoryRegion pci_mem_void;  /* what nothing claims reads as ones */
    MemoryRegion pci_io;
    MemoryRegion outbound[BCM2712_PCIE_NUM_OUTBOUND];
    IOMMUMemoryRegion dma_mr;   /* the inbound windows */
    AddressSpace dma_as;
    PCIBridge *root_port;
    qemu_irq intx[PCI_NUM_PINS];

    char *bus_name;             /* of the bus below the root port */
    uint32_t regs[BCM2712_PCIE_REGS_SIZE / 4];
    bool bridge_reset;
};

/* The bus the endpoint sits on, once the host is realized */
PCIBus *bcm2712_pcie_endpoint_bus(BCM2712PCIeState *s);

#endif
