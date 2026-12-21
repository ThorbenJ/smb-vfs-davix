/*
 * vfs_davix — Samba VFS adapter over davix+ POSIX.
 * Copyright (C) Thorben Jändling 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef VFS_DAVIX_H
#define VFS_DAVIX_H

#include <stddef.h>
#include <stdbool.h>

/* davix_error_code() returns Davix::StatusCode, not HTTP status. */
#define DAVIX_STATUS_AUTHENTICATION_ERROR 0x00e
#define DAVIX_STATUS_LOGIN_PASSWORD_ERROR 0x00f
#define DAVIX_STATUS_PERMISSION_REFUSED   0x011

#define DAVIX_TOKEN_CACHE_USER_MAX 128
#define DAVIX_TOKEN_CACHE_SECRET_MAX 256
#define DAVIX_OCC_TOKEN_NAME_MAX 128

enum davix_occ_protocol {
	DAVIX_OCC_PROTO_LOCAL = 0,
	DAVIX_OCC_PROTO_K8S = 1
};

struct davix_occ_opts {
	const char *php;
	const char *occ;
	const char *occ_user; /* local: setuid when euid is 0; ignored for k8s */
	int timeout_sec;
	enum davix_occ_protocol protocol;
	const char *kubectl;     /* k8s; default kubectl */
	const char *namespace;   /* k8s; empty reads in-cluster SA namespace */
	const char *container;   /* k8s; default nextcloud */
	const char *deployment;  /* k8s; deploy/NAME unless pod is set */
	const char *pod;         /* k8s; if set, wins over deployment */
};

/* True if davix_error_code is a credential failure (remint), not 403. */
bool davix_occ_is_auth_error(int davix_status);

int davix_token_cache_lookup(const char *userid, char *token_out, size_t n);
int davix_token_cache_store(const char *userid, const char *token);
void davix_token_cache_invalidate(const char *userid);

/*
 * Mint (or reuse from shm) a device token for userid.
 * token_name is this Samba instance (e.g. Samba@nas). Only that occ
 * token name is deleted-and-recreated.
 *
 * Returns 0, -ENOENT (no NC user), or -errno.
 */
int davix_occ_token_for_user(const struct davix_occ_opts *opts,
			     const char *userid,
			     const char *token_name,
			     char *token_out,
			     size_t token_out_sz);

#endif /* VFS_DAVIX_H */
