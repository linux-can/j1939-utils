// SPDX-License-Identifier: LGPL-2.0-only
// SPDX-FileCopyrightText: 2023 Oleksij Rempel <linux@rempel-privat.de>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include <time.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>

#include "isobusfs_cli.h"
#include "isobusfs_cmn.h"
#include "isobusfs_cmn_dh.h"
#include "isobusfs_cmn_fa.h"

size_t current_test;
bool test_running;
/* set by a test that cannot run in this setup */
static bool test_skipped;
struct timespec test_start_time;

struct isobusfs_cli_test_case {
	int (*test_func)(struct isobusfs_priv *priv, bool *complete);
	const char *test_description;
};

static int isobusfs_cli_test_connect(struct isobusfs_priv *priv, bool *complete)
{
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		priv->state = ISOBUSFS_CLI_STATE_CONNECTING;
		/* fall through */
	case ISOBUSFS_CLI_STATE_CONNECTING:
		if (priv->fs_is_active) {
			*complete = true;
			break;
		}

		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	/* without server all other tests make no sense */
	priv->run_selftest = false;
	*complete = true;

	return ret;
}

static int isobusfs_cli_test_property_req(struct isobusfs_priv *priv, bool *complete)
{
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;

		ret = isobusfs_cli_property_req(priv);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_WAIT_FS_PROPERTIES:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_GET_FS_PROPERTIES_DONE:
		/*
		 * ISO/DIS 11783-13:2021 B.5 defines versions 0 to 4, 255 only
		 * for a client, and B.6 at least 2 simultaneously open files.
		 */
		if (priv->fs_version > 4 || priv->fs_max_open_files < 2) {
			pr_err("FS properties: version %u, max open files %u",
			       priv->fs_version, priv->fs_max_open_files);
			ret = -EINVAL;
			goto test_fail;
		}

		*complete = true;
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	*complete = true;

	return ret;
}

struct isobusfs_cli_test_vs_path {
	const char *path_name;
	enum isobusfs_error error_code;
	/* volume name of a response without error */
	const char *volume_name;
};

static struct isobusfs_cli_test_vs_path test_vs_patterns[] = {
	{ "\\\\vol1", ISOBUSFS_ERR_SUCCESS, "\\\\vol1" },
	{ "\\\\vol1\\dir1\\dir2", ISOBUSFS_ERR_SUCCESS, "\\\\vol1" },
	{ "\\\\vol9", ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND, NULL },
};

size_t current_vs_pattern_test;

static int isobusfs_cli_test_volume_status_req(struct isobusfs_priv *priv, bool *complete)
{
	struct isobusfs_cli_test_vs_path *tp =
		&test_vs_patterns[current_vs_pattern_test];
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		pr_info("Start pattern test: %s", tp->path_name);
		ret = isobusfs_cli_volume_status_req(priv, 0,
						     strlen(tp->path_name),
						     tp->path_name);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_WAIT_VOLUME_STATUS:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_VOLUME_STATUS_DONE:
		/* no file is open and no client reported the volume in use */
		if (priv->error_code != tp->error_code ||
		    (tp->volume_name &&
		     (priv->vol_status != ISOBUSFS_VOL_STATUS_PRESENT ||
		      priv->vol_name_len != strlen(tp->volume_name) ||
		      strcmp(priv->vol_name, tp->volume_name)))) {
			pr_err("volume status of %s: error code %d, status %u, name %s, name length %u",
			       tp->path_name, priv->error_code,
			       priv->vol_status, priv->vol_name,
			       priv->vol_name_len);
			ret = -EINVAL;
			goto test_fail;
		}

		current_vs_pattern_test++;
		if (current_vs_pattern_test >= ARRAY_SIZE(test_vs_patterns))
			*complete = true;
		else
			priv->state = ISOBUSFS_CLI_STATE_SELFTEST;
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	*complete = true;

	return ret;
}

static int isobusfs_cli_test_current_dir_req(struct isobusfs_priv *priv,
					     bool *complete)
{
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;

		ret = isobusfs_cli_get_current_dir_req(priv);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_CURRENT_DIR:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_GET_CURRENT_DIR_FAIL:
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_GET_CURRENT_DIR_DONE:
		*complete = true;
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	*complete = true;

	return ret;
}

struct isobusfs_cli_test_dir_path {
	const char *dir_name;
	bool expect_pass;
	/* current directory the server reports after the change, or NULL */
	const char *current_dir;
	/* error code of a change that fails, not checked if 0 */
	enum isobusfs_error error_code;
	/*
	 * The path syntax does not have this path: the server may refuse
	 * it, and current_dir is checked only if it does not.
	 */
	bool may_fail;
};

/*
 * MCMC0000 in a current_dir below is the manufacturer-specific directory of
 * the client, see isobusfs_cli_test_mfs_path(). Only a client whose NAME
 * has a code other than 0 tells it from a server that ignores the NAME and
 * uses code 0, see isobusfs_create_test_dirs.sh.
 */
