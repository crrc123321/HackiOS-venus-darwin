// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * LaunchServices registration shim for iOS 27 (24B119).
 *
 * Procursus uicache (and legacy helpers) call -[LSApplicationWorkspace
 * registerApplicationDictionary:] which iOS 27's CoreServices refuses client-side
 * ("You cannot use -[LSApplicationWorkspace registerApplicationDictionary:] to
 * register applications anymore"). Translate both registerApplicationDictionary:
 * selectors to registerContainerizedApplicationWithInfoDictionaries:... so uicache
 * and package install scripts work unchanged when the caller carries the
 * required CoreServices post-installation entitlements.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <crt_externs.h>
#include <dlfcn.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

@interface LSApplicationWorkspace : NSObject
- (id)registerContainerizedApplicationWithInfoDictionaries:(id)info
                                             operationUUID:(id)uuid
                                            requestContext:(id)ctx
                                              saveObserver:(id)obs
                                         registrationError:(NSError **)err;
@end

static BOOL
darwin_lsreg_register_dict(id self, NSDictionary *dict)
{
	SEL target = @selector(registerContainerizedApplicationWithInfoDictionaries:operationUUID:requestContext:saveObserver:registrationError:);
	NSError *err = nil;
	id res;

	if (!dict) {
		return NO;
	}
	if (![self respondsToSelector:target]) {
		fprintf(stderr, "darwin: lsreg: target selector missing\n");
		return NO;
	}
	res = [self registerContainerizedApplicationWithInfoDictionaries:@[dict]
	                                                   operationUUID:[NSUUID UUID]
	                                                  requestContext:nil
	                                                    saveObserver:nil
	                                               registrationError:&err];
	if (!res || err) {
		fprintf(stderr, "darwin: lsreg: failed: %s\n",
		        err ? [[err description] UTF8String] : "(null result)");
		return NO;
	}
	return YES;
}

static BOOL
darwin_register_dict(id self, SEL _cmd, NSDictionary *dict)
{
	(void)_cmd;
	return darwin_lsreg_register_dict(self, dict);
}

static BOOL
darwin_register_dict_notif(id self, SEL _cmd, NSDictionary *dict, int notif)
{
	(void)_cmd;
	(void)notif;
	return darwin_lsreg_register_dict(self, dict);
}

typedef BOOL (*darwin_rebuild_imp_t)(id, SEL, BOOL, BOOL, BOOL);
static darwin_rebuild_imp_t orig_rebuild_databases = NULL;

static BOOL
darwin_lsreg_run_uicache(NSString *path)
{
	char *argv[] = {
		(char *)"/var/jb/usr/bin/uicache",
		(char *)"-p",
		(char *)[path fileSystemRepresentation],
		NULL
	};
	pid_t pid = 0;
	int status = 0;

	if (posix_spawn(&pid, "/var/jb/usr/bin/uicache", NULL, NULL, argv, *_NSGetEnviron()) != 0) {
		return NO;
	}
	if (waitpid(pid, &status, 0) <= 0) {
		return NO;
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/*
 * TrollStore Lite's "Rebuild Icon Cache" (trollstorehelper refresh-all) calls
 * _LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:, which wipes
 * non-standard /var/jb/Applications/*.app entries from LaunchServices, and its own
 * refreshAppRegistrations() only knows about /var/containers/Bundle/Application
 * containers (not /var/jb/Applications). Re-register /var/jb/Applications/*.app
 * right after the rebuild finishes, before trollstorehelper restarts backboardd.
 */
static void
darwin_lsreg_reregister_jb_apps(void)
{
	static BOOL in_reregister = NO;

	if (in_reregister || access("/var/jb/usr/bin/uicache", X_OK) != 0) {
		return;
	}
	in_reregister = YES;
	@autoreleasepool {
		NSFileManager *fm = [NSFileManager defaultManager];
		NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:@"/var/jb/Applications" error:nil];

		for (NSString *item in items) {
			if (![item hasSuffix:@".app"]) {
				continue;
			}
			BOOL isDir = NO;
			NSString *sysPath = [@"/Applications" stringByAppendingPathComponent:item];
			if ([fm fileExistsAtPath:sysPath isDirectory:&isDir] && isDir) {
				continue;
			}
			NSString *appPath = [@"/var/jb/Applications" stringByAppendingPathComponent:item];
			if (![fm fileExistsAtPath:appPath isDirectory:&isDir] || !isDir) {
				continue;
			}
			NSString *plistLink = [fm destinationOfSymbolicLinkAtPath:
			    [appPath stringByAppendingPathComponent:@"Info.plist"] error:nil];
			NSString *realPath = plistLink ? [plistLink stringByDeletingLastPathComponent] : nil;

			for (int attempt = 0; attempt < 3; attempt++) {
				if (darwin_lsreg_run_uicache(appPath) ||
				    (realPath && darwin_lsreg_run_uicache(realPath))) {
					break;
				}
				sleep(1);
			}
		}
	}
	in_reregister = NO;
}

static BOOL
darwin_rebuild_databases(id self, SEL _cmd, BOOL sys, BOOL internal, BOOL user)
{
	BOOL ret = orig_rebuild_databases ? orig_rebuild_databases(self, _cmd, sys, internal, user) : NO;

	darwin_lsreg_reregister_jb_apps();
	return ret;
}

__attribute__((constructor))
static void
darwin_lsreg_init(void)
{
	Class cls;
	Method m1, m2, m3;

	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
	cls = objc_getClass("LSApplicationWorkspace");
	if (!cls) {
		return;
	}
	m1 = class_getInstanceMethod(cls, @selector(registerApplicationDictionary:));
	if (m1) {
		method_setImplementation(m1, (IMP)darwin_register_dict);
	}
	m2 = class_getInstanceMethod(cls, @selector(registerApplicationDictionary:withObserverNotification:));
	if (m2) {
		method_setImplementation(m2, (IMP)darwin_register_dict_notif);
	}
	m3 = class_getInstanceMethod(cls, @selector(_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:));
	if (m3) {
		orig_rebuild_databases = (darwin_rebuild_imp_t)method_setImplementation(m3, (IMP)darwin_rebuild_databases);
	}
}
