/*
 * VideoToolbox hardware H.264 ('avc1') encoder backed by Exynos 9820 MFC (/dev/hakios-mfc).
 *
 * Private ABI verified against iOS 16.5 (20F66) VideoToolbox + VCPHEVC.videocodec:
 *   VTRegisterVideoEncoderWithInfo('avc1', info, create)
 *   create(codec, allocator, &object) -> CMDerivedObjectCreate(allocator, &vtable, VTVideoEncoderGetClassID(), &object)
 *   VTVideoEncoderClass (version 3):
 *     [1] beginSession(encoder, session, CMVideoDimensions, encoderSpec)
 *     [2] encodeFrame(encoder, frameRefCon, imageBuffer, CMTime pts, CMTime duration, frameProps)
 *     [3] completeFrames(encoder)
 *     [4] copySupportedPropertyDictionary(encoder, &dictOut)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "hakios.mfc.h"

static CFTypeID (*VTVideoEncoderGetClassID_)(void);
static void *(*VTVideoEncoderGetCMBaseObject_)(void *encoder);
static OSStatus (*VTEncoderSessionSetPixelBufferAttributes_)(void *session, CFDictionaryRef attributes);
static OSStatus (*VTEncoderSessionEmitEncodedFrame_)(void *session, void *frameRefCon, OSStatus status,
    uint32_t infoFlags, CMSampleBufferRef sampleBuffer);
static OSStatus (*VTRegisterVideoEncoderWithInfo_)(uint32_t codec, CFDictionaryRef info,
    OSStatus (*create)(uint32_t, CFAllocatorRef, void **));
static OSStatus (*CMDerivedObjectCreate_)(CFAllocatorRef allocator, const void *vtable, CFTypeID classID, void **out);
static void *(*CMBaseObjectGetDerivedStorage_)(void *object);
static const CFStringRef *kVTVideoEncoder_EncoderNameKey_;
static const CFStringRef *kVTVideoEncoder_CodecNameKey_;
static const CFStringRef *kVTVideoEncoder_IsHardwareAccelerated_;
static const CFStringRef *kVTVideoEncoder_Rating_;

#define ERR_COULD_NOT_FIND (-12908)     /* kVTCouldNotFindVideoEncoderErr */
#define ERR_FAILED         (-12902)     /* kVTParameterErr / generic encode error */
#define ENC_STREAM_ROOM    (4u << 20)

struct mfc_encoder {
	int fd;
	void *session;
	uint32_t width, height;
	uint32_t fps;
	uint32_t bitrate;
	uint32_t gop;
	uint32_t profile;               /* 0=Baseline, 1=Main, 2=High */
	uint32_t level;
	bool opened;
	uint32_t frame_num;
	CMVideoFormatDescriptionRef fmt;
	uint8_t *annexb_buf;
	size_t annexb_room;
	uint8_t *nv12_tmp;              /* fallback BGRA->NV12 buffer if needed */
	size_t nv12_tmp_room;
};

