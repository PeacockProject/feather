/*
 * agent.c — ftr-agent, the privileged L1 package broker.
 *
 * peacock-init starts this before entering the flavor. It listens on a
 * Unix socket, authenticates the peer via SO_PEERCRED (root or the
 * peacock-admin GID), and executes a fixed set of ftr verbs. It never
 * accepts a path, a shell command, or an arbitrary option.
 *
 * Standard profile: this is a UX/least-privilege layer. L2 root can
 * replace the socket or bypass the broker. Hardened profile: the same
 * interface becomes the mutation boundary once /peacock (or /run) is
 * locked down and credentials replace the mapped group.
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "protocol.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define AGENT_SOCKET     "/run/peacock/ftr.sock"
#define AGENT_AUDIT_LOG  "/var/log/peacock/audit.log"
#define AGENT_FTR        "/usr/bin/ftr"
#define AGENT_DB_ROOT    "/var/lib/feather"
/* The repo set, channels, and trusted keys come from this L1-owned file;
 * the agent never accepts a path, URL, or option from the peer. A
 * broker-side repo/channel/arch allowlist is a hardened-profile follow-up:
 * in the standard profile L2 root can bypass the broker anyway, and the
 * base config is already outside L2's writable mounts. */
#define AGENT_CONFIG     "/etc/feather/feather.conf"

/* peacock-admin is created with this GID in the base and in every flavor
 * account blueprint. Keep the two in sync. */
#define AGENT_ADMIN_GID  5000

/* Raw ftr output is TOML-escaped in the response, which can expand it.
 * Keep the raw cap well below FTR_PROTO_MAX_RESPONSE. */
#define AGENT_MAX_OUTPUT (512 * 1024)
#define AGENT_TRUNC_MARK "\n[output truncated]\n"
#define AGENT_CMD_TIMEOUT_MS (10 * 60 * 1000)

static volatile sig_atomic_t g_stop;
static int g_listen = -1;

static void agent_log(const char *fmt, ...)
{
	va_list ap;

	fputs("ftr-agent: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static const char *env_or(const char *name, const char *fallback)
{
	const char *v = getenv(name);

	return (v && *v) ? v : fallback;
}

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
	if (g_listen >= 0) {
		close(g_listen);
		g_listen = -1;
	}
}

static char *dirname_dup(const char *path)
{
	char *d = strdup(path);
	char *slash;

	if (!d) {
		return NULL;
	}
	slash = strrchr(d, '/');
	if (slash && slash != d) {
		*slash = '\0';
	} else if (slash == d) {
		d[1] = '\0';
	}
	return d;
}

static int ensure_parent(const char *path)
{
	char *dir = dirname_dup(path);
	int rc;

	if (!dir) {
		return -1;
	}
	rc = mkdir_p(dir, 0755);
	free(dir);
	return rc;
}

/* ---------------------------------------------------------------- *
 * Audit log
 * ---------------------------------------------------------------- */

static void audit(const struct ucred *cred, const char *verb,
                  char **args, size_t n_args, int ok, const char *error)
{
	const char *path = env_or("FTR_AGENT_AUDIT_LOG", AGENT_AUDIT_LOG);
	char ts[32];
	char clean[512];
	time_t now = time(NULL);
	struct tm tm;
	FILE *f;
	size_t i;

	if (!gmtime_r(&now, &tm)) {
		return;
	}
	strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &tm);

	clean[0] = '\0';
	if (error && *error) {
		size_t j;
		for (j = 0; error[j] && j + 1 < sizeof clean; j++) {
			clean[j] = (error[j] == '\n' || error[j] == '\r')
			           ? ' ' : error[j];
		}
		clean[j] = '\0';
	}

	if (ensure_parent(path) != 0) {
		return;
	}
	{
		int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
		if (fd < 0) {
			return;
		}
		(void)fchmod(fd, 0600);
		f = fdopen(fd, "a");
		if (!f) {
			close(fd);
			return;
		}
	}
	fprintf(f, "%s pid=%d uid=%u gid=%u verb=%s",
	        ts, (int)cred->pid, (unsigned)cred->uid,
	        (unsigned)cred->gid, verb ? verb : "?");
	for (i = 0; i < n_args; i++) {
		fprintf(f, " arg%d=%s", (int)i, args[i]);
	}
	fprintf(f, " ok=%d", ok ? 1 : 0);
	if (clean[0]) {
		fprintf(f, " error=%s", clean);
	}
	fputc('\n', f);
	fclose(f);
}

