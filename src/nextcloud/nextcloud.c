/*
 * Nextcloud uploads (CTD OBS F9): the queue, the worker thread and OBS's events (nextcloud.h). See docs/nextcloud.md.
 *
 * Threads: OBS's frontend events (UI thread) and the recording output's "file_changed" signal (the muxer's thread)
 * only add files to the queue. Everything that touches the network or reads a whole file runs on the one worker
 * thread. nc.lock guards everything in `nc` and is never held across anything that can block: no network, no file
 * reads, no fsync. Saving the journal and the settings takes io_lock (always before nc.lock), copies the state under
 * nc.lock, then writes with nc.lock released.
 *
 * Files on Nextcloud: uploads never replace a file (If-None-Match / Overwrite: F). CTD OBS takes a file at its target
 * as its own only if it has the ETag CTD OBS's own upload got, and only deletes (If-Match) that exact file.
 */

#include "nextcloud.h"
#include "nc-client.h"
#include "nc-core.h"
#include "nc-keychain.h"

#include "../obs/ctd-settings.h"
#include "../show/sha256.h"
#include "../show/show-fs.h"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/bmem.h>
#include <util/platform.h>
#include <util/threading.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SETTINGS_FILE "nextcloud.json"
#define JOURNAL_FILE "nextcloud-queue.json"
#define LOGIN_POLL_MS 2000
#define LOGIN_FLOW_MS (20 * 60 * 1000)
#define MISSING_GIVE_UP_MS (2 * 60 * 1000) /* a file that doesn't appear (remux, a moved folder) */
#define MAX_CHECK_FAILURES 2               /* the two checks failed this often: give up, keep the local copy */
#define HASH_TRIES 4                       /* reading the file failed this often in a row: give up */
#define REVOKE_RETRY_MS 60000
#define MAX_WAIT_MS 600000 /* nc_retry_ms's longest wait */

struct nc_queued {
	struct nc_item it;
	/* not in the journal */
	int64_t seen_size, seen_mtime, since; /* settling */
	int64_t missing_since;
	int check_failures;
};

static struct {
	pthread_mutex_t lock;
	pthread_mutex_t io_lock; /* saving files; taken before lock */
	pthread_t thread;
	bool thread_started;
	os_event_t *wake;
	volatile bool stop;

	/* settings (nextcloud.json); the app password is in the keychain, never in the file */
	char server[512], login[256], user[256], display[256], folder[512];
	bool recordings, replays, pause_live, ask_delete;
	char password[256];
	uint64_t cred_gen; /* changes when the account does: work for the old one stops */

	/* signing in */
	enum nextcloud_login login_state;
	enum nextcloud_login before_sign_in; /* what Cancel goes back to */
	struct nc_login flow;
	int64_t flow_deadline, flow_next_poll;
	char message[300];
	/* signing out: revoked in the background; server and login are saved so a quit doesn't skip it (the password
	 * stays in the keychain until then) */
	char revoke_server[512], revoke_login[256], revoke_password[256];
	int64_t revoke_next;
	uint64_t revoke_gen; /* changes with each sign-out: a revoke in flight finishes only its own */

	/* the queue */
	struct nc_queued *items;
	size_t n, cap;
	uint64_t offers_seq;
	char active_name[256];
	int active_step, active_percent;
	char made_dir[1024]; /* the last folder made on Nextcloud, so each file doesn't MKCOL it again */

	/* recording files (the frontend's last recording path, followed across split files) */
	char *rec_current;
	char *rec_profile;
	/* Weak: a strong reference would keep the recording output alive after OBS lets go of it on quit, and releasing
	 * it in nextcloud_shutdown (module unload, after obs_shutdown stopped the video) would destroy a recording that
	 * can no longer finish stopping: obs_output_destroy waits for it forever. */
	obs_weak_output_t *rec_output;

	/* is anything streaming? (checked at most once a second) */
	bool live;
	int64_t live_checked;

	bool journal_dirty; /* changed on a thread that must not wait on a disk: the worker saves it */

	uint64_t seq;
	void (*notify)(void *);
	void *notify_opaque;
} nc;

static int64_t now_ms(void)
{
	return (int64_t)(os_gettime_ns() / 1000000); /* monotonic, for waits */
}

static int64_t wall_ms(void)
{
	return (int64_t)time(NULL) * 1000;
}

static void copy(char *out, size_t size, const char *s)
{
	snprintf(out, size, "%s", s ? s : "");
}

static void changed_locked(void)
{
	nc.seq++;
}

static void notify(void)
{
	pthread_mutex_lock(&nc.lock);
	void (*cb)(void *) = nc.notify;
	void *opaque = nc.notify_opaque;
	pthread_mutex_unlock(&nc.lock);
	if (cb)
		cb(opaque);
}

/* the keychain entry of the signed-in account's app password */
static void account_key(char *out, size_t size, const char *login, const char *server)
{
	snprintf(out, size, "%s@%s", login, server);
}

/* the keychain entry of a signed-out app password still to be revoked: never account_key, so signing in again to the
 * same account before the revoke went through can't make the revoke take (or delete) the new password */
static void revoke_key(char *out, size_t size, const char *login, const char *server)
{
	snprintf(out, size, "revoke:%s@%s", login, server);
}

/* is this the account signed in now (its password is the one under account_key)? */
static bool is_current_account_locked(const char *login, const char *server)
{
	return nc.login[0] && strcmp(nc.login, login) == 0 && strcmp(nc.server, server) == 0;
}

/* ---- settings and journal ------------------------------------------------------------------------------------ */

static obs_data_t *settings_data_locked(void)
{
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "server", nc.server);
	obs_data_set_string(d, "login", nc.login);
	obs_data_set_string(d, "user", nc.user);
	obs_data_set_string(d, "display", nc.display);
	obs_data_set_string(d, "folder", nc.folder);
	obs_data_set_bool(d, "recordings", nc.recordings);
	obs_data_set_bool(d, "replays", nc.replays);
	obs_data_set_bool(d, "pause_live", nc.pause_live);
	obs_data_set_bool(d, "ask_delete", nc.ask_delete);
	obs_data_set_string(d, "revoke_server", nc.revoke_server);
	obs_data_set_string(d, "revoke_login", nc.revoke_login);
	return d;
}

static char *journal_text_locked(void)
{
	struct nc_item *flat = nc.n ? bzalloc(sizeof(*flat) * nc.n) : NULL;
	for (size_t i = 0; i < nc.n; i++)
		flat[i] = nc.items[i].it; /* shallow: the strings stay owned by nc.items */
	char *text = nc_journal_print(flat, nc.n);
	bfree(flat);
	return text;
}

/* Saves the settings and/or the journal: a snapshot under nc.lock, written without it. Never call with nc.lock held. */
static void persist(bool settings, bool journal)
{
	pthread_mutex_lock(&nc.io_lock);
	pthread_mutex_lock(&nc.lock);
	obs_data_t *d = settings ? settings_data_locked() : NULL;
	char *text = journal ? journal_text_locked() : NULL;
	pthread_mutex_unlock(&nc.lock);
	if (d) {
		char *path = ctd_settings_path(SETTINGS_FILE);
		if (!path || !obs_data_save_json_safe(d, path, "tmp", "bak"))
			blog(LOG_WARNING, "[CTD] nextcloud: couldn't save %s", SETTINGS_FILE);
		bfree(path);
		obs_data_release(d);
	}
	if (journal) {
		char *path = ctd_settings_path(JOURNAL_FILE);
		if (!text || !path || !sfs_write_atomic(path, text, strlen(text)))
			blog(LOG_WARNING, "[CTD] nextcloud: couldn't save the upload queue");
		bfree(path);
	}
	free(text);
	pthread_mutex_unlock(&nc.io_lock);
}

