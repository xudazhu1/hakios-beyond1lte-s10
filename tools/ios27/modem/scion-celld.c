// SPDX-License-Identifier: MIT-0
/*
 * scion-celld: the Galaxy S9/S10's cellular data context (scion-kernel drivers/modem/hakios.shannon.c, cp_if=1:
 * pdp_ip0) made a network service iOS knows, so that names resolve and iOS routes over cellular when nothing better is up.
 *
 * It reads three of the kernel's sysctls every few seconds:
 *   kern.hakios.cp.info   one line: stage, registration, technology, bars, dBm, operator code, SIM, data (1: pdp_ip0 up)
 *   kern.hakios.cp.addr   root only: "ADDRESS DNS1 DNS2" of the active IPv4 context, empty without one
 *   kern.hakios.cp.addr6  root only: "ADDRESS DNS1 DNS2" of the active IPv6 context, empty without one
 * and, while the context is up, publishes into configd's dynamic store (what CommCenter does on an iPhone):
 *   State:/Network/Service/<ID>        PrimaryRank = Last  (Wi-Fi, or anything else with a default route, wins)
 *   State:/Network/Service/<ID>/IPv4   Addresses, InterfaceName pdp_ip0, Router = the address (point to point: every
 *                                      route goes straight out of the interface)
 *   State:/Network/Service/<ID>/IPv6   Addresses, DestAddresses, PrefixLength 64, Flags 0, InterfaceName, Router = fe80::1
 *                                      (gl900: a link-local router, not the context's own address: IPMonitor gives
 *                                      Router to SIOCDRADD_IN6 as the default router, and the kernel's route lookup
 *                                      for a gateway that is our own address finds the default route itself and
 *                                      answers EHOSTUNREACH; the link-local gateway resolves through pdp_ip0's
 *                                      fe80::/64 link-local route, and the CP needs no neighbour discovery)
 *   State:/Network/Service/<ID>/DNS    ServerAddresses = the context's DNS servers (IPv4 and IPv6)
 * IPMonitor then makes the default route, the resolver configuration and the network state from them as for any
 * service. When the context goes away the keys are removed. Nothing else is touched; no Apple file is changed.
 *
 * Without the modem (cp= absent: stage 0) or when its run has ended (state 100 or more) it exits 0 and launchd leaves
 * it. A line per change goes to /private/var/log/scion-celld.log (the addresses are never written there).
 *
 *   scion-celld          the daemon
 *   scion-celld -d       one look: the kernel's line and configd's global IPv4 and DNS state, then exit
 */
#include <arpa/inet.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef IPV6_BOUND_IF
#define IPV6_BOUND_IF 125
#endif

/* SystemConfiguration's dynamic store (public C API; declared here because the iPhoneOS SDK does not ship its header) */
typedef const struct __SCDynamicStore *SCDynamicStoreRef;
extern SCDynamicStoreRef SCDynamicStoreCreate(CFAllocatorRef, CFStringRef, void *, void *);
extern Boolean SCDynamicStoreSetMultiple(SCDynamicStoreRef, CFDictionaryRef, CFArrayRef, CFArrayRef);
extern CFPropertyListRef SCDynamicStoreCopyValue(SCDynamicStoreRef, CFStringRef);
extern int SCError(void);
extern const char *SCErrorString(int);

#define SERVICE_ID      "5C10D000-CE11-4A7A-9000-5C1000000001"
#define PDP_ROUTER6     "fe80::1"
#define LOG             "/private/var/log/scion-celld.log"

static void
say(const char *fmt, ...)
{
	char line[512];
	time_t t = time(NULL);
	struct tm tm;
	struct stat st;
	va_list ap;
	FILE *f;

	gmtime_r(&t, &tm);
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (stat(LOG, &st) == 0 && st.st_size > 256 * 1024) {
		(void)truncate(LOG, 0);
	}
	if ((f = fopen(LOG, "a")) != NULL) {
		fprintf(f, "%04d-%02d-%02dT%02d:%02d:%02dZ %s\n", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
		    tm.tm_min, tm.tm_sec, line);
		fclose(f);
	}
	fprintf(stderr, "scion-celld: %s\n", line);
}

static bool
read_line(const char *name, char *out, size_t n)
{
	size_t len = n;
	const char *fake = getenv("SCION_CELLD_FAKE");

	out[0] = 0;
	if (fake != NULL) {
		/* a model run off the phone: the file's three lines stand for cp.info, cp.addr and cp.addr6 */
		FILE *f = fopen(fake, "r");
		char l1[256] = "", l2[256] = "", l3[256] = "";
		const char *pick;

		if (f == NULL) {
			return false;
		}
		if (fgets(l1, sizeof(l1), f) != NULL) {
			if (fgets(l2, sizeof(l2), f) != NULL) {
				(void)fgets(l3, sizeof(l3), f);
			}
		}
		fclose(f);
		pick = strstr(name, ".addr6") != NULL ? l3 : strstr(name, ".addr") != NULL ? l2 : l1;
		strlcpy(out, pick, n);
		out[strcspn(out, "\n")] = 0;
		return true;
	}
	if (sysctlbyname(name, out, &len, NULL, 0) != 0) {
		out[0] = 0;
		return false;
	}
	out[n - 1] = 0;
	return true;
}

/* the value of KEY=... in the kernel's info line, as an integer (DEF if absent) */
static long
field(const char *info, const char *key, long def)
{
	char pat[24];
	const char *p;

	snprintf(pat, sizeof(pat), "%s=", key);
	for (p = info; (p = strstr(p, pat)) != NULL; p++) {
		if (p == info || p[-1] == ' ') {
			return strtol(p + strlen(pat), NULL, 10);
		}
	}
	return def;
}

static bool
is_addr(const char *s)
{
	unsigned a, b, c, d;
	char x;

	return s != NULL && sscanf(s, "%u.%u.%u.%u%c", &a, &b, &c, &d, &x) == 4 && a > 0 && a < 224 && a != 127 &&
	       b < 256 && c < 256 && d < 256;
}

static bool
is_addr6(const char *s)
{
	struct in6_addr a;

	return s != NULL && inet_pton(AF_INET6, s, &a) == 1 && !IN6_IS_ADDR_UNSPECIFIED(&a) &&
	       !IN6_IS_ADDR_LOOPBACK(&a) && !IN6_IS_ADDR_MULTICAST(&a) && !IN6_IS_ADDR_LINKLOCAL(&a);
}

