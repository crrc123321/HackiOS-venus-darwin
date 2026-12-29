/*
 * libdarwin-capture.dylib: inside cameracaptured, iOS 27's camera daemon, the flashlight.
 *
 * iOS 27 has no mediaserverd: the capture stack (CMCapture) runs in cameracaptured, and so does the
 * flashlight's server (com.apple.coremedia.flashlight). Control Center's button and AVFlashlight reach
 * it through FigFlashlightRemote; the server makes a FigFlashlightLocal for each client, which asks
 * the capture stack's device vendor (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the
 * back camera's device and stream and sets the stream's "TorchLevel" (0 to 1). There is no camera of
 * Apple's here: no vendor, no device, and the flashlight is never available.
 *
 * Where the kernel has a flashlight (boot-arg torch=3, bsd/dev/board/torch.c: /dev/darwin-torch takes a
 * level of 0 to 1000), each FigFlashlightLocal is given a device and a stream of ours
 * (-_createDeviceAndStream), whose "TorchLevel" goes to the kernel; it says it is available
 * (-isAvailable, and in the "FlashlightAvailable" notification a client is sent as it connects),
 * and the capture stack's thermal monitor does not take the level down
 * (-[FigCaptureThermalMonitor maxTorchLevel] 1, -[FigFlashlightLocal isOverheated] NO): the kernel's
 * driver guards the light itself -- Android's current at most, a time limit, the module's fault and
 * temperature flags, the PMIC's and the battery's temperature. Everything else of FigFlashlightLocal is
 * Apple's: the levels, the notifications its clients get, the power-off.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so. Where there is no /dev/darwin-torch nothing is changed. Messages the capture stack
 * sends our device or stream that they do not have are answered with 0 and named once in the log.
 *
 * The camera (only where the kernel has one: cam=5, /dev/darwin-camera): the capture stack's device vendor
 * is made with the create function of our capture device (components/camera/src/camera_device.c, its formats N104's
 * with DARWIN_IOS27) in place of the one iOS looks for among the iPhones' ISP drivers in IOKit
 * (FigCaptureGetCaptureDeviceCreateFunction, which finds none here and fails after 8 s): the factory
 * +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] is given it when it
 * is given none. What the capture graph asks of hardware this phone has none of is refused or passed by,
 * as on 16.5 (see each below): video stabilization, the microphone of a capture session, the photograph's
 * SIS bracket and noise reduction -- and on iOS 27 its unified bracketing (NRF), its HDR and its packed 10-bit
 * buffers, which leave the photograph the pipeline 16.5 had; and the software HEVC encoder is registered for HEIC
 * photographs.
 *
 * (iOS 16.5 did all this in mediaserverd, by the addresses of the code it replaced:
 * userland/userland/src/inject_media.c.)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static int torch = -1;                  /* /dev/darwin-torch */
static Class device_class, stream_class;
static Ivar device_ivar, stream_ivar;
static unsigned level_said;

static void
say(const char *format, ...) __printflike(1, 2);
static void preview_path(void);
static void bravo_init(void);

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (n > 0) {
		write(2, line, (size_t)n);
	}
}

/* a method's type encoding without the offsets ("B16@0:8" -> "B@:") */
static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 2 < sizeof(out); t++) {
		if (*t == '{') {                /* a structure by its braces only: "^{opaqueCMSampleBuffer=}" -> "^{}" */
			int depth = 1;

			out[n++] = '{';
			while (depth > 0 && t[1] != '\0') {
				t++;
				depth += *t == '{' ? 1 : *t == '}' ? -1 : 0;
			}
			out[n++] = '}';
		} else if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static void
torch_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || level_said < 40) {
		level_said++;
		say("darwin: cameracaptured: the flashlight at %u of 1000%s\n", level,
		    written == (ssize_t)sizeof(level) ? "" : " (NOT TAKEN by /dev/darwin-torch)");
	}
}

/* ---- our device and stream ------------------------------------------------------------------------ */

