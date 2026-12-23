/* net.c - RTL8139 / Intel E1000 drivers + minimal IPv4 stack and socket ABI.
 *
 * The data path is driver-agnostic: a device IRQ (when a usable PCI
 * interrupt line is routed through the PIC) only raises a flag and masks the
 * line; the actual ring drain happens on the next PIT tick, so the polling
 * and interrupt-driven modes share one receive path and one locking story.
 * Devices without a usable IRQ line simply keep the per-tick poll.
 */
#include "net.h"
#include "pci.h"
#include "io.h"
#include "mm.h"
#include "pit.h"
#include "string.h"
#include "vga.h"
#include "serial.h"
#include "proc.h"
#include "irq.h"
#include "pic.h"
#include "apic.h"

#define RX_SIZE 32768u
#define TX_MAX  1792u

/* RTL8139 register offsets */
#define R_IDR0      0x00
#define R_TSD0      0x10
#define R_TSAD0     0x20
#define R_RBSTART   0x30
#define R_CMD       0x37
#define R_CAPR      0x38
#define R_IMR       0x3C
#define R_ISR       0x3E
#define R_TCR       0x40
#define R_RCR       0x44
#define R_CONFIG1   0x52

/* Intel E1000 (82540EM) register offsets (BAR0, memory mapped) */
#define E_MMIO_VIRT   0xE0000000u
#define E_MMIO_SIZE   0x20000u                 /* BAR0 is 128KB */
#define E_MMIO_PAGES  (E_MMIO_SIZE / PAGE_SIZE)

#define E_REG_CTRL    0x0000
#define E_REG_STATUS  0x0008
#define E_REG_EERD    0x0014
#define E_REG_ICR     0x00C0
#define E_REG_IMS     0x00D0
#define E_REG_ITR     0x00C4
#define E_REG_IMC     0x00D8
#define E_REG_RIT     0x02820
#define E_REG_RCTL    0x0100
#define E_REG_TCTL    0x0400
#define E_REG_MTA     0x5200
#define E_REG_RDBAL   0x2800
#define E_REG_RDBAH   0x2804
#define E_REG_RDLEN   0x2808
#define E_REG_RDH     0x2810
#define E_REG_RDT     0x2818
#define E_REG_TDBAL   0x3800
#define E_REG_TDBAH   0x3804
#define E_REG_TDLEN   0x3808
#define E_REG_TDH     0x3810
#define E_REG_TDT     0x3818
#define E_REG_RAL0    0x5400
#define E_REG_RAH0    0x5404

#define E_CTRL_RST    0x04000000u
#define E_CTRL_SLU    0x00000040u
#define E_CTRL_ASDE   0x00000020u
#define E_STATUS_LU   0x00000002u

#define E_RCTL_EN     0x00000002u
#define E_RCTL_UPE    0x00000008u
#define E_RCTL_MPE    0x00000010u
#define E_RCTL_BAM    0x00008000u
#define E_RCTL_SECRC  0x04000000u

#define E_TCTL_EN     0x00000002u
#define E_TCTL_PSP    0x00000008u
#define E_TCTL_CT     0x00000100u             /* 0x10 << 4 */
#define E_TCTL_COLD   0x00040000u             /* 0x40 << 12 */

#define E_RXD_STAT_DD  0x01
#define E_TXD_CMD_EOP  0x01
#define E_TXD_CMD_IFCS 0x02
#define E_TXD_CMD_RS   0x08
#define E_TXD_STAT_DD  0x01

#define E_RX_DESC 16
#define E_TX_DESC 8
#define E_BUF_SIZE 2048u

#define ETH_TYPE_IP  0x0800
#define ETH_TYPE_ARP 0x0806

typedef struct {
    uint32_t ip;
    uint8_t  mac[6];
    bool_t   used;
} arp_entry_t;

/* E1000 DMA descriptor rings (hardware reads/writes these directly). */
typedef struct {
    volatile uint64_t addr;
    volatile uint16_t length;
    volatile uint16_t checksum;
    volatile uint8_t  status;
    volatile uint8_t  errors;
    volatile uint16_t special;
} __attribute__((packed)) e1000_rx_desc_t;

typedef struct {
    volatile uint64_t addr;
    volatile uint16_t length;
    volatile uint8_t  cso;
    volatile uint8_t  cmd;
    volatile uint8_t  status;
    volatile uint8_t  css;
    volatile uint16_t special;
} __attribute__((packed)) e1000_tx_desc_t;

#define UNIX_BUF_SIZE 8192u

typedef struct {
    bool_t   used;
    int      type;
    int      proto;
    uint16_t lport;
    bool_t   bound;
    bool_t   connected;
    uint32_t rip;
    uint16_t rport;
    bool_t   has;
    uint32_t sip;
    uint16_t sport;
    uint32_t plen;
    uint8_t  data[512];

    /* TCP (SOCK_STREAM) state */
    uint8_t  tcp_state;
    int      parent;        /* listening socket that spawned us, -1 if none */
    bool_t   echo_mode;     /* kernel demo echo service (port 7) */
    int      unix_peer;     /* AF_UNIX socketpair partner, -1 if none */
    uint32_t unix_head;     /* incoming stream bytes (ring) */
    uint32_t unix_len;
    uint8_t  unix_buf[UNIX_BUF_SIZE];
    bool_t   unix_peer_closed; /* partner closed/shut its send side: recv EOF */
    bool_t   shut_rd;       /* shutdown(SHUT_RD): recv reports EOF */
    bool_t   shut_wr;       /* shutdown(SHUT_WR): sends fail, FIN already sent */
    bool_t   nonblock;      /* fcntl(F_SETFL, O_NONBLOCK) */
    uint32_t snd_nxt;
    uint32_t rcv_nxt;
    uint32_t snd_una;       /* first unacknowledged sequence number */
    uint32_t cwnd;          /* congestion window, in bytes */
    uint32_t ssthresh;
    uint32_t snd_wnd;       /* peer-advertised receive window (scaled) */
    uint8_t  snd_shift;     /* WS shift requested by the peer */
    uint8_t  rcv_shift;     /* our WS shift advertised in SYN/SYN-ACK */
    bool_t   sack_ok;       /* peer permits SACK options */
    bool_t   ts_ok;         /* timestamps negotiated for this connection */
    uint32_t ts_recent;     /* last TSval seen from the peer (echoed) */

    /* TCP receive queue: out-of-order segments wait here until the gap
     * fills; rx_delivered is the sequence number next handed to recvfrom. */
    #define TCP_RXQ_MAX 4
    struct {
        bool_t   used;
        uint32_t seq;
        uint16_t len;
        uint8_t  data[480];
    } rxq[TCP_RXQ_MAX];
    uint32_t rx_delivered;

    /* Small send queue: segments that carry sequence space stay here until
     * acknowledged. SACK marks entries the peer already holds, so RTO and
     * fast-retransmit skip them. */
    #define TXQ_MAX 8
    struct {
        bool_t   used;
        bool_t   sacked;
        uint32_t seq, end;
        uint8_t  flags;
        uint16_t len;
        uint8_t  data[480];
    } txq[TXQ_MAX];
    int      q_head, q_count;
    uint32_t q_deadline, rto;
    uint8_t  q_retries;
    uint8_t  dupacks;       /* consecutive duplicate ACKs */
    bool_t   fast_recover;  /* fast retransmit/recovery in progress */

    /* CUBIC congestion avoidance (armed after the first loss event). */
    uint32_t cubic_wmax;    /* cwnd in bytes just before the reduction */
    uint32_t cubic_k;       /* ticks to climb back to cubic_wmax */
    uint32_t cubic_epoch;   /* tick of the reduction */
    uint32_t cubic_acc;     /* bytes accumulated toward the next MSS */
    bool_t   cubic_mode;
} net_sock_t;

#define TCP_MSS 480u
#define TCP_RTO_MIN 100u        /* PIT ticks (10ms each) = 1s */
#define TCP_RTO_MAX 800u
#define TCP_RETRIES 5
#define TCP_CWND_MAX 65535u

#define TCP_CLOSED    0
#define TCP_LISTEN    1
#define TCP_SYN_SENT  2
#define TCP_SYN_RCVD  3
#define TCP_ESTAB     4
#define TCP_FIN_WAIT  5
#define TCP_CLOSE_WAIT 6

#define TCP_F_FIN 0x01
#define TCP_F_SYN 0x02
#define TCP_F_RST 0x04
#define TCP_F_PSH 0x08
#define TCP_F_ACK 0x10

typedef enum {
    NET_DRV_NONE = 0,
    NET_DRV_RTL8139,
    NET_DRV_E1000,
    NET_DRV_VIRTIO
} net_drv_t;

static uint16_t io_base;
static bool_t   present;
static net_drv_t driver = NET_DRV_NONE;
static uint8_t  mac_addr[6];
static uint32_t my_ip, my_mask, gateway;
static uint32_t rx_capr;
static int      tx_next;

/* IRQ mode: PCI interrupt line routed through the PIC. The handler acks the
 * device and masks the (level-triggered) line; net_tick() drains the ring and
 * unmasks it again. */
static uint8_t           net_irq_line = 0xFF;
static bool_t            net_irq_mode;
static volatile uint32_t net_irq_count;
static volatile bool_t   net_irq_pending;
static bool_t            net_irq_reported;
static uint8_t           net_bus, net_slot, net_func;

static volatile uint32_t* e_mmio;
static e1000_rx_desc_t e_rx_ring[E_RX_DESC] __attribute__((aligned(16)));
static e1000_tx_desc_t e_tx_ring[E_TX_DESC] __attribute__((aligned(16)));
static uint8_t e_rx_buf[E_RX_DESC][E_BUF_SIZE] __attribute__((aligned(16)));
static uint8_t e_tx_buf[E_TX_DESC][E_BUF_SIZE] __attribute__((aligned(16)));
static int e_rx_cur, e_tx_cur;
static arp_entry_t arp_cache[4];
static net_sock_t  socks[NET_FD_MAX - NET_FD_BASE];
static uint16_t    next_port = 40000;

static uint8_t rx_buffer[RX_SIZE + 16] __attribute__((aligned(16)));
static uint8_t tx_buffer[TX_MAX]       __attribute__((aligned(16)));
static uint8_t rx_frame[1600]         __attribute__((aligned(4)));
static uint8_t out_frame[1600]        __attribute__((aligned(4)));
static uint8_t loop_frame[1600]       __attribute__((aligned(4)));
static uint8_t tcp_seg[560]           __attribute__((aligned(4)));
static uint8_t udp_hdr[8 + 512]       __attribute__((aligned(4)));

/* ---------------- helpers ---------------- */

static uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static void put16be(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xFF; }
static uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static void put32be(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* Implemented below; declared here because ip_handle dispatches to them. */
static bool_t net_send_ip_raw(uint8_t proto, uint32_t dst,
                              const uint8_t* payload, uint32_t plen);
static void tcp_send_seg(net_sock_t* s, uint32_t seq, uint32_t ack,
                         uint8_t flags, const uint8_t* data, uint32_t len);
static void tcp_input(uint32_t src, uint32_t dst,
                      const uint8_t* seg, uint32_t len);
static void tcp_timers(void);
static void dhcp_input(const uint8_t* b, uint32_t len);

static uint16_t net_cksum(const uint8_t* data, uint32_t len, uint32_t sum0) {
    uint32_t sum = sum0;
    while (len > 1) {
        sum += (uint16_t)((data[0] << 8) | data[1]);
        data += 2;
        len -= 2;
    }
    if (len) sum += (uint16_t)(data[0] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum);
}

static void mac_read(void) {
    for (int i = 0; i < 6; i++) mac_addr[i] = inb(io_base + R_IDR0 + i);
}

/* ---------------- receive path ---------------- */

static void net_send_frame(const uint8_t* frame, uint32_t len);

static void arp_store(uint32_t ip, const uint8_t* mac) {
    int free_slot = 0;
    for (int i = 0; i < 4; i++) {
        if (arp_cache[i].used && arp_cache[i].ip == ip) {
            memcpy(arp_cache[i].mac, mac, 6);
            return;
        }
        if (!arp_cache[i].used) free_slot = i;
    }
    arp_cache[free_slot].ip = ip;
    memcpy(arp_cache[free_slot].mac, mac, 6);
    arp_cache[free_slot].used = true;
}

static bool_t arp_lookup(uint32_t ip, uint8_t* mac) {
    for (int i = 0; i < 4; i++) {
        if (arp_cache[i].used && arp_cache[i].ip == ip) {
            memcpy(mac, arp_cache[i].mac, 6);
            return true;
        }
    }
    return false;
}

static void arp_send(uint16_t op, uint32_t target_ip, const uint8_t* target_mac) {
    uint8_t* f = out_frame;
    memcpy(f, target_mac, 6);
    memcpy(f + 6, mac_addr, 6);
    put16be(f + 12, ETH_TYPE_ARP);

    uint8_t* a = f + 14;
    put16be(a + 0, 1);              /* Ethernet */
    put16be(a + 2, ETH_TYPE_IP);
    a[4] = 6;
    a[5] = 4;
    put16be(a + 6, op);
    memcpy(a + 8, mac_addr, 6);
    memcpy(a + 14, &my_ip, 4);      /* sender protocol address */
    memcpy(a + 18, target_mac, 6);
    memcpy(a + 24, &target_ip, 4);
    net_send_frame(f, 14 + 28);
}

static void arp_handle(const uint8_t* a, uint32_t len) {
    if (len < 28) return;
    uint32_t sender_ip;
    memcpy(&sender_ip, a + 14, 4);
    const uint8_t* sender_mac = a + 8;
    arp_store(sender_ip, sender_mac);
    if (be16(a + 6) == 1 && sender_ip != my_ip) {
        /* Someone wants us: answer with our MAC. */
        uint32_t target;
        memcpy(&target, a + 24, 4);
        if (target == my_ip) {
            arp_send(2, sender_ip, sender_mac);
        }
    }
}

static void udp_deliver(uint16_t dport, uint16_t sport, uint32_t sip,
                        const uint8_t* payload, uint32_t len) {
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        net_sock_t* s = &socks[i];
        if (!s->used || s->type != NET_SOCK_DGRAM) continue;
        if (!s->bound || s->lport != dport) continue;
        if (s->connected && (s->rip != sip || s->rport != sport)) continue;
        if (s->has) continue;               /* one pending packet per socket */
        if (len > sizeof(s->data)) len = sizeof(s->data);
        memcpy(s->data, payload, len);
        s->plen = len;
        s->sip = sip;
        s->sport = sport;
        s->has = true;
    }
}

static void raw_deliver(int proto, uint32_t sip, const uint8_t* payload,
                        uint32_t len) {
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        net_sock_t* s = &socks[i];
        if (!s->used || s->type != NET_SOCK_RAW || s->proto != proto) continue;
        if (s->has) continue;
        if (len > sizeof(s->data)) len = sizeof(s->data);
        memcpy(s->data, payload, len);
        s->plen = len;
        s->sip = sip;
        s->sport = 0;
        s->has = true;
    }
}