/* A DNS server address: a routable IPv6 address, or the local proxy's ::1. */
static bool
is_dns6(const char *s)
{
	return is_addr6(s) || (s != NULL && strcmp(s, "::1") == 0);
}

static CFStringRef
str(const char *s)
{
	return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

static CFStringRef
key(const char *entity)
{
	return entity == NULL ? str("State:/Network/Service/" SERVICE_ID) :
	       CFStringCreateWithFormat(NULL, NULL, CFSTR("State:/Network/Service/" SERVICE_ID "/%s"), entity);
}

static void
add_dns(CFMutableArrayRef servers, const char *s, const char *seen[], unsigned *nseen)
{
	for (unsigned i = 0; i < *nseen; i++) {
		if (strcmp(seen[i], s) == 0) {
			return;
		}
	}
	if (*nseen < 4) {
		seen[(*nseen)++] = s;
		CFStringRef t = str(s);

		if (t != NULL) {
			CFArrayAppendValue(servers, t);
			CFRelease(t);
		}
	}
}

/*
 * gl918 diagnostic + local DNS64 proxy.
 *
 * Safari/WebKit does not use a CLAT46 address for names that only have A records; on 464XLAT networks the
 * carrier's DNS64 server is what answers the AAAA query with a synthetic 64:ff9b::/96 address, which Safari
 * then reaches natively over IPv6 through the network's NAT64. This carrier's DNS here answers ipv4only.arpa
 * and www.ifeng.com AAAA with NODATA, so the daemon listens on [::1]:53, publishes ::1 as the service's DNS
 * server while CLAT46 is active, forwards queries to the context's IPv6 DNS servers, and for an AAAA question
 * with no AAAA answer asks the same server for A and returns the IPv4 addresses as AAAA under 64:ff9b::/96.
 * (Temporary diagnostics: store/NWI dumps and the synthesis log line are removed once this is proven.)
 */
#define DNS64_MAXQ	1500
#define DNS64_MAXR	2048

struct dns64_question {
	size_t qend;
	uint16_t id, qtype, qclass;
	bool has_opt;
};

static const unsigned char dns64_pfx[12] = { 0x00, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0 };
static int dns64_fd = -1;
static bool dns64_on;
static char dns64_s1[64], dns64_s2[64];
static pthread_mutex_t dns64_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned dns64_logged;

static uint16_t
d64_u16(const unsigned char *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t
d64_u32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void
d64_put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

static void
d64_put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

/* Offset just past the (possibly compressed) name at off, or 0 when it is malformed. */
static size_t
d64_name_skip(const unsigned char *m, size_t len, size_t off)
{
	size_t p = off;

	while (p < len) {
		unsigned c = m[p];

		if (c == 0) {
			return p + 1;
		}
		if ((c & 0xc0) == 0xc0) {
			if (p + 1 >= len) {
				return 0;
			}
			if ((((size_t)(c & 0x3f) << 8) | m[p + 1]) >= len) {
				return 0;
			}
			return p + 2;
		}
		if ((c & 0xc0) != 0 || p + 1 + c > len) {
			return 0;
		}
		p += 1 + c;
	}
	return 0;
}

/* Append the name at off as uncompressed labels (following compression pointers) to o[*op...]. */
static bool
d64_name_write(const unsigned char *m, size_t len, size_t off, unsigned char *o, size_t cap, size_t *op)
{
	size_t pos = off;
	int jumps = 0;

	for (;;) {
		unsigned c;

		if (pos >= len) {
			return false;
		}
		c = m[pos];
		if (c == 0) {
			if (*op >= cap) {
				return false;
			}
			o[(*op)++] = 0;
			return true;
		}
		if ((c & 0xc0) == 0xc0) {
			size_t ptr;

			if (pos + 1 >= len) {
				return false;
			}
			ptr = ((size_t)(c & 0x3f) << 8) | m[pos + 1];
			if (ptr >= len || ++jumps > 64) {
				return false;
			}
			pos = ptr;
			continue;
		}
		if ((c & 0xc0) != 0 || pos + 1 + c > len || *op + 1 + c > cap) {
			return false;
		}
		o[*op] = (unsigned char)c;
		(*op)++;
		memcpy(o + *op, m + pos + 1, c);
		*op += c;
		pos += 1 + c;
	}
}

static size_t
d64_rr_skip(const unsigned char *m, size_t len, size_t off)
{
	size_t p = d64_name_skip(m, len, off);
	size_t rd;

	if (p == 0 || p + 10 > len) {
		return 0;
	}
	rd = d64_u16(m + p + 8);
	if (p + 10 + rd > len) {
		return 0;
	}
	return p + 10 + rd;
}

static bool
d64_parse_query(const unsigned char *q, size_t len, struct dns64_question *o)
{
	size_t p, an, ns, ar;
	uint16_t qd;

	if (len < 12 || (q[2] & 0x80) != 0) {
		return false;
	}
	qd = d64_u16(q + 4);
	if (qd != 1) {
		return false;
	}
	p = d64_name_skip(q, len, 12);
	if (p == 0 || p + 4 > len) {
		return false;
	}
	o->id = d64_u16(q);
	o->qtype = d64_u16(q + p);
	o->qclass = d64_u16(q + p + 2);
	o->qend = p + 4;
	p = o->qend;
	an = d64_u16(q + 6);
	ns = d64_u16(q + 8);
	ar = d64_u16(q + 10);
	for (size_t i = 0; i < an + ns; i++) {
		p = d64_rr_skip(q, len, p);
		if (p == 0) {
			return false;
		}
	}
	o->has_opt = false;
	for (size_t i = 0; i < ar; i++) {
		size_t np = d64_name_skip(q, len, p);
		uint16_t type, rd;

		if (np == 0 || np + 10 > len) {
			return false;
		}
		type = d64_u16(q + np);
		rd = d64_u16(q + np + 8);
		if (type == 41) {
			o->has_opt = true;
		}
		if (np + 10 + rd > len) {
			return false;
		}
		p = np + 10 + rd;
	}
	return true;
}

/* Does a response have an A/AAAA record of class IN in its answer section? */
static bool
d64_has_answer(const unsigned char *r, size_t len, uint16_t want, uint16_t cls)
{
	uint16_t qd, an;
	size_t p = 12;

	if (len < 12) {
		return false;
	}
	qd = d64_u16(r + 4);
	an = d64_u16(r + 6);
	for (uint16_t i = 0; i < qd; i++) {
		p = d64_name_skip(r, len, p);
		if (p == 0 || p + 4 > len) {
			return false;
		}
		p += 4;
	}
	for (uint16_t i = 0; i < an; i++) {
		size_t np = d64_name_skip(r, len, p);
		uint16_t type, c, rd;

		if (np == 0 || np + 10 > len) {
			return false;
		}
		type = d64_u16(r + np);
		c = d64_u16(r + np + 2);
		rd = d64_u16(r + np + 8);
		if (np + 10 + rd > len) {
			return false;
		}
		if (type == want && c == cls && ((want == 1 && rd == 4) || (want == 28 && rd == 16))) {
			return true;
		}
		p = np + 10 + rd;
	}
	return false;
}

static int
d64_try_server(const char *server, const unsigned char *q, size_t qlen, unsigned char *r, size_t rcap)
{
	struct sockaddr_in6 to;
	unsigned int ifindex;
	struct timeval tv;
	int fd;
	ssize_t n;

	bzero(&to, sizeof(to));
	to.sin6_len = sizeof(to);
	to.sin6_family = AF_INET6;
	to.sin6_port = htons(53);
	if (inet_pton(AF_INET6, server, &to.sin6_addr) != 1) {
		return -1;
	}
	if ((fd = socket(AF_INET6, SOCK_DGRAM, 0)) < 0) {
		return -1;
	}
	ifindex = if_nametoindex("pdp_ip0");
	if (ifindex != 0) {
		(void)setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &ifindex, sizeof(ifindex));
	}
	tv.tv_sec = 1;
	tv.tv_usec = 200000;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (connect(fd, (struct sockaddr *)(void *)&to, sizeof(to)) != 0) {
		close(fd);
		return -1;
	}
	if (send(fd, q, qlen, 0) != (ssize_t)qlen) {
		close(fd);
		return -1;
	}
	n = recv(fd, r, rcap, 0);
	close(fd);
	if (n < 12 || (r[2] & 0x80) == 0) {
		return -1;
	}
	if (q[0] != r[0] || q[1] != r[1]) {
		return -1;
	}
	return (int)n;
}

static int
d64_exchange(const unsigned char *q, size_t qlen, unsigned char *r, size_t rcap)
{
	char s1[64], s2[64];
	bool on;
	int n;

	pthread_mutex_lock(&dns64_mu);
	on = dns64_on;
	strlcpy(s1, dns64_s1, sizeof(s1));
	strlcpy(s2, dns64_s2, sizeof(s2));
	pthread_mutex_unlock(&dns64_mu);
	if (!on) {
		return -1;
	}
	if (s1[0] != 0) {
		n = d64_try_server(s1, q, qlen, r, rcap);
		if (n > 0) {
			return n;
		}
	}
	if (s2[0] != 0 && strcmp(s2, s1) != 0) {
		return d64_try_server(s2, q, qlen, r, rcap);
	}
	return -1;
}

static int
d64_subquery(const unsigned char *q, const struct dns64_question *qi, uint16_t qtype, unsigned char *out, size_t cap)
{
	if (qi->qend < 16 || qi->qend > cap) {
		return -1;
	}
	bzero(out, 12);
	out[0] = q[0];
	out[1] = q[1];
	out[2] = 0x01;          /* RD */
	d64_put16(out + 4, 1);
	memcpy(out + 12, q + 12, qi->qend - 12);
	d64_put16(out + qi->qend - 4, qtype);
	d64_put16(out + qi->qend - 2, qi->qclass);
	return (int)qi->qend;
}

static int
d64_simple_reply(const unsigned char *q, const struct dns64_question *qi, unsigned char *r, size_t rcap, unsigned char rcode)
{
	size_t qlen;

	if (qi->qend < 12 || qi->qend > rcap) {
		return 0;
	}
	qlen = qi->qend - 12;
	bzero(r, 12);
	r[0] = q[0];
	r[1] = q[1];
	r[2] = (unsigned char)(0x80 | (q[2] & 0x01));
	r[3] = (unsigned char)(0x80 | (rcode & 0x0f));
	d64_put16(r + 4, 1);
	memcpy(r + 12, q + 12, qlen);
	return (int)(12 + qlen);
}

static int
d64_servfail(const unsigned char *q, const struct dns64_question *qi, unsigned char *r, size_t rcap)
{
	return d64_simple_reply(q, qi, r, rcap, 2);
}

static int
d64_synth(const unsigned char *q, const struct dns64_question *qi, const unsigned char *a, size_t alen,
    unsigned char *r, size_t rcap)
{
	uint16_t an;
	size_t p, o = 12;
	unsigned made = 0, an_out = 0;
	bool opt;

	if (alen < 12 || d64_u16(a + 4) != 1 || qi->qclass != 1) {
		return -1;
	}
	an = d64_u16(a + 6);
	p = d64_name_skip(a, alen, 12);
	if (p == 0 || p + 4 > alen) {
		return -1;
	}
	p += 4;
	if (!d64_name_write(q, qi->qend, 12, r, rcap, &o)) {
		return -1;
	}
	if (o + 4 > rcap) {
		return -1;
	}
	d64_put16(r + o, 28);
	o += 2;
	d64_put16(r + o, 1);
	o += 2;
	for (uint16_t i = 0; i < an; i++) {
		size_t rs = p, np, rdata, rrend;
		uint16_t type, cls, rdl;
		uint32_t ttl;

		if ((np = d64_name_skip(a, alen, p)) == 0 || np + 10 > alen) {
			return -1;
		}
		type = d64_u16(a + np);
		cls = d64_u16(a + np + 2);
		ttl = d64_u32(a + np + 4);
		rdl = d64_u16(a + np + 8);
		rdata = np + 10;
		rrend = rdata + rdl;
		if (rrend > alen) {
			return -1;
		}
		p = rrend;
		if (cls != 1) {
			continue;
		}
		if (type == 1 && rdl == 4) {
			if (!d64_name_write(a, alen, rs, r, rcap, &o) || o + 10 + 16 > rcap) {
				return -1;
			}
			d64_put16(r + o, 28);
			d64_put16(r + o + 2, 1);
			d64_put32(r + o + 4, ttl);
			d64_put16(r + o + 8, 16);
			o += 10;
			memcpy(r + o, dns64_pfx, 12);
			memcpy(r + o + 12, a + rdata, 4);
			o += 16;
			made++;
			an_out++;
		} else if ((type == 5 || type == 39) && rdl != 0) {
			/* CNAME/DNAME: keep the name chain with its target decompressed. */
			size_t before, lpos;

			if (!d64_name_write(a, alen, rs, r, rcap, &o) || o + 10 > rcap) {
				return -1;
			}
			d64_put16(r + o, type);
			d64_put16(r + o + 2, 1);
			d64_put32(r + o + 4, ttl);
			lpos = o + 8;
			o += 10;
			before = o;
			if (!d64_name_write(a, alen, rdata, r, rcap, &o)) {
				return -1;
			}
			if (o - before > 0xffff) {
				return -1;
			}
			d64_put16(r + lpos, (uint16_t)(o - before));
			an_out++;
		}
	}
	if (made == 0 || an_out > 0xffff) {
		return -1;
	}
	opt = qi->has_opt && o + 11 <= rcap;
	if (opt) {
		r[o++] = 0;
		d64_put16(r + o, 41);
		o += 2;
		d64_put16(r + o, 0x04d0);
		o += 2;
		d64_put32(r + o, 0);
		o += 4;
		d64_put16(r + o, 0);
		o += 2;
	}
	r[0] = q[0];
	r[1] = q[1];
	r[2] = (unsigned char)(0x80 | (q[2] & 0x01));
	r[3] = 0x80;            /* RA, rcode 0 */
	d64_put16(r + 4, 1);
	d64_put16(r + 6, (uint16_t)an_out);
	d64_put16(r + 8, 0);
	d64_put16(r + 10, opt ? 1 : 0);
	return (int)o;
}

static void
d64_qname_text(const unsigned char *m, size_t len, char *out, size_t cap)
{
	size_t p = 12, o = 0;
	int labels = 0;

	while (p < len && o + 1 < cap && labels < 8) {
		unsigned c = m[p];

		if (c == 0 || (c & 0xc0) != 0 || p + 1 + c > len) {
			break;
		}
		if (o > 0 && o + 1 < cap) {
			out[o++] = '.';
		}
		for (unsigned i = 0; i < c && o + 1 < cap; i++) {
			unsigned char ch = m[p + 1 + i];

			out[o++] = (ch >= 33 && ch < 127 && ch != '\\') ? (char)ch : '?';
		}
		p += 1 + c;
		labels++;
	}
	out[o] = 0;
}

static int
d64_handle(const unsigned char *q, size_t qlen, unsigned char *r, size_t rcap)
{
	struct dns64_question qi;
	unsigned char sub[DNS64_MAXQ], a6[DNS64_MAXR], a[DNS64_MAXR];
	int l6, n6 = -1, la, na, out;

	if (!d64_parse_query(q, qlen, &qi)) {
		return 0;
	}
	if (qi.qtype == 65 && qi.qclass == 1) {
		/* An HTTPS RR's ipv4hint would only send Safari back to IPv4; NODATA makes it use AAAA/A. */
		return d64_simple_reply(q, &qi, r, rcap, 0);
	}
	if (qi.qtype != 28 || qi.qclass != 1) {
		int n = d64_exchange(q, qlen, r, rcap);

		return n > 0 ? n : d64_servfail(q, &qi, r, rcap);
	}
	l6 = d64_subquery(q, &qi, 28, sub, sizeof(sub));
	if (l6 > 0) {
		n6 = d64_exchange(sub, (size_t)l6, a6, sizeof(a6));
	}
	if (n6 > 0 && ((a6[3] & 0x0f) != 0 || d64_has_answer(a6, (size_t)n6, 28, 1))) {
		if (n6 <= (int)rcap) {
			memcpy(r, a6, (size_t)n6);
			return n6;
		}
	}
	la = d64_subquery(q, &qi, 1, sub, sizeof(sub));
	if (la > 0) {
		na = d64_exchange(sub, (size_t)la, a, sizeof(a));
		if (na > 0 && (a[3] & 0x0f) == 0 && d64_has_answer(a, (size_t)na, 1, 1)) {
			out = d64_synth(q, &qi, a, (size_t)na, r, rcap);
			if (out > 0) {
				if (dns64_logged < 120) {
					char name[80];

					dns64_logged++;
					d64_qname_text(q, qlen, name, sizeof(name));
					say("dns64: %s: synthesized AAAA under 64:ff9b::/96", name);
				}
				return out;
			}
		}
	}
	if (n6 > 0 && n6 <= (int)rcap) {
		memcpy(r, a6, (size_t)n6);
		return n6;
	}
	return d64_servfail(q, &qi, r, rcap);
}

static void *
dns64_thread(void *arg)
{
	(void)arg;
	for (;;) {
		unsigned char q[DNS64_MAXQ], r[DNS64_MAXR];
		struct sockaddr_storage from;
		socklen_t fl = sizeof(from);
		ssize_t n;
		int len;

		n = recvfrom(dns64_fd, q, sizeof(q), 0, (struct sockaddr *)(void *)&from, &fl);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			usleep(10000);
			continue;
		}
		if (n < 12) {
			continue;
		}
		len = d64_handle(q, (size_t)n, r, sizeof(r));
		if (len > 0) {
			(void)sendto(dns64_fd, r, (size_t)len, 0, (struct sockaddr *)(void *)&from, fl);
		}
	}
	return NULL;
}