static void load_settings(void)
{
	char *path = ctd_settings_path(SETTINGS_FILE);
	obs_data_t *d = path ? obs_data_create_from_json_file_safe(path, "bak") : NULL;
	bfree(path);
	if (!d)
		d = obs_data_create();
	obs_data_set_default_string(d, "folder", "CTD OBS");
	obs_data_set_default_bool(d, "recordings", true);
	obs_data_set_default_bool(d, "replays", true);
	obs_data_set_default_bool(d, "pause_live", true);
	obs_data_set_default_bool(d, "ask_delete", true);
	copy(nc.server, sizeof(nc.server), obs_data_get_string(d, "server"));
	copy(nc.login, sizeof(nc.login), obs_data_get_string(d, "login"));
	copy(nc.user, sizeof(nc.user), obs_data_get_string(d, "user"));
	copy(nc.display, sizeof(nc.display), obs_data_get_string(d, "display"));
	copy(nc.folder, sizeof(nc.folder), obs_data_get_string(d, "folder"));
	nc.recordings = obs_data_get_bool(d, "recordings");
	nc.replays = obs_data_get_bool(d, "replays");
	nc.pause_live = obs_data_get_bool(d, "pause_live");
	nc.ask_delete = obs_data_get_bool(d, "ask_delete");
	copy(nc.revoke_server, sizeof(nc.revoke_server), obs_data_get_string(d, "revoke_server"));
	copy(nc.revoke_login, sizeof(nc.revoke_login), obs_data_get_string(d, "revoke_login"));
	obs_data_release(d);
}

static void load_journal(void)
{
	char *path = ctd_settings_path(JOURNAL_FILE);
	char *text = NULL;
	size_t len = 0;
	if (path && sfs_read(path, &text, &len)) {
		struct nc_item *items = NULL;
		size_t n = 0;
		if (nc_journal_parse(text, len, &items, &n)) {
			nc_journal_prune(items, &n, wall_ms());
			nc.items = n ? bzalloc(sizeof(*nc.items) * n) : NULL;
			nc.cap = nc.n = n;
			const int64_t latest = wall_ms() + MAX_WAIT_MS;
			for (size_t i = 0; i < n; i++) {
				nc.items[i].it = items[i];
				/* a clock that jumped back must not leave a file waiting for days */
				if (nc.items[i].it.next_try > latest)
					nc.items[i].it.next_try = 0;
				/* a file that was settling is looked at again from the start */
				nc.items[i].since = now_ms();
				nc.items[i].seen_size = -2;
			}
			free(items); /* the strings moved into nc.items */
		} else {
			blog(LOG_WARNING, "[CTD] nextcloud: the upload queue file is damaged; starting empty");
		}
	}
	free(text);
	bfree(path);
}

/* ---- live? ------------------------------------------------------------------------------------------------------ */

static bool output_streaming(void *param, obs_output_t *output)
{
	bool *live = param;
	if ((obs_output_get_flags(output) & OBS_OUTPUT_SERVICE) && obs_output_active(output)) {
		*live = true;
		return false;
	}
	return true;
}

/* any output that sends to a service (OBS's stream, the vertical canvas's, multistream targets) */
static bool is_live(void)
{
	const int64_t t = now_ms();
	pthread_mutex_lock(&nc.lock);
	const bool fresh = t - nc.live_checked < 1000;
	bool live = nc.live;
	pthread_mutex_unlock(&nc.lock);
	if (fresh)
		return live;
	live = false;
	obs_enum_outputs(output_streaming, &live);
	pthread_mutex_lock(&nc.lock);
	if (nc.live != live)
		changed_locked();
	nc.live = live;
	nc.live_checked = t;
	pthread_mutex_unlock(&nc.lock);
	return live;
}

static bool paused_now(void)
{
	pthread_mutex_lock(&nc.lock);
	const bool pause = nc.pause_live;
	pthread_mutex_unlock(&nc.lock);
	return pause && is_live();
}

/* curl's interrupt for file work (opaque: the account generation the work started with): stop, the stream started,
 * or the person signed out */
static int interrupt_cb(void *opaque)
{
	if (nc.stop)
		return 1;
	if (opaque) {
		pthread_mutex_lock(&nc.lock);
		const bool other = nc.cred_gen != *(const uint64_t *)opaque;
		pthread_mutex_unlock(&nc.lock);
		if (other)
			return 1;
	}
	return paused_now();
}

/* the chunked upload's final assembly: quitting or signing out, never a stream starting. The server finishes an
 * assembly the client hung up on, and the new file's ETag would be lost (see do_upload). */
static int assembly_cb(void *opaque)
{
	if (nc.stop)
		return 1;
	pthread_mutex_lock(&nc.lock);
	const bool other = opaque && nc.cred_gen != *(const uint64_t *)opaque;
	pthread_mutex_unlock(&nc.lock);
	return other;
}

/* for signing in and out: only quitting stops it (a sign-in during a stream is fine, it's tiny) */
static int stop_cb(void *opaque)
{
	(void)opaque;
	return nc.stop;
}

/* ---- the queue -------------------------------------------------------------------------------------------------- */

static struct nc_queued *find_locked(const char *id)
{
	for (size_t i = 0; i < nc.n; i++)
		if (strcmp(nc.items[i].it.id, id) == 0)
			return &nc.items[i];
	return NULL;
}

static bool in_progress(enum nc_state s)
{
	return s == NC_ST_SETTLING || s == NC_ST_QUEUED || s == NC_ST_HASHING || s == NC_ST_UPLOADING ||
	       s == NC_ST_VERIFYING;
}

/* another unfinished item already claimed this target (two recordings with the same name) */
static bool target_taken_locked(const char *target, const char *id)
{
	for (size_t i = 0; i < nc.n; i++) {
		const struct nc_item *it = &nc.items[i].it;
		if (strcmp(it->id, id) != 0 && (in_progress(it->state) || it->state == NC_ST_VERIFIED) &&
		    it->chunk_size > 0 && strcmp(it->target, target) == 0)
			return true;
	}
	return false;
}

static void local_date(char out[11])
{
	time_t t = time(NULL);
	struct tm tm;
#ifdef _WIN32
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	strftime(out, 11, "%Y-%m-%d", &tm);
}

/* may_wait: the caller may wait on the disk (the UI thread); the muxer's thread may not */
static void enqueue(const char *path, enum nc_kind kind, const char *profile, bool may_wait)
{
	if (!path || !*path)
		return;
	char date[11];
	local_date(date);

	pthread_mutex_lock(&nc.lock);
	const bool on = kind == NC_KIND_REPLAY ? nc.replays : nc.recordings;
	const bool account = nc.login_state == NEXTCLOUD_SIGNED_IN || nc.login_state == NEXTCLOUD_REFUSED;
	if (!on || !account) {
		pthread_mutex_unlock(&nc.lock);
		return;
	}
	/* already on its way (a split file reported twice). A finished or failed entry for the same path doesn't
	 * count: with "overwrite if exists" that is a new recording, and the old entry notices it changed. */
	for (size_t i = 0; i < nc.n; i++)
		if (in_progress(nc.items[i].it.state) && strcmp(nc.items[i].it.path, path) == 0) {
			pthread_mutex_unlock(&nc.lock);
			return;
		}
	char target[2048];
	if (!nc_target_path(nc.folder, profile, date, kind, nc_base_name(path), target, sizeof(target))) {
		pthread_mutex_unlock(&nc.lock);
		blog(LOG_WARNING, "[CTD] nextcloud: can't make a Nextcloud path for \"%s\"", nc_base_name(path));
		return;
	}
	if (nc.n == nc.cap) {
		nc.cap = nc.cap ? nc.cap * 2 : 8;
		nc.items = brealloc(nc.items, sizeof(*nc.items) * nc.cap);
	}
	struct nc_queued *e = &nc.items[nc.n++];
	memset(e, 0, sizeof(*e));
	sfs_random_hex(e->it.id);
	e->it.path = strdup(path);
	e->it.target = strdup(target);
	e->it.kind = kind;
	e->it.size = -1;
	e->it.state = NC_ST_SETTLING;
	e->it.added = wall_ms();
	e->since = now_ms();
	e->seen_size = -2;
	if (!may_wait)
		nc.journal_dirty = true;
	changed_locked();
	pthread_mutex_unlock(&nc.lock);

	blog(LOG_INFO, "[CTD] nextcloud: queued %s \"%s\"", kind == NC_KIND_REPLAY ? "replay clip" : "recording",
	     nc_base_name(path));
	if (may_wait)
		persist(false, true);
	os_event_signal(nc.wake);
	notify();
}

/* ---- recording files -------------------------------------------------------------------------------------------- */

static void on_file_changed(void *data, calldata_t *cd)
{
	(void)data;
	const char *next = calldata_string(cd, "next_file");
	pthread_mutex_lock(&nc.lock);
	char *finished = nc.rec_current;
	nc.rec_current = next ? strdup(next) : NULL;
	char *profile = nc.rec_profile ? strdup(nc.rec_profile) : NULL;
	pthread_mutex_unlock(&nc.lock);
	enqueue(finished, NC_KIND_RECORDING, profile, false); /* the file that was just finished */
	free(finished);
	free(profile);
}

