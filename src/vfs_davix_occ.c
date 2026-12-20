/*
 * Nextcloud occ mint + POSIX shm token cache for vfs_davix.
 * Copyright (C) Thorben Jändling 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "vfs_davix.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <ctype.h>

#define SHM_NAME "/vfs-davix-tokens"
#define SHM_MAGIC 0x44565831u /* DVX1 */
#define SHM_SLOTS 256

struct davix_token_slot {
	char userid[DAVIX_TOKEN_CACHE_USER_MAX];
	char token[DAVIX_TOKEN_CACHE_SECRET_MAX];
	uint32_t in_use;
};

struct davix_token_shm {
	uint32_t magic;
	pthread_mutex_t lock;
	struct davix_token_slot slot[SHM_SLOTS];
};

static struct davix_token_shm *g_shm;

bool davix_occ_is_auth_error(int davix_status)
{
	return davix_status == DAVIX_STATUS_AUTHENTICATION_ERROR ||
	       davix_status == DAVIX_STATUS_LOGIN_PASSWORD_ERROR;
}

static void wipe(char *p, size_t n)
{
	if (p == NULL) {
		return;
	}
#ifdef __STDC_LIB_EXT1__
	memset_s(p, n, 0, n);
#else
	explicit_bzero(p, n);
#endif
}

static int shm_map(void)
{
	int fd;
	struct davix_token_shm *m;
	pthread_mutexattr_t attr;
	int created = 0;

	if (g_shm != NULL) {
		return 0;
	}

	fd = shm_open(SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd >= 0) {
		created = 1;
	} else if (errno == EEXIST) {
		fd = shm_open(SHM_NAME, O_RDWR, 0600);
	}
	if (fd < 0) {
		return -errno;
	}

	if (created) {
		if (ftruncate(fd, (off_t)sizeof(struct davix_token_shm)) != 0) {
			int e = -errno;
			close(fd);
			shm_unlink(SHM_NAME);
			return e;
		}
	}

	m = mmap(NULL, sizeof(*m), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (m == MAP_FAILED) {
		return -errno;
	}

	if (created) {
		memset(m, 0, sizeof(*m));
		m->magic = SHM_MAGIC;
		if (pthread_mutexattr_init(&attr) != 0 ||
		    pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) != 0 ||
		    pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) != 0 ||
		    pthread_mutex_init(&m->lock, &attr) != 0) {
			munmap(m, sizeof(*m));
			shm_unlink(SHM_NAME);
			return -ENOMEM;
		}
		pthread_mutexattr_destroy(&attr);
	} else if (m->magic != SHM_MAGIC) {
		munmap(m, sizeof(*m));
		return -EINVAL;
	}

	g_shm = m;
	return 0;
}

static int lock_shm(void)
{
	int rc;

	rc = shm_map();
	if (rc != 0) {
		return rc;
	}
	rc = pthread_mutex_lock(&g_shm->lock);
	if (rc == EOWNERDEAD) {
		pthread_mutex_consistent(&g_shm->lock);
		return 0;
	}
	return rc == 0 ? 0 : -rc;
}

static void unlock_shm(void)
{
	if (g_shm != NULL) {
		pthread_mutex_unlock(&g_shm->lock);
	}
}

int davix_token_cache_lookup(const char *userid, char *token_out, size_t n)
{
	int rc;
	unsigned i;

	if (userid == NULL || token_out == NULL || n == 0) {
		return -EINVAL;
	}
	rc = lock_shm();
	if (rc != 0) {
		return rc;
	}
	for (i = 0; i < SHM_SLOTS; i++) {
		if (g_shm->slot[i].in_use &&
		    strcmp(g_shm->slot[i].userid, userid) == 0) {
			snprintf(token_out, n, "%s", g_shm->slot[i].token);
			unlock_shm();
			return 0;
		}
	}
	unlock_shm();
	return -ENOENT;
}

