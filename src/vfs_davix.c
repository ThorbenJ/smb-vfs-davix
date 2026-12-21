/*
 * vfs_davix — Samba VFS module over davix+ POSIX.
 * Copyright (C) Thorben Jändling 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "includes.h"
#include "smbd/smbd.h"
#include "lib/util/tevent_unix.h"
#include "lib/util/statvfs.h"
#include "system/filesys.h"

#include <davix.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>

#include "vfs_davix.h"

#undef DBGC_CLASS
#define DBGC_CLASS DBGC_VFS

struct davix_config {
	davix_sess_t ctx;
	davix_posix_t posix;
	davix_params_t params;
	char *files_root;
	char *userid;
	char *username;
	char *password;
	char *cwd;
	bool sidecar;
};

struct davix_fsp_ext {
	davix_fd_t *dfd;
	int memfd;
	char *url;
};

static void davix_wipe(char *p, size_t n)
{
	if (p == NULL) {
		return;
	}
	explicit_bzero(p, n);
}

static void davix_config_free(void **datap)
{
	struct davix_config *c;

	if (datap == NULL || *datap == NULL) {
		return;
	}
	c = (struct davix_config *)*datap;
	if (c->params) {
		davix_params_free(c->params);
		c->params = NULL;
	}
	if (c->posix) {
		davix_posix_free(c->posix);
		c->posix = NULL;
	}
	if (c->ctx) {
		davix_context_free(c->ctx);
		c->ctx = NULL;
	}
	if (c->password) {
		davix_wipe(c->password, strlen(c->password));
	}
	*datap = NULL;
}

static int davix_errno_from_err(davix_error_t err)
{
	int e;

	if (err == NULL) {
		return 0;
	}
	e = davix_error_to_errno(err);
	return e != 0 ? e : EIO;
}

static int davix_fail(davix_error_t *err)
{
	int e = davix_errno_from_err(err ? *err : NULL);
	if (err != NULL && *err != NULL) {
		DBG_ERR("davix: fail errno=%d code=0x%x scope=%s msg=%s\n",
			e,
			davix_error_code(*err),
			davix_error_scope(*err),
			davix_error_msg(*err));
	} else {
		DBG_ERR("davix: fail errno=%d (no davix error)\n", e);
	}
	davix_error_clear(err);
	errno = e;
	return -1;
}

static ssize_t davix_fail_sz(davix_error_t *err)
{
	davix_fail(err);
	return -1;
}

static char *davix_parm_sub(TALLOC_CTX *ctx,
			    struct vfs_handle_struct *handle,
			    const char *opt,
			    const char *def)
{
	int snum = SNUM(handle->conn);
	const struct loadparm_substitution *lp_sub =
		loadparm_s3_global_substitution();

	return lp_parm_substituted_string(ctx, lp_sub, snum, "davix", opt, def);
}

static int davix_protocol_from_str(const char *s)
{
	if (s == NULL || strcasecmp_m(s, "nextcloud") == 0) {
		return DAVIX_PROTOCOL_NEXTCLOUD;
	}
	if (strcasecmp_m(s, "webdav") == 0) {
		return DAVIX_PROTOCOL_WEBDAV;
	}
	if (strcasecmp_m(s, "auto") == 0) {
		return DAVIX_PROTOCOL_AUTO;
	}
	if (strcasecmp_m(s, "http") == 0) {
		return DAVIX_PROTOCOL_HTTP;
	}
	return DAVIX_PROTOCOL_NEXTCLOUD;
}

static int davix_path_ok(const char *p)
{
	const char *s = p;

	if (s == NULL) {
		return 0;
	}
	while (*s) {
		if (s[0] == '.' && s[1] == '.' &&
		    (s[2] == '/' || s[2] == '\0') &&
		    (s == p || s[-1] == '/')) {
			return 0;
		}
		s++;
	}
	return 1;
}

static char *davix_join_url(TALLOC_CTX *ctx, const char *root, const char *rel)
{
	size_t rl;
	const char *r = rel ? rel : "";

	if (root == NULL) {
		return NULL;
	}
	while (r[0] == '/') {
		r++;
	}
	if (strcmp(r, ".") == 0 || r[0] == '\0') {
		return talloc_strdup(ctx, root);
	}
	if (!davix_path_ok(r)) {
		errno = EACCES;
		return NULL;
	}
	rl = strlen(root);
	if (rl > 0 && root[rl - 1] == '/') {
		return talloc_asprintf(ctx, "%s%s", root, r);
	}
	return talloc_asprintf(ctx, "%s/%s", root, r);
}

static char *davix_url(TALLOC_CTX *ctx,
		       struct davix_config *cfg,
		       const char *smb_path)
{
	return davix_join_url(ctx, cfg->files_root, smb_path);
}

static char *davix_full_rel(TALLOC_CTX *ctx,
			    const struct files_struct *dirfsp,
			    const struct smb_filename *smb_fname)
{
	struct smb_filename *full = NULL;
	char *rel = NULL;

	if (smb_fname == NULL) {
		return NULL;
	}
	if (dirfsp == NULL) {
		return talloc_strdup(ctx, smb_fname->base_name);
	}
	full = full_path_from_dirfsp_atname(ctx, dirfsp, smb_fname);
	if (full == NULL) {
		return NULL;
	}
	rel = talloc_strdup(ctx, full->base_name);
	TALLOC_FREE(full);
	return rel;
}

static void davix_stat_to_smb(SMB_STRUCT_STAT *dst, const struct stat *src)
{
	ZERO_STRUCTP(dst);
	dst->st_ex_dev = src->st_dev;
	dst->st_ex_ino = src->st_ino;
	dst->st_ex_mode = src->st_mode;
	dst->st_ex_nlink = src->st_nlink;
	dst->st_ex_uid = src->st_uid;
	dst->st_ex_gid = src->st_gid;
	dst->st_ex_rdev = src->st_rdev;
	dst->st_ex_size = src->st_size;
	dst->st_ex_blksize = src->st_blksize;
	dst->st_ex_blocks = src->st_blocks;
#if defined(HAVE_STRUCT_STAT_ST_MTIM)
	dst->st_ex_atime = src->st_atim;
	dst->st_ex_mtime = src->st_mtim;
	dst->st_ex_ctime = src->st_ctim;
	dst->st_ex_btime = src->st_ctim;
#else
	dst->st_ex_atime.tv_sec = src->st_atime;
	dst->st_ex_mtime.tv_sec = src->st_mtime;
	dst->st_ex_ctime.tv_sec = src->st_ctime;
	dst->st_ex_btime.tv_sec = src->st_ctime;
#endif
}

static int davix_read_secret_file(TALLOC_CTX *ctx, const char *path, char **out)
{
	FILE *fp;
	char buf[DAVIX_TOKEN_CACHE_SECRET_MAX];
	size_t n;

	if (path == NULL) {
		return -EINVAL;
	}
	fp = fopen(path, "r");
	if (fp == NULL) {
		return -errno;
	}
	if (fgets(buf, sizeof(buf), fp) == NULL) {
		fclose(fp);
		return -EIO;
	}
	fclose(fp);
	n = strlen(buf);
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
		buf[--n] = '\0';
	}
	*out = talloc_strdup(ctx, buf);
	davix_wipe(buf, sizeof(buf));
	return *out ? 0 : -ENOMEM;
}

static int davix_apply_params(struct davix_config *cfg,
			      struct vfs_handle_struct *handle)
{
	int snum = SNUM(handle->conn);
	const char *proto;
	const char *staging;
	int proto_i;
	int chunking;
	int ssl;

	proto = lp_parm_const_string(snum, "davix", "protocol", "nextcloud");
	proto_i = davix_protocol_from_str(proto);
	if (cfg->sidecar) {
		proto_i = DAVIX_PROTOCOL_NEXTCLOUD;
	}
	if (davix_params_set_protocol(cfg->params, proto_i) != 0) {
		return -1;
	}
	if (cfg->files_root &&
	    davix_params_set_nc_files_root(cfg->params, cfg->files_root) != 0) {
		return -1;
	}
	{
		char *up = davix_parm_sub(cfg, handle, "uploads root", NULL);
		if (up) {
			davix_params_set_nc_uploads_root(cfg->params, up);
		}
	}
	if (cfg->userid) {
		davix_params_set_nc_userid(cfg->params, cfg->userid);
	}
	if (cfg->username && cfg->password) {
		davix_params_set_login_password(cfg->params, cfg->username,
						cfg->password);
	}
	staging = lp_parm_const_string(snum, "davix", "staging directory", NULL);
	if (staging) {
		if (access(staging, W_OK) != 0) {
			if (geteuid() == 0) {
				if (mkdir(staging, 01777) == -1 &&
				    errno != EEXIST) {
					DBG_ERR("davix: mkdir staging %s: %s\n",
						staging, strerror(errno));
				} else if (chmod(staging, 01777) == -1) {
					DBG_ERR("davix: chmod staging %s: %s\n",
						staging, strerror(errno));
				}
			}
		}
		if (access(staging, W_OK) != 0) {
			DBG_ERR("davix: staging %s not writable, using /tmp\n",
				staging);
			staging = "/tmp";
		}
		davix_params_set_staging_directory(cfg->params, staging);
	}
	ssl = lp_parm_bool(snum, "davix", "ssl ca check", true) ? 1 : 0;
	davix_params_set_ssl_ca_check(cfg->params, ssl);

	if (lp_parm_const_string(snum, "davix", "chunk threshold", NULL)) {
		davix_params_set_nc_chunk_threshold(
			cfg->params,
			(uint64_t)lp_parm_ulong(snum, "davix",
						"chunk threshold", 0));
	}
	if (lp_parm_const_string(snum, "davix", "chunk size", NULL)) {
		davix_params_set_nc_chunk_size(
			cfg->params,
			(uint64_t)lp_parm_ulong(snum, "davix", "chunk size", 0));
	}
	chunking = lp_parm_bool(snum, "davix", "chunking", true);
	davix_params_set_nc_chunking(cfg->params, chunking ? 1 : 0);

	{
		int ot = lp_parm_int(snum, "davix", "operation timeout", 0);
		int ct = lp_parm_int(snum, "davix", "connection timeout", 0);
		if (ot > 0) {
			davix_params_set_operation_timeout(cfg->params, ot);
		}
		if (ct > 0) {
			davix_params_set_connection_timeout(cfg->params, ct);
		}
	}
	return 0;
}

static int davix_refresh_password(struct davix_config *cfg)
{
	if (cfg->username && cfg->password) {
		return davix_params_set_login_password(cfg->params,
						       cfg->username,
						       cfg->password);
	}
	return -1;
}

static int davix_sidecar_mint(struct vfs_handle_struct *handle,
			      struct davix_config *cfg,
			      bool force)
{
	int snum = SNUM(handle->conn);
	struct davix_occ_opts opts;
	char *token_name;
	char token[DAVIX_TOKEN_CACHE_SECRET_MAX];
	const char *proto;
	int rc;

	memset(&opts, 0, sizeof(opts));
	opts.php = lp_parm_const_string(snum, "davix", "php", "php");
	opts.occ = lp_parm_const_string(snum, "davix", "occ", NULL);
	opts.occ_user = lp_parm_const_string(snum, "davix", "occ user",
					     "www-data");
	opts.timeout_sec = lp_parm_int(snum, "davix", "occ timeout", 15);

	proto = lp_parm_const_string(snum, "davix", "occ protocol", "local");
	if (proto == NULL || strcmp(proto, "local") == 0) {
		opts.protocol = DAVIX_OCC_PROTO_LOCAL;
	} else if (strcmp(proto, "k8s") == 0) {
		opts.protocol = DAVIX_OCC_PROTO_K8S;
	} else {
		DBG_ERR("davix:occ protocol must be local or k8s\n");
		errno = EINVAL;
		return -1;
	}

	if (!(opts.occ && opts.occ[0])) {
		DBG_ERR("davix:sidecar requires davix:occ\n");
		errno = EINVAL;
		return -1;
	}
	if (opts.protocol == DAVIX_OCC_PROTO_K8S) {
		opts.kubectl = lp_parm_const_string(snum, "davix",
						    "k8s kubectl", "kubectl");
		opts.namespace = lp_parm_const_string(snum, "davix",
						      "k8s namespace", NULL);
		opts.container = lp_parm_const_string(snum, "davix",
						      "k8s container",
						      "nextcloud");
		opts.deployment = lp_parm_const_string(snum, "davix",
						       "k8s deployment", NULL);
		opts.pod = lp_parm_const_string(snum, "davix", "k8s pod", NULL);
		if (!((opts.pod && opts.pod[0]) ||
		      (opts.deployment && opts.deployment[0]))) {
			DBG_ERR("davix:sidecar k8s requires davix:k8s deployment or davix:k8s pod\n");
			errno = EINVAL;
			return -1;
		}
	}

	token_name = davix_parm_sub(handle, handle, "token name", "Samba@%h");
	if (token_name == NULL) {
		errno = ENOMEM;
		return -1;
	}
	if (force) {
		davix_token_cache_invalidate(cfg->userid);
	}
	rc = davix_occ_token_for_user(&opts, cfg->userid, token_name, token,
				      sizeof(token));
	TALLOC_FREE(token_name);
	if (rc == -ENOENT) {
		DBG_ERR("davix: no Nextcloud user '%s'\n", cfg->userid);
		errno = EACCES;
		return -1;
	}
	if (rc != 0) {
		DBG_ERR("davix: sidecar mint failed rc=%d user='%s'\n",
			rc, cfg->userid);
		errno = -rc;
		return -1;
	}
	if (cfg->password) {
		davix_wipe(cfg->password, strlen(cfg->password));
		TALLOC_FREE(cfg->password);
	}
	cfg->password = talloc_strdup(cfg, token);
	davix_wipe(token, sizeof(token));
	if (cfg->password == NULL) {
		errno = ENOMEM;
		return -1;
	}
	/* connect() creates params after mint; remint already has them. */
	if (cfg->params != NULL) {
		return davix_refresh_password(cfg);
	}
	return 0;
}

