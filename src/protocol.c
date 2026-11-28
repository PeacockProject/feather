/*
 * protocol.c — length-prefixed TOML messages for ftr-agent and
 * peacock-install.
 *
 * The framing is deliberately boring: 4-byte big-endian length, then the
 * TOML body. TOML is already vendored for manifests and repo indexes, so
 * using it here adds no new dependency.
 */

#define _POSIX_C_SOURCE 200809L

#include "protocol.h"

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vendor/toml.h"

/* ---------------------------------------------------------------- *
 * Growable string buffer
 * ---------------------------------------------------------------- */

struct sbuf {
	char *buf;
	size_t len;
	size_t cap;
};

static int sbuf_reserve(struct sbuf *b, size_t extra)
{
	size_t need = b->len + extra + 1;
	size_t ncap;
	char *p;

	if (need <= b->cap) {
		return 0;
	}
	ncap = b->cap ? b->cap : 128;
	while (ncap < need) {
		if (ncap > (size_t)-1 / 2) {
			return -1;
		}
		ncap *= 2;
	}
	p = realloc(b->buf, ncap);
	if (!p) {
		return -1;
	}
	b->buf = p;
	b->cap = ncap;
	return 0;
}

static int sbuf_addn(struct sbuf *b, const char *s, size_t n)
{
	if (sbuf_reserve(b, n) != 0) {
		return -1;
	}
	memcpy(b->buf + b->len, s, n);
	b->len += n;
	b->buf[b->len] = '\0';
	return 0;
}

static int sbuf_adds(struct sbuf *b, const char *s)
{
	return sbuf_addn(b, s, strlen(s));
}

static int sbuf_addf(struct sbuf *b, const char *fmt, ...)
{
	va_list ap;
	va_list ap2;
	int n;

	va_start(ap, fmt);
	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0) {
		va_end(ap2);
		return -1;
	}
	if (sbuf_reserve(b, (size_t)n) != 0) {
		va_end(ap2);
		return -1;
	}
	(void)vsnprintf(b->buf + b->len, b->cap - b->len, fmt, ap2);
	va_end(ap2);
	b->len += (size_t)n;
	return 0;
}

/* Append a TOML basic string, including the surrounding quotes. */
static int sbuf_add_escaped(struct sbuf *b, const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	if (sbuf_addn(b, "\"", 1) != 0) {
		return -1;
	}
	for (; *p; p++) {
		switch (*p) {
		case '"':
			if (sbuf_adds(b, "\\\"") != 0) return -1;
			break;
		case '\\':
			if (sbuf_adds(b, "\\\\") != 0) return -1;
			break;
		case '\b':
			if (sbuf_adds(b, "\\b") != 0) return -1;
			break;
		case '\t':
			if (sbuf_adds(b, "\\t") != 0) return -1;
			break;
		case '\n':
			if (sbuf_adds(b, "\\n") != 0) return -1;
			break;
		case '\f':
			if (sbuf_adds(b, "\\f") != 0) return -1;
			break;
		case '\r':
			if (sbuf_adds(b, "\\r") != 0) return -1;
			break;
		default:
			if (*p < 0x20) {
				if (sbuf_addf(b, "\\u%04x", *p) != 0) {
					return -1;
				}
			} else {
				if (sbuf_addn(b, (const char *)p, 1) != 0) {
					return -1;
				}
			}
			break;
		}
	}
	return sbuf_addn(b, "\"", 1);
}

/* ---------------------------------------------------------------- *
 * Framing
 * ---------------------------------------------------------------- */

static int read_full(int fd, void *buf, size_t n)
{
	unsigned char *p = buf;
	size_t done = 0;

	while (done < n) {
		ssize_t r = read(fd, p + done, n - done);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (r == 0) {
			return -1;
		}
		done += (size_t)r;
	}
	return 0;
}

