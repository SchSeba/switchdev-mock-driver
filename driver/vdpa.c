// SPDX-License-Identifier: GPL-2.0-only
/*
 * PCI VF-backed vhost-vDPA endpoint for the mock smartnic switch.
 *
 * One opt-in vDPA management device lives on the real PCI VF that the mock
 * VF driver binds. A single network-class child named after the VF BDF is
 * created automatically while the VF is bound, so OVS-CNI and the stock
 * SR-IOV device plugin discover it through the ordinary vdpa netlink paths.
 * The child exposes a software split-ring pair (vringh + vhost IOTLB, the
 * same model as vdpa_sim) and plugs into the existing mock e-switch:
 * ring TX enters the ordinary VF ingress policy, and representor/TC traffic
 * destined to this VF is queued to the RX ring. The direct VF netdev stays
 * alive as the management surface and the single source of truth for admin
 * MAC and MTU, which the virtio config readback reflects live.
 */
#include <linux/dma-map-ops.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/if_vlan.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/vdpa.h>
#include <linux/vhost_iotlb.h>
#include <linux/vringh.h>
#include <uapi/linux/vdpa.h>
#include <uapi/linux/vhost_types.h>
#include <uapi/linux/virtio_config.h>
#include <uapi/linux/virtio_net.h>

#include "mock_smartnic.h"

#define MSNIC_VDPA_VQS		2
#define MSNIC_VDPA_RXQ		0
#define MSNIC_VDPA_TXQ		1
#define MSNIC_VDPA_QUEUE_MAX	256
/* Bounded backlog for switch -> ring delivery; consumers must drain or drop. */
#define MSNIC_VDPA_RX_BACKLOG	512
/* Bound one worker run so kicks stay responsive and teardown cannot starve. */
#define MSNIC_VDPA_BUDGET	64

#define MSNIC_VDPA_FEATURES ((1ULL << VIRTIO_F_ANY_LAYOUT) | \
			     (1ULL << VIRTIO_F_VERSION_1) | \
			     (1ULL << VIRTIO_F_ACCESS_PLATFORM) | \
			     (1ULL << VIRTIO_RING_F_INDIRECT_DESC) | \
			     (1ULL << VIRTIO_RING_F_EVENT_IDX) | \
			     (1ULL << VIRTIO_NET_F_MAC) | \
			     (1ULL << VIRTIO_NET_F_STATUS) | \
			     (1ULL << VIRTIO_NET_F_MTU))

static const bool use_va = true;

struct msnic_vdpa_vq {
	struct vringh vring;
	struct vringh_kiov in_iov;  /* writable: RX delivery to the driver */
	struct vringh_kiov out_iov; /* readable: TX frames from the driver */
	u64 desc_addr, driver_addr, device_addr;
	u32 num;
	bool ready;
	irqreturn_t (*cb)(void *data);
	void *cb_private;
	u16 head;
};

/* One vDPA net device per mock VF port. */
struct msnic_vdpa {
	struct vdpa_device vdpa;
	struct msnic_pf *pf;
	struct msnic_port *port;
	int vf;
	struct pci_dev *pdev;
	struct net_device *endpoint; /* direct VF netdev, held for our lifetime */
	struct msnic_vdpa_vq vqs[MSNIC_VDPA_VQS];
	struct kthread_worker *worker;
	struct kthread_work work;
	struct mm_struct *mm_bound;
	struct mutex mutex; /* virtqueue + status state */
	spinlock_t iommu_lock;
	struct vhost_iotlb iotlb;
	bool iotlb_pt;
	struct virtio_net_config config;
	struct sk_buff_head rx_queue;
	u64 features;
	u8 status;
	u32 generation;
	bool running, pending_kick;
	/* rx_* count switch->ring queueing; ring_rx_* completed ring delivery. */
	atomic64_t rx_packets, rx_bytes, rx_drops, rx_no_desc;
	atomic64_t ring_rx_packets, ring_rx_bytes;
	atomic64_t tx_packets, tx_bytes, tx_drops, tx_errors;
};

struct msnic_vdpa_mm_work {
	struct kthread_work work;
	struct msnic_vdpa *mv;
	struct mm_struct *mm;
};

static struct msnic_vdpa *vdpa_to_mv(struct vdpa_device *vdpa)
{
	return container_of(vdpa, struct msnic_vdpa, vdpa);
}

static bool mv_is_little_endian(struct msnic_vdpa *mv)
{
	return virtio_legacy_is_little_endian() ||
		(mv->features & (1ULL << VIRTIO_F_VERSION_1));
}

