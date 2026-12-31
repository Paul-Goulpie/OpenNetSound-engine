// SPDX-License-Identifier: MIT
/*
 * ons-engine-c: Linux platform layer of the C prototype (docs/prototype.md).
 *
 * Audio thread (the main thread): SCHED_FIFO on the isolated CPU, ALSA hw
 * device, playback and capture linked and never stopped (as ons-latency -k):
 * one blocking read and one write per period. At the start of each period it
 * hands the received packets to the core, runs it and queues the packets to
 * send.
 *
 * Network thread: lower real-time priority on another CPU. One UDP socket per
 * received stream (port base + i), datagrams into a lock-free queue; packets to
 * send from another queue, to the destination port base + i.
 *
 * At the end it prints its measurements: lost periods, processing time of a
 * period, wakeup jitter of the audio thread, its CPU time, network counters.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "engine.h"
#include "spsc.h"

#define START_PERIODS 1000u /* not measured: the streams settle */
#define SEND_BATCH    64u   /* packets per sendmmsg() */
#define HIST_US       1000u /* histograms in µs, last bucket: beyond */

struct options {
	const char *device;
	unsigned rate, channels, period, periods, seconds;
	int audio_cpu, audio_prio, net_cpu, net_prio;
	unsigned rx, tx, packet, latency, bytes;
	unsigned port, dest_port;
	struct in_addr dest;
	int full;
};

struct hist {
	unsigned long long n, sum_ns, max_ns;
	unsigned long count[HIST_US + 1];
};

static engine_t engine;
static jb_store_t stores[ENGINE_MAX_RX];
static spsc_t rxq, txq;
static int wake_fd = -1;
static atomic_bool stop;
static atomic_ulong rx_dropped, tx_sent, tx_errors;
static unsigned long tx_full;
static bool tx_queued;

static void usage(FILE *f)
{
	fprintf(f,
		"usage: ons-engine-c [options]\n"
		"  -D DEVICE    ALSA device (default hw:0,0)\n"
		"  -r RATE      sample rate (default 48000)\n"
		"  -c CHANNELS  channels of the device (default 8)\n"
		"  -p FRAMES    period size (default 4)\n"
		"  -n PERIODS   periods in the buffer (default 4)\n"
		"  -t SECONDS   duration, 0 until a signal (default 60)\n"
		"  -a CPU       CPU of the audio thread (default 1)\n"
		"  -P PRIORITY  SCHED_FIFO priority of the audio thread (default 80)\n"
		"  -A CPU       CPU of the network thread (default 0)\n"
		"  -Q PRIORITY  SCHED_FIFO priority of the network thread, below the\n"
		"               interrupt threads of the network driver (default 40)\n"
		"  -i STREAMS   received streams, UDP ports PORT.. (default 8)\n"
		"  -o STREAMS   sent streams, to HOST ports DPORT.. (default 8)\n"
		"  -u PORT      first port of the received streams (default 5004)\n"
		"  -d HOST      destination of the sent streams (IPv4, default 127.0.0.1)\n"
		"  -U DPORT     first destination port (default 6004)\n"
		"  -k SAMPLES   samples per sent packet (default 12, 250 us)\n"
		"  -l SAMPLES   latency of the received streams (default 96, 2 ms)\n"
		"  -b BYTES     2: L16, 3: L24 (default 3)\n"
		"  -m           diagonal matrix: received i -> sent i and playback i,\n"
		"               capture i -> sent i (default: full matrix)\n");
}

