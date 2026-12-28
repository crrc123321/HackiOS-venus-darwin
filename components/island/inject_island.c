/*
 * libdarwin-island.dylib: iPhone 16 Pro Max Dynamic Island & Live Activities support.
 *
 * SpringBoard shows the island (its "system aperture") and Live Activity daemons/angels (ClockAngel,
 * ActivityProgressUI, MediaRemoteUI, ReplayKitAngel, mobiletimerd, mediaremoted, liveactivitiesd,
 * chronod, replayd, voicememod) publish island sessions where SpringBoardServices'
 * SBSIsSystemApertureAvailable() says so, which asks MobileGestalt:
 * MGGetBoolAnswer("DeviceSupportsDynamicIsland") (24B119). Because the device tree identity
 * (iPhone 11 Pro Max, 414x896 pt @ 3x) has a notch rather than an island, MobileGestalt answers no.
 *
 * Here:
 *   1. MGCopyAnswer and MGGetBoolAnswer are patched (idempotently) to answer yes for
 *      "DeviceSupportsDynamicIsland" in SpringBoard and all island daemons/angels (user apps get
 *      the same MobileGestalt patch via libdarwin-statusbar.dylib).
 *   2. In SpringBoard, SBGainMapSubstituteView is kept visible so the island pill renders black
 *      without Apple's hardware CAGainMapLayer display pipe (draw_black()).
 *   3. Wherever SpringBoardUIServices is loaded (SpringBoard + island angels),
 *      SBUISystemApertureLayoutMetrics is updated to exact iPhone 16 Pro Max proportions:
 *      width = 376/3 = 125.33 pt, height = 110/3 = 36.67 pt, top inset = 42/3 = 14.00 pt.
 *   4. In SpringBoard, UISDisplaySingleRectShape (+sb_thisDeviceDisplayShape /
 *      +sb_displayShapeForScreenType:) and UISApplicationSupportDisplayEdgeInfo
 *      (+sbh_displayEdgeInfoForScreenType:) are updated to iPhone 16 Pro Max's cutout rect
 *      (centered at y = 14.0 pt) and edge insets (peripheryInsets.top = 50.67 pt,
 *      safeAreaInsetsPortrait.top = 62.0 pt). SpringBoard broadcasts this UISDisplayContext to
 *      every app via XPC, automatically switching the system-wide status bar to
 *      STUIStatusBarVisualProvider_DynamicSplit (53.67 pt height, 16 pt font, island-aligned
 *      with native squishy avoidance animations) and shifting app navigation bars below the pill.
 *
 * Boot-arg island=0 leaves MobileGestalt, SpringBoard, and the status bar layout untouched.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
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

extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error) __attribute__((weak_import));

static bool is_springboard;

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

static bool
is_island(CFStringRef key)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	       CFStringCompare(key, CFSTR("DeviceSupportsDynamicIsland"), 0) == kCFCompareEqualTo;
}

static bool told;

static void
tell(const char *how)
{
	if (!told && is_springboard) {
		char line[128];

		told = true;
		snprintf(line, sizeof(line), "darwin: island: %s(DeviceSupportsDynamicIsland) -> yes\n", how);
		say(line);
	}
}

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	CFTypeRef answer;
	bool yes;

	if (is_island(key)) {
		tell("MGGetBoolAnswer");
		return true;
	}
	answer = MGCopyAnswerWithError(key, NULL, NULL);
	yes = answer != NULL && answer == kCFBooleanTrue;
	if (answer != NULL) {
		CFRelease(answer);
	}
	return yes;
}

static CFTypeRef
our_MGCopyAnswer(CFStringRef key)
{
	if (is_island(key)) {
		tell("MGCopyAnswer");
		return kCFBooleanTrue;   /* (a constant: the caller's CFRelease of it does nothing) */
	}
	return MGCopyAnswerWithError(key, NULL, NULL);
}