/* ---------------------------------------------------------------- *
 * Peer authentication
 * ---------------------------------------------------------------- */

/* Parse the Groups: line from /proc/<pid>/status. The line can be long,
 * so use getline() rather than a fixed buffer. */
static int peer_has_gid(pid_t pid, gid_t gid)
{
	char path[64];
	char *line = NULL;
	size_t cap = 0;
	FILE *f;
	int found = 0;

	if (snprintf(path, sizeof path, "/proc/%d/status", (int)pid) >=
	    (int)sizeof path) {
		return 0;
	}
	f = fopen(path, "r");
	if (!f) {
		return 0;
	}
	while (getline(&line, &cap, f) > 0) {
		char *p;
		if (strncmp(line, "Groups:", 7) != 0) {
			continue;
		}
		p = line + 7;
		while (*p) {
			char *end;
			unsigned long v;

			while (*p == ' ' || *p == '\t') {
				p++;
			}
			if (!*p || *p == '\n') {
				break;
			}
			v = strtoul(p, &end, 10);
			if (end == p) {
				break;
			}
			if ((gid_t)v == gid) {
				found = 1;
				break;
			}
			p = end;
		}
		break;
	}
	free(line);
	fclose(f);
	return found;
}

static int peer_allowed(const struct ucred *cred, char *errbuf,
                        size_t errbufsz)
{
	if (cred->uid == 0 || cred->uid == geteuid()) {
		return 1;
	}
	if (cred->gid == (gid_t)AGENT_ADMIN_GID ||
	    peer_has_gid(cred->pid, (gid_t)AGENT_ADMIN_GID)) {
		return 1;
	}
	snprintf(errbuf, errbufsz,
	         "permission denied: not a member of peacock-admin (gid %d)",
	         AGENT_ADMIN_GID);
	return 0;
}

/* ---------------------------------------------------------------- *
 * Argument validation
 * ---------------------------------------------------------------- */

static int valid_pkg_name(const char *s)
{
	size_t i;
	size_t n;

	if (!s) {
		return 0;
	}
	n = strlen(s);
	if (n == 0 || n > 128) {
		return 0;
	}
	if (s[0] == '-' || s[0] == '.') {
		return 0;
	}
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '.' || c == '_' || c == '+' ||
		      c == '-')) {
			return 0;
		}
	}
	/* A trailing .feather makes ftr treat the argument as a local
	 * archive path. The broker only accepts repo package names. */
	if (n >= 8 && strcmp(s + n - 8, ".feather") == 0) {
		return 0;
	}
	return 1;
}

/* ---------------------------------------------------------------- *
 * ftr execution
 * ---------------------------------------------------------------- */

struct outbuf {
	char *buf;
	size_t len;
	size_t cap;
	int truncated;
};

static int out_append(struct outbuf *o, const char *data, size_t n)
{
	/* Leave room for AGENT_TRUNC_MARK so the marker itself always fits. */
	if (o->len + n > AGENT_MAX_OUTPUT - (sizeof(AGENT_TRUNC_MARK) - 1)) {
		o->truncated = 1;
		return 0;
	}
	if (o->len + n + 1 > o->cap) {
		size_t ncap = o->cap ? o->cap : 4096;
		char *p;
		while (ncap < o->len + n + 1) {
			ncap *= 2;
		}
		p = realloc(o->buf, ncap);
		if (!p) {
			return -1;
		}
		o->buf = p;
		o->cap = ncap;
	}
	memcpy(o->buf + o->len, data, n);
	o->len += n;
	o->buf[o->len] = '\0';
	return 0;
}

static long long elapsed_ms(const struct timespec *start)
{
	struct timespec now;
	long long ms;

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
		return 0;
	}
	ms = (long long)(now.tv_sec - start->tv_sec) * 1000;
	ms += (now.tv_nsec - start->tv_nsec) / 1000000;
	return ms;
}