static struct isobusfs_cli_test_dir_path test_dir_patterns[] = {
	/* expected result \\vol1\dir1\ */
	{ "\\\\vol1\\dir1", true },
	/* expected result \\vol1\dir1\dir2\ */
	{ "\\\\vol1\\dir1\\dir2", true },
	/* expected result \\vol1\dir1\dir2\dir3\dir4\ */
	{ ".\\dir3\\dir4", true },
	/* expected result \\vol1\dir1\dir2\dir3\dir5\ */
	{ "..\\dir5", true },
	/* expected result \\vol1\ */
	{ "..\\..\\..\\..\\..\\..\\vol1", true },
	/* expected result \\vol1\MCMC0000\ */
	{ "~\\", true, "\\\\vol1\\MCMC0000\\" },
	/* expected result \\vol1\MCMC0000\msd_dir1\msd_dir2\ */
	{ "~\\msd_dir1\\msd_dir2\\", true,
	  "\\\\vol1\\MCMC0000\\msd_dir1\\msd_dir2\\" },
	/* expected result \\vol1\MCMC0000\ */
	{ "\\\\vol1\\~\\", true, "\\\\vol1\\MCMC0000\\" },
	/* expected result \\vol1\MCMC0000\msd_dir1\msd_dir2\ */
	{ "\\\\vol1\\~\\msd_dir1\\msd_dir2", true },
	/* expected result \\vol1\MCMC0000\msd_dir1\msd_dir2\~\ */
	{ ".\\~\\", true,
	  "\\\\vol1\\MCMC0000\\msd_dir1\\msd_dir2\\~\\" },
	/* expected result \\vol1\MCMC0000\msd_dir1\msd_dir2\~\~tilde_dir\ */
	{ "~tilde_dir\\", true,
	  "\\\\vol1\\MCMC0000\\msd_dir1\\msd_dir2\\~\\~tilde_dir\\" },
	/* expected result \\vol1\dir1\~\ */
	{ "\\\\vol1\\dir1\\~", true },
	/* a volume named "~", which does not exist */
	{ "\\\\~\\", false, NULL, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/* expected result: should fail */
	{ "\\\\\\\\\\\\\\\\", false },
	/* Set back to dir1 for other test. Expected result \\vol1\dir1\ */
	{ "\\\\vol1\\dir1", true },

	/* Initialize server path to root: Expected initial state: root */
	{ "\\\\vol1\\dir1", true }, /* Set server path to \\vol1\dir1\ */

	/* Test absolute paths: Expected state: \\vol1\dir1\ */
	{ "\\\\vol1\\dir1\\dir2", true }, /* Changes to \\vol1\dir1\dir2\ */
	{ "\\\\vol1\\dir1", true }, /* Changes back to \\vol1\dir1\ */

	/* Test relative path .\ : Expected state: \\vol1\dir1\ */
	{ ".\\dir2\\dir3\\dir4", true }, /* Changes to \\vol1\dir1\dir2\dir3\dir4\ */
	{ "..\\dir5", true }, /* Changes to \\vol1\dir1\dir2\dir3\dir5\ */
	{ "..\\..\\..\\..\\..\\..\\vol1", true }, /* Changes to \\vol1\ */
	{ ".\\dir1\\dir2", true }, /* Changes back to \\vol1\dir1\dir2 */

	/* Test relative path ..\ : Expected state: \\vol1\dir1\dir2\ */
	{ "..\\", true }, /* Changes to \\vol1\dir1\ */
	{ ".\\dir2", true }, /* Changes back to \\vol1\dir1\dir2\ */
	{ "..\\", true }, /* Changes to \\vol1\dir1\ */

	/* Test navigating up and down: Expected state: \\vol1\dir1\ */
	{ "..\\..\\..\\..\\..\\..\\vol1", true }, /* Changes to \\vol1\ */

	/* prepare for tilde tests */
	{ "\\\\vol1\\", true }, /* Set server path to \\vol1\ */
	/* Tilde used correctly at the beginning of a path */
	/* Replace with the manufacturer-specific directory on the current
	 * volume
	 */
	{ "~\\", true, "\\\\vol1\\MCMC0000\\" },
	/* Tilde used correctly after a volume name */
	/* Replace ~ with the manufacturer-specific directory on vol1 */
	{ "\\\\vol1\\~\\", true, "\\\\vol1\\MCMC0000\\" },

	/* Tilde used in non-root locations, treated as a regular directory */
	{ "\\\\vol1\\dir1\\~", true }, /* Treated as a regular directory named
					* '~' under \\vol1\dir1\
					*/
	{ ".\\~\\", true }, /* Treated as a regular directory named '~' in the
			     * current directory: \\vol1\dir1\~\~\
			     */

	/* Tilde used with a specific manufacturer directory at the root */
	{ "~\\msd_dir1\\msd_dir2", true }, /* Replace ~ and append rest of the
					    * path on the current volume
					    */
	{ "\\\\vol1\\~\\msd_dir1\\msd_dir2", true },
					/* Replace ~ and append rest of the
					 * path on vol1
					 */
	{ ".\\~\\", true }, /* Treated as a regular directory named '~' in the
			     * current directory:
			     * \\vol1\MCMC0000\msd_dir1\msd_dir2\~\
			     */
	{ "~tilde_dir", true }, /* Treated as a regular directory named
				 * '~tilde_dir' in the current directory:
				 * \\vol1\MCMC0000\msd_dir1\msd_dir2\~\
				 * ~tilde_dir\
				 */
	/* A single "\" starts at the root of the current volume. In the
	 * root, "~" is a plain directory name.
	 */
	{ "\\~\\", true, "\\\\vol1\\~\\" },
	{ "\\dir1\\dir2\\", true, "\\\\vol1\\dir1\\dir2\\" },
	{ "\\", true, "\\\\vol1\\" },
	/* a volume named "~", which does not exist */
	{ "\\\\~\\", false, NULL, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/* volume names that only begin like "vol1" or extend it */
	{ "\\\\vol\\", false, NULL, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	{ "\\\\vol11\\", false, NULL, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/* a directory that does not exist */
	{ "\\no_such_dir\\", false, NULL, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },

	/* Test invalid or ambiguous paths: Expected state: \\vol1\ */
	{ "\\\\\\\\\\\\\\\\", false }, /* Invalid path, should fail */

	/*
	 * The path syntax has no two backslashes in a row inside a path. A
	 * server may refuse them; one that accepts them must not keep the
	 * empty name, also not before "..". No "\" is added at the end, and
	 * ".." at the root of a volume goes to "\\".
	 */
	{ "\\\\vol1\\\\dir1", true, "\\\\vol1\\dir1", .may_fail = true },
	{ "\\\\vol1\\dir1\\\\..\\dir1", true, "\\\\vol1\\dir1",
	  .may_fail = true },
	{ "\\\\vol1\\\\..\\vol1", true, "\\\\vol1", .may_fail = true },
	{ "\\\\vol1\\dir1\\\\", true, "\\\\vol1\\dir1\\", .may_fail = true },
	{ "~\\\\msd_dir1", true, "\\\\vol1\\MCMC0000\\msd_dir1",
	  .may_fail = true },
	/* also between the volume and "~", one or two */
	{ "\\\\vol1\\\\~\\msd_dir1", true, "\\\\vol1\\MCMC0000\\msd_dir1",
	  .may_fail = true },
	{ "\\\\vol1\\\\\\~\\msd_dir1", true, "\\\\vol1\\MCMC0000\\msd_dir1",
	  .may_fail = true },

	/*
	 * 5.5 and B.9: no change into the directory of another manufacturer,
	 * also not below it into one that is missing; MCMC9999 is never a
	 * client's (11 bits). A directory of that name deeper down is a plain
	 * one.
	 */
	{ "\\\\vol1\\dir1\\", true, "\\\\vol1\\dir1\\" },
	{ "\\\\vol1\\MCMC9999", false, NULL, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\MCMC9999\\no_such_dir", false, NULL,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	/* also when spelled from the current directory or the volume root */
	{ "..\\MCMC9999", false, NULL, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\MCMC9999", false, NULL, ISOBUSFS_ERR_ACCESS_DENIED },
	/* a denied change keeps the current directory */
	{ ".\\", true, "\\\\vol1\\dir1\\" },
	{ "\\\\vol1\\dir1\\MCMC9999", true },

	/* Set back to dir1 for other tests: Expected state: \\vol1\dir1 */
	{ "\\\\vol1\\dir1", true }, /* Ensure server path is set to \\vol1\dir1 */
};

/*
 * @path with its "MCMC0000" replaced by the manufacturer-specific directory
 * of the client: "MCMC" and the manufacturer code from its NAME (5.5), 0 for
 * a client without a NAME. The code is byte 4 of the NAME and the top
 * 3 bits of byte 3 (ISO 11783-5), taken here without the server's code so
 * that the test checks it. "MCMC0001" is replaced by the directory of a
 * code other than the client's: 0, or 1 for a client of code 0, as
 * isobusfs_create_test_dirs.sh makes it.
 */
static const char *isobusfs_cli_test_mfs_path(struct isobusfs_priv *priv,
					      const char *path)
{
	static char mfs_path[ISOBUSFS_MAX_PATH_NAME_LENGTH];
	uint64_t name = priv->sockname.can_addr.j1939.name;
	uint8_t byte3 = name >> 16, byte4 = name >> 24;
	unsigned int code = (byte4 << 3) | (byte3 >> 5);
	const char *mcmc = strstr(path, "MCMC0000");

	if (!mcmc) {
		mcmc = strstr(path, "MCMC0001");
		if (!mcmc)
			return path;
		code = code ? 0 : 1;
	}

	snprintf(mfs_path, sizeof(mfs_path), "%.*sMCMC%04u%s",
		 (int)(mcmc - path), path, code, mcmc + strlen("MCMC0000"));

	return mfs_path;
}

size_t current_dir_pattern_test;

/*
 * In this selftest run, the server accepted a may_fail row of test 5 with
 * an empty name before ".." and dropped the empty name.
 */
static bool test_empty_name_dropped;

static int isobusfs_cli_test_ccd_req(struct isobusfs_priv *priv, bool *complete)
{
	size_t num_patterns = ARRAY_SIZE(test_dir_patterns);
	struct isobusfs_cli_test_dir_path *tp =
		&test_dir_patterns[current_dir_pattern_test];
	struct timespec current_time;
	const char *expected;
	bool fail = false;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		if (!current_dir_pattern_test &&
		    !priv->sockname.can_addr.j1939.name)
			pr_warn("client without a NAME: test 5 cannot tell \"~\" from a server that ignores the NAME");
		test_start_time = current_time;
		pr_info("Start pattern test: %s", tp->dir_name);
		ret = isobusfs_cli_ccd_req(priv, tp->dir_name,
					   strlen(tp->dir_name));
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_CCD_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_CCD_FAIL:
		fail = true;
		/* fallthrough */
	case ISOBUSFS_CLI_STATE_CCD_DONE:
		if (tp->expect_pass && fail && !tp->may_fail) {
			pr_err("pattern test failed: %s", tp->dir_name);
			ret = -EINVAL;
			goto test_fail;
		} else if (!tp->expect_pass && !fail) {
			pr_err("pattern test failed: %s", tp->dir_name);
			ret = -EINVAL;
			goto test_fail;
		} else if (fail && tp->error_code &&
			   priv->error_code != tp->error_code) {
			pr_err("%s: error code %d, expected %d", tp->dir_name,
			       priv->error_code, tp->error_code);
			ret = -EINVAL;
			goto test_fail;
		}

		if (tp->current_dir && !fail) {
			test_start_time = current_time;
			ret = isobusfs_cli_get_current_dir_req(priv);
			if (ret)
				goto test_fail;
			break;
		}
		goto next_pattern;
	case ISOBUSFS_CLI_STATE_WAIT_CURRENT_DIR:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_GET_CURRENT_DIR_FAIL:
		pr_err("no current directory after %s", tp->dir_name);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_GET_CURRENT_DIR_DONE:
		expected = isobusfs_cli_test_mfs_path(priv, tp->current_dir);
		if (strcmp(priv->current_dir, expected)) {
			pr_err("current directory after %s: %s, expected %s",
			       tp->dir_name, priv->current_dir, expected);
			ret = -EINVAL;
			goto test_fail;
		}
		if (tp->may_fail && strstr(tp->dir_name, "\\\\.."))
			test_empty_name_dropped = true;
next_pattern:
		current_dir_pattern_test++;

		if (current_dir_pattern_test >= num_patterns) {
			*complete = true;
			break;
		}

		priv->state = ISOBUSFS_CLI_STATE_SELFTEST;
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	*complete = true;
	return ret;
}

/*
 * B.15 bits 7 to 5 of the test volume: case-sensitive from FS version 3 on,
 * not removable (isobusfs_create_test_dirs.sh), long filenames. A server
 * started with --removable-volume fails tests 6 and 9.
 */
static uint8_t isobusfs_cli_test_volume_attr(struct isobusfs_priv *priv)
{
	uint8_t attributes = ISOBUSFS_ATTR_NOT_REMOVABLE |
			     ISOBUSFS_ATTR_LONG_FILENAME;

	if (priv->fs_version >= 3)
		attributes |= ISOBUSFS_ATTR_CASE_SENSITIVE;

	return attributes;
}

#define ISOBUSFS_CLI_TEST_VOLUME_ATTR_MASK \
	(ISOBUSFS_ATTR_CASE_SENSITIVE | ISOBUSFS_ATTR_NOT_REMOVABLE | \
	 ISOBUSFS_ATTR_LONG_FILENAME)

struct isobusfs_cli_test_of_path {
	const char *path_name;
	uint8_t flags;
	bool expect_pass;
	/* error code of the response when expect_pass is false */
	uint8_t error_code;
	/* the opened handle is a directory, B.15 bit 4 */
	bool is_dir;
	/*
	 * The path syntax does not have this path: the server may refuse
	 * it, with any error code, unless it accepted one before ".." in
	 * test 5.
	 */
	bool may_fail;
	/* expect_pass is false: refused with any error code */
	bool any_error;
};

static struct isobusfs_cli_test_of_path test_of_patterns[] = {
	/* a directory opened as a file */
	{ "\\\\vol1\\dir1\\dir2", 0, false, ISOBUSFS_ERR_INVALID_ACCESS },
	{ "\\\\vol1\\dir1\\dir2\\", ISOBUSFS_FA_OPEN_DIR, true, 0, true },
	/* "\\name" opens the volume, the volume list cannot be listed yet */
	{ "\\\\vol1", ISOBUSFS_FA_OPEN_DIR, true, 0, true },
	/* a search pattern has no '/' and no control character (A.2.2.1) */
	{ "\\\\vol1\\dir1\\a/b", ISOBUSFS_FA_OPEN_DIR, false,
	  ISOBUSFS_ERR_INVALID_SRC_NAME },
	{ "\\\\vol1\\dir1\\a\x01" "b", ISOBUSFS_FA_OPEN_DIR, false,
	  ISOBUSFS_ERR_INVALID_SRC_NAME },
	{ "\\\\vol1\\dir1\\dir2\\file0", 0, true },
	/* a single "\" starts at the root of the current volume */
	{ "\\dir1\\dir2\\file0", 0, true },
	/* refused, or opened without the empty name before ".." */
	{ "\\\\vol1\\\\..\\vol1\\dir1\\dir2\\file0", 0, true,
	  .may_fail = true },
	/*
	 * Must not open dir1 of vol1 through vol2, which lies inside vol1.
	 * Any error code: a server may refuse the empty name.
	 */
	{ "\\\\vol2\\\\..\\dir1\\dir2\\file0", 0, false,
	  .any_error = true },
	/* "~" is the manufacturer-specific directory of the client */
	{ "~\\msd_dir1\\", ISOBUSFS_FA_OPEN_DIR, true, 0, true },
	/* the own one by name, MCMC0000 is replaced by the client's code */
	{ "\\\\vol1\\MCMC0000\\msd_dir1\\", ISOBUSFS_FA_OPEN_DIR, true, 0, true },
	/*
	 * Code 9999 cannot be a client's (11 bits), so MCMC9999 is always
	 * another manufacturer's directory (5.5), in any case.
	 */
	{ "\\\\vol1\\MCMC9999\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\MCMC9999", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	/* also a missing file: Open File answers it as an existing one */
	{ "\\\\vol1\\MCMC9999\\no_such_file", 0, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\MCMC9999\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\mcmc9999\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\MCMC9999.\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\MCMC9999..\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	/*
	 * Also for write access, on the writeable volume; without
	 * truncation, as the file is kept.
	 */
	{ "\\\\vol2\\MCMC9999\\file0",
	  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol2\\MCMC9999\\file0",
	  ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_APPEND, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\..\\MCMC9999\\", ISOBUSFS_FA_OPEN_DIR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	/* at the root of vol2, which lies inside vol1 */
	{ "\\\\vol2\\MCMC9999\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\vol2\\MCMC9999\\file0", 0, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	/* MCMC0001 becomes code 0, or 1 for a client of code 0 */
	{ "\\\\vol1\\MCMC0001\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED },
	/* with an empty name, it may be refused with another error code */
	{ "\\\\vol1\\\\MCMC9999\\file0", 0, false, ISOBUSFS_ERR_ACCESS_DENIED,
	  .may_fail = true },
	{ "\\\\vol1\\\\.\\MCMC9999\\file0", 0, false,
	  ISOBUSFS_ERR_ACCESS_DENIED, .may_fail = true },
	{ "\\\\vol1\\dir1\\\\..\\MCMC9999\\file0", 0, false,
	  ISOBUSFS_ERR_ACCESS_DENIED, .may_fail = true },
	/*
	 * vol1 of isobusfs_create_test_dirs.sh is not writeable: no
	 * write access and no create flag (C.3.3.3). The seek and read tests
	 * after this one read file1k, so a truncated file fails there too.
	 */
	{ "\\\\vol1\\dir1\\dir2\\file1k", ISOBUSFS_FA_OPEN_FILE_WR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\dir2\\file1k", ISOBUSFS_FA_OPEN_FILE_WO, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	/* a path on the current volume */
	{ "\\dir1\\dir2\\file1k", ISOBUSFS_FA_OPEN_FILE_WR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\dir2\\file1k",
	  ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_APPEND, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\dir2\\file1k",
	  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\dir2\\file0", ISOBUSFS_FA_CREATE_FILE_DIR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\dir2\\new_file", ISOBUSFS_FA_CREATE_FILE_DIR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\dir2\\new_file",
	  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_CREATE_FILE_DIR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\vol1\\dir1\\new_dir\\",
	  ISOBUSFS_FA_OPEN_DIR | ISOBUSFS_FA_CREATE_FILE_DIR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	/* no new volume in the volume list (C.3.3.3) */
	{ "\\\\newvol", ISOBUSFS_FA_OPEN_DIR | ISOBUSFS_FA_CREATE_FILE_DIR, false,
	  ISOBUSFS_ERR_ACCESS_DENIED },
	{ "\\\\newvol\\", ISOBUSFS_FA_OPEN_DIR | ISOBUSFS_FA_CREATE_FILE_DIR,
	  false, ISOBUSFS_ERR_ACCESS_DENIED },
	/* and nothing was created */
	{ "\\\\vol1\\dir1\\dir2\\new_file", 0, false,
	  ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	{ "\\\\vol1\\dir1\\new_dir\\", ISOBUSFS_FA_OPEN_DIR, false,
	  ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/* a directory on a writeable volume, opened as a file for writing */
	{ "\\\\vol2\\", ISOBUSFS_FA_OPEN_FILE_WR, false,
	  ISOBUSFS_ERR_INVALID_ACCESS },
	/* a new file or directory on a volume that does not exist */
	{ "\\\\novol\\file0", ISOBUSFS_FA_CREATE_FILE_DIR, false,
	  ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	{ "\\\\novol\\new_dir", ISOBUSFS_FA_OPEN_DIR | ISOBUSFS_FA_CREATE_FILE_DIR,
	  false, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/*
	 * A FIFO is not a file. A plain open() of it waits for the other
	 * end, so a server that opens it like that stops answering. The
	 * write rows are on vol2: on vol1, which is not writeable, the server
	 * refuses them before it opens the FIFO.
	 */
	{ "\\\\vol1\\vol2\\fifo", 0, false, ISOBUSFS_ERR_INVALID_ACCESS },
	{ "\\\\vol2\\fifo", ISOBUSFS_FA_OPEN_FILE_WO, false,
	  ISOBUSFS_ERR_INVALID_ACCESS },
	{ "\\\\vol2\\fifo", ISOBUSFS_FA_OPEN_FILE_WR, false,
	  ISOBUSFS_ERR_INVALID_ACCESS },
	/* a volume that does not exist is "not found" for writing, too */
	{ "\\\\novol\\file0", ISOBUSFS_FA_OPEN_FILE_WR, false,
	  ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/* a volume that does not exist */
	{ "\\\\novol\\file0", 0, false, ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
	/* the volume list is a directory, not a file */
	{ "\\\\", 0, false, ISOBUSFS_ERR_INVALID_ACCESS },
	/* not "MCMC" and four digits at the root: plain directories */
	{ "\\\\vol1\\MCMC99999\\file0", 0, true },
	{ "\\\\vol1\\MCMC999\\file0", 0, true },
	{ "\\\\vol1\\MCMCabcd\\file0", 0, true },
	{ "\\\\vol1\\MCMC9999.x\\file0", 0, true },
	{ "\\\\vol1\\MCMD9999\\file0", 0, true },
	{ "\\\\vol1\\dir1\\MCMC9999\\file0", 0, true },
	/* not below the root of vol2, only next to it */
	{ "\\\\vol1\\vol2MCMC9999\\file0", 0, true },
	{ "\\\\vol1\\dir1\\dir2\\no_such_file", 0, false,
	  ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND },
};

size_t current_of_pattern_test;
/* handle opened by the current row and not closed yet */
static uint8_t test_of_handle = ISOBUSFS_FILE_HANDLE_ERROR;

static int isobusfs_cli_test_of_req(struct isobusfs_priv *priv, bool *complete)
{
	size_t num_patterns = ARRAY_SIZE(test_of_patterns);
	struct isobusfs_cli_test_of_path *tp =
		&test_of_patterns[current_of_pattern_test];
	bool may_fail = tp->may_fail && !test_empty_name_dropped;
	struct timespec current_time;
	const char *path;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		path = isobusfs_cli_test_mfs_path(priv, tp->path_name);
		pr_info("Start pattern test: %s", path);
		ret = isobusfs_cli_fa_of_req(priv, path, strlen(path), tp->flags);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_VOLUME_STATUS:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		if (tp->expect_pass && !may_fail) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto test_fail;
		}

		if (!may_fail && !tp->any_error &&
		    priv->error_code != tp->error_code) {
			pr_err("pattern test failed: %s: error code %d, expected %d",
			       tp->path_name, priv->error_code, tp->error_code);
			ret = -EINVAL;
			goto test_fail;
		}

		if (priv->handle != ISOBUSFS_FILE_HANDLE_ERROR) {
			pr_err("pattern test failed: %s: handle %d, expected %d",
			       tp->path_name, priv->handle,
			       ISOBUSFS_FILE_HANDLE_ERROR);
			ret = -EINVAL;
			goto test_fail;
		}

		/* C.1.7: nothing is open, so the volume is "Present" */
		ret = isobusfs_cli_volume_status_req(priv, 0, strlen("\\\\vol1"),
						     "\\\\vol1");
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		test_of_handle = priv->handle;

		if (!tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto test_fail;
		}

		if (!!(priv->attributes & ISOBUSFS_ATTR_DIRECTORY) != tp->is_dir ||
		    (priv->attributes & ISOBUSFS_CLI_TEST_VOLUME_ATTR_MASK) !=
		    isobusfs_cli_test_volume_attr(priv)) {
			pr_err("pattern test failed: %s: attributes 0x%02x",
			       tp->path_name, priv->attributes);
			ret = -EINVAL;
			goto test_fail;
		}

		if (priv->handle == ISOBUSFS_FILE_HANDLE_ERROR) {
			priv->state = ISOBUSFS_CLI_STATE_TEST_DONE;
			break;
		}

		/* C.1.7: the volume is "In use" while the handle is open */
		ret = isobusfs_cli_volume_status_req(priv, 0, strlen("\\\\vol1"),
						     "\\\\vol1");
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_VOLUME_STATUS_DONE: {
		/* "In use" after an open, "Present" after a close or failed open */
		uint8_t status = test_of_handle != ISOBUSFS_FILE_HANDLE_ERROR ?
			ISOBUSFS_VOL_STATUS_IN_USE : ISOBUSFS_VOL_STATUS_PRESENT;

		if (priv->error_code || priv->vol_status != status) {
			pr_err("pattern test failed: %s: volume status %u, error code %d, expected status %u",
			       tp->path_name, priv->vol_status,
			       priv->error_code, status);
			ret = -EINVAL;
			goto test_fail;
		}

		if (test_of_handle != ISOBUSFS_FILE_HANDLE_ERROR)
			isobusfs_cli_fa_cf_req(priv, test_of_handle);
		else
			priv->state = ISOBUSFS_CLI_STATE_TEST_DONE;

		break;
	}
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		test_of_handle = ISOBUSFS_FILE_HANDLE_ERROR;
		pr_err("failed to close file: %s", tp->path_name);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		/* C.1.7: after the close, the volume is "Present" again */
		test_of_handle = ISOBUSFS_FILE_HANDLE_ERROR;
		ret = isobusfs_cli_volume_status_req(priv, 0, strlen("\\\\vol1"),
						     "\\\\vol1");
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_TEST_DONE:
		current_of_pattern_test++;

		if (current_of_pattern_test >= num_patterns)
			*complete = true;
		else
			priv->state = ISOBUSFS_CLI_STATE_SELFTEST;

		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	/* do not leave the handle open on the server */
	if (test_of_handle != ISOBUSFS_FILE_HANDLE_ERROR) {
		isobusfs_cli_fa_cf_req(priv, test_of_handle);
		test_of_handle = ISOBUSFS_FILE_HANDLE_ERROR;
	}
	*complete = true;
	return ret;
}

/*
 * vol2 of the selftest lies inside vol1, so one file is open through both
 * volumes. C.1.7: each volume is "In use" while a file is open through it;
 * the server counts the volume each handle was opened through. The test only
 * requires that both volumes report "In use".
 */
enum isobusfs_cli_test_two_vol_op {
	TEST_TWO_VOL_OPEN,
	TEST_TWO_VOL_OPEN_MISSING,
	TEST_TWO_VOL_CLOSE,
	TEST_TWO_VOL_READ,
	TEST_TWO_VOL_STATUS,
};

#define TWO_VOL_NO_SLOT		-1

struct isobusfs_cli_test_two_vol_step {
	enum isobusfs_cli_test_two_vol_op op;
	/* the file to open, or the volume to ask for */
	const char *name;
	/* index into test_two_vol_handles[] to store or close */
	unsigned int slot;
	/* open: a slot with another file, whose handle must differ */
	int differs_from;
	/* close: a slot whose handle may equal this one; then no close */
	int shares_with;
	/* the expected volume status */
	uint8_t status;
};

#define TWO_VOL_OPEN(n, s, d) \
	{ .op = TEST_TWO_VOL_OPEN, .name = (n), .slot = (s), .differs_from = (d), \
	  .shares_with = TWO_VOL_NO_SLOT }
#define TWO_VOL_OPEN_MISSING(n, s) \
	{ .op = TEST_TWO_VOL_OPEN_MISSING, .name = (n), .slot = (s), \
	  .differs_from = TWO_VOL_NO_SLOT, .shares_with = TWO_VOL_NO_SLOT }
#define TWO_VOL_CLOSE(s, sh) \
	{ .op = TEST_TWO_VOL_CLOSE, .slot = (s), .differs_from = TWO_VOL_NO_SLOT, \
	  .shares_with = (sh) }
#define TWO_VOL_READ(s) \
	{ .op = TEST_TWO_VOL_READ, .slot = (s), \
	  .differs_from = TWO_VOL_NO_SLOT, .shares_with = TWO_VOL_NO_SLOT }
#define TWO_VOL_STATUS(n, st) \
	{ .op = TEST_TWO_VOL_STATUS, .name = (n), .differs_from = TWO_VOL_NO_SLOT, \
	  .shares_with = TWO_VOL_NO_SLOT, .status = (st) }

static const struct isobusfs_cli_test_two_vol_step test_two_vol_steps[] = {
	TWO_VOL_OPEN("\\\\vol1\\vol2\\file0", 0, TWO_VOL_NO_SLOT),
	TWO_VOL_OPEN("\\\\vol2\\file0", 1, TWO_VOL_NO_SLOT),
	TWO_VOL_STATUS("\\\\vol1", ISOBUSFS_VOL_STATUS_IN_USE),
	TWO_VOL_STATUS("\\\\vol2", ISOBUSFS_VOL_STATUS_IN_USE),
	/* a failed open leaves the volume of the open handles alone */
	TWO_VOL_OPEN_MISSING("\\\\vol2\\no_such_file", 2),
	TWO_VOL_STATUS("\\\\vol1", ISOBUSFS_VOL_STATUS_IN_USE),
	/* another file on vol1 gets its own handle */
	TWO_VOL_OPEN("\\\\vol1\\dir1\\dir2\\file0", 2, 0),
	TWO_VOL_CLOSE(2, TWO_VOL_NO_SLOT),
	/*
	 * The same file through the same volume: isobusfs-srv gives it another
	 * handle. A server that gives the same one is tolerated; the handle is
	 * then closed once.
	 */
	TWO_VOL_OPEN("\\\\vol1\\vol2\\file0", 3, TWO_VOL_NO_SLOT),
	TWO_VOL_CLOSE(3, 0),
	TWO_VOL_STATUS("\\\\vol1", ISOBUSFS_VOL_STATUS_IN_USE),
	TWO_VOL_CLOSE(1, TWO_VOL_NO_SLOT),
	/* slot 0 still reads the file after the other closes */
	TWO_VOL_READ(0),
	TWO_VOL_STATUS("\\\\vol2", ISOBUSFS_VOL_STATUS_PRESENT),
	TWO_VOL_STATUS("\\\\vol1", ISOBUSFS_VOL_STATUS_IN_USE),
	TWO_VOL_CLOSE(0, TWO_VOL_NO_SLOT),
	TWO_VOL_STATUS("\\\\vol1", ISOBUSFS_VOL_STATUS_PRESENT),
};

/* the content of file0, from isobusfs_create_test_dirs.sh */
#define TWO_VOL_FILE0		"hello"

static size_t test_two_vol_step;
static uint8_t test_two_vol_handles[4];

static int
isobusfs_cli_test_two_vol_send(struct isobusfs_priv *priv,
			       const struct isobusfs_cli_test_two_vol_step *step)
{
	switch (step->op) {
	case TEST_TWO_VOL_OPEN:
	case TEST_TWO_VOL_OPEN_MISSING:
		return isobusfs_cli_fa_of_req(priv, step->name,
					      strlen(step->name),
					      ISOBUSFS_FA_OPEN_FILE_RO);
	case TEST_TWO_VOL_CLOSE:
		return isobusfs_cli_fa_cf_req(priv,
					      test_two_vol_handles[step->slot]);
	case TEST_TWO_VOL_READ:
		return isobusfs_cli_fa_rf_req(priv,
					      test_two_vol_handles[step->slot],
					      strlen(TWO_VOL_FILE0));
	case TEST_TWO_VOL_STATUS:
		return isobusfs_cli_volume_status_req(priv, 0,
						      strlen(step->name),
						      step->name);
	}

	return -EINVAL;
}

static int isobusfs_cli_test_two_vol(struct isobusfs_priv *priv,
				     bool *complete)
{
	const struct isobusfs_cli_test_two_vol_step *step =
		&test_two_vol_steps[test_two_vol_step];
	struct timespec current_time;
	unsigned int i, j;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_two_vol_step = 0;
		for (i = 0; i < ARRAY_SIZE(test_two_vol_handles); i++)
			test_two_vol_handles[i] = ISOBUSFS_FILE_HANDLE_ERROR;
		step = &test_two_vol_steps[0];
		goto send;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_VOLUME_STATUS:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		return 0;
	case ISOBUSFS_CLI_STATE_RF_DONE: {
		bool data_ok = priv->read_data_len == strlen(TWO_VOL_FILE0) &&
			!memcmp(priv->read_data, TWO_VOL_FILE0,
				priv->read_data_len);

		free(priv->read_data);
		priv->read_data = NULL;
		if (!data_ok) {
			pr_err("two volumes test failed: wrong data through slot %u",
			       step->slot);
			ret = -EINVAL;
			goto test_fail;
		}
		break;
	}
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		pr_err("two volumes test failed: read through slot %u, error code %d",
		       step->slot, priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		test_two_vol_handles[step->slot] = priv->handle;
		if (step->op == TEST_TWO_VOL_OPEN_MISSING) {
			pr_err("two volumes test failed: %s: opened", step->name);
			ret = -EINVAL;
			goto test_fail;
		}
		if (priv->handle == ISOBUSFS_FILE_HANDLE_ERROR) {
			pr_err("two volumes test failed: %s: no handle",
			       step->name);
			ret = -EINVAL;
			goto test_fail;
		}
		if (step->differs_from != TWO_VOL_NO_SLOT &&
		    priv->handle == test_two_vol_handles[step->differs_from]) {
			pr_err("two volumes test failed: %s: handle %u of another file",
			       step->name, priv->handle);
			ret = -EINVAL;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		if (step->op == TEST_TWO_VOL_OPEN_MISSING &&
		    priv->error_code == ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND)
			break;
		pr_err("two volumes test failed: %s: error code %d",
		       step->name, priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		test_two_vol_handles[step->slot] = ISOBUSFS_FILE_HANDLE_ERROR;
		break;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		test_two_vol_handles[step->slot] = ISOBUSFS_FILE_HANDLE_ERROR;
		pr_err("two volumes test failed: close of handle slot %u",
		       step->slot);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_VOLUME_STATUS_DONE:
		if (priv->error_code || priv->vol_status != step->status) {
			pr_err("two volumes test failed: step %zu, %s: volume status %u, error code %d, expected status %u",
			       test_two_vol_step, step->name, priv->vol_status,
			       priv->error_code, step->status);
			ret = -EINVAL;
			goto test_fail;
		}
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	for (;;) {
		test_two_vol_step++;
		if (test_two_vol_step >= ARRAY_SIZE(test_two_vol_steps)) {
			*complete = true;
			return 0;
		}
		step = &test_two_vol_steps[test_two_vol_step];
		if (step->op != TEST_TWO_VOL_CLOSE ||
		    step->shares_with == TWO_VOL_NO_SLOT ||
		    test_two_vol_handles[step->slot] !=
		    test_two_vol_handles[step->shares_with])
			break;
		/* the open reused the handle of the other slot: no close */
		test_two_vol_handles[step->slot] = ISOBUSFS_FILE_HANDLE_ERROR;
	}

send:
	test_start_time = current_time;
	ret = isobusfs_cli_test_two_vol_send(priv, step);
	if (ret)
		goto test_fail;

	return 0;

test_fail:
	/* do not leave a handle open on the server, and close each once */
	for (i = 0; i < ARRAY_SIZE(test_two_vol_handles); i++) {
		if (test_two_vol_handles[i] == ISOBUSFS_FILE_HANDLE_ERROR)
			continue;

		isobusfs_cli_fa_cf_req(priv, test_two_vol_handles[i]);
		for (j = i + 1; j < ARRAY_SIZE(test_two_vol_handles); j++) {
			if (test_two_vol_handles[j] == test_two_vol_handles[i])
				test_two_vol_handles[j] =
					ISOBUSFS_FILE_HANDLE_ERROR;
		}
		test_two_vol_handles[i] = ISOBUSFS_FILE_HANDLE_ERROR;
	}
	*complete = true;
	return ret;
}

static uint32_t isobusfs_cli_calculate_sum(uint8_t *data, size_t size,
					   uint32_t offset);

struct isobusfs_cli_test_sf_path {
	const char *path_name;
	uint8_t flags;
	uint8_t position_mode;
	int32_t offset;
	/* file pointer after the seek, also after a failed one */
	uint32_t position;
	/* bytes read at that position and compared with the file */
	uint32_t read_size;
	bool expect_pass;
	/* error code of the response when expect_pass is false */
	uint8_t error_code;
	/* if not 0, file pointer set with SEEK_SET before the seek under test */
	uint32_t start;
	/* if not 0, bytes read from 0 before the seek under test, not with start */
	uint32_t pre_read;
};

static struct isobusfs_cli_test_sf_path test_sf_patterns[] = {
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_SET, 0, 0, 4, true },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_SET, 10, 10, 4, true },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_END, -4, 1020, 4, true },
	/* a position outside the file, with the file pointer at 0 */
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_SET, -1, 0, 4, false,
	  ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_CUR, -1, 0, 4, false,
	  ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_END, 1, 0, 4, false,
	  ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
	/* SEEK_CUR from file pointer 10 */
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 10,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = 4,
	  .position = 14, .read_size = 4, .expect_pass = true },
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 10,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = -11,
	  .position = 10, .read_size = 4, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
	/* past the end of the file, with the file pointer not at the end */
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_SET, 1025, 0, 4, false,
	  ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 10,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = 1015,
	  .position = 10, .read_size = 4, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
	/* the end of the file is a valid position, nothing is left to read */
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, ISOBUSFS_FA_SEEK_SET, 1024, 1024, 0, true },
	/* past the end of the file, with the file pointer at the end */
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = 1,
	  .position = 1024, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_END_OF_FILE },
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_SET, .offset = 1025,
	  .position = 1024, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_END_OF_FILE },
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_END, .offset = 1,
	  .position = 1024, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_END_OF_FILE },
	/* the largest offset, with the file pointer at the end */
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = INT32_MAX,
	  .position = 1024, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_END_OF_FILE },
	/* the seek to the end moved the file pointer there */
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = -4,
	  .position = 1020, .read_size = 4, .expect_pass = true },
	/* after Read File moved the file pointer */
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .pre_read = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = 1,
	  .position = 1024, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_END_OF_FILE },
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .pre_read = 10,
	  .position_mode = ISOBUSFS_FA_SEEK_CUR, .offset = 4,
	  .position = 14, .read_size = 4, .expect_pass = true },
	/* before the start of the file, also with the file pointer at the end */
	{ .path_name = "\\\\vol1\\dir1\\dir2\\file1k", .start = 1024,
	  .position_mode = ISOBUSFS_FA_SEEK_SET, .offset = -1,
	  .position = 1024, .expect_pass = false,
	  .error_code = ISOBUSFS_ERR_INVALID_REQUESTED_LENGHT },
};

size_t current_sf_pattern_test;
/* the seek to tp->start is sent, its response not yet handled */
static bool sf_start_pending;
/* the read of tp->pre_read bytes is sent, its response not yet handled */
static bool sf_pre_read_pending;
/* the seek by 0 after a failed seek is sent, its response not yet handled */
static bool sf_probe_pending;

static int isobusfs_cli_test_sf_req(struct isobusfs_priv *priv, bool *complete)
{
	size_t num_patterns = ARRAY_SIZE(test_sf_patterns);
	struct isobusfs_cli_test_sf_path *tp =
		&test_sf_patterns[current_sf_pattern_test];
	struct timespec current_time;
	bool data_ok;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		sf_start_pending = false;
		sf_pre_read_pending = false;
		sf_probe_pending = false;
		pr_info("Start pattern test: %s", tp->path_name);
		ret = isobusfs_cli_fa_of_req(priv, tp->path_name,
					     strlen(tp->path_name), tp->flags);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_WAIT_SF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto close_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		/* expect_pass is about the seek, the open must succeed */
		pr_err("pattern test failed: cannot open %s", tp->path_name);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		if (tp->start) {
			sf_start_pending = true;
			ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
						     ISOBUSFS_FA_SEEK_SET,
						     tp->start);
		} else if (tp->pre_read) {
			sf_pre_read_pending = true;
			ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
						     tp->pre_read);
		} else {
			ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
						     tp->position_mode,
						     tp->offset);
		}
		if (ret)
			goto close_fail;
		break;
	case ISOBUSFS_CLI_STATE_SF_FAIL:
		if (tp->expect_pass || sf_start_pending || sf_probe_pending) {
			pr_err("pattern test failed: %s: error code %d",
			       tp->path_name, priv->error_code);
			ret = -EINVAL;
			goto close_fail;
		}

		if (priv->error_code != tp->error_code) {
			pr_err("pattern test failed: %s: error code %d, expected %d",
			       tp->path_name, priv->error_code, tp->error_code);
			ret = -EINVAL;
			goto close_fail;
		}

		if (priv->error_code == ISOBUSFS_ERR_END_OF_FILE &&
		    priv->read_offset != tp->position) {
			pr_err("pattern test failed: %s: position %u in the failed seek, expected %u",
			       tp->path_name, priv->read_offset, tp->position);
			ret = -EINVAL;
			goto close_fail;
		}

		/*
		 * The file pointer must not move on a failed seek
		 * (ISO/DIS 11783-13:2021 C.3.4.1): a seek by 0 reports
		 * it, the read after it checks the data there.
		 */
		sf_probe_pending = true;
		ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
					     ISOBUSFS_FA_SEEK_CUR, 0);
		if (ret)
			goto close_fail;
		break;
	case ISOBUSFS_CLI_STATE_SF_DONE:
		if (sf_probe_pending) {
			sf_probe_pending = false;
			if (priv->read_offset != tp->position) {
				pr_err("pattern test failed: %s: position %u after the failed seek, expected %u",
				       tp->path_name, priv->read_offset,
				       tp->position);
				ret = -EINVAL;
				goto close_fail;
			}

			ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
						     tp->read_size);
			if (ret)
				goto close_fail;
			break;
		}

		if (sf_start_pending) {
			sf_start_pending = false;
			if (priv->read_offset != tp->start) {
				pr_err("pattern test failed: %s: position %u, expected %u",
				       tp->path_name, priv->read_offset,
				       tp->start);
				ret = -EINVAL;
				goto close_fail;
			}

			ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
						     tp->position_mode,
						     tp->offset);
			if (ret)
				goto close_fail;
			break;
		}

		if (!tp->expect_pass) {
			pr_err("pattern test failed: %s: seek did not fail",
			       tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (priv->read_offset != tp->position) {
			pr_err("pattern test failed: %s: position %u, expected %u",
			       tp->path_name, priv->read_offset, tp->position);
			ret = -EINVAL;
			goto close_fail;
		}

		ret = isobusfs_cli_fa_rf_req(priv, priv->handle, tp->read_size);
		if (ret)
			goto close_fail;
		break;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		pr_err("pattern test failed: %s: read failed, error code %d",
		       tp->path_name, priv->error_code);
		ret = -EINVAL;
		goto close_fail;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		if (sf_pre_read_pending) {
			sf_pre_read_pending = false;
			data_ok = priv->read_data_len == tp->pre_read;
			free(priv->read_data);
			priv->read_data = NULL;
			if (!data_ok) {
				pr_err("pattern test failed: %s: read %zu bytes, expected %u",
				       tp->path_name, priv->read_data_len,
				       tp->pre_read);
				ret = -EINVAL;
				goto close_fail;
			}

			ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
						     tp->position_mode,
						     tp->offset);
			if (ret)
				goto close_fail;
			break;
		}

		/* the data must be the file content at tp->position */
		data_ok = priv->read_data_len == tp->read_size &&
			  isobusfs_cli_calculate_sum(priv->read_data,
						     priv->read_data_len,
						     tp->position) ==
			  isobusfs_cli_calculate_sum(NULL, priv->read_data_len,
						     tp->position);
		free(priv->read_data);
		priv->read_data = NULL;

		if (!data_ok) {
			pr_err("pattern test failed: %s: wrong data at position %u",
			       tp->path_name, tp->position);
			ret = -EINVAL;
			goto close_fail;
		}

		/* fall through */
	case ISOBUSFS_CLI_STATE_TEST_CLEANUP:
		if (priv->handle != ISOBUSFS_FILE_HANDLE_ERROR)
			isobusfs_cli_fa_cf_req(priv, priv->handle);
		else
			priv->state = ISOBUSFS_CLI_STATE_TEST_DONE;

		break;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("failed to close file: %s", tp->path_name);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_CF_DONE:
	case ISOBUSFS_CLI_STATE_TEST_DONE:
		current_sf_pattern_test++;

		if (current_sf_pattern_test >= num_patterns)
			*complete = true;
		else
			priv->state = ISOBUSFS_CLI_STATE_SELFTEST;
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

close_fail:
	/* do not leave the file open on the server */
	isobusfs_cli_fa_cf_req(priv, priv->handle);
test_fail:
	*complete = true;
	return ret;
}

struct isobusfs_cli_test_rf_path {
	const char *path_name;
	uint8_t flags;
	uint32_t offset;
	uint32_t read_size;
	uint32_t expected_size;
	bool expect_pass;
};

static struct isobusfs_cli_test_rf_path test_rf_patterns[] = {
	/* expected result \\vol1\dir1\dir2\ */
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, 0, 0, 0, true },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, 0, 1, 1, true },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, 1, 1, 1, true },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, 2, 1, 1, true },
	{ "\\\\vol1\\dir1\\dir2\\file1k", 0, 3, 1, 1, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 0, 8, 8, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 0, 8 * 100, 8 * 100, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 100, 8 * 100, 8 * 100, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 0, ISOBUSFS_MAX_DATA_LENGH, ISOBUSFS_MAX_DATA_LENGH, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 0, (ISOBUSFS_MAX_DATA_LENGH & ~3) + 16, (ISOBUSFS_MAX_DATA_LENGH & ~3) + 16, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 0, ISOBUSFS_MAX_DATA_LENGH + 1, ISOBUSFS_MAX_DATA_LENGH + 1, true },
	{ "\\\\vol1\\dir1\\dir2\\file1m", 0, 0, UINT32_MAX, 1024 * 1024, true },
};

