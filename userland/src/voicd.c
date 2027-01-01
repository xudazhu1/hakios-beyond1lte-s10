/*
 * voicd: VoLTE AMR-NB voice media daemon (gl950; gl953 AudioQueue + DTMF).
 *
 * Reads the kernel's outgoing call state from kern.hakios.cp.ims.call, receives RTP
 * AMR-NB (payload type 98, RFC 4867 octet-aligned) on UDP port 50000 from the
 * IMS bearer, decodes to 48 kHz PCM and plays it through CoreAudio's AudioQueue
 * (so mediaserverd mixes it with the rest of Darwin's sound and only the audio
 * HAL writes /dev/hakios-audio); captures 48 kHz mono from /dev/hakios-mic,
 * decimates to 8 kHz, encodes AMR-NB 12.2 kbps and sends RTP to the SDP-negotiated
 * remote media address. One call at a time. During an active call, digits from
 * the phone page (kern.hakios.cp.ims.call "dtmf <digit>") are sent as RFC 4733
 * telephone-event RTP (payload type 101, 200 ms each).
 */
#include <AudioToolbox/AudioToolbox.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <opencore-amrnb/interf_enc.h>
#include <opencore-amrnb/interf_dec.h>

#define RTP_PORT 50000
#define AMR_NB_PT 98
#define DTMF_PT 101
#define AMR_MODE 7                  /* 12.2 kbps */
#define AMR_FRAME_SAMPLES 160       /* 20 ms at 8 kHz */
#define RATE_IN_SAMPLES 960         /* 20 ms at 48 kHz */
#define PLAY_QUEUE_SAMPLES 8000     /* 1 s of 8 kHz PCM */
#define PLAY_PREFILL_SAMPLES (4 * AMR_FRAME_SAMPLES) /* 80 ms before playout starts */
#define MIC_RING_SAMPLES 24000      /* 0.5 s at 48 kHz */
#define MIC_PREFILL_SAMPLES 3840    /* 80 ms before the uplink starts */
#define AQ_BUFFER_FRAMES 960        /* 20 ms at 48 kHz */
#define AQ_BUFFERS 10               /* 200 ms capacity: survives mediaserverd 4096-frame (85 ms) blanked I/O period */
#define AQ_BUFFER_BYTES (AQ_BUFFER_FRAMES * 4)
#define DTMF_PACKETS 10             /* 200 ms per digit */
#define UP_PHASES 6
#define UP_TAPS 12                  /* 8 kHz -> 48 kHz polyphase FIR taps per phase */

static const uint8_t nb_speech_octets[9] = { 12, 13, 15, 17, 19, 20, 26, 31, 5 };

static void
diag(const char *fmt, ...)
{
	char msg[860], line[920];
	va_list ap;
	int n, fd;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	n = snprintf(line, sizeof(line), "[gl960-diag] voice: %s\n", msg);
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		if (n > 0) {
			(void)write(fd, line, (size_t)n);
		}
		close(fd);
	}
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

struct call_status {
	char state[24], remote[80], lip[80], reason[48], number[48];
	unsigned rport, last, dtmf_seq, dtmf_digit, muted, pt;
	long long elapsed;
};

static bool
read_status(struct call_status *st)
{
	char buf[768];
	size_t len = sizeof(buf);
	char *p;

	if (sysctlbyname("kern.hakios.cp.ims.call", buf, &len, NULL, 0) != 0) {
		return false;
	}
	if (len == 0 || len >= sizeof(buf)) {
		return false;
	}
	buf[len] = 0;
	memset(st, 0, sizeof(*st));
	p = buf;
	while (*p != 0) {
		char *eq, *val, *sp, *save = NULL;

		while (*p == ' ') {
			p++;
		}
		if (*p == 0) {
			break;
		}
		eq = strchr(p, '=');
		if (eq == NULL) {
			break;
		}
		*eq = 0;
		val = eq + 1;
		sp = strchr(val, ' ');
		if (sp != NULL) {
			*sp = 0;
			save = sp + 1;
		}
		if (strcmp(p, "state") == 0) {
			snprintf(st->state, sizeof(st->state), "%s", val);
		} else if (strcmp(p, "remote") == 0) {
			snprintf(st->remote, sizeof(st->remote), "%s", val);
		} else if (strcmp(p, "lip") == 0) {
			snprintf(st->lip, sizeof(st->lip), "%s", val);
		} else if (strcmp(p, "reason") == 0) {
			snprintf(st->reason, sizeof(st->reason), "%s", val);
		} else if (strcmp(p, "number") == 0) {
			snprintf(st->number, sizeof(st->number), "%s", val);
		} else if (strcmp(p, "rport") == 0) {
			st->rport = (unsigned)strtoul(val, NULL, 10);
		} else if (strcmp(p, "last") == 0) {
			st->last = (unsigned)strtoul(val, NULL, 10);
		} else if (strcmp(p, "dtmf_seq") == 0) {
			st->dtmf_seq = (unsigned)strtoul(val, NULL, 10);
		} else if (strcmp(p, "dtmf_digit") == 0) {
			st->dtmf_digit = (unsigned)strtoul(val, NULL, 10);
		} else if (strcmp(p, "muted") == 0) {
			st->muted = (unsigned)strtoul(val, NULL, 10);
		} else if (strcmp(p, "pt") == 0) {
			st->pt = (unsigned)strtoul(val, NULL, 10);
		} else if (strcmp(p, "elapsed_ms") == 0) {
			st->elapsed = strtoll(val, NULL, 10);
		}
		if (save == NULL) {
			break;
		}
		p = save;
	}
	return st->state[0] != 0;
}