/* the stream's -supportedProperties: none of the optional ones FigFlashlightLocal sets up */
static id
stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		torch_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/* anything else asked of our device or stream: 0, and its name once */
static long
answer_zero(id self, SEL selector)
{
	static char said[16][96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	const char *name = sel_getName(selector);
	bool known = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count && !known; i++) {
		known = strncmp(said[i], name, sizeof(said[i]) - 1) == 0;
	}
	if (!known && count < 16) {
		strlcpy(said[count++], name, sizeof(said[0]));
		say("darwin: cameracaptured: the flashlight's %s was asked -%s: answered 0\n", class_getName(object_getClass(self)), name);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* +resolveInstanceMethod: of our classes: every selector they lack answers 0 (answer_zero) */
static BOOL
resolve(Class cls, __unused SEL cmd, SEL selector)
{
	return class_addMethod(cls, selector, (IMP)answer_zero, "q@:");
}

static Class
make_class(const char *name, bool stream)
{
	Class made = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	if (made == NULL) {
		return objc_getClass(name);
	}
	if (stream) {
		class_addMethod(made, sel_registerName("supportedProperties"), (IMP)stream_properties, "@@:");
		class_addMethod(made, sel_registerName("setProperty:value:"), (IMP)stream_set, "i@:@@");
	}
	class_addMethod(object_getClass((id)made), sel_registerName("resolveInstanceMethod:"), (IMP)resolve, "B@::");
	objc_registerClassPair(made);
	return made;
}

/* ---- FigFlashlightLocal --------------------------------------------------------------------------- */

typedef int (*int_fn)(id, SEL);
static int_fn original_create;

/* -[FigFlashlightLocal _createDeviceAndStream]: ours, set where Apple's would be */
static int
create_device_and_stream(id self, SEL selector)
{
	id device, stream;

	if (torch < 0) {
		return original_create(self, selector);
	}
	device = class_createInstance(device_class, 0);
	stream = class_createInstance(stream_class, 0);
	/*
	 * Retained there as Apple's own would be: object_setIvar() stores without retaining where the runtime
	 * does not know the ivar to be strong -- it did not here -- and the release below then freed our stream
	 * under FigFlashlightLocal: cameracaptured died in objc_msgSend at its first message to it (far 0x10, the
	 * freed object's class zeroed).
	 */
	object_setIvarWithStrongDefault(self, device_ivar, device);
	object_setIvarWithStrongDefault(self, stream_ivar, stream);
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	((void (*)(id, SEL))objc_msgSend)(stream, sel_registerName("release"));
	say("darwin: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return 0;
}

static BOOL
is_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/*
 * What a client is told of the flashlight's availability, as it connects (-[FigFlashlightLocal notifyForCurrentState])
 * and as the capture devices come and go (-_handleDeviceAvailabilityChangedNotification:): not -isAvailable, which
 * answers a client that asks, but -[BWFigCaptureDeviceVendor isActiveDefaultDeviceAvailableToFlashlight:] of the
 * camera's device vendor -- none without the camera (cam=5), and a message to nil is NO. SpringBoard, which takes the
 * flashlight's state from what it is told, was told "not available", and the lock screen's flashlight button stayed
 * off (29.11: "FlashlightAvailable = 0" to SpringBoard while -isAvailable said yes). The flashlight is the kernel's: in
 * that notification it is available, as -isAvailable says; the others go as Apple's code posts them.
 */
typedef void (*post_fn)(id, SEL, CFStringRef, id);
static post_fn original_post;

static void
post_notification(id self, SEL selector, CFStringRef name, id value)
{
	if (name != NULL && CFStringCompare(name, CFSTR("FlashlightAvailable"), 0) == kCFCompareEqualTo) {
		value = (id)kCFBooleanTrue;
	}
	original_post(self, selector, name, value);
}

static BOOL
is_overheated(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
max_torch_level(__unused id self, __unused SEL selector)
{
	return 1.0f;
}

static bool
replace(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("darwin: cameracaptured: no -[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
flashlight_init(void)
{
	Class local = objc_getClass("FigFlashlightLocal");
	IMP was;

	device_ivar = local ? class_getInstanceVariable(local, "_device") : NULL;
	stream_ivar = local ? class_getInstanceVariable(local, "_stream") : NULL;
	if (device_ivar == NULL || stream_ivar == NULL) {
		say("darwin: cameracaptured: FigFlashlightLocal has no _device and _stream: the flashlight is left alone\n");
		return;
	}
	device_class = make_class("DarwinFlashlightDevice", false);
	stream_class = make_class("DarwinFlashlightStream", true);
	if (!replace("FigFlashlightLocal", "_createDeviceAndStream", "i@:", (IMP)create_device_and_stream, &was)) {
		return;
	}
	original_create = (int_fn)was;
	replace("FigFlashlightLocal", "isAvailable", "B@:", (IMP)is_available, NULL);
	{
		IMP was = NULL;

		if (replace("FigFlashlightLocal", "_postNotification:withValue:", "v@:^{}@", (IMP)post_notification, &was)) {
			original_post = (post_fn)was;
		}
	}
	replace("FigFlashlightLocal", "isOverheated", "B@:", (IMP)is_overheated, NULL);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("darwin: cameracaptured: the flashlight is the kernel's (/dev/darwin-torch)\n");
}

/* ---- the camera ----------------------------------------------------------------------------------- */

static bool camera;                     /* /dev/darwin-camera is there */
extern OSStatus darwin_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);

typedef id (*factory_fn)(Class, SEL, void *);
static factory_fn original_factory;

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]: ours where none is given */
static id
vendor_factory(Class self, SEL selector, void *create)
{
	static bool said;

	if (create == NULL && camera) {
		create = (void *)darwin_camera_device_create;
		if (!said) {
			said = true;
			say("darwin: cameracaptured: the camera's device vendor is made with our capture device (camera_device.c)\n");
		}
	}
	return original_factory(self, selector, create);
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS pipeline needs the ISP's
 * processing session, and without it the graph is torn down -- the preview too. 0 is "none", in the
 * method the stack computes it by and in the type the application's configuration brings.
 */
static int
no_stabilization(__unused id self, __unused SEL selector)
{
	return 0;
}

/*
 * The microphone, which the capture stack has none of here: a session's audio source node's start comes
 * back with 'nope' (the HAL's "no such thing"), and the graph took that for the whole session's error.
 * That one error is swallowed: the node gives no sound and the rest -- the preview, the photograph -- runs.
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */

typedef BOOL (*start_fn)(id, SEL, id *);
static start_fn original_audio_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = original_audio_start(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	if (started || made == NULL || ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code")) != ERROR_NO_SUCH_THING) {
		return started;
	}
	*error = NULL;
	if (!said) {
		said = true;
		say("darwin: cameracaptured: no capture audio on this phone: the session's audio source gives nothing\n");
	}
	return YES;
}

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
typedef int (*int_getter)(id, SEL);
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * D431 (iPhone 11 Pro Max) uses native scheme 4 (FigCaptureStillImageUnifiedBracketingSinkPipeline),
 * which supports all three back cameras (Wide, Ultra Wide, Telephoto) plus Front Camera. Legacy
 * scheme 2 (FigCaptureStillImageSinkPipeline) only knows Wide + Telephoto and throws
 * NSInvalidArgumentException ("Input can't be nil") on PortTypeBackSuperWide.
 *
 * Inside scheme 4 on iOS 27, BWPhotonicEngineNode (and legacy BWUBNode) runs BWNRFProcessorController
 * / NRFV1.bundle whose DenoiseFusePipeline requires Apple4 imageblock tile shaders that Adreno 660
 * lacks (-16808). Skipping processor setup/prewarm (calling [super prepare...]) and forwarding the
 * captured sample buffer straight to [self output] keeps native D431 triple-cam and front-cam photo
 * capture working cleanly without loading NRFV1.bundle or triggering legacy scheme-2 crashes.
 */
static BOOL
no_ub_feature(__unused id self, __unused SEL selector)
{
	return NO;
}

static id
empty_array(__unused id self, __unused SEL selector)
{
	static CFArrayRef empty;

	if (empty == NULL) {
		empty = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	}
	return (id)empty;
}

static void
ub_prepare(id self, SEL selector)
{
	static bool said;
	struct objc_super sup = { self, class_getSuperclass(object_getClass(self)) };

	if (!said) {
		said = true;
		say("darwin: cameracaptured: %s NRF processor skipped (native scheme 4 passthrough)\n",
		    class_getName(object_getClass(self)));
	}
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, selector);
}

static void
ub_prewarm(__unused id self, __unused SEL selector, __unused id settings, __unused id res_cfg, __unused id input)
{
}

static void
ub_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil && sample_buffer != NULL) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/*
 * N104's formats give their photographs as packed 10-bit buffers ('pf20', "UsesPacked10BitFirmwareStillImage
 * OutputPixelFormat"), which the camera's ISP here does not write (camera_device.c: 420f, 420v, BGRA): the
 * photograph's buffer stayed empty ("StillImage: 4224x2376 pf20 buffers are not for this ISP"). 8-bit stills.
 */
static BOOL
no_packed_stills(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: a photograph's buffers are 8-bit, not packed 10-bit\n");
	}
	return NO;
}

/*
 * No HDR photographs: with scheme 2 the still image pipeline put a BWHDRNode before the noise reduction wherever
 * the format says HDR (N104's do), and the node's sample buffer processor is the iPhone's, which is not here:
 * -[BWHDRNode _setupSampleBufferProcessor] read through NULL when the graph went live, and cameracaptured died of
 * it at every start of the camera (SIGSEGV, far 8; logs/092322-run.log in hakios-sm7325). A bracket of exposures
 * has nothing to fuse it here anyway. (The pipeline's configuration takes it with a direct setter, -setHdrSupported:,
 * which the runtime does not see: the format's answer is where it comes from.)
 */
static BOOL
no_hdr(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: no HDR photographs (no HDR processor here)\n");
	}
	return NO;
}

/*
 * Disable Spatial Over-Capture ("View Outside the Frame"): on single-IFE Qualcomm hardware only one
 * CSI sensor streams at a time, so dual-simultaneous wide+ultrawide over-capture stitching is neither
 * possible nor needed. Disabling it keeps native D431 Back Triple Camera (0.5x / 1x / 2x) while giving
 * Camera.app clean aspect-correct preview buffers without over-capture layer distortion.
 */
static BOOL
no_spatial_overcapture(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: spatial over-capture disabled (single-IFE native triple-cam mode)\n");
	}
	return NO;
}

/*
 * Disable hardware Geometric Distortion Correction (GDC): on iPhone 11 Pro Max (D431), PortTypeBackSuperWide
 * advertises hardware GDC in AVCaptureSession.plist, which causes -[BWMultiStreamCameraSourceNode
 * _updateOutputIDMappingsForStreamingOutputs] to fail configure: with -12780 when our software ISP has no
 * Apple GDC calibration/hardware path. Disabling GDC across source attributes and source-node configuration
 * unlocks native D431 Back Triple Camera (0.5x / 1x / 2x) cleanly, matching iDroid and K90.
 */
static BOOL
no_gdc(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: hardware GDC disabled (no Apple ISP distortion hardware)\n");
	}
	return NO;
}

/*
 * A photograph's noise reduction (BWGNRNode) is the iPhone's and never hands the picture back: passed by.
 */
static void
gnr_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/* No sample buffer at all (the silent audio source's) is not passed on: nodes take it into arrays and abort */
typedef void (*emit_fn)(id, SEL, void *);
static emit_fn original_emit;

static void
emit_sample_buffer(id self, SEL selector, void *sample_buffer)
{
	if (sample_buffer != NULL) {
		original_emit(self, selector, sample_buffer);
	}
}

/* The portrait filters' prewarming: nobody takes a portrait here */
static void
no_prewarm(__unused id self, __unused SEL selector, __unused unsigned version, __unused BOOL styles)
{
}

