/*
 * mic_test: choose a microphone source on /dev/hakios-mic and report what each channel hears.
 *
 * usage: mic_test [SECONDS] [main|second|headset|dual|dual-invert]
 *
 * Reads directly from the kernel's microphone device (not through the audio server), so it can
 * select the CS47L93 route, including the stereo dual-microphone sources, and measure the
 * per-channel RMS/peak over SECONDS.  gl990 bring-up diagnostic.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "hakios.audio.h"

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static double
to_dbfs(double rms)
{
	return rms <= 0 ? -120.0 : 20.0 * log10(rms / 32768.0);
}

int
main(int argc, char **argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 3.0;
	const char *name = argc > 2 ? argv[2] : "main";
	uint32_t source, channels;
	struct hakios_mic_source cfg;
	int fd;
	uint8_t buf[8192];
	uint64_t frames = 0, started;
	uint64_t sq[2] = { 0, 0 }, diff_sq = 0;
	uint32_t peak[2] = { 0, 0 }, zero[2] = { 0, 0 }, count[2] = { 0, 0 };

	if (seconds < 0.5) {
		seconds = 0.5;
	}
	if (seconds > 30.0) {
		seconds = 30.0;
	}
	if (strcmp(name, "main") == 0) {
		source = HAKIOS_MIC_MAIN;
	} else if (strcmp(name, "second") == 0) {
		source = HAKIOS_MIC_SECOND;
	} else if (strcmp(name, "headset") == 0) {
		source = HAKIOS_MIC_HEADSET;
	} else if (strcmp(name, "dual") == 0) {
		source = HAKIOS_MIC_DUAL;
	} else if (strcmp(name, "dual-invert") == 0) {
		source = HAKIOS_MIC_DUAL_INVERT;
	} else {
		fprintf(stderr, "usage: mic_test [SECONDS] [main|second|headset|dual|dual-invert]\n");
		return 2;
	}
	channels = (source == HAKIOS_MIC_DUAL || source == HAKIOS_MIC_DUAL_INVERT) ? 2 : 1;

	fd = open(HAKIOS_MIC_DEVICE, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		fprintf(stderr, "mic_test: open %s: %s\n", HAKIOS_MIC_DEVICE, strerror(errno));
		return 1;
	}
	cfg.source = source;
	cfg.channels = 0;
	if (ioctl(fd, HAKIOS_MIC_SET_SOURCE, &cfg) < 0) {
		fprintf(stderr, "mic_test: set source %s: %s\n", name, strerror(errno));
		close(fd);
		return 1;
	}
	if (ioctl(fd, HAKIOS_MIC_GET_SOURCE, &cfg) < 0) {
		fprintf(stderr, "mic_test: get source: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	printf("mic_test: source=%s (%u) channels=%u for %.1f s; make noise near that microphone\n", name, cfg.source,
	    cfg.channels, seconds);
	fflush(stdout);

	started = now_ms();
	{
		uint64_t finish = started + (uint64_t)(seconds * 1000.0);

		for (;;) {
			ssize_t n = read(fd, buf, sizeof(buf));
			uint64_t now = now_ms();

			if (n > 0) {
				const int16_t *samples = (const int16_t *)buf;
				uint32_t got = (uint32_t)n / 2;
				uint32_t i = 0;

				if (channels == 2) {
					for (; i + 1 < got; i += 2) {
						int32_t l = samples[i], r = samples[i + 1];
						uint32_t al = (uint32_t)(l < 0 ? -l : l), ar = (uint32_t)(r < 0 ? -r : r);
						int64_t d = (int64_t)l - r;

						sq[0] += (uint64_t)((int64_t)l * l);
						sq[1] += (uint64_t)((int64_t)r * r);
						diff_sq += (uint64_t)(d < 0 ? -d * d : d * d);
						if (al > peak[0]) peak[0] = al;
						if (ar > peak[1]) peak[1] = ar;
						zero[0] += l == 0;
						zero[1] += r == 0;
						count[0]++;
						count[1]++;
						frames++;
					}
				} else {
					for (; i < got; i++) {
						int32_t s = samples[i];
						uint32_t a = (uint32_t)(s < 0 ? -s : s);

						sq[0] += (uint64_t)((int64_t)s * s);
						if (a > peak[0]) peak[0] = a;
						zero[0] += s == 0;
						count[0]++;
						frames++;
					}
				}
			}
			if (now >= finish) {
				break;
			}
			usleep(10000);
		}
	}
	close(fd);

	if (frames == 0) {
		printf("mic_test: source=%s: NO SAMPLES RECEIVED\n", name);
		return 1;
	}
	if (channels == 2) {
		double lrms = sqrt((double)sq[0] / (double)frames);
		double rrms = sqrt((double)sq[1] / (double)frames);
		double drms = sqrt((double)diff_sq / (double)frames);

		printf("mic_test: source=%s frames=%llu L %.1f dBFS peak %u (%.0f%% zero)  R %.1f dBFS peak %u (%.0f%% zero)  "
		    "L-R %.1f dBFS\n", name, (unsigned long long)frames, to_dbfs(lrms), peak[0],
		    count[0] ? 100.0 * zero[0] / count[0] : 0.0, to_dbfs(rrms), peak[1],
		    count[1] ? 100.0 * zero[1] / count[1] : 0.0, to_dbfs(drms));
	} else {
		double rms = sqrt((double)sq[0] / (double)frames);

		printf("mic_test: source=%s frames=%llu %.1f dBFS peak %u (%.0f%% zero)\n", name,
		    (unsigned long long)frames, to_dbfs(rms), peak[0], count[0] ? 100.0 * zero[0] / count[0] : 0.0);
	}
	return 0;
}
