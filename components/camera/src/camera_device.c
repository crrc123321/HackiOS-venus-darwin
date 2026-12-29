/*
 * The phone's cameras as Darwin's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libdarwin-media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in Darwin 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/darwin-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("darwin: camera: ..."), once per property.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <ctype.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "camera_isp.h"

void darwin_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

void
darwin_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "darwin: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
}
#define say darwin_camera_say

/* ---- CoreMedia's derived objects, as Darwin 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct sync_group_class {
	uint64_t        version;                /* 1: BWFigCaptureSynchronizedStreamsGroup stop falls back to stopping streams */
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CMBaseClassID (*sync_group_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_super_wide;     /* kFigCapturePortType_BackFacingSuperWideCamera */
static CFStringRef port_telephoto;      /* kFigCapturePortType_BackFacingTelephotoCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	sync_group_class_id = dlsym(RTLD_DEFAULT, "FigCaptureSynchronizedStreamsGroupGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingSuperWideCamera");
	port_super_wide = port != NULL ? *port : CFSTR("PortTypeBackSuperWide");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingTelephotoCamera");
	port_telephoto = port != NULL ? *port : CFSTR("PortTypeBackTelephoto");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[300] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
#ifdef DARWIN_IOS27
	{ "ModuleInfo", "Collection", "ReadOnly" },             /* (cameras[].module_sensor_id) */
#endif
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
	/* Required by BWFigVideoCaptureStream init when the stream belongs to a SynchronizedStreamsGroup. */
	{ "SynchronizedStreamsSecondaryStreamConfiguration", "Collection", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
}, sync_group_props[] = {
	{ "SupportedStreams", "Collection", "ReadOnly" },
	{ "SynchronizationPrimaryStream", "Object", "ReadWrite" },
	{ "ActiveStreams", "Collection", "ReadWrite" },
	{ "PrimaryStreamConfiguration", "Collection", "ReadWrite" },
	{ "PrimaryStreamConfigurationSupportedKeys", "Collection", "ReadOnly" },
	{ "BaseZoomFactorsByPortType", "Collection", "ReadWrite" },
	{ "Extrinsics", "Collection", "ReadOnly" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/*
 * A stream format as the plist's matches it (csu_resolveFormatIndexForNamedStreamFormat): the sensor's
 * size, the frame rate ("MaxFrameRate", compared exactly), SIFR ("SIFREnabled", iOS 26/27), the front-end
 * scaler's output where the plist's format is an FES one; and the crop the picture is taken from (0: all
 * of the sensor), which the scalers' and the still image's native sizes are as well.
 */
struct fmt {
	int             width, height, fps;
	bool            sifr;
	int             fes_width, fes_height, crop_width, crop_height;
};
#define FORMATS 4

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
format(const struct fmt *spec, bool binned, double fov)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;
	int sensor_width = spec->width, sensor_height = spec->height, max_fps = spec->fps;
	int crop_width = spec->crop_width ? spec->crop_width : sensor_width;
	int crop_height = spec->crop_height ? spec->crop_height : sensor_height;
	int scaler_width = spec->fes_width ? spec->fes_width : crop_width;
	int scaler_height = spec->fes_height ? spec->fes_height : crop_height;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(crop_width));
	put(f, "SensorCropHeight", number_i(crop_height));
	put(f, "PreGDCSensorCropWidth", number_i(crop_width));
	put(f, "PreGDCSensorCropHeight", number_i(crop_height));
	put(f, "PostGDCCropWidth", number_i(crop_width));
	put(f, "PostGDCCropHeight", number_i(crop_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(crop_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(crop_height));
	/* (iOS 26/27: what the plist's format is matched on besides the sizes and the frame rate) */
	if (spec->sifr) {
		put(f, "SIFREnabled", CFRetain(kCFBooleanTrue));
	}
	if (spec->fes_width) {
		put(f, "FrontEndScalerOutputWidth", number_i(spec->fes_width));
		put(f, "FrontEndScalerOutputHeight", number_i(spec->fes_height));
	}

	put(outputs, "PrimaryScaler", output_info(scaler_width, scaler_height));
	put(outputs, "SecondaryScaler", output_info(scaler_width, scaler_height));
	put(outputs, "StillImage", output_info(crop_width, crop_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
	bool            said_lock;
	CMBaseObjectRef obj;            /* owning object (unretained back-pointer for still_queue lifetime) */
};

static void let_go(struct output *out);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        24              /* allows true 10x+ digital zoom on Wide in multi-cam (1x sits at 2.0x) */
#define MAX_STREAMS     4

/* Set while D431 Back Triple / Dual-Wide synchronized streams group is driving multi-cam zoom. */
static bool sync_group_active;

enum cam_role {
	CAM_BACK_WIDE = 0,
	CAM_BACK_ULTRA = 1,
	CAM_BACK_TELE = 2,
	CAM_FRONT = 3,
};

/*
 * Native D431 (iPhone 11 Pro Max) 4-stream camera definitions matching CMCapture's
 * D431/AVCaptureSession.plist and D431/CameraSetup.plist:
 *   - PortTypeBack          (0x0503, AF):        Xiaomi Mi 11 S5KHMX wide (6016x4512 hardware 2x2 binned)
 *   - PortTypeBackSuperWide (0x0372, fixed):     Xiaomi Mi 11 OV13B10 ultra-wide (4208x3120)
 *   - PortTypeBackTelephoto (0x0356, AF):        Xiaomi Mi 11 S5K5E9YX04 telemacro (2592x1944)
 *   - PortTypeFront         (0x0514, fixed):     Xiaomi Mi 11 S5K3T2 front (2592x1940 hardware 2x2 binned)
 *
 * Each stream exposes 4 formats in priority order:
 *   [0] Photo (full-res 4:3, no FES)
 *   [1] Photo FES companion / Video-4by3-Medium-Resolution (4:3 StillImage 4032x3024!)
 *   [2] Video-FullSensor-FES-30 (16:9 1080p/720p video)
 *   [3] Video-60 / Video-30 (16:9 4K video)
 * Putting [1] (4:3 crop) before [2] (16:9 crop) guarantees Photo FES resolution gets 4032x3024 4:3
 * stills instead of 16:9 4224x2376 stills while Video-FullSensor-FES-30 still matches [2] by SensorCrop.
 */
static const struct camera {
	enum cam_role   role;
	bool            front;
	bool            has_actuator;   /* ModuleActuatorID = 1 if true, 0 if fixed-focus (matches D431 CameraSetup.plist) */
	const char      *name, *unique_id;
	double          focal_length, f_number, pixel_size, fov;
	struct fmt      formats[FORMATS];
	uint32_t        module_sensor_id;
	double          base_zoom;
} cameras[] = {
#ifdef DARWIN_IOS27
	{ CAM_BACK_WIDE, false, true, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0",
	  4.25, 1.8, 1.4, 68.0,
	  { { 4224, 3168, 60, true, 0, 0, 4032, 3024 },
	    { 4224, 3168, 30, true, 2304, 1728, 4032, 3024 },
	    { 4224, 3168, 30, true, 2304, 1728, 4224, 2376 },
	    { 4224, 2384, 60, true, 0, 0, 4224, 2376 } },
	  0x0503, 1.0 },
	{ CAM_BACK_ULTRA, false, false, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:5",
	  1.54, 2.4, 1.0, 120.0,
	  { { 4224, 3024, 30, true, 0, 0, 4032, 3024 },
	    { 4224, 3024, 30, true, 2304, 1648, 4032, 3024 },
	    { 4224, 3024, 30, true, 2304, 1648, 4224, 2376 },
	    { 4224, 2384, 60, true, 0, 0, 4224, 2376 } },
	  0x0372, 1.0 },
	{ CAM_BACK_TELE, false, true, "Back Telephoto Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:2",
	  6.0, 2.0, 1.0, 41.0,
	  { { 4224, 3024, 30, true, 0, 0, 4032, 3024 },
	    { 4224, 3024, 30, true, 2304, 1648, 4032, 3024 },
	    { 4224, 3024, 30, true, 2304, 1648, 4224, 2376 },
	    { 4224, 2384, 60, true, 0, 0, 4224, 2376 } },
	  0x0356, 1.0 },
	{ CAM_FRONT, true, false, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1",
	  2.71, 2.2, 1.0, 70.0,
	  { { 4032, 3024, 30, true, 0, 0, 4032, 3024 },
	    { 4032, 3024, 30, true, 2112, 1584, 4032, 3024 },
	    { 4032, 3024, 30, true, 2112, 1584, 4032, 2268 },
	    { 4032, 2272, 30, true, 0, 0, 4032, 2268 } },
	  0x0514, 1.0 },
#else
	{ CAM_BACK_WIDE, false, true, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0",
	  4.0, 1.8, 1.22, 65.0,
	  { { 4032, 3024, 30 }, { 4224, 2376, 60 } }, 0, 1.0 },
	{ CAM_FRONT, true, false, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1",
	  2.87, 2.2, 1.0, 70.0,
	  { { 3088, 2320, 30 }, { 3840, 2160, 30 } }, 0, 1.0 },
#endif
};

static uint32_t
back_ultra_of(const struct darwin_camera_frame *head)
{
	return head->darwin_ultra_p1 != 0 ? (uint32_t)(head->darwin_ultra_p1 - 1) : DARWIN_CAMERA_NONE;
}

static uint32_t
back_macro_of(const struct darwin_camera_frame *head)
{
	return head->darwin_macro_p1 != 0 ? (uint32_t)(head->darwin_macro_p1 - 1) : DARWIN_CAMERA_NONE;
}

static bool macro_scene_active;
static bool macro_routing_active;       /* true while native Auto-Macro routes PortTypeBackSuperWide to Telemacro */
static unsigned macro_reset_gen;

/* Physical kernel sensor index mapped to each logical D431 stream role (graceful fallback to wide). */
static uint32_t
sensor_of(const struct camera *camera, const struct darwin_camera_frame *head)
{
	switch (camera->role) {
	case CAM_FRONT:
		return head->darwin_front != DARWIN_CAMERA_NONE ? head->darwin_front : head->darwin_back;
	case CAM_BACK_ULTRA: {
		if (__atomic_load_n(&macro_routing_active, __ATOMIC_ACQUIRE)) {
			uint32_t m = back_macro_of(head);
			if (m != DARWIN_CAMERA_NONE) {
				return m;
			}
		}
		uint32_t u = back_ultra_of(head);
		return u != DARWIN_CAMERA_NONE ? u : head->darwin_back;
	}
	case CAM_BACK_TELE: {
		uint32_t m = back_macro_of(head);
		return m != DARWIN_CAMERA_NONE ? m : head->darwin_back;
	}
	case CAM_BACK_WIDE:
	default:
		return head->darwin_back;
	}
}

struct stream {
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	unsigned        still_af_wait;  /* frames waited for active AF sweep to settle before capturing still */
	int             format_index;
	double          min_fps, max_fps;
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	float           zoom_asked;     /* ...and the ZoomFactor itself, in the graph's units */
	float           exposure_bias;  /* ExposureBias in EV stops [-3, +3] */
	const struct camera *camera;
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	bool            wanted;         /* reserved or started by the graph (guarded by hw_lock) */
	bool            worker_done;    /* mirrored from shared hw_worker on fault/stop for tests */
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	int             torch;
	uint64_t        frames, stills_given;
	uint32_t        stills_pending;         /* photographs on their own queue, not made yet (still_queue) */
	CMBaseObjectRef obj;                    /* owning CMBaseObjectRef (stream_create) */
};

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static bool
is_back_sync_stream(const struct stream *s)
{
	return s != NULL && !s->camera->front;
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "ModuleInfo") && s->camera->module_sensor_id != 0) {
		CFMutableDictionaryRef info = (CFMutableDictionaryRef)new_dict();

		put(info, "sensorID", number_i(s->camera->module_sensor_id));
		/*
		 * With a sensor known, the motion processing (FigMotionProcessingUtilities) asks the module's lens,
		 * focus actuator and stabilisation integrator as well, and fails the stream's start without them
		 * ("lensIDcf && actuatorIDcf && integratorIDcf", -12783: the session never ran). The tuning's
		 * FocalLengthCharacterization knows lens 1 with actuator 1 on the back camera, and lens 1 with none
		 * (a fixed focus) on the front one.
		 */
		put(info, "ModuleLensID", number_i(1));
		put(info, "ModuleActuatorID", number_i(s->camera->has_actuator ? 1 : 0));
		put(info, "ModuleIntegratorID", number_i(1));
		value = info;
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) {
		value = number_f(0);
	} else if (key_is(key, "ExposureBias")) {
		/* FigImageControl_SetExposureBias encodes ExposureBias as Q8 linear gain: round(256 * 2^EV). */
		value = number_i((int64_t)llround(256.0 * pow(2.0, s->exposure_bias)));
	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. For each output whose colour space the node has set
		 * (0 is "unset"; 1 is sRGB, Rec. 709 primaries and transfer with the 601 matrix), the
		 * pixel buffer attachments of that colour space must equal this property's entry for the
		 * output, key for key. On iOS 26/27 the still image output always has one (sRGB, the iPhone
		 * 11's 12 MP format uses packed 10-bit stills), and with no entry for it every start of the
		 * session failed there (BWMultiStreamCameraSourceNode.m:15630, err -12780: some 160 tries a
		 * run, the preview black, no photograph): H10ISP gives an entry for every output, as here --
		 * the attachments this stream's buffers carry (see deliver()), its only colour space.
		 */
		CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();
		const void *keys[] = { kCVImageBufferColorPrimariesKey, kCVImageBufferYCbCrMatrixKey, kCVImageBufferTransferFunctionKey };
		const void *values[] = { kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferYCbCrMatrix_ITU_R_601_4,
					 kCVImageBufferTransferFunction_ITU_R_709_2 };
		CFDictionaryRef one = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		for (int i = 0; i < OUTPUTS; i++) {
			put(all, output_names[i], CFRetain(one));
		}
		put(all, "IntermediateTap", CFRetain(one));
		CFRelease(one);
		value = all;
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom_asked > 0 ? s->zoom_asked : s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation") || key_is(key, "FlashMode")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor") || key_is(key, "HighCurrentTorchEnabled") ||
	    key_is(key, "DeferAdditionOfAttachments")) {
		value = CFRetain(kCFBooleanFalse);
	} else if (key_is(key, "AEMaxGain")) {
		/*
		 * Listed in the supported properties, so asked for with IfSupported: at the stream's start, where an
		 * error is a failure (iOS 26/27). The format's own limits: 64x the most gain, 1x the least, the
		 * longest exposure a fifteenth of a second, and the frame rate the format's.
		 */
		value = number_f(64);
	} else if (key_is(key, "AEMinGain")) {
		value = number_f(1);
	} else if (key_is(key, "MaxIntegrationTime")) {
		value = number_i(1000000 / 15);
	} else if (key_is(key, "MaximumAllowedFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "SynchronizedStreamsSecondaryStreamConfiguration")) {
		/*
		 * Required by -[BWFigVideoCaptureStream initWithCaptureStream:...]: reads
		 * PrimaryToSecondaryFrameRateRatio (1 = same frame rate) whenever the stream is part of a
		 * FigCaptureSynchronizedStreamsGroup. Without this key in SupportedPropertiesDictionary,
		 * BWFigVideoCaptureStream init fails with -12783 on all back streams (triple & single).
		 */
		CFMutableDictionaryRef cfg = (CFMutableDictionaryRef)new_dict();

		put(cfg, "PrimaryToSecondaryFrameRateRatio", number_i(1));
		value = cfg;
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static void torch_set(struct stream *s, CFTypeRef value);

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/* AFWindowParams: the first window, as fractions of the frame; none (or not one) is the middle */
static void
af_window(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	double x0, y0, width, height;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0) {
		w = CFArrayGetValueAtIndex(value, 0);
	}
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || !((width = dict_number(w, "width", 0)) > 0) ||
	    !((height = dict_number(w, "height", 0)) > 0)) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	x0 = dict_number(w, "hStart", 0) / 1000;
	y0 = dict_number(w, "vStart", 0) / 1000;
	/* (at most the whole frame: isp_sharpness() takes fractions of it, and a NaN start is its left or top) */
	width = width > 1000 ? 1 : width / 1000;
	height = height > 1000 ? 1 : height / 1000;
	x0 = isnan(x0) ? 0 : x0;
	y0 = isnan(y0) ? 0 : y0;
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

static void
merge_dict_entry(const void *key, const void *value, void *context)
{
	CFDictionarySetValue((CFMutableDictionaryRef)context, key, value);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		s->format_index = (int)i;
		{
			static unsigned fmt_said;
			if (fmt_said++ < 16) {
				say("stream: %s format %lld", s->camera->name, (long long)i);
			}
		}
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		/*
		 * Convert CMCapture's ZoomFactor into sensor digital crop (>= 1.0). In D431 synchronized
		 * multi-cam sessions, Camera.app Photo UI 1x sends ZoomFactor=2.00 (and 2x sends 4.00);
		 * normalizing Wide (and Auto-Macro-routed SuperWide) by 2.00 matches Video mode's uncropped
		 * 1.00x sensor FOV at UI 1x instead of adding an unintended 1.10x crop. Single-camera
		 * sessions keep base=1.0.
		 */
		double base = s->camera->base_zoom > 0 ? s->camera->base_zoom : 1.0;

		if (__atomic_load_n(&sync_group_active, __ATOMIC_ACQUIRE)) {
			if (s->camera->role == CAM_BACK_WIDE) {
				base = 2.0;
			} else if (s->camera->role == CAM_BACK_ULTRA) {
				base = __atomic_load_n(&macro_routing_active, __ATOMIC_ACQUIRE) ? 2.0 : 1.0;
			} else if (s->camera->role == CAM_BACK_TELE) {
				base = 3.8117;
			}
		}

		zoom = !(zoom >= 1) ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		s->zoom_asked = (float)zoom;
		zoom = zoom / base;
		zoom = !(zoom >= 1) ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: %s zoom %.2fx asked, %.2fx of the sensor", s->camera->name, s->zoom_asked, zoom);
		}
		s->zoom = (float)zoom;
		return 0;
	}
	if (key_is(key, "ExposureBias")) {
		/*
		 * FigImageControl_SetExposureBias (CMCapture) sends Q8 linear gain: round(256 * 2^EV) in [1, 65535],
		 * where 256 = 0.0 EV (1.0x), 512 = +1.0 EV, 128 = -1.0 EV.
		 */
		double raw = 256.0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &raw);
		}
		double ev = (isfinite(raw) && raw > 0.0) ? log2(raw / 256.0) : 0.0;
		ev = ev < -3.0 ? -3.0 : ev > 3.0 ? 3.0 : ev;
		if (fabs(ev - s->exposure_bias) >= 0.05) {
			say("stream: %s exposure bias %.2f EV (raw %.0f)", s->camera->name, ev, raw);
		}
		s->exposure_bias = (float)ev;
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = fps;
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (values[i] != NULL && CFGetTypeID(values[i]) == CFDictionaryGetTypeID()) {
					if (out->config != NULL && !CFDictionaryContainsKey(values[i], CFSTR("BufferPool"))) {
						/*
						 * iOS 27 scheme 4 (prepareForStillImageCaptureWithFirmwareStillImageOutput...)
						 * sends partial VideoOutputConfigurations updates (e.g. RetainedBufferCount)
						 * right before StillImageCaptureNow. Merge into the existing config instead of
						 * replacing it so the graph's BufferPool is preserved.
						 */
						CFMutableDictionaryRef merged = CFDictionaryCreateMutableCopy(NULL, 0, out->config);

						if (merged != NULL) {
							CFDictionaryApplyFunction(values[i], merge_dict_entry, merged);
							CFRelease(out->config);
							out->config = merged;
						}
					} else {
						if (out->config != NULL) {
							CFRelease(out->config);
						}
						let_go(out);
						out->config = CFRetain(values[i]);
					}
				} else {
					if (out->config != NULL) {
						CFRelease(out->config);
					}
					let_go(out);
					out->config = NULL;
				}
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				/*
				 * CMCapture clears a stream output's handler by passing kCFNull ([NSNull null])
				 * under "PixelBufferHandler". Treat kCFNull as NULL so deliver() never invokes
				 * _OBJC_CLASS_$___NSCFType as a block pointer (SIGBUS).
				 */
				if (h != NULL && (h == kCFNull || CFGetTypeID(h) == CFNullGetTypeID())) {
					h = NULL;
				}
				if (out->handler != NULL) {
					CFRelease(out->handler);
				}
				out->handler = h != NULL ? (void *)CFRetain(h) : NULL;
			}
		}
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		pthread_mutex_lock(&s->lock);
		s->stills_wanted++;
		pthread_mutex_unlock(&s->lock);
		say_once("stream: a photograph asked for", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		torch_set(s, value);
		return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
		} else if (key_is(key, "LockAFNow")) {
			s->af_locked = true;
		} else if (key_is(key, "AutoFocusMode")) {
			/*
			 * CMCapture sends LockAFNow -> AFWindowParams -> AutoFocusMode="AutoFocusModeMatrix"
			 * on Photo mode entry/resume to configure continuous AF without sending ContinuousAutoFocusNow.
			 * Unlock AF on any automatic mode so Photo mode keeps focusing smoothly.
			 */
			char mode[64] = "";

			if (value != NULL && CFGetTypeID(value) == CFStringGetTypeID() &&
			    CFStringGetCString(value, mode, sizeof(mode), kCFStringEncodingUTF8) &&
			    strstr(mode, "Manual") == NULL && strstr(mode, "Locked") == NULL) {
				s->af_locked = false;
			}
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->af_locked = false;
			s->af_now = true;
		}
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/* the flashlight: TorchLevel (0 to 1) as thousandths to the kernel's /dev/darwin-torch (torch=3) */
static void
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	uint32_t thousandths;

	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	if (s->torch < 0) {
		s->torch = open("/dev/darwin-torch", O_WRONLY);
	}
	if (s->torch < 0 || write(s->torch, &thousandths, sizeof(thousandths)) != (ssize_t)sizeof(thousandths)) {
		say("the flashlight at %u of 1000 NOT TAKEN (no /dev/darwin-torch)", thousandths);
	} else {
		say("the flashlight at %u of 1000", thousandths);
	}
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct darwin_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	volatile uint32_t done;         /* pieces finished (see the wait after dispatch_apply_f) */
	volatile uint64_t busy;         /* the pieces' time, summed (against the job's own: how many cores it had) */
	volatile uint64_t cpu_ns;       /* ...and the processor time they had (the rest of `busy' was waiting for a core) */
};

