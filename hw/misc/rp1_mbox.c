/*
 * RP1 mailbox (the doorbells of its SYSCFG block) and the firmware of the
 * chip's processors, as drivers/mailbox/rp1-mailbox.c and
 * drivers/firmware/rp1-fw.c use them
 *
 * A request lies in the last 256 bytes of the SRAM; ringing doorbell 0 has it
 * answered at once.  The firmware reports its version and that it serves PIO,
 * which lets the PIO driver probe; every PIO operation is refused.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "exec/memory.h"
#include "hw/irq.h"
#include "hw/misc/rp1.h"
#include "migration/vmstate.h"

#define PROC_EVENTS         0x08
#define HOST_EVENTS         0x0c
#define HOST_EVENT_IRQ_EN   0x10
#define HOST_EVENT_IRQ      0x14

#define DOORBELL_FIRMWARE   (1u << 0)
#define SHMEM_OFFSET        0xff00
#define SHMEM_WORDS         64

#define GET_FIRMWARE_VERSION 0x0001
#define GET_FEATURE          0x0002
#define FOURCC_PIO           0x50494f20 /* "PIO " */
#define PIO_OP_BASE          0x0100
/* too few for the interrupt operations, so the driver asks for none */
#define PIO_OP_COUNT         1
#define VERSION_WORDS        5
#define VERSION_MARK         0x51454d55 /* "QEMU" */

static void rp1_mbox_update_irq(RP1MboxState *s)
{
    qemu_set_irq(s->irq, !!(s->host_events & s->irq_enable));
}

/* The reply: its length or a negative error, then the data */
static int rp1_firmware_request(uint32_t op, const uint32_t *data,
                                uint32_t *reply)
{
    switch (op) {
    case GET_FIRMWARE_VERSION:
        memset(reply, 0, VERSION_WORDS * 4);
        reply[0] = cpu_to_le32(VERSION_MARK);
        return VERSION_WORDS * 4;
    case GET_FEATURE:
        if (le32_to_cpu(data[0]) == FOURCC_PIO) {
            reply[0] = cpu_to_le32(PIO_OP_BASE);
            reply[1] = cpu_to_le32(PIO_OP_COUNT);
        } else {
            reply[0] = 0;
            reply[1] = 0;
        }
        return 8;
    default:
        qemu_log_mask(LOG_UNIMP, "rp1-mbox: firmware operation 0x%x\n", op);
        return -ENOSYS;
    }
}

static void rp1_mbox_serve(RP1MboxState *s)
{
    uint32_t *shmem = (uint32_t *)((uint8_t *)memory_region_get_ram_ptr(s->sram)
                                   + SHMEM_OFFSET);
    uint32_t reply[VERSION_WORDS];
    int ret = rp1_firmware_request(le32_to_cpu(shmem[0]) >> 16, shmem + 1,
                                   reply);

    if (ret > 0) {
        memcpy(shmem + 1, reply, ret);
    }
    shmem[0] = cpu_to_le32(ret);
    memory_region_set_dirty(s->sram, SHMEM_OFFSET, SHMEM_WORDS * 4);
    s->host_events |= DOORBELL_FIRMWARE;
}

static uint64_t rp1_mbox_read(void *opaque, hwaddr offset, unsigned size)
{
    RP1MboxState *s = opaque;

    switch (offset % RP1_ALIAS_SIZE) {
    case HOST_EVENTS:
        return s->host_events;
    case HOST_EVENT_IRQ_EN:
        return s->irq_enable;
    case HOST_EVENT_IRQ:
        return s->host_events & s->irq_enable;
    default:
        return 0;
    }
}

static void rp1_mbox_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    RP1MboxState *s = opaque;

    switch (offset % RP1_ALIAS_SIZE) {
    case PROC_EVENTS:
        /* the processors take their events at once */
        if (rp1_atomic_write(0, value, offset) & DOORBELL_FIRMWARE) {
            rp1_mbox_serve(s);
        }
        break;
    case HOST_EVENTS:
        s->host_events = rp1_atomic_write(s->host_events, value, offset);
        break;
    case HOST_EVENT_IRQ_EN:
        s->irq_enable = rp1_atomic_write(s->irq_enable, value, offset);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "rp1-mbox: write of SYSCFG register 0x%"
                      HWADDR_PRIx "\n", offset);
        break;
    }
    rp1_mbox_update_irq(s);
}

static const MemoryRegionOps rp1_mbox_ops = {
    .read = rp1_mbox_read,
    .write = rp1_mbox_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void rp1_mbox_reset(DeviceState *dev)
{
    RP1MboxState *s = RP1_MBOX(dev);

    s->host_events = 0;
    s->irq_enable = 0;
    rp1_mbox_update_irq(s);
}

static void rp1_mbox_init(Object *obj)
{
    RP1MboxState *s = RP1_MBOX(obj);

    memory_region_init_io(&s->iomem, obj, &rp1_mbox_ops, s, TYPE_RP1_MBOX,
                          RP1_BLOCK_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static const VMStateDescription vmstate_rp1_mbox = {
    .name = TYPE_RP1_MBOX,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(host_events, RP1MboxState),
        VMSTATE_UINT32(irq_enable, RP1MboxState),
        VMSTATE_END_OF_LIST()
    }
};

static void rp1_mbox_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->vmsd = &vmstate_rp1_mbox;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, rp1_mbox_reset);
}

static const TypeInfo rp1_mbox_types[] = {
    {
        .name          = TYPE_RP1_MBOX,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(RP1MboxState),
        .instance_init = rp1_mbox_init,
        .class_init    = rp1_mbox_class_init,
    },
};

DEFINE_TYPES(rp1_mbox_types)
