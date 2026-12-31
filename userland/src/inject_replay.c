/* diag_start_xudaz */
/*
 * libhakios.replay.dylib: gl1424 temporary diagnostic injected into replayd (screen recording).
 *
 * Purpose: find out why Screen Recording stops with "Failed due to failure to process first sample
 * buffer" / "Failed during recording due to media services failure":
 *   - the return value of VTCompressionSessionCreate ('avc1' H.264 requested by replayd) and
 *     VTCompressionSessionEncodeFrame;
 *   - the list of VideoToolbox encoders the replayd process can see (VTCopyVideoEncoderList);
 *   - the screen capture / capture manager failure and media-services-reset callbacks.
 * Every line goes to /dev/console (the serial log) with the prefix "hakios-replay-diag:".
 *
 * Temporary: remove this file, its build.sh rule and its /etc/inject.conf line once diagnosed.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <VideoToolbox/VTVideoEncoderList.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int
replay_console(void)
{
	static int fd = -2;

	if (fd == -2) {
		int opened = open("/dev/console", O_WRONLY | O_NOCTTY);

		fd = opened >= 0 ? opened : 2;
	}
	return fd;
}

static void
dlog(const char *format, ...)
{
	char line[640];
	va_list ap;
	int n, m;

	n = snprintf(line, sizeof(line), "hakios-replay-diag: ");
	if (n < 0 || n >= (int)sizeof(line) - 2) {
		return;
	}
	va_start(ap, format);
	m = vsnprintf(line + n, sizeof(line) - (size_t)n - 1, format, ap);
	va_end(ap);
	if (m < 0) {
		m = 0;
	}
	n += m;
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	(void)write(replay_console(), line, (size_t)n);
}

static void
fourcc_str(unsigned int codec, char out[5])
{
	out[0] = (char)((codec >> 24) & 0xff);
	out[1] = (char)((codec >> 16) & 0xff);
	out[2] = (char)((codec >> 8) & 0xff);
	out[3] = (char)(codec & 0xff);
	out[4] = '\0';
	for (int i = 0; i < 4; i++) {
		if (out[i] < 0x20 || out[i] > 0x7e) {
			out[i] = '?';
		}
	}
}

static const char *
cf_string_utf8(CFStringRef s, char *buf, size_t room)
{
	if (s == NULL || CFGetTypeID((CFTypeRef)s) != CFStringGetTypeID()) {
		return "?";
	}
	if (!CFStringGetCString(s, buf, room, kCFStringEncodingUTF8)) {
		return "?";
	}
	return buf;
}

static void
dump_encoders(void)
{
	static int done;
	CFArrayRef list = NULL;
	OSStatus st;
	char cc[5], id[128], name[128], codecname[64];

	if (__atomic_exchange_n(&done, 1, __ATOMIC_RELAXED)) {
		return;
	}
	st = VTCopyVideoEncoderList(NULL, &list);
	dlog("VTCopyVideoEncoderList -> %d list=%p", (int)st, (void *)list);
	if (list == NULL) {
		return;
	}
	CFIndex count = CFArrayGetCount(list);

	dlog("available video encoders: %ld", (long)count);
	for (CFIndex i = 0; i < count && i < 24; i++) {
		CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
		CFNumberRef num;
		CFStringRef sid, sname, scodec;
		int codec = 0;
		Boolean hw = false;

		if (d == NULL || CFGetTypeID((CFTypeRef)d) != CFDictionaryGetTypeID()) {
			continue;
		}
		num = CFDictionaryGetValue(d, kVTVideoEncoderList_CodecType);
		if (num != NULL && CFGetTypeID((CFTypeRef)num) == CFNumberGetTypeID()) {
			(void)CFNumberGetValue(num, kCFNumberSInt32Type, &codec);
		}
		fourcc_str((unsigned int)codec, cc);
		sid = CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderID);
		sname = CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderName);
		scodec = CFDictionaryGetValue(d, kVTVideoEncoderList_CodecName);
		CFBooleanRef b = CFDictionaryGetValue(d, kVTVideoEncoderList_IsHardwareAccelerated);

		if (b != NULL && CFGetTypeID((CFTypeRef)b) == CFBooleanGetTypeID()) {
			hw = CFBooleanGetValue(b);
		}
		dlog("  enc[%ld] codec=%s id=%s name=%s codecname=%s hw=%d", (long)i, cc,
		    cf_string_utf8(sid, id, sizeof(id)), cf_string_utf8(sname, name, sizeof(name)),
		    cf_string_utf8(scodec, codecname, sizeof(codecname)), (int)hw);
	}
	CFRelease(list);
}

static OSStatus
diag_compression_create(CFAllocatorRef allocator, int32_t width, int32_t height, CMVideoCodecType codecType,
    CFDictionaryRef encoderSpecification, CFDictionaryRef sourceImageBufferAttributes,
    CFAllocatorRef compressedDataAllocator, VTCompressionOutputCallback outputCallback, void *outputCallbackRefCon,
    VTCompressionSessionRef *compressionSessionOut)
{
	static int calls;
	int n = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
	OSStatus st;
	char cc[5];

	st = VTCompressionSessionCreate(allocator, width, height, codecType, encoderSpecification,
	    sourceImageBufferAttributes, compressedDataAllocator, outputCallback, outputCallbackRefCon,
	    compressionSessionOut);
	fourcc_str((unsigned int)codecType, cc);
	if (n <= 6) {
		dlog("VTCompressionSessionCreate #%d %dx%d codec=%s spec=%p srcattr=%p cb=%p -> %d out=%p", n,
		    (int)width, (int)height, cc, (void *)encoderSpecification, (void *)sourceImageBufferAttributes,
		    (void *)outputCallback, (int)st,
		    compressionSessionOut != NULL ? (void *)*compressionSessionOut : NULL);
	}
	if (n == 1) {
		dump_encoders();
	}
	return st;
}

static OSStatus
diag_compression_encode_frame(VTCompressionSessionRef session, CVImageBufferRef imageBuffer,
    CMTime presentationTimeStamp, CMTime duration, CFDictionaryRef frameProperties, void *sourceFrameRefCon,
    VTEncodeInfoFlags *infoFlagsOut)
{
	static int calls;
	int n = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
	OSStatus st;

	st = VTCompressionSessionEncodeFrame(session, imageBuffer, presentationTimeStamp, duration, frameProperties,
	    sourceFrameRefCon, infoFlagsOut);
	if (n <= 6) {
		dlog("VTCompressionSessionEncodeFrame #%d session=%p img=%p pts=%lld/%d dur=%lld/%d flags=%p -> %d", n,
		    (void *)session, (void *)imageBuffer, (long long)presentationTimeStamp.value,
		    (int)presentationTimeStamp.timescale, (long long)duration.value, (int)duration.timescale,
		    (void *)infoFlagsOut, (int)st);
	}
	return st;
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} interpose_compression_create __attribute__((section("__DATA,__interpose"))) = {
	(const void *)diag_compression_create, (const void *)VTCompressionSessionCreate
};

__attribute__((used)) static struct {
	const void *ours, *theirs;
} interpose_compression_encode_frame __attribute__((section("__DATA,__interpose"))) = {
	(const void *)diag_compression_encode_frame, (const void *)VTCompressionSessionEncodeFrame
};

static const char *
id_to_utf8(id obj, char *buf, size_t room)
{
	id text;
	const char *s;

	buf[0] = '?';
	buf[1] = '\0';
	if (obj == nil) {
		return "(nil)";
	}
	text = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("description"));
	if (text == nil) {
		return "?";
	}
	s = ((const char *(*)(id, SEL))objc_msgSend)(text, sel_registerName("UTF8String"));
	if (s == NULL) {
		return "?";
	}
	strlcpy(buf, s, room);
	return buf;
}

static void
log_error(const char *where, id error)
{
	char buf_desc[240], buf_dom[96];

	if (error == nil) {
		dlog("%s: error=nil", where);
		return;
	}
	id dom = ((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("domain"));
	long code = ((long (*)(id, SEL))objc_msgSend)(error, sel_registerName("code"));
	id desc = ((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("localizedDescription"));

	dlog("%s: error domain=%s code=%ld desc=%s", where, id_to_utf8(dom, buf_dom, sizeof(buf_dom)), code,
	    id_to_utf8(desc, buf_desc, sizeof(buf_desc)));
}

static IMP old_capture_fail_error;
static void
diag_capture_fail_error(id self, SEL cmd, id error)
{
	log_error("RPCaptureManager screenCaptureDidFailWithError", error);
	if (old_capture_fail_error != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)old_capture_fail_error)(self, cmd, error);
	}
}

static IMP old_did_fail_status;
static void
diag_did_fail_status(id self, SEL cmd, id controller, long status)
{
	dlog("RPScreenCaptureManagerIOS screenCaptureController:didFailWithStatus:%ld controller=%p", status,
	    (void *)controller);
	if (old_did_fail_status != NULL) {
		((void (*)(id, SEL, id, long))(uintptr_t)old_did_fail_status)(self, cmd, controller, status);
	}
}

static IMP old_media_reset;
static void
diag_media_reset(id self, SEL cmd, id controller)
{
	dlog("RPScreenCaptureManagerIOS screenCaptureControllerMediaServicesWereReset: controller=%p",
	    (void *)controller);
	if (old_media_reset != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)old_media_reset)(self, cmd, controller);
	}
}

static IMP old_preempted;
static void
diag_preempted(id self, SEL cmd, id controller)
{
	dlog("RPScreenCaptureManagerIOS screenCaptureControllerWasPreempted: controller=%p", (void *)controller);
	if (old_preempted != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)old_preempted)(self, cmd, controller);
	}
}

static IMP old_clear_screen;
static void
diag_clear_screen(id self, SEL cmd, id controller)
{
	static int calls;
	if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) <= 4) {
		dlog("RPScreenCaptureManagerIOS screenCaptureControllerDidReceiveClearScreen: controller=%p",
		    (void *)controller);
	}
	if (old_clear_screen != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)old_clear_screen)(self, cmd, controller);
	}
}

static IMP old_start_session;
static void
diag_start_session(id self, SEL cmd, int pid, CGSize windowSize, BOOL systemRecording, id contextIDs,
    id outputHandler, id didStartHandler)
{
	dlog("RPScreenCaptureManagerIOS startSession pid=%d window=%.0fx%.0f systemRecording=%d ctx=%p out=%p didStart=%p",
	    pid, (double)windowSize.width, (double)windowSize.height, (int)systemRecording, (void *)contextIDs,
	    (void *)outputHandler, (void *)didStartHandler);
	if (old_start_session != NULL) {
		((void (*)(id, SEL, int, CGSize, BOOL, id, id, id))(uintptr_t)old_start_session)(self, cmd, pid,
		    windowSize, systemRecording, contextIDs, outputHandler, didStartHandler);
	}
}

static IMP old_received_sample;
static void
diag_received_sample(id self, SEL cmd, id controller, CMSampleBufferRef sample, unsigned int transformFlags)
{
	static int calls;
	if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) <= 4) {
		CVImageBufferRef img = sample != NULL ? CMSampleBufferGetImageBuffer(sample) : NULL;
		CMFormatDescriptionRef fd = sample != NULL ? CMSampleBufferGetFormatDescription(sample) : NULL;
		size_t w = img != NULL ? CVPixelBufferGetWidth(img) : 0;
		size_t h = img != NULL ? CVPixelBufferGetHeight(img) : 0;
		FourCharCode sub = fd != NULL ? CMFormatDescriptionGetMediaSubType(fd) : 0;
		char cc[5];

		fourcc_str((unsigned int)sub, cc);
		dlog("RPScreenCaptureManagerIOS didReceiveSampleBuffer sample=%p img=%p %zux%zu subtype=%s flags=%#x",
		    (void *)sample, (void *)img, w, h, cc, transformFlags);
	}
	if (old_received_sample != NULL) {
		((void (*)(id, SEL, id, CMSampleBufferRef, unsigned int))(uintptr_t)old_received_sample)(self, cmd,
		    controller, sample, transformFlags);
	}
}

static IMP old_create_encoding;
static void
diag_create_encoding(id self, SEL cmd, int width, int height)
{
	dlog("RPClipSession createEncodingSessionWithWidth:%d withHeight:%d", width, height);
	if (old_create_encoding != NULL) {
		((void (*)(id, SEL, int, int))(uintptr_t)old_create_encoding)(self, cmd, width, height);
	}
}

static void
hook_method(const char *class_name, const char *selector, IMP replacement, IMP *original)
{
	Class cls = objc_getClass(class_name);

	if (cls == NULL) {
		dlog("hook: class %s not found", class_name);
		return;
	}
	Method method = class_getInstanceMethod(cls, sel_registerName(selector));

	if (method == NULL) {
		dlog("hook: -[%s %s] not found", class_name, selector);
		return;
	}
	const char *types = method_getTypeEncoding(method);
	IMP old = method_setImplementation(method, replacement);

	if (original != NULL) {
		*original = old;
	}
	dlog("hook: -[%s %s] types=%s old=%p", class_name, selector, types != NULL ? types : "?", (void *)(uintptr_t)old);
}

static void
install_objc_hooks(void)
{
	static bool done;

	if (__atomic_exchange_n(&done, true, __ATOMIC_ACQ_REL)) {
		return;
	}
	hook_method("RPCaptureManager", "screenCaptureDidFailWithError:", (IMP)diag_capture_fail_error,
	    &old_capture_fail_error);
	hook_method("RPScreenCaptureManagerIOS", "startSessionWithPID:windowSize:systemRecording:contextIDs:outputHandler:didStartHandler:",
	    (IMP)diag_start_session, &old_start_session);
	hook_method("RPScreenCaptureManagerIOS", "screenCaptureController:didReceiveSampleBuffer:transformFlags:",
	    (IMP)diag_received_sample, &old_received_sample);
	hook_method("RPScreenCaptureManagerIOS", "screenCaptureController:didFailWithStatus:", (IMP)diag_did_fail_status,
	    &old_did_fail_status);
	hook_method("RPScreenCaptureManagerIOS", "screenCaptureControllerMediaServicesWereReset:", (IMP)diag_media_reset,
	    &old_media_reset);
	hook_method("RPScreenCaptureManagerIOS", "screenCaptureControllerWasPreempted:", (IMP)diag_preempted,
	    &old_preempted);
	hook_method("RPScreenCaptureManagerIOS", "screenCaptureControllerDidReceiveClearScreen:", (IMP)diag_clear_screen,
	    &old_clear_screen);
	hook_method("RPClipSession", "createEncodingSessionWithWidth:withHeight:", (IMP)diag_create_encoding,
	    &old_create_encoding);
}

__attribute__((constructor)) static void
hakios_replay_diag_init(void)
{
	const char *name = getprogname();

	dlog("loaded into %s pid=%d uid=%d", name != NULL ? name : "?", (int)getpid(), (int)getuid());
	install_objc_hooks();
}
/* diag_end_xudaz */
