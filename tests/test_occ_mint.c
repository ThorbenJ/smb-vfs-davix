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
		"usage: test_occ_mint local PHP OCC USER NAME\n"
		"       test_occ_mint k8s KUBECTL PHP OCC USER NAME\n"
		"       test_occ_mint missing local PHP OCC USER NAME\n"
		"       test_occ_mint missing k8s KUBECTL PHP OCC USER NAME\n");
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
	int a = 1;

	memset(&opts, 0, sizeof(opts));
	opts.timeout_sec = 15;
	(void)shm_unlink("/vfs-davix-tokens");

	if (argc < 2) {
		usage();
		return 2;
	}
	mode = argv[a++];
	if (strcmp(mode, "missing") == 0) {
		expect_missing = 1;
		if (a >= argc) {
			usage();
			return 2;
		}
		mode = argv[a++];
	}

	if (strcmp(mode, "local") == 0) {
		if (argc - a < 4) {
			usage();
			return 2;
		}
		opts.protocol = DAVIX_OCC_PROTO_LOCAL;
		opts.php = argv[a++];
		opts.occ = argv[a++];
		userid = argv[a++];
		name = argv[a++];
	} else if (strcmp(mode, "k8s") == 0) {
		if (argc - a < 5) {
			usage();
			return 2;
		}
		opts.protocol = DAVIX_OCC_PROTO_K8S;
		opts.kubectl = argv[a++];
		opts.php = argv[a++];
		opts.occ = argv[a++];
		opts.namespace = "nextcloud";
		opts.container = "nextcloud";
		opts.deployment = "nextcloud";
		userid = argv[a++];
		name = argv[a++];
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
