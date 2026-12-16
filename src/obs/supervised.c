/*
 * CTD OBS supervised mode, the OBS side. See supervised.h and docs/supervised.md.
 */

#include "supervised.h"
#include "ctd-settings.h"
#include "../http-client.h"
#include "../multistream.h"
#include "../relay-encoder.h"
#include "../supervised-core.h"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <string.h>

#define NS_PER_S 1000000000ull
#define FEEDS_WAIT_NS (20 * NS_PER_S) /* how long the first run waits for the profile's extra feeds */
#define SEND_RETRY_FIRST_S 30
#define SEND_RETRY_MAX_S 300
#define SEND_MAX_TRIES 10 /* then it waits for a person (the dock, SendStreamToRelay) or the next start */
#define UI_TIMEOUT_MS 15000
#define RELAY_FEED_ID "ctd_relay_feed_source"
#define MARKER_FILE "supervised.json"

static struct {
	bool active; /* supervised (ms_managed) */
	pthread_t thread;
	bool thread_running;
	os_event_t *wake; /* auto-reset */
	volatile bool stopping;
	volatile bool loaded;       /* OBS_FRONTEND_EVENT_FINISHED_LOADING has come */
	pthread_mutex_t send_mutex; /* one Send stream at a time */

	pthread_mutex_t mutex; /* guards everything below */
	char *collection;      /* "built", "skipped: …" or NULL (pending) */
	bool send_done;
	char *send_result; /* the last Send stream's outcome, for GetSupervisedState */
	/* each output as the last Send stream left it (0 landscape, 1 vertical), for GetSupervisedState and the dock */
	struct {
		bool known; /* a Send stream has decided about it */
		bool set;
		char reason[192]; /* !set: why */
	} out[2];
	char *placeholder_uuid; /* the "Camera 1" Relay Feed source still waiting for an extra feed */
	char *waiting_uuid;     /* its "Waiting for a camera" text */
} sv;

/* ------------------------------------------------------------ markers --- */

static void set_str(char **field, const char *value)
{
	bfree(*field);
	*field = value && *value ? bstrdup(value) : NULL;
}

static const char *const output_names[2] = {"landscape", "vertical"};

static void load_markers(void)
{
	char *file = ctd_settings_path(MARKER_FILE);
	obs_data_t *data = file ? obs_data_create_from_json_file_safe(file, "bak") : NULL;
	bfree(file);
	if (!data)
		return;
	set_str(&sv.collection, obs_data_get_string(data, "collection"));
	sv.send_done = obs_data_get_bool(data, "sendStreamDone");
	set_str(&sv.placeholder_uuid, obs_data_get_string(data, "placeholderSource"));
	set_str(&sv.waiting_uuid, obs_data_get_string(data, "waitingSource"));
	obs_data_t *outputs = obs_data_get_obj(data, "outputs");
	for (int i = 0; outputs && i < 2; i++) {
		obs_data_t *o = obs_data_get_obj(outputs, output_names[i]);
		if (o) {
			sv.out[i].known = true;
			sv.out[i].set = obs_data_get_bool(o, "set");
			snprintf(sv.out[i].reason, sizeof(sv.out[i].reason), "%s", obs_data_get_string(o, "reason"));
		}
		obs_data_release(o);
	}
	obs_data_release(outputs);
	obs_data_release(data);
}

/* call with the mutex held */
static void save_markers(void)
{
	obs_data_t *data = obs_data_create();
	if (sv.collection)
		obs_data_set_string(data, "collection", sv.collection);
	obs_data_set_bool(data, "sendStreamDone", sv.send_done);
	if (sv.placeholder_uuid)
		obs_data_set_string(data, "placeholderSource", sv.placeholder_uuid);
	if (sv.waiting_uuid)
		obs_data_set_string(data, "waitingSource", sv.waiting_uuid);
	obs_data_t *outputs = obs_data_create();
	for (int i = 0; i < 2; i++) {
		if (!sv.out[i].known)
			continue;
		obs_data_t *o = obs_data_create();
		obs_data_set_bool(o, "set", sv.out[i].set);
		obs_data_set_string(o, "reason", sv.out[i].reason);
		obs_data_set_obj(outputs, output_names[i], o);
		obs_data_release(o);
	}
	obs_data_set_obj(data, "outputs", outputs);
	obs_data_release(outputs);
	char *file = ctd_settings_path(MARKER_FILE);
	if (file && !obs_data_save_json_safe(data, file, "tmp", "bak"))
		blog(LOG_WARNING, "[CTD] supervised: couldn't save %s", MARKER_FILE);
	bfree(file);
	obs_data_release(data);
}

/* ------------------------------------------------- work on the UI thread --- */

/* A job for OBS's UI thread that a worker waits for, with a timeout and shutdown in mind: whoever finishes last (the
 * UI task or the waiter) frees it, so a waiter that gives up never leaves the task pointing at freed memory. */
struct ui_job {
	void (*run)(struct ui_job *job);
	void (*destroy)(struct ui_job *job);
	os_event_t *done;
	volatile long refs;
};

static void ui_job_release(struct ui_job *job)
{
	if (os_atomic_dec_long(&job->refs) == 0) {
		os_event_destroy(job->done);
		job->destroy(job);
	}
}

static void ui_job_task(void *param)
{
	struct ui_job *job = param;
	if (!os_atomic_load_bool(&sv.stopping))
		job->run(job);
	os_event_signal(job->done);
	ui_job_release(job);
}

