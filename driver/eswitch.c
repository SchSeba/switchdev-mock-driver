// SPDX-License-Identifier: GPL-2.0-only
#include "mock_smartnic.h"

static void msnic_drop(struct sk_buff *skb, atomic64_t *src_dropped)
{
	atomic64_inc(src_dropped);
	dev_kfree_skb_any(skb);
}

/* Input includes Ethernet header. Native handoff scrubs namespace metadata,
 * pulls L2 exactly once via eth_type_trans, and consumes skb on every return.
 * Caller holds RCU so dest and its private state survive the complete handoff.
 * src_dropped is charged only by this function when the handoff fails.
 */
bool msnic_deliver_endpoint(struct sk_buff *skb, struct net_device *dest,
			    atomic64_t *src_dropped)
{
	struct msnic_net *target;
	unsigned int bytes = skb->len;

	if (!dest || !netif_running(dest) || !netif_carrier_ok(dest)) {
		msnic_drop(skb, src_dropped);
		return false;
	}
	target = netdev_priv(dest);
	if (dev_forward_skb(dest, skb) == NET_RX_SUCCESS) {
		atomic64_inc(&target->rx_packets);
		atomic64_add(bytes, &target->rx_bytes);
		return true;
	}
	/* RX drops belong to native core_stats; do not count them twice. */
	atomic64_inc(src_dropped);
	return false;
}

/* Select the single active data endpoint for a VF port: the vDPA ring when
 * one is published, otherwise the direct VF netdev. A selected vDPA endpoint
 * never falls back to the netdev. Always consumes the skb; charges drops to
 * the vdpa's own counters on the ring path and to src_dropped otherwise.
 * Caller holds RCU.
 */
bool msnic_vf_deliver(struct sk_buff *skb, struct msnic_pf *pf, int vf,
		      atomic64_t *src_dropped)
{
	struct msnic_port *port = &pf->ports[vf];
	struct msnic_vdpa *mv;

	if (READ_ONCE(port->link_state) == IFLA_VF_LINK_STATE_DISABLE) {
		msnic_drop(skb, src_dropped);
		return false;
	}
	mv = rcu_dereference(port->vdpa_dev);
	if (mv)
		return msnic_vdpa_rx(mv, skb);
	return msnic_deliver_endpoint(skb, rcu_dereference(port->endpoint),
				      src_dropped);
}

/* Shared VF-side ingress policy for netdev TX and vDPA ring TX. The skb
 * carries a full Ethernet frame. Always consumes the skb; returns true only
 * when it reached a switch consumer. Caller holds RCU.
 */
bool msnic_vf_ingress(struct sk_buff *skb, struct msnic_pf *pf, int vf,
		      atomic64_t *src_dropped)
{
	struct msnic_port *port = &pf->ports[vf];
	struct net_device *rep;
	bool spoof;

	if (READ_ONCE(pf->mode) != DEVLINK_ESWITCH_MODE_SWITCHDEV ||
	    READ_ONCE(port->link_state) == IFLA_VF_LINK_STATE_DISABLE) {
		msnic_drop(skb, src_dropped);
		return false;
	}
	spin_lock_bh(&port->policy_lock);
	spoof = READ_ONCE(port->spoofchk) &&
		!ether_addr_equal(eth_hdr(skb)->h_source, port->mac);
	spin_unlock_bh(&port->policy_lock);
	if (spoof) {
		atomic64_inc(&pf->spoof_drops);
		msnic_drop(skb, src_dropped);
		return false;
	}
	rep = rcu_dereference(port->representor);
	if (rep && msnic_tc_execute(skb, pf, vf, rep, src_dropped))
		return true;
	atomic64_inc(&pf->offload_misses);
	atomic64_inc(&pf->slowpath_packets);
	/* No implicit VF-to-VF switching. This is rep RX, not rep TX. */
	return msnic_deliver_endpoint(skb, rep, src_dropped);
}

static void msnic_vf_xmit(struct sk_buff *skb, struct msnic_net *source)
{
	msnic_vf_ingress(skb, source->pf, source->vf, &source->tx_dropped);
}

static void msnic_rep_xmit(struct sk_buff *skb, struct msnic_net *source)
{
	msnic_vf_deliver(skb, source->pf, source->vf, &source->tx_dropped);
}

netdev_tx_t msnic_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct msnic_net *source = netdev_priv(dev);
	struct msnic_pf *pf = source->pf;

	atomic64_inc(&source->tx_packets);
	atomic64_add(skb->len, &source->tx_bytes);
	if (!pskb_may_pull(skb, ETH_HLEN)) {
		msnic_drop(skb, &source->tx_dropped);
		return NETDEV_TX_OK;
	}
	skb_reset_mac_header(skb);
	rcu_read_lock();
	if (READ_ONCE(pf->state) != MSNIC_READY) {
		msnic_drop(skb, &source->tx_dropped);
	} else if (source->representor) {
		msnic_rep_xmit(skb, source);
	} else if (source->vf >= 0) {
		msnic_vf_xmit(skb, source);
	} else {
		atomic64_inc(&pf->uplink_sink_packets);
		dev_consume_skb_any(skb);
	}
	rcu_read_unlock();
	return NETDEV_TX_OK;
}
