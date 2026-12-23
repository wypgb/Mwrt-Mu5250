// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sitronix Capacitive Touchscreen Driver for U60 Pro (MU5250 / SDX75)
 *
 * Clean-room mainline Linux 7.3+ implementation using Sitronix 16-bit big-endian
 * I2C register protocol, Multi-Touch Type-B (320x480), Smart-Wake-Up (DT2W KEY_POWER),
 * and full userspace sysfs compatibility (sitronix_ts_i2c.0/{gesture,ts_suspend,
 * firmware_version,ts_pw_reset} and /sys/sitronix_ts_attrs/stmt).
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/sysfs.h>

#define SITRONIX_REG_FW_VERSION		0x0000
#define SITRONIX_REG_STATUS		0x0001
#define SITRONIX_REG_DEV_CTRL		0x0002
#define SITRONIX_REG_XY_RES		0x0005
#define SITRONIX_REG_MAX_TOUCHES	0x0009
#define SITRONIX_REG_FW_REVISION	0x000c
#define SITRONIX_REG_TOUCH_BASE		0x0010
#define SITRONIX_REG_MISC_CTRL		0x00f1
#define SITRONIX_REG_CHIP_ID		0x00f4

#define SITRONIX_DEV_CTRL_POWERDOWN	BIT(1)
#define SITRONIX_MISC_SWU_ENABLE	BIT(7)

#define SITRONIX_DEFAULT_MAX_X		320
#define SITRONIX_DEFAULT_MAX_Y		480
#define SITRONIX_DEFAULT_MAX_TOUCHES	5
#define SITRONIX_MAX_SUPPORTED_TOUCHES	10

struct sitronix_mu5250_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *rst_gpiod;
	struct gpio_desc *irq_gpiod;
	struct platform_device *compat_pdev;
	struct kobject *attrs_kobj;

	struct mutex lock;
	u16 max_x;
	u16 max_y;
	u8 max_touches;
	u8 chip_id;
	u8 fw_ver;
	u8 fw_rev[4];

	bool gesture_enabled;
	bool suspended;
	bool kernel_pm_suspended;
	bool irq_disabled;
	bool irq_wake_enabled;
	bool single_touch_test;
};

static struct sitronix_mu5250_ts *g_sitronix_ts;

static int sitronix_i2c_read(struct i2c_client *client, u16 reg, u8 *buf, size_t len)
{
	u8 addr[2] = { (u8)(reg >> 8), (u8)(reg & 0xff) };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = sizeof(addr),
			.buf = addr,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = (u16)len,
			.buf = buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return (ret < 0) ? ret : -EIO;
	return 0;
}

static int sitronix_i2c_write_u8(struct i2c_client *client, u16 reg, u8 val)
{
	u8 pkt[3] = { (u8)(reg >> 8), (u8)(reg & 0xff), val };
	int ret;

	ret = i2c_master_send(client, pkt, sizeof(pkt));
	if (ret != sizeof(pkt))
		return (ret < 0) ? ret : -EIO;
	return 0;
}

static void sitronix_hw_reset(struct sitronix_mu5250_ts *ts)
{
	if (!ts->rst_gpiod)
		return;

	gpiod_set_value_cansleep(ts->rst_gpiod, 0);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(ts->rst_gpiod, 1);
	msleep(100);
}

static int sitronix_set_powerdown(struct sitronix_mu5250_ts *ts, bool powerdown)
{
	u8 ctrl = 0;
	int ret;

	ret = sitronix_i2c_read(ts->client, SITRONIX_REG_DEV_CTRL, &ctrl, 1);
	if (ret < 0)
		return ret;

	if (powerdown)
		ctrl |= SITRONIX_DEV_CTRL_POWERDOWN;
	else
		ctrl &= ~SITRONIX_DEV_CTRL_POWERDOWN;

	return sitronix_i2c_write_u8(ts->client, SITRONIX_REG_DEV_CTRL, ctrl);
}

