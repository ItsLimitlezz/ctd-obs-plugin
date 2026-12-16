/*
 * Properties dialogs and file pickers over obs-websocket: see ws-props.h, and docs/api.md "Properties schema".
 *
 * Requests run on obs-websocket's thread, as obs-websocket's own GetInputPropertiesListPropertyItems and
 * PressInputPropertiesButton do: libobs's properties calls are safe there.
 */

#include "ws-props.h"
#include "props-json.h"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#define CTD_IS_DIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#else
#define CTD_IS_DIR(mode) S_ISDIR(mode)
#endif

/* props-json.h mirrors libobs's enums; a libobs that renumbers them must fail here, not at run time. Each side is
 * checked against the number (MSVC warns when two enum types are compared, even cast). */
#define CTD_SAME_ENUM(pj, obs, n) _Static_assert((pj) == (n) && (obs) == (n), #obs)
CTD_SAME_ENUM(PJ_COLOR_ALPHA, OBS_PROPERTY_COLOR_ALPHA, 13);
CTD_SAME_ENUM(PJ_GROUP, OBS_PROPERTY_GROUP, 12);
CTD_SAME_ENUM(PJ_FRAME_RATE, OBS_PROPERTY_FRAME_RATE, 11);
CTD_SAME_ENUM(PJ_BUTTON, OBS_PROPERTY_BUTTON, 8);
CTD_SAME_ENUM(PJ_FORMAT_BOOL, OBS_COMBO_FORMAT_BOOL, 4);
CTD_SAME_ENUM(PJ_COMBO_RADIO, OBS_COMBO_TYPE_RADIO, 3);
CTD_SAME_ENUM(PJ_PATH_DIRECTORY, OBS_PATH_DIRECTORY, 2);
CTD_SAME_ENUM(PJ_TEXT_INFO, OBS_TEXT_INFO, 3);
CTD_SAME_ENUM(PJ_INFO_ERROR, OBS_TEXT_INFO_ERROR, 2);
CTD_SAME_ENUM(PJ_NUMBER_SLIDER, OBS_NUMBER_SLIDER, 1);
CTD_SAME_ENUM(PJ_GROUP_CHECKABLE, OBS_GROUP_CHECKABLE, 2);
CTD_SAME_ENUM(PJ_BUTTON_URL, OBS_BUTTON_URL, 1);
CTD_SAME_ENUM(PJ_ELIST_FILES_AND_URLS, OBS_EDITABLE_LIST_TYPE_FILES_AND_URLS, 2);

#define DEFAULT_ROOTS "/config:/recordings:/media"
#define MAX_ENTRIES 2000
#define NAME_MAX_LEN 256

static void fail(obs_data_t *response, const char *error)
{
	obs_data_set_bool(response, "ok", false);
	obs_data_set_string(response, "error", error);
}

/* A required string field: present, not empty, not absurdly long */
static const char *field(obs_data_t *request, const char *name)
{
	const char *value = obs_data_get_string(request, name);
	return value && *value && strlen(value) < NAME_MAX_LEN ? value : NULL;
}

/* ------------------------------------------------------ libobs reader -- */

static void *r_first(void *ctx, void *props)
{
	UNUSED_PARAMETER(ctx);
	return obs_properties_first(props);
}

static void *r_next(void *ctx, void *prop)
{
	UNUSED_PARAMETER(ctx);
	obs_property_t *p = prop;
	return obs_property_next(&p) ? p : NULL;
}

static void r_info(void *ctx, void *prop, struct pj_prop *out)
{
	UNUSED_PARAMETER(ctx);
	obs_property_t *p = prop;
	out->type = (int)obs_property_get_type(p);
	out->name = obs_property_name(p);
	out->description = obs_property_description(p);
	out->long_description = obs_property_long_description(p);
	out->visible = obs_property_visible(p);
	out->enabled = obs_property_enabled(p);
	switch (obs_property_get_type(p)) {
	case OBS_PROPERTY_INT:
		out->min = obs_property_int_min(p);
		out->max = obs_property_int_max(p);
		out->step = obs_property_int_step(p);
		out->suffix = obs_property_int_suffix(p);
		out->number_type = (int)obs_property_int_type(p);
		break;
	case OBS_PROPERTY_FLOAT:
		out->min = obs_property_float_min(p);
		out->max = obs_property_float_max(p);
		out->step = obs_property_float_step(p);
		out->suffix = obs_property_float_suffix(p);
		out->number_type = (int)obs_property_float_type(p);
		break;
	case OBS_PROPERTY_TEXT:
		out->text_type = (int)obs_property_text_type(p);
		out->monospace = obs_property_text_monospace(p);
		out->info_type = (int)obs_property_text_info_type(p);
		out->word_wrap = obs_property_text_info_word_wrap(p);
		break;
	case OBS_PROPERTY_PATH:
		out->path_type = (int)obs_property_path_type(p);
		out->filter = obs_property_path_filter(p);
		out->default_path = obs_property_path_default_path(p);
		break;
	case OBS_PROPERTY_LIST:
		out->list_type = (int)obs_property_list_type(p);
		out->list_format = (int)obs_property_list_format(p);
		out->item_count = obs_property_list_item_count(p);
		break;
	case OBS_PROPERTY_BUTTON:
		out->button_type = (int)obs_property_button_type(p);
		out->url = obs_property_button_url(p);
		break;
	case OBS_PROPERTY_EDITABLE_LIST:
		out->elist_type = (int)obs_property_editable_list_type(p);
		out->filter = obs_property_editable_list_filter(p);
		out->default_path = obs_property_editable_list_default_path(p);
		break;
	case OBS_PROPERTY_FRAME_RATE:
		out->fr_option_count = obs_property_frame_rate_options_count(p);
		out->fr_range_count = obs_property_frame_rate_fps_ranges_count(p);
		break;
	case OBS_PROPERTY_GROUP:
		out->group_type = (int)obs_property_group_type(p);
		break;
	default:
		break;
	}
}

