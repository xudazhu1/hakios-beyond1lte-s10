/* SPDX-License-Identifier: MIT-0 */
/*
 * The panel's brightness, whichever phone: a panel driver that can set it registers here
 * (hakios_panel_register()), and what iOS asks for reaches it through hakios_panel_brightness(), 0-255. The
 * Galaxy S10's S6E3HA9 registers (drivers/display/panel/hakios.s6e3ha9.c, panel=1).
 *
 * AppleARMBacklight (boot-arg backlight=1 or 2; boot-arg auto for S10 when its panel is registered): the
 * class iOS's CoreBrightness looks for, published under the display service with the "brightness" range of
 * IODisplayParameters. CoreBrightness sends "backlight-level"/"brightness" as a 0-65536 fraction; it maps
 * through the same floor-8, square curve the user-space slider bridge used, so a given slider position keeps
 * its panel luminance. backlight=1 only publishes the service; backlight=2 also takes the keys.
 *
 * AppleARMBacklight publishes the new-backlight-architecture (iOS 16.5's 20F66 contract: new-backlight-architecture,
 * backlight-marketing-table, backlight-calibration-parameters). CoreBrightness then drives the panel through
 * "brightness-nits" as 16.16 nits, not through the old "brightness" 0-65536 fraction; the nits-to-level table
 * below is the S10's S6E3HA9 (2-420 nits, the 74 gamma rows in hakios.s6e3ha9_gamma.h).
 *
 * With backlight=2 an IOService named "als" (PrimaryUsagePage 0xff00, PrimaryUsage 4) is also registered, so
 * MobileGestalt reports ambient-light-sensor and iOS exposes its own Auto-Brightness control.
 *
 * The initial brightness comes from kern.hakios.backlight_boot (the last panel level saved by
 * userland/src/inject.c in /private/var/db/hakios-backlight); without a saved value it is the 50% slider
 * position (32768, about 47 nits, panel level 84) instead of the old full-scale 65536.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

SYSCTL_DECL(_kern_hakios);

extern "C" int hakios_say(const char *format, ...);

extern "C" {
int hakios_panel_register(const char * name, int (*set)(int level));
int hakios_panel_brightness(int level);
int hakios_panel_level(void);
void hakios_backlight_publish(IOService * display);
}

#define BACKLIGHT_MAX   65536                   /* the range "brightness" is published with: 0-65536 */
#define BACKLIGHT_FLOOR 8                       /* lowest level for a non-zero slider (matches user-space bridge) */

static const char * gPanelName;
static int (*gPanelSet)(int level);
static int gPanelLevel = -1;
static uint32_t gBacklightStep;                 /* backlight=: 0 none, 1 said only, 2 taken */
static uint32_t gNitsCap;                       /* brightness-nits-cap last set by CoreBrightness (16.16 nits) */
static int gBootLevel = -1;                     /* saved panel level 0-255; -1 = 50% default */
static unsigned gDiagProps, gDiagTakes;         /* temporary gl982 diagnostics */

#define PANEL_MAX_NITS  420
/* CoreBrightness's marketing table: 17 equally spaced slider positions, 16.16 nits, 2..420. */
static const uint32_t gMarketingNits[] = {
	2u << 16, 3u << 16, 5u << 16, 7u << 16, 11u << 16, 16u << 16, 23u << 16, 33u << 16,
	47u << 16, 65u << 16, 90u << 16, 120u << 16, 160u << 16, 210u << 16, 270u << 16,
	345u << 16, PANEL_MAX_NITS << 16,
};
/* S6E3HA9's 74 gamma rows: luminance in nits and the panel level that selects each (ha9_rows/ha9_row_level). */
static const struct { uint16_t nits; uint8_t level; } gPanelNits[] = {
	{2,0}, {3,7}, {4,14}, {5,21}, {6,28}, {7,35}, {8,36}, {9,38}, {10,40}, {11,42}, {12,44},
	{13,46}, {14,48}, {15,50}, {16,52}, {17,54}, {19,56}, {20,57}, {21,59}, {22,61}, {24,63},
	{25,65}, {27,67}, {29,69}, {30,70}, {32,72}, {34,74}, {37,76}, {39,78}, {41,80}, {44,82},
	{47,84}, {50,86}, {53,88}, {56,90}, {60,92}, {64,94}, {68,96}, {72,98}, {77,100}, {82,102},
	{87,104}, {93,106}, {98,108}, {105,110}, {111,112}, {119,114}, {126,116}, {134,118},
	{143,120}, {152,122}, {162,124}, {172,126}, {183,128}, {195,135}, {207,142}, {220,149},
	{234,157}, {249,165}, {265,174}, {282,183}, {300,193}, {316,201}, {333,210}, {350,219},
	{357,223}, {365,227}, {372,230}, {380,234}, {387,238}, {395,242}, {403,246}, {412,250},
	{420,255},
};