/* Run ftr with a fixed verb and validated arguments. Returns 0 when ftr
 * was executed (even if it failed), -1 on an agent-side error. */
static int run_ftr(const char *verb, char **args, size_t n_args,
                   char **output, char *errbuf, size_t errbufsz)
{
	const char *ftr = env_or("FTR_AGENT_FTR", AGENT_FTR);
	const char *db_root = env_or("FTR_AGENT_DB_ROOT", AGENT_DB_ROOT);
	const char *config = env_or("FTR_AGENT_CONFIG", AGENT_CONFIG);
	char *argv[2 + FTR_PROTO_MAX_ARGS + 1];
	char db_env[512];
	char cfg_env[512];
	char *envp[6];
	char chunk[4096];
	struct outbuf out = {0};
	struct timespec start;
	struct pollfd pfd;
	int pipefd[2];
	pid_t pid;
	int status = 0;
	int rc = 0;
	int timed_out = 0;
	size_t argc = 0;
	size_t i;

	*output = NULL;
	errbuf[0] = '\0';
	if (n_args > FTR_PROTO_MAX_ARGS) {
		snprintf(errbuf, errbufsz, "too many arguments");
		return -1;
	}
	argv[argc++] = (char *)ftr;
	argv[argc++] = (char *)verb;
	for (i = 0; i < n_args; i++) {
		argv[argc++] = args[i];
	}
	argv[argc] = NULL;

	if (snprintf(db_env, sizeof db_env, "FTR_DB_ROOT=%s", db_root) >=
	    (int)sizeof db_env ||
	    snprintf(cfg_env, sizeof cfg_env, "FTR_CONFIG=%s", config) >=
	    (int)sizeof cfg_env) {
		snprintf(errbuf, errbufsz, "path too long");
		return -1;
	}
	envp[0] = (char *)"PATH=/usr/sbin:/usr/bin:/sbin:/bin";
	envp[1] = db_env;
	envp[2] = cfg_env;
	envp[3] = (char *)"HOME=/root";
	envp[4] = (char *)"LANG=C";
	envp[5] = NULL;

	if (pipe2(pipefd, O_CLOEXEC) != 0) {
		snprintf(errbuf, errbufsz, "pipe: %s", strerror(errno));
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		snprintf(errbuf, errbufsz, "fork: %s", strerror(errno));
		return -1;
	}
	if (pid == 0) {
		close(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0 ||
		    dup2(pipefd[1], STDERR_FILENO) < 0) {
			_exit(126);
		}
		close(pipefd[1]);
		execve(ftr, argv, envp);
		_exit(127);
	}

	close(pipefd[1]);
	out.buf = malloc(1);
	if (!out.buf) {
		close(pipefd[0]);
		kill(pid, SIGKILL);
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
			/* retry */
		}
		snprintf(errbuf, errbufsz, "out of memory");
		return -1;
	}
	out.buf[0] = '\0';
	out.cap = 1;

	pfd.fd = pipefd[0];
	pfd.events = POLLIN;
	pfd.revents = 0;
	clock_gettime(CLOCK_MONOTONIC, &start);

	for (;;) {
		long long remain = AGENT_CMD_TIMEOUT_MS - elapsed_ms(&start);
		int pr;
		ssize_t n;

		if (remain <= 0) {
			timed_out = 1;
			break;
		}
		pr = poll(&pfd, 1, (int)remain);
		if (pr < 0) {
			if (errno == EINTR) {
				continue;
			}
			snprintf(errbuf, errbufsz, "poll: %s", strerror(errno));
			rc = -1;
			break;
		}
		if (pr == 0) {
			timed_out = 1;
			break;
		}
		n = read(pipefd[0], chunk, sizeof chunk);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			snprintf(errbuf, errbufsz, "read: %s", strerror(errno));
			rc = -1;
			break;
		}
		if (n == 0) {
			break;
		}
		if (out_append(&out, chunk, (size_t)n) != 0) {
			rc = -1;
			break;
		}
	}
	close(pipefd[0]);

	if (timed_out) {
		kill(pid, SIGKILL);
	}
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			break;
		}
	}

	if (timed_out) {
		snprintf(errbuf, errbufsz, "ftr %s timed out after %d seconds",
		         verb, AGENT_CMD_TIMEOUT_MS / 1000);
		free(out.buf);
		return -1;
	}
	if (rc != 0) {
		if (!errbuf[0]) {
			snprintf(errbuf, errbufsz, "out of memory");
		}
		free(out.buf);
		return -1;
	}
	if (out.truncated) {
		(void)out_append(&out, AGENT_TRUNC_MARK,
		                 sizeof(AGENT_TRUNC_MARK) - 1);
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		errbuf[0] = '\0';
		*output = out.buf;
		return 0;
	}
	if (WIFEXITED(status)) {
		snprintf(errbuf, errbufsz, "ftr %s exited with status %d",
		         verb, WEXITSTATUS(status));
	} else if (WIFSIGNALED(status)) {
		snprintf(errbuf, errbufsz, "ftr %s killed by signal %d",
		         verb, WTERMSIG(status));
	} else {
		snprintf(errbuf, errbufsz, "ftr %s failed", verb);
	}
	*output = out.buf;
	return 0;
}

