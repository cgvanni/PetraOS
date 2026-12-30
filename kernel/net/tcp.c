/* tcp.c -- TCP (RFC 9293) for the stack in net.c.
 *
 * Implemented: active and passive open with a listen queue, the full state
 * machine including simultaneous open and close, RST and SYN handling with
 * the sequence checks of RFC 5961 (challenge ACKs), random initial sequence
 * numbers, MSS and window-scale options, retransmission timer with RTT
 * estimation and exponential back-off (RFC 6298), fast retransmit and
 * NewReno (RFC 5681, 6582), delayed ACK, Nagle's algorithm (off with
 * TCP_NODELAY), sender and receiver silly-window avoidance, zero-window
 * probes, an out-of-order queue of up to MAX_TCP_OOO ranges (stored in
 * place in the receive buffer) with SACK blocks (RFC 2018), keep-alive,
 * half-close, TIME-WAIT.
 * Not implemented: sender SACK scoreboard, timestamps, ECN, urgent data,
 * path MTU discovery.
 *
 * Buffers: the send queue (sq) holds the bytes from SND.UNA on, sent or
 * not; the receive queue (rq) holds the bytes from the oldest unread one up
 * to RCV.NXT, and out-of-order data at its place behind them. A socket
 * without SO_RCVBUF / SO_SNDBUF starts with SOCKBUF_DEFAULT bytes each and
 * TCP doubles them up to SOCKBUF_MAX (auto-tuning, as Windows and Linux
 * do): rq when the program read at least half of rq per round-trip time
 * (the window limits the transfer), sq to twice the bytes the windows let
 * be in flight. Both stop at half of the unused socket page budget.
 *
 * A segment that the device's full transmit queue refuses (NE_TXFULL) is
 * not counted as sent: tcp_timer sends it on its next run.
 *
 * A connection belongs to a socket (Tcb.sock), or to a listener until it is
 * accepted (Tcb.parent), or to nobody after the socket was closed: then it
 * finishes sending, closes with FIN and is freed (orphan).
 */
#include "net_int.h"

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

#define RTO_INIT_US     (1000000ull) /* RFC 6298 initial RTO */
#define RTO_MIN_US      (200000ull) /* lower bound (RFC 6298 says 1 s; Linux and Windows use less) */
#define RTO_MAX_US      (60000000ull)
#define DELACK_US       (40000ull)    /* delayed ACK at most this long */
#define MSL_US          (30000000ull) /* TIME-WAIT lasts 2 MSL */
#define FIN_WAIT2_US    (60000000ull) /* orphan in FIN-WAIT-2 */
#define ORPHAN_IDLE_US  (60000000ull) /* orphan without acknowledged progress */
#define SYN_RETRIES     3             /* connect: about 15 s with RTO 1, 2, 4, 8 s */
#define DATA_RETRIES    8             /* then the connection is aborted */
#define PROBE_RETRIES   8             /* unanswered zero-window probes */
#define WS_SHIFT        9             /* our window scale: 65535 << 9 > SOCKBUF_MAX */
#define CWND_MAX        (4u * 1024 * 1024)
#define TXWAIT_US       (1000000ull / HZ) /* retry a segment the full transmit queue refused */
#define CHALLENGE_PER_S 100
#define OOW_ACK_US      (500000ull) /* ACKs to unacceptable segments: one per 500 ms per connection */
#define OOW_PROBE_US    (200000ull) /* answers to probes (RCV.NXT - 1): one per 200 ms */

#define SEQ_LT(a, b)  ((i32)((u32)(a) - (u32)(b)) < 0)
#define SEQ_LEQ(a, b) ((i32)((u32)(a) - (u32)(b)) <= 0)
#define SEQ_GT(a, b)  ((i32)((u32)(a) - (u32)(b)) > 0)
#define SEQ_GEQ(a, b) ((i32)((u32)(a) - (u32)(b)) >= 0)

enum {
    TS_FREE,
    TS_CLOSED,
    TS_LISTEN,
    TS_SYN_SENT,
    TS_SYN_RCVD,
    TS_ESTABLISHED,
    TS_FIN_WAIT_1,
    TS_FIN_WAIT_2,
    TS_CLOSE_WAIT,
    TS_CLOSING,
    TS_LAST_ACK,
    TS_TIME_WAIT
};

typedef struct Tcb {
    u8 state;
    u8 nodelay, keepalive, ttl;
    u8 ws_ok, snd_ws, rcv_ws; /* window scaling agreed; shifts of the peer's / our window */
    u8 sack_ok;               /* peer sent SACK-Permitted in SYN */
    u8 quickack;              /* remaining immediate ACKs before delayed ACK applies */
    u8 was_est;               /* reached ESTABLISHED once */
    u8 fin_queued;            /* send FIN after the queued data */
    u8 fin_rcvd;
    u8 ooo_fin; /* a FIN beyond a hole: at ooo_fin_seq */
    u8 in_recovery;
    u8 rd_shut; /* shutdown(SD_RECEIVE): arriving data resets */
    u8 rtt_on;
    u8 rcv_auto, snd_auto; /* rq.cap / sq.cap are auto-tuned */
    u8 txwait;             /* tcp_output stopped at a full transmit queue */
    int sock;              /* socket id, -1 = none */
    int parent;            /* listener's index while not accepted, -1 = none */
    u32 lip, rip;
    u16 lport, rport;
    u32 iss, irs;
    u32 snd_una, snd_nxt, snd_max; /* snd_max: highest sequence number sent + 1 */
    u32 snd_wnd, max_snd_wnd, snd_wl1, snd_wl2;
    u32 rcv_nxt, rcv_adv; /* rcv_adv: right edge of the advertised window */
    u32 mss;              /* bytes of data per segment we send */
    u32 cwnd, ssthresh, recover, dupacks;
    u64 srtt, rttvar, rto; /* us */
    u32 rtt_seq;
    u64 rtt_t;
    u32 backoff;     /* consecutive retransmission timeouts */
    u32 probes;      /* zero-window or keep-alive probes unanswered */
    u32 rcv_unacked; /* segments received since our last ACK */
    u32 rs_copied;   /* bytes read by the program since rs_t (auto-tuning) */
    u64 rs_t;
    u32 backlog;                                        /* listener */
    u64 born;                                           /* order of arrival in a listen queue */
    u64 t_rexmit, t_delack, t_persist, t_keep, t_close; /* deadlines (net_now), 0 = off */
    u64 t_oow;                     /* last ACK sent in answer to an unacceptable segment */
    u32 ka_time, ka_intvl, ka_cnt; /* ms, ms, count */
    int err;                       /* why the connection ended (NE_*) */
    int soft_err;                  /* last ICMP error, reported if connect times out */
    u32 nooo;
    u32 ooo_s[MAX_TCP_OOO], ooo_e[MAX_TCP_OOO]; /* received ranges beyond RCV.NXT, sorted */
    u32 ooo_fin_seq;
    ByteQ sq, rq;
} Tcb;

typedef struct Seg {
    u32 src, dst, seq, ack, wnd;
    u16 sport, dport, mss;
    u8 fl, ws, has_ws, has_mss, has_sack;
    const u8 *data;
    u32 dlen;
} Seg;

static Tcb s_tcb[MAX_TCP];
static int s_ntcb;  /* entries from s_ntcb on are free */
static Tcb *s_last; /* the connection tcb_lookup found last */
static u64 s_born;
static u64 s_chal_sec;
static u32 s_chal_n;
/* The segment being sent, at NET_HEADROOM: ip_send builds the IPv4 and
   Ethernet headers in front of it (the loopback MTU is the largest). */
static u8 s_seg[NET_HEADROOM + TCP_HDR + 40 + LOOP_MTU];

static u64 tmin(u64 a, u64 b) { return a < b ? a : b; }

/* ------------------------------------------------------------------ */
/* Table                                                                */
/* ------------------------------------------------------------------ */

void tcp_init(void)
{
    for (int i = 0; i < MAX_TCP; i++) {
        s_tcb[i].state = TS_FREE;
    }
}

static int tix(const Tcb *t) { return (int)(t - s_tcb); }

static void tcb_free(Tcb *t)
{
    bq_release(&t->sq);
    bq_release(&t->rq);
    memset(t, 0, sizeof *t);
    t->state = TS_FREE;
    t->sock = t->parent = -1;
    while (s_ntcb && s_tcb[s_ntcb - 1].state == TS_FREE) {
        s_ntcb--;
    }
}

