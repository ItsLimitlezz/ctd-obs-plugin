/*
 * The "CTD Relay Feed" source (roadmap F1): one feed of a CTD Relay profile, live, as an OBS source with its sound.
 * A profile's own Landscape or Vertical feed, or one of its extra feeds (a remote camera, a guest on a laptop).
 *
 * CTD Relay serves feeds as Low-Latency HLS to tokens with feeds:watch (ctd-relay docs/API.md §10 and §18). The
 * engine (src/engine) plays it with FFmpeg's hls demuxer, as plain HLS, about 3 s behind; the token goes in the
 * Authorization header of every request and nowhere else (not in a URL, not in a setting, never in the log).
 *
 * - The source's settings name the profile and the feed, and the feed's name for the card. Nothing secret: the token
 *   is CTD OBS's own connection to CTD Relay (the CTD Relay dock), read when the player starts.
 * - It plays only while OBS shows it (show/hide: program, preview, a projector, its properties). Hidden, nothing
 *   runs and no player is held open on Relay, which counts players per feed.
 * - When it can't play, it says why on a card in the picture and in its properties, and asks again with a bounded
 *   backoff (relay-feed-core.c). The one problem a click can fix here, a connection that may not watch feeds, gets
 *   an "Allow video" button: it asks CTD Relay to add feeds:watch to the same token (API v1.18 scope upgrade).
 * - Pictures and sound go to OBS paced, through the engine's bounded queue (an HLS segment decodes in a burst).
 * - Timecode sync (F6, docs/timecode-sync.md): with Timecode set to SEI and a Sync group named, it joins that group
 *   like a CTD Live source (get_sync / set_sync for src/obs/sync-groups.c); the group delay rides the same queue.
 * - Scale to the canvas (docs/relay-feed.md): when OBS renders in software (a server without a GPU), each picture is
 *   scaled down to what the canvases need on the source's own thread before OBS gets it (rf_fit_size), so llvmpipe
 *   uploads, converts and scales a 1280x720 picture instead of a 1920x1080 one. Same pixel format (I420 / NV12).
 */

#include <obs-module.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <libavutil/frame.h>
#include <libswscale/swscale.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../engine/engine.h"
#include "../http-client.h"
#include "../multistream.h"
#include "../supervised-core.h"
#include "loss-card.h"
#include "relay-feed-core.h"
#include "sync-groups.h"

#define S_PROFILE    "profile"    /* the CTD Relay profile id */
#define S_FEED       "feed"       /* "landscape", "vertical" or "guest/<slot>" */
#define S_FEED_LABEL "feed_label" /* not shown: the feed's name as it was when chosen, for the card */
#define S_TIMECODE   "timecode_input" /* F6: CTD_TIMECODE_NONE or CTD_TIMECODE_SEI, as the CTD Live source's */
#define S_SYNC_GROUP "sync_group"     /* F6: a sync group's name; empty for none */
#define S_SCALE      "scale_to_canvas" /* enum rf_scale_mode: Auto (on without a GPU), On, Off */

#define FEED_SCOPE      "feeds:watch"
#define CARD_RESEND_NS  (2000000000ull)
#define HOLD_MS         1500
#define DRIFT_CAP_MS    3000 /* HLS arrives a segment (1 s) at a time: early frames are normal, not drift */
#define STALL_S         6    /* a playlist reload plus a segment, with room */
#define DELAY_CAP_MB    256  /* the pacing queue's hard limit (about 1.3 s of 1080p) */
#define GROUP_DELAY_CAP_MB 1024 /* F6: in a sync group the queue also holds the group delay (up to 5 s) */
#define CANVAS_LOOK_NS  (1000000000ull) /* scale to the canvas: how often the canvases' sizes are looked at again */

struct rf_source {
	obs_source_t *source;

	pthread_mutex_t mutex; /* guards the strings and feed below */
	char *profile_id;
	struct rf_feed feed;
	char *feed_label;
	char *name;
	char detail[256]; /* what Relay said (the codec guard's message), for the properties */
	char *sync_group; /* F6 */

	/* One worker thread for the source's life: it idles while the source is hidden and runs a player while it is
	 * shown. show and hide come on OBS's graphics thread, so they only flip showing and wake or stop the player;
	 * nothing there waits for a thread. */
	pthread_mutex_t engine_mutex;
	struct ctd_engine *engine; /* the running player, or NULL */
	pthread_t thread;
	bool thread_running;
	os_event_t *wake;       /* auto-reset: shown, or quitting */
	volatile bool showing;  /* OBS shows it somewhere */
	volatile bool quitting; /* the source is being destroyed */

	volatile long state;      /* enum rf_state */
	volatile long transport;  /* TRANSPORT_*: what the last attempt used, for the log */
	volatile long generation; /* ms_access_generation() the player last used */

	/* F6 timecode sync */
	volatile long timecode_source; /* enum ctd_timecode_source: none or SEI */
	volatile long sync_delay_ms;   /* the group delay handed out last (carried to every new player) */

	/* engine thread only */
	struct loss_card card;
	enum rf_state card_state;
	uint64_t card_sent_ns;
	unsigned probe_failures;
	volatile long video_cx, video_cy;

	/* scale to the canvas: the setting (any thread), then the engine thread's own */
	volatile long scale_mode; /* enum rf_scale_mode */
	struct SwsContext *sws;
	AVFrame *scaled;            /* the scaled picture, reused (OBS copies what it is given) */
	uint64_t canvas_look_ns;    /* when the canvases' sizes were last looked at */
	int canvas_w, canvas_h;     /* OBS's base size */
	int vertical_w, vertical_h; /* the vertical canvas's, 0 while it is off */
	int scale_logged_w, scale_logged_h, scale_logged_from_w, scale_logged_from_h;
};

#ifdef __GNUC__
__attribute__((format(printf, 3, 4)))
#endif
static void
rf_log(struct rf_source *ctx, int level, const char *format, ...)
{
	char name[128];
	pthread_mutex_lock(&ctx->mutex);
	snprintf(name, sizeof(name), "%s", ctx->name ? ctx->name : "");
	pthread_mutex_unlock(&ctx->mutex);
	struct dstr message = {0};
	va_list args;
	va_start(args, format);
	dstr_vprintf(&message, format, args);
	va_end(args);
	blog(level, "[CTD] relay-feed: %s: %s", name, message.array ? message.array : "");
	dstr_free(&message);
}

static enum rf_state get_state(struct rf_source *ctx)
{
	return (enum rf_state)os_atomic_load_long(&ctx->state);
}

/* ------------------------------------------------------------------- card -- */

