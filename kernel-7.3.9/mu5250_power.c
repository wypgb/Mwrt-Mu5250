// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm SDX75 PM7550B + Dual SMB1394 Charge Pumps (PMIC GLINK) &
 * Silergy SY6998 Type-C Powerbank OTG Controller Driver
 * for U60 Pro (MU5250)
 *
 * Exposes:
 *   - /sys/class/power_supply/battery
 *   - /sys/class/power_supply/usb
 *   - /sys/class/qcom-battery/<attr> (including live dual SMB1394 master/slave telemetry)
 *   - /sys/class/power/zte_power/{battery_zte,charger_zte,powerbank_zte,type-c_zte,statistics_zte}
 */

#include <linux/auxiliary_bus.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/soc/qcom/pdr.h>
#include <linux/soc/qcom/pmic_glink.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

/* PMIC GLINK Battery Charger (MSG_OWNER_BC = 32778 = 0x800a) opcodes */
#define BC_SET_NOTIFY_REQ		0x04
#define BC_NOTIFY_IND			0x07
#define BC_BATTERY_STATUS_GET		0x30
#define BC_BATTERY_STATUS_SET		0x31
#define BC_USB_STATUS_GET		0x32
#define BC_USB_STATUS_SET		0x33
#define BC_WLS_STATUS_GET		0x34
#define BC_SHIP_MODE_REQ_SET		0x36

/* Battery properties (BC_BATTERY_STATUS_GET/SET) */
enum mu5250_batt_prop {
	BATT_STATUS		= 0,
	BATT_HEALTH		= 1,
	BATT_PRESENT		= 2,
	BATT_CHG_TYPE		= 3,
	BATT_CAPACITY		= 4,
	BATT_SOH		= 5,
	BATT_VOLT_OCV		= 6,
	BATT_VOLT_NOW		= 7,
	BATT_VOLT_MAX		= 8,
	BATT_CURR_NOW		= 9,
	BATT_CHG_CTRL_LIM	= 10,
	BATT_CHG_CTRL_LIM_MAX	= 11,
	BATT_TEMP		= 12,
	BATT_TECHNOLOGY		= 13,
	BATT_CHG_COUNTER	= 14,
	BATT_CYCLE_COUNT	= 15,
	BATT_CHG_FULL_DESIGN	= 16,
	BATT_CHG_FULL		= 17,
	BATT_MODEL_NAME		= 18,
	BATT_TTF_AVG		= 19,
	BATT_TTE_AVG		= 20,
	BATT_RESISTANCE		= 21,
	BATT_POWER_NOW		= 22,
	BATT_POWER_AVG		= 23,
};

/* USB & Dual SMB1394 properties (BC_USB_STATUS_GET/SET) */
enum mu5250_usb_prop {
	USB_ONLINE			= 0,
	USB_VOLT_NOW			= 1,
	USB_VOLT_MAX			= 2,
	USB_CURR_NOW			= 3,
	USB_CURR_MAX			= 4,
	USB_INPUT_CURR_LIMIT		= 5,
	USB_TYPE			= 6,
	USB_ADAP_TYPE			= 7,
	USB_MOISTURE_DET_EN		= 8,
	USB_MOISTURE_DET_STS		= 9,
	USB_TEMP			= 10,
	USB_REAL_TYPE			= 11,
	USB_TYPEC_COMPLIANT		= 12,
	/* MU5250 MPSS Dual SMB1394 Master/Slave Charge Pump status IDs */
	USB_SMB1394_MASTER_PRESENT	= 14,
	USB_SMB1394_MASTER_WORK_OK	= 15,
	USB_SMB1394_SLAVE_PRESENT	= 16,
	USB_SMB1394_SLAVE_WORK_OK	= 17,
};

#define BC_MAX_STR_LEN			128
#define BC_CMD_TIMEOUT_MS		1000
#define DEFAULT_RESTRICT_CUR_UA		1000000
#define THERMAL_MITIGATION_STEP_UA	500000U
#define DEFAULT_FCC_MAX_UA		6000000U

struct bc_set_notify_req {
	struct pmic_glink_hdr hdr;
	__le32 battery_id;
	__le32 power_state;
	__le32 low_capacity;
	__le32 high_capacity;
};

struct bc_prop_req {
	struct pmic_glink_hdr hdr;
	__le32 battery_id;
	__le32 property_id;
	__le32 value;
};

struct bc_ship_mode_req {
	struct pmic_glink_hdr hdr;
	__le32 ship_mode_type;
};

struct bc_resp_msg {
	struct pmic_glink_hdr hdr;
	union {
		struct {
			__le32 property_id;
			__le32 value;
			__le32 ret_code;
		} intval;
		struct {
			__le32 property_id;
			char model[BC_MAX_STR_LEN];
		} strval;
		__le32 notification;
	};
};

struct mu5250_bc_dev {
	struct device *dev;
	struct pmic_glink_client *client;
	struct mutex lock;
	struct completion ack;
	struct work_struct init_work;
	struct work_struct vbus_work;
	struct delayed_work fg_settle_work;
	unsigned long subsys_up_jiffies;
	bool service_up;
	bool fg_ready;
	u8 fg_settle_tries;
	bool vbus_ready;
	bool last_vbus_sink;
	int last_err;

	struct power_supply *bat_psy;
	struct power_supply *usb_psy;

	/* Cached Battery Telemetry */
	u32 bat_status;
	u32 bat_health;
	u32 bat_present;
	u32 bat_chg_type;
	u32 bat_capacity;	/* 0..100 % */
	u32 bat_raw_soc_x100;	/* 0..10000 */
	u32 bat_soh;
	u32 bat_volt_ocv;	/* uV */
	u32 bat_volt_now;	/* uV */
	u32 bat_volt_max;	/* uV */
	s32 bat_curr_now;	/* uA */
	s32 bat_power_now;	/* uW */
	u32 bat_chg_ctrl_lim;
	u32 bat_chg_ctrl_lim_max;
	u32 fcc_max_ua;
	u32 target_fcc_ua;
	u32 applied_fcc_ua;
	u32 num_thermal_levels;
	u32 curr_thermal_level;
	s32 bat_temp_deci_c;	/* 0.1 C */
	u32 bat_tech;
	u32 bat_chg_counter;
	u32 bat_cycle_count;
	u32 bat_chg_full_design;
	u32 bat_chg_full;
	u32 bat_ttf_avg;
	u32 bat_tte_avg;
	u32 bat_resistance;
	char bat_model[BC_MAX_STR_LEN];

	/* Cached USB & Dual SMB1394 Telemetry */
	u32 usb_online;
	u32 usb_volt_now;	/* uV */
	u32 usb_volt_max;	/* uV */
	s32 usb_curr_now;	/* uA */
	u32 usb_curr_max;	/* uA */
	u32 usb_icl;		/* uA */
	u32 usb_type;
	u32 usb_real_type;
	u32 usb_moisture_en;
	u32 usb_moisture_sts;
	u32 usb_typec_compliant;

	u32 smb1394_master_present;
	u32 smb1394_master_work;
	u32 smb1394_slave_present;
	u32 smb1394_slave_work;

	bool restrict_chg;
	u32 restrict_cur_ua;
	bool ship_mode_en;

	unsigned long last_smb_poll_jiffies;
	unsigned long bat_prop_ts[24];
	unsigned long usb_prop_ts[18];
};

enum sy6998_sm_state {
	SY_SM_DISABLED = 0,
	SY_SM_UNATTACHED,
	SY_SM_ATTACH_WAIT,
	SY_SM_SEND_CAPS,
	SY_SM_WAIT_CAP_ACK,
	SY_SM_WAIT_REQUEST,
	SY_SM_WAIT_ACCEPT_ACK,
	SY_SM_TRANSITION_SUPPLY,
	SY_SM_VBUS_STABLE_WAIT,
	SY_SM_WAIT_PS_RDY_ACK,
	SY_SM_SRC_READY,
	SY_SM_READY_NON_PD,
	SY_SM_HARD_RESET_OFF,
};

enum sy6998_pending_tx {
	SY_TX_NONE = 0,
	SY_TX_SOURCE_CAP,
	SY_TX_ACCEPT,
	SY_TX_REJECT,
	SY_TX_PS_RDY,
	SY_TX_SOFT_RESET_ACCEPT,
	SY_TX_VDM_NAK,
	SY_TX_CTRL_REPLY,
};

#define SY6998_TRACE_MAX		32

struct sy6998_trace_ent {
	u32 ts_ms;
	u16 alert;
	u16 hdr;
	u32 val;
	u8 cc;
	u8 state;
	char tag[10];
};

struct mu5250_sy6998_dev {
	struct i2c_client *client;
	struct gpio_desc *en_gpiod;		/* GPIO69: active-high SY6998 power enable */
	struct gpio_desc *shutdown_pm_gpiod;	/* GPIO114: disconnects PM7550B sink path */
	struct gpio_desc *dpm_sw_gpiod;		/* GPIO118: switches USB CC + D+/D- mux to SY6998 */
	struct gpio_desc *intr_gpiod;		/* GPIO87: SY6998 TCPC active-low ALERT# */
	int irq;
	struct mutex lock;
	struct mutex i2c_lock;
	struct delayed_work sm_work;

	bool otg_powerbank_on;
	bool device_attached;
	bool pd_contract;
	bool qc_hv_disabled;
	bool pd_rev_synced;
	enum sy6998_sm_state sm_state;
	enum sy6998_pending_tx pending_tx;

	u16 chip_id;
	u8 polarity;		/* 0 = CC1, 1 = CC2 */
	u8 pd_rev;		/* 1 = PD 2.0, 2 = PD 3.0 */
	u8 tx_msg_id;		/* 0..7 */
	s8 last_rx_msg_id;	/* -1 or 0..7 */
	u8 caps_sent;
	u8 hard_reset_cnt;
	u8 cc_open_cnt;
	u8 last_cc_raw;
	u8 debug_reg_addr;

	u32 charger_type;	/* 0=Unknown, 1=Normal (5V Type-C), 2=QC, 3=PD */
	u32 vbus_set_mv;	/* Programmed nominal VBUS (5000 / 9000) */
	u32 iboost_set_ma;	/* Programmed nominal IBOOST (1300..3000) */
	u32 target_mv;		/* Requested PD transition mV */
	u32 target_ma;		/* Requested PD transition limit mA */
	u32 req_mv;		/* Negotiated sink request mV */
	u32 req_ma;		/* Negotiated sink request mA */
	unsigned long state_ts;
	unsigned long cc_open_since;

	struct sy6998_trace_ent trace[SY6998_TRACE_MAX];
	u32 trace_head;
	u32 trace_count;

	u32 customer_mode;
	u32 ui_chg_policy_mode;
};

static struct mu5250_bc_dev *g_bc;
static struct mu5250_sy6998_dev *g_sy6998;

void dwc3_qcom_u60_notify_vbus(bool vbus_sink);
bool mu5250_usb_sink_vbus_present(void);
bool mu5250_usb_powerbank_active(void);

void __weak dwc3_qcom_u60_notify_vbus(bool vbus_sink)
{
}

bool mu5250_usb_powerbank_active(void)
{
	struct mu5250_sy6998_dev *sy = READ_ONCE(g_sy6998);

	return sy && READ_ONCE(sy->otg_powerbank_on);
}
EXPORT_SYMBOL_GPL(mu5250_usb_powerbank_active);

bool mu5250_usb_sink_vbus_present(void)
{
	struct mu5250_bc_dev *bc = READ_ONCE(g_bc);
	struct mu5250_sy6998_dev *sy = READ_ONCE(g_sy6998);

	if (sy && READ_ONCE(sy->otg_powerbank_on))
		return false;

	/* Before MPSS PMIC_GLINK battery charger completes initial sync (~6.5s),
	 * keep VBUS valid so early USB CDC-NCM 192.168.0.1 enumerates immediately. */
	if (!bc || !READ_ONCE(bc->vbus_ready))
		return true;

	return READ_ONCE(bc->usb_online) > 0 ||
	       READ_ONCE(bc->usb_volt_now) >= 4000000;
}
EXPORT_SYMBOL_GPL(mu5250_usb_sink_vbus_present);

static void mu5250_notify_dwc3_vbus(struct mu5250_bc_dev *bc, bool force)
{
	bool sink = mu5250_usb_sink_vbus_present();

	if (bc) {
		if (!force && READ_ONCE(bc->vbus_ready) && bc->last_vbus_sink == sink)
			return;
		bc->last_vbus_sink = sink;
	}
	dwc3_qcom_u60_notify_vbus(sink);
}

/* --- PMIC GLINK BC Request / Callback Engine --- */

static int mu5250_bc_xfer(struct mu5250_bc_dev *bc, void *req, size_t len)
{
	unsigned long rem;
	int ret;

	if (!bc || !bc->service_up)
		return -EAGAIN;

	reinit_completion(&bc->ack);
	bc->last_err = 0;

	ret = pmic_glink_send(bc->client, req, len);
	if (ret < 0)
		return ret;

	rem = wait_for_completion_timeout(&bc->ack, msecs_to_jiffies(BC_CMD_TIMEOUT_MS));
	if (!rem)
		return -ETIMEDOUT;

	return bc->last_err;
}

static int mu5250_bc_get_prop(struct mu5250_bc_dev *bc, u32 opcode, u32 prop_id)
{
	struct bc_prop_req req = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(opcode),
		.battery_id = cpu_to_le32(0),
		.property_id = cpu_to_le32(prop_id),
		.value = cpu_to_le32(0),
	};
	unsigned long *ts_slot = NULL;
	unsigned long ttl;
	int ret;

	if (!bc || !bc->service_up)
		return -EAGAIN;

	if (opcode == BC_BATTERY_STATUS_GET && prop_id < ARRAY_SIZE(bc->bat_prop_ts))
		ts_slot = &bc->bat_prop_ts[prop_id];
	else if (opcode == BC_USB_STATUS_GET && prop_id < ARRAY_SIZE(bc->usb_prop_ts))
		ts_slot = &bc->usb_prop_ts[prop_id];

	ttl = (READ_ONCE(bc->usb_online) || READ_ONCE(bc->usb_volt_now) >= 4000000) ?
	      (3 * HZ) : (20 * HZ);
	if (ts_slot) {
		unsigned long last = READ_ONCE(*ts_slot);

		if (last && time_before(jiffies, last + ttl))
			return 0;
	}

	mutex_lock(&bc->lock);
	if (ts_slot && *ts_slot && time_before(jiffies, *ts_slot + ttl)) {
		mutex_unlock(&bc->lock);
		return 0;
	}
	ret = mu5250_bc_xfer(bc, &req, sizeof(req));
	if (!ret && ts_slot)
		WRITE_ONCE(*ts_slot, jiffies ? jiffies : 1UL);
	mutex_unlock(&bc->lock);
	return ret;
}

static int mu5250_bc_set_prop(struct mu5250_bc_dev *bc, u32 opcode, u32 prop_id, u32 val)
{
	struct bc_prop_req req = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(opcode),
		.battery_id = cpu_to_le32(0),
		.property_id = cpu_to_le32(prop_id),
		.value = cpu_to_le32(val),
	};
	int ret;

	if (!bc || !bc->service_up)
		return -EAGAIN;

	mutex_lock(&bc->lock);
	ret = mu5250_bc_xfer(bc, &req, sizeof(req));
	memset(bc->bat_prop_ts, 0, sizeof(bc->bat_prop_ts));
	memset(bc->usb_prop_ts, 0, sizeof(bc->usb_prop_ts));
	mutex_unlock(&bc->lock);
	return ret;
}

static int mu5250_bc_apply_fcc(struct mu5250_bc_dev *bc)
{
	u32 fcc_ua;
	int ret;

	if (!bc)
		return -ENODEV;

	fcc_ua = bc->target_fcc_ua ? bc->target_fcc_ua : DEFAULT_FCC_MAX_UA;
	if (bc->restrict_chg)
		fcc_ua = min(bc->restrict_cur_ua, fcc_ua);

	ret = mu5250_bc_set_prop(bc, BC_BATTERY_STATUS_SET, BATT_CHG_CTRL_LIM, fcc_ua);
	if (!ret) {
		bc->applied_fcc_ua = fcc_ua;
		bc->bat_chg_ctrl_lim = fcc_ua;
	}
	return ret;
}

