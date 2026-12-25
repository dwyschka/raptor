/*
 * rptz.c -- move the vendor's pan motor from the command line or over HTTP
 *
 *   rptz left | right | stop | rotate
 *   rptz -s                    GET /ptz?cmd=left&password=...
 *
 * Stateless either way: see the header comment in rptz.h for why it holds
 * no motor state and is not a /dev/motor driver. Server mode turns each
 * request into exactly the message one command-line run would send.
 *
 * Fire-and-forget by construction. ctrl answers with dispatch message
 * 0x5004 addressed to module 7 -- that is agora, not us -- so there is no
 * result code to wait for and this never pretends otherwise. What the
 * camera actually did is visible in ctrl's own log, and whether it refused
 * (another lock holder, camera disabled, a motor action already running)
 * shows up there too.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "rss_common.h"

#include "rptz.h"

static const char *usage_text =
	"Usage: rptz [-c config] [-f|-C] [-i] [-n] <left|right|stop|rotate>\n"
	"       rptz [-c config] [-n] -s\n"
	"\n"
	"  left / right   one step, size from [ptz] coarse\n"
	"  stop           stop and release ctrl's PTZ lock\n"
	"  rotate         the vendor's rotate-camera action\n"
	"\n"
	"  -c <file>      config file (default: " RSS_CONFIG_PATH ")\n"
	"  -f             force a fine step this once (ctrl_type 0)\n"
	"  -C             force a coarse step this once (ctrl_type 1)\n"
	"  -i             invert left/right this once\n"
	"  -n             dry run: print the message, send nothing\n"
	"  -s             server: GET /ptz?cmd=<verb>&password=<[ptz] password>\n"
	"                 on [ptz] http_port (default 8081); needs a password\n"
	"\n"
	"Needs [ptz] enabled = true. Which side is 'left' was never checked\n"
	"on hardware -- if it turns the wrong way, set [ptz] invert = true.\n";

static void load_settings(rss_config_t *cfg, rptz_settings_t *s)
{
	rptz_settings_defaults(s);

	s->enabled = rss_config_get_bool(cfg, "ptz", "enabled", s->enabled);
	s->dispatch = rss_config_get_int(cfg, "ptz", "dispatch", s->dispatch);
	s->msg_id = rss_config_get_int(cfg, "ptz", "msg_id", s->msg_id);
	s->src = rss_config_get_int(cfg, "ptz", "src", s->src);
	s->user_id = rss_config_get_int(cfg, "ptz", "user_id", s->user_id);
	s->coarse = rss_config_get_bool(cfg, "ptz", "coarse", s->coarse);
	s->invert = rss_config_get_bool(cfg, "ptz", "invert", s->invert);
	s->http_port = rss_config_get_int(cfg, "ptz", "http_port", s->http_port);
}

/*
 * The password separately, because it can fail: one that does not fit is
 * refused rather than truncated, or a prefix of the configured password
 * would be the one that works.
 */
static int load_password(rss_config_t *cfg, rptz_settings_t *s)
{
	const char *pw = rss_config_get_str(cfg, "ptz", "password", "");

	if (!pw)
		pw = "";
	if (strlen(pw) >= sizeof(s->password)) {
		fprintf(stderr, "rptz: [ptz] password is longer than %zu characters\n",
			sizeof(s->password) - 1);
		return -1;
	}
	memcpy(s->password, pw, strlen(pw) + 1);
	return 0;
}

/* ================================================================
 * Server mode
 * ================================================================ */

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void write_all(int fd, const char *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = write(fd, buf, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return; /* client gone or send timeout: nothing to do */
		buf += n;
		len -= (size_t)n;
	}
}

/*
 * Read the request head: up to the blank line, at most RPTZ_HTTP_REQ_MAX
 * bytes, bounded in time by SO_RCVTIMEO. Returns the length read; a head
 * that never completes is handed over as-is and rejected by the parser.
 */
static size_t read_head(int fd, char *buf, size_t cap)
{
	size_t len = 0;

	while (len < cap) {
		ssize_t n = read(fd, buf + len, cap - len);

		if (n < 0 && errno == EINTR && !g_stop)
			continue;
		if (n <= 0)
			break;
		len += (size_t)n;
		if (memmem(buf, len, "\r\n\r\n", 4) || memmem(buf, len, "\n\n", 2))
			break;
	}
	return len;
}

