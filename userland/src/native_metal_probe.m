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
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <dispatch/dispatch.h>
#import <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air_metal.h"
#include "hk_attr_metallib.inc"

extern void setprogname(const char *name);
extern const void *nm_probe_extract_bitcode(const void *metallib, size_t length,
                                            const char *function_name, size_t *out_length);

/* Real Mali execution API loaded from libhakiosair.dylib (M3). */
static struct {
    void *handle;
    int ok;
    struct rwa_device *(*device_open)(char *, size_t);
    void (*device_close)(struct rwa_device *);
    const char *(*device_name)(struct rwa_device *);
    struct rwa_buffer *(*buffer_create)(struct rwa_device *, size_t, char *, size_t);
    void *(*buffer_map)(struct rwa_buffer *);
    void (*buffer_destroy)(struct rwa_buffer *);
    struct rwa_compute *(*compute_create)(struct rwa_device *, const void *, size_t, const char *,
                                          struct rwa_compute_info *, char *, size_t);
    void (*compute_destroy)(struct rwa_compute *);
    int (*dispatch)(struct rwa_compute *, const struct rwa_bindings *, const unsigned[3],
                    const unsigned[3], char *, size_t);
    int (*finish)(struct rwa_device *, char *, size_t);
    struct rwa_texture *(*texture_create)(struct rwa_device *, const struct rwa_texture_shape *,
                                          char *, size_t);
    void (*texture_destroy)(struct rwa_texture *);
    int (*texture_write)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
                         const unsigned[3], const void *, size_t, char *, size_t);
    int (*texture_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
                        const unsigned[3], void *, size_t, char *, size_t);
    struct rwa_render *(*render_create)(struct rwa_device *, const void *, size_t, const char *,
                                        const void *, size_t, const char *,
                                        const struct rwa_render_shape *, struct rwa_render_info *,
                                        char *, size_t);
    void (*render_destroy)(struct rwa_render *);
    int (*render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
} gMaliApi;

static NSString *nm_mali_backend_last_error(void) {
    void *h = dlopen("/redwood/lib/HakiosMetal.bundle/HakiosMetal", RTLD_LAZY | RTLD_LOCAL);
    if (!h) return @"(bundle reopen failed)";
    typedef const char *(*fn_t)(void);
    fn_t fn = (fn_t)dlsym(h, "nm_v2_mali_last_error");
    if (!fn) return @"(nm_v2_mali_last_error symbol missing)";
    const char *s = fn();
    return (s && s[0]) ? [NSString stringWithUTF8String:s] : @"(no detail)";
}

static int nm_mali_load(void) {
    if (gMaliApi.handle) return gMaliApi.ok;
    gMaliApi.handle = dlopen("/redwood/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!gMaliApi.handle) gMaliApi.handle = dlopen("/lib/libhakiosair.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!gMaliApi.handle) return 0;
    #define NM_LOAD_RWA(name) *(void **)(&gMaliApi.name) = dlsym(gMaliApi.handle, "rwa_" #name)
    NM_LOAD_RWA(device_open);
    NM_LOAD_RWA(device_close);
    NM_LOAD_RWA(device_name);
    NM_LOAD_RWA(buffer_create);
    NM_LOAD_RWA(buffer_map);
    NM_LOAD_RWA(buffer_destroy);
    NM_LOAD_RWA(compute_create);
    NM_LOAD_RWA(compute_destroy);
    NM_LOAD_RWA(dispatch);
    NM_LOAD_RWA(finish);
    NM_LOAD_RWA(texture_create);
    NM_LOAD_RWA(texture_destroy);
    NM_LOAD_RWA(texture_write);
    NM_LOAD_RWA(texture_read);
    NM_LOAD_RWA(render_create);
    NM_LOAD_RWA(render_destroy);
    NM_LOAD_RWA(render_draw);
    #undef NM_LOAD_RWA
    gMaliApi.ok = gMaliApi.device_open && gMaliApi.device_close && gMaliApi.buffer_create &&
                  gMaliApi.buffer_map && gMaliApi.buffer_destroy && gMaliApi.compute_create &&
                  gMaliApi.compute_destroy && gMaliApi.dispatch && gMaliApi.finish &&
                  gMaliApi.texture_create && gMaliApi.texture_destroy &&
                  gMaliApi.texture_write && gMaliApi.texture_read &&
                  gMaliApi.render_create && gMaliApi.render_destroy && gMaliApi.render_draw;
    return gMaliApi.ok;
}

static UIWindow *gProbeWindow = nil;

/* gl1041: bind one texture at fragment slot 0 with a nearest sampler, draw a full
 * triangle (or the caller's primitive) with hk_attr_vert, and read the 8x8 RGBA8 target. */
static int nm_probe_draw_texture(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                                 MTLFunctionConstantValues *cv, id<MTLFunction> vs,
                                 MTLVertexDescriptor *vd, id<MTLBuffer> vb,
                                 MTLPrimitiveType prim, NSUInteger vcount,
                                 MTLTextureDescriptor *td, NSString *fsName, id<MTLTexture> src,
                                 uint8_t *outPx, NSString **outWhy) {
    NSError *err = nil;
    id<MTLFunction> fs = [lib newFunctionWithName:fsName constantValues:cv error:&err];
    if (!fs) {
        if (outWhy) *outWhy = [NSString stringWithFormat:@"function %@ nil: %@", fsName,
                               err ? err.localizedDescription : @"no error"];
        return 0;
    }
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) {
        if (outWhy) *outWhy = [NSString stringWithFormat:@"pso nil: %@",
                               err ? err.localizedDescription : @"no error"];
        return 0;
    }
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.normalizedCoordinates = YES;
    id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
    id<MTLTexture> tgt = [dev newTextureWithDescriptor:td];
    if (!samp || !tgt) {
        if (outWhy) *outWhy = [NSString stringWithFormat:@"sampler/target nil (mali: %@)",
                               nm_mali_backend_last_error()];
        return 0;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tgt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        if (outWhy) *outWhy = [NSString stringWithFormat:@"encoder nil (mali: %@)",
                               nm_mali_backend_last_error()];
        return 0;
    }
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setFragmentTexture:src atIndex:0];
    [enc setFragmentSamplerState:samp atIndex:0];
    [enc drawPrimitives:prim vertexStart:0 vertexCount:vcount];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        if (outWhy) *outWhy = [NSString stringWithFormat:@"status %lu err %@ (mali: %@)",
                               (unsigned long)cb.status,
                               cb.error ? cb.error.localizedDescription : @"none",
                               nm_mali_backend_last_error()];
        return 0;
    }
    memset(outPx, 0, 8 * 8 * 4);
    [tgt getBytes:outPx bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    return 1;
}

/* gl1043: private MTLDevice method CAMetalLayer uses to wrap an IOSurface as a drawable. */
@protocol NMIOSurfaceTextureDevice <NSObject>
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                                  iosurface:(IOSurfaceRef)iosurface
                                      plane:(NSUInteger)plane;
@end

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
    self.titleLabel.text = @"NativeMetal 测试（M3 Mali / metal=1）";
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
        @"6. GPU 计算（Mali）",
        @"7. Metal 计算管线",
        @"8. 渲染管线（Mali）",
        @"9. Metal 渲染管线",
        @"10. Metal 顶点缓冲渲染",
        @"11. 全部运行",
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

    [self nm_append:@"点下面的按钮开始；全部运行 = 1~10。\n"];
    [self nm_append:@"复制日志后可到电脑网页 http://192.168.0.26:8765/ 粘贴上传（或传文件/截图）。\n"];
    [self nm_append:@"1~4 为 M1/M2 假后端对象；5 编译 Bifrost；6 直接 rwa_dispatch 跑 Mali；7 Metal 计算管线走 Mali；8 直接 rwa_render 渲染回读；9 Metal API 渲染管线（read_surf_vert + path_clear_frag_lpf）；10 Metal 顶点缓冲渲染（MTLVertexDescriptor + setVertexBuffer 插值三角形）。\n"];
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
    const NSUInteger cols = 2;
    const NSUInteger count = self.buttons.count;
    const NSUInteger rows = (count + cols - 1) / cols;
    const CGFloat gap = 8.0;
    const CGFloat bw = (w - gap) / 2.0;
    for (NSUInteger i = 0; i < count; i++) {
        const NSUInteger col = i % cols;
        const NSUInteger row = i / cols;
        self.buttons[i].frame = CGRectMake(x + col * (bw + gap), y + row * 50.0, bw, 44.0);
    }
    y += rows * 50.0;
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
        [self nm_append:[NSString stringWithFormat:@"newBufferWithBytes: %@\n",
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
    [self nm_append:[NSString stringWithFormat:@"blits %@\n",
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

- (void)nm_testGpuCompute {
    [self nm_append:@"\n--- 6. GPU 计算（Mali） ---\n"];
    if (!nm_mali_load()) {
        [self nm_append:@"dlopen libhakiosair.dylib failed or rwa_* symbols incomplete\n"];
        return;
    }
    char why[384] = {};
    struct rwa_device *rdev = gMaliApi.device_open(why, sizeof(why));
    if (!rdev) {
        [self nm_append:[NSString stringWithFormat:@"rwa_device_open failed: %s\n",
            why[0] ? why : "(no detail)"]];
        return;
    }
    const char *dname = gMaliApi.device_name ? gMaliApi.device_name(rdev) : NULL;
    [self nm_append:[NSString stringWithFormat:@"rwa_device_open = OK (%s)\n", dname ? dname : "(null)"]];

    NSData *ml = [NSData dataWithContentsOfFile:@"/System/Library/CoreImage/PortraitFilters.cifilter/default.metallib"];
    size_t bcLen = 0;
    const void *bc = ml.length ? nm_probe_extract_bitcode(ml.bytes, ml.length, "MetalFaceMask_InitMinMax", &bcLen) : NULL;
    if (!bc || bcLen == 0) {
        [self nm_append:@"MetalFaceMask_InitMinMax bitcode extract failed\n"];
        gMaliApi.device_close(rdev);
        return;
    }

    why[0] = 0;
    const size_t bufBytes = 256;
    struct rwa_buffer *rb = gMaliApi.buffer_create(rdev, bufBytes, why, sizeof(why));
    if (!rb) {
        [self nm_append:[NSString stringWithFormat:@"rwa_buffer_create failed: %s\n", why[0] ? why : "(no detail)"]];
        gMaliApi.device_close(rdev);
        return;
    }
    uint8_t *p = (uint8_t *)gMaliApi.buffer_map(rb);
    if (!p) {
        [self nm_append:@"rwa_buffer_map = NULL\n"];
        gMaliApi.buffer_destroy(rb);
        gMaliApi.device_close(rdev);
        return;
    }
    for (size_t i = 0; i < bufBytes; i++) p[i] = (uint8_t)((i * 7u + 13u) & 0xffu);

    why[0] = 0;
    struct rwa_compute_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    struct rwa_compute *comp = gMaliApi.compute_create(rdev, bc, bcLen, "MetalFaceMask_InitMinMax",
                                                      &cinfo, why, sizeof(why));
    if (!comp) {
        [self nm_append:[NSString stringWithFormat:@"rwa_compute_create failed: %s\n", why[0] ? why : "(no detail)"]];
        gMaliApi.buffer_destroy(rb);
        gMaliApi.device_close(rdev);
        return;
    }
    [self nm_append:[NSString stringWithFormat:@"rwa_compute_create = OK: maxThreads=%u width=%u shared=%u buffers=%u textures=%u samplers=%u\n",
        cinfo.max_threads_per_group, cinfo.thread_execution_width, cinfo.static_shared_bytes,
        cinfo.buffers, cinfo.textures, cinfo.samplers]];

    struct rwa_buffer *bufs[1] = { rb };
    struct rwa_bindings bindings;
    memset(&bindings, 0, sizeof(bindings));
    bindings.buffers = bufs;
    bindings.buffer_count = 1;
    const unsigned groups[3] = { 1, 1, 1 };
    const unsigned group_size[3] = { 4, 4, 1 };
    why[0] = 0;
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    int rc = gMaliApi.dispatch(comp, &bindings, groups, group_size, why, sizeof(why));
    if (rc == 0) rc = gMaliApi.finish(rdev, why, sizeof(why));
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    if (rc != 0) {
        [self nm_append:[NSString stringWithFormat:@"rwa_dispatch/finish failed: %s\n", why[0] ? why : "(no detail)"]];
    } else {
        uint32_t w[7] = {};
        memcpy(w, p, sizeof(w));
        int ok = (w[0] == 0x7fffffffu && w[1] == 0x7fffffffu && w[2] == 0x7fffffffu &&
                  w[3] == 0x80000000u && w[4] == 0x80000000u && w[5] == 0x80000000u &&
                  w[6] == 0xcac3bcb5u);
        [self nm_append:[NSString stringWithFormat:
            @"words: %08x %08x %08x %08x %08x %08x | word6=%08x (want cac3bcb5) -> %@ (%.1f ms)\n",
            w[0], w[1], w[2], w[3], w[4], w[5], w[6], ok ? @"GPU COMPUTE WORK" : @"GPU COMPUTE FAILED", ms]];
    }
    gMaliApi.compute_destroy(comp);
    gMaliApi.buffer_destroy(rb);
    gMaliApi.device_close(rdev);
}

- (void)nm_testMetalCompute {
    [self nm_append:@"\n--- 7. Metal 计算管线（Mali 后端） ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/CoreImage/PortraitFilters.cifilter/default.metallib"]
                                         error:&err];
    if (!lib) {
        [self nm_append:[NSString stringWithFormat:@"newLibraryWithURL: = nil (%@)\n",
            err ? [err localizedDescription] : @"no error"]];
        return;
    }
    id<MTLFunction> fn = [lib newFunctionWithName:@"MetalFaceMask_InitMinMax"];
    if (!fn) {
        [self nm_append:@"newFunctionWithName:MetalFaceMask_InitMinMax = nil\n"];
        return;
    }
    err = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) {
        [self nm_append:[NSString stringWithFormat:@"newComputePipelineStateWithFunction = nil (%@)\n",
            err ? [err localizedDescription] : @"no error"]];
        return;
    }
    [self nm_append:[NSString stringWithFormat:@"pipeline %s: maxThreads=%lu width=%lu shared=%lu\n",
        class_getName([(id)pso class]), (unsigned long)[pso maxTotalThreadsPerThreadgroup],
        (unsigned long)[pso threadExecutionWidth], (unsigned long)[pso staticThreadgroupMemoryLength]]];

    const size_t bufBytes = 256;
    id<MTLBuffer> buf = [dev newBufferWithLength:bufBytes options:MTLResourceStorageModeShared];
    if (!buf) {
        [self nm_append:@"newBufferWithLength:256 = nil\n"];
        return;
    }
    uint8_t *p = (uint8_t *)[buf contents];
    if (!p) {
        [self nm_append:@"[buf contents] = NULL\n"];
        return;
    }
    for (size_t i = 0; i < bufBytes; i++) p[i] = (uint8_t)((i * 7u + 13u) & 0xffu);

    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    if (!q || !cb) {
        [self nm_append:@"newCommandQueue/commandBuffer = nil\n"];
        return;
    }
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!enc) {
        [self nm_append:@"computeCommandEncoder = nil\n"];
        return;
    }
    [enc setComputePipelineState:pso];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [enc endEncoding];
    __block int handled = 0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        handled = done.status == MTLCommandBufferStatusCompleted ? 1 : -1;
    }];
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    [cb commit];
    [cb waitUntilCompleted];
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    uint32_t w[7] = {};
    memcpy(w, p, sizeof(w));
    int ok = (cb.status == MTLCommandBufferStatusCompleted && handled == 1 &&
              w[0] == 0x7fffffffu && w[1] == 0x7fffffffu && w[2] == 0x7fffffffu &&
              w[3] == 0x80000000u && w[4] == 0x80000000u && w[5] == 0x80000000u &&
              w[6] == 0xcac3bcb5u);
    NSError *cberr = cb.error;
    NSString *detail = ok ? @"" : [NSString stringWithFormat:@" (mali backend: %@)", nm_mali_backend_last_error()];
    [self nm_append:[NSString stringWithFormat:
        @"status %lu, handler %@, error %@%@\nwords: %08x %08x %08x %08x %08x %08x | word6=%08x -> %@ (%.1f ms)\n",
        (unsigned long)cb.status, handled == 1 ? @"ran" : (handled ? @"error" : @"DID NOT RUN"),
        cberr ? [cberr localizedDescription] : @"none", detail,
        w[0], w[1], w[2], w[3], w[4], w[5], w[6],
        ok ? @"METAL COMPUTE WORK" : @"METAL COMPUTE FAILED", ms]];
}

