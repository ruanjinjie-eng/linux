// SPDX-License-Identifier: GPL-2.0
/*
 * arm_mpam: resctrl: Leave CDP off when there are too few PARTIDs.
 *
 * Enabling CDP requires at least 2 PARTIDs.  The driver used to record
 * CDP as enabled, halve the monitor count and turn off the MBA control
 * before returning -EINVAL for a single-PARTID platform, leaving resctrl
 * and the driver out of step after the failed mount.
 *
 * Fixed by commit 607e4e41e82a ("arm_mpam: resctrl: Leave CDP off when
 * there are too few PARTIDs"), Fixes 6789fb99282c.
 */
#include "mpam_common.h"

int main(void)
{
	unsigned int closids_p, rmids_p, closids_r, rmids_r;
	bool has_mb, has_mb_after;
	int rc;

	ksft_print_header();
	ksft_set_plan(1);

	if (mpam_resctrl_mount(NULL)) {
		ksft_test_result_skip("resctrl MPAM not available\n");
		ksft_finished();
	}
	if (mpam_info_u32("L3", "num_closids", &closids_p) ||
	    mpam_info_u32("L3_MON", "num_rmids", &rmids_p)) {
		mpam_resctrl_umount();
		ksft_test_result_skip("L3 control or monitoring not available\n");
		ksft_finished();
	}
	if (closids_p != 1) {
		ksft_print_msg("platform has %u CLOSIDs, test needs one PARTID\n",
			       closids_p);
		mpam_resctrl_umount();
		ksft_test_result_skip("platform has more than one PARTID\n");
		ksft_finished();
	}
	has_mb = mpam_path_exists(RESCTRL_PATH "/info/MB");
	mpam_resctrl_umount();

	rc = mpam_resctrl_mount("cdp");
	if (!rc) {
		ksft_print_msg("CDP mount unexpectedly succeeded\n");
		mpam_resctrl_umount();
		ksft_test_result_fail("CDP enabled with one PARTID\n");
		ksft_finished();
	}
	ksft_print_msg("CDP mount refused (%s)\n", strerror(errno));

	/* The refused enable must not have changed the driver state. */
	if (mpam_resctrl_mount(NULL)) {
		ksft_test_result_fail("plain remount failed after refused CDP\n");
		ksft_finished();
	}
	if (mpam_info_u32("L3", "num_closids", &closids_r) ||
	    mpam_info_u32("L3_MON", "num_rmids", &rmids_r)) {
		mpam_resctrl_umount();
		ksft_test_result_fail("cannot read state after refused CDP\n");
		ksft_finished();
	}
	has_mb_after = mpam_path_exists(RESCTRL_PATH "/info/MB");
	mpam_resctrl_umount();

	if (closids_r != closids_p || rmids_r != rmids_p) {
		ksft_print_msg("state changed after refused CDP: %u/%u -> %u/%u\n",
			       closids_p, rmids_p, closids_r, rmids_r);
		ksft_test_result_fail("failed CDP enable corrupted state\n");
		ksft_finished();
	}
	if (has_mb && !has_mb_after) {
		ksft_test_result_fail("MB resource hidden after refused CDP\n");
		ksft_finished();
	}
	ksft_test_result(true, "CDP stays off when there are too few PARTIDs\n");
	ksft_finished();
}
