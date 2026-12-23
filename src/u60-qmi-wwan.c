// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-qmi-wwan: Lightweight QRTR QMI Dual-Stack 5G Session Manager for U60 Pro (SDXPINN)
 *
 * Uses upstream libqmi-glib + libqrtr-glib in a single process so QmiEndpointQrtr sockets
 * and WDS Client IDs remain open for the lifetime of the cellular session without requiring
 * ModemManager/D-Bus or proprietary Qualcomm QCMAP/netmgrd/dsi_netctrl daemons.
 */

#include <arpa/inet.h>
#include <glib-unix.h>
#include <glib.h>
#include <libqmi-glib.h>
#include <libqrtr-glib.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    GMainLoop *loop;
    QrtrBus *bus;
    QrtrNode *node;
    QmiDevice *dev;

    QmiClientDpm *dpm;
    QmiClientWda *wda;

    QmiClientWds *wds4;
    guint32 pdh4;
    gulong ind4_id;

    QmiClientWds *wds6;
    guint32 pdh6;
    gulong ind6_id;

    /* Configuration */
    guint32 node_id;
    guint32 ep_iface;
    guint8 mux_id;
    guint8 profile_3gpp;
    const gchar *apn;
    const gchar *state_file;
    gboolean cold_init;
    guint32 rx_pipe;
    guint32 tx_pipe;
    guint32 subscription; /* WDS: 0=firmware default, 1=primary, 2=secondary */
    guint32 ip_family; /* 46 = dual-stack (default), 4 = IPv4-only, 6 = IPv6-only, 12 = Ethernet PDU */

    /* Output state */
    gchar ip4_addr[INET_ADDRSTRLEN];
    gchar ip4_mask[INET_ADDRSTRLEN];
    guint32 ip4_prefix;
    gchar ip4_gw[INET_ADDRSTRLEN];
    gchar ip4_dns1[INET_ADDRSTRLEN];
    gchar ip4_dns2[INET_ADDRSTRLEN];
    guint32 ip4_mtu;

    gchar ip6_addr[INET6_ADDRSTRLEN];
    guint8 ip6_prefix;
    gchar ip6_gw[INET6_ADDRSTRLEN];
    gchar ip6_dns1[INET6_ADDRSTRLEN];
    gchar ip6_dns2[INET6_ADDRSTRLEN];
    guint32 ip6_mtu;
    gchar live_apn[96];

    guint dual_pending;
    gboolean dual_preparing_ipv6;
    guint start_pending;
    gboolean allocation_pending;
    gboolean dual_preparing_ipv4;
    gboolean shutting_down;
    int exit_code;
} AppCtx;

static void start_teardown(AppCtx *ctx, int code);
static void stop_sessions(AppCtx *ctx);

static gboolean start_reply_done(AppCtx *ctx)
{
    g_assert(ctx->start_pending > 0);
    ctx->start_pending--;
    if (!ctx->shutting_down) return FALSE;
    if (!ctx->start_pending) stop_sessions(ctx);
    return TRUE;
}

static guint32 netmask_to_prefix(guint32 host_order_mask)
{
    guint32 c = 0;
    for (int bit = 31; bit >= 0; bit--) {
        if (host_order_mask & (1U << bit))
            c++;
        else
            break;
    }
    return c;
}

static void u32_to_ipv4_str(guint32 val, gchar out[INET_ADDRSTRLEN])
{
    struct in_addr in;
    in.s_addr = GUINT32_TO_BE(val);
    memset(out, 0, INET_ADDRSTRLEN);
    inet_ntop(AF_INET, &in, out, INET_ADDRSTRLEN);
}

static void garray_to_ipv6_str(GArray *arr, gchar out[INET6_ADDRSTRLEN])
{
    struct in6_addr in6;
    memset(&in6, 0, sizeof(in6));
    memset(out, 0, INET6_ADDRSTRLEN);
    if (!arr || arr->len < 8)
        return;
    for (guint i = 0; i < 8; i++)
        in6.s6_addr16[i] = GUINT16_TO_BE(g_array_index(arr, guint16, i));
    inet_ntop(AF_INET6, &in6, out, INET6_ADDRSTRLEN);
}

/* Bounded in-process history.  The top-level fields remain for old readers;
 * history is advisory and not a lossless event queue.  We intentionally do
 * not import the old file on daemon restart, so stale events cannot masquerade
 * as new notifications.  The latest old record remains until a new indication
 * overwrites the file. */
typedef struct {
    gint64 mono_us;
    guint family;
    const char *status;
    gboolean reconf;
    gint reason;
    gint verbose_type;
    gint verbose_code;
} WdsNote;

#define WDS_NOTE_HISTORY_MAX 16
static WdsNote g_wds_note_history[WDS_NOTE_HISTORY_MAX];
static guint g_wds_note_history_count;

static const char *wds_status_name(QmiWdsConnectionStatus status)
{
    return status == QMI_WDS_CONNECTION_STATUS_CONNECTED ? "connected" :
           status == QMI_WDS_CONNECTION_STATUS_DISCONNECTED ? "disconnected" :
           status == QMI_WDS_CONNECTION_STATUS_SUSPENDED ? "suspended" :
           status == QMI_WDS_CONNECTION_STATUS_AUTHENTICATING ? "authenticating" : "unknown";
}

static void wds_note_push(WdsNote note)
{
    if (g_wds_note_history_count < WDS_NOTE_HISTORY_MAX) {
        g_wds_note_history[g_wds_note_history_count++] = note;
        return;
    }
    memmove(g_wds_note_history, g_wds_note_history + 1,
            sizeof(g_wds_note_history[0]) * (WDS_NOTE_HISTORY_MAX - 1));
    g_wds_note_history[WDS_NOTE_HISTORY_MAX - 1] = note;
}

static void wds_note_append_json(GString *json, const WdsNote *note)
{
    g_string_append_printf(json,
        "{\"mono_us\":%" G_GINT64_FORMAT ",\"family\":%u,\"status\":\"%s\","
        "\"reconf\":%s,\"reason\":%d,\"verbose_type\":%d,\"verbose_code\":%d}",
        note->mono_us, note->family, note->status,
        note->reconf ? "true" : "false", note->reason,
        note->verbose_type, note->verbose_code);
}

/* Observe only the WDS client that owns the call.  No addresses, handles or
 * APNs are written, and no Connected event is invented. */
static void publish_wds_note(QmiClientWds *client,
                             QmiIndicationWdsPacketServiceStatusOutput *output,
                             AppCtx *ctx, QmiWdsConnectionStatus status,
                             gboolean reconf)
{
    if (!ctx->state_file || strcmp(ctx->state_file, "/tmp/run/u60-5g.env") != 0)
        return;
    QmiWdsCallEndReason reason;
    QmiWdsVerboseCallEndReasonType kind;
    gint16 code;
    gboolean has_reason = qmi_indication_wds_packet_service_status_output_get_call_end_reason(output, &reason, NULL);
    gboolean verbose = qmi_indication_wds_packet_service_status_output_get_verbose_call_end_reason(output, &kind, &code, NULL);
    WdsNote note = {
        .mono_us = g_get_monotonic_time(), .family = client == ctx->wds6 ? 6 : 4,
        .status = wds_status_name(status), .reconf = reconf,
        .reason = has_reason ? (gint)reason : -1,
        .verbose_type = verbose ? (gint)kind : -1, .verbose_code = verbose ? (gint)code : -1
    };
    wds_note_push(note);
    GString *json = g_string_new(NULL);
    g_string_append_printf(json,
        "{\"mono_us\":%" G_GINT64_FORMAT ",\"family\":%u,\"status\":\"%s\","
        "\"reconf\":%s,\"reason\":%d,\"verbose_type\":%d,\"verbose_code\":%d,\"history\":[",
        note.mono_us, note.family, note.status,
        note.reconf ? "true" : "false", note.reason,
        note.verbose_type, note.verbose_code);
    for (guint i = 0; i < g_wds_note_history_count; ++i) {
        if (i) g_string_append_c(json, ',');
        wds_note_append_json(json, &g_wds_note_history[i]);
    }
    g_string_append(json, "]}\n");
    (void)g_file_set_contents("/tmp/run/u60-wds-indication.json", json->str, -1, NULL);
    g_string_free(json, TRUE);
}

