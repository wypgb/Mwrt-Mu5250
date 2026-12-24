/*
 * state.h - Non-blocking OpenWrt 25.12.7 Native Telemetry & Action Controller for U60 Pro Screen UI
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U60_NATIVE_STATE_H
#define U60_NATIVE_STATE_H

#include <stdint.h>
#include <stddef.h>

#define HIST_LEN        48
#define RECENT_DAYS_CNT 8
#define MAX_NBR_CELLS   32
#define MAX_CLIENTS   12
#define MAX_CARRIERS  6
#define MAX_SMS_ITEMS 16
#define MAX_VM_ITEMS_UI  16
#define MAX_CALL_HIST_UI 20
#define MAX_PLMN_ITEMS   16
#define MAX_CHPROBE_ITEMS 32
#define LATENCY_ITEM_CNT 6

static inline int ms_before(uint32_t now, uint32_t deadline)
{
    return deadline != 0 && (int32_t)(deadline - now) > 0;
}

static inline uint32_t ms_deadline(uint32_t now, uint32_t delta_ms)
{
    uint32_t d = now + delta_ms;
    return d ? d : 1u;
}

typedef struct {
    char rat[12];
    char band[12];
    int  arfcn;
    int  pci;
    int  bw_mhz;
} u60_carrier_t;

typedef struct {
    int    nr;        /* 1 = NR5G, 0 = LTE */
    int    serving;
    int    scope;     /* 0 = serving, 1 = scc, 2 = inter, 3 = intra */
    int    pci;
    long   arfcn;
    int    band;
    int    age_ms;
    double rsrp;
    int    has_rsrp;
    double rsrq;
    int    has_rsrq;
} u60_nbr_t;

typedef struct {
    char hostname[32];
    char ip[20];
    char mac[20];
    char band[24];
    int  wired;
    int  signal_dbm;
    int  tx_mbps;
    int  rx_mbps;
    int  rate_mbps;
} u60_client_t;

typedef struct {
    char id[16];
    char sender[32];
    char time[24];
    char code[12];
    char text[2048];
} u60_sms_t;

typedef struct {
    char id[48];
    char number[40];
    char time[24];
    int  duration_sec;
    int  read;
} u60_voicemail_t;

typedef struct {
    char dir[8];
    char number[40];
    char time[24];
    char rat[16];
    int  duration_sec;
    int  missed;
    int  voicemail;
} u60_call_hist_t;

typedef struct {
    char mcc[8];
    char mnc[8];
    char plmn[16];
    char name[48];
    char rat[16];
    int  current;
    int  home;
    int  forbidden;
} u60_plmn_t;

typedef struct {
    int  band;  /* 0=2.4G, 1=5G, 2=6G */
    int  ch;
    int  aps;
    int  busy;  /* CCA % */
    int  score; /* 0..100 overall congestion */
    int  noise; /* dBm */
} u60_chan_item_t;