/*
 * The photograph's encoder: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is
 * registered here, as the codec registers its decoder.
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("darwin: cameracaptured: no software HEVC encoder to register\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = register_encoder('hvc1', info, create);

	CFRelease(info);
	say("darwin: cameracaptured: the software HEVC encoder registered for 'hvc1' (%d)\n", status);
}

static bool
replace_class_method(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("darwin: cameracaptured: no +[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
camera_init(void)
{
	IMP was;

	if (!replace_class_method("BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
	    "@@:^?", (IMP)vendor_factory, &was)) {
		say("darwin: cameracaptured: the camera is left alone\n");
		return;
	}
	original_factory = (factory_fn)was;
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", "i@:", (IMP)no_stabilization, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)no_stabilization, NULL);
	if (replace("BWAudioSourceNode", "start:", "B@:^@", (IMP)audio_source_start, &was)) {
		original_audio_start = (start_fn)was;
	}
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	replace("FigCaptureSourceVideoFormat", "isSpatialOverCaptureSupported", "B@:", (IMP)no_spatial_overcapture, NULL);
	replace("FigCaptureSourceVideoFormat", "isDeepFusionSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isDigitalFlashSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isDeferredPhotoProcessingSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStillImageDisparitySupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStillImageDepthSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStreamingDisparitySupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStreamingDepthSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStreamingDepthOnlyPrivatelySupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isZeroShutterLagWithDepthSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "supportedDepthDataFormats", "@@:", (IMP)empty_array, NULL);
	replace("FigCaptureSourceVideoFormat", "isStereoFusionSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStereoPhotoCaptureSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isStereoVideoCaptureSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isCinematicVideoSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isCinematicFramingSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isCinematicMetadataCaptureSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isRedEyeReductionSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isSemanticStyleRenderingSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isSmartStyleRenderingSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isApplyStandardSmartStyleForStillsWhenNoStyleRequestedSupported", "B@:",
	    (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceVideoFormat", "isLearnedFusionSupported", "B@:", (IMP)no_ub_feature, NULL);
	replace("FigCaptureSourceAttributes", "geometricDistortionCorrectionSupported", "B@:", (IMP)no_gdc, NULL);
	replace("FigCaptureSourceExtendedAttributes", "geometricDistortionCorrectionExpandsImageDimensions", "B@:",
	    (IMP)no_gdc, NULL);
	replace("FigCaptureSourceExtendedAttributes", "geometricDistortionCorrectionForSmartCropEnabled", "B@:",
	    (IMP)no_gdc, NULL);
	replace("FigCaptureSourceConfiguration", "geometricDistortionCorrectionEnabled", "B@:", (IMP)no_gdc, NULL);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "geometricDistortionCorrectionSupported", "B@:",
	    (IMP)no_gdc, NULL);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "geometricDistortionCorrectionOnPreviewOutputEnabled", "B@:",
	    (IMP)no_gdc, NULL);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "geometricDistortionCorrectionOnVideoCaptureOutputEnabled",
	    "B@:", (IMP)no_gdc, NULL);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "geometricDistortionCorrectionOnStillImageOutputEnabled",
	    "B@:", (IMP)no_gdc, NULL);
	replace("BWMultiStreamCameraSourceNodeConfiguration", "maximumGeometricDistortionCorrectionEnabled", "B@:",
	    (IMP)no_gdc, NULL);
	replace("BWPhotonicEngineNode", "prepareForCurrentConfigurationToBecomeLive", "v@:", (IMP)ub_prepare, NULL);
	replace("BWPhotonicEngineNode", "handleStillImagePrewarmWithSettings:resourceConfig:forInput:", "v@:@@@",
	    (IMP)ub_prewarm, NULL);
	replace("BWPhotonicEngineNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)ub_render, NULL);
	replace("BWUBNode", "prepareForCurrentConfigurationToBecomeLive", "v@:", (IMP)ub_prepare, NULL);
	replace("BWUBNode", "handleStillImagePrewarmWithSettings:resourceConfig:forInput:", "v@:@@@", (IMP)ub_prewarm, NULL);
	replace("BWUBNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)ub_render, NULL);
	replace("BWGNRNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	if (replace("BWNodeOutput", "emitSampleBuffer:", "v@:^{}", (IMP)emit_sample_buffer, &was)) {
		original_emit = (emit_fn)was;
	}
	replace_class_method("BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", "v@:IB",
	    (IMP)no_prewarm, NULL);
	bravo_init();
	preview_path();
	register_hevc_encoder();
	say("darwin: cameracaptured: the camera is the kernel's (/dev/darwin-camera)\n");
}

/* ---- BWBravoStreamSelector: Wide-first single-IFE switching + native Apple Auto-Macro grafting ------ */

/*
 * D431 Back Triple Camera uses BWBravoStreamSelector to choose which constituent stream
 * (_superWideStream 1.0x, _wideStream 1.929x, _teleStream 3.8117x) is the active master stream, and
 * exposes two outputs that directly drive Camera.app's official yellow flower Macro Control button:
 *   - _preferredMasterStreamIgnoringEligibleFallbackPortTypes -> _autoMacroSuggested (show flower icon)
 *   - _recommendedMasterStream                                -> _autoMacroActive    (yellow vs slashed)
 *
 * When the user taps Camera.app's native yellow flower button, AVFCapture updates
 * -[BWBravoStreamSelector setEligibleFallbackPortTypes:] (adding or removing PortTypeBackSuperWide).
 *
 * On Xiaomi Mi 11 (venus), Ultra Wide (OV13B10) is fixed-focus while the third lens (S5K5E9YX04 +
 * DW9800) is a dedicated 5 MP AF telemacro (~3-10 cm), and Wide (S5KHMX, 27.14 MP binned + OIS)
 * covers 1x+ normal/distant zoom cleanly:
 *   - 0.5x (zoom < wide_base): SuperWide -> OV13B10 Ultra Wide (macro reset & routing OFF).
 *   - 1x+  (zoom >= wide_base):
 *       * Normal/distant scene: preferred=Wide, recommended=Wide -> S5KHMX Wide (flower hidden).
 *       * Close-up scene (darwin_camera_macro_scene() == true):
 *           - preferred=SuperWide -> Camera.app natively pops up the official yellow flower button;
 *           - If PortTypeBackSuperWide is eligible (flower ON, Apple default): recommended=SuperWide
 *             with darwin_camera_set_macro_routing(true), so camera_device.c routes the logical
 *             SuperWide stream to physical sensor 3 (S5K5E9YX04 Telemacro + DW9800 AF) at 1.0x FOV;
 *           - If user tapped the flower OFF (PortTypeBackSuperWide removed from eligibleFallbackPortTypes):
 *             recommended=Wide with darwin_camera_set_macro_routing(false) -> slashed flower stays
 *             visible on screen while staying on S5KHMX Wide until user taps back ON or pulls away.
 */
extern bool darwin_camera_macro_scene(void);
extern void darwin_camera_macro_reset(void);
extern void darwin_camera_set_macro_routing(bool active);

typedef id (*bravo_recommend_fn)(id, SEL, id, id, float, BOOL, int, BOOL, id, id);
typedef void (*bravo_set_fb_fn)(id, SEL, id);
static bravo_recommend_fn original_bravo_recommend;
static bravo_set_fb_fn original_bravo_set_fallback;
static Ivar ivar_wide, ivar_tele, ivar_super_wide, ivar_rec_master, ivar_pref_master;

/* Track whether Camera.app explicitly configured eligibleFallbackPortTypes and whether SuperWide is allowed. */
static bool bravo_fallback_configured;
static bool bravo_super_wide_allowed = true;

static bool
array_has_super_wide(id port_types)
{
	if (port_types == nil || CFGetTypeID((CFTypeRef)port_types) != CFArrayGetTypeID()) {
		return false;
	}
	CFIndex n = CFArrayGetCount((CFArrayRef)port_types);

	for (CFIndex i = 0; i < n; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex((CFArrayRef)port_types, i);

		if (item != NULL && CFGetTypeID(item) == CFStringGetTypeID() &&
		    CFEqual((CFStringRef)item, CFSTR("PortTypeBackSuperWide"))) {
			return true;
		}
	}
	return false;
}

