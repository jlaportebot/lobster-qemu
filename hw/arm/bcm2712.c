/*
 * BCM2712 SoC emulation (Raspberry Pi 5)
 *
 * Copyright (C) 2025 Mister Lobster
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "hw/arm/bcm2712.h"
#include "hw/sysbus.h"
#include "hw/qdev-properties.h"
#include "hw/misc/unimp.h"
#include "hw/misc/bcm2712_iommu.h"
#include "hw/misc/bcm2712_avs.h"
#include "hw/misc/bcm2712_rescal.h"
#include "hw/misc/bcm2712_reset.h"
#include "hw/intc/bcm2712_mip.h"
#include "hw/misc/rp1.h"
#include "hw/pci-host/bcm2712_pcie.h"
#include "hw/irq.h"
#include "hw/intc/arm_gic.h"
#include "hw/arm/bcm2712_peripherals.h"
#include "hw/boards.h"
#include "trace.h"
#include "target/arm/cpu.h"
#include "target/arm/kvm_arm.h"
#include "system/kvm.h"

/* GIC-400 interrupt assignments — defined in bcm2712_peripherals.h */
#define GIC_SPI_INTERRUPT_TIMER0 64
#define GIC_SPI_INTERRUPT_TIMER1 65
#define GIC_SPI_INTERRUPT_TIMER2 66
#define GIC_SPI_INTERRUPT_TIMER3 67
#define GIC_SPI_INTERRUPT_DWC2 73
#define GIC_SPI_INTERRUPT_I2C 117
#define GIC_SPI_INTERRUPT_SPI 118

/*
 * Timer PPIs from the /timer node of bcm2712-rpi-5-b.dtb, in its order:
 * secure, non-secure physical, virtual, hypervisor.
 */
#define PPI_SEC_TIMER 13
#define PPI_PHYS_TIMER 14
#define PPI_VIRT_TIMER 11
#define PPI_HYP_TIMER 10
/* The EL2 virtual timer (VHE) is not in the device tree: architected PPI */
#define PPI_HYPVIRT_TIMER 12
#define PPI_MAINTENANCE 9

/* LobsterOS takes CNTP on PPI 13 and CNTV on PPI 14 */
#define PPI_LOBSTER_PHYS_TIMER 13
#define PPI_LOBSTER_VIRT_TIMER 14
#define PPI_LOBSTER_HYP_TIMER 15

/*
 * /soc@107c000000 ranges put child address 0 at CPU address 0x1000000000, so
 * the unit address 0x107c000000 is where the peripherals at 0x7c000000 appear.
 */
#define BCM2712_SCB_BASE 0x107c000000ULL

/*
 * Catch-all for the low /axi and /soc registers (IOMMUs, DMA, PCIe root
 * complexes, MMC, reset); V3D at 0x1002000000 and above is outside it.
 */
#define BCM2712_AXI_BASE 0x1000000000ULL
#define BCM2712_AXI_SIZE 0x02000000ULL

/* mmc@fff000 and mmc@1100000: "host" at the node address, "cfg" above it */
#define BCM2712_SDHCI_SD_BASE   0x1000fff000ULL
#define BCM2712_SDHCI_SDIO_BASE 0x1001100000ULL
#define BCM2712_SDHCI_CFG_OFFSET 0x400
#define GIC_SPI_INTERRUPT_SDHCI_SD   273
#define GIC_SPI_INTERRUPT_SDHCI_SDIO 274
/* cd-gpios of mmc@fff000: gpio@7d517c00 line 5, active low */
#define BCM2712_SD_CDET_N_LINE 5

/* reset-controller@119500, and the iommu@ and iommuc@ nodes of /axi */
#define BCM2712_RESCAL_BASE 0x1000119500ULL
#define BCM2712_IOMMUC_BASE 0x1000005b00ULL
static const hwaddr bcm2712_iommu_bases[] = {
    0x1000005100ULL, 0x1000005200ULL, 0x1000005280ULL,
};