static void on_packet_service_status(QmiClientWds *client,
                                     QmiIndicationWdsPacketServiceStatusOutput *output,
                                     AppCtx *ctx)
{
    QmiWdsConnectionStatus status;
    gboolean reconf = FALSE;
    if (ctx->shutting_down)
        return;
    if (qmi_indication_wds_packet_service_status_output_get_connection_status(
            output, &status, &reconf, NULL)) {
        guint fam = (client == ctx->wds6) ? 6 : 4;
        publish_wds_note(client, output, ctx, status, reconf);
        if (status == QMI_WDS_CONNECTION_STATUS_DISCONNECTED || reconf) {
            g_printerr("u60-qmi-wwan: modem reported session %s (family=%u), exiting for refresh\n",
                       reconf ? "reconfiguration" : "disconnected", fam);
            start_teardown(ctx, 2);
        }
    }
}

static void write_state_and_hold(AppCtx *ctx)
{
    const gchar *pdu_type = (ctx->ip_family == 12) ? "Ethernet"
                          : ((ctx->ip_family == 4) ? "IP"
                          : ((ctx->ip_family == 6) ? "IPV6" : "IPV4V6"));
    const gchar *wan_iface = (ctx->ip_family == 12) ? "rmnet_eth0" : "rmnet_data0";
    GString *s = g_string_new("");
    g_string_append_printf(s, "PDU_TYPE=%s\n", pdu_type);
    g_string_append_printf(s, "WAN_IFACE=%s\n", wan_iface);
    g_string_append_printf(s, "WDS_SUBSCRIPTION=%u\n", ctx->subscription);
    g_string_append_printf(s, "MUX_ID=%u\n", ctx->mux_id);
    g_string_append_printf(s, "EP_IFACE=%u\n", ctx->ep_iface);
    g_string_append_printf(s, "PDH4=%u\n", ctx->pdh4);
    g_string_append_printf(s, "IPV4_ADDR=%s\n", ctx->ip4_addr);
    g_string_append_printf(s, "IPV4_MASK=%s\n", ctx->ip4_mask);
    g_string_append_printf(s, "IPV4_PREFIX=%u\n", ctx->ip4_prefix);
    g_string_append_printf(s, "IPV4_GW=%s\n", ctx->ip4_gw);
    g_string_append_printf(s, "IPV4_DNS1=%s\n", ctx->ip4_dns1);
    g_string_append_printf(s, "IPV4_DNS2=%s\n", ctx->ip4_dns2);
    g_string_append_printf(s, "IPV4_MTU=%u\n", ctx->ip4_mtu ? ctx->ip4_mtu : 1500);
    g_string_append_printf(s, "PDH6=%u\n", ctx->pdh6);
    g_string_append_printf(s, "IPV6_ADDR=%s\n", ctx->ip6_addr);
    g_string_append_printf(s, "IPV6_PREFIX=%u\n", ctx->ip6_prefix);
    g_string_append_printf(s, "IPV6_GW=%s\n", ctx->ip6_gw);
    g_string_append_printf(s, "IPV6_DNS1=%s\n", ctx->ip6_dns1);
    g_string_append_printf(s, "IPV6_DNS2=%s\n", ctx->ip6_dns2);
    g_string_append_printf(s, "IPV6_MTU=%u\n", ctx->ip6_mtu ? ctx->ip6_mtu : 1500);
    g_string_append_printf(s, "APN=%s\n", ctx->live_apn);
    g_string_append(s, "READY=1\n");

    if (ctx->state_file) {
        gchar *tmp = g_strdup_printf("%s.tmp", ctx->state_file);
        GError *err = NULL;
        if (!g_file_set_contents(tmp, s->str, (gssize)s->len, &err)) {
            g_printerr("u60-qmi-wwan: failed writing state file %s: %s\n", tmp, err->message);
            g_error_free(err);
            g_free(tmp);
            g_string_free(s, TRUE);
            start_teardown(ctx, 1);
            return;
        }
        rename(tmp, ctx->state_file);
        g_free(tmp);
    }

    fwrite(s->str, 1, s->len, stdout);
    fflush(stdout);
    g_string_free(s, TRUE);

    if (ctx->wds4 && ctx->pdh4) {
        ctx->ind4_id = g_signal_connect(ctx->wds4, "packet-service-status",
                                        G_CALLBACK(on_packet_service_status), ctx);
    }
    if (ctx->wds6 && ctx->pdh6) {
        ctx->ind6_id = g_signal_connect(ctx->wds6, "packet-service-status",
                                        G_CALLBACK(on_packet_service_status), ctx);
    }
}

/* ---- IPv6 WDS flow ---- */

static void submit_ipv4(QmiClientWds *, AppCtx *);
static void on_wds6_allocated(QmiDevice *, GAsyncResult *, AppCtx *);

static void allocate_wds6(AppCtx *ctx)
{
    ctx->allocation_pending = TRUE;
    qmi_device_allocate_client(ctx->dev, QMI_SERVICE_WDS, QMI_CID_NONE, 10, NULL,
                               (GAsyncReadyCallback)on_wds6_allocated, ctx);
}

static void ipv4_setup_failed(AppCtx *ctx)
{
    if (ctx->shutting_down) return;
    if (ctx->ip_family != 46) {
        start_teardown(ctx, 1);
        return;
    }
    ctx->dual_preparing_ipv4 = FALSE;
    g_printerr("u60-qmi-wwan: IPv4 setup failed; continuing with IPv6\n");
    allocate_wds6(ctx);
}

static void finalize_or_fail(AppCtx *ctx)
{
    if (ctx->shutting_down) return;
    if (ctx->dual_preparing_ipv6) {
        /* IPv4 is ready to dial even if IPv6 client setup failed. */
        ctx->dual_preparing_ipv6 = FALSE;
        submit_ipv4(ctx->wds4, ctx);
        return;
    }
    if (ctx->dual_pending && --ctx->dual_pending) return;
    if (ctx->ip_family == 12) {
        if (ctx->pdh4 == 0) {
            g_printerr("u60-qmi-wwan: Ethernet PDU session not established; exiting\n");
            start_teardown(ctx, 1);
            return;
        }
        write_state_and_hold(ctx);
        return;
    }
    if (ctx->ip4_addr[0] == '\0' && ctx->ip6_addr[0] == '\0') {
        g_printerr("u60-qmi-wwan: neither IPv4 nor IPv6 PDU session established; exiting\n");
        start_teardown(ctx, 1);
        return;
    }
    write_state_and_hold(ctx);
}