static void
bravo_set_eligible_fallback(id self, SEL sel, id port_types)
{
	original_bravo_set_fallback(self, sel, port_types);
	bool allowed = array_has_super_wide(port_types);
	bool prev = __atomic_exchange_n(&bravo_super_wide_allowed, allowed, __ATOMIC_ACQ_REL);
	bool was_cfg = __atomic_exchange_n(&bravo_fallback_configured, true, __ATOMIC_ACQ_REL);

	if (!was_cfg || prev != allowed) {
		say("darwin: cameracaptured: bravo macro fallback %s by client\n",
		    allowed ? "ENABLED (flower ON)" : "DISABLED (flower OFF)");
	}
}

static float
stream_base_zoom(id stream, float fallback)
{
	SEL sel = sel_registerName("baseZoomFactor");

	if (stream == nil || !class_respondsToSelector(object_getClass(stream), sel)) {
		return fallback;
	}
	float z = ((float (*)(id, SEL))objc_msgSend)(stream, sel);
	return isfinite(z) && z > 0.1f ? z : fallback;
}

static id
bravo_recommend_master(id self, SEL sel, id current_master, id stats_by_port, float zoom_factor,
    BOOL is_auto_flash, int digital_flash_mode, BOOL is_stationary, id detected_objects, id cam_ctrl_master)
{
	id orig = original_bravo_recommend(self, sel, current_master, stats_by_port, zoom_factor,
	    is_auto_flash, digital_flash_mode, is_stationary, detected_objects, cam_ctrl_master);
	id wide = ivar_wide != NULL ? object_getIvar(self, ivar_wide) : nil;
	id tele = ivar_tele != NULL ? object_getIvar(self, ivar_tele) : nil;
	id super_wide = ivar_super_wide != NULL ? object_getIvar(self, ivar_super_wide) : nil;

	if (wide == nil && tele == nil && super_wide == nil) {
		return orig;
	}
	float wide_base = stream_base_zoom(wide, 1.929f);
	id pick = wide != nil ? wide : orig;
	id pref = pick;
	bool macro_suggested = false;
	bool macro_active = false;

	if (super_wide != nil && wide != nil && zoom_factor < wide_base - 0.05f) {
		/* Explicit 0.5x Ultra Wide: clear macro and route SuperWide directly to OV13B10 (sensor 2). */
		darwin_camera_macro_reset();
		darwin_camera_set_macro_routing(false);
		pick = super_wide;
		pref = super_wide;
	} else if (wide != nil) {
		/*
		 * Only advertise & engage Auto-Macro near 1x (< 1.45x Wide, i.e. < ~2.8x device zoom) when
		 * SuperWide is part of the virtual device. Zooming to 2x+ clears macro so the yellow flower
		 * never sticks on higher zoom presets.
		 *
		 * IMPORTANT: When exiting macro back to Wide (pick == wide), do NOT clear macro_routing_active
		 * here before PrimaryStreamConfiguration switches hw_active_stream to Back Camera; otherwise
		 * hw_worker would briefly see CAM_BACK_ULTRA with routing=false and power up OV13B10 (3->2->0).
		 * sync_group_set_property("PrimaryStreamConfiguration") clears macro_routing_active atomically
		 * when switching away from CAM_BACK_ULTRA so hardware switches 3 -> 0 in one direct hop.
		 */
		if (zoom_factor >= wide_base * 1.45f) {
			if (darwin_camera_macro_scene()) {
				darwin_camera_macro_reset();
			}
			pick = wide;
			pref = wide;
		} else {
			macro_suggested = (super_wide != nil && darwin_camera_macro_scene());
			if (macro_suggested) {
				bool allowed = !__atomic_load_n(&bravo_fallback_configured, __ATOMIC_ACQUIRE) ||
				    __atomic_load_n(&bravo_super_wide_allowed, __ATOMIC_ACQUIRE);

				pref = super_wide;
				macro_active = allowed;
				pick = allowed ? super_wide : wide;
				if (allowed) {
					darwin_camera_set_macro_routing(true);
				}
			} else {
				pick = wide;
				pref = wide;
			}
		}
	} else if (super_wide != nil) {
		darwin_camera_set_macro_routing(false);
		pick = super_wide;
		pref = super_wide;
	}
	if (pick != nil) {
		static id last_pick, last_pref;
		static bool last_macro;

		if (pick != last_pick || pref != last_pref || macro_active != last_macro) {
			last_pick = pick;
			last_pref = pref;
			last_macro = macro_active;
			say("darwin: cameracaptured: bravo switch zoom=%.3f -> %s (pref=%s, wide=%.3f%s)\n",
			    zoom_factor,
			    macro_active ? "Telemacro(SuperWide)" :
			    pick == super_wide ? "SuperWide" : pick == tele ? "Tele" : "Wide",
			    pref == super_wide ? (macro_suggested ? "MacroFlower" : "SuperWide") : "Wide",
			    wide_base,
			    macro_active ? ", flower=ON" : macro_suggested ? ", flower=OFF" : "");
		}
		/* Always write both ivars so _serviceBravoStreamSelection sees preferred != recommended on flower OFF. */
		if (ivar_rec_master != NULL) {
			object_setIvar(self, ivar_rec_master, pick);
		}
		if (ivar_pref_master != NULL) {
			object_setIvar(self, ivar_pref_master, pref);
		}
	}
	return pick != nil ? pick : orig;
}

static void
bravo_init(void)
{
	Class cls = objc_getClass("BWBravoStreamSelector");
	IMP was = NULL;

	if (cls == Nil) {
		return;
	}
	ivar_wide = class_getInstanceVariable(cls, "_wideStream");
	ivar_tele = class_getInstanceVariable(cls, "_teleStream");
	ivar_super_wide = class_getInstanceVariable(cls, "_superWideStream");
	ivar_rec_master = class_getInstanceVariable(cls, "_recommendedMasterStream");
	ivar_pref_master = class_getInstanceVariable(cls, "_preferredMasterStreamIgnoringEligibleFallbackPortTypes");
	if (replace("BWBravoStreamSelector", "setEligibleFallbackPortTypes:", "v@:@",
	    (IMP)bravo_set_eligible_fallback, &was)) {
		original_bravo_set_fallback = (bravo_set_fb_fn)was;
	}
	if (replace("BWBravoStreamSelector",
	    "recommendMasterStreamUsingCurrentMasterStream:frameStatisticsByPortType:zoomFactor:isAutoFlashScene:"
	    "digitalFlashMode:isStationary:detectedObjects:cameraControlsStatisticsMasterStream:",
	    "@@:@@fBiB@@", (IMP)bravo_recommend_master, &was)) {
		original_bravo_recommend = (bravo_recommend_fn)was;
		say("darwin: cameracaptured: BWBravoStreamSelector single-IFE + native Auto-Macro enabled\n");
	}
}

/* ---- Surgical preview stitcher bypass + FinalCropRect sanitizer (StillImage/Magnifier untouched) ---- */

/*
 * BWPreviewStitcherNode's Core Image Metal archive renders black on Adreno/Arcturus, so we pass its
 * incoming buffer straight through to the downstream preview BWPixelTransferNode and carry ONLY that
 * stitcher's (rotationDegrees, flipH, flipV) on a non-propagating sample-buffer attachment.
 *
 * Unlike the legacy global setCropMode:(1->0) + setRotationDegrees:90 hack -- which corrupted
 * StillImage orientation/aspect and stretched Magnifier & third-party apps -- we leave EVERY
 * BWPixelTransferNode's native cropMode and native rotation untouched except when a buffer explicitly
 * came through a bypassed stitcher, and sanitize only missing/NaN/aspect-mismatched FinalCropRect
 * metadata with an exact centered aspect-fill normalized rect.
 */
typedef void (*rotation_fn)(id, SEL, int);
typedef void (*flip_fn)(id, SEL, BOOL);
typedef void (*render_fn)(id, SEL, CMSampleBufferRef, id);
typedef void (*set_media_cfg_fn)(id, SEL, id, id);
typedef int (*conn_dim_fn)(id, SEL);
typedef void *(*cv_get_surf_fn)(CVImageBufferRef);
typedef int32_t (*iosurf_lock_fn)(void *, uint32_t, uint32_t *);

