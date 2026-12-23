// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm QMI Thermal Mitigation Cooling Driver (TMD v01, service 0x18) &
 * Qualcomm QMI Thermal Sensor Driver (TS v02, service 0x17)
 * forward-ported to Mainline Linux 7.3+ for U60 Pro (MU5250 / SDX75)
 *
 * Based on msm-kernel drivers/thermal/qcom/{qmi_cooling.c,qmi_sensors_v2.c}:
 *   Copyright (c) 2017-2021, The Linux Foundation. All rights reserved.
 *   Copyright (c) 2021-2024, Qualcomm Innovation Center, Inc. All rights reserved.
 */

#define pr_fmt(fmt) "mu5250-qmi-thermal: " fmt

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

/* =========================================================================
 * Part 1: QMI Thermal Mitigation Device Service v01 (Service ID 0x18)
 * ========================================================================= */

#define TMD_SERVICE_ID_V01					0x18
#define TMD_SERVICE_VERS_V01					0x01

#define QMI_TMD_GET_MITIGATION_DEVICE_LIST_REQ_V01		0x0020
#define QMI_TMD_GET_MITIGATION_DEVICE_LIST_RESP_V01		0x0020
#define QMI_TMD_SET_MITIGATION_LEVEL_REQ_V01			0x0021
#define QMI_TMD_SET_MITIGATION_LEVEL_RESP_V01			0x0021

#define QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01		32
#define QMI_TMD_MITIGATION_DEV_LIST_MAX_V01			32
#define QMI_TMD_MITIGATION_DEV_LIST_EXT01_MAX_V01		64

#define TMD_GET_MITIGATION_DEVICE_LIST_REQ_MSG_V01_MAX_MSG_LEN	0
#define TMD_GET_MITIGATION_DEVICE_LIST_RESP_MSG_V01_MAX_MSG_LEN	3279
#define TMD_SET_MITIGATION_LEVEL_REQ_MSG_V01_MAX_MSG_LEN	40

#define QMI_TMD_RESP_TOUT					msecs_to_jiffies(200)
#define QMI_TMD_TXN_WAIT_TOUT					msecs_to_jiffies(3000)

struct tmd_mitigation_dev_id_type_v01 {
	char mitigation_dev_id[QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01 + 1];
};

struct tmd_mitigation_dev_list_type_v01 {
	struct tmd_mitigation_dev_id_type_v01 mitigation_dev_id;
	u8 max_mitigation_level;
};

struct tmd_get_mitigation_device_list_req_msg_v01 {
	char placeholder;
};

struct tmd_get_mitigation_device_list_resp_msg_v01 {
	struct qmi_response_type_v01 resp;
	u8 mitigation_device_list_valid;
	u32 mitigation_device_list_len;
	struct tmd_mitigation_dev_list_type_v01
		mitigation_device_list[QMI_TMD_MITIGATION_DEV_LIST_MAX_V01];
	u8 mitigation_device_list_ext01_valid;
	u32 mitigation_device_list_ext01_len;
	struct tmd_mitigation_dev_list_type_v01
		mitigation_device_list_ext01[QMI_TMD_MITIGATION_DEV_LIST_EXT01_MAX_V01];
};

struct tmd_set_mitigation_level_req_msg_v01 {
	struct tmd_mitigation_dev_id_type_v01 mitigation_dev_id;
	u8 mitigation_level;
};

struct tmd_set_mitigation_level_resp_msg_v01 {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info tmd_mitigation_dev_id_type_v01_ei[] = {
	{
		.data_type  = QMI_STRING,
		.elem_len   = QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01 + 1,
		.elem_size  = sizeof(char),
		.array_type = NO_ARRAY,
		.tlv_type   = 0,
		.offset     = offsetof(struct tmd_mitigation_dev_id_type_v01,
				       mitigation_dev_id),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info tmd_mitigation_dev_list_type_v01_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct tmd_mitigation_dev_id_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0,
		.offset     = offsetof(struct tmd_mitigation_dev_list_type_v01,
				       mitigation_dev_id),
		.ei_array   = tmd_mitigation_dev_id_type_v01_ei,
	},
	{
		.data_type  = QMI_UNSIGNED_1_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0,
		.offset     = offsetof(struct tmd_mitigation_dev_list_type_v01,
				       max_mitigation_level),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info tmd_get_mitigation_device_list_req_msg_v01_ei[] = {
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info tmd_get_mitigation_device_list_resp_msg_v01_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       mitigation_device_list_valid),
	},
	{
		.data_type  = QMI_DATA_LEN,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       mitigation_device_list_len),
	},
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = QMI_TMD_MITIGATION_DEV_LIST_MAX_V01,
		.elem_size  = sizeof(struct tmd_mitigation_dev_list_type_v01),
		.array_type = VAR_LEN_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       mitigation_device_list),
		.ei_array   = tmd_mitigation_dev_list_type_v01_ei,
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       mitigation_device_list_ext01_valid),
	},
	{
		.data_type  = QMI_DATA_LEN,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       mitigation_device_list_ext01_len),
	},
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = QMI_TMD_MITIGATION_DEV_LIST_EXT01_MAX_V01,
		.elem_size  = sizeof(struct tmd_mitigation_dev_list_type_v01),
		.array_type = VAR_LEN_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct tmd_get_mitigation_device_list_resp_msg_v01,
				       mitigation_device_list_ext01),
		.ei_array   = tmd_mitigation_dev_list_type_v01_ei,
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info tmd_set_mitigation_level_req_msg_v01_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct tmd_mitigation_dev_id_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x01,
		.offset     = offsetof(struct tmd_set_mitigation_level_req_msg_v01,
				       mitigation_dev_id),
		.ei_array   = tmd_mitigation_dev_id_type_v01_ei,
	},
	{
		.data_type  = QMI_UNSIGNED_1_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct tmd_set_mitigation_level_req_msg_v01,
				       mitigation_level),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info tmd_set_mitigation_level_resp_msg_v01_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct tmd_set_mitigation_level_resp_msg_v01,
				       resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

struct qmi_tmd_instance;

struct qmi_cooling_device {
	struct device_node		*np;
	char				cdev_name[QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01];
	char				qmi_name[QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01];
	bool				connection_active;
	struct list_head		qmi_node;
	struct thermal_cooling_device	*cdev;
	unsigned int			mtgn_state;
	unsigned int			max_level;
	struct qmi_tmd_instance		*tmd;
};

