/*
 * libdarwin-camapp.dylib: Camera.app's preview given a size (iOS 26/27; etc/inject.conf names Camera).
 *
 * The preview is an AVSpatialOverCaptureVideoPreviewLayer whose one sublayer shows the session's image queue
 * (contents a CASlotProxy). AVFoundation sizes that sublayer from the over-capture geometry: the wide camera's
 * frame within the ultra wide's, from their base zoom factors -- and there is one camera here, whose camera
 * information has no base zoom factor (cameracaptured's preview stitcher reads it as 0 too). The size came out
 * 0x0 at the layer's centre (a layer dump on com.darwin.layers, logs/041316-run.log in hakios-sm7325): the frames
 * reached the image queue about 8 a second, cameracaptured and the window server did their work, and the preview
 * was black. A sublayer of the preview layer given an empty or NaN size takes the preview layer's bounds instead:
 * the picture fills the preview, as AVLayerVideoGravityResizeAspectFill would with one camera.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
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
typedef struct { double a, b, c, d, tx, ty; } affine;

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

static void
apply_aspect_transform(id sub, rect bounds)
{
	static int told;
	SEL get_t = sel_registerName("affineTransform");
	SEL set_t = sel_registerName("setAffineTransform:");
	double sy;
	affine cur, want;

	if (!usable(bounds) || bounds.h <= 0) {
		return;
	}
	/* Sensor buffer is 4:3 (3:4 once turned portrait), stretched into bounds (e.g. 414x896); squash Y to 3:4. */
	sy = (bounds.w * 4.0 / 3.0) / bounds.h;
	if (sy > 0.99 && sy < 1.01) {
		return;
	}
	cur = ((affine (*)(id, SEL))objc_msgSend)(sub, get_t);
	double sx = fabs(cur.a) > 0.05 ? cur.a : 1.0;
	double sign_y = cur.d < 0 ? -1.0 : 1.0;
	double want_d = sign_y * fabs(sx) * sy;

	if (fabs(cur.d - want_d) < 0.001 && fabs(cur.a - sx) < 0.001) {
		return;
	}
	want = cur;
	want.a = sx;
	want.d = want_d;
	((void (*)(id, SEL, affine))objc_msgSend)(sub, set_t, want);
	if (told < 6) {
		told++;
		say("darwin: Camera: the preview sublayer %p gets affineTransform a=%.4f d=%.4f->%.4f (%gx%g -> %gx%g)\n",
		    sub, sx, cur.d, want_d, bounds.w, bounds.h, bounds.w, bounds.w * 4.0 / 3.0);
	}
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
	apply_aspect_transform(self, bounds);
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

		if (!usable(b)) {
			if (told < 3) {
				rect fr = ((rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("frame"));

				told++;
				say("darwin: Camera: the preview's sublayer %s had bounds %g,%g %gx%g at layout (preview frame %g,%g %gx%g): "
				    "the preview's %gx%g instead\n", object_getClassName(sub), b.x, b.y, b.w, b.h,
				    fr.x, fr.y, fr.w, fr.h, bounds.w, bounds.h);
			}
			original_set_bounds(sub, sel_registerName("setBounds:"), (rect){ 0, 0, bounds.w, bounds.h });
			((void (*)(id, SEL, typeof(centre)))objc_msgSend)(sub, sel_registerName("setPosition:"), centre);
		}
		apply_aspect_transform(sub, bounds);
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

static double (*original_fmt_max_zoom)(id, SEL);
static double (*original_dev_max_zoom)(id, SEL);
static double (*original_cap_max_zoom)(id, SEL, long, long, long, long, bool);
static double (*original_default_zoom)(id, SEL, id, long);
static bool (*original_apply_continuous_zoom)(id, SEL, long, long, long, long, bool, id *, id *);
static int camera_ui_hooked;

static inline bool
is_back_cam_device(long device)
{
	return device == 0 || (device >= 2 && device <= 7);
}

static inline bool
is_continuous_zoom_mode(long mode)
{
	return mode == 0 || mode == 1 || mode == 2 || mode == 4;
}

static double
hooked_fmt_max_zoom(id self, SEL sel)
{
	double z = original_fmt_max_zoom(self, sel);

	/* Keep Back formats (video >= 3x, photo >= 5x) up to 30x (15x display with 0.5x base). */
	return (z >= 2.9 && z < 30.0) ? 30.0 : z;
}

static double
hooked_dev_max_zoom(id self, SEL sel)
{
	double z = original_dev_max_zoom(self, sel);
	SEL pos_sel = sel_registerName("position");
	long pos = ((bool (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName("respondsToSelector:"), pos_sel)
	    ? ((long (*)(id, SEL))objc_msgSend)(self, pos_sel) : 0;

	return (pos == 1 && z < 30.0) ? 30.0 : z;
}

static double
hooked_cap_max_zoom(id self, SEL sel, long mode, long device, long video_cfg, long stab, bool resolve)
{
	double z = original_cap_max_zoom(self, sel, mode, device, video_cfg, stab, resolve);

	if (is_back_cam_device(device) && is_continuous_zoom_mode(mode) && z >= 2.9 && z < 30.0)
		return 30.0;
	return z;
}

static id
make_double_array(const double *vals, long n)
{
	Class num_cls = objc_getClass("NSNumber");
	Class arr_cls = objc_getClass("NSArray");
	SEL num_sel = sel_registerName("numberWithDouble:");
	SEL arr_sel = sel_registerName("arrayWithObjects:count:");
	id objs[8];

	if (num_cls == Nil || arr_cls == Nil || n <= 0 || n > 8)
		return nil;
	for (long i = 0; i < n; i++)
		objs[i] = ((id (*)(Class, SEL, double))objc_msgSend)(num_cls, num_sel, vals[i]);
	return ((id (*)(Class, SEL, const id *, long))objc_msgSend)(arr_cls, arr_sel, objs, n);
}

static bool
hooked_apply_continuous_zoom(id self, SEL sel, long mode, long device,
    long video_cfg, long stab, bool multi_cam, id *out_zooms, id *out_displays)
{
	bool orig = original_apply_continuous_zoom(self, sel, mode, device,
	    video_cfg, stab, multi_cam, out_zooms, out_displays);

	if (is_back_cam_device(device) && is_continuous_zoom_mode(mode)) {
		static const double k_zooms[4] = { 1.0, 2.0, 6.4, 30.0 };
		static const double k_disps[4] = { 0.5, 1.0, 3.2, 15.0 };
		id z = make_double_array(k_zooms, 4);
		id d = make_double_array(k_disps, 4);

		if (z != nil && d != nil) {
			if (out_zooms != NULL)
				*out_zooms = z;
			if (out_displays != NULL)
				*out_displays = d;
			return true;
		}
	}
	return orig;
}

static double
hooked_default_zoom(id self, SEL sel, id graph_cfg, long orientation)
{
	double z = original_default_zoom(self, sel, graph_cfg, orientation);
	long mode = graph_cfg != nil ? ((long (*)(id, SEL))objc_msgSend)(graph_cfg, sel_registerName("mode")) : -1;
	long dev = graph_cfg != nil ? ((long (*)(id, SEL))objc_msgSend)(graph_cfg, sel_registerName("device")) : -1;

	if (is_back_cam_device(dev) && is_continuous_zoom_mode(mode))
		return 2.0;
	return z;
}

static void
hook_camera_ui_once(void)
{
	Class zu = objc_getClass("CAMZoomControlUtilities");
	Class cap = objc_getClass("CAMCaptureCapabilities");
	Class vf = objc_getClass("CAMViewfinderViewController");
	Class fmt = objc_getClass("AVCaptureDeviceFormat");
	Class dev = objc_getClass("AVCaptureFigVideoDevice");
	Method m;

	if (camera_ui_hooked || zu == Nil)
		return;
	camera_ui_hooked = 1;
	if (fmt != Nil) {
		m = class_getInstanceMethod(fmt, sel_registerName("videoMaxZoomFactor"));
		if (m != NULL)
			original_fmt_max_zoom = (double (*)(id, SEL))method_setImplementation(m, (IMP)hooked_fmt_max_zoom);
	}
	if (dev != Nil) {
		m = class_getInstanceMethod(dev, sel_registerName("maxAvailableVideoZoomFactor"));
		if (m != NULL)
			original_dev_max_zoom = (double (*)(id, SEL))method_setImplementation(m, (IMP)hooked_dev_max_zoom);
	}
	if (cap != Nil) {
		m = class_getInstanceMethod(cap,
		    sel_registerName("maximumZoomFactorForMode:device:videoConfiguration:videoStabilizationStrength:shouldResolveDevice:"));
		if (m != NULL)
			original_cap_max_zoom = (double (*)(id, SEL, long, long, long, long, bool))
			    method_setImplementation(m, (IMP)hooked_cap_max_zoom);
	}
	if (vf != Nil) {
		m = class_getInstanceMethod(vf,
		    sel_registerName("_defaultZoomFactorForGraphConfiguration:captureOrientation:"));
		if (m != NULL)
			original_default_zoom = (double (*)(id, SEL, id, long))
			    method_setImplementation(m, (IMP)hooked_default_zoom);
	}
	m = class_getClassMethod(zu,
	    sel_registerName("shouldApplyContinuousZoomForMode:device:videoConfiguration:videoStabilizationStrength:frontRearSimultaneousVideoEnabled:zoomFactors:displayZoomFactors:"));
	if (m != NULL)
		original_apply_continuous_zoom = (bool (*)(id, SEL, long, long, long, long, bool, id *, id *))
		    method_setImplementation(m, (IMP)hooked_apply_continuous_zoom);
}

static void
on_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	hook_camera_ui_once();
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
	hook_camera_ui_once();
	if (!camera_ui_hooked)
		_dyld_register_func_for_add_image(on_image_added);
	say("darwin: Camera: a sublayer of the preview layer without a size takes the preview's\n");
}
