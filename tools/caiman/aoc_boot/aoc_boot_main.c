// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bits.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/random.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <linux/unaligned.h>

#include "trusty_ql.h"

#define CHIPID_BASE			0x10000000
#define CHIPID_SIZE			0x20
#define CHIPID_PRODUCT_ID_REG		0x0000
#define CHIPID_REV_REG			0x0010
#define SOC_MASK			0xfffff000
#define SOC_TYPE_MASK			0x000000ff
#define REV_MASK			0xf
#define SUB_REV_SHIFT			16

#define PMU_PD_AOC_BASE			0x15462280
#define PMU_PD_AOC_SIZE			0x20
#define PD_CONFIGURATION_REG		0x0000
#define PD_STATUS_REG			0x0004

#define AOC_REQ_BASE			0x154b0000
#define AOC_REQ_SIZE			0x1000
#define AOC_REQ_REG			0x0000
#define AOC_ACK_REG			0x0040

#define AOC_CARVEOUT_BASE		0x94000000
#define AOC_CARVEOUT_SIZE		0x3000000
#define AOC_BINARY_DRAM_BASE		0x98000000
#define SENSOR_DIRECT_HEAP_SIZE		SZ_4M
#define PLAYBACK_HEAP_SIZE		SZ_16K
#define CAPTURE_HEAP_SIZE		SZ_64K
#define AOC_HEAPS_SIZE			(SENSOR_DIRECT_HEAP_SIZE + PLAYBACK_HEAP_SIZE + CAPTURE_HEAP_SIZE)
#define AOC_BOARD_ID			0x40902
#define AOC_BOARD_REV			0x10000
#define AOC_GNSS_TYPE			2

#define AOC_AUTH_HEADER_SIZE		4096
#define AOC_AUTH_MAGIC_OFFSET		1024
#define AOC_AUTH_HEADER_MAGIC		0x00434f41
#define AOC_SUPERBIN_MAGIC		0xaabbccdd
#define AOC_SUPERBIN_IMAGE_SIZE_OFFSET	12
#define AOC_SUPERBIN_VERSION_OFFSET	48
#define AOC_SUPERBIN_VERSION_LEN	64
#define AOC_PARAMETER_MAGIC		0x0a0cda7a
#define AOC_MAGIC			0xa0c00a0c

#define GSA_MBOX_BASE			0x16490000
#define GSA_MBOX_SIZE			0x1000
#define MBOX_INTCR0_REG			0x0024
#define MBOX_INTSR0_REG			0x002c
#define MBOX_INTGR1_REG			0x0040
#define MBOX_SR_REG(n)			(0x0080 + (n) * 4)
#define MBOX_SR_NUM			16
#define MBOX_HOST_REQ_IRQ		BIT(0)
#define MBOX_CLIENT_RSP_IRQ		BIT(0)
#define GSA_MB_CMD_RSP			BIT(31)
#define GSA_MB_CMD_LOAD_AOC_FW_IMG	90
#define GSA_MB_CMD_WAKELOCK_ACQUIRE	150
#define GSA_MB_CMD_WAKELOCK_RELEASE	151
#define GSA_AOC_GET_STATE		0
#define GSA_AOC_START			1
#define GSA_AOC_STATE_INACTIVE		0
#define HWMGR_AOC_PORT			"com.android.trusty.gsa.hwmgr.aoc"
#define HWMGR_CMD_STATE_CMD		1
#define HWMGR_CMD_RESP			BIT(31)
#define RSP_MAX_ARGC			(MBOX_SR_NUM - 3)

#define POLL_US				1000
#define GSA_TIMEOUT_US			10000000
#define AOC_ACK_TIMEOUT_US		2000000
#define AOC_ONLINE_POLL_MS		100
#define AOC_ONLINE_TIMEOUT_MS		30000