size_t current_rf_pattern_test;

static uint32_t isobusfs_cli_calculate_sum(uint8_t *data, size_t size,
					   uint32_t offset)
{
	const uint8_t xor_pattern[] = {0xde, 0xad, 0xbe, 0xef};
	uint32_t actual_sum = 0;
	uint32_t current_value = 0;
	uint8_t byte_offset = 0;
	size_t idx;

	byte_offset = offset % 4;

	for (idx = 0; idx < size; idx++) {
		uint8_t byte;

		if (data) {
			byte = data[idx] ^ xor_pattern[byte_offset];
			current_value |= (byte << ((3 - byte_offset) * 8));
		} else {
			uint32_t value_at_offset;

			/* if no data is provided, generate the data based on
			 * offset
			 */

			value_at_offset = (offset + idx) / 4;
			byte_offset = (offset + idx) % 4;
			byte = (value_at_offset >> ((3 - byte_offset) * 8)) & 0xff;
			current_value |= (byte << ((3 - byte_offset) * 8));
		}

		if (byte_offset == 3) {
			actual_sum += current_value;
			current_value = 0;
		}

		byte_offset = (byte_offset + 1) % 4;

		/* if this is the last byte in the buffer but it's not aligned,
		 * add the partial uint32_t to the sum
		 */
		if (idx == size - 1 && byte_offset != 0)
			actual_sum += current_value;
	}

	return actual_sum;
}

