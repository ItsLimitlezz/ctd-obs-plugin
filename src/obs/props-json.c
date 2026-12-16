/* Properties schema as JSON, path sandbox and filter matching: see props-json.h. Pure C, no libobs. */

#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* realpath */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE /* _XOPEN_SOURCE alone hides mkdtemp and friends on macOS */
#endif

#include "props-json.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- JSON -- */

void pj_buf_free(struct pj_buf *b)
{
	free(b->data);
	b->data = NULL;
	b->len = b->cap = 0;
}

static void put(struct pj_buf *b, const char *s, size_t n)
{
	if (b->oom)
		return;
	if (b->len + n + 1 > b->cap) {
		size_t cap = b->cap ? b->cap : 256;
		while (cap < b->len + n + 1)
			cap *= 2;
		char *data = realloc(b->data, cap);
		if (!data) {
			b->oom = true;
			return;
		}
		b->data = data;
		b->cap = cap;
	}
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

void pj_raw(struct pj_buf *b, const char *text)
{
	put(b, text, strlen(text));
}

void pj_str(struct pj_buf *b, const char *s)
{
	put(b, "\"", 1);
	for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
		char esc[8];
		switch (*p) {
		case '"':
			put(b, "\\\"", 2);
			break;
		case '\\':
			put(b, "\\\\", 2);
			break;
		case '\n':
			put(b, "\\n", 2);
			break;
		case '\r':
			put(b, "\\r", 2);
			break;
		case '\t':
			put(b, "\\t", 2);
			break;
		default:
			if (*p < 0x20) {
				snprintf(esc, sizeof(esc), "\\u%04x", *p);
				put(b, esc, 6);
			} else {
				put(b, (const char *)p, 1); /* UTF-8 passes through */
			}
		}
	}
	put(b, "\"", 1);
}

void pj_key(struct pj_buf *b, bool *first, const char *key)
{
	if (!*first)
		put(b, ",", 1);
	*first = false;
	pj_str(b, key);
	put(b, ":", 1);
}

void pj_kv_str(struct pj_buf *b, bool *first, const char *key, const char *value)
{
	pj_key(b, first, key);
	pj_str(b, value);
}

void pj_kv_int(struct pj_buf *b, bool *first, const char *key, long long value)
{
	char num[32];
	snprintf(num, sizeof(num), "%lld", value);
	pj_key(b, first, key);
	pj_raw(b, num);
}

static void write_num(struct pj_buf *b, double value)
{
	if (isnan(value) || isinf(value)) {
		pj_raw(b, "null");
		return;
	}
	char num[40];
	snprintf(num, sizeof(num), "%.17g", value);
	/* a locale with a decimal comma would break JSON */
	for (char *c = num; *c; c++)
		if (*c == ',')
			*c = '.';
	pj_raw(b, num);
}

void pj_kv_num(struct pj_buf *b, bool *first, const char *key, double value)
{
	pj_key(b, first, key);
	write_num(b, value);
}

void pj_kv_bool(struct pj_buf *b, bool *first, const char *key, bool value)
{
	pj_key(b, first, key);
	pj_raw(b, value ? "true" : "false");
}

/* ------------------------------------------------------- properties -- */

void pj_names_add(struct pj_names *n, const char *name)
{
	if (!n || !name || !*name || pj_names_has(n, name) || n->count >= PJ_MAX_SECRETS)
		return;
	const size_t len = strlen(name);
	if (len >= PJ_NAME_MAX)
		return;
	memcpy(n->names[n->count++], name, len + 1);
}

bool pj_names_has(const struct pj_names *n, const char *name)
{
	if (!n || !name)
		return false;
	for (size_t i = 0; i < n->count; i++)
		if (strcmp(n->names[i], name) == 0)
			return true;
	return false;
}

bool pj_is_secret_name(const char *name)
{
	static const char *const secret[] = {"key",        "stream_key",   "password", "passwd",
					     "passphrase", "bearer_token", "token",    "secret"};
	if (!name)
		return false;
	for (size_t i = 0; i < sizeof(secret) / sizeof(secret[0]); i++)
		if (strcmp(name, secret[i]) == 0)
			return true;
	return false;
}

static const char *type_name(int type)
{
	switch (type) {
	case PJ_BOOL:
		return "bool";
	case PJ_INT:
		return "int";
	case PJ_FLOAT:
		return "float";
	case PJ_TEXT:
		return "text";
	case PJ_PATH:
		return "path";
	case PJ_LIST:
		return "list";
	case PJ_COLOR:
		return "color";
	case PJ_BUTTON:
		return "button";
	case PJ_FONT:
		return "font";
	case PJ_EDITABLE_LIST:
		return "editable_list";
	case PJ_FRAME_RATE:
		return "frame_rate";
	case PJ_GROUP:
		return "group";
	case PJ_COLOR_ALPHA:
		return "color_alpha";
	default:
		return "invalid";
	}
}

