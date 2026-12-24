// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SDX75 QPIC LCDC + ST77926 320x480 RGB565 DRM/KMS Display Driver
 * for U60 Pro (MU5250)
 *
 * Forward-ported to Linux 7.3+ DRM/KMS + mainline bam_dma engine (&qpic_bam pipe 8)
 * with exact ST77926 QPIC SPI-LCDC configuration reverse-engineered from MU5250.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/gpio/consumer.h>
#include <linux/io.h>
#include <linux/iosys-map.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/scatterlist.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>

bool qpic_display_is_panel_on(void);
void qpic_display_lcd_pwr_cycle(void);
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>

/* QPIC LCDC register offsets relative to QPIC base (0x01c98000) */
#define QPIC_REG_LCDC_CTRL			0x22000
#define QPIC_REG_LCDC_CMD_DATA_INDEX		0x22004
#define QPIC_REG_LCDC_IRQ_EN			0x22008
#define QPIC_REG_LCDC_IRQ_STTS			0x2200c
#define QPIC_REG_LCDC_IRQ_CLR			0x22010
#define QPIC_REG_LCDC_RESET			0x22014
#define QPIC_REG_LCDC_CMD_DATA_CYCLE_CNT	0x22018
#define QPIC_REG_LCDC_CFG0			0x22020
#define QPIC_REG_LCDC_CFG1			0x22024
#define QPIC_REG_LCDC_CFG2			0x22028
#define QPIC_REG_LCDC_PIN_RESET			0x22030
#define QPIC_REG_LCDC_STTS			0x2201c
#define QPIC_REG_LCDC_FIFO_SOF			0x22100
#define QPIC_REG_LCDC_FIFO_DATA_PORT0		0x22140
#define QPIC_REG_LCDC_FIFO_EOF			0x22180
#define QPIC_REG_LCD_DEVICE_CMD0		0x23000

/* SDX75 TLMM EBI2_BOOT_SELECT physical address (0x0f100000 + 0x98028) */
#define SDX75_TLMM_EBI2_BOOT_SELECT_PHYS	0x0f198028
#define SDX75_EBI2_BOOT_SELECT_BIT		BIT(1)

/* ST77926 320x480 16bpp QPIC SPI-LCDC constants */
#define ST77926_WIDTH				320
#define ST77926_HEIGHT				480
#define ST77926_BPP				16
#define ST77926_FRAME_BYTES			(ST77926_WIDTH * ST77926_HEIGHT * 2)
#define QPIC_CORE_CLK_HZ			100000000UL

#define QPIC_CFG0_ST77926_16BPP			0x08208504U
#define QPIC_CFG2_MASK_16BPP			0xffc70fffU
#define QPIC_CFG2_VAL_16BPP			0x00100000U

#define MIPI_CMD_CASET				0x2a
#define MIPI_CMD_RASET				0x2b
#define MIPI_CMD_RAMWR				0x2c
#define MIPI_CMD_DISPOFF			0x28

struct st77926_init_cmd {
	u8 cmd;
	u8 len;
	u8 delay_ms;
	u8 data[16];
};

