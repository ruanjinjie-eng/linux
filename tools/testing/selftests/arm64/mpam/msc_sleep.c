// SPDX-License-Identifier: GPL-2.0
/*
 * arm_mpam: Save and restore the MSC state across system sleep.
 *
 * The driver only saved and restored MSC state from CPU hotplug callbacks.
 * A hibernation with pm_test=core runs the driver's system sleep callbacks
 * and takes the non-boot CPUs offline; without the fix the MSCs of the
 * still-online boot CPU are never saved or restored and the resctrl
 * workers keep re-enabling monitors during the suspend window.
 *
 * Fixed by commit 210534855505 ("arm_mpam: Save and restore the MSC state
 * across system sleep"), Fixes 09b89d2a72f3.
 */
#include "mpam_common.h"

static bool line_has(const char *line, const char *end, const char *token)
{
	const char *p = strstr(line, token);

	return p && p < end;
}

static int count_window_reenable(const char *trace)
{
	const char *line = trace, *end;
	int in_window = 0, count = 0;

	while ((line = strstr(line, "\n"))) {
		line++;
		end = strchr(line, '\n');
		if (!end)
			end = line + strlen(line);
		if (line_has(line, end, "msus:"))
			in_window = 1;
		if (line_has(line, end, "mres:"))
			in_window = 0;
		if (in_window && line_has(line, end, "mrewr:"))
			count++;
		line = end;
		if (!*line)
			break;
	}
	return count;
}

int main(void)
{
	unsigned long ids[16];
	char buf[256], before[256], path[PATH_MAX];
	static const char probes[] =
		"p:poff mpam_msc_power_off\n"
		"p:pon mpam_msc_power_on\n"
		"p:msus mpam_msc_suspend\n"
		"p:mres mpam_msc_resume\n"
		"p:mrewr write_msmon_ctl_flt_vals\n";
	char *trace;
	int nd, rc, poff, pon, msus, mres, reenable;
	bool ok = true;

	ksft_print_header();
	ksft_set_plan(1);
	mpam_pin_cpu0();

	if (mpam_resctrl_mount(NULL)) {
		ksft_test_result_skip("resctrl MPAM not available\n");
		ksft_finished();
	}
	if (!mpam_path_exists(RESCTRL_PATH "/info/L3_MON/mbm_assign_on_mkdir") ||
	    !mpam_path_exists("/sys/power/pm_test") ||
	    !mpam_path_exists("/sys/power/disk") ||
	    mpam_read_text("/sys/power/state", buf, sizeof(buf)) < 0 ||
	    !strstr(buf, "disk")) {
		mpam_resctrl_umount();
		ksft_test_result_skip("hibernation or MPAM monitoring unavailable\n");
		ksft_finished();
	}

	nd = mpam_schema_domains("L3", ids, ARRAY_SIZE(ids));
	if (nd <= 0 || mpam_try_mkdir(RESCTRL_PATH "/g1") ||
	    mpam_write_l3_schemata("g1", ids, nd, 1)) {
		mpam_resctrl_umount();
		ksft_test_result_fail("failed to set up a resctrl group\n");
		ksft_finished();
	}
	snprintf(path, sizeof(path), "%s/g1/schemata", RESCTRL_PATH);
	if (mpam_read_text(path, before, sizeof(before)) < 0)
		before[0] = '\0';

	if (!mpam_trace_base() ||
	    mpam_trace_append("kprobe_events", probes) ||
	    mpam_trace_write("events/kprobes/enable", "1")) {
		mpam_resctrl_umount();
		ksft_test_result_fail("power management fix not present "
				      "(cannot probe MSC power symbols)\n");
		ksft_finished();
	}
	mpam_trace_clear();

	mpam_write_text("/sys/power/pm_test", "core\n");
	mpam_write_text("/sys/module/hibernate/parameters/pm_test_delay", "2\n");
	mpam_write_text("/sys/power/disk", "shutdown\n");
	rc = mpam_write_text("/sys/power/state", "disk\n");
	mpam_write_text("/sys/power/pm_test", "none\n");
	if (rc) {
		ksft_print_msg("hibernation test failed: %s\n", strerror(-rc));
		ok = false;
	}

	trace = mpam_trace_read();
	if (!trace) {
		ok = false;
	} else {
		poff = mpam_trace_count("poff:");
		pon = mpam_trace_count("pon:");
		msus = mpam_trace_count("msus:");
		mres = mpam_trace_count("mres:");
		reenable = count_window_reenable(trace);
		ksft_print_msg("poff=%d pon=%d msus=%d mres=%d window_reenable=%d\n",
			       poff, pon, msus, mres, reenable);
		if (!poff || !pon || !msus || !mres) {
			ksft_print_msg("system sleep did not save/restore the MSCs\n");
			ok = false;
		}
		if (reenable) {
			ksft_print_msg("a resctrl worker re-enabled a monitor while suspended\n");
			ok = false;
		}
		free(trace);
	}

	snprintf(path, sizeof(path), "%s/g1/schemata", RESCTRL_PATH);
	if (mpam_read_text(path, buf, sizeof(buf)) < 0 ||
	    strcmp(buf, before)) {
		ksft_print_msg("g1 schemata changed across sleep\n");
		ok = false;
	}
	if (mpam_dmesg_has("WARNING:") || mpam_dmesg_has("BUG:"))
		ok = false;

	mpam_resctrl_umount();
	ksft_test_result(ok, "MSC state is saved and restored across system sleep\n");
	ksft_finished();
}
