/* ctd-props-schema-tests: the Properties schema serialiser, path sandbox and filter matching (src/obs/props-json.c).
 * No libobs: the properties below are fakes read through struct pj_reader, the same way ws-props.c reads libobs's.
 * Every JSON text is also checked for well-formedness. Run with ctest (test/props-schema/CMakeLists.txt). */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700 /* mkdtemp, symlink */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE /* _XOPEN_SOURCE alone hides mkdtemp and friends on macOS */
#endif
#include "props-json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

static int failures;

#define CHECK(cond)                                                            \
	do {                                                                   \
		if (!(cond)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                            \
		}                                                              \
	} while (0)

#define CONTAINS(json, text)                                                                 \
	do {                                                                                 \
		if (!strstr((json), (text))) {                                               \
			printf("FAIL %s:%d: missing %s\n  in %s\n", __FILE__, __LINE__, text, json); \
			failures++;                                                          \
		}                                                                            \
	} while (0)

/* ---------------------------------------------------- JSON well-formed -- */

static const char *ws(const char *p)
{
	while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')
		p++;
	return p;
}

static const char *value(const char *p, int depth);

static const char *string(const char *p)
{
	if (*p != '"')
		return NULL;
	for (p++; *p && *p != '"'; p++) {
		if ((unsigned char)*p < 0x20)
			return NULL;
		if (*p == '\\') {
			p++;
			if (*p == 'u') {
				for (int i = 1; i <= 4; i++)
					if (!strchr("0123456789abcdefABCDEF", p[i]) || !p[i])
						return NULL;
				p += 4;
			} else if (!strchr("\"\\/bfnrt", *p) || !*p) {
				return NULL;
			}
		}
	}
	return *p == '"' ? p + 1 : NULL;
}

static const char *value(const char *p, int depth)
{
	if (depth > 64)
		return NULL;
	p = ws(p);
	if (*p == '{' || *p == '[') {
		const char close = *p == '{' ? '}' : ']';
		const bool obj = *p == '{';
		p = ws(p + 1);
		if (*p == close)
			return p + 1;
		for (;;) {
			if (obj) {
				p = string(ws(p));
				if (!p)
					return NULL;
				p = ws(p);
				if (*p != ':')
					return NULL;
				p++;
			}
			p = value(p, depth + 1);
			if (!p)
				return NULL;
			p = ws(p);
			if (*p == ',') {
				p++;
				continue;
			}
			return *p == close ? p + 1 : NULL;
		}
	}
	if (*p == '"')
		return string(p);
	if (!strncmp(p, "true", 4))
		return p + 4;
	if (!strncmp(p, "false", 5))
		return p + 5;
	if (!strncmp(p, "null", 4))
		return p + 4;
	const char *start = p;
	if (*p == '-')
		p++;
	while ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-')
		p++;
	return p > start ? p : NULL;
}

static bool well_formed(const char *json)
{
	const char *end = value(json, 0);
	return end && *ws(end) == '\0';
}

/* ------------------------------------------------------ fake properties -- */

struct fake_item {
	const char *name;
	long long i;
	double f;
	const char *s;
	bool b, disabled;
};

struct fake_prop {
	struct pj_prop p;
	struct fake_item items[4];
	const char *fr_names[2], *fr_descs[2];
	struct pj_fps fr_min[2], fr_max[2];
	struct fake_props *group;
	struct fake_prop *next;
};

struct fake_props {
	struct fake_prop *first;
};

static void *f_first(void *ctx, void *props)
{
	(void)ctx;
	return ((struct fake_props *)props)->first;
}

static void *f_next(void *ctx, void *prop)
{
	(void)ctx;
	return ((struct fake_prop *)prop)->next;
}

static void f_info(void *ctx, void *prop, struct pj_prop *out)
{
	(void)ctx;
	*out = ((struct fake_prop *)prop)->p;
}