static void ip_handle(const uint8_t* ip, uint32_t len) {
    if (len < 20) return;
    uint8_t ihl = (uint8_t)(ip[0] & 0x0F) * 4;
    if (ihl < 20 || ihl > len) return;
    uint32_t total = be16(ip + 2);
    if (total > len) total = len;
    uint32_t dst;
    memcpy(&dst, ip + 16, 4);
    if (dst != my_ip && dst != 0xFFFFFFFFu && dst != NET_IP(127,0,0,1)) return;

    uint8_t proto = ip[9];
    const uint8_t* payload = ip + ihl;
    uint32_t plen = total > ihl ? total - ihl : 0;

    if (proto == 1) {                       /* ICMP */
        if (plen < 8) return;
        if (payload[0] == 8) {              /* echo request -> reply */
            uint32_t src;
            memcpy(&src, ip + 12, 4);
            uint8_t* f = out_frame;
            uint8_t dmac[6];
            uint8_t bcast[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
            if (!arp_lookup(src, dmac)) {
                /* Reply needs a destination MAC: resolve the sender. */
                arp_send(1, src, bcast);
                uint32_t deadline = pit_get_ticks() + 50;
                while (pit_get_ticks() < deadline && !arp_lookup(src, dmac)) {
                    __asm__ volatile ("sti; hlt; cli");
                }
            }
            memcpy(f, dmac, 6);
            memcpy(f + 6, mac_addr, 6);
            put16be(f + 12, ETH_TYPE_IP);
            uint8_t* oip = f + 14;
            memset(oip, 0, 20);
            oip[0] = 0x45;
            oip[8] = 64;
            oip[9] = 1;
            memcpy(oip + 12, &my_ip, 4);
            memcpy(oip + 16, &src, 4);
            uint32_t olen = 20 + plen;
            put16be(oip + 2, (uint16_t)olen);
            put16be(oip + 10, net_cksum(oip, 20, 0));
            uint8_t* icmp = oip + 20;
            memcpy(icmp, payload, plen);
            icmp[0] = 0;                    /* echo reply */
            put16be(icmp + 2, 0);
            put16be(icmp + 2, net_cksum(icmp, plen, 0));
            net_send_frame(f, 14 + olen);
            return;
        }
        uint32_t src;
        memcpy(&src, ip + 12, 4);
        raw_deliver(1, src, payload, plen);
    } else if (proto == 17) {               /* UDP */
        if (plen < 8) return;
        uint16_t sport = be16(payload);
        uint16_t dport = be16(payload + 2);
        uint32_t ulen = be16(payload + 4);
        if (ulen < 8) return;
        if (ulen > plen) ulen = plen;
        uint32_t src;
        memcpy(&src, ip + 12, 4);
        if (dport == 68) dhcp_input(payload + 8, ulen - 8);
        else udp_deliver(dport, sport, src, payload + 8, ulen - 8);
    } else if (proto == 6) {                /* TCP */
        uint32_t src;
        memcpy(&src, ip + 12, 4);
        tcp_input(src, dst, payload, plen);
    } else {
        uint32_t src;
        memcpy(&src, ip + 12, 4);
        raw_deliver(proto, src, payload, plen);
    }
}

static void net_handle_frame(const uint8_t* f, uint32_t len) {
    if (len < 14) return;
    uint16_t type = be16(f + 12);
    if (type == ETH_TYPE_ARP) {
        arp_handle(f + 14, len - 14);
    } else if (type == ETH_TYPE_IP) {
        ip_handle(f + 14, len - 14);
    }
}

static void ring_read(uint32_t start, uint8_t* dst, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dst[i] = rx_buffer[(start + i) % RX_SIZE];
}

static void rtl_poll(void) {
    for (uint32_t guard = 0; guard < 64; guard++) {
        uint16_t isr = inw(io_base + R_ISR);
        if (!(isr & 0x0001)) break;          /* ROK */
        /* Acknowledge before reading, as QEMU requires. */
        outw(io_base + R_ISR, 0xFFFF);

        uint8_t hdr[4];
        ring_read(rx_capr, hdr, 4);
        uint16_t status = (uint16_t)(hdr[0] | (hdr[1] << 8));
        uint16_t plen   = (uint16_t)(hdr[2] | (hdr[3] << 8));
        if (!(status & 0x0001) || plen < 4 || plen > 1600) {
            rx_capr = (rx_capr + 4) & ~3u;
            if (rx_capr >= RX_SIZE) rx_capr -= RX_SIZE;
            continue;
        }
        uint32_t flen = plen - 4;            /* strip CRC */
        if (flen > sizeof(rx_frame)) flen = sizeof(rx_frame);
        ring_read(rx_capr + 4, rx_frame, flen);
        rx_capr = (rx_capr + 4 + plen + 3) & ~3u;
        if (rx_capr >= RX_SIZE) rx_capr -= RX_SIZE;

        net_handle_frame(rx_frame, flen);
    }
    tcp_timers();
    /* CAPR is 16 bytes ahead of the internal read pointer on the RTL8139
     * (QEMU mirrors the chip): writing x makes the chip read from x+16,
     * so compensate to publish our actual read offset. */
    outw(io_base + R_CAPR, (uint16_t)(rx_capr - 0x10));
}

/* ---------------- transmit path ---------------- */

static void rtl_send_frame(const uint8_t* frame, uint32_t len) {
    if (len < 14 || len > TX_MAX) return;
    memcpy(tx_buffer, frame, len);
    uint32_t phys = mm_virt_to_phys((uint32_t)tx_buffer);
    int slot = tx_next;
    tx_next = (tx_next + 1) & 3;

    outl(io_base + R_TSAD0 + (uint32_t)slot * 4, phys);
    outl(io_base + R_TSD0 + (uint32_t)slot * 4, len);
    /* Wait for transmit OK (bit 15) so the buffer can be reused. */
    for (uint32_t n = 0; n < 200000; n++) {
        if (inl(io_base + R_TSD0 + (uint32_t)slot * 4) & 0x8000u) break;
    }
}

/* ---------------- Intel E1000 (82540EM) ---------------- */

static uint32_t e_rd(uint32_t off) { return e_mmio[off >> 2]; }
static void e_wr(uint32_t off, uint32_t v) { e_mmio[off >> 2] = v; }

/* Init runs before the kernel enables interrupts, so the PIT tick does not
 * advance here; use the POST port as a rough microsecond delay instead. */
static void e_delay_ms(uint32_t ms) {
    for (uint32_t i = 0; i < ms * 1000; i++) outb(0x80, 0);
}

static uint16_t e_eeprom_read(uint8_t addr) {
    e_wr(E_REG_EERD, ((uint32_t)addr << 8) | 0x1);
    for (uint32_t n = 0; n < 100000; n++) {
        uint32_t v = e_rd(E_REG_EERD);
        if (v & 0x2) return (uint16_t)(v >> 16);   /* done */
        if (!(v & 0x1)) break;                     /* start cleared, failed */
    }
    return 0xFFFF;
}

static void e_read_mac(void) {
    uint16_t w0 = e_eeprom_read(0);
    uint16_t w1 = e_eeprom_read(1);
    uint16_t w2 = e_eeprom_read(2);
    if (w0 != 0xFFFF) {
        mac_addr[0] = (uint8_t)(w0 & 0xFF);
        mac_addr[1] = (uint8_t)(w0 >> 8);
        mac_addr[2] = (uint8_t)(w1 & 0xFF);
        mac_addr[3] = (uint8_t)(w1 >> 8);
        mac_addr[4] = (uint8_t)(w2 & 0xFF);
        mac_addr[5] = (uint8_t)(w2 >> 8);
    } else {
        /* No EEPROM (or read failed): use the receive address registers. */
        uint32_t ral = e_rd(E_REG_RAL0), rah = e_rd(E_REG_RAH0);
        mac_addr[0] = (uint8_t)(ral & 0xFF);
        mac_addr[1] = (uint8_t)((ral >> 8) & 0xFF);
        mac_addr[2] = (uint8_t)((ral >> 16) & 0xFF);
        mac_addr[3] = (uint8_t)((ral >> 24) & 0xFF);
        mac_addr[4] = (uint8_t)(rah & 0xFF);
        mac_addr[5] = (uint8_t)((rah >> 8) & 0xFF);
    }
}

static void e1000_poll(void) {
    for (uint32_t guard = 0; guard < 64; guard++) {
        e1000_rx_desc_t* d = &e_rx_ring[e_rx_cur];
        if (!(d->status & E_RXD_STAT_DD)) break;
        uint16_t plen = d->length;
        uint8_t  errs = d->errors;
        int idx = e_rx_cur;
        d->status = 0;
        /* Hand the descriptor back to the hardware (RDT = last available). */
        e_wr(E_REG_RDT, (uint32_t)idx);
        e_rx_cur = (e_rx_cur + 1) % E_RX_DESC;

        if (errs || plen < 14) continue;
        uint32_t flen = plen;
        if (flen > sizeof(rx_frame)) flen = sizeof(rx_frame);
        memcpy(rx_frame, e_rx_buf[idx], flen);
        net_handle_frame(rx_frame, flen);
    }
    tcp_timers();
}

static void e1000_send(const uint8_t* frame, uint32_t len) {
    if (len < 14 || len > E_BUF_SIZE) return;
    int slot = e_tx_cur;
    memcpy(e_tx_buf[slot], frame, len);
    e_tx_ring[slot].addr = (uint64_t)mm_virt_to_phys((uint32_t)e_tx_buf[slot]);
    e_tx_ring[slot].length = (uint16_t)len;
    e_tx_ring[slot].cso = 0;
    e_tx_ring[slot].status = 0;
    e_tx_ring[slot].css = 0;
    e_tx_ring[slot].special = 0;
    e_tx_ring[slot].cmd = E_TXD_CMD_EOP | E_TXD_CMD_IFCS | E_TXD_CMD_RS;
    e_wr(E_REG_TDT, (uint32_t)((slot + 1) % E_TX_DESC));

    /* Wait for descriptor done so the buffer can be reused. */
    for (uint32_t n = 0; n < 1000000; n++) {
        if (e_tx_ring[slot].status & E_TXD_STAT_DD) break;
    }
    e_tx_ring[slot].status = 0;
    e_tx_cur = (slot + 1) % E_TX_DESC;
}

/* ---------------- virtio-net (legacy PCI, virtio 0.9.5) ---------------- */

#define VIRTIO_VENDOR      0x1AF4
#define VIRTIO_DEV_NET     0x1000
#define VIRTIO_NET_F_MAC   (1u << 5)

/* Legacy virtio PCI I/O register offsets (BAR0). */
#define VQ_HOST_FEATURES   0x00
#define VQ_GUEST_FEATURES  0x04
#define VQ_PFN             0x08
#define VQ_SIZE            0x0C
#define VQ_SELECT          0x0E
#define VQ_NOTIFY          0x10
#define VQ_STATUS          0x12
#define VQ_ISR             0x13
#define VQ_CONFIG          0x14            /* virtio-net: MAC at +0 */
#define VQ_RXQ             0
#define VQ_TXQ             1
#define VRX_DESC           16
#define VTX_DESC           8
#define VBUF_SIZE          2048
/* virtio-net prepends a header to every packet. With virtio 1.0 the header
 * includes num_buffers (12 bytes), which is what QEMU consumes even without
 * MRG_RXBUF; legacy mode uses the 10-byte form. */
#define VNET_HDR           12
#define VSTAT_ACK          0x01
#define VSTAT_DRV          0x02
#define VSTAT_DRVOK        0x04
#define VQ_F_WRITE         0x0002

/* Split virtqueue descriptor (16 bytes): 64-bit address as two 32-bit
 * words, 32-bit length, 16-bit flags, 16-bit next. */
typedef struct __attribute__((packed)) {
    uint32_t addr_lo, addr_hi;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vq_desc_t;

static uint16_t v_io;
static bool_t   v_modern;           /* modern (virtio 1.0) interface active */
static volatile uint8_t* v_notify;  /* notify region (modern) */
static uint32_t v_notify_mul;
static uint16_t v_notify_off[2];
static uint8_t* vq_base[2];      /* higher-half alias used by the CPU */
static uint32_t vq_phys[2];      /* physical queue base (device PFN) */
static uint16_t vq_qsize[2];
static uint32_t vq_used_off[2];
static uint32_t vq_pages[2];
static uint16_t v_avail_idx[2];
static uint16_t v_last_used[2];
static int      v_tx_cur;
static uint8_t  v_rx_buf[VRX_DESC][VBUF_SIZE] __attribute__((aligned(16)));
static uint8_t  v_tx_buf[VTX_DESC][VBUF_SIZE] __attribute__((aligned(16)));

static vq_desc_t* vq_desc(int q) { return (vq_desc_t*)vq_base[q]; }
static bool_t virtio_modern_init(uint8_t bus, uint8_t slot, uint8_t func);
static uint16_t*  vq_avail(int q) {
    return (uint16_t*)(vq_base[q] + (uint32_t)vq_qsize[q] * 16);
}
static uint8_t*   vq_used(int q) { return vq_base[q] + vq_used_off[q]; }

/* Legacy layout: descriptor table, then avail ring, then the used ring
 * aligned up to a 4KB boundary (the device computes the same offset). */
static bool_t vq_alloc(int q) {
    uint32_t qs = vq_qsize[q];
    uint32_t avail_end = qs * 16u + 6u + 2u * qs;
    uint32_t used_off = (avail_end + 4095u) & ~4095u;
    uint32_t total = used_off + 6u + 8u * qs;
    uint32_t pages = (total + PAGE_SIZE - 1u) / PAGE_SIZE;
    if (pages > 32) return false;

    uint8_t* mem = mm_alloc_pages(pages);
    if (!mem) return false;
    memset(mem, 0, pages * PAGE_SIZE);
    /* mm_alloc_pages hands back an identity address; access the queue
     * through the higher-half alias so the CPU view is explicit. */
    vq_phys[q] = (uint32_t)mem;
    vq_base[q] = (uint8_t*)(KERNEL_VBASE + (uint32_t)mem);
    vq_used_off[q] = used_off;
    vq_pages[q] = pages;
    v_avail_idx[q] = 0;
    v_last_used[q] = 0;
    return true;
}

/* Hand one descriptor index to the device and kick the queue. */
static void vq_kick(int q, uint16_t head) {
    uint16_t* av = vq_avail(q);
    av[2 + (v_avail_idx[q] % vq_qsize[q])] = head;
    __asm__ volatile ("" ::: "memory");
    v_avail_idx[q]++;
    av[1] = v_avail_idx[q];
    __asm__ volatile ("" ::: "memory");
    if (v_modern) {
        volatile uint16_t* nt =
            (volatile uint16_t*)(v_notify + v_notify_off[q] * v_notify_mul);
        *nt = (uint16_t)q;
    } else {
        outw(v_io + VQ_NOTIFY, (uint16_t)q);
    }
}

static void virtio_poll(void) {
    if (!v_modern) outw(v_io + VQ_NOTIFY, VQ_RXQ);   /* legacy re-arm */
    uint8_t* used = vq_used(VQ_RXQ);
    for (uint32_t guard = 0; guard < 64; guard++) {
        uint16_t uidx = *(volatile uint16_t*)(used + 2);
        if (v_last_used[VQ_RXQ] == uidx) break;
        uint32_t slot = v_last_used[VQ_RXQ] % vq_qsize[VQ_RXQ];
        uint32_t id = *(volatile uint32_t*)(used + 4 + slot * 8);
        uint32_t len = *(volatile uint32_t*)(used + 8 + slot * 8);
        v_last_used[VQ_RXQ]++;

        if (id < VRX_DESC && len > VNET_HDR) {
            uint32_t flen = len - VNET_HDR;
            if (flen > sizeof(rx_frame)) flen = sizeof(rx_frame);
            memcpy(rx_frame, v_rx_buf[id] + VNET_HDR, flen);
            net_handle_frame(rx_frame, flen);
        }
        /* Return the buffer so the device can fill it again. */
        if (id < VRX_DESC) vq_kick(VQ_RXQ, (uint16_t)id);
    }
    tcp_timers();
}

static void virtio_send(const uint8_t* frame, uint32_t len) {
    if (len < 14 || len > VBUF_SIZE - VNET_HDR) return;
    int slot = v_tx_cur;
    v_tx_cur = (v_tx_cur + 1) % VTX_DESC;

    memset(v_tx_buf[slot], 0, VNET_HDR);            /* zeroed net header */
    memcpy(v_tx_buf[slot] + VNET_HDR, frame, len);
    vq_desc_t* d = &vq_desc(VQ_TXQ)[slot];
    d->addr_lo = mm_virt_to_phys((uint32_t)v_tx_buf[slot]);
    d->addr_hi = 0;
    d->len = (uint32_t)(len + VNET_HDR);    d->flags = 0;
    d->next = 0;

    uint16_t before = *(volatile uint16_t*)(vq_used(VQ_TXQ) + 2);
    vq_kick(VQ_TXQ, (uint16_t)slot);
    /* Poll the used ring so the buffer is not reused before the device is
     * done with it (QEMU completes the frame on the next notify). */
    for (uint32_t n = 0; n < 200000; n++) {
        if (*(volatile uint16_t*)(vq_used(VQ_TXQ) + 2) != before) return;
        outb(0x80, 0);
    }
}

static bool_t virtio_init(void) {
    uint8_t bus = 0, slot = 0, func = 0;
    if (!pci_find(VIRTIO_VENDOR, VIRTIO_DEV_NET, &bus, &slot, &func))
        return false;
    /* Legacy virtio: subsystem device id 1 identifies the network device. */
    uint32_t subsys = pci_read32(bus, slot, func, 0x2C);
    if (((subsys >> 16) & 0xFFFF) != 1) return false;
    net_bus = bus; net_slot = slot; net_func = func;

    /* Prefer the modern (virtio 1.0) interface; fall back to legacy I/O. */
    v_modern = false;
    if (virtio_modern_init(bus, slot, func)) {
        v_modern = true;
        return true;
    }

    uint32_t bar = pci_read32(bus, slot, func, 0x10);
    if (!(bar & 1)) return false;
    v_io = (uint16_t)(bar & 0xFFFC);
    pci_enable_io_busmaster(bus, slot, func);

    outb(v_io + VQ_STATUS, 0);                       /* reset */
    outb(v_io + VQ_STATUS, VSTAT_ACK);
    outb(v_io + VQ_STATUS, VSTAT_ACK | VSTAT_DRV);

    uint32_t host = inl(v_io + VQ_HOST_FEATURES);
    uint32_t want = (host & VIRTIO_NET_F_MAC) ? VIRTIO_NET_F_MAC : 0;
    outl(v_io + VQ_GUEST_FEATURES, want);

    if (want & VIRTIO_NET_F_MAC) {
        for (int i = 0; i < 6; i++)
            mac_addr[i] = inb(v_io + VQ_CONFIG + (uint16_t)i);
    } else {
        mac_addr[0] = 0x52; mac_addr[1] = 0x54; mac_addr[2] = 0x00;
        mac_addr[3] = 0x12; mac_addr[4] = 0x34; mac_addr[5] = 0x56;
    }

    for (int q = 0; q < 2; q++) {
        outw(v_io + VQ_SELECT, (uint16_t)q);
        uint16_t qs = inw(v_io + VQ_SIZE);
        if (qs < 2 || qs > 1024) return false;
        vq_qsize[q] = qs;
        if (!vq_alloc(q)) return false;
        outl(v_io + VQ_PFN, vq_phys[q] >> 12);
    }

    /* Publish the receive buffers before the device goes live. */
    v_tx_cur = 0;
    for (int i = 0; i < VRX_DESC; i++) {
        vq_desc_t* d = &vq_desc(VQ_RXQ)[i];
        d->addr_lo = mm_virt_to_phys((uint32_t)v_rx_buf[i]);
        d->addr_hi = 0;
        d->len = VBUF_SIZE;
        d->flags = VQ_F_WRITE;
        d->next = 0;
    }
    for (int i = 0; i < VRX_DESC; i++) {
        uint16_t* av = vq_avail(VQ_RXQ);
        av[2 + i] = (uint16_t)i;
    }
    v_avail_idx[VQ_RXQ] = VRX_DESC;
    vq_avail(VQ_RXQ)[1] = v_avail_idx[VQ_RXQ];
    __asm__ volatile ("" ::: "memory");

    outb(v_io + VQ_STATUS, VSTAT_ACK | VSTAT_DRV | VSTAT_DRVOK);
    outw(v_io + VQ_NOTIFY, VQ_RXQ);
    return true;
}

/* ---------------- virtio-net (modern virtio 1.0 PCI) ---------------- */

#define VM_CAP_VENDOR      0x09
#define VM_CFG_COMMON      1
#define VM_CFG_NOTIFY      2
#define VM_CFG_ISR         3
#define VM_CFG_DEVICE      4

/* common configuration offsets (virtio 1.0, struct virtio_pci_common_cfg) */
#define VM_DEV_SELECT     0x00
#define VM_DEV_FEAT       0x04
#define VM_DRV_SELECT     0x08
#define VM_DRV_FEAT       0x0C
#define VM_STATUS         0x14
#define VM_QSELECT        0x16
#define VM_QSIZE          0x18
#define VM_QENABLE        0x1C
#define VM_QNOTIFY        0x1E
#define VM_QDESC          0x20
#define VM_QAVAIL         0x28
#define VM_QUSED          0x30

#define VM_ST_ACK         0x01
#define VM_ST_DRV         0x02
#define VM_ST_DRVOK       0x04
#define VM_ST_FEATOK      0x08

#define VM_MMIO_BASE      0xE1000000u
#define VM_MMIO_STRIDE    0x00010000u      /* 64KB window per BAR */
#define VM_MMIO_PAGES     16u

static volatile uint8_t* v_common;
static volatile uint8_t* v_devcfg;
static volatile uint8_t* v_isr;      /* ISR status byte (interrupt acknowledge) */

static uint32_t vm_rd32(uint32_t off) {
    return *(volatile uint32_t*)(v_common + off);
}
static void vm_wr32(uint32_t off, uint32_t v) {
    *(volatile uint32_t*)(v_common + off) = v;
}
static void vm_wr16(uint32_t off, uint16_t v) {
    *(volatile uint16_t*)(v_common + off) = v;
}
static uint16_t vm_rd16(uint32_t off) {
    return *(volatile uint16_t*)(v_common + off);
}
static void vm_wr64(uint32_t off, uint32_t lo, uint32_t hi) {
    vm_wr32(off, lo);
    vm_wr32(off + 4, hi);
}

/* Map one PCI memory BAR into a dedicated uncached 64KB window. */
static volatile uint8_t* vm_map_bar(uint8_t bus, uint8_t slot, uint8_t func,
                                    uint8_t bar) {
    uint32_t val = pci_read32(bus, slot, func, (uint8_t)(0x10 + bar * 4));
    if (val & 1u) return NULL;                     /* need a memory BAR */
    uint32_t phys = val & ~0xFu;
    if (!phys) return NULL;
    uint32_t virt = VM_MMIO_BASE + (uint32_t)bar * VM_MMIO_STRIDE;
    for (uint32_t i = 0; i < VM_MMIO_PAGES; i++) {
        if (!mm_map_page(phys + i * PAGE_SIZE, virt + i * PAGE_SIZE,
                         PAGE_KERNEL | PDE_PCD))
            return NULL;
    }
    return (volatile uint8_t*)virt;
}

/* Walk the PCI capability list and program the modern virtio queues.
 * Returns false when the device is legacy-only. */
static bool_t virtio_modern_init(uint8_t bus, uint8_t slot, uint8_t func) {
    uint16_t status = pci_read16(bus, slot, func, 0x06);
    if (!(status & 0x10)) return false;            /* no capability list */
    uint8_t cap = (uint8_t)(pci_read16(bus, slot, func, 0x34) & 0xFF);

    uint8_t common_bar = 0xFF, notify_bar = 0xFF, dev_bar = 0xFF;
    uint8_t isr_bar = 0xFF;
    uint32_t common_off = 0, notify_off = 0, dev_off = 0, isr_off = 0;
    for (int guard = 0; cap && guard < 32; guard++) {
        uint32_t h0 = pci_read32(bus, slot, func, cap);
        uint8_t id = (uint8_t)(h0 & 0xFF);
        uint8_t next = (uint8_t)((h0 >> 8) & 0xFF);
        if (id == VM_CAP_VENDOR) {
            uint8_t type = (uint8_t)((h0 >> 24) & 0xFF);     /* cfg_type */
            uint8_t bar = (uint8_t)(pci_read32(bus, slot, func,
                                               (uint8_t)(cap + 4)) & 0xFF);
            uint32_t off = pci_read32(bus, slot, func, (uint8_t)(cap + 8));
            uint32_t len = pci_read32(bus, slot, func, (uint8_t)(cap + 12));
            if (!len) len = 0x1000;
            if (type == VM_CFG_COMMON) { common_bar = bar; common_off = off; }
            else if (type == VM_CFG_NOTIFY) {
                notify_bar = bar; notify_off = off;
                v_notify_mul = pci_read32(bus, slot, func,
                                          (uint8_t)(cap + 16));
            } else if (type == VM_CFG_ISR) { isr_bar = bar; isr_off = off; }
            else if (type == VM_CFG_DEVICE) { dev_bar = bar; dev_off = off; }
        }
        cap = next;
    }
    if (common_bar == 0xFF || notify_bar == 0xFF) {
        serial_write("\n");
        return false;
    }

    volatile uint8_t* cb = vm_map_bar(bus, slot, func, common_bar);
    if (!cb) return false;
    volatile uint8_t* nb = (notify_bar == common_bar)
                           ? cb : vm_map_bar(bus, slot, func, notify_bar);
    if (!nb) return false;
    if (dev_bar != 0xFF) {
        volatile uint8_t* db = (dev_bar == common_bar) ? cb
                              : (dev_bar == notify_bar) ? nb
                              : vm_map_bar(bus, slot, func, dev_bar);
        if (db) v_devcfg = db + dev_off;
    }
    if (isr_bar != 0xFF) {
        volatile uint8_t* ib = (isr_bar == common_bar) ? cb
                              : (isr_bar == notify_bar) ? nb
                              : vm_map_bar(bus, slot, func, isr_bar);
        if (ib) v_isr = ib + isr_off;
    }
    v_common = cb + common_off;
    v_notify = nb + notify_off;

    /* Reset, then ACK + DRIVER. */
    *(volatile uint8_t*)(v_common + VM_STATUS) = 0;
    for (uint32_t n = 0; n < 100000; n++) {
        if (*(volatile uint8_t*)(v_common + VM_STATUS) == 0) break;
        outb(0x80, 0);
    }
    *(volatile uint8_t*)(v_common + VM_STATUS) = VM_ST_ACK;
    *(volatile uint8_t*)(v_common + VM_STATUS) = VM_ST_ACK | VM_ST_DRV;

    /* Negotiate MAC from the low 32-bit feature word. */
    vm_wr32(VM_DEV_SELECT, 0);
    uint32_t feats = vm_rd32(VM_DEV_FEAT);
    vm_wr32(VM_DEV_SELECT, 1);
    (void)vm_rd32(VM_DEV_FEAT);

    uint32_t want = (feats & VIRTIO_NET_F_MAC) ? VIRTIO_NET_F_MAC : 0;
    vm_wr32(VM_DRV_SELECT, 0);               /* driver features, low word */
    vm_wr32(VM_DRV_FEAT, want);
    vm_wr32(VM_DRV_SELECT, 1);               /* high word: VIRTIO_F_VERSION_1 */
    vm_wr32(VM_DRV_FEAT, 1u);

    *(volatile uint8_t*)(v_common + VM_STATUS) =
        VM_ST_ACK | VM_ST_DRV | VM_ST_FEATOK;
    if (!(*(volatile uint8_t*)(v_common + VM_STATUS) & VM_ST_FEATOK)) {
        *(volatile uint8_t*)(v_common + VM_STATUS) = 0;   /* needs reset */
        return false;
    }

    if ((want & VIRTIO_NET_F_MAC) && v_devcfg) {
        for (int i = 0; i < 6; i++) mac_addr[i] = v_devcfg[i];
    } else {
        mac_addr[0] = 0x52; mac_addr[1] = 0x54; mac_addr[2] = 0x00;
        mac_addr[3] = 0x12; mac_addr[4] = 0x34; mac_addr[5] = 0x56;
    }

    for (int q = 0; q < 2; q++) {
        vm_wr16(VM_QSELECT, (uint16_t)q);
        uint16_t qs = vm_rd16(VM_QSIZE);
        if (qs < 2 || qs > 1024) return false;
        vq_qsize[q] = qs;
        if (!vq_alloc(q)) return false;
        vm_wr64(VM_QDESC, vq_phys[q], 0);
        vm_wr64(VM_QAVAIL, vq_phys[q] + (uint32_t)qs * 16u, 0);
        vm_wr64(VM_QUSED, vq_phys[q] + vq_used_off[q], 0);
        v_notify_off[q] = vm_rd16(VM_QNOTIFY);
        vm_wr16(VM_QENABLE, 1);
    }

    v_tx_cur = 0;
    for (int i = 0; i < VRX_DESC; i++) {
        vq_desc_t* d = &vq_desc(VQ_RXQ)[i];
        d->addr_lo = mm_virt_to_phys((uint32_t)v_rx_buf[i]);
        d->addr_hi = 0;
        d->len = VBUF_SIZE;
        d->flags = VQ_F_WRITE;
        d->next = 0;
    }
    __asm__ volatile ("" ::: "memory");
    for (int i = 0; i < VRX_DESC; i++) vq_kick(VQ_RXQ, (uint16_t)i);

    *(volatile uint8_t*)(v_common + VM_STATUS) =
        VM_ST_ACK | VM_ST_DRV | VM_ST_FEATOK | VM_ST_DRVOK;
    *(volatile uint16_t*)(v_notify + v_notify_off[VQ_RXQ] * v_notify_mul) = 0;
    return true;
}

/* ---------------- driver dispatch ---------------- */

static void net_poll(void) {
    if (!present) return;
    if (driver == NET_DRV_E1000) e1000_poll();
    else if (driver == NET_DRV_VIRTIO) virtio_poll();
    else rtl_poll();
}

static void net_send_frame(const uint8_t* frame, uint32_t len) {
    if (!present) return;
    if (driver == NET_DRV_E1000) e1000_send(frame, len);
    else if (driver == NET_DRV_VIRTIO) virtio_send(frame, len);
    else rtl_send_frame(frame, len);
}

/* ---------------- interrupt plumbing ---------------- */

/* Clear the device's interrupt status so the level-triggered PCI line drops. */
static void net_ack_irq(void) {
    if (driver == NET_DRV_E1000) {
        e_wr(E_REG_ICR, 0xFFFFFFFFu);
    } else if (driver == NET_DRV_VIRTIO) {
        if (v_modern) {
            if (v_isr) (void)*v_isr;
        } else {
            (void)inb(v_io + VQ_ISR);       /* read to clear */
        }
    } else {
        outw(io_base + R_ISR, 0xFFFF);
    }
}

/* Runs with interrupts disabled: never touch the rings here. Just remember
 * that the device needs service and mask the line until net_tick() drains. */
static void net_irq_handler(registers_t* regs) {
    (void)regs;
    net_irq_count++;
    net_irq_pending = true;
    pic_mask(net_irq_line);
    net_ack_irq();
}

static bool_t arp_resolve(uint32_t ip, uint8_t* out) {
    if (arp_lookup(ip, out)) return true;
    uint8_t bcast[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    arp_send(1, ip, bcast);
    uint32_t deadline = pit_get_ticks() + 100;   /* ~1 second */
    while (pit_get_ticks() < deadline) {
        __asm__ volatile ("sti; hlt; cli");
        net_poll();
        if (arp_lookup(ip, out)) return true;
    }
    return false;
}

static uint32_t local_ip_for(uint32_t dst) {
    if (dst == NET_IP(127,0,0,1)) return dst;
    if (dst == 0xFFFFFFFFu) return 0;       /* DHCP: source 0.0.0.0 */
    return my_ip;
}

/* Build Ethernet + IPv4 around an already-formed transport payload. */
static bool_t net_send_ip_raw(uint8_t proto, uint32_t dst,
                              const uint8_t* payload, uint32_t plen) {
    if (!present) return false;

    uint32_t tot = 20 + plen;
    uint32_t srcip = local_ip_for(dst);

    if (dst == 0xFFFFFFFFu) {
        /* Broadcast (DHCP): Ethernet broadcast, no ARP, source 0.0.0.0. */
        uint8_t* f = out_frame;
        for (int i = 0; i < 6; i++) f[i] = 0xFF;
        memcpy(f + 6, mac_addr, 6);
        put16be(f + 12, ETH_TYPE_IP);
        uint8_t* ip = f + 14;
        memset(ip, 0, 20);
        ip[0] = 0x45;
        ip[8] = 64;
        ip[9] = proto;
        memcpy(ip + 12, &srcip, 4);
        memcpy(ip + 16, &dst, 4);
        put16be(ip + 2, (uint16_t)tot);
        put16be(ip + 4, 0x1234);
        put16be(ip + 10, net_cksum(ip, 20, 0));
        if (plen) memcpy(ip + 20, payload, plen);
        net_send_frame(f, 14 + tot);
        return true;
    }

    if (dst == my_ip || dst == NET_IP(127,0,0,1)) {
        /* Loopback: hand the datagram to our own receive path. Copy first
         * because ip_handle (and the replies it sends) reuse out_frame. */
        uint8_t* ip = loop_frame;
        memset(ip, 0, 20);
        ip[0] = 0x45;
        ip[8] = 64;
        ip[9] = proto;
        memcpy(ip + 12, &srcip, 4);
        memcpy(ip + 16, &dst, 4);
        put16be(ip + 2, (uint16_t)tot);
        put16be(ip + 4, 0x1234);
        put16be(ip + 10, net_cksum(ip, 20, 0));
        if (plen) memcpy(ip + 20, payload, plen);
        ip_handle(ip, tot);
        return true;
    }

    uint8_t next_hop = ((dst & my_mask) == (my_ip & my_mask)) ? 0 : 1;
    uint32_t hop = next_hop ? gateway : dst;
    uint8_t dmac[6];
    if (!arp_resolve(hop, dmac)) {
        /* QEMU's user-mode network (slirp) accepts IP frames addressed to
         * the virtual gateway without ARP; broadcast is a safe fallback. */
        uint8_t bcast[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        memcpy(dmac, bcast, 6);
    }

    uint8_t* f = out_frame;
    memcpy(f, dmac, 6);
    memcpy(f + 6, mac_addr, 6);
    put16be(f + 12, ETH_TYPE_IP);

    uint8_t* ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    ip[8] = 64;
    ip[9] = proto;
    memcpy(ip + 12, &srcip, 4);
    memcpy(ip + 16, &dst, 4);
    put16be(ip + 2, (uint16_t)tot);
    put16be(ip + 4, 0x1234);                /* id */
    put16be(ip + 10, net_cksum(ip, 20, 0));
    if (plen) memcpy((void*)(ip + 20), payload, plen);

    net_send_frame(f, 14 + tot);
    return true;
}

/* UDP convenience: prepend the 8-byte header, then send the IPv4 packet. */
static bool_t net_send_ip(uint8_t proto, uint32_t dst,
                          const uint8_t* payload, uint32_t plen,
                          uint16_t src_port, uint16_t dst_port) {
    if (proto != 17)                       /* raw ICMP and friends */
        return net_send_ip_raw(proto, dst, payload, plen);
    if (plen > 512) plen = 512;
    put16be(udp_hdr + 0, src_port);
    put16be(udp_hdr + 2, dst_port);
    put16be(udp_hdr + 4, (uint16_t)(8 + plen));
    put16be(udp_hdr + 6, 0);                /* checksum optional in IPv4 */
    if (plen) memcpy(udp_hdr + 8, payload, plen);
    return net_send_ip_raw(proto, dst, udp_hdr, 8 + plen);
}

/* ---------------- DHCP client ---------------- */

static bool_t   dhcp_seen;
static uint8_t  dhcp_type;
static uint32_t dhcp_yiaddr, dhcp_server, dhcp_mask, dhcp_gw, dhcp_dns;

static void dhcp_input(const uint8_t* b, uint32_t len) {
    if (len < 240) return;
    if (memcmp(b + 236, "\x63\x82\x53\x63", 4) != 0) return;
    memcpy(&dhcp_yiaddr, b + 16, 4);
    dhcp_type = 0;
    dhcp_server = dhcp_mask = dhcp_gw = dhcp_dns = 0;

    uint32_t i = 240;
    while (i + 2 <= len) {
        uint8_t code = b[i];
        if (code == 0) { i++; continue; }
        if (code == 255) break;
        uint8_t olen = b[i + 1];
        if (i + 2 + olen > len) break;
        const uint8_t* v = b + i + 2;
        if (code == 53 && olen >= 1) dhcp_type = v[0];
        else if (code == 1 && olen >= 4) memcpy(&dhcp_mask, v, 4);
        else if (code == 3 && olen >= 4) memcpy(&dhcp_gw, v, 4);
        else if (code == 6 && olen >= 4) memcpy(&dhcp_dns, v, 4);
        else if (code == 54 && olen >= 4) memcpy(&dhcp_server, v, 4);
        i += 2 + olen;
    }
    dhcp_seen = true;
}

static void dhcp_build(uint8_t* p, uint8_t msgtype,
                       uint32_t reqip, uint32_t server) {
    memset(p, 0, 300);
    p[0] = 1;                  /* BOOTREQUEST */
    p[1] = 1;                  /* Ethernet */
    p[2] = 6;                  /* hardware address length */
    uint32_t xid = 0x4D554F53u;
    memcpy(p + 4, &xid, 4);
    p[10] = 0x80;              /* broadcast flag */
    memcpy(p + 28, mac_addr, 6);
    memcpy(p + 236, "\x63\x82\x53\x63", 4);

    int i = 240;
    p[i++] = 53; p[i++] = 1; p[i++] = msgtype;
    if (reqip) {
        p[i++] = 50; p[i++] = 4; memcpy(p + i, &reqip, 4); i += 4;
    }
    if (server) {
        p[i++] = 54; p[i++] = 4; memcpy(p + i, &server, 4); i += 4;
    }
    p[i++] = 55; p[i++] = 3; p[i++] = 1; p[i++] = 3; p[i++] = 6;
    p[i++] = 255;
}

/* Poll for a DHCP reply for up to `ms` milliseconds. Kernel init still runs
 * with interrupts disabled, and a pure polling loop starves QEMU's main loop
 * (slirp never answers, and the e1000 keeps the first packets in its net
 * queue for ~1s). Sleeping one PIT tick per iteration lets it run. */
static void dhcp_wait(uint32_t ms) {
    uint32_t ticks = (ms + 9) / 10;
    for (uint32_t t = 0; t < ticks && !dhcp_seen; t++) {
        __asm__ volatile ("sti; hlt; cli");
        for (uint32_t k = 0; k < 20; k++) net_poll();
    }
}

static bool_t dhcp_run(void) {
    uint8_t bootp[300];

    dhcp_seen = false;
    dhcp_build(bootp, 1, 0, 0);              /* DISCOVER */
    net_send_ip(17, 0xFFFFFFFFu, bootp, 300, 68, 67);
    dhcp_wait(1500);
    if (!dhcp_seen || dhcp_type != 2 || dhcp_yiaddr == 0) return false;

    uint32_t offer = dhcp_yiaddr;
    uint32_t server = dhcp_server;

    dhcp_seen = false;
    dhcp_build(bootp, 3, offer, server);     /* REQUEST */
    net_send_ip(17, 0xFFFFFFFFu, bootp, 300, 68, 67);
    dhcp_wait(500);
    if (!dhcp_seen || dhcp_type != 5) return false;

    my_ip = dhcp_yiaddr;
    if (dhcp_mask) my_mask = dhcp_mask;
    if (dhcp_gw) gateway = dhcp_gw;
    return true;
}

/* ---------------- TCP (minimal client + loopback server) ---------------- */

static uint16_t tcp_cksum(uint32_t src, uint32_t dst,
                          const uint8_t* seg, uint32_t len) {
    uint8_t ph[12];
    memcpy(ph, &src, 4);
    memcpy(ph + 4, &dst, 4);
    ph[8] = 0;
    ph[9] = 6;
    ph[10] = (uint8_t)(len >> 8);
    ph[11] = (uint8_t)len;
    uint32_t sum = 0;
    for (int i = 0; i < 12; i += 2)
        sum += (uint16_t)((ph[i] << 8) | ph[i + 1]);
    return net_cksum(seg, len, sum);
}

/* Monotonic millisecond clock for the timestamp option (100Hz PIT). */
static uint32_t tcp_tsval(void) {
    return pit_get_ticks() * 10u;
}

/* Append TCP options to `o` (max 40 bytes). SYN offers MSS, SACK-permitted,
 * a timestamp and window scale; other segments carry a timestamp and, when
 * the peer allows it, SACK blocks for out-of-order data. */
static uint32_t tcp_build_opts(net_sock_t* s, uint8_t* o, bool_t syn,
                               bool_t want_sack) {
    uint32_t n = 0;
    if (syn) {
        o[n++] = 2; o[n++] = 4;
        put16be(o + n, TCP_MSS); n += 2;        /* MSS */
        o[n++] = 4; o[n++] = 2;                 /* SACK permitted */
        if (s->ts_ok) {
            o[n++] = 1; o[n++] = 1;             /* NOPs align the TS option */
            o[n++] = 8; o[n++] = 10;
            put32be(o + n, tcp_tsval()); n += 4;
            put32be(o + n, s->ts_recent); n += 4;
        }
        o[n++] = 3; o[n++] = 3;
        o[n++] = (uint8_t)(s->rcv_shift & 0x0F);
        o[n++] = 0;                             /* end of options */
    } else {
        if (s->ts_ok) {
            o[n++] = 8; o[n++] = 10;
            put32be(o + n, tcp_tsval()); n += 4;
            put32be(o + n, s->ts_recent); n += 4;
        }
        if (want_sack && s->sack_ok) {
            o[n++] = 5;                         /* SACK, length patched below */
            uint32_t lp = n++;
            int blocks = 0;
            for (int i = 0; i < TCP_RXQ_MAX && blocks < 2; i++) {
                if (!s->rxq[i].used || !s->rxq[i].len) continue;
                if ((int32_t)(s->rxq[i].seq - s->rcv_nxt) < 0) continue;
                put32be(o + n, s->rxq[i].seq); n += 4;
                put32be(o + n, s->rxq[i].seq + s->rxq[i].len); n += 4;
                blocks++;
            }
            if (blocks) {
                o[lp] = (uint8_t)(2 + 8 * blocks);
            } else {
                n -= 2;                         /* nothing to report: omit */
            }
        }
    }
    while ((n & 3u) && n < 40) o[n++] = 1;      /* pad to a word boundary */
    return n;
}

/* Build and transmit one TCP segment without touching retransmission state. */
static void tcp_emit(net_sock_t* s, uint32_t seq, uint32_t ack,
                     uint8_t flags, const uint8_t* data, uint32_t len) {
    if (len > 512) len = 512;
    uint8_t* t = tcp_seg;
    put16be(t + 0, s->lport);
    put16be(t + 2, s->rport);
    put32be(t + 4, seq);
    put32be(t + 8, ack);

    uint8_t opts[40];
    uint32_t optlen = tcp_build_opts(s, opts,
                                     (flags & TCP_F_SYN) != 0,
                                     (flags & TCP_F_ACK) != 0);
    uint32_t hdr = 20 + optlen;
    t[12] = (uint8_t)(((hdr / 4) & 0x0F) << 4);
    t[13] = flags;
    put16be(t + 14, (uint16_t)(2048u >> s->rcv_shift));  /* advertised window */
    put16be(t + 16, 0);
    put16be(t + 18, 0);
    if (optlen) memcpy(t + 20, opts, optlen);
    if (len) memcpy(t + hdr, data, len);
    put16be(t + 16, tcp_cksum(local_ip_for(s->rip), s->rip, t, hdr + len));
    net_send_ip_raw(6, s->rip, t, hdr + len);
}

/* Enqueue a sequence-space segment for retransmission and send it now. */
static void tcp_send_seg(net_sock_t* s, uint32_t seq, uint32_t ack,
                         uint8_t flags, const uint8_t* data, uint32_t len) {
    tcp_emit(s, seq, ack, flags, data, len);

    if (len == 0 && !(flags & (TCP_F_SYN | TCP_F_FIN))) return;
    if (s->q_count >= TXQ_MAX) return;          /* queue full: drop new */
    int idx = (s->q_head + s->q_count) % TXQ_MAX;
    s->txq[idx].used = true;
    s->txq[idx].sacked = false;
    s->txq[idx].seq = seq;
    s->txq[idx].end = seq + len +
                      ((flags & TCP_F_SYN) ? 1u : 0u) +
                      ((flags & TCP_F_FIN) ? 1u : 0u);
    s->txq[idx].flags = flags;
    s->txq[idx].len = (uint16_t)(len > TCP_MSS ? TCP_MSS : len);
    if (s->txq[idx].len) memcpy(s->txq[idx].data, data, s->txq[idx].len);
    if (s->q_count == 0) {
        s->rto = TCP_RTO_MIN;
        s->q_retries = 0;
        s->q_deadline = pit_get_ticks() + s->rto;
    }
    s->q_count++;
}

/* First queue entry the peer has not reported as received (SACK-aware).
 * Falls back to the head when every entry is sacked. */
static int tcp_first_unsacked(net_sock_t* s) {
    for (int k = 0; k < s->q_count; k++) {
        int idx = (s->q_head + k) % TXQ_MAX;
        if (!s->txq[idx].sacked) return idx;
    }
    return s->q_head;
}

/* ---- CUBIC congestion avoidance -----------------------------------------
 * Integer-only CUBIC with C=0.4 and beta=0.7 (Linux defaults). The window is
 * tracked in bytes; the curve is evaluated in MSS units from the reduction
 * tick, so no floating point is involved. */
static uint32_t icbrt(uint32_t n) {
    uint32_t x = 0;
    while (x < 1000u) {
        uint32_t c = (x + 1u) * (x + 1u) * (x + 1u);
        if (c > n) break;
        x++;
    }
    return x;
}

/* Loss response: remember W_max, shrink by beta=0.7 and arm the cubic curve.
 * K = cbrt(0.75*W_max) seconds, in PIT ticks; the 1e6 scale keeps two
 * decimals of the root so small windows still get a sensible K. */
static void tcp_cubic_reduce(net_sock_t* s) {
    s->cubic_wmax = s->cwnd;
    s->ssthresh = s->cwnd > TCP_MSS * 2u
                  ? s->cwnd * 7u / 10u : TCP_MSS * 2u;
    s->cwnd = s->ssthresh;
    uint32_t wm_mss = s->cubic_wmax / TCP_MSS;
    s->cubic_k = icbrt((3u * wm_mss * 1000000u) / 4u);
    s->cubic_epoch = pit_get_ticks();
    s->cubic_acc = 0;
    s->cubic_mode = true;
}

/* CUBIC target in bytes: W_max + 0.4*(dt_seconds)^3 MSS. dt is in ticks
 * relative to K; the cubic term in milli-MSS is dt^3/2500. */
static uint32_t tcp_cubic_target(const net_sock_t* s, uint32_t now) {
    int32_t dt = (int32_t)(now - s->cubic_epoch) - (int32_t)s->cubic_k;
    if (dt > 1000) dt = 1000;
    if (dt < -1000) dt = -1000;
    int32_t cube = dt * dt * dt;
    int32_t milli = cube / 2500;
    int32_t grow = milli * (int32_t)TCP_MSS / 1000;
    int32_t target = (int32_t)s->cubic_wmax + grow;
    if (target < (int32_t)TCP_MSS) target = (int32_t)TCP_MSS;
    if (target > (int32_t)TCP_CWND_MAX * 2) target = (int32_t)TCP_CWND_MAX * 2;
    return (uint32_t)target;
}

/* Congestion avoidance: below the cubic curve fall back to the TCP-friendly
 * Reno increment; above it, require cwnd/target-deficit ACKs per extra MSS. */
static void tcp_cubic_grow(net_sock_t* s, uint32_t now) {
    uint32_t target = tcp_cubic_target(s, now);
    if (target <= s->cwnd) {
        s->cwnd += (TCP_MSS * TCP_MSS) / (s->cwnd ? s->cwnd : TCP_MSS);
    } else {
        s->cubic_acc += target - s->cwnd;
        if (s->cubic_acc >= s->cwnd) {
            s->cubic_acc -= s->cwnd;
            s->cwnd += TCP_MSS;
        }
    }
    if (s->cwnd > TCP_CWND_MAX) s->cwnd = TCP_CWND_MAX;
}

/* ACK processing: advance snd_una, retire acknowledged queue entries and
 * grow the congestion window (slow start / congestion avoidance). Three
 * duplicate ACKs retransmit the first unsacked segment immediately (fast
 * retransmit) and enter fast recovery instead of waiting for the RTO. */
static void tcp_ack(net_sock_t* s, uint32_t ack) {
    if ((int32_t)(ack - s->snd_una) < 0) return;

    if (ack == s->snd_una) {
        if (s->q_count > 0 && !s->fast_recover) {
            if (++s->dupacks >= 3) {
                s->fast_recover = true;
                s->dupacks = 0;
                tcp_cubic_reduce(s);
                s->cwnd += TCP_MSS * 3;
                if (s->cwnd > TCP_CWND_MAX) s->cwnd = TCP_CWND_MAX;
                int h = tcp_first_unsacked(s);
                uint32_t a = (s->txq[h].flags & TCP_F_SYN) ? 0 : s->rcv_nxt;
                s->q_retries = 0;
                s->rto = TCP_RTO_MIN;
                s->q_deadline = pit_get_ticks() + s->rto;
                tcp_emit(s, s->txq[h].seq, a, s->txq[h].flags,
                         s->txq[h].data, s->txq[h].len);
            }
        } else if (s->fast_recover) {
            s->cwnd += TCP_MSS;             /* inflate while recovering */
            if (s->cwnd > TCP_CWND_MAX) s->cwnd = TCP_CWND_MAX;
        }
        return;
    }

    s->snd_una = ack;
    s->dupacks = 0;
    bool_t exited_recovery = s->fast_recover;
    if (s->fast_recover) {
        s->cwnd = s->ssthresh;              /* exit fast recovery */
        s->fast_recover = false;
    }

    while (s->q_count > 0) {
        int h = s->q_head;
        if ((int32_t)(ack - s->txq[h].end) < 0) break;
        s->txq[h].used = false;
        s->q_head = (h + 1) % TXQ_MAX;
        s->q_count--;
        s->q_retries = 0;
    }
    if (s->q_count > 0) {
        s->rto = TCP_RTO_MIN;
        s->q_deadline = pit_get_ticks() + s->rto;
    }

    if (exited_recovery) return;            /* window already deflated */
    if (s->cwnd >= s->ssthresh) {
        if (s->cubic_mode) tcp_cubic_grow(s, pit_get_ticks());
        else s->cwnd += (TCP_MSS * TCP_MSS) / (s->cwnd ? s->cwnd : TCP_MSS);
    } else {
        s->cwnd += TCP_MSS;
    }
    if (s->cwnd > TCP_CWND_MAX) s->cwnd = TCP_CWND_MAX;
}

/* RTO timer: retransmit the first unsacked queue entry with exponential
 * backoff; collapse the congestion window on every timeout. */
static void tcp_timers(void) {
    uint32_t now = pit_get_ticks();
    int n = NET_FD_MAX - NET_FD_BASE;
    for (int i = 0; i < n; i++) {
        net_sock_t* s = &socks[i];
        if (!s->used || s->type != NET_SOCK_STREAM || s->q_count == 0) continue;
        if ((int32_t)(now - s->q_deadline) < 0) continue;

        if (s->snd_wnd == 0) {
            /* Zero window: send a one-byte persist probe without shrinking
             * the congestion window or ever giving up on the connection. */
            int h = tcp_first_unsacked(s);
            uint32_t ack = (s->txq[h].flags & TCP_F_SYN) ? 0 : s->rcv_nxt;
            s->q_deadline = now + TCP_RTO_MAX;
            tcp_emit(s, s->txq[h].seq, ack,
                     s->txq[h].flags | TCP_F_ACK, s->txq[h].data,
                     s->txq[h].len ? 1u : 0u);
            continue;
        }

        if (s->q_retries >= TCP_RETRIES) {
            s->q_count = 0;
            s->tcp_state = TCP_CLOSED;
            s->used = false;
            continue;
        }
        s->q_retries++;
        tcp_cubic_reduce(s);
        s->cwnd = TCP_MSS;
        s->dupacks = 0;
        s->fast_recover = false;
        s->rto = s->rto < TCP_RTO_MAX / 2 ? s->rto * 2 : TCP_RTO_MAX;

        int h = tcp_first_unsacked(s);
        uint32_t ack = (s->txq[h].flags & TCP_F_SYN) ? 0 : s->rcv_nxt;
        s->q_deadline = now + s->rto;
        tcp_emit(s, s->txq[h].seq, ack, s->txq[h].flags,
                 s->txq[h].data, s->txq[h].len);
    }
}

static net_sock_t* tcp_find(uint32_t dst, uint16_t sport, uint16_t dport,
                            int* listener_id) {
    net_sock_t* found = NULL;
    if (listener_id) *listener_id = -1;
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        net_sock_t* s = &socks[i];
        if (!s->used || s->type != NET_SOCK_STREAM || s->lport != dport) continue;
        if (s->tcp_state == TCP_LISTEN) {
            if (listener_id) *listener_id = i;
            continue;
        }
        if (s->rport == sport && s->rip == dst) found = s;
    }
    return found;
}

static net_sock_t* tcp_new_sock(void) {
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        if (socks[i].used) continue;
        memset(&socks[i], 0, sizeof(socks[i]));
        socks[i].used = true;
        socks[i].type = NET_SOCK_STREAM;
        socks[i].proto = 6;
        socks[i].parent = -1;
        socks[i].unix_peer = -1;
        socks[i].rcv_shift = 4;
        return &socks[i];
    }
    return NULL;
}

/* Reset the receive queue and delivery cursor to the current ACK sequence. */
static void tcp_rx_reset(net_sock_t* s) {
    for (int i = 0; i < TCP_RXQ_MAX; i++) {
        s->rxq[i].used = false;
        s->rxq[i].len = 0;
    }
    s->rx_delivered = s->rcv_nxt;
}

/* Accept one segment into the receive queue. Bytes below rcv_nxt are
 * trimmed, duplicates/overlaps are dropped, and rcv_nxt advances over any
 * now-contiguous run of queued segments. Returns false if the queue is full. */
static bool_t tcp_rx_store(net_sock_t* s, uint32_t seq,
                           const uint8_t* data, uint32_t dlen) {
    if (dlen == 0) return true;
    if (dlen > TCP_MSS) dlen = TCP_MSS;

    if ((int32_t)(seq - s->rcv_nxt) < 0) {
        uint32_t skip = s->rcv_nxt - seq;
        if (skip >= dlen) return true;          /* wholly duplicate */
        data += skip;
        dlen -= skip;
        seq = s->rcv_nxt;
    }
    if ((uint32_t)(seq - s->rcv_nxt) > 2048u) return false;

    for (int i = 0; i < TCP_RXQ_MAX; i++) {
        if (!s->rxq[i].used) continue;
        uint32_t es = s->rxq[i].seq;
        uint32_t ee = es + s->rxq[i].len;
        if (seq < ee && es < seq + dlen) return true;  /* overlap */
    }

    int slot = -1;
    for (int i = 0; i < TCP_RXQ_MAX; i++)
        if (!s->rxq[i].used) { slot = i; break; }
    if (slot < 0) return false;

    s->rxq[slot].used = true;
    s->rxq[slot].seq = seq;
    s->rxq[slot].len = (uint16_t)dlen;
    memcpy(s->rxq[slot].data, data, dlen);

    bool_t progressed = true;
    uint32_t nxt = s->rcv_nxt;
    while (progressed) {
        progressed = false;
        for (int i = 0; i < TCP_RXQ_MAX; i++) {
            if (!s->rxq[i].used || !s->rxq[i].len) continue;
            if (s->rxq[i].seq == nxt) {
                nxt = s->rxq[i].seq + s->rxq[i].len;
                progressed = true;
            }
        }
    }
    s->rcv_nxt = nxt;
    return true;
}

/* Hand the next in-order bytes to the caller. A partial read shrinks the
 * queued segment so the rest is returned on the next call. */
static int tcp_rx_take(net_sock_t* s, void* buf, uint32_t maxlen) {
    if (maxlen == 0) return 0;
    for (int i = 0; i < TCP_RXQ_MAX; i++) {
        if (!s->rxq[i].used || s->rxq[i].seq != s->rx_delivered) continue;
        uint32_t n = s->rxq[i].len;
        if (n > maxlen) n = maxlen;
        memcpy(buf, s->rxq[i].data, n);
        s->rx_delivered += n;
        if (n == s->rxq[i].len) {
            s->rxq[i].used = false;
            s->rxq[i].len = 0;
        } else {
            s->rxq[i].seq += n;
            s->rxq[i].len = (uint16_t)(s->rxq[i].len - n);
            memmove(s->rxq[i].data, s->rxq[i].data + n, s->rxq[i].len);
        }
        return (int)n;
    }
    return 0;
}

/* Synthetic out-of-order check (no network I/O): queue segments 3-2-1 and
 * verify that they are delivered as 1-2-3 with partial reads. */
static bool_t tcp_reorder_selftest(void) {
    net_sock_t* s = tcp_new_sock();
    if (!s) return false;
    s->tcp_state = TCP_ESTAB;
    s->rcv_nxt = 1000;
    tcp_rx_reset(s);

    static const uint8_t a[] = "0123456789";
    static const uint8_t b[] = "ABCDEFGHIJ";
    static const uint8_t c[] = "KLMNOPQRST";
    tcp_rx_store(s, 1020, c, 10);
    tcp_rx_store(s, 1010, b, 10);
    tcp_rx_store(s, 1000, a, 10);

    bool_t ok = (s->rcv_nxt == 1030);
    char out[64];
    int total = 0;
    int n;
    while ((n = tcp_rx_take(s, out + total, 6)) > 0) total += n;
    s->used = false;

    if (!ok || total != 30) return false;
    static const char want[] = "0123456789ABCDEFGHIJKLMNOPQRST";
    for (int i = 0; i < 30; i++) if (out[i] != want[i]) return false;
    return true;
}

/* Parsed TCP options that matter to this stack. */
typedef struct {
    uint8_t ws;             /* window-scale shift, 0xFF when absent */
    bool_t  sack_ok;        /* 4: SACK permitted */
    bool_t  has_ts;         /* 8: timestamp present */
    uint32_t tsval;         /* peer's TSval */
} tcp_opts_t;

static void tcp_parse_opts(const uint8_t* opt, uint32_t n, tcp_opts_t* out) {
    memset(out, 0, sizeof(*out));
    out->ws = 0xFF;
    for (uint32_t i = 0; i < n; ) {
        uint8_t kind = opt[i];
        if (kind == 0) break;               /* end of options */
        if (kind == 1) { i++; continue; }   /* NOP */
        if (i + 1 >= n) break;
        uint8_t olen = opt[i + 1];
        if (olen < 2 || i + olen > n) break;
        if (kind == 3 && olen == 3) {
            out->ws = (uint8_t)(opt[i + 2] & 0x0F);
        } else if (kind == 4 && olen == 2) {
            out->sack_ok = true;
        } else if (kind == 8 && olen == 10) {
            out->has_ts = true;
            out->tsval = be32(opt + i + 2);
        }
        i += olen;
    }
}

/* Mark queued segments covered by the peer's SACK blocks (kind 5). Each
 * block is a received range [left, right); entries fully inside it are
 * already in the peer's hands and are skipped on retransmit. */
static void tcp_process_sack(net_sock_t* s, const uint8_t* opt, uint32_t n) {
    for (uint32_t i = 0; i < n; ) {
        uint8_t kind = opt[i];
        if (kind == 0) break;
        if (kind == 1) { i++; continue; }
        if (i + 1 >= n) break;
        uint8_t olen = opt[i + 1];
        if (olen < 2 || i + olen > n) break;
        if (kind == 5) {
            for (uint32_t b = i + 2; b + 8 <= i + olen; b += 8) {
                uint32_t left = be32(opt + b);
                uint32_t right = be32(opt + b + 4);
                if ((int32_t)(right - left) <= 0) continue;
                for (int k = 0; k < s->q_count; k++) {
                    int idx = (s->q_head + k) % TXQ_MAX;
                    int32_t ds = (int32_t)(s->txq[idx].seq - left);
                    int32_t de = (int32_t)(s->txq[idx].end - right);
                    if (ds >= 0 && de <= 0) s->txq[idx].sacked = true;
                }
            }
        }
        i += olen;
    }
}

static void tcp_input(uint32_t src, uint32_t dst,
                      const uint8_t* seg, uint32_t len) {
    (void)dst;
    if (len < 20) return;
    uint16_t sport = be16(seg + 0);
    uint16_t dport = be16(seg + 2);
    uint32_t seq = be32(seg + 4);
    uint32_t ack = be32(seg + 8);
    uint32_t off = (uint32_t)(seg[12] >> 4) * 4;
    if (off < 20 || off > len) return;
    uint8_t flags = seg[13];
    const uint8_t* data = seg + off;
    uint32_t dlen = len - off;
    tcp_opts_t opt;
    memset(&opt, 0, sizeof(opt));
    opt.ws = 0xFF;
    if (off > 20) tcp_parse_opts(seg + 20, off - 20, &opt);

    int listener_id = -1;
    net_sock_t* s = tcp_find(src, sport, dport, &listener_id);

    if (!s) {
        bool_t echo = (dport == 7);
        if (listener_id >= 0 && (flags & TCP_F_SYN) && !(flags & TCP_F_ACK)) {
            net_sock_t* child = tcp_new_sock();
            if (!child) return;
            child->lport = dport;
            child->bound = true;
            child->connected = true;
            child->rip = src;
            child->rport = sport;
            child->parent = listener_id;
            child->rcv_nxt = seq + 1;
            tcp_rx_reset(child);
            child->snd_nxt = 0x20000000u + (uint32_t)(child - socks) * 0x1000u;
            child->snd_una = child->snd_nxt;
            child->cwnd = TCP_MSS;
            child->ssthresh = TCP_CWND_MAX;
            child->rcv_shift = 4;
            child->snd_shift = (opt.ws != 0xFF) ? opt.ws : 0;
            child->sack_ok = opt.sack_ok;
            child->ts_ok = opt.has_ts;
            child->ts_recent = opt.tsval;
            child->tcp_state = TCP_SYN_RCVD;
            /* Consume the SYN sequence number before transmitting: loopback
             * delivers the reply synchronously, so the peer's ACK can arrive
             * inside this call and must see the updated snd_nxt. */
            uint32_t cseq = child->snd_nxt;
            child->snd_nxt = cseq + 1;
            tcp_send_seg(child, cseq, child->rcv_nxt,
                         TCP_F_SYN | TCP_F_ACK, NULL, 0);
        } else if (echo && (flags & TCP_F_SYN) && !(flags & TCP_F_ACK)) {
            net_sock_t* child = tcp_new_sock();
            if (!child) return;
            child->lport = dport;
            child->bound = true;
            child->connected = true;
            child->rip = src;
            child->rport = sport;
            child->parent = -1;
            child->echo_mode = true;
            child->rcv_nxt = seq + 1;
            tcp_rx_reset(child);
            child->snd_nxt = 0x30000000u + (uint32_t)(child - socks) * 0x1000u;
            child->snd_una = child->snd_nxt;
            child->cwnd = TCP_MSS;
            child->ssthresh = TCP_CWND_MAX;
            child->rcv_shift = 4;
            child->snd_shift = (opt.ws != 0xFF) ? opt.ws : 0;
            child->sack_ok = opt.sack_ok;
            child->ts_ok = opt.has_ts;
            child->ts_recent = opt.tsval;
            child->tcp_state = TCP_SYN_RCVD;
            uint32_t cseq = child->snd_nxt;
            child->snd_nxt = cseq + 1;
            tcp_send_seg(child, cseq, child->rcv_nxt,
                         TCP_F_SYN | TCP_F_ACK, NULL, 0);
        }
        return;
    }

    if (flags & TCP_F_RST) {
        s->used = false;
        return;
    }

    if ((flags & TCP_F_SYN) && opt.ws != 0xFF)
        s->snd_shift = opt.ws;          /* client learns WS from SYN-ACK */
    if (flags & TCP_F_SYN) {
        /* Negotiated options come from the SYN/SYN-ACK only. */
        s->sack_ok = opt.sack_ok;
        s->ts_ok = opt.has_ts;
        s->ts_recent = opt.tsval;
    } else if (s->ts_ok && opt.has_ts) {
        s->ts_recent = opt.tsval;
    }

    if (flags & TCP_F_ACK) {
        if (off > 20) tcp_process_sack(s, seg + 20, off - 20);
        tcp_ack(s, ack);
        uint16_t wnd = be16(seg + 14);
        if (wnd || s->tcp_state == TCP_ESTAB ||
            s->tcp_state == TCP_CLOSE_WAIT)
            s->snd_wnd = (uint32_t)wnd << s->snd_shift;
    }

    if (s->tcp_state == TCP_SYN_SENT && (flags & TCP_F_SYN) && (flags & TCP_F_ACK)) {
        if (ack == s->snd_nxt) {
            s->rcv_nxt = seq + 1;
            tcp_rx_reset(s);
            s->tcp_state = TCP_ESTAB;
            tcp_send_seg(s, s->snd_nxt, s->rcv_nxt, TCP_F_ACK, NULL, 0);
        }
        return;
    }

    if (s->tcp_state == TCP_SYN_RCVD && (flags & TCP_F_ACK)) {
        if (ack == s->snd_nxt) {
            s->tcp_state = TCP_ESTAB;
            if (s->parent >= 0) proc_wake_accept(s->parent);
        }
    }

    if ((s->tcp_state == TCP_ESTAB || s->tcp_state == TCP_CLOSE_WAIT) &&
        dlen > 0) {
        if (s->echo_mode) {
            if (seq == s->rcv_nxt) {
                /* Kernel demo echo service: send the bytes straight back. */
                tcp_send_seg(s, s->snd_nxt, s->rcv_nxt,
                             TCP_F_PSH | TCP_F_ACK, data, dlen);
                s->snd_nxt += dlen;
                s->rcv_nxt += dlen;
            }
        } else {
            tcp_rx_store(s, seq, data, dlen);
        }
        tcp_send_seg(s, s->snd_nxt, s->rcv_nxt, TCP_F_ACK, NULL, 0);
    }

    if ((flags & TCP_F_FIN) && seq + dlen == s->rcv_nxt) {
        s->rcv_nxt++;
        s->tcp_state = TCP_CLOSE_WAIT;
        tcp_send_seg(s, s->snd_nxt, s->rcv_nxt, TCP_F_ACK, NULL, 0);
    }
}

/* Exercise WS negotiation: a SYN carrying shift 4 must make the child
 * scale the peer's 128-byte window to 2048 after the handshake ACK. */
static bool_t tcp_ws_selftest(void) {
    net_sock_t* l = tcp_new_sock();
    if (!l) return false;
    int lid = (int)(l - socks);
    l->lport = 9001;
    l->bound = true;
    l->tcp_state = TCP_LISTEN;

    uint8_t syn[24];
    memset(syn, 0, sizeof(syn));
    put16be(syn + 0, 9101);
    put16be(syn + 2, 9001);
    put32be(syn + 4, 7000);
    syn[12] = 0x60;
    syn[13] = TCP_F_SYN;
    put16be(syn + 14, 128);
    syn[20] = 3; syn[21] = 3; syn[22] = 4; syn[23] = 0;
    tcp_input(my_ip, my_ip, syn, sizeof(syn));

    net_sock_t* child = NULL;
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        if (socks[i].used && socks[i].parent == lid) { child = &socks[i]; break; }
    }
    bool_t ok = child && child->snd_shift == 4 && child->rcv_shift == 4;
    if (ok) {
        uint8_t ackseg[20];
        memset(ackseg, 0, sizeof(ackseg));
        put16be(ackseg + 0, 9101);
        put16be(ackseg + 2, 9001);
        put32be(ackseg + 4, 7001);
        put32be(ackseg + 8, child->snd_nxt);
        ackseg[12] = 0x50;
        ackseg[13] = TCP_F_ACK;
        put16be(ackseg + 14, 128);
        tcp_input(my_ip, my_ip, ackseg, sizeof(ackseg));
        ok = child->tcp_state == TCP_ESTAB && child->snd_wnd == (128u << 4);
    }
    if (child) child->used = false;
    l->used = false;
    return ok;
}

/* Exercise SACK scoring: queued segments covered by a SACK block are
 * marked, and retransmission prefers the first hole. */
static bool_t tcp_sack_selftest(void) {
    net_sock_t* s = tcp_new_sock();
    if (!s) return false;
    s->tcp_state = TCP_ESTAB;
    s->lport = 9004;
    s->rport = 9104;
    s->rip = my_ip;
    s->snd_una = 2000;
    s->snd_nxt = 2000;
    s->rcv_nxt = 6000;
    s->sack_ok = true;

    /* Build a three-segment queue by hand (no transmission). */
    for (int i = 0; i < 3; i++) {
        s->txq[i].used = true;
        s->txq[i].sacked = false;
        s->txq[i].seq = 2000 + (uint32_t)i * 100;
        s->txq[i].end = s->txq[i].seq + 100;
        s->txq[i].flags = TCP_F_ACK;
        s->txq[i].len = 100;
    }
    s->q_count = 3;

    /* One SACK block covering the second and third segments. */
    uint8_t opt[18];
    opt[0] = 5;
    opt[1] = 18;
    put32be(opt + 2, 2100);
    put32be(opt + 6, 2300);
    tcp_process_sack(s, opt, sizeof(opt));

    bool_t ok = !s->txq[0].sacked && s->txq[1].sacked && s->txq[2].sacked;
    ok = ok && tcp_first_unsacked(s) == 0;      /* the hole is the head */

    tcp_ack(s, 2100);                           /* fill the hole */
    ok = ok && s->q_count == 2 && s->q_head == 1;
    s->used = false;
    return ok;
}

/* Exercise option negotiation: a SYN carrying MSS/SACK/TS/WS must make the
 * child remember timestamps and SACK permission. */
static bool_t tcp_ts_selftest(void) {
    net_sock_t* l = tcp_new_sock();
    if (!l) return false;
    int lid = (int)(l - socks);
    l->lport = 9002;
    l->bound = true;
    l->tcp_state = TCP_LISTEN;

    uint8_t syn[44];
    memset(syn, 0, sizeof(syn));
    put16be(syn + 0, 9102);
    put16be(syn + 2, 9002);
    put32be(syn + 4, 8000);
    syn[12] = 0xB0;                             /* data offset 11 words */
    syn[13] = TCP_F_SYN;
    put16be(syn + 14, 64);

    uint32_t n = 20;
    syn[n++] = 2; syn[n++] = 4; put16be(syn + n, TCP_MSS); n += 2;
    syn[n++] = 4; syn[n++] = 2;                 /* SACK permitted */
    syn[n++] = 1; syn[n++] = 1;                 /* NOPs */
    syn[n++] = 8; syn[n++] = 10;                /* timestamps */
    put32be(syn + n, 7777); n += 4;
    put32be(syn + n, 0); n += 4;
    syn[n++] = 3; syn[n++] = 3; syn[n++] = 4; syn[n++] = 0;

    tcp_input(my_ip, my_ip, syn, sizeof(syn));

    net_sock_t* child = NULL;
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        if (socks[i].used && socks[i].parent == lid) { child = &socks[i]; break; }
    }
    bool_t ok = child && child->ts_ok && child->ts_recent == 7777 &&
                child->sack_ok && child->snd_shift == 4;
    if (child) child->used = false;
    l->used = false;
    return ok;
}

