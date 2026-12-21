/*
 * The iOS 16.5 Cellular Settings pages: the serving network's real name at the top of
 * Cellular, and a read-only "Data" row on Cellular Data Options showing the current
 * radio access mode (LTE / 3G / 2G / 5G). Preferences already loads libhakios.tweaks.dylib;
 * this is linked into that library. Adapted from the OnePlus 8 port's
 * settings_cellular_network.m for the S10's kern.hakios.cellular_* sysctls.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdbool.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "hakios_carrier.h"

@protocol HKSpecifier <NSObject>
+ (id)preferenceSpecifierNamed:(NSString *)name target:(id)target set:(SEL)set
                           get:(SEL)get detail:(Class)detail cell:(NSInteger)cell edit:(Class)edit;
+ (id)emptyGroupSpecifier;
- (NSInteger)cellType;
- (NSString *)identifier;
- (void)setProperty:(id)value forKey:(NSString *)key;
@end
@protocol HKCellularList <NSObject>
- (id)specifierForID:(NSString *)identifier;
- (void)reloadSpecifier:(id)specifier animated:(BOOL)animated;
@end

static NSString *const networkRowID = @"HKServingNetwork";
static NSString *const dataModeRowID = @"HKDataMode";

static int number(const char *name, int unavailable)
{
    int n;
    size_t len = sizeof(n);
    return sysctlbyname(name, &n, &len, NULL, 0) == 0 && len == sizeof(n) ? n : unavailable;
}

static NSString *localized(NSString *key, NSString *fallback)
{
    return [NSBundle.mainBundle localizedStringForKey:key value:fallback table:@"Localizable"];
}

static bool prefers_chinese(void)
{
    NSString *language = NSLocale.preferredLanguages.firstObject;
    return language != nil && [language hasPrefix:@"zh"];
}

static NSMutableArray *
add_row(NSMutableArray *specifiers, NSString *title, NSString *identifier, id target, SEL getter)
{
    if (![specifiers isKindOfClass:NSMutableArray.class] || title == nil || target == nil || getter == NULL) {
        return nil;
    }
    Class<HKSpecifier> cls = (Class<HKSpecifier>)NSClassFromString(@"PSSpecifier");
    if (cls == nil) {
        return nil;
    }
    for (id<HKSpecifier> s in specifiers) {
        if ([[s identifier] isEqualToString:identifier]) {
            return nil;
        }
    }
    /* PSTitleValueCell (4), with only a getter. */
    id<HKSpecifier> spec = [cls preferenceSpecifierNamed:title target:target
                                                     set:NULL get:getter detail:Nil cell:4 edit:Nil];
    if (spec == nil) {
        return nil;
    }
    [spec setProperty:identifier forKey:@"id"];
    NSUInteger index = 0;
    if (!specifiers.count) {
        [specifiers addObject:[cls emptyGroupSpecifier]];
    }
    if ([specifiers.firstObject cellType] == 0) {
        index = 1;
    }
    [specifiers insertObject:spec atIndex:index];
    return specifiers;
}

@interface HKCellularNetworkRow : NSObject
@property (nonatomic, weak) id<HKCellularList> list;
@property (nonatomic, weak) id specifier;
@end

@implementation HKCellularNetworkRow

- (NSString *)networkValue:(id)specifier
{
    (void)specifier;
    int sim = number("kern.hakios.cellular_sim", 0);
    int reg = number("kern.hakios.cellular_registered", 0);
    int up = number("kern.hakios.cellular_up", 0);
    NSString *unknown = localized(@"UNKNOWN_NUMBER", @"Unknown");
    if (sim != 1 || !up || !reg) {
        return unknown;
    }
    char utf8[64] = {0};
    hakios_current_operator(utf8, sizeof(utf8));
    if (!utf8[0]) {
        return unknown;
    }
    NSString *name = [NSString stringWithUTF8String:utf8];
    Class cacheClass = NSClassFromString(@"PSUICoreTelephonyRegistrationCache");
    Class contextClass = NSClassFromString(@"CTXPCServiceSubscriptionContext");
    SEL shared = NSSelectorFromString(@"sharedInstance"), slot = NSSelectorFromString(@"contextWithSlot:");
    SEL localizedName = NSSelectorFromString(@"localizedOperatorName:");
    if ([cacheClass respondsToSelector:shared] && [contextClass respondsToSelector:slot]) {
        id cache = ((id (*)(id, SEL))objc_msgSend)(cacheClass, shared);
        id context = ((id (*)(id, SEL, long long))objc_msgSend)(contextClass, slot, 1);
        if (context && [cache respondsToSelector:localizedName]) {
            id ct = ((id (*)(id, SEL, id))objc_msgSend)(cache, localizedName, context);
            if ([ct isKindOfClass:NSString.class] && [ct isEqualToString:name]) {
                name = ct;
            }
        }
    }
    return name.length != 0 ? name : unknown;
}
@end