static int davix_maybe_remint(struct vfs_handle_struct *handle,
			      struct davix_config *cfg,
			      davix_error_t err)
{
	if (!cfg->sidecar || err == NULL) {
		return 0;
	}
	if (!davix_occ_is_auth_error(davix_error_code(err))) {
		return 0;
	}
	if (davix_sidecar_mint(handle, cfg, true) != 0) {
		return -1;
	}
	return 1;
}

static int davix_connect(struct vfs_handle_struct *handle,
			 const char *service,
			 const char *user)
{
	struct davix_config *cfg = NULL;
	int snum = SNUM(handle->conn);
	char *pwfile = NULL;
	const char *pwplain = NULL;
	int rc;

	cfg = talloc_zero(handle->conn, struct davix_config);
	if (cfg == NULL) {
		errno = ENOMEM;
		return -1;
	}

	cfg->sidecar = lp_parm_bool(snum, "davix", "sidecar", false);
	cfg->files_root = davix_parm_sub(cfg, handle, "files root", NULL);
	cfg->userid = davix_parm_sub(cfg, handle, "userid", "%U");
	cfg->username = davix_parm_sub(cfg, handle, "username", "%U");
	cfg->cwd = talloc_strdup(cfg, "/");

	if (cfg->files_root == NULL || cfg->userid == NULL) {
		DBG_ERR("davix: files root and userid are required\n");
		TALLOC_FREE(cfg);
		errno = EINVAL;
		return -1;
	}

	if (cfg->sidecar) {
		pwfile = davix_parm_sub(cfg, handle, "password file", NULL);
		if (pwfile != NULL && pwfile[0] != '\0') {
			DBG_ERR("davix:password file is invalid with davix:sidecar\n");
			TALLOC_FREE(cfg);
			errno = EINVAL;
			return -1;
		}
		if (davix_sidecar_mint(handle, cfg, false) != 0) {
			TALLOC_FREE(cfg);
			return -1;
		}
	} else {
		pwfile = davix_parm_sub(cfg, handle, "password file", NULL);
		pwplain = lp_parm_const_string(snum, "davix", "password", NULL);
		if (pwfile) {
			rc = davix_read_secret_file(cfg, pwfile, &cfg->password);
			if (rc != 0) {
				DBG_ERR("davix: cannot read password file\n");
				TALLOC_FREE(cfg);
				errno = -rc;
				return -1;
			}
		} else if (pwplain) {
			cfg->password = talloc_strdup(cfg, pwplain);
		} else {
			DBG_ERR("davix: password file or sidecar required\n");
			TALLOC_FREE(cfg);
			errno = EINVAL;
			return -1;
		}
	}

	cfg->ctx = davix_context_new();
	cfg->posix = cfg->ctx ? davix_posix_new(cfg->ctx) : NULL;
	cfg->params = davix_params_new();
	if (cfg->ctx == NULL || cfg->posix == NULL || cfg->params == NULL) {
		davix_config_free((void **)&cfg);
		TALLOC_FREE(cfg);
		errno = ENOMEM;
		return -1;
	}
	if (davix_apply_params(cfg, handle) != 0) {
		davix_config_free((void **)&cfg);
		TALLOC_FREE(cfg);
		errno = EINVAL;
		return -1;
	}

	SMB_VFS_HANDLE_SET_DATA(handle, cfg, davix_config_free,
				struct davix_config, return -1);
	lp_do_parameter(snum, "smbd async dosmode", "false");
	/*
	 * Samba's atomic mkdir uses a .::TMPNAME:D:... child. Nextcloud
	 * MKCOL of that name is HTTP 400.
	 */
	lp_do_parameter(snum, "vfs mkdir use tmp name", "no");
	(void)service;
	(void)user;
	return 0;
}

