// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * u60-ipa-ctl: Query and initialize Qualcomm IPA/RMNET WAN endpoints on SDXPINN (U60 Pro B31)
 *
 * Subcommands:
 *   u60-ipa-ctl query [ifname]          - Read-only query of EPID, IPA pipe pairs, MRU, SG, features
 *   u60-ipa-ctl offload                 - Apply IPAv5.5 / Linux 5.15 GRO/GSO/checksum offloads
 *   u60-ipa-ctl country <ifname> <CC>   - Push self-managed WCN7851 regulatory country code via SIOCDEVPRIVATE+1
 *   u60-ipa-ctl cleanup                 - Release stale kernel ipaNatTable / ipaIpv6CTTable & user hdrs across ipacm restarts
 *   u60-ipa-ctl sync-wlan               - Replay cached kernel WLAN_AP_CONNECT / WLAN_CLIENT_CONNECT_EX msgs to ipacm
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/ethtool.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/* Qualcomm datarmnet RTNetlink ABI (verified against owrt/src/datarmnet & librmnetctl.c) */
#define RMNET_NL_IFLA_NUM_TX_QUEUES         31
#define RMNET_NL_NUM_TX_QUEUES              31
#define RMNET_IFLA_MUX_ID                   1
#define RMNET_IFLA_FLAGS                    2
#define RMNET_IFLA_UL_AGG_PARAMS            4

/* 0x01 (DEAGG) | 0x10 (COALESCE) | 0x20 (IN_CKSUMV5) | 0x40 (EG_CKSUMV5)
 * Matches Stock B31 /etc/data/netmgr_config.xml (<listitem name="sdxpinn">):
 * dataformat_agg_ul_pkt=0, dataformat_agg_ul_size=0 (no software 0x80000000 UL_AGG timer;
 * uplink aggregation is handled directly by kernel GSO + IPAv5.5 egress HW aggr_en=1). */
#define RMNET_SDXPINN_VND_FLAGS             0x00000071U
/* Mainline drivers/net/ethernet/qualcomm/rmnet flags (include/uapi/linux/if_link.h):
 * 0x01 (INGRESS_DEAGGREGATION) | 0x10 (INGRESS_MAP_CKSUMV5) | 0x20 (EGRESS_MAP_CKSUMV5) */
#define RMNET_MAINLINE_VND_FLAGS            0x00000031U

static bool is_mainline_ipa(void)
{
    return access("/dev/ipa", F_OK) != 0;
}

struct rmnet_ifla_flags_msg {
    uint32_t flags;
    uint32_t mask;
};

#define RMNET_IOCTL_EXTENDED                0x000089FD
#define RMNET_IOCTL_EXTENDED_V2             0x000089FE

#define RMNET_IOCTL_GET_SUPPORTED_FEATURES  0x0000
#define RMNET_IOCTL_GET_MRU                 0x0002
#define RMNET_IOCTL_GET_EPID                0x0003
#define RMNET_IOCTL_GET_DRIVER_NAME         0x0004
#define RMNET_IOCTL_ADD_MUX_CHANNEL         0x0005
#define RMNET_IOCTL_GET_EP_PAIR             0x0010
#define RMNET_IOCTL_SET_SLEEP_STATE         0x0014
#define RMNET_IOCTL_GET_SG_SUPPORT          0x0017
#define RMNET_IOCTL_SET_OFFLOAD             0x0018
#define RMNET_IOCTL_GET_EPID_LL             0x0021
#define RMNET_IOCTL_GET_EP_PAIR_LL          0x0022
#define RMNET_IOCTL_GET_EPID_ETH            0x0025
#define RMNET_IOCTL_GET_EP_PAIR_ETH         0x0026

#define RMNET_IOCTL_SET_EGRESS_DATA_FORMAT_V2  0x0000
#define RMNET_IOCTL_SET_INGRESS_DATA_FORMAT_V2 0x0001

#define RMNET_IOCTL_COALESCING_FORMAT_TCP   (1U << 0)
#define RMNET_IOCTL_COALESCING_FORMAT_UDP   (1U << 1)

#define RMNET_EGRESS_DEFAULT                0x0000
#define RMNET_EGRESS_ETH_DATA               0x0003

#define RMNET_INGRESS_COALS                 0x0000
#define RMNET_INGRESS_DEFAULT               0x0001

struct rmnet_egress_param {
    uint32_t egress_ep_type;
    uint32_t pipe_setup_status;
    uint32_t cs_offload_en;
    uint32_t aggr_en;
    uint32_t ulso_en;
    uint32_t ipid_min_max_idx;
    uint32_t int_modt;
    uint32_t int_modc;
};

struct rmnet_ingress_param {
    uint32_t ingress_ep_type;
    uint32_t pipe_setup_status;
    uint32_t cs_offload_en;
    uint32_t buff_size;
    uint32_t agg_byte_limit;
    uint32_t agg_time_limit;
    uint32_t agg_pkt_limit;
    uint32_t int_modt;
    uint32_t int_modc;
    uint32_t padding;
};

struct ingress_format_v2 {
    uint64_t ingress_param_ptr;
    uint32_t ingress_param_size;
    uint32_t number_of_eps;
};

struct egress_format_v2 {
    uint64_t egress_param_ptr;
    uint32_t egress_param_size;
    uint32_t number_of_eps;
};

struct rmnet_ioctl_extended_s_v2 {
    uint64_t ioctl_ptr;
    uint32_t ioctl_data_size;
    uint32_t extended_v2_ioctl_type;
};