enum aoc_fw_information {
	kAOCBoardID = 0x1001,
	kAOCBoardRevision = 0x1002,
	kAOCSRAMRepaired = 0x1003,
	kAOCCarveoutAddress = 0x1005,
	kAOCCarveoutSize = 0x1006,
	kAOCSensorDirectHeapAddress = 0x1007,
	kAOCSensorDirectHeapSize = 0x1008,
	kAOCForceVNOM = 0x1009,
	kAOCDisableMM = 0x100a,
	kAOCEnableUART = 0x100b,
	kAOCPlaybackHeapAddress = 0x100c,
	kAOCPlaybackHeapSize = 0x100d,
	kAOCCaptureHeapAddress = 0x100e,
	kAOCCaptureHeapSize = 0x100f,
	kAOCForceSpeakerUltrasonic = 0x1010,
	kAOCRandSeed = 0x1011,
	kAOCChipRevision = 0x1012,
	kAOCChipType = 0x1013,
	kAOCGnssType = 0x1014,
	kAOCVolteReleaseMif = 0x1015,
	kAOCChipProductId = 0x1016,
	kAOCWifiChip = 0x1017,
};

struct aoc_fw_data {
	uint32_t key;
	uint32_t value;
};

struct gsa_mbox_rsp {
	uint32_t err;
	uint32_t argc;
	uint32_t args[RSP_MAX_ARGC];
};

struct hwmgr_state_cmd_req {
	uint32_t cmd;
	uint32_t aoc_cmd;
};

struct hwmgr_state_cmd_rsp {
	uint32_t cmd;
	uint32_t err;
	uint32_t state;
};

struct aoc_boot {
	struct platform_device *pdev;
	void __iomem *gsa;
	void __iomem *aoc_req;
	void __iomem *pd_aoc;
	void __iomem *chipid;
	void __iomem *dram;
	const struct firmware *fw;
	uint32_t ipc_offset;
	struct trusty_ql hwmgr;
};

static void gsa_mbox_send_request(void __iomem *base, uint32_t cmd,
				  const uint32_t *args, uint32_t argc)
{
	uint32_t i;

	writel(cmd, base + MBOX_SR_REG(0));
	writel(argc, base + MBOX_SR_REG(1));
	for (i = 0; i < argc; i++)
		writel(args[i], base + MBOX_SR_REG(i + 2));
	writel(MBOX_CLIENT_RSP_IRQ, base + MBOX_INTCR0_REG);
	writel(MBOX_HOST_REQ_IRQ, base + MBOX_INTGR1_REG);
}

static int gsa_mbox_read_response(void __iomem *base, uint32_t cmd,
				  struct gsa_mbox_rsp *rsp)
{
	uint32_t rsp_cmd = readl(base + MBOX_SR_REG(0));
	uint32_t i;

	rsp->err = readl(base + MBOX_SR_REG(1));
	rsp->argc = readl(base + MBOX_SR_REG(2));
	if (rsp_cmd != (cmd | GSA_MB_CMD_RSP) || rsp->argc > RSP_MAX_ARGC) {
		pr_err("aoc_boot: gsa cmd %u: bad response cmd 0x%x err %u argc %u\n",
		       cmd, rsp_cmd, rsp->err, rsp->argc);
		return -EIO;
	}
	for (i = 0; i < rsp->argc; i++)
		rsp->args[i] = readl(base + MBOX_SR_REG(i + 3));
	if (rsp->err) {
		pr_err("aoc_boot: gsa cmd %u: err %u\n", cmd, rsp->err);
		return -EIO;
	}
	return 0;
}

static int gsa_mbox_exchange(void __iomem *base, uint32_t cmd,
			     const uint32_t *args, uint32_t argc,
			     struct gsa_mbox_rsp *rsp)
{
	uint32_t status;
	int ret;

