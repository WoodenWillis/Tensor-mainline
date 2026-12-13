// SPDX-License-Identifier: GPL-2.0-only
#include <linux/arm-smccc.h>
#include <linux/bits.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/jiffies.h>
#include <linux/printk.h>
#include <linux/smp.h>
#include <linux/string.h>
#include <linux/wordpart.h>

#include "trusty_ql.h"

#define SMC_SC_RESTART_LAST		0x3c000000
#define SMC_SC_RESTART_FIQ		0x3c000002
#define SMC_SC_NOP			0x3c000003
#define SMC_FC_API_VERSION		0xbc00000b
#define SMC_SC_CREATE_QL_TIPC_DEV	0x3200001e
#define SMC_SC_SHUTDOWN_QL_TIPC_DEV	0x3200001f
#define SMC_SC_HANDLE_QL_TIPC_DEV_CMD	0x32000020
#define TRUSTY_API_VERSION_MEM_OBJ	5

#define SM_ERR_INTERRUPTED		-3
#define SM_ERR_BUSY			-5
#define SM_ERR_FIQ_INTERRUPTED		-12
#define SM_ERR_CPU_IDLE			-13
#define SM_ERR_NOP_INTERRUPTED		-14

#define SMC_FC_FFA_SUCCESS		0x84000061
#define SMC_FC_FFA_VERSION		0x84000063
#define SMC_FC64_FFA_RXTX_MAP		0xc4000066
#define SMC_FC_FFA_RXTX_UNMAP		0x84000067
#define SMC_FC_FFA_ID_GET		0x84000069
#define SMC_FC_FFA_MEM_SHARE		0x84000073
#define SMC_FC_FFA_MEM_RECLAIM		0x84000077
#define FFA_VERSION_1_0			0x10000
#define FFA_TRUSTY_ID			0x8000
#define FFA_MEM_ATTR_NORMAL_WB_ISH	0x2f
#define FFA_MEM_PERM_RW			BIT(1)

#define QL_TIPC_DEV_RESP		0x8000
#define QL_TIPC_DEV_CONNECT		0x1
#define QL_TIPC_DEV_GET_EVENT		0x2
#define QL_TIPC_DEV_SEND		0x3
#define QL_TIPC_DEV_RECV		0x4
#define QL_TIPC_DEV_DISCONNECT		0x5
#define IPC_HANDLE_POLL_READY		BIT(0)
#define IPC_HANDLE_POLL_ERROR		BIT(1)
#define IPC_HANDLE_POLL_HUP		BIT(2)
#define IPC_HANDLE_POLL_MSG		BIT(3)

#define QL_BUF_SIZE			PAGE_SIZE
#define TRUSTY_TIMEOUT			(10 * HZ)

struct ffa_share_mtd {
	uint16_t sender_id;
	uint8_t memory_region_attributes;
	uint8_t reserved_3;
	uint32_t flags;
	uint64_t handle;
	uint64_t tag;
	uint32_t reserved_24_27;
	uint32_t emad_count;
	uint16_t endpoint_id;
	uint8_t memory_access_permissions;
	uint8_t mapd_flags;
	uint32_t comp_mrd_offset;
	uint64_t emad_reserved_8_15;
	uint32_t total_page_count;
	uint32_t address_range_count;
	uint64_t comp_mrd_reserved_8_15;
	uint64_t address;
	uint32_t page_count;
	uint32_t cons_mrd_reserved_12_15;
};
static_assert(sizeof(struct ffa_share_mtd) == 80);
static_assert(offsetof(struct ffa_share_mtd, total_page_count) == 48);

struct tipc_cmd_hdr {
	uint16_t opcode;
	uint16_t flags;
	uint32_t status;
	uint32_t handle;
	uint32_t payload_len;
	uint8_t payload[];
};

struct tipc_connect_req {
	uint64_t cookie;
	uint64_t reserved;
	char name[];
};

struct tipc_event {
	uint32_t event;
	uint32_t handle;
	uint64_t cookie;
};

static struct arm_smccc_res smc(unsigned long fn, unsigned long a1,
				unsigned long a2, unsigned long a3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(fn, a1, a2, a3, 0, 0, 0, 0, &res);
	return res;
}

static int ffa_call(const char *name, unsigned long fn, unsigned long a1,
		    unsigned long a2, unsigned long a3, struct arm_smccc_res *res)
{
	*res = smc(fn, a1, a2, a3);
	if (lower_32_bits(res->a0) == SMC_FC_FFA_SUCCESS)
		return 0;
	pr_err("trusty_ql: %s failed 0x%lx 0x%lx 0x%lx\n", name, res->a0, res->a1, res->a2);
	return -EIO;
}

static int32_t std_call_once(uint32_t fn, uint32_t a1, uint32_t a2, uint32_t a3)
{
	struct arm_smccc_res res;
	unsigned long flags;

	local_irq_save(flags);
	res = smc(fn, a1, a2, a3);
	while ((int32_t)res.a0 == SM_ERR_FIQ_INTERRUPTED)
		res = smc(SMC_SC_RESTART_FIQ, 0, 0, 0);
	local_irq_restore(flags);
	return (int32_t)res.a0;
}