typedef struct {
    /* Modem & RF */
    int  registered;
    int  roaming;
    int  hst_mode;
    char sim_state[16];
    char sim_session[16];
    char current_sim[16];
    int  has_external_sim;
    int  has_internal_sim;
    char operator_zh[64];
    char operator_short[64];
    char spn[32];
    char plmn_name[64];
    char rat[16];
    char band[32];
    int  bw_mhz;
    int  pci;
    long arfcn;
    char tac[16];
    char cell_id[20];
    int  rsrp, rsrq, rssi;
    double sinr;
    int  bars;
    int  qci;
    int  ambr_dl, ambr_ul;
    int  ambr_syncing;
    char dnn[24];
    char mode_pref[16];
    char net_sel_mode[12];  /* auto | manual */
    char apn_mode[12];      /* auto | manual */
    char cfg_apn[64];
    char cfg_pdp[12];       /* IPV4V6 | IP | IPV6 | Ethernet */
    char imei[20];
    char iccid[24];
    char imsi[20];
    char mcc[8];
    char mnc[8];
    char lte_bands[128];
    char nr_sa_bands[128];
    int  nr_locked, nr_lock_pci;
    long nr_lock_arfcn;
    int  lte_locked, lte_lock_pci;
    long lte_lock_arfcn;
    u60_carrier_t carriers[MAX_CARRIERS];
    int  carrier_n;

    /* WAN & Traffic */
    int  state_ready;
    int  data_enabled;
    uint32_t data_pend_until;
    int      data_pend_val;
    uint32_t data_cmd_ms;
    int  airplane_mode;
    uint32_t air_pend_until;
    int      air_pend_val;
    uint32_t air_cmd_ms;
    int  wan_up;
    char wan_ipv4[24];
    char wan_ipv6[48];
    long rx_bps, tx_bps;
    uint64_t rx_bytes, tx_bytes;
    uint64_t today_bytes;
    uint64_t month_bytes;
    uint64_t week_bytes[7]; /* 0=Mon .. 6=Sun */
    uint64_t recent_day_bytes[RECENT_DAYS_CNT];      /* 0=7d ago .. 6=昨天, 7=今天 */
    char     recent_day_labels[RECENT_DAYS_CNT][12]; /* "MM/DD", ..., "昨天", "今天" */
    int      today_wday;    /* 0=Mon .. 6=Sun */
    int      quota_gb;      /* 0 = unlimited */
    int      reset_day;     /* 1..31 */
    int      warn_pct;      /* default 80 */

    /* Battery & Thermal */
    int  bat_pct;
    int  charging;
    int  plugged;
    int  otg_out;
    int  rev_chg_mode;      /* 0=off, 1=otg+net, 2=18W fast powerbank */
    uint32_t rev_chg_pend_until;
    int      rev_chg_pend_val;
    uint32_t rev_chg_cmd_ms;
    char power_mode[16];    /* charging | direct | otg | battery */
    char bat_status[16];
    int  voltage_mv;
    int  current_ma;
    int  usb_voltage_mv;
    int  usb_current_ma;
    double usb_power_w;
    double bat_power_w;
    double otg_power_w;
    double power_w;
    int  bat_cap_mah;
    int  bat_health_pct;
    int  bat_cycles;
    int  chg_policy;        /* 0=100% full, 1=80% care, 2=40-60% bypass */
    uint32_t chg_pol_pend_until;
    int      chg_pol_pend_val;
    uint32_t chg_pol_cmd_ms;
    int  chg_suspend;
    int  temp_cpu, temp_mdm, temp_bat;

    /* Wi-Fi 7, NFC & Repeater */
    char wifi_country[8];
    int  hw_6g_unlocked;
    int  wifi_idle_sleeping;
    int  nfc_enabled;
    uint32_t nfc_pend_until;
    int      nfc_pend_val;
    uint32_t nfc_cmd_ms;
    int  rep_enabled;
    int  rep_state;      /* 0=disabled, 1=enabled & connected, 2=enabled & abnormal */
    int  rep_connected;
    int  rep_internet_ready;
    int  rep_subnet_conflict;
    int  rep_has_sig;
    int  rep_sig_dbm;
    int  rep_rx_mbps;
    int  rep_tx_mbps;
    int  rep_channel;
    char rep_band[8];
    char rep_ipv4[24];
    char rep_wpa_state[24];
    char rep_ssid[36];
    char rep_ap_band[8];
    int  wf_en[3];       /* 0=2.4G, 1=5G, 2=6G */
    int  wf_up[3];
    int  wf_ch[3];
    int  wf_bw[3];
    int  wf_txp[3];
    char wf_ssid[3][36];
    char wf_key[3][36];
    char wf_enc[3][16];
    char primary_ssid[36];
    char primary_key[36];
    char qr_payload[160];
    u60_client_t clients[MAX_CLIENTS];
    int  client_n;

    /* Async Pending Convergence Locks (anti-bounce + spinner state) */
    uint32_t wf_pend_until[3];
    int      wf_pend_val[3];
    uint32_t wf_cmd_ms;
    uint32_t wf_cfg_pend_until;
    uint32_t wf_cfg_cmd_ms;
    int      wf_pend_txp;
    int      wf_pend_ch[3];
    char     wf_pend_cc[8];

    /* Wi-Fi Channel Spectrum Probe */
    int             chprobe_scanning;
    uint32_t        chprobe_pend_until;
    int             chprobe_best[3];
    int             chprobe_bss[3];
    u60_chan_item_t chprobe_items[MAX_CHPROBE_ITEMS];
    int             chprobe_n;
    uint32_t mdm_pend_until;
    uint32_t mdm_cmd_ms;
    char     mdm_pend_mode[16];
    uint32_t band_pend_until;
    uint32_t plmn_reg_pend_until;
    uint32_t plmn_reg_cmd_ms;
    char     plmn_pend_mode[12];
    uint32_t apn_pend_until;
    uint32_t apn_cmd_ms;
    char     apn_pend_mode[12];
    char     apn_pend_val[64];
    char     apn_pend_pdp[12];
    int      plmn_scanning;
    uint32_t plmn_scan_pend_until;
    u60_plmn_t plmns[MAX_PLMN_ITEMS];
    int      plmn_n;
    uint32_t cell_lock_pend_until;
    uint32_t sim_pend_until;
    uint32_t sim_cmd_ms;
    char     sim_pend_slot[16];
    uint32_t reconn_pend_until;
    uint32_t ambr_pend_until;

    /* System */
    long uptime_sec;
    int  cpu_pct;
    int  mem_total_mb;
    int  mem_avail_mb;
    char kernel[32];

    /* Rolling 48-sample histories */
    int  rx_hist[HIST_LEN];   /* Kbps */
    int  tx_hist[HIST_LEN];   /* Kbps */
    int  cpu_hist[HIST_LEN];  /* 0..100 */
    int  temp_hist[HIST_LEN]; /* C */

    /* Real-time Neighbor Cells */
    int       nbr_streaming;
    int       nbr_sweeping;
    uint32_t  nbr_sweep_pend_until;
    char      nbr_sweep_step[96];
    long      nbr_frames;
    int       nbr_inter_n;
    int       nbr_intra_band_n;
    int       nbr_scc_n;
    int       nbr_intra_n;
    u60_nbr_t nbrs[MAX_NBR_CELLS];
    int       nbr_n;

    /* SMS Inbox & Bark Push */
    int       sms_total;
    char      sms_latest_sender[32];
    char      sms_latest_text[1024];
    char      sms_latest_time[24];
    uint32_t  sms_pend_until;
    u60_sms_t sms[MAX_SMS_ITEMS];
    int       sms_n;
    int       bark_enabled;
    int       bark_configured;
    int       bark_auto_read_sms;
    int       bark_auto_read_mc;
    char      bark_channels[32];
    char      bark_group[32];
    char      bark_last_time[24];
    int       bark_last_ok;
    char      bark_last_sender[32];
    uint32_t  bark_test_pend_until;
    uint32_t  bark_opt_pend_until;

    /* 5G VoNR / VoLTE Voice Call & SIP State */
    int       voice_enabled;
    int       voice_ims;
    int       voice_sip_reg;
    char      voice_state[16];
    char      voice_dir[8];
    char      voice_number[40];
    char      voice_rat[16];
    char      voice_own_num[32];
    int       voice_duration;
    int       voice_muted;
    int       voice_vm_active;
    int       voice_vm_unread;
    int       voice_ws_clients;
    uint32_t  voice_pend_until;
    int       voice_pend_val;
    int       voice_hist_ready;
    u60_voicemail_t vms[MAX_VM_ITEMS_UI];
    int       vm_n;
    u60_call_hist_t call_hist[MAX_CALL_HIST_UI];
    int       call_hist_n;

    /* IP Check (Progressive Per-Slot Dual-Stack WAN) */
    int       ipchk_loading;
    uint32_t  ipchk_pend_until;
    int       dv4_done;
    int       dv6_done;
    char      direct_v4[24];
    char      direct_v4_loc[96];
    char      direct_v6[48];
    char      direct_v6_loc[96];

    /* App & Game Network Latency Probe (小红书 / B站 / 王者荣耀 / 和平精英 / 淘宝 / Apple) */
    int       lat_loading;
    uint32_t  lat_pend_until;
    int       lat_done[LATENCY_ITEM_CNT];
    int       lat_ms[LATENCY_ITEM_CNT];

    /* Native Better-Speedtest Integration (Multi-Source DL / UL / Ping / Jitter) */
    int       st_running;
    int       st_phase;        /* 0=idle, 1=locating, 2=download, 3=upload, 4=done, 5=error */
    uint32_t  st_start_ms;
    double    st_cur_mbps;
    double    st_peak_mbps;
    double    st_dl_mbps;
    double    st_dl_peak;
    double    st_ul_mbps;
    double    st_ul_peak;
    double    st_ping_ms;
    double    st_jitter_ms;
    int       st_ul_na;
    int       st_hist[32];
    char      st_node[64];
    char      st_meta[96];
    int       st_src;          /* 0=cnspeed, 1=auto, 2=ookla, 3=cdn */
    int       st_mode;         /* 0=both, 1=down, 2=up */
    int       st_dur;          /* 5, 10, 15, 30 */
    int       st_src_pend_val;
    int       st_mode_pend_val;
    int       st_dur_pend_val;
    uint32_t  st_cfg_cmd_ms;
    uint32_t  st_cfg_pend_until;
    uint32_t  traf_pend_until;
    int       traf_reset_pend;

    /* Persistent User Screen Preferences */
    int  theme_idx;
    int  brightness;    /* 5..100 */
    int  timeout_sec;   /* 0=never, 15, 30, 60, 120 */
    int  cover_enabled;
    int  lock_enabled;
    char pin_code[8];
    int  dt2w;
    int  unit_mb_s;     /* 0=Mbps, 1=MB/s */
    int  show_bat_pct;  /* 1=show % in status bar */
} u60_state_t;