/* diag_start_xudaz */
static void
elog(const char *fmt, ...)
{
	static int cfd = -2;
	char buf[256];
	va_list ap;
	int n, m;

	if (cfd == -2) {
		int opened = open("/dev/console", O_WRONLY | O_NOCTTY);
		cfd = opened >= 0 ? opened : -1;
	}
	if (cfd < 0) {
		return;
	}
	n = snprintf(buf, sizeof(buf), "hakios-mfc-enc: ");
	va_start(ap, fmt);
	m = vsnprintf(buf + n, sizeof(buf) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	if (m > 0) {
		n += m;
	}
	if (n > (int)sizeof(buf) - 2) {
		n = (int)sizeof(buf) - 2;
	}
	buf[n++] = '\n';
	(void)write(cfd, buf, (size_t)n);
}
/* diag_end_xudaz */

static struct mfc_encoder *
enc_storage(void *encoder)
{
	return CMBaseObjectGetDerivedStorage_(VTVideoEncoderGetCMBaseObject_(encoder));
}

/* Locate the next Annex B start code (00 00 01 or 00 00 00 01) starting at or after pos. */
static size_t
find_start_code(const uint8_t *buf, size_t len, size_t pos, size_t *sc_len)
{
	for (size_t i = pos; i + 2 < len; i++) {
		if (buf[i] == 0 && buf[i + 1] == 0) {
			if (buf[i + 2] == 1) {
				*sc_len = 3;
				return i;
			}
			if (i + 3 < len && buf[i + 2] == 0 && buf[i + 3] == 1) {
				*sc_len = 4;
				return i;
			}
		}
	}
	*sc_len = 0;
	return len;
}

static OSStatus
make_format_desc_from_annexb(struct mfc_encoder *e, const uint8_t *hdr, size_t len)
{
	const uint8_t *sps = NULL, *pps = NULL;
	size_t sps_len = 0, pps_len = 0;
	size_t pos = 0, sc_len = 0;

	pos = find_start_code(hdr, len, 0, &sc_len);
	while (pos < len) {
		size_t nal_start = pos + sc_len;
		size_t next_sc_len = 0;
		size_t next = find_start_code(hdr, len, nal_start, &next_sc_len);
		size_t nal_len = next - nal_start;

		while (nal_len > 0 && hdr[nal_start + nal_len - 1] == 0) {
			nal_len--;
		}
		if (nal_len > 0) {
			uint8_t ntype = hdr[nal_start] & 0x1Fu;
			if (ntype == 7 && sps == NULL) {
				sps = hdr + nal_start;
				sps_len = nal_len;
			} else if (ntype == 8 && pps == NULL) {
				pps = hdr + nal_start;
				pps_len = nal_len;
			}
		}
		pos = next;
		sc_len = next_sc_len;
	}
	if (sps == NULL || pps == NULL) {
		/* diag_start_xudaz */
		elog("missing SPS/PPS in header (%zu bytes)", len);
		/* diag_end_xudaz */
		return ERR_FAILED;
	}
	const uint8_t *sets[2] = { sps, pps };
	const size_t sizes[2] = { sps_len, pps_len };
	OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, &e->fmt);
	/* diag_start_xudaz */
	if (st != noErr) {
		elog("CMVideoFormatDescriptionCreateFromH264ParameterSets -> %d (sps=%zu pps=%zu)",
		    (int)st, sps_len, pps_len);
	}
	/* diag_end_xudaz */
	return st;
}

static OSStatus
ensure_mfc_open(struct mfc_encoder *e)
{
	uint8_t hdr[512];
	struct hakios_mfc_enc_open o;

	if (e->opened) {
		return noErr;
	}
	memset(&o, 0, sizeof(o));
	o.codec = HAKIOS_MFC_H264;
	o.width = e->width;
	o.height = e->height;
	o.fps = e->fps != 0 ? e->fps : 60;
	o.bitrate = e->bitrate != 0 ? e->bitrate : 12000000;
	o.gop = e->gop != 0 ? e->gop : 60;
	o.profile = e->profile;
	o.level = e->level != 0 ? e->level : 51;
	o.header = (uint64_t)(uintptr_t)hdr;
	o.header_room = sizeof(hdr);

	if (ioctl(e->fd, HAKIOS_MFC_ENC_OPEN, &o) != 0) {
		/* diag_start_xudaz */
		elog("HAKIOS_MFC_ENC_OPEN failed errno=%d (%ux%u fps=%u br=%u)", errno, o.width, o.height, o.fps, o.bitrate);
		/* diag_end_xudaz */
		return ERR_FAILED;
	}
	OSStatus st = make_format_desc_from_annexb(e, hdr, o.header_bytes);
	if (st != noErr) {
		return st;
	}
	e->opened = true;
	/* diag_start_xudaz */
	elog("opened MFC H264 enc %ux%u fps=%u br=%u gop=%u hdr=%u", o.width, o.height, o.fps, o.bitrate, o.gop, o.header_bytes);
	/* diag_end_xudaz */
	return noErr;
}