#define DARWIN_IOSURFACE_LOCK_AVOID_SYNC 2u

static conn_dim_fn original_conn_output_width;
static conn_dim_fn original_conn_output_height;
static set_media_cfg_fn original_input_set_media_cfg;
static flip_fn original_transfer_set_pass;
static rotation_fn original_stitcher_rotation;
static flip_fn original_stitcher_flip_h;
static flip_fn original_stitcher_flip_v;
static render_fn original_transfer_render;
static render_fn original_iq_render;
static cv_get_surf_fn cv_get_iosurface;
static iosurf_lock_fn iosurf_lock, iosurf_unlock;

static const char *node_name_cstr(id node, char *buf, size_t len);

/*
 * System-wide square-pixel preview sizing (Camera.app, Magnifier, and all third-party camera apps):
 * Apps typically request a full-screen 19.5:9 preview sink (1242x2688) while BWPreviewStitcherNode is
 * bypassed into Preview Scaler (cropMode=0). Without matching the preview connection's dimensions to the
 * active source format aspect ratio, Preview Scaler stretches the 4:3 (or 16:9) sensor frame into 1242x2688
 * and every client outside Camera.app renders vertically stretched.
 *
 * FigCapturePreviewSinkPipeline reads [FigVideoCaptureConnectionConfiguration outputWidth/outputHeight]
 * for BOTH Preview Scaler's buffer pool AND BWImageQueueSinkNode's ImageQueueWidth/ImageQueueHeight
 * notification to AVCaptureVideoPreviewLayer. Returning the largest even rectangle inscribed inside
 * (orig_w, orig_h) that matches the source format aspect ratio (e.g. 1242x2688 + 4:3 -> 1242x1656,
 * 16:9 -> 1242x2208) strictly for preview sinks (sinkType == 1) delivers native 1:1 square pixels to
 * every app via AVCaptureVideoPreviewLayer's own videoGravity while saving ~38% preview GPU/pool work.
 */
static void
preview_connection_dims(id self, int *out_w, int *out_h)
{
	int orig_w = original_conn_output_width(self, sel_registerName("outputWidth"));
	int orig_h = original_conn_output_height(self, sel_registerName("outputHeight"));

	*out_w = orig_w;
	*out_h = orig_h;
	if (orig_w <= 0 || orig_h <= 0) {
		return;
	}
	SEL sel_sink = sel_registerName("sinkConfiguration");
	if (!class_respondsToSelector(object_getClass(self), sel_sink)) {
		return;
	}
	id sink = ((id (*)(id, SEL))objc_msgSend)(self, sel_sink);
	SEL sel_type = sel_registerName("sinkType");
	if (sink == nil || !class_respondsToSelector(object_getClass(sink), sel_type)) {
		return;
	}
	/* Only adjust VideoPreview sinks (sinkType == 1); StillImage/MovieFile/VideoData stay untouched. */
	if (((int (*)(id, SEL))objc_msgSend)(sink, sel_type) != 1) {
		return;
	}
	int src_w = 4, src_h = 3;
	SEL sel_src = sel_registerName("sourceConfiguration");
	if (class_respondsToSelector(object_getClass(self), sel_src)) {
		id src = ((id (*)(id, SEL))objc_msgSend)(self, sel_src);
		SEL sel_fmt = sel_registerName("requiredFormat");
		if (src != nil && class_respondsToSelector(object_getClass(src), sel_fmt)) {
			id fmt = ((id (*)(id, SEL))objc_msgSend)(src, sel_fmt);
			SEL sel_fd = sel_registerName("formatDescription");
			if (fmt != nil && class_respondsToSelector(object_getClass(fmt), sel_fd)) {
				CMFormatDescriptionRef fd = ((CMFormatDescriptionRef (*)(id, SEL))objc_msgSend)(fmt, sel_fd);
				if (fd != NULL) {
					CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fd);
					if (d.width > 0 && d.height > 0) {
						src_w = d.width;
						src_h = d.height;
					}
				}
			}
		}
	}
	int hi = src_w >= src_h ? src_w : src_h;
	int lo = src_w >= src_h ? src_h : src_w;
	int want_w = orig_w > orig_h ? hi : lo;
	int want_h = orig_w > orig_h ? lo : hi;
	int new_w, new_h;

	if ((int64_t)orig_w * want_h > (int64_t)orig_h * want_w) {
		new_h = orig_h;
		new_w = (int)(((int64_t)orig_h * want_w + want_h / 2) / want_h);
	} else {
		new_w = orig_w;
		new_h = (int)(((int64_t)orig_w * want_h + want_w / 2) / want_w);
	}
	new_w &= ~1;
	new_h &= ~1;
	if (new_w < 2 || new_h < 2 || new_w > orig_w || new_h > orig_h) {
		return;
	}
	int dw = orig_w - new_w;
	int dh = orig_h - new_h;
	if (dw <= 2 && dh <= 2) {
		return;
	}
	*out_w = new_w;
	*out_h = new_h;

	static struct { int ow, oh, nw, nh, sw, sh; } seen[8];
	static unsigned n_seen;
	static pthread_mutex_t dim_lock = PTHREAD_MUTEX_INITIALIZER;
	bool fresh = false;

	pthread_mutex_lock(&dim_lock);
	bool dup = false;
	for (unsigned i = 0; i < n_seen; i++) {
		if (seen[i].ow == orig_w && seen[i].oh == orig_h && seen[i].nw == new_w && seen[i].nh == new_h &&
		    seen[i].sw == src_w && seen[i].sh == src_h) {
			dup = true;
			break;
		}
	}
	if (!dup && n_seen < 8) {
		seen[n_seen++] = (typeof(seen[0])){ orig_w, orig_h, new_w, new_h, src_w, src_h };
		fresh = true;
	}
	pthread_mutex_unlock(&dim_lock);
	if (fresh) {
		say("darwin: cameracaptured: preview connection %dx%d -> %dx%d (src %dx%d)\n",
		    orig_w, orig_h, new_w, new_h, src_w, src_h);
	}
}

static int
conn_output_width(id self, __unused SEL sel)
{
	int w, h;

	preview_connection_dims(self, &w, &h);
	return w;
}

static int
conn_output_height(id self, __unused SEL sel)
{
	int w, h;

	preview_connection_dims(self, &w, &h);
	return h;
}

/*
 * Single-IFE D431 Back Triple Camera fix (-16831): with spatial over-capture disabled, single-IFE
 * hardware only streams one sensor at a time so upstream nodes emit only PrimaryFormat (outKeys=nil).
 * Multi-cam nodes (BWPreviewStitcherNode, BWIrisStagingNode, etc.) still register an input requirement
 * for "SynchronizedSlaveFrame", causing BWNodeConnection resolveCommonBufferFormat to fail with -16831.
 * Omitting "SynchronizedSlaveFrame" on BWNodeInput lets Back Triple Camera Photo commit cleanly.
 */
static void
input_set_media_cfg(id self, SEL sel, id cfg, id key)
{
	if (cfg != nil && key != nil &&
	    CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() &&
	    CFEqual((CFTypeRef)key, CFSTR("SynchronizedSlaveFrame"))) {
		static unsigned said;

		if (said < 6) {
			id node = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("node"));
			char nbuf[48];

			said++;
			say("darwin: cameracaptured: omitted SynchronizedSlaveFrame input on %s (%s) (single-IFE)\n",
			    node != nil ? class_getName(object_getClass(node)) : "nil",
			    node_name_cstr(node, nbuf, sizeof(nbuf)));
		}
		return;
	}
	original_input_set_media_cfg(self, sel, cfg, key);
}

