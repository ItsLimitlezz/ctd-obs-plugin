/*
 * supervised-e2e.sh's outputs step: supervised mode's outputs feeding Relay's inputs by themselves (docs/supervised.md,
 * "The outputs feed Relay by themselves"), driven by the plugin's own decisions (src/supervised-core.c, sv_output_*,
 * sv_stream_targets, sv_state_*) with FFmpeg standing in for OBS's two outputs: each publishes to the srtUrl that
 * GET /profiles/{id}/ingest gives (the stand-in Relay, relay_stub.py) into a real MediaMTX over loopback SRT, with the
 * key in the stream id and the passphrase. OBS itself isn't started: its start, stop and signals are covered in a live
 * CTD OBS only.
 *
 * Prints one "key=value" line per check, never an address's secrets:
 *   mode=run:     live_s (both outputs publishing in MediaMTX, seconds after the start), back_s (both back after
 *                 MediaMTX dropped them), reasks (ingest asked again before the retries), stopped (a person's stop:
 *                 nothing started for 6 s), states (GetSupervisedState's names);
 *   mode=restart: stopped_after_restart (the persisted stop holds across a new process), started (a person's start:
 *                 both publishing again).
 * Usage: supervised-outputs run|restart API_BASE TOKEN_FILE PROFILE MEDIAMTX_API_PORT STATE_FILE
 */

#include "http-client.h"
#include "supervised-core.h"

#include <obs-data.h>
#include <util/bmem.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <curl/curl.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *api_base, *token_file, *profile, *state_file;
static int mtx_port;
static char token[512];
static char *addresses[2];
static pid_t publisher[2];
static struct sv_output outs[2];
static int ingest_asks;

static unsigned long long now_ms(void)
{
	return os_gettime_ns() / 1000000ull;
}

static void read_token(void)
{
	bool loose = false;
	sv_token_read_file(token_file, token, sizeof(token), &loose);
}

/* Send stream: GET ingest, each output set to its srtUrl (or unset) */
static bool send_stream(void)
{
	struct dstr url = {0};
	dstr_printf(&url, "%s/profiles/%s/ingest", api_base, profile);
	struct http_call c = {.method = "GET", .url = url.array, .bearer = token};
	obs_data_t *ingest = NULL;
	const enum http_status status = http_call_json(&c, &ingest);
	dstr_free(&url);
	ingest_asks++;
	if (status != HTTP_OK || !ingest) {
		obs_data_release(ingest);
		return false;
	}
	obs_data_array_t *feeds = obs_data_get_array(ingest, "feeds");
	struct sv_ingest_feed in[4];
	obs_data_t *held[4];
	size_t n = 0;
	for (size_t i = 0; feeds && i < obs_data_array_count(feeds) && n < 4; i++, n++) {
		held[n] = obs_data_array_item(feeds, i);
		in[n].feed = obs_data_get_string(held[n], "feed");
		in[n].srt_url = obs_data_get_string(held[n], "srtUrl");
		in[n].srt_url_reason = obs_data_get_string(held[n], "srtUrlReason");
	}
	struct sv_stream_targets t;
	sv_stream_targets(in, n, &t);
	const char *urls[2] = {t.landscape.url, t.vertical.url};
	for (int i = 0; i < 2; i++) {
		bfree(addresses[i]);
		addresses[i] = urls[i] ? bstrdup(urls[i]) : NULL;
		sv_output_set(&outs[i], urls[i] != NULL, false);
	}
	for (size_t i = 0; i < n; i++)
		obs_data_release(held[i]);
	obs_data_array_release(feeds);
	obs_data_release(ingest);
	return true;
}

static bool running(int i)
{
	if (publisher[i] <= 0)
		return false;
	int status;
	if (waitpid(publisher[i], &status, WNOHANG) == publisher[i]) {
		publisher[i] = 0;
		return false;
	}
	return true;
}

/* the output's start: FFmpeg publishing a test picture and tone to the srtUrl (MPEG-TS, H.264 + AAC) */
static void start(int i)
{
	if (!addresses[i] || running(i))
		return;
	const pid_t pid = fork();
	if (pid == 0) {
		const int devnull = open("/dev/null", 1);
		dup2(devnull, 1);
		dup2(devnull, 2);
		execlp("ffmpeg", "ffmpeg", "-nostdin", "-loglevel", "error", "-re", "-f", "lavfi", "-i",
		       i == 0 ? "testsrc2=size=640x360:rate=30" : "testsrc2=size=360x640:rate=30", "-f", "lavfi", "-i",
		       "sine=frequency=440:sample_rate=48000", "-c:v", "libx264", "-preset", "ultrafast", "-g", "60",
		       "-pix_fmt", "yuv420p", "-c:a", "aac", "-f", "mpegts", addresses[i], (char *)NULL);
		_exit(127);
	}
	publisher[i] = pid;
}

static void stop(int i)
{
	if (publisher[i] > 0) {
		kill(publisher[i], SIGTERM);
		waitpid(publisher[i], NULL, 0);
	}
	publisher[i] = 0;
}

/* the plugin's worker, in short (supervised.c outputs_tick): one look at each output */
static void tick(void)
{
	for (int i = 0; i < 2; i++) {
		const enum sv_output_action action = sv_output_tick(&outs[i], running(i), now_ms());
		if (action == SV_ACT_NONE)
			continue;
		if (action == SV_ACT_REASK_AND_START && (!send_stream() || !outs[i].address))
			continue;
		start(i);
	}
}