static void r_item(void *ctx, void *prop, size_t idx, struct pj_item *out)
{
	UNUSED_PARAMETER(ctx);
	obs_property_t *p = prop;
	out->name = obs_property_list_item_name(p, idx);
	out->disabled = obs_property_list_item_disabled(p, idx);
	switch (obs_property_list_format(p)) {
	case OBS_COMBO_FORMAT_INT:
		out->i = obs_property_list_item_int(p, idx);
		break;
	case OBS_COMBO_FORMAT_FLOAT:
		out->f = obs_property_list_item_float(p, idx);
		break;
	case OBS_COMBO_FORMAT_STRING:
		out->s = obs_property_list_item_string(p, idx);
		break;
	case OBS_COMBO_FORMAT_BOOL:
		out->b = obs_property_list_item_bool(p, idx);
		break;
	default:
		break;
	}
}

static void r_fr_option(void *ctx, void *prop, size_t idx, const char **name, const char **description)
{
	UNUSED_PARAMETER(ctx);
	*name = obs_property_frame_rate_option_name(prop, idx);
	*description = obs_property_frame_rate_option_description(prop, idx);
}

static void r_fr_range(void *ctx, void *prop, size_t idx, struct pj_fps *min, struct pj_fps *max)
{
	UNUSED_PARAMETER(ctx);
	const struct media_frames_per_second lo = obs_property_frame_rate_fps_range_min(prop, idx);
	const struct media_frames_per_second hi = obs_property_frame_rate_fps_range_max(prop, idx);
	min->num = lo.numerator;
	min->den = lo.denominator;
	max->num = hi.numerator;
	max->den = hi.denominator;
}

static void *r_group(void *ctx, void *prop)
{
	UNUSED_PARAMETER(ctx);
	return obs_property_group_content(prop);
}

static const struct pj_reader obs_reader = {r_first, r_next, r_info, r_item, r_fr_option, r_fr_range, r_group, NULL};

/* ------------------------------------------------------------ targets -- */

enum target_kind { T_INPUT, T_FILTER, T_TRANSITION, T_OUTPUT, T_ENCODER, T_SERVICE };
static const char *const target_names[] = {"input", "filter", "transition", "output", "encoder", "service"};

/* The object a request is about: one of the pointers (holding a reference), or only a kind (a new object) */
struct target {
	enum target_kind kind;
	obs_source_t *source;
	obs_output_t *output;
	obs_encoder_t *encoder;
	obs_service_t *service;
	bool frontend_service; /* the frontend's stream service: save it after a change */
	const char *type_id;   /* the object's kind, or the requested one */
	const char *name;
};

static void target_release(struct target *t)
{
	obs_source_release(t->source);
	obs_output_release(t->output);
	obs_encoder_release(t->encoder);
	obs_service_release(t->service);
	memset(t, 0, sizeof(*t));
}

static bool kind_exists(enum target_kind kind, const char *id)
{
	const char *each;
	bool (*enum_fn)(size_t, const char **) = NULL;
	switch (kind) {
	case T_INPUT:
		enum_fn = obs_enum_input_types;
		break;
	case T_FILTER:
		enum_fn = obs_enum_filter_types;
		break;
	case T_TRANSITION:
		enum_fn = obs_enum_transition_types;
		break;
	case T_OUTPUT:
		enum_fn = obs_enum_output_types;
		break;
	case T_ENCODER:
		enum_fn = obs_enum_encoder_types;
		break;
	case T_SERVICE:
		enum_fn = obs_enum_service_types;
		break;
	}
	for (size_t i = 0; enum_fn(i, &each); i++)
		if (strcmp(each, id) == 0)
			return true;
	return false;
}

static obs_source_t *find_transition(const char *name)
{
	struct obs_frontend_source_list list = {0};
	obs_frontend_get_transitions(&list);
	obs_source_t *found = NULL;
	for (size_t i = 0; i < list.sources.num && !found; i++)
		if (strcmp(obs_source_get_name(list.sources.array[i]), name) == 0)
			found = obs_source_get_ref(list.sources.array[i]);
	obs_frontend_source_list_free(&list);
	return found;
}

