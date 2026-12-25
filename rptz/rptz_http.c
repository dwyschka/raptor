/*
 * rptz_http.c -- what one HTTP request to `rptz -s` gets, with no I/O
 *
 *   GET /ptz?cmd=left&password=<[ptz] password>
 *
 * The listener in rptz.c reads the request head and writes whatever this
 * file decides; everything that can be wrong about a request is decided
 * here, where test_rpd.c can feed it byte strings.
 *
 * Deliberately small. Only GET, only /ptz, only the two parameters --
 * there is nothing else to route, and every extra branch of an HTTP parser
 * is one more thing a LAN client can send to a process that moves a motor.
 * Anything unexpected is refused, not interpreted.
 *
 * The password travels in the query string because that is what a plain
 * UI link or fetch() can do without a login dialog. That makes it visible
 * to anything that logs URLs on the way, so rptz.c never logs the query.
 * It is a LAN guard against "someone clicked around", not a secret that
 * survives an attacker on the wire.
 */

#include <stdio.h>
#include <string.h>

#include "rptz.h"

/* Room for one decoded parameter value; longer ones are refused. */
#define VAL_MAX 128

const char *rptz_http_reason(int status)
{
	switch (status) {
	case 200:
		return "OK";
	case 400:
		return "Bad Request";
	case 403:
		return "Forbidden";
	case 404:
		return "Not Found";
	case 405:
		return "Method Not Allowed";
	case 503:
		return "Service Unavailable";
	default:
		return "Error";
	}
}

