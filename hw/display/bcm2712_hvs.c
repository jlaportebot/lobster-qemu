/*
 * BCM2712 HVS (Hardware Video Scaler) generation 6
 *
 * Implements register storage, display list memory, 3 channels, and software
 * plane composition into a QEMU DisplaySurface.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/display/bcm2712_hvs.h"
#include "migration/vmstate.h"

#define SCALER6_DISPCTRL    0x0000
#define SCALER6_DISPSTAT    0x0004
#define SCALER6_DISP0_BASE  0x0030
#define SCALER6_DISP_STRIDE 0x0020
#define SCALER6_DISPX_CTRL0 0x0000
#define SCALER6_DISPX_CTRL1 0x0004
#define SCALER6_DISPX_BGND  0x0008
#define SCALER6_DISPX_LPTRS 0x000c
#define SCALER6_DISPX_STAT  0x0014
#define SCALER6_DISPX_DL    0x0018
#define SCALER6_DISPX_RUN   0x001c
#define SCALER6_DISPX_CTRL0_ENB    (1u << 31)
#define SCALER6_DISPX_CTRL0_FWIDTH(v) (((v) >> 16) & 0x1fffu)
#define SCALER6_DISPX_CTRL0_LINES(v)  ((v) & 0x1fffu)
#define SCALER6_DISPLIST0   0x0020
#define SCALER6_DISPLIST1   0x0024
#define SCALER6_DISPLIST2   0x0028

#define SCALER6_CTL0_END    (1u << 31)
#define SCALER6_CTL0_VALID  (1u << 30)
#define SCALER6_CTL0_UNITY  (1u << 15)
#define SCALER6_CTL0_ORDERRGBA_SHIFT 13
#define SCALER6_CTL0_ORDERRGBA_MASK  0x3u
#define SCALER6_CTL2_ALPHA_MODE_SHIFT 30
#define SCALER6_CTL2_ALPHA_MODE_MASK  0x3u
#define SCALER6_ALPHA_MODE_FIXED      1u
#define SCALER6_ORDER_RGBA            0u
#define SCALER6_ORDER_BGRA            1u
#define SCALER6_ORDER_ARGB            2u
#define SCALER6_ORDER_ABGR            3u
#define SCALER6_POS0_HFLIP  (1u << 15)
#define SCALER6_PTR0_VFLIP  (1u << 31)

static uint8_t clamp_u8(int v)
{
    if (v < 0) {
        return 0;
    }
    return v > 255 ? 255 : (uint8_t)v;
}

static uint32_t yuv_to_argb(uint8_t y, uint8_t u, uint8_t v, uint8_t a)
{
    int c = (int)y - 16;
    int d = (int)u - 128;
    int e = (int)v - 128;
    uint8_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
    uint8_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
    uint8_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);

    return ((uint32_t)a << 24) | ((uint32_t)r << 16) |
           ((uint32_t)g << 8) | b;
}

static uint32_t hvs_blend_pixel(uint32_t dst, uint32_t src, uint8_t alpha)
{
    uint32_t sa = ((src >> 24) * alpha + 127) / 255;
    uint32_t inv = 255 - sa;
    uint32_t r = (((src >> 16) & 0xff) * sa + ((dst >> 16) & 0xff) * inv) / 255;
    uint32_t g = (((src >> 8) & 0xff) * sa + ((dst >> 8) & 0xff) * inv) / 255;
    uint32_t b = ((src & 0xff) * sa + (dst & 0xff) * inv) / 255;

    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static uint32_t hvs_fetch_rgb(AddressSpace *as, const BCM2712HVSPlane *p,
                              uint32_t sx, uint32_t sy)
{
    uint64_t addr = p->addr + (uint64_t)sy * p->pitch;
    uint32_t raw;

    if (p->fmt == HVS_FMT_RGB565) {
        uint16_t v = address_space_lduw_le(as, addr + sx * 2,
                                           MEMTXATTRS_UNSPECIFIED, NULL);
        uint32_t r = ((v >> 11) & 0x1f) * 255 / 31;
        uint32_t g = ((v >> 5) & 0x3f) * 255 / 63;
        uint32_t b = (v & 0x1f) * 255 / 31;
        return 0xff000000u | (r << 16) | (g << 8) | b;
    }
    raw = address_space_ldl_le(as, addr + sx * 4, MEMTXATTRS_UNSPECIFIED, NULL);
    switch (p->fmt) {
    case HVS_FMT_XRGB8888:
        return 0xff000000u | (raw & 0x00ffffffu);
    case HVS_FMT_ARGB8888:
        return raw;
    case HVS_FMT_ABGR8888:
        return (raw & 0xff00ff00u) | ((raw & 0xffu) << 16) |
               ((raw >> 16) & 0xffu);
    case HVS_FMT_BGRA8888:
        return ((raw & 0xffu) << 24) | ((raw & 0xff00u) << 8) |
               ((raw >> 8) & 0xff00u) | ((raw >> 24) & 0xffu);
    case HVS_FMT_RGBA8888: {
        uint32_t pixel;
        switch (p->order_rgba) {
        case SCALER6_ORDER_BGRA:
            pixel = ((raw & 0xffu) << 24) | ((raw & 0xff00u) << 8) |
                    ((raw >> 8) & 0xff00u) | ((raw >> 24) & 0xffu);
            break;
        case SCALER6_ORDER_ARGB:
            pixel = raw;
            break;
        case SCALER6_ORDER_ABGR:
            pixel = (raw & 0xff00ff00u) | ((raw & 0xffu) << 16) |
                    ((raw >> 16) & 0xffu);
            break;
        case SCALER6_ORDER_RGBA:
        default:
            pixel = ((raw & 0xffu) << 24) | (raw >> 8);
            break;
        }
        if (p->alpha_mode == SCALER6_ALPHA_MODE_FIXED) {
            pixel |= 0xff000000u;
        }
        return pixel;
    }
    case HVS_FMT_XRGB2101010: {
        uint32_t r = (raw >> 22) & 0xffu;
        uint32_t g = (raw >> 12) & 0xffu;
        uint32_t b = (raw >> 2) & 0xffu;
        return 0xff000000u | (r << 16) | (g << 8) | b;
    }
    default:
        return 0xff000000u;
    }
}

static uint32_t hvs_fetch_yuv(AddressSpace *as, const BCM2712HVSPlane *p,
                              uint32_t sx, uint32_t sy)
{
    uint8_t y = address_space_ldub(as, p->addr + (uint64_t)sy * p->pitch + sx,
                                   MEMTXATTRS_UNSPECIFIED, NULL);
    uint64_t uv_base = p->uv_addr + (uint64_t)(sy / 2) * p->uv_pitch;
    uint8_t u, v;

    if (p->fmt == HVS_FMT_NV12) {
        uint64_t off = uv_base + (sx & ~1u);
        u = address_space_ldub(as, off, MEMTXATTRS_UNSPECIFIED, NULL);
        v = address_space_ldub(as, off + 1, MEMTXATTRS_UNSPECIFIED, NULL);
    } else {
        uint64_t v_base = uv_base + (uint64_t)(p->src_h / 2) * p->uv_pitch;
        u = address_space_ldub(as, uv_base + sx / 2,
                               MEMTXATTRS_UNSPECIFIED, NULL);
        v = address_space_ldub(as, v_base + sx / 2,
                               MEMTXATTRS_UNSPECIFIED, NULL);
    }
    return yuv_to_argb(y, u, v, 0xff);
}

static void hvs_compose_plane(BCM2712HVSState *s, uint32_t *fb,
                              const BCM2712HVSPlane *p)
{
    AddressSpace *as = s->dma_mr ? &s->dma_as : &address_space_memory;
    bool is_yuv = (p->fmt == HVS_FMT_NV12 || p->fmt == HVS_FMT_YUV420);
    uint32_t dy, dx;

    if (!p->dst_w || !p->dst_h || !p->src_w || !p->src_h) {
        return;
    }
    for (dy = 0; dy < p->dst_h; dy++) {
        uint32_t oy = p->dst_y + dy;
        uint32_t sy = (dy * p->src_h) / p->dst_h;
        if (oy >= s->height) {
            break;
        }
        if (p->vflip) {
            sy = p->src_h - 1 - sy;
        }
        for (dx = 0; dx < p->dst_w; dx++) {
            uint32_t ox = p->dst_x + dx;
            uint32_t sx = (dx * p->src_w) / p->dst_w;
            uint32_t src, *dst;
            if (ox >= s->width) {
                break;
            }
            if (p->hflip) {
                sx = p->src_w - 1 - sx;
            }
            src = is_yuv ? hvs_fetch_yuv(as, p, sx, sy)
                         : hvs_fetch_rgb(as, p, sx, sy);
            dst = &fb[(uint64_t)oy * s->width + ox];
            *dst = hvs_blend_pixel(*dst, src, p->alpha);
        }
    }
}

static bool hvs_decode_plane(BCM2712HVSState *s, uint32_t *idx,
                             BCM2712HVSPlane *p)
{
    uint32_t ctl0, pos0, ctl2, pos1, pos2, ptr0, ptr1, pitch;

    if (*idx + 9 >= BCM2712_HVS_DLIST_WORDS) {
        qemu_log_mask(LOG_GUEST_ERROR, "bcm2712-hvs: dlist overrun\n");
        return false;
    }
    ctl0 = s->dlist[(*idx)++];
    if ((ctl0 & SCALER6_CTL0_END) || !(ctl0 & SCALER6_CTL0_VALID)) {
        return false;
    }
    pos0 = s->dlist[(*idx)++];
    ctl2 = s->dlist[(*idx)++];
    p->alpha = (ctl2 >> 4) & 0xffu;
    if (p->alpha == 0) {
        p->alpha = 0xffu;
    }
    if (!(ctl0 & SCALER6_CTL0_UNITY)) {
        pos1 = s->dlist[(*idx)++];
        p->dst_w = (pos1 & 0x1fffu) + 1;
        p->dst_h = ((pos1 >> 16) & 0x1fffu) + 1;
    }
    pos2 = s->dlist[(*idx)++];
    (*idx)++; /* pos3 context word (0xc0c0c0c0) */
    ptr0 = s->dlist[(*idx)++];
    ptr1 = s->dlist[(*idx)++];
    pitch = s->dlist[(*idx)++];

    p->fmt = ctl0 & 0x1fu;
    p->order_rgba = (ctl0 >> SCALER6_CTL0_ORDERRGBA_SHIFT) &
                    SCALER6_CTL0_ORDERRGBA_MASK;
    p->alpha_mode = (ctl2 >> SCALER6_CTL2_ALPHA_MODE_SHIFT) &
                    SCALER6_CTL2_ALPHA_MODE_MASK;
    p->hflip = (pos0 & SCALER6_POS0_HFLIP) != 0;
    p->vflip = (ptr0 & SCALER6_PTR0_VFLIP) != 0;
    p->dst_x = pos0 & 0x1fffu;
    p->dst_y = (pos0 >> 16) & 0x1fffu;
    p->src_w = (pos2 & 0x1fffu) + 1;
    p->src_h = ((pos2 >> 16) & 0x1fffu) + 1;
    if (ctl0 & SCALER6_CTL0_UNITY) {
        p->dst_w = p->src_w;
        p->dst_h = p->src_h;
    }
    p->addr = ((uint64_t)(ptr0 & 0xffu) << 32) | ptr1;
    p->pitch = pitch & 0x1ffffu;
    return true;
}

