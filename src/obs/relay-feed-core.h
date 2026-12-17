/*
 * The "CTD Relay Feed" source's rules, without libobs or FFmpeg, so they can be tested on their own
 * (test/relay-feed): which feed a source plays, the URL it asks CTD Relay for, what CTD Relay's answer means for the
 * person looking at the source, and how long to wait before asking again.
 *
 * A source plays one feed of one CTD Relay profile, as Low-Latency HLS (docs/API.md §10 and §18 in ctd-relay):
 * the profile's own Landscape or Vertical feed (what an OBS sends to that profile), or one of its extra feeds
 * ("guest feeds": a remote camera or a guest's laptop sending to Relay). Its settings name the feed as
 * "landscape", "vertical" or "guest/<slot>". The token never appears in a setting or a URL: it goes in the
 * Authorization header only.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum rf_feed_kind {
	RF_FEED_NONE,
	RF_FEED_LANDSCAPE,
	RF_FEED_VERTICAL,
	RF_FEED_GUEST, /* an extra feed: slot set */
};

struct rf_feed {
	enum rf_feed_kind kind;
	char slot[16]; /* RF_FEED_GUEST: the slot id, [a-z0-9]{1,15} (Relay's are 10 characters) */
};

/* "landscape", "vertical" or "guest/<slot>"; false (kind RF_FEED_NONE) for anything else */
bool rf_parse_feed(const char *setting, struct rf_feed *out);
/* the setting for a feed, the reverse of rf_parse_feed; empty for RF_FEED_NONE */
void rf_feed_setting(const struct rf_feed *feed, char *out, size_t size);
/* a profile id that may go into a URL path: [A-Za-z0-9_-], 1 to 64 characters */
bool rf_safe_profile_id(const char *id);

/* "<api_base>/profiles/<id>/feeds/<landscape|vertical>/live.m3u8" or ".../guest-feeds/<slot>/live.m3u8".
 * api_base is CTD Relay's ".../api/v1", without a trailing slash. False if anything is missing or unsafe. */
bool rf_live_url(const char *api_base, const char *profile_id, const struct rf_feed *feed, char *out, size_t size);

/*
 * RTSP read path (optional, docs/relay-feed.md "RTSP when Relay offers it"): Relay Pro's media lane gives a feed an
 * `rtspReadUrl` on its internal link ("rtsp://ctdobs:<password>@127.0.0.1:8554/<path>": read only, one password per
 * path, bound to loopback). The source plays it through the engine over RTSP/TCP, about a second sooner than HLS.
 * HLS stays the fallback.
 */

/* Which transport this attempt uses: RTSP for the first RF_RTSP_TRIES attempts in a row; after that HLS and RTSP take
 * turns (an HLS attempt is the one that can say why a feed doesn't play: offline, no permission, ...). A session that
 * played resets failures to 0, so the next one tries RTSP first again. */
#define RF_RTSP_TRIES 3
bool rf_use_rtsp(bool has_rtsp, unsigned failures);

/* An rtspReadUrl the source may play: "rtsp://" (nothing else), optional user info, host exactly 127.0.0.1 or [::1],
 * optional port, a path; no whitespace, control characters or fragment; under 1024 bytes. shown (may be NULL) gets
 * what may be logged: the URL without its user info (the password). */
bool rf_rtsp_check(const char *rtsp_read_url, char *shown, size_t shown_size);

/*
 * Scale to the canvas (servers without a GPU, docs/relay-feed.md "Scale to the canvas"). With software rendering
 * (Mesa llvmpipe) every picture OBS gets is uploaded, converted and scaled by the CPU, which costs far more for a
 * 1920x1080 camera on a 1280x720 canvas than scaling it down once, on the source's own thread, before OBS sees it.
 */
enum rf_scale_mode {
	RF_SCALE_AUTO = 0, /* on when OBS renders in software (no GPU), off with a GPU */
	RF_SCALE_ON = 1,
	RF_SCALE_OFF = 2,
};
/* Whether the source scales its pictures: the setting (any other value is Auto), and whether OBS renders in software */
bool rf_scale_wanted(int mode, bool software_rendering);

