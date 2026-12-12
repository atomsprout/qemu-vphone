/*
 * QEMU Apple paravirtualized graphics device, MMIO (arm64) variant
 *
 * Copyright © 2023 Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * macOS guests drive a paravirtualized GPU, the device of Apple's
 * ParavirtualizedGraphics.framework, which implements 3d graphics passthrough
 * to the host as well as a proprietary guest communication channel. This
 * device model drives reims-vgpu, a library that implements the host side of
 * that device, from within QEMU as an MMIO-based system device for macOS on
 * arm64 VMs. Its second MMIO region is the IOSurface device, which maps the
 * guest's IOSurfaces.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "apple-gfx.h"
#include "trace.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "exec/cpu-common.h"

/*
 * Test only (VPHONE_SNAPSHOT_TEST): the device's state for a saved machine. A QMP "stop"
 * suspends the device (reims-vgpu's suspend state), the state goes into the migration
 * stream, and a load resumes the device from it. The IOSurface device has no suspend state:
 * the guest's writes of its ring registers are kept and written again.
 */
static struct SnapTest {
    uint32_t len;
    uint8_t *blob;
    uint32_t iosfc[16];
    uint32_t seen;
    uint32_t last_wr;
    uint8_t mapped[1024];
} snap;
static void *snap_dev;
/* Unmap commands whose status is not read yet: a surface something still holds stays. */
static struct { uint32_t idx, id; } snap_unmaps[256];
static unsigned snap_unmap_count, snap_unmap_busy;

static void snap_resolve_unmaps(void *iosfc)
{
    uint32_t rd = (uint32_t)rvg_iosurface_device_mmio_read(iosfc, 0x1020);
    unsigned kept = 0;

    for (unsigned i = 0; i < snap_unmap_count; i++) {
        uint32_t status;
        if ((int32_t)(rd - snap_unmaps[i].idx) <= 0) {
            snap_unmaps[kept++] = snap_unmaps[i];
            continue;
        }
        cpu_physical_memory_read(snap.iosfc[0] +
                                 (uint64_t)(snap_unmaps[i].idx % snap.iosfc[2]) * 16 + 8,
                                 &status, 4);
        if (status == 0) {
            snap.mapped[snap_unmaps[i].id >> 3] &= ~(1u << (snap_unmaps[i].id & 7));
        } else {
            snap_unmap_busy++;
        }
    }
    snap_unmap_count = kept;
}

OBJECT_DECLARE_SIMPLE_TYPE(AppleGFXMMIOState, APPLE_GFX_MMIO)

struct AppleGFXMMIOState {
    SysBusDevice parent_obj;

    AppleGFXState common;

    qemu_irq irq_gfx;
    qemu_irq irq_iosfc;
    MemoryRegion iomem_iosfc;
    RvgIOSurfaceDevice *pgiosfc;
    /* log2 of the guest's page size; arm64 guests use 16 KiB pages */
    uint32_t guest_page_shift;
    bool process_isolation;
};

/*
 * The IOSurface device's registers are 64 bits wide, and QEMU reads and
 * writes them as 32: a value read is truncated, then zero-extended, and a
 * value written is truncated. The vCPU calls the library itself, as
 * apple-gfx.c's accesses do: an access waits only on the IOSurface device's
 * thread, whose one callback schedules a BH.
 */
static uint64_t iosfc_read(void *opaque, hwaddr offset, unsigned size)
{
    AppleGFXMMIOState *s = opaque;
    uint64_t value = (uint32_t)rvg_iosurface_device_mmio_read(s->pgiosfc,
                                                              offset);

    trace_apple_gfx_mmio_iosfc_read(offset, value);
    return value;
}

