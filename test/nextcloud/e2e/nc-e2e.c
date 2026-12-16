/*
 * End to end: the Nextcloud client (src/nextcloud/nc-client.c) against nc_stub.py. Run by nc-e2e.sh:
 *   ctd-nextcloud-e2e <server> <small file> <big file>
 * Signs in with Login Flow v2, creates the day's folders, uploads a small file in one PUT and a big one in chunks
 * (cut off halfway through a chunk, then resumed without sending the chunks the server has), checks both twice (size,
 * then the SHA-256 of the file read back), shows that a corrupted file fails check 2, that a file changed after it was
 * hashed is refused, that a login flow pointing elsewhere is refused (and an app password it handed out revoked),
 * that a stream starting doesn't cut off the final assembly, that an assembly cut off while the server finished it
 * leaves a file that is ours by its bytes, and that signing out revokes the app password.
 */

#include "nc-client.h"
#include "nc-core.h"

#include "../../../src/show/json.h"
#include "../../../src/show/sha256.h"

#include <curl/curl.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <utime.h>

static int failures;

#define CHECK(cond)                                                                        \
	do {                                                                               \
		if (!(cond)) {                                                             \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                        \
		} else {                                                                   \
			printf("ok   %s\n", #cond);                                            \
		}                                                                          \
	} while (0)

struct buf {
	char *data;
	size_t len;
};

static size_t collect(char *d, size_t s, size_t n, void *o)
{
	struct buf *b = o;
	char *g = realloc(b->data, b->len + s * n + 1);
	if (!g)
		return 0;
	b->data = g;
	memcpy(b->data + b->len, d, s * n);
	b->len += s * n;
	b->data[b->len] = '\0';
	return s * n;
}

/* a plain request to the stub's test controls, or to the login page (the "browser") */
static char *plain(const char *method, const char *url)
{
	struct buf b = {0};
	CURL *c = curl_easy_init();
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
	if (strcmp(method, "POST") == 0)
		curl_easy_setopt(c, CURLOPT_POSTFIELDS, "");
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
	curl_easy_perform(c);
	curl_easy_cleanup(c);
	return b.data;
}

static cj *stub_state(const char *server)
{
	char url[512];
	snprintf(url, sizeof(url), "%s/test/state", server);
	char *text = plain("GET", url);
	cj *j = text ? cj_parse(text, strlen(text), NULL, 0) : NULL;
	free(text);
	return j;
}

static int64_t remote_size_in_state(const char *server, const char *path)
{
	cj *j = stub_state(server);
	const cj *f = cj_get(cj_get(j, "files"), path);
	const int64_t size = f ? cj_get_int(f, "size", -1) : -1;
	cj_free(j);
	return size;
}

static void progress(void *opaque, int64_t done, int64_t total)
{
	int64_t *max = opaque;
	if (done > *max)
		*max = done;
	(void)total;
}

static char last_etag[80]; /* the ETag of the file the last upload created */

/* "a stream started" a second after the last chunk went up: plain interrupts fire from then on */
static double armed_at;

static double now_s(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (double)tv.tv_sec + tv.tv_usec / 1e6;
}

static void arm_when_sent(void *opaque, int64_t done, int64_t total)
{
	(void)opaque;
	if (done >= total && armed_at == 0)
		armed_at = now_s();
}

static int live_cb(void *opaque)
{
	(void)opaque;
	return armed_at > 0 && now_s() - armed_at > 1.0;
}

static int passwords_in_state(const char *server)
{
	cj *j = stub_state(server);
	const int n = (int)cj_get_int(j, "passwords", -1);
	cj_free(j);
	return n;
}

static enum nc_result upload(struct nc_conn *c, const char *path, const char *target, const char *id,
			     const char sha[65], int64_t size, int64_t mtime)
{
	(void)sha;
	int64_t seen = 0;
	const struct nc_upload up = {.local_path = path,
				     .size = size,
				     .mtime = mtime,
				     .target = target,
				     .upload_id = id,
				     .chunk_size = nc_chunk_size(size),
				     .progress = progress,
				     .opaque = &seen};
	const enum nc_result r = nc_upload_file(c, &up);
	snprintf(last_etag, sizeof(last_etag), "%s", r == NC_OK ? c->etag : "");
	printf("     upload %s: %s (progress up to %lld of %lld)\n", target, nc_result_name(r), (long long)seen,
	       (long long)size);
	return r;
}

/* check 1 and check 2 */
static enum nc_verify verify(struct nc_conn *c, const char *target, const char *local_sha, int64_t local_size)
{
	int64_t remote_size = -1;
	bool is_dir = false;
	if (nc_stat(c, target, &remote_size, &is_dir, NULL) != NC_OK || is_dir)
		return NC_VERIFY_MISSING;
	if (remote_size != local_size)
		return NC_VERIFY_SIZE;
	char remote_sha[65];
	int64_t read_size = -1;
	if (nc_read_back(c, target, remote_sha, &read_size, NULL, NULL) != NC_OK)
		return NC_VERIFY_MISSING;
	return nc_verify(local_size, local_sha, read_size, remote_sha);
}

int main(int argc, char **argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: %s <server> <small file> <big file>\n", argv[0]);
		return 2;
	}
	curl_global_init(CURL_GLOBAL_DEFAULT);
	const char *small = argv[2], *big = argv[3];

	char server[512];
	CHECK(nc_normalize_server(argv[1], server, sizeof(server)) == NC_SERVER_OK);

	/* ---- sign in ---- */
	struct nc_login login;
	CHECK(nc_login_start(server, &login, NULL, NULL) == NC_OK);
	CHECK(nc_same_origin(server, login.login_url));
	struct nc_credentials cred;
	CHECK(nc_login_poll(server, &login, &cred, NULL, NULL) == NC_PENDING); /* not allowed yet */
	free(plain("GET", login.login_url));                                   /* the person allows it */
	CHECK(nc_login_poll(server, &login, &cred, NULL, NULL) == NC_OK);
	CHECK(strcmp(cred.login, "juan@example.com") == 0 && strlen(cred.app_password) > 20);

	struct nc_conn c = {.server = server, .login = cred.login, .password = cred.app_password};
	char user[128], display[128];
	CHECK(nc_whoami(&c, user, sizeof(user), display, sizeof(display)) == NC_OK);
	CHECK(strcmp(user, "juan-id") == 0 && strcmp(display, "Juan") == 0);
	c.user = user;

	/* a login flow that sends the poll elsewhere is refused */
	char ctl[600];
	snprintf(ctl, sizeof(ctl), "%s/test/evil-login", server);
	free(plain("POST", ctl));
	struct nc_login evil;
	CHECK(nc_login_start(server, &evil, NULL, NULL) == NC_BAD_ANSWER);
	/* a granted poll naming another server is refused, and the app password it carried is revoked */
	{
		const int before = passwords_in_state(server);
		struct nc_login l2;
		struct nc_credentials c2;
		CHECK(nc_login_start(server, &l2, NULL, NULL) == NC_OK);
		free(plain("GET", l2.login_url));
		snprintf(ctl, sizeof(ctl), "%s/test/evil-poll-server", server);
		free(plain("POST", ctl));
		CHECK(nc_login_poll(server, &l2, &c2, NULL, NULL) == NC_BAD_ANSWER);
		CHECK(c2.app_password[0] == '\0');
		CHECK(before >= 1 && passwords_in_state(server) == before);
	}

	/* ---- folders ---- */
	char target_small[512], target_big[512];
	CHECK(nc_target_path("CTD OBS", "Sunday Service", "2026-12-02", NC_KIND_RECORDING, "small take #1.mkv",
			     target_small, sizeof(target_small)));
	CHECK(nc_target_path("CTD OBS", "Sunday Service", "2026-12-02", NC_KIND_REPLAY, "big & long.mp4", target_big,
			     sizeof(target_big)));
	char dir[512];
	strcpy(dir, target_big);
	*strrchr(dir, '/') = '\0';
	CHECK(nc_mkdirs(&c, dir) == NC_OK);
	CHECK(nc_mkdirs(&c, dir) == NC_OK); /* again: they exist, fine */
	bool is_dir = false;
	int64_t sz = -1;
	CHECK(nc_stat(&c, "CTD OBS/Sunday Service/2026-12-02", &sz, &is_dir, NULL) == NC_OK && is_dir);
	CHECK(nc_stat(&c, "CTD OBS/nothing.mkv", &sz, &is_dir, NULL) == NC_NOT_FOUND);

	/* ---- a small file: one PUT ---- */
	char sha_small[65], sha_big[65];
	int64_t size_small = 0, size_big = 0, mtime_small = 0, mtime_big = 0;
	CHECK(sha256_file(small, sha_small, &size_small, NULL, NULL));
	CHECK(nc_file_stat(small, &size_small, &mtime_small));
	CHECK(upload(&c, small, target_small, "00000000000000000000000000000001", sha_small, size_small, mtime_small) ==
	      NC_OK);
	CHECK(verify(&c, target_small, sha_small, size_small) == NC_VERIFY_OK);
	/* the ETag CTD OBS records is the one Nextcloud reports for the file */
	char small_etag[80], seen_etag[80];
	snprintf(small_etag, sizeof(small_etag), "%s", last_etag);
	CHECK(small_etag[0] != '\0');
	CHECK(nc_stat(&c, target_small, &sz, NULL, seen_etag) == NC_OK && strcmp(seen_etag, small_etag) == 0);
	/* uploads never replace a file: another upload to the same name is refused (one PUT, and chunked) */
	CHECK(upload(&c, small, target_small, "00000000000000000000000000000003", sha_small, size_small, mtime_small) ==
	      NC_EXISTS);
	CHECK(nc_stat(&c, target_small, &sz, NULL, seen_etag) == NC_OK && strcmp(seen_etag, small_etag) == 0);

	/* ---- a big file in chunks, cut off halfway through the second chunk ---- */
	CHECK(sha256_file(big, sha_big, &size_big, NULL, NULL));
	CHECK(nc_file_stat(big, &size_big, &mtime_big));
	CHECK(nc_chunk_count(size_big, nc_chunk_size(size_big)) >= 3);
	const char *id = "0123456789abcdef0123456789abcdef";
	snprintf(ctl, sizeof(ctl), "%s/test/fail-chunk?n=2", server);
	free(plain("POST", ctl));
	CHECK(upload(&c, big, target_big, id, sha_big, size_big, mtime_big) == NC_UNREACHABLE);
	CHECK(remote_size_in_state(server, target_big) == -1); /* nothing assembled */
	/* resumed: chunk 1 isn't sent again */
	CHECK(upload(&c, big, target_big, id, sha_big, size_big, mtime_big) == NC_OK);
	cj *st = stub_state(server);
	char key[64];
	snprintf(key, sizeof(key), "%s/00001", id);
	CHECK(cj_get_int(cj_get(st, "chunk_puts"), key, 0) == 1);
	snprintf(key, sizeof(key), "%s/00002", id);
	CHECK(cj_get_int(cj_get(st, "chunk_puts"), key, 0) == 1); /* the cut one never arrived */
	CHECK(cj_size(cj_get(st, "uploads")) == 0);               /* the upload folder is gone after assembly */
	char mt[32];
	snprintf(mt, sizeof(mt), "%lld", (long long)mtime_big);
	const char *got_mtime = cj_get_str(cj_get(st, "mtimes"), target_big);
	CHECK(got_mtime && strcmp(got_mtime, mt) == 0); /* the recording keeps its time on Nextcloud */
	cj_free(st);
	CHECK(verify(&c, target_big, sha_big, size_big) == NC_VERIFY_OK);
	CHECK(last_etag[0] != '\0');
	{
		char big_etag[80];
		CHECK(nc_stat(&c, target_big, &sz, NULL, big_etag) == NC_OK && strcmp(big_etag, last_etag) == 0);
		CHECK(upload(&c, big, target_small, "0123456789abcdef0123456789abcde0", sha_big, size_big, mtime_big) ==
		      NC_EXISTS); /* the chunks go up, the assembly refuses to replace the small file */
		CHECK(remote_size_in_state(server, target_small) == size_small);
		CHECK(nc_upload_abandon(&c, "0123456789abcdef0123456789abcde0") == NC_OK);
	}

	/* ---- check 2 catches different bytes of the same size ---- */
	char *esc = curl_easy_escape(NULL, target_big, 0);
	snprintf(ctl, sizeof(ctl), "%s/test/corrupt?path=%s", server, esc);
	curl_free(esc);
	free(plain("POST", ctl));
	CHECK(verify(&c, target_big, sha_big, size_big) == NC_VERIFY_HASH);
	/* after a failed check CTD OBS removes its own wrong copy, then sends the file again */
	{
		char now_etag[80];
		CHECK(nc_stat(&c, target_big, &sz, NULL, now_etag) == NC_OK);
		CHECK(strcmp(now_etag, last_etag) != 0); /* the corrupted file is another version */
		CHECK(nc_delete(&c, target_big, "not-the-etag") == NC_EXISTS); /* only the exact file */
		CHECK(nc_delete(&c, target_big, now_etag) == NC_OK);
		CHECK(nc_delete(&c, target_big, now_etag) == NC_NOT_FOUND);
	}
	CHECK(nc_stat(&c, target_big, &sz, NULL, NULL) == NC_NOT_FOUND);
	CHECK(upload(&c, big, target_big, id, sha_big, size_big, mtime_big) == NC_OK);
	CHECK(verify(&c, target_big, sha_big, size_big) == NC_VERIFY_OK);

	/* ---- a file that changed after it was hashed is refused, and never offered for deletion ---- */
	struct utimbuf times = {.actime = time(NULL), .modtime = (time_t)mtime_small + 100};
	CHECK(utime(small, &times) == 0);
	int64_t now_size = 0, now_mtime = 0;
	CHECK(nc_file_stat(small, &now_size, &now_mtime));
	CHECK(upload(&c, small, target_small, "00000000000000000000000000000002", sha_small, size_small, mtime_small) ==
	      NC_CHANGED);
	CHECK(!nc_may_delete(true, size_small, mtime_small, now_size, now_mtime));

	/* ---- a stream starting while the server assembles the chunks doesn't cut the assembly off ---- */
	{
		char target_live[512], target_cut[512], dir_etag[80];
		CHECK(nc_target_path("CTD OBS", "Sunday Service", "2026-12-02", NC_KIND_RECORDING, "live take.mp4",
				     target_live, sizeof(target_live)));
		CHECK(nc_target_path("CTD OBS", "Sunday Service", "2026-12-02", NC_KIND_RECORDING, "cut take.mp4",
				     target_cut, sizeof(target_cut)));
		struct nc_conn lc = c;
		lc.interrupt = live_cb;
		lc.assembly_interrupt = NULL;
		struct nc_upload up = {.local_path = big,
				       .size = size_big,
				       .mtime = mtime_big,
				       .target = target_live,
				       .upload_id = "11111111111111111111111111111111",
				       .chunk_size = nc_chunk_size(size_big),
				       .progress = arm_when_sent};
		snprintf(ctl, sizeof(ctl), "%s/test/slow-move?s=3", server);
		free(plain("POST", ctl));
		armed_at = 0;
		const double t0 = now_s();
		CHECK(nc_upload_file(&lc, &up) == NC_OK);
		CHECK(armed_at > 0 && now_s() - armed_at > 1.5); /* the interrupt fired during the assembly */
		CHECK(now_s() - t0 >= 3.0);
		char live_etag[80];
		snprintf(live_etag, sizeof(live_etag), "%s", lc.etag);
		CHECK(live_etag[0] != '\0');
		armed_at = 0; /* the stream ended */
		CHECK(nc_stat(&lc, target_live, &sz, NULL, dir_etag) == NC_OK && strcmp(dir_etag, live_etag) == 0);

		/* quitting does cut it off; the server finishes it all the same and CTD OBS has no ETag for it */
		lc.assembly_interrupt = live_cb;
		up.target = target_cut;
		up.upload_id = "22222222222222222222222222222222";
		free(plain("POST", ctl));
		armed_at = 0;
		CHECK(nc_upload_file(&lc, &up) == NC_ABORTED);
		lc.interrupt = NULL;
		lc.assembly_interrupt = NULL;
		int64_t remote = -1;
		char found_etag[80];
		CHECK(nc_stat(&lc, target_cut, &remote, NULL, found_etag) == NC_OK && remote == size_big);
		/* the next try reads it back: the same bytes, so it is ours (checked), not sent again as "name (2)" */
		CHECK(nc_found_at_target("", up.chunk_size, size_big, found_etag, remote) == NC_FOUND_CHECK);
		char back_sha[65];
		int64_t back = -1;
		CHECK(nc_read_back(&lc, target_cut, back_sha, &back, NULL, NULL) == NC_OK);
		CHECK(nc_verify(size_big, sha_big, back, back_sha) == NC_VERIFY_OK);
		/* other bytes of the same size are someone else's file: left alone */
		esc = curl_easy_escape(NULL, target_cut, 0);
		snprintf(ctl, sizeof(ctl), "%s/test/corrupt?path=%s", server, esc);
		curl_free(esc);
		free(plain("POST", ctl));
		CHECK(nc_read_back(&lc, target_cut, back_sha, &back, NULL, NULL) == NC_OK);
		CHECK(nc_verify(size_big, sha_big, back, back_sha) == NC_VERIFY_HASH);
	}

	/* ---- abandoning an upload ---- */
	CHECK(nc_upload_abandon(&c, "fedcba9876543210fedcba9876543210") == NC_OK); /* none there: fine */

	/* ---- the app password never appeared in a URL; every DAV request carried auth ---- */
	st = stub_state(server);
	const cj *reqs = cj_get(st, "requests");
	bool leaked = false, unauthed = false;
	for (size_t i = 0; i < cj_size(reqs); i++) {
		const cj *r = cj_at(reqs, i);
		const char *path = cj_str(cj_at(r, 1));
		if (path && strstr(path, cred.app_password))
			leaked = true;
		if (path && strncmp(path, "/remote.php/", 12) == 0 && !cj_bool(cj_at(r, 2), false))
			unauthed = true;
	}
	CHECK(!leaked);
	CHECK(!unauthed);
	cj_free(st);

	/* ---- signing out revokes the app password ---- */
	CHECK(nc_revoke(&c) == NC_OK);
	CHECK(nc_whoami(&c, user, sizeof(user), display, sizeof(display)) == NC_AUTH);
	c.user = "juan-id";
	CHECK(nc_stat(&c, target_small, &sz, NULL, NULL) == NC_AUTH);

	curl_global_cleanup();
	if (failures) {
		fprintf(stderr, "%d checks failed\n", failures);
		return 1;
	}
	printf("all end-to-end checks passed\n");
	return 0;
}
