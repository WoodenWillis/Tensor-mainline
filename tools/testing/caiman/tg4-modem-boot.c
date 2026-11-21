// SPDX-License-Identifier: GPL-2.0-only
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define IOCTL_MAGIC			'o'
#define IOCTL_POWER_ON			_IO(IOCTL_MAGIC, 0x19)
#define IOCTL_POWER_RESET		_IOW(IOCTL_MAGIC, 0x21, struct boot_mode)
#define IOCTL_HANDOVER_BLOCK_INFO	_IO(IOCTL_MAGIC, 0x57)

#define CPID_LEN			15
#define CPSIG_LEN			64
#define HANDOVER_VERSION		1
#define DT_CHOSEN			"/sys/firmware/devicetree/base/chosen/"
#define IOCTL_START_CP_BOOTLOADER	_IOW(IOCTL_MAGIC, 0x22, struct boot_mode)
#define IOCTL_COMPLETE_NORMAL_BOOTUP	_IO(IOCTL_MAGIC, 0x23)
#define IOCTL_GET_CP_STATUS		_IO(IOCTL_MAGIC, 0x27)
#define IOCTL_LOAD_CP_IMAGE		_IOW(IOCTL_MAGIC, 0x40, struct cp_image)
#define IOCTL_GET_CP_BOOTLOG		_IO(IOCTL_MAGIC, 0x47)
#define IOCTL_CLR_CP_BOOTLOG		_IO(IOCTL_MAGIC, 0x48)

#define CP_BOOT_MODE_NORMAL_BL1		32
#define CP_BOOT_MODE_NORMAL_BOOTLOADER	33
#define CP_BOOT_MODE_DUMP		1
#define CP_BOOT_MODE_DUMP_BL1		34
#define CP_BOOT_MODE_DUMP_BOOTLOADER	35

#define STATE_CRASH_EXIT		2

#define BOOT_BL1_SIZE			0xb400
#define BOOT_BOOTLOADER_SIZE		0x16800

#define TOC_MAX_ENTRIES			16
#define TOC_STAGE			1
#define FIRST_SECTION_STAGE		2

#define DL_FRAME_DATA			0xc000
#define DL_FRAME_LEN_EXTRA		8
#define DL_RESP_TIMEOUT_MS		5000

#define UDL_STAGE_START			0xa100
#define UDL_STAGE_START_ACK		0xc100
#define UDL_FRAME			0xa10b
#define UDL_FRAME_ACK			0xc10b
#define UDL_STAGE_DONE			0xa10d
#define UDL_STAGE_DONE_ACK		0xc10d
#define UDL_STAGE_DONE_MASK		0x5ef0
#define UDL_STAGE_DONE_ACK_MASK		0x3ef0
#define UDL_CRC				0xa301
#define UDL_CRC_ACK			0xc300
#define UDL_FINISH			0xa400
#define UDL_FINISH_ACK			0xc400

#define UDL_DUMP_READY			0xa00d
#define UDL_DUMP_READY_ACK		0xc00d
#define UDL_DUMP_INFO			0xa200
#define UDL_DUMP_INFO_ACK		0xc200
#define DUMP_INFO_MAX			0x208
#define DUMP_POLL_MS			2000
#define DUMP_POLL_TRIES			15
#define DUMP_HUP_RETRY_US		200000

#define STATUS_WATCH_SECONDS		30

struct boot_mode {
	int32_t idx;
};

struct cp_image {
	uint64_t binary;
	uint32_t size;
	uint32_t m_offset;
	uint32_t b_offset;
	uint32_t mode;
	uint32_t len;
} __attribute__((packed));

struct toc_entry {
	char name[12];
	uint32_t file_offset;
	uint32_t load_addr;
	uint32_t size;
	uint32_t crc;
	uint32_t id;
};

struct dl_frame_header {
	uint16_t cmd;
	uint16_t len;
	uint32_t total;
	uint32_t offset;
} __attribute__((packed));

struct crc_message {
	uint32_t cmd;
	uint32_t crc;
};

struct t_handover_block_info {
	uint32_t version;
	uint32_t project_id;
	uint32_t revision;
	uint32_t major_id;
	uint32_t minor_id;
	uint32_t modem_sku;
	uint32_t modem_hw;
	uint32_t cpinfo0;
	uint32_t cpinfo1;
	uint32_t cpinfo2;
	uint32_t rf_sub;
	uint32_t rf_config;
	uint32_t reserved[4];
	char cpid[2][CPID_LEN + 1];
	char cpsig[CPSIG_LEN + 1];
} __attribute__((packed));