static void f_item(void *ctx, void *prop, size_t idx, struct pj_item *out)
{
	(void)ctx;
	const struct fake_item *it = &((struct fake_prop *)prop)->items[idx];
	out->name = it->name;
	out->i = it->i;
	out->f = it->f;
	out->s = it->s;
	out->b = it->b;
	out->disabled = it->disabled;
}

static void f_fr_option(void *ctx, void *prop, size_t idx, const char **name, const char **description)
{
	(void)ctx;
	*name = ((struct fake_prop *)prop)->fr_names[idx];
	*description = ((struct fake_prop *)prop)->fr_descs[idx];
}

static void f_fr_range(void *ctx, void *prop, size_t idx, struct pj_fps *min, struct pj_fps *max)
{
	(void)ctx;
	*min = ((struct fake_prop *)prop)->fr_min[idx];
	*max = ((struct fake_prop *)prop)->fr_max[idx];
}

static void *f_group(void *ctx, void *prop)
{
	(void)ctx;
	return ((struct fake_prop *)prop)->group;
}

static const struct pj_reader reader = {f_first, f_next, f_info, f_item, f_fr_option, f_fr_range, f_group, NULL};

static struct fake_prop make(int type, const char *name, const char *description)
{
	struct fake_prop f;
	memset(&f, 0, sizeof(f));
	f.p.type = type;
	f.p.name = name;
	f.p.description = description;
	f.p.visible = true;
	f.p.enabled = true;
	return f;
}

static void chain(struct fake_props *props, struct fake_prop *list, size_t n)
{
	props->first = n ? &list[0] : NULL;
	for (size_t i = 0; i + 1 < n; i++)
		list[i].next = &list[i + 1];
	if (n)
		list[n - 1].next = NULL;
}

static char *serialise(struct fake_props *props, struct pj_names *secrets, struct pj_buf *b)
{
	memset(b, 0, sizeof(*b));
	pj_write_properties(b, &reader, props, secrets);
	CHECK(!b->oom);
	CHECK(b->data && well_formed(b->data));
	return b->data ? b->data : "";
}

/* --------------------------------------------------------------- tests -- */