	gsa_mbox_send_request(base, cmd, args, argc);
	ret = readl_poll_timeout(base + MBOX_INTSR0_REG, status,
				 status & MBOX_CLIENT_RSP_IRQ,
				 POLL_US, GSA_TIMEOUT_US);
	if (ret)
		pr_err("aoc_boot: gsa cmd %u: no response, SR0 0x%x\n",
		       cmd, readl(base + MBOX_SR_REG(0)));
	else
		ret = gsa_mbox_read_response(base, cmd, rsp);
	writel(MBOX_CLIENT_RSP_IRQ, base + MBOX_INTCR0_REG);
	return ret;
}

static int hwmgr_aoc_cmd(struct aoc_boot *b, uint32_t aoc_cmd, uint32_t *state)
{
	const struct hwmgr_state_cmd_req req = { HWMGR_CMD_STATE_CMD, aoc_cmd };
	struct hwmgr_state_cmd_rsp rsp;
	int ret = trusty_ql_xchg(&b->hwmgr, &req, sizeof(req), &rsp, sizeof(rsp));

	if (ret)
		return ret;
	if (rsp.cmd != (HWMGR_CMD_STATE_CMD | HWMGR_CMD_RESP) || rsp.err) {
		pr_err("aoc_boot: hwmgr aoc cmd %u: response 0x%x err %d\n",
		       aoc_cmd, rsp.cmd, (int32_t)rsp.err);
		return -EIO;
	}
	*state = rsp.state;
	return 0;
}

static int gsa_simple_cmd(struct aoc_boot *b, uint32_t cmd)
{
	struct gsa_mbox_rsp rsp;

	return gsa_mbox_exchange(b->gsa, cmd, NULL, 0, &rsp);
}

static int gsa_load_aoc_fw_image(struct aoc_boot *b, dma_addr_t header,
				 phys_addr_t body)
{
	const uint32_t args[] = {
		lower_32_bits(header), upper_32_bits(header),
		lower_32_bits(body), upper_32_bits(body),
	};
	struct gsa_mbox_rsp rsp;
	int ret;

	ret = gsa_simple_cmd(b, GSA_MB_CMD_WAKELOCK_ACQUIRE);
	if (ret)
		return ret;
	ret = gsa_mbox_exchange(b->gsa, GSA_MB_CMD_LOAD_AOC_FW_IMG, args,
				ARRAY_SIZE(args), &rsp);
	if (gsa_simple_cmd(b, GSA_MB_CMD_WAKELOCK_RELEASE))
		pr_err("aoc_boot: gsa wakelock release failed\n");
	return ret;
}

static uint32_t fw_word(const struct firmware *fw, size_t offset)
{
	return get_unaligned_le32(fw->data + offset);
}

static int aoc_fw_validate(struct aoc_boot *b)
{
	const struct firmware *fw = b->fw;
	size_t body_size;
	const char *version;
	uint32_t generation;

	if (fw->size <= AOC_AUTH_HEADER_SIZE + AOC_SUPERBIN_VERSION_OFFSET +
	    AOC_SUPERBIN_VERSION_LEN)
		return -EINVAL;
	generation = fw_word(fw, AOC_AUTH_MAGIC_OFFSET + 4);
	if (fw_word(fw, AOC_AUTH_MAGIC_OFFSET) != AOC_AUTH_HEADER_MAGIC ||
	    (generation != 1 && generation != 2)) {
		pr_err("aoc_boot: aoc.bin is not signed\n");
		return -EINVAL;
	}
	if (fw_word(fw, AOC_AUTH_HEADER_SIZE) != AOC_SUPERBIN_MAGIC) {
		pr_err("aoc_boot: bad superbin magic\n");
		return -EINVAL;
	}
	body_size = fw->size - AOC_AUTH_HEADER_SIZE;
	b->ipc_offset = fw_word(fw, AOC_AUTH_HEADER_SIZE + AOC_SUPERBIN_IMAGE_SIZE_OFFSET);
	if (body_size > b->ipc_offset ||
	    b->ipc_offset + SZ_4K > AOC_CARVEOUT_SIZE - AOC_HEAPS_SIZE) {
		pr_err("aoc_boot: image does not fit: body 0x%zx ipc 0x%x\n",
		       body_size, b->ipc_offset);
		return -EINVAL;
	}
	version = fw->data + AOC_AUTH_HEADER_SIZE + AOC_SUPERBIN_VERSION_OFFSET;
	pr_info("aoc_boot: aoc.bin v%u header, version %.*s, body 0x%zx, ipc 0x%x\n",
		generation, AOC_SUPERBIN_VERSION_LEN, version, body_size, b->ipc_offset);
	return 0;
}

