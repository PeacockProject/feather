/*
 * client.c — peacock-install, the unprivileged L2 client for ftr-agent.
 *
 * It speaks the same length-prefixed TOML protocol as the agent and has
 * no package-manager logic of its own. The agent validates the verb,
 * arguments, and permissions.
 */

#define _POSIX_C_SOURCE 200809L

#include "protocol.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define CLIENT_SOCKET "/run/peacock/ftr.sock"

static void usage(FILE *out)
{
	fprintf(out, "Usage: peacock-install <command> [args]\n");
	fprintf(out, "\n");
	fprintf(out, "Manage base-layer (L1) feather packages from inside a flavor.\n");
	fprintf(out, "\n");
	fprintf(out, "Commands:\n");
	fprintf(out, "  list                 list installed base packages\n");
	fprintf(out, "  sync                 refresh repository metadata\n");
	fprintf(out, "  info <package>       show package metadata\n");
	fprintf(out, "  install <package>... install one or more packages\n");
	fprintf(out, "  remove <package>...  remove installed packages\n");
	fprintf(out, "  upgrade [package]    upgrade all or one installed package\n");
	fprintf(out, "\n");
	fprintf(out, "Run 'sync' after connecting to the network and before installing\n");
	fprintf(out, "a package that is not in the last synced index.\n");
	fprintf(out, "\n");
	fprintf(out, "The daemon must be running (started by peacock-init on L1).\n");
}

static const char *env_or(const char *name, const char *fallback)
{
	const char *v = getenv(name);

	return (v && *v) ? v : fallback;
}

int main(int argc, char **argv)
{
	const char *socket_path = env_or("FTR_AGENT_SOCKET", CLIENT_SOCKET);
	const char *verb;
	char **args;
	size_t n_args;
	struct sockaddr_un addr;
	struct timeval tv;
	char *req = NULL;
	char *resp = NULL;
	char *output = NULL;
	char *error = NULL;
	char errbuf[256];
	int ok = 0;
	int fd;
	int rc;

	if (argc < 2) {
		usage(stderr);
		return 2;
	}
	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
		usage(stdout);
		return 0;
	}

	verb = argv[1];
	args = &argv[2];
	n_args = (size_t)(argc - 2);
	if (n_args > FTR_PROTO_MAX_ARGS) {
		fprintf(stderr, "peacock-install: too many arguments\n");
		return 2;
	}

	signal(SIGPIPE, SIG_IGN);

	fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		fprintf(stderr, "peacock-install: socket: %s\n", strerror(errno));
		return 1;
	}
	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	if (strlen(socket_path) >= sizeof addr.sun_path) {
		fprintf(stderr, "peacock-install: socket path too long\n");
		close(fd);
		return 1;
	}
	strcpy(addr.sun_path, socket_path);

	if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
		fprintf(stderr,
		        "peacock-install: cannot connect to %s: %s\n"
		        "(is ftr-agent running on the base?)\n",
		        socket_path, strerror(errno));
		close(fd);
		return 1;
	}

	tv.tv_sec = 15 * 60;
	tv.tv_usec = 0;
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

	if (ftr_proto_build_request(verb, args, n_args, &req) != 0 || !req) {
		fprintf(stderr, "peacock-install: could not build request\n");
		close(fd);
		return 1;
	}
	if (ftr_proto_send(fd, req, strlen(req)) != 0) {
		fprintf(stderr, "peacock-install: send: %s\n", strerror(errno));
		free(req);
		close(fd);
		return 1;
	}
	free(req);

	if (ftr_proto_recv_response(fd, &resp) != 0) {
		fprintf(stderr, "peacock-install: receive: %s\n",
		        strerror(errno));
		close(fd);
		return 1;
	}
	close(fd);

	if (ftr_proto_parse_response(resp, &ok, &output, &error,
	                             errbuf, sizeof errbuf) != 0) {
		fprintf(stderr, "peacock-install: bad response: %s\n", errbuf);
		free(resp);
		return 1;
	}
	free(resp);

	if (!ok) {
		/* ftr's stderr carries the real diagnostic (signature failure,
		 * missing dependency, ...). Print it before the summary line so
		 * the user sees why the request failed. */
		if (output && *output) {
			size_t n = strlen(output);
			fputs(output, stderr);
			if (output[n - 1] != '\n') {
				fputc('\n', stderr);
			}
		}
		fprintf(stderr, "peacock-install: %s\n",
		        (error && *error) ? error : "request failed");
		rc = 1;
	} else {
		if (output && *output) {
			size_t n = strlen(output);
			fputs(output, stdout);
			if (output[n - 1] != '\n') {
				fputc('\n', stdout);
			}
		}
		rc = 0;
	}

	free(output);
	free(error);
	return rc;
}
