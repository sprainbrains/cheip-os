// SPDX-License-Identifier: GPL-2.0-only
/*
 * T800 CCMNI LTE data netdevs over CCCI/CLDMA.  Frames are raw IP inside a
 * 16-byte CCCI header.  The modem picks the CCMNI index (ifid % 100) per
 * PDN; support ccmni0..ccmni7 (channels per the vendor gen-6293 table).
 */
#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/if_arp.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/string.h>

#include "t800_ccci.h"

#define T800_CCMNI_COUNT	T800_CCMNI_MAX
#define T800_CCMNI_MTU		1500

struct t800_ccmni_priv {
	struct net_device *dev;
	struct t800_ccci *ccci;
	int index;
	u16 tx_ch;
	u16 rx_ch;
};

static struct net_device *t800_ccmni_devs[T800_CCMNI_COUNT];

static const u16 t800_ccmni_tx_ch[T800_CCMNI_COUNT] = {
	22, 26, 30, 71, 76, 81, 86, 91
};
static const u16 t800_ccmni_rx_ch[T800_CCMNI_COUNT] = {
	20, 24, 28, 69, 74, 79, 84, 89
};

static int t800_ccmni_rx_cb(void *ctx, const struct t800_ccci_header *h,
			    const u8 *payload, size_t len)
{
	struct t800_ccmni_priv *priv = ctx;
	struct net_device *dev = priv->dev;
	struct sk_buff *skb;
	struct ethhdr *eth;
	u8 ver;

	(void)h;
	if (!len) {
		dev->stats.rx_dropped++;
		return 0;
	}
	ver = payload[0] & 0xf0;
	/* Gen-6293 net frames may carry a 4-byte lhif header before IP. */
	if (ver != 0x40 && ver != 0x60 && len > 4) {
		u8 v2 = payload[4] & 0xf0;

		if (v2 == 0x40 || v2 == 0x60) {
			payload += 4;
			len -= 4;
			ver = v2;
		}
	}
	if (ver != 0x40 && ver != 0x60) {
		dev->stats.rx_dropped++;
		return 0;
	}
	skb = netdev_alloc_skb_ip_align(dev, len + ETH_HLEN);
	if (!skb) {
		dev->stats.rx_dropped++;
		return -ENOMEM;
	}
	skb_reserve(skb, ETH_HLEN);
	memcpy(skb_put(skb, len), payload, len);
	eth = (struct ethhdr *)skb->data;
	/* Place a synthetic Ethernet header in the headroom like vendor ccmni. */
	eth = (struct ethhdr *)(skb->data - ETH_HLEN);
	memset(eth, 0, ETH_HLEN);
	memcpy(eth->h_dest, dev->dev_addr, ETH_ALEN);
	eth->h_proto = htons(ver == 0x60 ? ETH_P_IPV6 : ETH_P_IP);
	skb_set_mac_header(skb, -ETH_HLEN);
	skb_reset_network_header(skb);
	skb->dev = dev;
	skb->protocol = eth->h_proto;
	skb->ip_summed = CHECKSUM_NONE;
	dev->stats.rx_packets++;
	dev->stats.rx_bytes += len;
	netif_rx(skb);
	return 0;
}