static int aoc_request_on(struct aoc_boot *b)
{
	uint32_t ack;
	int ret;

	writel(1, b->aoc_req + AOC_REQ_REG);
	ret = readl_poll_timeout(b->aoc_req + AOC_ACK_REG, ack, ack,
				 POLL_US, AOC_ACK_TIMEOUT_US);
	pr_info("aoc_boot: aoc_req ack 0x%x%s\n", ack, ret ? " (timeout)" : "");
	return ret;
}

static int aoc_fw_authenticate(struct aoc_boot *b)
{
	struct device *dev = &b->pdev->dev;
	dma_addr_t header_dma;
	void *header;
	int ret;

	header = dma_alloc_coherent(dev, AOC_AUTH_HEADER_SIZE, &header_dma, GFP_KERNEL);
	if (!header)
		return -ENOMEM;
	memcpy(header, b->fw->data, AOC_AUTH_HEADER_SIZE);
	ret = gsa_load_aoc_fw_image(b, header_dma, AOC_CARVEOUT_BASE);
	dma_free_coherent(dev, AOC_AUTH_HEADER_SIZE, header, header_dma);
	return ret;
}

static uint32_t aoc_dram_to_aoc(phys_addr_t addr)
{
	return AOC_BINARY_DRAM_BASE + (addr - AOC_CARVEOUT_BASE);
}

static void aoc_pass_fw_information(struct aoc_boot *b)
{
	uint32_t product = readl(b->chipid + CHIPID_PRODUCT_ID_REG);
	uint32_t rev = readl(b->chipid + CHIPID_REV_REG);
	phys_addr_t sensor = AOC_CARVEOUT_BASE + AOC_CARVEOUT_SIZE - SENSOR_DIRECT_HEAP_SIZE;
	phys_addr_t playback = sensor - PLAYBACK_HEAP_SIZE;
	phys_addr_t capture = playback - CAPTURE_HEAP_SIZE;
	const struct aoc_fw_data fw_data[] = {
		{ kAOCBoardID, AOC_BOARD_ID },
		{ kAOCBoardRevision, AOC_BOARD_REV },
		{ kAOCSRAMRepaired, 0 },
		{ kAOCCarveoutAddress, AOC_CARVEOUT_BASE },
		{ kAOCCarveoutSize, AOC_CARVEOUT_SIZE },
		{ kAOCSensorDirectHeapAddress, aoc_dram_to_aoc(sensor) },
		{ kAOCSensorDirectHeapSize, SENSOR_DIRECT_HEAP_SIZE },
		{ kAOCPlaybackHeapAddress, aoc_dram_to_aoc(playback) },
		{ kAOCPlaybackHeapSize, PLAYBACK_HEAP_SIZE },
		{ kAOCCaptureHeapAddress, aoc_dram_to_aoc(capture) },
		{ kAOCCaptureHeapSize, CAPTURE_HEAP_SIZE },
		{ kAOCForceVNOM, 0 },
		{ kAOCDisableMM, 0 },
		{ kAOCEnableUART, 0 },
		{ kAOCForceSpeakerUltrasonic, 0 },
		{ kAOCRandSeed, get_random_u32() },
		{ kAOCChipRevision, ((product & REV_MASK) << 4) |
				    ((rev >> SUB_REV_SHIFT) & REV_MASK) },
		{ kAOCChipType, product & SOC_TYPE_MASK },
		{ kAOCGnssType, AOC_GNSS_TYPE },
		{ kAOCVolteReleaseMif, 0 },
		{ kAOCChipProductId, product & SOC_MASK },
		{ kAOCWifiChip, 0 },
	};
	void __iomem *p = b->dram + b->ipc_offset;
	uint32_t i;

	pr_info("aoc_boot: chip product 0x%x revision 0x%x\n",
		product & SOC_MASK, fw_data[16].value);
	writel(AOC_PARAMETER_MAGIC, p);
	writel(ARRAY_SIZE(fw_data), p + 4);
	writel(12 + ARRAY_SIZE(fw_data) * 3 * sizeof(uint32_t), p + 8);
	p += 12;
	for (i = 0; i < ARRAY_SIZE(fw_data); i++, p += 12) {
		writel(fw_data[i].key, p);
		writel(sizeof(uint32_t), p + 4);
		writel(fw_data[i].value, p + 8);
	}
	wmb();
}

