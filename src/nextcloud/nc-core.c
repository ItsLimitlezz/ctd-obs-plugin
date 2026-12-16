/*
 * Nextcloud uploads: the rules (nc-core.h). C only, no libobs.
 */

#include "nc-core.h"

#include "../show/json.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <sys/stat.h>
#include <sys/types.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#endif

/* ---- small helpers ---------------------------------------------------------------------------------------------- */

static bool copy_str(char *out, size_t size, const char *s)
{
	if (!size)
		return false;
	const size_t len = strlen(s);
	if (len >= size) {
		out[0] = '\0';
		return false;
	}
	memcpy(out, s, len + 1);
	return true;
}

static bool append(char *out, size_t size, size_t *pos, const char *s, size_t len)
{
	if (*pos + len >= size)
		return false;
	memcpy(out + *pos, s, len);
	*pos += len;
	out[*pos] = '\0';
	return true;
}

static bool starts_with_ci(const char *s, const char *prefix)
{
	for (; *prefix; s++, prefix++)
		if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
			return false;
	return true;
}

/* ---- server address ------------------------------------------------------------------------------------------- */

static bool is_loopback(const char *host)
{
	if (strcmp(host, "localhost") == 0 || strcmp(host, "[::1]") == 0)
		return true;
	if (strncmp(host, "127.", 4) == 0) {
		for (const char *c = host + 4; *c; c++)
			if (!isdigit((unsigned char)*c) && *c != '.')
				return false;
		return true;
	}
	return false;
}

/* Web pages of a Nextcloud, pasted from the browser: the server is what comes before them */
static const char *const web_paths[] = {"/index.php", "/apps/", "/remote.php", "/ocs/", "/login", "/s/"};

