/*
 * CTD OBS F6, timecode sync (docs/timecode-sync.md): the decisions around the sync group controller
 * (src/engine/sync-group.c), in plain C with no libobs and no Qt, so they are tested on their own (test/sync).
 *
 * - Hold while live: whether a member's new delay is applied now or held as pending (Auto-sync, Sync all).
 * - Local members: where a source with no timecode sits (the group's real-time line) plus its nudge, and the limits of
 *   the delay filter that carries its picture.
 * - CTD Relay feed timing (Relay API §19): parsing GET /profiles/{id}/timing and matching a member to a feed.
 * - Why a member can't be measured.
 */

#pragma once

#include "sync-group.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------------------------- hold while live --- */

/* A member's delay as applied, and the one waiting for Sync all */
struct sync_hold {
	bool applied_once; /* a delay has been applied since it joined */
	int applied_ms;
	bool pending;
	int pending_ms;
};

/* what to do with a member this round */
struct sync_hold_step {
	bool apply; /* hand delay_ms to the member now */
	int delay_ms;
	bool jump; /* at once instead of ramping (CTD sources; local members always move at once) */
};

/*
 * One round for one member. wanted_ms is the delay the controller (or the real-time line) wants now; jump whether the
 * controller would jump to it (a first lock). live: some OBS output is active. auto_sync: the group's setting.
 * sync_now: the producer pressed Sync all for this group this round. asked: the producer asked for this one change
 * (a nudge, a join off-air...).
 *
 * Applied at once when nothing is live, when Auto-sync is on, on Sync all, or when asked; held as pending otherwise.
 * While live, a jump only happens with Auto-sync on (Sync all ramps).
 */
struct sync_hold_step sync_hold_update(struct sync_hold *h, int wanted_ms, bool jump, bool live, bool auto_sync,
				       bool sync_now, bool asked);

/* ------------------------------------------------------------------------------------------- local members --- */

/* within this many seconds of the computer's clock, a timecode is taken to be time of day */
#define SYNC_TIME_OF_DAY_WINDOW_S 10.0

/* tc_seconds and tod_seconds are seconds since midnight. True when tc is time of day; *behind_ms how far tc is behind
 * the clock (negative: ahead), across midnight. */
bool sync_is_time_of_day(double tc_seconds, double tod_seconds, double *behind_ms);

/* how a local member's base delay was found */
enum sync_line {
	SYNC_LINE_FIXED,     /* fixed latency mode: N */
	SYNC_LINE_REFERENCE, /* align mode: how far the reference is behind the clock */
	SYNC_LINE_BY_HAND,   /* not known: the nudge only */
};

#define SYNC_NUDGE_LIMIT_MS 5000

/*
 * A local member's delay: the real-time line plus its nudge, held between 0 and max_delay_ms. reference_known: an
 * align mode group has a locked reference whose timecode is time of day, reference_behind_ms how far behind the clock.
 */
int sync_local_delay(enum sync_mode mode, int fixed_latency_ms, bool reference_known, double reference_behind_ms,
		     int nudge_ms, int max_delay_ms, enum sync_line *line);

/*
 * The real-time line, steadied (S11 for local members): a median over the last 5 s of the raw line, and a delay that
 * moves only after the median has been more than half a frame away for 2 s. The raw line is recomputed ten times a
 * second against the wall clock, so it wobbles by a millisecond or two (clock slewing, 29.97 timecode counted in 30s);
 * a delay filter resets its buffer on every change, so a local member must not follow every wobble.
 */
#define SYNC_LINE_SAMPLES 64

struct sync_line_track {
	double samples[SYNC_LINE_SAMPLES];
	uint64_t sample_ns[SYNC_LINE_SAMPLES];
	int next;
	bool has_value; /* value is a settled line */
	double value;
	uint64_t off_since_ns; /* the median has been more than half a frame away from value since then */
};

/* Adds this round's raw line (ms) and returns the steady one. half_frame_ms: half of one frame of OBS's video. */
double sync_line_steady(struct sync_line_track *t, double raw_ms, double half_frame_ms, uint64_t now_ns);
/* Forgets the history (the group's reference or mode changed, or the line became unknown) */
void sync_line_reset(struct sync_line_track *t);

/* the step of the dock's − and + : one frame of OBS's video, or 10 ms for a source with no picture */
int sync_nudge_step(bool has_video, double fps);
int sync_clamp_nudge(int nudge_ms);

/* the filter that delays a local member's picture */
enum sync_filter {
	SYNC_FILTER_NONE,   /* no picture: the audio sync offset only */
	SYNC_FILTER_ASYNC,  /* OBS's "Video Delay (Async)" (async_delay_filter), for async video sources */
	SYNC_FILTER_RENDER, /* OBS's "Render Delay" (gpu_delay), for any other video source */
};

#define SYNC_FILTER_ASYNC_MAX_MS 20000
#define SYNC_FILTER_RENDER_MAX_MS 500
#define SYNC_FILTER_NAME "CTD sync delay"