/* The card with the state's title over the feed's name, at the feed's own size (so the layout doesn't move). */
static void show_card(struct rf_source *ctx)
{
	const enum rf_state state = get_state(ctx);
	pthread_mutex_lock(&ctx->mutex);
	char *label = bstrdup(ctx->feed_label && *ctx->feed_label ? ctx->feed_label : (ctx->name ? ctx->name : ""));
	const bool vertical = ctx->feed.kind == RF_FEED_VERTICAL;
	pthread_mutex_unlock(&ctx->mutex);

	uint32_t cx = (uint32_t)os_atomic_load_long(&ctx->video_cx);
	uint32_t cy = (uint32_t)os_atomic_load_long(&ctx->video_cy);
	if (!cx || !cy) {
		cx = vertical ? 1080 : 1920;
		cy = vertical ? 1920 : 1080;
	}
	if (!ctx->card.pixels || ctx->card.width != cx || ctx->card.height != cy || ctx->card_state != state) {
		loss_card_build(&ctx->card, cx, cy, rf_card_title(state), label, NULL);
		ctx->card_state = state;
	}
	bfree(label);
	if (!ctx->card.pixels)
		return;

	struct obs_source_frame frame = {0};
	frame.format = VIDEO_FORMAT_BGRA;
	frame.width = ctx->card.width;
	frame.height = ctx->card.height;
	frame.data[0] = ctx->card.pixels;
	frame.linesize[0] = ctx->card.width * 4;
	frame.full_range = true;
	frame.timestamp = os_gettime_ns();
	obs_source_output_video(ctx->source, &frame);
	ctx->card_sent_ns = frame.timestamp;
}

/* engine thread: a new state; the card shows it at once if it is up */
static void set_state(struct rf_source *ctx, enum rf_state state, const char *detail)
{
	const enum rf_state old = (enum rf_state)os_atomic_set_long(&ctx->state, (long)state);
	pthread_mutex_lock(&ctx->mutex);
	snprintf(ctx->detail, sizeof(ctx->detail), "%s", detail ? detail : "");
	pthread_mutex_unlock(&ctx->mutex);
	if (old == state)
		return;
	rf_log(ctx, state == RF_STATE_LIVE || state == RF_STATE_CONNECTING ? LOG_INFO : LOG_WARNING, "%s → %s",
	       rf_state_name(old), rf_state_name(state));
	if (ctx->card_sent_ns)
		show_card(ctx); /* the card is up: redraw it with the new title */
	obs_source_update_properties(ctx->source);
}

/* ----------------------------------------------------- engine callbacks -- */

static uint64_t engine_now(void)
{
	return os_gettime_ns();
}

static void engine_log(void *opaque, enum ctd_log_level level, const char *message)
{
	static const int levels[] = {LOG_ERROR, LOG_WARNING, LOG_INFO, LOG_DEBUG};
	rf_log(opaque, level >= CTD_LOG_ERROR && level <= CTD_LOG_DEBUG ? levels[level] : LOG_INFO, "%s", message);
}

/* ------------------------------------------------------ scale to canvas -- */

/* OBS renders in software (Mesa llvmpipe and the like: a server without a GPU), as supervised mode tells it
 * (sv_renderer_is_software): -1 until OBS's renderer is known, then 0 or 1. Read once, by learn_renderer. */
static volatile long software_rendering = -1;

/* any thread: what learn_renderer found (false while it isn't known); never waits for the graphics lock */
static bool renderer_is_software(void)
{
	return os_atomic_load_long(&software_rendering) == 1;
}

/* creating a source or its properties (never the engine thread: llvmpipe holds the graphics lock for most of a frame) */
static bool learn_renderer(void)
{
	long known = os_atomic_load_long(&software_rendering);
	if (known >= 0)
		return known == 1;
	obs_enter_graphics();
	const char *renderer = gs_get_renderer();
	char name[SV_RENDERER_NAME_MAX + 1];
	sv_renderer_name(renderer, name, sizeof(name));
	obs_leave_graphics();
	if (!*name)
		return false; /* graphics aren't up yet: ask again next time */
	known = sv_renderer_is_software(name) ? 1 : 0;
	if (os_atomic_set_long(&software_rendering, known) < 0 && known)
		blog(LOG_INFO,
		     "[CTD] relay-feed: software rendering (%s): CTD Relay Feed sources scale their pictures down to the "
		     "canvas before OBS draws them (Scale to the canvas: Auto)",
		     name);
	return known == 1;
}

struct find_vertical {
	obs_canvas_t *main;
	int width, height;
};

static bool find_vertical(void *param, obs_canvas_t *canvas)
{
	struct find_vertical *f = param;
	struct obs_video_info ovi = {0};
	/* the vertical canvas built into CTD OBS: taller than wide, not the main one; switched off, it has no video */
	if (canvas != f->main && obs_canvas_get_video_info(canvas, &ovi) && ovi.base_height > ovi.base_width) {
		f->width = (int)ovi.base_width;
		f->height = (int)ovi.base_height;
		return false;
	}
	return true;
}

/* engine thread: the canvases' sizes, looked at once a second (a new profile, obs_reset_video, the vertical switch) */
static void look_at_canvases(struct rf_source *ctx)
{
	const uint64_t now = os_gettime_ns();
	if (ctx->canvas_look_ns && now - ctx->canvas_look_ns < CANVAS_LOOK_NS)
		return;
	ctx->canvas_look_ns = now;
	struct obs_video_info ovi;
	if (obs_get_video_info(&ovi)) { /* resetting, it may have none for a moment: keep the last */
		ctx->canvas_w = (int)ovi.base_width;
		ctx->canvas_h = (int)ovi.base_height;
	}
	/* the vertical canvas only while it is switched on (ctd_vertical_get_enabled: an atomic read, any thread). Its
	 * switch goes off before its video is torn down, and obs_canvas_get_video_info reads the canvas's video without
	 * a lock, so it is never read once the switch is off. A canvas without the switch never drops its video. */
	calldata_t cd = {0};
	calldata_set_bool(&cd, "enabled", true);
	const bool called = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_get_enabled", &cd);
	const bool vertical_on = !called || calldata_bool(&cd, "enabled");
	calldata_free(&cd);
	struct find_vertical f = {obs_get_main_canvas(), 0, 0};
	if (vertical_on)
		obs_enum_canvases(find_vertical, &f);
	obs_canvas_release(f.main);
	ctx->vertical_w = f.width;
	ctx->vertical_h = f.height;
}