#define mv16_to_cpu(mv, v) __virtio16_to_cpu(mv_is_little_endian(mv), v)
#define cpu_to_mv16(mv, v) __cpu_to_virtio16(mv_is_little_endian(mv), v)

static size_t mv_hdr_len(struct msnic_vdpa *mv)
{
	return mv->features & (1ULL << VIRTIO_F_VERSION_1) ?
		sizeof(struct virtio_net_hdr_v1) : sizeof(struct virtio_net_hdr);
}

/* ------------------------------------------------------------------ */
/* Worker: vring processing. Runs in a kthread that may use the bound mm. */

static void mv_vq_notify(struct vringh *vring)
{
	struct msnic_vdpa_vq *vq = container_of(vring, struct msnic_vdpa_vq, vring);

	if (vq->cb)
		vq->cb(vq->cb_private);
}
static void mv_complete(struct msnic_vdpa_vq *vq, u32 len)
{
	smp_wmb();
	vringh_complete_iotlb(&vq->vring, vq->head, len);
	smp_wmb();
	local_bh_disable();
	if (vringh_need_notify_iotlb(&vq->vring) > 0)
		vringh_notify(&vq->vring);
	local_bh_enable();
}

/* TX direction: driver-written descriptors enter the ordinary VF ingress path. */
static void mv_process_tx(struct msnic_vdpa *mv)
{
	struct msnic_vdpa_vq *txq = &mv->vqs[MSNIC_VDPA_TXQ];
	unsigned int budget = MSNIC_VDPA_BUDGET;
	/* One byte of slack lets an oversized frame be detected and dropped. */
	unsigned int max_frame = mv->endpoint ?
		mv->endpoint->mtu + ETH_HLEN + 2 * VLAN_HLEN :
		ETH_DATA_LEN + ETH_HLEN + 2 * VLAN_HLEN;
	size_t room = max_frame + 1;

	while (budget--) {
		struct sk_buff *skb;
		ssize_t read;
		u8 hdr[sizeof(struct virtio_net_hdr_v1)];

		if (vringh_getdesc_iotlb(&txq->vring, &txq->out_iov, NULL,
					 &txq->head, GFP_KERNEL) <= 0)
			break;
		read = vringh_iov_pull_iotlb(&txq->vring, &txq->out_iov,
					     hdr, mv_hdr_len(mv));
		if (read < 0) {
			atomic64_inc(&mv->tx_errors);
			vringh_abandon_iotlb(&txq->vring, 1);
			continue;
		}
		skb = alloc_skb(room, GFP_KERNEL);
		if (!skb) {
			atomic64_inc(&mv->tx_errors);
			vringh_abandon_iotlb(&txq->vring, 1);
			continue;
		}
		read = vringh_iov_pull_iotlb(&txq->vring, &txq->out_iov,
					     skb_put(skb, room), room);
		vringh_kiov_cleanup(&txq->out_iov);
		if (read < ETH_HLEN || (size_t)read > max_frame) {
			/* Truncated header or a frame the port MTU cannot carry. */
			atomic64_inc(&mv->tx_drops);
			dev_kfree_skb_any(skb);
			vringh_abandon_iotlb(&txq->vring, 1);
			continue;
		}
		skb_trim(skb, read);
		skb_reset_mac_header(skb);
		skb->dev = mv->endpoint;
		atomic64_inc(&mv->tx_packets);
		atomic64_add(skb->len, &mv->tx_bytes);
		msnic_vdpa_ingress(mv, skb);
		mv_complete(txq, 0);
	}
	if (!budget)
		kthread_queue_work(mv->worker, &mv->work);
}

