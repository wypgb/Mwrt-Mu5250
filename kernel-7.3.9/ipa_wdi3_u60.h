/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * U60 Pro (MU5250 / SDX75 + WCN7850) Native IPAv6.0 + ath12k WDI3_V2 Bridge
 */
#ifndef _LINUX_IPA_WDI3_U60_H_
#define _LINUX_IPA_WDI3_U60_H_

#include <linux/types.h>
#include <linux/if_ether.h>
#include <linux/in6.h>
#include <linux/io.h>
#include <linux/netdevice.h>

struct device;
struct ipa;
struct seq_file;

struct ipa_u60_wdi3_wlan_params {
	struct device *wlan_dev;	/* WCN7850 PCIe struct device (SID 0x801) */
	void *priv;			/* struct ath12k_base * */

	/* TX (IPA -> WCN7850): Transfer ring = WBM2SW6, Event ring = TCL5 */
	dma_addr_t tx_xfer_ring_iova;	/* WBM2SW6 base IOVA (mapped in 0x421) */
	u32 tx_xfer_ring_size;		/* bytes (1024 * 32 = 32768) */
	phys_addr_t tx_xfer_db_pa;	/* PCIe BAR0 PA of WBM2SW6 TP shadow/reg */

	dma_addr_t tx_evt_ring_iova;	/* TCL5 base IOVA (mapped in 0x421) */
	u32 tx_evt_ring_size;		/* bytes (1024 * 32 = 32768) */
	phys_addr_t tx_evt_db_pa;	/* PCIe BAR0 PA of TCL5 HP shadow/reg */
	u8 tx_bank_id;			/* Dedicated IPA TCL bank_id (6) */
	u8 tx_pmac_id;			/* 0 */

	/* RX (WCN7850 -> IPA): Transfer ring = REO2SW4, Event ring = RXDMA_BUF2 */
	dma_addr_t rx_xfer_ring_iova;	/* REO2SW4 base IOVA (mapped in 0x421) */
	u32 rx_xfer_ring_size;		/* bytes (DP_REO_DST_RING_SIZE * 32) */
	phys_addr_t rx_xfer_db_pa;	/* PCIe BAR0 PA of REO2SW4 TP shadow/reg */

	dma_addr_t rx_evt_ring_iova;	/* SW2RXDMA_BUF2 base IOVA (mapped in 0x421) */
	u32 rx_evt_ring_size;		/* bytes (4096 * 8 = 32768, matches Stock 5.15 & SW2RXDMA_BUF0) */
	dma_addr_t rx_evt_db_iova;	/* DDR IOVA of SW2RXDMA_BUF2 HP in hal.wrp (mapped in 0x421) */
	u16 rx_pkt_offset;		/* hal_desc_sz + 2 (L3_HDR_PAD) */
	bool rx_metadata_v1a;		/* true for ATH12K_PEER_METADATA_V1A */

	/* Callback invoked once GSI ch 0 & ch 3 are allocated & started */
	int (*on_pipes_activated)(void *priv,
				  phys_addr_t rx_gsi_db_pa,
				  phys_addr_t tx_gsi_db_pa,
				  void __iomem *tx_gsi_db_iomem);
	void (*on_pipes_paused)(void *priv);
	void (*on_pipes_resumed)(void *priv);
	void (*on_pipes_deactivated)(void *priv);
	void (*dump_wlan_rings)(void *priv, struct seq_file *m);
};

struct ipa_u60_ul_flow_spec {
	unsigned long cookie;
	bool is_ipv6;
	u8 ip_proto;			/* IPPROTO_TCP (6) or IPPROTO_UDP (17) */
	u8 sta_mac[ETH_ALEN];		/* Optional STA MAC (all-zero = any/manual) */
	__be16 sport;
	__be16 dport;
	union {
		struct {
			__be32 saddr;
			__be32 daddr;
		} v4;
		struct {
			struct in6_addr saddr;
			struct in6_addr daddr;
		} v6;
	};
};

struct ipa_u60_dl_qmi_rule {
	bool is_ipv6;
	u8 ip_proto;			/* IPPROTO_TCP (6) or IPPROTO_UDP (17) */
	u8 mux_id;			/* QMAP mux_id (1 for rmnet_data0) */
	u8 rt_tbl_idx;			/* AP V4_ROUTE / V6_ROUTE index (17..30) */
	bool dst_nat;			/* true: DST_NAT (2), false: ROUTING (3) */
	u16 rule_id;			/* AP-owned rule_id (< 0x300) */
	__be16 sport;			/* Remote WAN server source port */
	__be16 dport;			/* Public WAN destination port (or STA v6 port) */
	union {
		struct {
			__be32 saddr;	/* Remote WAN server IPv4 */
			__be32 daddr;	/* Public WAN IPv4 (rmnet_data0) */
		} v4;
		struct {
			struct in6_addr saddr;
			struct in6_addr daddr;
		} v6;
	};
};

#if IS_ENABLED(CONFIG_QCOM_IPA)
int ipa_u60_wdi3_smmu_map(struct device *wlan_dev, dma_addr_t iova, size_t size);
void ipa_u60_wdi3_smmu_unmap(struct device *wlan_dev, dma_addr_t iova, size_t size);
bool ipa_u60_wdi3_smmu_ready(void);

int ipa_u60_wdi3_register_wlan(const struct ipa_u60_wdi3_wlan_params *params);
void ipa_u60_wdi3_unregister_wlan(void *priv);

