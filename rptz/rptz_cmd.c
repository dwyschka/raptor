/*
 * rptz_cmd.c -- verb mapping and range checks, with no I/O in them
 *
 * Everything here is pure on purpose. The interesting content of this
 * tool is two reverse-engineered mappings -- which ctrl_type means which
 * step size, and which sign of `dir` goes which way -- and neither can be
 * verified by compiling. Keeping them in a function that takes a struct
 * and fills a struct is what makes them assertions in test_rpd.c instead
 * of something you find out by watching a camera turn the wrong way.
 */

#include <stdio.h>
#include <string.h>

#include "rptz.h"

void rptz_settings_defaults(rptz_settings_t *s)
{
	memset(s, 0, sizeof(*s));
	s->enabled = false; /* the one default that matters */
	s->dispatch = RPD_DISPATCH_CTRL;
	s->msg_id = RPD_MSG_PTZ_CTRL;
	s->src = RPD_SRC_AGORA;
	s->user_id = 0;
	s->coarse = true;
	s->invert = false;
	s->http_port = RPTZ_HTTP_PORT_DEFAULT;
	s->password[0] = '\0'; /* none: server mode refuses to start */
}

int rptz_settings_check(const rptz_settings_t *s, char *err, size_t err_size)
{
	/*
	 * The dispatch range is libbase's, not ours: its dispatch_send_msg
	 * tests `dst - 1u < 0x14` and silently does nothing outside that.
	 * A module id of 0 or 21 would therefore look like a successful
	 * send and move nothing, so it is refused here instead.
	 */
	if (s->dispatch < 1 || s->dispatch > 20) {
		snprintf(err, err_size,
			 "[ptz] dispatch = %d is outside libbase's module range 1..20; "
			 "ctrl is 2 on every firmware seen so far",
			 s->dispatch);
		return -1;
	}
	if (s->msg_id < 1 || s->msg_id > 0xffff) {
		snprintf(err, err_size, "[ptz] msg_id = %d does not fit a uint16", s->msg_id);
		return -1;
	}
	if (s->src < 0 || s->src > 0xffff) {
		snprintf(err, err_size, "[ptz] src = %d does not fit a uint16", s->src);
		return -1;
	}
	if (s->http_port < 1 || s->http_port > 65535) {
		snprintf(err, err_size, "[ptz] http_port = %d is not a TCP port", s->http_port);
		return -1;
	}
	return 0;
}

rptz_verb_t rptz_verb_parse(const char *word)
{
	if (!word || !*word)
		return RPTZ_VERB_UNKNOWN;
	if (!strcmp(word, "left"))
		return RPTZ_VERB_LEFT;
	if (!strcmp(word, "right"))
		return RPTZ_VERB_RIGHT;
	if (!strcmp(word, "stop"))
		return RPTZ_VERB_STOP;
	if (!strcmp(word, "rotate"))
		return RPTZ_VERB_ROTATE;
	return RPTZ_VERB_UNKNOWN;
}

const char *rptz_verb_name(rptz_verb_t verb)
{
	switch (verb) {
	case RPTZ_VERB_LEFT:
		return "left";
	case RPTZ_VERB_RIGHT:
		return "right";
	case RPTZ_VERB_STOP:
		return "stop";
	case RPTZ_VERB_ROTATE:
		return "rotate";
	default:
		return "?";
	}
}

int rptz_resolve(rptz_verb_t verb, const rptz_settings_t *s, rpd_ptz_cmd_t *out, char *err,
		 size_t err_size)
{
	int step_type;

	memset(out, 0, sizeof(*out));

	if (!s->enabled) {
		snprintf(err, err_size,
			 "[ptz] enabled is not true -- this device is not configured to have a "
			 "pan motor, and nothing was sent");
		return -1;
	}
	if (rptz_settings_check(s, err, err_size) != 0)
		return -1;

	step_type = s->coarse ? RPD_PTZ_COARSE : RPD_PTZ_FINE;
	out->user_id = s->user_id;

	switch (verb) {
	case RPTZ_VERB_LEFT:
		out->ctrl_type = step_type;
		out->dir = s->invert ? RPD_PTZ_DIR_POS : RPD_PTZ_DIR_NEG;
		return 0;
	case RPTZ_VERB_RIGHT:
		out->ctrl_type = step_type;
		out->dir = s->invert ? RPD_PTZ_DIR_NEG : RPD_PTZ_DIR_POS;
		return 0;
	case RPTZ_VERB_STOP:
		/*
		 * dir == 0 is what ctrl keys the stop path off; ctrl_type is
		 * still read first (a mode that demands ROTATE answers 3), so
		 * it carries the configured step type rather than a constant
		 * nobody chose.
		 */
		out->ctrl_type = step_type;
		out->dir = RPD_PTZ_DIR_STOP;
		return 0;
	case RPTZ_VERB_ROTATE:
		/* pk_motor_turn_rotaring_camera() ignores dir entirely. */
		out->ctrl_type = RPD_PTZ_ROTATE;
		out->dir = RPD_PTZ_DIR_STOP;
		return 0;
	default:
		snprintf(err, err_size, "unknown command -- try left, right, stop or rotate");
		return -1;
	}
}