/* Stops listening to a recording output's split files. An output already destroyed took its signals with it. */
static void stop_following(obs_weak_output_t *weak)
{
	if (!weak)
		return;
	obs_output_t *out = obs_weak_output_get_output(weak);
	if (out) {
		signal_handler_disconnect(obs_output_get_signal_handler(out), "file_changed", on_file_changed, NULL);
		obs_output_release(out); /* whoever kept it alive still holds it */
	}
	obs_weak_output_release(weak);
}

static void recording_started(void)
{
	char *path = obs_frontend_get_last_recording();
	char *profile = obs_frontend_get_current_profile();
	obs_output_t *out = obs_frontend_get_recording_output();
	obs_weak_output_t *weak = out ? obs_output_get_weak_output(out) : NULL;
	pthread_mutex_lock(&nc.lock);
	free(nc.rec_current);
	free(nc.rec_profile);
	nc.rec_current = path ? strdup(path) : NULL;
	nc.rec_profile = profile ? strdup(profile) : NULL;
	obs_weak_output_t *old = nc.rec_output;
	nc.rec_output = weak;
	pthread_mutex_unlock(&nc.lock);
	stop_following(old);
	if (out) {
		signal_handler_connect(obs_output_get_signal_handler(out), "file_changed", on_file_changed, NULL);
		obs_output_release(out); /* the frontend still holds it: never the last reference */
	}
	bfree(path);
	bfree(profile);
}

static void disconnect_recording(void)
{
	pthread_mutex_lock(&nc.lock);
	obs_weak_output_t *weak = nc.rec_output;
	nc.rec_output = NULL;
	pthread_mutex_unlock(&nc.lock);
	stop_following(weak);
}

static void recording_stopped(void)
{
	char *path = obs_frontend_get_last_recording();
	disconnect_recording();
	pthread_mutex_lock(&nc.lock);
	char *profile = nc.rec_profile;
	nc.rec_profile = NULL;
	free(nc.rec_current);
	nc.rec_current = NULL;
	pthread_mutex_unlock(&nc.lock);
	if (!profile) {
		char *p = obs_frontend_get_current_profile();
		profile = p ? strdup(p) : NULL;
		bfree(p);
	}
	enqueue(path, NC_KIND_RECORDING, profile, true);
	free(profile);
	bfree(path);
}

static void frontend_event(enum obs_frontend_event event, void *data)
{
	(void)data;
	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
		recording_started();
		break;
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
		recording_stopped();
		break;
	case OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVED: {
		char *path = obs_frontend_get_last_replay();
		char *profile = obs_frontend_get_current_profile();
		enqueue(path, NC_KIND_REPLAY, profile, true);
		bfree(path);
		bfree(profile);
		break;
	}
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
		pthread_mutex_lock(&nc.lock);
		nc.live_checked = 0; /* look again now */
		changed_locked();
		pthread_mutex_unlock(&nc.lock);
		os_event_signal(nc.wake);
		notify();
		break;
	default:
		break;
	}
}

/* ---- the worker: signing in and out ------------------------------------------------------------------------------ */

/* an app password nobody will use: revoke it, and forget it */
static void discard_credentials(const char *server, const struct nc_credentials *cred, bool stored)
{
	struct nc_conn c = {.server = server,
			    .login = cred->login,
			    .password = cred->app_password,
			    .interrupt = stop_cb};
	const enum nc_result r = nc_revoke(&c);
	blog(LOG_INFO, "[CTD] nextcloud: an unfinished sign-in's app password was revoked: %s", nc_result_name(r));
	if (stored) {
		char key[800], keep[256] = "";
		account_key(key, sizeof(key), cred->login, server);
		pthread_mutex_lock(&nc.lock);
		if (is_current_account_locked(cred->login, server))
			copy(keep, sizeof(keep), nc.password); /* signed in to it now: it held that password */
		pthread_mutex_unlock(&nc.lock);
		if (keep[0])
			nc_secret_set(key, keep);
		else
			nc_secret_delete(key);
		memset(keep, 0, sizeof(keep));
	}
}

static void login_step(int64_t *wait)
{
	pthread_mutex_lock(&nc.lock);
	const enum nextcloud_login st = nc.login_state;
	char server[512];
	copy(server, sizeof(server), nc.server);
	struct nc_login flow = nc.flow;
	const int64_t next_poll = nc.flow_next_poll, deadline = nc.flow_deadline;
	pthread_mutex_unlock(&nc.lock);

	if (st == NEXTCLOUD_STARTING) {
		struct nc_login started;
		const enum nc_result r = nc_login_start(server, &started, stop_cb, NULL);
		pthread_mutex_lock(&nc.lock);
		if (nc.login_state == NEXTCLOUD_STARTING && strcmp(nc.server, server) == 0) {
			if (r == NC_OK) {
				nc.flow = started;
				nc.login_state = NEXTCLOUD_WAITING;
				nc.flow_deadline = now_ms() + LOGIN_FLOW_MS;
				nc.flow_next_poll = now_ms() + LOGIN_POLL_MS;
				nc.message[0] = '\0';
			} else {
				nc.login_state = nc.before_sign_in;
				copy(nc.message, sizeof(nc.message),
				     obs_module_text(r == NC_TLS ? "Nextcloud.Error.Tls"
						     : r == NC_BAD_ANSWER || r == NC_NOT_FOUND
							     ? "Nextcloud.Error.NotNextcloud"
							     : "Nextcloud.Error.Unreachable"));
				blog(LOG_INFO, "[CTD] nextcloud: sign-in couldn't start: %s", nc_result_name(r));
			}
			changed_locked();
		}
		pthread_mutex_unlock(&nc.lock);
		notify();
		return;
	}
	if (st != NEXTCLOUD_WAITING)
		return;
	const int64_t t = now_ms();
	if (t >= deadline) {
		pthread_mutex_lock(&nc.lock);
		if (nc.login_state == NEXTCLOUD_WAITING) {
			nc.login_state = nc.before_sign_in;
			copy(nc.message, sizeof(nc.message), obs_module_text("Nextcloud.Error.Timeout"));
			memset(&nc.flow, 0, sizeof(nc.flow));
			changed_locked();
		}
		pthread_mutex_unlock(&nc.lock);
		notify();
		return;
	}
	if (t < next_poll) {
		if (next_poll - t < *wait)
			*wait = next_poll - t;
		return;
	}
	struct nc_credentials cred;
	enum nc_result r = nc_login_poll(server, &flow, &cred, stop_cb, NULL);
	if (r == NC_PENDING || r == NC_UNREACHABLE || r == NC_BUSY || r == NC_SERVER) {
		pthread_mutex_lock(&nc.lock);
		nc.flow_next_poll = now_ms() + LOGIN_POLL_MS;
		pthread_mutex_unlock(&nc.lock);
		if (LOGIN_POLL_MS < *wait)
			*wait = LOGIN_POLL_MS;
		return;
	}
	char user[256] = "", display[256] = "";
	bool stored = false;
	if (r == NC_OK) {
		struct nc_conn c = {.server = server,
				    .login = cred.login,
				    .password = cred.app_password,
				    .interrupt = stop_cb};
		r = nc_whoami(&c, user, sizeof(user), display, sizeof(display));
		if (r == NC_OK) {
			char key[800];
			account_key(key, sizeof(key), cred.login, server);
			stored = nc_secret_set(key, cred.app_password);
		}
		if (r != NC_OK || !stored) {
			discard_credentials(server, &cred, false); /* Login Flow hands it out once: don't leave it */
			if (r == NC_OK)
				r = NC_LOCAL_FILE; /* "the keychain" below */
		}
	}
	bool kept = false;
	pthread_mutex_lock(&nc.lock);
	if (nc.login_state == NEXTCLOUD_WAITING && strcmp(nc.server, server) == 0) {
		if (r == NC_OK && stored) {
			copy(nc.login, sizeof(nc.login), cred.login);
			copy(nc.user, sizeof(nc.user), user);
			copy(nc.display, sizeof(nc.display), display);
			copy(nc.password, sizeof(nc.password), cred.app_password);
			nc.cred_gen++;
			nc.login_state = NEXTCLOUD_SIGNED_IN;
			nc.message[0] = '\0';
			nc.made_dir[0] = '\0';
			kept = true;
			blog(LOG_INFO, "[CTD] nextcloud: signed in");
		} else {
			nc.login_state = nc.before_sign_in;
			copy(nc.message, sizeof(nc.message),
			     obs_module_text(r == NC_LOCAL_FILE ? "Nextcloud.Error.Keychain"
								: "Nextcloud.Error.SignIn"));
			blog(LOG_INFO, "[CTD] nextcloud: sign-in failed: %s", nc_result_name(r));
		}
		memset(&nc.flow, 0, sizeof(nc.flow));
		changed_locked();
	}
	pthread_mutex_unlock(&nc.lock);
	if (r == NC_OK && stored && !kept)
		discard_credentials(server, &cred, true); /* cancelled meanwhile */
	if (kept)
		persist(true, false);
	memset(&cred, 0, sizeof(cred));
	notify();
}

