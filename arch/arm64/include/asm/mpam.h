/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2025 Arm Ltd. */

#ifndef __ASM__MPAM_H
#define __ASM__MPAM_H

#include <linux/arm_mpam.h>
#include <linux/bitfield.h>
#include <linux/jump_label.h>
#include <linux/percpu.h>
#include <linux/sched.h>

#include <asm/sysreg.h>

DECLARE_STATIC_KEY_FALSE(mpam_enabled);
DECLARE_PER_CPU(u64, arm64_mpam_default);
DECLARE_PER_CPU(u64, arm64_mpam_current);
DECLARE_PER_CPU(u64, arm64_mpam_kernel);
DECLARE_PER_CPU(u64, arm64_mpam_kernel_mask);

/*
 * The value of the MPAM0_EL1 sysreg when a task is in resctrl's default group.
 * This is used by the context switch code to use the resctrl CPU property
 * instead. The value is modified when CDP is enabled/disabled by mounting
 * the resctrl filesystem.
 */
extern u64 arm64_mpam_global_default;

#ifdef CONFIG_ARM64_MPAM
static inline u64 __mpam_regval(u16 partid_d, u16 partid_i, u8 pmg_d, u8 pmg_i)
{
	return FIELD_PREP(MPAM0_EL1_PARTID_D, partid_d) |
	       FIELD_PREP(MPAM0_EL1_PARTID_I, partid_i) |
	       FIELD_PREP(MPAM0_EL1_PMG_D, pmg_d) |
	       FIELD_PREP(MPAM0_EL1_PMG_I, pmg_i);
}

static inline void mpam_set_cpu_defaults(int cpu, u16 partid_d, u16 partid_i,
					 u8 pmg_d, u8 pmg_i)
{
	u64 default_val = __mpam_regval(partid_d, partid_i, pmg_d, pmg_i);

	WRITE_ONCE(per_cpu(arm64_mpam_default, cpu), default_val);
}

/*
 * The resctrl filesystem writes to the partid/pmg values for threads and CPUs,
 * which may race with reads in mpam_thread_switch(). Ensure only one of the old
 * or new values are used. Particular care should be taken with the pmg field as
 * mpam_thread_switch() may read a partid and pmg that don't match, causing this
 * value to be stored with cache allocations, despite being considered 'free' by
 * resctrl.
 */
static inline u64 mpam_get_regval(struct task_struct *tsk)
{
	return READ_ONCE(task_thread_info(tsk)->mpam_partid_pmg);
}

static inline void mpam_set_task_partid_pmg(struct task_struct *tsk,
					    u16 partid_d, u16 partid_i,
					    u8 pmg_d, u8 pmg_i)
{
	u64 regval = __mpam_regval(partid_d, partid_i, pmg_d, pmg_i);

	WRITE_ONCE(task_thread_info(tsk)->mpam_partid_pmg, regval);
}

#define MPAM_KERNEL_PARTID	(MPAM1_EL1_PARTID_D | MPAM1_EL1_PARTID_I)
#define MPAM_KERNEL_PMG		(MPAM1_EL1_PMG_D | MPAM1_EL1_PMG_I)

/*
 * MPAM1_EL1 labels the requests made at EL1 and MPAM0_EL1 those made at
 * EL0. A zero mask makes EL1 use the same PARTID and PMG as EL0.
 */
static inline u64 mpam_get_el1_regval(int cpu, u64 regval)
{
	u64 mask = READ_ONCE(per_cpu(arm64_mpam_kernel_mask, cpu));

	if (!mask) {
		regval |= MPAM1_EL1_MPAMEN;
		return regval;
	}

	regval = (regval & ~mask) |
		 (READ_ONCE(per_cpu(arm64_mpam_kernel, cpu)) & mask);

	return regval | MPAM1_EL1_MPAMEN;
}

/*
 * Set the fields of MPAM1_EL1 selected by the mask from the kernel value,
 * keeping the task's values in the other fields.
 */
static inline void mpam_set_cpu_kernel(u64 regval, u64 mask)
{
	int cpu = smp_processor_id();

	WRITE_ONCE(per_cpu(arm64_mpam_kernel, cpu), regval);
	WRITE_ONCE(per_cpu(arm64_mpam_kernel_mask, cpu), mask);

	regval = READ_ONCE(per_cpu(arm64_mpam_current, cpu));
	write_sysreg_s(mpam_get_el1_regval(cpu, regval), SYS_MPAM1_EL1);
	isb();
}

static inline void mpam_thread_switch(struct task_struct *tsk)
{
	u64 oldregval;
	int cpu = smp_processor_id();
	u64 regval = mpam_get_regval(tsk);

	if (!static_branch_likely(&mpam_enabled))
		return;

	if (regval == READ_ONCE(arm64_mpam_global_default))
		regval = READ_ONCE(per_cpu(arm64_mpam_default, cpu));

	oldregval = READ_ONCE(per_cpu(arm64_mpam_current, cpu));
	if (oldregval == regval)
		return;

	write_sysreg_s(mpam_get_el1_regval(cpu, regval), SYS_MPAM1_EL1);
	if (system_supports_sme())
		write_sysreg_s(regval & (MPAMSM_EL1_PARTID_D | MPAMSM_EL1_PMG_D), SYS_MPAMSM_EL1);
	isb();

	/* Synchronising the EL0 write is left until the ERET to EL0 */
	write_sysreg_s(regval, SYS_MPAM0_EL1);

	WRITE_ONCE(per_cpu(arm64_mpam_current, cpu), regval);
}
#else
static inline void mpam_thread_switch(struct task_struct *tsk) {}
#endif /* CONFIG_ARM64_MPAM */

#endif /* __ASM__MPAM_H */