static int
dns64_start(void)
{
	struct sockaddr_in6 a;
	pthread_t th;
	int fd, e, one = 1;

	if ((fd = socket(AF_INET6, SOCK_DGRAM, 0)) < 0) {
		return -errno;
	}
	(void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	bzero(&a, sizeof(a));
	a.sin6_len = sizeof(a);
	a.sin6_family = AF_INET6;
	a.sin6_port = htons(53);
	if (inet_pton(AF_INET6, "::1", &a.sin6_addr) != 1 ||
	    bind(fd, (struct sockaddr *)(void *)&a, sizeof(a)) != 0) {
		e = errno;
		close(fd);
		return -(e != 0 ? e : EINVAL);
	}
	dns64_fd = fd;
	e = pthread_create(&th, NULL, dns64_thread, NULL);
	if (e != 0) {
		close(fd);
		dns64_fd = -1;
		return -e;
	}
	(void)pthread_detach(th);
	return 0;
}

static bool
dns64_bound(void)
{
	return dns64_fd >= 0;
}

static void
dns64_configure(bool on, const char *s1, const char *s2)
{
	pthread_mutex_lock(&dns64_mu);
	if (on) {
		strlcpy(dns64_s1, s1 != NULL ? s1 : "", sizeof(dns64_s1));
		strlcpy(dns64_s2, s2 != NULL ? s2 : "", sizeof(dns64_s2));
	} else {
		dns64_s1[0] = 0;
		dns64_s2[0] = 0;
	}
	dns64_on = on && (dns64_s1[0] != 0 || dns64_s2[0] != 0);
	pthread_mutex_unlock(&dns64_mu);
}

/* gl918 temporary: what IPMonitor put in NWI for pdp_ip0 (NWI_IFSTATE_FLAGS_HAS_CLAT46 is 0x40). */
static void
diag_nwi(void)
{
	void *(*copyfn)(void) = (void *(*)(void))dlsym(RTLD_DEFAULT, "nwi_state_copy");
	void (*relfn)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "nwi_state_release");
	void *(*firstfn)(void *, int) = (void *(*)(void *, int))dlsym(RTLD_DEFAULT, "nwi_state_get_first_ifstate");
	void *(*nextfn)(void *, int) = (void *(*)(void *, int))dlsym(RTLD_DEFAULT, "nwi_ifstate_get_next");
	const char *(*namefn)(void *) = (const char *(*)(void *))dlsym(RTLD_DEFAULT, "nwi_ifstate_get_ifname");
	uint64_t (*flagfn)(void *) = (uint64_t (*)(void *))dlsym(RTLD_DEFAULT, "nwi_ifstate_get_flags");
	bool has4 = false, has6 = false;
	unsigned fl4 = 0, fl6 = 0;
	void *st;

	if (copyfn == NULL || firstfn == NULL || nextfn == NULL || namefn == NULL || flagfn == NULL) {
		say("diag: nwi api unavailable");
		return;
	}
	if ((st = copyfn()) == NULL) {
		say("diag: nwi state none");
		return;
	}
	for (int i = 0; i < 2; i++) {
		int af = i == 0 ? AF_INET : AF_INET6;

		for (void *s = firstfn(st, af); s != NULL; s = nextfn(s, af)) {
			const char *n = namefn(s);

			if (n != NULL && strcmp(n, "pdp_ip0") == 0) {
				uint64_t f = flagfn(s);

				if (af == AF_INET) {
					has4 = true;
					fl4 = (unsigned)f;
				} else {
					has6 = true;
					fl6 = (unsigned)f;
				}
			}
		}
	}
	say("diag: nwi pdp_ip0 v4=%s flags=0x%x CLAT46=%d; v6=%s flags=0x%x",
	    has4 ? "yes" : "no", fl4, (fl4 & 0x40) ? 1 : 0, has6 ? "yes" : "no", fl6);
	if (relfn != NULL) {
		relfn(st);
	}
}