/* Fills t from the request's selector (docs/api.md). allow_kind: a kind alone will do (no object yet). */
static bool resolve(obs_data_t *request, struct target *t, bool allow_kind, obs_data_t *response)
{
	memset(t, 0, sizeof(*t));
	const char *target = obs_data_get_string(request, "target");
	size_t k = 0;
	while (k < sizeof(target_names) / sizeof(target_names[0]) && strcmp(target, target_names[k]) != 0)
		k++;
	if (k == sizeof(target_names) / sizeof(target_names[0])) {
		fail(response, "target is input, filter, transition, output, encoder or service");
		return false;
	}
	t->kind = (enum target_kind)k;
	const char *kind = field(request, "kind");
	const char *name = field(request, "name");
	const char *source_name = field(request, "sourceName");
	const char *filter_name = field(request, "filterName");
	const char *output_name = field(request, "outputName");

	const bool by_name = name || source_name || filter_name || output_name;
	if (!by_name && kind) {
		if (!allow_kind) {
			fail(response, "this request needs an existing object, not a kind");
			return false;
		}
		if (!kind_exists(t->kind, kind)) {
			fail(response, "no such kind");
			return false;
		}
		t->type_id = kind;
		return true;
	}

	switch (t->kind) {
	case T_INPUT:
		t->source = source_name ? obs_get_source_by_name(source_name) : NULL;
		if (t->source && obs_source_get_type(t->source) != OBS_SOURCE_TYPE_INPUT &&
		    obs_source_get_type(t->source) != OBS_SOURCE_TYPE_SCENE) {
			obs_source_release(t->source);
			t->source = NULL;
		}
		if (!t->source) {
			fail(response, source_name ? "no such input" : "input needs sourceName or kind");
			return false;
		}
		break;
	case T_FILTER: {
		obs_source_t *parent = source_name ? obs_get_source_by_name(source_name) : NULL;
		t->source = parent && filter_name ? obs_source_get_filter_by_name(parent, filter_name) : NULL;
		obs_source_release(parent);
		if (!t->source) {
			fail(response, source_name && filter_name ? "no such filter"
								  : "filter needs sourceName and filterName, or kind");
			return false;
		}
		break;
	}
	case T_TRANSITION:
		t->source = name ? find_transition(name) : NULL;
		if (!t->source) {
			fail(response, name ? "no such transition" : "transition needs name or kind");
			return false;
		}
		break;
	case T_OUTPUT:
		t->output = name ? obs_get_output_by_name(name) : NULL;
		if (!t->output) {
			fail(response, name ? "no such output" : "output needs name or kind");
			return false;
		}
		break;
	case T_ENCODER:
		if (name) {
			t->encoder = obs_get_encoder_by_name(name);
		} else if (output_name) {
			/* the output's video encoder, or with audioTrack (0-based) one of its audio encoders */
			obs_output_t *output = obs_get_output_by_name(output_name);
			if (output) {
				obs_encoder_t *e = NULL;
				if (obs_data_has_user_value(request, "audioTrack")) {
					const long long track = obs_data_get_int(request, "audioTrack");
					if (track >= 0 && track < MAX_OUTPUT_AUDIO_ENCODERS)
						e = obs_output_get_audio_encoder(output, (size_t)track);
				} else {
					e = obs_output_get_video_encoder(output);
				}
				t->encoder = obs_encoder_get_ref(e);
				obs_output_release(output);
			}
		}
		if (!t->encoder) {
			fail(response,
			     name || output_name ? "no such encoder" : "encoder needs name, outputName or kind");
			return false;
		}
		break;
	case T_SERVICE:
		if (name) {
			t->service = obs_get_service_by_name(name);
		} else {
			t->service = obs_service_get_ref(obs_frontend_get_streaming_service());
			t->frontend_service = true;
		}
		if (!t->service) {
			fail(response, "no such service");
			return false;
		}
		t->frontend_service = t->service == obs_frontend_get_streaming_service();
		break;
	}

	if (t->source) {
		t->type_id = obs_source_get_id(t->source);
		t->name = obs_source_get_name(t->source);
	} else if (t->output) {
		t->type_id = obs_output_get_id(t->output);
		t->name = obs_output_get_name(t->output);
	} else if (t->encoder) {
		t->type_id = obs_encoder_get_id(t->encoder);
		t->name = obs_encoder_get_name(t->encoder);
	} else if (t->service) {
		t->type_id = obs_service_get_id(t->service);
		t->name = obs_service_get_name(t->service);
	}
	return true;
}

static void *target_object(const struct target *t)
{
	if (t->source)
		return t->source;
	if (t->output)
		return t->output;
	if (t->encoder)
		return t->encoder;
	return t->service;
}

static obs_properties_t *target_properties(const struct target *t)
{
	if (t->source)
		return obs_source_properties(t->source);
	if (t->output)
		return obs_output_properties(t->output);
	if (t->encoder)
		return obs_encoder_properties(t->encoder);
	if (t->service)
		return obs_service_properties(t->service);
	switch (t->kind) {
	case T_INPUT:
	case T_FILTER:
	case T_TRANSITION:
		return obs_get_source_properties(t->type_id);
	case T_OUTPUT:
		return obs_get_output_properties(t->type_id);
	case T_ENCODER:
		return obs_get_encoder_properties(t->type_id);
	case T_SERVICE:
		return obs_get_service_properties(t->type_id);
	}
	return NULL;
}

/* The object's settings (a new reference), or for a kind its defaults with the request's settings over them */
static obs_data_t *target_settings(const struct target *t, obs_data_t *request)
{
	if (t->source)
		return obs_source_get_settings(t->source);
	if (t->output)
		return obs_output_get_settings(t->output);
	if (t->encoder)
		return obs_encoder_get_settings(t->encoder);
	if (t->service)
		return obs_service_get_settings(t->service);
	obs_data_t *settings = NULL;
	switch (t->kind) {
	case T_INPUT:
	case T_FILTER:
	case T_TRANSITION:
		settings = obs_get_source_defaults(t->type_id);
		break;
	case T_OUTPUT:
		settings = obs_output_defaults(t->type_id);
		break;
	case T_ENCODER:
		settings = obs_encoder_defaults(t->type_id);
		break;
	case T_SERVICE:
		settings = obs_service_defaults(t->type_id);
		break;
	}
	if (!settings)
		settings = obs_data_create();
	obs_data_t *overlay = request ? obs_data_get_obj(request, "settings") : NULL;
	if (overlay)
		obs_data_apply(settings, overlay);
	obs_data_release(overlay);
	return settings;
}

/* ------------------------------------------------------------ schema -- */

