/*
 * The "CTD Relay Feed" source's rules (relay-feed-core.h). C only, no libobs.
 */

#include "relay-feed-core.h"

#include <stdio.h>
#include <string.h>

static bool is_slot_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool rf_parse_feed(const char *setting, struct rf_feed *out)
{
	memset(out, 0, sizeof(*out));
	if (!setting)
		return false;
	if (strcmp(setting, "landscape") == 0) {
		out->kind = RF_FEED_LANDSCAPE;
		return true;
	}
	if (strcmp(setting, "vertical") == 0) {
		out->kind = RF_FEED_VERTICAL;
		return true;
	}
	static const char prefix[] = "guest/";
	if (strncmp(setting, prefix, sizeof(prefix) - 1) != 0)
		return false;
	const char *slot = setting + sizeof(prefix) - 1;
	const size_t len = strlen(slot);
	if (len == 0 || len >= sizeof(out->slot))
		return false;
	for (size_t i = 0; i < len; i++)
		if (!is_slot_char(slot[i]))
			return false;
	memcpy(out->slot, slot, len + 1);
	out->kind = RF_FEED_GUEST;
	return true;
}

void rf_feed_setting(const struct rf_feed *feed, char *out, size_t size)
{
	if (!size)
		return;
	switch (feed ? feed->kind : RF_FEED_NONE) {
	case RF_FEED_LANDSCAPE:
		snprintf(out, size, "landscape");
		break;
	case RF_FEED_VERTICAL:
		snprintf(out, size, "vertical");
		break;
	case RF_FEED_GUEST:
		snprintf(out, size, "guest/%s", feed->slot);
		break;
	default:
		out[0] = '\0';
		break;
	}
}

bool rf_safe_profile_id(const char *id)
{
	if (!id || !*id)
		return false;
	size_t n = 0;
	for (const char *c = id; *c; c++, n++) {
		const bool ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
				*c == '-' || *c == '_';
		if (!ok || n >= 64)
			return false;
	}
	return true;
}

bool rf_live_url(const char *api_base, const char *profile_id, const struct rf_feed *feed, char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	if (!api_base || !*api_base || !rf_safe_profile_id(profile_id) || !feed)
		return false;
	if (strncmp(api_base, "http://", 7) != 0 && strncmp(api_base, "https://", 8) != 0)
		return false;
	const size_t base_len = strlen(api_base);
	if (api_base[base_len - 1] == '/')
		return false;
	int n;
	switch (feed->kind) {
	case RF_FEED_LANDSCAPE:
	case RF_FEED_VERTICAL:
		n = snprintf(out, size, "%s/profiles/%s/feeds/%s/live.m3u8", api_base, profile_id,
			     feed->kind == RF_FEED_LANDSCAPE ? "landscape" : "vertical");
		break;
	case RF_FEED_GUEST: {
		/* parsed feeds are always safe; a hand-made one is checked again */
		struct rf_feed check;
		char setting[32];
		snprintf(setting, sizeof(setting), "guest/%s", feed->slot);
		if (!rf_parse_feed(setting, &check))
			return false;
		n = snprintf(out, size, "%s/profiles/%s/guest-feeds/%s/live.m3u8", api_base, profile_id, feed->slot);
		break;
	}
	default:
		return false;
	}
	if (n < 0 || (size_t)n >= size) {
		if (size)
			out[0] = '\0';
		return false;
	}
	return true;
}

static bool is(const char *code, const char *expected)
{
	return code && strcmp(code, expected) == 0;
}

enum rf_state rf_classify(long http_code, const char *code)
{
	if (http_code >= 200 && http_code < 300)
		return RF_STATE_CONNECTING;
	switch (http_code) {
	case 0:
		return RF_STATE_UNREACHABLE;
	case 401:
		return RF_STATE_TOKEN_REFUSED;
	case 403:
		/* missing_scope is the usual one; an older Relay may send none */
		return is(code, "profile_forbidden") ? RF_STATE_PROFILE_FORBIDDEN : RF_STATE_NEED_VIDEO;
	case 404:
		if (is(code, "feed_offline"))
			return RF_STATE_OFFLINE;
		if (is(code, "unknown_guest_feed") || is(code, "unknown_profile"))
			return RF_STATE_UNKNOWN_FEED;
		return RF_STATE_UNSUPPORTED; /* not_found: no such route on this Relay */
	case 409:
		return is(code, "feed_codec") ? RF_STATE_CODEC : RF_STATE_UNREACHABLE;
	case 410:
		return RF_STATE_RECONNECTING; /* live_ended: open the playlist again */
	case 429:
		return is(code, "viewer_cap") ? RF_STATE_FULL : RF_STATE_UNREACHABLE;
	case 503:
		return is(code, "live_off") ? RF_STATE_WATCH_OFF : RF_STATE_UNREACHABLE;
	}
	return RF_STATE_UNREACHABLE;
}

