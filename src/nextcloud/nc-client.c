/*
 * Nextcloud uploads: the calls to a Nextcloud server (nc-client.h). C only, libcurl, no libobs.
 */

#include "nc-client.h"
#include "nc-core.h"

#include "../show/json.h"
#include "../show/sha256.h"
#include "../show/show-fs.h"

#include <curl/curl.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NC_USER_AGENT "CTD OBS"
#define NC_MAX_ANSWER (8u * 1024 * 1024) /* a PROPFIND of 10000 chunks is about 3 MB */

static int64_t file_seek(FILE *f, int64_t offset)
{
#ifdef _WIN32
	return _fseeki64(f, offset, SEEK_SET);
#else
	return fseeko(f, (off_t)offset, SEEK_SET);
#endif
}

/* ---- one request ------------------------------------------------------------------------------------------------ */

struct req {
	const char *method; /* "GET", "POST", "PUT", "MKCOL", "PROPFIND", "MOVE", "DELETE" */
	const char *url;
	bool auth; /* send the app password */
	struct curl_slist *headers;
	const char *body; /* request body for POST / PROPFIND, or NULL */
	/* a PUT from a file range */
	FILE *file;
	int64_t file_left;
	bool io_failed;
	/* the answer: kept in memory, or hashed and counted (read back) */
	char *answer;
	size_t answer_len;
	bool answer_too_big;
	struct sha256_ctx *sha;
	int64_t received;
	/* progress */
	nc_progress_cb progress;
	void *opaque;
	int64_t progress_base, progress_total;
	bool long_wait; /* MOVE: the server may assemble for minutes without sending a byte */
	bool oc_etag_seen;
	struct nc_conn *conn;
	int (*interrupt)(void *);
	void *iopaque;
};

static size_t on_write(char *data, size_t size, size_t count, void *opaque)
{
	struct req *r = opaque;
	const size_t n = size * count;
	if (r->sha) {
		sha256_update(r->sha, data, n);
		r->received += (int64_t)n;
		if (r->progress)
			r->progress(r->opaque, r->received, r->progress_total);
		return n;
	}
	if (r->answer_len + n > NC_MAX_ANSWER) {
		r->answer_too_big = true;
		return 0;
	}
	char *grown = realloc(r->answer, r->answer_len + n + 1);
	if (!grown)
		return 0;
	r->answer = grown;
	memcpy(r->answer + r->answer_len, data, n);
	r->answer_len += n;
	r->answer[r->answer_len] = '\0';
	return n;
}

static size_t on_read(char *data, size_t size, size_t count, void *opaque)
{
	struct req *r = opaque;
	size_t want = size * count;
	if ((int64_t)want > r->file_left)
		want = (size_t)r->file_left;
	if (!want)
		return 0;
	const size_t got = fread(data, 1, want, r->file);
	if (got != want) {
		r->io_failed = true;
		return CURL_READFUNC_ABORT;
	}
	r->file_left -= (int64_t)got;
	return got;
}

static bool strncasecmp_ascii(const char *s, const char *prefix, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (tolower((unsigned char)s[i]) != prefix[i])
			return false;
	return true;
}

static size_t on_header(char *line, size_t size, size_t count, void *opaque)
{
	struct req *r = opaque;
	const size_t n = size * count;
	static const char ra[] = "retry-after:";
	if (r->conn) {
		/* OC-ETag (Nextcloud's, never weakened by a proxy) is preferred; ETag otherwise */
		const bool oc = n > 8 && strncasecmp_ascii(line, "oc-etag:", 8);
		const bool plain = n > 5 && strncasecmp_ascii(line, "etag:", 5);
		if (oc || (plain && !r->oc_etag_seen)) {
			const char *v = line + (oc ? 8 : 5);
			const char *end = line + n;
			while (v < end && (*v == ' ' || *v == '\t'))
				v++;
			if (end - v >= 2 && v[0] == 'W' && v[1] == '/')
				v += 2; /* a weak tag: the same value as PROPFIND's */
			if (v < end && *v == '"')
				v++;
			size_t len = 0;
			while (v + len < end && v[len] != '"' && v[len] != '\r' && v[len] != '\n')
				len++;
			if (len && len < sizeof(r->conn->etag)) {
				memcpy(r->conn->etag, v, len);
				r->conn->etag[len] = '\0';
				if (oc)
					r->oc_etag_seen = true;
			}
		}
	}
	if (n > sizeof(ra) && r->conn) {
		bool match = true;
		for (size_t i = 0; i < sizeof(ra) - 1 && match; i++)
			match = tolower((unsigned char)line[i]) == ra[i];
		if (match) {
			char v[32];
			size_t k = 0;
			for (size_t i = sizeof(ra) - 1; i < n && k + 1 < sizeof(v); i++)
				if (isdigit((unsigned char)line[i]))
					v[k++] = line[i];
			v[k] = '\0';
			if (k && k < 7)
				r->conn->retry_after_s = atoi(v);
		}
	}
	return n;
}

