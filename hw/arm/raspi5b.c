/*
 * Raspberry Pi 5B emulation
 *
 * Copyright (C) 2025 Mister Lobster
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qapi/qapi-visit-common.h"
#include "hw/arm/raspi_platform.h"
#include "hw/registerfields.h"
#include "qemu/error-report.h"
#include "system/device_tree.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "hw/arm/boot.h"
#include "qom/object.h"
#include "hw/arm/bcm2712.h"
#include "hw/char/pl011.h"
#include "chardev/char-fe.h"
#include "system/system.h"
#include "system/kvm.h"
#include "target/arm/cpu-qom.h"
#include "target/arm/multiprocessing.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sysbus.h"
#include "system/block-backend.h"
#include <libfdt.h>
#include <string.h>

/*
 * Common parent of all raspi5b board variants, so that the state casts below
 * are valid for every variant and not just the 4 GB one.
 */
#define TYPE_RASPI5B_MACHINE "raspi5b-base"
OBJECT_DECLARE_SIMPLE_TYPE(Raspi5bMachineState, RASPI5B_MACHINE)

struct Raspi5bMachineState {
    RaspiBaseMachineState parent_obj;
    BCM2712State soc;

    /* Deterministic clock mode for the harness (E1.12) */
    bool deterministic;

    /* Log a summary of DT nodes disabled by modify_dtb (E1.5) */
    bool verbose_dt;

    /*
     * Keep the device tree edits, boot stub and paravirtual devices LobsterOS
     * was written against.  "auto" picks that for a kernel which is not an
     * arm64 Linux Image (bare metal).
     */
    OnOffAuto lobster_compat_choice;
    bool lobster_compat; /* the choice resolved at machine init */
};

/* arm64 Image header: magic "ARM\x64" (Documentation/arch/arm64/booting.rst) */
#define RASPI5B_ARM64_MAGIC_OFFSET 56
#define RASPI5B_ARM64_MAGIC        "ARM\x64"
#define RASPI5B_ARM64_MAGIC_LEN    4

/* Guest RTC origin in deterministic mode: 2021-01-01 00:00:00 UTC */
#define LOBSTER_DETERMINISTIC_EPOCH_SECS 1609459200ULL

/* Memory map for Pi 5:
 * 0x00000000 - 0x3fffffff: Low memory (1GB)
 * 0x40000000 - 0xffffffff: High memory (3GB for 4GB model)
 * 0xf0000000 - 0xffffffff: Peripherals
 */

/*
 * Describe the guest's real RAM above 1 GiB in one /memory@40000000 node.
 * Peripherals are mapped inside the RAM address range in the MMIO window
 * [0x7c000000, 0x80000000), so the usable ranges are
 *
 *   0x40000000 .. 0x7c000000   every board with more than 1 GiB
 *   0x80000000 .. ram_size     4 GiB and larger boards
 *
 * Ranges are encoded with the root's #address-cells / #size-cells. The Pi 5
 * DTB declares #size-cells = 1, so a size cannot exceed 4 GiB - 1: the upper
 * range is then split into 2 GiB pieces, as the Pi firmware does.
 */
#define RASPI5B_RAM_LOW_BASE   0x40000000ULL
#define RASPI5B_RAM_LOW_SIZE   0x3c000000ULL /* ends below the MMIO window */
#define RASPI5B_RAM_HIGH_BASE  0x80000000ULL /* above the MMIO window */
#define RASPI5B_RAM_CHUNK_MAX  0x80000000ULL /* fits one 32-bit size cell */
#define RASPI5B_RAM_MAX_RANGES 16

static int raspi5_memory_ranges(uint64_t ram_size, uint64_t chunk_max,
                                uint64_t *base, uint64_t *len)
{
    int n = 0;
    uint64_t addr = RASPI5B_RAM_HIGH_BASE;

    base[n] = RASPI5B_RAM_LOW_BASE;
    len[n++] = RASPI5B_RAM_LOW_SIZE;
    while (addr < ram_size && n < RASPI5B_RAM_MAX_RANGES) {
        base[n] = addr;
        len[n] = MIN(ram_size - addr, chunk_max);
        addr += len[n++];
    }
    return n;
}