static void test_every_type(void)
{
	struct fake_prop p[14];
	p[0] = make(PJ_BOOL, "looping", "Loop");
	p[0].p.long_description = "Start again at the end";

	p[1] = make(PJ_INT, "buffering_mb", "Network Buffering");
	p[1].p.min = 0, p[1].p.max = 16, p[1].p.step = 1, p[1].p.suffix = " MB";
	p[1].p.number_type = PJ_NUMBER_SLIDER;

	p[2] = make(PJ_FLOAT, "speed", "Speed");
	p[2].p.min = 0.01, p[2].p.max = 2.0, p[2].p.step = 0.25, p[2].p.suffix = "x";

	p[3] = make(PJ_TEXT, "key", "Stream Key");
	p[3].p.text_type = PJ_TEXT_PASSWORD;

	p[4] = make(PJ_TEXT, "warn", "Hardware decoding is off");
	p[4].p.text_type = PJ_TEXT_INFO, p[4].p.info_type = PJ_INFO_WARNING, p[4].p.word_wrap = true;

	p[5] = make(PJ_PATH, "local_file", "Local File");
	p[5].p.path_type = PJ_PATH_FILE, p[5].p.filter = "Media (*.mp4 *.ts);;All Files (*.*)";
	p[5].p.default_path = "/media";

	p[6] = make(PJ_LIST, "color_range", "Color Range");
	p[6].p.list_type = PJ_COMBO_LIST, p[6].p.list_format = PJ_FORMAT_INT, p[6].p.item_count = 3;
	p[6].items[0] = (struct fake_item){"Auto", 0, 0, NULL, false, false};
	p[6].items[1] = (struct fake_item){"Partial", 1, 0, NULL, false, false};
	p[6].items[2] = (struct fake_item){"Full", 2, 0, NULL, false, true};

	p[7] = make(PJ_COLOR, "color", "Color");
	p[8] = make(PJ_COLOR_ALPHA, "bk_color", "Background Color");

	p[9] = make(PJ_BUTTON, "help", "Help");
	p[9].p.button_type = PJ_BUTTON_URL, p[9].p.url = "https://example.invalid/help";

	p[10] = make(PJ_FONT, "font", "Font");

	p[11] = make(PJ_EDITABLE_LIST, "playlist", "Files");
	p[11].p.elist_type = PJ_ELIST_FILES_AND_URLS, p[11].p.filter = "*.mp4";

	p[12] = make(PJ_FRAME_RATE, "frame_rate", "FPS");
	p[12].p.fr_option_count = 1, p[12].p.fr_range_count = 1;
	p[12].fr_names[0] = "match", p[12].fr_descs[0] = "Match Output FPS";
	p[12].fr_min[0] = (struct pj_fps){1, 1}, p[12].fr_max[0] = (struct pj_fps){60000, 1001};

	p[13] = make(PJ_INVALID, "weird", NULL);

	struct fake_props props;
	chain(&props, p, 14);
	struct pj_names secrets = {0};
	struct pj_buf b;
	const char *j = serialise(&props, &secrets, &b);

	CONTAINS(j, "{\"name\":\"looping\",\"type\":\"bool\",\"description\":\"Loop\","
		    "\"longDescription\":\"Start again at the end\",\"visible\":true,\"enabled\":true}");
	CONTAINS(j, "\"type\":\"int\"");
	CONTAINS(j, "\"min\":0,\"max\":16,\"step\":1,\"suffix\":\" MB\",\"numberType\":\"slider\"");
	CONTAINS(j, "\"min\":0.01,\"max\":2,\"step\":0.25,\"suffix\":\"x\",\"numberType\":\"scroller\"");
	CONTAINS(j, "\"textType\":\"password\"");
	CONTAINS(j, "\"textType\":\"info\",\"monospace\":false,\"infoType\":\"warning\",\"wordWrap\":true");
	CONTAINS(j,
		 "\"pathType\":\"file\",\"filter\":\"Media (*.mp4 *.ts);;All Files (*.*)\",\"defaultPath\":\"/media\"");
	CONTAINS(j, "\"listType\":\"combo\",\"format\":\"int\",\"items\":[{\"name\":\"Auto\",\"value\":0,"
		    "\"enabled\":true},{\"name\":\"Partial\",\"value\":1,\"enabled\":true},{\"name\":\"Full\","
		    "\"value\":2,\"enabled\":false}]");
	CONTAINS(j, "\"name\":\"color\",\"type\":\"color\"");
	CONTAINS(j, "\"name\":\"bk_color\",\"type\":\"color_alpha\"");
	CONTAINS(j, "\"buttonType\":\"url\",\"url\":\"https://example.invalid/help\"");
	CONTAINS(j, "\"name\":\"font\",\"type\":\"font\"");
	CONTAINS(j, "\"type\":\"editable_list\"");
	CONTAINS(j, "\"listType\":\"files_and_urls\",\"filter\":\"*.mp4\"");
	CONTAINS(j, "\"options\":[{\"name\":\"match\",\"description\":\"Match Output FPS\"}],"
		    "\"ranges\":[{\"min\":{\"num\":1,\"den\":1},\"max\":{\"num\":60000,\"den\":1001}}]");
	CONTAINS(j, "\"name\":\"weird\",\"type\":\"invalid\",\"description\":\"\"");

	CHECK(secrets.count == 1);
	CHECK(pj_names_has(&secrets, "key"));
	CHECK(!pj_names_has(&secrets, "warn"));
	pj_buf_free(&b);
}