static int on_progress(void *opaque, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
	(void)dltotal;
	(void)dlnow;
	(void)ultotal;
	struct req *r = opaque;
	if (r->interrupt && r->interrupt(r->iopaque))
		return 1;
	if (r->file && r->progress)
		r->progress(r->opaque, r->progress_base + (int64_t)ulnow, r->progress_total);
	return 0;
}

static enum nc_result result_from(CURLcode res, long code, const struct req *r)
{
	switch (res) {
	case CURLE_OK:
	case CURLE_HTTP_RETURNED_ERROR:
		break;
	case CURLE_ABORTED_BY_CALLBACK:
		return NC_ABORTED;
	case CURLE_READ_ERROR:
		return r->io_failed ? NC_LOCAL_FILE : NC_UNREACHABLE;
	case CURLE_WRITE_ERROR:
		return r->answer_too_big ? NC_BAD_ANSWER : NC_UNREACHABLE;
	case CURLE_PEER_FAILED_VERIFICATION:
	case CURLE_SSL_CONNECT_ERROR:
	case CURLE_SSL_CERTPROBLEM:
	case CURLE_SSL_CACERT_BADFILE:
	case CURLE_SSL_ISSUER_ERROR:
		return NC_TLS;
	case CURLE_UNSUPPORTED_PROTOCOL:
	case CURLE_URL_MALFORMAT:
		return NC_BAD_ANSWER;
	default:
		return NC_UNREACHABLE;
	}
	if (code >= 200 && code < 300)
		return NC_OK;
	if (code >= 300 && code < 400)
		return NC_BAD_ANSWER; /* a redirect: never followed */
	switch (code) {
	case 401:
		return NC_AUTH;
	case 403:
		return NC_FORBIDDEN;
	case 404:
		return NC_NOT_FOUND;
	case 409:
		return NC_CONFLICT;
	case 412:
		return NC_EXISTS;
	case 413:
		return NC_TOO_LARGE;
	case 423:
		return NC_LOCKED;
	case 429:
	case 503:
		return NC_BUSY;
	case 507:
		return NC_NO_SPACE;
	}
	if (code >= 500)
		return NC_SERVER;
	return NC_BAD_ANSWER;
}

static enum nc_result perform(struct req *r)
{
	CURL *curl = curl_easy_init();
	if (!curl)
		return NC_UNREACHABLE;
	struct nc_conn *c = r->conn;
	if (c) {
		c->http_code = 0;
		c->retry_after_s = 0;
		c->etag[0] = '\0';
	}

	r->headers = curl_slist_append(r->headers, "User-Agent: " NC_USER_AGENT);
	curl_easy_setopt(curl, CURLOPT_URL, r->url);
	curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, r->method);
