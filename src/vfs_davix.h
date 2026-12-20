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

struct davix_occ_opts {
	const char *php;
	const char *occ;
	const char *occ_user; /* run occ as this user when euid is 0 */
	const char *socket;   /* unix socket; wins over php/occ when set */
	int timeout_sec;
};

/* True if davix_error_code is a credential failure (remint), not 403. */
bool davix_occ_is_auth_error(int davix_status);

int davix_token_cache_lookup(const char *userid, char *token_out, size_t n);
int davix_token_cache_store(const char *userid, const char *token);
void davix_token_cache_invalidate(const char *userid);

/*
 * Mint (or reuse from shm) a device token for userid.
 * token_name is this Samba instance (e.g. samba@nas). Only that occ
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