int davix_token_cache_store(const char *userid, const char *token)
{
	int rc;
	unsigned i;
	int empty = -1;

	if (userid == NULL || token == NULL) {
		return -EINVAL;
	}
	if (strlen(userid) >= DAVIX_TOKEN_CACHE_USER_MAX ||
	    strlen(token) >= DAVIX_TOKEN_CACHE_SECRET_MAX) {
		return -ENAMETOOLONG;
	}
	rc = lock_shm();
	if (rc != 0) {
		return rc;
	}
	for (i = 0; i < SHM_SLOTS; i++) {
		if (g_shm->slot[i].in_use &&
		    strcmp(g_shm->slot[i].userid, userid) == 0) {
			wipe(g_shm->slot[i].token, sizeof(g_shm->slot[i].token));
			snprintf(g_shm->slot[i].token,
				 sizeof(g_shm->slot[i].token), "%s", token);
			unlock_shm();
			return 0;
		}
		if (!g_shm->slot[i].in_use && empty < 0) {
			empty = (int)i;
		}
	}
	if (empty < 0) {
		unlock_shm();
		return -ENOSPC;
	}
	snprintf(g_shm->slot[empty].userid,
		 sizeof(g_shm->slot[empty].userid), "%s", userid);
	snprintf(g_shm->slot[empty].token,
		 sizeof(g_shm->slot[empty].token), "%s", token);
	g_shm->slot[empty].in_use = 1;
	unlock_shm();
	return 0;
}

void davix_token_cache_invalidate(const char *userid)
{
	unsigned i;

	if (userid == NULL || lock_shm() != 0) {
		return;
	}
	for (i = 0; i < SHM_SLOTS; i++) {
		if (g_shm->slot[i].in_use &&
		    strcmp(g_shm->slot[i].userid, userid) == 0) {
			wipe(g_shm->slot[i].token, sizeof(g_shm->slot[i].token));
			g_shm->slot[i].userid[0] = '\0';
			g_shm->slot[i].in_use = 0;
		}
	}
	unlock_shm();
}

struct occ_buf {
	char *p;
	size_t n;
	size_t i;
};

static void occ_buf_append(struct occ_buf *b, const char *s, size_t len)
{
	if (b->i + len >= b->n) {
		len = b->n - b->i - 1;
	}
	if (len == 0) {
		return;
	}
	memcpy(b->p + b->i, s, len);
	b->i += len;
	b->p[b->i] = '\0';
}

enum davix_occ_op {
	DAVIX_OCC_LIST,
	DAVIX_OCC_DELETE,
	DAVIX_OCC_ADD
};

static int charset_ok(const char *s, int allow_at, size_t maxn)
{
	size_t n;

	if (s == NULL || s[0] == '\0') {
		return 0;
	}
	for (n = 0; s[n] != '\0'; n++) {
		unsigned char c = (unsigned char)s[n];
		if (isalnum(c) || c == '.' || c == '_' || c == '-') {
			continue;
		}
		if (allow_at && c == '@') {
			continue;
		}
		return 0;
	}
	return n < maxn;
}

static int userid_ok(const char *s)
{
	return charset_ok(s, 0, DAVIX_TOKEN_CACHE_USER_MAX);
}

static int token_name_ok(const char *s)
{
	return charset_ok(s, 1, DAVIX_OCC_TOKEN_NAME_MAX);
}

static int token_id_ok(const char *s)
{
	return charset_ok(s, 0, 32);
}

static int json_get_int(const char *json, const char *key, int *outv)
{
	char pat[64];
	const char *p;
	char *end;
	long v;

	if (json == NULL || key == NULL || outv == NULL) {
		return -1;
	}
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(json, pat);
	if (p == NULL) {
		return -1;
	}
	p += strlen(pat);
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p != ':') {
		return -1;
	}
	p++;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	v = strtol(p, &end, 10);
	if (end == p) {
		return -1;
	}
	*outv = (int)v;
	return 0;
}