#define BCM2712_MBOX_OFFSET 0x13880
#define BCM2712_MBOX_SIZE 0x40
/* Above the VideoCore RAM and peripheral aliases of the GPU bus */
#define BCM2712_DMA_IDENTITY_PRIORITY 2

static void bcm2712_gic_set_irq(void *opaque, int irq, int level)
{
    BCM2712State *s = (BCM2712State *)opaque;
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->gic), irq), level);
}

/*
 * Needs the CPUs realized and the in-kernel GIC created.  KVM raises the
 * physical/virtual timers on INTIDs 30/27, as the device tree says; LobsterOS
 * is wired for its own layout, so move them there for it.
 */
static void bcm2712_kvm_cpu_post_init(BCM2712State *s)
{
    BCM283XBaseState *s_base = BCM283X_BASE(s);

    for (int i = 0; i < 4; i++) {
        ARMCPU *cpu = ARM_CPU(&s_base->cpu[i].core);

        if (s->lobster_compat) {
            kvm_arm_timer_set_irq(cpu, true,
                                  GIC_NR_SGIS + PPI_LOBSTER_PHYS_TIMER);
            kvm_arm_timer_set_irq(cpu, false,
                                  GIC_NR_SGIS + PPI_LOBSTER_VIRT_TIMER);
        }
        if (!cpu->has_pmu) {
            continue;
        }
        kvm_arm_pmu_set_irq(cpu, GIC_NR_SGIS + VIRTUAL_PMU_IRQ);
        kvm_arm_pmu_init(cpu);
    }
}

static void bcm2712_connect_timers(BCM2712State *s, ARMCPU *cpu, int n)
{
    DeviceState *gicdev = DEVICE(&s->gic);
    int phys = s->lobster_compat ? PPI_LOBSTER_PHYS_TIMER : PPI_PHYS_TIMER;
    int virt = s->lobster_compat ? PPI_LOBSTER_VIRT_TIMER : PPI_VIRT_TIMER;
    int hyp = s->lobster_compat ? PPI_LOBSTER_HYP_TIMER : PPI_HYP_TIMER;

    qdev_connect_gpio_out(DEVICE(cpu), GTIMER_PHYS,
                          qdev_get_gpio_in(gicdev, PPI(n, phys)));
    qdev_connect_gpio_out(DEVICE(cpu), GTIMER_VIRT,
                          qdev_get_gpio_in(gicdev, PPI(n, virt)));
    qdev_connect_gpio_out(DEVICE(cpu), GTIMER_HYP,
                          qdev_get_gpio_in(gicdev, PPI(n, hyp)));
    if (!s->lobster_compat) {
        qdev_connect_gpio_out(DEVICE(cpu), GTIMER_SEC,
                              qdev_get_gpio_in(gicdev, PPI(n, PPI_SEC_TIMER)));
        qdev_connect_gpio_out(DEVICE(cpu), GTIMER_HYPVIRT,
                              qdev_get_gpio_in(gicdev,
                                               PPI(n, PPI_HYPVIRT_TIMER)));
    }
}

/*
 * Put the peripherals where the device tree says they are.  Anything a driver
 * touches in these two buses that is not modelled reads as zero and is logged
 * with -d unimp, instead of raising an external abort.
 */
static void bcm2712_map_dt_windows(BCM2712State *s)
{
    BCMSocPeripheralBaseState *ps = BCM_SOC_PERIPHERALS_BASE(&s->peripherals);

    memory_region_init_alias(&s->scb_alias_mr, OBJECT(s), "bcm2712-scb",
                             &ps->peri_mr, 0, BCM2712_PERI_SIZE);
    memory_region_add_subregion(&s->sysbus_mr, 0, &s->scb_alias_mr);

    create_unimplemented_device("bcm2712-soc", BCM2712_SCB_BASE,
                                BCM2712_PERI_SIZE);
    create_unimplemented_device("bcm2712-axi", BCM2712_AXI_BASE,
                                BCM2712_AXI_SIZE);
}

