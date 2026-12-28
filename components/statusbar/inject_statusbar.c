/*
 * Status bar punch-hole clearance & Dynamic Island status bar / capability support.
 *
 * 1. DynamicSplit (iPhone 16 Pro Max status bar, active whenever boot-arg island=0 is not set):
 *    SpringBoard pushes an iPhone 16 Pro Max exclusionArea (y = 14.0 pt), which makes iOS 27's
 *    SystemStatusUI automatically choose STUIStatusBarVisualProvider_DynamicSplit (53.67 pt tall,
 *    16 pt font, vertically centered with the island, native squishy avoidance animations).
 *    Because our underlying identity (iPhone 11 Pro Max) has a 39 pt display corner radius rather
 *    than iPhone 16 Pro Max's 55 pt, DynamicSplit's edgeInsets subtracts floor(3*(39-55)/10)/3 =
 *    -5/3 pt from top, left, and right. Hooking additionalEdgeInsetAdjustments restores exact
 *    iPhone 16 Pro Max top/right alignment (top = 0, right = 18 pt) and adds board-specific
 *    leading padding (shift * 0.625 = +15 pt -> left = 32 pt on venus) so the leading clock and
 *    expanded/squished items stay clear of Xiaomi Mi 11's top-left punch-hole camera.
 *
 * 2. FixedSplit / Split* fallback (used when boot-arg island=0 disables Dynamic Island):
 *    Moves leadingCenteringOffset past a top-left hole-punch camera by the board's
 *    statusbar_leading_shift (from arch/arm64/boot/dts/NAME/board.dts via user_boards.h).
 *
 * 3. App-side MobileGestalt DeviceSupportsDynamicIsland = YES (when island=0 is not set):
 *    Because this file is linked into libdarwin-statusbar.dylib (injected into all @apps such as
 *    MobileTimer, Music, VoiceMemos, MobileSafari, etc.), patching MGCopyAnswer/MGGetBoolAnswer
 *    here unlocks Live Activities / Dynamic Island in every app with zero inject.conf overhead
 *    (SpringBoard itself is handled by libdarwin-island.dylib).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "user_boards.h"      /* generated from arch/arm64/boot/dts/NAME/board.dts by tools/boards.py gen */

typedef struct {
	double top, left, bottom, right;
} sb_edge_insets_t;

static const char *const providers[] = {
	"_UIStatusBarVisualProvider_Split", "_UIStatusBarVisualProvider_Split828", "_UIStatusBarVisualProvider_Split1080",
	"_UIStatusBarVisualProvider_Split1080_Wide", "_UIStatusBarVisualProvider_Split1125",
	"_UIStatusBarVisualProvider_Split1170", "_UIStatusBarVisualProvider_Split1170_Wide",
	"_UIStatusBarVisualProvider_Split1242", "_UIStatusBarVisualProvider_Split1284",
	"_UIStatusBarVisualProvider_Split1284_Wide", "_UIStatusBarVisualProvider_FixedSplit",
	"_UIStatusBarVisualProvider_CustomSplit",
	"STUIStatusBarVisualProvider_Split", "STUIStatusBarVisualProvider_FixedSplit",
	"STUIStatusBarVisualProvider_Split1125", "STUIStatusBarVisualProvider_Split1080",
	"STUIStatusBarVisualProvider_Split1080_Wide", "STUIStatusBarVisualProvider_Split1170",
	"STUIStatusBarVisualProvider_Split1170_Wide", "STUIStatusBarVisualProvider_Split1242",
	"STUIStatusBarVisualProvider_Split1284", "STUIStatusBarVisualProvider_Split828",
	"STUIStatusBarVisualProvider_Split1284_Wide",
};

static __thread int depth;      /* > 0 inside a hooked metric: a call to the superclass's is not shifted again */

/* --- App-side MobileGestalt patch for DeviceSupportsDynamicIsland --- */
typedef CFTypeRef (*sb_mg_copy_err_fn)(CFStringRef, void *, int *);
static sb_mg_copy_err_fn sb_real_MGCopyAnswerWithError;

