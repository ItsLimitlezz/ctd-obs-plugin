/*
 * Quitting CTD OBS while it records and uploads (test/nextcloud/shutdown/nc-shutdown-test.sh): the real uploader
 * (src/nextcloud/nextcloud.c) in a real libobs, against the Nextcloud stand-in (e2e/nc_stub.py). Linux only.
 *
 *   quit <settings dir> <file>    signed in, <file> queued. While its second chunk crawls (the stand-in stalls it)
 *                                 and a recording runs, the person quits: the frontend lets go of the recording
 *                                 output as OBS's main window does when it closes, the frames stop as obs_shutdown
 *                                 stops the video before it unloads modules, then nextcloud_shutdown runs as
 *                                 obs_module_unload calls it. It must return within 3 s, and the file must still be
 *                                 in the queue, unfinished.
 *   resume <settings dir> <file>  the next start: the upload resumes and both checks pass.
 *
 * The frontend API is stubbed here (a recording output of the test's own, which, like OBS's ffmpeg muxer, finishes
 * stopping only when its next frame arrives). Needs a display for libobs (xvfb-run) and these environment variables
 * from the shell script: NC_TEST_SERVER, NC_TEST_LOGIN, NC_TEST_USER, NC_TEST_PASSWORD.
 */

#include "nextcloud.h"
#include "nc-core.h"
#include "nc-keychain.h"

#include "../../../src/show/show-fs.h"

#include <obs.h>
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SHUTDOWN_LIMIT_MS 3000

static char settings_dir[1024];
static char recording_path[1200];

/* ---- stand-ins for the plugin's other parts and OBS's frontend ---------------------------------------------------- */

const char *obs_module_text(const char *lookup)
{
	return lookup;
}

char *ctd_settings_path(const char *file)
{
	struct dstr path = {0};
	dstr_printf(&path, "%s/%s", settings_dir, file);
	return path.array;
}

static obs_frontend_event_cb frontend_cb;
static void *frontend_cb_data;
static obs_output_t *recording; /* the frontend's own reference, like OBS's output handler */

void obs_frontend_add_event_callback(obs_frontend_event_cb callback, void *private_data)
{
	frontend_cb = callback;
	frontend_cb_data = private_data;
}

void obs_frontend_remove_event_callback(obs_frontend_event_cb callback, void *private_data)
{
	if (frontend_cb == callback && frontend_cb_data == private_data)
		frontend_cb = NULL;
}

char *obs_frontend_get_last_recording(void)
{
	return bstrdup(recording_path);
}

char *obs_frontend_get_last_replay(void)
{
	return NULL;
}

char *obs_frontend_get_current_profile(void)
{
	return bstrdup("Test");
}

obs_output_t *obs_frontend_get_recording_output(void)
{
	return obs_output_get_ref(recording);
}

/* ---- a recording output that stops like OBS's ffmpeg muxer --------------------------------------------------------- */

/* ffmpeg_mux_stop only marks the output as stopping; it finishes when the next frame arrives. obs_shutdown stops the
 * video before it unloads modules, so an output still running then never finishes stopping, and destroying it (its
 * last reference released) waits forever. */
static volatile bool frames_flow = true;

struct muxer {
	obs_output_t *output;
	volatile bool stopping;
};

static const char *muxer_name(void *type)
{
	(void)type;
	return "test muxer";
}

static void *muxer_create(obs_data_t *settings, obs_output_t *output)
{
	(void)settings;
	struct muxer *m = bzalloc(sizeof(*m));
	m->output = output;
	signal_handler_add(obs_output_get_signal_handler(output), "void file_changed(string next_file)");
	return m;
}

static void muxer_destroy(void *data)
{
	bfree(data);
}

static bool muxer_start(void *data)
{
	struct muxer *m = data;
	return obs_output_begin_data_capture(m->output, 0);
}

static void muxer_stop(void *data, uint64_t ts)
{
	(void)ts;
	struct muxer *m = data;
	m->stopping = true;
}

static void muxer_frame(void *data, struct video_data *frame)
{
	(void)frame;
	struct muxer *m = data;
	if (m->stopping && frames_flow) {
		m->stopping = false;
		obs_output_end_data_capture(m->output);
	}
}