/* mailbox@7c013880 (brcm,bcm2835-mbox): same registers as earlier SoCs */
#define BCM2835_MBOX_REGS 0x80 /* their offset in the bcm2835-mbox region */
static void bcm2712_map_mailbox(BCM2712State *s)
{
    BCMSocPeripheralBaseState *ps = BCM_SOC_PERIPHERALS_BASE(&s->peripherals);
    MemoryRegion *mbox = sysbus_mmio_get_region(SYS_BUS_DEVICE(&ps->mboxes), 0);

    memory_region_init_alias(&s->mbox_alias_mr, OBJECT(s), "bcm2712-mbox",
                             mbox, BCM2835_MBOX_REGS, BCM2712_MBOX_SIZE);
    memory_region_add_subregion(&ps->peri_mr, BCM2712_MBOX_OFFSET,
                                &s->mbox_alias_mr);
}

/*
 * The firmware node has an empty dma-ranges: property buffers are passed by
 * their physical address, not through the VideoCore aliases of earlier SoCs.
 * LobsterOS keeps those aliases.
 */
static void bcm2712_map_identity_dma(BCM2712State *s)
{
    BCMSocPeripheralBaseState *ps = BCM_SOC_PERIPHERALS_BASE(&s->peripherals);
    Object *ram = object_property_get_link(OBJECT(s), "ram", &error_abort);
    uint64_t size = MIN(memory_region_size(MEMORY_REGION(ram)), 4 * GiB);

    memory_region_init_alias(&s->dma_identity_mr, OBJECT(s), "bcm2712-dma-ram",
                             MEMORY_REGION(ram), 0, size);
    memory_region_add_subregion_overlap(&ps->gpu_bus_mr, 0,
                                        &s->dma_identity_mr,
                                        BCM2712_DMA_IDENTITY_PRIORITY);
}

static bool bcm2712_realize_sdhci(BCM2712State *s, BCM2712SDHCIState *sdhci,
                                  const char *name, hwaddr base, int spi,
                                  Error **errp)
{
    SysBusDevice *sbd;

    object_initialize_child(OBJECT(s), name, sdhci, TYPE_BCM2712_SDHCI);
    sbd = SYS_BUS_DEVICE(sdhci);
    if (!sysbus_realize(sbd, errp)) {
        return false;
    }
    sysbus_mmio_map(sbd, 0, base);
    sysbus_mmio_map(sbd, 1, base + BCM2712_SDHCI_CFG_OFFSET);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(DEVICE(&s->gic), spi));
    return true;
}

/*
 * The controllers of the device tree.  A stock kernel gets the card on the
 * real SD slot, so the invented emmc2 window LobsterOS uses goes away.
 */
static bool bcm2712_realize_mmc(BCM2712State *s, Error **errp)
{
    BCM2712PeripheralState *ps = &s->peripherals;

    if (!bcm2712_realize_sdhci(s, &s->sdhci_sd, "sdhci-sd",
                               BCM2712_SDHCI_SD_BASE,
                               GIC_SPI_INTERRUPT_SDHCI_SD, errp) ||
        !bcm2712_realize_sdhci(s, &s->sdhci_sdio, "sdhci-sdio",
                               BCM2712_SDHCI_SDIO_BASE,
                               GIC_SPI_INTERRUPT_SDHCI_SDIO, errp)) {
        return false;
    }
    qdev_connect_gpio_out_named(DEVICE(&s->sdhci_sd), "card-inserted", 0,
        qemu_irq_invert(qdev_get_gpio_in(DEVICE(&ps->gpio1),
                                         BCM2712_SD_CDET_N_LINE)));
    memory_region_set_enabled(
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&ps->emmc2), 0), false);
    return true;
}

/* avs-monitor@7d542000, as an offset in the peripheral window */
#define BCM2712_AVS_OFFSET 0x1542000
static bool bcm2712_realize_avs(BCM2712State *s, Error **errp)
{
    BCMSocPeripheralBaseState *ps = BCM_SOC_PERIPHERALS_BASE(&s->peripherals);
    DeviceState *dev = qdev_new(TYPE_BCM2712_AVS);

    object_property_add_child(OBJECT(s), "avs", OBJECT(dev));
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), errp)) {
        return false;
    }
    memory_region_add_subregion(&ps->peri_mr, BCM2712_AVS_OFFSET,
        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0));
    return true;
}