static void iosfc_write(void *opaque, hwaddr offset, uint64_t val,
                        unsigned size)
{
    AppleGFXMMIOState *s = opaque;

    rvg_iosurface_device_mmio_write(s->pgiosfc, offset, (uint32_t)val);
    if (offset >= 0x1000 && offset < 0x1040) {
        snap.iosfc[(offset - 0x1000) >> 2] = (uint32_t)val;
        snap.seen |= 1u << ((offset - 0x1000) >> 2);
    }
    if (offset == 0x1018 && snap.iosfc[0] && snap.iosfc[2]) {
        /* The doorbell: note which ids the new commands map and unmap. */
        uint32_t wr = (uint32_t)val;
        snap_resolve_unmaps(s->pgiosfc);
        if (wr - snap.last_wr <= snap.iosfc[2]) {
            for (uint32_t i = snap.last_wr; i != wr; i++) {
                uint32_t cmd[2];
                cpu_physical_memory_read(snap.iosfc[0] +
                                         (uint64_t)(i % snap.iosfc[2]) * 16, cmd, 8);
                if (cmd[1] < 8192 && cmd[0] == 1) {
                    unsigned kept = 0;
                    for (unsigned k = 0; k < snap_unmap_count; k++) {
                        if (snap_unmaps[k].id != cmd[1]) {
                            snap_unmaps[kept++] = snap_unmaps[k];
                        }
                    }
                    snap_unmap_count = kept;
                    snap.mapped[cmd[1] >> 3] |= 1u << (cmd[1] & 7);
                } else if (cmd[1] < 8192 && cmd[0] == 2 &&
                           snap_unmap_count < ARRAY_SIZE(snap_unmaps)) {
                    snap_unmaps[snap_unmap_count].idx = i;
                    snap_unmaps[snap_unmap_count++].id = cmd[1];
                }
            }
        }
        snap.last_wr = wr;
    }
    trace_apple_gfx_mmio_iosfc_write(offset, val);
}

static const MemoryRegionOps apple_iosfc_ops = {
    .read = iosfc_read,
    .write = iosfc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
};

static void raise_irq_bh(void *opaque)
{
    qemu_irq *irq = opaque;

    qemu_irq_pulse(*irq);
}

/* On the IOSurface device's own thread. */
static void apple_gfx_mmio_iosfc_raise_interrupt_cb(void *ctx, uint32_t vector)
{
    AppleGFXMMIOState *s = ctx;

    trace_apple_gfx_iosfc_raise_irq(vector);
    aio_bh_schedule_oneshot(qemu_get_aio_context(),
                            raise_irq_bh, &s->irq_iosfc);
}

static bool apple_gfx_mmio_create_iosurface_device(AppleGFXMMIOState *s,
                                                   Error **errp)
{
    /* The library copies the ranges. */
    g_autoptr(GArray) memory_ranges = apple_gfx_new_memory_ranges(NULL);
    RvgMemoryMap memory_map = {
        .ranges = (const RvgMemoryRange *)memory_ranges->data,
        .range_count = memory_ranges->len,
    };
    RvgIOSurfaceCallbacks callbacks = {
        .struct_size = sizeof(callbacks),
        .ctx = s,
        .raise_interrupt = apple_gfx_mmio_iosfc_raise_interrupt_cb,
    };
    RvgIOSurfaceDeviceConfig config = {
        .struct_size = sizeof(config),
        .memory_map = &memory_map,
        .callbacks = &callbacks,
#ifdef CONFIG_RVG_GUEST_PAGE_SHIFT
        .guest_page_shift = s->guest_page_shift,
#endif
    };
    RvgStatus status;

    status = rvg_iosurface_device_create(&config, &s->pgiosfc);
    if (status != RVG_OK) {
        error_setg(errp, "apple-gfx-mmio: rvg_iosurface_device_create: %s",
                   rvg_status_message(status));
        return false;
    }
    return true;
}

/*
 * On a library thread (a FIFO's or the device's reporting thread), or inside
 * a call that may call back: an MMIO access, on the vCPU's thread, or
 * apple_gfx_mmio_reset's.
 */
static void apple_gfx_mmio_raise_interrupt_cb(void *ctx, uint32_t vector)
{
    AppleGFXMMIOState *s = ctx;

    trace_apple_gfx_raise_irq(vector);
    aio_bh_schedule_oneshot(qemu_get_aio_context(),
                            raise_irq_bh, &s->irq_gfx);
}

static void snap_vm_state(void *opaque, bool running, RunState state)
{
    AppleGFXMMIOState *s = opaque;
    RvgBytes bytes = { 0 };
    RvgStatus st;

    if (running && snap.blob) {
        /* Going on after a save: the device takes its state back. */
        RvgResumeError why = 0;
        bql_unlock();
        st = rvg_device_will_resume(s->common.pgdev, snap.blob, snap.len, &why);
        if (st == RVG_OK) {
            rvg_device_did_resume(s->common.pgdev);
        }
        bql_lock();
        fprintf(stderr, "snaptest: resumed in place, status %d\n", (int)st);
        g_free(snap.blob);
        snap.blob = NULL;
        snap.len = 0;
        return;
    }
    if (running || state != RUN_STATE_PAUSED || snap.blob) {
        return;
    }
    bql_unlock();
    rvg_device_will_suspend(s->common.pgdev);
    st = rvg_device_finish_suspend(s->common.pgdev, &bytes);
    bql_lock();
    g_usleep(200000);
    snap_resolve_unmaps(s->pgiosfc);
    {
        unsigned ids = 0;
        for (int i = 0; i < 8192; i++) {
            ids += (snap.mapped[i >> 3] >> (i & 7)) & 1;
        }
        fprintf(stderr, "snaptest: suspend status %d, %zu bytes, iosurface registers seen %x, "
                "%u ids mapped, counter %u, %u unmaps refused, %u not read\n", (int)st,
                bytes.length, snap.seen, ids, snap.last_wr, snap_unmap_busy, snap_unmap_count);
    }
    if (st == RVG_OK) {
        snap.blob = g_memdup2(bytes.data, bytes.length);
        snap.len = bytes.length;
        rvg_bytes_free(bytes);
    }
}

