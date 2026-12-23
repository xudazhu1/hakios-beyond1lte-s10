/*
 * native_metal_probe.m — M2a UI probe for NativeMetal on HakiOS S10.
 *
 * This is a test-only dylib, injected into Preferences (the Settings app) by
 * /etc/inject.conf. On load it claims process name "metal_test" so the NativeMetal
 * plugin's hakios_metal_shown() gate (boot-arg metal=1) lets it create the device,
 * then presents a simple full-screen test controller with buttons.
 *
 * "复制日志" copies the current result text to the pasteboard for upload through
 * archive/metal-native/log_server.py (http://<PC>:8765/).
 * Remove this test dylib and its inject.conf line once Metal bring-up is over.
 */
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#import <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void setprogname(const char *name);

static UIWindow *gProbeWindow = nil;

@interface NMProbeViewController : UIViewController
@property (nonatomic, strong) NSMutableString *logText;
@property (nonatomic, strong) UILabel *titleLabel;
@property (nonatomic, strong) UITextView *logView;
@property (nonatomic, strong) NSArray<UIButton *> *buttons;
@end

@implementation NMProbeViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor systemBackgroundColor];
    self.logText = [NSMutableString string];

    self.titleLabel = [[UILabel alloc] init];
    self.titleLabel.text = @"NativeMetal 测试（M2b Bifrost / metal=1）";
    self.titleLabel.font = [UIFont boldSystemFontOfSize:17.0];
    self.titleLabel.textColor = [UIColor labelColor];
    self.titleLabel.textAlignment = NSTextAlignmentCenter;
    [self.view addSubview:self.titleLabel];

    NSArray<NSString *> *titles = @[
        @"1. 设备信息",
        @"2. Buffer 读写",
        @"3. Blit 拷贝/填充",
        @"4. Library（AIR 解析）",
        @"5. 编译（AIR→Bifrost）",
        @"6. 全部运行",
        @"复制日志",
        @"清空日志",
    ];
    NSMutableArray<UIButton *> *buttons = [NSMutableArray arrayWithCapacity:titles.count];
    for (NSUInteger i = 0; i < titles.count; i++) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
        [b setTitle:titles[i] forState:UIControlStateNormal];
        b.titleLabel.font = [UIFont systemFontOfSize:17.0];
        b.backgroundColor = [UIColor secondarySystemBackgroundColor];
        b.layer.cornerRadius = 8.0;
        b.tag = (NSInteger)i;
        [b addTarget:self action:@selector(nm_buttonTapped:) forControlEvents:UIControlEventTouchUpInside];
        [self.view addSubview:b];
        [buttons addObject:b];
    }
    self.buttons = buttons;

    self.logView = [[UITextView alloc] init];
    self.logView.editable = NO;
    self.logView.selectable = YES;
    self.logView.scrollEnabled = YES;
    self.logView.alwaysBounceVertical = YES;
    self.logView.backgroundColor = [UIColor secondarySystemBackgroundColor];
    self.logView.layer.cornerRadius = 8.0;
    self.logView.textContainerInset = UIEdgeInsetsMake(8.0, 8.0, 8.0, 8.0);
    self.logView.font = [UIFont monospacedSystemFontOfSize:12.0 weight:UIFontWeightRegular];
    self.logView.textColor = [UIColor labelColor];
    [self.view addSubview:self.logView];

    [self nm_append:@"点下面的按钮开始；全部运行 = 1~5。\n"];
    [self nm_append:@"复制日志后可到电脑网页 http://192.168.0.26:8765/ 粘贴上传（或传文件/截图）。\n"];
    [self nm_append:@"设备/Buffer/Blit 仍走假后端；Library 用 AIR 解析器；编译用 libhakiosair 的 AIR→Bifrost。\n"];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    UIEdgeInsets safe = self.view.safeAreaInsets;
    CGFloat width = self.view.bounds.size.width;
    CGFloat x = 16.0;
    CGFloat w = width - x * 2.0;
    CGFloat y = safe.top + 8.0;

    self.titleLabel.frame = CGRectMake(x, y, w, 28.0);
    y += 36.0;
    for (UIButton *b in self.buttons) {
        b.frame = CGRectMake(x, y, w, 44.0);
        y += 50.0;
    }
    CGFloat logH = self.view.bounds.size.height - y - safe.bottom - 12.0;
    if (logH < 80.0) logH = 80.0;
    self.logView.frame = CGRectMake(x, y, w, logH);
}

- (void)nm_append:(NSString *)text {
    if (!text.length) return;
    [self.logText appendString:text];
    if (self.logText.length > 200000) {
        [self.logText deleteCharactersInRange:NSMakeRange(0, self.logText.length - 150000)];
    }
    self.logView.text = self.logText;
    if (self.logText.length > 0) {
        [self.logView scrollRangeToVisible:NSMakeRange(self.logText.length - 1, 1)];
    }
}

