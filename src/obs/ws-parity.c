/* The rest of OBS that obs-websocket 5 can't reach: see ws-parity.h, and docs/api.md "More of OBS (CTD OBS Web)". */

#include "ws-parity.h"
#include "ws-vendor.h"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <string.h>

#define NAME_MAX_LEN 256
#define LOG_MAX_BYTES (1024 * 1024)

static void fail(obs_data_t *response, const char *error)
{
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", error);
}

static const char *field(obs_data_t *request, const char *name)
{
	const char *value = obs_data_get_string(request, name);
	return value && *value && strlen(value) < NAME_MAX_LEN ? value : NULL;
}

/* index of value in names, or -1 */
static int lookup(const char *value, const char *const *names, int count)
{
	for (int i = 0; value && i < count; i++)
		if (strcmp(value, names[i]) == 0)
			return i;
	return -1;
}
#define LOOKUP(value, names) lookup(value, names, (int)(sizeof(names) / sizeof(names[0])))
#define NAME_OF(idx, names) ((idx) >= 0 && (size_t)(idx) < sizeof(names) / sizeof(names[0]) ? names[idx] : "unknown")

static bool outputs_busy(void)
{
	return obs_frontend_streaming_active() || obs_frontend_recording_active() ||
	       obs_frontend_replay_buffer_active() || obs_frontend_virtualcam_active();
}

/* ------------------------------------------------- CTD OBS frontend hooks -- */

/* CTD OBS lists its frontend hooks in one proc, ctd_frontend_hooks(out string names), names comma separated, so a
 * client can see what works without calling anything that changes OBS. */
static bool has_hook(const char *hook)
{
	calldata_t cd = {0};
	bool found = false;
	if (proc_handler_call(obs_get_proc_handler(), "ctd_frontend_hooks", &cd)) {
		const char *names = calldata_string(&cd, "names");
		const size_t n = strlen(hook);
		for (const char *p = names; p && *p;) {
			const char *end = strchr(p, ',');
			const size_t len = end ? (size_t)(end - p) : strlen(p);
			found = found || (len == n && strncmp(p, hook, n) == 0);
			p = end ? end + 1 : p + len;
		}
	}
	calldata_free(&cd);
	return found;
}

/* Calls a hook on OBS's UI thread; its calldata has "success" and "error" out. Answers the response. */
struct hook_call {
	const char *name;
	calldata_t *cd;
	bool called;
};

static void hook_task(void *param)
{
	struct hook_call *call = param;
	call->called = proc_handler_call(obs_get_proc_handler(), call->name, call->cd);
}

static bool call_hook(const char *name, calldata_t *cd, obs_data_t *response)
{
	struct hook_call call = {name, cd, false};
	obs_queue_task(OBS_TASK_UI, hook_task, &call, true);
	if (!call.called) {
		fail(response, "this CTD OBS can't do that yet (it needs a CTD OBS frontend hook)");
		return false;
	}
	if (!calldata_bool(cd, "success")) {
		const char *error = calldata_string(cd, "error");
		fail(response, error && *error ? error : "CTD OBS refused");
		return false;
	}
	obs_data_set_bool(response, "ok", true);
	return true;
}

/* -------------------------------------------------------- capabilities -- */

static const char *const hooks[] = {
	"ctd_scene_collection_rename", "ctd_scene_collection_remove", "ctd_reset_outputs",     "ctd_scene_set_index",
	"ctd_transition_add",          "ctd_transition_remove",       "ctd_transition_rename",
};
static const char *const hook_keys[] = {
	"sceneCollectionRename", "sceneCollectionRemove", "resetOutputs",     "sceneReorder",
	"transitionAdd",         "transitionRemove",      "transitionRename",
};

/* GetCapabilities: the "ctd" requests this plugin registered, and which CTD OBS frontend hooks exist */
static void get_capabilities(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(request);
	UNUSED_PARAMETER(param);
	obs_data_array_t *list = obs_data_array_create();
	const char *name;
	for (size_t i = 0; (name = ws_vendor_request_name(i)); i++) {
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "name", name);
		obs_data_array_push_back(list, item);
		obs_data_release(item);
	}
	obs_data_t *found = obs_data_create();
	for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++)
		obs_data_set_bool(found, hook_keys[i], has_hook(hooks[i]));
	obs_data_set_bool(response, "ok", true);
	obs_data_set_array(response, "requests", list);
	obs_data_set_obj(response, "hooks", found);
	obs_data_release(found);
	obs_data_array_release(list);
}

/* ---------------------------------------------------------------- mono -- */

static obs_source_t *audio_input(obs_data_t *request, obs_data_t *response)
{
	const char *name = field(request, "inputName");
	obs_source_t *source = name ? obs_get_source_by_name(name) : NULL;
	if (source && (obs_source_get_type(source) != OBS_SOURCE_TYPE_INPUT ||
		       !(obs_source_get_output_flags(source) & OBS_SOURCE_AUDIO))) {
		obs_source_release(source);
		fail(response, "that input has no audio");
		return NULL;
	}
	if (!source)
		fail(response, name ? "no such input" : "inputName is required");
	return source;
}