#if LIBCURL_VERSION_NUM >= 0x075500
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
	if (r->long_wait) {
		curl_easy_setopt(curl, CURLOPT_TIMEOUT, 3600L);
	} else {
		curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L); /* stalled: no byte for 60 s */
		curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
	}
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, r->sha ? 1L : 0L); /* never hash an error page */
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_write);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, r);
	curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
	curl_easy_setopt(curl, CURLOPT_HEADERDATA, r);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, r);
	if (r->auth && c) {
		curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC);
		curl_easy_setopt(curl, CURLOPT_USERNAME, c->login);
		curl_easy_setopt(curl, CURLOPT_PASSWORD, c->password);
	}
	if (r->file) {
		curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
		curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
		curl_easy_setopt(curl, CURLOPT_READFUNCTION, on_read);
		curl_easy_setopt(curl, CURLOPT_READDATA, r);
		curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)r->file_left);
		curl_easy_setopt(curl, CURLOPT_EXPECT_100_TIMEOUT_MS, 3000L);
		r->headers = curl_slist_append(r->headers, "Content-Type: application/octet-stream");
		if (c && c->max_send_rate > 0)
			curl_easy_setopt(curl, CURLOPT_MAX_SEND_SPEED_LARGE, (curl_off_t)c->max_send_rate);
	} else if (r->body) {
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, r->body);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(r->body));
	}
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, r->headers);

	const CURLcode res = curl_easy_perform(curl);
	long code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(curl);
	curl_slist_free_all(r->headers);
	r->headers = NULL;
	if (c)
		c->http_code = code;
	return result_from(res, code, r);
}

static void req_done(struct req *r)
{
	free(r->answer);
	r->answer = NULL;
	r->answer_len = 0;
}

/* ---- URLs ------------------------------------------------------------------------------------------------------- */

/* server + prefix + escaped(path) */
static bool make_url(char *out, size_t size, const char *server, const char *prefix, const char *path)
{
	char esc[3072];
	if (!nc_url_escape_path(path ? path : "", esc, sizeof(esc)))
		return false;
	const int n = snprintf(out, size, "%s%s%s", server, prefix, esc);
	return n > 0 && (size_t)n < size;
}

static bool files_url(const struct nc_conn *c, const char *path, char *out, size_t size)
{
	char user[600];
	if (!c->user || !*c->user || strchr(c->user, '/') || !nc_url_escape_path(c->user, user, sizeof(user)))
		return false;
	char prefix[700];
	snprintf(prefix, sizeof(prefix), "/remote.php/dav/files/%s/", user);
	return make_url(out, size, c->server, prefix, path);
}

static bool uploads_url(const struct nc_conn *c, const char *upload_id, const char *chunk, char *out, size_t size)
{
	char user[600];
	if (!c->user || !*c->user || strchr(c->user, '/') || !nc_url_escape_path(c->user, user, sizeof(user)))
		return false;
	for (const char *p = upload_id; *p; p++)
		if (!isxdigit((unsigned char)*p))
			return false;
	const int n = snprintf(out, size, "%s/remote.php/dav/uploads/%s/%s%s%s", c->server, user, upload_id,
			       chunk ? "/" : "", chunk ? chunk : "");
	return n > 0 && (size_t)n < size;
}

static struct curl_slist *header(struct curl_slist *list, const char *name, const char *value)
{
	char line[3500];
	snprintf(line, sizeof(line), "%s: %s", name, value);
	return curl_slist_append(list, line);
}

static struct curl_slist *header_i64(struct curl_slist *list, const char *name, int64_t value)
{
	char v[32];
	snprintf(v, sizeof(v), "%lld", (long long)value);
	return header(list, name, v);
}

/* ---- signing in --------------------------------------------------------------------------------------------------- */

static bool copy_field(char *out, size_t size, const char *s)
{
	if (!s || !*s || strlen(s) >= size)
		return false;
	strcpy(out, s);
	return true;
}

enum nc_result nc_login_start(const char *server, struct nc_login *out, int (*interrupt)(void *), void *opaque)
{
	memset(out, 0, sizeof(*out));
	char url[1100];
	snprintf(url, sizeof(url), "%s/index.php/login/v2", server);
	struct req r = {.method = "POST", .url = url, .body = "", .interrupt = interrupt, .iopaque = opaque};
	r.headers = curl_slist_append(NULL, "Accept: application/json");
	enum nc_result res = perform(&r);
	if (res == NC_OK) {
		cj *j = r.answer ? cj_parse(r.answer, r.answer_len, NULL, 0) : NULL;
		const cj *poll = cj_get(j, "poll");
		if (!copy_field(out->login_url, sizeof(out->login_url), cj_get_str(j, "login")) ||
		    !copy_field(out->poll_endpoint, sizeof(out->poll_endpoint), cj_get_str(poll, "endpoint")) ||
		    !copy_field(out->poll_token, sizeof(out->poll_token), cj_get_str(poll, "token")) ||
		    !nc_same_origin(server, out->login_url) || !nc_same_origin(server, out->poll_endpoint))
			res = NC_BAD_ANSWER; /* not a Nextcloud, or one that sends us elsewhere */
		cj_free(j);
	}
	req_done(&r);
	if (res != NC_OK)
		memset(out, 0, sizeof(*out));
	return res;
}