/* 16.16 nits from CoreBrightness's "brightness-nits" to the panel driver's 0-255 level. */
static int
backlight_nits_level(uint32_t nits_q16)
{
	const unsigned n = (unsigned)(sizeof(gPanelNits) / sizeof(gPanelNits[0]));
	uint64_t nits = nits_q16, first = (uint64_t)gPanelNits[0].nits << 16;
	uint64_t last = (uint64_t)gPanelNits[n - 1].nits << 16;
	unsigned i;

	if (nits == 0 || nits <= first) {
		return gPanelNits[0].level;
	}
	if (nits >= last) {
		return gPanelNits[n - 1].level;
	}
	for (i = 1; i < n; i++) {
		uint64_t hi = (uint64_t)gPanelNits[i].nits << 16;

		if (nits <= hi) {
			uint64_t lo = (uint64_t)gPanelNits[i - 1].nits << 16;
			uint64_t level = gPanelNits[i - 1].level +
			    (nits - lo) * (uint64_t)(gPanelNits[i].level - gPanelNits[i - 1].level) / (hi - lo);

			return (int)level;
		}
	}
	return gPanelNits[n - 1].level;
}

/* the same 16.16 nits as a 0-65536 brightness value for IODisplayParameters */
static uint32_t
backlight_nits_raw(uint32_t nits_q16)
{
	uint64_t max = (uint64_t)PANEL_MAX_NITS << 16;
	uint64_t raw = (uint64_t)nits_q16 * BACKLIGHT_MAX / max;

	return raw > BACKLIGHT_MAX ? BACKLIGHT_MAX : (uint32_t)raw;
}

/* 16.16 nits -> the slider position (0-65536) in the marketing table */
static uint32_t
backlight_nits_slider(uint32_t nits_q16)
{
	const unsigned segs = (unsigned)(sizeof(gMarketingNits) / sizeof(gMarketingNits[0])) - 1;
	const uint32_t step = BACKLIGHT_MAX / segs;
	unsigned i;

	if (nits_q16 <= gMarketingNits[0]) {
		return 0;
	}
	if (nits_q16 >= gMarketingNits[segs]) {
		return BACKLIGHT_MAX;
	}
	for (i = 1; i <= segs; i++) {
		if (nits_q16 <= gMarketingNits[i]) {
			uint64_t lo = gMarketingNits[i - 1], hi = gMarketingNits[i];
			uint64_t frac = (uint64_t)(nits_q16 - lo) * step / (hi - lo);

			return (uint32_t)((i - 1) * step + frac);
		}
	}
	return BACKLIGHT_MAX;
}

/* the slider position (0-65536) in the marketing table -> 16.16 nits */
static uint32_t
backlight_slider_nits(uint32_t raw)
{
	const unsigned segs = (unsigned)(sizeof(gMarketingNits) / sizeof(gMarketingNits[0])) - 1;
	const uint32_t step = BACKLIGHT_MAX / segs;
	unsigned seg;
	uint64_t frac;

	if (raw >= BACKLIGHT_MAX) {
		return gMarketingNits[segs];
	}
	seg = raw / step;
	frac = raw - (uint64_t)seg * step;
	return (uint32_t)(gMarketingNits[seg] + frac * (gMarketingNits[seg + 1] - gMarketingNits[seg]) / step);
}