static void mu5250_bc_poll_dual_smb1394(struct mu5250_bc_dev *bc, bool force)
{
	if (!bc || !bc->service_up)
		return;

	if (!force && time_before(jiffies, bc->last_smb_poll_jiffies + 5 * HZ))
		return;

	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_SMB1394_MASTER_PRESENT);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_SMB1394_MASTER_WORK_OK);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_SMB1394_SLAVE_PRESENT);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_SMB1394_SLAVE_WORK_OK);
	bc->last_smb_poll_jiffies = jiffies;
}

static void mu5250_bc_refresh_summary(struct mu5250_bc_dev *bc)
{
	if (!bc || !bc->service_up)
		return;

	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_STATUS);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_NOW);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_OCV);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CAPACITY);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CURR_NOW);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_TEMP);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CYCLE_COUNT);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_ONLINE);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_VOLT_NOW);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_CURR_MAX);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_INPUT_CURR_LIMIT);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_REAL_TYPE);
	mu5250_bc_poll_dual_smb1394(bc, false);
}

static void mu5250_bc_callback(const void *data, size_t len, void *priv)
{
	struct mu5250_bc_dev *bc = priv;
	const struct bc_resp_msg *resp = data;
	size_t payload_len;
	u32 opcode, prop, val;

	if (len < sizeof(struct pmic_glink_hdr))
		return;

	opcode = le32_to_cpu(resp->hdr.opcode);
	payload_len = len - sizeof(struct pmic_glink_hdr);

	if (opcode == BC_NOTIFY_IND) {
		if (payload_len >= sizeof(__le32)) {
			u32 notif = le32_to_cpu(resp->notification) & 0xff;

			if (notif == BC_USB_STATUS_GET) {
				memset(bc->usb_prop_ts, 0, sizeof(bc->usb_prop_ts));
				memset(bc->bat_prop_ts, 0, sizeof(bc->bat_prop_ts));
				pm_wakeup_dev_event(bc->dev, 2500, true);
				schedule_work(&bc->vbus_work);
				if (bc->usb_psy)
					power_supply_changed(bc->usb_psy);
			} else {
				memset(bc->bat_prop_ts, 0, sizeof(bc->bat_prop_ts));
				if (bc->bat_psy)
					power_supply_changed(bc->bat_psy);
			}
		}
		return;
	}

	switch (opcode) {
	case BC_BATTERY_STATUS_GET:
		if (payload_len < sizeof(__le32))
			return;
		prop = le32_to_cpu(resp->intval.property_id);
		if (prop == BATT_MODEL_NAME) {
			if (payload_len >= sizeof(resp->strval)) {
				strscpy(bc->bat_model, resp->strval.model, sizeof(bc->bat_model));
				bc->last_err = 0;
			} else {
				bc->last_err = -ENODATA;
			}
			complete(&bc->ack);
			return;
		}
		if (payload_len < sizeof(resp->intval))
			return;
		bc->last_err = (s32)le32_to_cpu(resp->intval.ret_code);
		val = le32_to_cpu(resp->intval.value);
		if (!bc->last_err) {
			switch (prop) {
			case BATT_STATUS:
				bc->bat_status = val;
				break;
			case BATT_HEALTH:
				bc->bat_health = val;
				break;
			case BATT_PRESENT:
				bc->bat_present = val;
				break;
			case BATT_CHG_TYPE:
				bc->bat_chg_type = val;
				break;
			case BATT_CAPACITY: {
				u32 soc = min_t(u32, DIV_ROUND_CLOSEST(val, 100), 100U);
				bool unready = false;

				if (!bc->fg_ready && bc->subsys_up_jiffies &&
				    time_before(jiffies, bc->subsys_up_jiffies + 7 * HZ)) {
					if ((soc <= 1 && bc->bat_volt_now >= 3700000) ||
					    (soc == 10 && bc->bat_volt_now >= 3950000))
						unready = true;
				}
				bc->bat_raw_soc_x100 = val;
				if (!unready) {
					bc->bat_capacity = soc;
					bc->fg_ready = true;
				}
				break;
			}
			case BATT_SOH:
				bc->bat_soh = val;
				break;
			case BATT_VOLT_OCV:
				bc->bat_volt_ocv = val;
				break;
			case BATT_VOLT_NOW:
				bc->bat_volt_now = val;
				break;
			case BATT_VOLT_MAX:
				bc->bat_volt_max = val;
				break;
			case BATT_CURR_NOW:
				bc->bat_curr_now = (s32)val;
				break;
			case BATT_CHG_CTRL_LIM:
				bc->bat_chg_ctrl_lim = val;
				break;
			case BATT_CHG_CTRL_LIM_MAX:
				bc->bat_chg_ctrl_lim_max = val;
				if (val >= THERMAL_MITIGATION_STEP_UA) {
					u32 levels = val / THERMAL_MITIGATION_STEP_UA;

					if (levels > 0)
						levels--;
					bc->fcc_max_ua = val;
					bc->num_thermal_levels = max(1U, levels);
					if (bc->curr_thermal_level > bc->num_thermal_levels)
						bc->curr_thermal_level = bc->num_thermal_levels;
					bc->target_fcc_ua = val -
						bc->curr_thermal_level * THERMAL_MITIGATION_STEP_UA;
				}
				break;
			case BATT_TEMP:
				bc->bat_temp_deci_c = DIV_ROUND_CLOSEST((s32)val, 10);
				break;
			case BATT_TECHNOLOGY:
				bc->bat_tech = val;
				break;
			case BATT_CHG_COUNTER:
				bc->bat_chg_counter = val;
				break;
			case BATT_CYCLE_COUNT:
				bc->bat_cycle_count = val;
				break;
			case BATT_CHG_FULL_DESIGN:
				bc->bat_chg_full_design = val;
				break;
			case BATT_CHG_FULL:
				bc->bat_chg_full = val;
				break;
			case BATT_TTF_AVG:
				bc->bat_ttf_avg = val;
				break;
			case BATT_TTE_AVG:
				bc->bat_tte_avg = val;
				break;
			case BATT_RESISTANCE:
				bc->bat_resistance = val;
				break;
			case BATT_POWER_NOW:
				bc->bat_power_now = (s32)val;
				break;
			default:
				break;
			}
		}
		complete(&bc->ack);
		break;

	case BC_USB_STATUS_GET:
		if (payload_len < sizeof(resp->intval))
			return;
		prop = le32_to_cpu(resp->intval.property_id);
		bc->last_err = (s32)le32_to_cpu(resp->intval.ret_code);
		val = le32_to_cpu(resp->intval.value);
		if (!bc->last_err) {
			switch (prop) {
			case USB_ONLINE:
				bc->usb_online = val;
				break;
			case USB_VOLT_NOW:
				bc->usb_volt_now = val;
				break;
			case USB_VOLT_MAX:
				bc->usb_volt_max = val;
				break;
			case USB_CURR_NOW:
				bc->usb_curr_now = (s32)val;
				break;
			case USB_CURR_MAX:
				bc->usb_curr_max = val;
				break;
			case USB_INPUT_CURR_LIMIT:
				bc->usb_icl = val;
				break;
			case USB_TYPE:
			case USB_ADAP_TYPE:
				bc->usb_type = val;
				break;
			case USB_MOISTURE_DET_EN:
				bc->usb_moisture_en = val;
				break;
			case USB_MOISTURE_DET_STS:
				bc->usb_moisture_sts = val;
				break;
			case USB_REAL_TYPE:
				bc->usb_real_type = val;
				break;
			case USB_TYPEC_COMPLIANT:
				bc->usb_typec_compliant = val;
				break;
			case USB_SMB1394_MASTER_PRESENT:
				bc->smb1394_master_present = (val == 1) ? 1 : 0;
				break;
			case USB_SMB1394_MASTER_WORK_OK:
				bc->smb1394_master_work = (val == 1) ? 1 : 0;
				break;
			case USB_SMB1394_SLAVE_PRESENT:
				bc->smb1394_slave_present = (val == 1) ? 1 : 0;
				break;
			case USB_SMB1394_SLAVE_WORK_OK:
				bc->smb1394_slave_work = (val == 1) ? 1 : 0;
				break;
			default:
				break;
			}
		}
		complete(&bc->ack);
		break;

	case BC_SET_NOTIFY_REQ:
	case BC_BATTERY_STATUS_SET:
	case BC_USB_STATUS_SET:
	case BC_SHIP_MODE_REQ_SET:
	default:
		bc->last_err = 0;
		complete(&bc->ack);
		break;
	}
}

static void mu5250_bc_fg_settle_worker(struct work_struct *work)
{
	struct mu5250_bc_dev *bc = container_of(to_delayed_work(work),
						struct mu5250_bc_dev, fg_settle_work);
	u32 prev_soc;
	bool was_ready;

	if (!bc->service_up)
		return;

	prev_soc = bc->bat_capacity;
	was_ready = bc->fg_ready;

	WRITE_ONCE(bc->bat_prop_ts[BATT_STATUS], 0);
	WRITE_ONCE(bc->bat_prop_ts[BATT_VOLT_NOW], 0);
	WRITE_ONCE(bc->bat_prop_ts[BATT_CURR_NOW], 0);
	WRITE_ONCE(bc->bat_prop_ts[BATT_CAPACITY], 0);

	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_STATUS);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_NOW);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CURR_NOW);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CAPACITY);

	if (!bc->fg_ready) {
		if (bc->fg_settle_tries < 3) {
			bc->fg_settle_tries++;
			schedule_delayed_work(&bc->fg_settle_work, msecs_to_jiffies(2000));
			return;
		}
		bc->bat_capacity = min_t(u32, DIV_ROUND_CLOSEST(bc->bat_raw_soc_x100, 100), 100U);
		bc->fg_ready = true;
	}

	if (!was_ready || bc->bat_capacity != prev_soc) {
		dev_info(bc->dev, "PM7550B FG settled: soc=%u%% vbat=%uuV icur=%duA\n",
			 bc->bat_capacity, bc->bat_volt_now, bc->bat_curr_now);
		if (bc->bat_psy)
			power_supply_changed(bc->bat_psy);
	}
}

static void mu5250_bc_init_worker(struct work_struct *work)
{
	struct mu5250_bc_dev *bc = container_of(work, struct mu5250_bc_dev, init_work);
	struct bc_set_notify_req req = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BC_SET_NOTIFY_REQ),
	};
	int ret;

	mutex_lock(&bc->lock);
	ret = mu5250_bc_xfer(bc, &req, sizeof(req));
	mutex_unlock(&bc->lock);
	if (ret) {
		dev_warn(bc->dev, "BC_SET_NOTIFY_REQ failed: %d\n", ret);
		return;
	}

	msleep(200);

	/* Initial full telemetry & dual SMB1394 probe */
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_PRESENT);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_HEALTH);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_SOH);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_RESISTANCE);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_FULL_DESIGN);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_FULL);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_CTRL_LIM_MAX);
	(void)mu5250_bc_apply_fcc(bc);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_CTRL_LIM);
	(void)mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_MODEL_NAME);
	mu5250_bc_refresh_summary(bc);
	mu5250_bc_poll_dual_smb1394(bc, true);
	WRITE_ONCE(bc->vbus_ready, true);
	mu5250_notify_dwc3_vbus(bc, true);

	dev_info(bc->dev,
		 "PM7550B + Dual SMB1394 online: soc=%u%%(ready=%d) fcc=%u/%uuA vbat=%uuV vbus=%uuV smb1394=[master:%u/%u, slave:%u/%u]\n",
		 bc->bat_capacity, bc->fg_ready ? 1 : 0,
		 bc->applied_fcc_ua, bc->fcc_max_ua,
		 bc->bat_volt_now, bc->usb_volt_now,
		 bc->smb1394_master_present, bc->smb1394_master_work,
		 bc->smb1394_slave_present, bc->smb1394_slave_work);

	bc->fg_settle_tries = 0;
	schedule_delayed_work(&bc->fg_settle_work,
			      msecs_to_jiffies(bc->fg_ready ? 4000 : 2000));

	if (bc->bat_psy)
		power_supply_changed(bc->bat_psy);
	if (bc->usb_psy)
		power_supply_changed(bc->usb_psy);
}

static void mu5250_bc_vbus_worker(struct work_struct *work)
{
	struct mu5250_bc_dev *bc = container_of(work, struct mu5250_bc_dev, vbus_work);

	if (!bc->service_up)
		return;

	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_ONLINE);
	(void)mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_VOLT_NOW);
	WRITE_ONCE(bc->vbus_ready, true);
	mu5250_notify_dwc3_vbus(bc, false);
}

static void mu5250_bc_pdr_notify(void *priv, int state)
{
	struct mu5250_bc_dev *bc = priv;

	if (state == SERVREG_SERVICE_STATE_UP) {
		bc->subsys_up_jiffies = jiffies ? jiffies : 1UL;
		bc->fg_ready = false;
		bc->service_up = true;
		schedule_work(&bc->init_work);
	} else {
		bc->service_up = false;
		bc->fg_ready = false;
	}
}

/* --- Standard /sys/class/power_supply/{battery,usb} --- */

static const enum power_supply_property mu5250_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT,
	POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
	POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
};

static int mu5250_bat_get_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct mu5250_bc_dev *bc = power_supply_get_drvdata(psy);

	if (!bc->service_up)
		return -EAGAIN;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_STATUS);
		val->intval = bc->bat_status;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_HEALTH);
		val->intval = bc->bat_health;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_PRESENT);
		val->intval = bc->bat_present;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_TYPE);
		val->intval = bc->bat_chg_type;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!bc->bat_volt_now)
			mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_NOW);
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CAPACITY);
		if (!bc->fg_ready)
			return -EAGAIN;
		val->intval = bc->bat_capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_OCV);
		val->intval = bc->bat_volt_ocv;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_NOW);
		val->intval = bc->bat_volt_now;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_VOLT_MAX);
		val->intval = bc->bat_volt_max;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CURR_NOW);
		val->intval = bc->bat_curr_now;
		break;
	case POWER_SUPPLY_PROP_POWER_NOW:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_POWER_NOW);
		val->intval = bc->bat_power_now;
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT:
		val->intval = bc->curr_thermal_level;
		break;
	case POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX:
		if (!bc->bat_chg_ctrl_lim_max)
			mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_CTRL_LIM_MAX);
		val->intval = bc->num_thermal_levels;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_TEMP);
		val->intval = bc->bat_temp_deci_c;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_TECHNOLOGY);
		val->intval = bc->bat_tech ? bc->bat_tech : POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_COUNTER);
		val->intval = bc->bat_chg_counter;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CYCLE_COUNT);
		val->intval = bc->bat_cycle_count;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_FULL_DESIGN);
		val->intval = bc->bat_chg_full_design;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_CHG_FULL);
		val->intval = bc->bat_chg_full;
		break;
	case POWER_SUPPLY_PROP_MODEL_NAME:
		if (!bc->bat_model[0])
			mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_MODEL_NAME);
		val->strval = bc->bat_model[0] ? bc->bat_model : "MU5250-10000mAh";
		break;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_AVG:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_TTF_AVG);
		val->intval = bc->bat_ttf_avg;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG:
		mu5250_bc_get_prop(bc, BC_BATTERY_STATUS_GET, BATT_TTE_AVG);
		val->intval = bc->bat_tte_avg;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int mu5250_bat_set_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       const union power_supply_propval *val)
{
	struct mu5250_bc_dev *bc = power_supply_get_drvdata(psy);
	u32 lvl, prev_lvl, prev_fcc;
	int ret;

	if (psp != POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT)
		return -EINVAL;
	if (!bc->num_thermal_levels)
		return 0;
	if (val->intval < 0 || (u32)val->intval > bc->num_thermal_levels)
		return -EINVAL;

	lvl = (u32)val->intval;
	prev_lvl = bc->curr_thermal_level;
	prev_fcc = bc->target_fcc_ua;

	bc->curr_thermal_level = lvl;
	bc->target_fcc_ua = bc->fcc_max_ua - lvl * THERMAL_MITIGATION_STEP_UA;

	ret = mu5250_bc_apply_fcc(bc);
	if (ret < 0) {
		bc->curr_thermal_level = prev_lvl;
		bc->target_fcc_ua = prev_fcc;
	}
	return ret;
}

static int mu5250_bat_prop_writeable(struct power_supply *psy,
				     enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT;
}

static const struct power_supply_desc mu5250_bat_psy_desc = {
	.name			= "battery",
	.type			= POWER_SUPPLY_TYPE_BATTERY,
	.properties		= mu5250_bat_props,
	.num_properties		= ARRAY_SIZE(mu5250_bat_props),
	.get_property		= mu5250_bat_get_prop,
	.set_property		= mu5250_bat_set_prop,
	.property_is_writeable	= mu5250_bat_prop_writeable,
};