static void
bgra_to_nv12(const uint8_t *bgra, size_t bgra_stride, uint32_t w, uint32_t h, uint8_t *y_dst, uint8_t *uv_dst, uint32_t nv_stride)
{
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *src = bgra + (size_t)y * bgra_stride;
		uint8_t *yd = y_dst + (size_t)y * nv_stride;
		for (uint32_t x = 0; x < w; x++) {
			int b = src[x * 4 + 0];
			int g = src[x * 4 + 1];
			int r = src[x * 4 + 2];
			int yy = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
			yd[x] = (uint8_t)(yy < 0 ? 0 : (yy > 255 ? 255 : yy));
		}
		if ((y & 1u) == 0 && (y + 1) < h) {
			uint8_t *uvd = uv_dst + (size_t)(y >> 1) * nv_stride;
			for (uint32_t x = 0; x + 1 < w; x += 2) {
				int b = src[x * 4 + 0];
				int g = src[x * 4 + 1];
				int r = src[x * 4 + 2];
				int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
				int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
				uvd[x] = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
				uvd[x + 1] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
			}
		}
	}
}

/* Convert Annex B access unit to AVCC (4-byte big-endian length prefix), skipping inline SPS/PPS. */
static uint8_t *
annexb_to_avcc(const uint8_t *in, size_t len, size_t *out_len, bool *is_idr)
{
	uint8_t *out = malloc(len + 64);
	size_t used = 0, pos = 0, sc_len = 0;

	if (out == NULL) {
		return NULL;
	}
	*is_idr = false;
	pos = find_start_code(in, len, 0, &sc_len);
	while (pos < len) {
		size_t nal_start = pos + sc_len;
		size_t next_sc_len = 0;
		size_t next = find_start_code(in, len, nal_start, &next_sc_len);
		size_t nal_len = next - nal_start;

		if (nal_len > 0) {
			uint8_t ntype = in[nal_start] & 0x1Fu;
			if (ntype == 5) {
				*is_idr = true;
			}
			if (ntype != 7 && ntype != 8) {
				out[used + 0] = (uint8_t)((nal_len >> 24) & 0xFFu);
				out[used + 1] = (uint8_t)((nal_len >> 16) & 0xFFu);
				out[used + 2] = (uint8_t)((nal_len >> 8) & 0xFFu);
				out[used + 3] = (uint8_t)(nal_len & 0xFFu);
				memcpy(out + used + 4, in + nal_start, nal_len);
				used += 4 + nal_len;
			}
		}
		pos = next;
		sc_len = next_sc_len;
	}
	*out_len = used;
	return out;
}

static OSStatus
begin_session(void *encoder, void *session, CMVideoDimensions dims, CFDictionaryRef spec)
{
	struct mfc_encoder *e = enc_storage(encoder);
	(void)spec;

	e->session = session;
	e->width = (uint32_t)dims.width;
	e->height = (uint32_t)dims.height;

	/* Request NV12 8-bit video range pixel buffers so VideoToolbox converts BGRA if needed */
	int32_t fmt = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
	int32_t w = dims.width, h = dims.height;
	CFNumberRef n_fmt = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmt);
	CFNumberRef n_w = CFNumberCreate(NULL, kCFNumberSInt32Type, &w);
	CFNumberRef n_h = CFNumberCreate(NULL, kCFNumberSInt32Type, &h);
	const void *keys[3] = { kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey };
	const void *vals[3] = { n_fmt, n_w, n_h };
	CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, vals, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);

	if (attrs != NULL) {
		(void)VTEncoderSessionSetPixelBufferAttributes_(session, attrs);
		CFRelease(attrs);
	}
	if (n_fmt != NULL) CFRelease(n_fmt);
	if (n_w != NULL) CFRelease(n_w);
	if (n_h != NULL) CFRelease(n_h);
	/* diag_start_xudaz */
	elog("begin_session %dx%d", dims.width, dims.height);
	/* diag_end_xudaz */
	return noErr;
}