static void test_list_formats(void)
{
	struct fake_prop p[3];
	p[0] = make(PJ_LIST, "preset", "Preset");
	p[0].p.list_type = PJ_COMBO_EDITABLE, p[0].p.list_format = PJ_FORMAT_STRING, p[0].p.item_count = 2;
	p[0].items[0] = (struct fake_item){"Fast \"x\"", 0, 0, "fast\\1", false, false};
	p[0].items[1] = (struct fake_item){"Ünïcode", 0, 0, "u", false, false};

	p[1] = make(PJ_LIST, "gain", "Gain");
	p[1].p.list_type = PJ_COMBO_RADIO, p[1].p.list_format = PJ_FORMAT_FLOAT, p[1].p.item_count = 1;
	p[1].items[0] = (struct fake_item){"Half", 0, 0.5, NULL, false, false};

	p[2] = make(PJ_LIST, "on", "On");
	p[2].p.list_type = PJ_COMBO_LIST, p[2].p.list_format = PJ_FORMAT_BOOL, p[2].p.item_count = 2;
	p[2].items[0] = (struct fake_item){"Yes", 0, 0, NULL, true, false};
	p[2].items[1] = (struct fake_item){"No", 0, 0, NULL, false, false};

	struct fake_props props;
	chain(&props, p, 3);
	struct pj_buf b;
	const char *j = serialise(&props, NULL, &b);
	CONTAINS(j, "\"listType\":\"editable\",\"format\":\"string\"");
	CONTAINS(j, "{\"name\":\"Fast \\\"x\\\"\",\"value\":\"fast\\\\1\",\"enabled\":true}");
	CONTAINS(j, "\"name\":\"Ünïcode\"");
	CONTAINS(j, "\"listType\":\"radio\",\"format\":\"float\",\"items\":[{\"name\":\"Half\",\"value\":0.5");
	CONTAINS(j, "\"format\":\"bool\",\"items\":[{\"name\":\"Yes\",\"value\":true,\"enabled\":true},"
		    "{\"name\":\"No\",\"value\":false,");
	pj_buf_free(&b);
}

static void test_groups_and_flags(void)
{
	/* a checkable group with a hidden, disabled password inside, then a nested normal group */
	struct fake_prop inner[2], deeper[1], top[2];
	inner[0] = make(PJ_TEXT, "passphrase", "Passphrase");
	inner[0].p.text_type = PJ_TEXT_PASSWORD, inner[0].p.visible = false, inner[0].p.enabled = false;
	inner[1] = make(PJ_GROUP, "advanced", "Advanced");
	inner[1].p.group_type = PJ_GROUP_NORMAL;
	deeper[0] = make(PJ_TEXT, "notes", "Notes");
	deeper[0].p.text_type = PJ_TEXT_MULTILINE, deeper[0].p.monospace = true;
	struct fake_props inner_props, deeper_props;
	chain(&deeper_props, deeper, 1);
	inner[1].group = &deeper_props;
	chain(&inner_props, inner, 2);

	top[0] = make(PJ_GROUP, "use_auth", "Use Authentication");
	top[0].p.group_type = PJ_GROUP_CHECKABLE;
	top[0].group = &inner_props;
	top[1] = make(PJ_BOOL, "after", "After");
	struct fake_props props;
	chain(&props, top, 2);

	struct pj_names secrets = {0};
	struct pj_buf b;
	const char *j = serialise(&props, &secrets, &b);
	CONTAINS(j, "\"name\":\"use_auth\",\"type\":\"group\"");
	CONTAINS(j, "\"groupType\":\"checkable\",\"properties\":[{\"name\":\"passphrase\"");
	CONTAINS(j, "\"visible\":false,\"enabled\":false,\"textType\":\"password\"");
	CONTAINS(j, "\"groupType\":\"normal\",\"properties\":[{\"name\":\"notes\"");
	CONTAINS(j, "\"textType\":\"multiline\",\"monospace\":true}]}]},{\"name\":\"after\"");
	CHECK(pj_names_has(&secrets, "passphrase"));
	pj_buf_free(&b);

	/* empty properties, and NULL ones */
	struct fake_props empty = {NULL};
	j = serialise(&empty, NULL, &b);
	CHECK(strcmp(j, "[]") == 0);
	pj_buf_free(&b);
	memset(&b, 0, sizeof(b));
	pj_write_properties(&b, &reader, NULL, NULL);
	CHECK(b.data && strcmp(b.data, "[]") == 0);
	pj_buf_free(&b);
}

