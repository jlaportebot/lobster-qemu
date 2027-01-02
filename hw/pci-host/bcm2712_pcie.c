/*
 * BCM2712 PCIe root complex (brcm,bcm2712-pcie), as
 * drivers/pci/controller/pcie-brcmstb.c drives it
 *
 * The CPU sees PCI memory only through the outbound windows the driver
 * programs, and an endpoint reaches the machine only through the inbound
 * ones.  Configuration space of the root port is at the start of the register
 * block, that of everything below it behind the index and data registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_port.h"
#include "hw/pci-host/bcm2712_pcie.h"
#include "migration/vmstate.h"
#include "exec/address-spaces.h"

/* Configuration space ends where the controller's own view of it starts */
#define BCM2712_PCI_VENDOR_ID   0x14e4
#define ROOT_CONFIG_SIZE        0x400
#define RC_CFG_ID_VAL3          0x043c
#define RC_CFG_LINK_CAP         0x04dc
#define RC_DL_MDIO_WR_DATA      0x1104
#define RC_DL_MDIO_RD_DATA      0x1108
#define MDIO_DONE               (1u << 31)
#define MISC_MEM_WIN0_LO        0x400c
#define MISC_RC_BAR1_LO         0x402c
#define MISC_PCIE_CTRL          0x4064
#define PCIE_CTRL_PERSTB        (1u << 2)
#define MISC_PCIE_STATUS        0x4068
#define PCIE_STATUS_PHYLINKUP   (1u << 4)
#define PCIE_STATUS_DL_ACTIVE   (1u << 5)
#define PCIE_STATUS_RC_MODE     (1u << 7)
#define MISC_REVISION           0x406c
#define HW_REVISION             0x0700
#define MISC_MEM_WIN0_BASE_LIMIT 0x4070
#define MISC_MEM_WIN0_BASE_HI   0x4080
#define MISC_MEM_WIN0_LIMIT_HI  0x4084
#define MISC_UBUS_BAR1_REMAP    0x40ac
#define MISC_RC_BAR4_LO         0x40d4
#define MISC_UBUS_BAR4_REMAP    0x410c
#define UBUS_REMAP_ENABLE       1u
#define NUM_INBOUND             10
#define EXT_CFG_DATA            0x8000
#define EXT_CFG_INDEX           0x9000

#define REG(s, offset) ((s)->regs[(offset) / 4])

/* Express capability of the root port and its registers, from the board */
#define RP_EXP_CAP              0xac
#define RP_DEVCAP               0x00008002
#define RP_LNKCAP               0x0064c842
#define RP_LNKSTA               0x1042
#define RP_DEVCAP2              0x0008083f
#define RP_LNKCAP2              0x80000006

#define TYPE_BCM2712_PCIE_IOMMU "bcm2712-pcie-iommu"

typedef struct BCM2712RootPort {
    PCIBridge parent_obj;
} BCM2712RootPort;

PCIBus *bcm2712_pcie_endpoint_bus(BCM2712PCIeState *s)
{
    return pci_bridge_get_sec_bus(s->root_port);
}

static bool bcm2712_pcie_link_up(BCM2712PCIeState *s)
{
    return !s->bridge_reset && (REG(s, MISC_PCIE_CTRL) & PCIE_CTRL_PERSTB) &&
           bcm2712_pcie_endpoint_bus(s)->devices[0];
}