/* Exact 60-step ST77926 init table extracted from MU5250 st77926_on() */
static const struct st77926_init_cmd st77926_init_seq[] = {
	{ 0xf1,  1,   0, { 0x00 } },
	{ 0x60,  3,   0, { 0x00, 0x00, 0x00 } },
	{ 0x65,  1,   0, { 0x80 } },
	{ 0x79,  1,   0, { 0x06 } },
	{ 0x7b,  3,   0, { 0x00, 0x08, 0x08 } },
	{ 0x80, 11,   0, { 0x55, 0x62, 0x2f, 0x17, 0xf0, 0x52, 0x70, 0xd2, 0x52, 0x62, 0xea } },
	{ 0x81,  4,   0, { 0x26, 0x52, 0x72, 0x27 } },
	{ 0x84,  2,   0, { 0x92, 0x25 } },
	{ 0x87,  6,   0, { 0x10, 0x10, 0x58, 0x00, 0x02, 0x3a } },
	{ 0x88, 15,   0, { 0x00, 0x00, 0x2c, 0x10, 0x04, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x06 } },
	{ 0x89,  3,   0, { 0x00, 0x00, 0x00 } },
	{ 0x8a, 11,   0, { 0x13, 0x00, 0x2c, 0x00, 0x00, 0x2c, 0x10, 0x10, 0x00, 0x3e, 0x19 } },
	{ 0x8b,  9,   0, { 0x15, 0xb1, 0xb1, 0x44, 0x96, 0x2c, 0x10, 0x97, 0x8e } },
	{ 0x8c, 13,   0, { 0x1d, 0xb1, 0xb1, 0x44, 0x96, 0x2c, 0x10, 0x50, 0x0f, 0x01, 0xc5, 0x12, 0x09 } },
	{ 0x8d,  1,   0, { 0x0c } },
	{ 0x8e,  6,   0, { 0x33, 0x01, 0x0c, 0x13, 0x01, 0x01 } },
	{ 0xb3,  2,   0, { 0x00, 0x30 } },
	{ 0xf1,  1,   0, { 0x00 } },
	{ 0x71,  1,   0, { 0xd0 } },
	{ 0x66,  2,   0, { 0x02, 0x3f } },
	{ 0xbe,  3,   0, { 0x26, 0x00, 0x9d } },
	{ 0x70, 12,   0, { 0x01, 0xa0, 0x11, 0x40, 0xe0, 0x00, 0x11, 0x69, 0x11, 0x00, 0x00, 0x1a } },
	{ 0x90,  9,   0, { 0x04, 0x04, 0x55, 0x74, 0x00, 0x40, 0x43, 0x27, 0x27 } },
	{ 0x91,  9,   0, { 0x04, 0x04, 0x55, 0x75, 0x00, 0x40, 0x42, 0x27, 0x27 } },
	{ 0x92, 10,   0, { 0x04, 0x44, 0x55, 0xc0, 0x06, 0x00, 0x07, 0x05, 0x90, 0x27 } },
	{ 0x93, 10,   0, { 0x04, 0x43, 0x11, 0x00, 0x00, 0x00, 0x00, 0x05, 0x90, 0x27 } },
	{ 0x94,  6,   0, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } },
	{ 0x95,  5,   0, { 0x96, 0x16, 0x00, 0x00, 0xff } },
	{ 0x96, 12,   0, { 0x44, 0x53, 0x03, 0x12, 0x23, 0x24, 0x06, 0x05, 0x94, 0x27, 0x00, 0x44 } },
	{ 0x97, 12,   0, { 0x44, 0x53, 0x47, 0x56, 0x20, 0x20, 0x02, 0x01, 0x94, 0x27, 0x00, 0x44 } },
	{ 0xba,  5,   0, { 0x55, 0x94, 0x2d, 0x94, 0x27 } },
	{ 0x9a,  7,   0, { 0x40, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00 } },
	{ 0x9b,  7,   0, { 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x00 } },
	{ 0x9c, 13,   0, { 0x5c, 0x12, 0x00, 0x00, 0x10, 0x12, 0x00, 0x00, 0x10, 0x02, 0x00, 0x00, 0x00 } },
	{ 0x9d,  8,   0, { 0x8a, 0x51, 0x00, 0x00, 0x00, 0x80, 0x1e, 0x01 } },
	{ 0x9e,  7,   0, { 0x51, 0x00, 0x00, 0x00, 0x80, 0x1e, 0x01 } },
	{ 0xb4, 12,   0, { 0x1d, 0x1c, 0x1e, 0x0b, 0x14, 0x02, 0x13, 0x09, 0x1e, 0x00, 0x1e, 0x10 } },
	{ 0xb5, 12,   0, { 0x1d, 0x1c, 0x1e, 0x0a, 0x15, 0x03, 0x11, 0x08, 0x1e, 0x01, 0x1e, 0x12 } },
	{ 0xb6,  7,   0, { 0x77, 0x77, 0x00, 0x0a, 0xff, 0x0a, 0xff } },
	{ 0x86, 14,   0, { 0xcd, 0x04, 0xb1, 0x02, 0x58, 0x12, 0x58, 0x0c, 0x13, 0x01, 0xa5, 0x00, 0xa5, 0xa5 } },
	{ 0xb7, 16,   0, { 0x07, 0x0a, 0x0e, 0x06, 0x05, 0x03, 0x2b, 0x03, 0x03, 0x42, 0x07, 0x10, 0x10, 0x2e, 0x3f, 0x0d } },
	{ 0xb8, 16,   0, { 0x07, 0x0a, 0x0d, 0x05, 0x05, 0x02, 0x2b, 0x02, 0x03, 0x42, 0x06, 0x10, 0x0f, 0x2e, 0x3f, 0x0d } },
	{ 0xb9,  2,   0, { 0x23, 0x23 } },
	{ 0xbf,  6,   0, { 0x10, 0x14, 0x14, 0x0b, 0x0b, 0x0b } },
	{ 0xf2,  1,   0, { 0x00 } },
	{ 0x73,  5,   0, { 0x04, 0xda, 0x12, 0x54, 0x47 } },
	{ 0x77,  5,   0, { 0x6b, 0x5b, 0xfd, 0xc3, 0xc5 } },
	{ 0x7a,  2,   0, { 0x15, 0x27 } },
	{ 0x7b,  2,   0, { 0x04, 0x57 } },
	{ 0x7e,  2,   0, { 0x01, 0x0e } },
	{ 0xbf,  1,   0, { 0x36 } },
	{ 0xe3,  2,   0, { 0x40, 0x40 } },
	{ 0xf0,  1,   0, { 0x00 } },
	{ 0xd0,  1,   0, { 0x00 } },
	{ 0x2a,  4,   0, { 0x00, 0x00, 0x01, 0x3f } },
	{ 0x2b,  4,   0, { 0x00, 0x00, 0x01, 0xdf } },
	{ 0x21,  0,   0, { } },
	{ 0x3a,  1,   0, { 0x01 } },
	{ 0x11,  0, 120, { } },
	{ 0x29,  0,   0, { } },
	{ 0x35,  1,   0, { 0x00 } },
	{ 0x2c,  0,   0, { } },
};