static void
diag_store_v4(SCDynamicStoreRef store)
{
	CFStringRef k = key("IPv4");
	CFPropertyListRef v = k != NULL ? SCDynamicStoreCopyValue(store, k) : NULL;
	char buf[700] = "(none)";

	if (v != NULL) {
		CFStringRef d = CFCopyDescription(v);

		if (d != NULL) {
			CFStringGetCString(d, buf, sizeof(buf), kCFStringEncodingUTF8);
			CFRelease(d);
		}
		CFRelease(v);
	}
	say("diag: store IPv4 = %s", buf);
	if (k != NULL) {
		CFRelease(k);
	}
}

static Boolean
publish(SCDynamicStoreRef store, const char *ip, const char *dns1, const char *dns2,
    const char *ip6, const char *dns61, const char *dns62)
{
	CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef svc = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableArrayRef servers = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	const char *seen[4];
	unsigned nseen = 0;
	CFStringRef a = is_addr(ip) ? str(ip) : NULL;
	CFStringRef a6 = is_addr6(ip6) ? str(ip6) : NULL;
	CFStringRef k1 = key(NULL), k2 = key("IPv4"), k6 = key("IPv6"), k3 = key("DNS");
	CFStringRef ifname = getenv("SCION_CELLD_IF") != NULL ? str(getenv("SCION_CELLD_IF")) : str("pdp_ip0");
	Boolean ok;

	if (a == NULL && a6 == NULL) {
		CFRelease(all); CFRelease(svc); CFRelease(servers); CFRelease(k1); CFRelease(k2); CFRelease(k6);
		CFRelease(k3); CFRelease(ifname);
		return false;
	}
	CFDictionarySetValue(svc, CFSTR("PrimaryRank"), CFSTR("Last"));
	CFDictionarySetValue(svc, CFSTR("UserDefinedName"), CFSTR("Cellular (scion-celld)"));
	CFDictionarySetValue(all, k1, svc);
	if (a != NULL) {
		CFMutableDictionaryRef v4 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		CFArrayRef addrs = CFArrayCreate(NULL, (const void **)&a, 1, &kCFTypeArrayCallBacks);

		CFDictionarySetValue(v4, CFSTR("Addresses"), addrs);
		CFDictionarySetValue(v4, CFSTR("DestAddresses"), addrs);
		CFDictionarySetValue(v4, CFSTR("InterfaceName"), ifname);
		CFDictionarySetValue(v4, CFSTR("Router"), a);
		if (strcmp(ip, "192.0.0.2") == 0) {
			/*
			 * The S5000AP's context is IPv6-only: 192.0.0.2 is the IPv4 address CLAT46 synthesizes.
			 * configd's IPMonitor reads kSCPropNetIPv4CLAT46 ("CLAT46", SCSchemaDefinitionsPrivate.h)
			 * in service_has_clat46_address() and sets NWI_IFSTATE_FLAGS_HAS_CLAT46 on pdp_ip0's IPv4
			 * ifstate; Network.framework consults that before it will send IPv4 (Safari/WebKit).
			 * A real IPv4 address (the S9) is published without the flag.
			 */
			CFDictionarySetValue(v4, CFSTR("CLAT46"), kCFBooleanTrue);
		}
		CFDictionarySetValue(all, k2, v4);
		CFRelease(addrs);
		CFRelease(v4);
	}
	if (a6 != NULL) {
		CFMutableDictionaryRef v6 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);
		CFArrayRef addrs = CFArrayCreate(NULL, (const void **)&a6, 1, &kCFTypeArrayCallBacks);
		int bits = 64, flags = 0;
		CFNumberRef nbits = CFNumberCreate(NULL, kCFNumberIntType, &bits);
		CFNumberRef nflags = CFNumberCreate(NULL, kCFNumberIntType, &flags);
		CFArrayRef lens = CFArrayCreate(NULL, (const void **)&nbits, 1, &kCFTypeArrayCallBacks);
		CFArrayRef fl = CFArrayCreate(NULL, (const void **)&nflags, 1, &kCFTypeArrayCallBacks);

		CFDictionarySetValue(v6, CFSTR("Addresses"), addrs);
		CFDictionarySetValue(v6, CFSTR("DestAddresses"), addrs);
		CFDictionarySetValue(v6, CFSTR("PrefixLength"), lens);
		CFDictionarySetValue(v6, CFSTR("Flags"), fl);
		CFDictionarySetValue(v6, CFSTR("InterfaceName"), ifname);
		/* IPMonitor's default router for pdp_ip0: the context's own address as gateway makes the kernel's gateway
		 * route lookup find the default route itself (routing loop -> EHOSTUNREACH); fe80::1 resolves through the
		 * interface's link-local /64 and pdp_proto_pre_output needs no neighbour for it. */
		CFDictionarySetValue(v6, CFSTR("Router"), CFSTR(PDP_ROUTER6));
		CFDictionarySetValue(all, k6, v6);
		CFRelease(addrs); CFRelease(v6); CFRelease(nbits); CFRelease(nflags); CFRelease(lens); CFRelease(fl);
	}
	if (is_addr(dns1)) {
		add_dns(servers, dns1, seen, &nseen);
	}
	if (is_addr(dns2)) {
		add_dns(servers, dns2, seen, &nseen);
	}
	if (is_dns6(dns61)) {
		add_dns(servers, dns61, seen, &nseen);
	}
	if (is_dns6(dns62)) {
		add_dns(servers, dns62, seen, &nseen);
	}
	if (CFArrayGetCount(servers) != 0) {
		CFMutableDictionaryRef dns = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		CFDictionarySetValue(dns, CFSTR("ServerAddresses"), servers);
		CFDictionarySetValue(all, k3, dns);
		CFRelease(dns);
	}
	ok = SCDynamicStoreSetMultiple(store, all, NULL, NULL);
	if (!ok) {
		say("configd refused the service: %s", SCErrorString(SCError()));
	}
	CFRelease(all); CFRelease(svc); CFRelease(servers); CFRelease(k1); CFRelease(k2); CFRelease(k6); CFRelease(k3);
	CFRelease(ifname);
	if (a != NULL) {
		CFRelease(a);
	}
	if (a6 != NULL) {
		CFRelease(a6);
	}
	return ok;
}

