/*
 * Sync groups in OBS. See sync-groups.h and docs/timecode-sync.md.
 *
 * Threads: the round runs on its own thread ("ctd-sync"), ten times a second. CTD sources are told their group delay
 * through their procs (they only store it and pass it to their engine). Anything that changes another source's
 * settings or filters (a local member's sync offset and delay filter) goes to the UI thread with obs_queue_task, so no
 * signal a filter change raises reaches the frontend from this thread.
 */

#include "sync-groups.h"
#include "ws-vendor.h"
#include "../multistream.h"

#include <obs-module.h>
#include <util/bmem.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "ctd-settings.h"

#define TICK_MS 100
#define MAX_GROUPS 16

/* a local member (F6): any source that isn't a CTD source, kept by its UUID */
struct local_member {
	bool used;
	char uuid[40];
	char name[256];
	int nudge_ms;
	int64_t base_offset_ns; /* the source's own sync offset before it joined */
	struct sync_hold hold;
	enum sync_line line;
	enum sync_filter filter;
	bool at_limit;
	bool asked; /* the producer asked for a change (a nudge): apply it at once */
	bool seen;  /* found this round */
	int nudge_step;
};

struct running_group {
	char name[64];
	struct sync_group g;
	char members[SYNC_MAX_MEMBERS][256]; /* source names, by slot */
	enum sync_state last_state[SYNC_MAX_MEMBERS];
	bool announced[SYNC_MAX_MEMBERS];
	char timecode[SYNC_MAX_MEMBERS][16];
	/* F6 */
	struct sync_hold hold[SYNC_MAX_MEMBERS];
	enum sync_reason reason[SYNC_MAX_MEMBERS];
	bool auto_sync;
	bool sync_now; /* Sync all asked; consumed by the next round */
	struct local_member locals[SYNC_MAX_MEMBERS];
	struct sync_line_track line;         /* the real-time line, steadied (local members) */
	bool last_pending[SYNC_MAX_MEMBERS]; /* SyncStatusChanged also when a delay starts or stops waiting */
	int last_pending_ms[SYNC_MAX_MEMBERS];
};

/* one source this round */
struct gathered {
	obs_source_t *source; /* a reference, released at the end of the round */
	char name[256];
	struct ctd_sync_info info;
};

static struct {
	pthread_t thread;
	os_event_t *stop;
	bool running;
	pthread_mutex_t mutex; /* groups (the thread writes, the snapshot and the API read) and settings */
	struct running_group groups[MAX_GROUPS];
	int group_count;
	/* sync-groups.json: {"groups": {name: {mode, maxDelayMs, fixedLatencyMs, autoSync,
	 *                                      local: {uuid: {name, nudgeMs, baseOffsetNs}}}}} */
	obs_data_t *settings;
	bool live; /* some OBS output was active at the last round */
	/* the last CTD Relay feed timing (thread only, apart from timing_profile under the mutex) */
	struct relay_timing timing;
	enum ms_timing_status timing_status;
	char timing_profile[64];
	uint64_t timing_seq;
	uint64_t timing_at_ns;  /* when that read came in: a read older than 10 s says nothing about now */
	bool relay_member_seen; /* a member played a Relay feed at the last round: keep asking for timing */
	/* local members taken out whose source hasn't been put back yet (the UI thread does it): their base offset, in
	 * case they are added again before then */
	struct {
		bool used;
		char uuid[40];
		int64_t base_ns;
	} restoring[SYNC_MAX_MEMBERS];
	bool mutex_ready;
} manager;

#define TIMING_STALE_NS 10000000000ull

/* ---------------------------------------------------------------- storage -- */

/* CTD OBS's CTD settings folder, or the plugin's own config folder (ctd-settings.c) */
static char *config_file(void)
{
	return ctd_settings_path("sync-groups.json");
}

/* call with the mutex held */
static void save_settings(void)
{
	char *file = config_file();
	if (file && !obs_data_save_json_safe(manager.settings, file, "tmp", "bak"))
		blog(LOG_WARNING, "[CTD] live-source: couldn't save the sync group settings");
	bfree(file);
}

/* call with the mutex held: a group's object in the settings, made if asked */
static obs_data_t *group_settings(const char *name, bool create)
{
	obs_data_t *groups = obs_data_get_obj(manager.settings, "groups");
	if (!groups) {
		if (!create)
			return NULL;
		groups = obs_data_create();
		obs_data_set_obj(manager.settings, "groups", groups);
	}
	obs_data_t *mine = obs_data_get_obj(groups, name);
	if (!mine && create) {
		mine = obs_data_create();
		obs_data_set_string(mine, "mode", "align");
		obs_data_set_int(mine, "maxDelayMs", 1000);
		obs_data_set_obj(groups, name, mine);
	}
	obs_data_release(groups);
	return mine;
}

/* call with the mutex held: a group's settings into its controller */
static void apply_settings(struct running_group *r)
{
	obs_data_t *mine = group_settings(r->name, false);
	r->g.mode = SYNC_ALIGN_TO_SLOWEST;
	r->g.max_delay_ms = 1000;
	r->g.fixed_latency_ms = 0;
	r->auto_sync = false; /* F6: off by default */
	if (mine) {
		r->g.mode = strcmp(obs_data_get_string(mine, "mode"), "fixed") == 0 ? SYNC_FIXED_LATENCY
										    : SYNC_ALIGN_TO_SLOWEST;
		const long long max = obs_data_get_int(mine, "maxDelayMs");
		if (max > 0)
			r->g.max_delay_ms = max > 5000 ? 5000 : (int)max;
		r->g.fixed_latency_ms = (int)obs_data_get_int(mine, "fixedLatencyMs");
		r->auto_sync = obs_data_get_bool(mine, "autoSync");
	}
	obs_data_release(mine);
}