static void on_v6_settings_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsGetCurrentSettingsOutput *out =
        qmi_client_wds_get_current_settings_finish(client, res, &err);
    if (!out || !qmi_message_wds_get_current_settings_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: IPv6 get_current_settings failed: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_get_current_settings_output_unref(out);
        finalize_or_fail(ctx);
        return;
    }

    GArray *arr = NULL;
    guint8 pfx = 64;
    if (qmi_message_wds_get_current_settings_output_get_ipv6_address(out, &arr, &pfx, NULL)) {
        garray_to_ipv6_str(arr, ctx->ip6_addr);
        ctx->ip6_prefix = pfx;
    }
    if (qmi_message_wds_get_current_settings_output_get_ipv6_gateway_address(out, &arr, &pfx, NULL))
        garray_to_ipv6_str(arr, ctx->ip6_gw);
    if (qmi_message_wds_get_current_settings_output_get_ipv6_primary_dns_address(out, &arr, NULL))
        garray_to_ipv6_str(arr, ctx->ip6_dns1);
    if (qmi_message_wds_get_current_settings_output_get_ipv6_secondary_dns_address(out, &arr, NULL))
        garray_to_ipv6_str(arr, ctx->ip6_dns2);
    qmi_message_wds_get_current_settings_output_get_mtu(out, &ctx->ip6_mtu, NULL);
    if (!ctx->live_apn[0]) {
        const gchar *apn_str = NULL;
        if (qmi_message_wds_get_current_settings_output_get_apn_name(out, &apn_str, NULL) && apn_str && apn_str[0])
            g_strlcpy(ctx->live_apn, apn_str, sizeof(ctx->live_apn));
    }

    qmi_message_wds_get_current_settings_output_unref(out);
    finalize_or_fail(ctx);
}

static void on_v6_start_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsStartNetworkOutput *out =
        qmi_client_wds_start_network_finish(client, res, &err);
    if (!out || !qmi_message_wds_start_network_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: IPv6 start_network failed: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_start_network_output_unref(out);
        /* Continue with IPv4-only if IPv4 succeeded, otherwise fail */
        if (start_reply_done(ctx)) return;
        finalize_or_fail(ctx);
        return;
    }

    qmi_message_wds_start_network_output_get_packet_data_handle(out, &ctx->pdh6, NULL);
    qmi_message_wds_start_network_output_unref(out);
    if (start_reply_done(ctx)) return;

    QmiMessageWdsGetCurrentSettingsInput *in = qmi_message_wds_get_current_settings_input_new();
    qmi_message_wds_get_current_settings_input_set_requested_settings(
        in,
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_APN_NAME |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_IP_FAMILY |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_IP_ADDRESS |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_GATEWAY_INFO |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_DNS_ADDRESS |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_MTU,
        NULL);
    qmi_client_wds_get_current_settings(client, in, 15, NULL,
                                        (GAsyncReadyCallback)on_v6_settings_ready, ctx);
    qmi_message_wds_get_current_settings_input_unref(in);
}

/* Manual data APNs use call-local credentials on the bound WDS CID. */
static void configure_auth(QmiMessageWdsStartNetworkInput *in)
{
    const gchar *auth = g_getenv("U60_CALL_AUTH");
    if (!auth) return;
    QmiWdsAuthentication pref = QMI_WDS_AUTHENTICATION_NONE;
    if (!strcmp(auth, "PAP") || !strcmp(auth, "BOTH")) pref |= QMI_WDS_AUTHENTICATION_PAP;
    if (!strcmp(auth, "CHAP") || !strcmp(auth, "BOTH")) pref |= QMI_WDS_AUTHENTICATION_CHAP;
    qmi_message_wds_start_network_input_set_authentication_preference(in, pref, NULL);
    const gchar *user = g_getenv("U60_CALL_USER"), *pass = g_getenv("U60_CALL_PASS");
    if (user && *user) qmi_message_wds_start_network_input_set_username(in, user, NULL);
    if (pass && *pass) qmi_message_wds_start_network_input_set_password(in, pass, NULL);
}

static void on_v6_ip_family_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsSetIpFamilyOutput *out =
        qmi_client_wds_set_ip_family_finish(client, res, &err);
    if (!out || !qmi_message_wds_set_ip_family_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: IPv6 set_ip_family failed: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_set_ip_family_output_unref(out);
        finalize_or_fail(ctx);
        return;
    }
    qmi_message_wds_set_ip_family_output_unref(out);
    if (ctx->shutting_down) return;

    QmiMessageWdsStartNetworkInput *in = qmi_message_wds_start_network_input_new();
    configure_auth(in);
    if (ctx->profile_3gpp > 0)
        qmi_message_wds_start_network_input_set_profile_index_3gpp(in, ctx->profile_3gpp, NULL);
    if (ctx->apn && ctx->apn[0])
        qmi_message_wds_start_network_input_set_apn(in, ctx->apn, NULL);
    qmi_message_wds_start_network_input_set_ip_family_preference(in, QMI_WDS_IP_FAMILY_IPV6, NULL);

    if (ctx->dual_preparing_ipv6) {
        /* Both clients are bound; do not wait for IPv4 completion. */
        ctx->dual_preparing_ipv6 = FALSE;
        ctx->dual_pending = 2;
        g_printerr("u60-qmi-wwan: submitting IPv4 and IPv6 Start Network together\n");
        submit_ipv4(ctx->wds4, ctx);
    }
    ctx->start_pending++;
    qmi_client_wds_start_network(client, in, 45, NULL,
                                 (GAsyncReadyCallback)on_v6_start_ready, ctx);
    qmi_message_wds_start_network_input_unref(in);
}

static void on_v6_bind_mux_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsBindMuxDataPortOutput *out =
        qmi_client_wds_bind_mux_data_port_finish(client, res, &err);
    if (!out || !qmi_message_wds_bind_mux_data_port_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: IPv6 bind_mux_data_port failed: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_bind_mux_data_port_output_unref(out);
        finalize_or_fail(ctx);
        return;
    }
    qmi_message_wds_bind_mux_data_port_output_unref(out);
    if (ctx->shutting_down) return;

    QmiMessageWdsSetIpFamilyInput *in = qmi_message_wds_set_ip_family_input_new();
    qmi_message_wds_set_ip_family_input_set_preference(in, QMI_WDS_IP_FAMILY_IPV6, NULL);
    qmi_client_wds_set_ip_family(client, in, 10, NULL,
                                 (GAsyncReadyCallback)on_v6_ip_family_ready, ctx);
    qmi_message_wds_set_ip_family_input_unref(in);
}

static void on_v4_bind_mux_ready(QmiClientWds *, GAsyncResult *, AppCtx *);

static void bind_mux(AppCtx *ctx, QmiClientWds *client)
{
    QmiMessageWdsBindMuxDataPortInput *in = qmi_message_wds_bind_mux_data_port_input_new();
    qmi_message_wds_bind_mux_data_port_input_set_endpoint_info(
        in, QMI_DATA_ENDPOINT_TYPE_EMBEDDED, ctx->ep_iface, NULL);
    qmi_message_wds_bind_mux_data_port_input_set_mux_id(in, ctx->mux_id, NULL);
    qmi_message_wds_bind_mux_data_port_input_set_client_type(
        in, QMI_WDS_CLIENT_TYPE_TETHERED, NULL);

    qmi_client_wds_bind_mux_data_port(client, in, 10, NULL,
                                      (GAsyncReadyCallback)(client == ctx->wds6 ? on_v6_bind_mux_ready : on_v4_bind_mux_ready), ctx);
    qmi_message_wds_bind_mux_data_port_input_unref(in);
}