static void davix_disconnect(struct vfs_handle_struct *handle)
{
	SMB_VFS_HANDLE_FREE_DATA(handle);
}

static int davix_open_share_root(struct vfs_handle_struct *handle,
				 struct files_struct *root_fsp,
				 const char *connectpath)
{
	struct davix_config *cfg = NULL;
	struct stat st;
	SMB_STRUCT_STAT sst;
	davix_error_t err = NULL;
	int rc;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	rc = davix_posix_stat(cfg->posix, cfg->params, cfg->files_root, &st,
			      &err);
	if (rc != 0) {
		if (davix_maybe_remint(handle, cfg, err) == 1) {
			davix_error_clear(&err);
			rc = davix_posix_stat(cfg->posix, cfg->params,
					      cfg->files_root, &st, &err);
		}
	}
	if (rc != 0) {
		return davix_fail(&err);
	}
	davix_error_clear(&err);
	davix_stat_to_smb(&sst, &st);
	return vfs_set_share_root(root_fsp, connectpath, &sst);
}

static uint64_t davix_disk_free(struct vfs_handle_struct *handle,
				struct files_struct *fsp,
				uint64_t *bsize,
				uint64_t *dfree,
				uint64_t *dsize)
{
	(void)handle;
	(void)fsp;
	*bsize = 4096;
	*dsize = (uint64_t)1 << 28; /* 1 TiB in 4k blocks */
	*dfree = *dsize / 2;
	return *dfree;
}