static struct running_group *find_group(const char *name, bool create);

bool sync_groups_configure(const char *name, int mode, int max_delay_ms, int fixed_latency_ms)
{
	if (!name || !*name || strlen(name) >= 64 || !manager.running)
		return false;
	pthread_mutex_lock(&manager.mutex);
	obs_data_t *mine = group_settings(name, true);
	if (mode >= 0)
		obs_data_set_string(mine, "mode", mode == SYNC_FIXED_LATENCY ? "fixed" : "align");
	if (max_delay_ms >= 0)
		obs_data_set_int(mine, "maxDelayMs", max_delay_ms < 1 ? 1 : max_delay_ms > 5000 ? 5000 : max_delay_ms);
	if (fixed_latency_ms >= 0)
		obs_data_set_int(mine, "fixedLatencyMs", fixed_latency_ms);
	obs_data_release(mine);
	save_settings();
	for (int i = 0; i < manager.group_count; i++)
		if (strcmp(manager.groups[i].name, name) == 0)
			apply_settings(&manager.groups[i]);
	pthread_mutex_unlock(&manager.mutex);
	blog(LOG_INFO, "[CTD] live-source: sync group \"%s\" settings changed", name);
	return true;
}

bool sync_groups_set_auto(const char *name, bool auto_sync)
{
	if (!name || !*name || strlen(name) >= 64 || !manager.running)
		return false;
	pthread_mutex_lock(&manager.mutex);
	obs_data_t *mine = group_settings(name, true);
	obs_data_set_bool(mine, "autoSync", auto_sync);
	obs_data_release(mine);
	save_settings();
	for (int i = 0; i < manager.group_count; i++)
		if (strcmp(manager.groups[i].name, name) == 0)
			apply_settings(&manager.groups[i]);
	pthread_mutex_unlock(&manager.mutex);
	blog(LOG_INFO, "[CTD] live-source: sync group \"%s\": Auto-sync %s", name, auto_sync ? "on" : "off");
	return true;
}

bool sync_groups_sync_now(const char *name)
{
	if (!name || !*name || !manager.running)
		return false;
	bool found = false;
	pthread_mutex_lock(&manager.mutex);
	for (int i = 0; i < manager.group_count; i++) {
		if (strcmp(manager.groups[i].name, name) == 0) {
			manager.groups[i].sync_now = true;
			found = true;
		}
	}
	pthread_mutex_unlock(&manager.mutex);
	if (found)
		blog(LOG_INFO, "[CTD] live-source: sync group \"%s\": Sync all", name);
	return found;
}

/* ------------------------------------------------------- local members -- */

static bool is_ctd_source(obs_source_t *source)
{
	const char *id = obs_source_get_unversioned_id(source);
	return id && (strcmp(id, "ctd_live_source") == 0 || strcmp(id, "ctd_live_audio_source") == 0 ||
		      strcmp(id, "ctd_relay_feed_source") == 0);
}

/* a source that can be a local member: an input with a picture or sound, not a CTD source */
static bool can_be_local(obs_source_t *source)
{
	if (!source || obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT || is_ctd_source(source))
		return false;
	const uint32_t flags = obs_source_get_output_flags(source);
	return (flags & (OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO)) != 0;
}

/* call with the mutex held: the group whose settings list this UUID as local, and that entry */
static obs_data_t *find_local_settings(const char *uuid, char *group_out, size_t size)
{
	obs_data_t *groups = obs_data_get_obj(manager.settings, "groups");
	obs_data_t *found = NULL;
	obs_data_item_t *item = groups ? obs_data_first(groups) : NULL;
	while (item) {
		obs_data_t *group = obs_data_item_get_obj(item);
		obs_data_t *locals = group ? obs_data_get_obj(group, "local") : NULL;
		found = locals ? obs_data_get_obj(locals, uuid) : NULL;
		if (found && group_out)
			snprintf(group_out, size, "%s", obs_data_item_get_name(item));
		obs_data_release(locals);
		obs_data_release(group);
		if (found) {
			/* our reference to the item only: obs_data_item_next must not run after this */
			obs_data_item_release(&item);
			break;
		}
		obs_data_item_next(&item);
	}
	obs_data_release(groups);
	return found;
}

/* call with the mutex held: the running local member with this UUID, or NULL */
static struct local_member *running_local(const char *uuid)
{
	for (int gi = 0; gi < manager.group_count; gi++)
		for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
			if (manager.groups[gi].locals[i].used && strcmp(manager.groups[gi].locals[i].uuid, uuid) == 0)
				return &manager.groups[gi].locals[i];
	return NULL;
}

/* call with the mutex held: a running local member by its name (a source that is gone has no UUID to look up) */
static struct local_member *running_local_by_name(const char *name)
{
	for (int gi = 0; gi < manager.group_count; gi++)
		for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
			if (manager.groups[gi].locals[i].used && strcmp(manager.groups[gi].locals[i].name, name) == 0)
				return &manager.groups[gi].locals[i];
	return NULL;
}

/* what the UI thread does to a local member's source */
struct local_apply {
	char uuid[40];
	bool remove;  /* put the sync offset back and take the filter off */
	int delay_ms; /* the picture's delay (held to the filter's limit) and the sound's */
	int64_t base_ns;
	enum sync_filter filter;
};

