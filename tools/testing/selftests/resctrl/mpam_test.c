// SPDX-License-Identifier: GPL-2.0
/*
 * MPAM resctrl regression tests.
 *
 * Each test covers one bug fix in the resctrl MPAM support. The fixing
 * commit or patch series is noted above each test.
 */
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include "resctrl.h"

#define MPAM_TEST_TIMEOUT	30

static int read_text(const char *path, char *buf, size_t size)
{
	int fd, n;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno;
	n = read(fd, buf, size - 1);
	if (n < 0) {
		int err = errno;

		close(fd);
		return -err;
	}
	buf[n] = '\0';
	close(fd);
	return n;
}

static int write_text(const char *path, const char *text)
{
	int fd, ret = 0;
	size_t len = strlen(text);
	ssize_t n;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -errno;
	n = write(fd, text, len);
	if (n < 0)
		ret = -errno;
	else if ((size_t)n != len)
		ret = -EIO;
	close(fd);
	return ret;
}

static int try_mkdir(const char *path)
{
	if (!mkdir(path, 0755))
		return 0;
	return errno;
}

static int try_rmdir(const char *path)
{
	if (!rmdir(path))
		return 0;
	return errno;
}

static bool path_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0;
}

static void read_last_cmd(char *buf, size_t size)
{
	int n;

	n = read_text(RESCTRL_PATH "/info/last_cmd_status", buf, size);
	if (n < 0) {
		buf[0] = '\0';
		return;
	}
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
}

static int get_schema_domains(const char *schema, unsigned long *ids, int max)
{
	char buf[4096], *line, *save;
	int count = 0, len = strlen(schema);

	if (read_text(RESCTRL_PATH "/schemata", buf, sizeof(buf)) < 0)
		return -1;

	line = strtok_r(buf, "\n", &save);
	while (line) {
		char *p = line;

		while (*p == ' ' || *p == '\t')
			p++;
		if (!strncmp(p, schema, len) && p[len] == ':') {
			p += len + 1;
			while (*p && count < max) {
				char *sep;

				ids[count++] = strtoul(p, &sep, 10);
				if (*sep != '=')
					break;
				p = strchr(sep, ';');
				if (!p)
					break;
				p++;
			}
			break;
		}
		line = strtok_r(NULL, "\n", &save);
	}
	return count;
}

static int write_l3_schemata(const char *group, unsigned long *ids, int n,
			     unsigned long mask)
{
	char buf[1024], path[PATH_MAX];
	int i, len = 0;

	len = snprintf(buf, sizeof(buf), "L3:");
	for (i = 0; i < n; i++)
		len += snprintf(buf + len, sizeof(buf) - len, "%s%lu=%lx",
				i ? ";" : "", ids[i], mask);
	snprintf(buf + len, sizeof(buf) - len, "\n");

	if (group && *group)
		snprintf(path, sizeof(path), "%s/%s/schemata",
			 RESCTRL_PATH, group);
	else
		snprintf(path, sizeof(path), "%s/schemata", RESCTRL_PATH);

	return write_text(path, buf);
}

static void set_threshold(unsigned long val)
{
	char path[PATH_MAX], buf[32];

	snprintf(path, sizeof(path), "%s/info/L3_MON/max_threshold_occupancy",
		 RESCTRL_PATH);
	snprintf(buf, sizeof(buf), "%lu\n", val);
	write_text(path, buf);
}

static void set_threshold_limit(void)
{
	unsigned long size;

	if (get_cache_size(0, "L3", &size))
		return;

	while (size) {
		char path[PATH_MAX], buf[32];

		snprintf(path, sizeof(path),
			 "%s/info/L3_MON/max_threshold_occupancy",
			 RESCTRL_PATH);
		snprintf(buf, sizeof(buf), "%lu\n", size);
		if (!write_text(path, buf))
			return;
		size /= 2;
	}
}

/* Give a group the smallest cache share so its RMIDs drain from limbo. */
static void set_l3_min_share(const char *group)
{
	unsigned long ids[16];
	unsigned int min_bits = 1;
	int nd;

	if (!resource_info_unsigned_get("L3", "min_cbm_bits", &min_bits) &&
	    (min_bits < 1 || min_bits > 16))
		min_bits = 1;
	nd = get_schema_domains("L3", ids, ARRAY_SIZE(ids));
	if (nd > 0)
		write_l3_schemata(group, ids, nd, (1UL << min_bits) - 1);
}

