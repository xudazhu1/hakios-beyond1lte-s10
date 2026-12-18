/*
 * Apple USBMux v1/v2 <-> local TCP (127.0.0.1) bridge over /dev/hakios-usbmux.
 * Speaks the wire protocol expected by AppleMobileDeviceService / libimobiledevice / usbmuxd.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "usbmux_proto.h"

#define MUX_PROTO_VERSION 0u
#define MUX_PROTO_CONTROL 1u
#define MUX_PROTO_SETUP   2u
#define MUX_PROTO_TCP     6u
#define MUX_V2_MAGIC      0xfeedfaceu

#define MAX_CONNS         64
#define MUX_MAX_PKT       16384
#define MUX_RX_MAX_PKT    (256u * 1024u)
#define MUX_MAX_PAYLOAD   14336   /* leaves room for 16B mux + 20B tcp header within 16KB */
#define DEV_WIN_BYTES     (64u * 1024u)

#define TH_FIN_BIT 0x01
#define TH_SYN_BIT 0x02
#define TH_RST_BIT 0x04
#define TH_PSH_BIT 0x08
#define TH_ACK_BIT 0x10

struct mux_v2_hdr {
	uint32_t protocol;
	uint32_t length;
	uint32_t magic;
	uint16_t tx_seq;
	uint16_t rx_seq;
} __attribute__((packed));

struct mux_ver_body {
	uint32_t major;
	uint32_t minor;
	uint32_t padding;
} __attribute__((packed));

struct mux_tcp_hdr {
	uint16_t sport;
	uint16_t dport;
	uint32_t seq;
	uint32_t ack;
	uint8_t  off_res;
	uint8_t  flags;
	uint16_t win;
	uint16_t sum;
	uint16_t urp;
} __attribute__((packed));

struct mux_conn {
	bool     in_use;
	int      fd;
	uint16_t host_port;
	uint16_t dev_port;
	uint32_t my_seq;
	uint32_t my_ack;
	uint32_t host_ack;
	uint32_t host_win;
};

static int mux_fd = -1;
static int mux_ver = 1;
static uint16_t mux_tx_seq = 0;
static uint16_t mux_rx_seq = 0;
static int wake_pipe[2] = { -1, -1 };

static pthread_mutex_t mux_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mux_conn conns[MAX_CONNS];

static void
wake_tx_thread(void)
{
	if (wake_pipe[1] >= 0) {
		uint8_t b = 1;
		(void)write(wake_pipe[1], &b, 1);
	}
}

static void
mux_write_raw(const void *buf, size_t len)
{
	if (mux_fd < 0 || len == 0 || len > MUX_MAX_PKT) {
		return;
	}
	ssize_t r = write(mux_fd, buf, len);
	if (r < 0) {
		fprintf(stderr, "usbmuxd: write /dev/hakios-usbmux (%zu) failed: %s\n", len, strerror(errno));
	}
}

static void
send_version_reply(uint32_t major, uint32_t minor, uint32_t req_len)
{
	if (req_len >= 28) {
		struct {
			struct mux_v2_hdr mh;
			struct mux_ver_body v;
		} __attribute__((packed)) pkt;
		memset(&pkt, 0, sizeof(pkt));
		pkt.mh.protocol = htonl(MUX_PROTO_VERSION);
		pkt.mh.length = htonl((uint32_t)sizeof(pkt));
		pkt.v.major = htonl(major);
		pkt.v.minor = htonl(minor);
		mux_write_raw(&pkt, sizeof(pkt));
	} else if (req_len == 16) {
		struct {
			uint32_t protocol;
			uint32_t length;
			uint32_t major;
			uint32_t minor;
		} __attribute__((packed)) pkt;
		pkt.protocol = htonl(MUX_PROTO_VERSION);
		pkt.length = htonl((uint32_t)sizeof(pkt));
		pkt.major = htonl(major);
		pkt.minor = htonl(minor);
		mux_write_raw(&pkt, sizeof(pkt));
	} else {
		struct {
			uint32_t protocol;
			uint32_t length;
			struct mux_ver_body v;
		} __attribute__((packed)) pkt;
		pkt.protocol = htonl(MUX_PROTO_VERSION);
		pkt.length = htonl((uint32_t)sizeof(pkt));
		pkt.v.major = htonl(major);
		pkt.v.minor = htonl(minor);
		pkt.v.padding = 0;
		mux_write_raw(&pkt, sizeof(pkt));
	}
}