static void apply_local_task(void *param)
{
	struct local_apply *a = param;
	/* an apply that was queued before the member was taken out must not put its delay back */
	bool member = false;
	if (manager.running) {
		pthread_mutex_lock(&manager.mutex);
		member = running_local(a->uuid) != NULL;
		if (a->remove)
			for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
				if (manager.restoring[i].used && strcmp(manager.restoring[i].uuid, a->uuid) == 0)
					manager.restoring[i].used = false;
		pthread_mutex_unlock(&manager.mutex);
	}
	obs_source_t *source = (a->remove || member) ? obs_get_source_by_uuid(a->uuid) : NULL;
	if (source) {
		const uint32_t flags = obs_source_get_output_flags(source);
		if (flags & OBS_SOURCE_AUDIO)
			obs_source_set_sync_offset(source,
						   a->base_ns + (a->remove ? 0 : (int64_t)a->delay_ms * 1000000));
		obs_source_t *filter = obs_source_get_filter_by_name(source, SYNC_FILTER_NAME);
		const char *want_id = a->remove ? NULL : sync_filter_id(a->filter);
		/* a filter of the wrong kind (the source's picture changed, or someone replaced it): start over */
		if (filter && (!want_id || strcmp(obs_source_get_unversioned_id(filter), want_id) != 0)) {
			obs_source_filter_remove(source, filter);
			obs_source_release(filter);
			filter = NULL;
		}
		if (want_id) {
			obs_data_t *settings = obs_data_create();
			obs_data_set_int(settings, "delay_ms", a->delay_ms);
			if (filter) {
				/* OBS's delay filters start their buffer over on every update: only when it changes */
				obs_data_t *current = obs_source_get_settings(filter);
				if (obs_data_get_int(current, "delay_ms") != a->delay_ms)
					obs_source_update(filter, settings);
				obs_data_release(current);
			} else {
				filter = obs_source_create(want_id, SYNC_FILTER_NAME, settings, NULL);
				if (filter)
					obs_source_filter_add(source, filter);
			}
			obs_data_release(settings);
		}
		obs_source_release(filter);
		obs_source_release(source);
	}
	bfree(a);
}

static void queue_local_apply(const char *uuid, bool remove, int delay_ms, int64_t base_ns, enum sync_filter filter)
{
	struct local_apply *a = bzalloc(sizeof(*a));
	snprintf(a->uuid, sizeof(a->uuid), "%s", uuid);
	a->remove = remove;
	a->delay_ms = delay_ms;
	a->base_ns = base_ns;
	a->filter = filter;
	obs_queue_task(OBS_TASK_UI, apply_local_task, a, false);
}

bool sync_groups_add_local(const char *group, const char *source_name, char *error, size_t error_size)
{
	const char *why = NULL;
	obs_source_t *source = source_name ? obs_get_source_by_name(source_name) : NULL;
	if (!manager.running)
		why = obs_module_text("Sync.Error.NotRunning");
	else if (!group || !*group || strlen(group) >= 64)
		why = obs_module_text("Sync.Error.GroupName");
	else if (!source)
		why = obs_module_text("Sync.Error.NoSource");
	else if (is_ctd_source(source))
		why = obs_module_text("Sync.Error.CtdSource");
	else if (!can_be_local(source))
		why = obs_module_text("Sync.Error.NoMedia");
	if (why) {
		if (error)
			snprintf(error, error_size, "%s", why);
		obs_source_release(source);
		return false;
	}
	const char *uuid = obs_source_get_uuid(source);
	pthread_mutex_lock(&manager.mutex);
	/* limits: 16 groups, 16 local members per group */
	if (!find_group(group, false) && manager.group_count >= MAX_GROUPS) {
		pthread_mutex_unlock(&manager.mutex);
		if (error)
			snprintf(error, error_size, "%s", obs_module_text("Sync.Error.TooManyGroups"));
		obs_source_release(source);
		return false;
	}
	{
		obs_data_t *target = group_settings(group, false);
		obs_data_t *target_locals = target ? obs_data_get_obj(target, "local") : NULL;
		size_t count = 0;
		bool already = false;
		for (obs_data_item_t *item = target_locals ? obs_data_first(target_locals) : NULL; item;
		     obs_data_item_next(&item)) {
			count++;
			already |= strcmp(obs_data_item_get_name(item), uuid) == 0;
		}
		obs_data_release(target_locals);
		obs_data_release(target);
		if (!already && count >= SYNC_MAX_MEMBERS) {
			pthread_mutex_unlock(&manager.mutex);
			if (error)
				snprintf(error, error_size, "%s", obs_module_text("Sync.Error.GroupFull"));
			obs_source_release(source);
			return false;
		}
	}
	char current[64] = "";
	obs_data_t *existing = find_local_settings(uuid, current, sizeof(current));
	int64_t base = obs_source_get_sync_offset(source);
	/* taken out a moment ago and not put back yet: its offset still carries the group delay */
	for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
		if (manager.restoring[i].used && strcmp(manager.restoring[i].uuid, uuid) == 0)
			base = manager.restoring[i].base_ns;
	if (existing) {
		/* moving between groups: keep the offset it had before joining any */
		base = obs_data_get_int(existing, "baseOffsetNs");
		obs_data_release(existing);
		obs_data_t *old = group_settings(current, false);
		obs_data_t *locals = old ? obs_data_get_obj(old, "local") : NULL;
		if (locals)
			obs_data_erase(locals, uuid);
		obs_data_release(locals);
		obs_data_release(old);
	}
	obs_data_t *mine = group_settings(group, true);
	obs_data_t *locals = obs_data_get_obj(mine, "local");
	if (!locals) {
		locals = obs_data_create();
		obs_data_set_obj(mine, "local", locals);
	}
	obs_data_t *entry = obs_data_create();
	obs_data_set_string(entry, "name", obs_source_get_name(source));
	obs_data_set_int(entry, "nudgeMs", 0);
	obs_data_set_int(entry, "baseOffsetNs", base);
	obs_data_set_obj(locals, uuid, entry);
	obs_data_release(entry);
	obs_data_release(locals);
	obs_data_release(mine);
	save_settings();
	find_group(group, true);
	pthread_mutex_unlock(&manager.mutex);
	blog(LOG_INFO, "[CTD] live-source: sync group \"%s\": %s joined (local)", group, obs_source_get_name(source));
	obs_source_release(source);
	return true;
}