static int isobusfs_cli_test_rf_req(struct isobusfs_priv *priv, bool *complete)
{
	size_t num_patterns = ARRAY_SIZE(test_rf_patterns);
	struct isobusfs_cli_test_rf_path *tp =
		&test_rf_patterns[current_rf_pattern_test];
	/* the last Read File Request, repeated once after a timeout */
	static uint16_t rf_count;
	static bool rf_repeated;
	uint32_t actual_sum, expected_sum;
	struct timespec current_time;
	int64_t remaining_size;
	ssize_t read_size;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		pr_info("Start read test. Path: %s, size: %d, offset: %d, flags: %x",
			tp->path_name, tp->read_size, tp->offset, tp->flags);
		ret = isobusfs_cli_fa_of_req(priv, tp->path_name,
					     strlen(tp->path_name), tp->flags);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		if (tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto test_fail;
		}

		priv->state = ISOBUSFS_CLI_STATE_TEST_DONE;
		break;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		if (!tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
					     ISOBUSFS_FA_SEEK_SET, tp->offset);
		if (ret)
			goto close_fail;
		break;
	case ISOBUSFS_CLI_STATE_SF_FAIL:
		if (tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		priv->state = ISOBUSFS_CLI_STATE_TEST_DONE;
		break;
	case ISOBUSFS_CLI_STATE_SF_DONE:
		if (!tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (priv->read_offset != tp->offset) {
			pr_err("Not expected read offset: %s", tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (tp->read_size > 0xffff)
			read_size = 0xffff;
		else
			read_size = tp->read_size;

		ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
			   read_size);
		if (ret)
			goto close_fail;
		test_start_time = current_time;
		rf_count = read_size;
		rf_repeated = false;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_SF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec < 5)
			break;

		if (priv->state == ISOBUSFS_CLI_STATE_WAIT_RF_RESP &&
		    !rf_repeated) {
			pr_warn("no Read File Response, repeating the request");
			ret = isobusfs_cli_fa_rf_req_repeat(priv, priv->handle,
							    rf_count);
			if (ret)
				goto close_fail;
			test_start_time = current_time;
			rf_repeated = true;
			break;
		}

		ret = -ETIMEDOUT;
		goto close_fail;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		if (tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		priv->state = ISOBUSFS_CLI_STATE_TEST_CLEANUP;
		break;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		if (!tp->expect_pass) {
			pr_err("pattern test failed: %s", tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		}

		pr_info("read file size: %zu", priv->read_data_len);
		actual_sum = isobusfs_cli_calculate_sum(priv->read_data,
							priv->read_data_len,
							priv->read_offset);
		expected_sum = isobusfs_cli_calculate_sum(NULL,
							  priv->read_data_len,
							  priv->read_offset);
		if (actual_sum != expected_sum) {
			pr_err("pattern test failed: incorrect sum in %s. Sum got: %d, expected: %d",
			       tp->path_name, actual_sum, expected_sum);
			isobusfs_cmn_dump_last_x_bytes(priv->read_data,
						       priv->read_data_len, 16);

			ret = -EINVAL;
			goto close_fail;
		} else {
			pr_info("pattern test passed: %s. Sum got: %d, expected: %d",
				tp->path_name, actual_sum, expected_sum);
			isobusfs_cmn_dump_last_x_bytes(priv->read_data,
						       priv->read_data_len, 16);
		}

		free(priv->read_data);
		priv->read_data = NULL;

		remaining_size = ((int64_t)tp->offset + tp->read_size) -
				((int64_t)priv->read_offset + priv->read_data_len);
		pr_debug("remaining_size: %lld, read_offset: %u, read_data_len: %zu, test read size: %u, test offset %u",
			 (long long)remaining_size, priv->read_offset, priv->read_data_len,
			 tp->read_size, tp->offset);
		if (remaining_size < 0) {
			pr_err("pattern test failed: %s. Read size is too big",
			       tp->path_name);
			ret = -EINVAL;
			goto close_fail;
		} else if (remaining_size == 0) {
			if (tp->read_size > tp->expected_size) {
				pr_err("read test failed: %s. Server returned more data than expected file size (%u > %u)",
				       tp->path_name, tp->read_size, tp->expected_size);
				ret = -EINVAL;
				goto close_fail;
			}
		} else if (remaining_size > 0 && priv->read_data_len != 0) {
			priv->read_offset += priv->read_data_len;

			if (remaining_size > 0xffff)
				read_size = 0xffff;
			else
				read_size = remaining_size;

			ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
						     read_size);
			if (ret)
				goto close_fail;
			test_start_time = current_time;
			rf_count = read_size;
			rf_repeated = false;
			break;
		} else if (remaining_size > 0 && priv->read_data_len == 0) {
			if (tp->read_size > tp->expected_size &&
			    tp->read_size - remaining_size == tp->expected_size &&
			    priv->error_code == ISOBUSFS_ERR_END_OF_FILE) {
				/* this is acceptable case when read size
				 * is larger than actual file size
				 */
				pr_info("read test passed: %s. Reached end of file as expected.",
					tp->path_name);
			} else {
				pr_err("read test failed: %s. Server returned zero bytes, error code %d, but expected more data: %lld",
				       tp->path_name, priv->error_code,
				       (long long)remaining_size);
				ret = -EINVAL;
				goto close_fail;
			}
		}

		/* fall troth */
	case ISOBUSFS_CLI_STATE_TEST_CLEANUP:
		if (priv->handle != ISOBUSFS_FILE_HANDLE_ERROR) {
			isobusfs_cli_fa_cf_req(priv, priv->handle);
			test_start_time = current_time;
		} else {
			priv->state = ISOBUSFS_CLI_STATE_TEST_DONE;
		}

		break;
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("failed to close file: %s", tp->path_name);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_CF_DONE:
	case ISOBUSFS_CLI_STATE_TEST_DONE:
		current_rf_pattern_test++;

		if (current_rf_pattern_test >= num_patterns)
			*complete = true;
		else
			priv->state = ISOBUSFS_CLI_STATE_SELFTEST;

		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

close_fail:
	/* do not leave the file open on the server */
	isobusfs_cli_fa_cf_req(priv, priv->handle);
test_fail:
	*complete = true;
	return ret;
}

struct isobusfs_cli_test_dir_entry {
	const char *dir_name;
	/* NULL: the listing must be empty */
	const char *entry_name;
	/* attribute bits to compare, and the value they must have */
	uint8_t attr_mask;
	uint8_t attr_value;
	/* number of listed entries, 0 for not checked */
	uint16_t count;
	/* keep the handle open until the next row is done */
	bool keep_open;
};

/*
 * With the trailing backslash, the Read File Requests return the content of
 * the directory (ISO/DIS 11783-13:2021 C.3.3.2).
 */
static struct isobusfs_cli_test_dir_entry test_dir_entries[] = {
	{ "\\\\vol1\\dir1\\dir2\\", "file0", ISOBUSFS_ATTR_DIRECTORY, 0 },
	{ "\\\\vol1\\dir1\\dir2\\", "file1k", ISOBUSFS_ATTR_DIRECTORY, 0 },
	{ "\\\\vol1\\dir1\\dir2\\", "file1m", ISOBUSFS_ATTR_DIRECTORY, 0 },
	{ "\\\\vol1\\dir1\\dir2\\", "dir3", ISOBUSFS_ATTR_DIRECTORY,
	  ISOBUSFS_ATTR_DIRECTORY },
	/* a space and UTF-8 characters are valid in a name */
	{ "\\\\vol1\\dir1\\dir2\\", "with space", ISOBUSFS_ATTR_DIRECTORY, 0 },
	{ "\\\\vol1\\dir1\\dir2\\", "unicode_名字", ISOBUSFS_ATTR_DIRECTORY,
	  ISOBUSFS_ATTR_DIRECTORY },
	/* a name not ending in '\' is a search pattern (A.2.3.3) */
	{ "\\\\vol1\\dir1\\dir2", "dir2", ISOBUSFS_ATTR_DIRECTORY,
	  ISOBUSFS_ATTR_DIRECTORY, 1 },
	/* two patterns on one directory can be open at once */
	{ "\\\\vol1\\dir1\\dir2\\file?", "file0", ISOBUSFS_ATTR_DIRECTORY, 0, 1,
	  true },
	{ "\\\\vol1\\dir1\\dir2\\file*", "file1m", ISOBUSFS_ATTR_DIRECTORY, 0, 3 },
	{ "\\\\vol1\\dir1\\dir2\\file0*", "file0", ISOBUSFS_ATTR_DIRECTORY, 0, 1 },
	{ "\\\\vol1\\dir1\\dir2\\*1?", "file1k", ISOBUSFS_ATTR_DIRECTORY, 0, 2 },
	{ "\\\\vol1\\dir1\\dir2\\unicode_??", "unicode_名字",
	  ISOBUSFS_ATTR_DIRECTORY, ISOBUSFS_ATTR_DIRECTORY, 1 },
	{ "\\\\vol1\\dir1\\dir2\\*_??", "unicode_名字",
	  ISOBUSFS_ATTR_DIRECTORY, ISOBUSFS_ATTR_DIRECTORY, 1 },
	{ "\\\\vol1\\dir1\\dir2\\file9*", NULL },
	/* '?' is exactly one character, and the match is case-sensitive */
	{ "\\\\vol1\\dir1\\dir2\\file0?", NULL },
	{ "\\\\vol1\\dir1\\dir2\\FILE*", NULL },
	/* the FIFO of the test volume is not a file, so it is not listed */
	{ "\\\\vol1\\vol2\\fifo*", NULL },
	/* "." and ".." are not patterns, they are part of the path (A.2.3.1) */
	{ "\\\\vol1\\dir1\\dir2\\dir3\\..", "dir3", ISOBUSFS_ATTR_DIRECTORY,
	  ISOBUSFS_ATTR_DIRECTORY },
	{ "\\\\vol1\\dir1\\dir2\\.", "file0", ISOBUSFS_ATTR_DIRECTORY, 0 },
	/* a pattern in the manufacturer-specific directory */
	{ "~\\msd*", "msd_dir1", ISOBUSFS_ATTR_DIRECTORY,
	  ISOBUSFS_ATTR_DIRECTORY, 1 },
};

/* A.2.2.1: a name has no byte below 0x20, no 0x7F, '\', '*' or '?' */
static bool isobusfs_cli_test_is_bad_name(const char *name)
{
	const unsigned char *p;

	for (p = (const unsigned char *)name; *p; p++) {
		if (*p < 0x20 || *p == 0x7f)
			return true;
	}

	return strpbrk(name, "\\*?") != NULL;
}

size_t current_dir_entry_test;
/* Count of the last Read File Response on the directory */
static uint16_t test_rd_count;
/* handle of a keep_open row */
static uint8_t test_rd_kept = ISOBUSFS_FILE_HANDLE_ERROR;

/*
 * The Count of a Read File Response on a directory handle is a number of
 * directory entries, not of bytes, so keep all data of the response.
 */
static int isobusfs_cli_test_rd_res(struct isobusfs_priv *priv,
				    struct isobusfs_msg *msg, void *ctx,
				    int error)
{
	struct isobusfs_read_file_response *res;
	size_t len;

	if (priv->state != ISOBUSFS_CLI_STATE_WAIT_RF_RESP)
		return 0;

	if (error || msg->len < (ssize_t)sizeof(*res)) {
		priv->state = ISOBUSFS_CLI_STATE_RF_FAIL;
		return 0;
	}

	res = (struct isobusfs_read_file_response *)msg->buf;
	if (!isobusfs_cli_tan_is_valid(res->tan, priv)) {
		priv->state = ISOBUSFS_CLI_STATE_RF_FAIL;
		return 0;
	}

	if (res->error_code) {
		priv->error_code = res->error_code;
		priv->state = ISOBUSFS_CLI_STATE_RF_FAIL;
		return 0;
	}

	len = (size_t)msg->len - sizeof(*res);
	free(priv->read_data);
	priv->read_data = malloc(len ? len : 1);
	if (!priv->read_data) {
		priv->read_data_len = 0;
		priv->state = ISOBUSFS_CLI_STATE_RF_FAIL;
		return 0;
	}

	memcpy(priv->read_data, res->data, len);
	priv->read_data_len = len;
	test_rd_count = le16toh(res->count);
	priv->state = ISOBUSFS_CLI_STATE_RF_DONE;

	return 0;
}

static int isobusfs_cli_test_rd_req(struct isobusfs_priv *priv, bool *complete)
{
	size_t num_patterns = ARRAY_SIZE(test_dir_entries);
	struct isobusfs_cli_test_dir_entry *tp =
		&test_dir_entries[current_dir_entry_test];
	char name[ISOBUSFS_MAX_DIR_ENTRY_NAME_LENGTH + 1];
	uint16_t file_date, file_time;
	struct timespec current_time;
	uint8_t attributes;
	uint32_t file_size;
	uint16_t entries = 0;
	bool dot_entry = false;
	bool bad_name = false;
	bool bad_volume_attr = false;
	bool found = false;
	uint8_t found_attr = 0;
	size_t pos = 0, data_len;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		pr_info("Start directory test: %s, entry %s", tp->dir_name,
			tp->entry_name ? tp->entry_name : "(none)");
		ret = isobusfs_cli_fa_of_req(priv, tp->dir_name,
					     strlen(tp->dir_name),
					     ISOBUSFS_FA_OPEN_DIR);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto close_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		if (priv->handle == test_rd_kept) {
			pr_err("directory test failed: %s: handle %u is still open",
			       tp->dir_name, priv->handle);
			ret = -EINVAL;
			goto close_fail;
		}

		test_start_time = current_time;
		priv->error_code = 0;
		ret = isobusfs_cli_send_and_register_fa_rf_event(priv,
				priv->handle,
				ISOBUSFS_MAX_DATA_LENGH / ISOBUSFS_MIN_DIR_ENTRY_SIZE,
				isobusfs_cli_test_rd_res, NULL);
		if (ret)
			goto close_fail;

		break;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		/*
		 * Count is a number of entries: all of them must parse, and
		 * they must fill the data.
		 */
		while (entries < test_rd_count &&
		       isobusfs_cli_extract_directory_entry(priv->read_data,
							    priv->read_data_len,
							    &pos, name,
							    &attributes,
							    &file_date,
							    &file_time,
							    &file_size)) {
			entries++;
			if (!strcmp(name, ".") || !strcmp(name, ".."))
				dot_entry = true;
			if (isobusfs_cli_test_is_bad_name(name))
				bad_name = true;
			if ((attributes & ISOBUSFS_CLI_TEST_VOLUME_ATTR_MASK) !=
			    isobusfs_cli_test_volume_attr(priv))
				bad_volume_attr = true;
			if (tp->entry_name && !strcmp(name, tp->entry_name)) {
				found = true;
				found_attr = attributes;
			}
		}

		data_len = priv->read_data_len;
		free(priv->read_data);
		priv->read_data = NULL;
		priv->read_data_len = 0;

		if (entries != test_rd_count || pos != data_len) {
			pr_err("directory test failed: %s: Count %u, but %u entries in %zu of %zu bytes",
			       tp->dir_name, test_rd_count, entries, pos,
			       data_len);
			ret = -EINVAL;
			goto close_fail;
		}

		/* A.2.3.1: "." and ".." are not reported in a listing */
		if (dot_entry) {
			pr_err("directory test failed: \".\" or \"..\" listed in %s",
			       tp->dir_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (bad_name) {
			pr_err("directory test failed: a name A.2.2.1 excludes listed in %s",
			       tp->dir_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (bad_volume_attr) {
			pr_err("directory test failed: an entry in %s with volume attributes other than 0x%02x",
			       tp->dir_name, isobusfs_cli_test_volume_attr(priv));
			ret = -EINVAL;
			goto close_fail;
		}

		if (tp->count && entries != tp->count) {
			pr_err("directory test failed: %u entries in %s, expected %u",
			       entries, tp->dir_name, tp->count);
			ret = -EINVAL;
			goto close_fail;
		}

		if (!tp->entry_name && entries) {
			pr_err("directory test failed: %u entries in %s, expected none",
			       entries, tp->dir_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (tp->entry_name && !found) {
			pr_err("directory test failed: no entry %s in %s",
			       tp->entry_name, tp->dir_name);
			ret = -EINVAL;
			goto close_fail;
		}

		if (found && (found_attr & tp->attr_mask) != tp->attr_value) {
			pr_err("directory test failed: %s in %s: attributes 0x%02x, expected 0x%02x under mask 0x%02x",
			       tp->entry_name, tp->dir_name, found_attr,
			       tp->attr_value, tp->attr_mask);
			ret = -EINVAL;
			goto close_fail;
		}

		if (tp->keep_open) {
			test_rd_kept = priv->handle;
			priv->state = ISOBUSFS_CLI_STATE_CF_DONE;
			break;
		}

		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
		if (ret)
			goto test_fail;

		break;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		/* an empty listing ends at once */
		if (!tp->entry_name &&
		    priv->error_code == ISOBUSFS_ERR_END_OF_FILE) {
			test_start_time = current_time;
			ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
			if (ret)
				goto test_fail;

			break;
		}

		pr_err("directory test failed: %s: read failed, error code %d",
		       tp->dir_name, priv->error_code);
		ret = -EINVAL;
		goto close_fail;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("directory test failed: %s, state %d, error code %d",
		       tp->dir_name, priv->state, priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		if (!tp->keep_open && test_rd_kept != ISOBUSFS_FILE_HANDLE_ERROR) {
			uint8_t handle = test_rd_kept;

			test_rd_kept = ISOBUSFS_FILE_HANDLE_ERROR;
			test_start_time = current_time;
			ret = isobusfs_cli_fa_cf_req(priv, handle);
			if (ret)
				goto test_fail;

			break;
		}

		current_dir_entry_test++;

		if (current_dir_entry_test >= num_patterns)
			*complete = true;
		else
			priv->state = ISOBUSFS_CLI_STATE_SELFTEST;

		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__, priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

close_fail:
	/* do not leave the directory open on the server */
	isobusfs_cli_fa_cf_req(priv, priv->handle);
test_fail:
	if (test_rd_kept != ISOBUSFS_FILE_HANDLE_ERROR) {
		isobusfs_cli_fa_cf_req(priv, test_rd_kept);
		test_rd_kept = ISOBUSFS_FILE_HANDLE_ERROR;
	}
	*complete = true;
	return ret;
}

/*
 * ISO/DIS 11783-13:2021 5.3.2: the server answers a request with the TAN of
 * the previous one with the previous response, without executing it again.
 * Read 16 bytes, read again with the same TAN, which must give the same bytes,
 * read with a new TAN, which must give the next 16 bytes, then send another
 * Read File Request with that TAN, which must get error 46 (B.9). Repeat the
 * read with the new TAN once more: it must still give the next 16 bytes, as
 * the server keeps the request and its response across error 46, so that a
 * repeat after a timeout (5.3.3) still works.
 */
enum isobusfs_cli_test_tan_step {
	TEST_TAN_READ,
	TEST_TAN_REPEAT,
	TEST_TAN_NEXT,
	TEST_TAN_CHANGED,
	TEST_TAN_AGAIN,
};

#define TEST_TAN_PATH	"\\\\vol1\\dir1\\dir2\\file1m"
#define TEST_TAN_COUNT	16

static int isobusfs_cli_test_tan(struct isobusfs_priv *priv, bool *complete)
{
	static enum isobusfs_cli_test_tan_step step;
	struct timespec current_time;
	uint32_t offset;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		step = TEST_TAN_READ;
		ret = isobusfs_cli_fa_of_req(priv, TEST_TAN_PATH,
					     strlen(TEST_TAN_PATH), 0);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		ret = isobusfs_cli_fa_rf_req(priv, priv->handle, TEST_TAN_COUNT);
		if (ret)
			goto close_fail;
		test_start_time = current_time;
		break;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		if (step == TEST_TAN_CHANGED) {
			pr_err("another request with the same TAN was executed");
			ret = -EINVAL;
			goto close_fail;
		}

		/* only the request with a new TAN moves the file pointer */
		offset = step == TEST_TAN_READ || step == TEST_TAN_REPEAT ?
			 0 : TEST_TAN_COUNT;
		if (priv->read_data_len != TEST_TAN_COUNT ||
		    isobusfs_cli_calculate_sum(priv->read_data,
					       priv->read_data_len, offset) !=
		    isobusfs_cli_calculate_sum(NULL, TEST_TAN_COUNT, offset)) {
			pr_err("wrong data in step %d of the repeated TAN test",
			       step);
			ret = -EINVAL;
			goto close_fail;
		}

		free(priv->read_data);
		priv->read_data = NULL;

		if (step == TEST_TAN_AGAIN) {
			ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
			if (ret)
				goto test_fail;
			test_start_time = current_time;
			break;
		}

		/* step now names the request sent next */
		step++;
		if (step == TEST_TAN_REPEAT)
			ret = isobusfs_cli_fa_rf_req_repeat(priv, priv->handle,
							    TEST_TAN_COUNT);
		else if (step == TEST_TAN_NEXT)
			ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
						     TEST_TAN_COUNT);
		else
			/* the same TAN with another count */
			ret = isobusfs_cli_fa_rf_req_repeat(priv, priv->handle,
							    TEST_TAN_COUNT / 2);
		if (ret)
			goto close_fail;
		test_start_time = current_time;
		break;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		if (step != TEST_TAN_CHANGED ||
		    priv->error_code != ISOBUSFS_ERR_TAN_ERR) {
			pr_err("step %d of the repeated TAN test failed, error code %d",
			       step, priv->error_code);
			ret = -EINVAL;
			goto close_fail;
		}

		step = TEST_TAN_AGAIN;
		ret = isobusfs_cli_fa_rf_req_repeat(priv, priv->handle,
						    TEST_TAN_COUNT);
		if (ret)
			goto close_fail;
		test_start_time = current_time;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto close_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("failed to open or close %s", TEST_TAN_PATH);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		*complete = true;
		break;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

close_fail:
	/* do not leave the file open on the server */
	isobusfs_cli_fa_cf_req(priv, priv->handle);
test_fail:
	*complete = true;
	return ret;
}

/*
 * Two more clients on their own sockets, at the two addresses after the
 * client's own: A, then B, so that the server puts B into a slot after A's.
 * Both open files, then A stays silent until the server drops it, while B
 * keeps itself known. Then A comes back. What the steps show:
 *
 * - B's first open has the TAN of A's last open, and B repeats its first read
 *   with the same TAN, which must return the same word again: the server keeps
 *   the last request and response of each client apart.
 * - B's open of A's file must get another handle than A's.
 * - B's open for writing of the file that A has open for writing must be
 *   "Access denied" (C.3.3.3).
 * - B's exclusive open of a file that only A has open must be "Access denied",
 *   too, and so must a plain open by B of the third file, which A has open
 *   exclusively (C.3.3.3).
 * - B's read, seek and close with A's handle must be "Access denied", as B did
 *   not open it (C.3.4.3, C.3.5.3, C.3.7.2), and A can still read with it.
 * - B's read after A left must return the next word of its file: a server that
 *   moves the clients in its table when one is removed leaves B's handles with
 *   B's old slot, and B gets an error for its own handle.
 * - B's read of A's file after A left must work: the server must close only
 *   A's handle of that file.
 * - B's open of the third file after A left must work, and must get A's handle
 *   number, which shows that the server closed A's handles.
 * - Once B closed its files, \\vol1 must be "Present", which shows that the
 *   server also closed A's own file and dropped A's use of the volume.
 * - A, back in its old slot, must have the current directory it had at the
 *   start, not the one it changed to.
 *
 * The test sends from the two addresses without an address claim. So it
 * runs on vcan or vxcan, and on another CAN interface only with --force,
 * for a bus where the two addresses are free. It needs a static client
 * address (-a); with a NAME it is skipped.
 *
 * Another server can fail this test and still follow the standard: the
 * handle numbers and "In use" for a volume that is only marked as used are
 * choices of isobusfs-srv. The test also expects each Volume Status Response
 * at the client that asked, as isobusfs-srv sends it. ISO/DIS 11783-13:2021,
 * C.1.7 wants it at the global address when the request changed the status.
 */
#define TEST_CR_A_PATH		"\\\\vol1\\dir1\\dir2\\file0"
/* A's own file, on \\vol1 too */
#define TEST_CR_A_OWN_PATH	"\\\\vol1\\vol2\\file0"
#define TEST_CR_PATH		"\\\\vol1\\dir1\\dir2\\file1k"
/* opened for writing by A, and refused to B */
#define TEST_CR_WRITE_PATH	"\\\\vol2\\rw_file"
/* the third file: open exclusively by A, and opened by B once A left */
#define TEST_CR_THIRD_PATH	"\\\\vol1\\dir1\\dir2\\file1m"
#define TEST_CR_DIR		"\\\\vol1\\dir1"
#define TEST_CR_VOLUME		"\\\\vol1"
#define TEST_CR_READ_SIZE	4
/*
 * The server drops a client ISOBUSFS_CLIENT_TIMEOUT after its last
 * message; it checks this on its periodic tasks, so give it 3 s more.
 * The test takes this long.
 */
#define TEST_CR_SILENCE_MS	(ISOBUSFS_CLIENT_TIMEOUT + 3000)
/* B keeps itself known meanwhile, well inside the timeout */
#define TEST_CR_CCM_MS		1000
#define TEST_CR_RESP_MS		5000

enum isobusfs_cli_test_cr_step {
	TEST_CR_A_GET_CD,
	TEST_CR_A_CCD,
	TEST_CR_A_VOLUME,
	TEST_CR_A_OPEN,
	TEST_CR_A_OPEN_OWN,
	TEST_CR_A_OPEN_WRITE,
	TEST_CR_A_OPEN_EXCLUSIVE,
	TEST_CR_B_OPEN,
	TEST_CR_B_OPEN_A_PATH,
	TEST_CR_B_OPEN_WRITE,
	TEST_CR_B_OPEN_EXCLUSIVE,
	TEST_CR_B_OPEN_A_EXCLUSIVE,
	TEST_CR_B_READ,
	TEST_CR_B_READ_AGAIN,
	TEST_CR_B_READ_HANDLE_A,
	TEST_CR_B_SEEK_HANDLE_A,
	TEST_CR_B_CLOSE_HANDLE_A,
	TEST_CR_A_READ,
	TEST_CR_SILENCE,
	TEST_CR_B_READ_AFTER,
	TEST_CR_B_READ_A_PATH,
	TEST_CR_B_CLOSE_A_PATH,
	TEST_CR_B_OPEN_THIRD,
	TEST_CR_B_CLOSE_THIRD,
	TEST_CR_B_CLOSE,
	TEST_CR_B_VOLUME,
	TEST_CR_A_GET_CD_AGAIN,
};

static const char * const test_cr_step_names[] = {
	[TEST_CR_A_GET_CD] = "current directory of A",
	[TEST_CR_A_CCD] = "change of the current directory of A",
	[TEST_CR_A_VOLUME] = "volume status request of A",
	[TEST_CR_A_OPEN] = "open by A",
	[TEST_CR_A_OPEN_OWN] = "open of its own file by A",
	[TEST_CR_A_OPEN_WRITE] = "open for writing by A",
	[TEST_CR_A_OPEN_EXCLUSIVE] = "exclusive open of the third file by A",
	[TEST_CR_B_OPEN] = "open by B",
	[TEST_CR_B_OPEN_A_PATH] = "open of A's file by B",
	[TEST_CR_B_OPEN_WRITE] = "second open for writing by B",
	[TEST_CR_B_OPEN_EXCLUSIVE] = "exclusive open of A's own file by B",
	[TEST_CR_B_OPEN_A_EXCLUSIVE] = "open by B of the file A has open exclusively",
	[TEST_CR_B_READ] = "read by B",
	[TEST_CR_B_READ_AGAIN] = "repeated read by B",
	[TEST_CR_B_READ_HANDLE_A] = "read by B with A's handle",
	[TEST_CR_B_SEEK_HANDLE_A] = "seek by B with A's handle",
	[TEST_CR_B_CLOSE_HANDLE_A] = "close by B with A's handle",
	[TEST_CR_A_READ] = "read by A after B tried to close its handle",
	[TEST_CR_SILENCE] = "silence of A",
	[TEST_CR_B_READ_AFTER] = "read by B after A left",
	[TEST_CR_B_READ_A_PATH] = "read of A's file by B after A left",
	[TEST_CR_B_CLOSE_A_PATH] = "close of A's file by B",
	[TEST_CR_B_OPEN_THIRD] = "open of the third file by B",
	[TEST_CR_B_CLOSE_THIRD] = "close of the third file by B",
	[TEST_CR_B_CLOSE] = "close by B",
	[TEST_CR_B_VOLUME] = "volume status request of B",
	[TEST_CR_A_GET_CD_AGAIN] = "current directory of A after it came back",
};

static int isobusfs_cli_test_cr_sock(struct isobusfs_priv *priv,
				     uint8_t addr)
{
	struct sockaddr_can sa = priv->sockname;
	int sock, ret;

	ret = libj1939_open_socket();
	if (ret < 0)
		return ret;
	sock = ret;

	sa.can_addr.j1939.name = J1939_NO_NAME;
	sa.can_addr.j1939.addr = addr;
	sa.can_addr.j1939.pgn = ISOBUSFS_PGN_FS_TO_CL;
	ret = libj1939_bind_socket(sock, &sa);
	if (ret < 0)
		goto err;

	ret = isobusfs_cmn_connect_socket(sock, &priv->peername);
	if (ret < 0)
		goto err;

	if (fcntl(sock, F_SETFL, O_NONBLOCK) < 0) {
		ret = -errno;
		goto err;
	}

	return sock;

err:
	close(sock);
	return ret;
}

static int isobusfs_cli_test_cr_ccm(int sock)
{
	struct isobusfs_cm_ccm ccm;

	memset(&ccm, 0xff, sizeof(ccm));
	ccm.fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_CONNECTION_MANAGMENT,
					    ISOBUSFS_CM_F_CC_MAINTENANCE);
	ccm.version = 2;

	return send(sock, &ccm, sizeof(ccm), 0) < 0 ? -errno : 0;
}

static int isobusfs_cli_test_cr_get_cd(int sock, uint8_t tan)
{
	struct isobusfs_dh_get_cd_req req;

	memset(&req, 0xff, sizeof(req));
	req.fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_DIRECTORY_HANDLING,
					    ISOBUSFS_DH_F_GET_CURRENT_DIR_REQ);
	req.tan = tan;

	return send(sock, &req, sizeof(req), 0) < 0 ? -errno : 0;
}

static int isobusfs_cli_test_cr_ccd(int sock, uint8_t tan)
{
	uint8_t buf[sizeof(struct isobusfs_dh_ccd_req) +
		    sizeof(TEST_CR_DIR) - 1];
	struct isobusfs_dh_ccd_req *req = (void *)buf;

	req->fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_DIRECTORY_HANDLING,
					    ISOBUSFS_DH_F_CHANGE_CURRENT_DIR_REQ);
	req->tan = tan;
	req->name_len = htole16(sizeof(TEST_CR_DIR) - 1);
	memcpy(req->name, TEST_CR_DIR, sizeof(TEST_CR_DIR) - 1);

	return send(sock, buf, sizeof(buf), 0) < 0 ? -errno : 0;
}

static int isobusfs_cli_test_cr_volume(int sock, uint8_t mode)
{
	struct isobusfs_cm_vol_stat_req req;
	size_t len = sizeof(TEST_CR_VOLUME) - 1;

	req.fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_CONNECTION_MANAGMENT,
					    ISOBUSFS_CM_VOLUME_STATUS_REQ);
	req.volume_mode = mode;
	req.name_len = htole16(len);
	memcpy(req.name, TEST_CR_VOLUME, len);

	return send(sock, &req, sizeof(req) - sizeof(req.name) + len, 0) < 0 ?
		-errno : 0;
}

static int isobusfs_cli_test_cr_open(int sock, uint8_t tan, const char *path,
				     uint8_t flags)
{
	size_t len = strlen(path);
	/* the longest of the paths */
	uint8_t buf[sizeof(struct isobusfs_fa_openf_req) +
		    sizeof(TEST_CR_THIRD_PATH) - 1];
	struct isobusfs_fa_openf_req *req = (void *)buf;

	req->fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_FILE_ACCESS,
					    ISOBUSFS_FA_F_OPEN_FILE_REQ);
	req->tan = tan;
	req->flags = flags;
	req->name_len = htole16(len);
	memcpy(req->name, path, len);

	return send(sock, buf, sizeof(*req) + len, 0) < 0 ? -errno : 0;
}

static int isobusfs_cli_test_cr_read(int sock, uint8_t tan, uint8_t handle)
{
	struct isobusfs_fa_readf_req req;

	memset(&req, 0xff, sizeof(req));
	req.fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_FILE_ACCESS,
					    ISOBUSFS_FA_F_READ_FILE_REQ);
	req.tan = tan;
	req.handle = handle;
	req.count = htole16(TEST_CR_READ_SIZE);

	return send(sock, &req, sizeof(req), 0) < 0 ? -errno : 0;
}

static int isobusfs_cli_test_cr_seek(int sock, uint8_t tan, uint8_t handle)
{
	struct isobusfs_fa_seekf_req req;

	req.fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_FILE_ACCESS,
					    ISOBUSFS_FA_F_SEEK_FILE_REQ);
	req.tan = tan;
	req.handle = handle;
	req.position_mode = ISOBUSFS_FA_SEEK_SET;
	/* not where the file pointer is, so that the next read shows a move */
	req.offset = htole32(4);

	return send(sock, &req, sizeof(req), 0) < 0 ? -errno : 0;
}

static int isobusfs_cli_test_cr_close(int sock, uint8_t tan, uint8_t handle)
{
	struct isobusfs_close_file_request req;

	memset(&req, 0xff, sizeof(req));
	req.fs_function =
		isobusfs_cg_function_to_buf(ISOBUSFS_CG_FILE_ACCESS,
					    ISOBUSFS_FA_F_CLOSE_FILE_REQ);
	req.tan = tan;
	req.handle = handle;

	return send(sock, &req, sizeof(req), 0) < 0 ? -errno : 0;
}

/*
 * The response with @fs_function and, if @has_tan, @tan: its length, 0 if
 * it did not come yet, or a negative error. A late response to an earlier
 * request has another TAN and does not count. A Volume Status Response has
 * no TAN, and 4 bytes at least.
 */
static ssize_t isobusfs_cli_test_cr_recv(int sock, uint8_t fs_function,
					 bool has_tan, uint8_t tan,
					 uint8_t *buf, size_t size)
{
	ssize_t len;

	for (;;) {
		len = recv(sock, buf, size, 0);
		if (len < 0)
			return errno == EAGAIN ? 0 : -errno;
		if (len >= (has_tan ? 3 : 4) && buf[0] == fs_function &&
		    (!has_tan || buf[1] == tan))
			return len;
	}
}

/*
 * Is the client on a virtual CAN interface, vcan or vxcan? These drivers
 * report their name to ETHTOOL_GDRVINFO from Linux 5.17 on; on an older
 * kernel the test is skipped unless forced.
 */
static bool isobusfs_cli_test_cr_virtual(struct isobusfs_priv *priv)
{
	struct ethtool_drvinfo info = { .cmd = ETHTOOL_GDRVINFO };
	struct ifreq ifr = { 0 };

	if (!if_indextoname(priv->sockname.can_ifindex, ifr.ifr_name))
		return false;
	ifr.ifr_data = (void *)&info;
	if (ioctl(priv->sock_main, SIOCETHTOOL, &ifr) < 0)
		return false;

	return !strcmp(info.driver, "vcan") || !strcmp(info.driver, "vxcan");
}

static int isobusfs_cli_test_cr(struct isobusfs_priv *priv, bool *complete)
{
	static enum isobusfs_cli_test_cr_step step;
	static struct timespec since, last_ccm;
	static uint8_t cd[64];
	static size_t cd_len;
	static int sock_a = -1, sock_b = -1;
	static uint8_t handle_a, handle_b, handle_b_on_a, handle_third, tan;
	/* all handles of A, closed if the test fails */
	static uint8_t a_handles[4];
	static unsigned int a_handle_count;
	static bool started, b_open, b_on_a_open, third_open;
	uint8_t buf[64];
	struct isobusfs_read_file_response *rf = (void *)buf;
	struct isobusfs_dh_get_cd_res *gcd = (void *)buf;
	struct timespec now;
	uint8_t cg, function, error_code, expected_error, volume_status;
	bool is_volume;
	int sock;
	uint8_t addr;
	ssize_t len;
	int ret = 0;

	clock_gettime(CLOCK_MONOTONIC, &now);

	if (!started) {
		addr = priv->sockname.can_addr.j1939.addr;
		if (addr == J1939_NO_ADDR) {
			pr_int("client removal test skipped: it needs a static client address (-a)\n");
			test_skipped = true;
			goto done;
		}

		if (!priv->selftest_force &&
		    !isobusfs_cli_test_cr_virtual(priv)) {
			pr_int("client removal test skipped: it sends without an address claim; to run it on this interface, run the selftest with --force\n");
			test_skipped = true;
			goto done;
		}

		if (addr > J1939_MAX_UNICAST_ADDR - 2 ||
		    priv->peername.can_addr.j1939.addr == addr + 1 ||
		    priv->peername.can_addr.j1939.addr == addr + 2) {
			pr_err("client removal test failed: the two addresses after 0x%02x are not free unicast addresses",
			       addr);
			ret = -EINVAL;
			goto done;
		}

		ret = isobusfs_cli_test_cr_sock(priv, addr + 1);
		if (ret < 0)
			goto sock_failed;
		sock_a = ret;

		ret = isobusfs_cli_test_cr_sock(priv, addr + 2);
		if (ret < 0)
			goto sock_failed;
		sock_b = ret;

		a_handle_count = 0;
		b_open = false;
		b_on_a_open = false;
		third_open = false;
		started = true;

		/* B comes in only after the server answered A */
		ret = isobusfs_cli_test_cr_ccm(sock_a);
		if (!ret)
			ret = isobusfs_cli_test_cr_get_cd(sock_a, ++tan);
		if (ret)
			goto send_failed;

		step = TEST_CR_A_GET_CD;
		since = now;
		return 0;
	}

	if (step == TEST_CR_SILENCE) {
		if (timespec_diff_ms(&now, &last_ccm) >= TEST_CR_CCM_MS) {
			ret = isobusfs_cli_test_cr_ccm(sock_b);
			if (ret)
				goto send_failed;
			last_ccm = now;
		}

		if (timespec_diff_ms(&now, &since) < TEST_CR_SILENCE_MS)
			return 0;

		/* the server dropped A and closed its handles */
		a_handle_count = 0;
		ret = isobusfs_cli_test_cr_read(sock_b, ++tan, handle_b);
		if (ret)
			goto send_failed;

		step = TEST_CR_B_READ_AFTER;
		since = now;
		return 0;
	}

	if (timespec_diff_ms(&now, &since) >= TEST_CR_RESP_MS) {
		pr_err("client removal test failed: no response to the %s",
		       test_cr_step_names[step]);
		ret = -ETIMEDOUT;
		goto fail;
	}

	is_volume = step == TEST_CR_A_VOLUME || step == TEST_CR_B_VOLUME;

	switch (step) {
	case TEST_CR_A_GET_CD:
	case TEST_CR_A_GET_CD_AGAIN:
		cg = ISOBUSFS_CG_DIRECTORY_HANDLING;
		function = ISOBUSFS_DH_F_GET_CURRENT_DIR_RES;
		break;
	case TEST_CR_A_VOLUME:
	case TEST_CR_B_VOLUME:
		cg = ISOBUSFS_CG_CONNECTION_MANAGMENT;
		function = ISOBUSFS_CM_VOLUME_STATUS_RES;
		break;
	case TEST_CR_A_CCD:
		cg = ISOBUSFS_CG_DIRECTORY_HANDLING;
		function = ISOBUSFS_DH_F_CHANGE_CURRENT_DIR_RES;
		break;
	case TEST_CR_A_OPEN:
	case TEST_CR_A_OPEN_OWN:
	case TEST_CR_A_OPEN_WRITE:
	case TEST_CR_A_OPEN_EXCLUSIVE:
	case TEST_CR_B_OPEN:
	case TEST_CR_B_OPEN_A_PATH:
	case TEST_CR_B_OPEN_WRITE:
	case TEST_CR_B_OPEN_EXCLUSIVE:
	case TEST_CR_B_OPEN_A_EXCLUSIVE:
	case TEST_CR_B_OPEN_THIRD:
		cg = ISOBUSFS_CG_FILE_ACCESS;
		function = ISOBUSFS_FA_F_OPEN_FILE_RES;
		break;
	case TEST_CR_B_READ:
	case TEST_CR_B_READ_AGAIN:
	case TEST_CR_B_READ_HANDLE_A:
	case TEST_CR_A_READ:
	case TEST_CR_B_READ_AFTER:
	case TEST_CR_B_READ_A_PATH:
		cg = ISOBUSFS_CG_FILE_ACCESS;
		function = ISOBUSFS_FA_F_READ_FILE_RES;
		break;
	case TEST_CR_B_SEEK_HANDLE_A:
		cg = ISOBUSFS_CG_FILE_ACCESS;
		function = ISOBUSFS_FA_F_SEEK_FILE_RES;
		break;
	default:
		cg = ISOBUSFS_CG_FILE_ACCESS;
		function = ISOBUSFS_FA_F_CLOSE_FILE_RES;
		break;
	}

	switch (step) {
	case TEST_CR_A_GET_CD:
	case TEST_CR_A_CCD:
	case TEST_CR_A_VOLUME:
	case TEST_CR_A_OPEN:
	case TEST_CR_A_OPEN_OWN:
	case TEST_CR_A_OPEN_WRITE:
	case TEST_CR_A_OPEN_EXCLUSIVE:
	case TEST_CR_A_READ:
	case TEST_CR_A_GET_CD_AGAIN:
		sock = sock_a;
		break;
	default:
		sock = sock_b;
		break;
	}

	len = isobusfs_cli_test_cr_recv(sock,
					isobusfs_cg_function_to_buf(cg, function),
					!is_volume, tan, buf, sizeof(buf));
	if (len < 0) {
		pr_err("client removal test failed: receive in the %s: %zd (%s)",
		       test_cr_step_names[step], len, strerror(-len));
		ret = len;
		goto fail;
	}
	if (!len)
		return 0;

	/*
	 * A Volume Status Response has the volume status in byte 2 and the
	 * error code in byte 4, each of the others the error code in byte 3;
	 * the receive above checked the length.
	 */
	volume_status = buf[1];
	error_code = is_volume ? buf[3] : buf[2];
	expected_error = step == TEST_CR_B_OPEN_WRITE ||
			 step == TEST_CR_B_OPEN_EXCLUSIVE ||
			 step == TEST_CR_B_OPEN_A_EXCLUSIVE ||
			 step == TEST_CR_B_READ_HANDLE_A ||
			 step == TEST_CR_B_SEEK_HANDLE_A ||
			 step == TEST_CR_B_CLOSE_HANDLE_A ?
			 ISOBUSFS_ERR_ACCESS_DENIED : ISOBUSFS_ERR_SUCCESS;
	if (error_code != expected_error) {
		pr_err("client removal test failed: %s: error code %d, expected %d",
		       test_cr_step_names[step], error_code, expected_error);
		if ((step == TEST_CR_B_OPEN_WRITE ||
		     step == TEST_CR_B_OPEN_EXCLUSIVE ||
		     step == TEST_CR_B_OPEN_A_EXCLUSIVE) && !error_code)
			isobusfs_cli_test_cr_close(sock_b, ++tan,
				((struct isobusfs_fa_openf_res *)buf)->handle);
		ret = -EINVAL;
		goto fail;
	}

	switch (step) {
	case TEST_CR_A_GET_CD:
	case TEST_CR_A_GET_CD_AGAIN:
		if (len < (ssize_t)sizeof(*gcd) ||
		    len < (ssize_t)(sizeof(*gcd) + le16toh(gcd->name_len))) {
			pr_err("client removal test failed: %s: short response",
			       test_cr_step_names[step]);
			ret = -EINVAL;
			goto fail;
		}
		break;
	case TEST_CR_A_OPEN:
	case TEST_CR_A_OPEN_OWN:
	case TEST_CR_A_OPEN_WRITE:
	case TEST_CR_A_OPEN_EXCLUSIVE:
	case TEST_CR_B_OPEN:
	case TEST_CR_B_OPEN_A_PATH:
	case TEST_CR_B_OPEN_THIRD:
		if (len < (ssize_t)sizeof(struct isobusfs_fa_openf_res)) {
			pr_err("client removal test failed: %s: short response",
			       test_cr_step_names[step]);
			ret = -EINVAL;
			goto fail;
		}
		break;
	case TEST_CR_B_READ:
	case TEST_CR_B_READ_AGAIN:
	case TEST_CR_A_READ:
	case TEST_CR_B_READ_AFTER:
	case TEST_CR_B_READ_A_PATH:
		if (len < (ssize_t)sizeof(*rf) ||
		    le16toh(rf->count) != TEST_CR_READ_SIZE ||
		    len < (ssize_t)(sizeof(*rf) + TEST_CR_READ_SIZE)) {
			pr_err("client removal test failed: %s: %d bytes, expected %d",
			       test_cr_step_names[step],
			       len < (ssize_t)sizeof(*rf) ? 0 : le16toh(rf->count),
			       TEST_CR_READ_SIZE);
			ret = -EINVAL;
			goto fail;
		}
		break;
	default:
		break;
	}

	switch (step) {
	case TEST_CR_A_GET_CD:
		cd_len = le16toh(gcd->name_len);
		memcpy(cd, gcd->name, cd_len);
		ret = isobusfs_cli_test_cr_ccd(sock_a, ++tan);
		step = TEST_CR_A_CCD;
		break;
	case TEST_CR_A_CCD:
		ret = isobusfs_cli_test_cr_volume(sock_a,
					ISOBUSFS_VOL_MODE_USED_BY_CLIENT);
		step = TEST_CR_A_VOLUME;
		break;
	case TEST_CR_A_VOLUME:
		/*
		 * This server reports a volume that a client marked as used
		 * as "In use", also with nothing open on it.
		 */
		if (volume_status != ISOBUSFS_VOL_STATUS_IN_USE) {
			pr_err("client removal test failed: %s is %u after A marked it as used, expected %u (In use)",
			       TEST_CR_VOLUME, volume_status,
			       ISOBUSFS_VOL_STATUS_IN_USE);
			ret = -EINVAL;
			goto fail;
		}
		ret = isobusfs_cli_test_cr_open(sock_a, ++tan, TEST_CR_A_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO);
		step = TEST_CR_A_OPEN;
		break;
	case TEST_CR_A_OPEN:
		handle_a = ((struct isobusfs_fa_openf_res *)buf)->handle;
		a_handles[a_handle_count++] = handle_a;
		ret = isobusfs_cli_test_cr_open(sock_a, ++tan,
						TEST_CR_A_OWN_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO);
		step = TEST_CR_A_OPEN_OWN;
		break;
	case TEST_CR_A_OPEN_OWN:
		a_handles[a_handle_count++] =
			((struct isobusfs_fa_openf_res *)buf)->handle;
		ret = isobusfs_cli_test_cr_open(sock_a, ++tan,
						TEST_CR_WRITE_PATH,
						ISOBUSFS_FA_OPEN_FILE_WR);
		step = TEST_CR_A_OPEN_WRITE;
		break;
	case TEST_CR_A_OPEN_WRITE:
		a_handles[a_handle_count++] =
			((struct isobusfs_fa_openf_res *)buf)->handle;
		ret = isobusfs_cli_test_cr_open(sock_a, ++tan,
						TEST_CR_THIRD_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO |
						ISOBUSFS_FA_OPEN_EXCLUSIVE);
		step = TEST_CR_A_OPEN_EXCLUSIVE;
		break;
	case TEST_CR_A_OPEN_EXCLUSIVE:
		a_handles[a_handle_count++] =
			((struct isobusfs_fa_openf_res *)buf)->handle;
		ret = isobusfs_cli_test_cr_ccm(sock_b);
		/* the TAN of A's last open, for another request */
		if (!ret)
			ret = isobusfs_cli_test_cr_open(sock_b, tan,
							TEST_CR_PATH,
							ISOBUSFS_FA_OPEN_FILE_RO);
		step = TEST_CR_B_OPEN;
		break;
	case TEST_CR_B_OPEN:
		handle_b = ((struct isobusfs_fa_openf_res *)buf)->handle;
		b_open = true;
		ret = isobusfs_cli_test_cr_open(sock_b, ++tan, TEST_CR_A_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO);
		step = TEST_CR_B_OPEN_A_PATH;
		break;
	case TEST_CR_B_OPEN_A_PATH:
		handle_b_on_a = ((struct isobusfs_fa_openf_res *)buf)->handle;
		b_on_a_open = true;
		if (handle_b_on_a == handle_a) {
			pr_err("client removal test failed: B got handle %u of A for %s, expected its own",
			       handle_b_on_a, TEST_CR_A_PATH);
			ret = -EINVAL;
			goto fail;
		}
		ret = isobusfs_cli_test_cr_open(sock_b, ++tan,
						TEST_CR_WRITE_PATH,
						ISOBUSFS_FA_OPEN_FILE_WR);
		step = TEST_CR_B_OPEN_WRITE;
		break;
	case TEST_CR_B_OPEN_WRITE:
		ret = isobusfs_cli_test_cr_open(sock_b, ++tan,
						TEST_CR_A_OWN_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO |
						ISOBUSFS_FA_OPEN_EXCLUSIVE);
		step = TEST_CR_B_OPEN_EXCLUSIVE;
		break;
	case TEST_CR_B_OPEN_EXCLUSIVE:
		ret = isobusfs_cli_test_cr_open(sock_b, ++tan,
						TEST_CR_THIRD_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO);
		step = TEST_CR_B_OPEN_A_EXCLUSIVE;
		break;
	case TEST_CR_B_OPEN_A_EXCLUSIVE:
		ret = isobusfs_cli_test_cr_read(sock_b, ++tan, handle_b);
		step = TEST_CR_B_READ;
		break;
	case TEST_CR_B_READ:
	case TEST_CR_B_READ_AGAIN:
		/* the file holds word n at offset 4 * n */
		if (isobusfs_cli_calculate_sum(rf->data, TEST_CR_READ_SIZE, 0) !=
		    isobusfs_cli_calculate_sum(NULL, TEST_CR_READ_SIZE, 0)) {
			pr_err("client removal test failed: the %s did not return the first word of %s",
			       test_cr_step_names[step], TEST_CR_PATH);
			ret = -EINVAL;
			goto fail;
		}
		if (step == TEST_CR_B_READ) {
			/* the same request with the same TAN */
			ret = isobusfs_cli_test_cr_read(sock_b, tan, handle_b);
			step = TEST_CR_B_READ_AGAIN;
			break;
		}
		ret = isobusfs_cli_test_cr_read(sock_b, ++tan, handle_a);
		step = TEST_CR_B_READ_HANDLE_A;
		break;
	case TEST_CR_B_READ_HANDLE_A:
		ret = isobusfs_cli_test_cr_seek(sock_b, ++tan, handle_a);
		step = TEST_CR_B_SEEK_HANDLE_A;
		break;
	case TEST_CR_B_SEEK_HANDLE_A:
		ret = isobusfs_cli_test_cr_close(sock_b, ++tan, handle_a);
		step = TEST_CR_B_CLOSE_HANDLE_A;
		break;
	case TEST_CR_B_CLOSE_HANDLE_A:
		ret = isobusfs_cli_test_cr_read(sock_a, ++tan, handle_a);
		step = TEST_CR_A_READ;
		break;
	case TEST_CR_A_READ:
		last_ccm = now;
		step = TEST_CR_SILENCE;
		break;
	case TEST_CR_B_READ_AFTER:
		if (isobusfs_cli_calculate_sum(rf->data, TEST_CR_READ_SIZE,
					       TEST_CR_READ_SIZE) !=
		    isobusfs_cli_calculate_sum(NULL, TEST_CR_READ_SIZE,
					       TEST_CR_READ_SIZE)) {
			pr_err("client removal test failed: the read of B after A left did not return the second word of %s",
			       TEST_CR_PATH);
			ret = -EINVAL;
			goto fail;
		}
		ret = isobusfs_cli_test_cr_read(sock_b, ++tan, handle_b_on_a);
		step = TEST_CR_B_READ_A_PATH;
		break;
	case TEST_CR_B_READ_A_PATH:
		/* the file holds "hello" */
		if (memcmp(rf->data, "hell", TEST_CR_READ_SIZE)) {
			pr_err("client removal test failed: the read of A's file by B after A left did not return the start of %s",
			       TEST_CR_A_PATH);
			ret = -EINVAL;
			goto fail;
		}
		ret = isobusfs_cli_test_cr_close(sock_b, ++tan, handle_b_on_a);
		step = TEST_CR_B_CLOSE_A_PATH;
		break;
	case TEST_CR_B_CLOSE_A_PATH:
		b_on_a_open = false;
		ret = isobusfs_cli_test_cr_open(sock_b, ++tan,
						TEST_CR_THIRD_PATH,
						ISOBUSFS_FA_OPEN_FILE_RO);
		step = TEST_CR_B_OPEN_THIRD;
		break;
	case TEST_CR_B_OPEN_THIRD:
		handle_third = ((struct isobusfs_fa_openf_res *)buf)->handle;
		third_open = true;
		/* the server takes the first free handle */
		if (handle_third != handle_a) {
			pr_err("client removal test failed: B got handle %u, expected handle %u of A, which the server should have closed",
			       handle_third, handle_a);
			ret = -EINVAL;
			goto fail;
		}
		ret = isobusfs_cli_test_cr_close(sock_b, ++tan, handle_third);
		step = TEST_CR_B_CLOSE_THIRD;
		break;
	case TEST_CR_B_CLOSE_THIRD:
		third_open = false;
		ret = isobusfs_cli_test_cr_close(sock_b, ++tan, handle_b);
		step = TEST_CR_B_CLOSE;
		break;
	case TEST_CR_B_CLOSE:
		b_open = false;
		ret = isobusfs_cli_test_cr_volume(sock_b,
						  ISOBUSFS_VOL_MODE_NOT_USED);
		step = TEST_CR_B_VOLUME;
		break;
	case TEST_CR_B_VOLUME:
		if (volume_status != ISOBUSFS_VOL_STATUS_PRESENT) {
			pr_err("client removal test failed: %s is %u after A left and B closed its files, expected %u (Present)",
			       TEST_CR_VOLUME, volume_status,
			       ISOBUSFS_VOL_STATUS_PRESENT);
			ret = -EINVAL;
			goto fail;
		}
		/* A comes back, into the slot it had */
		ret = isobusfs_cli_test_cr_ccm(sock_a);
		if (!ret)
			ret = isobusfs_cli_test_cr_get_cd(sock_a, ++tan);
		step = TEST_CR_A_GET_CD_AGAIN;
		break;
	case TEST_CR_A_GET_CD_AGAIN:
		if (le16toh(gcd->name_len) != cd_len ||
		    memcmp(gcd->name, cd, cd_len)) {
			pr_err("client removal test failed: A came back in \"%.*s\", expected \"%.*s\"",
			       le16toh(gcd->name_len), gcd->name,
			       (int)cd_len, cd);
			ret = -EINVAL;
			goto fail;
		}
		goto done;
	case TEST_CR_SILENCE:
		break;
	}

	if (ret)
		goto send_failed;

	since = now;
	return 0;

sock_failed:
	pr_err("client removal test failed: socket: %d (%s)", ret,
	       strerror(-ret));
	goto done;
send_failed:
	pr_err("client removal test failed: send: %d (%s)", ret,
	       strerror(-ret));
fail:
	/*
	 * Give the handles back without waiting for the responses; the
	 * result is already the failure. A's use of \\vol1 goes when the
	 * server drops A, ISOBUSFS_CLIENT_TIMEOUT after A's last message:
	 * this server ends a client's use of a volume on no request, so a
	 * run started before that finds \\vol1 "In use".
	 */
	while (a_handle_count)
		isobusfs_cli_test_cr_close(sock_a, ++tan, a_handles[--a_handle_count]);
	if (third_open)
		isobusfs_cli_test_cr_close(sock_b, ++tan, handle_third);
	if (b_on_a_open)
		isobusfs_cli_test_cr_close(sock_b, ++tan, handle_b_on_a);
	if (b_open)
		isobusfs_cli_test_cr_close(sock_b, ++tan, handle_b);
done:
	if (sock_a >= 0)
		close(sock_a);
	if (sock_b >= 0)
		close(sock_b);
	sock_a = -1;
	sock_b = -1;
	started = false;
	*complete = true;
	return ret;
}

enum isobusfs_cli_test_ch_step {
	TEST_CH_CLOSE,
	TEST_CH_READ,
	TEST_CH_SEEK,
	TEST_CH_CLOSE_AGAIN,
};

#define TEST_CH_PATH	"\\\\vol1\\dir1\\dir2\\file1k"

/*
 * A handle the server no longer knows, because it was closed, is
 * answered with "Invalid Handle" (ISO/DIS 11783-13:2021 B.9, C.3.4.3,
 * C.3.5.3, C.3.7.2).
 */
static int isobusfs_cli_test_ch_check(struct isobusfs_priv *priv,
				      const char *request)
{
	if (priv->error_code == ISOBUSFS_ERR_INVALID_HANDLE)
		return 0;

	pr_err("closed handle test failed: %s: error code %d, expected %d",
	       request, priv->error_code, ISOBUSFS_ERR_INVALID_HANDLE);
	return -EINVAL;
}

static int isobusfs_cli_test_ch(struct isobusfs_priv *priv, bool *complete)
{
	static enum isobusfs_cli_test_ch_step step;
	static uint8_t handle;
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		test_start_time = current_time;
		step = TEST_CH_CLOSE;
		ret = isobusfs_cli_fa_of_req(priv, TEST_CH_PATH,
					     strlen(TEST_CH_PATH), 0);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_SF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		handle = priv->handle;
		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, handle);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		if (step != TEST_CH_CLOSE) {
			pr_err("closed handle test failed: Close File on a closed handle succeeded");
			ret = -EINVAL;
			goto test_fail;
		}

		step = TEST_CH_READ;
		test_start_time = current_time;
		ret = isobusfs_cli_fa_rf_req(priv, handle, 4);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		if (step != TEST_CH_READ) {
			ret = -EINVAL;
			goto test_fail;
		}

		ret = isobusfs_cli_test_ch_check(priv, "Read File");
		if (ret)
			goto test_fail;

		step = TEST_CH_SEEK;
		test_start_time = current_time;
		ret = isobusfs_cli_fa_sf_req(priv, handle, ISOBUSFS_FA_SEEK_SET,
					     0);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_SF_FAIL:
		if (step != TEST_CH_SEEK) {
			ret = -EINVAL;
			goto test_fail;
		}

		ret = isobusfs_cli_test_ch_check(priv, "Seek File");
		if (ret)
			goto test_fail;

		step = TEST_CH_CLOSE_AGAIN;
		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, handle);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		if (step == TEST_CH_CLOSE) {
			pr_err("closed handle test failed: cannot close %s",
			       TEST_CH_PATH);
			ret = -EINVAL;
			goto test_fail;
		}

		ret = isobusfs_cli_test_ch_check(priv, "Close File");
		*complete = true;
		return ret;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		pr_err("closed handle test failed: cannot open %s",
		       TEST_CH_PATH);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		free(priv->read_data);
		priv->read_data = NULL;
		/* fall through */
	case ISOBUSFS_CLI_STATE_SF_DONE:
		pr_err("closed handle test failed: request on a closed handle succeeded");
		ret = -EINVAL;
		goto test_fail;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	*complete = true;
	return ret;
}