/* Exercise fast retransmit: three duplicate ACKs on a two-segment queue
 * must halve ssthresh, inflate cwnd by 3*MSS and enter recovery; the full
 * ACK then leaves recovery with cwnd == ssthresh. */
static bool_t tcp_fastretx_selftest(void) {
    net_sock_t* s = tcp_new_sock();
    if (!s) return false;
    s->tcp_state = TCP_ESTAB;
    s->lport = 9003;
    s->rport = 9103;
    s->rip = my_ip;
    s->snd_una = 1000;
    s->snd_nxt = 1000;
    s->rcv_nxt = 5000;
    s->cwnd = TCP_MSS * 4;
    s->ssthresh = TCP_CWND_MAX;

    uint8_t d1[100], d2[100];
    for (int i = 0; i < 100; i++) { d1[i] = (uint8_t)i; d2[i] = (uint8_t)(i + 1); }
    tcp_send_seg(s, 1000, 5000, TCP_F_PSH | TCP_F_ACK, d1, 100);
    s->snd_nxt = 1100;
    tcp_send_seg(s, 1100, 5000, TCP_F_PSH | TCP_F_ACK, d2, 100);
    s->snd_nxt = 1200;

    uint32_t cw0 = s->cwnd;
    for (int i = 0; i < 3; i++) tcp_ack(s, 1000);
    bool_t ok = s->fast_recover && s->ssthresh == cw0 * 7u / 10u &&
                s->cwnd == s->ssthresh + TCP_MSS * 3;

    tcp_ack(s, 1200);
    ok = ok && !s->fast_recover && s->cwnd == s->ssthresh && s->q_count == 0;
    s->used = false;
    return ok;
}

