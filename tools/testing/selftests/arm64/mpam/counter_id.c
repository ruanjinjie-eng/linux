// SPDX-License-Identifier: GPL-2.0
/*
 * arm_mpam: resctrl: Choose the mbm monitor index using the cntr_id from
 * resctrl.
 *
 * On MPAM the MBM counter ID is per monitor domain.  The driver used to
 * ignore the counter ID resctrl passed to resctrl_arch_cntr_read() and
 * selected the hardware monitor with a per-class mbwu_idx_to_mon[] table
 * filled by the last assignment, so a group with different counter IDs on
 * different domains read the same monitor on both.
 *
 * Fixed by commit ec10964da59b ("arm_mpam: resctrl: Choose the mbm monitor
 * index using the cntr_id from resctrl").
 *
 * The test gives a group counter 1 on the first domain and counter 0 on
 * the second, reads its mbm_total_bytes on both, and checks with a kprobe
 * on mpam_msmon_read() which hardware monitor each read used.  The same is
 * repeated with CDP, where each counter maps to a code and a data monitor.
 */
#include "mpam_common.h"

struct mon_read_hit {
	unsigned long comp;
	int mon;
	int partid;
};

static int parse_hits(const char *buf, struct mon_read_hit *hits, int max)
{
	const char *line = buf;
	int n = 0;

	while ((line = strstr(line, "mpamrd:"))) {
		const char *end = strchr(line, '\n');
		char tmp[512];
		const char *c, *m, *p;
		int len;

		if (!end)
			end = line + strlen(line);
		len = end - line;
		if (len >= (int)sizeof(tmp))
			len = sizeof(tmp) - 1;
		memcpy(tmp, line, len);
		tmp[len] = '\0';

		c = strstr(tmp, "comp=");
		m = strstr(tmp, "mon=");
		p = strstr(tmp, "partid=");
		if (c && m && p && n < max) {
			hits[n].comp = strtoul(c + 5, NULL, 10);
			hits[n].mon = atoi(m + 4);
			hits[n].partid = atoi(p + 7);
			n++;
		}
		line = end;
	}
	return n;
}