/* ---------------------------------------------------------------- *
 * Request handling
 * ---------------------------------------------------------------- */

static void send_error(int fd, const char *msg)
{
	char *resp = NULL;

	if (ftr_proto_build_response(0, NULL, msg, &resp) == 0 && resp) {
		(void)ftr_proto_send_response(fd, resp, strlen(resp));
		free(resp);
	}
}

static void handle_client(int fd)
{
	struct ucred cred;
	socklen_t credlen = sizeof cred;
	char *req = NULL;
	char *verb = NULL;
	char **args = NULL;
	size_t n_args = 0;
	char errbuf[256];
	char *output = NULL;
	char *resp = NULL;
	int ok = 0;
	int rc = 0;
	size_t i;

	errbuf[0] = '\0';
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &credlen) != 0) {
		agent_log("SO_PEERCRED: %s", strerror(errno));
		return;
	}
	{
		struct timeval tv;
		tv.tv_sec = 10;
		tv.tv_usec = 0;
		(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	}

	if (!peer_allowed(&cred, errbuf, sizeof errbuf)) {
		agent_log("denied uid=%u gid=%u pid=%d: %s",
		          (unsigned)cred.uid, (unsigned)cred.gid,
		          (int)cred.pid, errbuf);
		send_error(fd, errbuf);
		audit(&cred, "auth", NULL, 0, 0, errbuf);
		return;
	}

	if (ftr_proto_recv(fd, &req) != 0) {
		send_error(fd, "malformed request");
		audit(&cred, "?", NULL, 0, 0, "malformed request");
		return;
	}
	if (ftr_proto_parse_request(req, &verb, &args, &n_args,
	                            errbuf, sizeof errbuf) != 0) {
		send_error(fd, errbuf);
		audit(&cred, "?", NULL, 0, 0, errbuf);
		free(req);
		return;
	}
	free(req);

	if (strcmp(verb, "list") == 0) {
		if (n_args != 0) {
			snprintf(errbuf, sizeof errbuf, "list takes no arguments");
			rc = -1;
		}
	} else if (strcmp(verb, "sync") == 0) {
		if (n_args != 0) {
			snprintf(errbuf, sizeof errbuf, "sync takes no arguments");
			rc = -1;
		}
	} else if (strcmp(verb, "info") == 0) {
		if (n_args != 1) {
			snprintf(errbuf, sizeof errbuf,
			         "info takes exactly one package name");
			rc = -1;
		}
	} else if (strcmp(verb, "install") == 0 ||
	           strcmp(verb, "remove") == 0) {
		if (n_args == 0) {
			snprintf(errbuf, sizeof errbuf,
			         "%s needs at least one package name", verb);
			rc = -1;
		}
	} else if (strcmp(verb, "upgrade") == 0) {
		if (n_args > 1) {
			snprintf(errbuf, sizeof errbuf,
			         "upgrade takes zero or one package name");
			rc = -1;
		}
	} else {
		snprintf(errbuf, sizeof errbuf, "unknown verb '%s'", verb);
		rc = -1;
	}
	for (i = 0; rc == 0 && i < n_args; i++) {
		if (!valid_pkg_name(args[i])) {
			snprintf(errbuf, sizeof errbuf,
			         "invalid package name '%s'", args[i]);
			rc = -1;
		}
	}

	if (rc == 0) {
		rc = run_ftr(verb, args, n_args, &output,
		             errbuf, sizeof errbuf);
	}
	if (rc == 0) {
		ok = (errbuf[0] == '\0');
	} else {
		ok = 0;
	}

	if (ftr_proto_build_response(ok, output, ok ? NULL : errbuf,
	                             &resp) != 0 || !resp) {
		agent_log("could not build response");
		free(output);
		free(verb);
		ftr_proto_free_args(args, n_args);
		return;
	}
	if (ftr_proto_send_response(fd, resp, strlen(resp)) != 0) {
		agent_log("send: %s", strerror(errno));
	}
	audit(&cred, verb, args, n_args, ok, ok ? NULL : errbuf);

	free(resp);
	free(output);
	free(verb);
	ftr_proto_free_args(args, n_args);
}