static uint64_t render_wall, render_busy, render_cpu_ns;   /* (the moving picture's jobs since the last "timing:" line) */

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;
	uint64_t t0 = mach_absolute_time(), c0 = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->format == PF_BGRA) {
		isp_render_bgra(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end);
	} else if (j->still) {
		isp_render_still_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else {
		isp_render_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end,
		    j->format == PF_420V);
	}
	__atomic_fetch_add(&j->busy, mach_absolute_time() - t0, __ATOMIC_RELAXED);
	__atomic_fetch_add(&j->cpu_ns, clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - c0, __ATOMIC_RELAXED);
	__atomic_fetch_add(&j->done, 1, __ATOMIC_RELEASE);
}

static CVPixelBufferRef
output_buffer(struct stream *s, struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL) {
#ifdef __APPLE__
		/*
		 * Fallback for iOS 27 scheme 4 StillImage when BWMultiStreamCameraSourceNode defers
		 * StillImage pool creation (no BufferPool key in out->config): allocate an IOSurface-backed
		 * CVPixelBuffer directly at the configured StillImage dimensions and pixel format.
		 */
		if (strcmp(out->name, "StillImage") == 0) {
			const struct fmt *fmt = &s->camera->formats[s->format_index >= 0 && s->format_index < FORMATS ? s->format_index : 0];
			uint32_t w = (uint32_t)(fmt->crop_width ? fmt->crop_width : (fmt->width ? fmt->width : 4032));
			uint32_t h = (uint32_t)(fmt->crop_height ? fmt->crop_height : (fmt->height ? fmt->height : 3024));
			uint32_t pf = PF_420F;

			if (out->config != NULL) {
				double cw = dict_number(out->config, "Width", 0);
				double ch = dict_number(out->config, "Height", 0);
				double cpf = dict_number(out->config, "PixelFormat", 0);

				if (cw >= 64 && ch >= 64) {
					w = (uint32_t)cw;
					h = (uint32_t)ch;
				}
				if (cpf == PF_420F || cpf == PF_420V || cpf == PF_BGRA) {
					pf = (uint32_t)cpf;
				}
			}
			CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0,
			    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			const void *keys[] = { kCVPixelBufferIOSurfacePropertiesKey };
			const void *vals[] = { empty };
			CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 1,
			    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			CVReturn cr = CVPixelBufferCreate(NULL, w, h, pf, attrs, &pb);

			if (attrs != NULL) CFRelease(attrs);
			if (empty != NULL) CFRelease(empty);
			if (cr == kCVReturnSuccess && pb != NULL) {
				if (!out->said_shape) {
					out->said_shape = true;
					say("%s: allocated fallback IOSurface pixel buffer (%ux%u %c%c%c%c)",
					    out->name, w, h, pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255);
				}
				return pb;
			}
		}
#else
		(void)s;
#endif
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess && i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so)", out->name,
			    (unsigned long long)out->refused);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct darwin_camera_frame *f, const struct isp_stats *st, CFStringRef port,
    const struct stream *st_of)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(f->time), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i(256));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	md_put(m, MD_AF_STATUS, number_i(0));
	md_put(m, MD_FOCUSING, number_i(0));
	md_put(m, MD_AE_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AE_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, CFRetain(kCFBooleanTrue));
	md_put(m, MD_AWB_LOCKED, CFRetain(kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(kCFBooleanFalse));
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	/* (in the units it asked in: keep the requested zoom so stale in-flight ISP frames do not bounce the dial) */
	{
		double base = st_of != NULL && st_of->camera->base_zoom > 0 ? st_of->camera->base_zoom : 1, asked = st_of != NULL ? st_of->zoom_asked : 0;
		double applied = asked > 0 ? asked : isp->zoom * base;

		md_put(m, MD_ZOOM, number_f(applied));
	}
	/* Tag synchronized multi-cam streams as primary with monotonic capture ID for single-IFE graphs. */
	if (st_of != NULL && is_back_sync_stream(st_of)) {
		CFDictionarySetValue(m, CFSTR("SynchronizedStreamsIsPrimaryStream"), kCFBooleanTrue);
		CFNumberRef cid = number_i((int64_t)f->sequence);
		if (cid != NULL) {
			CFDictionarySetValue(m, CFSTR("SynchronizedStreamsCaptureID"), cid);
			CFRelease(cid);
		}
	}
	return m;
}

