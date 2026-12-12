/*
 * Apple virtual-platform power source (battery) for vresearch101.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The guest's AppleVirtualPlatformPowerSource binds to PCI 106b:1a07 over the
 * Apple VirtIO PCI transport. It reads one config byte (0 = a battery is
 * installed, 1 = none), then parks a single buffer on queue 0 and waits. The
 * device completes that buffer with a 12-byte state message whenever the
 * state changes; the driver publishes it and parks the buffer again. So the
 * buffer must be completed once per change and never unconditionally.
 *
 * Message, packed little-endian:
 *   0  u8   type, always 1
 *   1  f64  charge percent, 0.0 to 100.0
 *   9  u8   bit 0: external power connected
 *   10 u8   bit 0: charging
 *   11 u8   bit 0: fully charged
 *
 * The layout comes from disassembling the guest driver.
 *
 * State is changed at run time through QOM, for example:
 *   qom-set /machine/battery charge 80
 *   qom-set /machine/battery connected false
 */

#include "qemu/osdep.h"
#include "hw/vmapple/vmapple.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-pci.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_ids.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/iov.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qapi/visitor.h"

#define TYPE_VMAPPLE_POWER_SOURCE_DEVICE "vresearch-power-source-device"
OBJECT_DECLARE_SIMPLE_TYPE(PowerSourceDevice, VMAPPLE_POWER_SOURCE_DEVICE)
OBJECT_DECLARE_SIMPLE_TYPE(PowerSourcePCI, VMAPPLE_POWER_SOURCE_PCI)

#define POWER_SOURCE_MSG_LEN 12

struct PowerSourceDevice {
    VirtIODevice parent_obj;

    VirtQueue *vq;
    double charge;
    bool connected;
    bool charging;
    /* The guest has not seen the current state yet. */
    bool dirty;
};

struct PowerSourcePCI {
    VirtIOPCIProxy parent_obj;

    PowerSourceDevice vdev;
};

static void power_source_flush(PowerSourceDevice *s)
{
    VirtIODevice *vdev = VIRTIO_DEVICE(s);
    VirtQueueElement *elem;
    uint8_t msg[POWER_SOURCE_MSG_LEN];
    uint64_t bits;

    if (!s->dirty || !(vdev->status & VIRTIO_CONFIG_S_DRIVER_OK) ||
        !virtio_queue_ready(s->vq)) {
        return;
    }
    elem = virtqueue_pop(s->vq, sizeof(*elem));
    if (!elem) {
        return;
    }
    if (iov_size(elem->in_sg, elem->in_num) < sizeof(msg)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "power-source: guest buffer shorter than %zu bytes\n",
                      sizeof(msg));
        virtqueue_push(s->vq, elem, 0);
        g_free(elem);
        return;
    }

    memcpy(&bits, &s->charge, sizeof(bits));
    msg[0] = 1;
    stq_le_p(msg + 1, bits);
    msg[9] = s->connected;
    msg[10] = s->charging && s->connected && s->charge < 100.0;
    msg[11] = s->charge >= 100.0;
    iov_from_buf(elem->in_sg, elem->in_num, 0, msg, sizeof(msg));
    virtqueue_push(s->vq, elem, sizeof(msg));
    g_free(elem);
    s->dirty = false;
    virtio_notify(vdev, s->vq);
}

static void power_source_handle_queue(VirtIODevice *vdev, VirtQueue *vq)
{
    power_source_flush(VMAPPLE_POWER_SOURCE_DEVICE(vdev));
}

static int power_source_set_status(VirtIODevice *vdev, uint8_t status)
{
    PowerSourceDevice *s = VMAPPLE_POWER_SOURCE_DEVICE(vdev);

    if (status & VIRTIO_CONFIG_S_DRIVER_OK) {
        power_source_flush(s);
    }
    return 0;
}

static void power_source_reset(VirtIODevice *vdev)
{
    /* A driver that starts again needs the state once more. */
    VMAPPLE_POWER_SOURCE_DEVICE(vdev)->dirty = true;
}

static void power_source_get_config(VirtIODevice *vdev, uint8_t *config)
{
    config[0] = 0; /* a battery is installed */
}

static uint64_t power_source_get_features(VirtIODevice *vdev,
                                          uint64_t features, Error **errp)
{
    return features;
}

static void power_source_device_realize(DeviceState *dev, Error **errp)
{
    PowerSourceDevice *s = VMAPPLE_POWER_SOURCE_DEVICE(dev);
    VirtIODevice *vdev = VIRTIO_DEVICE(dev);

    virtio_init(vdev, PCI_DEVICE_ID_APPLE_VIRTIO_POWER, 1);
    vdev->name = "vresearch-power-source";
    s->vq = virtio_add_queue(vdev, 16, power_source_handle_queue);
    s->dirty = true;
}

static void power_source_device_unrealize(DeviceState *dev)
{
    virtio_del_queue(VIRTIO_DEVICE(dev), 0);
    virtio_cleanup(VIRTIO_DEVICE(dev));
}

static const VMStateDescription vmstate_power_source = {
    .name = TYPE_VMAPPLE_POWER_SOURCE_DEVICE,
    .unmigratable = 1,
};