static int raspi5_add_memory_node(void *fdt, uint64_t ram_size)
{
    uint64_t base[RASPI5B_RAM_MAX_RANGES], len[RASPI5B_RAM_MAX_RANGES];
    uint32_t cells[RASPI5B_RAM_MAX_RANGES * 4];
    uint32_t acells, scells;
    int nranges, ncells = 0, ret;
    char *nodename;

    acells = qemu_fdt_getprop_cell(fdt, "/", "#address-cells",
                                   NULL, &error_fatal);
    scells = qemu_fdt_getprop_cell(fdt, "/", "#size-cells",
                                   NULL, &error_fatal);
    if (acells != 2 || (scells != 1 && scells != 2)) {
        error_report("raspi5b: dtb root #address-cells %u / #size-cells %u "
                     "unsupported (need 2 / 1 or 2)", acells, scells);
        return -1;
    }
    nranges = raspi5_memory_ranges(ram_size, scells == 1 ?
                                   RASPI5B_RAM_CHUNK_MAX : UINT64_MAX,
                                   base, len);
    for (int i = 0; i < nranges; i++) {
        cells[ncells++] = cpu_to_be32(base[i] >> 32);
        cells[ncells++] = cpu_to_be32(base[i]);
        if (scells == 2) {
            cells[ncells++] = cpu_to_be32(len[i] >> 32);
        }
        cells[ncells++] = cpu_to_be32(len[i]);
    }

    nodename = g_strdup_printf("/memory@%" PRIx64, (uint64_t)RASPI5B_RAM_LOW_BASE);
    qemu_fdt_add_subnode(fdt, nodename);
    qemu_fdt_setprop_string(fdt, nodename, "device_type", "memory");
    ret = qemu_fdt_setprop(fdt, nodename, "reg", cells,
                           ncells * sizeof(uint32_t));
    g_free(nodename);
    return ret;
}

/*
 * modify_dtb only receives the generic boot info, which is embedded in the
 * machine state; recover the machine from it instead of adding a
 * board-specific field to struct arm_boot_info.
 */
static bool raspi5_verbose_dt(const struct arm_boot_info *info)
{
    RaspiBaseMachineState *base =
        container_of(info, RaspiBaseMachineState, binfo);

    return RASPI5B_MACHINE(base)->verbose_dt;
}

static bool raspi5_is_gzip(const char *filename)
{
    uint8_t magic[2] = { 0 };
    FILE *file = fopen(filename, "rb");
    size_t got;

    if (!file) {
        return false; /* the kernel loader reports unreadable files */
    }
    got = fread(magic, 1, sizeof(magic), file);
    fclose(file);
    return got == sizeof(magic) && magic[0] == 0x1f && magic[1] == 0x8b;
}

/* Stock kernels (kernel_2712.img) are gzip files around an arm64 Image */
static bool raspi5_is_arm64_image(const char *filename)
{
    g_autofree uint8_t *data = NULL;
    ssize_t size;

    size = load_image_gzipped_buffer(filename, LOAD_IMAGE_MAX_GUNZIP_BYTES,
                                     &data);
    if (size < 0) {
        gsize raw_size;

        /* A damaged archive must not be run as if it were bare metal code */
        if (raspi5_is_gzip(filename)) {
            error_report("raspi5b: cannot decompress kernel '%s'", filename);
            exit(1);
        }

        if (!g_file_get_contents(filename, (gchar **)&data, &raw_size, NULL)) {
            return false;
        }
        size = raw_size;
    }
    return size >= RASPI5B_ARM64_MAGIC_OFFSET + RASPI5B_ARM64_MAGIC_LEN &&
           !memcmp(data + RASPI5B_ARM64_MAGIC_OFFSET, RASPI5B_ARM64_MAGIC,
                   RASPI5B_ARM64_MAGIC_LEN);
}

/* arm_load_dtb() only describes the first bank; add the rest of the RAM */
static void raspi5_add_high_memory(const struct arm_boot_info *info, void *fdt)
{
    uint64_t ram_size = board_ram_size(info->board_id);

    if (ram_size > RASPI5B_RAM_LOW_BASE) {
        raspi5_add_memory_node(fdt, ram_size);
    }
}