/* Caller holds mux_lock */
static void
send_tcp_packet(uint16_t dev_port, uint16_t host_port, uint32_t seq, uint32_t ack,
    uint8_t flags, const uint8_t *payload, size_t payload_len)
{
	uint8_t pkt[MUX_MAX_PKT];
	size_t hdr_len = (mux_ver >= 2) ? sizeof(struct mux_v2_hdr) : 8;
	size_t total = hdr_len + sizeof(struct mux_tcp_hdr) + payload_len;

	if (total > sizeof(pkt)) {
		return;
	}
	if (mux_ver >= 2) {
		struct mux_v2_hdr *mh = (struct mux_v2_hdr *)pkt;
		mh->protocol = htonl(MUX_PROTO_TCP);
		mh->length = htonl((uint32_t)total);
		mh->magic = htonl(MUX_V2_MAGIC);
		mh->tx_seq = htons(mux_tx_seq++);
		mh->rx_seq = htons(mux_rx_seq);
	} else {
		uint32_t *h = (uint32_t *)pkt;
		h[0] = htonl(MUX_PROTO_TCP);
		h[1] = htonl((uint32_t)total);
	}
	struct mux_tcp_hdr *th = (struct mux_tcp_hdr *)(pkt + hdr_len);
	memset(th, 0, sizeof(*th));
	th->sport = htons(dev_port);
	th->dport = htons(host_port);
	th->seq = htonl(seq);
	th->ack = htonl(ack);
	th->off_res = (5u << 4);
	th->flags = flags;
	th->win = htons((uint16_t)(DEV_WIN_BYTES >> 8));
	if (payload_len > 0 && payload != NULL) {
		memcpy(pkt + hdr_len + sizeof(struct mux_tcp_hdr), payload, payload_len);
	}
	mux_write_raw(pkt, total);
}

static struct mux_conn *
find_conn(uint16_t host_port, uint16_t dev_port)
{
	for (int i = 0; i < MAX_CONNS; i++) {
		if (conns[i].in_use && conns[i].host_port == host_port && conns[i].dev_port == dev_port) {
			return &conns[i];
		}
	}
	return NULL;
}

static struct mux_conn *
alloc_conn(void)
{
	for (int i = 0; i < MAX_CONNS; i++) {
		if (!conns[i].in_use) {
			memset(&conns[i], 0, sizeof(conns[i]));
			conns[i].fd = -1;
			return &conns[i];
		}
	}
	return NULL;
}

static void
close_conn(struct mux_conn *c)
{
	if (!c->in_use) {
		return;
	}
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	c->in_use = false;
}

static void
reset_all_conns(void)
{
	for (int i = 0; i < MAX_CONNS; i++) {
		close_conn(&conns[i]);
	}
}

