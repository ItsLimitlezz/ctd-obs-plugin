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

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define NS_PER_S 1000000000ull
#define FEEDS_WAIT_NS (20 * NS_PER_S) /* how long the first run waits for the profile's extra feeds */
/* Relay not answering the outputs' GET: asked again after 1 s, doubling up to 30 s, for as long as it runs. Soon at
 * start: a crashed CTD OBS that is back within the disconnect grace keeps the show going. */
#define SEND_RETRY_FIRST_S 1
#define SEND_RETRY_MAX_S 30
#define PERSON_STOP_COMMIT_NS (5 * NS_PER_S) /* a stop is a person's once CTD OBS is still running this long after */
#define OUTPUT_TICK_MS 500
#define CTD_VERTICAL_OUTPUT "CTD Relay" /* the vertical canvas's output Send stream sets (ctd_vertical_set_output) */
#define VERTICAL_OFF_REASON "the vertical canvas is off (Relay makes the vertical from the landscape)"
#define STATE_FILE "supervised-state.json"
#define UI_TIMEOUT_MS 15000
#define RELAY_FEED_ID "ctd_relay_feed_source"
#define MARKER_FILE "supervised.json"

static struct {
	bool active; /* supervised (ms_managed) */
	pthread_t thread;
	bool thread_running;
	os_event_t *wake; /* auto-reset */
	volatile bool stopping;
	volatile bool loaded; /* OBS_FRONTEND_EVENT_FINISHED_LOADING has come */
	volatile bool reask;  /* OBS is reconnecting an output: ask for the outputs' addresses again */
	volatile bool
		quitting; /* CTD OBS is quitting (proc ctd_supervised_quitting, or EXIT): its stops are no person's */
	/* per output (0 landscape, 1 vertical), set by the output's signals (any thread) */
	volatile bool person_stop[2]; /* "stopping", not asked for by the plugin */
	volatile bool own_stop[2];    /* the plugin is stopping it (a new address) */
	volatile bool reconnecting[2];
	char state_file[1024];      /* where a person's stop is kept (sv_state_*) */
	pthread_mutex_t send_mutex; /* one Send stream at a time */