static bool
sb_is_island_key(CFStringRef key)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	       CFStringCompare(key, CFSTR("DeviceSupportsDynamicIsland"), 0) == kCFCompareEqualTo;
}

static bool
sb_our_MGGetBoolAnswer(CFStringRef key)
{
	CFTypeRef answer;
	bool yes;

	if (sb_is_island_key(key)) {
		return true;
	}
	answer = sb_real_MGCopyAnswerWithError(key, NULL, NULL);
	yes = (answer != NULL && answer == kCFBooleanTrue);
	if (answer != NULL) {
		CFRelease(answer);
	}
	return yes;
}

static CFTypeRef
sb_our_MGCopyAnswer(CFStringRef key)
{
	if (sb_is_island_key(key)) {
		return kCFBooleanTrue;
	}
	return sb_real_MGCopyAnswerWithError(key, NULL, NULL);
}

static bool
sb_branch_patch(const char *name, const void *to)
{
	void *at = dlsym(RTLD_DEFAULT, name);
	uint64_t where, target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	uint32_t words[4] = { 0x58000050U, 0xd61f0200U, (uint32_t)target, (uint32_t)(target >> 32) };
	vm_address_t page;
	vm_size_t len;

	if (at == NULL) {
		return false;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	if (*(const uint32_t *)(uintptr_t)where == 0x58000050U) {
		return true; /* already patched */
	}
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
}

static void
enable_app_dynamic_island(void)
{
	const char *prog = getprogname();

	/* SpringBoard is patched by libdarwin-island.dylib. */
	if (prog != NULL && strcmp(prog, "SpringBoard") == 0) {
		return;
	}
	sb_real_MGCopyAnswerWithError = (sb_mg_copy_err_fn)dlsym(RTLD_DEFAULT, "MGCopyAnswerWithError");
	if (sb_real_MGCopyAnswerWithError == NULL) {
		return;
	}
	sb_branch_patch("MGCopyAnswer", (const void *)sb_our_MGCopyAnswer);
	sb_branch_patch("MGGetBoolAnswer", (const void *)sb_our_MGGetBoolAnswer);
}

/* The points this board's status bar is shifted by: its row of the generated table, by the name the
 * loader put in /chosen/darwin-board. 0 for a board that is not there or asks for none. */
static double
leading_shift(void)
{
	double points = 0;
	io_registry_entry_t chosen = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/chosen");

	if (chosen) {
		CFTypeRef board = IORegistryEntryCreateCFProperty(chosen, CFSTR("darwin-board"), kCFAllocatorDefault, 0);
		if (board && CFGetTypeID(board) == CFDataGetTypeID()) {
			CFIndex n = CFDataGetLength((CFDataRef)board);
			const UInt8 *p = CFDataGetBytePtr((CFDataRef)board);

			if (n > 0 && p[n - 1] == 0) n--;        /* (the property is a string with its end) */
			for (size_t i = 0; i < sizeof(darwin_user_boards) / sizeof(darwin_user_boards[0]); i++) {
				const char *name = darwin_user_boards[i].name;

				if (strlen(name) == (size_t)n && memcmp(p, name, (size_t)n) == 0) {
					points = darwin_user_boards[i].statusbar_leading_shift;
				}
			}
		}
		if (board) CFRelease(board);
		IOObjectRelease(chosen);
	}
	return points;
}

/* Ignore inherited methods: changing one must not hook its superclass twice. */
static Method
own_class_method(Class cls, SEL sel)
{
	Method method = class_getClassMethod(cls, sel);
	Class parent = class_getSuperclass(cls);
	return method && (!parent || method != class_getClassMethod(parent, sel)) ? method : NULL;
}

/* Hook STUIStatusBarVisualProvider_DynamicSplit.additionalEdgeInsetAdjustments for exact
 * iPhone 16 Pro Max alignment (compensating the 39 pt vs 55 pt corner-radius delta) plus
 * board-specific leading punch-hole clearance. */
static sb_edge_insets_t (*orig_dyn_edge_adjustments)(id, SEL);
static double dyn_left_pad;

static sb_edge_insets_t
our_dyn_edge_adjustments(id self, SEL _cmd)
{
	sb_edge_insets_t adj = orig_dyn_edge_adjustments(self, _cmd);
	double comp = 0.0;
	SEL s_sb = sel_registerName("statusBar");
	SEL s_scr = sel_registerName("_effectiveTargetScreen");
	SEL s_scale = sel_registerName("_nativeScale");
	SEL s_rad = sel_registerName("_displayCornerRadiusIgnoringZoom");

	if (self != nil && class_respondsToSelector(object_getClass(self), s_sb)) {
		id sb = ((id (*)(id, SEL))objc_msgSend)(self, s_sb);
		if (sb != nil && class_respondsToSelector(object_getClass(sb), s_scr)) {
			id scr = ((id (*)(id, SEL))objc_msgSend)(sb, s_scr);
			if (scr != nil &&
			    class_respondsToSelector(object_getClass(scr), s_scale) &&
			    class_respondsToSelector(object_getClass(scr), s_rad)) {
				double scale = ((double (*)(id, SEL))objc_msgSend)(scr, s_scale);
				double radius = ((double (*)(id, SEL))objc_msgSend)(scr, s_rad);
				if (scale > 0.0 && radius > 0.0 && radius < 55.0) {
					double d12 = floor(scale * (radius - 55.0) / 10.0) / scale;
					if (d12 < 0.0) {
						comp = -d12; /* +5/3 pt on iPhone 11 Pro Max (39 pt radius) */
					}
				}
			}
		}
	}
	adj.top += comp;
	adj.left += comp + dyn_left_pad;
	adj.right += comp;
	return adj;
}

static bool
hook_dynamic_split(double shift)
{
	Class cls = objc_getClass("STUIStatusBarVisualProvider_DynamicSplit");
	SEL sel = sel_registerName("additionalEdgeInsetAdjustments");
	Method method = cls ? class_getInstanceMethod(cls, sel) : NULL;
	const char *types = method ? method_getTypeEncoding(method) : NULL;

	if (types == NULL || strstr(types, "=dddd}") == NULL) {
		return false;
	}
	orig_dyn_edge_adjustments = (sb_edge_insets_t (*)(id, SEL))method_getImplementation(method);
	dyn_left_pad = shift > 0.0 ? (shift * 0.625) : 0.0; /* venus: 24 * 0.625 = +15 pt -> left = 32 pt */
	method_setImplementation(method, (IMP)our_dyn_edge_adjustments);
	return true;
}

__attribute__((constructor))
static void
statusbar26_init(void)
{
	char args[1024] = "";
	size_t args_size = sizeof(args) - 1;
	bool island_enabled = !(sysctlbyname("kern.bootargs", args, &args_size, NULL, 0) == 0 &&
	                        strstr(args, "island=0") != NULL);
	SEL sel = sel_registerName("leadingCenteringOffset");
	const double shift = leading_shift();
	unsigned hooked = 0;
	bool dyn_hooked = false;

	if (island_enabled) {
		enable_app_dynamic_island();
		dyn_hooked = hook_dynamic_split(shift);
	}
	if (shift > 0) {
		for (size_t i = 0; i < sizeof(providers) / sizeof(providers[0]); i++) {
			Class cls = objc_getClass(providers[i]);
			Method method = cls ? own_class_method(cls, sel) : NULL;
			const char *types = method ? method_getTypeEncoding(method) : NULL;

			if (types == NULL || strcmp(types, "d16@0:8") != 0) continue;
			double (*original)(id, SEL) = (double (*)(id, SEL))method_getImplementation(method);
			double (^shifted)(id) = ^double (id self) {
				depth++;
				double offset = original(self, sel);
				depth--;
				return depth == 0 ? offset + shift : offset;
			};
			method_setImplementation(method, imp_implementationWithBlock((id)(void *)shifted));
			hooked++;
		}
	}
	if (hooked > 0 || dyn_hooked) {
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		if (fd >= 0) {
			dprintf(fd, "darwin: statusbar %s[%d]: leading +%.0f pt (%u Split, DynamicSplit=%d)\n",
			    getprogname(), getpid(), shift, hooked, dyn_hooked ? 1 : 0);
			close(fd);
		}
	}
}