static int grow(unsigned failures, int first_ms, int cap_ms)
{
	long long ms = first_ms;
	for (unsigned i = 1; i < failures && ms < cap_ms; i++)
		ms *= 2;
	return ms > cap_ms ? cap_ms : (int)ms;
}

int rf_wait_ms(enum rf_state state, unsigned failures, int retry_after_s)
{
	int ms;
	switch (state) {
	case RF_STATE_CONNECTING:
	case RF_STATE_LIVE:
	case RF_STATE_RECONNECTING:
		/* the next try goes almost at once, then backs off like any failure */
		ms = failures <= 1 ? 500 : grow(failures - 1, 1000, 15000);
		break;
	case RF_STATE_OFFLINE:
		/* the feed may start any moment: look often, but not forever as often */
		ms = grow(failures, 2000, 10000);
		break;
	case RF_STATE_FULL:
		ms = 5000;
		break;
	case RF_STATE_NOT_CONNECTED:
		ms = 2000; /* cheap: no request until CTD OBS is connected */
		break;
	case RF_STATE_UNREACHABLE:
		ms = grow(failures, 1000, 30000);
		break;
	default:
		ms = 30000; /* needs a person: see rf_needs_person */
		break;
	}
	if (retry_after_s > 0 && (long long)retry_after_s * 1000 > ms)
		ms = retry_after_s > 60 ? 60000 : retry_after_s * 1000;
	if (ms < 500)
		ms = 500;
	if (ms > 60000)
		ms = 60000;
	return ms;
}

bool rf_needs_person(enum rf_state state)
{
	switch (state) {
	case RF_STATE_NEED_VIDEO:
	case RF_STATE_CODEC:
	case RF_STATE_WATCH_OFF:
	case RF_STATE_UNKNOWN_FEED:
	case RF_STATE_PROFILE_FORBIDDEN:
	case RF_STATE_TOKEN_REFUSED:
	case RF_STATE_UNSUPPORTED:
	case RF_STATE_IDLE:
		return true;
	default:
		return false;
	}
}

static const struct {
	const char *name;
	const char *title;
	const char *key;
} states[RF_STATE_COUNT] = {
	[RF_STATE_IDLE] = {"idle", "CHOOSE A FEED", "RelayFeed.State.Idle"},
	[RF_STATE_NOT_CONNECTED] = {"not-connected", "CONNECT CTD OBS TO CTD RELAY", "RelayFeed.State.NotConnected"},
	[RF_STATE_CONNECTING] = {"connecting", "CONNECTING * CTD RELAY", "RelayFeed.State.Connecting"},
	[RF_STATE_LIVE] = {"live", "LIVE", "RelayFeed.State.Live"},
	[RF_STATE_RECONNECTING] = {"reconnecting", "SIGNAL LOST * RECONNECTING", "RelayFeed.State.Reconnecting"},
	[RF_STATE_NEED_VIDEO] = {"need-video", "ALLOW VIDEO IN CTD RELAY", "RelayFeed.State.NeedVideo"},
	[RF_STATE_OFFLINE] = {"offline", "FEED OFFLINE * WAITING", "RelayFeed.State.Offline"},
	[RF_STATE_CODEC] = {"codec", "HEVC/AV1 * SEND H.264 TO PLAY", "RelayFeed.State.Codec"},
	[RF_STATE_FULL] = {"viewer-cap", "TOO MANY VIEWERS * RETRYING", "RelayFeed.State.Full"},
	[RF_STATE_WATCH_OFF] = {"watch-off", "WATCHING FEEDS IS OFF ON CTD RELAY", "RelayFeed.State.WatchOff"},
	[RF_STATE_UNKNOWN_FEED] = {"unknown-feed", "FEED NOT FOUND ON CTD RELAY", "RelayFeed.State.UnknownFeed"},
	[RF_STATE_PROFILE_FORBIDDEN] = {"profile-forbidden", "NOT ALLOWED FOR THIS PROFILE",
					"RelayFeed.State.ProfileForbidden"},
	[RF_STATE_TOKEN_REFUSED] = {"token-refused", "CTD RELAY REFUSED THIS OBS", "RelayFeed.State.TokenRefused"},
	[RF_STATE_UNSUPPORTED] = {"unsupported", "UPDATE CTD RELAY TO PLAY FEEDS", "RelayFeed.State.Unsupported"},
	[RF_STATE_UNREACHABLE] = {"unreachable", "CANNOT REACH CTD RELAY * RETRYING", "RelayFeed.State.Unreachable"},
};

