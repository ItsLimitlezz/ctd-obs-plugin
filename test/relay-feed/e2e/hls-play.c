/*
 * hls-e2e.sh's player: the CTD Live engine in its open_url mode (what the CTD Relay Feed source uses) against
 * relay_stub.py. Plays URL for SECONDS with "Authorization: Bearer TOKEN", then prints what it got:
 *   video=<frames> audio=<frames> early_max_ms=<how far ahead of its time a picture was handed out, at most>
 *   size=<w>x<h> state=<last engine state> attempts=<open_url calls>
 * Exit 0 when it played (video and audio frames arrived), 1 otherwise.
 *
 * An rtsp:// URL (a Relay rtspReadUrl, supervised-e2e.sh) is checked with rf_rtsp_check as the CTD Relay Feed source
 * does and read over RTSP/TCP, its password in the URL's user info (TOKEN is ignored then).
 */

#include "engine.h"
#include "relay-feed-core.h"

#include <libavutil/log.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *url_arg, *token_arg;
static long video_frames, audio_frames, early_max_ns, width, height, attempts;
static enum ctd_feed_state last_state;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool on_video(void *opaque, const AVFrame *picture, uint64_t timestamp_ns)
{
	(void)opaque;
	const int64_t early = (int64_t)timestamp_ns - (int64_t)now_ns();
	if (early > early_max_ns && video_frames > 30) /* after the start */
		early_max_ns = early;
	video_frames++;
	width = picture->width;
	height = picture->height;
	return true;
}

static void on_audio(void *opaque, const float *const planes[2], int frames, uint64_t timestamp_ns)
{
	(void)opaque;
	(void)planes;
	(void)timestamp_ns;
	audio_frames += frames;
}

static void on_state(void *opaque, enum ctd_feed_state state)
{
	(void)opaque;
	last_state = state;
}

static void on_log(void *opaque, enum ctd_log_level level, const char *message)
{
	(void)opaque;
	if (level <= CTD_LOG_INFO)
		fprintf(stderr, "engine: %s\n", message);
}

static bool on_open_url(void *opaque, unsigned failures, char *url, size_t url_size, char *headers, size_t headers_size,
			int *wait_ms)
{
	(void)opaque;
	(void)failures;
	attempts++;
	if (strncmp(url_arg, "rtsp://", 7) == 0) {
		if (!rf_rtsp_check(url_arg, NULL, 0))
			return false;
		snprintf(url, url_size, "%s", url_arg);
		headers[0] = '\0';
		return true;
	}
	snprintf(url, url_size, "%s", url_arg);
	snprintf(headers, headers_size, "Authorization: Bearer %s\r\n", token_arg);
	*wait_ms = 500;
	return true;
}

static void *run(void *engine)
{
	ctd_engine_run(engine);
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		fprintf(stderr, "usage: hls-play URL TOKEN SECONDS\n");
		return 2;
	}
	av_log_set_level(AV_LOG_ERROR);
	url_arg = argv[1];
	token_arg = argv[2];
	const int seconds = atoi(argv[3]);
	const struct ctd_engine_config config = {.path = "",
						 .drift_cap_ms = 3000,
						 .reconnect_s = 1,
						 .stall_s = 6,
						 .decoder = CTD_DECODER_SOFTWARE,
						 .pace = true};
	const struct ctd_engine_callbacks cb = {.now_ns = now_ns,
						.video = on_video,
						.audio = on_audio,
						.state = on_state,
						.log = on_log,
						.open_url = on_open_url};
	struct ctd_engine *engine = ctd_engine_create(&config, &cb);
	if (!engine)
		return 2;
	ctd_engine_set_delay(engine, 0, 0, 256);
	pthread_t thread;
	pthread_create(&thread, NULL, run, engine);
	sleep((unsigned)seconds);
	ctd_engine_stop(engine);
	pthread_join(thread, NULL);
	ctd_engine_destroy(engine);
	printf("video=%ld audio=%ld early_max_ms=%ld size=%ldx%ld state=%s attempts=%ld\n", video_frames, audio_frames,
	       early_max_ns / 1000000, width, height, ctd_feed_state_name(last_state), attempts);
	return video_frames > 0 && audio_frames > 0 ? 0 : 1;
}