struct handover_field {
	const char *dt_name;
	size_t offset;
};

static const struct handover_field handover_fields[] = {
	{ "platform", offsetof(struct t_handover_block_info, project_id) },
	{ "major", offsetof(struct t_handover_block_info, major_id) },
	{ "minor", offsetof(struct t_handover_block_info, minor_id) },
	{ "modem_sku", offsetof(struct t_handover_block_info, modem_sku) },
	{ "modem_hw", offsetof(struct t_handover_block_info, modem_hw) },
	{ "rf_sub", offsetof(struct t_handover_block_info, rf_sub) },
	{ "rfid", offsetof(struct t_handover_block_info, rf_config) },
	{ "product", offsetof(struct t_handover_block_info, reserved[0]) },
	{ "stage", offsetof(struct t_handover_block_info, reserved[1]) },
	{ "variant", offsetof(struct t_handover_block_info, reserved[2]) },
};

struct blob {
	const uint8_t *data;
	size_t size;
};

struct images {
	struct blob modem;
	struct blob nv_normal;
	struct blob nv_protected;
	struct blob replay;
	struct blob rf_cfg;
};

static uint8_t frame[sizeof(struct dl_frame_header) + DL_FRAME_DATA];

static int is_section(const struct toc_entry *e, const char *name)
{
	return !strncmp(e->name, name, sizeof(e->name));
}

static const struct toc_entry *toc_of(const struct images *im)
{
	return (const struct toc_entry *)im->modem.data;
}

static const struct toc_entry *find_section(const struct images *im, const char *name)
{
	const struct toc_entry *e = toc_of(im);
	int i;

	for (i = 0; i < TOC_MAX_ENTRIES && e[i].name[0]; i++)
		if (is_section(&e[i], name))
			return &e[i];

	return NULL;
}

static int stage_count(const struct images *im)
{
	const struct toc_entry *e = toc_of(im);
	int count = e[0].id;
	int i;

	if (count < FIRST_SECTION_STAGE || count >= TOC_MAX_ENTRIES)
		return -1;

	for (i = 1; i <= count; i++)
		if (is_section(&e[i], "REPLAY") && e[i].id == e[i - 1].id)
			return count + 1;

	return count;
}

static const struct blob *section_source(const struct images *im, const struct toc_entry *e)
{
	if (is_section(e, "NV_NORM"))
		return &im->nv_normal;
	if (is_section(e, "NV_PROT"))
		return &im->nv_protected;
	if (is_section(e, "REPLAY"))
		return &im->replay;
	if (is_section(e, "RF_CFG"))
		return &im->rf_cfg;

	return &im->modem;
}

static int do_ioctl(int fd, unsigned long cmd, void *arg, const char *what)
{
	int ret = ioctl(fd, cmd, arg);

	printf("%-34s -> %d%s%s\n", what, ret, ret < 0 ? " " : "",
	       ret < 0 ? strerror(errno) : "");

	return ret;
}

static int map_file(const char *path, struct blob *b)
{
	struct stat st;
	void *p;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0 || fstat(fd, &st) < 0) {
		perror(path);
		return -1;
	}

	p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		perror(path);
		return -1;
	}

	b->data = p;
	b->size = st.st_size;

	return 0;
}

static int check_images(const struct images *im, int stages)
{
	const struct toc_entry *boot = find_section(im, "BOOT");
	const struct toc_entry *e = toc_of(im);
	const struct blob *src;
	int i;

	if (!boot || boot->size != BOOT_BL1_SIZE + BOOT_BOOTLOADER_SIZE) {
		fprintf(stderr, "BOOT section missing or wrong size\n");
		return -1;
	}

	for (i = 1; i < stages; i++) {
		src = section_source(im, &e[i]);
		if ((uint64_t)e[i].file_offset + e[i].size > src->size) {
			fprintf(stderr, "%.12s needs 0x%x bytes at 0x%x, its file has 0x%zx\n",
				e[i].name, e[i].size, e[i].file_offset, src->size);
			return -1;
		}
	}

	return 0;
}