static int davix_fstatvfs(struct vfs_handle_struct *handle,
			  struct files_struct *fsp,
			  struct vfs_statvfs_struct *statbuf)
{
	(void)handle;
	(void)fsp;
	ZERO_STRUCTP(statbuf);
	statbuf->OptimalTransferSize = 4096;
	statbuf->BlockSize = 4096;
	statbuf->TotalBlocks = (uint64_t)1 << 28;
	statbuf->BlocksAvail = statbuf->TotalBlocks / 2;
	statbuf->UserBlocksAvail = statbuf->BlocksAvail;
	statbuf->TotalFileNodes = 1 << 20;
	statbuf->FreeFileNodes = 1 << 19;
	statbuf->FsIdentifier = 0x445658; /* DVX */
	statbuf->FsCapabilities =
		FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
	return 0;
}

static uint32_t davix_fs_capabilities(struct vfs_handle_struct *handle,
				      enum timestamp_set_resolution *p_ts_res)
{
	(void)handle;
	/*
	 * Samba vfs_get_fs_capabilities() pathref-opens "." on path=/ to
	 * probe mtime resolution. This backend is opaque WebDAV; that open
	 * is not a local directory and PANICed talloc in davix_openat.
	 * Nextcloud X-OC-MTime is unix seconds.
	 */
	if (p_ts_res != NULL) {
		*p_ts_res = TIMESTAMP_SET_SECONDS;
	}
	return FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES;
}

static int davix_stat_url(struct vfs_handle_struct *handle,
			  struct davix_config *cfg,
			  const char *url,
			  SMB_STRUCT_STAT *sbuf)
{
	struct stat st;
	davix_error_t err = NULL;
	int rc;

	rc = davix_posix_stat(cfg->posix, cfg->params, url, &st, &err);
	if (rc != 0 && davix_maybe_remint(handle, cfg, err) == 1) {
		davix_error_clear(&err);
		rc = davix_posix_stat(cfg->posix, cfg->params, url, &st, &err);
	}
	if (rc != 0) {
		return davix_fail(&err);
	}
	davix_error_clear(&err);
	davix_stat_to_smb(sbuf, &st);
	return 0;
}

static int davix_stat(struct vfs_handle_struct *handle,
		      struct smb_filename *smb_fname)
{
	struct davix_config *cfg = NULL;
	char *url;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	if (smb_fname->stream_name) {
		errno = ENOENT;
		return -1;
	}
	url = davix_url(talloc_tos(), cfg, smb_fname->base_name);
	if (url == NULL) {
		return -1;
	}
	if (davix_stat_url(handle, cfg, url, &smb_fname->st) != 0) {
		TALLOC_FREE(url);
		return -1;
	}
	TALLOC_FREE(url);
	return 0;
}

static int davix_lstat(struct vfs_handle_struct *handle,
		       struct smb_filename *smb_fname)
{
	return davix_stat(handle, smb_fname);
}

static int davix_fstat(struct vfs_handle_struct *handle,
		       files_struct *fsp,
		       SMB_STRUCT_STAT *sbuf)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	int fd;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	ext = (struct davix_fsp_ext *)VFS_FETCH_FSP_EXTENSION(handle, fsp);
	if (ext != NULL && ext->memfd < 0) {
		fd = fsp_get_pathref_fd(fsp);
		if (fd >= 0) {
			struct stat st;
			if (fstat(fd, &st) == 0) {
				davix_stat_to_smb(sbuf, &st);
				return 0;
			}
		}
	}
	if (ext != NULL && ext->url != NULL) {
		return davix_stat_url(handle, cfg, ext->url, sbuf);
	}
	return davix_stat(handle, fsp->fsp_name);
}

static int davix_fstatat(struct vfs_handle_struct *handle,
			 const struct files_struct *dirfsp,
			 const struct smb_filename *smb_fname,
			 SMB_STRUCT_STAT *sbuf,
			 int flags)
{
	struct davix_config *cfg = NULL;
	char *rel;
	char *url;
	int rc;

	(void)flags;
	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	if (smb_fname->stream_name) {
		errno = ENOENT;
		return -1;
	}
	rel = davix_full_rel(talloc_tos(), dirfsp, smb_fname);
	if (rel == NULL) {
		errno = ENOMEM;
		return -1;
	}
	url = davix_url(talloc_tos(), cfg, rel);
	TALLOC_FREE(rel);
	if (url == NULL) {
		return -1;
	}
	rc = davix_stat_url(handle, cfg, url, sbuf);
	TALLOC_FREE(url);
	return rc;
}