static bool bcm2712_map_new_device(BCM2712State *s, const char *type,
                                   const char *name, hwaddr base,
                                   Error **errp)
{
    DeviceState *dev = qdev_new(type);

    object_property_add_child(OBJECT(s), name, OBJECT(dev));
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    return true;
}

/*
 * Blocks stock drivers probe: rescal completes its calibration, the IOMMUs
 * identify themselves but do not translate.
 */
static bool bcm2712_realize_axi_blocks(BCM2712State *s, Error **errp)
{
    if (!bcm2712_map_new_device(s, TYPE_BCM2712_RESCAL, "rescal",
                                BCM2712_RESCAL_BASE, errp) ||
        !bcm2712_map_new_device(s, TYPE_BCM2712_IOMMUC, "iommuc",
                                BCM2712_IOMMUC_BASE, errp)) {
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(bcm2712_iommu_bases); i++) {
        g_autofree char *name = g_strdup_printf("iommu%d", i);

        if (!bcm2712_map_new_device(s, TYPE_BCM2712_IOMMU, name,
                                    bcm2712_iommu_bases[i], errp)) {
            return false;
        }
    }
    return true;
}

/* reset-controller@1504318 and the PCIe root complexes it resets */
#define BCM2712_RESET_BASE 0x1001504318ULL
typedef struct BCM2712PCIeConfig {
    const char *name;
    const char *bus_name;
    hwaddr base;
    int intx_spi;       /* of INTA; the other pins follow */
    int reset_line;     /* its "bridge" reset */
} BCM2712PCIeConfig;

static const BCM2712PCIeConfig bcm2712_pcie_config[] = {
    { "pcie1", "pcie.1", 0x1000110000ULL, 0xdb, 43 },
    { "pcie2", "pcie.2", 0x1000120000ULL, 0xe5, 44 },
};

static DeviceState *bcm2712_realize_pcie(BCM2712State *s, DeviceState *reset,
                                         const BCM2712PCIeConfig *config,
                                         Error **errp)
{
    DeviceState *dev = qdev_new(TYPE_BCM2712_PCIE);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    object_property_add_child(OBJECT(s), config->name, OBJECT(dev));
    qdev_prop_set_string(dev, "bus-name", config->bus_name);
    if (!sysbus_realize_and_unref(sbd, errp)) {
        return NULL;
    }
    sysbus_mmio_map(sbd, 0, config->base);
    for (int i = 0; i < PCI_NUM_PINS; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(DEVICE(&s->gic),
                                                    config->intx_spi + i));
    }
    qdev_connect_gpio_out(reset, config->reset_line,
                          qdev_get_gpio_in_named(dev, "bridge-reset", 0));
    return dev;
}

/* msi-controller@130000 and @131000: MSI-X vectors to SPIs */
typedef struct BCM2712MIPConfig {
    const char *name;
    hwaddr base;
    int spi;            /* of vector 0 */
    int first_vector;
    int num_vectors;
} BCM2712MIPConfig;

static const BCM2712MIPConfig bcm2712_mip_config[] = {
    { "mip0", 0x1000130000ULL, 128, 0, 64 },
    /* the driver adds brcm,msi-offset to the SPI base too: 255 to 262 */
    { "mip1", 0x1000131000ULL, 247, 8, 8 },
};

static bool bcm2712_realize_mip(BCM2712State *s,
                                const BCM2712MIPConfig *config, Error **errp)
{
    DeviceState *dev = qdev_new(TYPE_BCM2712_MIP);

    object_property_add_child(OBJECT(s), config->name, OBJECT(dev));
    qdev_prop_set_uint32(dev, "first-vector", config->first_vector);
    qdev_prop_set_uint32(dev, "num-vectors", config->num_vectors);
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, config->base);
    for (int i = 0; i < config->num_vectors; i++) {
        qdev_connect_gpio_out(dev, config->first_vector + i,
                              qdev_get_gpio_in(DEVICE(&s->gic),
                                               config->spi +
                                               config->first_vector + i));
    }
    return true;
}