static void hvs_render_channel(BCM2712HVSState *s, int ch, uint32_t *fb)
{
    uint32_t idx = s->disp_list_x[ch];
    uint32_t bkgnd = 0xff000000u | (s->disp_bkgnd[ch] & 0x00ffffffu);
    uint32_t i, planes = 0;

    for (i = 0; i < s->width * s->height; i++) {
        fb[i] = bkgnd;
    }
    while (planes < BCM2712_HVS_MAX_PLANES) {
        BCM2712HVSPlane p = {};
        if (!hvs_decode_plane(s, &idx, &p)) {
            break;
        }
        hvs_compose_plane(s, fb, &p);
        planes++;
    }
}

static void hvs_update_display(void *opaque)
{
    BCM2712HVSState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    uint32_t *fb;
    int active_ch = -1, ch;

    for (ch = 0; ch < BCM2712_HVS_NUM_CH; ch++) {
        if (s->disp_ctrl0[ch] & SCALER6_DISPX_CTRL0_ENB) {
            active_ch = ch;
            break;
        }
    }
    if ((!s->dirty && active_ch < 0) || !surface) {
        return;
    }
    if (active_ch < 0) {
        active_ch = 0;
    }
    fb = surface_data(surface);
    s->width = surface_width(surface);
    s->height = surface_height(surface);
    hvs_render_channel(s, active_ch, fb);
    s->dirty = false;
    dpy_gfx_update_full(s->con);
    qemu_irq_pulse(s->eof_irq[active_ch]);
}