	pthread_mutex_t mutex; /* guards everything below */
	char *collection;      /* "built", "skipped: …" or NULL (pending) */
	bool first_run;        /* no supervised.json at start: the first supervised run in this data folder */
	char *profile_setup;   /* the fresh profile's output sizes: "set: …", "kept: …" (NULL: not looked at yet) */
	char renderer[SV_RENDERER_NAME_MAX + 1]; /* what OBS draws with (GL_RENDERER), "" until loaded */
	bool renderer_software;                  /* a software renderer: a server without a GPU */
	/* what was last written to stderr per output (Relay's log), and how many lines this minute */
	char reported[2][224];
	uint64_t report_minute_ns;
	unsigned report_lines;
	bool send_done;    /* this run: Relay has answered the outputs' GET at least once */
	char *send_result; /* the last Send stream's outcome, for GetSupervisedState */
	/* each output as the last Send stream left it (0 landscape, 1 vertical), for GetSupervisedState and the dock */
	struct {
		bool known; /* a Send stream has decided about it */
		bool set;
		char reason[256]; /* !set: why (Relay's srtUrlReason when it gave one) */
	} out[2];
	/* the address each output was last set to in this run (secrets: wiped), so an unchanged answer sets nothing */
	char *applied[2];
	/* the outputs fed by themselves (supervised-core.h, sv_output_*) */
	struct sv_output outs[2];
	uint64_t stop_pending_ns[2]; /* a person's stop seen at, persisted once CTD OBS is still running a while later */
	bool paused_saved[2];        /* what the state file says */
	char start_error[2][192];    /* the last start's failure */
	char *placeholder_uuid;      /* the "Camera 1" Relay Feed source still waiting for an extra feed */
	char *waiting_uuid;          /* its "Waiting for a camera" text */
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
	sv.first_run = !data; /* no marker yet: the first supervised run in this data folder */
	if (!data)
		return;
	set_str(&sv.collection, obs_data_get_string(data, "collection"));
	set_str(&sv.profile_setup, obs_data_get_string(data, "profile"));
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
	if (sv.profile_setup)
		obs_data_set_string(data, "profile", sv.profile_setup);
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

static const char *env_get(const char *name);

struct find_canvas {
	obs_canvas_t *main;
	obs_canvas_t *found;
};

/* the vertical canvas's own name (ctd-vertical-canvas CANVAS_NAME, and upstream's before the rename) */
static bool vertical_canvas_name(obs_canvas_t *canvas)
{
	const char *name = obs_canvas_get_name(canvas);
	return name && (strcmp(name, "Vertical") == 0 || strcmp(name, "Aitum Vertical") == 0);
}

static bool find_vertical(void *param, obs_canvas_t *canvas)
{
	struct find_canvas *f = param;
	struct obs_video_info ovi = {0};
	/* by its size while it has video; by its name while it is switched off (no video then) */
	const bool video = obs_canvas_get_video_info(canvas, &ovi);
	if (canvas != f->main &&
	    ((video && ovi.base_height > ovi.base_width) || (!video && vertical_canvas_name(canvas)))) {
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
	if (canvas && !obs_canvas_get_video_info(canvas, &vovi)) {
		/* switched off (no video, no GPU): its scenes are built at the size a fresh profile gives it */
		struct sv_fresh_video fv;
		sv_fresh_video_get(env_get, &fv);
		vovi.base_width = (uint32_t)fv.vertical_width;
		vovi.base_height = (uint32_t)fv.vertical_height;
	}
	if (canvas) {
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
		obs_sceneitem_t *land_item = obs_scene_add(land_scenes[i], sources[i]);
		obs_sceneitem_t *vert_item = NULL;
		place(land_item, &land_full, false);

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
				vert_item = obs_scene_add(vert_scenes[i], sources[i]);
				place(vert_item, &vert_full, true);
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
				/* only the text is drawn (and sent) while waiting: the feed source's own "CHOOSE A FEED" card
				 * would show under it. It is shown again once it gets a feed (bind_run). */
				if (land_item)
					obs_sceneitem_set_visible(land_item, false);
				if (vert_item)
					obs_sceneitem_set_visible(vert_item, false);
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

static bool show_item_of(obs_scene_t *scene, obs_sceneitem_t *item, void *source)
{
	(void)scene;
	if (obs_sceneitem_get_source(item) == source)
		obs_sceneitem_set_visible(item, true);
	return true;
}

static bool show_in_scene(void *source, obs_source_t *scene_source)
{
	obs_scene_t *scene = obs_scene_from_source(scene_source);
	if (scene)
		obs_scene_enum_items(scene, show_item_of, source);
	return true;
}

static bool show_in_canvas(void *source, obs_canvas_t *canvas)
{
	obs_canvas_enum_scenes(canvas, show_in_scene, source);
	return true;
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
		/* hidden while it waited (the text alone was drawn): shown in every scene of every canvas */
		obs_enum_scenes(show_in_scene, source);
		obs_enum_canvases(show_in_canvas, source);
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
	bool per_output; /* automatic: an output that is running is skipped (busy), not the whole job refused */
	/* out */
	bool ok;                       /* the job ran (not refused because a stream is running) */
	bool busy;                     /* refused: a stream is running */
	bool main_busy, vertical_busy; /* per_output: that output runs, so it wasn't touched */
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
	const bool main_active = obs_frontend_streaming_active(), vertical_active = vertical_streaming();
	if (!job->per_output && (main_active || vertical_active)) {
		snprintf(job->error, sizeof(job->error), "a stream is running: stop it first");
		job->busy = true;
		return;
	}
	job->ok = true;
	if (job->main_server && main_active) {
		job->main_busy = true;
	} else if (job->main_server) {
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
	if (job->vertical && vertical_active) {
		job->vertical_busy = true;
	} else if (job->vertical) {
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

/* call with the mutex held: the address output i now has in OBS (NULL: none set by this run) */
static void set_applied(int i, const char *url)
{
	wipe_free(sv.applied[i]);
	sv.applied[i] = url ? bstrdup(url) : NULL;
}

static bool applied_is(int i, const char *url)
{
	pthread_mutex_lock(&sv.mutex);
	const bool same = url && sv.applied[i] && strcmp(sv.applied[i], url) == 0;
	pthread_mutex_unlock(&sv.mutex);
	return same;
}

/* Relay answered: this run has the outputs' addresses (or Relay's reasons there are none) */
static void record_send(bool done, const char *text)
{
	pthread_mutex_lock(&sv.mutex);
	set_str(&sv.send_result, text);
	if (done)
		sv.send_done = true;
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

/* ------------------------------------------------- reasons for Relay's log --- */

#define REPORT_LINES_PER_MINUTE 12

/* call with the mutex held: one short line on stderr, which Relay passes into its log (OBS's own log is untouched).
 * Plain text, never a key, password or credentialed URL (callers pass host:port at most). A few lines a minute. */
static void report(const char *text)
{
	const uint64_t now = os_gettime_ns();
	if (now - sv.report_minute_ns >= 60 * NS_PER_S) {
		if (sv.report_lines > REPORT_LINES_PER_MINUTE)
			fprintf(stderr, "[CTD] supervised: (%u more lines not shown)\n",
				sv.report_lines - REPORT_LINES_PER_MINUTE);
		sv.report_minute_ns = now;
		sv.report_lines = 0;
	}
	if (++sv.report_lines > REPORT_LINES_PER_MINUTE)
		return;
	fprintf(stderr, "[CTD] supervised: %.200s\n", text);
	fflush(stderr);
}

/* call with the mutex held: output i's state for GetSupervisedState and Relay's log, with its reason */
static enum sv_out_state output_state(int i, const char **reason)
{
	enum sv_out_state state = sv_output_state(&sv.outs[i]);
	*reason = "";
	if (state == SV_OUT_OFF) {
		*reason = VERTICAL_OFF_REASON;
		return state;
	}
	const bool failed = sv.send_result && strncmp(sv.send_result, "failed: ", 8) == 0;
	if (state == SV_OUT_ERROR && !sv.outs[i].address && !sv.outs[i].error) {
		/* Send stream hasn't decided about it in this run yet: starting, unless Relay isn't answering */
		state = failed ? SV_OUT_ERROR : SV_OUT_STARTING;
		*reason = failed ? sv.send_result + 8 : "";
	} else if (state == SV_OUT_UNSET || state == SV_OUT_ERROR) {
		*reason = *sv.out[i].reason ? sv.out[i].reason : sv.start_error[i];
	} else if ((state == SV_OUT_STARTING || state == SV_OUT_RECONNECTING) && *sv.start_error[i]) {
		state = SV_OUT_ERROR; /* it can't be started (OBS didn't answer, no vertical canvas) */
		*reason = sv.start_error[i];
	}
	return state;
}

/* call with the mutex held: a line on stderr when output i's state (or its reason) changed */
static void report_states(void)
{
	for (int i = 0; i < 2; i++) {
		const char *reason;
		const enum sv_out_state state = output_state(i, &reason);
		char line[224];
		snprintf(line, sizeof(line), "%s %s%s%.160s%s", output_names[i], sv_out_state_name(state),
			 *reason ? " (" : "", reason, *reason ? ")" : "");
		if (strcmp(line, sv.reported[i]) != 0) {
			snprintf(sv.reported[i], sizeof(sv.reported[i]), "%s", line);
			report(line);
		}
	}
}

/* ---------------------------------------------------- the outputs' control --- */

/* UI thread: start or stop one output (0 OBS's main stream, 1 the vertical canvas's "CTD Relay" output) */
struct output_job {
	struct ui_job base;
	int index;
	bool start; /* else stop */
	bool done;  /* out: asked */
	char error[192];
};

static void output_destroy(struct ui_job *base)
{
	bfree(base);
}

static void output_run(struct ui_job *base)
{
	struct output_job *job = (struct output_job *)base;
	const bool active = job->index == 0 ? obs_frontend_streaming_active() : vertical_streaming();
	if (job->start == active) {
		if (!job->start)
			os_atomic_set_bool(&sv.own_stop[job->index],
					   false); /* nothing to stop: no "stopping" will come */
		job->done = true;
		return;
	}
	if (job->index == 0) {
		if (job->start)
			obs_frontend_streaming_start();
		else
			obs_frontend_streaming_stop();
		job->done = true;
		return;
	}
	calldata_t cd = {0};
	calldata_set_int(&cd, "width", 0);
	calldata_set_int(&cd, "height", 0);
	calldata_set_string(&cd, "name", CTD_VERTICAL_OUTPUT);
	const bool called = proc_handler_call(
		obs_get_proc_handler(),
		job->start ? "aitum_vertical_start_stream_output" : "aitum_vertical_stop_stream_output", &cd);
	calldata_free(&cd);
	if (called)
		job->done = true;
	else
		snprintf(job->error, sizeof(job->error), "the vertical canvas has no %s",
			 job->start ? "aitum_vertical_start_stream_output" : "aitum_vertical_stop_stream_output");
}

static bool output_control(int index, bool start, char *error, size_t error_size)
{
	struct output_job *job = bzalloc(sizeof(*job));
	job->base.run = output_run;
	job->base.destroy = output_destroy;
	job->index = index;
	job->start = start;
	if (!start)
		os_atomic_set_bool(&sv.own_stop[index], true); /* its "stopping" is the plugin's, not a person's */
	const bool ran = run_on_ui(&job->base, UI_TIMEOUT_MS);
	const bool done = ran && job->done;
	if (error && error_size)
		snprintf(error, error_size, "%s", !ran ? "OBS didn't answer in time" : job->error);
	ui_job_release(&job->base);
	return done;
}

/* The output's signals: a person's stop ("stopping" the plugin didn't ask for) and OBS's own reconnecting. Any thread:
 * only flags. */
static void on_stopping(void *param, calldata_t *cd)
{
	(void)cd;
	const int i = (int)(intptr_t)param;
	if (os_atomic_exchange_bool(&sv.own_stop[i], false) || os_atomic_load_bool(&sv.quitting) ||
	    os_atomic_load_bool(&sv.stopping))
		return;
	os_atomic_set_bool(&sv.person_stop[i], true);
	os_event_signal(sv.wake);
}

static void on_reconnect(void *param, calldata_t *cd)
{
	(void)cd;
	os_atomic_set_bool(&sv.reconnecting[(int)(intptr_t)param], true);
	os_atomic_set_bool(&sv.reask, true); /* the key may no longer count: ask Relay */
	os_event_signal(sv.wake);
}

static void on_reconnected(void *param, calldata_t *cd)
{
	(void)cd;
	os_atomic_set_bool(&sv.reconnecting[(int)(intptr_t)param], false);
}

/* the output object each output's signals are connected to (weak: the vertical canvas makes a new one per start) */
static obs_weak_output_t *watched[2];

static void watch_disconnect(int i)
{
	obs_output_t *output = watched[i] ? obs_weak_output_get_output(watched[i]) : NULL;
	if (output) {
		signal_handler_t *sh = obs_output_get_signal_handler(output);
		signal_handler_disconnect(sh, "stopping", on_stopping, (void *)(intptr_t)i);
		signal_handler_disconnect(sh, "reconnect", on_reconnect, (void *)(intptr_t)i);
		signal_handler_disconnect(sh, "reconnect_success", on_reconnected, (void *)(intptr_t)i);
	}
	obs_output_release(output);
	obs_weak_output_release(watched[i]);
	watched[i] = NULL;
}

/* UI thread: connect to output i's signals when it is a new object */
static void watch(int i, obs_output_t *output)
{
	if (!output)
		return;
	if (watched[i] && obs_weak_output_references_output(watched[i], output))
		return;
	watch_disconnect(i);
	signal_handler_t *sh = obs_output_get_signal_handler(output);
	signal_handler_connect(sh, "stopping", on_stopping, (void *)(intptr_t)i);
	signal_handler_connect(sh, "reconnect", on_reconnect, (void *)(intptr_t)i);
	signal_handler_connect(sh, "reconnect_success", on_reconnected, (void *)(intptr_t)i);
	watched[i] = obs_output_get_weak_output(output);
}

/* UI thread: whether each output runs, and its signals watched */
/* The vertical canvas's own switch (proc ctd_vertical_get_enabled, any thread). A canvas without the proc (older) is
 * on, as before. */
static bool vertical_canvas_on(void)
{
	calldata_t cd = {0};
	calldata_set_bool(&cd, "enabled", true);
	const bool called = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_get_enabled", &cd);
	const bool on = !called || calldata_bool(&cd, "enabled");
	calldata_free(&cd);
	return on;
}

struct poll_job {
	struct ui_job base;
	bool active[2];
	bool vertical_on; /* the vertical canvas is switched on (true when it has no switch: an older canvas) */
};

static void poll_destroy(struct ui_job *base)
{
	bfree(base);
}

static void poll_run(struct ui_job *base)
{
	struct poll_job *job = (struct poll_job *)base;
	job->active[0] = obs_frontend_streaming_active();
	job->active[1] = vertical_streaming();
	job->vertical_on = vertical_canvas_on();
	obs_output_t *main_output = obs_frontend_get_streaming_output();
	watch(0, main_output);
	obs_output_release(main_output);
	calldata_t cd = {0};
	calldata_set_int(&cd, "width", 0);
	calldata_set_int(&cd, "height", 0);
	calldata_set_string(&cd, "name", CTD_VERTICAL_OUTPUT);
	if (proc_handler_call(obs_get_proc_handler(), "aitum_vertical_get_stream_output", &cd)) {
		obs_output_t *vertical = calldata_ptr(&cd, "output"); /* a reference */
		watch(1, vertical);
		obs_output_release(vertical);
	}
	calldata_free(&cd);
}

/* call with the mutex held: write the state file when a person's stop or start changed it */
static void save_paused(void)
{
	const bool l = sv.outs[0].paused, v = sv.outs[1].paused;
	if (l == sv.paused_saved[0] && v == sv.paused_saved[1])
		return;
	if (sv_state_write(sv.state_file, l, v)) {
		sv.paused_saved[0] = l;
		sv.paused_saved[1] = v;
	} else {
		blog(LOG_WARNING, "[CTD] supervised: couldn't save %s", STATE_FILE);
	}
}

/* ------------------------------------------------------- Send stream itself --- */

/* Asks Relay for the outputs' addresses and sets them. automatic: an address unchanged since this run set it is left
 * alone, and an output that runs is not touched (one whose address changed or went is stopped, so that it starts
 * again with the new one). */
static bool send_stream(obs_data_t *response, bool automatic)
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

	/* only feeds[].srtUrl (and srtUrlReason): serverUrl, streamKey and fullUrl are empty for this token, srtla null */
	obs_data_array_t *feeds = obs_data_get_array(ingest, "feeds");
	const size_t count = feeds ? obs_data_array_count(feeds) : 0;
	struct sv_ingest_feed in[8];
	obs_data_t *held[8];
	size_t n = 0;
	for (size_t i = 0; i < count && n < 8; i++, n++) {
		held[n] = obs_data_array_item(feeds, i);
		in[n].feed = obs_data_get_string(held[n], "feed");
		in[n].srt_url = obs_data_get_string(held[n], "srtUrl");
		in[n].srt_url_reason = obs_data_get_string(held[n], "srtUrlReason");
	}
	struct sv_stream_targets targets;
	sv_stream_targets(in, n, &targets);
	/* the vertical canvas switched off: nothing of CTD OBS goes to the vertical input (Relay makes it) */
	pthread_mutex_lock(&sv.mutex);
	const bool vertical_off = sv.outs[1].off;
	pthread_mutex_unlock(&sv.mutex);
	if (vertical_off) {
		targets.vertical.url = NULL;
		targets.vertical.reason = VERTICAL_OFF_REASON;
	}
	char main_shown[160], vertical_shown[160];
	sv_srt_shown(targets.landscape.url, main_shown, sizeof(main_shown));
	sv_srt_shown(targets.vertical.url, vertical_shown, sizeof(vertical_shown));
	/* the reasons may point into the reply (srtUrlReason): copied before it goes */
	char main_reason[256], vertical_reason[256];
	snprintf(main_reason, sizeof(main_reason), "%s", targets.landscape.reason ? targets.landscape.reason : "");
	snprintf(vertical_reason, sizeof(vertical_reason), "%s",
		 targets.vertical.reason ? targets.vertical.reason : "");
	/* automatic: an output already on that address is left as it is */
	const bool main_same = automatic && applied_is(0, targets.landscape.url);
	const bool vertical_same = automatic && applied_is(1, targets.vertical.url);
	struct stream_job *job = bzalloc(sizeof(*job));
	job->base.run = stream_run;
	job->base.destroy = stream_destroy;
	job->per_output = automatic;
	job->main_server = targets.landscape.url && !main_same ? bstrdup(targets.landscape.url) : NULL;
	job->vertical = targets.vertical.url && !vertical_same ? bstrdup(targets.vertical.url) : NULL;
	char *main_url = targets.landscape.url ? bstrdup(targets.landscape.url) : NULL;
	char *vertical_url = targets.vertical.url ? bstrdup(targets.vertical.url) : NULL;
	for (size_t i = 0; i < n; i++)
		obs_data_release(held[i]);
	obs_data_array_release(feeds);
	obs_data_release(ingest); /* it held the stream keys */

	const bool run = job->main_server || job->vertical;
	if (run && !run_on_ui(&job->base, UI_TIMEOUT_MS)) {
		send_failed(response, "OBS didn't answer in time");
	} else if (run && !job->ok) {
		send_failed(response, job->error);
	} else {
		/* done: each output set (or already on that address), or left unset with the reason */
		ok = true;
		const bool main_set = main_same || job->main_set;
		const bool vertical_set = vertical_same || job->vertical_set;
		const bool main_error = job->main_server && !job->main_set && !job->main_busy;
		const bool vertical_error = job->vertical && !job->vertical_set && !job->vertical_busy;
		if (main_error)
			snprintf(main_reason, sizeof(main_reason), "%s", job->error);
		if (vertical_error)
			snprintf(vertical_reason, sizeof(vertical_reason), "%s", job->vertical_error);
		obs_data_set_bool(response, "ok", true);
		output_response(response, "landscape", main_set, main_shown, main_reason);
		output_response(response, "vertical", vertical_set, vertical_shown, vertical_reason);
		obs_data_set_string(response, "note", job->note);
		struct dstr text = {0};
		dstr_printf(&text, "done: landscape %s%s%s, vertical %s%s%s%s%s", main_set ? "to " : "not set (",
			    main_set ? main_shown : main_reason, main_set ? "" : ")",
			    vertical_set ? "to " : "not set (", vertical_set ? vertical_shown : vertical_reason,
			    vertical_set ? "" : ")", *job->note ? "; " : "", job->note);
		/* automatic: an output that runs on an address Relay no longer gives is stopped, to start again with the
		 * new one (or to stay unset) */
		bool restart[2] = {job->main_busy, job->vertical_busy};
		pthread_mutex_lock(&sv.mutex);
		for (int i = 0; i < 2; i++) {
			const bool busy = i == 0 ? job->main_busy : job->vertical_busy;
			const bool set = i == 0 ? main_set : vertical_set;
			const bool failed = i == 0 ? main_error : vertical_error;
			if (automatic && !busy && !set && sv.outs[i].active && sv.applied[i] && !sv.outs[i].off)
				restart[i] =
					true; /* Relay gives it no address now: it goes (off: its canvas stops it) */
			if (busy)
				continue; /* runs on the old address: stopped below, set again after */
			if (!sv.outs[i].off)
				sv_output_set(&sv.outs[i], set, failed);
		}
		const bool changed = !sv.out[0].known || !sv.out[1].known || sv.out[0].set != main_set ||
				     sv.out[1].set != vertical_set ||
				     strcmp(sv.out[0].reason, main_set ? "" : main_reason) ||
				     strcmp(sv.out[1].reason, vertical_set ? "" : vertical_reason) || run;
		if (!job->main_busy) {
			set_output_state(0, main_set, main_reason);
			set_applied(0, main_set ? main_url : NULL);
		}
		if (!job->vertical_busy) {
			set_output_state(1, vertical_set, vertical_reason);
			set_applied(1, vertical_set ? vertical_url : NULL);
		}
		if (changed)
			save_markers();
		pthread_mutex_unlock(&sv.mutex);
		record_send(true, text.array);
		if (changed || !automatic) {
			blog(LOG_INFO, "[CTD] supervised: Send stream %s", text.array);
			pthread_mutex_lock(&sv.mutex);
			struct dstr line = {0};
			dstr_printf(&line, "Send stream %s", text.array); /* srt://host:port and Relay's reasons only */
			report(line.array);
			dstr_free(&line);
			pthread_mutex_unlock(&sv.mutex);
		}
		dstr_free(&text);
		for (int i = 0; i < 2; i++) {
			if (!restart[i])
				continue;
			blog(LOG_INFO, "[CTD] supervised: the %s output's address changed: stopping it to start again",
			     i == 0 ? "landscape" : "vertical");
			output_control(i, false, NULL, 0);
		}
	}
	wipe_free(main_url);
	wipe_free(vertical_url);
	if (run)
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

/* A person starts sending (SendStreamToRelay with "start": true): their stop is forgotten, both outputs may start */
static void person_starts(void)
{
	pthread_mutex_lock(&sv.mutex);
	for (int i = 0; i < 2; i++) {
		if (sv.outs[i].paused)
			blog(LOG_INFO, "[CTD] supervised: the %s output may start again (asked)",
			     i == 0 ? "landscape" : "vertical");
		sv_output_person(&sv.outs[i], true);
		sv.stop_pending_ns[i] = 0;
	}
	save_paused();
	pthread_mutex_unlock(&sv.mutex);
	os_event_signal(sv.wake);
}

bool supervised_send_stream(obs_data_t *response)
{
	return send_stream(response, false);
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

/* ------------------------------------------------------- the fresh profile --- */

struct profile_job {
	struct ui_job base;
	char result[384]; /* out */
};

static void profile_destroy(struct ui_job *base)
{
	bfree(base);
}

/* UI thread, before any output starts: a profile first-run just created gets sizes fit for a CPU-bound server
 * (landscape 1280x720 at 30 fps, 4500 kb/s; vertical 720x1280 at 30 fps, 3500 kb/s; x264 veryfast without a hardware
 * encoder; 2 s keyframes). An existing profile is never changed. */

static void profile_run(struct ui_job *base)
{
	struct profile_job *job = (struct profile_job *)base;
	config_t *profile = obs_frontend_get_profile_config();
	if (!profile) {
		snprintf(job->result, sizeof(job->result), "kept: no profile");
		return;
	}
	struct obs_frontend_source_list scenes = {0};
	obs_frontend_get_scenes(&scenes);
	struct count_inputs inputs = {0};
	obs_enum_sources(count_input, &inputs);
	const size_t first_items = scenes.sources.num ? scene_items(scenes.sources.array[0]) : 0;
	const size_t scene_count = scenes.sources.num;
	const bool collection_fresh = sv_collection_is_fresh(scene_count, first_items, inputs.count);
	obs_frontend_source_list_free(&scenes);
	const char *server = config_get_string(profile, "CTD", "RelayStreamServer");
	const char *mode = config_get_string(profile, "Output", "Mode");
	const long long kbps = (long long)config_get_int(profile, "SimpleOutput", "VBitrate");
	/* OBS's own default, not a number written here: OBS 33 sets 6000 kb/s, older OBS 2500 */
	const bool kbps_default = !config_has_user_value(profile, "SimpleOutput", "VBitrate") ||
				  kbps == (long long)config_get_default_int(profile, "SimpleOutput", "VBitrate");
	const bool fresh = sv_profile_is_fresh(sv.first_run, collection_fresh, mode, kbps_default, server && *server);
	if (!fresh) {
		struct sv_fresh_video seen;
		sv_fresh_video_get(env_get, &seen);
		if (seen.from_env) /* so a run that set CTD_OBS_FRESH_* can tell they reached CTD OBS */
			blog(LOG_INFO,
			     "[CTD] supervised: CTD_OBS_FRESH_* seen but not applied (%dx%d, %dx%d, %d fps, %s)",
			     seen.landscape_width, seen.landscape_height, seen.vertical_width, seen.vertical_height,
			     seen.fps, seen.x264_preset);
		/* say which part made it count as an existing profile, so a wrong call can be traced */
		if (!sv.first_run)
			snprintf(job->result, sizeof(job->result),
				 "kept: an existing profile is never changed (not the first supervised run here)");
		else if (!collection_fresh)
			snprintf(job->result, sizeof(job->result),
				 "kept: an existing profile is never changed (the scene collection has %zu scene(s), "
				 "%zu item(s) in the first, %zu other input(s)%s%s)",
				 scene_count, first_items, inputs.count, inputs.count ? ": " : "",
				 inputs.names.array ? inputs.names.array : "");
		else
			snprintf(
				job->result, sizeof(job->result),
				"kept: an existing profile is never changed (output mode %s, video bitrate %lld kb/s%s%s)",
				mode && *mode ? mode : "Simple", kbps, kbps_default ? "" : " chosen",
				server && *server ? ", a CTD Relay server saved" : "");
		dstr_free(&inputs.names);
		return;
	}
	dstr_free(&inputs.names);
	if (obs_frontend_streaming_active() || vertical_streaming()) {
		snprintf(job->result, sizeof(job->result), "kept: an output was already running");
		return;
	}
	/* the defaults, or a lighter set from the container's environment (CTD_OBS_FRESH_*, supervised-core.h) */
	struct sv_fresh_video fv;
	sv_fresh_video_get(env_get, &fv);
	/* CTD: the vertical canvas first, each step saved by the canvas itself, and the profile last: a crash in between
	 * leaves the profile as it was (still fresh), so the next start does all of this again. The other way round, a
	 * profile already saved (not fresh any more) with the canvas still at its own 1080x1920 and on was kept as an
	 * "existing" profile after a restart, and the vertical went out at 1080x1920 on a server without a GPU. */
	/* without a GPU: landscape only (the vertical canvas off; Relay makes the vertical from the landscape) */
	pthread_mutex_lock(&sv.mutex);
	const bool software = sv.renderer_software;
	pthread_mutex_unlock(&sv.mutex);
	const bool vertical_on = sv_fresh_vertical_on(&fv, software);
	const char *vswitch = "";
	if (!vertical_on) {
		calldata_t sw = {0};
		calldata_set_bool(&sw, "enabled", false);
		const bool off = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_set_enabled", &sw) &&
				 calldata_bool(&sw, "success");
		calldata_free(&sw);
		if (off) { /* "off" at once: no Send stream or report sees it on in between */
			pthread_mutex_lock(&sv.mutex);
			sv_output_set_off(&sv.outs[1], true);
			pthread_mutex_unlock(&sv.mutex);
		}
		vswitch = off ? (software ? ", switched off (software rendering, no GPU: Relay makes the vertical)"
					  : ", switched off (CTD_OBS_FRESH_VERTICAL_CANVAS)")
			      : ", left on (the canvas has no ctd_vertical_set_enabled)";
	}
	/* the vertical canvas: its own size (its frame rate is OBS's; its Relay stream follows the profile's encoder) */
	calldata_t cd = {0};
	calldata_set_int(&cd, "width", fv.vertical_width);
	calldata_set_int(&cd, "height", fv.vertical_height);
	calldata_set_int(&cd, "fps", fv.fps);
	calldata_set_int(&cd, "bitrate", fv.vertical_kbps);
	calldata_set_int(&cd, "keyint_sec", SV_KEYFRAME_S);
	const bool vertical = proc_handler_call(obs_get_proc_handler(), "ctd_vertical_set_video", &cd) &&
			      calldata_bool(&cd, "success");
	const char *verror = calldata_string(&cd, "error");
	char vresult[96];
	if (vertical)
		snprintf(vresult, sizeof(vresult), "%dx%d", fv.vertical_width, fv.vertical_height);
	else
		snprintf(vresult, sizeof(vresult), "left at the canvas's own size (%s)",
			 verror && *verror ? verror : "it has no ctd_vertical_set_video");
	calldata_free(&cd);
	config_set_string(profile, "Output", "Mode", "Simple");
	/* the canvas drawn at the size sent: no 1920x1080 canvas scaled down every frame (on a server without a GPU,
	 * compositing is most of the CPU) */
	config_set_uint(profile, "Video", "BaseCX", (uint64_t)fv.landscape_width);
	config_set_uint(profile, "Video", "BaseCY", (uint64_t)fv.landscape_height);
	config_set_uint(profile, "Video", "OutputCX", (uint64_t)fv.landscape_width);
	config_set_uint(profile, "Video", "OutputCY", (uint64_t)fv.landscape_height);
	if (fv.fps == 30) {
		config_set_uint(profile, "Video", "FPSType", 0); /* common */
		config_set_string(profile, "Video", "FPSCommon", "30");
	} else {
		config_set_uint(profile, "Video", "FPSType", 1); /* integer */
		config_set_uint(profile, "Video", "FPSInt", (uint64_t)fv.fps);
	}
	config_set_int(profile, "SimpleOutput", "VBitrate", fv.landscape_kbps);
	const char *encoder = config_get_string(profile, "SimpleOutput", "StreamEncoder");
	const bool hardware = sv_simple_encoder_is_hardware(encoder);
	if (!hardware) {
		config_set_string(profile, "SimpleOutput", "StreamEncoder", "x264");
		config_set_string(profile, "SimpleOutput", "Preset", fv.x264_preset);
	}
	/* Simple output's keyframes are every 2 s already (OBS sets keyint_sec 2) */
	config_save_safe(profile, "tmp", NULL);
	obs_frontend_reset_video();
	snprintf(job->result, sizeof(job->result), "set%s: landscape %dx%d at %d fps, %d kb/s, %s%s%s; vertical %s%s",
		 fv.from_env ? " (CTD_OBS_FRESH_*)" : "", fv.landscape_width, fv.landscape_height, fv.fps,
		 fv.landscape_kbps, hardware ? encoder : "x264 ", hardware ? "" : fv.x264_preset, "", vresult, vswitch);
}

static void profile_setup(void)
{
	struct profile_job *job = bzalloc(sizeof(*job));
	job->base.run = profile_run;
	job->base.destroy = profile_destroy;
	const bool ran = run_on_ui(&job->base, UI_TIMEOUT_MS);
	char result[384];
	snprintf(result, sizeof(result), "%s", ran ? job->result : "");
	ui_job_release(&job->base);
	if (!ran)
		return; /* tried again at the next look */
	pthread_mutex_lock(&sv.mutex);
	set_str(&sv.profile_setup, result);
	save_markers();
	pthread_mutex_unlock(&sv.mutex);
	blog(LOG_INFO, "[CTD] supervised: output sizes %s", result);
}

/* ---------------------------------------------------------- the worker --- */

/* One look at both outputs: a person's stops, drops, and starts (supervised-core.h, sv_output_tick) */
static void outputs_tick(bool *want_send)
{
	struct poll_job *poll = bzalloc(sizeof(*poll));
	poll->base.run = poll_run;
	poll->base.destroy = poll_destroy;
	const bool polled = run_on_ui(&poll->base, UI_TIMEOUT_MS);
	const bool active[2] = {poll->active[0], poll->active[1]};
	const bool vertical_on = poll->vertical_on;
	ui_job_release(&poll->base);
	if (!polled)
		return;
	const uint64_t now = os_gettime_ns();
	for (int i = 0; i < 2; i++) {
		const char *name = i == 0 ? "landscape" : "vertical";
		pthread_mutex_lock(&sv.mutex);
		struct sv_output *o = &sv.outs[i];
		/* the vertical canvas switched off or on (its own switch: off, Relay makes the vertical from the landscape) */
		if (i == 1 && o->off == vertical_on) {
			sv_output_set_off(o, !vertical_on);
			set_applied(1, NULL);
			set_output_state(1, false, vertical_on ? "" : VERTICAL_OFF_REASON);
			sv.stop_pending_ns[1] = 0;
			blog(LOG_INFO, "[CTD] supervised: the vertical canvas is %s",
			     vertical_on ? "on: the vertical output is set and started again"
					 : "off: the vertical output is left to Relay");
			report_states();
			if (vertical_on)
				*want_send = true; /* its address, from Relay again */
		}
		if (i == 1 && o->off) {
			/* its canvas stopped it: no person's stop */
			os_atomic_set_bool(&sv.person_stop[1], false);
			sv.stop_pending_ns[1] = 0;
		}
		/* a person's stop: at once in memory; in the state file once CTD OBS is still running a while later (a
		 * quitting CTD OBS stops its stream too, and that is no person's) */
		if (os_atomic_exchange_bool(&sv.person_stop[i], false)) {
			sv_output_person(o, false);
			sv.stop_pending_ns[i] = now;
			blog(LOG_INFO,
			     "[CTD] supervised: the %s output was stopped by a person: not started again until "
			     "someone starts it",
			     name);
		}
		if (sv.stop_pending_ns[i] && now - sv.stop_pending_ns[i] >= PERSON_STOP_COMMIT_NS &&
		    !os_atomic_load_bool(&sv.quitting)) {
			sv.stop_pending_ns[i] = 0;
			save_paused();
		}
		const bool was_paused = o->paused;
		o->reconnecting = os_atomic_load_bool(&sv.reconnecting[i]);
		const enum sv_output_action action = sv_output_tick(o, active[i], now / 1000000ull);
		if (!active[i])
			os_atomic_set_bool(&sv.reconnecting[i], false);
		if (was_paused && !o->paused) {
			sv.stop_pending_ns[i] = 0;
			blog(LOG_INFO, "[CTD] supervised: the %s output was started by a person", name);
			save_paused();
		}
		pthread_mutex_unlock(&sv.mutex);
		if (action == SV_ACT_NONE)
			continue;
		if (action == SV_ACT_REASK) {
			*want_send = true; /* one Send stream for both outputs, in the worker loop (with its backoff) */
			continue;
		}
		if (action == SV_ACT_REASK_AND_START) {
			/* before every retry: Relay's ingest again (a null srtUrl leaves it unset, with the reason) */
			obs_data_t *response = obs_data_create();
			const bool answered = send_stream(response, true);
			obs_data_release(response);
			if (!answered) {
				*want_send = true;
				continue; /* no answer (Relay restarting): the next try after the backoff */
			}
			pthread_mutex_lock(&sv.mutex);
			const bool may = o->address && !o->paused && !o->active;
			pthread_mutex_unlock(&sv.mutex);
			if (!may)
				continue;
		}
		char error[192] = "";
		const bool asked = output_control(i, true, error, sizeof(error));
		pthread_mutex_lock(&sv.mutex);
		snprintf(sv.start_error[i], sizeof(sv.start_error[i]), "%s", asked ? "" : error);
		pthread_mutex_unlock(&sv.mutex);
		if (asked)
			blog(LOG_INFO, "[CTD] supervised: starting the %s output%s", name,
			     action == SV_ACT_REASK_AND_START ? " again" : "");
		else
			blog(LOG_WARNING, "[CTD] supervised: couldn't start the %s output: %s", name, error);
	}
}

static void *worker_thread(void *unused)
{
	(void)unused;
	os_set_thread_name("ctd-supervised");
	uint64_t connected_since = 0, next_send = 0, seen_addresses = 0;
	unsigned send_wait_s = SEND_RETRY_FIRST_S;
	bool want_send = true; /* at every start: the addresses may have changed since the last one */
	char last_error[256] = "";
	while (!os_atomic_load_bool(&sv.stopping)) {
		os_event_timedwait(sv.wake, want_send ? 250 : OUTPUT_TICK_MS);
		if (os_atomic_load_bool(&sv.stopping))
			break;
		if (!os_atomic_load_bool(&sv.loaded))
			continue;

		pthread_mutex_lock(&sv.mutex);
		const bool collection_pending = !sv.collection;
		const bool bind_pending = sv.placeholder_uuid != NULL;
		pthread_mutex_unlock(&sv.mutex);

		struct ms_snapshot s;
		ms_snapshot_get(&s);
		const bool connected = s.link == MS_CONNECTED && *s.profile_id;
		const uint64_t now = os_gettime_ns();
		if (!connected) {
			connected_since = 0;
		} else if (!connected_since) {
			connected_since = now;
		}
		/* Relay's events carry no address: a new event stream, guest.feeds.changed, system.reset or a change of the
		 * profile's status asks again; so does OBS reconnecting an output */
		if (s.addresses_seq != seen_addresses) {
			seen_addresses = s.addresses_seq;
			want_send = true;
		}
		if (os_atomic_exchange_bool(&sv.reask, false))
			want_send = true;

		/* a profile first-run just created: its output sizes, before any output starts */
		pthread_mutex_lock(&sv.mutex);
		const bool profile_pending = !sv.profile_setup;
		pthread_mutex_unlock(&sv.mutex);
		if (profile_pending)
			profile_setup();

		/* the outputs first, without waiting for the scene collection: a show may be waiting for them */
		if (connected && want_send && now >= next_send && !profile_pending) {
			obs_data_t *response = obs_data_create();
			if (send_stream(response, true)) {
				want_send = false;
				send_wait_s = SEND_RETRY_FIRST_S;
				last_error[0] = '\0';
			} else {
				const char *error = obs_data_get_string(response, "error");
				if (strcmp(error, last_error) != 0)
					blog(LOG_WARNING, "[CTD] supervised: Send stream: %s (trying again)", error);
				snprintf(last_error, sizeof(last_error), "%s", error);
				next_send = now + (uint64_t)send_wait_s * NS_PER_S;
				send_wait_s = send_wait_s * 2 > SEND_RETRY_MAX_S ? SEND_RETRY_MAX_S : send_wait_s * 2;
			}
			obs_data_release(response);
		}
		/* then each output started, kept going, or left stopped by a person (with an empty or minimal collection
		 * too: the outputs send whatever the canvas shows) */
		if (!profile_pending)
			outputs_tick(&want_send);
		pthread_mutex_lock(&sv.mutex);
		report_states();
		pthread_mutex_unlock(&sv.mutex);

		if (connected && collection_pending && (feeds_known(&s) || now - connected_since > FEEDS_WAIT_NS)) {
			build_collection(&s);
		} else if (connected && bind_pending && feeds_known(&s)) {
			bind_placeholder(&s);
		}
		ms_snapshot_free(&s);
	}
	return NULL;
}

static void frontend_event(enum obs_frontend_event event, void *unused)
{
	(void)unused;
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		/* what OBS draws with, once: a software renderer means a server without a GPU (/healthz, Relay's card) */
		obs_enter_graphics();
		const char *renderer = gs_get_renderer();
		char name[SV_RENDERER_NAME_MAX + 1];
		sv_renderer_name(renderer, name, sizeof(name));
		obs_leave_graphics();
		const bool software = sv_renderer_is_software(name);
		/* the vertical canvas's switch, before any Send stream or report: an off canvas is "off" from the start */
		const bool vertical_on = vertical_canvas_on();
		pthread_mutex_lock(&sv.mutex);
		snprintf(sv.renderer, sizeof(sv.renderer), "%s", name);
		sv.renderer_software = software;
		sv_output_set_off(&sv.outs[1], !vertical_on);
		pthread_mutex_unlock(&sv.mutex);
		if (!vertical_on)
			blog(LOG_INFO,
			     "[CTD] supervised: the vertical canvas is off: the vertical output is left to Relay");
		if (*name)
			blog(software ? LOG_WARNING : LOG_INFO, "[CTD] supervised: rendering with %s%s", name,
			     software ? ": software rendering (no GPU), every frame is drawn by the CPU" : "");
		os_atomic_set_bool(&sv.loaded, true);
		os_event_signal(sv.wake);
	} else if (event == OBS_FRONTEND_EVENT_EXIT) {
		os_atomic_set_bool(&sv.quitting, true);
		os_atomic_set_bool(&sv.stopping, true);
		os_event_signal(sv.wake);
	}
}

/* proc "void ctd_supervised_quitting()": CTD OBS is about to stop its outputs to quit (SIGTERM). Those stops are no
 * person's: the outputs start again at the next start. Any thread. */
static void proc_quitting(void *data, calldata_t *cd)
{
	(void)data;
	(void)cd;
	os_atomic_set_bool(&sv.quitting, true);
}

/* ---------------------------------------------------------------- API --- */

static const char *env_get(const char *name)
{
	return getenv(name);
}

void supervised_init(void)
{
	if (!ms_managed())
		return;
	sv.active = true;
	pthread_mutex_init(&sv.mutex, NULL);
	pthread_mutex_init(&sv.send_mutex, NULL);
	os_event_init(&sv.wake, OS_EVENT_TYPE_AUTO);
	load_markers();
	/* a person's stop: <CTD_OBS_DATA_DIR>/ctd-obs/supervised-state.json (else the plugin's settings folder) */
	if (sv_state_path(env_get, sv.state_file, sizeof(sv.state_file))) {
		char dir[1024];
		snprintf(dir, sizeof(dir), "%s", sv.state_file);
		char *slash = strrchr(dir, '/');
		if (slash) {
			*slash = '\0';
			os_mkdirs(dir);
		}
	} else {
		char *file = ctd_settings_path(STATE_FILE);
		snprintf(sv.state_file, sizeof(sv.state_file), "%s", file ? file : "");
		bfree(file);
	}
	bool paused[2] = {false, false};
	sv_state_read(sv.state_file, &paused[0], &paused[1]);
	for (int i = 0; i < 2; i++) {
		sv.outs[i].paused = sv.paused_saved[i] = paused[i];
		if (paused[i])
			blog(LOG_INFO, "[CTD] supervised: the %s output stays stopped (a person stopped it)",
			     output_names[i]);
	}
	blog(LOG_INFO,
	     "[CTD] supervised: first-run collection %s; the outputs' addresses are asked for at once, and the outputs "
	     "start by themselves",
	     sv.collection ? sv.collection : "pending");
	proc_handler_add(obs_get_proc_handler(), "void ctd_supervised_quitting()", proc_quitting, NULL);
	obs_frontend_add_event_callback(frontend_event, NULL);
	if (pthread_create(&sv.thread, NULL, worker_thread, NULL) == 0)
		sv.thread_running = true;
}

void supervised_shutdown(void)
{
	if (!sv.active)
		return;
	os_atomic_set_bool(&sv.quitting, true);
	os_atomic_set_bool(&sv.stopping, true);
	os_event_signal(sv.wake);
	if (sv.thread_running) {
		pthread_join(sv.thread, NULL);
		sv.thread_running = false;
	}
	obs_frontend_remove_event_callback(frontend_event, NULL);
	pthread_mutex_lock(&sv.send_mutex); /* a Send stream from obs-websocket or the dock finishes first */
	pthread_mutex_unlock(&sv.send_mutex);
	for (int i = 0; i < 2; i++)
		watch_disconnect(i);
	os_event_destroy(sv.wake);
	set_str(&sv.collection, NULL);
	set_str(&sv.profile_setup, NULL);
	set_str(&sv.send_result, NULL);
	set_str(&sv.placeholder_uuid, NULL);
	set_str(&sv.waiting_uuid, NULL);
	for (int i = 0; i < 2; i++)
		set_applied(i, NULL);
	sv.send_done = false;
	sv.active = false;
}

void supervised_ws_send_stream(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)param;
	/* "start": true is a person starting to send: their earlier stop is forgotten and the outputs start */
	const bool start = request && obs_data_get_bool(request, "start");
	if (!start || !sv.active) {
		supervised_send_stream(response);
		return;
	}
	person_starts();
	send_stream(response, true); /* an output already running is left as it is */
}

void supervised_ws_state(obs_data_t *request, obs_data_t *response, void *param)
{
	(void)request;
	(void)param;
	obs_data_set_bool(response, "supervised", sv.active);
	if (!sv.active)
		return;
	/* the canvas's switch as it is now (an atomic read, any thread), not as the last look at the outputs saw it:
	 * Relay Pro starts or stops its own vertical from this, so it follows a switch at once */
	const bool vertical_on = vertical_canvas_on();
	pthread_mutex_lock(&sv.mutex);
	obs_data_set_string(response, "collection", sv.collection ? sv.collection : "pending");
	obs_data_set_string(response, "sendStream",
			    sv.send_result ? sv.send_result : (sv.send_done ? "done" : "pending"));
	obs_data_set_bool(response, "sendStreamDone", sv.send_done);
	obs_data_set_bool(response, "waitingForCamera", sv.placeholder_uuid != NULL);
	if (*sv.renderer) { /* known once CTD OBS has loaded: both in the same answer */
		/* the vertical canvas's own switch (off: Relay makes the vertical; outputs.vertical.state "off") */
		obs_data_set_bool(response, "verticalCanvas", vertical_on);
		/* /healthz renderer / rendererName (Relay's card: "Software rendering (no GPU)") */
		obs_data_set_string(response, "renderer", sv.renderer_software ? "software" : "gpu");
		obs_data_set_string(response, "rendererName", sv.renderer);
	}
	obs_data_t *outputs = obs_data_create();
	for (int i = 0; i < 2; i++) {
		obs_data_t *o = obs_data_create();
		const char *reason;
		enum sv_out_state state = output_state(i, &reason);
		if (i == 1 && *sv.renderer && !vertical_on) {
			state = SV_OUT_OFF; /* switched off just now: the next look at the outputs catches up */
			reason = VERTICAL_OFF_REASON;
		} else if (i == 1 && vertical_on && state == SV_OUT_OFF) {
			state = SV_OUT_STARTING; /* switched on just now: set and started at the next look */
			reason = "";
		}
		obs_data_set_bool(o, "set", sv.out[i].known && sv.out[i].set);
		obs_data_set_string(o, "reason", reason);
		obs_data_set_string(o, "state", sv_out_state_name(state));
		obs_data_set_bool(o, "sending", state == SV_OUT_LIVE);
		obs_data_set_bool(o, "paused_by_user", state == SV_OUT_STOPPED);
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
		else
			dstr_catf(&line, " [%s]", sv_out_state_name(sv_output_state(&sv.outs[i])));
	}
	pthread_mutex_unlock(&sv.mutex);
	return line.array;
}