/* Names of path properties, at any depth (SetPropertiesSettings checks their values against the sandbox) */
static void collect_paths(obs_properties_t *props, struct pj_names *paths, int depth)
{
	if (!props || depth > 8)
		return;
	for (obs_property_t *p = obs_properties_first(props); p; p = obs_property_next(&p) ? p : NULL) {
		if (obs_property_get_type(p) == OBS_PROPERTY_PATH)
			pj_names_add(paths, obs_property_name(p));
		else if (obs_property_get_type(p) == OBS_PROPERTY_GROUP)
			collect_paths(obs_property_group_content(p), paths, depth + 1);
	}
}

/* Masks secret strings in settings, in place; lists every secret key in masked ([{name}]: obs_data arrays hold objects) */
static void mask_secrets(obs_data_t *settings, const struct pj_names *secrets, obs_data_array_t *masked)
{
	for (obs_data_item_t *item = obs_data_first(settings); item; obs_data_item_next(&item)) {
		const char *name = obs_data_item_get_name(item);
		if (obs_data_item_gettype(item) != OBS_DATA_STRING ||
		    !(pj_names_has(secrets, name) || pj_is_secret_name(name)))
			continue;
		if (masked) {
			obs_data_t *entry = obs_data_create();
			obs_data_set_string(entry, "name", name);
			obs_data_array_push_back(masked, entry);
			obs_data_release(entry);
		}
		const char *value = obs_data_item_get_string(item);
		if (value && *value)
			obs_data_item_set_string(&item, PJ_MASK);
	}
}

static const char *kind_display_name(enum target_kind kind, const char *id)
{
	const char *name = NULL;
	switch (kind) {
	case T_INPUT:
	case T_FILTER:
	case T_TRANSITION:
		name = obs_source_get_display_name(id);
		break;
	case T_OUTPUT:
		name = obs_output_get_display_name(id);
		break;
	case T_ENCODER:
		name = obs_encoder_get_display_name(id);
		break;
	case T_SERVICE:
		name = obs_service_get_display_name(id);
		break;
	}
	return name ? name : id;
}

/* Writes the schema fields of docs/api.md into response from props (already applied to settings) */
static void write_schema(obs_data_t *response, const struct target *t, obs_properties_t *props, obs_data_t *settings)
{
	struct pj_buf b = {0};
	struct pj_names secrets = {0};
	pj_raw(&b, "{\"properties\":");
	pj_write_properties(&b, &obs_reader, props, &secrets);
	pj_raw(&b, "}");
	obs_data_t *wrapped = b.oom ? NULL : obs_data_create_from_json(b.data);
	pj_buf_free(&b);
	obs_data_array_t *list = wrapped ? obs_data_get_array(wrapped, "properties") : NULL;
	if (!list) {
		obs_data_release(wrapped);
		fail(response, "couldn't describe the properties");
		return;
	}

	/* effective = defaults, then the user's values; the defaults come back as plain values */
	obs_data_t *defaults = obs_data_get_defaults(settings);
	obs_data_t *effective = obs_data_get_defaults(settings);
	obs_data_apply(effective, settings);
	obs_data_array_t *keys = obs_data_array_create();
	mask_secrets(effective, &secrets, keys);
	mask_secrets(defaults, &secrets, NULL);

	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "target", target_names[t->kind]);
	obs_data_set_string(response, "kind", t->type_id);
	obs_data_set_string(response, "displayName", kind_display_name(t->kind, t->type_id));
	if (t->name)
		obs_data_set_string(response, "name", t->name);
	obs_data_set_bool(response, "deferUpdate",
			  (obs_properties_get_flags(props) & OBS_PROPERTIES_DEFER_UPDATE) != 0);
	obs_data_set_array(response, "properties", list);
	obs_data_set_obj(response, "settings", effective);
	obs_data_set_obj(response, "defaults", defaults);
	obs_data_set_array(response, "maskedKeys", keys);

	obs_data_array_release(keys);
	obs_data_release(effective);
	obs_data_release(defaults);
	obs_data_array_release(list);
	obs_data_release(wrapped);
}

/* Builds the properties, applies the settings to them (modified-callbacks set visibility and items, as in OBS's
 * Properties window) and writes the schema */
static void respond_schema(obs_data_t *response, const struct target *t, obs_data_t *request)
{
	obs_properties_t *props = target_properties(t);
	if (!props) {
		fail(response, "this object has no properties");
		return;
	}
	obs_data_t *settings = target_settings(t, request);
	obs_properties_apply_settings(props, settings);
	write_schema(response, t, props, settings);
	obs_data_release(settings);
	obs_properties_destroy(props);
}

/* --------------------------------------------------------- path sandbox -- */

static size_t allowed_roots(char roots[][PJ_PATH_MAX])
{
	const char *env = getenv("CTD_ALLOWED_DIRS");
	char parsed[PJ_MAX_ROOTS][PJ_PATH_MAX];
	const size_t n = pj_parse_roots(env && *env ? env : DEFAULT_ROOTS, parsed, PJ_MAX_ROOTS);
	size_t count = 0;
	for (size_t i = 0; i < n; i++) {
		struct stat st;
		if (os_stat(parsed[i], &st) == 0 && CTD_IS_DIR(st.st_mode))
			memcpy(roots[count++], parsed[i], PJ_PATH_MAX);
	}
	return count;
}

static bool sandboxed(const char *in, char *out, char roots[][PJ_PATH_MAX], size_t n)
{
	return pj_sandboxed(in, out, PJ_PATH_MAX, roots, n);
}