/* A free entry, else the TIME-WAIT connection that ends first. */
static Tcb *tcb_alloc(void)
{
    Tcb *tw = NULL;
    for (int i = 0; i < MAX_TCP; i++) {
        Tcb *t = &s_tcb[i];
        if (t->state == TS_FREE) {
            tcb_free(t);

            if (i >= s_ntcb) {
                s_ntcb = i + 1;
            }

            return t;
        }

        if (t->state == TS_TIME_WAIT && t->sock < 0 && (!tw || t->t_close < tw->t_close)) {
            tw = t;
        }
    }

    if (tw) {
        tcb_free(tw);

        if (tix(tw) >= s_ntcb) {
            s_ntcb = tix(tw) + 1;
        }

        return tw;
    }

    {
        static u64 last;

        u64 now = net_now();
        if (!last || now - last > 10000000ull) {
            last = now ? now : 1;
            kprintf("net: TCP connection table full (%u entries)\n", MAX_TCP);
        }
    }
    return NULL;
}

int tcp_port_used(u32 ip, u16 port)
{
    for (int i = 0; i < s_ntcb; i++) {
        Tcb *t = &s_tcb[i];
        if (t->state != TS_FREE && t->lport == port && (!ip || !t->lip || t->lip == ip)) {
            return 1;
        }
    }
    return 0;
}

static int tcb_is(const Tcb *t, u32 lip, u16 lport, u32 rip, u16 rport)
{
    return t->state > TS_LISTEN && t->lport == lport && t->rport == rport && t->lip == lip &&
           t->rip == rip;
}

static Tcb *tcb_lookup(u32 lip, u16 lport, u32 rip, u16 rport)
{
    if (s_last && tcb_is(s_last, lip, lport, rip, rport)) {
        return s_last;
    }

    for (int i = 0; i < s_ntcb; i++) {
        if (tcb_is(&s_tcb[i], lip, lport, rip, rport)) {
            return s_last = &s_tcb[i];
        }
    }
    return NULL;
}

static Tcb *listener_lookup(u32 lip, u16 lport)
{
    Tcb *any = NULL;
    for (int i = 0; i < s_ntcb; i++) {
        Tcb *t = &s_tcb[i];
        if (t->state != TS_LISTEN || t->lport != lport) {
            continue;
        }

        if (t->lip == lip) {
            return t;
        }

        if (!t->lip) {
            any = t;
        }
    }
    return any;
}

static void tcb_notify(Tcb *t)
{
    if (t->sock >= 0) {
        ns_event(t->sock);
    } else if (t->parent >= 0 && s_tcb[t->parent].sock >= 0) {
        ns_event(s_tcb[t->parent].sock);
    }
}

static int orphan(const Tcb *t) { return t->sock < 0 && t->parent < 0; }

/* ------------------------------------------------------------------ */
/* Output                                                               */
/* ------------------------------------------------------------------ */

/* Window to advertise: the free receive space, but never less than what
   was already offered (no shrinking) and not raised by less than
   min(buffer / 2, MSS) (receiver silly-window avoidance). */
static u32 rcv_window(const Tcb *t)
{
    u32 room = bq_room(&t->rq), left = SEQ_GT(t->rcv_adv, t->rcv_nxt) ? t->rcv_adv - t->rcv_nxt : 0;

    u32 step = t->rq.cap / 2 < t->mss ? t->rq.cap / 2 : t->mss;
    if (room <= left || room - left < step) {
        return left;
    }

    return room;
}

/* Build and send one segment: seq, flags, n bytes of the send queue from
   offset doff. SYN segments carry the MSS and window-scale options. The
   data is copied once, into s_seg, and summed while it is in the cache.
   Returns ip_send's result. */
static int tcp_xmit(Tcb *t, u32 seq, u8 fl, u32 doff, u32 n)
{
    u8 *h = s_seg + NET_HEADROOM;
    u32 hl = TCP_HDR, win, src = t->lip, sum;
    int r;

    if (fl & TH_SYN) {
        u32 mtu, mss;

        if (ip_route(t->rip, &src, &mtu)) {
            mtu = ETH_MTU;
        }

        mss = mtu - IP_HDR - TCP_HDR;
        h[20] = 2; /* MSS */
        h[21] = 4;
        wr16(h + 22, mss);
        h[24] = 1; /* NOP, window scale */
        h[25] = 3;
        h[26] = 3;
        h[27] = WS_SHIFT;
        h[28] = 1; /* NOP, NOP, SACK-Permitted (RFC 2018) */
        h[29] = 1;
        h[30] = 4;
        h[31] = 2;
        hl = 32;
        win = bq_room(&t->rq) < 65535 ? bq_room(&t->rq) : 65535;
        t->rcv_adv = t->rcv_nxt + win;
    } else {
        u32 sh = t->ws_ok ? t->rcv_ws : 0, w = rcv_window(t);
        u32 left = SEQ_GT(t->rcv_adv, t->rcv_nxt) ? t->rcv_adv - t->rcv_nxt : 0;

        win = w >> sh;
        if ((win << sh) < left) {
            win = (left + (1u << sh) - 1) >> sh; /* scaling must not shrink it */
        }

        if (win > 65535) {
            win = 65535;
        }

        if (SEQ_GT(t->rcv_nxt + (win << sh), t->rcv_adv)) {
            t->rcv_adv = t->rcv_nxt + (win << sh);
        }

        if (!n && (fl & TH_ACK) && t->sack_ok && t->nooo) {
            u32 nb = t->nooo < 3 ? t->nooo : 3;
            h[20] = 1; /* NOP, NOP, SACK */
            h[21] = 1;
            h[22] = 5;
            h[23] = (u8)(2 + 8 * nb);
            for (u32 k = 0; k < nb; k++) {
                wr32(h + 24 + 8 * k, t->ooo_s[k]);
                wr32(h + 28 + 8 * k, t->ooo_e[k]);
            }
            hl = 24 + 8 * nb;
        }
    }

    wr16(h, t->lport);
    wr16(h + 2, t->rport);
    wr32(h + 4, seq);
    wr32(h + 8, (fl & TH_ACK) ? t->rcv_nxt : 0);
    h[12] = (u8)(hl / 4 << 4);
    h[13] = fl;
    wr16(h + 14, win);
    wr16(h + 16, 0);
    wr16(h + 18, 0);
    sum = cs_add(cs_pseudo(t->lip, t->rip, IPPROTO_TCP, hl + n), h, hl);

    if (n) {
        sum += bq_get_cs(&t->sq, doff, h + hl, n); /* hl is even: no byte swap */
    }

    wr16(h + 16, cs_fold(sum));

    r = ip_send(t->lip, t->rip, IPPROTO_TCP, t->ttl, h, hl + n, IPF_ROOM);
    if (r == NE_TXFULL) {
        t->txwait = 1;
        return r;
    }

    if (fl & TH_ACK) {
        t->t_delack = 0;
        t->rcv_unacked = 0;
    }

    if (fl & TH_RST) {
        g_nc.tcp_reset_sent++;
    }

    g_nc.tcp_out++;
    return r;
}

static void tcp_send_ack(Tcb *t) { tcp_xmit(t, t->snd_nxt, TH_ACK, 0, 0); }

/* May an ACK answer an unacceptable segment now? Two stacks that disagree
   about the sequence numbers (one accepted forged data) would otherwise
   answer each other's ACKs for ever (an ACK storm, RFC 5961 10). Segments
   with data are not limited: they are not part of such a loop. */
static int oow_ok(Tcb *t, u64 min_us)
{
    u64 now = net_now();
    if (t->t_oow && now - t->t_oow < min_us) {
        return 0;
    }

    t->t_oow = now ? now : 1;
    return 1;
}

static void challenge_ack(Tcb *t)
{
    u64 sec = net_now() / 1000000;

    if (!oow_ok(t, OOW_ACK_US)) {
        return;
    }

    if (sec != s_chal_sec) {
        s_chal_sec = sec;
        s_chal_n = 0;
    }

    if (++s_chal_n > CHALLENGE_PER_S) {
        return;
    }

    g_nc.tcp_challenge_ack++;
    tcp_send_ack(t);
}

/* RST in answer to a segment that has no connection (RFC 9293 3.10.7.1). */
static void tcp_rst_reply(const Seg *g)
{
    u8 h[TCP_HDR];
    u32 seglen = g->dlen + !!(g->fl & TH_SYN) + !!(g->fl & TH_FIN);

    if (g->fl & TH_RST) {
        return;
    }

    memset(h, 0, sizeof h);
    wr16(h, g->dport);
    wr16(h + 2, g->sport);

    if (g->fl & TH_ACK) {
        wr32(h + 4, g->ack);
        h[13] = TH_RST;
    } else {
        wr32(h + 8, g->seq + seglen);
        h[13] = TH_RST | TH_ACK;
    }

    h[12] = TCP_HDR / 4 << 4;
    wr16(h + 16, cs_fold(cs_add(cs_pseudo(g->dst, g->src, IPPROTO_TCP, TCP_HDR), h, TCP_HDR)));
    g_nc.tcp_reset_sent++;
    g_nc.tcp_out++;
    ip_send(g->dst, g->src, IPPROTO_TCP, DEFAULT_TTL, h, TCP_HDR, 0);
}