static void
withdraw(SCDynamicStoreRef store)
{
	CFStringRef keys[4] = { key(NULL), key("IPv4"), key("IPv6"), key("DNS") };
	CFArrayRef gone = CFArrayCreate(NULL, (const void **)keys, 4, &kCFTypeArrayCallBacks);

	if (!SCDynamicStoreSetMultiple(store, NULL, gone, NULL)) {
		say("configd refused the removal: %s", SCErrorString(SCError()));
	}
	CFRelease(gone);
	for (int i = 0; i < 4; i++) {
		CFRelease(keys[i]);
	}
}

/* gl899 diagnostic (removed once the network service is proven): what IPMonitor elected, what the resolver has,
 * whether the context's DNS6 answers unbound (the system route) and bound to pdp_ip0. No addresses are printed. */
static long long
mono_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return (long long)time(NULL) * 1000;
	}
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
diag_global(SCDynamicStoreRef store, const char *k, bool *present, bool *ours, char *ifname, size_t n)
{
	CFStringRef key = str(k);
	CFPropertyListRef v = key != NULL ? SCDynamicStoreCopyValue(store, key) : NULL;
	bool svc_ours = false;

	*present = false;
	ifname[0] = 0;
	if (v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
		CFTypeRef val;

		*present = true;
		val = CFDictionaryGetValue(v, CFSTR("PrimaryInterface"));
		if (val != NULL && CFGetTypeID(val) == CFStringGetTypeID()) {
			CFStringGetCString(val, ifname, n, kCFStringEncodingUTF8);
		}
		val = CFDictionaryGetValue(v, CFSTR("PrimaryService"));
		if (val != NULL && CFGetTypeID(val) == CFStringGetTypeID()) {
			char svc[64] = "";

			if (CFStringGetCString(val, svc, sizeof(svc), kCFStringEncodingUTF8)) {
				svc_ours = strcmp(svc, SERVICE_ID) == 0;
			}
		}
	}
	*ours = svc_ours;
	if (v != NULL) {
		CFRelease(v);
	}
	if (key != NULL) {
		CFRelease(key);
	}
}