static int
state_is(const struct call_status *st, const char *s)
{
	return strcmp(st->state, s) == 0;
}

static int
state_in_call(const struct call_status *st)
{
	return strcmp(st->state, "early") == 0 || strcmp(st->state, "active") == 0 ||
	    strcmp(st->state, "ending") == 0;
}

/* ---- microphone ----------------------------------------------------------------------------------------- */
static int mic_fd = -1;

static void
open_mic(void)
{
	if (mic_fd < 0) {
		mic_fd = open("/dev/hakios-mic", O_RDONLY | O_NONBLOCK);
	}
}

static void
close_mic(void)
{
	if (mic_fd >= 0) {
		close(mic_fd);
		mic_fd = -1;
	}
}

/* ---- media state ---------------------------------------------------------------------------------------- */
static int rtp_fd = -1;
static int rtp_errno;
static char rtp_lip[80];
static struct sockaddr_in6 remote_sa;
static int remote_valid;
static uint8_t active_amr_pt = AMR_NB_PT;
static void *amr_enc, *amr_dec;

static pthread_mutex_t pq_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t playq[PLAY_QUEUE_SAMPLES];
static int pq_head, pq_count;
static int playout_started;
static uint64_t playout_frames, play_underruns;
static float up_coef[UP_PHASES][UP_TAPS];
static int16_t up_hist[UP_TAPS];

static int16_t mic_ring[MIC_RING_SAMPLES];
static int mr_head, mr_count;

static uint16_t rtp_seq;
static uint32_t rtp_ts, rtp_ssrc;
static int rtp_first = 1;
static uint64_t tx_frames, tx_errors, rx_packets, rx_frames, rx_bad, rx_missing, rx_clipped;
static int tx_last_errno;
static unsigned tx_peak, tx_raw_peak, rx_peak;
static uint16_t rx_last_seq;
static int rx_have_seq;
static int tx_amr_logged, rx_src_logged;
static int muted_now;
static int session_active;
static uint8_t dtmf_event;
static int dtmf_left;

static AudioQueueRef aq;
static AudioQueueBufferRef aq_buffers[AQ_BUFFERS];
static pthread_mutex_t aq_lock = PTHREAD_MUTEX_INITIALIZER;
static int aq_alive;

static void
resampler_init(void)
{
	const int n = UP_PHASES * UP_TAPS;
	const double center = (n - 1) / 2.0;
	const double pi = 3.14159265358979323846;
	double h[UP_PHASES * UP_TAPS];

	for (int k = 0; k < n; k++) {
		double x = (double)k - center;
		double arg = 0.90 * x / UP_PHASES;
		double sv = sin(pi * arg) / (pi * arg);
		double win = 0.54 - 0.46 * cos(2.0 * pi * k / (n - 1));

		h[k] = 0.90 * sv * win;
	}
	for (int p = 0; p < UP_PHASES; p++) {
		double sum = 0;

		for (int j = 0; j < UP_TAPS; j++) {
			sum += h[p + j * UP_PHASES];
		}
		for (int j = 0; j < UP_TAPS; j++) {
			up_coef[p][j] = (float)(sum != 0 ? h[p + j * UP_PHASES] / sum : 0);
		}
	}
}