static void on_subscription_ready(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessage *reply = qmi_device_command_full_finish(dev, res, &err);
    guint16 len = 0;
    const guint8 *r = reply ? qmi_message_get_raw_tlv(reply, 2, &len) : NULL;
    gboolean ok = r && len == 4 && r[0] == 0 && r[1] == 0;
    gboolean readback = reply && qmi_message_get_message_id(reply) == 0x00b0;
    if (!ok)
        g_printerr("u60-qmi-wwan: WDS subscription %u request failed (%s, QMI error %d)\n",
                   ctx->subscription, err ? err->message : "reply", r && len == 4 ? r[2] | (r[3] << 8) : -1);
    if (ok && readback) {
        const guint8 *value = qmi_message_get_raw_tlv(reply, 0x10, &len);
        guint32 expected = GUINT32_TO_LE(ctx->subscription);
        ok = value && len == sizeof(expected) && !memcmp(value, &expected, sizeof(expected));
        if (!ok) g_printerr("u60-qmi-wwan: WDS subscription readback missing or mismatched\n");
    }
    g_clear_error(&err);
    if (reply) qmi_message_unref(reply);
    if (ctx->shutting_down) return;
    if (!ok) {
        if (ctx->dual_preparing_ipv6) finalize_or_fail(ctx);
        else if (ctx->dual_preparing_ipv4) ipv4_setup_failed(ctx);
        else start_teardown(ctx, 1);
        return;
    }
    /* Subscription setup is serial: WDS6 is allocated after WDS4 is bound. */
    QmiClientWds *wds = ctx->wds6 ? ctx->wds6 : ctx->wds4;
    if (readback) {
        g_printerr("u60-qmi-wwan: IPv%d WDS CID %u verified subscription %u\n",
                   ctx->wds6 ? 6 : 4, qmi_client_get_cid(QMI_CLIENT(wds)), ctx->subscription);
        bind_mux(ctx, wds);
        return;
    }
    QmiClient *client = QMI_CLIENT(wds);
    QmiMessage *get = qmi_message_new(QMI_SERVICE_WDS, qmi_client_get_cid(client),
                                      qmi_client_get_next_transaction_id(client), 0x00b0);
    qmi_device_command_full(dev, get, NULL, 10, NULL,
                            (GAsyncReadyCallback)on_subscription_ready, ctx);
    qmi_message_unref(get);
}

static void bind_subscription(AppCtx *ctx, QmiClientWds *wds)
{
    /* Stock with both GW sessions uses the existing firmware default. */
    if (!ctx->subscription) { bind_mux(ctx, wds); return; }
    QmiClient *client = QMI_CLIENT(wds);
    guint32 sub_le = GUINT32_TO_LE(ctx->subscription);
    /* WDS Bind Subscription (0x00af) on the resident CID. */
    QmiMessage *req = qmi_message_new(QMI_SERVICE_WDS, qmi_client_get_cid(client),
                                      qmi_client_get_next_transaction_id(client), 0x00af);
    if (qmi_message_add_raw_tlv(req, 0x01, (const guint8 *)&sub_le, sizeof(sub_le), NULL))
        qmi_device_command_full(ctx->dev, req, NULL, 10, NULL,
                                (GAsyncReadyCallback)on_subscription_ready, ctx);
    else if (ctx->dual_preparing_ipv6)
        finalize_or_fail(ctx);
    else if (ctx->dual_preparing_ipv4)
        ipv4_setup_failed(ctx);
    else
        start_teardown(ctx, 1);
    qmi_message_unref(req);
}

static void on_wds6_allocated(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiClient *client = qmi_device_allocate_client_finish(dev, res, &err);
    ctx->allocation_pending = FALSE;
    if (ctx->shutting_down) {
        ctx->wds6 = client ? QMI_CLIENT_WDS(client) : NULL;
        g_clear_error(&err);
        stop_sessions(ctx);
        return;
    }
    if (!client) {
        g_printerr("u60-qmi-wwan: allocate WDS6 client failed: %s\n", err->message);
        g_error_free(err);
        finalize_or_fail(ctx);
        return;
    }
    ctx->wds6 = QMI_CLIENT_WDS(client);
    if (ctx->shutting_down) return;
    bind_subscription(ctx, ctx->wds6);
}

/* ---- IPv4 WDS flow ---- */

static void on_v4_settings_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsGetCurrentSettingsOutput *out =
        qmi_client_wds_get_current_settings_finish(client, res, &err);
    if (!out || !qmi_message_wds_get_current_settings_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: %s get_current_settings failed: %s\n",
                   (ctx->ip_family == 12) ? "Ethernet" : "IPv4",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_get_current_settings_output_unref(out);
        finalize_or_fail(ctx);
        return;
    }

    guint32 val = 0;
    if (qmi_message_wds_get_current_settings_output_get_ipv4_address(out, &val, NULL))
        u32_to_ipv4_str(val, ctx->ip4_addr);
    if (qmi_message_wds_get_current_settings_output_get_ipv4_gateway_subnet_mask(out, &val, NULL)) {
        u32_to_ipv4_str(val, ctx->ip4_mask);
        ctx->ip4_prefix = netmask_to_prefix(val);
    }
    if (qmi_message_wds_get_current_settings_output_get_ipv4_gateway_address(out, &val, NULL))
        u32_to_ipv4_str(val, ctx->ip4_gw);
    if (qmi_message_wds_get_current_settings_output_get_primary_ipv4_dns_address(out, &val, NULL))
        u32_to_ipv4_str(val, ctx->ip4_dns1);
    if (qmi_message_wds_get_current_settings_output_get_secondary_ipv4_dns_address(out, &val, NULL))
        u32_to_ipv4_str(val, ctx->ip4_dns2);
    qmi_message_wds_get_current_settings_output_get_mtu(out, &ctx->ip4_mtu, NULL);
    {
        const gchar *apn_str = NULL;
        if (qmi_message_wds_get_current_settings_output_get_apn_name(out, &apn_str, NULL) && apn_str && apn_str[0])
            g_strlcpy(ctx->live_apn, apn_str, sizeof(ctx->live_apn));
    }

    qmi_message_wds_get_current_settings_output_unref(out);

    finalize_or_fail(ctx);
}

static void on_v4_start_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsStartNetworkOutput *out =
        qmi_client_wds_start_network_finish(client, res, &err);
    if (!out || !qmi_message_wds_start_network_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: %s start_network failed: %s\n",
                   (ctx->ip_family == 12) ? "Ethernet" : "IPv4",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_start_network_output_unref(out);
        if (start_reply_done(ctx)) return;
        finalize_or_fail(ctx);
        return;
    }

    qmi_message_wds_start_network_output_get_packet_data_handle(out, &ctx->pdh4, NULL);
    qmi_message_wds_start_network_output_unref(out);
    if (start_reply_done(ctx)) return;

    QmiMessageWdsGetCurrentSettingsInput *in = qmi_message_wds_get_current_settings_input_new();
    QmiWdsRequestedSettings req_flags =
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_APN_NAME |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_IP_FAMILY |
        QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_MTU;
    if (ctx->ip_family != 12) {
        req_flags |= QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_IP_ADDRESS |
                     QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_GATEWAY_INFO |
                     QMI_WDS_GET_CURRENT_SETTINGS_REQUESTED_SETTINGS_DNS_ADDRESS;
    }
    qmi_message_wds_get_current_settings_input_set_requested_settings(in, req_flags, NULL);
    qmi_client_wds_get_current_settings(client, in, 15, NULL,
                                        (GAsyncReadyCallback)on_v4_settings_ready, ctx);
    qmi_message_wds_get_current_settings_input_unref(in);
}

static void submit_ipv4(QmiClientWds *client, AppCtx *ctx)
{
    QmiMessageWdsStartNetworkInput *in = qmi_message_wds_start_network_input_new();
    configure_auth(in);
    if (ctx->profile_3gpp > 0)
        qmi_message_wds_start_network_input_set_profile_index_3gpp(in, ctx->profile_3gpp, NULL);
    if (ctx->apn && ctx->apn[0])
        qmi_message_wds_start_network_input_set_apn(in, ctx->apn, NULL);
    qmi_message_wds_start_network_input_set_ip_family_preference(in, QMI_WDS_IP_FAMILY_IPV4, NULL);

    ctx->start_pending++;
    qmi_client_wds_start_network(client, in, 45, NULL,
                                 (GAsyncReadyCallback)on_v4_start_ready, ctx);
    qmi_message_wds_start_network_input_unref(in);
}