static void bcm2712_pcie_update_window(BCM2712PCIeState *s, int n)
{
    uint32_t base_limit = REG(s, MISC_MEM_WIN0_BASE_LIMIT + 4 * n);
    uint64_t base_hi = REG(s, MISC_MEM_WIN0_BASE_HI + 8 * n) & 0xff;
    uint64_t limit_hi = REG(s, MISC_MEM_WIN0_LIMIT_HI + 8 * n) & 0xff;
    uint64_t first = base_hi << 12 | extract32(base_limit, 4, 12);
    uint64_t last = limit_hi << 12 | extract32(base_limit, 20, 12);
    uint64_t pci = REG(s, MISC_MEM_WIN0_LO + 8 * n) |
                   (uint64_t)REG(s, MISC_MEM_WIN0_LO + 4 + 8 * n) << 32;
    uint64_t size = (last - first + 1) * MiB;
    bool enabled = (base_limit || base_hi || limit_hi) && last >= first &&
                   pci + size > pci;

    memory_region_transaction_begin();
    memory_region_set_enabled(&s->outbound[n], enabled);
    if (enabled) {
        memory_region_set_size(&s->outbound[n], size);
        memory_region_set_alias_offset(&s->outbound[n], pci);
        memory_region_set_address(&s->outbound[n], first * MiB);
    }
    memory_region_transaction_commit();
}

static void bcm2712_pcie_update_windows(BCM2712PCIeState *s)
{
    for (int n = 0; n < BCM2712_PCIE_NUM_OUTBOUND; n++) {
        bcm2712_pcie_update_window(s, n);
    }
}

/* The size field of an inbound window is not linear */
static uint64_t bcm2712_pcie_inbound_size(uint32_t code)
{
    if (code >= 0x1c) {
        return 4 * KiB << (code - 0x1c);
    }
    return code && code <= 21 ? 64 * KiB << (code - 1) : 0;
}

/* Where an endpoint's access to addr ends up, if a window covers it */
static bool bcm2712_pcie_inbound(BCM2712PCIeState *s, hwaddr addr,
                                 hwaddr *target)
{
    for (int n = 0; n < NUM_INBOUND; n++) {
        int bar = n < 3 ? MISC_RC_BAR1_LO + 8 * n
                        : MISC_RC_BAR4_LO + 8 * (n - 3);
        int remap = n < 3 ? MISC_UBUS_BAR1_REMAP + 8 * n
                          : MISC_UBUS_BAR4_REMAP + 8 * (n - 3);
        uint64_t size = bcm2712_pcie_inbound_size(REG(s, bar) & 0x1f);
        uint64_t base = (REG(s, bar) & ~0x1fu) |
                        (uint64_t)REG(s, bar + 4) << 32;

        if (!(REG(s, remap) & UBUS_REMAP_ENABLE) || addr < base ||
            addr - base >= size) {
            continue;
        }
        *target = ((REG(s, remap) & ~0xfffu) |
                   (uint64_t)REG(s, remap + 4) << 32) + (addr - base);
        return true;
    }
    return false;
}

static IOMMUTLBEntry bcm2712_pcie_translate(IOMMUMemoryRegion *iommu,
                                            hwaddr addr,
                                            IOMMUAccessFlags flag,
                                            int iommu_idx)
{
    BCM2712PCIeState *s = container_of(iommu, BCM2712PCIeState, dma_mr);
    IOMMUTLBEntry entry = {
        .target_as = &address_space_memory,
        .iova = addr & ~0xfffULL,
        .addr_mask = 0xfff,
        .perm = IOMMU_NONE,
    };
    hwaddr target;

    if (bcm2712_pcie_inbound(s, addr, &target)) {
        entry.translated_addr = target & ~0xfffULL;
        entry.perm = IOMMU_RW;
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm2712-pcie: no inbound window for "
                      "0x%" HWADDR_PRIx "\n", addr);
    }
    return entry;
}

static AddressSpace *bcm2712_pcie_dma_as(PCIBus *bus, void *opaque, int devfn)
{
    BCM2712PCIeState *s = opaque;

    return &s->dma_as;
}

static const PCIIOMMUOps bcm2712_pcie_iommu_ops = {
    .get_address_space = bcm2712_pcie_dma_as,
};