static void snap_iosfc_restore(AppleGFXMMIOState *s)
{
    uint32_t base = snap.iosfc[0], size = snap.iosfc[2];
    uint32_t id = 0, total = 0, ok = 0;
    g_autofree uint8_t *keep = NULL;
    g_autofree uint32_t *cmds = NULL;

    rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1030, snap.iosfc[12]);
    rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1010, snap.iosfc[4]);
    if (!base || !size || size > 0x100000) {
        return;
    }
    keep = g_malloc(size * 16);
    cmds = g_malloc(size * 16);
    cpu_physical_memory_read(base, keep, size * 16);
    while (id < 8192) {
        uint32_t n = 0;
        bool done = false;

        memset(cmds, 0, size * 16);
        while (id < 8192 && n < size) {
            if (snap.mapped[id >> 3] & (1u << (id & 7))) {
                cmds[n * 4] = 1;
                cmds[n * 4 + 1] = id;
                n++;
            }
            id++;
        }
        if (!n) {
            break;
        }
        cpu_physical_memory_write(base, cmds, n * 16);
        rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1000, base);
        rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1020, 0);
        rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1008, size);
        rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1018, n);
        for (int i = 0; i < 10000 && !done; i++) {
            done = (uint32_t)rvg_iosurface_device_mmio_read(s->pgiosfc, 0x1020) == n;
            g_usleep(1000);
        }
        g_usleep(20000);
        cpu_physical_memory_read(base, cmds, n * 16);
        for (uint32_t i = 0; i < n; i++) {
            ok += cmds[i * 4 + 2] == 0;
        }
        total += n;
        if (!done) {
            fprintf(stderr, "snaptest: the IOSurface ring did not finish\n");
            break;
        }
    }
    cpu_physical_memory_write(base, keep, size * 16);
    rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1000, base);
    rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1020, snap.last_wr);
    rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1018, snap.last_wr);
    rvg_iosurface_device_mmio_write(s->pgiosfc, 0x1008, size);
    fprintf(stderr, "snaptest: IOSurface device: %u surfaces mapped again, %u accepted, "
            "ring of %u at 0x%x, counter %u\n", total, ok, size, base, snap.last_wr);
}

static int snap_post_load(void *opaque, int version_id)
{
    AppleGFXMMIOState *s = snap_dev;
    RvgResumeError why = 0;
    RvgStatus st;

    if (!snap.len) {
        fprintf(stderr, "snaptest: no device state in the stream\n");
        return 0;
    }
    if (!getenv("VPHONE_SNAP_GPU_FIRST")) {
        snap_iosfc_restore(s);
    }
    st = rvg_device_will_resume(s->common.pgdev, snap.blob, snap.len, &why);
    fprintf(stderr, "snaptest: will_resume status %d reason %u (%u bytes, iosurface %x)\n",
            (int)st, (unsigned)why, snap.len, snap.seen);
    if (st == RVG_OK) {
        rvg_device_did_resume(s->common.pgdev);
        fprintf(stderr, "snaptest: did_resume returned\n");
    }
    if (getenv("VPHONE_SNAP_GPU_FIRST")) {
        snap_iosfc_restore(s);
    }
    g_free(snap.blob);
    snap.blob = NULL;
    snap.len = 0;
    return 0;
}

static const VMStateDescription vmstate_snap_test = {
    .name = "apple-gfx-snaptest",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = snap_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(len, struct SnapTest),
        VMSTATE_VBUFFER_ALLOC_UINT32(blob, struct SnapTest, 1, NULL, len),
        VMSTATE_UINT32_ARRAY(iosfc, struct SnapTest, 16),
        VMSTATE_UINT32(seen, struct SnapTest),
        VMSTATE_UINT32(last_wr, struct SnapTest),
        VMSTATE_UINT8_ARRAY(mapped, struct SnapTest, 1024),
        VMSTATE_END_OF_LIST()
    },
};