static unsigned long long now_ns(clockid_t clock)
{
	struct timespec t;

	clock_gettime(clock, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void hist_add(struct hist *h, unsigned long long ns)
{
	unsigned long long us = ns / 1000;

	h->count[us < HIST_US ? us : HIST_US]++;
	h->n++;
	h->sum_ns += ns;
	if (ns > h->max_ns)
		h->max_ns = ns;
}

/* Value under which a fraction q of the samples is, in µs */
static unsigned hist_quantile(const struct hist *h, double q)
{
	unsigned long long seen = 0, rank = (unsigned long long)(q * h->n);
	unsigned i;

	for (i = 0; i < HIST_US; i++) {
		seen += h->count[i];
		if (seen > rank)
			return i + 1;
	}
	return HIST_US;
}

static void hist_print(const char *name, const struct hist *h)
{
	if (!h->n)
		return;
	printf("%-10s mean %.1f us, 50%% < %u us, 99%% < %u us, 99.9%% < %u us, "
	       "99.99%% < %u us, max %.1f us, beyond %u us: %lu\n",
	       name, h->sum_ns / 1000.0 / h->n, hist_quantile(h, 0.5),
	       hist_quantile(h, 0.99), hist_quantile(h, 0.999), hist_quantile(h, 0.9999),
	       h->max_ns / 1000.0, HIST_US, h->count[HIST_US]);
}

static void on_signal(int sig)
{
	(void)sig;
	atomic_store(&stop, true);
}

static void realtime(int cpu, int prio, const char *who)
{
	if (cpu >= 0) {
		cpu_set_t set;

		CPU_ZERO(&set);
		CPU_SET(cpu, &set);
		if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set))
			fprintf(stderr, "ons-engine-c: %s: CPU affinity failed\n", who);
	}
	if (prio > 0) {
		struct sched_param p = { .sched_priority = prio };

		if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &p))
			fprintf(stderr, "ons-engine-c: %s: SCHED_FIFO failed\n", who);
	}
}

/* --- network thread ------------------------------------------------------ */

struct net {
	const struct options *opt;
	int ep, tx_sock;
	int rx_sock[ENGINE_MAX_RX];
	struct sockaddr_in dest[ENGINE_MAX_TX];
};

/* All the queued packets, in as few system calls as possible */
static void send_pending(struct net *n)
{
	struct mmsghdr msg[SEND_BATCH];
	struct iovec iov[SEND_BATCH];
	uint32_t count, k;

	while ((count = spsc_available(&txq))) {
		int done;

		if (count > SEND_BATCH)
			count = SEND_BATCH;
		for (k = 0; k < count; k++) {
			const spsc_slot_t *s = spsc_at(&txq, k);

			iov[k] = (struct iovec){ .iov_base = (void *)s->data, .iov_len = s->len };
			msg[k].msg_hdr = (struct msghdr){ .msg_name = &n->dest[s->stream],
							  .msg_namelen = sizeof(n->dest[0]),
							  .msg_iov = &iov[k], .msg_iovlen = 1 };
		}
		done = sendmmsg(n->tx_sock, msg, count, 0);
		if (done < 0)
			done = 0;
		atomic_fetch_add_explicit(&tx_sent, done, memory_order_relaxed);
		atomic_fetch_add_explicit(&tx_errors, count - done, memory_order_relaxed);
		spsc_release_n(&txq, count);
	}
}

static void receive(int sock, unsigned stream)
{
	static uint8_t drop[SPSC_MTU];

	for (;;) {
		spsc_slot_t *s = spsc_reserve(&rxq);
		ssize_t len;

		if (!s) {
			if (recv(sock, drop, sizeof(drop), MSG_DONTWAIT) < 0)
				return;
			atomic_fetch_add_explicit(&rx_dropped, 1, memory_order_relaxed);
			continue;
		}
		len = recv(sock, s->data, sizeof(s->data), MSG_DONTWAIT);
		if (len < 0)
			return;
		s->len = (uint16_t)len;
		s->stream = (uint16_t)stream;
		spsc_commit(&rxq);
	}
}

