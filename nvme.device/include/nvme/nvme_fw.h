// SPDX-License-Identifier: GPL-2.0-only
#ifndef NVME_FW_H
#define NVME_FW_H

struct NVMeController;

/*
 * nvme_fw_act_work - poll for firmware-activation completion and
 * refresh cached FW revision.  AdminWorker's job after a Firmware
 * Activation Starting AEN (nvme_admin_queue(ctrl, NVME_ADMIN_FW_ACT)).
 */
void nvme_fw_act_work(struct NVMeController *ctrl);

#endif /* NVME_FW_H */
