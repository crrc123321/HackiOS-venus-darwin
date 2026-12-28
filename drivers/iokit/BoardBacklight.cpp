// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * BoardBacklight: native AppleARMBacklight IOKit service bridging Apple's stock CoreBrightness
 * (BCAppleBacklightBrtControl, CBDisplayModuleiOS, CBABModuleiOS / AABC) directly to the board's
 * backlight driver (bsd/dev/board/backlight.c).
 *
 * Why this exists:
 *   On stock iOS, backboardd's CoreBrightness discovers the panel's backlight by matching
 *   { "IOPropertyMatch": { "backlight-control": true } } and verifying
 *   IOObjectConformsTo(service, "AppleARMBacklight"). Once bound, CoreBrightness natively owns:
 *     - Control Center and Settings -> Display & Brightness sliders (at display refresh rate)
 *     - Perceptual slider-to-nits mapping ("backlight-marketing-table")
 *     - Auto-Brightness (AABC) from the ambient light HID service ({0xff00, 0x04})
 *     - Smooth screen-on / dim / screen-off brightness fades
 *   CoreBrightness commits each frame's target luminance by calling
 *   IORegistryEntrySetCFProperty(service, "brightness-nits", SInt32(nits * 65536)) (Q16.16 nits).
 *   This driver receives those writes in AppleARMBacklight::setProperties(), maps linear luminance
 *   directly to the panel's linear DBV range (e.g. Mi 11 Samsung E4 OLED 4..2047, 0 = dark),
 *   atomically publishes the updated IODisplayParameters for readback, and hands the raw DBV to
 *   darwin_backlight_set_native() without any userland CoreBrightness swizzling.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>

extern "C" {
void darwin_backlight_set_native(uint32_t raw, uint32_t level);
void darwin_backlight_wake_hint(void);
void DarwinBacklightReady(uint32_t raw_min, uint32_t raw_max, uint32_t initial_level, bool is_dcs);
void DarwinBacklightGone(void);
}

/*
 * Luminance range in Q16.16 fixed-point nits and milli-nits for Mi 11 Samsung E4 OLED
 * (non-HBM DBV 4..2047 spans ~2.0..600.0 nits linearly; HBM above 2047 is not driven here).
 */
static const uint32_t kMinNitsQ16      = 2u << 16;          /* 2.0 nits */
static const uint32_t kMidNitsQ16      = 132u << 16;        /* 132.0 nits (50% slider) */
static const uint32_t kMaxNitsQ16      = 600u << 16;        /* 600.0 nits (DBV 2047) */
static const uint32_t kOneQ16          = 1u << 16;          /* 1.0 in Q16.16 */
static const uint32_t kMinMilliNits    = 2000u;
static const uint32_t kMaxMilliNits    = 600000u;
static const uint32_t kBrightnessMax   = 65536u;

/*
 * 101-point perceptual slider-to-nits table (0%..100%) in Q16.16 fixed-point nits:
 * smooth gamma 2.2 curve nits(p) = 2.0 + 598.0 * (p/100)^2.2 with no mid-range flat shelf,
 * matching Mi 11's Samsung E4 OLED optical response across DBV 4..2047 (50% slider = 132 nits / DBV 449).
 */
static const uint32_t kMarketingTable[101] = {
	0x00020000u, 0x00020618u, 0x00021c01u, 0x00024454u, 0x000280abu, 0x0002d238u, 0x000339f6u, 0x0003b8b7u,
	0x00044f35u, 0x0004fe15u, 0x0005c5ecu, 0x0006a742u, 0x0007a294u, 0x0008b859u, 0x0009e8fdu, 0x000b34e7u,
	0x000c9c79u, 0x000e200du, 0x000fbffcu, 0x00117c99u, 0x00135634u, 0x00154d19u, 0x00176193u, 0x001993e8u,
	0x001be45bu, 0x001e5330u, 0x0020e0a6u, 0x00238cfau, 0x00265869u, 0x0029432cu, 0x002c4d7du, 0x002f7792u,
	0x0032c1a0u, 0x00362bdcu, 0x0039b679u, 0x003d61a7u, 0x00412d99u, 0x00451a7du, 0x00492881u, 0x004d57d4u,
	0x0051a8a0u, 0x00561b12u, 0x005aaf55u, 0x005f6592u, 0x00643df2u, 0x0069389eu, 0x006e55bcu, 0x00739575u,
	0x0078f7eeu, 0x007e7d4du, 0x008425b6u, 0x0089f14eu, 0x008fe039u, 0x0095f29au, 0x009c2893u, 0x00a28247u,
	0x00a8ffd7u, 0x00afa165u, 0x00b66710u, 0x00bd50fau, 0x00c45f42u, 0x00cb9208u, 0x00d2e96au, 0x00da6586u,
	0x00e2067cu, 0x00e9cc69u, 0x00f1b769u, 0x00f9c79bu, 0x0101fd1bu, 0x010a5805u, 0x0112d876u, 0x011b7e88u,
	0x01244a58u, 0x012d3c00u, 0x0136539bu, 0x013f9144u, 0x0148f514u, 0x01527f26u, 0x015c2f94u, 0x01660676u,
	0x017003e6u, 0x017a27fdu, 0x018472d3u, 0x018ee481u, 0x01997d1eu, 0x01a43cc3u, 0x01af2388u, 0x01ba3184u,
	0x01c566cdu, 0x01d0c37cu, 0x01dc47a6u, 0x01e7f364u, 0x01f3c6cau, 0x01ffc1efu, 0x020be4eau, 0x02182fcfu,
	0x0224a2b5u, 0x02313db2u, 0x023e00dau, 0x024aec42u, 0x02580000u,
};

