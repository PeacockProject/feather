/*
 * cmd_list.c — `ftr list`
 *
 * Walk the local DB and print one "<name> <version>" line per
 * installed package, sorted lexicographically (the DB hands them back
 * already sorted). The directory name is "<name>-<version>", which is
 * ambiguous when either part contains dashes; the manifest recorded in
 * the entry is the authority. Fall back to a last-dash split only when
 * that manifest is missing or unreadable.
 */

#include "common.h"
#include "db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_help(void)
{
	printf("Usage: ftr list\n");
	printf("\n");
	printf("List every installed package as \"<name> <version>\".\n");
}

int cmd_list(int argc, char **argv)
{
	char **names = NULL;
	size_t n = 0;
	size_t i;

	if (argc > 1) {
		const char *a = argv[1];
		if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
			print_help();
			return 0;
		}
		err_log("list: takes no arguments");
		return 2;
	}

	if (ftr_db_list(&names, &n) != 0) {
		err_log("list: cannot read DB");
		return 1;
	}
	for (i = 0; i < n; i++) {
		char *name = NULL;
		char *version = NULL;

		if (ftr_db_entry_identity(names[i], &name, &version) == 0) {
			printf("%s %s\n", name, version);
			free(name);
			free(version);
			continue;
		}

		/* Corrupt/missing manifest: fall back to the directory
		 * name rather than hiding the entry. */
		{
			const char *combo = names[i];
			const char *dash = strrchr(combo, '-');
			if (dash && dash != combo) {
				printf("%.*s %s\n",
				       (int)(dash - combo), combo,
				       dash + 1);
			} else {
				printf("%s\n", combo);
			}
		}
	}
	for (i = 0; i < n; i++) {
		free(names[i]);
	}
	free(names);
	return 0;
}
