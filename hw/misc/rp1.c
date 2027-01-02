/*
 * RP1, the I/O chip of the Raspberry Pi 5: the PCI function, its identity
 * and the block that turns peripheral interrupts into MSI-X messages
 * (Linux drivers/mfd/rp1.c)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "net/net.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/pci/msix.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_aer.h"
#include "hw/misc/rp1.h"
#include "migration/vmstate.h"
#include "system/system.h"

#define PCI_VENDOR_ID_RPI       0x1de4
#define PCI_DEVICE_ID_RP1_C0    0x0001

#define BAR0_SIZE               (16 * KiB)
#define BAR1_SIZE               (4 * MiB)
#define BAR2_SIZE               (64 * KiB)
#define MSIX_PBA_OFFSET         0x2000
#define MSIX_CAP_OFFSET         0xb0
#define EXPRESS_CAP_OFFSET      0x70
#define PM_CAP_OFFSET           0x40

/* offsets of the peripherals in BAR1 */
#define SYSINFO_BASE            0x000000
#define SYSCFG_BASE             0x008000
#define CLOCKS_BASE             0x018000
#define UART_BASE               0x030000
#define ADC_BASE                0x0c8000
#define GPIO_BASE               0x0d0000
#define ETH_BASE                0x100000
#define PCIE_APBS_BASE          0x108000
#define DMA_BASE                0x188000
#define USB0_BASE               0x200000
#define USB_STRIDE              0x100000

/* GPIO 32 resets the PHY; the 1588 timer runs from a 50 MHz clock */
#define ETH_PHY_RESET_PIN       32
#define ETH_TSU_HZ              50000000

#define CHIP_ID_C0              0x20001927
#define PLATFORM_ASIC           2

/* PCIE_APBS: one configuration register per vector, with set and clear */
#define MSIX_CFG0               0x008
#define INTSTATL                0x108
#define INTSTATH                0x10c
#define APBS_ALIAS_SET          0x800
#define APBS_ALIAS_CLR          0xc00
#define MSIX_CFG_ENABLE         (1u << 0)
#define MSIX_CFG_TEST           (1u << 1)
#define MSIX_CFG_IACK           (1u << 2)
#define MSIX_CFG_IACK_EN        (1u << 3)

/*
 * A message is a DMA write, which the guest can aim at RP1's own registers
 * through the peer window and so raise the next message from inside this one.
 * QEMU's re-entrancy guard drops an access to a device that is already
 * handling one, which bounds the nesting; all that is needed here is that the
 * state is up to date before each msix_notify().
 */
static bool rp1_source(RP1State *s, int n)
{
    return (s->level & (1ULL << n)) || (s->msix_cfg[n] & MSIX_CFG_TEST);
}

/*
 * A level source sends one message and then waits for the driver's IACK;
 * if it is still up then, it sends the next.
 */
static void rp1_update_level(RP1State *s, int n)
{
    uint32_t cfg = s->msix_cfg[n];
    uint64_t bit = 1ULL << n;

    if (!(cfg & MSIX_CFG_IACK_EN)) {
        s->sent &= ~bit;
        return;
    }
    if ((cfg & MSIX_CFG_ENABLE) && rp1_source(s, n) && !(s->sent & bit)) {
        s->sent |= bit;
        msix_notify(PCI_DEVICE(s), n);
    }
}

static void rp1_set_irq(void *opaque, int n, int level)
{
    RP1State *s = opaque;
    bool was = rp1_source(s, n);

    s->level = deposit64(s->level, n, 1, !!level);
    if (s->msix_cfg[n] & MSIX_CFG_IACK_EN) {
        rp1_update_level(s, n);
    } else if (!was && level && (s->msix_cfg[n] & MSIX_CFG_ENABLE)) {
        msix_notify(PCI_DEVICE(s), n);
    }
}

static void rp1_write_msix_cfg(RP1State *s, int n, uint32_t value)
{
    uint32_t old = s->msix_cfg[n];
    bool was = (old & MSIX_CFG_ENABLE) && rp1_source(s, n);

    if (value & MSIX_CFG_IACK) {
        s->sent &= ~(1ULL << n);
    }
    s->msix_cfg[n] = value & (MSIX_CFG_ENABLE | MSIX_CFG_TEST |
                              MSIX_CFG_IACK_EN);
    if (s->msix_cfg[n] & MSIX_CFG_IACK_EN) {
        rp1_update_level(s, n);
    } else {
        s->sent &= ~(1ULL << n);
        if (!was && (value & MSIX_CFG_ENABLE) && rp1_source(s, n)) {
            msix_notify(PCI_DEVICE(s), n);
        }
    }
}

