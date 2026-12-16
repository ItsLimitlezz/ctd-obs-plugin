/*
 * Nextcloud uploads (CTD OBS F9): the calls to a Nextcloud server, through libcurl. C only, no libobs, so the
 * end-to-end test (test/nextcloud/e2e) runs them against a stand-in server. See docs/nextcloud.md.
 *
 * Every call blocks: run them on a worker thread, never on OBS's UI or graphics thread. Safety, like the plugin's
 * other transfers (src/http-client.c): http and https only, https checks the certificate, redirects are never
 * followed, the app password goes only in the Authorization header (Basic), never in a URL or the log. A transfer
 * that moves no byte for 60 s fails. Needs curl_global_init() once per process before the first call.
 *
 * Paths ("target", "dir") are relative to the account's files and not escaped ("CTD OBS/Show/2026-12-02/a b.mkv").
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum nc_result {
	NC_OK,
	NC_PENDING,     /* login flow: the person hasn't finished signing in yet */
	NC_UNREACHABLE, /* no answer, DNS, timeout, a stall, a cut */
	NC_TLS,         /* https refused: certificate, name */
	NC_AUTH,        /* 401: the app password was revoked or is wrong */
	NC_FORBIDDEN,   /* 403 */
	NC_NOT_FOUND,   /* 404 */
	NC_CONFLICT,    /* 409: a parent folder is missing, or something is in the way */
	NC_EXISTS,      /* 412: a file is already at the target (uploads never replace one): pick another name */
	NC_LOCKED,      /* 423: the file is locked on Nextcloud */
	NC_TOO_LARGE,   /* 413: the server (or a proxy in front of it) refuses a chunk this big */
	NC_NO_SPACE,    /* 507: the account's quota or the server's disk is full */
	NC_BUSY,        /* 429, 503: try again later (see retry_after_s) */
	NC_SERVER,      /* other 5xx */
	NC_BAD_ANSWER,  /* not what a Nextcloud answers, a redirect, another server */
	NC_ABORTED,     /* the interrupt callback asked to stop */
	NC_LOCAL_FILE,  /* the local file can't be read */
	NC_CHANGED,     /* the local file changed while it was being sent */
};

const char *nc_result_name(enum nc_result r); /* for the log: "ok", "unreachable", … */
/* Worth retrying by itself later (a network or server problem), rather than needing a person. */
bool nc_result_transient(enum nc_result r);

struct nc_conn {
	const char *server;             /* nc_normalize_server's result */
	const char *login;              /* the login name, for Basic auth */
	const char *password;           /* the app password */
	const char *user;               /* the user id in DAV paths (from nc_whoami; may differ from the login name) */
	int (*interrupt)(void *opaque); /* may be NULL; polled at least once a second */
	/* The chunked upload's final assembly (MOVE) polls this one instead (may be NULL: only its timeout stops it).
	 * Give it only what must stop at once (quitting, signing out), not a pause: the server keeps assembling after
	 * the client hangs up, and the new file's ETag would be lost. Same opaque. */
	int (*assembly_interrupt)(void *opaque);
	void *opaque;
	int64_t max_send_rate; /* bytes per second for uploads, 0 for no limit */
	/* filled in by each call */
	long http_code;
	int retry_after_s;
	char etag[80]; /* the answer's ETag (OC-ETag preferred), without quotes; "" when none */
};

/* ---- Signing in: Nextcloud Login Flow v2 ------------------------------------------------------------------------ */

struct nc_login {
	char login_url[1024];     /* open this in the browser */
	char poll_endpoint[1024]; /* on the same server */
	char poll_token[512];
};

/* Starts a sign-in. The person signs in and allows "CTD OBS" in the browser; nothing is typed into CTD OBS. */
enum nc_result nc_login_start(const char *server, struct nc_login *out, int (*interrupt)(void *), void *opaque);

struct nc_credentials {
	char login[256];
	char app_password[256];
};

/* NC_PENDING until the person allowed it (poll every 2 s; a login flow lasts 20 minutes), then NC_OK with an app
 * password for CTD OBS only, which the person can revoke in Nextcloud's security settings. An answer that carries an
 * app password but is refused (it names another server) is NC_BAD_ANSWER, and that app password is revoked on the
 * server the person typed first, so none is left unused. */
enum nc_result nc_login_poll(const char *server, const struct nc_login *login, struct nc_credentials *out,
			     int (*interrupt)(void *), void *opaque);

/* The signed-in account: user id (for DAV paths) and display name. */
enum nc_result nc_whoami(struct nc_conn *c, char *user_id, size_t id_size, char *display, size_t display_size);
/* Signing out: deletes this app password on the server. */
enum nc_result nc_revoke(struct nc_conn *c);

/* ---- Files ---------------------------------------------------------------------------------------------------- */

/* Creates dir and every missing parent (MKCOL; one that exists is fine). */
enum nc_result nc_mkdirs(struct nc_conn *c, const char *dir);
/* Deletes a file on Nextcloud: only ever CTD OBS's own copy that failed a check, so only if it still has the ETag
 * CTD OBS's upload got (If-Match): NC_EXISTS if it is another file by now, NC_NOT_FOUND if it isn't there. */
enum nc_result nc_delete(struct nc_conn *c, const char *path, const char *etag);
/* Size of a file on Nextcloud: NC_OK and *size, or NC_NOT_FOUND. *is_dir is set for a folder, etag gets its ETag
 * (both may be NULL). */
enum nc_result nc_stat(struct nc_conn *c, const char *path, int64_t *size, bool *is_dir, char etag[80]);

typedef void (*nc_progress_cb)(void *opaque, int64_t done, int64_t total);

struct nc_upload {
	const char *local_path;
	int64_t size;            /* the local file's size and modification time when it was hashed: */
	int64_t mtime;           /*   if either changes before the upload is complete, it fails with NC_CHANGED */
	const char *target;      /* where it goes (its folder must exist) */
	const char *upload_id;   /* 32 hex characters: the chunked upload's folder, kept across restarts */
	int64_t chunk_size;      /* nc_chunk_size(size) */
	nc_progress_cb progress; /* may be NULL; called on the calling thread */
	void *opaque;
};

/*
 * Sends a file. Small files (under NC_CHUNK_MIN) go in one PUT. Bigger ones use chunked upload v2: the chunks go into
 * remote.php/dav/uploads/<user>/<upload_id>, which survives a crash, a quit or a cut, so calling this again with the
 * same upload_id sends only the chunks the server doesn't have yet; then the server assembles them into target.
 * A file that is already at target is never replaced: the call fails with NC_EXISTS (If-None-Match: * on a PUT,
 * Overwrite: F on the assembly). On NC_OK, c->etag is the new file's ETag (when the server sends one).
 * The assembly is stopped only by c->assembly_interrupt (see struct nc_conn).
 */
enum nc_result nc_upload_file(struct nc_conn *c, const struct nc_upload *up);
/* Throws a chunked upload away (after a failure that can't be resumed). NC_NOT_FOUND is fine. */
enum nc_result nc_upload_abandon(struct nc_conn *c, const char *upload_id);

/* Check 2: reads path back from Nextcloud and hashes what arrives (SHA-256, lowercase hex). */
enum nc_result nc_read_back(struct nc_conn *c, const char *path, char sha256[65], int64_t *size,
			    nc_progress_cb progress, void *opaque);

#ifdef __cplusplus
}
#endif