static void revoke_step(int64_t *wait)
{
	pthread_mutex_lock(&nc.lock);
	if (!nc.revoke_login[0] || now_ms() < nc.revoke_next) {
		if (nc.revoke_login[0] && nc.revoke_next - now_ms() < *wait)
			*wait = nc.revoke_next - now_ms();
		pthread_mutex_unlock(&nc.lock);
		return;
	}
	char server[512], login[256], password[256];
	copy(server, sizeof(server), nc.revoke_server);
	copy(login, sizeof(login), nc.revoke_login);
	copy(password, sizeof(password), nc.revoke_password);
	const uint64_t gen = nc.revoke_gen;
	pthread_mutex_unlock(&nc.lock);

	char key[800], legacy[800] = "";
	revoke_key(key, sizeof(key), login, server);
	if (!password[0] && !nc_secret_get(key, password, sizeof(password))) { /* after a restart */
		/* a sign-out from an older version left it under the account's own entry: only usable while that account
		 * isn't signed in again (then the entry holds the new password) */
		pthread_mutex_lock(&nc.lock);
		const bool current = is_current_account_locked(login, server);
		pthread_mutex_unlock(&nc.lock);
		if (!current) {
			account_key(legacy, sizeof(legacy), login, server);
			if (!nc_secret_get(legacy, password, sizeof(password)))
				legacy[0] = '\0';
		}
	}
	enum nc_result r = NC_OK;
	if (password[0]) {
		struct nc_conn c = {.server = server, .login = login, .password = password, .interrupt = stop_cb};
		r = nc_revoke(&c);
		blog(LOG_INFO, "[CTD] nextcloud: signed out (app password revoked: %s)", nc_result_name(r));
	}
	memset(password, 0, sizeof(password));
	if (r == NC_ABORTED)
		return; /* quitting: the next start does it */
	if (nc_result_transient(r)) {
		pthread_mutex_lock(&nc.lock);
		nc.revoke_next = now_ms() + REVOKE_RETRY_MS;
		pthread_mutex_unlock(&nc.lock);
		return;
	}
	pthread_mutex_lock(&nc.lock);
	/* signed out again meanwhile: the entry holds that newer password now, still to be revoked */
	const bool mine = nc.revoke_gen == gen;
	const bool current = is_current_account_locked(login, server);
	if (mine) {
		nc.revoke_login[0] = nc.revoke_server[0] = '\0';
		memset(nc.revoke_password, 0, sizeof(nc.revoke_password));
	}
	pthread_mutex_unlock(&nc.lock);
	if (mine)
		nc_secret_delete(key);
	if (legacy[0] && !current) /* same worker thread as login_step: a sign-in can't have stored it meanwhile */
		nc_secret_delete(legacy);
	persist(true, false);
}

/* ---- the worker: files ------------------------------------------------------------------------------------------ */

struct work {
	char id[33];
	char *path, *target;
	enum nc_state state;
	int64_t size, mtime, chunk_size;
	char sha256[65];
	char etag[80];
	unsigned failures;
	uint64_t gen; /* the account it runs for */
};

static void set_active(const char *name, int step, int percent)
{
	pthread_mutex_lock(&nc.lock);
	if (nc.active_step != step || nc.active_percent != percent || strcmp(nc.active_name, name) != 0) {
		copy(nc.active_name, sizeof(nc.active_name), name);
		nc.active_step = step;
		nc.active_percent = percent;
		changed_locked();
	}
	pthread_mutex_unlock(&nc.lock);
}

struct progress_ctx {
	const char *name;
	int step;
	int last;
};

static void on_progress(void *opaque, int64_t done, int64_t total)
{
	struct progress_ctx *p = opaque;
	const int pct = total > 0 ? (int)(done * 100 / total) : 0;
	if (pct != p->last) {
		p->last = pct;
		set_active(p->name, p->step, pct);
		notify();
	}
}

/* settling: cheap, every item at once */
static void settle_items(int64_t *wait)
{
	pthread_mutex_lock(&nc.lock);
	size_t count = 0;
	struct {
		char id[33];
		char *path;
	} *list = nc.n ? bzalloc(sizeof(*list) * nc.n) : NULL;
	for (size_t i = 0; i < nc.n; i++)
		if (nc.items[i].it.state == NC_ST_SETTLING) {
			memcpy(list[count].id, nc.items[i].it.id, 33);
			list[count].path = strdup(nc.items[i].it.path);
			count++;
		}
	pthread_mutex_unlock(&nc.lock);

	bool any_change = false;
	for (size_t k = 0; k < count; k++) {
		int64_t size = -1, mtime = 0;
		const bool there = nc_file_stat(list[k].path, &size, &mtime);
		const int64_t t = now_ms();
		pthread_mutex_lock(&nc.lock);
		struct nc_queued *e = find_locked(list[k].id);
		if (e && e->it.state == NC_ST_SETTLING) {
			if (!there) {
				if (!e->missing_since)
					e->missing_since = t;
				if (t - e->missing_since > MISSING_GIVE_UP_MS) {
					e->it.state = NC_ST_FAILED;
					copy(e->it.error, sizeof(e->it.error), obs_module_text("Nextcloud.Item.Gone"));
					any_change = true;
				}
			} else {
				e->missing_since = 0;
				if (size == e->seen_size && mtime == e->seen_mtime) {
					if (t - e->since >= NC_SETTLE_MS) {
						e->it.state = NC_ST_QUEUED;
						any_change = true;
					}
				} else {
					e->seen_size = size;
					e->seen_mtime = mtime;
					e->since = t;
				}
			}
			if (e->it.state == NC_ST_SETTLING && *wait > 1000)
				*wait = 1000;
		}
		pthread_mutex_unlock(&nc.lock);
		free(list[k].path);
	}
	bfree(list);
	if (any_change) {
		pthread_mutex_lock(&nc.lock);
		changed_locked();
		pthread_mutex_unlock(&nc.lock);
		persist(false, true);
		notify();
	}
}

/* the next item with work to do now (or the time until one has), copied out */
static bool next_work(struct work *w, int64_t *wait)
{
	const int64_t t = wall_ms();
	bool found = false;
	pthread_mutex_lock(&nc.lock);
	for (size_t i = 0; i < nc.n && !found; i++) {
		struct nc_item *it = &nc.items[i].it;
		if (it->state != NC_ST_QUEUED && it->state != NC_ST_HASHING && it->state != NC_ST_UPLOADING &&
		    it->state != NC_ST_VERIFYING)
			continue;
		if (it->next_try > t) {
			if (it->next_try - t < *wait)
				*wait = it->next_try - t;
			continue;
		}
		memcpy(w->id, it->id, 33);
		w->path = strdup(it->path);
		w->target = strdup(it->target);
		w->state = it->state;
		w->size = it->size;
		w->mtime = it->mtime;
		w->chunk_size = it->chunk_size;
		memcpy(w->sha256, it->sha256, 65);
		memcpy(w->etag, it->etag, sizeof(w->etag));
		w->failures = it->failures;
		w->gen = nc.cred_gen;
		found = true;
	}
	pthread_mutex_unlock(&nc.lock);
	return found;
}

static void work_free(struct work *w)
{
	free(w->path);
	free(w->target);
	w->path = w->target = NULL;
}