static void apple_gfx_mmio_realize(DeviceState *dev, Error **errp)
{
    AppleGFXMMIOState *s = APPLE_GFX_MMIO(dev);
    RvgHostCallbacks callbacks = {
        .struct_size = sizeof(callbacks),
        .ctx = s,
        .raise_interrupt = apple_gfx_mmio_raise_interrupt_cb,
    };
    RvgDeviceConfig config = {
        .struct_size = sizeof(config),
        /* The IOSurface device made below maps the guest's IOSurfaces. */
        .use_iosurface_mapper = true,
        .process_isolation = s->process_isolation,
        .callbacks = &callbacks,
#ifdef CONFIG_RVG_GUEST_PAGE_SHIFT
        .guest_page_shift = s->guest_page_shift,
#endif
    };

    if (!apple_gfx_common_realize(&s->common, dev, &config, errp)) {
        return;
    }

    apple_gfx_mmio_create_iosurface_device(s, errp);
    if (getenv("VPHONE_SNAPSHOT_TEST")) {
        snap_dev = s;
        qemu_add_vm_change_state_handler(snap_vm_state, s);
        vmstate_register(NULL, 0, &vmstate_snap_test, &snap);
    }
}

static void apple_gfx_mmio_init(Object *obj)
{
    AppleGFXMMIOState *s = APPLE_GFX_MMIO(obj);

    apple_gfx_common_init(obj, &s->common, TYPE_APPLE_GFX_MMIO);

    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->common.iomem_gfx);
    memory_region_init_io(&s->iomem_iosfc, obj, &apple_iosfc_ops, s,
                          TYPE_APPLE_GFX_MMIO, 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem_iosfc);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq_gfx);
    sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq_iosfc);
}

static void apple_gfx_mmio_finalize(Object *obj)
{
    AppleGFXMMIOState *s = APPLE_GFX_MMIO(obj);

    apple_gfx_common_finalize(&s->common);
}

static void apple_gfx_mmio_reset(Object *obj, ResetType type)
{
    AppleGFXMMIOState *s = APPLE_GFX_MMIO(obj);

    rvg_device_reset(s->common.pgdev);
}

static const Property apple_gfx_mmio_properties[] = {
    DEFINE_PROP_ARRAY("display-modes", AppleGFXMMIOState,
                      common.num_display_modes, common.display_modes,
                      qdev_prop_apple_gfx_display_mode, AppleGFXDisplayMode),
    /* The guest's display ports, 1 to RVG_MAX_DISPLAY_PORTS. */
    DEFINE_PROP_UINT32("displays", AppleGFXMMIOState, common.num_displays, 1),
    /*
     * In window mode, the mode the guest runs first, scaled by the window:
     * "<width>x<height>" (default 1920x1080), at 1x or followed by "@<ppi>",
     * the density the guest is told for it, or "host" for the host screen's
     * own modes at its density.
     */
    DEFINE_PROP_STRING("resolution", AppleGFXMMIOState, common.resolution),
    /* An explicit display-modes list describes the native panel, first. */
    DEFINE_PROP_UINT32("pixels-per-inch", AppleGFXMMIOState,
                       common.pixels_per_inch, 0),
    /*
     * The library's default is its own build's page size; on an x86_64 host
     * that would be 4 KiB, while every guest of this arm64 device uses 16.
     */
    /*
     * Each user task in its own host process, as on macOS. On Linux that needs
     * every guest RAM range mapped in whole guest pages; turn it off to run
     * the tasks in QEMU's process.
     */
    DEFINE_PROP_BOOL("process-isolation", AppleGFXMMIOState,
                     process_isolation, true),
    DEFINE_PROP_UINT32("guest-page-shift", AppleGFXMMIOState,
                       guest_page_shift, 14),
};

static void apple_gfx_mmio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = apple_gfx_mmio_reset;
    dc->hotpluggable = false;
    dc->realize = apple_gfx_mmio_realize;

    device_class_set_props(dc, apple_gfx_mmio_properties);
}

static const TypeInfo apple_gfx_mmio_types[] = {
    {
        .name          = TYPE_APPLE_GFX_MMIO,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(AppleGFXMMIOState),
        .class_init    = apple_gfx_mmio_class_init,
        .instance_init = apple_gfx_mmio_init,
        .instance_finalize = apple_gfx_mmio_finalize,
    }
};
DEFINE_TYPES(apple_gfx_mmio_types)
