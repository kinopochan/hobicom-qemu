/*
 * hobicom_w5500.c -- WIZnet W5500 hardware TCP/IP chip emulator (netdev backend)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Kinopo Kusabira (草片きのぽ)
 *
 * ほびこん SPI1 (0x02000030-) に接続される W5500 をエミュレートする。
 *
 * バックエンド: QEMU NetClientState (NICState 経由)。`-netdev user,id=net0`
 * (第一選択, slirp NAT) / tap / socket と組み合わせて使う。W5500 は
 * Ethernet フレームを内部の最小 TCP/IP/ARP/ICMP/UDP スタックで作って
 * NetClientState に送り出し、受信は逆経路でソケット RX バッファへ。
 *
 * SPI フレーム: [addr_hi][addr_lo][ctrl][data...]
 *   ctrl[7:3] = BSB (block select)
 *   ctrl[2]   = R/W (1=write)
 *   ctrl[1:0] = OM (operation mode、本実装は CS による可変長を想定)
 *
 * VERSIONR (Common 0x0039) は 0x04 固定 (W5500 識別)。
 *
 * 制限事項:
 *  - 単一 MSS (1460), TCP window は受信バッファサイズ
 *  - 再送は単純な timer (SRTT 推定なし)
 *  - IP fragment 非対応 (送受信ともに DF 扱い)
 *  - IPRAW / MACRAW モード非対応 (TCP/UDP のみ)
 *  - INT 出力は active-low → qemu_irq には active-high (1=asserted) で渡す
 *
 * Copyright (c) 2026 kinopo / hobicom project
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/irq.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/eth.h"

/* ======================================================
 * 定数
 * ====================================================== */
#define W5500_NUM_SOCKETS  8
/* 実 chip は per-socket 最大 16KB (8 socket 合計 16KB shared)。QEMU は各 socket に
 * 16KB を物理確保 (合計 256KB) するが、使う大きさは Sn_TXBUF_SIZE / Sn_RXBUF_SIZE
 * (0x1F / 0x1E、KB 単位、0/1/2/4/8/16。リセットで 2) に従う (2026-11-28)。
 * FSR・RX の溢れ・TCP の窓・バッファの折り返し (ポインタ & (大きさ-1)) が設定どおりになる。
 * 前は設定を見ず 16KB 固定で、FSR で送る量を決めるドライバが実機で初めて詰まりえた。
 * 合計 16KB 超えは実機では不正 (ログに出すだけで、QEMU ではそのまま動く)。 */
#define W5500_TXBUF_SIZE   16384  /* per socket 16KB (物理) */
#define W5500_RXBUF_SIZE   16384
#define W5500_BUF_KB_RESET 2      /* Sn_TXBUF_SIZE / Sn_RXBUF_SIZE のリセット値 */
#define W5500_MSS          1460
#define W5500_ARP_ENTRIES  16

/* Ethernet types */
#define ETH_TYPE_IP        0x0800
#define ETH_TYPE_ARP       0x0806

/* IP protocols (net/eth.h と被るので未定義時のみ) */
#ifndef IP_PROTO_ICMP
#define IP_PROTO_ICMP      1
#endif
#ifndef IP_PROTO_TCP
#define IP_PROTO_TCP       6
#endif
#ifndef IP_PROTO_UDP
#define IP_PROTO_UDP       17
#endif

/* Socket Mode (Sn_MR[3:0]) */
#define SnMR_CLOSED   0x00
#define SnMR_TCP      0x01
#define SnMR_UDP      0x02
#define SnMR_IPRAW    0x03
#define SnMR_MACRAW   0x04

/* Socket Command (Sn_CR) */
#define SnCR_OPEN      0x01
#define SnCR_LISTEN    0x02
#define SnCR_CONNECT   0x04
#define SnCR_DISCON    0x08
#define SnCR_CLOSE     0x10
#define SnCR_SEND      0x20
#define SnCR_SEND_MAC  0x21
#define SnCR_SEND_KEEP 0x22
#define SnCR_RECV      0x40

/* Socket Status (Sn_SR) */
#define SnSR_CLOSED       0x00
#define SnSR_INIT         0x13
#define SnSR_LISTEN       0x14
#define SnSR_SYNSENT      0x15
#define SnSR_SYNRECV      0x16
#define SnSR_ESTABLISHED  0x17
#define SnSR_FIN_WAIT     0x18
#define SnSR_CLOSING      0x1A
#define SnSR_TIME_WAIT    0x1B
#define SnSR_CLOSE_WAIT   0x1C
#define SnSR_LAST_ACK     0x1D
#define SnSR_UDP          0x22

/* Socket Interrupt (Sn_IR) */
#define SnIR_SEND_OK   0x10
#define SnIR_TIMEOUT   0x08
#define SnIR_RECV      0x04
#define SnIR_DISCON    0x02
#define SnIR_CON       0x01

/* TCP flags */
#define TCP_FIN  0x01
#define TCP_SYN  0x02
#define TCP_RST  0x04
#define TCP_PSH  0x08
#define TCP_ACK  0x10

/* ======================================================
 * Socket / State
 * ====================================================== */
typedef struct W5500Socket {
    /* SPI に直接見える生レジスタ (0x00-0x2F) */
    uint8_t  mr;          /* 0x00 mode */
    uint8_t  cr;          /* 0x01 command */
    uint8_t  ir;          /* 0x02 interrupt */
    uint8_t  sr;          /* 0x03 status */
    uint16_t port;        /* 0x04-05 source port */
    uint8_t  dhar[6];     /* 0x06-0B dest MAC (保存のみ、ARP で上書き) */
    uint8_t  dipr[4];     /* 0x0C-0F dest IP */
    uint16_t dport;       /* 0x10-11 dest port */
    uint16_t mssr;        /* 0x12-13 MSS */
    uint8_t  tos;         /* 0x15 */
    uint8_t  ttl;         /* 0x16 */
    uint8_t  rxbuf_size;  /* 0x1E (KB) */
    uint8_t  txbuf_size;  /* 0x1F (KB) */
    uint16_t tx_fsr;      /* 0x20-21 TX free size */
    uint16_t tx_rd;       /* 0x22-23 TX read pointer */
    uint16_t tx_wr;       /* 0x24-25 TX write pointer */
    uint16_t rx_rsr;      /* 0x26-27 RX received size */
    uint16_t rx_rd;       /* 0x28-29 RX read pointer */
    uint16_t rx_wr;       /* 0x2A-2B RX write pointer */
    uint8_t  imr;         /* 0x2C interrupt mask */
    uint16_t frag;        /* 0x2D-2E */
    uint8_t  kpalvtr;     /* 0x2F keep-alive timer */

    /* TX/RX バッファ (物理 16KB。使う大きさは txbuf_size / rxbuf_size) */
    uint8_t  tx_buf[W5500_TXBUF_SIZE];
    uint8_t  rx_buf[W5500_RXBUF_SIZE];

    /* TCP 内部状態 */
    uint32_t snd_isn;      /* 初期送信シーケンス */
    uint32_t snd_nxt;      /* 次に送るバイトのシーケンス */
    uint32_t snd_una;      /* まだ ACK されてない最古バイトのシーケンス */
    uint32_t rcv_nxt;      /* 次に期待する相手のシーケンス */
    uint32_t snd_wnd_far;  /* 相手の advertised window */
    /* listen 用 */
    bool     is_server;    /* LISTEN 由来 (accept 完了) */
    /* 再送タイマー */
    QEMUTimer *retx_timer;
    uint16_t  retx_count;  /* 経過再送回数 */
    /* 送信進行中の最終バイトインデックス (snd_buf 内、未 ACK 範囲の終端) */
    bool     pending_send_op;  /* SEND コマンド処理中 */
    /* 接続用 待機中 SEND/CONNECT がある場合のフラグ */
    bool     pending_connect;
} W5500Socket;

/* Sn_TXBUF_SIZE / Sn_RXBUF_SIZE (KB) → バイト。0/1/2/4/8/16 以外はバッファ無し扱い */
static inline uint16_t w5500_kb_bytes(uint8_t kb)
{
    switch (kb) {
    case 1: case 2: case 4: case 8: case 16: return (uint16_t)(kb * 1024u);
    default: return 0;
    }
}
static inline uint16_t sk_tx_size(const W5500Socket *sk) { return w5500_kb_bytes(sk->txbuf_size); }
static inline uint16_t sk_rx_size(const W5500Socket *sk) { return w5500_kb_bytes(sk->rxbuf_size); }
/* ポインタ → 物理の位置。大きさ 0 のときは 0 に固定 */
static inline uint16_t sk_tx_mask(const W5500Socket *sk) { uint16_t z = sk_tx_size(sk); return z ? z - 1 : 0; }
static inline uint16_t sk_rx_mask(const W5500Socket *sk) { uint16_t z = sk_rx_size(sk); return z ? z - 1 : 0; }