/*
 * KVM numbers the cores itself (Aff0 = vCPU id), so the in-kernel PSCI only
 * knows those numbers: describe the CPUs as they are.  Under TCG they already
 * match the device tree and nothing changes.
 */
static void raspi5_set_cpu_reg(void *fdt)
{
    CPUState *cs;

    CPU_FOREACH(cs) {
        g_autofree char *node = g_strdup_printf("/cpus/cpu@%d", cs->cpu_index);

        qemu_fdt_setprop_cell(fdt, node, "reg",
                              arm_cpu_mp_affinity(ARM_CPU(cs)));
    }
}

/*
 * Under KVM the emulated devices access RAM through the host's cacheable
 * mapping.  A guest that believes them non-coherent maps descriptor tables and
 * mailbox buffers uncached, and on cores without stage 2 forced write-back
 * (Cortex-A76) the two views differ: the SD controller then reads stale
 * descriptors.  Declare DMA coherent, as the virt board does.  TCG has no
 * caches, so its tree stays as it is.
 */
static void raspi5_set_dma_coherent(void *fdt)
{
    if (kvm_enabled()) {
        qemu_fdt_setprop(fdt, "/", "dma-coherent", NULL, 0);
    }
}

static void raspi5_modify_dtb(const struct arm_boot_info *info, void *fdt)
{
    const RaspiBaseMachineState *base =
        container_of(info, RaspiBaseMachineState, binfo);

    /*
     * A stock kernel gets the official device tree as the firmware hands it
     * over: only memory, chosen and psci change.
     */
    if (!RASPI5B_MACHINE(base)->lobster_compat) {
        raspi5_set_cpu_reg(fdt);
        raspi5_add_high_memory(info, fdt);
        raspi5_set_dma_coherent(fdt);
        return;
    }

    /* Explicitly disable RP1 UARTs (they don't inherit disabled status properly)
     * Do this FIRST before disabling their parent nodes */
    {
        int uart_offset = fdt_node_offset_by_compatible(fdt, -1, "arm,pl011-axi");
        while (uart_offset >= 0) {
            const char *name = fdt_get_name(fdt, uart_offset, NULL);
            if (name && (strstr(name, "serial@30000") || strstr(name, "serial@34000") ||
                         strstr(name, "serial@38000") || strstr(name, "serial@3c000") ||
                         strstr(name, "serial@40000") || strstr(name, "serial@44000") ||
                         strstr(name, "serial@48000") || strstr(name, "serial@4c000"))) {
                fdt_setprop_string(fdt, uart_offset, "status", "disabled");
            }
            uart_offset = fdt_node_offset_by_compatible(fdt, uart_offset, "arm,pl011-axi");
        }
    }

    /* Fix BCM2835 UART0 reg size from 0x200 to 0x1000 (4KB for PL011 register space) */
    {
        int uart0_offset = fdt_node_offset_by_compatible(fdt, -1, "arm,pl011");
        while (uart0_offset >= 0) {
            const char *name = fdt_get_name(fdt, uart0_offset, NULL);
            if (name && strstr(name, "serial@7d001000")) {
                /* /soc has #address-cells=1, #size-cells=1, so reg format: <addr size> */
                uint32_t reg[2];
                reg[0] = cpu_to_be32(0x7d001000);
                reg[1] = cpu_to_be32(0x1000);
                fdt_setprop(fdt, uart0_offset, "reg", reg, sizeof(reg));
                break;
            }
            uart0_offset = fdt_node_offset_by_compatible(fdt, uart0_offset, "arm,pl011");
        }
    }

    /* Disable devices not yet implemented */
    const char *nodes_to_remove[] = {
        "brcm,bcm2712-pcie",
        "brcm,bcm2712-rng200",
        "brcm,bcm2712-thermal",
        "raspberrypi,bcm2835-firmware",
        "raspberrypi,bcm2835-power",
        "brcm,bcm2712-pm",
        "brcm,bcm2712-dma",
        "brcm,bcm2835-dma",
        "brcm,bcm2712-hdmi0",
        "brcm,bcm2712-hdmi1",
        "brcm,bcm2712-dsi0",
        "brcm,bcm2712-dsi1",
        "brcm,bcm2712-vec",
        "brcm,bcm2712-dvp",
        "brcm,bcm2712-cam0",
        "brcm,bcm2712-cam1",
        "brcm,bcm2712-pisp",
        "brcm,bcm2712-hevc",
        "brcm,bcm2712-l2-intc",
        "brcm,bcm2712-l2-intc-v3d",
        "brcm,bcm2712-l2-intc-rp1",
        "brcm,bcm2712-l2-intc-ao",
        "brcm,bcm2712-l2-intc-hdmi0",
        "brcm,bcm2712-aon-irq",
        "brcm,bcm2712-mip-intc-irq",
        "brcm,bcm7271-uart",
        "brcm,bcm2712-i2c",
        "brcm,bcm2712-spi",
        "brcm,bcm2712-avs",
        "brcm,bcm2712-vc4",
        "brcm,bcm2712-v3d",
        "brcm,l2-intc",
        "brcm,bcm7271-l2-intc",
        "brcm,bcm2711-l2-intc",
        "brcm,bcm2712-iommu",
        "brcm,bcm2712-iommuc",
        "brcm,bcm2712-genet",
        "brcm,bcm2712-xhci",
        "brcm,bcm2712-isp",
        "brcm,bcm2712-csi",
        "raspberrypi,rpivid-vid-decoder",
        "raspberrypi,pispbe",
        "raspberrypi,rp1-cfe",
        "raspberrypi,rp1dsi",
        "raspberrypi,rp1vec",
        "raspberrypi,rp1dpi",
    };

    int removed_nodes = 0;

    for (int i = 0; i < ARRAY_SIZE(nodes_to_remove); i++) {
        const char *dev_str = nodes_to_remove[i];

        int offset = fdt_node_offset_by_compatible(fdt, -1, dev_str);
        while (offset >= 0) {
            if (!fdt_nop_node(fdt, offset)) {
                removed_nodes++;
            }
            offset = fdt_node_offset_by_compatible(fdt, offset, dev_str);
        }
    }
    if (removed_nodes > 0 && (raspi5_verbose_dt(info) ||
                              getenv("LBST_VERBOSE_DT"))) {
        info_report("bcm2712 dtc: disabled %d unimplemented device node(s)",
                    removed_nodes);
    }

    /* Explicitly disable L2 interrupt controllers by setting status=disabled
     * instead of nop, as nop nodes may still be visible to kernel DT parser. */
    const char *l2_intc_compat[] = {
        "brcm,l2-intc",
        "brcm,bcm7271-l2-intc",
        "brcm,bcm2711-l2-intc",
    };
    for (int i = 0; i < ARRAY_SIZE(l2_intc_compat); i++) {
        int offset = fdt_node_offset_by_compatible(fdt, -1, l2_intc_compat[i]);
        while (offset >= 0) {
            fdt_setprop_string(fdt, offset, "status", "disabled");
            offset = fdt_node_offset_by_compatible(fdt, offset, l2_intc_compat[i]);
        }
    }

    /* Explicitly disable BCM2712 GPIO controllers that depend on disabled L2 intcs */
    const char *gpio_compat[] = {
        "brcm,brcmstb-gpio",
    };
    for (int i = 0; i < ARRAY_SIZE(gpio_compat); i++) {
        int offset = fdt_node_offset_by_compatible(fdt, -1, gpio_compat[i]);
        while (offset >= 0) {
            fdt_setprop_string(fdt, offset, "status", "disabled");
            offset = fdt_node_offset_by_compatible(fdt, offset, gpio_compat[i]);
        }
    }

    raspi5_add_high_memory(info, fdt);
}