static int davix_openat(struct vfs_handle_struct *handle,
			const struct files_struct *dirfsp,
			const struct smb_filename *smb_fname,
			files_struct *fsp,
			const struct vfs_open_how *how)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	char *rel;
	char *url;
	int flags;
	davix_error_t err = NULL;
	davix_fd_t *dfd = NULL;
	int kfd = -1;
	int memfd = -1;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);

	if ((how->resolve & ~(VFS_OPEN_HOW_WITH_BACKUP_INTENT |
			      VFS_OPEN_HOW_RESOLVE_NO_XDEV |
			      VFS_OPEN_HOW_RESOLVE_NO_SYMLINKS)) != 0) {
		errno = ENOSYS;
		return -1;
	}
	if (smb_fname->stream_name) {
		errno = ENOENT;
		return -1;
	}

	flags = how->flags;
	rel = davix_full_rel(talloc_tos(), dirfsp, smb_fname);
	if (rel == NULL) {
		errno = ENOMEM;
		return -1;
	}
	url = davix_url(talloc_tos(), cfg, rel);
	TALLOC_FREE(rel);
	if (url == NULL) {
		return -1;
	}

	DBG_INFO("davix: openat pathref=%d flags=0%o resolve=0x%llx url=%s\n",
		 (int)fsp->fsp_flags.is_pathref,
		 flags,
		 (unsigned long long)how->resolve,
		 url);

	fsp->fsp_flags.have_proc_fds = false;

	if ((flags & O_CREAT) && (flags & O_DIRECTORY)) {
		mode_t mode = how->mode != 0 ? how->mode : 0755;
		int rc;

		rc = davix_posix_mkdir(cfg->posix, cfg->params, url, mode,
				       &err);
		if (rc != 0 && davix_maybe_remint(handle, cfg, err) == 1) {
			davix_error_clear(&err);
			rc = davix_posix_mkdir(cfg->posix, cfg->params, url,
					       mode, &err);
		}
		if (rc != 0) {
			int e = davix_errno_from_err(err);
			if (e != EEXIST || (flags & O_EXCL)) {
				TALLOC_FREE(url);
				return davix_fail(&err);
			}
			davix_error_clear(&err);
		} else {
			davix_error_clear(&err);
		}
		memfd = memfd_create("vfs_davix", 0);
		if (memfd < 0) {
			TALLOC_FREE(url);
			return -1;
		}
		ext = (struct davix_fsp_ext *)VFS_ADD_FSP_EXTENSION(
			handle, fsp, struct davix_fsp_ext, NULL);
		if (ext == NULL) {
			close(memfd);
			TALLOC_FREE(url);
			errno = ENOMEM;
			return -1;
		}
		ext->dfd = NULL;
		ext->memfd = memfd;
		ext->url = talloc_strdup(fsp, url);
		TALLOC_FREE(url);
		return memfd;
	}

	if (fsp->fsp_flags.is_pathref) {
		memfd = memfd_create("vfs_davix", 0);
		if (memfd < 0) {
			TALLOC_FREE(url);
			return -1;
		}
		ext = (struct davix_fsp_ext *)VFS_ADD_FSP_EXTENSION(
			handle, fsp, struct davix_fsp_ext, NULL);
		if (ext == NULL) {
			close(memfd);
			TALLOC_FREE(url);
			errno = ENOMEM;
			return -1;
		}
		ext->dfd = NULL;
		ext->memfd = memfd;
		ext->url = talloc_strdup(fsp, url);
		TALLOC_FREE(url);
		return memfd;
	}

	dfd = davix_posix_open(cfg->posix, cfg->params, url, flags, &err);
	if (dfd == NULL && davix_maybe_remint(handle, cfg, err) == 1) {
		davix_error_clear(&err);
		dfd = davix_posix_open(cfg->posix, cfg->params, url, flags,
				       &err);
	}
	if (dfd == NULL) {
		TALLOC_FREE(url);
		return davix_fail(&err);
	}
	davix_error_clear(&err);

	kfd = davix_posix_fileno(cfg->posix, dfd, &err);
	davix_error_clear(&err);
	if (kfd < 0) {
		memfd = memfd_create("vfs_davix", 0);
		if (memfd < 0) {
			davix_posix_close(cfg->posix, dfd, &err);
			davix_error_clear(&err);
			TALLOC_FREE(url);
			return -1;
		}
		kfd = memfd;
	}

	ext = (struct davix_fsp_ext *)VFS_ADD_FSP_EXTENSION(
		handle, fsp, struct davix_fsp_ext, NULL);
	if (ext == NULL) {
		davix_posix_close(cfg->posix, dfd, &err);
		davix_error_clear(&err);
		if (memfd >= 0) {
			close(memfd);
		}
		TALLOC_FREE(url);
		errno = ENOMEM;
		return -1;
	}
	ext->dfd = dfd;
	ext->memfd = memfd;
	ext->url = talloc_strdup(fsp, url);
	TALLOC_FREE(url);
	return kfd;
}

static int davix_close_fn(struct vfs_handle_struct *handle, files_struct *fsp)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	davix_error_t err = NULL;
	int rc = 0;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	ext = (struct davix_fsp_ext *)VFS_FETCH_FSP_EXTENSION(handle, fsp);
	if (ext != NULL && ext->dfd != NULL) {
		if (davix_posix_close(cfg->posix, ext->dfd, &err) != 0) {
			rc = davix_fail(&err);
		} else {
			davix_error_clear(&err);
		}
		ext->dfd = NULL;
	}
	if (ext != NULL && ext->memfd >= 0) {
		close(ext->memfd);
		ext->memfd = -1;
	}
	VFS_REMOVE_FSP_EXTENSION(handle, fsp);
	fsp_set_fd(fsp, -1);
	return rc;
}

static ssize_t davix_pread(struct vfs_handle_struct *handle,
			   files_struct *fsp,
			   void *data,
			   size_t n,
			   off_t offset)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	davix_error_t err = NULL;
	ssize_t r;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	ext = (struct davix_fsp_ext *)VFS_FETCH_FSP_EXTENSION(handle, fsp);
	if (ext == NULL || ext->dfd == NULL) {
		errno = EBADF;
		return -1;
	}
	r = davix_posix_pread(cfg->posix, ext->dfd, data, n, offset, &err);
	if (r < 0 && davix_maybe_remint(handle, cfg, err) == 1) {
		davix_error_clear(&err);
		r = davix_posix_pread(cfg->posix, ext->dfd, data, n, offset,
				      &err);
	}
	if (r < 0) {
		return davix_fail_sz(&err);
	}
	davix_error_clear(&err);
	return r;
}

struct davix_aio_state {
	ssize_t n;
	struct vfs_aio_state vfs_aio_state;
};

static struct tevent_req *davix_pread_send(struct vfs_handle_struct *handle,
					   TALLOC_CTX *mem_ctx,
					   struct tevent_context *ev,
					   struct files_struct *fsp,
					   void *data,
					   size_t n,
					   off_t offset)
{
	struct tevent_req *req = NULL;
	struct davix_aio_state *state = NULL;
	ssize_t r;

	req = tevent_req_create(mem_ctx, &state, struct davix_aio_state);
	if (req == NULL) {
		return NULL;
	}
	r = davix_pread(handle, fsp, data, n, offset);
	if (r < 0) {
		tevent_req_error(req, errno);
		return tevent_req_post(req, ev);
	}
	state->n = r;
	tevent_req_done(req);
	return tevent_req_post(req, ev);
}

static ssize_t davix_pread_recv(struct tevent_req *req,
				struct vfs_aio_state *vfs_aio_state)
{
	struct davix_aio_state *state =
		tevent_req_data(req, struct davix_aio_state);

	if (tevent_req_is_unix_error(req, &vfs_aio_state->error)) {
		return -1;
	}
	*vfs_aio_state = state->vfs_aio_state;
	return state->n;
}

static ssize_t davix_pwrite(struct vfs_handle_struct *handle,
			    files_struct *fsp,
			    const void *data,
			    size_t n,
			    off_t offset)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	davix_error_t err = NULL;
	ssize_t r;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	ext = (struct davix_fsp_ext *)VFS_FETCH_FSP_EXTENSION(handle, fsp);
	if (ext == NULL || ext->dfd == NULL) {
		errno = EBADF;
		return -1;
	}
	r = davix_posix_pwrite(cfg->posix, ext->dfd, data, n, offset, &err);
	if (r < 0 && davix_maybe_remint(handle, cfg, err) == 1) {
		davix_error_clear(&err);
		r = davix_posix_pwrite(cfg->posix, ext->dfd, data, n, offset,
				       &err);
	}
	if (r < 0) {
		return davix_fail_sz(&err);
	}
	davix_error_clear(&err);
	return r;
}