/* a saved panel level (0-255) -> 16.16 nits from the S6E3HA9 table */
static uint32_t
backlight_level_nits(int level)
{
	const unsigned n = (unsigned)(sizeof(gPanelNits) / sizeof(gPanelNits[0]));
	unsigned i;

	if (level <= (int)gPanelNits[0].level) {
		return (uint32_t)gPanelNits[0].nits << 16;
	}
	if (level >= (int)gPanelNits[n - 1].level) {
		return (uint32_t)gPanelNits[n - 1].nits << 16;
	}
	for (i = 1; i < n; i++) {
		if (level <= (int)gPanelNits[i].level) {
			uint64_t lo = (uint64_t)gPanelNits[i - 1].nits << 16;
			uint64_t hi = (uint64_t)gPanelNits[i].nits << 16;
			unsigned span = (unsigned)(gPanelNits[i].level - gPanelNits[i - 1].level);
			uint64_t nits = lo + (uint64_t)(level - (int)gPanelNits[i - 1].level) * (hi - lo) / (span ? span : 1);

			return (uint32_t)nits;
		}
	}
	return (uint32_t)gPanelNits[n - 1].nits << 16;
}

/* saved panel level (0-255) or the 50% default -> IODisplayParameters brightness (0-65536) and panel level */
static uint32_t
backlight_boot_raw(int * level_out)
{
	int level;
	uint32_t raw;

	if (gBootLevel >= 0 && gBootLevel <= 255) {
		level = gBootLevel;
		raw = backlight_nits_slider(backlight_level_nits(level));
	} else {
		raw = BACKLIGHT_MAX / 2;        /* 50% slider: about 47 nits, panel level 84 */
		level = backlight_nits_level(backlight_slider_nits(raw));
	}
	if (level_out != NULL) {
		*level_out = level;
	}
	return raw;
}

/* a 0-65536 brightness fraction to the panel driver's 0-255 level: 0 stays dark, else floor + square curve */
static int
backlight_level(uint32_t raw)
{
	uint64_t sq, scale = (uint64_t) BACKLIGHT_MAX * BACKLIGHT_MAX;
	int level;

	if (raw == 0) {
		return 0;
	}
	if (raw > BACKLIGHT_MAX) {
		raw = BACKLIGHT_MAX;
	}
	sq = (uint64_t) raw * raw;
	level = BACKLIGHT_FLOOR + (int) (((uint64_t) (255 - BACKLIGHT_FLOOR) * sq + scale / 2) / scale);
	if (level < BACKLIGHT_FLOOR) {
		level = BACKLIGHT_FLOOR;
	}
	if (level > 255) {
		level = 255;
	}
	return level;
}

/* a panel driver that can set its brightness, 0-255: once, at its start */
int
hakios_panel_register(const char * name, int (*set)(int level))
{
	if (set == NULL || gPanelSet != NULL) {
		return EBUSY;
	}
	gPanelName = name;
	gPanelSet = set;
	return 0;
}

/* the panel's brightness, 0-255: 0 if a panel driver took it, ENODEV where none is registered (every other phone) */
int
hakios_panel_brightness(int level)
{
	int error;

	if (gPanelSet == NULL) {
		return ENODEV;
	}
	level = level < 0 ? 0 : level > 255 ? 255 : level;
	error = gPanelSet(level);
	if (error == 0) {
		gPanelLevel = level;
	}
	return error;
}

/* the level last taken by the panel, 0-255, or -1 when none has been (no panel driver, or nothing asked yet): for the
 * charger's "in use" limit (hakios.max77705.c, max77705_chg=) */
int
hakios_panel_level(void)
{
	return gPanelLevel;
}

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

public:
	virtual IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;

	void publishParameters(uint32_t value);

private:
	void take(const char * key, OSObject * value);
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