/*
 * The PCIe side of the board.  LobsterOS has its own, flat RP1 and no PCIe,
 * so this is for stock kernels only.
 */
static bool bcm2712_realize_pcie_blocks(BCM2712State *s, Error **errp)
{
    BCM2712PeripheralState *ps = &s->peripherals;
    DeviceState *reset = qdev_new(TYPE_BCM2712_RESET);
    DeviceState *pcie = NULL;
    PCIBus *bus;
    PCIDevice *rp1;

    object_property_add_child(OBJECT(s), "reset-controller", OBJECT(reset));
    if (!sysbus_realize_and_unref(SYS_BUS_DEVICE(reset), errp)) {
        return false;
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(reset), 0, BCM2712_RESET_BASE);
    for (int i = 0; i < ARRAY_SIZE(bcm2712_mip_config); i++) {
        if (!bcm2712_realize_mip(s, &bcm2712_mip_config[i], errp)) {
            return false;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(bcm2712_pcie_config); i++) {
        pcie = bcm2712_realize_pcie(s, reset, &bcm2712_pcie_config[i], errp);
        if (!pcie) {
            return false;
        }
    }
    /* RP1 is soldered to the last of them */
    bus = bcm2712_pcie_endpoint_bus(BCM2712_PCIE(pcie));
    rp1 = pci_new(PCI_DEVFN(0, 0), TYPE_RP1);
    object_property_add_child(OBJECT(s), "rp1", OBJECT(rp1));
    if (!pci_realize_and_unref(rp1, bus, errp)) {
        return false;
    }
    /* the invented flat RP1 goes away */
    memory_region_set_enabled(
        sysbus_mmio_get_region(SYS_BUS_DEVICE(&ps->rp1), 0), false);
    return true;
}

static void bcm2712_init(Object *obj)
{
    BCM2712State *s = BCM2712(obj);

    object_initialize_child(obj, "peripherals", &s->peripherals,
                            TYPE_BCM2712_PERIPHERALS);
    object_property_add_alias(obj, "board-rev", OBJECT(&s->peripherals),
                              "board-rev");
    object_property_add_alias(obj, "vcram-size", OBJECT(&s->peripherals),
                              "vcram-size");
    object_property_add_alias(obj, "vcram-base", OBJECT(&s->peripherals),
                              "vcram-base");
    object_property_add_alias(obj, "command-line", OBJECT(&s->peripherals),
                              "command-line");
    /* Forward "ram" link from SoC to peripherals (needed by framebuffer DMA).
     * Done in realize() not init() — at realize time the SoC's "ram"
     * link has been set by raspi_base_machine_init. */

    /* gic_class_name() is TYPE_ARM_GIC unless the GIC lives in the kernel */
    object_initialize_child(obj, "gic", &s->gic, gic_class_name());

    memory_region_init(&s->sysbus_mr, obj, "bcm2712-scb-bus", 0x10000000);
}

static void bcm2712_realize(DeviceState *dev, Error **errp)
{
    BCM2712State *s = BCM2712(dev);
    BCM2712PeripheralState *ps = BCM2712_PERIPHERALS(&s->peripherals);
    BCMSocPeripheralBaseState *ps_base = BCM_SOC_PERIPHERALS_BASE(&s->peripherals);
    DeviceState *gicdev = NULL;
    int i;
    Error *local_err = NULL;

    /* Forward "ram" link from SoC to peripherals (needed by framebuffer DMA).
     * Done in realize() not init() — at realize time the SoC's "ram"
     * link has been set by raspi_base_machine_init. */
    {
        Object *ram_obj = object_property_get_link(OBJECT(dev), "ram",
                                                    &error_abort);
        object_property_add_const_link(OBJECT(&s->peripherals), "ram",
                                       ram_obj);
    }

    /* Realize peripherals container */
    qdev_prop_set_bit(DEVICE(&s->peripherals), "lobster-compat",
                      s->lobster_compat);
    if (!sysbus_realize(SYS_BUS_DEVICE(&s->peripherals), errp)) {
        return;
    }

    /* Unmap the peripherals container from system_memory if sysbus
     * auto-mapped it, then remap at the correct BCM2712 address. */
    MemoryRegion *parent_peri_mr = sysbus_mmio_get_region(
        SYS_BUS_DEVICE(&s->peripherals), 0);
    if (parent_peri_mr && parent_peri_mr->container) {
        memory_region_del_subregion(parent_peri_mr->container, parent_peri_mr);
    }

    /* Map SCB bus region (0x107c000000+) */
    memory_region_add_subregion(get_system_memory(), BCM2712_SCB_BASE,
                                &s->sysbus_mr);

    /* Map UART0 at legacy address 0x7D001000 for Pi 5 (0xFE201000 is Pi 4) */
    {
        MemoryRegion *uart0_mr = sysbus_mmio_get_region(
            SYS_BUS_DEVICE(&ps_base->uart0), 0);
        MemoryRegion *uart0_alias = g_new0(MemoryRegion, 1);
        memory_region_init_alias(uart0_alias, OBJECT(s),
                                 "bcm2712-uart0-legacy", uart0_mr, 0,
                                 memory_region_size(uart0_mr));
        memory_region_add_subregion(get_system_memory(), 0x7d001000ULL,
                                    uart0_alias);
    }

    /* Map peripherals at 0x7c000000 (legacy/low alias) */
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(&s->peripherals), 0,
                             BCM2712_PERI_BASE, 1);

    bcm2712_map_dt_windows(s);
    if (!bcm2712_realize_avs(s, errp) ||
        !bcm2712_realize_axi_blocks(s, errp)) {
        return;
    }
    bcm2712_map_mailbox(s);
    if (!s->lobster_compat) {
        bcm2712_map_identity_dma(s);
    }

    /* Add dummy region at top of 40-bit IPA space (1TB - 4KB) to force
     * AddressSpace flat map to cover full 40-bit IPA range.
     * This prevents iotlb_to_section assertion failure for high addresses. */
    {
        MemoryRegion *ipa40_dummy = g_new0(MemoryRegion, 1);
        memory_region_init_ram(ipa40_dummy, OBJECT(s), "ipa40-dummy",
                               0x1000, &error_fatal);  /* 4KB at 1TB - 4KB */
        memory_region_add_subregion(get_system_memory(),
                                    0xFFFFFFFFFF000ULL,
                                    ipa40_dummy);
    }

    /*
     * The CPUs must exist before the GIC is realized: the in-kernel GIC
     * under KVM has to be created after all vCPUs.
     */
    BCM283XBaseState *s_base = BCM283X_BASE(dev);
    for (i = 0; i < 4; i++) {
        ARMCPU *cpu = ARM_CPU(&s_base->cpu[i].core);

        /*
         * /cpus/cpu@N has reg = N << 8 (the core number is in Aff1), which
         * is what Linux passes to PSCI CPU_ON.  LobsterOS reads Aff0.
         */
        object_property_set_int(OBJECT(cpu), "mp-affinity",
                                s->lobster_compat ? i : i << ARM_AFF1_SHIFT,
                                &error_abort);
        if (object_property_find(OBJECT(cpu), "reset-cbar")) {
            object_property_set_int(OBJECT(cpu), "reset-cbar",
                                    BCM2712_GIC_CPU_BASE, &error_abort);
        }
        if (kvm_enabled()) {
            if (object_property_find(OBJECT(cpu), "has_el3")) {
                object_property_set_bool(OBJECT(cpu), "has_el3", false,
                                         &error_abort);
            }
            if (object_property_find(OBJECT(cpu), "has_el2")) {
                object_property_set_bool(OBJECT(cpu), "has_el2", false,
                                         &error_abort);
            }
        }

        /* Start all CPUs directly (PSCI CPU_ON not working yet) */
        object_property_set_bool(OBJECT(cpu), "start-powered-off",
                                 false, &error_abort);

        if (!qdev_realize(DEVICE(cpu), NULL, errp)) {
            return;
        }
    }

    /* Initialize GIC-400 */
    if (!object_property_set_uint(OBJECT(&s->gic), "revision", 2, &local_err)) {
        error_propagate(errp, local_err);
        return;
    }
    if (!object_property_set_uint(OBJECT(&s->gic), "num-cpu", 4, &local_err)) {
        error_propagate(errp, local_err);
        return;
    }
    if (!object_property_set_uint(OBJECT(&s->gic), "num-irq",
                                  GIC_NUM_IRQS + GIC_INTERNAL, &local_err)) {
        error_propagate(errp, local_err);
        return;
    }
    /* KVM guests run at EL1 and get no virtualization extensions */
    if (!kvm_enabled() &&
        !object_property_set_bool(OBJECT(&s->gic),
                                  "has-virtualization-extensions", true,
                                  &local_err)) {
        error_propagate(errp, local_err);
        return;
    }

    if (!sysbus_realize(SYS_BUS_DEVICE(&s->gic), errp)) {
        return;
    }

    /* Map GIC-400 registers */
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->gic), 0, BCM2712_GIC_DIST_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(&s->gic), 1, BCM2712_GIC_CPU_BASE);
    if (!kvm_enabled()) {
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->gic), 2,
                        BCM2712_GIC_HYPERVISOR_BASE);
        sysbus_mmio_map(SYS_BUS_DEVICE(&s->gic), 3, BCM2712_GIC_VIRTUAL_BASE);
    }

    gicdev = DEVICE(&s->gic);

    /* One SD card, one owner: the "sd-bus" the board plugs it into */
    if (!s->lobster_compat && !bcm2712_realize_mmc(s, errp)) {
        return;
    }
    object_property_add_alias(OBJECT(dev), "sd-bus",
                              s->lobster_compat ? OBJECT(&s->peripherals)
                                                : OBJECT(&s->sdhci_sd),
                              "sd-bus");

    /* Connect CPUs to the GIC */
    for (i = 0; i < 4; i++) {
        ARMCPU *cpu = ARM_CPU(&s_base->cpu[i].core);

        /* Connect CPU IRQ/FIQ/VIRQ/VFIQ to GIC */
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gic), i,
                           qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gic), i + 4,
                           qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_FIQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gic), i + 8,
                           qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_VIRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(&s->gic), i + 12,
                           qdev_get_gpio_in(DEVICE(cpu), ARM_CPU_VFIQ));

        /* Connect PPI maintenance (only exists with virtualization) */
        if (!kvm_enabled()) {
            sysbus_connect_irq(SYS_BUS_DEVICE(&s->gic), i + 16,
                               qdev_get_gpio_in(gicdev,
                                                PPI(i, PPI_MAINTENANCE)));
        }

        bcm2712_connect_timers(s, cpu, i);

        if (kvm_enabled() && object_property_find(OBJECT(cpu), "pmu")) {
            qdev_connect_gpio_out_named(DEVICE(cpu), "pmu-interrupt", 0,
                                        qdev_get_gpio_in(gicdev,
                                            PPI(i, VIRTUAL_PMU_IRQ)));
        }
    }

    if (kvm_enabled()) {
        bcm2712_kvm_cpu_post_init(s);
    }

    /* Connect peripherals to GIC */
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->uart0), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_UART0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->aux), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_UART1));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->sdhost), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_SDHOST));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->mboxes), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_MBOX));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->systmr), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_TIMER0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->systmr), 1,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_TIMER1));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->systmr), 2,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_TIMER2));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->systmr), 3,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_TIMER3));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->dwc2), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_DWC2));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->i2c[0]), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_I2C));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->spi[0]), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_SPI));

    if (!s->lobster_compat && !bcm2712_realize_pcie_blocks(s, errp)) {
        return;
    }

    /* EMMC2: its SPI is the Wi-Fi SDIO controller's in the device tree */
    if (s->lobster_compat) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&ps->emmc2), 0,
                           qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_EMMC2));
    }

    /* Legacy XHCI USB 3.0 controller: RP1 owns USB when !lobster_compat */
    if (s->lobster_compat) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&ps->xhci), 0,
                           qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_XHCI));
    }

    /* RP1 UARTs */
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps->rp1.uart0), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_RP1_UART0));
    sysbus_connect_irq(SYS_BUS_DEVICE(&ps->rp1.uart1), 0,
                       qdev_get_gpio_in(gicdev, GIC_SPI_INTERRUPT_RP1_UART1));

    /* the MIPs of the flat RP1; the real ones are with the PCIe blocks */
    if (s->lobster_compat) {
        /* RP1 MIP MSI Controller 0 - 64 SPIs starting at SPI 0x80 (128) */
        for (i = 0; i < 64; i++) {
            qdev_connect_gpio_out(DEVICE(&ps->rp1.mip_msi0), i,
                                  qdev_get_gpio_in(gicdev, 0x80 + i));
        }

        /* RP1 MIP MSI Controller 1 - 8 SPIs from 247 with offset 8 */
        for (i = 0; i < 8; i++) {
            qdev_connect_gpio_out(DEVICE(&ps->rp1.mip_msi1), i,
                                  qdev_get_gpio_in(gicdev, 0xF7 + i));
        }

        /* Map MSI controllers at their AXI bus addresses (from DT) */
        /* msi-controller@130000 in the device tree */
        memory_region_add_subregion(get_system_memory(), 0x1000130000ULL,
                                    &ps->rp1.mip_msi0.mmio);
        /* msi-controller@131000 in the device tree */
        memory_region_add_subregion(get_system_memory(), 0x1000131000ULL,
                                    &ps->rp1.mip_msi1.mmio);
    }

    /* DMA 0-15 to GPU interrupt controller */
    for (i = 0; i < 16; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(&ps_base->dma), i,
                           qdev_get_gpio_in_named(DEVICE(&ps_base->ic),
                                                  BCM2835_IC_GPU_IRQ,
                                                  GPU_INTERRUPT_DMA0 + i));
    }

    /* Pass through inbound GPIO lines to GIC */
    qdev_init_gpio_in(dev, bcm2712_gic_set_irq, GIC_NUM_IRQS);

    {
        Object *iommu1 = object_resolve_path_component(OBJECT(s), "iommu1");
        MemoryRegion *hvs_mr = iommu1 ?
            bcm2712_iommu_get_mr(BCM2712_IOMMU(iommu1)) : NULL;

        if (!bcm2712_display_realize(ps_base, gicdev, hvs_mr, errp)) {
            return;
        }
    }

    /* Pass through outbound IRQ lines from the GIC */
    qdev_pass_gpios(DEVICE(&s->gic), DEVICE(&s->peripherals), NULL);
}