struct qcom_qpic_drm {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct device *dev;

	void __iomem *qpic_base;
	void __iomem *ebi2_boot_sel;

	struct clk *core_clk;
	struct regulator *vdd_reg;
	struct gpio_desc *panel_pwr_gpiod;
	struct gpio_desc *tp_pwr_gpiod;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_default;
	struct pinctrl_state *pins_sleep;

	struct dma_chan *tx_chan;
	void *tx_buf;
	dma_addr_t tx_dma;
	struct completion dma_done;

	struct mutex lock;
	bool panel_on;
	bool hw_takeover;
	bool resume_panel_on;
	bool clk_enabled;
	bool vdd_enabled;
};

static struct qcom_qpic_drm *g_qpic_drm;

static inline u32 qpic_read(struct qcom_qpic_drm *qd, u32 off)
{
	return readl_relaxed(qd->qpic_base + off);
}

static inline void qpic_write(struct qcom_qpic_drm *qd, u32 off, u32 val)
{
	writel_relaxed(val, qd->qpic_base + off);
}

bool qpic_display_is_panel_on(void)
{
	return g_qpic_drm && g_qpic_drm->panel_on;
}
EXPORT_SYMBOL_GPL(qpic_display_is_panel_on);

static int qpic_wait_fifo_space(struct qcom_qpic_drm *qd)
{
	int tries = 50000;

	while (tries-- > 0) {
		/* QPIC_REG_QPIC_LCDC_STTS (0x22014 on read / 0x2201c): bits [5:0] FIFO words used */
		if ((qpic_read(qd, QPIC_REG_LCDC_RESET) & 0x3f) == 0)
			return 0;
		udelay(2);
	}
	return -ETIMEDOUT;
}

static int qpic_wait_eof(struct qcom_qpic_drm *qd)
{
	int tries = 100000;

	while (tries-- > 0) {
		if (qpic_read(qd, QPIC_REG_LCDC_IRQ_STTS) & BIT(2))
			return 0;
		udelay(5);
	}
	return -ETIMEDOUT;
}

/* Software command/data packet sender matching Stock qpic_send_pkt_sw() */
static int qpic_send_pkt_sw(struct qcom_qpic_drm *qd, u8 cmd, const u8 *data, u32 len)
{
	u32 cfg2, orig_cfg2, word = 0;
	u32 left, chunk, i;
	int ret = 0;

	if (len <= 4) {
		if (data) {
			for (i = 0; i < len; i++)
				word |= ((u32)data[i]) << (8 * i);
		}
		qpic_write(qd, QPIC_REG_LCDC_CMD_DATA_CYCLE_CNT, len);
		qpic_write(qd, QPIC_REG_LCD_DEVICE_CMD0 + ((u32)cmd << 2), word);
		return 0;
	}

	qpic_write(qd, QPIC_REG_LCDC_IRQ_CLR, 0xff);
	qpic_write(qd, QPIC_REG_LCDC_CMD_DATA_CYCLE_CNT, 0);

	orig_cfg2 = qpic_read(qd, QPIC_REG_LCDC_CFG2);
	cfg2 = (orig_cfg2 & ~0x010000ffU) | cmd | BIT(24);
	qpic_write(qd, QPIC_REG_LCDC_CFG2, cfg2);
	qpic_write(qd, QPIC_REG_LCDC_FIFO_SOF, 0);

	left = len;
	while (left > 0) {
		chunk = min_t(u32, left, 16);
		for (i = 0; i < chunk; i++)
			qpic_write(qd, QPIC_REG_LCDC_FIFO_DATA_PORT0 + (i << 2), data[i]);

		data += chunk;
		left -= chunk;

		ret = qpic_wait_fifo_space(qd);
		if (ret < 0)
			break;
	}

	if (!ret) {
		qpic_write(qd, QPIC_REG_LCDC_FIFO_EOF, 0);
		ret = qpic_wait_eof(qd);
	}

	qpic_write(qd, QPIC_REG_LCDC_CFG2, cfg2 & ~BIT(24));
	return ret;
}

static void qpic_dma_complete_cb(void *param)
{
	struct qcom_qpic_drm *qd = param;

	complete(&qd->dma_done);
}