static struct tevent_req *davix_pwrite_send(struct vfs_handle_struct *handle,
					    TALLOC_CTX *mem_ctx,
					    struct tevent_context *ev,
					    struct files_struct *fsp,
					    const void *data,
					    size_t n,
					    off_t offset)
{
	struct tevent_req *req = NULL;
	struct davix_aio_state *state = NULL;
	ssize_t r;

	req = tevent_req_create(mem_ctx, &state, struct davix_aio_state);
	if (req == NULL) {
		return NULL;
	}
	r = davix_pwrite(handle, fsp, data, n, offset);
	if (r < 0) {
		tevent_req_error(req, errno);
		return tevent_req_post(req, ev);
	}
	state->n = r;
	tevent_req_done(req);
	return tevent_req_post(req, ev);
}

static ssize_t davix_pwrite_recv(struct tevent_req *req,
				 struct vfs_aio_state *vfs_aio_state)
{
	struct davix_aio_state *state =
		tevent_req_data(req, struct davix_aio_state);

	if (tevent_req_is_unix_error(req, &vfs_aio_state->error)) {
		return -1;
	}
	*vfs_aio_state = state->vfs_aio_state;
	return state->n;
}

static off_t davix_lseek(struct vfs_handle_struct *handle,
			 files_struct *fsp,
			 off_t offset,
			 int whence)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	davix_error_t err = NULL;
	off_t r;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	ext = (struct davix_fsp_ext *)VFS_FETCH_FSP_EXTENSION(handle, fsp);
	if (ext == NULL || ext->dfd == NULL) {
		errno = EBADF;
		return -1;
	}
	r = davix_posix_lseek(cfg->posix, ext->dfd, offset, whence, &err);
	if (r < 0) {
		return (off_t)davix_fail_sz(&err);
	}
	davix_error_clear(&err);
	return r;
}

static ssize_t davix_sendfile(struct vfs_handle_struct *handle,
			      int tofd,
			      files_struct *fromfsp,
			      const DATA_BLOB *hdr,
			      off_t offset,
			      size_t n)
{
	(void)handle;
	(void)tofd;
	(void)fromfsp;
	(void)hdr;
	(void)offset;
	(void)n;
	errno = ENOTSUP;
	return -1;
}

static ssize_t davix_recvfile(struct vfs_handle_struct *handle,
			      int fromfd,
			      files_struct *tofsp,
			      off_t offset,
			      size_t n)
{
	(void)handle;
	(void)fromfd;
	(void)tofsp;
	(void)offset;
	(void)n;
	errno = ENOTSUP;
	return -1;
}

static int davix_mkdirat(struct vfs_handle_struct *handle,
			 files_struct *dirfsp,
			 const struct smb_filename *smb_fname,
			 mode_t mode)
{
	struct davix_config *cfg = NULL;
	char *rel;
	char *url;
	davix_error_t err = NULL;
	int rc;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	rel = davix_full_rel(talloc_tos(), dirfsp, smb_fname);
	url = rel ? davix_url(talloc_tos(), cfg, rel) : NULL;
	TALLOC_FREE(rel);
	if (url == NULL) {
		return -1;
	}
	DBG_INFO("davix: mkdirat url=%s\n", url);
	rc = davix_posix_mkdir(cfg->posix, cfg->params, url, mode, &err);
	if (rc != 0 && davix_maybe_remint(handle, cfg, err) == 1) {
		davix_error_clear(&err);
		rc = davix_posix_mkdir(cfg->posix, cfg->params, url, mode, &err);
	}
	TALLOC_FREE(url);
	if (rc != 0) {
		return davix_fail(&err);
	}
	davix_error_clear(&err);
	return 0;
}

static int davix_unlinkat(struct vfs_handle_struct *handle,
			  struct files_struct *dirfsp,
			  const struct smb_filename *smb_fname,
			  int flags)
{
	struct davix_config *cfg = NULL;
	char *rel;
	char *url;
	davix_error_t err = NULL;
	int rc;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	if (smb_fname->stream_name) {
		errno = ENOENT;
		return -1;
	}
	rel = davix_full_rel(talloc_tos(), dirfsp, smb_fname);
	url = rel ? davix_url(talloc_tos(), cfg, rel) : NULL;
	TALLOC_FREE(rel);
	if (url == NULL) {
		return -1;
	}
	DBG_INFO("davix: unlinkat flags=0x%x url=%s\n", flags, url);
	if (flags & AT_REMOVEDIR) {
		rc = davix_posix_rmdir(cfg->posix, cfg->params, url, &err);
	} else {
		rc = davix_posix_unlink(cfg->posix, cfg->params, url, &err);
	}
	TALLOC_FREE(url);
	if (rc != 0) {
		return davix_fail(&err);
	}
	davix_error_clear(&err);
	return 0;
}

static int davix_renameat(struct vfs_handle_struct *handle,
			  files_struct *src_dirfsp,
			  const struct smb_filename *smb_fname_src,
			  files_struct *dst_dirfsp,
			  const struct smb_filename *smb_fname_dst,
			  const struct vfs_rename_how *how)
{
	struct davix_config *cfg = NULL;
	char *srel, *drel, *surl, *durl;
	davix_error_t err = NULL;
	int rc;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	if (smb_fname_src->stream_name || smb_fname_dst->stream_name) {
		errno = ENOENT;
		return -1;
	}
	if (how != NULL && how->flags != 0) {
		errno = EINVAL;
		return -1;
	}
	srel = davix_full_rel(talloc_tos(), src_dirfsp, smb_fname_src);
	drel = davix_full_rel(talloc_tos(), dst_dirfsp, smb_fname_dst);
	surl = srel ? davix_url(talloc_tos(), cfg, srel) : NULL;
	durl = drel ? davix_url(talloc_tos(), cfg, drel) : NULL;
	TALLOC_FREE(srel);
	TALLOC_FREE(drel);
	if (surl == NULL || durl == NULL) {
		TALLOC_FREE(surl);
		TALLOC_FREE(durl);
		return -1;
	}
	rc = davix_posix_rename(cfg->posix, cfg->params, surl, durl, &err);
	TALLOC_FREE(surl);
	TALLOC_FREE(durl);
	if (rc != 0) {
		return davix_fail(&err);
	}
	davix_error_clear(&err);
	return 0;
}