/* GetInputMono {inputName} */
static void get_input_mono(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	obs_source_t *source = audio_input(request, response);
	if (!source)
		return;
	obs_data_set_bool(response, "ok", true);
	obs_data_set_bool(response, "mono", (obs_source_get_flags(source) & OBS_SOURCE_FLAG_FORCE_MONO) != 0);
	obs_source_release(source);
}

/* SetInputMono {inputName, mono}: emits InputMonoChanged {inputName, mono} when it changes */
static void set_input_mono(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	if (!obs_data_has_user_value(request, "mono")) {
		fail(response, "mono is required");
		return;
	}
	obs_source_t *source = audio_input(request, response);
	if (!source)
		return;
	const bool mono = obs_data_get_bool(request, "mono");
	const uint32_t flags = obs_source_get_flags(source);
	const uint32_t want = mono ? (flags | OBS_SOURCE_FLAG_FORCE_MONO)
				   : (flags & ~(uint32_t)OBS_SOURCE_FLAG_FORCE_MONO);
	if (want != flags) {
		obs_source_set_flags(source, want);
		obs_data_t *event = obs_data_create();
		obs_data_set_string(event, "inputName", obs_source_get_name(source));
		obs_data_set_bool(event, "mono", mono);
		ws_vendor_emit("InputMonoChanged", event);
		obs_data_release(event);
	}
	obs_data_set_bool(response, "ok", true);
	obs_source_release(source);
}

/* ---------------------------------------------------------- source caps -- */

static const char *const source_types[] = {"input", "filter", "transition", "scene"};

/* GetSourceCaps {sourceName} */
static void get_source_caps(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = field(request, "sourceName");
	obs_source_t *source = name ? obs_get_source_by_name(name) : NULL;
	if (!source) {
		fail(response, name ? "no such source" : "sourceName is required");
		return;
	}
	const uint32_t flags = obs_source_get_output_flags(source);
	const char *kind = obs_source_get_id(source);
	const char *display = obs_source_get_display_name(kind);
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "kind", kind);
	obs_data_set_string(response, "displayName", display ? display : kind);
	obs_data_set_string(response, "type", NAME_OF((int)obs_source_get_type(source), source_types));
	obs_data_set_bool(response, "video", (flags & OBS_SOURCE_VIDEO) != 0);
	obs_data_set_bool(response, "audio", (flags & OBS_SOURCE_AUDIO) != 0);
	obs_data_set_bool(response, "async", (flags & OBS_SOURCE_ASYNC) != 0);
	obs_data_set_bool(response, "composite", (flags & OBS_SOURCE_COMPOSITE) != 0);
	obs_data_set_bool(response, "interactive", (flags & OBS_SOURCE_INTERACTION) != 0);
	obs_data_set_bool(response, "deprecated", (flags & OBS_SOURCE_DEPRECATED) != 0);
	obs_data_set_bool(response, "hasProperties", obs_source_configurable(source));
	obs_data_set_bool(response, "mono", (obs_source_get_flags(source) & OBS_SOURCE_FLAG_FORCE_MONO) != 0);
	obs_source_release(source);
}

/* --------------------------------------------------- scene item options -- */

/* The scene (or group) and item a request names; both hold references. */
static bool scene_item(obs_data_t *request, obs_data_t *response, obs_source_t **scene_source, obs_sceneitem_t **item)
{
	*scene_source = NULL;
	*item = NULL;
	const char *scene_name = field(request, "sceneName");
	if (!scene_name || !obs_data_has_user_value(request, "sceneItemId")) {
		fail(response, "sceneName and sceneItemId are required");
		return false;
	}
	obs_source_t *source = obs_get_source_by_name(scene_name);
	obs_scene_t *scene = source ? obs_group_or_scene_from_source(source) : NULL;
	if (!scene) {
		obs_source_release(source);
		fail(response, "no such scene or group");
		return false;
	}
	obs_sceneitem_t *found = obs_scene_find_sceneitem_by_id(scene, obs_data_get_int(request, "sceneItemId"));
	if (!found) {
		obs_source_release(source);
		fail(response, "no such scene item");
		return false;
	}
	obs_sceneitem_addref(found);
	*scene_source = source;
	*item = found;
	return true;
}

static const char *const scale_filters[] = {"disable", "point", "bicubic", "bilinear", "lanczos", "area"};
static const char *const blending_methods[] = {"default", "srgb_off"};

static void write_item_transition(obs_data_t *response, const char *key, obs_sceneitem_t *item, bool show)
{
	obs_data_t *t = obs_data_create();
	obs_source_t *transition = obs_sceneitem_get_transition(item, show);
	obs_data_set_int(t, "duration", obs_sceneitem_get_transition_duration(item, show));
	if (transition) {
		obs_data_set_string(t, "kind", obs_source_get_id(transition));
		obs_data_t *settings = obs_source_get_settings(transition);
		obs_data_set_obj(t, "settings", settings);
		obs_data_release(settings);
	} else {
		obs_data_set_string(t, "kind", "");
	}
	obs_data_set_obj(response, key, t);
	obs_data_release(t);
}