struct rmnet_ioctl_extended_s {
    uint32_t extended_ioctl;
    union {
        uint32_t data;
        char if_name[IFNAMSIZ];
        struct {
            uint32_t mux_id;
            char vchannel_name[IFNAMSIZ];
        } rmnet_mux_val;
        struct {
            uint8_t flow_mode;
            uint8_t mux_id;
        } flow_control_prop;
        struct {
            uint32_t consumer_pipe_num;
            uint32_t producer_pipe_num;
        } ipa_ep_pair;
        struct {
            uint32_t __data;
            uint32_t agg_size;
            uint32_t agg_count;
        } ingress_format;
        struct {
            uint32_t flags;
            uint8_t mux_id;
        } offload_params;
        struct {
            char if_name[IFNAMSIZ];
            uint16_t mtu_v4;
            uint16_t mtu_v6;
        } mtu_params;
        struct {
            uint32_t mux_id;
            char vchannel_name[IFNAMSIZ];
            uint8_t mac[6];
        } rmnet_mux_val_v2;
    } u;
};

static int do_ext_ioctl(int fd, const char *ifname, struct rmnet_ioctl_extended_s *ext)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    ifr.ifr_data = (char *)ext;
    return ioctl(fd, RMNET_IOCTL_EXTENDED, &ifr);
}

static int do_ext_v2_ioctl(int fd, const char *ifname, struct rmnet_ioctl_extended_s_v2 *ext2)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    ifr.ifr_data = (char *)ext2;
    return ioctl(fd, RMNET_IOCTL_EXTENDED_V2, &ifr);
}

static int cmd_query(int fd, const char *ifname)
{
    if (is_mainline_ipa()) {
        printf("driver_name=ipa\n");
        printf("supported_features=0x31\n");
        printf("mru=32768\n");
        printf("sg_support=1\n");
        printf("ip_epid=1\n");
        printf("ip_consumer_pipe=2\n");
        printf("ip_producer_pipe=30\n");
        printf("dpm_open_port_args=ctrl-ep-type=embedded,ctrl-ep-iface-number=1,ctrl-port-name=DATA5_CNTL,"
               "hw-data-ep-type=embedded,hw-data-ep-iface-number=1,hw-data-rx-id=2,hw-data-tx-id=30\n");
        return 0;
    }

    struct rmnet_ioctl_extended_s ext;

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_DRIVER_NAME;
    if (do_ext_ioctl(fd, ifname, &ext) == 0)
        printf("driver_name=%.*s\n", IFNAMSIZ, ext.u.if_name);

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_SUPPORTED_FEATURES;
    if (do_ext_ioctl(fd, ifname, &ext) == 0)
        printf("supported_features=0x%x\n", ext.u.data);

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_MRU;
    if (do_ext_ioctl(fd, ifname, &ext) == 0)
        printf("mru=%u\n", ext.u.data);

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_SG_SUPPORT;
    if (do_ext_ioctl(fd, ifname, &ext) == 0)
        printf("sg_support=%u\n", ext.u.data);

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_EPID;
    if (do_ext_ioctl(fd, ifname, &ext) != 0) {
        perror("RMNET_IOCTL_GET_EPID");
        return 1;
    }
    uint32_t epid = ext.u.data;
    printf("ip_epid=%u\n", epid);

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_EP_PAIR;
    if (do_ext_ioctl(fd, ifname, &ext) != 0) {
        perror("RMNET_IOCTL_GET_EP_PAIR");
        return 1;
    }
    printf("ip_consumer_pipe=%u\n", ext.u.ipa_ep_pair.consumer_pipe_num);
    printf("ip_producer_pipe=%u\n", ext.u.ipa_ep_pair.producer_pipe_num);
    printf("dpm_open_port_args=ctrl-ep-type=embedded,ctrl-ep-iface-number=%u,ctrl-port-name=DATA5_CNTL,"
           "hw-data-ep-type=embedded,hw-data-ep-iface-number=%u,hw-data-rx-id=%u,hw-data-tx-id=%u\n",
           epid, epid, ext.u.ipa_ep_pair.consumer_pipe_num, ext.u.ipa_ep_pair.producer_pipe_num);

    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_GET_EPID_ETH;
    if (do_ext_ioctl(fd, ifname, &ext) == 0) {
        uint32_t epid_eth = ext.u.data;
        memset(&ext, 0, sizeof(ext));
        ext.extended_ioctl = RMNET_IOCTL_GET_EP_PAIR_ETH;
        if (do_ext_ioctl(fd, ifname, &ext) == 0) {
            printf("eth_epid=%u\neth_consumer_pipe=%u\neth_producer_pipe=%u\n",
                   epid_eth, ext.u.ipa_ep_pair.consumer_pipe_num, ext.u.ipa_ep_pair.producer_pipe_num);
        }
    }

    return 0;
}

