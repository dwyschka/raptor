/*
 * rptz.h -- RPTZ (Raptor Pan/Tilt/Zoom client) settings and verb mapping
 *
 * One camera in this family can move: the Petkit Purobot Ultra (T6) has a
 * pan motor. It is not raptor's motor and this is not a driver -- the
 * vendor's `ctrl` daemon owns it, including the ADC end-stop detection
 * that keeps the mechanism from being driven into its limit. RPTZ sends
 * ctrl the same dispatch message its own Agora client sends and gets all
 * of that for free. See raptor_memory.md section 10 for how the message
 * was pinned, and rpd.h for the wire format.
 *
 * Deliberately stateless and NOT a /dev/motor driver:
 *
 *   - There is no state to hold. ctrl tracks the position and owns the
 *     lock; anything here would only duplicate both and get them wrong.
 *     Server mode (rptz -s, a small HTTP listener for a UI) keeps to
 *     that: each request becomes one dispatch message, exactly what one
 *     command-line run sends, and nothing is remembered in between.
 *   - Driving /dev/motor directly (ioctl 0..7, see pktool's
 *     pk_motor_ctrl_test) skips the end-stop logic, which lives in ctrl
 *     and not in the kernel module. That is a mechanical risk, not a
 *     style preference.
 *
 * This header holds the parts with no I/O in them, so the verb mapping
 * and the range checks are unit-tested rather than tried on a motor.
 */

#ifndef RPTZ_H
#define RPTZ_H

#include <stdbool.h>
#include <stddef.h>

#include "rpd.h"

#define RPTZ_HTTP_PORT_DEFAULT 8081
#define RPTZ_PASSWORD_MAX      64   /* including the NUL */
#define RPTZ_HTTP_REQ_MAX      2048 /* request head; anything longer is refused */

/* ================================================================
 * Settings -- the [ptz] section, plus the per-run overrides
 * ================================================================ */

typedef struct {
	/*
	 * Default false, and no flag overrides it. A device without a pan
	 * motor must not be pokeable by a typo, and the only honest place
	 * to say "this device has one" is its raptor.conf.
	 */
	bool enabled;

	/* Who to talk to. Defaults are the values read off the T6; they are
	 * configurable because a later firmware may renumber them, not
	 * because anyone should guess. */
	int dispatch; /* vendor dispatch module that owns the motor */
	int msg_id;   /* the message its handler is registered on    */
	int src;      /* source module we send as                    */

	/*
	 * ctrl treats this as a lock holder: it remembers the first
	 * non-zero id it sees and rejects every other one until the lock is
	 * released by a stop. 0 means "claim the free lock", which is what
	 * we want -- and it also means the vendor app can take the motor
	 * away from us simply by moving it first.
	 */
	int user_id;

	bool coarse; /* true = 500-step moves, false = 70-step moves */

	/*
	 * Which sign of `dir` is physically left is NOT established -- it
	 * was never tried on hardware, and the vendor has its own
	 * ptz_X_inverse parameter, so even the firmware does not treat it
	 * as fixed. `left` sends -1 unless this is set. Flip it once on the
	 * device and the names are right from then on.
	 */
	bool invert;

	/*
	 * Server mode (rptz -s): the TCP port it listens on, and the password
	 * every request must carry as ?password=. An empty password is not
	 * "no authentication" -- the server refuses to start, because an
	 * open motor endpoint lets anyone on the LAN turn the camera away.
	 */
	int http_port;
	char password[RPTZ_PASSWORD_MAX];
} rptz_settings_t;

/* The defaults, so both the loader and the tests start from one place. */
void rptz_settings_defaults(rptz_settings_t *s);

/* Range-check settings on their own. Returns 0, or -1 with a reason. */
int rptz_settings_check(const rptz_settings_t *s, char *err, size_t err_size);

/* ================================================================
 * Verbs
 * ================================================================ */

typedef enum {
	RPTZ_VERB_UNKNOWN = -1,
	RPTZ_VERB_LEFT = 0,
	RPTZ_VERB_RIGHT,
	RPTZ_VERB_STOP,
	RPTZ_VERB_ROTATE,
} rptz_verb_t;

rptz_verb_t rptz_verb_parse(const char *word);
const char *rptz_verb_name(rptz_verb_t verb);

/*
 * Turn a verb plus settings into the payload ctrl reads. Pure: no
 * config, no socket, no motor. Returns 0, or -1 with a reason in err --
 * which is also the path a disabled [ptz] takes, so the refusal is
 * testable.
 */
int rptz_resolve(rptz_verb_t verb, const rptz_settings_t *s, rpd_ptz_cmd_t *out, char *err,
		 size_t err_size);

/* ================================================================
 * Server mode -- GET /ptz?cmd=<verb>&password=<password>
 * ================================================================ */

/*
 * The answer to one request, decided without touching a socket or the
 * queue. `send` is set only for an authenticated, well-formed request
 * whose verb resolved; the caller then sends `cmd` and nothing else.
 * `body` is the complete JSON body, already terminated.
 */
typedef struct {
	int status;	 /* HTTP status code */
	bool send;	 /* true: send `cmd` to ctrl */
	rptz_verb_t verb;
	rpd_ptz_cmd_t cmd;
	char body[384];
} rptz_http_result_t;

/*
 * Decide what one request head gets. `req` need not be NUL-terminated;
 * `len` bytes of it are looked at. Pure: the tests drive it with byte
 * strings. A wrong or missing password and a disabled [ptz] both end
 * with send = false.
 */
void rptz_http_handle(const char *req, size_t len, const rptz_settings_t *s,
		      rptz_http_result_t *out);

/* Reason phrase for the status codes rptz_http_handle produces. */
const char *rptz_http_reason(int status);

#endif /* RPTZ_H */