static const enum power_supply_property mu5250_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_USB_TYPE,
};

static int mu5250_usb_get_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       union power_supply_propval *val)
{
	struct mu5250_bc_dev *bc = power_supply_get_drvdata(psy);

	if (!bc->service_up)
		return -EAGAIN;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_ONLINE);
		val->intval = bc->usb_online;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_VOLT_NOW);
		val->intval = bc->usb_volt_now;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_VOLT_MAX);
		val->intval = bc->usb_volt_max;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_CURR_NOW);
		val->intval = bc->usb_curr_now;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_CURR_MAX);
		val->intval = bc->usb_curr_max;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_INPUT_CURR_LIMIT);
		val->intval = bc->usb_icl;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		mu5250_bc_get_prop(bc, BC_USB_STATUS_GET, USB_ADAP_TYPE);
		val->intval = (bc->usb_type <= POWER_SUPPLY_USB_TYPE_PD_PPS) ?
			      bc->usb_type : POWER_SUPPLY_USB_TYPE_PD;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int mu5250_usb_set_prop(struct power_supply *psy,
			       enum power_supply_property psp,
			       const union power_supply_propval *val)
{
	struct mu5250_bc_dev *bc = power_supply_get_drvdata(psy);
	int ret;

	if (psp != POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT)
		return -EINVAL;

	ret = mu5250_bc_set_prop(bc, BC_USB_STATUS_SET, USB_INPUT_CURR_LIMIT,
				 (u32)max(0, val->intval));
	if (!ret)
		bc->usb_icl = (u32)max(0, val->intval);
	return ret;
}

static int mu5250_usb_prop_writeable(struct power_supply *psy,
				     enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT;
}

static const struct power_supply_desc mu5250_usb_psy_desc = {
	.name			= "usb",
	.type			= POWER_SUPPLY_TYPE_USB,
	.properties		= mu5250_usb_props,
	.num_properties		= ARRAY_SIZE(mu5250_usb_props),
	.get_property		= mu5250_usb_get_prop,
	.set_property		= mu5250_usb_set_prop,
	.property_is_writeable	= mu5250_usb_prop_writeable,
	.usb_types		= BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
				  BIT(POWER_SUPPLY_USB_TYPE_SDP)     |
				  BIT(POWER_SUPPLY_USB_TYPE_DCP)     |
				  BIT(POWER_SUPPLY_USB_TYPE_CDP)     |
				  BIT(POWER_SUPPLY_USB_TYPE_ACA)     |
				  BIT(POWER_SUPPLY_USB_TYPE_C)       |
				  BIT(POWER_SUPPLY_USB_TYPE_PD)      |
				  BIT(POWER_SUPPLY_USB_TYPE_PD_DRP)  |
				  BIT(POWER_SUPPLY_USB_TYPE_PD_PPS)  |
				  BIT(POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID),
};

/* --- /sys/class/qcom-battery/<attr> class attributes --- */

static const char * const qc_usb_type_names[] = {
	"Unknown", "SDP", "DCP", "CDP", "ACA", "C", "PD", "PD_DRP", "PD_PPS", "BrickID"
};

static ssize_t soh_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_SOH);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->bat_soh : 100);
}
static CLASS_ATTR_RO(soh);

static ssize_t resistance_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_RESISTANCE);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->bat_resistance : 0);
}
static CLASS_ATTR_RO(resistance);

static ssize_t restrict_chg_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", (g_bc && g_bc->restrict_chg) ? 1 : 0);
}

static ssize_t restrict_chg_store(const struct class *c, const struct class_attribute *attr,
				  const char *buf, size_t count)
{
	bool val, prev;
	int ret;

	if (!g_bc)
		return -ENODEV;
	if (kstrtobool(buf, &val) < 0)
		return -EINVAL;

	prev = g_bc->restrict_chg;
	g_bc->restrict_chg = val;
	ret = mu5250_bc_apply_fcc(g_bc);
	if (ret < 0) {
		g_bc->restrict_chg = prev;
		return ret;
	}
	return count;
}
static CLASS_ATTR_RW(restrict_chg);

static ssize_t restrict_cur_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->restrict_cur_ua : DEFAULT_RESTRICT_CUR_UA);
}

static ssize_t restrict_cur_store(const struct class *c, const struct class_attribute *attr,
				  const char *buf, size_t count)
{
	u32 val, prev;
	int ret;

	if (!g_bc)
		return -ENODEV;
	if (kstrtou32(buf, 10, &val) < 0)
		return -EINVAL;
	if (val > g_bc->fcc_max_ua)
		val = g_bc->fcc_max_ua;

	prev = g_bc->restrict_cur_ua;
	g_bc->restrict_cur_ua = val;
	if (g_bc->restrict_chg) {
		ret = mu5250_bc_apply_fcc(g_bc);
		if (ret < 0) {
			g_bc->restrict_cur_ua = prev;
			return ret;
		}
	}
	return count;
}
static CLASS_ATTR_RW(restrict_cur);

static ssize_t ship_mode_en_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", (g_bc && g_bc->ship_mode_en) ? 1 : 0);
}

static ssize_t ship_mode_en_store(const struct class *c, const struct class_attribute *attr,
				  const char *buf, size_t count)
{
	struct bc_ship_mode_req req = {
		.hdr.owner = cpu_to_le32(PMIC_GLINK_OWNER_BATTMGR),
		.hdr.type = cpu_to_le32(PMIC_GLINK_REQ_RESP),
		.hdr.opcode = cpu_to_le32(BC_SHIP_MODE_REQ_SET),
		.ship_mode_type = cpu_to_le32(0),
	};
	bool val;

	if (!g_bc)
		return -ENODEV;
	if (kstrtobool(buf, &val) < 0)
		return -EINVAL;

	if (val) {
		mutex_lock(&g_bc->lock);
		(void)mu5250_bc_xfer(g_bc, &req, sizeof(req));
		mutex_unlock(&g_bc->lock);
	}
	g_bc->ship_mode_en = val;
	return count;
}
static CLASS_ATTR_RW(ship_mode_en);

static ssize_t usb_real_type_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	u32 t = 0;

	if (g_bc) {
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_REAL_TYPE);
		t = g_bc->usb_real_type;
	}
	if (t < ARRAY_SIZE(qc_usb_type_names))
		return sysfs_emit(buf, "%s\n", qc_usb_type_names[t]);
	return sysfs_emit(buf, "PD\n");
}
static CLASS_ATTR_RO(usb_real_type);

static ssize_t usb_typec_compliant_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_TYPEC_COMPLIANT);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->usb_typec_compliant : 1);
}
static CLASS_ATTR_RO(usb_typec_compliant);

static ssize_t moisture_detection_en_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_MOISTURE_DET_EN);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->usb_moisture_en : 1);
}
static CLASS_ATTR_RO(moisture_detection_en);

static ssize_t moisture_detection_status_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_MOISTURE_DET_STS);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->usb_moisture_sts : 0);
}
static CLASS_ATTR_RO(moisture_detection_status);

static ssize_t smb1394_master_present_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, true);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->smb1394_master_present : 0);
}
static CLASS_ATTR_RO(smb1394_master_present);

static ssize_t smb1394_master_work_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, true);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->smb1394_master_work : 0);
}
static CLASS_ATTR_RO(smb1394_master_work);

static ssize_t smb1394_slave_present_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, true);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->smb1394_slave_present : 0);
}
static CLASS_ATTR_RO(smb1394_slave_present);

static ssize_t smb1394_slave_work_show(const struct class *c, const struct class_attribute *attr, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, true);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->smb1394_slave_work : 0);
}
static CLASS_ATTR_RO(smb1394_slave_work);

static struct attribute *qcom_battery_class_attrs[] = {
	&class_attr_soh.attr,
	&class_attr_resistance.attr,
	&class_attr_restrict_chg.attr,
	&class_attr_restrict_cur.attr,
	&class_attr_ship_mode_en.attr,
	&class_attr_usb_real_type.attr,
	&class_attr_usb_typec_compliant.attr,
	&class_attr_moisture_detection_en.attr,
	&class_attr_moisture_detection_status.attr,
	&class_attr_smb1394_master_present.attr,
	&class_attr_smb1394_master_work.attr,
	&class_attr_smb1394_slave_present.attr,
	&class_attr_smb1394_slave_work.attr,
	NULL,
};
ATTRIBUTE_GROUPS(qcom_battery_class);

static const struct class qcom_battery_class = {
	.name = "qcom-battery",
	.class_groups = qcom_battery_class_groups,
};

/* --- SY6998 18W OTG Powerbank Type-C + USB-PD + QC Fast-Charge Engine --- */

/* Standard TCPCI + Silergy SY6998 vendor registers (reverse-engineered from stock 5.15) */
#define SY6998_REG_DEVICE_ID		0x04
#define SY6998_REG_ALERT		0x10 /* 16-bit LE */
#define SY6998_REG_ALERT_MASK		0x12 /* 16-bit LE */
#define SY6998_REG_TCPC_CTRL		0x19 /* bit 0: plug orientation (0=CC1, 1=CC2) */
#define SY6998_REG_ROLE_CTRL		0x1a /* 0x25 = Fixed Source, Rp=3.0A on CC1 & CC2 */
#define SY6998_REG_CC_STATUS		0x1d /* [1:0]=CC1, [3:2]=CC2 (2 = SRC.Rd) */
#define SY6998_REG_POWER_STATUS		0x1e /* bit 2: VBUS present */
#define SY6998_REG_FAULT_STATUS		0x1f
#define SY6998_REG_EXT_STATUS		0x20
#define SY6998_REG_COMMAND		0x23 /* 0x11 = WakeI2C, 0x99 = Look4Conn, 0xff = Sleep */
#define SY6998_REG_MSG_HDR_INFO		0x2e /* 0x0b = Source | PD_REV20 | DFP */
#define SY6998_REG_RX_DETECT		0x2f /* bit 0: SOP, bit 4: FC_DISABLE (0=QC on, 1=QC off), bit 5: HardRst */
#define SY6998_REG_RX_BYTE_CNT		0x30 /* Block read: [cnt, frame_type, hdr_lo, hdr_hi, obj...] */
#define SY6998_REG_TRANSMIT		0x50 /* [5:4]=retries (3), [2:0]=SOP (0) -> 0x30 */
#define SY6998_REG_TX_BYTE_CNT		0x51 /* Block write: [cnt, hdr_lo, hdr_hi, obj...] */
#define SY6998_REG_VBUS_COARSE		0x81 /* 80 mV/LSB */
#define SY6998_REG_PORTC_CTRL		0x82 /* [7:5]=VBUS fine (20 mV/LSB), bit 0=PORTC_EN */
#define SY6998_REG_IBOOST		0x83 /* [7:1]=IBOOST (50 mA/LSB) */
#define SY6998_REG_VENDOR_QC_STS	0x85 /* bit 2: QC/HV fast-charge active */

/* TCPCI ALERT bits */
#define SY_ALERT_CC_STATUS		BIT(0)
#define SY_ALERT_POWER_STATUS		BIT(1)
#define SY_ALERT_RX_STATUS		BIT(2)
#define SY_ALERT_RX_HARD_RESET		BIT(3)
#define SY_ALERT_TX_FAILED		BIT(4)
#define SY_ALERT_TX_DISCARDED		BIT(5)
#define SY_ALERT_TX_SUCCESS		BIT(6)
#define SY_ALERT_FAULT			BIT(9)
#define SY_ALERT_RX_BUF_OVF		BIT(10)
#define SY_ALERT_VENDOR			BIT(15)

/* USB-PD Rev 2.0 / 3.0 wire constants */
#define SY_PD_CTRL_GOODCRC		0x01
#define SY_PD_CTRL_GOTOMIN		0x02
#define SY_PD_CTRL_ACCEPT		0x03
#define SY_PD_CTRL_REJECT		0x04
#define SY_PD_CTRL_PING			0x05
#define SY_PD_CTRL_PS_RDY		0x06
#define SY_PD_CTRL_GET_SOURCE_CAP	0x07
#define SY_PD_CTRL_GET_SINK_CAP		0x08
#define SY_PD_CTRL_DR_SWAP		0x09
#define SY_PD_CTRL_PR_SWAP		0x0a
#define SY_PD_CTRL_VCONN_SWAP		0x0b
#define SY_PD_CTRL_WAIT			0x0c
#define SY_PD_CTRL_SOFT_RESET		0x0d
#define SY_PD_CTRL_NOT_SUPPORTED	0x10

#define SY_PD_DATA_SOURCE_CAP		0x01
#define SY_PD_DATA_REQUEST		0x02
#define SY_PD_DATA_BIST			0x03
#define SY_PD_DATA_SINK_CAP		0x04
#define SY_PD_DATA_VENDOR_DEF		0x0f

/* Stock live_fdt.dts exact Fixed Source PDOs: 5V/3A (15W) + 9V/2A (18W) */
#define SY_PDO_FIXED_5V_3A		0x0001912cU
#define SY_PDO_FIXED_5V_2A		0x000190c8U
#define SY_PDO_FIXED_9V_2A		0x0002d0c8U

#define SY_PD_MAX_CAPS_RETRIES		25

static void sy6998_trace_add(struct mu5250_sy6998_dev *sy, const char *tag,
			     u16 alert, u16 hdr, u32 val)
{
	struct sy6998_trace_ent *e = &sy->trace[sy->trace_head % SY6998_TRACE_MAX];

	e->ts_ms = jiffies_to_msecs(jiffies);
	e->alert = alert;
	e->hdr = hdr;
	e->val = val;
	e->cc = sy->last_cc_raw;
	e->state = (u8)sy->sm_state;
	strscpy(e->tag, tag, sizeof(e->tag));
	sy->trace_head = (sy->trace_head + 1U) % SY6998_TRACE_MAX;
	if (sy->trace_count < SY6998_TRACE_MAX)
		sy->trace_count++;
}

static int sy6998_read_block(struct mu5250_sy6998_dev *sy, u8 reg, u8 len, void *buf)
{
	int i, ret = -EIO;

	mutex_lock(&sy->i2c_lock);
	for (i = 0; i < 5; i++) {
		ret = i2c_smbus_read_i2c_block_data(sy->client, reg, len, buf);
		if (ret >= 0) {
			ret = 0;
			break;
		}
		udelay(150);
	}
	mutex_unlock(&sy->i2c_lock);
	return ret;
}

static int sy6998_write_block(struct mu5250_sy6998_dev *sy, u8 reg, u8 len, const void *buf)
{
	int i, ret = -EIO;

	mutex_lock(&sy->i2c_lock);
	for (i = 0; i < 5; i++) {
		ret = i2c_smbus_write_i2c_block_data(sy->client, reg, len, buf);
		if (ret >= 0) {
			ret = 0;
			break;
		}
		udelay(150);
	}
	mutex_unlock(&sy->i2c_lock);
	return ret;
}

static int sy6998_read8(struct mu5250_sy6998_dev *sy, u8 reg, u8 *val)
{
	return sy6998_read_block(sy, reg, 1, val);
}

static int sy6998_write8(struct mu5250_sy6998_dev *sy, u8 reg, u8 val)
{
	return sy6998_write_block(sy, reg, 1, &val);
}

static int sy6998_read16(struct mu5250_sy6998_dev *sy, u8 reg, u16 *val)
{
	__le16 tmp = 0;
	int ret = sy6998_read_block(sy, reg, 2, &tmp);

	if (ret == 0)
		*val = le16_to_cpu(tmp);
	return ret;
}

static int sy6998_write16(struct mu5250_sy6998_dev *sy, u8 reg, u16 val)
{
	__le16 tmp = cpu_to_le16(val);

	return sy6998_write_block(sy, reg, 2, &tmp);
}

static int sy6998_update_bits(struct mu5250_sy6998_dev *sy, u8 reg, u8 mask, u8 val)
{
	u8 cur = 0, nxt;
	int ret;

	ret = sy6998_read8(sy, reg, &cur);
	if (ret < 0)
		return ret;
	nxt = (cur & ~mask) | (val & mask);
	if (nxt == cur)
		return 0;
	return sy6998_write8(sy, reg, nxt);
}