/* ARP テーブルエントリ */
typedef struct W5500ArpEntry {
    bool    used;
    uint8_t ip[4];
    uint8_t mac[6];
    int64_t expire_ns;
    /* 解決待ちのとき、保留パケットを 1 つ持てる */
    bool    pending;
    uint8_t pending_pkt[1600];
    size_t  pending_len;
} W5500ArpEntry;

#define TYPE_HOBICOM_W5500 "hobicom-w5500"
OBJECT_DECLARE_SIMPLE_TYPE(W5500State, HOBICOM_W5500)

struct W5500State {
    SSIPeripheral parent_obj;

    /* SPI byte-stream parser state */
    int      spi_phase;
    uint16_t spi_addr;
    uint8_t  spi_bsb;
    bool     spi_write;
    uint8_t  spi_om;

    /* Common registers (0x0000-0x003F) */
    uint8_t  mr_common;       /* 0x0000 */
    uint8_t  gar[4];          /* 0x0001-04 gateway */
    uint8_t  subr[4];         /* 0x0005-08 subnet */
    uint8_t  shar[6];         /* 0x0009-0E source MAC */
    uint8_t  sipr[4];         /* 0x000F-12 source IP */
    uint16_t intlevel;
    uint8_t  ir_common;
    uint8_t  imr_common;
    uint8_t  sir;
    uint8_t  simr;
    uint16_t rtr;             /* retry time (0.1ms) */
    uint8_t  rcr;             /* retry count */
    uint8_t  phycfgr;         /* 0x002E */

    W5500Socket sock[W5500_NUM_SOCKETS];

    /* INTn 出力 (active high で qemu_irq に渡す) */
    qemu_irq irq_out;
    bool     irq_level;

    /* NIC (netdev backend) */
    NICConf  conf;
    NICState *nic;

    /* ARP table */
    W5500ArpEntry arp[W5500_ARP_ENTRIES];
};

/* ======================================================
 * 前方宣言
 * ====================================================== */
static void w5500_update_irq(W5500State *s);
static void w5500_socket_cmd(W5500State *s, int n, uint8_t cmd);
static void w5500_close_socket(W5500State *s, int n);
static void w5500_tcp_send_segment(W5500State *s, int n, uint8_t flags,
                                   const uint8_t *data, size_t len);
static void w5500_tcp_send_segment_at(W5500State *s, int n, uint32_t seq,
                                      uint8_t flags, const uint8_t *data, size_t len);
static bool w5500_send_eth_ip(W5500State *s, const uint8_t dst_ip[4],
                              uint8_t proto, const uint8_t *l4, size_t l4_len);
static void w5500_arp_request(W5500State *s, const uint8_t ip[4]);
static const uint8_t *w5500_arp_lookup(W5500State *s, const uint8_t ip[4]);
static void w5500_retx_cb(void *opaque);

/* Retx timer opaque は (W5500State*, sock_idx) を埋め込み */
typedef struct W5500RetxCtx {
    W5500State *s;
    int n;
} W5500RetxCtx;
static W5500RetxCtx g_retx_ctx[W5500_NUM_SOCKETS];

/* ======================================================
 * チェックサム (16-bit one's complement)
 * ====================================================== */
static uint16_t inet_csum(const void *buf, size_t len, uint32_t init)
{
    const uint8_t *p = buf;
    uint32_t sum = init;
    while (len > 1) {
        sum += (p[0] << 8) | p[1];
        p += 2; len -= 2;
    }
    if (len) sum += p[0] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static inline void put_be16(uint8_t *p, uint16_t v)
{ p[0] = v >> 8; p[1] = v & 0xff; }

static inline void put_be32(uint8_t *p, uint32_t v)
{ p[0] = v >> 24; p[1] = (v >> 16) & 0xff; p[2] = (v >> 8) & 0xff; p[3] = v & 0xff; }

static inline uint16_t get_be16(const uint8_t *p) { return (p[0] << 8) | p[1]; }
static inline uint32_t get_be32(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
       | ((uint32_t)p[2] << 8)  | p[3]; }

/* ======================================================
 * ARP
 *
 * テーブルを線形に持つ。送信したい IP に対してエントリがあればそれを使い、
 * なければ ARP request を送って 1 パケットだけ pending として保持する。
 * ====================================================== */
static W5500ArpEntry *arp_find(W5500State *s, const uint8_t ip[4])
{
    for (int i = 0; i < W5500_ARP_ENTRIES; i++) {
        if (s->arp[i].used && !memcmp(s->arp[i].ip, ip, 4)) return &s->arp[i];
    }
    return NULL;
}

static W5500ArpEntry *arp_alloc(W5500State *s, const uint8_t ip[4])
{
    W5500ArpEntry *e = arp_find(s, ip);
    if (e) return e;
    /* 空きを探す。なければ最古 (一番期限が近い) を蹴る */
    W5500ArpEntry *victim = &s->arp[0];
    for (int i = 0; i < W5500_ARP_ENTRIES; i++) {
        if (!s->arp[i].used) { victim = &s->arp[i]; break; }
        if (s->arp[i].expire_ns < victim->expire_ns) victim = &s->arp[i];
    }
    memset(victim, 0, sizeof(*victim));
    victim->used = true;
    memcpy(victim->ip, ip, 4);
    return victim;
}

static const uint8_t *w5500_arp_lookup(W5500State *s, const uint8_t ip[4])
{
    W5500ArpEntry *e = arp_find(s, ip);
    if (!e) return NULL;
    /* MAC が all-zero なら未解決 */
    static const uint8_t zero[6] = {0};
    if (!memcmp(e->mac, zero, 6)) return NULL;
    return e->mac;
}

/* ルーティング: 同じサブネット内なら宛先 IP の MAC、そうでなければ Gateway の MAC */
static void w5500_route(W5500State *s, const uint8_t dst_ip[4],
                        uint8_t out_ip[4])
{
    /* (dst & mask) == (sipr & mask) なら直接、それ以外は GAR */
    bool same_subnet = true;
    for (int i = 0; i < 4; i++) {
        if ((dst_ip[i] & s->subr[i]) != (s->sipr[i] & s->subr[i])) {
            same_subnet = false; break;
        }
    }
    if (same_subnet) memcpy(out_ip, dst_ip, 4);
    else             memcpy(out_ip, s->gar, 4);
}

static void w5500_arp_request(W5500State *s, const uint8_t ip[4])
{
    if (!s->nic) return;
    uint8_t pkt[42];
    /* Ethernet: dst=broadcast, src=SHAR, type=ARP */
    memset(pkt, 0xff, 6);
    memcpy(pkt + 6, s->shar, 6);
    put_be16(pkt + 12, ETH_TYPE_ARP);
    /* ARP body */
    put_be16(pkt + 14, 1);            /* HTYPE=Ethernet */
    put_be16(pkt + 16, ETH_TYPE_IP);  /* PTYPE=IPv4 */
    pkt[18] = 6;                       /* HLEN */
    pkt[19] = 4;                       /* PLEN */
    put_be16(pkt + 20, 1);            /* OPER=request */
    memcpy(pkt + 22, s->shar, 6);     /* SHA */
    memcpy(pkt + 28, s->sipr, 4);     /* SPA */
    memset(pkt + 32, 0, 6);           /* THA */
    memcpy(pkt + 38, ip, 4);          /* TPA */
    qemu_send_packet(qemu_get_queue(s->nic), pkt, sizeof(pkt));
}

static void w5500_arp_reply(W5500State *s, const uint8_t to_mac[6],
                            const uint8_t to_ip[4])
{
    if (!s->nic) return;
    uint8_t pkt[42];
    memcpy(pkt, to_mac, 6);
    memcpy(pkt + 6, s->shar, 6);
    put_be16(pkt + 12, ETH_TYPE_ARP);
    put_be16(pkt + 14, 1);
    put_be16(pkt + 16, ETH_TYPE_IP);
    pkt[18] = 6; pkt[19] = 4;
    put_be16(pkt + 20, 2);            /* OPER=reply */
    memcpy(pkt + 22, s->shar, 6);
    memcpy(pkt + 28, s->sipr, 4);
    memcpy(pkt + 32, to_mac, 6);
    memcpy(pkt + 38, to_ip, 4);
    qemu_send_packet(qemu_get_queue(s->nic), pkt, sizeof(pkt));
}

/* ======================================================
 * IP/Ethernet 送信 (ARP 解決込み)
 *
 * dst_ip 宛に L4 payload を送る。同サブネットなら dst MAC、それ以外は GAR の MAC。
 * MAC 未解決なら ARP request を送って 1 パケットだけ pending として保持。
 * 返り値: 即送信できれば true。pending になったら false (false でも cart 視点では成功扱い)。
 * ====================================================== */
static uint16_t w5500_ip_id_counter;

static bool w5500_send_eth_ip(W5500State *s, const uint8_t dst_ip[4],
                              uint8_t proto, const uint8_t *l4, size_t l4_len)
{
    if (!s->nic) return false;
    if (l4_len > 1500 - 20) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "w5500: IP payload too large (%zu)\n", l4_len);
        return false;
    }
    uint8_t next_hop[4];
    w5500_route(s, dst_ip, next_hop);

    /* IP ヘッダ組み立て */
    size_t iphdr_len = 20;
    size_t total_iplen = iphdr_len + l4_len;
    size_t pkt_len = 14 + total_iplen;
    uint8_t *pkt = g_malloc(pkt_len);
    /* Ethernet src は SHAR, type=IP. dst は ARP 解決後に入れる */
    memcpy(pkt + 6, s->shar, 6);
    put_be16(pkt + 12, ETH_TYPE_IP);

    uint8_t *ip = pkt + 14;
    ip[0] = 0x45;                       /* version=4, IHL=5 */
    ip[1] = 0;                          /* TOS */
    put_be16(ip + 2, total_iplen);
    put_be16(ip + 4, ++w5500_ip_id_counter);
    put_be16(ip + 6, 0x4000);           /* DF=1, no fragment */
    ip[8] = 64;                         /* TTL */
    ip[9] = proto;
    put_be16(ip + 10, 0);               /* csum placeholder */
    memcpy(ip + 12, s->sipr, 4);
    memcpy(ip + 16, dst_ip, 4);
    put_be16(ip + 10, inet_csum(ip, iphdr_len, 0));

    if (l4 && l4_len) memcpy(ip + iphdr_len, l4, l4_len);

    /* 同報 (255.255.255.255、またはサブネットの同報) は ARP を引かず、宛先 MAC を
     * FF:FF:FF:FF:FF:FF にしてそのまま送る (本物の W5500 と同じ)。DHCP の DISCOVER /
     * REQUEST は SIPR が 0.0.0.0 のうちにこれで出る。前は 255.255.255.255 の ARP を
     * 引こうとして保留にしたまま、送り出していなかった */
    static const uint8_t mac_bc[6] = {0xff,0xff,0xff,0xff,0xff,0xff};
    bool bcast = true, subnet_bcast = true, has_mask = false, host_bits = false;
    for (int i = 0; i < 4; i++) {
        if (dst_ip[i] != 0xff) bcast = false;
        if (s->subr[i]) has_mask = true;
        if (s->subr[i] != 0xff) host_bits = true;   /* /32 にはサブネットの同報が無い */
        if ((dst_ip[i] | s->subr[i]) != 0xff
         || (dst_ip[i] & s->subr[i]) != (s->sipr[i] & s->subr[i])) subnet_bcast = false;
    }
    /* ARP 解決 */
    const uint8_t *mac = (bcast || (has_mask && host_bits && subnet_bcast)) ? mac_bc
                       : w5500_arp_lookup(s, next_hop);
    if (mac) {
        memcpy(pkt, mac, 6);
        qemu_send_packet(qemu_get_queue(s->nic), pkt, pkt_len);
        g_free(pkt);
        return true;
    }
    /* 未解決: pending として保持し ARP request を送る */
    W5500ArpEntry *e = arp_alloc(s, next_hop);
    if (e->pending) {
        /* 既に pending あり: 古い方を捨てる */
    }
    if (pkt_len > sizeof(e->pending_pkt)) {
        g_free(pkt);
        return false;
    }
    memcpy(e->pending_pkt, pkt, pkt_len);
    e->pending_len = pkt_len;
    e->pending = true;
    e->expire_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 30 * NANOSECONDS_PER_SECOND;
    g_free(pkt);
    w5500_arp_request(s, next_hop);
    return false;
}