/* CUBIC math: beta=0.7 reduction, K in ticks, target equal to W_max at
 * t=K and above W_max later in the epoch. */
static bool_t tcp_cubic_selftest(void) {
    net_sock_t* s = tcp_new_sock();
    if (!s) return false;
    s->tcp_state = TCP_ESTAB;
    s->lport = 9004;
    s->rport = 9104;
    s->rip = my_ip;
    s->cwnd = TCP_MSS * 10u;
    s->ssthresh = TCP_CWND_MAX;

    uint32_t wmax = s->cwnd;
    tcp_cubic_reduce(s);
    bool_t ok = s->cubic_mode && s->cubic_wmax == wmax &&
                s->ssthresh == wmax * 7u / 10u &&
                s->cwnd == s->ssthresh &&
                s->cubic_k > 100u && s->cubic_k < 300u;

    uint32_t t_k = s->cubic_epoch + s->cubic_k;
    ok = ok && tcp_cubic_target(s, t_k) == wmax;
    ok = ok && tcp_cubic_target(s, t_k + 1000) > wmax;
    /* At the reduction tick the curve is just below W_max (around cwnd). */
    uint32_t t0 = tcp_cubic_target(s, s->cubic_epoch);
    ok = ok && t0 + TCP_MSS * 3u >= s->cwnd && t0 <= s->cwnd + TCP_MSS;

    uint32_t before = s->cwnd;
    for (int i = 0; i < 50; i++) tcp_cubic_grow(s, t_k + 400);
    ok = ok && s->cwnd >= before;
    s->used = false;
    return ok;
}