static int fin_sent(const Tcb *t)
{
    return t->fin_queued && SEQ_GT(t->snd_max, t->snd_una + t->sq.len);
}

static void arm_rexmit(Tcb *t)
{
    if (!t->t_rexmit) {
        t->t_rexmit = net_now() + t->rto;
    }
}

/* Send what the windows and Nagle allow; FIN after the last byte. */
static void tcp_output(Tcb *t)
{
    if (t->state != TS_ESTABLISHED && t->state != TS_CLOSE_WAIT && t->state != TS_FIN_WAIT_1 &&
        t->state != TS_CLOSING && t->state != TS_LAST_ACK) {
        return;
    }

    net_tx_begin();
    for (;;) {
        u32 off = t->snd_nxt - t->snd_una;
        u32 avail = t->sq.len > off ? t->sq.len - off : 0;
        u32 flight = t->snd_nxt - t->snd_una;
        u32 wnd = t->snd_wnd < t->cwnd ? t->snd_wnd : t->cwnd;
        u32 usable = wnd > flight ? wnd - flight : 0;
        u32 n = avail < usable ? avail : usable;
        int fin_now;
        u8 fl;

        if (n > t->mss) {
            n = t->mss;
        }

        fin_now = t->fin_queued && off + n == t->sq.len; /* the FIN is the next sequence number */
        if (!n && !fin_now) {
            break;
        }

        if (n && n < t->mss) {
            if (n < avail) {
                if (n < t->max_snd_wnd / 2) {
                    break; /* sender silly-window avoidance */
                }
            } else if (!t->nodelay && flight && !fin_now) {
                break; /* Nagle */
            }
        }

        fl = TH_ACK;

        if (n && n == avail) {
            fl |= TH_PSH;
        }

        if (fin_now) {
            fl |= TH_FIN;
        }

        if (tcp_xmit(t, t->snd_nxt, fl, off, n) == NE_TXFULL) {
            break; /* tcp_timer sends it */
        }

        if (n && !t->rtt_on && SEQ_GEQ(t->snd_nxt, t->snd_max)) {
            t->rtt_on = 1;
            t->rtt_seq = t->snd_nxt;
            t->rtt_t = net_now();
        }

        if (SEQ_LT(t->snd_nxt, t->snd_max)) {
            g_nc.tcp_rexmit++;
        }

        t->snd_nxt += n + (fin_now ? 1 : 0);

        if (SEQ_GT(t->snd_nxt, t->snd_max)) {
            t->snd_max = t->snd_nxt;
        }

        arm_rexmit(t);

        if (fin_now) {
            break;
        }
    }
    net_tx_end();

    /* Data waits and nothing is in flight: only a probe can move it. */
    if (t->snd_nxt == t->snd_una && t->sq.len > t->snd_nxt - t->snd_una && !t->t_persist &&
        !t->t_rexmit && !t->txwait) {
        t->t_persist = net_now() + tmin(t->rto << (t->probes < 6 ? t->probes : 6), RTO_MAX_US);
    }
}

/* Send one segment again from SND.UNA (fast retransmit, partial ACK). */
static void tcp_resend_una(Tcb *t)
{
    u32 n = t->sq.len < t->mss ? t->sq.len : t->mss, out = t->snd_max - t->snd_una;
    u8 fl = TH_ACK;

    if (n > out) {
        n = out;
    }

    if (fin_sent(t) && n == t->sq.len) {
        fl |= TH_FIN;
    }

    if (!n && !(fl & TH_FIN)) {
        return;
    }

    t->rtt_on = 0; /* Karn: no sample from a retransmitted segment */

    if (tcp_xmit(t, t->snd_una, fl, 0, n) == NE_TXFULL) {
        return; /* the retransmission timer sends it */
    }

    g_nc.tcp_rexmit++;

    if (SEQ_LT(t->snd_nxt, t->snd_una + n + !!(fl & TH_FIN))) {
        t->snd_nxt = t->snd_una + n + !!(fl & TH_FIN);
    }
}

/* The first SYN (or SYN-ACK) is timed: the handshake gives the first RTT
   sample unless it had to be sent again (Karn). */
static void tcp_send_syn(Tcb *t)
{
    u64 now = net_now();
    tcp_xmit(t, t->iss, t->state == TS_SYN_RCVD ? TH_SYN | TH_ACK : TH_SYN, 0, 0);
    t->t_rexmit = now + t->rto;
    t->rtt_on = !t->backoff;
    t->rtt_t = now;
}

/* ------------------------------------------------------------------ */
/* Ending connections                                                   */
/* ------------------------------------------------------------------ */

/* The connection is over (err = NE_* or 0): unsent data is discarded, and
   with an error also unread data; the socket sees the error; without a
   socket the entry is freed. */
static void tcp_drop(Tcb *t, int err)
{
    if (!t->err) {
        t->err = err;
    }

    if (err && t->sock >= 0) {
        g_ns[t->sock].err = err; /* SO_ERROR */
    }

    bq_release(&t->sq);

    /* After an orderly end (err 0) the socket still reads what was received:
       the peer's last ACK can arrive before the application has read it all. */
    if (err || t->sock < 0) {
        bq_release(&t->rq);
    }

    t->nooo = 0;
    t->state = TS_CLOSED;
    t->t_rexmit = t->t_delack = t->t_persist = t->t_keep = t->t_close = 0;
    tcb_notify(t);

    if (t->sock < 0) {
        tcb_free(t);
    }
}

static void tcp_abort(Tcb *t, int err)
{
    if (t->state >= TS_SYN_RCVD && t->state != TS_TIME_WAIT) {
        tcp_xmit(t, t->snd_nxt, TH_RST | TH_ACK, 0, 0);
    }

    tcp_drop(t, err);
}

static void enter_time_wait(Tcb *t)
{
    t->state = TS_TIME_WAIT;
    t->t_rexmit = t->t_persist = t->t_keep = 0;
    t->t_close = net_now() + 2 * MSL_US;
    bq_release(&t->sq);

    if (t->sock < 0) {
        bq_release(&t->rq);
    }

    tcb_notify(t);
}

/* Our FIN has been acknowledged in state FIN-WAIT-1, CLOSING or LAST-ACK.
   Returns 0 if t was freed. */
static int fin_acked(Tcb *t)
{
    if (t->state == TS_FIN_WAIT_1) {
        t->state = TS_FIN_WAIT_2;
        bq_release(&t->sq);

        if (orphan(t)) {
            t->t_close = net_now() + FIN_WAIT2_US;
        }

        tcb_notify(t);
    } else if (t->state == TS_CLOSING) {
        enter_time_wait(t);
    } else if (t->state == TS_LAST_ACK) {
        tcp_drop(t, 0);
        return t->state != TS_FREE;
    }

    return 1;
}

/* ------------------------------------------------------------------ */
/* Input                                                                */
/* ------------------------------------------------------------------ */

/* RTO = SRTT + max(G, 4 RTTVAR), clamped (RFC 6298 2.3). */
static void rto_set(Tcb *t)
{
    u64 v = 4 * t->rttvar;
    if (v < 1000000ull / HZ) {
        v = 1000000ull / HZ; /* clock granularity */
    }

    t->rto = t->srtt + v;
    if (t->rto < RTO_MIN_US) {
        t->rto = RTO_MIN_US;
    }

    if (t->rto > RTO_MAX_US) {
        t->rto = RTO_MAX_US;
    }
}

static void rtt_sample(Tcb *t, u64 r)
{
    if (!r) {
        r = 1;
    }

    if (!t->srtt) {
        t->srtt = r;
        t->rttvar = r / 2;
    } else {
        u64 d = r > t->srtt ? r - t->srtt : t->srtt - r;
        t->rttvar = (3 * t->rttvar + d) / 4;
        t->srtt = (7 * t->srtt + r) / 8;
    }

    rto_set(t);
}

static void cc_init(Tcb *t)
{
    u32 iw = 2 * t->mss > 14600 ? 2 * t->mss : 14600; /* RFC 6928: min(10*MSS, max(2*MSS, 14600)) */
    if (iw > 10 * t->mss) {
        iw = 10 * t->mss;
    }

    t->cwnd = iw;
    t->ssthresh = CWND_MAX;
    t->recover = t->iss;
}