/* call with the mutex held: forget a local member everywhere; its source is put back by the caller */
static bool forget_local(const char *uuid, int64_t *base_ns)
{
	char group[64] = "";
	obs_data_t *existing = find_local_settings(uuid, group, sizeof(group));
	if (!existing)
		return false;
	*base_ns = obs_data_get_int(existing, "baseOffsetNs");
	obs_data_release(existing);
	obs_data_t *mine = group_settings(group, false);
	obs_data_t *locals = mine ? obs_data_get_obj(mine, "local") : NULL;
	if (locals)
		obs_data_erase(locals, uuid);
	obs_data_release(locals);
	obs_data_release(mine);
	for (int gi = 0; gi < manager.group_count; gi++)
		for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
			if (manager.groups[gi].locals[i].used && strcmp(manager.groups[gi].locals[i].uuid, uuid) == 0)
				memset(&manager.groups[gi].locals[i], 0, sizeof(manager.groups[gi].locals[i]));
	for (int i = 0; i < SYNC_MAX_MEMBERS; i++) {
		if (!manager.restoring[i].used) {
			manager.restoring[i].used = true;
			snprintf(manager.restoring[i].uuid, sizeof(manager.restoring[i].uuid), "%s", uuid);
			manager.restoring[i].base_ns = *base_ns;
			break;
		}
	}
	save_settings();
	return true;
}

/* a local member's UUID from its source's name, or (for a source that is gone) from the name it was listed under */
static bool local_uuid(const char *source_name, char *uuid, size_t size)
{
	if (!source_name || !*source_name || !manager.running)
		return false;
	obs_source_t *source = obs_get_source_by_name(source_name);
	if (source) {
		snprintf(uuid, size, "%s", obs_source_get_uuid(source));
		obs_source_release(source);
		return true;
	}
	pthread_mutex_lock(&manager.mutex);
	const struct local_member *l = running_local_by_name(source_name);
	if (l)
		snprintf(uuid, size, "%s", l->uuid);
	pthread_mutex_unlock(&manager.mutex);
	return l != NULL;
}

bool sync_groups_remove_local_uuid(const char *uuid)
{
	if (!uuid || !*uuid || !manager.running)
		return false;
	int64_t base = 0;
	pthread_mutex_lock(&manager.mutex);
	const bool found = forget_local(uuid, &base);
	/* queued under the lock: no apply the round works out can land after it */
	if (found)
		queue_local_apply(uuid, true, 0, base, SYNC_FILTER_NONE);
	pthread_mutex_unlock(&manager.mutex);
	if (found)
		blog(LOG_INFO, "[CTD] live-source: a local member left its sync group");
	return found;
}

bool sync_groups_remove_local(const char *source_name)
{
	char uuid[40];
	return local_uuid(source_name, uuid, sizeof(uuid)) && sync_groups_remove_local_uuid(uuid);
}

bool sync_groups_nudge_uuid(const char *uuid, int nudge_ms)
{
	if (!uuid || !*uuid || !manager.running)
		return false;
	nudge_ms = sync_clamp_nudge(nudge_ms);
	pthread_mutex_lock(&manager.mutex);
	obs_data_t *existing = find_local_settings(uuid, NULL, 0);
	if (existing) {
		obs_data_set_int(existing, "nudgeMs", nudge_ms);
		obs_data_release(existing);
		save_settings();
		struct local_member *l = running_local(uuid);
		if (l) {
			l->nudge_ms = nudge_ms; /* at once, so a second click builds on this one */
			l->asked = true;
		}
	}
	pthread_mutex_unlock(&manager.mutex);
	return existing != NULL;
}

bool sync_groups_nudge(const char *source_name, int nudge_ms)
{
	char uuid[40];
	return local_uuid(source_name, uuid, sizeof(uuid)) && sync_groups_nudge_uuid(uuid, nudge_ms);
}

static bool add_candidate(void *param, obs_source_t *source)
{
	struct dstr *names = param;
	if (can_be_local(source)) {
		if (names->len)
			dstr_cat_ch(names, '\n');
		dstr_cat(names, obs_source_get_name(source));
	}
	return true;
}

char *sync_groups_local_candidates(void)
{
	struct dstr names = {0};
	obs_enum_sources(add_candidate, &names);
	if (!names.array)
		return bstrdup("");
	return names.array;
}

/* ------------------------------------------------------------------ round -- */

static bool gather(void *param, obs_source_t *source)
{
	if (!is_ctd_source(source))
		return true;
	struct gathered g = {0};
	calldata_t cd = {0};
	calldata_set_ptr(&cd, "info", &g.info);
	const bool ok = proc_handler_call(obs_source_get_proc_handler(source), "get_sync", &cd);
	calldata_free(&cd);
	if (!ok)
		return true;
	g.source = obs_source_get_ref(source);
	if (!g.source)
		return true;
	snprintf(g.name, sizeof(g.name), "%s", obs_source_get_name(source));
	DARRAY(struct gathered) *all = param;
	da_push_back(*all, &g);
	return true;
}

static bool output_active(void *param, obs_output_t *output)
{
	bool *live = param;
	if (obs_output_active(output))
		*live = true;
	return !*live;
}

/* F6: some OBS output is active (stream, recording, replay buffer, virtual camera, the vertical canvas's outputs) */
static bool obs_is_live(void)
{
	bool live = false;
	obs_enum_outputs(output_active, &live);
	return live;
}