static void test_deep_groups_stop(void)
{
	/* a group that contains itself must not recurse forever */
	struct fake_prop g = make(PJ_GROUP, "loop", "Loop");
	g.p.group_type = PJ_GROUP_NORMAL;
	struct fake_props props = {&g};
	g.group = &props;
	struct pj_buf b;
	const char *j = serialise(&props, NULL, &b);
	int depth = 0;
	for (const char *p = j; (p = strstr(p, "\"loop\"")); p++)
		depth++;
	CHECK(depth == 8);
	pj_buf_free(&b);
}

static void test_escaping_and_numbers(void)
{
	struct pj_buf b = {0};
	bool first = true;
	pj_raw(&b, "{");
	pj_kv_str(&b, &first, "ctl", "a\x01\tb\nc\\\"");
	pj_kv_str(&b, &first, "null", NULL);
	pj_kv_num(&b, &first, "nan", (double)NAN);
	pj_kv_num(&b, &first, "big", (double)INFINITY);
	pj_kv_num(&b, &first, "third", 1.0 / 3.0);
	pj_kv_int(&b, &first, "neg", -42);
	pj_raw(&b, "}");
	CHECK(well_formed(b.data));
	CONTAINS(b.data, "\"ctl\":\"a\\u0001\\tb\\nc\\\\\\\"\"");
	CONTAINS(b.data, "\"null\":\"\"");
	CONTAINS(b.data, "\"nan\":null,\"big\":null");
	CONTAINS(b.data, "\"neg\":-42");
	pj_buf_free(&b);
}

static void test_secret_names(void)
{
	CHECK(pj_is_secret_name("key"));
	CHECK(pj_is_secret_name("bearer_token"));
	CHECK(pj_is_secret_name("passphrase"));
	CHECK(pj_is_secret_name("password"));
	CHECK(!pj_is_secret_name("keyframe_sec"));
	CHECK(!pj_is_secret_name("server"));
	CHECK(!pj_is_secret_name(NULL));

	struct pj_names n = {0};
	pj_names_add(&n, "key");
	pj_names_add(&n, "key");
	pj_names_add(&n, "");
	pj_names_add(&n, NULL);
	CHECK(n.count == 1);
	for (int i = 0; i < 100; i++) {
		char name[16];
		snprintf(name, sizeof(name), "k%d", i);
		pj_names_add(&n, name);
	}
	CHECK(n.count == PJ_MAX_SECRETS);
	/* PJ_MASK is 8 bullets, 24 bytes of UTF-8 */
	CHECK(strlen(PJ_MASK) == 24);
}

static void test_path_clean(void)
{
	char out[PJ_PATH_MAX];
	CHECK(pj_path_clean("/media", out, sizeof(out)) && !strcmp(out, "/media"));
	CHECK(pj_path_clean("/media/", out, sizeof(out)) && !strcmp(out, "/media"));
	CHECK(pj_path_clean("//media///clips/./a.mp4", out, sizeof(out)) && !strcmp(out, "/media/clips/a.mp4"));
	CHECK(pj_path_clean("/", out, sizeof(out)) && !strcmp(out, "/"));
	CHECK(pj_path_clean("/a/.hidden/..b", out, sizeof(out)) && !strcmp(out, "/a/.hidden/..b"));
	CHECK(pj_path_clean("C:\\Users\\x", out, sizeof(out)) && !strcmp(out, "C:/Users/x"));
	CHECK(pj_path_clean("C:/", out, sizeof(out)) && !strcmp(out, "C:/"));
	CHECK(!pj_path_clean("/media/../etc/passwd", out, sizeof(out)));
	CHECK(!pj_path_clean("/media/..", out, sizeof(out)));
	CHECK(!pj_path_clean("/media\\..\\etc", out, sizeof(out)));
	CHECK(!pj_path_clean("media/clips", out, sizeof(out)));
	CHECK(!pj_path_clean("", out, sizeof(out)));
	CHECK(!pj_path_clean(NULL, out, sizeof(out)));
	CHECK(!pj_path_clean("/media/a\nb", out, sizeof(out)));
	CHECK(!pj_path_clean("/media/longer-than-out", out, 8));
}