static void log_scale(struct rf_source *ctx, const AVFrame *picture, int width, int height)
{
	if (ctx->scale_logged_w == width && ctx->scale_logged_h == height &&
	    ctx->scale_logged_from_w == picture->width && ctx->scale_logged_from_h == picture->height)
		return;
	ctx->scale_logged_w = width;
	ctx->scale_logged_h = height;
	ctx->scale_logged_from_w = picture->width;
	ctx->scale_logged_from_h = picture->height;
	if (width)
		rf_log(ctx, LOG_INFO, "scaling %dx%d to %dx%d for the canvas (%dx%d%s)", picture->width,
		       picture->height, width, height, ctx->canvas_w, ctx->canvas_h,
		       ctx->vertical_h ? ", and the vertical canvas" : "");
	else
		rf_log(ctx, LOG_INFO, "%dx%d goes to OBS as it is (the canvas is %dx%d%s)", picture->width,
		       picture->height, ctx->canvas_w, ctx->canvas_h,
		       ctx->vertical_h ? ", with the vertical canvas" : "");
}

/* engine thread: the picture scaled down to what the canvases need, in the same pixel format; NULL to send it as it
 * is (small enough already, or it can't be scaled) */
static const AVFrame *scale_picture(struct rf_source *ctx, const AVFrame *picture)
{
	look_at_canvases(ctx);
	int width = 0, height = 0;
	const enum AVPixelFormat format = (enum AVPixelFormat)picture->format;
	if (!rf_fit_size(picture->width, picture->height, ctx->canvas_w, ctx->canvas_h, ctx->vertical_w,
			 ctx->vertical_h, &width, &height) ||
	    !sws_isSupportedInput(format) || !sws_isSupportedOutput(format)) {
		log_scale(ctx, picture, 0, 0);
		return NULL;
	}
	if (!ctx->scaled || ctx->scaled->width != width || ctx->scaled->height != height ||
	    ctx->scaled->format != picture->format) {
		av_frame_free(&ctx->scaled);
		ctx->scaled = av_frame_alloc();
		if (!ctx->scaled)
			return NULL;
		ctx->scaled->width = width;
		ctx->scaled->height = height;
		ctx->scaled->format = picture->format;
		if (av_frame_get_buffer(ctx->scaled, 0) < 0) {
			av_frame_free(&ctx->scaled);
			return NULL;
		}
	}
	/* bilinear over the whole picture (swscale widens the filter for a downscale): cheap, and no aliasing */
	ctx->sws = sws_getCachedContext(ctx->sws, picture->width, picture->height, format, width, height, format,
					SWS_BILINEAR, NULL, NULL, NULL);
	if (!ctx->sws)
		return NULL;
	sws_scale(ctx->sws, (const uint8_t *const *)picture->data, picture->linesize, 0, picture->height,
		  ctx->scaled->data, ctx->scaled->linesize);
	ctx->scaled->color_range = picture->color_range;
	log_scale(ctx, picture, width, height);
	return ctx->scaled;
}

/* engine thread, once a player has ended: nothing scaled is kept while the source is hidden */
static void free_scaler(struct rf_source *ctx)
{
	sws_freeContext(ctx->sws);
	ctx->sws = NULL;
	av_frame_free(&ctx->scaled);
	ctx->canvas_look_ns = 0;
	ctx->scale_logged_w = ctx->scale_logged_h = ctx->scale_logged_from_w = ctx->scale_logged_from_h = 0;
}