void ipa_u60_wdi3_register_vdev(struct net_device *ndev, u8 vdev_id, const u8 *mac);
void ipa_u60_wdi3_register_sta_vdev(struct net_device *ndev, u8 vdev_id, const u8 *mac);
void ipa_u60_wdi3_unregister_vdev(u8 vdev_id);
void ipa_u60_wdi3_sync_peer(u8 vdev_id, u16 peer_id, u16 ast_hash,
			    const u8 *sta_mac, bool add);
void ipa_u60_wdi3_sync_sta_peer(u8 vdev_id, u16 peer_id, u16 ast_hash,
				const u8 *bssid, bool add);
unsigned long ipa_u60_wdi3_get_peer_last_active(const u8 *sta_mac);
bool ipa_u60_wdi3_pipes_active(void);
bool ipa_u60_wdi3_ep1_owned(void);

void ipa_u60_wdi3_reset_modem_ul_routes(void);
void ipa_u60_wdi3_record_modem_ul_route(u8 mux_id, bool is_ipv6, u8 qmi_action,
					u8 rt_tbl_idx, u32 rule_id,
					u32 meta_mask, u32 meta_val,
					bool is_pure_ack);
void ipa_u60_wdi3_commit_modem_ul_routes(void);

int ipa_u60_wdi3_ul_flow_replace(const struct ipa_u60_ul_flow_spec *spec,
				 bool require_sta_peer);
int ipa_u60_wdi3_ul_flow_destroy(unsigned long cookie);
int ipa_u60_wdi3_ul_flow_stats(unsigned long cookie, u64 *delta_pkts,
			       u64 *delta_bytes, u64 *last_used_jiffies);

int ipa_u60_qmi_install_wan_dl_rules(struct ipa *ipa,
				     const struct ipa_u60_dl_qmi_rule *rules,
				     u32 num_rules);
int ipa_u60_qmi_notify_wan_ul_fltr_installed(struct ipa *ipa,
					     u32 source_pipe_idx,
					     u32 embedded_pipe_idx,
					     u32 mux_id,
					     const u32 *rule_ids,
					     u32 num_rule_ids);
int ipa_u60_wdi3_net_setup_tc(struct net_device *dev, enum tc_setup_type type,
			      void *type_data);
#else
static inline int ipa_u60_wdi3_smmu_map(struct device *wlan_dev,
					dma_addr_t iova, size_t size)
{
	return 0;
}
static inline void ipa_u60_wdi3_smmu_unmap(struct device *wlan_dev,
					   dma_addr_t iova, size_t size)
{
}
static inline bool ipa_u60_wdi3_smmu_ready(void) { return false; }
static inline int ipa_u60_wdi3_register_wlan(const struct ipa_u60_wdi3_wlan_params *p)
{
	return -ENODEV;
}
static inline void ipa_u60_wdi3_unregister_wlan(void *priv) {}
static inline void ipa_u60_wdi3_register_vdev(struct net_device *ndev,
					      u8 vdev_id, const u8 *mac) {}
static inline void ipa_u60_wdi3_register_sta_vdev(struct net_device *ndev,
						  u8 vdev_id, const u8 *mac) {}
static inline void ipa_u60_wdi3_unregister_vdev(u8 vdev_id) {}
static inline void ipa_u60_wdi3_sync_peer(u8 vdev_id, u16 peer_id, u16 ast_hash,
					  const u8 *sta_mac, bool add) {}
static inline void ipa_u60_wdi3_sync_sta_peer(u8 vdev_id, u16 peer_id, u16 ast_hash,
					      const u8 *bssid, bool add) {}
static inline unsigned long ipa_u60_wdi3_get_peer_last_active(const u8 *sta_mac)
{
	return 0;
}
static inline bool ipa_u60_wdi3_pipes_active(void) { return false; }
static inline bool ipa_u60_wdi3_ep1_owned(void) { return false; }
static inline void ipa_u60_wdi3_reset_modem_ul_routes(void) {}
static inline void ipa_u60_wdi3_record_modem_ul_route(u8 mux_id, bool is_ipv6,
						      u8 qmi_action, u8 rt_tbl_idx,
						      u32 rule_id, u32 meta_mask,
						      u32 meta_val,
						      bool is_pure_ack) {}
static inline void ipa_u60_wdi3_commit_modem_ul_routes(void) {}
static inline int ipa_u60_wdi3_ul_flow_replace(const struct ipa_u60_ul_flow_spec *spec,
					       bool require_sta_peer)
{
	return -EOPNOTSUPP;
}
static inline int ipa_u60_wdi3_ul_flow_destroy(unsigned long cookie)
{
	return -EOPNOTSUPP;
}
static inline int ipa_u60_wdi3_ul_flow_stats(unsigned long cookie, u64 *delta_pkts,
					     u64 *delta_bytes, u64 *last_used_jiffies)
{
	return -ENOENT;
}
static inline int ipa_u60_qmi_install_wan_dl_rules(struct ipa *ipa,
						   const struct ipa_u60_dl_qmi_rule *rules,
						   u32 num_rules)
{
	return -EOPNOTSUPP;
}
static inline int ipa_u60_qmi_notify_wan_ul_fltr_installed(struct ipa *ipa,
							   u32 source_pipe_idx,
							   u32 embedded_pipe_idx,
							   u32 mux_id,
							   const u32 *rule_ids,
							   u32 num_rule_ids)
{
	return -EOPNOTSUPP;
}
static inline int ipa_u60_wdi3_net_setup_tc(struct net_device *dev,
					    enum tc_setup_type type,
					    void *type_data)
{
	return -EOPNOTSUPP;
}
#endif

#endif /* _LINUX_IPA_WDI3_U60_H_ */
