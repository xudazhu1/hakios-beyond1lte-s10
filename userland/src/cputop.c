/*
 * Which processes take the processors: every few seconds, the processor time each process was given since the
 * last look (user and system together), the most first, as one line for the run's log:
 *
 *   cputop: 25 s: 412% in all: backboardd[13] 96% SpringBoard[41] 88% WeatherWidget[131] 40% ...
 *
 * (100% is one core's whole time.) tools/frames.py says when the cores were all busy ("cores busy") while the
 * window server's frames came late; this says with whom it shared them. A process born since the last look counts
 * with all the time it has had. (gl1299 diagnostic) After every cputop line comes a threadtop line: the busiest
 * threads of the busiest processes, with the thread names the program itself set (main, fb_rt, ...).
 *
 *   usage: cputop [SECONDS [LOOKS]]     every SECONDS (default 5), LOOKS times (default: until the run ends)
 */
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* libproc's, which the iPhoneOS SDK does not declare (XNU's bsd/sys/proc_info.h, libsyscall/wrappers/libproc) */
#define PROC_ALL_PIDS           1
#define PROC_PIDTASKINFO        4
#define PROC_PIDLISTTHREADIDS   28
#define PROC_PIDTHREADID64INFO  15
struct proc_taskinfo {
	uint64_t pti_virtual_size;
	uint64_t pti_resident_size;
	uint64_t pti_total_user;        /* in mach_absolute_time's units */
	uint64_t pti_total_system;
	uint64_t pti_threads_user;
	uint64_t pti_threads_system;
	int32_t pti_policy;
	int32_t pti_faults;
	int32_t pti_pageins;
	int32_t pti_cow_faults;
	int32_t pti_messages_sent;
	int32_t pti_messages_received;
	int32_t pti_syscalls_mach;
	int32_t pti_syscalls_unix;
	int32_t pti_csw;
	int32_t pti_threadnum;
	int32_t pti_numrunning;
	int32_t pti_priority;
};
struct proc_threadinfo {
	uint64_t pth_user_time;         /* nanoseconds */
	uint64_t pth_system_time;       /* nanoseconds */
	int32_t pth_cpu_usage;
	int32_t pth_policy;
	int32_t pth_run_state;
	int32_t pth_flags;
	int32_t pth_sleep_time;
	int32_t pth_curpri;
	int32_t pth_priority;
	int32_t pth_maxpriority;
	char pth_name[64];
};
int proc_listpids(uint32_t type, uint32_t typeinfo, void *buffer, int buffersize);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
int proc_name(int pid, void *buffer, uint32_t buffersize);

#define MAX_PROCS       2048
#define SHOWN           10

struct sample {
	int pid;
	uint64_t time;                  /* user + system, mach_absolute_time's units */
};

static struct sample last[MAX_PROCS], now[MAX_PROCS];
static int last_count;

struct share {
	int pid;
	uint64_t time;
};

static int
by_time(const void *a, const void *b)
{
	const struct share *x = a, *y = b;

	return x->time < y->time ? 1 : x->time > y->time ? -1 : 0;
}

static uint64_t
time_before(int pid, int *found)
{
	for (int i = 0; i < last_count; i++) {
		if (last[i].pid == pid) {
			*found = 1;
			return last[i].time;
		}
	}
	*found = 0;
	return 0;
}

/*
 * (gl1299 diagnostic) threadtop: beside the busiest processes, the busiest threads of the busiest
 * processes since the previous look -- one extra line every look. The thread's own name (main,
 * fb_rt, ...) and its pthread CPU time distinguish an application's main thread from its helpers:
 *   threadtop: 80 s: CoolMarket[236].main[2611] 78% backboardd[20].fb_rt[123] 49% ...
 * Only threads already seen in the previous look are compared; a new thread starts at the next look.
 */
#define THR_PROCS       6
#define THR_PER_PROC    96
#define THR_SHOW        12
#define THR_MAX         (THR_PROCS * THR_PER_PROC)

struct thr_sample {
	int pid;
	uint64_t tid;
	uint64_t time;                  /* user + system, nanoseconds */
	char name[24];
	char proc[24];
};

struct thr_share {
	int pid;
	uint64_t tid;
	uint64_t time;
	char name[24];
	char proc[24];
};

static struct thr_sample thr_last[THR_MAX], thr_now[THR_MAX];
static int thr_last_count;

static int
by_thr_time(const void *a, const void *b)
{
	const struct thr_share *x = a, *y = b;

	return x->time < y->time ? 1 : x->time > y->time ? -1 : 0;
}

static int
collect_threads(int pid, const char *procname, struct thr_sample *out, int max)
{
	uint64_t tids[THR_PER_PROC];
	struct proc_threadinfo ti;
	int bytes = proc_pidinfo(pid, PROC_PIDLISTTHREADIDS, 0, tids, sizeof(tids));
	int n, got = 0;

	if (bytes <= 0) {
		return 0;
	}
	n = bytes / (int) sizeof(uint64_t);
	for (int i = 0; i < n && i < THR_PER_PROC && got < max; i++) {
		if (proc_pidinfo(pid, PROC_PIDTHREADID64INFO, tids[i], &ti, sizeof(ti)) != sizeof(ti)) {
			continue;
		}
		out[got].pid = pid;
		out[got].tid = tids[i];
		out[got].time = ti.pth_user_time + ti.pth_system_time;
		snprintf(out[got].name, sizeof(out[got].name), "%.*s", (int) sizeof(out[got].name) - 1,
		    ti.pth_name[0] != '\0' ? ti.pth_name : "-");
		snprintf(out[got].proc, sizeof(out[got].proc), "%.*s", (int) sizeof(out[got].proc) - 1, procname);
		got++;
	}
	return got;
}

