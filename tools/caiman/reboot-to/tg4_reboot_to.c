// SPDX-License-Identifier: GPL-2.0-only
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/bsg.h>
#include <linux/i2c-dev.h>
#include <scsi/scsi_bsg_ufs.h>
#include <scsi/sg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define DEVINFO_PATH		"/dev/disk/by-partlabel/devinfo"
#define DEVINFO_MAGIC		0x49564544
#define DEVINFO_VERSION_AB	0x00030003
#define DEVINFO_AB_OFFSET	48
#define AB_MAX_RETRY_COUNT	3
#define AB_UNBOOTABLE		0x01
#define AB_SUCCESSFUL		0x02
#define AB_ACTIVE		0x04
#define AB_FASTBOOT_OK		0x08

#define UFS_BSG_PATH		"/dev/bsg/ufs-bsg0"
#define BOOT_LUN_GLOB		"/sys/devices/platform/*ufs*/attributes/boot_lun_enabled"
#define UPIU_QUERY_REQ		0x16
#define QUERY_FUNC_WRITE	0x81
#define QUERY_WRITE_ATTR	0x04
#define QUERY_ATTR_BOOT_LU_EN	0x00

#define I2C_PATH		"/dev/i2c-0"
#define MAX77779_SP		0x60
#define MAX77779_SP_PAGE_CTRL	0x70
#define MAX77779_SP_RSBM	0x80
#define REBOOT_MODE_BOOTLOADER	0xfc
#define RSBM_VALID		0x80

struct ab_slot {
	uint8_t retry_count;
	uint8_t flags;
	uint8_t unused[2];
};

struct devinfo_head {
	uint32_t magic;
	uint16_t ver_major;
	uint16_t ver_minor;
	uint8_t unused[DEVINFO_AB_OFFSET - 8];
	struct ab_slot slots[2];
};

static int fail(const char *what)
{
	fprintf(stderr, "reboot-to: %s: %s\n", what, strerror(errno));
	return -1;
}

static int refuse(const char *why)
{
	fprintf(stderr, "reboot-to: %s\n", why);
	return -1;
}

static int devinfo_valid(const struct devinfo_head *d)
{
	uint32_t version = (uint32_t)le16toh(d->ver_major) << 16 |
			   le16toh(d->ver_minor);

	return le32toh(d->magic) == DEVINFO_MAGIC && version >= DEVINFO_VERSION_AB;
}

static void activate_slot(struct ab_slot slots[2], int slot)
{
	slots[!slot].flags &= ~AB_ACTIVE;
	slots[slot].flags &= ~(AB_UNBOOTABLE | AB_SUCCESSFUL | AB_FASTBOOT_OK);
	slots[slot].flags |= AB_ACTIVE;
	slots[slot].retry_count = AB_MAX_RETRY_COUNT;
}

static int write_slots(int fd, const struct ab_slot slots[2])
{
	size_t len = 2 * sizeof(*slots);

	if (pwrite(fd, slots, len, DEVINFO_AB_OFFSET) != (ssize_t)len || fsync(fd))
		return fail("write devinfo");
	return 0;
}

static int read_boot_lun(void)
{
	unsigned int lun = 0;
	glob_t g;
	FILE *f;

	if (glob(BOOT_LUN_GLOB, 0, NULL, &g) || g.gl_pathc != 1)
		return refuse("no boot_lun_enabled attribute");
	f = fopen(g.gl_pathv[0], "r");
	globfree(&g);
	if (!f)
		return fail("open boot_lun_enabled");
	if (fscanf(f, "%x", &lun) != 1)
		lun = 0;
	fclose(f);
	return lun;
}

static void fill_boot_lun_request(struct ufs_bsg_request *req, int lun)
{
	memset(req, 0, sizeof(*req));
	req->msgcode = UPIU_QUERY_REQ;
	req->upiu_req.header.transaction_code = UPIU_QUERY_REQ;
	req->upiu_req.header.query_function = QUERY_FUNC_WRITE;
	req->upiu_req.qr.opcode = QUERY_WRITE_ATTR;
	req->upiu_req.qr.idn = QUERY_ATTR_BOOT_LU_EN;
	req->upiu_req.qr.value = htobe32(lun);
}

