/*
 * HakiosOSDModule: native iOS 16 Control Center toggle module for the HakiOS FPS/CPU/Freq OSD.
 *
 * Installed at /redwood/ControlCenter/Bundles/HakiosOSDModule.bundle and discovered by
 * CCSModuleRepository via hooks in libhakios.sb.dylib (SpringBoard) and libhakios.tweaks.dylib
 * (Preferences). Appears in Settings -> Control Center (enabled by default, removable/reorderable)
 * and renders as a native 1x1 CCUIToggleModule tile inside Control Center.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <sys/sysctl.h>

@interface CCUIToggleModule : NSObject
@property (nonatomic, assign, getter=isSelected) BOOL selected;
@property (nonatomic, copy, readonly) UIImage *iconGlyph;
@property (nonatomic, copy, readonly) UIImage *selectedIconGlyph;
@property (nonatomic, copy, readonly) UIColor *selectedColor;
- (void)refreshState;
@end

@interface HakiosOSDModule : CCUIToggleModule
@end

static BOOL
hakios_osd_get_visible(void)
{
	int v = 1;
	size_t sz = sizeof(v);

	if (sysctlbyname("kern.hakios.fps_visible", &v, &sz, NULL, 0) == 0) {
		return v != 0;
	}
	return YES;
}

static void
hakios_osd_set_visible(BOOL visible)
{
	int v = visible ? 1 : 0;

	(void)sysctlbyname("kern.hakios.fps_visible", NULL, NULL, &v, sizeof(v));
	CFPreferencesSetAppValue(CFSTR("visible"), visible ? kCFBooleanTrue : kCFBooleanFalse,
	    CFSTR("com.hakios.osd"));
	CFPreferencesAppSynchronize(CFSTR("com.hakios.osd"));
}

@implementation HakiosOSDModule

- (UIImage *)iconGlyph
{
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration
	    configurationWithPointSize:26.0
	                        weight:UIImageSymbolWeightMedium];
	UIImage *img = [UIImage systemImageNamed:@"gauge.medium" withConfiguration:cfg];
	if (img == nil) {
		img = [UIImage systemImageNamed:@"speedometer" withConfiguration:cfg];
	}
	return [img imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
}

- (UIImage *)selectedIconGlyph
{
	return [self iconGlyph];
}

- (UIColor *)selectedColor
{
	return [UIColor colorWithRed:0.18 green:0.82 blue:0.44 alpha:1.0];
}

- (BOOL)isSelected
{
	return hakios_osd_get_visible();
}

- (void)setSelected:(BOOL)selected
{
	hakios_osd_set_visible(selected);
	[super setSelected:selected];
	[super refreshState];
}

@end