/* JSON body {"ok":false,"error":"<msg>"}; msg is escaped, never trusted. */
static void set_error(rptz_http_result_t *out, int status, const char *msg)
{
	size_t n;
	const char *p;

	out->status = status;
	out->send = false;
	n = (size_t)snprintf(out->body, sizeof(out->body), "{\"ok\":false,\"error\":\"");
	for (p = msg; *p && n + 8 < sizeof(out->body); p++) {
		unsigned char c = (unsigned char)*p;

		if (c == '"' || c == '\\') {
			out->body[n++] = '\\';
			out->body[n++] = (char)c;
		} else if (c < 0x20) {
			out->body[n++] = ' ';
		} else {
			out->body[n++] = (char)c;
		}
	}
	snprintf(out->body + n, sizeof(out->body) - n, "\"}");
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/*
 * Percent-decode [src, src+len) into dst. Returns 0, or -1 on a malformed
 * escape, an encoded NUL, or a value that does not fit -- all refused
 * rather than truncated, because a truncated password that happens to
 * match would be a bypass.
 */
static int url_decode(const char *src, size_t len, char *dst, size_t dst_size)
{
	size_t i, n = 0;

	for (i = 0; i < len; i++) {
		char c = src[i];

		if (c == '%') {
			int hi, lo;

			if (i + 2 >= len)
				return -1;
			hi = hexval(src[i + 1]);
			lo = hexval(src[i + 2]);
			if (hi < 0 || lo < 0)
				return -1;
			c = (char)(hi << 4 | lo);
			if (c == '\0')
				return -1;
			i += 2;
		} else if (c == '+') {
			c = ' ';
		}
		if (n + 1 >= dst_size)
			return -1;
		dst[n++] = c;
	}
	dst[n] = '\0';
	return 0;
}

/*
 * Find `name` in the query [q, q+qlen) and decode its value into dst.
 * Returns 1 found, 0 absent, -1 malformed or present twice. Twice is an
 * error so that "which one wins" never has to be answered.
 */
static int query_get(const char *q, size_t qlen, const char *name, char *dst, size_t dst_size)
{
	size_t name_len = strlen(name);
	const char *p = q, *end = q + qlen;
	int found = 0;

	while (p < end) {
		const char *amp = memchr(p, '&', (size_t)(end - p));
		const char *pair_end = amp ? amp : end;
		const char *eq = memchr(p, '=', (size_t)(pair_end - p));
		size_t key_len = (size_t)((eq ? eq : pair_end) - p);

		if (key_len == name_len && memcmp(p, name, name_len) == 0) {
			if (found)
				return -1;
			found = 1;
			if (!eq) {
				dst[0] = '\0';
			} else if (url_decode(eq + 1, (size_t)(pair_end - eq - 1), dst, dst_size) !=
				   0) {
				return -1;
			}
		}
		p = amp ? amp + 1 : end;
	}
	return found;
}

/*
 * Compare without an early exit, so the response time does not tell a
 * guesser how many leading characters were right. The length still
 * leaks; for a LAN guard that is accepted.
 */
static bool password_ok(const char *given, const char *want)
{
	size_t lg = strlen(given), lw = strlen(want), i;
	unsigned char diff = (unsigned char)(lg != lw);

	for (i = 0; i < lg; i++)
		diff |= (unsigned char)(given[i] ^ want[i % (lw ? lw : 1)]);
	return diff == 0 && lw > 0;
}

void rptz_http_handle(const char *req, size_t len, const rptz_settings_t *s,
		      rptz_http_result_t *out)
{
	const char *line_end, *sp1, *sp2, *target, *qmark, *query;
	size_t target_len, path_len, query_len;
	char cmd_word[VAL_MAX], pass[VAL_MAX], err[256];
	int rc;

	memset(out, 0, sizeof(*out));
	out->verb = RPTZ_VERB_UNKNOWN;

	if (len > RPTZ_HTTP_REQ_MAX)
		len = RPTZ_HTTP_REQ_MAX;

	/* Request line: METHOD SP target SP HTTP/x.y CRLF */
	line_end = memchr(req, '\n', len);
	if (!line_end) {
		set_error(out, 400, "no request line");
		return;
	}
	sp1 = memchr(req, ' ', (size_t)(line_end - req));
	if (!sp1) {
		set_error(out, 400, "malformed request line");
		return;
	}
	target = sp1 + 1;
	sp2 = memchr(target, ' ', (size_t)(line_end - target));
	if (!sp2 || sp2 == target ||
	    (size_t)(line_end - sp2) < 9 || memcmp(sp2 + 1, "HTTP/1.", 7) != 0) {
		set_error(out, 400, "malformed request line");
		return;
	}
	if ((size_t)(sp1 - req) != 3 || memcmp(req, "GET", 3) != 0) {
		set_error(out, 405, "only GET is supported");
		return;
	}

	target_len = (size_t)(sp2 - target);
	qmark = memchr(target, '?', target_len);
	path_len = qmark ? (size_t)(qmark - target) : target_len;
	if (path_len != 4 || memcmp(target, "/ptz", 4) != 0) {
		set_error(out, 404, "not found -- use GET /ptz?cmd=left|right|stop|rotate&password=...");
		return;
	}
	query = qmark ? qmark + 1 : target + target_len;
	query_len = qmark ? target_len - path_len - 1 : 0;

	/* Authenticate before looking at anything else the client sent. */
	rc = query_get(query, query_len, "password", pass, sizeof(pass));
	if (rc != 1 || !password_ok(pass, s->password)) {
		set_error(out, 403, rc < 0 ? "malformed password parameter" : "wrong or missing password");
		return;
	}

	rc = query_get(query, query_len, "cmd", cmd_word, sizeof(cmd_word));
	if (rc != 1) {
		set_error(out, 400,
			  rc < 0 ? "malformed cmd parameter" : "missing cmd -- left, right, stop or rotate");
		return;
	}
	out->verb = rptz_verb_parse(cmd_word);
	if (out->verb == RPTZ_VERB_UNKNOWN) {
		set_error(out, 400, "unknown cmd -- left, right, stop or rotate");
		return;
	}

	if (rptz_resolve(out->verb, s, &out->cmd, err, sizeof(err)) != 0) {
		/* [ptz] disabled or out of range: the server should not have
		 * started, but if the settings say no, the answer is no. */
		set_error(out, 503, err);
		return;
	}

	out->status = 200;
	out->send = true;
	/* "sent", not "moved": ctrl answers agora, not us -- see rptz.c. */
	snprintf(out->body, sizeof(out->body),
		 "{\"ok\":true,\"sent\":true,\"cmd\":\"%s\",\"ctrl_type\":%d,\"dir\":%d}",
		 rptz_verb_name(out->verb), out->cmd.ctrl_type, out->cmd.dir);
}
