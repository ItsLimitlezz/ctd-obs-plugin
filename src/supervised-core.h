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

/* The one app id Relay Pro lets the built-in token register (any other id: 409 app_owned). Fixed: never saved, never
 * renewed. */
#define SV_APP_ID "ctd-obs-server"

/* ---- the environment ---- */

struct sv_env {
	bool supervised;       /* CTD_OBS_SUPERVISED is exactly "1" */
	bool link;             /* supervised, with a usable URL and token file: connect with them (an empty value, as
				  Relay Pro gives both when it has no connection, counts as not set) */
	char url[512];         /* CTD_OBS_RELAY_URL without a trailing '/', e.g. "http://127.0.0.1:41234/api/v1"; the
				  port changes between Relay starts: read at every start, never saved */
	char token_file[1024]; /* CTD_OBS_RELAY_TOKEN_FILE, an absolute path */
	char profile[65];      /* CTD_OBS_RELAY_PROFILE, or "" (then: the token's only profile, else the first) */
	char error[160];       /* supervised but no link, or a profile id that was ignored: why, for the log */
};

typedef const char *(*sv_getenv_fn)(const char *name);

/* Reads the four variables through get (getenv in the plugin). Never fails: out says what is usable. */
void sv_env_parse(sv_getenv_fn get, struct sv_env *out);

/* Relay's API base as Relay Pro gives it: its internal link, "http://" to a loopback host (127.0.0.0/8, localhost,
 * [::1]), with no user info, query or fragment. Anything else is refused: the built-in token works only there (403
 * internal_only elsewhere), and a plain-HTTP address off this machine would put the token on the network. */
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
	const char *feed;           /* "landscape" or "vertical" */
	const char *srt_url;        /* srtUrl (null or "": no address for this output) */
	const char *srt_url_reason; /* srtUrlReason: Relay's sentence for a null srtUrl (may be NULL or "") */
};

/* One output's target: url set (as Relay gives it), or NULL with the reason it stays unset. Both point into the
 * feeds given to sv_stream_targets or into constant strings: copy them before releasing the reply. */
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
 * CTD OBS (server)", or while SRT is off; that output then stays unset, with Relay's srtUrlReason (or a plain reason
 * when it gives none). Nothing else in the reply is used: for the built-in token serverUrl, streamKey and fullUrl are
 * empty strings and srtla is null. feeds may be NULL when count is 0. */
void sv_stream_targets(const struct sv_ingest_feed *feeds, size_t count, struct sv_stream_targets *out);

/* What may be shown or logged of an SRT address: "srt://host:port". The query holds the key and the passphrase. */

/* A Relay event after which the outputs' and inputs' addresses are asked for again (GET /profiles/{id}/ingest and
 * /guest-feeds): events carry no address. guest.feeds.changed (the feed list changed) and system.reset. */
bool sv_event_reasks_addresses(const char *type);
void sv_srt_shown(const char *url, char *out, size_t size);

/* ---- the outputs, fed by themselves (supervised mode only) ---- */

/*
 * In supervised mode CTD OBS feeds Relay's own inputs by itself, like a camera that is always plugged in (Relay's
 * go-live rule still decides whether anything reaches a platform). Each output (landscape: OBS's main stream;
 * vertical: the vertical canvas's "CTD Relay" output) is started once Send stream has set it, and started again after
 * a drop, with a backoff of 1 s doubling to 15 s (inside Relay's 15 s disconnect grace), Relay's ingest asked again
 * before every retry. A person's stop is kept (persisted) until a person starts it again. Relay giving no srtUrl
 * leaves the output unset, and Relay's ingest is asked again every SV_UNSET_ASK_MS while it is (also after an event:
 * guest.feeds.changed, an ingest change), so an input linked again in Relay is sent to within seconds.
 */

/* GetSupervisedState outputs.<landscape|vertical>.state: exactly these names (CTD OBS Web's /healthz reads them) */
enum sv_out_state {
	SV_OUT_LIVE,         /* "live": sending */
	SV_OUT_RECONNECTING, /* "reconnecting": retrying after a drop */
	SV_OUT_STARTING,     /* "starting": set up, not publishing yet */
	SV_OUT_STOPPED,      /* "stopped": stopped by a person (persisted) */
	SV_OUT_UNSET,        /* "unset": no srtUrl (reason: srtUrlReason) */
	SV_OUT_ERROR,        /* "error": anything else (reason) */
	SV_OUT_OFF,          /* "off": the vertical canvas is switched off (Relay makes the vertical itself) */
};
const char *sv_out_state_name(enum sv_out_state state);