/* RX direction: queued switch traffic is pushed into available RX descriptors. */
static void mv_process_rx(struct msnic_vdpa *mv)
{
	struct msnic_vdpa_vq *rxq = &mv->vqs[MSNIC_VDPA_RXQ];
	unsigned int budget = MSNIC_VDPA_BUDGET;

	while (budget--) {
		struct sk_buff *skb = skb_dequeue(&mv->rx_queue);
		struct virtio_net_hdr_v1 hdr = {};
		size_t hdr_len = mv_hdr_len(mv);
		ssize_t wrote;
		u32 len;

		if (!skb)
			break;
		if (skb_linearize(skb)) {
			atomic64_inc(&mv->rx_drops);
			dev_kfree_skb_any(skb);
			continue;
		}
		len = skb->len;
		if (vringh_getdesc_iotlb(&rxq->vring, NULL, &rxq->in_iov,
					 &rxq->head, GFP_KERNEL) <= 0) {
			atomic64_inc(&mv->rx_no_desc);
			dev_kfree_skb_any(skb);
			continue;
		}
		wrote = vringh_iov_push_iotlb(&rxq->vring, &rxq->in_iov,
					      &hdr, hdr_len);
		if (wrote > 0)
			wrote = vringh_iov_push_iotlb(&rxq->vring, &rxq->in_iov,
						      skb->data, len);
		vringh_kiov_cleanup(&rxq->in_iov);
		if (wrote != len) {
			atomic64_inc(&mv->rx_drops);
			vringh_abandon_iotlb(&rxq->vring, 1);
			dev_kfree_skb_any(skb);
			continue;
		}
		atomic64_inc(&mv->ring_rx_packets);
		atomic64_add(len, &mv->ring_rx_bytes);
		dev_kfree_skb_any(skb);
		mv_complete(rxq, hdr_len + len);
	}
	if (!budget || !skb_queue_empty(&mv->rx_queue))
		kthread_queue_work(mv->worker, &mv->work);
}

static void mv_work(struct kthread_work *work)
{
	struct msnic_vdpa *mv = container_of(work, struct msnic_vdpa, work);
	struct mm_struct *mm = mv->mm_bound;

	if (use_va && mm) {
		if (!mmget_not_zero(mm))
			return;
		kthread_use_mm(mm);
	}
	mutex_lock(&mv->mutex);
	if (mv->running && (mv->status & VIRTIO_CONFIG_S_DRIVER_OK)) {
		if (mv->vqs[MSNIC_VDPA_TXQ].ready)
			mv_process_tx(mv);
		if (mv->vqs[MSNIC_VDPA_RXQ].ready)
			mv_process_rx(mv);
	}
	mutex_unlock(&mv->mutex);
	if (use_va && mm) {
		kthread_unuse_mm(mm);
		mmput(mm);
	}
}

/* ------------------------------------------------------------------ */
/* Switch integration. Atomic enqueue from representor/TC contexts. */

bool msnic_vdpa_rx(struct msnic_vdpa *mv, struct sk_buff *skb)
{
	unsigned int bytes = skb->len;

	if (!READ_ONCE(mv->running) ||
	    !(READ_ONCE(mv->status) & VIRTIO_CONFIG_S_DRIVER_OK) ||
	    !READ_ONCE(mv->vqs[MSNIC_VDPA_RXQ].ready) ||
	    skb_queue_len(&mv->rx_queue) >= MSNIC_VDPA_RX_BACKLOG) {
		atomic64_inc(&mv->rx_drops);
		dev_kfree_skb_any(skb);
		return false;
	}
	skb_queue_tail(&mv->rx_queue, skb);
	atomic64_inc(&mv->rx_packets);
	atomic64_add(bytes, &mv->rx_bytes);
	kthread_queue_work(mv->worker, &mv->work);
	return true;
}

/* Ring TX enters the ordinary VF ingress policy (spoof, TC, representor RX). */
void msnic_vdpa_ingress(struct msnic_vdpa *mv, struct sk_buff *skb)
{
	rcu_read_lock();
	if (READ_ONCE(mv->pf->state) != MSNIC_READY ||
	    !msnic_vf_ingress(skb, mv->pf, mv->vf, &mv->tx_drops))
		dev_kfree_skb_any(skb);
	rcu_read_unlock();
}

/* ------------------------------------------------------------------ */
/* vdpa_config_ops: modelled on vdpa_sim of this kernel. */

static void mv_queue_ready(struct msnic_vdpa *mv, unsigned int idx)
{
	struct msnic_vdpa_vq *vq = &mv->vqs[idx];
	struct vring_desc *desc = (struct vring_desc *)(uintptr_t)vq->desc_addr;
	struct vring_avail *avail = (struct vring_avail *)(uintptr_t)vq->driver_addr;
	struct vring_used *used = (struct vring_used *)(uintptr_t)vq->device_addr;
	u16 last_avail_idx = vq->vring.last_avail_idx;

	if (use_va && mv->mm_bound)
		vringh_init_iotlb_va(&vq->vring, mv->features, vq->num, true,
				     desc, avail, used);
	else
		vringh_init_iotlb(&vq->vring, mv->features, vq->num, true,
				  desc, avail, used);
	vq->vring.last_avail_idx = last_avail_idx;
	vq->vring.last_used_idx = last_avail_idx;
	vq->vring.notify = mv_vq_notify;
}