/* applies a step's outcome to the item and saves the journal */
static void finish(const struct work *w, enum nc_state state, const char *error, bool failed_try, int retry_after_s)
{
	pthread_mutex_lock(&nc.lock);
	struct nc_queued *e = find_locked(w->id);
	if (e && in_progress(e->it.state)) {
		/* the option is read here, under the lock: unticked meanwhile means keep, don't ask */
		if (state == NC_ST_VERIFIED && !nc.ask_delete)
			state = NC_ST_KEPT;
		if ((e->it.state == NC_ST_VERIFIED) != (state == NC_ST_VERIFIED))
			nc.offers_seq++;
		e->it.state = state;
		e->it.size = w->size;
		e->it.mtime = w->mtime;
		e->it.chunk_size = w->chunk_size;
		memcpy(e->it.sha256, w->sha256, 65);
		memcpy(e->it.etag, w->etag, sizeof(e->it.etag));
		if (strcmp(e->it.target, w->target) != 0) {
			free(e->it.target);
			e->it.target = strdup(w->target);
		}
		if (failed_try) {
			e->it.failures++;
			e->it.next_try = wall_ms() + nc_retry_ms(e->it.failures, retry_after_s);
		} else {
			e->it.failures = 0;
			e->it.next_try = 0;
		}
		copy(e->it.error, sizeof(e->it.error), error);
		if (state == NC_ST_SETTLING) {
			e->since = now_ms();
			e->seen_size = -2;
		}
		changed_locked();
	}
	nc.active_name[0] = '\0';
	nc.active_step = 0;
	nc.active_percent = 0;
	nc.journal_dirty = false; /* saved just below */
	pthread_mutex_unlock(&nc.lock);
	persist(false, true);
	notify();
}

static const char *error_text(enum nc_result r)
{
	switch (r) {
	case NC_UNREACHABLE:
		return obs_module_text("Nextcloud.Error.Unreachable");
	case NC_TLS:
		return obs_module_text("Nextcloud.Error.Tls");
	case NC_NO_SPACE:
		return obs_module_text("Nextcloud.Error.NoSpace");
	case NC_BUSY:
	case NC_SERVER:
		return obs_module_text("Nextcloud.Error.Server");
	case NC_LOCKED:
		return obs_module_text("Nextcloud.Error.Locked");
	case NC_FORBIDDEN:
		return obs_module_text("Nextcloud.Error.Forbidden");
	case NC_CONFLICT:
		return obs_module_text("Nextcloud.Error.Conflict");
	case NC_LOCAL_FILE:
		return obs_module_text("Nextcloud.Item.Unreadable");
	default:
		return obs_module_text("Nextcloud.Error.NotNextcloud");
	}
}

/* a refusal of the app password stops everything until the person signs in again */
static void refused(uint64_t gen)
{
	pthread_mutex_lock(&nc.lock);
	if (nc.login_state == NEXTCLOUD_SIGNED_IN && nc.cred_gen == gen) {
		nc.login_state = NEXTCLOUD_REFUSED;
		copy(nc.message, sizeof(nc.message), obs_module_text("Nextcloud.Error.Refused"));
		changed_locked();
		blog(LOG_WARNING, "[CTD] nextcloud: the server refused the app password; sign in again");
	}
	pthread_mutex_unlock(&nc.lock);
	notify();
}

static bool account_changed(const struct work *w)
{
	pthread_mutex_lock(&nc.lock);
	const bool other = nc.cred_gen != w->gen;
	pthread_mutex_unlock(&nc.lock);
	return other;
}

/* a step's network problem: retried later, or the item fails */
static void step_failed(struct work *w, enum nc_result r, int retry_after_s)
{
	if (r == NC_ABORTED || account_changed(w)) {
		finish(w, w->state, "", false, 0); /* paused, quitting, signed out: picks up later, no failure */
		return;
	}
	if (r == NC_AUTH) {
		refused(w->gen);
		finish(w, w->state, obs_module_text("Nextcloud.Error.Refused"), false, 0);
		return;
	}
	if (r == NC_CONFLICT) {
		pthread_mutex_lock(&nc.lock);
		nc.made_dir[0] = '\0'; /* a folder went away: make it again */
		pthread_mutex_unlock(&nc.lock);
	}
	if (nc_result_transient(r)) {
		finish(w, w->state, error_text(r), true, retry_after_s);
		return;
	}
	blog(LOG_WARNING, "[CTD] nextcloud: \"%s\" failed: %s", nc_base_name(w->path), nc_result_name(r));
	finish(w, NC_ST_FAILED, error_text(r), false, 0);
}

static bool ensure_dir(struct nc_conn *c, const char *target, enum nc_result *r)
{
	char dir[1024];
	copy(dir, sizeof(dir), target);
	char *slash = strrchr(dir, '/');
	if (!slash) {
		*r = NC_OK;
		return true;
	}
	*slash = '\0';
	pthread_mutex_lock(&nc.lock);
	const bool made = strcmp(nc.made_dir, dir) == 0;
	pthread_mutex_unlock(&nc.lock);
	if (made) {
		*r = NC_OK;
		return true;
	}
	*r = nc_mkdirs(c, dir);
	if (*r != NC_OK)
		return false;
	pthread_mutex_lock(&nc.lock);
	copy(nc.made_dir, sizeof(nc.made_dir), dir);
	pthread_mutex_unlock(&nc.lock);
	return true;
}

/* "a (3).mkv" -> "a.mkv": the name numbers are counted from (malloc'd) */
static char *unnumbered(const char *target)
{
	char *out = strdup(target);
	if (!out)
		return NULL;
	char *slash = strrchr(out, '/');
	char *base = slash ? slash + 1 : out;
	char *dot = strrchr(base, '.');
	char *stem_end = dot && dot != base ? dot : base + strlen(base);
	/* " (N)" right before the extension, N = 2..99 */
	char *p = stem_end;
	if (p - base >= 5 && p[-1] == ')') {
		char *q = p - 2;
		while (q > base && *q >= '0' && *q <= '9')
			q--;
		if (*q == '(' && q > base && q[-1] == ' ' && p - 1 - (q + 1) >= 1 && p - 1 - (q + 1) <= 2) {
			const int k = atoi(q + 1);
			if (k >= 2 && k <= 99)
				memmove(q - 1, stem_end, strlen(stem_end) + 1);
		}
	}
	return out;
}

/* "a.mkv" -> "a (2).mkv" (malloc'd) */
static char *numbered(const char *target, int k)
{
	const char *slash = strrchr(target, '/');
	const char *base = slash ? slash + 1 : target;
	const char *dot = strrchr(base, '.');
	const bool ext = dot && dot != base;
	const size_t stem = ext ? (size_t)(dot - target) : strlen(target);
	const size_t len = strlen(target) + 16;
	char *out = malloc(len);
	if (out)
		snprintf(out, len, "%.*s (%d)%s", (int)stem, target, k, ext ? dot : "");
	return out;
}

/* back to claiming a name: something else is at the target */
static void reclaim(struct nc_conn *c, struct work *w)
{
	if (w->chunk_size > 0)
		nc_upload_abandon(c, w->id);
	w->chunk_size = 0;
	w->etag[0] = '\0';
	finish(w, NC_ST_QUEUED, "", false, 0);
}

static void do_hash_and_claim(struct nc_conn *c, struct work *w)
{
	const char *name = nc_base_name(w->path);
	int64_t size0 = -1, mtime0 = 0, size1 = -1, mtime1 = 0;
	if (!nc_file_stat(w->path, &size0, &mtime0)) {
		finish(w, NC_ST_SETTLING, "", false, 0);
		return;
	}
	/* hashed before (a retry after a network problem): unchanged, it isn't read again */
	if (!w->sha256[0] || w->size != size0 || w->mtime != mtime0) {
		set_active(name, 1, 0);
		notify();
		char sha[65];
		int64_t hashed = 0;
		if (!sha256_file(w->path, sha, &hashed, interrupt_cb, &w->gen)) {
			if (nc.stop || paused_now() || account_changed(w))
				finish(w, NC_ST_QUEUED, "", false, 0);
			else if (w->failures + 1 < HASH_TRIES) /* a disk or share that hiccuped: try again later */
				finish(w, NC_ST_QUEUED, obs_module_text("Nextcloud.Item.Unreadable"), true, 0);
			else
				finish(w, NC_ST_FAILED, obs_module_text("Nextcloud.Item.Unreadable"), false, 0);
			return;
		}
		if (!nc_file_stat(w->path, &size1, &mtime1) || size1 != size0 || mtime1 != mtime0 || hashed != size0) {
			w->sha256[0] = '\0';
			finish(w, NC_ST_SETTLING, "", false, 0); /* still being written */
			return;
		}
		w->size = size0;
		w->mtime = mtime0;
		memcpy(w->sha256, sha, 65);
	}

	/* claim a free name in the day's folder: nothing on Nextcloud and no other queued file there */
	enum nc_result r;
	if (!ensure_dir(c, w->target, &r)) {
		step_failed(w, r, c->retry_after_s);
		return;
	}
	char *orig = unnumbered(w->target);
	if (!orig) {
		finish(w, NC_ST_FAILED, obs_module_text("Nextcloud.Error.NoName"), false, 0);
		return;
	}
	free(w->target);
	w->target = strdup(orig);
	for (int k = 2;; k++) {
		pthread_mutex_lock(&nc.lock);
		const bool taken = target_taken_locked(w->target, w->id);
		pthread_mutex_unlock(&nc.lock);
		if (!taken) {
			int64_t remote = -1;
			r = nc_stat(c, w->target, &remote, NULL, NULL);
			if (r == NC_NOT_FOUND)
				break;
			if (r != NC_OK) {
				free(orig);
				step_failed(w, r, c->retry_after_s);
				return;
			}
		}
		char *next = k <= 99 ? numbered(orig, k) : NULL;
		if (!next) {
			free(orig);
			finish(w, NC_ST_FAILED, obs_module_text("Nextcloud.Error.NoName"), false, 0);
			return;
		}
		free(w->target);
		w->target = next;
	}
	free(orig);
	w->chunk_size = nc_chunk_size(w->size);
	w->etag[0] = '\0';
	finish(w, NC_ST_UPLOADING, "", false, 0);
}