enum nc_server_check nc_normalize_server(const char *input, char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	if (!input)
		return NC_SERVER_EMPTY;
	while (*input == ' ' || *input == '\t')
		input++;
	size_t len = strlen(input);
	while (len &&
	       (input[len - 1] == ' ' || input[len - 1] == '\t' || input[len - 1] == '\r' || input[len - 1] == '\n'))
		len--;
	if (!len)
		return NC_SERVER_EMPTY;
	if (len > 400)
		return NC_SERVER_BAD;

	char buf[512];
	memcpy(buf, input, len);
	buf[len] = '\0';
	for (size_t i = 0; i < len; i++) {
		const unsigned char c = (unsigned char)buf[i];
		if (c <= ' ' || c == 0x7f || c == '?' || c == '#' || c == '\\' || c == '"' || c == '<' || c == '>')
			return NC_SERVER_BAD;
	}

	bool https = true;
	const char *rest = buf;
	if (starts_with_ci(rest, "https://")) {
		rest += 8;
	} else if (starts_with_ci(rest, "http://")) {
		https = false;
		rest += 7;
	} else if (strstr(rest, "://")) {
		return NC_SERVER_BAD;
	}

	/* authority: host[:port] */
	const char *slash = strchr(rest, '/');
	const size_t auth_len = slash ? (size_t)(slash - rest) : strlen(rest);
	if (!auth_len || auth_len > 255)
		return NC_SERVER_BAD;
	char host[260];
	char port[8] = "";
	if (memchr(rest, '@', auth_len))
		return NC_SERVER_BAD; /* user info: never in a URL */
	if (rest[0] == '[') {
		const char *end = memchr(rest, ']', auth_len);
		if (!end)
			return NC_SERVER_BAD;
		const size_t hl = (size_t)(end - rest) + 1;
		memcpy(host, rest, hl);
		host[hl] = '\0';
		for (size_t i = 1; i + 1 < hl; i++)
			if (!isxdigit((unsigned char)host[i]) && host[i] != ':' && host[i] != '.')
				return NC_SERVER_BAD;
		const char *after = end + 1;
		if (after < rest + auth_len) {
			if (*after != ':')
				return NC_SERVER_BAD;
			const size_t pl = (size_t)(rest + auth_len - after - 1);
			if (!pl || pl > 5)
				return NC_SERVER_BAD;
			memcpy(port, after + 1, pl);
			port[pl] = '\0';
		}
	} else {
		const char *colon = memchr(rest, ':', auth_len);
		const size_t hl = colon ? (size_t)(colon - rest) : auth_len;
		if (!hl)
			return NC_SERVER_BAD;
		memcpy(host, rest, hl);
		host[hl] = '\0';
		for (size_t i = 0; i < hl; i++) {
			const unsigned char c = (unsigned char)host[i];
			if (!isalnum(c) && c != '-' && c != '.')
				return NC_SERVER_BAD;
			host[i] = (char)tolower(c);
		}
		if (host[0] == '.' || host[0] == '-' || host[hl - 1] == '-')
			return NC_SERVER_BAD;
		if (colon) {
			const size_t pl = auth_len - hl - 1;
			if (!pl || pl > 5)
				return NC_SERVER_BAD;
			memcpy(port, colon + 1, pl);
			port[pl] = '\0';
		}
	}
	if (port[0]) {
		long p = 0;
		for (const char *c = port; *c; c++) {
			if (!isdigit((unsigned char)*c))
				return NC_SERVER_BAD;
			p = p * 10 + (*c - '0');
		}
		if (p < 1 || p > 65535)
			return NC_SERVER_BAD;
		if ((https && p == 443) || (!https && p == 80))
			port[0] = '\0';
	}

	/* path: a sub-folder install ("/nextcloud"), cut before any web page path */
	char path[300] = "";
	if (slash) {
		if (strlen(slash) >= sizeof(path))
			return NC_SERVER_BAD;
		strcpy(path, slash);
		for (size_t i = 0; i < sizeof(web_paths) / sizeof(web_paths[0]); i++) {
			char *at = strstr(path, web_paths[i]);
			if (at)
				*at = '\0';
		}
		size_t pl = strlen(path);
		while (pl && path[pl - 1] == '/')
			path[--pl] = '\0';
		if (strstr(path, "//") || strstr(path, "/../") || strstr(path, "/./") ||
		    (pl >= 3 && strcmp(path + pl - 3, "/..") == 0) || (pl >= 2 && strcmp(path + pl - 2, "/.") == 0))
			return NC_SERVER_BAD;
	}

	if (!https && !is_loopback(host))
		return NC_SERVER_INSECURE;

	const int n =
		snprintf(out, size, "%s://%s%s%s%s", https ? "https" : "http", host, port[0] ? ":" : "", port, path);
	if (n < 0 || (size_t)n >= size) {
		if (size)
			out[0] = '\0';
		return NC_SERVER_BAD;
	}
	return NC_SERVER_OK;
}

/* "scheme://host:port" with the default port spelled out, lowercase; false if it isn't http(s) */
static bool origin_of(const char *url, char *out, size_t size)
{
	if (!url)
		return false;
	bool https;
	const char *rest;
	if (starts_with_ci(url, "https://")) {
		https = true;
		rest = url + 8;
	} else if (starts_with_ci(url, "http://")) {
		https = false;
		rest = url + 7;
	} else {
		return false;
	}
	size_t len = strcspn(rest, "/?#");
	if (!len || len > 255 || memchr(rest, '@', len))
		return false;
	char auth[260];
	memcpy(auth, rest, len);
	auth[len] = '\0';
	for (char *c = auth; *c; c++)
		*c = (char)tolower((unsigned char)*c);
	const char *close = strrchr(auth, ']');
	const char *colon = strrchr(auth, ':');
	const bool has_port = colon && (!close || colon > close);
	const int n = has_port ? snprintf(out, size, "%s://%s", https ? "https" : "http", auth)
			       : snprintf(out, size, "%s://%s:%d", https ? "https" : "http", auth, https ? 443 : 80);
	return n > 0 && (size_t)n < size;
}

bool nc_same_origin(const char *a, const char *b)
{
	char oa[300], ob[300];
	return origin_of(a, oa, sizeof(oa)) && origin_of(b, ob, sizeof(ob)) && strcmp(oa, ob) == 0;
}

