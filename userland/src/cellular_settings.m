/*
 * The iOS 16.5 Cellular Settings page shows the modem's own operator as a read-only
 * "Network" row at the top. Preferences already loads libhakios.tweaks.dylib;
 * this is linked into that library. Adapted from the OnePlus 8 port's
 * settings_cellular_network.m for the S10's kern.hakios.cellular_* sysctls.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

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

static NSString *const rowID = @"HKServingNetwork";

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
    size_t n = sizeof(utf8);
    if (sysctlbyname("kern.hakios.cellular_operator", utf8, &n, NULL, 0) || n < 2 || n > sizeof(utf8) ||
        utf8[n - 1] != 0 || !utf8[0]) {
        return unknown;
    }
    NSString *name = [[NSString alloc] initWithBytes:utf8 length:n - 1 encoding:NSUTF8StringEncoding];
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

static void (*originalFinishList)(id, SEL, NSMutableArray *);
static char ownerKey;

static void finishList(id<HKCellularList> list, SEL cmd, NSMutableArray<id<HKSpecifier>> *specifiers)
{
    Class<HKSpecifier> cls = (Class<HKSpecifier>)NSClassFromString(@"PSSpecifier");
    if ([specifiers isKindOfClass:NSMutableArray.class] && cls &&
        [list respondsToSelector:@selector(specifierForID:)] &&
        [list respondsToSelector:@selector(reloadSpecifier:animated:)]) {
        BOOL present = NO;
        for (id<HKSpecifier> s in specifiers) {
            if ([[s identifier] isEqualToString:rowID]) {
                present = YES;
                break;
            }
        }
        if (!present) {
            HKCellularNetworkRow *row = objc_getAssociatedObject(list, &ownerKey);
            if (!row) {
                row = [HKCellularNetworkRow new];
                row.list = list;
                objc_setAssociatedObject(list, &ownerKey, row, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            }
            /* PSTitleValueCell (4), with only a getter. */
            id<HKSpecifier> spec = [cls preferenceSpecifierNamed:localized(@"NETWORK", @"Network") target:row
                                       set:NULL get:@selector(networkValue:) detail:Nil cell:4 edit:Nil];
            if (spec) {
                [spec setProperty:rowID forKey:@"id"];
                NSUInteger index = 0;
                if (!specifiers.count) {
                    [specifiers addObject:[cls emptyGroupSpecifier]];
                }
                if ([specifiers.firstObject cellType] == 0) {
                    index = 1;
                }
                [specifiers insertObject:spec atIndex:index];
                row.specifier = spec;
            }
        }
    }
    originalFinishList(list, cmd, specifiers);
}

static void install_network_row(void)
{
    Class cls = objc_lookUpClass("PSUICellularController");
    SEL sel = sel_registerName("disableSpecifiersIfNeeded:");
    Method method = cls ? class_getInstanceMethod(cls, sel) : NULL;
    if (!method || method_getNumberOfArguments(method) != 3 || !objc_lookUpClass("PSSpecifier")) {
        return;
    }
    char type[8], arg[8];
    method_getReturnType(method, type, sizeof(type));
    method_getArgumentType(method, 2, arg, sizeof(arg));
    if (type[0] != 'v' || arg[0] != '@') {
        return;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        originalFinishList = (void (*)(id, SEL, NSMutableArray *))method_getImplementation(method);
        method_setImplementation(method, (IMP)finishList);
    });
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
                install_network_row();
            }];
        install_network_row();
    }
}