#define SV_RESTART_MAX_MS 15000
#define SV_LIVE_STEADY_MS 10000 /* live this long: the backoff starts again from 1 s */
#define SV_CONNECT_WAIT_MS 4000 /* a start that isn't running after this long has failed: the next one may go */
#define SV_UNSET_ASK_MS 5000    /* unset (or Relay couldn't be asked): Relay's ingest asked again this often */

/* How long to wait before starting an output again after `failures` starts in a row that didn't stay up: 0 for the
 * first start, then 1, 2, 4, 8 s, then every 15 s. */
unsigned sv_restart_ms(unsigned failures);

struct sv_output {
	/* what Send stream decided */
	bool address; /* set to Relay's srtUrl: may be started */
	bool unset;   /* Relay gave no srtUrl (or none usable): wait for an event or the next start */
	bool error;   /* setting it failed, or Relay couldn't be asked */
	/* what a person decided */
	bool off;        /* its canvas is switched off (the vertical canvas): never set, started or asked about */
	bool paused;     /* stopped by a person: never started until a person starts it (persisted) */
	bool paused_off; /* seen not running since it was paused (until then, still running is its stop finishing) */
	/* what OBS says */
	bool active;       /* the output runs */
	bool reconnecting; /* OBS is reconnecting it (its own retries) */
	/* the plugin's own bookkeeping */
	bool ever_live;    /* it ran since its address was set: a stop now is a drop */
	bool dropped;      /* it stopped without a person: retrying */
	unsigned failures; /* starts in a row that didn't stay up */
	unsigned long long next_start_ms;
	unsigned long long live_since_ms;
	unsigned long long next_ask_ms; /* unset or error: when to ask Relay's ingest again (0: not planned yet) */
};

enum sv_output_action {
	SV_ACT_NONE,
	SV_ACT_START,           /* start it now (its address was just set) */
	SV_ACT_REASK_AND_START, /* ask Relay's ingest again (Send stream), then start it if it still has an address */
	SV_ACT_REASK            /* unset or error: ask Relay's ingest again (it starts once it has an address) */
};

/* One look at an output: active is what OBS says now, now_ms a monotonic clock. Says what to do: the first start
 * once Send stream has set it; after a drop (it stopped, and not by a person), Relay's ingest asked again and a new
 * start, 1 s after the drop, then with the backoff (sv_restart_ms, never sooner than SV_CONNECT_WAIT_MS after the last
 * try). Running again while paused (after it was seen stopped) means a person started it: the pause is cleared.
 * Unset (or error) and not stopped by a person: Relay's ingest asked again SV_UNSET_ASK_MS after the last answer. */
enum sv_output_action sv_output_tick(struct sv_output *o, bool active, unsigned long long now_ms);
/* Send stream's answer: an address (true), or none (unset: null srtUrl; error: it couldn't be set) */
void sv_output_set(struct sv_output *o, bool address, bool error);
/* A person stopped it, or started it again */
void sv_output_person(struct sv_output *o, bool started);
/* Its canvas switched off or on (the vertical canvas's own switch). Off: nothing is set, started or asked about, and
 * the canvas stopping it isn't a person's stop. On again: it waits for the next Send stream to be set (address
 * forgotten), then starts as at a first start. */
void sv_output_set_off(struct sv_output *o, bool off);
enum sv_out_state sv_output_state(const struct sv_output *o);

/* The persisted part: whether a person stopped each output. <data dir>/ctd-obs/supervised-state.json, written
 * atomically (a temp file and a rename). Missing or unreadable: neither paused. */
bool sv_state_read(const char *path, bool *landscape_paused, bool *vertical_paused);
bool sv_state_write(const char *path, bool landscape_paused, bool vertical_paused);
/* "<CTD_OBS_DATA_DIR>/ctd-obs/supervised-state.json", or false when CTD_OBS_DATA_DIR isn't set (or too long). */
bool sv_state_path(sv_getenv_fn get, char *out, size_t size);
#define SV_ENV_DATA_DIR "CTD_OBS_DATA_DIR"