/* ======================================================
 * 受信 → ARP / IP 振り分け
 * ====================================================== */
static int w5500_socket_match(W5500State *s, uint8_t proto, uint16_t dport,
                              const uint8_t src_ip[4], uint16_t sport,
                              bool syn_only)
{
    /* ESTABLISHED ソケットを優先 */
    for (int n = 0; n < W5500_NUM_SOCKETS; n++) {
        W5500Socket *sk = &s->sock[n];
        uint8_t mode = sk->mr & 0x0F;
        if (proto == IP_PROTO_TCP && mode != SnMR_TCP) continue;
        if (proto == IP_PROTO_UDP && mode != SnMR_UDP) continue;
        if (sk->port != dport) continue;
        if (proto == IP_PROTO_TCP) {
            if (sk->sr == SnSR_ESTABLISHED || sk->sr == SnSR_SYNSENT
              || sk->sr == SnSR_SYNRECV   || sk->sr == SnSR_FIN_WAIT
              || sk->sr == SnSR_CLOSE_WAIT|| sk->sr == SnSR_LAST_ACK
              || sk->sr == SnSR_TIME_WAIT) {
                if (memcmp(sk->dipr, src_ip, 4) == 0 && sk->dport == sport) {
                    return n;
                }
            }
        } else {
            return n;
        }
    }
    /* LISTEN を探す (SYN のみ) */
    if (proto == IP_PROTO_TCP && syn_only) {
        for (int n = 0; n < W5500_NUM_SOCKETS; n++) {
            W5500Socket *sk = &s->sock[n];
            if ((sk->mr & 0x0F) != SnMR_TCP) continue;
            if (sk->sr != SnSR_LISTEN) continue;
            if (sk->port != dport) continue;
            return n;
        }
    }
    return -1;
}

static void w5500_recv_to_rxbuf(W5500State *s, int n, const uint8_t *src,
                                size_t len, const uint8_t udp_src_ip[4],
                                uint16_t udp_src_port)
{
    W5500Socket *sk = &s->sock[n];
    bool udp = (sk->mr & 0x0F) == SnMR_UDP;
    size_t hdr_len = udp ? 8 : 0;
    uint8_t hdr[8];
    if (udp) {
        memcpy(hdr, udp_src_ip, 4);
        put_be16(hdr + 4, udp_src_port);
        put_be16(hdr + 6, (uint16_t)len);
    }
    uint16_t used = (uint16_t)(sk->rx_wr - sk->rx_rd);
    if (used + hdr_len + len > sk_rx_size(sk)) {
        return;  /* バッファ溢れ */
    }
    for (size_t i = 0; i < hdr_len; i++) {
        sk->rx_buf[(sk->rx_wr + i) & sk_rx_mask(sk)] = hdr[i];
    }
    for (size_t i = 0; i < len; i++) {
        sk->rx_buf[(sk->rx_wr + hdr_len + i) & sk_rx_mask(sk)] = src[i];
    }
    sk->rx_wr += (uint16_t)(hdr_len + len);
    sk->rx_rsr = (uint16_t)(sk->rx_wr - sk->rx_rd);
    sk->ir |= SnIR_RECV;
}

/* ICMP echo reply */
static void w5500_handle_icmp(W5500State *s, const uint8_t src_ip[4],
                              const uint8_t *icmp, size_t len)
{
    if (len < 8) return;
    if (icmp[0] != 8) return;  /* echo request のみ対応 */

    uint8_t *reply = g_malloc(len);
    memcpy(reply, icmp, len);
    reply[0] = 0;              /* echo reply */
    put_be16(reply + 2, 0);
    put_be16(reply + 2, inet_csum(reply, len, 0));
    w5500_send_eth_ip(s, src_ip, IP_PROTO_ICMP, reply, len);
    g_free(reply);
}

/* TCP セグメント送信 (引数で指定された seq で送る、snd_nxt は触らない)
 * - retx や独立指定 seq 用の low-level プリミティブ
 * - flags=SYN/FIN/PSH+data 等は呼び元が決める */