static int
rtp_open_bound(const char *lip)
{
	int fd = socket(AF_INET6, SOCK_DGRAM, 0);
	int one = 1;
	struct sockaddr_in6 a;

	rtp_errno = 0;
	if (fd < 0) {
		rtp_errno = errno;
		return -1;
	}
	(void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
	memset(&a, 0, sizeof(a));
	a.sin6_len = sizeof(a);
	a.sin6_family = AF_INET6;
	a.sin6_addr = in6addr_any;
	a.sin6_port = htons(RTP_PORT);
	if (lip != NULL && lip[0] != 0 && inet_pton(AF_INET6, lip, &a.sin6_addr) != 1) {
		a.sin6_addr = in6addr_any;
	}
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
		rtp_errno = errno;
		close(fd);
		return -1;
	}
	(void)fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
	return fd;
}

/* Bind the RTP socket to the IMS bearer's own IPv6 address and port 50000. */
static void
rtp_set_local(const char *lip)
{
	char want[80];

	if (lip == NULL || lip[0] == 0) {
		return;
	}
	snprintf(want, sizeof(want), "%s", lip);
	if (strcmp(want, rtp_lip) == 0 && rtp_fd >= 0) {
		return;
	}
	if (rtp_fd >= 0) {
		close(rtp_fd);
		rtp_fd = -1;
	}
	snprintf(rtp_lip, sizeof(rtp_lip), "%s", want);
	rtp_fd = rtp_open_bound(want);
	if (rtp_fd < 0) {
		int err = rtp_errno;

		diag("rtp bind local failed errno=%d", err);
		rtp_fd = rtp_open_bound("");
	} else {
		diag("rtp bind local ok");
	}
}

static void
rtp_send(const uint8_t *pkt, size_t len)
{
	ssize_t r;

	if (!remote_valid || rtp_fd < 0) {
		return;
	}
	r = sendto(rtp_fd, pkt, len, 0, (struct sockaddr *)&remote_sa, sizeof(remote_sa));
	if (r < 0) {
		tx_errors++;
		tx_last_errno = errno;
	} else {
		tx_frames++;
	}
}

static void
reset_media(void)
{
	pthread_mutex_lock(&pq_lock);
	pq_head = pq_count = 0;
	playout_started = 0;
	playout_frames = play_underruns = 0;
	for (int i = 0; i < UP_TAPS; i++) {
		up_hist[i] = 0;
	}
	pthread_mutex_unlock(&pq_lock);
	mr_head = mr_count = 0;
	rtp_first = 1;
	tx_frames = tx_errors = rx_packets = rx_frames = rx_bad = rx_missing = rx_clipped = 0;
	tx_last_errno = 0;
	tx_peak = tx_raw_peak = rx_peak = 0;
	rx_last_seq = 0;
	rx_have_seq = 0;
	tx_amr_logged = 0;
	rx_src_logged = 0;
	rtp_ssrc = (uint32_t)(now_ms() * 2654435761u) ^ 0x4e474c39u;
	rtp_ts = (uint32_t)(now_ms() * 8u);
	rtp_seq = (uint16_t)(now_ms() & 0x7fff);
	dtmf_left = 0;
	dtmf_event = 0;
}

static void
set_remote(const struct call_status *st)
{
	remote_valid = 0;
	if (st->remote[0] == 0 || st->rport == 0 || st->rport > 65535) {
		return;
	}
	memset(&remote_sa, 0, sizeof(remote_sa));
	remote_sa.sin6_len = sizeof(remote_sa);
	remote_sa.sin6_family = AF_INET6;
	remote_sa.sin6_port = htons((uint16_t)st->rport);
	if (st->pt >= 96 && st->pt <= 127) {
		active_amr_pt = (uint8_t)st->pt;
	} else {
		active_amr_pt = AMR_NB_PT;
	}
	if (inet_pton(AF_INET6, st->remote, &remote_sa.sin6_addr) == 1) {
		remote_valid = 1;
	}
}

static void
push_playq(const int16_t *pcm, int n)
{
	pthread_mutex_lock(&pq_lock);
	for (int i = 0; i < n; i++) {
		if (pq_count >= PLAY_QUEUE_SAMPLES) {
			pq_head = (pq_head + 1) % PLAY_QUEUE_SAMPLES;
			pq_count--;
		}
		playq[(pq_head + pq_count) % PLAY_QUEUE_SAMPLES] = pcm[i];
		pq_count++;
	}
	pthread_mutex_unlock(&pq_lock);
}

