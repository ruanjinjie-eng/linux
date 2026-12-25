/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MPAM_COMMON_H
#define MPAM_COMMON_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "kselftest.h"

#define RESCTRL_PATH	"/sys/fs/resctrl"
#define MPAM_TIMEOUT	30

static inline int mpam_read_text(const char *path, char *buf, size_t size)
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

static inline int mpam_write_text(const char *path, const char *text)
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

static inline bool mpam_path_exists(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0;
}

static inline int mpam_try_mkdir(const char *path)
{
	if (!mkdir(path, 0755))
		return 0;
	return errno;
}

static inline int mpam_try_rmdir(const char *path)
{
	if (!rmdir(path))
		return 0;
	return errno;
}

static inline int mpam_resctrl_mount(const char *opts)
{
	return mount("resctrl", RESCTRL_PATH, "resctrl", 0, opts);
}

static inline void mpam_resctrl_umount(void)
{
	umount(RESCTRL_PATH);
}

static inline int mpam_info_u32(const char *res, const char *file,
				unsigned int *val)
{
	char path[PATH_MAX], buf[64], *end;
	unsigned long v;

	snprintf(path, sizeof(path), "%s/info/%s/%s", RESCTRL_PATH, res, file);
	if (mpam_read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	v = strtoul(buf, &end, 0);
	if (end == buf)
		return -1;
	*val = v;
	return 0;
}

static inline void mpam_read_last_cmd(char *buf, size_t size)
{
	int n;

	n = mpam_read_text(RESCTRL_PATH "/info/last_cmd_status", buf, size);
	if (n < 0) {
		buf[0] = '\0';
		return;
	}
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = '\0';
}

static inline int mpam_schema_domains(const char *schema, unsigned long *ids,
				      int max)
{
	char buf[4096], *line, *save;
	int count = 0, len = strlen(schema);

	if (mpam_read_text(RESCTRL_PATH "/schemata", buf, sizeof(buf)) < 0)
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

static inline int mpam_mon_domains(unsigned long *ids, int max)
{
	DIR *dir;
	struct dirent *de;
	int n = 0;
	unsigned long tmp[32];

	dir = opendir(RESCTRL_PATH "/mon_data");
	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		if (strncmp(de->d_name, "mon_L3_", 7))
			continue;
		if (n < (int)ARRAY_SIZE(tmp))
			tmp[n] = strtoul(de->d_name + 7, NULL, 10);
		n++;
	}
	closedir(dir);
	if (n > max)
		n = max;
	if (n > (int)ARRAY_SIZE(tmp))
		n = ARRAY_SIZE(tmp);
	for (int i = 0; i < n; i++)
		ids[i] = tmp[i];
	/* sort ascending (small number of domains) */
	for (int i = 0; i < n; i++)
		for (int j = i + 1; j < n; j++)
			if (ids[j] < ids[i]) {
				unsigned long t = ids[i];

				ids[i] = ids[j];
				ids[j] = t;
			}
	return n;
}

static inline int mpam_parse_cpulist(const char *text, int *cpus, int max)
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

static inline int mpam_cache_id(int cpu)
{
	char path[PATH_MAX], buf[64];

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/cache/index3/id", cpu);
	if (mpam_read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	return atoi(buf);
}

static inline int mpam_l3_domain_cpus(int cpu, int *cpus, int max)
{
	char path[PATH_MAX], buf[256];

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/cache/index3/shared_cpu_list",
		 cpu);
	if (mpam_read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	return mpam_parse_cpulist(buf, cpus, max);
}

static inline int mpam_cpu_online_set(int cpu, int on)
{
	char path[PATH_MAX], val[8];

	snprintf(path, sizeof(path),
		 "/sys/devices/system/cpu/cpu%d/online", cpu);
	if (!mpam_path_exists(path))
		return on ? 0 : -ENOENT;
	snprintf(val, sizeof(val), "%d\n", on);
	return mpam_write_text(path, val);
}

static inline int mpam_offline_other_l3_domain(int *cpus, int max)
{
	int id0 = mpam_cache_id(0), cpu, n, i, cnt = 0;

	if (id0 < 0)
		return -1;
	for (cpu = 1; cpu < 1024; cpu++) {
		char path[64];

		snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d",
			 cpu);
		if (!mpam_path_exists(path))
			break;
		if (mpam_cache_id(cpu) == id0)
			continue;
		n = mpam_l3_domain_cpus(cpu, cpus, max);
		if (n <= 0)
			return -1;
		for (i = 0; i < n; i++) {
			if (mpam_cpu_online_set(cpus[i], 0))
				goto restore;
			cnt++;
		}
		return cnt;
restore:
		while (--cnt >= 0)
			mpam_cpu_online_set(cpus[cnt], 1);
		return -1;
	}
	return -1;
}

static inline void mpam_online_cpus(int *cpus, int n)
{
	for (int i = 0; i < n; i++)
		mpam_cpu_online_set(cpus[i], 1);
}

static inline void mpam_pin_cpu0(void)
{
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(0, &set);
	sched_setaffinity(0, sizeof(set), &set);
}

static inline char *mpam_read_dmesg(void)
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

static inline bool mpam_dmesg_has(const char *needle)
{
	char *buf = mpam_read_dmesg();
	bool ret = false;

	if (buf) {
		ret = strstr(buf, needle) != NULL;
		free(buf);
	}
	return ret;
}

static inline const char *mpam_trace_base(void)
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
		if (mpam_path_exists(path)) {
			strcpy(base, cands[i]);
			return base;
		}
	}
	mkdir("/sys/kernel/tracing", 0755);
	if (!mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL)) {
		strcpy(base, "/sys/kernel/tracing");
		return base;
	}
	mkdir("/sys/kernel/debug", 0755);
	if (!mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL)) {
		strcpy(base, "/sys/kernel/debug/tracing");
		return base;
	}
	return NULL;
}