/* the files of vol2 in isobusfs_create_test_dirs.sh */
#define TEST_WVOL_FILE_SIZE	1024
/* one byte more than a file of vol2, so a read shows its full length */
#define TEST_WVOL_READ_SIZE	(TEST_WVOL_FILE_SIZE + 1)

#define TEST_HL_PATH	"\\\\vol1\\dir1\\dir2\\"
#define TEST_HL_FILE	"\\\\vol2\\hl_file"
/* B.10: a handle is one byte and 255 is no handle */
#define TEST_HL_MAX	255

enum isobusfs_cli_test_hl_step {
	TEST_HL_FILL,
	TEST_HL_WRITE,
	TEST_HL_READ,
};

/*
 * Every Open Directory gets its own handle, so opening one directory
 * until the server refuses fills its handle table. The refusal is "Too
 * many files open" (ISO/DIS 11783-13:2021 B.9), not before the number of
 * open files the server announced (B.6), as no other handle is open
 * then, and at the latest when all TEST_HL_MAX handles are in use. An
 * open for writing only is refused then too, and must not have emptied
 * the file (C.3.3.1). Then all handles are closed again, and the file is
 * read. On a failure the handles stay open: this is the last test.
 */
static int isobusfs_cli_test_hl(struct isobusfs_priv *priv, bool *complete)
{
	static enum isobusfs_cli_test_hl_step step;
	static uint8_t handles[TEST_HL_MAX];
	static unsigned int opened, closed;
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		step = TEST_HL_FILL;
		opened = 0;
		closed = 0;
		/* fall through */
	case ISOBUSFS_CLI_STATE_OF_DONE:
		if (priv->state == ISOBUSFS_CLI_STATE_OF_DONE &&
		    step == TEST_HL_WRITE) {
			pr_err("handle limit test failed: %s opened for writing beyond the limit",
			       TEST_HL_FILE);
			ret = -EINVAL;
			goto test_fail;
		}

		if (priv->state == ISOBUSFS_CLI_STATE_OF_DONE &&
		    step == TEST_HL_READ) {
			test_start_time = current_time;
			ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
						     TEST_WVOL_READ_SIZE);
			if (ret)
				goto test_fail;
			break;
		}

		if (priv->state == ISOBUSFS_CLI_STATE_OF_DONE) {
			if (opened == TEST_HL_MAX) {
				pr_err("handle limit test failed: more than %u handles",
				       TEST_HL_MAX);
				ret = -EINVAL;
				goto test_fail;
			}
			handles[opened++] = priv->handle;
		}

		test_start_time = current_time;
		ret = isobusfs_cli_fa_of_req(priv, TEST_HL_PATH,
					     strlen(TEST_HL_PATH),
					     ISOBUSFS_FA_OPEN_DIR);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		if (step == TEST_HL_READ) {
			pr_err("handle limit test failed: cannot open %s, error code %d",
			       TEST_HL_FILE, priv->error_code);
			ret = -EINVAL;
			goto test_fail;
		}

		if (priv->error_code != ISOBUSFS_ERR_TOO_MANY_FILES_OPEN) {
			pr_err("handle limit test failed: open %u%s: error code %d, expected %d",
			       opened + 1,
			       step == TEST_HL_WRITE ? " for writing" : "",
			       priv->error_code,
			       ISOBUSFS_ERR_TOO_MANY_FILES_OPEN);
			ret = -EINVAL;
			goto test_fail;
		}

		if (step == TEST_HL_FILL) {
			if (opened < priv->fs_max_open_files) {
				pr_err("handle limit test failed: refused after %u handles, %u announced",
				       opened, priv->fs_max_open_files);
				ret = -EINVAL;
				goto test_fail;
			}

			pr_info("handle limit test: %u handles", opened);
			step = TEST_HL_WRITE;
			test_start_time = current_time;
			ret = isobusfs_cli_fa_of_req(priv, TEST_HL_FILE,
						     strlen(TEST_HL_FILE),
						     ISOBUSFS_FA_OPEN_FILE_WO);
			if (ret)
				goto test_fail;
			break;
		}

		/* fall through: close all handles */
	case ISOBUSFS_CLI_STATE_CF_DONE:
		if (step == TEST_HL_READ) {
			*complete = true;
			break;
		}

		if (priv->state == ISOBUSFS_CLI_STATE_CF_DONE)
			closed++;

		if (closed == opened) {
			step = TEST_HL_READ;
			test_start_time = current_time;
			ret = isobusfs_cli_fa_of_req(priv, TEST_HL_FILE,
						     strlen(TEST_HL_FILE),
						     ISOBUSFS_FA_OPEN_FILE_RO);
			if (ret)
				goto test_fail;
			break;
		}

		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, handles[closed]);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		free(priv->read_data);
		priv->read_data = NULL;
		if (priv->read_data_len != TEST_WVOL_FILE_SIZE) {
			pr_err("handle limit test failed: %s has %zu bytes, expected %u",
			       TEST_HL_FILE, priv->read_data_len,
			       TEST_WVOL_FILE_SIZE);
			ret = -EINVAL;
			goto test_fail;
		}

		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
		if (ret)
			goto test_fail;
		break;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		pr_err("handle limit test failed: cannot read %s, error code %d",
		       TEST_HL_FILE, priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			goto test_fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("handle limit test failed: cannot close handle %u, error code %d",
		       step == TEST_HL_READ ? priv->handle : handles[closed],
		       priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	return 0;

test_fail:
	*complete = true;
	return ret;
}

struct isobusfs_cli_test_ow_case {
	const char *path;
	uint8_t flags;
	/* length of the file when it is read again */
	uint32_t length;
};

/*
 * On the writeable volume vol2, writing only, with random access, empties
 * an existing file, and the other write accesses keep its content
 * (ISO/DIS 11783-13:2021 C.3.3.1, examples 5 to 8). Each file is opened
 * with the flags, closed, and read again. wo_file is empty after the first
 * run: build the volumes again before the next one.
 */
static const struct isobusfs_cli_test_ow_case test_ow_cases[] = {
	{ "\\\\vol2\\rw_file", ISOBUSFS_FA_OPEN_FILE_WR, TEST_WVOL_FILE_SIZE },
	{ "\\\\vol2\\rw_file", ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_APPEND,
	  TEST_WVOL_FILE_SIZE },
	{ "\\\\vol2\\wa_file", ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND,
	  TEST_WVOL_FILE_SIZE },
	/* the create flag is allowed here, and keeps an existing file */
	{ "\\\\vol2\\rw_file",
	  ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_CREATE_FILE_DIR,
	  TEST_WVOL_FILE_SIZE },
	/* not emptied by an earlier run, or the next row cannot fail */
	{ "\\\\vol2\\wo_file", ISOBUSFS_FA_OPEN_FILE_RO, TEST_WVOL_FILE_SIZE },
	{ "\\\\vol2\\wo_file", ISOBUSFS_FA_OPEN_FILE_WO, 0 },
};

static int isobusfs_cli_test_ow(struct isobusfs_priv *priv, bool *complete)
{
	static unsigned int idx;
	static bool reading;
	const struct isobusfs_cli_test_ow_case *tc;
	uint8_t flags;
	struct timespec current_time;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		idx = 0;
		reading = false;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			if (priv->state == ISOBUSFS_CLI_STATE_WAIT_RF_RESP)
				goto close_fail;
			goto test_fail;
		}
		return 0;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		test_start_time = current_time;
		if (reading) {
			ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
						     TEST_WVOL_READ_SIZE);
			if (ret)
				goto close_fail;
			return 0;
		}

		ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
		if (ret)
			goto test_fail;
		return 0;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		tc = &test_ow_cases[idx];
		free(priv->read_data);
		priv->read_data = NULL;
		if (priv->read_data_len != tc->length) {
			pr_err("open for writing test failed: %s, flags 0x%02x: %zu bytes, expected %u%s",
			       tc->path, tc->flags, priv->read_data_len,
			       tc->length,
			       tc->flags == ISOBUSFS_FA_OPEN_FILE_RO ?
			       "; build the volumes again" : "");
			ret = -EINVAL;
			goto close_fail;
		}

		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
		if (ret)
			goto test_fail;
		return 0;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		if (reading)
			idx++;
		reading = !reading;
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		pr_err("open for writing test failed: cannot open %s, flags 0x%02x, error code %d%s",
		       test_ow_cases[idx].path,
		       reading ? ISOBUSFS_FA_OPEN_FILE_RO : test_ow_cases[idx].flags,
		       priv->error_code,
		       priv->error_code == ISOBUSFS_ERR_FILE_ORPATH_NOT_FOUND ?
		       "; the server needs vol2 of isobusfs_create_test_dirs.sh" : "");
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
		pr_err("open for writing test failed: cannot read %s, error code %d",
		       test_ow_cases[idx].path, priv->error_code);
		ret = -EINVAL;
		goto close_fail;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("open for writing test failed: cannot close %s, error code %d",
		       test_ow_cases[idx].path, priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	/* SELFTEST or CF_DONE: open the next file, or read it again */
	if (idx == ARRAY_SIZE(test_ow_cases)) {
		*complete = true;
		return 0;
	}

	tc = &test_ow_cases[idx];
	flags = reading ? ISOBUSFS_FA_OPEN_FILE_RO : tc->flags;
	test_start_time = current_time;
	ret = isobusfs_cli_fa_of_req(priv, tc->path, strlen(tc->path), flags);
	if (ret)
		goto test_fail;

	return 0;

close_fail:
	/* do not leave the file open on the server */
	isobusfs_cli_fa_cf_req(priv, priv->handle);
test_fail:
	*complete = true;
	return ret;
}

