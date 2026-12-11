/*
 * The OBS uplink's rules (CTD Relay API §12.3, docs/obs-uplink.md), in pure C so they are unit-tested on their own
 * (test/uplink): the "<channel> <payload>" framing, the control messages, the obs-websocket Hello and Identify rewrite
 * (OBS's challenge answered here, with a password that never leaves this computer), when to reconnect and when to stop.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UL_SUBPROTOCOL "ctd-obs-uplink.1"
#define UL_MAX_CONTROL (64 * 1024)          /* a control payload larger than this is a protocol error */
#define UL_MAX_FROM_RELAY (2 * 1024 * 1024) /* Relay sends at most 1 MB per frame; anything past 2 MB is wrong */
/* an OBS message larger than this closes its channel with 1009. Relay's limit (64 MiB) is on the whole uplink frame,
 * which adds "<channel> " (at most 10 bytes) to the message: past that Relay would close the uplink itself. */
#define UL_MAX_FROM_OBS (64 * 1024 * 1024 - 16)
#define UL_MAX_CHANNELS 32
#define UL_DEAD_AFTER_MS 30000      /* no frame from Relay for this long: the uplink is dead */
#define UL_STABLE_AFTER_MS 60000    /* an uplink up this long after welcome resets the backoff */
#define UL_OBS_HELLO_TIMEOUT_MS 5000 /* OBS must send its Hello within this after the connection */

/* "<channel> <payload>": false if the prefix is missing or malformed (no digits, leading zero, more than 9 digits, no
 * space). */
bool ul_split_frame(const uint8_t *data, size_t len, uint32_t *channel, const uint8_t **payload, size_t *payload_len);
/* "<channel> " into out (at least 12 bytes); returns its length */
size_t ul_frame_prefix(uint32_t channel, char out[12]);

/* ------------------------------------------------------------- control */

enum ul_op {
	UL_OP_UNKNOWN, /* anything else: ignored */
	UL_OP_WELCOME,
	UL_OP_OPEN,
	UL_OP_CLOSE,
	UL_OP_PING,
	UL_OP_PONG,
	UL_OP_HELLO,   /* only a plugin sends it; Relay never should */
	UL_OP_INVALID, /* not a JSON object: the uplink is closed with 4302 */
};

struct ul_control {
	enum ul_op op;
	int64_t ch;           /* open, close: the channel (0 if missing or not a whole number) */
	int code;             /* close: the code */
	int ping_interval_ms; /* welcome */
	int timeout_ms;       /* welcome: 0 if missing */
	int max_channels;     /* welcome */
	char *t;              /* ping, pong: the "t" value as JSON text (malloc'd), or NULL when absent */
};

/* Parses a channel 0 payload. Free with ul_control_free. */
void ul_parse_control(const uint8_t *payload, size_t len, struct ul_control *out);
void ul_control_free(struct ul_control *c);

/* The control messages the plugin sends, as JSON text (malloc'd; free()). */
char *ul_make_hello(const char *plugin_version, const char *obs_version);
char *ul_make_pong(const char *t_json); /* t_json may be NULL: no "t" */
char *ul_make_ping(int64_t t);
char *ul_make_close(uint32_t channel, int code, const char *reason);

/* ------------------------------------------------- obs-websocket rewrite */

/* obs-websocket 5's answer to its challenge: base64(sha256(base64(sha256(password + salt)) + challenge)), 44
 * characters + NUL. The intermediate secret is wiped. */
void ul_auth_string(const char *password, const char *salt, const char *challenge, char out[45]);

struct ul_auth {
	bool required; /* OBS's Hello carried a challenge */
	char challenge[128];
	char salt[128];
};

/*
 * OBS's Hello (op 0) as it goes to Relay: d.authentication removed, its challenge and salt kept in auth. Returns the
 * message to send (malloc'd), or NULL if msg isn't an obs-websocket Hello (the channel is then closed: OBS spoke
 * something else first).
 */
char *ul_rewrite_hello(const uint8_t *msg, size_t len, struct ul_auth *auth);

/*
 * The first message from Relay on a channel, on its way to OBS. An Identify (op 1) gets d.authentication when auth is
 * required (password may be empty: OBS will then refuse it, as it would anyone's); anything else is NULL (the client
 * broke obs-websocket's order: the channel is closed with 4007, as obs-websocket would). Returns malloc'd text, which
 * holds a value derived from the password: wipe it before freeing (ul_free_secret).
 */
char *ul_rewrite_identify(const uint8_t *msg, size_t len, const struct ul_auth *auth, const char *password);
void ul_free_secret(char *text);

/* ----------------------------------------------------------- reconnect */

/* The wait before connection attempt number `attempt` (0 = the first retry): 1, 2, 4, 8, 16, 30, 30 … s, each ±20 %.
 * r is a random number in [0, 1). */
int ul_backoff_ms(unsigned attempt, double r);

enum ul_action {
	UL_RETRY,          /* reconnect with backoff */
	UL_RETRY_AFTER,    /* wait Retry-After (if given), then backoff */
	UL_REGISTER_RETRY, /* the app isn't registered: register it (PUT /apps/{appId}), then backoff */
	UL_STOP_UNPAIRED,  /* the token was revoked: pair again */
	UL_STOP_SCOPE,     /* the token lacks obs:write: ask for it */
	UL_STOP_OWNED,     /* another token owns the app id */
	UL_STOP_REPLACED,  /* another connection for this app id took over (a second copy of the plugin) */
};

/* What to do after an upgrade refused with this HTTP status (and problem code, may be empty). */
enum ul_action ul_after_refusal(int http_status, const char *problem_code);
/* What to do after the uplink closed with this code (1006 when it just dropped). replaced_by_self: the plugin itself
 * opened the connection that replaced it (never true today: one uplink per plugin). */
enum ul_action ul_after_close(int close_code, bool replaced_by_self);

/* Does a CTD Relay of this apiRevision ("1.21", "1.22", "2.0") take an OBS uplink? NULL or empty: no. */
bool ul_api_has_uplink(const char *api_revision);

#ifdef __cplusplus
}
#endif