/* IODisplayParameters: brightness {min 0, max 65536, value} */
void
AppleARMBacklight::publishParameters(uint32_t value)
{
	OSDictionary * parameters = OSDictionary::withCapacity(1);
	OSDictionary * brightness = OSDictionary::withCapacity(3);
	OSNumber * min = OSNumber::withNumber((unsigned long long) 0, 32);
	OSNumber * max = OSNumber::withNumber((unsigned long long) BACKLIGHT_MAX, 32);
	OSNumber * now = OSNumber::withNumber((unsigned long long) value, 32);

	if (parameters != NULL && brightness != NULL && min != NULL && max != NULL && now != NULL) {
		brightness->setObject("min", min);
		brightness->setObject("max", max);
		brightness->setObject("value", now);
		parameters->setObject("brightness", brightness);
		setProperty("IODisplayParameters", parameters);
	}
	OSSafeReleaseNULL(parameters);
	OSSafeReleaseNULL(brightness);
	OSSafeReleaseNULL(min);
	OSSafeReleaseNULL(max);
	OSSafeReleaseNULL(now);
}

/* a key that is a brightness (backlight=2): "backlight-level", "brightness" or "linear-brightness", a number or a
 * dictionary with "value", 0-65536; or "brightness-nits", 16.16 nits from the new architecture */
void
AppleARMBacklight::take(const char * key, OSObject * value)
{
	OSDictionary * inside = OSDynamicCast(OSDictionary, value);
	OSNumber * number = OSDynamicCast(OSNumber, inside != NULL ? inside->getObject("value") : value);
	uint64_t raw;
	int level, error;

	if (number == NULL || (strcmp(key, "brightness") != 0 && strcmp(key, "linear-brightness") != 0 &&
	    strcmp(key, "backlight-level") != 0 && strcmp(key, "brightness-nits") != 0)) {
		return;
	}
	if (strcmp(key, "brightness-nits") == 0) {
		uint64_t nits = number->unsigned64BitValue();

		if (nits > 0xffffffffu) {
			nits = 0xffffffffu;
		}
		if (gNitsCap != 0 && nits > gNitsCap) {
			nits = gNitsCap;
		}
		level = backlight_nits_level((uint32_t)nits);
		if (gBacklightStep < 2) {
			return;
		}
		error = hakios_panel_brightness(level);
		if (gDiagTakes < 300) {
			gDiagTakes++;
			hakios_say("als diag: backlight take %s nits=%u.%02u level=%d err=%d\n", key,
			    (unsigned)(nits >> 16), (unsigned)(((nits & 0xffff) * 100) >> 16), level, error);
		}
		if (error == 0) {
			publishParameters(backlight_nits_raw((uint32_t)nits));
		}
		return;
	}
	raw = number->unsigned64BitValue();
	if (raw > BACKLIGHT_MAX) {
		raw = BACKLIGHT_MAX;
	}
	level = backlight_level((uint32_t) raw);
	if (gBacklightStep < 2) {
		return;
	}
	error = hakios_panel_brightness(level);
	if (gDiagTakes < 300) {
		gDiagTakes++;
		hakios_say("als diag: backlight take %s raw=%llu level=%d err=%d\n", key, (unsigned long long) raw, level, error);
	}
	if (error == 0) {
		publishParameters((uint32_t) raw);
	}
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * dict = OSDynamicCast(OSDictionary, properties);
	OSCollectionIterator * keys;
	OSObject * next;

	if (dict == NULL) {
		return kIOReturnBadArgument;
	}
	keys = OSCollectionIterator::withCollection(dict);
	if (keys == NULL) {
		return kIOReturnNoMemory;
	}
	while ((next = keys->getNextObject()) != NULL) {
		const OSSymbol * key = OSDynamicCast(OSSymbol, next);
		OSObject * value = key ? dict->getObject(key) : NULL;
		OSDictionary * inside = value ? OSDynamicCast(OSDictionary, value) : NULL;

		if (key == NULL) {
			continue;
		}
		if (gDiagProps < 40) {
			OSNumber * number = value != NULL ? OSDynamicCast(OSNumber, value) : NULL;

			gDiagProps++;
			if (number != NULL) {
				hakios_say("als diag: backlight prop %s num=%llu\n", key->getCStringNoCopy(),
				    number->unsigned64BitValue());
			} else {
				hakios_say("als diag: backlight prop %s %s\n", key->getCStringNoCopy(), inside != NULL ? "dict" : "other");
			}
		}
		if (strcmp(key->getCStringNoCopy(), "brightness-nits-cap") == 0) {
			OSNumber * number = OSDynamicCast(OSNumber, value);

			if (number != NULL) {
				uint64_t cap = number->unsigned64BitValue();

				gNitsCap = cap > 0xffffffffu ? 0xffffffffu : (uint32_t)cap;
				setProperty(key, value);
			}
		} else if (strcmp(key->getCStringNoCopy(), "brightness-nits") == 0) {
			take("brightness-nits", value);
			if (value != NULL) {
				setProperty(key, value);
			}
		} else {
			take(key->getCStringNoCopy(), value);
			/* (IODisplayParameters set whole: its brightness taken as well) */
			if (inside != NULL && strcmp(key->getCStringNoCopy(), "IODisplayParameters") == 0) {
				take("brightness", inside->getObject("brightness"));
			}
			/* DisplayBrightness carries floats (Nits/NitsPhysical); do not echo it back to CoreBrightness */
			if (value != NULL && strcmp(key->getCStringNoCopy(), "DisplayBrightness") != 0 &&
			    strcmp(key->getCStringNoCopy(), "IODisplayParameters") != 0) {
				setProperty(key, value);
			}
		}
	}
	keys->release();
	return kIOReturnSuccess;
}