static void
diag_dns_count(SCDynamicStoreRef store, int *total, int *v6)
{
	CFStringRef key = str("State:/Network/Global/DNS");
	CFPropertyListRef dns = key != NULL ? SCDynamicStoreCopyValue(store, key) : NULL;

	*total = 0;
	*v6 = 0;
	if (dns != NULL && CFGetTypeID(dns) == CFDictionaryGetTypeID()) {
		CFTypeRef val = CFDictionaryGetValue(dns, CFSTR("ServerAddresses"));

		if (val != NULL && CFGetTypeID(val) == CFArrayGetTypeID()) {
			CFIndex n = CFArrayGetCount((CFArrayRef)val);

			for (CFIndex i = 0; i < n; i++) {
				CFTypeRef s = CFArrayGetValueAtIndex((CFArrayRef)val, i);
				char buf[64] = "";

				if (s != NULL && CFGetTypeID(s) == CFStringGetTypeID() &&
				    CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8)) {
					(*total)++;
					if (strchr(buf, ':') != NULL) {
						(*v6)++;
					}
				}
			}
		}
	}
	if (dns != NULL) {
		CFRelease(dns);
	}
	if (key != NULL) {
		CFRelease(key);
	}
}

static int
diag_pdp_global_v6(void)
{
	struct ifaddrs *list = NULL, *ifa;
	int n = 0;

	if (getifaddrs(&list) != 0) {
		return -1;
	}
	for (ifa = list; ifa != NULL; ifa = ifa->ifa_next) {
		if (ifa->ifa_addr != NULL && ifa->ifa_addr->sa_family == AF_INET6 &&
		    strcmp(ifa->ifa_name, "pdp_ip0") == 0) {
			const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)(const void *)ifa->ifa_addr;

			if (!IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr)) {
				n++;
			}
		}
	}
	freeifaddrs(list);
	return n;
}