/*
 * Stock sy6998_set_fc_ctrl(sy, disable_qc):
 *   reg 0x2F bit 4 = 0 -> hardware D+/D- QC2.0/QC3.0/AFC/FCP fast-charge ENABLED
 *   reg 0x2F bit 4 = 1 -> hardware D+/D- QC2.0/QC3.0/AFC/FCP fast-charge DISABLED (used once PD contract is up)
 */
static int sy6998_set_fc_disable(struct mu5250_sy6998_dev *sy, bool disable_qc)
{
	sy->qc_hv_disabled = disable_qc;
	return sy6998_update_bits(sy, SY6998_REG_RX_DETECT, 0x10, disable_qc ? 0x10 : 0x00);
}

static int sy6998_set_rx_detect(struct mu5250_sy6998_dev *sy, bool enable_pd_rx)
{
	/* Preserve bit 4 (FC_DISABLE), control bit 0 (SOP) + bit 5 (HardReset) */
	return sy6998_update_bits(sy, SY6998_REG_RX_DETECT, 0xef, enable_pd_rx ? 0x21 : 0x00);
}

/*
 * Exact stock pd_tcp_notifier_call(TCP_NOTIFY_SOURCE_VBUS) programming:
 *   - VBUS boost voltage includes +150 mV cable/switch drop compensation:
 *       reg 0x81 = (mv + 150) / 80
 *       reg 0x82[7:5] = (((mv + 150) % 80) / 20) << 5
 *   - IBOOST limit includes +300 mA margin:
 *       reg 0x83[7:1] = ((max(ma, 500) + 300) / 50) << 1
 *   - reg 0x82 bit 0 = PORTC_EN (1 = VBUS output enabled, 0 = VBUS off)
 */
static int sy6998_apply_source_vbus(struct mu5250_sy6998_dev *sy, u32 mv, u32 ma)
{
	u32 comp_mv, comp_ma, v_coarse, v_fine, i_code;
	int ret;

	if (mv == 0) {
		ret = sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0x01, 0x00);
		/* Reset boost target back to safe 5.15V while off */
		(void)sy6998_write8(sy, SY6998_REG_VBUS_COARSE, 5150 / 80);
		(void)sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0xe0,
					 (u8)(((5150 % 80) / 20) << 5));
		sy->vbus_set_mv = 0;
		sy->iboost_set_ma = 0;
		return ret;
	}

	comp_mv = clamp_val(mv + 150U, 4500U, 12400U);
	comp_ma = clamp_val(max_t(u32, ma, 500U) + 300U, 800U, 3600U);
	v_coarse = comp_mv / 80U;
	v_fine = ((comp_mv % 80U) / 20U) << 5;
	i_code = ((comp_ma / 50U) << 1) & 0xfeU;

	ret = sy6998_write8(sy, SY6998_REG_VBUS_COARSE, (u8)v_coarse);
	if (ret < 0)
		return ret;
	ret = sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0xe0, (u8)v_fine);
	if (ret < 0)
		return ret;
	ret = sy6998_update_bits(sy, SY6998_REG_IBOOST, 0xfe, (u8)i_code);
	if (ret < 0)
		return ret;
	ret = sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0x01, 0x01);
	if (ret == 0) {
		sy->vbus_set_mv = mv;
		sy->iboost_set_ma = ma;
	}
	return ret;
}

static u16 sy6998_make_pd_hdr(struct mu5250_sy6998_dev *sy, u8 msg_type, u8 n_objs)
{
	u16 rev = (u16)clamp_val(sy->pd_rev, 1U, 2U);

	/* Source (bit 8) | SpecRev (bits 7:6) | DFP (bit 5) */
	return (u16)(0x0120U | (rev << 6) | (msg_type & 0x1fU) |
		     (((u16)(sy->tx_msg_id & 0x7U)) << 9) |
		     (((u16)(n_objs & 0x7U)) << 12));
}

static int sy6998_pd_transmit(struct mu5250_sy6998_dev *sy, u8 msg_type,
			      const u32 *objs, u8 n_objs,
			      enum sy6998_pending_tx tag)
{
	u8 tx_buf[31];
	u16 hdr;
	u8 i, payload_len, tx_ctrl;
	int ret;

	if (n_objs > 7)
		return -EINVAL;

	hdr = sy6998_make_pd_hdr(sy, msg_type, n_objs);
	payload_len = (u8)(n_objs * 4U);
	tx_buf[0] = (u8)(2U + payload_len);
	tx_buf[1] = (u8)(hdr & 0xffU);
	tx_buf[2] = (u8)((hdr >> 8) & 0xffU);

	for (i = 0; i < n_objs; i++) {
		__le32 le_obj = cpu_to_le32(objs[i]);

		memcpy(&tx_buf[3U + i * 4U], &le_obj, 4);
	}

	ret = sy6998_write_block(sy, SY6998_REG_TX_BYTE_CNT, (u8)(3U + payload_len), tx_buf);
	if (ret < 0)
		return ret;

	/* USB-PD 6.7.1 & stock pd_send_message: advance MessageIDCounter on every transmit */
	sy->tx_msg_id = (sy->tx_msg_id + 1U) & 0x7U;
	sy->pending_tx = tag;
	/* Match stock pd_send_message: nRetryCount = 2 (0x20) in PD 3.0, 3 (0x30) in PD 2.0 */
	tx_ctrl = (sy->pd_rev >= 2U) ? 0x20U : 0x30U;
	sy6998_trace_add(sy, "TX", 0, hdr, n_objs ? objs[0] : (u32)tag);
	return sy6998_write8(sy, SY6998_REG_TRANSMIT, tx_ctrl);
}

static void sy6998_reply_unsupported(struct mu5250_sy6998_dev *sy)
{
	u8 ctrl = (sy->pd_rev >= 2U) ? SY_PD_CTRL_NOT_SUPPORTED : SY_PD_CTRL_REJECT;

	(void)sy6998_pd_transmit(sy, ctrl, NULL, 0, SY_TX_CTRL_REPLY);
}

static bool sy6998_allow_hv_18w(void)
{
	/* Honour stock JEITA / SOC limits (9V/2A 18W when SOC > 25% and T_bat < 54C) */
	if (!g_bc)
		return true;
	if (g_bc->bat_capacity > 0 && g_bc->bat_capacity <= 25)
		return false;
	if (g_bc->bat_temp_deci_c >= 540 || g_bc->bat_temp_deci_c <= 0)
		return false;
	return true;
}

static int sy6998_send_source_caps(struct mu5250_sy6998_dev *sy)
{
	u32 pdos[2];
	u8 n_pdos;

	if (sy6998_allow_hv_18w()) {
		pdos[0] = SY_PDO_FIXED_5V_3A;
		pdos[1] = SY_PDO_FIXED_9V_2A;
		n_pdos = 2;
	} else {
		pdos[0] = SY_PDO_FIXED_5V_2A;
		n_pdos = 1;
	}
	return sy6998_pd_transmit(sy, SY_PD_DATA_SOURCE_CAP, pdos, n_pdos, SY_TX_SOURCE_CAP);
}

static void sy6998_handle_detach_locked(struct mu5250_sy6998_dev *sy)
{
	sy6998_trace_add(sy, "DETACH", 0, 0, sy->vbus_set_mv);
	if (sy->device_attached || sy->vbus_set_mv > 0)
		dev_info(&sy->client->dev,
			 "SY6998 Type-C sink detached (cc=0x%02x, VBUS -> vSafe0V)\n",
			 sy->last_cc_raw);

	(void)sy6998_set_rx_detect(sy, false);
	(void)sy6998_apply_source_vbus(sy, 0, 0);
	(void)sy6998_set_fc_disable(sy, false);
	/* Re-assert Fixed Source Rp 3.0A on CC1 & CC2 ready for next plug-in */
	(void)sy6998_write8(sy, SY6998_REG_ROLE_CTRL, 0x25);

	sy->device_attached = false;
	sy->pd_contract = false;
	sy->pd_rev = 2;
	sy->pd_rev_synced = false;
	sy->pending_tx = SY_TX_NONE;
	sy->charger_type = 0;
	sy->target_mv = 0;
	sy->target_ma = 0;
	sy->req_mv = 0;
	sy->req_ma = 0;
	sy->caps_sent = 0;
	sy->cc_open_cnt = 0;
	sy->cc_open_since = 0;
	sy->tx_msg_id = 0;
	sy->last_rx_msg_id = -1;
	sy->sm_state = SY_SM_UNATTACHED;
	sy->state_ts = jiffies;
}

/*
 * Check Type-C CC state with stock Richtek TCPC "Fake Ra" BMC immunity:
 *   - While unattached / in ATTACH_WAIT: require SRC.Rd (0x02) on CC1 or CC2.
 *   - Once attached (VBUS on / PD active): 300 kHz USB-PD BMC 0V pulses pull the
 *     active CC line below 0.80V (Rp=3.0A threshold), causing CC_STATUS to read
 *     0x01 (SRC.Ra). Stock 5.15 explicitly ignores 0x01 ("Fake Ra") and ONLY
 *     treats continuous 0x00 (SRC.Open > 2.45V) for >= 30 ms across >= 3 checks
 *     as a genuine physical unplug!
 */
static bool sy6998_eval_cc_attached(struct mu5250_sy6998_dev *sy,
				    bool had_pd_traffic,
				    u8 *out_pol,
				    unsigned long *next_delay_ms)
{
	u8 cc_reg = 0, cc1, cc2, active_cc;

	if (sy6998_read8(sy, SY6998_REG_CC_STATUS, &cc_reg) < 0)
		return sy->device_attached;

	sy->last_cc_raw = cc_reg;

	/* Bit 5 = Looking4Connection */
	if (cc_reg & 0x20U)
		return sy->device_attached;

	cc1 = cc_reg & 0x03U;
	cc2 = (cc_reg >> 2) & 0x03U;

	if (!sy->device_attached) {
		if (cc1 == 0x02U || cc2 == 0x02U) {
			if (out_pol)
				*out_pol = (cc1 == 0x02U) ? 0U : 1U;
			sy->cc_open_cnt = 0;
			return true;
		}
		return false;
	}

	/* Already attached: inspect latched active CC pin */
	if (out_pol)
		*out_pol = sy->polarity;
	active_cc = (sy->polarity == 0U) ? cc1 : cc2;

	/* 0x02 = SRC.Rd, 0x01 = SRC.Ra (BMC 0V signaling pulse -> Fake Ra, still attached!) */
	if (active_cc != 0x00U || had_pd_traffic || sy->pending_tx != SY_TX_NONE) {
		sy->cc_open_cnt = 0;
		sy->cc_open_since = 0;
		return true;
	}

	/* Candidate SRC.Open (0x00): debounce over >= 30 ms and >= 3 samples */
	if (sy->cc_open_cnt == 0) {
		sy->cc_open_cnt = 1;
		sy->cc_open_since = jiffies;
		sy6998_trace_add(sy, "CC_OPEN?", 0, 0, cc_reg);
		if (next_delay_ms)
			*next_delay_ms = min_t(unsigned long, *next_delay_ms, 12UL);
		return true;
	}

	if (sy->cc_open_cnt < 250U)
		sy->cc_open_cnt++;

	if (sy->cc_open_cnt >= 3U &&
	    time_after_eq(jiffies, sy->cc_open_since + msecs_to_jiffies(30)))
		return false;

	if (next_delay_ms)
		*next_delay_ms = min_t(unsigned long, *next_delay_ms, 12UL);
	return true;
}

static void sy6998_handle_rx_pd_locked(struct mu5250_sy6998_dev *sy,
				       u16 rx_alert_bits,
				       unsigned long *next_delay_ms)
{
	u8 rx_buf[36];
	u8 cnt = 0, n_objs, msg_type, rx_mid, rx_rev;
	bool is_ext;
	u16 hdr;
	int ret;

	memset(rx_buf, 0, sizeof(rx_buf));
	ret = sy6998_read_block(sy, SY6998_REG_RX_BYTE_CNT, 2, rx_buf);
	if (ret == 0) {
		cnt = rx_buf[0];
		if (cnt >= 3U && cnt <= 31U)
			ret = sy6998_read_block(sy, SY6998_REG_RX_BYTE_CNT,
						(u8)(cnt + 1U), rx_buf);
		else
			ret = -EINVAL;
	}

	/*
	 * CRITICAL TCPCI Spec 4.4.5.2 & stock __tcpci_alert parity:
	 * Clear ALERT.RX_STATUS | ALERT.RX_BUF_OVF (0x0404) ONLY AFTER reading
	 * REG_RX_BYTE_CNT (0x30) so hardware unlocks the RX FIFO cleanly!
	 */
	if (rx_alert_bits)
		(void)sy6998_write16(sy, SY6998_REG_ALERT, rx_alert_bits);

	if (ret < 0 || rx_buf[1] != 0x00U)
		return;

	hdr = (u16)rx_buf[2] | ((u16)rx_buf[3] << 8);
	is_ext = (hdr & 0x8000U) != 0;
	n_objs = (hdr >> 12) & 0x7U;
	rx_mid = (hdr >> 9) & 0x7U;
	rx_rev = (hdr >> 6) & 0x3U;
	msg_type = hdr & 0x1fU;

	if (!(!is_ext && n_objs == 0 && msg_type == SY_PD_CTRL_SOFT_RESET)) {
		if ((s8)rx_mid == sy->last_rx_msg_id)
			return;
	}
	sy->last_rx_msg_id = (s8)rx_mid;
	sy->cc_open_cnt = 0;

	/* Partner speaks USB-PD -> lock out hardware D+/D- QC engine to prevent boost fight */
	if (!sy->qc_hv_disabled)
		(void)sy6998_set_fc_disable(sy, true);

	/* Sync PD Spec Revision on first Sink message (stock pd_handle_first_pd_command) */
	if (!sy->pd_rev_synced &&
	    !(!is_ext && n_objs == 0 && msg_type == SY_PD_CTRL_GOODCRC)) {
		sy->pd_rev = (u8)clamp_val(rx_rev, 1U, 2U);
		sy->pd_rev_synced = true;
	}

	/* Extended Messages (PD 3.0 chunked/unchunked queries): reply Not_Supported immediately */
	if (is_ext) {
		sy6998_trace_add(sy, "RX_EXT", rx_alert_bits, hdr, cnt);
		sy6998_reply_unsupported(sy);
		return;
	}

	/* Control Messages (n_objs == 0) */
	if (n_objs == 0) {
		sy6998_trace_add(sy, "RX_CTRL", rx_alert_bits, hdr, msg_type);
		switch (msg_type) {
		case SY_PD_CTRL_GOODCRC:
		case SY_PD_CTRL_ACCEPT:
		case SY_PD_CTRL_REJECT:
		case SY_PD_CTRL_PING:
		case SY_PD_CTRL_PS_RDY:
		case SY_PD_CTRL_WAIT:
		case SY_PD_CTRL_NOT_SUPPORTED:
			break;
		case SY_PD_CTRL_GET_SOURCE_CAP:
			(void)sy6998_send_source_caps(sy);
			*next_delay_ms = min_t(unsigned long, *next_delay_ms, 150UL);
			break;
		case SY_PD_CTRL_SOFT_RESET:
			sy->tx_msg_id = 0;
			sy->pd_contract = false;
			(void)sy6998_pd_transmit(sy, SY_PD_CTRL_ACCEPT, NULL, 0,
						 SY_TX_SOFT_RESET_ACCEPT);
			*next_delay_ms = min_t(unsigned long, *next_delay_ms, 25UL);
			break;
		case SY_PD_CTRL_GOTOMIN:
		case SY_PD_CTRL_PR_SWAP:
		case SY_PD_CTRL_DR_SWAP:
		case SY_PD_CTRL_VCONN_SWAP:
			/* Dedicated Mode-2 powerbank: reject role swaps cleanly */
			(void)sy6998_pd_transmit(sy, SY_PD_CTRL_REJECT, NULL, 0,
						 SY_TX_CTRL_REPLY);
			break;
		case SY_PD_CTRL_GET_SINK_CAP:
		default:
			/*
			 * Reply Not_Supported (PD 3.0) / Reject (PD 2.0) to ALL other
			 * Control queries (Get_Source_Cap_Extended, Get_Status, FR_Swap,
			 * Get_PPS_Status, Get_Country_Codes, Get_Source_Info, Revision, etc.)
			 * so the phone's 24-30 ms SenderResponseTimer NEVER expires!
			 */
			sy6998_reply_unsupported(sy);
			break;
		}
		return;
	}

	/* Data Messages (n_objs >= 1) */
	if (msg_type == SY_PD_DATA_REQUEST && cnt >= 7U) {
		u32 rdo = (u32)rx_buf[4] | ((u32)rx_buf[5] << 8) |
			  ((u32)rx_buf[6] << 16) | ((u32)rx_buf[7] << 24);
		u32 obj_pos = (rdo >> 28) & 0x7U;
		u32 op_ma = ((rdo >> 10) & 0x3ffU) * 10U;
		u32 max_ma = (rdo & 0x3ffU) * 10U;
		bool cap_mismatch = (rdo & BIT(26)) != 0;
		bool hv_ok = sy6998_allow_hv_18w();
		u32 sel_mv = 0, sel_lim_ma = 0;

		sy6998_trace_add(sy, "RX_REQ", rx_alert_bits, hdr, rdo);

		if (obj_pos == 1U) {
			sel_mv = 5000U;
			sel_lim_ma = hv_ok ? 3000U : 2000U;
		} else if (obj_pos == 2U && hv_ok) {
			sel_mv = 9000U;
			sel_lim_ma = 2000U;
		}

		/* Match stock pd_dpm_src_evaluate_request (honours BIT(26) CAP_MISMATCH!) */
		if (sel_mv > 0 && op_ma <= sel_lim_ma &&
		    (cap_mismatch || max_ma <= sel_lim_ma)) {
			sy->target_mv = sel_mv;
			sy->target_ma = sel_lim_ma;
			sy->req_mv = sel_mv;
			sy->req_ma = clamp_val(op_ma ? op_ma : sel_lim_ma, 500U, sel_lim_ma);
			sy->sm_state = SY_SM_WAIT_ACCEPT_ACK;
			sy->state_ts = jiffies;
			(void)sy6998_pd_transmit(sy, SY_PD_CTRL_ACCEPT, NULL, 0, SY_TX_ACCEPT);
			*next_delay_ms = min_t(unsigned long, *next_delay_ms, 35UL);
		} else {
			dev_info(&sy->client->dev,
				 "SY6998 rejecting RDO=0x%08x (pos=%u op=%umA max=%umA mis=%d)\n",
				 rdo, obj_pos, op_ma, max_ma, cap_mismatch ? 1 : 0);
			(void)sy6998_pd_transmit(sy, SY_PD_CTRL_REJECT, NULL, 0, SY_TX_REJECT);
			*next_delay_ms = min_t(unsigned long, *next_delay_ms, 150UL);
		}
	} else if (msg_type == SY_PD_DATA_VENDOR_DEF && cnt >= 7U) {
		u32 vdm = (u32)rx_buf[4] | ((u32)rx_buf[5] << 8) |
			  ((u32)rx_buf[6] << 16) | ((u32)rx_buf[7] << 24);

		sy6998_trace_add(sy, "RX_VDM", rx_alert_bits, hdr, vdm);
		if (vdm & 0x8000U) {
			/* Structured VDM Initiator REQ (bits [7:6] == 00b) -> reply NAK (10b) */
			if ((vdm & 0x00c0U) == 0x0000U) {
				u32 rx_ver = (vdm >> 13) & 0x3U;
				u32 tx_ver = (sy->pd_rev >= 2U) ? min_t(u32, rx_ver, 1U) : 0U;
				u32 nak_vdm = (vdm & ~0x60c0U) | (tx_ver << 13) | 0x0080U;

				(void)sy6998_pd_transmit(sy, SY_PD_DATA_VENDOR_DEF, &nak_vdm, 1,
							 SY_TX_VDM_NAK);
			}
		} else if (sy->pd_rev >= 2U) {
			sy6998_reply_unsupported(sy);
		}
	} else if (msg_type == SY_PD_DATA_BIST || msg_type == SY_PD_DATA_SINK_CAP) {
		sy6998_trace_add(sy, "RX_DATA", rx_alert_bits, hdr, msg_type);
	} else {
		/* Alert (0x06), Get_Country_Info (0x07), Enter_USB (0x08), etc. */
		sy6998_trace_add(sy, "RX_UNSUP", rx_alert_bits, hdr, msg_type);
		sy6998_reply_unsupported(sy);
	}
}

