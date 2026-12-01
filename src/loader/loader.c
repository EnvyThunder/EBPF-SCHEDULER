// SPDX-License-Identifier: GPL-2.0
/*
 * Neural CPU Scheduler - userspace loader and bridge.
 *
 *  1. Loads scheduler.bpf.o (via the generated skeleton) and attaches the
 *     sched_ext ops. From this moment the kernel schedules with our policy.
 *  2. Reads per-burst telemetry from the ring buffer and aggregates it per
 *     PID over a fixed window (default 100 ms).
 *  3. Every window, sends the aggregated stats as one JSON line to the
 *     Python agent over a Unix socket, and applies "pid weight" lines it
 *     sends back by writing them into weight_map.
 *  4. On Ctrl+C (or if the kernel ejects the scheduler) it detaches, which
 *     reverts the system to the default Linux scheduler.
 *
 * If no agent is connected, the scheduler keeps running with whatever weights
 * are in the map (default: each task's nice weight).
 *
 * Usage:
 *   sudo ./build/neural_sched                 # bridge mode (agent connects)
 *   sudo ./build/neural_sched --dump          # print a live per-task table
 *   options: --window-ms N  --socket PATH  --top N
 */
#define _GNU_SOURCE /* accept4 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <getopt.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <linux/types.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "shared_defs.h"
#include "scheduler.skel.h"

#define AGG_SLOTS 4096 /* power of two */
#define MAX_TOP   256

struct agg {
	bool used;
	__u32 pid, tgid, weight;
	__u64 run_ns, wait_ns, max_wait_ns;
	__u32 bursts, voluntary;
	char comm[TASK_COMM_LEN_];
};

static struct agg table[AGG_SLOTS];
static __u64 dropped_aggs;

static volatile sig_atomic_t exiting;

static struct {
	int window_ms;
	int top;
	bool dump;
	const char *sock_path;
} cfg = {
	.window_ms = 100,
	.top = 64,
	.dump = false,
	.sock_path = "/tmp/neural_sched.sock",
};

static void on_signal(int sig)
{
	(void)sig;
	exiting = 1;
}

static __u64 now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (__u64)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static int libbpf_print(enum libbpf_print_level level, const char *fmt,
			va_list args)
{
	if (level == LIBBPF_DEBUG)
		return 0;
	return vfprintf(stderr, fmt, args);
}

/* ------------------------------------------------------------------------ */
/* Aggregation                                                               */
/* ------------------------------------------------------------------------ */

static struct agg *agg_slot(__u32 pid)
{
	__u32 h = (pid * 2654435761u) & (AGG_SLOTS - 1);

	for (int i = 0; i < AGG_SLOTS; i++) {
		struct agg *a = &table[(h + i) & (AGG_SLOTS - 1)];

		if (!a->used) {
			memset(a, 0, sizeof(*a));
			a->used = true;
			a->pid = pid;
			return a;
		}
		if (a->pid == pid)
			return a;
	}
	return NULL; /* table full for this window */
}

static int handle_event(void *ctx, void *data, size_t size)
{
	const struct telemetry_event *ev = data;
	struct agg *a;

	(void)ctx;
	if (size < sizeof(*ev) || ev->pid == 0)
		return 0;

	a = agg_slot(ev->pid);
	if (!a) {
		dropped_aggs++;
		return 0;
	}
	a->tgid = ev->tgid;
	a->weight = ev->weight;
	a->run_ns += ev->run_ns;
	a->wait_ns += ev->wait_ns;
	if (ev->wait_ns > a->max_wait_ns)
		a->max_wait_ns = ev->wait_ns;
	a->bursts++;
	a->voluntary += ev->voluntary;
	memcpy(a->comm, ev->comm, TASK_COMM_LEN_);
	a->comm[TASK_COMM_LEN_ - 1] = '\0';
	return 0;
}

static int cmp_activity(const void *x, const void *y)
{
	const struct agg *a = *(const struct agg *const *)x;
	const struct agg *b = *(const struct agg *const *)y;
	__u64 ka = a->run_ns + a->wait_ns, kb = b->run_ns + b->wait_ns;

	return ka < kb ? 1 : (ka > kb ? -1 : 0);
}