/*
 * Put every RMID in limbo with a small cache share and wait for the limbo
 * handler to release them, so each test starts with a clean free list even
 * when an earlier test left RMIDs in limbo.
 */
static void drain_limbo(void)
{
	unsigned long ids[16], min_bits = 1, full = 0;
	unsigned int tmp;
	char path[128];
	unsigned int closids = 0;
	int n, i, created = 0;

	if (resource_info_unsigned_get("L3", "num_closids", &closids))
		return;
	if (!resource_info_unsigned_get("L3", "min_cbm_bits", &tmp) &&
	    tmp >= 1 && tmp <= 16)
		min_bits = tmp;
	get_full_cbm("L3", &full);

	set_threshold_limit();
	n = get_schema_domains("L3", ids, ARRAY_SIZE(ids));
	if (n <= 0)
		return;
	write_l3_schemata(NULL, ids, n, (1UL << min_bits) - 1);

	for (i = 1; i < (int)closids; i++) {
		char grp[32], mon[160];

		snprintf(grp, sizeof(grp), "lbr%d", i);
		snprintf(path, sizeof(path), "%s/%s", RESCTRL_PATH, grp);
		if (try_mkdir(path))
			break;
		write_l3_schemata(grp, ids, n, (1UL << min_bits) - 1);
		snprintf(mon, sizeof(mon), "%s/mon_groups/x", path);
		try_mkdir(mon);
		created++;
	}
	for (i = 1; i <= created; i++) {
		char grp[64], mon[96];

		snprintf(grp, sizeof(grp), "%s/lbr%d", RESCTRL_PATH, i);
		snprintf(mon, sizeof(mon), "%s/mon_groups/x", grp);
		try_rmdir(mon);
		try_rmdir(grp);
	}

	sleep(2);
	if (full)
		write_l3_schemata(NULL, ids, n, full);
}

static int count_mon_domains(unsigned long *ids, int max)
{
	DIR *dir;
	struct dirent *de;
	int n = 0;

	dir = opendir(RESCTRL_PATH "/mon_data");
	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		if (strncmp(de->d_name, "mon_L3_", 7))
			continue;
		if (n < max)
			ids[n] = strtoul(de->d_name + 7, NULL, 10);
		n++;
	}
	closedir(dir);
	return n;
}

static int parse_cpulist(const char *text, int *cpus, int max)
{
	const char *p = text;
	int n = 0;

	while (*p && n < max) {
		char *end;
		long a = strtol(p, &end, 10);

		if (end == p)
			break;
		p = end;
		if (*p == '-') {
			long b;

			p++;
			b = strtol(p, &end, 10);
			if (end == p)
				break;
			p = end;
			for (; a <= b && n < max; a++)
				cpus[n++] = a;
		} else {
			cpus[n++] = a;
		}
		if (*p == ',')
			p++;
	}
	return n;
}

static int l3_domain_cpus(int cpu, int *cpus, int max)
{
	char path[PATH_MAX], buf[256];

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/cache/index3/shared_cpu_list",
		 cpu);
	if (read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	return parse_cpulist(buf, cpus, max);
}

