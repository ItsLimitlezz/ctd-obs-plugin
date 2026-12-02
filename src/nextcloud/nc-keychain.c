/*
 * Nextcloud uploads: the app password in the OS keychain (nc-keychain.h).
 */

#include "nc-keychain.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NC_SECRET_SERVICE "CTD OBS Nextcloud"

#if defined(__APPLE__)

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

static CFMutableDictionaryRef base_query(const char *account)
{
	CFMutableDictionaryRef q =
		CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFStringRef acc = CFStringCreateWithCString(NULL, account, kCFStringEncodingUTF8);
	if (!q || !acc) {
		if (q)
			CFRelease(q);
		if (acc)
			CFRelease(acc);
		return NULL;
	}
	CFDictionarySetValue(q, kSecClass, kSecClassGenericPassword);
	CFDictionarySetValue(q, kSecAttrService, CFSTR(NC_SECRET_SERVICE));
	CFDictionarySetValue(q, kSecAttrAccount, acc);
	CFRelease(acc);
	return q;
}

bool nc_secret_set(const char *account, const char *secret)
{
	CFMutableDictionaryRef q = base_query(account);
	if (!q)
		return false;
	CFDataRef data = CFDataCreate(NULL, (const UInt8 *)secret, (CFIndex)strlen(secret));
	if (!data) {
		CFRelease(q);
		return false;
	}
	SecItemDelete(q);
	CFMutableDictionaryRef add = CFDictionaryCreateMutableCopy(NULL, 0, q);
	OSStatus st = errSecAllocate;
	if (add) {
		CFDictionarySetValue(add, kSecValueData, data);
		CFDictionarySetValue(add, kSecAttrLabel, CFSTR(NC_SECRET_SERVICE));
		st = SecItemAdd(add, NULL);
		CFRelease(add);
	}
	if (st == errSecDuplicateItem) {
		/* the old item couldn't be deleted (made by a differently signed build): update it instead */
		CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
									 &kCFTypeDictionaryValueCallBacks);
		if (attrs) {
			CFDictionarySetValue(attrs, kSecValueData, data);
			st = SecItemUpdate(q, attrs);
			CFRelease(attrs);
		}
	}
	CFRelease(data);
	CFRelease(q);
	return st == errSecSuccess;
}

bool nc_secret_get(const char *account, char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	CFMutableDictionaryRef q = base_query(account);
	if (!q)
		return false;
	CFDictionarySetValue(q, kSecReturnData, kCFBooleanTrue);
	CFDictionarySetValue(q, kSecMatchLimit, kSecMatchLimitOne);
	CFTypeRef result = NULL;
	const OSStatus st = SecItemCopyMatching(q, &result);
	CFRelease(q);
	if (st != errSecSuccess || !result)
		return false;
	bool ok = false;
	if (CFGetTypeID(result) == CFDataGetTypeID()) {
		const CFIndex len = CFDataGetLength((CFDataRef)result);
		if (len > 0 && (size_t)len < size) {
			memcpy(out, CFDataGetBytePtr((CFDataRef)result), (size_t)len);
			out[len] = '\0';
			ok = true;
		}
	}
	CFRelease(result);
	return ok;
}

bool nc_secret_delete(const char *account)
{
	CFMutableDictionaryRef q = base_query(account);
	if (!q)
		return false;
	const OSStatus st = SecItemDelete(q);
	CFRelease(q);
	return st == errSecSuccess || st == errSecItemNotFound;
}

void nc_secret_set_file_dir(const char *dir)
{
	(void)dir;
}

#elif defined(_WIN32)

#include <windows.h>
#include <wincred.h>

static bool target_name(const char *account, wchar_t *out, int size)
{
	char name[1100];
	snprintf(name, sizeof(name), "%s:%s", NC_SECRET_SERVICE, account);
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, out, size) > 0;
}

bool nc_secret_set(const char *account, const char *secret)
{
	wchar_t target[1100];
	if (!target_name(account, target, 1100))
		return false;
	CREDENTIALW cred;
	memset(&cred, 0, sizeof(cred));
	cred.Type = CRED_TYPE_GENERIC;
	cred.TargetName = target;
	cred.CredentialBlobSize = (DWORD)strlen(secret);
	cred.CredentialBlob = (LPBYTE)secret;
	cred.Persist = CRED_PERSIST_LOCAL_MACHINE; /* this user, this computer; not roamed */
	cred.UserName = L"CTD OBS";
	return CredWriteW(&cred, 0) != FALSE;
}

bool nc_secret_get(const char *account, char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	wchar_t target[1100];
	if (!target_name(account, target, 1100))
		return false;
	PCREDENTIALW cred = NULL;
	if (!CredReadW(target, CRED_TYPE_GENERIC, 0, &cred) || !cred)
		return false;
	bool ok = false;
	if (cred->CredentialBlobSize > 0 && cred->CredentialBlobSize < size) {
		memcpy(out, cred->CredentialBlob, cred->CredentialBlobSize);
		out[cred->CredentialBlobSize] = '\0';
		ok = true;
	}
	SecureZeroMemory(cred->CredentialBlob, cred->CredentialBlobSize);
	CredFree(cred);
	return ok;
}

bool nc_secret_delete(const char *account)
{
	wchar_t target[1100];
	if (!target_name(account, target, 1100))
		return false;
	return CredDeleteW(target, CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
}

void nc_secret_set_file_dir(const char *dir)
{
	(void)dir;
}

#else /* Linux and others: a 0600 file */

#include "../show/sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static char secret_dir[1024];

void nc_secret_set_file_dir(const char *dir)
{
	snprintf(secret_dir, sizeof(secret_dir), "%s", dir ? dir : "");
}

static bool secret_path(const char *account, char *out, size_t size)
{
	if (!secret_dir[0])
		return false;
	char hex[65];
	sha256_hex(account, strlen(account), hex);
	hex[16] = '\0';
	const int n = snprintf(out, size, "%s/nextcloud-secret-%s", secret_dir, hex);
	return n > 0 && (size_t)n < size;
}

bool nc_secret_set(const char *account, const char *secret)
{
	char path[1200];
	if (!secret_path(account, path, sizeof(path)))
		return false;
	unlink(path);
	const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0)
		return false;
	const size_t len = strlen(secret);
	const bool ok = fchmod(fd, 0600) == 0 && write(fd, secret, len) == (ssize_t)len && fsync(fd) == 0;
	close(fd);
	if (!ok)
		unlink(path);
	return ok;
}

bool nc_secret_get(const char *account, char *out, size_t size)
{
	if (size)
		out[0] = '\0';
	char path[1200];
	if (!secret_path(account, path, sizeof(path)))
		return false;
	const int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	const ssize_t n = read(fd, out, size - 1);
	close(fd);
	if (n <= 0) {
		out[0] = '\0';
		return false;
	}
	out[n] = '\0';
	return true;
}

bool nc_secret_delete(const char *account)
{
	char path[1200];
	if (!secret_path(account, path, sizeof(path)))
		return false;
	return unlink(path) == 0 || errno == ENOENT;
}

#endif