enum nc_result nc_login_poll(const char *server, const struct nc_login *login, struct nc_credentials *out,
			     int (*interrupt)(void *), void *opaque)
{
	memset(out, 0, sizeof(*out));
	if (!nc_same_origin(server, login->poll_endpoint))
		return NC_BAD_ANSWER;
	CURL *esc_handle = curl_easy_init();
	char *tok = esc_handle ? curl_easy_escape(esc_handle, login->poll_token, 0) : NULL;
	char body[800];
	snprintf(body, sizeof(body), "token=%s", tok ? tok : "");
	curl_free(tok);
	if (esc_handle)
		curl_easy_cleanup(esc_handle);
	struct req r = {.method = "POST",
			.url = login->poll_endpoint,
			.body = body,
			.interrupt = interrupt,
			.iopaque = opaque};
	r.headers = curl_slist_append(NULL, "Accept: application/json");
	r.headers = curl_slist_append(r.headers, "Content-Type: application/x-www-form-urlencoded");
	enum nc_result res = perform(&r);
	if (res == NC_NOT_FOUND) {
		res = NC_PENDING; /* not allowed yet */
	} else if (res == NC_OK) {
		cj *j = r.answer ? cj_parse(r.answer, r.answer_len, NULL, 0) : NULL;
		const char *srv = cj_get_str(j, "server");
		const bool got = copy_field(out->login, sizeof(out->login), cj_get_str(j, "loginName")) &&
				 copy_field(out->app_password, sizeof(out->app_password), cj_get_str(j, "appPassword"));
		if (!got || (srv && !nc_same_origin(server, srv))) {
			res = NC_BAD_ANSWER;
			if (got) {
				/* the typed server handed out an app password nobody will use: revoke it there */
				struct nc_conn rc = {.server = server,
						     .login = out->login,
						     .password = out->app_password,
						     .interrupt = interrupt,
						     .opaque = opaque};
				nc_revoke(&rc);
			}
		}
		cj_free(j);
	}
	memset(body, 0, sizeof(body));
	if (r.answer)
		memset(r.answer, 0, r.answer_len); /* it held the app password */
	req_done(&r);
	if (res != NC_OK)
		memset(out, 0, sizeof(*out));
	return res;
}

enum nc_result nc_whoami(struct nc_conn *c, char *user_id, size_t id_size, char *display, size_t display_size)
{
	if (id_size)
		user_id[0] = '\0';
	if (display_size)
		display[0] = '\0';
	char url[1100];
	snprintf(url, sizeof(url), "%s/ocs/v2.php/cloud/user?format=json", c->server);
	struct req r =
		{.method = "GET", .url = url, .auth = true, .conn = c, .interrupt = c->interrupt, .iopaque = c->opaque};
	r.headers = curl_slist_append(NULL, "OCS-APIRequest: true");
	r.headers = curl_slist_append(r.headers, "Accept: application/json");
	enum nc_result res = perform(&r);
	if (res == NC_OK) {
		cj *j = r.answer ? cj_parse(r.answer, r.answer_len, NULL, 0) : NULL;
		const cj *data = cj_get(cj_get(j, "ocs"), "data");
		const char *id = cj_get_str(data, "id");
		const char *name = cj_get_str(data, "display-name");
		if (!name)
			name = cj_get_str(data, "displayname");
		if (!copy_field(user_id, id_size, id) || strchr(id, '/'))
			res = NC_BAD_ANSWER;
		else if (name && strlen(name) < display_size)
			strcpy(display, name);
		cj_free(j);
	}
	req_done(&r);
	return res;
}

