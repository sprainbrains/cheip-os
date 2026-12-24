// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fplus T800 CCCI/CCIF driver (mainline 7.3.6).
 *
 * Binds the CCIF platform device, maps the LK-provided modem shared
 * memory, powers up MD1, handles the HS1/HS2 handshake and exposes the
 * vendor-compatible character devices / sysfs entries.
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "t800_ccci.h"

const struct t800_ccif_region t800_ccif_regions[T800_CCIF_AP_COUNT] =
	T800_CCIF_REGIONS;

static struct t800_ccci *t800_ccci_inst;
static struct kobject *t800_ccci_kobj;

struct t800_ccci *t800_ccci_get_instance(void)
{
	return READ_ONCE(t800_ccci_inst);
}
EXPORT_SYMBOL_GPL(t800_ccci_get_instance);
static bool autostart;
module_param(autostart, bool, 0444);
MODULE_PARM_DESC(autostart, "Start MD1 boot sequence during probe");

static ssize_t boot_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	int st = t800_ccci_inst ? t800_ccci_get_state(t800_ccci_inst) : 0;

	return sysfs_emit(buf, T800_CCCI_SYSFS_BOOT_FMT, st);
}

static ssize_t version_show(struct kobject *k, struct kobj_attribute *a,
			    char *buf)
{
	/* Vendor ccci_util reports the CCCI port version.  ccci_fsd and
	 * ccci_mdinit select the ECCCI inline FS protocol only for 3/5/6;
	 * anything else falls back to the legacy mmap/slot protocol.
	 */
	return sysfs_emit(buf, "6\n");
}

static ssize_t kcfg_show(struct kobject *k, struct kobj_attribute *a,
			 char *buf)
{
	int pos = 0, total;

	/* Format parsed by ccci_mdinit (ccci_util_lib_sys.c): one MD1
	 * enabled, ECCCI FSM v2, modem capability 10 (modem_ulwtg).
	 */
	pos += sysfs_emit_at(buf, pos, "[modem num]:1\n");
	pos += sysfs_emit_at(buf, pos, "[modem en]:1-0-0-0-0\n");
	pos += sysfs_emit_at(buf, pos, "[ccci_drv_ver]:V2\n");
	pos += sysfs_emit_at(buf, pos, "[MTK_MD_CAP]:10\n");
	total = pos;
	pos += sysfs_emit_at(buf, pos, "total:%d\n", total);
	return pos;
}

static ssize_t lk_md_show(struct kobject *k, struct kobj_attribute *a,
			  char *buf)
{
	if (!t800_ccci_inst)
		return sysfs_emit(buf,
			"LK Load MD:[Disabled](0x00000000)\n");
	return sysfs_emit(buf,
		"LK Load MD:[Enabled](0x%08x)\nLK load MD success!\n",
		0x1);
}

static struct kobj_attribute t800_ccci_boot_attr =
	__ATTR(boot, 0444, boot_show, NULL);
static struct kobj_attribute t800_ccci_version_attr =
	__ATTR(version, 0444, version_show, NULL);
static struct kobj_attribute t800_ccci_kcfg_attr =
	__ATTR(kcfg_setting, 0444, kcfg_show, NULL);
static struct kobj_attribute t800_ccci_lkmd_attr =
	__ATTR(lk_md, 0444, lk_md_show, NULL);

static struct attribute *t800_ccci_attrs[] = {
	&t800_ccci_boot_attr.attr,
	&t800_ccci_version_attr.attr,
	&t800_ccci_kcfg_attr.attr,
	&t800_ccci_lkmd_attr.attr,
	NULL,
};

static const struct attribute_group t800_ccci_attr_group = {
	.attrs = t800_ccci_attrs,
};

