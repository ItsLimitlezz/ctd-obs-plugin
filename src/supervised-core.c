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
	if (url_host(url, "https://", host, sizeof(host)))
		return true;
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
			 SV_ENV_RELAY_URL " must be http:// on loopback (or https://), without a query");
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

void sv_stream_targets(const struct sv_ingest_feed *feeds, size_t count, struct sv_stream_targets *out)
{
	memset(out, 0, sizeof(*out));
	const char *landscape = NULL, *vertical = NULL;
	bool has_landscape = false, has_vertical = false;
	for (size_t i = 0; i < count; i++) {
		const char *feed = feeds[i].feed ? feeds[i].feed : "";
		if (strcmp(feed, "landscape") == 0 && !has_landscape) {
			has_landscape = true;
			landscape = feeds[i].srt_url;
		} else if (strcmp(feed, "vertical") == 0 && !has_vertical) {
			has_vertical = true;
			vertical = feeds[i].srt_url;
		}
	}
	if (!has_landscape) {
		out->error = "the profile has no landscape feed";
		return;
	}
	if (!landscape || !*landscape) {
		out->error = "Relay gave no srtUrl for the landscape feed (is SRT on in Relay Pro?)";
		return;
	}
	if (!sv_srt_loopback(landscape)) {
		out->error = "the landscape srtUrl is not SRT on loopback (127.0.0.1)";
		return;
	}
	out->ok = true;
	out->main_server = landscape;
	if (!has_vertical)
		out->error = "the profile has no vertical feed: only the landscape output was set";
	else if (!vertical || !*vertical)
		out->error = "Relay gave no srtUrl for the vertical feed: only the landscape output was set";
	else if (!sv_srt_loopback(vertical))
		out->error = "the vertical srtUrl is not SRT on loopback: only the landscape output was set";
	else
		out->vertical = vertical;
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