enum nc_result nc_revoke(struct nc_conn *c)
{
	char url[1100];
	snprintf(url, sizeof(url), "%s/ocs/v2.php/core/apppassword", c->server);
	struct req r = {.method = "DELETE",
			.url = url,
			.auth = true,
			.conn = c,
			.interrupt = c->interrupt,
			.iopaque = c->opaque};
	r.headers = curl_slist_append(NULL, "OCS-APIRequest: true");
	const enum nc_result res = perform(&r);
	req_done(&r);
	return res;
}

/* ---- files ------------------------------------------------------------------------------------------------------- */

enum nc_result nc_mkdirs(struct nc_conn *c, const char *dir)
{
	char prefix[2048];
	size_t pos = 0;
	const char *s = dir;
	while (*s) {
		const size_t len = strcspn(s, "/");
		if (len) {
			if (pos + len + 2 >= sizeof(prefix))
				return NC_BAD_ANSWER;
			if (pos)
				prefix[pos++] = '/';
			memcpy(prefix + pos, s, len);
			pos += len;
			prefix[pos] = '\0';
			char url[3300];
			if (!files_url(c, prefix, url, sizeof(url)))
				return NC_BAD_ANSWER;
			struct req r = {.method = "MKCOL",
					.url = url,
					.auth = true,
					.conn = c,
					.interrupt = c->interrupt,
					.iopaque = c->opaque};
			enum nc_result res = perform(&r);
			req_done(&r);
			if (res != NC_OK && c->http_code != 405) /* 405: it exists */
				return res;
		}
		s += len;
		if (*s)
			s++;
	}
	return NC_OK;
}

static const char propfind_body[] = "<?xml version=\"1.0\"?><d:propfind xmlns:d=\"DAV:\" "
				    "xmlns:oc=\"http://owncloud.org/ns\"><d:prop><d:resourcetype/>"
				    "<d:getcontentlength/><d:getetag/><oc:size/></d:prop></d:propfind>";

/* PROPFIND url at depth; *entries is malloc'd (free it) */
static enum nc_result propfind(struct nc_conn *c, const char *url, int depth, struct nc_dav_entry **entries, int *n)
{
	*entries = NULL;
	*n = 0;
	struct req r = {.method = "PROPFIND",
			.url = url,
			.auth = true,
			.body = propfind_body,
			.conn = c,
			.interrupt = c->interrupt,
			.iopaque = c->opaque};
	r.headers = curl_slist_append(NULL, depth ? "Depth: 1" : "Depth: 0");
	r.headers = curl_slist_append(r.headers, "Content-Type: application/xml; charset=utf-8");
	enum nc_result res = perform(&r);
	if (res == NC_OK) {
		if (c->http_code != 207 || !r.answer) {
			res = NC_BAD_ANSWER;
		} else {
			int count = nc_parse_propfind(r.answer, r.answer_len, NULL, 0);
			if (count < 0) {
				res = NC_BAD_ANSWER;
			} else if (count > 0) {
				*entries = calloc((size_t)count, sizeof(**entries));
				if (!*entries)
					res = NC_BAD_ANSWER;
				else
					*n = nc_parse_propfind(r.answer, r.answer_len, *entries, count);
			}
		}
	}
	req_done(&r);
	return res;
}

enum nc_result nc_stat(struct nc_conn *c, const char *path, int64_t *size, bool *is_dir, char etag[80])
{
	*size = -1;
	if (is_dir)
		*is_dir = false;
	if (etag)
		etag[0] = '\0';
	char url[3300];
	if (!files_url(c, path, url, sizeof(url)))
		return NC_BAD_ANSWER;
	struct nc_dav_entry *e = NULL;
	int n = 0;
	enum nc_result res = propfind(c, url, 0, &e, &n);
	if (res == NC_OK) {
		if (n < 1 || !e[0].ok) {
			res = NC_NOT_FOUND;
		} else {
			*size = e[0].collection ? 0 : e[0].size;
			if (is_dir)
				*is_dir = e[0].collection;
			if (etag)
				snprintf(etag, 80, "%s", e[0].etag);
			if (!e[0].collection && e[0].size < 0)
				res = NC_BAD_ANSWER;
		}
	}
	free(e);
	return res;
}

