// SPDX-License-Identifier: GPL-2.0
/*
 * Virtual WonderTap Fallback Backend
 *
 * Provides a clean virtual ARPHRD_IEEE80211_RADIOTAP netdev ("wondertap0") and
 * full wondertap_ops implementation when no vendor Wi-Fi auxiliary device
 * (e.g. bcmdhd4398.wondertap / bcmdhd4390.wondertap) is present on the bus.
 */

#define pr_fmt(fmt) "[wonder][fallback] " fmt

#include <linux/auxiliary_bus.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <wondertap.h>

#include "core.h"
#include "wonder_fallback.h"

struct wonder_fallback_ctx {
	struct net_device *pdev;
	u32 current_freq;
	enum wondertap_rate_bw current_bw;
	u8 mac_addr[ETH_ALEN];
	bool registered;
};

static netdev_tx_t wonder_fallback_ndo_start_xmit(struct sk_buff *skb,
						  struct net_device *dev)
{
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += skb->len;
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;
}

static int wonder_fallback_ndo_open(struct net_device *dev)
{
	netif_carrier_on(dev);
	netif_start_queue(dev);
	return 0;
}

static int wonder_fallback_ndo_stop(struct net_device *dev)
{
	netif_stop_queue(dev);
	netif_carrier_off(dev);
	return 0;
}

static const struct net_device_ops wonder_fallback_netdev_ops = {
	.ndo_open = wonder_fallback_ndo_open,
	.ndo_stop = wonder_fallback_ndo_stop,
	.ndo_start_xmit = wonder_fallback_ndo_start_xmit,
};

static void wonder_fallback_netdev_setup(struct net_device *dev)
{
	dev->netdev_ops = &wonder_fallback_netdev_ops;
	dev->type = ARPHRD_IEEE80211_RADIOTAP;
	dev->hard_header_len = 0;
	dev->addr_len = ETH_ALEN;
	dev->mtu = WONDER_NORMAL_MODE_MTU_SIZE;
	dev->min_mtu = 256;
	dev->max_mtu = 16384;
	dev->flags = IFF_NOARP;
	dev->tx_queue_len = 1000;
	dev->needs_free_netdev = true;
}

static int register_netdev_rtnl_safe(struct net_device *dev)
{
	if (rtnl_is_locked())
		return register_netdevice(dev);
	return register_netdev(dev);
}

static void unregister_netdev_rtnl_safe(struct net_device *dev)
{
	if (rtnl_is_locked())
		unregister_netdevice(dev);
	else
		unregister_netdev(dev);
}

static int open_netdev_rtnl_safe(struct net_device *dev)
{
	int ret;

	if (rtnl_is_locked())
		return dev_open(dev, NULL);

	rtnl_lock();
	ret = dev_open(dev, NULL);
	rtnl_unlock();
	return ret;
}

static int wonder_fallback_init(void **handle,
				const struct wondertap_init_params *params)
{
	struct wonder_fallback_ctx *ctx;
	struct net_device *dev;
	int ret;

	if (!handle || !params)
		return -EINVAL;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	dev = alloc_netdev(0, PDEV_NAME, NET_NAME_UNKNOWN,
			   wonder_fallback_netdev_setup);
	if (!dev) {
		kfree(ctx);
		return -ENOMEM;
	}

	if (is_valid_ether_addr(params->mac_addr))
		ether_addr_copy(ctx->mac_addr, params->mac_addr);
	else
		eth_random_addr(ctx->mac_addr);
	eth_hw_addr_set(dev, ctx->mac_addr);

	ret = register_netdev_rtnl_safe(dev);
	if (ret) {
		pr_err("Failed to register fallback %s: %d\n", PDEV_NAME, ret);
		free_netdev(dev);
		kfree(ctx);
		return ret;
	}

	ret = open_netdev_rtnl_safe(dev);
	if (ret) {
		pr_err("Failed to open fallback %s: %d\n", PDEV_NAME, ret);
		unregister_netdev_rtnl_safe(dev);
		kfree(ctx);
		return ret;
	}

	ctx->pdev = dev;
	ctx->current_freq = params->channel.freq;
	ctx->current_bw = params->channel.bandwidth;
	ctx->registered = true;
	*handle = ctx;

	pr_info("Virtual fallback %s initialized (freq=%u, mac=%pM)\n",
		PDEV_NAME, ctx->current_freq, ctx->mac_addr);
	return 0;
}

static void wonder_fallback_deinit(void *handle,
				   const struct wondertap_deinit_params *params)
{
	struct wonder_fallback_ctx *ctx = handle;

	if (!ctx)
		return;

	if (ctx->registered && ctx->pdev) {
		unregister_netdev_rtnl_safe(ctx->pdev);
		ctx->pdev = NULL;
		ctx->registered = false;
	}
	kfree(ctx);
}

