// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * libdarwin-wifid.dylib: eliminate wifid's 17-90s WiFiManagerCreate startup stall and
 * dead-end synchronous XPC timeouts on iOS 27 (venus).
 *
 * 1. During the first FAST_BOOT_MS (5 s) after load, wifid repeatedly calls
 *    SCPreferencesLock + SCPreferencesCommitChanges + SCPreferencesUnlock on
 *    persistent UFS APFS, hammering open/write/fsync/close/unlink. Return TRUE
 *    immediately while preserving in-memory SCPreferences state and tracking
 *    fake lock depth per SCPreferencesRef so unlocks stay balanced.
 * 2. Short-circuit synchronous XPC calls to dead/unused services
 *    (com.apple.security.octagon, com.apple.passd.library,
 *    com.apple.DeviceAccess.xpc) to _xpc_error_connection_invalid.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <notify.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

typedef void *hw_xpc_object_t;
typedef void *hw_xpc_connection_t;
struct _xpc_dictionary_s;
extern const struct _xpc_dictionary_s _xpc_error_connection_invalid;
extern const char *xpc_connection_get_name(hw_xpc_connection_t conn);
extern hw_xpc_object_t xpc_connection_send_message_with_reply_sync(hw_xpc_connection_t conn, hw_xpc_object_t msg);

typedef const void *hw_sc_pref_ref;
extern Boolean SCPreferencesLock(hw_sc_pref_ref prefs, Boolean wait);
extern Boolean SCPreferencesCommitChanges(hw_sc_pref_ref prefs);
extern Boolean SCPreferencesApplyChanges(hw_sc_pref_ref prefs);
extern Boolean SCPreferencesUnlock(hw_sc_pref_ref prefs);

#define DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static struct { \
		const void *replacement; \
		const void *replacee; \
	} _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_replacement, \
		(const void *)(unsigned long)&_replacee \
	};

#define FAST_BOOT_MS 25000LL
#define MAX_FAKE_PREFS 8

static long long hw_boot_t0_ms = 0;
static volatile int hw_boot_done = 0;
static pthread_mutex_t hw_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
	hw_sc_pref_ref prefs;
	int depth;
} hw_fake_locks[MAX_FAKE_PREFS];
static unsigned long hw_fake_lock_count = 0;
static unsigned long hw_skipped_commits = 0;
static unsigned long hw_blocked_xpc = 0;
static int hw_logged_summary = 0;

static long long
hw_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

static int
hw_in_fast_boot(void)
{
	if (hw_boot_done) {
		return 0;
	}
	long long t0 = hw_boot_t0_ms;
	if (t0 == 0) {
		return 0;
	}
	return (hw_now_ms() - t0) < FAST_BOOT_MS;
}

static void
hw_maybe_log_summary(void)
{
	pthread_mutex_lock(&hw_lock);
	if (!hw_logged_summary) {
		hw_logged_summary = 1;
		unsigned long fl = hw_fake_lock_count;
		unsigned long sc = hw_skipped_commits;
		unsigned long bx = hw_blocked_xpc;
		pthread_mutex_unlock(&hw_lock);
		fprintf(stderr, "darwin-wifid: fast-boot ended (fake_locks=%lu skipped_commits=%lu blocked_xpc=%lu)\n",
		    fl, sc, bx);
		fflush(stderr);
		return;
	}
	pthread_mutex_unlock(&hw_lock);
}

__attribute__((constructor))
static void
hw_init(void)
{
	hw_boot_t0_ms = hw_now_ms();
	setpriority(PRIO_PROCESS, 0, -10);
	fprintf(stderr, "darwin-wifid: loaded pid=%d prio=%d fast_boot_ms=%lld\n",
	    (int)getpid(), getpriority(PRIO_PROCESS, 0), FAST_BOOT_MS);
	fflush(stderr);
}