/* ---------------------------------------------------------------- *
 * main
 * ---------------------------------------------------------------- */

int main(void)
{
	const char *socket_path = env_or("FTR_AGENT_SOCKET", AGENT_SOCKET);
	struct sockaddr_un addr;
	struct sigaction sa;
	mode_t old_umask;
	int rc = 0;

	signal(SIGPIPE, SIG_IGN);
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	(void)sigaction(SIGTERM, &sa, NULL);
	(void)sigaction(SIGINT, &sa, NULL);

	if (ensure_parent(socket_path) != 0) {
		agent_log("cannot create %s: %s", socket_path, strerror(errno));
		return 1;
	}
	if (unlink(socket_path) != 0 && errno != ENOENT) {
		agent_log("cannot remove stale socket %s: %s",
		          socket_path, strerror(errno));
		return 1;
	}

	/* bind(2) applies the umask to the socket inode. Start private, then
	 * chmod to 0660 below. Set this after ensure_parent() so the socket
	 * directory keeps its 0755 traversal bits, and restore it afterwards:
	 * ftr inherits this mask and would otherwise install files 0600/0700. */
	old_umask = umask(0077);
	g_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (g_listen < 0) {
		agent_log("socket: %s", strerror(errno));
		return 1;
	}
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	if (strlen(socket_path) >= sizeof addr.sun_path) {
		agent_log("socket path too long: %s", socket_path);
		close(g_listen);
		g_listen = -1;
		return 1;
	}
	strcpy(addr.sun_path, socket_path);

	if (bind(g_listen, (struct sockaddr *)&addr, sizeof addr) != 0) {
		agent_log("bind %s: %s", socket_path, strerror(errno));
		close(g_listen);
		g_listen = -1;
		return 1;
	}
	if (geteuid() == 0 &&
	    chown(socket_path, 0, (gid_t)AGENT_ADMIN_GID) != 0) {
		agent_log("chown %s: %s", socket_path, strerror(errno));
	}
	if (chmod(socket_path, 0660) != 0) {
		agent_log("chmod %s: %s", socket_path, strerror(errno));
	}
	umask(old_umask);
	if (listen(g_listen, 16) != 0) {
		agent_log("listen: %s", strerror(errno));
		close(g_listen);
		g_listen = -1;
		unlink(socket_path);
		return 1;
	}

	agent_log("listening on %s (gid %d)", socket_path, AGENT_ADMIN_GID);
	while (!g_stop) {
		int cfd = accept4(g_listen, NULL, NULL, SOCK_CLOEXEC);
		if (cfd < 0) {
			if (g_stop || errno == EBADF) {
				break;
			}
			if (errno == EINTR) {
				continue;
			}
			agent_log("accept: %s", strerror(errno));
			continue;
		}
		handle_client(cfd);
		close(cfd);
	}

	if (g_listen >= 0) {
		close(g_listen);
		g_listen = -1;
	}
	unlink(socket_path);
	agent_log("stopped");
	return rc;
}