static const char *pick(int value, const char *const *names, size_t count, const char *fallback)
{
	return value >= 0 && (size_t)value < count ? names[value] : fallback;
}
#define PICK(value, names, fallback) pick(value, names, sizeof(names) / sizeof(names[0]), fallback)

static const char *const number_types[] = {"scroller", "slider"};
static const char *const text_types[] = {"default", "password", "multiline", "info"};
static const char *const info_types[] = {"normal", "warning", "error"};
static const char *const path_types[] = {"file", "save", "directory"};
static const char *const combo_types[] = {"invalid", "editable", "combo", "radio"};
static const char *const combo_formats[] = {"invalid", "int", "float", "string", "bool"};
static const char *const elist_types[] = {"strings", "files", "files_and_urls"};
static const char *const group_types[] = {"invalid", "normal", "checkable"};
static const char *const button_types[] = {"default", "url"};

#define PJ_MAX_DEPTH 8

static void write_list(struct pj_buf *b, bool *first, const struct pj_reader *r, void *prop, const struct pj_prop *p)
{
	pj_kv_str(b, first, "listType", PICK(p->list_type, combo_types, "combo"));
	pj_kv_str(b, first, "format", PICK(p->list_format, combo_formats, "invalid"));
	pj_key(b, first, "items");
	pj_raw(b, "[");
	for (size_t i = 0; i < p->item_count; i++) {
		struct pj_item it = {0};
		r->item(r->ctx, prop, i, &it);
		bool f = true;
		if (i)
			pj_raw(b, ",");
		pj_raw(b, "{");
		pj_kv_str(b, &f, "name", it.name);
		pj_key(b, &f, "value");
		switch (p->list_format) {
		case PJ_FORMAT_INT: {
			char num[32];
			snprintf(num, sizeof(num), "%lld", it.i);
			pj_raw(b, num);
			break;
		}
		case PJ_FORMAT_FLOAT:
			write_num(b, it.f);
			break;
		case PJ_FORMAT_BOOL:
			pj_raw(b, it.b ? "true" : "false");
			break;
		case PJ_FORMAT_STRING:
			pj_str(b, it.s);
			break;
		default:
			pj_raw(b, "null");
		}
		pj_kv_bool(b, &f, "enabled", !it.disabled);
		pj_raw(b, "}");
	}
	pj_raw(b, "]");
}

static void write_frame_rate(struct pj_buf *b, bool *first, const struct pj_reader *r, void *prop,
			     const struct pj_prop *p)
{
	pj_key(b, first, "options");
	pj_raw(b, "[");
	for (size_t i = 0; i < p->fr_option_count; i++) {
		const char *name = NULL, *description = NULL;
		r->fr_option(r->ctx, prop, i, &name, &description);
		bool f = true;
		pj_raw(b, i ? ",{" : "{");
		pj_kv_str(b, &f, "name", name);
		pj_kv_str(b, &f, "description", description);
		pj_raw(b, "}");
	}
	pj_raw(b, "]");
	pj_key(b, first, "ranges");
	pj_raw(b, "[");
	for (size_t i = 0; i < p->fr_range_count; i++) {
		struct pj_fps min = {0, 1}, max = {0, 1};
		r->fr_range(r->ctx, prop, i, &min, &max);
		bool f = true, fm = true, fx = true;
		pj_raw(b, i ? ",{" : "{");
		pj_key(b, &f, "min");
		pj_raw(b, "{");
		pj_kv_int(b, &fm, "num", min.num);
		pj_kv_int(b, &fm, "den", min.den);
		pj_raw(b, "}");
		pj_key(b, &f, "max");
		pj_raw(b, "{");
		pj_kv_int(b, &fx, "num", max.num);
		pj_kv_int(b, &fx, "den", max.den);
		pj_raw(b, "}}");
	}
	pj_raw(b, "]");
}

static void write_props(struct pj_buf *b, const struct pj_reader *r, void *props, struct pj_names *secrets, int depth);