static void write_roots(obs_data_t *response, char roots[][PJ_PATH_MAX], size_t n)
{
	obs_data_array_t *list = obs_data_array_create();
	for (size_t i = 0; i < n; i++) {
		obs_data_t *root = obs_data_create();
		const char *base = strrchr(roots[i], '/');
		obs_data_set_string(root, "name", base && base[1] ? base + 1 : roots[i]);
		obs_data_set_string(root, "path", roots[i]);
		obs_data_array_push_back(list, root);
		obs_data_release(root);
	}
	obs_data_set_array(response, "roots", list);
	obs_data_array_release(list);
}

/* ------------------------------------------------------ edit snapshots -- */

/* A Properties dialog's settings as they were when it opened (beginEdit), so Cancel can put them back exactly,
 * secrets included, which the page can't (it only ever sees them masked). Any thread: obs-websocket may run requests
 * on several. */
#define MAX_EDITS 32
#define EDIT_TTL_NS (30ULL * 60 * 1000000000ULL)

struct edit_snapshot {
	char id[24];
	struct dstr key; /* target, kind and name: a snapshot reverts only the object it was taken from */
	obs_data_t *settings;
	uint64_t at;
};

static struct edit_snapshot edits[MAX_EDITS];
static pthread_mutex_t edits_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t edit_counter;

static void target_key(const struct target *t, struct dstr *key)
{
	dstr_printf(key, "%s|%s|%s", target_names[t->kind], t->type_id ? t->type_id : "", t->name ? t->name : "");
	if (t->kind == T_FILTER && t->source) {
		obs_source_t *parent = obs_filter_get_parent(t->source);
		dstr_catf(key, "|%s", parent ? obs_source_get_name(parent) : "");
	}
}

static void edit_drop(struct edit_snapshot *e)
{
	obs_data_release(e->settings);
	dstr_free(&e->key);
	memset(e, 0, sizeof(*e));
}

/* Takes a snapshot of t's own settings; writes its id into id (24 bytes) */
static void edit_begin(const struct target *t, char *id)
{
	obs_data_t *live = target_settings(t, NULL);
	obs_data_t *copy = obs_data_create();
	obs_data_apply(copy, live);
	obs_data_release(live);
	const uint64_t now = os_gettime_ns();
	pthread_mutex_lock(&edits_mutex);
	struct edit_snapshot *slot = &edits[0];
	for (size_t i = 0; i < MAX_EDITS; i++) {
		if (edits[i].settings && now - edits[i].at > EDIT_TTL_NS)
			edit_drop(&edits[i]);
		if (!edits[i].settings) {
			slot = &edits[i];
			break;
		}
		if (edits[i].at < slot->at)
			slot = &edits[i]; /* all full: the oldest goes */
	}
	edit_drop(slot);
	snprintf(slot->id, sizeof(slot->id), "e%llx-%llx", (unsigned long long)++edit_counter,
		 (unsigned long long)(now & 0xffffff));
	target_key(t, &slot->key);
	slot->settings = copy;
	slot->at = now;
	snprintf(id, 24, "%s", slot->id);
	pthread_mutex_unlock(&edits_mutex);
}

/* The snapshot id took of t (a new reference), removing it; NULL if there is none for t */
static obs_data_t *edit_take(const struct target *t, const char *id)
{
	struct dstr key = {0};
	target_key(t, &key);
	obs_data_t *settings = NULL;
	pthread_mutex_lock(&edits_mutex);
	for (size_t i = 0; i < MAX_EDITS && !settings; i++) {
		if (edits[i].settings && strcmp(edits[i].id, id) == 0 && strcmp(edits[i].key.array, key.array) == 0) {
			settings = edits[i].settings;
			edits[i].settings = NULL;
			edit_drop(&edits[i]);
		}
	}
	pthread_mutex_unlock(&edits_mutex);
	dstr_free(&key);
	return settings;
}

static void edit_end(const char *id)
{
	pthread_mutex_lock(&edits_mutex);
	for (size_t i = 0; i < MAX_EDITS; i++)
		if (edits[i].settings && strcmp(edits[i].id, id) == 0)
			edit_drop(&edits[i]);
	pthread_mutex_unlock(&edits_mutex);
}

/* ------------------------------------------------------------ requests -- */

/* GetPropertiesSchema {target, sourceName?, filterName?, name?, outputName?, audioTrack?, kind?, settings?} */
static void get_properties_schema(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	struct target t;
	if (!resolve(request, &t, true, response))
		return;
	respond_schema(response, &t, request);
	if (obs_data_get_bool(request, "beginEdit") && target_object(&t) && obs_data_get_bool(response, "ok")) {
		char id[24];
		edit_begin(&t, id);
		obs_data_set_string(response, "editId", id);
	}
	char roots[PJ_MAX_ROOTS][PJ_PATH_MAX];
	write_roots(response, roots, allowed_roots(roots));
	target_release(&t);
}

/* Advanced output mode keeps its encoders' settings in the profile, as OBS's Settings window writes them; without
 * this a change would be lost at the next ResetOutputs or start. Returns the file written, or NULL. */
static const char *persist_encoder(obs_encoder_t *encoder)
{
	static const struct {
		const char *output, *file;
	} owners[] = {{"adv_stream", "streamEncoder.json"}, {"adv_file_output", "recordEncoder.json"}};
	const char *file = NULL;
	for (size_t i = 0; !file && i < sizeof(owners) / sizeof(owners[0]); i++) {
		obs_output_t *output = obs_get_output_by_name(owners[i].output);
		if (output && obs_output_get_video_encoder(output) == encoder)
			file = owners[i].file;
		obs_output_release(output);
	}
	char *dir = file ? obs_frontend_get_current_profile_path() : NULL;
	if (!dir)
		return NULL;
	struct dstr path = {0};
	dstr_printf(&path, "%s/%s", dir, file);
	obs_data_t *settings = obs_encoder_get_settings(encoder);
	const bool saved = obs_data_save_json_safe(settings, path.array, "tmp", "bak");
	obs_data_release(settings);
	dstr_free(&path);
	bfree(dir);
	return saved ? file : NULL;
}

