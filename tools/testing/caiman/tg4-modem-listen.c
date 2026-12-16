// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_CHANNELS		16
#define RX_BUF_SIZE		(256 * 1024)
#define LEN_FIELD_OFFSETS	4
#define POLL_MS			1000
#define HANGUP_BACKOFF_MS	1000
#define SIT_CHANNEL_PREFIX	"umts_ipc"
#define SIT_HDR_LEN		8
#define SIT_LEN_OFFSET		4

struct channel {
	const char *name;
	int fd;
	int hung;
	uint32_t msgs;
	uint64_t bytes;
};

static const char *const default_channels[] = {
	"umts_ipc0", "umts_ipc1",
	"oem_ipc0", "oem_ipc1", "oem_ipc2", "oem_ipc3",
	"oem_ipc4", "oem_ipc5", "oem_ipc6", "oem_ipc7",
};

static uint8_t rx_buf[RX_BUF_SIZE];
static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(uint32_t ms)
{
	struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };

	nanosleep(&ts, NULL);
}

static int open_channel(struct channel *ch, const char *name)
{
	char path[256];

	if (snprintf(path, sizeof(path), "/dev/%s", name) >= (int)sizeof(path)) {
		fprintf(stderr, "%s: name too long\n", name);
		return -1;
	}
	ch->fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (ch->fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return -1;
	}
	ch->name = name;
	return 0;
}

static int open_channels(struct channel *chs, const char *const *names, int count)
{
	int opened = 0;
	int i;

	for (i = 0; i < count && opened < MAX_CHANNELS; i++)
		if (!open_channel(&chs[opened], names[i]))
			opened++;
	return opened;
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static void print_len_fields(const uint8_t *buf, size_t len)
{
	int found = 0;
	int i;

	for (i = 0; i < LEN_FIELD_OFFSETS; i++) {
		size_t off = (size_t)i * 2;

		if (off + 2 <= len && get_le16(buf + off) == len) {
			printf(" @%zu", off);
			found = 1;
		}
	}
	if (!found)
		printf(" -");
}

static int is_sit_channel(const char *name)
{
	const char *base = strrchr(name, '/');

	base = base ? base + 1 : name;
	return !strncmp(base, SIT_CHANNEL_PREFIX, strlen(SIT_CHANNEL_PREFIX));
}

static void print_sit_header(const struct channel *ch, const uint8_t *buf, size_t len)
{
	int i;

	if (!is_sit_channel(ch->name) || len < SIT_HDR_LEN ||
	    get_le16(buf + SIT_LEN_OFFSET) != len)
		return;
	printf(" hdr");
	for (i = 0; i < SIT_HDR_LEN; i++)
		printf(" %02x", buf[i]);
}

static void log_message(const struct channel *ch, uint64_t t, size_t len)
{
	printf("%6llu.%03llu %-9s len %6zu lenfield",
	       (unsigned long long)(t / 1000), (unsigned long long)(t % 1000),
	       ch->name, len);
	print_len_fields(rx_buf, len);
	print_sit_header(ch, rx_buf, len);
	if (len == sizeof(rx_buf))
		printf(" truncated");
	printf("\n");
}

static int drain(struct channel *ch, uint64_t t0)
{
	ssize_t n = read(ch->fd, rx_buf, sizeof(rx_buf));

	if (n < 0)
		return errno == EAGAIN ? 0 : -1;
	if (n == 0)
		return 0;
	ch->msgs++;
	ch->bytes += (uint64_t)n;
	log_message(ch, now_ms() - t0, (size_t)n);
	return 0;
}

static int mark_hangup(struct channel *ch, uint64_t t0, int hung)
{
	uint64_t t = now_ms() - t0;

	if (ch->hung == hung)
		return hung;
	ch->hung = hung;
	printf("%6llu.%03llu %-9s %s\n",
	       (unsigned long long)(t / 1000), (unsigned long long)(t % 1000),
	       ch->name, hung ? "hangup" : "back");
	return hung;
}

static int service(struct channel *ch, short revents, uint64_t t0)
{
	if (revents & POLLHUP)
		return mark_hangup(ch, t0, 1);
	mark_hangup(ch, t0, 0);
	if ((revents & POLLIN) && drain(ch, t0) < 0) {
		fprintf(stderr, "%s: read: %s\n", ch->name, strerror(errno));
		return -1;
	}
	return 0;
}

static int listen_loop(struct channel *chs, int count, uint32_t seconds)
{
	struct pollfd pfd[MAX_CHANNELS];
	uint64_t t0 = now_ms();
	int i;

	for (i = 0; i < count; i++) {
		pfd[i].fd = chs[i].fd;
		pfd[i].events = POLLIN;
	}

	while (!stop && (!seconds || now_ms() - t0 < (uint64_t)seconds * 1000)) {
		int hung = 0;
		int r = poll(pfd, (nfds_t)count, POLL_MS);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			return -1;
		}
		for (i = 0; i < count; i++) {
			int s = service(&chs[i], pfd[i].revents, t0);

			if (s < 0)
				return -1;
			hung |= s;
		}
		if (hung)
			sleep_ms(HANGUP_BACKOFF_MS);
	}
	return 0;
}

static void print_summary(const struct channel *chs, int count)
{
	int i;

	for (i = 0; i < count; i++)
		printf("summary %-9s msgs %6u bytes %10llu\n",
		       chs[i].name, chs[i].msgs, (unsigned long long)chs[i].bytes);
}

static void install_signals(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
}

int main(int argc, char **argv)
{
	struct channel chs[MAX_CHANNELS];
	const char *const *names = default_channels;
	int nnames = (int)(sizeof(default_channels) / sizeof(default_channels[0]));
	uint32_t seconds;
	int count;
	int ret;

	if (argc < 2) {
		fprintf(stderr, "usage: %s SECONDS [CHANNEL...]\n", argv[0]);
		return 2;
	}
	seconds = (uint32_t)strtoul(argv[1], NULL, 10);
	if (argc > 2) {
		names = (const char *const *)&argv[2];
		nnames = argc - 2;
	}

	memset(chs, 0, sizeof(chs));
	count = open_channels(chs, names, nnames);
	if (!count) {
		fprintf(stderr, "no channel could be opened\n");
		return 1;
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	install_signals();
	printf("listening on %d channel(s) for %us (0 = until interrupted)\n", count, seconds);
	ret = listen_loop(chs, count, seconds);
	print_summary(chs, count);
	return ret ? 1 : 0;
}