static int cache_id(int cpu)
{
	char path[PATH_MAX], buf[64];

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/cache/index3/id", cpu);
	if (read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	return atoi(buf);
}

static int set_cpu_online(int cpu, int on)
{
	char path[PATH_MAX], val[8];

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/online", cpu);
	if (!path_exists(path))
		return on ? 0 : -ENOENT;
	snprintf(val, sizeof(val), "%d\n", on);
	return write_text(path, val);
}

static void online_cpus(int *cpus, int n)
{
	int i;

	for (i = 0; i < n; i++)
		set_cpu_online(cpus[i], 1);
}

static char *read_dmesg(void)
{
	FILE *f = popen("dmesg 2>/dev/null", "r");
	char *buf;
	size_t cap = 65536, len = 0, n;

	if (!f)
		return NULL;
	buf = malloc(cap);
	if (!buf) {
		pclose(f);
		return NULL;
	}
	while ((n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
		len += n;
		if (cap - len < 4096) {
			char *tmp = realloc(buf, cap * 2);

			if (!tmp)
				break;
			buf = tmp;
			cap *= 2;
		}
	}
	buf[len] = '\0';
	pclose(f);
	return buf;
}

static bool dmesg_has(const char *needle)
{
	char *buf = read_dmesg();
	bool ret = false;

	if (buf) {
		ret = strstr(buf, needle) != NULL;
		free(buf);
	}
	return ret;
}

static const char *trace_base(void)
{
	static char base[PATH_MAX];
	const char *cands[] = {
		"/sys/kernel/tracing",
		"/sys/kernel/debug/tracing",
	};
	int i;

	if (base[0])
		return base;
	for (i = 0; i < (int)ARRAY_SIZE(cands); i++) {
		char path[PATH_MAX];

		snprintf(path, sizeof(path), "%s/events", cands[i]);
		if (path_exists(path)) {
			strcpy(base, cands[i]);
			return base;
		}
	}
	mkdir("/sys/kernel/tracing", 0755);
	if (!mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL)) {
		snprintf(base, sizeof(base), "/sys/kernel/tracing");
		return base;
	}
	return NULL;
}

static int trace_write(const char *rel, const char *val)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", trace_base(), rel);
	return write_text(path, val);
}

static void trace_clear(void)
{
	char path[PATH_MAX];
	int fd;

	snprintf(path, sizeof(path), "%s/trace", trace_base());
	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd >= 0)
		close(fd);
}

static int trace_count(const char *needle)
{
	char path[PATH_MAX], buf[65536];
	int n, count = 0;
	char *p;

	snprintf(path, sizeof(path), "%s/trace", trace_base());
	n = read_text(path, buf, sizeof(buf));
	if (n <= 0)
		return 0;
	p = buf;
	while ((p = strstr(p, needle))) {
		count++;
		p += strlen(needle);
	}
	return count;
}

static pid_t spawn_sleeper(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		for (;;)
			pause();
		_exit(0);
	}
	return pid;
}

static void kill_child(pid_t pid)
{
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
}

/* ---------------------------------------------------------------------- */

/*
 * Report a temporary RMID shortage per CLOSID.
 *
 * https://lore.kernel.org/all/20261210034738.4151622-1-ruanjinjie@huawei.com/
 */
static bool rmid_shortage_feature_check(const struct resctrl_test *test)
{
	unsigned int closids, rmids;

	if (!test_resource_feature_check(test) ||
	    !resource_info_file_exists("L3_MON", "num_rmids"))
		return false;
	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    resource_info_unsigned_get("L3_MON", "num_rmids", &rmids))
		return false;
	return closids > 0 && rmids > closids;
}

static int rmid_shortage_run_test(const struct resctrl_test *test,
				  const struct user_params *uparams)
{
	unsigned int closids, rmids, pmg;
	char path[PATH_MAX], last[512];
	int i, created = 0, rc;

	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    resource_info_unsigned_get("L3_MON", "num_rmids", &rmids))
		return -1;
	pmg = rmids / closids;
	if (pmg < 2)
		return -1;

	drain_limbo();
	set_threshold(0);

	snprintf(path, sizeof(path), "%s/rst", RESCTRL_PATH);
	if (try_mkdir(path))
		return -1;

	for (i = 0; i < (int)pmg + 4; i++) {
		snprintf(path, sizeof(path), "%s/rst/mon_groups/m%d",
			 RESCTRL_PATH, i);
		rc = try_mkdir(path);
		if (rc)
			break;
		created++;
	}
	read_last_cmd(last, sizeof(last));
	ksft_print_msg("allocated %d monitor groups (pmg=%u), errno=%d, last='%s'\n",
		       created, pmg, rc, last);
	if (created != (int)pmg - 1 || rc != ENOSPC)
		return -1;

	for (i = 0; i < created; i++) {
		snprintf(path, sizeof(path), "%s/rst/mon_groups/m%d",
			 RESCTRL_PATH, i);
		try_rmdir(path);
	}

	/* The CLOSID has RMIDs in limbo, the free list still has others. */
	snprintf(path, sizeof(path), "%s/rst/mon_groups/after", RESCTRL_PATH);
	rc = try_mkdir(path);
	if (rc != EBUSY) {
		ksft_print_msg("expected EBUSY for temporary shortage, got %d\n",
			       rc);
		return -1;
	}

	/* Another CLOSID is unaffected. */
	snprintf(path, sizeof(path), "%s/rst2", RESCTRL_PATH);
	if (try_mkdir(path))
		return -1;
	snprintf(path, sizeof(path), "%s/rst2/mon_groups/m", RESCTRL_PATH);
	if (try_mkdir(path))
		return -1;

	/* Lower the CLOSID's cache share and raise the threshold to drain. */
	set_l3_min_share("rst");
	set_threshold_limit();
	for (i = 0; i < MPAM_TEST_TIMEOUT; i++) {
		snprintf(path, sizeof(path), "%s/rst/mon_groups/late",
			 RESCTRL_PATH);
		rc = try_mkdir(path);
		if (!rc)
			break;
		sleep(1);
	}
	if (rc) {
		ksft_print_msg("allocation did not succeed after limbo drained (rc=%d)\n",
			       rc);
		return -1;
	}
	return 0;
}