static int sitronix_set_smart_wake_up(struct sitronix_mu5250_ts *ts, bool enable)
{
	u8 misc = 0;
	int ret;

	ret = sitronix_i2c_read(ts->client, SITRONIX_REG_MISC_CTRL, &misc, 1);
	if (ret < 0)
		return ret;

	if (enable)
		misc |= SITRONIX_MISC_SWU_ENABLE;
	else
		misc &= ~SITRONIX_MISC_SWU_ENABLE;

	ret = sitronix_i2c_write_u8(ts->client, SITRONIX_REG_MISC_CTRL, misc);
	if (ret < 0)
		return ret;

	(void)sitronix_i2c_read(ts->client, SITRONIX_REG_MISC_CTRL, &misc, 1);
	return 0;
}

static unsigned int sitronix_swu_to_keycode(u8 gid)
{
	switch (gid) {
	case 0xb0: /* Double-tap / single-tap Smart Wake Up */
	case 0xb1:
		return KEY_POWER;
	case 0x63:
		return KEY_C;
	case 0x65:
		return KEY_E;
	case 0x6d:
		return KEY_M;
	case 0x6f:
		return KEY_O;
	case 0x73:
		return KEY_S;
	case 0x76:
		return KEY_V;
	case 0x77:
		return KEY_W;
	case 0x7a:
		return KEY_Z;
	case 0xc0:
	case 0xc5:
		return KEY_RIGHT;
	case 0xc1:
	case 0xc7:
		return KEY_LEFT;
	case 0xc2:
	case 0xc6:
	case 0xc8:
		return KEY_DOWN;
	case 0xc3:
	case 0xc4:
		return KEY_UP;
	default:
		return 0;
	}
}

static void sitronix_release_all_touches(struct sitronix_mu5250_ts *ts)
{
	int i;

	for (i = 0; i < ts->max_touches; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}
	input_mt_report_pointer_emulation(ts->input, false);
	input_sync(ts->input);
}

static irqreturn_t sitronix_irq_thread(int irq, void *data)
{
	struct sitronix_mu5250_ts *ts = data;
	u8 buf[5 + SITRONIX_MAX_SUPPORTED_TOUCHES * 7];
	size_t frame_len;
	int i, ret;

	mutex_lock(&ts->lock);

	frame_len = 5 + (size_t)ts->max_touches * 7;
	ret = sitronix_i2c_read(ts->client, SITRONIX_REG_TOUCH_BASE, buf, frame_len);
	if (ret < 0)
		goto out_unlock;

	if (ts->suspended) {
		if (ts->gesture_enabled) {
			unsigned int keycode = sitronix_swu_to_keycode(buf[2]);

			if (!keycode && buf[2] != 0)
				keycode = KEY_POWER;
			if (keycode) {
				pm_wakeup_dev_event(&ts->client->dev, 1500, true);
				input_report_key(ts->input, keycode, 1);
				input_sync(ts->input);
				input_report_key(ts->input, keycode, 0);
				input_sync(ts->input);
			}
		}
		goto out_unlock;
	}

	/* Bytes [4 .. 4 + max_touches*7 - 1]: 7-byte touch records */
	for (i = 0; i < ts->max_touches; i++) {
		const u8 *p = &buf[4 + i * 7];
		bool valid = (p[0] & 0x80) != 0;

		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, valid);
		if (valid) {
			u16 x = (((u16)(p[0] & 0x3f)) << 8) | p[1];
			u16 y = (((u16)(p[2] & 0x3f)) << 8) | p[3];

			if (x >= ts->max_x)
				x = ts->max_x - 1;
			if (y >= ts->max_y)
				y = ts->max_y - 1;

			input_report_abs(ts->input, ABS_MT_POSITION_X, x);
			input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
		}
	}

	input_mt_report_pointer_emulation(ts->input, false);
	input_sync(ts->input);

out_unlock:
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