/* a locked buffer's planes, as render_piece() writes them: each there, with the rows and the bytes of a row drawn */
static bool
planes_drawable(CVPixelBufferRef pb, uint32_t pf, uint32_t width, uint32_t height)
{
	if (pf == PF_BGRA) {
		return CVPixelBufferGetBaseAddress(pb) != NULL && CVPixelBufferGetBytesPerRow(pb) >= 4 * (size_t)width;
	}
	return CVPixelBufferGetPlaneCount(pb) >= 2 && CVPixelBufferGetBaseAddressOfPlane(pb, 0) != NULL &&
	    CVPixelBufferGetBaseAddressOfPlane(pb, 1) != NULL && CVPixelBufferGetBytesPerRowOfPlane(pb, 0) >= width &&
	    CVPixelBufferGetBytesPerRowOfPlane(pb, 1) >= ((size_t)width + 1) / 2 * 2 && CVPixelBufferGetHeightOfPlane(pb, 0) >= height &&
	    CVPixelBufferGetHeightOfPlane(pb, 1) >= ((size_t)height + 1) / 2;
}

struct nr_job {
	const uint8_t   *src;
	size_t          src_stride;
	uint8_t         *dst;
	size_t          dst_stride;
	uint32_t        w, h, pieces;
	int             thr;
	bool            vertical, wide_tap, is_uv, copy_only;
};

static void
nr_piece(void *context, size_t i)
{
	struct nr_job *j = context;
	uint32_t y0 = (uint32_t)((uint64_t)j->h * i / j->pieces);
	uint32_t y1 = (uint32_t)((uint64_t)j->h * (i + 1) / j->pieces);

	if (j->copy_only) {
		size_t rb = j->is_uv ? (size_t)j->w * 2 : (size_t)j->w;

		for (uint32_t y = y0; y < y1; y++) {
			memcpy(j->dst + (size_t)y * j->dst_stride, j->src + (size_t)y * j->src_stride, rb);
		}
	} else if (j->is_uv) {
		isp_denoise_nv12_uv_pass(j->src, j->src_stride, j->dst, j->dst_stride, j->w, j->h, y0, y1,
		    j->thr, j->vertical, j->wide_tap);
	} else {
		isp_denoise_nv12_y_pass(j->src, j->src_stride, j->dst, j->dst_stride, j->w, j->h, y0, y1,
		    j->thr, j->vertical, j->wide_tap);
	}
}

/*
 * Run 8-core parallel edge-preserving Luma (Y) and Chroma (UV) bilateral NR on an NV12 pixel buffer
 * in ordinary RAM (line-copied from/to the IOSurface so uncached GPU pages are never read/written
 * byte-at-a-time). Zero divisions; adds only ~2-3 ms on 1654x1240 Preview and ~20 ms on 4032x3024 Still.
 */
static void
deliver_denoise_nv12(CVPixelBufferRef pb, uint32_t width, uint32_t height, float eff_gain, bool is_still,
    uint32_t pieces, dispatch_qos_class_t qos)
{
	if (!isfinite(eff_gain) || eff_gain < 1.8f || width < 4 || height < 4) {
		return;
	}
	bool do_y = eff_gain >= 2.2f;
	uint32_t uv_w = (width + 1) / 2, uv_h = (height + 1) / 2;
	size_t y_bytes = (size_t)width * height;
	size_t uv_rb = (size_t)uv_w * 2;
	size_t uv_bytes = uv_rb * uv_h;
	size_t plane_bytes = (do_y && y_bytes > uv_bytes) ? y_bytes : uv_bytes;
	uint8_t *scratch = malloc(plane_bytes * 2);

	if (scratch == NULL) {
		return;
	}
	uint8_t *a = scratch, *b = scratch + plane_bytes;
	dispatch_queue_t q = dispatch_get_global_queue(qos, 0);

	if (do_y) {
		uint8_t *y_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
		size_t y_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
		int y_thr = eff_gain >= 8.5f ? 32 : eff_gain >= 4.5f ? 22 : 14;
		struct nr_job cj = { y_plane, y_stride, a, width, width, height, pieces, 0, false, false, false, true };
		struct nr_job hj = { a, width, b, width, width, height, pieces, y_thr, false, is_still, false, false };
		struct nr_job vj = { b, width, y_plane, y_stride, width, height, pieces, y_thr, true, is_still, false, false };

		dispatch_apply_f(pieces, q, &cj, nr_piece);
		dispatch_apply_f(pieces, q, &hj, nr_piece);
		dispatch_apply_f(pieces, q, &vj, nr_piece);
	}
	{
		uint8_t *uv_plane = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
		size_t uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
		bool tap7 = eff_gain >= 4.5f;
		int jthr = eff_gain >= 8.5f ? 80 : eff_gain >= 4.5f ? 56 : 36;
		struct nr_job cj = { uv_plane, uv_stride, a, uv_rb, uv_w, uv_h, pieces, 0, false, false, true, true };
		struct nr_job hj = { a, uv_rb, b, uv_rb, uv_w, uv_h, pieces, jthr, false, tap7, true, false };
		struct nr_job vj = { b, uv_rb, uv_plane, uv_stride, uv_w, uv_h, pieces, jthr, true, tap7, true, false };

		dispatch_apply_f(pieces, q, &cj, nr_piece);
		dispatch_apply_f(pieces, q, &hj, nr_piece);
		dispatch_apply_f(pieces, q, &vj, nr_piece);
	}
	free(scratch);
}

