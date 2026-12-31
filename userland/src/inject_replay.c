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
#include <os/log.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);
extern void _dyld_register_func_for_add_image(void (*func)(const struct mach_header *mh, intptr_t vmaddr_slide));
static void install_fig_hooks(void);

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

/*
 * gl1446: ReplayKit on iOS 16.5 asks AVAssetWriter for an 'avc1' encoder, but this system has no
 * usable H.264 encoder (H264SW is decode-only, H264H9 needs Apple AVE hardware). The only encoder
 * that works here is VCPHEVC's software HEVC codec. Encoder registration is per process, so
 * register it in replayd too (mediaserverd already does this for HEIC photos), and retarget
 * AVAssetWriterInput's video settings from avc1 to hvc1.
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ?
	    (int (*)(uint32_t, CFDictionaryRef, void *))dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ?
	    (CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
	CFDictionaryRef info;
	const void *keys[3], *values[3];
	int status;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		dlog("register HEVC encoder: missing piece codec=%p create=%p register=%p keys=%p/%p/%p", codec, create,
		    (void *)(uintptr_t)register_encoder, (void *)id_key, (void *)name_key, (void *)hardware_key);
		return;
	}
	keys[0] = *id_key;
	keys[1] = *name_key;
	keys[2] = *hardware_key;
	values[0] = CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp");
	values[1] = CFSTR("HEVC (VCPHEVC, software)");
	values[2] = kCFBooleanFalse;
	info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	if (info == NULL) {
		return;
	}
	status = register_encoder('hvc1', info, create);
	CFRelease(info);
	dlog("VTRegisterVideoEncoderWithInfo hvc1 (VCPHEVC software) -> %d", status);
}

static const char *
cf_to_c(CFTypeRef v, char *buf, size_t room)
{
	if (v == NULL) {
		return "(null)";
	}
	if (CFGetTypeID(v) == CFStringGetTypeID() && CFStringGetCString((CFStringRef)v, buf, room, kCFStringEncodingUTF8)) {
		return buf;
	}
	if (CFGetTypeID(v) == CFNumberGetTypeID()) {
		long long n = 0;

		CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n);
		snprintf(buf, room, "%lld", n);
		return buf;
	}
	return "(other)";
}

static CFTypeRef
dict_get_any(CFDictionaryRef d, CFStringRef full, CFStringRef short_name)
{
	CFTypeRef v;

	if (d == NULL) {
		return NULL;
	}
	v = CFDictionaryGetValue(d, full);
	if (v == NULL) {
		v = CFDictionaryGetValue(d, short_name);
	}
	return v;
}

static void
log_video_settings(const char *where, CFDictionaryRef d)
{
	char b[7][48];
	CFDictionaryRef cp = NULL;
	CFTypeRef v, prof = NULL;

	if (d == NULL || CFGetTypeID(d) != CFDictionaryGetTypeID()) {
		dlog("%s: settings=%p not-dictionary", where, (void *)d);
		return;
	}
	v = CFDictionaryGetValue(d, CFSTR("AVVideoCompressionPropertiesKey"));
	if (v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
		cp = (CFDictionaryRef)v;
	}
	prof = dict_get_any(d, CFSTR("AVVideoProfileLevelKey"), CFSTR("ProfileLevel"));
	if (prof == NULL && cp != NULL) {
		prof = dict_get_any(cp, CFSTR("AVVideoProfileLevelKey"), CFSTR("ProfileLevel"));
	}
	dlog("%s: codec=%s w=%s h=%s profile=%s bitrate=%s fps=%s keyint=%s", where,
	    cf_to_c(CFDictionaryGetValue(d, CFSTR("AVVideoCodecKey")), b[0], sizeof(b[0])),
	    cf_to_c(CFDictionaryGetValue(d, CFSTR("AVVideoWidthKey")), b[1], sizeof(b[1])),
	    cf_to_c(CFDictionaryGetValue(d, CFSTR("AVVideoHeightKey")), b[2], sizeof(b[2])),
	    cf_to_c(prof, b[3], sizeof(b[3])),
	    cf_to_c(cp != NULL ? dict_get_any(cp, CFSTR("AVVideoAverageBitRateKey"), CFSTR("AverageBitRate")) : NULL,
		b[4], sizeof(b[4])),
	    cf_to_c(cp != NULL ? dict_get_any(cp, CFSTR("AVVideoExpectedSourceFrameRateKey"),
		CFSTR("ExpectedFrameRate")) : NULL, b[5], sizeof(b[5])),
	    cf_to_c(cp != NULL ? dict_get_any(cp, CFSTR("AVVideoMaxKeyFrameIntervalKey"),
		CFSTR("MaxKeyFrameInterval")) : NULL, b[6], sizeof(b[6])));
}

static void
log_dict_keys(const char *where, CFDictionaryRef d)
{
	char buf[400];
	size_t used = 0;
	CFIndex n, i;
	const void **keys;

	if (d == NULL || CFGetTypeID(d) != CFDictionaryGetTypeID()) {
		return;
	}
	n = CFDictionaryGetCount(d);
	keys = malloc((size_t)(n > 0 ? n : 1) * sizeof(*keys));
	if (keys == NULL) {
		return;
	}
	CFDictionaryGetKeysAndValues(d, keys, NULL);
	buf[0] = '\0';
	for (i = 0; i < n && i < 14 && used + 4 < sizeof(buf); i++) {
		char kb[40];
		int w;

		if (CFGetTypeID(keys[i]) != CFStringGetTypeID() ||
		    !CFStringGetCString((CFStringRef)keys[i], kb, sizeof(kb), kCFStringEncodingUTF8)) {
			continue;
		}
		w = snprintf(buf + used, sizeof(buf) - used, "%s%s", used > 0 ? " " : "", kb);
		if (w > 0) {
			used += (size_t)w;
		}
	}
	dlog("%s keys(%ld): %s", where, (long)n, buf);
	free(keys);
}

/* The video settings passed to AVAssetWriterInput on iOS 16.5 place H.264 compression
 * properties in more than one place (including a top-level ProfileLevel); replace every
 * ProfileLevel in the tree and drop H.264-only keys when switching to hvc1. */