struct resctrl_test mpam_rmid_shortage_test = {
	.name = "MPAM_RMID_SHORTAGE",
	.group = "MPAM",
	.resource = "L3",
	.vendor_specific = ARCH_ARM,
	.feature_check = rmid_shortage_feature_check,
	.run_test = rmid_shortage_run_test,
};

/* ---------------------------------------------------------------------- */

/*
 * Disallow monitor group move when the RMID index changes.
 *
 * https://lore.kernel.org/all/20261217080816.1253135-3-ruanjinjie@huawei.com/
 */
static bool mon_group_move_feature_check(const struct resctrl_test *test)
{
	return test_resource_feature_check(test) &&
	       resource_info_file_exists("L3_MON", "num_rmids");
}

static int mon_group_move_run_test(const struct resctrl_test *test,
				   const struct user_params *uparams)
{
	char path[512], src[256], dst[256], buf[512];
	char last[512];
	pid_t pid;
	int rc;

	drain_limbo();

	if (try_mkdir(RESCTRL_PATH "/g1") || try_mkdir(RESCTRL_PATH "/g2"))
		return -1;
	if (try_mkdir(RESCTRL_PATH "/g1/mon_groups/m"))
		return -1;

	pid = spawn_sleeper();
	if (pid <= 0)
		return -1;
	snprintf(buf, sizeof(buf), "%d\n", pid);
	if (write_text(RESCTRL_PATH "/g1/tasks", buf) ||
	    write_text(RESCTRL_PATH "/g1/mon_groups/m/tasks", buf)) {
		kill_child(pid);
		return -1;
	}

	snprintf(src, sizeof(src), "%s/g1/mon_groups/m", RESCTRL_PATH);
	snprintf(dst, sizeof(dst), "%s/g1/mon_groups/m2", RESCTRL_PATH);
	if (rename(src, dst)) {
		ksft_print_msg("rename within the same parent failed: %s\n",
			       strerror(errno));
		kill_child(pid);
		return -1;
	}

	snprintf(src, sizeof(src), "%s/g1/mon_groups/m2", RESCTRL_PATH);
	snprintf(dst, sizeof(dst), "%s/g2/mon_groups/m2", RESCTRL_PATH);
	rc = rename(src, dst);
	if (rc) {
		int err = errno;

		read_last_cmd(last, sizeof(last));
		ksft_print_msg("move rejected with errno=%d last='%s'\n",
			       err, last);
		if (err != EOPNOTSUPP) {
			kill_child(pid);
			return -1;
		}
		if (!path_exists(src)) {
			kill_child(pid);
			return -1;
		}
		{
			char pidstr[32];

			snprintf(pidstr, sizeof(pidstr), "%d", pid);
			snprintf(path, sizeof(path), "%s/tasks", src);
			if (read_text(path, buf, sizeof(buf)) < 0 ||
			    !strstr(buf, pidstr)) {
				ksft_print_msg("task not left in source group\n");
				kill_child(pid);
				return -1;
			}
		}
	} else {
		/* A move that succeeds must take the task with it. */
		char pidstr[32], *data;

		snprintf(pidstr, sizeof(pidstr), "%d", pid);
		snprintf(path, sizeof(path), "%s/tasks", dst);
		data = malloc(4096);
		if (data) {
			if (read_text(path, data, 4096) < 0 ||
			    !strstr(data, pidstr)) {
				ksft_print_msg("move succeeded but task did not follow\n");
				free(data);
				kill_child(pid);
				return -1;
			}
			free(data);
		}
	}
	kill_child(pid);
	return 0;
}