static void tell_source(obs_source_t *source, int delay_ms, bool apply, bool jump, int state, double offset_ms,
			bool reference)
{
	calldata_t cd = {0};
	calldata_set_int(&cd, "delay_ms", delay_ms);
	calldata_set_bool(&cd, "apply", apply);
	calldata_set_bool(&cd, "jump", jump);
	calldata_set_int(&cd, "state", state);
	calldata_set_float(&cd, "offset_ms", offset_ms);
	calldata_set_bool(&cd, "reference", reference);
	proc_handler_call(obs_source_get_proc_handler(source), "set_sync", &cd);
	calldata_free(&cd);
}

/* SyncStatusChanged (I3), to obs-websocket and CTD Relay */
static void announce(const char *group, const char *source, enum sync_state state, enum sync_state previous,
		     double offset_ms, double delay_ms, bool pending, int pending_ms)
{
	obs_data_t *data = obs_data_create();
	obs_data_set_string(data, "group", group);
	obs_data_set_string(data, "sourceName", source);
	obs_data_set_string(data, "state", sync_state_name(state));
	obs_data_set_string(data, "previous", sync_state_name(previous));
	obs_data_set_bool(data, "lost", sync_state_lost(state));
	obs_data_set_double(data, "offsetMs", round(offset_ms * 10) / 10);
	obs_data_set_int(data, "delayMs", (long long)lround(delay_ms));
	if (pending)
		obs_data_set_int(data, "pendingDelayMs", pending_ms); /* absent while nothing waits */
	ws_vendor_emit("SyncStatusChanged", data);
	ms_post_event("obs.sync.status", data);
	obs_data_release(data);
	blog(sync_state_lost(state) ? LOG_WARNING : LOG_INFO,
	     "[CTD] live-source: sync group \"%s\": %s is %s (offset %.0f ms, delay %.0f ms%s)", group, source,
	     sync_state_name(state), offset_ms, delay_ms, pending ? ", a new delay waits for Sync all" : "");
}

/* the local time of day, ns since midnight (fixed latency mode, the real-time line) */
static int64_t time_of_day_ns(void)
{
	struct timespec ts;
	timespec_get(&ts, TIME_UTC);
	struct tm local;
#ifdef _WIN32
	localtime_s(&local, &ts.tv_sec);
#else
	localtime_r(&ts.tv_sec, &local);
#endif
	return ((int64_t)local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec) * 1000000000ll + ts.tv_nsec;
}

/* call with the mutex held */
static struct running_group *find_group(const char *name, bool create)
{
	for (int i = 0; i < manager.group_count; i++)
		if (strcmp(manager.groups[i].name, name) == 0)
			return &manager.groups[i];
	if (!create || manager.group_count >= MAX_GROUPS)
		return NULL;
	struct running_group *r = &manager.groups[manager.group_count++];
	memset(r, 0, sizeof(*r));
	snprintf(r->name, sizeof(r->name), "%s", name);
	sync_group_init(&r->g);
	apply_settings(r);
	return r;
}

/* the Relay feed a CTD source plays, from the last feed timing read (NULL when unknown) */
static const struct relay_feed_timing *relay_feed_of(const struct ctd_sync_info *info, uint64_t now)
{
	if (manager.timing_status != MS_TIMING_OK || now - manager.timing_at_ns > TIMING_STALE_NS)
		return NULL;
	if (*info->relay_feed)
		return strcmp(info->relay_profile, manager.timing_profile) == 0
			       ? relay_timing_find(&manager.timing, info->relay_feed)
			       : NULL;
	return relay_timing_find_for_path(&manager.timing, info->path);
}

/* A local member that (re)appears holds whatever its filter or sync offset carries already (moved from another group,
 * OBS restarted): that counts as applied, so nothing is re-applied, and while live a new delay shows "N → M". */
static void seed_local_hold(struct local_member *l, int64_t base_ns)
{
	obs_source_t *source = obs_get_source_by_uuid(l->uuid);
	if (!source)
		return;
	long long held = -1;
	obs_source_t *filter = obs_source_get_filter_by_name(source, SYNC_FILTER_NAME);
	if (filter) {
		obs_data_t *settings = obs_source_get_settings(filter);
		held = obs_data_get_int(settings, "delay_ms");
		obs_data_release(settings);
		obs_source_release(filter);
	} else if (obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO) {
		held = (obs_source_get_sync_offset(source) - base_ns) / 1000000;
	}
	obs_source_release(source);
	if (held >= 0) {
		l->hold.applied_once = true;
		l->hold.applied_ms = (int)held;
	}
}

/* call with the mutex held: the settings' local members of group r into its running list */
static void sync_locals(struct running_group *r, obs_data_t *locals)
{
	for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
		r->locals[i].seen = false;
	for (obs_data_item_t *item = locals ? obs_data_first(locals) : NULL; item; obs_data_item_next(&item)) {
		const char *uuid = obs_data_item_get_name(item);
		obs_data_t *entry = obs_data_item_get_obj(item);
		if (!entry || strlen(uuid) >= sizeof(r->locals[0].uuid)) {
			obs_data_release(entry);
			continue;
		}
		int slot = -1;
		for (int i = 0; i < SYNC_MAX_MEMBERS && slot < 0; i++)
			if (r->locals[i].used && strcmp(r->locals[i].uuid, uuid) == 0)
				slot = i;
		for (int i = 0; i < SYNC_MAX_MEMBERS && slot < 0; i++) {
			if (!r->locals[i].used) {
				slot = i;
				memset(&r->locals[i], 0, sizeof(r->locals[i]));
				r->locals[i].used = true;
				snprintf(r->locals[i].uuid, sizeof(r->locals[i].uuid), "%s", uuid);
				seed_local_hold(&r->locals[i], obs_data_get_int(entry, "baseOffsetNs"));
			}
		}
		if (slot >= 0) {
			struct local_member *l = &r->locals[slot];
			l->seen = true;
			l->nudge_ms = sync_clamp_nudge((int)obs_data_get_int(entry, "nudgeMs"));
			l->base_offset_ns = obs_data_get_int(entry, "baseOffsetNs");
			snprintf(l->name, sizeof(l->name), "%s", obs_data_get_string(entry, "name"));
		}
		obs_data_release(entry);
	}
	for (int i = 0; i < SYNC_MAX_MEMBERS; i++)
		if (r->locals[i].used && !r->locals[i].seen)
			memset(&r->locals[i], 0, sizeof(r->locals[i])); /* removed through the API, already put back */
}