/* A file of our size is at the target and we have no ETag for it: the chunked upload's assembly was cut off (a quit,
 * a sign-out, a timeout) while the server finished it. Read it back: our bytes, it is ours and checked (both checks
 * passed here); anything else is someone else's file, left alone (no DELETE), and ours goes under another name. */
static void adopt_or_reclaim(struct nc_conn *c, struct work *w, const char *etag)
{
	const char *name = nc_base_name(w->path);
	set_active(name, 3, 0);
	notify();
	struct progress_ctx p = {.name = name, .step = 3, .last = -1};
	char remote_sha[65] = "";
	int64_t read = -1;
	const enum nc_result r = nc_read_back(c, w->target, remote_sha, &read, on_progress, &p);
	if (r == NC_NOT_FOUND) {
		finish(w, NC_ST_UPLOADING, "", false, 0); /* gone meanwhile: upload it there */
		return;
	}
	if (r != NC_OK) {
		step_failed(w, r, c->retry_after_s);
		return;
	}
	if (nc_verify(w->size, w->sha256, read, remote_sha) != NC_VERIFY_OK) {
		reclaim(c, w);
		return;
	}
	blog(LOG_INFO, "[CTD] nextcloud: \"%s\" was already assembled on Nextcloud; read back and checked", name);
	nc_upload_abandon(c, w->id); /* normally gone with the assembly */
	copy(w->etag, sizeof(w->etag), etag);
	finish(w, NC_ST_VERIFIED, "", false, 0); /* KEPT when the offer is off (decided in finish) */
}

static void do_upload(struct nc_conn *c, struct work *w)
{
	const char *name = nc_base_name(w->path);
	/* something at the target already: ours with our ETag (a crash right after the server assembled it), or, with
	 * no ETag recorded, when the bytes read back are ours (an assembly cut off while the server finished it) */
	int64_t remote = -1;
	char etag[80] = "";
	enum nc_result r = nc_stat(c, w->target, &remote, NULL, etag);
	if (r == NC_OK) {
		switch (nc_found_at_target(w->etag, w->chunk_size, w->size, etag, remote)) {
		case NC_FOUND_OURS:
			finish(w, NC_ST_VERIFYING, "", false, 0);
			return;
		case NC_FOUND_CHECK:
			adopt_or_reclaim(c, w, etag);
			return;
		case NC_FOUND_TAKEN:
			break;
		}
		reclaim(c, w); /* someone else's file took the name: never replaced */
		return;
	}
	if (r != NC_NOT_FOUND) {
		step_failed(w, r, c->retry_after_s);
		return;
	}
	if (!ensure_dir(c, w->target, &r)) {
		step_failed(w, r, c->retry_after_s);
		return;
	}
	struct progress_ctx p = {.name = name, .step = 2, .last = -1};
	set_active(name, 2, 0);
	notify();
	const struct nc_upload up = {.local_path = w->path,
				     .size = w->size,
				     .mtime = w->mtime,
				     .target = w->target,
				     .upload_id = w->id,
				     .chunk_size = w->chunk_size,
				     .progress = on_progress,
				     .opaque = &p};
	r = nc_upload_file(c, &up);
	int64_t now_size = -1, now_mtime = 0;
	const bool there = nc_file_stat(w->path, &now_size, &now_mtime);
	switch (r) {
	case NC_OK:
		copy(w->etag, sizeof(w->etag), c->etag);
		blog(LOG_INFO, "[CTD] nextcloud: sent \"%s\" (%lld bytes); checking it", name, (long long)w->size);
		finish(w, NC_ST_VERIFYING, "", false, 0);
		return;
	case NC_EXISTS:
		reclaim(c, w); /* the name was taken between the claim and now */
		return;
	case NC_CHANGED:
	changed:
		nc_upload_abandon(c, w->id);
		w->sha256[0] = '\0';
		w->chunk_size = 0;
		w->size = -1;
		w->etag[0] = '\0';
		finish(w, NC_ST_SETTLING, "", false, 0);
		return;
	case NC_TOO_LARGE:
		nc_upload_abandon(c, w->id);
		if (nc_chunk_smaller(w->size, w->chunk_size) <= 0) {
			finish(w, NC_ST_FAILED, obs_module_text("Nextcloud.Error.TooLarge"), false, 0);
		} else {
			/* never under 5 MB, never more than Nextcloud's 10000 chunks */
			w->chunk_size = nc_chunk_smaller(w->size, w->chunk_size);
			blog(LOG_INFO, "[CTD] nextcloud: the server refused the chunk size; trying %lld bytes",
			     (long long)w->chunk_size);
			finish(w, NC_ST_UPLOADING, "", false, 0);
		}
		return;
	case NC_LOCAL_FILE:
		if (!there) {
			finish(w, NC_ST_FAILED, obs_module_text("Nextcloud.Item.Gone"), false, 0);
			return;
		}
		if (now_size != w->size || now_mtime != w->mtime)
			goto changed; /* it shrank or was rewritten while being read */
		break;
	default:
		break;
	}
	step_failed(w, r, c->retry_after_s);
}

static void do_verify(struct nc_conn *c, struct work *w)
{
	const char *name = nc_base_name(w->path);
	set_active(name, 3, 0);
	notify();
	/* check 1: the size Nextcloud reports, for our file (our ETag) */
	int64_t remote = -1;
	bool is_dir = false;
	char etag[80];
	enum nc_result r = nc_stat(c, w->target, &remote, &is_dir, etag);
	if (r == NC_NOT_FOUND || (r == NC_OK && is_dir)) {
		blog(LOG_WARNING, "[CTD] nextcloud: \"%s\" isn't on Nextcloud any more; sending it again", name);
		reclaim(c, w);
		return;
	}
	if (r != NC_OK) {
		step_failed(w, r, c->retry_after_s);
		return;
	}
	if (w->etag[0] && strcmp(etag, w->etag) != 0) {
		/* another file is there now (another device): ours is gone or replaced. Never touch it. */
		blog(LOG_WARNING,
		     "[CTD] nextcloud: \"%s\" on Nextcloud was replaced by another file; sending it again "
		     "under another name",
		     name);
		reclaim(c, w);
		return;
	}
	enum nc_verify v;
	char remote_sha[65] = "";
	if (remote != w->size) {
		v = NC_VERIFY_SIZE;
	} else {
		/* check 2: the same bytes, read back */
		struct progress_ctx p = {.name = name, .step = 3, .last = -1};
		int64_t read = -1;
		r = nc_read_back(c, w->target, remote_sha, &read, on_progress, &p);
		if (r != NC_OK) {
			step_failed(w, r, c->retry_after_s);
			return;
		}
		v = nc_verify(w->size, w->sha256, read, remote_sha);
	}

	if (v == NC_VERIFY_OK) {
		blog(LOG_INFO, "[CTD] nextcloud: \"%s\" is on Nextcloud and checked (size and SHA-256)", name);
		finish(w, NC_ST_VERIFIED, "", false, 0); /* KEPT when the offer is off (decided in finish) */
		return;
	}
	blog(LOG_WARNING, "[CTD] nextcloud: \"%s\": Nextcloud's copy doesn't match (%s)", name,
	     v == NC_VERIFY_SIZE ? "size" : "SHA-256");
	pthread_mutex_lock(&nc.lock);
	struct nc_queued *e = find_locked(w->id);
	const int fails = e ? ++e->check_failures : MAX_CHECK_FAILURES;
	pthread_mutex_unlock(&nc.lock);
	/* our own wrong copy goes, only if it is still exactly the file our upload made */
	bool removed = false;
	if (w->etag[0]) {
		r = nc_delete(c, w->target, w->etag);
		removed = r == NC_OK || r == NC_NOT_FOUND;
		if (!removed && r != NC_EXISTS) {
			step_failed(w, r, c->retry_after_s);
			return;
		}
	}
	if (fails >= MAX_CHECK_FAILURES || !removed) {
		finish(w, NC_ST_FAILED, obs_module_text("Nextcloud.Item.Mismatch"), false, 0);
		return;
	}
	nc_upload_abandon(c, w->id);
	w->etag[0] = '\0';
	finish(w, NC_ST_UPLOADING, "", false, 0); /* sent again under the same name, now free */
}