static int tcp_send_data(net_sock_t* s, const void* data, uint32_t len) {
    if (s->tcp_state != TCP_ESTAB && s->tcp_state != TCP_CLOSE_WAIT) return -1;
    uint32_t sent = 0;
    uint32_t guard = 0;
    while (sent < len) {
        uint32_t inflight = s->snd_nxt - s->snd_una;
        uint32_t window = s->cwnd ? s->cwnd : TCP_MSS;
        /* A zero advertised window means the peer is full, not "unknown":
         * wait for a window update while tcp_timers sends persist probes. */
        if (s->snd_wnd < window) window = s->snd_wnd;
        /* More in-flight bytes than the retransmission queue can hold would
         * be silently dropped, so cap the window by the queue capacity. */
        if (window > TXQ_MAX * TCP_MSS) window = TXQ_MAX * TCP_MSS;

        if (inflight >= window) {
            /* Non-blocking sockets report a full window instead of waiting. */
            if (s->nonblock) return sent ? (int)sent : -1;
            /* Congestion window is full: wait for ACKs (poll also runs
             * the RTO timer and may abort the connection). */
            net_poll();
            if (s->tcp_state == TCP_CLOSED) {
                return sent ? (int)sent : -1;
            }
            if (++guard > 2000) return -1;      /* ~20 s */
            __asm__ volatile ("sti; hlt; cli");
            continue;
        }

        uint32_t chunk = len - sent;
        if (chunk > TCP_MSS) chunk = TCP_MSS;
        if (chunk > window - inflight) chunk = window - inflight;
        tcp_send_seg(s, s->snd_nxt, s->rcv_nxt,
                     TCP_F_PSH | TCP_F_ACK,
                     (const uint8_t*)data + sent, chunk);
        s->snd_nxt += chunk;
        sent += chunk;
    }
    return (int)sent;
}