static void write_item_options(obs_data_t *response, obs_sceneitem_t *item)
{
	write_item_transition(response, "showTransition", item, true);
	write_item_transition(response, "hideTransition", item, false);
	obs_data_set_string(response, "scaleFilter", NAME_OF((int)obs_sceneitem_get_scale_filter(item), scale_filters));
	obs_data_set_string(response, "blendingMethod",
			    NAME_OF((int)obs_sceneitem_get_blending_method(item), blending_methods));
	obs_data_t *priv = obs_sceneitem_get_private_settings(item);
	obs_data_t *tag = obs_data_create();
	obs_data_set_int(tag, "preset", obs_data_get_int(priv, "color-preset"));
	obs_data_set_string(tag, "color", obs_data_get_string(priv, "color"));
	obs_data_set_obj(response, "colorTag", tag);
	obs_data_release(tag);
	obs_data_release(priv);
}

/* GetSceneItemOptions {sceneName, sceneItemId} */
static void get_scene_item_options(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	obs_source_t *scene;
	obs_sceneitem_t *item;
	if (!scene_item(request, response, &scene, &item))
		return;
	obs_data_set_bool(response, "ok", true);
	write_item_options(response, item);
	obs_sceneitem_release(item);
	obs_source_release(scene);
}

static bool add_item_options(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	UNUSED_PARAMETER(scene);
	obs_data_t *entry = obs_data_create();
	obs_data_set_int(entry, "sceneItemId", obs_sceneitem_get_id(item));
	obs_data_set_string(entry, "sourceName", obs_source_get_name(obs_sceneitem_get_source(item)));
	write_item_options(entry, item);
	obs_data_array_push_back(param, entry);
	obs_data_release(entry);
	return true;
}

/* GetSceneItemOptionsList {sceneName}: GetSceneItemOptions for every item of a scene or group, in one call */
static void get_scene_item_options_list(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = field(request, "sceneName");
	obs_source_t *source = name ? obs_get_source_by_name(name) : NULL;
	obs_scene_t *scene = source ? obs_group_or_scene_from_source(source) : NULL;
	if (!scene) {
		fail(response, name ? "no such scene or group" : "sceneName is required");
	} else {
		obs_data_array_t *list = obs_data_array_create();
		obs_scene_enum_items(scene, add_item_options, list);
		obs_data_set_bool(response, "ok", true);
		obs_data_set_array(response, "items", list);
		obs_data_array_release(list);
	}
	obs_source_release(source);
}

/* Checks an item transition change ({kind?, duration?, settings?}); NULL if fine */
static const char *check_item_transition(obs_data_t *t)
{
	if (!t)
		return NULL;
	if (obs_data_has_user_value(t, "kind")) {
		const char *kind = obs_data_get_string(t, "kind");
		const char *each;
		bool known = !*kind; /* "" removes it */
		for (size_t i = 0; !known && obs_enum_transition_types(i, &each); i++)
			known = strcmp(each, kind) == 0;
		if (!known)
			return "no such transition kind";
	}
	if (obs_data_has_user_value(t, "duration")) {
		const long long ms = obs_data_get_int(t, "duration");
		if (ms < 0 || ms > 60000)
			return "a transition duration is 0 to 60000 ms";
	}
	return NULL;
}

static void apply_item_transition(obs_sceneitem_t *item, bool show, obs_data_t *t)
{
	if (!t)
		return;
	if (obs_data_has_user_value(t, "kind")) {
		const char *kind = obs_data_get_string(t, "kind");
		if (!*kind) {
			obs_sceneitem_set_transition(item, show, NULL);
		} else {
			obs_data_t *settings = obs_data_get_obj(t, "settings");
			obs_source_t *transition =
				obs_source_create_private(kind, show ? "Show Transition" : "Hide Transition", settings);
			obs_sceneitem_set_transition(item, show, transition);
			obs_source_release(transition);
			obs_data_release(settings);
		}
	} else if (obs_data_has_user_value(t, "settings")) {
		obs_source_t *transition = obs_sceneitem_get_transition(item, show);
		obs_data_t *settings = obs_data_get_obj(t, "settings");
		if (transition && settings)
			obs_source_update(transition, settings);
		obs_data_release(settings);
	}
	if (obs_data_has_user_value(t, "duration"))
		obs_sceneitem_set_transition_duration(item, show, (uint32_t)obs_data_get_int(t, "duration"));
}

/* SetSceneItemOptions {sceneName, sceneItemId, showTransition?, hideTransition?, scaleFilter?, blendingMethod?,
 * colorTag?}: only the fields given change; all are checked before any is applied */