static void *worker(void *param)
{
	(void)param;
	os_set_thread_name("ctd-nextcloud");
	while (!nc.stop) {
		int64_t wait = 30000;
		pthread_mutex_lock(&nc.lock);
		const bool dirty = nc.journal_dirty;
		nc.journal_dirty = false;
		pthread_mutex_unlock(&nc.lock);
		if (dirty)
			persist(false, true);
		revoke_step(&wait);
		login_step(&wait);
		settle_items(&wait);

		pthread_mutex_lock(&nc.lock);
		const bool signed_in = nc.login_state == NEXTCLOUD_SIGNED_IN && nc.password[0];
		char server[512], login[256], password[256], user[256];
		copy(server, sizeof(server), nc.server);
		copy(login, sizeof(login), nc.login);
		copy(password, sizeof(password), nc.password);
		copy(user, sizeof(user), nc.user);
		pthread_mutex_unlock(&nc.lock);

		struct work w = {0};
		if (signed_in && !paused_now() && next_work(&w, &wait)) {
			struct nc_conn c = {.server = server,
					    .login = login,
					    .password = password,
					    .user = user,
					    .interrupt = interrupt_cb,
					    .assembly_interrupt = assembly_cb,
					    .opaque = &w.gen};
			switch (w.state) {
			case NC_ST_QUEUED:
			case NC_ST_HASHING:
				do_hash_and_claim(&c, &w);
				break;
			case NC_ST_UPLOADING:
				do_upload(&c, &w);
				break;
			case NC_ST_VERIFYING:
				do_verify(&c, &w);
				break;
			default:
				break;
			}
			work_free(&w);
			wait = 0; /* the next step at once */
		} else if (paused_now()) {
			wait = wait > 2000 ? 2000 : wait; /* notice the stream ending soon */
		}
		memset(password, 0, sizeof(password));
		if (wait > 0)
			os_event_timedwait(nc.wake, (unsigned long)(wait > 60000 ? 60000 : wait));
	}
	return NULL;
}

/* ---- the UI's commands ----------------------------------------------------------------------------------------- */

void nextcloud_status_get(struct nextcloud_status *out)
{
	memset(out, 0, sizeof(*out));
	const bool live = is_live();
	pthread_mutex_lock(&nc.lock);
	out->seq = nc.seq;
	out->login = nc.login_state;
	copy(out->server, sizeof(out->server), nc.server);
	copy(out->account, sizeof(out->account), nc.display[0] ? nc.display : nc.login);
	if (nc.login_state == NEXTCLOUD_WAITING)
		copy(out->login_url, sizeof(out->login_url), nc.flow.login_url);
	copy(out->message, sizeof(out->message), nc.message);
	copy(out->folder, sizeof(out->folder), nc.folder);
	out->recordings = nc.recordings;
	out->replays = nc.replays;
	out->pause_live = nc.pause_live;
	out->ask_delete = nc.ask_delete;
	out->offers_seq = nc.offers_seq;
	for (size_t i = 0; i < nc.n; i++) {
		const struct nc_item *it = &nc.items[i].it;
		if (in_progress(it->state)) {
			out->waiting++;
			if (it->failures > 0) {
				out->retrying++;
				copy(out->retry_message, sizeof(out->retry_message), it->error);
			}
		} else if (it->state == NC_ST_VERIFIED) {
			out->offers++;
		} else if (it->state == NC_ST_FAILED) {
			out->failed++;
			copy(out->failed_message, sizeof(out->failed_message), it->error);
		}
	}
	out->paused_live = out->waiting > 0 && nc.pause_live && live;
	copy(out->active_name, sizeof(out->active_name), nc.active_name);
	out->active_step = nc.active_step;
	out->active_percent = nc.active_percent;
	pthread_mutex_unlock(&nc.lock);
}

void nextcloud_set_notify(void (*cb)(void *opaque), void *opaque)
{
	pthread_mutex_lock(&nc.lock);
	nc.notify = cb;
	nc.notify_opaque = opaque;
	pthread_mutex_unlock(&nc.lock);
}

bool nextcloud_sign_in(const char *server_input, char *message, size_t size)
{
	char server[512];
	const enum nc_server_check chk = nc_normalize_server(server_input, server, sizeof(server));
	if (chk != NC_SERVER_OK) {
		copy(message, size,
		     obs_module_text(chk == NC_SERVER_EMPTY      ? "Nextcloud.Address.Empty"
				     : chk == NC_SERVER_INSECURE ? "Nextcloud.Address.Insecure"
								 : "Nextcloud.Address.Bad"));
		return false;
	}
	pthread_mutex_lock(&nc.lock);
	if (nc.login_state != NEXTCLOUD_STARTING && nc.login_state != NEXTCLOUD_WAITING)
		nc.before_sign_in = nc.login_state;
	copy(nc.server, sizeof(nc.server), server);
	nc.login_state = NEXTCLOUD_STARTING;
	nc.message[0] = '\0';
	memset(&nc.flow, 0, sizeof(nc.flow));
	changed_locked();
	pthread_mutex_unlock(&nc.lock);
	if (size)
		message[0] = '\0';
	os_event_signal(nc.wake);
	notify();
	return true;
}

void nextcloud_cancel_sign_in(void)
{
	pthread_mutex_lock(&nc.lock);
	if (nc.login_state == NEXTCLOUD_STARTING || nc.login_state == NEXTCLOUD_WAITING) {
		nc.login_state = nc.before_sign_in;
		memset(&nc.flow, 0, sizeof(nc.flow));
		changed_locked();
	}
	pthread_mutex_unlock(&nc.lock);
	notify();
}

void nextcloud_sign_out(void)
{
	char drop_key[800] = "", from_key[800] = "", to_key[800] = "", password[256] = "";
	pthread_mutex_lock(&nc.lock);
	if (nc.login[0]) {
		/* an earlier sign-out still waiting to be revoked: forget that password here at least */
		if (nc.revoke_login[0] &&
		    (strcmp(nc.revoke_login, nc.login) != 0 || strcmp(nc.revoke_server, nc.server) != 0))
			revoke_key(drop_key, sizeof(drop_key), nc.revoke_login, nc.revoke_server);
		/* the password moves to its own entry until it is revoked: the account's entry is free for a new sign-in */
		account_key(from_key, sizeof(from_key), nc.login, nc.server);
		revoke_key(to_key, sizeof(to_key), nc.login, nc.server);
		copy(password, sizeof(password), nc.password);
		copy(nc.revoke_server, sizeof(nc.revoke_server), nc.server);
		copy(nc.revoke_login, sizeof(nc.revoke_login), nc.login);
		copy(nc.revoke_password, sizeof(nc.revoke_password), nc.password);
		nc.revoke_next = 0;
		nc.revoke_gen++;
	}
	memset(nc.password, 0, sizeof(nc.password));
	nc.login[0] = nc.user[0] = nc.display[0] = '\0';
	nc.cred_gen++; /* the transfer in progress stops within a second */
	nc.login_state = NEXTCLOUD_SIGNED_OUT;
	nc.message[0] = '\0';
	memset(&nc.flow, 0, sizeof(nc.flow));
	changed_locked();
	pthread_mutex_unlock(&nc.lock);
	if (drop_key[0])
		nc_secret_delete(drop_key);
	if (from_key[0]) {
		if (password[0] && !nc_secret_set(to_key, password))
			blog(LOG_WARNING, "[CTD] nextcloud: the keychain refused the password to revoke; if CTD OBS "
					  "quits before it is revoked, revoke it in Nextcloud");
		nc_secret_delete(from_key);
	}
	memset(password, 0, sizeof(password));
	persist(true, false); /* the pending revoke survives a quit */
	os_event_signal(nc.wake);
	notify();
}