static void test_path_within(void)
{
	CHECK(pj_path_within("/media", "/media"));
	CHECK(pj_path_within("/media/a/b.mp4", "/media"));
	CHECK(!pj_path_within("/media2/a", "/media"));
	CHECK(!pj_path_within("/med", "/media"));
	CHECK(!pj_path_within("/config", "/media"));
	CHECK(pj_path_within("/anything", "/"));
	CHECK(!pj_path_within("/media", ""));
	CHECK(!pj_path_within(NULL, "/media"));
}

static void test_parse_roots(void)
{
	char roots[PJ_MAX_ROOTS][PJ_PATH_MAX];
	size_t n = pj_parse_roots("/config:/recordings/:/media::relative:/media:/a/../b", roots, PJ_MAX_ROOTS);
	CHECK(n == 3);
	CHECK(n == 3 && !strcmp(roots[0], "/config") && !strcmp(roots[1], "/recordings") &&
	      !strcmp(roots[2], "/media"));
	n = pj_parse_roots("C:\\Media;D:/Rec", roots, PJ_MAX_ROOTS);
	CHECK(n == 2 && !strcmp(roots[0], "C:/Media") && !strcmp(roots[1], "D:/Rec"));
	CHECK(pj_parse_roots("", roots, PJ_MAX_ROOTS) == 0);
	CHECK(pj_parse_roots(NULL, roots, PJ_MAX_ROOTS) == 0);
	CHECK(pj_parse_roots("/a:/b:/c", roots, 2) == 2);
}

static void test_filter_match(void)
{
	const char *qt = "Media Files (*.mp4 *.ts *.MOV);;Audio (*.wav);;";
	CHECK(pj_filter_match(qt, "clip.mp4"));
	CHECK(pj_filter_match(qt, "CLIP.MP4"));
	CHECK(pj_filter_match(qt, "a.mov"));
	CHECK(pj_filter_match(qt, "song.wav"));
	CHECK(!pj_filter_match(qt, "notes.txt"));
	CHECK(!pj_filter_match(qt, "mp4"));
	CHECK(pj_filter_match("Media (*.mp4);;All Files (*.*)", "notes.txt"));
	CHECK(pj_filter_match("*.png *.jpg", "a.JPG"));
	CHECK(!pj_filter_match("*.png *.jpg", "a.gif"));
	CHECK(pj_filter_match("*", "anything"));
	CHECK(pj_filter_match("", "anything"));
	CHECK(pj_filter_match(NULL, "anything"));
	CHECK(pj_filter_match("Just words", "anything"));
	CHECK(!pj_filter_match("*.mp4", NULL));
	CHECK(pj_filter_match("LUT (*.cube *.png)", "film.cube"));
}

#ifndef _WIN32
/* The real sandbox, on a real folder tree with symlinks: only POSIX (Windows' _fullpath doesn't follow links) */
static void touch(const char *path)
{
	FILE *f = fopen(path, "w");
	CHECK(f != NULL);
	if (f)
		fclose(f);
}