static int qpic_send_pixels(struct qcom_qpic_drm *qd, u32 len)
{
	struct dma_async_tx_descriptor *desc;
	struct scatterlist sg;
	dma_cookie_t cookie;
	unsigned long rem;
	u32 cfg2;

	if (!qd->tx_chan || !qd->tx_buf)
		return qpic_send_pkt_sw(qd, MIPI_CMD_RAMWR, qd->tx_buf, len);

	/* Ensure BAM mode bit (BIT(1)) is active before BAM submission */
	qpic_write(qd, QPIC_REG_LCDC_CTRL, qpic_read(qd, QPIC_REG_LCDC_CTRL) | BIT(1));
	(void)qpic_read(qd, QPIC_REG_LCDC_CFG0);

	cfg2 = (qpic_read(qd, QPIC_REG_LCDC_CFG2) & ~0xffU) | MIPI_CMD_RAMWR;
	qpic_write(qd, QPIC_REG_LCDC_CFG2, cfg2);

	sg_init_table(&sg, 1);
	sg_dma_address(&sg) = qd->tx_dma;
	sg_dma_len(&sg) = len;

	reinit_completion(&qd->dma_done);

	desc = dmaengine_prep_slave_sg(qd->tx_chan, &sg, 1, DMA_MEM_TO_DEV,
				       DMA_PREP_INTERRUPT);
	if (!desc)
		goto sw_fallback;

	desc->callback = qpic_dma_complete_cb;
	desc->callback_param = qd;

	cookie = dmaengine_submit(desc);
	if (dma_submit_error(cookie))
		goto sw_fallback;

	dma_async_issue_pending(qd->tx_chan);

	rem = wait_for_completion_timeout(&qd->dma_done, msecs_to_jiffies(400));
	if (!rem) {
		dev_warn_ratelimited(qd->dev, "QPIC BAM timeout, falling back to SW FIFO\n");
		dmaengine_terminate_sync(qd->tx_chan);
		goto sw_fallback;
	}

	return 0;

sw_fallback:
	/* Clear BAM_MODE bit (BIT(1)) when pushing large pixel buffer via SW FIFO */
	qpic_write(qd, QPIC_REG_LCDC_CTRL, qpic_read(qd, QPIC_REG_LCDC_CTRL) & ~BIT(1));
	return qpic_send_pkt_sw(qd, MIPI_CMD_RAMWR, qd->tx_buf, len);
}

static int qpic_send_rect(struct qcom_qpic_drm *qd,
			  u32 x_start, u32 y_start, u32 x_end, u32 y_end,
			  u32 byte_len)
{
	u32 caset, raset;

	caset = ((x_start >> 8) & 0xff) |
		((x_start & 0xff) << 8) |
		(((x_end >> 8) & 0xff) << 16) |
		((x_end & 0xff) << 24);

	raset = ((y_start >> 8) & 0xff) |
		((y_start & 0xff) << 8) |
		(((y_end >> 8) & 0xff) << 16) |
		((y_end & 0xff) << 24);

	qpic_write(qd, QPIC_REG_LCDC_CMD_DATA_CYCLE_CNT, 4);
	qpic_write(qd, QPIC_REG_LCD_DEVICE_CMD0 + (MIPI_CMD_CASET << 2), caset);

	qpic_write(qd, QPIC_REG_LCDC_CMD_DATA_CYCLE_CNT, 4);
	qpic_write(qd, QPIC_REG_LCD_DEVICE_CMD0 + (MIPI_CMD_RASET << 2), raset);

	return qpic_send_pixels(qd, byte_len);
}

static void qpic_lcdc_hw_init(struct qcom_qpic_drm *qd)
{
	u32 ctrl, cfg2;

	/* Select EBI2 LCD mux on eMMC SDX75 targets */
	if (qd->ebi2_boot_sel) {
		writel_relaxed(readl_relaxed(qd->ebi2_boot_sel) | SDX75_EBI2_BOOT_SELECT_BIT,
			       qd->ebi2_boot_sel);
	}

	/* Soft-reset QPIC LCDC */
	qpic_write(qd, QPIC_REG_LCDC_RESET, 1);
	usleep_range(100, 150);

	ctrl = (qpic_read(qd, QPIC_REG_LCDC_CTRL) & ~0x3ffbU) | 0x308U;
	qpic_write(qd, QPIC_REG_LCDC_CTRL, ctrl);

	qpic_write(qd, QPIC_REG_LCDC_IRQ_CLR, 0xff);
	qpic_write(qd, QPIC_REG_LCDC_IRQ_EN, 0);

	/* ST77926 16bpp SPI-over-QPIC configuration */
	qpic_write(qd, QPIC_REG_LCDC_CFG0, QPIC_CFG0_ST77926_16BPP);
	cfg2 = (qpic_read(qd, QPIC_REG_LCDC_CFG2) & QPIC_CFG2_MASK_16BPP) | QPIC_CFG2_VAL_16BPP;
	qpic_write(qd, QPIC_REG_LCDC_CFG2, cfg2);

	ctrl = qpic_read(qd, QPIC_REG_LCDC_CTRL);
	if (qd->tx_chan)
		ctrl |= BIT(1);
	ctrl |= BIT(0);
	qpic_write(qd, QPIC_REG_LCDC_CTRL, ctrl);
}