static void w5500_tcp_send_segment_at(W5500State *s, int n, uint32_t seq,
                                      uint8_t flags, const uint8_t *data, size_t len)
{
    W5500Socket *sk = &s->sock[n];
    size_t tcp_len = 20 + len;
    uint8_t *seg = g_malloc(tcp_len);
    put_be16(seg + 0, sk->port);
    put_be16(seg + 2, sk->dport);
    put_be32(seg + 4, seq);         /* explicit seq */
    put_be32(seg + 8, sk->rcv_nxt);
    seg[12] = (5 << 4);
    seg[13] = flags;
    uint16_t rx_used = (uint16_t)(sk->rx_wr - sk->rx_rd);
    uint16_t wnd = rx_used <= sk_rx_size(sk) ? sk_rx_size(sk) - rx_used : 0;
    put_be16(seg + 14, wnd);
    put_be16(seg + 16, 0);
    put_be16(seg + 18, 0);
    if (data && len) memcpy(seg + 20, data, len);

    uint8_t pseudo[12];
    memcpy(pseudo + 0, s->sipr, 4);
    memcpy(pseudo + 4, sk->dipr, 4);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    put_be16(pseudo + 10, (uint16_t)tcp_len);
    uint32_t sum = 0;
    for (size_t i = 0; i < sizeof(pseudo); i += 2) sum += get_be16(pseudo + i);
    for (size_t i = 0; i < tcp_len; i += 2) {
        if (i + 1 < tcp_len) sum += get_be16(seg + i);
        else sum += seg[i] << 8;
    }
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    put_be16(seg + 16, (uint16_t)~sum);

    w5500_send_eth_ip(s, sk->dipr, IP_PROTO_TCP, seg, tcp_len);
    g_free(seg);
}

/* TCP セグメント送信 (通常の新規送信)
 *
 * **重要**: snd_nxt を `qemu_send_packet` の前に進める。
 *   qemu_send_packet は slirp 内で同期処理され、その中で我々の受信コールバックが
 *   呼ばれて handle_tcp が ACK を処理する re-entrancy 経路がある。もし snd_nxt を
 *   進める前に send すると、slirp が「ack = 旧 snd_nxt + chunk」で返した ACK を
 *   `ack <= snd_nxt` の条件で reject してしまう (snd_nxt がまだ古いから)。これが
 *   ACK 永続無視 → retx タイムアウトの真因だった。
 *
 *   SYN/FIN はそれぞれ 1 seq 消費する。data 部は len バイト消費。pure ACK は何も
 *   消費しない (snd_nxt は変わらず)。 */
static void w5500_tcp_send_segment(W5500State *s, int n, uint8_t flags,
                                   const uint8_t *data, size_t len)
{
    W5500Socket *sk = &s->sock[n];
    uint32_t seq_used = sk->snd_nxt;
    /* 先に snd_nxt を進める (qemu_send_packet 直前) */
    uint32_t consumed = (uint32_t)len;
    if (flags & TCP_SYN) consumed++;
    if (flags & TCP_FIN) consumed++;
    sk->snd_nxt += consumed;
    w5500_tcp_send_segment_at(s, n, seq_used, flags, data, len);
}

/* TCP RST (任意の相手宛、ソケット未確立でも使用) */
static void w5500_tcp_send_rst(W5500State *s, const uint8_t dst_ip[4],
                               uint16_t dport, uint16_t sport,
                               uint32_t seq, uint32_t ack)
{
    uint8_t seg[20];
    put_be16(seg + 0, sport);
    put_be16(seg + 2, dport);
    put_be32(seg + 4, seq);
    put_be32(seg + 8, ack);
    seg[12] = (5 << 4);
    seg[13] = TCP_RST | TCP_ACK;
    put_be16(seg + 14, 0);
    put_be16(seg + 16, 0);
    put_be16(seg + 18, 0);

    uint8_t pseudo[12];
    memcpy(pseudo + 0, s->sipr, 4);
    memcpy(pseudo + 4, dst_ip, 4);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    put_be16(pseudo + 10, sizeof(seg));
    uint32_t sum = 0;
    for (size_t i = 0; i < sizeof(pseudo); i += 2) sum += get_be16(pseudo + i);
    for (size_t i = 0; i < sizeof(seg); i += 2) sum += get_be16(seg + i);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    put_be16(seg + 16, (uint16_t)~sum);

    w5500_send_eth_ip(s, dst_ip, IP_PROTO_TCP, seg, sizeof(seg));
}

/* 再送タイマー */
static int64_t w5500_retx_period_ns(W5500State *s)
{
    /* RTR 単位は 100us */
    return (int64_t)(s->rtr ? s->rtr : 2000) * 100 * 1000;
}

static void w5500_retx_arm(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    if (!sk->retx_timer) {
        g_retx_ctx[n].s = s;
        g_retx_ctx[n].n = n;
        sk->retx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, w5500_retx_cb,
                                       &g_retx_ctx[n]);
    }
    timer_mod(sk->retx_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + w5500_retx_period_ns(s));
}

static void w5500_retx_disarm(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    if (sk->retx_timer) timer_del(sk->retx_timer);
    sk->retx_count = 0;
}

static void w5500_retx_cb(void *opaque)
{
    W5500RetxCtx *ctx = opaque;
    W5500State *s = ctx->s;
    int n = ctx->n;
    W5500Socket *sk = &s->sock[n];

    qemu_log_mask(LOG_GUEST_ERROR,
                  "w5500: retx_cb sock %d sr=0x%02x retx_count=%u "
                  "(threshold=%u) snd_una=%u snd_nxt=%u\n",
                  n, sk->sr, sk->retx_count, (uint16_t)(s->rcr + 1),
                  sk->snd_una, sk->snd_nxt);

    if (sk->retx_count >= (uint16_t)(s->rcr + 1)) {
        /* タイムアウト */
        sk->ir |= SnIR_TIMEOUT;
        w5500_close_socket(s, n);
        w5500_update_irq(s);
        return;
    }
    sk->retx_count++;

    switch (sk->sr) {
    case SnSR_SYNSENT:
        w5500_tcp_send_segment(s, n, TCP_SYN, NULL, 0);
        break;
    case SnSR_SYNRECV:
        w5500_tcp_send_segment(s, n, TCP_SYN | TCP_ACK, NULL, 0);
        break;
    case SnSR_ESTABLISHED: {
        /* snd_una..snd_nxt の範囲を再送 */
        uint32_t in_flight = sk->snd_nxt - sk->snd_una;
        if (in_flight == 0) { w5500_retx_disarm(s, n); return; }
        /* tx_rd は snd_una に対応、tx_wr は最新書き込み位置 */
        uint16_t off = sk->tx_rd & sk_tx_mask(sk);
        size_t chunk = in_flight > W5500_MSS ? W5500_MSS : in_flight;
        /* 折り返し対応で一時バッファ */
        uint8_t tmp[W5500_MSS];
        for (size_t i = 0; i < chunk; i++) {
            tmp[i] = sk->tx_buf[(off + i) & sk_tx_mask(sk)];
        }
        /* 再送: seq=snd_una 指定で送信 (snd_nxt は触らない、_at バリアント使用) */
        w5500_tcp_send_segment_at(s, n, sk->snd_una,
                                  TCP_PSH | TCP_ACK, tmp, chunk);
        break;
    }
    case SnSR_FIN_WAIT:
    case SnSR_LAST_ACK:
        w5500_tcp_send_segment(s, n, TCP_FIN | TCP_ACK, NULL, 0);
        break;
    default:
        w5500_retx_disarm(s, n);
        return;
    }
    w5500_retx_arm(s, n);
}

