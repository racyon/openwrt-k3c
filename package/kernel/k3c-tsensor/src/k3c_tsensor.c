// SPDX-License-Identifier: GPL-2.0
/*
 * The two on-chip temperature sensors of the GRX350, as hwmon "grx350_soc".
 *
 * Register sequence and conversion are those of the stock ltq_temp.ko (GRX500
 * path), checked on a K3C on 2026-12-25 with a one shot module. The block of
 * 12 bytes at 0x16080100 sits inside the chiptop syscon; it is mapped here
 * without claiming the syscon region. Accesses are native endian.
 *
 * Read only. No thermal zone, no trip points, no action: the limit of the chip
 * is not known.
 */
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>

#define TS_OFFSET	0x100		/* from the start of the chiptop block */
#define TS_SIZE		0x0c
#define TS_CFG		0x0
#define TS_STAT		0x4
#define TS_START	BIT(0)
#define TS_CHAN		GENMASK(10, 8)
#define TS_PD		BIT(11)
#define TS_VALID	BIT(31)
#define TS_RAW		GENMASK(11, 0)
#define TS_CHANNELS	2
#define TS_POLL_US	100
#define TS_POLLS	1000		/* about 100 ms, seen: 2 to 4 */

struct k3c_ts {
	void __iomem *base;
	struct mutex lock;	/* one conversion at a time */
};

static struct platform_device *k3c_ts_pdev;

static int k3c_ts_convert_once(struct k3c_ts *ts, int channel, u32 *raw)
{
	u32 cfg, stat = 0;
	int i;

	lockdep_assert_held(&ts->lock);

	cfg = __raw_readl(ts->base + TS_CFG);
	__raw_writel((cfg & ~TS_CHAN) | ((channel << 8) & TS_CHAN),
		     ts->base + TS_CFG);
	cfg = __raw_readl(ts->base + TS_CFG);
	__raw_writel((cfg & ~TS_PD) | TS_START, ts->base + TS_CFG);

	for (i = 0; i < TS_POLLS; i++) {
		usleep_range(TS_POLL_US, TS_POLL_US * 2);
		stat = __raw_readl(ts->base + TS_STAT);
		if (stat & TS_VALID)
			break;
	}

	cfg = __raw_readl(ts->base + TS_CFG);
	__raw_writel((cfg & ~TS_START) | TS_PD, ts->base + TS_CFG);

	if (!(stat & TS_VALID))
		return -ETIMEDOUT;
	*raw = stat & TS_RAW;
	return 0;
}

/*
 * Now and then a conversion gives no reading; once in some ten thousand was
 * reported for the same sensor in a DrayTek Vigor166 (grische/linux pull 3).
 * It is powered down after each one, so a second try starts afresh.
 */
static int k3c_ts_convert(struct k3c_ts *ts, int channel, u32 *raw)
{
	int ret = k3c_ts_convert_once(ts, channel, raw);

	if (ret == -ETIMEDOUT)
		ret = k3c_ts_convert_once(ts, channel, raw);
	return ret;
}

static long k3c_ts_millicelsius(u32 raw)
{
	s64 x = 3800 - (s64)raw;
	s64 t = -40000000LL + x * 435356 + x * 360 * ((s64)raw - 3421) + 1;

	return div_s64(t, 1000);
}

static umode_t k3c_ts_is_visible(const void *data, enum hwmon_sensor_types type,
				 u32 attr, int channel)
{
	return 0444;
}

static int k3c_ts_read(struct device *dev, enum hwmon_sensor_types type,
		       u32 attr, int channel, long *val)
{
	struct k3c_ts *ts = dev_get_drvdata(dev);
	u32 raw;
	int ret;

	if (type != hwmon_temp || attr != hwmon_temp_input)
		return -EOPNOTSUPP;

	mutex_lock(&ts->lock);
	ret = k3c_ts_convert(ts, channel, &raw);
	mutex_unlock(&ts->lock);
	if (ret)
		return ret;

	*val = k3c_ts_millicelsius(raw);
	return 0;
}

static int k3c_ts_read_string(struct device *dev, enum hwmon_sensor_types type,
			      u32 attr, int channel, const char **str)
{
	static const char * const label[TS_CHANNELS] = { "soc0", "soc1" };

	*str = label[channel];
	return 0;
}

static const struct hwmon_ops k3c_ts_ops = {
	.is_visible = k3c_ts_is_visible,
	.read = k3c_ts_read,
	.read_string = k3c_ts_read_string,
};

static const struct hwmon_channel_info * const k3c_ts_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	NULL
};

static const struct hwmon_chip_info k3c_ts_chip = {
	.ops = &k3c_ts_ops,
	.info = k3c_ts_info,
};

static int k3c_ts_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct resource res;
	struct device *hwmon;
	struct k3c_ts *ts;
	u32 raw;
	int ret, ch;

	np = of_find_compatible_node(NULL, NULL, "intel,grx500-chiptop");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ret;
	if (resource_size(&res) < TS_OFFSET + TS_SIZE)
		return -EINVAL;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	mutex_init(&ts->lock);
	/* not devm_ioremap_resource: the syscon owns the region */
	ts->base = devm_ioremap(dev, res.start + TS_OFFSET, TS_SIZE);
	if (!ts->base)
		return -ENOMEM;

	/*
	 * The first conversion after boot was seen to give a bogus low value:
	 * throw one away for each channel.
	 */
	mutex_lock(&ts->lock);
	for (ch = 0; ch < TS_CHANNELS; ch++) {
		ret = k3c_ts_convert(ts, ch, &raw);
		if (ret)
			break;
	}
	mutex_unlock(&ts->lock);
	if (ret) {
		dev_warn(dev, "no conversion, sensors not registered\n");
		return ret;
	}

	hwmon = devm_hwmon_device_register_with_info(dev, "grx350_soc", ts,
						     &k3c_ts_chip, NULL);
	return PTR_ERR_OR_ZERO(hwmon);
}

static struct platform_driver k3c_ts_driver = {
	.probe = k3c_ts_probe,
	.driver = {
		.name = "k3c-tsensor",
	},
};

static int __init k3c_ts_init(void)
{
	int ret;

	/* the address and the sequence are known for this board only */
	if (!of_machine_is_compatible("phicomm,k3c"))
		return -ENODEV;

	ret = platform_driver_register(&k3c_ts_driver);
	if (ret)
		return ret;
	k3c_ts_pdev = platform_device_register_simple("k3c-tsensor", -1,
						      NULL, 0);
	if (IS_ERR(k3c_ts_pdev)) {
		platform_driver_unregister(&k3c_ts_driver);
		return PTR_ERR(k3c_ts_pdev);
	}
	return 0;
}

static void __exit k3c_ts_exit(void)
{
	platform_device_unregister(k3c_ts_pdev);
	platform_driver_unregister(&k3c_ts_driver);
}

module_init(k3c_ts_init);
module_exit(k3c_ts_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GRX350 on-chip temperature sensors (Phicomm K3C)");