/* Collect active entries sorted by run+wait, return count (<= max). */
static int collect_top(struct agg **out, int max, __u64 *total_run)
{
	static struct agg *all[AGG_SLOTS];
	int n = 0;

	*total_run = 0;
	for (int i = 0; i < AGG_SLOTS; i++) {
		if (table[i].used) {
			all[n++] = &table[i];
			*total_run += table[i].run_ns;
		}
	}
	qsort(all, n, sizeof(all[0]), cmp_activity);
	if (n > max)
		n = max;
	memcpy(out, all, n * sizeof(all[0]));
	return n;
}

static void sanitize_comm(char *dst, const char *src)
{
	int i;

	for (i = 0; i < TASK_COMM_LEN_ - 1 && src[i]; i++) {
		char c = src[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			  (c >= '0' && c <= '9') || c == '-' || c == '_' ||
			  c == '.' || c == '/' || c == ':';
		dst[i] = ok ? c : '_';
	}
	dst[i] = '\0';
}

/* ------------------------------------------------------------------------ */
/* Unix socket bridge                                                        */
/* ------------------------------------------------------------------------ */

static int listen_fd = -1, client_fd = -1;
static char rx_buf[65536];
static size_t rx_len;

static int setup_socket(void)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };

	unlink(cfg.sock_path);
	listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (listen_fd < 0)
		return -errno;
	strncpy(addr.sun_path, cfg.sock_path, sizeof(addr.sun_path) - 1);
	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
		return -errno;
	/* the agent does not need root: it only talks to this socket */
	chmod(cfg.sock_path, 0666);
	if (listen(listen_fd, 1) < 0)
		return -errno;
	return 0;
}

static void drop_client(void)
{
	if (client_fd >= 0) {
		close(client_fd);
		client_fd = -1;
		rx_len = 0;
		fprintf(stderr, "[loader] agent disconnected (weights kept)\n");
	}
}

static void maybe_accept(void)
{
	int fd;

	if (client_fd >= 0 || listen_fd < 0)
		return;
	fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK);
	if (fd >= 0) {
		client_fd = fd;
		fprintf(stderr, "[loader] agent connected\n");
	}
}

static void apply_weight(int map_fd, __u32 pid, long weight)
{
	if (weight <= 0) { /* 0 = forget override, fall back to nice weight */
		bpf_map_delete_elem(map_fd, &pid);
		return;
	}
	if (weight < WEIGHT_MIN)
		weight = WEIGHT_MIN;
	if (weight > WEIGHT_MAX)
		weight = WEIGHT_MAX;
	__u32 w = (__u32)weight;
	bpf_map_update_elem(map_fd, &pid, &w, BPF_ANY);
}

/* Read "pid weight\n" lines from the agent and apply them. */
static void read_client(int map_fd)
{
	ssize_t n;

	if (client_fd < 0)
		return;
	for (;;) {
		if (rx_len >= sizeof(rx_buf) - 1)
			rx_len = 0; /* garbage / overlong line: reset */
		n = read(client_fd, rx_buf + rx_len, sizeof(rx_buf) - 1 - rx_len);
		if (n == 0) {
			drop_client();
			return;
		}
		if (n < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK)
				drop_client();
			break;
		}
		rx_len += n;
	}

	rx_buf[rx_len] = '\0';
	char *line = rx_buf, *nl;
	while ((nl = strchr(line, '\n'))) {
		unsigned long pid;
		long weight;

		*nl = '\0';
		if (sscanf(line, "%lu %ld", &pid, &weight) == 2 && pid > 0)
			apply_weight(map_fd, (__u32)pid, weight);
		line = nl + 1;
	}
	rx_len = strlen(line);
	memmove(rx_buf, line, rx_len);
}