/* The device behind the index register, if the link lets it answer */
static PCIDevice *bcm2712_pcie_ext_device(BCM2712PCIeState *s)
{
    uint32_t index = REG(s, EXT_CFG_INDEX);
    int bus = extract32(index, 20, 8);

    if (!bus || !bcm2712_pcie_link_up(s)) {
        return NULL;
    }
    return pci_find_device(PCI_HOST_BRIDGE(s)->bus, bus,
                           extract32(index, 12, 8));
}

static uint64_t bcm2712_pcie_reg_read(BCM2712PCIeState *s, hwaddr offset)
{
    uint8_t *config = PCI_DEVICE(s->root_port)->config;

    switch (offset) {
    case RC_CFG_LINK_CAP:
        return pci_get_long(config + RP_EXP_CAP + PCI_EXP_LNKCAP);
    case RC_DL_MDIO_WR_DATA:
        return REG(s, offset) & ~MDIO_DONE;
    case RC_DL_MDIO_RD_DATA:
        return REG(s, offset) | MDIO_DONE;
    case MISC_PCIE_STATUS:
        return PCIE_STATUS_RC_MODE | (bcm2712_pcie_link_up(s) ?
               PCIE_STATUS_PHYLINKUP | PCIE_STATUS_DL_ACTIVE : 0);
    case MISC_REVISION:
        return HW_REVISION;
    default:
        return REG(s, offset);
    }
}

static uint64_t bcm2712_pcie_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712PCIeState *s = opaque;

    if (offset < ROOT_CONFIG_SIZE) {
        return pci_host_config_read_common(PCI_DEVICE(s->root_port), offset,
                                           PCIE_CONFIG_SPACE_SIZE, size);
    }
    if (offset >= EXT_CFG_DATA && offset < EXT_CFG_DATA + 4 * KiB) {
        PCIDevice *dev = bcm2712_pcie_ext_device(s);

        if (!dev) {
            return MAKE_64BIT_MASK(0, size * 8);
        }
        return pci_host_config_read_common(dev, offset - EXT_CFG_DATA,
                                           pci_config_size(dev), size);
    }
    return extract64(bcm2712_pcie_reg_read(s, offset & ~3),
                     (offset & 3) * 8, size * 8);
}

/* PERST# is a cold reset of everything behind the root port */
static void bcm2712_pcie_assert_perst(BCM2712PCIeState *s)
{
    bus_cold_reset(BUS(bcm2712_pcie_endpoint_bus(s)));
}

static void bcm2712_pcie_reg_write(BCM2712PCIeState *s, hwaddr offset,
                                   uint32_t value)
{
    uint8_t *config = PCI_DEVICE(s->root_port)->config;
    uint32_t old = REG(s, offset);

    REG(s, offset) = value;
    switch (offset) {
    case RC_CFG_ID_VAL3:
        pci_set_byte(config + PCI_CLASS_PROG, value);
        pci_set_word(config + PCI_CLASS_DEVICE, value >> 8);
        break;
    case RC_CFG_LINK_CAP:
        pci_set_long(config + RP_EXP_CAP + PCI_EXP_LNKCAP, value);
        break;
    case MISC_PCIE_CTRL:
        if ((old & PCIE_CTRL_PERSTB) && !(value & PCIE_CTRL_PERSTB)) {
            bcm2712_pcie_assert_perst(s);
        }
        break;
    case MISC_MEM_WIN0_LO ... MISC_MEM_WIN0_LO + 0x1c:
    case MISC_MEM_WIN0_BASE_LIMIT ... MISC_MEM_WIN0_LIMIT_HI + 0x18:
        bcm2712_pcie_update_windows(s);
        break;
    default:
        break;
    }
}