static void sy6998_process_step(struct mu5250_sy6998_dev *sy)
{
	unsigned long next_delay_ms = 250;
	bool had_pd_traffic = false;
	bool sink_on_cc;
	u8 pol = 0, qc_st = 0;
	int drain;

	mutex_lock(&sy->lock);
	if (!sy->otg_powerbank_on || sy->sm_state == SY_SM_DISABLED) {
		mutex_unlock(&sy->lock);
		return;
	}

	/*
	 * 1. Drain all latched TCPCI alerts in a bounded loop so falling-edge
	 *    GPIO87 (ALERT#) can never stay stuck low across back-to-back PD frames.
	 */
	for (drain = 0; drain < 12; drain++) {
		u16 alert = 0, pre_clear, rx_clear;
		u8 ext_st = 0, fault = 0;

		if (sy6998_read16(sy, SY6998_REG_ALERT, &alert) < 0 || alert == 0) {
			if (sy->intr_gpiod && gpiod_get_value_cansleep(sy->intr_gpiod) > 0) {
				udelay(120);
				if (sy6998_read16(sy, SY6998_REG_ALERT, &alert) < 0 || alert == 0)
					break;
			} else {
				break;
			}
		}

		if ((alert & SY_ALERT_POWER_STATUS) &&
		    sy6998_read8(sy, SY6998_REG_EXT_STATUS, &ext_st) == 0 &&
		    (ext_st & 0x01U))
			alert |= SY_ALERT_VENDOR;

		/* Clear everything EXCEPT RX_STATUS | RX_BUF_OVF (0x0404) before reading 0x30 */
		rx_clear = alert & (SY_ALERT_RX_STATUS | SY_ALERT_RX_BUF_OVF);
		pre_clear = alert & ~(SY_ALERT_RX_STATUS | SY_ALERT_RX_BUF_OVF);
		if (pre_clear)
			(void)sy6998_write16(sy, SY6998_REG_ALERT, pre_clear);

		if (alert & SY_ALERT_FAULT) {
			if (sy6998_read8(sy, SY6998_REG_FAULT_STATUS, &fault) == 0 && fault) {
				(void)sy6998_write8(sy, SY6998_REG_FAULT_STATUS, fault);
				sy6998_trace_add(sy, "FAULT", alert, 0, fault);
			}
		}

		/* 2. Handle Hard Reset received from Sink */
		if (alert & SY_ALERT_RX_HARD_RESET) {
			if (rx_clear)
				(void)sy6998_write16(sy, SY6998_REG_ALERT, rx_clear);
			sy6998_trace_add(sy, "HARDRST", alert, 0, sy->hard_reset_cnt + 1U);
			dev_info(&sy->client->dev, "SY6998 received PD Hard Reset from sink\n");
			(void)sy6998_apply_source_vbus(sy, 0, 0);
			sy->pd_contract = false;
			sy->pd_rev = 2;
			sy->pd_rev_synced = false;
			sy->pending_tx = SY_TX_NONE;
			sy->tx_msg_id = 0;
			sy->last_rx_msg_id = -1;
			sy->caps_sent = 0;
			sy->cc_open_cnt = 0;
			sy->hard_reset_cnt++;
			sy->sm_state = SY_SM_HARD_RESET_OFF;
			sy->state_ts = jiffies;
			next_delay_ms = 750;
			goto out_sched;
		}

		/* 3. Process TX completions BEFORE RX_STATUS so coalesced GoodCRC + RX work */
		if (alert & SY_ALERT_TX_SUCCESS) {
			enum sy6998_pending_tx done_tx = sy->pending_tx;

			had_pd_traffic = true;
			sy->cc_open_cnt = 0;
			sy->pending_tx = SY_TX_NONE;
			sy6998_trace_add(sy, "TX_OK", alert, (u16)done_tx, sy->tx_msg_id);

			switch (done_tx) {
			case SY_TX_SOURCE_CAP:
				/* PD partner confirmed via GoodCRC -> lock out D+/D- QC engine */
				if (!sy->qc_hv_disabled)
					(void)sy6998_set_fc_disable(sy, true);
				sy->sm_state = SY_SM_WAIT_REQUEST;
				sy->state_ts = jiffies;
				next_delay_ms = min_t(unsigned long, next_delay_ms, 450UL);
				break;
			case SY_TX_ACCEPT:
				/* Wait tSrcTransition (30 ms) before slewing VBUS */
				sy->sm_state = SY_SM_TRANSITION_SUPPLY;
				sy->state_ts = jiffies;
				next_delay_ms = min_t(unsigned long, next_delay_ms, 30UL);
				break;
			case SY_TX_PS_RDY:
				sy->pd_contract = true;
				sy->charger_type = 3; /* PD */
				(void)sy6998_set_fc_disable(sy, true);
				sy->sm_state = SY_SM_SRC_READY;
				sy->state_ts = jiffies;
				dev_info(&sy->client->dev,
					 "SY6998 USB-PD %u.0 contract active: %u mV / %u mA (%u W)\n",
					 sy->pd_rev + 1U, sy->req_mv, sy->req_ma,
					 (sy->req_mv * sy->req_ma) / 1000000U);
				next_delay_ms = min_t(unsigned long, next_delay_ms, 500UL);
				break;
			case SY_TX_SOFT_RESET_ACCEPT:
				sy->caps_sent = 0;
				sy->sm_state = SY_SM_SEND_CAPS;
				sy->state_ts = jiffies - msecs_to_jiffies(130);
				next_delay_ms = min_t(unsigned long, next_delay_ms, 15UL);
				break;
			case SY_TX_REJECT:
				if (!sy->pd_contract) {
					sy->sm_state = SY_SM_WAIT_REQUEST;
					sy->state_ts = jiffies;
				}
				break;
			default:
				break;
			}
		} else if (alert & (SY_ALERT_TX_FAILED | SY_ALERT_TX_DISCARDED)) {
			enum sy6998_pending_tx fail_tx = sy->pending_tx;

			sy->pending_tx = SY_TX_NONE;
			sy6998_trace_add(sy, "TX_FAIL", alert, (u16)fail_tx, sy->caps_sent);
			if (fail_tx == SY_TX_SOURCE_CAP) {
				sy->sm_state = SY_SM_SEND_CAPS;
				sy->state_ts = jiffies;
				next_delay_ms = min_t(unsigned long, next_delay_ms, 150UL);
			} else if (fail_tx == SY_TX_ACCEPT || fail_tx == SY_TX_PS_RDY) {
				sy->caps_sent = 0;
				sy->sm_state = SY_SM_SEND_CAPS;
				sy->state_ts = jiffies;
				next_delay_ms = min_t(unsigned long, next_delay_ms, 100UL);
			}
		}

		/* 4. Process incoming USB-PD RX message (clears rx_clear after reading 0x30) */
		if (rx_clear) {
			had_pd_traffic = true;
			sy6998_handle_rx_pd_locked(sy, rx_clear, &next_delay_ms);
		}
	}

	/* 5. Check Vendor QC2.0/QC3.0/AFC/FCP fast-charge status (reg 0x85 bit 2) */
	if (!sy->pd_contract && sy->device_attached && !sy->qc_hv_disabled) {
		if (sy6998_read8(sy, SY6998_REG_VENDOR_QC_STS, &qc_st) == 0 && (qc_st & 0x04U)) {
			if (sy->charger_type != 2) {
				sy->charger_type = 2; /* QC */
				sy->req_mv = 9000;
				sy->req_ma = 2000;
				sy->sm_state = SY_SM_READY_NON_PD;
				sy6998_trace_add(sy, "QC_18W", 0, 0, qc_st);
				dev_info(&sy->client->dev,
					 "SY6998 QC/HV 18W fast-charge active (reg85=0x%02x)\n",
					 qc_st);
			}
		}
	}

	/* 6. Check Type-C CC attach/detach (with Fake Ra immunity + 30ms SRC.Open debounce) */
	sink_on_cc = sy6998_eval_cc_attached(sy, had_pd_traffic, &pol, &next_delay_ms);

	if (!sink_on_cc && sy->sm_state != SY_SM_UNATTACHED) {
		sy6998_handle_detach_locked(sy);
		next_delay_ms = 300;
		goto out_sched;
	}

	switch (sy->sm_state) {
	case SY_SM_UNATTACHED:
		if (sink_on_cc) {
			sy->polarity = pol;
			sy->sm_state = SY_SM_ATTACH_WAIT;
			sy->state_ts = jiffies;
			sy6998_trace_add(sy, "CC_WAIT", 0, pol, sy->last_cc_raw);
			next_delay_ms = 115; /* tCCDebounce */
		} else {
			next_delay_ms = 300;
		}
		break;

	case SY_SM_ATTACH_WAIT:
		if (time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(110))) {
			sy->polarity = pol;
			(void)sy6998_update_bits(sy, SY6998_REG_TCPC_CTRL, 0x01, pol ? 0x01 : 0x00);
			/* Stock sy6998_set_msg_header writes 0x0B to 0x2E (auto-GoodCRC Rev 2.0) */
			(void)sy6998_write8(sy, SY6998_REG_MSG_HDR_INFO, 0x0b);
			/* Allow hardware QC engine until first PD packet/GoodCRC arrives */
			(void)sy6998_set_fc_disable(sy, !sy6998_allow_hv_18w());
			(void)sy6998_set_rx_detect(sy, true);
			(void)sy6998_apply_source_vbus(sy, 5000, 3000);

			sy->device_attached = true;
			sy->pd_contract = false;
			sy->pd_rev = 2; /* Stock TCPC_FLAGS_PD_REV30 initial SpecRev = PD 3.0 */
			sy->pd_rev_synced = false;
			sy->charger_type = 1;
			sy->req_mv = 5000;
			sy->req_ma = 3000;
			sy->tx_msg_id = 0;
			sy->last_rx_msg_id = -1;
			sy->caps_sent = 0;
			sy->hard_reset_cnt = 0;
			sy->cc_open_cnt = 0;
			sy->sm_state = SY_SM_SEND_CAPS;
			/* Send first Source_Capabilities ~60 ms after VBUS 5V turn-on */
			sy->state_ts = jiffies - msecs_to_jiffies(85);
			sy6998_trace_add(sy, "ATTACH", 0, pol, sy->last_cc_raw);
			dev_info(&sy->client->dev,
				 "SY6998 Type-C sink attached on CC%u (cc=0x%02x) -> VBUS 5V/3A ON, starting PD 3.0/2.0 18W\n",
				 pol + 1U, sy->last_cc_raw);
			next_delay_ms = 60;
		} else {
			next_delay_ms = 35;
		}
		break;

	case SY_SM_HARD_RESET_OFF:
		if (time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(720))) {
			(void)sy6998_set_fc_disable(sy, !sy6998_allow_hv_18w());
			(void)sy6998_set_rx_detect(sy, true);
			(void)sy6998_apply_source_vbus(sy, 5000, 3000);
			sy->charger_type = 1;
			sy->req_mv = 5000;
			sy->req_ma = 3000;
			sy->sm_state = (sy->hard_reset_cnt <= 3) ?
				       SY_SM_SEND_CAPS : SY_SM_READY_NON_PD;
			sy->state_ts = jiffies - msecs_to_jiffies(80);
			next_delay_ms = 70;
		} else {
			next_delay_ms = 80;
		}
		break;

	case SY_SM_SEND_CAPS:
		if (sy->pending_tx == SY_TX_NONE &&
		    time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(145))) {
			if (sy->caps_sent >= SY_PD_MAX_CAPS_RETRIES) {
				/* Non-PD partner: stop Source_Cap polling, keep QC/5V active */
				sy->sm_state = SY_SM_READY_NON_PD;
				sy->state_ts = jiffies;
				next_delay_ms = 500;
			} else {
				sy->caps_sent++;
				sy->sm_state = SY_SM_WAIT_CAP_ACK;
				sy->state_ts = jiffies;
				(void)sy6998_send_source_caps(sy);
				next_delay_ms = 160;
			}
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 50UL);
		}
		break;

	case SY_SM_WAIT_CAP_ACK:
		if (sy->pending_tx == SY_TX_NONE ||
		    time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(160))) {
			sy->pending_tx = SY_TX_NONE;
			sy->sm_state = SY_SM_SEND_CAPS;
			sy->state_ts = jiffies;
			next_delay_ms = 150;
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 50UL);
		}
		break;

	case SY_SM_WAIT_REQUEST:
		if (sy->pending_tx == SY_TX_NONE &&
		    time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(450))) {
			/* Sink sent GoodCRC to Source_Cap but no Request -> retry Source_Cap */
			sy->sm_state = SY_SM_SEND_CAPS;
			sy->state_ts = jiffies - msecs_to_jiffies(145);
			next_delay_ms = 20;
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 60UL);
		}
		break;

	case SY_SM_WAIT_ACCEPT_ACK:
		if (time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(80))) {
			sy->pending_tx = SY_TX_NONE;
			sy->sm_state = SY_SM_SEND_CAPS;
			sy->state_ts = jiffies;
			next_delay_ms = 100;
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 30UL);
		}
		break;

	case SY_SM_TRANSITION_SUPPLY:
		if (time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(28))) {
			u32 prev_mv = sy->vbus_set_mv;

			(void)sy6998_apply_source_vbus(sy, sy->target_mv, sy->target_ma);
			sy6998_trace_add(sy, "VBUS_SET", 0, (u16)(prev_mv / 10), sy->target_mv);

			if (prev_mv == sy->target_mv) {
				/* Stock pd_dpm_src_transition_power: same VBUS -> send PS_RDY now */
				sy->sm_state = SY_SM_WAIT_PS_RDY_ACK;
				sy->state_ts = jiffies;
				(void)sy6998_pd_transmit(sy, SY_PD_CTRL_PS_RDY, NULL, 0,
							 SY_TX_PS_RDY);
				next_delay_ms = 60;
			} else {
				/* Boost stepping 5V <-> 9V: wait 50 ms PD_TIMER_VBUS_STABLE */
				sy->sm_state = SY_SM_VBUS_STABLE_WAIT;
				sy->state_ts = jiffies;
				next_delay_ms = 48;
			}
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 12UL);
		}
		break;

	case SY_SM_VBUS_STABLE_WAIT:
		if (time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(45))) {
			sy->sm_state = SY_SM_WAIT_PS_RDY_ACK;
			sy->state_ts = jiffies;
			(void)sy6998_pd_transmit(sy, SY_PD_CTRL_PS_RDY, NULL, 0, SY_TX_PS_RDY);
			next_delay_ms = 60;
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 15UL);
		}
		break;

	case SY_SM_WAIT_PS_RDY_ACK:
		if (time_after_eq(jiffies, sy->state_ts + msecs_to_jiffies(100))) {
			sy->pending_tx = SY_TX_NONE;
			sy->sm_state = SY_SM_SEND_CAPS;
			sy->state_ts = jiffies;
			next_delay_ms = 100;
		} else {
			next_delay_ms = min_t(unsigned long, next_delay_ms, 40UL);
		}
		break;

	case SY_SM_SRC_READY:
	case SY_SM_READY_NON_PD:
		/* Dynamic thermal/low-battery step-down from 9V 18W to 5V 10W if battery <25% or >54C */
		if (!sy6998_allow_hv_18w()) {
			if (sy->pd_contract && sy->req_mv > 5000 &&
			    sy->pending_tx == SY_TX_NONE) {
				dev_info(&sy->client->dev,
					 "SY6998 battery/thermal step-down: renegotiating PD 9V -> 5V/2A\n");
				sy->sm_state = SY_SM_WAIT_CAP_ACK;
				sy->state_ts = jiffies;
				(void)sy6998_send_source_caps(sy);
			} else if (sy->charger_type == 2 && !sy->qc_hv_disabled) {
				dev_info(&sy->client->dev,
					 "SY6998 battery/thermal step-down: disabling QC HV -> 5V\n");
				(void)sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0x01, 0x00);
				(void)sy6998_set_fc_disable(sy, true);
				(void)sy6998_apply_source_vbus(sy, 5000, 1300);
				sy->charger_type = 1;
				sy->req_mv = 5000;
				sy->req_ma = 1300;
			}
		}
		next_delay_ms = min_t(unsigned long, next_delay_ms, 350UL);
		break;

	default:
		next_delay_ms = 300;
		break;
	}

