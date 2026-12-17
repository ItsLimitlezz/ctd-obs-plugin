/*
 * CTD OBS supervised mode's rules (supervised-core.h). C only, no libobs.
 */

#include "supervised-core.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

static void copy_str(char *out, size_t size, const char *value)
{
	if (!size)
		return;
	snprintf(out, size, "%s", value ? value : "");
}

bool sv_safe_id(const char *id)
{
	if (!id || !*id || strlen(id) > 64)
		return false;
	for (const char *c = id; *c; c++)
		if (!isalnum((unsigned char)*c) && *c != '-' && *c != '_')
			return false;
	return true;
}

/* the host of "scheme://host[:port]/...", lowercased, brackets kept off an IPv6 address; false when malformed */
static bool url_host(const char *url, const char *scheme, char *host, size_t size)
{
	const size_t n = strlen(scheme);
	if (strncmp(url, scheme, n) != 0)
		return false;
	const char *start = url + n;
	const char *end = start + strcspn(start, "/?#");
	if (memchr(start, '@', (size_t)(end - start)))
		return false; /* user info */
	const char *h = start, *h_end;
	if (*h == '[') {
		h++;
		h_end = memchr(h, ']', (size_t)(end - h));
		if (!h_end)
			return false;
	} else {
		h_end = memchr(h, ':', (size_t)(end - h));
		if (!h_end)
			h_end = end;
	}
	const size_t len = (size_t)(h_end - h);
	if (len == 0 || len >= size)
		return false;
	for (size_t i = 0; i < len; i++)
		host[i] = (char)tolower((unsigned char)h[i]);
	host[len] = '\0';
	return true;
}