- (id<MTLDevice>)nm_device {
    setprogname("metal_test");
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
        [self nm_append:@"MTLCreateSystemDefaultDevice() = nil\n"];
        return nil;
    }
    MTLSize tg = [dev maxThreadsPerThreadgroup];
    [self nm_append:[NSString stringWithFormat:
        @"MTLCreateSystemDefaultDevice() = \"%@\", class %s\nregistryID %llu, unified %d, maxThreadsPerGroup %lu, Apple1 %d / Apple4 %d\n",
        [dev name] ?: @"(nil)", class_getName([(id)dev class]),
        (unsigned long long)[dev registryID], (int)[dev hasUnifiedMemory],
        (unsigned long)tg.width, (int)[dev supportsFamily:MTLGPUFamilyApple1],
        (int)[dev supportsFamily:MTLGPUFamilyApple4]]];
    return dev;
}

- (void)nm_testDevice {
    [self nm_append:@"\n--- 1. 设备 ---\n"];
    (void)[self nm_device];
}

- (void)nm_testBuffer {
    [self nm_append:@"\n--- 2. Buffer ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;

    const NSUInteger n = 65536;
    id<MTLBuffer> buffer = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (!buffer) {
        [self nm_append:@"newBufferWithLength:65536 = nil\n"];
    } else {
        uint32_t *words = (uint32_t *)[buffer contents];
        if (!words) {
            [self nm_append:@"[buffer contents] = NULL\n"];
        } else {
            uint32_t bad = 0;
            for (uint32_t i = 0; i < 16384; i++) words[i] = i * 2654435761u;
            for (uint32_t i = 0; i < 16384; i++) bad += words[i] != i * 2654435761u;
            [self nm_append:[NSString stringWithFormat:
                @"buffer %lu bytes (class %s, storage %lu): written+read back, %u words wrong\n",
                (unsigned long)[buffer length], class_getName([(id)buffer class]),
                (unsigned long)[buffer storageMode], bad]];
        }
    }

    static const char text[] = "the bytes of a buffer made with newBufferWithBytes:";
    id<MTLBuffer> copy = [dev newBufferWithBytes:text length:sizeof(text) options:0];
    if (!copy) {
        [self nm_append:@"newBufferWithBytes: = nil\n"];
    } else {
        const void *p = [copy contents];
        [self nm_append:[NSString stringWithFormat:@"newBufferWithBytes: %s\n",
            (p && memcmp(p, text, sizeof(text)) == 0) ? @"a copy of them" : @"SOMETHING ELSE"]];
    }
}

- (void)nm_testBlit {
    [self nm_append:@"\n--- 3. Blit ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;

    const NSUInteger n = 1 << 20;
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLBuffer> a = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (!queue || !a || !b) {
        [self nm_append:[NSString stringWithFormat:@"queue %s, a %s, b %s\n",
            queue ? "made" : "nil", a ? "made" : "nil", b ? "made" : "nil"]];
        return;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
        [self nm_append:@"commandBuffer = nil\n"];
        return;
    }
    uint32_t *pa = (uint32_t *)[a contents];
    uint8_t *pb = (uint8_t *)[b contents];
    if (!pa || !pb) {
        [self nm_append:@"buffer contents NULL\n"];
        return;
    }
    for (NSUInteger i = 0; i < n / 4; i++) pa[i] = (uint32_t)(i * 2654435761u);
    memset(pb, 0, n);

    __block int handled = 0;
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:a sourceOffset:4096 toBuffer:b destinationOffset:8192 size:500000];
    [blit fillBuffer:b range:NSMakeRange(600000, 4096) value:0xa5];
    [blit endEncoding];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        handled = done.status == MTLCommandBufferStatusCompleted ? 1 : -1;
    }];
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    [cb commit];
    [cb waitUntilCompleted];
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;

    int same = memcmp(pb + 8192, ((uint8_t *)pa) + 4096, 500000) == 0;
    int filled = 1;
    for (NSUInteger i = 600000; i < 604096; i++) filled = filled && (pb[i] == 0xa5);
    int edges = (pb[8191] == 0 && pb[8192 + 500000] == 0);

    [self nm_append:[NSString stringWithFormat:
        @"queue made, a/b made, class %s, status %lu, handler %s, copy %s, fill %s, edges %s, %.1f ms\n",
        class_getName([(id)cb class]), (unsigned long)cb.status,
        handled == 1 ? "ran" : handled ? "saw an error" : "DID NOT RUN",
        same ? "ok" : "WRONG", filled ? "ok" : "WRONG", edges ? "untouched" : "CHANGED", ms]];
    [self nm_append:[NSString stringWithFormat:@"blits %s\n",
        (cb.status == MTLCommandBufferStatusCompleted && handled == 1 && same && filled && edges) ? @"WORK" : @"FAILED"]];
}