/* True: a picture went to the output (no buffer free, or one of a shape this does not draw: false) */
static bool
deliver(struct stream *s, struct output *out, const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata, pthread_mutex_t *lock, dispatch_qos_class_t qos)
{
	CVPixelBufferRef pb = NULL;
	const char *name;
	bool is_still;
	uint32_t pf, width, height;

	/*
	 * (LOCK: the stream's, taken here for the graph's pool and for its handler and nothing else, the picture made
	 * without it -- a photograph made on its own queue, the frames going on meanwhile; NULL: the caller holds it)
	 */
	if (lock != NULL) {
		pthread_mutex_lock(lock);
		pb = s->graph_running && out->handler != NULL && out->config != NULL ? output_buffer(s, out) : NULL;
		name = out->name;
		pthread_mutex_unlock(lock);
	} else {
		pb = output_buffer(s, out);
		name = out->name;
	}
	if (pb == NULL) {
		return false;
	}
	is_still = strcmp(name, "StillImage") == 0;
	pf = CVPixelBufferGetPixelFormatType(pb);
	width = (uint32_t)CVPixelBufferGetWidth(pb);
	height = (uint32_t)CVPixelBufferGetHeight(pb);
	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA)) {
		if (lock != NULL) {
			pthread_mutex_lock(lock);
		}
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
		if (lock != NULL) {
			pthread_mutex_unlock(lock);
		}
		CVPixelBufferRelease(pb);
		return false;
	}
	/*
	 * (the planes the pieces will write, there and as large as they are drawn: a buffer that cannot be locked,
	 * or whose planes are not, would have them write through a null or short plane -- it is let go, and the frame
	 * is not given to this output)
	 */
	bool locked = CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess;

	if (!locked || !planes_drawable(pb, pf, width, height)) {
		if (lock != NULL) {
			pthread_mutex_lock(lock);
		}
		if (!out->said_lock) {
			out->said_lock = true;
			say("%s: a %ux%u buffer %s: frames not given to it", name, width, height,
			    locked ? "with a plane missing or too small" : "that cannot be locked");
		}
		if (lock != NULL) {
			pthread_mutex_unlock(lock);
		}
		if (locked) {
			CVPixelBufferUnlockBaseAddress(pb, 0);
		}
		CVPixelBufferRelease(pb);
		return false;
	}

	struct render_job job = { isp, f, raw, pb, pf, width, height, 8, is_still && pf != PF_BGRA };
	uint64_t began = mach_absolute_time();

	dispatch_apply_f(job.pieces, dispatch_get_global_queue(qos, 0), &job, render_piece);
	/*
	 * Under iOS 27 here the preview showed the picture in bands, the rest of each frame black, at 6.5 frames a second;
	 * with one piece the whole picture, at 0.9. The pieces now count themselves, each with a release as it ends and
	 * this thread with an acquire, and wait here if any is not done: with that the whole picture shows, at 8 a second
	 * (logs/085827-run.log in hakios-sm7325) -- and the wait was never needed, dispatch_apply_f came back with every
	 * piece done. What the bands were is then the order of the pieces' writes as the frame's next readers see them,
	 * the window server and the kernel's display reading the same pages; the release and acquire put them in order.
	 */
	for (unsigned waited = 0; __atomic_load_n(&job.done, __ATOMIC_ACQUIRE) < job.pieces && waited < 1000; waited++) {
		static int told;

		if (waited == 0 && !told) {
			told = 1;
			say("%s: dispatch_apply came back with %u of %u pieces done: the rest waited for", name,
			    __atomic_load_n(&job.done, __ATOMIC_ACQUIRE), job.pieces);
		}
		usleep(200);
	}
	if (pf != PF_BGRA) {
		float eff_gain = (f->gain_unity ? (float)f->gain / (float)f->gain_unity : 1.0f) * isp->digital;

		deliver_denoise_nv12(pb, width, height, eff_gain, job.still, job.pieces, qos);
	}
	if (!job.still) {
		render_wall += mach_absolute_time() - began;
		render_busy += __atomic_load_n(&job.busy, __ATOMIC_RELAXED);
		render_cpu_ns += __atomic_load_n(&job.cpu_ns, __ATOMIC_RELAXED);
	}
	if (job.still) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		say("%s: %ux%u made of every pixel in %.0f ms", name, width, height,
		    (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6);
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
	    kCVAttachmentMode_ShouldPropagate);

	if (metadata != NULL) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}

	CMTime pts = CMClockMakeHostTimeFromSystemUnits(f->time);
	bool sent = true;

	if (lock != NULL) {
		pthread_mutex_lock(lock);
		sent = s->graph_running && out->handler != NULL;
	}
	if (sent) {
		((pixel_buffer_handler)out->handler)(pb, pts);
		/*
		 * The moving picture's buffers are kept for HELD frames after they are given. The preview's pool
		 * would otherwise hand a buffer straight back -- the graph lets go of it as soon as it has passed
		 * it on -- while it is still on its way to the screen (the preview sink, Camera.app's image queue,
		 * the window server copying it), and the next frame drawn into it showed as bands of two frames,
		 * torn across. Kept, they make the pool take others. (One kept was not enough.)
		 */
		if (!is_still) {
			if (out->held[out->held_next] != NULL) {
				CVPixelBufferRelease(out->held[out->held_next]);
			}
			out->held[out->held_next] = pb;
			out->held_next = (out->held_next + 1) % HELD;
		} else {
			CVPixelBufferRelease(pb);
		}
		if (out->delivered++ == 0) {
			say("%s: the first picture given (%ux%u %c%c%c%c)", name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
	} else {
		CVPixelBufferRelease(pb);
	}
	if (lock != NULL) {
		pthread_mutex_unlock(lock);
	}
	return sent;
}

/*
 * A photograph made on a queue of its own: the whole sensor, every pixel demosaiced, 4224x2376 -- made on the
 * frames' thread it held them up; run at user-initiated QoS on its own serial queue while holding a retain on
 * the stream object so preview frames keep running and a stop/finalize never frees the stream mid-render.
 */
struct still_job {
	CMBaseObjectRef obj;
	struct stream *s;
	struct output *out;
	struct isp isp;
	struct darwin_camera_frame f;
	uint8_t *raw;
	CFDictionaryRef metadata;
};

static void
still_work(void *context)
{
	struct still_job *j = context;

	if (deliver(j->s, j->out, &j->isp, &j->f, j->raw, j->metadata, &j->s->lock, QOS_CLASS_USER_INITIATED)) {
		say("the photograph is given (%llu so far)", (unsigned long long)__atomic_add_fetch(&j->s->stills_given, 1, __ATOMIC_RELAXED));
	}
	free(j->raw);
	if (j->metadata != NULL) {
		CFRelease(j->metadata);
	}
	__atomic_sub_fetch(&j->s->stills_pending, 1, __ATOMIC_RELEASE);
	if (j->obj != NULL) {
		CFRelease(j->obj);
	}
	free(j);
}

/* (the frame's thread, holding the stream's lock: false if it could not be queued -- then made here, as before) */
static bool
still_queue(struct stream *s, struct output *out, const struct isp *isp, const struct darwin_camera_frame *f, const uint8_t *raw,
    CFDictionaryRef metadata)
{
	static dispatch_queue_t q;
	static dispatch_once_t once;
	size_t bytes = (size_t)f->stride * f->height;
	struct still_job *j = calloc(1, sizeof(*j));

	dispatch_once(&once, ^{
		q = dispatch_queue_create("darwin-camera-still", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
	});
	if (j == NULL || q == NULL || (j->raw = malloc(bytes)) == NULL) {
		free(j);
		return false;
	}
	memcpy(j->raw, raw, bytes);
	j->obj = s->obj != NULL ? (CMBaseObjectRef)CFRetain(s->obj) : NULL;
	j->s = s;
	j->out = out;
	j->isp = *isp;
	j->isp.tuning = NULL;   /* isp_render_still_nv12 uses ccm/lsc/wb/gamma directly; never retain live tuning ptr */
	j->f = *f;
	j->metadata = metadata != NULL ? CFRetain(metadata) : NULL;
	__atomic_add_fetch(&s->stills_pending, 1, __ATOMIC_ACQUIRE);
	dispatch_async_f(q, j, still_work);
	return true;
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct darwin_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not DARWIN_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. Each place is measured two frames after
 * the lens was told to go there (it settles in less than one). The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle has been a good deal less sharp or quite differently lit for a second, and then until
 * the picture has kept still for a third of one: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
/*
 * VCM actuator DAC direction on Mi 11 (AK7377 on Wide S5KHMX, DW9800 on Telemacro S5K5E9YX04):
 *   AF_NEAR (16)  = physical infinity / distant focus stop (low coil current)
 *   AF_FAR  (768) = physical close-up / macro focus stop (high coil current; >700 approaches LDO5 limit)
 * (Legacy constant names AF_NEAR/AF_FAR are kept as-is for host tests.)
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE };
#define AF_NEAR         16              /* (off the infinity stop at 0) */
#define AF_FAR          768             /* (close-up stop; near 1023 the PM8008i's LDO5 said over-current) */
#define AF_STEP         48
#define AF_FINE         12

/*
 * Smart macro auto-switch thresholds (calibrated for 0-10 cm on Xiaomi Mi 11 S5KHMX AK7377 <-> DW9800):
 *   - Normal indoor / far focus on Wide AK7377 sits at 280..360; 15-20 cm sits at ~420..440 (sharp);
 *   - At 0-10 cm (at or inside S5KHMX's ~10 cm optical MFD), Wide either:
 *       (1) focuses at close-up DAC >= 500 with real contrast (sharpness >= 0.012) [~8-10 cm], OR
 *       (2) drives to the close-up stop (DAC >= 640) on a lit scene (level >= 15, sharpness >= 0.002)
 *           with close-up contrast higher than normal-distance sweep (160..420) by > 1.15x [~0-8 cm
 *           sub-MFD where S5KHMX cannot focus sharply, e.g. AF=760 sharpness=0.003 vs far=0.0012].
 *     Requiring level >= 15 and near > far * 1.15 prevents dark/covered lenses (0.000) and flat walls
 *     from false-triggering or ping-ponging.
 *   - On Telemacro, pulling away past ~10 cm pins DW9800 <= 180, settles <= 260 blurry (< 0.025), or
 *     finishes a full sweep globally blurry (< 0.012) -> return directly to Wide (sensor 3 -> 0).
 *   - If user tapped Apple's yellow flower OFF (staying on Wide), macro_scene_active clears once Wide
 *     focuses sharply at normal distance (<= 440, sharpness >= 0.035) so the slashed flower hides cleanly.
 */
#define MACRO_ENTER_HIGH_DAC    500
#define MACRO_ENTER_MIN_SHARP   0.012f
#define MACRO_ENTER_STOP_DAC    640
#define MACRO_ENTER_STOP_SHARP  0.002f
#define MACRO_ENTER_BLUR_DAC    450
#define MACRO_EXIT_LOW_DAC      180
#define MACRO_EXIT_BLUR_DAC     260
#define MACRO_EXIT_BLUR_SHARP   0.025f
#define MACRO_EXIT_FLAT_SHARP   0.012f
#define MACRO_WIDE_CLEAR_DAC    440
#define MACRO_WIDE_CLEAR_SHARP  0.035f
#define MACRO_ENTER_FRAMES      4       /* ~0.16 s settled 0-10 cm close-up -> fast flower popup */
#define MACRO_EXIT_FRAMES       10      /* ~0.40 s settled >10 cm -> clean return to Wide */
#define MACRO_COOLDOWN_FRAMES   30      /* ~1.2 s hysteresis to prevent lens ping-ponging */

bool
darwin_camera_macro_scene(void)
{
	return __atomic_load_n(&macro_scene_active, __ATOMIC_ACQUIRE);
}

void
darwin_camera_set_macro_routing(bool active)
{
	__atomic_store_n(&macro_routing_active, active, __ATOMIC_RELEASE);
}

void
darwin_camera_macro_reset(void)
{
	__atomic_store_n(&macro_scene_active, false, __ATOMIC_RELEASE);
	__atomic_store_n(&macro_routing_active, false, __ATOMIC_RELEASE);
	__atomic_add_fetch(&macro_reset_gen, 1, __ATOMIC_RELEASE);
}

struct af {
	int             state;
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	unsigned        wait;           /* frames before the next measurement */
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to;
	float           best_sharpness;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	unsigned        unlike, steady, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	bool            escalated;      /* climb already escalated to a full sweep for this blur event */
	bool            sweep_done;     /* most recent search completed a full sweep */
	float           sweep_inf_sharp, sweep_near_sharp; /* max sharpness in 160..420 (far) vs 640..768 (near) */
	bool            sweep_near_rising;                 /* true when close-up stop is sharper than far range */
	float           sum_sharpness, sum_level;
	unsigned        measured;
	unsigned        tick;           /* (frames while watching: a measurement every 4th) */
};

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct darwin_camera_command c = { .command = DARWIN_CAMERA_FOCUS };

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	c.a = af->at < af->target ? (af->target - af->at > AF_STEP ? af->at + AF_STEP : af->target) :
	    (af->at - af->target > AF_STEP ? af->at - AF_STEP : af->target);
	af->at = c.a;
	/*
	 * The lens settles in a few milliseconds; what is spoilt is the frame being exposed while it moved
	 * (written at a frame's end, the next one's exposure has begun): one frame let go by before a
	 * measurement, none on the way.
	 */
	af->wait = af->at == af->target ? 1 : 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_frame(int device, struct af *af, const struct darwin_camera_frame *f, const uint8_t *raw, const float window[4], bool locked)
{
	float level, sharpness;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == DARWIN_CAMERA_NO_FOCUS) {
		return;
	}
	if (af->at == 0 && af->target == 0) {
		af->at = af->target = f->focus;         /* (where the kernel put it) */
	}
	if (af->wait > 0) {
		af->wait--;
		return;
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	/*
	 * In focus and watching for the scene to change, every 4th frame is enough to see it (an eighth of a second):
	 * measuring every one took 3.8 ms of each frame on the phone, 28.11. A focus being looked for measures every frame.
	 */
	if (af->state == AF_WATCH && !af->now && (++af->tick & 3) != 0) {
		return;
	}
	sharpness = isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * 0.6f && level > af->level * 0.7f &&
		    level < af->level * 1.4f)) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 3) {
			return;
		}
		af->state = AF_STEADY;
		af->steady = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < 0.15f * af->last_sharpness && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady < 4 && !af->now) {
			return;
		}
		af->now = false;
		af->sweep_done = false;
		af->sweep_near_rising = false;
		if (af->sweep) {
			af->sweep = false;
			af->escalated = true;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->sweep_inf_sharp = 0;
			af->sweep_near_sharp = 0;
			af->worse = 0;
			af->steps = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);     /* (walked there a step at a time) */
			return;
		}
		af->state = AF_CLIMB;
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->way = af->at + AF_STEP > AF_FAR ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * AF_STEP;
		bool end = next < AF_NEAR || next > AF_FAR;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else {
			af->worse++;
		}
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * AF_STEP;
		if (!af->turned && af->best == af->start && next >= AF_NEAR && next <= AF_FAR) {
			/* not sharper that way at all: the other way, from where it started */
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af_go(device, af, (uint32_t)next);
			return;
		}
		if (!af->escalated && af->best_sharpness < 0.015f) {
			/* Climb stalled on a flat out-of-focus plateau: run one full travel sweep. */
			af->escalated = true;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->sweep_inf_sharp = 0;
			af->sweep_near_sharp = 0;
			af->worse = 0;
			af->steps = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep: %u %.4f", af->at, sharpness);
		if (af->at >= 160 && af->at <= 420 && sharpness > af->sweep_inf_sharp) {
			af->sweep_inf_sharp = sharpness;
		}
		if (af->at >= 640 && sharpness > af->sweep_near_sharp) {
			af->sweep_near_sharp = sharpness;
		}
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->worse = 0;
		} else if (af->best_sharpness >= 0.10f && sharpness < af->best_sharpness * 0.65f) {
			/* Only early-stop past a strong real contrast peak, never on a transient motion spike. */
			af->worse++;
		}
		if (af->worse < 2 && (int)af->at + af->way * AF_STEP >= AF_NEAR && (int)af->at + af->way * AF_STEP <= AF_FAR) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
			return;
		}
		af->sweep_done = true;
		af->sweep_near_rising = (af->sweep_near_sharp >= 0.0014f &&
		    af->sweep_near_sharp > af->sweep_inf_sharp * 1.15f);
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + 2 * AF_FINE > AF_FAR ? AF_FAR : af->best + 2 * AF_FINE;
		af_go(device, af, af->best > 2 * AF_FINE + AF_NEAR ? af->best - 2 * AF_FINE : AF_NEAR);
		return;
	case AF_FINE_SEARCH:
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + AF_FINE <= af->fine_to) {
			af_go(device, af, af->at + AF_FINE);
			return;
		}
		af->state = AF_SETTLE;
		af_go(device, af, af->best);
		return;
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike = 0;
		/*
		 * Allow future blur events to re-sweep if we focused cleanly OR if the sweep peak was a
		 * transient hand-motion spike that vanished on settle (< 30% of best_sharpness).
		 */
		if (sharpness >= 0.02f || (af->best_sharpness > 0.02f && sharpness < af->best_sharpness * 0.30f)) {
			af->escalated = false;
		}
		say("focus: the lens at %u after %u moves (sharpness %.3f)", af->at, af->steps, sharpness);
		return;
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<chip>.isp, components/camera/tools/camtuning.py: the chip in lower case) */
static void
load_tuning(struct isp *isp, const struct darwin_camera_frame *f)
{
	char chip[sizeof(f->chip) + 1] = "", path[96];

	for (size_t i = 0; i < sizeof(f->chip) && f->chip[i] != '\0'; i++) {
		chip[i] = (char)tolower((unsigned char)f->chip[i]);
	}
	snprintf(path, sizeof(path), "/darwin/fw/camera-%s.isp", chip);
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", f->chip, path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", chip, path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

/* a frame's header as the one its buffer was sized by: whatever the buffer's size and the ISP's reading follow from */
static bool
same_shape(const struct darwin_camera_frame *f, const struct darwin_camera_frame *head)
{
	return f->header_bytes == head->header_bytes && f->sensor == head->sensor && f->format == head->format &&
	    f->width == head->width && f->height == head->height && f->stride == head->stride;
}

/*
 * The kernel's camera has had a fault (EIO): it stays off for the rest of the run (sys/board/camera.h), so no worker is
 * made again -- each would fail at once, at every RequestStreams -- and the graph's start is told so.
 */
static bool kernel_fault;

/*
 * Single shared hardware frame pump for /dev/darwin-camera.
 *
 * Qualcomm's IFE-lite RDI0 streams one physical CSI sensor at a time, while D431's Back Triple Camera
 * activates up to 3 logical streams (PortTypeBack, PortTypeBackSuperWide, PortTypeBackTelephoto) in a
 * FigCaptureSynchronizedStreamsGroup. A single worker thread reads /dev/darwin-camera and delivers
 * frames to whichever logical stream is currently selected as `hw_active_stream' (by the sync group's
 * PrimaryStreamConfiguration/ActiveStreams, or by single-camera stream_begin).
 *
 * Lock hierarchy (deadlock-free):
 *   hw_lock -> active_lock (leaf, never held across pthread_join or I/O)
 *   hw_worker NEVER acquires hw_lock; it only takes active_lock briefly to snapshot hw_active_stream.
 *   device_finalize joins hw_worker BEFORE releasing d->streams so every stream in all_streams[] stays
 *   alive for the entire lifetime of hw_worker.
 */
static CMBaseObjectRef all_streams[MAX_STREAMS];
static int num_streams;
static pthread_mutex_t hw_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t active_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t hw_thread;
static bool hw_worker_started;
static bool hw_running;
static CMBaseObjectRef hw_active_stream;        /* unretained; owned by device->streams while hw_worker runs */
static CMBaseObjectRef hw_sync_primary;         /* current PrimaryStream requested by sync group */

/* Per-physical-sensor ISP/AF state saved across lens switches so AE/AWB/AF snap cleanly on return. */
#define MAX_PHYS_SENSORS 8
struct sensor_state {
	bool            valid;
	float           wb[3];
	bool            wb_ready;
	float           digital;
	float           lux, cct;
	uint32_t        exposure_lines, gain, frame_lines;
	uint32_t        af_at;
	bool            has_af;
};

static CMBaseObjectRef
hw_get_active(void)
{
	CMBaseObjectRef o;

	pthread_mutex_lock(&active_lock);
	o = hw_active_stream;
	if (o != NULL) {
		CFRetain(o);
	}
	pthread_mutex_unlock(&active_lock);
	return o;
}

static void
hw_set_active(CMBaseObjectRef o)
{
	pthread_mutex_lock(&active_lock);
	hw_active_stream = o;
	pthread_mutex_unlock(&active_lock);
}

static void
hw_mark_workers_done(void)
{
	/* Mirror worker termination to each stream's worker_done for fault/lifecycle observability. */
	pthread_mutex_lock(&active_lock);
	for (int i = 0; i < num_streams; i++) {
		if (all_streams[i] != NULL) {
			__atomic_store_n(&stream_of(all_streams[i])->worker_done, true, __ATOMIC_RELEASE);
		}
	}
	pthread_mutex_unlock(&active_lock);
}

static void *
hw_worker(void *context)
{
	(void)context;
	struct darwin_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	struct sensor_state cache[MAX_PHYS_SENSORS];
	uint8_t *buffer = NULL;
	size_t bytes = 0;
	uint32_t tuned_for = ~0u;
	uint32_t switching_to = ~0u;
	unsigned switch_wait = 0;
	unsigned macro_dwell = 0, macro_cooldown = 0;
	unsigned last_macro_gen = __atomic_load_n(&macro_reset_gen, __ATOMIC_ACQUIRE);
	float lux = -1, cct = -1;
	struct af af = { 0 };
	int device = open(DARWIN_CAMERA_DEVICE, O_RDWR), failures = 0;

	memset(cache, 0, sizeof(cache));
	pthread_setname_np("darwin-camera");
	/*
	 * The frames' pump, at the interface's QoS: as a plain thread (timeshare 31) it was the first to go without a core when
	 * a photograph's processing and the window server took all there were -- read() held up 190 ms, seven frames of the
	 * preview lost at a time (28.11); its pictures' pieces were the interface's already
	 */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	if (device < 0) {
		if (errno == EIO) {
			__atomic_store_n(&kernel_fault, true, __ATOMIC_RELEASE);
		}
		say("no %s (%s): no frames", DARWIN_CAMERA_DEVICE, strerror(errno));
		hw_mark_workers_done();
		return NULL;
	}
	isp_init(&isp);
	/* (where a frame's time goes, said every 60 frames: the read, the statistics and exposure, the focus, each output) */
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	uint64_t t_read = 0, t_stats = 0, t_af = 0, t_out[OUTPUTS] = { 0 }, n_out[OUTPUTS] = { 0 }, t_wait = 0, window_start = 0, window_frames = 0;
	uint64_t mark = mach_absolute_time();

	while (__atomic_load_n(&hw_running, __ATOMIC_ACQUIRE) && failures < 5) {
		CMBaseObjectRef active = hw_get_active();
		struct stream *s = active != NULL ? stream_of(active) : NULL;
		ssize_t n;

		if (s == NULL) {
			usleep(2000);
			continue;
		}
		if (buffer == NULL) {
			n = read(device, &head, sizeof(head));
			if (n != (ssize_t)sizeof(head)) {
				CFRelease(active);
				failures += n < 0 && errno == EAGAIN ? 0 : 1;
				if (n < 0 && errno == EIO) {
					say("the kernel's camera has had a fault: no frames");
					__atomic_store_n(&kernel_fault, true, __ATOMIC_RELEASE);
					break;
				}
				continue;
			}
			uint32_t want = sensor_of(s->camera, &head);

			if (head.sensor != want) {
				if (switching_to != want || ++switch_wait >= 30) {
					struct darwin_camera_command sc = { .command = DARWIN_CAMERA_SENSOR, .a = want, .b = ~0u };

					switching_to = want;
					switch_wait = 0;
					say("switching sensor %u -> %u (%s)", head.sensor, want, s->camera->name);
					(void)write(device, &sc, sizeof(sc));
				}
				CFRelease(active);
				continue;
			}
			switching_to = ~0u;
			switch_wait = 0;
			if (head.header_bytes < sizeof(head) || head.header_bytes > 4096 || !isp_frame_readable(&head) ||
			    (uint64_t)head.stride * head.height > (64u << 20)) {
				CFRelease(active);
				failures++;
				continue;
			}
			bytes = head.header_bytes + (size_t)head.stride * head.height;
			buffer = malloc(bytes);
			if (buffer == NULL) {
				CFRelease(active);
				say("no memory for a frame of %zu bytes", bytes);
				break;
			}
			say("frames of %ux%u from the kernel (sensor %u: %s)", head.width, head.height, head.sensor, s->camera->name);
			CFRelease(active);
			continue;
		}
		uint64_t r0 = mach_absolute_time();
		n = read(device, buffer, bytes);
		uint64_t r1 = mach_absolute_time();
		const struct darwin_camera_frame *f = (const void *)buffer;

		if (n >= (ssize_t)sizeof(head) && !same_shape(f, &head)) {
			say("the kernel's frames changed shape (%ux%u, camera %u): sized again", f->width, f->height, f->sensor);
			free(buffer);
			buffer = NULL;
			CFRelease(active);
			continue;
		}
		if (n != (ssize_t)bytes) {
			CFRelease(active);
			if (n < 0 && errno == EIO) {
				say("the kernel's camera has had a fault: no more frames");
				__atomic_store_n(&kernel_fault, true, __ATOMIC_RELEASE);
				break;
			}
			failures += n < 0 && errno == EAGAIN ? 0 : 1;
			continue;
		}
		failures = 0;

		/* Re-check active stream after blocking read() in case PrimaryStream changed mid-frame. */
		CFRelease(active);
		active = hw_get_active();
		s = active != NULL ? stream_of(active) : NULL;
		if (s == NULL) {
			continue;
		}

		uint32_t want_sensor = sensor_of(s->camera, f);
		if (f->sensor != want_sensor) {
			/* Save outgoing sensor ISP/AF state before switching physical sensor. */
			if (f->sensor < MAX_PHYS_SENSORS && tuned_for == f->sensor) {
				struct sensor_state *st_save = &cache[f->sensor];

				st_save->valid = true;
				memcpy(st_save->wb, isp.wb, sizeof(st_save->wb));
				st_save->wb_ready = isp.wb_ready;
				st_save->digital = isp.digital;
				st_save->lux = lux;
				st_save->cct = cct;
				st_save->exposure_lines = f->exposure_lines;
				st_save->gain = f->gain;
				st_save->frame_lines = f->frame_lines;
				st_save->has_af = f->focus != DARWIN_CAMERA_NO_FOCUS;
				st_save->af_at = af.at;
			}
			if (switching_to != want_sensor || ++switch_wait >= 60) {
				struct darwin_camera_command sc = { .command = DARWIN_CAMERA_SENSOR, .a = want_sensor, .b = ~0u };

				say("primary stream %s: switching sensor %u -> %u", s->camera->name, f->sensor, want_sensor);
				(void)write(device, &sc, sizeof(sc));
				switching_to = want_sensor;
				switch_wait = 0;
			}
			CFRelease(active);
			continue;
		}
		switching_to = ~0u;
		switch_wait = 0;

		const uint8_t *raw = buffer + f->header_bytes;
		struct darwin_camera_command c;

		if (window_start == 0) window_start = r0;
		t_wait += r0 - mark;
		t_read += r1 - r0;
		if (f->sensor != tuned_for) {
			uint32_t macro_sensor = back_macro_of(f);

			tuned_for = f->sensor;
			macro_dwell = 0;
			load_tuning(&isp, f);
			isp.asked_lines = 0;
			isp.asked_gain = 0;
			isp.asked_frame_lines = 0;
			isp.asked = false;
			isp.max_frame_lines = 0;
			memset(&af, 0, sizeof(af));
			if (f->sensor < MAX_PHYS_SENSORS && cache[f->sensor].valid) {
				const struct sensor_state *saved = &cache[f->sensor];

				memcpy(isp.wb, saved->wb, sizeof(isp.wb));
				isp.wb_ready = saved->wb_ready;
				isp.digital = saved->digital > 0 ? saved->digital : 1.0f;
				lux = saved->lux;
				cct = saved->cct;
				if (saved->exposure_lines > 0 && saved->gain > 0) {
					struct darwin_camera_command ec = {
						.command = DARWIN_CAMERA_EXPOSURE,
						.a = saved->exposure_lines,
						.b = saved->gain,
						.c = saved->frame_lines,
					};
					(void)write(device, &ec, sizeof(ec));
				}
				if (saved->has_af && f->focus != DARWIN_CAMERA_NO_FOCUS && saved->af_at >= AF_NEAR && saved->af_at <= AF_FAR) {
					uint32_t restore_at = saved->af_at;

					/*
					 * Avoid restoring an extreme boundary position across a lens/macro switch:
					 *   - Entering Telemacro: start mid-range and run an immediate sweep;
					 *   - Returning to Wide from past-infinity (<260) or macro close-up (>=480):
					 *     start at indoor mid-far (300) and refocus immediately.
					 */
					if (macro_sensor != DARWIN_CAMERA_NONE && f->sensor == macro_sensor && restore_at <= MACRO_EXIT_BLUR_DAC) {
						restore_at = 400;
					} else if (f->sensor == f->darwin_back && (restore_at < 260 || restore_at >= MACRO_ENTER_BLUR_DAC)) {
						restore_at = 300;
						af.state = AF_STEADY;
						af.now = true;
					}
					struct darwin_camera_command fc = { .command = DARWIN_CAMERA_FOCUS, .a = restore_at };

					af.at = af.target = restore_at;
					(void)write(device, &fc, sizeof(fc));
				}
			} else {
				isp.wb_ready = false;
				isp.wb[0] = isp.wb[1] = isp.wb[2] = 1;
				isp.digital = 1.0f;
				lux = -1;
				cct = -1;
			}
			/* Always sweep DW9800 on entering Telemacro so close-up focus locks immediately. */
			if (macro_sensor != DARWIN_CAMERA_NONE && f->sensor == macro_sensor && f->focus != DARWIN_CAMERA_NO_FOCUS) {
				af.state = AF_STEADY;
				af.now = true;
				af.sweep = true;
			}
		}

		isp_measure(&isp, f, raw, &st);
		isp_awb(&isp, &st);
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		{
			float eff_zoom = s->zoom;

			if (__atomic_load_n(&sync_group_active, __ATOMIC_ACQUIRE) && s->zoom_asked > 0) {
				if (s->camera->role == CAM_BACK_WIDE) {
					eff_zoom = s->zoom_asked / 2.0f;
				} else if (s->camera->role == CAM_BACK_ULTRA) {
					eff_zoom = __atomic_load_n(&macro_routing_active, __ATOMIC_ACQUIRE) ?
					    s->zoom_asked / 2.0f : s->zoom_asked;
				} else if (s->camera->role == CAM_BACK_TELE) {
					eff_zoom = s->zoom_asked / 3.8117f;
				}
			}
			isp.zoom = eff_zoom < 1.0f ? 1.0f : eff_zoom > MAX_ZOOM ? (float)MAX_ZOOM : eff_zoom;
		}
		isp.exposure_bias = s->exposure_bias;
		isp.turned = f->upside_down;
		if (isp_ae(&isp, f, &st, &c)) {
			(void)write(device, &c, sizeof(c));
		}
		if (s->af_now) {
			s->af_now = false;
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = true;
			af.escalated = false;
		}
		uint64_t a0 = mach_absolute_time();
		t_stats += a0 - r1;
		/* Project AF ROI into the active digital-zoom crop so 2x-10x zoom focuses on what is on screen. */
		{
			float af_win[4];
			float iz = isp.zoom > 1.0f ? isp.zoom : 1.0f;

			for (int k = 0; k < 2; k++) {
				float c0 = 0.5f + (s->af_window[k] - 0.5f) / iz;
				float c1 = 0.5f + (s->af_window[k + 2] - 0.5f) / iz;

				if (c1 - c0 < 0.06f) {
					float mid = 0.5f * (c0 + c1);
					c0 = mid - 0.03f;
					c1 = mid + 0.03f;
				}
				if (c0 < 0.0f) { c1 -= c0; c0 = 0.0f; }
				if (c1 > 1.0f) { c0 -= (c1 - 1.0f); c1 = 1.0f; }
				af_win[k] = c0 < 0.0f ? 0.0f : c0;
				af_win[k + 2] = c1 > 1.0f ? 1.0f : c1;
			}
			af_frame(device, &af, f, raw, af_win, s->af_locked);
		}
		t_af += mach_absolute_time() - a0;

		/* Smart macro state machine: switch Wide -> Telemacro only on close-up focus, and back on distant focus. */
		{
			unsigned gen = __atomic_load_n(&macro_reset_gen, __ATOMIC_ACQUIRE);
			uint32_t macro_sensor = back_macro_of(f);

			if (gen != last_macro_gen) {
				last_macro_gen = gen;
				macro_dwell = 0;
				macro_cooldown = 0;
			}
			if (macro_cooldown > 0) {
				macro_cooldown--;
			} else if (macro_sensor != DARWIN_CAMERA_NONE && f->focus != DARWIN_CAMERA_NO_FOCUS &&
			    af.state == AF_WATCH && af.sharpness > 0) {
				bool active_macro = __atomic_load_n(&macro_scene_active, __ATOMIC_ACQUIRE);

				if (!active_macro && f->sensor == f->darwin_back) {
					float near_peak = af.sharpness > af.sweep_near_sharp ? af.sharpness : af.sweep_near_sharp;
					bool stop_rise = af.at >= MACRO_ENTER_STOP_DAC && af.level >= 15.0f &&
					    af.sharpness >= MACRO_ENTER_STOP_SHARP &&
					    (!af.sweep_done || near_peak > af.sweep_inf_sharp * 1.15f);
					bool wants_macro = (af.at >= MACRO_ENTER_HIGH_DAC && af.sharpness >= MACRO_ENTER_MIN_SHARP) ||
					    stop_rise ||
					    (af.sweep_done && af.at >= MACRO_ENTER_BLUR_DAC &&
					     af.level >= 15.0f && af.sweep_near_rising);

					if (wants_macro) {
						if (++macro_dwell >= MACRO_ENTER_FRAMES) {
							__atomic_store_n(&macro_scene_active, true, __ATOMIC_RELEASE);
							macro_dwell = 0;
							macro_cooldown = MACRO_COOLDOWN_FRAMES;
							say("macro: close-up detected (wide AF=%u, sharpness=%.3f, inf=%.4f, rise=%d) -> flower",
							    af.at, af.sharpness, af.sweep_inf_sharp, af.sweep_near_rising ? 1 : 0);
						}
					} else {
						macro_dwell = 0;
					}
				} else if (active_macro && f->sensor == macro_sensor) {
					bool wants_wide = (af.at <= MACRO_EXIT_LOW_DAC) ||
					    (af.at <= MACRO_EXIT_BLUR_DAC && af.sharpness < MACRO_EXIT_BLUR_SHARP) ||
					    (af.sweep_done && af.sharpness < MACRO_EXIT_FLAT_SHARP);

					if (wants_wide) {
						if (++macro_dwell >= MACRO_EXIT_FRAMES) {
							__atomic_store_n(&macro_scene_active, false, __ATOMIC_RELEASE);
							macro_dwell = 0;
							macro_cooldown = MACRO_COOLDOWN_FRAMES;
							say("macro: distant scene detected (telemacro AF=%u, sharpness=%.3f, sweep=%d) -> Wide",
							    af.at, af.sharpness, af.sweep_done ? 1 : 0);
						}
					} else {
						macro_dwell = 0;
					}
				} else if (active_macro && f->sensor == f->darwin_back) {
					/* User tapped yellow flower OFF: keep slashed flower until phone pulls away to normal focus. */
					if (af.at <= MACRO_WIDE_CLEAR_DAC && af.sharpness >= MACRO_WIDE_CLEAR_SHARP) {
						if (++macro_dwell >= MACRO_EXIT_FRAMES) {
							__atomic_store_n(&macro_scene_active, false, __ATOMIC_RELEASE);
							macro_dwell = 0;
							macro_cooldown = MACRO_COOLDOWN_FRAMES;
							say("macro: pulled away on Wide (AF=%u, sharpness=%.3f) -> clear flower",
							    af.at, af.sharpness);
						}
					} else {
						macro_dwell = 0;
					}
				} else {
					macro_dwell = 0;
				}
			} else {
				macro_dwell = 0;
			}
		}
		s->frames++;

		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port, s);

		if (metadata != NULL) {
			pthread_mutex_lock(&s->metadata_lock);
			if (s->metadata != NULL) {
				CFRelease(s->metadata);
			}
			s->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&s->metadata_lock);
		}
		pthread_mutex_lock(&s->lock);
		for (int i = 0; s->graph_running && i < OUTPUTS; i++) {
			struct output *out = &s->out[i];
			bool still = strcmp(out->name, "StillImage") == 0;

			if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
				continue;
			}
			if (still) {
				if (s->stills_wanted == 0) {
					s->still_af_wait = 0;
					continue;
				}
				/* Hold shutter briefly (up to 12 frames ~0.4 s) if contrast AF is mid-search. */
				bool af_busy = f->focus != DARWIN_CAMERA_NO_FOCUS &&
				    (af.state == AF_CLIMB || af.state == AF_SWEEP || af.state == AF_FINE_SEARCH || af.state == AF_SETTLE);
				if (af_busy && s->still_af_wait < 12) {
					s->still_af_wait++;
					continue;
				}
				s->still_af_wait = 0;
			}
			uint64_t d0 = mach_absolute_time();
			if (still && still_queue(s, out, &isp, f, raw, metadata)) {
				say("a photograph queued (%s, sensor %ux%u)", s->camera->name, f->width, f->height);
			} else if (still) {
				if (deliver(s, out, &isp, f, raw, metadata, NULL, QOS_CLASS_USER_INTERACTIVE)) {
					say("the photograph is given (%llu so far)", (unsigned long long)__atomic_add_fetch(&s->stills_given, 1,
					    __ATOMIC_RELAXED));
				} else {
					still = false;
				}
			} else {
				deliver(s, out, &isp, f, raw, metadata, NULL, QOS_CLASS_USER_INTERACTIVE);
			}
			t_out[i] += mach_absolute_time() - d0;
			n_out[i]++;
			if (still) {
				s->stills_wanted--;
			}
		}
		pthread_mutex_unlock(&s->lock);
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		mark = mach_absolute_time();
		if (++window_frames == 60) {
			double span = (double)(mark - window_start) * tb.numer / tb.denom / 1e9, k = (double)tb.numer / tb.denom / 1e6 / 60;

			say("timing: 60 frames in %.2f s (%.1f a second); a frame: waiting %.1f ms, read %.1f, statistics %.1f, focus %.1f; "
			    "pictures on %.1f cores (%.1f ms of processor a picture); %s %.1f ms x %llu, %s %.1f x %llu, %s %.1f x %llu", span,
			    60 / span, t_wait * k, t_read * k, t_stats * k, t_af * k, render_wall ? (double)render_busy / render_wall : 0.0,
			    n_out[0] ? render_cpu_ns / 1e6 / n_out[0] : 0.0,
			    output_names[0], n_out[0] ? t_out[0] * k * 60 / n_out[0] : 0.0, (unsigned long long)n_out[0], output_names[1],
			    n_out[1] ? t_out[1] * k * 60 / n_out[1] : 0.0, (unsigned long long)n_out[1], output_names[2],
			    n_out[2] ? t_out[2] * k * 60 / n_out[2] : 0.0, (unsigned long long)n_out[2]);
			window_frames = 0;
			window_start = mark;
			render_wall = render_busy = render_cpu_ns = 0;
			t_read = t_stats = t_af = t_wait = 0;
			for (int i = 0; i < OUTPUTS; i++) t_out[i] = n_out[i] = 0;
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			say("%s frame %llu: exposure %.1f ms, gain %.1fx, digital %.2fx, zoom %.2fx (asked %.2fx), green %.0f above black; WB R %.2f "
			    "B %.2f, lux %.0f, %.0f K", s->camera->name, (unsigned long long)f->sequence,
			    f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / f->gain_unity, isp.digital,
			    isp.zoom, s->zoom_asked, st.mean[1], isp.wb[0], isp.wb[2], lux, cct);
		}
		CFRelease(active);
	}
	free(buffer);
	close(device);
	if (isp.tuning != NULL) {
		free(isp.tuning->file);
		free(isp.tuning);
	}
	__atomic_store_n(&macro_scene_active, false, __ATOMIC_RELEASE);
	__atomic_store_n(&macro_routing_active, false, __ATOMIC_RELEASE);
	say("the frames stopped");
	hw_mark_workers_done();
	return NULL;
}