static uint64_t rp1_pcie_cfg_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1State *s = opaque;
    hwaddr reg = offset & (APBS_ALIAS_SET / 2 - 1);

    if (reg >= MSIX_CFG0 && reg < MSIX_CFG0 + 4 * RP1_NUM_IRQS) {
        return s->msix_cfg[(reg - MSIX_CFG0) / 4];
    }
    if (reg == INTSTATL || reg == INTSTATH) {
        return extract64(s->level, reg == INTSTATH ? 32 : 0, 32);
    }
    qemu_log_mask(LOG_UNIMP, "rp1: read of PCIe register 0x%" HWADDR_PRIx
                  "\n", offset);
    return 0;
}

static void rp1_pcie_cfg_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    RP1State *s = opaque;
    hwaddr reg = offset & (APBS_ALIAS_SET / 2 - 1);
    int n;

    if (reg < MSIX_CFG0 || reg >= MSIX_CFG0 + 4 * RP1_NUM_IRQS) {
        qemu_log_mask(LOG_UNIMP, "rp1: write of PCIe register 0x%"
                      HWADDR_PRIx "\n", offset);
        return;
    }
    n = (reg - MSIX_CFG0) / 4;
    if ((offset & APBS_ALIAS_CLR) == APBS_ALIAS_CLR) {
        value = s->msix_cfg[n] & ~value;
    } else if (offset & APBS_ALIAS_SET) {
        value |= s->msix_cfg[n];
    }
    rp1_write_msix_cfg(s, n, value);
}

static const MemoryRegionOps rp1_pcie_cfg_ops = {
    .read = rp1_pcie_cfg_read,
    .write = rp1_pcie_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t rp1_sysinfo_read(void *opaque, hwaddr offset, unsigned size)
{
    switch (offset) {
    case 0x0:
        return CHIP_ID_C0;
    case 0x4:
        return PLATFORM_ASIC;
    default:
        return 0;
    }
}

static void rp1_sysinfo_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "rp1: sysinfo is read-only\n");
}

static const MemoryRegionOps rp1_sysinfo_ops = {
    .read = rp1_sysinfo_read,
    .write = rp1_sysinfo_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* the peripherals that are not modelled */
static uint64_t rp1_void_read(void *opaque, hwaddr offset, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "rp1: read of unmodelled 0x%" HWADDR_PRIx "\n",
                  offset);
    return 0;
}

static void rp1_void_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "rp1: write of unmodelled 0x%" HWADDR_PRIx
                  " = 0x%" PRIx64 "\n", offset, value);
}