static int write_boot_lun(int bsg, int lun)
{
	struct ufs_bsg_request req;
	struct ufs_bsg_reply rsp = { 0 };
	struct sg_io_v4 io = {
		.guard = 'Q',
		.protocol = BSG_PROTOCOL_SCSI,
		.subprotocol = BSG_SUB_PROTOCOL_SCSI_TRANSPORT,
		.request_len = sizeof(req),
		.request = (uintptr_t)&req,
		.max_response_len = sizeof(rsp),
		.response = (uintptr_t)&rsp,
	};

	fill_boot_lun_request(&req, lun);
	if (ioctl(bsg, SG_IO, &io))
		return fail("write bBootLunEn");
	if (rsp.result || read_boot_lun() != lun)
		return refuse("bBootLunEn did not change");
	return 0;
}

static int commit_slot(int devinfo, int bsg, const struct devinfo_head *old, int slot)
{
	struct ab_slot slots[2];

	memcpy(slots, old->slots, sizeof(slots));
	activate_slot(slots, slot);
	if (write_slots(devinfo, slots))
		return -1;
	if (write_boot_lun(bsg, slot + 1)) {
		write_slots(devinfo, old->slots);
		return -1;
	}
	return 0;
}

static int set_active_slot(int slot)
{
	struct devinfo_head head;
	int devinfo, bsg, lun;

	devinfo = open(DEVINFO_PATH, O_RDWR);
	if (devinfo < 0)
		return fail(DEVINFO_PATH);
	if (pread(devinfo, &head, sizeof(head), 0) != sizeof(head))
		return fail("read devinfo");
	if (!devinfo_valid(&head))
		return refuse("devinfo has no A/B data");
	bsg = open(UFS_BSG_PATH, O_RDWR);
	if (bsg < 0)
		return fail(UFS_BSG_PATH);
	lun = read_boot_lun();
	if (lun != 1 && lun != 2)
		return refuse("unexpected bBootLunEn");
	if (!(head.slots[lun - 1].flags & AB_ACTIVE))
		return refuse("devinfo and bBootLunEn disagree on the active slot");
	return commit_slot(devinfo, bsg, &head, slot);
}

static int set_bootloader_mode(void)
{
	const uint8_t page[] = { MAX77779_SP_PAGE_CTRL, 0, 0 };
	const uint8_t rsbm[] = { MAX77779_SP_RSBM, REBOOT_MODE_BOOTLOADER, 0, 0, RSBM_VALID };
	uint8_t readback[sizeof(rsbm) - 1];
	int fd = open(I2C_PATH, O_RDWR);

	if (fd < 0 || ioctl(fd, I2C_SLAVE, MAX77779_SP))
		return fail(I2C_PATH);
	if (write(fd, page, sizeof(page)) != sizeof(page) ||
	    write(fd, rsbm, sizeof(rsbm)) != sizeof(rsbm) ||
	    write(fd, rsbm, 1) != 1 ||
	    read(fd, readback, sizeof(readback)) != sizeof(readback))
		return fail("write RSBM");
	if (memcmp(readback, rsbm + 1, sizeof(readback)))
		return refuse("RSBM did not change");
	return 0;
}

static int prepare(const char *target)
{
	if (!strcmp(target, "bootloader"))
		return set_bootloader_mode();
	if (!strcmp(target, "a") || !strcmp(target, "b"))
		return set_active_slot(target[0] - 'a');
	return refuse("usage: reboot-to a|b|bootloader");
}

int main(int argc, char **argv)
{
	if (prepare(argc == 2 ? argv[1] : ""))
		return 1;
	execlp("systemctl", "systemctl", "reboot", NULL);
	fail("systemctl");
	return 1;
}