/* Runs job->run on the UI thread and waits for it. False when it didn't finish (shutdown, or the timeout). The caller
 * drops its reference with ui_job_release either way. Never call it on the UI thread. */
static bool run_on_ui(struct ui_job *job, int timeout_ms)
{
	os_event_init(&job->done, OS_EVENT_TYPE_MANUAL);
	job->refs = 2;
	obs_queue_task(OBS_TASK_UI, ui_job_task, job, false);
	for (int waited = 0;; waited += 100) {
		if (os_event_timedwait(job->done, 100) == 0)
			return true;
		if (os_atomic_load_bool(&sv.stopping) || waited >= timeout_ms)
			return false;
	}
}

/* --------------------------------------------------------- OBS helpers --- */

struct find_canvas {
	obs_canvas_t *main;
	obs_canvas_t *found;
};

static bool find_vertical(void *param, obs_canvas_t *canvas)
{
	struct find_canvas *f = param;
	struct obs_video_info ovi = {0};
	if (canvas != f->main && obs_canvas_get_video_info(canvas, &ovi) && ovi.base_height > ovi.base_width) {
		f->found = obs_canvas_get_ref(canvas);
		return false;
	}
	return true;
}

/* the canvas taller than wide that isn't OBS's main one (the vertical canvas built into CTD OBS), or NULL */
static obs_canvas_t *vertical_canvas(void)
{
	struct find_canvas f = {obs_get_main_canvas(), NULL};
	obs_enum_canvases(find_vertical, &f);
	obs_canvas_release(f.main);
	return f.found;
}

static bool count_item(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	(void)scene;
	(void)item;
	(*(size_t *)param)++;
	return true;
}

static size_t scene_items(obs_source_t *scene_source)
{
	size_t count = 0;
	obs_scene_t *scene = obs_scene_from_source(scene_source);
	if (scene)
		obs_scene_enum_items(scene, count_item, &count);
	return count;
}

struct count_inputs {
	size_t count;
	struct dstr names; /* for the log */
};

static bool count_input(void *param, obs_source_t *source)
{
	struct count_inputs *c = param;
	/* the global audio devices (Desktop Audio, Mic/Aux) sit on output channels: they come with a fresh collection */
	for (uint32_t i = 0; i < MAX_CHANNELS; i++) {
		obs_source_t *channel = obs_get_output_source(i);
		const bool global = channel == source;
		obs_source_release(channel);
		if (global)
			return true;
	}
	c->count++;
	if (c->names.len < 200)
		dstr_catf(&c->names, "%s\"%s\"", c->names.len ? ", " : "", obs_source_get_name(source));
	return true;
}

struct vertical_scenes {
	size_t count;
	obs_source_t *first; /* a reference */
};

static bool collect_vertical(void *param, obs_source_t *source)
{
	struct vertical_scenes *v = param;
	if (!v->count)
		v->first = obs_source_get_ref(source);
	v->count++;
	return true;
}

/* name, or "name 2", "name 3" … when taken (in canvas, or OBS's main namespace when canvas is NULL) */
static void unique_name(obs_canvas_t *canvas, const char *name, char *out, size_t size)
{
	snprintf(out, size, "%s", name);
	for (int i = 2; i < 100; i++) {
		obs_source_t *taken = canvas ? obs_canvas_get_source_by_name(canvas, out) : obs_get_source_by_name(out);
		if (!taken)
			return;
		obs_source_release(taken);
		snprintf(out, size, "%s %d", name, i);
	}
}

/* fitted (letterboxed) in rect, or covering it and cropped to it */
static void place(obs_sceneitem_t *item, const struct sv_rect *rect, bool cover)
{
	if (!item)
		return;
	struct vec2 pos, bounds;
	vec2_set(&pos, (float)rect->x, (float)rect->y);
	vec2_set(&bounds, (float)rect->w, (float)rect->h);
	obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
	obs_sceneitem_set_pos(item, &pos);
	obs_sceneitem_set_bounds_type(item, cover ? OBS_BOUNDS_SCALE_OUTER : OBS_BOUNDS_SCALE_INNER);
	obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
	obs_sceneitem_set_bounds(item, &bounds);
	obs_sceneitem_set_bounds_crop(item, cover);
}

static void place_centre(obs_sceneitem_t *item, int width, int height)
{
	if (!item)
		return;
	struct vec2 pos;
	vec2_set(&pos, (float)width / 2.0f, (float)height / 2.0f);
	obs_sceneitem_set_alignment(item, OBS_ALIGN_CENTER);
	obs_sceneitem_set_pos(item, &pos);
}

static const char *text_source_id(void)
{
	static const char *const ids[] = {"text_ft2_source_v2", "text_gdiplus_v3", "text_gdiplus_v2", "text_gdiplus"};
	for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
		if (obs_source_get_display_name(ids[i]))
			return ids[i];
	return NULL;
}

/* ------------------------------------------------- the default collection --- */

struct collection_job {
	struct ui_job base;
	char profile[65];
	struct sv_plan plan;
	/* out */
	char result[160];
	char placeholder_uuid[64];
	char waiting_uuid[64];
};

static void collection_destroy(struct ui_job *job)
{
	bfree(job);
}