static void write_prop(struct pj_buf *b, const struct pj_reader *r, void *prop, struct pj_names *secrets, int depth)
{
	struct pj_prop p;
	memset(&p, 0, sizeof(p));
	r->info(r->ctx, prop, &p);
	bool first = true;
	pj_raw(b, "{");
	pj_kv_str(b, &first, "name", p.name);
	pj_kv_str(b, &first, "type", type_name(p.type));
	pj_kv_str(b, &first, "description", p.description);
	pj_kv_str(b, &first, "longDescription", p.long_description);
	pj_kv_bool(b, &first, "visible", p.visible);
	pj_kv_bool(b, &first, "enabled", p.enabled);
	switch (p.type) {
	case PJ_INT:
		pj_kv_int(b, &first, "min", (long long)p.min);
		pj_kv_int(b, &first, "max", (long long)p.max);
		pj_kv_int(b, &first, "step", (long long)p.step);
		pj_kv_str(b, &first, "suffix", p.suffix);
		pj_kv_str(b, &first, "numberType", PICK(p.number_type, number_types, "scroller"));
		break;
	case PJ_FLOAT:
		pj_kv_num(b, &first, "min", p.min);
		pj_kv_num(b, &first, "max", p.max);
		pj_kv_num(b, &first, "step", p.step);
		pj_kv_str(b, &first, "suffix", p.suffix);
		pj_kv_str(b, &first, "numberType", PICK(p.number_type, number_types, "scroller"));
		break;
	case PJ_TEXT:
		pj_kv_str(b, &first, "textType", PICK(p.text_type, text_types, "default"));
		pj_kv_bool(b, &first, "monospace", p.monospace);
		if (p.text_type == PJ_TEXT_INFO) {
			pj_kv_str(b, &first, "infoType", PICK(p.info_type, info_types, "normal"));
			pj_kv_bool(b, &first, "wordWrap", p.word_wrap);
		}
		if (p.text_type == PJ_TEXT_PASSWORD)
			pj_names_add(secrets, p.name);
		break;
	case PJ_PATH:
		pj_kv_str(b, &first, "pathType", PICK(p.path_type, path_types, "file"));
		pj_kv_str(b, &first, "filter", p.filter);
		pj_kv_str(b, &first, "defaultPath", p.default_path);
		break;
	case PJ_LIST:
		write_list(b, &first, r, prop, &p);
		break;
	case PJ_BUTTON:
		pj_kv_str(b, &first, "buttonType", PICK(p.button_type, button_types, "default"));
		pj_kv_str(b, &first, "url", p.url);
		break;
	case PJ_EDITABLE_LIST:
		pj_kv_str(b, &first, "listType", PICK(p.elist_type, elist_types, "strings"));
		pj_kv_str(b, &first, "filter", p.filter);
		pj_kv_str(b, &first, "defaultPath", p.default_path);
		break;
	case PJ_FRAME_RATE:
		write_frame_rate(b, &first, r, prop, &p);
		break;
	case PJ_GROUP:
		pj_kv_str(b, &first, "groupType", PICK(p.group_type, group_types, "normal"));
		pj_key(b, &first, "properties");
		if (depth + 1 < PJ_MAX_DEPTH)
			write_props(b, r, r->group_content(r->ctx, prop), secrets, depth + 1);
		else
			pj_raw(b, "[]");
		break;
	default:
		break;
	}
	pj_raw(b, "}");
}

static void write_props(struct pj_buf *b, const struct pj_reader *r, void *props, struct pj_names *secrets, int depth)
{
	pj_raw(b, "[");
	bool first = true;
	for (void *prop = props ? r->first(r->ctx, props) : NULL; prop; prop = r->next(r->ctx, prop)) {
		if (!first)
			pj_raw(b, ",");
		first = false;
		write_prop(b, r, prop, secrets, depth);
	}
	pj_raw(b, "]");
}

void pj_write_properties(struct pj_buf *b, const struct pj_reader *r, void *props, struct pj_names *secrets)
{
	write_props(b, r, props, secrets, 0);
}

/* ------------------------------------------------------- path sandbox -- */

bool pj_path_clean(const char *in, char *out, size_t out_size)
{
	if (!in || !out || out_size < 2)
		return false;
	/* "/x" on POSIX; "C:/x" or "C:\x" on Windows */
	size_t pos = 0;
	const char *p = in;
	if (isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\')) {
		out[pos++] = p[0];
		out[pos++] = ':';
		p += 2;
	} else if (p[0] != '/') {
		return false;
	}
	while (*p) {
		while (*p == '/' || *p == '\\')
			p++;
		if (!*p)
			break;
		const char *start = p;
		while (*p && *p != '/' && *p != '\\') {
			if ((unsigned char)*p < 0x20 || *p == 0x7f)
				return false;
			p++;
		}
		const size_t n = (size_t)(p - start);
		if (n == 1 && start[0] == '.')
			continue;
		if (n == 2 && start[0] == '.' && start[1] == '.')
			return false;
		if (pos + 1 + n + 1 > out_size)
			return false;
		out[pos++] = '/';
		memcpy(out + pos, start, n);
		pos += n;
	}
	if (pos == 0 || (pos == 2 && out[1] == ':'))
		out[pos++] = '/';
	out[pos] = '\0';
	return true;
}