struct isobusfs_cli_test_ap_case {
	const char *path;
	uint8_t flags;
	/* bytes the first Read File after the open returns, and its error code */
	uint32_t length;
	uint8_t error_code;
	/* file pointer after that read */
	uint32_t position;
};

#define TEST_AP_READ_SIZE	4

/*
 * Append puts the file pointer at the end of the file, random access at
 * its start (ISO/DIS 11783-13:2021 B.14, C.3.3.1 examples 3, 4, 7 and 8).
 * So the first read after an open for appending is at the end of the file:
 * no data and "File pointer at end of file" (C.3.5.1). A file opened for
 * writing only cannot be read: "Access denied" (C.3.5.3). The vol2 rows need
 * the writeable volume, as the test before.
 */
static const struct isobusfs_cli_test_ap_case test_ap_cases[] = {
	{ "\\\\vol1\\dir1\\dir2\\file1k", ISOBUSFS_FA_OPEN_FILE_RO,
	  TEST_AP_READ_SIZE, ISOBUSFS_ERR_SUCCESS,
	  .position = TEST_AP_READ_SIZE },
	{ "\\\\vol1\\dir1\\dir2\\file1k",
	  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_APPEND, 0,
	  ISOBUSFS_ERR_END_OF_FILE,
	  .position = 1024 },
	{ "\\\\vol2\\rw_file", ISOBUSFS_FA_OPEN_FILE_WR, TEST_AP_READ_SIZE,
	  ISOBUSFS_ERR_SUCCESS,
	  .position = TEST_AP_READ_SIZE },
	{ "\\\\vol2\\rw_file", ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_APPEND,
	  0, ISOBUSFS_ERR_END_OF_FILE,
	  .position = 1024 },
	{ "\\\\vol2\\wa_file", ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND,
	  0, ISOBUSFS_ERR_ACCESS_DENIED,
	  .position = 1024 },
};