static OSStatus
encode_frame(void *encoder, void *frameRefCon, CVPixelBufferRef imageBuffer, CMTime pts, CMTime duration,
    CFDictionaryRef frameProperties)
{
	struct mfc_encoder *e = enc_storage(encoder);
	struct hakios_mfc_enc_frame f;
	OSStatus st;

	if (imageBuffer == NULL) {
		return noErr;
	}
	if (!e->opened) {
		uint32_t bw = (uint32_t)CVPixelBufferGetWidth(imageBuffer);
		uint32_t bh = (uint32_t)CVPixelBufferGetHeight(imageBuffer);
		if (bw >= 64 && bh >= 64 && (bw < e->width || bh < e->height)) {
			e->width = bw;
			e->height = bh;
		}
	}
	st = ensure_mfc_open(e);
	if (st != noErr) {
		VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, st, 0, NULL);
		return st;
	}
	if (e->annexb_buf == NULL) {
		e->annexb_room = ENC_STREAM_ROOM;
		e->annexb_buf = malloc(e->annexb_room);
		if (e->annexb_buf == NULL) {
			VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, kVTAllocationFailedErr, 0, NULL);
			return kVTAllocationFailedErr;
		}
	}

	CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
	OSType pfmt = CVPixelBufferGetPixelFormatType(imageBuffer);
	const uint8_t *y_ptr = NULL, *uv_ptr = NULL;
	uint32_t y_stride = 0, uv_stride = 0;

	if (pfmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
	    pfmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
		y_ptr = CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
		uv_ptr = CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 1);
		y_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
		uv_stride = (uint32_t)CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1);
	} else if (pfmt == kCVPixelFormatType_32BGRA) {
		uint32_t nv_stride = (e->width + 15u) & ~15u;
		size_t need = (size_t)nv_stride * e->height * 3u / 2u + 4096u;
		if (e->nv12_tmp_room < need) {
			free(e->nv12_tmp);
			e->nv12_tmp = malloc(need);
			e->nv12_tmp_room = e->nv12_tmp != NULL ? need : 0;
		}
		if (e->nv12_tmp != NULL) {
			uint8_t *yb = e->nv12_tmp;
			uint8_t *uvb = e->nv12_tmp + (size_t)nv_stride * e->height;
			bgra_to_nv12(CVPixelBufferGetBaseAddress(imageBuffer), CVPixelBufferGetBytesPerRow(imageBuffer),
			    e->width, e->height, yb, uvb, nv_stride);
			y_ptr = yb;
			uv_ptr = uvb;
			y_stride = nv_stride;
			uv_stride = nv_stride;
		}
	}

	if (y_ptr == NULL || uv_ptr == NULL) {
		CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
		/* diag_start_xudaz */
		elog("unsupported pixel format 0x%08x", (unsigned)pfmt);
		/* diag_end_xudaz */
		VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, ERR_FAILED, 0, NULL);
		return ERR_FAILED;
	}

	bool force_idr = (e->frame_num == 0);
	if (frameProperties != NULL) {
		CFBooleanRef fk = CFDictionaryGetValue(frameProperties, kVTEncodeFrameOptionKey_ForceKeyFrame);
		if (fk != NULL && CFGetTypeID(fk) == CFBooleanGetTypeID() && CFBooleanGetValue(fk)) {
			force_idr = true;
		}
	}

	memset(&f, 0, sizeof(f));
	f.y = (uint64_t)(uintptr_t)y_ptr;
	f.uv = (uint64_t)(uintptr_t)uv_ptr;
	f.y_stride = y_stride;
	f.uv_stride = uv_stride;
	f.flags = force_idr ? HAKIOS_MFC_ENC_FORCE_IDR : 0;
	f.tag = e->frame_num;
	f.stream = (uint64_t)(uintptr_t)e->annexb_buf;
	f.stream_room = (uint32_t)e->annexb_room;

	int rc = ioctl(e->fd, HAKIOS_MFC_ENC_ENCODE, &f);
	CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);

	if (rc != 0) {
		/* diag_start_xudaz */
		elog("HAKIOS_MFC_ENC_ENCODE failed errno=%d frame=%u", errno, e->frame_num);
		/* diag_end_xudaz */
		VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, ERR_FAILED, 0, NULL);
		return ERR_FAILED;
	}

	size_t avcc_len = 0;
	bool is_idr = false;
	uint8_t *avcc = annexb_to_avcc(e->annexb_buf, f.stream_bytes, &avcc_len, &is_idr);
	if (avcc == NULL || avcc_len == 0) {
		free(avcc);
		VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, ERR_FAILED, 0, NULL);
		return ERR_FAILED;
	}
	if (f.slice_type == 1) {
		is_idr = true;
	}

	CMBlockBufferRef bbuf = NULL;
	st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, avcc, avcc_len, kCFAllocatorMalloc, NULL, 0,
	    avcc_len, 0, &bbuf);
	if (st != noErr) {
		free(avcc);
		VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, st, 0, NULL);
		return st;
	}

	CMSampleTimingInfo timing;
	timing.duration = duration;
	timing.presentationTimeStamp = pts;
	timing.decodeTimeStamp = pts;

	CMSampleBufferRef sbuf = NULL;
	st = CMSampleBufferCreateReady(kCFAllocatorDefault, bbuf, e->fmt, 1, 1, &timing, 1, &avcc_len, &sbuf);
	CFRelease(bbuf);
	if (st != noErr || sbuf == NULL) {
		VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, st != noErr ? st : ERR_FAILED, 0, NULL);
		return st != noErr ? st : ERR_FAILED;
	}

	CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sbuf, true);
	if (att != NULL && CFArrayGetCount(att) > 0) {
		CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0);
		CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, is_idr ? kCFBooleanFalse : kCFBooleanTrue);
		CFDictionarySetValue(dict, kCMSampleAttachmentKey_DependsOnOthers,
		    is_idr ? kCFBooleanFalse : kCFBooleanTrue);
	}

	/* diag_start_xudaz */
	if (e->frame_num == 0) {
		elog("first frame encoded OK: pfmt=0x%08x bytes=%zu slice=%u idr=%d",
		    (unsigned)pfmt, avcc_len, f.slice_type, (int)is_idr);
	}
	/* diag_end_xudaz */
	e->frame_num++;

	st = VTEncoderSessionEmitEncodedFrame_(e->session, frameRefCon, noErr, 0, sbuf);
	CFRelease(sbuf);
	return st;
}