static int st77926_panel_init(struct qcom_qpic_drm *qd)
{
	int i, ret;

	/* Assert QPIC LCD hardware reset pin release + 120ms settle */
	qpic_write(qd, QPIC_REG_LCDC_PIN_RESET, 1);
	msleep(120);

	for (i = 0; i < ARRAY_SIZE(st77926_init_seq); i++) {
		const struct st77926_init_cmd *c = &st77926_init_seq[i];

		ret = qpic_send_pkt_sw(qd, c->cmd, c->len ? c->data : NULL, c->len);
		if (ret < 0) {
			dev_err(qd->dev, "ST77926 init cmd 0x%02x (idx %d) failed: %d\n",
				c->cmd, i, ret);
			return ret;
		}
		if (c->delay_ms)
			msleep(c->delay_ms);
	}

	return 0;
}

static int qpic_power_on_Locked(struct qcom_qpic_drm *qd)
{
	int ret;

	if (qd->panel_on)
		return 0;

	if (!qd->clk_enabled && qd->core_clk) {
		clk_set_rate(qd->core_clk, QPIC_CORE_CLK_HZ);
		ret = clk_prepare_enable(qd->core_clk);
		if (ret) {
			dev_err(qd->dev, "failed to enable core_clk: %d\n", ret);
			return ret;
		}
		qd->clk_enabled = true;
	}

	if (!qd->vdd_enabled && qd->vdd_reg) {
		ret = regulator_enable(qd->vdd_reg);
		if (ret) {
			dev_err(qd->dev, "failed to enable vdd: %d\n", ret);
			return ret;
		}
		qd->vdd_enabled = true;
	}

	if (qd->pinctrl && qd->pins_default)
		pinctrl_select_state(qd->pinctrl, qd->pins_default);

	if (qd->tp_pwr_gpiod)
		gpiod_set_value_cansleep(qd->tp_pwr_gpiod, 1);
	if (qd->panel_pwr_gpiod)
		gpiod_set_value_cansleep(qd->panel_pwr_gpiod, 1);

	/*
	 * Seamless bootloader takeover: if ABL already initialized ST77926 and left
	 * QPIC LCDC active, claim clocks/regulators/BAM mode without pulsing hardware
	 * PIN_RESET or clearing panel GRAM, avoiding any backlit black flash before
	 * u60-bootsplash renders its first frame!
	 */
	if (qd->hw_takeover) {
		u32 ctrl, cfg2;

		qd->hw_takeover = false;
		if (qd->ebi2_boot_sel) {
			writel_relaxed(readl_relaxed(qd->ebi2_boot_sel) |
				       SDX75_EBI2_BOOT_SELECT_BIT,
				       qd->ebi2_boot_sel);
		}
		qpic_write(qd, QPIC_REG_LCDC_IRQ_CLR, 0xff);
		qpic_write(qd, QPIC_REG_LCDC_IRQ_EN, 0);
		qpic_write(qd, QPIC_REG_LCDC_CFG0, QPIC_CFG0_ST77926_16BPP);
		cfg2 = (qpic_read(qd, QPIC_REG_LCDC_CFG2) & QPIC_CFG2_MASK_16BPP) |
		       QPIC_CFG2_VAL_16BPP;
		qpic_write(qd, QPIC_REG_LCDC_CFG2, cfg2);
		ctrl = (qpic_read(qd, QPIC_REG_LCDC_CTRL) & ~0x3ffbU) | 0x309U;
		if (qd->tx_chan)
			ctrl |= BIT(1);
		qpic_write(qd, QPIC_REG_LCDC_CTRL, ctrl);
		qd->panel_on = true;
		return 0;
	}

	usleep_range(20000, 22000);

	qpic_lcdc_hw_init(qd);

	ret = st77926_panel_init(qd);
	if (ret)
		return ret;

	qd->panel_on = true;
	return 0;
}

static void qpic_power_off_Locked(struct qcom_qpic_drm *qd)
{
	if (!qd->panel_on)
		return;

	qpic_send_pkt_sw(qd, MIPI_CMD_DISPOFF, NULL, 0);
	msleep(20);
	qpic_write(qd, QPIC_REG_LCDC_IRQ_CLR, 0xff);

	if (qd->pinctrl && qd->pins_sleep)
		pinctrl_select_state(qd->pinctrl, qd->pins_sleep);

	/*
	 * Turn off LCD panel power rail, while keeping tp_pwr_gpiod (GPIO89) HIGH
	 * so Sitronix touchscreen remains powered on i2c-1 for DT2W Smart-Wake-Up.
	 */
	if (qd->panel_pwr_gpiod)
		gpiod_set_value_cansleep(qd->panel_pwr_gpiod, 0);

	if (qd->vdd_enabled && qd->vdd_reg) {
		regulator_disable(qd->vdd_reg);
		qd->vdd_enabled = false;
	}

	if (qd->clk_enabled && qd->core_clk) {
		clk_disable_unprepare(qd->core_clk);
		qd->clk_enabled = false;
	}

	qd->panel_on = false;
}