enum nc_result nc_delete(struct nc_conn *c, const char *path, const char *etag)
{
	char url[3300];
	if (!etag || !*etag || strpbrk(etag, "\"\r\n") || !files_url(c, path, url, sizeof(url)))
		return NC_BAD_ANSWER;
	struct req r = {.method = "DELETE",
			.url = url,
			.auth = true,
			.conn = c,
			.interrupt = c->interrupt,
			.iopaque = c->opaque};
	char cond[120];
	snprintf(cond, sizeof(cond), "If-Match: \"%s\"", etag);
	r.headers = curl_slist_append(NULL, cond); /* only this exact file */
	const enum nc_result res = perform(&r);
	req_done(&r);
	return res;
}

static bool local_unchanged(const struct nc_upload *up)
{
	int64_t size, mtime;
	return nc_file_stat(up->local_path, &size, &mtime) && size == up->size && mtime == up->mtime;
}

/* PUT [offset, offset + len) of the open file to url */
static enum nc_result put_range(struct nc_conn *c, const char *url, FILE *f, int64_t offset, int64_t len,
				struct curl_slist *headers, const struct nc_upload *up)
{
	if (file_seek(f, offset) != 0) {
		curl_slist_free_all(headers);
		return NC_LOCAL_FILE;
	}
	struct req r = {.method = "PUT",
			.url = url,
			.auth = true,
			.headers = headers,
			.file = f,
			.file_left = len,
			.progress = up->progress,
			.opaque = up->opaque,
			.progress_base = offset,
			.progress_total = up->size,
			.conn = c,
			.interrupt = c->interrupt,
			.iopaque = c->opaque};
	const enum nc_result res = perform(&r);
	req_done(&r);
	return res;
}

enum nc_result nc_upload_file(struct nc_conn *c, const struct nc_upload *up)
{
	if (!local_unchanged(up))
		return NC_CHANGED;
	char dest[3300];
	if (!files_url(c, up->target, dest, sizeof(dest)))
		return NC_BAD_ANSWER;
	FILE *f = sfs_fopen(up->local_path, "rb");
	if (!f)
		return NC_LOCAL_FILE;
	enum nc_result res;

	if (up->size < NC_CHUNK_MIN) {
		/* one PUT */
		struct curl_slist *h = header_i64(NULL, "OC-Total-Length", up->size);
		h = header_i64(h, "X-OC-Mtime", up->mtime);
		h = curl_slist_append(h, "If-None-Match: *"); /* never replaces a file */
		res = put_range(c, dest, f, 0, up->size, h, up);
		fclose(f);
		if (res == NC_OK && !local_unchanged(up))
			res = NC_CHANGED;
		return res;
	}

	/* chunked upload v2: find out what the upload folder already holds */
	char dir[1200];
	if (!uploads_url(c, up->upload_id, NULL, dir, sizeof(dir))) {
		fclose(f);
		return NC_BAD_ANSWER;
	}
	struct nc_dav_entry *e = NULL;
	int n = 0;
	res = propfind(c, dir, 1, &e, &n);
	if (res == NC_NOT_FOUND) {
		struct req r = {.method = "MKCOL",
				.url = dir,
				.auth = true,
				.conn = c,
				.interrupt = c->interrupt,
				.iopaque = c->opaque};
		r.headers = header(NULL, "Destination", dest);
		res = perform(&r);
		req_done(&r);
		n = 0;
	}
	if (res != NC_OK) {
		free(e);
		fclose(f);
		return res;
	}
	const int count = nc_chunk_count(up->size, up->chunk_size);
	int next = nc_resume_from(e, n, up->size, up->chunk_size);
	free(e);

	for (int i = next; i <= count; i++) {
		if (c->interrupt && c->interrupt(c->opaque)) {
			fclose(f);
			return NC_ABORTED;
		}
		if (!local_unchanged(up)) {
			fclose(f);
			return NC_CHANGED;
		}
		char name[16], url[1300];
		nc_chunk_name(i, name);
		if (!uploads_url(c, up->upload_id, name, url, sizeof(url))) {
			fclose(f);
			return NC_BAD_ANSWER;
		}
		struct curl_slist *h = header(NULL, "Destination", dest);
		h = header_i64(h, "OC-Total-Length", up->size);
		const int64_t offset = up->chunk_size * (int64_t)(i - 1);
		res = put_range(c, url, f, offset, nc_chunk_length(up->size, up->chunk_size, i), h, up);
		if (res != NC_OK) {
			fclose(f);
			return res;
		}
	}
	fclose(f);
	if (!local_unchanged(up))
		return NC_CHANGED;

