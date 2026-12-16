/*
 * Nextcloud uploads (CTD OBS F9): the rules, without libobs, libcurl or Qt, so they can be tested on their own
 * (test/nextcloud). See docs/nextcloud.md.
 *
 * A finished recording or replay clip is queued, waits until the file has stopped growing, is hashed (SHA-256), sent
 * to Nextcloud in chunks (chunked upload v2, resumable after a crash or a cut), and then checked twice: the size
 * Nextcloud reports must match, and the file read back from Nextcloud must have the same SHA-256. Only then is the
 * person offered to delete the copy on this computer. Nothing is ever deleted without a person saying so, and only if
 * the local file hasn't changed since it was hashed.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Server address ---------------------------------------------------------------------------------------- */

enum nc_server_check {
	NC_SERVER_OK,
	NC_SERVER_EMPTY,
	NC_SERVER_BAD,      /* not a URL we can use: spaces, a query, a fragment, user info, no host */
	NC_SERVER_INSECURE, /* http:// to anything but this computer: the app password would travel in the clear */
};

/* "cloud.example.com", "https://cloud.example.com/", "https://example.com/nextcloud" -> "https://host[:port][/path]"
 * without a trailing slash. A missing scheme means https. http:// is accepted only for this computer (localhost,
 * 127.x.x.x, [::1]), for tests and for a server running on the same machine. */
enum nc_server_check nc_normalize_server(const char *input, char *out, size_t size);
/* Same scheme, host and port (case-insensitive host). The login flow's answers must stay on the server entered. */
bool nc_same_origin(const char *a, const char *b);

/* ---- Names and paths ----------------------------------------------------------------------------------------- */

/* A name that is safe as one folder name on Nextcloud and every desktop OS: / \ : * ? " < > | and control characters
 * become '-', leading and trailing spaces and dots go, "." and ".." are refused, at most 120 bytes (never splitting
 * a UTF-8 character). An empty result becomes fallback. */
void nc_safe_segment(const char *name, const char *fallback, char *out, size_t size);
/* A folder the person typed ("Recordings/OBS", "/Recordings//OBS/") -> "Recordings/OBS" (each segment made safe,
 * empty segments dropped). May be empty: the account's root. */
void nc_clean_folder(const char *folder, char *out, size_t size);

enum nc_kind {
	NC_KIND_RECORDING,
	NC_KIND_REPLAY, /* a replay buffer clip: goes into a "Clips" folder next to the day's recordings */
};

/* "<folder>/<profile>/<YYYY-MM-DD>[/Clips]/<file name>", each part made safe. date is "YYYY-MM-DD". False if it
 * doesn't fit or the file name is unusable. */
bool nc_target_path(const char *folder, const char *profile, const char *date, enum nc_kind kind, const char *file_name,
		    char *out, size_t size);
/* The last component of a local path ('/' or '\\'). */
const char *nc_base_name(const char *path);

/* Percent-encodes a path for a WebDAV URL: unreserved characters and '/' stay, everything else is %XX (UTF-8 bytes).
 * False if it doesn't fit. */
bool nc_url_escape_path(const char *path, char *out, size_t size);

/* ---- WebDAV answers ------------------------------------------------------------------------------------------ */

struct nc_dav_entry {
	char href[1024]; /* as sent, percent-encoded */
	bool collection; /* <d:collection/> in resourcetype */
	int64_t size;    /* oc:size or getcontentlength; -1 when neither */
	char etag[80];   /* without quotes */
	bool ok;         /* the propstat for these props was 200 */
};

/* Reads a PROPFIND multistatus. Namespace prefixes may be anything (d:, D:, none). Fills up to max entries and
 * returns how many responses there were (may be more than max), or -1 if it isn't a multistatus at all. */
int nc_parse_propfind(const char *xml, size_t len, struct nc_dav_entry *entries, int max);
/* The last path segment of an href, percent-decoded ("…/uploads/u/x/00003" -> "00003"; a trailing '/' ignored). */
void nc_href_name(const char *href, char *out, size_t size);

/* ---- Chunked upload v2 ---------------------------------------------------------------------------------------- */

/* Nextcloud wants chunks of 5 MB to 5 GB (the last one may be smaller) and at most 10000 of them. */
#define NC_CHUNK_DEFAULT (32ll * 1024 * 1024)
#define NC_CHUNK_MIN (5ll * 1024 * 1024)
#define NC_CHUNK_MAX_COUNT 10000

/* The chunk size for a file: NC_CHUNK_DEFAULT, or bigger so it fits in 10000 chunks. */
int64_t nc_chunk_size(int64_t file_size);
/* How many chunks (at least 1, also for an empty file). */
int nc_chunk_count(int64_t file_size, int64_t chunk_size);
/* Chunk i (1-based) is named "%05d": Nextcloud assembles them in name order. */
void nc_chunk_name(int index, char out[16]);
/* Byte length of chunk i (1-based). */
int64_t nc_chunk_length(int64_t file_size, int64_t chunk_size, int index);
/* After the server refused a chunk this big (413): the next size to try, half of chunk_size but never under
 * NC_CHUNK_MIN nor so small that the file would need more than NC_CHUNK_MAX_COUNT chunks. 0 when there is no smaller
 * size to try. */
int64_t nc_chunk_smaller(int64_t file_size, int64_t chunk_size);