static void update_target(const struct target *t, obs_data_t *changes)
{
	if (t->source)
		obs_source_update(t->source, changes);
	else if (t->output)
		obs_output_update(t->output, changes);
	else if (t->encoder)
		obs_encoder_update(t->encoder, changes);
	else if (t->service) {
		obs_service_update(t->service, changes);
		if (t->frontend_service)
			obs_frontend_save_streaming_service();
	}
}

/* SetPropertiesSettings {selector, settings, replace?, remove?, revertEdit?, endEdit?}: overlays settings (masked values left out), then the fresh schema */
static void set_properties_settings(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *revert_id = obs_data_get_string(request, "revertEdit");
	const char *end_id = obs_data_get_string(request, "endEdit");
	obs_data_t *incoming = obs_data_get_obj(request, "settings");
	if (!incoming && !*revert_id) {
		fail(response, "settings must be an object");
		return;
	}
	struct target t;
	if (!resolve(request, &t, false, response)) {
		obs_data_release(incoming);
		return;
	}
	if (*end_id)
		edit_end(end_id); /* OK: the dialog's snapshot isn't needed any more */
	if (*revert_id) {
		/* Cancel: back to the snapshot exactly (secrets too), as if nothing was edited */
		obs_data_t *snapshot = edit_take(&t, revert_id);
		obs_data_release(incoming);
		if (!snapshot) {
			fail(response, "no such edit for this object (it expires after 30 minutes)");
			target_release(&t);
			return;
		}
		obs_data_t *live = target_settings(&t, NULL);
		obs_data_clear(live);
		obs_data_release(live);
		update_target(&t, snapshot);
		obs_data_release(snapshot);
		if (t.encoder)
			persist_encoder(t.encoder);
		respond_schema(response, &t, NULL);
		obs_data_set_bool(response, "reverted", true);
		target_release(&t);
		return;
	}

	/* keys to drop back to their defaults: null values, and remove: [{name}] */
	struct pj_names removals = {0};
	for (obs_data_item_t *item = obs_data_first(incoming); item; obs_data_item_next(&item))
		if (obs_data_item_gettype(item) == OBS_DATA_NULL)
			pj_names_add(&removals, obs_data_item_get_name(item));
	obs_data_array_t *remove = obs_data_get_array(request, "remove");
	for (size_t i = 0; remove && i < obs_data_array_count(remove); i++) {
		obs_data_t *entry = obs_data_array_item(remove, i);
		pj_names_add(&removals, obs_data_get_string(entry, "name"));
		obs_data_release(entry);
	}
	obs_data_array_release(remove);
	const bool replace = obs_data_get_bool(request, "replace");

	/* a copy without the nulls and the masked values sent back unchanged */
	obs_data_t *changes = obs_data_create();
	obs_data_apply(changes, incoming);
	obs_data_release(incoming);
	struct pj_names unchanged = {0};
	for (obs_data_item_t *item = obs_data_first(changes); item; obs_data_item_next(&item))
		if (obs_data_item_gettype(item) == OBS_DATA_STRING &&
		    strcmp(obs_data_item_get_string(item), PJ_MASK) == 0)
			pj_names_add(&unchanged, obs_data_item_get_name(item));
	for (size_t i = 0; i < unchanged.count; i++)
		obs_data_erase(changes, unchanged.names[i]);
	for (size_t i = 0; i < removals.count; i++)
		obs_data_erase(changes, removals.names[i]);

	/* paths: inside the server's volumes, when it has any */
	char roots[PJ_MAX_ROOTS][PJ_PATH_MAX];
	const size_t root_count = allowed_roots(roots);
	if (root_count) {
		obs_properties_t *props = target_properties(&t);
		struct pj_names paths = {0};
		collect_paths(props, &paths, 0);
		obs_properties_destroy(props);
		for (size_t i = 0; i < paths.count; i++) {
			if (!obs_data_has_user_value(changes, paths.names[i]))
				continue;
			const char *value = obs_data_get_string(changes, paths.names[i]);
			char clean[PJ_PATH_MAX];
			if (*value && !sandboxed(value, clean, roots, root_count)) {
				struct dstr msg = {0};
				dstr_printf(&msg, "%s is outside the server's folders", paths.names[i]);
				fail(response, msg.array);
				dstr_free(&msg);
				obs_data_release(changes);
				target_release(&t);
				return;
			}
		}
	}

	/* the object's own settings: cleared for replace (keeping secrets sent back masked), keys removed */
	obs_data_t *live = target_settings(&t, NULL);
	if (replace) {
		for (size_t i = 0; i < unchanged.count; i++)
			if (obs_data_has_user_value(live, unchanged.names[i]))
				obs_data_set_string(changes, unchanged.names[i],
						    obs_data_get_string(live, unchanged.names[i]));
		obs_data_clear(live);
	}
	for (size_t i = 0; i < removals.count; i++)
		obs_data_unset_user_value(live, removals.names[i]);
	obs_data_release(live);

	update_target(&t, changes);
	obs_data_release(changes);
	const char *persisted = t.encoder ? persist_encoder(t.encoder) : NULL;
	respond_schema(response, &t, NULL);
	write_roots(response, roots, root_count);
	if (persisted)
		obs_data_set_string(response, "persisted", persisted);
	target_release(&t);
}