struct qmi_tmd_instance {
	struct device			*dev;
	struct qmi_handle		handle;
	struct mutex			mutex;
	u32				inst_id;
	struct list_head		tmd_cdev_list;
	struct work_struct		svc_arrive_work;
};

static struct qmi_tmd_instance *tmd_instances;
static int tmd_inst_cnt;
static atomic_t qmi_therm_in_suspend;

static const char * const tmd_device_clients[] = {
	"pa", "pa_fr1", "cx_vdd_limit", "modem", "modem_current",
	"modem_skin", "modem_bw", "modem_bw_backoff", "vbatt_low",
	"charge_state", "mmw0", "mmw1", "mmw2", "mmw3",
	"mmw_skin0", "mmw_skin1", "mmw_skin2", "mmw_skin3",
	"wlan", "wlan_bw", "mmw_skin0_dsc", "mmw_skin1_dsc",
	"mmw_skin2_dsc", "mmw_skin3_dsc", "modem_skin_lte_dsc",
	"modem_skin_nr_dsc", "pa_dsc", "pa_fr1_dsc", "cdsp_sw",
	"cdsp_hw", "cpuv_restriction_cold", "cpr_cold",
	"modem_lte_dsc", "modem_nr_dsc", "modem_nr_scg_dsc",
	"sdr0_lte_dsc", "sdr1_lte_dsc", "sdr0_nr_dsc", "sdr1_nr_dsc",
	"sdr0_nr_scg_dsc", "sdr1_nr_scg_dsc", "pa_lte_sdr0_dsc",
	"pa_lte_sdr1_dsc", "pa_nr_sdr0_dsc", "pa_nr_sdr1_dsc",
	"pa_nr_sdr0_scg_dsc", "pa_nr_sdr1_scg_dsc",
	"mmw0_dsc", "mmw1_dsc", "mmw2_dsc", "mmw3_dsc", "mmw_ific_dsc",
	"modem_lte_sub1_dsc", "modem_nr_sub1_dsc", "modem_nr_scg_sub1_dsc",
	"sdr0_lte_sub1_dsc", "sdr1_lte_sub1_dsc", "sdr0_nr_sub1_dsc",
	"sdr1_nr_sub1_dsc", "pa_lte_sdr0_sub1_dsc", "pa_lte_sdr1_sub1_dsc",
	"pa_nr_sdr0_sub1_dsc", "pa_nr_sdr1_sub1_dsc",
	"pa_nr_sdr0_scg_sub1_dsc", "pa_nr_sdr1_scg_sub1_dsc",
	"mmw0_sub1_dsc", "mmw1_sub1_dsc", "mmw2_sub1_dsc", "mmw3_sub1_dsc",
	"mmw_ific_sub1_dsc", "modem_nr_1rx_dsc", "modem_nr_2rx_dsc",
	"modem_v2x", "dsds_switch_dsc", "modem_tj",
};

static int qmi_cdev_get_max_state(struct thermal_cooling_device *cdev,
				  unsigned long *state)
{
	struct qmi_cooling_device *qmi_cdev = cdev->devdata;

	if (!qmi_cdev)
		return -EINVAL;
	*state = qmi_cdev->max_level;
	return 0;
}

static int qmi_cdev_get_cur_state(struct thermal_cooling_device *cdev,
				  unsigned long *state)
{
	struct qmi_cooling_device *qmi_cdev = cdev->devdata;

	if (!qmi_cdev)
		return -EINVAL;
	*state = qmi_cdev->mtgn_state;
	return 0;
}

static int qmi_tmd_send_state_request(struct qmi_cooling_device *qmi_cdev,
				      u8 state)
{
	struct tmd_set_mitigation_level_req_msg_v01 req = {};
	struct tmd_set_mitigation_level_resp_msg_v01 tmd_resp = {};
	struct qmi_tmd_instance *tmd = qmi_cdev->tmd;
	struct qmi_txn txn;
	int ret;

	if (atomic_read(&qmi_therm_in_suspend))
		return 0;

	strscpy(req.mitigation_dev_id.mitigation_dev_id, qmi_cdev->qmi_name,
		sizeof(req.mitigation_dev_id.mitigation_dev_id));
	req.mitigation_level = state;

	mutex_lock(&tmd->mutex);
	ret = qmi_txn_init(&tmd->handle, &txn,
			   tmd_set_mitigation_level_resp_msg_v01_ei, &tmd_resp);
	if (ret < 0)
		goto out_unlock;

	ret = qmi_send_request(&tmd->handle, NULL, &txn,
			       QMI_TMD_SET_MITIGATION_LEVEL_REQ_V01,
			       TMD_SET_MITIGATION_LEVEL_REQ_MSG_V01_MAX_MSG_LEN,
			       tmd_set_mitigation_level_req_msg_v01_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto out_unlock;
	}

	ret = qmi_txn_wait(&txn, QMI_TMD_RESP_TOUT);
	if (ret < 0)
		goto out_unlock;

	ret = (tmd_resp.resp.result == QMI_RESULT_SUCCESS_V01) ?
	      0 : -EIO;
	if (ret == 0 && state > 0)
		pr_info("applied QMI thermal mitigation %s (%s) = level %u/%u\n",
			qmi_cdev->cdev_name, qmi_cdev->qmi_name,
			state, qmi_cdev->max_level);

out_unlock:
	mutex_unlock(&tmd->mutex);
	return ret;
}

static int qmi_cdev_set_cur_state(struct thermal_cooling_device *cdev,
				  unsigned long state)
{
	struct qmi_cooling_device *qmi_cdev = cdev->devdata;
	int ret = 0;

	if (!qmi_cdev || state > qmi_cdev->max_level)
		return -EINVAL;
	if (qmi_cdev->mtgn_state == state)
		return 0;

	if (qmi_cdev->connection_active)
		ret = qmi_tmd_send_state_request(qmi_cdev, (u8)state);

	qmi_cdev->mtgn_state = (unsigned int)state;
	return ret;
}

static const struct thermal_cooling_device_ops qmi_cdev_ops = {
	.get_max_state = qmi_cdev_get_max_state,
	.get_cur_state = qmi_cdev_get_cur_state,
	.set_cur_state = qmi_cdev_set_cur_state,
};

