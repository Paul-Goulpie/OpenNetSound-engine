// SPDX-License-Identifier: MIT
/*
 * ons-streamgen: stream generator of the prototype measurements, run on a
 * computer (docs/prototype.md). Sends mono RTP streams (L16 or L24) to the
 * board, from the computer clock, optionally shifted by a number of ppm, and
 * receives the streams the board sends back: counts the packets, the losses
 * and the reordering, and measures the arrival jitter of each one.
 *
 * Stream i: a sine at 250 * (i + 1) Hz, -12 dBFS, sent to HOST port PORT + i;
 * stream i from the board is received on port RPORT + i.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "rtp.h"

#define MAX_STREAMS 16u
#define MAX_SAMPLES 240u

struct options {
	struct in_addr host;
	unsigned streams, rstreams, packet, rate, bytes, seconds;
	unsigned port, rport;
	double ppm;
};

struct received {
	unsigned long packets, lost, reordered;
	uint16_t seq_next;
	bool started;
	unsigned long long last_ns, max_gap_ns;
};

static struct options opt = {
	.streams = 8, .rstreams = 8, .packet = 12, .rate = 48000, .bytes = 3, .seconds = 60,
	.port = 5004, .rport = 6004,
};
static atomic_bool stop;
static unsigned long long sent, send_errors, late_max_ns, late_ticks;

static void usage(FILE *f)
{
	fprintf(f,
		"usage: ons-streamgen -d HOST [options]\n"
		"  -d HOST     board address (IPv4)\n"
		"  -n STREAMS  streams sent to the board (default 8)\n"
		"  -u PORT     first port on the board (default 5004)\n"
		"  -i STREAMS  streams received from the board (default 8)\n"
		"  -U RPORT    first local port of the received streams (default 6004)\n"
		"  -k SAMPLES  samples per packet (default 12, 250 us)\n"
		"  -r RATE     sample rate (default 48000)\n"
		"  -b BYTES    2: L16, 3: L24 (default 3)\n"
		"  -e PPM      clock offset of the sender (default 0)\n"
		"  -t SECONDS  duration (default 60)\n");
}

static unsigned long long now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void on_signal(int sig)
{
	(void)sig;
	atomic_store(&stop, true);
}

static void *sender(void *arg)
{
	static rtp_stream_t stream[MAX_STREAMS];
	static uint8_t data[MAX_STREAMS][RTP_HEADER_LEN + 3 * MAX_SAMPLES];
	struct sockaddr_in dest[MAX_STREAMS];
	struct mmsghdr msg[MAX_STREAMS];
	struct iovec iov[MAX_STREAMS];
	struct sched_param p = { .sched_priority = 50 };
	int32_t pcm[MAX_SAMPLES];
	double interval_ns = 1e9 * opt.packet / (opt.rate * (1.0 + opt.ppm * 1e-6));
	unsigned long long t0, tick = 0;
	uint32_t k = 0;
	unsigned i, j;
	int sock = socket(AF_INET, SOCK_DGRAM, 0);

	(void)arg;
	if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &p))
		fprintf(stderr, "ons-streamgen: no SCHED_FIFO, timing less steady\n");
	for (i = 0; i < opt.streams; i++) {
		stream[i] = (rtp_stream_t){ .ssrc = 0x47454E00u + i, .seq = (uint16_t)(1000 * i),
					    .payload_type = 96, .bytes = (uint8_t)opt.bytes };
		dest[i] = (struct sockaddr_in){ .sin_family = AF_INET,
						.sin_port = htons(opt.port + i), .sin_addr = opt.host };
		msg[i].msg_hdr = (struct msghdr){ .msg_name = &dest[i], .msg_namelen = sizeof(dest[i]),
						  .msg_iov = &iov[i], .msg_iovlen = 1 };
		iov[i].iov_base = data[i];
	}

	t0 = now_ns();
	while (!atomic_load(&stop)) {
		unsigned long long due = t0 + (unsigned long long)(tick * interval_ns), now;
		struct timespec ts = { .tv_sec = due / 1000000000ull, .tv_nsec = due % 1000000000ull };
		int n;

		while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
			;
		now = now_ns();
		if (now - due > late_max_ns)
			late_max_ns = now - due;
		if (now - due > interval_ns)
			late_ticks++;
		for (i = 0; i < opt.streams; i++) {
			double w = 2.0 * M_PI * 250.0 * (i + 1) / opt.rate;

			for (j = 0; j < opt.packet; j++)
				pcm[j] = (int32_t)lrint(0.25 * sin(w * (double)(k + j)) * 2147483648.0);
			iov[i].iov_len = rtp_build(&stream[i], data[i], 0x01000000u * i + k, pcm,
						   opt.packet);
		}
		n = sendmmsg(sock, msg, opt.streams, 0);
		if (n < 0)
			send_errors += opt.streams;
		else {
			sent += n;
			send_errors += opt.streams - n;
		}
		k += opt.packet;
		tick++;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	static struct received rx[MAX_STREAMS];
	struct epoll_event ev[MAX_STREAMS];
	unsigned long long t_end, t_start;
	pthread_t thread;
	unsigned i;
	int c, ep, sock[MAX_STREAMS], have_host = 0;

	while ((c = getopt(argc, argv, "d:n:u:i:U:k:r:b:e:t:h")) != -1) {
		switch (c) {
		case 'd': have_host = inet_pton(AF_INET, optarg, &opt.host) == 1; break;
		case 'n': opt.streams = atoi(optarg); break;
		case 'u': opt.port = atoi(optarg); break;
		case 'i': opt.rstreams = atoi(optarg); break;
		case 'U': opt.rport = atoi(optarg); break;
		case 'k': opt.packet = atoi(optarg); break;
		case 'r': opt.rate = atoi(optarg); break;
		case 'b': opt.bytes = atoi(optarg); break;
		case 'e': opt.ppm = atof(optarg); break;
		case 't': opt.seconds = atoi(optarg); break;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (!have_host || opt.streams > MAX_STREAMS || opt.rstreams > MAX_STREAMS ||
	    !opt.packet || opt.packet > MAX_SAMPLES || (opt.bytes != 2 && opt.bytes != 3)) {
		usage(stderr);
		return 2;
	}

	ep = epoll_create1(0);
	for (i = 0; i < opt.rstreams; i++) {
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(opt.rport + i),
					 .sin_addr.s_addr = htonl(INADDR_ANY) };
		struct epoll_event e = { .events = EPOLLIN, .data.u32 = i };

		sock[i] = socket(AF_INET, SOCK_DGRAM, 0);
		if (sock[i] < 0 || bind(sock[i], (struct sockaddr *)&a, sizeof(a)) ||
		    epoll_ctl(ep, EPOLL_CTL_ADD, sock[i], &e)) {
			fprintf(stderr, "ons-streamgen: port %u: %s\n", opt.rport + i, strerror(errno));
			return 1;
		}
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	if (pthread_create(&thread, NULL, sender, NULL))
		return 1;

	t_start = now_ns();
	t_end = t_start + opt.seconds * 1000000000ull;
	while (!atomic_load(&stop) && now_ns() < t_end) {
		int k, n = epoll_wait(ep, ev, MAX_STREAMS, 100);

		for (k = 0; k < n; k++) {
			struct received *r = &rx[ev[k].data.u32];
			uint8_t buf[1500];
			rtp_packet_t p;
			ssize_t len;

			while ((len = recv(sock[ev[k].data.u32], buf, sizeof(buf), MSG_DONTWAIT)) >= 0) {
				unsigned long long now = now_ns();

				if (!rtp_parse(buf, (uint32_t)len, &p))
					continue;
				if (r->started) {
					int16_t d = (int16_t)(p.seq - r->seq_next);

					if (d >= 0) {
						r->lost += (unsigned)d;
						r->seq_next = (uint16_t)(p.seq + 1);
					} else {
						r->reordered++;
					}
					if (now - r->last_ns > r->max_gap_ns)
						r->max_gap_ns = now - r->last_ns;
				} else {
					r->started = true;
					r->seq_next = (uint16_t)(p.seq + 1);
				}
				r->last_ns = now;
				r->packets++;
			}
		}
	}
	atomic_store(&stop, true);
	pthread_join(thread, NULL);

	printf("ons-streamgen: sent %llu packets (%u streams, %u samples, %+.1f ppm), errors %llu, "
	       "sender late %llu times, max %.1f us\n", sent, opt.streams, opt.packet, opt.ppm,
	       send_errors, late_ticks, late_max_ns / 1000.0);
	for (i = 0; i < opt.rstreams; i++)
		printf("received %-2u packets %lu lost %lu reordered %lu max gap %.2f ms\n", i,
		       rx[i].packets, rx[i].lost, rx[i].reordered, rx[i].max_gap_ns / 1e6);
	return 0;
}