static void tick(void)
{
	DARRAY(struct gathered) all;
	da_init(all);
	obs_enum_sources(gather, &all);
	const uint64_t now = os_gettime_ns();
	const int64_t tod = time_of_day_ns();
	const bool live = obs_is_live();

	/* CTD Relay feed timing: copied only when a new read came in */
	{
		static struct relay_timing fresh;
		enum ms_timing_status status;
		char profile[64];
		const uint64_t seq = ms_feed_timing(&fresh, &status, profile, sizeof(profile));
		if (seq != manager.timing_seq) {
			manager.timing_seq = seq;
			manager.timing_at_ns = now;
			manager.timing = fresh;
			manager.timing_status = status;
			snprintf(manager.timing_profile, sizeof(manager.timing_profile), "%s", profile);
		}
	}

	/* what to tell each source, worked out under the lock and sent after it */
	struct order {
		obs_source_t *source;
		int delay_ms;
		bool apply, jump;
		int state;
		double offset_ms;
		bool reference;
	};
	DARRAY(struct order) orders;
	da_init(orders);
	struct event {
		char group[64];
		char source[256];
		enum sync_state state, previous;
		double offset_ms, delay_ms;
		bool pending;
		int pending_ms;
	};
	DARRAY(struct event) events;
	da_init(events);

	bool relay_member = false;

	pthread_mutex_lock(&manager.mutex);
	manager.live = live;
	bool seen[MAX_GROUPS][SYNC_MAX_MEMBERS] = {{false}};
	static struct sync_input inputs[MAX_GROUPS][SYNC_MAX_MEMBERS];
	memset(inputs, 0, sizeof(inputs));
	obs_source_t *sources[MAX_GROUPS][SYNC_MAX_MEMBERS] = {{NULL}};
	struct ctd_sync_info *infos[MAX_GROUPS][SYNC_MAX_MEMBERS] = {{NULL}};
	for (size_t i = 0; i < all.num; i++) {
		struct gathered *s = &all.array[i];
		if (!*s->info.group) {
			/* in no group: drop a group delay it still holds (it left: the producer's doing, at once) */
			if (s->info.delay_ms)
				da_push_back(orders, (&(struct order){s->source, 0, true, false, -1, 0, false}));
			continue;
		}
		struct running_group *r = find_group(s->info.group, true);
		if (!r)
			continue;
		const int gi = (int)(r - manager.groups);
		int slot = -1;
		for (int m = 0; m < SYNC_MAX_MEMBERS && slot < 0; m++)
			if (r->g.members[m].used && strcmp(r->members[m], s->name) == 0)
				slot = m;
		for (int m = 0; m < SYNC_MAX_MEMBERS && slot < 0; m++) {
			if (!r->g.members[m].used) {
				slot = m;
				/* S13: a member that comes back keeps its delay as the starting guess */
				sync_member_join(&r->g, m, s->info.delay_ms);
				snprintf(r->members[m], sizeof(r->members[m]), "%s", s->name);
				r->announced[m] = false;
				memset(&r->hold[m], 0, sizeof(r->hold[m]));
				/* what it holds already counts as applied (it keeps it while live) */
				r->hold[m].applied_once = true;
				r->hold[m].applied_ms = s->info.delay_ms;
				blog(LOG_INFO, "[CTD] live-source: sync group \"%s\": %s joined", r->name, s->name);
			}
		}
		if (slot < 0)
			continue; /* a full group */
		seen[gi][slot] = true;
		sources[gi][slot] = s->source;
		infos[gi][slot] = &s->info;
		snprintf(r->timecode[slot], sizeof(r->timecode[slot]), "%s", s->info.timecode_text);
		struct sync_input *in = &inputs[gi][slot];
		in->timecode = s->info.engine && s->info.timecode;
		in->pinned = s->info.pinned;
		in->tc_seconds = s->info.tc_seconds;
		in->pin_ns = s->info.pin_ns;
		in->fps = s->info.fps;
		in->settled = s->info.settled;
	}

	/* groups that exist only for their local members */
	obs_data_t *groups_settings = obs_data_get_obj(manager.settings, "groups");
	for (obs_data_item_t *item = groups_settings ? obs_data_first(groups_settings) : NULL; item;
	     obs_data_item_next(&item)) {
		obs_data_t *group = obs_data_item_get_obj(item);
		obs_data_t *locals = group ? obs_data_get_obj(group, "local") : NULL;
		obs_data_item_t *first = locals ? obs_data_first(locals) : NULL;
		if (first) {
			obs_data_item_release(&first);
			find_group(obs_data_item_get_name(item), true);
		}
		obs_data_release(locals);
		obs_data_release(group);
	}

	for (int gi = 0; gi < manager.group_count; gi++) {
		struct running_group *r = &manager.groups[gi];
		/* members that left (renamed, removed, or moved to another group) */
		for (int m = 0; m < SYNC_MAX_MEMBERS; m++) {
			if (r->g.members[m].used && !seen[gi][m]) {
				blog(LOG_INFO, "[CTD] live-source: sync group \"%s\": %s left", r->name, r->members[m]);
				r->g.members[m].used = false;
			}
		}
		const bool sync_now = r->sync_now;
		r->sync_now = false;
		struct sync_output out[SYNC_MAX_MEMBERS];
		sync_group_update(&r->g, inputs[gi], now, tod, out);

		/* the real-time line for local members: how far the reference is behind the clock, when its timecode
		 * is time of day */
		struct obs_video_info ovi;
		const double fps = obs_get_video_info(&ovi) && ovi.fps_den ? (double)ovi.fps_num / ovi.fps_den : 30.0;
		bool reference_known = false;
		double reference_behind_ms = 0;
		for (int m = 0; m < SYNC_MAX_MEMBERS; m++) {
			const struct sync_member *member = &r->g.members[m];
			if (member->used && member->reference && member->locked && inputs[gi][m].timecode)
				reference_known = sync_is_time_of_day(sync_input_now(&inputs[gi][m], now),
								      (double)tod / 1e9, &reference_behind_ms);
		}
		/* steadied: a median, and half a frame off for 2 s before it moves (a delay filter restarts on change) */
		if (reference_known && r->g.mode == SYNC_ALIGN_TO_SLOWEST)
			reference_behind_ms = sync_line_steady(&r->line, reference_behind_ms, 500.0 / fps, now);
		else
			sync_line_reset(&r->line);

		for (int m = 0; m < SYNC_MAX_MEMBERS; m++) {
			const struct sync_member *member = &r->g.members[m];
			if (!member->used)
				continue;
			/* F6: hold while live */
			const int wanted = (int)lround(out[m].delay_ms);
			const struct sync_hold_step step =
				sync_hold_update(&r->hold[m], wanted, out[m].jump, live, r->auto_sync, sync_now, false);
			da_push_back(orders,
				     (&(struct order){sources[gi][m], step.delay_ms, step.apply, step.jump,
						      (int)member->state, member->offset_ms, member->reference}));
			const struct ctd_sync_info *info = infos[gi][m];
			const struct relay_feed_timing *relay = info ? relay_feed_of(info, now) : NULL;
			/* feed timing is wanted for a Relay Feed member of the profile it is read for, and for a CTD Live
			 * member whose path looks like a Relay feed (no earlier read needed) */
			if (info && *info->relay_feed &&
			    (!manager.timing_profile[0] || strcmp(info->relay_profile, manager.timing_profile) == 0))
				relay_member = true;
			if (info && !*info->relay_feed && relay_path_looks_like_feed(info->path))
				relay_member = true;
			/* a reason only while there is no timecode coming in */
			r->reason[m] = sync_member_reason(SYNC_KIND_TIMECODE, info && info->timecode_input != 0,
							  info && info->timecode_input == 9 /* CTD_TIMECODE_SEI */,
							  inputs[gi][m].timecode, relay, SYNC_LINE_BY_HAND);
			const bool pending_changed =
				r->hold[m].pending != r->last_pending[m] ||
				(r->hold[m].pending && r->hold[m].pending_ms != r->last_pending_ms[m]);
			r->last_pending[m] = r->hold[m].pending;
			r->last_pending_ms[m] = r->hold[m].pending_ms;
			if (!r->announced[m] || member->state != r->last_state[m] || pending_changed) {
				struct event ev = {0};
				snprintf(ev.group, sizeof(ev.group), "%s", r->name);
				snprintf(ev.source, sizeof(ev.source), "%s", r->members[m]);
				ev.state = member->state;
				ev.previous = r->announced[m] ? r->last_state[m] : SYNC_NO_TIMECODE;
				ev.offset_ms = member->offset_ms;
				ev.delay_ms = r->hold[m].applied_ms;
				ev.pending = r->hold[m].pending;
				ev.pending_ms = r->hold[m].pending_ms;
				da_push_back(events, &ev);
				r->last_state[m] = member->state;
				r->announced[m] = true;
			}
		}

		/* F6: local members */
		obs_data_t *mine = group_settings(r->name, false);
		obs_data_t *locals = mine ? obs_data_get_obj(mine, "local") : NULL;
		sync_locals(r, locals);
		obs_data_release(locals);
		obs_data_release(mine);
		for (int i = 0; i < SYNC_MAX_MEMBERS; i++) {
			struct local_member *l = &r->locals[i];
			if (!l->used)
				continue;
			obs_source_t *source = obs_get_source_by_uuid(l->uuid);
			if (!source)
				continue; /* not in this scene collection: kept in the settings for when it comes back */
			const uint32_t flags = obs_source_get_output_flags(source);
			const bool video = (flags & OBS_SOURCE_VIDEO) != 0;
			snprintf(l->name, sizeof(l->name), "%s", obs_source_get_name(source));
			obs_source_release(source);
			l->filter = sync_filter_for(video, (flags & OBS_SOURCE_ASYNC) != 0);
			l->nudge_step = sync_nudge_step(video, fps);
			const int line_ms = sync_local_delay(r->g.mode, r->g.fixed_latency_ms, reference_known,
							     reference_behind_ms, l->nudge_ms, r->g.max_delay_ms,
							     &l->line);
			const int wanted = sync_filter_clamp(l->filter, line_ms, &l->at_limit);
			const bool asked = l->asked;
			l->asked = false;
			const struct sync_hold_step step =
				sync_hold_update(&l->hold, wanted, false, live, r->auto_sync, sync_now, asked);
			/* queued under the lock: a removal queued after this round can't be overtaken by it */
			if (step.apply)
				queue_local_apply(l->uuid, false, step.delay_ms, l->base_offset_ns, l->filter);
		}
	}
	obs_data_release(groups_settings);

	/* groups with nobody left */
	for (int gi = manager.group_count - 1; gi >= 0; gi--) {
		bool any = false;
		for (int m = 0; m < SYNC_MAX_MEMBERS; m++)
			any |= manager.groups[gi].g.members[m].used || manager.groups[gi].locals[m].used;
		if (!any) {
			memmove(&manager.groups[gi], &manager.groups[gi + 1],
				sizeof(manager.groups[0]) * (size_t)(manager.group_count - gi - 1));
			manager.group_count--;
		}
	}
	manager.relay_member_seen = relay_member;
	pthread_mutex_unlock(&manager.mutex);

	/* CTD Relay feed timing is asked for only while a member plays a Relay feed (or the dock shows the panel) */
	ms_set_timing_interest(MS_TIMING_WANT_SYNC, relay_member);

	for (size_t i = 0; i < orders.num; i++) {
		const struct order *o = &orders.array[i];
		tell_source(o->source, o->delay_ms, o->apply, o->jump, o->state, o->offset_ms, o->reference);
	}

	for (size_t i = 0; i < events.num; i++) {
		const struct event *ev = &events.array[i];
		announce(ev->group, ev->source, ev->state, ev->previous, ev->offset_ms, ev->delay_ms, ev->pending,
			 ev->pending_ms);
	}
	da_free(orders);
	da_free(events);

	for (size_t i = 0; i < all.num; i++)
		obs_source_release(all.array[i].source);
	da_free(all);
}