static netdev_tx_t t800_ccmni_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct t800_ccmni_priv *priv = netdev_priv(dev);
	struct t800_ccci *c = priv->ccci;
	struct t800_ccci_header *h;
	size_t ip_len = skb->len;
	int ret;

	if (!c) {
		dev->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	if (ip_len > T800_CCMNI_MTU) {
		dev->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	if (skb_headroom(skb) < sizeof(*h)) {
		struct sk_buff *nskb = skb_realloc_headroom(skb,
							    sizeof(*h) + 16);

		if (!nskb) {
			dev->stats.tx_dropped++;
			dev_kfree_skb(skb);
			return NETDEV_TX_OK;
		}
		dev_kfree_skb(skb);
		skb = nskb;
	}
	h = skb_push(skb, sizeof(*h));
	memset(h, 0, sizeof(*h));
	h->data[0] = cpu_to_le32((u32)priv->index);
	h->data[1] = cpu_to_le32((u32)skb->len);
	h->channel = cpu_to_le16(priv->tx_ch);
	if (!t800_cldma_tx_ready(c)) {
		skb_pull(skb, sizeof(*h));
		dev->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	ret = t800_cldma_send_skb(c, t800_ccci_get_ccmni_txq(c, priv->index),
				 skb);
	if (ret == -EBUSY || ret == -EAGAIN || ret == -ENOSPC) {
		skb_pull(skb, sizeof(*h));
		return NETDEV_TX_BUSY;
	}
	if (ret < 0) {
		dev->stats.tx_dropped++;
		dev_kfree_skb(skb);
		return NETDEV_TX_OK;
	}
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += ip_len;
	return NETDEV_TX_OK;
}

static int t800_ccmni_open(struct net_device *dev)
{
	netif_carrier_on(dev);
	netif_tx_start_all_queues(dev);
	return 0;
}

static int t800_ccmni_stop(struct net_device *dev)
{
	netif_tx_disable(dev);
	netif_carrier_off(dev);
	return 0;
}

static void t800_ccmni_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	dev->stats.tx_errors++;
	netif_tx_wake_all_queues(dev);
}

static int t800_ccmni_change_mtu(struct net_device *dev, int new_mtu)
{
	if (new_mtu < 68 || new_mtu > T800_CCMNI_MTU)
		return -EINVAL;
	WRITE_ONCE(dev->mtu, new_mtu);
	return 0;
}

static const struct net_device_ops t800_ccmni_netdev_ops = {
	.ndo_open = t800_ccmni_open,
	.ndo_stop = t800_ccmni_stop,
	.ndo_start_xmit = t800_ccmni_xmit,
	.ndo_tx_timeout = t800_ccmni_tx_timeout,
	.ndo_change_mtu = t800_ccmni_change_mtu,
};

static void t800_ccmni_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &t800_ccmni_netdev_ops;
	dev->header_ops = NULL;
	dev->mtu = T800_CCMNI_MTU;
	dev->tx_queue_len = 1000;
	dev->watchdog_timeo = HZ;
	dev->flags = IFF_NOARP;
	dev->features = NETIF_F_VLAN_CHALLENGED;
	dev->addr_len = ETH_ALEN;
	dev->type = ARPHRD_RAWIP;
	eth_hw_addr_random(dev);
}

static int __init t800_ccmni_init(void)
{
	struct t800_ccci *c = t800_ccci_get_instance();
	int i, ret;

	if (!c)
		return -ENODEV;

	for (i = 0; i < T800_CCMNI_COUNT; i++) {
		struct net_device *dev;
		struct t800_ccmni_priv *priv;
		char name[IFNAMSIZ];

		snprintf(name, sizeof(name), "ccmni%d", i);
		dev = alloc_netdev(sizeof(*priv), name, NET_NAME_PREDICTABLE,
				   t800_ccmni_setup);
		if (!dev) {
			ret = -ENOMEM;
			goto err_register;
		}
		priv = netdev_priv(dev);
		priv->dev = dev;
		priv->ccci = c;
		priv->index = i;
		priv->tx_ch = t800_ccmni_tx_ch[i];
		priv->rx_ch = t800_ccmni_rx_ch[i];
		SET_NETDEV_DEV(dev, c->dev);
		ret = t800_ccci_register_rx(priv->rx_ch, t800_ccmni_rx_cb,
					    priv);
		if (ret) {
			free_netdev(dev);
			goto err_register;
		}
		ret = register_netdev(dev);
		if (ret) {
			t800_ccci_unregister_rx(priv->rx_ch, t800_ccmni_rx_cb,
						priv);
			free_netdev(dev);
			goto err_register;
		}
		t800_ccmni_devs[i] = dev;
		dev_info(c->dev, "t800-ccmni: registered %s (tx %u rx %u)\n",
			 dev->name, priv->tx_ch, priv->rx_ch);
	}
	return 0;

err_register:
	while (--i >= 0) {
		struct net_device *dev = t800_ccmni_devs[i];
		struct t800_ccmni_priv *priv = netdev_priv(dev);

		t800_ccci_unregister_rx(priv->rx_ch, t800_ccmni_rx_cb, priv);
		unregister_netdev(dev);
		free_netdev(dev);
		t800_ccmni_devs[i] = NULL;
	}
	return ret;
}

static void __exit t800_ccmni_exit(void)
{
	int i;

	for (i = 0; i < T800_CCMNI_COUNT; i++) {
		struct net_device *dev = t800_ccmni_devs[i];

		if (!dev)
			continue;
		{
			struct t800_ccmni_priv *priv = netdev_priv(dev);

			t800_ccci_unregister_rx(priv->rx_ch, t800_ccmni_rx_cb,
						priv);
		}
		unregister_netdev(dev);
		free_netdev(dev);
		t800_ccmni_devs[i] = NULL;
	}
}

module_init(t800_ccmni_init);
module_exit(t800_ccmni_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Fplus T800 CCMNI LTE data netdev over CCCI");