static void send_window(struct agg **top, int n, __u64 total_run, int nr_cpus)
{
	static char buf[1 << 20];
	size_t off = 0;
	double window_ns = cfg.window_ms * 1e6;
	double util = total_run / (window_ns * nr_cpus);

	if (client_fd < 0)
		return;

	off += snprintf(buf + off, sizeof(buf) - off,
			"{\"window_ms\":%d,\"nr_cpus\":%d,\"cpu_util\":%.4f,\"tasks\":[",
			cfg.window_ms, nr_cpus, util > 1.0 ? 1.0 : util);
	for (int i = 0; i < n && off < sizeof(buf) - 512; i++) {
		char comm[TASK_COMM_LEN_];

		sanitize_comm(comm, top[i]->comm);
		off += snprintf(buf + off, sizeof(buf) - off,
				"%s{\"pid\":%u,\"tgid\":%u,\"comm\":\"%s\",\"run_ns\":%llu,"
				"\"wait_ns\":%llu,\"max_wait_ns\":%llu,\"bursts\":%u,"
				"\"voluntary\":%u,\"weight\":%u}",
				i ? "," : "", top[i]->pid, top[i]->tgid, comm,
				(unsigned long long)top[i]->run_ns,
				(unsigned long long)top[i]->wait_ns,
				(unsigned long long)top[i]->max_wait_ns,
				top[i]->bursts, top[i]->voluntary, top[i]->weight);
	}
	off += snprintf(buf + off, sizeof(buf) - off, "]}\n");

	/* best effort: if the agent is too slow to read, drop the window */
	size_t sent = 0;
	while (sent < off) {
		ssize_t w = write(client_fd, buf + sent, off - sent);
		if (w < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			drop_client();
			return;
		}
		sent += w;
	}
}

static void print_dump(struct agg **top, int n, __u64 total_run, int nr_cpus,
		       struct scheduler_bpf *skel)
{
	double window_ns = cfg.window_ms * 1e6;

	printf("\033[H\033[2J");
	printf("Neural scheduler | window %d ms | CPU util %.0f%% | ring drops %llu\n\n",
	       cfg.window_ms, 100.0 * total_run / (window_ns * nr_cpus),
	       (unsigned long long)skel->bss->nr_events_dropped);
	printf("%-8s %-16s %7s %9s %9s %10s %6s %6s\n", "PID", "COMM", "WEIGHT",
	       "CPU%", "AVG_WAIT", "MAX_WAIT", "BURSTS", "VOL%");
	for (int i = 0; i < n; i++) {
		struct agg *a = top[i];
		char comm[TASK_COMM_LEN_];

		sanitize_comm(comm, a->comm);
		printf("%-8u %-16s %7u %8.1f%% %7.2fms %8.2fms %6u %5.0f%%\n",
		       a->pid, comm, a->weight, 100.0 * a->run_ns / window_ns,
		       a->bursts ? a->wait_ns / 1e6 / a->bursts : 0.0,
		       a->max_wait_ns / 1e6, a->bursts,
		       a->bursts ? 100.0 * a->voluntary / a->bursts : 0.0);
	}
	fflush(stdout);
}