/* sq auto-tuning: room for twice the bytes the windows let be in flight,
   so the program refills sq while those are being acknowledged. sq pages
   are allocated only for data the program sends. */
static void snd_autotune(Tcb *t)
{
    u32 w = t->snd_wnd < t->cwnd ? t->snd_wnd : t->cwnd, want;
    if (!t->snd_auto || w <= t->sq.cap / 2 || t->sq.cap >= SOCKBUF_MAX) {
        return;
    }

    want = w >= SOCKBUF_MAX / 2 ? SOCKBUF_MAX : 2 * w;
    if ((want - t->sq.cap) / 4096 < bq_spare_pages()) {
        t->sq.cap = want;
    }
}

/* rq auto-tuning, after the program read n bytes: double rq when the
   program read at least half of it per round-trip time. Then the window
   limits the transfer, not the program or the path. A program that reads
   slowly never reaches that rate. */
static void rcv_autotune(Tcb *t, u32 n)
{
    u64 now, el;

    if (!t->rcv_auto || !t->ws_ok || !t->srtt) {
        return;
    }

    t->rs_copied += n;
    now = net_now();

    el = now - t->rs_t;
    if (el < t->srtt) {
        return;
    }

    if ((u64)t->rs_copied * t->srtt >= (u64)(t->rq.cap / 2) * el && t->rq.cap < SOCKBUF_MAX &&
        t->rq.cap / 4096 < bq_spare_pages()) {
        t->rq.cap = t->rq.cap >= SOCKBUF_MAX / 2 ? SOCKBUF_MAX : 2 * t->rq.cap;
    }

    t->rs_copied = 0;
    t->rs_t = now;
}

/* wnd: the peer's window in bytes (a SYN's window is not scaled). */
static void established(Tcb *t, const Seg *g, u32 wnd)
{
    t->state = TS_ESTABLISHED;
    t->was_est = 1;

    t->snd_una = g->ack;
    if (SEQ_LT(t->snd_nxt, t->snd_una)) {
        t->snd_nxt = t->snd_una;
    }

    t->snd_wnd = wnd;
    t->max_snd_wnd = t->snd_wnd;
    t->snd_wl1 = g->seq;
    t->snd_wl2 = g->ack;
    t->t_rexmit = 0;

    if (t->rtt_on && !t->backoff) {
        rtt_sample(t, net_now() - t->rtt_t);
    }

    t->rtt_on = 0;
    t->backoff = 0;
    t->quickack = 8;
    cc_init(t);

    if (t->keepalive) {
        t->t_keep = net_now() + (u64)t->ka_time * US_PER_MS;
    }
}

/* Options of a SYN: MSS and window scale. */
static void syn_options(Tcb *t, const Seg *g)
{
    u32 mtu, src;
    u32 ours = ip_route(t->rip, &src, &mtu) ? TCP_MSS_DEFAULT : mtu - IP_HDR - TCP_HDR;
    u32 peer = g->has_mss ? g->mss : TCP_MSS_DEFAULT;

    t->mss = peer < ours ? peer : ours;
    if (t->mss < 64) {
        t->mss = 64;
    }

    t->ws_ok = g->has_ws;
    t->snd_ws = g->has_ws ? (g->ws > 14 ? 14 : g->ws) : 0;
    t->rcv_ws = g->has_ws ? WS_SHIFT : 0;
    t->sack_ok = g->has_sack;
}

/* A new SYN for a listener: a child in SYN-RECEIVED, or RST if the
   listen queue is full (as Windows does). */
static void listen_input(Tcb *l, const Seg *g)
{
    Tcb *c;
    u32 n = 0;
    NSock *ls;

    if (g->fl & TH_RST) {
        return;
    }

    if (g->fl & TH_ACK) {
        tcp_rst_reply(g);
        return;
    }

    if (!(g->fl & TH_SYN) || (g->fl & TH_FIN)) {
        DROP(DR_TCP_BAD);
        return;
    }

    for (int i = 0; i < s_ntcb; i++) {
        if (s_tcb[i].state != TS_FREE && s_tcb[i].parent == tix(l)) {
            n++;
        }
    }

    if (n >= l->backlog || !(c = tcb_alloc())) {
        tcp_rst_reply(g);
        return;
    }

    ls = ns_get(l->sock);
    c->state = TS_SYN_RCVD;
    c->sock = -1;
    c->parent = tix(l);
    c->born = ++s_born;
    c->lip = g->dst;
    c->lport = g->dport;
    c->rip = g->src;
    c->rport = g->sport;
    c->irs = g->seq;
    c->rcv_nxt = g->seq + 1;
    c->iss = net_rand();
    c->snd_una = c->iss;
    c->snd_nxt = c->snd_max = c->iss + 1;
    c->rto = RTO_INIT_US;
    c->ttl = ls ? ls->ttl : DEFAULT_TTL;
    c->nodelay = ls ? ls->nodelay : 0;
    c->keepalive = ls ? ls->keepalive : 0;
    c->ka_time = ls ? ls->ka_time : 7200000;
    c->ka_intvl = ls ? ls->ka_intvl : 1000;
    c->ka_cnt = ls ? ls->ka_cnt : 10;
    c->rq.cap = ls ? ls->rcvbuf : SOCKBUF_DEFAULT;
    c->sq.cap = ls ? ls->sndbuf : SOCKBUF_DEFAULT;
    c->rcv_auto = !ls || !ls->rcvbuf_set;
    c->snd_auto = !ls || !ls->sndbuf_set;
    syn_options(c, g);
    c->snd_wnd = g->wnd; /* never scaled in a SYN */
    c->max_snd_wnd = c->snd_wnd;
    tcp_send_syn(c);
}

static void syn_sent_input(Tcb *t, const Seg *g)
{
    if ((g->fl & TH_ACK) && (SEQ_LEQ(g->ack, t->iss) || SEQ_GT(g->ack, t->snd_max))) {
        if (!(g->fl & TH_RST)) {
            tcp_rst_reply(g);
        }

        DROP(DR_TCP_OOW);
        return;
    }

    if (g->fl & TH_RST) {
        if (g->fl & TH_ACK) {
            tcp_drop(t, NE_CONNREFUSED);
        } else {
            DROP(DR_TCP_RST_BAD);
        }

        return;
    }

    if (!(g->fl & TH_SYN)) {
        return;
    }

    t->irs = g->seq;
    t->rcv_nxt = g->seq + 1;
    t->rcv_adv =
        t->rcv_nxt + (bq_room(&t->rq) < 65535 ? bq_room(&t->rq) : 65535); /* our SYN's window */
    syn_options(t, g);

    if (g->fl & TH_ACK) {
        established(t, g, g->wnd);
        g_nc.tcp_conn_open++;
        tcp_send_ack(t);
        tcb_notify(t);
        tcp_output(t);
    } else { /* simultaneous open */
        t->state = TS_SYN_RCVD;
        t->snd_wnd = g->wnd;
        tcp_send_syn(t);
    }
}

static void ooo_add(Tcb *t, u32 s, u32 e)
{
    u32 i = 0, j;
    while (i < t->nooo && SEQ_LT(t->ooo_e[i], s)) {
        i++;
    }
    /* ranges i.. that touch [s, e) are merged into one */
    j = i;
    while (j < t->nooo && SEQ_LEQ(t->ooo_s[j], e)) {
        if (SEQ_LT(t->ooo_s[j], s)) {
            s = t->ooo_s[j];
        }

        if (SEQ_GT(t->ooo_e[j], e)) {
            e = t->ooo_e[j];
        }

        j++;
    }

    if (j == i && t->nooo == MAX_TCP_OOO) {
        DROP(DR_TCP_OOO_FULL);
        return;
    }

    if (j > i + 1) {
        memmove(&t->ooo_s[i + 1], &t->ooo_s[j], (t->nooo - j) * sizeof(u32));
        memmove(&t->ooo_e[i + 1], &t->ooo_e[j], (t->nooo - j) * sizeof(u32));
        t->nooo -= j - i - 1;
    } else if (j == i) {
        memmove(&t->ooo_s[i + 1], &t->ooo_s[i], (t->nooo - i) * sizeof(u32));
        memmove(&t->ooo_e[i + 1], &t->ooo_e[i], (t->nooo - i) * sizeof(u32));
        t->nooo++;
    }

    t->ooo_s[i] = s;
    t->ooo_e[i] = e;
}