static void bcm2712_pcie_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    BCM2712PCIeState *s = opaque;
    int shift = (offset & 3) * 8;

    if (s->bridge_reset) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm2712-pcie: write to 0x%"
                      HWADDR_PRIx " while in reset\n", offset);
        return;
    }
    if (offset < ROOT_CONFIG_SIZE) {
        pci_host_config_write_common(PCI_DEVICE(s->root_port), offset,
                                     PCIE_CONFIG_SPACE_SIZE, value, size);
        return;
    }
    if (offset >= EXT_CFG_DATA && offset < EXT_CFG_DATA + 4 * KiB) {
        PCIDevice *dev = bcm2712_pcie_ext_device(s);

        if (dev) {
            pci_host_config_write_common(dev, offset - EXT_CFG_DATA,
                                         pci_config_size(dev), value, size);
        }
        return;
    }
    bcm2712_pcie_reg_write(s, offset & ~3,
                           deposit32(REG(s, offset & ~3), shift, size * 8,
                                     value));
}

static const MemoryRegionOps bcm2712_pcie_ops = {
    .read = bcm2712_pcie_read,
    .write = bcm2712_pcie_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* UBUS error replies are suppressed: nothing claiming reads as all ones */
static uint64_t bcm2712_pcie_void_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    return MAKE_64BIT_MASK(0, size * 8);
}

static void bcm2712_pcie_void_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
}