static DIR *davix_fdopendir(struct vfs_handle_struct *handle,
			    struct files_struct *fsp,
			    const char *mask,
			    uint32_t attributes)
{
	struct davix_config *cfg = NULL;
	struct davix_fsp_ext *ext;
	davix_error_t err = NULL;
	davix_dir_t *dir;
	const char *url;

	(void)mask;
	(void)attributes;
	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return NULL);
	ext = (struct davix_fsp_ext *)VFS_FETCH_FSP_EXTENSION(handle, fsp);
	url = (ext && ext->url) ? ext->url : cfg->files_root;
	dir = davix_posix_opendir(cfg->posix, cfg->params, url, &err);
	if (dir == NULL) {
		davix_fail(&err);
		return NULL;
	}
	davix_error_clear(&err);
	return (DIR *)dir;
}

static struct dirent *davix_readdir(struct vfs_handle_struct *handle,
				    struct files_struct *dirfsp,
				    DIR *dirp)
{
	struct davix_config *cfg = NULL;
	davix_error_t err = NULL;
	struct dirent *de;

	(void)dirfsp;
	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return NULL);
	de = davix_posix_readdir(cfg->posix, (davix_dir_t *)dirp, &err);
	if (de == NULL && err != NULL) {
		davix_fail(&err);
		return NULL;
	}
	davix_error_clear(&err);
	return de;
}

static void davix_rewind_dir(struct vfs_handle_struct *handle, DIR *dirp)
{
	(void)handle;
	(void)dirp;
}

static int davix_closedir(struct vfs_handle_struct *handle, DIR *dirp)
{
	struct davix_config *cfg = NULL;
	davix_error_t err = NULL;
	int rc;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	rc = davix_posix_closedir(cfg->posix, (davix_dir_t *)dirp, &err);
	if (rc != 0) {
		return davix_fail(&err);
	}
	davix_error_clear(&err);
	return 0;
}

static struct tevent_req *davix_fsync_send(struct vfs_handle_struct *handle,
					   TALLOC_CTX *mem_ctx,
					   struct tevent_context *ev,
					   files_struct *fsp)
{
	struct tevent_req *req = NULL;
	struct vfs_aio_state *state = NULL;
	int fd;

	req = tevent_req_create(mem_ctx, &state, struct vfs_aio_state);
	if (req == NULL) {
		return NULL;
	}
	fd = fsp_get_io_fd(fsp);
	if (fd >= 0) {
		if (fsync(fd) != 0) {
			tevent_req_error(req, errno);
			return tevent_req_post(req, ev);
		}
	}
	(void)handle;
	tevent_req_done(req);
	return tevent_req_post(req, ev);
}

static int davix_fsync_recv(struct tevent_req *req,
			    struct vfs_aio_state *vfs_aio_state)
{
	struct vfs_aio_state *state =
		tevent_req_data(req, struct vfs_aio_state);

	if (tevent_req_is_unix_error(req, &vfs_aio_state->error)) {
		return -1;
	}
	*vfs_aio_state = *state;
	return 0;
}

static int davix_ftruncate(struct vfs_handle_struct *handle,
			   files_struct *fsp,
			   off_t len)
{
	int fd = fsp_get_io_fd(fsp);

	(void)handle;
	if (fd < 0) {
		errno = EBADF;
		return -1;
	}
	return ftruncate(fd, len);
}

static int davix_chdir(struct vfs_handle_struct *handle,
		       const struct smb_filename *smb_fname)
{
	struct davix_config *cfg = NULL;

	SMB_VFS_HANDLE_GET_DATA(handle, cfg, struct davix_config, return -1);
	TALLOC_FREE(cfg->cwd);
	cfg->cwd = talloc_strdup(cfg, smb_fname->base_name ? smb_fname->base_name : "/");
	return cfg->cwd ? 0 : -1;
}

static struct smb_filename *davix_realpath(struct vfs_handle_struct *handle,
					   TALLOC_CTX *ctx,
					   const struct smb_filename *smb_fname)
{
	(void)handle;
	return cp_smb_filename(ctx, smb_fname);
}

static bool davix_lock(struct vfs_handle_struct *handle,
		       files_struct *fsp,
		       int op,
		       off_t offset,
		       off_t count,
		       int type)
{
	(void)handle;
	(void)fsp;
	(void)op;
	(void)offset;
	(void)count;
	(void)type;
	return true;
}

static int davix_filesystem_sharemode(struct vfs_handle_struct *handle,
				      struct files_struct *fsp,
				      uint32_t share_mode,
				      uint32_t access_mask)
{
	(void)handle;
	(void)fsp;
	(void)share_mode;
	(void)access_mask;
	errno = ENOSYS;
	return -1;
}

static int davix_fcntl(struct vfs_handle_struct *handle,
		       struct files_struct *fsp,
		       int cmd,
		       va_list cmd_arg)
{
	(void)handle;
	(void)fsp;
	(void)cmd_arg;
	switch (cmd) {
	case F_GETFL:
		return 0;
	case F_SETFL:
		return 0;
	default:
		errno = ENOSYS;
		return -1;
	}
}

static struct file_id davix_file_id_create(struct vfs_handle_struct *handle,
					   const SMB_STRUCT_STAT *sbuf)
{
	struct file_id id;

	(void)handle;
	ZERO_STRUCT(id);
	id.devid = sbuf->st_ex_dev;
	id.inode = sbuf->st_ex_ino;
	return id;
}

static uint64_t davix_fs_file_id(struct vfs_handle_struct *handle,
				 const SMB_STRUCT_STAT *sbuf)
{
	(void)handle;
	return (uint64_t)sbuf->st_ex_ino;
}

static NTSTATUS davix_get_real_filename_at(struct vfs_handle_struct *handle,
					   struct files_struct *dirfsp,
					   const char *name,
					   TALLOC_CTX *mem_ctx,
					   char **found_name)
{
	(void)handle;
	(void)dirfsp;
	(void)name;
	(void)mem_ctx;
	(void)found_name;
	return NT_STATUS_NOT_SUPPORTED;
}

static int davix_enosys(void)
{
	errno = ENOSYS;
	return -1;
}

static int davix_fchmod(struct vfs_handle_struct *handle,
			files_struct *fsp,
			mode_t mode)
{
	(void)handle;
	(void)fsp;
	(void)mode;
	return davix_enosys();
}