static void on_v4_ip_family_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsSetIpFamilyOutput *out =
        qmi_client_wds_set_ip_family_finish(client, res, &err);
    if (!out || !qmi_message_wds_set_ip_family_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: IPv4 set_ip_family failed: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_set_ip_family_output_unref(out);
        ipv4_setup_failed(ctx);
        return;
    }
    qmi_message_wds_set_ip_family_output_unref(out);

    if (ctx->shutting_down) return;
    if (ctx->ip_family == 46) {
        ctx->dual_preparing_ipv4 = FALSE;
        ctx->dual_preparing_ipv6 = TRUE;
        allocate_wds6(ctx);
        return;
    }
    submit_ipv4(client, ctx);
}

static void on_eth_ip_family_ready(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessage *reply = qmi_device_command_full_finish(dev, res, &err);
    guint16 len = 0;
    const guint8 *r = reply ? qmi_message_get_raw_tlv(reply, 0x02, &len) : NULL;
    gboolean ok = r && len == 4 && r[0] == 0 && r[1] == 0;
    if (!ok) {
        g_printerr("u60-qmi-wwan: Ethernet set_ip_family (12) failed (%s, QMI error %d)\n",
                   err ? err->message : "reply",
                   (r && len == 4) ? (r[2] | (r[3] << 8)) : -1);
        g_clear_error(&err);
        if (reply) qmi_message_unref(reply);
        start_teardown(ctx, 1);
        return;
    }
    g_clear_error(&err);
    if (reply) qmi_message_unref(reply);

    if (ctx->shutting_down) return;
    QmiMessageWdsStartNetworkInput *in = qmi_message_wds_start_network_input_new();
    configure_auth(in);
    if (ctx->profile_3gpp > 0)
        qmi_message_wds_start_network_input_set_profile_index_3gpp(in, ctx->profile_3gpp, NULL);
    if (ctx->apn && ctx->apn[0])
        qmi_message_wds_start_network_input_set_apn(in, ctx->apn, NULL);

    /* Setting the client preference alone does not populate Start Network. */
    if (!qmi_message_wds_start_network_input_set_ip_family_preference(in, (QmiWdsIpFamily)12, &err) ||
        !qmi_message_wds_start_network_input_set_call_type(in, QMI_WDS_CALL_TYPE_EMBEDDED, &err)) {
        g_printerr("u60-qmi-wwan: could not set Ethernet Start Network parameters: %s\n",
                   err ? err->message : "unknown");
        g_clear_error(&err);
        qmi_message_wds_start_network_input_unref(in);
        start_teardown(ctx, 1);
        return;
    }
    ctx->start_pending++;
    qmi_client_wds_start_network(ctx->wds4, in, 45, NULL,
                                 (GAsyncReadyCallback)on_v4_start_ready, ctx);
    qmi_message_wds_start_network_input_unref(in);
}

static void on_v4_bind_mux_ready(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsBindMuxDataPortOutput *out =
        qmi_client_wds_bind_mux_data_port_finish(client, res, &err);
    if (!out || !qmi_message_wds_bind_mux_data_port_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: %s bind_mux_data_port failed: %s\n",
                   (ctx->ip_family == 12) ? "Ethernet" : "IPv4",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wds_bind_mux_data_port_output_unref(out);
        ipv4_setup_failed(ctx);
        return;
    }
    qmi_message_wds_bind_mux_data_port_output_unref(out);

    if (ctx->shutting_down) return;
    if (ctx->ip_family == 12) {
        /* WDS_SET_CLIENT_IP_FAMILY_PREF (0x004D) TLV 0x01 = 0x0C (WDS_IP_FAMILY_PREF_ETHERNET_V01) */
        QmiClient *base = QMI_CLIENT(client);
        guint8 fam_eth = 0x0c;
        QmiMessage *req = qmi_message_new(QMI_SERVICE_WDS, qmi_client_get_cid(base),
                                          qmi_client_get_next_transaction_id(base), 0x004d);
        if (qmi_message_add_raw_tlv(req, 0x01, &fam_eth, sizeof(fam_eth), NULL))
            qmi_device_command_full(ctx->dev, req, NULL, 10, NULL,
                                    (GAsyncReadyCallback)on_eth_ip_family_ready, ctx);
        else
            start_teardown(ctx, 1);
        qmi_message_unref(req);
        return;
    }

    QmiMessageWdsSetIpFamilyInput *in = qmi_message_wds_set_ip_family_input_new();
    qmi_message_wds_set_ip_family_input_set_preference(in, QMI_WDS_IP_FAMILY_IPV4, NULL);
    qmi_client_wds_set_ip_family(client, in, 10, NULL,
                                 (GAsyncReadyCallback)on_v4_ip_family_ready, ctx);
    qmi_message_wds_set_ip_family_input_unref(in);
}

static void on_wds4_allocated(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiClient *client = qmi_device_allocate_client_finish(dev, res, &err);
    ctx->allocation_pending = FALSE;
    if (ctx->shutting_down) {
        ctx->wds4 = client ? QMI_CLIENT_WDS(client) : NULL;
        g_clear_error(&err);
        stop_sessions(ctx);
        return;
    }
    if (!client) {
        g_printerr("u60-qmi-wwan: allocate WDS4 client failed: %s\n", err->message);
        g_error_free(err);
        ipv4_setup_failed(ctx);
        return;
    }
    ctx->wds4 = QMI_CLIENT_WDS(client);
    if (ctx->shutting_down) return;
    bind_subscription(ctx, ctx->wds4);
}

static void start_wds_dial(AppCtx *ctx)
{
    if (ctx->shutting_down) return;
    if (ctx->ip_family == 6) {
        allocate_wds6(ctx);
        return;
    }
    ctx->dual_preparing_ipv4 = ctx->ip_family == 46;
    ctx->allocation_pending = TRUE;
    qmi_device_allocate_client(ctx->dev, QMI_SERVICE_WDS, QMI_CID_NONE, 10, NULL,
                               (GAsyncReadyCallback)on_wds4_allocated, ctx);
}

/* ---- Optional Cold-Boot DPM + WDA setup ---- */

static void on_wda_format_ready(QmiClientWda *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdaSetDataFormatOutput *out =
        qmi_client_wda_set_data_format_finish(client, res, &err);
    if (!out || !qmi_message_wda_set_data_format_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: WDA set_data_format failed: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
        if (out) qmi_message_wda_set_data_format_output_unref(out);
        start_teardown(ctx, 1);
        return;
    }
    qmi_message_wda_set_data_format_output_unref(out);

    start_wds_dial(ctx);
}