static void mv_vq_reset(struct msnic_vdpa *mv, struct msnic_vdpa_vq *vq)
{
	vq->ready = false;
	vq->desc_addr = 0;
	vq->driver_addr = 0;
	vq->device_addr = 0;
	vq->cb = NULL;
	vq->cb_private = NULL;
	vringh_init_iotlb(&vq->vring, MSNIC_VDPA_FEATURES, MSNIC_VDPA_QUEUE_MAX,
			  false, NULL, NULL, NULL);
	vq->vring.notify = NULL;
}

static void mv_do_reset(struct msnic_vdpa *mv, u32 flags)
{
	int i;

	spin_lock(&mv->iommu_lock);
	for (i = 0; i < MSNIC_VDPA_VQS; i++) {
		mv_vq_reset(mv, &mv->vqs[i]);
		vringh_set_iotlb(&mv->vqs[i].vring, &mv->iotlb, &mv->iommu_lock);
	}
	if (flags & VDPA_RESET_F_CLEAN_MAP) {
		vhost_iotlb_reset(&mv->iotlb);
		vhost_iotlb_add_range(&mv->iotlb, 0, ULONG_MAX, 0, VHOST_MAP_RW);
		mv->iotlb_pt = true;
	}
	mv->running = true;
	spin_unlock(&mv->iommu_lock);
	mv->features = 0;
	mv->status = 0;
	++mv->generation;
}

static int mv_set_vq_address(struct vdpa_device *vdpa, u16 idx,
			     u64 desc_area, u64 driver_area, u64 device_area)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);
	struct msnic_vdpa_vq *vq = &mv->vqs[idx];

	vq->desc_addr = desc_area;
	vq->driver_addr = driver_area;
	vq->device_addr = device_area;
	return 0;
}

static void mv_set_vq_num(struct vdpa_device *vdpa, u16 idx, u32 num)
{
	vdpa_to_mv(vdpa)->vqs[idx].num = num;
}

static void mv_kick_vq(struct vdpa_device *vdpa, u16 idx)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	if (!READ_ONCE(mv->running) && (mv->status & VIRTIO_CONFIG_S_DRIVER_OK)) {
		mv->pending_kick = true;
		return;
	}
	if (mv->vqs[idx].ready)
		kthread_queue_work(mv->worker, &mv->work);
}

static void mv_set_vq_cb(struct vdpa_device *vdpa, u16 idx,
			 struct vdpa_callback *cb)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	mv->vqs[idx].cb = cb->callback;
	mv->vqs[idx].cb_private = cb->private;
}

static void mv_set_vq_ready(struct vdpa_device *vdpa, u16 idx, bool ready)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);
	struct msnic_vdpa_vq *vq = &mv->vqs[idx];
	bool old_ready;

	mutex_lock(&mv->mutex);
	old_ready = vq->ready;
	vq->ready = ready;
	if (vq->ready && !old_ready)
		mv_queue_ready(mv, idx);
	mutex_unlock(&mv->mutex);
}

static bool mv_get_vq_ready(struct vdpa_device *vdpa, u16 idx)
{
	return vdpa_to_mv(vdpa)->vqs[idx].ready;
}

static int mv_set_vq_state(struct vdpa_device *vdpa, u16 idx,
			   const struct vdpa_vq_state *state)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	mutex_lock(&mv->mutex);
	mv->vqs[idx].vring.last_avail_idx = state->split.avail_index;
	mutex_unlock(&mv->mutex);
	return 0;
}

static int mv_get_vq_state(struct vdpa_device *vdpa, u16 idx,
			   struct vdpa_vq_state *state)
{
	state->split.avail_index =
		vdpa_to_mv(vdpa)->vqs[idx].vring.last_avail_idx;
	return 0;
}

static u32 mv_get_vq_align(struct vdpa_device *vdpa)
{
	return PAGE_SIZE;
}

static u32 mv_get_vq_group(struct vdpa_device *vdpa, u16 idx)
{
	return 0;
}

static u64 mv_get_device_features(struct vdpa_device *vdpa)
{
	return MSNIC_VDPA_FEATURES;
}

static u64 mv_get_backend_features(const struct vdpa_device *vdpa)
{
	return BIT_ULL(VHOST_BACKEND_F_ENABLE_AFTER_DRIVER_OK);
}