static const MemoryRegionOps rp1_void_ops = {
    .read = rp1_void_read,
    .write = rp1_void_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static bool rp1_add_child(RP1State *s, SysBusDevice *child, hwaddr base,
                          int irq, Error **errp)
{
    if (!sysbus_realize(child, errp)) {
        return false;
    }
    memory_region_add_subregion(&s->bar1, base,
                                sysbus_mmio_get_region(child, 0));
    if (irq >= 0) {
        sysbus_connect_irq(child, 0, qdev_get_gpio_in(DEVICE(s), irq));
    }
    return true;
}

/*
 * The Ethernet MAC with the design configuration of the chip, its PHY, and
 * the PHY's reset pin on GPIO 32.  Its DMA is the chip's: it needs bus
 * mastering and goes through the root complex's inbound windows.
 */
static bool rp1_realize_eth(RP1State *s, Error **errp)
{
    DeviceState *eth = DEVICE(&s->eth);

    PCIDevice *d = PCI_DEVICE(s);

    object_property_set_link(OBJECT(eth), "dma",
                             OBJECT(&d->bus_master_container_region),
                             &error_abort);
    qemu_configure_nic_device(eth, true, NULL);
    if (!rp1_add_child(s, SYS_BUS_DEVICE(eth), ETH_BASE, RP1_INT_ETH, errp)) {
        return false;
    }
    qdev_connect_gpio_out_named(DEVICE(&s->gpio), "driven-low",
                                ETH_PHY_RESET_PIN,
                                qdev_get_gpio_in_named(eth, "phy-reset", 0));
    return true;
}

static void rp1_init_eth(RP1State *s)
{
    DeviceState *eth;

    object_initialize_child(OBJECT(s), "eth", &s->eth, TYPE_CADENCE_GEM);
    eth = DEVICE(&s->eth);
    qdev_prop_set_uint32(eth, "revision", 0x00070109);
    qdev_prop_set_uint8(eth, "phy-addr", 1);
    qdev_prop_set_uint32(eth, "phy-id", BCM54213PE_ID);
    qdev_prop_set_uint8(eth, "num-type1-screeners", 0);
    qdev_prop_set_uint8(eth, "num-type2-screeners", 0);
    /* as read from the chip, but without large send offload (bit 27) */
    qdev_prop_set_uint32(eth, "dcfg1", 0x08508513);
    qdev_prop_set_uint32(eth, "dcfg2", 0x6eb13fff);
    qdev_prop_set_uint32(eth, "dcfg5", 0x502e5b45);
    qdev_prop_set_uint32(eth, "dcfg6", 0x00820000);
    qdev_prop_set_uint32(eth, "dcfg10", 0x24444444);
    qdev_prop_set_uint32(eth, "tsu-clk-frequency", ETH_TSU_HZ);
    qdev_prop_set_bit(eth, "irq-clear-on-write", true);
    qdev_prop_set_bit(eth, "queue-pointer-readback", true);
    qdev_prop_set_bit(eth, "rx-descriptor-retry", true);
    qdev_prop_set_bit(eth, "checksum-offload", true);
    qdev_prop_set_bit(eth, "tx-length-14bit", true);
}

static bool rp1_realize_usb(RP1State *s, Error **errp)
{
    static const int usb_irqs[RP1_NUM_USB] = { RP1_INT_USB0, RP1_INT_USB1 };
    PCIDevice *d = PCI_DEVICE(s);

    for (int i = 0; i < RP1_NUM_USB; i++) {
        DeviceState *usb = DEVICE(&s->usb[i]);
        SysBusDevice *xhci = SYS_BUS_DEVICE(&s->usb[i].sysbus_xhci);

        object_property_set_link(OBJECT(xhci), "dma",
                                 OBJECT(&d->bus_master_container_region),
                                 &error_abort);
        if (!sysbus_realize(SYS_BUS_DEVICE(usb), errp)) {
            return false;
        }
        memory_region_add_subregion(&s->bar1, USB0_BASE + i * USB_STRIDE,
                                    sysbus_mmio_get_region(SYS_BUS_DEVICE(usb),
                                                           0));
        sysbus_connect_irq(xhci, 0, qdev_get_gpio_in(DEVICE(s), usb_irqs[i]));
    }
    return true;
}

static void rp1_init_usb(RP1State *s)
{
    for (int i = 0; i < RP1_NUM_USB; i++) {
        DeviceState *usb;
        DeviceState *xhci_core;

        object_initialize_child(OBJECT(s), "usb[*]", &s->usb[i],
                                TYPE_USB_DWC3);
        usb = DEVICE(&s->usb[i]);
        usb->id = g_strdup_printf("rp1-usb%d", i);
        DEVICE(&s->usb[i].sysbus_xhci)->id = g_strdup_printf("rp1-xhci%d", i);
        xhci_core = DEVICE(&s->usb[i].sysbus_xhci.xhci);
        qdev_prop_set_uint32(xhci_core, "p2", 2);
        qdev_prop_set_uint32(xhci_core, "p3", 1);
        qdev_prop_set_uint32(usb, "intrs", 1);
        qdev_prop_set_uint32(usb, "slots", 32);
    }
}

static bool rp1_realize_children(RP1State *s, Error **errp)
{
    s->mbox.sram = &s->sram;
    if (!rp1_add_child(s, SYS_BUS_DEVICE(&s->clocks), CLOCKS_BASE, -1,
                       errp) ||
        !rp1_add_child(s, SYS_BUS_DEVICE(&s->gpio), GPIO_BASE,
                       RP1_INT_IO_BANK0, errp) ||
        !rp1_add_child(s, SYS_BUS_DEVICE(&s->mbox), SYSCFG_BASE,
                       RP1_INT_SYSCFG, errp) ||
        !rp1_add_child(s, SYS_BUS_DEVICE(&s->dma), DMA_BASE, RP1_INT_DMA,
                       errp) ||
        !rp1_add_child(s, SYS_BUS_DEVICE(&s->adc), ADC_BASE, -1, errp)) {
        return false;
    }
    for (int i = 1; i < RP1_GPIO_BANKS; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gpio), i,
                           qdev_get_gpio_in(DEVICE(s), RP1_INT_IO_BANK0 + i));
    }
    for (int i = 0; i < RP1_NUM_UARTS; i++) {
        /* serial_hd 0 and 1 are the UARTs of the SoC */
        qdev_prop_set_chr(DEVICE(&s->uart[i]), "chardev", serial_hd(2 + i));
        if (!rp1_add_child(s, SYS_BUS_DEVICE(&s->uart[i]),
                           UART_BASE + i * RP1_BLOCK_SIZE,
                           i ? RP1_INT_UART1 + i - 1 : RP1_INT_UART0, errp)) {
            return false;
        }
    }
    return rp1_realize_eth(s, errp) && rp1_realize_usb(s, errp);
}