/* the landscape scene follows to this vertical scene (the vertical canvas's own link: the scene's "canvas" setting) */
static void link_vertical(obs_source_t *landscape, int width, int height, const char *vertical_scene)
{
	obs_data_t *settings = obs_source_get_settings(landscape);
	obs_data_array_t *links = obs_data_array_create();
	obs_data_t *link = obs_data_create();
	obs_data_set_int(link, "width", width);
	obs_data_set_int(link, "height", height);
	obs_data_set_string(link, "scene", vertical_scene);
	obs_data_array_push_back(links, link);
	obs_data_set_array(settings, "canvas", links);
	obs_data_release(link);
	obs_data_array_release(links);
	obs_data_release(settings);
}

/* UI thread: builds the plan into OBS's fresh collection (supervised-core.h sv_plan_collection), or leaves it */
static void collection_run(struct ui_job *base)
{
	struct collection_job *job = (struct collection_job *)base;
	struct obs_frontend_source_list scenes = {0};
	obs_frontend_get_scenes(&scenes);
	struct count_inputs inputs = {0};
	obs_enum_sources(count_input, &inputs);
	const size_t first_items = scenes.sources.num ? scene_items(scenes.sources.array[0]) : 0;
	if (!sv_collection_is_fresh(scenes.sources.num, first_items, inputs.count)) {
		snprintf(job->result, sizeof(job->result), "skipped: the scene collection isn't OBS's fresh one");
		blog(LOG_INFO,
		     "[CTD] supervised: the scene collection has %zu scene(s), %zu item(s) in the first, other sources: %s; "
		     "left as it is",
		     scenes.sources.num, first_items, inputs.names.len ? inputs.names.array : "none");
		dstr_free(&inputs.names);
		obs_frontend_source_list_free(&scenes);
		return;
	}
	dstr_free(&inputs.names);

	struct obs_video_info ovi = {0};
	obs_get_video_info(&ovi);
	const int land_w = (int)ovi.base_width, land_h = (int)ovi.base_height;
	const struct sv_rect land_full = {0, 0, land_w, land_h};

	/* the vertical canvas, when it is untouched too */
	obs_canvas_t *canvas = vertical_canvas();
	struct vertical_scenes vscenes = {0};
	struct obs_video_info vovi = {0};
	bool vertical = false;
	if (canvas && obs_canvas_get_video_info(canvas, &vovi)) {
		obs_canvas_enum_scenes(canvas, collect_vertical, &vscenes);
		vertical = sv_vertical_is_fresh(vscenes.count, vscenes.first ? scene_items(vscenes.first) : 0);
		if (!vertical)
			blog(LOG_INFO, "[CTD] supervised: the vertical canvas has scenes of its own: left as it is");
	} else {
		blog(LOG_INFO, "[CTD] supervised: no vertical canvas: landscape scenes only");
	}
	const int vert_w = (int)vovi.base_width, vert_h = (int)vovi.base_height;
	const struct sv_rect vert_full = {0, 0, vert_w, vert_h};

	const char *text_id = text_source_id();
	obs_source_t *sources[SV_MAX_CAMERAS] = {0};
	obs_scene_t *land_scenes[SV_MAX_CAMERAS] = {0};
	obs_scene_t *vert_scenes[SV_MAX_CAMERAS] = {0};
	char name[128];

	for (size_t i = 0; i < job->plan.count; i++) {
		const struct sv_camera *cam = &job->plan.cameras[i];
		/* landscape: OBS's empty "Scene" becomes Camera 1 (it is on program already) */
		if (i == 0) {
			obs_source_set_name(scenes.sources.array[0], cam->scene);
			land_scenes[i] = obs_scene_get_ref(obs_scene_from_source(scenes.sources.array[0]));
		} else {
			unique_name(NULL, cam->scene, name, sizeof(name));
			land_scenes[i] = obs_scene_create(name);
		}
		/* one CTD Relay Feed source per feed, in both canvases: every source is a player on Relay */
		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "profile", job->profile);
		obs_data_set_string(settings, "feed", cam->feed);
		obs_data_set_string(settings, "feed_label", cam->label);
		unique_name(NULL, cam->source, name, sizeof(name));
		sources[i] = obs_source_create(RELAY_FEED_ID, name, settings, NULL);
		obs_data_release(settings);
		if (!sources[i] || !land_scenes[i])
			continue;
		place(obs_scene_add(land_scenes[i], sources[i]), &land_full, false);

		if (vertical) {
			if (i == 0 && vscenes.first) {
				/* the canvas's own empty scene becomes Camera 1 */
				obs_source_set_name(vscenes.first, cam->scene);
				vert_scenes[i] = obs_scene_get_ref(obs_scene_from_source(vscenes.first));
			} else {
				unique_name(canvas, cam->scene, name, sizeof(name));
				vert_scenes[i] = obs_canvas_scene_create(canvas, name);
			}
			if (vert_scenes[i]) {
				/* a 16:9 camera fills the 9:16 frame, cropped at the sides */
				place(obs_scene_add(vert_scenes[i], sources[i]), &vert_full, true);
				link_vertical(obs_scene_get_source(land_scenes[i]), vert_w, vert_h,
					      obs_source_get_name(obs_scene_get_source(vert_scenes[i])));
			}
		}

		if (cam->waiting_text) {
			snprintf(job->placeholder_uuid, sizeof(job->placeholder_uuid), "%s",
				 obs_source_get_uuid(sources[i]));
			obs_source_t *text = NULL;
			if (text_id) {
				obs_data_t *ts = obs_data_create();
				obs_data_set_string(ts, "text", obs_module_text("Supervised.WaitingForCamera"));
				obs_data_t *font = obs_data_create();
				obs_data_set_string(font, "face", "Sans Serif");
				obs_data_set_int(font, "size", 72);
				obs_data_set_obj(ts, "font", font);
				obs_data_release(font);
				unique_name(NULL, obs_module_text("Supervised.WaitingForCamera"), name, sizeof(name));
				text = obs_source_create(text_id, name, ts, NULL);
				obs_data_release(ts);
			}
			if (text) {
				snprintf(job->waiting_uuid, sizeof(job->waiting_uuid), "%s", obs_source_get_uuid(text));
				place_centre(obs_scene_add(land_scenes[i], text), land_w, land_h);
				if (vert_scenes[i])
					place_centre(obs_scene_add(vert_scenes[i], text), vert_w, vert_h);
				obs_source_release(text);
			}
		}
	}

	if (job->plan.wide) {
		unique_name(NULL, "Wide", name, sizeof(name));
		obs_scene_t *wide = obs_scene_create(name);
		obs_scene_t *vwide = NULL;
		if (vertical) {
			unique_name(canvas, "Wide", name, sizeof(name));
			vwide = obs_canvas_scene_create(canvas, name);
		}
		for (size_t i = 0; i < job->plan.count; i++) {
			if (!sources[i])
				continue;
			struct sv_rect cell;
			sv_grid_cell(land_w, land_h, i, job->plan.count, &cell);
			if (wide)
				place(obs_scene_add(wide, sources[i]), &cell, false);
			if (vwide) {
				sv_grid_cell(vert_w, vert_h, i, job->plan.count, &cell);
				place(obs_scene_add(vwide, sources[i]), &cell, false);
			}
		}
		if (wide && vwide)
			link_vertical(obs_scene_get_source(wide), vert_w, vert_h,
				      obs_source_get_name(obs_scene_get_source(vwide)));
		obs_scene_release(vwide);
		obs_scene_release(wide);
	}

	/* the vertical canvas shows Camera 1 now (from here on it follows the landscape scene through the link) */
	if (vertical && vert_scenes[0]) {
		calldata_t cd = {0};
		calldata_set_int(&cd, "width", vert_w);
		calldata_set_int(&cd, "height", vert_h);
		calldata_set_string(&cd, "scene", obs_source_get_name(obs_scene_get_source(vert_scenes[0])));
		proc_handler_call(obs_get_proc_handler(), "aitum_vertical_switch_scene", &cd);
		calldata_free(&cd);
		/* The canvas's program and stream use the new scenes at once (it finds scenes by name in the canvas, and
		 * the landscape link above switches it). Its own Scenes list, its "get_scenes" vendor request and its
		 * per-scene hotkeys are filled when it loads a collection; OBS won't reload the active collection
		 * (selecting it again does nothing), so a canvas that offers a reload proc is asked to list them now. */
		calldata_t reload = {0};
		const bool listed = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_reload_scenes", &reload);
		calldata_free(&reload);
		if (!listed)
			blog(LOG_INFO,
			     "[CTD] supervised: the vertical canvas plays the new scenes now; its own Scenes list "
			     "shows them from the next start (it has no ctd_vertical_reload_scenes)");
	}

	for (size_t i = 0; i < SV_MAX_CAMERAS; i++) {
		obs_source_release(sources[i]);
		obs_scene_release(land_scenes[i]);
		obs_scene_release(vert_scenes[i]);
	}
	obs_source_release(vscenes.first);
	obs_canvas_release(canvas);
	obs_frontend_source_list_free(&scenes);
	obs_frontend_save();
	snprintf(job->result, sizeof(job->result), "built: %zu camera scene(s)%s%s", job->plan.count,
		 job->plan.wide ? " and Wide" : "", vertical ? ", landscape and vertical" : ", landscape only");
	blog(LOG_INFO, "[CTD] supervised: default scene collection %s", job->result);
}