static void on_wda_get_format_ready(QmiClientWda *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdaGetDataFormatOutput *out =
        qmi_client_wda_get_data_format_finish(client, res, &err);
    if (out && qmi_message_wda_get_data_format_output_get_result(out, NULL)) {
        QmiWdaLinkLayerProtocol llp = QMI_WDA_LINK_LAYER_PROTOCOL_UNKNOWN;
        QmiWdaDataAggregationProtocol ulp = QMI_WDA_DATA_AGGREGATION_PROTOCOL_DISABLED;
        QmiWdaDataAggregationProtocol dlp = QMI_WDA_DATA_AGGREGATION_PROTOCOL_DISABLED;
        qmi_message_wda_get_data_format_output_get_link_layer_protocol(out, &llp, NULL);
        qmi_message_wda_get_data_format_output_get_uplink_data_aggregation_protocol(out, &ulp, NULL);
        qmi_message_wda_get_data_format_output_get_downlink_data_aggregation_protocol(out, &dlp, NULL);
        if (llp == QMI_WDA_LINK_LAYER_PROTOCOL_RAW_IP &&
            ulp == QMI_WDA_DATA_AGGREGATION_PROTOCOL_QMAPV5 &&
            dlp == QMI_WDA_DATA_AGGREGATION_PROTOCOL_QMAPV5) {
            /*
             * CRITICAL on SDX75 (sdxpinn):
             * Kernel rmnet_ipa3 (QMI_IPA_INIT_MODEM_DRIVER_REQ_V01) pre-negotiates raw-ip + qmapv5
             * along with TLV 0x1B (flow_control=1), TLV 0x1C (tcp_coal=1, udp_coal=1), and
             * dl_max_size=63 (GSI scatter-gather). Sending WDA_SET_DATA_FORMAT without TLV 0x1B/0x1C
             * wipes hardware coalescing and breaks downlink! Preserve native WDA format and dial WDS.
             */
            qmi_message_wda_get_data_format_output_unref(out);
            start_wds_dial(ctx);
            return;
        }
    }
    if (err) g_error_free(err);
    if (out) qmi_message_wda_get_data_format_output_unref(out);

    QmiMessageWdaSetDataFormatInput *in = qmi_message_wda_set_data_format_input_new();
    qmi_message_wda_set_data_format_input_set_endpoint_info(
        in, QMI_DATA_ENDPOINT_TYPE_EMBEDDED, ctx->ep_iface, NULL);
    qmi_message_wda_set_data_format_input_set_link_layer_protocol(
        in, QMI_WDA_LINK_LAYER_PROTOCOL_RAW_IP, NULL);
    qmi_message_wda_set_data_format_input_set_uplink_data_aggregation_protocol(
        in, QMI_WDA_DATA_AGGREGATION_PROTOCOL_QMAPV5, NULL);
    qmi_message_wda_set_data_format_input_set_downlink_data_aggregation_protocol(
        in, QMI_WDA_DATA_AGGREGATION_PROTOCOL_QMAPV5, NULL);
    qmi_message_wda_set_data_format_input_set_downlink_data_aggregation_max_datagrams(
        in, 30, NULL);
    qmi_message_wda_set_data_format_input_set_downlink_data_aggregation_max_size(
        in, 32000, NULL);

    qmi_client_wda_set_data_format(client, in, 10, NULL,
                                   (GAsyncReadyCallback)on_wda_format_ready, ctx);
    qmi_message_wda_set_data_format_input_unref(in);
}

static void on_wda_eth_format_ready(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessage *reply = qmi_device_command_full_finish(dev, res, &err);
    guint16 len = 0;
    const guint8 *r = reply ? qmi_message_get_raw_tlv(reply, 0x02, &len) : NULL;
    if (!(r && len == 4 && r[0] == 0 && r[1] == 0)) {
        g_printerr("u60-qmi-wwan: WDA ETH set_data_format warning (%s, QMI error %d)\n",
                   err ? err->message : "reply",
                   (r && len == 4) ? (r[2] | (r[3] << 8)) : -1);
    }
    g_clear_error(&err);
    if (reply) qmi_message_unref(reply);
    if (ctx->shutting_down) return;
    start_wds_dial(ctx);
}

static void on_wda_eth_cap_ready(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessage *reply = qmi_device_command_full_finish(dev, res, &err);
    guint16 len = 0;
    const guint8 *r = reply ? qmi_message_get_raw_tlv(reply, 0x02, &len) : NULL;
    if (!(r && len == 4 && r[0] == 0 && r[1] == 0)) {
        g_printerr("u60-qmi-wwan: WDA set_capability ETH warning (%s, QMI error %d)\n",
                   err ? err->message : "reply",
                   (r && len == 4) ? (r[2] | (r[3] << 8)) : -1);
    }
    g_clear_error(&err);
    if (reply) qmi_message_unref(reply);
    if (ctx->shutting_down) return;

    /*
     * WDA_SET_DATA_FORMAT (0x0020) for SDX75 Ethernet PDU endpoint (ep_iface = eth_epid = 6):
     *   TLV 0x10: qos_format = 0
     *   TLV 0x11: link_prot  = 3 (WDA_LINK_LAYER_ETH_PDU_MODE_V01)
     *   TLV 0x12: ul_agg     = 9 (WDA_UL_DATA_AGG_QMAP_V5_V01)
     *   TLV 0x13: dl_agg     = 9 (WDA_DL_DATA_AGG_QMAP_V5_V01)
     *   TLV 0x15: dl_max_dgrams = 30
     *   TLV 0x16: dl_max_size   = 32000
     *   TLV 0x17: ep_id = { EMBEDDED (2), ctx->ep_iface }
     */
    QmiClient *base = QMI_CLIENT(ctx->wda);
    QmiMessage *req = qmi_message_new(QMI_SERVICE_WDA, qmi_client_get_cid(base),
                                      qmi_client_get_next_transaction_id(base), 0x0020);
    guint8 qos = 0;
    guint32 llp = GUINT32_TO_LE(3U);
    guint32 agg = GUINT32_TO_LE(9U);
    guint32 max_dg = GUINT32_TO_LE(30U);
    guint32 max_sz = GUINT32_TO_LE(32000U);
    guint32 ep[2] = { GUINT32_TO_LE((guint32)QMI_DATA_ENDPOINT_TYPE_EMBEDDED), GUINT32_TO_LE(ctx->ep_iface) };
    (void)qmi_message_add_raw_tlv(req, 0x10, &qos, sizeof(qos), NULL);
    (void)qmi_message_add_raw_tlv(req, 0x11, (const guint8 *)&llp, sizeof(llp), NULL);
    (void)qmi_message_add_raw_tlv(req, 0x12, (const guint8 *)&agg, sizeof(agg), NULL);
    (void)qmi_message_add_raw_tlv(req, 0x13, (const guint8 *)&agg, sizeof(agg), NULL);
    (void)qmi_message_add_raw_tlv(req, 0x15, (const guint8 *)&max_dg, sizeof(max_dg), NULL);
    (void)qmi_message_add_raw_tlv(req, 0x16, (const guint8 *)&max_sz, sizeof(max_sz), NULL);
    (void)qmi_message_add_raw_tlv(req, 0x17, (const guint8 *)ep, sizeof(ep), NULL);
    qmi_device_command_full(dev, req, NULL, 10, NULL,
                            (GAsyncReadyCallback)on_wda_eth_format_ready, ctx);
    qmi_message_unref(req);
}

static void on_wda_allocated(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiClient *client = qmi_device_allocate_client_finish(dev, res, &err);
    if (!client) {
        g_printerr("u60-qmi-wwan: allocate WDA client failed: %s\n", err->message);
        g_error_free(err);
        start_teardown(ctx, 1);
        return;
    }
    ctx->wda = QMI_CLIENT_WDA(client);

    if (ctx->ip_family == 12) {
        /*
         * WDA_SET_CAPABILITY (0x0030) matching SDX75 netmgr_wda_set_capability():
         *   TLV 0x01: ep_id = { EMBEDDED (2), ctx->ep_iface (6) }
         *   TLV 0x14: eth_pdu_capability = 1
         */
        guint32 ep[2] = { GUINT32_TO_LE((guint32)QMI_DATA_ENDPOINT_TYPE_EMBEDDED), GUINT32_TO_LE(ctx->ep_iface) };
        guint8 eth_cap = 1;
        QmiMessage *req = qmi_message_new(QMI_SERVICE_WDA, qmi_client_get_cid(client),
                                          qmi_client_get_next_transaction_id(client), 0x0030);
        (void)qmi_message_add_raw_tlv(req, 0x01, (const guint8 *)ep, sizeof(ep), NULL);
        (void)qmi_message_add_raw_tlv(req, 0x14, &eth_cap, sizeof(eth_cap), NULL);
        qmi_device_command_full(dev, req, NULL, 10, NULL,
                                (GAsyncReadyCallback)on_wda_eth_cap_ready, ctx);
        qmi_message_unref(req);
        return;
    }

    QmiMessageWdaGetDataFormatInput *in = qmi_message_wda_get_data_format_input_new();
    qmi_message_wda_get_data_format_input_set_endpoint_info(
        in, QMI_DATA_ENDPOINT_TYPE_EMBEDDED, ctx->ep_iface, NULL);
    qmi_client_wda_get_data_format(ctx->wda, in, 10, NULL,
                                   (GAsyncReadyCallback)on_wda_get_format_ready, ctx);
    qmi_message_wda_get_data_format_input_unref(in);
}