static int isobusfs_cli_test_ap(struct isobusfs_priv *priv, bool *complete)
{
	static unsigned int idx;
	const struct isobusfs_cli_test_ap_case *tc;
	struct timespec current_time;
	size_t len;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		idx = 0;
		break;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_SF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			ret = -ETIMEDOUT;
			if (priv->state == ISOBUSFS_CLI_STATE_WAIT_RF_RESP ||
			    priv->state == ISOBUSFS_CLI_STATE_WAIT_SF_RESP)
				goto close_fail;
			goto test_fail;
		}
		return 0;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		test_start_time = current_time;
		ret = isobusfs_cli_fa_rf_req(priv, priv->handle,
					     TEST_AP_READ_SIZE);
		if (ret)
			goto close_fail;
		return 0;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
	case ISOBUSFS_CLI_STATE_RF_DONE:
		tc = &test_ap_cases[idx];
		/* a failed read leaves read_data_len as it was */
		len = priv->state == ISOBUSFS_CLI_STATE_RF_DONE ?
			priv->read_data_len : 0;
		free(priv->read_data);
		priv->read_data = NULL;
		if (len != tc->length ||
		    priv->error_code != tc->error_code) {
			pr_err("append pointer test failed: %s, flags 0x%02x: %zu bytes, error code %d, expected %u bytes, error code %d",
			       tc->path, tc->flags, len, priv->error_code,
			       tc->length, tc->error_code);
			ret = -EINVAL;
			goto close_fail;
		}

		/* a seek by 0 reports the file pointer */
		test_start_time = current_time;
		ret = isobusfs_cli_fa_sf_req(priv, priv->handle,
					     ISOBUSFS_FA_SEEK_CUR, 0);
		if (ret)
			goto close_fail;
		return 0;
	case ISOBUSFS_CLI_STATE_SF_DONE:
		tc = &test_ap_cases[idx];
		if (priv->read_offset != tc->position) {
			pr_err("append pointer test failed: %s, flags 0x%02x: file pointer %u, expected %u",
			       tc->path, tc->flags, priv->read_offset,
			       tc->position);
			ret = -EINVAL;
			goto close_fail;
		}

		test_start_time = current_time;
		ret = isobusfs_cli_fa_cf_req(priv, priv->handle);
		if (ret)
			goto test_fail;
		return 0;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		idx++;
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		pr_err("append pointer test failed: cannot open %s, flags 0x%02x, error code %d",
		       test_ap_cases[idx].path, test_ap_cases[idx].flags,
		       priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	case ISOBUSFS_CLI_STATE_SF_FAIL:
		pr_err("append pointer test failed: cannot seek in %s, error code %d",
		       test_ap_cases[idx].path, priv->error_code);
		ret = -EINVAL;
		goto close_fail;
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		pr_err("append pointer test failed: cannot close %s, error code %d",
		       test_ap_cases[idx].path, priv->error_code);
		ret = -EINVAL;
		goto test_fail;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		ret = -EINVAL;
		goto test_fail;
	}

	/* SELFTEST or CF_DONE: open the next file */
	if (idx == ARRAY_SIZE(test_ap_cases)) {
		*complete = true;
		return 0;
	}

	tc = &test_ap_cases[idx];
	test_start_time = current_time;
	ret = isobusfs_cli_fa_of_req(priv, tc->path, strlen(tc->path),
				     tc->flags);
	if (ret)
		goto test_fail;

	return 0;

