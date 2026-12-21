# PCI-carrier locking and ownership (K01/K02)

The PCI core holds the PF device lock around sriov_configure and PF removal.
The order is PF device lock -> devlink instance lock -> config_lock -> RTNL.
Devlink mode callbacks already hold the instance lock and use devl port APIs.
Release the instance lock and config_lock before calling
pci_enable_sriov/pci_disable_sriov: these calls take child device locks and invoke
VF probe/remove, which take RTNL around endpoint publication/unpublication.
Never acquire a PF device lock in a child callback.

pci_iov_get_pf_drvdata supplies the PF association for the lifetime of a bound
VF. PF removal calls pci_disable_sriov, which waits for child removal before
freeing PF state. Unpublishing an endpoint precedes synchronize_net and netdev
unregistration. Endpoint namespace moves do not change the endpoint pointer.
VF netlink setters hold RTNL and never acquire config_lock. The port policy
spinlock protects admin MAC copies; no sleeping operation takes that spinlock.

No mutex is taken in ndo_start_xmit. Uplink TX is an explicit sink. VF TX enters
the representor ingress engine in switchdev; a TC miss reaches representor RX.
Representor TX reaches the corresponding VF endpoint. Legacy VF TX is dropped.

K05 TC callbacks use the native flow-block helper with locked callbacks: TC core
holds RTNL. They never take devlink/config_lock. Binding holds the ingress device
until unbind. Flow identity is that private ingress block, VF index, chain zero
and TC cookie. Output references belong to immutable RCU rules. Flow publication
and deletion take flow_lock; packet lookup takes only RCU and per-counter spinlock.
Stats polls take flow_lock then counter lock; packet execution never reverses that
order. Same-cookie replacement shares refcounted counters; this kernel's ordinary
flower replacement instead creates a new cookie, which gets a new counter lifetime.

Topology writers set QUIESCING/REMOVING before flushing *all* switch flows, and
rule publication checks state again under flow_lock. This prevents late publication
of an output reference while unregister waits on that representor. Flushing before
removing any representor avoids cross-port reference cycles. Deferred rule callbacks
release output and counter references; module exit waits via rcu_barrier.

Debugfs safe proxy protects open against removal. Each open holds the PF kref and
module owner reference. PF unbind removes debugfs before teardown; an already-open
file cannot access freed PF state. Final close frees the unregistered devlink private
allocation and its PCI reference. Stats output never dereferences removed netdevs.

PF HW_TC is the shared switch-programming gate used by the pinned operator.
Representor rule publication requires both PF and representor HW_TC enabled.
Turning the PF gate off with any active switch rule fails with EBUSY. The PF has
no external RX engine, so its own ingress flow block is explicitly rejected;
only representor ingress can acknowledge and execute TC offloads.

## K06 vDPA endpoint (vdpa.c)

The opt-in vDPA endpoint is owned by the VF PCI driver. VF probe registers the
per-VF management device on the real PCI function and auto-creates one child;
VF remove unregisters both. Probe failures roll back the netdev registration,
so a requested-but-unavailable endpoint fails the probe as a unit.

The vDPA core serializes netlink dev_add/dev_del under its own vdpa_dev_lock
(the _vdpa_register/_vdpa_unregister variants). VF probe and remove run outside
that lock and use the lock-taking vdpa_register_device/vdpa_unregister_device
variants. The management ops never acquire the PF device lock, devlink,
config_lock or RTNL: RTNL is held by VF probe before the core lock is taken,
so the reverse order would deadlock.

port->vdpa_dev is published with rcu_assign_pointer under port->vdpa_lock and
retired with rcu_replace_pointer under the same lock. Packet paths read it
under RCU; teardown runs synchronize_rcu before quiescing the ring worker, so
an in-flight msnic_vdpa_rx() completes its queueing before the purge. The
per-device mutex guards virtqueue and status state; the worker is the only
vringh consumer. Ring TX enters msnic_vf_ingress (the shared netdev policy)
under RCU from process context; switch traffic reaches the ring through the
bounded rx_queue, so msnic_vdpa_rx() never sleeps in packet context.

A vDPA port is the single active data endpoint: while vdpa_dev is published,
representor and TC redirects queue to the ring and never fall back to the
direct VF netdev. The netdev stays alive as the management surface and the
source of truth for admin MAC and MTU, which the virtio config readback
serves live. vhost_vdpa removal waits for an open char device, so consumers
must stop and close /dev/vhost-vdpa-* before the VF unbinds or the module is
removed; teardown never frees state on a timeout and relies on that contract.