static uint32_t
levelToNitsQ16(uint32_t level)
{
	if (level >= 1000u) {
		return kMarketingTable[100];
	}
	uint32_t idx = level / 10u;
	uint32_t rem = level % 10u;
	uint32_t a = kMarketingTable[idx];
	uint32_t b = kMarketingTable[idx + 1u];
	return a + (uint32_t)(((uint64_t)(b - a) * rem + 5u) / 10u);
}

static uint32_t
nitsQ16ToLevel(uint32_t q16)
{
	if (q16 == 0u) {
		return 0u;
	}
	if (q16 <= kMarketingTable[0]) {
		return 0u;
	}
	if (q16 >= kMarketingTable[100]) {
		return 1000u;
	}
	uint32_t lo = 0u, hi = 100u;
	while (lo + 1u < hi) {
		uint32_t mid = (lo + hi) >> 1;
		if (kMarketingTable[mid] <= q16) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	uint32_t a = kMarketingTable[lo];
	uint32_t b = kMarketingTable[lo + 1u];
	uint32_t frac = (b > a) ? (uint32_t)(((uint64_t)(q16 - a) * 10u + ((b - a) >> 1)) / (b - a)) : 0u;
	uint32_t level = lo * 10u + frac;
	return level > 1000u ? 1000u : level;
}

static bool
setDictNumber32(OSDictionary * dict, const char * key, uint32_t value)
{
	OSNumber * num = OSNumber::withNumber((unsigned long long)value, 32);
	if (num == nullptr) {
		return false;
	}
	bool ok = dict->setObject(key, num);
	num->release();
	return ok;
}

static void
setDataU32(IOService * service, const char * key, uint32_t value)
{
	OSData * data = OSData::withBytes(&value, sizeof(value));
	if (data != nullptr) {
		service->setProperty(key, data);
		data->release();
	}
}

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

	IOLock * fLock;
	uint32_t fRawMin;
	uint32_t fRawMax;
	bool     fIsDCS;
	bool     fLoggedTakeover;
	uint32_t fCurrentMilliNits;
	uint32_t fCurrentBrightness;
	uint32_t fCurrentRaw;

	void publishDisplayParameters(uint32_t brightness, uint32_t milliNits);
	void applyNitsQ16(int32_t nitsQ16);
	void applyLinearBrightness(uint32_t value);

public:
	bool configure(uint32_t raw_min, uint32_t raw_max, uint32_t initial_level, bool is_dcs);
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static AppleARMBacklight * gBacklightService;

/*
 * Atomically replace IODisplayParameters with a freshly built immutable dictionary so concurrent
 * IORegistryEntryCreateCFProperty reads from CoreBrightness/BrightnessControl never race with
 * in-place mutation during OSSerializeBinary.
 */
void
AppleARMBacklight::publishDisplayParameters(uint32_t brightness, uint32_t milliNits)
{
	OSDictionary * params = OSDictionary::withCapacity(3);
	OSDictionary * brt = OSDictionary::withCapacity(3);
	OSDictionary * mnits = OSDictionary::withCapacity(3);
	OSDictionary * commit = OSDictionary::withCapacity(1);

	if (params != nullptr && brt != nullptr && mnits != nullptr && commit != nullptr) {
		setDictNumber32(brt, "min", 0u);
		setDictNumber32(brt, "max", kBrightnessMax);
		setDictNumber32(brt, "value", brightness);
		params->setObject("brightness", brt);

		setDictNumber32(mnits, "min", kMinMilliNits);
		setDictNumber32(mnits, "max", kMaxMilliNits);
		setDictNumber32(mnits, "value", milliNits);
		params->setObject("BrightnessMilliNits", mnits);

		setDictNumber32(commit, "reg", 0u);
		params->setObject("commit", commit);

		setProperty("IODisplayParameters", params);
	}
	OSSafeReleaseNULL(commit);
	OSSafeReleaseNULL(mnits);
	OSSafeReleaseNULL(brt);
	OSSafeReleaseNULL(params);
}

bool
AppleARMBacklight::configure(uint32_t raw_min, uint32_t raw_max, uint32_t initial_level, bool is_dcs)
{
	if (fLock == nullptr) {
		fLock = IOLockAlloc();
		if (fLock == nullptr) {
			return false;
		}
	}
	fRawMin = raw_min ? raw_min : 1u;
	fRawMax = raw_max > fRawMin ? raw_max : 2047u;
	fIsDCS = is_dcs;
	fLoggedTakeover = false;

	uint32_t initQ16 = levelToNitsQ16(initial_level > 1000u ? 1000u : initial_level);
	fCurrentMilliNits = (uint32_t)(((uint64_t)initQ16 * 1000u + 32768u) >> 16);
	fCurrentBrightness = (uint32_t)(((uint64_t)(initial_level > 1000u ? 1000u : initial_level) * kBrightnessMax + 500u) / 1000u);
	fCurrentRaw = UINT32_MAX;

	setProperty("backlight-control", kOSBooleanTrue);
	setProperty("Built-In", kOSBooleanTrue);

	/* Calibration dictionary read by CBBacklightNode::getBacklightCalibrationParser: and BCAppleBacklightBrtControl. */
	OSDictionary * cal = OSDictionary::withCapacity(7);
	if (cal != nullptr) {
		setDictNumber32(cal, "lMinProduct", kMinNitsQ16);
		setDictNumber32(cal, "lMidProduct", kMidNitsQ16);
		setDictNumber32(cal, "lMaxProduct", kMaxNitsQ16);
		setDictNumber32(cal, "lMinPanel", kMinNitsQ16);
		setDictNumber32(cal, "lMidPanel", kMidNitsQ16);
		setDictNumber32(cal, "lMaxPanel", kMaxNitsQ16);
		setDictNumber32(cal, "milliAmps2NitsScaleFactor", kOneQ16);
		setProperty("backlight-calibration-parameters", cal);
		cal->release();
	}

	/* Fixed-point Q16.16 nits properties read by BCAppleBacklightBrtControl::initWithService: and Display.m. */
	setDataU32(this, "LminProduct", kMinNitsQ16);
	setDataU32(this, "LmidProduct", kMidNitsQ16);
	setDataU32(this, "LmaxProduct", kMaxNitsQ16);
	setDataU32(this, "user-accessible-max-nits", kMaxNitsQ16);
	setDataU32(this, "edr-max-nits", kMaxNitsQ16);
	setDataU32(this, "digital-dimming-min-nits", kMinNitsQ16);
	setDataU32(this, "EDRPotentialHeadroom", kOneQ16);
	setDataU32(this, "EDRReferenceHeadroom", kOneQ16);
	setDataU32(this, "use-AAB-architecture", 1u);

	OSData * table = OSData::withBytes(kMarketingTable, sizeof(kMarketingTable));
	if (table != nullptr) {
		setProperty("backlight-marketing-table", table);
		table->release();
	}

	publishDisplayParameters(fCurrentBrightness, fCurrentMilliNits);
	return true;
}

void
AppleARMBacklight::free(void)
{
	if (fLock != nullptr) {
		IOLockFree(fLock);
		fLock = nullptr;
	}
	IOService::free();
}

void
AppleARMBacklight::applyNitsQ16(int32_t nitsQ16)
{
	uint32_t raw, level, milliNits, brt;

	if (nitsQ16 <= 0) {
		raw = 0u;
		level = 0u;
		milliNits = 0u;
		brt = 0u;
	} else {
		uint32_t q = (uint32_t)nitsQ16;
		uint32_t clamped = q < kMinNitsQ16 ? kMinNitsQ16 : (q > kMaxNitsQ16 ? kMaxNitsQ16 : q);
		uint64_t span_nits = kMaxNitsQ16 - kMinNitsQ16;
		uint64_t span_raw = fRawMax - fRawMin;

		raw = fRawMin + (uint32_t)(((uint64_t)(clamped - kMinNitsQ16) * span_raw + (span_nits >> 1)) / span_nits);
		level = nitsQ16ToLevel(clamped);
		milliNits = (uint32_t)(((uint64_t)clamped * 1000u + 32768u) >> 16);
		brt = (uint32_t)(((uint64_t)level * kBrightnessMax + 500u) / 1000u);
		if (brt == 0u) {
			brt = 1u;
		}
	}

	bool log_first = false;
	bool params_changed = false;
	bool raw_changed = false;
	bool woke_from_dark = false;
	IOLockLock(fLock);
	if (fCurrentMilliNits != milliNits || fCurrentBrightness != brt) {
		fCurrentMilliNits = milliNits;
		fCurrentBrightness = brt;
		params_changed = true;
	}
	if (fCurrentRaw != raw) {
		woke_from_dark = (fCurrentRaw == 0u && raw > 0u);
		fCurrentRaw = raw;
		raw_changed = true;
	}
	if (!fLoggedTakeover) {
		fLoggedTakeover = true;
		log_first = true;
	}
	IOLockUnlock(fLock);

	if (params_changed) {
		publishDisplayParameters(brt, milliNits);
	}
	if (raw_changed || log_first) {
		darwin_backlight_set_native(raw, level);
	}
	if (woke_from_dark) {
		darwin_backlight_wake_hint();
	}

	if (log_first) {
		uint32_t whole = nitsQ16 > 0 ? ((uint32_t)nitsQ16 >> 16) : 0u;
		uint32_t frac = nitsQ16 > 0 ? (((uint32_t)nitsQ16 & 0xffffu) * 100u >> 16) : 0u;
		IOLog("BoardBacklight: CoreBrightness active (first brightness-nits %u.%02u -> raw %u, level %u)\n",
		    whole, frac, raw, level);
	}
}

void
AppleARMBacklight::applyLinearBrightness(uint32_t value)
{
	if (value == 0u) {
		applyNitsQ16(0);
		return;
	}
	if (value > kBrightnessMax) {
		value = kBrightnessMax;
	}
	uint32_t level = (uint32_t)(((uint64_t)value * 1000u + (kBrightnessMax >> 1)) / kBrightnessMax);
	applyNitsQ16((int32_t)levelToNitsQ16(level));
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	if (dict == nullptr) {
		return kIOReturnBadArgument;
	}

	/* CoreBrightness Display.m (_SetBLDriverNitsValue) and BCAppleBacklightBrtControl::setNits:error:
	 * both write Q16.16 fixed-point nits via "brightness-nits". */
	OSObject * nitsObj = dict->getObject("brightness-nits");
	if (nitsObj != nullptr) {
		OSNumber * num = OSDynamicCast(OSNumber, nitsObj);
		if (num != nullptr) {
			applyNitsQ16((int32_t)num->unsigned32BitValue());
		}
		return kIOReturnSuccess;
	}

	/* Legacy 0..65536 brightness fallback. */
	OSObject * brtObj = dict->getObject("brightness");
	if (brtObj != nullptr) {
		OSNumber * num = OSDynamicCast(OSNumber, brtObj);
		if (num != nullptr) {
			applyLinearBrightness(num->unsigned32BitValue());
		}
		return kIOReturnSuccess;
	}

	/* Accept CoreBrightness auxiliary control keys cleanly (caps, slider telemetry, commit, DisplayOn). */
	return kIOReturnSuccess;
}

void
DarwinBacklightReady(uint32_t raw_min, uint32_t raw_max, uint32_t initial_level, bool is_dcs)
{
	if (gBacklightService != nullptr) {
		return;
	}
	IOService * platform = IOService::getPlatform();
	AppleARMBacklight * made = OSTypeAlloc(AppleARMBacklight);
	if (platform == nullptr || made == nullptr || !made->init()) {
		OSSafeReleaseNULL(made);
		IOLog("BoardBacklight: AppleARMBacklight allocation failed\n");
		return;
	}
	if (!made->configure(raw_min, raw_max, initial_level, is_dcs) || !made->attach(platform)) {
		made->release();
		return;
	}
	made->setName("backlight");
	if (!made->start(platform)) {
		made->detach(platform);
		made->release();
		return;
	}
	made->registerService();
	gBacklightService = made;
	IOLog("BoardBacklight: AppleARMBacklight registered (2.0..600.0 nits, raw %u..%u, %s)\n",
	    raw_min, raw_max, is_dcs ? "dcs" : "soft");
}

void
DarwinBacklightGone(void)
{
	if (gBacklightService != nullptr) {
		gBacklightService->terminate(kIOServiceSynchronous);
		OSSafeReleaseNULL(gBacklightService);
		IOLog("BoardBacklight: AppleARMBacklight terminated (backend unavailable)\n");
	}
}
