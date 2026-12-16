/*
 * CTD Relay feed timing (Relay API §19): parsing GET /profiles/{id}/timing and matching a member to a feed, plus the
 * checks on what CTD Relay answers (a refusal, an address to open). Declared in sync-plan.h; kept apart from
 * sync-plan.c because it needs the JSON reader (src/show/json.c), which the ctd-live-probe build doesn't carry.
 */

#include "sync-plan.h"
#include "../show/json.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------------------------- CTD Relay feed timing --- */

static void copy_str(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src ? src : "");
}

/* a finite JSON number, or null (false) */
static bool number(const cj *obj, const char *key, double *out)
{
	const cj *v = cj_get(obj, key);
	if (!cj_is_number(v))
		return false;
	const double n = cj_num(v, 0);
	if (!isfinite(n))
		return false;
	*out = n;
	return true;
}

/* the same, as a whole number of milliseconds; false when it doesn't fit an int64 (casting it would be undefined) */
static bool number_i64(const cj *obj, const char *key, int64_t *out)
{
	double n = 0;
	if (!number(obj, key, &n) || n < -9.2e18 || n > 9.2e18)
		return false;
	*out = (int64_t)n;
	return true;
}

bool relay_timing_parse(const char *json, size_t len, struct relay_timing *out)
{
	memset(out, 0, sizeof(*out));
	if (!json)
		return false;
	cj *root = cj_parse(json, len, NULL, 0);
	const cj *feeds = cj_get(root, "feeds");
	if (!cj_is_object(root) || !cj_is_array(feeds)) {
		cj_free(root);
		return false;
	}
	out->enabled = cj_get_bool(root, "enabled", true);
	out->max_feeds = (int)cj_get_int(root, "maxFeeds", 0);
	out->measured_feeds = (int)cj_get_int(root, "measuredFeeds", 0);
	out->server_time = cj_get_int(root, "serverTime", 0);
	for (size_t i = 0; i < cj_size(feeds) && out->count < RELAY_TIMING_MAX_FEEDS; i++) {
		const cj *f = cj_at(feeds, i);
		const char *id = cj_get_str(f, "id");
		if (!cj_is_object(f) || !id || !*id || strlen(id) >= sizeof(out->feeds[0].id))
			continue;
		struct relay_feed_timing *t = &out->feeds[out->count++];
		copy_str(t->id, sizeof(t->id), id);
		copy_str(t->feed, sizeof(t->feed), cj_get_str(f, "feed"));
		copy_str(t->name, sizeof(t->name), cj_get_str(f, "name"));
		t->online = cj_get_bool(f, "online", false);
		t->measuring = cj_get_bool(f, "measuring", false);
		int64_t stream = 0, received = 0, arrival = 0;
		double transit = 0;
		t->has_numbers = number_i64(f, "streamTimeMs", &stream) && number_i64(f, "receivedAt", &received);
		if (t->has_numbers) {
			t->stream_time_ms = stream;
			t->received_at = received;
		}
		if (number(f, "transitMs", &transit))
			t->transit_ms = transit;
		if (number_i64(f, "arrivalOffsetMs", &arrival))
			t->arrival_offset_ms = arrival;
		number(f, "jitterMs", &t->jitter_ms);
		number(f, "fps", &t->fps);
		const char *tc = cj_get_str(f, "sourceTimecode");
		if (tc && strlen(tc) < sizeof(t->timecode))
			copy_str(t->timecode, sizeof(t->timecode), tc);
	}
	cj_free(root);
	return true;
}

const struct relay_feed_timing *relay_timing_find(const struct relay_timing *t, const char *id)
{
	if (!t || !id || !*id)
		return NULL;
	for (int i = 0; i < t->count; i++)
		if (strcmp(t->feeds[i].id, id) == 0)
			return &t->feeds[i];
	return NULL;
}

const struct relay_feed_timing *relay_timing_find_for_path(const struct relay_timing *t, const char *path)
{
	if (!t || !path || !*path)
		return NULL;
	/* an extra feed: "guest/<slot>" as whole path segments */
	for (int i = 0; i < t->count; i++) {
		const struct relay_feed_timing *f = &t->feeds[i];
		if (strncmp(f->id, "guest/", 6) != 0)
			continue;
		const size_t n = strlen(f->id);
		for (const char *p = strstr(path, f->id); p; p = strstr(p + 1, f->id)) {
			const bool starts = p == path || p[-1] == '/';
			const bool ends = p[n] == '\0' || p[n] == '/' || p[n] == '?';
			if (starts && ends)
				return f;
		}
	}
	/* the profile's own feeds: the last path segment */
	const char *last = strrchr(path, '/');
	last = last ? last + 1 : path;
	char segment[32];
	size_t len = strcspn(last, "?");
	if (len >= sizeof(segment))
		return NULL;
	memcpy(segment, last, len);
	segment[len] = '\0';
	if (strcmp(segment, "landscape") == 0 || strcmp(segment, "vertical") == 0)
		return relay_timing_find(t, segment);
	return NULL;
}

/* ------------------------------------------------------------------------------- what CTD Relay answers --- */

enum relay_timing_refusal relay_timing_refusal(long http_code, const char *problem_code)
{
	const char *code = problem_code ? problem_code : "";
	if (http_code == 404)
		return strcmp(code, "unknown_profile") == 0 ? RELAY_TIMING_REFUSAL_FAILED
							    : RELAY_TIMING_REFUSAL_OLD_RELAY;
	if (http_code == 403 && strcmp(code, "missing_scope") == 0)
		return RELAY_TIMING_REFUSAL_NO_SCOPE;
	return RELAY_TIMING_REFUSAL_FAILED;
}

static bool has_prefix_nocase(const char *text, const char *prefix)
{
	for (; *prefix; text++, prefix++) {
		const char c = *text >= 'A' && *text <= 'Z' ? (char)(*text - 'A' + 'a') : *text;
		if (c != *prefix)
			return false;
	}
	return true;
}

bool relay_url_is_web(const char *url)
{
	if (!url)
		return false;
	size_t skip = 0;
	if (has_prefix_nocase(url, "https://"))
		skip = 8;
	else if (has_prefix_nocase(url, "http://"))
		skip = 7;
	else
		return false;
	if (!url[skip] || url[skip] == '/' || url[skip] == '?' || url[skip] == '#')
		return false; /* no host */
	for (const unsigned char *c = (const unsigned char *)url; *c; c++)
		if (*c <= 0x20 || *c == 0x7f)
			return false;
	return true;
}
