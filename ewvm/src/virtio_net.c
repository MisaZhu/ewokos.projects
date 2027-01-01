/*
 * virtio-net + user-mode NAT over host BSD sockets.
 *
 * The guest sees a tiny 10.0.2.0/24 network: DHCP + DNS at 10.0.2.3,
 * gateway 10.0.2.2, guest 10.0.2.15.  TCP connections are proxied to
 * host sockets (one socket per guest flow), UDP datagrams are forwarded
 * per flow and replies are translated back into Ethernet frames.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "internal.h"

#define VIRTIO_NET_F_MAC     5
#define VIRTIO_NET_F_STATUS  16

#define NET_RX_QUEUE  0
#define NET_TX_QUEUE  1
#define NET_QUEUE_MAX 128

#define GW_IP   0x0a000202u
#define DNS_IP  0x0a000203u
#define GUEST_IP 0x0a00020fu
#define NETMASK 0xffffff00u

static const uint8_t host_mac[6] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };
static const uint8_t guest_mac_cfg[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };

#define MAX_FLOWS 16
#define FLOW_RX_MAX 32768
#define FLOW_TX_MAX 16384
#define TCP_WINDOW_LIMIT 16384

#define FLOW_UDP 0
#define FLOW_TCP 1
#define FLOW_ICMP 2

#define TCP_ST_CONNECTING 0
#define TCP_ST_EST        1
#define TCP_ST_CLOSING    2

typedef struct {
	int      used;
	int      kind;
	uint32_t gip;          /* guest ip */
	uint16_t gport;        /* guest port */
	uint32_t rip;          /* remote ip as seen by guest */
	uint16_t rport;
	uint32_t hw_ip;        /* host destination (dns rewrite) */
	uint16_t hw_port;
	uint16_t icmp_hid;     /* echo id as seen back from the host socket */
	int      fd;
	uint64_t last_active;

	/* TCP state */
	int      state;
	uint32_t snd_nxt;
	uint32_t snd_una;
	uint32_t rcv_nxt;
	int      host_fin;
	int      fin_sent;
	int      guest_fin;
	uint8_t  rx[FLOW_RX_MAX];
	uint32_t rxlen;
	uint8_t  tx[FLOW_TX_MAX];
	uint32_t txlen;
} net_flow_t;

struct virtio_net_state {
	ewvm_virtio_dev_t* dev;
	int nat_enabled;
	uint8_t guest_mac[6];
	uint16_t status;
	net_flow_t flows[MAX_FLOWS];
	uint32_t ip_id;
	uint32_t isn;
	uint32_t dns_upstream;
	uint32_t last_dst_ip;
	uint8_t frame[2048];
};

/* ---- helpers ------------------------------------------------------- */