static void
mic_push(const int16_t *pcm, int n)
{
	for (int i = 0; i < n; i++) {
		if (mr_count >= MIC_RING_SAMPLES) {
			mr_head = (mr_head + 1) % MIC_RING_SAMPLES;
			mr_count--;
		}
		mic_ring[(mr_head + mr_count) % MIC_RING_SAMPLES] = pcm[i];
		mr_count++;
	}
}

static void
mic_drain(void)
{
	int16_t tmp[2048];

	if (mic_fd < 0) {
		return;
	}
	for (;;) {
		ssize_t r = read(mic_fd, tmp, sizeof(tmp));

		if (r <= 0) {
			break;
		}
		mic_push(tmp, (int)(r / 2));
		if (r < (ssize_t)sizeof(tmp)) {
			break;
		}
	}
}

/* ---- CoreAudio AudioQueue playout (mediaserverd mixes it with system audio) ------------------------------ */
static void
fill_aq_buffer(AudioQueueBufferRef buf)
{
	int16_t in160[AMR_FRAME_SAMPLES];
	int16_t *out = (int16_t *)buf->mAudioData;
	int started;

	pthread_mutex_lock(&pq_lock);
	started = playout_started;
	if (!started && pq_count >= PLAY_PREFILL_SAMPLES) {
		playout_started = 1;
		started = 1;
	}
	if (started) {
		for (int i = 0; i < AMR_FRAME_SAMPLES; i++) {
			if (pq_count > 0) {
				in160[i] = playq[pq_head];
				pq_head = (pq_head + 1) % PLAY_QUEUE_SAMPLES;
				pq_count--;
			} else {
				in160[i] = 0;
				play_underruns++;
			}
		}
		playout_frames++;
	} else {
		memset(in160, 0, sizeof(in160));
	}
	pthread_mutex_unlock(&pq_lock);
	for (int i = 0; i < AMR_FRAME_SAMPLES; i++) {
		int16_t x = in160[i];

		for (int j = UP_TAPS - 1; j > 0; j--) {
			up_hist[j] = up_hist[j - 1];
		}
		up_hist[0] = x;
		for (int p = 0; p < UP_PHASES; p++) {
			float acc = 0;
			int v;

			for (int j = 0; j < UP_TAPS; j++) {
				acc += up_coef[p][j] * (float)up_hist[j];
			}
			v = (int)(acc >= 0 ? acc + 0.5f : acc - 0.5f);
			if (v > 32767) {
				v = 32767;
			} else if (v < -32768) {
				v = -32768;
			}
			out[(i * UP_PHASES + p) * 2] = (int16_t)v;
			out[(i * UP_PHASES + p) * 2 + 1] = (int16_t)v;
		}
	}
	buf->mAudioDataByteSize = AQ_BUFFER_BYTES;
}

static void
aq_callback(void *user, AudioQueueRef q, AudioQueueBufferRef buf)
{
	OSStatus status;

	(void)user;
	pthread_mutex_lock(&aq_lock);
	if (aq_alive && q == aq) {
		fill_aq_buffer(buf);
		status = AudioQueueEnqueueBuffer(q, buf, 0, NULL);
		if (status != 0) {
			diag("aq enqueue failed status=%d", (int)status);
		}
	}
	pthread_mutex_unlock(&aq_lock);
}

static int
audio_start(void)
{
	AudioStreamBasicDescription fmt = {
		.mSampleRate = 48000, .mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4,
		.mChannelsPerFrame = 2, .mBitsPerChannel = 16,
	};
	OSStatus status;

	pthread_mutex_lock(&aq_lock);
	if (aq != NULL) {
		pthread_mutex_unlock(&aq_lock);
		return 0;
	}
	aq_alive = 0;
	status = AudioQueueNewOutput(&fmt, aq_callback, NULL, NULL, NULL, 0, &aq);
	if (status != 0) {
		aq = NULL;
		pthread_mutex_unlock(&aq_lock);
		diag("aq new failed status=%d", (int)status);
		return -1;
	}
	for (int i = 0; i < AQ_BUFFERS; i++) {
		status = AudioQueueAllocateBuffer(aq, AQ_BUFFER_BYTES, &aq_buffers[i]);
		if (status != 0) {
			AudioQueueDispose(aq, true);
			aq = NULL;
			pthread_mutex_unlock(&aq_lock);
			diag("aq alloc failed status=%d i=%d", (int)status, i);
			return -1;
		}
	}
	aq_alive = 1;
	for (int i = 0; i < AQ_BUFFERS; i++) {
		fill_aq_buffer(aq_buffers[i]);
		status = AudioQueueEnqueueBuffer(aq, aq_buffers[i], 0, NULL);
		if (status != 0) {
			diag("aq prefill failed status=%d i=%d", (int)status, i);
		}
	}
	status = AudioQueueStart(aq, NULL);
	if (status != 0) {
		aq_alive = 0;
		AudioQueueDispose(aq, true);
		aq = NULL;
		pthread_mutex_unlock(&aq_lock);
		diag("aq start failed status=%d", (int)status);
		return -1;
	}
	pthread_mutex_unlock(&aq_lock);
	return 0;
}