static void
hevc_fix_tree(CFMutableDictionaryRef dict, int depth)
{
	CFIndex n = CFDictionaryGetCount(dict);
	CFIndex i;
	const void **keys, **vals;

	keys = malloc((size_t)(n > 0 ? n : 1) * sizeof(*keys));
	vals = malloc((size_t)(n > 0 ? n : 1) * sizeof(*vals));
	if (keys == NULL || vals == NULL) {
		free(keys);
		free(vals);
		return;
	}
	CFDictionaryGetKeysAndValues(dict, keys, vals);
	for (i = 0; i < n; i++) {
		char kb[64];
		CFTypeRef v = vals[i];

		kb[0] = '\0';
		if (CFGetTypeID(keys[i]) == CFStringGetTypeID()) {
			(void)CFStringGetCString((CFStringRef)keys[i], kb, sizeof(kb), kCFStringEncodingUTF8);
		}
		if (strcmp(kb, "AVVideoProfileLevelKey") == 0 || strcmp(kb, "ProfileLevel") == 0) {
			CFDictionarySetValue(dict, keys[i], CFSTR("HEVC_Main_AutoLevel"));
			continue;
		}
		if (strcmp(kb, "AVVideoH264EntropyMode") == 0 || strcmp(kb, "AVVideoH264EntropyModeKey") == 0 ||
		    strcmp(kb, "H264EntropyMode") == 0 || strcmp(kb, "AVVideoEncoderSpecificationKey") == 0 ||
		    strcmp(kb, "EncoderSpecification") == 0) {
			CFDictionaryRemoveValue(dict, keys[i]);
			continue;
		}
		if (depth < 3 && v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
			CFMutableDictionaryRef sub = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0,
			    (CFDictionaryRef)v);

			if (sub != NULL) {
				hevc_fix_tree(sub, depth + 1);
				CFDictionarySetValue(dict, keys[i], sub);
				CFRelease(sub);
			}
		}
	}
	free(keys);
	free(vals);
}

/* A new settings dictionary (owned by the caller) with hvc1, or NULL if the codec is not avc1. */
static CFDictionaryRef
hevc_settings_from_avc(CFDictionaryRef in)
{
	CFTypeRef codec;
	CFMutableDictionaryRef out;

	if (in == NULL || CFGetTypeID(in) != CFDictionaryGetTypeID()) {
		return NULL;
	}
	codec = CFDictionaryGetValue(in, CFSTR("AVVideoCodecKey"));
	if (codec == NULL || CFGetTypeID(codec) != CFStringGetTypeID() || !CFEqual(codec, CFSTR("avc1"))) {
		return NULL;
	}
	out = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, in);
	if (out == NULL) {
		return NULL;
	}
	CFDictionarySetValue(out, CFSTR("AVVideoCodecKey"), CFSTR("hvc1"));
	hevc_fix_tree(out, 0);
	return out;
}

static IMP old_avawi_init, old_avawi_init_hint, old_avawi_init_attr, old_avawi_class, old_avawi_class_attr;

static void
avawi_log_change(const char *where, CFDictionaryRef before, CFDictionaryRef after)
{
	static int logged;

	if (__atomic_add_fetch(&logged, 1, __ATOMIC_RELAXED) <= 8) {
		log_video_settings(where, before);
		log_dict_keys(where, before);
		if (before != NULL && CFGetTypeID(before) == CFDictionaryGetTypeID()) {
			CFTypeRef cp = CFDictionaryGetValue(before, CFSTR("AVVideoCompressionPropertiesKey"));

			if (cp != NULL && CFGetTypeID(cp) == CFDictionaryGetTypeID()) {
				log_dict_keys("avc1 compression", (CFDictionaryRef)cp);
			}
		}
		log_video_settings("hvc1", after);
	}
}

static id
diag_avawi_init(id self, SEL cmd, id mediaType, id outputSettings)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out;

	if (fixed != NULL) {
		avawi_log_change("AVAssetWriterInput init avc1", (CFDictionaryRef)outputSettings, fixed);
	}
	out = old_avawi_init != NULL ? ((id (*)(id, SEL, id, id))(uintptr_t)old_avawi_init)(self, cmd, mediaType,
	    fixed != NULL ? (id)fixed : outputSettings) : nil;
	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

/* The initializer ReplayKit actually reaches: -initWithMediaType:outputSettings:sourceFormatHint: */
static id
diag_avawi_init_hint(id self, SEL cmd, id mediaType, id outputSettings, const void *sourceFormatHint)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out;

	if (fixed != NULL) {
		avawi_log_change("AVAssetWriterInput init+hint avc1", (CFDictionaryRef)outputSettings, fixed);
	}
	out = old_avawi_init_hint != NULL ?
	    ((id (*)(id, SEL, id, id, const void *))(uintptr_t)old_avawi_init_hint)(self, cmd, mediaType,
	    fixed != NULL ? (id)fixed : outputSettings, sourceFormatHint) : nil;
	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
diag_avawi_init_attr(id self, SEL cmd, id mediaType, id outputSettings, id attributes)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out;

	if (fixed != NULL) {
		avawi_log_change("AVAssetWriterInput init+attr avc1", (CFDictionaryRef)outputSettings, fixed);
	}
	out = old_avawi_init_attr != NULL ? ((id (*)(id, SEL, id, id, id))(uintptr_t)old_avawi_init_attr)(self, cmd,
	    mediaType, fixed != NULL ? (id)fixed : outputSettings, attributes) : nil;
	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