/* The paravirtual devices; a stock guest sees only the hardware */
static void raspi5_create_lobster_devices(Raspi5bMachineState *s,
                                          MachineState *machine)
{
    /* Create and map the LobsterOS input device at 0x7d008000
     * This MMIO device captures mouse/keyboard events from QEMU's display
     * layer and exposes them to the guest via a ring buffer. */
    {
        DeviceState *input_dev = sysbus_create_simple("lobster-input", 0, NULL);
        if (input_dev) {
            sysbus_mmio_map(SYS_BUS_DEVICE(input_dev), 0, 0x7d008000ULL);
        }
    }

    /* Create and map the LobsterOS network device at 0x7d009000
     * This MMIO device provides HTTP fetch capability via host curl. */
    {
        DeviceState *net_dev = sysbus_create_simple("lobster-net", 0, NULL);
        if (net_dev) {
            sysbus_mmio_map(SYS_BUS_DEVICE(net_dev), 0, 0x7d009000ULL);
        }
    }

    /* Create and map the LobsterOS bulk-serial device at 0x7d100000
     * This MMIO device lets the guest emit console output with one MMIO
     * write per chunk instead of two MMIO ops per byte via the PL011.
     * Output is forwarded into the PL011's serial chardev. */
    {
        DeviceState *ser_dev = sysbus_create_simple("lobster-serial", 0, NULL);
        if (ser_dev) {
            /*
             * Resolve the SoC's PL011 UART (soc/peripherals/uart0) and link it
             * so the bulk window forwards output into the same serial chardev.
             */
            Object *uart = object_resolve_path_component(
                    object_resolve_path_component(
                        object_resolve_path_component(OBJECT(machine), "soc"),
                        "peripherals"),
                    "uart0");
            if (uart && object_dynamic_cast(uart, TYPE_PL011)) {
                object_property_set_link(OBJECT(ser_dev), "pl011", uart,
                                         &error_abort);
            } else {
                fprintf(stderr, "[lobster-serial] WARNING: PL011 not found; "
                                "bulk serial output disabled\n");
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(ser_dev), 0, 0x7d100000ULL);
        }
    }

    /* Create and map the LobsterOS virtual disk at 0x7d200000
     * Host-backed block device (backing image via LBST_DISKIMG env var):
     * one MMIO command per 512-byte block, read or write. */
    {
        DeviceState *disk_dev = qdev_new("lobster-disk");
        BlockBackend *disk_blk = blk_by_name("lobsterdisk");

        /*
         * Bind the named backend through the drive property so qdev
         * attaches it and the device can request its permissions.
         */
        if (disk_blk && !blk_get_attached_dev(disk_blk)) {
            qdev_prop_set_drive_err(disk_dev, "drive", disk_blk,
                                    &error_fatal);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(disk_dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(disk_dev), 0, 0x7d200000ULL);
    }

    /* Create and map the LobsterOS shared folder at 0x7d300000
     * Host-directory export (LBST_SHARE env var): stat/list/read/write
     * over MMIO, jailed to the share root. */
    {
        DeviceState *share_dev = sysbus_create_simple("lobster-share", 0, NULL);
        if (share_dev) {
            sysbus_mmio_map(SYS_BUS_DEVICE(share_dev), 0, 0x7d300000ULL);
        }
    }

    /* Create and map the LobsterOS audio device at 0x7d400000
     * Guest pushes 16-bit mono PCM chunks; host plays them through
     * QEMU's audio backend (PipeWire/ALSA/Pulse). */
    {
        DeviceState *audio_dev = sysbus_create_simple("lobster-audio", 0, NULL);
        if (audio_dev) {
            sysbus_mmio_map(SYS_BUS_DEVICE(audio_dev), 0, 0x7d400000ULL);
        }
    }

    /* Create and map the LobsterOS system-control device at 0x7d500000
     * Guest-initiated power off / reboot, host wall-clock time, and the
     * VM manager's preferred resolution (LBST_RES=WxH). */
    {
        DeviceState *sys_dev = qdev_new("lobster-sys");
        const char *res = getenv("LBST_RES");
        unsigned int res_w = 0, res_h = 0;

        if (res && sscanf(res, "%ux%u", &res_w, &res_h) == 2) {
            qdev_prop_set_uint32(sys_dev, "width", res_w);
            qdev_prop_set_uint32(sys_dev, "height", res_h);
        }
        if (s->deterministic) {
            qdev_prop_set_bit(sys_dev, "deterministic", true);
            qdev_prop_set_uint64(sys_dev, "base-epoch-secs",
                                 LOBSTER_DETERMINISTIC_EPOCH_SECS);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sys_dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(sys_dev), 0, 0x7d500000ULL);
    }
}

/*
 * Resolve lobster-compat.  The SoC property is normally left to the machine; a
 * -global for it is honoured, and a contradiction with the machine property is
 * an error rather than one silently overriding the other.
 */
static bool raspi5_resolve_lobster_compat(Raspi5bMachineState *s,
                                          MachineState *machine,
                                          Error **errp)
{
    BCM2712State *soc = &s->soc;
    OnOffAuto choice = s->lobster_compat_choice;
    bool bare_metal = machine->kernel_filename &&
                      !raspi5_is_arm64_image(machine->kernel_filename);

    if (choice == ON_OFF_AUTO_AUTO) {
        choice = soc->lobster_compat_prop;
    } else if (soc->lobster_compat_prop != ON_OFF_AUTO_AUTO &&
               soc->lobster_compat_prop != choice) {
        error_setg(errp, "raspi5b: machine property lobster-compat and "
                   "global bcm2712.lobster-compat disagree");
        return false;
    }
    s->lobster_compat = choice == ON_OFF_AUTO_AUTO ? bare_metal
                                                   : choice == ON_OFF_AUTO_ON;
    soc->lobster_compat = s->lobster_compat;
    return true;
}

static void raspi5b_machine_init(MachineState *machine)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(machine);
    RaspiBaseMachineState *s_base = RASPI_BASE_MACHINE(machine);
    RaspiBaseMachineClass *mc = RASPI_BASE_MACHINE_GET_CLASS(machine);
    BCM2712State *soc = &s->soc;

    s_base->binfo.modify_dtb = raspi5_modify_dtb;
    s_base->binfo.board_id = mc->board_rev;
    s_base->binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;

    object_initialize_child(OBJECT(machine), "soc", soc,
                            board_soc_type(mc->board_rev));

    raspi5_resolve_lobster_compat(s, machine, &error_fatal);

    /* UART chardev connection is handled by raspi_base_machine_init via
     * sysbus_create_simple / pl011 - do NOT manually set chardev here
     * as it causes "chardev conflicts" errors. */

    /* Keep all CPUs powered off until boot process starts them */
    for (int cpu_idx = 0; cpu_idx < 4; cpu_idx++) {
        object_property_set_bool(OBJECT(&((BCM283XBaseState *)soc)->cpu[cpu_idx].core), "start-powered-off", true, &error_abort);
    }

    raspi_base_machine_init(machine, (BCM283XBaseState *)soc);

    if (s->lobster_compat) {
        raspi5_create_lobster_devices(s, machine);
    }

    /*
     * For bare-metal kernels (no arm64 Image header), write a boot stub like
     * the Linux one, which sets up registers and jumps to the kernel.
     */
    if (s->lobster_compat) {
        /* x0 = DTB, x1-x3 = 0, then branch to the kernel entry */
        hwaddr dtb_addr = s_base->binfo.dtb_start;
        hwaddr real_entry = s_base->binfo.entry;
        if (real_entry == 0) {
            real_entry = 0x80000; /* KERNEL64_LOAD_ADDR for raw images */
        }

        /* Override entry to 0 so the CPU starts at our stub at address 0 */
        s_base->binfo.entry = 0;

        /* Set up fixup context for bootloader_aarch64 */
        uint32_t fixupcontext[FIXUP_MAX];
        fixupcontext[FIXUP_ARGPTR_LO] = (uint32_t)dtb_addr;
        fixupcontext[FIXUP_ARGPTR_HI] = (uint32_t)(dtb_addr >> 32);
        fixupcontext[FIXUP_ENTRYPOINT_LO] = (uint32_t)real_entry;
        fixupcontext[FIXUP_ENTRYPOINT_HI] = (uint32_t)(real_entry >> 32);

        /* The same stub as Linux (bootloader_aarch64 in hw/arm/boot.c) */
        static const ARMInsnFixup bootloader_aarch64[] = {
            { 0x580000c0 }, /* ldr x0, arg ; low 32 bits of DTB */
            { 0xaa1f03e1 }, /* mov x1, xzr */
            { 0xaa1f03e2 }, /* mov x2, xzr */
            { 0xaa1f03e3 }, /* mov x3, xzr */
            { 0x58000084 }, /* ldr x4, entry ; low 32 bits of entry */
            { 0xd61f0080 }, /* br x4      ; Jump to the kernel entry point */
            { 0, FIXUP_ARGPTR_LO }, /* arg: .word @DTB low */
            { 0, FIXUP_ARGPTR_HI }, /* .word @DTB high */
            { 0, FIXUP_ENTRYPOINT_LO }, /* entry: .word @Entry low */
            { 0, FIXUP_ENTRYPOINT_HI }, /* .word @Entry high */
            { 0, FIXUP_TERMINATOR }
        };

        arm_write_bootloader("baremetal-bootloader", &address_space_memory, 0,
                             bootloader_aarch64, fixupcontext);
    }
}

