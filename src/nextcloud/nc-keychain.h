/*
 * Nextcloud uploads: where the app password lives. Never in a settings file, a profile export or a show profile:
 *
 * - macOS: the login keychain (a generic password, service "CTD OBS Nextcloud").
 * - Windows: Credential Manager (a generic credential "CTD OBS Nextcloud:<account>", this user only).
 * - Linux: a file only this user can read (0600) in CTD OBS's settings folder, as there is no keychain every desktop
 *   has. The folder is set with nc_secret_set_file_dir.
 *
 * account is "<login>@<server>". C only, no libobs.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

bool nc_secret_set(const char *account, const char *secret);
/* False when there is none (or it can't be read). */
bool nc_secret_get(const char *account, char *out, size_t size);
/* True when it is gone afterwards (also when there was none). */
bool nc_secret_delete(const char *account);

/* Linux only (ignored elsewhere): the folder for the 0600 file. */
void nc_secret_set_file_dir(const char *dir);

#ifdef __cplusplus
}
#endif