/* the function at NAME made to branch to TO: its first four words, made writable as a copy of the page */
static bool
branch(const char *name, const void *to)
{
	void *at = dlsym(RTLD_DEFAULT, name);
	uint64_t where, target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };   /* ldr x16, #8; br x16 */
	vm_address_t page;
	vm_size_t len;
	char line[160];

	if (at == NULL) {
		if (is_springboard) {
			snprintf(line, sizeof(line), "darwin: island: no %s: left alone\n", name);
			say(line);
		}
		return false;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	if (*(const uint32_t *)(uintptr_t)where == 0x58000050U) {
		return true; /* already patched (idempotent when another dylib ran first) */
	}
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		if (is_springboard) {
			snprintf(line, sizeof(line), "darwin: island: %s not writable: left alone\n", name);
			say(line);
		}
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
}

/*
 * What SpringBoard draws the island with. Its black is a CAGainMapLayer (_SBGainMapView: in the island's shapes, the
 * idle pill of _SBSystemApertureMagiciansCurtainView and the container's background), which an iPhone's display pipe
 * turns into dark pixels by itself and this phone's render server leaves out: the island was there, frame and all
 * (island_dump=1: a 94.67 x 36.67 point pill at 159.5, 11.33, run 112111), and nothing was seen of it. Beside each
 * gain map SpringBoard keeps a black view of the same shape for where gain maps are not shown (SBGainMapSubstituteView,
 * hidden, its layer kept off the main display by disableUpdateMask 3 until the island is cloned to another display).
 * Here that view is never hidden and its layer never kept off a display: the island is drawn black in the ordinary way.
 */
static IMP super_set_hidden;
static Class substitute_layer;

static void
substitute_set_hidden(id self, SEL _cmd, BOOL hidden)
{
	(void)hidden;
	((void (*)(id, SEL, BOOL))super_set_hidden)(self, _cmd, NO);
}

static Class
substitute_layer_class(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return substitute_layer;
}

static IMP super_disable_update_mask;

static void
substitute_layer_disable_update_mask(id self, SEL _cmd, unsigned long long mask)
{
	(void)mask;
	((void (*)(id, SEL, unsigned long long))super_disable_update_mask)(self, _cmd, 0);
}