static uint64_t hvs_read_disp_ch(BCM2712HVSState *s, int ch, hwaddr off)
{
    switch (off) {
    case SCALER6_DISPX_CTRL0:
        return s->disp_ctrl0[ch];
    case SCALER6_DISPX_BGND:
        return s->disp_bkgnd[ch];
    case SCALER6_DISPX_LPTRS:
    case SCALER6_DISPX_DL:
        return s->disp_list_x[ch];
    case SCALER6_DISPX_STAT:
        return (s->disp_ctrl0[ch] & SCALER6_DISPX_CTRL0_ENB) ?
               (s->dispstat | (2u << 13)) : s->dispstat;
    default:
        return 0;
    }
}

static void hvs_write_disp_ch(BCM2712HVSState *s, int ch, hwaddr off,
                              uint32_t v)
{
    switch (off) {
    case SCALER6_DISPX_CTRL0: {
        uint32_t w = SCALER6_DISPX_CTRL0_FWIDTH(v) + 1;
        uint32_t h = SCALER6_DISPX_CTRL0_LINES(v) + 1;
        s->disp_ctrl0[ch] = v;
        if ((v & SCALER6_DISPX_CTRL0_ENB) && w > 0 && h > 0) {
            qemu_console_resize(s->con, w, h);
            hvs_update_display(s);
        }
        s->dirty = true;
        break;
    }
    case SCALER6_DISPX_BGND:
        s->disp_bkgnd[ch] = v;
        s->dirty = true;
        break;
    case SCALER6_DISPX_LPTRS:
    case SCALER6_DISPX_DL:
        s->disp_list_x[ch] = v & 0xfffu;
        s->dirty = true;
        if (s->disp_ctrl0[ch] & SCALER6_DISPX_CTRL0_ENB) {
            hvs_update_display(s);
        }
        break;
    case SCALER6_DISPX_STAT:
        s->dispstat &= ~v;
        break;
    default:
        break;
    }
}