static inline int mpam_trace_write(const char *rel, const char *val)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", mpam_trace_base(), rel);
	return mpam_write_text(path, val);
}

static inline int mpam_trace_append(const char *rel, const char *val)
{
	char path[PATH_MAX];
	int fd, ret = 0;
	size_t len = strlen(val);
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s", mpam_trace_base(), rel);
	fd = open(path, O_WRONLY | O_APPEND);
	if (fd < 0)
		return -errno;
	n = write(fd, val, len);
	if (n < 0)
		ret = -errno;
	else if ((size_t)n != len)
		ret = -EIO;
	close(fd);
	return ret;
}

static inline void mpam_trace_clear(void)
{
	char path[PATH_MAX];
	int fd;

	snprintf(path, sizeof(path), "%s/trace", mpam_trace_base());
	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd >= 0)
		close(fd);
}

static inline char *mpam_trace_read(void)
{
	char path[PATH_MAX];
	size_t cap = 65536, len = 0, n;
	char *buf;
	FILE *f;

	snprintf(path, sizeof(path), "%s/trace", mpam_trace_base());
	f = fopen(path, "r");
	if (!f)
		return NULL;
	buf = malloc(cap);
	if (!buf) {
		fclose(f);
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
	fclose(f);
	return buf;
}

static inline int mpam_trace_count(const char *needle)
{
	char *buf = mpam_trace_read();
	int count = 0;
	char *p;

	if (!buf)
		return 0;
	p = buf;
	while ((p = strstr(p, needle))) {
		count++;
		p += strlen(needle);
	}
	free(buf);
	return count;
}

static inline int mpam_count_assigned(const char *grp, int *total,
				      int *assigned)
{
	char path[PATH_MAX], buf[1024], *p;
	int t = 0, a = 0;

	if (grp && *grp)
		snprintf(path, sizeof(path), "%s/%s/mbm_L3_assignments",
			 RESCTRL_PATH, grp);
	else
		snprintf(path, sizeof(path), "%s/mbm_L3_assignments",
			 RESCTRL_PATH);
	if (mpam_read_text(path, buf, sizeof(buf)) < 0)
		return -1;
	p = buf;
	while ((p = strchr(p, '='))) {
		p++;
		t++;
		if (*p == 'e')
			a++;
		p++;
	}
	*total = t;
	*assigned = a;
	return 0;
}

static inline pid_t mpam_spawn_sleeper(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		for (;;)
			pause();
		_exit(0);
	}
	return pid;
}