void qpic_display_lcd_pwr_cycle(void)
{
	if (!g_qpic_drm)
		return;

	mutex_lock(&g_qpic_drm->lock);
	qpic_power_off_Locked(g_qpic_drm);
	msleep(30);
	qpic_power_on_Locked(g_qpic_drm);
	mutex_unlock(&g_qpic_drm->lock);
}
EXPORT_SYMBOL_GPL(qpic_display_lcd_pwr_cycle);

static void qpic_flush_fb_rect(struct qcom_qpic_drm *qd,
			       struct drm_framebuffer *fb,
			       const struct drm_rect *rect)
{
	struct drm_gem_dma_object *dma_obj = drm_fb_dma_get_gem_obj(fb, 0);
	u32 x1, y1, x2, y2, w, h, row, bytes;
	const u8 *src;
	u8 *dst;

	if (!dma_obj || !dma_obj->vaddr || !qd->tx_buf)
		return;

	x1 = clamp_t(u32, rect->x1, 0, ST77926_WIDTH - 1);
	y1 = clamp_t(u32, rect->y1, 0, ST77926_HEIGHT - 1);
	x2 = clamp_t(u32, rect->x2, x1 + 1, ST77926_WIDTH);
	y2 = clamp_t(u32, rect->y2, y1 + 1, ST77926_HEIGHT);
	w = x2 - x1;
	h = y2 - y1;
	bytes = w * h * 2;

	dst = qd->tx_buf;
	src = (const u8 *)dma_obj->vaddr + y1 * fb->pitches[0] + x1 * 2;

	if (w == ST77926_WIDTH && fb->pitches[0] == ST77926_WIDTH * 2) {
		memcpy(dst, src, bytes);
	} else {
		for (row = 0; row < h; row++) {
			memcpy(dst + row * w * 2, src + row * fb->pitches[0], w * 2);
		}
	}

	qpic_send_rect(qd, x1, y1, x2 - 1, y2 - 1, bytes);
}

static void qpic_pipe_enable(struct drm_simple_display_pipe *pipe,
			     struct drm_crtc_state *crtc_state,
			     struct drm_plane_state *plane_state)
{
	struct qcom_qpic_drm *qd = container_of(pipe, struct qcom_qpic_drm, pipe);
	struct drm_rect fullscreen = {
		.x1 = 0,
		.y1 = 0,
		.x2 = ST77926_WIDTH,
		.y2 = ST77926_HEIGHT,
	};

	mutex_lock(&qd->lock);
	if (qpic_power_on_Locked(qd) == 0 && plane_state && plane_state->fb)
		qpic_flush_fb_rect(qd, plane_state->fb, &fullscreen);
	mutex_unlock(&qd->lock);
}

static void qpic_pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct qcom_qpic_drm *qd = container_of(pipe, struct qcom_qpic_drm, pipe);

	mutex_lock(&qd->lock);
	qpic_power_off_Locked(qd);
	mutex_unlock(&qd->lock);
}

static void qpic_pipe_update(struct drm_simple_display_pipe *pipe,
			     struct drm_plane_state *old_state)
{
	struct qcom_qpic_drm *qd = container_of(pipe, struct qcom_qpic_drm, pipe);
	struct drm_plane_state *state = pipe->plane.state;
	struct drm_rect rect;

	if (!state || !state->fb)
		return;

	if (!drm_atomic_helper_damage_merged(old_state, state, &rect))
		return;

	mutex_lock(&qd->lock);
	if (qd->panel_on)
		qpic_flush_fb_rect(qd, state->fb, &rect);
	mutex_unlock(&qd->lock);
}

static const struct drm_simple_display_pipe_funcs qpic_pipe_funcs = {
	.enable		= qpic_pipe_enable,
	.disable	= qpic_pipe_disable,
	.update		= qpic_pipe_update,
};

static const struct drm_display_mode st77926_mode = {
	DRM_SIMPLE_MODE(ST77926_WIDTH, ST77926_HEIGHT, 49, 74),
};

static int qpic_conn_get_modes(struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &st77926_mode);
	if (!mode)
		return 0;

	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 1;
}

static const struct drm_connector_helper_funcs qpic_conn_helper_funcs = {
	.get_modes = qpic_conn_get_modes,
};

static enum drm_connector_status qpic_conn_detect(struct drm_connector *connector,
						  bool force)
{
	return connector_status_connected;
}