static uint64_t bcm2712_hvs_read(void *opaque, hwaddr offset, unsigned size)
{
    BCM2712HVSState *s = opaque;

    if (offset >= BCM2712_HVS_DLIST_OFF &&
        offset < BCM2712_HVS_DLIST_OFF + sizeof(s->dlist)) {
        return s->dlist[(offset - BCM2712_HVS_DLIST_OFF) / 4];
    }
    if (offset >= SCALER6_DISP0_BASE &&
        offset < SCALER6_DISP0_BASE + BCM2712_HVS_NUM_CH * SCALER6_DISP_STRIDE) {
        hwaddr rel = offset - SCALER6_DISP0_BASE;
        return hvs_read_disp_ch(s, rel / SCALER6_DISP_STRIDE,
                                rel % SCALER6_DISP_STRIDE);
    }
    switch (offset) {
    case SCALER6_DISPCTRL:
        return s->dispctrl;
    case SCALER6_DISPSTAT:
        return BCM2712_HVS_DLIST_WORDS;
    case 0x0008:
    case 0x000c:
    case 0x0010:
    case 0x0014:
        return 0x00001000u;
    case SCALER6_DISPLIST0 ... SCALER6_DISPLIST2:
        return s->disp_list_x[(offset - SCALER6_DISPLIST0) / 4];
    default:
        return 0;
    }
}