diag_avawi_class(id self, SEL cmd, id mediaType, id outputSettings)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out;

	if (fixed != NULL) {
		avawi_log_change("AVAssetWriterInput +with avc1", (CFDictionaryRef)outputSettings, fixed);
	}
	out = old_avawi_class != NULL ? ((id (*)(id, SEL, id, id))(uintptr_t)old_avawi_class)(self, cmd, mediaType,
	    fixed != NULL ? (id)fixed : outputSettings) : nil;
	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static id
diag_avawi_class_attr(id self, SEL cmd, id mediaType, id outputSettings, id attributes)
{
	CFDictionaryRef fixed = hevc_settings_from_avc((CFDictionaryRef)outputSettings);
	id out;

	if (fixed != NULL) {
		avawi_log_change("AVAssetWriterInput +with+attr avc1", (CFDictionaryRef)outputSettings, fixed);
	}
	out = old_avawi_class_attr != NULL ? ((id (*)(id, SEL, id, id, id))(uintptr_t)old_avawi_class_attr)(self, cmd,
	    mediaType, fixed != NULL ? (id)fixed : outputSettings, attributes) : nil;
	if (fixed != NULL) {
		CFRelease(fixed);
	}
	return out;
}

static bool avf_hooks_installed;
static pthread_mutex_t avf_hooks_lock = PTHREAD_MUTEX_INITIALIZER;

static void
install_avf_hooks(void)
{
	Class cls;
	Method m;
	const char *types;

	if (__atomic_load_n(&avf_hooks_installed, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&avf_hooks_lock);
	if (__atomic_load_n(&avf_hooks_installed, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&avf_hooks_lock);
		return;
	}
	cls = objc_getClass("AVAssetWriterInput");
	if (cls == NULL) {
		pthread_mutex_unlock(&avf_hooks_lock);
		return;
	}
	m = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:"));
	if (m != NULL) {
		types = method_getTypeEncoding(m);
		old_avawi_init = method_setImplementation(m, (IMP)diag_avawi_init);
		dlog("hook: -[AVAssetWriterInput initWithMediaType:outputSettings:] types=%s old=%p",
		    types != NULL ? types : "?", (void *)(uintptr_t)old_avawi_init);
	}
	m = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:sourceFormatHint:"));
	if (m != NULL) {
		types = method_getTypeEncoding(m);
		old_avawi_init_hint = method_setImplementation(m, (IMP)diag_avawi_init_hint);
		dlog("hook: -[AVAssetWriterInput initWithMediaType:outputSettings:sourceFormatHint:] types=%s old=%p",
		    types != NULL ? types : "?", (void *)(uintptr_t)old_avawi_init_hint);
	}
	m = class_getInstanceMethod(cls, sel_registerName("initWithMediaType:outputSettings:sourcePixelBufferAttributes:"));
	if (m != NULL) {
		types = method_getTypeEncoding(m);
		old_avawi_init_attr = method_setImplementation(m, (IMP)diag_avawi_init_attr);
		dlog("hook: -[AVAssetWriterInput initWithMediaType:outputSettings:sourcePixelBufferAttributes:] types=%s old=%p",
		    types != NULL ? types : "?", (void *)(uintptr_t)old_avawi_init_attr);
	}
	m = class_getClassMethod(cls, sel_registerName("assetWriterInputWithMediaType:outputSettings:"));
	if (m != NULL) {
		types = method_getTypeEncoding(m);
		old_avawi_class = method_setImplementation(m, (IMP)diag_avawi_class);
		dlog("hook: +[AVAssetWriterInput assetWriterInputWithMediaType:outputSettings:] types=%s old=%p",
		    types != NULL ? types : "?", (void *)(uintptr_t)old_avawi_class);
	}
	m = class_getClassMethod(cls,
	    sel_registerName("assetWriterInputWithMediaType:outputSettings:sourcePixelBufferAttributes:"));
	if (m != NULL) {
		types = method_getTypeEncoding(m);
		old_avawi_class_attr = method_setImplementation(m, (IMP)diag_avawi_class_attr);
		dlog("hook: +[AVAssetWriterInput assetWriterInputWithMediaType:outputSettings:sourcePixelBufferAttributes:] types=%s old=%p",
		    types != NULL ? types : "?", (void *)(uintptr_t)old_avawi_class_attr);
	}
	__atomic_store_n(&avf_hooks_installed, true, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&avf_hooks_lock);
}

static void install_photos_hooks(void);

static void
avf_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	install_avf_hooks();
	install_photos_hooks();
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

static void
dump_call_stack(const char *where, int max_frames)
{
	Class thread_class = objc_getClass("NSThread");
	id syms;
	CFArrayRef array;
	CFIndex count, i;

	if (thread_class == NULL) {
		dlog("%s: NSThread class not found", where);
		return;
	}
	syms = ((id (*)(id, SEL))objc_msgSend)((id)thread_class, sel_registerName("callStackSymbols"));
	if (syms == nil) {
		dlog("%s: callStackSymbols nil", where);
		return;
	}
	array = (CFArrayRef)syms;
	count = CFArrayGetCount(array);
	dlog("%s: callStackSymbols count=%ld", where, (long)count);
	for (i = 0; i < count && i < max_frames; i++) {
		CFStringRef s = (CFStringRef)CFArrayGetValueAtIndex(array, i);
		char buf[400];

		if (s != NULL && CFGetTypeID(s) == CFStringGetTypeID() &&
		    CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8)) {
			dlog("%s: stack[%ld] %s", where, (long)i, buf);
		}
	}
}