static void on_dpm_open_ready(QmiClientDpm *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageDpmOpenPortOutput *out = qmi_client_dpm_open_port_finish(client, res, &err);
    if (!out || !qmi_message_dpm_open_port_output_get_result(out, &err)) {
        g_printerr("u60-qmi-wwan: DPM open_port warning/error: %s\n",
                   err ? err->message : "unknown");
        if (err) g_error_free(err);
    }
    if (out) qmi_message_dpm_open_port_output_unref(out);

    qmi_device_allocate_client(ctx->dev, QMI_SERVICE_WDA, QMI_CID_NONE, 10, NULL,
                               (GAsyncReadyCallback)on_wda_allocated, ctx);
}

static void on_dpm_allocated(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiClient *client = qmi_device_allocate_client_finish(dev, res, &err);
    if (!client) {
        g_printerr("u60-qmi-wwan: allocate DPM client failed: %s\n", err->message);
        g_error_free(err);
        start_teardown(ctx, 1);
        return;
    }
    ctx->dpm = QMI_CLIENT_DPM(client);

    /*
     * On SDX75/SDXPINN QRTR (use_qmuxd=0), QMI control uses QRTR sockets directly;
     * passing legacy SMD DATA5_CNTL in control_ports causes QMI_ERR_INTERNAL (3).
     * Only TLV 0x11 (hardware_data_ports: embedded ep 1, consumer pipe 2, producer pipe 30) is sent.
     */
    GArray *hw_ports = g_array_new(FALSE, FALSE, sizeof(QmiMessageDpmOpenPortInputHardwareDataPortsElement));
    QmiMessageDpmOpenPortInputHardwareDataPortsElement he = {
        .endpoint_type = QMI_DATA_ENDPOINT_TYPE_EMBEDDED,
        .interface_number = ctx->ep_iface,
        .rx_endpoint_number = ctx->rx_pipe,
        .tx_endpoint_number = ctx->tx_pipe,
    };
    g_array_append_val(hw_ports, he);

    QmiMessageDpmOpenPortInput *in = qmi_message_dpm_open_port_input_new();
    qmi_message_dpm_open_port_input_set_hardware_data_ports(in, hw_ports, NULL);
    g_array_unref(hw_ports);

    qmi_client_dpm_open_port(ctx->dpm, in, 10, NULL,
                             (GAsyncReadyCallback)on_dpm_open_ready, ctx);
    qmi_message_dpm_open_port_input_unref(in);
}

/* ---- Device open & QRTR bus ---- */

static void on_dev_opened(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    if (!qmi_device_open_finish(dev, res, &err)) {
        g_printerr("u60-qmi-wwan: qmi_device_open failed: %s\n", err->message);
        g_error_free(err);
        start_teardown(ctx, 1);
        return;
    }

    if (ctx->cold_init) {
        qmi_device_allocate_client(dev, QMI_SERVICE_DPM, QMI_CID_NONE, 10, NULL,
                                   (GAsyncReadyCallback)on_dpm_allocated, ctx);
    } else {
        start_wds_dial(ctx);
    }
}

static void on_dev_created(GObject *unused, GAsyncResult *res, AppCtx *ctx)
{
    (void)unused;
    GError *err = NULL;
    ctx->dev = qmi_device_new_from_node_finish(res, &err);
    if (!ctx->dev) {
        g_printerr("u60-qmi-wwan: qmi_device_new_from_node failed: %s\n", err->message);
        g_error_free(err);
        start_teardown(ctx, 1);
        return;
    }
    qmi_device_open(ctx->dev, QMI_DEVICE_OPEN_FLAGS_NONE, 15, NULL,
                    (GAsyncReadyCallback)on_dev_opened, ctx);
}

static void on_node_ready(QrtrBus *bus, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    ctx->node = qrtr_bus_wait_for_node_finish(bus, res, &err);
    if (!ctx->node) {
        g_printerr("u60-qmi-wwan: QRTR node %u not found: %s\n", ctx->node_id, err->message);
        g_error_free(err);
        start_teardown(ctx, 1);
        return;
    }
    qmi_device_new_from_node(ctx->node, NULL, (GAsyncReadyCallback)on_dev_created, ctx);
}

static void on_bus_ready(GObject *unused, GAsyncResult *res, AppCtx *ctx)
{
    (void)unused;
    GError *err = NULL;
    ctx->bus = qrtr_bus_new_finish(res, &err);
    if (!ctx->bus) {
        g_printerr("u60-qmi-wwan: qrtr_bus_new failed: %s\n", err->message);
        g_error_free(err);
        start_teardown(ctx, 1);
        return;
    }
    qrtr_bus_wait_for_node(ctx->bus, ctx->node_id, 15000, NULL,
                           (GAsyncReadyCallback)on_node_ready, ctx);
}

/* ---- Graceful teardown ---- */

static void finish_quit(AppCtx *ctx)
{
    if (ctx->loop && g_main_loop_is_running(ctx->loop))
        g_main_loop_quit(ctx->loop);
}

static void on_dev_closed(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    qmi_device_close_finish(dev, res, NULL);
    finish_quit(ctx);
}

static void release_next_client(AppCtx *ctx);

static void on_client_released(QmiDevice *dev, GAsyncResult *res, AppCtx *ctx)
{
    qmi_device_release_client_finish(dev, res, NULL);
    release_next_client(ctx);
}

static void release_next_client(AppCtx *ctx)
{
    if (!ctx->dev) {
        finish_quit(ctx);
        return;
    }
    if (ctx->wds6) {
        QmiClient *c = QMI_CLIENT(ctx->wds6);
        ctx->wds6 = NULL;
        qmi_device_release_client(ctx->dev, c, QMI_DEVICE_RELEASE_CLIENT_FLAGS_RELEASE_CID,
                                  5, NULL, (GAsyncReadyCallback)on_client_released, ctx);
        g_object_unref(c);
        return;
    }
    if (ctx->wds4) {
        QmiClient *c = QMI_CLIENT(ctx->wds4);
        ctx->wds4 = NULL;
        qmi_device_release_client(ctx->dev, c, QMI_DEVICE_RELEASE_CLIENT_FLAGS_RELEASE_CID,
                                  5, NULL, (GAsyncReadyCallback)on_client_released, ctx);
        g_object_unref(c);
        return;
    }
    if (ctx->wda) {
        QmiClient *c = QMI_CLIENT(ctx->wda);
        ctx->wda = NULL;
        qmi_device_release_client(ctx->dev, c, QMI_DEVICE_RELEASE_CLIENT_FLAGS_RELEASE_CID,
                                  5, NULL, (GAsyncReadyCallback)on_client_released, ctx);
        g_object_unref(c);
        return;
    }
    if (ctx->dpm) {
        /* Release DPM CID cleanly on exit (DPM hardware pipes remain open in MPSS until SSR) */
        QmiClient *c = QMI_CLIENT(ctx->dpm);
        ctx->dpm = NULL;
        qmi_device_release_client(ctx->dev, c, QMI_DEVICE_RELEASE_CLIENT_FLAGS_RELEASE_CID,
                                  5, NULL, (GAsyncReadyCallback)on_client_released, ctx);
        g_object_unref(c);
        return;
    }

    qmi_device_close_async(ctx->dev, 5, NULL, (GAsyncReadyCallback)on_dev_closed, ctx);
}