static enum video_format obs_format_from_av(enum AVPixelFormat format)
{
	switch (format) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	case AV_PIX_FMT_YUV422P:
	case AV_PIX_FMT_YUVJ422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV444P:
	case AV_PIX_FMT_YUVJ444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_BGRA:
		return VIDEO_FORMAT_BGRA;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

static bool engine_video(void *opaque, const AVFrame *picture, uint64_t timestamp_ns)
{
	struct rf_source *ctx = opaque;
	const enum video_format format = obs_format_from_av(picture->format);
	if (format == VIDEO_FORMAT_NONE)
		return false;
	/* scale to the canvas: before OBS copies it, so OBS (and llvmpipe) only ever handle the smaller picture */
	if (rf_scale_wanted((int)os_atomic_load_long(&ctx->scale_mode), renderer_is_software())) {
		const AVFrame *scaled = scale_picture(ctx, picture);
		if (scaled)
			picture = scaled;
	} else if (ctx->scale_logged_from_w) { /* it was scaling (or looking): turned off */
		if (ctx->scale_logged_w)
			rf_log(ctx, LOG_INFO, "Scale to the canvas is off: %dx%d goes to OBS as it is", picture->width,
			       picture->height);
		free_scaler(ctx);
	}
	struct obs_source_frame out = {0};
	out.format = format;
	out.width = (uint32_t)picture->width;
	out.height = (uint32_t)picture->height;
	out.timestamp = timestamp_ns;
	for (int p = 0; p < AV_NUM_DATA_POINTERS; p++) {
		out.data[p] = picture->data[p];
		out.linesize[p] = (uint32_t)abs(picture->linesize[p]);
	}
	const bool full = picture->color_range == AVCOL_RANGE_JPEG;
	video_format_get_parameters_for_format(VIDEO_CS_DEFAULT, full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL, format,
					       out.color_matrix, out.color_range_min, out.color_range_max);
	out.full_range = full;
	ctx->card_sent_ns = 0;
	obs_source_output_video(ctx->source, &out);
	os_atomic_set_long(&ctx->video_cx, (long)out.width);
	os_atomic_set_long(&ctx->video_cy, (long)out.height);
	return true;
}

static void engine_audio(void *opaque, const float *const planes[2], int frames, uint64_t timestamp_ns)
{
	struct rf_source *ctx = opaque;
	struct obs_source_audio out = {0};
	out.data[0] = (const uint8_t *)planes[0];
	out.data[1] = (const uint8_t *)planes[1];
	out.frames = (uint32_t)frames;
	out.speakers = SPEAKERS_STEREO;
	out.format = AUDIO_FORMAT_FLOAT_PLANAR;
	out.samples_per_sec = 48000;
	out.timestamp = timestamp_ns;
	obs_source_output_audio(ctx->source, &out);
}

static void engine_loss(void *opaque, enum ctd_loss_mode mode, bool waiting)
{
	UNUSED_PARAMETER(mode);
	UNUSED_PARAMETER(waiting);
	struct rf_source *ctx = opaque;
	/* it was live and went quiet: say so (a state from the last probe stays) */
	if (get_state(ctx) == RF_STATE_LIVE)
		set_state(ctx, RF_STATE_RECONNECTING, NULL);
	show_card(ctx);
}

static void engine_state(void *opaque, enum ctd_feed_state state)
{
	struct rf_source *ctx = opaque;
	if (state == CTD_FEED_LIVE) {
		ctx->probe_failures = 0;
		set_state(ctx, RF_STATE_LIVE, NULL);
	}
}

static void engine_tick(void *opaque)
{
	struct rf_source *ctx = opaque;
	const uint64_t now = os_gettime_ns();
	if (ctx->card_sent_ns && now - ctx->card_sent_ns > CARD_RESEND_NS)
		show_card(ctx);
	/* the connection changed (paired, reconnected, a permission approved): ask again now, not at the next retry */
	const long generation = ms_access_generation();
	if (generation != os_atomic_load_long(&ctx->generation)) {
		os_atomic_set_long(&ctx->generation, generation);
		if (get_state(ctx) != RF_STATE_LIVE) {
			ctx->probe_failures = 0;
			pthread_mutex_lock(&ctx->engine_mutex);
			if (ctx->engine)
				ctd_engine_reconnect_now(ctx->engine);
			pthread_mutex_unlock(&ctx->engine_mutex);
		}
	}
}

static int probe_interrupt(void *opaque)
{
	struct rf_source *ctx = opaque;
	return os_atomic_load_bool(&ctx->quitting) || !os_atomic_load_bool(&ctx->showing);
}

enum { TRANSPORT_NONE, TRANSPORT_HLS, TRANSPORT_RTSP };

/* engine thread: says in the log when the source moves between RTSP and HLS (never the address) */
static void note_transport(struct rf_source *ctx, long transport)
{
	if (os_atomic_set_long(&ctx->transport, transport) != transport)
		rf_log(ctx, LOG_INFO, "playing over %s",
		       transport == TRANSPORT_RTSP ? "RTSP/TCP (Relay's rtspReadUrl)" : "HLS");
}

/* engine thread: this attempt goes over RTSP when Relay's listing gives the feed an rtspReadUrl on loopback and it's
 * RTSP's turn (rf_use_rtsp). url gets the address, password included (the engine logs it without); no headers. */
static bool try_rtsp(struct rf_source *ctx, const char *profile, const struct rf_feed *feed, unsigned failures,
		     char *url, size_t url_size, char *headers, size_t headers_size)
{
	char setting[32];
	rf_feed_setting(feed, setting, sizeof(setting));
	char *rtsp = ms_feed_rtsp_read_url(profile, setting);
	bool ok = false;
	if (rtsp && rf_use_rtsp(true, failures) && rf_rtsp_check(rtsp, NULL, 0)) {
		/* only now: on any failure url keeps the HLS address */
		const int n = snprintf(url, url_size, "%s", rtsp);
		ok = n > 0 && (size_t)n < url_size;
		if (headers_size)
			headers[0] = '\0';
	}
	if (rtsp) {
		memset(rtsp, 0, strlen(rtsp)); /* it holds the read password */
		bfree(rtsp);
	}
	if (ok)
		note_transport(ctx, TRANSPORT_RTSP);
	return ok;
}

/* engine thread, before every attempt: what to open, or why not and how long to wait */
static bool engine_open_url(void *opaque, unsigned failures, char *url, size_t url_size, char *headers,
			    size_t headers_size, int *wait_ms)
{
	struct rf_source *ctx = opaque;
	os_atomic_set_long(&ctx->generation, ms_access_generation());

	pthread_mutex_lock(&ctx->mutex);
	char *profile = bstrdup(ctx->profile_id ? ctx->profile_id : "");
	const struct rf_feed feed = ctx->feed;
	pthread_mutex_unlock(&ctx->mutex);

	char *base = NULL, *token = NULL, *chosen = NULL;
	bool go = false;
	if (feed.kind == RF_FEED_NONE || !*profile) {
		set_state(ctx, RF_STATE_IDLE, NULL);
		*wait_ms = rf_wait_ms(RF_STATE_IDLE, failures, 0);
	} else if (!ms_api_access(&base, &token, &chosen)) {
		set_state(ctx, RF_STATE_NOT_CONNECTED, NULL);
		*wait_ms = rf_wait_ms(RF_STATE_NOT_CONNECTED, failures, 0);
	} else if (!rf_live_url(base, profile, &feed, url, url_size)) {
		set_state(ctx, RF_STATE_UNKNOWN_FEED, NULL);
		*wait_ms = rf_wait_ms(RF_STATE_UNKNOWN_FEED, failures, 0);
	} else if (try_rtsp(ctx, profile, &feed, failures, url, url_size, headers, headers_size)) {
		/* Relay offered this feed over RTSP (rtspReadUrl): about a second sooner than HLS, which stays the fallback */
		go = true;
		if (get_state(ctx) != RF_STATE_LIVE && get_state(ctx) != RF_STATE_RECONNECTING)
			set_state(ctx, RF_STATE_CONNECTING, NULL);
		*wait_ms = rf_wait_ms(RF_STATE_CONNECTING, failures + 1, 0);
	} else {
		go = true;
		note_transport(ctx, TRANSPORT_HLS);
		/* The first try goes straight to the player. After a failure, ask once ourselves, because FFmpeg keeps
		 * only "403" or "404" of Relay's answer and the person needs to know which 404. A probe that plays (2xx)
		 * opens a player on Relay that lapses after 15 s; the real one replaces it if the feed is full. */
		if (failures > 0) {
			struct http_probe probe;
			http_probe_get(url, token, probe_interrupt, ctx, &probe);
			const enum rf_state state = rf_classify(probe.http_code, probe.code);
			if (state == RF_STATE_CONNECTING || state == RF_STATE_RECONNECTING) {
				ctx->probe_failures = 0;
				/* a stream that ended keeps its "reconnecting" title until pictures come back */
				if (get_state(ctx) != RF_STATE_RECONNECTING)
					set_state(ctx, RF_STATE_CONNECTING, NULL);
			} else {
				go = false;
				ctx->probe_failures++;
				set_state(ctx, state, probe.detail);
				*wait_ms = rf_wait_ms(state, ctx->probe_failures, probe.retry_after_s);
			}
		} else if (get_state(ctx) != RF_STATE_LIVE && get_state(ctx) != RF_STATE_RECONNECTING) {
			set_state(ctx, RF_STATE_CONNECTING, NULL);
		}
		if (go) {
			const int n = snprintf(headers, headers_size, "Authorization: Bearer %s\r\n", token);
			if (n < 0 || (size_t)n >= headers_size) {
				headers[0] = '\0';
				go = false;
			}
			*wait_ms = rf_wait_ms(RF_STATE_CONNECTING, failures + 1, 0);
		}
	}
	if (!go && url_size)
		url[0] = '\0';
	if (token) {
		memset(token, 0, strlen(token));
		bfree(token);
	}
	bfree(base);
	bfree(chosen);
	bfree(profile);
	return go;
}

/* ------------------------------------------------------------- worker --- */

/* F6: a sync group member's queue holds its group delay as well as the HLS burst */
static int delay_cap_mb(struct rf_source *ctx)
{
	pthread_mutex_lock(&ctx->mutex);
	const bool grouped = ctx->sync_group && *ctx->sync_group;
	pthread_mutex_unlock(&ctx->mutex);
	return grouped ? GROUP_DELAY_CAP_MB : DELAY_CAP_MB;
}

static struct ctd_engine *create_engine(struct rf_source *ctx)
{
	char adapter[16] = "";
	struct obs_video_info ovi;
	if (obs_get_video_info(&ovi))
		snprintf(adapter, sizeof(adapter), "%u", ovi.adapter);
	const struct ctd_engine_config config = {
		.path = "",
		.drift_cap_ms = DRIFT_CAP_MS,
		.reconnect_s = 1,
		.stall_s = STALL_S,
		.decoder = CTD_DECODER_AUTO,
		.gpu_adapter = adapter,
		.pace = true,
	};
	const struct ctd_engine_callbacks callbacks = {
		.opaque = ctx,
		.now_ns = engine_now,
		.video = engine_video,
		.audio = engine_audio,
		.loss = engine_loss,
		.state = engine_state,
		.log = engine_log,
		.tick = engine_tick,
		.open_url = engine_open_url,
	};
	struct ctd_engine *engine = ctd_engine_create(&config, &callbacks);
	if (engine) {
		ctd_engine_set_loss(engine, CTD_LOSS_CARD, HOLD_MS);
		ctd_engine_set_delay(engine, 0, 0, delay_cap_mb(ctx));
		/* F6: the timecode input, and the group delay it already holds (a new player starts on it at once) */
		ctd_engine_set_timecode(engine, (int)os_atomic_load_long(&ctx->timecode_source));
		const long group_ms = os_atomic_load_long(&ctx->sync_delay_ms);
		if (group_ms > 0)
			ctd_engine_set_group_delay(engine, (int)group_ms, true);
	}
	return engine;
}

static void *worker_thread(void *opaque)
{
	struct rf_source *ctx = opaque;
	os_set_thread_name("ctd-relay-feed");
	while (!os_atomic_load_bool(&ctx->quitting)) {
		if (!os_atomic_load_bool(&ctx->showing)) {
			os_event_wait(ctx->wake);
			continue;
		}
		struct ctd_engine *engine = create_engine(ctx);
		if (!engine) {
			os_event_timedwait(ctx->wake, 1000);
			continue;
		}
		ctx->probe_failures = 0;
		const int cap_mb = delay_cap_mb(ctx); /* ctx->mutex is never taken inside engine_mutex */
		pthread_mutex_lock(&ctx->engine_mutex);
		ctx->engine = engine;
		/* F6: a set_sync or settings change between create_engine and here found no player: catch up */
		ctd_engine_set_timecode(engine, (int)os_atomic_load_long(&ctx->timecode_source));
		ctd_engine_set_group_delay(engine, (int)os_atomic_load_long(&ctx->sync_delay_ms), true);
		ctd_engine_set_delay(engine, 0, 0, cap_mb);
		pthread_mutex_unlock(&ctx->engine_mutex);
		/* hidden (or destroyed) between the check and here: hide found no player to stop, so look again */
		if (os_atomic_load_bool(&ctx->showing) && !os_atomic_load_bool(&ctx->quitting)) {
			/* shown again: the card at once, not the last picture from whenever it was hidden */
			const enum rf_state state = get_state(ctx);
			if (state == RF_STATE_LIVE || state == RF_STATE_RECONNECTING)
				os_atomic_set_long(&ctx->state, RF_STATE_CONNECTING);
			show_card(ctx);
			ctd_engine_run(engine);
		}
		pthread_mutex_lock(&ctx->engine_mutex);
		ctx->engine = NULL;
		pthread_mutex_unlock(&ctx->engine_mutex);
		ctd_engine_destroy(engine);
		free_scaler(ctx);
		ctx->card_sent_ns = 0;
		os_atomic_set_long(&ctx->video_cx, 0);
		os_atomic_set_long(&ctx->video_cy, 0);
	}
	return NULL;
}

/* any thread, never waits for more than the engine's lock */
static void stop_player(struct rf_source *ctx)
{
	pthread_mutex_lock(&ctx->engine_mutex);
	if (ctx->engine)
		ctd_engine_stop(ctx->engine);
	pthread_mutex_unlock(&ctx->engine_mutex);
}

/* --------------------------------------------------------- the source --- */

static const char *rf_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("RelayFeed.Name");
}

