# "Send stream" from another network: SRT

The dock's **Send stream** sets OBS's stream (and the vertical canvas's "CTD Relay" output) from the chosen
profile's `GET /api/v1/profiles/{id}/ingest`. Which transport it picks depends on where this OBS is:

| The Relay address typed in the dock | OBS streams with | Server field | Stream key |
| --- | --- | --- | --- |
| a LAN host (RFC 1918, loopback, link-local, CGNAT, `*.local`, `*.lan`, a bare name) | RTMP | `serverUrl` | the feed's `streamKey` |
| anything else (OBS is on another network) | SRT | the feed's `srtUrl`, **as given** | empty |
| supervised by Relay Pro (`CTD_OBS_SUPERVISED=1`, docs/supervised.md) | SRT on loopback, never RTMP | the feed's `srtUrl`, as given, which must be `srt://` to a loopback host | empty |

Rules (agreed with Relay, API v1.18 / v1.22):

- RTMP (port 1935) is LAN-only. From another network it is never used, and there is no public-host swap any more:
  the plugin no longer rewrites a LAN ingest host into the Relay's public host.
- `srtUrl` is used exactly as Relay gives it. Its `streamid` carries the key and, while Relay's SRT encryption is
  on, `passphrase` carries the encryption; a sender without it is refused.
- If a feed has no `srtUrl`, or its host is a LAN address while OBS is off the LAN, nothing is changed. The dock
  says "Set Relay's Ingest host to your public address (Relay → Settings)" (or, when Relay reports SRT off, to
  turn SRT on), instead of guessing.
- The SRT address is a secret: the dialog shows only `srt://host:port`, and the log never has it.
- The vertical canvas takes an SRT server with an empty key (ctd-vertical-canvas `ctd_vertical_set_output`). An
  older canvas refuses it, and the vertical address goes to the clipboard instead, as for Aitum.
- At every stream start over SRT to Relay, the dock asks Relay for the profile's addresses again. When the feed
  with the same stream id has a different passphrase it shows "Relay's SRT passphrase changed: press Send stream
  again" (and logs that, without the passphrase).

In supervised mode the dock's Send stream, the vendor request `SendStreamToRelay` and the first run all go through
`src/obs/supervised.c`: no dialog, no codec switch (a non-H.264/AAC encoder is reported), and a missing or
non-loopback `srtUrl` leaves that output unset (with the reason, in `GetSupervisedState` and the dock) rather than
falling back to RTMP; the other output is still set.

The OBS computer never opens or forwards a port for any of this: OBS dials out to Relay (SRT caller), as the uplink
does for obs-websocket (`docs/obs-uplink.md`).