static int json_get_string(const char *json, const char *key,
			   char *dst, size_t n)
{
	char pat[64];
	const char *p;
	size_t i = 0;

	if (json == NULL || key == NULL || dst == NULL || n == 0) {
		return -1;
	}
	dst[0] = '\0';
	snprintf(pat, sizeof(pat), "\"%s\"", key);
	p = strstr(json, pat);
	if (p == NULL) {
		return -1;
	}
	p += strlen(pat);
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p != ':') {
		return -1;
	}
	p++;
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	if (*p != '"') {
		return -1;
	}
	p++;
	while (*p != '\0' && *p != '"') {
		unsigned char c;
		if (*p == '\\' && p[1] != '\0') {
			p++;
			switch (*p) {
			case 'n':
				c = '\n';
				break;
			case 'r':
				c = '\r';
				break;
			case 't':
				c = '\t';
				break;
			case '"':
			case '\\':
			case '/':
				c = (unsigned char)*p;
				break;
			case 'u':
				c = '?';
				if (p[1] && p[2] && p[3] && p[4]) {
					p += 4;
				}
				break;
			default:
				c = (unsigned char)*p;
				break;
			}
			p++;
		} else {
			c = (unsigned char)*p++;
		}
		if (i + 1 < n) {
			dst[i++] = (char)c;
		}
	}
	dst[i] = '\0';
	return *p == '"' ? 0 : -1;
}

static int occ_run_exec(const struct davix_occ_opts *opts, char *const argv[],
			char *out, size_t outsz, char *err, size_t errsz)
{
	int outp[2] = { -1, -1 };
	int errp[2] = { -1, -1 };
	pid_t pid;
	int status = 0;
	int rc = 0;
	struct occ_buf ob = { out, outsz, 0 };
	struct occ_buf eb = { err, errsz, 0 };
	time_t deadline;
	int timeout = opts && opts->timeout_sec > 0 ? opts->timeout_sec : 15;

	if (out && outsz) {
		out[0] = '\0';
	}
	if (err && errsz) {
		err[0] = '\0';
	}
	if (pipe(outp) != 0 || pipe(errp) != 0) {
		rc = -errno;
		goto done;
	}

	pid = fork();
	if (pid < 0) {
		rc = -errno;
		goto done;
	}
	if (pid == 0) {
		int infd;
		uid_t uid;
		gid_t gid;

		infd = open("/dev/null", O_RDONLY);
		if (infd >= 0) {
			dup2(infd, STDIN_FILENO);
			close(infd);
		}
		dup2(outp[1], STDOUT_FILENO);
		dup2(errp[1], STDERR_FILENO);
		close(outp[0]);
		close(outp[1]);
		close(errp[0]);
		close(errp[1]);
		setenv("NC_PASS", "", 1);

		if (opts && opts->occ_user && opts->occ_user[0] &&
		    geteuid() == 0) {
			struct passwd *pw = getpwnam(opts->occ_user);
			if (pw != NULL) {
				uid = pw->pw_uid;
				gid = pw->pw_gid;
				if (setgid(gid) != 0 || setuid(uid) != 0) {
					_exit(127);
				}
			}
		}

		execvp(argv[0], argv);
		_exit(127);
	}

	close(outp[1]);
	outp[1] = -1;
	close(errp[1]);
	errp[1] = -1;

	{
		int flags;
		flags = fcntl(outp[0], F_GETFL, 0);
		fcntl(outp[0], F_SETFL, flags | O_NONBLOCK);
		flags = fcntl(errp[0], F_GETFL, 0);
		fcntl(errp[0], F_SETFL, flags | O_NONBLOCK);
	}

	deadline = time(NULL) + timeout;
	for (;;) {
		char tmp[1024];
		ssize_t n;
		int w;
		pid_t wp;

		n = read(outp[0], tmp, sizeof(tmp));
		if (n > 0) {
			occ_buf_append(&ob, tmp, (size_t)n);
		}
		n = read(errp[0], tmp, sizeof(tmp));
		if (n > 0) {
			occ_buf_append(&eb, tmp, (size_t)n);
		}

		wp = waitpid(pid, &status, WNOHANG);
		if (wp == pid) {
			/* drain */
			while ((n = read(outp[0], tmp, sizeof(tmp))) > 0) {
				occ_buf_append(&ob, tmp, (size_t)n);
			}
			while ((n = read(errp[0], tmp, sizeof(tmp))) > 0) {
				occ_buf_append(&eb, tmp, (size_t)n);
			}
			break;
		}
		if (time(NULL) >= deadline) {
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
			rc = -ETIMEDOUT;
			goto done;
		}
		w = 50;
		while (w-- > 0) {
			struct timespec ts = { 0, 10 * 1000 * 1000 };
			nanosleep(&ts, NULL);
		}
	}

	if (rc == 0) {
		if (WIFEXITED(status)) {
			rc = WEXITSTATUS(status) == 0 ? 0 : -EIO;
		} else {
			rc = -EIO;
		}
	}

done:
	if (outp[0] >= 0) {
		close(outp[0]);
	}
	if (outp[1] >= 0) {
		close(outp[1]);
	}
	if (errp[0] >= 0) {
		close(errp[0]);
	}
	if (errp[1] >= 0) {
		close(errp[1]);
	}
	return rc;
}