static int mv_set_driver_features(struct vdpa_device *vdpa, u64 features)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	/* The consumer registers its memory through the vhost IOTLB. */
	if (!(features & (1ULL << VIRTIO_F_ACCESS_PLATFORM)))
		return -EINVAL;
	mv->features = features & MSNIC_VDPA_FEATURES;
	return 0;
}

static u64 mv_get_driver_features(struct vdpa_device *vdpa)
{
	return vdpa_to_mv(vdpa)->features;
}

static void mv_set_config_cb(struct vdpa_device *vdpa, struct vdpa_callback *cb)
{
	/* Config changes are small and polled; no config interrupt is raised. */
}

static u16 mv_get_vq_num_max(struct vdpa_device *vdpa)
{
	return MSNIC_VDPA_QUEUE_MAX;
}

static u32 mv_get_device_id(struct vdpa_device *vdpa)
{
	return VIRTIO_ID_NET;
}

static u32 mv_get_vendor_id(struct vdpa_device *vdpa)
{
	return 0;
}

static u8 mv_get_status(struct vdpa_device *vdpa)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);
	u8 status;

	mutex_lock(&mv->mutex);
	status = mv->status;
	mutex_unlock(&mv->mutex);
	return status;
}

static void mv_set_status(struct vdpa_device *vdpa, u8 status)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	mutex_lock(&mv->mutex);
	mv->status = status;
	mutex_unlock(&mv->mutex);
}

static int mv_compat_reset(struct vdpa_device *vdpa, u32 flags)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	mutex_lock(&mv->mutex);
	mv->status = 0;
	mv_do_reset(mv, flags);
	mutex_unlock(&mv->mutex);
	return 0;
}

static int mv_reset(struct vdpa_device *vdpa)
{
	return mv_compat_reset(vdpa, 0);
}

static int mv_suspend(struct vdpa_device *vdpa)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	mutex_lock(&mv->mutex);
	mv->running = false;
	mutex_unlock(&mv->mutex);
	return 0;
}

static int mv_resume(struct vdpa_device *vdpa)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	mutex_lock(&mv->mutex);
	mv->running = true;
	if (mv->pending_kick) {
		mv->pending_kick = false;
		kthread_queue_work(mv->worker, &mv->work);
	}
	mutex_unlock(&mv->mutex);
	return 0;
}

static size_t mv_get_config_size(struct vdpa_device *vdpa)
{
	return sizeof(struct virtio_net_config);
}

static void mv_fill_config(struct msnic_vdpa *mv, struct virtio_net_config *c)
{
	struct net_device *endpoint = mv->endpoint;

	spin_lock_bh(&mv->port->policy_lock);
	ether_addr_copy(c->mac, mv->port->mac);
	spin_unlock_bh(&mv->port->policy_lock);
	c->status = cpu_to_mv16(mv, VIRTIO_NET_S_LINK_UP);
	c->max_virtqueue_pairs = cpu_to_mv16(mv, 1);
	c->mtu = cpu_to_mv16(mv, endpoint ? READ_ONCE(endpoint->mtu) : ETH_DATA_LEN);
	c->speed = 0;
	c->duplex = 0;
	c->rss_max_key_size = 0;
	c->rss_max_indirection_table_length = 0;
	c->supported_hash_types = 0;
}

static void mv_get_config(struct vdpa_device *vdpa, unsigned int offset,
			  void *buf, unsigned int len)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);
	struct virtio_net_config cfg = {};

	if (offset + len > sizeof(cfg))
		return;
	mv_fill_config(mv, &cfg);
	memcpy(buf, (u8 *)&cfg + offset, len);
}

static void mv_set_config(struct vdpa_device *vdpa, unsigned int offset,
			  const void *buf, unsigned int len)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	if (offset + len > sizeof(mv->config))
		return;
	/* The driver never writes this config; keep only the shadow copy. */
	memcpy((u8 *)&mv->config + offset, buf, len);
}

static u32 mv_get_generation(struct vdpa_device *vdpa)
{
	return vdpa_to_mv(vdpa)->generation;
}

static struct vdpa_iova_range mv_get_iova_range(struct vdpa_device *vdpa)
{
	struct vdpa_iova_range range = {
		.first = 0ULL,
		.last = ULLONG_MAX,
	};

	return range;
}

static int mv_set_group_asid(struct vdpa_device *vdpa, unsigned int group,
			     unsigned int asid)
{
	if (group || asid)
		return -EINVAL;
	return 0;
}