static void rp1_init_bars(RP1State *s, Error **errp)
{
    PCIDevice *d = PCI_DEVICE(s);

    memory_region_init(&s->bar0, OBJECT(s), "rp1-bar0", BAR0_SIZE);
    memory_region_init(&s->bar1, OBJECT(s), "rp1-bar1", BAR1_SIZE);
    if (!memory_region_init_ram(&s->sram, OBJECT(s), "rp1-sram", BAR2_SIZE,
                                errp)) {
        return;
    }
    memory_region_init_io(&s->bar1_void, OBJECT(s), &rp1_void_ops, s,
                          "rp1-unimplemented", BAR1_SIZE);
    memory_region_add_subregion_overlap(&s->bar1, 0, &s->bar1_void, -1);
    memory_region_init_io(&s->sysinfo, OBJECT(s), &rp1_sysinfo_ops, s,
                          "rp1-sysinfo", RP1_BLOCK_SIZE);
    memory_region_add_subregion(&s->bar1, SYSINFO_BASE, &s->sysinfo);
    memory_region_init_io(&s->pcie_cfg, OBJECT(s), &rp1_pcie_cfg_ops, s,
                          "rp1-pcie-cfg", RP1_ALIAS_SIZE);
    memory_region_add_subregion(&s->bar1, PCIE_APBS_BASE, &s->pcie_cfg);

    pci_register_bar(d, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);
    pci_register_bar(d, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar1);
    pci_register_bar(d, 2, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->sram);
}

/* Express capability registers as read from the board */
static bool rp1_init_express(PCIDevice *d, Error **errp)
{
    uint8_t *exp = d->config + EXPRESS_CAP_OFFSET;

    if (pcie_endpoint_cap_init(d, EXPRESS_CAP_OFFSET) < 0) {
        error_setg(errp, "rp1: cannot add the PCI Express capability");
        return false;
    }
    pcie_cap_deverr_init(d);
    pci_set_long(exp + PCI_EXP_DEVCAP, 0x00008fc1);
    pci_set_long(exp + PCI_EXP_LNKCAP, 0x0040cc42);
    pci_set_word(exp + PCI_EXP_LNKSTA, 0x1042);
    pci_set_long(exp + PCI_EXP_DEVCAP2, 0x00000010);
    pci_set_long(exp + PCI_EXP_LNKCAP2, 0x00000006);
    pci_set_word(d->wmask + EXPRESS_CAP_OFFSET + PCI_EXP_LNKCTL, 0x01fb);
    pci_set_word(d->wmask + EXPRESS_CAP_OFFSET + PCI_EXP_LNKCTL2, 0xffbf);
    return true;
}

static bool rp1_init_caps(RP1State *s, Error **errp)
{
    PCIDevice *d = PCI_DEVICE(s);
    int pm;

    /* each capability goes to the head of the list: the last one first */
    if (msix_init(d, RP1_NUM_IRQS, &s->bar0, 0, 0, &s->bar0, 0,
                  MSIX_PBA_OFFSET, MSIX_CAP_OFFSET, errp) < 0 ||
        !rp1_init_express(d, errp)) {
        return false;
    }
    pm = pci_add_capability(d, PCI_CAP_ID_PM, PM_CAP_OFFSET, PCI_PM_SIZEOF,
                            errp);
    if (pm < 0) {
        return false;
    }
    pci_set_word(d->config + pm + PCI_PM_PMC, 0xdbc3);
    pci_set_word(d->config + pm + PCI_PM_CTRL, 0x0008);
    pci_set_word(d->wmask + pm + PCI_PM_CTRL, PCI_PM_CTRL_STATE_MASK |
                 PCI_PM_CTRL_PME_ENABLE);
    if (pcie_aer_init(d, PCI_ERR_VER, 0x100, PCI_ERR_SIZEOF, errp) < 0) {
        return false;
    }
    return true;
}