static int load_range(int fd, const struct blob *b, const char *name,
		      uint32_t offset, uint32_t size)
{
	struct cp_image img;
	char what[48];

	memset(&img, 0, sizeof(img));
	img.binary = (uintptr_t)(b->data + offset);
	img.size = size;
	img.len = size;
	snprintf(what, sizeof(what), "IOCTL_LOAD_CP_IMAGE(%s)", name);

	return do_ioctl(fd, IOCTL_LOAD_CP_IMAGE, &img, what);
}

static int start_boot(int fd, int mode, const char *what)
{
	struct boot_mode bm = { .idx = mode };

	return do_ioctl(fd, IOCTL_START_CP_BOOTLOADER, &bm, what);
}

static ssize_t read_dt_prop(const char *prop, void *buf, size_t len)
{
	char path[128];
	ssize_t n;
	int fd;

	snprintf(path, sizeof(path), DT_CHOSEN "%s", prop);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len);
	close(fd);

	return n;
}

static int fill_handover_plat(struct t_handover_block_info *info)
{
	char prop[64];
	uint32_t val;
	size_t i;

	for (i = 0; i < sizeof(handover_fields) / sizeof(handover_fields[0]); i++) {
		snprintf(prop, sizeof(prop), "plat/%s", handover_fields[i].dt_name);
		if (read_dt_prop(prop, &val, sizeof(val)) != sizeof(val)) {
			fprintf(stderr, "missing DT property chosen/%s\n", prop);
			return -1;
		}
		val = ntohl(val);
		memcpy((uint8_t *)info + handover_fields[i].offset, &val, sizeof(val));
		printf("handover %-10s %u\n", handover_fields[i].dt_name, val);
	}

	return 0;
}

static void fill_handover_cpid(char *cpid, const char *prop)
{
	printf("handover %s %s\n", prop,
	       read_dt_prop(prop, cpid, CPID_LEN + 1) > 0 ? "present" : "missing");
}

static int send_handover_block(int fd)
{
	struct t_handover_block_info info;

	memset(&info, 0, sizeof(info));
	info.version = HANDOVER_VERSION;
	if (fill_handover_plat(&info) < 0)
		return -1;
	fill_handover_cpid(info.cpid[0], "config/imei1");
	fill_handover_cpid(info.cpid[1], "config/imei2");

	return do_ioctl(fd, IOCTL_HANDOVER_BLOCK_INFO, &info, "IOCTL_HANDOVER_BLOCK_INFO");
}

static int start_bootloader(int fd, const struct images *im)
{
	const struct toc_entry *boot = find_section(im, "BOOT");

	if (send_handover_block(fd) < 0)
		return -1;

	if (do_ioctl(fd, IOCTL_POWER_ON, NULL, "IOCTL_POWER_ON") < 0)
		return -1;

	if (load_range(fd, &im->modem, "BOOT BL1", boot->file_offset, BOOT_BL1_SIZE) < 0 ||
	    start_boot(fd, CP_BOOT_MODE_NORMAL_BL1, "START_CP_BOOTLOADER(BL1)") < 0)
		return -1;

	if (load_range(fd, &im->modem, "BOOT bootloader", boot->file_offset + BOOT_BL1_SIZE,
		       BOOT_BOOTLOADER_SIZE) < 0 ||
	    start_boot(fd, CP_BOOT_MODE_NORMAL_BOOTLOADER, "START_CP_BOOTLOADER(BOOTLOADER)") < 0)
		return -1;

	return 0;
}

static int wait_response(int fd, uint32_t expected)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint32_t got = 0;
	int ret;

	ret = poll(&pfd, 1, DL_RESP_TIMEOUT_MS);
	if (ret <= 0) {
		fprintf(stderr, "no response, expected 0x%x (%s)\n", expected,
			ret ? strerror(errno) : "timeout");
		return -1;
	}

	if (read(fd, &got, sizeof(got)) != sizeof(got) || got != expected) {
		fprintf(stderr, "bad response 0x%x, expected 0x%x\n", got, expected);
		return -1;
	}

	return 0;
}

static int request(int fd, uint32_t cmd, uint32_t expected)
{
	if (write(fd, &cmd, sizeof(cmd)) != sizeof(cmd)) {
		fprintf(stderr, "write 0x%x failed: %s\n", cmd, strerror(errno));
		return -1;
	}

	return wait_response(fd, expected);
}