const char *rf_card_title(enum rf_state state)
{
	return state >= 0 && state < RF_STATE_COUNT ? states[state].title : "";
}

const char *rf_state_text_key(enum rf_state state)
{
	return state >= 0 && state < RF_STATE_COUNT ? states[state].key : "";
}

const char *rf_state_name(enum rf_state state)
{
	return state >= 0 && state < RF_STATE_COUNT ? states[state].name : "?";
}

bool rf_is_feedback(const char *feed_profile_id, const struct rf_feed *feed, const char *sends_profile_id,
		    const char *canvas)
{
	if (!feed || !feed_profile_id || !sends_profile_id || !*sends_profile_id || !canvas)
		return false;
	if (strcmp(feed_profile_id, sends_profile_id) != 0)
		return false;
	if (feed->kind == RF_FEED_LANDSCAPE)
		return strcmp(canvas, "landscape") == 0;
	if (feed->kind == RF_FEED_VERTICAL)
		return strcmp(canvas, "vertical") == 0;
	return false;
}

bool rf_use_srt(bool has_srt, unsigned failures)
{
	if (!has_srt)
		return false;
	if (failures < RF_SRT_TRIES)
		return true;
	return (failures - RF_SRT_TRIES) % 2 == 1;
}

static int hex_value(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* percent-decodes [in, in+len) into out; false when it doesn't fit, is malformed or decodes to a control character */
static bool percent_decode(const char *in, size_t len, char *out, size_t size)
{
	size_t n = 0;
	for (size_t i = 0; i < len; i++) {
		int c = (unsigned char)in[i];
		if (c == '%') {
			const int hi = i + 2 < len ? hex_value(in[i + 1]) : -1;
			const int lo = hi >= 0 ? hex_value(in[i + 2]) : -1;
			if (hi < 0 || lo < 0)
				return false;
			c = hi * 16 + lo;
			i += 2;
		}
		if (c < 0x20 || c == 0x7f || n + 1 >= size)
			return false;
		out[n++] = (char)c;
	}
	out[n] = '\0';
	return true;
}

static bool append(char *out, size_t size, size_t *used, const char *text, size_t len)
{
	if (*used + len + 1 > size)
		return false;
	memcpy(out + *used, text, len);
	*used += len;
	out[*used] = '\0';
	return true;
}

bool rf_srt_split(const char *srt_read_url, char *url, size_t url_size, char *options, size_t options_size)
{
	if (url_size)
		url[0] = '\0';
	if (options_size)
		options[0] = '\0';
	if (!srt_read_url || !url_size || !options_size || strncmp(srt_read_url, "srt://", 6) != 0)
		return false;
	const char *authority = srt_read_url + 6;
	const size_t auth_len = strcspn(authority, "/?#");
	if (auth_len == 0 || memchr(authority, '@', auth_len) || authority[auth_len] == '#')
		return false;
	size_t url_used = 0, opt_used = 0;
	bool ok = append(url, url_size, &url_used, srt_read_url, 6 + auth_len);
	const char *query = strchr(authority, '?');
	bool has_streamid = false, first = true;
	for (const char *p = query ? query + 1 : NULL; ok && p && *p;) {
		const size_t pair_len = strcspn(p, "&#");
		const char *eq = memchr(p, '=', pair_len);
		const size_t key_len = eq ? (size_t)(eq - p) : pair_len;
		const bool streamid = key_len == 8 && strncmp(p, "streamid", 8) == 0;
		const bool passphrase = key_len == 10 && strncmp(p, "passphrase", 10) == 0;
		if (streamid || passphrase) {
			char value[1024];
			const char *v = eq ? eq + 1 : p + pair_len;
			ok = eq && percent_decode(v, (size_t)(p + pair_len - v), value, sizeof(value)) && *value;
			if (ok) {
				const char *name = streamid ? "streamid: " : "passphrase: ";
				ok = append(options, options_size, &opt_used, name, strlen(name)) &&
				     append(options, options_size, &opt_used, value, strlen(value)) &&
				     append(options, options_size, &opt_used, "\r\n", 2);
				has_streamid |= streamid;
			}
			memset(value, 0, sizeof(value));
		} else if (pair_len) {
			ok = append(url, url_size, &url_used, first ? "?" : "&", 1) &&
			     append(url, url_size, &url_used, p, pair_len);
			first = false;
		}
		p += pair_len;
		if (*p == '#')
			break;
		if (*p == '&')
			p++;
	}
	if (!ok || !has_streamid) {
		memset(options, 0, options_size);
		url[0] = '\0';
		return false;
	}
	return true;
}