- (void)nm_testLibrary {
    [self nm_append:@"\n--- 4. Library ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;
    NSError *error = nil;
    NSString *path = @"/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib";
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
    if (!lib) {
        [self nm_append:[NSString stringWithFormat:@"newLibraryWithURL: = nil (%@)\n",
            error ? [error localizedDescription] : @"no error"]];
        return;
    }
    NSArray<NSString *> *names = [lib functionNames];
    [self nm_append:[NSString stringWithFormat:@"library class %s: %lu functions\n",
        class_getName([(id)lib class]), (unsigned long)names.count]];
    NSUInteger limit = names.count < 8 ? names.count : 8;
    for (NSUInteger i = 0; i < limit; i++) {
        id<MTLFunction> f = [lib newFunctionWithName:names[i]];
        [self nm_append:[NSString stringWithFormat:@"  %@ -> type %lu\n", names[i],
            f ? (unsigned long)[f functionType] : 0UL]];
    }
}

- (void)nm_testCompile {
    [self nm_append:@"\n--- 5. 编译（AIR→Bifrost） ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;
    NSError *error = nil;
    NSString *path = @"/System/Library/Extensions/AppleMetalGLRenderer.bundle/default.metallib";
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&error];
    if (!lib) {
        [self nm_append:[NSString stringWithFormat:@"newLibraryWithURL: = nil (%@)\n",
            error ? [error localizedDescription] : @"no error"]];
        return;
    }
    NSArray<NSString *> *names = [lib functionNames];
    NSMutableArray<NSString *> *tryNames = [NSMutableArray array];
    for (NSString *wanted in @[@"clearVertex", @"texturedVertex2D", @"clearFragment00"]) {
        if ([names containsObject:wanted]) [tryNames addObject:wanted];
    }
    if (tryNames.count == 0) {
        NSUInteger lim = names.count < 3 ? names.count : 3;
        for (NSUInteger i = 0; i < lim; i++) [tryNames addObject:names[i]];
    }
    MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
    for (NSString *fnName in tryNames) {
        NSError *ce = nil;
        id<MTLFunction> f = [lib newFunctionWithName:fnName constantValues:cv error:&ce];
        if (f) {
            [self nm_append:[NSString stringWithFormat:@"%@ -> OK (class %s, type %lu)\n",
                fnName, class_getName([(id)f class]), (unsigned long)[f functionType]]];
        } else {
            [self nm_append:[NSString stringWithFormat:@"%@ -> FAILED (%@)\n",
                fnName, ce ? [ce localizedDescription] : @"no error"]];
        }
    }
    [self nm_append:@"编译完成（Bifrost，详见上方每项结果）\n"];
}

- (void)nm_buttonTapped:(UIButton *)sender {
    switch (sender.tag) {
        case 0: [self nm_testDevice]; break;
        case 1: [self nm_testBuffer]; break;
        case 2: [self nm_testBlit]; break;
        case 3: [self nm_testLibrary]; break;
        case 4: [self nm_testCompile]; break;
        case 5:
            [self nm_append:@"\n======== 全部运行 ========\n"];
            [self nm_testDevice];
            [self nm_testBuffer];
            [self nm_testBlit];
            [self nm_testLibrary];
            [self nm_testCompile];
            [self nm_append:@"======== 完成 ========\n"];
            break;
        case 6: {
            NSString *text = [self.logText copy];
            [UIPasteboard generalPasteboard].string = text;
            [self nm_append:[NSString stringWithFormat:@"\n[已复制日志 %lu 字符到剪贴板，可到电脑网页粘贴上传]\n",
                (unsigned long)text.length]];
            break;
        }
        case 7:
            self.logText = [NSMutableString string];
            self.logView.text = @"";
            break;
        default: break;
    }
}

@end

static UIWindowScene *nm_active_scene(void) {
    for (UIScene *scene in [UIApplication sharedApplication].connectedScenes) {
        if ([scene isKindOfClass:[UIWindowScene class]] &&
            scene.activationState == UISceneActivationStateForegroundActive) {
            return (UIWindowScene *)scene;
        }
    }
    return nil;
}

static void nm_try_show_probe(int tries) {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (gProbeWindow != nil) return;
        UIWindowScene *scene = nm_active_scene();
        if (scene == nil) {
            if (tries > 0) {
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)),
                               dispatch_get_main_queue(), ^{
                    nm_try_show_probe(tries - 1);
                });
            }
            return;
        }
        NMProbeViewController *vc = [[NMProbeViewController alloc] init];
        UIWindow *w = [[UIWindow alloc] initWithWindowScene:scene];
        w.windowLevel = UIWindowLevelAlert + 1000.0;
        w.rootViewController = vc;
        w.backgroundColor = [UIColor systemBackgroundColor];
        [w makeKeyAndVisible];
        gProbeWindow = w;
    });
}

__attribute__((constructor))
static void nm_probe_ctor(void) {
    /* hakios_metal_shown() allows metal=1 only to a process named metal_test. */
    setprogname("metal_test");
    nm_try_show_probe(120);
}