static int aoc_wait_online(struct aoc_boot *b)
{
	void __iomem *control = b->dram + b->ipc_offset;
	uint32_t last = AOC_PARAMETER_MAGIC;
	uint32_t elapsed_ms;

	for (elapsed_ms = 0; elapsed_ms <= AOC_ONLINE_TIMEOUT_MS;
	     elapsed_ms += AOC_ONLINE_POLL_MS) {
		uint32_t magic = readl(control);

		if (magic != last) {
			pr_info("aoc_boot: control word 0x%x at %u ms\n", magic, elapsed_ms);
			last = magic;
		}
		if (magic == AOC_MAGIC) {
			pr_info("aoc_boot: AoC ONLINE: fw_version 0x%x hw_version 0x%x status 0x%x\n",
				readl(control + 4), readl(control + 8), readl(control + 12));
			return 0;
		}
		msleep(AOC_ONLINE_POLL_MS);
	}
	pr_err("aoc_boot: AoC did not come online in %u ms, control word 0x%x\n",
	       AOC_ONLINE_TIMEOUT_MS, last);
	return -ETIMEDOUT;
}

static void aoc_report_power(struct aoc_boot *b, const char *when)
{
	pr_info("aoc_boot: %s: pd_aoc configuration 0x%x status 0x%x, aoc_ack 0x%x\n",
		when, readl(b->pd_aoc + PD_CONFIGURATION_REG),
		readl(b->pd_aoc + PD_STATUS_REG), readl(b->aoc_req + AOC_ACK_REG));
}

static void aoc_clear_after_parameters(struct aoc_boot *b)
{
	size_t start = b->ipc_offset + SZ_4K;

	memset_io(b->dram + start, 0, AOC_CARVEOUT_SIZE - start);
	wmb();
}

static void aoc_report_writes(struct aoc_boot *b, const char *name,
			      size_t start, size_t end)
{
	size_t first = 0;
	size_t nonzero = 0;
	size_t off;

	for (off = start; off < end; off += 4) {
		if (!readl(b->dram + off))
			continue;
		if (!nonzero)
			first = off;
		nonzero++;
	}
	pr_info("aoc_boot: %s [0x%zx, 0x%zx): %zu words written, first at 0x%zx\n",
		name, start, end, nonzero, first);
}

static void aoc_report_offline(struct aoc_boot *b)
{
	uint32_t state;

	if (!hwmgr_aoc_cmd(b, GSA_AOC_GET_STATE, &state))
		pr_info("aoc_boot: GSA state after wait %u\n", state);
	aoc_report_power(b, "after wait");
	aoc_report_writes(b, "after parameters", b->ipc_offset + SZ_4K,
			  AOC_CARVEOUT_SIZE - AOC_HEAPS_SIZE);
	aoc_report_writes(b, "heaps", AOC_CARVEOUT_SIZE - AOC_HEAPS_SIZE,
			  AOC_CARVEOUT_SIZE);
}