static void *net_main(void *arg)
{
	struct net *n = arg;
	struct epoll_event ev[ENGINE_MAX_RX + 1];

	realtime(n->opt->net_cpu, n->opt->net_prio, "network thread");
	while (!atomic_load(&stop)) {
		int k, count = epoll_wait(n->ep, ev, ENGINE_MAX_RX + 1, 100);

		for (k = 0; k < count; k++) {
			unsigned id = ev[k].data.u32;

			if (id == ENGINE_MAX_RX) {
				uint64_t v;

				if (read(wake_fd, &v, sizeof(v)) < 0 && errno != EAGAIN)
					perror("ons-engine-c: eventfd");
			} else {
				receive(n->rx_sock[id], id);
			}
		}
		send_pending(n);
	}
	return NULL;
}

static int net_open(struct net *n, const struct options *opt)
{
	struct epoll_event ev = { .events = EPOLLIN };
	unsigned i;

	n->opt = opt;
	n->ep = epoll_create1(0);
	n->tx_sock = socket(AF_INET, SOCK_DGRAM, 0);
	wake_fd = eventfd(0, EFD_NONBLOCK);
	if (n->ep < 0 || n->tx_sock < 0 || wake_fd < 0)
		return -1;
	ev.data.u32 = ENGINE_MAX_RX;
	if (epoll_ctl(n->ep, EPOLL_CTL_ADD, wake_fd, &ev))
		return -1;
	for (i = 0; i < opt->rx; i++) {
		struct sockaddr_in a = { .sin_family = AF_INET,
					 .sin_port = htons(opt->port + i),
					 .sin_addr.s_addr = htonl(INADDR_ANY) };
		int s = socket(AF_INET, SOCK_DGRAM, 0);

		if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a))) {
			fprintf(stderr, "ons-engine-c: UDP port %u: %s\n", opt->port + i,
				strerror(errno));
			return -1;
		}
		n->rx_sock[i] = s;
		ev.data.u32 = i;
		if (epoll_ctl(n->ep, EPOLL_CTL_ADD, s, &ev))
			return -1;
	}
	for (i = 0; i < opt->tx; i++) {
		n->dest[i].sin_family = AF_INET;
		n->dest[i].sin_port = htons(opt->dest_port + i);
		n->dest[i].sin_addr = opt->dest;
	}
	return 0;
}

/* --- audio thread -------------------------------------------------------- */

/* Called by the core for each packet to send */
static void queue_packet(void *ctx, uint32_t tx, const uint8_t *packet, uint32_t len)
{
	spsc_slot_t *s = spsc_reserve(&txq);

	(void)ctx;
	if (!s) {
		tx_full++;
		return;
	}
	memcpy(s->data, packet, len);
	s->len = (uint16_t)len;
	s->stream = (uint16_t)tx;
	spsc_commit(&txq);
	tx_queued = true;
}

static int fail(const char *what, int err)
{
	fprintf(stderr, "ons-engine-c: %s: %s\n", what, snd_strerror(err));
	return 1;
}

static int setup(snd_pcm_t *pcm, const struct options *opt)
{
	snd_pcm_hw_params_t *hw;
	snd_pcm_sw_params_t *sw;
	snd_pcm_uframes_t buffer = opt->period * opt->periods, boundary;
	int err;

	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_sw_params_alloca(&sw);
	if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0 ||
	    (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
	    (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S32_LE)) < 0 ||
	    (err = snd_pcm_hw_params_set_channels(pcm, hw, opt->channels)) < 0 ||
	    (err = snd_pcm_hw_params_set_rate(pcm, hw, opt->rate, 0)) < 0 ||
	    (err = snd_pcm_hw_params_set_period_size(pcm, hw, opt->period, 0)) < 0 ||
	    (err = snd_pcm_hw_params_set_buffer_size(pcm, hw, buffer)) < 0 ||
	    (err = snd_pcm_hw_params(pcm, hw)) < 0)
		return err;
	if ((err = snd_pcm_sw_params_current(pcm, sw)) < 0 ||
	    (err = snd_pcm_sw_params_set_avail_min(pcm, sw, opt->period)) < 0 ||
	    /* started by the link, with the capture */
	    (err = snd_pcm_sw_params_set_start_threshold(pcm, sw, buffer * 2)) < 0 ||
	    /* never stop; the playback plays silence where nothing was written */
	    (err = snd_pcm_sw_params_get_boundary(sw, &boundary)) < 0 ||
	    (err = snd_pcm_sw_params_set_stop_threshold(pcm, sw, boundary)) < 0)
		return err;
	if (snd_pcm_stream(pcm) == SND_PCM_STREAM_PLAYBACK &&
	    ((err = snd_pcm_sw_params_set_silence_threshold(pcm, sw, 0)) < 0 ||
	     (err = snd_pcm_sw_params_set_silence_size(pcm, sw, boundary)) < 0))
		return err;
	return snd_pcm_sw_params(pcm, sw);
}

