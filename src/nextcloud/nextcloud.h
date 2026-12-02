/*
 * Nextcloud uploads (CTD OBS F9): CTD OBS's side. Finished recordings and replay clips go to Nextcloud by themselves,
 * in the background, and are checked twice; then the person is offered to delete the copy on this computer. See
 * docs/nextcloud.md.
 *
 * One worker thread does all the network and file work. The UI (src/ui/nextcloud-section.cpp) reads a status
 * snapshot and calls the commands below; none of them block or touch the network. The UI is told when the status
 * changes through the notify callback, which comes on the worker thread (or OBS's): post it to the UI thread.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void nextcloud_init(void); /* obs_module_load, after ctd_settings_init and curl_global_init */
void nextcloud_shutdown(void);

enum nextcloud_login {
	NEXTCLOUD_SIGNED_OUT,
	NEXTCLOUD_STARTING, /* asking the server for a sign-in */
	NEXTCLOUD_WAITING,  /* the browser is open: waiting for the person to allow CTD OBS (login_url) */
	NEXTCLOUD_SIGNED_IN,
	NEXTCLOUD_REFUSED, /* the server no longer accepts the app password: sign in again */
};

struct nextcloud_status {
	uint64_t seq; /* changes whenever anything below does */
	enum nextcloud_login login;
	char server[512];
	char account[256];    /* the display name, or the login name */
	char login_url[1024]; /* NEXTCLOUD_WAITING: what the browser should open */
	char message[300];    /* the last sign-in problem, for people; "" when none */

	/* options */
	char folder[512];
	bool recordings; /* upload finished recordings */
	bool replays;    /* upload saved replay clips */
	bool pause_live; /* pause while streaming (recommended) */
	bool ask_delete; /* after both checks: offer to delete the local copy (else keep it, don't ask) */

	/* the queue */
	int waiting;           /* not sent yet (settling, queued) */
	int failed;            /* need a person (see failed_message) */
	int retrying;          /* waiting to try again after a problem (see retry_message): Try again skips the wait */
	int offers;            /* verified, waiting for the person's answer */
	uint64_t offers_seq;   /* changes only when the set of offers does */
	bool paused_live;      /* waiting because CTD OBS is streaming */
	char active_name[256]; /* the file being worked on, "" when none */
	int active_step;       /* 0 none, 1 hashing, 2 uploading, 3 checking */
	int active_percent;
	char failed_message[300];
	char retry_message[300];
};

void nextcloud_status_get(struct nextcloud_status *out);

/* Called on any change (from the worker thread or an OBS thread). NULL to stop. */
void nextcloud_set_notify(void (*cb)(void *opaque), void *opaque);

/* Signing in: starts Login Flow v2 against what the person typed. False and a message if the address is unusable. */
bool nextcloud_sign_in(const char *server_input, char *message, size_t size);
void nextcloud_cancel_sign_in(void);
/* Revokes the app password on the server (in the background) and forgets it here. Queued files wait. */
void nextcloud_sign_out(void);

void nextcloud_set_folder(const char *folder);
void nextcloud_set_options(bool recordings, bool replays, bool pause_live, bool ask_delete);
/* Failed files, and files waiting after a problem, are tried again now. */
void nextcloud_retry(void);

/* The verified files waiting for an answer. */
struct nextcloud_offer {
	char id[33];
	char *path;   /* local */
	char *target; /* on Nextcloud */
	int64_t size;
};
size_t nextcloud_offers_get(struct nextcloud_offer **offers); /* free with nextcloud_offers_free */
void nextcloud_offers_free(struct nextcloud_offer *offers, size_t n);
/* Whether the local file is still exactly the one that was checked (same size and time): only then may it go. */
bool nextcloud_offer_still_valid(const char *id);
/* The person's answer: deleted (the UI moved it to the trash) or kept. */
void nextcloud_offer_answered(const char *id, bool deleted);

#ifdef __cplusplus
}
#endif