static AppleARMBacklight * gBacklight;          /* the published service, for kern.hakios.backlight_boot */
static unsigned gDiagBoot;                      /* temporary gl988 diagnostics */

/* apply gBootLevel (or its 50% default) to an already published AppleARMBacklight */
static void
backlight_apply_boot(void)
{
	int level = -1, error = 0;
	uint32_t raw = backlight_boot_raw(&level);

	if (gBacklight != NULL) {
		gBacklight->publishParameters(raw);
	}
	if (gBacklightStep >= 2 && gPanelSet != NULL) {
		error = hakios_panel_brightness(level);
	}
	if (gDiagBoot < 8) {
		gDiagBoot++;
		hakios_say("als diag: backlight_boot level=%d raw=%u panel=%d err=%d\n", gBootLevel, raw, level, error);
	}
}

static int
backlight_sysctl_boot(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = gBootLevel, error;

	error = sysctl_io_number(req, value, sizeof(value), &value, NULL);
	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value < -1 || value > 255) {
		return EINVAL;
	}
	gBootLevel = value;
	if (gBacklight != NULL) {
		backlight_apply_boot();
	}
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, backlight_boot, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_ANYBODY | CTLFLAG_KERN,
    NULL, 0, backlight_sysctl_boot, "I",
    "saved boot brightness level 0-255 (-1: 50% default); applied to AppleARMBacklight and the panel at startup");

/* MobileGestalt's ambient-light-sensor (and so iOS's own Auto-Brightness setting) is an IOService with
 * PrimaryUsagePage 0xff00 and PrimaryUsage 4; the kernel driver's ALS data reaches CoreBrightness through the
 * HID service backboardd publishes (userland/src/inject.c). */
static void
hakios_als_publish(IOService * platform)
{
	IOService * als;

	if (platform == NULL) {
		return;
	}
	als = OSTypeAlloc(IOService);
	if (als == NULL || !als->init() || !als->attach(platform)) {
		OSSafeReleaseNULL(als);
		return;
	}
	als->setName("als");
	als->setProperty("PrimaryUsagePage", (unsigned long long) 0xff00, 32);
	als->setProperty("PrimaryUsage", (unsigned long long) 4, 32);
	als->setProperty("Built-In", kOSBooleanTrue);
	/* CoreBrightness' AABC reads ALSSAvailable (CFBoolean) from this service; without it AABC+0x150 stays 0 */
	als->setProperty("ALSSAvailable", kOSBooleanTrue);
	als->registerService();
	hakios_say("als diag: als service published\n");
	als->release();
}

