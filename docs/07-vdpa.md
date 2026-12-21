# PCI VF-backed vhost-vDPA endpoint

The mock driver can expose an opt-in, PCI VF-backed vhost-vDPA device per VF.
This exists so that OVS-CNI's vDPA attachment path and the stock SR-IOV device
plugin can be exercised on the emulated QEMU igb PF without real hardware. The
packaged components (OVS-CNI, Multus, the SR-IOV network device plugin, the
kernel `vdpa`/`vhost_vdpa` core) run unmodified.

## Opt-in and lifecycle

`vdpa_vfs` lists the mock VF indices that get an endpoint, for example:

```
insmod mock_smartnic.ko target_pf=0000:29:00.0 allow_igb_emulation=1 vdpa_vfs=0,3
```

Loading without `vdpa_vfs` (or with an empty value) preserves the previous
behavior exactly; an invalid list fails module load. When a listed VF binds to
`mock_smartnic_vf`:

1. The direct VF netdev is published first, exactly as before.
2. A `vdpa_mgmt_dev` is registered on the real PCI VF (`mdev.device`), so the
   management device appears as `pci/<VF BDF>` and its class is network.
3. One network-class vDPA child is created automatically and named after the
   VF BDF, matching the identity OVS-CNI and the device plugin expect.

VF unbind (or `vdpa dev del`) destroys the child and unregisters the management
device. If a requested endpoint cannot be provided, the VF probe fails as a
unit instead of silently continuing. Consumers must close `/dev/vhost-vdpa-*`
before the VF unbinds: `vhost_vdpa` removal waits for the open file.

## Device model

The child mirrors `vdpa_sim` of the running kernel: a software split-ring pair
processed by a per-device kthread worker through `vringh` and the vhost IOTLB
(`VIRTIO_F_ACCESS_PLATFORM` + `use_va`, memory registered by the consumer via
the vhost-vdpa ioctls, `bind_mm` honored for VA translation). It advertises
only what the fixture needs: `VERSION_1`, `MAC`, `STATUS`, `MTU`, indirect
descriptors and event idx, two virtqueues, one queue pair, no control queue
and no mergeable RX buffers. Features this kernel cannot serve (for example
`VDPA_CMD_DEV_ATTR_SET` for MAC changes) are simply not advertised; the admin
MAC and the direct VF netdev MTU are the single source of truth and the
virtio config readback serves them live, which is what OVS-CNI's CHECK
validates.

## Switch integration

- Ring TX follows the ordinary VF ingress policy: switchdev mode, link state,
  spoof check, TC flower rules on the representor, and the representor RX
  slowpath on a miss. A ring frame is therefore indistinguishable from a
  netdev VF frame to every existing consumer.
- Representor TX and TC redirects to a VF select the single active data
  endpoint: the ring when `vdpa_dev` is published, otherwise the direct VF
  netdev. A selected ring never falls back to the netdev; an inactive ring
  drops. Delivery into the ring is a bounded queue drained by the worker, so
  packet contexts never sleep.
- Counters distinguish queueing from completed ring delivery: `rx_*` count
  switch-to-queue enqueues, `ring_rx_*` completed descriptor delivery.

## What this is not

- Not a hardware vDPA: the virtqueues are software, there is no real DMA, no
  interrupts (kicks are callbacks) and no migration state.
- Not a Mellanox vDPA for the SR-IOV Network Operator: the operator's
  Mellanox-only vDPA admission stays untouched, and standalone OVS-CNI CI owns
  this fixture's devices without operator policies.
