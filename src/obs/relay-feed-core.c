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

bool rf_use_rtsp(bool has_rtsp, unsigned failures)
{
	if (!has_rtsp)
		return false;
	if (failures < RF_RTSP_TRIES)
		return true;
	return (failures - RF_RTSP_TRIES) % 2 == 1;
}

bool rf_rtsp_check(const char *rtsp_read_url, char *shown, size_t shown_size)
{
	if (shown && shown_size)
		shown[0] = '\0';
	static const char scheme[] = "rtsp://";
	if (!rtsp_read_url || strncmp(rtsp_read_url, scheme, sizeof(scheme) - 1) != 0 || strlen(rtsp_read_url) >= 1024)
		return false;
	for (const char *c = rtsp_read_url; *c; c++)
		if ((unsigned char)*c <= 0x20 || *c == 0x7f || *c == '#' || *c == '\\')
			return false;
	const char *authority = rtsp_read_url + sizeof(scheme) - 1;
	const size_t auth_len = strcspn(authority, "/?");
	if (authority[auth_len] != '/')
		return false; /* a path is needed */
	const char *host = authority;
	const char *at = memchr(authority, '@', auth_len);
	if (at) {
		if (memchr(at + 1, '@', (size_t)(authority + auth_len - at - 1)))
			return false;
		host = at + 1;
	}
	const char *host_end = authority + auth_len;
	const char *port = NULL;
	if (strncmp(host, "[::1]", 5) == 0) {
		port = host + 5;
	} else if (strncmp(host, "127.0.0.1", 9) == 0) {
		port = host + 9;
	} else {
		return false;
	}
	if (port < host_end) {
		if (*port != ':' || port + 1 == host_end)
			return false;
		for (const char *c = port + 1; c < host_end; c++)
			if (*c < '0' || *c > '9')
				return false;
	}
	if (shown && shown_size)
		snprintf(shown, shown_size, "%s%s", scheme, host);
	return true;
}

bool rf_scale_wanted(int mode, bool software_rendering)
{
	if (mode == RF_SCALE_ON)
		return true;
	if (mode == RF_SCALE_OFF)
		return false;
	return software_rendering;
}

/* a size scaled by s, rounded to the nearest even number, at least 2 */
static int scaled_even(int size, double s)
{
	const int even = 2 * (int)(size * s / 2.0 + 0.5); /* positive: the cast rounds down */
	return even < 2 ? 2 : even;
}

bool rf_fit_size(int src_w, int src_h, int canvas_w, int canvas_h, int vertical_w, int vertical_h, int *out_w,
		 int *out_h)
{
	if (src_w <= 0 || src_h <= 0 || canvas_w <= 0 || canvas_h <= 0 || !out_w || !out_h)
		return false;
	/* landscape: fitted inside the canvas */
	const double fit_w = (double)canvas_w / src_w, fit_h = (double)canvas_h / src_h;
	double s = fit_w < fit_h ? fit_w : fit_h;
	/* vertical: covering the canvas, cropped */
	if (vertical_w > 0 && vertical_h > 0) {
		const double cover_w = (double)vertical_w / src_w, cover_h = (double)vertical_h / src_h;
		const double cover = cover_w > cover_h ? cover_w : cover_h;
		if (cover > s)
			s = cover;
	}
	if (s >= 1.0)
		return false;
	int w = scaled_even(src_w, s), h = scaled_even(src_h, s);
	if (w > src_w)
		w = src_w;
	if (h > src_h)
		h = src_h;
	if (w >= src_w && h >= src_h)
		return false;
	*out_w = w;
	*out_h = h;
	return true;
}