/* TCP セグメント受信処理 */
static void w5500_handle_tcp(W5500State *s, const uint8_t src_ip[4],
                             const uint8_t *tcp, size_t len)
{
    if (len < 20) return;
    uint16_t sport = get_be16(tcp + 0);
    uint16_t dport = get_be16(tcp + 2);
    uint32_t seq   = get_be32(tcp + 4);
    uint32_t ack   = get_be32(tcp + 8);
    uint8_t  doff  = (tcp[12] >> 4) * 4;
    uint8_t  flags = tcp[13];
    uint16_t wnd   = get_be16(tcp + 14);
    if (doff > len || doff < 20) return;
    size_t data_len = len - doff;
    const uint8_t *data = tcp + doff;

    int n = w5500_socket_match(s, IP_PROTO_TCP, dport, src_ip, sport,
                                (flags & TCP_SYN) && !(flags & TCP_ACK));
    if (n < 0) {
        /* 該当ソケットなし: RST を返す (SYN なら通常の reject) */
        if (!(flags & TCP_RST)) {
            uint32_t r_seq = (flags & TCP_ACK) ? ack : 0;
            uint32_t r_ack = seq + ((flags & TCP_SYN) ? 1 : 0)
                                 + ((flags & TCP_FIN) ? 1 : 0) + data_len;
            w5500_tcp_send_rst(s, src_ip, sport, dport, r_seq, r_ack);
        }
        return;
    }

    W5500Socket *sk = &s->sock[n];

    if (flags & TCP_RST) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "w5500: sock %d RST received from peer "
                      "(seq=%u ack=%u sr was 0x%02x)\n",
                      n, seq, ack, sk->sr);
        sk->ir |= SnIR_DISCON;
        w5500_close_socket(s, n);
        w5500_update_irq(s);
        return;
    }

    /* SYN-SENT で SYN-ACK 受信 → 3rd ACK 送信、ESTABLISHED へ */
    if (sk->sr == SnSR_SYNSENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)
         && ack == sk->snd_nxt) {
            sk->snd_una = ack;
            sk->rcv_nxt = seq + 1;
            sk->snd_wnd_far = wnd;
            sk->sr = SnSR_ESTABLISHED;
            sk->ir |= SnIR_CON;
            w5500_retx_disarm(s, n);
            w5500_tcp_send_segment(s, n, TCP_ACK, NULL, 0);
            w5500_update_irq(s);
        }
        return;
    }

    /* LISTEN で SYN 受信 → SYN-ACK 返してこちらが受動側 ESTABLISHED へ */
    if (sk->sr == SnSR_LISTEN) {
        if ((flags & (TCP_SYN | TCP_ACK)) == TCP_SYN) {
            memcpy(sk->dipr, src_ip, 4);
            sk->dport = sport;
            sk->is_server = true;
            sk->snd_isn = 0x12340000u + (uint32_t)(uintptr_t)sk;
            sk->snd_nxt = sk->snd_isn;
            sk->snd_una = sk->snd_isn;
            sk->rcv_nxt = seq + 1;
            sk->sr = SnSR_SYNRECV;
            w5500_tcp_send_segment(s, n, TCP_SYN | TCP_ACK, NULL, 0);
            /* SYN 消費は send_segment 内で snd_nxt++ 済み */
            w5500_retx_arm(s, n);
        }
        return;
    }

    /* SYN-RCVD で ACK 受信 → ESTABLISHED */
    if (sk->sr == SnSR_SYNRECV) {
        if ((flags & TCP_ACK) && ack == sk->snd_nxt) {
            sk->snd_una = ack;
            sk->snd_wnd_far = wnd;
            sk->sr = SnSR_ESTABLISHED;
            sk->ir |= SnIR_CON;
            w5500_retx_disarm(s, n);
            w5500_update_irq(s);
            /* fall through: 同じセグメントに data があれば処理 */
        } else {
            return;
        }
    }

    /* ESTABLISHED / CLOSE_WAIT / FIN_WAIT 共通: ACK 処理 */
    if (flags & TCP_ACK) {
        if ((int32_t)(ack - sk->snd_una) > 0
         && (int32_t)(ack - sk->snd_nxt) <= 0) {
            uint32_t acked = ack - sk->snd_una;
            sk->snd_una = ack;
            sk->snd_wnd_far = wnd;
            /* tx_rd を進める */
            sk->tx_rd += (uint16_t)acked;
            sk->tx_fsr = sk_tx_size(sk) - (uint16_t)(sk->tx_wr - sk->tx_rd);
            if (sk->snd_una == sk->snd_nxt) {
                /* 全 ACK 完了 */
                w5500_retx_disarm(s, n);
                if (sk->pending_send_op) {
                    sk->pending_send_op = false;
                    sk->ir |= SnIR_SEND_OK;
                }
                if (sk->sr == SnSR_LAST_ACK) {
                    w5500_close_socket(s, n);
                    w5500_update_irq(s);
                    return;
                }
                if (sk->sr == SnSR_FIN_WAIT) {
                    /* 自分の FIN が ACK された。FIN-WAIT-2 へ (簡略化: そのまま) */
                }
            } else {
                /* partial ACK: 残データがあるので retx タイマーを再起動。
                 * 進捗があった (snd_una 前進) ので retx_count もリセット。
                 * 標準的 TCP の retx 再アーミング (RFC 6298 §5.3 相当)。
                 * これをやらないと、長期バーストで partial ACK が続く間に
                 * 古い 200ms タイマーが発火し続け、RCR+1 回で SnIR_TIMEOUT で
                 * 強制 close になる。 */
                sk->retx_count = 0;
                w5500_retx_arm(s, n);
            }
        }
    }

    /* データ受信 */
    if (data_len > 0 && seq == sk->rcv_nxt
     && (sk->sr == SnSR_ESTABLISHED || sk->sr == SnSR_FIN_WAIT)) {
        w5500_recv_to_rxbuf(s, n, data, data_len, NULL, 0);
        sk->rcv_nxt += (uint32_t)data_len;
        w5500_tcp_send_segment(s, n, TCP_ACK, NULL, 0);
    }

    /* FIN 受信 */
    if (flags & TCP_FIN) {
        if (sk->sr == SnSR_ESTABLISHED) {
            sk->rcv_nxt++;
            sk->sr = SnSR_CLOSE_WAIT;
            sk->ir |= SnIR_DISCON;
            w5500_tcp_send_segment(s, n, TCP_ACK, NULL, 0);
        } else if (sk->sr == SnSR_FIN_WAIT) {
            sk->rcv_nxt++;
            w5500_tcp_send_segment(s, n, TCP_ACK, NULL, 0);
            w5500_close_socket(s, n);
        }
    }

    w5500_update_irq(s);
}

static void w5500_handle_udp(W5500State *s, const uint8_t src_ip[4],
                             const uint8_t *udp, size_t len)
{
    if (len < 8) return;
    uint16_t sport = get_be16(udp + 0);
    uint16_t dport = get_be16(udp + 2);
    uint16_t ulen  = get_be16(udp + 4);
    if (ulen > len) ulen = len;
    if (ulen < 8) return;
    size_t data_len = ulen - 8;

    int n = w5500_socket_match(s, IP_PROTO_UDP, dport, src_ip, sport, false);
    if (n < 0) return;

    w5500_recv_to_rxbuf(s, n, udp + 8, data_len, src_ip, sport);
    w5500_update_irq(s);
}

/* ARP 受信 */
static void w5500_handle_arp(W5500State *s, const uint8_t *arp, size_t len)
{
    if (len < 28) return;
    uint16_t oper = get_be16(arp + 6);
    if (get_be16(arp + 2) != ETH_TYPE_IP) return;
    if (arp[4] != 6 || arp[5] != 4) return;

    if (oper == 1) {
        /* request: 自分の IP 宛なら reply */
        if (memcmp(arp + 24, s->sipr, 4) == 0) {
            w5500_arp_reply(s, arp + 8, arp + 14);
            /* 相手の情報を ARP テーブルに記録 */
            W5500ArpEntry *e = arp_alloc(s, arp + 14);
            memcpy(e->mac, arp + 8, 6);
            e->expire_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                         + 60 * NANOSECONDS_PER_SECOND;
        }
    } else if (oper == 2) {
        /* reply: テーブル更新 + pending パケット送信 */
        W5500ArpEntry *e = arp_alloc(s, arp + 14);
        memcpy(e->mac, arp + 8, 6);
        e->expire_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                     + 60 * NANOSECONDS_PER_SECOND;
        if (e->pending) {
            /* pending パケットの dst MAC を埋めて送信 */
            memcpy(e->pending_pkt, e->mac, 6);
            qemu_send_packet(qemu_get_queue(s->nic),
                             e->pending_pkt, e->pending_len);
            e->pending = false;
            e->pending_len = 0;
        }
    }
}

/* ======================================================
 * NetClientInfo callbacks
 * ====================================================== */