static OSStatus
complete_frames(void *encoder)
{
	(void)encoder;
	return noErr;                   /* no B-frames, every frame is emitted synchronously */
}

static OSStatus
copy_supported(void *encoder, CFDictionaryRef *out)
{
	(void)encoder;
	if (out == NULL) {
		return noErr;
	}
	/* diag_start_xudaz */
	static int cs_cnt;
	if (__atomic_add_fetch(&cs_cnt, 1, __ATOMIC_RELAXED) <= 4) {
		elog("copy_supported called #%d", cs_cnt);
	}
	/* diag_end_xudaz */

	CFMutableDictionaryRef dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (dict == NULL) {
		return kVTAllocationFailedErr;
	}

	const void *rw_keys[1] = { kVTPropertyReadWriteStatusKey };
	const void *rw_vals[1] = { kVTPropertyReadWriteStatus_ReadWrite };
	CFDictionaryRef rw_desc = CFDictionaryCreate(kCFAllocatorDefault, rw_keys, rw_vals, 1,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	/* ProfileLevel supported value list */
	const void *profiles[] = {
		kVTProfileLevel_H264_Baseline_AutoLevel,
		kVTProfileLevel_H264_Baseline_3_0,
		kVTProfileLevel_H264_Baseline_3_1,
		kVTProfileLevel_H264_Baseline_3_2,
		kVTProfileLevel_H264_Baseline_4_0,
		kVTProfileLevel_H264_Baseline_4_1,
		kVTProfileLevel_H264_Baseline_4_2,
		kVTProfileLevel_H264_Baseline_5_0,
		kVTProfileLevel_H264_Baseline_5_1,
		kVTProfileLevel_H264_Baseline_5_2,
		kVTProfileLevel_H264_Main_AutoLevel,
		kVTProfileLevel_H264_Main_3_0,
		kVTProfileLevel_H264_Main_3_1,
		kVTProfileLevel_H264_Main_3_2,
		kVTProfileLevel_H264_Main_4_0,
		kVTProfileLevel_H264_Main_4_1,
		kVTProfileLevel_H264_Main_4_2,
		kVTProfileLevel_H264_Main_5_0,
		kVTProfileLevel_H264_Main_5_1,
		kVTProfileLevel_H264_Main_5_2,
		kVTProfileLevel_H264_High_AutoLevel,
		kVTProfileLevel_H264_High_3_0,
		kVTProfileLevel_H264_High_3_1,
		kVTProfileLevel_H264_High_3_2,
		kVTProfileLevel_H264_High_4_0,
		kVTProfileLevel_H264_High_4_1,
		kVTProfileLevel_H264_High_4_2,
		kVTProfileLevel_H264_High_5_0,
		kVTProfileLevel_H264_High_5_1,
		kVTProfileLevel_H264_High_5_2,
	};
	CFArrayRef prof_arr = CFArrayCreate(kCFAllocatorDefault, profiles,
	    (CFIndex)(sizeof(profiles) / sizeof(profiles[0])), &kCFTypeArrayCallBacks);
	if (prof_arr != NULL) {
		const void *pk[2] = { kVTPropertyReadWriteStatusKey, kVTPropertySupportedValueListKey };
		const void *pv[2] = { kVTPropertyReadWriteStatus_ReadWrite, prof_arr };
		CFDictionaryRef pdesc = CFDictionaryCreate(kCFAllocatorDefault, pk, pv, 2,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		if (pdesc != NULL) {
			CFDictionarySetValue(dict, kVTCompressionPropertyKey_ProfileLevel, pdesc);
			CFRelease(pdesc);
		}
		CFRelease(prof_arr);
	}

	const CFStringRef std_keys[] = {
		kVTCompressionPropertyKey_AverageBitRate,
		kVTCompressionPropertyKey_DataRateLimits,
		kVTCompressionPropertyKey_ExpectedFrameRate,
		kVTCompressionPropertyKey_MaxKeyFrameInterval,
		kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
		kVTCompressionPropertyKey_AllowFrameReordering,
		kVTCompressionPropertyKey_RealTime,
		kVTCompressionPropertyKey_H264EntropyMode,
		kVTCompressionPropertyKey_Quality,
		kVTCompressionPropertyKey_AllowTemporalCompression,
		kVTCompressionPropertyKey_MaxFrameDelayCount,
		kVTCompressionPropertyKey_MoreFramesBeforeStart,
		kVTCompressionPropertyKey_MoreFramesAfterEnd,
		kVTCompressionPropertyKey_ColorPrimaries,
		kVTCompressionPropertyKey_TransferFunction,
		kVTCompressionPropertyKey_YCbCrMatrix,
		kVTCompressionPropertyKey_PixelTransferProperties,
		kVTCompressionPropertyKey_CleanAperture,
		kVTCompressionPropertyKey_PixelAspectRatio,
		kVTCompressionPropertyKey_BaseLayerFrameRate,
		kVTCompressionPropertyKey_BaseLayerBitRateFraction,
		CFSTR("UsingHardwareAcceleratedVideoEncoder"),
	};
	if (rw_desc != NULL) {
		for (size_t i = 0; i < sizeof(std_keys) / sizeof(std_keys[0]); i++) {
			CFDictionarySetValue(dict, std_keys[i], rw_desc);
		}
		CFRelease(rw_desc);
	}

	*out = dict;
	return noErr;
}

static OSStatus
set_property(void *object, CFStringRef key, CFTypeRef value)
{
	struct mfc_encoder *e = CMBaseObjectGetDerivedStorage_(object);
	char kbuf[64];

	if (key == NULL || value == NULL || !CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8)) {
		return noErr;
	}
	/* diag_start_xudaz */
	static int sp_cnt;
	if (__atomic_add_fetch(&sp_cnt, 1, __ATOMIC_RELAXED) <= 16) {
		elog("set_property #%d key=%s", sp_cnt, kbuf);
	}
	/* diag_end_xudaz */
	if (strcmp(kbuf, "AverageBitRate") == 0 && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int64_t v = 0;
		if (CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &v) && v > 0) {
			e->bitrate = (uint32_t)v;
		}
	} else if (strcmp(kbuf, "ExpectedFrameRate") == 0 && CFGetTypeID(value) == CFNumberGetTypeID()) {
		double v = 0;
		if (CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &v) && v >= 1.0) {
			e->fps = (uint32_t)(v + 0.5);
		}
	} else if (strcmp(kbuf, "MaxKeyFrameInterval") == 0 && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int32_t v = 0;
		if (CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &v) && v > 0) {
			e->gop = (uint32_t)v;
		}
	} else if (strcmp(kbuf, "ProfileLevel") == 0 && CFGetTypeID(value) == CFStringGetTypeID()) {
		char pbuf[64];
		if (CFStringGetCString((CFStringRef)value, pbuf, sizeof(pbuf), kCFStringEncodingUTF8)) {
			if (strstr(pbuf, "Baseline") != NULL) {
				e->profile = 0;
			} else if (strstr(pbuf, "Main") != NULL) {
				e->profile = 1;
			} else {
				e->profile = 2;
			}
		}
	}
	return noErr;
}

