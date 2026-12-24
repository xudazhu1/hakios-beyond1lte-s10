// SPDX-License-Identifier: GPL-3.0-or-later
// HakiosMetalMapple.m: exposes open-mapple/mapple_gpu_mali's VMDevice as
// HakiosMetalDevice (matching HakiOS IOAcceleratorES MetalPluginClassName)
// and enforces uncompressed IOSurface/framebuffer preferences for Mali.
#import "VMPrivate.h"
#import "iokit_compat.h"
#import <CoreFoundation/CoreFoundation.h>
#import <dlfcn.h>
#import <execinfo.h>
#import <fcntl.h>
#import <signal.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/ucontext.h>
#import <unistd.h>

@interface VMDevice (HakiosInit)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static void mappleCrashHandler(int sig, siginfo_t *info, void *uctx) {
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) fd = STDERR_FILENO;
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t pc = 0, lr = 0;
    if (uc && uc->uc_mcontext) {
        pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
        lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
    }
    Dl_info dpc = {}, dlr = {};
    dladdr((void *)pc, &dpc);
    dladdr((void *)lr, &dlr);
    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
        "\n=== MAPPLE CRASH [%s pid=%d] sig=%d code=%d addr=%p ===\n"
        "  PC=%p (%s + 0x%lx %s)\n"
        "  LR=%p (%s + 0x%lx %s)\n",
        getprogname(), getpid(), sig, info ? info->si_code : 0, info ? info->si_addr : NULL,
        (void *)pc, dpc.dli_fname ? dpc.dli_fname : "?",
        dpc.dli_fbase ? (unsigned long)(pc - (uintptr_t)dpc.dli_fbase) : 0ul,
        dpc.dli_sname ? dpc.dli_sname : "?",
        (void *)lr, dlr.dli_fname ? dlr.dli_fname : "?",
        dlr.dli_fbase ? (unsigned long)(lr - (uintptr_t)dlr.dli_fbase) : 0ul,
        dlr.dli_sname ? dlr.dli_sname : "?");
    if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));

    void *frames[24];
    int nf = backtrace(frames, 24);
    for (int i = 0; i < nf; i++) {
        Dl_info di = {};
        dladdr(frames[i], &di);
        n = snprintf(buf, sizeof(buf), "  #%02d %p %s + 0x%lx (%s)\n",
            i, frames[i], di.dli_fname ? di.dli_fname : "?",
            di.dli_fbase ? (unsigned long)((uintptr_t)frames[i] - (uintptr_t)di.dli_fbase) : 0ul,
            di.dli_sname ? di.dli_sname : "?");
        if (n > 0) (void)write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
    }
    if (fd != STDERR_FILENO) close(fd);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void installMappleCrashHandlerOnce(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = mappleCrashHandler;
        sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
    });
}

@interface HakiosMetalDevice : VMDevice
@end

@implementation HakiosMetalDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    installMappleCrashHandlerOnce();
    /* Isolate Valhall-tuned vmg optimizations (SP_PUSH / draw bounds / clear draw) on Bifrost v7. */
    setenv("VMG_NO_PUSH", "1", 0);
    setenv("VMG_NO_DRAW_BOUNDS", "1", 0);
    setenv("VMG_NO_CLEAR_DRAW", "1", 0);
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    const char *prog = getprogname();
    if (prog && !strcmp(prog, "backboardd")) {
        setenv("CA_DISABLE_FRAMEBUFFER_COMPRESSION", "1", 1);
        CFPreferencesSetAppValue(CFSTR("CAEnableFramebufferCompression"), kCFBooleanFalse, kCFPreferencesCurrentApplication);
    }
    return [super initWithAcceleratorPort:port];
}
@end