static int davix_fchown(struct vfs_handle_struct *handle,
			files_struct *fsp,
			uid_t uid,
			gid_t gid)
{
	(void)handle;
	(void)fsp;
	(void)uid;
	(void)gid;
	return davix_enosys();
}

static int davix_lchown(struct vfs_handle_struct *handle,
			const struct smb_filename *smb_fname,
			uid_t uid,
			gid_t gid)
{
	(void)handle;
	(void)smb_fname;
	(void)uid;
	(void)gid;
	return davix_enosys();
}

static int davix_fntimes(struct vfs_handle_struct *handle,
			 files_struct *fsp,
			 struct smb_file_time *ft)
{
	(void)handle;
	(void)fsp;
	(void)ft;
	return 0;
}

static int davix_fallocate(struct vfs_handle_struct *handle,
			   struct files_struct *fsp,
			   uint32_t mode,
			   off_t offset,
			   off_t len)
{
	(void)handle;
	(void)fsp;
	(void)mode;
	(void)offset;
	(void)len;
	errno = ENOTSUP;
	return -1;
}

static ssize_t davix_fgetxattr(struct vfs_handle_struct *handle,
			       struct files_struct *fsp,
			       const char *name,
			       void *value,
			       size_t size)
{
	(void)handle;
	(void)fsp;
	(void)name;
	(void)value;
	(void)size;
	errno = ENOSYS;
	return -1;
}

static ssize_t davix_flistxattr(struct vfs_handle_struct *handle,
				struct files_struct *fsp,
				char *list,
				size_t size)
{
	(void)handle;
	(void)fsp;
	(void)list;
	(void)size;
	errno = ENOSYS;
	return -1;
}

static int davix_fremovexattr(struct vfs_handle_struct *handle,
			      struct files_struct *fsp,
			      const char *name)
{
	(void)handle;
	(void)fsp;
	(void)name;
	return davix_enosys();
}

static int davix_fsetxattr(struct vfs_handle_struct *handle,
			   struct files_struct *fsp,
			   const char *name,
			   const void *value,
			   size_t size,
			   int flags)
{
	(void)handle;
	(void)fsp;
	(void)name;
	(void)value;
	(void)size;
	(void)flags;
	return davix_enosys();
}

static NTSTATUS davix_fget_nt_acl(struct vfs_handle_struct *handle,
				  files_struct *fsp,
				  uint32_t security_info,
				  TALLOC_CTX *mem_ctx,
				  struct security_descriptor **ppdesc)
{
	const char *name;

	(void)security_info;
	if (!VALID_STAT(fsp->fsp_name->st) &&
	    davix_fstat(handle, fsp, &fsp->fsp_name->st) != 0) {
		return map_nt_error_from_unix(errno);
	}
	name = fsp->fsp_name->base_name != NULL ? fsp->fsp_name->base_name
						: ".";
	return make_default_filesystem_acl(mem_ctx,
					   DEFAULT_ACL_EVERYONE,
					   name,
					   &fsp->fsp_name->st,
					   ppdesc);
}

static NTSTATUS davix_fset_nt_acl(struct vfs_handle_struct *handle,
				  files_struct *fsp,
				  uint32_t security_info_sent,
				  const struct security_descriptor *psd)
{
	(void)handle;
	(void)fsp;
	(void)security_info_sent;
	(void)psd;
	return NT_STATUS_OK;
}

static struct vfs_fn_pointers davix_fns = {
	.connect_fn = davix_connect,
	.disconnect_fn = davix_disconnect,
	.open_share_root_fn = davix_open_share_root,
	.disk_free_fn = davix_disk_free,
	.fstatvfs_fn = davix_fstatvfs,
	.fs_capabilities_fn = davix_fs_capabilities,

	.fdopendir_fn = davix_fdopendir,
	.readdir_fn = davix_readdir,
	.rewind_dir_fn = davix_rewind_dir,
	.mkdirat_fn = davix_mkdirat,
	.closedir_fn = davix_closedir,

	.openat_fn = davix_openat,
	.close_fn = davix_close_fn,
	.pread_fn = davix_pread,
	.pread_send_fn = davix_pread_send,
	.pread_recv_fn = davix_pread_recv,
	.pwrite_fn = davix_pwrite,
	.pwrite_send_fn = davix_pwrite_send,
	.pwrite_recv_fn = davix_pwrite_recv,
	.lseek_fn = davix_lseek,
	.sendfile_fn = davix_sendfile,
	.recvfile_fn = davix_recvfile,
	.renameat_fn = davix_renameat,
	.fsync_send_fn = davix_fsync_send,
	.fsync_recv_fn = davix_fsync_recv,
	.stat_fn = davix_stat,
	.fstat_fn = davix_fstat,
	.lstat_fn = davix_lstat,
	.fstatat_fn = davix_fstatat,
	.unlinkat_fn = davix_unlinkat,
	.fchmod_fn = davix_fchmod,
	.fchown_fn = davix_fchown,
	.lchown_fn = davix_lchown,
	.chdir_fn = davix_chdir,
	.fntimes_fn = davix_fntimes,
	.ftruncate_fn = davix_ftruncate,
	.fallocate_fn = davix_fallocate,
	.lock_fn = davix_lock,
	.filesystem_sharemode_fn = davix_filesystem_sharemode,
	.fcntl_fn = davix_fcntl,
	.realpath_fn = davix_realpath,
	.file_id_create_fn = davix_file_id_create,
	.fs_file_id_fn = davix_fs_file_id,
	.get_real_filename_at_fn = davix_get_real_filename_at,

	.fgetxattr_fn = davix_fgetxattr,
	.flistxattr_fn = davix_flistxattr,
	.fremovexattr_fn = davix_fremovexattr,
	.fsetxattr_fn = davix_fsetxattr,

	.fget_nt_acl_fn = davix_fget_nt_acl,
	.fset_nt_acl_fn = davix_fset_nt_acl,
};

NTSTATUS samba_init_module(TALLOC_CTX *ctx);
NTSTATUS samba_init_module(TALLOC_CTX *ctx)
{
	(void)ctx;
	return smb_register_vfs(SMB_VFS_INTERFACE_VERSION, "davix", &davix_fns);
}

NTSTATUS vfs_davix_init(TALLOC_CTX *ctx);
NTSTATUS vfs_davix_init(TALLOC_CTX *ctx)
{
	return samba_init_module(ctx);
}