static int occ_fill_argv(const struct davix_occ_opts *opts,
			 enum davix_occ_op op,
			 const char *userid, const char *id, const char *name,
			 char *nameflag, size_t nameflag_sz,
			 char *argv[], size_t argv_n)
{
	const char *php;
	const char *occ;

	if (argv_n < 8) {
		return -EINVAL;
	}
	php = opts && opts->php && opts->php[0] ? opts->php : "php";
	occ = opts ? opts->occ : NULL;
	if (occ == NULL || occ[0] == '\0') {
		return -EINVAL;
	}
	argv[0] = (char *)php;
	argv[1] = (char *)occ;
	switch (op) {
	case DAVIX_OCC_LIST:
		argv[2] = "user:auth-tokens:list";
		argv[3] = "--output=json";
		argv[4] = (char *)userid;
		argv[5] = NULL;
		break;
	case DAVIX_OCC_DELETE:
		if (id == NULL || !token_id_ok(id)) {
			return -EINVAL;
		}
		argv[2] = "user:auth-tokens:delete";
		argv[3] = (char *)userid;
		argv[4] = (char *)id;
		argv[5] = NULL;
		break;
	case DAVIX_OCC_ADD:
		if (name == NULL || !token_name_ok(name)) {
			return -EINVAL;
		}
		snprintf(nameflag, nameflag_sz, "--name=%s", name);
		argv[2] = "user:auth-tokens:add";
		argv[3] = nameflag;
		argv[4] = "--no-interaction";
		argv[5] = (char *)userid;
		argv[6] = NULL;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int occ_format_req(enum davix_occ_op op, const char *userid,
			  const char *id, const char *name,
			  char *req, size_t reqsz)
{
	int n = -1;

	switch (op) {
	case DAVIX_OCC_LIST:
		n = snprintf(req, reqsz,
			     "{\"op\":\"token-list\",\"user\":\"%s\"}\n",
			     userid);
		break;
	case DAVIX_OCC_DELETE:
		if (id == NULL || !token_id_ok(id)) {
			return -EINVAL;
		}
		n = snprintf(req, reqsz,
			     "{\"op\":\"token-delete\",\"user\":\"%s\","
			     "\"id\":\"%s\"}\n",
			     userid, id);
		break;
	case DAVIX_OCC_ADD:
		if (name == NULL || !token_name_ok(name)) {
			return -EINVAL;
		}
		n = snprintf(req, reqsz,
			     "{\"op\":\"token-add\",\"user\":\"%s\","
			     "\"name\":\"%s\"}\n",
			     userid, name);
		break;
	default:
		return -EINVAL;
	}
	if (n < 0 || (size_t)n >= reqsz) {
		return -ENAMETOOLONG;
	}
	return 0;
}

static int occ_run_socket(const struct davix_occ_opts *opts,
			  enum davix_occ_op op,
			  const char *userid, const char *id, const char *name,
			  char *out, size_t outsz, char *err, size_t errsz)
{
	int fd = -1;
	int rc = 0;
	int tries = 0;
	int exit_code = 0;
	time_t deadline;
	int timeout;
	char req[512];
	char reply[16384];
	size_t got = 0;
	struct sockaddr_un addr;
	struct timeval tv;
	ssize_t n;
	const char *path;

	if (out && outsz) {
		out[0] = '\0';
	}
	if (err && errsz) {
		err[0] = '\0';
	}
	timeout = opts && opts->timeout_sec > 0 ? opts->timeout_sec : 15;
	deadline = time(NULL) + timeout;
	path = opts->socket;
	if (path == NULL || path[0] == '\0' ||
	    strlen(path) >= sizeof(addr.sun_path)) {
		return -EINVAL;
	}
	rc = occ_format_req(op, userid, id, name, req, sizeof(req));
	if (rc != 0) {
		return rc;
	}

	for (;;) {
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0) {
			return -errno;
		}
		memset(&addr, 0, sizeof(addr));
		addr.sun_family = AF_UNIX;
		snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
		if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
			break;
		}
		rc = -errno;
		close(fd);
		fd = -1;
		if (rc != -ECONNREFUSED && rc != -ENOENT) {
			return rc;
		}
		if (time(NULL) >= deadline || tries++ >= 10) {
			return rc == 0 ? -ETIMEDOUT : rc;
		}
		{
			struct timespec ts = { 0, 200 * 1000 * 1000 };
			nanosleep(&ts, NULL);
		}
	}

	{
		time_t left = deadline - time(NULL);
		if (left < 1) {
			left = 1;
		}
		tv.tv_sec = left;
		tv.tv_usec = 0;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	}

	{
		size_t off = 0;
		size_t len = strlen(req);
		while (off < len) {
			n = write(fd, req + off, len - off);
			if (n < 0) {
				if (errno == EINTR) {
					continue;
				}
				rc = -errno;
				goto done;
			}
			off += (size_t)n;
		}
	}
	if (shutdown(fd, SHUT_WR) != 0 && errno != ENOTCONN) {
		rc = -errno;
		goto done;
	}

	while (got + 1 < sizeof(reply)) {
		n = read(fd, reply + got, sizeof(reply) - 1 - got);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				rc = -ETIMEDOUT;
				goto done;
			}
			rc = -errno;
			goto done;
		}
		if (n == 0) {
			break;
		}
		got += (size_t)n;
		if (memchr(reply, '\n', got) != NULL) {
			break;
		}
	}
	reply[got] = '\0';
	if (got == 0) {
		rc = -EIO;
		goto done;
	}
	if (json_get_int(reply, "exit", &exit_code) != 0) {
		rc = -EINVAL;
		goto done;
	}
	if (json_get_string(reply, "out", out, outsz) != 0) {
		if (out && outsz) {
			out[0] = '\0';
		}
	}
	if (json_get_string(reply, "err", err, errsz) != 0) {
		if (err && errsz) {
			err[0] = '\0';
		}
	}
	rc = exit_code == 0 ? 0 : -EIO;