static inline void mpam_kill_child(pid_t pid)
{
	if (pid > 0) {
		kill(pid, SIGKILL);
		waitpid(pid, NULL, 0);
	}
}

static inline unsigned long mpam_l3_cache_size(void)
{
	char buf[64];
	char *end;
	unsigned long val;

	if (mpam_read_text("/sys/devices/system/cpu/cpu0/cache/index3/size",
			   buf, sizeof(buf)) < 0)
		return 0;
	val = strtoul(buf, &end, 10);
	if (*end == 'K' || *end == 'k')
		val *= 1024;
	else if (*end == 'M' || *end == 'm')
		val *= 1024 * 1024;
	else if (*end == 'G' || *end == 'g')
		val *= 1024 * 1024 * 1024;
	return val;
}

static inline int mpam_write_l3_schemata(const char *group,
					 unsigned long *ids, int n,
					 unsigned long mask)
{
	char buf[1024], path[PATH_MAX];
	int i, len;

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
	return mpam_write_text(path, buf);
}

static inline void mpam_set_threshold_limit(void)
{
	char thr[32];
	unsigned long csz = mpam_l3_cache_size();

	if (!csz)
		csz = 2097152;
	snprintf(thr, sizeof(thr), "%lu\n", csz);
	while (csz) {
		if (!mpam_write_text(RESCTRL_PATH "/info/L3_MON/max_threshold_occupancy",
				     thr))
			return;
		csz /= 2;
		snprintf(thr, sizeof(thr), "%lu\n", csz);
	}
}

static inline unsigned long mpam_min_cbm_mask(void)
{
	unsigned int min_bits = 1;

	if (!mpam_info_u32("L3", "min_cbm_bits", &min_bits) &&
	    (min_bits < 1 || min_bits > 16))
		min_bits = 1;
	return (1UL << min_bits) - 1;
}

static inline void mpam_set_root_min_share(void)
{
	unsigned long ids[16];
	int n = mpam_schema_domains("L3", ids, ARRAY_SIZE(ids));

	if (n > 0)
		mpam_write_l3_schemata(NULL, ids, n, mpam_min_cbm_mask());
}

static inline void mpam_drain_limbo(void)
{
	unsigned long ids[16], full = 0, min_mask;
	char buf[64], path[128];
	unsigned int closids;
	int n, i, created = 0;

	if (mpam_info_u32("L3", "num_closids", &closids) || closids < 2)
		return;
	if (mpam_read_text(RESCTRL_PATH "/info/L3/cbm_mask", buf,
			   sizeof(buf)) > 0)
		full = strtoul(buf, NULL, 16);

	mpam_set_threshold_limit();
	min_mask = mpam_min_cbm_mask();
	n = mpam_schema_domains("L3", ids, ARRAY_SIZE(ids));
	if (n <= 0)
		return;
	mpam_write_l3_schemata(NULL, ids, n, min_mask);
	for (i = 1; i < (int)closids; i++) {
		char grp[32], mon[160];

		snprintf(grp, sizeof(grp), "lbr%d", i);
		snprintf(path, sizeof(path), "%s/%s", RESCTRL_PATH, grp);
		if (mpam_try_mkdir(path))
			break;
		mpam_write_l3_schemata(grp, ids, n, min_mask);
		snprintf(mon, sizeof(mon), "%s/mon_groups/x", path);
		mpam_try_mkdir(mon);
		created++;
	}
	for (i = 1; i <= created; i++) {
		char grp[64], mon[96];

		snprintf(grp, sizeof(grp), "%s/lbr%d", RESCTRL_PATH, i);
		snprintf(mon, sizeof(mon), "%s/mon_groups/x", grp);
		mpam_try_rmdir(mon);
		mpam_try_rmdir(grp);
	}
	sleep(2);
	if (full)
		mpam_write_l3_schemata(NULL, ids, n, full);
}

static inline int mpam_mkdir_retry(const char *path, int seconds)
{
	int rc = 0;

	for (int i = 0; i < seconds * 10; i++) {
		rc = mpam_try_mkdir(path);
		if (!rc || rc != EBUSY)
			return rc;
		usleep(100 * 1000);
	}
	return rc;
}

#endif /* MPAM_COMMON_H */