/* boot-arg backlight=1 or 2: the service, under the display service (IOMobileFramebuffer::start) */
void
hakios_backlight_publish(IOService * display)
{
	AppleARMBacklight * backlight;
	uint32_t value;
	int initial_level = 0;

	if (!PE_parse_boot_argn("backlight", &gBacklightStep, sizeof(gBacklightStep))) {
		gBacklightStep = (gPanelSet != NULL && gPanelName != NULL && strcmp(gPanelName, "s6e3ha9") == 0) ? 2 : 0;
	}
	if (gBacklightStep == 0 || display == NULL) {
		gBacklightStep = 0;
		return;
	}
	backlight = OSTypeAlloc(AppleARMBacklight);
	if (backlight == NULL || !backlight->init()) {
		OSSafeReleaseNULL(backlight);
		return;
	}
	/* until something is set: the saved panel level (kern.hakios.backlight_boot), else the 50% slider default */
	value = backlight_boot_raw(&initial_level);
	backlight->publishParameters(value);
	backlight->setProperty("backlight-control", kOSBooleanTrue);
	if (!backlight->attach(display)) {
		backlight->release();
		return;
	}
	backlight->setName("backlight");
	if (!backlight->start(display)) {
		backlight->detach(display);
		backlight->release();
		return;
	}
	gBacklight = backlight;
	backlight_apply_boot();
	if (gBacklightStep >= 2) {
		/* iOS 16.5 20F66 CoreBrightness's new brightness architecture (MiniAppleARMBacklight.cpp notes):
		 * new-backlight-architecture, backlight-marketing-table (16.16 nits) and all nine
		 * backlight-calibration-parameters keys (16.16). Without them CoreBrightness stays in the old
		 * ambient/slope=0 path and does not apply AABC's auto-brightness output. */
		static const struct { const char * key; unsigned long long value; } calibration[] = {
			{ "current-for-max-backlight", 20ULL << 16 },
			{ "current-for-mid-backlight", 350617ULL },
			{ "hardware-max-current-limit", 28ULL << 16 },
			{ "lMaxProduct", (unsigned long long) PANEL_MAX_NITS << 16 },
			{ "lMidProduct", 140ULL << 16 },
			{ "lMinProduct", 2ULL << 16 },
			{ "lMaxPanel", (unsigned long long) PANEL_MAX_NITS << 16 },
			{ "lMidPanel", 140ULL << 16 },
			{ "lMinPanel", 2ULL << 16 },
		};
		OSData * mkt = OSData::withBytes(gMarketingNits, sizeof(gMarketingNits));
		unsigned ncal = (unsigned)(sizeof(calibration) / sizeof(calibration[0]));
		unsigned nmkt = (unsigned)(sizeof(gMarketingNits) / sizeof(gMarketingNits[0]));
		OSDictionary * cal = OSDictionary::withCapacity(ncal);
		unsigned i;

		if (mkt != NULL) {
			backlight->setProperty("backlight-marketing-table", mkt);
			mkt->release();
		}
		if (cal != NULL) {
			for (i = 0; i < ncal; i++) {
				OSNumber * number = OSNumber::withNumber(calibration[i].value, 32);

				if (number != NULL) {
					cal->setObject(calibration[i].key, number);
					number->release();
				}
			}
			backlight->setProperty("backlight-calibration-parameters", cal);
			cal->release();
		}
		backlight->setProperty("new-backlight-architecture", kOSBooleanTrue);
		hakios_say("als diag: new-backlight-architecture published (max %u nits, %u-entry table, %u calibration keys)\n",
		    (unsigned)PANEL_MAX_NITS, nmkt, ncal);
	}
	backlight->registerService();
	backlight->release();           /* (the registry holds it) */
	if (gBacklightStep >= 2) {
		hakios_als_publish(display);
	}
}