/* ---------------- sockets ---------------- */

bool_t net_socket_ok(int id) {
    return id >= 0 && id < NET_FD_MAX - NET_FD_BASE && socks[id].used;
}

int net_socket_kind(int id) {
    return net_socket_ok(id) ? socks[id].type : 0;
}

bool_t net_socket_is_unix(int id) {
    if (!net_socket_ok(id)) return false;
    return socks[id].unix_peer >= 0 || socks[id].unix_peer_closed;
}

void net_socket_set_nonblock(int id, bool_t on) {
    if (net_socket_ok(id)) socks[id].nonblock = on;
}

bool_t net_socket_nonblock(int id) {
    return net_socket_ok(id) ? socks[id].nonblock : false;
}

bool_t net_unix_writable(int id) {
    if (!net_socket_ok(id) || !net_socket_is_unix(id)) return false;
    net_sock_t* s = &socks[id];
    if (s->shut_wr || s->unix_peer_closed) return false;
    if (s->unix_peer < 0 || !net_socket_ok(s->unix_peer)) return false;
    return !socks[s->unix_peer].shut_rd;
}

bool_t net_unix_has_space(int id, uint32_t len) {
    if (!net_unix_writable(id)) return false;
    net_sock_t* peer = &socks[socks[id].unix_peer];
    return len <= UNIX_BUF_SIZE - peer->unix_len;
}