static void ack_soon(Tcb *t)
{
    if (t->quickack) {
        t->quickack--;
        tcp_send_ack(t);
        return;
    }

    if (++t->rcv_unacked >= 2) {
        tcp_send_ack(t);
    } else if (!t->t_delack) {
        t->t_delack = net_now() + DELACK_US;
    }
}

/* Data and FIN of an acceptable segment (states ESTABLISHED, FIN-WAIT-1/2).
   Returns 0 if t was freed. */
static int tcp_text(Tcb *t, const Seg *g)
{
    u32 seq = g->seq, n = g->dlen, room, len0 = t->rq.len;
    const u8 *d = g->data;
    int fin = (g->fl & TH_FIN) != 0, filled = 0;

    if (t->state != TS_ESTABLISHED && t->state != TS_FIN_WAIT_1 && t->state != TS_FIN_WAIT_2) {
        if (fin || n) {
            tcp_send_ack(t); /* a retransmitted FIN */
        }

        if (t->state == TS_TIME_WAIT && fin) {
            t->t_close = net_now() + 2 * MSL_US;
        }

        return 1;
    }

    if (SEQ_LT(seq, t->rcv_nxt)) {
        u32 cut = t->rcv_nxt - seq;
        if (cut > n) { /* everything is old, also the FIN */
            tcp_send_ack(t);
            return 1;
        }

        d += cut;
        n -= cut;
        seq = t->rcv_nxt;
    }

    room = bq_room(&t->rq);
    if (SEQ_GT(seq + n, t->rcv_nxt + room)) {
        u32 keep = SEQ_GT(t->rcv_nxt + room, seq) ? t->rcv_nxt + room - seq : 0;
        if (keep < n) {
            n = keep;
            fin = 0;
            DROP(DR_TCP_RCVBUF);
        }
    }

    if (n && (orphan(t) || t->rd_shut)) { /* nobody will read it: reset (RFC 2525 2.17) */
        tcp_abort(t, NE_CONNABORTED);
        return 0;
    }

    if (seq != t->rcv_nxt) { /* out of order */
        if (n && bq_put(&t->rq, t->rq.len + (seq - t->rcv_nxt), d, n)) {
            ooo_add(t, seq, seq + n);
        }

        if (fin) {
            t->ooo_fin = 1;
            t->ooo_fin_seq = seq + n;
        }

        tcp_send_ack(t); /* duplicate ACK at once */
        return 1;
    }

    if (n) {
        if (!bq_put(&t->rq, t->rq.len, d, n)) {
            tcp_send_ack(t);
            return 1;
        }

        t->rq.len += n;
        t->rcv_nxt += n;
    }

    while (t->nooo && SEQ_LEQ(t->ooo_s[0], t->rcv_nxt)) {
        if (SEQ_GT(t->ooo_e[0], t->rcv_nxt)) {
            t->rq.len += t->ooo_e[0] - t->rcv_nxt;
            t->rcv_nxt = t->ooo_e[0];
        }

        memmove(&t->ooo_s[0], &t->ooo_s[1], (t->nooo - 1) * sizeof(u32));
        memmove(&t->ooo_e[0], &t->ooo_e[1], (t->nooo - 1) * sizeof(u32));
        t->nooo--;
        filled = 1;
    }

    if (t->ooo_fin && t->rcv_nxt == t->ooo_fin_seq && !t->nooo) {
        fin = 1;
    }

    if (fin) {
        t->ooo_fin = 0;
        t->rcv_nxt++;
        t->fin_rcvd = 1;

        if (t->state == TS_ESTABLISHED) {
            t->state = TS_CLOSE_WAIT;
        } else if (t->state == TS_FIN_WAIT_1) {
            t->state = TS_CLOSING;
        } else {
            enter_time_wait(t);
        }

        tcp_send_ack(t);
    } else if (n) {
        if (filled || t->nooo) {
            tcp_send_ack(t);
        } else {
            ack_soon(t);
        }
    }

    /* A reader waits only while rq is empty (select and WSAPoll do not
       wait while data is queued; recv re-arms FD_READ itself). */
    if (fin || (!len0 && t->rq.len)) {
        tcb_notify(t);
    }

    return 1;
}

/* The ACK field of an acceptable segment. Returns 0 if t was freed. */
static int tcp_ack(Tcb *t, const Seg *g)
{
    u32 ack = g->ack, old_wnd = t->snd_wnd;
    u64 now = net_now();

    int upd = SEQ_LT(t->snd_wl1, g->seq) || (t->snd_wl1 == g->seq && SEQ_LEQ(t->snd_wl2, ack));
    if (upd) {
        t->snd_wnd = g->wnd << t->snd_ws;
        t->snd_wl1 = g->seq;
        t->snd_wl2 = ack;

        if (t->snd_wnd > t->max_snd_wnd) {
            t->max_snd_wnd = t->snd_wnd;
        }

        if (t->snd_wnd) {
            t->t_persist = 0;
        }
    }

    t->probes = 0;

    if (SEQ_GT(ack, t->snd_una)) {
        u32 acked = ack - t->snd_una, dacked = acked > t->sq.len ? t->sq.len : acked;
        int fin_ack = fin_sent(t) && acked > t->sq.len, was_full = !bq_room(&t->sq);
        u32 flight;
        bq_drop(&t->sq, dacked);

        t->snd_una = ack;
        if (SEQ_LT(t->snd_nxt, t->snd_una)) {
            t->snd_nxt = t->snd_una;
        }

        if (t->rtt_on && SEQ_GT(ack, t->rtt_seq)) {
            rtt_sample(t, now - t->rtt_t);
            t->rtt_on = 0;
        } else if (t->backoff && t->srtt) {
            rto_set(t); /* new data acknowledged: undo the back-off (as lwIP) */
        }

        t->backoff = 0;
        flight = t->snd_max - t->snd_una;

        if (t->in_recovery) {
            if (SEQ_GEQ(ack, t->recover)) { /* full ACK: leave fast recovery */
                u32 c = (flight > t->mss ? flight : t->mss) + t->mss;
                t->cwnd = c < t->ssthresh ? c : t->ssthresh;
                t->in_recovery = 0;
                t->dupacks = 0;
            } else { /* partial ACK: the next hole */
                tcp_resend_una(t);
                t->cwnd = t->cwnd > dacked ? t->cwnd - dacked : 0;

                if (dacked >= t->mss) {
                    t->cwnd += t->mss;
                }

                if (t->cwnd < t->mss) {
                    t->cwnd = t->mss;
                }

                t->t_rexmit = now + t->rto;
            }
        } else {
            t->dupacks = 0;

            if (t->cwnd < t->ssthresh) {
                t->cwnd += dacked < t->mss ? dacked : t->mss;
            } else {
                t->cwnd += t->mss * t->mss / t->cwnd ? t->mss * t->mss / t->cwnd : 1;
            }

            if (t->cwnd > CWND_MAX) {
                t->cwnd = CWND_MAX;
            }
        }

        snd_autotune(t);
        t->t_rexmit = t->snd_una == t->snd_max ? 0 : now + t->rto;

        if (orphan(t) && t->t_close && t->state != TS_FIN_WAIT_2 && t->state != TS_TIME_WAIT) {
            t->t_close = now + ORPHAN_IDLE_US;
        }

        /* A writer waits only while sq is full; close with SO_LINGER waits for NP_SENT. */
        if (was_full || (!t->sq.len && t->snd_una == t->snd_max)) {
            tcb_notify(t);
        }

        if (fin_ack && !fin_acked(t)) {
            return 0;
        }
    } else if (ack == t->snd_una && !g->dlen && !(g->fl & (TH_SYN | TH_FIN)) &&
               t->snd_una != t->snd_max && t->snd_wnd == old_wnd) {
        /* duplicate ACK (RFC 5681) */
        if (t->in_recovery) {
            t->cwnd += t->mss;
        } else if (++t->dupacks == 3 && SEQ_GT(ack, t->recover)) {
            u32 flight = t->snd_max - t->snd_una;
            t->ssthresh = flight / 2 > 2 * t->mss ? flight / 2 : 2 * t->mss;
            t->recover = t->snd_max;
            t->in_recovery = 1;
            g_nc.tcp_fastrexmit++;
            tcp_resend_una(t);
            t->cwnd = t->ssthresh + 3 * t->mss;
            t->t_rexmit = now + t->rto;
        }
    }

    return 1;
}