/* ---- names and paths ------------------------------------------------------------------------------------------ */

#define NC_SEGMENT_MAX 120

static size_t utf8_len(unsigned char lead)
{
	if (lead < 0x80)
		return 1;
	if ((lead & 0xe0) == 0xc0)
		return 2;
	if ((lead & 0xf0) == 0xe0)
		return 3;
	if ((lead & 0xf8) == 0xf0)
		return 4;
	return 0; /* a continuation byte or invalid lead */
}

static bool reserved_windows_name(const char *s)
{
	static const char *const names[] = {"CON", "PRN", "AUX", "NUL"};
	size_t stem = strcspn(s, ".");
	for (size_t i = 0; i < 4; i++)
		if (stem == 3 && starts_with_ci(s, names[i]))
			return true;
	if (stem == 4 && (starts_with_ci(s, "COM") || starts_with_ci(s, "LPT")) && s[3] >= '1' && s[3] <= '9')
		return true;
	return false;
}

void nc_safe_segment(const char *name, const char *fallback, char *out, size_t size)
{
	if (!size)
		return;
	const size_t cap = size - 1 < NC_SEGMENT_MAX ? size - 1 : NC_SEGMENT_MAX;
	size_t o = 0;
	const unsigned char *s = (const unsigned char *)(name ? name : "");
	char tmp[NC_SEGMENT_MAX + 8];
	while (*s) {
		const unsigned char c = *s;
		size_t n = utf8_len(c);
		if (n == 0) {
			s++; /* a stray byte: dropped */
			continue;
		}
		bool whole = true;
		for (size_t k = 1; k < n; k++)
			if ((s[k] & 0xc0) != 0x80)
				whole = false;
		if (!whole) {
			s++;
			continue;
		}
		if (n == 1) {
			const bool bad = c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':' || c == '*' ||
					 c == '?' || c == '"' || c == '<' || c == '>' || c == '|';
			if (o + 1 > cap)
				break;
			tmp[o++] = bad ? '-' : (char)c;
		} else {
			if (o + n > cap)
				break;
			memcpy(tmp + o, s, n);
			o += n;
		}
		s += n;
	}
	tmp[o] = '\0';
	/* no leading or trailing spaces or dots (Windows drops them, "." and ".." mean something) */
	size_t start = 0;
	while (tmp[start] == ' ' || tmp[start] == '.')
		start++;
	size_t end = o;
	while (end > start && (tmp[end - 1] == ' ' || tmp[end - 1] == '.'))
		end--;
	tmp[end] = '\0';
	const char *result = tmp + start;
	if (!*result) {
		copy_str(out, size, fallback ? fallback : "");
		return;
	}
	if (reserved_windows_name(result)) {
		snprintf(out, size, "_%s", result);
		return;
	}
	copy_str(out, size, result);
}

void nc_clean_folder(const char *folder, char *out, size_t size)
{
	if (!size)
		return;
	out[0] = '\0';
	size_t pos = 0;
	const char *s = folder ? folder : "";
	while (*s) {
		const size_t len = strcspn(s, "/\\");
		if (len) {
			char seg[NC_SEGMENT_MAX * 2 + 8];
			char safe[NC_SEGMENT_MAX + 8];
			const size_t take = len < sizeof(seg) - 1 ? len : sizeof(seg) - 1;
			memcpy(seg, s, take);
			seg[take] = '\0';
			nc_safe_segment(seg, "", safe, sizeof(safe));
			if (safe[0]) {
				if (pos && !append(out, size, &pos, "/", 1))
					return;
				if (!append(out, size, &pos, safe, strlen(safe)))
					return;
			}
		}
		s += len;
		if (*s)
			s++;
	}
}

static bool valid_date(const char *d)
{
	if (!d || strlen(d) != 10 || d[4] != '-' || d[7] != '-')
		return false;
	for (int i = 0; i < 10; i++)
		if (i != 4 && i != 7 && !isdigit((unsigned char)d[i]))
			return false;
	return true;
}