static void set_scene_item_options(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	obs_source_t *scene;
	obs_sceneitem_t *item;
	if (!scene_item(request, response, &scene, &item))
		return;
	obs_data_t *show = obs_data_get_obj(request, "showTransition");
	obs_data_t *hide = obs_data_get_obj(request, "hideTransition");
	obs_data_t *tag = obs_data_get_obj(request, "colorTag");
	const bool has_filter = obs_data_has_user_value(request, "scaleFilter");
	const bool has_method = obs_data_has_user_value(request, "blendingMethod");
	const int filter = LOOKUP(obs_data_get_string(request, "scaleFilter"), scale_filters);
	const int method = LOOKUP(obs_data_get_string(request, "blendingMethod"), blending_methods);
	const long long preset = tag ? obs_data_get_int(tag, "preset") : 0;
	const char *color = tag ? obs_data_get_string(tag, "color") : "";

	const char *problem = check_item_transition(show);
	if (!problem)
		problem = check_item_transition(hide);
	if (!problem && has_filter && filter < 0)
		problem = "scaleFilter is disable, point, bicubic, bilinear, lanczos or area";
	if (!problem && has_method && method < 0)
		problem = "blendingMethod is default or srgb_off";
	if (!problem && tag && (preset < 0 || preset > 9))
		problem = "colorTag.preset is 0 (none), 1 (custom colour) or 2 to 9 (OBS's colours)";
	if (!problem && tag && preset == 1) {
		/* "#rrggbb", as OBS's Custom Color writes it */
		bool hex = strlen(color) == 7 && color[0] == '#';
		for (int i = 1; hex && i < 7; i++)
			hex = strchr("0123456789abcdefABCDEF", color[i]) != NULL;
		if (!hex)
			problem = "colorTag.color is \"#rrggbb\" with preset 1";
	}

	if (problem) {
		fail(response, problem);
	} else {
		apply_item_transition(item, true, show);
		apply_item_transition(item, false, hide);
		if (has_filter)
			obs_sceneitem_set_scale_filter(item, (enum obs_scale_type)filter);
		if (has_method)
			obs_sceneitem_set_blending_method(item, (enum obs_blending_method)method);
		if (tag) {
			obs_data_t *priv = obs_sceneitem_get_private_settings(item);
			obs_data_set_int(priv, "color-preset", preset);
			if (preset == 1)
				obs_data_set_string(priv, "color", color);
			else
				obs_data_erase(priv, "color");
			obs_data_release(priv);
		}
		obs_data_set_bool(response, "ok", true);
		write_item_options(response, item);
	}
	obs_data_release(show);
	obs_data_release(hide);
	obs_data_release(tag);
	obs_sceneitem_release(item);
	obs_source_release(scene);
}

/* --------------------------------------------------------- deinterlace -- */

static const char *const deinterlace_modes[] = {"disable", "discard",   "retro", "blend",   "blend_2x",
						"linear",  "linear_2x", "yadif", "yadif_2x"};
static const char *const field_orders[] = {"top", "bottom"};

static obs_source_t *async_video_source(obs_data_t *request, obs_data_t *response)
{
	const char *name = field(request, "sourceName");
	obs_source_t *source = name ? obs_get_source_by_name(name) : NULL;
	if (!source) {
		fail(response, name ? "no such source" : "sourceName is required");
		return NULL;
	}
	if ((obs_source_get_output_flags(source) & OBS_SOURCE_ASYNC_VIDEO) != OBS_SOURCE_ASYNC_VIDEO) {
		obs_source_release(source);
		fail(response, "only media and capture-device sources can be deinterlaced");
		return NULL;
	}
	return source;
}

/* GetSourceDeinterlace {sourceName} */
static void get_source_deinterlace(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	obs_source_t *source = async_video_source(request, response);
	if (!source)
		return;
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "mode", NAME_OF((int)obs_source_get_deinterlace_mode(source), deinterlace_modes));
	obs_data_set_string(response, "fieldOrder",
			    NAME_OF((int)obs_source_get_deinterlace_field_order(source), field_orders));
	obs_source_release(source);
}

/* SetSourceDeinterlace {sourceName, mode?, fieldOrder?} */
static void set_source_deinterlace(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const bool has_mode = obs_data_has_user_value(request, "mode");
	const bool has_order = obs_data_has_user_value(request, "fieldOrder");
	const int mode = LOOKUP(obs_data_get_string(request, "mode"), deinterlace_modes);
	const int order = LOOKUP(obs_data_get_string(request, "fieldOrder"), field_orders);
	if ((has_mode && mode < 0) || (has_order && order < 0) || (!has_mode && !has_order)) {
		fail(response,
		     "mode is disable, discard, retro, blend, blend_2x, linear, linear_2x, yadif or yadif_2x; "
		     "fieldOrder is top or bottom");
		return;
	}
	obs_source_t *source = async_video_source(request, response);
	if (!source)
		return;
	if (has_mode)
		obs_source_set_deinterlace_mode(source, (enum obs_deinterlace_mode)mode);
	if (has_order)
		obs_source_set_deinterlace_field_order(source, (enum obs_deinterlace_field_order)order);
	obs_source_release(source);
	get_source_deinterlace(request, response, NULL);
}