static int sitronix_read_device_info(struct sitronix_mu5250_ts *ts)
{
	u8 res[4] = {};
	u8 touches = 0;
	int ret;

	ret = sitronix_i2c_read(ts->client, SITRONIX_REG_FW_VERSION, &ts->fw_ver, 1);
	if (ret < 0)
		return ret;

	ret = sitronix_i2c_read(ts->client, SITRONIX_REG_FW_REVISION, ts->fw_rev, 4);
	if (ret < 0)
		return ret;

	if (sitronix_i2c_read(ts->client, SITRONIX_REG_XY_RES, res, 4) == 0) {
		u16 rx = (((u16)(res[0] & 0x3f)) << 8) | res[1];
		u16 ry = (((u16)(res[2] & 0x3f)) << 8) | res[3];

		if (rx > 0 && ry > 0) {
			ts->max_x = rx;
			ts->max_y = ry;
		}
	}

	if (sitronix_i2c_read(ts->client, SITRONIX_REG_MAX_TOUCHES, &touches, 1) == 0 &&
	    touches >= 1 && touches <= SITRONIX_MAX_SUPPORTED_TOUCHES) {
		ts->max_touches = touches;
	}

	(void)sitronix_i2c_read(ts->client, SITRONIX_REG_CHIP_ID, &ts->chip_id, 1);
	return 0;
}

/* --- Child platform device attributes: sitronix_ts_i2c.0/{gesture,ts_suspend,...} --- */

static ssize_t gesture_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	return sysfs_emit(buf, "%d\n", (ts && ts->gesture_enabled) ? 1 : 0);
}

static ssize_t gesture_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;
	bool en;

	if (!ts || count == 0)
		return count;

	en = (buf[0] == '1' || buf[0] == 'Y' || buf[0] == 'y');

	mutex_lock(&ts->lock);
	ts->gesture_enabled = en;
	mutex_unlock(&ts->lock);

	return count;
}
static DEVICE_ATTR_RW(gesture);

static ssize_t ts_suspend_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	return sysfs_emit(buf, "%d\n", (ts && ts->suspended) ? 1 : 0);
}

static ssize_t ts_suspend_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	if (!ts || count == 0)
		return count;

	if (buf[0] == '1') {
		mutex_lock(&ts->lock);
		if (!ts->suspended) {
			sitronix_release_all_touches(ts);
			if (ts->gesture_enabled) {
				sitronix_set_smart_wake_up(ts, true);
				if (!ts->irq_wake_enabled &&
				    enable_irq_wake(ts->client->irq) == 0)
					ts->irq_wake_enabled = true;
			} else {
				if (!ts->irq_disabled) {
					disable_irq_nosync(ts->client->irq);
					ts->irq_disabled = true;
				}
				sitronix_set_powerdown(ts, true);
			}
			ts->suspended = true;
		}
		mutex_unlock(&ts->lock);
	} else if (buf[0] == '0') {
		mutex_lock(&ts->lock);
		if (ts->suspended) {
			if (ts->irq_wake_enabled) {
				disable_irq_wake(ts->client->irq);
				ts->irq_wake_enabled = false;
			}
			if (sitronix_set_smart_wake_up(ts, false) < 0 ||
			    sitronix_set_powerdown(ts, false) < 0) {
				sitronix_hw_reset(ts);
			}
			sitronix_release_all_touches(ts);
			if (ts->irq_disabled) {
				enable_irq(ts->client->irq);
				ts->irq_disabled = false;
			}
			ts->suspended = false;
		}
		mutex_unlock(&ts->lock);
	}

	return count;
}
static DEVICE_ATTR_RW(ts_suspend);

static ssize_t firmware_version_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	if (!ts)
		return sysfs_emit(buf, "0.0.0.0\n");

	return sysfs_emit(buf, "0x%02x (%u.%u.%u.%u)\n",
			  ts->fw_ver, ts->fw_rev[0], ts->fw_rev[1],
			  ts->fw_rev[2], ts->fw_rev[3]);
}
static DEVICE_ATTR_RO(firmware_version);

static ssize_t ts_pw_reset_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	if (!ts)
		return count;

	mutex_lock(&ts->lock);
	sitronix_hw_reset(ts);
	ts->suspended = false;
	mutex_unlock(&ts->lock);
	return count;
}
static DEVICE_ATTR_WO(ts_pw_reset);