void tcp_input(u32 src, u32 dst, const u8 *seg, u32 len, int csum_ok)
{
    Seg g;
    Tcb *t;
    u32 doff, seglen, wnd;
    int ok;
    g_nc.tcp_in++;

    if (len < TCP_HDR || (doff = (seg[12] >> 4) * 4u) < TCP_HDR || doff > len) {
        DROP(DR_TCP_BAD);
        return;
    }

    if (!csum_ok && cs_fold(cs_add(cs_pseudo(src, dst, IPPROTO_TCP, len), seg, len))) {
        DROP(DR_TCP_CSUM);
        return;
    }

    memset(&g, 0, sizeof g);
    g.src = src;
    g.dst = dst;
    g.sport = rd16(seg);
    g.dport = rd16(seg + 2);
    g.seq = rd32(seg + 4);
    g.ack = rd32(seg + 8);
    g.fl = seg[13] & 0x3F;
    g.wnd = rd16(seg + 14);
    g.data = seg + doff;
    g.dlen = len - doff;

    if (!g.sport || !g.dport || ((g.fl & TH_SYN) && (g.fl & (TH_RST | TH_FIN)))) {
        DROP(DR_TCP_BAD);
        return;
    }

    if (g.fl & TH_SYN) {
        for (u32 i = TCP_HDR; i < doff;) {
            u8 kind = seg[i], l;
            if (kind == 0) {
                break;
            }

            if (kind == 1) {
                i++;
                continue;
            }

            if (i + 1 >= doff || (l = seg[i + 1]) < 2 || i + l > doff) {
                break;
            }

            if (kind == 2 && l == 4) {
                g.mss = rd16(seg + i + 2);
                g.has_mss = 1;
            } else if (kind == 3 && l == 3) {
                g.ws = seg[i + 2];
                g.has_ws = 1;
            } else if (kind == 4 && l == 2) {
                g.has_sack = 1;
            }

            i += l;
        }
    }

    t = tcb_lookup(dst, g.dport, src, g.sport);
    if (t && t->state == TS_TIME_WAIT && (g.fl & TH_SYN) && !(g.fl & TH_ACK) &&
        SEQ_GT(g.seq, t->rcv_nxt) && listener_lookup(dst, g.dport) && t->sock < 0) {
        tcb_free(t); /* a new incarnation (RFC 1122 4.2.2.13) */
        t = NULL;
    }

    if (!t || t->state == TS_CLOSED) {
        Tcb *l = listener_lookup(dst, g.dport);
        if (l && !t) {
            listen_input(l, &g);
            return;
        }

        DROP(DR_TCP_NOPORT);
        tcp_rst_reply(&g);
        return;
    }

    if (t->state == TS_SYN_SENT) {
        syn_sent_input(t, &g);
        return;
    }

    if (t->keepalive && (t->state == TS_ESTABLISHED || t->state == TS_CLOSE_WAIT)) {
        t->t_keep = net_now() + (u64)t->ka_time * US_PER_MS;
    }

    /* 1. sequence number acceptable? */
    seglen = g.dlen + !!(g.fl & TH_SYN) + !!(g.fl & TH_FIN);
    wnd = SEQ_GT(t->rcv_adv, t->rcv_nxt) ? t->rcv_adv - t->rcv_nxt : 0;

    /* A segment without data may sit at the right edge itself: a peer that
       filled our window sends its ACKs with that sequence number. */
    if (!seglen) {
        ok = SEQ_GEQ(g.seq, t->rcv_nxt) && SEQ_LEQ(g.seq, t->rcv_nxt + wnd);
    } else {
        ok = wnd && ((SEQ_GEQ(g.seq, t->rcv_nxt) && SEQ_LT(g.seq, t->rcv_nxt + wnd)) ||
                     (SEQ_GEQ(g.seq + seglen - 1, t->rcv_nxt) &&
                      SEQ_LT(g.seq + seglen - 1, t->rcv_nxt + wnd)));
    }

    if (!ok) {
        if (g.fl & TH_RST) {
            DROP(DR_TCP_RST_BAD);
            return;
        }

        if (g.fl & TH_SYN) { /* RFC 5961 4 */
            challenge_ack(t);
            return;
        }

        DROP(DR_TCP_OOW);

        /* Answer data and probes (keep-alive and zero-window probes carry
           RCV.NXT - 1), not old pure ACKs: those would be duplicate ACKs. */
        if (g.dlen || ((g.fl & (TH_SYN | TH_FIN)) && oow_ok(t, OOW_ACK_US)) ||
            (g.seq == t->rcv_nxt - 1 && oow_ok(t, OOW_PROBE_US))) {
            tcp_send_ack(t);
        }

        /* An old segment (left of the window, e.g. a duplicate or a reordered
           ACK) and, with a zero window, one at RCV.NXT: the data is dropped,
           the ACK field still counts (as in BSD). */
        if (!(g.fl & TH_ACK) ||
            (SEQ_GT(g.seq + seglen, t->rcv_nxt) && !(!wnd && g.seq == t->rcv_nxt))) {
            return;
        }

        g.dlen = 0;
        g.fl &= (u8) ~(TH_FIN | TH_PSH);
    }

    /* 2. RST: only at exactly RCV.NXT; elsewhere in the window a challenge ACK (RFC 5961 3.2) */
    if (g.fl & TH_RST) {
        if (g.seq != t->rcv_nxt) {
            DROP(DR_TCP_RST_BAD);
            challenge_ack(t);
            return;
        }

        if (t->state == TS_SYN_RCVD && t->parent >= 0) {
            tcb_free(t);
        } else if (t->state == TS_TIME_WAIT) {
            if (t->sock < 0) {
                tcb_free(t);
            } else {
                tcp_drop(t, 0);
            }
        } else {
            tcp_drop(t, t->state == TS_SYN_RCVD ? NE_CONNREFUSED : NE_CONNRESET);
        }

        return;
    }

    /* 3. SYN in a synchronized state: challenge ACK (RFC 5961 4) */
    if (g.fl & TH_SYN) {
        if (t->state == TS_SYN_RCVD && g.seq == t->irs) {
            tcp_send_syn(t); /* the peer's SYN again: our SYN-ACK was lost */
            return;
        }

        challenge_ack(t);
        return;
    }

    /* 4. ACK */
    if (!(g.fl & TH_ACK)) {
        return;
    }

    if (t->state == TS_SYN_RCVD) {
        if (!SEQ_GT(g.ack, t->snd_una) || SEQ_GT(g.ack, t->snd_max)) {
            tcp_rst_reply(&g);
            return;
        }

        established(t, &g, g.wnd << t->snd_ws);

        if (t->parent >= 0) {
            g_nc.tcp_conn_accept++;
        } else {
            g_nc.tcp_conn_open++;
        }

        tcb_notify(t);
    } else {
        if (SEQ_GT(g.ack, t->snd_max)) { /* acknowledges what we never sent */
            DROP(DR_TCP_OOW);

            if (oow_ok(t, OOW_ACK_US)) {
                tcp_send_ack(t);
            }

            return;
        }

        if (SEQ_LT(g.ack, t->snd_una - t->max_snd_wnd)) { /* RFC 5961 5.2 */
            DROP(DR_TCP_OOW);
            challenge_ack(t);
            return;
        }

        if (!tcp_ack(t, &g)) {
            return;
        }

        if (t->state == TS_FREE || t->state == TS_CLOSED) {
            return;
        }
    }

    /* 5./6. data and FIN */
    if (!tcp_text(t, &g)) {
        return;
    }

    if (t->state != TS_FREE && t->state != TS_CLOSED) {
        tcp_output(t);
    }
}

/* An ICMP error for a segment we sent; seq must be in flight (RFC 5927). */
void tcp_icmp(u32 src, u16 sport, u32 dst, u16 dport, u32 seq, int err, int hard)
{
    Tcb *t = tcb_lookup(src, sport, dst, dport);
    if (!t || SEQ_LT(seq, t->snd_una) || SEQ_GEQ(seq, t->snd_max)) {
        return;
    }

    if (t->state == TS_SYN_SENT && hard) {
        tcp_drop(t, err);
        return;
    }

    t->soft_err = err;
}

/* ------------------------------------------------------------------ */
/* Timers                                                               */
/* ------------------------------------------------------------------ */