/* worker: the profile's extra feeds from the snapshot, planned */
static void plan_from_snapshot(const struct ms_snapshot *s, struct sv_plan *plan)
{
	obs_data_t *list = s->guest_feeds ? obs_data_get_obj(s->guest_feeds, s->profile_id) : NULL;
	obs_data_array_t *items = list ? obs_data_get_array(list, "guestFeeds") : NULL;
	const size_t count = items ? obs_data_array_count(items) : 0;
	struct sv_feed_in feeds[32];
	obs_data_t *held[32];
	size_t n = 0;
	for (size_t i = 0; i < count && n < 32; i++) {
		held[n] = obs_data_array_item(items, i);
		feeds[n].slot = obs_data_get_string(held[n], "slot");
		feeds[n].name = obs_data_get_string(held[n], "name");
		n++;
	}
	sv_plan_collection(feeds, n, plan);
	for (size_t i = 0; i < n; i++)
		obs_data_release(held[i]);
	obs_data_array_release(items);
	obs_data_release(list);
}

static bool feeds_known(const struct ms_snapshot *s)
{
	return s->guest_feeds && *s->profile_id && obs_data_has_user_value(s->guest_feeds, s->profile_id);
}

static void build_collection(const struct ms_snapshot *s)
{
	struct collection_job *job = bzalloc(sizeof(*job));
	job->base.run = collection_run;
	job->base.destroy = collection_destroy;
	snprintf(job->profile, sizeof(job->profile), "%s", s->profile_id);
	plan_from_snapshot(s, &job->plan);
	if (run_on_ui(&job->base, UI_TIMEOUT_MS) && *job->result) {
		pthread_mutex_lock(&sv.mutex);
		set_str(&sv.collection, job->result);
		set_str(&sv.placeholder_uuid, job->placeholder_uuid);
		set_str(&sv.waiting_uuid, job->waiting_uuid);
		save_markers(); /* once: never again, whatever happens to the collection later */
		pthread_mutex_unlock(&sv.mutex);
	}
	ui_job_release(&job->base);
}