enum sync_filter sync_filter_for(bool has_video, bool async_video);
const char *sync_filter_id(enum sync_filter filter); /* NULL for none */
/* delay_ms held to what the filter carries; *at_limit set when it had to be */
int sync_filter_clamp(enum sync_filter filter, int delay_ms, bool *at_limit);

/* ------------------------------------------------------------------------------------- CTD Relay feed timing --- */

#define RELAY_TIMING_MAX_FEEDS 40

struct relay_feed_timing {
	char id[96];   /* "landscape", "vertical" or "guest/<slot>" */
	char feed[16]; /* "landscape", "vertical", "guest" */
	char name[96]; /* an extra feed's name, else empty */
	bool online;
	bool measuring;
	bool has_numbers; /* the reader has frames: the numbers below mean something */
	double transit_ms;
	double jitter_ms;
	double fps;
	int64_t arrival_offset_ms;
	int64_t stream_time_ms;
	int64_t received_at;
	char timecode[16]; /* the source timecode Relay sees ("HH:MM:SS:FF"), else empty */
};

struct relay_timing {
	bool enabled;
	int max_feeds;
	int measured_feeds;
	int64_t server_time;
	int count;
	struct relay_feed_timing feeds[RELAY_TIMING_MAX_FEEDS];
};

/* GET /api/v1/profiles/{id}/timing's answer. False when it isn't one. Numbers that aren't finite or don't fit an
 * int64 count as missing. */
bool relay_timing_parse(const char *json, size_t len, struct relay_timing *out);

/* What a refused GET /api/v1/profiles/{id}/timing means (docs/timecode-sync.md), from the answer's HTTP status and its
 * problem document's "code" (may be NULL or empty). */
enum relay_timing_refusal {
	RELAY_TIMING_REFUSAL_FAILED,    /* anything else; 404 unknown_profile: the profile itself went away */
	RELAY_TIMING_REFUSAL_OLD_RELAY, /* any other 404: the route itself, a CTD Relay before API 1.18 */
	RELAY_TIMING_REFUSAL_NO_SCOPE,  /* 403 missing_scope: the connection may not read status (status:read) */
};
enum relay_timing_refusal relay_timing_refusal(long http_code, const char *problem_code);

/* An address from CTD Relay (a pairing's or a scope upgrade's approveUrl) that may be opened in a browser: http:// or
 * https:// with a host, no spaces or control characters. */
bool relay_url_is_web(const char *url);
const struct relay_feed_timing *relay_timing_find(const struct relay_timing *t, const char *id);
/* The feed a CTD Live source plays, by its MediaMTX path: "guest/<slot>" (anywhere in the path) for an extra feed, a
 * last path segment of "landscape" or "vertical" for the profile's own feeds. NULL when none matches. */
const struct relay_feed_timing *relay_timing_find_for_path(const struct relay_timing *t, const char *path);
/* A MediaMTX path that looks like a CTD Relay feed ("guest/<slot>" somewhere in it, or a last segment of "landscape" or
 * "vertical"): worth asking Relay for feed timing, before any has been read. */
bool relay_path_looks_like_feed(const char *path);

/* ------------------------------------------------------------------------------------------------- reasons --- */

enum sync_member_kind {
	SYNC_KIND_TIMECODE, /* a CTD source, measured by its own timecode */
	SYNC_KIND_LOCAL,    /* any other source, never measured */
};

/* why a member isn't measured (or SYNC_REASON_NONE when it is) */
enum sync_reason {
	SYNC_REASON_NONE,
	SYNC_REASON_LOCAL_LINE,      /* a local member on the real-time line */
	SYNC_REASON_LOCAL_BY_HAND,   /* a local member, set by hand: the group's timecode isn't time of day */
	SYNC_REASON_TIMECODE_OFF,    /* a CTD source whose Timecode input is None */
	SYNC_REASON_NO_TIMECODE,     /* no timecode in what it plays (and no Relay timing to say more) */
	SYNC_REASON_RELAY_SEES_NONE, /* Relay sees no timecode in this feed either */
	SYNC_REASON_RELAY_SEES_SEI,  /* Relay sees a timecode in this feed: set the source's Timecode to SEI */
	SYNC_REASON_FEED_OFFLINE,    /* the Relay feed it plays is offline */
};

/*
 * kind; timecode_input: a CTD source's Timecode setting isn't None; timecode_input_sei: it is SEI; locked: its timecode
 * is locked now; relay: the Relay feed it plays (NULL when unknown); line: for a local member.
 */
enum sync_reason sync_member_reason(enum sync_member_kind kind, bool timecode_input, bool timecode_input_sei,
				    bool locked, const struct relay_feed_timing *relay, enum sync_line line);
/* a stable name for the API ("local", "by-hand", "timecode-off", ...); "" for none */
const char *sync_reason_name(enum sync_reason reason);

#ifdef __cplusplus
}
#endif