static void replace_string(char **field, const char *value)
{
	bfree(*field);
	*field = bstrdup(value ? value : "");
}

static void rf_update(void *data, obs_data_t *settings)
{
	struct rf_source *ctx = data;
	struct rf_feed feed;
	rf_parse_feed(obs_data_get_string(settings, S_FEED), &feed);
	const char *profile = obs_data_get_string(settings, S_PROFILE);
	if (!rf_safe_profile_id(profile))
		profile = "";

	pthread_mutex_lock(&ctx->mutex);
	const bool changed = strcmp(ctx->profile_id ? ctx->profile_id : "", profile) != 0 ||
			     feed.kind != ctx->feed.kind || strcmp(feed.slot, ctx->feed.slot) != 0;
	replace_string(&ctx->profile_id, profile);
	ctx->feed = feed;
	replace_string(&ctx->feed_label, obs_data_get_string(settings, S_FEED_LABEL));
	replace_string(&ctx->sync_group, obs_data_get_string(settings, S_SYNC_GROUP));
	pthread_mutex_unlock(&ctx->mutex);
	os_atomic_set_long(&ctx->scale_mode, (long)obs_data_get_int(settings, S_SCALE)); /* from the next picture */
	const int cap_mb = delay_cap_mb(ctx);
	pthread_mutex_lock(&ctx->engine_mutex);
	if (ctx->engine)
		ctd_engine_set_delay(ctx->engine, 0, 0, cap_mb);
	pthread_mutex_unlock(&ctx->engine_mutex);

	/* F6: only none or SEI make sense for HLS (no LTC channel choice here) */
	const long timecode = obs_data_get_int(settings, S_TIMECODE) == CTD_TIMECODE_SEI ? CTD_TIMECODE_SEI
											 : CTD_TIMECODE_NONE;
	if (os_atomic_set_long(&ctx->timecode_source, timecode) != timecode) {
		pthread_mutex_lock(&ctx->engine_mutex);
		if (ctx->engine)
			ctd_engine_set_timecode(ctx->engine, (int)timecode);
		pthread_mutex_unlock(&ctx->engine_mutex);
	}

	/* another feed: the player reads the feed at every attempt, so ending this session is enough */
	if (changed) {
		os_atomic_set_long(&ctx->state, RF_STATE_CONNECTING);
		pthread_mutex_lock(&ctx->engine_mutex);
		if (ctx->engine)
			ctd_engine_reconnect_now(ctx->engine);
		pthread_mutex_unlock(&ctx->engine_mutex);
	}
}

/* graphics thread */
static void rf_show(void *data)
{
	struct rf_source *ctx = data;
	os_atomic_set_bool(&ctx->showing, true);
	os_event_signal(ctx->wake);
}