static ssize_t w5500_nic_receive(NetClientState *nc, const uint8_t *buf,
                                 size_t size)
{
    W5500State *s = qemu_get_nic_opaque(nc);
    if (size < 14) return size;

    /* Ethernet dst が自分か broadcast/multicast でなければ捨てる */
    static const uint8_t bcast[6] = {0xff,0xff,0xff,0xff,0xff,0xff};
    bool to_me  = memcmp(buf, s->shar, 6) == 0;
    bool to_bc  = memcmp(buf, bcast, 6) == 0;
    bool to_mc  = (buf[0] & 1);
    if (!to_me && !to_bc && !to_mc) return size;

    uint16_t etype = get_be16(buf + 12);
    if (etype == ETH_TYPE_ARP) {
        w5500_handle_arp(s, buf + 14, size - 14);
        return size;
    }
    if (etype != ETH_TYPE_IP) return size;
    if (size < 14 + 20) return size;

    const uint8_t *ip = buf + 14;
    uint8_t ihl = (ip[0] & 0x0f) * 4;
    if (ihl < 20) return size;
    uint16_t ip_tot = get_be16(ip + 2);
    if (ip_tot > size - 14) ip_tot = size - 14;
    if (ip_tot < ihl) return size;
    uint8_t proto = ip[9];
    const uint8_t *src_ip = ip + 12;
    const uint8_t *dst_ip = ip + 16;

    /* 宛先 IP チェック: SIPR or broadcast */
    static const uint8_t ip_bc[4] = {0xff,0xff,0xff,0xff};
    if (memcmp(dst_ip, s->sipr, 4) != 0
     && memcmp(dst_ip, ip_bc, 4) != 0) return size;

    const uint8_t *l4 = ip + ihl;
    size_t l4_len = ip_tot - ihl;
    switch (proto) {
    case IP_PROTO_ICMP: w5500_handle_icmp(s, src_ip, l4, l4_len); break;
    case IP_PROTO_TCP:  w5500_handle_tcp (s, src_ip, l4, l4_len); break;
    case IP_PROTO_UDP:  w5500_handle_udp (s, src_ip, l4, l4_len); break;
    default: break;
    }
    return size;
}

static NetClientInfo net_w5500_info = {
    .type    = NET_CLIENT_DRIVER_NIC,
    .size    = sizeof(NICState),
    .receive = w5500_nic_receive,
};

/* ======================================================
 * 割込み再計算
 *   SIR[n] = ((Sn_IR & Sn_IMR) != 0)
 *   INTn asserted = ((SIR & SIMR) != 0) || ((IR & IMR) != 0)
 * ====================================================== */
static void w5500_update_irq(W5500State *s)
{
    uint8_t sir = 0;
    for (int i = 0; i < W5500_NUM_SOCKETS; i++) {
        if (s->sock[i].ir & s->sock[i].imr) sir |= (1u << i);
    }
    s->sir = sir;

    bool asserted = ((s->sir & s->simr) != 0)
                 || ((s->ir_common & s->imr_common) != 0);
    if (asserted != s->irq_level) {
        s->irq_level = asserted;
    }
    if (s->irq_out) qemu_set_irq(s->irq_out, asserted ? 1 : 0);
}

/* ======================================================
 * Socket コマンド実行
 * ====================================================== */
static void w5500_close_socket(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    /* 診断ログ: -d guest_errors で有効化。socket が予期せず CLOSED になったときに
     * 原因 (TIMEOUT/RST/FIN/cart CLOSE) を切り分けるため */
    qemu_log_mask(LOG_GUEST_ERROR,
                  "w5500: sock %d → CLOSED (prior sr=0x%02x ir=0x%02x "
                  "snd_una=%u snd_nxt=%u tx_rd=0x%04x tx_wr=0x%04x retx_count=%u "
                  "rcr=%u rtr=%u)\n",
                  n, sk->sr, sk->ir, sk->snd_una, sk->snd_nxt,
                  sk->tx_rd, sk->tx_wr, sk->retx_count, s->rcr, s->rtr);
    if (sk->retx_timer) {
        timer_del(sk->retx_timer);
    }
    sk->retx_count = 0;
    sk->sr = SnSR_CLOSED;
    sk->tx_rd = sk->tx_wr;
    sk->tx_fsr = sk_tx_size(sk);
    sk->rx_rd = sk->rx_wr;
    sk->rx_rsr = 0;
    sk->pending_send_op = false;
    sk->pending_connect = false;
    sk->is_server = false;
}

static void w5500_do_open(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    sk->tx_rd = sk->tx_wr = 0;
    sk->rx_rd = sk->rx_wr = 0;
    sk->tx_fsr = sk_tx_size(sk);
    sk->rx_rsr = 0;
    sk->ir = 0;
    sk->snd_isn = 0x10000u + (uint32_t)n * 0x1000u
                + (uint32_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) & 0xffff);
    sk->snd_nxt = sk->snd_isn;
    sk->snd_una = sk->snd_isn;
    sk->rcv_nxt = 0;
    switch (sk->mr & 0x0F) {
    case SnMR_TCP: sk->sr = SnSR_INIT; break;
    case SnMR_UDP: sk->sr = SnSR_UDP; break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "w5500: sock %d unsupported mode 0x%02x\n", n, sk->mr);
        sk->sr = SnSR_CLOSED;
        break;
    }
}

static void w5500_do_connect(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    if (sk->sr != SnSR_INIT) return;
    /* SYN 送信。snd_nxt は send_segment 内で +1 (SYN 消費) */
    sk->sr = SnSR_SYNSENT;
    w5500_tcp_send_segment(s, n, TCP_SYN, NULL, 0);
    w5500_retx_arm(s, n);
}

static void w5500_do_listen(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    if (sk->sr != SnSR_INIT) return;
    sk->sr = SnSR_LISTEN;
}

static void w5500_do_send(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    uint16_t total = (uint16_t)(sk->tx_wr - sk->tx_rd);
    if (total == 0) {
        sk->ir |= SnIR_SEND_OK;
        return;
    }

    if ((sk->mr & 0x0F) == SnMR_UDP && sk->sr == SnSR_UDP) {
        /* UDP: 一塊として送信 */
        uint8_t *buf = g_malloc(total);
        for (uint16_t i = 0; i < total; i++) {
            buf[i] = sk->tx_buf[(sk->tx_rd + i) & sk_tx_mask(sk)];
        }
        /* UDP ヘッダ */
        size_t udp_len = 8 + total;
        uint8_t *udp = g_malloc(udp_len);
        put_be16(udp + 0, sk->port);
        put_be16(udp + 2, sk->dport);
        put_be16(udp + 4, (uint16_t)udp_len);
        put_be16(udp + 6, 0);  /* UDP checksum = 0 (オプション) */
        memcpy(udp + 8, buf, total);
        w5500_send_eth_ip(s, sk->dipr, IP_PROTO_UDP, udp, udp_len);
        g_free(udp);
        g_free(buf);
        sk->tx_rd = sk->tx_wr;
        sk->tx_fsr = sk_tx_size(sk);
        sk->ir |= SnIR_SEND_OK;
        return;
    }

    if (sk->sr != SnSR_ESTABLISHED && sk->sr != SnSR_CLOSE_WAIT) {
        sk->ir |= SnIR_SEND_OK;
        return;
    }

    /* TCP: snd_una..snd_nxt はまだ未 ACK、tx_wr までを MSS で分割送信。
     * 送り終わったら ACK 待ち。再送タイマーを arm
     *
     * pending_send_op は**送り出す前に**立てる (2026-11-24)。-nic user (slirp) は
     * TCP をホスト側で終端して ACK を返し、その ACK が w5500_tcp_send_segment の
     * 呼び出しの中で同期して戻ってくることがある。送ったあとに立てると、ACK の処理
     * (w5500_handle_tcp の「全 ACK 完了」) が先に終わって SEND_OK が二度と立たない。
     * 症状: FSR は満杯 (全部 ACK 済み) なのに Sn_IR[4] が立たない
     * (hobicom-artix https/HTTPSTEST.SYS の ClientHello で発覚)。 */
    sk->pending_send_op = true;
    while ((uint16_t)(sk->tx_wr - sk->tx_rd) > (uint16_t)(sk->snd_nxt - sk->snd_una)) {
        uint32_t already = sk->snd_nxt - sk->snd_una;
        uint32_t avail = (uint16_t)(sk->tx_wr - sk->tx_rd) - already;
        size_t chunk = avail > W5500_MSS ? W5500_MSS : avail;
        uint8_t tmp[W5500_MSS];
        uint16_t off = (uint16_t)(sk->tx_rd + already);
        for (size_t i = 0; i < chunk; i++) {
            tmp[i] = sk->tx_buf[(off + i) & sk_tx_mask(sk)];
        }
        w5500_tcp_send_segment(s, n, TCP_PSH | TCP_ACK, tmp, chunk);
        /* snd_nxt は send_segment 内で += chunk 済み */
    }
    w5500_retx_arm(s, n);
    /* SEND_OK は ACK が戻ったときに上げる */
}