bool_t net_poll_readable(int id) {
    if (!net_socket_ok(id)) return false;
    net_sock_t* s = &socks[id];
    if (s->unix_peer >= 0 || s->unix_peer_closed) {
        if (s->type == NET_SOCK_DGRAM) return s->has;
        if (s->unix_len) return true;
        return s->unix_peer_closed || !net_socket_ok(s->unix_peer);
    }
    if (s->tcp_state == TCP_LISTEN) return net_accept_now(id) != NET_EAGAIN;
    if (s->type == NET_SOCK_STREAM) {
        for (int i = 0; i < TCP_RXQ_MAX; i++) {
            if (s->rxq[i].used && s->rxq[i].len &&
                s->rxq[i].seq == s->rx_delivered)
                return true;
        }
        return s->tcp_state == TCP_CLOSE_WAIT &&
               s->rcv_nxt == s->rx_delivered;
    }
    return s->has;
}

bool_t net_poll_writable(int id) {
    if (!net_socket_ok(id)) return false;
    net_sock_t* s = &socks[id];
    if (s->unix_peer >= 0 || s->unix_peer_closed)
        return net_unix_writable(id) && net_unix_has_space(id, 1);
    if (s->type == NET_SOCK_STREAM) {
        if (s->tcp_state != TCP_ESTAB && s->tcp_state != TCP_CLOSE_WAIT)
            return false;
        uint32_t window = s->cwnd ? s->cwnd : TCP_MSS;
        if (s->snd_wnd < window) window = s->snd_wnd;
        return (s->snd_nxt - s->snd_una) < window;
    }
    return true;
}

bool_t net_poll_hup(int id) {
    if (!net_socket_ok(id)) return false;
    net_sock_t* s = &socks[id];
    if (s->unix_peer >= 0 || s->unix_peer_closed) {
        if (s->type == NET_SOCK_DGRAM) return false;
        return s->unix_peer_closed || !net_socket_ok(s->unix_peer);
    }
    return s->tcp_state == TCP_CLOSE_WAIT &&
           s->rcv_nxt == s->rx_delivered;
}

/* Allocate a bare AF_UNIX endpoint (no NIC needed). */
static net_sock_t* unix_alloc(int type) {
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        if (socks[i].used) continue;
        memset(&socks[i], 0, sizeof(socks[i]));
        socks[i].used = true;
        socks[i].type = type;
        socks[i].proto = 0;
        socks[i].parent = -1;
        socks[i].unix_peer = -1;
        return &socks[i];
    }
    return NULL;
}

/* Create a connected AF_UNIX pair (pipe-like, used by socketpair(2)). */
int net_socketpair(int type, int* a, int* b) {
    if (type != NET_SOCK_STREAM && type != NET_SOCK_DGRAM) return -2;
    net_sock_t* s1 = unix_alloc(type);
    if (!s1) return -1;
    net_sock_t* s2 = unix_alloc(type);
    if (!s2) { s1->used = false; return -1; }
    s1->unix_peer = (int)(s2 - socks);
    s2->unix_peer = (int)(s1 - socks);
    *a = (int)(s1 - socks);
    *b = (int)(s2 - socks);
    return 0;
}

/* Append bytes to an endpoint's incoming stream buffer. */
static bool_t unix_push(net_sock_t* dst, const void* data, uint32_t len) {
    if (len > UNIX_BUF_SIZE - dst->unix_len) return false;
    const uint8_t* d = (const uint8_t*)data;
    for (uint32_t i = 0; i < len; i++) {
        dst->unix_buf[(dst->unix_head + dst->unix_len + i) &
                      (UNIX_BUF_SIZE - 1u)] = d[i];
    }
    dst->unix_len += len;
    return true;
}

int net_socket(int type, int proto) {
    if (!present) return -1;
    if (type != NET_SOCK_DGRAM && type != NET_SOCK_RAW &&
        type != NET_SOCK_STREAM) return -2;
    if (type == NET_SOCK_RAW && proto == 0) return -2;
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        if (socks[i].used) continue;
        memset(&socks[i], 0, sizeof(socks[i]));
        socks[i].used = true;
        socks[i].type = type;
        if (proto) socks[i].proto = proto;
        else socks[i].proto = (type == NET_SOCK_DGRAM) ? 17 :
                              (type == NET_SOCK_STREAM) ? 6 : 1;
        socks[i].parent = -1;
        socks[i].unix_peer = -1;
        socks[i].rcv_shift = 4;
        return i;
    }
    return -1;
}

int net_bind(int id, uint32_t ip, uint16_t port) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    (void)ip;
    if (!port) port = next_port++;
    s->lport = port;
    s->bound = true;
    return 0;
}

int net_connect(int id, uint32_t ip, uint16_t port) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    s->rip = ip;
    s->rport = port;
    s->connected = true;
    if (!s->bound) {
        s->lport = next_port++;
        s->bound = true;
    }
    if (s->type != NET_SOCK_STREAM) return 0;

    s->tcp_state = TCP_SYN_SENT;
    s->rcv_nxt = 0;
    s->snd_nxt = 0x10000000u + (uint32_t)id * 0x1000u;
    s->snd_una = s->snd_nxt;
    s->cwnd = TCP_MSS;
    s->ssthresh = TCP_CWND_MAX;
    s->snd_wnd = 0;
    tcp_rx_reset(s);
    uint32_t seq = s->snd_nxt;
    s->snd_nxt = seq + 1;            /* SYN consumes one sequence number */
    s->q_head = 0;
    s->q_count = 0;
    tcp_send_seg(s, seq, 0, TCP_F_SYN, NULL, 0);
    if (s->nonblock) return NET_INPROGRESS;
    /* SYN retransmission is handled by tcp_timers (up to TCP_RETRIES). */
    for (uint32_t loops = 0; loops < 1000; loops++) {
        if (s->tcp_state == TCP_ESTAB && s->used) return 0;
        if (!s->used) return -1;
        net_poll();
        __asm__ volatile ("sti; hlt; cli");
    }
    return (s->tcp_state == TCP_ESTAB) ? 0 : -1;
}

int net_sendto(int id, const void* data, uint32_t len,
               uint32_t ip, uint16_t port) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    if (s->shut_wr || s->unix_peer_closed) return -1;
    if (s->unix_peer >= 0) {
        if (!net_socket_ok(s->unix_peer)) return -1;
        net_sock_t* peer = &socks[s->unix_peer];
        if (peer->shut_rd) return -1;          /* peer no longer reads */
        if (s->type == NET_SOCK_DGRAM) {
            if (peer->has || len > sizeof(peer->data)) return -1;
            memcpy(peer->data, data, len);
            peer->plen = len;
            peer->sip = 0;
            peer->sport = 0;
            peer->has = true;
            return (int)len;
        }
        return unix_push(peer, data, len) ? (int)len : -1;
    }
    if (!present) return -1;
    if (!s->bound) {
        s->lport = (s->type == NET_SOCK_RAW) ? 0 : next_port++;
        s->bound = true;
    }
    uint32_t dst = ip;
    uint16_t dport = port;
    if (!dst && s->connected) { dst = s->rip; dport = s->rport; }

    uint8_t proto = (uint8_t)s->proto;
    if (s->type == NET_SOCK_STREAM)
        return tcp_send_data(s, data, len);
    if (!net_send_ip(proto, dst, (const uint8_t*)data, len,
                     s->lport, dport)) return -1;
    return (int)len;
}

int net_recvfrom(int id, void* buf, uint32_t maxlen,
                 uint32_t* ip, uint16_t* port) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];

    if (s->shut_rd) return 0;                  /* read half already closed */

    if (s->unix_peer >= 0 || s->unix_peer_closed) {
        for (uint32_t loops = 0; loops < 300; loops++) {   /* ~3 seconds */
            if (s->type == NET_SOCK_DGRAM) {
                if (s->has) {
                    uint32_t n = s->plen;
                    if (n > maxlen) n = maxlen;
                    memcpy(buf, s->data, n);
                    s->has = false;
                    s->plen = 0;
                    return (int)n;
                }
            } else if (s->unix_len) {
                uint32_t n = s->unix_len;
                if (n > maxlen) n = maxlen;
                for (uint32_t i = 0; i < n; i++)
                    ((uint8_t*)buf)[i] =
                        s->unix_buf[(s->unix_head + i) & (UNIX_BUF_SIZE - 1u)];
                s->unix_head = (s->unix_head + n) & (UNIX_BUF_SIZE - 1u);
                s->unix_len -= n;
                return (int)n;
            }
            /* EOF once the partner closed its end or shut down writes, and
             * once every byte it buffered has been handed to the caller. */
            if (s->unix_peer_closed) return 0;
            if (!net_socket_ok(s->unix_peer)) return 0;
            if (s->nonblock) return NET_EAGAIN;
            __asm__ volatile ("sti; hlt; cli");
        }
        return NET_EAGAIN;
    }

    if (!present) return -1;

    if (s->type == NET_SOCK_STREAM) {
        for (uint32_t loops = 0; loops < 300; loops++) {   /* ~3 seconds */
            net_poll();
            int n = tcp_rx_take(s, buf, maxlen);
            if (n > 0) {
                if (ip) *ip = s->rip;
                if (port) *port = s->rport;
                return n;
            }
            if (s->tcp_state == TCP_CLOSE_WAIT && s->rcv_nxt == s->rx_delivered)
                return 0;                                  /* EOF */
            if (s->nonblock) return NET_EAGAIN;
            __asm__ volatile ("sti; hlt; cli");
        }
        return NET_EAGAIN;
    }

    for (uint32_t loops = 0; loops < 300; loops++) {   /* ~3 seconds */
        net_poll();
        if (s->has) {
            uint32_t n = s->plen;
            if (n > maxlen) n = maxlen;
            memcpy(buf, s->data, n);
            if (ip) *ip = s->sip;
            if (port) *port = s->sport;
            s->has = false;
            s->plen = 0;
            return (int)n;
        }
        if (s->nonblock) return NET_EAGAIN;
        __asm__ volatile ("sti; hlt; cli");
    }
    return NET_EAGAIN;
}