/* -------------------------------------------------------------- groups -- */

#define MAX_GROUP_ITEMS 256

/* CreateGroup {sceneName, groupName, sceneItemIds?: [{sceneItemId}]}: the items move into a new group, in place; no
 * items makes an empty group */
static void create_group(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *scene_name = field(request, "sceneName");
	const char *group_name = field(request, "groupName");
	obs_data_array_t *ids = obs_data_get_array(request, "sceneItemIds");
	const size_t count = ids ? obs_data_array_count(ids) : 0;
	if (!scene_name || !group_name || count > MAX_GROUP_ITEMS) {
		obs_data_array_release(ids);
		fail(response, "sceneName and groupName are required; sceneItemIds is [{sceneItemId}], up to 256 (none "
			       "makes an empty group)");
		return;
	}
	obs_source_t *taken = obs_get_source_by_name(group_name);
	obs_source_t *source = obs_get_source_by_name(scene_name);
	obs_scene_t *scene = source ? obs_scene_from_source(source) : NULL; /* not inside a group: OBS can't nest */
	obs_sceneitem_t **items = bzalloc(sizeof(*items) * (count ? count : 1));
	const char *problem = taken ? "a source with that name already exists" : !scene ? "no such scene" : NULL;
	for (size_t i = 0; !problem && i < count; i++) {
		obs_data_t *entry = obs_data_array_item(ids, i);
		obs_sceneitem_t *item = obs_scene_find_sceneitem_by_id(scene, obs_data_get_int(entry, "sceneItemId"));
		obs_data_release(entry);
		if (!item)
			problem = "no such scene item in that scene";
		else if (obs_sceneitem_is_group(item))
			problem = "a group can't go inside a group";
		for (size_t j = 0; !problem && j < i; j++)
			if (items[j] == item)
				problem = "a scene item is listed twice";
		items[i] = item;
	}
	if (problem) {
		fail(response, problem);
	} else {
		obs_sceneitem_t *group = count ? obs_scene_insert_group(scene, group_name, items, count)
					       : obs_scene_add_group2(scene, group_name, true);
		if (group) {
			obs_data_set_bool(response, "ok", true);
			obs_data_set_int(response, "sceneItemId", obs_sceneitem_get_id(group));
		} else {
			fail(response, "couldn't create the group");
		}
	}
	bfree(items);
	obs_source_release(source);
	obs_source_release(taken);
	obs_data_array_release(ids);
}

/* UngroupSceneItem {sceneName, sceneItemId}: the group's items go back into the scene and the group goes */
static void ungroup_scene_item(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	obs_source_t *scene;
	obs_sceneitem_t *item;
	if (!scene_item(request, response, &scene, &item))
		return;
	if (!obs_sceneitem_is_group(item)) {
		fail(response, "that scene item isn't a group");
	} else {
		obs_sceneitem_group_ungroup(item);
		obs_data_set_bool(response, "ok", true);
	}
	obs_sceneitem_release(item);
	obs_source_release(scene);
}

/* ------------------------------------------------------- missing files -- */

static bool add_missing(void *param, obs_source_t *source)
{
	obs_missing_files_t *files = obs_source_get_missing_files(source);
	const size_t count = files ? obs_missing_files_count(files) : 0;
	for (size_t i = 0; i < count; i++) {
		obs_missing_file_t *file = obs_missing_files_get_file(files, (int)i);
		obs_data_t *item = obs_data_create();
		obs_data_set_string(item, "sourceName", obs_source_get_name(source));
		obs_data_set_string(item, "kind", obs_source_get_id(source));
		obs_data_set_string(item, "path", obs_missing_file_get_path(file));
		obs_data_array_push_back(param, item);
		obs_data_release(item);
	}
	obs_missing_files_destroy(files);
	return true;
}

/* GetMissingFiles: files the current scene collection's sources point at that aren't there (OBS's Missing Files).
 * Fix one with SetPropertiesSettings on that source. */
static void get_missing_files(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(request);
	UNUSED_PARAMETER(param);
	obs_data_array_t *list = obs_data_array_create();
	obs_enum_all_sources(add_missing, list);
	obs_data_set_bool(response, "ok", true);
	obs_data_set_array(response, "files", list);
	obs_data_array_release(list);
}

/* ---------------------------------------------------------------- log -- */

/* The secrets a log must not show: the stream service's key, password, token and passphrase, and obs-websocket's
 * password */
