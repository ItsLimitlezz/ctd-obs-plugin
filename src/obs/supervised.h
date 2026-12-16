/*
 * CTD OBS supervised mode, the OBS side (docs/supervised.md): run as Relay Pro's child process, with the CTD Relay
 * connection managed by Relay Pro (src/multistream.c) and the rules in src/supervised-core.c.
 *
 * - Once per data folder, on the first run in supervised mode, the default scene collection: "Camera N" scenes, one
 *   per extra feed of the profile, each a CTD Relay Feed source fitted to the canvas, "Wide" when there are several,
 *   and matching scenes on the vertical canvas (linked to the landscape ones). Only when the collection is still OBS's
 *   fresh one; never over a person's edits. Marked done in supervised.json (the plugin's settings folder).
 * - At every start, at once, and again whenever Relay's addresses may have changed (guest.feeds.changed,
 *   system.reset, a new event stream, the profile's status, a stopped stream, and every 30 s while an output has
 *   none): Send stream, OBS's main output and the vertical canvas's "CTD Relay" output to the profile's own inputs over
 *   loopback SRT (Relay's srtUrl; srtUrlReason when it gives none).
 * - The outputs feed Relay by themselves: started once set, started again after a drop (Relay's ingest asked again
 *   first, 1 s doubling to 15 s), a person's stop kept in <CTD_OBS_DATA_DIR>/ctd-obs/supervised-state.json until a
 *   person starts sending again. GetSupervisedState reports each output's state (supervised-core.h, sv_out_state).
 */

#pragma once

#include <obs-data.h>

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* After ms_init. Does nothing unless ms_managed(). */
void supervised_init(void);
void supervised_shutdown(void);

/* Send stream from Relay's ingest (srtUrl on loopback, never RTMP). Blocks on the network and on OBS's UI thread:
 * never call it on the UI thread. Fills response with ok, error, landscape and vertical ({set, server
 * ("srt://host:port", nothing secret), reason}), note. Relay giving an output no loopback srtUrl (null: the input
 * isn't marked "fed by CTD OBS (server)", or SRT is off) leaves that output unset with the reason: not an error. */
bool supervised_send_stream(obs_data_t *response);
/* The same on a thread of its own, for the dock (the UI thread); the outcome goes to the log and GetSupervisedState. */
void supervised_send_stream_async(void);

/* For the dock: one line per output the last Send stream decided about ("Landscape output: to Relay over loopback
 * SRT" / "Vertical output: not set (why)"), or NULL. bfree it. */
char *supervised_outputs_line(void);

/* obs-websocket vendor requests (registered by ws-relay.c). SendStreamToRelay's {"start": true} is a person starting
 * to send. */
void supervised_ws_send_stream(obs_data_t *request, obs_data_t *response, void *param);
void supervised_ws_state(obs_data_t *request, obs_data_t *response, void *param);

#ifdef __cplusplus
}
#endif