/* After a restart: which chunk to send next, from what the upload folder already holds. A chunk counts only if its
 * name is a chunk number and its size is exactly right. Returns the first missing or wrong chunk (1-based), or
 * count + 1 when every chunk is there. */
int nc_resume_from(const struct nc_dav_entry *entries, int n, int64_t file_size, int64_t chunk_size);

/* ---- Verification and deleting ------------------------------------------------------------------------------- */

enum nc_verify {
	NC_VERIFY_OK,
	NC_VERIFY_SIZE,    /* Nextcloud reports another size */
	NC_VERIFY_HASH,    /* the file read back from Nextcloud isn't the same bytes */
	NC_VERIFY_MISSING, /* Nextcloud has no file there */
};

/* Check 1: the size Nextcloud reports. Check 2: the SHA-256 of the file read back. Both must hold. */
enum nc_verify nc_verify(int64_t local_size, const char *local_sha256, int64_t remote_size, const char *remote_sha256);

/* A file is at the upload's target before (or instead of) the upload finishing. What is it? */
enum nc_found {
	NC_FOUND_OURS,  /* it has the ETag our upload got, and our size */
	NC_FOUND_CHECK, /* no ETag recorded (the chunked upload's assembly was cut off while the server finished it) and
			 * our size: ours only if the bytes read back are ours (nc_verify), else NC_FOUND_TAKEN */
	NC_FOUND_TAKEN, /* another file has the name: never replaced, never deleted; claim another name */
};
enum nc_found nc_found_at_target(const char *our_etag, int64_t chunk_size, int64_t local_size, const char *remote_etag,
				 int64_t remote_size);

/* The local copy may be offered for deletion only when it was verified and is still exactly the file that was
 * hashed: same size and same modification time. */
bool nc_may_delete(bool verified, int64_t hashed_size, int64_t hashed_mtime, int64_t now_size, int64_t now_mtime);

/* ---- Waiting ------------------------------------------------------------------------------------------------- */

/* A file is ready to send once its size and modification time haven't changed for this long (OBS may still be
 * finishing it, or remuxing, after the stop event). */
#define NC_SETTLE_MS 10000

/* How long to wait before trying again after failures in a row: 5 s, doubling, at most 10 min, at least
 * Retry-After (at most 1 h). */
int64_t nc_retry_ms(unsigned failures, int retry_after_s);

/* ---- The queue ------------------------------------------------------------------------------------------------ */

enum nc_state {
	NC_ST_SETTLING,  /* waiting for the file to stop changing */
	NC_ST_QUEUED,    /* ready, waiting its turn (or paused while live) */
	NC_ST_HASHING,   /* reading the local file once for its SHA-256 */
	NC_ST_UPLOADING, /* sending chunks */
	NC_ST_VERIFYING, /* size check, then reading it back */
	NC_ST_VERIFIED,  /* both checks passed: the person may delete the local copy */
	NC_ST_KEPT,      /* verified; the person kept the local copy (done) */
	NC_ST_DELETED,   /* verified; the local copy was moved to the trash (done) */
	NC_ST_FAILED,    /* gave up until the person does something (signed out, refused, file gone) */
	NC_ST_COUNT,
};

const char *nc_state_name(enum nc_state s); /* for the journal and the log: "settling", "queued", … */
bool nc_state_from_name(const char *name, enum nc_state *out);
bool nc_state_done(enum nc_state s); /* KEPT, DELETED */

struct nc_item {
	char id[33]; /* random hex, also the chunked upload's folder name */
	char *path;  /* local file (UTF-8) */
	enum nc_kind kind;
	char *target;       /* path on Nextcloud, relative to the account's files */
	int64_t size;       /* when hashed (-1 before) */
	int64_t mtime;      /* when hashed (seconds since 1970; 0 before) */
	char sha256[65];    /* "" before hashing */
	int64_t chunk_size; /* 0 before the upload started */
	char etag[80];      /* the ETag Nextcloud gave the file CTD OBS created at target: only a file with this ETag is
			       taken as ours (resumed, or removed after a failed check). "" until it exists */
	enum nc_state state;
	unsigned failures;
	int64_t next_try; /* ms since 1970: don't try before */
	int64_t added;    /* ms since 1970 */
	char error[200];  /* last problem, for people; "" when none */
};

void nc_item_free(struct nc_item *item);

/* The journal: the queue as JSON, written before each step so a crash or a quit picks up where it was. Items that
 * are done are kept for 7 days so the list can show them, then dropped. */
char *nc_journal_print(const struct nc_item *items, size_t n); /* malloc'd; free() it */
/* Parses a journal. *items is malloc'd (nc_items_free it). Bad entries are skipped. False only if it isn't JSON. */
bool nc_journal_parse(const char *text, size_t len, struct nc_item **items, size_t *n);
void nc_items_free(struct nc_item *items, size_t n);
/* Drops done items older than 7 days (relative to now_ms); returns how many were dropped. */
size_t nc_journal_prune(struct nc_item *items, size_t *n, int64_t now_ms);

/* ---- Files ----------------------------------------------------------------------------------------------------- */

/* Size and modification time (seconds) of a local file (UTF-8 path). False if missing or not a regular file. */
bool nc_file_stat(const char *path, int64_t *size, int64_t *mtime);

#ifdef __cplusplus
}
#endif
