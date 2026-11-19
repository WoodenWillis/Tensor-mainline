/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_PCIE_ZUMAPRO_H
#define __LINUX_PCIE_ZUMAPRO_H

#include <linux/types.h>

int zumapro_pcie_poweron(int ch_num, int speed, int width);
void zumapro_pcie_poweroff(int ch_num);
int zumapro_pcie_set_msi_ctrl_addr(int ch_num, u64 msi_ctrl_addr);
int zumapro_pcie_get_max_link_speed(int ch_num);
int zumapro_pcie_get_max_link_width(int ch_num);
int zumapro_pcie_chk_link_status(int ch_num);
void zumapro_pcie_set_perst_gpio(int ch_num, bool on);

#endif