static IMP old_did_fail_status;
static void
diag_did_fail_status(id self, SEL cmd, id controller, long status)
{
	dlog("RPScreenCaptureManagerIOS screenCaptureController:didFailWithStatus:%ld controller=%p class=%s", status,
	    (void *)controller, controller != nil ? object_getClassName(controller) : "(nil)");
	dump_call_stack("didFailWithStatus", 12);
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
	install_fig_hooks();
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

static IMP old_set_clone_mirroring;
static void
diag_set_clone_mirroring(id self, SEL cmd, long mode, id contextIDs)
{
	char buf[256];

	dlog("RPScreenCaptureManagerIOS setCloneMirroringMode mode=%ld ctx=%s", mode,
	    id_to_utf8(contextIDs, buf, sizeof(buf)));
	if (old_set_clone_mirroring != NULL) {
		((void (*)(id, SEL, long, id))(uintptr_t)old_set_clone_mirroring)(self, cmd, mode, contextIDs);
	}
}

static void (*real_bks_set_clone_mirroring_mode)(int);
static void (*real_bks_set_replay_clone_contexts)(id);
static int bks_rebind_total;

static void
diag_bks_set_clone_mirroring_mode(int mode)
{
	static int calls;

	if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) <= 16) {
		dlog("BKSDisplayServicesSetCloneMirroringMode(%d) real=%p", mode,
		    (void *)(uintptr_t)real_bks_set_clone_mirroring_mode);
	}
	if (real_bks_set_clone_mirroring_mode != NULL) {
		real_bks_set_clone_mirroring_mode(mode);
	}
}

static void
diag_bks_set_replay_clone_contexts(id contexts)
{
	char buf[256];
	static int calls;

	if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) <= 16) {
		dlog("BKSDisplayServicesSetReplayCloneContexts(%s) real=%p", id_to_utf8(contexts, buf, sizeof(buf)),
		    (void *)(uintptr_t)real_bks_set_replay_clone_contexts);
	}
	if (real_bks_set_replay_clone_contexts != NULL) {
		real_bks_set_replay_clone_contexts(contexts);
	}
}

static const struct {
	const char *name;
	const void *replacement;
} replay_rebind_targets[] = {
	{ "_BKSDisplayServicesSetCloneMirroringMode", (const void *)diag_bks_set_clone_mirroring_mode },
	{ "_BKSDisplayServicesSetReplayCloneContexts", (const void *)diag_bks_set_replay_clone_contexts },
};

static int
replay_rebind_image(const struct mach_header_64 *header, intptr_t slide)
{
	const struct load_command *command = (const struct load_command *)(header + 1);
	const struct segment_command_64 *linkedit = NULL;
	const struct symtab_command *symtab = NULL;
	const struct dysymtab_command *dysymtab = NULL;
	int rebound = 0;

	if (header->magic != MH_MAGIC_64) {
		return 0;
	}
	for (uint32_t i = 0; i < header->ncmds; i++, command = (const void *)((const char *)command + command->cmdsize)) {
		if (command->cmd == LC_SEGMENT_64 &&
		    strcmp(((const struct segment_command_64 *)command)->segname, SEG_LINKEDIT) == 0) {
			linkedit = (const void *)command;
		} else if (command->cmd == LC_SYMTAB) {
			symtab = (const void *)command;
		} else if (command->cmd == LC_DYSYMTAB) {
			dysymtab = (const void *)command;
		}
	}
	if (linkedit == NULL || symtab == NULL || dysymtab == NULL || dysymtab->nindirectsyms == 0) {
		return 0;
	}
	uintptr_t base = (uintptr_t)slide + linkedit->vmaddr - linkedit->fileoff;
	const struct nlist_64 *symbols = (const void *)(base + symtab->symoff);
	const char *strings = (const char *)(base + symtab->stroff);
	const uint32_t *indirect = (const uint32_t *)(base + dysymtab->indirectsymoff);

	command = (const struct load_command *)(header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++, command = (const void *)((const char *)command + command->cmdsize)) {
		const struct segment_command_64 *segment = (const void *)command;
		const struct section_64 *section = (const void *)(segment + 1);

		if (command->cmd != LC_SEGMENT_64 || (strcmp(segment->segname, SEG_DATA) != 0 &&
		    strcmp(segment->segname, "__DATA_CONST") != 0)) {
			continue;
		}
		for (uint32_t s = 0; s < segment->nsects; s++, section++) {
			uint32_t type = section->flags & SECTION_TYPE;
			void **pointers = (void **)((uintptr_t)slide + section->addr);

			if (type != S_LAZY_SYMBOL_POINTERS && type != S_NON_LAZY_SYMBOL_POINTERS) {
				continue;
			}
			for (uint64_t k = 0; k < section->size / sizeof(void *); k++) {
				uint32_t index = indirect[section->reserved1 + k];
				const void *replacement = NULL;
				vm_address_t page;

				if ((index & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) != 0 || index >= symtab->nsyms) {
					continue;
				}
				for (size_t t = 0; t < sizeof(replay_rebind_targets) / sizeof(replay_rebind_targets[0]); t++) {
					if (strcmp(strings + symbols[index].n_un.n_strx, replay_rebind_targets[t].name) == 0) {
						replacement = replay_rebind_targets[t].replacement;
						break;
					}
				}
				if (replacement == NULL || pointers[k] == replacement) {
					continue;
				}
				page = (vm_address_t)&pointers[k] & ~(vm_address_t)(vm_page_size - 1);
				if (vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE |
				    VM_PROT_COPY) != KERN_SUCCESS) {
					continue;
				}
				pointers[k] = (void *)replacement;
				rebound++;
				if (strcmp(segment->segname, "__DATA_CONST") == 0) {
					(void)vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ);
				}
			}
		}
	}
	return rebound;
}