static const MemoryRegionOps bcm2712_pcie_void_ops = {
    .read = bcm2712_pcie_void_read,
    .write = bcm2712_pcie_void_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void bcm2712_pcie_clear(BCM2712PCIeState *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    bcm2712_pcie_update_windows(s);
}

/* The "bridge" line of the reset controller */
static void bcm2712_pcie_bridge_reset(void *opaque, int line, int level)
{
    BCM2712PCIeState *s = opaque;

    if (level && !s->bridge_reset) {
        bcm2712_pcie_assert_perst(s);
        pci_device_reset(PCI_DEVICE(s->root_port));
        bcm2712_pcie_clear(s);
    }
    s->bridge_reset = level;
}

static void bcm2712_pcie_reset(DeviceState *dev)
{
    BCM2712PCIeState *s = BCM2712_PCIE(dev);

    s->bridge_reset = false;
    bcm2712_pcie_clear(s);
}

static void bcm2712_pcie_set_irq(void *opaque, int pin, int level)
{
    BCM2712PCIeState *s = opaque;

    qemu_set_irq(s->intx[pin], level);
}

static int bcm2712_pcie_map_irq(PCIDevice *dev, int pin)
{
    return pin;
}

/* The register block and the lines towards the board */
static void bcm2712_pcie_init_pins(BCM2712PCIeState *s)
{
    DeviceState *dev = DEVICE(s);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &bcm2712_pcie_ops, s,
                          TYPE_BCM2712_PCIE, BCM2712_PCIE_REGS_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    for (int i = 0; i < PCI_NUM_PINS; i++) {
        sysbus_init_irq(sbd, &s->intx[i]);
    }
    qdev_init_gpio_in_named(dev, bcm2712_pcie_bridge_reset, "bridge-reset", 1);
}

/* The PCI memory space and the CPU's windows into it */
static void bcm2712_pcie_init_outbound(BCM2712PCIeState *s)
{
    memory_region_init(&s->pci_mem, OBJECT(s), "bcm2712-pcie-mem", UINT64_MAX);
    memory_region_init_io(&s->pci_mem_void, OBJECT(s), &bcm2712_pcie_void_ops,
                          s, "bcm2712-pcie-void", UINT64_MAX);
    memory_region_add_subregion_overlap(&s->pci_mem, 0, &s->pci_mem_void,
                                        -1000);
    memory_region_init(&s->pci_io, OBJECT(s), "bcm2712-pcie-io", 64 * KiB);

    for (int n = 0; n < BCM2712_PCIE_NUM_OUTBOUND; n++) {
        g_autofree char *name = g_strdup_printf("bcm2712-pcie-window%d", n);

        memory_region_init_alias(&s->outbound[n], OBJECT(s), name,
                                 &s->pci_mem, 0, MiB);
        memory_region_set_enabled(&s->outbound[n], false);
        /* below the RAM and the registers, whatever the guest programs */
        memory_region_add_subregion_overlap(get_system_memory(), 0,
                                            &s->outbound[n], -1);
    }
}

/* The root bus, with every master on it behind the inbound windows */
static void bcm2712_pcie_init_bus(BCM2712PCIeState *s)
{
    DeviceState *dev = DEVICE(s);
    PCIHostState *host = PCI_HOST_BRIDGE(dev);
    g_autofree char *root_name = g_strdup_printf("%s-root", s->bus_name);

    host->bus = pci_register_root_bus(dev, root_name, bcm2712_pcie_set_irq,
                                      bcm2712_pcie_map_irq, s, &s->pci_mem,
                                      &s->pci_io, 0, PCI_NUM_PINS,
                                      TYPE_PCIE_BUS);
    /*
     * The bus is only marked so when it is realized, after this device: too
     * late for the buses below the root port, which inherit the mark.
     */
    host->bus->flags |= PCI_BUS_EXTENDED_CONFIG_SPACE;

    memory_region_init_iommu(&s->dma_mr, sizeof(s->dma_mr),
                             TYPE_BCM2712_PCIE_IOMMU, OBJECT(s),
                             "bcm2712-pcie-inbound", UINT64_MAX);
    address_space_init(&s->dma_as, MEMORY_REGION(&s->dma_mr),
                       "bcm2712-pcie-dma");
    pci_setup_iommu(host->bus, &bcm2712_pcie_iommu_ops, s);
}

static void bcm2712_pcie_realize(DeviceState *dev, Error **errp)
{
    BCM2712PCIeState *s = BCM2712_PCIE(dev);
    PCIHostState *host = PCI_HOST_BRIDGE(dev);
    PCIDevice *port;

    bcm2712_pcie_init_pins(s);
    bcm2712_pcie_init_outbound(s);
    bcm2712_pcie_init_bus(s);

    port = pci_new(PCI_DEVFN(0, 0), TYPE_BCM2712_ROOT_PORT);
    object_property_add_child(OBJECT(s), "root-port", OBJECT(port));
    pci_bridge_map_irq(PCI_BRIDGE(port), s->bus_name, pci_swizzle_map_irq_fn);
    if (!pci_realize_and_unref(port, host->bus, errp)) {
        return;
    }
    s->root_port = PCI_BRIDGE(port);
    /* nothing else sits beside the root port: -device goes below a port */
    host->bus->slot_reserved_mask = ~1u;
}

static int bcm2712_pcie_post_load(void *opaque, int version_id)
{
    bcm2712_pcie_update_windows(opaque);
    return 0;
}

static const VMStateDescription vmstate_bcm2712_pcie = {
    .name = TYPE_BCM2712_PCIE,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = bcm2712_pcie_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, BCM2712PCIeState,
                             BCM2712_PCIE_REGS_SIZE / 4),
        VMSTATE_BOOL(bridge_reset, BCM2712PCIeState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property bcm2712_pcie_properties[] = {
    DEFINE_PROP_STRING("bus-name", BCM2712PCIeState, bus_name),
};

static void bcm2712_pcie_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_pcie_realize;
    dc->vmsd = &vmstate_bcm2712_pcie;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, bcm2712_pcie_reset);
    device_class_set_props(dc, bcm2712_pcie_properties);
}

/* A read-only extended capability whose dwords are those of the board */
static void bcm2712_root_port_ext_cap(PCIDevice *d, uint16_t id,
                                      uint16_t offset, uint16_t size,
                                      const uint32_t *value, int count)
{
    pcie_add_capability(d, id, 1, offset, size);
    for (int i = 0; i < count; i++) {
        pci_set_long(d->config + offset + 4 + 4 * i, value[i]);
    }
}