static int t800_ccci_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct t800_ccci *c;
	int i, mapped = 0;
	int ret;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = dev;

	for (i = 0; i < T800_CCIF_AP_COUNT; i++) {
		c->ap_io[i] = devm_ioremap(dev, t800_ccif_regions[i].ap_base,
					   t800_ccif_regions[i].size);
		if (c->ap_io[i]) {
			mapped++;
		} else {
			dev_warn(dev, "AP_CCIF%d ioremap failed at 0x%08x\n",
				 i, t800_ccif_regions[i].ap_base);
		}
	}
	for (i = 0; i < T800_CCIF_MD_COUNT; i++) {
		c->md_io[i] = devm_ioremap(dev, t800_ccif_regions[i].md_base,
					   t800_ccif_regions[i].size);
		if (c->md_io[i])
			mapped++;
	}

	if (!t800_ccci_kobj) {
		t800_ccci_kobj = kobject_create_and_add("ccci", kernel_kobj);
		if (!t800_ccci_kobj) {
			dev_err(dev, "cannot create /sys/kernel/ccci\n");
			return -ENOMEM;
		}
		ret = sysfs_create_group(t800_ccci_kobj,
					 &t800_ccci_attr_group);
		if (ret) {
			kobject_put(t800_ccci_kobj);
			t800_ccci_kobj = NULL;
			dev_err(dev, "cannot create /sys/kernel/ccci files\n");
			return ret;
		}
	}

	t800_ccci_inst = c;
	platform_set_drvdata(pdev, c);

	ret = t800_ccci_power_init(c);
	if (ret) {
		dev_err(dev, "power init failed: %d\n", ret);
		goto err_sysfs;
	}
	ret = t800_ccci_mem_init(c);
	if (ret) {
		dev_err(dev, "memory/tag init failed: %d\n", ret);
		goto err_sysfs;
	}
	ret = t800_ccci_ccif_init(c);
	if (ret) {
		dev_err(dev, "ccif init failed: %d\n", ret);
		goto err_mem;
	}
	ret = t800_cldma_init(c);
	if (ret) {
		dev_err(dev, "cldma init failed: %d\n", ret);
		goto err_ccif_only;
	}
	ret = t800_ccci_uapi_init(c);
	if (ret) {
		dev_err(dev, "uapi init failed: %d\n", ret);
		goto err_ccif_only;
	}
	if (t800_ccci_tty_init(c))
		dev_warn(dev, "tty init failed\n");
	dev_info(dev, "t800-ccci probe: %d/%d CCIF windows mapped, state %d\n",
		 mapped, T800_CCIF_AP_COUNT + T800_CCIF_MD_COUNT,
		 t800_ccci_get_state(c));
	if (autostart) {
		ret = t800_ccci_start(c);
		if (ret)
			dev_err(dev, "autostart failed: %d\n", ret);
	}
	return 0;

err_ccif_only:
	t800_cldma_exit(c);
	t800_ccci_ccif_exit(c);
err_mem:
	t800_ccci_mem_exit(c);
err_sysfs:
	if (t800_ccci_inst == c)
		t800_ccci_inst = NULL;
	if (t800_ccci_kobj) {
		sysfs_remove_group(t800_ccci_kobj, &t800_ccci_attr_group);
		kobject_put(t800_ccci_kobj);
		t800_ccci_kobj = NULL;
	}
	return ret;
}

static void t800_ccci_remove(struct platform_device *pdev)
{
	struct t800_ccci *c = platform_get_drvdata(pdev);

	if (!c)
		return;
	t800_ccci_stop(c);
	t800_ccci_tty_exit();
	t800_ccci_uapi_exit(c);
	t800_cldma_exit(c);
	t800_ccci_ccif_exit(c);
	t800_ccci_mem_exit(c);
	t800_ccci_power_exit(c);
	if (t800_ccci_inst == c)
		t800_ccci_inst = NULL;
	if (t800_ccci_kobj) {
		sysfs_remove_group(t800_ccci_kobj, &t800_ccci_attr_group);
		kobject_put(t800_ccci_kobj);
		t800_ccci_kobj = NULL;
	}
}

static const struct of_device_id t800_ccci_of_match[] = {
	{ .compatible = "t800,ccci" },
	{ }
};
MODULE_DEVICE_TABLE(of, t800_ccci_of_match);

static const struct platform_device_id t800_ccci_ids[] = {
	{ "t800-ccci", 0 },
	{ }
};
MODULE_DEVICE_TABLE(platform, t800_ccci_ids);

static struct platform_driver t800_ccci_driver = {
	.probe = t800_ccci_probe,
	.remove = t800_ccci_remove,
	.id_table = t800_ccci_ids,
	.driver = {
		.name = "t800-ccci",
		.of_match_table = t800_ccci_of_match,
	},
};

static struct platform_device *t800_ccci_fallback_dev;

static int __init t800_ccci_init(void)
{
	int ret;

	ret = platform_driver_register(&t800_ccci_driver);
	if (ret)
		return ret;

	/* M1 test/boot fallback until the DTS fragment is flashed. */
	if (!of_find_compatible_node(NULL, NULL, "t800,ccci")) {
		t800_ccci_fallback_dev = platform_device_register_simple(
			"t800-ccci", PLATFORM_DEVID_NONE, NULL, 0);
		if (IS_ERR(t800_ccci_fallback_dev)) {
			ret = PTR_ERR(t800_ccci_fallback_dev);
			t800_ccci_fallback_dev = NULL;
			platform_driver_unregister(&t800_ccci_driver);
			return ret;
		}
	}
	return 0;
}

static void __exit t800_ccci_exit(void)
{
	if (t800_ccci_fallback_dev)
		platform_device_unregister(t800_ccci_fallback_dev);
	platform_driver_unregister(&t800_ccci_driver);
}

module_init(t800_ccci_init);
module_exit(t800_ccci_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Cheip OS / t800-linux");
MODULE_DESCRIPTION("Fplus T800 CCCI/CCIF modem transport");