@interface HKDataModeRow : NSObject
@end

@implementation HKDataModeRow

- (NSString *)dataModeValue:(id)specifier
{
    (void)specifier;
    int sim = number("kern.hakios.cellular_sim", 0);
    int reg = number("kern.hakios.cellular_registered", 0);
    int up = number("kern.hakios.cellular_up", 0);
    int radio = number("kern.hakios.cellular_radio", 0);
    if (sim != 1 || !up || !reg) {
        return @"—";
    }
    switch (radio) {
    case 8:
        return @"LTE";
    case 5:
        return @"3G";
    case 4:
        return @"2G";
    case 12:
        return @"5G";
    default:
        return @"—";
    }
}
@end

static HKCellularNetworkRow *networkRow;
static HKDataModeRow *dataModeRow;
static char ownerKey;

static void (*originalFinishList)(id, SEL, NSMutableArray *);

static void finishList(id<HKCellularList> list, SEL cmd, NSMutableArray<id<HKSpecifier>> *specifiers)
{
    if ([specifiers isKindOfClass:NSMutableArray.class] && [list respondsToSelector:@selector(specifierForID:)] &&
        [list respondsToSelector:@selector(reloadSpecifier:animated:)]) {
        if (!networkRow) {
            networkRow = [HKCellularNetworkRow new];
        }
        networkRow.list = list;
        networkRow.specifier = add_row(specifiers, localized(@"NETWORK", @"Network"), networkRowID, networkRow,
            @selector(networkValue:));
        if (networkRow.specifier != nil) {
            objc_setAssociatedObject(list, &ownerKey, networkRow, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
    originalFinishList(list, cmd, specifiers);
}

static NSMutableArray *(*originalDataOptionsSpecifiers)(id, SEL);

static NSMutableArray *dataOptionsSpecifiers(id self, SEL cmd)
{
    NSMutableArray *specifiers = originalDataOptionsSpecifiers(self, cmd);
    if ([specifiers isKindOfClass:NSArray.class] && ![specifiers isKindOfClass:NSMutableArray.class]) {
        specifiers = [specifiers mutableCopy];
    }
    if ([specifiers isKindOfClass:NSMutableArray.class]) {
        if (!dataModeRow) {
            dataModeRow = [HKDataModeRow new];
        }
        add_row(specifiers, prefers_chinese() ? @"数据" : @"Data", dataModeRowID, dataModeRow, @selector(dataModeValue:));
    }
    return specifiers;
}

static void install_rows(void)
{
    static dispatch_once_t once;
    Class cellular = objc_lookUpClass("PSUICellularController");
    SEL sel = sel_registerName("disableSpecifiersIfNeeded:");
    Method method = cellular ? class_getInstanceMethod(cellular, sel) : NULL;

    if (method && method_getNumberOfArguments(method) == 3 && objc_lookUpClass("PSSpecifier")) {
        char type[8], arg[8];
        method_getReturnType(method, type, sizeof(type));
        method_getArgumentType(method, 2, arg, sizeof(arg));
        if (type[0] == 'v' && arg[0] == '@') {
            static IMP install_list;
            if (!install_list) {
                install_list = method_getImplementation(method);
                originalFinishList = (void (*)(id, SEL, NSMutableArray *))install_list;
                method_setImplementation(method, (IMP)finishList);
            }
        }
    }
    Class dataOptions = objc_lookUpClass("PSUICellularDataOptionsController");
    SEL specSel = sel_registerName("specifiers");
    Method specMethod = dataOptions ? class_getInstanceMethod(dataOptions, specSel) : NULL;
    if (specMethod) {
        char ret[8];
        method_getReturnType(specMethod, ret, sizeof(ret));
        if (ret[0] == '@') {
            static IMP install_data;
            if (!install_data) {
                install_data = method_getImplementation(specMethod);
                originalDataOptionsSpecifiers = (NSMutableArray *(*)(id, SEL))install_data;
                method_setImplementation(specMethod, (IMP)dataOptionsSpecifiers);
            }
        }
    }
    (void)once;
}

__attribute__((constructor))
static void start_network_row(void)
{
    if (strcmp(getprogname(), "Preferences") || number("kern.hakios.cellular_sim", -1) < 0) {
        return;
    }
    @autoreleasepool {
        [NSNotificationCenter.defaultCenter addObserverForName:NSBundleDidLoadNotification object:nil queue:nil
            usingBlock:^(NSNotification *note) {
                (void)note;
                install_rows();
            }];
        install_rows();
    }
}