/* ---- the output sizes of a fresh supervised profile (first run) ---- */

/* A CPU-bound server (and Relay's harness): set once, on a profile first-run just created, never on an existing one */
#define SV_LANDSCAPE_WIDTH 1280
#define SV_LANDSCAPE_HEIGHT 720
#define SV_VERTICAL_WIDTH 720
#define SV_VERTICAL_HEIGHT 1280
#define SV_FPS 30
#define SV_LANDSCAPE_KBPS 4500
#define SV_VERTICAL_KBPS 3500
#define SV_KEYFRAME_S 2

/* The fresh profile's video, from the defaults above or the container's environment (any CTD_OBS_* on Relay Pro
 * Max's container reaches CTD OBS): a lighter profile for a small box or a CI runner. Each variable is optional and an
 * invalid value keeps the default:
 *   CTD_OBS_FRESH_LANDSCAPE        "WxH" (landscape output size, 64-8192)
 *   CTD_OBS_FRESH_VERTICAL         "WxH" (the vertical canvas, 64-8192)
 *   CTD_OBS_FRESH_FPS              whole frames per second, 10-60
 *   CTD_OBS_FRESH_LANDSCAPE_KBPS   500-50000
 *   CTD_OBS_FRESH_VERTICAL_KBPS    500-50000
 *   CTD_OBS_FRESH_X264_PRESET      ultrafast, superfast, veryfast, faster, fast or medium (when the encoder is x264)
 *   CTD_OBS_FRESH_VERTICAL_CANVAS  on, off or auto (default auto: off when OBS renders in software, no GPU; then
 *                                  Relay makes the vertical from the landscape)
 * Applied only where the defaults are: on a profile first-run just created, never on an existing one. */
struct sv_fresh_video {
	int landscape_width, landscape_height, vertical_width, vertical_height, fps, landscape_kbps, vertical_kbps;
	char x264_preset[16];
	enum sv_vertical_canvas { SV_VCANVAS_AUTO, SV_VCANVAS_ON, SV_VCANVAS_OFF } vertical_canvas;
	bool from_env; /* any variable was taken */
};
void sv_fresh_video_get(sv_getenv_fn get, struct sv_fresh_video *out);
/* Whether a fresh profile starts with the vertical canvas on: CTD_OBS_FRESH_VERTICAL_CANVAS, else (auto) on with a GPU
 * and off on software rendering (the CTO's no-GPU default: landscape only, 720p30). */
bool sv_fresh_vertical_on(const struct sv_fresh_video *fv, bool software_rendering);

/* The OBS profile counts as just created by this first run: the first supervised run in this data folder, OBS's
 * fresh scene collection, Simple output mode with the video bitrate left at OBS's own default (bitrate_is_default:
 * not saved in the profile, or saved at the default OBS sets, which is 6000 kb/s in OBS 33 and was 2500 before), and no
 * CTD Relay stream server saved. output_mode may be NULL (OBS's default: Simple). */
bool sv_profile_is_fresh(bool first_supervised_run, bool collection_fresh, const char *output_mode,
			 bool bitrate_is_default, bool has_relay_server);

/* An H.264 hardware encoder in OBS's Simple output mode (kept when the profile already uses one); else x264. */
bool sv_simple_encoder_is_hardware(const char *encoder);

/* The renderer OBS draws with (gs_get_renderer: OpenGL's GL_RENDERER) is a software one: Mesa's llvmpipe or
 * softpipe, lavapipe, swrast, OpenSWR, Microsoft's Basic Render Driver. A server without a GPU: /healthz says
 * renderer "software" and Relay Pro's card "Software rendering (no GPU)". NULL or empty: false (unknown). */
bool sv_renderer_is_software(const char *renderer);
/* The renderer's name as shown (rendererName): printable ASCII only, at most SV_RENDERER_NAME_MAX characters. */
#define SV_RENDERER_NAME_MAX 120
void sv_renderer_name(const char *renderer, char *out, size_t size);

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