static OSStatus
copy_property(void *object, CFStringRef key, CFAllocatorRef allocator, void *valueOut)
{
	struct mfc_encoder *e = CMBaseObjectGetDerivedStorage_(object);
	char kbuf[64];
	(void)allocator;

	if (key == NULL || valueOut == NULL || !CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8)) {
		return kVTPropertyNotSupportedErr;
	}
	if (strcmp(kbuf, "UsingHardwareAcceleratedVideoEncoder") == 0) {
		*(CFTypeRef *)valueOut = CFRetain(kCFBooleanTrue);
		return noErr;
	}
	if (strcmp(kbuf, "AllowFrameReordering") == 0) {
		*(CFTypeRef *)valueOut = CFRetain(kCFBooleanFalse);
		return noErr;
	}
	if (strcmp(kbuf, "ProfileLevel") == 0) {
		CFStringRef p = e->profile == 0 ? kVTProfileLevel_H264_Baseline_AutoLevel :
		    (e->profile == 1 ? kVTProfileLevel_H264_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
		*(CFTypeRef *)valueOut = CFRetain(p);
		return noErr;
	}
	return kVTPropertyNotSupportedErr;
}

static void
invalidate(void *object)
{
	struct mfc_encoder *e = CMBaseObjectGetDerivedStorage_(object);

	if (e->fd >= 0) {
		close(e->fd);
		e->fd = -1;
	}
	e->opened = false;
}