/* ------------------------------------------- the placeholder's first feed --- */

struct bind_job {
	struct ui_job base;
	char placeholder[64];
	char waiting[64];
	char feed[32];
	char label[64];
	bool done; /* out: bound, or nothing left to bind */
};

static void bind_destroy(struct ui_job *job)
{
	bfree(job);
}

/* UI thread: the "Camera 1" source the first run made, still without a feed, gets the profile's first extra feed */
static void bind_run(struct ui_job *base)
{
	struct bind_job *job = (struct bind_job *)base;
	job->done = true;
	obs_source_t *source = obs_get_source_by_uuid(job->placeholder);
	if (!source)
		return; /* removed by someone: nothing to do */
	obs_data_t *settings = obs_source_get_settings(source);
	if (strcmp(obs_source_get_id(source), RELAY_FEED_ID) == 0 && !*obs_data_get_string(settings, "feed")) {
		obs_data_t *change = obs_data_create();
		obs_data_set_string(change, "feed", job->feed);
		obs_data_set_string(change, "feed_label", job->label);
		obs_source_update(source, change);
		obs_data_release(change);
		obs_source_t *text = *job->waiting ? obs_get_source_by_uuid(job->waiting) : NULL;
		if (text)
			obs_source_remove(text);
		obs_source_release(text);
		blog(LOG_INFO, "[CTD] supervised: the first extra feed went into \"%s\"", obs_source_get_name(source));
		obs_frontend_save();
	}
	obs_data_release(settings);
	obs_source_release(source);
}

static void bind_placeholder(const struct ms_snapshot *s)
{
	struct sv_plan plan;
	plan_from_snapshot(s, &plan);
	if (plan.cameras[0].waiting_text)
		return; /* still no extra feed */
	struct bind_job *job = bzalloc(sizeof(*job));
	job->base.run = bind_run;
	job->base.destroy = bind_destroy;
	pthread_mutex_lock(&sv.mutex);
	snprintf(job->placeholder, sizeof(job->placeholder), "%s", sv.placeholder_uuid ? sv.placeholder_uuid : "");
	snprintf(job->waiting, sizeof(job->waiting), "%s", sv.waiting_uuid ? sv.waiting_uuid : "");
	pthread_mutex_unlock(&sv.mutex);
	snprintf(job->feed, sizeof(job->feed), "%s", plan.cameras[0].feed);
	snprintf(job->label, sizeof(job->label), "%s", plan.cameras[0].label);
	if (run_on_ui(&job->base, UI_TIMEOUT_MS) && job->done) {
		pthread_mutex_lock(&sv.mutex);
		set_str(&sv.placeholder_uuid, NULL);
		set_str(&sv.waiting_uuid, NULL);
		save_markers();
		pthread_mutex_unlock(&sv.mutex);
	}
	ui_job_release(&job->base);
}

/* ---------------------------------------------------------- Send stream --- */

struct stream_job {
	struct ui_job base;
	char *main_server; /* secrets: wiped before freeing; NULL: that output stays unset */
	char *vertical;
	/* out */
	bool ok; /* the job ran (not refused because a stream is running) */
	bool main_set, vertical_set;
	char error[256];
	char vertical_error[192];
	char note[256];
};

static void wipe_free(char *s)
{
	if (s) {
		memset(s, 0, strlen(s));
		bfree(s);
	}
}

static void stream_destroy(struct ui_job *base)
{
	struct stream_job *job = (struct stream_job *)base;
	wipe_free(job->main_server);
	wipe_free(job->vertical);
	bfree(job);
}

static bool vertical_streaming(void)
{
	calldata_t cd = {0};
	const bool active = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_get_output", &cd) &&
			    calldata_bool(&cd, "active");
	calldata_free(&cd);
	return active;
}

/* the stream's codecs as the profile sets them, for a warning (Send stream in the dock switches them; here a person
 * decides) */
static void codec_note(char *out, size_t size)
{
	config_t *profile = obs_frontend_get_profile_config();
	if (!profile)
		return;
	const char *mode = config_get_string(profile, "Output", "Mode");
	const char *video = NULL, *audio = NULL;
	if (mode && strcmp(mode, "Advanced") == 0) {
		const char *encoder = config_get_string(profile, "AdvOut", "Encoder");
		const char *audio_encoder = config_get_string(profile, "AdvOut", "AudioEncoder");
		video = encoder ? obs_get_encoder_codec(encoder) : NULL;
		audio = audio_encoder ? obs_get_encoder_codec(audio_encoder) : NULL;
	} else {
		static const char *const names[] = {"", "h264", "hevc", "av1", "other"};
		const relay_codec_t codec =
			relay_simple_codec(config_get_string(profile, "SimpleOutput", "StreamEncoder"));
		video = names[codec <= RELAY_CODEC_OTHER ? codec : 0];
		const char *a = config_get_string(profile, "SimpleOutput", "StreamAudioEncoder");
		audio = a && strcmp(a, "opus") == 0 ? "opus" : "aac";
	}
	const unsigned issues = relay_stream_issues(video, audio);
	if (issues)
		snprintf(out, size, "the stream encoder isn't %s: CTD Relay passes only H.264 + AAC on",
			 issues == (RELAY_ISSUE_VIDEO | RELAY_ISSUE_AUDIO) ? "H.264 + AAC"
			 : issues & RELAY_ISSUE_VIDEO                      ? "H.264"
									   : "AAC");
}