static int write_full(int fd, const void *buf, size_t n)
{
	const unsigned char *p = buf;
	size_t done = 0;

	while (done < n) {
		ssize_t r = write(fd, p + done, n - done);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (r == 0) {
			return -1;
		}
		done += (size_t)r;
	}
	return 0;
}

static int proto_send_max(int fd, const char *buf, size_t len, size_t max)
{
	unsigned char hdr[4];

	if (len == 0 || len > max) {
		errno = EINVAL;
		return -1;
	}
	hdr[0] = (unsigned char)((len >> 24) & 0xff);
	hdr[1] = (unsigned char)((len >> 16) & 0xff);
	hdr[2] = (unsigned char)((len >> 8) & 0xff);
	hdr[3] = (unsigned char)(len & 0xff);
	if (write_full(fd, hdr, sizeof hdr) != 0) {
		return -1;
	}
	return write_full(fd, buf, len);
}

static int proto_recv_max(int fd, char **out, size_t max)
{
	unsigned char hdr[4];
	uint32_t len;
	char *buf;

	*out = NULL;
	if (read_full(fd, hdr, sizeof hdr) != 0) {
		return -1;
	}
	len = ((uint32_t)hdr[0] << 24) |
	      ((uint32_t)hdr[1] << 16) |
	      ((uint32_t)hdr[2] << 8) |
	      (uint32_t)hdr[3];
	if (len == 0 || (size_t)len > max) {
		errno = EPROTO;
		return -1;
	}
	buf = malloc((size_t)len + 1);
	if (!buf) {
		return -1;
	}
	if (read_full(fd, buf, (size_t)len) != 0) {
		free(buf);
		return -1;
	}
	buf[len] = '\0';
	*out = buf;
	return 0;
}

int ftr_proto_send(int fd, const char *buf, size_t len)
{
	return proto_send_max(fd, buf, len, FTR_PROTO_MAX_MSG);
}

int ftr_proto_recv(int fd, char **out)
{
	return proto_recv_max(fd, out, FTR_PROTO_MAX_MSG);
}

int ftr_proto_send_response(int fd, const char *buf, size_t len)
{
	return proto_send_max(fd, buf, len, FTR_PROTO_MAX_RESPONSE);
}

int ftr_proto_recv_response(int fd, char **out)
{
	return proto_recv_max(fd, out, FTR_PROTO_MAX_RESPONSE);
}

/* ---------------------------------------------------------------- *
 * Requests
 * ---------------------------------------------------------------- */

int ftr_proto_build_request(const char *verb, char **args, size_t n_args,
                            char **out)
{
	struct sbuf b = {0};
	size_t i;

	*out = NULL;
	if (!verb || n_args > FTR_PROTO_MAX_ARGS) {
		return -1;
	}
	if (sbuf_adds(&b, "verb = ") != 0 ||
	    sbuf_add_escaped(&b, verb) != 0 ||
	    sbuf_adds(&b, "\nargs = [") != 0) {
		free(b.buf);
		return -1;
	}
	for (i = 0; i < n_args; i++) {
		if (i > 0 && sbuf_adds(&b, ", ") != 0) {
			free(b.buf);
			return -1;
		}
		if (sbuf_add_escaped(&b, args[i]) != 0) {
			free(b.buf);
			return -1;
		}
	}
	if (sbuf_adds(&b, "]\n") != 0) {
		free(b.buf);
		return -1;
	}
	*out = b.buf;
	return 0;
}

void ftr_proto_free_args(char **args, size_t n_args)
{
	size_t i;

	if (!args) {
		return;
	}
	for (i = 0; i < n_args; i++) {
		free(args[i]);
	}
	free(args);
}

