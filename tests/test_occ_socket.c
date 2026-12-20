/*
 * Userspace occ mint tests (no smbd). Link vfs_davix_occ.c only.
 * Copyright (C) Thorben Jändling 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "vfs_davix.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void usage(void)
{
	fprintf(stderr,
		"usage: test_occ_socket socket PATH USER NAME\n"
		"       test_occ_socket exec PHP OCC USER NAME\n"
		"       test_occ_socket missing socket PATH USER NAME\n");
}

int main(int argc, char **argv)
{
	struct davix_occ_opts opts;
	char token[DAVIX_TOKEN_CACHE_SECRET_MAX];
	char token2[DAVIX_TOKEN_CACHE_SECRET_MAX];
	int rc;
	const char *mode;
	const char *userid;
	const char *name;
	int expect_missing = 0;

	memset(&opts, 0, sizeof(opts));
	opts.timeout_sec = 15;
	(void)shm_unlink("/vfs-davix-tokens");

	if (argc < 2) {
		usage();
		return 2;
	}
	mode = argv[1];
	if (strcmp(mode, "missing") == 0) {
		expect_missing = 1;
		if (argc < 6 || strcmp(argv[2], "socket") != 0) {
			usage();
			return 2;
		}
		opts.socket = argv[3];
		userid = argv[4];
		name = argv[5];
	} else if (strcmp(mode, "socket") == 0) {
		if (argc < 5) {
			usage();
			return 2;
		}
		opts.socket = argv[2];
		userid = argv[3];
		name = argv[4];
	} else if (strcmp(mode, "exec") == 0) {
		if (argc < 6) {
			usage();
			return 2;
		}
		opts.php = argv[2];
		opts.occ = argv[3];
		userid = argv[4];
		name = argv[5];
	} else {
		usage();
		return 2;
	}

	memset(token, 0, sizeof(token));
	rc = davix_occ_token_for_user(&opts, userid, name, token,
				      sizeof(token));
	if (expect_missing) {
		if (rc == -ENOENT) {
			return 0;
		}
		fprintf(stderr, "expected -ENOENT, got %d (%s)\n", rc,
			token[0] ? token : "");
		return 1;
	}
	if (rc != 0) {
		fprintf(stderr, "mint failed: %d\n", rc);
		return 1;
	}
	if (token[0] == '\0') {
		fprintf(stderr, "empty token\n");
		return 1;
	}

	memset(token2, 0, sizeof(token2));
	rc = davix_occ_token_for_user(&opts, userid, name, token2,
				      sizeof(token2));
	if (rc != 0) {
		fprintf(stderr, "second mint failed: %d\n", rc);
		return 1;
	}
	if (strcmp(token, token2) != 0) {
		fprintf(stderr, "shm miss: tokens differ\n");
		return 1;
	}
	printf("token-ok\n");
	return 0;
}