struct resctrl_test mpam_mon_group_move_test = {
	.name = "MPAM_MON_GROUP_MOVE",
	.group = "MPAM",
	.resource = "L3",
	.vendor_specific = ARCH_ARM,
	.feature_check = mon_group_move_feature_check,
	.run_test = mon_group_move_run_test,
};

/* ---------------------------------------------------------------------- */

/*
 * Recreate the dirty RMIDs when the CDP state changes. Without it the
 * limbo handler reads RMIDs through the new CLOSID mapping, which can
 * address PARTIDs past the end of the MPAM MSC and disable MPAM.
 *
 * https://lore.kernel.org/all/20261210034738.4151622-1-ruanjinjie@huawei.com/
 */
static bool cdp_remount_feature_check(const struct resctrl_test *test)
{
	unsigned int closids;
	int rc;

	if (!test_resource_feature_check(test) ||
	    !resource_info_file_exists("L3_MON", "num_rmids"))
		return false;
	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    closids < 4)
		return false;

	umount_resctrlfs();
	rc = mount("resctrl", RESCTRL_PATH, "resctrl", 0, "cdp");
	if (!rc) {
		umount(RESCTRL_PATH);
		mount_resctrlfs();
		return true;
	}
	mount_resctrlfs();
	return false;
}

static int cdp_remount_run_test(const struct resctrl_test *test,
				const struct user_params *uparams)
{
	unsigned int closids, rmids;
	char path[PATH_MAX];
	int i;

	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    resource_info_unsigned_get("L3_MON", "num_rmids", &rmids))
		return -1;
	if (closids < 4)
		return -1;

	drain_limbo();

	/* Free every CLOSID's RMID into limbo with CDP off. */
	for (i = 1; i < (int)closids; i++) {
		snprintf(path, sizeof(path), "%s/cdp%d", RESCTRL_PATH, i);
		if (try_mkdir(path))
			break;
	}
	for (i = 1; i < (int)closids; i++) {
		snprintf(path, sizeof(path), "%s/cdp%d", RESCTRL_PATH, i);
		try_rmdir(path);
	}

	umount_resctrlfs();
	if (mount("resctrl", RESCTRL_PATH, "resctrl", 0, "cdp")) {
		ksft_print_msg("CDP mount failed: %s\n", strerror(errno));
		mount_resctrlfs();
		return -1;
	}

	/* Let the limbo handler run with CDP enabled. */
	sleep(5);
	if (dmesg_has("error irq from msc") || dmesg_has("MPAM disabled")) {
		ksft_print_msg("CDP state change triggered an MPAM error\n");
		return -1;
	}
	if (!path_exists(RESCTRL_PATH "/info/L3DATA") ||
	    !path_exists(RESCTRL_PATH "/info/L3CODE")) {
		ksft_print_msg("CDP resource info missing after mount\n");
		return -1;
	}
	return 0;
}

struct resctrl_test mpam_cdp_remount_test = {
	.name = "MPAM_CDP_REMOUNT",
	.group = "MPAM",
	.resource = "L3",
	.vendor_specific = ARCH_ARM,
	.feature_check = cdp_remount_feature_check,
	.run_test = cdp_remount_run_test,
};

/* ---------------------------------------------------------------------- */

/*
 * Stop the limbo handler while resctrl is unmounted. Without it the
 * unmount teardown arms the handler and it runs after unmount.
 *
 * https://lore.kernel.org/all/20261210034738.4151622-1-ruanjinjie@huawei.com/
 */
static bool limbo_unmount_feature_check(const struct resctrl_test *test)
{
	unsigned int closids, rmids;
	char path[PATH_MAX];

	if (!test_resource_feature_check(test) ||
	    !resource_info_file_exists("L3_MON", "num_rmids"))
		return false;
	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    resource_info_unsigned_get("L3_MON", "num_rmids", &rmids))
		return false;
	if (closids < 2)
		return false;
	if (!trace_base())
		return false;
	snprintf(path, sizeof(path),
		 "%s/events/workqueue/workqueue_execute_start/enable",
		 trace_base());
	if (!path_exists(path))
		return false;
	return true;
}