int ftr_proto_parse_request(const char *buf, char **verb,
                            char ***args, size_t *n_args,
                            char *errbuf, size_t errbufsz)
{
	char *copy;
	toml_table_t *root;
	toml_datum_t dverb = {0};
	toml_array_t *arr;
	char **out_args = NULL;
	size_t out_n = 0;
	int i;

	*verb = NULL;
	*args = NULL;
	*n_args = 0;

	copy = strdup(buf);
	if (!copy) {
		snprintf(errbuf, errbufsz, "out of memory");
		return -1;
	}
	root = toml_parse(copy, errbuf, (int)errbufsz);
	free(copy);
	if (!root) {
		return -1;
	}

	dverb = toml_string_in(root, "verb");
	if (!dverb.ok || !dverb.u.s || !dverb.u.s[0]) {
		free(dverb.u.s);
		toml_free(root);
		snprintf(errbuf, errbufsz, "missing or empty 'verb'");
		return -1;
	}

	arr = toml_array_in(root, "args");
	if (arr) {
		int n = toml_array_nelem(arr);
		if (n < 0 || (size_t)n > FTR_PROTO_MAX_ARGS) {
			free(dverb.u.s);
			toml_free(root);
			snprintf(errbuf, errbufsz, "too many arguments");
			return -1;
		}
		if (n > 0) {
			out_args = calloc((size_t)n, sizeof(*out_args));
			if (!out_args) {
				free(dverb.u.s);
				toml_free(root);
				snprintf(errbuf, errbufsz, "out of memory");
				return -1;
			}
		}
		for (i = 0; i < n; i++) {
			toml_datum_t da = {0};
			da = toml_string_at(arr, i);
			if (!da.ok || !da.u.s) {
				free(da.u.s);
				ftr_proto_free_args(out_args, out_n);
				free(dverb.u.s);
				toml_free(root);
				snprintf(errbuf, errbufsz,
				         "argument %d is not a string", i);
				return -1;
			}
			out_args[out_n++] = da.u.s;
		}
	}

	toml_free(root);
	*verb = dverb.u.s;
	*args = out_args;
	*n_args = out_n;
	return 0;
}

/* ---------------------------------------------------------------- *
 * Responses
 * ---------------------------------------------------------------- */

int ftr_proto_build_response(int ok, const char *output, const char *error,
                             char **out)
{
	struct sbuf b = {0};

	*out = NULL;
	if (sbuf_addf(&b, "ok = %s\n", ok ? "true" : "false") != 0) {
		free(b.buf);
		return -1;
	}
	if (output && *output) {
		if (sbuf_adds(&b, "output = ") != 0 ||
		    sbuf_add_escaped(&b, output) != 0 ||
		    sbuf_adds(&b, "\n") != 0) {
			free(b.buf);
			return -1;
		}
	}
	if (error && *error) {
		if (sbuf_adds(&b, "error = ") != 0 ||
		    sbuf_add_escaped(&b, error) != 0 ||
		    sbuf_adds(&b, "\n") != 0) {
			free(b.buf);
			return -1;
		}
	}
	*out = b.buf;
	return 0;
}

int ftr_proto_parse_response(const char *buf, int *ok,
                             char **output, char **error,
                             char *errbuf, size_t errbufsz)
{
	char *copy;
	toml_table_t *root;
	toml_datum_t dok = {0};
	toml_datum_t dout = {0};
	toml_datum_t derr = {0};

	*ok = 0;
	*output = NULL;
	*error = NULL;

	copy = strdup(buf);
	if (!copy) {
		snprintf(errbuf, errbufsz, "out of memory");
		return -1;
	}
	root = toml_parse(copy, errbuf, (int)errbufsz);
	free(copy);
	if (!root) {
		return -1;
	}

	dok = toml_bool_in(root, "ok");
	if (!dok.ok) {
		toml_free(root);
		snprintf(errbuf, errbufsz, "missing 'ok'");
		return -1;
	}
	dout = toml_string_in(root, "output");
	derr = toml_string_in(root, "error");

	*ok = dok.u.b ? 1 : 0;
	if (dout.ok) {
		*output = dout.u.s;
	} else {
		free(dout.u.s);
	}
	if (derr.ok) {
		*error = derr.u.s;
	} else {
		free(derr.u.s);
	}
	toml_free(root);
	return 0;
}