static void
audio_stop(void)
{
	AudioQueueRef q;

	pthread_mutex_lock(&aq_lock);
	q = aq;
	aq = NULL;
	aq_alive = 0;
	pthread_mutex_unlock(&aq_lock);
	if (q != NULL) {
		AudioQueueStop(q, true);
		AudioQueueDispose(q, true);
	}
}

/* ---- RTP receive ---------------------------------------------------------------------------------------- */
static void
rx_drain(void)
{
	uint8_t pkt[1500];

	if (rtp_fd < 0) {
		return;
	}
	for (;;) {
		struct sockaddr_in6 from6;
		socklen_t fromlen = sizeof(from6);
		ssize_t n;
		size_t off, plen;
		uint8_t *pay;
		uint8_t fts[8];
		size_t sp_lens[8];
		int nf = 0, i;
		size_t need = 0, idx;
		int bad = 0;

		memset(&from6, 0, sizeof(from6));
		n = recvfrom(rtp_fd, pkt, sizeof(pkt), 0, (struct sockaddr *)(void *)&from6, &fromlen);
		if (n <= 0) {
			break;
		}
		if (!session_active || !remote_valid || n < 14) {
			continue;
		}
		if ((pkt[0] >> 6) != 2 || (pkt[1] & 0x7f) != active_amr_pt) {
			continue;
		}
		rx_packets++;
		if (!rx_src_logged) {
			rx_src_logged = 1;
			if (fromlen >= sizeof(from6) && from6.sin6_family == AF_INET6) {
				int match = memcmp(&from6.sin6_addr, &remote_sa.sin6_addr, 16) == 0 &&
				    from6.sin6_port == remote_sa.sin6_port;

				if (match) {
					diag("rx0 source match sport=%u", (unsigned)ntohs(from6.sin6_port));
				} else {
					char sip[INET6_ADDRSTRLEN], dip[INET6_ADDRSTRLEN];

					inet_ntop(AF_INET6, &from6.sin6_addr, sip, sizeof(sip));
					inet_ntop(AF_INET6, &remote_sa.sin6_addr, dip, sizeof(dip));
					diag("rx0 source mismatch sport=%u rport=%u sip=%s dip=%s",
					    (unsigned)ntohs(from6.sin6_port), (unsigned)ntohs(remote_sa.sin6_port), sip, dip);
				}
			}
		}
		{
			uint16_t seq = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);

			if (rx_have_seq) {
				int16_t d = (int16_t)(seq - rx_last_seq);

				if (d > 1) {
					rx_missing += (uint16_t)(d - 1);
				}
				if (d > 0) {
					rx_last_seq = seq;
				}
			} else {
				rx_have_seq = 1;
				rx_last_seq = seq;
			}
		}
		off = 12u + 4u * (size_t)(pkt[0] & 0x0f);
		if (off + 2 > (size_t)n) {
			rx_bad++;
			continue;
		}
		if (pkt[0] & 0x10) {
			if (off + 4 > (size_t)n) {
				rx_bad++;
				continue;
			}
			off += 4u + 4u * ((size_t)pkt[off + 2] << 8 | pkt[off + 3]);
		}
		plen = (size_t)n - off;
		if (pkt[0] & 0x20) {
			size_t pad = pkt[n - 1];

			if (pad < plen) {
				plen -= pad;
			}
		}
		if (off + plen > (size_t)n || plen < 2) {
			rx_bad++;
			continue;
		}
		pay = pkt + off;
		idx = 1;        /* skip CMR octet */
		while (idx < plen && nf < 8) {
			uint8_t toc = pay[idx++];
			unsigned ft = (toc >> 3) & 0x0fu;

			fts[nf++] = (uint8_t)ft;
			if ((toc & 0x80) == 0) {
				break;
			}
		}
		for (i = 0; i < nf; i++) {
			if (fts[i] <= 8) {
				sp_lens[i] = nb_speech_octets[fts[i]];
				need += sp_lens[i];
			} else if (fts[i] == 14 || fts[i] == 15) {
				sp_lens[i] = 0;
			} else {
				bad = 1;
				break;
			}
		}
		if (bad || idx + need > plen) {
			rx_bad++;
			continue;
		}
		for (i = 0; i < nf; i++) {
			int16_t pcm[AMR_FRAME_SAMPLES];
			unsigned char lib[64];

			if (fts[i] <= 7) {
				lib[0] = (uint8_t)(fts[i] << 3);
				memcpy(lib + 1, pay + idx, sp_lens[i]);
				idx += sp_lens[i];
				Decoder_Interface_Decode(amr_dec, lib, pcm, 0);
			} else if (fts[i] == 8) {
				/* comfort noise (SID): keep time, play silence */
				idx += sp_lens[i];
				memset(pcm, 0, sizeof(pcm));
			} else {
				lib[0] = (uint8_t)(15u << 3);
				Decoder_Interface_Decode(amr_dec, lib, pcm, 1);
			}
			{
				int32_t pk = 0;

				for (int k = 0; k < AMR_FRAME_SAMPLES; k++) {
					int32_t v = pcm[k];
					int32_t a = v < 0 ? -v : v;

					if (a > pk) {
						pk = a;
					}
					if (a >= 32767) {
						rx_clipped++;
					}
				}
				if ((unsigned)pk > rx_peak) {
					rx_peak = (unsigned)pk;
				}
			}
			push_playq(pcm, AMR_FRAME_SAMPLES);
			rx_frames++;
		}
	}
}