/* a method's type encoding without the offsets ("v20@0:8B16" -> "v@:B") */
static void
types_of(Method m, char *out, size_t size)
{
	const char *t = m != NULL ? method_getTypeEncoding(m) : NULL;
	size_t n = 0;

	for (; t != NULL && *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
}

static bool
typed(Method m, const char *want)
{
	char types[64];

	types_of(m, types, sizeof(types));
	return strcmp(types, want) == 0;
}

/* a method of one integer argument and no result: "v@:" and one of I, i, Q, q (a mask's width is not assumed) */
static bool
typed_mask(Method m)
{
	return typed(m, "v@:I") || typed(m, "v@:i") || typed(m, "v@:Q") || typed(m, "v@:q");
}

static void
draw_black(void)
{
	Class view = objc_getClass("SBGainMapSubstituteView"), layer = objc_getClass("CALayer");
	SEL hidden = sel_registerName("setHidden:"), layer_class = sel_registerName("layerClass");
	SEL mask = sel_registerName("setDisableUpdateMask:");
	Method super_hidden = view != Nil ? class_getInstanceMethod(class_getSuperclass(view), hidden) : NULL;
	Method super_mask = layer != Nil ? class_getInstanceMethod(layer, mask) : NULL;

	if (view == Nil || layer == Nil || !typed(super_hidden, "v@:B") || !typed_mask(super_mask) ||
	    class_getInstanceMethod(view, hidden) != super_hidden) {
		say("darwin: island: SBGainMapSubstituteView or CALayer not as on 27.2: the island left to its gain maps\n");
		return;
	}
	substitute_layer = objc_allocateClassPair(layer, "DarwinIslandSubstituteLayer", 0);
	if (substitute_layer == Nil) {
		return;
	}
	super_disable_update_mask = method_getImplementation(super_mask);
	class_addMethod(substitute_layer, mask, (IMP)substitute_layer_disable_update_mask, method_getTypeEncoding(super_mask));
	objc_registerClassPair(substitute_layer);
	super_set_hidden = method_getImplementation(super_hidden);
	class_addMethod(view, hidden, (IMP)substitute_set_hidden, method_getTypeEncoding(super_hidden));
	class_addMethod(object_getClass((id)view), layer_class, (IMP)substitute_layer_class, "#16@0:8");
	say("darwin: island: drawn black by SpringBoard's substitute views, not by gain maps\n");
}

/*
 * iPhone 16 Pro Max Dynamic Island metrics (24B119 SBUISystemApertureLayoutMetrics &
 * UISDisplaySingleRectShape for subtype 2868 / screenType 27 on an even-pixel-width 3x display):
 *   top inset    = 42 / 3 = 14.0000 pt
 *   pill width   = 376 / 3 = 125.3333 pt
 *   pill height  = 110 / 3 = 36.6667 pt
 *   bottom edge  = 152 / 3 = 50.6667 pt (peripheryInsets.top)
 *   safeArea top = 62.0000 pt (50.6667 + 34/3)
 *
 * Centered on our 414x896 pt (1242x2688 px @ 3x) display, x = (1242 - 376) / 2 / 3 = 433 / 3 =
 * 144.3333 pt so every edge lands on an exact integer 3x pixel (433, 42, 376, 110 px).
 * Override via boot-arg island_pt=TOP,WIDTH,HEIGHT (points) or legacy island_px=TOP,WIDTH,HEIGHT.
 */
static double island_top_pt = 42.0 / 3.0;
static double island_width_pt = 376.0 / 3.0;
static double island_height_pt = 110.0 / 3.0;

static void
parse_geometry(const char *args)
{
	const char *at;

	if ((at = strstr(args, "island_pt=")) != NULL) {
		double top, width, height;

		if (sscanf(at + strlen("island_pt="), "%lf,%lf,%lf", &top, &width, &height) == 3 &&
		    top >= 0.0 && width > 0.0 && height > 0.0) {
			island_top_pt = top;
			island_width_pt = width;
			island_height_pt = height;
			return;
		}
	}
	if ((at = strstr(args, "island_px=")) != NULL) {
		int top, width, height;

		if (sscanf(at + strlen("island_px="), "%d,%d,%d", &top, &width, &height) == 3 &&
		    top >= 0 && width > 0 && height > 0) {
			island_top_pt = top * (896.0 / 2400.0);
			island_width_pt = width * (414.0 / 1080.0);
			island_height_pt = height * (896.0 / 2400.0);
		}
	}
}

static CGSize
our_sensor_region_size(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return CGSizeMake(island_width_pt, island_height_pt);
}

static double
our_minimum_screen_edge_inset(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return island_top_pt;
}

static void
place(void)
{
	Class metrics = objc_getClass("SBUISystemApertureLayoutMetrics");
	Method size, inset;
	char line[160];

	if (metrics == Nil) {
		return; /* non-UI daemon (mobiletimerd, mediaremoted, liveactivitiesd, chronod, ...) */
	}
	size = class_getInstanceMethod(metrics, sel_registerName("sensorRegionSize"));
	inset = class_getInstanceMethod(metrics, sel_registerName("_minimumScreenEdgeInset"));
	if (!typed(size, "{CGSize=dd}@:") || !typed(inset, "d@:")) {
		if (is_springboard) {
			say("darwin: island: SBUISystemApertureLayoutMetrics not as on 27.2: left alone\n");
		}
		return;
	}
	method_setImplementation(size, (IMP)our_sensor_region_size);
	method_setImplementation(inset, (IMP)our_minimum_screen_edge_inset);
	if (is_springboard) {
		snprintf(line, sizeof(line),
		         "darwin: island: metrics %.2f x %.2f pt, %.2f pt below top (iPhone 16 Pro Max)\n",
		         island_width_pt, island_height_pt, island_top_pt);
		say(line);
	}
}

/*
 * Broadcast iPhone 16 Pro Max exclusionArea and DisplayEdgeInfo from SpringBoard to every app.
 *
 * +[UISDisplayContext(SpringBoard) sb_embeddedDisplayDefaultContext] constructs the main display's
 * UISDisplayContext from +[UISDisplaySingleRectShape sb_thisDeviceDisplayShape] and
 * +[UISApplicationSupportDisplayEdgeInfo sb_thisDeviceDisplayEdgeInfo] and encodes it via XPC into
 * every app's initialization context.
 *
 * When exclusionArea.rect has origin.y > 0 (14.0 pt here, vs 0.0 pt for the iPhone 11 Pro Max notch),
 * STUIStatusBarVisualProvider_Split automatically selects STUIStatusBarVisualProvider_DynamicSplit
 * (height 53.67 pt, 16 pt font, vertically aligned with the island, native squishy avoidance).
 * Updating peripheryInsets.top to 50.67 pt and safeAreaInsetsPortrait.top to 62.0 pt moves app
 * navigation bars and scroll headers cleanly below the island pill.
 */
typedef unsigned long (*sbh_screen_type_fn)(void);
static sbh_screen_type_fn current_screen_type_fn;

static id (*orig_this_device_shape)(id, SEL);
static id (*orig_shape_for_screen_type)(id, SEL, unsigned long);
static id cached_island_shape;

static id
make_island_shape(id cls, id orig_shape)
{
	double screen_w = 414.0;
	double x;
	CGRect rect;
	id alloced;

	if (cached_island_shape != nil) {
		return cached_island_shape;
	}
	if (orig_shape != nil && class_respondsToSelector(object_getClass(orig_shape), sel_registerName("rect"))) {
		CGRect r = ((CGRect (*)(id, SEL))objc_msgSend)(orig_shape, sel_registerName("rect"));
		if (r.size.width > 0.0 && r.origin.x > 0.0) {
			screen_w = 2.0 * r.origin.x + r.size.width;
		}
	}
	/* Snap x to an exact 3x pixel boundary so the cutout and DynamicSplit stay pixel-crisp. */
	x = round(((screen_w - island_width_pt) * 0.5) * 3.0) / 3.0;
	rect = CGRectMake(x, island_top_pt, island_width_pt, island_height_pt);
	alloced = ((id (*)(id, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
	cached_island_shape = ((id (*)(id, SEL, CGRect))objc_msgSend)(alloced, sel_registerName("initWithRect:"), rect);
	return cached_island_shape;
}

static id
our_this_device_shape(id self, SEL _cmd)
{
	id orig = orig_this_device_shape != NULL ? orig_this_device_shape(self, _cmd) : nil;

	return make_island_shape(self, orig);
}

static id
our_shape_for_screen_type(id self, SEL _cmd, unsigned long screen_type)
{
	id orig = orig_shape_for_screen_type(self, _cmd, screen_type);

	if (current_screen_type_fn != NULL && screen_type == current_screen_type_fn()) {
		return make_island_shape(self, orig);
	}
	return orig;
}

static id (*orig_edge_info_for_screen_type)(id, SEL, unsigned long);
static id (*orig_this_device_edge_info)(id, SEL);
static id cached_edge_info;

static void
apply_island_edge_info(id info)
{
	SEL sel_safe = sel_registerName("safeAreaInsetsPortrait");
	SEL sel_set_safe = sel_registerName("setSafeAreaInsetsPortrait:");
	SEL sel_set_periph = sel_registerName("setPeripheryInsets:");
	SEL sel_init = sel_registerName("initWithTop:left:bottom:right:");
	SEL sel_alloc = sel_registerName("alloc");
	SEL sel_release = sel_registerName("release");
	id orig_safe, periph, safe;
	Class wrapper_cls;
	double left = 0.0, bottom = 34.0, right = 0.0;
	double periph_top = island_top_pt + island_height_pt;          /* 50.67 pt (152/3) */
	double safe_top = periph_top + (34.0 / 3.0);                   /* 62.00 pt (iPhone 16 Pro Max) */

	if (info == nil) {
		return;
	}
	orig_safe = ((id (*)(id, SEL))objc_msgSend)(info, sel_safe);
	wrapper_cls = orig_safe != nil ? object_getClass(orig_safe)
	                               : objc_getClass("UISApplicationSupportDisplayEdgeInsetsWrapper");
	if (wrapper_cls == Nil) {
		return;
	}
	if (orig_safe != nil) {
		left = ((double (*)(id, SEL))objc_msgSend)(orig_safe, sel_registerName("leftInset"));
		bottom = ((double (*)(id, SEL))objc_msgSend)(orig_safe, sel_registerName("bottomInset"));
		right = ((double (*)(id, SEL))objc_msgSend)(orig_safe, sel_registerName("rightInset"));
	}
	periph = ((id (*)(id, SEL))objc_msgSend)((id)wrapper_cls, sel_alloc);
	periph = ((id (*)(id, SEL, double, double, double, double))objc_msgSend)(periph, sel_init, periph_top, 0.0, 0.0, 0.0);
	if (periph != nil) {
		((void (*)(id, SEL, id))objc_msgSend)(info, sel_set_periph, periph);
		((void (*)(id, SEL))objc_msgSend)(periph, sel_release);
	}
	safe = ((id (*)(id, SEL))objc_msgSend)((id)wrapper_cls, sel_alloc);
	safe = ((id (*)(id, SEL, double, double, double, double))objc_msgSend)(safe, sel_init, safe_top, left, bottom, right);
	if (safe != nil) {
		((void (*)(id, SEL, id))objc_msgSend)(info, sel_set_safe, safe);
		((void (*)(id, SEL))objc_msgSend)(safe, sel_release);
	}
}

static id
our_edge_info_for_screen_type(id self, SEL _cmd, unsigned long screen_type)
{
	id info = orig_edge_info_for_screen_type(self, _cmd, screen_type);

	if (info != nil && current_screen_type_fn != NULL && screen_type == current_screen_type_fn()) {
		apply_island_edge_info(info);
	}
	return info;
}

static id
our_this_device_edge_info(id self, SEL _cmd)
{
	if (cached_edge_info != nil) {
		return cached_edge_info;
	}
	id orig = orig_this_device_edge_info(self, _cmd);
	if (orig == nil) {
		return nil;
	}
	id copy = ((id (*)(id, SEL))objc_msgSend)(orig, sel_registerName("copy"));
	if (copy != nil) {
		apply_island_edge_info(copy);
		cached_edge_info = copy;
		return cached_edge_info;
	}
	return orig;
}

static void
configure_display_context(void)
{
	Class shape_cls = objc_getClass("UISDisplaySingleRectShape");
	Class edge_cls = objc_getClass("UISApplicationSupportDisplayEdgeInfo");
	Method m_shape, m_shape_st, m_edge_st, m_edge_dev;
	bool hooked_shape = false, hooked_edge = false;
	char line[192];

	current_screen_type_fn = (sbh_screen_type_fn)dlsym(RTLD_DEFAULT, "SBHScreenTypeForCurrentDevice");
	if (shape_cls != Nil) {
		m_shape = class_getClassMethod(shape_cls, sel_registerName("sb_thisDeviceDisplayShape"));
		if (typed(m_shape, "@@:")) {
			orig_this_device_shape = (id (*)(id, SEL))method_getImplementation(m_shape);
			method_setImplementation(m_shape, (IMP)our_this_device_shape);
			hooked_shape = true;
		}
		m_shape_st = class_getClassMethod(shape_cls, sel_registerName("sb_displayShapeForScreenType:"));
		if (current_screen_type_fn != NULL && (typed(m_shape_st, "@@:Q") || typed(m_shape_st, "@@:q"))) {
			orig_shape_for_screen_type = (id (*)(id, SEL, unsigned long))method_getImplementation(m_shape_st);
			method_setImplementation(m_shape_st, (IMP)our_shape_for_screen_type);
			hooked_shape = true;
		}
	}
	if (edge_cls != Nil) {
		m_edge_st = class_getClassMethod(edge_cls, sel_registerName("sbh_displayEdgeInfoForScreenType:"));
		if (current_screen_type_fn != NULL && (typed(m_edge_st, "@@:Q") || typed(m_edge_st, "@@:q"))) {
			orig_edge_info_for_screen_type = (id (*)(id, SEL, unsigned long))method_getImplementation(m_edge_st);
			method_setImplementation(m_edge_st, (IMP)our_edge_info_for_screen_type);
			hooked_edge = true;
		} else {
			m_edge_dev = class_getClassMethod(edge_cls, sel_registerName("sb_thisDeviceDisplayEdgeInfo"));
			if (typed(m_edge_dev, "@@:")) {
				orig_this_device_edge_info = (id (*)(id, SEL))method_getImplementation(m_edge_dev);
				method_setImplementation(m_edge_dev, (IMP)our_this_device_edge_info);
				hooked_edge = true;
			}
		}
	}
	snprintf(line, sizeof(line),
	         "darwin: island: display context shape=%d edge=%d (periph=%.2f safeTop=%.2f)\n",
	         hooked_shape, hooked_edge, island_top_pt + island_height_pt,
	         island_top_pt + island_height_pt + (34.0 / 3.0));
	say(line);
}

/*
 * Boot-arg island_dump=1: what SpringBoard made of it, a minute and three minutes after its start -- the aperture said
 * available, the artwork subtype, SpringBoardUIServices' metrics of the sensor region, and every window, those of the
 * aperture with their views.
 */
static SEL
sel(const char *name)
{
	return sel_registerName(name);
}

static bool
has(id o, const char *name)
{
	return o != nil && class_respondsToSelector(object_getClass(o), sel(name));
}

static id
call(id o, const char *name)
{
	return has(o, name) ? ((id (*)(id, SEL))objc_msgSend)(o, sel(name)) : nil;
}

static const char *
text_of(id s)
{
	const char *t = s != nil ? ((const char *(*)(id, SEL))objc_msgSend)(s, sel("UTF8String")) : NULL;

	return t != NULL ? t : "(nil)";
}

static void
sayf_lines(const char *head, const char *text, size_t most)
{
	char line[400];
	size_t n = 0;

	while (*text != '\0' && n < most) {
		const char *end = strchr(text, '\n');
		size_t len = end != NULL ? (size_t)(end - text) : strlen(text);

		snprintf(line, sizeof(line), "darwin: island: %s %.*s\n", head, (int)(len > 300 ? 300 : len), text);
		say(line);
		n += len + 1;
		text += len;
		if (*text == '\n') {
			text++;
		}
	}
}

static void
dump(void)
{
	bool (*available)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "SBSIsSystemApertureAvailable");
	long long (*subtype)(void) = (long long (*)(void))dlsym(RTLD_DEFAULT, "SBFEffectiveArtworkSubtype");
	Class metrics_class = objc_getClass("SBUISystemApertureLayoutMetrics"), window_class = objc_getClass("UIWindow");
	id m = metrics_class != nil ? call((id)metrics_class, "sharedInstanceForEmbeddedDisplay") : nil, all;
	char line[400];
	long count;

	snprintf(line, sizeof(line), "darwin: island: dump: available %d subtype %lld metrics %s\n",
	         available != NULL ? available() : -1, subtype != NULL ? subtype() : -1LL, m != nil ? "yes" : "no");
	say(line);
	if (m != nil) {
		CGSize s = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("sensorRegionSize"));
		CGRect r = ((CGRect (*)(id, SEL))objc_msgSend)(m, sel("interSensorRegionInWindowSpace"));
		CGSize c = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("maximumCompactSize"));
		CGSize mn = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("minimumMinimalSize"));
		long long v = ((long long (*)(id, SEL))objc_msgSend)(m, sel("sensorVariant"));

		snprintf(line, sizeof(line), "darwin: island: dump: sensor %.2fx%.2f intersensor %.2f,%.2f %.2fx%.2f variant %lld "
		         "compact %.2fx%.2f minimal %.2fx%.2f\n", s.width, s.height, r.origin.x, r.origin.y, r.size.width,
		         r.size.height, v, c.width, c.height, mn.width, mn.height);
		say(line);
	}
	if (window_class == nil) {
		return;
	}
	all = ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)((id)window_class,
	                                                  sel("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), YES, NO);
	count = all != nil ? ((long (*)(id, SEL))objc_msgSend)(all, sel("count")) : 0;
	for (long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel("objectAtIndex:"), (unsigned long)i);
		const char *name = class_getName(object_getClass(w));
		CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(w, sel("frame"));
		double level = ((double (*)(id, SEL))objc_msgSend)(w, sel("windowLevel"));
		double alpha = ((double (*)(id, SEL))objc_msgSend)(w, sel("alpha"));
		BOOL hidden = ((BOOL (*)(id, SEL))objc_msgSend)(w, sel("isHidden"));

		snprintf(line, sizeof(line), "darwin: island: dump: window %s %.1f,%.1f %.1fx%.1f level %.0f alpha %.2f%s root %s\n",
		         name, f.origin.x, f.origin.y, f.size.width, f.size.height, level, alpha, hidden ? " hidden" : "",
		         class_getName(object_getClass(call(w, "rootViewController"))));
		say(line);
		if (strstr(name, "Aperture") != NULL) {
			sayf_lines("view", text_of(call(w, "recursiveDescription")), 12000);
		}
	}
	for (long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel("objectAtIndex:"), (unsigned long)i);
		id sa = call(call(w, "windowScene"), "systemApertureController");

		if (sa != nil) {
			sayf_lines("controller", text_of(call(sa, "description")), 3000);
			if (has(sa, "defaultIslandFrameInCoordinateSpace:")) {
				CGRect r = ((CGRect (*)(id, SEL, id))objc_msgSend)(sa, sel("defaultIslandFrameInCoordinateSpace:"), w);

				snprintf(line, sizeof(line), "darwin: island: dump: default island %.2f,%.2f %.2fx%.2f in %s\n",
				         r.origin.x, r.origin.y, r.size.width, r.size.height, class_getName(object_getClass(w)));
				say(line);
			}
			break;
		}
	}
}

__attribute__((constructor)) static void
island_start(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *prog = getprogname();

	is_springboard = (prog != NULL && strcmp(prog, "SpringBoard") == 0);
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "island=0") != NULL) {
		return;
	}
	parse_geometry(args);
	if (dlsym(RTLD_DEFAULT, "MGCopyAnswerWithError") != NULL) {
		/* (MGCopyAnswer first: our MGGetBoolAnswer goes past both, to MGCopyAnswerWithError) */
		if (branch("MGCopyAnswer", (const void *)our_MGCopyAnswer) &&
		    branch("MGGetBoolAnswer", (const void *)our_MGGetBoolAnswer) && is_springboard) {
			say("darwin: island: MobileGestalt says DeviceSupportsDynamicIsland\n");
		}
	} else if (is_springboard) {
		say("darwin: island: no MGCopyAnswerWithError: MobileGestalt left alone\n");
	}
	if (is_springboard) {
		draw_black();
		configure_display_context();
	}
	place();
	if (is_springboard && strstr(args, "island_dump=1") != NULL) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(); });
	}
}