static bool host_is_loopback(const char *host)
{
	if (strcmp(host, "localhost") == 0 || strcmp(host, "::1") == 0)
		return true;
	unsigned a, b, c, d;
	char tail;
	if (sscanf(host, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4)
		return a == 127 && b < 256 && c < 256 && d < 256;
	return false;
}

bool sv_relay_url_ok(const char *url)
{
	char host[256];
	if (!url || !*url || strlen(url) >= 512 || strpbrk(url, "?# \t\r\n"))
		return false;
	return url_host(url, "http://", host, sizeof(host)) && host_is_loopback(host);
}

static bool absolute_path(const char *path)
{
	if (!path || !*path)
		return false;
	if (path[0] == '/')
		return true;
	/* Windows: "C:\..." or "C:/..." */
	return isalpha((unsigned char)path[0]) && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
}

void sv_env_parse(sv_getenv_fn get, struct sv_env *out)
{
	memset(out, 0, sizeof(*out));
	const char *supervised = get ? get(SV_ENV_SUPERVISED) : NULL;
	out->supervised = supervised && strcmp(supervised, "1") == 0;
	if (!out->supervised)
		return;

	const char *url = get(SV_ENV_RELAY_URL);
	const char *file = get(SV_ENV_TOKEN_FILE);
	const char *profile = get(SV_ENV_PROFILE);

	if (profile && *profile) {
		if (sv_safe_id(profile))
			copy_str(out->profile, sizeof(out->profile), profile);
		else
			copy_str(out->error, sizeof(out->error), SV_ENV_PROFILE " is not a profile id: ignored");
	}

	if (!url || !*url || !file || !*file) {
		copy_str(out->error, sizeof(out->error), SV_ENV_RELAY_URL " or " SV_ENV_TOKEN_FILE " is not set");
		return;
	}
	char trimmed[512];
	copy_str(trimmed, sizeof(trimmed), url);
	size_t len = strlen(trimmed);
	while (len && trimmed[len - 1] == '/')
		trimmed[--len] = '\0';
	if (strlen(url) >= sizeof(out->url) || !sv_relay_url_ok(trimmed)) {
		copy_str(out->error, sizeof(out->error),
			 SV_ENV_RELAY_URL " must be http:// on loopback (Relay's internal link), without a query");
		return;
	}
	if (strlen(file) >= sizeof(out->token_file) || !absolute_path(file)) {
		copy_str(out->error, sizeof(out->error), SV_ENV_TOKEN_FILE " must be an absolute path");
		return;
	}
	copy_str(out->url, sizeof(out->url), trimmed);
	copy_str(out->token_file, sizeof(out->token_file), file);
	out->link = true;
}

/* ------------------------------------------------------------ token --- */

bool sv_token_parse(const char *text, size_t len, char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	if (!text || !size)
		return false;
	size_t start = 0, end = len;
	while (start < end && isspace((unsigned char)text[start]))
		start++;
	while (end > start && isspace((unsigned char)text[end - 1]))
		end--;
	const size_t n = end - start;
	if (n == 0 || n >= size)
		return false;
	for (size_t i = start; i < end; i++) {
		const unsigned char c = (unsigned char)text[i];
		if (c <= 0x20 || c == 0x7f)
			return false;
	}
	memcpy(out, text + start, n);
	out[n] = '\0';
	return true;
}

enum sv_token_read sv_token_read_file(const char *path, char *out, size_t size, bool *loose)
{
	if (loose)
		*loose = false;
	if (size)
		out[0] = '\0';
	if (!path || !*path)
		return SV_TOKEN_MISSING;
	FILE *f = fopen(path, "rb");
	if (!f)
		return SV_TOKEN_MISSING;
#ifndef _WIN32
	struct stat st;
	if (loose && fstat(fileno(f), &st) == 0)
		*loose = (st.st_mode & 077) != 0;
#endif
	char buffer[4097];
	const size_t got = fread(buffer, 1, sizeof(buffer), f);
	fclose(f);
	enum sv_token_read result = SV_TOKEN_INVALID;
	if (got < sizeof(buffer) && sv_token_parse(buffer, got, out, size))
		result = SV_TOKEN_OK;
	memset(buffer, 0, sizeof(buffer)); /* it held the token */
	if (result != SV_TOKEN_OK && size)
		memset(out, 0, size);
	return result;
}

unsigned sv_token_retry_ms(unsigned failures)
{
	if (failures >= 5)
		return 30000;
	return 1000u << failures;
}

/* ------------------------------------------------------- managed --- */

bool sv_refused_when_managed(const char *request_type)
{
	static const char *const refused[] = {"SetRelayServer", "StartRelayPairing", "CancelRelayPairing",
					      "DisconnectRelay", "SetRelayProfile"};
	if (!request_type)
		return false;
	for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
		if (strcmp(request_type, refused[i]) == 0)
			return true;
	return false;
}

const char *sv_pick_profile(const char *env_profile, const char *const *ids, size_t count, bool *found)
{
	if (found)
		*found = false;
	if (env_profile && *env_profile) {
		for (size_t i = 0; i < count; i++)
			if (ids[i] && strcmp(ids[i], env_profile) == 0 && found)
				*found = true;
		return env_profile;
	}
	for (size_t i = 0; i < count; i++) {
		if (ids[i] && sv_safe_id(ids[i])) {
			if (found)
				*found = true;
			return ids[i];
		}
	}
	return NULL;
}

/* ---------------------------------------------------- send stream --- */

bool sv_srt_loopback(const char *url)
{
	char host[256];
	return url && strlen(url) < 2048 && url_host(url, "srt://", host, sizeof(host)) && host_is_loopback(host);
}

static void output_target(bool listed, const char *url, const char *relay_reason, struct sv_output_target *out)
{
	out->url = NULL;
	if (!listed)
		out->reason = "the profile has no such feed";
	else if ((!url || !*url) && relay_reason && *relay_reason)
		out->reason = relay_reason; /* srtUrlReason: Relay's own sentence */
	else if (!url || !*url)
		out->reason = "Relay gave no srtUrl: the input isn't marked \"fed by CTD OBS (server)\", or SRT is off";
	else if (!sv_srt_loopback(url))
		out->reason = "the srtUrl isn't SRT on loopback (127.0.0.1)";
	else {
		out->url = url;
		out->reason = NULL;
	}
}

void sv_stream_targets(const struct sv_ingest_feed *feeds, size_t count, struct sv_stream_targets *out)
{
	memset(out, 0, sizeof(*out));
	const char *landscape = NULL, *vertical = NULL, *landscape_reason = NULL, *vertical_reason = NULL;
	bool has_landscape = false, has_vertical = false;
	for (size_t i = 0; i < count; i++) {
		const char *feed = feeds[i].feed ? feeds[i].feed : "";
		if (strcmp(feed, "landscape") == 0 && !has_landscape) {
			has_landscape = true;
			landscape = feeds[i].srt_url;
			landscape_reason = feeds[i].srt_url_reason;
		} else if (strcmp(feed, "vertical") == 0 && !has_vertical) {
			has_vertical = true;
			vertical = feeds[i].srt_url;
			vertical_reason = feeds[i].srt_url_reason;
		}
	}
	output_target(has_landscape, landscape, landscape_reason, &out->landscape);
	output_target(has_vertical, vertical, vertical_reason, &out->vertical);
	out->any = out->landscape.url || out->vertical.url;
}

void sv_srt_shown(const char *url, char *out, size_t size)
{
	if (!size)
		return;
	out[0] = '\0';
	if (!url || strncmp(url, "srt://", 6) != 0)
		return;
	const char *start = url + 6;
	size_t len = strcspn(start, "/?#");
	if (memchr(start, '@', len))
		len = 0; /* user info: show nothing of it */
	snprintf(out, size, "srt://%.*s", (int)len, start);
}

bool sv_event_reasks_addresses(const char *type)
{
	return type && (strcmp(type, "guest.feeds.changed") == 0 || strcmp(type, "system.reset") == 0);
}

/* ---------------------------------------------------- the outputs --- */

const char *sv_out_state_name(enum sv_out_state state)
{
	switch (state) {
	case SV_OUT_LIVE:
		return "live";
	case SV_OUT_RECONNECTING:
		return "reconnecting";
	case SV_OUT_STARTING:
		return "starting";
	case SV_OUT_STOPPED:
		return "stopped";
	case SV_OUT_UNSET:
		return "unset";
	case SV_OUT_OFF:
		return "off";
	case SV_OUT_ERROR:
	default:
		return "error";
	}
}

unsigned sv_restart_ms(unsigned failures)
{
	if (failures == 0)
		return 0;
	if (failures >= 5)
		return SV_RESTART_MAX_MS;
	const unsigned ms = 1000u << (failures - 1);
	return ms > SV_RESTART_MAX_MS ? SV_RESTART_MAX_MS : ms;
}

enum sv_output_action sv_output_tick(struct sv_output *o, bool active, unsigned long long now_ms)
{
	const bool was_active = o->active;
	o->active = active;
	if (o->off) {
		/* its canvas is off: the canvas itself stops it; nothing to set, start or ask */
		o->reconnecting = false;
		return SV_ACT_NONE;
	}
	if (!active && o->paused)
		o->paused_off = true;
	if (active && o->paused && !o->paused_off)
		return SV_ACT_NONE; /* a person's stop, still finishing */
	if (active) {
		o->paused = false; /* running again: a person has started it */
		if (!was_active)
			o->live_since_ms = now_ms;
		o->ever_live = true;
		o->dropped = false;
		o->next_start_ms = 0;
		if (o->failures && now_ms - o->live_since_ms >= SV_LIVE_STEADY_MS)
			o->failures = 0;
		return SV_ACT_NONE;
	}
	o->reconnecting = false;
	if (was_active && !o->paused) {
		/* it stopped, and not by a person: a drop (a disconnect, a refused key, Relay restarting) */
		o->dropped = true;
		o->next_start_ms = now_ms + sv_restart_ms(o->failures + 1);
	}
	if (!o->paused && (o->unset || o->error)) {
		/* no address from Relay: ask again every few seconds (an input linked again in Relay sends no event) */
		if (!o->next_ask_ms) {
			o->next_ask_ms = now_ms + SV_UNSET_ASK_MS;
			return SV_ACT_NONE;
		}
		if (now_ms < o->next_ask_ms)
			return SV_ACT_NONE;
		o->next_ask_ms = now_ms + SV_UNSET_ASK_MS;
		return SV_ACT_REASK;
	}
	if (o->paused || !o->address || now_ms < o->next_start_ms)
		return SV_ACT_NONE;
	const bool first = o->failures == 0 && !o->dropped && !o->ever_live;
	o->failures++;
	/* the next try only once this one had time to connect, and not before the backoff */
	const unsigned wait = sv_restart_ms(o->failures);
	o->next_start_ms = now_ms + (wait > SV_CONNECT_WAIT_MS ? wait : SV_CONNECT_WAIT_MS);
	if (!first)
		o->dropped = true;
	return first ? SV_ACT_START : SV_ACT_REASK_AND_START;
}

void sv_output_set(struct sv_output *o, bool address, bool error)
{
	o->address = address;
	o->unset = !address && !error;
	o->error = !address && error;
	o->next_ask_ms = 0; /* an answer: the next ask (if still unset) SV_UNSET_ASK_MS from the next look */
	if (!address) {
		o->ever_live = o->dropped = false;
		o->failures = 0;
		o->next_start_ms = 0;
	}
}

void sv_output_set_off(struct sv_output *o, bool off)
{
	if (o->off == off)
		return;
	o->off = off;
	/* either way: forget the address and the retries; on again, it is set by the next Send stream */
	o->address = o->unset = o->error = false;
	o->ever_live = o->dropped = false;
	o->failures = 0;
	o->next_start_ms = 0;
	o->next_ask_ms = 0;
}

void sv_output_person(struct sv_output *o, bool started)
{
	o->paused = !started;
	o->paused_off = false;
	o->failures = 0;
	o->next_start_ms = 0;
	o->dropped = false;
}

enum sv_out_state sv_output_state(const struct sv_output *o)
{
	if (o->off)
		return SV_OUT_OFF;
	if (o->paused)
		return SV_OUT_STOPPED;
	if (o->unset)
		return SV_OUT_UNSET;
	if (o->active)
		return o->reconnecting ? SV_OUT_RECONNECTING : SV_OUT_LIVE;
	if (o->error || !o->address)
		return SV_OUT_ERROR;
	return o->dropped ? SV_OUT_RECONNECTING : SV_OUT_STARTING;
}

static bool json_paused(const char *text, const char *name)
{
	char key[32];
	snprintf(key, sizeof(key), "\"%s\"", name);
	const char *at = strstr(text, key);
	if (!at)
		return false;
	const char *end = strchr(at, '}');
	const char *flag = strstr(at, "\"pausedByUser\"");
	if (!flag || (end && flag > end))
		return false;
	flag = strchr(flag + 14, ':');
	if (!flag)
		return false;
	flag++;
	while (*flag == ' ' || *flag == '\t' || *flag == '\n' || *flag == '\r')
		flag++;
	return strncmp(flag, "true", 4) == 0;
}

bool sv_state_read(const char *path, bool *landscape_paused, bool *vertical_paused)
{
	*landscape_paused = *vertical_paused = false;
	FILE *f = path && *path ? fopen(path, "rb") : NULL;
	if (!f)
		return false;
	char text[1024];
	const size_t got = fread(text, 1, sizeof(text) - 1, f);
	fclose(f);
	text[got] = '\0';
	*landscape_paused = json_paused(text, "landscape");
	*vertical_paused = json_paused(text, "vertical");
	return true;
}

bool sv_state_write(const char *path, bool landscape_paused, bool vertical_paused)
{
	if (!path || !*path || strlen(path) > 4000)
		return false;
	char tmp[4096];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return false;
	const int n = fprintf(
		f, "{\n  \"landscape\": { \"pausedByUser\": %s },\n  \"vertical\": { \"pausedByUser\": %s }\n}\n",
		landscape_paused ? "true" : "false", vertical_paused ? "true" : "false");
	const bool written = n > 0 && fflush(f) == 0;
	fclose(f);
	if (!written) {
		remove(tmp);
		return false;
	}
#ifdef _WIN32
	remove(path); /* rename doesn't replace on Windows */
#endif
	if (rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

bool sv_state_path(sv_getenv_fn get, char *out, size_t size)
{
	const char *dir = get ? get(SV_ENV_DATA_DIR) : NULL;
	if (size)
		out[0] = '\0';
	if (!dir || !*dir)
		return false;
	size_t len = strlen(dir);
	while (len > 1 && (dir[len - 1] == '/' || dir[len - 1] == '\\'))
		len--;
	const int n = snprintf(out, size, "%.*s/ctd-obs/supervised-state.json", (int)len, dir);
	if (n < 0 || (size_t)n >= size) {
		if (size)
			out[0] = '\0';
		return false;
	}
	return true;
}

/* ------------------------------------------------- fresh profile --- */

bool sv_profile_is_fresh(bool first_supervised_run, bool collection_fresh, const char *output_mode,
			 bool bitrate_is_default, bool has_relay_server)
{
	const bool simple = !output_mode || !*output_mode || strcmp(output_mode, "Simple") == 0;
	return first_supervised_run && collection_fresh && simple && bitrate_is_default && !has_relay_server;
}

static bool contains_nocase(const char *text, const char *word)
{
	const size_t n = strlen(word);
	for (const char *p = text; *p; p++) {
		size_t i = 0;
		while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)word[i]))
			i++;
		if (i == n)
			return true;
	}
	return false;
}

