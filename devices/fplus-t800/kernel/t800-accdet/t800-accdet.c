// SPDX-License-Identifier: GPL-2.0
/*
 * T800 MT6358 ACCDET jack detection.
 *
 * The mainline MT6358 codec only writes ACCDET_CON13; it has no jack
 * driver.  This module enables the ACCDET block in software mode, polls
 * ACCDET_CON14 and exposes the result as:
 *
 *   /sys/devices/platform/t800-accdet/jack   out | headphone | headset
 *
 * plus an input device with SW_HEADPHONE_INSERT / SW_MICROPHONE_INSERT.
 * A KOBJ_CHANGE uevent is emitted on every state change so udev can run
 * the routing service.
 *
 * ABC = (CON14 >> 6) & 3:
 *   0 = 3-pole plug (headphones / line-out)
 *   1 = 4-pole plug (headset with mic)
 *   3 = plug out
 *
 * On this board the ACCDET state machine sometimes stays in ABC=3 even
 * with a plug inserted (CON14 changes 0x70ff -> 0x70fd but never reaches
 * 0/1).  The low byte still changes, so use it as the plug-presence
 * fallback: 0xff = out, anything else = inserted.
 */

#include <linux/delay.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define ACCDET_CON01		0x250a
#define ACCDET_CON02		0x250c
#define ACCDET_CON14		0x2524
#define ACCDET_CON24		0x2538
#define AUDENC_ANA_CON10	0x239c

#define CON01_ENABLE		BIT(0)
#define CON01_SEQ_INIT		BIT(1)
#define CON02_SWCTRL_EN		0x07
#define CON02_PWM_IDLE		0x700
#define CON24_HWMODE		BIT(2)
#define CON24_FAST_DISCHARGE	BIT(4)
#define ANA10_MICBIAS_LOWP	BIT(2)

enum t800_jack_state {
	T800_JACK_OUT,
	T800_JACK_HEADPHONE,
	T800_JACK_HEADSET,
};

static unsigned int poll_ms = 250;
module_param(poll_ms, uint, 0444);
MODULE_PARM_DESC(poll_ms, "Polling interval in milliseconds (default 250)");

struct t800_accdet {
	struct device *pmic;
	struct regmap *map;
	struct delayed_work work;
	struct input_dev *input;
	struct platform_device *pdev;
	unsigned int orig_con01;
	unsigned int orig_con02;
	unsigned int orig_con24;
	unsigned int orig_ana10;
	int last_key;
	int stable_count;
	unsigned int rearm_ticks;
	enum t800_jack_state state;
};

static const char *t800_jack_name(enum t800_jack_state state)
{
	switch (state) {
	case T800_JACK_HEADPHONE:
		return "headphone";
	case T800_JACK_HEADSET:
		return "headset";
	default:
		return "out";
	}
}

static enum t800_jack_state t800_con14_to_state(unsigned int con14)
{
	int abc = (con14 >> 6) & 3;

	if ((con14 & 0xff) == 0xff)
		return T800_JACK_OUT;
	if (abc == 1)
		return T800_JACK_HEADSET;
	return T800_JACK_HEADPHONE;
}

static void t800_accdet_report(struct t800_accdet *p)
{
	bool plugged = p->state != T800_JACK_OUT;

	input_report_switch(p->input, SW_HEADPHONE_INSERT, plugged);
	input_report_switch(p->input, SW_MICROPHONE_INSERT,
			    p->state == T800_JACK_HEADSET);
	input_sync(p->input);

	sysfs_notify(&p->pdev->dev.kobj, NULL, "jack");
	kobject_uevent(&p->pdev->dev.kobj, KOBJ_CHANGE);
	dev_info(&p->pdev->dev, "jack %s\n", t800_jack_name(p->state));
}

static void t800_accdet_rearm(struct t800_accdet *p)
{
	/*
	 * The ACCDET state machine can stay latched in "plugged" after the
	 * plug was removed.  Re-run the sequence pulse now and then so the
	 * state is resampled.
	 */
	regmap_update_bits(p->map, ACCDET_CON01,
			   CON01_SEQ_INIT, CON01_SEQ_INIT);
	mdelay(2);
	regmap_update_bits(p->map, ACCDET_CON01, CON01_SEQ_INIT, 0);
	msleep(20);
}

static void t800_accdet_work(struct work_struct *work)
{
	struct t800_accdet *p =
		container_of(to_delayed_work(work), struct t800_accdet, work);
	unsigned int con14 = 0;
	unsigned int key;
	enum t800_jack_state state;

	if (p->state != T800_JACK_OUT && ++p->rearm_ticks >= 16) {
		p->rearm_ticks = 0;
		t800_accdet_rearm(p);
	}

	if (regmap_read(p->map, ACCDET_CON14, &con14)) {
		schedule_delayed_work(&p->work, msecs_to_jiffies(poll_ms));
		return;
	}

	key = con14 & 0xff;
	state = t800_con14_to_state(con14);

	if (key == p->last_key) {
		if (p->stable_count < 2)
			p->stable_count++;
	} else {
		p->last_key = key;
		p->stable_count = 0;
	}

	if (p->stable_count >= 2 && state != p->state) {
		p->state = state;
		t800_accdet_report(p);
	}

	schedule_delayed_work(&p->work, msecs_to_jiffies(poll_ms));
}

static ssize_t jack_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct t800_accdet *p = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", t800_jack_name(p->state));
}
static DEVICE_ATTR_RO(jack);

static struct attribute *t800_accdet_attrs[] = {
	&dev_attr_jack.attr,
	NULL,
};

static const struct attribute_group t800_accdet_group = {
	.attrs = t800_accdet_attrs,
};