static int limbo_unmount_run_test(const struct resctrl_test *test,
				  const struct user_params *uparams)
{
	unsigned int closids, rmids;
	bool two_rmids;
	char path[PATH_MAX];
	pid_t toggler;
	int i, n, mounts, events;

	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    resource_info_unsigned_get("L3_MON", "num_rmids", &rmids))
		return -1;
	two_rmids = rmids > closids;

	trace_write("events/workqueue/workqueue_execute_start/enable", "1");
	if (path_exists("/sys/kernel/tracing/events/resctrl/mon_llc_occupancy_limbo/enable"))
		trace_write("events/resctrl/mon_llc_occupancy_limbo/enable", "1");

	drain_limbo();

	/* Put every allocatable RMID in limbo. */
	for (i = 1; i < (int)closids; i++) {
		snprintf(path, sizeof(path), "%s/g%d", RESCTRL_PATH, i);
		if (try_mkdir(path))
			break;
		if (two_rmids) {
			snprintf(path, sizeof(path), "%s/g%d/mon_groups/m%d",
				 RESCTRL_PATH, i, i);
			try_mkdir(path);
		}
	}
	if (two_rmids)
		try_mkdir(RESCTRL_PATH "/mon_groups/m0");

	umount_resctrlfs();
	trace_clear();
	sleep(3);
	n = trace_count("cqm_handle_limbo");
	ksft_print_msg("limbo handler executions after umount: %d\n", n);
	if (n != 0)
		return -1;

	/* Mount/unmount churn while CPU 1 is toggled. */
	toggler = fork();
	if (toggler == 0) {
		int k;

		for (k = 0; k < 12; k++) {
			set_cpu_online(1, 0);
			set_cpu_online(1, 1);
		}
		_exit(0);
	}
	mounts = 0;
	for (i = 0; i < 8; i++) {
		if (!mount("resctrl", RESCTRL_PATH, "resctrl", 0, NULL)) {
			mounts++;
			umount(RESCTRL_PATH);
		}
	}
	waitpid(toggler, NULL, 0);
	set_cpu_online(1, 1);
	ksft_print_msg("churn mounts: %d/8\n", mounts);
	if (mounts != 8)
		return -1;

	if (mount("resctrl", RESCTRL_PATH, "resctrl", 0, NULL))
		return -1;
	for (i = 0; i < 4; i++) {
		set_cpu_online(1, 0);
		sleep(1);
		set_cpu_online(1, 1);
	}

	if (two_rmids) {
		set_l3_min_share(NULL);
		set_threshold_limit();
		for (i = 0; i < 15; i++) {
			if (!try_mkdir(RESCTRL_PATH "/mon_groups/m1"))
				break;
			sleep(1);
		}
		if (i == 15) {
			ksft_print_msg("monitor group still blocked after the race\n");
			return -1;
		}
		events = trace_count("mon_llc_occupancy_limbo");
		ksft_print_msg("limbo trace events: %d\n", events);
		if (path_exists("/sys/kernel/tracing/events/resctrl/"
				"mon_llc_occupancy_limbo/enable") &&
		    events == 0)
			return -1;
	}
	return 0;
}

struct resctrl_test mpam_limbo_unmount_test = {
	.name = "MPAM_LIMBO_UNMOUNT",
	.group = "MPAM",
	.resource = "L3",
	.vendor_specific = ARCH_ARM,
	.feature_check = limbo_unmount_feature_check,
	.run_test = limbo_unmount_run_test,
};

/* ---------------------------------------------------------------------- */

/*
 * Report an unknown schemata domain in last_cmd_status.
 *
 * The status must name the rejected domain rather than report "ok".
 * Fixed by commit fa4058444973 ("fs/resctrl: Report unknown schemata
 * domains").
 *
 * https://lore.kernel.org/all/20261118205825.3339003-1-nirmoyd@nvidia.com/
 */
static bool domain_status_feature_check(const struct resctrl_test *test)
{
	return test_resource_feature_check(test) &&
	       resource_info_file_exists("L3_MON", "num_rmids");
}

