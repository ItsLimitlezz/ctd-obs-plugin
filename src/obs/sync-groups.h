/*
 * Sync groups in OBS (SPEC S9 to S15, CTD OBS F6 docs/timecode-sync.md): a thread that, ten times a second, gathers
 * every CTD source that names a sync group (CTD Live, CTD Relay Feed), runs each group's controller
 * (src/engine/sync-group.c) on their timecode, and hands each member its group delay. Local members (any other source,
 * F6) sit on the group's real-time line plus a nudge, delayed with their audio sync offset and a "CTD sync delay"
 * filter. While OBS is live, changes are held until Sync all, unless the group's Auto-sync is on.
 *
 * The group settings (mode, max delay, fixed latency, Auto-sync, local members with their nudge and the sync offset
 * they had) live in sync-groups.json in the CTD settings folder; a CTD source's membership is its own setting.
 */

#pragma once

#include "sync-group.h"
#include "../sync/sync-plan.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What a source tells the manager each round ("void get_sync(in ptr info)") */
struct ctd_sync_info {
	char group[64];    /* empty: in no group */
	bool engine;       /* running (not paused or idle) */
	bool timecode;     /* locked now */
	bool pinned;       /* has had timecode */
	double tc_seconds; /* at the pin, seconds since midnight */
	uint64_t pin_ns;   /* host clock */
	double fps;
	bool settled; /* its delays have arrived */
	int delay_ms; /* the group delay it holds now */
	char timecode_text[16];
	/* F6: for the reason it can't be measured */
	int timecode_input;     /* enum ctd_timecode_source: 0 none */
	char path[256];         /* a CTD Live source's MediaMTX path */
	char relay_profile[64]; /* a CTD Relay Feed source's profile and feed ("landscape", "guest/<slot>") */
	char relay_feed[96];
};

/* for the CTD Relay · Feeds dock and GetSyncGroups (S15): up to 16 CTD members and 16 local members a group */
#define CTD_SYNC_VIEW_MEMBERS (2 * SYNC_MAX_MEMBERS)
struct ctd_sync_member_view {
	char source[256];
	enum sync_state state;
	char timecode[16];
	double offset_ms;
	double delay_ms; /* applied */
	bool reference;
	/* F6 */
	enum sync_member_kind kind;
	char uuid[40]; /* a local member's source UUID */
	bool pending;  /* a new delay waits for Sync all */
	int pending_ms;
	int nudge_ms;   /* a local member's */
	int nudge_step; /* the dock's − and + */
	bool at_limit;  /* a local member's picture delay is held at its filter's limit */
	enum sync_reason reason;
};

struct ctd_sync_group_view {
	char name[64];
	enum sync_mode mode;
	int max_delay_ms;
	int fixed_latency_ms;
	bool auto_sync; /* F6: changes apply while live too */
	bool live;      /* some OBS output is active */
	int pending;    /* members whose new delay waits for Sync all */
	int count;
	struct ctd_sync_member_view members[CTD_SYNC_VIEW_MEMBERS];
};

void sync_groups_start(void);
void sync_groups_stop(void);

/* every group that has members, up to max; returns how many */
size_t sync_groups_snapshot(struct ctd_sync_group_view *out, size_t max);
/* changes a group's settings (a negative value keeps that one); saved at once. mode: 0 align, 1 fixed latency */
bool sync_groups_configure(const char *name, int mode, int max_delay_ms, int fixed_latency_ms);

/* F6, any thread. auto_sync: 0 off, 1 on (saved). */
bool sync_groups_set_auto(const char *name, bool auto_sync);
/* Sync all: the group's pending delays are applied at the next round. False for an unknown group. */
bool sync_groups_sync_now(const char *name);
/* A local member (not a CTD source: those join with their own setting). error: why not, for people. */
bool sync_groups_add_local(const char *group, const char *source_name, char *error, size_t error_size);
/* Takes a local member out (its sync offset back, the filter removed). By name, or by its source's UUID (which also
 * works once the source is gone). */
bool sync_groups_remove_local(const char *source_name);
bool sync_groups_remove_local_uuid(const char *uuid);
/* A local member's nudge, absolute (held to ±5000 ms); applied at once. */
bool sync_groups_nudge(const char *source_name, int nudge_ms);
bool sync_groups_nudge_uuid(const char *uuid, int nudge_ms);
/* every source that could be a local member now, names separated by '\n' (bfree it) */
char *sync_groups_local_candidates(void);

#ifdef __cplusplus
}
#endif