static bool start_obs(void)
{
	if (!obs_startup("en-US", NULL, NULL))
		return false;
	struct obs_video_info vi = {
		.graphics_module = "libobs-opengl",
		.fps_num = 30,
		.fps_den = 1,
		.base_width = 64,
		.base_height = 64,
		.output_width = 64,
		.output_height = 64,
		.output_format = VIDEO_FORMAT_NV12,
		.colorspace = VIDEO_CS_709,
		.range = VIDEO_RANGE_PARTIAL,
		.scale_type = OBS_SCALE_BICUBIC,
	};
	if (obs_reset_video(&vi) != OBS_VIDEO_SUCCESS)
		return false;
	struct obs_output_info info = {
		.id = "ctd_test_muxer",
		.flags = OBS_OUTPUT_VIDEO,
		.get_name = muxer_name,
		.create = muxer_create,
		.destroy = muxer_destroy,
		.start = muxer_start,
		.stop = muxer_stop,
		.raw_video = muxer_frame,
	};
	obs_register_output(&info);
	return true;
}

/* ---- helpers ------------------------------------------------------------------------------------------------------ */

static int64_t now_ms(void)
{
	return (int64_t)(os_gettime_ns() / 1000000);
}

static bool fail(const char *what)
{
	printf("FAIL: %s\n", what);
	fflush(stdout);
	return false;
}

/* signed in to the stand-in, as a finished sign-in leaves it */
static bool write_settings(void)
{
	const char *server_in = getenv("NC_TEST_SERVER"), *login = getenv("NC_TEST_LOGIN"),
		   *user = getenv("NC_TEST_USER"), *password = getenv("NC_TEST_PASSWORD");
	if (!server_in || !login || !user || !password)
		return fail("NC_TEST_SERVER, NC_TEST_LOGIN, NC_TEST_USER and NC_TEST_PASSWORD must be set");
	char server[512];
	if (nc_normalize_server(server_in, server, sizeof(server)) != NC_SERVER_OK)
		return fail("the stand-in's address");
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "server", server);
	obs_data_set_string(d, "login", login);
	obs_data_set_string(d, "user", user);
	obs_data_set_string(d, "display", "Test");
	char *path = ctd_settings_path("nextcloud.json");
	const bool saved = obs_data_save_json(d, path);
	bfree(path);
	obs_data_release(d);
	if (!saved)
		return fail("writing nextcloud.json");
	char key[800];
	snprintf(key, sizeof(key), "%s@%s", login, server);
	nc_secret_set_file_dir(settings_dir);
	if (!nc_secret_set(key, password))
		return fail("storing the app password");
	return true;
}

/* the file in the queue, ready to go (as a recording that stopped and settled leaves it) */
static bool write_queue(const char *file)
{
	struct nc_item it = {0};
	sfs_random_hex(it.id);
	it.path = (char *)file;
	it.kind = NC_KIND_RECORDING;
	char target[2048];
	if (!nc_target_path("CTD OBS", "Test", "2026-12-16", NC_KIND_RECORDING, nc_base_name(file), target,
			    sizeof(target)))
		return fail("a Nextcloud path for the file");
	it.target = target;
	it.size = -1;
	it.state = NC_ST_QUEUED;
	it.added = (int64_t)time(NULL) * 1000;
	char *text = nc_journal_print(&it, 1);
	char *path = ctd_settings_path("nextcloud-queue.json");
	const bool saved = text && sfs_write_atomic(path, text, strlen(text));
	bfree(path);
	free(text);
	return saved ? true : fail("writing the upload queue");
}

static bool read_queue(struct nc_item **items, size_t *n)
{
	char *path = ctd_settings_path("nextcloud-queue.json");
	char *text = NULL;
	size_t len = 0;
	const bool ok = sfs_read(path, &text, &len) && nc_journal_parse(text, len, items, n);
	free(text);
	bfree(path);
	return ok;
}

static volatile bool shutdown_done;

static void *shutdown_thread(void *param)
{
	(void)param;
	nextcloud_shutdown();
	shutdown_done = true;
	return NULL;
}

