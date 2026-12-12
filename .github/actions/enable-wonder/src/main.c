// SPDX-License-Identifier: GPL-2.0
/*
 * Google Wonder WiFi Virtual Soft-MAC Driver
 *
 * Main entry point for the Wonder driver module. This file handles the
 * initialization and cleanup of the driver, locating the physical
 * network device and kicking off the mac80211 registration process.
 */

#include <linux/auxiliary_bus.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/component.h>
#include <linux/slab.h>
#include <wondertap.h>

#include "core.h"
#include "mac80211.h"
#include "wonder_fallback.h"
#include "wondertap_internal.h"

/* Module parameter for setting the physical device name */
module_param(physical_name, charp, 0444);
MODULE_PARM_DESC(physical_name, "Interface name to use (e.g., wlan0, radiotap0, ...)");

static bool enable_fallback = true;
module_param(enable_fallback, bool, 0444);
MODULE_PARM_DESC(enable_fallback, "Register virtual fallback wondertap0 if no vendor aux device is present");

struct wonder_drv_ctx {
	struct wonder_data *wonder;
	bool owns_wiphy;
	bool upgraded_hw;
	const struct wondertap_ops *prev_ops;
	enum wondertap_ver prev_ver;
	struct wondertap_capability prev_cap;
};

static DEFINE_MUTEX(g_wonder_probe_lock);
static struct wonder_data *g_primary_wonder;
static bool g_primary_is_fallback;

static int wonder_ver_match_table[WONDER_VERSION_MAX] = {
	WONDER_VERSION_3_4,
	WONDER_VERSION_3_5,
	WONDER_VERSION_3_6_4,
	WONDER_VERSION_3_6_3,
	WONDER_VERSION_3_6_5,
	WONDER_VERSION_3_6_6,
	-1,
};

static bool wonder_ver_can_support(enum wondertap_ver device_ver, enum wondertap_ver driver_ver)
{
	int i;
	int ver = driver_ver - WONDER_VERSION_AUX_BASE;

	if (ver < 0 || driver_ver >= WONDER_VERSION_MAX)
		return false;

	for (i = 0; i < WONDER_VERSION_MAX; i++) {
		if (wonder_ver_match_table[i] == -1)
			break;
		if (wonder_ver_match_table[i] == device_ver)
			return true;
	}
	return false;
}

static int wonder_upgrade_fallback_locked(struct device *dev,
					  struct wondertap_aux_dev *wonder_adev,
					  struct wonder_drv_ctx *ctx)
{
	struct wondertap_data *wt = g_primary_wonder->wondertap_data;
	struct wondertap_capability new_cap = {};
	const struct wondertap_ops *old_ops;
	enum wondertap_ver old_ver;
	int ret;

	mutex_lock(&wt->lock);
	if (wt->state != WONDERTAP_STATE_DOWN) {
		mutex_unlock(&wt->lock);
		return -EBUSY;
	}

	old_ops = wt->wonder_ops;
	old_ver = wt->wifi_ver;
	wt->wonder_ops = wonder_adev->wonder_ops;
	wt->wifi_ver = wonder_adev->ver;

	/* wondertap_get_capabilities() does not take wt->lock (also called inside wondertap_init). */
	ret = wondertap_get_capabilities(wt, &new_cap);
	if (ret) {
		wt->wonder_ops = old_ops;
		wt->wifi_ver = old_ver;
		mutex_unlock(&wt->lock);
		dev_err(dev, "Failed to query HW wondertap capabilities on upgrade: %d\n", ret);
		return ret;
	}

	ctx->prev_ops = old_ops;
	ctx->prev_ver = old_ver;
	ctx->prev_cap = wt->cap;
	wt->cap = new_cap;
	ctx->wonder = g_primary_wonder;
	ctx->owns_wiphy = false;
	ctx->upgraded_hw = true;
	g_primary_is_fallback = false;
	mutex_unlock(&wt->lock);

	dev_info(dev, "Upgraded active wonder wiphy from fallback to HW wondertap (ver=%d)\n",
		 wonder_adev->ver);
	return 0;
}