- (void)nm_testGpuRender {
    [self nm_append:@"\n--- 8. 渲染管线（Mali） ---\n"];
    if (!nm_mali_load()) {
        [self nm_append:@"dlopen libhakiosair.dylib failed or rwa_* symbols incomplete\n"];
        return;
    }
    char why[384] = {};
    struct rwa_device *rdev = gMaliApi.device_open(why, sizeof(why));
    if (!rdev) {
        [self nm_append:[NSString stringWithFormat:@"rwa_device_open failed: %s\n",
            why[0] ? why : "(no detail)"]];
        return;
    }
    const char *dname = gMaliApi.device_name ? gMaliApi.device_name(rdev) : NULL;
    [self nm_append:[NSString stringWithFormat:@"rwa_device_open = OK (%s)\n", dname ? dname : "(null)"]];

    NSData *ml = [NSData dataWithContentsOfFile:@"/System/Library/Frameworks/QuartzCore.framework/default.metallib"];
    size_t bcLen = 0;
    const void *bc = ml.length ? nm_probe_extract_bitcode(ml.bytes, ml.length, "path_clear_frag_lpf", &bcLen) : NULL;
    if (!bc || bcLen == 0) {
        [self nm_append:@"path_clear_frag_lpf bitcode extract failed\n"];
        gMaliApi.device_close(rdev);
        return;
    }

    struct rwa_render_shape shape;
    memset(&shape, 0, sizeof(shape));
    shape.color_count = 3;
    for (unsigned i = 0; i < 3; i++) shape.color_format[i] = 70; /* MTLPixelFormatRGBA8Unorm */
    shape.sample_count = 1;
    struct rwa_render_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    why[0] = 0;
    struct rwa_render *render = gMaliApi.render_create(rdev, NULL, 0, NULL, bc, bcLen,
                                                       "path_clear_frag_lpf", &shape,
                                                       &rinfo, why, sizeof(why));
    if (!render) {
        [self nm_append:[NSString stringWithFormat:@"rwa_render_create failed: %s\n",
            why[0] ? why : "(no detail)"]];
        gMaliApi.device_close(rdev);
        return;
    }
    [self nm_append:[NSString stringWithFormat:
        @"rwa_render_create = OK: vbuf=%u fbuf=%u ftex=%u fsamp=%u vertex=%s\n",
        rinfo.vertex_buffers, rinfo.fragment_buffers, rinfo.fragment_textures,
        rinfo.fragment_samplers, rinfo.generated_vertex_stage ? "generated" : "supplied"]];

    const unsigned W = 4, H = 4;
    struct rwa_texture_shape ts;
    memset(&ts, 0, sizeof(ts));
    ts.pixel_format = 70; /* RGBA8Unorm */
    ts.type = 2;          /* MTLTextureType2D */
    ts.width = W; ts.height = H; ts.depth = 1;
    ts.array_length = 1; ts.mip_levels = 1; ts.sample_count = 1;
    ts.usage = 1u | 4u;   /* ShaderRead | RenderTarget */
    struct rwa_texture *tex[3] = { NULL, NULL, NULL };
    for (unsigned i = 0; i < 3; i++) {
        why[0] = 0;
        tex[i] = gMaliApi.texture_create(rdev, &ts, why, sizeof(why));
        if (!tex[i]) {
            [self nm_append:[NSString stringWithFormat:@"rwa_texture_create[%u] failed: %s\n",
                i, why[0] ? why : "(no detail)"]];
            for (unsigned k = 0; k < i; k++) gMaliApi.texture_destroy(tex[k]);
            gMaliApi.render_destroy(render);
            gMaliApi.device_close(rdev);
            return;
        }
    }
    const unsigned origin[3] = { 0, 0, 0 };
    const unsigned extent[3] = { W, H, 1 };
    uint8_t fill[4 * 4 * 4];
    memset(fill, 0xA5, sizeof(fill));
    for (unsigned i = 0; i < 3; i++) {
        why[0] = 0;
        if (gMaliApi.texture_write(tex[i], 0, 0, origin, extent, fill, 0, why, sizeof(why)) != 0) {
            [self nm_append:[NSString stringWithFormat:@"rwa_texture_write[%u] failed: %s\n",
                i, why[0] ? why : "(no detail)"]];
            goto render_cleanup;
        }
    }

    {
        struct rwa_draw d;
        memset(&d, 0, sizeof(d));
        const float clear_color[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        d.color = tex;
        d.color_count = 3;
        d.clear_color = clear_color;
        d.primitive = 4; /* MTLPrimitiveTypeTriangleStrip (generated full-screen quad) */
        d.vertex_start = 0;
        d.vertex_count = 4;
        why[0] = 0;
        CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
        int rc = gMaliApi.render_draw(render, &d, why, sizeof(why));
        double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
        if (rc != 0) {
            [self nm_append:[NSString stringWithFormat:@"rwa_render_draw failed: %s\n",
                why[0] ? why : "(no detail)"]];
            goto render_cleanup;
        }
        uint8_t out[4 * 4 * 4];
        memset(out, 0, sizeof(out));
        why[0] = 0;
        if (gMaliApi.texture_read(tex[2], 0, 0, origin, extent, out, 0, why, sizeof(why)) != 0) {
            [self nm_append:[NSString stringWithFormat:@"rwa_texture_read failed: %s\n",
                why[0] ? why : "(no detail)"]];
            goto render_cleanup;
        }
        int all_a5 = 1, all_red = 1, all_same = 1;
        for (unsigned k = 0; k < sizeof(out); k += 4) {
            if (!(out[k] == 0xA5 && out[k + 1] == 0xA5 && out[k + 2] == 0xA5 && out[k + 3] == 0xA5)) all_a5 = 0;
            if (!(out[k] == 255 && out[k + 1] == 0 && out[k + 2] == 0 && out[k + 3] == 255)) all_red = 0;
            if (k > 0 && memcmp(out + k, out, 4) != 0) all_same = 0;
        }
        int ok = all_same && !all_a5 && !all_red;
        [self nm_append:[NSString stringWithFormat:
            @"pixels: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x ... (init a5a5a5a5, clear ff0000ff) -> %@ (%.1f ms)\n",
            out[0], out[1], out[2], out[3], out[4], out[5], out[6], out[7], out[8], out[9], out[10], out[11],
            ok ? @"GPU RENDER WORK" : all_a5 ? @"GPU RENDER FAILED (untouched)" : all_red ? @"GPU RENDER FAILED (clear only)" : @"GPU RENDER FAILED (not uniform)", ms]];
    }

render_cleanup:
    for (unsigned i = 0; i < 3; i++) gMaliApi.texture_destroy(tex[i]);
    gMaliApi.render_destroy(render);
    gMaliApi.device_close(rdev);
}

- (void)nm_testMetalRender {
    [self nm_append:@"\n--- 9. Metal 渲染管线 ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    NSError *error = nil;
    NSString *libPath = @"/System/Library/Frameworks/QuartzCore.framework/default.metallib";
    id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:libPath] error:&error];
    if (!lib) {
        [self nm_append:[NSString stringWithFormat:@"newLibraryWithURL: = nil (%@)\n",
            error ? [error localizedDescription] : @"no error"]];
        return;
    }
    MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
    NSError *fe = nil;
    id<MTLFunction> vs = [lib newFunctionWithName:@"read_surf_vert" constantValues:cv error:&fe];
    if (!vs) {
        [self nm_append:[NSString stringWithFormat:@"read_surf_vert -> nil (%@)\n",
            fe ? [fe localizedDescription] : @"no error"]];
        return;
    }
    fe = nil;
    id<MTLFunction> fs = [lib newFunctionWithName:@"path_clear_frag_lpf" constantValues:cv error:&fe];
    if (!fs) {
        [self nm_append:[NSString stringWithFormat:@"path_clear_frag_lpf -> nil (%@)\n",
            fe ? [fe localizedDescription] : @"no error"]];
        return;
    }
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    for (NSUInteger i = 0; i < 3; i++)
        pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
    error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pso) {
        [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor: = nil (%@; mali backend: %@)\n",
            error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        return;
    }
    [self nm_append:[NSString stringWithFormat:@"render PSO = OK (class %s)\n", class_getName([(id)pso class])]];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex[3] = { nil, nil, nil };
    for (int i = 0; i < 3; i++) {
        tex[i] = [dev newTextureWithDescriptor:td];
        if (!tex[i]) {
            [self nm_append:[NSString stringWithFormat:@"newTextureWithDescriptor[%d] = nil (mali backend: %@)\n",
                i, nm_mali_backend_last_error()]];
            return;
        }
    }
    [self nm_append:@"textures 3 x 4x4 RGBA8Unorm Shared RenderTarget = OK\n"];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger i = 0; i < 3; i++) {
        rpd.colorAttachments[i].texture = tex[i];
        rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[i].clearColor = MTLClearColorMake(1.0, 0.0, 0.0, 1.0);
    }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        [self nm_append:[NSString stringWithFormat:@"renderCommandEncoderWithDescriptor = nil (mali backend: %@)\n",
            nm_mali_backend_last_error()]];
        return;
    }
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    error = cb.error;
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    const char *detail = nm_mali_backend_last_error().UTF8String;
    if (cb.status != MTLCommandBufferStatusCompleted || error) {
        [self nm_append:[NSString stringWithFormat:@"status %lu, error %@ (mali backend: %s) -> METAL RENDER FAILED (%.1f ms)\n",
            (unsigned long)cb.status, error ? [error localizedDescription] : @"none", detail, ms]];
        return;
    }
    uint8_t out2[64], out0[64];
    memset(out2, 0, sizeof(out2));
    memset(out0, 0, sizeof(out0));
    MTLRegion region = MTLRegionMake2D(0, 0, 4, 4);
    [tex[2] getBytes:out2 bytesPerRow:16 fromRegion:region mipmapLevel:0];
    [tex[0] getBytes:out0 bytesPerRow:16 fromRegion:region mipmapLevel:0];
    int same2 = 1, red2 = 1, red0 = 1;
    for (unsigned k = 0; k < sizeof(out2); k += 4) {
        if (out2[k] != 255 || out2[k + 1] != 0 || out2[k + 2] != 0 || out2[k + 3] != 255) red2 = 0;
        if (out0[k] != 255 || out0[k + 1] != 0 || out0[k + 2] != 0 || out0[k + 3] != 255) red0 = 0;
        if (k > 0 && memcmp(out2 + k, out2, 4) != 0) same2 = 0;
    }
    int ok = same2 && !red2 && red0;
    NSString *verdict = ok ? @"METAL RENDER WORK"
        : red2 ? @"METAL RENDER FAILED (clear only)"
        : !red0 ? @"METAL RENDER FAILED (att0 changed)"
        : @"METAL RENDER FAILED (not uniform)";
    [self nm_append:[NSString stringWithFormat:
        @"att2: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x | att0: %02x%02x%02x%02x (clear ff0000ff) -> %@ (%.1f ms)\n",
        out2[0], out2[1], out2[2], out2[3], out2[4], out2[5], out2[6], out2[7], out2[8], out2[9], out2[10], out2[11],
        out0[0], out0[1], out0[2], out0[3], verdict, ms]];
}