static void bcm2712_root_port_ext_caps(PCIDevice *d)
{
    static const uint32_t vc[] = { 0, 0, 0, 0x800000ff };
    static const uint32_t vendor[] = { 0x02800000 };
    static const uint32_t l1ss[] = { 0x0028081f, 0x00000100, 0x00000028 };
    static const uint32_t secondary[] = { 0, 0, 0x777f777f, 0x777f777f };

    bcm2712_root_port_ext_cap(d, PCI_EXT_CAP_ID_VC, 0x160, 0x20, vc,
                              ARRAY_SIZE(vc));
    bcm2712_root_port_ext_cap(d, PCI_EXT_CAP_ID_VNDR, 0x180, 0x28, vendor,
                              ARRAY_SIZE(vendor));
    /* the driver sets the byte order of its inbound window here */
    pci_set_long(d->wmask + 0x188, 0xf);
    bcm2712_root_port_ext_cap(d, PCI_EXT_CAP_ID_L1SS, 0x240, 0x10, l1ss,
                              ARRAY_SIZE(l1ss));
    pci_set_long(d->wmask + 0x248, 0xffffffff);
    pci_set_long(d->wmask + 0x24c, 0x000000fb);
    bcm2712_root_port_ext_cap(d, PCI_EXT_CAP_ID_SECPCI, 0x300, 0x14,
                              secondary, ARRAY_SIZE(secondary));
}

/*
 * The class code and the link capabilities are read-only through config space,
 * but the chip's vendor registers change them: a reset restores them and
 * loading a snapshot must not require the values the destination started with.
 */
static void bcm2712_root_port_defaults(PCIDevice *d)
{
    pci_set_byte(d->config + PCI_CLASS_PROG, 0);
    pci_set_word(d->config + PCI_CLASS_DEVICE, PCI_CLASS_BRIDGE_PCI);
    pci_set_long(d->config + RP_EXP_CAP + PCI_EXP_LNKCAP, RP_LNKCAP);
}

static bool bcm2712_root_port_express(PCIDevice *d, Error **errp)
{
    uint8_t *exp = d->config + RP_EXP_CAP;

    if (pcie_cap_init(d, RP_EXP_CAP, PCI_EXP_TYPE_ROOT_PORT, 0, errp) < 0) {
        return false;
    }
    pcie_cap_deverr_init(d);
    pcie_cap_root_init(d);
    pci_set_long(exp + PCI_EXP_DEVCAP, RP_DEVCAP);
    pci_set_long(d->cmask + RP_EXP_CAP + PCI_EXP_LNKCAP, 0);
    pci_set_word(exp + PCI_EXP_LNKSTA, RP_LNKSTA);
    pci_set_long(exp + PCI_EXP_DEVCAP2, RP_DEVCAP2);
    pci_set_long(exp + PCI_EXP_LNKCAP2, RP_LNKCAP2);
    pci_set_word(exp + PCI_EXP_RTCAP, PCI_EXP_RTCAP_CRSVIS);
    pci_set_word(d->wmask + RP_EXP_CAP + PCI_EXP_LNKCTL, 0x01fb);
    pci_set_word(d->wmask + RP_EXP_CAP + PCI_EXP_LNKCTL2, 0xffbf);
    return true;
}

static void bcm2712_root_port_realize(PCIDevice *d, Error **errp)
{
    int pm;

    pci_config_set_interrupt_pin(d->config, 1);
    pci_bridge_initfn(d, TYPE_PCIE_BUS);
    /* no I/O window: the device tree has no I/O space */
    pci_set_byte(d->wmask + PCI_IO_BASE, 0);
    pci_set_byte(d->wmask + PCI_IO_LIMIT, 0);
    pci_set_byte(d->config + PCI_IO_BASE, 0);
    pci_set_byte(d->config + PCI_IO_LIMIT, 0);
    pci_set_word(d->config + PCI_STATUS, 0);

    pci_set_byte(d->cmask + PCI_CLASS_PROG, 0);
    pci_set_word(d->cmask + PCI_CLASS_DEVICE, 0);
    /* each capability goes to the head of the list: the last one first */
    if (!bcm2712_root_port_express(d, errp)) {
        return;
    }
    pm = pci_add_capability(d, PCI_CAP_ID_PM, 0x48, PCI_PM_SIZEOF, errp);
    if (pm < 0) {
        return;
    }
    pci_set_word(d->config + pm + PCI_PM_PMC, 0x4813);
    pci_set_word(d->config + pm + PCI_PM_CTRL, 0x2008);
    pci_set_word(d->wmask + pm + PCI_PM_CTRL, PCI_PM_CTRL_STATE_MASK |
                 PCI_PM_CTRL_PME_ENABLE);

    if (pcie_aer_init(d, 1, 0x100, PCI_ERR_SIZEOF, errp) < 0) {
        return;
    }
    pcie_aer_root_init(d);
    bcm2712_root_port_ext_caps(d);
    bcm2712_root_port_defaults(d);
}