static int send_frame(int fd, uint32_t stage, const uint8_t *data, uint32_t total,
		      uint32_t offset, uint32_t chunk)
{
	struct dl_frame_header *h = (struct dl_frame_header *)frame;
	size_t len = sizeof(*h) + chunk;

	h->cmd = UDL_FRAME | (stage << 4);
	h->len = chunk + DL_FRAME_LEN_EXTRA;
	h->total = total;
	h->offset = offset;
	memcpy(frame + sizeof(*h), data + offset, chunk);

	if (write(fd, frame, len) != (ssize_t)len) {
		fprintf(stderr, "frame write failed at 0x%x: %s\n", offset, strerror(errno));
		return -1;
	}

	return wait_response(fd, UDL_FRAME_ACK | (stage << 4));
}

static int send_bin(int fd, uint32_t stage, const uint8_t *data, uint32_t size)
{
	uint32_t offset, chunk;

	for (offset = 0; offset < size; offset += chunk) {
		chunk = size - offset < DL_FRAME_DATA ? size - offset : DL_FRAME_DATA;
		if (send_frame(fd, stage, data, size, offset, chunk) < 0)
			return -1;
	}

	return 0;
}

static int send_crc(int fd, uint32_t stage, uint32_t crc)
{
	struct crc_message msg = { .cmd = UDL_CRC | (stage << 4), .crc = crc };

	if (write(fd, &msg, sizeof(msg)) != sizeof(msg)) {
		fprintf(stderr, "crc write failed: %s\n", strerror(errno));
		return -1;
	}

	return wait_response(fd, UDL_CRC_ACK | (stage << 4));
}

static int stage_done(int fd, uint32_t stage)
{
	uint32_t s = stage << 4;

	return request(fd, (s & UDL_STAGE_DONE_MASK) | UDL_STAGE_DONE,
		       (s & UDL_STAGE_DONE_ACK_MASK) | UDL_STAGE_DONE_ACK);
}

static int send_stage(int fd, uint32_t stage, const struct blob *src,
		      const struct toc_entry *e)
{
	printf("stage %2u %-8.12s 0x%08x bytes\n", stage, e->name, e->size);

	if (request(fd, UDL_STAGE_START | (stage << 4), UDL_STAGE_START_ACK | (stage << 4)) < 0)
		return -1;
	if (send_bin(fd, stage, src->data + e->file_offset, e->size) < 0)
		return -1;
	if (is_section(e, "MAIN") && send_crc(fd, stage, e->crc) < 0)
		return -1;

	return stage_done(fd, stage);
}

static int download_images(int fd, const struct images *im, int stages)
{
	const struct toc_entry *e = toc_of(im);
	int i;

	if (send_stage(fd, TOC_STAGE, &im->modem, &e[0]) < 0)
		return -1;

	for (i = FIRST_SECTION_STAGE; i < stages; i++)
		if (send_stage(fd, i, section_source(im, &e[i]), &e[i]) < 0)
			return -1;

	return request(fd, UDL_FINISH, UDL_FINISH_ACK);
}

static int complete_boot(int fd)
{
	int ret = do_ioctl(fd, IOCTL_COMPLETE_NORMAL_BOOTUP, NULL, "COMPLETE_NORMAL_BOOTUP");

	ioctl(fd, ret < 0 ? IOCTL_GET_CP_BOOTLOG : IOCTL_CLR_CP_BOOTLOG, NULL);

	return ret;
}

static int wait_readable(int fd)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int i;

	for (i = 0; i < DUMP_POLL_TRIES; i++) {
		pfd.revents = 0;
		if (poll(&pfd, 1, DUMP_POLL_MS) < 0)
			return -1;
		if (pfd.revents & POLLIN)
			return 0;
		if (pfd.revents & POLLHUP)
			usleep(DUMP_HUP_RETRY_US);
	}

	fprintf(stderr, "no crash info from the CP\n");

	return -1;
}

static int start_dump_bootloader(int fd, const struct images *im)
{
	const struct toc_entry *boot = find_section(im, "BOOT");
	struct boot_mode reset = { .idx = CP_BOOT_MODE_DUMP };

	if (do_ioctl(fd, IOCTL_POWER_RESET, &reset, "IOCTL_POWER_RESET(DUMP)") < 0)
		return -1;

	if (load_range(fd, &im->modem, "BOOT BL1", boot->file_offset, BOOT_BL1_SIZE) < 0 ||
	    start_boot(fd, CP_BOOT_MODE_DUMP_BL1, "START_CP_BOOTLOADER(DUMP BL1)") < 0)
		return -1;

	if (load_range(fd, &im->modem, "BOOT bootloader", boot->file_offset + BOOT_BL1_SIZE,
		       BOOT_BOOTLOADER_SIZE) < 0 ||
	    start_boot(fd, CP_BOOT_MODE_DUMP_BOOTLOADER, "START_CP_BOOTLOADER(DUMP)") < 0)
		return -1;

	return 0;
}