static void
replay_image_added(const struct mach_header *header, intptr_t slide)
{
	size_t length = 0;
	uintptr_t cache = (uintptr_t)_dyld_get_shared_cache_range(&length);

	if (header == NULL || (cache != 0 && (uintptr_t)header >= cache && (uintptr_t)header < cache + length)) {
		return;
	}
	if (header->magic == MH_MAGIC_64) {
		int n = replay_rebind_image((const struct mach_header_64 *)header, slide);

		if (n > 0) {
			Dl_info info;

			bks_rebind_total += n;
			dlog("BKS rebind %d slot(s) in %s", n,
			    dladdr(header, &info) && info.dli_fname != NULL ? info.dli_fname : "?");
		}
	}
}

static void
install_bks_hooks(void)
{
	static bool done;

	if (__atomic_exchange_n(&done, true, __ATOMIC_ACQ_REL)) {
		return;
	}
	real_bks_set_clone_mirroring_mode = (void (*)(int))dlsym(RTLD_DEFAULT,
	    "BKSDisplayServicesSetCloneMirroringMode");
	real_bks_set_replay_clone_contexts = (void (*)(id))dlsym(RTLD_DEFAULT,
	    "BKSDisplayServicesSetReplayCloneContexts");
	dlog("BKS real funcs: SetCloneMirroringMode=%p SetReplayCloneContexts=%p",
	    (void *)(uintptr_t)real_bks_set_clone_mirroring_mode,
	    (void *)(uintptr_t)real_bks_set_replay_clone_contexts);
	_dyld_register_func_for_add_image(replay_image_added);
	dlog("BKS rebound total=%d", bks_rebind_total);
}

static bool
void_noarg_types(const char *types)
{
	const char *p;

	if (types == NULL || types[0] != 'v') {
		return false;
	}
	p = types + 1;
	while (*p >= '0' && *p <= '9') {
		p++;
	}
	if (*p != '@') {
		return false;
	}
	p++;
	while (*p >= '0' && *p <= '9') {
		p++;
	}
	if (*p != ':') {
		return false;
	}
	p++;
	while (*p >= '0' && *p <= '9') {
		p++;
	}
	return *p == '\0';
}

static IMP old_fig_start_capture;
static bool fig_start_capture_hooked;
static IMP old_fig_create;
static bool fig_create_hooked;

static void
diag_fig_start_capture(id self, SEL cmd)
{
	dlog("FigScreenCaptureController startCapture self=%p class=%s", (void *)self,
	    self != nil ? object_getClassName(self) : "(nil)");
	if (old_fig_start_capture != NULL) {
		((void (*)(id, SEL))(uintptr_t)old_fig_start_capture)(self, cmd);
	}
}

static id
diag_fig_create(id self, SEL cmd, CGSize size, const CMTime *minInterval)
{
	static int calls;
	id obj = nil;

	if (old_fig_create != NULL) {
		obj = ((id (*)(id, SEL, CGSize, const CMTime *))(uintptr_t)old_fig_create)(self, cmd, size, minInterval);
	}
	if (__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) <= 8) {
		dlog("FigScreenCaptureController create size=%.0fx%.0f interval=%lld/%d -> obj=%p class=%s",
		    (double)size.width, (double)size.height,
		    minInterval != NULL ? (long long)minInterval->value : 0,
		    minInterval != NULL ? (int)minInterval->timescale : 0, (void *)obj,
		    obj != nil ? object_getClassName(obj) : "(nil)");
	}
	return obj;
}