static int
connect_local(uint16_t port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	int one = 1;
	(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void
handle_tcp(const uint8_t *buf, size_t len)
{
	if (len < sizeof(struct mux_tcp_hdr)) {
		return;
	}
	const struct mux_tcp_hdr *th = (const struct mux_tcp_hdr *)buf;
	uint16_t host_port = ntohs(th->sport);
	uint16_t dev_port = ntohs(th->dport);
	uint32_t h_seq = ntohl(th->seq);
	uint32_t h_ack = ntohl(th->ack);
	uint32_t h_win = ((uint32_t)ntohs(th->win)) << 8;
	size_t tcp_hlen = ((size_t)(th->off_res >> 4)) * 4;
	if (tcp_hlen < sizeof(struct mux_tcp_hdr) || tcp_hlen > len) {
		return;
	}
	const uint8_t *payload = buf + tcp_hlen;
	size_t payload_len = len - tcp_hlen;

	if (th->flags & TH_SYN_BIT) {
		int fd = connect_local(dev_port);
		pthread_mutex_lock(&mux_lock);
		struct mux_conn *old = find_conn(host_port, dev_port);
		if (old != NULL) {
			close_conn(old);
		}
		if (fd < 0) {
			send_tcp_packet(dev_port, host_port, 0, h_seq + 1, TH_RST_BIT | TH_ACK_BIT, NULL, 0);
			pthread_mutex_unlock(&mux_lock);
			return;
		}
		struct mux_conn *c = alloc_conn();
		if (c == NULL) {
			close(fd);
			send_tcp_packet(dev_port, host_port, 0, h_seq + 1, TH_RST_BIT | TH_ACK_BIT, NULL, 0);
			pthread_mutex_unlock(&mux_lock);
			return;
		}
		c->in_use = true;
		c->fd = fd;
		c->host_port = host_port;
		c->dev_port = dev_port;
		c->my_seq = 1;
		c->my_ack = h_seq + 1;
		c->host_ack = 1;
		c->host_win = h_win > 0 ? h_win : 65536;
		send_tcp_packet(dev_port, host_port, c->my_seq, c->my_ack, TH_SYN_BIT | TH_ACK_BIT, NULL, 0);
		c->my_seq++;
		pthread_mutex_unlock(&mux_lock);
		wake_tx_thread();
		return;
	}

	pthread_mutex_lock(&mux_lock);
	struct mux_conn *c = find_conn(host_port, dev_port);
	if (c == NULL) {
		if (!(th->flags & TH_RST_BIT)) {
			send_tcp_packet(dev_port, host_port, h_ack, h_seq + (uint32_t)payload_len, TH_RST_BIT, NULL, 0);
		}
		pthread_mutex_unlock(&mux_lock);
		return;
	}

	if (th->flags & TH_RST_BIT) {
		close_conn(c);
		pthread_mutex_unlock(&mux_lock);
		wake_tx_thread();
		return;
	}

	if (th->flags & TH_ACK_BIT) {
		c->host_ack = h_ack;
		c->host_win = h_win > 0 ? h_win : 65536;
	}

	int target_fd = c->fd;
	if (payload_len > 0 && target_fd >= 0) {
		int32_t diff = (int32_t)(h_seq - c->my_ack);
		if (diff < 0) {
			uint32_t overlap = (uint32_t)(-diff);
			if (overlap >= payload_len) {
				send_tcp_packet(dev_port, host_port, c->my_seq, c->my_ack, TH_ACK_BIT, NULL, 0);
				pthread_mutex_unlock(&mux_lock);
				return;
			}
			payload += overlap;
			payload_len -= overlap;
		} else if (diff > 0) {
			send_tcp_packet(dev_port, host_port, c->my_seq, c->my_ack, TH_ACK_BIT, NULL, 0);
			pthread_mutex_unlock(&mux_lock);
			return;
		}
		c->my_ack += (uint32_t)payload_len;
		/* Send ACK immediately to keep host window open, then write to local socket */
		send_tcp_packet(dev_port, host_port, c->my_seq, c->my_ack, TH_ACK_BIT, NULL, 0);
		pthread_mutex_unlock(&mux_lock);

		size_t off = 0;
		while (off < payload_len) {
			ssize_t w = send(target_fd, payload + off, payload_len - off, MSG_NOSIGNAL);
			if (w <= 0) {
				if (w < 0 && errno == EINTR) {
					continue;
				}
				break;
			}
			off += (size_t)w;
		}
		pthread_mutex_lock(&mux_lock);
		c = find_conn(host_port, dev_port);
		if (c == NULL) {
			pthread_mutex_unlock(&mux_lock);
			return;
		}
	}

	if (th->flags & TH_FIN_BIT) {
		c->my_ack++;
		send_tcp_packet(dev_port, host_port, c->my_seq, c->my_ack, TH_FIN_BIT | TH_ACK_BIT, NULL, 0);
		close_conn(c);
	}
	pthread_mutex_unlock(&mux_lock);
	wake_tx_thread();
}

static void *
usb_rx_thread(void *arg)
{
	(void)arg;
	uint8_t *buf = malloc(MUX_RX_MAX_PKT);
	if (buf == NULL) {
		return NULL;
	}
	size_t acc = 0;

	for (;;) {
		if (mux_fd < 0) {
			mux_fd = open("/dev/hakios-usbmux", O_RDWR);
			if (mux_fd < 0) {
				sleep(1);
				continue;
			}
			acc = 0;
			fprintf(stderr, "usbmuxd: opened /dev/hakios-usbmux\n");
		}
		size_t space = MUX_RX_MAX_PKT - acc;
		if (space == 0) {
			acc = 0;
			space = MUX_RX_MAX_PKT;
		}
		ssize_t n = read(mux_fd, buf + acc, space > MUX_MAX_PKT ? MUX_MAX_PKT : space);
		if (n <= 0) {
			if (n < 0 && errno == EINTR) {
				continue;
			}
			usleep(10000);
			continue;
		}
		/* Only resync on an exact, complete VERSION handshake (never match random binary IPA payload) */
		if (acc > 0 && (n == 16 || n == 20 || n == 28)) {
			const uint8_t *cand = buf + acc;
			uint32_t p0, l0, w2, w3, w4, w5, w6;
			memcpy(&p0, cand + 0, 4); p0 = ntohl(p0);
			memcpy(&l0, cand + 4, 4); l0 = ntohl(l0);
			bool is_ver = false;
			if (p0 == MUX_PROTO_VERSION && l0 == (uint32_t)n) {
				if (n == 16) {
					memcpy(&w2, cand + 8, 4); w2 = ntohl(w2);
					memcpy(&w3, cand + 12, 4); w3 = ntohl(w3);
					is_ver = (w2 == 1 || w2 == 2) && w3 == 0;
				} else if (n == 20) {
					memcpy(&w2, cand + 8, 4); w2 = ntohl(w2);
					memcpy(&w3, cand + 12, 4); w3 = ntohl(w3);
					memcpy(&w4, cand + 16, 4); w4 = ntohl(w4);
					is_ver = (w2 == 1 || w2 == 2) && w3 == 0 && w4 == 0;
				} else {
					memcpy(&w2, cand + 8, 4); memcpy(&w3, cand + 12, 4);
					memcpy(&w4, cand + 16, 4); w4 = ntohl(w4);
					memcpy(&w5, cand + 20, 4); w5 = ntohl(w5);
					memcpy(&w6, cand + 24, 4); w6 = ntohl(w6);
					is_ver = w2 == 0 && w3 == 0 && (w4 == 1 || w4 == 2) && w5 == 0 && w6 == 0;
				}
			}
			if (is_ver) {
				memmove(buf, cand, (size_t)n);
				acc = 0;
			}
		}
		acc += (size_t)n;
		while (acc >= 8) {
			uint32_t proto, pkt_len;
			memcpy(&proto, buf + 0, 4); proto = ntohl(proto);
			memcpy(&pkt_len, buf + 4, 4); pkt_len = ntohl(pkt_len);
			bool proto_ok = (proto == MUX_PROTO_VERSION || proto == MUX_PROTO_CONTROL ||
			    proto == MUX_PROTO_SETUP || proto == MUX_PROTO_TCP);
			if (!proto_ok || pkt_len < 8 || pkt_len > MUX_RX_MAX_PKT ||
			    (proto == MUX_PROTO_VERSION && pkt_len != 16 && pkt_len != 20 && pkt_len != 28)) {
				fprintf(stderr, "usbmuxd: drop invalid mux pkt proto=%u len=%u (acc=%zu)\n", proto, pkt_len, acc);
				acc = 0;
				break;
			}
			if (proto == MUX_PROTO_TCP && mux_ver >= 2 && pkt_len >= sizeof(struct mux_v2_hdr)) {
				if (acc < sizeof(struct mux_v2_hdr)) {
					break;
				}
				uint32_t magic;
				memcpy(&magic, buf + 8, 4);
				if (ntohl(magic) != MUX_V2_MAGIC) {
					fprintf(stderr, "usbmuxd: drop bad mux v2 magic=%#x len=%u (acc=%zu)\n",
					    ntohl(magic), pkt_len, acc);
					acc = 0;
					break;
				}
			}
			if (acc < pkt_len) {
				/* Reassemble multi-chunk USB transfer (> 16 KB) */
				break;
			}
			size_t cur_len = pkt_len;

			if (proto == MUX_PROTO_VERSION) {
				uint32_t major = 1, minor = 0;
				if (cur_len >= 28) {
					const struct mux_ver_body *vb = (const struct mux_ver_body *)(buf + 16);
					major = ntohl(vb->major);
					minor = ntohl(vb->minor);
				} else if (cur_len >= 16) {
					major = ntohl(*(uint32_t *)(buf + 8));
					minor = ntohl(*(uint32_t *)(buf + 12));
				}
				pthread_mutex_lock(&mux_lock);
				reset_all_conns();
				mux_ver = (major >= 2) ? 2 : 1;
				mux_tx_seq = 0;
				mux_rx_seq = 0;
				send_version_reply((uint32_t)mux_ver, 0, (uint32_t)cur_len);
				pthread_mutex_unlock(&mux_lock);
				wake_tx_thread();
			} else {
				size_t hdr_len = 8;
				if (mux_ver >= 2 && cur_len >= sizeof(struct mux_v2_hdr)) {
					const struct mux_v2_hdr *mh = (const struct mux_v2_hdr *)buf;
					if (ntohl(mh->magic) == MUX_V2_MAGIC) {
						pthread_mutex_lock(&mux_lock);
						mux_rx_seq = ntohs(mh->tx_seq);
						pthread_mutex_unlock(&mux_lock);
						hdr_len = sizeof(struct mux_v2_hdr);
					}
				}
				if (proto == MUX_PROTO_TCP && cur_len > hdr_len) {
					handle_tcp(buf + hdr_len, cur_len - hdr_len);
				}
			}

			if (acc > cur_len) {
				memmove(buf, buf + cur_len, acc - cur_len);
				acc -= cur_len;
			} else {
				acc = 0;
			}
		}
	}
	free(buf);
	return NULL;
}

static void *
tcp_tx_thread(void *arg)
{
	(void)arg;
	struct pollfd pfds[MAX_CONNS + 1];
	int map[MAX_CONNS + 1];
	uint8_t data[MUX_MAX_PAYLOAD];

	for (;;) {
		int nfds = 0;
		pfds[nfds].fd = wake_pipe[0];
		pfds[nfds].events = POLLIN;
		map[nfds] = -1;
		nfds++;

		pthread_mutex_lock(&mux_lock);
		for (int i = 0; i < MAX_CONNS; i++) {
			if (conns[i].in_use && conns[i].fd >= 0) {
				uint32_t inflight = conns[i].my_seq - conns[i].host_ack;
				if (inflight < conns[i].host_win) {
					pfds[nfds].fd = conns[i].fd;
					pfds[nfds].events = POLLIN;
					map[nfds] = i;
					nfds++;
				}
			}
		}
		pthread_mutex_unlock(&mux_lock);

		int r = poll(pfds, (nfds_t)nfds, 100);
		if (r <= 0) {
			continue;
		}
		if (pfds[0].revents & POLLIN) {
			uint8_t drain[64];
			(void)read(wake_pipe[0], drain, sizeof(drain));
		}
		for (int k = 1; k < nfds; k++) {
			if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) {
				continue;
			}
			int idx = map[k];
			pthread_mutex_lock(&mux_lock);
			if (!conns[idx].in_use || conns[idx].fd != pfds[k].fd) {
				pthread_mutex_unlock(&mux_lock);
				continue;
			}
			uint32_t inflight = conns[idx].my_seq - conns[idx].host_ack;
			uint32_t avail = (conns[idx].host_win > inflight) ? (conns[idx].host_win - inflight) : 0;
			if (avail == 0) {
				pthread_mutex_unlock(&mux_lock);
				continue;
			}
			size_t to_read = avail > sizeof(data) ? sizeof(data) : avail;
			int fd = conns[idx].fd;
			uint16_t dp = conns[idx].dev_port, hp = conns[idx].host_port;
			pthread_mutex_unlock(&mux_lock);

			ssize_t got = recv(fd, data, to_read, 0);
			pthread_mutex_lock(&mux_lock);
			if (!conns[idx].in_use || conns[idx].fd != fd) {
				pthread_mutex_unlock(&mux_lock);
				continue;
			}
			if (got > 0) {
				size_t hdr_sz = (mux_ver >= 2 ? sizeof(struct mux_v2_hdr) : 8) + sizeof(struct mux_tcp_hdr);
				if (((hdr_sz + (size_t)got) & 511u) == 0 && got > 1) {
					/* Split 1 byte off so USB Bulk IN never lands on a 512B MPS boundary (no ZLP needed) */
					size_t first = (size_t)got - 1;
					send_tcp_packet(dp, hp, conns[idx].my_seq, conns[idx].my_ack,
					    TH_ACK_BIT, data, first);
					conns[idx].my_seq += (uint32_t)first;
					send_tcp_packet(dp, hp, conns[idx].my_seq, conns[idx].my_ack,
					    TH_ACK_BIT, data + first, 1);
					conns[idx].my_seq += 1;
				} else {
					send_tcp_packet(dp, hp, conns[idx].my_seq, conns[idx].my_ack,
					    TH_ACK_BIT, data, (size_t)got);
					conns[idx].my_seq += (uint32_t)got;
				}
			} else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
				send_tcp_packet(dp, hp, conns[idx].my_seq, conns[idx].my_ack,
				    TH_FIN_BIT | TH_ACK_BIT, NULL, 0);
				conns[idx].my_seq++;
				close_conn(&conns[idx]);
			}
			pthread_mutex_unlock(&mux_lock);
		}
	}
	return NULL;
}

void
usbmux_bridge_start(void)
{
	pthread_t t1, t2;

	if (pipe(wake_pipe) == 0) {
		fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);
		fcntl(wake_pipe[1], F_SETFL, O_NONBLOCK);
	}
	if (pthread_create(&t1, NULL, usb_rx_thread, NULL) == 0) {
		pthread_detach(t1);
	}
	if (pthread_create(&t2, NULL, tcp_tx_thread, NULL) == 0) {
		pthread_detach(t2);
	}
}