/* PressPropertiesButton {selector, property} */
static void press_properties_button(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = field(request, "property");
	if (!name) {
		fail(response, "property is required");
		return;
	}
	struct target t;
	if (!resolve(request, &t, false, response))
		return;
	obs_properties_t *props = target_properties(&t);
	obs_data_t *settings = target_settings(&t, NULL);
	obs_properties_apply_settings(props, settings); /* the button's state as the user saw it */
	obs_data_release(settings);
	obs_property_t *p = props ? obs_properties_get(props, name) : NULL;
	if (!p || obs_property_get_type(p) != OBS_PROPERTY_BUTTON) {
		fail(response, "no such button");
	} else if (!obs_property_enabled(p)) {
		fail(response, "that button is disabled");
	} else if (obs_property_button_type(p) == OBS_BUTTON_URL) {
		/* OBS opens these in the user's browser: so does the page */
		obs_data_set_bool(response, "ok", true);
		obs_data_set_string(response, "url", obs_property_button_url(p));
	} else {
		const bool refresh = obs_property_button_clicked(p, target_object(&t));
		obs_properties_destroy(props);
		props = NULL;
		respond_schema(response, &t, NULL);
		obs_data_set_bool(response, "refresh", refresh);
	}
	obs_properties_destroy(props);
	target_release(&t);
}

/* GetKinds {target, includeDeprecated?}: the kinds that can be created, with display names */
static void get_kinds(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *target = obs_data_get_string(request, "target");
	size_t k = 0;
	while (k < sizeof(target_names) / sizeof(target_names[0]) && strcmp(target, target_names[k]) != 0)
		k++;
	if (k == sizeof(target_names) / sizeof(target_names[0])) {
		fail(response, "target is input, filter, transition, output, encoder or service");
		return;
	}
	const bool deprecated_too = obs_data_get_bool(request, "includeDeprecated");
	obs_data_array_t *list = obs_data_array_create();
	const char *id;
	for (size_t i = 0;; i++) {
		bool more = false;
		switch ((enum target_kind)k) {
		case T_INPUT:
			more = obs_enum_input_types(i, &id);
			break;
		case T_FILTER:
			more = obs_enum_filter_types(i, &id);
			break;
		case T_TRANSITION:
			more = obs_enum_transition_types(i, &id);
			break;
		case T_OUTPUT:
			more = obs_enum_output_types(i, &id);
			break;
		case T_ENCODER:
			more = obs_enum_encoder_types(i, &id);
			break;
		case T_SERVICE:
			more = obs_enum_service_types(i, &id);
			break;
		}
		if (!more)
			break;
		bool deprecated = false;
		const char *display = NULL;
		obs_data_t *item = obs_data_create();
		if (k <= T_TRANSITION) {
			const uint32_t flags = obs_get_source_output_flags(id);
			if (flags & OBS_SOURCE_CAP_DISABLED) {
				obs_data_release(item);
				continue;
			}
			deprecated = (flags & OBS_SOURCE_DEPRECATED) != 0;
			display = obs_source_get_display_name(id);
			obs_data_set_bool(item, "video", (flags & OBS_SOURCE_VIDEO) != 0);
			obs_data_set_bool(item, "audio", (flags & OBS_SOURCE_AUDIO) != 0);
			obs_data_set_bool(item, "async", (flags & OBS_SOURCE_ASYNC) != 0);
		} else if (k == T_OUTPUT) {
			display = obs_output_get_display_name(id);
		} else if (k == T_ENCODER) {
			const uint32_t caps = obs_get_encoder_caps(id);
			if (caps & OBS_ENCODER_CAP_INTERNAL) {
				obs_data_release(item);
				continue;
			}
			deprecated = (caps & OBS_ENCODER_CAP_DEPRECATED) != 0;
			display = obs_encoder_get_display_name(id);
			obs_data_set_string(item, "codec", obs_get_encoder_codec(id));
			obs_data_set_string(item, "type",
					    obs_get_encoder_type(id) == OBS_ENCODER_AUDIO ? "audio" : "video");
		} else {
			display = obs_service_get_display_name(id);
		}
		if (deprecated && !deprecated_too) {
			obs_data_release(item);
			continue;
		}
		obs_data_set_string(item, "kind", id);
		obs_data_set_string(item, "displayName", display ? display : id);
		obs_data_set_bool(item, "deprecated", deprecated);
		obs_data_array_push_back(list, item);
		obs_data_release(item);
	}
	obs_data_set_bool(response, "ok", true);
	obs_data_set_array(response, "kinds", list);
	obs_data_array_release(list);
}

struct dir_entry {
	char name[256];
	bool dir;
	long long size, mtime;
};

static int compare_entries(const void *a, const void *b)
{
	const struct dir_entry *x = a, *y = b;
	if (x->dir != y->dir)
		return x->dir ? -1 : 1;
	return strcmp(x->name, y->name);
}