/* ---- RTP transmit --------------------------------------------------------------------------------------- */
static void
send_dtmf_packet(void)
{
	uint8_t pkt[16];
	int idx = DTMF_PACKETS - dtmf_left;
	int first = (idx == 0);
	int last = (idx >= DTMF_PACKETS - 3);
	uint16_t dur = (uint16_t)((idx < 7 ? idx + 1 : 7) * AMR_FRAME_SAMPLES);

	pkt[0] = 0x80;
	pkt[1] = (uint8_t)((first ? 0x80 : 0) | DTMF_PT);
	pkt[2] = (uint8_t)(rtp_seq >> 8);
	pkt[3] = (uint8_t)rtp_seq;
	pkt[4] = (uint8_t)(rtp_ts >> 24);
	pkt[5] = (uint8_t)(rtp_ts >> 16);
	pkt[6] = (uint8_t)(rtp_ts >> 8);
	pkt[7] = (uint8_t)rtp_ts;
	pkt[8] = (uint8_t)(rtp_ssrc >> 24);
	pkt[9] = (uint8_t)(rtp_ssrc >> 16);
	pkt[10] = (uint8_t)(rtp_ssrc >> 8);
	pkt[11] = (uint8_t)rtp_ssrc;
	pkt[12] = dtmf_event;
	pkt[13] = (uint8_t)((last ? 0x80 : 0) | 10);
	pkt[14] = (uint8_t)(dur >> 8);
	pkt[15] = (uint8_t)dur;
	rtp_seq++;
	rtp_ts += AMR_FRAME_SAMPLES;
	rtp_first = 0;
	dtmf_left--;
	rtp_send(pkt, sizeof(pkt));
}