int
main(int argc, char **argv)
{
	unsigned seconds = argc > 1 ? (unsigned)atoi(argv[1]) : 5, looks = argc > 2 ? (unsigned)atoi(argv[2]) : 0;
	static int pids[MAX_PROCS];
	static struct share shares[MAX_PROCS];
	mach_timebase_info_data_t timebase;
	uint64_t start = mach_absolute_time(), before = start;

	if (seconds == 0) {
		seconds = 5;
	}
	mach_timebase_info(&timebase);
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (unsigned look = 0; looks == 0 || look <= looks; look++) {
		int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, sizeof(pids)), count = 0, shown = 0;
		uint64_t at = mach_absolute_time(), all = 0;

		for (int i = 0; i < bytes / (int)sizeof(int) && count < MAX_PROCS; i++) {
			struct proc_taskinfo info;

			if (pids[i] <= 0 || proc_pidinfo(pids[i], PROC_PIDTASKINFO, 0, &info, sizeof(info)) != sizeof(info)) {
				continue;
			}
			now[count].pid = pids[i];
			now[count].time = info.pti_total_user + info.pti_total_system;
			count++;
		}
		if (look > 0) {
			int n = 0;

			for (int i = 0; i < count; i++) {
				int found;
				uint64_t then = time_before(now[i].pid, &found);

				if (now[i].time > then) {
					shares[n].pid = now[i].pid;
					shares[n].time = now[i].time - then;
					all += shares[n].time;
					n++;
				}
			}
			qsort(shares, (size_t)n, sizeof(shares[0]), by_time);
			/* the shares as percent of one core over the time between the looks (both in mach_absolute_time's units) */
			double span = (double)(at - before);
			printf("cputop: %llu s: %.0f%% in all:", (unsigned long long)((at - start) * timebase.numer / timebase.denom / 1000000000ull),
			    span > 0 ? 100.0 * (double)all / span : 0);
			for (int i = 0; i < n && shown < SHOWN; i++) {
				char name[64] = "?";
				double percent = span > 0 ? 100.0 * (double)shares[i].time / span : 0;

				if (percent < 1) {
					break;
				}
				proc_name(shares[i].pid, name, sizeof(name));
				printf(" %s[%d] %.0f%%", name, shares[i].pid, percent);
				shown++;
			}
			printf("\n");

			/* (gl1299 diagnostic) threadtop: the busiest threads of the busiest processes */
			{
				static struct thr_share tshares[THR_MAX];
				int tn = 0, now_n = 0;

				for (int i = 0, procs = 0; i < n && procs < THR_PROCS && now_n <= THR_MAX - THR_PER_PROC; i++) {
					char pn[64] = "?";
					double pct = span > 0 ? 100.0 * (double)shares[i].time / span : 0;
					int base, got;

					if (pct < 1) {
						break;
					}
					proc_name(shares[i].pid, pn, sizeof(pn));
					base = now_n;
					got = collect_threads(shares[i].pid, pn, &thr_now[base],
					    THR_MAX - now_n < THR_PER_PROC ? THR_MAX - now_n : THR_PER_PROC);
					for (int k = 0; k < got; k++) {
						struct thr_sample *s = &thr_now[base + k];

						for (int j = 0; j < thr_last_count; j++) {
							if (thr_last[j].pid != s->pid || thr_last[j].tid != s->tid) {
								continue;
							}
							if (s->time > thr_last[j].time && tn < THR_MAX) {
								tshares[tn].pid = s->pid;
								tshares[tn].tid = s->tid;
								tshares[tn].time = s->time - thr_last[j].time;
								snprintf(tshares[tn].name, sizeof(tshares[tn].name), "%.*s",
								    (int) sizeof(tshares[tn].name) - 1, s->name);
								snprintf(tshares[tn].proc, sizeof(tshares[tn].proc), "%.*s",
								    (int) sizeof(tshares[tn].proc) - 1, s->proc);
								tn++;
							}
							break;
						}
					}
					now_n += got;
					procs++;
				}
				if (thr_last_count > 0 && tn > 0) {
					double span_ns = (double)(at - before) * timebase.numer / timebase.denom;
					int shown_thr = 0;

					qsort(tshares, (size_t)tn, sizeof(tshares[0]), by_thr_time);
					printf("threadtop: %llu s:",
					    (unsigned long long)((at - start) * timebase.numer / timebase.denom / 1000000000ull));
					for (int i = 0; i < tn && shown_thr < THR_SHOW; i++) {
						double pct = span_ns > 0 ? 100.0 * (double)tshares[i].time / span_ns : 0;

						if (pct < 1) {
							break;
						}
						printf(" %s[%d].%s[%llu] %.0f%%", tshares[i].proc, tshares[i].pid,
						    tshares[i].name, (unsigned long long)tshares[i].tid, pct);
						shown_thr++;
					}
					printf("\n");
				}
				memcpy(thr_last, thr_now, sizeof(thr_now[0]) * (size_t)now_n);
				thr_last_count = now_n;
			}
		}
		memcpy(last, now, sizeof(now[0]) * (size_t)count);
		last_count = count;
		before = at;
		if (looks != 0 && look == looks) {
			break;
		}
		sleep(seconds);
	}
	return 0;
}