out_sched:
	/* If active-low ALERT# pin is still asserted low, re-check immediately */
	if (sy->intr_gpiod && gpiod_get_value_cansleep(sy->intr_gpiod) > 0)
		next_delay_ms = min_t(unsigned long, next_delay_ms, 5UL);

	mod_delayed_work(system_highpri_wq, &sy->sm_work, msecs_to_jiffies(next_delay_ms));
	mutex_unlock(&sy->lock);
}

static void sy6998_sm_work_fn(struct work_struct *work)
{
	struct mu5250_sy6998_dev *sy =
		container_of(to_delayed_work(work), struct mu5250_sy6998_dev, sm_work);

	sy6998_process_step(sy);
}

static irqreturn_t sy6998_irq_thread(int irq, void *data)
{
	struct mu5250_sy6998_dev *sy = data;

	if (!sy || !sy->otg_powerbank_on)
		return IRQ_HANDLED;

	/* Run PD/TCPC step directly in SCHED_FIFO IRQ thread for <2 ms tSenderResponse */
	sy6998_process_step(sy);
	return IRQ_HANDLED;
}

static int sy6998_hw_init_source_locked(struct mu5250_sy6998_dev *sy)
{
	int ret;

	/* 1. Wake SY6998 I2C interface (TCPC_REG_COMMAND = 0x11 WakeI2C, NOT 0x01!) */
	ret = sy6998_write8(sy, SY6998_REG_COMMAND, 0x11);
	if (ret < 0)
		return ret;
	usleep_range(5000, 8000);

	if (sy->chip_id == 0)
		(void)sy6998_read16(sy, SY6998_REG_DEVICE_ID, &sy->chip_id);

	/* 2. Ensure cold-socket vSafe0V (PORTC_EN=0, bit3=0) and reset RX/FC control */
	(void)sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0x09, 0x00);
	(void)sy6998_write8(sy, SY6998_REG_RX_DETECT, 0x00);
	(void)sy6998_write8(sy, SY6998_REG_VBUS_COARSE, 5150 / 80);
	(void)sy6998_update_bits(sy, SY6998_REG_PORTC_CTRL, 0xe0, (u8)(((5150 % 80) / 20) << 5));
	(void)sy6998_update_bits(sy, SY6998_REG_IBOOST, 0xfe, (u8)(((3300 / 50) << 1) & 0xfe));

	/* 3. Clear faults/alerts and unmask TCPC + vendor fast-charge alerts */
	(void)sy6998_write8(sy, SY6998_REG_FAULT_STATUS, 0xff);
	(void)sy6998_write16(sy, SY6998_REG_ALERT, 0xffff);
		/* Unmask CC, Power, RX, HardRst, TX_Fail/Disc/Succ, Fault, RX_Buf_Ovf, Vendor */
		(void)sy6998_write16(sy, SY6998_REG_ALERT_MASK, 0x867f);

	/* 4. Present Fixed Source Rp = 3.0A on CC1 & CC2 (ROLE_CTRL = 0x25, stock role_def=SRC, rp=3A) */
	ret = sy6998_write8(sy, SY6998_REG_ROLE_CTRL, 0x25);
	usleep_range(3000, 5000);
	return ret;
}

static int sy6998_set_powerbank_otg(struct mu5250_sy6998_dev *sy, bool enable)
{
	int ret = 0;

	if (!sy)
		return -ENODEV;

	if (!enable)
		cancel_delayed_work_sync(&sy->sm_work);

	mutex_lock(&sy->lock);
	if (sy->otg_powerbank_on == enable) {
		mutex_unlock(&sy->lock);
		return 0;
	}

	if (enable) {
		/*
		 * Exact stock sy6998_set_hw_discharging_enable_state(1) sequence:
		 *   1) usb-dpm-switch (GPIO118) -> 1 (switch Type-C CC1/CC2 + D+/D- mux to SY6998), wait 50 ms
		 *   2) shutdown-pm7550b (GPIO114) -> 1 (isolate PM7550B from Type-C VBUS), wait 50 ms
		 *   3) en-gpio (GPIO69) -> 1 (enable SY6998 boost stage), wait 30 ms
		 *   4) WakeI2C (0x23 = 0x11) + present Rp 3.0A (0x1A = 0x25) + start PD/QC engine
		 */
		if (sy->dpm_sw_gpiod) {
			gpiod_set_value_cansleep(sy->dpm_sw_gpiod, 1);
			msleep(50);
		}
		if (sy->shutdown_pm_gpiod) {
			gpiod_set_value_cansleep(sy->shutdown_pm_gpiod, 1);
			msleep(50);
		}
		if (sy->en_gpiod) {
			gpiod_set_value_cansleep(sy->en_gpiod, 1);
			msleep(30);
		}

		ret = sy6998_hw_init_source_locked(sy);
		if (ret < 0)
			dev_err(&sy->client->dev, "SY6998 I2C source init failed: %d\n", ret);

		sy->otg_powerbank_on = true;
		sy->device_attached = false;
		sy->pd_contract = false;
		sy->qc_hv_disabled = false;
		sy->pd_rev = 2;
		sy->pd_rev_synced = false;
		sy->pending_tx = SY_TX_NONE;
		sy->charger_type = 0;
		sy->req_mv = 0;
		sy->req_ma = 0;
		sy->cc_open_cnt = 0;
		sy->cc_open_since = 0;
		sy->trace_head = 0;
		sy->trace_count = 0;
		sy->sm_state = SY_SM_UNATTACHED;
		sy->state_ts = jiffies;
		sy6998_trace_add(sy, "OTG_ON", 0, sy->chip_id, 0);

		if (sy->irq > 0)
			enable_irq(sy->irq);

		dev_info(&sy->client->dev,
			 "SY6998 18W OTG powerbank ENABLED (chip_id=0x%04x, Rp=3.0A, PD 5V/3A+9V/2A & QC ready)\n",
			 sy->chip_id);
		mod_delayed_work(system_highpri_wq, &sy->sm_work, 0);
	} else {
		if (sy->irq > 0)
			disable_irq_nosync(sy->irq);

		/* Turn off VBUS boost, disable PD RX, open CC, clear alerts, enter SY6998 sleep (0x23=0xff) */
		(void)sy6998_set_rx_detect(sy, false);
		(void)sy6998_apply_source_vbus(sy, 0, 0);
		(void)sy6998_set_fc_disable(sy, false);
		(void)sy6998_write8(sy, SY6998_REG_ROLE_CTRL, 0x0f);
		(void)sy6998_write16(sy, SY6998_REG_ALERT, 0xffff);
		(void)sy6998_write8(sy, SY6998_REG_COMMAND, 0xff);

		/*
		 * Exact stock sy6998_set_hw_discharging_enable_state(0) restore order:
		 *   1) en-gpio (GPIO69) -> 0, wait 100 ms for VBUS discharge
		 *   2) shutdown-pm7550b (GPIO114) -> 0, wait 50 ms
		 *   3) usb-dpm-switch (GPIO118) -> 0 (restore Type-C CC & D+/D- to PM7550B / DWC3)
		 */
		if (sy->en_gpiod) {
			gpiod_set_value_cansleep(sy->en_gpiod, 0);
			msleep(100);
		}
		if (sy->shutdown_pm_gpiod) {
			gpiod_set_value_cansleep(sy->shutdown_pm_gpiod, 0);
			msleep(50);
		}
		if (sy->dpm_sw_gpiod)
			gpiod_set_value_cansleep(sy->dpm_sw_gpiod, 0);

		sy6998_trace_add(sy, "OTG_OFF", 0, (u16)sy->charger_type, sy->req_mv);
		sy->otg_powerbank_on = false;
		sy->device_attached = false;
		sy->pd_contract = false;
		sy->pending_tx = SY_TX_NONE;
		sy->charger_type = 0;
		sy->req_mv = 0;
		sy->req_ma = 0;
		sy->cc_open_cnt = 0;
		sy->sm_state = SY_SM_DISABLED;
		dev_info(&sy->client->dev,
			 "SY6998 OTG powerbank DISABLED (PM7550B + Dual SMB1394 active)\n");
	}
	mutex_unlock(&sy->lock);
	mu5250_notify_dwc3_vbus(READ_ONCE(g_bc), true);
	return 0;
}

/* --- /sys/class/power/zte_power/<subdev> Compatibility Layer --- */

static const struct class zte_power_parent_class = {
	.name = "power",
};

static struct device *g_zte_root_dev;
static struct device *g_zte_bat_dev;
static struct device *g_zte_chg_dev;
static struct device *g_zte_pb_dev;
static struct device *g_zte_tc_dev;
static struct device *g_zte_stat_dev;

/* Root /sys/class/power/zte_power/{capacity,event_*} */
static ssize_t zte_root_capacity_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_CAPACITY);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->bat_capacity : 100);
}
static struct device_attribute zte_root_attr_capacity =
	__ATTR(capacity, 0444, zte_root_capacity_show, NULL);

static ssize_t zte_root_ev_chg_status_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_STATUS);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->bat_status : 4);
}
static struct device_attribute zte_root_attr_ev_status =
	__ATTR(event_charge_status, 0444, zte_root_ev_chg_status_show, NULL);

static ssize_t zte_root_ev_chg_conn_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_ONLINE);
	return sysfs_emit(buf, "%u\n",
			  (g_bc && (g_bc->usb_online || g_bc->usb_volt_now >= 4000000)) ? 1 : 0);
}
static struct device_attribute zte_root_attr_ev_conn =
	__ATTR(event_charger_connected, 0444, zte_root_ev_chg_conn_show, NULL);

static ssize_t zte_root_ev_chg_type_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_REAL_TYPE);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->usb_real_type : 0);
}
static struct device_attribute zte_root_attr_ev_type =
	__ATTR(event_charger_type, 0444, zte_root_ev_chg_type_show, NULL);

static ssize_t zte_root_ev_pb_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n",
			  (g_sy6998 && g_sy6998->otg_powerbank_on && g_sy6998->device_attached) ? 1 : 0);
}
static struct device_attribute zte_root_attr_ev_otg_pb =
	__ATTR(event_otg_power_bank_status, 0444, zte_root_ev_pb_show, NULL);
static struct device_attribute zte_root_attr_ev_pb =
	__ATTR(event_power_bank_status, 0444, zte_root_ev_pb_show, NULL);

static u32 g_zte_pon_event; /* 1 = KPDPWR / normal boot, 2 = CBLPWR / off-mode USB charger */

static u32 mu5250_detect_pon_event(void)
{
	struct device_node *pon_np;
	struct platform_device *pon_pdev;
	struct regmap *rmap;
	unsigned int pon_r1 = 0, warm_r1 = 0;

	if (strstr(saved_command_line, "androidboot.mode=charger") ||
	    strstr(saved_command_line, "zte.bootmode=charger"))
		return 2;

	pon_np = of_find_compatible_node(NULL, NULL, "qcom,pmk8350-pon");
	if (pon_np) {
		pon_pdev = of_find_device_by_node(pon_np);
		of_node_put(pon_np);
		if (pon_pdev) {
			rmap = pon_pdev->dev.parent ?
			       dev_get_regmap(pon_pdev->dev.parent, NULL) : NULL;
			if (rmap) {
				/* PMK8550 Gen3 PBS PON_REASON1 @ 0x08c0, WARM_RESET_REASON1 @ 0x08c8:
				 * BIT(7) = KPDPWR_N (Power key), BIT(5) = USB_CHG / CBLPWR_N */
				(void)regmap_read(rmap, 0x08c0, &pon_r1);
				(void)regmap_read(rmap, 0x08c8, &warm_r1);
				if ((pon_r1 & BIT(5)) && !(pon_r1 & BIT(7)) && warm_r1 == 0) {
					put_device(&pon_pdev->dev);
					return 2;
				}
			}
			put_device(&pon_pdev->dev);
		}
	}
	return 1;
}

static ssize_t zte_root_pon_ev_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (!g_zte_pon_event)
		g_zte_pon_event = mu5250_detect_pon_event();
	return sysfs_emit(buf, "%u\n", g_zte_pon_event);
}

static ssize_t zte_root_pon_ev_store(struct device *d, struct device_attribute *a,
				     const char *buf, size_t count)
{
	u32 v;

	if (kstrtou32(buf, 0, &v) == 0 && (v == 1 || v == 2))
		g_zte_pon_event = v;
	return count;
}
static struct device_attribute zte_root_attr_ev_pon =
	__ATTR(event_power_on_event, 0644, zte_root_pon_ev_show, zte_root_pon_ev_store);

static ssize_t zte_root_boot_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (!g_zte_pon_event)
		g_zte_pon_event = mu5250_detect_pon_event();
	return sysfs_emit(buf, "0x%x\n", g_zte_pon_event);
}
static struct device_attribute zte_root_attr_boot =
	__ATTR(boot, 0444, zte_root_boot_show, NULL);