- (void)nm_testMetalVertexRender {
    [self nm_append:@"\n--- 10. Metal 顶点缓冲渲染 ---\n"];
    id<MTLDevice> dev = [self nm_device];
    if (!dev) return;
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    NSError *error = nil;
    dispatch_data_t libData = dispatch_data_create(kHkAttrMetallib, kHkAttrMetallibSize, NULL,
                                                   DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [dev newLibraryWithData:libData error:&error];
    if (!lib) {
        [self nm_append:[NSString stringWithFormat:@"newLibraryWithData: = nil (%@)\n",
            error ? [error localizedDescription] : @"no error"]];
        return;
    }
    MTLFunctionConstantValues *cv = [[MTLFunctionConstantValues alloc] init];
    NSError *fe = nil;
    id<MTLFunction> vs = [lib newFunctionWithName:@"hk_attr_vert" constantValues:cv error:&fe];
    if (!vs) {
        [self nm_append:[NSString stringWithFormat:@"hk_attr_vert -> nil (%@)\n",
            fe ? [fe localizedDescription] : @"no error"]];
        return;
    }
    fe = nil;
    id<MTLFunction> fs = [lib newFunctionWithName:@"hk_attr_frag" constantValues:cv error:&fe];
    if (!fs) {
        [self nm_append:[NSString stringWithFormat:@"hk_attr_frag -> nil (%@)\n",
            fe ? [fe localizedDescription] : @"no error"]];
        return;
    }
    MTLVertexDescriptor *vd = [[MTLVertexDescriptor alloc] init];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = 16;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = 32;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1;
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pso) {
        [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor: = nil (%@; mali backend: %@)\n",
            error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        return;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:8 height:8 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) {
        [self nm_append:[NSString stringWithFormat:@"newTextureWithDescriptor = nil (mali backend: %@)\n",
            nm_mali_backend_last_error()]];
        return;
    }
    const float verts[3][8] = {
        { -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        {  1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
        {  0.0f,  1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
    };
    id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    if (!vb) {
        [self nm_append:[NSString stringWithFormat:@"newBufferWithBytes: = nil (mali backend: %@)\n",
            nm_mali_backend_last_error()]];
        return;
    }
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) {
        [self nm_append:[NSString stringWithFormat:@"renderCommandEncoder = nil (mali backend: %@)\n",
            nm_mali_backend_last_error()]];
        return;
    }
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    error = cb.error;
    double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
    const char *detail = nm_mali_backend_last_error().UTF8String;
    if (cb.status != MTLCommandBufferStatusCompleted || error) {
        [self nm_append:[NSString stringWithFormat:@"status %lu, error %@ (mali backend: %s) -> METAL VBUF RENDER FAILED (%.1f ms)\n",
            (unsigned long)cb.status, error ? [error localizedDescription] : @"none", detail, ms]];
        return;
    }
    uint8_t px[8 * 8 * 4];
    memset(px, 0, sizeof(px));
    [tex getBytes:px bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    const uint8_t *pbg = &px[(0 * 8 + 0) * 4];
    const uint8_t *pred = &px[(6 * 8 + 1) * 4];
    const uint8_t *pgrn = &px[(6 * 8 + 6) * 4];
    const uint8_t *pblu = &px[(1 * 8 + 4) * 4];
    int bg_ok = pbg[0] < 24 && pbg[1] < 24 && pbg[2] < 24 && pbg[3] > 200;
    int red_ok = pred[0] > pred[1] + 40 && pred[0] > pred[2] + 40 && pred[0] > 60;
    int grn_ok = pgrn[1] > pgrn[0] + 40 && pgrn[1] > pgrn[2] + 40 && pgrn[1] > 60;
    int blu_ok = pblu[2] > pblu[0] + 40 && pblu[2] > pblu[1] + 40 && pblu[2] > 60;
    uint32_t seen[64];
    int distinct = 0;
    for (unsigned k = 0; k < sizeof(px); k += 4) {
        uint32_t v;
        memcpy(&v, px + k, 4);
        int dup = 0;
        for (int j = 0; j < distinct; j++) if (seen[j] == v) { dup = 1; break; }
        if (!dup && distinct < 64) seen[distinct++] = v;
    }
    int same = distinct >= 3;
    int ok = bg_ok && red_ok && grn_ok && blu_ok && same;
    [self nm_append:[NSString stringWithFormat:
        @"px00=%02x%02x%02x%02x red=%02x%02x%02x%02x green=%02x%02x%02x%02x blue=%02x%02x%02x%02x distinct=%d (bg %d red %d green %d blue %d) -> %@ (%.1f ms)\n",
        pbg[0], pbg[1], pbg[2], pbg[3], pred[0], pred[1], pred[2], pred[3],
        pgrn[0], pgrn[1], pgrn[2], pgrn[3], pblu[0], pblu[1], pblu[2], pblu[3], distinct,
        bg_ok, red_ok, grn_ok, blu_ok,
        ok ? @"METAL VBUF RENDER WORK" : @"METAL VBUF RENDER FAILED", ms]];

    // gl1028: indexed draw (drawIndexedPrimitives with a uint16 index buffer 0,1,2)
    {
        const uint16_t idx[3] = { 0, 1, 2 };
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> tex4 = [dev newTextureWithDescriptor:td];
        if (!ib || !tex4) {
            [self nm_append:[NSString stringWithFormat:@"indexed index buffer or texture = nil (mali backend: %@) -> METAL INDEXED RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpd4 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd4.colorAttachments[0].texture = tex4;
        rpd4.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd4.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd4.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLCommandBuffer> cb4 = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc4 = [cb4 renderCommandEncoderWithDescriptor:rpd4];
        if (!enc4) {
            [self nm_append:[NSString stringWithFormat:@"indexed renderCommandEncoder = nil (mali backend: %@) -> METAL INDEXED RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        [enc4 setRenderPipelineState:pso];
        [enc4 setVertexBuffer:vb offset:0 atIndex:0];
        [enc4 drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                         indexCount:3
                          indexType:MTLIndexTypeUInt16
                        indexBuffer:ib
                  indexBufferOffset:0];
        [enc4 endEncoding];
        [cb4 commit];
        [cb4 waitUntilCompleted];
        error = cb4.error;
        if (cb4.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"indexed status %lu, error %@ (mali backend: %s) -> METAL INDEXED RENDER FAILED\n",
                (unsigned long)cb4.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t q4[8 * 8 * 4];
        memset(q4, 0, sizeof(q4));
        [tex4 getBytes:q4 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *i_bg = &q4[(0 * 8 + 0) * 4];
        const uint8_t *i_red = &q4[(6 * 8 + 1) * 4];
        const uint8_t *i_grn = &q4[(6 * 8 + 6) * 4];
        const uint8_t *i_blu = &q4[(1 * 8 + 4) * 4];
        int i_bg_ok = i_bg[0] < 24 && i_bg[1] < 24 && i_bg[2] < 24 && i_bg[3] > 200;
        int i_red_ok = i_red[0] > i_red[1] + 40 && i_red[0] > i_red[2] + 40 && i_red[0] > 60;
        int i_grn_ok = i_grn[1] > i_grn[0] + 40 && i_grn[1] > i_grn[2] + 40 && i_grn[1] > 60;
        int i_blu_ok = i_blu[2] > i_blu[0] + 40 && i_blu[2] > i_blu[1] + 40 && i_blu[2] > 60;
        int i_ok = i_bg_ok && i_red_ok && i_grn_ok && i_blu_ok;
        [self nm_append:[NSString stringWithFormat:
            @"indexed red=%02x%02x%02x%02x green=%02x%02x%02x%02x blue=%02x%02x%02x%02x (bg %d red %d green %d blue %d) -> %@\n",
            i_red[0], i_red[1], i_red[2], i_red[3], i_grn[0], i_grn[1], i_grn[2], i_grn[3],
            i_blu[0], i_blu[1], i_blu[2], i_blu[3], i_bg_ok, i_red_ok, i_grn_ok, i_blu_ok,
            i_ok ? @"METAL INDEXED RENDER WORK" : @"METAL INDEXED RENDER FAILED"]];
    }

    // gl1024: same triangle with hk_ubo_frag (interpolated color * [[buffer(0)]] tint)
    fe = nil;
    id<MTLFunction> fs2 = [lib newFunctionWithName:@"hk_ubo_frag" constantValues:cv error:&fe];
    if (!fs2) {
        [self nm_append:[NSString stringWithFormat:@"hk_ubo_frag -> nil (%@) -> METAL UBO RENDER FAILED\n",
            fe ? [fe localizedDescription] : @"no error"]];
        return;
    }
    MTLRenderPipelineDescriptor *pd2 = [[MTLRenderPipelineDescriptor alloc] init];
    pd2.vertexFunction = vs;
    pd2.fragmentFunction = fs2;
    pd2.vertexDescriptor = vd;
    pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    error = nil;
    id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&error];
    if (!pso2) {
        [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(ubo) = nil (%@; mali backend: %@) -> METAL UBO RENDER FAILED\n",
            error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        return;
    }
    const float tint[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
    id<MTLBuffer> tintBuf = [dev newBufferWithBytes:tint length:sizeof(tint) options:MTLResourceStorageModeShared];
    id<MTLTexture> tex2 = [dev newTextureWithDescriptor:td];
    if (!tintBuf || !tex2) {
        [self nm_append:@"UBO tint buffer or texture = nil -> METAL UBO RENDER FAILED\n"];
        return;
    }
    MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd2.colorAttachments[0].texture = tex2;
    rpd2.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd2.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLCommandBuffer> cb2 = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rpd2];
    if (!enc2) {
        [self nm_append:[NSString stringWithFormat:@"UBO renderCommandEncoder = nil (mali backend: %@) -> METAL UBO RENDER FAILED\n",
            nm_mali_backend_last_error()]];
        return;
    }
    [enc2 setRenderPipelineState:pso2];
    [enc2 setVertexBuffer:vb offset:0 atIndex:0];
    [enc2 setFragmentBuffer:tintBuf offset:0 atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc2 endEncoding];
    [cb2 commit];
    [cb2 waitUntilCompleted];
    error = cb2.error;
    if (cb2.status != MTLCommandBufferStatusCompleted || error) {
        [self nm_append:[NSString stringWithFormat:@"ubo status %lu, error %@ (mali backend: %s) -> METAL UBO RENDER FAILED\n",
            (unsigned long)cb2.status, error ? [error localizedDescription] : @"none",
            nm_mali_backend_last_error().UTF8String]];
        return;
    }
    uint8_t p2[8 * 8 * 4];
    memset(p2, 0, sizeof(p2));
    [tex2 getBytes:p2 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    const uint8_t *ubg = &p2[(0 * 8 + 0) * 4];
    const uint8_t *ured = &p2[(6 * 8 + 1) * 4];
    const uint8_t *ugrn = &p2[(6 * 8 + 6) * 4];
    const uint8_t *ublu = &p2[(1 * 8 + 4) * 4];
    int ubg_ok = ubg[0] < 24 && ubg[1] < 24 && ubg[2] < 24;
    int ured_ok = ured[0] >= 80 && ured[0] <= 106 && ured[0] > ured[1] + 30 && ured[0] > ured[2] + 20;
    int ugrn_ok = ugrn[1] >= 80 && ugrn[1] <= 106 && ugrn[1] > ugrn[0] + 30 && ugrn[1] > ugrn[2] + 20;
    int ublu_ok = ublu[2] >= 90 && ublu[2] <= 120 && ublu[2] > ublu[0] + 30 && ublu[2] > ublu[1] + 30;
    int uok = ubg_ok && ured_ok && ugrn_ok && ublu_ok;
    [self nm_append:[NSString stringWithFormat:
        @"ubo tint=0.5 red=%02x%02x%02x%02x green=%02x%02x%02x%02x blue=%02x%02x%02x%02x (bg %d red %d green %d blue %d) -> %@\n",
        ured[0], ured[1], ured[2], ured[3], ugrn[0], ugrn[1], ugrn[2], ugrn[3],
        ublu[0], ublu[1], ublu[2], ublu[3], ubg_ok, ured_ok, ugrn_ok, ublu_ok,
        uok ? @"METAL UBO RENDER WORK" : @"METAL UBO RENDER FAILED"]];

    // hk_ubo_only_frag returns [[buffer(0)]] tint itself (no vertex colour product)
    fe = nil;
    id<MTLFunction> fs3 = [lib newFunctionWithName:@"hk_ubo_only_frag" constantValues:cv error:&fe];
    if (!fs3) {
        [self nm_append:[NSString stringWithFormat:@"hk_ubo_only_frag -> nil (%@) -> METAL UBO-ONLY FAILED\n",
            fe ? [fe localizedDescription] : @"no error"]];
        return;
    }
    MTLRenderPipelineDescriptor *pd3 = [[MTLRenderPipelineDescriptor alloc] init];
    pd3.vertexFunction = vs;
    pd3.fragmentFunction = fs3;
    pd3.vertexDescriptor = vd;
    pd3.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    error = nil;
    id<MTLRenderPipelineState> pso3 = [dev newRenderPipelineStateWithDescriptor:pd3 error:&error];
    if (!pso3) {
        [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(uboonly) = nil (%@; mali backend: %@) -> METAL UBO-ONLY FAILED\n",
            error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        return;
    }
    const float tint3[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    id<MTLBuffer> tintBuf3 = [dev newBufferWithBytes:tint3 length:sizeof(tint3) options:MTLResourceStorageModeShared];
    id<MTLTexture> tex3 = [dev newTextureWithDescriptor:td];
    if (!tintBuf3 || !tex3) {
        [self nm_append:@"uboonly tint buffer or texture = nil -> METAL UBO-ONLY FAILED\n"];
        return;
    }
    MTLRenderPassDescriptor *rpd3 = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd3.colorAttachments[0].texture = tex3;
    rpd3.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd3.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd3.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    id<MTLCommandBuffer> cb3 = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc3 = [cb3 renderCommandEncoderWithDescriptor:rpd3];
    if (!enc3) {
        [self nm_append:[NSString stringWithFormat:@"uboonly renderCommandEncoder = nil (mali backend: %@) -> METAL UBO-ONLY FAILED\n",
            nm_mali_backend_last_error()]];
        return;
    }
    [enc3 setRenderPipelineState:pso3];
    [enc3 setVertexBuffer:vb offset:0 atIndex:0];
    [enc3 setFragmentBuffer:tintBuf3 offset:0 atIndex:0];
    [enc3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc3 endEncoding];
    [cb3 commit];
    [cb3 waitUntilCompleted];
    error = cb3.error;
    if (cb3.status != MTLCommandBufferStatusCompleted || error) {
        [self nm_append:[NSString stringWithFormat:@"uboonly status %lu, error %@ (mali backend: %s) -> METAL UBO-ONLY FAILED\n",
            (unsigned long)cb3.status, error ? [error localizedDescription] : @"none",
            nm_mali_backend_last_error().UTF8String]];
        return;
    }
    uint8_t q3[8 * 8 * 4];
    memset(q3, 0, sizeof(q3));
    [tex3 getBytes:q3 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    const uint8_t *u3bg = &q3[(0 * 8 + 0) * 4];
    const uint8_t *u3a = &q3[(6 * 8 + 1) * 4];
    const uint8_t *u3b = &q3[(6 * 8 + 6) * 4];
    const uint8_t *u3c = &q3[(1 * 8 + 4) * 4];
    const uint8_t *u3d = &q3[(7 * 8 + 7) * 4];
    int u3_bg = u3bg[0] < 24 && u3bg[1] < 24 && u3bg[2] < 24 && u3bg[3] > 200;
    int u3_in = 1;
    const uint8_t *u3pts[4] = { u3a, u3b, u3c, u3d };
    for (int i = 0; i < 4; i++) {
        const uint8_t *p = u3pts[i];
        if (!(p[0] >= 58 && p[0] <= 70 && p[1] >= 121 && p[1] <= 134 &&
              p[2] >= 184 && p[2] <= 198 && p[3] > 230)) u3_in = 0;
    }
    int u3_ok = u3_bg && u3_in;
    [self nm_append:[NSString stringWithFormat:
        @"uboonly tint=0.25,0.5,0.75 px00=%02x%02x%02x%02x px63=%02x%02x%02x%02x (bg %d in %d) -> %@\n",
        u3bg[0], u3bg[1], u3bg[2], u3bg[3], u3d[0], u3d[1], u3d[2], u3d[3],
        u3_bg, u3_in, u3_ok ? @"METAL UBO-ONLY WORK" : @"METAL UBO-ONLY FAILED"]];

    // gl1029: alpha blending: source (1,0,0,0.5) over white (srcAlpha, oneMinusSrcAlpha) -> (255,128,128,128)
    {
        MTLRenderPipelineDescriptor *pdb = [[MTLRenderPipelineDescriptor alloc] init];
        pdb.vertexFunction = vs;
        pdb.fragmentFunction = fs3;
        pdb.vertexDescriptor = vd;
        pdb.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdb.colorAttachments[0].blendingEnabled = YES;
        pdb.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pdb.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pdb.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pdb.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        pdb.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pdb.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        error = nil;
        id<MTLRenderPipelineState> psob = [dev newRenderPipelineStateWithDescriptor:pdb error:&error];
        if (!psob) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(blend) = nil (%@; mali backend: %@) -> METAL BLEND RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        const float tintB[4] = { 1.0f, 0.0f, 0.0f, 0.5f };
        id<MTLBuffer> tintBufB = [dev newBufferWithBytes:tintB length:sizeof(tintB) options:MTLResourceStorageModeShared];
        id<MTLTexture> texB = [dev newTextureWithDescriptor:td];
        if (!tintBufB || !texB) {
            [self nm_append:[NSString stringWithFormat:@"blend tint buffer or texture = nil (mali backend: %@) -> METAL BLEND RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpdB = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdB.colorAttachments[0].texture = texB;
        rpdB.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdB.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdB.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 1.0, 1.0, 1.0);
        id<MTLCommandBuffer> cbB = [q commandBuffer];
        id<MTLRenderCommandEncoder> encB = [cbB renderCommandEncoderWithDescriptor:rpdB];
        if (!encB) {
            [self nm_append:[NSString stringWithFormat:@"blend renderCommandEncoder = nil (mali backend: %@) -> METAL BLEND RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        [encB setRenderPipelineState:psob];
        [encB setVertexBuffer:vb offset:0 atIndex:0];
        [encB setFragmentBuffer:tintBufB offset:0 atIndex:0];
        [encB drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encB endEncoding];
        [cbB commit];
        [cbB waitUntilCompleted];
        error = cbB.error;
        if (cbB.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"blend status %lu, error %@ (mali backend: %s) -> METAL BLEND RENDER FAILED\n",
                (unsigned long)cbB.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t qB[8 * 8 * 4];
        memset(qB, 0, sizeof(qB));
        [texB getBytes:qB bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *b_bg = &qB[(0 * 8 + 0) * 4];
        const uint8_t *b_a = &qB[(6 * 8 + 1) * 4];
        const uint8_t *b_b = &qB[(6 * 8 + 6) * 4];
        const uint8_t *b_c = &qB[(1 * 8 + 4) * 4];
        const uint8_t *b_d = &qB[(7 * 8 + 7) * 4];
        int b_bg_ok = b_bg[0] > 240 && b_bg[1] > 240 && b_bg[2] > 240 && b_bg[3] > 240;
        int b_in = 1;
        const uint8_t *bpts[4] = { b_a, b_b, b_c, b_d };
        for (int i = 0; i < 4; i++) {
            const uint8_t *p = bpts[i];
            if (!(p[0] > 240 && p[1] >= 112 && p[1] <= 144 && p[2] >= 112 && p[2] <= 144 &&
                  p[3] >= 112 && p[3] <= 144)) b_in = 0;
        }
        int b_ok = b_bg_ok && b_in;
        [self nm_append:[NSString stringWithFormat:
            @"blend src=(1,0,0,0.5) over white px00=%02x%02x%02x%02x px63=%02x%02x%02x%02x (bg %d in %d) -> %@\n",
            b_bg[0], b_bg[1], b_bg[2], b_bg[3], b_d[0], b_d[1], b_d[2], b_d[3],
            b_bg_ok, b_in, b_ok ? @"METAL BLEND RENDER WORK" : @"METAL BLEND RENDER FAILED"]];
    }

    // gl1030: depth test: near (z=0.3, red) drawn first, far (z=0.7, green) rejected by Less
    {
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                      width:8 height:8 mipmapped:NO];
        dtd.usage = MTLTextureUsageRenderTarget;
        dtd.storageMode = MTLStorageModeShared;
        id<MTLTexture> texDepth = [dev newTextureWithDescriptor:dtd];
        id<MTLTexture> texD = [dev newTextureWithDescriptor:td];
        if (!texDepth || !texD) {
            [self nm_append:[NSString stringWithFormat:@"depth texture = nil (mali backend: %@) -> METAL DEPTH RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLDepthStencilState> dssFar = [dev newDepthStencilStateWithDescriptor:dsd];
        if (!dss || !dssFar) {
            [self nm_append:[NSString stringWithFormat:@"newDepthStencilStateWithDescriptor = nil (mali backend: %@) -> METAL DEPTH RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPipelineDescriptor *pdd = [[MTLRenderPipelineDescriptor alloc] init];
        pdd.vertexFunction = vs;
        pdd.fragmentFunction = fs3;
        pdd.vertexDescriptor = vd;
        pdd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        error = nil;
        id<MTLRenderPipelineState> psoD = [dev newRenderPipelineStateWithDescriptor:pdd error:&error];
        if (!psoD) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(depth) = nil (%@; mali backend: %@) -> METAL DEPTH RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        const float vNear[3][8] = {
            { -1.0f, -1.0f, 0.3f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.3f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
            {  0.0f,  1.0f, 0.3f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        };
        const float vFar[3][8] = {
            { -1.0f, -1.0f, 0.7f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.7f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
            {  0.0f,  1.0f, 0.7f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        };
        const float redT[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        const float grnT[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        id<MTLBuffer> vbNear = [dev newBufferWithBytes:vNear length:sizeof(vNear) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbFar = [dev newBufferWithBytes:vFar length:sizeof(vFar) options:MTLResourceStorageModeShared];
        id<MTLBuffer> redBuf = [dev newBufferWithBytes:redT length:sizeof(redT) options:MTLResourceStorageModeShared];
        id<MTLBuffer> grnBuf = [dev newBufferWithBytes:grnT length:sizeof(grnT) options:MTLResourceStorageModeShared];
        if (!vbNear || !vbFar || !redBuf || !grnBuf) {
            [self nm_append:[NSString stringWithFormat:@"depth buffers = nil (mali backend: %@) -> METAL DEPTH RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpdD = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdD.colorAttachments[0].texture = texD;
        rpdD.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdD.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdD.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        rpdD.depthAttachment.texture = texDepth;
        rpdD.depthAttachment.loadAction = MTLLoadActionClear;
        rpdD.depthAttachment.storeAction = MTLStoreActionStore;
        rpdD.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cbD = [q commandBuffer];
        id<MTLRenderCommandEncoder> encD = [cbD renderCommandEncoderWithDescriptor:rpdD];
        if (!encD) {
            [self nm_append:[NSString stringWithFormat:@"depth renderCommandEncoder = nil (mali backend: %@) -> METAL DEPTH RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        [encD setRenderPipelineState:psoD];
        [encD setDepthStencilState:dss];
        [encD setVertexBuffer:vbNear offset:0 atIndex:0];
        [encD setFragmentBuffer:redBuf offset:0 atIndex:0];
        [encD drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encD setVertexBuffer:vbFar offset:0 atIndex:0];
        [encD setDepthStencilState:dssFar];
        [encD setFragmentBuffer:grnBuf offset:0 atIndex:0];
        [encD drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encD endEncoding];
        [cbD commit];
        [cbD waitUntilCompleted];
        error = cbD.error;
        if (cbD.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"depth status %lu, error %@ (mali backend: %s) -> METAL DEPTH RENDER FAILED\n",
                (unsigned long)cbD.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t qD[8 * 8 * 4];
        memset(qD, 0, sizeof(qD));
        [texD getBytes:qD bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *d_bg = &qD[(0 * 8 + 0) * 4];
        const uint8_t *d_a = &qD[(6 * 8 + 1) * 4];
        const uint8_t *d_b = &qD[(6 * 8 + 6) * 4];
        const uint8_t *d_c = &qD[(1 * 8 + 4) * 4];
        const uint8_t *d_d = &qD[(7 * 8 + 7) * 4];
        int d_bg_ok = d_bg[0] < 24 && d_bg[1] < 24 && d_bg[2] < 24 && d_bg[3] > 200;
        int d_in = 1;
        const uint8_t *dpts[4] = { d_a, d_b, d_c, d_d };
        for (int i = 0; i < 4; i++) {
            const uint8_t *p = dpts[i];
            if (!(p[0] > 200 && p[1] < 60 && p[2] < 60 && p[3] > 200)) d_in = 0;
        }
        int d_ok = d_bg_ok && d_in;
        [self nm_append:[NSString stringWithFormat:
            @"depth near=red far=green-blocked px00=%02x%02x%02x%02x px63=%02x%02x%02x%02x (bg %d near %d) -> %@\n",
            d_bg[0], d_bg[1], d_bg[2], d_bg[3], d_d[0], d_d[1], d_d[2], d_d[3],
            d_bg_ok, d_in, d_ok ? @"METAL DEPTH RENDER WORK" : @"METAL DEPTH RENDER FAILED"]];
    }

    // gl1031: texture read ([[texture(0)]] read() of a solid (64,128,192,255) 8x8 texture)
    {
        id<MTLTexture> texSrc = [dev newTextureWithDescriptor:td];
        if (!texSrc) {
            [self nm_append:[NSString stringWithFormat:@"texture src = nil (mali backend: %@) -> METAL TEXTURE RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        uint8_t srcPx[8 * 8 * 4];
        for (unsigned k = 0; k < 8 * 8; k++) {
            srcPx[k * 4 + 0] = 64;
            srcPx[k * 4 + 1] = 128;
            srcPx[k * 4 + 2] = 192;
            srcPx[k * 4 + 3] = 255;
        }
        [texSrc replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:srcPx bytesPerRow:32];
        fe = nil;
        id<MTLFunction> fsT = [lib newFunctionWithName:@"hk_tex_frag" constantValues:cv error:&fe];
        if (!fsT) {
            [self nm_append:[NSString stringWithFormat:@"hk_tex_frag -> nil (%@) -> METAL TEXTURE RENDER FAILED\n",
                fe ? [fe localizedDescription] : @"no error"]];
            return;
        }
        MTLRenderPipelineDescriptor *pdt = [[MTLRenderPipelineDescriptor alloc] init];
        pdt.vertexFunction = vs;
        pdt.fragmentFunction = fsT;
        pdt.vertexDescriptor = vd;
        pdt.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoT = [dev newRenderPipelineStateWithDescriptor:pdt error:&error];
        if (!psoT) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(texture) = nil (%@; mali backend: %@) -> METAL TEXTURE RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        id<MTLTexture> texT = [dev newTextureWithDescriptor:td];
        if (!texT) {
            [self nm_append:[NSString stringWithFormat:@"texture dst = nil (mali backend: %@) -> METAL TEXTURE RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpdT = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdT.colorAttachments[0].texture = texT;
        rpdT.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdT.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdT.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLCommandBuffer> cbT = [q commandBuffer];
        id<MTLRenderCommandEncoder> encT = [cbT renderCommandEncoderWithDescriptor:rpdT];
        if (!encT) {
            [self nm_append:[NSString stringWithFormat:@"texture renderCommandEncoder = nil (mali backend: %@) -> METAL TEXTURE RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        [encT setRenderPipelineState:psoT];
        [encT setVertexBuffer:vb offset:0 atIndex:0];
        [encT setFragmentTexture:texSrc atIndex:0];
        [encT drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encT endEncoding];
        [cbT commit];
        [cbT waitUntilCompleted];
        error = cbT.error;
        if (cbT.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"texture status %lu, error %@ (mali backend: %s) -> METAL TEXTURE RENDER FAILED\n",
                (unsigned long)cbT.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t qT[8 * 8 * 4];
        memset(qT, 0, sizeof(qT));
        [texT getBytes:qT bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *t_bg = &qT[(0 * 8 + 0) * 4];
        const uint8_t *t_a = &qT[(6 * 8 + 1) * 4];
        const uint8_t *t_b = &qT[(6 * 8 + 6) * 4];
        const uint8_t *t_c = &qT[(1 * 8 + 4) * 4];
        const uint8_t *t_d = &qT[(7 * 8 + 7) * 4];
        int t_bg_ok = t_bg[0] < 24 && t_bg[1] < 24 && t_bg[2] < 24 && t_bg[3] > 200;
        int t_in = 1;
        const uint8_t *tpts[4] = { t_a, t_b, t_c, t_d };
        for (int i = 0; i < 4; i++) {
            const uint8_t *p = tpts[i];
            if (!(p[0] >= 58 && p[0] <= 70 && p[1] >= 121 && p[1] <= 134 &&
                  p[2] >= 184 && p[2] <= 198 && p[3] > 230)) t_in = 0;
        }
        int t_ok = t_bg_ok && t_in;
        [self nm_append:[NSString stringWithFormat:
            @"tex read=(64,128,192) px00=%02x%02x%02x%02x px63=%02x%02x%02x%02x (bg %d in %d) -> %@\n",
            t_bg[0], t_bg[1], t_bg[2], t_bg[3], t_d[0], t_d[1], t_d[2], t_d[3],
            t_bg_ok, t_in, t_ok ? @"METAL TEXTURE RENDER WORK" : @"METAL TEXTURE RENDER FAILED"]];
    }

    // gl1032: sampler state + sample() linear filtering over a 2x2 red|blue texture
    {
        MTLTextureDescriptor *tdS = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:2 height:2 mipmapped:NO];
        tdS.usage = MTLTextureUsageShaderRead;
        tdS.storageMode = MTLStorageModeShared;
        id<MTLTexture> texS = [dev newTextureWithDescriptor:tdS];
        if (!texS) {
            [self nm_append:[NSString stringWithFormat:@"sample src = nil (mali backend: %@) -> METAL SAMPLE RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        uint8_t spx[2 * 2 * 4] = {
            255, 0, 0, 255,   0, 0, 255, 255,
            255, 0, 0, 255,   0, 0, 255, 255,
        };
        [texS replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:spx bytesPerRow:8];
        MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.normalizedCoordinates = YES;
        id<MTLSamplerState> sampS = [dev newSamplerStateWithDescriptor:sd];
        if (!sampS) {
            [self nm_append:@"newSamplerStateWithDescriptor = nil -> METAL SAMPLE RENDER FAILED\n"];
            return;
        }
        fe = nil;
        id<MTLFunction> fsS = [lib newFunctionWithName:@"hk_texsample_frag" constantValues:cv error:&fe];
        if (!fsS) {
            [self nm_append:[NSString stringWithFormat:@"hk_texsample_frag -> nil (%@) -> METAL SAMPLE RENDER FAILED\n",
                fe ? [fe localizedDescription] : @"no error"]];
            return;
        }
        MTLRenderPipelineDescriptor *pds = [[MTLRenderPipelineDescriptor alloc] init];
        pds.vertexFunction = vs;
        pds.fragmentFunction = fsS;
        pds.vertexDescriptor = vd;
        pds.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoS = [dev newRenderPipelineStateWithDescriptor:pds error:&error];
        if (!psoS) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(sample) = nil (%@; mali backend: %@) -> METAL SAMPLE RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        id<MTLTexture> texST = [dev newTextureWithDescriptor:td];
        if (!texST) {
            [self nm_append:[NSString stringWithFormat:@"sample dst = nil (mali backend: %@) -> METAL SAMPLE RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpdS = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdS.colorAttachments[0].texture = texST;
        rpdS.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdS.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdS.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLCommandBuffer> cbS = [q commandBuffer];
        id<MTLRenderCommandEncoder> encS = [cbS renderCommandEncoderWithDescriptor:rpdS];
        if (!encS) {
            [self nm_append:[NSString stringWithFormat:@"sample renderCommandEncoder = nil (mali backend: %@) -> METAL SAMPLE RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        [encS setRenderPipelineState:psoS];
        [encS setVertexBuffer:vb offset:0 atIndex:0];
        [encS setFragmentTexture:texS atIndex:0];
        [encS setFragmentSamplerState:sampS atIndex:0];
        [encS drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encS endEncoding];
        [cbS commit];
        [cbS waitUntilCompleted];
        error = cbS.error;
        if (cbS.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"sample status %lu, error %@ (mali backend: %s) -> METAL SAMPLE RENDER FAILED\n",
                (unsigned long)cbS.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t qS[8 * 8 * 4];
        memset(qS, 0, sizeof(qS));
        [texST getBytes:qS bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *s_bg = &qS[(0 * 8 + 0) * 4];
        const uint8_t *s_a = &qS[(6 * 8 + 1) * 4];
        const uint8_t *s_b = &qS[(6 * 8 + 6) * 4];
        const uint8_t *s_c = &qS[(1 * 8 + 4) * 4];
        const uint8_t *s_d = &qS[(7 * 8 + 7) * 4];
        int s_bg_ok = s_bg[0] < 24 && s_bg[1] < 24 && s_bg[2] < 24 && s_bg[3] > 200;
        int s_in = 1;
        const uint8_t *spts[4] = { s_a, s_b, s_c, s_d };
        for (int i = 0; i < 4; i++) {
            const uint8_t *p = spts[i];
            if (!(p[0] >= 112 && p[0] <= 144 && p[1] < 16 &&
                  p[2] >= 112 && p[2] <= 144 && p[3] > 230)) s_in = 0;
        }
        int s_ok = s_bg_ok && s_in;
        [self nm_append:[NSString stringWithFormat:
            @"sample linear 2x2 red|blue px00=%02x%02x%02x%02x px63=%02x%02x%02x%02x (bg %d mix %d) -> %@\n",
            s_bg[0], s_bg[1], s_bg[2], s_bg[3], s_d[0], s_d[1], s_d[2], s_d[3],
            s_bg_ok, s_in, s_ok ? @"METAL SAMPLE RENDER WORK" : @"METAL SAMPLE RENDER FAILED"]];
    }

    // gl1033: multi texture / multi sampler Metal slot mapping (texture 0 & 2, sampler 0 & 2)
    {
        MTLTextureDescriptor *td2m = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:2 height:2 mipmapped:NO];
        td2m.usage = MTLTextureUsageShaderRead;
        td2m.storageMode = MTLStorageModeShared;
        id<MTLTexture> mTexA = [dev newTextureWithDescriptor:td2m];
        id<MTLTexture> mTexB = [dev newTextureWithDescriptor:td2m];
        if (!mTexA || !mTexB) {
            [self nm_append:[NSString stringWithFormat:@"multi src = nil (mali backend: %@) -> METAL MULTI RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        uint8_t mpxA[2 * 2 * 4] = {
            255, 0, 0, 255,   0, 0, 255, 255,
            255, 0, 0, 255,   0, 0, 255, 255,
        };
        uint8_t mpxB[2 * 2 * 4];
        for (unsigned k = 0; k < 2 * 2; k++) {
            mpxB[k * 4 + 0] = 0; mpxB[k * 4 + 1] = 255; mpxB[k * 4 + 2] = 0; mpxB[k * 4 + 3] = 255;
        }
        [mTexA replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:mpxA bytesPerRow:8];
        [mTexB replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:mpxB bytesPerRow:8];
        MTLSamplerDescriptor *sdL = [[MTLSamplerDescriptor alloc] init];
        sdL.minFilter = MTLSamplerMinMagFilterLinear;
        sdL.magFilter = MTLSamplerMinMagFilterLinear;
        sdL.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sdL.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdL.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdL.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sdL.normalizedCoordinates = YES;
        id<MTLSamplerState> mSampL = [dev newSamplerStateWithDescriptor:sdL];
        MTLSamplerDescriptor *sdN = [[MTLSamplerDescriptor alloc] init];
        sdN.minFilter = MTLSamplerMinMagFilterNearest;
        sdN.magFilter = MTLSamplerMinMagFilterNearest;
        sdN.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sdN.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdN.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdN.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sdN.normalizedCoordinates = YES;
        id<MTLSamplerState> mSampN = [dev newSamplerStateWithDescriptor:sdN];
        if (!mSampL || !mSampN) {
            [self nm_append:@"multi newSamplerStateWithDescriptor = nil -> METAL MULTI RENDER FAILED\n"];
            return;
        }
        fe = nil;
        id<MTLFunction> fsM = [lib newFunctionWithName:@"hk_multi_frag" constantValues:cv error:&fe];
        if (!fsM) {
            [self nm_append:[NSString stringWithFormat:@"hk_multi_frag -> nil (%@) -> METAL MULTI RENDER FAILED\n",
                fe ? [fe localizedDescription] : @"no error"]];
            return;
        }
        MTLRenderPipelineDescriptor *pdm = [[MTLRenderPipelineDescriptor alloc] init];
        pdm.vertexFunction = vs;
        pdm.fragmentFunction = fsM;
        pdm.vertexDescriptor = vd;
        pdm.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoM = [dev newRenderPipelineStateWithDescriptor:pdm error:&error];
        if (!psoM) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(multi) = nil (%@; mali backend: %@) -> METAL MULTI RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        id<MTLTexture> mTexT = [dev newTextureWithDescriptor:td];
        if (!mTexT) {
            [self nm_append:[NSString stringWithFormat:@"multi dst = nil (mali backend: %@) -> METAL MULTI RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpdm = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdm.colorAttachments[0].texture = mTexT;
        rpdm.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdm.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdm.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLCommandBuffer> cbm = [q commandBuffer];
        id<MTLRenderCommandEncoder> encm = [cbm renderCommandEncoderWithDescriptor:rpdm];
        if (!encm) {
            [self nm_append:[NSString stringWithFormat:@"multi renderCommandEncoder = nil (mali backend: %@) -> METAL MULTI RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        [encm setRenderPipelineState:psoM];
        [encm setVertexBuffer:vb offset:0 atIndex:0];
        [encm setFragmentTexture:mTexA atIndex:0];
        [encm setFragmentTexture:mTexB atIndex:2];
        [encm setFragmentSamplerState:mSampL atIndex:0];
        [encm setFragmentSamplerState:mSampN atIndex:2];
        [encm drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encm endEncoding];
        [cbm commit];
        [cbm waitUntilCompleted];
        error = cbm.error;
        if (cbm.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"multi status %lu, error %@ (mali backend: %s) -> METAL MULTI RENDER FAILED\n",
                (unsigned long)cbm.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t qM[8 * 8 * 4];
        memset(qM, 0, sizeof(qM));
        [mTexT getBytes:qM bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *m_bg = &qM[(0 * 8 + 0) * 4];
        const uint8_t *m_a = &qM[(6 * 8 + 1) * 4];
        const uint8_t *m_b = &qM[(6 * 8 + 6) * 4];
        const uint8_t *m_c = &qM[(1 * 8 + 4) * 4];
        const uint8_t *m_d = &qM[(7 * 8 + 7) * 4];
        int m_bg_ok = m_bg[0] < 24 && m_bg[1] < 24 && m_bg[2] < 24 && m_bg[3] > 200;
        int m_in = 1;
        const uint8_t *mpts[4] = { m_a, m_b, m_c, m_d };
        for (int i = 0; i < 4; i++) {
            const uint8_t *p = mpts[i];
            if (!(p[0] >= 88 && p[0] <= 104 && p[1] >= 56 && p[1] <= 72 &&
                  p[2] >= 88 && p[2] <= 104 && p[3] > 230)) m_in = 0;
        }
        int m_ok = m_bg_ok && m_in;
        [self nm_append:[NSString stringWithFormat:
            @"multi tex0/2 samp0/2 px00=%02x%02x%02x%02x px63=%02x%02x%02x%02x (bg %d mix %d) -> %@\n",
            m_bg[0], m_bg[1], m_bg[2], m_bg[3], m_d[0], m_d[1], m_d[2], m_d[3],
            m_bg_ok, m_in, m_ok ? @"METAL MULTI RENDER WORK" : @"METAL MULTI RENDER FAILED"]];
    }

    // gl1034: texture formats BGRA8Unorm + RGBA16Float sampled into RGBA8Unorm target
    {
        fe = nil;
        id<MTLFunction> fsF = [lib newFunctionWithName:@"hk_texsample_frag" constantValues:cv error:&fe];
        if (!fsF) {
            [self nm_append:[NSString stringWithFormat:@"fmt hk_texsample_frag -> nil (%@) -> METAL FORMAT RENDER FAILED\n",
                fe ? [fe localizedDescription] : @"no error"]];
            return;
        }
        MTLRenderPipelineDescriptor *pdf = [[MTLRenderPipelineDescriptor alloc] init];
        pdf.vertexFunction = vs;
        pdf.fragmentFunction = fsF;
        pdf.vertexDescriptor = vd;
        pdf.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoF = [dev newRenderPipelineStateWithDescriptor:pdf error:&error];
        if (!psoF) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(fmt) = nil (%@; mali backend: %@) -> METAL FORMAT RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        MTLSamplerDescriptor *sdf = [[MTLSamplerDescriptor alloc] init];
        sdf.minFilter = MTLSamplerMinMagFilterLinear;
        sdf.magFilter = MTLSamplerMinMagFilterLinear;
        sdf.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sdf.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdf.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdf.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sdf.normalizedCoordinates = YES;
        id<MTLSamplerState> sampF = [dev newSamplerStateWithDescriptor:sdf];
        if (!sampF) {
            [self nm_append:@"fmt newSamplerStateWithDescriptor = nil -> METAL FORMAT RENDER FAILED\n"];
            return;
        }
        uint8_t qB[8 * 8 * 4];
        uint8_t qF[8 * 8 * 4];
        memset(qB, 0, sizeof(qB));
        memset(qF, 0, sizeof(qF));
        int rB = 0, rF = 0;
        // BGRA8Unorm: memory bytes B=16, G=32, R=48, A=255 -> sampling yields (48,32,16,255)
        {
            MTLTextureDescriptor *tdB = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:2 height:2 mipmapped:NO];
            tdB.usage = MTLTextureUsageShaderRead;
            tdB.storageMode = MTLStorageModeShared;
            id<MTLTexture> src = [dev newTextureWithDescriptor:tdB];
            if (src) {
                uint8_t bpx[2 * 2 * 4] = {
                    16, 32, 48, 255,   16, 32, 48, 255,
                    16, 32, 48, 255,   16, 32, 48, 255,
                };
                [src replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:bpx bytesPerRow:8];
                id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
                if (dst) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = dst;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    if (enc) {
                        [enc setRenderPipelineState:psoF];
                        [enc setVertexBuffer:vb offset:0 atIndex:0];
                        [enc setFragmentTexture:src atIndex:0];
                        [enc setFragmentSamplerState:sampF atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) {
                            [dst getBytes:qB bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                            rB = 1;
                        }
                    }
                }
            }
        }
        // RGBA16Float: half floats (0.5,0.25,0.75,1.0) -> sampling yields (128,64,191,255)
        {
            MTLTextureDescriptor *tdF = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                           width:2 height:2 mipmapped:NO];
            tdF.usage = MTLTextureUsageShaderRead;
            tdF.storageMode = MTLStorageModeShared;
            id<MTLTexture> src = [dev newTextureWithDescriptor:tdF];
            if (src) {
                uint16_t fpx[2 * 2 * 4] = {
                    0x3800, 0x3400, 0x3A00, 0x3C00,   0x3800, 0x3400, 0x3A00, 0x3C00,
                    0x3800, 0x3400, 0x3A00, 0x3C00,   0x3800, 0x3400, 0x3A00, 0x3C00,
                };
                [src replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:fpx bytesPerRow:16];
                id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
                if (dst) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = dst;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    if (enc) {
                        [enc setRenderPipelineState:psoF];
                        [enc setVertexBuffer:vb offset:0 atIndex:0];
                        [enc setFragmentTexture:src atIndex:0];
                        [enc setFragmentSamplerState:sampF atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) {
                            [dst getBytes:qF bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                            rF = 1;
                        }
                    }
                }
            }
        }
        const uint8_t *fb_bg = &qF[(0 * 8 + 0) * 4];
        const uint8_t *fb_d = &qF[(6 * 8 + 6) * 4];
        const uint8_t *bb_bg = &qB[(0 * 8 + 0) * 4];
        const uint8_t *bb_d = &qB[(6 * 8 + 6) * 4];
        int b_bg = rB && bb_bg[0] < 24 && bb_bg[1] < 24 && bb_bg[2] < 24 && bb_bg[3] > 200;
        int f_bg = rF && fb_bg[0] < 24 && fb_bg[1] < 24 && fb_bg[2] < 24 && fb_bg[3] > 200;
        int b_ok = b_bg && bb_d[0] >= 40 && bb_d[0] <= 56 && bb_d[1] >= 24 && bb_d[1] <= 40 &&
                   bb_d[2] >= 8 && bb_d[2] <= 24 && bb_d[3] > 230;
        int f_ok = f_bg && fb_d[0] >= 120 && fb_d[0] <= 136 && fb_d[1] >= 56 && fb_d[1] <= 72 &&
                   fb_d[2] >= 183 && fb_d[2] <= 199 && fb_d[3] > 230;
        [self nm_append:[NSString stringWithFormat:
            @"fmt bgra8=%02x%02x%02x%02x f16=%02x%02x%02x%02x (bg %d bgra %d f16 %d) -> %@\n",
            bb_d[0], bb_d[1], bb_d[2], bb_d[3], fb_d[0], fb_d[1], fb_d[2], fb_d[3],
            (bb_bg[0] < 24 && bb_bg[1] < 24 && bb_bg[2] < 24 && fb_bg[0] < 24 && fb_bg[1] < 24 && fb_bg[2] < 24),
            b_ok, f_ok, (b_ok && f_ok) ? @"METAL FORMAT RENDER WORK" : @"METAL FORMAT RENDER FAILED"]];
    }

    // gl1035: real Mali blits buffer->texture, texture->texture, texture->buffer
    {
        MTLTextureDescriptor *td4b = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:4 height:4 mipmapped:NO];
        td4b.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        td4b.storageMode = MTLStorageModeShared;
        id<MTLTexture> blitA = [dev newTextureWithDescriptor:td4b];
        id<MTLTexture> blitB = [dev newTextureWithDescriptor:td4b];
        id<MTLBuffer> blitSrc = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> blitDst = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        if (!blitA || !blitB || !blitSrc || !blitDst) {
            [self nm_append:[NSString stringWithFormat:@"blit objects = nil (mali backend: %@) -> METAL BLIT RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        uint8_t *bsp = (uint8_t *)blitSrc.contents;
        uint8_t *bdp = (uint8_t *)blitDst.contents;
        memset(bsp, 0, 256);
        memset(bdp, 0, 256);
        for (unsigned y = 0; y < 4; y++) {
            for (unsigned x = 0; x < 4; x++) {
                uint8_t *p = bsp + y * 64 + x * 4;
                p[0] = (uint8_t)(32 + x * 16);
                p[1] = (uint8_t)(64 + y * 16);
                p[2] = 200;
                p[3] = 255;
            }
        }
        id<MTLCommandBuffer> cbBl = [q commandBuffer];
        id<MTLBlitCommandEncoder> be = [cbBl blitCommandEncoder];
        if (!be) {
            [self nm_append:@"blit command encoder = nil -> METAL BLIT RENDER FAILED\n"];
            return;
        }
        [be copyFromBuffer:blitSrc sourceOffset:0 sourceBytesPerRow:64 sourceBytesPerImage:256
                sourceSize:MTLSizeMake(4, 4, 1) toTexture:blitA destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromTexture:blitA sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(4, 4, 1) toTexture:blitB destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be copyFromTexture:blitB sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(4, 4, 1) toBuffer:blitDst destinationOffset:0
     destinationBytesPerRow:64 destinationBytesPerImage:256];
        [be endEncoding];
        [cbBl commit];
        [cbBl waitUntilCompleted];
        error = cbBl.error;
        if (cbBl.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"blit status %lu, error %@ (mali backend: %s) -> METAL BLIT RENDER FAILED\n",
                (unsigned long)cbBl.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t apx[4 * 4 * 4], bpx[4 * 4 * 4];
        memset(apx, 0, sizeof(apx));
        memset(bpx, 0, sizeof(bpx));
        [blitA getBytes:apx bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        [blitB getBytes:bpx bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        const uint8_t *ap = apx + (2 * 4 + 1) * 4;
        const uint8_t *bp = bpx + (2 * 4 + 1) * 4;
        const uint8_t *dp = bdp + 2 * 64 + 1 * 4;
        const uint8_t *d30 = bdp + 0 * 64 + 3 * 4;
        int b2t_ok = ap[0] == 48 && ap[1] == 96 && ap[2] == 200 && ap[3] == 255;
        int t2t_ok = bp[0] == 48 && bp[1] == 96 && bp[2] == 200 && bp[3] == 255;
        int t2b_ok = dp[0] == 48 && dp[1] == 96 && dp[2] == 200 && dp[3] == 255 &&
                     d30[0] == 80 && d30[1] == 64 && d30[2] == 200 && d30[3] == 255;
        [self nm_append:[NSString stringWithFormat:
            @"blit b2t=%02x%02x%02x%02x t2t=%02x%02x%02x%02x t2b=%02x%02x%02x%02x (b2t %d t2t %d t2b %d) -> %@\n",
            ap[0], ap[1], ap[2], ap[3], bp[0], bp[1], bp[2], bp[3], dp[0], dp[1], dp[2], dp[3],
            b2t_ok, t2t_ok, t2b_ok,
            (b2t_ok && t2t_ok && t2b_ok) ? @"METAL BLIT RENDER WORK" : @"METAL BLIT RENDER FAILED"]];
    }

    // gl1036: mipmap resource layer + generateMipmaps + explicit LOD sampling
    {
        MTLTextureDescriptor *tdMip = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:4 height:4 mipmapped:YES];
        tdMip.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        tdMip.storageMode = MTLStorageModeShared;
        id<MTLTexture> mipTex = [dev newTextureWithDescriptor:tdMip];
        if (!mipTex) {
            [self nm_append:[NSString stringWithFormat:@"mip texture = nil (mali backend: %@) -> METAL MIP RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        uint8_t cpx[4 * 4 * 4];
        for (unsigned y = 0; y < 4; y++) {
            for (unsigned x = 0; x < 4; x++) {
                uint8_t *p = cpx + (y * 4 + x) * 4;
                if (((x + y) & 1u) == 0u) { p[0] = 255; p[1] = 0; p[2] = 0; p[3] = 255; }
                else { p[0] = 0; p[1] = 0; p[2] = 255; p[3] = 255; }
            }
        }
        [mipTex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:cpx bytesPerRow:16];
        id<MTLCommandBuffer> cbMip = [q commandBuffer];
        id<MTLBlitCommandEncoder> bm = [cbMip blitCommandEncoder];
        if (!bm) {
            [self nm_append:@"mip blit encoder = nil -> METAL MIP RENDER FAILED\n"];
            return;
        }
        [bm generateMipmapsForTexture:mipTex];
        [bm endEncoding];
        [cbMip commit];
        [cbMip waitUntilCompleted];
        error = cbMip.error;
        if (cbMip.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"mip status %lu, error %@ (mali backend: %s) -> METAL MIP RENDER FAILED\n",
                (unsigned long)cbMip.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t l1[2 * 2 * 4], l2[1 * 1 * 4];
        memset(l1, 0, sizeof(l1));
        memset(l2, 0, sizeof(l2));
        [mipTex getBytes:l1 bytesPerRow:8 fromRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:1];
        [mipTex getBytes:l2 bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:2];
        int l1_ok = 1;
        for (unsigned k = 0; k < 4; k++) {
            const uint8_t *p = l1 + k * 4;
            if (!(p[0] >= 112 && p[0] <= 144 && p[1] < 12 && p[2] >= 112 && p[2] <= 144 && p[3] > 230))
                l1_ok = 0;
        }
        int l2_ok = l2[0] >= 112 && l2[0] <= 144 && l2[1] < 12 && l2[2] >= 112 && l2[2] <= 144 && l2[3] > 230;
        fe = nil;
        id<MTLFunction> fsL = [lib newFunctionWithName:@"hk_texlod_frag" constantValues:cv error:&fe];
        if (!fsL) {
            [self nm_append:[NSString stringWithFormat:@"hk_texlod_frag -> nil (%@) -> METAL MIP RENDER FAILED\n",
                fe ? [fe localizedDescription] : @"no error"]];
            return;
        }
        MTLRenderPipelineDescriptor *pdl = [[MTLRenderPipelineDescriptor alloc] init];
        pdl.vertexFunction = vs;
        pdl.fragmentFunction = fsL;
        pdl.vertexDescriptor = vd;
        pdl.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoL = [dev newRenderPipelineStateWithDescriptor:pdl error:&error];
        if (!psoL) {
            [self nm_append:[NSString stringWithFormat:@"newRenderPipelineStateWithDescriptor(mip) = nil (%@; mali backend: %@) -> METAL MIP RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        MTLSamplerDescriptor *sdm = [[MTLSamplerDescriptor alloc] init];
        sdm.minFilter = MTLSamplerMinMagFilterLinear;
        sdm.magFilter = MTLSamplerMinMagFilterLinear;
        sdm.mipFilter = MTLSamplerMipFilterNearest;
        sdm.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdm.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdm.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sdm.normalizedCoordinates = YES;
        id<MTLSamplerState> sampM = [dev newSamplerStateWithDescriptor:sdm];
        if (!sampM) {
            [self nm_append:@"mip newSamplerStateWithDescriptor = nil -> METAL MIP RENDER FAILED\n"];
            return;
        }
        id<MTLTexture> mipDst = [dev newTextureWithDescriptor:td];
        if (!mipDst) {
            [self nm_append:[NSString stringWithFormat:@"mip dst = nil (mali backend: %@) -> METAL MIP RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            return;
        }
        MTLRenderPassDescriptor *rpdmp = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdmp.colorAttachments[0].texture = mipDst;
        rpdmp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdmp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdmp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLCommandBuffer> cbmp = [q commandBuffer];
        id<MTLRenderCommandEncoder> encmp = [cbmp renderCommandEncoderWithDescriptor:rpdmp];
        if (!encmp) {
            [self nm_append:@"mip renderCommandEncoder = nil -> METAL MIP RENDER FAILED\n"];
            return;
        }
        [encmp setRenderPipelineState:psoL];
        [encmp setVertexBuffer:vb offset:0 atIndex:0];
        [encmp setFragmentTexture:mipTex atIndex:0];
        [encmp setFragmentSamplerState:sampM atIndex:0];
        [encmp drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encmp endEncoding];
        [cbmp commit];
        [cbmp waitUntilCompleted];
        error = cbmp.error;
        if (cbmp.status != MTLCommandBufferStatusCompleted || error) {
            [self nm_append:[NSString stringWithFormat:@"mip render status %lu, error %@ (mali backend: %s) -> METAL MIP RENDER FAILED\n",
                (unsigned long)cbmp.status, error ? [error localizedDescription] : @"none",
                nm_mali_backend_last_error().UTF8String]];
            return;
        }
        uint8_t qmp[8 * 8 * 4];
        memset(qmp, 0, sizeof(qmp));
        [mipDst getBytes:qmp bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        const uint8_t *mp_bg = &qmp[(0 * 8 + 0) * 4];
        const uint8_t *mp_d = &qmp[(6 * 8 + 6) * 4];
        const uint8_t *mp_a = &qmp[(6 * 8 + 1) * 4];
        int mp_bg_ok = mp_bg[0] < 24 && mp_bg[1] < 24 && mp_bg[2] < 24 && mp_bg[3] > 200;
        int mp_in = 1;
        const uint8_t *mppts[2] = { mp_d, mp_a };
        for (int i = 0; i < 2; i++) {
            const uint8_t *p = mppts[i];
            if (!(p[0] >= 112 && p[0] <= 144 && p[1] < 12 && p[2] >= 112 && p[2] <= 144 && p[3] > 230))
                mp_in = 0;
        }
        int mip_ok = l1_ok && l2_ok && mp_bg_ok && mp_in;
        [self nm_append:[NSString stringWithFormat:
            @"mip lvl1=%02x%02x%02x%02x lvl2=%02x%02x%02x%02x lod1=%02x%02x%02x%02x (l1 %d l2 %d lod %d) -> %@\n",
            l1[0], l1[1], l1[2], l1[3], l2[0], l2[1], l2[2], l2[3],
            mp_d[0], mp_d[1], mp_d[2], mp_d[3],
            l1_ok, l2_ok, (mp_bg_ok && mp_in),
            mip_ok ? @"METAL MIP RENDER WORK" : @"METAL MIP RENDER FAILED"]];
    }

    // gl1037a: formats RGBA8Unorm_sRGB + R32Float
    {
        fe = nil;
        id<MTLFunction> fsG = [lib newFunctionWithName:@"hk_texsample_frag" constantValues:cv error:&fe];
        if (!fsG) {
            [self nm_append:@"fmt2 hk_texsample_frag -> nil -> METAL FORMAT2 RENDER FAILED\n"];
            return;
        }
        MTLRenderPipelineDescriptor *pdg = [[MTLRenderPipelineDescriptor alloc] init];
        pdg.vertexFunction = vs;
        pdg.fragmentFunction = fsG;
        pdg.vertexDescriptor = vd;
        pdg.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pdg error:&error];
        if (!psoG) {
            [self nm_append:[NSString stringWithFormat:@"fmt2 pso nil (%@; %@) -> METAL FORMAT2 RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            return;
        }
        MTLSamplerDescriptor *sdg = [[MTLSamplerDescriptor alloc] init];
        sdg.minFilter = MTLSamplerMinMagFilterLinear;
        sdg.magFilter = MTLSamplerMinMagFilterLinear;
        sdg.mipFilter = MTLSamplerMipFilterNotMipmapped;
        sdg.sAddressMode = MTLSamplerAddressModeClampToEdge;
        sdg.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sdg.rAddressMode = MTLSamplerAddressModeClampToEdge;
        sdg.normalizedCoordinates = YES;
        id<MTLSamplerState> sampG = [dev newSamplerStateWithDescriptor:sdg];
        uint8_t qSrgb[8 * 8 * 4], qR32[8 * 8 * 4];
        memset(qSrgb, 0, sizeof(qSrgb));
        memset(qR32, 0, sizeof(qR32));
        int rSrgb = 0, rR32 = 0;
        {
            MTLTextureDescriptor *tdG = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB
                                                                                         width:2 height:2 mipmapped:NO];
            tdG.usage = MTLTextureUsageShaderRead;
            tdG.storageMode = MTLStorageModeShared;
            id<MTLTexture> src = [dev newTextureWithDescriptor:tdG];
            if (src && sampG) {
                uint8_t px[2 * 2 * 4];
                for (unsigned k = 0; k < 4; k++) {
                    px[k * 4 + 0] = 128; px[k * 4 + 1] = 64; px[k * 4 + 2] = 192; px[k * 4 + 3] = 255;
                }
                [src replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:px bytesPerRow:8];
                id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
                if (dst) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = dst;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    if (enc) {
                        [enc setRenderPipelineState:psoG];
                        [enc setVertexBuffer:vb offset:0 atIndex:0];
                        [enc setFragmentTexture:src atIndex:0];
                        [enc setFragmentSamplerState:sampG atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) {
                            [dst getBytes:qSrgb bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                            rSrgb = 1;
                        }
                    }
                }
            }
        }
        {
            MTLTextureDescriptor *tdG = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                         width:2 height:2 mipmapped:NO];
            tdG.usage = MTLTextureUsageShaderRead;
            tdG.storageMode = MTLStorageModeShared;
            id<MTLTexture> src = [dev newTextureWithDescriptor:tdG];
            if (src && sampG) {
                float px[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
                [src replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:px bytesPerRow:8];
                id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
                if (dst) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = dst;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    if (enc) {
                        [enc setRenderPipelineState:psoG];
                        [enc setVertexBuffer:vb offset:0 atIndex:0];
                        [enc setFragmentTexture:src atIndex:0];
                        [enc setFragmentSamplerState:sampG atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                        if (cb.status == MTLCommandBufferStatusCompleted && !cb.error) {
                            [dst getBytes:qR32 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                            rR32 = 1;
                        }
                    }
                }
            }
        }
        const uint8_t *gs_bg = &qSrgb[0];
        const uint8_t *gs_d = &qSrgb[(6 * 8 + 6) * 4];
        const uint8_t *gr_bg = &qR32[0];
        const uint8_t *gr_d = &qR32[(6 * 8 + 6) * 4];
        int srgb_ok = rSrgb && gs_bg[0] < 24 && gs_bg[1] < 24 && gs_bg[2] < 24 &&
                      gs_d[0] >= 48 && gs_d[0] <= 62 && gs_d[1] >= 8 && gs_d[1] <= 20 &&
                      gs_d[2] >= 126 && gs_d[2] <= 142 && gs_d[3] > 230;
        int r32_ok = rR32 && gr_bg[0] < 24 && gr_bg[1] < 24 && gr_bg[2] < 24 &&
                     gr_d[0] >= 120 && gr_d[0] <= 136 && gr_d[1] < 12 && gr_d[2] < 12 && gr_d[3] > 230;
        [self nm_append:[NSString stringWithFormat:
            @"fmt2 srgb=%02x%02x%02x%02x r32f=%02x%02x%02x%02x (srgb %d r32f %d) -> %@\n",
            gs_d[0], gs_d[1], gs_d[2], gs_d[3], gr_d[0], gr_d[1], gr_d[2], gr_d[3],
            srgb_ok, r32_ok, (srgb_ok && r32_ok) ? @"METAL FORMAT2 RENDER WORK" : @"METAL FORMAT2 RENDER FAILED"]];
    }

    // gl1037b: render pass store action (Load+Store preserves; DontCare completes)
    {
        id<MTLTexture> saTex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> saTex2 = [dev newTextureWithDescriptor:td];
        if (!saTex || !saTex2) {
            [self nm_append:@"store tex = nil -> METAL STORE RENDER FAILED\n"];
            return;
        }
        uint8_t green[8 * 8 * 4];
        for (unsigned k = 0; k < 64; k++) {
            green[k * 4 + 0] = 0; green[k * 4 + 1] = 255; green[k * 4 + 2] = 0; green[k * 4 + 3] = 255;
        }
        [saTex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:green bytesPerRow:32];
        MTLRenderPassDescriptor *rpdSA = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdSA.colorAttachments[0].texture = saTex;
        rpdSA.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpdSA.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cbSA = [q commandBuffer];
        id<MTLRenderCommandEncoder> encSA = [cbSA renderCommandEncoderWithDescriptor:rpdSA];
        if (!encSA) {
            [self nm_append:@"store encoder nil -> METAL STORE RENDER FAILED\n"];
            return;
        }
        [encSA setRenderPipelineState:pso];
        [encSA setVertexBuffer:vb offset:0 atIndex:0];
        [encSA drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encSA endEncoding];
        [cbSA commit];
        [cbSA waitUntilCompleted];
        error = cbSA.error;
        int sa_done = (cbSA.status == MTLCommandBufferStatusCompleted && !error);
        uint8_t qsa[8 * 8 * 4];
        memset(qsa, 0, sizeof(qsa));
        [saTex getBytes:qsa bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        int sa_bg_ok = qsa[1] > 200 && qsa[0] < 30 && qsa[2] < 30;
        int sa_drawn = 0;
        for (unsigned k = 0; k < 64; k++) {
            const uint8_t *p = qsa + k * 4;
            if (!(p[1] > 200 && p[0] < 30 && p[2] < 30)) sa_drawn++;
        }
        int sa_ok = sa_done && sa_bg_ok && sa_drawn > 8;
        MTLRenderPassDescriptor *rpdSB = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdSB.colorAttachments[0].texture = saTex2;
        rpdSB.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdSB.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        rpdSB.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
        id<MTLCommandBuffer> cbSB = [q commandBuffer];
        id<MTLRenderCommandEncoder> encSB = [cbSB renderCommandEncoderWithDescriptor:rpdSB];
        if (encSB) {
            [encSB setRenderPipelineState:pso];
            [encSB setVertexBuffer:vb offset:0 atIndex:0];
            [encSB drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [encSB endEncoding];
            [cbSB commit];
            [cbSB waitUntilCompleted];
        }
        int dc_ok = (encSB != nil && cbSB.status == MTLCommandBufferStatusCompleted && !cbSB.error);
        [self nm_append:[NSString stringWithFormat:
            @"store load_bg=%02x%02x%02x%02x drawn=%d dontcare=%d -> %@\n",
            qsa[0], qsa[1], qsa[2], qsa[3], sa_drawn, dc_ok,
            (sa_ok && dc_ok) ? @"METAL STORE RENDER WORK" : @"METAL STORE RENDER FAILED"]];
    }

    // gl1037c: fence update/wait between command buffers
    {
        id<MTLTexture> syncTex = [dev newTextureWithDescriptor:td];
        id<MTLFence> fence = [dev newFence];
        if (!syncTex || !fence) {
            [self nm_append:@"sync tex/fence = nil -> METAL SYNC RENDER FAILED\n"];
            return;
        }
        MTLRenderPassDescriptor *rpdS1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdS1.colorAttachments[0].texture = syncTex;
        rpdS1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpdS1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpdS1.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.0, 0.0, 1.0);
        id<MTLCommandBuffer> cbS1 = [q commandBuffer];
        id<MTLRenderCommandEncoder> encS1 = [cbS1 renderCommandEncoderWithDescriptor:rpdS1];
        if (!encS1) {
            [self nm_append:@"sync enc1 = nil -> METAL SYNC RENDER FAILED\n"];
            return;
        }
        [encS1 setRenderPipelineState:pso];
        [encS1 setVertexBuffer:vb offset:0 atIndex:0];
        [encS1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encS1 endEncoding];
        id<MTLBlitCommandEncoder> blS1 = [cbS1 blitCommandEncoder];
        if (!blS1) {
            [self nm_append:@"sync blit1 = nil -> METAL SYNC RENDER FAILED\n"];
            return;
        }
        [blS1 updateFence:fence];
        [blS1 endEncoding];
        [cbS1 commit];
        [cbS1 waitUntilCompleted];
        int s1_ok = (cbS1.status == MTLCommandBufferStatusCompleted && !cbS1.error);
        id<MTLCommandBuffer> cbS2 = [q commandBuffer];
        id<MTLBlitCommandEncoder> blS2 = [cbS2 blitCommandEncoder];
        if (!blS2) {
            [self nm_append:@"sync blit2 = nil -> METAL SYNC RENDER FAILED\n"];
            return;
        }
        [blS2 waitForFence:fence];
        [blS2 endEncoding];
        MTLRenderPassDescriptor *rpdS2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpdS2.colorAttachments[0].texture = syncTex;
        rpdS2.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpdS2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encS2 = [cbS2 renderCommandEncoderWithDescriptor:rpdS2];
        if (!encS2) {
            [self nm_append:@"sync enc2 = nil -> METAL SYNC RENDER FAILED\n"];
            return;
        }
        [encS2 setRenderPipelineState:pso];
        [encS2 setVertexBuffer:vb offset:0 atIndex:0];
        [encS2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encS2 endEncoding];
        [cbS2 commit];
        [cbS2 waitUntilCompleted];
        error = cbS2.error;
        int s2_ok = (cbS2.status == MTLCommandBufferStatusCompleted && !error);
        uint8_t qsy[8 * 8 * 4];
        memset(qsy, 0, sizeof(qsy));
        [syncTex getBytes:qsy bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        int sy_bg_ok = qsy[0] > 200 && qsy[1] < 30 && qsy[2] < 30;
        int sy_drawn = 0;
        for (unsigned k = 0; k < 64; k++) {
            const uint8_t *p = qsy + k * 4;
            if (!(p[0] > 200 && p[1] < 30 && p[2] < 30)) sy_drawn++;
        }
        int sy_ok = s1_ok && s2_ok && sy_bg_ok && sy_drawn > 8;
        [self nm_append:[NSString stringWithFormat:
            @"sync fence bg=%02x%02x%02x%02x drawn=%d (cb1 %d cb2 %d) -> %@\n",
            qsy[0], qsy[1], qsy[2], qsy[3], sy_drawn, s1_ok, s2_ok,
            sy_ok ? @"METAL SYNC RENDER WORK" : @"METAL SYNC RENDER FAILED"]];
    }

    // gl1037d: MSAA 4x render pass + MultisampleResolve / StoreAndMultisampleResolve
    {
        setenv("NATIVE_METAL_SINGLE_SAMPLE", "0", 1);
        MTLTextureDescriptor *tdMs = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:8 height:8 mipmapped:NO];
        tdMs.textureType = MTLTextureType2DMultisample;
        tdMs.sampleCount = 4;
        tdMs.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        tdMs.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msaaA = [dev newTextureWithDescriptor:tdMs];
        id<MTLTexture> msaaB = [dev newTextureWithDescriptor:tdMs];
        id<MTLTexture> resA = [dev newTextureWithDescriptor:td];
        id<MTLTexture> resB = [dev newTextureWithDescriptor:td];
        if (!msaaA || !msaaB || !resA || !resB) {
            [self nm_append:[NSString stringWithFormat:@"msaa objects = nil (mali backend: %@) -> METAL MSAA RENDER FAILED\n",
                nm_mali_backend_last_error()]];
            unsetenv("NATIVE_METAL_SINGLE_SAMPLE");
            return;
        }
        MTLRenderPipelineDescriptor *pdms = [[MTLRenderPipelineDescriptor alloc] init];
        pdms.vertexFunction = vs;
        pdms.fragmentFunction = fs;
        pdms.vertexDescriptor = vd;
        pdms.rasterSampleCount = 4;
        pdms.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoMs = [dev newRenderPipelineStateWithDescriptor:pdms error:&error];
        if (!psoMs) {
            [self nm_append:[NSString stringWithFormat:@"msaa pso = nil (%@; mali backend: %@) -> METAL MSAA RENDER FAILED\n",
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
            unsetenv("NATIVE_METAL_SINGLE_SAMPLE");
            return;
        }
        int msaa_rs[2] = { 0, 0 };
        for (int pass = 0; pass < 2; pass++) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = (pass == 0) ? msaaA : msaaB;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = (pass == 0) ? MTLStoreActionMultisampleResolve
                                                              : MTLStoreActionStoreAndMultisampleResolve;
            rpd.colorAttachments[0].resolveTexture = (pass == 0) ? resA : resB;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            if (!enc) {
                unsetenv("NATIVE_METAL_SINGLE_SAMPLE");
                [self nm_append:@"msaa renderCommandEncoder = nil -> METAL MSAA RENDER FAILED\n"];
                return;
            }
            [enc setRenderPipelineState:psoMs];
            [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
                [self nm_append:[NSString stringWithFormat:@"msaa pass %d status %lu, error %@ (mali backend: %s) -> METAL MSAA RENDER FAILED\n",
                    pass, (unsigned long)cb.status, cb.error ? [cb.error localizedDescription] : @"none",
                    nm_mali_backend_last_error().UTF8String]];
                unsetenv("NATIVE_METAL_SINGLE_SAMPLE");
                return;
            }
            msaa_rs[pass] = 1;
        }
        uint8_t qA[8 * 8 * 4], qB[8 * 8 * 4];
        memset(qA, 0, sizeof(qA));
        memset(qB, 0, sizeof(qB));
        [resA getBytes:qA bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        [resB getBytes:qB bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        int r1_ok = 1, r2_ok = 1, n1 = 0, n2 = 0;
        for (unsigned k = 0; k < 64; k++) {
            const uint8_t *p = qA + k * 4;
            if (p[0] < 24 && p[1] < 24 && p[2] < 24) continue;
            n1++;
            if (p[3] < 200) r1_ok = 0;
            const uint8_t *q = qB + k * 4;
            if (q[0] < 24 && q[1] < 24 && q[2] < 24) continue;
            n2++;
            if (q[3] < 200) r2_ok = 0;
        }
        r1_ok = r1_ok && n1 > 8 && qA[0] < 24 && qA[1] < 24 && qA[2] < 24;
        r2_ok = r2_ok && n2 > 8 && qB[0] < 24 && qB[1] < 24 && qB[2] < 24;
        const uint8_t *mA = &qA[(6 * 8 + 6) * 4];
        const uint8_t *mB = &qB[(6 * 8 + 6) * 4];
        int msaa_ok = (msaa_rs[0] && msaa_rs[1] && r1_ok && r2_ok);
        [self nm_append:[NSString stringWithFormat:
            @"msaa 4x resolve=%02x%02x%02x%02x s+r=%02x%02x%02x%02x (r1 %d r2 %d px %d/%d) -> %@\n",
            mA[0], mA[1], mA[2], mA[3], mB[0], mB[1], mB[2], mB[3],
            r1_ok, r2_ok, n1, n2,
            msaa_ok ? @"METAL MSAA RENDER WORK" : @"METAL MSAA RENDER FAILED"]];
        unsetenv("NATIVE_METAL_SINGLE_SAMPLE");
    }

    // gl1039a: MRT (two colour attachments, fragment outputs c0=vertex colour, c1=ff0040bf)
    {
        fe = nil;
        id<MTLFunction> fsM = [lib newFunctionWithName:@"hk_mrt_frag" constantValues:cv error:&fe];
        id<MTLRenderPipelineState> psoM = nil;
        MTLRenderPipelineDescriptor *pm = nil;
        if (fsM) {
            pm = [[MTLRenderPipelineDescriptor alloc] init];
            pm.vertexFunction = vs;
            pm.fragmentFunction = fsM;
            pm.vertexDescriptor = vd;
            pm.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pm.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
            error = nil;
            psoM = [dev newRenderPipelineStateWithDescriptor:pm error:&error];
        }
        id<MTLTexture> mrtA = psoM ? [dev newTextureWithDescriptor:td] : nil;
        id<MTLTexture> mrtB = psoM ? [dev newTextureWithDescriptor:td] : nil;
        if (!fsM || !psoM || !mrtA || !mrtB) {
            [self nm_append:[NSString stringWithFormat:
                @"mrt setup failed (fs %d pso %d tex %d/%d; %@; mali: %@) -> METAL MRT RENDER FAILED\n",
                fsM != nil, psoM != nil, mrtA != nil, mrtB != nil,
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rm = [MTLRenderPassDescriptor renderPassDescriptor];
            rm.colorAttachments[0].texture = mrtA;
            rm.colorAttachments[0].loadAction = MTLLoadActionClear;
            rm.colorAttachments[0].storeAction = MTLStoreActionStore;
            rm.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            rm.colorAttachments[1].texture = mrtB;
            rm.colorAttachments[1].loadAction = MTLLoadActionClear;
            rm.colorAttachments[1].storeAction = MTLStoreActionStore;
            rm.colorAttachments[1].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLCommandBuffer> cbm = [q commandBuffer];
            id<MTLRenderCommandEncoder> em = [cbm renderCommandEncoderWithDescriptor:rm];
            if (!em) {
                [self nm_append:[NSString stringWithFormat:
                    @"mrt encoder = nil (mali: %@) -> METAL MRT RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [em setRenderPipelineState:psoM];
                [em setVertexBuffer:vb offset:0 atIndex:0];
                [em drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [em endEncoding];
                [cbm commit];
                [cbm waitUntilCompleted];
                error = cbm.error;
                if (cbm.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"mrt status %lu error %@ (mali: %@) -> METAL MRT RENDER FAILED\n",
                        (unsigned long)cbm.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qM0[8 * 8 * 4], qM1[8 * 8 * 4];
                    memset(qM0, 0, sizeof(qM0));
                    memset(qM1, 0, sizeof(qM1));
                    [mrtA getBytes:qM0 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    [mrtB getBytes:qM1 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    int n0 = 0, n1 = 0;
                    for (unsigned k = 0; k < 64; k++) {
                        if (qM0[k * 4] > 23 || qM0[k * 4 + 1] > 23 || qM0[k * 4 + 2] > 23) n0++;
                        if (qM1[k * 4] > 23 || qM1[k * 4 + 1] > 23 || qM1[k * 4 + 2] > 23) n1++;
                    }
                    const uint8_t *m0r = &qM0[(6 * 8 + 1) * 4];
                    const uint8_t *m0g = &qM0[(6 * 8 + 6) * 4];
                    const uint8_t *m1p = &qM1[(6 * 8 + 1) * 4];
                    const uint8_t *m1q = &qM1[(6 * 8 + 6) * 4];
                    int bg_ok = qM0[0] < 24 && qM0[1] < 24 && qM0[2] < 24 &&
                                qM1[0] < 24 && qM1[1] < 24 && qM1[2] < 24;
                    int c0r_ok = m0r[0] > m0r[1] + 40 && m0r[0] > m0r[2] + 40 && m0r[0] > 60;
                    int c0g_ok = m0g[1] > m0g[0] + 40 && m0g[1] > m0g[2] + 40 && m0g[1] > 60;
                    int c1_ok = m1p[0] > 230 && m1p[1] < 20 && m1p[2] >= 48 && m1p[2] <= 80 &&
                                m1p[3] >= 170 && m1p[3] <= 215 &&
                                m1q[0] > 230 && m1q[1] < 20 && m1q[2] >= 48 && m1q[2] <= 80 &&
                                m1q[3] >= 170 && m1q[3] <= 215;
                    int mrt_ok = bg_ok && c0r_ok && c0g_ok && c1_ok && n0 > 8 && n1 > 8;
                    [self nm_append:[NSString stringWithFormat:
                        @"mrt c0=%02x%02x%02x%02x c1=%02x%02x%02x%02x (bg %d c0r %d c0g %d c1 %d px %d/%d) -> %@\n",
                        m0r[0], m0r[1], m0r[2], m0r[3], m1p[0], m1p[1], m1p[2], m1p[3],
                        bg_ok, c0r_ok, c0g_ok, c1_ok, n0, n1,
                        mrt_ok ? @"METAL MRT RENDER WORK" : @"METAL MRT RENDER FAILED"]];
                }
            }
        }
    }

    // gl1039b: scissor rect clips drawing to (2,2,4,4)
    {
        id<MTLTexture> scTex = [dev newTextureWithDescriptor:td];
        if (!scTex) {
            [self nm_append:[NSString stringWithFormat:
                @"scissor tex = nil (mali: %@) -> METAL SCISSOR RENDER FAILED\n",
                nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rpdSc = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdSc.colorAttachments[0].texture = scTex;
            rpdSc.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpdSc.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpdSc.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLCommandBuffer> cbSc = [q commandBuffer];
            id<MTLRenderCommandEncoder> encSc = [cbSc renderCommandEncoderWithDescriptor:rpdSc];
            if (!encSc) {
                [self nm_append:[NSString stringWithFormat:
                    @"scissor encoder = nil (mali: %@) -> METAL SCISSOR RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [encSc setRenderPipelineState:pso];
                [encSc setVertexBuffer:vb offset:0 atIndex:0];
                [encSc setScissorRect:(MTLScissorRect){ 2, 2, 4, 4 }];
                [encSc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encSc endEncoding];
                [cbSc commit];
                [cbSc waitUntilCompleted];
                error = cbSc.error;
                if (cbSc.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"scissor status %lu error %@ (mali: %@) -> METAL SCISSOR RENDER FAILED\n",
                        (unsigned long)cbSc.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qSc[8 * 8 * 4];
                    memset(qSc, 0, sizeof(qSc));
                    [scTex getBytes:qSc bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    const uint8_t *pc = &qSc[(3 * 8 + 3) * 4];
                    const uint8_t *p61 = &qSc[(6 * 8 + 1) * 4];
                    const uint8_t *p66 = &qSc[(6 * 8 + 6) * 4];
                    int n_in = 0, n_out = 0;
                    for (unsigned y = 0; y < 8; y++) {
                        for (unsigned x = 0; x < 8; x++) {
                            const uint8_t *p = &qSc[(y * 8 + x) * 4];
                            int lit = p[0] > 23 || p[1] > 23 || p[2] > 23;
                            if (x >= 2 && x < 6 && y >= 2 && y < 6) { if (lit) n_in++; }
                            else if (lit) n_out++;
                        }
                    }
                    int in_ok = pc[0] > 23 || pc[1] > 23 || pc[2] > 23;
                    int out_ok = p61[0] < 24 && p61[1] < 24 && p61[2] < 24 &&
                                 p66[0] < 24 && p66[1] < 24 && p66[2] < 24;
                    int sc_ok = in_ok && out_ok && n_in > 0 && n_out == 0;
                    [self nm_append:[NSString stringWithFormat:
                        @"scissor px33=%02x%02x%02x%02x px61=%02x%02x%02x%02x px66=%02x%02x%02x%02x (in %d out %d px %d/%d) -> %@\n",
                        pc[0], pc[1], pc[2], pc[3], p61[0], p61[1], p61[2], p61[3],
                        p66[0], p66[1], p66[2], p66[3], in_ok, out_ok, n_in, n_out,
                        sc_ok ? @"METAL SCISSOR RENDER WORK" : @"METAL SCISSOR RENDER FAILED"]];
                }
            }
        }
    }

    // gl1039c: colour write mask red-only over a blue clear (green/blue/alpha preserved)
    {
        MTLRenderPipelineDescriptor *pw = [[MTLRenderPipelineDescriptor alloc] init];
        pw.vertexFunction = vs;
        pw.fragmentFunction = fs;
        pw.vertexDescriptor = vd;
        pw.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pw.colorAttachments[0].writeMask = MTLColorWriteMaskRed;
        error = nil;
        id<MTLRenderPipelineState> psoW = [dev newRenderPipelineStateWithDescriptor:pw error:&error];
        id<MTLTexture> wmTex = psoW ? [dev newTextureWithDescriptor:td] : nil;
        if (!psoW || !wmTex) {
            [self nm_append:[NSString stringWithFormat:
                @"wmask setup failed (pso %d tex %d; %@; mali: %@) -> METAL WMASK RENDER FAILED\n",
                psoW != nil, wmTex != nil,
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        } else {
            uint8_t blue[8 * 8 * 4];
            for (unsigned k = 0; k < 64; k++) {
                blue[k * 4 + 0] = 0; blue[k * 4 + 1] = 0; blue[k * 4 + 2] = 255; blue[k * 4 + 3] = 255;
            }
            [wmTex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:blue bytesPerRow:32];
            MTLRenderPassDescriptor *rpdW = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdW.colorAttachments[0].texture = wmTex;
            rpdW.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rpdW.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cbW = [q commandBuffer];
            id<MTLRenderCommandEncoder> encW = [cbW renderCommandEncoderWithDescriptor:rpdW];
            if (!encW) {
                [self nm_append:[NSString stringWithFormat:
                    @"wmask encoder = nil (mali: %@) -> METAL WMASK RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [encW setRenderPipelineState:psoW];
                [encW setVertexBuffer:vb offset:0 atIndex:0];
                [encW drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encW endEncoding];
                [cbW commit];
                [cbW waitUntilCompleted];
                error = cbW.error;
                if (cbW.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"wmask status %lu error %@ (mali: %@) -> METAL WMASK RENDER FAILED\n",
                        (unsigned long)cbW.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qWm[8 * 8 * 4];
                    memset(qWm, 0, sizeof(qWm));
                    [wmTex getBytes:qWm bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    const uint8_t *pr = &qWm[(6 * 8 + 1) * 4];
                    int drawn = 0, gb_ok = 1;
                    for (unsigned k = 0; k < 64; k++) {
                        const uint8_t *p = &qWm[k * 4];
                        if (p[0] > 12) drawn++;
                        if (p[1] >= 12 || p[2] < 240 || p[3] < 240) gb_ok = 0;
                    }
                    int r_ok = pr[0] > 150 && pr[1] < 12 && pr[2] > 240 && pr[3] > 240;
                    int wm_ok = r_ok && gb_ok && drawn > 8;
                    [self nm_append:[NSString stringWithFormat:
                        @"wmask px61=%02x%02x%02x%02x drawn=%d (r %d gb %d) -> %@\n",
                        pr[0], pr[1], pr[2], pr[3], drawn, r_ok, gb_ok,
                        wm_ok ? @"METAL WMASK RENDER WORK" : @"METAL WMASK RENDER FAILED"]];
                }
            }
        }
    }

    // gl1039d: triangle strip (4-vertex full-screen quad: BL red, BR green, TL blue, TR white)
    {
        const float quad[4][8] = {
            { -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.0f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
            { -1.0f,  1.0f, 0.0f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
            {  1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
        };
        id<MTLBuffer> qb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLTexture> stTex = [dev newTextureWithDescriptor:td];
        if (!qb || !stTex) {
            [self nm_append:[NSString stringWithFormat:
                @"strip buffer/tex = nil (mali: %@) -> METAL STRIP RENDER FAILED\n",
                nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rpdSt = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdSt.colorAttachments[0].texture = stTex;
            rpdSt.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpdSt.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpdSt.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLCommandBuffer> cbSt = [q commandBuffer];
            id<MTLRenderCommandEncoder> encSt = [cbSt renderCommandEncoderWithDescriptor:rpdSt];
            if (!encSt) {
                [self nm_append:[NSString stringWithFormat:
                    @"strip encoder = nil (mali: %@) -> METAL STRIP RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [encSt setRenderPipelineState:pso];
                [encSt setVertexBuffer:qb offset:0 atIndex:0];
                [encSt drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [encSt endEncoding];
                [cbSt commit];
                [cbSt waitUntilCompleted];
                error = cbSt.error;
                if (cbSt.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"strip status %lu error %@ (mali: %@) -> METAL STRIP RENDER FAILED\n",
                        (unsigned long)cbSt.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qSt[8 * 8 * 4];
                    memset(qSt, 0, sizeof(qSt));
                    [stTex getBytes:qSt bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    const uint8_t *pbl = &qSt[(6 * 8 + 1) * 4];
                    const uint8_t *pbr = &qSt[(6 * 8 + 6) * 4];
                    const uint8_t *ptl = &qSt[(1 * 8 + 1) * 4];
                    const uint8_t *ptr = &qSt[(1 * 8 + 6) * 4];
                    int r_ok = pbl[0] > pbl[1] + 40 && pbl[0] > pbl[2] + 40 && pbl[0] > 60;
                    int g_ok = pbr[1] > pbr[0] + 40 && pbr[1] > pbr[2] + 40 && pbr[1] > 60;
                    int b_ok = ptl[2] > ptl[0] + 40 && ptl[2] > ptl[1] + 40 && ptl[2] > 60;
                    int w_ok = ptr[0] > 140 && ptr[1] > 185 && ptr[2] > 185 && ptr[3] > 200;
                    int st_ok = r_ok && g_ok && b_ok && w_ok;
                    [self nm_append:[NSString stringWithFormat:
                        @"strip bl=%02x%02x%02x%02x br=%02x%02x%02x%02x tl=%02x%02x%02x%02x tr=%02x%02x%02x%02x (r %d g %d b %d w %d) -> %@\n",
                        pbl[0], pbl[1], pbl[2], pbl[3], pbr[0], pbr[1], pbr[2], pbr[3],
                        ptl[0], ptl[1], ptl[2], ptl[3], ptr[0], ptr[1], ptr[2], ptr[3],
                        r_ok, g_ok, b_ok, w_ok,
                        st_ok ? @"METAL STRIP RENDER WORK" : @"METAL STRIP RENDER FAILED"]];
                }
            }
        }
    }

    // gl1041a: texture types (2D array layer 1, cube +X face, 3D slice 2)
    {
        uint8_t pxA[8 * 8 * 4], pxC[8 * 8 * 4], px3[8 * 8 * 4];
        memset(pxA, 0, sizeof(pxA));
        memset(pxC, 0, sizeof(pxC));
        memset(px3, 0, sizeof(px3));
        int ranA = 0, ranC = 0, ran3 = 0;
        NSString *whyT = nil;
        {
            MTLTextureDescriptor *dA = [[MTLTextureDescriptor alloc] init];
            dA.textureType = MTLTextureType2DArray;
            dA.pixelFormat = MTLPixelFormatRGBA8Unorm;
            dA.width = 8; dA.height = 8; dA.arrayLength = 2; dA.mipmapLevelCount = 1;
            dA.usage = MTLTextureUsageShaderRead;
            dA.storageMode = MTLStorageModeShared;
            id<MTLTexture> srcA = [dev newTextureWithDescriptor:dA];
            if (srcA) {
                uint8_t red[8 * 8 * 4], grn[8 * 8 * 4];
                for (unsigned k = 0; k < 64; k++) {
                    red[k * 4] = 255; red[k * 4 + 1] = 0; red[k * 4 + 2] = 0; red[k * 4 + 3] = 255;
                    grn[k * 4] = 0; grn[k * 4 + 1] = 255; grn[k * 4 + 2] = 0; grn[k * 4 + 3] = 255;
                }
                [srcA replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:0
                          withBytes:red bytesPerRow:32 bytesPerImage:256];
                [srcA replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:1
                          withBytes:grn bytesPerRow:32 bytesPerImage:256];
                ranA = nm_probe_draw_texture(dev, q, lib, cv, vs, vd, vb,
                                             MTLPrimitiveTypeTriangle, 3, td, @"hk_tex2da_frag",
                                             srcA, pxA, &whyT);
                if (!ranA) [self nm_append:[NSString stringWithFormat:@"textype array: %@ (%@)\n",
                    whyT ?: @"?", nm_mali_backend_last_error()]];
            } else {
                [self nm_append:[NSString stringWithFormat:@"textype array tex = nil (%@)\n",
                    nm_mali_backend_last_error()]];
            }
        }
        {
            MTLTextureDescriptor *dC = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                             size:4 mipmapped:NO];
            dC.usage = MTLTextureUsageShaderRead;
            dC.storageMode = MTLStorageModeShared;
            id<MTLTexture> srcC = [dev newTextureWithDescriptor:dC];
            if (srcC) {
                uint8_t grn[4 * 4 * 4], red[4 * 4 * 4];
                for (unsigned k = 0; k < 16; k++) {
                    grn[k * 4] = 0; grn[k * 4 + 1] = 255; grn[k * 4 + 2] = 0; grn[k * 4 + 3] = 255;
                    red[k * 4] = 255; red[k * 4 + 1] = 0; red[k * 4 + 2] = 0; red[k * 4 + 3] = 255;
                }
                for (unsigned f = 0; f < 6; f++) {
                    [srcC replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:f
                              withBytes:(f == 0 ? grn : red) bytesPerRow:16 bytesPerImage:64];
                }
                ranC = nm_probe_draw_texture(dev, q, lib, cv, vs, vd, vb,
                                             MTLPrimitiveTypeTriangle, 3, td, @"hk_cube_frag",
                                             srcC, pxC, &whyT);
                if (!ranC) [self nm_append:[NSString stringWithFormat:@"textype cube: %@ (%@)\n",
                    whyT ?: @"?", nm_mali_backend_last_error()]];
            } else {
                [self nm_append:[NSString stringWithFormat:@"textype cube tex = nil (%@)\n",
                    nm_mali_backend_last_error()]];
            }
        }
        {
            MTLTextureDescriptor *d3 = [[MTLTextureDescriptor alloc] init];
            d3.textureType = MTLTextureType3D;
            d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
            d3.width = 4; d3.height = 4; d3.depth = 4; d3.mipmapLevelCount = 1;
            d3.usage = MTLTextureUsageShaderRead;
            d3.storageMode = MTLStorageModeShared;
            id<MTLTexture> src3 = [dev newTextureWithDescriptor:d3];
            if (src3) {
                uint8_t vol[4 * 4 * 4 * 4];
                for (unsigned z = 0; z < 4; z++) {
                    for (unsigned k = 0; k < 16; k++) {
                        uint8_t *p = &vol[(z * 16 + k) * 4];
                        p[0] = (z == 0 || z == 3) ? 255 : 0;
                        p[1] = (z == 1 || z == 3) ? 255 : 0;
                        p[2] = (z == 2 || z == 3) ? 255 : 0;
                        p[3] = 255;
                    }
                }
                [src3 replaceRegion:(MTLRegion){ { 0, 0, 0 }, { 4, 4, 4 } } mipmapLevel:0 slice:0
                          withBytes:vol bytesPerRow:16 bytesPerImage:64];
                ran3 = nm_probe_draw_texture(dev, q, lib, cv, vs, vd, vb,
                                             MTLPrimitiveTypeTriangle, 3, td, @"hk_tex3d_frag",
                                             src3, px3, &whyT);
                if (!ran3) [self nm_append:[NSString stringWithFormat:@"textype 3d: %@ (%@)\n",
                    whyT ?: @"?", nm_mali_backend_last_error()]];
            } else {
                [self nm_append:[NSString stringWithFormat:@"textype 3d tex = nil (%@)\n",
                    nm_mali_backend_last_error()]];
            }
        }
        const uint8_t *pa = &pxA[(6 * 8 + 1) * 4];
        const uint8_t *pc = &pxC[(6 * 8 + 1) * 4];
        const uint8_t *p3 = &px3[(6 * 8 + 1) * 4];
        int bgA = pxA[0] < 24 && pxA[1] < 24 && pxA[2] < 24;
        int bgC = pxC[0] < 24 && pxC[1] < 24 && pxC[2] < 24;
        int bg3 = px3[0] < 24 && px3[1] < 24 && px3[2] < 24;
        int a_ok = ranA && bgA && pa[1] > 200 && pa[0] < 50 && pa[2] < 50 && pa[3] > 200;
        int c_ok = ranC && bgC && pc[1] > 200 && pc[0] < 50 && pc[2] < 50 && pc[3] > 200;
        int t3_ok = ran3 && bg3 && p3[2] > 200 && p3[0] < 50 && p3[1] < 50 && p3[3] > 200;
        int types_ok = a_ok && c_ok && t3_ok;
        [self nm_append:[NSString stringWithFormat:
            @"textype arr=%02x%02x%02x%02x cube=%02x%02x%02x%02x 3d=%02x%02x%02x%02x (arr %d cube %d 3d %d) -> %@\n",
            pa[0], pa[1], pa[2], pa[3], pc[0], pc[1], pc[2], pc[3], p3[0], p3[1], p3[2], p3[3],
            a_ok, c_ok, t3_ok,
            types_ok ? @"METAL TEX TYPE RENDER WORK" : @"METAL TEX TYPE RENDER FAILED"]];
    }

    // gl1041b: custom viewport (4,0,4,4 clips full-screen white quad to top-right 4x4)
    {
        const float wq[4][8] = {
            { -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            {  1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            { -1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            {  1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
        };
        id<MTLBuffer> vbW = [dev newBufferWithBytes:wq length:sizeof(wq) options:MTLResourceStorageModeShared];
        id<MTLTexture> vpTex = [dev newTextureWithDescriptor:td];
        if (!vbW || !vpTex) {
            [self nm_append:[NSString stringWithFormat:@"viewport buffer/tex = nil (%@) -> METAL VIEWPORT RENDER FAILED\n",
                nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rpdV = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdV.colorAttachments[0].texture = vpTex;
            rpdV.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpdV.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpdV.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
            id<MTLCommandBuffer> cbV = [q commandBuffer];
            id<MTLRenderCommandEncoder> encV = [cbV renderCommandEncoderWithDescriptor:rpdV];
            if (!encV) {
                [self nm_append:[NSString stringWithFormat:@"viewport encoder = nil (%@) -> METAL VIEWPORT RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [encV setRenderPipelineState:pso];
                [encV setVertexBuffer:vbW offset:0 atIndex:0];
                [encV setViewport:(MTLViewport){ 4.0, 0.0, 4.0, 4.0, 0.0, 1.0 }];
                [encV drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [encV endEncoding];
                [cbV commit];
                [cbV waitUntilCompleted];
                error = cbV.error;
                if (cbV.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"viewport status %lu error %@ (mali: %@) -> METAL VIEWPORT RENDER FAILED\n",
                        (unsigned long)cbV.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qV[8 * 8 * 4];
                    memset(qV, 0, sizeof(qV));
                    [vpTex getBytes:qV bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    int white = 0, blue = 0;
                    for (unsigned y = 0; y < 8; y++) {
                        for (unsigned x = 0; x < 8; x++) {
                            const uint8_t *p = &qV[(y * 8 + x) * 4];
                            if (p[0] > 200 && p[1] > 200 && p[2] > 200 && p[3] > 200) white++;
                            if (p[0] < 50 && p[1] < 50 && p[2] > 200 && p[3] > 200) blue++;
                        }
                    }
                    const uint8_t *v51 = &qV[(1 * 8 + 5) * 4];
                    const uint8_t *v11 = &qV[(1 * 8 + 1) * 4];
                    int in_ok = v51[0] > 200 && v51[1] > 200 && v51[2] > 200 && v51[3] > 200;
                    int out_ok = v11[0] < 50 && v11[1] < 50 && v11[2] > 200 && v11[3] > 200;
                    int vp_ok = in_ok && out_ok && white == 16 && blue == 48;
                    [self nm_append:[NSString stringWithFormat:
                        @"viewport px51=%02x%02x%02x%02x px11=%02x%02x%02x%02x white=%d blue=%d (in %d out %d) -> %@\n",
                        v51[0], v51[1], v51[2], v51[3], v11[0], v11[1], v11[2], v11[3],
                        white, blue, in_ok, out_ok,
                        vp_ok ? @"METAL VIEWPORT RENDER WORK" : @"METAL VIEWPORT RENDER FAILED"]];
                }
            }
        }
    }

    // gl1041c: stencil clear 5, increment-on-equal in scissor (5->6), then equal-6 red draw
    {
        MTLTextureDescriptor *dsTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                        width:8 height:8 mipmapped:NO];
        dsTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dsTd.storageMode = MTLStorageModeShared;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsTd];
        id<MTLTexture> stColor = [dev newTextureWithDescriptor:td];
        const float whiteQ[4][8] = {
            { -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            {  1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            { -1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            {  1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
        };
        const float redQ[4][8] = {
            { -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            { -1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            {  1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
        };
        id<MTLBuffer> vbW4 = [dev newBufferWithBytes:whiteQ length:sizeof(whiteQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbR4 = [dev newBufferWithBytes:redQ length:sizeof(redQ) options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *pds = [[MTLRenderPipelineDescriptor alloc] init];
        pds.vertexFunction = vs;
        pds.fragmentFunction = fs;
        pds.vertexDescriptor = vd;
        pds.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pds.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pds.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        error = nil;
        id<MTLRenderPipelineState> psoS = [dev newRenderPipelineStateWithDescriptor:pds error:&error];
        MTLDepthStencilDescriptor *d1 = [[MTLDepthStencilDescriptor alloc] init];
        d1.depthCompareFunction = MTLCompareFunctionAlways;
        d1.depthWriteEnabled = NO;
        MTLStencilDescriptor *s1 = [[MTLStencilDescriptor alloc] init];
        s1.stencilCompareFunction = MTLCompareFunctionEqual;
        s1.stencilFailureOperation = MTLStencilOperationKeep;
        s1.depthFailureOperation = MTLStencilOperationKeep;
        s1.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        s1.readMask = 0xFF; s1.writeMask = 0xFF;
        d1.frontFaceStencil = s1; d1.backFaceStencil = s1;
        id<MTLDepthStencilState> st1 = [dev newDepthStencilStateWithDescriptor:d1];
        MTLDepthStencilDescriptor *d2 = [[MTLDepthStencilDescriptor alloc] init];
        d2.depthCompareFunction = MTLCompareFunctionAlways;
        d2.depthWriteEnabled = NO;
        MTLStencilDescriptor *s2 = [[MTLStencilDescriptor alloc] init];
        s2.stencilCompareFunction = MTLCompareFunctionEqual;
        s2.stencilFailureOperation = MTLStencilOperationKeep;
        s2.depthFailureOperation = MTLStencilOperationKeep;
        s2.depthStencilPassOperation = MTLStencilOperationKeep;
        s2.readMask = 0xFF; s2.writeMask = 0x00;
        d2.frontFaceStencil = s2; d2.backFaceStencil = s2;
        id<MTLDepthStencilState> st2 = [dev newDepthStencilStateWithDescriptor:d2];
        if (!dsTex || !stColor || !vbW4 || !vbR4 || !psoS || !st1 || !st2) {
            [self nm_append:[NSString stringWithFormat:
                @"stencil setup failed (tex %d/%d vb %d/%d pso %d st %d/%d; %@; mali: %@) -> METAL STENCIL RENDER FAILED\n",
                dsTex != nil, stColor != nil, vbW4 != nil, vbR4 != nil, psoS != nil, st1 != nil, st2 != nil,
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rpdS = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdS.colorAttachments[0].texture = stColor;
            rpdS.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpdS.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpdS.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
            rpdS.depthAttachment.texture = dsTex;
            rpdS.depthAttachment.loadAction = MTLLoadActionClear;
            rpdS.depthAttachment.storeAction = MTLStoreActionStore;
            rpdS.depthAttachment.clearDepth = 1.0;
            rpdS.stencilAttachment.texture = dsTex;
            rpdS.stencilAttachment.loadAction = MTLLoadActionClear;
            rpdS.stencilAttachment.storeAction = MTLStoreActionStore;
            rpdS.stencilAttachment.clearStencil = 5;
            id<MTLCommandBuffer> cbS = [q commandBuffer];
            id<MTLRenderCommandEncoder> encS = [cbS renderCommandEncoderWithDescriptor:rpdS];
            if (!encS) {
                [self nm_append:[NSString stringWithFormat:
                    @"stencil encoder = nil (%@) -> METAL STENCIL RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [encS setRenderPipelineState:psoS];
                [encS setDepthStencilState:st1];
                [encS setStencilReferenceValue:5];
                [encS setVertexBuffer:vbW4 offset:0 atIndex:0];
                [encS setScissorRect:(MTLScissorRect){ 2, 2, 4, 4 }];
                [encS drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [encS setDepthStencilState:st2];
                [encS setStencilReferenceValue:6];
                [encS setScissorRect:(MTLScissorRect){ 0, 0, 8, 8 }];
                [encS setVertexBuffer:vbR4 offset:0 atIndex:0];
                [encS drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [encS endEncoding];
                [cbS commit];
                [cbS waitUntilCompleted];
                error = cbS.error;
                if (cbS.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"stencil status %lu error %@ (mali: %@) -> METAL STENCIL RENDER FAILED\n",
                        (unsigned long)cbS.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qS[8 * 8 * 4];
                    memset(qS, 0, sizeof(qS));
                    [stColor getBytes:qS bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    int red = 0, blue = 0;
                    for (unsigned k = 0; k < 64; k++) {
                        const uint8_t *p = &qS[k * 4];
                        if (p[0] > 200 && p[1] < 50 && p[2] < 50 && p[3] > 200) red++;
                        if (p[0] < 50 && p[1] < 50 && p[2] > 200 && p[3] > 200) blue++;
                    }
                    const uint8_t *q33 = &qS[(3 * 8 + 3) * 4];
                    const uint8_t *q61 = &qS[(6 * 8 + 1) * 4];
                    int in_ok = q33[0] > 200 && q33[1] < 50 && q33[2] < 50 && q33[3] > 200;
                    int out_ok = q61[0] < 50 && q61[1] < 50 && q61[2] > 200 && q61[3] > 200;
                    int st_ok = in_ok && out_ok && red == 16 && blue == 48;
                    [self nm_append:[NSString stringWithFormat:
                        @"stencil px33=%02x%02x%02x%02x px61=%02x%02x%02x%02x red=%d blue=%d (in %d out %d) -> %@\n",
                        q33[0], q33[1], q33[2], q33[3], q61[0], q61[1], q61[2], q61[3],
                        red, blue, in_ok, out_ok,
                        st_ok ? @"METAL STENCIL RENDER WORK" : @"METAL STENCIL RENDER FAILED"]];
                }
            }
        }
    }

    // gl1041d: depth texture sampling (clear depth 0.25, triangle z=0.5, sample depth to colour)
    {
        MTLTextureDescriptor *ddTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                        width:8 height:8 mipmapped:NO];
        ddTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        ddTd.storageMode = MTLStorageModeShared;
        id<MTLTexture> depTex = [dev newTextureWithDescriptor:ddTd];
        MTLRenderPipelineDescriptor *pddD = [[MTLRenderPipelineDescriptor alloc] init];
        pddD.vertexFunction = vs;
        pddD.fragmentFunction = fs;
        pddD.vertexDescriptor = vd;
        pddD.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pddD.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        error = nil;
        id<MTLRenderPipelineState> psoDep = [dev newRenderPipelineStateWithDescriptor:pddD error:&error];
        MTLDepthStencilDescriptor *ddd = [[MTLDepthStencilDescriptor alloc] init];
        ddd.depthCompareFunction = MTLCompareFunctionAlways;
        ddd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssDep = [dev newDepthStencilStateWithDescriptor:ddd];
        const float vMid[3][8] = {
            { -1.0f, -1.0f, 0.5f, 1.0f,  1.0f, 0.0f, 0.0f, 1.0f },
            {  1.0f, -1.0f, 0.5f, 1.0f,  0.0f, 1.0f, 0.0f, 1.0f },
            {  0.0f,  1.0f, 0.5f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f },
        };
        id<MTLBuffer> vbMid = [dev newBufferWithBytes:vMid length:sizeof(vMid) options:MTLResourceStorageModeShared];
        id<MTLTexture> depCol = [dev newTextureWithDescriptor:td];
        const float fq[4][8] = {
            { -1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            {  1.0f, -1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            { -1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
            {  1.0f,  1.0f, 0.0f, 1.0f,  1.0f, 1.0f, 1.0f, 1.0f },
        };
        id<MTLBuffer> vbFQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        if (!depTex || !psoDep || !dssDep || !vbMid || !depCol || !vbFQ) {
            [self nm_append:[NSString stringWithFormat:
                @"depsample setup failed (tex %d pso %d dss %d vb %d/%d col %d; %@; mali: %@) -> METAL DEPTH SAMPLE FAILED\n",
                depTex != nil, psoDep != nil, dssDep != nil, vbMid != nil, vbFQ != nil, depCol != nil,
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rpdD = [MTLRenderPassDescriptor renderPassDescriptor];
            rpdD.colorAttachments[0].texture = depCol;
            rpdD.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpdD.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpdD.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            rpdD.depthAttachment.texture = depTex;
            rpdD.depthAttachment.loadAction = MTLLoadActionClear;
            rpdD.depthAttachment.storeAction = MTLStoreActionStore;
            rpdD.depthAttachment.clearDepth = 0.25;
            id<MTLCommandBuffer> cbD = [q commandBuffer];
            id<MTLRenderCommandEncoder> encD = [cbD renderCommandEncoderWithDescriptor:rpdD];
            if (!encD) {
                [self nm_append:[NSString stringWithFormat:
                    @"depsample encoder = nil (%@) -> METAL DEPTH SAMPLE FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [encD setRenderPipelineState:psoDep];
                [encD setDepthStencilState:dssDep];
                [encD setVertexBuffer:vbMid offset:0 atIndex:0];
                [encD drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encD endEncoding];
                [cbD commit];
                [cbD waitUntilCompleted];
                error = cbD.error;
                if (cbD.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"depsample depth pass status %lu error %@ (mali: %@) -> METAL DEPTH SAMPLE FAILED\n",
                        (unsigned long)cbD.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qDep[8 * 8 * 4];
                    NSString *whyD = nil;
                    if (!nm_probe_draw_texture(dev, q, lib, cv, vs, vd, vbFQ,
                                               MTLPrimitiveTypeTriangleStrip, 4, td, @"hk_depth_frag",
                                               depTex, qDep, &whyD)) {
                        [self nm_append:[NSString stringWithFormat:
                            @"depsample sample pass: %@ (%@) -> METAL DEPTH SAMPLE FAILED\n",
                            whyD ?: @"?", nm_mali_backend_last_error()]];
                    } else {
                        const uint8_t *dbg = &qDep[0];
                        const uint8_t *dtri = &qDep[(6 * 8 + 1) * 4];
                        int bg_ok = dbg[0] >= 48 && dbg[0] <= 80 && dbg[1] >= 48 && dbg[1] <= 80 &&
                                    dbg[2] >= 48 && dbg[2] <= 80 && dbg[3] > 200;
                        int tri_ok = dtri[0] >= 112 && dtri[0] <= 145 && dtri[1] >= 112 && dtri[1] <= 145 &&
                                     dtri[2] >= 112 && dtri[2] <= 145 && dtri[3] > 200;
                        int dep_ok = bg_ok && tri_ok;
                        [self nm_append:[NSString stringWithFormat:
                            @"depsample bg=%02x%02x%02x%02x tri=%02x%02x%02x%02x (bg %d tri %d) -> %@\n",
                            dbg[0], dbg[1], dbg[2], dbg[3], dtri[0], dtri[1], dtri[2], dtri[3],
                            bg_ok, tri_ok,
                            dep_ok ? @"METAL DEPTH SAMPLE WORK" : @"METAL DEPTH SAMPLE FAILED"]];
                    }
                }
            }
        }
    }

    // gl1043a: framebuffer fetch — hk_fbfetch_frag reads [[color(0)]] (the cleared target)
    // and returns (g, b, r, 1), so clear (0.25, 0.5, 0.75) must come back as (0.5, 0.75, 0.25).
    {
        fe = nil;
        id<MTLFunction> fsFb = [lib newFunctionWithName:@"hk_fbfetch_frag" constantValues:cv error:&fe];
        MTLRenderPipelineDescriptor *pfb = [[MTLRenderPipelineDescriptor alloc] init];
        pfb.vertexFunction = vs;
        pfb.fragmentFunction = fsFb;
        pfb.vertexDescriptor = vd;
        pfb.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        error = nil;
        id<MTLRenderPipelineState> psoFb = fsFb
            ? [dev newRenderPipelineStateWithDescriptor:pfb error:&error] : nil;
        id<MTLTexture> fbTex = [dev newTextureWithDescriptor:td];
        if (!fsFb || !psoFb || !fbTex) {
            [self nm_append:[NSString stringWithFormat:
                @"fbfetch setup failed (fs %d pso %d tex %d; %@; mali: %@) -> METAL FB FETCH FAILED\n",
                fsFb != nil, psoFb != nil, fbTex != nil,
                error ? [error localizedDescription] : @"no error", nm_mali_backend_last_error()]];
        } else {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = fbTex;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
            id<MTLCommandBuffer> cbf = [q commandBuffer];
            id<MTLRenderCommandEncoder> ef = [cbf renderCommandEncoderWithDescriptor:rp];
            if (!ef) {
                [self nm_append:[NSString stringWithFormat:
                    @"fbfetch encoder = nil (mali: %@) -> METAL FB FETCH FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [ef setRenderPipelineState:psoFb];
                [ef setVertexBuffer:vb offset:0 atIndex:0];
                [ef drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [ef endEncoding];
                [cbf commit];
                [cbf waitUntilCompleted];
                error = cbf.error;
                if (cbf.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"fbfetch status %lu error %@ (mali: %@) -> METAL FB FETCH FAILED\n",
                        (unsigned long)cbf.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    uint8_t qfb[8 * 8 * 4];
                    memset(qfb, 0, sizeof(qfb));
                    [fbTex getBytes:qfb bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    const uint8_t *fbg = &qfb[0];
                    const uint8_t *fg = &qfb[(6 * 8 + 1) * 4];
                    int bg_ok = fbg[0] >= 54 && fbg[0] <= 74 && fbg[1] >= 118 && fbg[1] <= 138 &&
                                fbg[2] >= 180 && fbg[2] <= 202 && fbg[3] > 200;
                    int fg_ok = fg[0] >= 112 && fg[0] <= 144 && fg[1] >= 174 && fg[1] <= 208 &&
                                fg[2] >= 48 && fg[2] <= 82 && fg[3] > 200;
                    int fb_ok = bg_ok && fg_ok;
                    [self nm_append:[NSString stringWithFormat:
                        @"fbfetch bg=%02x%02x%02x%02x tri=%02x%02x%02x%02x (bg %d fetch %d) -> %@\n",
                        fbg[0], fbg[1], fbg[2], fbg[3], fg[0], fg[1], fg[2], fg[3],
                        bg_ok, fg_ok,
                        fb_ok ? @"METAL FB FETCH WORK" : @"METAL FB FETCH FAILED"]];
                }
            }
        }
    }

    // gl1043b: indirect draws — both drawPrimitives:indirectBuffer: and
    // drawIndexedPrimitives:...indirectBuffer: decode MTLDraw*IndirectArguments from the
    // CPU-visible buffer and must draw the same RGB triangle as the direct forms.
    {
        const uint16_t indIdx[3] = { 0, 1, 2 };
        const MTLDrawPrimitivesIndirectArguments indDirect = { 3, 1, 0, 0 };
        const MTLDrawIndexedPrimitivesIndirectArguments indIndexed = { 3, 1, 0, 0, 0 };
        id<MTLBuffer> idxIb = [dev newBufferWithBytes:indIdx length:sizeof(indIdx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indDb = [dev newBufferWithBytes:&indDirect length:sizeof(indDirect) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indXb = [dev newBufferWithBytes:&indIndexed length:sizeof(indIndexed) options:MTLResourceStorageModeShared];
        id<MTLTexture> indTexD = [dev newTextureWithDescriptor:td];
        id<MTLTexture> indTexI = [dev newTextureWithDescriptor:td];
        if (!idxIb || !indDb || !indXb || !indTexD || !indTexI) {
            [self nm_append:[NSString stringWithFormat:
                @"indirect setup failed (idx %d args %d/%d tex %d/%d; mali: %@) -> METAL INDIRECT DRAW FAILED\n",
                idxIb != nil, indDb != nil, indXb != nil, indTexD != nil, indTexI != nil,
                nm_mali_backend_last_error()]];
        } else {
            // non-indexed pass
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = indTexD;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLCommandBuffer> cbd = [q commandBuffer];
            id<MTLRenderCommandEncoder> ed = [cbd renderCommandEncoderWithDescriptor:rpd];
            BOOL passD = NO, passI = NO;
            uint8_t qd[8 * 8 * 4], qi[8 * 8 * 4];
            memset(qd, 0, sizeof(qd));
            memset(qi, 0, sizeof(qi));
            if (!ed) {
                [self nm_append:[NSString stringWithFormat:
                    @"indirect direct encoder = nil (mali: %@) -> METAL INDIRECT DRAW FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [ed setRenderPipelineState:pso];
                [ed setVertexBuffer:vb offset:0 atIndex:0];
                [ed drawPrimitives:MTLPrimitiveTypeTriangle
                    indirectBuffer:indDb
              indirectBufferOffset:0];
                [ed endEncoding];
                [cbd commit];
                [cbd waitUntilCompleted];
                error = cbd.error;
                if (cbd.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"indirect direct status %lu error %@ (mali: %@) -> METAL INDIRECT DRAW FAILED\n",
                        (unsigned long)cbd.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    [indTexD getBytes:qd bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    const uint8_t *dbg0 = &qd[0];
                    const uint8_t *dr0 = &qd[(6 * 8 + 1) * 4];
                    const uint8_t *dg0 = &qd[(6 * 8 + 6) * 4];
                    const uint8_t *db0 = &qd[(1 * 8 + 4) * 4];
                    int b0 = dbg0[0] < 24 && dbg0[1] < 24 && dbg0[2] < 24 && dbg0[3] > 200;
                    int r0 = dr0[0] > dr0[1] + 40 && dr0[0] > dr0[2] + 40 && dr0[0] > 60;
                    int g0 = dg0[1] > dg0[0] + 40 && dg0[1] > dg0[2] + 40 && dg0[1] > 60;
                    int bl0 = db0[2] > db0[0] + 40 && db0[2] > db0[1] + 40 && db0[2] > 60;
                    passD = (b0 && r0 && g0 && bl0);
                    // indexed pass
                    MTLRenderPassDescriptor *rpi = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpi.colorAttachments[0].texture = indTexI;
                    rpi.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpi.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpi.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLCommandBuffer> cbi = [q commandBuffer];
                    id<MTLRenderCommandEncoder> ei = [cbi renderCommandEncoderWithDescriptor:rpi];
                    if (!ei) {
                        [self nm_append:[NSString stringWithFormat:
                            @"indirect indexed encoder = nil (mali: %@) -> METAL INDIRECT DRAW FAILED\n",
                            nm_mali_backend_last_error()]];
                    } else {
                        [ei setRenderPipelineState:pso];
                        [ei setVertexBuffer:vb offset:0 atIndex:0];
                        [ei drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                       indexType:MTLIndexTypeUInt16
                                     indexBuffer:idxIb
                               indexBufferOffset:0
                                indirectBuffer:indXb
                          indirectBufferOffset:0];
                        [ei endEncoding];
                        [cbi commit];
                        [cbi waitUntilCompleted];
                        error = cbi.error;
                        if (cbi.status != MTLCommandBufferStatusCompleted || error) {
                            [self nm_append:[NSString stringWithFormat:
                                @"indirect indexed status %lu error %@ (mali: %@) -> METAL INDIRECT DRAW FAILED\n",
                                (unsigned long)cbi.status, error ? [error localizedDescription] : @"none",
                                nm_mali_backend_last_error()]];
                        } else {
                            [indTexI getBytes:qi bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                            const uint8_t *ibg0 = &qi[0];
                            const uint8_t *ir0 = &qi[(6 * 8 + 1) * 4];
                            const uint8_t *ig0 = &qi[(6 * 8 + 6) * 4];
                            const uint8_t *ib0 = &qi[(1 * 8 + 4) * 4];
                            int b1 = ibg0[0] < 24 && ibg0[1] < 24 && ibg0[2] < 24 && ibg0[3] > 200;
                            int r1 = ir0[0] > ir0[1] + 40 && ir0[0] > ir0[2] + 40 && ir0[0] > 60;
                            int g1 = ig0[1] > ig0[0] + 40 && ig0[1] > ig0[2] + 40 && ig0[1] > 60;
                            int bl1 = ib0[2] > ib0[0] + 40 && ib0[2] > ib0[1] + 40 && ib0[2] > 60;
                            passI = (b1 && r1 && g1 && bl1);
                            [self nm_append:[NSString stringWithFormat:
                                @"indirect direct=%02x%02x%02x%02x/%d indexed=%02x%02x%02x%02x/%d -> %@\n",
                                dr0[0], dr0[1], dr0[2], dr0[3], passD,
                                ir0[0], ir0[1], ir0[2], ir0[3], passI,
                                (passD && passI) ? @"METAL INDIRECT DRAW WORK" : @"METAL INDIRECT DRAW FAILED"]];
                        }
                    }
                }
            }
        }
    }

    // gl1043c/gl1044a: IOSurface-backed texture — newTextureWithDescriptor:iosurface:plane: must
    // import the existing surface memory (NM_RES_EXTERNAL_IOSURFACE) and GPU writes must be
    // visible in the IOSurface's CPU view without a copy. The frontend only takes its direct
    // fast path when bpr and plane offset are 64-byte aligned (nm_v2_plane_needs_shadow), so
    // this 8x8 BGRA surface uses a 64-byte row stride and is read with that same stride.
    {
        IOSurfaceRef surf = NULL;
        id<MTLTexture> isoTex = nil;
        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @8,
            (__bridge NSString *)kIOSurfaceHeight: @8,
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString *)kIOSurfaceBytesPerRow: @64,
            (__bridge NSString *)kIOSurfaceAllocSize: @512,
            (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)0x42475241),
        };
        surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (surf) {
            MTLTextureDescriptor *idsc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:8 height:8 mipmapped:NO];
            idsc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            idsc.storageMode = MTLStorageModeShared;
            if ([dev respondsToSelector:@selector(newTextureWithDescriptor:iosurface:plane:)]) {
                isoTex = [(id<NMIOSurfaceTextureDevice>)dev newTextureWithDescriptor:idsc
                                                                          iosurface:surf plane:0];
            }
        }
        if (!surf || !isoTex) {
            [self nm_append:[NSString stringWithFormat:
                @"iosurface setup failed (surf %d tex %d; mali: %@) -> METAL IOSURFACE RENDER FAILED\n",
                surf != NULL, isoTex != nil, nm_mali_backend_last_error()]];
        } else {
            void *isBase = NULL;
            IOSurfaceLock(surf, 0, NULL);
            isBase = IOSurfaceGetBaseAddress(surf);
            if (isBase) memset(isBase, 0, IOSurfaceGetAllocSize(surf));
            IOSurfaceUnlock(surf, 0, NULL);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = isoTex;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            id<MTLCommandBuffer> cbi = [q commandBuffer];
            id<MTLRenderCommandEncoder> ei = [cbi renderCommandEncoderWithDescriptor:rpd];
            if (!ei) {
                [self nm_append:[NSString stringWithFormat:
                    @"iosurface encoder = nil (mali: %@) -> METAL IOSURFACE RENDER FAILED\n",
                    nm_mali_backend_last_error()]];
            } else {
                [ei setRenderPipelineState:pso];
                [ei setVertexBuffer:vb offset:0 atIndex:0];
                [ei drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [ei endEncoding];
                [cbi commit];
                [cbi waitUntilCompleted];
                error = cbi.error;
                if (cbi.status != MTLCommandBufferStatusCompleted || error) {
                    [self nm_append:[NSString stringWithFormat:
                        @"iosurface status %lu error %@ (mali: %@) -> METAL IOSURFACE RENDER FAILED\n",
                        (unsigned long)cbi.status, error ? [error localizedDescription] : @"none",
                        nm_mali_backend_last_error()]];
                } else {
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
                    if (!base) {
                        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                        [self nm_append:@"iosurface base address = NULL -> METAL IOSURFACE RENDER FAILED\n"];
                    } else {
                        const uint8_t *ir = base + 6 * 64 + 1 * 4;
                        const uint8_t *ig = base + 6 * 64 + 6 * 4;
                        const uint8_t *ib = base + 1 * 64 + 4 * 4;
                        int r_ok = ir[2] > ir[0] + 40 && ir[2] > ir[1] + 40 && ir[2] > 60 && ir[3] > 200;
                        int g_ok = ig[1] > ig[0] + 40 && ig[1] > ig[2] + 40 && ig[1] > 60 && ig[3] > 200;
                        int b_ok = ib[0] > ib[2] + 40 && ib[0] > ib[1] + 40 && ib[0] > 60 && ib[3] > 200;
                        int ios_ok = r_ok && g_ok && b_ok;
                        int has_ios = (isoTex.iosurface != NULL);
                        [self nm_append:[NSString stringWithFormat:
                            @"iosurface px61=%02x%02x%02x%02x px66=%02x%02x%02x%02x px41=%02x%02x%02x%02x (b %d g %d r %d bgra, iosurf %d) -> %@\n",
                            ir[0], ir[1], ir[2], ir[3], ig[0], ig[1], ig[2], ig[3],
                            ib[0], ib[1], ib[2], ib[3], b_ok, g_ok, r_ok, has_ios,
                            ios_ok ? @"METAL IOSURFACE RENDER WORK" : @"METAL IOSURFACE RENDER FAILED"]];
                        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                    }
                }
            }
        }
        if (surf) CFRelease(surf);
    }

    // gl1043d: CAMetalLayer — nextDrawable must return an IOSurface-backed drawable the
    // device can render into (runs last: if CoreAnimation's side trips, earlier rows exist).
    {
        BOOL camtlOk = NO;
        NSString *camtlWhy = nil;
        uint8_t cr = 0, cg = 0, cbv = 0, ca = 0;
        BOOL haveDrawable = NO, haveTex = NO, haveSurf = NO;
        @try {
            CAMetalLayer *ml = [[CAMetalLayer alloc] init];
            ml.device = dev;
            ml.pixelFormat = MTLPixelFormatBGRA8Unorm;
            ml.framebufferOnly = NO;
            ml.drawableSize = CGSizeMake(8, 8);
            if ([ml respondsToSelector:@selector(setAllowsNextDrawableTimeout:)]) {
                ml.allowsNextDrawableTimeout = YES;
            }
            id<CAMetalDrawable> dr = [ml nextDrawable];
            haveDrawable = (dr != nil);
            if (dr) {
                id<MTLTexture> ctex = dr.texture;
                haveTex = (ctex != nil);
                if (ctex) {
                    haveSurf = (ctex.iosurface != NULL);
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = ctex;
                    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                    id<MTLCommandBuffer> cbc = [q commandBuffer];
                    id<MTLRenderCommandEncoder> ec = [cbc renderCommandEncoderWithDescriptor:rpd];
                    if (!ec) {
                        camtlWhy = [NSString stringWithFormat:@"encoder nil (mali: %@)", nm_mali_backend_last_error()];
                    } else {
                        [ec setRenderPipelineState:pso];
                        [ec setVertexBuffer:vb offset:0 atIndex:0];
                        [ec drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [ec endEncoding];
                        [dr present];
                        [cbc commit];
                        [cbc waitUntilCompleted];
                        if (cbc.status != MTLCommandBufferStatusCompleted || cbc.error) {
                            camtlWhy = [NSString stringWithFormat:@"status %lu error %@ (mali: %@)",
                                        (unsigned long)cbc.status,
                                        cbc.error ? cbc.error.localizedDescription : @"none",
                                        nm_mali_backend_last_error()];
                        } else {
                            uint8_t qc[8 * 8 * 4];
                            memset(qc, 0, sizeof(qc));
                            [ctex getBytes:qc bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                            const uint8_t *p1 = &qc[(6 * 8 + 1) * 4];
                            const uint8_t *p2 = &qc[(6 * 8 + 6) * 4];
                            const uint8_t *p3 = &qc[(1 * 8 + 4) * 4];
                            cr = p1[2]; cg = p2[1]; cbv = p3[0]; ca = p1[3];
                            int r_ok = p1[2] > p1[0] + 40 && p1[2] > p1[1] + 40 && p1[2] > 60 && p1[3] > 200;
                            int g_ok = p2[1] > p2[0] + 40 && p2[1] > p2[2] + 40 && p2[1] > 60 && p2[3] > 200;
                            int b_ok = p3[0] > p3[2] + 40 && p3[0] > p3[1] + 40 && p3[0] > 60 && p3[3] > 200;
                            camtlOk = r_ok && g_ok && b_ok;
                        }
                    }
                } else {
                    camtlWhy = @"drawable.texture nil";
                }
            } else {
                camtlWhy = @"nextDrawable nil";
            }
        } @catch (NSException *ex) {
            camtlWhy = [NSString stringWithFormat:@"exception %@: %@", ex.name, ex.reason];
            camtlOk = NO;
        }
        [self nm_append:[NSString stringWithFormat:
            @"cametallayer drawable=%d tex=%d iosurf=%d rgb=%02x%02x%02x/%02x%s%@ -> %@\n",
            haveDrawable, haveTex, haveSurf, cr, cg, cbv, ca,
            camtlWhy ? " why=" : "", camtlWhy ?: @"",
            camtlOk ? @"METAL CAMETAL LAYER WORK" : @"METAL CAMETAL LAYER FAILED"]];
    }
}

- (void)nm_buttonTapped:(UIButton *)sender {
    switch (sender.tag) {
        case 0: [self nm_testDevice]; break;
        case 1: [self nm_testBuffer]; break;
        case 2: [self nm_testBlit]; break;
        case 3: [self nm_testLibrary]; break;
        case 4: [self nm_testCompile]; break;
        case 5: [self nm_testGpuCompute]; break;
        case 6: [self nm_testMetalCompute]; break;
        case 7: [self nm_testGpuRender]; break;
        case 8: [self nm_testMetalRender]; break;
        case 9: [self nm_testMetalVertexRender]; break;
        case 10:
            [self nm_append:@"\n======== 全部运行 ========\n"];
            [self nm_testDevice];
            [self nm_testBuffer];
            [self nm_testBlit];
            [self nm_testLibrary];
            [self nm_testCompile];
            [self nm_testGpuCompute];
            [self nm_testMetalCompute];
            [self nm_testGpuRender];
            [self nm_testMetalRender];
            [self nm_testMetalVertexRender];
            [self nm_append:@"======== 完成 ========\n"];
            break;
        case 11: {
            NSString *text = [self.logText copy];
            [UIPasteboard generalPasteboard].string = text;
            [self nm_append:[NSString stringWithFormat:@"\n[已复制日志 %lu 字符到剪贴板，可到电脑网页粘贴上传]\n",
                (unsigned long)text.length]];
            break;
        }
        case 12:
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
