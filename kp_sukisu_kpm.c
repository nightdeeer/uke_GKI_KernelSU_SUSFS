// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * SukiSU KPM bridge for the KernelPatch LKM.
 *
 * SukiSU's kernel/extension/kpm/bridge.c calls __arm64_sys_truncate directly
 * with a synthetic EL1h pt_regs: x0/x6/x7 are public protocol tags and x8 is
 * the ABI version.  That call never enters the EL0 syscall dispatcher, so the
 * KP syscall-table hook (kp_supercall_install) cannot see it.  We install an
 * inline hook on the handler entry and route matching frames to the KP KPM
 * loader.
 *
 * ABI v2, kept in sync with SukiSU extension/kpm/bridge.h.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <asm/ptrace.h>

/* hook.h pulls in <log.h> itself, and lkm/include/kp_lkm.h defines the very
 * same logki/logkw macros, so including both trips -Werror=macro-redefined.
 * Mirror only the version code we need instead of the whole header.
 */
#include <hook.h>
#include "../infra/symbol_resolver.h"
#include "../kpm/module.h"

#ifndef KP_LKM_MAJOR
#define KP_LKM_MAJOR 0
#endif
#ifndef KP_LKM_MINOR
#define KP_LKM_MINOR 13
#endif
#ifndef KP_LKM_PATCH
#define KP_LKM_PATCH 3
#endif
#define SUKISU_KPVER ((KP_LKM_MAJOR << 16) | (KP_LKM_MINOR << 8) | KP_LKM_PATCH)

#define SUKISU_KPM_MAGIC1      0x53554b504d000002UL
#define SUKISU_KPM_MAGIC2      0x4b504d4252494447UL
#define SUKISU_KPM_MAGIC3      0x53554b494e544552UL
#define SUKISU_KPM_ABI_VERSION 2
#define SUKISU_KPM_OUTPUT_MAX  4096

enum sukisu_kpm_op {
	SUKISU_KPM_PROBE = 0,
	SUKISU_KPM_LOAD = 1,
	SUKISU_KPM_UNLOAD = 2,
	SUKISU_KPM_NUM = 3,
	SUKISU_KPM_LIST = 4,
	SUKISU_KPM_INFO = 5,
	SUKISU_KPM_CONTROL = 6,
	SUKISU_KPM_VERSION = 7,
	SUKISU_KPM_LOAD_EVENT = 8,
};

static long sukisu_kpm_dispatch(unsigned long op, unsigned long a1,
				unsigned long a2, unsigned long a3,
				unsigned long a4)
{
	char *out;
	long cap, rc = 0;

	switch (op) {
	case SUKISU_KPM_PROBE:
		if (a1 || a2 || a3 || a4)
			return -EINVAL;
		return SUKISU_KPM_ABI_VERSION;

	case SUKISU_KPM_LOAD:
		if (a4 || !a1)
			return -EINVAL;
		return kp_load_module_path((const char *)a1, (const char *)a2,
					   (void __user *)a3);

	case SUKISU_KPM_UNLOAD:
		if (a3 || a4 || !a1)
			return -EINVAL;
		return kp_unload_module((const char *)a1, (void __user *)a2);

	case SUKISU_KPM_NUM:
		if (a1 || a2 || a3 || a4)
			return -EINVAL;
		return kp_get_module_nums();

	case SUKISU_KPM_LIST:
	case SUKISU_KPM_INFO:
	case SUKISU_KPM_VERSION:
		if (a4 || (op != SUKISU_KPM_INFO && a3))
			return -EINVAL;
		out = (char *)(op == SUKISU_KPM_INFO ? a2 : a1);
		cap = (long)(op == SUKISU_KPM_INFO ? a3 : a2);
		if (!out || cap <= 0 || cap > SUKISU_KPM_OUTPUT_MAX)
			return -EINVAL;
		out[0] = '\0';
		if (op == SUKISU_KPM_LIST)
			return kp_list_modules(out, (int)cap);
		if (op == SUKISU_KPM_INFO) {
			if (!a1)
				return -EINVAL;
			rc = kp_get_module_info((const char *)a1, out, (int)cap);
			if (rc >= cap)
				rc = cap - 1;
		} else {
			rc = snprintf(out, (size_t)cap, "%x", (unsigned)SUKISU_KPVER);
		}
		return rc >= cap ? -ENOBUFS : rc;

	case SUKISU_KPM_CONTROL:
		if (!a1 || !a2 || a4 > SUKISU_KPM_OUTPUT_MAX || (a4 && !a3))
			return -EINVAL;
		return kp_module_control0((const char *)a1, (const char *)a2,
					  (char __user *)a3, (int)a4);

	case SUKISU_KPM_LOAD_EVENT:
		/* KP's LKM has no path+event loader; ksud falls back to LOAD. */
		return -EOPNOTSUPP;

	default:
		return -EOPNOTSUPP;
	}
}

static void sukisu_before_truncate(hook_fargs1_t *fargs, void *udata)
{
	struct pt_regs *regs = (struct pt_regs *)fargs->arg0;
	int i;

	(void)udata;
	if (!regs)
		return;
	/* EL0 calls must keep running the original truncate. */
	if ((regs->pstate & 0xf) != PSR_MODE_EL1h)
		return;
	if (regs->regs[0] != SUKISU_KPM_MAGIC1)
		return;

	/* Fail closed before dereferencing any operation argument. */
	fargs->skip_origin = 1;
	fargs->ret = (uint64_t)(long)-EPROTO;

	if (regs->regs[6] != SUKISU_KPM_MAGIC2 ||
	    regs->regs[7] != SUKISU_KPM_MAGIC3 ||
	    regs->regs[8] != SUKISU_KPM_ABI_VERSION)
		return;
	for (i = 9; i < 31; i++)
		if (regs->regs[i])
			return;

	fargs->ret = (uint64_t)sukisu_kpm_dispatch(regs->regs[1], regs->regs[2],
						   regs->regs[3], regs->regs[4],
						   regs->regs[5]);
}

int sukisu_kpm_hook_install(void)
{
	unsigned long addr;
	hook_err_t rc;

	addr = kp_resolve_symbol("__arm64_sys_truncate");
	if (!addr)
		addr = kp_resolve_symbol("__arm64_sys_truncate.cfi_jt");
	if (!addr)
		addr = kp_resolve_symbol("__arm64_sys_truncate.cfi");
	if (!addr) {
		logkw("sukisu-kpm: __arm64_sys_truncate not found\n");
		return -ENOENT;
	}

	rc = hook_wrap1((void *)addr, sukisu_before_truncate, 0, 0);
	if (rc) {
		logkw("sukisu-kpm: hook failed rc=%d\n", (int)rc);
		return -EINVAL;
	}

	logki("sukisu-kpm: bridge installed on __arm64_sys_truncate (%lx)\n", addr);
	return 0;
}