/* UI thread: OBS's main stream and the vertical canvas's "CTD Relay" output to Relay's loopback SRT addresses; an
 * output without one is left as it is */
static void stream_run(struct ui_job *base)
{
	struct stream_job *job = (struct stream_job *)base;
	if (obs_frontend_streaming_active() || vertical_streaming()) {
		snprintf(job->error, sizeof(job->error), "a stream is running: stop it first");
		return;
	}
	job->ok = true;
	if (job->main_server) {
		obs_data_t *settings = obs_data_create();
		obs_data_set_string(settings, "server", job->main_server);
		obs_data_set_string(settings, "key", ""); /* the srtUrl's streamid carries it */
		obs_data_set_bool(settings, "ctd_relay", true);
		obs_service_t *service = obs_service_create("rtmp_custom", "default_service", settings, NULL);
		obs_data_release(settings);
		if (service) {
			obs_frontend_set_streaming_service(service);
			obs_frontend_save_streaming_service();
			obs_service_release(service);
			job->main_set = true;
			/* remembered in the profile, as the dock's Send stream does, so the pre-flight check knows it */
			config_t *profile = obs_frontend_get_profile_config();
			if (profile) {
				config_set_string(profile, "CTD", "RelayStreamServer", job->main_server);
				config_save_safe(profile, "tmp", NULL);
			}
		} else {
			snprintf(job->error, sizeof(job->error), "couldn't create the stream service");
		}
	}
	if (job->vertical) {
		calldata_t cd = {0};
		calldata_set_string(&cd, "server", job->vertical);
		calldata_set_string(&cd, "key", "");
		if (!proc_handler_call(obs_get_proc_handler(), "ctd_vertical_set_output", &cd)) {
			snprintf(job->vertical_error, sizeof(job->vertical_error),
				 "the vertical canvas can't be set (no ctd_vertical_set_output)");
		} else if (!calldata_bool(&cd, "success")) {
			const char *why = calldata_string(&cd, "error");
			snprintf(job->vertical_error, sizeof(job->vertical_error),
				 "the vertical canvas refused its output: %s", why && *why ? why : "no reason given");
		} else {
			job->vertical_set = true;
		}
		calldata_free(&cd);
	}
	if (job->main_set || job->vertical_set)
		codec_note(job->note, sizeof(job->note));
}

static int stopping_cb(void *opaque)
{
	(void)opaque;
	return os_atomic_load_bool(&sv.stopping);
}

/* call with the mutex held */
static void set_output_state(int i, bool set, const char *reason)
{
	sv.out[i].known = true;
	sv.out[i].set = set;
	snprintf(sv.out[i].reason, sizeof(sv.out[i].reason), "%s", set || !reason ? "" : reason);
}

/* Relay answered: the outcome is final for the first run, whatever outputs Relay had addresses for */
static void record_send(bool done, const char *text)
{
	pthread_mutex_lock(&sv.mutex);
	set_str(&sv.send_result, text);
	if (done && !sv.send_done) {
		sv.send_done = true;
		save_markers();
	}
	pthread_mutex_unlock(&sv.mutex);
}

static bool send_failed(obs_data_t *response, const char *error)
{
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", error);
	if (!sv.active)
		return false;
	struct dstr text = {0};
	dstr_printf(&text, "failed: %s", error);
	record_send(false, text.array);
	dstr_free(&text);
	return false;
}

static void output_response(obs_data_t *response, const char *name, bool set, const char *server, const char *reason)
{
	obs_data_t *o = obs_data_create();
	obs_data_set_bool(o, "set", set);
	obs_data_set_string(o, "server", set ? server : ""); /* srt://host:port only */
	obs_data_set_string(o, "reason", set || !reason ? "" : reason);
	obs_data_set_obj(response, name, o);
	obs_data_release(o);
}