/*
 * The size a src_w x src_h picture is scaled down to: the smallest that loses nothing on either canvas, never larger
 * than the picture. On the landscape canvas (canvas_w x canvas_h, OBS's base size) a source is fitted inside the
 * canvas (letterboxed); on the vertical canvas (vertical_w x vertical_h, 0 x 0 when it is off) it covers the canvas and
 * is cropped to it (9:16 from a 16:9 picture), so there it needs the vertical canvas's full height. The scale is the
 * larger of the two, rounded to even sizes (4:2:0 chroma). False (out unchanged) when the picture is already that
 * small, or a size is missing.
 */
bool rf_fit_size(int src_w, int src_h, int canvas_w, int canvas_h, int vertical_w, int vertical_h, int *out_w,
		 int *out_h);

/* What the source shows. The order matters to nobody; the names are logged. */
enum rf_state {
	RF_STATE_IDLE,              /* no profile or feed chosen */
	RF_STATE_NOT_CONNECTED,     /* CTD OBS isn't connected to CTD Relay (or is pairing) */
	RF_STATE_CONNECTING,        /* asking, or the player is starting */
	RF_STATE_LIVE,              /* pictures and sound arriving */
	RF_STATE_RECONNECTING,      /* it was live, the stream ended; asking again */
	RF_STATE_NEED_VIDEO,        /* 403 missing_scope: the connection may not watch feeds (feeds:watch) */
	RF_STATE_OFFLINE,           /* 404 feed_offline: nothing is being sent on this feed right now */
	RF_STATE_CODEC,             /* 409 feed_codec: HEVC or AV1, which Relay can't pass on as HLS */
	RF_STATE_FULL,              /* 429 viewer_cap: the feed has as many players as Relay allows */
	RF_STATE_WATCH_OFF,         /* 503 live_off: watching feeds is turned off on this Relay */
	RF_STATE_UNKNOWN_FEED,      /* 404 unknown_guest_feed / unknown_profile: removed, or a typo */
	RF_STATE_PROFILE_FORBIDDEN, /* 403 profile_forbidden: the connection is limited to another profile */
	RF_STATE_TOKEN_REFUSED,     /* 401: Relay doesn't know this OBS's token any more */
	RF_STATE_UNSUPPORTED,       /* 404 not_found: a Relay older than the route (before 0.2.80 / 0.2.90) */
	RF_STATE_UNREACHABLE,       /* no answer, 5xx, TLS refused, rate limited */
	RF_STATE_COUNT,
};

/* What an answer to "GET live.m3u8" means. http_code 0: nothing answered. code: the problem document's code, or
 * NULL/empty. 2xx is RF_STATE_CONNECTING (go ahead and play). */
enum rf_state rf_classify(long http_code, const char *code);

/* How long to wait before asking again, in ms: bounded (never under 500 ms, never over 60 s), growing with the
 * failures in a row where retrying sooner can't help, and at least Retry-After when Relay sent one. */
int rf_wait_ms(enum rf_state state, unsigned failures, int retry_after_s);

/* The state can only change by someone doing something (approve a permission, change the feed, update Relay):
 * the source asks rarely and says what to do. */
bool rf_needs_person(enum rf_state state);

/* The card's title: capitals, digits and the loss card font's punctuation only ('*' is a middle dot). */
const char *rf_card_title(enum rf_state state);
/* The locale key of the one-line explanation (data/locale/en-US.ini, "RelayFeed.State.*") */
const char *rf_state_text_key(enum rf_state state);
/* For the log: "live", "need-video", ... */
const char *rf_state_name(enum rf_state state);

/*
 * The feedback loop: a profile's own Landscape (or Vertical) feed is what this OBS sends to that profile, so playing
 * it inside the canvas that feeds it puts the program inside itself, a second or two late, over and over.
 * sends_profile_id is the profile this OBS sends to (empty: none chosen). canvas is "landscape" or "vertical": the
 * canvas the scene belongs to. Extra feeds never loop.
 */
bool rf_is_feedback(const char *feed_profile_id, const struct rf_feed *feed, const char *sends_profile_id,
		    const char *canvas);

#ifdef __cplusplus
}
#endif