static int read_and_capture(const char *path, struct mon_read_hit *hits, int max)
{
	char buf[64] = { 0 };
	char *trace;
	int n;

	mpam_trace_clear();
	if (mpam_read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	usleep(200 * 1000);
	trace = mpam_trace_read();
	if (!trace)
		return -1;
	n = parse_hits(trace, hits, max);
	free(trace);
	return n;
}

static bool check_plain(unsigned long *doms, int nd)
{
	struct mon_read_hit hits[32];
	char path[PATH_MAX], buf[256], last[256];
	int n, i, total, assigned;
	bool ok = true;

	if (mpam_try_mkdir(RESCTRL_PATH "/g1")) {
		ksft_print_msg("mkdir g1 failed: %s\n", strerror(errno));
		return false;
	}
	if (mpam_count_assigned("", &total, &assigned) ||
	    assigned != total || total == 0) {
		ksft_print_msg("root not assigned on both domains (%d/%d)\n",
			       assigned, total);
		return false;
	}
	if (mpam_count_assigned("g1", &total, &assigned) ||
	    assigned != total || total == 0) {
		ksft_print_msg("g1 not assigned on both domains (%d/%d)\n",
			       assigned, total);
		return false;
	}

	snprintf(buf, sizeof(buf), "mbm_total_bytes:%lu=_\n", doms[1]);
	if (mpam_write_text(RESCTRL_PATH "/mbm_L3_assignments", buf)) {
		ksft_print_msg("unassign root on domain %lu failed\n", doms[1]);
		return false;
	}
	if (mpam_write_text(RESCTRL_PATH "/g1/mbm_L3_assignments", buf)) {
		ksft_print_msg("unassign g1 on domain %lu failed\n", doms[1]);
		return false;
	}
	snprintf(buf, sizeof(buf), "mbm_total_bytes:%lu=e\n", doms[1]);
	if (mpam_write_text(RESCTRL_PATH "/g1/mbm_L3_assignments", buf)) {
		mpam_read_last_cmd(last, sizeof(last));
		ksft_print_msg("assign g1 on domain %lu failed: %s\n",
			       doms[1], last);
		return false;
	}
	mpam_count_assigned("", &total, &assigned);
	if (assigned != total - 1) {
		ksft_print_msg("root should have one domain unassigned (%d/%d)\n",
			       assigned, total);
		ok = false;
	}
	mpam_count_assigned("g1", &total, &assigned);
	if (assigned != total) {
		ksft_print_msg("g1 should be assigned on both domains (%d/%d)\n",
			       assigned, total);
		ok = false;
	}

	/* Domain 0: g1 uses counter 1 -> hardware monitor 1, PARTID 1. */
	snprintf(path, sizeof(path),
		 "%s/g1/mon_data/mon_L3_%lu/mbm_total_bytes",
		 RESCTRL_PATH, doms[0]);
	n = read_and_capture(path, hits, ARRAY_SIZE(hits));
	if (n <= 0) {
		ksft_print_msg("no monitor read captured on domain %lu\n", doms[0]);
		return false;
	}
	i = 0;
	for (int k = 0; k < n; k++) {
		if (hits[k].comp != doms[0] || hits[k].partid != 1)
			continue;
		i++;
		if (hits[k].mon != 1) {
			ksft_print_msg("domain %lu read monitor %d, expected 1\n",
				       doms[0], hits[k].mon);
			ok = false;
		}
	}
	if (!i) {
		ksft_print_msg("g1 read on domain %lu not captured\n", doms[0]);
		ok = false;
	}

	/* Domain 1: g1 uses counter 0 -> hardware monitor 0. */
	snprintf(path, sizeof(path),
		 "%s/g1/mon_data/mon_L3_%lu/mbm_total_bytes",
		 RESCTRL_PATH, doms[1]);
	n = read_and_capture(path, hits, ARRAY_SIZE(hits));
	if (n <= 0) {
		ksft_print_msg("no monitor read captured on domain %lu\n", doms[1]);
		return false;
	}
	i = 0;
	for (int k = 0; k < n; k++) {
		if (hits[k].comp != doms[1] || hits[k].partid != 1)
			continue;
		i++;
		if (hits[k].mon != 0) {
			ksft_print_msg("domain %lu read monitor %d, expected 0\n",
				       doms[1], hits[k].mon);
			ok = false;
		}
	}
	if (!i) {
		ksft_print_msg("g1 read on domain %lu not captured\n", doms[1]);
		ok = false;
	}
	(void)nd;
	return ok;
}

static bool check_cdp(unsigned long *doms, int nd)
{
	struct mon_read_hit hits[32];
	char path[PATH_MAX], buf[256], last[256];
	int n, total, assigned;
	bool ok = true;

	mpam_set_threshold_limit();
	if (mpam_mkdir_retry(RESCTRL_PATH "/g2", MPAM_TIMEOUT)) {
		ksft_print_msg("mkdir g2 failed: %s\n", strerror(errno));
		return false;
	}
	if (mpam_count_assigned("", &total, &assigned) ||
	    assigned != total || total == 0) {
		ksft_print_msg("root not assigned under CDP (%d/%d)\n",
			       assigned, total);
		return false;
	}
	if (mpam_count_assigned("g2", &total, &assigned) ||
	    assigned != total || total == 0) {
		ksft_print_msg("g2 not assigned under CDP (%d/%d)\n",
			       assigned, total);
		return false;
	}

	snprintf(buf, sizeof(buf), "mbm_total_bytes:%lu=_\n", doms[1]);
	if (mpam_write_text(RESCTRL_PATH "/mbm_L3_assignments", buf) ||
	    mpam_write_text(RESCTRL_PATH "/g2/mbm_L3_assignments", buf)) {
		ksft_print_msg("CDP unassign failed\n");
		return false;
	}
	snprintf(buf, sizeof(buf), "mbm_total_bytes:%lu=e\n", doms[1]);
	if (mpam_write_text(RESCTRL_PATH "/g2/mbm_L3_assignments", buf)) {
		mpam_read_last_cmd(last, sizeof(last));
		ksft_print_msg("CDP reassign failed: %s\n", last);
		return false;
	}

	/* g2 is the second group: CLOSID 1 -> code PARTID 3, data PARTID 2. */
	for (int d = 0; d < nd && d < 2; d++) {
		int want_code = d == 0 ? 3 : 1;
		int want_data = d == 0 ? 2 : 0;
		int seen_code = 0, seen_data = 0;

		snprintf(path, sizeof(path),
			 "%s/g2/mon_data/mon_L3_%lu/mbm_total_bytes",
			 RESCTRL_PATH, doms[d]);
		n = read_and_capture(path, hits, ARRAY_SIZE(hits));
		if (n <= 0) {
			ksft_print_msg("no CDP monitor read captured on domain %lu\n",
				       doms[d]);
			return false;
		}
		for (int k = 0; k < n; k++) {
			if (hits[k].comp != doms[d])
				continue;
			if (hits[k].partid == 3) {
				seen_code++;
				if (hits[k].mon != want_code) {
					ksft_print_msg("domain %lu code read monitor %d, expected %d\n",
						       doms[d], hits[k].mon,
						       want_code);
					ok = false;
				}
			} else if (hits[k].partid == 2) {
				seen_data++;
				if (hits[k].mon != want_data) {
					ksft_print_msg("domain %lu data read monitor %d, expected %d\n",
						       doms[d], hits[k].mon,
						       want_data);
					ok = false;
				}
			}
		}
		if (!seen_code || !seen_data) {
			ksft_print_msg("domain %lu missing code/data reads (%d/%d)\n",
				       doms[d], seen_code, seen_data);
			ok = false;
		}
	}
	return ok;
}

int main(void)
{
	unsigned long doms[16];
	unsigned int cntrs;
	char probe[] = "p:mpamrd mpam_msmon_read comp=+0(%x0):u32 "
		       "mon=+0(%x1):u32 partid=+8(%x1):u32 pmg=+4(%x1):u8\n";
	bool ok = true;
	int nd;

	ksft_print_header();
	ksft_set_plan(1);
	mpam_pin_cpu0();

	if (mpam_resctrl_mount(NULL)) {
		ksft_test_result_skip("resctrl MPAM not available\n");
		ksft_finished();
	}
	if (!mpam_path_exists(RESCTRL_PATH "/info/L3_MON/mbm_assign_on_mkdir") ||
	    mpam_info_u32("L3_MON", "num_mbm_cntrs", &cntrs) ||
	    !mpam_trace_base()) {
		mpam_resctrl_umount();
		ksft_test_result_skip("assignable MBM counters or tracefs unavailable\n");
		ksft_finished();
	}
	nd = mpam_mon_domains(doms, ARRAY_SIZE(doms));
	if (nd < 2) {
		mpam_resctrl_umount();
		ksft_test_result_skip("need two L3 monitor domains\n");
		ksft_finished();
	}

	mpam_drain_limbo();

	if (mpam_trace_append("kprobe_events", probe) ||
	    mpam_trace_write("events/kprobes/mpamrd/enable", "1")) {
		mpam_resctrl_umount();
		ksft_test_result_skip("cannot install mpam_msmon_read kprobe\n");
		ksft_finished();
	}
	nd = mpam_mon_domains(doms, ARRAY_SIZE(doms));
	if (nd < 2) {
		mpam_resctrl_umount();
		ksft_test_result_fail("monitor domains disappeared\n");
		ksft_finished();
	}

	ok = check_plain(doms, nd);

	/* CDP variant. */
	mpam_resctrl_umount();
	if (mpam_resctrl_mount("cdp")) {
		ksft_print_msg("CDP mount unavailable, skipping CDP checks\n");
	} else {
		nd = mpam_mon_domains(doms, ARRAY_SIZE(doms));
		if (nd >= 2)
			ok = check_cdp(doms, nd) && ok;
		mpam_resctrl_umount();
	}

	ksft_test_result(ok, "MBM monitor follows the assigned counter ID\n");
	ksft_finished();
}