close_fail:
	/* do not leave the file open on the server */
	isobusfs_cli_fa_cf_req(priv, priv->handle);
test_fail:
	*complete = true;
	return ret;
}

enum isobusfs_cli_test_sh_op {
	TEST_SH_OPEN,
	TEST_SH_READ,
	TEST_SH_SEEK,
	TEST_SH_REWIND,
	TEST_SH_CLOSE,
};

struct isobusfs_cli_test_sh_step {
	enum isobusfs_cli_test_sh_op op;
	/* the slot (index into handles[]) of the step, below TEST_SH_SLOTS */
	unsigned int slot;
	/* TEST_SH_OPEN: the file and flags */
	const char *path;
	uint8_t flags;
	/* the error the response must have, or 0; a close has none */
	uint8_t error_code;
	/* TEST_SH_READ: bytes expected back, and the slot whose data they equal */
	uint32_t length;
	int same_as;
};

#define TEST_SH_PATH	"\\\\vol2\\sh_file"
/* the same file, a hard link of isobusfs_create_test_dirs.sh */
#define TEST_SH_LINK	"\\\\vol2\\sh_link"
/* another file on the same volume, which no test empties */
#define TEST_SH_OTHER	"\\\\vol2\\rw_file"
#define TEST_SH_DIR	"\\\\vol2\\"
#define TEST_SH_SLOTS	3
#define TEST_SH_READ_SIZE	4
/* TEST_SH_READ: no data to compare */
#define TEST_SH_NO_CMP	(-1)

#define TEST_SH_OPEN_STEP(_slot, _path, _flags, _error_code) \
	{ .op = TEST_SH_OPEN, .slot = _slot, .path = _path, .flags = _flags, \
	  .error_code = _error_code }
#define TEST_SH_READ_STEP(_slot, _length, _same_as) \
	{ .op = TEST_SH_READ, .slot = _slot, .length = _length, \
	  .same_as = _same_as }
#define TEST_SH_READ_DENIED_STEP(_slot) \
	{ .op = TEST_SH_READ, .slot = _slot, \
	  .error_code = ISOBUSFS_ERR_ACCESS_DENIED, .same_as = TEST_SH_NO_CMP }
/* a seek by 0 from the current position, which must be refused */
#define TEST_SH_SEEK_FAIL_STEP(_slot, _error_code) \
	{ .op = TEST_SH_SEEK, .slot = _slot, .error_code = _error_code }
/* a seek to the start, which must succeed */
#define TEST_SH_REWIND_STEP(_slot) \
	{ .op = TEST_SH_REWIND, .slot = _slot }
#define TEST_SH_CLOSE_STEP(_slot) \
	{ .op = TEST_SH_CLOSE, .slot = _slot }

/*
 * One file opened more than once: each Open File gets its own handle and
 * its own file pointer, and a second write access is "Access denied" while
 * the first is open (ISO/DIS 11783-13:2021 C.3.3.1, C.3.3.3), also by
 * another name, and leaves the file as it was. A write-only open is a
 * write access too, and it empties the file under the reader that still
 * has it open (C.3.3.1 example 5). An exclusive open (B.14 bit 4) of an
 * open file is "Access denied", and so is any open of a file that is open
 * exclusively (C.3.3.3); for a directory the flag is ignored (B.14). The
 * failure messages count the steps from 1.
 */
static const struct isobusfs_cli_test_sh_step test_sh_steps[] = {
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO, 0),
	/* both pointers are at the start of the file */
	TEST_SH_READ_STEP(1, TEST_SH_READ_SIZE, TEST_SH_NO_CMP),
	TEST_SH_READ_STEP(0, TEST_SH_READ_SIZE, 1),
	/* a write access to another file is no second write access */
	TEST_SH_OPEN_STEP(2, TEST_SH_OTHER, ISOBUSFS_FA_OPEN_FILE_WR, 0),
	TEST_SH_CLOSE_STEP(2),
	TEST_SH_OPEN_STEP(2, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_OPEN_STEP(2, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_OPEN_STEP(2, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_OPEN_STEP(2, TEST_SH_LINK, ISOBUSFS_FA_OPEN_FILE_WO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	/* the refused write-only opens did not empty the file */
	TEST_SH_READ_STEP(1, TEST_SH_READ_SIZE, TEST_SH_NO_CMP),
	TEST_SH_CLOSE_STEP(0),
	TEST_SH_OPEN_STEP(2, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WO, 0),
	/* it has its own access mode: the reader can read, it cannot */
	TEST_SH_READ_DENIED_STEP(2),
	/* the write-only open is a write access as well */
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_OPEN_STEP(0, TEST_SH_LINK, ISOBUSFS_FA_OPEN_FILE_WO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(2),
	/*
	 * The reader is past the end of the emptied file: a seek and a read
	 * both answer "File pointer at end of file". It can go back.
	 */
	TEST_SH_SEEK_FAIL_STEP(1, ISOBUSFS_ERR_END_OF_FILE),
	TEST_SH_READ_STEP(1, 0, TEST_SH_NO_CMP),
	TEST_SH_REWIND_STEP(1),
	/*
	 * An open for appending is a write access as well. The writer has a
	 * handle above that of a reader, then it is the only one left.
	 */
	TEST_SH_OPEN_STEP(2, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO, 0),
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND, 0),
	TEST_SH_CLOSE_STEP(1),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(2),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(0),
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_APPEND, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	/* reading with the append flag is no write access */
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_APPEND, 0),
	TEST_SH_CLOSE_STEP(1),
	TEST_SH_CLOSE_STEP(0),
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_OPEN_STEP(1, TEST_SH_LINK, ISOBUSFS_FA_OPEN_FILE_RO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	/* an exclusive open of another file does not conflict */
	TEST_SH_OPEN_STEP(1, TEST_SH_OTHER,
			  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_CLOSE_STEP(1),
	TEST_SH_CLOSE_STEP(0),
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_EXCLUSIVE,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	/* the refused exclusive open left the file open for sharing */
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO, 0),
	TEST_SH_CLOSE_STEP(1),
	/* an exclusive open for writing conflicts with a reader, too */
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_EXCLUSIVE,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_OPEN_STEP(1, TEST_SH_LINK,
			  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_APPEND |
			  ISOBUSFS_FA_OPEN_EXCLUSIVE,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(0),
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_WR | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(0),
	/* an exclusive open for reading conflicts with a writer, too */
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_WR, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_EXCLUSIVE,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(0),
	/* a write-only open can be exclusive, too */
	TEST_SH_OPEN_STEP(0, TEST_SH_PATH,
			  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_PATH, ISOBUSFS_FA_OPEN_FILE_RO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_CLOSE_STEP(0),
	/* a write-only open that is refused does not empty the file */
	TEST_SH_OPEN_STEP(0, TEST_SH_OTHER,
			  ISOBUSFS_FA_OPEN_FILE_RO | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_OTHER, ISOBUSFS_FA_OPEN_FILE_WO,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_READ_STEP(0, TEST_SH_READ_SIZE, TEST_SH_NO_CMP),
	TEST_SH_CLOSE_STEP(0),
	TEST_SH_OPEN_STEP(0, TEST_SH_OTHER, ISOBUSFS_FA_OPEN_FILE_RO, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_OTHER,
			  ISOBUSFS_FA_OPEN_FILE_WO | ISOBUSFS_FA_OPEN_EXCLUSIVE,
			  ISOBUSFS_ERR_ACCESS_DENIED),
	TEST_SH_READ_STEP(0, TEST_SH_READ_SIZE, TEST_SH_NO_CMP),
	TEST_SH_CLOSE_STEP(0),
	/* two exclusive opens of a directory: the flag is ignored */
	TEST_SH_OPEN_STEP(0, TEST_SH_DIR,
			  ISOBUSFS_FA_OPEN_DIR | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_OPEN_STEP(1, TEST_SH_DIR,
			  ISOBUSFS_FA_OPEN_DIR | ISOBUSFS_FA_OPEN_EXCLUSIVE, 0),
	TEST_SH_CLOSE_STEP(1),
	TEST_SH_CLOSE_STEP(0),
};

static int isobusfs_cli_test_sh_send(struct isobusfs_priv *priv,
				     unsigned int idx, const uint8_t *handles)
{
	const struct isobusfs_cli_test_sh_step *st = &test_sh_steps[idx];

	switch (st->op) {
	case TEST_SH_OPEN:
		return isobusfs_cli_fa_of_req(priv, st->path, strlen(st->path),
					      st->flags);
	case TEST_SH_READ:
		return isobusfs_cli_fa_rf_req(priv, handles[st->slot],
					      TEST_SH_READ_SIZE);
	case TEST_SH_SEEK:
		return isobusfs_cli_fa_sf_req(priv, handles[st->slot],
					      ISOBUSFS_FA_SEEK_CUR, 0);
	case TEST_SH_REWIND:
		return isobusfs_cli_fa_sf_req(priv, handles[st->slot],
					      ISOBUSFS_FA_SEEK_SET, 0);
	case TEST_SH_CLOSE:
		return isobusfs_cli_fa_cf_req(priv, handles[st->slot]);
	}

	return -EINVAL;
}

static int isobusfs_cli_test_sh(struct isobusfs_priv *priv, bool *complete)
{
	static uint8_t data[TEST_SH_SLOTS][TEST_SH_READ_SIZE];
	static uint8_t handles[TEST_SH_SLOTS];
	static bool is_open[TEST_SH_SLOTS];
	static unsigned int idx, cleanup;
	static int result;
	const struct isobusfs_cli_test_sh_step *st;
	struct timespec current_time;
	unsigned int i;
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &current_time);
	st = idx < ARRAY_SIZE(test_sh_steps) ? &test_sh_steps[idx] : NULL;

	switch (priv->state) {
	case ISOBUSFS_CLI_STATE_SELFTEST:
		memset(is_open, 0, sizeof(is_open));
		idx = 0;
		cleanup = 0;
		result = 0;
		goto send;
	case ISOBUSFS_CLI_STATE_WAIT_OF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_CF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_RF_RESP:
	case ISOBUSFS_CLI_STATE_WAIT_SF_RESP:
		if (current_time.tv_sec - test_start_time.tv_sec >= 5) {
			result = -ETIMEDOUT;
			goto fail;
		}
		return 0;
	case ISOBUSFS_CLI_STATE_OF_DONE:
		if (result)
			goto fail;

		if (st->op != TEST_SH_OPEN) {
			pr_err("shared file test failed: step %u: unexpected Open File Response",
			       idx + 1);
			result = -EINVAL;
			goto fail;
		}

		if (st->error_code) {
			pr_err("shared file test failed: step %u: open of %s with flags 0x%02x succeeded, expected error code %d",
			       idx + 1, st->path, st->flags, st->error_code);
			result = -EINVAL;
			/*
			 * The server should have refused: keep the handle,
			 * so that the cleanup closes it.
			 */
			handles[st->slot] = priv->handle;
			is_open[st->slot] = true;
			goto fail;
		}

		for (i = 0; i < TEST_SH_SLOTS; i++) {
			if (is_open[i] && handles[i] == priv->handle) {
				pr_err("shared file test failed: step %u: handle %u is already open",
				       idx + 1, priv->handle);
				result = -EINVAL;
				goto fail;
			}
		}

		handles[st->slot] = priv->handle;
		is_open[st->slot] = true;
		break;
	case ISOBUSFS_CLI_STATE_OF_FAIL:
		if (result)
			goto fail;

		if (st->op != TEST_SH_OPEN || !st->error_code ||
		    priv->error_code != st->error_code) {
			pr_err("shared file test failed: step %u: open of %s with flags 0x%02x: error code %d, expected %d",
			       idx + 1, st->path, st->flags, priv->error_code,
			       st->error_code);
			result = -EINVAL;
			goto fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_RF_DONE:
		if (!result && priv->read_data_len == TEST_SH_READ_SIZE)
			memcpy(data[st->slot], priv->read_data,
			       TEST_SH_READ_SIZE);
		free(priv->read_data);
		priv->read_data = NULL;
		if (result)
			goto fail;

		if (st->error_code) {
			pr_err("shared file test failed: step %u: read succeeded, expected error code %d",
			       idx + 1, st->error_code);
			result = -EINVAL;
			goto fail;
		}

		if (priv->read_data_len != st->length ||
		    priv->error_code != (st->length ? ISOBUSFS_ERR_SUCCESS :
						      ISOBUSFS_ERR_END_OF_FILE)) {
			pr_err("shared file test failed: step %u: read %zu bytes, error code %d, expected %u bytes",
			       idx + 1, priv->read_data_len, priv->error_code,
			       st->length);
			result = -EINVAL;
			goto fail;
		}

		if (st->same_as != TEST_SH_NO_CMP &&
		    memcmp(data[st->slot], data[st->same_as],
			   TEST_SH_READ_SIZE)) {
			pr_err("shared file test failed: step %u: handles %u and %u read different data at the start of the file",
			       idx + 1, handles[st->slot], handles[st->same_as]);
			result = -EINVAL;
			goto fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_CF_DONE:
		if (result)
			goto fail;

		is_open[st->slot] = false;
		break;
	case ISOBUSFS_CLI_STATE_SF_DONE:
		if (result)
			goto fail;

		if (st->op != TEST_SH_REWIND || priv->read_offset) {
			pr_err("shared file test failed: step %u: seek succeeded, position %u, expected %s",
			       idx + 1, priv->read_offset,
			       st->op == TEST_SH_REWIND ? "position 0" :
							  "an error");
			result = -EINVAL;
			goto fail;
		}
		break;
	case ISOBUSFS_CLI_STATE_RF_FAIL:
	case ISOBUSFS_CLI_STATE_SF_FAIL:
		if (!result && st->error_code &&
		    priv->error_code == st->error_code)
			break;
		/* fall through */
	case ISOBUSFS_CLI_STATE_CF_FAIL:
		if (!result) {
			pr_err("shared file test failed: step %u: error code %d",
			       idx + 1, priv->error_code);
			result = -EINVAL;
		}
		goto fail;
	default:
		pr_err("%s:%i: unknown state: %d", __func__, __LINE__,
		       priv->state);
		result = -EINVAL;
		goto fail;
	}

	idx++;
	if (idx == ARRAY_SIZE(test_sh_steps)) {
		*complete = true;
		return 0;
	}

send:
	test_start_time = current_time;
	ret = isobusfs_cli_test_sh_send(priv, idx, handles);
	if (ret) {
		result = ret;
		goto fail;
	}

	return 0;

fail:
	/* close the handles that are still open, one per response */
	for (; cleanup < TEST_SH_SLOTS; cleanup++) {
		if (!is_open[cleanup])
			continue;

		is_open[cleanup] = false;
		test_start_time = current_time;
		if (!isobusfs_cli_fa_cf_req(priv, handles[cleanup])) {
			cleanup++;
			return 0;
		}
	}

	*complete = true;
	return result;
}

struct isobusfs_cli_test_case test_cases[] = {
	{ isobusfs_cli_test_connect, "Server connection" },
	{ isobusfs_cli_test_property_req, "Server property request" },
	{ isobusfs_cli_test_volume_status_req, "Volume status request" },
	{ isobusfs_cli_test_current_dir_req, "Get current dir request" },
	{ isobusfs_cli_test_ccd_req, "Change current dir request" },
	{ isobusfs_cli_test_of_req, "Open File request" },
	{ isobusfs_cli_test_sf_req, "Seek File request" },
	{ isobusfs_cli_test_rf_req, "Read File request" },
	{ isobusfs_cli_test_rd_req, "Read directory request" },
	{ isobusfs_cli_test_two_vol, "One file through two volumes" },
	{ isobusfs_cli_test_tan, "Repeated TAN" },
	{ isobusfs_cli_test_cr, "Client removal" },
	{ isobusfs_cli_test_ch, "Closed handle" },
	{ isobusfs_cli_test_ow, "Open for writing" },
	{ isobusfs_cli_test_ap, "Append pointer" },
	{ isobusfs_cli_test_sh, "Shared file" },
	{ isobusfs_cli_test_hl, "Handle limit" },
};

void isobusfs_cli_start_self_tests(struct isobusfs_priv *priv, bool force)
{
	if (priv->run_selftest) {
		pr_int("selftest is already running\n");
		return;
	}

	current_test = 0;
	test_running = false;
	current_vs_pattern_test = 0;
	current_dir_pattern_test = 0;
	current_of_pattern_test = 0;
	test_empty_name_dropped = false;
	test_of_handle = ISOBUSFS_FILE_HANDLE_ERROR;
	current_sf_pattern_test = 0;
	current_rf_pattern_test = 0;
	current_dir_entry_test = 0;
	test_rd_kept = ISOBUSFS_FILE_HANDLE_ERROR;
	priv->selftest_force = force;
	priv->selftest_failures = 0;
	priv->run_selftest = true;
}

void isobusfs_cli_run_self_tests(struct isobusfs_priv *priv)
{
	if (priv->run_selftest) {
		size_t num_tests = ARRAY_SIZE(test_cases);

		if (current_test < num_tests) {
			bool test_complete = false;
			int ret;

			if (!test_running) {
				pr_int("Executing test %zu: %s\n", current_test + 1, test_cases[current_test].test_description);
				test_running = true;
				priv->state = ISOBUSFS_CLI_STATE_SELFTEST;
			}

			ret = test_cases[current_test].test_func(priv, &test_complete);

			if (test_complete) {
				test_running = false;
				pr_int("Test %zu: %s.\n", current_test + 1,
				       test_skipped ? "SKIPPED" :
				       ret ? "FAILED" : "PASSED");
				test_skipped = false;
				if (ret)
					priv->selftest_failures++;
				current_test++;
				/* if the test stopped the run, let the event loop wait */
				if (priv->run_selftest)
					priv->state = ISOBUSFS_CLI_STATE_SELFTEST;
				else
					priv->state = ISOBUSFS_CLI_STATE_IDLE;
			}
		} else {
			pr_int("All tests completed.\n");
			priv->run_selftest = false;
			current_test = 0;
			priv->state = ISOBUSFS_CLI_STATE_IDLE;
		}
	}
}