static void bcm2712_hvs_write(void *opaque, hwaddr offset, uint64_t val,
                              unsigned size)
{
    BCM2712HVSState *s = opaque;
    uint32_t v = val;

    if (offset >= BCM2712_HVS_DLIST_OFF &&
        offset < BCM2712_HVS_DLIST_OFF + sizeof(s->dlist)) {
        s->dlist[(offset - BCM2712_HVS_DLIST_OFF) / 4] = v;
        s->dirty = true;
        return;
    }
    if (offset >= SCALER6_DISP0_BASE &&
        offset < SCALER6_DISP0_BASE + BCM2712_HVS_NUM_CH * SCALER6_DISP_STRIDE) {
        hwaddr rel = offset - SCALER6_DISP0_BASE;
        hvs_write_disp_ch(s, rel / SCALER6_DISP_STRIDE,
                          rel % SCALER6_DISP_STRIDE, v);
        return;
    }
    switch (offset) {
    case SCALER6_DISPCTRL:
        s->dispctrl = v;
        s->dirty = true;
        break;
    case SCALER6_DISPSTAT:
        s->dispstat &= ~v;
        break;
    case SCALER6_DISPLIST0 ... SCALER6_DISPLIST2:
        s->disp_list_x[(offset - SCALER6_DISPLIST0) / 4] = v;
        s->dirty = true;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps bcm2712_hvs_ops = {
    .read = bcm2712_hvs_read,
    .write = bcm2712_hvs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const GraphicHwOps bcm2712_hvs_gfx_ops = {
    .gfx_update = hvs_update_display,
};

static void bcm2712_hvs_reset(DeviceState *dev)
{
    BCM2712HVSState *s = BCM2712_HVS(dev);

    s->dispctrl = 0;
    s->dispstat = 0;
    memset(s->disp_ctrl0, 0, sizeof(s->disp_ctrl0));
    memset(s->disp_list_x, 0, sizeof(s->disp_list_x));
    memset(s->disp_bkgnd, 0, sizeof(s->disp_bkgnd));
    memset(s->dlist, 0, sizeof(s->dlist));
    s->dirty = true;
}

static void bcm2712_hvs_realize(DeviceState *dev, Error **errp)
{
    BCM2712HVSState *s = BCM2712_HVS(dev);
    int i;

    memory_region_init_io(&s->mmio, OBJECT(s), &bcm2712_hvs_ops, s,
                          TYPE_BCM2712_HVS, BCM2712_HVS_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    for (i = 0; i < BCM2712_HVS_NUM_CH; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->eof_irq[i]);
    }
    if (s->dma_mr) {
        address_space_init(&s->dma_as, s->dma_mr, "bcm2712-hvs-dma");
    }
    s->width = 640;
    s->height = 480;
    s->con = graphic_console_init(dev, 0, &bcm2712_hvs_gfx_ops, s);
}

static const VMStateDescription vmstate_bcm2712_hvs = {
    .name = TYPE_BCM2712_HVS,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(dispctrl, BCM2712HVSState),
        VMSTATE_UINT32_ARRAY(disp_ctrl0, BCM2712HVSState, BCM2712_HVS_NUM_CH),
        VMSTATE_UINT32(dispstat, BCM2712HVSState),
        VMSTATE_UINT32_ARRAY(disp_list_x, BCM2712HVSState, BCM2712_HVS_NUM_CH),
        VMSTATE_UINT32_ARRAY(disp_bkgnd, BCM2712HVSState, BCM2712_HVS_NUM_CH),
        VMSTATE_UINT32_ARRAY(dlist, BCM2712HVSState, BCM2712_HVS_DLIST_WORDS),
        VMSTATE_UINT32(width, BCM2712HVSState),
        VMSTATE_UINT32(height, BCM2712HVSState),
        VMSTATE_BOOL(dirty, BCM2712HVSState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property bcm2712_hvs_properties[] = {
    DEFINE_PROP_LINK("dma-mr", BCM2712HVSState, dma_mr,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static void bcm2712_hvs_class_init(ObjectClass *oc, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = bcm2712_hvs_realize;
    dc->vmsd = &vmstate_bcm2712_hvs;
    device_class_set_legacy_reset(dc, bcm2712_hvs_reset);
    device_class_set_props(dc, bcm2712_hvs_properties);
}

static const TypeInfo bcm2712_hvs_type_info = {
    .name = TYPE_BCM2712_HVS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(BCM2712HVSState),
    .class_init = bcm2712_hvs_class_init,
};

static void bcm2712_hvs_register_types(void)
{
    type_register_static(&bcm2712_hvs_type_info);
}

type_init(bcm2712_hvs_register_types);