/*
 * Prevent Preview Scaler (BWPixelTransferNode) from entering Conditional passthrough / shared-pool
 * mode at graph-build time (before -[BWGraph commitConfigurationWithID:]). Because we bypass
 * BWPreviewStitcherNode and let Preview Scaler perform the GPU rotation into 1242x2688, leaving
 * passesBuffersThroughWhenPossible=YES at graph commit caused two bugs:
 *   1. BWGraph shared/undersized Preview Scaler's pool (1 buffer -> Frame #2 PixelTransferFailure);
 *   2. Mutating passesBuffersThroughWhenPossible=NO later at render time broke BWGraph's shared-pool
 *      invariant ("Only outputs where passthroughMode = Conditional have shared pools" NSException).
 * Forcing NO here gives Preview Scaler its own full multi-buffer pool before commitConfiguration.
 */
static void
transfer_set_pass(id self, SEL sel, BOOL passes)
{
	char nbuf[48];

	if (passes && strcmp(node_name_cstr(self, nbuf, sizeof(nbuf)), "Preview Scaler") == 0) {
		static bool said;

		if (!said) {
			said = true;
			say("darwin: cameracaptured: Preview Scaler passthrough disabled before graph commit (own pool)\n");
		}
		passes = NO;
	}
	original_transfer_set_pass(self, sel, passes);
}

#define MAX_STITCHERS 8
struct stitcher_state {
	id      node;
	int     rotation;
	bool    flip_h;
	bool    flip_v;
};
static struct stitcher_state stitchers[MAX_STITCHERS];
static pthread_mutex_t stitcher_lock = PTHREAD_MUTEX_INITIALIZER;
static CFStringRef md_attach_key;

static struct stitcher_state *
stitcher_slot_locked(id node, bool create)
{
	struct stitcher_state *empty = NULL;

	for (int i = 0; i < MAX_STITCHERS; i++) {
		if (stitchers[i].node == node) {
			return &stitchers[i];
		}
		if (stitchers[i].node == nil && empty == NULL) {
			empty = &stitchers[i];
		}
	}
	if (!create) {
		return NULL;
	}
	if (empty == NULL) {
		empty = &stitchers[0];
	}
	empty->node = node;
	empty->rotation = -1;
	empty->flip_h = false;
	empty->flip_v = false;
	return empty;
}

static void
stitcher_set_rotation(id self, SEL sel, int degrees)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_slot_locked(self, true)->rotation = degrees;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_rotation(self, sel, degrees);
}

static void
stitcher_set_flip_h(id self, SEL sel, BOOL flip)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_slot_locked(self, true)->flip_h = flip ? true : false;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_flip_h(self, sel, flip);
}

static void
stitcher_set_flip_v(id self, SEL sel, BOOL flip)
{
	pthread_mutex_lock(&stitcher_lock);
	stitcher_slot_locked(self, true)->flip_v = flip ? true : false;
	pthread_mutex_unlock(&stitcher_lock);
	original_stitcher_flip_v(self, sel, flip);
}

static void
stitcher_render(id self, __unused SEL sel, CMSampleBufferRef sbuf, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output == nil) {
		return;
	}
	if (sbuf != NULL) {
		int rot = 90;
		bool fh = false, fv = false;

		pthread_mutex_lock(&stitcher_lock);
		struct stitcher_state *st = stitcher_slot_locked(self, false);
		if (st != NULL) {
			rot = st->rotation >= 0 ? st->rotation : 90;
			fh = st->flip_h;
			fv = st->flip_v;
		}
		pthread_mutex_unlock(&stitcher_lock);
		/* Pack (rot, fh, fv) into one non-propagating CFNumber attached strictly for the downstream transfer node. */
		int32_t packed = (rot & 0xffff) | (fh ? (1 << 16) : 0) | (fv ? (1 << 17) : 0);
		CFNumberRef tag = CFNumberCreate(NULL, kCFNumberSInt32Type, &packed);

		if (tag != NULL) {
			CMSetAttachment(sbuf, CFSTR("DarwinStitcherBypassed"), tag, kCMAttachmentMode_ShouldNotPropagate);
			CFRelease(tag);
		}
	}
	((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sbuf);
}

static bool
dict_get_double(CFDictionaryRef d, CFStringRef key, double *out)
{
	CFTypeRef v = CFDictionaryGetValue(d, key);

	if (v == NULL || CFGetTypeID(v) != CFNumberGetTypeID()) {
		return false;
	}
	return CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, out) && isfinite(*out);
}

static void
dict_put_double(CFMutableDictionaryRef d, CFStringRef key, double val)
{
	CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &val);

	if (n != NULL) {
		CFDictionarySetValue(d, key, n);
		CFRelease(n);
	}
}

static void
apply_stitcher_transform(id node, int degrees, bool fh, bool fv)
{
	Class cls = object_getClass(node);
	SEL sel_get_crop = sel_registerName("cropMode");
	SEL sel_set_crop = sel_registerName("setCropMode:");
	SEL sel_get_rot = sel_registerName("rotationDegrees");
	SEL sel_set_rot = sel_registerName("setRotationDegrees:");
	SEL sel_get_fh = sel_registerName("flipHorizontal");
	SEL sel_set_fh = sel_registerName("setFlipHorizontal:");
	SEL sel_get_fv = sel_registerName("flipVertical");
	SEL sel_set_fv = sel_registerName("setFlipVertical:");
	SEL sel_live = sel_registerName("makeCurrentConfigurationLive");
	bool changed = false;

	/*
	 * Switch ONLY the bypassed-stitcher preview node to cropMode=0 (VTPixelRotationSessionRotateImage
	 * on Adreno 660 GPU). Do NOT mutate passesBuffersThroughWhenPossible here: transfer_set_pass()
	 * already disables passthrough before -[BWGraph commitConfigurationWithID:] so Preview Scaler
	 * owns a full multi-buffer pool and never violates BWGraph's shared-pool invariant.
	 */
	if (class_respondsToSelector(cls, sel_set_crop)) {
		int cur_crop = class_respondsToSelector(cls, sel_get_crop) ?
		    ((int (*)(id, SEL))objc_msgSend)(node, sel_get_crop) : -1;
		if (cur_crop != 0) {
			((void (*)(id, SEL, int))objc_msgSend)(node, sel_set_crop, 0);
			changed = true;
		}
	}
	/* Front sensor already carries upside_down in board.dts for upright stills; turn preview 90 instead of 270. */
	if (degrees == 270) {
		degrees = 90;
	}
	/* VTPixelRotationSession flips after rotationDegrees:, so 90/270 turns swap H and V axes. */
	bool want_fh = (degrees == 90 || degrees == 270) ? fv : fh;
	bool want_fv = (degrees == 90 || degrees == 270) ? fh : fv;
	if (degrees == 0) {
		want_fh = false;
		want_fv = false;
	}
	if (class_respondsToSelector(cls, sel_set_rot)) {
		int cur_rot = class_respondsToSelector(cls, sel_get_rot) ?
		    ((int (*)(id, SEL))objc_msgSend)(node, sel_get_rot) : -1;
		if (cur_rot != degrees) {
			((void (*)(id, SEL, int))objc_msgSend)(node, sel_set_rot, degrees);
			changed = true;
		}
	}
	if (class_respondsToSelector(cls, sel_set_fh)) {
		BOOL cur_fh = class_respondsToSelector(cls, sel_get_fh) ?
		    ((BOOL (*)(id, SEL))objc_msgSend)(node, sel_get_fh) : NO;
		if ((cur_fh != NO) != want_fh) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(node, sel_set_fh, (BOOL)want_fh);
			changed = true;
		}
	}
	if (class_respondsToSelector(cls, sel_set_fv)) {
		BOOL cur_fv = class_respondsToSelector(cls, sel_get_fv) ?
		    ((BOOL (*)(id, SEL))objc_msgSend)(node, sel_get_fv) : NO;
		if ((cur_fv != NO) != want_fv) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(node, sel_set_fv, (BOOL)want_fv);
			changed = true;
		}
	}
	/*
	 * BWPixelTransferNode only copies _cropMode/_rotationDegrees/_flip* into its live ivars inside
	 * -_makeCurrentConfigurationLive (scheduled by -makeCurrentConfigurationLive). Promote our
	 * stitcher-derived preview transform live now so VTPixelRotationSessionRotateImage runs immediately.
	 */
	if (changed && class_respondsToSelector(cls, sel_live)) {
		((void (*)(id, SEL))objc_msgSend)(node, sel_live);
	}
}