static int wonder_probe(struct auxiliary_device *adev,
			const struct auxiliary_device_id *id)
{
	struct wondertap_aux_dev *wonder_adev = container_of(adev, struct wondertap_aux_dev, adev);
	struct wonder_drv_ctx *ctx;
	struct wonder_data *wonder;
	struct wondertap_data *wondertap;
	struct device *dev = &wonder_adev->adev.dev;
	bool is_fallback = wonder_is_fallback_auxdev(adev);
	int ret;

	if (!wonder_ver_can_support(wonder_adev->ver, WONDER_VERSION_3_6_6)) {
		dev_err(dev, "%s(): wondertap interface version mismatch(%d,%d)!\n",
			__func__, wonder_adev->ver, WONDER_VERSION_3_6_6);
		return -EINVAL;
	}

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_lock(&g_wonder_probe_lock);
	if (!is_fallback && g_primary_wonder && g_primary_is_fallback) {
		ret = wonder_upgrade_fallback_locked(dev, wonder_adev, ctx);
		mutex_unlock(&g_wonder_probe_lock);
		if (ret)
			return ret;
		auxiliary_set_drvdata(&wonder_adev->adev, ctx);
		return 0;
	}
	mutex_unlock(&g_wonder_probe_lock);

	wondertap = devm_kzalloc(dev, sizeof(*wondertap), GFP_KERNEL);
	if (!wondertap)
		return -ENOMEM;

	/* Assign wondertap interface version will be used in the match process. */
	wondertap->ver = WONDER_VERSION_3_6_6;

	/* All matched, hook the ops to wondertap interface. */
	wondertap->wonder_ops = wonder_adev->wonder_ops;
	wondertap->wifi_ver = wonder_adev->ver;
	dev_dbg(dev, "%s(): Connected to wlan ver %d (cur: wonder ver %d)!\n",
		__func__, wonder_adev->ver, wondertap->ver);

	ret = wondertap_get_capabilities(wondertap, &wondertap->cap);
	if (ret) {
		dev_err(dev, "Failed to get wondertap capabilities, error: %d\n", ret);
		return ret;
	}

	wonder = wonder_mac80211_init(dev, wondertap);
	if (!wonder)
		return -ENODEV;

	ctx->wonder = wonder;
	ctx->owns_wiphy = true;

	mutex_lock(&g_wonder_probe_lock);
	if (!g_primary_wonder) {
		g_primary_wonder = wonder;
		g_primary_is_fallback = is_fallback;
	}
	mutex_unlock(&g_wonder_probe_lock);

	auxiliary_set_drvdata(&wonder_adev->adev, ctx);
	return wonder_debugfs_init(wonder);
}

static void wonder_remove(struct auxiliary_device *adev)
{
	struct wonder_drv_ctx *ctx = auxiliary_get_drvdata(adev);
	struct wonder_data *wonder;

	if (!ctx)
		return;

	wonder = ctx->wonder;

	mutex_lock(&g_wonder_probe_lock);
	if (ctx->upgraded_hw && g_primary_wonder == wonder && wonder) {
		struct wondertap_data *wt = wonder->wondertap_data;

		mutex_lock(&wt->lock);
		if (wt->state == WONDERTAP_STATE_DOWN) {
			wt->wonder_ops = ctx->prev_ops;
			wt->wifi_ver = ctx->prev_ver;
			wt->cap = ctx->prev_cap;
			g_primary_is_fallback = true;
		}
		mutex_unlock(&wt->lock);
		mutex_unlock(&g_wonder_probe_lock);
		return;
	}

	if (ctx->owns_wiphy && g_primary_wonder == wonder) {
		g_primary_wonder = NULL;
		g_primary_is_fallback = false;
	}
	mutex_unlock(&g_wonder_probe_lock);

	if (ctx->owns_wiphy && wonder) {
		wonder_debugfs_exit(wonder);
		wonder_mac80211_exit(wonder);
	}
}

static const struct auxiliary_device_id wonder_aux_id_table[] = {
	{ .name = "bcmdhd4390.wondertap" },
	{ .name = "bcmdhd4398.wondertap" },
	{ .name = "bcmdhd4383.wondertap" },
	{ .name = "iwlmld.wondertap" },
	{ .name = WONDER_FALLBACK_FULL_NAME },
	{},
};
MODULE_DEVICE_TABLE(auxiliary, wonder_aux_id_table);

static struct auxiliary_driver wonder_driver = {
	.name = "wondertap",
	.probe = wonder_probe,
	.remove = wonder_remove,
	.driver = {
		.name = "wonder",
	},
	.id_table = wonder_aux_id_table,
};

static int __init wonder_mod_init(void)
{
	int ret;

	ret = auxiliary_driver_register(&wonder_driver);
	if (ret)
		return ret;

	if (enable_fallback && !g_primary_wonder) {
		ret = wonder_fallback_register();
		if (ret)
			pr_warn("wonder: fallback registration failed (%d)\n", ret);
	}
	return 0;
}

static void __exit wonder_mod_exit(void)
{
	wonder_fallback_unregister();
	auxiliary_driver_unregister(&wonder_driver);
}

module_init(wonder_mod_init);
module_exit(wonder_mod_exit);

MODULE_DESCRIPTION("Google Wonder Virtual mac80211 Driver");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Google Android WiFi Team");