static void qmi_tmd_bind_list(struct qmi_tmd_instance *tmd,
			      const struct tmd_mitigation_dev_list_type_v01 *list,
			      u32 count, int *reg_cnt)
{
	u32 i;

	for (i = 0; i < count; i++) {
		struct qmi_cooling_device *qmi_cdev;

		list_for_each_entry(qmi_cdev, &tmd->tmd_cdev_list, qmi_node) {
			if (strncasecmp(qmi_cdev->qmi_name,
					list[i].mitigation_dev_id.mitigation_dev_id,
					QMI_TMD_MITIGATION_DEV_ID_LENGTH_MAX_V01))
				continue;

			qmi_cdev->connection_active = true;
			qmi_cdev->max_level = list[i].max_mitigation_level;
			(void)qmi_tmd_send_state_request(qmi_cdev,
							 (u8)qmi_cdev->mtgn_state);
			if (!qmi_cdev->cdev) {
				struct thermal_cooling_device *cdev;

				cdev = thermal_of_cooling_device_register(
					qmi_cdev->np, 0, qmi_cdev->cdev_name,
					qmi_cdev, &qmi_cdev_ops);
				if (!IS_ERR(cdev)) {
					qmi_cdev->cdev = cdev;
					(*reg_cnt)++;
				}
			}
			break;
		}
	}
}

static void qmi_tmd_svc_arrive(struct work_struct *work)
{
	struct qmi_tmd_instance *tmd =
		container_of(work, struct qmi_tmd_instance, svc_arrive_work);
	struct tmd_get_mitigation_device_list_req_msg_v01 req = {};
	struct tmd_get_mitigation_device_list_resp_msg_v01 *tmd_resp;
	struct qmi_txn txn;
	int ret, reg_cnt = 0;

	tmd_resp = kzalloc(sizeof(*tmd_resp), GFP_KERNEL);
	if (!tmd_resp)
		return;

	mutex_lock(&tmd->mutex);
	ret = qmi_txn_init(&tmd->handle, &txn,
			   tmd_get_mitigation_device_list_resp_msg_v01_ei,
			   tmd_resp);
	if (ret < 0) {
		mutex_unlock(&tmd->mutex);
		kfree(tmd_resp);
		return;
	}

	ret = qmi_send_request(&tmd->handle, NULL, &txn,
			       QMI_TMD_GET_MITIGATION_DEVICE_LIST_REQ_V01,
			       TMD_GET_MITIGATION_DEVICE_LIST_REQ_MSG_V01_MAX_MSG_LEN,
			       tmd_get_mitigation_device_list_req_msg_v01_ei,
			       &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		mutex_unlock(&tmd->mutex);
		kfree(tmd_resp);
		return;
	}

	ret = qmi_txn_wait(&txn, QMI_TMD_TXN_WAIT_TOUT);
	mutex_unlock(&tmd->mutex);
	if (ret < 0 || tmd_resp->resp.result != QMI_RESULT_SUCCESS_V01) {
		kfree(tmd_resp);
		return;
	}

	if (tmd_resp->mitigation_device_list_valid)
		qmi_tmd_bind_list(tmd, tmd_resp->mitigation_device_list,
				  tmd_resp->mitigation_device_list_len, &reg_cnt);
	if (tmd_resp->mitigation_device_list_ext01_valid)
		qmi_tmd_bind_list(tmd, tmd_resp->mitigation_device_list_ext01,
				  tmd_resp->mitigation_device_list_ext01_len, &reg_cnt);

	pr_info("QMI TMD inst 0x%x connected (%d modem cooling devices active)\n",
		tmd->inst_id, reg_cnt);
	kfree(tmd_resp);
}

static void qmi_tmd_net_reset(struct qmi_handle *qmi)
{
	struct qmi_tmd_instance *tmd =
		container_of(qmi, struct qmi_tmd_instance, handle);
	struct qmi_cooling_device *qmi_cdev;

	list_for_each_entry(qmi_cdev, &tmd->tmd_cdev_list, qmi_node) {
		if (qmi_cdev->connection_active)
			(void)qmi_tmd_send_state_request(qmi_cdev,
							 (u8)qmi_cdev->mtgn_state);
	}
}

static void qmi_tmd_del_server(struct qmi_handle *qmi,
			       struct qmi_service *service)
{
	struct qmi_tmd_instance *tmd =
		container_of(qmi, struct qmi_tmd_instance, handle);
	struct qmi_cooling_device *qmi_cdev;

	list_for_each_entry(qmi_cdev, &tmd->tmd_cdev_list, qmi_node)
		qmi_cdev->connection_active = false;
}

static int qmi_tmd_new_server(struct qmi_handle *qmi,
			      struct qmi_service *service)
{
	struct qmi_tmd_instance *tmd =
		container_of(qmi, struct qmi_tmd_instance, handle);
	struct sockaddr_qrtr sq = { AF_QIPCRTR, service->node, service->port };

	mutex_lock(&tmd->mutex);
	kernel_connect(qmi->sock, (struct sockaddr_unsized *)&sq, sizeof(sq), 0);
	mutex_unlock(&tmd->mutex);
	schedule_work(&tmd->svc_arrive_work);
	return 0;
}

static const struct qmi_ops qmi_tmd_event_ops = {
	.new_server = qmi_tmd_new_server,
	.del_server = qmi_tmd_del_server,
	.net_reset  = qmi_tmd_net_reset,
};

static void qmi_tmd_cleanup(void)
{
	int idx;

	for (idx = 0; idx < tmd_inst_cnt; idx++) {
		struct qmi_tmd_instance *tmd = &tmd_instances[idx];
		struct qmi_cooling_device *qmi_cdev, *c_next;

		cancel_work_sync(&tmd->svc_arrive_work);
		mutex_lock(&tmd->mutex);
		list_for_each_entry_safe(qmi_cdev, c_next,
					 &tmd->tmd_cdev_list, qmi_node) {
			qmi_cdev->connection_active = false;
			if (qmi_cdev->cdev) {
				thermal_cooling_device_unregister(qmi_cdev->cdev);
				qmi_cdev->cdev = NULL;
			}
			list_del(&qmi_cdev->qmi_node);
		}
		qmi_handle_release(&tmd->handle);
		mutex_unlock(&tmd->mutex);
	}
	tmd_inst_cnt = 0;
}