static void
hw_stop_locked(void)
{
	__atomic_store_n(&hw_running, false, __ATOMIC_RELEASE);
	__atomic_store_n(&sync_group_active, false, __ATOMIC_RELEASE);
	__atomic_store_n(&macro_scene_active, false, __ATOMIC_RELEASE);
	__atomic_store_n(&macro_routing_active, false, __ATOMIC_RELEASE);
	hw_set_active(NULL);
	if (hw_worker_started) {
		pthread_join(hw_thread, NULL);
		hw_worker_started = false;
	}
}

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);
	OSStatus status = 0;

	pthread_mutex_lock(&hw_lock);
	if (__atomic_load_n(&kernel_fault, __ATOMIC_ACQUIRE)) {
		static bool said;

		if (hw_worker_started) {
			hw_stop_locked();
		}
		if (!said) {
			said = true;
			say("stream: the kernel's camera has had a fault: no frames for the rest of the run");
		}
		pthread_mutex_unlock(&hw_lock);
		return ERR_NOT_AVAILABLE;
	}
	s->wanted = true;
	if (graph) {
		pthread_mutex_lock(&s->lock);
		s->graph_running = true;
		pthread_mutex_unlock(&s->lock);
		say("stream: the graph starts %s (format %d)", s->camera->name, s->format_index);
	}

	/*
	 * Choose which stream owns the single physical IFE pipeline:
	 *   - Front camera (outside back sync group) always takes ownership immediately.
	 *   - Back sync streams respect hw_sync_primary so starting secondary slave streams
	 *     in Back Triple Camera does not yank the hardware away from the primary wide lens.
	 */
	pthread_mutex_lock(&active_lock);
	CMBaseObjectRef cur = hw_active_stream;
	struct stream *cur_s = cur != NULL ? stream_of(cur) : NULL;
	bool cur_valid = cur_s != NULL && cur_s->wanted;
	if (!is_back_sync_stream(s)) {
		hw_active_stream = o;
	} else if (!cur_valid || !is_back_sync_stream(cur_s)) {
		if (hw_sync_primary != NULL && stream_of(hw_sync_primary)->wanted) {
			hw_active_stream = hw_sync_primary;
		} else {
			hw_active_stream = o;
		}
	} else if (o == hw_sync_primary) {
		hw_active_stream = o;
	}
	pthread_mutex_unlock(&active_lock);

	if (hw_worker_started && !__atomic_load_n(&s->worker_done, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&hw_lock);
		return 0;
	}
	if (hw_worker_started) {
		pthread_join(hw_thread, NULL);
		hw_worker_started = false;
	}
	for (int i = 0; i < num_streams; i++) {
		if (all_streams[i] != NULL) {
			__atomic_store_n(&stream_of(all_streams[i])->worker_done, false, __ATOMIC_RELEASE);
		}
	}
	__atomic_store_n(&hw_running, true, __ATOMIC_RELEASE);
	s->frames = 0;
	say("stream: frames begin (%s, format %d)", s->camera->name, s->format_index);
	if (pthread_create(&hw_thread, NULL, hw_worker, NULL) != 0) {
		__atomic_store_n(&hw_running, false, __ATOMIC_RELEASE);
		status = ERR_UNSUPPORTED;
	} else {
		hw_worker_started = true;
	}
	pthread_mutex_unlock(&hw_lock);
	return status;
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	return stream_begin(o, true);
}