/* graphics thread: nothing plays, and no player is held open on Relay, while nothing shows it */
static void rf_hide(void *data)
{
	struct rf_source *ctx = data;
	os_atomic_set_bool(&ctx->showing, false);
	stop_player(ctx);
}

static void source_renamed(void *data, calldata_t *cd)
{
	struct rf_source *ctx = data;
	pthread_mutex_lock(&ctx->mutex);
	replace_string(&ctx->name, calldata_string(cd, "new_name"));
	pthread_mutex_unlock(&ctx->mutex);
}

/* proc "ctd_relay_feed_state" (out string state, out string text, out string profile, out string feed): for the CTD
 * Relay · Feeds dock and CTD OBS. state is rf_state_name; text the explanation for people. */
static void proc_state(void *data, calldata_t *cd)
{
	struct rf_source *ctx = data;
	const enum rf_state state = get_state(ctx);
	pthread_mutex_lock(&ctx->mutex);
	struct dstr text = {0};
	dstr_copy(&text, obs_module_text(rf_state_text_key(state)));
	if (*ctx->detail)
		dstr_catf(&text, " (%s)", ctx->detail);
	char setting[32];
	rf_feed_setting(&ctx->feed, setting, sizeof(setting));
	calldata_set_string(cd, "profile", ctx->profile_id ? ctx->profile_id : "");
	pthread_mutex_unlock(&ctx->mutex);
	calldata_set_string(cd, "state", os_atomic_load_bool(&ctx->showing) ? rf_state_name(state) : "hidden");
	calldata_set_string(cd, "text", text.array ? text.array : "");
	calldata_set_string(cd, "feed", setting);
	dstr_free(&text);
}

/* "void get_sync(in ptr info)": what the sync group manager needs this round (F6, as the CTD Live source's) */
static void proc_get_sync(void *data, calldata_t *cd)
{
	struct rf_source *ctx = data;
	struct ctd_sync_info *info = calldata_ptr(cd, "info");
	if (!info)
		return;
	memset(info, 0, sizeof(*info));
	pthread_mutex_lock(&ctx->mutex);
	snprintf(info->group, sizeof(info->group), "%s", ctx->sync_group ? ctx->sync_group : "");
	snprintf(info->relay_profile, sizeof(info->relay_profile), "%s", ctx->profile_id ? ctx->profile_id : "");
	rf_feed_setting(&ctx->feed, info->relay_feed, sizeof(info->relay_feed));
	pthread_mutex_unlock(&ctx->mutex);
	info->timecode_input = (int)os_atomic_load_long(&ctx->timecode_source);
	info->delay_ms = (int)os_atomic_load_long(&ctx->sync_delay_ms);
	struct ctd_engine_stats st;
	bool running = false;
	pthread_mutex_lock(&ctx->engine_mutex);
	if (ctx->engine) {
		ctd_engine_get_stats(ctx->engine, &st);
		running = true;
	}
	pthread_mutex_unlock(&ctx->engine_mutex);
	if (!running)
		return; /* hidden: no player, so no timecode; the manager freewheels it */
	const struct ctd_timecode *tc = &st.timecode;
	info->engine = true;
	info->timecode = tc->locked && tc->clock_ns;
	info->pinned = tc->clock_ns != 0;
	const int base = tc->fps > 30.5 ? (int)lround(tc->fps) : tc->fps > 29 ? 30 : tc->fps > 24.5 ? 25 : 24;
	info->tc_seconds = tc->hours * 3600.0 + tc->minutes * 60.0 + tc->seconds + (double)tc->frames / base;
	info->pin_ns = tc->clock_ns;
	info->fps = tc->fps;
	info->settled = st.delay_settled;
	if (tc->locked)
		snprintf(info->timecode_text, sizeof(info->timecode_text), "%02d:%02d:%02d%c%02d", tc->hours,
			 tc->minutes, tc->seconds, tc->drop_frame ? ';' : ':', tc->frames);
}

/* "void set_sync(...)": the manager's word for this round: the group delay, applied when apply is set (at once when
 * jump is) */
static void proc_set_sync(void *data, calldata_t *cd)
{
	struct rf_source *ctx = data;
	if (!calldata_bool(cd, "apply"))
		return;
	const long delay_ms = (long)calldata_int(cd, "delay_ms");
	os_atomic_set_long(&ctx->sync_delay_ms, delay_ms);
	const bool jump = calldata_bool(cd, "jump");
	pthread_mutex_lock(&ctx->engine_mutex);
	if (ctx->engine)
		ctd_engine_set_group_delay(ctx->engine, (int)delay_ms, jump);
	pthread_mutex_unlock(&ctx->engine_mutex);
}

static void *rf_create(obs_data_t *settings, obs_source_t *source)
{
	struct rf_source *ctx = bzalloc(sizeof(*ctx));
	ctx->source = source;
	pthread_mutex_init(&ctx->mutex, NULL);
	pthread_mutex_init(&ctx->engine_mutex, NULL);
	ctx->name = bstrdup(obs_source_get_name(source));
	ctx->state = RF_STATE_CONNECTING;
	ctx->generation = ms_access_generation();
	learn_renderer(); /* known before the first picture (OBS's renderer, read once) */
	rf_update(ctx, settings);
	if (os_event_init(&ctx->wake, OS_EVENT_TYPE_AUTO) == 0 &&
	    pthread_create(&ctx->thread, NULL, worker_thread, ctx) == 0)
		ctx->thread_running = true;
	signal_handler_connect(obs_source_get_signal_handler(source), "rename", source_renamed, ctx);
	proc_handler_add(
		obs_source_get_proc_handler(source),
		"void ctd_relay_feed_state(out string state, out string text, out string profile, out string feed)",
		proc_state, ctx);
	proc_handler_t *ph = obs_source_get_proc_handler(source);
	proc_handler_add(ph, "void get_sync(in ptr info)", proc_get_sync, ctx);
	proc_handler_add(
		ph,
		"void set_sync(in int delay_ms, in bool apply, in bool jump, in int state, in float offset_ms, "
		"in bool reference)",
		proc_set_sync, ctx);
	return ctx;
}

static void rf_destroy(void *data)
{
	struct rf_source *ctx = data;
	signal_handler_disconnect(obs_source_get_signal_handler(ctx->source), "rename", source_renamed, ctx);
	os_atomic_set_bool(&ctx->quitting, true);
	stop_player(ctx);
	if (ctx->wake)
		os_event_signal(ctx->wake);
	if (ctx->thread_running)
		pthread_join(ctx->thread, NULL);
	if (ctx->wake)
		os_event_destroy(ctx->wake);
	loss_card_free(&ctx->card);
	free_scaler(ctx);
	bfree(ctx->profile_id);
	bfree(ctx->feed_label);
	bfree(ctx->sync_group);
	bfree(ctx->name);
	pthread_mutex_destroy(&ctx->mutex);
	pthread_mutex_destroy(&ctx->engine_mutex);
	bfree(ctx);
}