static void
finalize(void *object)
{
	struct mfc_encoder *e = CMBaseObjectGetDerivedStorage_(object);

	if (e->fd >= 0) {
		close(e->fd);
		e->fd = -1;
	}
	if (e->fmt != NULL) {
		CFRelease(e->fmt);
		e->fmt = NULL;
	}
	free(e->annexb_buf);
	free(e->nv12_tmp);
}

static const struct {
	uint64_t version;
	size_t storage;
	void *equal;
	void (*invalidate)(void *);
	void (*finalize)(void *);
	void *copy_description;
	OSStatus (*copy_property)(void *, CFStringRef, CFAllocatorRef, void *);
	OSStatus (*set_property)(void *, CFStringRef, CFTypeRef);
	void *barrier, *protocol;
} base_class = {
	1, sizeof(struct mfc_encoder), NULL, invalidate, finalize, NULL, copy_property, set_property, NULL, NULL
};

static const struct {
	uint64_t version;
	OSStatus (*begin_session)(void *, void *, CMVideoDimensions, CFDictionaryRef);
	OSStatus (*encode_frame)(void *, void *, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef);
	OSStatus (*complete_frames)(void *);
	OSStatus (*copy_supported)(void *, CFDictionaryRef *);
	void *reserved[15];
} encoder_class = {
	3, begin_session, encode_frame, complete_frames, copy_supported, { NULL }
};