static int qmi_tmd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *subsys_np, *cdev_np;
	struct qmi_tmd_instance *tmd;
	int subsys_cnt, idx = 0, ret;

	subsys_cnt = of_get_available_child_count(np);
	if (!subsys_cnt)
		return -ENODEV;

	tmd = devm_kcalloc(dev, subsys_cnt, sizeof(*tmd), GFP_KERNEL);
	if (!tmd)
		return -ENOMEM;

	for_each_available_child_of_node(np, subsys_np) {
		if (idx >= subsys_cnt) {
			of_node_put(subsys_np);
			break;
		}
		ret = of_property_read_u32(subsys_np, "qcom,instance-id",
					   &tmd[idx].inst_id);
		if (ret) {
			of_node_put(subsys_np);
			return ret;
		}

		tmd[idx].dev = dev;
		mutex_init(&tmd[idx].mutex);
		INIT_LIST_HEAD(&tmd[idx].tmd_cdev_list);
		INIT_WORK(&tmd[idx].svc_arrive_work, qmi_tmd_svc_arrive);

		for_each_available_child_of_node(subsys_np, cdev_np) {
			struct qmi_cooling_device *qmi_cdev;
			const char *qmi_name;
			size_t i;

			if (of_property_read_string(cdev_np, "qcom,qmi-dev-name",
						    &qmi_name))
				continue;

			for (i = 0; i < ARRAY_SIZE(tmd_device_clients); i++) {
				if (!strcmp(tmd_device_clients[i], qmi_name))
					break;
			}
			if (i >= ARRAY_SIZE(tmd_device_clients))
				continue;

			qmi_cdev = devm_kzalloc(dev, sizeof(*qmi_cdev), GFP_KERNEL);
			if (!qmi_cdev) {
				of_node_put(cdev_np);
				of_node_put(subsys_np);
				return -ENOMEM;
			}
			strscpy(qmi_cdev->cdev_name, cdev_np->name,
				sizeof(qmi_cdev->cdev_name));
			strscpy(qmi_cdev->qmi_name, qmi_name,
				sizeof(qmi_cdev->qmi_name));
			qmi_cdev->tmd = &tmd[idx];
			qmi_cdev->np = cdev_np;
			list_add_tail(&qmi_cdev->qmi_node, &tmd[idx].tmd_cdev_list);
		}
		idx++;
	}

	tmd_instances = tmd;
	tmd_inst_cnt = idx;

	for (idx = 0; idx < tmd_inst_cnt; idx++) {
		if (list_empty(&tmd[idx].tmd_cdev_list))
			continue;
		ret = qmi_handle_init(&tmd[idx].handle,
				      TMD_GET_MITIGATION_DEVICE_LIST_RESP_MSG_V01_MAX_MSG_LEN,
				      &qmi_tmd_event_ops, NULL);
		if (ret < 0) {
			tmd_inst_cnt = idx;
			qmi_tmd_cleanup();
			return ret;
		}
		ret = qmi_add_lookup(&tmd[idx].handle, TMD_SERVICE_ID_V01,
				     TMD_SERVICE_VERS_V01, tmd[idx].inst_id);
		if (ret < 0) {
			tmd_inst_cnt = idx + 1;
			qmi_tmd_cleanup();
			return ret;
		}
	}

	return 0;
}

static void qmi_tmd_remove(struct platform_device *pdev)
{
	qmi_tmd_cleanup();
}

static const struct of_device_id qmi_tmd_of_match[] = {
	{ .compatible = "qcom,qmi-cooling-devices" },
	{ }
};
MODULE_DEVICE_TABLE(of, qmi_tmd_of_match);

static struct platform_driver qmi_tmd_driver = {
	.probe	= qmi_tmd_probe,
	.remove	= qmi_tmd_remove,
	.driver	= {
		.name		= "qmi-cooling-device",
		.of_match_table	= qmi_tmd_of_match,
	},
};

/* =========================================================================
 * Part 2: QMI Thermal Sensor Service v02 (Service ID 0x17)
 * ========================================================================= */

#define TS_SERVICE_ID_V02					0x17
#define TS_SERVICE_VERS_V02					0x02

#define QMI_TS_GET_TOTAL_NUM_OF_SENSORS_REQ_V02			0x0030
#define QMI_TS_GET_SENSOR_LIST_REQ_V02				0x0031
#define QMI_TS_REGISTER_NOTIFICATION_TEMP_REQ_V02		0x0032
#define QMI_TS_TEMP_REPORT_IND_V02				0x0033

#define QMI_TS_SENSOR_ID_LENGTH_MAX_V02				32
#define QMI_TS_SENSOR_LIST_MAX_V02				96

#define TS_GET_TOTAL_NUM_OF_SENSORS_REQ_MSG_V02_MAX_MSG_LEN	0
#define TS_GET_SENSOR_LIST_REQ_MSG_V02_MAX_MSG_LEN		7
#define TS_GET_SENSOR_LIST_RESP_MSG_V02_MAX_MSG_LEN		3179
#define TS_REGISTER_NOTIFICATION_TEMP_REQ_MSG_V02_MAX_MSG_LEN	61

#define QMI_TS_TXN_WAIT_TOUT					msecs_to_jiffies(3000)