static void rf_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, S_PROFILE, "");
	obs_data_set_default_string(settings, S_FEED, "landscape");
	obs_data_set_default_string(settings, S_FEED_LABEL, "");
	obs_data_set_default_int(settings, S_TIMECODE, CTD_TIMECODE_NONE);
	obs_data_set_default_string(settings, S_SYNC_GROUP, "");
	obs_data_set_default_int(settings, S_SCALE, RF_SCALE_AUTO);
}

/* -------------------------------------------------------- properties --- */

static const char *profile_name(obs_data_array_t *profiles, const char *id)
{
	for (size_t i = 0; profiles && i < obs_data_array_count(profiles); i++) {
		obs_data_t *item = obs_data_array_item(profiles, i);
		const bool match = strcmp(obs_data_get_string(item, "id"), id) == 0;
		const char *name = obs_data_get_string(item, "name");
		obs_data_release(item); /* the array keeps it alive */
		if (match)
			return *name ? name : id;
	}
	return NULL;
}

/* the feeds of a profile: Landscape, Vertical, then its extra feeds by name */
static void fill_feeds(obs_property_t *list, const struct ms_snapshot *snap, const char *profile, const char *current,
		       const char *current_label)
{
	obs_property_list_clear(list);
	obs_property_list_add_string(list, obs_module_text("RelayFeed.Feed.Landscape"), "landscape");
	obs_property_list_add_string(list, obs_module_text("RelayFeed.Feed.Vertical"), "vertical");
	bool have_current = !current || !*current || strcmp(current, "landscape") == 0 ||
			    strcmp(current, "vertical") == 0;
	obs_data_t *guests = snap->guest_feeds && profile && *profile ? obs_data_get_obj(snap->guest_feeds, profile)
								      : NULL;
	obs_data_array_t *items = guests ? obs_data_get_array(guests, "guestFeeds") : NULL;
	for (size_t i = 0; items && i < obs_data_array_count(items); i++) {
		obs_data_t *item = obs_data_array_item(items, i);
		struct rf_feed feed = {RF_FEED_GUEST, ""};
		snprintf(feed.slot, sizeof(feed.slot), "%s", obs_data_get_string(item, "slot"));
		char setting[32];
		rf_feed_setting(&feed, setting, sizeof(setting));
		struct rf_feed check;
		if (rf_parse_feed(setting, &check)) {
			struct dstr label = {0};
			dstr_printf(&label,
				    obs_module_text(obs_data_get_bool(item, "online") ? "RelayFeed.Feed.ExtraOnline"
										      : "RelayFeed.Feed.Extra"),
				    obs_data_get_string(item, "name"));
			obs_property_list_add_string(list, label.array, setting);
			dstr_free(&label);
			if (current && strcmp(current, setting) == 0)
				have_current = true;
		}
		obs_data_release(item);
	}
	obs_data_array_release(items);
	obs_data_release(guests);
	if (!have_current) {
		/* removed on Relay, or not listed yet: keep it choosable */
		struct dstr label = {0};
		dstr_printf(&label, obs_module_text("RelayFeed.Feed.Extra"),
			    current_label && *current_label ? current_label : current);
		obs_property_list_add_string(list, label.array, current);
		dstr_free(&label);
	}
}

static bool profile_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	struct ms_snapshot snap;
	ms_snapshot_get(&snap);
	fill_feeds(obs_properties_get(props, S_FEED), &snap, obs_data_get_string(settings, S_PROFILE),
		   obs_data_get_string(settings, S_FEED), obs_data_get_string(settings, S_FEED_LABEL));
	ms_snapshot_free(&snap);
	return true;
}

/* The feed's name for its card: "Main - Landscape", or the extra feed's own name ("Remote cam 1"). Empty when the
 * snapshot doesn't know it. */
static void feed_label(const struct ms_snapshot *snap, const char *profile, const char *feed, struct dstr *out)
{
	dstr_copy(out, "");
	struct rf_feed parsed;
	if (!rf_parse_feed(feed, &parsed))
		return;
	if (parsed.kind != RF_FEED_GUEST) {
		const char *name = profile_name(snap->profiles, profile);
		dstr_printf(out,
			    obs_module_text(parsed.kind == RF_FEED_VERTICAL ? "RelayFeed.Label.Vertical"
									    : "RelayFeed.Label.Landscape"),
			    name ? name : profile);
		return;
	}
	obs_data_t *guests = snap->guest_feeds ? obs_data_get_obj(snap->guest_feeds, profile) : NULL;
	obs_data_array_t *items = guests ? obs_data_get_array(guests, "guestFeeds") : NULL;
	for (size_t i = 0; items && i < obs_data_array_count(items); i++) {
		obs_data_t *item = obs_data_array_item(items, i);
		if (strcmp(obs_data_get_string(item, "slot"), parsed.slot) == 0)
			dstr_copy(out, obs_data_get_string(item, "name"));
		obs_data_release(item);
	}
	obs_data_array_release(items);
	obs_data_release(guests);
}

/* the feed's name, kept with the settings so the card can name it while Relay can't be asked */
static bool feed_modified(void *data, obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(data);
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct ms_snapshot snap;
	ms_snapshot_get(&snap);
	struct dstr label = {0};
	feed_label(&snap, obs_data_get_string(settings, S_PROFILE), obs_data_get_string(settings, S_FEED), &label);
	if (label.array && *label.array)
		obs_data_set_string(settings, S_FEED_LABEL, label.array);
	dstr_free(&label);
	ms_snapshot_free(&snap);
	return false;
}

static bool allow_video_clicked(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	UNUSED_PARAMETER(data);
	ms_request_scopes(FEED_SCOPE, obs_module_text("RelayFeed.Allow.Reason"));
	return false; /* the properties reload when the state changes */
}