static void collect_secrets(struct dstr *secrets, size_t *count, size_t max)
{
	obs_service_t *service = obs_frontend_get_streaming_service();
	const uint32_t infos[] = {OBS_SERVICE_CONNECT_INFO_STREAM_KEY, OBS_SERVICE_CONNECT_INFO_PASSWORD,
				  OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN, OBS_SERVICE_CONNECT_INFO_ENCRYPT_PASSPHRASE};
	for (size_t i = 0; service && i < sizeof(infos) / sizeof(infos[0]) && *count < max; i++) {
		const char *secret = obs_service_get_connect_info(service, infos[i]);
		if (secret && strlen(secret) >= 4)
			dstr_copy(&secrets[(*count)++], secret);
	}
	config_t *configs[] = {obs_frontend_get_user_config(), obs_frontend_get_app_config()};
	for (size_t i = 0; i < sizeof(configs) / sizeof(configs[0]) && *count < max; i++) {
		const char *secret = configs[i] ? config_get_string(configs[i], "OBSWebSocket", "ServerPassword")
						: NULL;
		if (secret && strlen(secret) >= 4)
			dstr_copy(&secrets[(*count)++], secret);
	}
}

/* GetCurrentLog {maxBytes?}: the end of the newest log file in OBS's logs folder, with secrets replaced */
static void get_current_log(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	long long max_bytes = obs_data_has_user_value(request, "maxBytes") ? obs_data_get_int(request, "maxBytes")
									   : 256 * 1024;
	if (max_bytes < 1024 || max_bytes > LOG_MAX_BYTES) {
		fail(response, "maxBytes is 1024 to 1048576");
		return;
	}
	/* .../obs-studio/basic/profiles/<profile> -> .../obs-studio/logs */
	struct dstr dir = {0}, newest = {0}, path = {0};
	char *profile = obs_frontend_get_current_profile_path();
	dstr_copy(&dir, profile ? profile : "");
	bfree(profile);
	dstr_replace(&dir, "\\", "/");
	for (int up = 0; up < 3; up++) {
		const char *slash = strrchr(dir.array ? dir.array : "", '/');
		if (slash)
			dstr_resize(&dir, (size_t)(slash - dir.array));
	}
	dstr_cat(&dir, "/logs");
	os_dir_t *d = dir.len ? os_opendir(dir.array) : NULL;
	for (struct os_dirent *ent; d && (ent = os_readdir(d));) {
		const size_t n = strlen(ent->d_name);
		/* OBS names logs "YYYY-MM-DD HH-MM-SS.txt": the greatest name is the newest */
		if (!ent->directory && n > 4 && strcmp(ent->d_name + n - 4, ".txt") == 0 &&
		    (!newest.len || strcmp(ent->d_name, newest.array) > 0))
			dstr_copy(&newest, ent->d_name);
	}
	if (d)
		os_closedir(d);
	char *text = NULL;
	if (newest.len) {
		dstr_printf(&path, "%s/%s", dir.array, newest.array);
		text = os_quick_read_utf8_file(path.array);
	}
	if (!text) {
		fail(response, "no log file");
	} else {
		struct dstr out = {0};
		const size_t len = strlen(text);
		const bool truncated = len > (size_t)max_bytes;
		const char *start = text + (truncated ? len - (size_t)max_bytes : 0);
		if (truncated) {
			const char *nl = strchr(start, '\n'); /* from a whole line */
			if (nl)
				start = nl + 1;
		}
		dstr_copy(&out, start);
		struct dstr secrets[8] = {0};
		size_t count = 0;
		collect_secrets(secrets, &count, 8);
		for (size_t i = 0; i < count; i++) {
			dstr_replace(&out, secrets[i].array, "[redacted]");
			dstr_free(&secrets[i]);
		}
		obs_data_set_bool(response, "ok", true);
		obs_data_set_string(response, "fileName", newest.array);
		obs_data_set_string(response, "text", out.array ? out.array : "");
		obs_data_set_bool(response, "truncated", truncated);
		dstr_free(&out);
		bfree(text);
	}
	dstr_free(&path);
	dstr_free(&newest);
	dstr_free(&dir);
}

/* ------------------------------------------------------- global config -- */

enum cfg_type { CFG_BOOL, CFG_DOUBLE };
struct cfg_entry {
	const char *name;
	enum cfg_type type;
	double min, max;
	bool restart; /* OBS reads it only at start or when its Settings window applies */
};

/* Settings ▸ General's user.ini values a web page may change, all in [BasicWindow] */
static const struct cfg_entry allowed[] = {
	{"WarnBeforeStartingStream", CFG_BOOL, 0, 0, false},
	{"WarnBeforeStoppingStream", CFG_BOOL, 0, 0, false},
	{"WarnBeforeStoppingRecord", CFG_BOOL, 0, 0, false},
	{"RecordWhenStreaming", CFG_BOOL, 0, 0, false},
	{"KeepRecordingWhenStreamStops", CFG_BOOL, 0, 0, false},
	{"TransitionOnDoubleClick", CFG_BOOL, 0, 0, true},
	{"SwapScenesMode", CFG_BOOL, 0, 0, true},
	{"SceneDuplicationMode", CFG_BOOL, 0, 0, true},
	{"EditPropertiesMode", CFG_BOOL, 0, 0, true},
	{"StudioPortraitLayout", CFG_BOOL, 0, 0, true},
	{"SnappingEnabled", CFG_BOOL, 0, 0, false},
	{"ScreenSnapping", CFG_BOOL, 0, 0, false},
	{"SourceSnapping", CFG_BOOL, 0, 0, false},
	{"CenterSnapping", CFG_BOOL, 0, 0, false},
	{"SnapDistance", CFG_DOUBLE, 1, 100, false},
	{"OverflowHidden", CFG_BOOL, 0, 0, false},
};
#define CFG_SECTION "BasicWindow"