static int t800_accdet_probe(struct platform_device *pdev)
{
	struct t800_accdet *p;
	unsigned int con14 = 0;
	int ret;

	p = devm_kzalloc(&pdev->dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->pdev = pdev;
	p->pmic = bus_find_device_by_name(&platform_bus_type, NULL,
					  "1000d000.pwrap");
	if (!p->pmic)
		return -ENODEV;

	p->map = dev_get_regmap(p->pmic, NULL);
	if (!p->map) {
		put_device(p->pmic);
		return -ENODEV;
	}

	regmap_read(p->map, ACCDET_CON01, &p->orig_con01);
	regmap_read(p->map, ACCDET_CON02, &p->orig_con02);
	regmap_read(p->map, ACCDET_CON24, &p->orig_con24);
	regmap_read(p->map, AUDENC_ANA_CON10, &p->orig_ana10);

	/* Mic bias low-power on; software mode with fast discharge. */
	regmap_update_bits(p->map, AUDENC_ANA_CON10,
			   ANA10_MICBIAS_LOWP, ANA10_MICBIAS_LOWP);
	regmap_update_bits(p->map, ACCDET_CON24, CON24_HWMODE, 0);
	regmap_update_bits(p->map, ACCDET_CON24,
			   CON24_FAST_DISCHARGE, CON24_FAST_DISCHARGE);
	/* PWM idle + software control + ACCDET enable. */
	regmap_update_bits(p->map, ACCDET_CON02,
			   CON02_PWM_IDLE | CON02_SWCTRL_EN,
			   CON02_PWM_IDLE | CON02_SWCTRL_EN);
	regmap_update_bits(p->map, ACCDET_CON01,
			   CON01_ENABLE, CON01_ENABLE);
	/* Sequence init pulse: 2 ms high, then low. */
	regmap_update_bits(p->map, ACCDET_CON01,
			   CON01_SEQ_INIT, CON01_SEQ_INIT);
	mdelay(2);
	regmap_update_bits(p->map, ACCDET_CON01, CON01_SEQ_INIT, 0);
	msleep(20);

	regmap_read(p->map, ACCDET_CON14, &con14);
	p->last_key = con14 & 0xff;
	p->stable_count = 2;
	p->state = t800_con14_to_state(con14);

	p->input = devm_input_allocate_device(&pdev->dev);
	if (!p->input) {
		ret = -ENOMEM;
		goto err_restore;
	}
	p->input->name = "t800-accdet";
	p->input->phys = "t800-accdet/input0";
	p->input->id.bustype = BUS_HOST;
	__set_bit(EV_SW, p->input->evbit);
	__set_bit(SW_HEADPHONE_INSERT, p->input->swbit);
	__set_bit(SW_MICROPHONE_INSERT, p->input->swbit);

	ret = input_register_device(p->input);
	if (ret)
		goto err_restore;

	platform_set_drvdata(pdev, p);

	ret = devm_device_add_group(&pdev->dev, &t800_accdet_group);
	if (ret)
		goto err_restore;

	input_report_switch(p->input, SW_HEADPHONE_INSERT,
			    p->state != T800_JACK_OUT);
	input_report_switch(p->input, SW_MICROPHONE_INSERT,
			    p->state == T800_JACK_HEADSET);
	input_sync(p->input);

	INIT_DELAYED_WORK(&p->work, t800_accdet_work);
	schedule_delayed_work(&p->work, msecs_to_jiffies(poll_ms));

	dev_info(&pdev->dev, "ready, initial jack %s (CON14=%04x)\n",
		 t800_jack_name(p->state), con14);
	return 0;

err_restore:
	regmap_write(p->map, AUDENC_ANA_CON10, p->orig_ana10);
	regmap_write(p->map, ACCDET_CON24, p->orig_con24);
	regmap_write(p->map, ACCDET_CON02, p->orig_con02);
	regmap_write(p->map, ACCDET_CON01, p->orig_con01);
	put_device(p->pmic);
	return ret;
}

static void t800_accdet_remove(struct platform_device *pdev)
{
	struct t800_accdet *p = platform_get_drvdata(pdev);

	if (!p)
		return;

	cancel_delayed_work_sync(&p->work);
	regmap_write(p->map, AUDENC_ANA_CON10, p->orig_ana10);
	regmap_write(p->map, ACCDET_CON24, p->orig_con24);
	regmap_write(p->map, ACCDET_CON02, p->orig_con02);
	regmap_write(p->map, ACCDET_CON01, p->orig_con01);
	put_device(p->pmic);
}

static struct platform_driver t800_accdet_driver = {
	.probe = t800_accdet_probe,
	.remove = t800_accdet_remove,
	.driver = {
		.name = "t800-accdet",
	},
};

static struct platform_device *t800_accdet_pdev;

static int __init t800_accdet_init(void)
{
	int ret;

	t800_accdet_pdev = platform_device_register_simple("t800-accdet", -1,
							   NULL, 0);
	if (IS_ERR(t800_accdet_pdev))
		return PTR_ERR(t800_accdet_pdev);

	ret = platform_driver_register(&t800_accdet_driver);
	if (ret) {
		platform_device_unregister(t800_accdet_pdev);
		return ret;
	}

	if (!t800_accdet_pdev->dev.driver) {
		platform_driver_unregister(&t800_accdet_driver);
		platform_device_unregister(t800_accdet_pdev);
		return -ENODEV;
	}

	return 0;
}

static void __exit t800_accdet_exit(void)
{
	platform_driver_unregister(&t800_accdet_driver);
	platform_device_unregister(t800_accdet_pdev);
}

module_init(t800_accdet_init);
module_exit(t800_accdet_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("T800 MT6358 ACCDET jack detection");
