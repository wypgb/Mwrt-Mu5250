// SPDX-License-Identifier: GPL-2.0-only
/*
 * Awinic AW9523B 6-string Constant-Current LCD Backlight Driver
 * for U60 Pro (MU5250 / Qualcomm SDX75)
 *
 * Exposes /sys/class/leds/led:lcd (max_brightness = 255) driving the
 * 6 parallel LED strings on P0_0, P0_1, P1_0, P1_1, P1_2, P1_3
 * (DIM registers 0x24, 0x25, 0x20, 0x21, 0x22, 0x23) with GCR ISEL = 2.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/property.h>

#define AW9523B_REG_CFG_P0		0x04
#define AW9523B_REG_CFG_P1		0x05
#define AW9523B_REG_CHIP_ID		0x10
#define AW9523B_REG_GCR			0x11
#define AW9523B_REG_LED_MODE_P0		0x12
#define AW9523B_REG_LED_MODE_P1		0x13
#define AW9523B_REG_SW_RSTN		0x7f

#define AW9523B_CHIP_ID_VAL		0x23

/* U60 Pro 6-string LCD backlight DIM registers (pins 0, 1, 8, 9, 10, 11) */
static const u8 mu5250_dim_regs[] = {
	0x24, /* P0_0 */
	0x25, /* P0_1 */
	0x20, /* P1_0 */
	0x21, /* P1_1 */
	0x22, /* P1_2 */
	0x23, /* P1_3 */
};

static const u8 mu5250_low_lut[6] = {
	0x00, 0x10, 0x20, 0x40, 0x80, 0xff
};

struct aw9523b_bl {
	struct i2c_client *client;
	struct gpio_desc *pwr_gpiod;
	struct gpio_desc *shdn_gpiod;
	struct led_classdev cdev;
	struct mutex lock;
	u32 isel_range;
	u8 saved_level;
	bool pwr_on;
	bool chip_ready;
};

static int aw9523b_write_reg(struct i2c_client *client, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(client, reg, val);
}

static int aw9523b_hw_init(struct aw9523b_bl *bl)
{
	struct i2c_client *client = bl->client;
	int id, ret;

	if (bl->pwr_gpiod && !bl->pwr_on) {
		gpiod_set_value_cansleep(bl->pwr_gpiod, 1);
		bl->pwr_on = true;
		msleep(25);
	}
	/*
	 * Only pulse AW9523B SHDN if chip is not already responding on I2C (e.g. cold
	 * resume after suspend), so bootloader backlight stays completely flicker-free!
	 */
	id = i2c_smbus_read_byte_data(client, AW9523B_REG_CHIP_ID);
	if (id != AW9523B_CHIP_ID_VAL && bl->shdn_gpiod) {
		gpiod_set_value_cansleep(bl->shdn_gpiod, 0);
		usleep_range(2000, 3000);
		gpiod_set_value_cansleep(bl->shdn_gpiod, 1);
		usleep_range(5000, 6000);
		id = i2c_smbus_read_byte_data(client, AW9523B_REG_CHIP_ID);
	}
	if (id < 0)
		return id;
	if (id != AW9523B_CHIP_ID_VAL) {
		dev_warn(&client->dev, "unexpected chip ID 0x%02x (expected 0x23)\n", id);
	}

	/* Configure GCR Imax range (bits [1:0] = isel_range, default 2 = Imax * 2/4) */
	ret = aw9523b_write_reg(client, AW9523B_REG_GCR, bl->isel_range & 0x03);
	if (ret < 0)
		return ret;

	/* Configure P0_0..P0_1 and P1_0..P1_3 into LED constant-current mode (bit = 0) */
	ret = aw9523b_write_reg(client, AW9523B_REG_LED_MODE_P0, 0xfc);
	if (ret < 0)
		return ret;
	ret = aw9523b_write_reg(client, AW9523B_REG_LED_MODE_P1, 0xf0);
	if (ret < 0)
		return ret;

	ret = aw9523b_write_reg(client, AW9523B_REG_CFG_P0, 0xff);
	if (ret < 0)
		return ret;
	ret = aw9523b_write_reg(client, AW9523B_REG_CFG_P1, 0xff);
	if (ret < 0)
		return ret;

	bl->chip_ready = true;
	return 0;
}