static const char *
node_name_cstr(id node, char *buf, size_t len)
{
	SEL sel_name = sel_registerName("name");

	strlcpy(buf, "?", len);
	if (node != nil && class_respondsToSelector(object_getClass(node), sel_name)) {
		CFTypeRef nm = ((CFTypeRef (*)(id, SEL))objc_msgSend)(node, sel_name);

		if (nm != NULL && CFGetTypeID(nm) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)nm, buf, (CFIndex)len, kCFStringEncodingUTF8);
		}
	}
	return buf;
}

static size_t
node_dim(id node, SEL sel)
{
	Class cls = object_getClass(node);
	Method m = class_getInstanceMethod(cls, sel);

	if (m == NULL) {
		return 0;
	}
	if (types_are(m, "Q@:") || types_are(m, "q@:")) {
		return (size_t)((unsigned long (*)(id, SEL))objc_msgSend)(node, sel);
	}
	return (size_t)((unsigned int (*)(id, SEL))objc_msgSend)(node, sel);
}

static void
node_output_dims(id node, size_t *out_w, size_t *out_h)
{
	size_t w = node_dim(node, sel_registerName("outputWidth"));
	size_t h = node_dim(node, sel_registerName("outputHeight"));

	if (w == 0 || h == 0) {
		/*
		 * When outputWidth/outputHeight are 0 ("match live format"), BWPixelTransferNode reads
		 * dimensions from [[self output] liveFormat] (-width / -height).
		 */
		SEL sel_out = sel_registerName("output");
		SEL sel_fmt = sel_registerName("liveFormat");

		if (class_respondsToSelector(object_getClass(node), sel_out)) {
			id out = ((id (*)(id, SEL))objc_msgSend)(node, sel_out);
			if (out != nil && class_respondsToSelector(object_getClass(out), sel_fmt)) {
				id fmt = ((id (*)(id, SEL))objc_msgSend)(out, sel_fmt);
				if (fmt != nil) {
					if (w == 0) w = node_dim(fmt, sel_registerName("width"));
					if (h == 0) h = node_dim(fmt, sel_registerName("height"));
				}
			}
		}
	}
	*out_w = w;
	*out_h = h;
}

static void
log_transfer_once(id node, int crop_mode, int rot, int raw_rot, bool raw_fh, bool raw_fv,
    size_t in_w, size_t in_h, size_t out_w, size_t out_h,
    double cx, double cy, double cw, double ch, bool from_stitcher)
{
	static id seen[16];
	static unsigned n_seen;
	static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
	bool fresh = false;

	pthread_mutex_lock(&log_lock);
	bool found = false;
	for (unsigned i = 0; i < n_seen; i++) {
		if (seen[i] == node) {
			found = true;
			break;
		}
	}
	if (!found && n_seen < 16) {
		seen[n_seen++] = node;
		fresh = true;
	}
	pthread_mutex_unlock(&log_lock);
	if (fresh) {
		char nbuf[48];

		say("darwin: cameracaptured: pixel transfer (%s): cropMode=%d rot=%d (raw=%d fh=%d fv=%d) "
		    "in=%zux%zu out=%zux%zu crop=(%.3f,%.3f %.3fx%.3f)%s\n",
		    node_name_cstr(node, nbuf, sizeof(nbuf)), crop_mode, rot,
		    raw_rot, raw_fh ? 1 : 0, raw_fv ? 1 : 0, in_w, in_h, out_w, out_h, cx, cy, cw, ch,
		    from_stitcher ? " [stitcher-bypass]" : "");
	}
}

