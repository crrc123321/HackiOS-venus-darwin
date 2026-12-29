/*
 * libdarwin-camapp.dylib: Camera.app preview sublayer guard and native Auto-Macro capability enablement
 * (iOS 26/27; etc/inject.conf names Camera).
 *
 * 1. Preview sublayer bounds guard:
 *    The preview is an AVSpatialOverCaptureVideoPreviewLayer whose one sublayer shows the session's image
 *    queue (contents a CASlotProxy). AVFoundation can initially size that sublayer to 0x0 or NaN before
 *    the first preview image-queue update arrives; falling back to the preview layer's bounds keeps the
 *    viewfinder visible. Preview aspect ratio itself is handled system-wide inside cameracaptured
 *    (libdarwin-capture.dylib) without per-app layer transform hacks.
 *
 * 2. Native Apple Auto-Macro (yellow flower CAMAutoMacroButton) & non-overcapture viewfinder layout:
 *    D431 (iPhone 11 Pro Max) has AVGQDeviceSupportsSuperWideAutoMacro=0 in AVFCapture's device table
 *    because the stock iPhone 11 Pro Max Ultra Wide lens was fixed-focus. On Xiaomi Mi 11 (venus),
 *    cameracaptured's BWBravoStreamSelector grafts Apple's official SuperWide Auto-Macro state machine
 *    onto the dedicated AF Telemacro lens (S5K5E9YX04 + DW9800). Enabling CAMCaptureCapabilities'
 *    isSuperWideAutoMacroSupported / macroControlEnabledByDefault and including the Ultra Wide constituent
 *    in AVCaptureFigVideoDevice's supportedFallbackPrimaryConstituentDevices unlocks Apple's stock yellow
 *    flower Macro Control button (auto-pop on close-up, default ON, one-tap toggle OFF/ON) natively.
 *    Returning NO from Spatial Over-Capture capability queries AND nil from -[CAMFullscreenViewfinder
 *    _overCapturePreviewLayer] restores Apple's native non-overcapture viewfinder framing (414x552 exact
 *    1.000x 4:3 in Photo, 414x736 native 16:9 in Video) so 4:3 preview is never over-cropped by 1.623x
 *    into a full-screen 19.5:9 over-capture container.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { double x, y, w, h; } rect;

static void
say(const char *format, ...)
{
	char line[300];
	va_list ap;
	int fd;

	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}

static Class preview_class;

static bool
usable(rect r)
{
	return isfinite(r.x) && isfinite(r.y) && isfinite(r.w) && isfinite(r.h) && r.w > 0 && r.h > 0;
}

static void (*original_set_bounds)(id, SEL, rect);
static void (*original_set_frame)(id, SEL, rect);

static bool
is_preview(id layer)
{
	for (Class c = object_getClass(layer); c != Nil; c = class_getSuperclass(c)) {
		if (c == preview_class) {
			return true;
		}
	}
	return false;
}

static bool
fix(id self, rect *r, const char *what)
{
	static int told;
	id super;
	rect bounds;

	if (usable(*r) || preview_class == Nil) {
		return false;
	}
	super = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("superlayer"));
	if (super == nil || !is_preview(super)) {
		return false;
	}
	bounds = ((rect (*)(id, SEL))objc_msgSend)(super, sel_registerName("bounds"));
	if (!usable(bounds)) {
		return false;
	}
	if (!told) {
		told = 1;
		say("darwin: Camera: the preview's picture layer was given %s %g,%g %gx%g: the preview layer's %gx%g instead\n", what,
		    r->x, r->y, r->w, r->h, bounds.w, bounds.h);
	}
	*r = bounds;
	return true;
}

static void
set_bounds(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "bounds");
	original_set_bounds(self, sel, r);
}

static void
set_frame(id self, SEL sel, rect r)
{
	(void)fix(self, &r, "frame");
	original_set_frame(self, sel, r);
}

/*
 * And where AVFoundation gives the sublayer no size at all (it stays at its first, 0x0), at the preview layer's
 * layout: each sublayer without a usable size gets the preview layer's bounds, centred.
 */
typedef void (*layout_fn)(id, SEL);
static layout_fn original_layouts[2];
static Class layout_classes[2];