const char *nc_base_name(const char *path)
{
	if (!path)
		return "";
	const char *base = path;
	for (const char *c = path; *c; c++)
		if (*c == '/' || *c == '\\')
			base = c + 1;
	return base;
}

bool nc_target_path(const char *folder, const char *profile, const char *date, enum nc_kind kind, const char *file_name,
		    char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	char file[NC_SEGMENT_MAX + 8];
	nc_safe_segment(file_name, "", file, sizeof(file));
	if (!file[0] || !valid_date(date))
		return false;
	char clean[600];
	nc_clean_folder(folder, clean, sizeof(clean));
	char prof[NC_SEGMENT_MAX + 8];
	nc_safe_segment(profile, "OBS", prof, sizeof(prof));
	const int n = snprintf(out, size, "%s%s%s/%s%s/%s", clean, clean[0] ? "/" : "", prof, date,
			       kind == NC_KIND_REPLAY ? "/Clips" : "", file);
	if (n < 0 || (size_t)n >= size) {
		if (size)
			out[0] = '\0';
		return false;
	}
	return true;
}

bool nc_url_escape_path(const char *path, char *out, size_t size)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t pos = 0;
	if (!size)
		return false;
	out[0] = '\0';
	for (const unsigned char *c = (const unsigned char *)path; *c; c++) {
		const bool keep = isalnum(*c) || *c == '-' || *c == '.' || *c == '_' || *c == '~' || *c == '/';
		if (keep) {
			const char ch = (char)*c;
			if (!append(out, size, &pos, &ch, 1))
				return false;
		} else {
			const char enc[3] = {'%', hex[*c >> 4], hex[*c & 15]};
			if (!append(out, size, &pos, enc, 3))
				return false;
		}
	}
	return true;
}

/* ---- WebDAV answers -------------------------------------------------------------------------------------------- */

/* Copies text up to the next '<', decoding the five XML entities and numeric ones below 128. */
static void xml_text(const char *p, const char *end, char *out, size_t size)
{
	size_t o = 0;
	while (p < end && *p != '<' && o + 1 < size) {
		if (*p == '&') {
			const char *semi = memchr(p, ';', (size_t)(end - p));
			if (semi && semi - p <= 10) {
				char ent[12];
				memcpy(ent, p + 1, (size_t)(semi - p - 1));
				ent[semi - p - 1] = '\0';
				char ch = 0;
				if (strcmp(ent, "amp") == 0)
					ch = '&';
				else if (strcmp(ent, "lt") == 0)
					ch = '<';
				else if (strcmp(ent, "gt") == 0)
					ch = '>';
				else if (strcmp(ent, "quot") == 0)
					ch = '"';
				else if (strcmp(ent, "apos") == 0)
					ch = '\'';
				else if (ent[0] == '#') {
					long v = ent[1] == 'x' ? strtol(ent + 2, NULL, 16) : strtol(ent + 1, NULL, 10);
					if (v > 0 && v < 128)
						ch = (char)v;
				}
				if (ch) {
					out[o++] = ch;
					p = semi + 1;
					continue;
				}
			}
		}
		out[o++] = *p++;
	}
	out[o] = '\0';
	/* trim */
	size_t s = 0;
	while (out[s] == ' ' || out[s] == '\n' || out[s] == '\r' || out[s] == '\t')
		s++;
	if (s)
		memmove(out, out + s, strlen(out + s) + 1);
	size_t l = strlen(out);
	while (l && (out[l - 1] == ' ' || out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == '\t'))
		out[--l] = '\0';
}

static int64_t parse_i64(const char *s)
{
	if (!*s)
		return -1;
	int64_t v = 0;
	for (; *s; s++) {
		if (!isdigit((unsigned char)*s))
			return -1;
		if (v > (INT64_MAX - 9) / 10)
			return -1;
		v = v * 10 + (*s - '0');
	}
	return v;
}