static void w5500_do_disconnect(W5500State *s, int n)
{
    W5500Socket *sk = &s->sock[n];
    if (sk->sr == SnSR_ESTABLISHED) {
        w5500_tcp_send_segment(s, n, TCP_FIN | TCP_ACK, NULL, 0);
        /* FIN 消費は send_segment 内で snd_nxt++ 済み */
        sk->sr = SnSR_FIN_WAIT;
        w5500_retx_arm(s, n);
    } else if (sk->sr == SnSR_CLOSE_WAIT) {
        w5500_tcp_send_segment(s, n, TCP_FIN | TCP_ACK, NULL, 0);
        sk->sr = SnSR_LAST_ACK;
        w5500_retx_arm(s, n);
    } else {
        w5500_close_socket(s, n);
    }
}

static void w5500_socket_cmd(W5500State *s, int n, uint8_t cmd)
{
    W5500Socket *sk = &s->sock[n];
    switch (cmd) {
    case SnCR_OPEN:    w5500_close_socket(s, n); w5500_do_open(s, n); break;
    case SnCR_LISTEN:  w5500_do_listen(s, n); break;
    case SnCR_CONNECT: w5500_do_connect(s, n); break;
    case SnCR_DISCON:  w5500_do_disconnect(s, n); break;
    case SnCR_CLOSE:   w5500_close_socket(s, n); sk->ir |= SnIR_DISCON; break;
    case SnCR_SEND:
    case SnCR_SEND_MAC:
    case SnCR_SEND_KEEP:
        w5500_do_send(s, n);
        break;
    case SnCR_RECV:
        sk->rx_rsr = (uint16_t)(sk->rx_wr - sk->rx_rd);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "w5500: sock %d unknown cmd 0x%02x\n", n, cmd);
        break;
    }
    w5500_update_irq(s);
}

/* ======================================================
 * Common / Socket レジスタ R/W
 * ====================================================== */
static uint8_t common_read(W5500State *s, uint16_t addr)
{
    switch (addr) {
    case 0x0000: return s->mr_common;
    case 0x0001: case 0x0002: case 0x0003: case 0x0004:
        return s->gar[addr - 0x0001];
    case 0x0005: case 0x0006: case 0x0007: case 0x0008:
        return s->subr[addr - 0x0005];
    case 0x0009: case 0x000A: case 0x000B:
    case 0x000C: case 0x000D: case 0x000E:
        return s->shar[addr - 0x0009];
    case 0x000F: case 0x0010: case 0x0011: case 0x0012:
        return s->sipr[addr - 0x000F];
    case 0x0013: return (s->intlevel >> 8) & 0xff;
    case 0x0014: return s->intlevel & 0xff;
    case 0x0015: return s->ir_common;
    case 0x0016: return s->imr_common;
    case 0x0017: return s->sir;
    case 0x0018: return s->simr;
    case 0x0019: return (s->rtr >> 8) & 0xff;
    case 0x001A: return s->rtr & 0xff;
    case 0x001B: return s->rcr;
    case 0x002E: return s->phycfgr;
    case 0x0039: return 0x04;
    default: return 0;
    }
}