bool sv_renderer_is_software(const char *renderer)
{
	static const char *const software[] = {
		"llvmpipe", "softpipe", "lavapipe", "swrast", "swr", "software rasterizer", "basic render driver"};
	if (!renderer || !*renderer)
		return false;
	for (size_t i = 0; i < sizeof(software) / sizeof(software[0]); i++)
		if (contains_nocase(renderer, software[i]))
			return true;
	return false;
}

void sv_renderer_name(const char *renderer, char *out, size_t size)
{
	if (!size)
		return;
	size_t n = 0;
	for (const char *p = renderer ? renderer : ""; *p && n + 1 < size && n < SV_RENDERER_NAME_MAX; p++) {
		const unsigned char c = (unsigned char)*p;
		out[n++] = c >= 0x20 && c < 0x7f ? (char)c : ' ';
	}
	out[n] = '\0';
}

bool sv_simple_encoder_is_hardware(const char *encoder)
{
	static const char *const hardware[] = {"nvenc",      "qsv",      "amd",      "apple_h264",
					       "nvenc_h264", "qsv_h264", "amd_h264", "vaapi"};
	if (!encoder)
		return false;
	for (size_t i = 0; i < sizeof(hardware) / sizeof(hardware[0]); i++)
		if (strcmp(encoder, hardware[i]) == 0)
			return true;
	return false;
}

