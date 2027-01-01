// SPDX-License-Identifier: MIT
/*
 * ons-prof: sampling profile of one CPU with the cycle counter (perf_event_open),
 * for boards without the perf tool. Where the PMU does not serve the CPU (on the
 * i.MX7D, its interrupt only goes to CPU 0), the kernel clock cpu-clock samples
 * instead, every -p nanoseconds: it cannot sample where interrupts are off. Everything that runs on the CPU is sampled:
 * the kernel, the interrupt threads and every process.
 *
 *   ons-prof [-c CPU] [-t SECONDS] [-p PERIOD] [-n TOP]
 *
 * Prints the share of the samples by thread, by kernel symbol (/proc/kallsyms)
 * and by user address, as file+offset of the mapping: symbolize them on the
 * build host with addr2line -f -e <unstripped binary> <offset>.
 * Must run as root (system-wide events on a CPU).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define RING_PAGES 64 /* data pages, a power of two */

struct ksym {
	unsigned long addr;
	char name[128];
};

struct count {
	unsigned long key; /* kernel symbol index, or user ip */
	uint32_t pid, tid;
	unsigned long n;
};

static struct ksym *ksyms;
static size_t n_ksyms;

static struct count *kcount, *ucount, *tcount;
static size_t n_kcount, n_ucount, n_tcount, cap_kcount, cap_ucount, cap_tcount;
static unsigned long total, kernel_total, lost_total;

static int cmp_ksym(const void *a, const void *b)
{
	const struct ksym *x = a, *y = b;

	return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static void load_kallsyms(void)
{
	FILE *f = fopen("/proc/kallsyms", "r");
	char line[256];
	size_t cap = 0;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		unsigned long addr;
		char type, name[128];

		if (sscanf(line, "%lx %c %127s", &addr, &type, name) != 3 || !addr)
			continue;
		if (type != 't' && type != 'T' && type != 'W' && type != 'w')
			continue;
		if (n_ksyms == cap) {
			cap = cap ? 2 * cap : 4096;
			ksyms = realloc(ksyms, cap * sizeof(*ksyms));
			if (!ksyms)
				exit(1);
		}
		ksyms[n_ksyms].addr = addr;
		snprintf(ksyms[n_ksyms].name, sizeof(ksyms[n_ksyms].name), "%s", name);
		n_ksyms++;
	}
	fclose(f);
	qsort(ksyms, n_ksyms, sizeof(*ksyms), cmp_ksym);
}

/* Index of the symbol that contains addr, or -1 */
static long ksym_find(unsigned long addr)
{
	size_t lo = 0, hi = n_ksyms;

	if (!n_ksyms || addr < ksyms[0].addr)
		return -1;
	while (hi - lo > 1) {
		size_t mid = (lo + hi) / 2;

		if (ksyms[mid].addr <= addr)
			lo = mid;
		else
			hi = mid;
	}
	return (long)lo;
}

static void add(struct count **tab, size_t *n, size_t *cap, unsigned long key, uint32_t pid,
		uint32_t tid)
{
	for (size_t i = 0; i < *n; i++) {
		if ((*tab)[i].key == key && (*tab)[i].pid == pid && (*tab)[i].tid == tid) {
			(*tab)[i].n++;
			return;
		}
	}
	if (*n == *cap) {
		*cap = *cap ? 2 * *cap : 1024;
		*tab = realloc(*tab, *cap * sizeof(**tab));
		if (!*tab)
			exit(1);
	}
	(*tab)[(*n)++] = (struct count){ key, pid, tid, 1 };
}

