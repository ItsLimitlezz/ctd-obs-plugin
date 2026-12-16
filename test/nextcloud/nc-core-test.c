/*
 * Tests for the Nextcloud upload rules (src/nextcloud/nc-core.c). C only: see CMakeLists.txt.
 */

#include "nc-core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
static int checks;

#define CHECK(cond)                                                                         \
	do {                                                                                \
		checks++;                                                                   \
		if (!(cond)) {                                                              \
			fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond);  \
			failures++;                                                         \
		}                                                                           \
	} while (0)

#define CHECK_STR(a, b)                                                                                   \
	do {                                                                                              \
		checks++;                                                                                 \
		if (strcmp((a), (b)) != 0) {                                                              \
			fprintf(stderr, "%s:%d: FAILED: \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); \
			failures++;                                                                       \
		}                                                                                         \
	} while (0)

static void test_server(void)
{
	char out[512];
	CHECK(nc_normalize_server("cloud.example.com", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "https://cloud.example.com");
	CHECK(nc_normalize_server("  HTTPS://Cloud.Example.COM/  ", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "https://cloud.example.com");
	CHECK(nc_normalize_server("https://example.com:8443/nextcloud/", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "https://example.com:8443/nextcloud");
	CHECK(nc_normalize_server("https://example.com:443", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "https://example.com");
	/* pasted from the browser */
	CHECK(nc_normalize_server("https://cloud.example.com/index.php/apps/files/?dir=/", out, sizeof(out)) ==
	      NC_SERVER_BAD); /* a query: refused rather than guessed */
	CHECK(nc_normalize_server("https://cloud.example.com/index.php/apps/files/", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "https://cloud.example.com");
	CHECK(nc_normalize_server("https://example.com/nc/apps/files", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "https://example.com/nc");
	/* http only for this computer */
	CHECK(nc_normalize_server("http://cloud.example.com", out, sizeof(out)) == NC_SERVER_INSECURE);
	CHECK(nc_normalize_server("http://192.168.1.20", out, sizeof(out)) == NC_SERVER_INSECURE);
	CHECK(nc_normalize_server("http://127.0.0.1:8080", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "http://127.0.0.1:8080");
	CHECK(nc_normalize_server("http://localhost", out, sizeof(out)) == NC_SERVER_OK);
	CHECK(nc_normalize_server("http://[::1]:8080/", out, sizeof(out)) == NC_SERVER_OK);
	CHECK_STR(out, "http://[::1]:8080");
	/* refused */
	CHECK(nc_normalize_server("", out, sizeof(out)) == NC_SERVER_EMPTY);
	CHECK(nc_normalize_server("   ", out, sizeof(out)) == NC_SERVER_EMPTY);
	CHECK(nc_normalize_server(NULL, out, sizeof(out)) == NC_SERVER_EMPTY);
	CHECK(nc_normalize_server("https://user:pw@cloud.example.com", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("ftp://cloud.example.com", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://cloud example.com", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://cloud.example.com#x", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://cloud.example.com:0", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://cloud.example.com:70000", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://cloud.example.com/a/../b", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://", out, sizeof(out)) == NC_SERVER_BAD);
	CHECK(nc_normalize_server("https://-bad.example.com", out, sizeof(out)) == NC_SERVER_BAD);

	CHECK(nc_same_origin("https://cloud.example.com", "https://CLOUD.example.com:443/index.php/login/v2/poll"));
	CHECK(nc_same_origin("http://127.0.0.1:8080", "http://127.0.0.1:8080/x"));
	CHECK(!nc_same_origin("https://cloud.example.com", "https://evil.example.com"));
	CHECK(!nc_same_origin("https://cloud.example.com", "http://cloud.example.com"));
	CHECK(!nc_same_origin("https://cloud.example.com", "https://cloud.example.com:8443"));
	CHECK(!nc_same_origin("https://cloud.example.com", "https://x@cloud.example.com"));
	CHECK(!nc_same_origin("https://cloud.example.com", NULL));
}

static void test_names(void)
{
	char out[256];
	nc_safe_segment("Sunday Service", "OBS", out, sizeof(out));
	CHECK_STR(out, "Sunday Service");
	nc_safe_segment("a/b\\c:d*e?f\"g<h>i|j", "OBS", out, sizeof(out));
	CHECK_STR(out, "a-b-c-d-e-f-g-h-i-j");
	nc_safe_segment("  ..hidden.  ", "OBS", out, sizeof(out));
	CHECK_STR(out, "hidden");
	nc_safe_segment("..", "OBS", out, sizeof(out));
	CHECK_STR(out, "OBS");
	nc_safe_segment("", "OBS", out, sizeof(out));
	CHECK_STR(out, "OBS");
	nc_safe_segment(NULL, "OBS", out, sizeof(out));
	CHECK_STR(out, "OBS");
	nc_safe_segment("tab\there", "x", out, sizeof(out));
	CHECK_STR(out, "tab-here");
	nc_safe_segment("CON", "x", out, sizeof(out));
	CHECK_STR(out, "_CON");
	nc_safe_segment("com1.txt", "x", out, sizeof(out));
	CHECK_STR(out, "_com1.txt");
	nc_safe_segment("Console", "x", out, sizeof(out));
	CHECK_STR(out, "Console");
	nc_safe_segment("Gottesdienst \xc3\xa4\xc3\xb6\xc3\xbc", "x", out, sizeof(out)); /* äöü stay */
	CHECK_STR(out, "Gottesdienst \xc3\xa4\xc3\xb6\xc3\xbc");
	nc_safe_segment("bad\xff"
			"byte",
			"x", out, sizeof(out)); /* a stray byte goes */
	CHECK_STR(out, "badbyte");
	/* 200 x "é" (2 bytes) is cut at 120 bytes, never inside a character */
	char longname[512] = "";
	for (int i = 0; i < 200; i++)
		strcat(longname, "\xc3\xa9");
	nc_safe_segment(longname, "x", out, sizeof(out));
	CHECK(strlen(out) == 120);
	/* a small buffer */
	char tiny[6];
	nc_safe_segment("abcdefgh", "x", tiny, sizeof(tiny));
	CHECK_STR(tiny, "abcde");

	nc_clean_folder("/Recordings//OBS/", out, sizeof(out));
	CHECK_STR(out, "Recordings/OBS");
	nc_clean_folder("Recordings\\Live\\..\\Shows", out, sizeof(out));
	CHECK_STR(out, "Recordings/Live/Shows");
	nc_clean_folder("", out, sizeof(out));
	CHECK_STR(out, "");
	nc_clean_folder(NULL, out, sizeof(out));
	CHECK_STR(out, "");

	CHECK(nc_target_path("CTD OBS", "Sunday Service", "2026-12-02", NC_KIND_RECORDING, "2026-12-02 10-00-01.mkv",
			     out, sizeof(out)));
	CHECK_STR(out, "CTD OBS/Sunday Service/2026-12-02/2026-12-02 10-00-01.mkv");
	CHECK(nc_target_path("", "", "2026-12-02", NC_KIND_REPLAY, "Replay 10-05-00.mp4", out, sizeof(out)));
	CHECK_STR(out, "OBS/2026-12-02/Clips/Replay 10-05-00.mp4");
	CHECK(!nc_target_path("x", "p", "2026-1-2", NC_KIND_RECORDING, "a.mkv", out, sizeof(out)));
	CHECK(!nc_target_path("x", "p", "2026-12-02", NC_KIND_RECORDING, "..", out, sizeof(out)));
	CHECK(!nc_target_path("x", "p", "2026-12-02", NC_KIND_RECORDING, "a.mkv", out, 10));

	CHECK_STR(nc_base_name("C:\\Users\\me\\Videos\\a b.mkv"), "a b.mkv");
	CHECK_STR(nc_base_name("/home/me/Videos/a.mp4"), "a.mp4");
	CHECK_STR(nc_base_name("plain.mov"), "plain.mov");

	CHECK(nc_url_escape_path("CTD OBS/Sunday & Co/a#1?.mkv", out, sizeof(out)));
	CHECK_STR(out, "CTD%20OBS/Sunday%20%26%20Co/a%231%3F.mkv");
	CHECK(nc_url_escape_path("\xc3\xa4/x~y_z-1.2", out, sizeof(out)));
	CHECK_STR(out, "%C3%A4/x~y_z-1.2");
	CHECK(!nc_url_escape_path("a b", out, 4));
}

static const char propfind_upload[] =
	"<?xml version=\"1.0\"?>\n"
	"<d:multistatus xmlns:d=\"DAV:\" xmlns:oc=\"http://owncloud.org/ns\">"
	"<d:response><d:href>/remote.php/dav/uploads/juan/0123/</d:href>"
	"<d:propstat><d:prop><d:resourcetype><d:collection/></d:resourcetype></d:prop>"
	"<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
	"<d:response><d:href>/remote.php/dav/uploads/juan/0123/00001</d:href>"
	"<d:propstat><d:prop><d:resourcetype/><d:getcontentlength>10</d:getcontentlength>"
	"<d:getetag>&quot;abc&quot;</d:getetag></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>"
	"<d:propstat><d:prop><oc:size/></d:prop><d:status>HTTP/1.1 404 Not Found</d:status></d:propstat>"
	"</d:response>"
	"<d:response><d:href>/remote.php/dav/uploads/juan/0123/00002</d:href>"
	"<d:propstat><d:prop><d:getcontentlength>10</d:getcontentlength></d:prop>"
	"<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
	"<d:response><d:href>/remote.php/dav/uploads/juan/0123/00003</d:href>"
	"<d:propstat><d:prop><d:getcontentlength>7</d:getcontentlength></d:prop>"
	"<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>"
	"</d:multistatus>";

static void test_propfind(void)
{
	struct nc_dav_entry e[8];
	const int n = nc_parse_propfind(propfind_upload, sizeof(propfind_upload) - 1, e, 8);
	CHECK(n == 4);
	CHECK(e[0].collection && e[0].ok);
	CHECK(!e[1].collection && e[1].size == 10 && strcmp(e[1].etag, "abc") == 0);
	CHECK(e[3].size == 7);
	char name[64];
	nc_href_name(e[1].href, name, sizeof(name));
	CHECK_STR(name, "00001");
	nc_href_name(e[0].href, name, sizeof(name));
	CHECK_STR(name, "0123");
	nc_href_name("/remote.php/dav/files/juan/CTD%20OBS/a%26b.mkv", name, sizeof(name));
	CHECK_STR(name, "a&b.mkv");

	/* more responses than room: the count still says how many */
	CHECK(nc_parse_propfind(propfind_upload, sizeof(propfind_upload) - 1, e, 2) == 4);

	/* other prefixes, oc:size preferred */
	static const char other[] = "<D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>/f/a.mkv</D:href>"
				    "<D:propstat><D:prop><size xmlns=\"http://owncloud.org/ns\">123456789012</size>"
				    "<D:getcontentlength>5</D:getcontentlength><D:resourcetype/></D:prop>"
				    "<D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
	CHECK(nc_parse_propfind(other, sizeof(other) - 1, e, 8) == 1);
	CHECK(e[0].size == 123456789012ll && e[0].ok && !e[0].collection);

	/* a 404 propstat isn't believed */
	static const char missing[] = "<d:multistatus xmlns:d=\"DAV:\"><d:response><d:href>/x</d:href><d:propstat>"
				      "<d:prop><d:getcontentlength>5</d:getcontentlength></d:prop>"
				      "<d:status>HTTP/1.1 404 Not Found</d:status></d:propstat></d:response>"
				      "</d:multistatus>";
	CHECK(nc_parse_propfind(missing, sizeof(missing) - 1, e, 8) == 1);
	CHECK(!e[0].ok && e[0].size == -1);

	CHECK(nc_parse_propfind("<html>nope</html>", 17, e, 8) == -1);
	CHECK(nc_parse_propfind("", 0, e, 8) == -1);
	/* truncated: no crash, what was complete counts */
	CHECK(nc_parse_propfind(propfind_upload, 300, e, 8) >= 0);
}

static void test_chunks(void)
{
	const int64_t MiB = 1024 * 1024;
	CHECK(nc_chunk_size(1) == NC_CHUNK_DEFAULT);
	CHECK(nc_chunk_size(NC_CHUNK_DEFAULT * 10000) == NC_CHUNK_DEFAULT);
	const int64_t huge = NC_CHUNK_DEFAULT * 10000 + 1;
	const int64_t cs = nc_chunk_size(huge);
	CHECK(cs > NC_CHUNK_DEFAULT && cs % MiB == 0 && nc_chunk_count(huge, cs) <= NC_CHUNK_MAX_COUNT);
	CHECK(nc_chunk_count(0, NC_CHUNK_DEFAULT) == 1);
	CHECK(nc_chunk_count(NC_CHUNK_DEFAULT, NC_CHUNK_DEFAULT) == 1);
	CHECK(nc_chunk_count(NC_CHUNK_DEFAULT + 1, NC_CHUNK_DEFAULT) == 2);
	CHECK(nc_chunk_length(27, 10, 1) == 10);
	CHECK(nc_chunk_length(27, 10, 3) == 7);
	CHECK(nc_chunk_length(27, 10, 4) == 0);
	CHECK(nc_chunk_length(30, 10, 3) == 10);
	char name[16];
	nc_chunk_name(1, name);
	CHECK_STR(name, "00001");
	nc_chunk_name(10000, name);
	CHECK_STR(name, "10000");

	struct nc_dav_entry e[8];
	const int n = nc_parse_propfind(propfind_upload, sizeof(propfind_upload) - 1, e, 8);
	CHECK(nc_resume_from(e, n, 27, 10) == 4); /* all three there: assemble */
	CHECK(nc_resume_from(e, n, 28, 10) == 3); /* the last one is short: send it again */
	CHECK(nc_resume_from(e, n, 40, 10) == 3); /* 3 should be 10 bytes */
	CHECK(nc_resume_from(e, 1, 27, 10) == 1); /* only the folder */
	CHECK(nc_resume_from(NULL, 0, 27, 10) == 1);
	CHECK(nc_resume_from(e, n, 27, 20) == 1); /* another chunk size: start over */

	/* a 413: half the chunk, never under 5 MB, never more than 10000 chunks */
	CHECK(nc_chunk_smaller(100 * MiB, NC_CHUNK_DEFAULT) == 16 * MiB);
	CHECK(nc_chunk_smaller(100 * MiB, 8 * MiB) == NC_CHUNK_MIN);
	CHECK(nc_chunk_smaller(100 * MiB, NC_CHUNK_MIN) == 0); /* nothing smaller to try */
	const int64_t big = 200000 * MiB;                      /* ~195 GB: at least 20 MiB chunks */
	const int64_t first = nc_chunk_size(big);
	int64_t c = first;
	int tries = 0;
	for (int64_t next; (next = nc_chunk_smaller(big, c)) > 0; c = next) {
		CHECK(next < c && next >= NC_CHUNK_MIN);
		CHECK(nc_chunk_count(big, next) <= NC_CHUNK_MAX_COUNT);
		tries++;
	}
	CHECK(tries >= 1 && c == 20 * MiB && nc_chunk_count(big, c) <= NC_CHUNK_MAX_COUNT);
	CHECK(nc_chunk_smaller(big, 20 * MiB) == 0);
}

static void test_found(void)
{
	const int64_t MiB = 1024 * 1024;
	const int64_t size = 70 * MiB;
	/* our ETag recorded: ours only with that ETag and our size */
	CHECK(nc_found_at_target("e1", NC_CHUNK_DEFAULT, size, "e1", size) == NC_FOUND_OURS);
	CHECK(nc_found_at_target("e1", NC_CHUNK_DEFAULT, size, "e2", size) == NC_FOUND_TAKEN);
	CHECK(nc_found_at_target("e1", NC_CHUNK_DEFAULT, size, "e1", size - 1) == NC_FOUND_TAKEN);
	CHECK(nc_found_at_target("e1", NC_CHUNK_DEFAULT, size, NULL, size) == NC_FOUND_TAKEN);
	/* no ETag: a chunked upload whose assembly was cut off is read back when the size is ours */
	CHECK(nc_found_at_target("", NC_CHUNK_DEFAULT, size, "e2", size) == NC_FOUND_CHECK);
	CHECK(nc_found_at_target(NULL, NC_CHUNK_DEFAULT, size, "e2", size) == NC_FOUND_CHECK);
	CHECK(nc_found_at_target("", NC_CHUNK_DEFAULT, size, "e2", size + 1) == NC_FOUND_TAKEN);
	CHECK(nc_found_at_target("", 0, size, "e2", size) == NC_FOUND_TAKEN);              /* not started */
	CHECK(nc_found_at_target("", NC_CHUNK_DEFAULT, MiB, "e2", MiB) == NC_FOUND_TAKEN); /* one PUT, not chunked */
}

static const char SHA_A[] = "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08";
static const char SHA_B[] = "60303ae22b998861bce3b28f33eec1be758a213c86c93c076dbe9f558c11c752";

static void test_verify(void)
{
	CHECK(nc_verify(4, SHA_A, 4, SHA_A) == NC_VERIFY_OK);
	char upper[65];
	for (int i = 0; i < 65; i++)
		upper[i] = (char)(SHA_A[i] >= 'a' && SHA_A[i] <= 'f' ? SHA_A[i] - 32 : SHA_A[i]);
	CHECK(nc_verify(4, SHA_A, 4, upper) == NC_VERIFY_OK);
	CHECK(nc_verify(4, SHA_A, 5, SHA_A) == NC_VERIFY_SIZE);
	CHECK(nc_verify(4, SHA_A, 4, SHA_B) == NC_VERIFY_HASH);
	CHECK(nc_verify(4, SHA_A, 4, "") == NC_VERIFY_HASH);
	CHECK(nc_verify(4, SHA_A, 4, NULL) == NC_VERIFY_HASH);
	CHECK(nc_verify(4, "", 4, SHA_A) == NC_VERIFY_HASH);
	CHECK(nc_verify(4, SHA_A, -1, SHA_A) == NC_VERIFY_MISSING);

	CHECK(nc_may_delete(true, 100, 1700000000, 100, 1700000000));
	CHECK(!nc_may_delete(false, 100, 1700000000, 100, 1700000000));
	CHECK(!nc_may_delete(true, 100, 1700000000, 101, 1700000000)); /* grew */
	CHECK(!nc_may_delete(true, 100, 1700000000, 100, 1700000001)); /* touched */
	CHECK(!nc_may_delete(true, -1, 1700000000, -1, 1700000000));   /* never hashed */
	CHECK(!nc_may_delete(true, 100, 0, 100, 0));
}

static void test_retry(void)
{
	CHECK(nc_retry_ms(0, 0) == 5000);
	CHECK(nc_retry_ms(1, 0) == 5000);
	CHECK(nc_retry_ms(2, 0) == 10000);
	CHECK(nc_retry_ms(3, 0) == 20000);
	CHECK(nc_retry_ms(20, 0) == 600000);
	CHECK(nc_retry_ms(1, 120) == 120000);
	CHECK(nc_retry_ms(1, 99999) == 3600000);
	CHECK(nc_retry_ms(20, 3) == 600000);
}

static void test_journal(void)
{
	struct nc_item items[2];
	memset(items, 0, sizeof(items));
	strcpy(items[0].id, "0123456789abcdef0123456789abcdef");
	items[0].path = "C:\\Users\\me\\Videos\\Sunday \"live\".mkv";
	items[0].kind = NC_KIND_RECORDING;
	items[0].target = "CTD OBS/Sunday/2026-12-02/Sunday \"live\".mkv";
	items[0].size = 123456789012ll;
	items[0].mtime = 1764670000;
	strcpy(items[0].sha256, SHA_A);
	items[0].chunk_size = NC_CHUNK_DEFAULT;
	strcpy(items[0].etag, "5f3a9c0d1e2b");
	items[0].state = NC_ST_UPLOADING;
	items[0].failures = 2;
	items[0].next_try = 1764670000123ll;
	items[0].added = 1764660000000ll;
	strcpy(items[0].error, "Nextcloud didn't answer");
	strcpy(items[1].id, "fedcba9876543210fedcba9876543210");
	items[1].path = "/home/me/Replay.mp4";
	items[1].kind = NC_KIND_REPLAY;
	items[1].target = "OBS/2026-12-02/Clips/Replay.mp4";
	items[1].size = -1;
	items[1].state = NC_ST_KEPT;
	items[1].added = 1000;

	char *text = nc_journal_print(items, 2);
	CHECK(text != NULL);
	struct nc_item *back = NULL;
	size_t n = 0;
	CHECK(nc_journal_parse(text, strlen(text), &back, &n));
	CHECK(n == 2);
	if (n == 2) {
		CHECK_STR(back[0].id, items[0].id);
		CHECK_STR(back[0].path, items[0].path);
		CHECK_STR(back[0].target, items[0].target);
		CHECK(back[0].size == items[0].size && back[0].mtime == items[0].mtime);
		CHECK_STR(back[0].sha256, SHA_A);
		CHECK(back[0].chunk_size == NC_CHUNK_DEFAULT && back[0].state == NC_ST_UPLOADING);
		CHECK(back[0].failures == 2 && back[0].next_try == items[0].next_try);
		CHECK_STR(back[0].error, items[0].error);
		CHECK_STR(back[0].etag, "5f3a9c0d1e2b");
		CHECK(back[1].etag[0] == '\0');
		CHECK(back[1].kind == NC_KIND_REPLAY && back[1].state == NC_ST_KEPT && back[1].sha256[0] == '\0');

		/* done items older than a week go, the rest stay */
		CHECK(nc_journal_prune(back, &n, 1000 + 8ll * 24 * 3600 * 1000) == 1);
		CHECK(n == 1 && strcmp(back[0].id, items[0].id) == 0);
	}
	nc_items_free(back, n);
	free(text);

	/* bad entries are skipped, not fatal */
	static const char mixed[] =
		"{\"version\":1,\"items\":[{\"id\":\"x\",\"path\":\"/a\",\"target\":\"t\",\"state\":\"queued\"},"
		"{\"id\":\"0123456789abcdef0123456789abcdef\",\"path\":\"/a\",\"target\":\"t\",\"state\":\"nope\"},"
		"{\"id\":\"0123456789abcdef0123456789abcdef\",\"path\":\"\",\"target\":\"t\",\"state\":\"queued\"},"
		"{\"id\":\"0123456789abcdef0123456789abcdef\",\"path\":\"/a\",\"target\":\"t\",\"state\":\"queued\","
		"\"sha256\":\"zz\",\"chunk_size\":-5,\"failures\":-3}]}";
	CHECK(nc_journal_parse(mixed, sizeof(mixed) - 1, &back, &n));
	CHECK(n == 1);
	if (n == 1)
		CHECK(back[0].sha256[0] == '\0' && back[0].chunk_size == 0 && back[0].failures == 0 &&
		      back[0].size == -1);
	nc_items_free(back, n);
	CHECK(!nc_journal_parse("not json", 8, &back, &n));
	CHECK(nc_journal_parse("{}", 2, &back, &n) && n == 0 && back == NULL);

	enum nc_state st;
	for (int i = 0; i < NC_ST_COUNT; i++)
		CHECK(nc_state_from_name(nc_state_name((enum nc_state)i), &st) && st == (enum nc_state)i);
	CHECK(!nc_state_from_name("bogus", &st));
	CHECK(nc_state_done(NC_ST_KEPT) && nc_state_done(NC_ST_DELETED) && !nc_state_done(NC_ST_VERIFIED));
}

static void test_stat(const char *self)
{
	int64_t size = 0, mtime = 0;
	CHECK(nc_file_stat(self, &size, &mtime) && size > 0 && mtime > 0);
	CHECK(!nc_file_stat("/definitely/not/here.mkv", &size, &mtime));
	CHECK(!nc_file_stat(".", &size, &mtime)); /* a directory */
	CHECK(!nc_file_stat("", &size, &mtime));
}

int main(int argc, char **argv)
{
	(void)argc;
	test_server();
	test_names();
	test_propfind();
	test_chunks();
	test_found();
	test_verify();
	test_retry();
	test_journal();
	test_stat(argv[0]);
	if (failures) {
		fprintf(stderr, "%d of %d checks failed\n", failures, checks);
		return 1;
	}
	printf("all %d checks passed\n", checks);
	return 0;
}