static void print_crash_info(const uint8_t *info, int len)
{
	int i;

	printf("=== CP CRASH INFO ===\n");
	for (i = 0; i < len && info[i]; i++)
		putchar(info[i] >= 0x20 && info[i] < 0x7f ? info[i] : '.');
	printf("\n=== end of crash info (%d bytes) ===\n", len);
}

static int read_crash_info(int fd)
{
	static uint8_t info[DUMP_INFO_MAX];
	uint32_t cmd = UDL_DUMP_READY;
	uint16_t header[2];
	int len;

	if (write(fd, &cmd, sizeof(cmd)) != sizeof(cmd) || wait_readable(fd) < 0 ||
	    read(fd, &cmd, sizeof(cmd)) != sizeof(cmd) || cmd != UDL_DUMP_READY_ACK) {
		fprintf(stderr, "dump READY failed, got 0x%x\n", cmd);
		return -1;
	}

	cmd = UDL_DUMP_INFO;
	if (write(fd, &cmd, sizeof(cmd)) != sizeof(cmd) || wait_readable(fd) < 0 ||
	    read(fd, header, sizeof(header)) != sizeof(header) ||
	    header[0] != UDL_DUMP_INFO_ACK || header[1] > DUMP_INFO_MAX) {
		fprintf(stderr, "bad crash info header 0x%x len 0x%x\n", header[0], header[1]);
		return -1;
	}

	len = read(fd, info, header[1]);
	if (len < 0) {
		perror("crash info");
		return -1;
	}
	print_crash_info(info, len);

	return 0;
}

static void watch_status(int fd, const struct images *im)
{
	int last = -1000;
	int i, status;

	for (i = 0; i < STATUS_WATCH_SECONDS; i++) {
		status = ioctl(fd, IOCTL_GET_CP_STATUS, NULL);
		if (status != last)
			printf("t=%2ds CP status %d\n", i, status);
		last = status;
		if (status == STATE_CRASH_EXIT) {
			if (!start_dump_bootloader(fd, im))
				read_crash_info(fd);
			return;
		}
		sleep(1);
	}
}

static int load_all(char **argv, struct images *im)
{
	if (map_file(argv[1], &im->modem) < 0 || map_file(argv[2], &im->nv_normal) < 0 ||
	    map_file(argv[3], &im->nv_protected) < 0 || map_file(argv[4], &im->replay) < 0 ||
	    map_file(argv[5], &im->rf_cfg) < 0)
		return -1;

	if (im->modem.size < TOC_MAX_ENTRIES * sizeof(struct toc_entry) ||
	    strncmp(toc_of(im)->name, "TOC", sizeof(toc_of(im)->name))) {
		fprintf(stderr, "%s has no TOC\n", argv[1]);
		return -1;
	}

	return 0;
}

int main(int argc, char **argv)
{
	struct images im;
	int stages, fd;

	setvbuf(stdout, NULL, _IOLBF, 0);

	if (argc != 6) {
		fprintf(stderr, "usage: %s <modem.bin> <nv_normal.bin> <nv_protected.bin> "
			"<replay_region.bin> <rf_cfg.bin>\n", argv[0]);
		return 2;
	}

	if (load_all(argv, &im) < 0)
		return 1;

	stages = stage_count(&im);
	if (stages < 0 || check_images(&im, stages) < 0)
		return 1;

	fd = open("/dev/umts_boot0", O_RDWR);
	if (fd < 0) {
		perror("/dev/umts_boot0");
		return 1;
	}

	if (start_bootloader(fd, &im) < 0 || download_images(fd, &im, stages) < 0 ||
	    complete_boot(fd) < 0) {
		printf("=== BOOT FAILED ===\n");
		close(fd);
		return 1;
	}

	printf("=== all images sent, bootup complete ===\n");
	watch_status(fd, &im);
	close(fd);

	return 0;
}
