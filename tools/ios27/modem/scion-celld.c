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
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdbool.h>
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
	if (is_addr6(dns61)) {
		add_dns(servers, dns61, seen, &nseen);
	}
	if (is_addr6(dns62)) {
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
	bool up = false;
	long gen = -1;
	long long next_diag = 0, next_probe = 0;
	char last_diag[240] = "";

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

			if (addr[0] != 0) {
				sscanf(addr, "%31s %31s %31s", ip, d1, d2);
			}
			if (addr6[0] != 0) {
				sscanf(addr6, "%63s %63s %63s", v6, e1, e2);
			}
			snprintf(now, sizeof(now), "%s|%s", addr, addr6);
			if (!up || strcmp(now, last) != 0) {
				if (publish(store, ip, d1, d2, v6, e1, e2)) {
					up = true;
					strlcpy(last, now, sizeof(last));
					say("pdp_ip0 published to configd as service " SERVICE_ID " (%s%s; DNS: %s%s%s)",
					    is_addr(ip) ? (is_addr6(v6) ? "IPv4+IPv6" : "IPv4") : (is_addr6(v6) ? "IPv6" : ""),
					    strcmp(ip, "192.0.0.2") == 0 ? " CLAT46" : "",
					    is_addr(d1) || is_addr(d2) ? "4" : "", is_addr6(e1) || is_addr6(e2) ? "6" : "",
					    is_addr(d1) || is_addr(d2) || is_addr6(e1) || is_addr6(e2) ? "" : "none");
				}
			}
		} else if (up) {
			withdraw(store);
			up = false;
			last[0] = 0;
			say("the data context is gone: service withdrawn (%s)", info);
		}
		if (data == 1 && (addr[0] != 0 || addr6[0] != 0)) {
			long long now = mono_ms();

			if (next_diag == 0) {
				next_diag = now;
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
				next_diag = now + 5000;
			}
		} else {
			next_diag = 0;
			next_probe = 0;
			last_diag[0] = 0;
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