static const struct {
	void *zero;
	const void *base, *derived;
} vtable = { NULL, &base_class, &encoder_class };

static OSStatus
create_instance(uint32_t codec, CFAllocatorRef allocator, void **out)
{
	int fd;
	void *object = NULL;
	OSStatus st;

	/* diag_start_xudaz */
	elog("create_instance codec=0x%08x", (unsigned)codec);
	/* diag_end_xudaz */
	if (codec != 'avc1') {
		return ERR_COULD_NOT_FIND;
	}
	fd = open("/dev/hakios-mfc", O_RDWR);
	if (fd < 0) {
		/* diag_start_xudaz */
		elog("open /dev/hakios-mfc failed errno=%d", errno);
		/* diag_end_xudaz */
		return ERR_COULD_NOT_FIND;
	}
	st = CMDerivedObjectCreate_(allocator, &vtable, VTVideoEncoderGetClassID_(), &object);
	if (st != noErr) {
		/* diag_start_xudaz */
		elog("CMDerivedObjectCreate failed st=%d", (int)st);
		/* diag_end_xudaz */
		close(fd);
		return st;
	}
	struct mfc_encoder *e = CMBaseObjectGetDerivedStorage_(object);
	memset(e, 0, sizeof(*e));
	e->fd = fd;
	e->profile = 2; /* High */
	e->level = 51;
	*out = object;
	return noErr;
}

void
hakios_mfc_encoder_register(void)
{
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_NOW | RTLD_GLOBAL);

	if (access("/dev/hakios-mfc", F_OK) != 0 || vt == NULL || cm == NULL) {
		return;
	}
#define LOOK(from, name) (name##_ = dlsym(from, #name))
	if (!LOOK(vt, VTVideoEncoderGetClassID) || !LOOK(vt, VTVideoEncoderGetCMBaseObject) ||
	    !LOOK(vt, VTEncoderSessionSetPixelBufferAttributes) || !LOOK(vt, VTEncoderSessionEmitEncodedFrame) ||
	    !LOOK(vt, VTRegisterVideoEncoderWithInfo) || !LOOK(cm, CMDerivedObjectCreate) ||
	    !LOOK(cm, CMBaseObjectGetDerivedStorage) || !LOOK(vt, kVTVideoEncoder_EncoderNameKey) ||
	    !LOOK(vt, kVTVideoEncoder_CodecNameKey) || !LOOK(vt, kVTVideoEncoder_IsHardwareAccelerated) ||
	    !LOOK(vt, kVTVideoEncoder_Rating)) {
		/* diag_start_xudaz */
		elog("missing VT symbols");
		/* diag_end_xudaz */
		return;
	}
#undef LOOK
	int32_t rating_val = 100;
	CFNumberRef rating_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating_val);
	const void *keys[5] = {
		CFSTR("CMClassImplementationID"),
		*kVTVideoEncoder_EncoderNameKey_,
		*kVTVideoEncoder_CodecNameKey_,
		*kVTVideoEncoder_IsHardwareAccelerated_,
		*kVTVideoEncoder_Rating_,
	};
	const void *vals[5] = {
		CFSTR("com.apple.videotoolbox.videoencoder.avc.hakios.mfc"),
		CFSTR("H.264 (Exynos MFC)"),
		CFSTR("H.264"),
		kCFBooleanTrue,
		rating_num,
	};
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, vals, 5, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	if (rating_num != NULL) {
		CFRelease(rating_num);
	}
	if (info == NULL) {
		return;
	}
	OSStatus st = VTRegisterVideoEncoderWithInfo_('avc1', info, create_instance);
	CFRelease(info);
	/* diag_start_xudaz */
	elog("VTRegisterVideoEncoderWithInfo avc1 (Exynos MFC) -> %d", (int)st);
	/* diag_end_xudaz */
}