static int cmp_count(const void *a, const void *b)
{
	const struct count *x = a, *y = b;

	return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

static void comm_of(uint32_t tid, char *out, size_t len)
{
	char path[64];
	FILE *f;

	snprintf(out, len, "?");
	snprintf(path, sizeof(path), "/proc/%u/comm", tid);
	f = fopen(path, "r");
	if (!f)
		return;
	if (fgets(out, (int)len, f))
		out[strcspn(out, "\n")] = 0;
	fclose(f);
}

/* The mapping of pid that contains ip: file and offset in the file */
static void where(uint32_t pid, unsigned long ip, char *out, size_t len)
{
	char path[64], line[512];
	FILE *f;

	snprintf(out, len, "0x%lx", ip);
	snprintf(path, sizeof(path), "/proc/%u/maps", pid);
	f = fopen(path, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		unsigned long lo, hi, off;
		char file[256] = "";

		if (sscanf(line, "%lx-%lx %*s %lx %*s %*s %255s", &lo, &hi, &off, file) < 3)
			continue;
		if (ip >= lo && ip < hi) {
			snprintf(out, len, "%s+0x%lx", file[0] ? file : "[anon]", ip - lo + off);
			break;
		}
	}
	fclose(f);
}

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

int main(int argc, char **argv)
{
	int cpu = 1, seconds = 10, top = 30, c;
	unsigned long period = 100000; /* cycles: 10 000 samples a second at 1 GHz */
	struct perf_event_attr attr;
	long page = sysconf(_SC_PAGESIZE);
	size_t len = (size_t)page * (RING_PAGES + 1);
	struct perf_event_mmap_page *meta;
	char *data;
	int fd;

	while ((c = getopt(argc, argv, "c:t:p:n:")) != -1) {
		switch (c) {
		case 'c': cpu = atoi(optarg); break;
		case 't': seconds = atoi(optarg); break;
		case 'p': period = strtoul(optarg, NULL, 0); break;
		case 'n': top = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-c cpu] [-t seconds] [-p cycles] [-n top]\n",
				argv[0]);
			return 2;
		}
	}

	load_kallsyms();
	memset(&attr, 0, sizeof(attr));
	attr.size = sizeof(attr);
	attr.type = PERF_TYPE_HARDWARE;
	attr.config = PERF_COUNT_HW_CPU_CYCLES;
	attr.sample_period = period;
	attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID;
	attr.disabled = 1;
	attr.wakeup_events = 64;
	fd = (int)syscall(SYS_perf_event_open, &attr, -1, cpu, -1, 0);
	if (fd < 0 && errno == ENOENT) {
		attr.type = PERF_TYPE_SOFTWARE;
		attr.config = PERF_COUNT_SW_CPU_CLOCK;
		attr.sample_period = period / 10u; /* ns, about the same rate */
		fd = (int)syscall(SYS_perf_event_open, &attr, -1, cpu, -1, 0);
	}
	if (fd < 0) {
		perror("perf_event_open");
		return 1;
	}
	meta = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (meta == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	data = (char *)meta + page;
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	struct timespec t0, now;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
	while (!stop) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		uint64_t head, tail;

		poll(&p, 1, 100);
		head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
		tail = meta->data_tail;
		while (tail < head) {
			struct perf_event_header h;
			size_t size = (size_t)page * RING_PAGES, at = tail % size;
			char rec[256];

			/* A record may wrap around the end of the ring */
			for (size_t k = 0; k < sizeof(h); k++)
				((char *)&h)[k] = data[(at + k) % size];
			if (h.size > sizeof(rec) || h.size < sizeof(h))
				break;
			for (size_t k = 0; k < h.size; k++)
				rec[k] = data[(at + k) % size];
			if (h.type == PERF_RECORD_SAMPLE) {
				struct {
					struct perf_event_header h;
					uint64_t ip;
					uint32_t pid, tid;
				} *s = (void *)rec;
				long k = ksym_find((unsigned long)s->ip);

				total++;
				add(&tcount, &n_tcount, &cap_tcount, 0, s->pid, s->tid);
				if (h.misc & PERF_RECORD_MISC_KERNEL) {
					kernel_total++;
					add(&kcount, &n_kcount, &cap_kcount,
					    (unsigned long)(k < 0 ? n_ksyms : (size_t)k), 0, 0);
				} else {
					add(&ucount, &n_ucount, &cap_ucount, (unsigned long)s->ip,
					    s->pid, s->tid);
				}
			} else if (h.type == PERF_RECORD_LOST) {
				lost_total += ((uint64_t *)rec)[2];
			}
			tail += h.size;
		}
		__atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec - t0.tv_sec >= seconds)
			break;
	}
	ioctl(fd, PERF_EVENT_IOC_DISABLE, 0);

	if (!total) {
		printf("no sample\n");
		return 0;
	}
	printf("cpu %d, %lu samples of %lu %s (%lu lost), kernel %.1f %%\n", cpu, total,
	       (unsigned long)attr.sample_period,
	       attr.type == PERF_TYPE_HARDWARE ? "cycles" : "ns of cpu-clock", lost_total,
	       100.0 * (double)kernel_total / (double)total);

	qsort(tcount, n_tcount, sizeof(*tcount), cmp_count);
	printf("\nthreads:\n");
	for (size_t i = 0; i < n_tcount && (int)i < top; i++) {
		char comm[64];

		comm_of(tcount[i].tid, comm, sizeof(comm));
		printf("%6.2f %%  %u/%u %s\n", 100.0 * (double)tcount[i].n / (double)total,
		       tcount[i].pid, tcount[i].tid, tcount[i].tid ? comm : "(idle)");
	}

	qsort(kcount, n_kcount, sizeof(*kcount), cmp_count);
	printf("\nkernel symbols:\n");
	for (size_t i = 0; i < n_kcount && (int)i < top; i++)
		printf("%6.2f %%  %s\n", 100.0 * (double)kcount[i].n / (double)total,
		       kcount[i].key < n_ksyms ? ksyms[kcount[i].key].name : "?");

	qsort(ucount, n_ucount, sizeof(*ucount), cmp_count);
	printf("\nuser addresses:\n");
	for (size_t i = 0; i < n_ucount && (int)i < top; i++) {
		char at[320], comm[64];

		where(ucount[i].pid, ucount[i].key, at, sizeof(at));
		comm_of(ucount[i].tid, comm, sizeof(comm));
		printf("%6.2f %%  %s %s\n", 100.0 * (double)ucount[i].n / (double)total, comm, at);
	}
	return 0;
}