/* MediaMTX's paths with a publisher: both outputs' inputs ready? */
static int ready_paths(void)
{
	char url[128];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/v3/paths/list", mtx_port);
	struct http_call c = {.method = "GET", .url = url};
	obs_data_t *list = NULL;
	if (http_call_json(&c, &list) != HTTP_OK || !list) {
		obs_data_release(list);
		return 0;
	}
	int ready = 0;
	obs_data_array_t *items = obs_data_get_array(list, "items");
	for (size_t i = 0; items && i < obs_data_array_count(items); i++) {
		obs_data_t *item = obs_data_array_item(items, i);
		const char *name = obs_data_get_string(item, "name");
		if (obs_data_get_bool(item, "ready") && (strstr(name, "/landscape") || strstr(name, "/vertical")))
			ready++;
		obs_data_release(item);
	}
	obs_data_array_release(items);
	obs_data_release(list);
	return ready;
}

/* MediaMTX drops every SRT publisher (as Relay does on a refused key, or when it restarts) */
static int kick_all(void)
{
	char url[128];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/v3/srtconns/list", mtx_port);
	struct http_call c = {.method = "GET", .url = url};
	obs_data_t *list = NULL;
	int kicked = 0;
	if (http_call_json(&c, &list) == HTTP_OK && list) {
		obs_data_array_t *items = obs_data_get_array(list, "items");
		for (size_t i = 0; items && i < obs_data_array_count(items); i++) {
			obs_data_t *item = obs_data_array_item(items, i);
			char kick[160];
			snprintf(kick, sizeof(kick), "http://127.0.0.1:%d/v3/srtconns/kick/%s", mtx_port,
				 obs_data_get_string(item, "id"));
			struct http_call k = {.method = "POST", .url = kick, .body = ""};
			char *reply = NULL;
			if (http_call_text(&k, &reply) == HTTP_OK)
				kicked++;
			bfree(reply);
			obs_data_release(item);
		}
		obs_data_array_release(items);
	}
	obs_data_release(list);
	return kicked;
}

/* run ticks until both inputs are ready in MediaMTX (or the time is up): seconds taken, or -1 */
static double until_live(double seconds)
{
	const unsigned long long t0 = now_ms();
	while (now_ms() - t0 < (unsigned long long)(seconds * 1000)) {
		tick();
		if (running(0) && running(1) && ready_paths() == 2)
			return (double)(now_ms() - t0) / 1000.0;
		os_sleep_ms(200);
	}
	return -1;
}

/* ticks for a while: true when no output was started meanwhile */
static bool stays_stopped(double seconds)
{
	const unsigned long long t0 = now_ms();
	bool started = false;
	while (now_ms() - t0 < (unsigned long long)(seconds * 1000)) {
		tick();
		started |= running(0) || running(1);
		os_sleep_ms(200);
	}
	return !started && ready_paths() == 0;
}

int main(int argc, char **argv)
{
	if (argc < 7) {
		fprintf(stderr,
			"usage: supervised-outputs run|restart API_BASE TOKEN_FILE PROFILE MTX_API_PORT STATE\n");
		return 2;
	}
	const bool restart = strcmp(argv[1], "restart") == 0;
	api_base = argv[2];
	token_file = argv[3];
	profile = argv[4];
	mtx_port = atoi(argv[5]);
	state_file = argv[6];
	curl_global_init(CURL_GLOBAL_DEFAULT);
	read_token();
	bool paused[2];
	sv_state_read(state_file, &paused[0], &paused[1]);
	for (int i = 0; i < 2; i++)
		outs[i].paused = paused[i];

	/* at every start: the addresses at once */
	const bool answered = send_stream();
	printf("ingest=%s\n", answered ? "ok" : "failed");

	if (!restart) {
		printf("live_s=%.1f\n", until_live(10));
		printf("states=%s,%s\n", sv_out_state_name(sv_output_state(&outs[0])),
		       sv_out_state_name(sv_output_state(&outs[1])));
		/* MediaMTX drops both: ingest asked again, both back */
		const int asks_before = ingest_asks;
		const int kicked = kick_all();
		os_sleep_ms(300);
		tick(); /* the drop seen */
		printf("dropped=%d states_after_drop=%s,%s\n", kicked, sv_out_state_name(sv_output_state(&outs[0])),
		       sv_out_state_name(sv_output_state(&outs[1])));
		const double back = until_live(15);
		printf("back_s=%.1f reasks=%d\n", back, ingest_asks - asks_before);
		/* a person stops both (the page's "Stop sending"): persisted, nothing starts again */
		for (int i = 0; i < 2; i++) {
			sv_output_person(&outs[i], false);
			stop(i);
		}
		sv_state_write(state_file, outs[0].paused, outs[1].paused);
		os_sleep_ms(500);
		printf("stopped=%s states_stopped=%s,%s\n", stays_stopped(6) ? "yes" : "no",
		       sv_out_state_name(sv_output_state(&outs[0])), sv_out_state_name(sv_output_state(&outs[1])));
	} else {
		/* a new process: the person's stop holds */
		printf("stopped_after_restart=%s states=%s,%s\n", stays_stopped(5) ? "yes" : "no",
		       sv_out_state_name(sv_output_state(&outs[0])), sv_out_state_name(sv_output_state(&outs[1])));
		/* a person starts sending again (SendStreamToRelay "start": true) */
		for (int i = 0; i < 2; i++)
			sv_output_person(&outs[i], true);
		sv_state_write(state_file, outs[0].paused, outs[1].paused);
		printf("started_s=%.1f\n", until_live(10));
	}
	for (int i = 0; i < 2; i++) {
		stop(i);
		bfree(addresses[i]);
	}
	memset(token, 0, sizeof(token));
	curl_global_cleanup();
	return 0;
}