/* ---------------------------------------------- default collection --- */

static bool valid_slot(const char *slot)
{
	if (!slot)
		return false;
	const size_t len = strlen(slot);
	if (len == 0 || len > 15)
		return false;
	for (size_t i = 0; i < len; i++)
		if (!((slot[i] >= 'a' && slot[i] <= 'z') || (slot[i] >= '0' && slot[i] <= '9')))
			return false;
	return true;
}

/* a feed name fit for a source name: printable, at most 48 bytes, cut on a UTF-8 boundary */
static void clean_label(const char *name, char *out, size_t size)
{
	size_t n = 0;
	for (const unsigned char *c = (const unsigned char *)(name ? name : ""); *c && n + 1 < size && n < 48; c++)
		out[n++] = *c < 0x20 || *c == 0x7f ? ' ' : (char)*c;
	/* a character cut short at the end goes: back to its lead byte, and drop it when its bytes don't all fit */
	size_t lead = n;
	while (lead && ((unsigned char)out[lead - 1] & 0xC0) == 0x80)
		lead--;
	if (lead && ((unsigned char)out[lead - 1] & 0x80)) {
		const unsigned char c = (unsigned char)out[lead - 1];
		const size_t want = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
		if (n - (lead - 1) < want)
			n = lead - 1;
	}
	while (n && out[n - 1] == ' ')
		n--;
	size_t start = 0;
	while (start < n && out[start] == ' ')
		start++;
	memmove(out, out + start, n - start);
	out[n - start] = '\0';
}

