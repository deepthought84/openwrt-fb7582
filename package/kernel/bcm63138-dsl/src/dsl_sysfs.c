// SPDX-License-Identifier: GPL-2.0-only
/*
 * sysfs control for normal operation (OpenWrt init script), on the platform device:
 *   boot   write 1: load firmware + boot PHY, 0: stop the PHY
 *   start  write <line>: send xdslCfg + 0x103 (ConnectionStart) for line 0/1
 *   stop   write <line>: ConnectionStop ({0x102, 0}) for line 0/1
 *   state  read: "booted <0|1> link <up|down> us <kbit/s> ds <kbit/s> status <count>"
 * The test-only knobs (raw commands, AFE PLL, line driver, status log, rings) stay in debugfs.
 */
#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/sysfs.h>
#include "bcm63138_dsl.h"

static ssize_t boot_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	struct bcm_dsl *d = dev_get_drvdata(dev);
	bool on;
	int ret = kstrtobool(buf, &on);

	if (ret)
		return ret;
	if (on)
		ret = bcm_dsl_boot(d);
	else
		bcm_dsl_stop(d);
	return ret ? ret : len;
}
static DEVICE_ATTR_WO(boot);

static ssize_t line_cmd(struct device *dev, const char *buf, size_t len, bool start)
{
	struct bcm_dsl *d = dev_get_drvdata(dev);
	unsigned int line;
	int ret = kstrtouint(buf, 0, &line);

	if (ret)
		return ret;
	if (line > 1)
		return -EINVAL;
	ret = start ? bcm_dsl_start_line(d, line) : bcm_dsl_stop_line(d, line);
	return ret ? ret : len;
}

static ssize_t start_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	return line_cmd(dev, buf, len, true);
}
static DEVICE_ATTR_WO(start);

static ssize_t stop_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t len)
{
	return line_cmd(dev, buf, len, false);
}
static DEVICE_ATTR_WO(stop);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct bcm_dsl *d = dev_get_drvdata(dev);

	return sysfs_emit(buf, "booted %d link %s us %u ds %u status %u\n", d->booted,
			  READ_ONCE(d->link_up) ? "up" : "down", d->rate_us, d->rate_ds, d->status_count);
}
static DEVICE_ATTR_RO(state);

static struct attribute *bcm_dsl_attrs[] = {
	&dev_attr_boot.attr,
	&dev_attr_start.attr,
	&dev_attr_stop.attr,
	&dev_attr_state.attr,
	NULL
};

static const struct attribute_group bcm_dsl_group = {
	.attrs = bcm_dsl_attrs,
};

int bcm_dsl_sysfs_init(struct bcm_dsl *d)
{
	return devm_device_add_group(d->dev, &bcm_dsl_group);
}
