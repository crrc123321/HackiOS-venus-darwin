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
#include <dlfcn.h>
#include <stdio.h>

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

__attribute__((constructor))
static void
darwin_lsreg_init(void)
{
	Class cls;
	Method m1, m2;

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
}