void sv_plan_collection(const struct sv_feed_in *feeds, size_t count, struct sv_plan *out)
{
	memset(out, 0, sizeof(*out));
	for (size_t i = 0; i < count && out->count < SV_MAX_CAMERAS; i++) {
		if (!valid_slot(feeds[i].slot))
			continue;
		char feed[32];
		snprintf(feed, sizeof(feed), "guest/%s", feeds[i].slot);
		bool seen = false;
		for (size_t j = 0; j < out->count && !seen; j++)
			seen = strcmp(out->cameras[j].feed, feed) == 0;
		if (seen)
			continue;
		struct sv_camera *cam = &out->cameras[out->count++];
		snprintf(cam->scene, sizeof(cam->scene), "Camera %zu", out->count);
		copy_str(cam->feed, sizeof(cam->feed), feed);
		clean_label(feeds[i].name, cam->label, sizeof(cam->label));
		if (!*cam->label)
			copy_str(cam->label, sizeof(cam->label), cam->scene);
		char label[64];
		copy_str(label, sizeof(label), cam->label);
		snprintf(cam->source, sizeof(cam->source), "%s (Relay)", label);
	}
	/* two feeds with the same name would make the same source name: number the later ones */
	for (size_t i = 1; i < out->count; i++) {
		for (size_t j = 0; j < i; j++) {
			if (strcmp(out->cameras[i].source, out->cameras[j].source) == 0) {
				char label[64];
				copy_str(label, sizeof(label), out->cameras[i].label);
				snprintf(out->cameras[i].source, sizeof(out->cameras[i].source), "%s %zu (Relay)",
					 label, i + 1);
				break;
			}
		}
	}
	if (out->count == 0) {
		struct sv_camera *cam = &out->cameras[out->count++];
		copy_str(cam->scene, sizeof(cam->scene), "Camera 1");
		copy_str(cam->label, sizeof(cam->label), "Camera 1");
		copy_str(cam->source, sizeof(cam->source), "Camera 1 (Relay)");
		cam->waiting_text = true;
	}
	out->wide = out->count > 1;
}