/* nextcloud_shutdown as obs_module_unload calls it, on another thread so a hang is seen (and reported) */
static bool timed_shutdown(void)
{
	pthread_t t;
	const int64_t start = now_ms();
	if (pthread_create(&t, NULL, shutdown_thread, NULL) != 0)
		return fail("starting the shutdown thread");
	while (!shutdown_done && now_ms() - start < SHUTDOWN_LIMIT_MS)
		os_sleep_ms(20);
	if (!shutdown_done) {
		printf("FAIL: nextcloud_shutdown still hasn't returned after %d ms (OBS would hang on quit)\n",
		       SHUTDOWN_LIMIT_MS);
		fflush(stdout);
		_exit(1); /* the thread is stuck for good: don't wait for it */
	}
	pthread_join(t, NULL);
	printf("ok: nextcloud_shutdown returned in %lld ms\n", (long long)(now_ms() - start));
	return true;
}

/* ---- the two runs ---------------------------------------------------------------------------------------------- */

static bool run_quit(const char *file)
{
	if (!write_settings() || !write_queue(file))
		return false;
	recording = obs_output_create("ctd_test_muxer", "test recording", NULL, NULL);
	if (!recording || !obs_output_start(recording))
		return fail("starting the test recording");

	nextcloud_init();
	if (!frontend_cb)
		return fail("the uploader didn't listen to the frontend's events");
	frontend_cb(OBS_FRONTEND_EVENT_RECORDING_STARTED, frontend_cb_data);

	/* wait until the first chunk is sent (90% of the file): the stand-in stalls the second */
	struct nextcloud_status st;
	const int64_t start = now_ms();
	do {
		os_sleep_ms(100);
		nextcloud_status_get(&st);
		if (st.failed)
			return fail(st.failed_message);
	} while (!(st.active_step == 2 && st.active_percent >= 90) && now_ms() - start < 60000);
	if (st.active_step != 2)
		return fail("the upload never started");
	os_sleep_ms(1500); /* well into the stalled chunk */
	printf("ok: uploading (%d%%) while recording\n", st.active_percent);

	/* the person quits: OBS's main window closes and lets go of its outputs (the recording still runs), then
	 * obs_shutdown stops the video and unloads the modules */
	if (!obs_output_active(recording))
		return fail("the test recording stopped by itself");
	obs_output_release(recording);
	recording = NULL;
	os_sleep_ms(200);
	frames_flow = false;
	if (!timed_shutdown())
		return false;

	struct nc_item *items = NULL;
	size_t n = 0;
	if (!read_queue(&items, &n))
		return fail("reading the upload queue after quitting");
	bool ok = true;
	if (n != 1)
		ok = fail("the queue should still hold the one file");
	else if (items[0].state != NC_ST_UPLOADING || items[0].chunk_size <= 0 || !items[0].sha256[0])
		ok = fail("the file should still be uploading, resumable (state, chunk size and SHA-256 kept)");
	else
		printf("ok: the file is still in the queue: %s, chunk size %lld\n", nc_state_name(items[0].state),
		       (long long)items[0].chunk_size);
	nc_items_free(items, n);
	return ok;
}

static bool run_resume(void)
{
	nextcloud_init();
	struct nextcloud_status st;
	const int64_t start = now_ms();
	do {
		os_sleep_ms(200);
		nextcloud_status_get(&st);
		if (st.failed)
			return fail(st.failed_message);
	} while (!(st.offers == 1 && st.waiting == 0) && now_ms() - start < 60000);
	if (st.offers != 1)
		return fail("the upload didn't finish after the restart");
	printf("ok: resumed, sent and checked twice\n");
	return timed_shutdown();
}

int main(int argc, char **argv)
{
	if (argc != 4 || (strcmp(argv[1], "quit") != 0 && strcmp(argv[1], "resume") != 0)) {
		fprintf(stderr, "usage: %s quit|resume <settings dir> <file>\n", argv[0]);
		return 2;
	}
	snprintf(settings_dir, sizeof(settings_dir), "%s", argv[2]);
	snprintf(recording_path, sizeof(recording_path), "%s/recording in progress.mkv", argv[2]);
	if (!start_obs()) {
		printf("FAIL: libobs didn't start (a display is needed: run under xvfb-run)\n");
		return 1;
	}
	const bool ok = strcmp(argv[1], "quit") == 0 ? run_quit(argv[3]) : run_resume();
	obs_shutdown();
	printf("%s\n", ok ? "PASS" : "FAILED");
	return ok ? 0 : 1;
}