static struct attribute *zte_root_attrs[] = {
	&zte_root_attr_capacity.attr,
	&zte_root_attr_ev_status.attr,
	&zte_root_attr_ev_conn.attr,
	&zte_root_attr_ev_type.attr,
	&zte_root_attr_ev_otg_pb.attr,
	&zte_root_attr_ev_pb.attr,
	&zte_root_attr_ev_pon.attr,
	&zte_root_attr_boot.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zte_root);

/* battery_zte */
static ssize_t zte_bat_cap_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_CAPACITY);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->bat_capacity : 100);
}
static ssize_t zte_bat_vnow_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_VOLT_NOW);
	return sysfs_emit(buf, "%u\n", g_bc ? (g_bc->bat_volt_now / 1000) : 4200);
}
static ssize_t zte_bat_vocv_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_VOLT_OCV);
	return sysfs_emit(buf, "%u\n", g_bc ? (g_bc->bat_volt_ocv / 1000) : 4200);
}
static ssize_t zte_bat_curr_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_CURR_NOW);
	return sysfs_emit(buf, "%d\n", g_bc ? (g_bc->bat_curr_now / 1000) : 0);
}
static ssize_t zte_bat_temp_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_TEMP);
	return sysfs_emit(buf, "%d\n", g_bc ? DIV_ROUND_CLOSEST(g_bc->bat_temp_deci_c, 10) : 25);
}
static ssize_t zte_bat_status_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_STATUS);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->bat_status : 4);
}
static u32 g_zte_cycles_seed;

static ssize_t zte_bat_cycles_show(struct device *d, struct device_attribute *a, char *buf)
{
	u32 cyc;

	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_BATTERY_STATUS_GET, BATT_CYCLE_COUNT);
	cyc = (g_bc && g_bc->bat_cycle_count > 0) ? g_bc->bat_cycle_count : g_zte_cycles_seed;
	return sysfs_emit(buf, "%u\n", cyc);
}

static ssize_t zte_bat_cycles_store(struct device *d, struct device_attribute *a,
				    const char *buf, size_t count)
{
	u32 v;

	if (kstrtou32(buf, 10, &v) == 0)
		g_zte_cycles_seed = v;
	return count;
}
static ssize_t zte_bat_one_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "1\n");
}
static ssize_t zte_bat_nom_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "10000\n");
}
static ssize_t zte_bat_type_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "Battery\n");
}
static ssize_t zte_bat_cm_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%u\n", g_sy6998 ? g_sy6998->customer_mode : 1);
}
static ssize_t zte_bat_cm_store(struct device *d, struct device_attribute *a,
				const char *buf, size_t count)
{
	u32 v = 0, arg = 0;
	int n;

	if (!g_sy6998)
		return count;
	n = sscanf(buf, "%u %u", &v, &arg);
	if (n == 1)
		g_sy6998->customer_mode = v;
	else if (n == 2 && v == 1)
		g_sy6998->customer_mode = arg;
	return count;
}
static ssize_t zte_bat_uip_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%u\n", g_sy6998 ? g_sy6998->ui_chg_policy_mode : 0);
}
static ssize_t zte_bat_uip_store(struct device *d, struct device_attribute *a,
				 const char *buf, size_t count)
{
	u32 v;

	if (g_sy6998 && sscanf(buf, "%u", &v) == 1)
		g_sy6998->ui_chg_policy_mode = v;
	return count;
}
static ssize_t zte_noop_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static ssize_t zte_noop_store(struct device *d, struct device_attribute *a,
			      const char *buf, size_t count)
{
	return count;
}

static struct device_attribute zte_bat_attr_cap = __ATTR(capacity_mbb, 0444, zte_bat_cap_show, NULL);
static struct device_attribute zte_bat_attr_rcap = __ATTR(real_capacity_mbb, 0444, zte_bat_cap_show, NULL);
static struct device_attribute zte_bat_attr_vnow = __ATTR(voltage_now_mbb, 0444, zte_bat_vnow_show, NULL);
static struct device_attribute zte_bat_attr_vavg = __ATTR(voltage_avg_mbb, 0444, zte_bat_vnow_show, NULL);
static struct device_attribute zte_bat_attr_vocv = __ATTR(voltage_ocv_mbb, 0444, zte_bat_vocv_show, NULL);
static struct device_attribute zte_bat_attr_curr = __ATTR(current_avg_mbb, 0444, zte_bat_curr_show, NULL);
static struct device_attribute zte_bat_attr_temp = __ATTR(temp_mbb, 0444, zte_bat_temp_show, NULL);
static struct device_attribute zte_bat_attr_status = __ATTR(status_mbb, 0444, zte_bat_status_show, NULL);
static struct device_attribute zte_bat_attr_health = __ATTR(health_mbb, 0444, zte_bat_one_show, NULL);
static struct device_attribute zte_bat_attr_online = __ATTR(online_mbb, 0444, zte_bat_one_show, NULL);
static struct device_attribute zte_bat_attr_cycles = __ATTR(charging_cycles_record, 0644, zte_bat_cycles_show, zte_bat_cycles_store);
static struct device_attribute zte_bat_attr_nom = __ATTR(nominal_capacity_mah, 0444, zte_bat_nom_show, NULL);
static struct device_attribute zte_bat_attr_type = __ATTR(type, 0444, zte_bat_type_show, NULL);
static struct device_attribute zte_bat_attr_cm = __ATTR(customer_mode, 0644, zte_bat_cm_show, zte_bat_cm_store);
static struct device_attribute zte_bat_attr_uip = __ATTR(ui_chg_policy_mode, 0644, zte_bat_uip_show, zte_bat_uip_store);
static struct device_attribute zte_bat_attr_scene = __ATTR(scene_record, 0644, zte_noop_show, zte_noop_store);
static struct device_attribute zte_bat_attr_lcm = __ATTR(lcm_record, 0644, zte_noop_show, zte_noop_store);

static struct attribute *zte_bat_attrs[] = {
	&zte_bat_attr_cap.attr,
	&zte_bat_attr_rcap.attr,
	&zte_bat_attr_vnow.attr,
	&zte_bat_attr_vavg.attr,
	&zte_bat_attr_vocv.attr,
	&zte_bat_attr_curr.attr,
	&zte_bat_attr_temp.attr,
	&zte_bat_attr_status.attr,
	&zte_bat_attr_health.attr,
	&zte_bat_attr_online.attr,
	&zte_bat_attr_cycles.attr,
	&zte_bat_attr_nom.attr,
	&zte_bat_attr_type.attr,
	&zte_bat_attr_cm.attr,
	&zte_bat_attr_uip.attr,
	&zte_bat_attr_scene.attr,
	&zte_bat_attr_lcm.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zte_bat);

/* charger_zte (Dual SMB1394 Master/Slave + PM7550B Charger telemetry) */
static ssize_t zte_chg_chip1_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, false);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->smb1394_master_present : 0);
}
static ssize_t zte_chg_chip2_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, false);
	return sysfs_emit(buf, "%u\n", g_bc ? g_bc->smb1394_slave_present : 0);
}
static ssize_t zte_chg_chip3_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static ssize_t zte_chg_chip_num_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "2\n");
}
static ssize_t zte_chg_chip_work_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_poll_dual_smb1394(g_bc, false);
	return sysfs_emit(buf, "%d\n",
			  (g_bc && g_bc->smb1394_master_work && g_bc->smb1394_slave_work) ? 1 : 0);
}
static ssize_t zte_chg_present_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc) {
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_ONLINE);
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_VOLT_NOW);
	}
	return sysfs_emit(buf, "%d\n",
			  (g_bc && (g_bc->usb_online || g_bc->usb_volt_now >= 4000000)) ? 1 : 0);
}
static ssize_t zte_chg_icl_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_INPUT_CURR_LIMIT);
	return sysfs_emit(buf, "%u\n", g_bc ? (g_bc->usb_icl / 1000) : 1500);
}
static ssize_t zte_chg_cmax_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_CURR_MAX);
	return sysfs_emit(buf, "%u\n", g_bc ? (g_bc->usb_curr_max / 1000) : 2000);
}
static ssize_t zte_chg_otg_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", (g_sy6998 && g_sy6998->otg_powerbank_on) ? 1 : 0);
}
static ssize_t zte_chg_type_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "Mains\n");
}

static struct device_attribute zte_chg_attr_c1 = __ATTR(chip1_present, 0444, zte_chg_chip1_show, NULL);
static struct device_attribute zte_chg_attr_c2 = __ATTR(chip2_present, 0444, zte_chg_chip2_show, NULL);
static struct device_attribute zte_chg_attr_c3 = __ATTR(chip3_present, 0444, zte_chg_chip3_show, NULL);
static struct device_attribute zte_chg_attr_cn = __ATTR(chip_numbers, 0444, zte_chg_chip_num_show, NULL);
static struct device_attribute zte_chg_attr_cw = __ATTR(chip_all_work, 0444, zte_chg_chip_work_show, NULL);
static struct device_attribute zte_chg_attr_pr = __ATTR(present_mbb, 0444, zte_chg_present_show, NULL);
static struct device_attribute zte_chg_attr_st = __ATTR(status_mbb, 0444, zte_bat_status_show, NULL);
static struct device_attribute zte_chg_attr_hl = __ATTR(health_mbb, 0444, zte_bat_one_show, NULL);
static struct device_attribute zte_chg_attr_ic = __ATTR(input_current_max_mbb, 0444, zte_chg_icl_show, NULL);
static struct device_attribute zte_chg_attr_cm = __ATTR(current_max_mbb, 0444, zte_chg_cmax_show, NULL);
static struct device_attribute zte_chg_attr_ob = __ATTR(otg_reverse_bst, 0444, zte_chg_otg_show, NULL);
static struct device_attribute zte_chg_attr_uo = __ATTR(usb_otg_mbb, 0444, zte_chg_otg_show, NULL);
static struct device_attribute zte_chg_attr_ty = __ATTR(type, 0444, zte_chg_type_show, NULL);

static struct attribute *zte_chg_attrs[] = {
	&zte_chg_attr_c1.attr,
	&zte_chg_attr_c2.attr,
	&zte_chg_attr_c3.attr,
	&zte_chg_attr_cn.attr,
	&zte_chg_attr_cw.attr,
	&zte_chg_attr_pr.attr,
	&zte_chg_attr_st.attr,
	&zte_chg_attr_hl.attr,
	&zte_chg_attr_ic.attr,
	&zte_chg_attr_cm.attr,
	&zte_chg_attr_ob.attr,
	&zte_chg_attr_uo.attr,
	&zte_chg_attr_ty.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zte_chg);

/* powerbank_zte (SY6998 18W OTG Reverse Boost control & telemetry) */
static ssize_t zte_pb_online_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", (g_sy6998 && g_sy6998->otg_powerbank_on) ? 1 : 0);
}
static ssize_t zte_pb_online_store(struct device *d, struct device_attribute *a,
				   const char *buf, size_t count)
{
	bool en;
	int ret;

	if (!g_sy6998)
		return -ENODEV;
	if (kstrtobool(buf, &en) < 0)
		return -EINVAL;

	ret = sy6998_set_powerbank_otg(g_sy6998, en);
	return ret < 0 ? ret : count;
}
static ssize_t zte_pb_attached_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%s\n",
			  (g_sy6998 && g_sy6998->otg_powerbank_on && g_sy6998->device_attached) ?
			  "Attached" : "Unattached");
}
static ssize_t zte_pb_protocol_show(struct device *d, struct device_attribute *a, char *buf)
{
	u32 t = (g_sy6998 && g_sy6998->otg_powerbank_on && g_sy6998->device_attached) ?
		g_sy6998->charger_type : 0;

	switch (t) {
	case 3:
		return sysfs_emit(buf, "PD\n");
	case 2:
		return sysfs_emit(buf, "QC\n");
	case 1:
		return sysfs_emit(buf, "Normal\n");
	default:
		return sysfs_emit(buf, "Unknown\n");
	}
}
static ssize_t zte_pb_debug_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct mu5250_sy6998_dev *sy = g_sy6998;
	u8 r19 = 0, r1a = 0, r1d = 0, r1e = 0, r2f = 0, r81 = 0, r82 = 0, r83 = 0, r85 = 0;
	u32 cnt, start, i;
	ssize_t len;

	if (!sy)
		return sysfs_emit(buf, "request power: 0mV 0mA\n");

	if (sy->otg_powerbank_on) {
		(void)sy6998_read8(sy, SY6998_REG_TCPC_CTRL, &r19);
		(void)sy6998_read8(sy, SY6998_REG_ROLE_CTRL, &r1a);
		(void)sy6998_read8(sy, SY6998_REG_CC_STATUS, &r1d);
		(void)sy6998_read8(sy, SY6998_REG_POWER_STATUS, &r1e);
		(void)sy6998_read8(sy, SY6998_REG_RX_DETECT, &r2f);
		(void)sy6998_read8(sy, SY6998_REG_VBUS_COARSE, &r81);
		(void)sy6998_read8(sy, SY6998_REG_PORTC_CTRL, &r82);
		(void)sy6998_read8(sy, SY6998_REG_IBOOST, &r83);
		(void)sy6998_read8(sy, SY6998_REG_VENDOR_QC_STS, &r85);
	}

	len = sysfs_emit(buf,
			 "request power: %umV %umA\n"
			 "state: %d attached: %d pd_contract: %d pd_rev: %u.0 charger_type: %u vbus_set: %umV iboost_set: %umA hard_rst: %u\n"
			 "regs: 19=%02x 1a=%02x 1d=%02x 1e=%02x 2f=%02x 81=%02x 82=%02x 83=%02x 85=%02x\n",
			 sy->req_mv, sy->req_ma,
			 sy->sm_state, sy->device_attached ? 1 : 0,
			 sy->pd_contract ? 1 : 0, sy->pd_rev ? (sy->pd_rev + 1U) : 3U,
			 sy->charger_type, sy->vbus_set_mv, sy->iboost_set_ma,
			 sy->hard_reset_cnt,
			 r19, r1a, r1d, r1e, r2f, r81, r82, r83, r85);

	mutex_lock(&sy->lock);
	cnt = min_t(u32, sy->trace_count, SY6998_TRACE_MAX);
	start = (sy->trace_head + SY6998_TRACE_MAX - cnt) % SY6998_TRACE_MAX;
	for (i = 0; i < cnt && len < PAGE_SIZE - 96; i++) {
		const struct sy6998_trace_ent *e =
			&sy->trace[(start + i) % SY6998_TRACE_MAX];

		len += sysfs_emit_at(buf, len,
				     "[%02u] %8ums %-8s st=%02u cc=%02x al=%04x hdr=%04x val=%08x\n",
				     i, e->ts_ms, e->tag, e->state, e->cc,
				     e->alert, e->hdr, e->val);
	}
	mutex_unlock(&sy->lock);
	return len;
}
static ssize_t zte_pb_reg_show(struct device *d, struct device_attribute *a, char *buf)
{
	u8 val = 0;
	int ret;

	if (!g_sy6998)
		return -ENODEV;
	ret = sy6998_read8(g_sy6998, g_sy6998->debug_reg_addr, &val);
	if (ret < 0)
		return sysfs_emit(buf, "reg[0x%02x] read err %d\n", g_sy6998->debug_reg_addr, ret);
	return sysfs_emit(buf, "0x%02x: 0x%02x\n", g_sy6998->debug_reg_addr, val);
}
static ssize_t zte_pb_reg_store(struct device *d, struct device_attribute *a,
				const char *buf, size_t count)
{
	unsigned int reg = 0, val = 0;
	int n;

	if (!g_sy6998)
		return -ENODEV;
	n = sscanf(buf, "%x %x", &reg, &val);
	if (n == 1 && reg <= 0xff) {
		g_sy6998->debug_reg_addr = (u8)reg;
	} else if (n == 2 && reg <= 0xff && val <= 0xff) {
		g_sy6998->debug_reg_addr = (u8)reg;
		(void)sy6998_write8(g_sy6998, (u8)reg, (u8)val);
	}
	return count;
}
static ssize_t zte_pb_type_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "UPS\n");
}