int nc_parse_propfind(const char *xml, size_t len, struct nc_dav_entry *entries, int max)
{
	const char *p = xml, *end = xml + len;
	bool multistatus = false, in_response = false, in_propstat = false;
	int count = 0;
	struct nc_dav_entry cur;
	struct {
		bool collection;
		int64_t content_length, oc_size;
		char etag[80];
		bool ok;
	} ps;
	memset(&cur, 0, sizeof(cur));
	memset(&ps, 0, sizeof(ps));

	while (p < end) {
		const char *lt = memchr(p, '<', (size_t)(end - p));
		if (!lt)
			break;
		const char *gt = memchr(lt, '>', (size_t)(end - lt));
		if (!gt)
			break;
		p = gt + 1;
		if (lt[1] == '?' || lt[1] == '!')
			continue;
		const bool closing = lt[1] == '/';
		const char *name = lt + (closing ? 2 : 1);
		size_t nlen = strcspn(name, " \t\r\n/>");
		if (name + nlen > gt)
			nlen = (size_t)(gt - name);
		const char *colon = memchr(name, ':', nlen);
		if (colon) {
			nlen -= (size_t)(colon + 1 - name);
			name = colon + 1;
		}
		const bool self_closing = !closing && gt > lt && gt[-1] == '/';
#define IS(tag) (nlen == sizeof(tag) - 1 && memcmp(name, tag, nlen) == 0)
		if (IS("multistatus")) {
			multistatus = true;
		} else if (IS("response")) {
			if (!closing && !self_closing) {
				in_response = true;
				memset(&cur, 0, sizeof(cur));
				cur.size = -1;
			} else if (closing && in_response) {
				if (count < max)
					entries[count] = cur;
				count++;
				in_response = false;
			}
		} else if (!in_response) {
			continue;
		} else if (IS("propstat")) {
			if (!closing) {
				in_propstat = true;
				memset(&ps, 0, sizeof(ps));
				ps.content_length = ps.oc_size = -1;
			} else {
				if (ps.ok) {
					cur.ok = true;
					cur.collection = cur.collection || ps.collection;
					if (ps.oc_size >= 0)
						cur.size = ps.oc_size;
					else if (ps.content_length >= 0)
						cur.size = ps.content_length;
					if (ps.etag[0])
						memcpy(cur.etag, ps.etag, sizeof(cur.etag));
				}
				in_propstat = false;
			}
		} else if (closing || self_closing) {
			if (in_propstat && IS("collection"))
				ps.collection = true;
		} else if (IS("href") && !in_propstat) {
			xml_text(p, end, cur.href, sizeof(cur.href));
		} else if (in_propstat) {
			char text[128];
			if (IS("collection")) {
				ps.collection = true;
			} else if (IS("getcontentlength")) {
				xml_text(p, end, text, sizeof(text));
				ps.content_length = parse_i64(text);
			} else if (IS("size")) {
				xml_text(p, end, text, sizeof(text));
				ps.oc_size = parse_i64(text);
			} else if (IS("getetag")) {
				xml_text(p, end, text, sizeof(text));
				char *t = text;
				size_t tl = strlen(t);
				if (tl >= 2 && t[0] == '"' && t[tl - 1] == '"') {
					t[tl - 1] = '\0';
					t++;
				}
				copy_str(ps.etag, sizeof(ps.etag), t);
			} else if (IS("status")) {
				xml_text(p, end, text, sizeof(text));
				ps.ok = strstr(text, " 200") != NULL;
			}
		}
#undef IS
	}
	return multistatus ? count : -1;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

void nc_href_name(const char *href, char *out, size_t size)
{
	if (!size)
		return;
	size_t len = strlen(href);
	while (len && href[len - 1] == '/')
		len--;
	size_t start = len;
	while (start && href[start - 1] != '/')
		start--;
	size_t o = 0;
	for (size_t i = start; i < len && o + 1 < size; i++) {
		if (href[i] == '%' && i + 2 < len && hexval(href[i + 1]) >= 0 && hexval(href[i + 2]) >= 0) {
			out[o++] = (char)(hexval(href[i + 1]) * 16 + hexval(href[i + 2]));
			i += 2;
		} else {
			out[o++] = href[i];
		}
	}
	out[o] = '\0';
}

/* ---- chunked upload v2 ------------------------------------------------------------------------------------------ */

int64_t nc_chunk_size(int64_t file_size)
{
	if (file_size <= NC_CHUNK_DEFAULT * NC_CHUNK_MAX_COUNT)
		return NC_CHUNK_DEFAULT;
	const int64_t mib = 1024 * 1024;
	int64_t c = (file_size + NC_CHUNK_MAX_COUNT - 1) / NC_CHUNK_MAX_COUNT;
	return (c + mib - 1) / mib * mib;
}

int nc_chunk_count(int64_t file_size, int64_t chunk_size)
{
	if (file_size <= 0 || chunk_size <= 0)
		return 1;
	return (int)((file_size + chunk_size - 1) / chunk_size);
}

void nc_chunk_name(int index, char out[16])
{
	snprintf(out, 16, "%05d", index);
}

int64_t nc_chunk_length(int64_t file_size, int64_t chunk_size, int index)
{
	const int count = nc_chunk_count(file_size, chunk_size);
	if (index < 1 || index > count || file_size <= 0)
		return 0;
	if (index < count)
		return chunk_size;
	return file_size - chunk_size * (int64_t)(count - 1);
}

int64_t nc_chunk_smaller(int64_t file_size, int64_t chunk_size)
{
	const int64_t mib = 1024 * 1024;
	int64_t floor = (file_size + NC_CHUNK_MAX_COUNT - 1) / NC_CHUNK_MAX_COUNT;
	floor = (floor + mib - 1) / mib * mib;
	if (floor < NC_CHUNK_MIN)
		floor = NC_CHUNK_MIN;
	int64_t next = chunk_size / 2;
	if (next < floor)
		next = floor;
	return next < chunk_size ? next : 0;
}

int nc_resume_from(const struct nc_dav_entry *entries, int n, int64_t file_size, int64_t chunk_size)
{
	const int count = nc_chunk_count(file_size, chunk_size);
	for (int i = 1; i <= count; i++) {
		char want[16];
		nc_chunk_name(i, want);
		const int64_t len = nc_chunk_length(file_size, chunk_size, i);
		bool have = false;
		for (int k = 0; k < n && !have; k++) {
			char name[64];
			nc_href_name(entries[k].href, name, sizeof(name));
			have = !entries[k].collection && entries[k].ok && strcmp(name, want) == 0 &&
			       entries[k].size == len;
		}
		if (!have)
			return i;
	}
	return count + 1;
}

/* ---- verification and deleting ---------------------------------------------------------------------------------- */

enum nc_verify nc_verify(int64_t local_size, const char *local_sha256, int64_t remote_size, const char *remote_sha256)
{
	if (remote_size < 0)
		return NC_VERIFY_MISSING;
	if (remote_size != local_size)
		return NC_VERIFY_SIZE;
	if (!local_sha256 || !remote_sha256 || strlen(local_sha256) != 64 || strlen(remote_sha256) != 64)
		return NC_VERIFY_HASH;
	for (int i = 0; i < 64; i++)
		if (tolower((unsigned char)local_sha256[i]) != tolower((unsigned char)remote_sha256[i]))
			return NC_VERIFY_HASH;
	return NC_VERIFY_OK;
}

enum nc_found nc_found_at_target(const char *our_etag, int64_t chunk_size, int64_t local_size, const char *remote_etag,
				 int64_t remote_size)
{
	if (our_etag && *our_etag)
		return remote_etag && strcmp(our_etag, remote_etag) == 0 && remote_size == local_size ? NC_FOUND_OURS
												      : NC_FOUND_TAKEN;
	if (chunk_size > 0 && local_size >= NC_CHUNK_MIN && remote_size == local_size)
		return NC_FOUND_CHECK;
	return NC_FOUND_TAKEN;
}

bool nc_may_delete(bool verified, int64_t hashed_size, int64_t hashed_mtime, int64_t now_size, int64_t now_mtime)
{
	return verified && hashed_size >= 0 && hashed_mtime > 0 && now_size == hashed_size && now_mtime == hashed_mtime;
}

/* ---- waiting ---------------------------------------------------------------------------------------------------- */

int64_t nc_retry_ms(unsigned failures, int retry_after_s)
{
	int64_t ms = 5000;
	for (unsigned i = 1; i < failures && ms < 600000; i++)
		ms *= 2;
	if (ms > 600000)
		ms = 600000;
	if (retry_after_s > 0) {
		const int64_t ra = (int64_t)(retry_after_s > 3600 ? 3600 : retry_after_s) * 1000;
		if (ra > ms)
			ms = ra;
	}
	return ms;
}

/* ---- the queue -------------------------------------------------------------------------------------------------- */

static const char *const state_names[NC_ST_COUNT] = {
	[NC_ST_SETTLING] = "settling",   [NC_ST_QUEUED] = "queued",       [NC_ST_HASHING] = "hashing",
	[NC_ST_UPLOADING] = "uploading", [NC_ST_VERIFYING] = "verifying", [NC_ST_VERIFIED] = "verified",
	[NC_ST_KEPT] = "kept",           [NC_ST_DELETED] = "deleted",     [NC_ST_FAILED] = "failed",
};

const char *nc_state_name(enum nc_state s)
{
	return s >= 0 && s < NC_ST_COUNT ? state_names[s] : "?";
}

bool nc_state_from_name(const char *name, enum nc_state *out)
{
	if (!name)
		return false;
	for (int i = 0; i < NC_ST_COUNT; i++)
		if (strcmp(name, state_names[i]) == 0) {
			*out = (enum nc_state)i;
			return true;
		}
	return false;
}

bool nc_state_done(enum nc_state s)
{
	return s == NC_ST_KEPT || s == NC_ST_DELETED;
}

void nc_item_free(struct nc_item *item)
{
	if (!item)
		return;
	free(item->path);
	free(item->target);
	item->path = item->target = NULL;
}

void nc_items_free(struct nc_item *items, size_t n)
{
	for (size_t i = 0; i < n; i++)
		nc_item_free(&items[i]);
	free(items);
}

static bool is_hex_id(const char *s, size_t len)
{
	if (!s || strlen(s) != len)
		return false;
	for (size_t i = 0; i < len; i++)
		if (!isxdigit((unsigned char)s[i]))
			return false;
	return true;
}

char *nc_journal_print(const struct nc_item *items, size_t n)
{
	cj *root = cj_new_object();
	cj_set_int(root, "version", 1);
	cj *arr = cj_set(root, "items", cj_new_array());
	for (size_t i = 0; i < n; i++) {
		const struct nc_item *it = &items[i];
		cj *o = cj_new_object();
		cj_set_str(o, "id", it->id);
		cj_set_str(o, "path", it->path ? it->path : "");
		cj_set_str(o, "kind", it->kind == NC_KIND_REPLAY ? "replay" : "recording");
		cj_set_str(o, "target", it->target ? it->target : "");
		cj_set_int(o, "size", it->size);
		cj_set_int(o, "mtime", it->mtime);
		cj_set_str(o, "sha256", it->sha256);
		cj_set_int(o, "chunk_size", it->chunk_size);
		cj_set_str(o, "etag", it->etag);
		cj_set_str(o, "state", nc_state_name(it->state));
		cj_set_int(o, "failures", it->failures);
		cj_set_int(o, "next_try", it->next_try);
		cj_set_int(o, "added", it->added);
		cj_set_str(o, "error", it->error);
		cj_append(arr, o);
	}
	char *text = cj_print(root, true);
	cj_free(root);
	if (!text)
		return NULL;
	/* cj_print's buffer is freed with cj_free_str; hand back a plain malloc'd copy */
	char *copy = malloc(strlen(text) + 1);
	if (copy)
		strcpy(copy, text);
	cj_free_str(text);
	return copy;
}

static char *dup_str(const char *s)
{
	char *d = malloc(strlen(s) + 1);
	if (d)
		strcpy(d, s);
	return d;
}

bool nc_journal_parse(const char *text, size_t len, struct nc_item **items, size_t *n)
{
	*items = NULL;
	*n = 0;
	cj *root = cj_parse(text, len, NULL, 0);
	if (!root)
		return false;
	const cj *arr = cj_get(root, "items");
	const size_t count = cj_is_array(arr) ? cj_size(arr) : 0;
	struct nc_item *out = count ? calloc(count, sizeof(*out)) : NULL;
	size_t k = 0;
	for (size_t i = 0; i < count && out; i++) {
		const cj *o = cj_at(arr, i);
		const char *id = cj_get_str(o, "id");
		const char *path = cj_get_str(o, "path");
		const char *target = cj_get_str(o, "target");
		enum nc_state st;
		if (!is_hex_id(id, 32) || !path || !*path || !target || !*target ||
		    !nc_state_from_name(cj_get_str(o, "state"), &st))
			continue;
		struct nc_item *it = &out[k];
		memcpy(it->id, id, 33);
		it->path = dup_str(path);
		it->target = dup_str(target);
		if (!it->path || !it->target) {
			nc_item_free(it);
			continue;
		}
		const char *kind = cj_get_str(o, "kind");
		it->kind = kind && strcmp(kind, "replay") == 0 ? NC_KIND_REPLAY : NC_KIND_RECORDING;
		it->size = cj_get_int(o, "size", -1);
		it->mtime = cj_get_int(o, "mtime", 0);
		const char *sha = cj_get_str(o, "sha256");
		if (is_hex_id(sha, 64))
			memcpy(it->sha256, sha, 65);
		it->chunk_size = cj_get_int(o, "chunk_size", 0);
		if (it->chunk_size < 0)
			it->chunk_size = 0;
		const char *etag = cj_get_str(o, "etag");
		if (etag && strlen(etag) < sizeof(it->etag) && !strpbrk(etag, "\"\r\n"))
			strcpy(it->etag, etag);
		it->state = st;
		const int64_t f = cj_get_int(o, "failures", 0);
		it->failures = f < 0 ? 0 : f > 1000 ? 1000 : (unsigned)f;
		it->next_try = cj_get_int(o, "next_try", 0);
		it->added = cj_get_int(o, "added", 0);
		const char *err = cj_get_str(o, "error");
		copy_str(it->error, sizeof(it->error), err && strlen(err) < sizeof(it->error) ? err : "");
		k++;
	}
	cj_free(root);
	if (!k) {
		free(out);
		out = NULL;
	}
	*items = out;
	*n = k;
	return true;
}

size_t nc_journal_prune(struct nc_item *items, size_t *n, int64_t now_ms)
{
	const int64_t week = 7ll * 24 * 3600 * 1000;
	size_t w = 0, dropped = 0;
	for (size_t r = 0; r < *n; r++) {
		if (nc_state_done(items[r].state) && items[r].added + week < now_ms) {
			nc_item_free(&items[r]);
			dropped++;
			continue;
		}
		if (w != r)
			items[w] = items[r];
		w++;
	}
	*n = w;
	return dropped;
}

/* ---- files ------------------------------------------------------------------------------------------------------ */

bool nc_file_stat(const char *path, int64_t *size, int64_t *mtime)
{
	if (!path || !*path)
		return false;
#ifdef _WIN32
	wchar_t wpath[MAX_PATH * 4];
	if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, (int)(sizeof(wpath) / sizeof(*wpath))))
		return false;
	struct _stat64 st;
	if (_wstat64(wpath, &st) != 0 || !(st.st_mode & _S_IFREG))
		return false;
#else
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
		return false;
#endif
	if (size)
		*size = (int64_t)st.st_size;
	if (mtime)
		*mtime = (int64_t)st.st_mtime;
	return true;
}