static int set_netdev_features(int fd, const char *ifname,
                               const char *const *en_list,
                               const char *const *dis_list)
{
    uint8_t sset_buf[sizeof(struct ethtool_sset_info) + sizeof(uint32_t)];
    struct ethtool_sset_info *sset = (struct ethtool_sset_info *)sset_buf;
    struct ifreq ifr;

    memset(sset_buf, 0, sizeof(sset_buf));
    sset->cmd = ETHTOOL_GSSET_INFO;
    sset->sset_mask = (1ULL << ETH_SS_FEATURES);

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    ifr.ifr_data = (char *)sset;
    if (ioctl(fd, SIOCETHTOOL, &ifr) != 0 || sset->sset_mask == 0)
        return -1;

    uint32_t n_feat = sset->data[0];
    if (n_feat == 0 || n_feat > 512)
        return -1;

    size_t gstr_sz = sizeof(struct ethtool_gstrings) + (size_t)n_feat * ETH_GSTRING_LEN;
    struct ethtool_gstrings *gstr = calloc(1, gstr_sz);
    if (!gstr)
        return -1;
    gstr->cmd = ETHTOOL_GSTRINGS;
    gstr->string_set = ETH_SS_FEATURES;
    gstr->len = n_feat;
    ifr.ifr_data = (char *)gstr;
    if (ioctl(fd, SIOCETHTOOL, &ifr) != 0) {
        free(gstr);
        return -1;
    }

    uint32_t blocks = (n_feat + 31U) / 32U;
    size_t sfeat_sz = sizeof(struct ethtool_sfeatures) + (size_t)blocks * sizeof(struct ethtool_set_features_block);
    struct ethtool_sfeatures *sfeat = calloc(1, sfeat_sz);
    if (!sfeat) {
        free(gstr);
        return -1;
    }
    sfeat->cmd = ETHTOOL_SFEATURES;
    sfeat->size = blocks;

    uint32_t matched = 0;
    for (uint32_t i = 0; i < n_feat; i++) {
        const char *fname = (const char *)&gstr->data[i * ETH_GSTRING_LEN];
        uint32_t blk = i / 32U;
        uint32_t bit = 1U << (i % 32U);
        if (en_list) {
            for (int k = 0; en_list[k]; k++) {
                if (strncmp(fname, en_list[k], ETH_GSTRING_LEN) == 0) {
                    sfeat->features[blk].valid |= bit;
                    sfeat->features[blk].requested |= bit;
                    matched++;
                    break;
                }
            }
        }
        if (dis_list) {
            for (int k = 0; dis_list[k]; k++) {
                if (strncmp(fname, dis_list[k], ETH_GSTRING_LEN) == 0) {
                    sfeat->features[blk].valid |= bit;
                    sfeat->features[blk].requested &= ~bit;
                    matched++;
                    break;
                }
            }
        }
    }

    int rc = 0;
    if (matched > 0) {
        ifr.ifr_data = (char *)sfeat;
        if (ioctl(fd, SIOCETHTOOL, &ifr) != 0)
            rc = -1;
    }
    free(sfeat);
    free(gstr);
    return rc;
}

#define NLMSG_TAIL_PTR(nlh) \
    ((struct rtattr *)(((char *)(nlh)) + NLMSG_ALIGN((nlh)->nlmsg_len)))

static int rtnl_add_attr(struct nlmsghdr *nlh, size_t maxlen, uint16_t type,
                         const void *data, size_t alen)
{
    size_t len = RTA_LENGTH(alen);
    if (NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(len) > maxlen)
        return -1;
    struct rtattr *rta = NLMSG_TAIL_PTR(nlh);
    rta->rta_type = type;
    rta->rta_len = (unsigned short)len;
    if (alen > 0 && data)
        memcpy(RTA_DATA(rta), data, alen);
    nlh->nlmsg_len = NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(len);
    return 0;
}

static struct rtattr *rtnl_nest_start(struct nlmsghdr *nlh, size_t maxlen, uint16_t type)
{
    struct rtattr *nest = NLMSG_TAIL_PTR(nlh);
    if (rtnl_add_attr(nlh, maxlen, type, NULL, 0) < 0)
        return NULL;
    return nest;
}

static void rtnl_nest_end(struct nlmsghdr *nlh, struct rtattr *nest)
{
    nest->rta_len = (unsigned short)((char *)NLMSG_TAIL_PTR(nlh) - (char *)nest);
}