void state_init(u60_state_t *s);
void state_save_prefs(const u60_state_t *s);
void state_load_demo(u60_state_t *s);
void state_wifi_band_qr(const u60_state_t *s, int band_idx, char *out, size_t cap);

/* Fast periodic poll (called from main loop, time-gated internally) */
int  state_poll(u60_state_t *s, uint32_t now_ms);
int  state_force_poll(u60_state_t *s, uint32_t now_ms);
int  state_has_pending(const u60_state_t *s, uint32_t now_ms);
int  state_wake_idle_wifi(u60_state_t *s, uint32_t now_ms);

/* Manage real-time QSH neighbor stream lifecycle */
void state_nbr_tick(u60_state_t *s, int on_nbr_page, int screen_on, uint32_t now_ms);

/* Refresh SMS detail cache asynchronously when entering subpages */
void state_request_sms_refresh(void);
void state_act_ip_check(u60_state_t *s, uint32_t now_ms);
void state_act_latency_check(u60_state_t *s, uint32_t now_ms);
void state_act_nfc_toggle(u60_state_t *s, int enable, uint32_t now_ms);
void state_act_traffic_cfg(u60_state_t *s, int quota_gb, int reset_day, int warn_pct, int reset_used, uint32_t now_ms);
int  state_act_speedtest_select(u60_state_t *s, int idx, uint32_t now_ms);
int  state_act_speedtest_mode(u60_state_t *s, int mode_idx, uint32_t now_ms);
int  state_act_speedtest_dur_cycle(u60_state_t *s, uint32_t now_ms);
void state_act_bark_test(u60_state_t *s, uint32_t now_ms);
void state_act_bark_set_opt(u60_state_t *s, int opt_mc, int enable, uint32_t now_ms);