static void
stream_stop_locked(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);
	bool was_graph = s->graph_running;

	if (s->wanted || was_graph) {
		say("stream: stop %s (%llu frames, %llu pictures given)", s->camera->name, (unsigned long long)s->frames,
		    (unsigned long long)s->out[0].delivered);
	}
	/* (a photograph still being made gets its buffer and handler as it was asked for, at most five seconds' wait) */
	for (int waited = 0; __atomic_load_n(&s->stills_pending, __ATOMIC_ACQUIRE) != 0 && waited < 5000; waited++) {
		usleep(1000);
	}
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	s->stills_wanted = 0;
	s->still_af_wait = 0;
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	pthread_mutex_unlock(&s->lock);
	s->wanted = false;

	/* Pick another running stream, or stop the shared hardware pump if no active stream remains. */
	CMBaseObjectRef next = NULL;
	bool any_graph = false;
	for (int i = 0; i < num_streams; i++) {
		CMBaseObjectRef cand = all_streams[i];

		if (cand == NULL || cand == o) {
			continue;
		}
		if (stream_of(cand)->graph_running) {
			any_graph = true;
			if (cand == hw_sync_primary || next == NULL) {
				next = cand;
			}
		} else if (!was_graph && stream_of(cand)->wanted && next == NULL) {
			next = cand;
		}
	}
	if (was_graph && !any_graph) {
		/* Session stopped: clear leftover RequestStreams reservations and power down the sensor. */
		for (int i = 0; i < num_streams; i++) {
			if (all_streams[i] != NULL) {
				stream_of(all_streams[i])->wanted = false;
			}
		}
		hw_stop_locked();
	} else if (next != NULL) {
		pthread_mutex_lock(&active_lock);
		if (hw_active_stream == o) {
			hw_active_stream = next;
		}
		pthread_mutex_unlock(&active_lock);
	} else {
		hw_stop_locked();
	}
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	pthread_mutex_lock(&hw_lock);
	stream_stop_locked(o);
	pthread_mutex_unlock(&hw_lock);
	return 0;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	pthread_mutex_lock(&hw_lock);
	stream_stop_locked(o);
	for (int i = 0; i < MAX_STREAMS; i++) {
		if (all_streams[i] == o) {
			all_streams[i] = NULL;
		}
	}
	if (hw_sync_primary == o) {
		hw_sync_primary = NULL;
	}
	pthread_mutex_unlock(&hw_lock);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			CFRelease(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
	if (s->torch >= 0) {
		close(s->torch);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<DarwinCaptureStream: %s>"), s->camera->name);
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	s->obj = o;
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	s->torch = -1;
	s->min_fps = 2;
	s->zoom = 1;
	s->zoom_asked = camera->base_zoom > 0 ? (float)camera->base_zoom : 1.0f;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	CFDictionaryRef f[FORMATS];
	int n = 0;

	for (; n < FORMATS && camera->formats[n].width != 0; n++) {
		f[n] = format(&camera->formats[n], false, camera->fov);
	}
	s->formats = CFArrayCreate(NULL, (const void **)f, n, &kCFTypeArrayCallBacks);
	s->supported = supported(stream_props, sizeof(stream_props) / sizeof(stream_props[0]));
	for (int i = 0; i < n; i++) {
		CFRelease(f[i]);
	}
	return o;
}

/* ---- FigCaptureSynchronizedStreamsGroup (D431 Back Triple Camera) ------------------------------------ */

struct sync_group {
	CFArrayRef      streams;                /* [wide, ultra, tele] (retained) */
	CMBaseObjectRef sync_primary;           /* synchronization primary stream (kept alive by streams) */
	CFArrayRef      active_streams;         /* last ActiveStreams array (retained) */
	CMBaseObjectRef primary_stream;         /* last PrimaryStream selected (unretained, in streams) */
	CFDictionaryRef base_zoom_factors;      /* BaseZoomFactorsByPortType (retained) */
	CFDictionaryRef extrinsics;             /* Extrinsics: { portA: { portB: 48-byte 3x4 identity } } */
	CFDictionaryRef supported;
	pthread_mutex_t lock;
};

static bool
sync_group_has_stream(const struct sync_group *g, CMBaseObjectRef st)
{
	if (g == NULL || g->streams == NULL || st == NULL) {
		return false;
	}
	CFIndex n = CFArrayGetCount(g->streams);
	for (CFIndex i = 0; i < n; i++) {
		if ((CMBaseObjectRef)CFArrayGetValueAtIndex(g->streams, i) == st) {
			return true;
		}
	}
	return false;
}

static OSStatus
sync_group_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct sync_group *g = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(g->supported);
	} else if (key_is(key, "SupportedStreams")) {
		value = CFRetain(g->streams);
	} else if (key_is(key, "SynchronizationPrimaryStream")) {
		pthread_mutex_lock(&g->lock);
		value = CFRetain(g->sync_primary);
		pthread_mutex_unlock(&g->lock);
	} else if (key_is(key, "ActiveStreams")) {
		pthread_mutex_lock(&g->lock);
		value = CFRetain(g->active_streams != NULL ? g->active_streams : g->streams);
		pthread_mutex_unlock(&g->lock);
	} else if (key_is(key, "PrimaryStreamConfiguration")) {
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&g->lock);
		CMBaseObjectRef p = g->primary_stream != NULL ? g->primary_stream : g->sync_primary;
		pthread_mutex_unlock(&g->lock);
		if (p != NULL) {
			put(d, "PrimaryStream", CFRetain(p));
		}
		value = d;
	} else if (key_is(key, "PrimaryStreamConfigurationSupportedKeys")) {
		/* Required by BWFigVideoCaptureSynchronizedStreamsGroup initWithSynchronizedStreamsGroup:... */
		const void *keys[] = {
			CFSTR("PrimaryStream"),
			CFSTR("SecondaryStreamConfigurationByPortType"),
			CFSTR("AutoFocusControlStream"),
			CFSTR("AutoExposureControlStream"),
			CFSTR("AutoWhiteBalanceControlStream"),
		};
		value = CFArrayCreate(NULL, keys, 5, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "BaseZoomFactorsByPortType")) {
		/* Required by BWFigVideoCaptureSynchronizedStreamsGroup initWithSynchronizedStreamsGroup:... */
		pthread_mutex_lock(&g->lock);
		value = CFRetain(g->base_zoom_factors);
		pthread_mutex_unlock(&g->lock);
	} else if (key_is(key, "Extrinsics")) {
		/*
		 * Required by BWFigVideoCaptureSynchronizedStreamsGroup init when streams do not expose
		 * per-stream CameraViewMatrix: reads 48-byte (3x4 float) rigid-transform matrices indexed
		 * by [portA][portB]. Without this key, getProperty:@"Extrinsics" returns -12783 and aborts
		 * BWFigVideoCaptureSynchronizedStreamsGroup init for all back streams (triple and single).
		 */
		value = CFRetain(g->extrinsics);
	} else {
		say_once("sync_group: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
sync_group_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct sync_group *g = derived_storage(o);

	if (key_is(key, "SynchronizationPrimaryStream")) {
		CMBaseObjectRef st = (CMBaseObjectRef)value;

		if (st != NULL && sync_group_has_stream(g, st)) {
			pthread_mutex_lock(&g->lock);
			g->sync_primary = st;
			pthread_mutex_unlock(&g->lock);
		}
		return 0;
	}
	if (key_is(key, "BaseZoomFactorsByPortType")) {
		if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			pthread_mutex_lock(&g->lock);
			if (g->base_zoom_factors != NULL) {
				CFRelease(g->base_zoom_factors);
			}
			g->base_zoom_factors = CFRetain(value);
			pthread_mutex_unlock(&g->lock);
		}
		return 0;
	}

	if (key_is(key, "ActiveStreams")) {
		if (value == NULL || CFGetTypeID(value) != CFArrayGetTypeID()) {
			return 0;
		}
		CMBaseObjectRef target = NULL;

		pthread_mutex_lock(&g->lock);
		if (g->active_streams != NULL) {
			CFRelease(g->active_streams);
		}
		g->active_streams = CFRetain(value);
		CFIndex n = CFArrayGetCount(value);
		if (n == 1) {
			CMBaseObjectRef only = (CMBaseObjectRef)CFArrayGetValueAtIndex(value, 0);

			if (sync_group_has_stream(g, only)) {
				target = only;
			}
		} else if (n > 1) {
			/* Keep current primary_stream if still active, else prefer sync_primary (wide), else [0]. */
			for (CFIndex i = 0; i < n; i++) {
				CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(value, i);

				if (st == g->primary_stream) {
					target = st;
					break;
				}
				if (st == g->sync_primary && target == NULL) {
					target = st;
				}
			}
			if (target == NULL) {
				CMBaseObjectRef first = (CMBaseObjectRef)CFArrayGetValueAtIndex(value, 0);

				if (sync_group_has_stream(g, first)) {
					target = first;
				}
			}
		}
		pthread_mutex_unlock(&g->lock);
		if (target != NULL) {
			__atomic_store_n(&sync_group_active, n > 1, __ATOMIC_RELEASE);
			pthread_mutex_lock(&hw_lock);
			hw_sync_primary = target;
			pthread_mutex_lock(&active_lock);
			if (hw_active_stream == NULL || is_back_sync_stream(stream_of(hw_active_stream))) {
				hw_active_stream = target;
			}
			pthread_mutex_unlock(&active_lock);
			pthread_mutex_unlock(&hw_lock);
		}
		return 0;
	}
	if (key_is(key, "PrimaryStreamConfiguration")) {
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		CMBaseObjectRef prim = (CMBaseObjectRef)CFDictionaryGetValue(value, CFSTR("PrimaryStream"));

		if (prim != NULL && sync_group_has_stream(g, prim)) {
			bool changed = false, multi = true;

			pthread_mutex_lock(&g->lock);
			if (g->active_streams != NULL && CFArrayGetCount(g->active_streams) <= 1) {
				multi = false;
			}
			if (g->primary_stream != prim) {
				g->primary_stream = prim;
				changed = true;
			}
			pthread_mutex_unlock(&g->lock);
			__atomic_store_n(&sync_group_active, multi, __ATOMIC_RELEASE);
			pthread_mutex_lock(&hw_lock);
			hw_sync_primary = prim;
			pthread_mutex_lock(&active_lock);
			if (stream_of(prim)->camera->role != CAM_BACK_ULTRA) {
				/* Clear macro routing atomically with stream switch so Telemacro -> Wide hops 3 -> 0 directly. */
				__atomic_store_n(&macro_routing_active, false, __ATOMIC_RELEASE);
			}
			if (hw_active_stream == NULL || is_back_sync_stream(stream_of(hw_active_stream))) {
				hw_active_stream = prim;
			}
			pthread_mutex_unlock(&active_lock);
			pthread_mutex_unlock(&hw_lock);
			if (changed) {
				say("sync_group: primary stream -> %s", stream_of(prim)->camera->name);
			}
		}
		return 0;
	}
	say_once("sync_group: set (not used)", key, value);
	return 0;
}

