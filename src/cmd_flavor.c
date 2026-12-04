/*
 * cmd_flavor.c — `ftr flavor`
 *
 * Report the active Peacock base flavor. The authority is the
 * /etc/peacock/active-flavor pointer written by the installer. Inside a
 * flavor that file is not visible (the flavor has its own /etc), so we also
 * consult:
 *
 *   - /run/peacock/active-flavor, a copy peacock-init publishes for the
 *     flavor (/run/peacock is bind-mounted into the guest);
 *   - /proc/self/mountinfo, whose root mount carries /flavors/<name> as its
 *     root field after peacock-init pivot_roots into the flavor;
 *   - the sole directory under /flavors, which mirrors peacock-init's
 *     fallback for images with a missing/empty pointer.
 *
 * `--root` reads the pointers from a staged tree instead of /, which is
 * useful for installers and tests.
 */

#include "common.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ACTIVE_FLAVOR_REL   "etc/peacock/active-flavor"
#define RUNTIME_FLAVOR_REL  "run/peacock/active-flavor"
#define FLAVORS_REL         "flavors"
#define FLAVORS_PREFIX      "/flavors/"
#define DEFAULT_MOUNTINFO   "/proc/self/mountinfo"

static void print_help(void)
{
	printf("Usage: ftr flavor [--root <path>]\n");
	printf("\n");
	printf("Report the active Peacock base flavor.\n");
	printf("\n");
	printf("Options:\n");
	printf("  --root <path>  read the flavor pointer from a staged tree instead of /\n");
	printf("  -h, --help     show this help\n");
}

static char *dup_string(const char *s)
{
	size_t n = strlen(s) + 1;
	char *p = malloc(n);

	if (p) {
		memcpy(p, s, n);
	}
	return p;
}

/* Trim leading/trailing whitespace in place. */
static char *trim(char *s)
{
	char *end;

	while (*s && isspace((unsigned char)*s)) {
		s++;
	}
	end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1])) {
		*--end = '\0';
	}
	return s;
}

/* Flavor names are single path components. */
static int valid_flavor_name(const char *name)
{
	const unsigned char *p = (const unsigned char *)name;

	if (!*p || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
		return 0;
	}
	for (; *p; p++) {
		if (!(isalnum(*p) || *p == '-' || *p == '_' || *p == '.')) {
			return 0;
		}
	}
	return 1;
}

/* Read and trim the first line of `root/rel`. NULL when absent or empty. */
static char *read_pointer(const char *root, const char *rel)
{
	char *path = path_join(2, root, rel);
	char buf[256];
	char *name;
	FILE *f;

	if (!path) {
		return NULL;
	}
	f = fopen(path, "r");
	free(path);
	if (!f) {
		return NULL;
	}
	if (!fgets(buf, sizeof buf, f)) {
		fclose(f);
		return NULL;
	}
	fclose(f);

	name = trim(buf);
	if (!*name) {
		return NULL;
	}
	return dup_string(name);
}

/*
 * Infer the flavor from the root mount. peacock-init enters a flavor by
 * bind-mounting /flavors/<name> onto itself and pivot_root'ing into it, so
 * the new root mount's root field is /flavors/<name>. Ignore every other
 * mount (including the old base root) and reject anything that is not a
 * single path component.
 */
static char *flavor_from_mountinfo(const char *path)
{
	FILE *f;
	char line[4096];

	f = fopen(path, "r");
	if (!f) {
		return NULL;
	}
	while (fgets(line, sizeof line, f)) {
		unsigned int id, parent, maj, min;
		char root[1024];
		char mountpoint[1024];
		const char *name;
		size_t len;
		char *copy;

		if (sscanf(line, "%u %u %u:%u %1023s %1023s",
		           &id, &parent, &maj, &min, root, mountpoint) != 6) {
			continue;
		}
		if (strcmp(mountpoint, "/") != 0) {
			continue;
		}
		if (strncmp(root, FLAVORS_PREFIX, strlen(FLAVORS_PREFIX)) != 0) {
			continue;
		}
		name = root + strlen(FLAVORS_PREFIX);
		len = strlen(name);
		while (len > 0 && name[len - 1] == '/') {
			len--;
		}
		if (len == 0) {
			continue;
		}
		copy = malloc(len + 1);
		if (!copy) {
			break;
		}
		memcpy(copy, name, len);
		copy[len] = '\0';
		if (valid_flavor_name(copy)) {
			fclose(f);
			return copy;
		}
		free(copy);
	}
	fclose(f);
	return NULL;
}

