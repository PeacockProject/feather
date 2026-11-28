/*
 * protocol.h — the length-prefixed TOML protocol shared by ftr-agent and
 * peacock-install.
 *
 * A message is a 4-byte big-endian length followed by that many bytes of
 * TOML. Requests are:
 *
 *   verb = "install"
 *   args = ["foo", "bar"]
 *
 * Responses are:
 *
 *   ok = true
 *   output = "..."
 *
 * or:
 *
 *   ok = false
 *   error = "..."
 *
 * The protocol never carries shell commands or arbitrary paths. The agent
 * validates every verb and argument before it execs ftr.
 */

#ifndef FTR_PROTOCOL_H
#define FTR_PROTOCOL_H

#include <stddef.h>

/* Hard cap on a single request. Requests are tiny: a verb plus at most
 * FTR_PROTO_MAX_ARGS package names. */
#define FTR_PROTO_MAX_MSG (256 * 1024)

/* Hard cap on a single response. Responses may carry `ftr list` output for
 * a large package set or a verbose install, so they get a larger budget
 * than requests. */
#define FTR_PROTO_MAX_RESPONSE (4 * 1024 * 1024)

/* Hard cap on the number of package arguments in one request. */
#define FTR_PROTO_MAX_ARGS 64

/* Write one length-prefixed request. Returns 0 on success, -1 on error. */
int ftr_proto_send(int fd, const char *buf, size_t len);

/* Read one length-prefixed request into a freshly-malloc'd,
 * NUL-terminated buffer. Returns 0 on success, -1 on error (including an
 * oversized or zero-length frame). Caller frees. */
int ftr_proto_recv(int fd, char **out);

/* Response-direction variants, with FTR_PROTO_MAX_RESPONSE as the limit.
 * The agent sends with ftr_proto_send_response(); the client receives with
 * ftr_proto_recv_response(). */
int ftr_proto_send_response(int fd, const char *buf, size_t len);
int ftr_proto_recv_response(int fd, char **out);

/* Build a request TOML document. `args` may be NULL when n_args == 0.
 * Returns 0 on success; caller frees *out. */
int ftr_proto_build_request(const char *verb, char **args, size_t n_args,
                            char **out);

/* Parse a request TOML document. On success *verb and *args are
 * heap-owned; release with ftr_proto_free_args(). Returns 0 on success,
 * -1 on error with a diagnostic in errbuf. */
int ftr_proto_parse_request(const char *buf, char **verb,
                            char ***args, size_t *n_args,
                            char *errbuf, size_t errbufsz);

/* Build a response TOML document. `output` and `error` may be NULL.
 * Returns 0 on success; caller frees *out. */
int ftr_proto_build_response(int ok, const char *output, const char *error,
                             char **out);

/* Parse a response TOML document. On success *output and/or *error may be
 * heap-owned (NULL when absent). Returns 0 on success, -1 on error with a
 * diagnostic in errbuf. */
int ftr_proto_parse_response(const char *buf, int *ok,
                             char **output, char **error,
                             char *errbuf, size_t errbufsz);

/* Free the verb/args pair returned by ftr_proto_parse_request(). */
void ftr_proto_free_args(char **args, size_t n_args);

#endif /* FTR_PROTOCOL_H */