static void
install_fig_hooks(void)
{
	Class cls = objc_getClass("FigScreenCaptureController");
	Method method;
	const char *types;

	if (cls == NULL) {
		return;
	}
	if (!__atomic_load_n(&fig_start_capture_hooked, __ATOMIC_ACQUIRE)) {
		method = class_getInstanceMethod(cls, sel_registerName("startCapture"));
		if (method == NULL) {
			dlog("hook: -[FigScreenCaptureController startCapture] not found");
			__atomic_store_n(&fig_start_capture_hooked, true, __ATOMIC_RELEASE);
		} else {
			types = method_getTypeEncoding(method);
			dlog("hook: -[FigScreenCaptureController startCapture] types=%s", types != NULL ? types : "?");
			if (void_noarg_types(types)) {
				old_fig_start_capture = method_setImplementation(method, (IMP)diag_fig_start_capture);
				__atomic_store_n(&fig_start_capture_hooked, true, __ATOMIC_RELEASE);
				dlog("hook: -[FigScreenCaptureController startCapture] hooked old=%p",
				    (void *)(uintptr_t)old_fig_start_capture);
			} else {
				__atomic_store_n(&fig_start_capture_hooked, true, __ATOMIC_RELEASE);
			}
		}
	}
	if (!__atomic_load_n(&fig_create_hooked, __ATOMIC_ACQUIRE)) {
		method = class_getClassMethod(cls,
		    sel_registerName("screenCaptureControllerWithSize:minIntervalBetweenFrames:"));
		if (method == NULL) {
			dlog("hook: +[FigScreenCaptureController screenCaptureControllerWithSize:minIntervalBetweenFrames:] not found");
			__atomic_store_n(&fig_create_hooked, true, __ATOMIC_RELEASE);
		} else {
			types = method_getTypeEncoding(method);
			dlog("hook: +[FigScreenCaptureController screenCaptureControllerWithSize:minIntervalBetweenFrames:] types=%s",
			    types != NULL ? types : "?");
			if (types != NULL && types[0] == '@' && strstr(types, "CGSize=dd") != NULL &&
			    strstr(types, "qiIq") != NULL) {
				old_fig_create = method_setImplementation(method, (IMP)diag_fig_create);
				__atomic_store_n(&fig_create_hooked, true, __ATOMIC_RELEASE);
				dlog("hook: +[FigScreenCaptureController screenCaptureControllerWithSize:minIntervalBetweenFrames:] hooked old=%p",
				    (void *)(uintptr_t)old_fig_create);
			} else {
				__atomic_store_n(&fig_create_hooked, true, __ATOMIC_RELEASE);
			}
		}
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

/*
 * gl1449: Fix replayd Save-to-Photos failure (kTCCServicePhotosAdd -> kTCCErrorDomain Code=2 ->
 * PHPhotosErrorDomain Code=-1 / RPRecordingErrorDomain -5831) + detailed error logging for
 * AVAssetExportSession & RPPhotosUtility.
 *
 * Root cause: /usr/libexec/replayd has com.apple.private.tcc.allow = [kTCCServicePhotos] and
 * com.apple.photos.bourgeoisie = true, but NOT kTCCServicePhotosAdd. When PhotoKit queries
 * AddOnly (scope/level 1), tccd cannot construct a bundle identity for the non-bundle daemon
 * and returns kTCCErrorDomain Code=2. Remapping AddOnly (1) -> ReadWrite (2) routes through
 * kTCCServicePhotos which replayd is already entitled for.
 */
static pthread_mutex_t photos_hooks_lock = PTHREAD_MUTEX_INITIALIZER;
static bool ph_hooks_installed;
static bool pl_hooks_installed;
static bool avexp_hooks_installed;

static IMP old_ph_auth_status_level;
static IMP old_ph_req_auth_level;
static IMP old_pl_access_scope;
static IMP old_pl_access_scope_audit;
static IMP old_pl_check_scope;
static IMP old_pl_check_scope_handler;
static IMP old_avexp_status;
static IMP old_rp_export_photos;
static IMP old_rp_show_alert_failed;
static bool is_assetsd_proc;

static void
log_error_deep(const char *where, id error)
{
	char buf_ui[320];

	log_error(where, error);
	if (error == nil) {
		return;
	}
	id ui = ((id (*)(id, SEL))objc_msgSend)(error, sel_registerName("userInfo"));

	if (ui != nil) {
		dlog("%s: userInfo=%s", where, id_to_utf8(ui, buf_ui, sizeof(buf_ui)));
		id under = ((id (*)(id, SEL, id))objc_msgSend)(ui, sel_registerName("objectForKey:"),
		    (id)CFSTR("NSUnderlyingError"));

		if (under != nil) {
			log_error("  underlying", under);
		}
	}
}

static void
log_url_file_probe(const char *where, id url)
{
	char pathbuf[256];
	unsigned char hdr[16];
	ssize_t nr;
	off_t fsz;
	int fd;

	if (url == nil) {
		dlog("%s: url=nil", where);
		return;
	}
	id pstr = ((id (*)(id, SEL))objc_msgSend)(url, sel_registerName("path"));
	const char *p = id_to_utf8(pstr, pathbuf, sizeof(pathbuf));

	fd = open(p, O_RDONLY);
	if (fd < 0) {
		dlog("%s: path=%s open failed", where, p);
		return;
	}
	fsz = lseek(fd, 0, SEEK_END);
	(void)lseek(fd, 0, SEEK_SET);
	memset(hdr, 0, sizeof(hdr));
	nr = read(fd, hdr, sizeof(hdr));
	close(fd);
	dlog("%s: path=%s size=%lld read=%zd hdr=%02x%02x%02x%02x '%c%c%c%c' '%c%c%c%c'",
	    where, p, (long long)fsz, nr,
	    hdr[0], hdr[1], hdr[2], hdr[3],
	    (hdr[4] >= 32 && hdr[4] < 127) ? hdr[4] : '.',
	    (hdr[5] >= 32 && hdr[5] < 127) ? hdr[5] : '.',
	    (hdr[6] >= 32 && hdr[6] < 127) ? hdr[6] : '.',
	    (hdr[7] >= 32 && hdr[7] < 127) ? hdr[7] : '.',
	    (hdr[8] >= 32 && hdr[8] < 127) ? hdr[8] : '.',
	    (hdr[9] >= 32 && hdr[9] < 127) ? hdr[9] : '.',
	    (hdr[10] >= 32 && hdr[10] < 127) ? hdr[10] : '.',
	    (hdr[11] >= 32 && hdr[11] < 127) ? hdr[11] : '.');
}

static long
gl1449_ph_auth_status_level(id self, SEL cmd, long level)
{
	long mapped = (level == 1) ? 2 : level;
	long r = old_ph_auth_status_level != NULL ?
	    ((long (*)(id, SEL, long))(uintptr_t)old_ph_auth_status_level)(self, cmd, mapped) : 3;

	dlog("gl1449 PHPhotoLibrary authorizationStatusForAccessLevel:%ld (mapped %ld) -> %ld",
	    level, mapped, r);
	return r;
}

static void
gl1449_ph_req_auth_level(id self, SEL cmd, long level, id handler)
{
	long mapped = (level == 1) ? 2 : level;

	dlog("gl1449 PHPhotoLibrary requestAuthorizationForAccessLevel:%ld -> mapped %ld",
	    level, mapped);
	if (old_ph_req_auth_level != NULL) {
		((void (*)(id, SEL, long, id))(uintptr_t)old_ph_req_auth_level)(self, cmd, mapped, handler);
	}
}

static long
gl1449_pl_access_scope(id self, SEL cmd, long scope)
{
	long mapped = (scope == 1) ? 2 : scope;
	long r = old_pl_access_scope != NULL ?
	    ((long (*)(id, SEL, long))(uintptr_t)old_pl_access_scope)(self, cmd, mapped) : 0;

	dlog("gl1450[%s] PLPrivacy photosAccessAllowedWithScope:%ld (mapped %ld) -> %ld",
	    is_assetsd_proc ? "assetsd" : "replayd", scope, mapped, r);
	return r;
}

static long
gl1450_pl_access_scope_audit(id self, SEL cmd, long scope, audit_token_t token, id clientAuth)
{
	static int calls;
	char abuf[160];
	long r = old_pl_access_scope_audit != NULL ?
	    ((long (*)(id, SEL, long, audit_token_t, id))(uintptr_t)old_pl_access_scope_audit)(
	        self, cmd, scope, token, clientAuth) : 0;
	long mapped = scope;
	int n = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);

	abuf[0] = '\0';
	if (scope == 1 && r != 0 && old_pl_access_scope_audit != NULL) {
		const char *auth_s = id_to_utf8(clientAuth, abuf, sizeof(abuf));

		/*
		 * gl1452: Only fall back AddOnly (1) -> ReadWrite (2) for replayd, which holds
		 * kTCCServicePhotos without kTCCServicePhotosAdd. Apps like MobileSafari hold
		 * kTCCServicePhotosAdd without kTCCServicePhotos and must keep scope=1 intact.
		 */
		if (auth_s != NULL && strstr(auth_s, "replayd") != NULL) {
			mapped = 2;
			r = ((long (*)(id, SEL, long, audit_token_t, id))(uintptr_t)old_pl_access_scope_audit)(
			    self, cmd, mapped, token, clientAuth);
		}
	}
	if (scope == 1 || n <= 16) {
		const char *auth_s = abuf[0] != '\0' ? abuf : id_to_utf8(clientAuth, abuf, sizeof(abuf));

		dlog("gl1452[%s] PLPrivacy photosAccessAllowedWithScope:%ld (mapped %ld) pid=%u auth=%s -> %ld",
		    is_assetsd_proc ? "assetsd" : "replayd", scope, mapped,
		    (unsigned)token.val[5], auth_s, r);
	}
	return r;
}

static long
gl1449_pl_check_scope(id self, SEL cmd, long scope)
{
	long mapped = (scope == 1) ? 2 : scope;
	long r = old_pl_check_scope != NULL ?
	    ((long (*)(id, SEL, long))(uintptr_t)old_pl_check_scope)(self, cmd, mapped) : 0;

	dlog("gl1450[%s] PLPrivacy checkPhotosAccessAllowedWithScope:%ld (mapped %ld) -> %ld",
	    is_assetsd_proc ? "assetsd" : "replayd", scope, mapped, r);
	return r;
}

static void
gl1449_pl_check_scope_handler(id self, SEL cmd, long scope, id handler)
{
	long mapped = (scope == 1) ? 2 : scope;

	dlog("gl1450[%s] PLPrivacy checkPhotosAccessAllowedWithScope:%ld -> mapped %ld",
	    is_assetsd_proc ? "assetsd" : "replayd", scope, mapped);
	if (old_pl_check_scope_handler != NULL) {
		((void (*)(id, SEL, long, id))(uintptr_t)old_pl_check_scope_handler)(self, cmd, mapped, handler);
	}
}

static long
gl1449_avexp_status(id self, SEL cmd)
{
	static int fail_logs;
	long st = old_avexp_status != NULL ?
	    ((long (*)(id, SEL))(uintptr_t)old_avexp_status)(self, cmd) : 0;

	if (st == 4 && __atomic_add_fetch(&fail_logs, 1, __ATOMIC_RELAXED) <= 8) {
		char pbuf[96];
		id preset = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("presetName"));
		id err = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("error"));

		dlog("gl1449 AVAssetExportSession FAILED preset=%s",
		    id_to_utf8(preset, pbuf, sizeof(pbuf)));
		log_error_deep("gl1449 AVAssetExportSession", err);
	}
	return st;
}