static int start(snd_pcm_t *play, snd_pcm_t *capt, const struct options *opt, int32_t *silence)
{
	unsigned i;
	int err;

	snd_pcm_drop(play);
	snd_pcm_drop(capt);
	snd_pcm_unlink(capt);
	if ((err = snd_pcm_prepare(play)) < 0 || (err = snd_pcm_prepare(capt)) < 0)
		return err;
	for (i = 0; i < opt->periods; i++)
		if ((err = (int)snd_pcm_writei(play, silence, opt->period)) < 0)
			return err;
	if ((err = snd_pcm_link(capt, play)) < 0)
		return err;
	return snd_pcm_start(capt);
}

/*
 * Before each playback write: late when the playback DMA has played all that
 * was written. Skip the periods it played without data, in the playback and
 * as many in the capture to keep the latency. Returns the periods lost.
 */
static long catch_up(snd_pcm_t *play, snd_pcm_t *capt, const struct options *opt, int32_t *in)
{
	snd_pcm_uframes_t buffer = opt->period * opt->periods, skip, k;
	snd_pcm_sframes_t avail = snd_pcm_avail_update(play), n;

	if (avail < 0)
		return avail;
	if ((snd_pcm_uframes_t)avail < buffer)
		return 0;
	skip = ((avail - buffer) / opt->period + 1) * opt->period;
	n = snd_pcm_forward(play, skip);
	if (n != (snd_pcm_sframes_t)skip)
		return n < 0 ? n : -EIO;
	for (k = 0; k < skip; k += opt->period) {
		n = snd_pcm_readi(capt, in, opt->period);
		if (n != (snd_pcm_sframes_t)opt->period)
			return n < 0 ? n : -EIO;
	}
	return (long)(skip / opt->period);
}

static void configure(const struct options *opt)
{
	unsigned i, o, n_in = opt->channels + opt->rx;

	for (i = 0; i < opt->rx; i++)
		engine_rx_open(&engine, i, &stores[i], opt->bytes, opt->latency,
			       opt->period * opt->periods);
	for (i = 0; i < opt->tx; i++)
		engine_tx_open(&engine, i, 0x4F4E5300u + i, 96, opt->bytes, opt->packet,
			       0x10000000u * i);
	for (o = 0; o < opt->channels + opt->tx; o++) {
		if (opt->full) {
			for (i = 0; i < n_in; i++)
				matrix_set(&engine.matrix, o, i, 1.0f / (float)n_in);
		} else if (o < opt->channels) {
			if (o < opt->rx)
				matrix_set(&engine.matrix, o, opt->channels + o, 1.0f);
		} else {
			unsigned t = o - opt->channels;

			if (t < opt->rx)
				matrix_set(&engine.matrix, o, opt->channels + t, 0.5f);
			if (t < opt->channels)
				matrix_set(&engine.matrix, o, t, 0.5f);
		}
	}
}