bool sv_collection_is_fresh(size_t scenes, size_t items_in_first_scene, size_t other_inputs)
{
	return scenes == 1 && items_in_first_scene == 0 && other_inputs == 0;
}

bool sv_vertical_is_fresh(size_t scenes, size_t items_in_first_scene)
{
	return scenes <= 1 && items_in_first_scene == 0;
}

void sv_grid_cell(int canvas_w, int canvas_h, size_t index, size_t cells, struct sv_rect *out)
{
	memset(out, 0, sizeof(*out));
	if (canvas_w <= 0 || canvas_h <= 0 || cells == 0 || index >= cells)
		return;
	if (cells == 1) {
		out->w = canvas_w;
		out->h = canvas_h;
		return;
	}
	/* the column count that gives each 16:9 picture the most width */
	size_t best_cols = 1;
	double best_w = 0;
	for (size_t cols = 1; cols <= cells; cols++) {
		const size_t rows = (cells + cols - 1) / cols;
		const double cell_w = (double)canvas_w / (double)cols, cell_h = (double)canvas_h / (double)rows;
		const double pic_w = cell_w * 9.0 < cell_h * 16.0 ? cell_w : cell_h * 16.0 / 9.0;
		/* a tie goes to more columns on a wide canvas (side by side), fewer on a tall one (stacked) */
		const bool tie = pic_w > best_w - 0.5 && pic_w <= best_w + 0.5 && canvas_w > canvas_h;
		if (pic_w > best_w + 0.5 || tie) {
			best_w = pic_w;
			best_cols = cols;
		}
	}
	const size_t rows = (cells + best_cols - 1) / best_cols;
	const int cell_w = canvas_w / (int)best_cols, cell_h = canvas_h / (int)rows;
	const size_t row = index / best_cols, col = index % best_cols;
	/* the last row, when short, is centred */
	const size_t in_row = row == rows - 1 ? cells - row * best_cols : best_cols;
	const int row_x = (canvas_w - (int)in_row * cell_w) / 2;
	const int grid_y = (canvas_h - (int)rows * cell_h) / 2;
	out->x = row_x + (int)col * cell_w;
	out->y = grid_y + (int)row * cell_h;
	out->w = cell_w;
	out->h = cell_h;
}