static int
dns_question(unsigned char *b, size_t cap, size_t *len)
{
	static const char name[] = "www.qq.com";
	size_t p = 12, i = 0, n = sizeof(name) - 1;

	if (cap < 80) {
		return -1;
	}
	bzero(b, 12);
	b[0] = 0x6a;
	b[1] = 0x89;
	b[2] = 0x01;
	b[3] = 0x00;
	b[5] = 1;
	while (i < n) {
		size_t j = i;

		while (j < n && name[j] != '.') {
			j++;
		}
		if (j == i || j - i > 63 || p + 1 + (j - i) + 5 > cap) {
			return -1;
		}
		b[p++] = (unsigned char)(j - i);
		memcpy(b + p, name + i, j - i);
		p += j - i;
		i = j < n ? j + 1 : j;
	}
	b[p++] = 0;
	b[p++] = 0;
	b[p++] = 28;            /* AAAA */
	b[p++] = 0;
	b[p++] = 1;             /* IN */
	*len = p;
	return 0;
}

static int
dns_probe(const char *server, bool bind_pdp, int timeout_ms, int *rcode, int *answers)
{
	struct sockaddr_in6 to;
	struct timeval tv;
	unsigned char q[512], r[512];
	unsigned int ifindex;
	size_t qlen = 0;
	ssize_t n;
	int fd, e;

	bzero(&to, sizeof(to));
	to.sin6_len = sizeof(to);
	to.sin6_family = AF_INET6;
	to.sin6_port = htons(53);
	if (inet_pton(AF_INET6, server, &to.sin6_addr) != 1 || dns_question(q, sizeof(q), &qlen) != 0) {
		return -EINVAL;
	}
	if ((fd = socket(AF_INET6, SOCK_DGRAM, 0)) < 0) {
		return -errno;
	}
	if (bind_pdp) {
		ifindex = if_nametoindex("pdp_ip0");
		if (ifindex == 0 || setsockopt(fd, IPPROTO_IPV6, IPV6_BOUND_IF, &ifindex, sizeof(ifindex)) != 0) {
			e = errno;
			close(fd);
			return -(e != 0 ? e : ENXIO);
		}
	}
	tv.tv_sec = timeout_ms / 1000;
	tv.tv_usec = (timeout_ms % 1000) * 1000;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	if (sendto(fd, q, qlen, 0, (struct sockaddr *)(void *)&to, sizeof(to)) < 0) {
		e = errno;
		close(fd);
		return -e;
	}
	n = recv(fd, r, sizeof(r), 0);
	if (n < 0) {
		e = errno;
		close(fd);
		return -e;
	}
	close(fd);
	if (n < 12) {
		return -EPROTO;
	}
	*rcode = r[3] & 0x0f;
	*answers = (r[6] << 8) | r[7];
	return 0;
}

static void
probe_text(int r, int rcode, int answers, char *out, size_t n)
{
	if (r == 0) {
		snprintf(out, n, "ok(rcode %d, answers %d)", rcode, answers);
	} else if (r == -EAGAIN) {
		snprintf(out, n, "timeout");
	} else {
		snprintf(out, n, "err %d", -r);
	}
}

static void
diag_dns_probe(const char *addr6)
{
	char v6[64] = "", e1[64] = "", e2[64] = "", a[64], b[64];
	const char *server = NULL;
	int r1, r2, rc1 = -1, an1 = -1, rc2 = -1, an2 = -1;

	(void)sscanf(addr6, "%63s %63s %63s", v6, e1, e2);
	if (is_addr6(e1)) {
		server = e1;
	} else if (is_addr6(e2)) {
		server = e2;
	}
	if (server == NULL) {
		say("diag: cp DNS6 none");
		return;
	}
	r1 = dns_probe(server, false, 1500, &rc1, &an1);
	r2 = dns_probe(server, true, 1500, &rc2, &an2);
	probe_text(r1, rc1, an1, a, sizeof(a));
	probe_text(r2, rc2, an2, b, sizeof(b));
	say("diag: cp DNS6 www.qq.com: unbound=%s bound(pdp_ip0)=%s", a, b);
}

static void
show(SCDynamicStoreRef store, const char *k)
{
	CFStringRef s = str(k);
	CFPropertyListRef v = SCDynamicStoreCopyValue(store, s);
	char buf[2048] = "(none)";

	if (v != NULL) {
		CFStringRef d = CFCopyDescription(v);

		CFStringGetCString(d, buf, sizeof(buf), kCFStringEncodingUTF8);
		CFRelease(d);
		CFRelease(v);
	}
	printf("%s = %s\n", k, buf);
	CFRelease(s);
}

