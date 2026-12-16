/*
 * Properties schema as JSON, for CTD OBS Web (vendor request GetPropertiesSchema, src/obs/ws-props.h).
 *
 * obs-websocket 5 hands out a source's settings but not the Properties UI that describes them, so a web page cannot
 * build OBS's Properties dialogs on its own. This file turns an obs_properties_t tree into JSON. It is pure C with no
 * libobs: the tree is read through struct pj_reader (ws-props.c forwards it to obs_property_*), so the serialiser is
 * unit-tested with fake properties (test/props-schema).
 *
 * Also here, for the same reason: the path sandbox (ListDirectory and path properties stay inside the server's
 * volumes) and file-dialog filter matching.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------- JSON -- */

/* A growing JSON text. Out of memory sets oom and stops writing; pj_buf_free is always safe. */
struct pj_buf {
	char *data;
	size_t len, cap;
	bool oom;
};

void pj_buf_free(struct pj_buf *b);
void pj_raw(struct pj_buf *b, const char *text);
void pj_str(struct pj_buf *b, const char *s);                /* a JSON string, escaped; NULL writes "" */
void pj_key(struct pj_buf *b, bool *first, const char *key); /* `,"key":` (no comma for the first member) */
void pj_kv_str(struct pj_buf *b, bool *first, const char *key, const char *value);
void pj_kv_int(struct pj_buf *b, bool *first, const char *key, long long value);
void pj_kv_num(struct pj_buf *b, bool *first, const char *key, double value); /* NaN and infinities write null */
void pj_kv_bool(struct pj_buf *b, bool *first, const char *key, bool value);

/* ------------------------------------------------------- properties -- */

/* The same values as libobs's enums (ws-props.c checks that at compile time) */
enum pj_type {
	PJ_INVALID,
	PJ_BOOL,
	PJ_INT,
	PJ_FLOAT,
	PJ_TEXT,
	PJ_PATH,
	PJ_LIST,
	PJ_COLOR,
	PJ_BUTTON,
	PJ_FONT,
	PJ_EDITABLE_LIST,
	PJ_FRAME_RATE,
	PJ_GROUP,
	PJ_COLOR_ALPHA,
};
enum pj_combo_format { PJ_FORMAT_INVALID, PJ_FORMAT_INT, PJ_FORMAT_FLOAT, PJ_FORMAT_STRING, PJ_FORMAT_BOOL };
enum pj_combo_type { PJ_COMBO_INVALID, PJ_COMBO_EDITABLE, PJ_COMBO_LIST, PJ_COMBO_RADIO };
enum pj_editable_list_type { PJ_ELIST_STRINGS, PJ_ELIST_FILES, PJ_ELIST_FILES_AND_URLS };
enum pj_path_type { PJ_PATH_FILE, PJ_PATH_FILE_SAVE, PJ_PATH_DIRECTORY };
enum pj_text_type { PJ_TEXT_DEFAULT, PJ_TEXT_PASSWORD, PJ_TEXT_MULTILINE, PJ_TEXT_INFO };
enum pj_text_info_type { PJ_INFO_NORMAL, PJ_INFO_WARNING, PJ_INFO_ERROR };
enum pj_number_type { PJ_NUMBER_SCROLLER, PJ_NUMBER_SLIDER };
enum pj_group_type { PJ_GROUP_INVALID, PJ_GROUP_NORMAL, PJ_GROUP_CHECKABLE };
enum pj_button_type { PJ_BUTTON_DEFAULT, PJ_BUTTON_URL };

/* One property, flattened. Only the fields of its type are read; strings may be NULL. */
struct pj_prop {
	int type; /* enum pj_type */
	const char *name, *description, *long_description;
	bool visible, enabled;
	/* int and float */
	double min, max, step;
	const char *suffix;
	int number_type;
	/* text */
	int text_type, info_type;
	bool monospace, word_wrap;
	/* path, and editable list (filter, default_path) */
	int path_type;
	const char *filter, *default_path;
	/* list */
	int list_type, list_format;
	size_t item_count;
	/* button */
	int button_type;
	const char *url;
	/* editable list */
	int elist_type;
	/* frame rate */
	size_t fr_option_count, fr_range_count;
	/* group */
	int group_type;
};

struct pj_item {
	const char *name;
	long long i;
	double f;
	const char *s;
	bool b;
	bool disabled;
};

struct pj_fps {
	unsigned num, den;
};

/* How the serialiser walks a properties tree; props and prop are opaque. */
struct pj_reader {
	void *(*first)(void *ctx, void *props); /* NULL: empty */
	void *(*next)(void *ctx, void *prop);   /* NULL: last */
	void (*info)(void *ctx, void *prop, struct pj_prop *out);
	void (*item)(void *ctx, void *prop, size_t idx, struct pj_item *out);
	void (*fr_option)(void *ctx, void *prop, size_t idx, const char **name, const char **description);
	void (*fr_range)(void *ctx, void *prop, size_t idx, struct pj_fps *min, struct pj_fps *max);
	void *(*group_content)(void *ctx, void *prop);
	void *ctx;
};

/* Names of settings whose values are secrets (password text properties, at any depth) */
#define PJ_MAX_SECRETS 32
#define PJ_NAME_MAX 128
struct pj_names {
	char names[PJ_MAX_SECRETS][PJ_NAME_MAX];
	size_t count;
};

/* The string a masked secret reads as ("••••••••"). Sent back unchanged, it means "leave as it is". */
#define PJ_MASK "\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2\xe2\x80\xa2"

/* Writes props as a JSON array of Property objects (docs/api.md, "Properties schema"). Adds the name of every password
 * text property to secrets (may be NULL). Groups nest at most 8 deep; deeper ones are written with no children. */
void pj_write_properties(struct pj_buf *b, const struct pj_reader *r, void *props, struct pj_names *secrets);

void pj_names_add(struct pj_names *n, const char *name);
bool pj_names_has(const struct pj_names *n, const char *name);

/* Settings whose values are secrets whatever their property says: stream keys, passwords, tokens and SRT passphrases */
bool pj_is_secret_name(const char *name);

/* ------------------------------------------------------- path sandbox -- */

#define PJ_PATH_MAX 1024

/* Lexically cleans an absolute path into out: '\' becomes '/', repeated '/' and '.' parts go, a trailing '/' goes.
 * Refuses (false) a relative path, any ".." part, control characters, and a result longer than out_size. */
bool pj_path_clean(const char *in, char *out, size_t out_size);

/* path (cleaned) is root or inside it; both are cleaned paths. "/media2" is not inside "/media". */
bool pj_path_within(const char *path, const char *root);

/* Parses a colon or semicolon separated list of roots (CTD_ALLOWED_DIRS) into cleaned paths; returns how many fit. */
#define PJ_MAX_ROOTS 8
size_t pj_parse_roots(const char *list, char roots[][PJ_PATH_MAX], size_t max_roots);

/* in is inside one of roots (cleaned, existing folders), also once every symlink resolves; out (out_size bytes) gets
 * the cleaned path. A path that doesn't exist yet (a file to save) is judged by its folder, which must exist. */
bool pj_sandboxed(const char *in, char *out, size_t out_size, char roots[][PJ_PATH_MAX], size_t n);

/* A file dialog filter: Qt style ("Media (*.mp4 *.ts);;All Files (*.*)") or bare patterns ("*.png *.jpg"). Matches
 * name case-insensitively against its "*.ext" patterns; an empty or NULL filter, "*" or "*.*" matches everything. */
bool pj_filter_match(const char *filter, const char *name);

#ifdef __cplusplus
}
#endif
