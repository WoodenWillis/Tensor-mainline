// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#define main reboot_to_main
#include "tg4_reboot_to.c"
#undef main

static void test_slots(void)
{
	const uint8_t on_b[8] = { 0x02, 0x1a, 0, 0, 0x02, 0x14, 0, 0 };
	const uint8_t to_a[8] = { 0x03, 0x14, 0, 0, 0x02, 0x10, 0, 0 };
	const uint8_t to_b[8] = { 0x02, 0x10, 0, 0, 0x03, 0x14, 0, 0 };
	struct ab_slot s[2];

	memcpy(s, on_b, sizeof(s));
	activate_slot(s, 0);
	assert(!memcmp(s, to_a, sizeof(s)));
	s[0].retry_count = 2;
	activate_slot(s, 1);
	assert(!memcmp(s, to_b, sizeof(s)));
}

static void test_devinfo(void)
{
	struct devinfo_head d = { .magic = htole32(DEVINFO_MAGIC),
				  .ver_major = htole16(3), .ver_minor = htole16(0xf) };

	assert(sizeof(d) == 56);
	assert(devinfo_valid(&d));
	d.ver_minor = htole16(2);
	assert(!devinfo_valid(&d));
	d.ver_minor = htole16(3);
	d.magic = 0;
	assert(!devinfo_valid(&d));
}

static void test_boot_lun_request(void)
{
	struct ufs_bsg_request req;
	const uint8_t upiu[32] = { 0x16, 0, 0, 0, 0, 0x81, [12] = 0x04, [23] = 0x01 };

	fill_boot_lun_request(&req, 1);
	assert(!memcmp(&req.upiu_req, upiu, sizeof(upiu)));
}

int main(void)
{
	test_slots();
	test_devinfo();
	test_boot_lun_request();
	puts("ok");
	return 0;
}
