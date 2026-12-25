// SPDX-License-Identifier: GPL-2.0
/*
 * arm_mpam: resctrl: Only enable CDP on a resource that supports it.
 *
 * Mounting with -o cdpl2 on a platform whose L2 has no MPAM cache controls
 * enabled system-wide CDP emulation without halving the CLOSIDs, so groups
 * could be created with PARTIDs past the end of the MSC and reading their
 * monitors triggered MSMONCFG_ID_RANGE and disabled MPAM.
 *
 * Fixed by commit b67d391724a4 ("arm_mpam: resctrl: Only enable CDP on a
 * resource that supports it"), Fixes 6789fb99282c.
 */
#include "mpam_common.h"

int main(void)
{
	unsigned int closids_p, rmids_p, closids_r, rmids_r;
	char path[PATH_MAX], buf[1024];
	int i, rc;
	bool ok = true;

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
	mpam_resctrl_umount();

	rc = mpam_resctrl_mount("cdpl2");
	if (rc) {
		int err = errno;

		ksft_print_msg("cdpl2 mount refused (%s)\n", strerror(err));
		/* A refusal must leave the system usable. */
		if (mpam_resctrl_mount(NULL)) {
			ksft_test_result_fail("plain remount after refused cdpl2 failed\n");
			ksft_finished();
		}
		if (mpam_info_u32("L3", "num_closids", &closids_r) ||
		    mpam_info_u32("L3_MON", "num_rmids", &rmids_r) ||
		    closids_r != closids_p || rmids_r != rmids_p) {
			ksft_print_msg("state changed after refused cdpl2: %u/%u -> %u/%u\n",
				       closids_p, rmids_p, closids_r, rmids_r);
			ok = false;
		}
		mpam_resctrl_umount();
		ksft_test_result(ok, "CDP is not enabled on an incapable resource\n");
		ksft_finished();
	}

	/* The mount succeeded: either L2 supports CDP, or the bug is present. */
	ksft_print_msg("cdpl2 mount succeeded\n");
	if (mpam_info_u32("L3", "num_closids", &closids_r)) {
		mpam_resctrl_umount();
		ksft_test_result_fail("cannot read L3 num_closids after cdpl2 mount\n");
		ksft_finished();
	}
	for (i = 1; i < (int)closids_r; i++) {
		snprintf(path, sizeof(path), "%s/g%d", RESCTRL_PATH, i);
		if (mpam_try_mkdir(path))
			break;
		snprintf(path, sizeof(path), "%s/g%d/schemata", RESCTRL_PATH, i);
		mpam_write_text(path, "L3:0=f\n");
	}
	/* Reading a monitor configures one with the group's PARTID. */
	{
		unsigned long doms[16];
		int nd = mpam_mon_domains(doms, ARRAY_SIZE(doms));

		for (i = 0; i < nd; i++) {
			snprintf(path, sizeof(path),
				 "%s/g1/mon_data/mon_L3_%lu/llc_occupancy",
				 RESCTRL_PATH, doms[i]);
			mpam_read_text(path, buf, sizeof(buf));
		}
	}
	usleep(1500 * 1000);
	if (mpam_dmesg_has("error irq from msc") ||
	    mpam_dmesg_has("MPAM disabled")) {
		ksft_print_msg("cdpl2 use triggered an MPAM error\n");
		ok = false;
	}
	mpam_resctrl_umount();
	ksft_test_result(ok, "CDP only enabled on a capable resource\n");
	ksft_finished();
}