static bool raspi5b_get_deterministic(Object *obj, Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);
    return s->deterministic;
}

static void raspi5b_set_deterministic(Object *obj, bool val, Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);
    s->deterministic = val;
}

static bool raspi5b_get_verbose_dt(Object *obj, Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);
    return s->verbose_dt;
}

static void raspi5b_set_verbose_dt(Object *obj, bool val, Error **errp)
{
    Raspi5bMachineState *s = RASPI5B_MACHINE(obj);
    s->verbose_dt = val;
}

static void raspi5b_get_lobster_compat(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    OnOffAuto value = RASPI5B_MACHINE(obj)->lobster_compat_choice;

    visit_type_OnOffAuto(v, name, &value, errp);
}

static void raspi5b_set_lobster_compat(Object *obj, Visitor *v,
                                       const char *name, void *opaque,
                                       Error **errp)
{
    visit_type_OnOffAuto(v, name,
                         &RASPI5B_MACHINE(obj)->lobster_compat_choice, errp);
}

static void raspi5b_base_class_init(ObjectClass *oc, void *data)
{
    object_class_property_add(oc, "lobster-compat", "OnOffAuto",
                              raspi5b_get_lobster_compat,
                              raspi5b_set_lobster_compat, NULL, NULL);
    object_class_property_set_description(oc, "lobster-compat",
        "LobsterOS device tree edits and paravirtual devices "
        "(auto: for kernels that are not arm64 Linux Images)");

    /* Deterministic clock mode for the harness (E1.12) */
    object_class_property_add_bool(oc, "deterministic",
                                   raspi5b_get_deterministic,
                                   raspi5b_set_deterministic);
    object_class_property_set_description(oc, "deterministic",
        "Enable deterministic clock mode for the harness (uses virtual clock)");

    /* Verbose DT fixup logging (E1.5) */
    object_class_property_add_bool(oc, "verbose-dt",
                                   raspi5b_get_verbose_dt,
                                   raspi5b_set_verbose_dt);
    object_class_property_set_description(oc, "verbose-dt",
        "Enable verbose logging of DT node removals");
}

