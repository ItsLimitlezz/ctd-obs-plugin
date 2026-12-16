/*
 * CTD OBS supervised mode (Relay Pro Max, docs/supervised.md): the rules, without libobs, so they can be tested on
 * their own (test/supervised).
 *
 * Relay Pro starts CTD OBS as a child process in the same container and hands it, through the environment, a loopback
 * address of its API and a file holding a token it issued for this CTD OBS. No pairing: the CTD Relay connection is
 * "managed by Relay Pro". This file holds what can be decided without OBS:
 * - reading the environment (sv_env_parse) and the token file (sv_token_read_file), and how long to wait before
 *   reading the file again after Relay answers 401 (sv_token_retry_ms);
 * - which profile this CTD OBS runs (sv_pick_profile) and which requests are refused while managed;
 * - where Send stream points the landscape and vertical outputs (sv_stream_targets): Relay's srtUrl, on loopback,
 *   never RTMP;
 * - the default scene collection built on first run (sv_plan_collection, sv_grid_cell, sv_collection_is_fresh).
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SV_ENV_SUPERVISED "CTD_OBS_SUPERVISED"
#define SV_ENV_RELAY_URL "CTD_OBS_RELAY_URL"
#define SV_ENV_TOKEN_FILE "CTD_OBS_RELAY_TOKEN_FILE"
#define SV_ENV_PROFILE "CTD_OBS_RELAY_PROFILE"

/* what every request that would change the managed connection answers */
#define SV_MANAGED_ERROR "managed by Relay Pro"

/* ---- the environment ---- */

struct sv_env {
	bool supervised;       /* CTD_OBS_SUPERVISED is exactly "1" */
	bool link;             /* supervised, with a usable URL and token file: connect with them */
	char url[512];         /* CTD_OBS_RELAY_URL without a trailing '/', e.g. "http://127.0.0.1:41234/api/v1" */
	char token_file[1024]; /* CTD_OBS_RELAY_TOKEN_FILE, an absolute path */
	char profile[65];      /* CTD_OBS_RELAY_PROFILE, or "" (then: the token's only profile, else the first) */
	char error[160];       /* supervised but no link, or a profile id that was ignored: why, for the log */
};

typedef const char *(*sv_getenv_fn)(const char *name);

/* Reads the four variables through get (getenv in the plugin). Never fails: out says what is usable. */
void sv_env_parse(sv_getenv_fn get, struct sv_env *out);

/* Relay's API base as Relay Pro gives it: "http://" to a loopback host (127.0.0.0/8, localhost, [::1]) or
 * "https://" to any host, with no user info, query or fragment. A plain-HTTP address off this machine would put the
 * token on the network, so it is refused. */
bool sv_relay_url_ok(const char *url);

/* A profile id that may go into a URL path: [A-Za-z0-9_-], 1 to 64 characters. */
bool sv_safe_id(const char *id);

/* ---- the token file ---- */

/* The token from a file's text: surrounding whitespace trimmed; empty, too long (size-1) or holding whitespace or
 * control characters inside is refused. */
bool sv_token_parse(const char *text, size_t len, char *out, size_t size);

enum sv_token_read {
	SV_TOKEN_OK,
	SV_TOKEN_MISSING, /* no such file, or it can't be opened */
	SV_TOKEN_INVALID, /* empty, too big, or not a token */
};
/* Reads and parses the file (at most 4 KiB). *loose is set when other users may read it (POSIX mode & 077): worth a
 * warning, not a refusal. The token is never logged; out is wiped on failure. */
enum sv_token_read sv_token_read_file(const char *path, char *out, size_t size, bool *loose);

/* How long to wait before reading the token file again (and trying), after `failures` refusals or failed reads in a
 * row: 1, 2, 4, 8, 16 s, then every 30 s. */
unsigned sv_token_retry_ms(unsigned failures);

/* ---- managed decisions ---- */

/* The obs-websocket vendor requests that change the CTD Relay connection, which answer SV_MANAGED_ERROR while
 * managed: SetRelayServer, StartRelayPairing, CancelRelayPairing, DisconnectRelay, SetRelayProfile. */
bool sv_refused_when_managed(const char *request_type);

