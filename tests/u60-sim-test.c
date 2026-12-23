// SPDX-License-Identifier: GPL-3.0-or-later
/* Offline on Linux: cc -D_GNU_SOURCE -std=c11 -O2 tests/u60-sim-test.c -o /tmp/u60-sim-test && /tmp/u60-sim-test */
#include <sys/socket.h>
#include <poll.h>
#undef NDEBUG
#include <assert.h>
#define sendto mock_sendto
#define recvfrom mock_recvfrom
#define poll mock_poll
#define main u60_sim_main
static ssize_t mock_sendto(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
static ssize_t mock_recvfrom(int, void *, size_t, int, struct sockaddr *, socklen_t *);
static int mock_poll(struct pollfd *, nfds_t, int);
#include "../src/u60-sim.c"
#undef main

/* Two present cards, one USIM each, independent synthetic AIDs. */
static unsigned char cards[] = {
    0,0, 255,255, 255,255, 255,255, 2,
    1,0,0,0,0,1, 2,7,0,0,0,0,3, 0xa0,0,1, 0,0,0,0,0,0,0,
    1,0,0,0,0,1, 2,7,0,0,0,0,3, 0xa0,0,2, 0,0,0,0,0,0,0
};
static unsigned char reply[128];
static size_t reply_len;
static int changes[8], count, reject_activation;

static ssize_t mock_sendto(int fd, const void *data, size_t len, int flags, const struct sockaddr *dst, socklen_t dstlen)
{
    (void)fd; (void)flags; (void)dst; (void)dstlen;
    const uint8_t *p = data;
    assert(len >= 7 && p[0] == 0 && le16(p+5) == len-7);
    memcpy(reply,p,7); reply[0] = 2;
    memcpy(reply+7,(uint8_t[]){2,4,0,0,0,0,0},7);
    reply_len = 14;
    if (le16(p+3) == GET_CARD_STATUS) {
        assert(len == 7);
        reply[14] = 0x10; put16(reply+15,sizeof(cards));
        memcpy(reply+17,cards,sizeof(cards)); reply_len = 17+sizeof(cards);
    } else {
        assert(le16(p+3) == CHANGE_PROVISIONING && len >= 12);
        assert(p[7]==1 && le16(p+8)==2 && (p[10]==0 || p[10]==2));
        unsigned slot=p[10]/2, act=p[11];
        assert(act<=1 && count<8);
        changes[count++]=(int)(slot*2+act);
        if (act) {
            assert(len==20 && p[12]==0x10 && le16(p+13)==5 && p[15]==slot+1 && p[16]==3);
            assert(p[17]==0xa0 && p[18]==0 && p[19]==slot+1);
        } else assert(len==12);
        if (act && reject_activation) { reject_activation=0; reply[10]=1; reply[12]=3; }
        else put16(cards+slot*4,act ? slot<<8 : UNASSIGNED);
    }
    put16(reply+5,reply_len-7);
    return (ssize_t)len;
}
static ssize_t mock_recvfrom(int fd, void *data, size_t len, int flags, struct sockaddr *from, socklen_t *fromlen)
{
    (void)fd; (void)flags;
    assert(*fromlen==sizeof(struct sockaddr_qrtr) && len>=reply_len);
    *(struct sockaddr_qrtr *)from=(struct sockaddr_qrtr){.sq_node=3,.sq_port=42};
    memcpy(data,reply,reply_len); return (ssize_t)reply_len;
}
static int mock_poll(struct pollfd *p, nfds_t n, int t) { (void)p; (void)n; (void)t; return 1; }

static void check_wds(const char *data, const char *expected)
{
    FILE *fp = tmpfile();
    assert(fp && fputs(data, fp) >= 0);
    rewind(fp);
    const char *slot = wds_card(fp);
    assert(expected ? slot && !strcmp(slot, expected) : !slot);
    fclose(fp);
}

int main(void)
{
    check_wds("WDS_SUBSCRIPTION=2\n", NULL);
    check_wds("WDS_SUBSCRIPTION=1\nREADY=0\n", NULL);
    check_wds("WDS_SUBSCRIPTION=1\nREADY=1\n", "external");
    check_wds("WDS_SUBSCRIPTION=2\nPDH4=64\nREADY=1\n", "internal");
    check_wds("WDS_SUBSCRIPTION=0\nREADY=1\n", "unknown");
    check_wds("WDS_SUBSCRIPTION=20\nREADY=1\n", "unknown");
    check_wds("WDS_SUBSCRIPTION=1\nWDS_SUBSCRIPTION=2\nREADY=1\n", "unknown");
    check_wds("READY=1\n", "unknown");
    struct modem m = {.fd=5,.addr={.sq_node=3,.sq_port=42}};
    struct status s;
    assert(!request(&m,GET_CARD_STATUS,NULL,0,&s));
    assert(!strcmp(state(&s),"external") && s.chosen[INTERNAL].valid && s.chosen[EXTERNAL].valid);
    assert(!select_slot(&m,&s,INTERNAL) && count==2 && changes[0]==0 && changes[1]==3);
    assert(!select_slot(&m,&s,INTERNAL) && count==2);
    count=0; reject_activation=1;
    assert(select_slot(&m,&s,EXTERNAL) && !strcmp(state(&s),"internal"));
    assert(count==3 && changes[0]==2 && changes[1]==1 && changes[2]==3);
    count=0;
    assert(!select_slot(&m,&s,EXTERNAL) && count==2 && changes[0]==2 && changes[1]==1);
    put16(cards+4,256); count=0;
    assert(!request(&m,GET_CARD_STATUS,NULL,0,&s) && !strcmp(state(&s),"both"));
    assert(!select_slot(&m,&s,EXTERNAL) && count==1 && changes[0]==2);
    cards[32]=0; count=0; /* Absent internal card */
    assert(!request(&m,GET_CARD_STATUS,NULL,0,&s) && !s.chosen[INTERNAL].valid);
    assert(select_slot(&m,&s,INTERNAL) && !count);
    put16(cards,256);
    assert(!request(&m,GET_CARD_STATUS,NULL,0,&s) && !strcmp(state(&s),"unknown"));
    for (size_t i=0;i<sizeof(cards);++i) assert(!parse_status((struct bytes){cards,i},&s));
    puts("offline UIM fixtures passed");
    return 0;
}