static void common_write(W5500State *s, uint16_t addr, uint8_t val)
{
    switch (addr) {
    case 0x0000: s->mr_common = val & 0x7f; break;
    case 0x0001: case 0x0002: case 0x0003: case 0x0004:
        s->gar[addr - 0x0001] = val; break;
    case 0x0005: case 0x0006: case 0x0007: case 0x0008:
        s->subr[addr - 0x0005] = val; break;
    case 0x0009: case 0x000A: case 0x000B:
    case 0x000C: case 0x000D: case 0x000E:
        s->shar[addr - 0x0009] = val; break;
    case 0x000F: case 0x0010: case 0x0011: case 0x0012:
        s->sipr[addr - 0x000F] = val; break;
    case 0x0013: s->intlevel = (s->intlevel & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x0014: s->intlevel = (s->intlevel & 0xff00) | (val & 0xff); break;
    case 0x0015: s->ir_common &= ~val; break;
    case 0x0016: s->imr_common = val; break;
    case 0x0017: s->sir &= ~val; break;
    case 0x0018: s->simr = val; break;
    case 0x0019: s->rtr = (s->rtr & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x001A: s->rtr = (s->rtr & 0xff00) | (val & 0xff); break;
    case 0x001B: s->rcr = val; break;
    case 0x002E: s->phycfgr = val; break;
    default: break;
    }
}

static uint8_t sock_reg_read(W5500State *s, int n, uint16_t addr)
{
    W5500Socket *sk = &s->sock[n];
    switch (addr) {
    case 0x00: return sk->mr;
    case 0x01: return sk->cr;
    case 0x02: return sk->ir;
    case 0x03: return sk->sr;
    case 0x04: return (sk->port >> 8) & 0xff;
    case 0x05: return sk->port & 0xff;
    case 0x06: case 0x07: case 0x08:
    case 0x09: case 0x0A: case 0x0B:
        return sk->dhar[addr - 0x06];
    case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        return sk->dipr[addr - 0x0C];
    case 0x10: return (sk->dport >> 8) & 0xff;
    case 0x11: return sk->dport & 0xff;
    case 0x12: return (sk->mssr >> 8) & 0xff;
    case 0x13: return sk->mssr & 0xff;
    case 0x15: return sk->tos;
    case 0x16: return sk->ttl;
    case 0x1E: return sk->rxbuf_size;
    case 0x1F: return sk->txbuf_size;
    /* Sn_TX_FSR は動的計算: バッファサイズ - (未 ACK 領域)
     *   cart が SPI で TX バッファに書いて tx_wr を進めるたび、
     *   FSR を読み返すと残り容量が減って見える (backpressure)。
     *   ACK が来て tx_rd が進めば FSR は回復。 */
    case 0x20: {
        uint16_t used = (uint16_t)(sk->tx_wr - sk->tx_rd);
        uint16_t fsr = (used <= sk_tx_size(sk)) ? (sk_tx_size(sk) - used) : 0;
        return (fsr >> 8) & 0xff;
    }
    case 0x21: {
        uint16_t used = (uint16_t)(sk->tx_wr - sk->tx_rd);
        uint16_t fsr = (used <= sk_tx_size(sk)) ? (sk_tx_size(sk) - used) : 0;
        return fsr & 0xff;
    }
    case 0x22: return (sk->tx_rd >> 8) & 0xff;
    case 0x23: return sk->tx_rd & 0xff;
    case 0x24: return (sk->tx_wr >> 8) & 0xff;
    case 0x25: return sk->tx_wr & 0xff;
    /* Sn_RX_RSR も動的計算: rx_wr - rx_rd */
    case 0x26: {
        uint16_t rsr = (uint16_t)(sk->rx_wr - sk->rx_rd);
        return (rsr >> 8) & 0xff;
    }
    case 0x27: {
        uint16_t rsr = (uint16_t)(sk->rx_wr - sk->rx_rd);
        return rsr & 0xff;
    }
    case 0x28: return (sk->rx_rd >> 8) & 0xff;
    case 0x29: return sk->rx_rd & 0xff;
    case 0x2A: return (sk->rx_wr >> 8) & 0xff;
    case 0x2B: return sk->rx_wr & 0xff;
    case 0x2C: return sk->imr;
    case 0x2D: return (sk->frag >> 8) & 0xff;
    case 0x2E: return sk->frag & 0xff;
    case 0x2F: return sk->kpalvtr;
    default: return 0;
    }
}

static void sock_reg_write(W5500State *s, int n, uint16_t addr, uint8_t val)
{
    W5500Socket *sk = &s->sock[n];
    switch (addr) {
    case 0x00: sk->mr = val; break;
    case 0x01:
        w5500_socket_cmd(s, n, val);
        sk->cr = 0;
        break;
    case 0x02: sk->ir &= ~val; break;
    case 0x04: sk->port = (sk->port & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x05: sk->port = (sk->port & 0xff00) | (val & 0xff); break;
    case 0x06: case 0x07: case 0x08:
    case 0x09: case 0x0A: case 0x0B:
        sk->dhar[addr - 0x06] = val; break;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F:
        sk->dipr[addr - 0x0C] = val; break;
    case 0x10: sk->dport = (sk->dport & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x11: sk->dport = (sk->dport & 0xff00) | (val & 0xff); break;
    case 0x12: sk->mssr = (sk->mssr & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x13: sk->mssr = (sk->mssr & 0xff00) | (val & 0xff); break;
    case 0x15: sk->tos = val; break;
    case 0x16: sk->ttl = val; break;
    case 0x1E:
    case 0x1F: {
        if (addr == 0x1E) sk->rxbuf_size = val; else sk->txbuf_size = val;
        if (val && !w5500_kb_bytes(val)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "w5500: sock %d Sn_%sBUF_SIZE=%u (0/1/2/4/8/16 のどれか)\n",
                          n, addr == 0x1E ? "RX" : "TX", val);
        }
        unsigned tot = 0;
        for (int i = 0; i < W5500_NUM_SOCKETS; i++) {
            tot += addr == 0x1E ? s->sock[i].rxbuf_size : s->sock[i].txbuf_size;
        }
        if (tot > 16) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "w5500: Sn_%sBUF_SIZE の合計 %uKB > 16KB (実機では不正)\n",
                          addr == 0x1E ? "RX" : "TX", tot);
        }
        break;
    }
    case 0x24: sk->tx_wr = (sk->tx_wr & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x25: sk->tx_wr = (sk->tx_wr & 0xff00) | (val & 0xff); break;
    case 0x28: sk->rx_rd = (sk->rx_rd & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x29: sk->rx_rd = (sk->rx_rd & 0xff00) | (val & 0xff); break;
    case 0x2C: sk->imr = val; break;
    case 0x2D: sk->frag = (sk->frag & 0x00ff) | ((val & 0xff) << 8); break;
    case 0x2E: sk->frag = (sk->frag & 0xff00) | (val & 0xff); break;
    case 0x2F: sk->kpalvtr = val; break;
    default: break;
    }
}

/* ======================================================
 * SSI transfer (SPI バイトストリームのパース)
 * ====================================================== */
static uint8_t w5500_handle_byte(W5500State *s, uint8_t byte)
{
    if (s->spi_phase == 0) { s->spi_addr = (uint16_t)byte << 8; s->spi_phase = 1; return 0xff; }
    if (s->spi_phase == 1) { s->spi_addr |= byte; s->spi_phase = 2; return 0xff; }
    if (s->spi_phase == 2) {
        s->spi_bsb   = (byte >> 3) & 0x1f;
        s->spi_write = (byte >> 2) & 1;
        s->spi_om    = byte & 3;
        s->spi_phase = 3;
        return 0xff;
    }

    uint8_t out = 0;
    int sock_n = -1, region = 0;
    if (s->spi_bsb == 0) region = 0;
    else { sock_n = (s->spi_bsb >> 2) & 0x07; region = s->spi_bsb & 0x03; }
    W5500Socket *sk = sock_n >= 0 ? &s->sock[sock_n] : NULL;

    if (s->spi_write) {
        switch (region) {
        case 0: common_write(s, s->spi_addr, byte); break;
        case 1: sock_reg_write(s, sock_n, s->spi_addr, byte); break;
        case 2: if (sk) sk->tx_buf[s->spi_addr & sk_tx_mask(sk)] = byte; break;
        case 3: if (sk) sk->rx_buf[s->spi_addr & sk_rx_mask(sk)] = byte; break;
        }
        if (region <= 1) w5500_update_irq(s);
        out = byte;
    } else {
        switch (region) {
        case 0: out = common_read(s, s->spi_addr); break;
        case 1: out = sock_n >= 0 ? sock_reg_read(s, sock_n, s->spi_addr) : 0; break;
        case 2: out = sk ? sk->tx_buf[s->spi_addr & sk_tx_mask(sk)] : 0; break;
        case 3: out = sk ? sk->rx_buf[s->spi_addr & sk_rx_mask(sk)] : 0; break;
        }
    }
    s->spi_addr++;
    return out;
}

static uint32_t w5500_transfer(SSIPeripheral *dev, uint32_t val)
{
    W5500State *s = HOBICOM_W5500(dev);
    return w5500_handle_byte(s, val & 0xff);
}

static int w5500_set_cs(SSIPeripheral *dev, bool select)
{
    W5500State *s = HOBICOM_W5500(dev);
    if (!select) {
        s->spi_phase = 0;
        s->spi_addr = 0;
        s->spi_bsb = 0;
        s->spi_write = false;
        s->spi_om = 0;
    }
    return 0;
}

/* ======================================================
 * Realize / Reset
 * ====================================================== */
static void w5500_realize(SSIPeripheral *d, Error **errp)
{
    W5500State *s = HOBICOM_W5500(d);
    DeviceState *dev = DEVICE(d);

    qdev_init_gpio_out_named(dev, &s->irq_out, "irq", 1);

    for (int i = 0; i < W5500_NUM_SOCKETS; i++) {
        s->sock[i].txbuf_size = W5500_BUF_KB_RESET;
        s->sock[i].rxbuf_size = W5500_BUF_KB_RESET;
        s->sock[i].tx_fsr = sk_tx_size(&s->sock[i]);
        s->sock[i].ttl = 0x80;
        s->sock[i].imr = 0xff;
    }
    s->phycfgr = 0x3F;
    /* RTR / RCR の初期値: reset コールバック未呼び出し対策で realize でも設定。
     * これがないと rcr=0 で「1 回再送して即 TIMEOUT」になり、わずか 400ms 程度で
     * socket が CLOSED に落ちる (cart 視点ではバースト送信中の意図しない切断)。 */
    s->rtr = 2000;   /* 200ms (実 W5500 デフォルト) */
    s->rcr = 8;      /* 9 retries (実 W5500 デフォルト) */

    /* NIC 作成: -nic / -netdev で指定された backend に接続。MAC 未指定なら自動生成 */
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    /* デフォルトの SHAR を MAC アドレスに合わせる (cart が SHAR 読み出しで MAC を取れる) */
    memcpy(s->shar, s->conf.macaddr.a, 6);

    s->nic = qemu_new_nic(&net_w5500_info, &s->conf,
                          object_get_typename(OBJECT(d)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
}

static void w5500_reset(DeviceState *dev)
{
    W5500State *s = HOBICOM_W5500(dev);
    for (int i = 0; i < W5500_NUM_SOCKETS; i++) {
        w5500_close_socket(s, i);
        memset(s->sock[i].tx_buf, 0, W5500_TXBUF_SIZE);
        memset(s->sock[i].rx_buf, 0, W5500_RXBUF_SIZE);
        s->sock[i].mr = 0;
        s->sock[i].cr = 0;
        s->sock[i].ir = 0;
        s->sock[i].port = 0;
        s->sock[i].dport = 0;
        memset(s->sock[i].dipr, 0, 4);
        memset(s->sock[i].dhar, 0, 6);
        s->sock[i].mssr = 0;
        s->sock[i].tos = 0;
        s->sock[i].ttl = 0x80;
        s->sock[i].txbuf_size = W5500_BUF_KB_RESET;
        s->sock[i].rxbuf_size = W5500_BUF_KB_RESET;
        s->sock[i].imr = 0xff;
        s->sock[i].tx_fsr = sk_tx_size(&s->sock[i]);
    }
    s->spi_phase = 0;
    s->mr_common = 0;
    memset(s->gar, 0, 4);
    memset(s->subr, 0, 4);
    /* SHAR は realize で MAC をセット済み、reset で消さない */
    memset(s->sipr, 0, 4);
    s->intlevel = 0;
    s->ir_common = 0;
    s->imr_common = 0;
    s->sir = 0;
    s->simr = 0;
    s->rtr = 2000;
    s->rcr = 8;
    s->phycfgr = 0x3F;
    memset(s->arp, 0, sizeof(s->arp));
}

static const VMStateDescription vmstate_w5500 = {
    .name = "hobicom-w5500",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_SSI_PERIPHERAL(parent_obj, W5500State),
        VMSTATE_END_OF_LIST()
    }
};

static Property w5500_properties[] = {
    DEFINE_NIC_PROPERTIES(W5500State, conf),
    DEFINE_PROP_END_OF_LIST(),
};

static void w5500_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *k = SSI_PERIPHERAL_CLASS(klass);
    k->realize     = w5500_realize;
    k->transfer    = w5500_transfer;
    k->set_cs      = w5500_set_cs;
    k->cs_polarity = SSI_CS_LOW;
    dc->vmsd = &vmstate_w5500;
    device_class_set_legacy_reset(dc, w5500_reset);
    device_class_set_props(dc, w5500_properties);
    dc->user_creatable = false;
}

static const TypeInfo w5500_types[] = {
    {
        .name          = TYPE_HOBICOM_W5500,
        .parent        = TYPE_SSI_PERIPHERAL,
        .instance_size = sizeof(W5500State),
        .class_init    = w5500_class_init,
    },
};

DEFINE_TYPES(w5500_types)