/* Exact stock qmi_sensors.h sensor ID enum matching DT <#thermal-sensor-cells = 1> */
static const char * const qmi_ts_sensor_clients[] = {
	"pa", "pa_1", "pa_2", "qfe_pa0", "qfe_wtr0", "modem_tsens",
	"qfe_mmw0", "qfe_mmw1", "qfe_mmw2", "qfe_mmw3", "xo_therm",
	"qfe_pa_mdm", "qfe_pa_wtr", "qfe_mmw_streamer0",
	"qfe_mmw0_mod", "qfe_mmw1_mod", "qfe_mmw2_mod", "qfe_mmw3_mod",
	"qfe_ret_pa0", "qfe_wtr_pa0", "qfe_wtr_pa1", "qfe_wtr_pa2",
	"qfe_wtr_pa3", "sys_therm1", "sys_therm2", "modem_tsens1",
	"mmw_pa1", "mmw_pa2", "mmw_pa3", "sdr_mmw_therm", "qtm_therm",
	"modem_bcl_warn", "sdr0_pa0", "sdr0_pa1", "sdr0_pa2", "sdr0_pa3",
	"sdr0_pa4", "sdr0_pa5", "sdr0", /* index 38 = 0x26 */
	"sdr1_pa0", "sdr1_pa1", "sdr1_pa2", "sdr1_pa3", "sdr1_pa4",
	"sdr1_pa5", "sdr1",
	"mmw0", "mmw1", "mmw2", "mmw3", "mmw_ific0", /* indices 46..50 = 0x2e..0x32 */
	"sub1_modem_cfg", "sub1_lte_cc", "sub1_mcg_fr1_cc", "sub1_mcg_fr2_cc",
	"sub1_scg_fr1_cc", "sub1_scg_fr2_cc", "sub2_modem_cfg", "sub2_lte_cc",
	"sub2_mcg_fr1_cc", "sub2_mcg_fr2_cc", "sub2_scg_fr1_cc",
	"sub2_scg_fr2_cc", "isense_trim",
	"epm0", "epm1", "epm2", "epm3", "epm4", "epm5", "epm6", "epm7", /* 64..71 = 0x40..0x47 */
	"sdr0_pa", /* index 72 = 0x48 */
	"sdr1_pa", "sdr2_pa", "sdr3_pa", "sdr4_pa", "sdr5_pa", "sdr6_pa",
	"sdr7_pa", "sdr2", "sdr3", "sdr4", "sdr5", "sdr6", "sdr7",
	"rf_cal", "modem_cfg", "lte_cc", "mcg_fr1_cc", "mcg_fr2_cc",
	"scg_fr1_cc", "scg_fr2_cc",
};

struct ts_sensor_type_v02 {
	char sensor_id[QMI_TS_SENSOR_ID_LENGTH_MAX_V02 + 1];
};

struct ts_get_total_num_of_sensors_req_msg_v02 {
	char placeholder;
};

struct ts_get_total_num_of_sensors_resp_msg_v02 {
	struct qmi_response_type_v01 resp;
	u32 total_num_sensors;
};

struct ts_get_sensor_list_req_msg_v02 {
	u32 list_index;
};

struct ts_get_sensor_list_resp_msg_v02 {
	struct qmi_response_type_v01 resp;
	u8 sensor_list_valid;
	u32 sensor_list_len;
	struct ts_sensor_type_v02 sensor_list[QMI_TS_SENSOR_LIST_MAX_V02];
};

struct ts_register_notification_temp_req_msg_v02 {
	struct ts_sensor_type_v02 sensor_id;
	u8 send_current_temp_report;
	u8 temp_threshold_high_valid;
	int temp_threshold_high;
	u8 temp_threshold_low_valid;
	int temp_threshold_low;
	u8 seq_num_valid;
	u32 seq_num;
};

struct ts_register_notification_temp_resp_msg_v02 {
	struct qmi_response_type_v01 resp;
};

enum ts_temp_report_type_enum_v02 {
	TS_TEMP_REPORT_TYPE_ENUM_MIN_VAL_V02 = INT_MIN,
	QMI_TS_TEMP_REPORT_CURRENT_TEMP_V02  = 0,
	QMI_TS_TEMP_REPORT_THRESHOLD_HIGH_V02 = 1,
	QMI_TS_TEMP_REPORT_THRESHOLD_LOW_V02  = 2,
	TS_TEMP_REPORT_TYPE_ENUM_MAX_VAL_V02 = INT_MAX,
};

struct ts_temp_report_ind_msg_v02 {
	struct ts_sensor_type_v02 sensor_id;
	enum ts_temp_report_type_enum_v02 report_type;
	u8 temp_valid;
	int temp;
	u8 seq_num_valid;
	u32 seq_num;
};

static const struct qmi_elem_info ts_sensor_type_v02_ei[] = {
	{
		.data_type  = QMI_STRING,
		.elem_len   = QMI_TS_SENSOR_ID_LENGTH_MAX_V02 + 1,
		.elem_size  = sizeof(char),
		.array_type = NO_ARRAY,
		.tlv_type   = 0,
		.offset     = offsetof(struct ts_sensor_type_v02, sensor_id),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_get_total_num_of_sensors_req_msg_v02_ei[] = {
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_get_total_num_of_sensors_resp_msg_v02_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct ts_get_total_num_of_sensors_resp_msg_v02,
				       resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u32),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x03,
		.offset     = offsetof(struct ts_get_total_num_of_sensors_resp_msg_v02,
				       total_num_sensors),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_get_sensor_list_req_msg_v02_ei[] = {
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u32),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x01,
		.offset     = offsetof(struct ts_get_sensor_list_req_msg_v02,
				       list_index),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_get_sensor_list_resp_msg_v02_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct ts_get_sensor_list_resp_msg_v02,
				       resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_get_sensor_list_resp_msg_v02,
				       sensor_list_valid),
	},
	{
		.data_type  = QMI_DATA_LEN,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_get_sensor_list_resp_msg_v02,
				       sensor_list_len),
	},
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = QMI_TS_SENSOR_LIST_MAX_V02,
		.elem_size  = sizeof(struct ts_sensor_type_v02),
		.array_type = VAR_LEN_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_get_sensor_list_resp_msg_v02,
				       sensor_list),
		.ei_array   = ts_sensor_type_v02_ei,
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_register_notification_temp_req_msg_v02_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct ts_sensor_type_v02),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x01,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       sensor_id),
		.ei_array   = ts_sensor_type_v02_ei,
	},
	{
		.data_type  = QMI_UNSIGNED_1_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       send_current_temp_report),
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       temp_threshold_high_valid),
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(int),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       temp_threshold_high),
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       temp_threshold_low_valid),
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(int),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       temp_threshold_low),
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x12,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       seq_num_valid),
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u32),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x12,
		.offset     = offsetof(struct ts_register_notification_temp_req_msg_v02,
				       seq_num),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_register_notification_temp_resp_msg_v02_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct qmi_response_type_v01),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct ts_register_notification_temp_resp_msg_v02,
				       resp),
		.ei_array   = qmi_response_type_v01_ei,
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