done:
	if (fd >= 0) {
		close(fd);
	}
	return rc;
}

static int occ_run(const struct davix_occ_opts *opts, enum davix_occ_op op,
		   const char *userid, const char *id, const char *name,
		   char *out, size_t outsz, char *err, size_t errsz)
{
	char *argv[8];
	char nameflag[DAVIX_OCC_TOKEN_NAME_MAX + 16];
	int rc;

	if (out && outsz) {
		out[0] = '\0';
	}
	if (err && errsz) {
		err[0] = '\0';
	}
	if (opts == NULL || userid == NULL || !userid_ok(userid)) {
		return -EINVAL;
	}
	if (opts->socket && opts->socket[0]) {
		return occ_run_socket(opts, op, userid, id, name,
				      out, outsz, err, errsz);
	}
	rc = occ_fill_argv(opts, op, userid, id, name, nameflag,
			   sizeof(nameflag), argv, 8);
	if (rc != 0) {
		return rc;
	}
	return occ_run_exec(opts, argv, out, outsz, err, errsz);
}

static int json_unescape_eq(const char *json, const char *want)
{
	/* Compare a JSON string value (already pointing at first char after ") */
	const char *j = json;
	const char *w = want;
	while (*w) {
		if (*j == '\\' && j[1] != '\0') {
			j++;
		}
		if (*j != *w) {
			return 0;
		}
		j++;
		w++;
	}
	return *j == '"';
}