void nextcloud_set_folder(const char *folder)
{
	char clean[512];
	nc_clean_folder(folder, clean, sizeof(clean));
	pthread_mutex_lock(&nc.lock);
	const bool differs = strcmp(nc.folder, clean) != 0;
	if (differs) {
		copy(nc.folder, sizeof(nc.folder), clean);
		changed_locked();
	}
	pthread_mutex_unlock(&nc.lock);
	if (differs)
		persist(true, false);
	notify();
}

void nextcloud_set_options(bool recordings, bool replays, bool pause_live, bool ask_delete)
{
	pthread_mutex_lock(&nc.lock);
	nc.recordings = recordings;
	nc.replays = replays;
	nc.pause_live = pause_live;
	nc.ask_delete = ask_delete;
	if (!ask_delete) /* offers already made: keep those files, don't ask */
		for (size_t i = 0; i < nc.n; i++)
			if (nc.items[i].it.state == NC_ST_VERIFIED) {
				nc.items[i].it.state = NC_ST_KEPT;
				nc.offers_seq++;
			}
	changed_locked();
	pthread_mutex_unlock(&nc.lock);
	persist(true, true);
	os_event_signal(nc.wake);
	notify();
}

void nextcloud_retry(void)
{
	pthread_mutex_lock(&nc.lock);
	for (size_t i = 0; i < nc.n; i++) {
		struct nc_queued *e = &nc.items[i];
		if (e->it.state == NC_ST_FAILED) {
			/* from the start; the name is claimed again (from the original, not "a (2) (3)") */
			e->it.state = NC_ST_SETTLING;
			e->it.sha256[0] = '\0';
			e->it.chunk_size = 0;
			e->it.etag[0] = '\0';
			e->it.size = -1;
			e->it.error[0] = '\0';
			e->check_failures = 0;
			e->missing_since = 0;
			e->since = now_ms();
			e->seen_size = -2;
		}
		e->it.failures = 0;
		e->it.next_try = 0;
	}
	changed_locked();
	pthread_mutex_unlock(&nc.lock);
	persist(false, true);
	os_event_signal(nc.wake);
	notify();
}

size_t nextcloud_offers_get(struct nextcloud_offer **offers)
{
	pthread_mutex_lock(&nc.lock);
	size_t count = 0;
	for (size_t i = 0; i < nc.n; i++)
		if (nc.items[i].it.state == NC_ST_VERIFIED)
			count++;
	*offers = count ? bzalloc(sizeof(**offers) * count) : NULL;
	size_t k = 0;
	for (size_t i = 0; i < nc.n && k < count; i++) {
		const struct nc_item *it = &nc.items[i].it;
		if (it->state != NC_ST_VERIFIED)
			continue;
		memcpy((*offers)[k].id, it->id, 33);
		(*offers)[k].path = bstrdup(it->path);
		(*offers)[k].target = bstrdup(it->target);
		(*offers)[k].size = it->size;
		k++;
	}
	pthread_mutex_unlock(&nc.lock);
	return count;
}

void nextcloud_offers_free(struct nextcloud_offer *offers, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		bfree(offers[i].path);
		bfree(offers[i].target);
	}
	bfree(offers);
}

bool nextcloud_offer_still_valid(const char *id)
{
	pthread_mutex_lock(&nc.lock);
	struct nc_queued *e = find_locked(id);
	char *path = e && e->it.state == NC_ST_VERIFIED ? strdup(e->it.path) : NULL;
	const int64_t size = e ? e->it.size : -1, mtime = e ? e->it.mtime : 0;
	pthread_mutex_unlock(&nc.lock);
	if (!path)
		return false;
	int64_t now_size = -1, now_mtime = 0;
	const bool there = nc_file_stat(path, &now_size, &now_mtime);
	free(path);
	return there && nc_may_delete(true, size, mtime, now_size, now_mtime);
}

void nextcloud_offer_answered(const char *id, bool deleted)
{
	bool changed = false;
	pthread_mutex_lock(&nc.lock);
	struct nc_queued *e = find_locked(id);
	if (e && e->it.state == NC_ST_VERIFIED) {
		e->it.state = deleted ? NC_ST_DELETED : NC_ST_KEPT;
		nc.offers_seq++;
		blog(LOG_INFO, "[CTD] nextcloud: \"%s\": local copy %s", nc_base_name(e->it.path),
		     deleted ? "moved to the trash" : "kept");
		changed_locked();
		changed = true;
	}
	pthread_mutex_unlock(&nc.lock);
	if (changed)
		persist(false, true);
	notify();
}

/* ---- start and stop ----------------------------------------------------------------------------------------------- */

void nextcloud_init(void)
{
	pthread_mutex_init(&nc.lock, NULL);
	pthread_mutex_init(&nc.io_lock, NULL);
	os_event_init(&nc.wake, OS_EVENT_TYPE_AUTO);
	char *dir = ctd_settings_path("");
	if (dir) {
		size_t len = strlen(dir);
		while (len && (dir[len - 1] == '/' || dir[len - 1] == '\\'))
			dir[--len] = '\0';
		nc_secret_set_file_dir(dir);
	}
	bfree(dir);

	load_settings();
	if (nc.server[0] && nc.login[0]) {
		char key[800];
		account_key(key, sizeof(key), nc.login, nc.server);
		if (nc_secret_get(key, nc.password, sizeof(nc.password))) {
			nc.login_state = NEXTCLOUD_SIGNED_IN;
		} else {
			nc.login_state = NEXTCLOUD_REFUSED; /* the address is known; the password is gone */
			copy(nc.message, sizeof(nc.message), obs_module_text("Nextcloud.Error.SignInAgain"));
		}
	}
	nc.cred_gen = 1;
	load_journal();
	nc.seq = 1;

	obs_frontend_add_event_callback(frontend_event, NULL);
	if (pthread_create(&nc.thread, NULL, worker, NULL) == 0)
		nc.thread_started = true;
	blog(LOG_INFO, "[CTD] nextcloud: %s, %zu file(s) in the upload queue%s",
	     nc.login_state == NEXTCLOUD_SIGNED_IN ? "signed in"
	     : nc.login_state == NEXTCLOUD_REFUSED ? "signed out (sign in again)"
						   : "not set up",
	     nc.n, nc.revoke_login[0] ? ", a sign-out to finish" : "");
}

/* Called from obs_module_unload, on quit: after OBS stopped its video, possibly with a recording still running.
 * Bounded: the stop flag makes every transfer's interrupt (polled at least once a second) and a hash in progress
 * give up, the wake ends any wait, and the worker saves the step it was on as unfinished; the queue file then lets the
 * next start resume it. Nothing here waits for the UI thread or for an output to stop. */
void nextcloud_shutdown(void)
{
	/* nothing new comes in from here on */
	obs_frontend_remove_event_callback(frontend_event, NULL);
	pthread_mutex_lock(&nc.lock);
	nc.notify = NULL;
	pthread_mutex_unlock(&nc.lock);

	const int64_t t0 = now_ms();
	nc.stop = true;
	if (nc.wake)
		os_event_signal(nc.wake);
	if (nc.thread_started)
		pthread_join(nc.thread, NULL);
	nc.thread_started = false;
	disconnect_recording(); /* a split file reported meanwhile is still saved below */
	blog(LOG_INFO, "[CTD] nextcloud: stopped in %lld ms", (long long)(now_ms() - t0));

	persist(true, true);

	pthread_mutex_lock(&nc.lock);
	for (size_t i = 0; i < nc.n; i++)
		nc_item_free(&nc.items[i].it);
	bfree(nc.items);
	nc.items = NULL;
	nc.n = nc.cap = 0;
	free(nc.rec_current);
	free(nc.rec_profile);
	nc.rec_current = nc.rec_profile = NULL;
	memset(nc.password, 0, sizeof(nc.password));
	memset(nc.revoke_password, 0, sizeof(nc.revoke_password));
	pthread_mutex_unlock(&nc.lock);
	os_event_destroy(nc.wake);
	nc.wake = NULL;
	pthread_mutex_destroy(&nc.lock);
	pthread_mutex_destroy(&nc.io_lock);
}