	/* assemble */
	char src[1300];
	if (!uploads_url(c, up->upload_id, ".file", src, sizeof(src)))
		return NC_BAD_ANSWER;
	struct req r = {.method = "MOVE",
			.url = src,
			.auth = true,
			.long_wait = true,
			.conn = c,
			.interrupt = c->assembly_interrupt, /* not a pause: see struct nc_conn */
			.iopaque = c->opaque};
	r.headers = header(NULL, "Destination", dest);
	r.headers = header_i64(r.headers, "OC-Total-Length", up->size);
	r.headers = header_i64(r.headers, "X-OC-Mtime", up->mtime);
	r.headers = curl_slist_append(r.headers, "Overwrite: F"); /* never replaces a file: 412 instead */
	res = perform(&r);
	req_done(&r);
	return res;
}

enum nc_result nc_upload_abandon(struct nc_conn *c, const char *upload_id)
{
	char dir[1200];
	if (!uploads_url(c, upload_id, NULL, dir, sizeof(dir)))
		return NC_BAD_ANSWER;
	struct req r = {.method = "DELETE",
			.url = dir,
			.auth = true,
			.conn = c,
			.interrupt = c->interrupt,
			.iopaque = c->opaque};
	enum nc_result res = perform(&r);
	req_done(&r);
	return res == NC_NOT_FOUND ? NC_OK : res;
}

enum nc_result nc_read_back(struct nc_conn *c, const char *path, char sha256[65], int64_t *size,
			    nc_progress_cb progress, void *opaque)
{
	sha256[0] = '\0';
	*size = -1;
	char url[3300];
	if (!files_url(c, path, url, sizeof(url)))
		return NC_BAD_ANSWER;
	struct sha256_ctx ctx;
	sha256_init(&ctx);
	struct req r = {.method = "GET",
			.url = url,
			.auth = true,
			.sha = &ctx,
			.progress = progress,
			.opaque = opaque,
			.conn = c,
			.interrupt = c->interrupt,
			.iopaque = c->opaque};
	r.headers = curl_slist_append(NULL, "Accept-Encoding: identity");
	const enum nc_result res = perform(&r);
	if (res == NC_OK) {
		sha256_final_hex(&ctx, sha256);
		*size = r.received;
	}
	req_done(&r);
	return res;
}

/* ---- names --------------------------------------------------------------------------------------------------------- */

const char *nc_result_name(enum nc_result r)
{
	switch (r) {
	case NC_OK:
		return "ok";
	case NC_PENDING:
		return "pending";
	case NC_UNREACHABLE:
		return "unreachable";
	case NC_TLS:
		return "tls";
	case NC_AUTH:
		return "auth";
	case NC_FORBIDDEN:
		return "forbidden";
	case NC_NOT_FOUND:
		return "not-found";
	case NC_CONFLICT:
		return "conflict";
	case NC_EXISTS:
		return "exists";
	case NC_LOCKED:
		return "locked";
	case NC_TOO_LARGE:
		return "too-large";
	case NC_NO_SPACE:
		return "no-space";
	case NC_BUSY:
		return "busy";
	case NC_SERVER:
		return "server-error";
	case NC_BAD_ANSWER:
		return "bad-answer";
	case NC_ABORTED:
		return "aborted";
	case NC_LOCAL_FILE:
		return "local-file";
	case NC_CHANGED:
		return "changed";
	}
	return "?";
}

bool nc_result_transient(enum nc_result r)
{
	switch (r) {
	case NC_UNREACHABLE:
	case NC_BUSY:
	case NC_SERVER:
	case NC_LOCKED:
	case NC_NO_SPACE: /* the person may free space; keep trying, slowly */
	case NC_CONFLICT:
	case NC_ABORTED:
		return true;
	default:
		return false;
	}
}