int
main(int argc, char **argv)
{
	SCDynamicStoreRef store;
	char info[256], addr[96], addr6[160], last[320] = "";
	bool up = false, v4_dumped = false, nwi_dumped = false;
	long gen = -1;
	long long next_diag = 0, next_probe = 0, data_up_at = 0;
	char last_diag[240] = "";
	int dns64_rc;

	store = SCDynamicStoreCreate(NULL, CFSTR("scion-celld"), NULL, NULL);
	if (argc > 1 && strcmp(argv[1], "-d") == 0) {
		read_line("kern.hakios.cp.info", info, sizeof(info));
		printf("kern.hakios.cp.info = %s\n", info[0] ? info : "(none)");
		read_line("kern.hakios.cp.addr", addr, sizeof(addr));
		printf("kern.hakios.cp.addr = %s\n", addr[0] ? "(set; not shown)" : "(empty)");
		read_line("kern.hakios.cp.addr6", addr6, sizeof(addr6));
		printf("kern.hakios.cp.addr6 = %s\n", addr6[0] ? "(set; not shown)" : "(empty)");
		if (store == NULL) {
			printf("configd: no session\n");
			return 1;
		}
		show(store, "State:/Network/Global/IPv4");
		show(store, "State:/Network/Global/DNS");
		show(store, "State:/Network/Service/" SERVICE_ID "/IPv4");
		show(store, "State:/Network/Service/" SERVICE_ID "/IPv6");
		return 0;
	}
	if (!read_line("kern.hakios.cp.info", info, sizeof(info)) || field(info, "stage", 0) == 0) {
		say("no modem in this boot (cp= absent): nothing to do");
		return 0;
	}
	if (store == NULL) {
		say("no configd session: %s", SCErrorString(SCError()));
		return 1;
	}
	say("started: %s", info);
	dns64_rc = dns64_start();
	if (dns64_rc == 0) {
		say("dns64: proxy listening on [::1]:53");
	} else {
		say("dns64: not started: %d", -dns64_rc);
	}
	withdraw(store);
	for (;;) {
		long state, data;

		if (!read_line("kern.hakios.cp.info", info, sizeof(info))) {
			info[0] = 0;
		}
		state = field(info, "state", 0);
		data = field(info, "data", 0);
		if (field(info, "gen", -1) != gen) {
			gen = field(info, "gen", -1);
			if (gen % 20 == 0 || data != up) {
				say("%s", info);
			}
		}
		read_line("kern.hakios.cp.addr", addr, sizeof(addr));
		read_line("kern.hakios.cp.addr6", addr6, sizeof(addr6));
		if (data == 1 && (addr[0] != 0 || addr6[0] != 0)) {
			char ip[32] = "", d1[32] = "", d2[32] = "", v6[64] = "", e1[64] = "", e2[64] = "", now[320];
			const char *pd1, *pd2, *pe1, *pe2;
			bool clat, via_proxy;

			if (addr[0] != 0) {
				sscanf(addr, "%31s %31s %31s", ip, d1, d2);
			}
			if (addr6[0] != 0) {
				sscanf(addr6, "%63s %63s %63s", v6, e1, e2);
			}
			clat = is_addr(ip) && strcmp(ip, "192.0.0.2") == 0;
			via_proxy = clat && dns64_bound() && (is_addr6(e1) || is_addr6(e2));
			dns64_configure(via_proxy, e1, e2);
			pd1 = via_proxy ? "" : d1;
			pd2 = via_proxy ? "" : d2;
			pe1 = via_proxy ? "::1" : e1;
			pe2 = via_proxy ? "" : e2;
			snprintf(now, sizeof(now), "%s|%s", addr, addr6);
			if (!up || strcmp(now, last) != 0) {
				if (publish(store, ip, pd1, pd2, v6, pe1, pe2)) {
					up = true;
					strlcpy(last, now, sizeof(last));
					say("pdp_ip0 published to configd as service " SERVICE_ID " (%s%s; DNS: %s%s%s)",
					    is_addr(ip) ? (is_addr6(v6) ? "IPv4+IPv6" : "IPv4") : (is_addr6(v6) ? "IPv6" : ""),
					    clat ? " CLAT46" : "",
					    is_addr(pd1) || is_addr(pd2) ? "4" : "", is_dns6(pe1) || is_dns6(pe2) ? "6" : "",
					    is_addr(pd1) || is_addr(pd2) || is_dns6(pe1) || is_dns6(pe2) ? "" : "none");
					if (!v4_dumped) {
						diag_store_v4(store);
						v4_dumped = true;
					}
				}
			}
		} else if (up) {
			withdraw(store);
			dns64_configure(false, "", "");
			up = false;
			v4_dumped = false;
			nwi_dumped = false;
			data_up_at = 0;
			last[0] = 0;
			say("the data context is gone: service withdrawn (%s)", info);
		}
		if (data == 1 && (addr[0] != 0 || addr6[0] != 0)) {
			long long now = mono_ms();

			if (next_diag == 0) {
				next_diag = now;
				data_up_at = now;
			}
			if (now >= next_diag) {
				bool g6p, g6ours, g4p, g4ours;
				char g6if[32] = "", g4if[32] = "", line[240];
				int dns_total = 0, dns_v6 = 0, pdp6 = diag_pdp_global_v6();

				diag_global(store, "State:/Network/Global/IPv6", &g6p, &g6ours, g6if, sizeof(g6if));
				diag_global(store, "State:/Network/Global/IPv4", &g4p, &g4ours, g4if, sizeof(g4if));
				diag_dns_count(store, &dns_total, &dns_v6);
				snprintf(line, sizeof(line),
				    "global6=%s%s if=%s; global4-if=%s; DNS servers=%d (IPv6 %d); pdp_ip0 global IPv6=%d",
				    g6p ? "yes" : "no", g6p ? (g6ours ? " (this service)" : " (other service)") : "",
				    g6p && g6if[0] != 0 ? g6if : "-", g4p && g4if[0] != 0 ? g4if : "-", dns_total, dns_v6,
				    pdp6);
				if (strcmp(line, last_diag) != 0 || next_probe == 0 || now >= next_probe) {
					say("diag: %s", line);
					strlcpy(last_diag, line, sizeof(last_diag));
					diag_dns_probe(addr6);
					next_probe = now + 30000;
				}
				if (!nwi_dumped && data_up_at != 0 && now - data_up_at >= 4000) {
					diag_nwi();
					nwi_dumped = true;
				}
				next_diag = now + 5000;
			}
		} else {
			next_diag = 0;
			next_probe = 0;
			data_up_at = 0;
			last_diag[0] = 0;
			dns64_configure(false, "", "");
		}
		if (state >= 100) {
			say("the modem's run is over (%s): exiting", info);
			if (up) {
				withdraw(store);
			}
			return 0;
		}
		sleep(up ? 5 : 2);
	}
}
