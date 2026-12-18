// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_DEVICE		"/dev/umts_ipc0"
#define RX_BUF_SIZE		(256 * 1024)
#define TIMEOUT_MS		30000

#define SIT_TYPE_REQUEST	0
#define SIT_TYPE_RESPONSE	1
#define SIT_REQ_HDR_LEN		12
#define SIT_RSP_STATE_LEN	16
#define SIT_OFF_TYPE		0
#define SIT_OFF_ID		2
#define SIT_OFF_LEN		4
#define SIT_OFF_TOKEN		6
#define SIT_OFF_ERROR		10
#define SIT_OFF_PAYLOAD		12

#define SIT_ID_GET_RADIO_STATE	0x0801
#define REQUEST_TOKEN		1

static uint8_t rx_buf[RX_BUF_SIZE];
static uint64_t t_sent;

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static unsigned long long elapsed_ms(void)
{
	return (unsigned long long)(now_ms() - t_sent);
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	put_le16(p, (uint16_t)v);
	put_le16(p + 2, (uint16_t)(v >> 16));
}

static void build_request(uint8_t *req)
{
	memset(req, 0, SIT_REQ_HDR_LEN);
	req[SIT_OFF_TYPE] = SIT_TYPE_REQUEST;
	put_le16(req + SIT_OFF_ID, SIT_ID_GET_RADIO_STATE);
	put_le16(req + SIT_OFF_LEN, SIT_REQ_HDR_LEN);
	put_le32(req + SIT_OFF_TOKEN, REQUEST_TOKEN);
}

static int send_request(int fd)
{
	uint8_t req[SIT_REQ_HDR_LEN];
	ssize_t n;

	build_request(req);
	n = write(fd, req, sizeof(req));
	if (n != (ssize_t)sizeof(req)) {
		fprintf(stderr, "write: %s\n", n < 0 ? strerror(errno) : "short");
		return -1;
	}
	t_sent = now_ms();
	printf("sent id 0x%04x token %u\n", SIT_ID_GET_RADIO_STATE, REQUEST_TOKEN);
	return 0;
}

static int is_our_response(const uint8_t *buf, size_t len)
{
	return len >= SIT_REQ_HDR_LEN && get_le16(buf + SIT_OFF_LEN) == len &&
	       buf[SIT_OFF_TYPE] == SIT_TYPE_RESPONSE &&
	       get_le16(buf + SIT_OFF_ID) == SIT_ID_GET_RADIO_STATE &&
	       get_le32(buf + SIT_OFF_TOKEN) == REQUEST_TOKEN;
}

static void print_other(const uint8_t *buf, size_t len)
{
	if (len < SIT_OFF_LEN) {
		printf("+%llums other len %zu\n", elapsed_ms(), len);
		return;
	}
	printf("+%llums other type %u id 0x%04x len %zu\n", elapsed_ms(),
	       buf[SIT_OFF_TYPE], get_le16(buf + SIT_OFF_ID), len);
}

static void print_response(const uint8_t *buf, size_t len)
{
	printf("+%llums response len %zu error %u", elapsed_ms(), len, buf[SIT_OFF_ERROR]);
	if (len >= SIT_RSP_STATE_LEN)
		printf(" state %u", get_le32(buf + SIT_OFF_PAYLOAD));
	printf("\n");
}

static int read_one(int fd)
{
	ssize_t n = read(fd, rx_buf, sizeof(rx_buf));

	if (n < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return 0;
		fprintf(stderr, "read: %s\n", strerror(errno));
		return -1;
	}
	if (!is_our_response(rx_buf, (size_t)n)) {
		print_other(rx_buf, (size_t)n);
		return 0;
	}
	print_response(rx_buf, (size_t)n);
	return 1;
}

static int wait_response(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint64_t deadline = now_ms() + TIMEOUT_MS;

	while (now_ms() < deadline) {
		int r = poll(&pfd, 1, (int)(deadline - now_ms()));

		if (r < 0 && errno != EINTR) {
			perror("poll");
			return -1;
		}
		if (pfd.revents & POLLHUP) {
			fprintf(stderr, "hangup\n");
			return -1;
		}
		if (r > 0) {
			int got = read_one(fd);

			if (got)
				return got < 0 ? -1 : 0;
		}
	}
	fprintf(stderr, "no response in %u ms\n", TIMEOUT_MS);
	return -1;
}

int main(int argc, char **argv)
{
	const char *path = argc > 1 ? argv[1] : DEFAULT_DEVICE;
	int fd;
	int ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return 1;
	}
	ret = send_request(fd) || wait_response(fd);
	close(fd);
	return ret ? 1 : 0;
}
