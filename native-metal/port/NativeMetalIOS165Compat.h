/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* NativeMetal iOS 16.5 SDK compatibility shims for Metal types added after iOS 16.5. */
#ifndef HAKIOS_NATIVE_METAL_IOS165_COMPAT_H
#define HAKIOS_NATIVE_METAL_IOS165_COMPAT_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>

/* Metal 3.1+ (post-iOS 16.5) names used by the upstream iOS 27 frontend. */
@protocol MTLAllocation <NSObject>
@optional
- (NSUInteger)allocatedSize;
@end

@protocol MTLResidencySet <NSObject>
@end

@interface MTLResidencySetDescriptor : NSObject
@property (copy, nonatomic, nullable) NSString *label;
@property (nonatomic) NSUInteger initialCapacity;
@end

typedef MTLArgumentAccess MTLBindingAccess;
#ifndef MTLBindingAccessReadOnly
#define MTLBindingAccessReadOnly MTLArgumentAccessReadOnly
#endif
#ifndef MTLBindingAccessReadWrite
#define MTLBindingAccessReadWrite MTLArgumentAccessReadWrite
#endif
#ifndef MTLBindingAccessWriteOnly
#define MTLBindingAccessWriteOnly MTLArgumentAccessWriteOnly
#endif
#ifndef MTLBindingAccessUnused
#define MTLBindingAccessUnused ((MTLBindingAccess)3)
#endif

@interface MTLFunctionReflection : NSObject
@end

typedef NS_ENUM(NSInteger, MTLBufferSparseTier) {
    MTLBufferSparseTierNone = 0,
};

typedef NS_ENUM(NSInteger, MTLTextureSparseTier) {
    MTLTextureSparseTierNone = 0,
};

typedef NS_ENUM(NSInteger, MTLShaderValidation) {
    MTLShaderValidationDefault = 0,
    MTLShaderValidationEnabled = 1,
    MTLShaderValidationDisabled = 2,
};

#ifndef MTLAttributeStrideStatic
#define MTLAttributeStrideStatic NSUIntegerMax
#endif
#ifndef MTLBufferLayoutStrideDynamic
#define MTLBufferLayoutStrideDynamic ((NSUInteger)0)
#endif

#endif /* HAKIOS_NATIVE_METAL_IOS165_COMPAT_H */