static const struct cfg_entry *find_cfg(const char *section, const char *name)
{
	if (strcmp(section, CFG_SECTION) != 0)
		return NULL;
	for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
		if (strcmp(allowed[i].name, name) == 0)
			return &allowed[i];
	return NULL;
}

static obs_data_t *cfg_item(config_t *cfg, const struct cfg_entry *e)
{
	obs_data_t *item = obs_data_create();
	obs_data_set_string(item, "section", CFG_SECTION);
	obs_data_set_string(item, "name", e->name);
	if (e->type == CFG_BOOL)
		obs_data_set_bool(item, "value", config_get_bool(cfg, CFG_SECTION, e->name));
	else
		obs_data_set_double(item, "value", config_get_double(cfg, CFG_SECTION, e->name));
	obs_data_set_bool(item, "restartNeeded", e->restart);
	return item;
}

struct cfg_call {
	obs_data_t *request, *response;
	bool write;
};

static void cfg_task(void *param)
{
	struct cfg_call *call = param;
	config_t *cfg = obs_frontend_get_user_config();
	if (!cfg) {
		fail(call->response, "OBS's user settings aren't available");
		return;
	}
	obs_data_array_t *items = obs_data_get_array(call->request, "items");
	const size_t count = items ? obs_data_array_count(items) : 0;
	if (call->write && count == 0) {
		obs_data_array_release(items);
		fail(call->response, "items ([{section, name, value}]) is required");
		return;
	}
	/* check every item before changing any */
	for (size_t i = 0; i < count; i++) {
		obs_data_t *it = obs_data_array_item(items, i);
		const struct cfg_entry *e =
			find_cfg(obs_data_get_string(it, "section"), obs_data_get_string(it, "name"));
		const char *problem = !e ? "that setting isn't one a client may read or change" : NULL;
		if (!problem && call->write) {
			obs_data_item_t *v = obs_data_item_byname(it, "value");
			const enum obs_data_type type = obs_data_item_gettype(v);
			const double d = obs_data_get_double(it, "value");
			if (e->type == CFG_BOOL && type != OBS_DATA_BOOLEAN)
				problem = "that setting's value is true or false";
			else if (e->type == CFG_DOUBLE && (type != OBS_DATA_NUMBER || d < e->min || d > e->max))
				problem = "that setting's value is a number in its range";
			obs_data_item_release(&v);
		}
		obs_data_release(it);
		if (problem) {
			obs_data_array_release(items);
			fail(call->response, problem);
			return;
		}
	}
	obs_data_array_t *out = obs_data_array_create();
	if (count == 0) {
		for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
			obs_data_t *item = cfg_item(cfg, &allowed[i]);
			obs_data_array_push_back(out, item);
			obs_data_release(item);
		}
	}
	for (size_t i = 0; i < count; i++) {
		obs_data_t *it = obs_data_array_item(items, i);
		const struct cfg_entry *e =
			find_cfg(obs_data_get_string(it, "section"), obs_data_get_string(it, "name"));
		if (call->write) {
			if (e->type == CFG_BOOL)
				config_set_bool(cfg, CFG_SECTION, e->name, obs_data_get_bool(it, "value"));
			else
				config_set_double(cfg, CFG_SECTION, e->name, obs_data_get_double(it, "value"));
		}
		obs_data_t *item = cfg_item(cfg, e);
		obs_data_array_push_back(out, item);
		obs_data_release(item);
		obs_data_release(it);
	}
	if (call->write)
		config_save_safe(cfg, "tmp", NULL);
	obs_data_set_bool(call->response, "ok", true);
	obs_data_set_array(call->response, "items", out);
	obs_data_array_release(out);
	obs_data_array_release(items);
}

/* GetGlobalConfig {items?: [{section, name}]}: the allowlisted user.ini values (all of them without items) */
static void get_global_config(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	struct cfg_call call = {request, response, false};
	obs_queue_task(OBS_TASK_UI, cfg_task, &call, true);
}

/* SetGlobalConfig {items: [{section, name, value}]} */
static void set_global_config(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	struct cfg_call call = {request, response, true};
	obs_queue_task(OBS_TASK_UI, cfg_task, &call, true);
}

/* ------------------------------------------------- through CTD OBS hooks -- */