static void on_stop4_done(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsStopNetworkOutput *out = qmi_client_wds_stop_network_finish(client, res, &err);
    gboolean ok = out && qmi_message_wds_stop_network_output_get_result(out, &err);
    g_printerr("u60-qmi-wwan: stop IPv4 handle=%u: %s\n", ctx->pdh4,
               ok ? "OK" : (err ? err->message : "unknown error"));
    g_clear_error(&err);
    if (out) qmi_message_wds_stop_network_output_unref(out);
    ctx->pdh4 = 0;
    release_next_client(ctx);
}

static void stop_v4_if_needed(AppCtx *ctx)
{
    if (ctx->wds4 && ctx->pdh4) {
        QmiMessageWdsStopNetworkInput *in = qmi_message_wds_stop_network_input_new();
        qmi_message_wds_stop_network_input_set_packet_data_handle(in, ctx->pdh4, NULL);
        qmi_client_wds_stop_network(ctx->wds4, in, 10, NULL,
                                    (GAsyncReadyCallback)on_stop4_done, ctx);
        qmi_message_wds_stop_network_input_unref(in);
    } else {
        release_next_client(ctx);
    }
}

static void on_stop6_done(QmiClientWds *client, GAsyncResult *res, AppCtx *ctx)
{
    GError *err = NULL;
    QmiMessageWdsStopNetworkOutput *out = qmi_client_wds_stop_network_finish(client, res, &err);
    gboolean ok = out && qmi_message_wds_stop_network_output_get_result(out, &err);
    g_printerr("u60-qmi-wwan: stop IPv6 handle=%u: %s\n", ctx->pdh6,
               ok ? "OK" : (err ? err->message : "unknown error"));
    g_clear_error(&err);
    if (out) qmi_message_wds_stop_network_output_unref(out);
    ctx->pdh6 = 0;
    stop_v4_if_needed(ctx);
}

static void start_teardown(AppCtx *ctx, int code)
{
    if (ctx->shutting_down)
        return;
    ctx->shutting_down = TRUE;
    ctx->exit_code = code;

    if (ctx->wds4 && ctx->ind4_id) {
        g_signal_handler_disconnect(ctx->wds4, ctx->ind4_id);
        ctx->ind4_id = 0;
    }
    if (ctx->wds6 && ctx->ind6_id) {
        g_signal_handler_disconnect(ctx->wds6, ctx->ind6_id);
        ctx->ind6_id = 0;
    }

    if (!ctx->start_pending && !ctx->allocation_pending) stop_sessions(ctx);
}

static void stop_sessions(AppCtx *ctx)
{
    if (ctx->wds6 && ctx->pdh6) {
        QmiMessageWdsStopNetworkInput *in = qmi_message_wds_stop_network_input_new();
        qmi_message_wds_stop_network_input_set_packet_data_handle(in, ctx->pdh6, NULL);
        qmi_client_wds_stop_network(ctx->wds6, in, 10, NULL,
                                    (GAsyncReadyCallback)on_stop6_done, ctx);
        qmi_message_wds_stop_network_input_unref(in);
    } else {
        stop_v4_if_needed(ctx);
    }
}

static gboolean on_unix_signal(gpointer user_data)
{
    AppCtx *ctx = (AppCtx *)user_data;
    start_teardown(ctx, 0);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv)
{
    AppCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.node_id = 3;
    ctx.ep_iface = 1;
    ctx.mux_id = 1;
    ctx.profile_3gpp = 1;
    ctx.rx_pipe = 2;
    ctx.tx_pipe = 30;
    ctx.ip_family = 46;

    gint opt_sub = 0;
    gint opt_node = 3, opt_ep = 1, opt_mux = 1, opt_prof = 1, opt_rx = 2, opt_tx = 30, opt_ipf = 46;
    gchar *opt_apn = NULL;
    gchar *opt_state = NULL;
    gboolean opt_cold = FALSE;

    GOptionEntry entries[] = {
        { "subscription", 0, 0, G_OPTION_ARG_INT,      &opt_sub,   "WDS subscription: 0=default, 1=primary, 2=secondary", "SUB" },
        { "node",       'n', 0, G_OPTION_ARG_INT,      &opt_node,  "QRTR modem node ID (default: 3)", "ID" },
        { "ep-iface",   'i', 0, G_OPTION_ARG_INT,      &opt_ep,    "Embedded endpoint iface number (default: 1)", "NUM" },
        { "mux-id",     'm', 0, G_OPTION_ARG_INT,      &opt_mux,   "RMNET mux ID (default: 1)", "MUX" },
        { "profile",    'p', 0, G_OPTION_ARG_INT,      &opt_prof,  "3GPP profile index (default: 1, 0 to omit)", "IDX" },
        { "apn",        'a', 0, G_OPTION_ARG_STRING,   &opt_apn,   "Explicit APN override", "APN" },
        { "ip-family",   0,  0, G_OPTION_ARG_INT,      &opt_ipf,   "IP family: 46=dual-stack, 4=IPv4-only, 6=IPv6-only, 12=Ethernet PDU", "FAM" },
        { "state-file", 's', 0, G_OPTION_ARG_FILENAME, &opt_state, "Write KEY=VALUE session parameters to file", "PATH" },
        { "cold-init",  'c', 0, G_OPTION_ARG_NONE,     &opt_cold,  "Send DPM open-port + WDA QMAPv5 format before dialing", NULL },
        { "rx-pipe",     0,  0, G_OPTION_ARG_INT,      &opt_rx,    "IPA consumer pipe ID for DPM (default: 2)", "ID" },
        { "tx-pipe",     0,  0, G_OPTION_ARG_INT,      &opt_tx,    "IPA producer pipe ID for DPM (default: 30)", "ID" },
        { NULL }
    };

    GError *err = NULL;
    GOptionContext *opt_ctx = g_option_context_new("- QRTR QMI 5G session manager");
    g_option_context_add_main_entries(opt_ctx, entries, NULL);
    if (!g_option_context_parse(opt_ctx, &argc, &argv, &err)) {
        g_printerr("option parse failed: %s\n", err->message);
        g_error_free(err);
        g_option_context_free(opt_ctx);
        return 2;
    }
    g_option_context_free(opt_ctx);

    if (opt_sub < 0 || opt_sub > 2) return 2;
    ctx.subscription = (guint32)opt_sub;
    ctx.node_id = (guint32)opt_node;
    ctx.ep_iface = (guint32)opt_ep;
    ctx.mux_id = (guint8)opt_mux;
    ctx.profile_3gpp = (guint8)opt_prof;
    ctx.apn = opt_apn;
    ctx.state_file = opt_state;
    ctx.cold_init = opt_cold;
    ctx.rx_pipe = (guint32)opt_rx;
    ctx.tx_pipe = (guint32)opt_tx;
    ctx.ip_family = (opt_ipf == 4 || opt_ipf == 6 || opt_ipf == 12) ? (guint32)opt_ipf : 46;

    ctx.loop = g_main_loop_new(NULL, FALSE);
    g_unix_signal_add(SIGINT, on_unix_signal, &ctx);
    g_unix_signal_add(SIGTERM, on_unix_signal, &ctx);

    qrtr_bus_new(5000, NULL, (GAsyncReadyCallback)on_bus_ready, &ctx);
    g_main_loop_run(ctx.loop);

    g_main_loop_unref(ctx.loop);
    if (ctx.dev) g_object_unref(ctx.dev);
    if (ctx.node) g_object_unref(ctx.node);
    if (ctx.bus) g_object_unref(ctx.bus);
    g_free(opt_apn);
    g_free(opt_state);
    return ctx.exit_code;
}
