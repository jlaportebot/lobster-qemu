/*
 * RP1, the I/O chip of the Raspberry Pi 5, behind PCIe
 *
 * One PCI function: BAR0 holds the MSI-X table, BAR1 the peripherals and BAR2
 * the shared SRAM.  The peripherals are devices of their own, one file each.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_MISC_RP1_H
#define HW_MISC_RP1_H

#include "hw/sysbus.h"
#include "hw/pci/pci_device.h"
#include "hw/char/pl011.h"
#include "hw/net/cadence_gem.h"
#include "hw/usb/hcd-dwc3.h"
#include "qom/object.h"

/* Interrupt sources, which are also the MSI-X vectors */
#define RP1_INT_IO_BANK0    0
#define RP1_INT_ETH         6
#define RP1_INT_UART0       25
#define RP1_INT_USB0        31
#define RP1_INT_USB1        36
#define RP1_INT_DMA         40
#define RP1_INT_UART1       42
#define RP1_INT_SYSCFG      58
#define RP1_NUM_IRQS        61

/*
 * Most register blocks repeat four times in their 16 KiB: plain, XOR on
 * write, set on write and clear on write.
 */
#define RP1_BLOCK_SIZE      0x4000
#define RP1_ALIAS_SIZE      0x1000

static inline uint32_t rp1_atomic_write(uint32_t old, uint32_t value,
                                        hwaddr offset)
{
    switch ((offset / RP1_ALIAS_SIZE) % 4) {
    case 1:
        return old ^ value;
    case 2:
        return old | value;
    case 3:
        return old & ~value;
    default:
        return value;
    }
}

/* clocks and PLLs: the default, video and three PLL blocks */
#define TYPE_RP1_CLOCKS "rp1-clocks"
OBJECT_DECLARE_SIMPLE_TYPE(RP1ClocksState, RP1_CLOCKS)

#define RP1_CLOCKS_BANKS 5

struct RP1ClocksState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t regs[RP1_CLOCKS_BANKS][RP1_ALIAS_SIZE / 4];
};

/* GPIO: io, rio and pads for three banks */
#define TYPE_RP1_GPIO "rp1-gpio"
OBJECT_DECLARE_SIMPLE_TYPE(RP1GPIOState, RP1_GPIO)

#define RP1_GPIO_PINS  54
#define RP1_GPIO_BANKS 3

struct RP1GPIOState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq[RP1_GPIO_BANKS];
    qemu_irq out[RP1_GPIO_PINS];    /* the level of a driven pin */
    qemu_irq low[RP1_GPIO_PINS];    /* set while a pin is driven low */

    uint32_t ctrl[RP1_GPIO_PINS];
    uint32_t pad[RP1_GPIO_PINS];
    uint32_t voltage[RP1_GPIO_BANKS];
    uint32_t rio_out[RP1_GPIO_BANKS];
    uint32_t rio_oe[RP1_GPIO_BANKS];
    uint32_t inte[RP1_GPIO_BANKS];
    uint32_t intf[RP1_GPIO_BANKS];
    uint64_t ext_driven;            /* pins something outside drives */
    uint64_t ext_level;
    uint64_t input;                 /* what the peripherals see */
    uint8_t edges[RP1_GPIO_PINS];   /* latched until IRQRESET */
};

/* mailbox doorbells and the firmware of the chip's own processors */
#define TYPE_RP1_MBOX "rp1-mbox"
OBJECT_DECLARE_SIMPLE_TYPE(RP1MboxState, RP1_MBOX)

struct RP1MboxState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion *sram;             /* where requests and replies are */
    qemu_irq irq;
    uint32_t host_events;
    uint32_t irq_enable;
};

/* dw-axi-dmac: registers only, no transfers */
#define TYPE_RP1_DMA "rp1-dma"
OBJECT_DECLARE_SIMPLE_TYPE(RP1DMAState, RP1_DMA)

#define RP1_DMA_REGS_SIZE 0x1000

struct RP1DMAState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;                   /* wired, never raised */
    uint32_t regs[RP1_DMA_REGS_SIZE / 4];
};

/* ADC and temperature sensor: fixed readings */
#define TYPE_RP1_ADC "rp1-adc"
OBJECT_DECLARE_SIMPLE_TYPE(RP1ADCState, RP1_ADC)

struct RP1ADCState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    uint32_t cs;
    uint32_t inte;
};

#define TYPE_RP1 "rp1"
OBJECT_DECLARE_SIMPLE_TYPE(RP1State, RP1)

#define RP1_NUM_UARTS 6
#define RP1_NUM_USB   2

struct RP1State {
    PCIDevice parent_obj;

    MemoryRegion bar0;              /* MSI-X table and PBA */
    MemoryRegion bar1;              /* peripherals */
    MemoryRegion bar1_void;
    MemoryRegion sysinfo;
    MemoryRegion pcie_cfg;
    MemoryRegion sram;              /* BAR2 */

    RP1ClocksState clocks;
    RP1GPIOState gpio;
    RP1MboxState mbox;
    RP1DMAState dma;
    RP1ADCState adc;
    PL011State uart[RP1_NUM_UARTS];
    CadenceGEMState eth;
    USBDWC3 usb[RP1_NUM_USB];

    uint32_t msix_cfg[RP1_NUM_IRQS];
    uint64_t level;                 /* interrupt inputs */
    uint64_t sent;                  /* level sources waiting for IACK */
};

#endif