static uint16_t rd16(const uint8_t* p) {
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static void wr16(uint8_t* p, uint16_t v) {
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}
static void wr32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}
static uint16_t csum16(const uint8_t* p, uint32_t len, uint32_t sum) {
	while(len > 1) {
		sum += ((uint32_t)p[0] << 8) | p[1];
		p += 2;
		len -= 2;
	}
	if(len > 0)
		sum += (uint32_t)p[0] << 8;
	while(sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum & 0xffff;
}
static uint16_t ip_checksum(const uint8_t* p, uint32_t len) {
	return csum16(p, len, 0);
}
static uint16_t l4_checksum(uint32_t src, uint32_t dst, uint8_t proto,
		const uint8_t* l4, uint32_t len) {
	uint32_t sum = 0;
	sum += (src >> 16) & 0xffff;
	sum += src & 0xffff;
	sum += (dst >> 16) & 0xffff;
	sum += dst & 0xffff;
	sum += proto;
	sum += len;
	return csum16(l4, len, sum);
}

static uint64_t host_mono_ns(struct virtio_net_state* s) {
	ewvm_vm_t* vm = s->dev->vm;
	if(vm->host.mono_ns != NULL)
		return vm->host.mono_ns(vm->host.priv);
	return 0;
}

static uint32_t host_rand(struct virtio_net_state* s) {
	ewvm_vm_t* vm = s->dev->vm;
	if(vm->host.random != NULL)
		return vm->host.random(vm->host.priv);
	return (uint32_t)(s->isn += 0x9e3779b9u);
}

static void nat_init(struct virtio_net_state* s) {
	s->dns_upstream = 0x08080808u; /* 8.8.8.8 fallback */
	FILE* f = fopen("/etc/resolv.conf", "r");
	if(f != NULL) {
		char line[256];
		while(fgets(line, sizeof(line), f) != NULL) {
			char* p = line;
			while(*p == ' ' || *p == '\t')
				p++;
			if(strncmp(p, "nameserver", 10) == 0) {
				unsigned a, b, c, d;
				if(sscanf(p + 10, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 &&
						a < 256 && b < 256 && c < 256 && d < 256) {
					s->dns_upstream = ((uint32_t)a << 24) |
						((uint32_t)b << 16) | ((uint32_t)c << 8) | d;
					break;
				}
			}
		}
		fclose(f);
	}
}

static int set_nonblock(int fd) {
	int fl = fcntl(fd, F_GETFL, 0);
	if(fl < 0)
		return -1;
	return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int make_sockaddr(struct sockaddr_in* sa, uint32_t ip, uint16_t port) {
	memset(sa, 0, sizeof(*sa));
	sa->sin_family = AF_INET;
	sa->sin_port = htons(port);
	/* sin_addr layout differs between host libc and EwokOS libsocket;
	   copy the network-order bytes instead of naming a member. */
	uint32_t n_ip = htonl(ip);
	memcpy(&sa->sin_addr, &n_ip, 4);
	return 0;
}

/* ---- frame emission ------------------------------------------------ */

static int net_rx_ready(ewvm_virtio_dev_t* dev) {
	if(dev == NULL)
		return 0;
	ewvm_vq_t* vq = &dev->queues[NET_RX_QUEUE];
	if(!vq->ready || vq->num == 0)
		return 0;
	uint16_t avail_idx = 0;
	mem_read_buf(dev->vm, vq->avail_addr + 2, &avail_idx, 2);
	return avail_idx != vq->last_avail;
}

static int net_emit_eth(struct virtio_net_state* s, const uint8_t* dst_mac,
		const uint8_t* ip_pkt, uint32_t ip_len) {
	ewvm_virtio_dev_t* dev = s->dev;
	if(dev == NULL || !net_rx_ready(dev))
		return -1;
	uint32_t hdrlen = ((dev->driver_features >> VIRTIO_F_VERSION_1) & 1) ?
		12 : 10;
	uint32_t total = 14 + ip_len;
	if(hdrlen + total > sizeof(s->frame))
		return -1;
	uint8_t* f = s->frame;
	memset(f, 0, hdrlen);
	memcpy(f + hdrlen, dst_mac, 6);
	memcpy(f + hdrlen + 6, s->guest_mac, 6);
	wr16(f + hdrlen + 12, 0x0800);
	memcpy(f + hdrlen + 14, ip_pkt, ip_len);

	uint16_t head = 0;
	if(!vq_pop(dev, NET_RX_QUEUE, &head))
		return -1;
	vq_desc_t d;
	vq_desc_get(dev, NET_RX_QUEUE, head, &d);
	if(d.len < hdrlen + total) {
		vq_push_used(dev, NET_RX_QUEUE, head, 0);
		return -1;
	}
	uint8_t* hp = vq_gpa_host(dev, d.addr, hdrlen + total);
	if(hp != NULL)
		memcpy(hp, f, hdrlen + total);
	else
		mem_write_buf(dev->vm, d.addr, f, hdrlen + total);
	vq_push_used(dev, NET_RX_QUEUE, head, hdrlen + total);
	vq_notify_used(dev);
	return 0;
}

static int net_send_ip(struct virtio_net_state* s, const uint8_t* dst_mac,
		uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
		const uint8_t* payload, uint32_t len) {
	if(len + 20 > sizeof(s->frame) - 32)
		return -1;
	uint8_t pkt[1600];
	if(20 + len > sizeof(pkt))
		return -1;
	pkt[0] = 0x45;
	pkt[1] = 0;
	wr16(pkt + 2, (uint16_t)(20 + len));
	wr16(pkt + 4, (uint16_t)(s->ip_id++));
	wr16(pkt + 6, 0x4000);
	pkt[8] = 64;
	pkt[9] = proto;
	wr16(pkt + 10, 0);
	wr32(pkt + 12, src_ip);
	wr32(pkt + 16, dst_ip);
	wr16(pkt + 10, ip_checksum(pkt, 20));
	memcpy(pkt + 20, payload, len);
	return net_emit_eth(s, dst_mac, pkt, 20 + len);
}

/* ---- ARP ----------------------------------------------------------- */

static void nat_arp(struct virtio_net_state* s, const uint8_t* frame,
		uint32_t len) {
	if(len < 42)
		return;
	const uint8_t* arp = frame + 14;
	if(rd16(arp) != 1 || rd16(arp + 2) != 0x0800 ||
			arp[4] != 6 || arp[5] != 4)
		return;
	uint16_t op = rd16(arp + 6);
	if(op != 1) /* only requests */
		return;
	uint32_t target_ip;
	target_ip = ((uint32_t)arp[24] << 24) | ((uint32_t)arp[25] << 16) |
		((uint32_t)arp[26] << 8) | arp[27];
	if(target_ip != GW_IP && target_ip != DNS_IP && target_ip != GUEST_IP)
		return;
	uint8_t reply[42];
	memset(reply, 0, sizeof(reply));
	memcpy(reply, frame + 6, 6);       /* dst: requester mac */
	memcpy(reply + 6, host_mac, 6);
	wr16(reply + 12, 0x0806);
	wr16(reply + 14, 1);
	wr16(reply + 16, 0x0800);
	reply[18] = 6;
	reply[19] = 4;
	wr16(reply + 20, 2);               /* reply */
	memcpy(reply + 22, host_mac, 6);
	wr32(reply + 28, target_ip);
	memcpy(reply + 32, arp + 8, 6);    /* requester mac */
	memcpy(reply + 38, arp + 14, 4);   /* requester ip */
	/* emit raw eth frame */
	ewvm_virtio_dev_t* dev = s->dev;
	if(!net_rx_ready(dev))
		return;
	uint32_t hdrlen = ((dev->driver_features >> VIRTIO_F_VERSION_1) & 1) ?
		12 : 10;
	uint16_t head = 0;
	if(!vq_pop(dev, NET_RX_QUEUE, &head))
		return;
	vq_desc_t d;
	vq_desc_get(dev, NET_RX_QUEUE, head, &d);
	if(d.len < hdrlen + 42) {
		vq_push_used(dev, NET_RX_QUEUE, head, 0);
		return;
	}
	uint8_t buf[12 + 42];
	memset(buf, 0, hdrlen);
	memcpy(buf + hdrlen, reply, 42);
	uint8_t* hp = vq_gpa_host(dev, d.addr, hdrlen + 42);
	if(hp != NULL)
		memcpy(hp, buf, hdrlen + 42);
	else
		mem_write_buf(dev->vm, d.addr, buf, hdrlen + 42);
	vq_push_used(dev, NET_RX_QUEUE, head, hdrlen + 42);
	vq_notify_used(dev);
}

/* ---- DHCP ---------------------------------------------------------- */

static void nat_dhcp(struct virtio_net_state* s, const uint8_t* payload,
		uint32_t len, const uint8_t* req_mac) {
	if(len < 240)
		return;
	if(payload[0] != 1)
		return;
	uint8_t msgtype = 0;
	uint32_t pos = 240;
	while(pos < len) {
		uint8_t opt = payload[pos++];
		if(opt == 0)
			continue;
		if(opt == 255)
			break;
		if(pos >= len)
			break;
		uint8_t olen = payload[pos++];
		if(pos + olen > len)
			break;
		if(opt == 53 && olen >= 1)
			msgtype = payload[pos];
		pos += olen;
	}
	if(msgtype != 1 && msgtype != 3) /* DISCOVER / REQUEST only */
		return;
	uint8_t reply[320];
	memset(reply, 0, sizeof(reply));
	reply[0] = 2; /* BOOTREPLY */
	reply[1] = 1; /* ethernet */
	reply[2] = 6; /* hlen */
	memcpy(reply + 4, payload + 4, 4);  /* xid */
	memcpy(reply + 8, payload + 8, 8);  /* secs, flags, ciaddr etc. */
	memcpy(reply + 16, payload + 16, 4); /* ciaddr copy? keep zero */
	wr32(reply + 16, GUEST_IP);          /* yiaddr */
	wr32(reply + 20, GW_IP);             /* siaddr */
	memcpy(reply + 28, payload + 28, 16); /* chaddr */
	memcpy(reply + 28, req_mac, 6);
	reply[236] = 99; reply[237] = 130; reply[238] = 83; reply[239] = 99;
	uint32_t p = 240;
	reply[p++] = 53; reply[p++] = 1; reply[p++] = (msgtype == 1) ? 2 : 5;
	reply[p++] = 54; reply[p++] = 4;
	wr32(reply + p, GW_IP); p += 4;
	reply[p++] = 51; reply[p++] = 4;
	wr32(reply + p, 3600); p += 4;
	reply[p++] = 1; reply[p++] = 4;
	wr32(reply + p, NETMASK); p += 4;
	reply[p++] = 3; reply[p++] = 4;
	wr32(reply + p, GW_IP); p += 4;
	reply[p++] = 6; reply[p++] = 4;
	wr32(reply + p, DNS_IP); p += 4;
	reply[p++] = 255;
	if(p < 300)
		p = 300;
	uint16_t sport = 67, dport = 68;
	uint8_t udp[8 + 320];
	wr16(udp, sport);
	wr16(udp + 2, dport);
	wr16(udp + 4, (uint16_t)(8 + p));
	wr16(udp + 6, 0);
	memcpy(udp + 8, reply, p);
	uint16_t ck = l4_checksum(GW_IP, 0xffffffffu, 17, udp, 8 + p);
	wr16(udp + 6, ck == 0 ? 0xffff : ck);
	uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	net_send_ip(s, bcast, GW_IP, 0xffffffffu, 17, udp, 8 + p);
}

/* ---- UDP NAT ------------------------------------------------------- */

static net_flow_t* flow_alloc(struct virtio_net_state* s, int kind) {
	net_flow_t* oldest = NULL;
	uint64_t oldest_t = ~0ULL;
	for(int i = 0; i < MAX_FLOWS; i++) {
		net_flow_t* f = &s->flows[i];
		if(!f->used) {
			memset(f, 0, sizeof(*f));
			f->used = 1;
			f->kind = kind;
			return f;
		}
		if(f->last_active < oldest_t) {
			oldest_t = f->last_active;
			oldest = f;
		}
	}
	if(oldest != NULL) {
		if(oldest->fd >= 0)
			close(oldest->fd);
		memset(oldest, 0, sizeof(*oldest));
		oldest->used = 1;
		oldest->kind = kind;
		return oldest;
	}
	return NULL;
}

static net_flow_t* flow_find(struct virtio_net_state* s, uint32_t rip,
		uint16_t rport, uint16_t gport) {
	for(int i = 0; i < MAX_FLOWS; i++) {
		net_flow_t* f = &s->flows[i];
		if(f->used && f->rip == rip && f->rport == rport &&
				f->gport == gport)
			return f;
	}
	return NULL;
}

static void udp_flow_input(struct virtio_net_state* s, net_flow_t* f,
		const uint8_t* data, uint32_t len) {
	struct sockaddr_in sa;
	make_sockaddr(&sa, f->hw_ip, f->hw_port);
	ssize_t n = sendto(f->fd, data, len, 0,
			(struct sockaddr*)&sa, sizeof(sa));
	(void)n;
	f->last_active = host_mono_ns(s);
}

/* ---- ICMP NAT ------------------------------------------------------ */

static void flow_close(struct virtio_net_state* s, net_flow_t* f);

/* Forward guest echo requests to the real destination through a host
   ICMP socket (one per guest echo id).  EwokOS netd only offers raw ICMP
   sockets whose recv carries the IP header; BSD hosts offer unprivileged
   ping sockets whose recv is ICMP-only.  Replies are matched by source
   and echo id (the host stack may rewrite the id) and translated back. */
static void nat_icmp(struct virtio_net_state* s, uint32_t src_ip,
		uint32_t dst_ip, const uint8_t* icmp, uint32_t len) {
	if(len < 8 || len > 1400)
		return;
	uint16_t id = rd16(icmp + 4);
	net_flow_t* f = flow_find(s, dst_ip, 0, id);
	if(f == NULL) {
		f = flow_alloc(s, FLOW_ICMP);
		if(f == NULL)
			return;
#ifdef __ewokos__
		int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
#else
		int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
#endif
		if(fd < 0) {
			f->used = 0;
			return;
		}
		set_nonblock(fd);
		f->fd = fd;
		f->gip = src_ip;
		f->gport = id;
		f->rip = dst_ip;
		f->rport = 0;
		f->icmp_hid = 0;
	}
	struct sockaddr_in sa;
	make_sockaddr(&sa, dst_ip, 0);
	sendto(f->fd, icmp, len, 0, (struct sockaddr*)&sa, sizeof(sa));
	f->last_active = host_mono_ns(s);
}

static void icmp_poll(struct virtio_net_state* s, net_flow_t* f,
		uint64_t now) {
	if(net_rx_ready(s->dev)) {
		uint8_t buf[1500];
		for(int k = 0; k < 8; k++) {
			struct sockaddr_in from;
			socklen_t fromlen = sizeof(from);
			ssize_t n = recvfrom(f->fd, buf, sizeof(buf), 0,
					(struct sockaddr*)&from, &fromlen);
			if(n <= 0)
				break;
			f->last_active = now;
			const uint8_t* ic = buf;
			uint32_t iclen = (uint32_t)n;
			/* EwokOS netd RAW ICMP recv delivers ICMP-only (no IP
			 * header); macOS DGRAM ICMP sockets likewise return the
			 * ICMP payload starting at buf[0]. */
			if(iclen < 8 || ic[0] != 0) /* echo reply only */
				continue;
			uint32_t nip;
			memcpy(&nip, &from.sin_addr, 4);
			if(ntohl(nip) != f->rip)
				continue;
			uint16_t rid = rd16(ic + 4);
			if(f->icmp_hid == 0)
				f->icmp_hid = rid;
			if(rid != f->gport && rid != f->icmp_hid)
				continue;
			uint8_t out[1500];
			memcpy(out, ic, iclen);
			wr16(out + 4, f->gport);
			wr16(out + 2, 0);
			wr16(out + 2, ip_checksum(out, iclen));
			net_send_ip(s, s->guest_mac, f->rip, f->gip, 1, out, iclen);
			if(!net_rx_ready(s->dev))
				break;
		}
	}
	if(now > f->last_active && now - f->last_active > 30ULL * 1000000000ULL)
		flow_close(s, f);
}

static void nat_udp(struct virtio_net_state* s, uint32_t src_ip,
		uint16_t sport, uint16_t dport, const uint8_t* payload,
		uint32_t len) {
	/* DISCOVER/REQUEST carry src 0.0.0.0: the guest has no lease yet. */
	if(dport == 67 && sport == 68 &&
			(src_ip == 0 || src_ip == GUEST_IP)) {
		nat_dhcp(s, payload, len, s->guest_mac);
		return;
	}
	uint32_t rip = s->last_dst_ip;
	if(rip == 0)
		return;
	net_flow_t* f = flow_find(s, rip, dport, sport);
	if(f == NULL) {
		if(len > 1400)
			return;
		f = flow_alloc(s, FLOW_UDP);
		if(f == NULL)
			return;
		int fd = socket(AF_INET, SOCK_DGRAM, 0);
		if(fd < 0) {
			f->used = 0;
			return;
		}
		set_nonblock(fd);
		f->fd = fd;
		f->gip = src_ip;
		f->gport = sport;
		f->rip = rip;
		f->rport = dport;
		f->hw_ip = rip;
		f->hw_port = dport;
		if(rip == DNS_IP && dport == 53) {
			f->hw_ip = s->dns_upstream;
			f->hw_port = 53;
		}
	}
	udp_flow_input(s, f, payload, len);
}

static void flow_emit_udp(struct virtio_net_state* s, net_flow_t* f,
		const uint8_t* data, uint32_t len) {
	if(len + 8 > 1600)
		return;
	uint8_t udp[8 + 1500];
	wr16(udp, f->rport);
	wr16(udp + 2, f->gport);
	wr16(udp + 4, (uint16_t)(8 + len));
	wr16(udp + 6, 0);
	memcpy(udp + 8, data, len);
	uint16_t ck = l4_checksum(f->rip, f->gip, 17, udp, 8 + len);
	wr16(udp + 6, ck == 0 ? 0xffff : ck);
	uint8_t dmac[6];
	memcpy(dmac, s->guest_mac, 6);
	net_send_ip(s, dmac, f->rip, f->gip, 17, udp, 8 + len);
}

/* ---- TCP proxy ----------------------------------------------------- */

static void tcp_emit_seg(struct virtio_net_state* s, net_flow_t* f,
		uint8_t flags, const uint8_t* data, uint32_t len) {
	uint8_t tcp[20 + 1400];
	if(len > 1400)
		len = 1400;
	wr16(tcp, f->rport);
	wr16(tcp + 2, f->gport);
	wr32(tcp + 4, f->snd_nxt);
	wr32(tcp + 8, f->rcv_nxt);
	tcp[12] = 0x50;
	tcp[13] = flags;
	wr16(tcp + 14, 65535);
	wr16(tcp + 16, 0);
	wr16(tcp + 18, 0);
	if(len > 0)
		memcpy(tcp + 20, data, len);
	uint32_t total = 20 + len;
	uint16_t ck = l4_checksum(f->rip, f->gip, 6, tcp, total);
	wr16(tcp + 16, ck);
	uint8_t dmac[6];
	memcpy(dmac, s->guest_mac, 6);
	net_send_ip(s, dmac, f->rip, f->gip, 6, tcp, total);
}

static void flow_close(struct virtio_net_state* s, net_flow_t* f) {
	(void)s;
	if(f->fd >= 0)
		close(f->fd);
	memset(f, 0, sizeof(*f));
}

static void tcp_flush_rx(struct virtio_net_state* s, net_flow_t* f) {
	if(f->state != TCP_ST_EST && f->state != TCP_ST_CLOSING)
		return;
	while(f->rxlen > 0) {
		uint32_t inflight = f->snd_nxt - f->snd_una;
		if(inflight >= TCP_WINDOW_LIMIT)
			break;
		if(!net_rx_ready(s->dev))
			break;
		uint32_t n = f->rxlen > 1400 ? 1400 : f->rxlen;
		tcp_emit_seg(s, f, 0x18, f->rx, n);
		f->snd_nxt += n;
		memmove(f->rx, f->rx + n, f->rxlen - n);
		f->rxlen -= n;
	}
	if(f->rxlen == 0 && f->host_fin && !f->fin_sent &&
			f->state == TCP_ST_EST) {
		if(net_rx_ready(s->dev)) {
			tcp_emit_seg(s, f, 0x11, NULL, 0);
			f->snd_nxt += 1;
			f->fin_sent = 1;
			f->state = TCP_ST_CLOSING;
		}
	}
}

static void tcp_flush_tx(struct virtio_net_state* s, net_flow_t* f) {
	while(f->txlen > 0) {
		ssize_t n = send(f->fd, f->tx, f->txlen, 0);
		if(n > 0) {
			memmove(f->tx, f->tx + n, f->txlen - (uint32_t)n);
			f->txlen -= (uint32_t)n;
			f->last_active = host_mono_ns(s);
			continue;
		}
		if(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			break;
		if(n < 0 && errno == EINTR)
			continue;
		/* hard error: reset flow */
		f->host_fin = 1;
		f->txlen = 0;
		break;
	}
}

static void tcp_poll(struct virtio_net_state* s, net_flow_t* f) {
	if(f->fd < 0)
		return;
	if(f->state == TCP_ST_CONNECTING) {
		/* The SYN|ACK was emitted before the host connect finished;
		   only go EST once the socket is really connected, otherwise
		   send() fails with ENOTCONN and the flow dies.  SO_ERROR alone
		   is not a completion signal (macOS reports 0 while still
		   connecting); POLLOUT readiness is. */
		struct pollfd pfd;
		pfd.fd = f->fd;
		pfd.events = POLLOUT;
		pfd.revents = 0;
		int pr = poll(&pfd, 1, 0);
		if(pr <= 0 || (pfd.revents & POLLOUT) == 0)
			return;
		int soerr = 0;
		socklen_t sl = sizeof(soerr);
		if(getsockopt(f->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) != 0)
			soerr = errno;
		if(soerr == EINPROGRESS || soerr == EALREADY || soerr == EAGAIN)
			return;
		if(soerr != 0) {
			flow_close(s, f);
			return;
		}
		f->state = TCP_ST_EST;
		tcp_flush_tx(s, f);
	}
	if(f->state == TCP_ST_EST || f->state == TCP_ST_CLOSING) {
		tcp_flush_tx(s, f);
		while(!f->host_fin && f->rxlen < FLOW_RX_MAX) {
			uint32_t space = FLOW_RX_MAX - f->rxlen;
			if(space > 1400)
				space = 1400;
			ssize_t n = recv(f->fd, f->rx + f->rxlen, space, 0);
			if(n > 0) {
				f->rxlen += (uint32_t)n;
				f->last_active = host_mono_ns(s);
				continue;
			}
			if(n == 0) {
				f->host_fin = 1;
				break;
			}
			if(errno == EINTR)
				continue;
			if(errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			f->host_fin = 1;
			f->state = TCP_ST_CLOSING;
			break;
		}
		tcp_flush_rx(s, f);
		if(f->state == TCP_ST_CLOSING && f->fin_sent && f->guest_fin) {
			flow_close(s, f);
		}
	}
}

static void nat_tcp(struct virtio_net_state* s, uint32_t src_ip,
		uint16_t sport, uint16_t dport, const uint8_t* tcp, uint32_t len) {
	uint32_t rip = s->last_dst_ip;
	if(rip == 0 || len < 20)
		return;
	uint32_t seq = ((uint32_t)tcp[4] << 24) | ((uint32_t)tcp[5] << 16) |
		((uint32_t)tcp[6] << 8) | tcp[7];
	uint32_t ack = ((uint32_t)tcp[8] << 24) | ((uint32_t)tcp[9] << 16) |
		((uint32_t)tcp[10] << 8) | tcp[11];
	uint8_t off = (uint8_t)((tcp[12] >> 4) * 4);
	if(off < 20 || off > len)
		return;
	uint8_t flags = tcp[13];
	const uint8_t* data = tcp + off;
	uint32_t dlen = len - off;
	net_flow_t* f = flow_find(s, rip, dport, sport);

	if((flags & 0x02) != 0 && f == NULL) { /* SYN */
		f = flow_alloc(s, FLOW_TCP);
		if(f == NULL)
			return;
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if(fd < 0) {
			f->used = 0;
			return;
		}
		set_nonblock(fd);
		struct sockaddr_in sa;
		make_sockaddr(&sa, rip, dport);
		connect(fd, (struct sockaddr*)&sa, sizeof(sa));
		f->fd = fd;
		f->gip = src_ip;
		f->gport = sport;
		f->rip = rip;
		f->rport = dport;
		f->hw_ip = rip;
		f->hw_port = dport;
		f->state = TCP_ST_CONNECTING;
		f->rcv_nxt = seq + 1;
		f->snd_nxt = host_rand(s) ^ (s->isn += 0x1020304u);
		f->snd_una = f->snd_nxt;
		f->host_fin = 0;
		f->fin_sent = 0;
		f->guest_fin = 0;
		f->rxlen = 0;
		f->txlen = 0;
		f->last_active = host_mono_ns(s);
		tcp_emit_seg(s, f, 0x12, NULL, 0); /* SYN|ACK */
		f->snd_nxt += 1;
		return;
	}
	if(f == NULL) {
		/* send RST for stray packets */
		return;
	}
	if((flags & 0x02) != 0) { /* retransmitted SYN: repeat SYN|ACK at ISN */
		f->snd_nxt -= 1;
		tcp_emit_seg(s, f, 0x12, NULL, 0);
		f->snd_nxt += 1;
		return;
	}
	f->last_active = host_mono_ns(s);
	if((flags & 0x10) != 0) { /* ACK */
		if((int32_t)(ack - f->snd_una) > 0)
			f->snd_una = ack;
	}
	if((f->state == TCP_ST_EST || f->state == TCP_ST_CONNECTING) &&
			dlen > 0) {
		if(seq == f->rcv_nxt) {
			if(f->txlen + dlen <= FLOW_TX_MAX) {
				memcpy(f->tx + f->txlen, data, dlen);
				f->txlen += dlen;
				f->rcv_nxt += dlen;
				if(f->state == TCP_ST_EST)
					tcp_flush_tx(s, f);
			} else {
				/* backpressure: drop and let peer retransmit */
				f->rcv_nxt += 1;
			}
		}
		tcp_emit_seg(s, f, 0x10, NULL, 0); /* ACK */
	}
	if((flags & 0x01) != 0) { /* FIN */
		f->guest_fin = 1;
		if(f->state == TCP_ST_EST) {
			f->rcv_nxt += 1;
			if(!f->fin_sent && net_rx_ready(s->dev)) {
				tcp_emit_seg(s, f, 0x11, NULL, 0);
				f->snd_nxt += 1;
				f->fin_sent = 1;
				f->state = TCP_ST_CLOSING;
			}
		}
	}
	if((flags & 0x04) != 0) { /* RST */
		flow_close(s, f);
		return;
	}
	tcp_poll(s, f);
}

/* ---- frames from guest --------------------------------------------- */

static void nat_input(struct virtio_net_state* s, const uint8_t* frame,
		uint32_t len) {
	if(len < 14)
		return;
	uint16_t type = rd16(frame + 12);
	if(type == 0x0806) {
		nat_arp(s, frame, len);
		return;
	}
	if(type != 0x0800)
		return;
	if(len < 14 + 20)
		return;
	const uint8_t* ip = frame + 14;
	if((ip[0] >> 4) != 4 || (ip[0] & 0xf) < 5)
		return;
	uint32_t ihl = (uint32_t)(ip[0] & 0xf) * 4;
	uint32_t tot = rd16(ip + 2);
	if(tot > len - 14 || tot < ihl)
		return;
	uint32_t src_ip = ((uint32_t)ip[12] << 24) | ((uint32_t)ip[13] << 16) |
		((uint32_t)ip[14] << 8) | ip[15];
	uint32_t dst_ip = ((uint32_t)ip[16] << 24) | ((uint32_t)ip[17] << 16) |
		((uint32_t)ip[18] << 8) | ip[19];
	uint8_t proto = ip[9];
	s->last_dst_ip = dst_ip;
	const uint8_t* l4 = ip + ihl;
	uint32_t l4len = tot - ihl;

	if(proto == 1) { /* ICMP */
		if(l4len < 8 || l4[0] != 8) /* echo request */
			return;
		if(dst_ip != GW_IP && dst_ip != DNS_IP) {
			nat_icmp(s, src_ip, dst_ip, l4, l4len);
			return;
		}
		uint8_t icmp[1500];
		if(l4len > sizeof(icmp))
			return;
		memcpy(icmp, l4, l4len);
		icmp[0] = 0; /* echo reply */
		icmp[1] = 0;
		wr16(icmp + 2, 0);
		wr16(icmp + 2, ip_checksum(icmp, l4len));
		uint8_t dmac[6];
		memcpy(dmac, s->guest_mac, 6);
		net_send_ip(s, dmac, dst_ip, src_ip, 1, icmp, l4len);
		return;
	}
	if(proto == 17 && l4len >= 8) {
		uint16_t sport = rd16(l4);
		uint16_t dport = rd16(l4 + 2);
		uint16_t ulen = rd16(l4 + 4);
		if(ulen < 8 || ulen > l4len)
			return;
		nat_udp(s, src_ip, sport, dport, l4 + 8, ulen - 8);
		return;
	}
	if(proto == 6 && l4len >= 20) {
		uint16_t sport = rd16(l4);
		uint16_t dport = rd16(l4 + 2);
		nat_tcp(s, src_ip, sport, dport, l4, l4len);
		return;
	}
}

/* ---- TX from guest ------------------------------------------------- */

static void net_tx(struct virtio_net_state* s) {
	ewvm_virtio_dev_t* dev = s->dev;
	uint32_t hdrlen = ((dev->driver_features >> VIRTIO_F_VERSION_1) & 1) ?
		12 : 10;
	uint16_t head = 0;
	int processed = 0;
	while(vq_pop(dev, NET_TX_QUEUE, &head)) {
		vq_desc_t chain[8];
		int n = 0;
		if(vq_chain(dev, NET_TX_QUEUE, head, chain, 8, &n) == 0) {
			uint8_t buf[1600];
			uint32_t total = 0;
			for(int i = 0; i < n && total < sizeof(buf); i++) {
				uint32_t len = chain[i].len;
				if(len > sizeof(buf) - total)
					len = sizeof(buf) - total;
				if(len > 0) {
					uint8_t* hp = vq_gpa_host(dev,
						chain[i].addr, len);
					if(hp != NULL)
						memcpy(buf + total, hp, len);
					else
						mem_read_buf(dev->vm,
							chain[i].addr,
							buf + total, len);
					total += len;
				}
			}
			if(total > hdrlen && s->nat_enabled)
				nat_input(s, buf + hdrlen, total - hdrlen);
		}
		vq_push_used(dev, NET_TX_QUEUE, head, 0);
		if(++processed >= 64)
			break;
	}
	if(processed > 0)
		vq_notify_used(dev);
}

/* ---- polling host sockets ------------------------------------------ */

void virtio_net_poll(ewvm_virtio_dev_t* dev) {
	if(dev == NULL || dev->priv == NULL)
		return;
	struct virtio_net_state* s = (struct virtio_net_state*)dev->priv;
	if(!s->nat_enabled)
		return;
	int any = 0;
	for(int i = 0; i < MAX_FLOWS; i++)
		if(s->flows[i].used && s->flows[i].fd >= 0)
			any = 1;
	if(!any)
		return;
	uint64_t now = host_mono_ns(s);
	for(int i = 0; i < MAX_FLOWS; i++) {
		net_flow_t* f = &s->flows[i];
		if(!f->used || f->fd < 0)
			continue;
		if(f->kind == FLOW_ICMP) {
			icmp_poll(s, f, now);
		} else if(f->kind == FLOW_UDP) {
			if(net_rx_ready(s->dev)) {
				uint8_t buf[1500];
				for(int k = 0; k < 8; k++) {
					ssize_t n = recvfrom(f->fd, buf,
							sizeof(buf), 0, NULL, NULL);
					if(n <= 0)
						break;
					f->last_active = now;
					flow_emit_udp(s, f, buf, (uint32_t)n);
					if(!net_rx_ready(s->dev))
						break;
				}
			}
			if(now - f->last_active > 120ULL * 1000000000ULL)
				flow_close(s, f);
		} else {
			tcp_poll(s, f);
			/* tcp_poll may refresh last_active past the loop's `now`;
			   re-sample so the unsigned delta cannot underflow and
			   instantly expire a live flow. */
			uint64_t t = host_mono_ns(s);
			if(f->used && t > f->last_active &&
					t - f->last_active > 300ULL * 1000000000ULL)
				flow_close(s, f);
		}
	}
}

/* ---- virtio-net device --------------------------------------------- */

static uint32_t net_read_config(void* priv, uint64_t off, unsigned size) {
	struct virtio_net_state* s = (struct virtio_net_state*)priv;
	uint8_t cfg[8];
	memcpy(cfg, s->guest_mac, 6);
	cfg[6] = (uint8_t)s->status;
	cfg[7] = (uint8_t)(s->status >> 8);
	uint32_t v = 0;
	if(off < sizeof(cfg)) {
		for(unsigned i = 0; i < size && off + i < sizeof(cfg); i++)
			v |= (uint32_t)cfg[off + i] << (8 * i);
	}
	return v;
}

static void net_notify(void* priv, uint32_t queue) {
	struct virtio_net_state* s = (struct virtio_net_state*)priv;
	if(queue == NET_TX_QUEUE)
		net_tx(s);
	else if(queue == NET_RX_QUEUE)
		virtio_net_poll(s->dev);
}

static void net_set_status(void* priv, uint32_t status) {
	(void)priv;
	(void)status;
}

static uint32_t net_queue_max(void* priv, uint32_t queue) {
	(void)priv;
	(void)queue;
	return NET_QUEUE_MAX;
}

static void net_destroy(void* priv) {
	struct virtio_net_state* s = (struct virtio_net_state*)priv;
	if(s == NULL)
		return;
	for(int i = 0; i < MAX_FLOWS; i++)
		if(s->flows[i].used && s->flows[i].fd >= 0)
			close(s->flows[i].fd);
	free(s);
}

ewvm_virtio_dev_t* virtio_net_create(ewvm_vm_t* vm, uint64_t base,
		uint32_t irq, int nat_enabled) {
	if(vm == NULL)
		return NULL;
	struct virtio_net_state* s =
		(struct virtio_net_state*)calloc(1, sizeof(*s));
	if(s == NULL)
		return NULL;
	s->nat_enabled = nat_enabled != 0;
	s->status = 1; /* link up */
	memcpy(s->guest_mac, guest_mac_cfg, 6);
	s->isn = 0x1234567u;
	nat_init(s);
	uint64_t features = (1ULL << VIRTIO_NET_F_MAC) |
		(1ULL << VIRTIO_NET_F_STATUS);
	ewvm_virtio_dev_t* dev = virtio_mmio_add(vm, base, irq,
			VIRTIO_ID_NET, features, 2, s);
	if(dev == NULL) {
		free(s);
		return NULL;
	}
	dev->read_config = net_read_config;
	dev->notify = net_notify;
	dev->set_status = net_set_status;
	dev->queue_max = net_queue_max;
	dev->destroy = net_destroy;
	s->dev = dev;
	return dev;
}