static void tcp_rto(Tcb *t, u64 now)
{
    u32 flight;
    g_nc.tcp_rto++;
    t->t_rexmit = 0;

    if (t->state == TS_SYN_SENT || t->state == TS_SYN_RCVD) {
        if (++t->backoff > SYN_RETRIES) {
            if (t->parent >= 0) {
                tcb_free(t);
            } else {
                tcp_drop(t, t->soft_err ? t->soft_err : NE_TIMEDOUT);
            }

            return;
        }

        t->rto = tmin(t->rto * 2, RTO_MAX_US);
        g_nc.tcp_rexmit++;
        tcp_send_syn(t);
        return;
    }

    if (t->snd_una == t->snd_max) {
        return;
    }

    if (++t->backoff > DATA_RETRIES) {
        tcp_abort(t, NE_CONNABORTED);
        return;
    }

    flight = t->snd_max - t->snd_una;
    t->ssthresh = flight / 2 > 2 * t->mss ? flight / 2 : 2 * t->mss;
    t->cwnd = t->mss;
    t->in_recovery = 0;
    t->dupacks = 0;
    t->recover = t->snd_max;
    t->rto = tmin(t->rto * 2, RTO_MAX_US);
    t->rtt_on = 0;
    t->snd_nxt = t->snd_una;
    tcp_output(t);

    if (!t->t_rexmit && t->snd_una != t->snd_max) {
        t->t_rexmit = now + t->rto;
    }
}

/* Persist timer: the window is closed (or too small to use) and data
   waits. Send what fits, or an ACK below SND.UNA that makes the peer
   report its window. */
static void tcp_persist(Tcb *t, u64 now)
{
    u32 off = t->snd_nxt - t->snd_una, avail = t->sq.len > off ? t->sq.len - off : 0;
    u32 usable = t->snd_wnd > off ? t->snd_wnd - off : 0;
    t->t_persist = 0;

    if (!avail) {
        return;
    }

    if (usable) {
        u32 n = usable < avail ? usable : avail;
        if (n > t->mss) {
            n = t->mss;
        }

        if (tcp_xmit(t, t->snd_nxt, TH_ACK | TH_PSH, off, n) == NE_TXFULL) {
            return;
        }

        t->snd_nxt += n;

        if (SEQ_GT(t->snd_nxt, t->snd_max)) {
            t->snd_max = t->snd_nxt;
        }

        arm_rexmit(t);
        return;
    }

    if (++t->probes > PROBE_RETRIES && orphan(t)) {
        tcp_abort(t, NE_CONNABORTED);
        return;
    }

    tcp_xmit(t, t->snd_una - 1, TH_ACK, 0, 0);
    t->t_persist = now + tmin(t->rto << (t->probes < 6 ? t->probes : 6), RTO_MAX_US);
}

static void tcp_keepalive(Tcb *t, u64 now)
{
    if (!t->keepalive || (t->state != TS_ESTABLISHED && t->state != TS_CLOSE_WAIT)) {
        t->t_keep = 0;
        return;
    }

    if (t->probes >= t->ka_cnt) {
        tcp_abort(t, NE_NETRESET);
        return;
    }

    t->probes++;
    tcp_xmit(t, t->snd_una - 1, TH_ACK, 0, 0);
    t->t_keep = now + (u64)t->ka_intvl * US_PER_MS;
}

u64 tcp_timer(u64 now)
{
    u64 next = NEVER;
    for (int i = 0; i < s_ntcb; i++) {
        Tcb *t = &s_tcb[i];
        if (t->state <= TS_LISTEN) {
            continue;
        }

        if (t->txwait) { /* the transmit queue refused a segment */
            t->txwait = 0;
            tcp_output(t);

            if (!t->txwait && t->rcv_unacked) {
                tcp_send_ack(t);
            }

            if (t->txwait && now + TXWAIT_US < next) {
                next = now + TXWAIT_US;
            }
        }

        if (t->t_close && now >= t->t_close) {
            t->t_close = 0;

            if (t->state == TS_TIME_WAIT) {
                if (t->sock < 0) {
                    tcb_free(t);
                } else {
                    tcp_drop(t, 0);
                }
            } else if (orphan(t)) {
                tcp_abort(t, NE_CONNABORTED);
            }

            if (t->state == TS_FREE || t->state == TS_CLOSED) {
                continue;
            }
        }

        if (t->t_rexmit && now >= t->t_rexmit) {
            tcp_rto(t, now);
        }

        if (t->state == TS_FREE || t->state == TS_CLOSED) {
            continue;
        }

        if (t->t_persist && now >= t->t_persist) {
            tcp_persist(t, now);
        }

        if (t->state == TS_FREE || t->state == TS_CLOSED) {
            continue;
        }

        if (t->t_delack && now >= t->t_delack) {
            tcp_send_ack(t);
        }

        if (t->t_keep && now >= t->t_keep) {
            tcp_keepalive(t, now);
        }

        if (t->state == TS_FREE || t->state == TS_CLOSED) {
            continue;
        }

        if (t->t_rexmit && t->t_rexmit < next) {
            next = t->t_rexmit;
        }

        if (t->t_persist && t->t_persist < next) {
            next = t->t_persist;
        }

        if (t->t_delack && t->t_delack < next) {
            next = t->t_delack;
        }

        if (t->t_keep && t->t_keep < next) {
            next = t->t_keep;
        }

        if (t->t_close && t->t_close < next) {
            next = t->t_close;
        }
    }
    return next;
}

/* ------------------------------------------------------------------ */
/* The socket side                                                      */
/* ------------------------------------------------------------------ */

static Tcb *tcb_of(const NSock *s)
{
    return s->tcb >= 0 && s->tcb < MAX_TCP && s_tcb[s->tcb].state != TS_FREE ? &s_tcb[s->tcb]
                                                                             : NULL;
}

int tcp_listen(NSock *s, int id, int backlog)
{
    Tcb *t = tcb_of(s);
    if (t) {
        if (t->state != TS_LISTEN) {
            return NE_ISCONN;
        }

        t->backlog = (u32)backlog;
        return 0;
    }

    if (!(t = tcb_alloc())) {
        return NE_NOBUFS;
    }

    t->state = TS_LISTEN;
    t->sock = id;
    t->parent = -1;
    t->lip = s->lip;
    t->lport = s->lport;
    t->backlog = (u32)backlog;
    s->tcb = tix(t);
    s->listening = 1;
    return 0;
}

int tcp_accept(NSock *s, int id, int nid)
{
    Tcb *l = tcb_of(s), *best = NULL;
    NSock *c = &g_ns[nid];
    (void)id;

    if (!l || l->state != TS_LISTEN) {
        return NE_INVAL;
    }

    for (int i = 0; i < s_ntcb; i++) {
        Tcb *t = &s_tcb[i];
        if (t->state >= TS_ESTABLISHED && t->parent == tix(l) && (!best || t->born < best->born)) {
            best = t;
        }
    }

    if (!best) {
        return NE_WOULDBLOCK;
    }

    best->parent = -1;
    best->sock = nid;
    c->lip = best->lip;
    c->lport = best->lport;
    c->rip = best->rip;
    c->rport = best->rport;
    c->bound = 1;
    c->tcb = tix(best);
    best->nodelay = c->nodelay;
    best->keepalive = c->keepalive;
    return 0;
}

int tcp_connect(NSock *s, int id, u32 ip, u16 port)
{
    Tcb *t = tcb_of(s), *o;
    u32 src = s->lip, mtu;

    if (t) {
        if (t->state == TS_LISTEN) {
            return NE_INVAL;
        }

        if (t->state == TS_SYN_SENT || t->state == TS_SYN_RCVD) {
            return NE_ALREADY;
        }

        if (t->state != TS_CLOSED) {
            return NE_ISCONN;
        }

        return NE_INVAL;
    }

    if (!src && ip_route(ip, &src, &mtu)) {
        return NE_NETUNREACH;
    }

    if ((o = tcb_lookup(src, s->lport, ip, port)) != NULL) {
        if (o->state != TS_TIME_WAIT || o->sock >= 0) {
            return NE_ADDRINUSE;
        }

        tcb_free(o);
    }

    if (!(t = tcb_alloc())) {
        return NE_NOBUFS;
    }

    t->state = TS_SYN_SENT;
    t->sock = id;
    t->parent = -1;
    t->lip = src;
    t->lport = s->lport;
    t->rip = ip;
    t->rport = port;
    t->iss = net_rand();
    t->snd_una = t->iss;
    t->snd_nxt = t->snd_max = t->iss + 1;
    t->rto = RTO_INIT_US;
    t->ttl = s->ttl;
    t->nodelay = s->nodelay;
    t->keepalive = s->keepalive;
    t->ka_time = s->ka_time;
    t->ka_intvl = s->ka_intvl;
    t->ka_cnt = s->ka_cnt;
    t->rq.cap = s->rcvbuf;
    t->sq.cap = s->sndbuf;
    t->rcv_auto = !s->rcvbuf_set;
    t->snd_auto = !s->sndbuf_set;
    t->mss = TCP_MSS_DEFAULT;
    s->tcb = tix(t);
    s->rip = ip;
    s->rport = port;
    tcp_send_syn(t);
    return NE_INPROGRESS;
}

