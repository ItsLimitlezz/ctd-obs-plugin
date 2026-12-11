# OBS uplink to CTD Relay Pro

CTD Live Mobile controls CTD OBS through CTD Relay. With Relay Pro (CTD Relay API 1.21 and later), **CTD OBS connects
out to Relay**, and the phones' OBS sessions come back through that connection. Juan's rule: the OBS computer never
has a port opened or forwarded, for anything. The contract is CTD Relay's `docs/API.md` §12.3 ("OBS uplink"). Relay's
own side is `server/src/api/obs-uplink.ts`.

```
phone ──wss──▶ CTD Relay ◀──wss …/apps/{appId}/obs/uplink── CTD OBS plugin ──ws──▶ OBS 127.0.0.1:4455
```

## When it runs

All of these must be true:

- CTD OBS is connected to a CTD Relay whose `GET /api/v1/` says `apiRevision` 1.21 or later.
- The user has ticked "Let CTD Live Mobile control CTD OBS on this PC through CTD Relay" in the CTD Relay dock. That
  box was already there for the older dial-in.
- The plugin's registration (`PUT /apps/{appId}`) has gone through.

Untick the box, disconnect, or quit OBS, and the uplink closes.

## The password

- **On a CTD Relay with uplinks (1.21+):** OBS's WebSocket password is read from OBS's
  `plugin_config/obs-websocket/config.json` on this computer, used there to answer OBS's challenge, and wiped. It is
  **never sent to Relay**. `PUT /apps/{appId}/obs-websocket` still sends the port and whether OBS asks for a password,
  and every time it says `"password": null`, which takes back a password an older plugin version (or this one, before
  the server was upgraded) shared. It is idempotent; a password typed in Relay's own Settings stays (§12.1).
- **While the revision is unknown** (`GET /api/v1/` hasn't answered yet for this token), nothing is shared: the PUT
  waits, and `GET /api/v1/` is tried again every 30 s until it answers. A password never goes to a server that may
  have uplinks.
- **On an older CTD Relay:** the plugin dials in the way it did before. With the user's OK it sends the password, so
  Relay can reach OBS on the LAN.

## What it does

- **Connecting:** one WebSocket to `<API base>/apps/{appId}/obs/uplink`, subprotocol `ctd-obs-uplink.1`, with the
  plugin's own token. libcurl opens the connection (TLS and certificate checks as for every other call, through a
  proxy if one is set). The WebSocket framing is the plugin's own (`src/uplink/ws-core.c`), because libcurl's
  WebSocket support isn't in every OBS build.
- **Each session:** Relay sends `open`. The plugin then:
  - connects to `ws://127.0.0.1:<OBS's port>`;
  - takes the challenge out of OBS's Hello;
  - adds the answer to the client's Identify;
  - then passes every message both ways unchanged.

  OBS's close code goes back to Relay. If OBS can't be reached, the plugin closes the session with 4101. While OBS's
  WebSocket server is off (checked every 30 s), there is no uplink at all, as §12.3 asks.
- **Registration hiccups:** the uplink only goes off on a definite "not registered" answer to the heartbeat (404,
  409, 401, 403). A heartbeat that fails in a way that may pass (no answer, 5xx, 429) keeps it up, with its phones.
- **Scopes:** a stop for a missing `obs:write` lifts by itself once the scope is granted to the same token.
- **Liveness:** it answers Relay's pings. If nothing comes from Relay for 30 s, it reconnects. Backoff is 1, 2, 4,
  8, 16, then 30 s, each ±20 %, and goes back to 1 s after 60 s connected.
- **Refusals and close codes, as in §12.3:**

  | What Relay says | What the plugin does |
  |---|---|
  | 401 | stops; the dock says "connect to CTD Relay again" |
  | 403 | stops; the dock offers Allow for `obs:write` |
  | 409 `app_owned` | stops |
  | 404, or close 4301 | registers the app again, then retries |
  | 429, or close 4304 | waits for `Retry-After`, then retries |
  | close 4300 | another copy took over: stops, and the dock says so |
  | anything else | reconnects with backoff |
- **Limits:** an OBS message over 64 MiB minus 16 bytes closes its session (1009): Relay's 64 MiB limit is on the
  whole frame, which adds the `"<channel> "` prefix. At most 32 sessions at once. If more than 96 MB
  waits for Relay, the plugin reconnects, and it stops reading from OBS while 8 MB waits.

## Code

| File | What |
|---|---|
| `src/uplink/ws-core.c` | WebSocket client framing: the upgrade, masked frames out, frames in (fragments, control frames, size cap). Pure C. |
| `src/uplink/uplink-core.c` | The uplink's rules: `<channel> <payload>`, control messages, Hello/Identify rewrite and obs-websocket's auth answer, backoff, what each refusal or close code means. Pure C. |
| `src/uplink/uplink-engine.c` | The connections: one thread, libcurl CONNECT_ONLY, poll (WSAPoll on Windows). No libobs. |
| `src/uplink/uplink.c` | OBS's side: OBS's WebSocket settings, the log, the dock. |
| `src/multistream.c` | When to run it (`apiRevision`, the share box, registration); no password for 1.21+. |

## Tests

- `test/uplink/uplink-test.c` (`ctd-uplink-tests`, on 3 OSes) covers the framing and the rules. Expected values come
  from RFC 6455's example and Python's hashlib.
- `test/uplink/e2e/uplink_e2e.py` runs the real engine against a stand-in Relay written from §12.3 and a stand-in OBS
  that checks the password. It runs on Ubuntu, under the address and undefined-behaviour sanitizers, and covers:
  - two sessions at once;
  - a 3 MB answer;
  - ping and pong;
  - OBS's 4009 close passing through;
  - OBS unreachable or off (4101);
  - the password and auth never reaching Relay;
  - 4300, 401, 403, 409, and 404 then 429 then a connection;
  - a dropped connection, and 30 s of silence (both reconnect).
- **Not tested here:** a real Relay Pro and a real OBS. Check on a test build that CTD Live Mobile on mobile data
  controls OBS on another network, with no port opened anywhere but Relay's.