static OSStatus
sync_group_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
sync_group_finalize(CMBaseObjectRef o)
{
	struct sync_group *g = derived_storage(o);

	if (g->active_streams) {
		CFRelease(g->active_streams);
	}
	if (g->base_zoom_factors) {
		CFRelease(g->base_zoom_factors);
	}
	if (g->extrinsics) {
		CFRelease(g->extrinsics);
	}
	if (g->streams) {
		CFRelease(g->streams);
	}
	if (g->supported) {
		CFRelease(g->supported);
	}
}

static CFStringRef
sync_group_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<DarwinSynchronizedStreamsGroup: back triple>"));
}

static const struct base_class sync_group_base = {
	1, sizeof(struct sync_group), NULL, sync_group_invalidate, sync_group_finalize, sync_group_description,
	sync_group_copy_property, sync_group_set_property, NULL, NULL, NULL
};
static const struct sync_group_class sync_group_derived = { 1 };
static const struct vtable sync_group_vtable = { NULL, &sync_group_base, &sync_group_derived };

static CMBaseObjectRef
sync_group_create(CFAllocatorRef allocator, const CMBaseObjectRef *streams, CFIndex count)
{
	CMBaseObjectRef o = NULL;
	struct sync_group *g;

	if (sync_group_class_id == NULL || count < 2) {
		return NULL;
	}
	if (derived_create(allocator, &sync_group_vtable, sync_group_class_id(), &o) != 0 || o == NULL) {
		say("the synchronized streams group cannot be made");
		return NULL;
	}
	g = derived_storage(o);
	memset(g, 0, sizeof(*g));
	pthread_mutex_init(&g->lock, NULL);
	g->streams = CFArrayCreate(NULL, (const void **)streams, count, &kCFTypeArrayCallBacks);
	g->sync_primary = streams[0];
	g->primary_stream = streams[0];
	/* Native D431 Back Triple base zoom factors (matching AVCaptureSession.plist overrides). */
	{
		CFMutableDictionaryRef bzf = (CFMutableDictionaryRef)new_dict();
		CFNumberRef z_sw = number_f(1.0);
		CFNumberRef z_w = number_f(1.929);
		CFNumberRef z_t = number_f(3.811704);

		CFDictionarySetValue(bzf, port_super_wide, z_sw);
		CFDictionarySetValue(bzf, port_back, z_w);
		CFDictionarySetValue(bzf, port_telephoto, z_t);
		CFRelease(z_sw);
		CFRelease(z_w);
		CFRelease(z_t);
		g->base_zoom_factors = bzf;
	}
	/* 3x4 row-major identity rigid transform (48 bytes = 12 floats) for every back port pair. */
	{
		static const float identity_3x4[12] = {
			1.0f, 0.0f, 0.0f, 0.0f,
			0.0f, 1.0f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
		};
		CFDataRef id_mat = CFDataCreate(NULL, (const UInt8 *)identity_3x4, sizeof(identity_3x4));
		CFStringRef back_ports[3] = { port_back, port_super_wide, port_telephoto };
		CFMutableDictionaryRef ext = (CFMutableDictionaryRef)new_dict();

		for (int i = 0; i < 3; i++) {
			CFMutableDictionaryRef inner = (CFMutableDictionaryRef)new_dict();

			for (int j = 0; j < 3; j++) {
				CFDictionarySetValue(inner, back_ports[j], id_mat);
			}
			CFDictionarySetValue(ext, back_ports[i], inner);
			CFRelease(inner);
		}
		CFRelease(id_mat);
		g->extrinsics = ext;
	}
	g->supported = supported(sync_group_props, sizeof(sync_group_props) / sizeof(sync_group_props[0]));
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFArrayRef      sync_groups;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		value = d->sync_groups != NULL ? CFRetain(d->sync_groups) :
		    CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else if (key_is(key, "SupportedISPProcessionSessionTypes")) {
		/*
		 * (Apple's spelling.) iOS 26/27's -[BWFigCaptureDevice supportsISPProcessingSessionType:error:] asks,
		 * and an error but "not supported" fails the camera pipeline's configuration: there are none.
		 */
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				(void)stream_begin(st, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	(void)o;
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	/* Join the shared hardware worker BEFORE releasing d->streams so stream objects outlive hw_worker. */
	pthread_mutex_lock(&hw_lock);
	hw_stop_locked();
	hw_sync_primary = NULL;
	for (int i = 0; i < MAX_STREAMS; i++) {
		all_streams[i] = NULL;
	}
	num_streams = 0;
	pthread_mutex_unlock(&hw_lock);

	if (d->sync_groups) {
		CFRelease(d->sync_groups);
	}
	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<DarwinCaptureDevice: D431 quad-stream>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus darwin_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
darwin_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[MAX_STREAMS] = { NULL };
	CMBaseObjectRef group = NULL;
	struct device *d;
	int n = 0;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
#ifdef DARWIN_IOS27
	if (sync_group_class_id != NULL) {
		CFStringRef ports[4] = { port_back, port_super_wide, port_telephoto, port_front };

		for (int i = 0; i < 4; i++) {
			if ((stream[i] = stream_create(allocator, &cameras[i], ports[i])) == NULL) {
				for (int j = 0; j < i; j++) {
					CFRelease(stream[j]);
				}
				return ERR_UNSUPPORTED;
			}
		}
		n = 4;
		group = sync_group_create(allocator, stream, 3);
	} else {
		if ((stream[0] = stream_create(allocator, &cameras[0], port_back)) == NULL) {
			return ERR_UNSUPPORTED;
		}
		if ((stream[1] = stream_create(allocator, &cameras[3], port_front)) == NULL) {
			CFRelease(stream[0]);
			return ERR_UNSUPPORTED;
		}
		n = 2;
	}
#else
	if ((stream[0] = stream_create(allocator, &cameras[0], port_back)) == NULL) {
		return ERR_UNSUPPORTED;
	}
	if ((stream[1] = stream_create(allocator, &cameras[1], port_front)) == NULL) {
		CFRelease(stream[0]);
		return ERR_UNSUPPORTED;
	}
	n = 2;
#endif
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		if (group != NULL) {
			CFRelease(group);
		}
		for (int i = 0; i < n; i++) {
			CFRelease(stream[i]);
		}
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, n, &kCFTypeArrayCallBacks);
	if (group != NULL) {
		d->sync_groups = CFArrayCreate(NULL, (const void **)&group, 1, &kCFTypeArrayCallBacks);
		CFRelease(group);
	} else {
		d->sync_groups = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	}
	pthread_mutex_lock(&hw_lock);
	for (int i = 0; i < MAX_STREAMS; i++) {
		all_streams[i] = i < n ? stream[i] : NULL;
	}
	num_streams = n;
	hw_sync_primary = stream[0];
	pthread_mutex_unlock(&hw_lock);
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	for (int i = 0; i < n; i++) {
		CFRelease(stream[i]);
	}
	*out = device;
	say("the device made: %d streams%s", n, n == 4 ? " (D431 wide/ultra/tele sync group + front)" : " (back + front)");
	return 0;
}