/* The profile this CTD OBS runs: env_profile when set (found tells whether the token lists it; it is used either way,
 * so a typo shows up as an error rather than as streams going into another profile); else the token's only profile,
 * else the first one listed. NULL when there is nothing to pick. */
const char *sv_pick_profile(const char *env_profile, const char *const *ids, size_t count, bool *found);

/* ---- Send stream in supervised mode ---- */

/* One entry of GET /profiles/{id}/ingest "feeds" (NULL fields: absent). */
struct sv_ingest_feed {
	const char *feed;    /* "landscape" or "vertical" */
	const char *srt_url; /* srtUrl */
};

/* One output's target: url set (as Relay gives it), or NULL with the reason it stays unset. */
struct sv_output_target {
	const char *url;
	const char *reason;
};

struct sv_stream_targets {
	struct sv_output_target landscape; /* OBS's main stream */
	struct sv_output_target vertical;  /* the vertical canvas's "CTD Relay" output */
	bool any;                          /* at least one output can be set */
};

/* An "srt://" URL whose host is loopback (127.0.0.0/8, localhost, [::1]). */
bool sv_srt_loopback(const char *url);

/* Where Send stream points OBS's outputs in supervised mode: each feed's srtUrl, exactly as Relay gives it
 * ("srt://127.0.0.1:<port>?streamid=publish:<path>:key=<key>&latency=20000[&passphrase=...]"), and only when it is
 * SRT on loopback (the contract: OBS's outputs go back into the profile's own inputs over loopback SRT, never RTMP,
 * never off this machine). Each output on its own: Relay gives srtUrl null for an input that isn't marked "fed by
 * CTD OBS (server)", or while SRT is off; that output then stays unset, with the reason. feeds may be NULL when
 * count is 0. */
void sv_stream_targets(const struct sv_ingest_feed *feeds, size_t count, struct sv_stream_targets *out);

/* What may be shown or logged of an SRT address: "srt://host:port". The query holds the key and the passphrase. */
void sv_srt_shown(const char *url, char *out, size_t size);

/* ---- the default scene collection (first run) ---- */

#define SV_MAX_CAMERAS 8

/* An extra feed of the profile (GET /profiles/{id}/guest-feeds "guestFeeds"). */
struct sv_feed_in {
	const char *slot; /* [a-z0-9]{1,15} */
	const char *name; /* may be NULL or empty */
};

struct sv_camera {
	char scene[32];    /* "Camera 1" .. */
	char feed[32];     /* "guest/<slot>", or "" for the placeholder (no extra feed yet) */
	char label[64];    /* the feed's name, for the source's card */
	char source[96];   /* the CTD Relay Feed source's name: "<label> (Relay)" or "Camera 1 (Relay)" */
	bool waiting_text; /* the placeholder: a "Waiting for a camera" text source goes in the scene too */
};

struct sv_plan {
	size_t count; /* cameras; always at least 1 */
	struct sv_camera cameras[SV_MAX_CAMERAS];
	bool wide; /* more than one camera: a "Wide" scene with all of them */
};

/* The scenes for the profile's extra feeds: one "Camera N" per feed (invalid slots and repeats skipped, at most
 * SV_MAX_CAMERAS), plus "Wide" when there is more than one; with none, one "Camera 1" placeholder. The profile's own
 * Landscape and Vertical feeds are never in it: they are this OBS's output (a feedback loop). */
void sv_plan_collection(const struct sv_feed_in *feeds, size_t count, struct sv_plan *out);

/* OBS's fresh default collection: one scene, nothing in it, and no other source than the global audio devices. */
bool sv_collection_is_fresh(size_t scenes, size_t items_in_first_scene, size_t other_inputs);
/* The vertical canvas untouched: at most one scene (the canvas adds "Vertical Scene" when it has none), empty. */
bool sv_vertical_is_fresh(size_t scenes, size_t items_in_first_scene);

struct sv_rect {
	int x, y, w, h;
};
/* Cell `index` of `cells` 16:9 pictures laid out in a grid on a canvas_w x canvas_h canvas: the number of columns
 * that shows each picture largest, cells centred. One cell is the whole canvas. */
void sv_grid_cell(int canvas_w, int canvas_h, size_t index, size_t cells, struct sv_rect *out);

#ifdef __cplusplus
}
#endif