static void serve_one(int fd, const struct sockaddr_in *peer, const rptz_settings_t *s,
		      bool dry_run)
{
	static char req[RPTZ_HTTP_REQ_MAX];
	char head[256], ip[INET_ADDRSTRLEN] = "?";
	rptz_http_result_t res;
	size_t len;
	int n, rc = 0;
	struct timeval tv = {.tv_sec = 2, .tv_usec = 0};

	/* One slow or silent client must not hold the only listener. */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	inet_ntop(AF_INET, &peer->sin_addr, ip, sizeof(ip));

	len = read_head(fd, req, sizeof(req));
	if (len == 0)
		return;
	rptz_http_handle(req, len, s, &res);

	if (res.send && !dry_run) {
		rc = rpd_ptz_send((uint16_t)s->dispatch, (uint16_t)s->msg_id, (uint16_t)s->src,
				  &res.cmd);
		if (rc != 0) {
			res.status = 503;
			snprintf(res.body, sizeof(res.body),
				 "{\"ok\":false,\"error\":\"send to /msg_dispatch_%d failed: %s\"}",
				 s->dispatch, strerror(-rc));
		}
	}

	/* Never the request line itself: it carries the password. */
	printf("rptz: %s -> %d%s%s%s\n", ip, res.status, res.send ? " " : "",
	       res.send ? rptz_verb_name(res.verb) : "", res.send && dry_run ? " (dry run)" : "");
	fflush(stdout);

	/*
	 * CORS open on purpose: the UI that drives this is served from
	 * somewhere else (Home Assistant, the localkit panel), and the
	 * password is the guard, not the origin.
	 */
	n = snprintf(head, sizeof(head),
		     "HTTP/1.1 %d %s\r\n"
		     "Content-Type: application/json\r\n"
		     "Content-Length: %zu\r\n"
		     "Access-Control-Allow-Origin: *\r\n"
		     "Cache-Control: no-store\r\n"
		     "%s"
		     "Connection: close\r\n\r\n",
		     res.status, rptz_http_reason(res.status), strlen(res.body),
		     res.status == 405 ? "Allow: GET\r\n" : "");
	write_all(fd, head, (size_t)n);
	write_all(fd, res.body, strlen(res.body));
}