static void *sync_thread(void *unused)
{
	UNUSED_PARAMETER(unused);
	os_set_thread_name("ctd-sync");
	while (os_event_timedwait(manager.stop, TICK_MS) == ETIMEDOUT)
		tick();
	return NULL;
}

/* ------------------------------------------------------------------ API -- */

void sync_groups_start(void)
{
	if (manager.running)
		return;
	if (!manager.mutex_ready) {
		/* never destroyed: an obs-websocket request racing the shutdown must not find it gone */
		pthread_mutex_init(&manager.mutex, NULL);
		manager.mutex_ready = true;
	}
	char *file = config_file();
	manager.settings = file ? obs_data_create_from_json_file_safe(file, "bak") : NULL;
	bfree(file);
	if (!manager.settings)
		manager.settings = obs_data_create();
	if (os_event_init(&manager.stop, OS_EVENT_TYPE_MANUAL) != 0)
		return;
	manager.running = pthread_create(&manager.thread, NULL, sync_thread, NULL) == 0;
}

void sync_groups_stop(void)
{
	if (!manager.running)
		return;
	os_event_signal(manager.stop);
	pthread_join(manager.thread, NULL);
	os_event_destroy(manager.stop);
	manager.running = false;
	/* Local members keep their sync offset and filter: they are saved with the scene collection, and their base
	 * offset is in sync-groups.json, so the next start carries on (taking them off here would race the save). */
	pthread_mutex_lock(&manager.mutex);
	obs_data_release(manager.settings);
	manager.settings = NULL;
	manager.group_count = 0;
	pthread_mutex_unlock(&manager.mutex);
}

