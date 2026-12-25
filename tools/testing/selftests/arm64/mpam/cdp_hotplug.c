// SPDX-License-Identifier: GPL-2.0
/*
 * arm_mpam: resctrl: Don't free a linked domain when CDP hides the MBA
 * controls.
 *
 * resctrl_arch_set_cdp_enabled() clears the MBA alloc_capable while CDP is
 * enabled.  The domain lifetime used that toggled value to decide whether
 * a domain had a control part, so a CPU offline during CDP freed the MBA
 * domain without unlinking it from r->ctrl_domains.  The next hotplug
 * walked the freed domain and dereferenced a NULL ctrl_comp. CPU hotplug
 * raced with CDP mount/unmount reproduces it.
 *
 * Fixed by commit a22e28469a40 ("arm_mpam: resctrl: Don't free a linked
 * domain when CDP hides the MBA controls"), Fixes 6789fb99282c.
 */
#include "mpam_common.h"

int main(void)
{
	unsigned int closids;
	char path[PATH_MAX];
	pid_t toggler;
	int i;
	bool ok = true;

	ksft_print_header();
	ksft_set_plan(1);
	mpam_pin_cpu0();

	if (mpam_resctrl_mount(NULL)) {
		ksft_test_result_skip("resctrl MPAM not available\n");
		ksft_finished();
	}
	if (mpam_info_u32("L3", "num_closids", &closids) || closids < 2) {
		mpam_resctrl_umount();
		ksft_test_result_skip("CDP needs at least two CLOSIDs\n");
		ksft_finished();
	}
	mpam_resctrl_umount();

	if (!mpam_path_exists("/sys/devices/system/cpu/cpu1/online")) {
		ksft_test_result_skip("CPU 1 cannot be hotplugged\n");
		ksft_finished();
	}

	toggler = fork();
	if (toggler < 0) {
		ksft_test_result_fail("fork failed: %s\n", strerror(errno));
		ksft_finished();
	}
	if (toggler == 0) {
		mpam_pin_cpu0();
		for (i = 0; i < 200; i++) {
			mpam_cpu_online_set(1, 0);
			mpam_cpu_online_set(1, 1);
			usleep(10 * 1000);
		}
		_exit(0);
	}

	for (i = 0; i < 24; i++) {
		if (!mpam_resctrl_mount("cdp")) {
			usleep(5 * 1000);
			mpam_resctrl_umount();
		}
		usleep(5 * 1000);
	}
	waitpid(toggler, NULL, 0);
	mpam_cpu_online_set(1, 1);

	if (mpam_dmesg_has("Unable to handle kernel") ||
	    mpam_dmesg_has("Kernel panic") ||
	    mpam_dmesg_has("WARNING:") || mpam_dmesg_has("BUG:")) {
		ksft_print_msg("kernel reported a fault during CDP/hotplug churn\n");
		ok = false;
	}

	if (mpam_resctrl_mount(NULL)) {
		ksft_print_msg("plain mount after churn failed\n");
		ok = false;
	} else {
		mpam_set_root_min_share();
		mpam_set_threshold_limit();
		if (mpam_mkdir_retry(RESCTRL_PATH "/g1", 10) ||
		    mpam_mkdir_retry(RESCTRL_PATH "/g1/mon_groups/m", 10)) {
			ksft_print_msg("monitor group creation failed after churn: %s\n",
				       strerror(errno));
			ok = false;
		} else {
			snprintf(path, sizeof(path),
				 "%s/g1/mon_groups/m/mon_data", RESCTRL_PATH);
			if (!mpam_path_exists(path)) {
				ksft_print_msg("monitor data missing after churn\n");
				ok = false;
			}
		}
		mpam_resctrl_umount();
	}

	ksft_test_result(ok, "CDP hides MBA controls without breaking domain lifetime\n");
	ksft_finished();
}