static void
fix_sublayers(id self)
{
	static int told;
	rect bounds = ((rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	id sublayers = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("sublayers"));
	long count = sublayers != nil ? ((long (*)(id, SEL))objc_msgSend)(sublayers, sel_registerName("count")) : 0;

	if (!usable(bounds)) {
		return;
	}
	for (long i = 0; i < count; i++) {
		id sub = ((id (*)(id, SEL, long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), i);
		rect b = ((rect (*)(id, SEL))objc_msgSend)(sub, sel_registerName("bounds"));
		struct { double x, y; } centre = { bounds.x + bounds.w / 2, bounds.y + bounds.h / 2 };

		if (usable(b)) {
			continue;
		}
		if (told < 3) {
			told++;
			say("darwin: Camera: the preview's sublayer %s had bounds %g,%g %gx%g at layout: the preview's %gx%g instead\n",
			    object_getClassName(sub), b.x, b.y, b.w, b.h, bounds.w, bounds.h);
		}
		original_set_bounds(sub, sel_registerName("setBounds:"), (rect){ 0, 0, bounds.w, bounds.h });
		((void (*)(id, SEL, typeof(centre)))objc_msgSend)(sub, sel_registerName("setPosition:"), centre);
	}
}

static void
layout_0(id self, SEL sel)
{
	original_layouts[0](self, sel);
	fix_sublayers(self);
}

static void
layout_1(id self, SEL sel)
{
	original_layouts[1](self, sel);
	fix_sublayers(self);
}

typedef void (*add_fn)(id, SEL, id);
typedef void (*insert_fn)(id, SEL, id, unsigned);
static add_fn original_add;
static insert_fn original_insert;

static void
add_sublayer(id self, SEL sel, id layer)
{
	original_add(self, sel, layer);
	fix_sublayers(self);
}

static void
insert_sublayer(id self, SEL sel, id layer, unsigned index)
{
	original_insert(self, sel, layer, index);
	fix_sublayers(self);
}

static void
hook_layout(void)
{
	static const char *const names[2] = { "AVCaptureVideoPreviewLayer", "AVSpatialOverCaptureVideoPreviewLayer" };
	static const IMP with[2] = { (IMP)layout_0, (IMP)layout_1 };
	SEL layout = sel_registerName("layoutSublayers");

	for (int i = 0; i < 2; i++) {
		Class c = objc_getClass(names[i]);
		Method m = c != Nil ? class_getInstanceMethod(c, layout) : NULL;

		if (m == NULL) {
			continue;
		}
		/* (a method of its own, or one it inherits: the latter is added to the class, not replaced in CALayer) */
		if (class_addMethod(c, layout, with[i], method_getTypeEncoding(m))) {
			original_layouts[i] = (layout_fn)method_getImplementation(m);
		} else {
			original_layouts[i] = (layout_fn)method_setImplementation(m, with[i]);
		}
		layout_classes[i] = c;
	}
	{
		Class c = objc_getClass("AVCaptureVideoPreviewLayer");
		SEL add = sel_registerName("addSublayer:"), insert = sel_registerName("insertSublayer:atIndex:");
		Method a = c != Nil ? class_getInstanceMethod(c, add) : NULL, n = c != Nil ? class_getInstanceMethod(c, insert) : NULL;

		if (a != NULL) {
			original_add = (add_fn)method_getImplementation(a);
			if (!class_addMethod(c, add, (IMP)add_sublayer, method_getTypeEncoding(a))) {
				original_add = (add_fn)method_setImplementation(a, (IMP)add_sublayer);
			}
		}
		if (n != NULL) {
			original_insert = (insert_fn)method_getImplementation(n);
			if (!class_addMethod(c, insert, (IMP)insert_sublayer, method_getTypeEncoding(n))) {
				original_insert = (insert_fn)method_setImplementation(n, (IMP)insert_sublayer);
			}
		}
	}
}

/* ---- Native Apple Auto-Macro (yellow flower CAMAutoMacroButton) ----------------------------------- */

static BOOL
macro_yes(__unused id self, __unused SEL sel)
{
	return YES;
}

static BOOL
macro_no(__unused id self, __unused SEL sel)
{
	return NO;
}

static long
overcapture_none(__unused id self, __unused SEL sel, __unused long mode, __unused long device)
{
	return 0;
}

static id
overcapture_nil(__unused id self, __unused SEL sel)
{
	return nil;
}

typedef void (*populate_fb_fn)(id, SEL);
static populate_fb_fn original_populate_fallback;
static Ivar ivar_sup_fallback, ivar_cur_fallback;

static id
array_with_object_if_missing(id existing, id obj)
{
	SEL sel_contains = sel_registerName("containsObject:");

	if (existing != nil && ((BOOL (*)(id, SEL, id))objc_msgSend)(existing, sel_contains, obj)) {
		return nil;     /* already present */
	}
	id mut;

	if (existing != nil) {
		mut = ((id (*)(id, SEL))objc_msgSend)(existing, sel_registerName("mutableCopy"));
	} else {
		Class mcls = objc_getClass("NSMutableArray");
		mut = mcls != Nil ? ((id (*)(id, SEL))objc_msgSend)((id)mcls, sel_registerName("alloc")) : nil;
		mut = mut != nil ? ((id (*)(id, SEL))objc_msgSend)(mut, sel_registerName("init")) : nil;
	}
	if (mut == nil) {
		return nil;
	}
	((void (*)(id, SEL, id))objc_msgSend)(mut, sel_registerName("addObject:"), obj);
	id copy = ((id (*)(id, SEL))objc_msgSend)(mut, sel_registerName("copy"));
	((void (*)(id, SEL))objc_msgSend)(mut, sel_registerName("release"));
	return copy;    /* +1 retained NSArray */
}

static void
populate_supported_fallback(id self, SEL sel)
{
	original_populate_fallback(self, sel);
	if (ivar_sup_fallback == NULL) {
		return;
	}
	SEL sel_const = sel_registerName("constituentDevices");
	if (!class_respondsToSelector(object_getClass(self), sel_const)) {
		return;
	}
	id constituents = ((id (*)(id, SEL))objc_msgSend)(self, sel_const);
	if (constituents == nil) {
		return;
	}
	long n = ((long (*)(id, SEL))objc_msgSend)(constituents, sel_registerName("count"));
	id ultra = nil;

	for (long i = 0; i < n; i++) {
		id dev = ((id (*)(id, SEL, long))objc_msgSend)(constituents, sel_registerName("objectAtIndex:"), i);
		CFTypeRef dtype = dev != nil ? ((CFTypeRef (*)(id, SEL))objc_msgSend)(dev, sel_registerName("deviceType")) : NULL;

		if (dtype != NULL && CFGetTypeID(dtype) == CFStringGetTypeID() &&
		    CFEqual((CFStringRef)dtype, CFSTR("AVCaptureDeviceTypeBuiltInUltraWideCamera"))) {
			ultra = dev;
			break;
		}
	}
	if (ultra == nil) {
		return;
	}
	ptrdiff_t sup_off = ivar_getOffset(ivar_sup_fallback);
	id old_sup = *(id *)((char *)self + sup_off);
	id new_sup = array_with_object_if_missing(old_sup, ultra);

	if (new_sup != nil) {
		*(id *)((char *)self + sup_off) = new_sup;
		if (old_sup != nil) {
			((void (*)(id, SEL))objc_msgSend)(old_sup, sel_registerName("release"));
		}
	}
	if (ivar_cur_fallback != NULL) {
		ptrdiff_t cur_off = ivar_getOffset(ivar_cur_fallback);
		id old_cur = *(id *)((char *)self + cur_off);
		id new_cur = array_with_object_if_missing(old_cur, ultra);

		if (new_cur != nil) {
			*(id *)((char *)self + cur_off) = new_cur;
			if (old_cur != nil) {
				((void (*)(id, SEL))objc_msgSend)(old_cur, sel_registerName("release"));
			}
		}
	}
}

static void
native_macro_init(void)
{
	Class caps = objc_getClass("CAMCaptureCapabilities");
	Class fig_dev = objc_getClass("AVCaptureFigVideoDevice");
	bool ok_caps = false, ok_fb = false, ok_oc = false;

	/*
	 * Seed Apple's default Auto-Macro mode ON (1) on fresh launch unless the user enabled
	 * Settings -> Camera -> Preserve Settings -> Macro Control. Without this, missing
	 * CAMUserPreferenceAutoMacroMode defaults to 0 (OFF) on D431 and sends flower=OFF at startup.
	 */
	{
		CFTypeRef preserve = CFPreferencesCopyAppValue(CFSTR("CAMUserPreferencePreserveSuperWideAutoMacro"),
		    kCFPreferencesCurrentApplication);
		bool keep = (preserve != NULL && CFGetTypeID(preserve) == CFBooleanGetTypeID() &&
		    CFBooleanGetValue((CFBooleanRef)preserve));

		if (preserve != NULL) {
			CFRelease(preserve);
		}
		if (!keep) {
			int one = 1;
			CFNumberRef num = CFNumberCreate(NULL, kCFNumberIntType, &one);

			if (num != NULL) {
				CFPreferencesSetAppValue(CFSTR("CAMUserPreferenceAutoMacroMode"), num,
				    kCFPreferencesCurrentApplication);
				CFRelease(num);
			}
		}
	}

	if (caps != Nil) {
		Method m1 = class_getInstanceMethod(caps, sel_registerName("isSuperWideAutoMacroSupported"));
		Method m2 = class_getInstanceMethod(caps, sel_registerName("macroControlEnabledByDefault"));
		Method m3 = class_getInstanceMethod(caps, sel_registerName("shouldPerformSuperWideAutoMacroMigration"));
		/*
		 * Match cameracaptured's single-IFE Spatial Over-Capture disablement inside Camera.app:
		 * D431's spatialOverCaptureSupportForMode:device: returns 3 in Photo mode and 0 in Video mode.
		 * Leaving it enabled in Camera.app caused Photo mode's AVSpatialOverCaptureVideoPreviewLayer
		 * to scale the 4:3 preview into full-screen 19.5:9 (~1.62x crop on both 0.5x and 1x) while
		 * Video mode framed at true 1.00x. Disabling Spatial Over-Capture here aligns Photo 1x == Video 1x.
		 */
		Method oc0 = class_getInstanceMethod(caps, sel_registerName("isSpatialOverCaptureSupported"));
		Method oc1 = class_getInstanceMethod(caps, sel_registerName("isBackSpatialOverCaptureSupported"));
		Method oc2 = class_getInstanceMethod(caps, sel_registerName("isFrontSpatialOverCaptureSupported"));
		Method oc3 = class_getInstanceMethod(caps, sel_registerName("spatialOverCaptureSupportForMode:device:"));

		if (m1 != NULL) {
			method_setImplementation(m1, (IMP)macro_yes);
			ok_caps = true;
		}
		if (m2 != NULL) {
			method_setImplementation(m2, (IMP)macro_yes);
		}
		if (m3 != NULL) {
			method_setImplementation(m3, (IMP)macro_yes);
		}
		if (oc0 != NULL) {
			method_setImplementation(oc0, (IMP)macro_no);
			ok_oc = true;
		}
		if (oc1 != NULL) {
			method_setImplementation(oc1, (IMP)macro_no);
			ok_oc = true;
		}
		if (oc2 != NULL) {
			method_setImplementation(oc2, (IMP)macro_no);
		}
		if (oc3 != NULL) {
			method_setImplementation(oc3, (IMP)overcapture_none);
			ok_oc = true;
		}
	}
	if (fig_dev != Nil) {
		Method mf = class_getInstanceMethod(fig_dev, sel_registerName("_populateSupportedFallbackPrimaryConstituentDevices"));

		ivar_sup_fallback = class_getInstanceVariable(fig_dev, "_supportedFallbackPrimaryConstituentDevices");
		ivar_cur_fallback = class_getInstanceVariable(fig_dev, "_fallbackPrimaryConstituentDevices");
		if (mf != NULL && ivar_sup_fallback != NULL) {
			original_populate_fallback = (populate_fb_fn)method_setImplementation(mf, (IMP)populate_supported_fallback);
			ok_fb = true;
		}
	}
	/*
	 * -[CAMFullscreenViewfinder _frameForPreviewView] ignores isSpatialOverCaptureSupported and instead
	 * checks `[self _overCapturePreviewLayer] != nil`: when non-nil it returns full-screen 414x896
	 * (19.5:9), forcing AVLayerVideoGravityResizeAspectFill to zoom a 4:3 (1242x1656) preview by 1.623x.
	 * Returning nil from _overCapturePreviewLayer switches CAMFullscreenViewfinder to Apple's native
	 * non-overcapture viewport layout (414x552 for 4:3 Photo -> exact 1.000x uncropped fit!).
	 */
	Class vf = objc_getClass("CAMFullscreenViewfinder");
	bool ok_vf = false;

	if (vf != Nil) {
		Method m_oc = class_getInstanceMethod(vf, sel_registerName("_overCapturePreviewLayer"));

		if (m_oc != NULL) {
			method_setImplementation(m_oc, (IMP)overcapture_nil);
			ok_vf = true;
		}
	}
	say("darwin: Camera: native Auto-Macro flower UI %s (caps=%d fallback=%d overcapture_off=%d vf_non_oc=%d)\n",
	    ok_caps && ok_fb ? "enabled" : "partial", ok_caps ? 1 : 0, ok_fb ? 1 : 0, ok_oc ? 1 : 0, ok_vf ? 1 : 0);
}

__attribute__((constructor))
static void
camera_app_init(void)
{
	const char *name = getprogname();
	Class layer = objc_getClass("CALayer");
	Method bounds, frame;

	if (name == NULL || strcmp(name, "Camera") != 0 || layer == Nil) {
		return;
	}
	preview_class = objc_getClass("AVCaptureVideoPreviewLayer");
	bounds = class_getInstanceMethod(layer, sel_registerName("setBounds:"));
	frame = class_getInstanceMethod(layer, sel_registerName("setFrame:"));
	if (preview_class == Nil || bounds == NULL || frame == NULL) {
		say("darwin: Camera: no AVCaptureVideoPreviewLayer or CALayer setters here: the preview is left alone\n");
		return;
	}
	original_set_bounds = (void (*)(id, SEL, rect))method_setImplementation(bounds, (IMP)set_bounds);
	original_set_frame = (void (*)(id, SEL, rect))method_setImplementation(frame, (IMP)set_frame);
	hook_layout();
	native_macro_init();
	say("darwin: Camera: a sublayer of the preview layer without a size takes the preview's\n");
}