static void rp1_realize(PCIDevice *d, Error **errp)
{
    RP1State *s = RP1(d);
    Error *err = NULL;

    pci_set_word(d->config + PCI_SUBSYSTEM_VENDOR_ID, 0);
    pci_set_word(d->config + PCI_SUBSYSTEM_ID, 0);
    pci_config_set_interrupt_pin(d->config, 1);

    rp1_init_bars(s, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    if (!rp1_init_caps(s, errp)) {
        return;
    }
    for (int i = 0; i < RP1_NUM_IRQS; i++) {
        msix_vector_use(d, i);
    }
    rp1_realize_children(s, errp);
}

static void rp1_write_config(PCIDevice *d, uint32_t address, uint32_t value,
                             int len)
{
    pci_default_write_config(d, address, value, len);
    pcie_aer_write_config(d, address, value, len);
}

static void rp1_reset(DeviceState *dev)
{
    RP1State *s = RP1(dev);

    memset(s->msix_cfg, 0, sizeof(s->msix_cfg));
    s->sent = 0;
    /* a reset of the function resets the whole chip */
    device_cold_reset(DEVICE(&s->clocks));
    device_cold_reset(DEVICE(&s->gpio));
    device_cold_reset(DEVICE(&s->mbox));
    device_cold_reset(DEVICE(&s->dma));
    device_cold_reset(DEVICE(&s->adc));
    device_cold_reset(DEVICE(&s->eth));
    for (int i = 0; i < RP1_NUM_UARTS; i++) {
        device_cold_reset(DEVICE(&s->uart[i]));
    }
    for (int i = 0; i < RP1_NUM_USB; i++) {
        device_cold_reset(DEVICE(&s->usb[i]));
    }
    /* every source is quiet now; the PL011 does not say so on reset */
    s->level = 0;
    pcie_cap_deverr_reset(PCI_DEVICE(s));
}

static void rp1_init(Object *obj)
{
    RP1State *s = RP1(obj);

    qdev_init_gpio_in(DEVICE(obj), rp1_set_irq, RP1_NUM_IRQS);
    object_initialize_child(obj, "clocks", &s->clocks, TYPE_RP1_CLOCKS);
    object_initialize_child(obj, "gpio", &s->gpio, TYPE_RP1_GPIO);
    object_initialize_child(obj, "mbox", &s->mbox, TYPE_RP1_MBOX);
    object_initialize_child(obj, "dma", &s->dma, TYPE_RP1_DMA);
    object_initialize_child(obj, "adc", &s->adc, TYPE_RP1_ADC);
    for (int i = 0; i < RP1_NUM_UARTS; i++) {
        object_initialize_child(obj, "uart[*]", &s->uart[i], TYPE_PL011);
    }
    rp1_init_eth(s);
    rp1_init_usb(s);
    PCI_DEVICE(obj)->cap_present |= QEMU_PCI_CAP_EXPRESS;
}

static const VMStateDescription vmstate_rp1 = {
    .name = TYPE_RP1,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, RP1State),
        VMSTATE_MSIX(parent_obj, RP1State),
        VMSTATE_STRUCT(parent_obj.exp.aer_log, RP1State, 0,
                       vmstate_pcie_aer_log, PCIEAERLog),
        VMSTATE_UINT32_ARRAY(msix_cfg, RP1State, RP1_NUM_IRQS),
        VMSTATE_UINT64(level, RP1State),
        VMSTATE_UINT64(sent, RP1State),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->vendor_id = PCI_VENDOR_ID_RPI;
    k->device_id = PCI_DEVICE_ID_RP1_C0;
    k->class_id = PCI_CLASS_NETWORK_ETHERNET;
    k->realize = rp1_realize;
    k->config_write = rp1_write_config;
    dc->desc = "Raspberry Pi RP1 I/O controller";
    dc->vmsd = &vmstate_rp1;
    dc->user_creatable = false;
    dc->hotpluggable = false;
    device_class_set_legacy_reset(dc, rp1_reset);
}

static const TypeInfo rp1_types[] = {
    {
        .name          = TYPE_RP1,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(RP1State),
        .instance_init = rp1_init,
        .class_init    = rp1_class_init,
        .interfaces    = (InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { }
        },
    },
};

DEFINE_TYPES(rp1_types)