int main(int argc, char **argv)
{
	struct options opt = {
		.device = "hw:0,0", .rate = 48000, .channels = 8, .period = 4, .periods = 4,
		.seconds = 60, .audio_cpu = 1, .audio_prio = 80, .net_cpu = 0, .net_prio = 40,
		.rx = 8, .tx = 8, .packet = 12, .latency = 96, .bytes = 3,
		.port = 5004, .dest_port = 6004, .full = 1,
	};
	static struct hist process, wakeup;
	static struct net net;
	pthread_t net_thread;
	snd_pcm_t *play, *capt;
	int32_t *in, *out, *silence;
	unsigned long long periods = 0, late_events = 0, late_periods = 0, xruns = 0, start_late = 0;
	unsigned long long received = 0, t_start, t_end, cpu_start, cpu_end, prev_wake = 0;
	unsigned long long period_ns, deadline_ns = 0;
	unsigned i;
	int c, err;

	inet_pton(AF_INET, "127.0.0.1", &opt.dest);
	while ((c = getopt(argc, argv, "D:r:c:p:n:t:a:P:A:Q:i:o:u:d:U:k:l:b:mh")) != -1) {
		switch (c) {
		case 'D': opt.device = optarg; break;
		case 'r': opt.rate = atoi(optarg); break;
		case 'c': opt.channels = atoi(optarg); break;
		case 'p': opt.period = atoi(optarg); break;
		case 'n': opt.periods = atoi(optarg); break;
		case 't': opt.seconds = atoi(optarg); break;
		case 'a': opt.audio_cpu = atoi(optarg); break;
		case 'P': opt.audio_prio = atoi(optarg); break;
		case 'A': opt.net_cpu = atoi(optarg); break;
		case 'Q': opt.net_prio = atoi(optarg); break;
		case 'i': opt.rx = atoi(optarg); break;
		case 'o': opt.tx = atoi(optarg); break;
		case 'u': opt.port = atoi(optarg); break;
		case 'd':
			if (inet_pton(AF_INET, optarg, &opt.dest) != 1) {
				fprintf(stderr, "ons-engine-c: bad address %s\n", optarg);
				return 2;
			}
			break;
		case 'U': opt.dest_port = atoi(optarg); break;
		case 'k': opt.packet = atoi(optarg); break;
		case 'l': opt.latency = atoi(optarg); break;
		case 'b': opt.bytes = atoi(optarg); break;
		case 'm': opt.full = 0; break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (opt.rx > ENGINE_MAX_RX || opt.tx > ENGINE_MAX_TX || !opt.periods ||
	    !engine_init(&engine, opt.rate, opt.period, opt.channels, queue_packet, NULL)) {
		usage(stderr);
		return 2;
	}
	configure(&opt);
	spsc_init(&rxq);
	spsc_init(&txq);
	if (net_open(&net, &opt)) {
		perror("ons-engine-c: network");
		return 1;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (mlockall(MCL_CURRENT | MCL_FUTURE))
		perror("ons-engine-c: mlockall");
	if (pthread_create(&net_thread, NULL, net_main, &net)) {
		fprintf(stderr, "ons-engine-c: network thread\n");
		return 1;
	}
	realtime(opt.audio_cpu, opt.audio_prio, "audio thread");

	if ((err = snd_pcm_open(&play, opt.device, SND_PCM_STREAM_PLAYBACK, 0)) < 0)
		return fail("playback", err);
	if ((err = snd_pcm_open(&capt, opt.device, SND_PCM_STREAM_CAPTURE, 0)) < 0)
		return fail("capture", err);
	if ((err = setup(play, &opt)) < 0)
		return fail("playback setup", err);
	if ((err = setup(capt, &opt)) < 0)
		return fail("capture setup", err);
	in = calloc(opt.period * opt.channels, sizeof(*in));
	out = calloc(opt.period * opt.channels, sizeof(*out));
	silence = calloc(opt.period * opt.channels, sizeof(*silence));
	if (!in || !out || !silence)
		return 1;

	period_ns = opt.period * 1000000000ull / opt.rate;
	if ((err = start(play, capt, &opt, silence)) < 0)
		return fail("start", err);
	t_start = now_ns(CLOCK_MONOTONIC);
	cpu_start = now_ns(CLOCK_THREAD_CPUTIME_ID);
	if (opt.seconds)
		deadline_ns = t_start + opt.seconds * 1000000000ull;

	while (!atomic_load(&stop)) {
		snd_pcm_sframes_t n = snd_pcm_readi(capt, in, opt.period);
		unsigned long long wake = now_ns(CLOCK_MONOTONIC), core;
		const spsc_slot_t *s;
		long lost;

		if (n != (snd_pcm_sframes_t)opt.period) {
			if (n >= 0)
				return fail("capture", -EIO);
			if (n != -EPIPE && n != -ESTRPIPE)
				return fail("capture", (int)n);
			xruns++;
			if ((err = start(play, capt, &opt, silence)) < 0)
				return fail("restart", err);
			prev_wake = 0;
			continue;
		}
		if (periods >= START_PERIODS && prev_wake) {
			unsigned long long d = wake - prev_wake;

			hist_add(&wakeup, d > period_ns ? d - period_ns : period_ns - d);
		}
		prev_wake = wake;

		lost = catch_up(play, capt, &opt, in);
		if (lost < 0)
			return fail("catch up", (int)lost);
		if (lost && periods < START_PERIODS) {
			start_late++;
			prev_wake = 0;
		} else if (lost) {
			late_events++;
			late_periods += lost;
			prev_wake = 0;
		}

		core = now_ns(CLOCK_MONOTONIC);
		while ((s = spsc_peek(&rxq))) {
			engine_receive(&engine, s->stream, s->data, s->len);
			spsc_release(&rxq);
			received++;
		}
		engine_process(&engine, in, out);
		if (tx_queued) {
			uint64_t one = 1;

			tx_queued = false;
			if (write(wake_fd, &one, sizeof(one)) < 0)
				tx_full++;
		}
		if (periods >= START_PERIODS)
			hist_add(&process, now_ns(CLOCK_MONOTONIC) - core);

		n = snd_pcm_writei(play, out, opt.period);
		if (n != (snd_pcm_sframes_t)opt.period)
			return fail("playback", n < 0 ? (int)n : -EIO);
		periods++;
		if (deadline_ns && wake >= deadline_ns)
			break;
	}
	t_end = now_ns(CLOCK_MONOTONIC);
	cpu_end = now_ns(CLOCK_THREAD_CPUTIME_ID);
	atomic_store(&stop, true);
	pthread_join(net_thread, NULL);
	snd_pcm_drop(play);
	snd_pcm_drop(capt);

	printf("ons-engine-c: %u Hz, %u channels, period %u x %u, %u received and %u sent "
	       "streams, %s matrix\n", opt.rate, opt.channels, opt.period, opt.periods,
	       opt.rx, opt.tx, opt.full ? "full" : "diagonal");
	printf("periods    %llu in %.1f s, late %llu times, %llu periods lost, %llu xruns; "
	       "late at the start %llu\n", periods, (t_end - t_start) / 1e9, late_events,
	       late_periods, xruns, start_late);
	printf("cpu        audio thread %.1f %%\n", 100.0 * (cpu_end - cpu_start) / (t_end - t_start));
	hist_print("process", &process);
	hist_print("wakeup", &wakeup);
	printf("network    received %llu, dropped %lu; sent %lu, errors %lu, queue full %lu\n",
	       received, atomic_load(&rx_dropped), atomic_load(&tx_sent), atomic_load(&tx_errors),
	       tx_full);
	for (i = 0; i < opt.rx; i++) {
		jb_snapshot_t snap;

		jb_snapshot(&engine.rx[i].jb, &snap, false);
		printf("rx %-2u      ppm %+7.2f latency %5.1f lost %u late %u reordered %u "
		       "concealed %u underruns %u resyncs %u (%s)\n",
		       i, snap.ppm, snap.latency, snap.stats.lost, snap.stats.late,
		       snap.stats.reordered, snap.stats.concealed, snap.stats.underruns,
		       snap.stats.resyncs, jb_resync_name(snap.resync_last));
	}
	return late_events || xruns ? 1 : 0;
}