static struct attribute *sitronix_compat_attrs[] = {
	&dev_attr_gesture.attr,
	&dev_attr_ts_suspend.attr,
	&dev_attr_firmware_version.attr,
	&dev_attr_ts_pw_reset.attr,
	NULL,
};

static const struct attribute_group sitronix_compat_group = {
	.attrs = sitronix_compat_attrs,
};

/* --- /sys/sitronix_ts_attrs/stmt --- */

static ssize_t stmt_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	return sysfs_emit(buf, "mt mode = %s\n",
			  (ts && ts->single_touch_test) ? "disable" : "enable");
}

static ssize_t stmt_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	struct sitronix_mu5250_ts *ts = g_sitronix_ts;

	if (ts && count > 0) {
		if (buf[0] == '1')
			ts->single_touch_test = false;
		else if (buf[0] == '0')
			ts->single_touch_test = true;
	}
	return count;
}

static struct kobj_attribute sitronix_stmt_attr = __ATTR_RW(stmt);

static struct attribute *sitronix_root_attrs[] = {
	&sitronix_stmt_attr.attr,
	NULL,
};

static const struct attribute_group sitronix_root_group = {
	.attrs = sitronix_root_attrs,
};

/*
 * Create legacy Stock 5.15 platform sysfs path aliases under /sys/devices/platform/
 * so userspace binaries referencing /sys/devices/platform/soc/9c0000.qcom,qupv3_0_geni_se/...
 * or /sys/devices/platform/soc/a600000.ssusb/... resolve seamlessly on mainline soc@0.
 */
static void sitronix_setup_platform_compat_links(struct device *i2c_dev)
{
	struct device *qup_dev = NULL;
	struct device *soc_dev = NULL;
	struct device *usb_dev;
	int ret;

	/* i2c_dev = 1-0055 -> adapter (i2c-1) -> 994000.i2c -> 9c0000.geniqup -> soc@0 */
	if (i2c_dev->parent && i2c_dev->parent->parent && i2c_dev->parent->parent->parent) {
		qup_dev = i2c_dev->parent->parent->parent;
		soc_dev = qup_dev->parent;
	}

	if (soc_dev && soc_dev->parent && strcmp(dev_name(soc_dev), "soc@0") == 0) {
		ret = sysfs_create_link(&soc_dev->parent->kobj, &soc_dev->kobj, "soc");
		if (ret && ret != -EEXIST)
			dev_dbg(i2c_dev, "compat link soc skipped: %d\n", ret);
	}

	if (soc_dev && qup_dev && strcmp(dev_name(qup_dev), "9c0000.geniqup") == 0) {
		ret = sysfs_create_link(&soc_dev->kobj, &qup_dev->kobj,
					"9c0000.qcom,qupv3_0_geni_se");
		if (ret && ret != -EEXIST)
			dev_dbg(i2c_dev, "compat link qupv3 skipped: %d\n", ret);
	}

	if (soc_dev) {
		usb_dev = bus_find_device_by_name(&platform_bus_type, NULL, "a600000.dwc3");
		if (!usb_dev)
			usb_dev = bus_find_device_by_name(&platform_bus_type, NULL, "a600000.usb");
		if (usb_dev) {
			ret = sysfs_create_link(&soc_dev->kobj, &usb_dev->kobj,
						"a600000.ssusb");
			if (ret && ret != -EEXIST)
				dev_dbg(i2c_dev, "compat link ssusb skipped: %d\n", ret);
			put_device(usb_dev);
		}
	}
}