static void power_source_device_init(Object *obj)
{
    PowerSourceDevice *s = VMAPPLE_POWER_SOURCE_DEVICE(obj);

    s->charge = 100.0;
    s->connected = true;
    s->charging = true;
}

static void power_source_device_class_init(ObjectClass *klass,
                                           const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);

    dc->vmsd = getenv("VPHONE_SNAPSHOT_TEST") ? NULL : &vmstate_power_source;
    vdc->realize = power_source_device_realize;
    vdc->unrealize = power_source_device_unrealize;
    vdc->get_features = power_source_get_features;
    vdc->get_config = power_source_get_config;
    vdc->set_status = power_source_set_status;
    vdc->reset = power_source_reset;
}

static const TypeInfo power_source_device_info = {
    .name          = TYPE_VMAPPLE_POWER_SOURCE_DEVICE,
    .parent        = TYPE_VIRTIO_DEVICE,
    .instance_size = sizeof(PowerSourceDevice),
    .instance_init = power_source_device_init,
    .class_init    = power_source_device_class_init,
};

/* Run-time state, exposed on the PCI device so one QOM path reaches it. */

static void power_source_changed(PowerSourceDevice *s)
{
    s->dirty = true;
    power_source_flush(s);
}

static void power_source_get_charge(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    double value = VMAPPLE_POWER_SOURCE_PCI(obj)->vdev.charge;

    visit_type_number(v, name, &value, errp);
}

static void power_source_set_charge(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    PowerSourceDevice *s = &VMAPPLE_POWER_SOURCE_PCI(obj)->vdev;
    double value;

    if (!visit_type_number(v, name, &value, errp)) {
        return;
    }
    /* The guest driver rejects anything outside this range. */
    if (!(value >= 0.0 && value <= 100.0)) {
        error_setg(errp, "charge must be between 0 and 100");
        return;
    }
    s->charge = value;
    power_source_changed(s);
}

static bool power_source_get_connected(Object *obj, Error **errp)
{
    return VMAPPLE_POWER_SOURCE_PCI(obj)->vdev.connected;
}

static void power_source_set_connected(Object *obj, bool value, Error **errp)
{
    PowerSourceDevice *s = &VMAPPLE_POWER_SOURCE_PCI(obj)->vdev;

    s->connected = value;
    power_source_changed(s);
}

static bool power_source_get_charging(Object *obj, Error **errp)
{
    return VMAPPLE_POWER_SOURCE_PCI(obj)->vdev.charging;
}

static void power_source_set_charging(Object *obj, bool value, Error **errp)
{
    PowerSourceDevice *s = &VMAPPLE_POWER_SOURCE_PCI(obj)->vdev;

    s->charging = value;
    power_source_changed(s);
}

static const Property power_source_pci_properties[] = {
    DEFINE_PROP_UINT32("vectors", VirtIOPCIProxy, nvectors, 2),
};

static void power_source_pci_realize(VirtIOPCIProxy *vpci_dev, Error **errp)
{
    PowerSourcePCI *dev = VMAPPLE_POWER_SOURCE_PCI(vpci_dev);
    PCIDevice *pci_dev = PCI_DEVICE(vpci_dev);

    virtio_pci_force_virtio_1(vpci_dev);
    if (!qdev_realize(DEVICE(&dev->vdev), BUS(&vpci_dev->bus), errp)) {
        return;
    }
    pci_config_set_vendor_id(pci_dev->config, PCI_VENDOR_ID_APPLE);
    pci_config_set_device_id(pci_dev->config,
                             PCI_DEVICE_ID_APPLE_VIRTIO_POWER);
    /* Keep the legacy INTx line usable until the guest enables MSI-X. */
    pci_dev->config[PCI_INTERRUPT_PIN] = 1;
}

static void power_source_pci_init(Object *obj)
{
    PowerSourcePCI *dev = VMAPPLE_POWER_SOURCE_PCI(obj);

    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev),
                                TYPE_VMAPPLE_POWER_SOURCE_DEVICE);
}

static void power_source_pci_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioPCIClass *k = VIRTIO_PCI_CLASS(klass);
    PCIDeviceClass *pcidev_k = PCI_DEVICE_CLASS(klass);

    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    device_class_set_props(dc, power_source_pci_properties);
    k->realize = power_source_pci_realize;
    pcidev_k->class_id = PCI_CLASS_OTHERS;
    object_class_property_add(klass, "charge", "number",
                              power_source_get_charge,
                              power_source_set_charge, NULL, NULL);
    object_class_property_add_bool(klass, "connected",
                                   power_source_get_connected,
                                   power_source_set_connected);
    object_class_property_add_bool(klass, "charging",
                                   power_source_get_charging,
                                   power_source_set_charging);
}

static const VirtioPCIDeviceTypeInfo power_source_pci_info = {
    .generic_name  = TYPE_VMAPPLE_POWER_SOURCE_PCI,
    .instance_size = sizeof(PowerSourcePCI),
    .instance_init = power_source_pci_init,
    .class_init    = power_source_pci_class_init,
};

static void power_source_register_types(void)
{
    type_register_static(&power_source_device_info);
    virtio_pci_types_register(&power_source_pci_info);
}

type_init(power_source_register_types)