static const Property bcm2712_properties[] = {
    DEFINE_PROP_ON_OFF_AUTO("lobster-compat", BCM2712State,
                            lobster_compat_prop, ON_OFF_AUTO_AUTO),
};

static void bcm2712_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    BCM283XBaseClass *bc_base = BCM283X_BASE_CLASS(oc);

    bc_base->cpu_type = ARM_CPU_TYPE_NAME("cortex-a76");
    bc_base->kvm_host_cpu = true;
    bc_base->core_count = 4;
    bc_base->peri_base = BCM2712_PERI_BASE;
    bc_base->ctrl_base = 0;
    bc_base->clusterid = 0x0;
    dc->realize = bcm2712_realize;
    dc->desc = "BCM2712 SoC (Raspberry Pi 5)";
    device_class_set_props(dc, bcm2712_properties);
}

static const TypeInfo bcm2712_type = {
    .name           = TYPE_BCM2712,
    .parent         = TYPE_BCM283X_BASE,
    .instance_size  = sizeof(BCM2712State),
    .instance_init  = bcm2712_init,
    .class_size     = sizeof(BCM2712Class),
    .class_init     = bcm2712_class_init,
};

static void bcm2712_register_types(void)
{
    type_register_static(&bcm2712_type);
}

type_init(bcm2712_register_types);