static void test_sandbox_symlinks(void)
{
	const char *tmp = getenv("TMPDIR");
	char base[256], p[PJ_PATH_MAX], out[PJ_PATH_MAX];
	snprintf(base, sizeof(base), "%s/ctd-sandbox-XXXXXX", tmp && *tmp ? tmp : "/tmp");
	if (!mkdtemp(base)) {
		CHECK(!"mkdtemp");
		return;
	}
#define AT(rel) (snprintf(p, sizeof(p), "%s/%s", base, rel), p)
	CHECK(mkdir(AT("media"), 0700) == 0);
	CHECK(mkdir(AT("media/sub"), 0700) == 0);
	CHECK(mkdir(AT("outside"), 0700) == 0);
	CHECK(mkdir(AT("media2"), 0700) == 0);
	touch(AT("media/clip.mp4"));
	touch(AT("outside/secret.txt"));
	touch(AT("media2/x.mp4"));
	CHECK(symlink("../outside", AT("media/link_out")) == 0);
	CHECK(symlink("../outside/secret.txt", AT("media/link_file")) == 0);
	CHECK(symlink("sub", AT("media/link_in")) == 0);
	CHECK(symlink("/", AT("media/link_root")) == 0);

	char roots[1][PJ_PATH_MAX];
	CHECK(pj_parse_roots(AT("media"), roots, 1) == 1);

	CHECK(pj_sandboxed(AT("media"), out, sizeof(out), roots, 1));
	CHECK(pj_sandboxed(AT("media/clip.mp4"), out, sizeof(out), roots, 1));
	CHECK(pj_sandboxed(AT("media//sub/./"), out, sizeof(out), roots, 1));
	CHECK(pj_sandboxed(AT("media/link_in"), out, sizeof(out), roots, 1));           /* a link that stays inside */
	CHECK(pj_sandboxed(AT("media/new-recording.mkv"), out, sizeof(out), roots, 1)); /* to be saved */
	CHECK(pj_sandboxed(AT("media/sub/new.mkv"), out, sizeof(out), roots, 1));

	CHECK(!pj_sandboxed(AT("media/link_out"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/link_out/secret.txt"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/link_out/new.mkv"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/link_file"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/link_root"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/link_root/etc"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/../outside/secret.txt"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/sub/../../outside"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media2/x.mp4"), out, sizeof(out), roots, 1)); /* a sibling sharing the prefix */
	CHECK(!pj_sandboxed(AT("outside/secret.txt"), out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/nodir/new.mkv"), out, sizeof(out), roots, 1)); /* its folder isn't there */
	CHECK(!pj_sandboxed("media/clip.mp4", out, sizeof(out), roots, 1));          /* relative */
	CHECK(!pj_sandboxed("/etc/passwd", out, sizeof(out), roots, 1));
	CHECK(!pj_sandboxed(AT("media/clip.mp4"), out, sizeof(out), roots, 0)); /* no roots, nothing allowed */

	/* the cleaned path comes back */
	CHECK(pj_sandboxed(AT("media//sub/./"), out, sizeof(out), roots, 1));
	char expect[PJ_PATH_MAX]; /* TMPDIR may end in '/' (macOS): compare with the cleaned spelling */
	CHECK(pj_path_clean(AT("media/sub"), expect, sizeof(expect)) && strcmp(out, expect) == 0);

	const char *const links[] = {"media/link_out", "media/link_file", "media/link_in", "media/link_root"};
	for (size_t i = 0; i < sizeof(links) / sizeof(links[0]); i++)
		unlink(AT(links[i]));
	const char *const files[] = {"media/clip.mp4", "outside/secret.txt", "media2/x.mp4"};
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++)
		unlink(AT(files[i]));
	const char *const dirs[] = {"media/sub", "media", "outside", "media2"};
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		rmdir(AT(dirs[i]));
	rmdir(base);
#undef AT
}
#endif

int main(void)
{
	test_every_type();
	test_list_formats();
	test_groups_and_flags();
	test_deep_groups_stop();
	test_escaping_and_numbers();
	test_secret_names();
	test_path_clean();
	test_path_within();
	test_parse_roots();
	test_filter_match();
#ifndef _WIN32
	test_sandbox_symlinks();
#endif
	if (failures) {
		printf("%d failure(s)\n", failures);
		return 1;
	}
	printf("all props-schema tests passed\n");
	return 0;
}