static int domain_status_run_test(const struct resctrl_test *test,
				  const struct user_params *uparams)
{
	char last[512];
	int rc;

	rc = write_text(RESCTRL_PATH "/schemata", "L3:99999=1\n");
	if (rc != -EINVAL) {
		ksft_print_msg("bad domain write returned %d\n", rc);
		return -1;
	}
	read_last_cmd(last, sizeof(last));
	if (!last[0] || !strcmp(last, "ok") || !strstr(last, "99999")) {
		ksft_print_msg("last_cmd_status is '%s'\n", last);
		return -1;
	}
	return 0;
}

struct resctrl_test mpam_domain_status_test = {
	.name = "MPAM_DOMAIN_STATUS",
	.group = "MPAM",
	.resource = "L3",
	.vendor_specific = ARCH_ARM,
	.feature_check = domain_status_feature_check,
	.run_test = domain_status_run_test,
};

/* ---------------------------------------------------------------------- */

/*
 * Do not allocate a monitor context when releasing limbo RMIDs.
 *
 * When a monitor domain goes offline its busy RMIDs are released without
 * an occupancy check. __check_limbo() allocated the monitor context
 * before scanning the busy bitmap even on this path; when that allocation
 * failed, the bitmap was destroyed with the busy bits still set and the
 * RMID never returned to the free list.
 *
 * Fail the monitor context kmalloc with the cpuhp thread's fail-nth
 * counter while taking the monitor domains offline. Without the fix the
 * RMID stays in limbo; with the fix the release path does not allocate
 * and the RMID is freed.
 *
 * https://lore.kernel.org/all/20261210034738.4151622-1-ruanjinjie@huawei.com/
 */
static bool rmid_offline_feature_check(const struct resctrl_test *test)
{
	unsigned int closids, rmids;
	unsigned long ids[16];

	if (!test_resource_feature_check(test) ||
	    !resource_info_file_exists("L3_MON", "num_rmids"))
		return false;
	if (resource_info_unsigned_get("L3", "num_closids", &closids) ||
	    resource_info_unsigned_get("L3_MON", "num_rmids", &rmids))
		return false;
	if (closids < 1 || rmids <= closids)
		return false;
	if (count_mon_domains(ids, ARRAY_SIZE(ids)) < 2)
		return false;
	return path_exists("/sys/kernel/debug/failslab/probability") &&
	       path_exists("/proc/self/fail-nth");
}

static int collect_l3_cpu_domains(int doms[][128], int *counts, int *ndoms,
				  int maxdoms)
{
	int seen_ids[16], nseen = 0, nd = 0;
	int cpu;

	for (cpu = 0; cpu < 1024 && nd < maxdoms; cpu++) {
		char path[64];
		int id, i, n, cpus[128];

		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", cpu);
		if (!path_exists(path))
			break;
		id = cache_id(cpu);
		if (id < 0)
			continue;
		for (i = 0; i < nseen; i++)
			if (seen_ids[i] == id)
				break;
		if (i < nseen)
			continue;
		if (nseen < (int)ARRAY_SIZE(seen_ids))
			seen_ids[nseen++] = id;
		n = l3_domain_cpus(cpu, cpus, 128);
		if (n <= 0)
			continue;
		memcpy(doms[nd], cpus, n * sizeof(int));
		counts[nd] = n;
		nd++;
	}
	*ndoms = nd;
	return nd;
}

static bool offline_domain_cpus(int *cpus, int n)
{
	int i, offlined = 0;

	for (i = 0; i < n; i++) {
		if (set_cpu_online(cpus[i], 0)) {
			while (offlined > 0)
				set_cpu_online(cpus[--offlined], 1);
			return false;
		}
		offlined++;
	}
	return true;
}

static int find_cpuhp_thread(int cpu)
{
	DIR *dir;
	struct dirent *de;
	char name[32];

	snprintf(name, sizeof(name), "cpuhp/%d", cpu);
	dir = opendir("/proc");
	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		char path[64], comm[32];
		int pid = atoi(de->d_name);

		if (pid <= 0)
			continue;
		snprintf(path, sizeof(path), "/proc/%d/comm", pid);
		if (read_text(path, comm, sizeof(comm)) < 0)
			continue;
		if (!strncmp(comm, name, strlen(name))) {
			closedir(dir);
			return pid;
		}
	}
	closedir(dir);
	return -1;
}