static const struct qmi_elem_info ts_temp_report_ind_msg_v02_ei[] = {
	{
		.data_type  = QMI_STRUCT,
		.elem_len   = 1,
		.elem_size  = sizeof(struct ts_sensor_type_v02),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x01,
		.offset     = offsetof(struct ts_temp_report_ind_msg_v02,
				       sensor_id),
		.ei_array   = ts_sensor_type_v02_ei,
	},
	{
		.data_type  = QMI_SIGNED_4_BYTE_ENUM,
		.elem_len   = 1,
		.elem_size  = sizeof(enum ts_temp_report_type_enum_v02),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x02,
		.offset     = offsetof(struct ts_temp_report_ind_msg_v02,
				       report_type),
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_temp_report_ind_msg_v02,
				       temp_valid),
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(int),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x10,
		.offset     = offsetof(struct ts_temp_report_ind_msg_v02,
				       temp),
	},
	{
		.data_type  = QMI_OPT_FLAG,
		.elem_len   = 1,
		.elem_size  = sizeof(u8),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct ts_temp_report_ind_msg_v02,
				       seq_num_valid),
	},
	{
		.data_type  = QMI_UNSIGNED_4_BYTE,
		.elem_len   = 1,
		.elem_size  = sizeof(u32),
		.array_type = NO_ARRAY,
		.tlv_type   = 0x11,
		.offset     = offsetof(struct ts_temp_report_ind_msg_v02,
				       seq_num),
	},
	{
		.data_type  = QMI_EOTI,
		.array_type = NO_ARRAY,
		.tlv_type   = QMI_COMMON_TLV_TYPE,
	},
};

struct qmi_ts_instance;

struct qmi_sensor {
	struct device			*dev;
	char				qmi_name[40];
	bool				connection_active;
	struct list_head		ts_node;
	struct thermal_zone_device	*tz_dev;
	s32				last_reading;
	s32				high_thresh;
	s32				low_thresh;
	int				sens_type;
	struct qmi_ts_instance		*ts;
	struct work_struct		therm_notify_work;
};

struct qmi_ts_instance {
	struct device			*dev;
	struct qmi_handle		handle;
	struct mutex			mutex;
	u32				inst_id;
	struct list_head		ts_sensor_list;
	struct work_struct		svc_arrive_work;
};

static struct qmi_ts_instance *ts_instances;
static int ts_inst_cnt;

static int qmi_therm_pm_notify(struct notifier_block *nb,
			       unsigned long mode, void *_unused)
{
	switch (mode) {
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
	case PM_SUSPEND_PREPARE:
		atomic_set(&qmi_therm_in_suspend, 1);
		break;
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		atomic_set(&qmi_therm_in_suspend, 0);
		break;
	default:
		break;
	}
	return 0;
}

static struct notifier_block qmi_therm_pm_nb = {
	.notifier_call = qmi_therm_pm_notify,
};

static void qmi_ts_thresh_notify(struct work_struct *work)
{
	struct qmi_sensor *qmi_sens =
		container_of(work, struct qmi_sensor, therm_notify_work);

	if (qmi_sens->tz_dev)
		thermal_zone_device_update(qmi_sens->tz_dev, THERMAL_TRIP_VIOLATED);
}

static void qmi_ts_ind_cb_v02(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			      struct qmi_txn *txn, const void *decoded)
{
	const struct ts_temp_report_ind_msg_v02 *ind_msg = decoded;
	struct qmi_ts_instance *ts =
		container_of(qmi, struct qmi_ts_instance, handle);
	struct qmi_sensor *qmi_sens;
	bool notify;

	if (!ind_msg || !ind_msg->temp_valid)
		return;

	notify = (ind_msg->report_type != QMI_TS_TEMP_REPORT_CURRENT_TEMP_V02) ||
		 ind_msg->seq_num_valid;

	list_for_each_entry(qmi_sens, &ts->ts_sensor_list, ts_node) {
		if (strncasecmp(qmi_sens->qmi_name,
				ind_msg->sensor_id.sensor_id,
				QMI_TS_SENSOR_ID_LENGTH_MAX_V02))
			continue;

		qmi_sens->last_reading = ind_msg->temp;
		if (qmi_sens->tz_dev && notify &&
		    (qmi_sens->last_reading >= qmi_sens->high_thresh ||
		     qmi_sens->last_reading <= qmi_sens->low_thresh))
			queue_work(system_highpri_wq, &qmi_sens->therm_notify_work);
		return;
	}
}

static int qmi_ts_send_request(struct qmi_ts_instance *ts, int msg_id,
			       size_t len, const struct qmi_elem_info *req_ei,
			       const struct qmi_elem_info *resp_ei,
			       const void *req, void *resp,
			       const struct qmi_response_type_v01 *resp_data)
{
	struct qmi_txn txn;
	int ret;

	mutex_lock(&ts->mutex);
	ret = qmi_txn_init(&ts->handle, &txn, resp_ei, resp);
	if (ret < 0)
		goto out_unlock;

	ret = qmi_send_request(&ts->handle, NULL, &txn, msg_id, len, req_ei, req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		goto out_unlock;
	}

	ret = qmi_txn_wait(&txn, QMI_TS_TXN_WAIT_TOUT);
	if (ret < 0)
		goto out_unlock;

	ret = (resp_data->result == QMI_RESULT_SUCCESS_V01) ? 0 : -EIO;

out_unlock:
	mutex_unlock(&ts->mutex);
	return ret;
}

static int qmi_ts_request(struct qmi_sensor *qmi_sens,
			  bool send_current_temp_report)
{
	struct ts_register_notification_temp_resp_msg_v02 resp = {};
	struct ts_register_notification_temp_req_msg_v02 req = {};

	strscpy(req.sensor_id.sensor_id, qmi_sens->qmi_name,
		sizeof(req.sensor_id.sensor_id));
	if (send_current_temp_report) {
		req.send_current_temp_report = 1;
		req.seq_num_valid = 1;
		req.seq_num = 0;
	} else {
		req.temp_threshold_high_valid = (qmi_sens->high_thresh != INT_MAX);
		req.temp_threshold_high = qmi_sens->high_thresh;
		req.temp_threshold_low_valid = (qmi_sens->low_thresh != -INT_MAX);
		req.temp_threshold_low = qmi_sens->low_thresh;
	}

	return qmi_ts_send_request(qmi_sens->ts,
				   QMI_TS_REGISTER_NOTIFICATION_TEMP_REQ_V02,
				   TS_REGISTER_NOTIFICATION_TEMP_REQ_MSG_V02_MAX_MSG_LEN,
				   ts_register_notification_temp_req_msg_v02_ei,
				   ts_register_notification_temp_resp_msg_v02_ei,
				   &req, &resp, &resp.resp);
}