static int json_collect_ids_named(const char *json, const char *name,
				  char ids[][32], int max_ids)
{
	int n = 0;
	const char *p = json;

	while (p && *p && n < max_ids) {
		const char *obj;
		const char *end;
		const char *np;
		const char *ip;
		char idbuf[32];

		obj = strchr(p, '{');
		if (obj == NULL) {
			break;
		}
		end = strchr(obj, '}');
		if (end == NULL) {
			break;
		}

		np = strstr(obj, "\"name\"");
		if (np == NULL || np > end) {
			p = end + 1;
			continue;
		}
		np = strchr(np + 6, '"');
		if (np == NULL || np > end) {
			p = end + 1;
			continue;
		}
		np++;
		if (!json_unescape_eq(np, name)) {
			p = end + 1;
			continue;
		}

		ip = strstr(obj, "\"id\"");
		if (ip == NULL || ip > end) {
			p = end + 1;
			continue;
		}
		ip += 4;
		while (*ip == ' ' || *ip == '\t' || *ip == ':') {
			ip++;
		}
		if (*ip == '"') {
			ip++;
		}
		{
			int i = 0;
			while (i < (int)sizeof(idbuf) - 1 &&
			       ((ip[i] >= '0' && ip[i] <= '9') ||
				(ip[i] >= 'A' && ip[i] <= 'Z') ||
				(ip[i] >= 'a' && ip[i] <= 'z') ||
				ip[i] == '-' || ip[i] == '_')) {
				idbuf[i] = ip[i];
				i++;
			}
			idbuf[i] = '\0';
			if (i > 0) {
				snprintf(ids[n], 32, "%s", idbuf);
				n++;
			}
		}
		p = end + 1;
	}
	return n;
}

static int parse_app_password(const char *stdout_text, char *token_out, size_t n)
{
	const char *p = strstr(stdout_text, "app password:");
	if (p == NULL) {
		p = strstr(stdout_text, "App password:");
	}
	if (p == NULL) {
		return -EINVAL;
	}
	p = strchr(p, ':');
	if (p == NULL) {
		return -EINVAL;
	}
	p++;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
		p++;
	}
	{
		size_t i = 0;
		while (p[i] && p[i] != '\n' && p[i] != '\r' && i + 1 < n) {
			token_out[i] = p[i];
			i++;
		}
		token_out[i] = '\0';
		while (i > 0 && (token_out[i - 1] == ' ' ||
				 token_out[i - 1] == '\t')) {
			token_out[--i] = '\0';
		}
		return i > 0 ? 0 : -EINVAL;
	}
}

static int user_missing(const char *err, const char *out)
{
	const char *blobs[2] = { err, out };
	int i;
	for (i = 0; i < 2; i++) {
		if (blobs[i] == NULL) {
			continue;
		}
		if (strcasestr(blobs[i], "user does not exist") ||
		    strcasestr(blobs[i], "unknown user") ||
		    strcasestr(blobs[i], "User unknown") ||
		    strcasestr(blobs[i], "Invalid user")) {
			return 1;
		}
	}
	return 0;
}