static void
tx_tick(void)
{
	int16_t pcm48[RATE_IN_SAMPLES];
	int16_t in160[AMR_FRAME_SAMPLES];
	unsigned char enc_out[64];
	uint8_t pkt[64];
	size_t plen;
	int el;

	for (int i = 0; i < RATE_IN_SAMPLES; i++) {
		if (mr_count > 0) {
			pcm48[i] = mic_ring[mr_head];
			mr_head = (mr_head + 1) % MIC_RING_SAMPLES;
			mr_count--;
		} else {
			pcm48[i] = 0;
		}
	}
	for (int i = 0; i < AMR_FRAME_SAMPLES; i++) {
		int32_t sum = 0;

		for (int j = 0; j < 6; j++) {
			sum += pcm48[i * 6 + j];
		}
		in160[i] = (int16_t)(sum / 6);
	}
	{
		int32_t pk = 0;

		for (int i = 0; i < AMR_FRAME_SAMPLES; i++) {
			int32_t v = in160[i];
			int32_t a = v < 0 ? -v : v;

			if (a > pk) {
				pk = a;
			}
		}
		if ((unsigned)pk > tx_raw_peak) {
			tx_raw_peak = (unsigned)pk;
		}
		if (muted_now) {
			memset(in160, 0, sizeof(in160));
			pk = 0;
		} else if (pk > 150) {
			int32_t gain = (8000 * 256) / pk;

			if (gain > 4 * 256) {
				gain = 4 * 256;
			}
			if (gain > 256) {
				for (int i = 0; i < AMR_FRAME_SAMPLES; i++) {
					int32_t v = ((int32_t)in160[i] * gain) / 256;

					if (v > 32767) {
						v = 32767;
					} else if (v < -32768) {
						v = -32768;
					}
					in160[i] = (int16_t)v;
				}
				pk = (int32_t)((pk * gain) / 256);
			}
		}
		if (pk > 32767) {
			pk = 32767;
		}
		if ((unsigned)pk > tx_peak) {
			tx_peak = (unsigned)pk;
		}
	}
	if (dtmf_left > 0) {
		send_dtmf_packet();
		return;
	}
	el = Encoder_Interface_Encode(amr_enc, MR122, in160, enc_out, 0);
	if (el < 2) {
		return;
	}
	plen = 0;
	pkt[12 + plen++] = 0xf0;                               /* CMR: no request */
	pkt[12 + plen++] = (uint8_t)((AMR_MODE << 3) | 4u);    /* ToC: F=0, FT=7, Q=1 */
	{
		size_t sp = (size_t)el - 1;

		if (sp > nb_speech_octets[AMR_MODE]) {
			sp = nb_speech_octets[AMR_MODE];
		}
		memcpy(pkt + 12 + plen, enc_out + 1, sp);
		plen += sp;
	}
	pkt[0] = 0x80;
	pkt[1] = (uint8_t)((rtp_first ? 0x80 : 0) | active_amr_pt);
	pkt[2] = (uint8_t)(rtp_seq >> 8);
	pkt[3] = (uint8_t)rtp_seq;
	pkt[4] = (uint8_t)(rtp_ts >> 24);
	pkt[5] = (uint8_t)(rtp_ts >> 16);
	pkt[6] = (uint8_t)(rtp_ts >> 8);
	pkt[7] = (uint8_t)rtp_ts;
	pkt[8] = (uint8_t)(rtp_ssrc >> 24);
	pkt[9] = (uint8_t)(rtp_ssrc >> 16);
	pkt[10] = (uint8_t)(rtp_ssrc >> 8);
	pkt[11] = (uint8_t)rtp_ssrc;
	rtp_seq++;
	rtp_ts += AMR_FRAME_SAMPLES;
	if (!tx_amr_logged && remote_valid && rtp_fd >= 0) {
		tx_amr_logged = 1;
		diag("tx0 len=%zu pt=%u cmr=%02x toc=%02x seq=%u ts=%u el=%d enc0=%02x", 12 + plen,
		    (unsigned)(pkt[1] & 0x7f), (unsigned)pkt[12], (unsigned)pkt[13], (unsigned)rtp_seq,
		    (unsigned)rtp_ts, el, (unsigned)enc_out[0]);
	}
	rtp_first = 0;
	rtp_send(pkt, 12 + plen);
}

/* the call's sound route in the kernel: 1 a call is running; speaker 0 the receiver, 1 the bottom speaker */
static void
voice_route_start(void)
{
	int value = 0;

	if (sysctlbyname("kern.hakios.voice_speaker", NULL, NULL, &value, sizeof(value)) != 0) {
		diag("voice route: speaker errno=%d", errno);
	}
	value = 1;
	if (sysctlbyname("kern.hakios.voice_call", NULL, NULL, &value, sizeof(value)) != 0) {
		diag("voice route: call errno=%d", errno);
	}
}

static void
voice_route_end(void)
{
	int value = 0;

	if (sysctlbyname("kern.hakios.voice_call", NULL, NULL, &value, sizeof(value)) != 0) {
		diag("voice route: call off errno=%d", errno);
	}
}