static int qmi_sensor_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct qmi_sensor *qmi_sens = thermal_zone_device_priv(tz);

	if (!qmi_sens)
		return -EINVAL;
	if (qmi_sens->connection_active && !atomic_read(&qmi_therm_in_suspend))
		(void)qmi_ts_request(qmi_sens, true);

	*temp = qmi_sens->last_reading;
	return 0;
}

static int qmi_sensor_set_trips(struct thermal_zone_device *tz, int low, int high)
{
	struct qmi_sensor *qmi_sens = thermal_zone_device_priv(tz);

	if (!qmi_sens)
		return -EINVAL;
	if (qmi_sens->high_thresh == high && qmi_sens->low_thresh == low)
		return 0;

	qmi_sens->high_thresh = high;
	qmi_sens->low_thresh = low;
	if (!qmi_sens->connection_active || atomic_read(&qmi_therm_in_suspend))
		return 0;

	return qmi_ts_request(qmi_sens, false);
}

static const struct thermal_zone_device_ops qmi_sensor_ops = {
	.get_temp  = qmi_sensor_get_temp,
	.set_trips = qmi_sensor_set_trips,
};

static const struct qmi_msg_handler qmi_ts_handlers[] = {
	{
		.type         = QMI_INDICATION,
		.msg_id       = QMI_TS_TEMP_REPORT_IND_V02,
		.ei           = ts_temp_report_ind_msg_v02_ei,
		.decoded_size = sizeof(struct ts_temp_report_ind_msg_v02),
		.fn           = qmi_ts_ind_cb_v02,
	},
	{ }
};

static void qmi_ts_svc_arrive(struct work_struct *work)
{
	struct qmi_ts_instance *ts =
		container_of(work, struct qmi_ts_instance, svc_arrive_work);
	struct ts_get_total_num_of_sensors_req_msg_v02 tot_req = {};
	struct ts_get_total_num_of_sensors_resp_msg_v02 tot_resp = {};
	struct ts_get_sensor_list_req_msg_v02 list_req = {};
	struct ts_get_sensor_list_resp_msg_v02 *list_resp;
	int ret, i, sensor_list_itr, reg_cnt = 0;
	u32 j;

	list_resp = kzalloc(sizeof(*list_resp), GFP_KERNEL);
	if (!list_resp)
		return;

	ret = qmi_ts_send_request(ts, QMI_TS_GET_TOTAL_NUM_OF_SENSORS_REQ_V02,
				  TS_GET_TOTAL_NUM_OF_SENSORS_REQ_MSG_V02_MAX_MSG_LEN,
				  ts_get_total_num_of_sensors_req_msg_v02_ei,
				  ts_get_total_num_of_sensors_resp_msg_v02_ei,
				  &tot_req, &tot_resp, &tot_resp.resp);
	if (ret < 0)
		goto out_free;

	sensor_list_itr = DIV_ROUND_UP(tot_resp.total_num_sensors,
				       QMI_TS_SENSOR_LIST_MAX_V02);

	for (i = 0; i < sensor_list_itr; i++) {
		memset(&list_req, 0, sizeof(list_req));
		memset(list_resp, 0, sizeof(*list_resp));
		list_req.list_index = i;

		ret = qmi_ts_send_request(ts, QMI_TS_GET_SENSOR_LIST_REQ_V02,
					  TS_GET_SENSOR_LIST_REQ_MSG_V02_MAX_MSG_LEN,
					  ts_get_sensor_list_req_msg_v02_ei,
					  ts_get_sensor_list_resp_msg_v02_ei,
					  &list_req, list_resp, &list_resp->resp);
		if (ret < 0)
			goto out_free;

		for (j = 0; j < list_resp->sensor_list_len; j++) {
			struct qmi_sensor *qmi_sens;

			list_for_each_entry(qmi_sens, &ts->ts_sensor_list, ts_node) {
				if (strncasecmp(qmi_sens->qmi_name,
						list_resp->sensor_list[j].sensor_id,
						QMI_TS_SENSOR_ID_LENGTH_MAX_V02))
					continue;

				qmi_sens->connection_active = true;
				(void)qmi_ts_request(qmi_sens, true);
				usleep_range(3000, 5000);
				if (!qmi_sens->tz_dev) {
					struct thermal_zone_device *tzd;

					tzd = devm_thermal_of_zone_register(
						qmi_sens->dev,
						qmi_sens->sens_type + (int)ts->inst_id,
						qmi_sens, &qmi_sensor_ops);
					if (!IS_ERR(tzd)) {
						qmi_sens->tz_dev = tzd;
						reg_cnt++;
					}
				} else {
					(void)qmi_ts_request(qmi_sens, false);
				}
				break;
			}
		}
	}

	pr_info("QMI TS v02 inst 0x%x connected (%d RF/PA thermal zones active)\n",
		ts->inst_id, reg_cnt);

out_free:
	kfree(list_resp);
}

static void qmi_ts_net_reset(struct qmi_handle *qmi)
{
	struct qmi_ts_instance *ts =
		container_of(qmi, struct qmi_ts_instance, handle);
	struct qmi_sensor *qmi_sens;

	list_for_each_entry(qmi_sens, &ts->ts_sensor_list, ts_node) {
		if (!qmi_sens->connection_active)
			continue;
		(void)qmi_ts_request(qmi_sens, true);
		(void)qmi_ts_request(qmi_sens, false);
	}
}

static void qmi_ts_del_server(struct qmi_handle *qmi,
			      struct qmi_service *service)
{
	struct qmi_ts_instance *ts =
		container_of(qmi, struct qmi_ts_instance, handle);
	struct qmi_sensor *qmi_sens;

	list_for_each_entry(qmi_sens, &ts->ts_sensor_list, ts_node)
		qmi_sens->connection_active = false;
}

static int qmi_ts_new_server(struct qmi_handle *qmi,
			     struct qmi_service *service)
{
	struct qmi_ts_instance *ts =
		container_of(qmi, struct qmi_ts_instance, handle);
	struct sockaddr_qrtr sq = { AF_QIPCRTR, service->node, service->port };

	mutex_lock(&ts->mutex);
	kernel_connect(qmi->sock, (struct sockaddr_unsized *)&sq, sizeof(sq), 0);
	mutex_unlock(&ts->mutex);
	queue_work(system_highpri_wq, &ts->svc_arrive_work);
	return 0;
}