static int run_pending_work(void *unused)
{
	unsigned long deadline = jiffies + HZ;
	int32_t ret;

	do {
		ret = std_call_once(SMC_SC_NOP, 0, 0, 0);
	} while (ret == SM_ERR_NOP_INTERRUPTED && time_before(jiffies, deadline));
	return ret;
}

static void run_all_cpus(void)
{
	unsigned int cpu;

	for_each_online_cpu(cpu)
		smp_call_on_cpu(cpu, run_pending_work, NULL, false);
}

static int32_t std_call(uint32_t fn, uint32_t a1, uint32_t a2, uint32_t a3)
{
	unsigned long deadline = jiffies + TRUSTY_TIMEOUT;
	int32_t ret = std_call_once(fn, a1, a2, a3);

	while (time_before(jiffies, deadline)) {
		switch (ret) {
		case SM_ERR_BUSY:
			usleep_range(1000, 2000);
			ret = std_call_once(fn, a1, a2, a3);
			break;
		case SM_ERR_CPU_IDLE:
			run_all_cpus();
			fallthrough;
		case SM_ERR_INTERRUPTED:
			ret = std_call_once(SMC_SC_RESTART_LAST, 0, 0, 0);
			break;
		default:
			return ret;
		}
	}
	pr_err("trusty_ql: call 0x%x timed out, last ret %d\n", fn, ret);
	return ret;
}

static int32_t ql_dev_call(struct trusty_ql *ql, uint32_t fn, uint32_t size)
{
	return std_call(fn, lower_32_bits(ql->buf_id), upper_32_bits(ql->buf_id), size);
}

static int ql_cmd(struct trusty_ql *ql, uint16_t opcode, uint32_t payload_len)
{
	struct tipc_cmd_hdr *hdr = ql->buf;
	int32_t ret;

	hdr->opcode = opcode;
	hdr->flags = 0;
	hdr->status = 0;
	hdr->handle = ql->chan;
	hdr->payload_len = payload_len;
	ret = ql_dev_call(ql, SMC_SC_HANDLE_QL_TIPC_DEV_CMD, sizeof(*hdr) + payload_len);
	if (ret < 0 || hdr->opcode != (opcode | QL_TIPC_DEV_RESP) || hdr->status) {
		pr_err("trusty_ql: opcode 0x%x: ret %d, response 0x%x status %u\n",
		       opcode, ret, hdr->opcode, hdr->status);
		return -EIO;
	}
	return 0;
}

static int ql_wait_event(struct trusty_ql *ql, uint32_t mask)
{
	unsigned long deadline = jiffies + TRUSTY_TIMEOUT;
	struct tipc_cmd_hdr *hdr = ql->buf;
	struct tipc_event event;
	int ret;

	do {
		memset(hdr->payload, 0, sizeof(uint64_t));
		ret = ql_cmd(ql, QL_TIPC_DEV_GET_EVENT, sizeof(uint64_t));
		if (ret)
			return ret;
		memcpy(&event, hdr->payload, sizeof(event));
		if (event.event & mask)
			return 0;
		if (event.event & (IPC_HANDLE_POLL_ERROR | IPC_HANDLE_POLL_HUP)) {
			pr_err("trusty_ql: channel closed, event 0x%x\n", event.event);
			return -EPIPE;
		}
		run_all_cpus();
		usleep_range(1000, 2000);
	} while (time_before(jiffies, deadline));
	pr_err("trusty_ql: no event 0x%x\n", mask);
	return -ETIMEDOUT;
}

static int ql_connect(struct trusty_ql *ql, const char *port)
{
	struct tipc_cmd_hdr *hdr = ql->buf;
	struct tipc_connect_req *req = (void *)hdr->payload;
	size_t name_len = strlen(port) + 1;
	int ret;

	if (name_len > QL_BUF_SIZE - sizeof(*hdr) - sizeof(*req))
		return -EINVAL;
	memset(req, 0, sizeof(*req));
	memcpy(req->name, port, name_len);
	ret = ql_cmd(ql, QL_TIPC_DEV_CONNECT, sizeof(*req) + name_len);
	if (ret)
		return ret;
	ql->chan = hdr->handle;
	return ql_wait_event(ql, IPC_HANDLE_POLL_READY);
}

static int ffa_map_rxtx(struct trusty_ql *ql)
{
	struct arm_smccc_res res = smc(SMC_FC_FFA_VERSION, FFA_VERSION_1_0, 0, 0);
	int ret;

	pr_info("trusty_ql: ffa version 0x%lx\n", res.a0);
	if (lower_32_bits(res.a0) >> 16 != FFA_VERSION_1_0 >> 16)
		return -EOPNOTSUPP;
	ret = ffa_call("FFA_ID_GET", SMC_FC_FFA_ID_GET, 0, 0, 0, &res);
	if (ret)
		return ret;
	ql->local_id = res.a2;
	ret = ffa_call("FFA_RXTX_MAP", SMC_FC64_FFA_RXTX_MAP, virt_to_phys(ql->tx),
		       virt_to_phys(ql->rx), 1, &res);
	ql->mapped = !ret;
	return ret;
}

