/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TRUSTY_QL_H
#define TRUSTY_QL_H

#include <linux/types.h>

struct trusty_ql {
	void *tx;
	void *rx;
	void *buf;
	uint64_t buf_id;
	uint32_t chan;
	uint16_t local_id;
	bool mapped;
	bool shared;
	bool created;
};

int trusty_ql_open(struct trusty_ql *ql, const char *port);
int trusty_ql_xchg(struct trusty_ql *ql, const void *req, uint32_t req_len,
		   void *rsp, uint32_t rsp_len);
void trusty_ql_close(struct trusty_ql *ql);

#endif
