/*
 * The OBS uplink's rules: see uplink-core.h.
 */

#include "uplink-core.h"
#include "ws-core.h"
#include "../show/json.h"
#include "../show/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool ul_split_frame(const uint8_t *data, size_t len, uint32_t *channel, const uint8_t **payload, size_t *payload_len)
{
	size_t i = 0;
	uint32_t ch = 0;
	while (i < len && i < 10 && data[i] >= '0' && data[i] <= '9') {
		ch = ch * 10 + (uint32_t)(data[i] - '0');
		i++;
	}
	if (i == 0 || i > 9 || i >= len || data[i] != ' ')
		return false;
	if (data[0] == '0' && i > 1)
		return false; /* no leading zeros */
	*channel = ch;
	*payload = data + i + 1;
	*payload_len = len - i - 1;
	return true;
}

size_t ul_frame_prefix(uint32_t channel, char out[12])
{
	const int n = snprintf(out, 12, "%u ", (unsigned)channel);
	return n > 0 ? (size_t)n : 0;
}

/* ------------------------------------------------------------- control */

static int clamp_int(int64_t v, int lo, int hi, int def)
{
	if (v == INT64_MIN)
		return def;
	return v < lo ? lo : v > hi ? hi : (int)v;
}

void ul_parse_control(const uint8_t *payload, size_t len, struct ul_control *out)
{
	memset(out, 0, sizeof(*out));
	cj *v = len <= UL_MAX_CONTROL ? cj_parse((const char *)payload, len, NULL, 0) : NULL;
	if (!cj_is_object(v)) {
		cj_free(v);
		out->op = UL_OP_INVALID;
		return;
	}
	const char *op = cj_get_str(v, "op");
	if (!op)
		out->op = UL_OP_UNKNOWN;
	else if (strcmp(op, "welcome") == 0)
		out->op = UL_OP_WELCOME;
	else if (strcmp(op, "open") == 0)
		out->op = UL_OP_OPEN;
	else if (strcmp(op, "close") == 0)
		out->op = UL_OP_CLOSE;
	else if (strcmp(op, "ping") == 0)
		out->op = UL_OP_PING;
	else if (strcmp(op, "pong") == 0)
		out->op = UL_OP_PONG;
	else if (strcmp(op, "hello") == 0)
		out->op = UL_OP_HELLO;
	else
		out->op = UL_OP_UNKNOWN;
	const int64_t ch = cj_get_int(v, "ch", 0);
	out->ch = ch > 0 && ch <= 999999999 ? ch : 0;
	out->code = clamp_int(cj_get_int(v, "code", INT64_MIN), 1000, 4999, 1006);
	out->ping_interval_ms = clamp_int(cj_get_int(v, "pingIntervalMs", INT64_MIN), 1000, 300000, 10000);
	out->timeout_ms = clamp_int(cj_get_int(v, "timeoutMs", INT64_MIN), 5000, 600000, UL_DEAD_AFTER_MS);
	out->max_channels = clamp_int(cj_get_int(v, "maxChannels", INT64_MIN), 1, 1024, UL_MAX_CHANNELS);
	const cj *t = cj_get(v, "t");
	if (t) {
		char *text = cj_print(t, false);
		if (text) {
			out->t = strdup(text);
			cj_free_str(text);
		}
	}
	cj_free(v);
}

void ul_control_free(struct ul_control *c)
{
	free(c->t);
	c->t = NULL;
}

static char *print_and_free(cj *v)
{
	char *text = cj_print(v, false);
	cj_free(v);
	char *copy = text ? strdup(text) : NULL;
	cj_free_str(text);
	return copy;
}

char *ul_make_hello(const char *plugin_version, const char *obs_version)
{
	cj *v = cj_new_object();
	cj_set_str(v, "op", "hello");
	cj_set_int(v, "v", 1);
	if (plugin_version && *plugin_version)
		cj_set_str(v, "plugin", plugin_version);
	if (obs_version && *obs_version)
		cj_set_str(v, "obs", obs_version);
	return print_and_free(v);
}

char *ul_make_pong(const char *t_json)
{
	cj *v = cj_new_object();
	cj_set_str(v, "op", "pong");
	if (t_json) {
		cj *t = cj_parse(t_json, strlen(t_json), NULL, 0);
		if (t)
			cj_set(v, "t", t);
	}
	return print_and_free(v);
}

char *ul_make_ping(int64_t t)
{
	cj *v = cj_new_object();
	cj_set_str(v, "op", "ping");
	cj_set_int(v, "t", t);
	return print_and_free(v);
}

char *ul_make_close(uint32_t channel, int code, const char *reason)
{
	cj *v = cj_new_object();
	cj_set_str(v, "op", "close");
	cj_set_int(v, "ch", channel);
	cj_set_int(v, "code", code);
	cj_set_str(v, "reason", reason ? reason : "");
	return print_and_free(v);
}

/* ------------------------------------------------- obs-websocket rewrite */

static void hex_to_bytes(const char hex[64], uint8_t out[32])
{
	for (int i = 0; i < 32; i++) {
		const char h = hex[i * 2], l = hex[i * 2 + 1];
		const int hv = h <= '9' ? h - '0' : h - 'a' + 10;
		const int lv = l <= '9' ? l - '0' : l - 'a' + 10;
		out[i] = (uint8_t)(hv << 4 | lv);
	}
}