static void raspi5b_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    RaspiBaseMachineClass *rmc = RASPI_BASE_MACHINE_CLASS(oc);

    /* class_data carries the board revision; it selects the RAM size. */
    rmc->board_rev = GPOINTER_TO_UINT(data);
    raspi_machine_class_common_init(mc, rmc->board_rev);
    mc->desc = g_strdup_printf("Raspberry Pi 5B (%" PRIu64 " GB RAM)",
                               board_ram_size(rmc->board_rev) / GiB);
    mc->auto_create_sdcard = true;
    mc->init = raspi5b_machine_init;
}

#define RASPI5B_VARIANT(typename, rev)                 \
    {                                                  \
        .name           = MACHINE_TYPE_NAME(typename), \
        .parent         = TYPE_RASPI5B_MACHINE,        \
        .class_init     = raspi5b_machine_class_init,  \
        .class_data     = GUINT_TO_POINTER(rev),       \
    }

/* raspi5b is the 4 GB board; the -2g/-8g/-16g variants differ only in RAM. */
static const TypeInfo raspi5b_machine_types[] = {
    {
        .name           = TYPE_RASPI5B_MACHINE,
        .parent         = TYPE_RASPI_BASE_MACHINE,
        .abstract       = true,
        .instance_size  = sizeof(Raspi5bMachineState),
        .class_init     = raspi5b_base_class_init,
    },
    RASPI5B_VARIANT("raspi5b", RPI5_BOARD_REV_4G),
    RASPI5B_VARIANT("raspi5b-2g", RPI5_BOARD_REV_2G),
    RASPI5B_VARIANT("raspi5b-8g", RPI5_BOARD_REV_8G),
    RASPI5B_VARIANT("raspi5b-16g", RPI5_BOARD_REV_16G),
};

DEFINE_TYPES(raspi5b_machine_types)