/* shutdown(2): SHUT_RD (0) ends local reads, SHUT_WR (1) ends local writes
 * and tells the peer (FIN for TCP, EOF-after-drain for AF_UNIX), SHUT_RDWR
 * (2) does both. */
int net_shutdown(int id, int how) {
    if (!net_socket_ok(id)) return -1;
    if (how < 0 || how > 2) return -1;
    net_sock_t* s = &socks[id];

    bool_t rd = (how == 0 || how == 2);
    bool_t wr = (how == 1 || how == 2);
    if (rd) s->shut_rd = true;
    if (wr && !s->shut_wr) {
        s->shut_wr = true;
        if (s->unix_peer >= 0) {
            if (net_socket_ok(s->unix_peer))
                socks[s->unix_peer].unix_peer_closed = true;
        } else if (s->type == NET_SOCK_STREAM &&
                   (s->tcp_state == TCP_ESTAB ||
                    s->tcp_state == TCP_CLOSE_WAIT)) {
            tcp_send_seg(s, s->snd_nxt, s->rcv_nxt,
                         TCP_F_FIN | TCP_F_ACK, NULL, 0);
            s->snd_nxt++;
        }
    }
    return 0;
}

int net_close(int id) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    if (s->unix_peer >= 0) {
        if (net_socket_ok(s->unix_peer)) {
            socks[s->unix_peer].unix_peer = -1;
            socks[s->unix_peer].unix_peer_closed = true;
        }
        memset(s, 0, sizeof(*s));
        return 0;
    }
    if (s->type == NET_SOCK_STREAM && !s->shut_wr &&
        (s->tcp_state == TCP_ESTAB || s->tcp_state == TCP_CLOSE_WAIT)) {
        tcp_send_seg(s, s->snd_nxt, s->rcv_nxt, TCP_F_FIN | TCP_F_ACK, NULL, 0);
        s->snd_nxt++;
    }
    memset(s, 0, sizeof(*s));
    return 0;
}

/* getsockname/getpeername: report the real bind/connect tuple instead of
 * the 0.0.0.0:0 placeholders the old stub returned. AF_UNIX pairs have no
 * address, so they report 0.0.0.0:0 (the sockaddr family stays AF_INET). */
int net_getsockname(int id, uint32_t* ip, uint16_t* port) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    if (s->unix_peer >= 0) {
        if (ip)   *ip   = 0;
        if (port) *port = 0;
        return 0;
    }
    if (ip)   *ip   = s->bound ? local_ip_for(s->rip) : 0;
    if (port) *port = s->bound ? s->lport : 0;
    return 0;
}

int net_getpeername(int id, uint32_t* ip, uint16_t* port) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    if (s->unix_peer >= 0 || s->unix_peer_closed) {
        if (ip)   *ip   = 0;
        if (port) *port = 0;
        return 0;                       /* AF_UNIX has no address tuple */
    }
    if (!s->connected) return -1;
    if (ip)   *ip   = s->rip;
    if (port) *port = s->rport;
    return 0;
}

int net_listen(int id) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* s = &socks[id];
    if (s->type != NET_SOCK_STREAM) return -1;
    if (!s->bound) {
        s->lport = next_port++;
        s->bound = true;
    }
    s->tcp_state = TCP_LISTEN;
    return 0;
}

int net_accept_now(int id) {
    if (!net_socket_ok(id)) return -1;
    net_sock_t* l = &socks[id];
    if (l->type != NET_SOCK_STREAM || l->tcp_state != TCP_LISTEN) return -1;
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; i++) {
        net_sock_t* c = &socks[i];
        if (c->used && c->parent == id && c->tcp_state == TCP_ESTAB) {
            c->parent = -1;
            return i;
        }
    }
    return NET_EAGAIN;
}

int net_accept(int id) {
    /* The syscall layer blocks on NET_EAGAIN and the TCP input path wakes
     * it once a child reaches ESTAB; no polling loop here. */
    return net_accept_now(id);
}

void net_tick(void) {
    if (!present) return;
    if (net_irq_mode) {
        if (!net_irq_pending) {
            /* No device interrupt this tick: still age TCP retransmit and
             * persist timers, which the poll path normally drives. */
            tcp_timers();
            return;
        }
        net_irq_pending = false;
        net_poll();                       /* drain rings (also runs timers) */
        if (!net_irq_reported) {
            net_irq_reported = true;
            serial_write("[net] IRQ delivery confirmed\n");
        }
        pic_unmask(net_irq_line);
        return;
    }
    net_poll();
}

uint32_t net_irq_events(void) { return net_irq_count; }
int      net_irq_number(void) { return net_irq_mode ? (int)net_irq_line : -1; }

/* ---------------- init ---------------- */

static bool_t rtl_init(void) {
    uint8_t bus = 0, slot = 0, func = 0;
    if (!pci_find(PCI_VENDOR_REALTEK, PCI_DEVICE_RTL8139,
                  &bus, &slot, &func)) return false;
    net_bus = bus; net_slot = slot; net_func = func;

    uint32_t bar = pci_read32(bus, slot, func, 0x10);
    if (!(bar & 1)) return false;              /* need an I/O base */
    io_base = (uint16_t)(bar & 0xFFFC);
    pci_enable_io_busmaster(bus, slot, func);

    outb(io_base + R_CONFIG1, 0x00);           /* power on */
    outb(io_base + R_CMD, 0x10);               /* software reset */
    for (uint32_t n = 0; n < 1000000; n++) {
        if (!(inb(io_base + R_CMD) & 0x10)) break;
    }

    mac_read();
    rx_capr = 0;
    tx_next = 0;

    outw(io_base + R_IMR, 0x0000);             /* polling only */
    outw(io_base + R_ISR, 0xFFFF);
    outl(io_base + R_RBSTART, mm_virt_to_phys((uint32_t)rx_buffer));
    /* RCR: accept broadcast/multicast/physical/all, no wrap,
     * 32K ring (bits 11-12 = 2). */
    outl(io_base + R_RCR, 0x100F);
    outl(io_base + R_TCR, 0x0300);
    outw(io_base + R_CAPR, 0xFFF0);            /* internal read pointer = 0 */
    outb(io_base + R_CMD, 0x0C);               /* RE|TE */
    return true;
}

static bool_t e1000_init(void) {
    uint8_t bus = 0, slot = 0, func = 0;
    if (!pci_find(PCI_VENDOR_INTEL, PCI_DEVICE_E1000,
                  &bus, &slot, &func)) return false;
    net_bus = bus; net_slot = slot; net_func = func;

    uint32_t bar = pci_read32(bus, slot, func, 0x10);
    if (bar & 1) return false;                 /* need a memory BAR */
    uint32_t phys = bar & ~0xFu;

    /* Map BAR0 (128KB) uncached at a dedicated kernel virtual range. */
    for (uint32_t i = 0; i < E_MMIO_PAGES; i++) {
        if (!mm_map_page(phys + i * PAGE_SIZE, E_MMIO_VIRT + i * PAGE_SIZE,
                         PAGE_KERNEL | PDE_PCD)) return false;
    }
    e_mmio = (volatile uint32_t*)E_MMIO_VIRT;

    /* Reset the controller, then enable memory decoding + bus mastering
     * (the reset clears the PCI command register). */
    e_wr(E_REG_IMC, 0xFFFFFFFFu);
    e_wr(E_REG_CTRL, e_rd(E_REG_CTRL) | E_CTRL_RST);
    for (uint32_t n = 0; n < 1000; n++) {
        if (!(e_rd(E_REG_CTRL) & E_CTRL_RST)) break;
        e_delay_ms(1);
    }
    e_delay_ms(10);
    pci_enable_mem_busmaster(bus, slot, func);
    e_wr(E_REG_IMC, 0xFFFFFFFFu);               /* polling only */
    e_wr(E_REG_ICR, 0xFFFFFFFFu);
    e_wr(E_REG_ITR, 0);

    e_read_mac();
    e_wr(E_REG_RAL0, (uint32_t)mac_addr[0] | ((uint32_t)mac_addr[1] << 8) |
                     ((uint32_t)mac_addr[2] << 16) |
                     ((uint32_t)mac_addr[3] << 24));
    e_wr(E_REG_RAH0, ((uint32_t)mac_addr[4] | ((uint32_t)mac_addr[5] << 8) |
                     0x80000000u));             /* address valid */

    for (uint32_t i = 0; i < 128; i++) e_wr(E_REG_MTA + i * 4, 0);

    /* Receive ring: 16 descriptors, 2KB buffers, no CRC in the buffer. */
    e_rx_cur = 0;
    for (int i = 0; i < E_RX_DESC; i++) {
        e_rx_ring[i].addr = (uint64_t)mm_virt_to_phys((uint32_t)e_rx_buf[i]);
        e_rx_ring[i].status = 0;
        e_rx_ring[i].special = 0;
    }
    e_wr(E_REG_RDBAL, mm_virt_to_phys((uint32_t)e_rx_ring));
    e_wr(E_REG_RDBAH, 0);
    e_wr(E_REG_RDLEN, sizeof(e_rx_ring));
    e_wr(E_REG_RDH, 0);
    e_wr(E_REG_RDT, E_RX_DESC - 1);

    /* Transmit ring: 8 descriptors, 2KB buffers. */
    e_tx_cur = 0;
    for (int i = 0; i < E_TX_DESC; i++) {
        e_tx_ring[i].addr = (uint64_t)mm_virt_to_phys((uint32_t)e_tx_buf[i]);
        e_tx_ring[i].status = 0;
        e_tx_ring[i].cmd = 0;
    }
    e_wr(E_REG_TDBAL, mm_virt_to_phys((uint32_t)e_tx_ring));
    e_wr(E_REG_TDBAH, 0);
    e_wr(E_REG_TDLEN, sizeof(e_tx_ring));
    e_wr(E_REG_TDH, 0);
    e_wr(E_REG_TDT, 0);

    e_wr(E_REG_TCTL, E_TCTL_EN | E_TCTL_PSP | E_TCTL_CT | E_TCTL_COLD);
    e_wr(E_REG_RCTL, E_RCTL_EN | E_RCTL_BAM | E_RCTL_UPE | E_RCTL_MPE |
                     E_RCTL_SECRC);
    e_wr(E_REG_CTRL, E_CTRL_SLU | E_CTRL_ASDE);

    /* Bring the link up (QEMU reports it immediately). */
    for (uint32_t n = 0; n < 200; n++) {
        if (e_rd(E_REG_STATUS) & E_STATUS_LU) break;
        e_delay_ms(1);
    }
    return true;
}

bool_t net_init(void) {
    if (rtl_init()) {
        driver = NET_DRV_RTL8139;
    } else if (e1000_init()) {
        driver = NET_DRV_E1000;
    } else if (virtio_init()) {
        driver = NET_DRV_VIRTIO;
    } else {
        return false;
    }

    present = true;
    my_ip = NET_DEFAULT_IP;
    my_mask = NET_DEFAULT_MASK;
    gateway = NET_DEFAULT_GW;
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(socks, 0, sizeof(socks));

    /* Optional IRQ mode. The BIOS/QEMU must route the PCI interrupt pin to a
     * PIC line (config space 0x3C); when it does, the device raises an IRQ
     * and the drain moves to the next tick instead of relying on blind
     * polling. With application processors online the 8259 delivers ExtINT
     * to whichever CPU it picks, and APs run with interrupts disabled, so a
     * level-triggered NIC IRQ can be lost on an AP; multi-CPU boots therefore
     * keep the per-tick poll (which is interrupt-free and AP-safe). */
    uint8_t iline = (uint8_t)(pci_read32(net_bus, net_slot, net_func, 0x3C)
                              & 0xFF);
    if (iline > 0 && iline < 16 && smp_cpus() <= 1) {
        if (driver == NET_DRV_RTL8139) {
            outw(io_base + R_IMR, 0x0005);            /* ROK | TOK */
        } else if (driver == NET_DRV_E1000) {
            e_wr(E_REG_IMC, 0xFFFFFF7Eu);             /* unmask RXT0/TXDW */
            e_wr(E_REG_RIT, 500);                     /* RX timer, 10us units */
            e_wr(E_REG_IMS, 0x00000085u);             /* RXT0|TXDW|RXO */
        }
        net_irq_line = iline;
        net_irq_mode = true;
        irq_register_handler(iline, net_irq_handler);
        char num[12];
        u32_to_dec(num, iline);
        serial_write("[net] IRQ line ");
        serial_write(num);
        serial_write(" enabled\n");
    } else {
        if (iline > 0 && iline < 16) {
            serial_write("[net] SMP online, NIC stays in polling mode\n");
        } else {
            serial_write("[net] no PCI IRQ line, polling mode\n");
        }
    }

    if (dhcp_run()) {
        serial_write("[net] DHCP configured\n");
    } else {
        serial_write("[net] DHCP unavailable, using static 10.0.2.15\n");
    }
    serial_write("[net] ");
    serial_write(net_driver_name());
    serial_write(" initialized\n");
    return true;
}

void net_selftest(void) {
    if (!present) return;
    /* Synthetic TCP packets use loopback ports in the shared socket table.
     * Only exercise an idle stack, with timer and NIC IRQs masked. */
    uint32_t flags;
    __asm__ volatile ("pushfl; popl %0; cli" : "=r"(flags) :: "memory");
    for (int i = 0; i < NET_FD_MAX - NET_FD_BASE; ++i) {
        if (socks[i].used) {
            serial_write("[net] self-test skipped, sockets busy\n");
            goto done;
        }
    }
    if (tcp_reorder_selftest())
        serial_write("[net] TCP-REORDER-OK\n");
    else
        serial_write("[net] TCP-REORDER-BAD\n");

    if (tcp_ws_selftest())
        serial_write("[net] TCP-WSCALE-OK\n");
    else
        serial_write("[net] TCP-WSCALE-BAD\n");

    if (tcp_fastretx_selftest())
        serial_write("[net] TCP-FASTRETX-OK\n");
    else
        serial_write("[net] TCP-FASTRETX-BAD\n");

    if (tcp_cubic_selftest())
        serial_write("[net] TCP-CUBIC-OK\n");
    else
        serial_write("[net] TCP-CUBIC-BAD\n");

    if (tcp_sack_selftest())
        serial_write("[net] TCP-SACK-OK\n");
    else
        serial_write("[net] TCP-SACK-BAD\n");

    if (tcp_ts_selftest())
        serial_write("[net] TCP-TS-OK\n");
    else
        serial_write("[net] TCP-TS-BAD\n");

done:
    __asm__ volatile ("pushl %0; popfl" :: "r"(flags) : "memory");
}

bool_t net_present(void) { return present; }
const char* net_driver_name(void) {
    if (driver == NET_DRV_E1000) return "E1000";
    if (driver == NET_DRV_VIRTIO) return "VIRTIO";
    return "RTL8139";
}
void net_get_mac(uint8_t out[6]) { memcpy(out, mac_addr, 6); }
uint32_t net_get_ip(void) { return my_ip; }
uint32_t net_get_gateway(void) { return gateway; }