/* base64(sha256(a + b)) */
static void b64_sha256_of(const char *a, const char *b, char out[45])
{
	struct sha256_ctx ctx;
	sha256_init(&ctx);
	sha256_update(&ctx, a, strlen(a));
	sha256_update(&ctx, b, strlen(b));
	char hex[65];
	sha256_final_hex(&ctx, hex);
	uint8_t raw[32];
	hex_to_bytes(hex, raw);
	ws_base64(raw, sizeof(raw), out);
	memset(hex, 0, sizeof(hex));
	memset(raw, 0, sizeof(raw));
	memset(&ctx, 0, sizeof(ctx));
}

void ul_auth_string(const char *password, const char *salt, const char *challenge, char out[45])
{
	char secret[45];
	b64_sha256_of(password ? password : "", salt ? salt : "", secret);
	b64_sha256_of(secret, challenge ? challenge : "", out);
	memset(secret, 0, sizeof(secret));
}

static void copy_str(char *out, size_t size, const char *s)
{
	snprintf(out, size, "%s", s ? s : "");
}

char *ul_rewrite_hello(const uint8_t *msg, size_t len, struct ul_auth *auth)
{
	memset(auth, 0, sizeof(*auth));
	cj *v = cj_parse((const char *)msg, len, NULL, 0);
	cj *d = cj_get(v, "d");
	if (!cj_is_object(v) || cj_get_int(v, "op", -1) != 0 || !cj_is_object(d)) {
		cj_free(v);
		return NULL;
	}
	cj *a = cj_get(d, "authentication");
	if (cj_is_object(a)) {
		const char *challenge = cj_get_str(a, "challenge");
		const char *salt = cj_get_str(a, "salt");
		if (challenge && salt && strlen(challenge) < sizeof(auth->challenge) &&
		    strlen(salt) < sizeof(auth->salt)) {
			auth->required = true;
			copy_str(auth->challenge, sizeof(auth->challenge), challenge);
			copy_str(auth->salt, sizeof(auth->salt), salt);
		} else {
			/* a challenge we can't answer: still ask for auth, so OBS refuses rather than nothing happening */
			auth->required = true;
		}
	}
	cj_remove(d, "authentication");
	return print_and_free(v);
}

char *ul_rewrite_identify(const uint8_t *msg, size_t len, const struct ul_auth *auth, const char *password)
{
	cj *v = cj_parse((const char *)msg, len, NULL, 0);
	cj *d = cj_get(v, "d");
	if (!cj_is_object(v) || cj_get_int(v, "op", -1) != 1 || !cj_is_object(d)) {
		cj_free(v);
		return NULL;
	}
	cj_remove(d, "authentication"); /* whatever the client put there is not ours to pass on */
	if (auth && auth->required) {
		char answer[45];
		ul_auth_string(password, auth->salt, auth->challenge, answer);
		cj_set_str(d, "authentication", answer);
		memset(answer, 0, sizeof(answer));
	}
	char *text = cj_print(v, false);
	/* the parsed tree held the answer too: scrub it before it goes back to the allocator (cj_set_string_value zeroes
	 * the old text). cj_print's buffer may have left partial copies when it grew; the answer is only good for this
	 * one challenge, so that is defence in depth, not a leak of the password. */
	cj *a = cj_get(d, "authentication");
	if (a)
		cj_set_string_value(a, "");
	cj_free(v);
	char *copy = text ? strdup(text) : NULL;
	if (text) {
		memset(text, 0, strlen(text));
		cj_free_str(text);
	}
	return copy;
}

void ul_free_secret(char *text)
{
	if (!text)
		return;
	memset(text, 0, strlen(text));
	free(text);
}

/* ----------------------------------------------------------- reconnect */

int ul_backoff_ms(unsigned attempt, double r)
{
	static const int steps[] = {1000, 2000, 4000, 8000, 16000, 30000};
	const int base = attempt < sizeof(steps) / sizeof(steps[0]) ? steps[attempt] : 30000;
	if (r < 0)
		r = 0;
	if (r >= 1)
		r = 0.999999;
	return (int)(base * (0.8 + 0.4 * r));
}

enum ul_action ul_after_refusal(int http_status, const char *problem_code)
{
	const char *code = problem_code ? problem_code : "";
	switch (http_status) {
	case 401:
		return UL_STOP_UNPAIRED;
	case 403:
		return UL_STOP_SCOPE;
	case 404:
		return UL_REGISTER_RETRY;
	case 409:
		return strcmp(code, "app_owned") == 0 || !*code ? UL_STOP_OWNED : UL_RETRY;
	case 429:
		return UL_RETRY_AFTER;
	default:
		return UL_RETRY; /* 400 (a bug or an older Relay), 5xx, a proxy's answer */
	}
}

enum ul_action ul_after_close(int close_code, bool replaced_by_self)
{
	switch (close_code) {
	case 4300:
		return replaced_by_self ? UL_RETRY : UL_STOP_REPLACED;
	case 4301:
		return UL_REGISTER_RETRY; /* re-register; a 401 then stops it */
	case 4304:
		return UL_RETRY_AFTER;
	default:
		return UL_RETRY; /* 4302, 4303, 1009, 1001, 1006, a timeout */
	}
}

bool ul_api_has_uplink(const char *api_revision)
{
	if (!api_revision || !*api_revision)
		return false;
	char *end = NULL;
	const long major = strtol(api_revision, &end, 10);
	if (end == api_revision || major < 1)
		return false;
	if (major > 1)
		return true;
	if (*end != '.')
		return false;
	const long minor = strtol(end + 1, NULL, 10);
	return minor >= 21;
}