bool supervised_send_stream(obs_data_t *response)
{
	if (!sv.active)
		return send_failed(response, "not supervised (CTD_OBS_SUPERVISED is not 1)");
	pthread_mutex_lock(&sv.send_mutex);
	char *base = NULL, *token = NULL, *profile = NULL;
	bool ok = false;
	if (!ms_api_access(&base, &token, &profile) || !profile) {
		send_failed(response, "not connected to Relay Pro yet");
		goto done;
	}
	struct dstr url = {0};
	dstr_printf(&url, "%s/profiles/%s/ingest", base, profile);
	struct http_call c = {.method = "GET", .url = url.array, .bearer = token, .interrupt = stopping_cb};
	obs_data_t *ingest = NULL;
	const enum http_status status = http_call_json(&c, &ingest);
	dstr_free(&url);
	if (status != HTTP_OK || !ingest) {
		obs_data_release(ingest);
		send_failed(response,
			    status == HTTP_FORBIDDEN ? "the token lacks ingest:read" : http_status_text(status));
		goto done;
	}

	obs_data_array_t *feeds = obs_data_get_array(ingest, "feeds");
	const size_t count = feeds ? obs_data_array_count(feeds) : 0;
	struct sv_ingest_feed in[8];
	obs_data_t *held[8];
	size_t n = 0;
	for (size_t i = 0; i < count && n < 8; i++, n++) {
		held[n] = obs_data_array_item(feeds, i);
		in[n].feed = obs_data_get_string(held[n], "feed");
		in[n].srt_url = obs_data_get_string(held[n], "srtUrl");
	}
	struct sv_stream_targets targets;
	sv_stream_targets(in, n, &targets);
	char main_shown[160], vertical_shown[160];
	sv_srt_shown(targets.landscape.url, main_shown, sizeof(main_shown));
	sv_srt_shown(targets.vertical.url, vertical_shown, sizeof(vertical_shown));
	struct stream_job *job = bzalloc(sizeof(*job));
	job->base.run = stream_run;
	job->base.destroy = stream_destroy;
	job->main_server = targets.landscape.url ? bstrdup(targets.landscape.url) : NULL;
	job->vertical = targets.vertical.url ? bstrdup(targets.vertical.url) : NULL;
	/* the reasons point into the core's constant strings, not into the reply */
	const char *main_reason = targets.landscape.reason, *vertical_reason = targets.vertical.reason;
	for (size_t i = 0; i < n; i++)
		obs_data_release(held[i]);
	obs_data_array_release(feeds);
	obs_data_release(ingest); /* it held the stream keys */

	if (targets.any && !run_on_ui(&job->base, UI_TIMEOUT_MS)) {
		send_failed(response, "OBS didn't answer in time");
	} else if (targets.any && !job->ok) {
		send_failed(response, job->error);
	} else {
		/* done: each output set, or left unset with the reason (Relay gave it no loopback srtUrl) */
		ok = true;
		if (job->main_server && !job->main_set)
			main_reason = job->error;
		if (job->vertical && !job->vertical_set)
			vertical_reason = job->vertical_error;
		obs_data_set_bool(response, "ok", true);
		output_response(response, "landscape", job->main_set, main_shown, main_reason);
		output_response(response, "vertical", job->vertical_set, vertical_shown, vertical_reason);
		obs_data_set_string(response, "note", job->note);
		struct dstr text = {0};
		dstr_printf(&text, "done: landscape %s%s%s, vertical %s%s%s%s%s", job->main_set ? "to " : "not set (",
			    job->main_set ? main_shown : main_reason, job->main_set ? "" : ")",
			    job->vertical_set ? "to " : "not set (",
			    job->vertical_set ? vertical_shown : vertical_reason, job->vertical_set ? "" : ")",
			    *job->note ? "; " : "", job->note);
		pthread_mutex_lock(&sv.mutex);
		set_output_state(0, job->main_set, main_reason);
		set_output_state(1, job->vertical_set, vertical_reason);
		save_markers();
		pthread_mutex_unlock(&sv.mutex);
		record_send(true, text.array);
		blog(LOG_INFO, "[CTD] supervised: Send stream %s", text.array);
		dstr_free(&text);
	}
	if (targets.any)
		ui_job_release(&job->base);
	else
		stream_destroy(&job->base); /* never queued: nothing to set */

done:
	if (token) {
		memset(token, 0, strlen(token));
		bfree(token);
	}
	bfree(base);
	bfree(profile);
	pthread_mutex_unlock(&sv.send_mutex);
	return ok;
}

static void *send_async_thread(void *unused)
{
	(void)unused;
	os_set_thread_name("ctd-supervised-send");
	obs_data_t *response = obs_data_create();
	if (!supervised_send_stream(response))
		blog(LOG_WARNING, "[CTD] supervised: Send stream: %s", obs_data_get_string(response, "error"));
	obs_data_release(response);
	return NULL;
}

void supervised_send_stream_async(void)
{
	pthread_t thread;
	if (pthread_create(&thread, NULL, send_async_thread, NULL) == 0)
		pthread_detach(thread);
}

/* ---------------------------------------------------------- the worker --- */