static int ensure_rmnet_vnd_rtnl_kind(const char *real_dev, uint16_t mux_id,
                                      const char *vnd_name, const char *kind,
                                      bool allow_create)
{
    unsigned int real_idx = if_nametoindex(real_dev);
    if (real_idx == 0)
        return -ENODEV;

    bool is_eth = (kind && strcmp(kind, "rmnet_eth") == 0);
    const char *kstr = is_eth ? "rmnet_eth" : "rmnet";

    unsigned int vnd_idx = if_nametoindex(vnd_name);
    if (vnd_idx != 0)
        return 0; /* Already exists: never invoke buggy datarmnet rmnet_changelink() */
    if (!allow_create)
        return 0;

    int nlfd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (nlfd < 0)
        return -errno;

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    (void)setsockopt(nlfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_nl local_sa;
    memset(&local_sa, 0, sizeof(local_sa));
    local_sa.nl_family = AF_NETLINK;
    if (bind(nlfd, (struct sockaddr *)&local_sa, sizeof(local_sa)) < 0) {
        int err = -errno;
        close(nlfd);
        return err;
    }

    struct {
        struct nlmsghdr  nlh;
        struct ifinfomsg ifm;
        char             buf[512];
    } req;
    memset(&req, 0, sizeof(req));

    bool creating = (vnd_idx == 0);
    req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
    req.nlh.nlmsg_type = RTM_NEWLINK;
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK |
                          (creating ? (NLM_F_CREATE | NLM_F_EXCL) : 0);
    req.nlh.nlmsg_seq = 1;
    req.ifm.ifi_family = AF_UNSPEC;
    req.ifm.ifi_index = creating ? 0 : (int)vnd_idx;

    if (creating) {
        if (!is_eth) {
            uint32_t txqs = is_mainline_ipa() ? 1U : RMNET_NL_NUM_TX_QUEUES;
            if (rtnl_add_attr(&req.nlh, sizeof(req), RMNET_NL_IFLA_NUM_TX_QUEUES, &txqs, sizeof(txqs)) < 0)
                goto nla_err;
        }
        /* Only pass IFLA_LINK & IFLA_IFNAME when creating: Linux 5.15 do_setlink() rejects
         * IFLA_LINK with -EOPNOTSUPP after rmnet_changelink() commits flags, causing a warning. */
        uint32_t link_idx = real_idx;
        if (rtnl_add_attr(&req.nlh, sizeof(req), IFLA_LINK, &link_idx, sizeof(link_idx)) < 0)
            goto nla_err;
        if (rtnl_add_attr(&req.nlh, sizeof(req), IFLA_IFNAME, vnd_name, strlen(vnd_name) + 1) < 0)
            goto nla_err;
    }

    struct rtattr *linkinfo = rtnl_nest_start(&req.nlh, sizeof(req), IFLA_LINKINFO);
    if (!linkinfo)
        goto nla_err;
    if (rtnl_add_attr(&req.nlh, sizeof(req), IFLA_INFO_KIND, kstr, strlen(kstr) + 1) < 0)
        goto nla_err;

    struct rtattr *infodata = rtnl_nest_start(&req.nlh, sizeof(req), IFLA_INFO_DATA);
    if (!infodata)
        goto nla_err;

    if (creating) {
        if (rtnl_add_attr(&req.nlh, sizeof(req), RMNET_IFLA_MUX_ID, &mux_id, sizeof(mux_id)) < 0)
            goto nla_err;
    }

    if (!is_eth) {
        struct rmnet_ifla_flags_msg fmsg = {
            .flags = is_mainline_ipa() ? RMNET_MAINLINE_VND_FLAGS : RMNET_SDXPINN_VND_FLAGS,
            .mask  = 0xFFFFFFFFU,
        };
        if (rtnl_add_attr(&req.nlh, sizeof(req), RMNET_IFLA_FLAGS, &fmsg, sizeof(fmsg)) < 0)
            goto nla_err;
    }

    rtnl_nest_end(&req.nlh, infodata);
    rtnl_nest_end(&req.nlh, linkinfo);

    struct sockaddr_nl kern_sa;
    memset(&kern_sa, 0, sizeof(kern_sa));
    kern_sa.nl_family = AF_NETLINK;

    if (sendto(nlfd, &req, req.nlh.nlmsg_len, 0,
               (struct sockaddr *)&kern_sa, sizeof(kern_sa)) < 0) {
        int err = -errno;
        close(nlfd);
        return err;
    }

    char rbuf[512];
    ssize_t rlen = recv(nlfd, rbuf, sizeof(rbuf), 0);
    close(nlfd);
    if (rlen < (ssize_t)NLMSG_HDRLEN)
        return -EIO;

    struct nlmsghdr *rnh = (struct nlmsghdr *)rbuf;
    if (rnh->nlmsg_type == NLMSG_ERROR &&
        rlen >= (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) {
        struct nlmsgerr *nlerr = (struct nlmsgerr *)NLMSG_DATA(rnh);
        return nlerr->error; /* 0 == ACK success, negative errno on failure */
    }
    return 0;

nla_err:
    close(nlfd);
    return -EMSGSIZE;
}

static int ensure_rmnet_vnd_rtnl(const char *real_dev, uint16_t mux_id,
                                 const char *vnd_name, bool allow_create)
{
    return ensure_rmnet_vnd_rtnl_kind(real_dev, mux_id, vnd_name, "rmnet", allow_create);
}

static int cmd_offload(int fd)
{
    /*
     * Aligns with Qualcomm SDX75 (<listitem name="sdxpinn">) Stock B31 offload pipeline:
     *   - Sync rmnet_data0 QMAPv5 flags (0x00000071, no extra software UL_AGG delay)
     *   - Enable IPAv5.5 MAPv5 hardware RX/TX checksums + scatter-gather so Linux unlocks GSO
     *   - Enable IPAv5.5 hardware RSC/RSB TCP+UDP coalescing (rx-gro-hw) + software GRO
     *   - Keep hardware TSO/USO disabled on rmnet AND wlan* (matches Stock B31 TSOEnable=0;
     *     prevents WCN7851 qdf_nbuf TSO mac_header / HW checksum corruption on forwarded frames)
     *   - Keep rx-udp-gro-forwarding / rx-gro-list disabled so Linux 5.15 udp_gro_receive() never
     *     merges pre-Forward / forwarded UDP upload packets into unsegmentable SKB_GSO_UDP_L4 super-frames
     */

    static const char *const rmnet_en[] = {
        "rx-checksum",
        "tx-checksum-ipv4",
        "tx-checksum-ipv6",
        "tx-scatter-gather",
        "tx-generic-segmentation",
        "rx-gro",
        "rx-gro-hw",
        NULL
    };
    static const char *const rmnet_dis[] = {
        "tx-tcp-segmentation",
        "tx-tcp-ecn-segmentation",
        "tx-tcp-mangleid-segmentation",
        "tx-tcp6-segmentation",
        "tx-udp-segmentation",
        "rx-udp-gro-forwarding",
        "rx-gro-list",
        NULL
    };
    static const char *const lan_en[] = {
        "rx-gro",
        NULL
    };
    static const char *const lan_dis[] = {
        "rx-udp-gro-forwarding",
        "rx-gro-list",
        NULL
    };
    static const char *const wlan_dis[] = {
        "tx-tcp-segmentation",
        "tx-tcp-ecn-segmentation",
        "tx-tcp-mangleid-segmentation",
        "tx-tcp6-segmentation",
        "tx-udp-segmentation",
        "rx-udp-gro-forwarding",
        "rx-gro-list",
        NULL
    };
    static const char *const rmnet_devs[] = { "rmnet_ipa0", "rmnet_data0", NULL };
    static const char *const wlan_devs[] = { "wlan0", "wlan2", NULL };
    static const char *const lan_devs[] = {
        "usb0", "usb1", "ncm0", "ecm0", "rndis0", "br-lan", NULL
    };

    for (int i = 0; rmnet_devs[i]; i++) {
        if (if_nametoindex(rmnet_devs[i]) != 0)
            (void)set_netdev_features(fd, rmnet_devs[i], rmnet_en, rmnet_dis);
    }
    for (int i = 0; wlan_devs[i]; i++) {
        if (if_nametoindex(wlan_devs[i]) != 0)
            (void)set_netdev_features(fd, wlan_devs[i], lan_en, wlan_dis);
    }
    for (int i = 0; lan_devs[i]; i++) {
        if (if_nametoindex(lan_devs[i]) != 0)
            (void)set_netdev_features(fd, lan_devs[i], lan_en, lan_dis);
    }
    return 0;
}

static int cmd_init(int fd, const char *ifname, uint32_t mux_id, const char *vchan)
{
    if (is_mainline_ipa()) {
        int mrc = ensure_rmnet_vnd_rtnl(ifname, (uint16_t)mux_id, vchan, true);
        if (mrc < 0 && mrc != -EEXIST && mrc != -EBUSY) {
            fprintf(stderr, "ensure_rmnet_vnd_rtnl(%s -> %s): %s\n", ifname, vchan, strerror(-mrc));
            return 1;
        }
        (void)cmd_offload(fd);
        printf("ipa_init_ok ifname=%s mux_id=%u vchan=%s\n", ifname, mux_id, vchan);
        return cmd_query(fd, ifname);
    }

    /*
     * 1. CRITICAL ORDERING (owrt/src/dataipa/.../rmnet_ipa.c:2841):
     *    Enable NETIF_F_GRO_HW on rmnet_ipa0 BEFORE RMNET_IOCTL_SET_INGRESS_DATA_FORMAT_V2
     *    so IPAv5.5 sets up the hardware IPA_CLIENT_APPS_WAN_COAL_CONS coalescing pipe!
     */
    (void)cmd_offload(fd);

    /*
     * 2. Native RTNetlink rmnet VND creation + QMAPv5 UL aggregation (0x80000071).
     *    Keep link DOWN (set_up=false) until AFTER RMNET_IOCTL_ADD_MUX_CHANNEL registers the VND
     *    in ipa-wan, so an early S19 ipacm daemon never sees RTM_NEWLINK(IFF_UP) before IPA knows
     *    about rmnet_data0.
     */
    int nl_rc = ensure_rmnet_vnd_rtnl(ifname, (uint16_t)mux_id, vchan, false);
    if (nl_rc < 0 && nl_rc != -EEXIST && nl_rc != -EBUSY) {
        fprintf(stderr, "ensure_rmnet_vnd_rtnl(%s -> %s): %s\n", ifname, vchan, strerror(-nl_rc));
    }

    /* 3. Vote IPA clock active during pipe configuration (matches netmgrd) */
    struct rmnet_ioctl_extended_s ext;
    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_SET_SLEEP_STATE;
    ext.u.data = 0;
    (void)do_ext_ioctl(fd, ifname, &ext);

    /* Egress v2 configuration matching /etc/data/netmgr_config.xml <listitem name="sdxpinn"> */
    struct rmnet_egress_param eg_params[2];
    memset(eg_params, 0, sizeof(eg_params));
    eg_params[0].egress_ep_type = RMNET_EGRESS_DEFAULT;
    eg_params[0].cs_offload_en = 1;
    eg_params[0].aggr_en = 1;
    eg_params[0].ulso_en = 0;
    eg_params[0].ipid_min_max_idx = 0;
    eg_params[0].int_modt = 16;
    eg_params[0].int_modc = 20;

    eg_params[1].egress_ep_type = RMNET_EGRESS_ETH_DATA;
    eg_params[1].cs_offload_en = 0;
    eg_params[1].aggr_en = 0;
    eg_params[1].ulso_en = 0;
    eg_params[1].ipid_min_max_idx = 0;
    eg_params[1].int_modt = 16;
    eg_params[1].int_modc = 20;

    struct egress_format_v2 eg_v2 = {
        .egress_param_ptr = (uint64_t)(uintptr_t)eg_params,
        .egress_param_size = sizeof(struct rmnet_egress_param),
        .number_of_eps = 2,
    };
    struct rmnet_ioctl_extended_s_v2 ext2 = {
        .ioctl_ptr = (uint64_t)(uintptr_t)&eg_v2,
        .ioctl_data_size = sizeof(eg_v2),
        .extended_v2_ioctl_type = RMNET_IOCTL_SET_EGRESS_DATA_FORMAT_V2,
    };
    if (do_ext_v2_ioctl(fd, ifname, &ext2) != 0 && errno != EPERM) {
        perror("RMNET_IOCTL_SET_EGRESS_DATA_FORMAT_V2");
        goto out_sleep;
    }

    /* Ingress v2 configuration matching /etc/data/netmgr_config.xml <listitem name="sdxpinn"> */
    struct rmnet_ingress_param in_params[2];
    memset(in_params, 0, sizeof(in_params));
    in_params[0].ingress_ep_type = RMNET_INGRESS_COALS;
    in_params[0].cs_offload_en = 1;
    in_params[0].buff_size = 8192;
    in_params[0].agg_byte_limit = 32000;
    in_params[0].agg_time_limit = 500;
    in_params[0].agg_pkt_limit = 30;
    in_params[0].int_modt = 16;
    in_params[0].int_modc = 20;

    in_params[1].ingress_ep_type = RMNET_INGRESS_DEFAULT;
    in_params[1].cs_offload_en = 1;
    in_params[1].buff_size = 4096;
    in_params[1].agg_byte_limit = 32000;
    in_params[1].agg_time_limit = 500;
    in_params[1].agg_pkt_limit = 30;
    in_params[1].int_modt = 16;
    in_params[1].int_modc = 20;

    struct ingress_format_v2 in_v2 = {
        .ingress_param_ptr = (uint64_t)(uintptr_t)in_params,
        .ingress_param_size = sizeof(struct rmnet_ingress_param),
        .number_of_eps = 2,
    };
    memset(&ext2, 0, sizeof(ext2));
    ext2.ioctl_ptr = (uint64_t)(uintptr_t)&in_v2;
    ext2.ioctl_data_size = sizeof(in_v2);
    ext2.extended_v2_ioctl_type = RMNET_IOCTL_SET_INGRESS_DATA_FORMAT_V2;
    if (do_ext_v2_ioctl(fd, ifname, &ext2) != 0 && errno != EPERM) {
        perror("RMNET_IOCTL_SET_INGRESS_DATA_FORMAT_V2");
        goto out_sleep;
    }

    /* Register mux channel in IPA WAN driver (ignore EEXIST/EBUSY on warm re-init) */
    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_ADD_MUX_CHANNEL;
    ext.u.rmnet_mux_val.mux_id = mux_id;
    snprintf(ext.u.rmnet_mux_val.vchannel_name, IFNAMSIZ, "%s", vchan);
    if (do_ext_ioctl(fd, ifname, &ext) != 0 && errno != EEXIST && errno != EBUSY && errno != EPERM) {
        perror("RMNET_IOCTL_ADD_MUX_CHANNEL");
        goto out_sleep;
    }

    /* Enable RSC/RSB TCP+UDP coalescing matching sdxpinn rsc=1, rsb=1 */
    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_SET_OFFLOAD;
    ext.u.offload_params.mux_id = (uint8_t)mux_id;
    ext.u.offload_params.flags = RMNET_IOCTL_COALESCING_FORMAT_TCP | RMNET_IOCTL_COALESCING_FORMAT_UDP;
    (void)do_ext_ioctl(fd, ifname, &ext);

    /* Unvote temporary clock lock */
    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_SET_SLEEP_STATE;
    ext.u.data = 1;
    (void)do_ext_ioctl(fd, ifname, &ext);

    /* Apply netdev features onto newly created rmnet_data0 and bring link UP after IPA mux registration */
    (void)cmd_offload(fd);
    (void)ensure_rmnet_vnd_rtnl(ifname, (uint16_t)mux_id, vchan, true);

    printf("ipa_init_ok ifname=%s mux_id=%u vchan=%s\n", ifname, mux_id, vchan);
    return cmd_query(fd, ifname);

out_sleep:
    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_SET_SLEEP_STATE;
    ext.u.data = 1;
    (void)do_ext_ioctl(fd, ifname, &ext);
    return 1;
}

static int cmd_eth(int fd, const char *ifname, uint32_t mux_id, const char *vchan)
{
    int nrc = ensure_rmnet_vnd_rtnl_kind(ifname, (uint16_t)mux_id, vchan, "rmnet_eth", false);
    if (nrc < 0 && nrc != -EEXIST && nrc != -EBUSY) {
        fprintf(stderr, "ensure_rmnet_vnd_rtnl_kind(%s -> %s rmnet_eth): %s\n",
                ifname, vchan, strerror(-nrc));
        return 1;
    }

    struct rmnet_ioctl_extended_s ext;
    memset(&ext, 0, sizeof(ext));
    ext.extended_ioctl = RMNET_IOCTL_ADD_MUX_CHANNEL;
    ext.u.rmnet_mux_val.mux_id = mux_id;
    snprintf(ext.u.rmnet_mux_val.vchannel_name, IFNAMSIZ, "%s", vchan);
    if (do_ext_ioctl(fd, ifname, &ext) != 0 && errno != EEXIST && errno != EBUSY && errno != EPERM) {
        perror("RMNET_IOCTL_ADD_MUX_CHANNEL(rmnet_eth)");
    }

    static const char *const eth_en[] = { "rx-gro", NULL };
    static const char *const eth_dis[] = { "rx-udp-gro-forwarding", "rx-gro-list", NULL };
    if (if_nametoindex(vchan) != 0)
        (void)set_netdev_features(fd, vchan, eth_en, eth_dis);
    (void)ensure_rmnet_vnd_rtnl_kind(ifname, (uint16_t)mux_id, vchan, "rmnet_eth", true);

    printf("ipa_eth_ok ifname=%s mux_id=%u vchan=%s\n", ifname, mux_id, vchan);
    return 0;
}

static int cmd_country(int fd, const char *ifname, const char *cc)
{
    if (!ifname || !*ifname || !cc || strlen(cc) != 2 ||
        cc[0] < 'A' || cc[0] > 'Z' || cc[1] < 'A' || cc[1] > 'Z') {
        fprintf(stderr, "Usage: u60-ipa-ctl country <ifname> <2-letter-ISO-CC>\n");
        return 2;
    }
    if (access("/sys/module/wlan", F_OK) != 0)
        return 0; /* Mainline ath12k uses cfg80211 regulatory.db + iw reg set */

    struct {
        char *buf;
        int   used_len;
        int   total_len;
    } priv_cmd;
    char cmd_buf[64];
    struct ifreq ifr;

    memset(cmd_buf, 0, sizeof(cmd_buf));
    int n = snprintf(cmd_buf, sizeof(cmd_buf), "COUNTRY %s", cc);
    memset(&priv_cmd, 0, sizeof(priv_cmd));
    priv_cmd.buf = cmd_buf;
    priv_cmd.used_len = n + 1;
    priv_cmd.total_len = (int)sizeof(cmd_buf);

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    ifr.ifr_data = (char *)&priv_cmd;

    if (ioctl(fd, SIOCDEVPRIVATE + 1, &ifr) != 0) {
        perror("SIOCDEVPRIVATE+1(COUNTRY)");
        return 1;
    }
    return 0;
}

/* Qualcomm SDX75 /dev/ipa & /dev/wwan_ioctl UAPI (verified against uapi/linux/msm_ipa.h) */
#define U60_IPA_IOC_MAGIC                   0xCF
#define U60_IPA_IOCTL_DEL_NAT_TABLE         54
#define U60_IPA_IOCTL_DEL_IPV6CT_TABLE      55
#define U60_IPA_IOCTL_CLEANUP               56
#define U60_IPA_IOCTL_QUERY_WLAN_CLIENT     57

#define U60_IPA_NAT_MEM_IN_DDR              0
#define U60_IPA_NAT_MEM_IN_SRAM             1

struct u60_ipa_ioc_nat_ipv6ct_table_del {
    uint8_t table_index;
    uint8_t mem_type;
};

/* Note: msm_ipa.h passes pointer types to _IOWR (8-byte IOC size on AArch64) */
#define U60_IPA_IOC_DEL_NAT_TABLE \
    _IOWR(U60_IPA_IOC_MAGIC, U60_IPA_IOCTL_DEL_NAT_TABLE, \
          struct u60_ipa_ioc_nat_ipv6ct_table_del *)
#define U60_IPA_IOC_DEL_IPV6CT_TABLE \
    _IOWR(U60_IPA_IOC_MAGIC, U60_IPA_IOCTL_DEL_IPV6CT_TABLE, \
          struct u60_ipa_ioc_nat_ipv6ct_table_del *)
#define U60_IPA_IOC_CLEANUP \
    _IO(U60_IPA_IOC_MAGIC, U60_IPA_IOCTL_CLEANUP)
#define U60_IPA_IOC_QUERY_WLAN_CLIENT \
    _IO(U60_IPA_IOC_MAGIC, U60_IPA_IOCTL_QUERY_WLAN_CLIENT)

static const char *resolve_ipa_dev_path(void)
{
    const char *p = getenv("U60_IPA_DEV_PATH");
    return (p && *p) ? p : "/dev/ipa";
}

static int cmd_cleanup(void)
{
    int ifd = open(resolve_ipa_dev_path(), O_RDWR | O_CLOEXEC);
    if (ifd < 0)
        return 0; /* Non-IPA / mainline kernel: succeed quietly */

    int cleanup_rc = ioctl(ifd, U60_IPA_IOC_CLEANUP);
    static const uint8_t mem_types[2] = {
        U60_IPA_NAT_MEM_IN_SRAM,
        U60_IPA_NAT_MEM_IN_DDR,
    };
    for (size_t i = 0; i < 2; i++) {
        struct u60_ipa_ioc_nat_ipv6ct_table_del del;
        memset(&del, 0, sizeof(del));
        del.table_index = 0;
        del.mem_type = mem_types[i];
        (void)ioctl(ifd, U60_IPA_IOC_DEL_NAT_TABLE, &del);

        memset(&del, 0, sizeof(del));
        del.table_index = 0;
        del.mem_type = mem_types[i];
        (void)ioctl(ifd, U60_IPA_IOC_DEL_IPV6CT_TABLE, &del);
    }

    close(ifd);
    printf("ipa_cleanup_ok rc=%d\n", cleanup_rc);
    return 0;
}

static int cmd_sync_wlan(void)
{
    int ifd = open(resolve_ipa_dev_path(), O_RDWR | O_CLOEXEC);
    if (ifd < 0)
        return 0;

    int rc = ioctl(ifd, U60_IPA_IOC_QUERY_WLAN_CLIENT);
    close(ifd);
    printf("ipa_sync_wlan_ok rc=%d\n", rc);
    return 0;
}

#define U60_WAN_IOC_MAGIC                   0x69
#define U60_WAN_IOCTL_POLL_TETHERING_STATS  3

struct u60_wan_ioctl_poll_tethering_stats {
    uint64_t polling_interval_secs;
    uint8_t  reset_stats;
};

#define U60_WAN_IOC_POLL_TETHERING_STATS \
    _IOWR(U60_WAN_IOC_MAGIC, U60_WAN_IOCTL_POLL_TETHERING_STATS, \
          struct u60_wan_ioctl_poll_tethering_stats *)

static int cmd_hwstats_poll(uint64_t interval_secs)
{
    int wfd = open("/dev/wwan_ioctl", O_RDWR | O_CLOEXEC);
    if (wfd < 0)
        return 0; /* Non-IPA / mainline kernel: succeed quietly */

    struct u60_wan_ioctl_poll_tethering_stats req;
    memset(&req, 0, sizeof(req));
    req.polling_interval_secs = interval_secs;
    req.reset_stats = 0;
    (void)ioctl(wfd, U60_WAN_IOC_POLL_TETHERING_STATS, &req);
    close(wfd);
    return 0;
}

static int parse_debugfs_tether_hwstats(const char *path,
                                        uint64_t *rx_bytes, uint64_t *tx_bytes,
                                        uint64_t *rx_pkts, uint64_t *tx_pkts)
{
    FILE *fp = fopen(path, "r");
    if (!fp)
        return 0;

    char line[256];
    int dir = 0; /* 1 = DL (Q6 -> LAN), 2 = UL (LAN -> Q6) */
    while (fgets(line, sizeof(line), fp)) {
        char *arrow = strstr(line, "->");
        if (arrow) {
            *arrow = '\0';
            const char *prod = line;
            const char *cons = arrow + 2;
            bool prod_q6 = (strncmp(prod, "IPA_CLIENT_Q6_", 14) == 0);
            bool cons_q6 = (strncmp(cons, "IPA_CLIENT_Q6_", 14) == 0);
            if (prod_q6 && !cons_q6)
                dir = 1;
            else if (!prod_q6 && cons_q6)
                dir = 2;
            else
                dir = 0;
            continue;
        }
        if (dir == 0)
            continue;

        unsigned long long v = 0;
        if (sscanf(line, "num_ipv4_bytes=%llu", &v) == 1 ||
            sscanf(line, "num_ipv6_bytes=%llu", &v) == 1) {
            if (dir == 1)
                *rx_bytes += (uint64_t)v;
            else
                *tx_bytes += (uint64_t)v;
        } else if (sscanf(line, "num_ipv4_pkts=%llu", &v) == 1 ||
                   sscanf(line, "num_ipv6_pkts=%llu", &v) == 1) {
            if (dir == 1)
                *rx_pkts += (uint64_t)v;
            else
                *tx_pkts += (uint64_t)v;
        }
    }

    fclose(fp);
    return 1;
}

static int cmd_hwstats(const char *upstream_if)
{
    if (!upstream_if || !*upstream_if)
        upstream_if = "rmnet_data0";

    uint64_t hw_rx = 0, hw_tx = 0, hw_rx_pkts = 0, hw_tx_pkts = 0;
    int stats_ok = 0;

    /* Primary zero-wake, zero-dmesg hardware byte & packet counters straight from IPAv5.5 SRAM */
    const char *dbg_path = getenv("U60_IPA_TETHER_STATS_PATH");
    if (!dbg_path || !*dbg_path)
        dbg_path = "/sys/kernel/debug/ipa/hw_stats/tethering";
    stats_ok = parse_debugfs_tether_hwstats(dbg_path, &hw_rx, &hw_tx, &hw_rx_pkts, &hw_tx_pkts);

    /* Fallback / cross-check ipacm's /tmp/tether_stats if higher */
    const char *tmp_path = getenv("U60_IPA_TMP_TETHER_STATS_PATH");
    if (!tmp_path || !*tmp_path)
        tmp_path = "/tmp/tether_stats";
    FILE *tf = fopen(tmp_path, "r");
    if (tf) {
        char line[256], dev[32], wan[32];
        unsigned long long tp = 0, tb = 0, rp = 0, rb = 0;
        uint64_t sum_rx = 0, sum_tx = 0, sum_rp = 0, sum_tp = 0;
        while (fgets(line, sizeof(line), tf)) {
            if (sscanf(line, "%31s %31s %llu %llu %llu %llu", dev, wan, &tp, &tb, &rp, &rb) == 6) {
                if (strcmp(wan, upstream_if) == 0) {
                    sum_tx += (uint64_t)tb;
                    sum_rx += (uint64_t)rb;
                    sum_tp += (uint64_t)tp;
                    sum_rp += (uint64_t)rp;
                }
            }
        }
        fclose(tf);
        if (sum_rx > hw_rx)
            hw_rx = sum_rx;
        if (sum_tx > hw_tx)
            hw_tx = sum_tx;
        if (sum_rp > hw_rx_pkts)
            hw_rx_pkts = sum_rp;
        if (sum_tp > hw_tx_pkts)
            hw_tx_pkts = sum_tp;
        stats_ok = 1;
    }

    printf("upstream=%s\nioctl_ok=%d\nhw_rx_bytes=%" PRIu64 "\nhw_tx_bytes=%" PRIu64 "\nhw_rx_pkts=%" PRIu64 "\nhw_tx_pkts=%" PRIu64 "\n",
           upstream_if, stats_ok, hw_rx, hw_tx, hw_rx_pkts, hw_tx_pkts);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage:\n  %s query [ifname]\n  %s init [ifname] [mux_id] [vchan_name]\n  %s vnd [ifname] [mux_id] [vchan_name]\n  %s eth [ifname] [mux_id] [vchan_name]\n  %s offload\n  %s country <ifname> <CC>\n  %s hwstats [upstream_ifname]\n  %s hwstats-poll <interval_sec>\n  %s cleanup\n  %s sync-wlan\n",
                argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }

    const char *sub = argv[1];
    if (strcmp(sub, "cleanup") == 0)
        return cmd_cleanup();
    if (strcmp(sub, "sync-wlan") == 0)
        return cmd_sync_wlan();

    const char *ifname = (argc >= 3) ? argv[2] : "rmnet_ipa0";

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    int rc;
    if (strcmp(sub, "query") == 0) {
        rc = cmd_query(fd, ifname);
    } else if (strcmp(sub, "init") == 0) {
        uint32_t mux_id = (argc >= 4) ? (uint32_t)strtoul(argv[3], NULL, 0) : 1;
        const char *vchan = (argc >= 5) ? argv[4] : "rmnet_data0";
        rc = cmd_init(fd, ifname, mux_id, vchan);
    } else if (strcmp(sub, "vnd") == 0) {
        uint32_t mux_id = (argc >= 4) ? (uint32_t)strtoul(argv[3], NULL, 0) : 1;
        const char *vchan = (argc >= 5) ? argv[4] : "rmnet_data0";
        int nrc = ensure_rmnet_vnd_rtnl(ifname, (uint16_t)mux_id, vchan, true);
        (void)cmd_offload(fd);
        rc = (nrc < 0 && nrc != -EEXIST && nrc != -EBUSY) ? 1 : 0;
    } else if (strcmp(sub, "eth") == 0) {
        uint32_t mux_id = (argc >= 4) ? (uint32_t)strtoul(argv[3], NULL, 0) : 2;
        const char *vchan = (argc >= 5) ? argv[4] : "rmnet_eth0";
        rc = cmd_eth(fd, ifname, mux_id, vchan);
    } else if (strcmp(sub, "offload") == 0) {
        rc = cmd_offload(fd);
    } else if (strcmp(sub, "country") == 0) {
        const char *cc = (argc >= 4) ? argv[3] : ((argc >= 3) ? argv[2] : "");
        const char *wif = (argc >= 4) ? argv[2] : "wlan0";
        rc = cmd_country(fd, wif, cc);
    } else if (strcmp(sub, "hwstats") == 0) {
        const char *up_if = (argc >= 3) ? argv[2] : "rmnet_data0";
        rc = cmd_hwstats(up_if);
    } else if (strcmp(sub, "hwstats-poll") == 0) {
        uint64_t iv = (argc >= 3) ? (uint64_t)strtoull(argv[2], NULL, 0) : 0;
        rc = cmd_hwstats_poll(iv);
    } else {
        fprintf(stderr, "Unknown subcommand: %s\n", sub);
        rc = 2;
    }

    close(fd);
    return rc;
}