size_t sync_groups_snapshot(struct ctd_sync_group_view *out, size_t max)
{
	if (!manager.running)
		return 0;
	size_t n = 0;
	pthread_mutex_lock(&manager.mutex);
	for (int gi = 0; gi < manager.group_count && n < max; gi++) {
		const struct running_group *r = &manager.groups[gi];
		struct ctd_sync_group_view *v = &out[n++];
		memset(v, 0, sizeof(*v));
		snprintf(v->name, sizeof(v->name), "%s", r->name);
		v->mode = r->g.mode;
		v->max_delay_ms = r->g.max_delay_ms;
		v->fixed_latency_ms = r->g.fixed_latency_ms;
		v->auto_sync = r->auto_sync;
		v->live = manager.live;
		for (int m = 0; m < SYNC_MAX_MEMBERS && v->count < CTD_SYNC_VIEW_MEMBERS; m++) {
			const struct sync_member *member = &r->g.members[m];
			if (!member->used)
				continue;
			struct ctd_sync_member_view *mv = &v->members[v->count++];
			snprintf(mv->source, sizeof(mv->source), "%s", r->members[m]);
			mv->kind = SYNC_KIND_TIMECODE;
			mv->state = member->state;
			snprintf(mv->timecode, sizeof(mv->timecode), "%s", r->timecode[m]);
			mv->offset_ms = member->offset_ms;
			mv->delay_ms = r->hold[m].applied_ms;
			mv->reference = member->reference;
			mv->pending = r->hold[m].pending;
			mv->pending_ms = r->hold[m].pending_ms;
			mv->reason = r->reason[m];
			v->pending += mv->pending;
		}
		for (int i = 0; i < SYNC_MAX_MEMBERS && v->count < CTD_SYNC_VIEW_MEMBERS; i++) {
			const struct local_member *l = &r->locals[i];
			if (!l->used || !l->name[0])
				continue;
			struct ctd_sync_member_view *mv = &v->members[v->count++];
			snprintf(mv->source, sizeof(mv->source), "%s", l->name);
			snprintf(mv->uuid, sizeof(mv->uuid), "%s", l->uuid);
			mv->kind = SYNC_KIND_LOCAL;
			mv->state = l->at_limit ? SYNC_AT_MAX : l->hold.applied_once ? SYNC_LOCKED : SYNC_MEASURING;
			mv->delay_ms = l->hold.applied_ms;
			mv->pending = l->hold.pending;
			mv->pending_ms = l->hold.pending_ms;
			mv->nudge_ms = l->nudge_ms;
			mv->nudge_step = l->nudge_step;
			mv->at_limit = l->at_limit;
			mv->reason = sync_member_reason(SYNC_KIND_LOCAL, false, false, false, NULL, l->line);
			v->pending += mv->pending;
		}
	}
	pthread_mutex_unlock(&manager.mutex);
	return n;
}