static int serve(const rptz_settings_t *s, bool dry_run)
{
	struct sockaddr_in addr;
	struct sigaction sa;
	int lfd, one = 1;

	/* No SA_RESTART: a signal has to break accept() so we can leave. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		fprintf(stderr, "rptz: socket: %s\n", strerror(errno));
		return 1;
	}
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_ANY);
	addr.sin_port = htons((uint16_t)s->http_port);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 4) != 0) {
		fprintf(stderr, "rptz: cannot listen on port %d: %s\n", s->http_port,
			strerror(errno));
		close(lfd);
		return 1;
	}
	printf("rptz: listening on :%d%s -- GET /ptz?cmd=left|right|stop|rotate&password=...\n",
	       s->http_port, dry_run ? " (dry run, nothing is sent)" : "");
	fflush(stdout);

	/*
	 * One connection at a time, on purpose: requests are tiny, and
	 * serialising them means two UI clicks can never interleave their
	 * messages to ctrl.
	 */
	while (!g_stop) {
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int fd = accept(lfd, (struct sockaddr *)&peer, &plen);

		if (fd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			fprintf(stderr, "rptz: accept: %s\n", strerror(errno));
			sleep(1); /* e.g. EMFILE: do not spin */
			continue;
		}
		serve_one(fd, &peer, s, dry_run);
		close(fd);
	}
	close(lfd);
	printf("rptz: stopped\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *config_path = RSS_CONFIG_PATH;
	bool dry_run = false, force_fine = false, force_coarse = false, flip = false;
	bool server = false;
	rptz_settings_t s;
	rptz_verb_t verb;
	rpd_ptz_cmd_t cmd;
	rss_config_t *cfg;
	char err[256] = "";
	uint8_t wire[RPD_PTZ_WIRE_LEN];
	int i, rc;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-c") && i + 1 < argc) {
			config_path = argv[++i];
		} else if (!strcmp(argv[i], "-n")) {
			dry_run = true;
		} else if (!strcmp(argv[i], "-f")) {
			force_fine = true;
		} else if (!strcmp(argv[i], "-C")) {
			force_coarse = true;
		} else if (!strcmp(argv[i], "-i")) {
			flip = true;
		} else if (!strcmp(argv[i], "-s")) {
			server = true;
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			fputs(usage_text, stdout);
			return 0;
		} else {
			break;
		}
	}

	if (server) {
		/* Per-run overrides would silently apply to every request
		 * for the life of the process; the config is the place. */
		if (i != argc || force_fine || force_coarse || flip) {
			fputs(usage_text, stderr);
			return 2;
		}
		cfg = rss_config_load(config_path);
		if (!cfg) {
			fprintf(stderr, "rptz: cannot read %s\n", config_path);
			return 1;
		}
		load_settings(cfg, &s);
		rc = load_password(cfg, &s);
		rss_config_free(cfg);
		if (rc != 0)
			return 1;
		/* Refuse up front what every request would refuse anyway, so
		 * a misconfiguration is one line at start, not a 503 per click. */
		if (!s.enabled) {
			fprintf(stderr, "rptz: [ptz] enabled is not true -- not serving\n");
			return 1;
		}
		if (!s.password[0]) {
			fprintf(stderr, "rptz: [ptz] password is empty -- an open motor endpoint "
					"is not served\n");
			return 1;
		}
		if (rptz_settings_check(&s, err, sizeof(err)) != 0) {
			fprintf(stderr, "rptz: %s\n", err);
			return 1;
		}
		return serve(&s, dry_run);
	}

	if (i != argc - 1) {
		fputs(usage_text, stderr);
		return 2;
	}
	verb = rptz_verb_parse(argv[i]);
	if (verb == RPTZ_VERB_UNKNOWN) {
		fprintf(stderr, "rptz: unknown command '%s'\n\n", argv[i]);
		fputs(usage_text, stderr);
		return 2;
	}
	if (force_fine && force_coarse) {
		fprintf(stderr, "rptz: -f and -C are mutually exclusive\n");
		return 2;
	}

	cfg = rss_config_load(config_path);
	if (!cfg) {
		fprintf(stderr, "rptz: cannot read %s\n", config_path);
		return 1;
	}
	load_settings(cfg, &s);
	rss_config_free(cfg);

	if (force_fine)
		s.coarse = false;
	if (force_coarse)
		s.coarse = true;
	if (flip)
		s.invert = !s.invert;

	if (rptz_resolve(verb, &s, &cmd, err, sizeof(err)) != 0) {
		fprintf(stderr, "rptz: %s\n", err);
		return 1;
	}

	rpd_ptz_encode(wire, &cmd);
	printf("rptz %s: msg 0x%x -> module %d (src %d), "
	       "ctrl_type=%d dir=%+d user_id=%d\n",
	       rptz_verb_name(verb), (unsigned)s.msg_id, s.dispatch, s.src, cmd.ctrl_type, cmd.dir,
	       cmd.user_id);

	if (dry_run) {
		printf("rptz: dry run, nothing sent. payload:");
		for (i = 0; i < RPD_PTZ_WIRE_LEN; i++)
			printf(" %02x", wire[i]);
		printf("\n");
		return 0;
	}

	/* Before the send, so a terminal and a log file both show the line
	 * that says what was attempted ahead of whatever went wrong. */
	fflush(stdout);

	rc = rpd_ptz_send((uint16_t)s.dispatch, (uint16_t)s.msg_id, (uint16_t)s.src, &cmd);
	if (rc != 0) {
		/*
		 * Two causes worth naming, because the errno alone sends people
		 * looking in the wrong place: ctrl is not running (so nobody
		 * created the queue), or the queue had to be created here and
		 * the kernel's fs/mqueue limits are below libbase's 128x544.
		 */
		fprintf(stderr,
			"rptz: send failed: %s\n"
			"rptz: /msg_dispatch_%d is ctrl's queue -- is the vendor app running? "
			"(EINVAL here usually means fs/mqueue/msg_max is below 128)\n",
			strerror(-rc), s.dispatch);
		return 1;
	}
	return 0;
}