static int ffa_share_buf(struct trusty_ql *ql)
{
	const struct ffa_share_mtd mtd = {
		.sender_id = ql->local_id,
		.memory_region_attributes = FFA_MEM_ATTR_NORMAL_WB_ISH,
		.emad_count = 1,
		.endpoint_id = FFA_TRUSTY_ID,
		.memory_access_permissions = FFA_MEM_PERM_RW,
		.comp_mrd_offset = offsetof(struct ffa_share_mtd, total_page_count),
		.total_page_count = 1,
		.address_range_count = 1,
		.address = virt_to_phys(ql->buf),
		.page_count = 1,
	};
	struct arm_smccc_res res;
	int ret;

	memcpy(ql->tx, &mtd, sizeof(mtd));
	ret = ffa_call("FFA_MEM_SHARE", SMC_FC_FFA_MEM_SHARE, sizeof(mtd),
		       sizeof(mtd), 0, &res);
	if (ret)
		return ret;
	ql->buf_id = lower_32_bits(res.a2) | (uint64_t)lower_32_bits(res.a3) << 32;
	ql->shared = true;
	return 0;
}

static int ql_create_device(struct trusty_ql *ql)
{
	int32_t ret = ql_dev_call(ql, SMC_SC_CREATE_QL_TIPC_DEV, QL_BUF_SIZE);

	if (ret) {
		pr_err("trusty_ql: create device: ret %d\n", ret);
		return -EIO;
	}
	ql->created = true;
	return 0;
}

static int trusty_select_api(void)
{
	struct arm_smccc_res res = smc(SMC_FC_API_VERSION, TRUSTY_API_VERSION_MEM_OBJ, 0, 0);

	pr_info("trusty_ql: trusty api version %d\n", (int32_t)res.a0);
	return (int32_t)res.a0 == TRUSTY_API_VERSION_MEM_OBJ ? 0 : -EOPNOTSUPP;
}

static int ql_alloc(struct trusty_ql *ql)
{
	ql->tx = (void *)get_zeroed_page(GFP_KERNEL);
	ql->rx = (void *)get_zeroed_page(GFP_KERNEL);
	ql->buf = (void *)get_zeroed_page(GFP_KERNEL);
	return ql->tx && ql->rx && ql->buf ? 0 : -ENOMEM;
}

int trusty_ql_open(struct trusty_ql *ql, const char *port)
{
	int ret;

	memset(ql, 0, sizeof(*ql));
	ret = ql_alloc(ql);
	if (!ret)
		ret = trusty_select_api();
	if (!ret)
		ret = ffa_map_rxtx(ql);
	if (!ret)
		ret = ffa_share_buf(ql);
	if (!ret)
		ret = ql_create_device(ql);
	if (!ret)
		ret = ql_connect(ql, port);
	if (ret)
		trusty_ql_close(ql);
	return ret;
}

int trusty_ql_xchg(struct trusty_ql *ql, const void *req, uint32_t req_len,
		   void *rsp, uint32_t rsp_len)
{
	struct tipc_cmd_hdr *hdr = ql->buf;
	int ret;

	if (req_len > QL_BUF_SIZE - sizeof(*hdr))
		return -EINVAL;
	memcpy(hdr->payload, req, req_len);
	ret = ql_cmd(ql, QL_TIPC_DEV_SEND, req_len);
	if (!ret)
		ret = ql_wait_event(ql, IPC_HANDLE_POLL_MSG);
	if (!ret)
		ret = ql_cmd(ql, QL_TIPC_DEV_RECV, 0);
	if (ret)
		return ret;
	if (hdr->payload_len != rsp_len) {
		pr_err("trusty_ql: response length %u, expected %u\n",
		       hdr->payload_len, rsp_len);
		return -EMSGSIZE;
	}
	memcpy(rsp, hdr->payload, rsp_len);
	return 0;
}

void trusty_ql_close(struct trusty_ql *ql)
{
	struct arm_smccc_res res;

	if (ql->chan)
		ql_cmd(ql, QL_TIPC_DEV_DISCONNECT, 0);
	if (ql->created && ql_dev_call(ql, SMC_SC_SHUTDOWN_QL_TIPC_DEV, QL_BUF_SIZE))
		pr_err("trusty_ql: shutdown device failed\n");
	if (!ql->shared ||
	    !ffa_call("FFA_MEM_RECLAIM", SMC_FC_FFA_MEM_RECLAIM,
		      lower_32_bits(ql->buf_id), upper_32_bits(ql->buf_id), 0, &res))
		free_page((unsigned long)ql->buf);
	if (!ql->mapped ||
	    !ffa_call("FFA_RXTX_UNMAP", SMC_FC_FFA_RXTX_UNMAP, 0, 0, 0, &res)) {
		free_page((unsigned long)ql->rx);
		free_page((unsigned long)ql->tx);
	}
	memset(ql, 0, sizeof(*ql));
}
