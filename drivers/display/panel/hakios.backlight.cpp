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
 * With backlight=2 an IOService named "als" (PrimaryUsagePage 0xff00, PrimaryUsage 4) is also registered, so
 * MobileGestalt reports ambient-light-sensor and iOS exposes its own Auto-Brightness control.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/errno.h>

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
static unsigned gDiagProps, gDiagTakes;         /* temporary gl982 diagnostics */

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
 * dictionary with "value", 0-65536 */
void
AppleARMBacklight::take(const char * key, OSObject * value)
{
	OSDictionary * inside = OSDynamicCast(OSDictionary, value);
	OSNumber * number = OSDynamicCast(OSNumber, inside != NULL ? inside->getObject("value") : value);
	uint64_t raw;
	int level, error;

	if (number == NULL || (strcmp(key, "brightness") != 0 && strcmp(key, "linear-brightness") != 0 &&
	    strcmp(key, "backlight-level") != 0)) {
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
	if (gDiagTakes < 150) {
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
		OSDictionary * inside = key ? OSDynamicCast(OSDictionary, dict->getObject(key)) : NULL;

		if (key == NULL) {
			continue;
		}
		if (gDiagProps < 40) {
			OSObject * value = dict->getObject(key);
			OSNumber * number = value != NULL ? OSDynamicCast(OSNumber, value) : NULL;
			OSDictionary * d = value != NULL ? OSDynamicCast(OSDictionary, value) : NULL;

			gDiagProps++;
			if (number != NULL) {
				hakios_say("als diag: backlight prop %s num=%llu\n", key->getCStringNoCopy(),
				    number->unsigned64BitValue());
			} else {
				hakios_say("als diag: backlight prop %s %s\n", key->getCStringNoCopy(), d != NULL ? "dict" : "other");
			}
		}
		take(key->getCStringNoCopy(), dict->getObject(key));
		/* (IODisplayParameters set whole: its brightness taken as well) */
		if (inside != NULL && strcmp(key->getCStringNoCopy(), "IODisplayParameters") == 0) {
			take("brightness", inside->getObject("brightness"));
		}
	}
	keys->release();
	return kIOReturnSuccess;
}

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
	/* (until something is set, the panel's level if it was set at start, else the top of the range) */
	value = gPanelLevel >= 0 ? (uint32_t) ((gPanelLevel * BACKLIGHT_MAX + 127) / 255) : BACKLIGHT_MAX;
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
	backlight->registerService();
	backlight->release();           /* (the registry holds it) */
	if (gBacklightStep >= 2) {
		hakios_als_publish(display);
	}
}
