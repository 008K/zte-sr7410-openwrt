/* Freestanding protocol core; no vendor addresses, MMIO, Flash or boot calls.
 * Protocol core only: no router entry or installation is implemented here.
 */
#include "rescue_protocol.h"

#define MAX_CAPACITY (64u * 1024u * 1024u)
#define OFFER_MS 10000u
#define LEASE_MS 120000u
#define DECLINE_MS 30000u
#define RETRY_MS 2000u
#define DALLY_MS 6000u

static void copy(uint8_t *d, const uint8_t *s, uint32_t n)
{ while (n--) *d++ = *s++; }
static void zero(uint8_t *d, uint32_t n)
{ while (n--) *d++ = 0; }
static int equal(const uint8_t *a, const uint8_t *b, uint32_t n)
{ while (n--) if (*a++ != *b++) return 0; return 1; }
static uint16_t be16(const uint8_t *p)
{ return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void put16(uint8_t *p, uint16_t v)
{ p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v)
{ p[0]=(uint8_t)(v>>24); p[1]=(uint8_t)(v>>16); p[2]=(uint8_t)(v>>8); p[3]=(uint8_t)v; }
static uint32_t sum16(const uint8_t *p, uint32_t n)
{
    uint32_t s = 0;
    while (n >= 2) { s += be16(p); p += 2; n -= 2; }
    if (n) s += (uint32_t)*p << 8;
    return s;
}
static uint16_t finish_sum(uint32_t s)
{ while (s >> 16) s = (s & 65535u) + (s >> 16); return (uint16_t)~s; }
static int valid_mac(const uint8_t *mac)
{ return !(mac[0] & 1u) && (mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5]); }
static int valid_host(uint32_t a, uint32_t mask)
{ uint32_t h = a & ~mask; return (a >> 24) && (a >> 24) < 224u && h && h != ~mask; }

int rescue_init(struct rescue_state *s, const struct rescue_config *c)
{
    uint32_t a, b, m;
    if (!s || !c || !c->tx || !c->ram || !c->ram_capacity || c->ram_capacity > MAX_CAPACITY)
        return -1;
    a = be32(c->ip); b = be32(c->client_ip); m = be32(c->mask);
    if (!m || (m | (m - 1u)) != 0xffffffffu || a == b || (a & m) != (b & m)
        || !valid_host(a, m) || !valid_host(b, m) || !valid_mac(c->mac))
        return -1;
    zero((uint8_t *)s, (uint32_t)sizeof(*s));
    s->cfg = *c;
    return 0;
}

static void send_udp(struct rescue_state *s, const uint8_t *mac, const uint8_t *ip,
                     uint16_t src, uint16_t dst, const uint8_t *p, uint32_t n)
{
    uint8_t f[642];
    uint32_t len;
    if (n > 600u) { s->last_tx_error = -1; return; }
    len = n + 42u;
    zero(f, 42);
    copy(f, mac, 6); copy(f+6, s->cfg.mac, 6); put16(f+12, 0x0800);
    f[14] = 0x45; put16(f+16, (uint16_t)(n+28)); f[22] = 64; f[23] = 17;
    copy(f+26, s->cfg.ip, 4); copy(f+30, ip, 4);
    put16(f+24, finish_sum(sum16(f+14, 20)));
    put16(f+34, src); put16(f+36, dst); put16(f+38, (uint16_t)(n+8));
    copy(f+42, p, n);
    if (len < 60u) { zero(f+len, 60u-len); len=60u; }
    s->last_tx_error = s->cfg.tx(s->cfg.tx_context, f, len);
}

static void arp_receive(struct rescue_state *s, const uint8_t *f, uint32_t n)
{
    uint8_t reply[60];
    if (n<42 || be16(f+14)!=1 || be16(f+16)!=0x0800 || f[18]!=6 || f[19]!=4
        || be16(f+20)!=1 || !equal(f+22,f+6,6) || !equal(f+38,s->cfg.ip,4)) return;
    zero(reply,sizeof(reply));
    copy(reply,f+6,6); copy(reply+6,s->cfg.mac,6); put16(reply+12,0x0806);
    put16(reply+14,1); put16(reply+16,0x0800); reply[18]=6; reply[19]=4; put16(reply+20,2);
    copy(reply+22,s->cfg.mac,6); copy(reply+28,s->cfg.ip,4);
    copy(reply+32,f+22,6); copy(reply+38,f+28,4);
    s->last_tx_error=s->cfg.tx(s->cfg.tx_context,reply,sizeof(reply));
}

