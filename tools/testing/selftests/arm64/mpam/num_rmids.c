// SPDX-License-Identifier: GPL-2.0
/*
 * arm_mpam: resctrl: Limit num_rmids to the CLOSIDs in use.
 *
 * The number of RMIDs resctrl can allocate is (pmg_max + 1) times the
 * number of CLOSIDs in use.  The driver used to advertise the whole
 * PARTID/PMG space, which is too high when CDP is enabled on an odd number
 * of PARTIDs (resctrl halves the CLOSID count rounding down while the
 * driver halved the whole RMID space) and on monitor-only systems.
 *
 * Fixed by commit 711046e92a07 ("arm_mpam: resctrl: Limit num_rmids to
 * the CLOSIDs in use"), Fixes 264c285999fc.
 */
#include "mpam_common.h"

int main(void)
{
	unsigned int closids_p, rmids_p, closids_c, rmids_c;
	unsigned int ratio;

	ksft_print_header();
	ksft_set_plan(1);

	if (mpam_resctrl_mount(NULL)) {
		ksft_test_result_skip("resctrl MPAM not available\n");
		ksft_finished();
	}
	if (mpam_info_u32("L3", "num_closids", &closids_p) ||
	    mpam_info_u32("L3_MON", "num_rmids", &rmids_p) ||
	    !closids_p) {
		mpam_resctrl_umount();
		ksft_test_result_skip("L3 control or monitoring not available\n");
		ksft_finished();
	}
	if (rmids_p < closids_p || rmids_p % closids_p) {
		ksft_print_msg("plain: %u RMIDs for %u CLOSIDs\n",
			       rmids_p, closids_p);
		mpam_resctrl_umount();
		ksft_test_result_fail("num_rmids is not a multiple of num_closids\n");
		ksft_finished();
	}
	ratio = rmids_p / closids_p;
	ksft_print_msg("plain: %u CLOSIDs, %u RMIDs (%u per CLOSID)\n",
		       closids_p, rmids_p, ratio);

	mpam_resctrl_umount();
	if (mpam_resctrl_mount("cdp")) {
		ksft_print_msg("CDP mount unavailable, skipping\n");
		ksft_test_result_skip("CDP is not supported\n");
		ksft_finished();
	}

	if (mpam_info_u32("L3DATA", "num_closids", &closids_c) &&
	    mpam_info_u32("L3CODE", "num_closids", &closids_c)) {
		mpam_resctrl_umount();
		ksft_test_result_fail("cannot read CDP num_closids\n");
		ksft_finished();
	}
	if (mpam_info_u32("L3_MON", "num_rmids", &rmids_c)) {
		mpam_resctrl_umount();
		ksft_test_result_fail("cannot read CDP num_rmids\n");
		ksft_finished();
	}
	ksft_print_msg("cdp: %u CLOSIDs, %u RMIDs\n", closids_c, rmids_c);

	mpam_resctrl_umount();

	if (closids_c != closids_p / 2) {
		ksft_print_msg("CDP CLOSID count is %u, expected %u\n",
			       closids_c, closids_p / 2);
		ksft_test_result_fail("unexpected CDP CLOSID count\n");
		ksft_finished();
	}
	if (rmids_c != ratio * closids_c) {
		ksft_print_msg("CDP reports %u RMIDs, expected %u (%u x %u)\n",
			       rmids_c, ratio * closids_c, ratio, closids_c);
		ksft_test_result_fail("num_rmids does not match the CLOSIDs in use\n");
		ksft_finished();
	}
	ksft_test_result(true, "num_rmids matches the CLOSIDs in use\n");
	ksft_finished();
}