static Boolean
hw_sc_lock(hw_sc_pref_ref prefs, Boolean wait)
{
	if (hw_in_fast_boot()) {
		pthread_mutex_lock(&hw_lock);
		int slot = -1;
		for (int i = 0; i < MAX_FAKE_PREFS; i++) {
			if (hw_fake_locks[i].prefs == prefs) {
				slot = i;
				break;
			}
			if (slot < 0 && hw_fake_locks[i].depth == 0) {
				slot = i;
			}
		}
		if (slot >= 0) {
			hw_fake_locks[slot].prefs = prefs;
			hw_fake_locks[slot].depth++;
			hw_fake_lock_count++;
			pthread_mutex_unlock(&hw_lock);
			return TRUE;
		}
		pthread_mutex_unlock(&hw_lock);
	} else {
		hw_maybe_log_summary();
	}
	return SCPreferencesLock(prefs, wait);
}
DYLD_INTERPOSE(hw_sc_lock, SCPreferencesLock)

static Boolean
hw_sc_commit(hw_sc_pref_ref prefs)
{
	if (hw_in_fast_boot()) {
		pthread_mutex_lock(&hw_lock);
		hw_skipped_commits++;
		pthread_mutex_unlock(&hw_lock);
		return TRUE;
	}
	hw_maybe_log_summary();
	return SCPreferencesCommitChanges(prefs);
}
DYLD_INTERPOSE(hw_sc_commit, SCPreferencesCommitChanges)

static Boolean
hw_sc_apply(hw_sc_pref_ref prefs)
{
	if (hw_in_fast_boot()) {
		pthread_mutex_lock(&hw_lock);
		hw_skipped_commits++;
		pthread_mutex_unlock(&hw_lock);
		return TRUE;
	}
	hw_maybe_log_summary();
	return SCPreferencesApplyChanges(prefs);
}
DYLD_INTERPOSE(hw_sc_apply, SCPreferencesApplyChanges)

static uint32_t
hw_notify_register_dispatch(const char *name, int *out_token, dispatch_queue_t queue, notify_handler_t handler)
{
	uint32_t ret = notify_register_dispatch(name, out_token, queue, handler);
	if (name != NULL && strcmp(name, "com.apple.intelligenceflow.session.start.local") == 0) {
		hw_boot_done = 1;
		hw_maybe_log_summary();
	}
	return ret;
}
DYLD_INTERPOSE(hw_notify_register_dispatch, notify_register_dispatch)

static Boolean
hw_sc_unlock(hw_sc_pref_ref prefs)
{
	pthread_mutex_lock(&hw_lock);
	for (int i = 0; i < MAX_FAKE_PREFS; i++) {
		if (hw_fake_locks[i].prefs == prefs && hw_fake_locks[i].depth > 0) {
			hw_fake_locks[i].depth--;
			if (hw_fake_locks[i].depth == 0) {
				hw_fake_locks[i].prefs = NULL;
			}
			pthread_mutex_unlock(&hw_lock);
			return TRUE;
		}
	}
	pthread_mutex_unlock(&hw_lock);
	return SCPreferencesUnlock(prefs);
}
DYLD_INTERPOSE(hw_sc_unlock, SCPreferencesUnlock)

static hw_xpc_object_t
hw_xpc_send_sync(hw_xpc_connection_t conn, hw_xpc_object_t msg)
{
	const char *svc = conn ? xpc_connection_get_name(conn) : NULL;
	if (svc != NULL &&
	    (strcmp(svc, "com.apple.security.octagon") == 0 ||
	     strcmp(svc, "com.apple.passd.library") == 0 ||
	     strcmp(svc, "com.apple.DeviceAccess.xpc") == 0)) {
		pthread_mutex_lock(&hw_lock);
		hw_blocked_xpc++;
		pthread_mutex_unlock(&hw_lock);
		return (hw_xpc_object_t)&_xpc_error_connection_invalid;
	}
	return xpc_connection_send_message_with_reply_sync(conn, msg);
}
DYLD_INTERPOSE(hw_xpc_send_sync, xpc_connection_send_message_with_reply_sync)