struct dhcp_options {
    uint8_t type, have_type, have_requested, have_server;
    uint8_t requested[4], server[4];
};
static int dhcp_parse(const uint8_t *p, uint32_t n, struct dhcp_options *o)
{
    uint32_t i = 240, k;
    uint8_t code, len;
    zero((uint8_t *)o, (uint32_t)sizeof(*o));
    if (n < 241 || be32(p+236) != 0x63825363u) return 0;
    while (i < n) {
        code = p[i++];
        if (code == 0) continue;
        if (code == 255) return o->have_type;
        if (i >= n) return 0;
        len = p[i++]; k = i;
        if ((uint32_t)len > n - i) return 0;
        i += len;
        if (code == 53) {
            if (len != 1 || o->have_type) return 0;
            o->type = p[k]; o->have_type = 1;
        } else if (code == 50) {
            if (len != 4 || o->have_requested) return 0;
            copy(o->requested, p+k, 4); o->have_requested = 1;
        } else if (code == 54) {
            if (len != 4 || o->have_server) return 0;
            copy(o->server, p+k, 4); o->have_server = 1;
        } else if (code == 52) {
            /* Option-overload needs a second bounded parser; reject it here. */
            return 0;
        }
    }
    return 0;
}

static void dhcp_reply(struct rescue_state *s, const uint8_t *request, uint8_t type)
{
    uint8_t p[300], bmac[6] = {255,255,255,255,255,255}, bip[4] = {255,255,255,255};
    uint32_t i = 240;
    zero(p, sizeof(p)); p[0]=2; p[1]=1; p[2]=6;
    copy(p+4, request+4, 4); put16(p+10, 0x8000);
    if (type != 6) copy(p+16, s->cfg.client_ip, 4);
    copy(p+20, s->cfg.ip, 4); copy(p+28, request+28, 16); put32(p+236, 0x63825363u);
    p[i++]=53; p[i++]=1; p[i++]=type;
    p[i++]=54; p[i++]=4; copy(p+i, s->cfg.ip, 4); i+=4;
    if (type != 6) {
        p[i++]=1; p[i++]=4; copy(p+i, s->cfg.mask, 4); i+=4;
        p[i++]=51; p[i++]=4; put32(p+i, LEASE_MS/1000); i+=4;
    }
    p[i++]=255;
    send_udp(s, bmac, bip, 67, 68, p, sizeof(p));
}

static void dhcp_receive(struct rescue_state *s, const uint8_t *mac,
                         const uint8_t *p, uint32_t n, uint32_t now)
{
    struct dhcp_options o;
    uint32_t requested;
    if (n > 600 || n < 241 || p[0] != 1 || p[1] != 1 || p[2] != 6 || p[3]
        || be32(p+24) || !equal(mac, p+28, 6) || !valid_mac(mac) || !dhcp_parse(p,n,&o))
        return;
    if (o.have_server && !equal(o.server, s->cfg.ip, 4)) return;
    if (s->address_declined) return;
    if (s->lease_state && !equal(s->lease_mac, mac, 6)) return;
    if (o.type == 1) {
        copy(s->lease_mac, mac, 6);
        s->offer_xid = be32(p+4);
        if (s->lease_state != 2) { s->lease_state=1; s->lease_time=now; }
        dhcp_reply(s,p,2);
    } else if (o.type == 3) {
        if (!s->lease_state) return;
        requested = o.have_requested ? be32(o.requested) : be32(p+12);
        if (!requested) return;
        if (o.have_server && (be32(p+12) || !o.have_requested || be32(p+4) != s->offer_xid)) return;
        if (requested != be32(s->cfg.client_ip)) { dhcp_reply(s,p,6); return; }
        if (!o.have_server && !o.have_requested && s->lease_state != 2) return;
        s->lease_state=2; s->lease_time=now;
        dhcp_reply(s,p,5);
    } else if (o.type == 7) {
        if (s->lease_state == 2 && be32(p+12) == be32(s->cfg.client_ip)) s->lease_state=0;
    } else if (o.type == 4) {
        if (s->lease_state && o.have_server && o.have_requested && equal(o.requested,s->cfg.client_ip,4)) {
            s->lease_state=0; s->address_declined=1; s->decline_time=now;
        }
    }
}

static void tftp_error(struct rescue_state *s, const uint8_t *mac, const uint8_t *ip,
                       uint16_t local, uint16_t remote, uint16_t code)
{
    uint8_t p[10] = {0,5,0,0,'E','r','r','o','r',0};
    put16(p+2,code); send_udp(s,mac,ip,local,remote,p,sizeof(p));
}
static void tftp_ack(struct rescue_state *s)
{
    uint8_t p[4] = {0,4,0,0};
    put16(p+2,s->last_ack);
    send_udp(s,s->peer_mac,s->peer_ip,s->local_port,s->peer_port,p,4);
}
static int wrq_valid(const uint8_t *p, uint32_t n)
{
    static const uint8_t file[] = "kernel.itb";
    static const uint8_t mode[] = "octet";
    uint32_t i = 2, j, start;
    if (n < 18 || n > 512) return 0;
    for (j=0;j<sizeof(file);j++) if (i>=n || p[i++]!=file[j]) return 0;
    for (j=0;j<sizeof(mode);j++) {
        uint8_t v;
        if (i>=n) return 0;
        v=p[i++]; if (v>='A' && v<='Z') v=(uint8_t)(v+32);
        if (v!=mode[j]) return 0;
    }
    /* Unsupported options are ignored: ACK(0) selects RFC1350 defaults. */
    while (i<n) {
        start=i; while (i<n && p[i]) i++;
        if (i==n || i==start) return 0;
        i++; start=i; while (i<n && p[i]) i++;
        if (i==n || i==start) return 0;
        i++;
    }
    return 1;
}