/* ListDirectory {path?, filter?, dirsOnly?}: a folder inside the server's volumes; no path lists the roots */
static void list_directory(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	char roots[PJ_MAX_ROOTS][PJ_PATH_MAX];
	const size_t root_count = allowed_roots(roots);
	write_roots(response, roots, root_count);
	const char *path = obs_data_get_string(request, "path");
	const char *filter = obs_data_get_string(request, "filter");
	const bool dirs_only = obs_data_get_bool(request, "dirsOnly");

	if (!*path) {
		obs_data_array_t *entries = obs_data_array_create();
		for (size_t i = 0; i < root_count; i++) {
			obs_data_t *e = obs_data_create();
			const char *base = strrchr(roots[i], '/');
			obs_data_set_string(e, "name", base && base[1] ? base + 1 : roots[i]);
			obs_data_set_string(e, "path", roots[i]);
			obs_data_set_bool(e, "dir", true);
			obs_data_array_push_back(entries, e);
			obs_data_release(e);
		}
		obs_data_set_bool(response, "ok", true);
		obs_data_set_string(response, "path", "");
		obs_data_set_array(response, "entries", entries);
		obs_data_array_release(entries);
		return;
	}
	if (strlen(path) >= PJ_PATH_MAX) {
		fail(response, "path is too long");
		return;
	}
	char clean[PJ_PATH_MAX];
	if (!root_count || !sandboxed(path, clean, roots, root_count)) {
		fail(response, "that folder is outside the server's folders");
		return;
	}
	struct stat st;
	if (os_stat(clean, &st) != 0 || !CTD_IS_DIR(st.st_mode)) {
		fail(response, "no such folder");
		return;
	}
	os_dir_t *dir = os_opendir(clean);
	if (!dir) {
		fail(response, "couldn't open that folder");
		return;
	}
	struct dir_entry *items = bzalloc(sizeof(*items) * MAX_ENTRIES);
	size_t count = 0;
	bool truncated = false;
	struct dstr full = {0};
	for (struct os_dirent *ent; (ent = os_readdir(dir));) {
		if (ent->d_name[0] == '.')
			continue; /* ".", "..", hidden files */
		if (count == MAX_ENTRIES) {
			truncated = true;
			break;
		}
		dstr_printf(&full, "%s/%s", strcmp(clean, "/") == 0 ? "" : clean, ent->d_name);
		char inside[PJ_PATH_MAX];
		if (full.len >= PJ_PATH_MAX || !sandboxed(full.array, inside, roots, root_count))
			continue; /* a symlink out of the volumes */
		struct stat est;
		if (os_stat(full.array, &est) != 0)
			continue;
		struct dir_entry *e = &items[count];
		e->dir = CTD_IS_DIR(est.st_mode);
		if ((dirs_only && !e->dir) || (!e->dir && !pj_filter_match(filter, ent->d_name)))
			continue;
		snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
		e->size = e->dir ? 0 : (long long)est.st_size;
		e->mtime = (long long)est.st_mtime;
		count++;
	}
	os_closedir(dir);
	qsort(items, count, sizeof(*items), compare_entries);

	obs_data_array_t *entries = obs_data_array_create();
	for (size_t i = 0; i < count; i++) {
		obs_data_t *e = obs_data_create();
		dstr_printf(&full, "%s/%s", strcmp(clean, "/") == 0 ? "" : clean, items[i].name);
		obs_data_set_string(e, "name", items[i].name);
		obs_data_set_string(e, "path", full.array);
		obs_data_set_bool(e, "dir", items[i].dir);
		obs_data_set_int(e, "size", items[i].size);
		obs_data_set_int(e, "mtime", items[i].mtime);
		obs_data_array_push_back(entries, e);
		obs_data_release(e);
	}
	dstr_free(&full);
	bfree(items);

	/* the parent, unless this is a root */
	bool at_root = false;
	for (size_t i = 0; i < root_count; i++)
		at_root = at_root || strcmp(clean, roots[i]) == 0;
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "path", clean);
	if (!at_root) {
		char parent[PJ_PATH_MAX];
		snprintf(parent, sizeof(parent), "%s", clean);
		char *slash = strrchr(parent, '/');
		if (slash && slash != parent)
			*slash = '\0';
		obs_data_set_string(response, "parent", parent);
	}
	obs_data_set_array(response, "entries", entries);
	obs_data_set_bool(response, "truncated", truncated);
	obs_data_array_release(entries);
}

/* RevealStreamKey {name?}: the one way to read a stream key (the frontend's service without a name) */
static void reveal_stream_key(obs_data_t *request, obs_data_t *response, void *param)
{
	UNUSED_PARAMETER(param);
	const char *name = obs_data_get_string(request, "name");
	if (strlen(name) >= NAME_MAX_LEN) {
		fail(response, "name is too long");
		return;
	}
	obs_service_t *service = *name ? obs_get_service_by_name(name)
				       : obs_service_get_ref(obs_frontend_get_streaming_service());
	if (!service) {
		fail(response, "no such service");
		return;
	}
	const char *key = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_STREAM_KEY);
	if (!key || !*key)
		key = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN);
	obs_data_set_bool(response, "ok", true);
	obs_data_set_string(response, "key", key ? key : "");
	blog(LOG_INFO, "[CTD] obs-websocket: the stream key of '%s' was revealed to a client",
	     obs_service_get_name(service));
	obs_service_release(service);
}

/* ---------------------------------------------------------------- API -- */

bool ws_props_register(bool (*reg)(const char *type, ws_props_request_fn fn))
{
	return reg("GetPropertiesSchema", get_properties_schema) &&
	       reg("SetPropertiesSettings", set_properties_settings) &&
	       reg("PressPropertiesButton", press_properties_button) && reg("GetKinds", get_kinds) &&
	       reg("ListDirectory", list_directory) && reg("RevealStreamKey", reveal_stream_key);
}

void ws_props_shutdown(void)
{
	pthread_mutex_lock(&edits_mutex);
	for (size_t i = 0; i < MAX_EDITS; i++)
		edit_drop(&edits[i]);
	pthread_mutex_unlock(&edits_mutex);
}