bool pj_path_within(const char *path, const char *root)
{
	if (!path || !root || !*root)
		return false;
	const size_t n = strlen(root);
	if (n == 1 && root[0] == '/')
		return path[0] == '/';
	if (strncmp(path, root, n) != 0)
		return false;
	return path[n] == '\0' || path[n] == '/';
}

/* path with every symlink resolved (malloc'd), or NULL when it doesn't exist */
static char *resolve(const char *path)
{
#ifdef _WIN32
	return _fullpath(NULL, path, 0);
#else
	return realpath(path, NULL);
#endif
}

static bool real_within_roots(const char *real, char roots[][PJ_PATH_MAX], size_t n)
{
	char cleaned[PJ_PATH_MAX];
	if (!pj_path_clean(real, cleaned, sizeof(cleaned)))
		return false;
	for (size_t i = 0; i < n; i++) {
		char *root_real = resolve(roots[i]);
		char root_clean[PJ_PATH_MAX];
		const bool inside = root_real && pj_path_clean(root_real, root_clean, sizeof(root_clean)) &&
				    pj_path_within(cleaned, root_clean);
		free(root_real);
		if (inside)
			return true;
	}
	return false;
}

bool pj_sandboxed(const char *in, char *out, size_t out_size, char roots[][PJ_PATH_MAX], size_t n)
{
	if (!pj_path_clean(in, out, out_size))
		return false;
	bool lexical = false;
	for (size_t i = 0; i < n && !lexical; i++)
		lexical = pj_path_within(out, roots[i]);
	if (!lexical)
		return false;
	char *real = resolve(out);
	if (!real) {
		/* not there yet (a file to save): its folder must be */
		char parent[PJ_PATH_MAX];
		snprintf(parent, sizeof(parent), "%s", out);
		char *slash = strrchr(parent, '/');
		if (!slash || slash == parent)
			return false;
		*slash = '\0';
		real = resolve(parent);
	}
	const bool inside = real && real_within_roots(real, roots, n);
	free(real);
	return inside;
}

size_t pj_parse_roots(const char *list, char roots[][PJ_PATH_MAX], size_t max_roots)
{
	size_t count = 0;
	if (!list)
		return 0;
	const char *p = list;
	while (*p && count < max_roots) {
		/* ';' always separates; ':' does too, except as a Windows drive's "C:" */
		char one[PJ_PATH_MAX];
		size_t n = 0;
		while (*p && *p != ';' && !(*p == ':' && !(n == 1 && isalpha((unsigned char)one[0])))) {
			if (n + 1 < sizeof(one))
				one[n++] = *p;
			p++;
		}
		one[n] = '\0';
		if (*p)
			p++;
		if (n && pj_path_clean(one, roots[count], PJ_PATH_MAX)) {
			bool dup = false;
			for (size_t i = 0; i < count; i++)
				dup = dup || strcmp(roots[i], roots[count]) == 0;
			if (!dup)
				count++;
		}
	}
	return count;
}

static bool ends_with_ci(const char *s, const char *suffix, size_t suffix_len)
{
	const size_t n = strlen(s);
	if (suffix_len > n)
		return false;
	for (size_t i = 0; i < suffix_len; i++)
		if (tolower((unsigned char)s[n - suffix_len + i]) != tolower((unsigned char)suffix[i]))
			return false;
	return true;
}

bool pj_filter_match(const char *filter, const char *name)
{
	if (!name)
		return false;
	if (!filter || !*filter)
		return true;
	/* every "*..." token, wherever it is: inside "(...)" for Qt filters, or bare */
	bool any = false;
	for (const char *p = filter; *p;) {
		if (*p != '*') {
			p++;
			continue;
		}
		const char *start = p;
		while (*p && *p != ' ' && *p != ')' && *p != ';' && *p != '(' && *p != ',')
			p++;
		const size_t n = (size_t)(p - start);
		any = true;
		if ((n == 1) || (n == 3 && start[1] == '.' && start[2] == '*'))
			return true;
		/* "*.ext": the name ends with ".ext" */
		if (ends_with_ci(name, start + 1, n - 1))
			return true;
	}
	return !any;
}