static const struct qmi_ops qmi_ts_event_ops = {
	.new_server = qmi_ts_new_server,
	.del_server = qmi_ts_del_server,
	.net_reset  = qmi_ts_net_reset,
};

static void qmi_ts_cleanup(void)
{
	int idx;

	for (idx = 0; idx < ts_inst_cnt; idx++) {
		struct qmi_ts_instance *ts = &ts_instances[idx];
		struct qmi_sensor *qmi_sens, *c_next;

		cancel_work_sync(&ts->svc_arrive_work);
		mutex_lock(&ts->mutex);
		list_for_each_entry_safe(qmi_sens, c_next,
					 &ts->ts_sensor_list, ts_node) {
			qmi_sens->connection_active = false;
			cancel_work_sync(&qmi_sens->therm_notify_work);
			if (qmi_sens->tz_dev) {
				devm_thermal_of_zone_unregister(qmi_sens->dev,
								qmi_sens->tz_dev);
				qmi_sens->tz_dev = NULL;
			}
			list_del(&qmi_sens->ts_node);
		}
		qmi_handle_release(&ts->handle);
		mutex_unlock(&ts->mutex);
	}
	ts_inst_cnt = 0;
}

static int qmi_ts_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *subsys_np;
	struct qmi_ts_instance *ts;
	int subsys_cnt, idx = 0, ret;

	subsys_cnt = of_get_available_child_count(np);
	if (!subsys_cnt)
		return -ENODEV;

	ts = devm_kcalloc(dev, subsys_cnt, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	for_each_available_child_of_node(np, subsys_np) {
		int sens_cnt, s_idx;

		if (idx >= subsys_cnt) {
			of_node_put(subsys_np);
			break;
		}
		ret = of_property_read_u32(subsys_np, "qcom,instance-id",
					   &ts[idx].inst_id);
		if (ret) {
			of_node_put(subsys_np);
			return ret;
		}

		ts[idx].dev = dev;
		mutex_init(&ts[idx].mutex);
		INIT_LIST_HEAD(&ts[idx].ts_sensor_list);
		INIT_WORK(&ts[idx].svc_arrive_work, qmi_ts_svc_arrive);

		sens_cnt = of_property_count_strings(subsys_np,
						     "qcom,qmi-sensor-names");
		for (s_idx = 0; s_idx < sens_cnt; s_idx++) {
			struct qmi_sensor *qmi_sens;
			const char *qmi_name;
			size_t i;

			if (of_property_read_string_index(subsys_np,
							  "qcom,qmi-sensor-names",
							  s_idx, &qmi_name))
				continue;

			for (i = 0; i < ARRAY_SIZE(qmi_ts_sensor_clients); i++) {
				if (!strcmp(qmi_ts_sensor_clients[i], qmi_name))
					break;
			}
			if (i >= ARRAY_SIZE(qmi_ts_sensor_clients))
				continue;

			qmi_sens = devm_kzalloc(dev, sizeof(*qmi_sens), GFP_KERNEL);
			if (!qmi_sens) {
				of_node_put(subsys_np);
				return -ENOMEM;
			}
			strscpy(qmi_sens->qmi_name, qmi_name,
				sizeof(qmi_sens->qmi_name));
			qmi_sens->sens_type = (int)i;
			qmi_sens->ts = &ts[idx];
			qmi_sens->dev = dev;
			qmi_sens->last_reading = 25000;
			qmi_sens->high_thresh = INT_MAX;
			qmi_sens->low_thresh = -INT_MAX;
			INIT_WORK(&qmi_sens->therm_notify_work, qmi_ts_thresh_notify);
			list_add_tail(&qmi_sens->ts_node, &ts[idx].ts_sensor_list);
		}
		idx++;
	}

	ts_instances = ts;
	ts_inst_cnt = idx;

	for (idx = 0; idx < ts_inst_cnt; idx++) {
		if (list_empty(&ts[idx].ts_sensor_list))
			continue;
		ret = qmi_handle_init(&ts[idx].handle,
				      TS_GET_SENSOR_LIST_RESP_MSG_V02_MAX_MSG_LEN,
				      &qmi_ts_event_ops, qmi_ts_handlers);
		if (ret < 0) {
			ts_inst_cnt = idx;
			qmi_ts_cleanup();
			return ret;
		}
		ret = qmi_add_lookup(&ts[idx].handle, TS_SERVICE_ID_V02,
				     TS_SERVICE_VERS_V02, ts[idx].inst_id);
		if (ret < 0) {
			ts_inst_cnt = idx + 1;
			qmi_ts_cleanup();
			return ret;
		}
	}

	return 0;
}

static void qmi_ts_remove(struct platform_device *pdev)
{
	qmi_ts_cleanup();
}

static const struct of_device_id qmi_ts_of_match[] = {
	{ .compatible = "qcom,qmi-sensors" },
	{ }
};
MODULE_DEVICE_TABLE(of, qmi_ts_of_match);

static struct platform_driver qmi_ts_driver = {
	.probe	= qmi_ts_probe,
	.remove	= qmi_ts_remove,
	.driver	= {
		.name		= "qmi-therm-sensors-v2",
		.of_match_table	= qmi_ts_of_match,
	},
};

static int __init mu5250_qmi_thermal_init(void)
{
	int ret;

	atomic_set(&qmi_therm_in_suspend, 0);
	register_pm_notifier(&qmi_therm_pm_nb);

	ret = platform_driver_register(&qmi_tmd_driver);
	if (ret) {
		unregister_pm_notifier(&qmi_therm_pm_nb);
		return ret;
	}

	ret = platform_driver_register(&qmi_ts_driver);
	if (ret) {
		platform_driver_unregister(&qmi_tmd_driver);
		unregister_pm_notifier(&qmi_therm_pm_nb);
		return ret;
	}

	return 0;
}
module_init(mu5250_qmi_thermal_init);

static void __exit mu5250_qmi_thermal_exit(void)
{
	platform_driver_unregister(&qmi_ts_driver);
	platform_driver_unregister(&qmi_tmd_driver);
	unregister_pm_notifier(&qmi_therm_pm_nb);
}
module_exit(mu5250_qmi_thermal_exit);

MODULE_DESCRIPTION("Qualcomm SDX75 QMI Thermal Mitigation & RF PA Sensor Driver");
MODULE_LICENSE("GPL");