static int rmid_offline_run_test(const struct resctrl_test *test,
				 const struct user_params *uparams)
{
	int doms[16][128], counts[16], ndoms = 0;
	char buf[32], rb[32], path_f[PATH_MAX];
	pid_t pid = -1;
	int target_cpu, target_pid;
	int n, d, rc;
	bool any_offline = false;
	int result = -1;

	drain_limbo();
	set_threshold(0);
	if (try_mkdir(RESCTRL_PATH "/ofl") ||
	    try_mkdir(RESCTRL_PATH "/ofl/mon_groups/m"))
		return -1;

	/* Give the monitor some cache occupancy so the RMID stays in limbo. */
	pid = spawn_sleeper();
	if (pid > 0) {
		snprintf(buf, sizeof(buf), "%d\n", (int)pid);
		write_text(RESCTRL_PATH "/ofl/tasks", buf);
		write_text(RESCTRL_PATH "/ofl/mon_groups/m/tasks", buf);
	}
	sleep(1);
	if (try_rmdir(RESCTRL_PATH "/ofl/mon_groups/m"))
		goto out;

	collect_l3_cpu_domains(doms, counts, &ndoms, ARRAY_SIZE(counts));
	if (ndoms < 2)
		goto out;

	/*
	 * The last CPU in a domain runs resctrl_offline_mon_domain() in its
	 * cpuhp/<cpu> thread. Fail the Nth allocation only in that thread so
	 * our own syscalls are not disturbed. Stop once an offline cycle makes
	 * no allocation (fail-nth stays set), so every allocation was tried.
	 */
	target_cpu = doms[0][counts[0] - 1];
	target_pid = find_cpuhp_thread(target_cpu);
	if (target_pid < 0) {
		ksft_print_msg("cpuhp/%d thread not found\n", target_cpu);
		goto out;
	}
	snprintf(path_f, sizeof(path_f), "/proc/%d/fail-nth", target_pid);

	/* failslab ignores GFP_DIRECT_RECLAIM by default; kmalloc uses it. */
	write_text("/sys/kernel/debug/failslab/ignore-gfp-wait", "N\n");
	write_text("/sys/kernel/debug/failslab/probability", "0\n");
	write_text("/sys/kernel/debug/failslab/verbose", "0\n");

	for (n = 1; n <= 512; n++) {
		bool offline_ok = true;
		bool fault_consumed = true;

		for (d = 0; d < ndoms; d++) {
			if (d == 0) {
				snprintf(buf, sizeof(buf), "%d\n", n);
				write_text(path_f, buf);
			}

			if (!offline_domain_cpus(doms[d], counts[d])) {
				write_text(path_f, "0\n");
				online_cpus(doms[d], counts[d]);
				offline_ok = false;
				break;
			}
			if (d == 0) {
				rb[0] = 0;
				read_text(path_f, rb, sizeof(rb));
				if (strtoul(rb, NULL, 10))
					fault_consumed = false;
			}
			write_text(path_f, "0\n");
			online_cpus(doms[d], counts[d]);
			usleep(20 * 1000);
		}

		rc = try_mkdir(RESCTRL_PATH "/ofl/mon_groups/after");
		if (!rc) {
			try_rmdir(RESCTRL_PATH "/ofl/mon_groups/after");
			if (offline_ok)
				any_offline = true;
			if (!fault_consumed)
				break;
			continue;
		}
		if (offline_ok) {
			ksft_print_msg("RMID stayed in limbo after domain offline "
				       "(fail-nth=%d rc=%d)\n", n, rc);
			goto out;
		}
	}

	if (any_offline)
		result = 0;
	else
		ksft_print_msg("could not complete a domain offline cycle\n");

out:
	kill_child(pid);
	return result;
}

struct resctrl_test mpam_rmid_offline_test = {
	.name = "MPAM_RMID_OFFLINE",
	.group = "MPAM",
	.resource = "L3",
	.vendor_specific = ARCH_ARM,
	.feature_check = rmid_offline_feature_check,
	.run_test = rmid_offline_run_test,
};