static void
transfer_render(id self, SEL sel, CMSampleBufferRef sbuf, id input)
{
	bool from_stitcher = false;
	int raw_rot = -1;
	bool raw_fh = false, raw_fv = false;
	int crop_mode = 0, rot = 0;
	size_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
	double fx = 0, fy = 0, fw = 1, fh = 1;

	if (sbuf != NULL) {
		CFTypeRef tag = CMGetAttachment(sbuf, CFSTR("DarwinStitcherBypassed"), NULL);

		if (tag != NULL && CFGetTypeID(tag) == CFNumberGetTypeID()) {
			int32_t packed = 0;

			if (CFNumberGetValue((CFNumberRef)tag, kCFNumberSInt32Type, &packed)) {
				from_stitcher = true;
				raw_rot = packed & 0xffff;
				raw_fh = (packed & (1 << 16)) != 0;
				raw_fv = (packed & (1 << 17)) != 0;
				apply_stitcher_transform(self, raw_rot, raw_fh, raw_fv);
			}
			CMRemoveAttachment(sbuf, CFSTR("DarwinStitcherBypassed"));
		}

		Class cls = object_getClass(self);
		SEL sel_crop = sel_registerName("cropMode");
		SEL sel_rot = sel_registerName("rotationDegrees");
		CVImageBufferRef img = CMSampleBufferGetImageBuffer(sbuf);

		crop_mode = class_respondsToSelector(cls, sel_crop) ?
		    ((int (*)(id, SEL))objc_msgSend)(self, sel_crop) : 0;
		rot = class_respondsToSelector(cls, sel_rot) ?
		    ((int (*)(id, SEL))objc_msgSend)(self, sel_rot) : 0;
		in_w = img != NULL ? CVPixelBufferGetWidth(img) : 0;
		in_h = img != NULL ? CVPixelBufferGetHeight(img) : 0;
		node_output_dims(self, &out_w, &out_h);

		if (!from_stitcher && crop_mode == 1 && md_attach_key != NULL) {
			CFTypeRef md_raw = CMGetAttachment(sbuf, md_attach_key, NULL);
			CFDictionaryRef md = (md_raw != NULL && CFGetTypeID(md_raw) == CFDictionaryGetTypeID()) ?
			    (CFDictionaryRef)md_raw : NULL;
			CFTypeRef fc_raw = md != NULL ? CFDictionaryGetValue(md, CFSTR("FinalCropRect")) : NULL;
			bool valid = false;

			if (fc_raw != NULL && CFGetTypeID(fc_raw) == CFDictionaryGetTypeID()) {
				CFDictionaryRef fcd = (CFDictionaryRef)fc_raw;

				if (dict_get_double(fcd, CFSTR("X"), &fx) && dict_get_double(fcd, CFSTR("Y"), &fy) &&
				    dict_get_double(fcd, CFSTR("Width"), &fw) && dict_get_double(fcd, CFSTR("Height"), &fh) &&
				    fw > 0.001 && fh > 0.001 && fw <= 1.001 && fh <= 1.001 && fx >= -0.001 && fy >= -0.001) {
					valid = true;
				}
			}

			/*
			 * For non-stitcher cropMode=1 nodes (e.g. Magnifier, third-party apps), sanitize only
			 * missing/NaN or uncropped {0,0,1,1} FinalCropRect when aspect differs from output.
			 * StillImage (4032x3024 -> 4032x3024) has matching aspect and is left 100% untouched.
			 */
			bool swapped = (rot == 90 || rot == 270);
			double base_x = valid ? fx : 0.0, base_y = valid ? fy : 0.0;
			double base_w = valid ? fw : 1.0, base_h = valid ? fh : 1.0;
			double crop_in_w = (double)in_w * base_w;
			double crop_in_h = (double)in_h * base_h;
			double eff_w = swapped ? crop_in_h : crop_in_w;
			double eff_h = swapped ? crop_in_w : crop_in_h;
			bool trivial_full = valid && fw > 0.99 && fh > 0.99;
			bool aspect_diff = (eff_w > 0 && eff_h > 0 && out_w > 0 && out_h > 0) &&
			    fabs((eff_w / eff_h) - ((double)out_w / (double)out_h)) > 0.02 * ((double)out_w / (double)out_h);

			if (!valid || (trivial_full && aspect_diff)) {
				double cx = base_x + base_w * 0.5;
				double cy = base_y + base_h * 0.5;
				double cw = base_w, ch = base_h;

				if (eff_w > 0 && eff_h > 0 && out_w > 0 && out_h > 0) {
					double eff_ar = eff_w / eff_h;
					double out_ar = (double)out_w / (double)out_h;

					if (eff_ar > out_ar) {
						double keep = out_ar / eff_ar;
						if (swapped) {
							ch *= keep;
						} else {
							cw *= keep;
						}
					} else if (eff_ar < out_ar) {
						double keep = eff_ar / out_ar;
						if (swapped) {
							cw *= keep;
						} else {
							ch *= keep;
						}
					}
				}
				fx = cx - cw * 0.5;
				fy = cy - ch * 0.5;
				if (fx < 0.0) fx = 0.0;
				if (fy < 0.0) fy = 0.0;
				fw = cw;
				fh = ch;

				CFMutableDictionaryRef new_md = md != NULL ?
				    CFDictionaryCreateMutableCopy(NULL, 0, md) :
				    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
				CFMutableDictionaryRef rect_dict = CFDictionaryCreateMutable(NULL, 4,
				    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

				if (new_md != NULL && rect_dict != NULL) {
					dict_put_double(rect_dict, CFSTR("X"), fx);
					dict_put_double(rect_dict, CFSTR("Y"), fy);
					dict_put_double(rect_dict, CFSTR("Width"), fw);
					dict_put_double(rect_dict, CFSTR("Height"), fh);
					CFDictionarySetValue(new_md, CFSTR("FinalCropRect"), rect_dict);
					CMSetAttachment(sbuf, md_attach_key, new_md, kCMAttachmentMode_ShouldPropagate);
				}
				if (rect_dict != NULL) CFRelease(rect_dict);
				if (new_md != NULL) CFRelease(new_md);
			}
		}
	}
	original_transfer_render(self, sel, sbuf, input);
	if (sbuf != NULL) {
		log_transfer_once(self, crop_mode, rot, raw_rot, raw_fh, raw_fv,
		    in_w, in_h, out_w, out_h, fx, fy, fw, fh, from_stitcher);
	}
}

/*
 * Single-IFE multi-cam passthrough for BWSlaveFrameSynchronizerNode: on Qualcomm hardware with one
 * active CSI stream at a time, slave cameras produce 0 frames while the active master streams at 30 fps.
 * Apple's stock BWSlaveFrameSynchronizerNode holds/drops master frames waiting for synchronized slave
 * frames, blacking out Back Triple Camera, Back Video, and Magnifier. Forwarding each incoming frame
 * directly to [self output] lets every active back camera stream through immediately.
 */
static void
slave_sync_render(id self, __unused SEL sel, CMSampleBufferRef sbuf, __unused id input)
{
	static bool said;
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil && sbuf != NULL) {
		if (!said) {
			said = true;
			say("darwin: cameracaptured: BWSlaveFrameSynchronizerNode single-IFE passthrough active\n");
		}
		((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sbuf);
	}
}

/*
 * Bump MiniIOSurface's seed before BWImageQueueSinkNode hands a GPU-rotated NV12 surface to backboardd:
 * VTPixelRotationSessionRotateImage (VTMTSComputeFunction) writes the 2-buffer preview pool purely via
 * Metal compute without CPU IOSurfaceLock/Unlock, so IOSurfaceGetSeed() otherwise stays constant after
 * frame 1 and ArcturusEngine's GPU YCbCr->UBWC RGBA8 converter caches frame 1 forever. Locking/unlocking
 * with kIOSurfaceLockAvoidSync advances shared()->seed without GPU stalls or CPU cache flushes.
 */
static void
image_queue_render(id self, SEL sel, CMSampleBufferRef sbuf, id input)
{
	if (sbuf != NULL && cv_get_iosurface != NULL && iosurf_lock != NULL && iosurf_unlock != NULL) {
		CVImageBufferRef img = CMSampleBufferGetImageBuffer(sbuf);
		void *surf = img != NULL ? cv_get_iosurface(img) : NULL;

		if (surf != NULL && iosurf_lock(surf, DARWIN_IOSURFACE_LOCK_AVOID_SYNC, NULL) == 0) {
			iosurf_unlock(surf, DARWIN_IOSURFACE_LOCK_AVOID_SYNC, NULL);
		}
	}
	original_iq_render(self, sel, sbuf, input);
}

static void
preview_path(void)
{
	IMP set_mc, set_pass, rotation, fh, fv, xfer_render, iq_render;
	CFStringRef *md = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");

	md_attach_key = md != NULL ? *md : NULL;
	cv_get_iosurface = (cv_get_surf_fn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetIOSurface");
	iosurf_lock = (iosurf_lock_fn)dlsym(RTLD_DEFAULT, "IOSurfaceLock");
	iosurf_unlock = (iosurf_lock_fn)dlsym(RTLD_DEFAULT, "IOSurfaceUnlock");
	{
		Class conn_cls = objc_getClass("FigVideoCaptureConnectionConfiguration");
		Method mw = conn_cls ? class_getInstanceMethod(conn_cls, sel_registerName("outputWidth")) : NULL;
		Method mh = conn_cls ? class_getInstanceMethod(conn_cls, sel_registerName("outputHeight")) : NULL;

		if (types_are(mw, "i@:") && types_are(mh, "i@:")) {
			original_conn_output_width = (conn_dim_fn)method_getImplementation(mw);
			original_conn_output_height = (conn_dim_fn)method_getImplementation(mh);
			method_setImplementation(mw, (IMP)conn_output_width);
			method_setImplementation(mh, (IMP)conn_output_height);
		} else {
			say("darwin: cameracaptured: no FigVideoCaptureConnectionConfiguration outputWidth/outputHeight: left alone\n");
		}
	}
	if (replace("BWNodeInput", "setMediaConfiguration:forAttachedMediaKey:", "v@:@@",
	    (IMP)input_set_media_cfg, &set_mc)) {
		original_input_set_media_cfg = (set_media_cfg_fn)set_mc;
	}
	if (replace("BWPixelTransferNode", "setPassesBuffersThroughWhenPossible:", "v@:B",
	    (IMP)transfer_set_pass, &set_pass)) {
		original_transfer_set_pass = (flip_fn)set_pass;
	}
	replace("BWSlaveFrameSynchronizerNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)slave_sync_render, NULL);
	if (replace("BWPreviewStitcherNode", "setRotationDegrees:", "v@:i", (IMP)stitcher_set_rotation, &rotation)) {
		original_stitcher_rotation = (rotation_fn)rotation;
	}
	if (replace("BWPreviewStitcherNode", "setFlipHorizontal:", "v@:B", (IMP)stitcher_set_flip_h, &fh)) {
		original_stitcher_flip_h = (flip_fn)fh;
	}
	if (replace("BWPreviewStitcherNode", "setFlipVertical:", "v@:B", (IMP)stitcher_set_flip_v, &fv)) {
		original_stitcher_flip_v = (flip_fn)fv;
	}
	replace("BWPreviewStitcherNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)stitcher_render, NULL);
	if (replace("BWPixelTransferNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)transfer_render, &xfer_render)) {
		original_transfer_render = (render_fn)xfer_render;
	}
	if (replace("BWImageQueueSinkNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)image_queue_render, &iq_render)) {
		original_iq_render = (render_fn)iq_render;
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;

	if (done || objc_getClass("FigFlashlightLocal") == NULL || objc_getClass("BWFigCaptureDeviceVendor") == NULL) {
		return;
	}
	done = true;
	if (torch >= 0) {
		flashlight_init();
	}
	if (camera) {
		camera_init();
	}
}

__attribute__((constructor)) static void
capture_init(void)
{
	torch = open("/dev/darwin-torch", O_WRONLY);
	camera = access("/dev/darwin-camera", F_OK) == 0;
	if (torch < 0 && !camera) {
		return;                 /* neither a flashlight (torch=3) nor a camera (cam=5) in the kernel: Apple's code */
	}
	_dyld_register_func_for_add_image(image_added);
}