static void *worker_thread(void *unused)
{
	(void)unused;
	os_set_thread_name("ctd-supervised");
	uint64_t connected_since = 0, next_send = 0;
	unsigned send_wait_s = SEND_RETRY_FIRST_S, send_tries = 0;
	char last_error[256] = "";
	while (!os_atomic_load_bool(&sv.stopping)) {
		os_event_timedwait(sv.wake, 1000);
		if (os_atomic_load_bool(&sv.stopping))
			break;
		if (!os_atomic_load_bool(&sv.loaded))
			continue;

		pthread_mutex_lock(&sv.mutex);
		const bool collection_pending = !sv.collection;
		const bool send_pending = !sv.send_done && send_tries < SEND_MAX_TRIES;
		const bool bind_pending = sv.placeholder_uuid != NULL;
		pthread_mutex_unlock(&sv.mutex);
		if (!collection_pending && !send_pending && !bind_pending)
			break; /* all done: nothing more to watch */

		struct ms_snapshot s;
		ms_snapshot_get(&s);
		const bool connected = s.link == MS_CONNECTED && *s.profile_id;
		const uint64_t now = os_gettime_ns();
		if (!connected) {
			connected_since = 0;
		} else if (!connected_since) {
			connected_since = now;
		}

		if (connected && collection_pending && (feeds_known(&s) || now - connected_since > FEEDS_WAIT_NS)) {
			build_collection(&s);
		} else if (connected && bind_pending && feeds_known(&s)) {
			bind_placeholder(&s);
		}
		ms_snapshot_free(&s);

		/* Send stream once the collection is settled. Relay answering is the end of it, whichever outputs it had a
		 * loopback srtUrl for (null ones stay unset, with the reason); only no answer is tried again, a few times */
		if (connected && !collection_pending && send_pending && now >= next_send) {
			obs_data_t *response = obs_data_create();
			if (!supervised_send_stream(response)) {
				const char *error = obs_data_get_string(response, "error");
				if (++send_tries >= SEND_MAX_TRIES)
					blog(LOG_WARNING,
					     "[CTD] supervised: first-run Send stream: %s; giving up until someone asks (the "
					     "dock, SendStreamToRelay) or CTD OBS starts again",
					     error);
				else if (strcmp(error, last_error) != 0)
					blog(LOG_WARNING, "[CTD] supervised: first-run Send stream: %s (trying again)",
					     error);
				snprintf(last_error, sizeof(last_error), "%s", error);
				next_send = now + (uint64_t)send_wait_s * NS_PER_S;
				send_wait_s = send_wait_s * 2 > SEND_RETRY_MAX_S ? SEND_RETRY_MAX_S : send_wait_s * 2;
			}
			obs_data_release(response);
		}
	}
	return NULL;
}

static void frontend_event(enum obs_frontend_event event, void *unused)
{
	(void)unused;
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		os_atomic_set_bool(&sv.loaded, true);
		os_event_signal(sv.wake);
	} else if (event == OBS_FRONTEND_EVENT_EXIT) {
		os_atomic_set_bool(&sv.stopping, true);
		os_event_signal(sv.wake);
	}
}

/* ---------------------------------------------------------------- API --- */

void supervised_init(void)
{
	if (!ms_managed())
		return;
	sv.active = true;
	pthread_mutex_init(&sv.mutex, NULL);
	pthread_mutex_init(&sv.send_mutex, NULL);
	os_event_init(&sv.wake, OS_EVENT_TYPE_AUTO);
	load_markers();
	blog(LOG_INFO, "[CTD] supervised: first-run collection %s, Send stream %s",
	     sv.collection ? sv.collection : "pending", sv.send_done ? "done" : "pending");
	obs_frontend_add_event_callback(frontend_event, NULL);
	if (pthread_create(&sv.thread, NULL, worker_thread, NULL) == 0)
		sv.thread_running = true;
}

void supervised_shutdown(void)
{
	if (!sv.active)
		return;
	os_atomic_set_bool(&sv.stopping, true);
	os_event_signal(sv.wake);
	if (sv.thread_running) {
		pthread_join(sv.thread, NULL);
		sv.thread_running = false;
	}
	obs_frontend_remove_event_callback(frontend_event, NULL);
	pthread_mutex_lock(&sv.send_mutex); /* a Send stream from obs-websocket or the dock finishes first */
	pthread_mutex_unlock(&sv.send_mutex);
	os_event_destroy(sv.wake);
	set_str(&sv.collection, NULL);
	set_str(&sv.send_result, NULL);
	set_str(&sv.placeholder_uuid, NULL);
	set_str(&sv.waiting_uuid, NULL);
	sv.active = false;
}

void supervised_ws_send_stream(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)request;
	(void)param;
	supervised_send_stream(response);
}

void supervised_ws_state(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)request;
	(void)param;
	obs_data_set_bool(response, "supervised", sv.active);
	if (!sv.active)
		return;
	pthread_mutex_lock(&sv.mutex);
	obs_data_set_string(response, "collection", sv.collection ? sv.collection : "pending");
	obs_data_set_string(response, "sendStream",
			    sv.send_result ? sv.send_result : (sv.send_done ? "done" : "pending"));
	obs_data_set_bool(response, "sendStreamDone", sv.send_done);
	obs_data_set_bool(response, "waitingForCamera", sv.placeholder_uuid != NULL);
	obs_data_t *outputs = obs_data_create();
	for (int i = 0; i < 2; i++) {
		obs_data_t *o = obs_data_create();
		obs_data_set_bool(o, "set", sv.out[i].known && sv.out[i].set);
		obs_data_set_string(o, "reason", !sv.out[i].known ? "Send stream hasn't run yet" : sv.out[i].reason);
		obs_data_set_obj(outputs, output_names[i], o);
		obs_data_release(o);
	}
	obs_data_set_obj(response, "outputs", outputs);
	obs_data_release(outputs);
	pthread_mutex_unlock(&sv.mutex);
}

char *supervised_outputs_line(void)
{
	if (!sv.active)
		return NULL;
	struct dstr line = {0};
	pthread_mutex_lock(&sv.mutex);
	for (int i = 0; i < 2; i++) {
		if (!sv.out[i].known)
			continue;
		dstr_catf(&line, "%s%s %s", line.len ? "\n" : "",
			  i == 0 ? obs_module_text("Supervised.Landscape") : obs_module_text("Supervised.Vertical"),
			  sv.out[i].set ? obs_module_text("Supervised.OutputSet")
					: obs_module_text("Supervised.OutputUnset"));
		if (!sv.out[i].set && *sv.out[i].reason)
			dstr_catf(&line, " (%s)", sv.out[i].reason);
	}
	pthread_mutex_unlock(&sv.mutex);
	return line.array;
}