static int mv_dma_map(struct vdpa_device *vdpa, unsigned int asid,
		      u64 iova, u64 size, u64 pa, u32 perm, void *opaque)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);
	int ret;

	if (asid)
		return -EINVAL;
	spin_lock(&mv->iommu_lock);
	if (mv->iotlb_pt) {
		vhost_iotlb_reset(&mv->iotlb);
		mv->iotlb_pt = false;
	}
	ret = vhost_iotlb_add_range_ctx(&mv->iotlb, iova, iova + size - 1,
					pa, perm, opaque);
	spin_unlock(&mv->iommu_lock);
	return ret;
}

static int mv_dma_unmap(struct vdpa_device *vdpa, unsigned int asid,
			u64 iova, u64 size)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	if (asid)
		return -EINVAL;
	spin_lock(&mv->iommu_lock);
	vhost_iotlb_del_range(&mv->iotlb, iova, iova + size - 1);
	spin_unlock(&mv->iommu_lock);
	return 0;
}

static int mv_reset_map(struct vdpa_device *vdpa, unsigned int asid)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);

	if (asid)
		return -EINVAL;
	spin_lock(&mv->iommu_lock);
	if (!mv->iotlb_pt) {
		vhost_iotlb_reset(&mv->iotlb);
		vhost_iotlb_add_range(&mv->iotlb, 0, ULONG_MAX, 0, VHOST_MAP_RW);
		mv->iotlb_pt = true;
	}
	spin_unlock(&mv->iommu_lock);
	return 0;
}

static void mv_mm_work(struct kthread_work *work)
{
	struct msnic_vdpa_mm_work *mm_work =
		container_of(work, struct msnic_vdpa_mm_work, work);

	mm_work->mv->mm_bound = mm_work->mm;
}

static void mv_change_mm_sync(struct msnic_vdpa *mv, struct mm_struct *mm)
{
	struct msnic_vdpa_mm_work mm_work = {
		.mv = mv,
		.mm = mm,
	};

	kthread_init_work(&mm_work.work, mv_mm_work);
	kthread_queue_work(mv->worker, &mm_work.work);
	kthread_flush_work(&mm_work.work);
}

static int mv_bind_mm(struct vdpa_device *vdpa, struct mm_struct *mm)
{
	mv_change_mm_sync(vdpa_to_mv(vdpa), mm);
	return 0;
}

static void mv_unbind_mm(struct vdpa_device *vdpa)
{
	mv_change_mm_sync(vdpa_to_mv(vdpa), NULL);
}

static void mv_free(struct vdpa_device *vdpa)
{
	struct msnic_vdpa *mv = vdpa_to_mv(vdpa);
	int i;

	kthread_cancel_work_sync(&mv->work);
	kthread_destroy_worker(mv->worker);
	for (i = 0; i < MSNIC_VDPA_VQS; i++) {
		vringh_kiov_cleanup(&mv->vqs[i].in_iov);
		vringh_kiov_cleanup(&mv->vqs[i].out_iov);
	}
	skb_queue_purge(&mv->rx_queue);
	vhost_iotlb_reset(&mv->iotlb);
	if (mv->endpoint)
		dev_put(mv->endpoint);
	kfree(mv);
}

static const struct vdpa_config_ops msnic_vdpa_ops = {
	.set_vq_address		= mv_set_vq_address,
	.set_vq_num		= mv_set_vq_num,
	.kick_vq		= mv_kick_vq,
	.set_vq_cb		= mv_set_vq_cb,
	.set_vq_ready		= mv_set_vq_ready,
	.get_vq_ready		= mv_get_vq_ready,
	.set_vq_state		= mv_set_vq_state,
	.get_vq_state		= mv_get_vq_state,
	.get_vq_align		= mv_get_vq_align,
	.get_vq_group		= mv_get_vq_group,
	.get_device_features	= mv_get_device_features,
	.get_backend_features	= mv_get_backend_features,
	.set_driver_features	= mv_set_driver_features,
	.get_driver_features	= mv_get_driver_features,
	.set_config_cb		= mv_set_config_cb,
	.get_vq_num_max		= mv_get_vq_num_max,
	.get_device_id		= mv_get_device_id,
	.get_vendor_id		= mv_get_vendor_id,
	.get_status		= mv_get_status,
	.set_status		= mv_set_status,
	.reset			= mv_reset,
	.compat_reset		= mv_compat_reset,
	.suspend		= mv_suspend,
	.resume			= mv_resume,
	.get_config_size	= mv_get_config_size,
	.get_config		= mv_get_config,
	.set_config		= mv_set_config,
	.get_generation		= mv_get_generation,
	.get_iova_range		= mv_get_iova_range,
	.set_group_asid		= mv_set_group_asid,
	.dma_map		= mv_dma_map,
	.dma_unmap		= mv_dma_unmap,
	.reset_map		= mv_reset_map,
	.bind_mm		= mv_bind_mm,
	.unbind_mm		= mv_unbind_mm,
	.free			= mv_free,
};