/* ------------------------------------------------------------------------ */

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [--dump] [--window-ms N] [--top N] [--socket PATH]\n",
		prog);
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "dump", no_argument, NULL, 'd' },
		{ "window-ms", required_argument, NULL, 'w' },
		{ "top", required_argument, NULL, 't' },
		{ "socket", required_argument, NULL, 's' },
		{ "help", no_argument, NULL, 'h' },
		{ 0 },
	};
	struct scheduler_bpf *skel = NULL;
	struct bpf_link *link = NULL;
	struct ring_buffer *rb = NULL;
	static struct agg *top[MAX_TOP];
	int opt, err = 0, map_fd, nr_cpus;
	bool window_set = false;

	while ((opt = getopt_long(argc, argv, "dw:t:s:h", opts, NULL)) != -1) {
		switch (opt) {
		case 'd': cfg.dump = true; break;
		case 'w': cfg.window_ms = atoi(optarg); window_set = true; break;
		case 't': cfg.top = atoi(optarg); break;
		case 's': cfg.sock_path = optarg; break;
		default: usage(argv[0]); return opt == 'h' ? 0 : 1;
		}
	}
	if (cfg.dump && !window_set)
		cfg.window_ms = 1000; /* readable refresh rate */
	if (cfg.window_ms < 10)
		cfg.window_ms = 10;
	if (cfg.top < 1 || cfg.top > MAX_TOP)
		cfg.top = cfg.dump ? 15 : 64;
	if (cfg.dump && cfg.top == 64)
		cfg.top = 15;

	nr_cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	libbpf_set_print(libbpf_print);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	if (access("/sys/kernel/sched_ext", F_OK) != 0) {
		fprintf(stderr, "[loader] /sys/kernel/sched_ext not found: this kernel "
				"has no sched_ext (need >= 6.12, CONFIG_SCHED_CLASS_EXT=y)\n");
		return 1;
	}

	skel = scheduler_bpf__open();
	if (!skel) {
		fprintf(stderr, "[loader] failed to open BPF skeleton\n");
		return 1;
	}
	err = scheduler_bpf__load(skel);
	if (err) {
		fprintf(stderr, "[loader] failed to load BPF program (verifier log above): %d\n", err);
		goto out;
	}

	link = bpf_map__attach_struct_ops(skel->maps.neural_ops);
	if (!link) {
		err = -errno;
		fprintf(stderr, "[loader] failed to attach sched_ext ops: %s\n"
				"         (is another sched_ext scheduler already running?)\n",
			strerror(-err));
		goto out;
	}
	fprintf(stderr, "[loader] neural scheduler attached on %d CPUs "
			"(check: cat /sys/kernel/sched_ext/root/ops)\n", nr_cpus);

	rb = ring_buffer__new(bpf_map__fd(skel->maps.telemetry_ringbuf),
			      handle_event, NULL, NULL);
	if (!rb) {
		err = -errno;
		fprintf(stderr, "[loader] failed to create ring buffer\n");
		goto out;
	}
	map_fd = bpf_map__fd(skel->maps.weight_map);

	if (!cfg.dump) {
		err = setup_socket();
		if (err) {
			fprintf(stderr, "[loader] socket %s: %s\n", cfg.sock_path,
				strerror(-err));
			goto out;
		}
		fprintf(stderr, "[loader] waiting for agent on %s (Ctrl+C to stop)\n",
			cfg.sock_path);
	}

	__u64 window_start = now_ns();
	while (!exiting) {
		err = ring_buffer__poll(rb, 10 /* ms */);
		if (err < 0 && err != -EINTR) {
			fprintf(stderr, "[loader] ring buffer poll error: %d\n", err);
			break;
		}
		err = 0;

		if (skel->bss->exit_kind) {
			fprintf(stderr, "[loader] kernel unloaded the scheduler\n");
			break;
		}

		maybe_accept();
		read_client(map_fd);

		if (now_ns() - window_start >= (__u64)cfg.window_ms * 1000000ULL) {
			__u64 total_run;
			int n = collect_top(top, cfg.top, &total_run);

			if (cfg.dump)
				print_dump(top, n, total_run, nr_cpus, skel);
			else
				send_window(top, n, total_run, nr_cpus);

			memset(table, 0, sizeof(table));
			window_start = now_ns();
		}
	}

out:
	bpf_link__destroy(link); /* detach: system reverts to default scheduler */
	if (skel && skel->bss && skel->bss->exit_kind)
		fprintf(stderr, "[loader] exit: kind=%d reason='%s' msg='%s'\n",
			skel->bss->exit_kind, skel->bss->exit_reason,
			skel->bss->exit_msg);
	ring_buffer__free(rb);
	scheduler_bpf__destroy(skel);
	if (client_fd >= 0)
		close(client_fd);
	if (listen_fd >= 0) {
		close(listen_fd);
		unlink(cfg.sock_path);
	}
	if (dropped_aggs)
		fprintf(stderr, "[loader] %llu events dropped (aggregation table full)\n",
			(unsigned long long)dropped_aggs);
	fprintf(stderr, "[loader] detached, back to the default Linux scheduler\n");
	return err ? 1 : 0;
}
