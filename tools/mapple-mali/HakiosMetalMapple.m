// SPDX-License-Identifier: GPL-3.0-or-later
// HakiosMetalMapple.m: exposes open-mapple/mapple_gpu_mali's VMDevice as
// HakiosMetalDevice (matching HakiOS IOAcceleratorES MetalPluginClassName)
// and enforces uncompressed IOSurface/framebuffer preferences for Mali.
#import "VMPrivate.h"
#import "iokit_compat.h"
#import <CoreFoundation/CoreFoundation.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>

@interface VMDevice (HakiosInit)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

@interface HakiosMetalDevice : VMDevice
@end

@implementation HakiosMetalDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    const char *prog = getprogname();
    if (prog && !strcmp(prog, "backboardd")) {
        setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    }
    return [super initWithAcceleratorPort:port];
}
@end