/* Return the sole directory under <root>/flavors, or NULL. */
static char *single_flavor(const char *root)
{
	char *dir = path_join(2, root, FLAVORS_REL);
	char *found = NULL;
	struct dirent *ent;
	DIR *d;
	int count = 0;

	if (!dir) {
		return NULL;
	}
	d = opendir(dir);
	if (!d) {
		free(dir);
		return NULL;
	}
	while ((ent = readdir(d)) != NULL) {
		char *path;
		struct stat st;

		if (strcmp(ent->d_name, ".") == 0 ||
		    strcmp(ent->d_name, "..") == 0) {
			continue;
		}
		path = path_join(2, dir, ent->d_name);
		if (!path) {
			continue;
		}
		if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
			count++;
			if (count == 1) {
				found = dup_string(ent->d_name);
			} else {
				free(found);
				found = NULL;
			}
		}
		free(path);
	}
	closedir(d);
	free(dir);

	if (count == 1) {
		return found;
	}
	free(found);
	return NULL;
}

int cmd_flavor(int argc, char **argv)
{
	const char *root = "/";
	const char *mountinfo;
	char *name;
	int i;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];

		if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			print_help();
			return 0;
		}
		if (strcmp(a, "--root") == 0) {
			if (i + 1 >= argc) {
				err_log("flavor: --root needs an argument");
				return 2;
			}
			root = argv[++i];
			if (!*root) {
				err_log("flavor: --root needs a non-empty argument");
				return 2;
			}
			continue;
		}
		err_log("flavor: unexpected argument '%s'", a);
		return 2;
	}

	name = read_pointer(root, ACTIVE_FLAVOR_REL);
	if (name && !valid_flavor_name(name)) {
		err_log("flavor: invalid active flavor name '%s'", name);
		free(name);
		return 1;
	}
	if (!name) {
		name = read_pointer(root, RUNTIME_FLAVOR_REL);
		if (name && !valid_flavor_name(name)) {
			err_log("flavor: invalid active flavor name '%s'", name);
			free(name);
			return 1;
		}
	}

	/*
	 * FTR_MOUNTINFO is a test/diagnostic override. It also lets `--root`
	 * exercise the parser without reading the host's real /proc.
	 */
	mountinfo = getenv("FTR_MOUNTINFO");
	if (!name && (strcmp(root, "/") == 0 || (mountinfo && *mountinfo))) {
		name = flavor_from_mountinfo(
			(mountinfo && *mountinfo) ? mountinfo : DEFAULT_MOUNTINFO);
	}

	if (!name) {
		name = single_flavor(root);
		if (name && !valid_flavor_name(name)) {
			err_log("flavor: invalid flavor directory name '%s'", name);
			free(name);
			return 1;
		}
	}
	if (!name) {
		char *cfg = path_join(2, root, ACTIVE_FLAVOR_REL);
		char *rt = path_join(2, root, RUNTIME_FLAVOR_REL);
		char *dir = path_join(2, root, FLAVORS_REL);

		err_log("flavor: no active flavor configured (%s and %s missing "
		        "or empty) and not exactly one flavor under %s",
		        cfg ? cfg : ACTIVE_FLAVOR_REL,
		        rt ? rt : RUNTIME_FLAVOR_REL,
		        dir ? dir : FLAVORS_REL);
		free(cfg);
		free(rt);
		free(dir);
		return 1;
	}

	printf("%s\n", name);
	free(name);
	return 0;
}