int davix_occ_token_for_user(const struct davix_occ_opts *opts,
			     const char *userid,
			     const char *token_name,
			     char *token_out,
			     size_t token_out_sz)
{
	char out[8192];
	char err[4096];
	char ids[32][32];
	int nid;
	int i;
	int rc;

	if (opts == NULL || userid == NULL || token_name == NULL ||
	    token_out == NULL || token_out_sz == 0) {
		return -EINVAL;
	}
	if (!userid_ok(userid) || !token_name_ok(token_name)) {
		return -EINVAL;
	}
	if (!(opts->socket && opts->socket[0]) &&
	    !(opts->occ && opts->occ[0])) {
		return -EINVAL;
	}

	rc = lock_shm();
	if (rc != 0) {
		return rc;
	}
	{
		unsigned s;
		for (s = 0; s < SHM_SLOTS; s++) {
			if (g_shm->slot[s].in_use &&
			    strcmp(g_shm->slot[s].userid, userid) == 0) {
				snprintf(token_out, token_out_sz, "%s",
					 g_shm->slot[s].token);
				unlock_shm();
				return 0;
			}
		}
	}
	/* Hold the process-shared lock across occ so two children do not
	 * both delete-and-add this Samba's token. */

	rc = occ_run(opts, DAVIX_OCC_LIST, userid, NULL, NULL,
		     out, sizeof(out), err, sizeof(err));
	if (user_missing(err, out)) {
		wipe(out, sizeof(out));
		unlock_shm();
		return -ENOENT;
	}
	if (rc != 0) {
		wipe(out, sizeof(out));
		unlock_shm();
		return rc;
	}

	nid = json_collect_ids_named(out, token_name, ids, 32);
	wipe(out, sizeof(out));

	for (i = 0; i < nid; i++) {
		(void)occ_run(opts, DAVIX_OCC_DELETE, userid, ids[i], NULL,
			      out, sizeof(out), err, sizeof(err));
		wipe(out, sizeof(out));
	}

	rc = occ_run(opts, DAVIX_OCC_ADD, userid, NULL, token_name,
		     out, sizeof(out), err, sizeof(err));
	if (user_missing(err, out)) {
		wipe(out, sizeof(out));
		unlock_shm();
		return -ENOENT;
	}
	if (rc != 0) {
		wipe(out, sizeof(out));
		unlock_shm();
		return rc;
	}
	rc = parse_app_password(out, token_out, token_out_sz);
	wipe(out, sizeof(out));
	if (rc != 0) {
		unlock_shm();
		return rc;
	}
	/* store while still holding the shm lock */
	{
		unsigned s;
		int empty = -1;
		if (strlen(userid) >= DAVIX_TOKEN_CACHE_USER_MAX ||
		    strlen(token_out) >= DAVIX_TOKEN_CACHE_SECRET_MAX) {
			unlock_shm();
			wipe(token_out, token_out_sz);
			return -ENAMETOOLONG;
		}
		for (s = 0; s < SHM_SLOTS; s++) {
			if (g_shm->slot[s].in_use &&
			    strcmp(g_shm->slot[s].userid, userid) == 0) {
				wipe(g_shm->slot[s].token,
				     sizeof(g_shm->slot[s].token));
				snprintf(g_shm->slot[s].token,
					 sizeof(g_shm->slot[s].token), "%s",
					 token_out);
				empty = -2;
				break;
			}
			if (!g_shm->slot[s].in_use && empty < 0) {
				empty = (int)s;
			}
		}
		if (empty == -1) {
			unlock_shm();
			wipe(token_out, token_out_sz);
			return -ENOSPC;
		}
		if (empty >= 0) {
			snprintf(g_shm->slot[empty].userid,
				 sizeof(g_shm->slot[empty].userid), "%s",
				 userid);
			snprintf(g_shm->slot[empty].token,
				 sizeof(g_shm->slot[empty].token), "%s",
				 token_out);
			g_shm->slot[empty].in_use = 1;
		}
	}
	unlock_shm();
	return 0;
}