/* ---- the fresh profile's video ---- */

static bool fv_size(const char *v, int *w, int *h)
{
	if (!v || !*v)
		return false;
	char *end = NULL;
	const long a = strtol(v, &end, 10);
	if (!end || (*end != 'x' && *end != 'X'))
		return false;
	const char *rest = end + 1;
	const long b = strtol(rest, &end, 10);
	if (end == rest || *end || a < 64 || a > 8192 || b < 64 || b > 8192)
		return false;
	*w = (int)a;
	*h = (int)b;
	return true;
}

static bool fv_int(const char *v, long lo, long hi, int *out)
{
	if (!v || !*v)
		return false;
	char *end = NULL;
	const long n = strtol(v, &end, 10);
	if (!end || *end || n < lo || n > hi)
		return false;
	*out = (int)n;
	return true;
}

void sv_fresh_video_get(sv_getenv_fn get, struct sv_fresh_video *out)
{
	static const char *const presets[] = {"ultrafast", "superfast", "veryfast", "faster", "fast", "medium"};
	memset(out, 0, sizeof(*out));
	out->landscape_width = SV_LANDSCAPE_WIDTH;
	out->landscape_height = SV_LANDSCAPE_HEIGHT;
	out->vertical_width = SV_VERTICAL_WIDTH;
	out->vertical_height = SV_VERTICAL_HEIGHT;
	out->fps = SV_FPS;
	out->landscape_kbps = SV_LANDSCAPE_KBPS;
	out->vertical_kbps = SV_VERTICAL_KBPS;
	snprintf(out->x264_preset, sizeof(out->x264_preset), "veryfast");
	if (!get)
		return;
	bool any = false;
	any |= fv_size(get("CTD_OBS_FRESH_LANDSCAPE"), &out->landscape_width, &out->landscape_height);
	any |= fv_size(get("CTD_OBS_FRESH_VERTICAL"), &out->vertical_width, &out->vertical_height);
	any |= fv_int(get("CTD_OBS_FRESH_FPS"), 10, 60, &out->fps);
	any |= fv_int(get("CTD_OBS_FRESH_LANDSCAPE_KBPS"), 500, 50000, &out->landscape_kbps);
	any |= fv_int(get("CTD_OBS_FRESH_VERTICAL_KBPS"), 500, 50000, &out->vertical_kbps);
	const char *p = get("CTD_OBS_FRESH_X264_PRESET");
	for (size_t i = 0; p && i < sizeof(presets) / sizeof(presets[0]); i++) {
		if (strcmp(p, presets[i]) == 0) {
			snprintf(out->x264_preset, sizeof(out->x264_preset), "%s", presets[i]);
			any = true;
			break;
		}
	}
	const char *vc = get("CTD_OBS_FRESH_VERTICAL_CANVAS");
	if (vc && (strcmp(vc, "on") == 0 || strcmp(vc, "off") == 0 || strcmp(vc, "auto") == 0)) {
		out->vertical_canvas = vc[1] == 'n' ? SV_VCANVAS_ON : vc[1] == 'f' ? SV_VCANVAS_OFF : SV_VCANVAS_AUTO;
		any = true;
	}
	out->from_env = any;
}

bool sv_fresh_vertical_on(const struct sv_fresh_video *fv, bool software_rendering)
{
	if (fv->vertical_canvas == SV_VCANVAS_ON)
		return true;
	if (fv->vertical_canvas == SV_VCANVAS_OFF)
		return false;
	return !software_rendering;
}