static void tftp_receive(struct rescue_state *s, const uint8_t *mac, const uint8_t *ip,
                         uint16_t src, uint16_t dst, const uint8_t *p, uint32_t n, uint32_t now)
{
    uint16_t op, block, expected;
    uint32_t bytes;
    if (n < 2 || s->lease_state != 2 || !equal(s->lease_mac,mac,6) || !equal(ip,s->cfg.client_ip,4)) return;
    op=be16(p);
    if (dst==69) {
        if (op!=2 || !wrq_valid(p,n)) { tftp_error(s,mac,ip,69,src,4); return; }
        if (s->transfer!=RESCUE_IDLE) {
            if (s->transfer==RESCUE_RECEIVING && !s->received && src==s->peer_port
                && equal(mac,s->peer_mac,6) && equal(ip,s->peer_ip,4)) tftp_ack(s);
            else tftp_error(s,mac,ip,69,src,0);
            return;
        }
        copy(s->peer_mac,mac,6); copy(s->peer_ip,ip,4);
        s->peer_port=src; s->local_port=(uint16_t)(1024u+(now&4095u));
        s->received=0; s->total_blocks=0; s->last_ack=0; s->retry_count=0;
        s->transfer_time=now; s->transfer=RESCUE_RECEIVING; tftp_ack(s); return;
    }
    if (dst!=s->local_port || s->transfer==RESCUE_IDLE || s->transfer==RESCUE_COMPLETE) return;
    if (src!=s->peer_port || !equal(mac,s->peer_mac,6) || !equal(ip,s->peer_ip,4)) {
        tftp_error(s,mac,ip,dst,src,5); return;
    }
    if (op==5) { s->transfer=RESCUE_IDLE; s->received=0; return; }
    if (op!=3 || n<4 || n>516) { tftp_error(s,mac,ip,dst,src,4); return; }
    block=be16(p+2); bytes=n-4; expected=(uint16_t)(s->total_blocks+1u);
    if (s->transfer==RESCUE_DALLY) { if (block==s->last_ack) tftp_ack(s); return; }
    if (block!=expected) { tftp_ack(s); return; }
    if (bytes>s->cfg.ram_capacity-s->received) {
        tftp_error(s,mac,ip,dst,src,3); s->transfer=RESCUE_IDLE; s->received=0; return;
    }
    copy(s->cfg.ram+s->received,p+4,bytes);
    s->received+=bytes; s->total_blocks++; s->last_ack=block;
    s->transfer_time=now; s->retry_count=0;
    if (bytes<512) { s->transfer=RESCUE_DALLY; s->completed_time=now; }
    tftp_ack(s);
}

void rescue_tick(struct rescue_state *s, uint32_t now)
{
    if (s->address_declined && now-s->decline_time>=DECLINE_MS) s->address_declined=0;
    if (s->lease_state && now-s->lease_time>=(s->lease_state==2 ? LEASE_MS : OFFER_MS)) s->lease_state=0;
    if (s->transfer==RESCUE_DALLY && now-s->completed_time>=DALLY_MS) s->transfer=RESCUE_COMPLETE;
    if (s->transfer==RESCUE_RECEIVING && now-s->transfer_time>=RETRY_MS) {
        s->transfer_time=now;
        if (++s->retry_count>5) { s->transfer=RESCUE_IDLE; s->received=0; }
        else tftp_ack(s);
    }
}

void rescue_receive(struct rescue_state *s, const uint8_t *f, uint32_t n, uint32_t now)
{
    const uint8_t *h, *u;
    uint32_t total, len, sum;
    uint16_t src, dst;
    static const uint8_t broadcast[6] = {255,255,255,255,255,255};
    if (!s || !f || n<14 || !valid_mac(f+6)) return;
    if (!equal(f,s->cfg.mac,6) && !equal(f,broadcast,6)) return;
    if (be16(f+12)==0x0806) { arp_receive(s,f,n); return; }
    if (n<42 || be16(f+12)!=0x0800) return;
    h=f+14;
    if (h[0]!=0x45 || h[9]!=17 || (be16(h+6)&0xbfffu) || finish_sum(sum16(h,20))) return;
    total=be16(h+2);
    if (total<28 || total>n-14) return;
    if (!equal(h+16,s->cfg.ip,4) && be32(h+16)!=0xffffffffu) return;
    u=h+20; len=be16(u+4);
    if (len<8 || len!=total-20) return;
    if (be16(u+6)) {
        sum=sum16(h+12,8)+17u+len+sum16(u,len);
        if (finish_sum(sum)) return;
    }
    rescue_tick(s,now);
    src=be16(u); dst=be16(u+2);
    if (src==68 && dst==67) dhcp_receive(s,f+6,u+8,len-8,now);
    else if (dst==69 || dst==s->local_port) tftp_receive(s,f+6,h+12,src,dst,u+8,len-8,now);
}