static int wonder_fallback_set_freq(void *handle,
				    const struct wondertap_set_freq_params *params)
{
	struct wonder_fallback_ctx *ctx = handle;

	if (!params)
		return -EINVAL;
	if (ctx) {
		ctx->current_freq = params->freq;
		ctx->current_bw = params->bandwidth;
	}
	return 0;
}

static int wonder_fallback_set_filter(void *handle,
				      enum wondertap_filter_type filter_type,
				      const void *params)
{
	if (!params)
		return -EINVAL;
	return 0;
}

static int wonder_fallback_set_fixed_tx_rate(
	void *handle, const struct wondertap_fixed_tx_rate_params *params)
{
	if (!params)
		return -EINVAL;
	return 0;
}

static int wonder_fallback_set_tx_rate_mask(
	void *handle, const struct wondertap_tx_rate_mask_params *params)
{
	if (!params)
		return -EINVAL;
	return 0;
}

static int wonder_fallback_get_capabilities(void *handle,
					    struct wondertap_capability *features)
{
	if (!features)
		return -EINVAL;

	memset(features, 0, sizeof(*features));
	features->version = 0;
	features->bits.rate_adaptation = 1;
	features->bits.sta_coexist = 1;
	features->bits.amsdu_aggregation = 0;
	features->bits.ampdu_aggregation = 0;
	features->bits.dynamic_freq = 1;
	features->bits.dynamic_fixed_tx_rate = 1;
	features->bits.frame_type_filter = 1;
	features->bits.channel_hopping = 0;
	features->bits.hbs_support = 0;
	features->bits.nss = 2;
	features->bits.fcs_not_support = 1;
	features->maximum_channel_switch_time_us = 2000;
	return 0;
}

static int wonder_fallback_channel_schedule_request(
	void *handle, const struct channel_schedule_request *request)
{
	return -EOPNOTSUPP;
}

static int wonder_fallback_get_mac_tsf(void *handle, u32 *mac_tsf)
{
	if (!mac_tsf)
		return -EINVAL;

	/* Convert monotonic time to 32-bit microsecond TSF counter. */
	*mac_tsf = (u32)div_u64(ktime_get_boottime_ns(), 1000);
	return 0;
}

static int wonder_fallback_get_channel_status_report(
	void *handle, struct wondertap_channel_status_report *report)
{
	if (!report)
		return -EINVAL;
	report->channel_status_len = 0;
	return 0;
}

static int wonder_fallback_set_station_info(
	void *handle, const enum wondertap_station_action action,
	struct wondertap_station_info *info)
{
	if (!info)
		return -EINVAL;
	return 0;
}

static const struct wondertap_ops wonder_fallback_ops = {
	.init = wonder_fallback_init,
	.deinit = wonder_fallback_deinit,
	.set_freq = wonder_fallback_set_freq,
	.set_filter = wonder_fallback_set_filter,
	.set_fixed_tx_rate = wonder_fallback_set_fixed_tx_rate,
	.set_tx_rate_mask = wonder_fallback_set_tx_rate_mask,
	.get_capabilities = wonder_fallback_get_capabilities,
	.channel_schedule_request = wonder_fallback_channel_schedule_request,
	.get_mac_tsf = wonder_fallback_get_mac_tsf,
	.get_channel_status_report = wonder_fallback_get_channel_status_report,
	.set_station_info = wonder_fallback_set_station_info,
};

static void wonder_fallback_dev_release(struct device *dev)
{
}

static struct wondertap_aux_dev wonder_fallback_aux_dev = {
	.adev = {
		.name = WONDER_FALLBACK_AUX_NAME,
		.id = 0,
		.dev = {
			.release = wonder_fallback_dev_release,
		},
	},
	.ver = WONDER_VERSION_3_6_6,
	.wonder_ops = &wonder_fallback_ops,
};

static bool fallback_aux_registered;

bool wonder_is_fallback_auxdev(const struct auxiliary_device *adev)
{
	return adev == &wonder_fallback_aux_dev.adev;
}

int wonder_fallback_register(void)
{
	int ret;

	if (fallback_aux_registered)
		return 0;

	ret = auxiliary_device_init(&wonder_fallback_aux_dev.adev);
	if (ret) {
		pr_err("auxiliary_device_init failed: %d\n", ret);
		return ret;
	}

	ret = auxiliary_device_add(&wonder_fallback_aux_dev.adev);
	if (ret) {
		pr_err("auxiliary_device_add failed: %d\n", ret);
		auxiliary_device_uninit(&wonder_fallback_aux_dev.adev);
		return ret;
	}

	fallback_aux_registered = true;
	pr_info("Registered virtual fallback auxiliary device (%s)\n",
		WONDER_FALLBACK_FULL_NAME);
	return 0;
}

void wonder_fallback_unregister(void)
{
	if (!fallback_aux_registered)
		return;

	auxiliary_device_delete(&wonder_fallback_aux_dev.adev);
	auxiliary_device_uninit(&wonder_fallback_aux_dev.adev);
	fallback_aux_registered = false;
}