static int aw9523b_bl_set_Locked(struct aw9523b_bl *bl, u8 level)
{
	u8 dim = (level < 6) ? mu5250_low_lut[level] : level;
	int i, ret;

	if (!bl->chip_ready) {
		ret = aw9523b_hw_init(bl);
		if (ret < 0)
			return ret;
	}

	for (i = 0; i < ARRAY_SIZE(mu5250_dim_regs); i++) {
		ret = aw9523b_write_reg(bl->client, mu5250_dim_regs[i], dim);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int aw9523b_bl_brightness_set(struct led_classdev *cdev,
				     enum led_brightness brightness)
{
	struct aw9523b_bl *bl = container_of(cdev, struct aw9523b_bl, cdev);
	u8 val = (brightness > 255) ? 255 : (u8)brightness;
	int ret;

	mutex_lock(&bl->lock);
	ret = aw9523b_bl_set_Locked(bl, val);
	mutex_unlock(&bl->lock);

	return ret;
}

static int aw9523b_bl_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct aw9523b_bl *bl;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EIO;

	bl = devm_kzalloc(dev, sizeof(*bl), GFP_KERNEL);
	if (!bl)
		return -ENOMEM;

	bl->client = client;
	mutex_init(&bl->lock);
	i2c_set_clientdata(client, bl);

	bl->isel_range = 2;
	device_property_read_u32(dev, "isel-range", &bl->isel_range);

	bl->pwr_gpiod = devm_gpiod_get_optional(dev, "pwr", GPIOD_OUT_HIGH);
	if (IS_ERR(bl->pwr_gpiod))
		return dev_err_probe(dev, PTR_ERR(bl->pwr_gpiod), "failed to get pwr-gpio\n");
	if (bl->pwr_gpiod)
		bl->pwr_on = true;

	bl->shdn_gpiod = devm_gpiod_get_optional(dev, "shdn", GPIOD_OUT_HIGH);
	if (IS_ERR(bl->shdn_gpiod))
		return dev_err_probe(dev, PTR_ERR(bl->shdn_gpiod), "failed to get shdn-gpio\n");

	ret = aw9523b_hw_init(bl);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to initialize AW9523B backlight\n");

	/* Default boot brightness = 160 so screen is visible immediately */
	ret = aw9523b_bl_set_Locked(bl, 160);
	if (ret < 0)
		return ret;

	bl->cdev.name = "led:lcd";
	bl->cdev.brightness = 160;
	bl->cdev.max_brightness = 255;
	bl->cdev.brightness_set_blocking = aw9523b_bl_brightness_set;

	ret = devm_led_classdev_register(dev, &bl->cdev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to register led:lcd\n");

	dev_info(dev, "AW9523B 6-string LCD backlight registered (/sys/class/leds/led:lcd, isel=%u)\n",
		 bl->isel_range);
	return 0;
}

static void aw9523b_bl_shutdown(struct i2c_client *client)
{
	struct aw9523b_bl *bl = i2c_get_clientdata(client);

	if (!bl)
		return;
	mutex_lock(&bl->lock);
	aw9523b_bl_set_Locked(bl, 0);
	mutex_unlock(&bl->lock);
}

static int aw9523b_bl_pm_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct aw9523b_bl *bl = i2c_get_clientdata(client);

	if (!bl)
		return 0;

	mutex_lock(&bl->lock);
	bl->saved_level = (bl->cdev.brightness > 255) ? 255 : (u8)bl->cdev.brightness;
	if (bl->chip_ready)
		(void)aw9523b_bl_set_Locked(bl, 0);
	if (bl->shdn_gpiod)
		gpiod_set_value_cansleep(bl->shdn_gpiod, 0);
	if (bl->pwr_gpiod) {
		gpiod_set_value_cansleep(bl->pwr_gpiod, 0);
		bl->pwr_on = false;
	}
	bl->chip_ready = false;
	mutex_unlock(&bl->lock);
	return 0;
}

static int aw9523b_bl_pm_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct aw9523b_bl *bl = i2c_get_clientdata(client);

	if (!bl)
		return 0;

	mutex_lock(&bl->lock);
	if (bl->saved_level > 0)
		(void)aw9523b_bl_set_Locked(bl, bl->saved_level);
	mutex_unlock(&bl->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(aw9523b_bl_pm_ops,
				aw9523b_bl_pm_suspend,
				aw9523b_bl_pm_resume);

static const struct of_device_id aw9523b_bl_of_match[] = {
	{ .compatible = "zte,mu5250-aw9523b" },
	{ .compatible = "aw9523b" },
	{ }
};
MODULE_DEVICE_TABLE(of, aw9523b_bl_of_match);

static const struct i2c_device_id aw9523b_bl_id[] = {
	{ "aw9523b" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, aw9523b_bl_id);

static struct i2c_driver aw9523b_bl_driver = {
	.driver = {
		.name = "aw9523b-lcd-bl",
		.of_match_table = aw9523b_bl_of_match,
		.pm = pm_sleep_ptr(&aw9523b_bl_pm_ops),
	},
	.probe = aw9523b_bl_probe,
	.shutdown = aw9523b_bl_shutdown,
	.id_table = aw9523b_bl_id,
};
module_i2c_driver(aw9523b_bl_driver);

MODULE_DESCRIPTION("AW9523B LCD Backlight Driver for U60 Pro (MU5250)");
MODULE_LICENSE("GPL");