static obs_properties_t *rf_properties(void *data)
{
	struct rf_source *ctx = data;
	obs_properties_t *props = obs_properties_create();
	struct ms_snapshot snap;
	ms_snapshot_get(&snap);

	obs_data_t *settings = ctx ? obs_source_get_settings(ctx->source) : NULL;
	const char *profile = settings ? obs_data_get_string(settings, S_PROFILE) : "";
	const char *feed = settings ? obs_data_get_string(settings, S_FEED) : "landscape";
	const char *label = settings ? obs_data_get_string(settings, S_FEED_LABEL) : "";

	if (snap.link != MS_CONNECTED) {
		obs_property_t *p = obs_properties_add_text(
			props, "not_connected", obs_module_text("RelayFeed.State.NotConnected"), OBS_TEXT_INFO);
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);
	}

	obs_property_t *profiles = obs_properties_add_list(props, S_PROFILE, obs_module_text("RelayFeed.Profile"),
							   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	bool have_profile = !*profile;
	for (size_t i = 0; snap.profiles && i < obs_data_array_count(snap.profiles); i++) {
		obs_data_t *item = obs_data_array_item(snap.profiles, i);
		const char *id = obs_data_get_string(item, "id");
		const char *name = obs_data_get_string(item, "name");
		if (rf_safe_profile_id(id)) {
			obs_property_list_add_string(profiles, *name ? name : id, id);
			have_profile = have_profile || strcmp(id, profile) == 0;
		}
		obs_data_release(item);
	}
	if (!have_profile)
		obs_property_list_add_string(profiles, profile, profile);
	obs_property_set_modified_callback(profiles, profile_modified);

	obs_property_t *feeds = obs_properties_add_list(props, S_FEED, obs_module_text("RelayFeed.Feed"),
							OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	fill_feeds(feeds, &snap, profile, feed, label);
	obs_property_set_modified_callback2(feeds, feed_modified, ctx);

	/* the loop: this OBS's own feed inside the canvas that sends it */
	struct rf_feed parsed;
	rf_parse_feed(feed, &parsed);
	if (rf_is_feedback(profile, &parsed, snap.profile_id, "landscape") ||
	    rf_is_feedback(profile, &parsed, snap.profile_id, "vertical")) {
		struct dstr text = {0};
		const char *shown = profile_name(snap.profiles, profile);
		dstr_printf(&text,
			    obs_module_text(parsed.kind == RF_FEED_VERTICAL ? "RelayFeed.Loop.Vertical"
									    : "RelayFeed.Loop.Landscape"),
			    shown ? shown : profile);
		obs_property_t *p = obs_properties_add_text(props, "loop_warning", text.array, OBS_TEXT_INFO);
		obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);
		dstr_free(&text);
	}

	/* what it is doing now, and why */
	if (ctx) {
		const enum rf_state state = get_state(ctx);
		struct dstr text = {0};
		pthread_mutex_lock(&ctx->mutex);
		dstr_printf(&text, "%s", obs_module_text(rf_state_text_key(state)));
		if (*ctx->detail)
			dstr_catf(&text, "\n%s", ctx->detail);
		pthread_mutex_unlock(&ctx->mutex);
		obs_property_t *p = obs_properties_add_text(props, "state", text.array, OBS_TEXT_INFO);
		obs_property_text_set_info_type(p, state == RF_STATE_LIVE || state == RF_STATE_CONNECTING
							   ? OBS_TEXT_INFO_NORMAL
							   : OBS_TEXT_INFO_WARNING);
		dstr_free(&text);
	}

	/* "Allow video": the same token asks for feeds:watch (no new pairing) */
	const bool need_video = (ctx && get_state(ctx) == RF_STATE_NEED_VIDEO) ||
				(snap.link == MS_CONNECTED && !ms_snapshot_has_scope(&snap, FEED_SCOPE));
	if (need_video) {
		if (snap.upgrade_state == MS_UPGRADE_PENDING && *snap.upgrade_approve_url) {
			struct dstr text = {0};
			dstr_printf(&text, obs_module_text("RelayFeed.Allow.Pending"), snap.upgrade_approve_url,
				    snap.upgrade_approve_url);
			obs_properties_add_text(props, "allow_pending", text.array, OBS_TEXT_INFO);
			dstr_free(&text);
		} else {
			if (snap.upgrade_state == MS_UPGRADE_DENIED || snap.upgrade_state == MS_UPGRADE_EXPIRED ||
			    snap.upgrade_state == MS_UPGRADE_FAILED) {
				struct dstr text = {0};
				dstr_copy(&text, obs_module_text(snap.upgrade_state == MS_UPGRADE_DENIED
									 ? "RelayFeed.Allow.Denied"
								 : snap.upgrade_state == MS_UPGRADE_EXPIRED
									 ? "RelayFeed.Allow.Expired"
									 : "RelayFeed.Allow.Failed"));
				if (snap.upgrade_state == MS_UPGRADE_FAILED && *snap.upgrade_message)
					dstr_catf(&text, " %s", snap.upgrade_message);
				obs_property_t *p =
					obs_properties_add_text(props, "allow_result", text.array, OBS_TEXT_INFO);
				obs_property_text_set_info_type(p, OBS_TEXT_INFO_WARNING);
				dstr_free(&text);
			}
			obs_properties_add_button2(props, "allow_video", obs_module_text("RelayFeed.Allow.Button"),
						   allow_video_clicked, ctx);
		}
	}

	/* F6: timecode sync, as the CTD Live source's */
	obs_property_t *tc = obs_properties_add_list(props, S_TIMECODE, obs_module_text("Source.Prop.Timecode"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(tc, obs_module_text("Source.Timecode.None"), CTD_TIMECODE_NONE);
	obs_property_list_add_int(tc, obs_module_text("Source.Timecode.Sei"), CTD_TIMECODE_SEI);
	obs_property_set_long_description(tc, obs_module_text("RelayFeed.Timecode.Description"));
	obs_property_t *group = obs_properties_add_text(props, S_SYNC_GROUP, obs_module_text("Source.Prop.SyncGroup"),
							OBS_TEXT_DEFAULT);
	obs_property_set_long_description(group, obs_module_text("Source.SyncGroup.Description"));

	/* scale to the canvas: Auto is on only when OBS renders in software (no GPU) */
	obs_property_t *scale = obs_properties_add_list(props, S_SCALE, obs_module_text("RelayFeed.Scale"),
							OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(
		scale, obs_module_text(learn_renderer() ? "RelayFeed.Scale.AutoOn" : "RelayFeed.Scale.AutoOff"),
		RF_SCALE_AUTO);
	obs_property_list_add_int(scale, obs_module_text("RelayFeed.Scale.On"), RF_SCALE_ON);
	obs_property_list_add_int(scale, obs_module_text("RelayFeed.Scale.Off"), RF_SCALE_OFF);
	obs_property_set_long_description(scale, obs_module_text("RelayFeed.Scale.Description"));

	obs_properties_add_text(props, "help", obs_module_text("RelayFeed.Help"), OBS_TEXT_INFO);
	obs_data_release(settings);
	ms_snapshot_free(&snap);
	return props;
}

struct obs_source_info ctd_relay_feed_source_info = {
	.id = "ctd_relay_feed_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = rf_get_name,
	.create = rf_create,
	.destroy = rf_destroy,
	.update = rf_update,
	.get_defaults = rf_defaults,
	.get_properties = rf_properties,
	.show = rf_show,
	.hide = rf_hide,
	.icon_type = OBS_ICON_TYPE_MEDIA,
};