static const struct drm_connector_funcs qpic_conn_funcs = {
	.reset			= drm_atomic_helper_connector_reset,
	.detect			= qpic_conn_detect,
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs qpic_mode_config_funcs = {
	.fb_create	= drm_gem_fb_create_with_dirty,
	.atomic_check	= drm_atomic_helper_check,
	.atomic_commit	= drm_atomic_helper_commit,
};

static const uint32_t qpic_formats[] = {
	DRM_FORMAT_RGB565,
};

DEFINE_DRM_GEM_DMA_FOPS(qpic_drm_fops);

static const struct drm_driver qpic_drm_driver = {
	.driver_features	= DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops			= &qpic_drm_fops,
	DRM_GEM_DMA_DRIVER_OPS_VMAP,
	.name			= "msm_drm",
	.desc			= "Qualcomm SDX75 QPIC ST77926 DRM",
	.major			= 1,
	.minor			= 0,
};

static int qcom_qpic_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device *dma_dev;
	struct qcom_qpic_drm *qd;
	struct resource *res;
	int ret;

	qd = devm_drm_dev_alloc(dev, &qpic_drm_driver, struct qcom_qpic_drm, drm);
	if (IS_ERR(qd))
		return PTR_ERR(qd);

	qd->dev = dev;
	mutex_init(&qd->lock);
	init_completion(&qd->dma_done);
	platform_set_drvdata(pdev, qd);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;

	/*
	 * Map non-exclusively because qpic_bam (0x01c9c000..0x01cb7fff) sits inside
	 * the 0x01c98000..0x01cbbfff QPIC aperture, while LCDC uses 0x22000..0x23fff.
	 */
	qd->qpic_base = devm_ioremap(dev, res->start, resource_size(res));
	if (!qd->qpic_base)
		return -ENOMEM;

	qd->ebi2_boot_sel = devm_ioremap(dev, SDX75_TLMM_EBI2_BOOT_SELECT_PHYS, 4);

	qd->core_clk = devm_clk_get_optional(dev, "core_clk");
	if (IS_ERR(qd->core_clk))
		return dev_err_probe(dev, PTR_ERR(qd->core_clk), "failed to get core_clk\n");

	qd->vdd_reg = devm_regulator_get_optional(dev, "vdd");
	if (IS_ERR(qd->vdd_reg)) {
		if (PTR_ERR(qd->vdd_reg) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		qd->vdd_reg = NULL;
	}

	qd->panel_pwr_gpiod = devm_gpiod_get_optional(dev, "panel-pwr", GPIOD_OUT_HIGH);
	if (IS_ERR(qd->panel_pwr_gpiod))
		return dev_err_probe(dev, PTR_ERR(qd->panel_pwr_gpiod), "failed to get panel-pwr-gpio\n");

	qd->tp_pwr_gpiod = devm_gpiod_get_optional(dev, "tp-pwr", GPIOD_OUT_HIGH);
	if (IS_ERR(qd->tp_pwr_gpiod))
		return dev_err_probe(dev, PTR_ERR(qd->tp_pwr_gpiod), "failed to get tp-pwr-gpio\n");

	qd->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(qd->pinctrl)) {
		qd->pins_default = pinctrl_lookup_state(qd->pinctrl, "default");
		if (IS_ERR(qd->pins_default))
			qd->pins_default = pinctrl_lookup_state(qd->pinctrl, "qpic_display_default");
		if (IS_ERR(qd->pins_default))
			qd->pins_default = NULL;

		qd->pins_sleep = pinctrl_lookup_state(qd->pinctrl, "sleep");
		if (IS_ERR(qd->pins_sleep))
			qd->pins_sleep = pinctrl_lookup_state(qd->pinctrl, "qpic_display_sleep");
		if (IS_ERR(qd->pins_sleep))
			qd->pins_sleep = NULL;
	} else {
		qd->pinctrl = NULL;
	}

	/* Request QPIC BAM pipe 8 TX channel (or fall back cleanly to SW FIFO) */
	qd->tx_chan = dma_request_chan(dev, "tx");
	if (IS_ERR(qd->tx_chan)) {
		if (PTR_ERR(qd->tx_chan) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_warn(dev, "QPIC BAM tx DMA channel unavailable (%ld), using SW FIFO\n",
			 PTR_ERR(qd->tx_chan));
		qd->tx_chan = NULL;
	}

	dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));

	dma_dev = qd->tx_chan ? qd->tx_chan->device->dev : dev;
	qd->tx_buf = dma_alloc_coherent(dma_dev, PAGE_ALIGN(ST77926_FRAME_BYTES),
					&qd->tx_dma, GFP_KERNEL);
	if (!qd->tx_buf) {
		if (qd->tx_chan)
			dma_release_channel(qd->tx_chan);
		return -ENOMEM;
	}

	ret = drmm_mode_config_init(&qd->drm);
	if (ret)
		goto err_free_dma;

	qd->drm.mode_config.min_width = ST77926_WIDTH;
	qd->drm.mode_config.max_width = ST77926_WIDTH;
	qd->drm.mode_config.min_height = ST77926_HEIGHT;
	qd->drm.mode_config.max_height = ST77926_HEIGHT;
	qd->drm.mode_config.preferred_depth = 16;
	qd->drm.mode_config.funcs = &qpic_mode_config_funcs;

	drm_connector_helper_add(&qd->connector, &qpic_conn_helper_funcs);
	ret = drm_connector_init(&qd->drm, &qd->connector, &qpic_conn_funcs,
				 DRM_MODE_CONNECTOR_9PinDIN);
	if (ret)
		goto err_free_dma;

	ret = drm_simple_display_pipe_init(&qd->drm, &qd->pipe, &qpic_pipe_funcs,
					   qpic_formats, ARRAY_SIZE(qpic_formats),
					   NULL, &qd->connector);
	if (ret)
		goto err_free_dma;

	drm_plane_enable_fb_damage_clips(&qd->pipe.plane);
	drm_mode_config_reset(&qd->drm);

	g_qpic_drm = qd;

	/*
	 * Preserve bootloader splash image across kernel boot if QPIC LCDC is already
	 * enabled (BIT(0)), otherwise cold-init panel without clearing until first commit.
	 */
	mutex_lock(&qd->lock);
	if (qd->core_clk) {
		clk_set_rate(qd->core_clk, QPIC_CORE_CLK_HZ);
		if (clk_prepare_enable(qd->core_clk) == 0) {
			qd->clk_enabled = true;
			if (qpic_read(qd, QPIC_REG_LCDC_CTRL) & BIT(0))
				qd->hw_takeover = true;
		}
	}
	ret = qpic_power_on_Locked(qd);
	mutex_unlock(&qd->lock);

	ret = drm_dev_register(&qd->drm, 0);
	if (ret)
		goto err_power_off;

	dev_info(dev, "SDX75 QPIC ST77926 320x480 RGB565 DRM registered (BAM=%s)\n",
		 qd->tx_chan ? "pipe8" : "sw-fifo");
	return 0;