int
main(void)
{
	struct call_status st;
	char prev_state[24] = "idle";
	uint64_t next_poll = 0, next_tx = 0, next_diag = 0;
	unsigned last_dtmf_seq = 0;
	int mic_ready = 0;

	amr_enc = Encoder_Interface_init(0);
	amr_dec = Decoder_Interface_init();
	resampler_init();
	rtp_fd = -1;
	diag("started rtp_fd=%d enc=%d dec=%d", rtp_fd, amr_enc != NULL, amr_dec != NULL);
	if (amr_enc == NULL || amr_dec == NULL) {
		return 1;
	}
	memset(&st, 0, sizeof(st));

	for (;;) {
		uint64_t now = now_ms();

		if (now >= next_poll) {
			struct call_status ns;

			next_poll = now + 40;
			if (read_status(&ns)) {
				int in_call;

				st = ns;
				muted_now = st.muted != 0;
				if (st.lip[0] != 0) {
					rtp_set_local(st.lip);
				}
				in_call = state_in_call(&st);
				if (strcmp(prev_state, st.state) != 0) {
					diag("state %s -> %s last=%u remote=%d rport=%u reason=%s",
					    prev_state, st.state, st.last, st.remote[0] != 0, st.rport, st.reason);
					snprintf(prev_state, sizeof(prev_state), "%s", st.state);
					if (!in_call && session_active) {
						voice_route_end();
						session_active = 0;
						audio_stop();
						close_mic();
						remote_valid = 0;
						dtmf_left = 0;
					}
				}
				if (in_call && !session_active) {
					voice_route_start();
					if (rtp_fd < 0) {
						rtp_set_local(st.lip);
						if (rtp_fd < 0) {
							rtp_fd = rtp_open_bound("");
							diag("rtp bind any fd=%d errno=%d", rtp_fd >= 0, rtp_errno);
						}
					}
					reset_media();
					open_mic();
					session_active = 1;
					mic_ready = 0;
					last_dtmf_seq = 0;
					next_diag = 0;
					if (audio_start() == 0) {
						diag("audio queue started mic_open=%d", mic_fd >= 0);
					} else {
						diag("audio queue unavailable mic_open=%d", mic_fd >= 0);
					}
				}
				if (session_active && st.remote[0] != 0 && st.rport != 0) {
					int was = remote_valid;

					set_remote(&st);
					if (!was && remote_valid) {
						diag("remote media ready rport=%u", st.rport);
					}
				}
				if (session_active && state_is(&st, "active") && st.dtmf_seq != last_dtmf_seq) {
					last_dtmf_seq = st.dtmf_seq;
					if (st.dtmf_digit <= 11) {
						dtmf_event = (uint8_t)st.dtmf_digit;
						dtmf_left = DTMF_PACKETS;
						diag("dtmf queued");
					}
				}
			}
		}
		if (session_active) {
			rx_drain();
			if (state_is(&st, "active")) {
				mic_drain();
				if (!mic_ready && mr_count >= MIC_PREFILL_SAMPLES) {
					mic_ready = 1;
				}
				if (next_tx == 0) {
					next_tx = now;
				}
				if (now >= next_tx) {
					int guard = 0;

					while (now >= next_tx && guard < 2) {
						if (mic_ready && remote_valid) {
							tx_tick();
						}
						next_tx += 20;
						guard++;
					}
					if (now > next_tx + 200) {
						next_tx = now + 20;
					}
				}
			} else {
				next_tx = 0;
			}
			if (now >= next_diag) {
				uint64_t pf, underruns;
				int pq, started, aqok;

				next_diag = now + 5000;
				pthread_mutex_lock(&pq_lock);
				pq = pq_count;
				pf = playout_frames;
				underruns = play_underruns;
				started = playout_started;
				pthread_mutex_unlock(&pq_lock);
				pthread_mutex_lock(&aq_lock);
				aqok = aq_alive;
				pthread_mutex_unlock(&aq_lock);
				diag("stats tx=%llu txerr=%llu txerrno=%d txraw=%u txpeak=%u muted=%d rx_pkts=%llu rx_frames=%llu bad=%llu miss=%llu rxpeak=%u rxclip=%llu play=%llu underrun=%llu pq=%d started=%d mr=%d aq=%d mic=%d",
				    (unsigned long long)tx_frames, (unsigned long long)tx_errors, tx_last_errno, tx_raw_peak,
				    tx_peak, muted_now,
				    (unsigned long long)rx_packets, (unsigned long long)rx_frames, (unsigned long long)rx_bad,
				    (unsigned long long)rx_missing, rx_peak, (unsigned long long)rx_clipped,
				    (unsigned long long)pf, (unsigned long long)underruns,
				    pq, started, mr_count, aqok, mic_fd >= 0);
			}
		}
		{
			struct timespec ts = { 0, 2 * 1000 * 1000 };

			nanosleep(&ts, NULL);
		}
	}
}
