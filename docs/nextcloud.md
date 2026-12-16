# Nextcloud uploads (CTD OBS F9)

Finished recordings and saved replay clips go to the person's Nextcloud by themselves, in the background. Each file is
checked twice. Only then does CTD OBS offer to delete the copy on this computer, and it never deletes anything by itself.

Set it up in **Settings ▸ CTD ▸ Nextcloud**: type the server (`cloud.example.com`) and press **Sign in…**. The browser
opens Nextcloud's own sign-in page, where the person signs in and allows "CTD OBS". Nothing is typed into CTD OBS but
the address.

## What happens to a file

| Step | What CTD OBS does |
|---|---|
| Queued | OBS reports the file: when a recording stops, at each split of a split recording (the output's `file_changed`), or when a replay clip is saved. Only while signed in, and only for the kinds that are ticked. |
| Settling | It waits until the file's size and time haven't changed for 10 s, so a file that OBS is still finishing (or remuxing) is never sent half-written. |
| Hashing | It reads the file once for its SHA-256 and notes its size and time. A read error is tried again (after 5, 10 and 20 s) before the file is marked failed. |
| Uploading | It sends it to `<folder>/<OBS profile>/<YYYY-MM-DD>/<file>`, with replay clips in a `Clips` folder there. If a file with that name is already there, or another queued file has claimed the name, it uses `name (2).ext`. An upload never replaces a file: the PUT says `If-None-Match: *` and the assembly says `Overwrite: F`, so if another device took the name in the meantime, CTD OBS picks the next free name. Files under 5 MB go in one PUT. Bigger files go in 32 MB chunks (Nextcloud's chunked upload v2), which survive a cut, a crash or quitting: next time, only the missing chunks are sent. If the server refuses a chunk that big, the chunk size is halved, but never under 5 MB or below what keeps the file within Nextcloud's 10000 chunks. The file keeps its time on Nextcloud (`X-OC-Mtime`). |
| Check 1 | The size Nextcloud reports for the file must equal the local size. |
| Check 2 | It reads the file back from Nextcloud and its SHA-256 must equal the local one: the same bytes, end to end. This downloads the file once. |
| Offer | With **offer to delete** ticked (the default), CTD OBS lists the checked files and asks: **Move to Trash**, **Keep all on this computer**, or **Ask me later**. |

CTD OBS keeps the ETag Nextcloud gives the file its upload created. It takes a file at the target as its own (after a
crash, or for the checks) only if it still has that ETag. If another file is there by then, CTD OBS leaves it alone
and sends its file again under another name. One exception: when a chunked upload's final assembly was cut off (a
quit, a sign-out, a timeout) while Nextcloud finished it, there is no ETag. A file of the same size at the target is
then read back, and taken as CTD OBS's own (both checks passed) only if its SHA-256 is the local file's; anything else
is left alone (never deleted) and the file goes under another name.

If a check fails, CTD OBS removes its own wrong copy from Nextcloud (`DELETE` with `If-Match` on that ETag, so never
anyone else's file) and sends the file again. If a check fails twice, the file is marked failed, its wrong copy is
removed, and the local file stays on this computer.

A network or server problem is retried by itself: after 5 s, then doubling up to 10 minutes, or after the server's
`Retry-After`. The section shows the reason, and **Try again now** skips the wait. A file that was already hashed
isn't read again for a retry.

## Deleting the local copy: the rules

- Never without the person saying so. The offer only appears while CTD OBS is neither streaming nor recording, and it
  never takes focus by itself.
- Only files that passed both checks.
- Only if the local file is still exactly the one that was checked, with the same size and modification time. A file
  that changed since is kept, and the person is told why.
- "Delete" means the Trash (Recycle Bin on Windows) via `QFile::moveToTrash`, so it can be restored. If the Trash
  refuses, the file stays and the person is told.
- Unticking **offer to delete** keeps every local copy and never asks.

## Streaming comes first

**Pause uploads while streaming** is on by default. While any output streams (OBS's stream, the vertical canvas's,
multistream targets), nothing is hashed, sent or read back. A transfer in progress stops within a second and picks up
where it was when the stream ends; a partly sent chunk is sent again. The final assembly of a chunked upload (one
request; the server joins the chunks) is the exception: it is not stopped by a stream starting, since Nextcloud
finishes it anyway and stopping it would only lose the new file's ETag. With the option off, uploads run at full speed
during a stream, which only makes sense when the connection has plenty to spare.

## The app password

- Login Flow v2 gives CTD OBS an app password of its own. The person can revoke it in Nextcloud
  (Settings ▸ Security ▸ Devices & sessions, where it appears as "CTD OBS").
- It is kept in the OS keychain: the login keychain on macOS (service "CTD OBS Nextcloud") or Credential Manager on
  Windows. On Linux, which has no keychain on every desktop, it is a file only this user can read (`0600`) in the CTD
  settings folder.
- It is never in `nextcloud.json`, a profile export (`ctd_settings_export` lists its files and this isn't one), a show
  profile, a URL or the log. Requests send it only in the `Authorization` header, over https; `http://` is accepted
  only for a Nextcloud on this computer. Certificates are checked, redirects are never followed, and the sign-in's
  answers must come from the server the person typed.
- **Sign out** stops a transfer in progress at once, revokes the password on the server, then removes it from the
  keychain. If CTD OBS quits first, or the server can't be reached, the sign-out is finished at the next start
  (`nextcloud.json` names the server and login to revoke; the password stays in the keychain until then, under an
  entry of its own, `revoke:<login>@<server>`, so signing in again to the same account meanwhile never has the new
  password revoked or deleted).
- A sign-in that doesn't complete (the person cancelled, the account couldn't be read, the keychain refused, the
  sign-in's answer named another server) revokes the app password it got, so none is left on the server unused.
- If Nextcloud refuses it (401), uploads stop and the section asks the person to sign in again. Queued files wait.
- On macOS, a CTD OBS build signed differently from the one that stored the password (an ad-hoc signed test build
  after an update) may make macOS ask once whether CTD OBS may read it.

## Files

| File (CTD settings folder) | Holds |
|---|---|
| `nextcloud.json` | server, login name, user id, display name, folder, the four options; a pending sign-out (server and login only) |
| `nextcloud-queue.json` | the queue: each file's path, target, size, time, SHA-256, chunk size, ETag and state. It is written before each step, so a crash or a quit resumes. Finished entries are dropped after 7 days. |

## Code

| | |
|---|---|
| `src/nextcloud/nc-core.c` | the rules, in pure C: server address, folder names, paths, PROPFIND parsing, chunk plan and resume, the checks, when a file may be offered, retry waits, the journal. Tests: `test/nextcloud` (179 checks). |
| `src/nextcloud/nc-client.c` | the calls (libcurl): Login Flow v2, the user id (OCS), revoking, MKCOL, PROPFIND, PUT, chunked upload v2, read-back, DELETE. End-to-end test: `test/nextcloud/e2e/nc-e2e.sh` against `nc_stub.py`, a stand-in Nextcloud that cuts a chunk off halfway and corrupts a file on request. |
| `src/nextcloud/nc-keychain.c` | the keychain (macOS, Windows) or the `0600` file (Linux) |
| `src/nextcloud/nextcloud.c` | OBS's side: settings, the queue, the worker thread, OBS's events, pausing while live. Quitting while it records and uploads: `test/nextcloud/shutdown/nc-shutdown-test.sh` (Linux, the real code in a real libobs against the stand-in) |
| `src/ui/nextcloud-section.cpp` | the Settings ▸ CTD group and the delete offer |

Threads: OBS's events only add files to the queue. Everything that touches the network or reads a whole file runs on
one worker thread (`ctd-nextcloud`). The UI never waits on it. The queue's lock is never held across a network call,
a file read or a write to disk.

Quitting (even while recording, or with an upload under way) never waits on Nextcloud: the transfer or hash in
progress stops within a second, its file stays in the queue as it was, and the next start resumes it (a chunked
upload sends only the chunks the server doesn't have). CTD OBS follows the recording output's split files through a
weak reference only, so it never keeps a recording alive after OBS lets go of it: OBS stops its video before it
unloads plugins, and a recording destroyed after that could never finish stopping.

## Not in v1

- The vertical canvas's own recordings (its recording output isn't reported by OBS's frontend API).
- With OBS's "Automatically remux to mp4" on, the original recording (for example `.mkv`) is uploaded, not the remuxed
  copy.
- A speed limit while streaming. There is only pause or full speed.
- Choosing the folder from a list of Nextcloud's folders. It is typed, and created if missing.