static int sitronix_mu5250_probe(struct i2c_client *client)
{
	static const unsigned int swu_keys[] = {
		KEY_POWER, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
		KEY_C, KEY_E, KEY_M, KEY_O, KEY_S, KEY_V, KEY_W, KEY_Z,
	};
	struct device *dev = &client->dev;
	struct sitronix_mu5250_ts *ts;
	int i, irq, ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EIO;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	ts->max_x = SITRONIX_DEFAULT_MAX_X;
	ts->max_y = SITRONIX_DEFAULT_MAX_Y;
	ts->max_touches = SITRONIX_DEFAULT_MAX_TOUCHES;
	mutex_init(&ts->lock);
	i2c_set_clientdata(client, ts);

	ts->rst_gpiod = devm_gpiod_get_optional(dev, "rst", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->rst_gpiod))
		return dev_err_probe(dev, PTR_ERR(ts->rst_gpiod), "failed to get rst-gpio\n");

	ts->irq_gpiod = devm_gpiod_get_optional(dev, "irq", GPIOD_IN);
	if (IS_ERR(ts->irq_gpiod))
		return dev_err_probe(dev, PTR_ERR(ts->irq_gpiod), "failed to get irq-gpio\n");

	irq = client->irq;
	if (irq <= 0 && ts->irq_gpiod)
		irq = gpiod_to_irq(ts->irq_gpiod);
	if (irq <= 0)
		return dev_err_probe(dev, -EINVAL, "no valid touchscreen IRQ\n");
	client->irq = irq;

	sitronix_hw_reset(ts);

	ret = sitronix_read_device_info(ts);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to communicate with Sitronix touch IC\n");

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "sitronix_ts_i2c";
	ts->input->id.bustype = BUS_I2C;
	ts->input->dev.parent = dev;

	__set_bit(INPUT_PROP_DIRECT, ts->input->propbit);
	input_set_abs_params(ts->input, ABS_X, 0, ts->max_x - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_Y, 0, ts->max_y - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, ts->max_x - 1, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, ts->max_y - 1, 0, 0);

	ret = input_mt_init_slots(ts->input, ts->max_touches,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(swu_keys); i++)
		input_set_capability(ts->input, EV_KEY, swu_keys[i]);

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	device_init_wakeup(dev, true);
	g_sitronix_ts = ts;

	/* Register sitronix_ts_i2c.0 child platform device for sysfs ABI parity */
	ts->compat_pdev = platform_device_register_resndata(dev, "sitronix_ts_i2c",
							    0, NULL, 0, NULL, 0);
	if (!IS_ERR(ts->compat_pdev)) {
		ret = sysfs_create_group(&ts->compat_pdev->dev.kobj, &sitronix_compat_group);
		if (ret)
			dev_warn(dev, "failed to create sitronix_ts_i2c.0 sysfs group: %d\n", ret);
	} else {
		ts->compat_pdev = NULL;
	}

	/* Register /sys/sitronix_ts_attrs/stmt */
	ts->attrs_kobj = kobject_create_and_add("sitronix_ts_attrs", NULL);
	if (ts->attrs_kobj) {
		ret = sysfs_create_group(ts->attrs_kobj, &sitronix_root_group);
		if (ret)
			dev_warn(dev, "failed to create /sys/sitronix_ts_attrs/stmt: %d\n", ret);
	}

	sitronix_setup_platform_compat_links(dev);
	devm_device_init_wakeup(dev);

	ret = devm_request_threaded_irq(dev, client->irq, NULL, sitronix_irq_thread,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					"sitronix_ts_i2c", ts);
	if (ret)
		goto err_cleanup_sysfs;

	dev_info(dev, "Sitronix TS ready: %ux%u, max_touches=%u, chip=0x%02x, fw=0x%02x (%u.%u.%u.%u)\n",
		 ts->max_x, ts->max_y, ts->max_touches, ts->chip_id, ts->fw_ver,
		 ts->fw_rev[0], ts->fw_rev[1], ts->fw_rev[2], ts->fw_rev[3]);
	return 0;

err_cleanup_sysfs:
	if (ts->attrs_kobj) {
		sysfs_remove_group(ts->attrs_kobj, &sitronix_root_group);
		kobject_put(ts->attrs_kobj);
		ts->attrs_kobj = NULL;
	}
	if (ts->compat_pdev) {
		sysfs_remove_group(&ts->compat_pdev->dev.kobj, &sitronix_compat_group);
		platform_device_unregister(ts->compat_pdev);
		ts->compat_pdev = NULL;
	}
	g_sitronix_ts = NULL;
	return ret;
}