static int aoc_boot_check_inactive(struct aoc_boot *b)
{
	uint32_t state;
	int ret = hwmgr_aoc_cmd(b, GSA_AOC_GET_STATE, &state);

	if (ret)
		return ret;
	pr_info("aoc_boot: trusty hwmgr answered, AoC state %u\n", state);
	if (state != GSA_AOC_STATE_INACTIVE) {
		pr_err("aoc_boot: AoC state %u, not inactive; reboot before retrying\n", state);
		return -EBUSY;
	}
	return 0;
}

static int aoc_boot_run(struct aoc_boot *b)
{
	uint32_t state;
	int ret;

	ret = aoc_boot_check_inactive(b);
	if (ret)
		return ret;
	ret = request_firmware(&b->fw, "aoc.bin", &b->pdev->dev);
	if (ret)
		return ret;
	ret = aoc_fw_validate(b);
	if (ret)
		return ret;
	aoc_report_power(b, "before aoc_req");
	aoc_request_on(b);
	aoc_report_power(b, "after aoc_req");
	memcpy_toio(b->dram, b->fw->data + AOC_AUTH_HEADER_SIZE,
		    b->fw->size - AOC_AUTH_HEADER_SIZE);
	wmb();
	ret = aoc_fw_authenticate(b);
	if (ret)
		return ret;
	ret = hwmgr_aoc_cmd(b, GSA_AOC_GET_STATE, &state);
	if (ret)
		return ret;
	pr_info("aoc_boot: GSA authenticated aoc.bin, state %u\n", state);
	aoc_pass_fw_information(b);
	aoc_clear_after_parameters(b);
	ret = hwmgr_aoc_cmd(b, GSA_AOC_START, &state);
	if (ret)
		return ret;
	pr_info("aoc_boot: START accepted, state %u\n", state);
	ret = aoc_wait_online(b);
	if (ret)
		aoc_report_offline(b);
	return ret;
}

static int aoc_boot_map(struct aoc_boot *b)
{
	b->gsa = ioremap(GSA_MBOX_BASE, GSA_MBOX_SIZE);
	b->aoc_req = ioremap(AOC_REQ_BASE, AOC_REQ_SIZE);
	b->pd_aoc = ioremap(PMU_PD_AOC_BASE, PMU_PD_AOC_SIZE);
	b->chipid = ioremap(CHIPID_BASE, CHIPID_SIZE);
	b->dram = ioremap_wc(AOC_CARVEOUT_BASE, AOC_CARVEOUT_SIZE);
	if (!b->gsa || !b->aoc_req || !b->pd_aoc || !b->chipid || !b->dram)
		return -ENOMEM;
	return 0;
}

static void aoc_boot_unmap(struct aoc_boot *b)
{
	if (b->dram)
		iounmap(b->dram);
	if (b->chipid)
		iounmap(b->chipid);
	if (b->pd_aoc)
		iounmap(b->pd_aoc);
	if (b->aoc_req)
		iounmap(b->aoc_req);
	if (b->gsa)
		iounmap(b->gsa);
}

static int __init aoc_boot_init(void)
{
	struct aoc_boot b = {};
	int ret;

	b.pdev = platform_device_register_simple("aoc_boot", -1, NULL, 0);
	if (IS_ERR(b.pdev))
		return PTR_ERR(b.pdev);
	ret = dma_coerce_mask_and_coherent(&b.pdev->dev, DMA_BIT_MASK(36));
	if (!ret)
		ret = aoc_boot_map(&b);
	if (!ret)
		ret = trusty_ql_open(&b.hwmgr, HWMGR_AOC_PORT);
	if (!ret) {
		ret = aoc_boot_run(&b);
		trusty_ql_close(&b.hwmgr);
	}
	release_firmware(b.fw);
	aoc_boot_unmap(&b);
	platform_device_unregister(b.pdev);
	return ret;
}

static void __exit aoc_boot_exit(void)
{
}

module_init(aoc_boot_init);
module_exit(aoc_boot_exit);
MODULE_DESCRIPTION("Authenticate aoc.bin through GSA and start AoC through the Trusty hwmgr");
MODULE_LICENSE("GPL");