/* ------------------------------------------------------------------ */
/* Management device: exactly one child per VF, named after the VF BDF. */

static struct virtio_device_id msnic_vdpa_ids[] = {
	{ VIRTIO_ID_NET, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static int msnic_vdpa_create(struct msnic_pf *pf, struct pci_dev *vf_pdev,
			     int vf, const char *name, bool lock_held);
static void msnic_vdpa_destroy(struct msnic_pf *pf, int vf, bool lock_held);

static int mv_dev_add(struct vdpa_mgmt_dev *mdev, const char *name,
		      const struct vdpa_dev_set_config *config)
{
	struct msnic_port *port = container_of(mdev, struct msnic_port, vdpa_mgmt);

	/* One child per VF; the auto-created child already occupies the port. */
	return msnic_vdpa_create(port->vdpa_pf, port->vdpa_pdev, port->vdpa_index,
				 name, true);
}

static void mv_dev_del(struct vdpa_mgmt_dev *mdev, struct vdpa_device *dev)
{
	struct msnic_port *port = container_of(mdev, struct msnic_port, vdpa_mgmt);
	struct msnic_vdpa *mv = vdpa_to_mv(dev);

	if (mv->vf != port->vdpa_index || mv->pf != port->vdpa_pf)
		return;
	msnic_vdpa_destroy(port->vdpa_pf, port->vdpa_index, true);
}

static const struct vdpa_mgmtdev_ops msnic_vdpa_mgmt_ops = {
	.dev_add = mv_dev_add,
	.dev_del = mv_dev_del,
};

static int msnic_vdpa_create(struct msnic_pf *pf, struct pci_dev *vf_pdev, int vf,
		      const char *name, bool lock_held)
{
	struct msnic_port *port = &pf->ports[vf];
	struct msnic_vdpa *mv;
	struct vdpa_device *vdpa;
	struct device *dev;
	int err;

	if (vf < 0 || vf >= MSNIC_MAX_VFS)
		return -EINVAL;

	vdpa = __vdpa_alloc_device(NULL, &msnic_vdpa_ops, 1, 1, sizeof(*mv),
				   name, use_va);
	if (IS_ERR(vdpa))
		return PTR_ERR(vdpa);

	mv = vdpa_to_mv(vdpa);
	mv->pf = pf;
	mv->port = port;
	mv->vf = vf;
	mv->pdev = vf_pdev;
	mutex_init(&mv->mutex);
	spin_lock_init(&mv->iommu_lock);
	skb_queue_head_init(&mv->rx_queue);
	kthread_init_work(&mv->work, mv_work);
	mv->worker = kthread_create_worker(0, "msnic-vdpa-%d", vf);
	if (IS_ERR(mv->worker)) {
		err = PTR_ERR(mv->worker);
		goto err_put;
	}
	dev = &mv->vdpa.dev;
	dev->dma_mask = &dev->coherent_dma_mask;
	if (dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64))) {
		err = -EIO;
		goto err_worker;
	}
	mv->vdpa.dma_dev = dev;
	vhost_iotlb_init(&mv->iotlb, 2048, 0);
	vhost_iotlb_add_range(&mv->iotlb, 0, ULONG_MAX, 0, VHOST_MAP_RW);
	mv->iotlb_pt = true;
	mv->running = true;
	/* Hold the direct VF netdev: it is the management surface and MTU source. */
	mv->endpoint = rcu_access_pointer(port->endpoint);
	if (mv->endpoint)
		dev_hold(mv->endpoint);

	mv->vdpa.mdev = &port->vdpa_mgmt;
	if (lock_held)
		err = _vdpa_register_device(&mv->vdpa, MSNIC_VDPA_VQS);
	else
		err = vdpa_register_device(&mv->vdpa, MSNIC_VDPA_VQS);
	if (err)
		goto err_register;