/* ResetOutputs: OBS rebuilds its outputs from the profile, as after its Settings window (refused while live) */
static void reset_outputs(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(request);
	UNUSED_PARAMETER(param);
	if (outputs_busy()) {
		fail(response, "stop streaming, recording, the replay buffer and the virtual camera first");
		return;
	}
	calldata_t cd = {0};
	call_hook("ctd_reset_outputs", &cd, response);
	calldata_free(&cd);
}

/* SetSceneIndex {sceneName, index}: moves a scene in OBS's scene list (0 is the top) */
static void set_scene_index(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = field(request, "sceneName");
	const long long index = obs_data_get_int(request, "index");
	obs_source_t *source = name ? obs_get_source_by_name(name) : NULL;
	const bool is_scene = source && obs_scene_from_source(source) != NULL;
	obs_source_release(source);
	if (!is_scene || !obs_data_has_user_value(request, "index") || index < 0 || index > 100000) {
		fail(response, !name       ? "sceneName and index are required"
			       : !is_scene ? "no such scene"
					   : "index is 0 or more");
		return;
	}
	calldata_t cd = {0};
	calldata_set_string(&cd, "name", name);
	calldata_set_int(&cd, "index", index);
	call_hook("ctd_scene_set_index", &cd, response);
	calldata_free(&cd);
}

static bool transition_exists(const char *name)
{
	struct obs_frontend_source_list list = {0};
	obs_frontend_get_transitions(&list);
	bool found = false;
	for (size_t i = 0; i < list.sources.num && !found; i++)
		found = strcmp(obs_source_get_name(list.sources.array[i]), name) == 0;
	obs_frontend_source_list_free(&list);
	return found;
}

/* AddTransition {kind, name, settings?}: adds a transition to OBS's list (Scene Transitions ▸ +) */
static void add_transition(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *kind = field(request, "kind");
	const char *name = field(request, "name");
	const char *each;
	bool known = false;
	for (size_t i = 0; kind && !known && obs_enum_transition_types(i, &each); i++)
		known = strcmp(each, kind) == 0;
	if (!kind || !name || !known) {
		fail(response, kind && name ? "no such transition kind" : "kind and name are required");
		return;
	}
	if (transition_exists(name)) {
		fail(response, "a transition with that name already exists");
		return;
	}
	obs_data_t *settings = obs_data_get_obj(request, "settings");
	calldata_t cd = {0};
	calldata_set_string(&cd, "kind", kind);
	calldata_set_string(&cd, "name", name);
	calldata_set_string(&cd, "settings", settings ? obs_data_get_json(settings) : "{}");
	call_hook("ctd_transition_add", &cd, response);
	calldata_free(&cd);
	obs_data_release(settings);
}

/* RemoveTransition {name} */
static void remove_transition(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = field(request, "name");
	if (!name || !transition_exists(name)) {
		fail(response, name ? "no such transition" : "name is required");
		return;
	}
	calldata_t cd = {0};
	calldata_set_string(&cd, "name", name);
	call_hook("ctd_transition_remove", &cd, response);
	calldata_free(&cd);
}

/* RenameTransition {name, newName} */
static void rename_transition(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = field(request, "name");
	const char *new_name = field(request, "newName");
	if (!name || !new_name) {
		fail(response, "name and newName are required");
	} else if (!transition_exists(name)) {
		fail(response, "no such transition");
	} else if (transition_exists(new_name)) {
		fail(response, "a transition with that name already exists");
	} else {
		calldata_t cd = {0};
		calldata_set_string(&cd, "name", name);
		calldata_set_string(&cd, "new_name", new_name);
		call_hook("ctd_transition_rename", &cd, response);
		calldata_free(&cd);
	}
}

/* ---------------------------------------------------------------- API -- */

bool ws_parity_register(bool (*reg)(const char *type, ws_parity_request_fn fn))
{
	return reg("GetCapabilities", get_capabilities) && reg("GetInputMono", get_input_mono) &&
	       reg("SetInputMono", set_input_mono) && reg("GetSourceCaps", get_source_caps) &&
	       reg("GetSceneItemOptions", get_scene_item_options) &&
	       reg("GetSceneItemOptionsList", get_scene_item_options_list) &&
	       reg("SetSceneItemOptions", set_scene_item_options) &&
	       reg("GetSourceDeinterlace", get_source_deinterlace) &&
	       reg("SetSourceDeinterlace", set_source_deinterlace) && reg("CreateGroup", create_group) &&
	       reg("UngroupSceneItem", ungroup_scene_item) && reg("GetMissingFiles", get_missing_files) &&
	       reg("GetCurrentLog", get_current_log) && reg("GetGlobalConfig", get_global_config) &&
	       reg("SetGlobalConfig", set_global_config) && reg("ResetOutputs", reset_outputs) &&
	       reg("SetSceneIndex", set_scene_index) && reg("AddTransition", add_transition) &&
	       reg("RemoveTransition", remove_transition) && reg("RenameTransition", rename_transition);
}