static void bcm2712_root_port_write_config(PCIDevice *d, uint32_t address,
                                           uint32_t value, int len)
{
    uint32_t root_cmd =
        pci_get_long(d->config + d->exp.aer_cap + PCI_ERR_ROOT_COMMAND);

    pci_bridge_write_config(d, address, value, len);
    pcie_aer_write_config(d, address, value, len);
    pcie_aer_root_write_config(d, address, value, len, root_cmd);
}

static void bcm2712_root_port_reset(DeviceState *dev)
{
    PCIDevice *d = PCI_DEVICE(dev);

    pcie_cap_deverr_reset(d);
    pcie_cap_root_reset(d);
    pcie_aer_root_reset(d);
    pci_bridge_reset(dev);
    pci_bridge_disable_base_limit(d);
    bcm2712_root_port_defaults(d);
    /* these read as zero on the chip */
    pci_set_byte(d->config + PCI_IO_BASE, 0);
    pci_set_word(d->config + PCI_SEC_STATUS, 0);
}

static const VMStateDescription vmstate_bcm2712_root_port = {
    .name = TYPE_BCM2712_ROOT_PORT,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = pcie_cap_slot_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj.parent_obj, BCM2712RootPort),
        VMSTATE_STRUCT(parent_obj.parent_obj.exp.aer_log, BCM2712RootPort, 0,
                       vmstate_pcie_aer_log, PCIEAERLog),
        VMSTATE_END_OF_LIST()
    }
};

static void bcm2712_root_port_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->vendor_id = BCM2712_PCI_VENDOR_ID;
    k->device_id = 0x2712;
    k->revision = 0x30;
    k->class_id = PCI_CLASS_BRIDGE_PCI;
    k->realize = bcm2712_root_port_realize;
    k->exit = pci_bridge_exitfn;
    k->config_write = bcm2712_root_port_write_config;
    dc->vmsd = &vmstate_bcm2712_root_port;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, bcm2712_root_port_reset);
}

static void bcm2712_pcie_iommu_class_init(ObjectClass *oc, void *data)
{
    IOMMUMemoryRegionClass *imrc = IOMMU_MEMORY_REGION_CLASS(oc);

    imrc->translate = bcm2712_pcie_translate;
}

static const TypeInfo bcm2712_pcie_types[] = {
    {
        .name          = TYPE_BCM2712_PCIE,
        .parent        = TYPE_PCI_HOST_BRIDGE,
        .instance_size = sizeof(BCM2712PCIeState),
        .class_init    = bcm2712_pcie_class_init,
    }, {
        .name          = TYPE_BCM2712_ROOT_PORT,
        .parent        = TYPE_PCI_BRIDGE,
        .instance_size = sizeof(BCM2712RootPort),
        .class_init    = bcm2712_root_port_class_init,
        .interfaces    = (InterfaceInfo[]) {
            { INTERFACE_PCIE_DEVICE },
            { }
        },
    }, {
        .name          = TYPE_BCM2712_PCIE_IOMMU,
        .parent        = TYPE_IOMMU_MEMORY_REGION,
        .class_init    = bcm2712_pcie_iommu_class_init,
    },
};

DEFINE_TYPES(bcm2712_pcie_types)