static struct device_attribute zte_pb_attr_on = __ATTR(online_mbb, 0644, zte_pb_online_show, zte_pb_online_store);
static struct device_attribute zte_pb_attr_st = __ATTR(state, 0644, zte_pb_online_show, zte_pb_online_store);
static struct device_attribute zte_pb_attr_pr = __ATTR(present_mbb, 0444, zte_pb_online_show, NULL);
static struct device_attribute zte_pb_attr_at = __ATTR(attached, 0444, zte_pb_attached_show, NULL);
static struct device_attribute zte_pb_attr_pt = __ATTR(protocol, 0444, zte_pb_protocol_show, NULL);
static struct device_attribute zte_pb_attr_db = __ATTR(debug, 0444, zte_pb_debug_show, NULL);
static struct device_attribute zte_pb_attr_rg = __ATTR(reg, 0644, zte_pb_reg_show, zte_pb_reg_store);
static struct device_attribute zte_pb_attr_ty = __ATTR(type, 0444, zte_pb_type_show, NULL);

static struct attribute *zte_pb_attrs[] = {
	&zte_pb_attr_on.attr,
	&zte_pb_attr_st.attr,
	&zte_pb_attr_pr.attr,
	&zte_pb_attr_at.attr,
	&zte_pb_attr_pt.attr,
	&zte_pb_attr_db.attr,
	&zte_pb_attr_rg.attr,
	&zte_pb_attr_ty.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zte_pb);

/* type-c_zte */
static ssize_t zte_tc_cc_show(struct device *d, struct device_attribute *a, char *buf)
{
	if (g_sy6998 && g_sy6998->otg_powerbank_on)
		return sysfs_emit(buf, "%u\n",
				  g_sy6998->device_attached ? (g_sy6998->polarity + 1U) : 0U);
	if (g_bc)
		mu5250_bc_get_prop(g_bc, BC_USB_STATUS_GET, USB_ONLINE);
	return sysfs_emit(buf, "%d\n",
			  (g_bc && (g_bc->usb_online || g_bc->usb_volt_now >= 4000000)) ? 1 : 0);
}
static ssize_t zte_tc_type_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "USB_C\n");
}

static struct device_attribute zte_tc_attr_cc = __ATTR(typec_cc_orientation_mbb, 0444, zte_tc_cc_show, NULL);
static struct device_attribute zte_tc_attr_pr = __ATTR(present_mbb, 0444, zte_tc_cc_show, NULL);
static struct device_attribute zte_tc_attr_ro = __ATTR(typec_power_role_mbb, 0444, zte_chg_otg_show, NULL);
static struct device_attribute zte_tc_attr_ty = __ATTR(type, 0444, zte_tc_type_show, NULL);

static struct attribute *zte_tc_attrs[] = {
	&zte_tc_attr_cc.attr,
	&zte_tc_attr_pr.attr,
	&zte_tc_attr_ro.attr,
	&zte_tc_attr_ty.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zte_tc);

/* statistics_zte */
static struct device_attribute zte_st_attr_cap = __ATTR(batt_capacity, 0444, zte_bat_cap_show, NULL);
static struct device_attribute zte_st_attr_rcap = __ATTR(batt_real_capacity, 0444, zte_bat_cap_show, NULL);
static struct device_attribute zte_st_attr_cur = __ATTR(batt_current, 0444, zte_bat_curr_show, NULL);
static struct device_attribute zte_st_attr_vlt = __ATTR(batt_voltage, 0444, zte_bat_vnow_show, NULL);
static struct device_attribute zte_st_attr_ocv = __ATTR(batt_ocv, 0444, zte_bat_vocv_show, NULL);
static struct device_attribute zte_st_attr_tmp = __ATTR(batt_temp, 0444, zte_bat_temp_show, NULL);
static struct device_attribute zte_st_attr_sts = __ATTR(batt_status, 0444, zte_bat_status_show, NULL);
static struct device_attribute zte_st_attr_onl = __ATTR(batt_online, 0444, zte_bat_one_show, NULL);

static struct attribute *zte_stat_attrs[] = {
	&zte_st_attr_cap.attr,
	&zte_st_attr_rcap.attr,
	&zte_st_attr_cur.attr,
	&zte_st_attr_vlt.attr,
	&zte_st_attr_ocv.attr,
	&zte_st_attr_tmp.attr,
	&zte_st_attr_sts.attr,
	&zte_st_attr_onl.attr,
	NULL,
};
ATTRIBUTE_GROUPS(zte_stat);

/* --- Auxiliary Driver: pmic_glink.power-supply --- */

static char *mu5250_supplied_to[] = { "battery" };

static int mu5250_bc_probe(struct auxiliary_device *adev,
			   const struct auxiliary_device_id *id)
{
	struct power_supply_config bat_cfg = {};
	struct power_supply_config usb_cfg = {};
	struct device *dev = &adev->dev;
	struct mu5250_bc_dev *bc;

	bc = devm_kzalloc(dev, sizeof(*bc), GFP_KERNEL);
	if (!bc)
		return -ENOMEM;

	bc->dev = dev;
	bc->bat_present = 1;
	bc->bat_health = POWER_SUPPLY_HEALTH_GOOD;
	bc->bat_status = POWER_SUPPLY_STATUS_FULL;
	bc->bat_capacity = 100;
	bc->bat_soh = 100;
	bc->bat_tech = POWER_SUPPLY_TECHNOLOGY_LION;
	bc->restrict_cur_ua = DEFAULT_RESTRICT_CUR_UA;
	bc->fcc_max_ua = DEFAULT_FCC_MAX_UA;
	bc->target_fcc_ua = DEFAULT_FCC_MAX_UA;
	bc->applied_fcc_ua = DEFAULT_FCC_MAX_UA;
	bc->num_thermal_levels = 11;
	bc->curr_thermal_level = 0;

	mutex_init(&bc->lock);
	init_completion(&bc->ack);
	INIT_WORK(&bc->init_work, mu5250_bc_init_worker);
	INIT_WORK(&bc->vbus_work, mu5250_bc_vbus_worker);
	INIT_DELAYED_WORK(&bc->fg_settle_work, mu5250_bc_fg_settle_worker);
	dev_set_drvdata(dev, bc);
	devm_device_init_wakeup(dev);

	bat_cfg.drv_data = bc;
	bat_cfg.fwnode = dev_fwnode(dev);

	usb_cfg.drv_data = bc;
	usb_cfg.fwnode = dev_fwnode(dev);
	usb_cfg.supplied_to = mu5250_supplied_to;
	usb_cfg.num_supplicants = ARRAY_SIZE(mu5250_supplied_to);

	bc->bat_psy = devm_power_supply_register(dev, &mu5250_bat_psy_desc, &bat_cfg);
	if (IS_ERR(bc->bat_psy))
		return dev_err_probe(dev, PTR_ERR(bc->bat_psy), "failed to register battery psy\n");

	bc->usb_psy = devm_power_supply_register(dev, &mu5250_usb_psy_desc, &usb_cfg);
	if (IS_ERR(bc->usb_psy))
		return dev_err_probe(dev, PTR_ERR(bc->usb_psy), "failed to register usb psy\n");

	g_bc = bc;

	bc->client = devm_pmic_glink_client_alloc(dev, PMIC_GLINK_OWNER_BATTMGR,
						  mu5250_bc_callback,
						  mu5250_bc_pdr_notify, bc);
	if (IS_ERR(bc->client)) {
		g_bc = NULL;
		return PTR_ERR(bc->client);
	}

	pmic_glink_client_register(bc->client);
	dev_info(dev, "MU5250 PMIC GLINK charger registered (/sys/class/power_supply/{battery,usb})\n");
	return 0;
}

static void mu5250_bc_remove(struct auxiliary_device *adev)
{
	struct mu5250_bc_dev *bc = dev_get_drvdata(&adev->dev);

	if (bc) {
		bc->service_up = false;
		cancel_work_sync(&bc->init_work);
		cancel_work_sync(&bc->vbus_work);
		cancel_delayed_work_sync(&bc->fg_settle_work);
	}
	if (g_bc == bc)
		g_bc = NULL;
}

static const struct auxiliary_device_id mu5250_bc_id_table[] = {
	{ .name = "pmic_glink.power-supply" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, mu5250_bc_id_table);

static struct auxiliary_driver mu5250_bc_driver = {
	.name		= "mu5250_pmic_glink_charger",
	.probe		= mu5250_bc_probe,
	.remove		= mu5250_bc_remove,
	.id_table	= mu5250_bc_id_table,
};

/* --- I2C Driver: silergy,sy6998 (sy6998@6b on i2c-2) --- */

static int mu5250_sy6998_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct mu5250_sy6998_dev *sy;

	sy = devm_kzalloc(dev, sizeof(*sy), GFP_KERNEL);
	if (!sy)
		return -ENOMEM;

	sy->client = client;
	sy->customer_mode = 1;
	sy->last_rx_msg_id = -1;
	sy->sm_state = SY_SM_DISABLED;
	mutex_init(&sy->lock);
	mutex_init(&sy->i2c_lock);
	INIT_DELAYED_WORK(&sy->sm_work, sy6998_sm_work_fn);
	i2c_set_clientdata(client, sy);

	/*
	 * CRITICAL SAFETY: Keep en-gpio (GPIO69), shutdown-pm7550b-gpio (GPIO114),
	 * and usb-dpm-switch-gpio (GPIO118) LOW (0) by default so PM7550B + Dual SMB1394
	 * and USB3/eUSB2 CDC-NCM peripheral data remain active without interruption!
	 */
	sy->en_gpiod = devm_gpiod_get_optional(dev, "en", GPIOD_OUT_LOW);
	if (IS_ERR(sy->en_gpiod))
		return dev_err_probe(dev, PTR_ERR(sy->en_gpiod), "failed to get en-gpio\n");

	sy->shutdown_pm_gpiod = devm_gpiod_get_optional(dev, "shutdown-pm7550b", GPIOD_OUT_LOW);
	if (IS_ERR(sy->shutdown_pm_gpiod))
		return dev_err_probe(dev, PTR_ERR(sy->shutdown_pm_gpiod),
				     "failed to get shutdown-pm7550b-gpio\n");

	sy->dpm_sw_gpiod = devm_gpiod_get_optional(dev, "usb-dpm-switch", GPIOD_OUT_LOW);
	if (IS_ERR(sy->dpm_sw_gpiod))
		return dev_err_probe(dev, PTR_ERR(sy->dpm_sw_gpiod),
				     "failed to get usb-dpm-switch-gpio\n");

	sy->intr_gpiod = devm_gpiod_get_optional(dev, "sy6998pd,intr", GPIOD_IN);
	if (IS_ERR(sy->intr_gpiod))
		sy->intr_gpiod = NULL;

	if (sy->intr_gpiod) {
		int irq = gpiod_to_irq(sy->intr_gpiod);

		if (irq > 0) {
			int ret = devm_request_threaded_irq(dev, irq, NULL,
							    sy6998_irq_thread,
							    IRQF_TRIGGER_FALLING |
							    IRQF_ONESHOT |
							    IRQF_NO_AUTOEN,
							    "sy6998-tcpc", sy);
			if (ret == 0)
				sy->irq = irq;
			else
				dev_warn(dev, "SY6998 IRQ %d request failed (%d), using poll work\n",
					 irq, ret);
		}
	}

	g_sy6998 = sy;
	dev_info(dev, "Silergy SY6998 18W PD/QC OTG controller ready (irq=%d, PM7550B default mode)\n",
		 sy->irq);
	return 0;
}

static void mu5250_sy6998_remove(struct i2c_client *client)
{
	struct mu5250_sy6998_dev *sy = i2c_get_clientdata(client);

	if (sy && sy->otg_powerbank_on)
		sy6998_set_powerbank_otg(sy, false);
	if (g_sy6998 == sy)
		g_sy6998 = NULL;
}

static void mu5250_sy6998_shutdown(struct i2c_client *client)
{
	struct mu5250_sy6998_dev *sy = i2c_get_clientdata(client);

	if (sy && sy->otg_powerbank_on)
		sy6998_set_powerbank_otg(sy, false);
}

static const struct of_device_id mu5250_sy6998_of_match[] = {
	{ .compatible = "silergy,sy6998" },
	{ }
};
MODULE_DEVICE_TABLE(of, mu5250_sy6998_of_match);

static const struct i2c_device_id mu5250_sy6998_id[] = {
	{ "sy6998" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mu5250_sy6998_id);

static struct i2c_driver mu5250_sy6998_driver = {
	.driver = {
		.name = "mu5250-sy6998",
		.of_match_table = mu5250_sy6998_of_match,
	},
	.probe = mu5250_sy6998_probe,
	.remove = mu5250_sy6998_remove,
	.shutdown = mu5250_sy6998_shutdown,
	.id_table = mu5250_sy6998_id,
};

/* --- Module Init / Exit --- */

static bool g_qcom_bat_class_ok;
static bool g_zte_power_class_ok;

static void mu5250_zte_sysfs_cleanup(void)
{
	if (g_zte_stat_dev) {
		device_unregister(g_zte_stat_dev);
		g_zte_stat_dev = NULL;
	}
	if (g_zte_tc_dev) {
		device_unregister(g_zte_tc_dev);
		g_zte_tc_dev = NULL;
	}
	if (g_zte_pb_dev) {
		device_unregister(g_zte_pb_dev);
		g_zte_pb_dev = NULL;
	}
	if (g_zte_chg_dev) {
		device_unregister(g_zte_chg_dev);
		g_zte_chg_dev = NULL;
	}
	if (g_zte_bat_dev) {
		device_unregister(g_zte_bat_dev);
		g_zte_bat_dev = NULL;
	}
	if (g_zte_root_dev) {
		device_unregister(g_zte_root_dev);
		g_zte_root_dev = NULL;
	}
	if (g_zte_power_class_ok) {
		class_unregister(&zte_power_parent_class);
		g_zte_power_class_ok = false;
	}
}

static void mu5250_dummy_release(struct device *dev)
{
	kfree(dev);
}

static struct device *mu5250_create_subdev(struct device *parent, const char *name,
					   const struct attribute_group **groups)
{
	struct device *d;
	int ret;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return NULL;

	device_initialize(d);
	d->parent = parent;
	d->groups = groups;
	d->release = mu5250_dummy_release;
	dev_set_name(d, "%s", name);

	ret = device_add(d);
	if (ret) {
		put_device(d);
		return NULL;
	}
	return d;
}

static int __init mu5250_power_init(void)
{
	int ret;

	if (class_register(&qcom_battery_class) == 0)
		g_qcom_bat_class_ok = true;

	if (class_register(&zte_power_parent_class) == 0) {
		g_zte_power_class_ok = true;
		g_zte_root_dev = device_create_with_groups(&zte_power_parent_class,
							   NULL, MKDEV(0, 0), NULL,
							   zte_root_groups, "zte_power");
		if (IS_ERR(g_zte_root_dev)) {
			g_zte_root_dev = NULL;
		} else {
			g_zte_bat_dev  = mu5250_create_subdev(g_zte_root_dev, "battery_zte", zte_bat_groups);
			g_zte_chg_dev  = mu5250_create_subdev(g_zte_root_dev, "charger_zte", zte_chg_groups);
			g_zte_pb_dev   = mu5250_create_subdev(g_zte_root_dev, "powerbank_zte", zte_pb_groups);
			g_zte_tc_dev   = mu5250_create_subdev(g_zte_root_dev, "type-c_zte", zte_tc_groups);
			g_zte_stat_dev = mu5250_create_subdev(g_zte_root_dev, "statistics_zte", zte_stat_groups);
		}
	}

	ret = auxiliary_driver_register(&mu5250_bc_driver);
	if (ret)
		goto err_cleanup;

	ret = i2c_add_driver(&mu5250_sy6998_driver);
	if (ret) {
		auxiliary_driver_unregister(&mu5250_bc_driver);
		goto err_cleanup;
	}

	return 0;

err_cleanup:
	mu5250_zte_sysfs_cleanup();
	if (g_qcom_bat_class_ok) {
		class_unregister(&qcom_battery_class);
		g_qcom_bat_class_ok = false;
	}
	return ret;
}
module_init(mu5250_power_init);

static void __exit mu5250_power_exit(void)
{
	i2c_del_driver(&mu5250_sy6998_driver);
	auxiliary_driver_unregister(&mu5250_bc_driver);
	mu5250_zte_sysfs_cleanup();
	if (g_qcom_bat_class_ok)
		class_unregister(&qcom_battery_class);
}
module_exit(mu5250_power_exit);

MODULE_DESCRIPTION("Qualcomm SDX75 PM7550B + Dual SMB1394 + Silergy SY6998 Power Driver");
MODULE_LICENSE("GPL");