/* Non-blocking async actions */
int  state_act_wifi_toggle(u60_state_t *s, int band_idx, int enable, uint32_t now_ms);
void state_act_wifi_master(u60_state_t *s, int enable, uint32_t now_ms);
void state_act_wifi_txpower(u60_state_t *s, int dbm, uint32_t now_ms);
void state_act_wifi_country(u60_state_t *s, const char *cc, uint32_t now_ms);
void state_act_wifi_chan_probe(u60_state_t *s, uint32_t now_ms);
void state_act_wifi_set_channel(u60_state_t *s, int band_idx, int ch, uint32_t now_ms);
void state_act_modem_mode(u60_state_t *s, const char *mode, uint32_t now_ms);
void state_act_set_bands(u60_state_t *s, const char *lte_csv, const char *nr_csv, uint32_t now_ms);
void state_act_reset_bands(u60_state_t *s, uint32_t now_ms);
void state_act_reset_locks(u60_state_t *s, uint32_t now_ms);
void state_act_plmn_scan(u60_state_t *s, uint32_t now_ms);
void state_clear_plmn_scan(u60_state_t *s);
void state_act_plmn_select(u60_state_t *s, int manual, const char *mcc, const char *mnc, uint32_t now_ms);
void state_act_apn_set(u60_state_t *s, const char *mode, const char *apn, const char *pdp_type, uint32_t now_ms);
void state_act_lock_cell(u60_state_t *s, int is_nr, int pci, long arfcn, int scs, int band, uint32_t now_ms);
void state_act_unlock_cell(u60_state_t *s, uint32_t now_ms);
void state_act_nbr_sweep(u60_state_t *s, uint32_t now_ms);
void state_act_refresh_ambr(u60_state_t *s, uint32_t now_ms);
void state_act_chg_suspend_toggle(u60_state_t *s);
void state_act_chg_policy_set(u60_state_t *s, int pol, uint32_t now_ms);
int  state_act_rev_chg_set(u60_state_t *s, int mode, uint32_t now_ms);
void state_act_data_toggle(u60_state_t *s, int enable, uint32_t now_ms);
void state_act_airplane_toggle(u60_state_t *s, int enable, uint32_t now_ms);
void state_act_mobile_reconnect(u60_state_t *s, uint32_t now_ms);
void state_act_sim_switch(u60_state_t *s, const char *slot, uint32_t now_ms);
void state_act_speedtest_toggle(u60_state_t *s, uint32_t now_ms);
void state_act_drop_caches(void);
void state_act_voice_toggle(u60_state_t *s, int enable, uint32_t now_ms);
void state_act_voice_answer(u60_state_t *s);
void state_act_voice_divert_vm(u60_state_t *s);
void state_act_voice_hangup(u60_state_t *s);
void state_act_voice_mute(u60_state_t *s);
void state_act_voice_vm_read(u60_state_t *s, const char *id);

#endif /* U60_NATIVE_STATE_H */
