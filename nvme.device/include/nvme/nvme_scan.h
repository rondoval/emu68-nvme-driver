// SPDX-License-Identifier: GPL-2.0-only
#ifndef NVME_SCAN_H
#define NVME_SCAN_H

struct NVMeController;

/*
 * nvme_scan_namespaces - AdminWorker's job that (re)scans the controller's
 * namespaces.  Asked for with nvme_admin_queue(ctrl, NVME_ADMIN_SCAN) from
 * AEN handling, post-reset, and passthrough commands that change namespaces.
 */
void nvme_scan_namespaces(struct NVMeController *ctrl);

/*
 * nvme_remove_namespaces - tear down and remove all namespaces.
 * Called from controller teardown.
 */
void nvme_remove_namespaces(struct NVMeController *ctrl);

#endif /* NVME_SCAN_H */