static void sitronix_mu5250_remove(struct i2c_client *client)
{
	struct sitronix_mu5250_ts *ts = i2c_get_clientdata(client);

	if (!ts)
		return;

	if (ts->irq_wake_enabled)
		disable_irq_wake(client->irq);

	if (ts->attrs_kobj) {
		sysfs_remove_group(ts->attrs_kobj, &sitronix_root_group);
		kobject_put(ts->attrs_kobj);
	}
	if (ts->compat_pdev) {
		sysfs_remove_group(&ts->compat_pdev->dev.kobj, &sitronix_compat_group);
		platform_device_unregister(ts->compat_pdev);
	}
	g_sitronix_ts = NULL;
}

static int sitronix_mu5250_pm_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct sitronix_mu5250_ts *ts = i2c_get_clientdata(client);

	if (!ts)
		return 0;

	mutex_lock(&ts->lock);
	if (!ts->suspended) {
		sitronix_release_all_touches(ts);
		if (ts->gesture_enabled) {
			sitronix_set_smart_wake_up(ts, true);
			if (!ts->irq_wake_enabled &&
			    enable_irq_wake(client->irq) == 0)
				ts->irq_wake_enabled = true;
		} else {
			if (!ts->irq_disabled) {
				disable_irq_nosync(client->irq);
				ts->irq_disabled = true;
			}
			sitronix_set_powerdown(ts, true);
		}
		ts->suspended = true;
		ts->kernel_pm_suspended = true;
	} else if (ts->gesture_enabled && !ts->irq_wake_enabled) {
		if (enable_irq_wake(client->irq) == 0)
			ts->irq_wake_enabled = true;
	}
	mutex_unlock(&ts->lock);
	return 0;
}

static int sitronix_mu5250_pm_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct sitronix_mu5250_ts *ts = i2c_get_clientdata(client);

	if (!ts)
		return 0;

	mutex_lock(&ts->lock);
	if (ts->kernel_pm_suspended) {
		if (ts->irq_wake_enabled) {
			disable_irq_wake(client->irq);
			ts->irq_wake_enabled = false;
		}
		if (sitronix_set_smart_wake_up(ts, false) < 0 ||
		    sitronix_set_powerdown(ts, false) < 0) {
			sitronix_hw_reset(ts);
		}
		sitronix_release_all_touches(ts);
		if (ts->irq_disabled) {
			enable_irq(client->irq);
			ts->irq_disabled = false;
		}
		ts->suspended = false;
		ts->kernel_pm_suspended = false;
	}
	mutex_unlock(&ts->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sitronix_mu5250_pm_ops,
				sitronix_mu5250_pm_suspend,
				sitronix_mu5250_pm_resume);

static const struct of_device_id sitronix_mu5250_of_match[] = {
	{ .compatible = "zte,mu5250-sitronix-ts" },
	{ .compatible = "sitronix_ts" },
	{ }
};
MODULE_DEVICE_TABLE(of, sitronix_mu5250_of_match);

static const struct i2c_device_id sitronix_mu5250_id[] = {
	{ "sitronix_ts_i2c" },
	{ "sitronix_ts" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sitronix_mu5250_id);

static struct i2c_driver sitronix_mu5250_driver = {
	.driver = {
		.name = "sitronix_ts_i2c",
		.of_match_table = sitronix_mu5250_of_match,
		.pm = pm_sleep_ptr(&sitronix_mu5250_pm_ops),
	},
	.probe = sitronix_mu5250_probe,
	.remove = sitronix_mu5250_remove,
	.id_table = sitronix_mu5250_id,
};
module_i2c_driver(sitronix_mu5250_driver);

MODULE_DESCRIPTION("Sitronix I2C Touchscreen Driver for U60 Pro (MU5250)");
MODULE_LICENSE("GPL");