static void
gl1449_rp_export_photos(id self, SEL cmd, id url, id handler)
{
	log_url_file_probe("gl1449 RPPhotosUtility exportVideoToPhotosLibrary", url);
	if (old_rp_export_photos != NULL) {
		((void (*)(id, SEL, id, id))(uintptr_t)old_rp_export_photos)(self, cmd, url, handler);
	}
}

static void
gl1449_rp_show_alert_failed(id self, SEL cmd, id error)
{
	log_error_deep("gl1449 RPPhotosUtility showAlertFailedSaveToPhotosWithError", error);
	if (old_rp_show_alert_failed != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)old_rp_show_alert_failed)(self, cmd, error);
	}
}

static void
install_photos_hooks(void)
{
	Class cls;
	Method m;
	const char *types;

	if (__atomic_load_n(&ph_hooks_installed, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&pl_hooks_installed, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&avexp_hooks_installed, __ATOMIC_ACQUIRE)) {
		return;
	}
	pthread_mutex_lock(&photos_hooks_lock);
	if (!__atomic_load_n(&ph_hooks_installed, __ATOMIC_RELAXED)) {
		cls = objc_getClass("PHPhotoLibrary");
		if (cls != NULL) {
			m = class_getClassMethod(cls, sel_registerName("authorizationStatusForAccessLevel:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				old_ph_auth_status_level = method_setImplementation(m, (IMP)gl1449_ph_auth_status_level);
				dlog("hook: +[PHPhotoLibrary authorizationStatusForAccessLevel:] types=%s old=%p",
				    types != NULL ? types : "?", (void *)(uintptr_t)old_ph_auth_status_level);
			}
			m = class_getClassMethod(cls, sel_registerName("requestAuthorizationForAccessLevel:handler:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				old_ph_req_auth_level = method_setImplementation(m, (IMP)gl1449_ph_req_auth_level);
				dlog("hook: +[PHPhotoLibrary requestAuthorizationForAccessLevel:handler:] types=%s old=%p",
				    types != NULL ? types : "?", (void *)(uintptr_t)old_ph_req_auth_level);
			}
			__atomic_store_n(&ph_hooks_installed, true, __ATOMIC_RELEASE);
		}
	}
	if (!__atomic_load_n(&pl_hooks_installed, __ATOMIC_RELAXED)) {
		cls = objc_getClass("PLPrivacy");
		if (cls != NULL) {
			m = class_getInstanceMethod(cls, sel_registerName("photosAccessAllowedWithScope:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				old_pl_access_scope = method_setImplementation(m, (IMP)gl1449_pl_access_scope);
				dlog("hook: -[PLPrivacy photosAccessAllowedWithScope:] types=%s old=%p",
				    types != NULL ? types : "?", (void *)(uintptr_t)old_pl_access_scope);
			}
			m = class_getInstanceMethod(cls,
			    sel_registerName("photosAccessAllowedWithScope:auditToken:clientAuthorization:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				if (types != NULL && strstr(types, "[8I]") != NULL) {
					old_pl_access_scope_audit = method_setImplementation(m,
					    (IMP)gl1450_pl_access_scope_audit);
					dlog("hook[%s]: -[PLPrivacy photosAccessAllowedWithScope:auditToken:clientAuthorization:] types=%s old=%p",
					    is_assetsd_proc ? "assetsd" : "replayd", types,
					    (void *)(uintptr_t)old_pl_access_scope_audit);
				} else {
					dlog("hook[%s]: -[PLPrivacy photosAccessAllowedWithScope:auditToken:clientAuthorization:] skipped unexpected types=%s",
					    is_assetsd_proc ? "assetsd" : "replayd", types != NULL ? types : "?");
				}
			}
			m = class_getInstanceMethod(cls, sel_registerName("checkPhotosAccessAllowedWithScope:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				old_pl_check_scope = method_setImplementation(m, (IMP)gl1449_pl_check_scope);
				dlog("hook: -[PLPrivacy checkPhotosAccessAllowedWithScope:] types=%s old=%p",
				    types != NULL ? types : "?", (void *)(uintptr_t)old_pl_check_scope);
			}
			m = class_getInstanceMethod(cls, sel_registerName("checkPhotosAccessAllowedWithScope:handler:"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				old_pl_check_scope_handler = method_setImplementation(m, (IMP)gl1449_pl_check_scope_handler);
				dlog("hook: -[PLPrivacy checkPhotosAccessAllowedWithScope:handler:] types=%s old=%p",
				    types != NULL ? types : "?", (void *)(uintptr_t)old_pl_check_scope_handler);
			}
			__atomic_store_n(&pl_hooks_installed, true, __ATOMIC_RELEASE);
		}
	}
	if (!__atomic_load_n(&avexp_hooks_installed, __ATOMIC_RELAXED)) {
		cls = objc_getClass("AVAssetExportSession");
		if (cls != NULL) {
			m = class_getInstanceMethod(cls, sel_registerName("status"));
			if (m != NULL) {
				types = method_getTypeEncoding(m);
				old_avexp_status = method_setImplementation(m, (IMP)gl1449_avexp_status);
				dlog("hook: -[AVAssetExportSession status] types=%s old=%p",
				    types != NULL ? types : "?", (void *)(uintptr_t)old_avexp_status);
			}
			__atomic_store_n(&avexp_hooks_installed, true, __ATOMIC_RELEASE);
		}
	}
	pthread_mutex_unlock(&photos_hooks_lock);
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
	hook_method("RPScreenCaptureManagerIOS", "setCloneMirroringMode:contextIDs:", (IMP)diag_set_clone_mirroring,
	    &old_set_clone_mirroring);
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
	{
		Class rp_cls = objc_getClass("RPPhotosUtility");

		if (rp_cls != NULL) {
			Method m = class_getClassMethod(rp_cls,
			    sel_registerName("exportVideoToPhotosLibrary:completionHandler:"));

			if (m != NULL) {
				old_rp_export_photos = method_setImplementation(m, (IMP)gl1449_rp_export_photos);
				dlog("hook: +[RPPhotosUtility exportVideoToPhotosLibrary:completionHandler:] old=%p",
				    (void *)(uintptr_t)old_rp_export_photos);
			}
			m = class_getClassMethod(rp_cls, sel_registerName("showAlertFailedSaveToPhotosWithError:"));
			if (m != NULL) {
				old_rp_show_alert_failed = method_setImplementation(m, (IMP)gl1449_rp_show_alert_failed);
				dlog("hook: +[RPPhotosUtility showAlertFailedSaveToPhotosWithError:] old=%p",
				    (void *)(uintptr_t)old_rp_show_alert_failed);
			}
		}
	}
}

static void
assetsd_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	install_photos_hooks();
}

__attribute__((constructor)) static void
hakios_replay_diag_init(void)
{
	const char *name = getprogname();

	dlog("loaded into %s pid=%d uid=%d", name != NULL ? name : "?", (int)getpid(), (int)getuid());
	dlog("env OS_ACTIVITY_DT_MODE=%s OS_ACTIVITY_MODE=%s", getenv("OS_ACTIVITY_DT_MODE") != NULL ?
	    getenv("OS_ACTIVITY_DT_MODE") : "(unset)", getenv("OS_ACTIVITY_MODE") != NULL ?
	    getenv("OS_ACTIVITY_MODE") : "(unset)");
	if (name != NULL && strcmp(name, "assetsd") == 0) {
		is_assetsd_proc = true;
		__atomic_store_n(&ph_hooks_installed, true, __ATOMIC_RELEASE);
		__atomic_store_n(&avexp_hooks_installed, true, __ATOMIC_RELEASE);
		install_photos_hooks();
		_dyld_register_func_for_add_image(assetsd_image_added);
		return;
	}
	{
		os_log_t probe = os_log_create("hakios.diag", "oslog");

		os_log(probe, "hakios-oslog-probe from %s pid=%d", name != NULL ? name : "?", (int)getpid());
	}
	install_objc_hooks();
	install_bks_hooks();
	install_fig_hooks();
	register_hevc_encoder();
	dump_encoders();
	install_avf_hooks();
	install_photos_hooks();
	_dyld_register_func_for_add_image(avf_image_added);
}
/* diag_end_xudaz */
