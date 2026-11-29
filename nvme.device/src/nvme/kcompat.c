// SPDX-License-Identifier: GPL-2.0
/*
 * Linux-compat helpers that need concrete freestanding definitions.
 *
 * kcompat.h provides most shims inline or as macros. This file holds
 * the small set of helpers that need a real out-of-line definition.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/timer_protos.h>
#else
#define __NOLIBBASE__
#define EXEC_BASE_NAME SysBase /* a local in every function, from its context's sysBase */
#include <proto/exec.h>
#include <proto/timer.h>
#endif

#include <devices/timer.h>

#include <device.h>
#include <nvme/nvme_core.h>

/*
 * nvme_unix_time_ms - Unix-epoch wall-clock time in milliseconds.
 *
 * Single caller: nvme_configure_timestamp(), which feeds the value to NVMe
 * Set Features(Timestamp) so the device's internal event/error log entries
 * line up with host time.  It runs once per clock setting, so per-call
 * timer.device open/close is fine.
 *
 * Returns 0 while the Amiga clock is not set (see nvme_clock_is_set()) or
 * timer.device cannot be opened.
 *
 * AmigaOS epoch is 1978-01-01 UTC; Unix is 1970-01-01 UTC.
 * Offset = 8 * 365 days + 2 leap days (1972, 1976) = 2922 days
 *        = 252,460,800 seconds.
 */
#define AMIGA_TO_UNIX_EPOCH_SEC  252460800LL

s64 nvme_unix_time_ms(struct ExecBase *SysBase)
{
	struct MsgPort *port = CreateMsgPort();
	if (!port)
		return 0;
	struct timerequest *tr = (struct timerequest *)CreateIORequest(port, sizeof(*tr));
	if (!tr) {
		DeleteMsgPort(port);
		return 0;
	}

	if (OpenDevice((CONST_STRPTR)"timer.device", UNIT_VBLANK, (struct IORequest *)tr, 0) == 0) {
		struct Device *TimerBase = tr->tr_node.io_Device;

		struct timeval tv;
		GetSysTime(&tv);
		CloseDevice((struct IORequest *)tr);
		s64 ms = 0;
		if (tv.tv_secs >= NVME_CLOCK_SET_AFTER)
			ms = ((s64)tv.tv_secs + AMIGA_TO_UNIX_EPOCH_SEC) * 1000LL
			   + (s64)tv.tv_micro / 1000LL;
		DeleteIORequest((struct IORequest *)tr);
		DeleteMsgPort(port);
		return ms;
	}

	DeleteIORequest((struct IORequest *)tr);
	DeleteMsgPort(port);
	return 0;
}

/*
 * nvme_clock_is_set - whether the Amiga clock holds a real date yet.
 *
 * Until the clock is loaded at boot, the system time counts from
 * 1 January 1978; any time before NVME_CLOCK_SET_AFTER counts as not set.
 * For the unit task's periodic check (nvme_timestamp_tick), which has
 * timer.device open already.
 *
 * @TimerBase: an open timer.device
 * Returns: TRUE once the system time is past NVME_CLOCK_SET_AFTER
 */
BOOL nvme_clock_is_set(struct Device *TimerBase)
{
	struct timeval now;
	GetSysTime(&now);
	return now.tv_secs >= NVME_CLOCK_SET_AFTER;
}