static int can_send(const Tcb *t)
{
    return t->state == TS_ESTABLISHED || t->state == TS_CLOSE_WAIT;
}

i64 tcp_send(NSock *s, const void *buf, u32 len)
{
    Tcb *t = tcb_of(s);
    u32 n;

    if (!t || t->state == TS_LISTEN || t->state == TS_SYN_SENT || t->state == TS_SYN_RCVD) {
        return NE_NOTCONN;
    }

    if (t->err) {
        return t->err;
    }

    if (t->fin_queued || s->shut_wr) {
        return NE_SHUTDOWN;
    }

    if (!can_send(t)) {
        return t->state == TS_CLOSED ? NE_NOTCONN : NE_SHUTDOWN;
    }

    if (!len) {
        return 0;
    }

    n = bq_room(&t->sq);
    if (!n) {
        return NE_WOULDBLOCK;
    }

    if (n > len) {
        n = len;
    }

    if (!bq_put(&t->sq, t->sq.len, buf, n)) {
        return NE_NOBUFS;
    }

    t->sq.len += n;
    tcp_output(t);
    return n;
}

u32 tcp_send_space(NSock *s)
{
    Tcb *t = tcb_of(s);
    return t && can_send(t) && !t->fin_queued && !t->err ? bq_room(&t->sq) : 0;
}

i64 tcp_recv(NSock *s, void *buf, u32 len, int peek)
{
    Tcb *t = tcb_of(s);
    u32 n;

    if (!t || t->state == TS_LISTEN || t->state == TS_SYN_SENT || t->state == TS_SYN_RCVD) {
        return t && t->err ? t->err : NE_NOTCONN;
    }

    if (t->rd_shut || s->shut_rd) {
        return NE_SHUTDOWN;
    }

    if (t->rq.len) {
        n = len < t->rq.len ? len : t->rq.len;
        bq_get(&t->rq, 0, buf, n);

        if (!peek && n) {
            u32 before = SEQ_GT(t->rcv_adv, t->rcv_nxt) ? t->rcv_adv - t->rcv_nxt : 0, after;
            bq_drop(&t->rq, n);
            rcv_autotune(t, n);
            after = rcv_window(t);

            /* Window update when it opens by 2 segments or half the buffer. */
            if (t->state == TS_ESTABLISHED || t->state == TS_FIN_WAIT_1 ||
                t->state == TS_FIN_WAIT_2) {
                if (after > before &&
                    (after - before >= 2 * t->mss || after - before >= t->rq.cap / 2)) {
                    tcp_send_ack(t);
                }
            }
        }

        return n;
    }

    if (t->err) {
        return t->err;
    }

    if (t->fin_rcvd || t->state == TS_CLOSED) {
        return 0;
    }

    return NE_WOULDBLOCK;
}

int tcp_shutdown(NSock *s, int how)
{
    Tcb *t = tcb_of(s);
    if (!t || t->state == TS_LISTEN || t->state == TS_SYN_SENT || t->state == TS_SYN_RCVD) {
        return NE_NOTCONN;
    }

    if (how != 1) {
        s->shut_rd = 1;
        t->rd_shut = 1;

        if (t->rq.len && t->state != TS_CLOSED) { /* unread data: reset, as Windows does */
            tcp_abort(t, NE_CONNABORTED);
            return 0;
        }
    }

    if (how != 0) {
        s->shut_wr = 1;

        if (!t->fin_queued) {
            if (t->state == TS_ESTABLISHED) {
                t->state = TS_FIN_WAIT_1;
            } else if (t->state == TS_CLOSE_WAIT) {
                t->state = TS_LAST_ACK;
            } else {
                return 0;
            }

            t->fin_queued = 1;
            tcp_output(t);
        }
    }

    return 0;
}

void tcp_close(NSock *s, int abort)
{
    Tcb *t = tcb_of(s);
    s->tcb = -1;
    s->listening = 0;

    if (!t) {
        return;
    }

    t->sock = -1;
    switch (t->state) {
    case TS_LISTEN:
        for (int i = 0; i < s_ntcb; i++) {
            Tcb *c = &s_tcb[i];
            if (c->state == TS_FREE || c->parent != tix(t)) {
                continue;
            }

            c->parent = -1;
            tcp_abort(c, NE_CONNABORTED);
        }
        tcb_free(t);
        return;
    case TS_CLOSED:
    case TS_SYN_SENT: tcb_free(t); return;
    case TS_TIME_WAIT: bq_release(&t->rq); return;
    }

    if (abort || t->rq.len || t->state == TS_SYN_RCVD) {
        tcp_abort(t, NE_CONNABORTED);
        return;
    }

    bq_release(&t->rq);

    if (!t->sq.len) {
        bq_release(&t->sq);
    }

    t->nooo = 0;
    t->t_keep = 0;

    if (!t->fin_queued) {
        if (t->state == TS_ESTABLISHED) {
            t->state = TS_FIN_WAIT_1;
        } else if (t->state == TS_CLOSE_WAIT) {
            t->state = TS_LAST_ACK;
        }

        t->fin_queued = 1;
    }

    t->t_close = net_now() + (t->state == TS_FIN_WAIT_2 ? FIN_WAIT2_US : ORPHAN_IDLE_US);
    tcp_output(t);
}

u32 tcp_poll(NSock *s)
{
    Tcb *t = tcb_of(s);
    u32 m = 0;

    if (!t) {
        return 0;
    }

    if (t->state == TS_LISTEN) {
        for (int i = 0; i < s_ntcb; i++) {
            if (s_tcb[i].state >= TS_ESTABLISHED && s_tcb[i].parent == tix(t)) {
                return NP_ACCEPT;
            }
        }
        return 0;
    }

    if (t->state == TS_SYN_SENT || t->state == TS_SYN_RCVD) {
        return 0;
    }

    if (t->was_est) {
        m |= NP_CONNECTED;
    }

    if (t->rq.len) {
        m |= NP_READ | NP_DATA;
    }

    if (t->err) {
        m |= NP_READ | NP_WRITE | (t->was_est ? NP_RESET : NP_CONNFAIL);
    } else if (t->fin_rcvd || t->state == TS_CLOSED) {
        m |= NP_READ;

        if (!t->rq.len) {
            m |= NP_EOF;
        }
    }

    if (!t->err && can_send(t) && !t->fin_queued && !s->shut_wr && bq_room(&t->sq)) {
        m |= NP_WRITE;
    }

    if (!t->sq.len && t->snd_una == t->snd_max) {
        m |= NP_SENT;
    }

    return m;
}

u32 tcp_nread(NSock *s)
{
    Tcb *t = tcb_of(s);
    return t ? t->rq.len : 0;
}

int tcp_addr(NSock *s, int peer, u32 *ip, u16 *port)
{
    Tcb *t = tcb_of(s);

    if (peer) {
        if (!t || !t->was_est || t->state == TS_CLOSED) {
            return NE_NOTCONN;
        }

        *ip = t->rip;
        *port = t->rport;
        return 0;
    }

    *ip = t && t->state != TS_LISTEN ? t->lip : s->lip;
    *port = s->lport;
    return 0;
}

void tcp_sockopt(NSock *s)
{
    Tcb *t = tcb_of(s);
    if (!t) {
        return;
    }

    t->nodelay = s->nodelay;
    t->ka_time = s->ka_time;
    t->ka_intvl = s->ka_intvl;
    t->ka_cnt = s->ka_cnt;

    if (s->sndbuf_set) {
        t->snd_auto = 0;

        if (s->sndbuf >= t->sq.len) {
            t->sq.cap = s->sndbuf;
        }
    }

    if (s->rcvbuf_set) {
        t->rcv_auto = 0;

        if (s->rcvbuf >= t->rq.ext) {
            t->rq.cap = s->rcvbuf;
        }
    }

    if (t->keepalive != s->keepalive) {
        t->keepalive = s->keepalive;
        t->t_keep = t->keepalive && (t->state == TS_ESTABLISHED || t->state == TS_CLOSE_WAIT)
                        ? net_now() + (u64)t->ka_time * US_PER_MS
                        : 0;
    }

    if (t->nodelay) {
        tcp_output(t);
    }
}

void tcp_stats(u32 *used, u32 *timewait)
{
    *used = *timewait = 0;
    for (int i = 0; i < s_ntcb; i++) {
        if (s_tcb[i].state == TS_FREE) {
            continue;
        }

        (*used)++;

        if (s_tcb[i].state == TS_TIME_WAIT) {
            (*timewait)++;
        }
    }
}