	spin_lock(&port->vdpa_lock);
	if (rcu_access_pointer(port->vdpa_dev)) {
		spin_unlock(&port->vdpa_lock);
		err = -EBUSY;
		goto err_publish;
	}
	rcu_assign_pointer(port->vdpa_dev, mv);
	spin_unlock(&port->vdpa_lock);
	dev_info(&vf_pdev->dev, "vDPA endpoint %s registered on mock VF %d\n",
		 name, vf);
	return 0;

err_publish:
	if (lock_held)
		_vdpa_unregister_device(&mv->vdpa);
	else
		vdpa_unregister_device(&mv->vdpa);
err_register:
	vhost_iotlb_reset(&mv->iotlb);
	if (mv->endpoint)
		dev_put(mv->endpoint);
err_worker:
	kthread_destroy_worker(mv->worker);
err_put:
	put_device(dev);
	return err;
}

static void msnic_vdpa_destroy(struct msnic_pf *pf, int vf, bool lock_held)
{
	struct msnic_port *port = &pf->ports[vf];
	struct msnic_vdpa *mv;

	spin_lock(&port->vdpa_lock);
	mv = rcu_replace_pointer(port->vdpa_dev, NULL, true);
	spin_unlock(&port->vdpa_lock);
	if (!mv)
		return;
	/* Retire from packet paths before quiescing the ring and the worker. */
	synchronize_rcu();
	mutex_lock(&mv->mutex);
	mv->running = false;
	mutex_unlock(&mv->mutex);
	kthread_cancel_work_sync(&mv->work);
	skb_queue_purge(&mv->rx_queue);
	if (lock_held)
		_vdpa_unregister_device(&mv->vdpa);
	else
		vdpa_unregister_device(&mv->vdpa);
	/* .free runs from the device release path and frees mv. */
}

int msnic_vdpa_attach(struct msnic_pf *pf, struct pci_dev *vf_pdev, int vf)
{
	struct msnic_port *port = &pf->ports[vf];
	int err;

	port->vdpa_pf = pf;
	port->vdpa_pdev = vf_pdev;
	port->vdpa_index = vf;
	memset(&port->vdpa_mgmt, 0, sizeof(port->vdpa_mgmt));
	port->vdpa_mgmt.device = &vf_pdev->dev;
	port->vdpa_mgmt.id_table = msnic_vdpa_ids;
	port->vdpa_mgmt.ops = &msnic_vdpa_mgmt_ops;
	/* This kernel has no VDPA_CMD_DEV_ATTR_SET, and dev_add runs under the
	 * vdpa core lock where RTNL must not be taken, so creation-time MAC/MTU
	 * attributes are not accepted. The port state is the config source.
	 */
	port->vdpa_mgmt.config_attr_mask = 0;
	port->vdpa_mgmt.supported_features = MSNIC_VDPA_FEATURES;
	port->vdpa_mgmt.max_supported_vqs = MSNIC_VDPA_VQS;
	spin_lock_init(&port->vdpa_lock);

	err = vdpa_mgmtdev_register(&port->vdpa_mgmt);
	if (err)
		return err;
	err = msnic_vdpa_create(pf, vf_pdev, vf, pci_name(vf_pdev), false);
	if (err) {
		vdpa_mgmtdev_unregister(&port->vdpa_mgmt);
		return err;
	}
	return 0;
}

void msnic_vdpa_detach(struct msnic_pf *pf, int vf)
{
	struct msnic_port *port = &pf->ports[vf];

	/* The unregister path deletes any remaining child through dev_del. */
	vdpa_mgmtdev_unregister(&port->vdpa_mgmt);
	msnic_vdpa_destroy(pf, vf, false);
}

/* ------------------------------------------------------------------ */
/* Explicit opt-in: vdpa_vfs="0,3" lists VF indices that get an endpoint. */

static unsigned long vdpa_vf_mask;

bool msnic_vdpa_enabled_for(int vf)
{
	return vf >= 0 && vf < MSNIC_MAX_VFS && test_bit(vf, &vdpa_vf_mask);
}

int msnic_vdpa_init(void)
{
	char *p, *token;

	if (!vdpa_vfs || !*vdpa_vfs)
		return 0;
	p = kstrdup(vdpa_vfs, GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	while ((token = strsep(&p, ","))) {
		unsigned long vf;
		int err;

		if (!*token) {
			err = -EINVAL;
			goto bad;
		}
		err = kstrtoul(token, 10, &vf);
		if (err || vf >= MSNIC_MAX_VFS)
			goto bad;
		set_bit(vf, &vdpa_vf_mask);
	}
	kfree(p);
	return 0;
bad:
	kfree(p);
	vdpa_vf_mask = 0;
	pr_err("mock_smartnic: invalid vdpa_vfs=%s\n", vdpa_vfs);
	return -EINVAL;
}