err_power_off:
	mutex_lock(&qd->lock);
	qpic_power_off_Locked(qd);
	mutex_unlock(&qd->lock);
	g_qpic_drm = NULL;
err_free_dma:
	dma_free_coherent(dma_dev, PAGE_ALIGN(ST77926_FRAME_BYTES), qd->tx_buf, qd->tx_dma);
	if (qd->tx_chan)
		dma_release_channel(qd->tx_chan);
	return ret;
}

static void qcom_qpic_remove(struct platform_device *pdev)
{
	struct qcom_qpic_drm *qd = platform_get_drvdata(pdev);
	struct device *dma_dev = qd->tx_chan ? qd->tx_chan->device->dev : qd->dev;

	drm_dev_unplug(&qd->drm);
	drm_atomic_helper_shutdown(&qd->drm);

	mutex_lock(&qd->lock);
	qpic_power_off_Locked(qd);
	mutex_unlock(&qd->lock);

	g_qpic_drm = NULL;

	if (qd->tx_buf)
		dma_free_coherent(dma_dev, PAGE_ALIGN(ST77926_FRAME_BYTES),
				  qd->tx_buf, qd->tx_dma);
	if (qd->tx_chan)
		dma_release_channel(qd->tx_chan);
}

static void qcom_qpic_shutdown(struct platform_device *pdev)
{
	struct qcom_qpic_drm *qd = platform_get_drvdata(pdev);

	if (!qd)
		return;
	mutex_lock(&qd->lock);
	qpic_power_off_Locked(qd);
	mutex_unlock(&qd->lock);
}

static int qcom_qpic_pm_suspend(struct device *dev)
{
	struct qcom_qpic_drm *qd = dev_get_drvdata(dev);

	if (!qd)
		return 0;

	mutex_lock(&qd->lock);
	qd->resume_panel_on = qd->panel_on;
	if (qd->panel_on)
		qpic_power_off_Locked(qd);
	mutex_unlock(&qd->lock);
	return 0;
}

static int qcom_qpic_pm_resume(struct device *dev)
{
	struct qcom_qpic_drm *qd = dev_get_drvdata(dev);
	struct drm_rect fullscreen = {
		.x1 = 0,
		.y1 = 0,
		.x2 = ST77926_WIDTH,
		.y2 = ST77926_HEIGHT,
	};

	if (!qd)
		return 0;

	mutex_lock(&qd->lock);
	if (qd->resume_panel_on) {
		struct drm_plane_state *pstate = qd->pipe.plane.state;

		if (qpic_power_on_Locked(qd) == 0 && pstate && pstate->fb)
			qpic_flush_fb_rect(qd, pstate->fb, &fullscreen);
		qd->resume_panel_on = false;
	}
	mutex_unlock(&qd->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(qcom_qpic_pm_ops,
				qcom_qpic_pm_suspend,
				qcom_qpic_pm_resume);

static const struct of_device_id qcom_qpic_of_match[] = {
	{ .compatible = "qcom,sdx75-qpic-display" },
	{ .compatible = "qcom,mdss_qpic" },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_qpic_of_match);

static struct platform_driver qcom_qpic_driver = {
	.probe		= qcom_qpic_probe,
	.remove		= qcom_qpic_remove,
	.shutdown	= qcom_qpic_shutdown,
	.driver		= {
		.name		= "qcom-qpic-display",
		.of_match_table	= qcom_qpic_of_match,
		.pm		= pm_sleep_ptr(&qcom_qpic_pm_ops),
	},
};
module_platform_driver(qcom_qpic_driver);

MODULE_DESCRIPTION("Qualcomm SDX75 QPIC ST77926 DRM Display Driver");
MODULE_LICENSE("GPL");
