/*
 * The device object of a Metal driver for this port, as a real library.
 *
 * What Metal demands of a plugin's device class was measured rather than guessed
 * (docs/metal.md section 10): `MTLAddDevice` (0x181a1875c) wants an object that comes back
 * non-nil from -initWithAcceleratorPort:, conforms to MTLDevice and MTLDeviceSPI -- both
 * asserted, both fatal -- and answers -featureProfile, -maxBufferLength and
 * -supportsVertexAmplificationCount:. Four methods. Everything else in the registration
 * path, including the 64-field limits table and the 42 feature queries, _MTLDevice fills
 * in itself once -featureProfile answers.
 *
 * Three decisions in how this is written, each for a measured reason:
 *
 *   - The class is declared in SOURCE, not built with objc_allocateClassPair as the probes
 *     did. That needs the private class symbol at link time, and it is bindable: IOGPU
 *     itself imports `_OBJC_CLASS_$__MTLDevice` together with its metaclass. Only the name
 *     is declared here -- nothing about Apple's 36 ivars or their offsets, which belong to
 *     Metal 306.6.4 and are nowhere written down. Our own ivars are placed by the runtime
 *     after Apple's, which is what the non-fragile ABI is for.
 *   - `<MTLDeviceSPI>` is declared at RUNTIME, with class_addProtocol. The protocol is
 *     private and requires 337 instance methods; writing that declaration out would mean
 *     copying 337 signatures we do not implement, and the only thing the two assertions in
 *     MTLAddDevice read is conformsToProtocol:. One call says the same thing truthfully.
 *     MTLDeviceSPI adopts MTLDevice, so one declaration satisfies both.
 *   - -initWithAcceleratorPort: opens this port's OWN gpu service, `HakiosGPU`, the way
 *     Mesa's shim does (tools/mesa/hakios-drm/hakios.drm.c: IOServiceOpen with type 0,
 *     then msm-shaped requests through IOConnectCallStructMethod). That is the road the
 *     resource layer will take, and it already carries Mesa's own dispatches today. The
 *     IOGPU road was measured shut: IOServiceOpen on our IOAcceleratorES service with
 *     Apple's type 1 answers kIOReturnUnsupported.
 *
 * The first resource is here too. A Metal buffer on this port is a GEM allocation of the
 * kernel's own gpu driver, made and mapped exactly the way Mesa's shim makes and maps one
 * (tools/mesa/hakios-drm/hakios.drm.c): kMsmGemNew (0x42) for the memory, MSM_INFO_GET_IOVA
 * through kMsmGemInfo (0x43) for the address the GPU sees, IOConnectMapMemory64 for the
 * address the processor sees, kDrmGemClose (0x09) to give it back. The kernel makes that
 * memory write-combined, with no cache of this processor between the program and what the
 * GPU reads, which is also why -didModifyRange: has nothing to do.
 *
 * Metal.framework has no `_MTLBuffer` to inherit -- only `_MTLResource`, a thin base over
 * `_MTLObjectWithLabel` -- so the buffer class is ours, as it is in Apple's own drivers
 * (`IOGPUMetalBuffer`, `AGXA11FamilyBuffer`).
 *
 * The compute path is here too, and it is where subsystem (1) finally carries something.
 * Metal hands a driver one function's LLVM module through -[_MTLFunction bitcodeData], and
 * those bytes were checked against our own AIR reader over all eleven functions of
 * AV1SW.metallib -- same lengths, same checksums (docs/metal.md 10.12). The front end that
 * reads them lives in Mesa, so the compiling and the dispatching are asked of
 * /redwood/lib/libhakiosair.dylib through the contract in tools/mesa/air/air_metal.h.
 *
 * That library is loaded with dlopen rather than linked, for a measured reason: the device
 * object must exist even when there is no GPU. The port starts the Adreno only with the
 * boot argument gpu=1, and a device that refuses to be created at all would take Metal's
 * whole discovery down with it; a device that answers its name and its limits and refuses
 * to make a pipeline is the truthful object in that case.
 *
 * Ordering is Metal's, not Gallium's: an encoder RECORDS its dispatches and the command
 * buffer runs them when it is committed. Dispatching as they are encoded would be less
 * code and would quietly reorder work an application committed in a particular order.
 *
 * Depth and stencil are here, and what that amounts to is four things: a texture of a depth
 * pixel format, an MTLDepthStencilState over the private _MTLDepthStencilState (whose SPI
 * has four methods Apple leaves answering NO, overridden here with the truth about the
 * descriptor), the render pass descriptor's depth and stencil attachments, and the
 * depth-range half of -setViewport:, which is the only thing in Metal that moves this
 * driver's quad in z at all.
 *
 * ARGUMENT BUFFERS are here, and what they are here is a RECORDER: Metal's encoder writes
 * 8-byte handles into a buffer and those are an Apple GPU's descriptors, so this driver
 * records (resource, Metal id) against (destination buffer, destination offset) instead
 * and the draw binds every member the pipeline's shaders declare. The buffer's contents
 * are never read, and an argument buffer the application did not fill through an encoder
 * is refused BY NAME (docs/air.md 8.2, and the MTLArgumentEncoder implementation at the
 * end of this file).
 *
 * BUFFER OFFSETS are honoured, which they were not: Metal's own `offset:` is recorded at
 * the encoder and judged at the draw, where the pipeline says whether an index is a
 * stream, a set or a buffer argument. A `constant` one is served at any offset -- the
 * compiler library uploads the block when the GPU cannot fetch from that offset -- and a
 * `device` one the GPU cannot fetch from is refused by name, because the shader may write
 * it and a copy would lose the writes.
 *
 * What is NOT here, and is not pretended: heaps, blit encoders, multisample
 * resolve, and the rectangle half of a viewport -- the rest of docs/metal.md 10.8.
 *
 * Every line this file writes carries the PROCESS it was written by
 * (`hakiosmetal[progname pid]:`, see rw_print): a driver is a library, four or five
 * Metal clients are alive in one boot of this port, and a refusal nobody can attribute
 * is half a refusal.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>          /* for MTLSize and the public enumerations, nothing private */
#import <objc/message.h>
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "hakios.drawable.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include "scion_bootline.h"
#include "hakios_boot_gate.h"
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <sys/ucontext.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#endif

/* (gl1108) Options from the environment, read once: the draw path checked a dozen of
 * them for every draw, and getenv() walks the whole environment each time. */
#define RWA_ENV(name) ({ static int cached_ = -1; if (cached_ < 0) cached_ = getenv(name) != NULL; cached_; })

/* The contract with Mesa's side, copied here rather than included: this file is built by
 * userland/build.sh, which knows nothing of Mesa's tree, and the declarations are few.
 * tools/mesa/air/air_metal.h is the original and explains each call. */
struct rwa_device;
struct rwa_buffer;
struct rwa_texture;
struct rwa_sampler;
struct rwa_compute;
struct rwa_compute_info {
	unsigned max_threads_per_group, thread_execution_width, static_shared_bytes;
	unsigned buffers, textures, samplers;
	/* which of those buffer indices are ARGUMENT BUFFERS, one bit each: Metal has one
	 * buffer table and an index in it is either a set or an argument. Appended, so
	 * every field above keeps the offset this file already reads -- and this file and
	 * the library still have to be rebuilt together. */
	unsigned argbuf_mask;
};
struct rwa_texture_shape {
	unsigned pixel_format, type, width, height, depth;
	unsigned array_length, mip_levels, sample_count, usage;
};
/* (gl1421) mirror of air_metal.h's rwa_texture_view_info: what a view addresses on the root */
struct rwa_texture_view_info {
	unsigned type;
	unsigned width, height;
	unsigned level;
	unsigned slice;
	unsigned pixel_format;
};
struct rwa_sampler_state {
	unsigned address[3];
	unsigned min_filter, mag_filter, mip_filter, compare_function, max_anisotropy;
	unsigned normalized_coordinates;
	float lod_min, lod_max;
};
struct rwa_bindings {
	struct rwa_buffer *const *buffers;
	unsigned buffer_count;
	struct rwa_texture *const *textures;
	unsigned texture_count;
	struct rwa_sampler *const *samplers;
	unsigned sampler_count;
};
/* ARGUMENT BUFFERS. There is no argument buffer to write on this driver: the frontend
 * resolves every member of a set to a binding while translating, and Metal's 8-byte
 * handles are an Apple GPU's descriptors, which a Gallium driver cannot read. So
 * MTLArgumentEncoder RECORDS (resource, Metal id) against (destination buffer,
 * destination offset) and the draw binds what it finds -- air_metal.h carries the whole
 * of why, including why an argument buffer nobody encoded has to be refused by name. */
#define RWA_MAX_ARGBUF_MEMBERS 64
enum rwa_argbuf_kind {
	RWA_ARGBUF_BUFFER = 0,
	RWA_ARGBUF_TEXTURE = 1,
	RWA_ARGBUF_SAMPLER = 2,
};
struct rwa_argbuf_member {
	unsigned id;             /* Metal's [[id(n)]], which the application names */
	unsigned kind;           /* enum rwa_argbuf_kind */
	unsigned index;          /* the flat index the frontend allocated */
	unsigned write;
	char name[48];
};
struct rwa_argbuf_layout {
	unsigned metal_index;    /* the [[buffer(n)]] the set is bound at */
	unsigned encoded_length; /* 8 bytes per member the set declares: Apple's own number */
	unsigned alignment;
	unsigned member_count;
	struct rwa_argbuf_member members[RWA_MAX_ARGBUF_MEMBERS];
};
/* Metal's buffer table for one stage: what is bound at each index AND AT WHAT OFFSET,
 * which `rwa_bindings.buffers` has no room for. One array for both of the things an
 * offset means, because Metal has one -setFragmentBuffer:offset:atIndex: behind both: for
 * an argument buffer it is WHICH ENCODING in that buffer to read, and for a buffer
 * argument it is which block of it the shader's pointer starts at. The library serves a
 * `constant` one at any offset (uploading when the GPU cannot fetch from it) and refuses
 * a `device` one the GPU cannot fetch from, by name -- air_metal.h says why. */
struct rwa_buffer_bind {
	struct rwa_buffer *buffer;   /* what the application bound at this Metal index */
	size_t offset;               /* Metal's own `offset:` */
};
struct rwa_render;
struct rwa_depth_stencil;
/* MTLVertexDescriptor's two arrays, indexed by Metal's own indices: attributes[n] by the
 * shader's [[attribute(n)]] and layouts[k] by the buffer index an attribute names. A
 * format of MTLVertexFormatInvalid (0) is "not configured", which is what a fresh
 * MTLVertexDescriptor holds everywhere, so a zeroed shape carries no layout at all. */
#define RWA_MAX_VERTEX_ATTRIBUTES 31
#define RWA_MAX_VERTEX_BUFFERS    31
struct rwa_vertex_attribute {
	unsigned format, offset, buffer_index;
};
struct rwa_vertex_layout {
	unsigned stride, step_function, step_rate;
};
/* MTLRenderPipelineColorAttachmentDescriptor's blend half, per colour attachment, as
 * Metal's own numbers: the library maps MTLBlendFactor, MTLBlendOperation and
 * MTLColorWriteMask by table and refuses what it cannot serve by name. `write_mask` is
 * MTLColorWriteMask, whose bits run the OTHER WAY from Gallium's colormask (Metal's Red is
 * 1 << 3) -- which is the library's business and not this driver's: this passes the number
 * Metal gave it and reverses nothing. */
struct rwa_color_blend {
	unsigned blending_enabled;
	unsigned rgb_blend_operation, alpha_blend_operation;
	unsigned source_rgb_blend_factor, destination_rgb_blend_factor;
	unsigned source_alpha_blend_factor, destination_alpha_blend_factor;
	unsigned write_mask;
};
struct rwa_render_shape {
	unsigned color_format[8];
	unsigned color_count;
	unsigned depth_format;
	unsigned stencil_format;
	unsigned sample_count;
	struct rwa_vertex_attribute vertex_attribute[RWA_MAX_VERTEX_ATTRIBUTES];
	struct rwa_vertex_layout vertex_layout[RWA_MAX_VERTEX_BUFFERS];
	/* APPENDED, 260 bytes at the END: every field above keeps the offset this driver
	 * already writes. A field inserted in the MIDDLE of a struct shared with the library
	 * has cost this port twice -- a primitive type that arrived as 1871292816, and
	 * struct air_resource growing by eight bytes so that every resource after the first
	 * was read eight bytes early. `color_blend_count` of 0 means this shape carries NO
	 * blend state, which is blending off and all four channels written; a zeroed entry
	 * cannot stand in for that, because MTLColorWriteMaskNone is 0 and Metal's default
	 * writeMask is All. */
	struct rwa_color_blend color_blend[8];
	unsigned color_blend_count;
	/* (hakios, metal 278) APPENDED: see air_metal.h's rwa_render_shape */
	unsigned fwidth_analytic;
};
struct rwa_render_info {
	unsigned vertex_buffers, fragment_buffers, fragment_textures, fragment_samplers;
	unsigned generated_vertex_stage;
	unsigned fragment_writes_depth;
	/* what the vertex descriptor became: how many elements were built, the Metal
	 * attribute index of each (in driver_location order, which is the shader's and not
	 * Metal's), how many stream slots a draw must cover and which of them are fetched
	 * from. The mask is what splits Metal's one buffer table at the draw. */
	unsigned vertex_attribute_count;
	unsigned vertex_attribute_index[16];
	unsigned vertex_streams;
	unsigned vertex_stream_mask;
	/* and which buffer indices of each stage are argument buffers. Metal's one table per
	 * stage now holds three things -- a vertex stream, a buffer argument and a set --
	 * and only the shader and the vertex descriptor together say which an index is. */
	unsigned vertex_argbuf_mask;
	unsigned fragment_argbuf_mask;
	/* and what the blend state became: one bit per attachment that ends up blending, and
	 * four bits per attachment of colour write mask in GALLIUM's order (R 0x1 .. A 0x8),
	 * which is MTLColorWriteMask's reversed. Printed rather than trusted: for any mask
	 * but All, None, green|blue and red|alpha these four bits MUST differ from the
	 * writeMask this driver passed, so a log line where they agree is a log line saying
	 * the bits were never reversed. Filled in BY the library, so this struct must not be
	 * shorter than the library's. */
	unsigned blend_enabled_mask;
	unsigned color_write_masks;
};
struct rwa_vertex_stream {
	struct rwa_buffer *buffer;
	size_t offset;
};
struct rwa_stencil_face {
	unsigned compare_function;
	unsigned stencil_fail_operation;
	unsigned depth_fail_operation;
	unsigned depth_stencil_pass_operation;
	unsigned read_mask, write_mask;
};
struct rwa_depth_stencil_state {
	unsigned depth_compare_function;
	unsigned depth_write_enabled;
	struct rwa_stencil_face front, back;
};
struct rwa_draw {
	struct rwa_texture *const *color;
	unsigned color_count;
	const float *clear_color;
	struct rwa_texture *depth;
	const float *clear_depth;
	const unsigned *clear_stencil;
	const struct rwa_depth_stencil *depth_stencil;
	unsigned stencil_reference[2];
	const float *depth_range;
	struct rwa_bindings vertex;
	struct rwa_bindings fragment;
	unsigned primitive;
	unsigned vertex_start, vertex_count;
	/* the indexed forms: -drawIndexedPrimitives: and its instanced ones. Appended, as
	 * air_metal.h says, so that every field above keeps the offset this driver already
	 * reads -- but the library and this file still have to be rebuilt together, and
	 * `vertex_count` is the INDEX count for an indexed draw (there is deliberately no
	 * second count field for the two to disagree in). */
	struct rwa_buffer *index_buffer;
	unsigned index_type;
	size_t index_buffer_offset;
	int base_vertex;
	unsigned instance_count;
	unsigned base_instance;
	/* the vertex streams: -setVertexBuffer:offset:atIndex:, indexed by that index, and
	 * a second array beside `vertex.buffers` because a stream carries an OFFSET and is
	 * checked against the layout rather than against the shader's [[buffer(n)]]. Both
	 * come off the one table Metal has, and the pipeline's vertex_stream_mask says
	 * which index belongs to which side. */
	const struct rwa_vertex_stream *vertex_streams;
	unsigned vertex_stream_count;
	/* Metal's buffer table for each stage: the offsets `vertex.buffers` and
	 * `fragment.buffers` have nowhere to put -- an argument buffer's encoding offset
	 * and a buffer argument's own offset alike. APPENDED rather than put inside
	 * rwa_bindings, which is embedded by value above: a field added there would move
	 * `primitive` and every index field after it, which is how a primitive type once
	 * arrived as 1871292816. */
	const struct rwa_buffer_bind *vertex_buffer_table;
	unsigned vertex_buffer_table_count;
	const struct rwa_buffer_bind *fragment_buffer_table;
	unsigned fragment_buffer_table_count;
	/* (hakios) MTLScissorRect as x, y, width, height, or NULL for the whole attachment. */
	const int32_t *scissor;
	/* (gl1261) Metal's blend colour, -setBlendColorRed:green:blue:alpha:; four floats or
	 * NULL for the default (0, 0, 0, 0). Appended after scissor, as air_metal.h has it. */
	const float *blend_color;
	/* (gl1406) MTLScissorRect-like encoder state carried into the draw: -setCullMode:
	 * (MTLCullModeNone=0/Front=1/Back=2) and -setFrontFacingWinding: (1 for
	 * CounterClockwise); appended, as air_metal.h has them. */
	unsigned cull_mode;
	int front_ccw;
	/* (gl1421) subresource views of the attachments/sampled textures, appended as
	 * air_metal.h has them; a zeroed entry means the root texture's own shape. */
	const struct rwa_texture_view_info *color_views;
	const struct rwa_texture_view_info *depth_view;
	const struct rwa_texture_view_info *fragment_texture_views;
	const struct rwa_texture_view_info *vertex_texture_views;
};

/*
 * The library's MTLVertexFormat table, checked against Apple's own header HERE, where the
 * SDK is in hand: tools/mesa/air/air_metal.c carries those numbers as literals (it has no
 * Metal headers to read them from), this file is compiled against
 * iPhoneOS16.5.sdk/System/Library/Frameworks/Metal.framework/Headers/MTLVertexDescriptor.h,
 * and a disagreement between the two would be a vertex fetched in the wrong format rather
 * than anything that fails. So it is a build failure of this driver instead.
 *
 * Nothing in this file switches on these names; they are asserted and otherwise the
 * numbers pass through as the application gave them, exactly as MTLPixelFormat does.
 */
_Static_assert((int)MTLVertexFormatInvalid == 0 && (int)MTLVertexFormatUChar2 == 1 &&
		   (int)MTLVertexFormatChar2 == 4 &&
		   (int)MTLVertexFormatUChar2Normalized == 7 &&
		   (int)MTLVertexFormatChar2Normalized == 10,
	       "MTLVertexFormat's 8-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUShort2 == 13 && (int)MTLVertexFormatShort2 == 16 &&
		   (int)MTLVertexFormatUShort2Normalized == 19 &&
		   (int)MTLVertexFormatShort2Normalized == 22 &&
		   (int)MTLVertexFormatHalf2 == 25,
	       "MTLVertexFormat's 16-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatFloat == 28 && (int)MTLVertexFormatFloat4 == 31 &&
		   (int)MTLVertexFormatInt == 32 && (int)MTLVertexFormatUInt == 36 &&
		   (int)MTLVertexFormatInt1010102Normalized == 40 &&
		   (int)MTLVertexFormatUInt1010102Normalized == 41 &&
		   (int)MTLVertexFormatUChar4Normalized_BGRA == 42,
	       "MTLVertexFormat's 32-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUChar == 45 && (int)MTLVertexFormatChar == 46 &&
		   (int)MTLVertexFormatUCharNormalized == 47 &&
		   (int)MTLVertexFormatCharNormalized == 48 &&
		   (int)MTLVertexFormatUShort == 49 && (int)MTLVertexFormatShort == 50 &&
		   (int)MTLVertexFormatUShortNormalized == 51 &&
		   (int)MTLVertexFormatShortNormalized == 52 &&
		   (int)MTLVertexFormatHalf == 53,
	       "MTLVertexFormat's one-component forms are not where air_metal.c's table "
	       "has them");
_Static_assert((int)MTLVertexStepFunctionConstant == 0 &&
		   (int)MTLVertexStepFunctionPerVertex == 1 &&
		   (int)MTLVertexStepFunctionPerInstance == 2 &&
		   (int)MTLVertexStepFunctionPerPatch == 3 &&
		   (int)MTLVertexStepFunctionPerPatchControlPoint == 4,
	       "MTLVertexStepFunction is not what air_metal.c's refusals name");

/*
 * THE BLEND ENUMERATIONS, asserted for the same reason and with more riding on it: the
 * compiler library maps all three BY TABLE, and if Apple's numbering were not what those
 * tables assume the result would be a composite with the wrong arithmetic in it rather
 * than anything that fails. MTLBlendFactor and pipe_blendfactor agree on only two of
 * nineteen values, so there is no cast to fall back on and no accident that would be
 * harmless.
 *
 * This is one of the two independent sources for the numbering, and it is the one that
 * can be made into a BUILD FAILURE: the SDK header compiled against here is
 * iPhoneOS16.5.sdk's own MTLRenderPipeline.h, the release this driver runs on.
 *
 * MTLColorWriteMask is the one to look at twice. Its bits run from Alpha at 1 << 0 up to
 * Red at 1 << 3, which is the OPPOSITE ORDER from Gallium's colormask, where red is 0x1.
 * Four of the sixteen masks are palindromes and survive the confusion -- None, All,
 * green|blue and red|alpha -- so a driver that got this backwards would still pass any
 * test built out of "write everything" and "write nothing".
 */
_Static_assert((int)MTLBlendFactorZero == 0 && (int)MTLBlendFactorOne == 1 &&
		   (int)MTLBlendFactorSourceColor == 2 &&
		   (int)MTLBlendFactorOneMinusSourceColor == 3 &&
		   (int)MTLBlendFactorSourceAlpha == 4 &&
		   (int)MTLBlendFactorOneMinusSourceAlpha == 5 &&
		   (int)MTLBlendFactorDestinationColor == 6 &&
		   (int)MTLBlendFactorOneMinusDestinationColor == 7 &&
		   (int)MTLBlendFactorDestinationAlpha == 8 &&
		   (int)MTLBlendFactorOneMinusDestinationAlpha == 9 &&
		   (int)MTLBlendFactorSourceAlphaSaturated == 10,
	       "MTLBlendFactor's served values are not where air_metal.c's table has them");
_Static_assert((int)MTLBlendFactorBlendColor == 11 &&
		   (int)MTLBlendFactorOneMinusBlendColor == 12 &&
		   (int)MTLBlendFactorBlendAlpha == 13 &&
		   (int)MTLBlendFactorOneMinusBlendAlpha == 14 &&
		   (int)MTLBlendFactorSource1Color == 15 &&
		   (int)MTLBlendFactorOneMinusSource1Color == 16 &&
		   (int)MTLBlendFactorSource1Alpha == 17 &&
		   (int)MTLBlendFactorOneMinusSource1Alpha == 18,
	       "MTLBlendFactor's refused values are not where air_metal.c's refusals name "
	       "them, so a refusal would name the wrong factor");
_Static_assert((int)MTLBlendOperationAdd == 0 && (int)MTLBlendOperationSubtract == 1 &&
		   (int)MTLBlendOperationReverseSubtract == 2 &&
		   (int)MTLBlendOperationMin == 3 && (int)MTLBlendOperationMax == 4,
	       "MTLBlendOperation is not the identity air_metal.c's table states it is");
_Static_assert((int)MTLColorWriteMaskNone == 0 && (int)MTLColorWriteMaskAlpha == 1 &&
		   (int)MTLColorWriteMaskBlue == 2 && (int)MTLColorWriteMaskGreen == 4 &&
		   (int)MTLColorWriteMaskRed == 8 && (int)MTLColorWriteMaskAll == 0xf,
	       "MTLColorWriteMask's bits are not the reverse of Gallium's colormask, which "
	       "is what air_metal.c's table is");

/*
 * AND THE SHAPE OF THE TWO STRUCTS THIS FILE TYPES OUT BY HAND, which is the bug this
 * port has paid for twice: a primitive type that arrived as 1871292816, and struct
 * air_resource growing by eight bytes so that every resource after the first was read
 * eight bytes early.
 *
 * The numbers below are the same numbers asserted in tools/mesa/air/air_metal.c against
 * the library's own definitions. Neither file can see the other's structs, so this is
 * not a comparison -- it is two independent statements of one agreement, and an edit to
 * one side alone fails to build on that side. The offsets are asserted as well as the
 * sizes, because the whole discipline here is that a new field goes on the END: a field
 * inserted in the middle keeps the size and moves everything after it, which is exactly
 * the failure that is invisible.
 */
_Static_assert(sizeof(struct rwa_color_blend) == 32 &&
		   sizeof(struct rwa_render_shape) == 1056 &&
		   offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
		   offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
		   offsetof(struct rwa_render_shape, color_blend) == 792 &&
		   offsetof(struct rwa_render_shape, color_blend_count) == 1048,
	       "struct rwa_render_shape here is not the shape air_metal.c asserts: a field "
	       "was added in the middle, or only one of the two copies was rebuilt");
_Static_assert(sizeof(struct rwa_render_info) == 116 &&
		   offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
		   offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
	       "struct rwa_render_info here is not the shape air_metal.c asserts, and this "
	       "one the LIBRARY writes into: too short is a buffer overrun");

/*
 * WHOSE SENTENCE THIS IS. Every line this driver writes goes through here, and the reason
 * is an attribution that could not be made: a boot's log held
 *
 *     hakiosmetal: fragment buffer 2 at offset 1164: ...
 *     hakiosmetal: no drawable: pixel format 500 is not one ...
 *
 * one after the other, and four or five Metal clients were alive in that boot (backboardd,
 * SpringBoard, chronod and this port's own application). The drawable refusal was pinned on
 * backboardd only by reading QuartzCore's own os_log line beside it, which is a guess, and
 * the offset refusals could not be attributed at all. A driver is a library: its lines are
 * written by somebody else's process, and the process is the first thing a reader needs.
 *
 * So the prefix is `hakiosmetal[progname pid]:`, built once per process -- getprogname()
 * is the name launchd or the shell gave it, which is what the log's other lines carry too.
 *
 * It flushes, for the reason RW_ONCE below flushes: stdio to a console is block-buffered,
 * the processes that reach these sites are the ones that then abort, and a line written and
 * not flushed dies with the process. One flush per sentence costs nothing next to the draw
 * that provoked it.
 */
static void rw_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* and the one method this driver installs into Metal's own function class, whose reason
 * is a measurement and is written where it is done (the end of this file) */
static void ensure_function_encoder(void);
/* (gl1257) caller-gated hook on _MTLLibrary's constant specialization methods */
static void ensure_library_constants(void);

static void
rw_print(const char *fmt, ...)
{
	static char who[96];
	static int console_fd = -1;
	static int console_tries;
	va_list ap;
	static int trace = -1;
	static int quiet_run;

	/* (Scion) the per-draw and per-pass lines (hundreds a second while CoreAnimation draws)
	 * are quiet unless HAKIOS_AIR_TRACE is set: on the console they cost more than they say.
	 * Every other line, the failures included, is printed as before. */
	if (trace < 0) {
		trace = getenv("HAKIOS_AIR_TRACE") != NULL;
	}
	/* one line, printed in pieces: the first piece says whether the line is wanted, and
	 * the rest follow it, newline or not */
	if (quiet_run) {
		if (strchr(fmt, '\n') != NULL) {
			quiet_run = 0;
		}
		return;
	}
	if (!trace && (strncmp(fmt, "draws:", 6) == 0 || strncmp(fmt, "draw: ", 6) == 0 ||
	               strncmp(fmt, "a viewport rectangle", 20) == 0 ||
	               strncmp(fmt, "this pipeline's vertex descriptor", 33) == 0 ||
	               strncmp(fmt, "layers: ", 8) == 0 ||
	               strncmp(fmt, "pass:", 5) == 0 || strncmp(fmt, "bn submit", 9) == 0 ||
	               strncmp(fmt, "commit finish", 13) == 0)) {
		if (strchr(fmt, '\n') == NULL) {
			quiet_run = 1;
		}
		return;
	}
	if (who[0] == '\0') {
		snprintf(who, sizeof(who), "hakiosmetal[%s %d]", getprogname(), getpid());
	}
	{
		char line[4096];
		int n = snprintf(line, sizeof(line), "%s: ", who);
		int m;

		if (n < 0 || n >= (int) sizeof(line))
			return;
		va_start(ap, fmt);
		m = vsnprintf(line + n, sizeof(line) - (size_t) n, fmt, ap);
		va_end(ap);
		if (m < 0)
			return;
		n += m;
		if (n >= (int) sizeof(line))
			n = (int) sizeof(line) - 1;
		/* (gl1258) A UI application's stdout is not the serial console: libhc's
		 * metal_log_to_console() redirects only bili-universal and Aweme there.
		 * Write our lines to /dev/console directly, as libhc's own say() does, and
		 * fall back to stdout only if the console cannot be opened. */
		if (console_fd < 0 && console_tries < 16) {
			console_tries++;
			console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
		}
		if (console_fd >= 0) {
			(void) write(console_fd, line, (size_t) n);
		} else {
			fwrite(line, 1, (size_t) n, stdout);
			fflush(stdout);
		}
	}
}

/* diag_start_xudaz */
/*
 * (gl1411 diagnostic) SIGSEGV/SIGBUS/SIGILL fault report to the serial console.
 *
 * The GPU process crash loops on the WebGL stress pages die of SIGSEGV with no line on
 * the console: libhakiosair's own fault handler (air_metal.c) prints PC/LR and its trace
 * ring to fd 2, which is not the console in a UI process, and it is installed by the
 * library's constructor when the compiler library is dlopened. This one is installed
 * after that dlopen, writes fault address, PC, LR, SP, FP, the shared-cache slide, the
 * image+offset each address belongs to and the frame-pointer return chain to
 * /dev/console, then puts the old action back and raises the signal again. Diagnostic
 * only: removed once the crash is fixed.
 */
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
/* (gl1413) 384 was too small: the GPU process loads more than that (the shared cache
 * alone has ~2700 images, plus every framework it pulls in), and the loop below dropped
 * everything past the 384th image -- the injected libhakiosmetal.dylib and the dlopened
 * libhakiosair.dylib among them -- so their frames printed as bare addresses. */
#define RW_CRASH_IMAGES 8192
#define RW_CRASH_SIGS 4
struct rw_crash_image {
	uintptr_t start, end;
	const char *name;
};
static struct rw_crash_image rw_crash_images[RW_CRASH_IMAGES];
static int rw_crash_image_count;
static int64_t rw_crash_slide;
static int rw_crash_sigs[RW_CRASH_SIGS] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP };
static struct sigaction rw_crash_old[RW_CRASH_SIGS];
static int rw_crash_fd = -1;
static int rw_crash_installed;
static volatile sig_atomic_t rw_crash_busy;
static char rw_crash_prog[64];
static int rw_crash_pid;
/* (gl1413) proc_regionfilename(): maps an address back to the file it was mapped from,
 * even when the image is not in the table above (loaded after this snapshot) or is an
 * anonymous mapping. Looked up with dlsym so no new link dependency. */
static int (*rw_crash_regionfilename)(int, uint64_t, void *, uint32_t);

static void
rw_crash_put(char *b, size_t *n, size_t cap, const char *s)
{
	while (*s && *n + 1 < cap)
		b[(*n)++] = *s++;
}

static void
rw_crash_hex(char *b, size_t *n, size_t cap, uint64_t v)
{
	static const char d[] = "0123456789abcdef";
	char t[16];
	int k = 0;

	rw_crash_put(b, n, cap, "0x");
	if (v == 0) {
		rw_crash_put(b, n, cap, "0");
		return;
	}
	while (v != 0 && k < 16) {
		t[k++] = d[v & 15];
		v >>= 4;
	}
	while (k > 0 && *n + 1 < cap)
		b[(*n)++] = t[--k];
}

static void
rw_crash_addr(char *b, size_t *n, size_t cap, const char *label, uintptr_t a)
{
	int i;

	int matched = 0;

	rw_crash_put(b, n, cap, label);
	rw_crash_hex(b, n, cap, (uint64_t)a);
	for (i = 0; i < rw_crash_image_count; i++) {
		if (a >= rw_crash_images[i].start && a < rw_crash_images[i].end) {
			rw_crash_put(b, n, cap, "=");
			rw_crash_hex(b, n, cap, (uint64_t)(a - rw_crash_images[i].start));
			rw_crash_put(b, n, cap, "@");
			rw_crash_put(b, n, cap, rw_crash_images[i].name != NULL ?
						      rw_crash_images[i].name : "?");
			matched = 1;
			break;
		}
	}
	/* (gl1413) Not in the table: ask the kernel which file the page belongs to (or
	 * say it is anonymous).  proc_regionfilename is the libproc wrapper around
	 * proc_pidinfo; it only fills the caller's buffer, no allocation. */
	if (!matched) {
		rw_crash_put(b, n, cap, " ?");
		if (rw_crash_regionfilename != NULL) {
			char path[256];
			int r = rw_crash_regionfilename(rw_crash_pid, (uint64_t)a,
							path, (uint32_t)sizeof(path));
			if (r > 0) {
				path[sizeof(path) - 1] = '\0';
				rw_crash_put(b, n, cap, "@");
				rw_crash_put(b, n, cap, path);
			} else {
				rw_crash_put(b, n, cap, "anon");
			}
		} else {
			rw_crash_put(b, n, cap, "norproc");
		}
	}
}

static void
rw_crash_line(char *line, size_t n)
{
	if (rw_crash_fd >= 0 && n > 0)
		(void) write(rw_crash_fd, line, n);
}

static void
rw_crash_handler(int sig, siginfo_t *info, void *uctx)
{
	char line[1024];
	size_t n = 0;
	ucontext_t *uc = (ucontext_t *)uctx;
	uintptr_t pc = 0, lr = 0, fp = 0, sp = 0;
	uintptr_t fault = info != NULL ? (uintptr_t)info->si_addr : 0;
	int slot, i;

	if (__atomic_exchange_n(&rw_crash_busy, 1, __ATOMIC_ACQ_REL)) {
		/* A fault inside the reporter: let the original disposition take it. */
		signal(sig, SIG_DFL);
		raise(sig);
		_exit(128 + sig);
	}
	if (uc != NULL && uc->uc_mcontext != NULL) {
		pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
		fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
		sp = (uintptr_t)uc->uc_mcontext->__ss.__sp;
	}
	rw_crash_put(line, &n, sizeof(line), "hakiosmetal[");
	rw_crash_put(line, &n, sizeof(line), rw_crash_prog);
	rw_crash_put(line, &n, sizeof(line), " ");
	rw_crash_hex(line, &n, sizeof(line), (uint64_t)(unsigned)rw_crash_pid);
	rw_crash_put(line, &n, sizeof(line), "]: crash ");
	rw_crash_put(line, &n, sizeof(line),
		     sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" :
		     sig == SIGILL ? "SIGILL" : sig == SIGTRAP ? "SIGTRAP" : "signal");
	rw_crash_put(line, &n, sizeof(line), " fault=");
	rw_crash_hex(line, &n, sizeof(line), fault);
	rw_crash_addr(line, &n, sizeof(line), " pc", pc);
	rw_crash_addr(line, &n, sizeof(line), " lr", lr);
	rw_crash_put(line, &n, sizeof(line), " sp=");
	rw_crash_hex(line, &n, sizeof(line), sp);
	rw_crash_put(line, &n, sizeof(line), " fp=");
	rw_crash_hex(line, &n, sizeof(line), fp);
	rw_crash_put(line, &n, sizeof(line), " slide=");
	rw_crash_hex(line, &n, sizeof(line), (uint64_t)rw_crash_slide);
	rw_crash_put(line, &n, sizeof(line), "\n");
	rw_crash_line(line, n);

	for (i = 0; i < 24 && fp >= 0x1000 && (fp & 7) == 0; i++) {
		uintptr_t next, ret;

		if (fp < sp || fp - sp > 4u * 1024u * 1024u)
			break;
		next = *(const uintptr_t *)fp;
		ret = *(const uintptr_t *)(fp + 8);
		if (ret == 0)
			break;
		n = 0;
		rw_crash_put(line, &n, sizeof(line), "hakiosmetal[");
		rw_crash_put(line, &n, sizeof(line), rw_crash_prog);
		rw_crash_put(line, &n, sizeof(line), " ");
		rw_crash_hex(line, &n, sizeof(line), (uint64_t)(unsigned)rw_crash_pid);
		rw_crash_put(line, &n, sizeof(line), "]: crash frame ");
		rw_crash_hex(line, &n, sizeof(line), (uint64_t)i);
		rw_crash_addr(line, &n, sizeof(line), " ret", ret);
		rw_crash_put(line, &n, sizeof(line), "\n");
		rw_crash_line(line, n);
		if (next <= fp)
			break;
		fp = next;
	}

	for (slot = 0; slot < RW_CRASH_SIGS; slot++)
		if (rw_crash_sigs[slot] == sig)
			break;
	if (slot < RW_CRASH_SIGS)
		sigaction(sig, &rw_crash_old[slot], NULL);
	else
		signal(sig, SIG_DFL);
	raise(sig);
}

static void
rw_crash_install(void)
{
	uint32_t count, i;
	size_t n;

	if (rw_crash_installed)
		return;
	rw_crash_installed = 1;
	snprintf(rw_crash_prog, sizeof(rw_crash_prog), "%s", getprogname() != NULL ?
								   getprogname() : "?");
	rw_crash_pid = getpid();
	rw_crash_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (rw_crash_fd < 0)
		rw_crash_fd = 2;

	rw_crash_slide = (int64_t)_dyld_get_image_vmaddr_slide(0);
	*(void **)&rw_crash_regionfilename = dlsym(RTLD_DEFAULT, "proc_regionfilename");
	count = _dyld_image_count();
	for (i = 0; i < count && rw_crash_image_count < RW_CRASH_IMAGES; i++) {
		const struct mach_header_64 *h =
			(const struct mach_header_64 *)_dyld_get_image_header((uint32_t)i);
		const struct load_command *lc;
		uint64_t text_size = 0;
		uint32_t c, ncmds;

		if (h == NULL || h->magic != MH_MAGIC_64 || h->cputype != CPU_TYPE_ARM64)
			continue;
		ncmds = h->ncmds;
		lc = (const struct load_command *)(h + 1);
		for (c = 0; c < ncmds; c++) {
			if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
				const struct segment_command_64 *s =
					(const struct segment_command_64 *)lc;
				/* (gl1412) Only __TEXT.  __PAGEZERO spans 4GB and a shared-cache
				 * image's __DATA/__LINKEDIT live far from its header, so taking the
				 * min/max of every segment made a main executable's range swallow all
				 * dylibs loaded after it: gl1411 reported every frame as
				 * com.apple.WebKit.GPU. */
				if (strncmp(s->segname, "__TEXT", 16) == 0 && s->vmsize != 0) {
					text_size = s->vmsize;
					break;
				}
			}
			if (lc->cmdsize == 0)
				break;
			lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
		}
		if (text_size == 0)
			continue;
		rw_crash_images[rw_crash_image_count].start = (uintptr_t)h;
		rw_crash_images[rw_crash_image_count].end = (uintptr_t)h + (uintptr_t)text_size;
		rw_crash_images[rw_crash_image_count].name = _dyld_get_image_name((uint32_t)i);
		rw_crash_image_count++;
	}
	/* (gl1413) For the WebKit GPU process, list the image table once here: total dyld
	 * images vs recorded, and every mapped image below the shared-cache region (main
	 * executable, injected dylibs, dlopened libraries such as libhakiosmetal /
	 * libhakiosair) with its address range and path. Tells us at a glance which module
	 * a bare crash address belongs to and whether any image was still truncated. */
	if (strstr(rw_crash_prog, "WebKit") != NULL) {
		char line[640];

		n = 0;
		rw_crash_put(line, &n, sizeof(line), "hakiosmetal[");
		rw_crash_put(line, &n, sizeof(line), rw_crash_prog);
		rw_crash_put(line, &n, sizeof(line), " ");
		rw_crash_hex(line, &n, sizeof(line), (uint64_t)(unsigned)rw_crash_pid);
		rw_crash_put(line, &n, sizeof(line), "]: crash table dyld=");
		rw_crash_hex(line, &n, sizeof(line), (uint64_t)count);
		rw_crash_put(line, &n, sizeof(line), " recorded=");
		rw_crash_hex(line, &n, sizeof(line), (uint64_t)rw_crash_image_count);
		rw_crash_put(line, &n, sizeof(line), " rproc=");
		rw_crash_put(line, &n, sizeof(line), rw_crash_regionfilename != NULL ? "yes" : "no");
		rw_crash_put(line, &n, sizeof(line), "\n");
		rw_crash_line(line, n);
		for (i = 0; i < (uint32_t)rw_crash_image_count; i++) {
			const char *nm = rw_crash_images[i].name;
			uintptr_t s = rw_crash_images[i].start;

			if (s >= 0x180000000ull &&
			    (nm == NULL || (!strstr(nm, "hakios") && !strstr(nm, "OSMesa"))))
				continue;
			n = 0;
			rw_crash_put(line, &n, sizeof(line), "hakiosmetal[");
			rw_crash_put(line, &n, sizeof(line), rw_crash_prog);
			rw_crash_put(line, &n, sizeof(line), " ");
			rw_crash_hex(line, &n, sizeof(line), (uint64_t)(unsigned)rw_crash_pid);
			rw_crash_put(line, &n, sizeof(line), "]: crash img ");
			rw_crash_hex(line, &n, sizeof(line), (uint64_t)s);
			rw_crash_put(line, &n, sizeof(line), "-");
			rw_crash_hex(line, &n, sizeof(line), (uint64_t)rw_crash_images[i].end);
			rw_crash_put(line, &n, sizeof(line), " ");
			rw_crash_put(line, &n, sizeof(line), nm != NULL ? nm : "?");
			rw_crash_put(line, &n, sizeof(line), "\n");
			rw_crash_line(line, n);
		}
	}
	{
		static char altstack[64 * 1024] __attribute__((aligned(16)));
		stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack), .ss_flags = 0 };

		(void) sigaltstack(&ss, NULL);
	}
	for (i = 0; i < RW_CRASH_SIGS; i++) {
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = rw_crash_handler;
		sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
		sigemptyset(&sa.sa_mask);
		sigaction(rw_crash_sigs[i], &sa, &rw_crash_old[i]);
	}
}
#endif
/* diag_end_xudaz */

/*
 * (gl1297 diagnostic) Per-process frame pacing and resource timings, in every process that
 * renders. Once a second (window measured from the first operation after the last report)
 * three lines go to the console:
 *   perf:        commit rate, frame-gap percentiles and late counts, commit/stage costs,
 *                draw count and draw-encoding cost
 *   perf worst:  the slowest commit of that second, split by stage
 *   perf res:    texture/surface creation and upload, render pipeline and buffer creation
 * The timing is clock_gettime(CLOCK_MONOTONIC); one mutex guards the counters for a few
 * arithmetic operations and is always dropped before rw_print (a console write must not
 * block the render thread of another process' queue). Diagnostic only: removed when the
 * measurements have served their purpose.
 */
enum perf_stage {
	PERF_ST_RUN = 0, PERF_ST_SYNC, PERF_ST_WAIT, PERF_ST_SUBMIT, PERF_ST_FINISH, PERF_ST_N
};
enum perf_res {
	PERF_RES_TEXNEW = 0, PERF_RES_SURFNEW, PERF_RES_TEXWRITE, PERF_RES_PIPE, PERF_RES_BUF,
	PERF_RES_ENCODE, PERF_RES_N
};
enum perf_work {
	PERF_WORK_DRAW = 0, PERF_WORK_BLIT, PERF_WORK_RESOLVE, PERF_WORK_COMP, PERF_WORK_N
};
#define PERF_GAPS 512

struct perf_diag {
	uint64_t window_start_ns, window_end_ns;
	uint64_t last_commit_ns;
	uint32_t n_commit, gap_n;
	uint32_t gap_us[PERF_GAPS];
	uint64_t gap_max_us;
	uint32_t late17, late20, late25, late33, late50;
	uint64_t commit_sum_us, commit_max_us;
	uint64_t stage_sum_us[PERF_ST_N], stage_max_us[PERF_ST_N];
	uint64_t draws_sum;
	uint32_t draws_max;
	uint64_t worst_commit_us, worst_stage_us[PERF_ST_N];
	uint32_t worst_draws;
	uint32_t res_n[PERF_RES_N];
	uint64_t res_sum_us[PERF_RES_N], res_max_us[PERF_RES_N], res_bytes[PERF_RES_N];
	/* (gl1299 diagnostic) what the run stage (the recorded works, run at commit) spent its time on */
	uint32_t work_n[PERF_WORK_N];
	uint64_t work_sum_ns[PERF_WORK_N], work_max_ns[PERF_WORK_N];
	uint64_t slow_work_ns;
	uint32_t slow_work_kind;
	char slow_work_info[96];
	/* (gl1300 diagnostic) texture-to-texture copies: how many took the GPU path vs the CPU read/write path */
	uint32_t blit_gpu_n, blit_cpu_n;
	uint64_t blit_gpu_bytes, blit_cpu_bytes;
	/* (gl1301 diagnostic) GPU copies the library refused; the last reason (same text once as RW_ONCE) */
	uint32_t blit_refuse_n;
	char blit_refuse_info[96];
	/* (gl1305 diagnostic) draw cost breakdown: the plug-in's prep/post around rwa_render_draw
	 * (the library's own segment sums are taken through mesa.draw_prof_take when printing) */
	uint64_t draw_prep_ns, draw_post_ns;
	uint32_t draw_prof_draws;
};

static struct perf_diag perf;
/* (gl1305 diagnostic) rwa_draw_prof_take, set when the library is loaded (declared before the mesa table) */
static void (*g_draw_prof_take)(uint64_t *);
static pthread_mutex_t perf_lock = PTHREAD_MUTEX_INITIALIZER;
static char perf_bundle[128] = "-";
static pthread_once_t perf_bundle_once = PTHREAD_ONCE_INIT;

static inline int
perf_enabled(void)
{
	static int on = -1;

	if (on < 0) {
		const char *v = getenv("RWA_PERF");
		on = (v != NULL && *v == '1') ? 1 : 0;
	}
	return on;
}

static inline uint64_t
perf_now_ns(void)
{
	if (!perf_enabled())
		return 0;
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

static void
perf_bundle_init_once(void)
{
	NSString *b = [[NSBundle mainBundle] bundleIdentifier];

	if (b != nil && [b isKindOfClass:[NSString class]]) {
		const char *s = [b UTF8String];

		if (s != NULL && s[0] != '\0')
			snprintf(perf_bundle, sizeof(perf_bundle), "%s", s);
	}
}

static void
perf_init_bundle(void)
{
	pthread_once(&perf_bundle_once, perf_bundle_init_once);
}

static int
perf_u32_cmp(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *) a, y = *(const uint32_t *) b;

	return x < y ? -1 : x > y ? 1 : 0;
}

static void
perf_reset_locked(uint64_t now)
{
	uint64_t last = perf.last_commit_ns;

	bzero(&perf, sizeof(perf));
	perf.last_commit_ns = last;
	perf.window_start_ns = now;
	perf.window_end_ns = now;
}

static const char *const perf_work_names[PERF_WORK_N] = { "draw", "blit", "resolve", "comp" };

static void
perf_maybe_print(uint64_t now)
{
	if (!perf_enabled())
		return;
	char l1[1200], l2[1024], l3[768], l4[768];
	uint64_t dp[9] = { 0 };
	int do_print = 0, do_worst = 0, do_draw = 0;
	uint32_t p50 = 0, p95 = 0, gmax = 0;
	double rate = 0.0;

	l1[0] = l2[0] = l3[0] = l4[0] = '\0';
	pthread_mutex_lock(&perf_lock);
	if (perf.window_start_ns == 0) {
		perf.window_start_ns = now;
		perf.window_end_ns = now;
		pthread_mutex_unlock(&perf_lock);
		return;
	}
	if (now - perf.window_start_ns < 1000000000ull) {
		perf.window_end_ns = now;
		pthread_mutex_unlock(&perf_lock);
		return;
	}
	{
		uint64_t dt = now - perf.window_start_ns;
		int any_res = 0, r;

		if (g_draw_prof_take != NULL)
			g_draw_prof_take(dp);
		for (r = 0; r < PERF_RES_N; r++)
			if (perf.res_n[r] != 0)
				any_res = 1;
		if (perf.n_commit != 0 || any_res) {
			if (perf.gap_n != 0) {
				uint32_t k;

				qsort(perf.gap_us, perf.gap_n, sizeof(perf.gap_us[0]), perf_u32_cmp);
				k = (perf.gap_n - 1) * 50 / 100;
				p50 = perf.gap_us[k];
				k = (perf.gap_n - 1) * 95 / 100;
				p95 = perf.gap_us[k];
				gmax = perf.gap_us[perf.gap_n - 1];
				if (perf.gap_max_us > gmax)
					gmax = (uint32_t) (perf.gap_max_us > 0xffffffffull ? 0xffffffffull :
					                   perf.gap_max_us);
			}
			if (dt != 0)
				rate = (double) perf.n_commit * 1000000000.0 / (double) dt;
			if (perf.n_commit != 0) {
				uint32_t n = perf.n_commit;

				snprintf(l1, sizeof(l1),
				    "perf: bundle=%s commits=%u (%.1f/s) gap p50=%.1f p95=%.1f max=%.1f ms; "
				    "late >17.5=%u >20=%u >25=%u >33=%u >50=%u; commit avg/max=%.2f/%.2f ms; "
				    "stages avg/max ms: run=%.2f/%.2f sync=%.2f/%.2f wait=%.2f/%.2f "
				    "submit=%.2f/%.2f finish=%.2f/%.2f; draws avg/max=%llu/%u; "
				    "encode avg/frame=%.2f ms (%u calls avg/max=%.2f/%.2f ms)\n",
				    perf_bundle, n, rate, p50 / 1000.0, p95 / 1000.0, gmax / 1000.0,
				    perf.late17, perf.late20, perf.late25, perf.late33, perf.late50,
				    (double) perf.commit_sum_us / n / 1000.0,
				    (double) perf.commit_max_us / 1000.0,
				    (double) perf.stage_sum_us[PERF_ST_RUN] / n / 1000.0,
				    (double) perf.stage_max_us[PERF_ST_RUN] / 1000.0,
				    (double) perf.stage_sum_us[PERF_ST_SYNC] / n / 1000.0,
				    (double) perf.stage_max_us[PERF_ST_SYNC] / 1000.0,
				    (double) perf.stage_sum_us[PERF_ST_WAIT] / n / 1000.0,
				    (double) perf.stage_max_us[PERF_ST_WAIT] / 1000.0,
				    (double) perf.stage_sum_us[PERF_ST_SUBMIT] / n / 1000.0,
				    (double) perf.stage_max_us[PERF_ST_SUBMIT] / 1000.0,
				    (double) perf.stage_sum_us[PERF_ST_FINISH] / n / 1000.0,
				    (double) perf.stage_max_us[PERF_ST_FINISH] / 1000.0,
				    (unsigned long long) (perf.draws_sum / n), perf.draws_max,
				    (double) perf.res_sum_us[PERF_RES_ENCODE] / n / 1000.0,
				    perf.res_n[PERF_RES_ENCODE],
				    perf.res_n[PERF_RES_ENCODE] ?
				        (double) perf.res_sum_us[PERF_RES_ENCODE] / perf.res_n[PERF_RES_ENCODE] / 1000.0 : 0.0,
				    (double) perf.res_max_us[PERF_RES_ENCODE] / 1000.0);
				snprintf(l2, sizeof(l2),
				    "perf worst: commit=%.2f ms (run=%.2f sync=%.2f wait=%.2f submit=%.2f "
				    "finish=%.2f) draws=%u; run avg ms: draw=%.2f blit=%.2f resolve=%.2f "
				    "comp=%.2f (n=%u/%u/%u/%u); slow work %s %.2f ms %s\n",
				    (double) perf.worst_commit_us / 1000.0,
				    (double) perf.worst_stage_us[PERF_ST_RUN] / 1000.0,
				    (double) perf.worst_stage_us[PERF_ST_SYNC] / 1000.0,
				    (double) perf.worst_stage_us[PERF_ST_WAIT] / 1000.0,
				    (double) perf.worst_stage_us[PERF_ST_SUBMIT] / 1000.0,
				    (double) perf.worst_stage_us[PERF_ST_FINISH] / 1000.0,
				    perf.worst_draws,
				    n ? (double) perf.work_sum_ns[PERF_WORK_DRAW] / n / 1000000.0 : 0.0,
				    n ? (double) perf.work_sum_ns[PERF_WORK_BLIT] / n / 1000000.0 : 0.0,
				    n ? (double) perf.work_sum_ns[PERF_WORK_RESOLVE] / n / 1000000.0 : 0.0,
				    n ? (double) perf.work_sum_ns[PERF_WORK_COMP] / n / 1000000.0 : 0.0,
				    perf.work_n[PERF_WORK_DRAW], perf.work_n[PERF_WORK_BLIT],
				    perf.work_n[PERF_WORK_RESOLVE], perf.work_n[PERF_WORK_COMP],
				    perf.slow_work_kind < PERF_WORK_N ? perf_work_names[perf.slow_work_kind] : "?",
				    (double) perf.slow_work_ns / 1000000.0,
				    perf.slow_work_info[0] != '\0' ? perf.slow_work_info : "-");
				do_worst = 1;
			} else {
				snprintf(l1, sizeof(l1),
				    "perf: bundle=%s commits=0 (0.0/s); resource-only window\n", perf_bundle);
			}
			snprintf(l3, sizeof(l3),
			    "perf res: texNew n=%u t=%.1f max=%.1f ms; surfNew n=%u t=%.1f max=%.1f ms; "
			    "texWrite n=%u %llu KB t=%.1f max=%.1f ms; pipeNew n=%u t=%.1f max=%.1f ms; "
			    "bufNew n=%u t=%.1f max=%.1f ms; blitCopy gpu n=%u %llu KB cpu n=%u %llu KB "
			    "refuse n=%u %s\n",
			    perf.res_n[PERF_RES_TEXNEW],
			    (double) perf.res_sum_us[PERF_RES_TEXNEW] / 1000.0,
			    (double) perf.res_max_us[PERF_RES_TEXNEW] / 1000.0,
			    perf.res_n[PERF_RES_SURFNEW],
			    (double) perf.res_sum_us[PERF_RES_SURFNEW] / 1000.0,
			    (double) perf.res_max_us[PERF_RES_SURFNEW] / 1000.0,
			    perf.res_n[PERF_RES_TEXWRITE],
			    (unsigned long long) (perf.res_bytes[PERF_RES_TEXWRITE] / 1024),
			    (double) perf.res_sum_us[PERF_RES_TEXWRITE] / 1000.0,
			    (double) perf.res_max_us[PERF_RES_TEXWRITE] / 1000.0,
			    perf.res_n[PERF_RES_PIPE],
			    (double) perf.res_sum_us[PERF_RES_PIPE] / 1000.0,
			    (double) perf.res_max_us[PERF_RES_PIPE] / 1000.0,
			    perf.res_n[PERF_RES_BUF],
			    (double) perf.res_sum_us[PERF_RES_BUF] / 1000.0,
			    (double) perf.res_max_us[PERF_RES_BUF] / 1000.0,
			    perf.blit_gpu_n,
			    (unsigned long long) (perf.blit_gpu_bytes / 1024),
			    perf.blit_cpu_n,
			    (unsigned long long) (perf.blit_cpu_bytes / 1024),
			    perf.blit_refuse_n,
			    perf.blit_refuse_info[0] != '\0' ? perf.blit_refuse_info : "-");
			if (perf.n_commit != 0 && (dp[8] != 0 || perf.draw_prep_ns != 0)) {
				double nc = (double) perf.n_commit;

				/* (gl1305 diagnostic) per frame (commit) cost, ms, like run draw above:
				 * prep/post are the plug-in's around rwa_render_draw; the rest are its
				 * lock wait, validation, framebuffer, state+vertex buffers, stage
				 * bindings, clear, draw_vbo and tail. Their sum is the library call. */
				snprintf(l4, sizeof(l4),
				    "perf draw: draws=%u prep=%.2f post=%.2f lock=%.2f valid=%.2f "
				    "fb=%.2f state=%.2f bind=%.2f clear=%.2f vbo=%.2f tail=%.2f "
				    "ms/frame (prep n=%u)\n",
				    dp[8],
				    (double) perf.draw_prep_ns / 1e6 / nc,
				    (double) perf.draw_post_ns / 1e6 / nc,
				    (double) dp[0] / 1e6 / nc, (double) dp[1] / 1e6 / nc,
				    (double) dp[2] / 1e6 / nc, (double) dp[3] / 1e6 / nc,
				    (double) dp[4] / 1e6 / nc, (double) dp[5] / 1e6 / nc,
				    (double) dp[6] / 1e6 / nc, (double) dp[7] / 1e6 / nc,
				    perf.draw_prof_draws);
				do_draw = 1;
			}
			do_print = 1;
		}
	}
	perf_reset_locked(now);
	pthread_mutex_unlock(&perf_lock);
	if (do_print) {
		rw_print("%s", l1);
		if (do_worst)
			rw_print("%s", l2);
		rw_print("%s", l3);
		if (do_draw)
			rw_print("%s", l4);
	}
}

static uint64_t
perf_commit_begin(uint64_t now)
{
	if (!perf_enabled())
		return 0;
	uint64_t prev;

	perf_init_bundle();
	pthread_mutex_lock(&perf_lock);
	if (perf.window_start_ns == 0) {
		perf.window_start_ns = now;
		perf.window_end_ns = now;
	} else if (perf.window_end_ns != 0 && now > perf.window_end_ns &&
	           now - perf.window_end_ns > 1500000000ull) {
		perf_reset_locked(now);
	}
	perf.window_end_ns = now;
	prev = perf.last_commit_ns;
	perf.last_commit_ns = now;
	pthread_mutex_unlock(&perf_lock);
	return prev;
}

static void
perf_commit_end(uint64_t t0_ns, uint64_t prev_commit_ns, unsigned works,
                const uint64_t stage_ns[PERF_ST_N],
                const uint64_t wk_ns[PERF_WORK_N], const uint32_t wk_n[PERF_WORK_N],
                uint64_t slow_ns, unsigned slow_kind, const char *slow_info)
{
	if (!perf_enabled())
		return;
	uint64_t t1_ns = perf_now_ns();
	uint64_t commit_us = t1_ns > t0_ns ? (t1_ns - t0_ns) / 1000 : 0;
	uint64_t stage_us[PERF_ST_N];
	int i;

	for (i = 0; i < PERF_ST_N; i++)
		stage_us[i] = stage_ns[i] / 1000;
	pthread_mutex_lock(&perf_lock);
	if (perf.window_start_ns == 0)
		perf.window_start_ns = t0_ns;
	if (prev_commit_ns != 0 && t0_ns > prev_commit_ns) {
		uint64_t gap_us = (t0_ns - prev_commit_ns) / 1000;

		if (gap_us <= 250000) {
			if (perf.gap_n < PERF_GAPS)
				perf.gap_us[perf.gap_n++] = (uint32_t) gap_us;
			if (gap_us > perf.gap_max_us)
				perf.gap_max_us = gap_us;
			if (gap_us > 17500)
				perf.late17++;
			if (gap_us > 20000)
				perf.late20++;
			if (gap_us > 25000)
				perf.late25++;
			if (gap_us > 33333)
				perf.late33++;
			if (gap_us > 50000)
				perf.late50++;
		}
	}
	perf.n_commit++;
	perf.commit_sum_us += commit_us;
	if (commit_us > perf.commit_max_us)
		perf.commit_max_us = commit_us;
	for (i = 0; i < PERF_ST_N; i++) {
		perf.stage_sum_us[i] += stage_us[i];
		if (stage_us[i] > perf.stage_max_us[i])
			perf.stage_max_us[i] = stage_us[i];
	}
	perf.draws_sum += works;
	if (works > perf.draws_max)
		perf.draws_max = works;
	if (commit_us > perf.worst_commit_us) {
		perf.worst_commit_us = commit_us;
		perf.worst_draws = works;
		for (i = 0; i < PERF_ST_N; i++)
			perf.worst_stage_us[i] = stage_us[i];
	}
	for (i = 0; i < PERF_WORK_N; i++) {
		perf.work_n[i] += wk_n[i];
		perf.work_sum_ns[i] += wk_ns[i];
		if (wk_ns[i] > perf.work_max_ns[i])
			perf.work_max_ns[i] = wk_ns[i];
	}
	if (slow_ns > perf.slow_work_ns) {
		perf.slow_work_ns = slow_ns;
		perf.slow_work_kind = slow_kind;
		snprintf(perf.slow_work_info, sizeof(perf.slow_work_info), "%s",
		    slow_info != NULL ? slow_info : "-");
	}
	pthread_mutex_unlock(&perf_lock);
	perf_maybe_print(t1_ns);
}

struct perf_scope {
	enum perf_res kind;
	uint64_t start_ns;
	uint64_t bytes;
};

static void
perf_record_blit_copy(int gpu, uint64_t bytes)
{
	if (!perf_enabled())
		return;
	uint64_t now = perf_now_ns();

	pthread_mutex_lock(&perf_lock);
	if (perf.window_start_ns == 0)
		perf.window_start_ns = now;
	perf.window_end_ns = now;
	if (gpu) {
		perf.blit_gpu_n++;
		perf.blit_gpu_bytes += bytes;
	} else {
		perf.blit_cpu_n++;
		perf.blit_cpu_bytes += bytes;
	}
	pthread_mutex_unlock(&perf_lock);
}

static void
perf_record_blit_refuse(const char *why)
{
	if (!perf_enabled())
		return;
	pthread_mutex_lock(&perf_lock);
	perf.blit_refuse_n++;
	snprintf(perf.blit_refuse_info, sizeof(perf.blit_refuse_info), "%s",
	    why != NULL && why[0] != '\0' ? why : "-");
	pthread_mutex_unlock(&perf_lock);
}

static void
perf_record_res(enum perf_res kind, uint64_t start_ns, uint64_t end_ns, uint64_t bytes)
{
	if (!perf_enabled())
		return;
	uint64_t us = end_ns > start_ns ? (end_ns - start_ns) / 1000 : 0;

	pthread_mutex_lock(&perf_lock);
	if (perf.window_start_ns == 0) {
		perf.window_start_ns = start_ns;
		perf.window_end_ns = end_ns;
	} else if (perf.window_end_ns != 0 && end_ns > perf.window_end_ns &&
	           end_ns - perf.window_end_ns > 1500000000ull) {
		perf_reset_locked(end_ns);
	}
	if (end_ns > perf.window_end_ns)
		perf.window_end_ns = end_ns;
	perf.res_n[kind]++;
	perf.res_sum_us[kind] += us;
	if (us > perf.res_max_us[kind])
		perf.res_max_us[kind] = us;
	perf.res_bytes[kind] += bytes;
	pthread_mutex_unlock(&perf_lock);
}

static void
perf_scope_done(struct perf_scope *s)
{
	perf_record_res(s->kind, s->start_ns, perf_now_ns(), s->bytes);
}

/* (hakios, metal 135) RWA_TRACE: the plug-in's half of the numbered trace the library writes. A
 * crash loop with no backtrace is located by the last numbered line, so both sides count in one
 * sequence and every step around the calls into the library says so. The line goes into the
 * library's ring (rwa_trace_mark), which its SIGSEGV handler writes out; nothing is printed as it
 * happens, because the console's own ring drops new bytes when the host falls behind. */
static void (*rw_trace_mark_fn)(const char *, ...);

static void
rw_trace(const char *fmt, ...)
{
	va_list ap;
	char buf[512];

	if (rw_trace_mark_fn == NULL || !RWA_ENV("RWA_TRACE"))
		return;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	rw_trace_mark_fn("%s", buf);
}

/* (hakios, metal 137) the bring-up readbacks: off unless the boot line says probe=1. They copy a whole
 * display surface back once or twice a second, inside a draw's own call. */
static int
rw_probe_on(void)
{
	static int on = -1;

	if (on < 0)
		on = RWA_ENV("RWA_PROBE");
	return on;
}

static struct {
	void *handle;
	struct rwa_device *(*device_open)(char *, size_t);
	void (*device_close)(struct rwa_device *);
	const char *(*device_name)(struct rwa_device *);
	struct rwa_buffer *(*buffer_create)(struct rwa_device *, size_t, char *, size_t);
	void *(*buffer_map)(struct rwa_buffer *);
	size_t (*buffer_size)(struct rwa_buffer *);
	void (*buffer_destroy)(struct rwa_buffer *);
	struct rwa_compute *(*compute_create)(struct rwa_device *, const void *, size_t,
					      const char *, struct rwa_compute_info *, char *,
					      size_t);
	/* (gl1256) compute_create with the function constants the function was specialized with */
	struct rwa_compute *(*compute_create_fc)(struct rwa_device *, const void *, size_t,
						 const char *, const uint32_t *,
						 const uint64_t *, unsigned,
						 struct rwa_compute_info *, char *, size_t);
	void (*compute_destroy)(struct rwa_compute *);
	struct rwa_texture *(*texture_create)(struct rwa_device *,
					      const struct rwa_texture_shape *, char *, size_t);
	/* (hakios) a texture over an IOSurface, by its ID: the kernel's 0x7e, on either GPU, and panfrost's
	 * panfrost_resource_from_handle under it (see -newTextureWithDescriptor:iosurface:plane:) */
	struct rwa_texture *(*texture_from_surface)(struct rwa_device *,
						    const struct rwa_texture_shape *, int, unsigned,
						    unsigned, char *, size_t);
	/* (gl1269) SSBO container over a raw IOSurface block whose row pitch panfrost
	 * cannot import as an image; used by the GPU copy-back path */
	struct rwa_texture *(*surface_target)(struct rwa_device *, int, unsigned, unsigned,
					      unsigned, char *, size_t);
	int (*texture_write)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			     const unsigned[3], const void *, size_t, char *, size_t);
	int (*texture_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			    const unsigned[3], void *, size_t, char *, size_t);
	/* (hakios, metal 170) a multisample attachment resolved into a one-sample texture */
	int (*texture_resolve)(struct rwa_texture *, struct rwa_texture *, char *, size_t);
	/* (gl1300) GPU texture-to-texture copy (same format, no processor readback) */
	int (*texture_copy)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			    struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			    const unsigned[3], char *, size_t);
	/* (gl1406) Metal generateMipmapsForTexture: GPU blit from level n to n+1 */
	int (*texture_generate_mipmaps)(struct rwa_texture *, char *, size_t);
	/* (gl1244) GPU-accelerated 90/270-degree rotated blit into physical IOSurface texture */
	int (*texture_blit_rotated)(struct rwa_texture *, struct rwa_texture *, unsigned, char *, size_t);
	int (*depth_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			  const unsigned[3], float *, uint8_t *, char *, size_t);
	void (*trace_mark)(const char *, ...);
	void (*texture_destroy)(struct rwa_texture *);
	struct rwa_sampler *(*sampler_create)(struct rwa_device *,
					      const struct rwa_sampler_state *, char *, size_t);
	void (*sampler_destroy)(struct rwa_sampler *);
	int (*dispatch)(struct rwa_compute *, const struct rwa_bindings *,
			const unsigned[3], const unsigned[3], char *, size_t);
	int (*dispatch_buffers)(struct rwa_compute *, const struct rwa_bindings *,
				const struct rwa_buffer_bind *, unsigned, const unsigned[3],
				const unsigned[3], char *, size_t);
	int (*module_argbufs)(struct rwa_device *, const void *, size_t, const char *,
			      struct rwa_argbuf_layout *, unsigned, unsigned *, char *,
			      size_t);
	int (*argbuf_encode_buffer)(struct rwa_buffer *, size_t, unsigned,
				    struct rwa_buffer *, size_t, char *, size_t);
	int (*argbuf_encode_texture)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_texture *, char *, size_t);
	int (*argbuf_encode_sampler)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_sampler *, char *, size_t);
	unsigned (*argbuf_encoded_members)(const struct rwa_buffer *, size_t);
	struct rwa_render *(*render_create)(struct rwa_device *, const void *, size_t,
					    const char *, const void *, size_t, const char *,
					    const struct rwa_render_shape *,
					    struct rwa_render_info *, char *, size_t);
	/* (gl1256) render_create with vertex and fragment function constants */
	struct rwa_render *(*render_create_fc)(struct rwa_device *, const void *, size_t,
					       const char *, const uint32_t *,
					       const uint64_t *, unsigned,
					       const void *, size_t, const char *,
					       const uint32_t *, const uint64_t *, unsigned,
					       const struct rwa_render_shape *,
					       struct rwa_render_info *, char *, size_t);
	void (*render_destroy)(struct rwa_render *);
	int (*render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
	/* (gl1419) clear-only render pass (load actions clear, no draw) */
	int (*render_clear)(struct rwa_device *, struct rwa_texture *const *, unsigned,
			    const float *, struct rwa_texture *, const float *,
			    const unsigned *, char *, size_t);
	/* (gl1421) the same with subresource views for cube faces / mip levels */
	int (*render_clear_views)(struct rwa_device *, struct rwa_texture *const *,
				  const struct rwa_texture_view_info *, unsigned,
				  const float *, struct rwa_texture *,
				  const struct rwa_texture_view_info *, const float *,
				  const unsigned *, char *, size_t);
	/* (gl1305 diagnostic) library-side breakdown of rwa_render_draw; optional */
	void (*draw_prof_take)(uint64_t *);
	void (*device_flush)(struct rwa_device *);
	struct rwa_depth_stencil *(*depth_stencil_create)(struct rwa_device *,
							  const struct rwa_depth_stencil_state *,
							  char *, size_t);
	void (*depth_stencil_destroy)(struct rwa_depth_stencil *);
	int (*finish)(struct rwa_device *, char *, size_t);
	int (*submit)(struct rwa_device *, char *, size_t);
	int (*fence_wait)(struct rwa_device *, char *, size_t);
	/* (gl1316) the commit boundary of the cached-BO epoch protocol (air_metal.h rwa_frame_begin);
	 * optional: a library without it keeps the old clean-at-every-submission behaviour. */
	void (*frame_begin)(struct rwa_device *);
	/* (gl1270, temporary diagnostics) library-side timings for the air perf line */
	void (*perf_read)(unsigned long long *);
	/* (gl1256) AIR function constant lookup by name */
	int (*function_constant_index)(const void *, size_t, const char *, unsigned *);
} mesa;

/* Loaded once, and its absence is an answer rather than a crash: without the GPU there is
 * no library worth loading, and the device object still has to exist. */
static bool
mesa_available(void)
{
	static bool tried;

	if (tried) {
		return mesa.handle != NULL;
	}
	tried = true;
	/* (gl1378) MESA'S SHADER DISK CACHE: place under /private/var/db/hakios-metal-cache
	 * (mode 1777, persistent across reboots) so both root daemons and mobile apps can
	 * read/write the shared Panfrost shader cache. */
	mkdir("/private/var/db/hakios-metal-cache/mesa-cache", 0777);
	chmod("/private/var/db/hakios-metal-cache/mesa-cache", 0777);
	setenv("MESA_SHADER_CACHE_DIR", "/private/var/db/hakios-metal-cache/mesa-cache", 1);
	setenv("MESA_SHADER_CACHE_MAX_SIZE", "256M", 0);
	/* Panfrost's BO cache: keep a cached BO's CPU mapping until the BO is freed
	 * (tools/mesa/panfrost-mapping-cache.patch). CoreAnimation hands its offscreen
	 * surfaces back through the cache many times a second; without this every reuse
	 * maps the BO again. A boot environment HMC=0 still wins (overwrite = 0). */
	setenv("HMC", "1", 0);
	mesa.handle = dlopen("/redwood/lib/libhakiosair.dylib", RTLD_NOW);
	if (mesa.handle == NULL) {
		rw_print("no compiler library: %s\n", dlerror());
		return false;
	}
#if defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
	/* diag_start_xudaz */
	/* (gl1411 diagnostic) after the library's constructor has put its own fault handler in */
	rw_crash_install();
	/* diag_end_xudaz */
#endif
	*(void **)&mesa.device_open = dlsym(mesa.handle, "rwa_device_open");
	*(void **)&mesa.device_close = dlsym(mesa.handle, "rwa_device_close");
	*(void **)&mesa.device_name = dlsym(mesa.handle, "rwa_device_name");
	*(void **)&mesa.buffer_create = dlsym(mesa.handle, "rwa_buffer_create");
	*(void **)&mesa.buffer_map = dlsym(mesa.handle, "rwa_buffer_map");
	*(void **)&mesa.buffer_size = dlsym(mesa.handle, "rwa_buffer_size");
	*(void **)&mesa.buffer_destroy = dlsym(mesa.handle, "rwa_buffer_destroy");
	*(void **)&mesa.compute_create = dlsym(mesa.handle, "rwa_compute_create");
	*(void **)&mesa.compute_create_fc = dlsym(mesa.handle, "rwa_compute_create_fc");
	*(void **)&mesa.compute_destroy = dlsym(mesa.handle, "rwa_compute_destroy");
	*(void **)&mesa.texture_create = dlsym(mesa.handle, "rwa_texture_create");
	/* looked up like the rest but allowed to be absent, like drawing: whether the GPU is the Mali is the branch
	 * that decides, and a library without the call is one that only knows the Adreno's road */
	*(void **)&mesa.texture_from_surface = dlsym(mesa.handle, "rwa_texture_from_surface");
	/* (gl1269) optional: an older library falls back to the CPU copy-back */
	*(void **)&mesa.surface_target = dlsym(mesa.handle, "rwa_texture_surface_target");
	*(void **)&mesa.texture_write = dlsym(mesa.handle, "rwa_texture_write");
	*(void **)&mesa.texture_read = dlsym(mesa.handle, "rwa_texture_read");
	*(void **)&mesa.texture_resolve = dlsym(mesa.handle, "rwa_texture_resolve");
	*(void **)&mesa.texture_copy = dlsym(mesa.handle, "rwa_texture_copy");
	*(void **)&mesa.texture_generate_mipmaps = dlsym(mesa.handle, "rwa_texture_generate_mipmaps");
	*(void **)&mesa.texture_blit_rotated = dlsym(mesa.handle, "rwa_texture_blit_rotated");
	*(void **)&mesa.depth_read = dlsym(mesa.handle, "rwa_depth_read");
	rw_trace_mark_fn = (void (*)(const char *, ...)) dlsym(mesa.handle, "rwa_trace_mark");
	*(void **)&mesa.texture_destroy = dlsym(mesa.handle, "rwa_texture_destroy");
	*(void **)&mesa.sampler_create = dlsym(mesa.handle, "rwa_sampler_create");
	*(void **)&mesa.sampler_destroy = dlsym(mesa.handle, "rwa_sampler_destroy");
	*(void **)&mesa.dispatch = dlsym(mesa.handle, "rwa_dispatch");
	/* The argument-buffer calls, looked up but NOT required, for the reason drawing is
	 * not required: a library without them is a real state of this work, and the
	 * encoder says so when an application asks for one rather than the driver refusing
	 * to load. What must not happen is answering an encoder and then binding nothing,
	 * so -newArgumentEncoder... checks for these before it makes one. */
	*(void **)&mesa.dispatch_buffers = dlsym(mesa.handle, "rwa_dispatch_buffers");
	*(void **)&mesa.module_argbufs = dlsym(mesa.handle, "rwa_module_argbufs");
	*(void **)&mesa.argbuf_encode_buffer = dlsym(mesa.handle, "rwa_argbuf_encode_buffer");
	*(void **)&mesa.argbuf_encode_texture = dlsym(mesa.handle, "rwa_argbuf_encode_texture");
	*(void **)&mesa.argbuf_encode_sampler = dlsym(mesa.handle, "rwa_argbuf_encode_sampler");
	*(void **)&mesa.argbuf_encoded_members = dlsym(mesa.handle,
						       "rwa_argbuf_encoded_members");
	/* Drawing is looked up but not required: a compiler library that can compute and not
	 * yet draw is a real state of this work, and the driver says so when asked to draw
	 * rather than refusing to exist. */
	*(void **)&mesa.render_create = dlsym(mesa.handle, "rwa_render_create");
	*(void **)&mesa.render_create_fc = dlsym(mesa.handle, "rwa_render_create_fc");
	*(void **)&mesa.render_destroy = dlsym(mesa.handle, "rwa_render_destroy");
	*(void **)&mesa.render_draw = dlsym(mesa.handle, "rwa_render_draw");
	*(void **)&mesa.render_clear = dlsym(mesa.handle, "rwa_render_clear");
	*(void **)&mesa.render_clear_views = dlsym(mesa.handle, "rwa_render_clear_views");
	*(void **)&mesa.draw_prof_take = dlsym(mesa.handle, "rwa_draw_prof_take");
	g_draw_prof_take = mesa.draw_prof_take;
	*(void **)&mesa.device_flush = dlsym(mesa.handle, "rwa_device_flush");
	/* Depth likewise: a library that can draw and not test depth is a real state of
	 * this work, and -newDepthStencilStateWithDescriptor: says so when it is asked
	 * rather than the driver refusing to load. */
	*(void **)&mesa.depth_stencil_create = dlsym(mesa.handle, "rwa_depth_stencil_create");
	*(void **)&mesa.depth_stencil_destroy = dlsym(mesa.handle, "rwa_depth_stencil_destroy");
	*(void **)&mesa.finish = dlsym(mesa.handle, "rwa_finish");
	/* optional: a library without them keeps the old synchronous -commit */
	*(void **)&mesa.submit = dlsym(mesa.handle, "rwa_submit");
	*(void **)&mesa.fence_wait = dlsym(mesa.handle, "rwa_fence_wait");
	*(void **)&mesa.frame_begin = dlsym(mesa.handle, "rwa_frame_begin");
	*(void **)&mesa.function_constant_index = dlsym(mesa.handle, "rwa_function_constant_index");
	if (mesa.device_open == NULL || mesa.compute_create == NULL || mesa.dispatch == NULL ||
	    mesa.texture_create == NULL || mesa.sampler_create == NULL) {
		/* rwa_dispatch's arguments changed when textures were added to the contract, so
		 * an older library would be called with the wrong shape of argument and do
		 * something arbitrary. Refusing it outright is the only safe reading of a
		 * missing rwa_texture_create. */
		rw_print("the compiler library is missing calls the contract names, "
		         "so it is older than this driver and will not be used\n");
		dlclose(mesa.handle);
		mesa.handle = NULL;
		return false;
	}
	return true;
}

/* (gl1256) FUNCTION CONSTANTS FOR VECTORKIT'S MAP SHADERS.
 *
 * VectorKit loads its default.metallib from its bundle and asks for every map shader with
 * -newFunctionWithName:constantValues:pipelineLibrary:error:. On this port Apple's
 * _MTLLibrary sends that request to its nil compiler and returns nil before the air plug-in
 * sees the function. CoreAnimation instead relies on QuartzCore's pre-specialised
 * pipelinelib variants, and its library methods must stay exactly as Apple's: only the
 * library object that came from VectorKit's bundle gets a subclass here with the
 * specialization methods, so no other client's class or call path changes.
 */
struct rw_fc_value {
	uint32_t index;
	uint64_t bits;
};
static char rw_fc_key;
static pthread_mutex_t rw_vk_lib_lock = PTHREAD_MUTEX_INITIALIZER;

static const char *
rw_function_name(id function)
{
	NSString *name;

	if (function == nil || ![function respondsToSelector:sel_registerName("name")])
		return "?";
	name = ((NSString *(*)(id, SEL))objc_msgSend)(function, sel_registerName("name"));
	return name != nil ? [name UTF8String] : "?";
}

static const struct rw_fc_value *
rw_fc_get(id function, unsigned *count)
{
	NSData *data = function != nil ?
	    objc_getAssociatedObject(function, &rw_fc_key) : nil;

	if (data == nil || [data length] < sizeof(struct rw_fc_value)) {
		if (count != NULL)
			*count = 0;
		return NULL;
	}
	if (count != NULL)
		*count = (unsigned)([data length] / sizeof(struct rw_fc_value));
	return (const struct rw_fc_value *)[data bytes];
}

static void
rw_fc_append(NSMutableString *key, const char *tag, id function)
{
	unsigned count = 0;
	const struct rw_fc_value *values = rw_fc_get(function, &count);

	[key appendFormat:@"|%s=%u", tag, count];
	for (unsigned i = 0; i < count; i++)
		[key appendFormat:@",%u:%llx", values[i].index,
		 (unsigned long long)values[i].bits];
}

static bool
rw_fc_split(const struct rw_fc_value *values, unsigned count, uint32_t **index,
	    uint64_t **bits)
{
	*index = NULL;
	*bits = NULL;
	if (values == NULL || count == 0)
		return false;
	*index = malloc((size_t)count * sizeof(uint32_t));
	*bits = malloc((size_t)count * sizeof(uint64_t));
	if (*index == NULL || *bits == NULL) {
		free(*index);
		free(*bits);
		*index = NULL;
		*bits = NULL;
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		(*index)[i] = values[i].index;
		(*bits)[i] = values[i].bits;
	}
	return true;
}

/* Bytes of one MTLDataType in the ABI of setConstantValue:type:...: each scalar family
 * numbers its 1- to 4-lane types consecutively, and a 3-lane value's three lanes come
 * first whether the caller's container is packed or padded. Zero for what the front
 * end's one 64-bit word cannot carry.
 */
static unsigned
rw_fc_type_bytes(MTLDataType type)
{
	static const struct { unsigned first, scalar; } families[] = {
		{ MTLDataTypeFloat, 4 }, { MTLDataTypeHalf, 2 },
		{ MTLDataTypeInt, 4 }, { MTLDataTypeUInt, 4 },
		{ MTLDataTypeShort, 2 }, { MTLDataTypeUShort, 2 },
		{ MTLDataTypeChar, 1 }, { MTLDataTypeUChar, 1 },
		{ MTLDataTypeBool, 1 }, { MTLDataTypeLong, 8 },
		{ MTLDataTypeULong, 8 },
	};

	for (unsigned f = 0; f < sizeof(families) / sizeof(families[0]); f++)
		if ((unsigned)type >= families[f].first &&
		    (unsigned)type < families[f].first + 4)
			return ((unsigned)type - families[f].first + 1) * families[f].scalar;
	return 0;
}

/* A named constant's index: the function's own dictionary first, then the module's AIR
 * air.function_constants through libhakiosair. */
static bool
rw_fc_named_index(id function, NSDictionary *declared, NSString *name, unsigned *out)
{
	id constant = declared != nil && name != nil ? [declared objectForKey:name] : nil;

	if (constant != nil && [constant respondsToSelector:sel_registerName("index")]) {
		NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(constant,
		    sel_registerName("index"));

		if (idx <= 0xffffffffUL) {
			*out = (unsigned)idx;
			return true;
		}
	}
	if (name != nil && mesa.function_constant_index != NULL &&
	    [function respondsToSelector:sel_registerName("bitcodeData")]) {
		NSData *bitcode = ((NSData *(*)(id, SEL))objc_msgSend)(function,
		    sel_registerName("bitcodeData"));
		unsigned idx;

		if (bitcode != nil && [bitcode length] > 0 &&
		    mesa.function_constant_index([bitcode bytes], [bitcode length],
						 [name UTF8String], &idx)) {
			*out = idx;
			return true;
		}
	}
	return false;
}

static NSData *
rw_fc_from_values(id function, id values, bool verbose)
{
	NSMutableData *out = [[NSMutableData alloc] init];
	NSArray *indexed = nil, *named = nil;
	NSDictionary *declared = nil;
	SEL selIndexed = sel_registerName("newIndexedConstantArray");
	SEL selNamed = sel_registerName("newNamedConstantArray");
	bool ok = true;

	if (values == nil) {
		[out release];
		return nil;
	}
	/* These two private arrays are the complete view of the constants, including a copy
	 * made by a descriptor (a copied MTLFunctionConstantValues never calls the setters). */
	if (![values respondsToSelector:selIndexed] || ![values respondsToSelector:selNamed]) {
		[out release];
		return nil;
	}
	if ([function respondsToSelector:sel_registerName("functionConstantsDictionary")])
		declared = ((NSDictionary *(*)(id, SEL))objc_msgSend)(function,
		    sel_registerName("functionConstantsDictionary"));
	indexed = ((NSArray *(*)(id, SEL))objc_msgSend)(values, selIndexed);
	named = ((NSArray *(*)(id, SEL))objc_msgSend)(values, selNamed);
	for (unsigned group = 0; group < 2 && ok; group++) {
		NSArray *array = group ? named : indexed;

		if (array == nil)
			continue;
		for (id v in array) {
			MTLDataType type = MTLDataTypeNone;
			const void *bytes = NULL;
			unsigned index = 0, size;

			if (![v respondsToSelector:sel_registerName("dataType")] ||
			    ![v respondsToSelector:sel_registerName("data")]) {
				ok = false;
				break;
			}
			type = (MTLDataType)((NSUInteger (*)(id, SEL))objc_msgSend)(v,
			    sel_registerName("dataType"));
			bytes = ((const void *(*)(id, SEL))objc_msgSend)(v,
			    sel_registerName("data"));
			if (group == 0) {
				if (![v respondsToSelector:sel_registerName("index")]) {
					ok = false;
					break;
				}
				index = (unsigned)((NSUInteger (*)(id, SEL))objc_msgSend)(v,
				    sel_registerName("index"));
			} else {
				NSString *name = nil;

				if (![v respondsToSelector:sel_registerName("name")]) {
					ok = false;
					break;
				}
				name = ((NSString *(*)(id, SEL))objc_msgSend)(v,
				    sel_registerName("name"));
				if (![name isKindOfClass:[NSString class]] ||
				    !rw_fc_named_index(function, declared, name, &index)) {
					continue;
				}
			}
			size = rw_fc_type_bytes(type);
			if (bytes == NULL || size == 0 || size > sizeof(uint64_t)) {
				continue;
			}
			struct rw_fc_value value = { .index = index, .bits = 0 };

			memcpy(&value.bits, bytes, size);
			[out appendBytes:&value length:sizeof(value)];
		}
	}
	if (indexed != nil)
		[indexed release];
	if (named != nil)
		[named release];
	if (!ok) {
		[out release];
		return nil;
	}
	return out;
}

/* (gl1267) THE PHOTOS FUNCTION CONSTANTS, THE OTHER HALF OF THE EQUATION.
 *
 * gl1266 sent PhotosUICore's constantValues calls to rw_vk_make_function, which
 * builds the function from the library's PLAIN newFunctionWithName:. That
 * function's bitcodeData is the unspecialised AIR: PhotosUICore's fragment_main
 * takes metal::array<texture2d,3>/texture3d arguments as generic pointers and
 * copies them with llvm.memcpy, and the air frontend refuses the load through
 * that texture pointer (block 0, instruction 13, opcode 17). The pipeline was
 * refused and Photos aborted (SIGABRT).
 *
 * gl1265's Apple original implementation returned a function whose bitcodeData
 * the frontend can translate (the constants specialisation removes that path),
 * but the constants themselves never reached our compiler, so shader_flags was
 * zero and the ARGB->RGBA conversion was skipped (the colour shift).
 *
 * So for Photos callers: let Apple's original method build the specialised
 * function, then decode the same MTLFunctionConstantValues into our
 * rw_fc_value array and attach it to that function for rwa_render_create_fc.
 * Only if Apple's original returns nil does the plain path stand in. VectorKit
 * keeps its old path, CoreAnimation and everything else stay on Apple's.
 */
static const char *
rw_image_name(void *address)
{
	Dl_info info;

	if (address == NULL || dladdr(address, &info) == 0 || info.dli_fname == NULL)
		return "?";
	return info.dli_fname;
}

static bool
rw_image_is_vectorkit(void *address)
{
	Dl_info info;

	if (address == NULL || dladdr(address, &info) == 0 || info.dli_fname == NULL)
		return false;
	return strstr(info.dli_fname, "VectorKit.framework") != NULL;
}

static bool
rw_image_is_photos(void *address)
{
	Dl_info info;

	if (address == NULL || dladdr(address, &info) == 0 || info.dli_fname == NULL)
		return false;
	static const char *const images[] = {
		"PhotosUICore.framework",
		"PhotosUIPrivate.framework",
		"Photos.framework",
		"PhotosUI.framework",
		"PhotosUIApps.framework",
		"PhotoLibraryServices.framework",
		"MobileSlideShow.app",
	};
	for (size_t i = 0; i < sizeof(images) / sizeof(images[0]); i++)
		if (strstr(info.dli_fname, images[i]) != NULL)
			return true;
	return false;
}

static void
rw_fc_attach_photos(id function, id values, void *caller, NSString *name)
{
	NSData *constants;

	(void) caller;
	(void) name;
	if (function == nil || values == nil)
		return;
	constants = rw_fc_from_values(function, values, true);
	if (constants != nil && [constants length] > 0)
		objc_setAssociatedObject(function, &rw_fc_key, constants,
					 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	[constants release];
}

/* A VectorKit function: the library's plain _MTLFunction from the AIR, with the values
 * it was specialized with attached for the pipeline compiler. The pipeline library is
 * Apple-GPU machine code and is ignored, as the plain path already does.
 */
static id
rw_vk_make_function(id library, NSString *name, id values, NSError **error)
{
	id function;
	NSData *constants = nil;

	if (error != NULL)
		*error = nil;
	if (name == nil)
		return nil;
	function = ((id (*)(id, SEL, NSString *))objc_msgSend)(library,
	    sel_registerName("newFunctionWithName:"), name);
	if (function == nil) {
		return nil;
	}
	if (values != nil) {
		constants = rw_fc_from_values(function, values, false);
		if (constants != nil && [constants length] > 0)
			objc_setAssociatedObject(function, &rw_fc_key, constants,
						 OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		[constants release];
	}
	return function;
}

static id
rw_vk_fn_values(id self, SEL cmd, NSString *name, id values, NSError **error)
{
	(void)cmd;
	return rw_vk_make_function(self, name, values, error);
}

static id
rw_vk_fn_values_pipeline(id self, SEL cmd, NSString *name, id values, id pipelineLibrary,
			 NSError **error)
{
	(void)cmd;
	(void)pipelineLibrary;
	return rw_vk_make_function(self, name, values, error);
}

static void
rw_vk_fn_values_async(id self, SEL cmd, NSString *name, id values,
		      void (^handler)(id, NSError *))
{
	NSError *error = nil;
	id function;

	(void)cmd;
	function = rw_vk_make_function(self, name, values, &error);
	if (handler != NULL)
		handler(function, error);
}

static bool
rw_bundle_is_vectorkit(NSBundle *bundle)
{
	NSString *identifier, *path;

	if (bundle == nil)
		return false;
	identifier = [bundle bundleIdentifier];
	if (identifier != nil && [identifier isEqualToString:@"com.apple.VectorKit"])
		return true;
	path = [bundle bundlePath];
	return path != nil && [path rangeOfString:@"VectorKit.framework"].location != NSNotFound;
}

/* Give one VectorKit library object a subclass with the specialization methods; every
 * other library, CoreAnimation's included, keeps Apple's class and methods untouched. */
static void
rw_vector_library_subclass(id library, const char *why)
{
	static Class vk_subclass;
	static Class vk_base;
	Class base, sub;
	char name[64];
	static unsigned serial;

	if (library == nil)
		return;
	pthread_mutex_lock(&rw_vk_lib_lock);
	base = object_getClass(library);
	if (vk_subclass != Nil && base == vk_subclass) {
		pthread_mutex_unlock(&rw_vk_lib_lock);
		return;
	}
	if (vk_subclass == Nil || base != vk_base) {
		snprintf(name, sizeof(name), "HakiosVectorKitLibrary%u", ++serial);
		sub = objc_allocateClassPair(base, name, 0);
		if (sub == Nil) {
			pthread_mutex_unlock(&rw_vk_lib_lock);
			return;
		}
		class_addMethod(sub, sel_registerName("newFunctionWithName:constantValues:error:"),
				(IMP)rw_vk_fn_values, "@@:@@^@");
		class_addMethod(sub,
				sel_registerName("newFunctionWithName:constantValues:pipelineLibrary:error:"),
				(IMP)rw_vk_fn_values_pipeline, "@@:@@@^@");
		class_addMethod(sub,
				sel_registerName("newFunctionWithName:constantValues:completionHandler:"),
				(IMP)rw_vk_fn_values_async, "v@:@@@?");
		objc_registerClassPair(sub);
		vk_subclass = sub;
		vk_base = base;
	}
	object_setClass(library, vk_subclass);
	pthread_mutex_unlock(&rw_vk_lib_lock);
}

/* (gl1257) A library whose function names carry VectorKit/Alloy shader names belongs to
 * the map renderer even when its bundle/path/caller were not recognised. */
static bool
rw_library_looks_vectorkit(id library)
{
	SEL sel_names = sel_registerName("functionNames");
	NSArray *names;

	if (library == nil || ![library respondsToSelector:sel_names])
		return false;
	names = ((NSArray *(*)(id, SEL))objc_msgSend)(library, sel_names);
	if (![names isKindOfClass:[NSArray class]])
		return false;
	for (NSString *n in names) {
		const char *s;

		if (![n isKindOfClass:[NSString class]])
			continue;
		s = [n UTF8String];
		if (s != NULL && (strncmp(s, "DaVinci::", 9) == 0 ||
				  strstr(s, "ground_pbr") != NULL))
			return true;
	}
	return false;
}

/* (gl1257) One line for every library the device is asked for: which entry point, who
 * called it, what it named, and what class came back. VectorKit is recognised by any of
 * bundle, path, caller image or function names, so a library built through an entry not
 * covered above still gets the specialization subclass. */
static void
rw_library_created(const char *entry, id library, NSString *detail, void *caller,
		   bool extra_vk)
{
	Dl_info info;
	const char *image = "?";
	bool vk = extra_vk;

	if (caller != NULL && dladdr(caller, &info) != 0 && info.dli_fname != NULL) {
		image = info.dli_fname;
		if (strstr(image, "VectorKit.framework") != NULL)
			vk = true;
	}
	if (detail != nil &&
	    [detail rangeOfString:@"VectorKit.framework"].location != NSNotFound)
		vk = true;
	if (rw_library_looks_vectorkit(library))
		vk = true;
	if (library != nil && vk)
		rw_vector_library_subclass(library, entry);
}

/* (gl1257) CALLER-GATED FALLBACK ON APPLE'S _MTLLibrary.
 *
 * gl1256 only subclassed the library returned by newDefaultLibraryWithBundle:error: and
 * newLibraryWithData:error:, and its log showed neither of them was reached for Maps. A
 * library created through any other entry keeps Apple's class, so the constant methods on
 * _MTLLibrary are replaced here instead: every call whose return address is outside
 * VectorKit.framework goes straight to Apple's original implementation, and only a
 * VectorKit caller gets the specialization path. CoreAnimation and every other client's
 * calls are therefore unchanged. */
static void *rw_lib_orig_fn_values;
static void *rw_lib_orig_fn_values_pipeline;
static void *rw_lib_orig_fn_values_async;

static id
rw_lib_fn_values(id self, SEL cmd, NSString *name, id values, NSError **error)
{
	void *caller = __builtin_return_address(0);

	if (rw_image_is_vectorkit(caller))
		return rw_vk_make_function(self, name, values, error);
	if (rw_image_is_photos(caller)) {
		id function = ((id (*)(id, SEL, NSString *, id, NSError **))
		    rw_lib_orig_fn_values)(self, cmd, name, values, error);

		if (function != nil) {
			rw_fc_attach_photos(function, values, caller, name);
			return function;
		}
		return rw_vk_make_function(self, name, values, error);
	}
	return ((id (*)(id, SEL, NSString *, id, NSError **))rw_lib_orig_fn_values)(
	    self, cmd, name, values, error);
}

static id
rw_lib_fn_values_pipeline(id self, SEL cmd, NSString *name, id values, id pipelineLibrary,
			  NSError **error)
{
	void *caller = __builtin_return_address(0);

	if (rw_image_is_vectorkit(caller))
		return rw_vk_make_function(self, name, values, error);
	if (rw_image_is_photos(caller)) {
		id function = ((id (*)(id, SEL, NSString *, id, id, NSError **))
		    rw_lib_orig_fn_values_pipeline)(self, cmd, name, values, pipelineLibrary,
						    error);

		if (function != nil) {
			rw_fc_attach_photos(function, values, caller, name);
			return function;
		}
		return rw_vk_make_function(self, name, values, error);
	}
	return ((id (*)(id, SEL, NSString *, id, id, NSError **))
	    rw_lib_orig_fn_values_pipeline)(self, cmd, name, values, pipelineLibrary, error);
}

static void
rw_lib_fn_values_async(id self, SEL cmd, NSString *name, id values,
		       void (^handler)(id, NSError *))
{
	void *caller = __builtin_return_address(0);

	if (rw_image_is_vectorkit(caller)) {
		rw_vk_fn_values_async(self, cmd, name, values, handler);
		return;
	}
	if (rw_image_is_photos(caller)) {
		NSError *error = nil;
		id function = ((id (*)(id, SEL, NSString *, id, NSError **))
		    rw_lib_orig_fn_values)(self, cmd, name, values, &error);

		if (function != nil)
			rw_fc_attach_photos(function, values, caller, name);
		else
			function = rw_vk_make_function(self, name, values, &error);
		if (handler != NULL)
			handler(function, error);
		return;
	}
	((void (*)(id, SEL, NSString *, id, void (^)(id, NSError *)))
	    rw_lib_orig_fn_values_async)(self, cmd, name, values, handler);
}

static void
ensure_library_constants(void)
{
	static int tried;
	static int notes;
	Class lib;
	Method m;
	int installed = 0;

	if (tried)
		return;
	lib = objc_lookUpClass("_MTLLibrary");
	if (lib == NULL)
		return;
	tried = 1;
	m = class_getInstanceMethod(lib,
	    sel_registerName("newFunctionWithName:constantValues:error:"));
	if (m != NULL) {
		rw_lib_orig_fn_values = (void *)method_getImplementation(m);
		method_setImplementation(m, (IMP)rw_lib_fn_values);
		installed |= 1;
	}
	m = class_getInstanceMethod(lib,
	    sel_registerName("newFunctionWithName:constantValues:pipelineLibrary:error:"));
	if (m != NULL) {
		rw_lib_orig_fn_values_pipeline = (void *)method_getImplementation(m);
		method_setImplementation(m, (IMP)rw_lib_fn_values_pipeline);
		installed |= 2;
	}
	m = class_getInstanceMethod(lib,
	    sel_registerName("newFunctionWithName:constantValues:completionHandler:"));
	if (m != NULL) {
		rw_lib_orig_fn_values_async = (void *)method_getImplementation(m);
		method_setImplementation(m, (IMP)rw_lib_fn_values_async);
		installed |= 4;
	}
}

/*
 * Say a thing once, per place that says it.
 *
 * Every method of this driver that declines to do something is called by a daemon that will
 * call it again on the next frame, so a line per call buries the log that matters and a
 * silent return tells us nothing at all. One line the first time a site is reached is what
 * names the feature the system actually wanted -- which is the whole value of answering
 * "no" instead of being absent: an absent selector aborts the daemon and says nothing, an
 * answer that refuses keeps it running AND leaves its name in the log.
 *
 * And it is flushed, because the measurement says it has to be: searching every log in
 * `logs/` for four different RW_ONCE strings -- the GPU priority, the one ring, the texture
 * view, the resource ID -- finds them **zero** times, while plain printf lines from these
 * same files are in every boot. The processes that reach these sites are the ones that then
 * abort (backboardd aborted 43 times in logs/214841-run.log), and stdio to a console is
 * block-buffered, so a line written and not flushed dies with the process. That is a
 * suspicion with evidence rather than a proof -- the sites may also simply never have been
 * reached -- and the flush is what makes the next boot able to tell the two apart: a line
 * that is now still missing was never reached. One flush per site per process costs nothing;
 * a diagnostic that has never once been seen costs the whole point of writing it.
 */
#define RW_ONCE(...)							\
	do {								\
		static BOOL rw_said_;					\
									\
		if (!rw_said_) {					\
			rw_said_ = YES;					\
			rw_print(__VA_ARGS__);				\
		}							\
	} while (0)

/*
 * A sentence that is true every time it is reached and says nothing new after the first: print
 * it, then only on powers of two, carrying the count. The window server asks this driver for a
 * two-plane YCbCr drawable 862 times in a boot, and 862 identical lines pushed the rest of that
 * boot out of the loader's log, which keeps the first 256 KB and the last megabyte. A refusal
 * that drowns the evidence of what it refused is a worse instrument than a quiet one.
 */
#define RW_AGAIN(...)							\
	do {								\
		static unsigned long rw_times_;				\
									\
		if ((++rw_times_ & (rw_times_ - 1)) == 0) {		\
			rw_print(__VA_ARGS__);				\
			if (rw_times_ > 1) {				\
				rw_print("  ... and that is the %lu'th "\
					 "time\n", rw_times_);		\
			}						\
		}							\
	} while (0)

/* The private base class. Only what is used of it is declared, and nothing of its layout.
 * -init is its own (its method list has it); -initWithAcceleratorPort: is abstract there,
 * which is precisely the invitation this file accepts. */
@interface _MTLDevice : NSObject
- (instancetype)init;
/* (gl1257) every library entry point of Apple's base device */
- (id)newDefaultLibrary;
- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error;
- (id)newLibraryWithFile:(NSString *)filepath error:(NSError **)error;
- (id)newLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (id)newLibraryWithData:(NSData *)data error:(NSError **)error;
@end

/* The private bases this driver stands on. Only what is used of each is declared, and
 * nothing of any layout. The designated initialisers are the ones Apple's own driver sends
 * to super (read out of IOGPUMetalCommandQueue 0x1ec16da90, IOGPUMetalCommandEncoder
 * 0x1ec171d14 and AGXA11FamilyComputePipeline 0x2092477e0), which is a better authority
 * than a guess at what an init of this kind ought to be called. */
@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue
	   retainedReferences:(BOOL)retained
	 synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
/* Declared because it is CALLED: that initialiser retains the command buffer and this is the
 * only thing that gives it back (see -[HakiosMetalRenderEncoder endEncoding]). */
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/*
 * The depth/stencil state's base class, and it is one of the good ones: everything but four
 * methods is Apple's and works for us. Read out of the cache the way the rest of this driver
 * was (tools/metal/absmeth.py over `_MTLDepthStencilState`, 10 selectors):
 *
 *   - -initWithDevice:depthStencilDescriptor: (0x181a29b38) is REAL and is the designated
 *     initialiser. It validates the descriptor field by field -- depthCompareFunction and
 *     each face's stencilCompareFunction, stencilFailureOperation, depthFailureOperation and
 *     depthStencilPassOperation are each compared against 8 and reported through
 *     MTLReportFailure when out of range -- then sends `init` to super
 *     (objc_msgSendSuper2), retains the device into _device and copies the descriptor's
 *     label into _label. It also asserts isKindOfClass: on both arguments (_MTLDevice for
 *     the device, MTLDepthStencilDescriptorInternal for the descriptor) and REPORTS rather
 *     than refuses: the failure paths branch back into the chain and the object is built
 *     either way.
 *   - -device and -label are ivar reads, so they work once that initialiser has run;
 *     -description, -formattedDescription: and -dealloc are Apple's.
 *   - -readsDepth, -writesDepth, -readsStencil, -writesStencil (0x181b1b5e0 and its three
 *     neighbours) are two-instruction NIL-STUBS: they answer NO. Those four are the whole of
 *     <MTLDepthStencilStateSPI> beyond the public protocol, and for a state that does write
 *     depth, NO is a false statement about this object -- so they are the four this driver
 *     overrides, out of the descriptor it was given.
 */
@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id)device depthStencilDescriptor:(id)descriptor;
@end

/* The sampler has a real base class that owes its protocol nothing, and the initialiser
 * AGXA11FamilySampler sends to super (0x20930f0f0 -> 0x181a2d414). */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/*
 * The one struct Metal reads out of a device by raw pointer, and the one answer on this
 * device that cannot be a refusal. Nothing here is guessed: the name and all three field
 * types are Apple's own, out of the type encoding MTLDeviceSPI records for the method
 * (`tools/metal/protometh.py`, joined to `absmeth.py` by implementation address):
 *
 *     -targetDeviceInfo    r^{MTLTargetDeviceArch=QI*}16@0:8
 *
 * so this declaration makes our method's recorded encoding the same string as Apple's,
 * rather than a `^v` that happens to pass in the same register. Which field means what was
 * read separately, off the readers -- see -targetDeviceInfo.
 */
struct MTLTargetDeviceArch {
	uint64_t target;      /* +0x00: nothing on this path reads it; Apple's own branch writes 0 */
	uint32_t version;     /* +0x08: the second half of MTLCompilerCache::Version{1, version} */
	char *name;           /* +0x10: formatted into "<pipelinelib>/pipelines.%s", never nil */
};

/* The offsets are the point of the struct, so they are checked rather than trusted: 0x10 is
 * the offset in the instruction that crashed without this answer. */
_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, version) == 0x8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 0x10,
	       "Metal reads the name at +0x10 (0x181a3ca3c) and the version at +0x8");

/* (gl1420) MTLEvent and MTLSharedEvent: a 64-bit value that command buffers signal when
 * they complete and wait for before they run, and that the processor may read, set and
 * listen to (a shared event). WebKit's ANGLE Metal backend tracks its swapchain frames
 * with an MTLSharedEvent (signal on completion, wait before reusing a frame); with the
 * event methods empty the signal never arrived and every frame after the third waited
 * out the 5 s timeout of -waitUntilSignaledValue:timeoutMS:. One class serves both:
 * an MTLEvent is a shared event no one shares. A handle for another process is not
 * served (the value lives in this process alone). */
@interface HakiosMetalEvent : NSObject <MTLSharedEvent> {
	id<MTLDevice> _device;
	NSString *_label;
	uint64_t _value;                     /* under _lock */
	NSCondition *_lock;
	NSMutableArray *_listeners;          /* { value, listener, block }, under _lock */
}
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (void)hakiosSignal:(uint64_t)value;
- (BOOL)hakiosReached:(uint64_t)value;
- (void)hakiosWaitFor:(uint64_t)value;
@end

@implementation HakiosMetalEvent
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_lock = [[NSCondition alloc] init];
		_listeners = [[NSMutableArray alloc] init];
	}
	return self;
}
- (void)dealloc
{
	[_listeners release];
	[_lock release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[label retain];
	[_label release];
	_label = label;
}
- (uint64_t)signaledValue
{
	uint64_t v;

	[_lock lock];
	v = _value;
	[_lock unlock];
	return v;
}
- (void)setSignaledValue:(uint64_t)value { [self hakiosSignal:value]; }

/* the value set (a completing command buffer's signal, or the processor's), the waiters
 * woken, and every listener whose value it reaches called on its own dispatch queue, once */
- (void)hakiosSignal:(uint64_t)value
{
	@autoreleasepool {
		NSMutableArray *due = [NSMutableArray array];
		NSArray *snapshot;

		[_lock lock];
		_value = value;
		snapshot = [[_listeners copy] autorelease];
		for (NSArray *l in snapshot) {
			if ([[l objectAtIndex:0] unsignedLongLongValue] <= value) {
				[due addObject:l];
				[_listeners removeObject:l];
			}
		}
		[_lock broadcast];
		[_lock unlock];
		for (NSArray *l in due) {
			MTLSharedEventListener *listener = [l objectAtIndex:1];
			MTLSharedEventNotificationBlock block = [l objectAtIndex:2];
			dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;

			[self retain];
			dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
				@autoreleasepool {
					block((id<MTLSharedEvent>)self, value);
					[self release];
				}
			});
		}
	}
}
- (BOOL)hakiosReached:(uint64_t)value
{
	return [self signaledValue] >= value;
}
- (void)hakiosWaitFor:(uint64_t)value
{
	[_lock lock];
	while (_value < value) {
		[_lock wait];
	}
	[_lock unlock];
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
	@autoreleasepool {
		BOOL now;

		if (block == nil) {
			return;
		}
		[_lock lock];
		now = _value >= value;
		if (!now) {
			[_listeners addObject:@[ @(value), listener != nil ? (id)listener : (id)[NSNull null], [[block copy] autorelease] ]];
		}
		[_lock unlock];
		if (now) {
			dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;
			const uint64_t v = [self signaledValue];
			MTLSharedEventNotificationBlock copied = [[block copy] autorelease];

			[self retain];
			dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
				@autoreleasepool {
					copied((id<MTLSharedEvent>)self, v);
					[self release];
				}
			});
		}
	}
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
	@autoreleasepool {
		NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
		BOOL reached;

		[_lock lock];
		while (_value < value && [_lock waitUntilDate:until]) {
		}
		reached = _value >= value;
		[_lock unlock];
		return reached;
	}
}
- (id)newSharedEventHandle
{
	RW_ONCE("newSharedEventHandle: a handle for another process is not served (the value lives in this process alone); returning nil\n");
	return nil;
}
@end

@interface HakiosMetalDevice : _MTLDevice {
	io_service_t _acceleratorService;   /* the IOAcceleratorES service Metal handed us */
	io_connect_t _gpu;                  /* this port's own gpu client, or IO_OBJECT_NULL */
	struct rwa_device *_mesa;           /* Mesa's screen and context, or NULL */
	BOOL _assertions;                   /* Metal's own assertion switch, stored for it */
	struct MTLTargetDeviceArch _target;     /* answered by pointer; see -targetDeviceInfo */
	char _targetName[96];               /* the bytes _target.name points at, inside the object */
	/* (hakios, async) arena buffers returned by completed command buffers, for reuse */
	id _arenaCache[4];
	NSUInteger _arenaCacheSize[4];
	unsigned _arenaCacheCount;
	pthread_mutex_t _poolLock;
	/* (hakios, async) the completion thread: it waits for the fence of the one command
	 * buffer in flight and delivers its handlers as soon as the GPU is done. */
	pthread_mutex_t _fenceLock;
	pthread_cond_t _fenceCond;
	pthread_t _fenceThread;
	BOOL _fenceInit, _fenceStop, _fenceThreadStarted;
	BOOL _fenceTold;
	id _fenceCB;
	/* (gl1255) async commits from several threads, one at a time: wait-idle -> submit -> fence */
	pthread_mutex_t _asyncSubmitLock;
}
/* Not part of any Metal protocol: how this driver's own objects reach the compiler. */
- (struct rwa_device *)mesaDevice;
/* and the argument encoder of one function's `[[buffer(n)]]` set, which the method this
 * driver installs into Metal's own _MTLFunction forwards to (the end of this file says
 * why it has to): the layout is read out of the function's own bitcode, which is the one
 * thing Metal has here and its reflection has not. */
- (id)hakiosArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index;
/* (hakios, async) arena buffers of completed command buffers, kept for reuse */
- (id)hakiosTakeArena:(NSUInteger *)size;
- (void)hakiosReturnArena:(id)arena size:(NSUInteger)size;
- (BOOL)hakiosAsync;
- (BOOL)hakiosEnsureFenceThread;
- (void)hakiosLockAsyncSubmit;
- (void)hakiosUnlockAsyncSubmit;
- (BOOL)hakiosStartFenceFor:(id)cb;
- (id)hakiosCurrentFenceCB;
- (void)hakiosWaitFenceIdle;
- (void)hakiosFenceThreadMain;
- (BOOL)hakiosWaitFenceForPending:(const char *)why size:(size_t)size;
@end

/* Declaring the protocol is the gate both assertions in MTLAddDevice read. Done at +load
 * for the bundle case (Metal loads us, so Metal is already there) and again before the
 * first use, because a library can also be brought in by hand, before Metal. */
static void
ensure_spi(Class cls)
{
	Protocol *spi = objc_getProtocol("MTLDeviceSPI");

	if (spi == NULL) {
		rw_print("MTLDeviceSPI is not in this process yet; "
		         "MTLAddDevice would abort\n");
		return;
	}
	if (!class_conformsToProtocol(cls, spi) && !class_addProtocol(cls, spi)) {
		rw_print("class_addProtocol(MTLDeviceSPI) refused\n");
	}
	/* and the one method of Metal's OWN function class this driver has to answer: it is
	 * installed here for the same reason the protocol is declared here, and the whole of
	 * why it is installed at all is at the end of this file. */
	ensure_function_encoder();
	ensure_library_constants();
}

/* One request of this port's own gpu client, shaped like the msm ioctl it stands for
 * (iokit/Kernel/hakios.gpu.cpp: kMsmGetParam = 0x40, struct msm_param). The parameters
 * worth asking for are 0x03 CHIP_ID (with the speed bin in the high half), 0x02 GMEM_SIZE
 * and 0x04 MAX_FREQ. Mesa reaches the same client the same way. */
static bool
gpu_param(io_connect_t gpu, uint32_t which, uint64_t *value)
{
	struct {
		uint32_t pipe, param;
		uint64_t value;
		uint32_t len, pad;
	} request = { .pipe = 0, .param = which, .value = 0, .len = 0, .pad = 0 };
	size_t size = sizeof(request);

	if (gpu == IO_OBJECT_NULL) {
		return false;
	}
	if (IOConnectCallStructMethod(gpu, 0x40, &request, sizeof(request), &request,
				      &size) != KERN_SUCCESS) {
		return false;
	}
	*value = request.value;
	return true;
}

/* The kernel's gpu interface, by the numbers its own header gives
 * (iokit/Kernel/hakios.gpu.cpp). */
enum {
	kDrmGemClose  = 0x09,
	kMsmGetParam  = 0x40,
	kMsmGemNew    = 0x42,
	kMsmGemInfo   = 0x43,
};
#define MSM_INFO_GET_IOVA  1

struct gem_new   { uint64_t size; uint32_t flags, handle; };
struct gem_info  { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct gem_close { uint32_t handle, pad; };

#define RW_MAX_BUFFERS 32

@class HakiosMetalCommandQueue;
@class HakiosMetalWork;

@interface HakiosMetalComputePipeline : _MTLComputePipelineState {
	HakiosMetalDevice *_owner;
	struct rwa_compute *_compute;
	struct rwa_compute_info _info;
}
@end

/* One recorded dispatch. Metal's rule is that nothing runs until the command buffer is
 * committed, so an encoder records and the command buffer runs; dispatching at encode time
 * would be less code and would quietly reorder work. */
@interface HakiosMetalComputePipeline (HakiosMetalInternal)
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor;
- (struct rwa_compute *)compute;
@end

@interface HakiosMetalCommandQueue : _MTLCommandQueue
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor;
@end

@interface HakiosMetalCommandBuffer : _MTLCommandBuffer
- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue;
- (void)recordWork:(HakiosMetalWork *)work;
- (id)device;
- (id)hakiosArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)hakiosDeliverScheduledOnly;
- (void)hakiosDeliverCompletedOnly;
- (void)hakiosSignalEvents;
- (void)hakiosFinishWithOK:(BOOL)ok why:(const char *)why;
- (void)hakiosFenceDoneWithOK:(BOOL)ok why:(const char *)why;
@end

@interface HakiosMetalComputeEncoder : _MTLCommandEncoder
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

/* (gl1191) CoreAnimation asks the command buffer for a blit encoder for its backdrop
 * snapshot/copy operations; returning nil dropped those copies.  This one performs the
 * common copies on the processor through the library's texture read/write calls. */
@interface HakiosMetalBlitCommandEncoder : _MTLCommandEncoder
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer;
@end

@interface HakiosMetalRenderEncoder : _MTLCommandEncoder
- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
				  descriptor:(id)descriptor;
/* Every form of every draw method records through this one, indexed or not: the thirteen
 * lines that copy the encoder's state into the work item are the same either way, and two
 * copies of them are how one form ends up carrying state the other does not. */
- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance;
@end

@interface HakiosMetalRenderPipeline : _MTLRenderPipelineState {
	HakiosMetalDevice *_owner;
	struct rwa_render *_render;
	struct rwa_render_info _info;
	char _label[80];           /* the descriptor's label, for the diagnostics */
	char _frag[80];            /* (metal 150) the fragment function's name, for the diagnostics */
	char _vert[80];            /* (hakios, metal 261) the vertex function's name, for the same */
}
- (struct rwa_render *)render;
- (const char *)labelString;
- (const char *)fragmentName;
- (const char *)vertexName;
/* Not part of any Metal protocol: whether this pipeline's fragment shader stores to
 * [[depth]], which only whoever read the shader knows. A pass without a depth attachment
 * drops those writes -- Metal's own behaviour -- and a draw that says so is the difference
 * between a measurement and a colour attachment holding its clear value. */
- (BOOL)writesDepth;
/* Which buffer indices this pipeline's vertex stage FETCHES ATTRIBUTES from, one bit
 * each, and how many slots that covers. Metal has ONE table behind
 * -setVertexBuffer:offset:atIndex: and both the vertex descriptor's layouts and the
 * stage's [[buffer(n)]] arguments read out of it, so the encoder cannot know which an
 * index is until it knows the pipeline -- and this is what the draw splits the table
 * with. Zero for a stage that fetches nothing, which is every pipeline this driver drew
 * before the layout existed. */
- (unsigned)vertexStreamMask;
- (unsigned)vertexStreamCount;
/* And the element array the compiler library built out of the descriptor and the module's
 * own interface: how many, and which Metal [[attribute(n)]] each one is. The order is the
 * shader's driver_location order and not Metal's attribute order (docs/metal.md 10.44), so
 * these two are the only way a caller can read that mapping back instead of trusting it --
 * which is what metal_drv_test --draw-attrib prints beside its pixels. Not part of any
 * Metal protocol; Metal's own pipeline reflection would report the same thing. */
- (unsigned)vertexElementCount;
- (unsigned)vertexElementAttribute:(unsigned)index;
@end

@interface HakiosMetalWork : NSObject {
@public
	HakiosMetalComputePipeline *pipeline;
	HakiosMetalRenderPipeline *render;      /* set instead for a draw */
	id color[8];
	unsigned colorCount;
	float clearColor[4];
	BOOL clears;
	/* (gl1150) every colour attachment's own loadAction (0 DontCare, 1 Load, 2 Clear)
	 * and clear colour; attachment 0's are the two fields above. */
	unsigned attachLoad[8];
	float attachClear[8][4];
	/* (gl1261) the encoder's blend colour at the time the draw was recorded */
	float blendColor[4];
	/* the depth/stencil attachment of the pass, its two load actions and the state
	 * bound when the draw was encoded. Separate flags per aspect because Metal keeps
	 * two attachment descriptors over one texture and a pass that clears the depth and
	 * keeps the stencil is ordinary. */
	id depth;
	id depthStencilState;
	float clearDepth;
	unsigned clearStencil;
	BOOL clearsDepth, clearsStencil;
	unsigned stencilReference[2];
	float depthRange[2];
	BOOL hasDepthRange;
	unsigned primitive, vertexStart, vertexCount;
	/* the index buffer of an indexed draw and the three numbers that come with it in
	 * the same Metal call; indexBuffer nil is -drawPrimitives:, and then vertexCount
	 * counts vertices rather than indices */
	id indexBuffer;
	unsigned indexType;
	size_t indexBufferOffset;
	int baseVertex;
	unsigned instanceCount, baseInstance;
	id vertexBuffers[RW_MAX_BUFFERS];
	size_t vertexBufferOffsets[RW_MAX_BUFFERS];
	unsigned vertexBufferCount;
	id buffers[RW_MAX_BUFFERS];
	/* Metal's own `offset:` for each of them, which until argument buffers existed was
	 * refused at the encoder as unimplemented. It is RECORDED here and judged at the
	 * draw instead, because which indices may carry one is the pipeline's answer: a
	 * member of an argument buffer has its own offset and a buffer argument still has
	 * none. */
	size_t bufferOffsets[RW_MAX_BUFFERS];
	id textures[RW_MAX_BUFFERS];
	id samplers[RW_MAX_BUFFERS];
	/* (gl1260) the vertex stage's textures and samplers (GlyphWithNormalHalo samples
	 * floatBufferTexture in its vertex shader) */
	id vertexTextures[RW_MAX_BUFFERS];
	id vertexSamplers[RW_MAX_BUFFERS];
	unsigned count, textureCount, samplerCount;
	unsigned vertexTextureCount, vertexSamplerCount;
	unsigned groups[3], size[3];
	/* (hakios) the encoder's scissor for this draw: x, y, width, height, or hasScissor 0 */
	int32_t scissor[4];
	BOOL hasScissor;
	/* (gl1406) the encoder's cull mode and winding at the time the draw was recorded */
	unsigned cullMode, frontFacing;
	/* (gl1191) a blit operation recorded between draws, run at commit in order */
	BOOL isBlit;
	/* (gl1263) an MSAA resolve recorded at endEncoding, run at commit in order AFTER the
	 * pass's draws (it used to run immediately at encode time, before any draw had run) */
	BOOL isResolve;
	/* (gl1419) a clear-only pass (load actions clear, no draw), recorded at endEncoding */
	BOOL isClearOnly;
	unsigned blitOp;
	id blitA, blitB;
	NSUInteger blitSrcSlice, blitSrcLevel, blitDstSlice, blitDstLevel;
	MTLOrigin blitSrcOrigin, blitDstOrigin;
	MTLSize blitSize;
	NSUInteger blitSrcOffset, blitSrcRow, blitSrcImage;
	NSUInteger blitDstOffset, blitDstRow, blitDstImage;
	NSUInteger blitLen;
	uint8_t blitValue;
}
@end

@interface HakiosMetalTexture : _MTLResource {
	HakiosMetalDevice *_owner;
	struct rwa_texture *_texture;
	struct rwa_texture_shape _shape;
	unsigned _surfaceID;       /* the IOSurface it was imported from, 0 for a texture of its own (diagnostics) */
	void *_surface;            /* (hakios, metal 143) the IOSurface itself, for -iosurface */
	NSUInteger _surfacePlane;  /* and the plane it was asked for */
	int _responsibleProcess;   /* as on the buffer: accounting, not behaviour */
	/* (gl1191) A render-target IOSurface whose row pitch panfrost refused (CA's
	 * offscreen 1125x2436 surfaces have 4512 bytes a row, not 64-aligned).  The
	 * pixels live in _texture, a private 64-row copy; they are copied back into
	 * the IOSurface when a command buffer commits and before the same surface is
	 * imported again. */
	BOOL _surfaceCopy;
	void *_surfaceCopyBase;
	size_t _surfaceCopyRow;
	BOOL _surfaceCopyDirty;
	struct rwa_texture *_physTexture; /* (gl1244) zero-copy physical IOSurface texture for GPU rotated blit */
	/* (gl1225) Biplanar 420f/420v IOSurface converted on CPU to a private BGRA
	 * texture: track IOSurface seed so pooled video/camera surfaces refresh on
	 * every new frame even when CoreAnimation caches the MTLTexture. */
	int _yuvRange;             /* -1: not a converted YUV copy; 0: 420f, 1: 420v */
	uint32_t _yuvSeed;
	/* (gl1237) Buffer-backed linear texture (newTextureWithDescriptor:offset:bytesPerRow:)
	 * and CPU-memory-backed texture (newTextureWithBytesNoCopy:length:descriptor:deallocator:). */
	id _backingBuffer;
	NSUInteger _backingOffset;
	NSUInteger _backingRowBytes;
	uint64_t _backingSyncGen;
	uint64_t _backingHash;
	void *_extBytes;
	NSUInteger _extLength;
	uint64_t _extHash;
	void (^_extDeallocator)(void *, NSUInteger);
	NSUInteger _rotation;
	/* (gl1410) Texture views: another MTLTexture over the same rwa_texture. ANGLE makes a
	 * level/slice view of every storage it creates; returning nil here left ANGLE holding a
	 * nil MTLTexture and WebGL drew nothing (gl1409 log: "a texture view is not implemented";
	 * page: glError 1282). A view owns no rwa_texture: _parentView keeps the root alive. */
	HakiosMetalTexture *_parentView;   /* retained; nil for a root texture */
	BOOL _ownsTexture;                 /* NO for a view: _texture belongs to the root */
	NSUInteger _viewLevel;             /* absolute base mip level in _texture */
	NSUInteger _viewSlice;             /* absolute base slice (cube face / array layer) */
	NSUInteger _parentRelativeLevel;   /* base level relative to _parentView */
	NSUInteger _parentRelativeSlice;   /* base slice relative to _parentView */
	MTLTextureSwizzleChannels _viewSwizzle;
}
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			      parent:(HakiosMetalTexture *)parent
			       shape:(const struct rwa_texture_shape *)shape
			       level:(NSUInteger)level
			       slice:(NSUInteger)slice
			     swizzle:(MTLTextureSwizzleChannels)swizzle;
- (id)hakiosNewViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle;
- (void)hakiosSetRotation:(NSUInteger)rot;
- (void)hakiosSetPhysTexture:(struct rwa_texture *)phys;
- (struct rwa_texture *)hakiosPhysTexture;
- (void)hakiosSetSurfaceCopyBase:(void *)base row:(size_t)row;
- (BOOL)hakiosIsSurfaceCopy;
- (void)hakiosMarkSurfaceDirty;
- (void)hakiosSetYUVRange:(int)range seed:(uint32_t)seed;
- (void)hakiosSetBackingBuffer:(id)buf offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row;
- (void)hakiosSetExternalBytes:(void *)bytes length:(NSUInteger)len
		   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (void)hakiosRefreshYUVIfNeeded;
- (unsigned)hakiosSurfaceID;
- (void)hakiosSetSurfaceID:(unsigned)surface;
- (void)hakiosViewInfo:(struct rwa_texture_view_info *)v;
/* (hakios, metal 143) -iosurface and -iosurfacePlane answer the surface this texture was asked for.
 * They used to answer nil, and that is a key CoreAnimation puts in a dictionary: a texture it has
 * (because this driver now copies an un-fetchable read-only surface) whose -iosurface is nil made
 * SpringBoard throw '*** -[__NSDictionaryM setObject:forKeyedSubscript:]: key cannot be nil'. */
- (void)hakiosSetSurface:(void *)surface plane:(NSUInteger)plane;
@property (readonly) struct rwa_texture *mesaTexture;
/* Not part of MTLTexture: the depth or stencil aspect of this texture, one float and one
 * byte per texel. Metal's own -getBytes: has no aspect to name and the compiler library
 * refuses a depth texture through it by name, so a caller that wants to know what a depth
 * buffer holds asks for an aspect here instead. Either pointer may be NULL. */
- (BOOL)hakiosReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region;
@end

@interface HakiosMetalSampler : _MTLSamplerState {
	struct rwa_sampler *_sampler;
}
@property (readonly) struct rwa_sampler *mesaSampler;
@end

@interface HakiosMetalDepthStencilState : _MTLDepthStencilState {
	struct rwa_depth_stencil *_state;
	BOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
	unsigned _depthCompare;
}
@property (readonly) struct rwa_depth_stencil *mesaDepthStencil;
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor;
- (BOOL)readsDepth;
- (BOOL)writesDepth;
- (BOOL)readsStencil;
- (BOOL)writesStencil;
- (unsigned)hakiosDepthCompare;
@end

/*
 * MTLArgumentEncoder. Not a writer: the records live in the compiler library with the
 * destination buffer, because the frontend has already resolved every member of every set
 * to a binding and Metal's 8-byte handles are an Apple GPU's descriptors (air_metal.h).
 * The implementation below carries the whole of why.
 */
@interface HakiosMetalArgumentEncoder : NSObject
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule;
/* Not part of MTLArgumentEncoder: the mapping between Metal's [[id(n)]] and the index the
 * GPU is programmed with, so a test can read it back instead of trusting it. */
- (NSUInteger)hakiosMemberCount;
- (NSUInteger)hakiosMetalIndex;
- (BOOL)hakiosMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index;
@end

@interface HakiosMetalBuffer : _MTLResource {
	HakiosMetalDevice *_owner;
	io_connect_t _gpu;        /* not owned: the device holds it */
	uint32_t _handle;         /* set on the kernel path only */
	uint64_t _iova;
	void *_contents;
	NSUInteger _length;
	struct rwa_buffer *_mesa; /* set instead when the memory came from Mesa */
	int _responsibleProcess;  /* what <MTLResourceSPI> calls the owner, for accounting */
	/* (gl1237/gl1238) External CPU memory (only retained when deallocator != nil)
	 * and modification generation counter for dirty tracking. */
	void *_extBytes;
	void (^_extDeallocator)(void *, NSUInteger);
	uint64_t _modGen;
	uint64_t _lastSyncGen;
	uint64_t _extHash;
}
@property (readonly) struct rwa_buffer *mesaBuffer;
/* (gl1191) the blit encoder copies buffers through the same mapping the CPU sees. */
- (void *)hakiosContents;
- (NSUInteger)hakiosLength;
- (uint64_t)hakiosModGen;
- (void)hakiosSetExternalBytes:(void *)bytes
		   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (void)hakiosSyncExternalBytes;
- (instancetype)initWithDevice:(HakiosMetalDevice *)device
			   gpu:(io_connect_t)gpu
			length:(NSUInteger)length;
@end

static void *
hakiosFenceThreadStart(void *arg)
{
	[(HakiosMetalDevice *) arg hakiosFenceThreadMain];
	return NULL;
}

enum {
	RWA_BLIT_TEX_TEX = 1,
	RWA_BLIT_BUF_TEX,
	RWA_BLIT_TEX_BUF,
	RWA_BLIT_BUF_BUF,
	RWA_BLIT_FILL_BUF,
	RWA_BLIT_GEN_MIPMAPS,
};

static void rwa_blit_texture_copy(HakiosMetalTexture *src, NSUInteger srcSlice,
				  NSUInteger srcLevel, MTLOrigin srcOrigin, MTLSize size,
				  HakiosMetalTexture *dst, NSUInteger dstSlice,
				  NSUInteger dstLevel, MTLOrigin dstOrigin, const char *what);
static void rwa_blit_buf_tex(HakiosMetalWork *w);
static void rwa_blit_tex_buf(HakiosMetalWork *w);
static void rwa_blit_buf_buf(HakiosMetalWork *w);
static void rwa_blit_fill_buf(HakiosMetalWork *w);

/*
 * (gl1191) CA's offscreen render targets from IOSurfaces.
 *
 * CoreAnimation creates its own 1125x2436 BGRA8 IOSurfaces for offscreen layer
 * targets with a 4512-byte row pitch (1125 * 4 rounded to 16).  panfrost on
 * Bifrost v7 demands a 64-byte aligned row pitch and refuses to import them; CA
 * logs "[Metal] Failed to allocate [1125 x 2436] BGRA framebuffer" and the
 * backdrop layer stays empty (the Control Center background goes transparent
 * once the opening animation ends).  The read-only IOSurface fallback already
 * copies such surfaces into private 64-aligned textures; this extends it to
 * render targets and copies the pixels back into the IOSurface when the frame
 * commits and before the same surface is imported again.
 */
#define RWA_SURFACE_COPY_SLOTS 64
struct rwa_surface_copy {
	HakiosMetalTexture *texture;
	unsigned sid;
	void *base;
	size_t row;
	unsigned width, height;
	unsigned rot; /* 0: none, 1: 90 CW (W x H -> H x W), 3: 270 CW (W x H -> H x W) */
	struct rwa_texture *phys_tex;
	BOOL dirty;
};
static struct rwa_surface_copy rwa_surface_copies[RWA_SURFACE_COPY_SLOTS];
/* (gl1269) at least one copy-back was queued as a GPU compute blit whose fence has not
 * been waited for yet: before the CPU reads an IOSurface's bytes again (rwa_surface_copy_sync_id
 * at re-import) the pending GPU write has to be finished. */
static int rwa_surface_gpu_pending;
static pthread_mutex_t rwa_surface_copies_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *rwa_rot_scratch;
static size_t rwa_rot_scratch_bytes;
static pthread_mutex_t rwa_rot_scratch_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t *
rwa_rot_scratch_get(size_t need)
{
	if (need > rwa_rot_scratch_bytes) {
		uint32_t *p = (uint32_t *)realloc(rwa_rot_scratch, need);
		if (p == NULL)
			return NULL;
		rwa_rot_scratch = p;
		rwa_rot_scratch_bytes = need;
	}
	return rwa_rot_scratch;
}

/* Tiled 32x32 90/270-degree transpose for BGRA8 (4 Bpp):
 *   to_phys=1: GPU logical (w x h, stride w) -> physical IOSurface (h x w, stride phys_row)
 *   to_phys=0: physical IOSurface (h x w, stride phys_row) -> GPU logical (w x h, stride w)
 */
static void
rwa_bgra_rotate_copy(uint32_t *log_buf, uint32_t *phys_buf, unsigned w, unsigned h,
		     size_t phys_row, unsigned rot, int to_phys)
{
	size_t pstride = phys_row >> 2;
	const unsigned T = 32;

	for (unsigned y0 = 0; y0 < h; y0 += T) {
		unsigned ymax = y0 + T < h ? y0 + T : h;
		for (unsigned x0 = 0; x0 < w; x0 += T) {
			unsigned xmax = x0 + T < w ? x0 + T : w;
			if (rot == 3) {
				for (unsigned sy = y0; sy < ymax; sy++) {
					uint32_t *lrow = log_buf + (size_t)sy * w;
					if (to_phys) {
						for (unsigned sx = x0; sx < xmax; sx++)
							phys_buf[(size_t)(w - 1 - sx) * pstride + sy] = lrow[sx];
					} else {
						for (unsigned sx = x0; sx < xmax; sx++)
							lrow[sx] = phys_buf[(size_t)(w - 1 - sx) * pstride + sy];
					}
				}
			} else {
				for (unsigned sy = y0; sy < ymax; sy++) {
					uint32_t *lrow = log_buf + (size_t)sy * w;
					unsigned dx = h - 1 - sy;
					if (to_phys) {
						for (unsigned sx = x0; sx < xmax; sx++)
							phys_buf[(size_t)sx * pstride + dx] = lrow[sx];
					} else {
						for (unsigned sx = x0; sx < xmax; sx++)
							lrow[sx] = phys_buf[(size_t)sx * pstride + dx];
					}
				}
			}
		}
	}
}

static void
rwa_surface_copy_register(HakiosMetalTexture *texture, void *base, size_t row)
{
	unsigned i, slot = RWA_SURFACE_COPY_SLOTS;

	if (texture == nil || base == NULL || row == 0)
		return;
	pthread_mutex_lock(&rwa_surface_copies_lock);
	for (i = 0; i < RWA_SURFACE_COPY_SLOTS; i++) {
		if (rwa_surface_copies[i].texture == texture) {
			slot = i;
			break;
		}
		if (rwa_surface_copies[i].texture == nil && slot == RWA_SURFACE_COPY_SLOTS)
			slot = i;
	}
	if (slot == RWA_SURFACE_COPY_SLOTS) {
		RW_ONCE("surface copy table full; an offscreen render target will not be copied back\n");
	} else {
		rwa_surface_copies[slot].texture = texture;
		rwa_surface_copies[slot].sid = [texture hakiosSurfaceID];
		rwa_surface_copies[slot].base = base;
		rwa_surface_copies[slot].row = row;
		rwa_surface_copies[slot].width = (unsigned) [texture width];
		rwa_surface_copies[slot].height = (unsigned) [texture height];
		rwa_surface_copies[slot].rot = (unsigned) [texture rotation];
		rwa_surface_copies[slot].phys_tex = [texture hakiosPhysTexture];
		rwa_surface_copies[slot].dirty = NO;
	}
	pthread_mutex_unlock(&rwa_surface_copies_lock);
}

static void
rwa_surface_copy_unregister(HakiosMetalTexture *texture)
{
	unsigned i;

	if (texture == nil)
		return;
	pthread_mutex_lock(&rwa_surface_copies_lock);
	for (i = 0; i < RWA_SURFACE_COPY_SLOTS; i++) {
		if (rwa_surface_copies[i].texture == texture) {
			memset(&rwa_surface_copies[i], 0, sizeof(rwa_surface_copies[i]));
			break;
		}
	}
	pthread_mutex_unlock(&rwa_surface_copies_lock);
}

static void
rwa_surface_copy_mark(HakiosMetalTexture *texture)
{
	unsigned i;

	if (texture == nil)
		return;
	pthread_mutex_lock(&rwa_surface_copies_lock);
	for (i = 0; i < RWA_SURFACE_COPY_SLOTS; i++) {
		if (rwa_surface_copies[i].texture == texture) {
			rwa_surface_copies[i].dirty = YES;
			break;
		}
	}
	pthread_mutex_unlock(&rwa_surface_copies_lock);
}

static void
rwa_surface_copy_sync_one(const struct rwa_surface_copy *e, HakiosMetalTexture *keep)
{
	char why[256] = { 0 };
	unsigned origin[3] = { 0, 0, 0 };
	unsigned size[3] = { e->width, e->height, 1 };

	if (e->base == NULL || e->row == 0 || e->width == 0 || e->height == 0)
		return;
	/* (gl1269) ALL copy-back surfaces take the GPU compute blit when their target
	 * import exists: rotated ones into the physical IOSurface import (gl1252),
	 * unrotated ones into the whole-block R8 SSBO target (rwa_texture_surface_target).
	 * The blit joins this frame's GPU batch; only a refused import or blit falls
	 * back to the CPU readback below. */
	if ((e->rot == 0 || e->rot == 1 || e->rot == 3) &&
	    e->phys_tex != NULL && mesa.texture_blit_rotated != NULL) {
		if (mesa.texture_blit_rotated(e->phys_tex, [keep mesaTexture], e->rot,
					      why, sizeof(why)) == 0) {
			__atomic_store_n(&rwa_surface_gpu_pending, 1, __ATOMIC_RELEASE);
			return;
		}
		if (e->rot == 0)
			RW_ONCE("GPU surface copy refused for IOSurface %u: %s\n", e->sid, why);
		else
			RW_ONCE("GPU rotated blit (rot %u) refused for IOSurface %u: %s\n",
				e->rot, e->sid, why);
	}
	if (mesa.texture_read == NULL) {
		RW_ONCE("surface copy back needs rwa_texture_read, which this library lacks\n");
		return;
	}
	if (e->rot == 1 || e->rot == 3) {
		size_t need = (size_t)e->width * (size_t)e->height * 4;
		pthread_mutex_lock(&rwa_rot_scratch_lock);
		uint32_t *tmp = rwa_rot_scratch_get(need);
		if (tmp != NULL) {
			if (mesa.texture_read([keep mesaTexture], 0, 0, origin, size, tmp,
					      (size_t)e->width * 4, why, sizeof(why)) == 0) {
				rwa_bgra_rotate_copy(tmp, (uint32_t *)e->base, e->width, e->height,
						     e->row, e->rot, 1);
			} else {
				RW_ONCE("surface copy back (rot %u) refused for IOSurface %u: %s\n",
					e->rot, e->sid, why);
			}
		}
		pthread_mutex_unlock(&rwa_rot_scratch_lock);
		return;
	}
	if (mesa.texture_read([keep mesaTexture], 0, 0, origin, size, e->base, e->row,
			      why, sizeof(why)) != 0) {
		RW_ONCE("surface copy back refused for IOSurface %u: %s\n", e->sid, why);
		return;
	}
}

static void
rwa_surface_copies_sync_all(void)
{
	struct rwa_surface_copy todo[RWA_SURFACE_COPY_SLOTS];
	HakiosMetalTexture *keep[RWA_SURFACE_COPY_SLOTS];
	unsigned i, n = 0;

	pthread_mutex_lock(&rwa_surface_copies_lock);
	for (i = 0; i < RWA_SURFACE_COPY_SLOTS; i++) {
		if (rwa_surface_copies[i].texture != nil && rwa_surface_copies[i].dirty) {
			rwa_surface_copies[i].dirty = NO;
			todo[n] = rwa_surface_copies[i];
			keep[n] = [rwa_surface_copies[i].texture retain];
			n++;
		}
	}
	pthread_mutex_unlock(&rwa_surface_copies_lock);
	for (i = 0; i < n; i++) {
		rwa_surface_copy_sync_one(&todo[i], keep[i]);
		[keep[i] release];
	}
}

static void
rwa_surface_copy_sync_id(unsigned sid)
{
	struct rwa_surface_copy todo[RWA_SURFACE_COPY_SLOTS];
	HakiosMetalTexture *keep[RWA_SURFACE_COPY_SLOTS];
	unsigned i, n = 0;

	if (sid == 0)
		return;
	pthread_mutex_lock(&rwa_surface_copies_lock);
	for (i = 0; i < RWA_SURFACE_COPY_SLOTS; i++) {
		if (rwa_surface_copies[i].texture != nil && rwa_surface_copies[i].dirty &&
		    rwa_surface_copies[i].sid == sid) {
			rwa_surface_copies[i].dirty = NO;
			todo[n] = rwa_surface_copies[i];
			keep[n] = [rwa_surface_copies[i].texture retain];
			n++;
		}
	}
	pthread_mutex_unlock(&rwa_surface_copies_lock);
	for (i = 0; i < n; i++) {
		rwa_surface_copy_sync_one(&todo[i], keep[i]);
		[keep[i] release];
	}
}

/*
 * (gl1201 diagnostic, temporary) Sample means of a linear pixel buffer for
 * the formats a Metal texture of ours is handed: R8, RG8, RGBA8 and BGRA8.
 * out[] is R, G, B, A in that order (unset channels are 0).
 */
static int __attribute__((unused))
rwa_pixel_means(unsigned fmt, const unsigned char *p, size_t stride,
		unsigned w, unsigned h, double out[4])
{
	unsigned bpp, cr = 0, cg = 0, cb = 0, ca = 0;
	unsigned long long sum[4] = { 0, 0, 0, 0 }, cnt = 0;
	unsigned stepx, stepy, yy, xx;

	out[0] = out[1] = out[2] = out[3] = 0.0;
	if (p == NULL || stride == 0 || w == 0 || h == 0)
		return 0;
	switch (fmt) {
	case 70: case 71:       /* RGBA8Unorm / sRGB */
		bpp = 4; cr = 0; cg = 1; cb = 2; ca = 3; break;
	case 80: case 81:       /* BGRA8Unorm / sRGB */
		bpp = 4; cr = 2; cg = 1; cb = 0; ca = 3; break;
	case 10: case 11:       /* R8Unorm / sRGB */
		bpp = 1; cr = 0; cg = 0; cb = 0; ca = 0; break;
	case 30:                /* RG8Unorm */
		bpp = 2; cr = 0; cg = 1; cb = 0; ca = 0; break;
	default:
		return 0;
	}
	stepx = w > 32 ? w / 32 : 1;
	stepy = h > 32 ? h / 32 : 1;
	for (yy = 0; yy < h; yy += stepy) {
		for (xx = 0; xx < w; xx += stepx) {
			const unsigned char *q = p + (size_t) yy * stride + (size_t) xx * bpp;

			if (bpp == 1) {
				sum[0] += q[0];
			} else if (bpp == 2) {
				sum[0] += q[0];
				sum[1] += q[1];
			} else {
				sum[0] += q[cr];
				sum[1] += q[cg];
				sum[2] += q[cb];
				sum[3] += q[ca];
			}
			cnt++;
		}
	}
	if (cnt == 0)
		return 0;
	out[0] = (double) sum[0] / (double) cnt;
	out[1] = (double) sum[1] / (double) cnt;
	out[2] = (double) sum[2] / (double) cnt;
	out[3] = (double) sum[3] / (double) cnt;
	return 1;
}

/*
 * (gl1238) Fast sampled FNV-1a hash for detecting CPU-side updates on
 * buffer-backed or external-memory textures without unconditionally calling
 * texture_write() on every draw (which pushed static backboardd textures
 * past Panfrost's LAYOUT_CONVERT_THRESHOLD and tanked compositor speed).
 */
static uint64_t
rwa_mem_hash(const uint8_t *p, size_t len)
{
	uint64_t h = 14695981039346656037ull ^ (uint64_t)len;

	if (p == NULL || len == 0)
		return h;
	size_t edge = len < 4 ? len : 4;
	for (size_t i = 0; i < edge; i++) {
		h ^= (uint64_t)p[i];
		h *= 1099511628211ull;
		h ^= (uint64_t)p[len - 1 - i];
		h *= 1099511628211ull;
	}
	size_t step = len > 256 ? len / 256 : 1;
	if (step == 0)
		step = 1;
	for (size_t i = 0; i < len; i += step) {
		h ^= (uint64_t)p[i];
		h *= 1099511628211ull;
	}
	return h;
}

/*
 * (gl1201 diagnostic, temporary) One line the first time a surface shape is
 * imported (limited to 96 shapes, 256 surfaces): the FourCC, plane, requested
 * and mapped pixel formats, geometry, which import path produced the texture
 * and, when the CPU mapping is readable, the plane's sampled pixel means.
 * gl1200 printed only 420f/YUV surfaces; this covers every IOSurface so a
 * snapshot or card surface that is already red on the CPU is visible too.
 */
static void
rwa_yuv_import_note(void *s, unsigned p, uint32_t fourcc, unsigned orig_fmt,
		    unsigned shape_fmt, unsigned width, unsigned height,
		    const char *path, int ok, const char *why)
{
	(void)s; (void)p; (void)fourcc; (void)orig_fmt; (void)shape_fmt;
	(void)width; (void)height; (void)path; (void)ok; (void)why;
}

/*
 * (gl1202) Convert a biplanar 420f/420v IOSurface into an ordinary
 * BGRA8Unorm texture.  CoreAnimation asks for MTLPixelFormatYCBCR8_420_2P
 * (500) and its compositor shader samples the texture expecting RGB; giving
 * it only the Y plane as R8Unorm made every 420f snapshot draw red
 * (R = Y, G = B = 0).  420f uses BT.601 full range (what CA's ycbcr_matrix0
 * uses), 420v BT.601 video range.
 */
#if defined(__aarch64__)
static inline void
yuv420_neon_store_row(const unsigned char *yrow, unsigned char *out,
		      int16x8_t dr_lo, int16x8_t dr_hi,
		      int16x8_t dg_lo, int16x8_t dg_hi,
		      int16x8_t db_lo, int16x8_t db_hi,
		      uint8x16_t alpha, int video_range)
{
	uint8x16_t yv = vld1q_u8(yrow);
	int16x8_t y_lo, y_hi;

	if (video_range) {
		uint8x8_t v75 = vdup_n_u8(75);
		yv = vqsubq_u8(yv, vdupq_n_u8(16));
		y_lo = vreinterpretq_s16_u16(vmull_u8(vget_low_u8(yv), v75));
		y_hi = vreinterpretq_s16_u16(vmull_u8(vget_high_u8(yv), v75));
	} else {
		y_lo = vreinterpretq_s16_u16(vshll_n_u8(vget_low_u8(yv), 6));
		y_hi = vreinterpretq_s16_u16(vshll_n_u8(vget_high_u8(yv), 6));
	}
	uint8x16x4_t bgra;
	bgra.val[0] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y_lo, db_lo), 6),
				  vqrshrun_n_s16(vqaddq_s16(y_hi, db_hi), 6));
	bgra.val[1] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y_lo, dg_lo), 6),
				  vqrshrun_n_s16(vqaddq_s16(y_hi, dg_hi), 6));
	bgra.val[2] = vcombine_u8(vqrshrun_n_s16(vqaddq_s16(y_lo, dr_lo), 6),
				  vqrshrun_n_s16(vqaddq_s16(y_hi, dr_hi), 6));
	bgra.val[3] = alpha;
	vst4q_u8(out, bgra);
}
#endif

static void
yuv420_scalar_tail(const unsigned char *yrow, const unsigned char *crow,
		   unsigned char *out, unsigned x0, unsigned w, unsigned cw,
		   int video_range)
{
	for (unsigned x = x0; x < w; x++) {
		unsigned cx = x >> 1;
		int yy = yrow[x];
		int cb, crv, r, g, b;

		if (cx >= cw)
			cx = cw - 1;
		cb = crow[cx * 2] - 128;
		crv = crow[cx * 2 + 1] - 128;
		if (video_range) {
			int c = 298 * (yy - 16) + 128;

			r = (c + 409 * crv) >> 8;
			g = (c - 100 * cb - 208 * crv) >> 8;
			b = (c + 516 * cb) >> 8;
		} else {
			r = yy + ((359 * crv + 128) >> 8);
			g = yy - ((88 * cb + 183 * crv) >> 8);
			b = yy + ((454 * cb + 128) >> 8);
		}
		out[x * 4 + 0] = (unsigned char) (b < 0 ? 0 : b > 255 ? 255 : b);
		out[x * 4 + 1] = (unsigned char) (g < 0 ? 0 : g > 255 ? 255 : g);
		out[x * 4 + 2] = (unsigned char) (r < 0 ? 0 : r > 255 ? 255 : r);
		out[x * 4 + 3] = 255;
	}
}

static int
rwa_yuv420_upload_to_texture(struct rwa_texture *tex, void *s,
			     unsigned w, unsigned h, int video_range,
			     uint32_t *seed_out, char *why, size_t why_size)
{
	static void *(*base_of_plane)(void *, size_t);
	static size_t (*row_of_plane)(void *, size_t);
	static size_t (*w_of_plane)(void *, size_t);
	static size_t (*h_of_plane)(void *, size_t);
	static int (*lock_fn)(void *, uint32_t, uint32_t *);
	static int (*unlock_fn)(void *, uint32_t, uint32_t *);
	/* (gl1335) Reuse scratch BGRA staging buffer across calls to avoid per-frame multi-MB mmap/page-fault overhead. */
	static pthread_mutex_t scratch_lock = PTHREAD_MUTEX_INITIALIZER;
	static unsigned char *scratch_buf = NULL;
	static size_t scratch_cap = 0;
	const unsigned char *yp, *cp;
	size_t yr, cr;
	unsigned cw, ch, y;
	unsigned char *buf = NULL;
	int use_scratch = 0;
	size_t outrow, need;
	unsigned origin[3] = { 0, 0, 0 };
	unsigned size[3];
	uint32_t seed = 0;
	int locked = 0;
	int rc;

	if (base_of_plane == NULL) {
		base_of_plane = (void *(*)(void *, size_t))dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddressOfPlane");
		row_of_plane = (size_t (*)(void *, size_t))dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRowOfPlane");
		w_of_plane = (size_t (*)(void *, size_t))dlsym(RTLD_DEFAULT, "IOSurfaceGetWidthOfPlane");
		h_of_plane = (size_t (*)(void *, size_t))dlsym(RTLD_DEFAULT, "IOSurfaceGetHeightOfPlane");
		lock_fn = (int (*)(void *, uint32_t, uint32_t *))dlsym(RTLD_DEFAULT, "IOSurfaceLock");
		unlock_fn = (int (*)(void *, uint32_t, uint32_t *))dlsym(RTLD_DEFAULT, "IOSurfaceUnlock");
	}
	if (tex == NULL || s == NULL || mesa.texture_write == NULL ||
	    base_of_plane == NULL || row_of_plane == NULL) {
		if (why != NULL && why_size > 0)
			snprintf(why, why_size, "yuv420: surface plane accessors or texture calls missing");
		return -1;
	}
	if (w == 0 || h == 0 || w > 8192 || h > 8192) {
		if (why != NULL && why_size > 0)
			snprintf(why, why_size, "yuv420: unsupported size %ux%u", w, h);
		return -1;
	}
	if (lock_fn != NULL && lock_fn(s, 1u /* kIOSurfaceLockReadOnly */, &seed) == 0)
		locked = 1;
	yp = base_of_plane(s, 0);
	cp = base_of_plane(s, 1);
	yr = row_of_plane(s, 0);
	cr = row_of_plane(s, 1);
	cw = w_of_plane != NULL ? (unsigned) w_of_plane(s, 1) : (w + 1) / 2;
	ch = h_of_plane != NULL ? (unsigned) h_of_plane(s, 1) : (h + 1) / 2;
	if (yp == NULL || cp == NULL || yr == 0 || cr == 0 || cw == 0 || ch == 0) {
		if (locked && unlock_fn != NULL)
			unlock_fn(s, 1u, NULL);
		if (why != NULL && why_size > 0)
			snprintf(why, why_size, "yuv420: plane 0/1 not readable (y %p/%zu c %p/%zu %ux%u)",
				 (const void *) yp, yr, (const void *) cp, cr, cw, ch);
		return -1;
	}
	outrow = (size_t) w * 4;
	need = outrow * h;
	if (need <= 32u * 1024u * 1024u) {
		pthread_mutex_lock(&scratch_lock);
		if (need > scratch_cap) {
			unsigned char *nb = (unsigned char *) realloc(scratch_buf, need);
			if (nb != NULL) {
				scratch_buf = nb;
				scratch_cap = need;
			}
		}
		if (need <= scratch_cap && scratch_buf != NULL) {
			buf = scratch_buf;
			use_scratch = 1;
		} else {
			pthread_mutex_unlock(&scratch_lock);
		}
	}
	if (!use_scratch) {
		buf = (unsigned char *) malloc(need);
		if (buf == NULL) {
			if (locked && unlock_fn != NULL)
				unlock_fn(s, 1u, NULL);
			if (why != NULL && why_size > 0)
				snprintf(why, why_size, "yuv420: out of memory for %ux%u BGRA", w, h);
			return -1;
		}
	}
#if defined(__aarch64__)
	{
		unsigned simd_w = (w & ~15u);
		if (simd_w > (cw & ~7u) * 2u)
			simd_w = (cw & ~7u) * 2u;
		uint8x8_t v128 = vdup_n_u8(128);
		uint8x16_t alpha = vdupq_n_u8(255);
		int16_t c_cr_r = video_range ? 102 : 90;
		int16_t c_cb_g = video_range ? -25 : -22;
		int16_t c_cr_g = video_range ? 52 : 46;
		int16_t c_cb_b = video_range ? 129 : 114;

		for (y = 0; y < h;) {
			unsigned cy = y >> 1;
			if (cy >= ch)
				cy = ch - 1;
			const unsigned char *crow = cp + (size_t) cy * cr;
			const unsigned char *yrow0 = yp + (size_t) y * yr;
			unsigned char *out0 = buf + (size_t) y * outrow;
			int pair = (y + 1 < h) && (((y + 1) >> 1) == cy);
			const unsigned char *yrow1 = pair ? (yrow0 + yr) : NULL;
			unsigned char *out1 = pair ? (out0 + outrow) : NULL;

			for (unsigned x = 0; x < simd_w; x += 16) {
				uint8x8x2_t uv = vld2_u8(crow + x);
				int16x8_t cb16 = vmovl_s8(vreinterpret_s8_u8(vsub_u8(uv.val[0], v128)));
				int16x8_t cr16 = vmovl_s8(vreinterpret_s8_u8(vsub_u8(uv.val[1], v128)));
				int16x8_t dr = vmulq_n_s16(cr16, c_cr_r);
				int16x8_t dg = vmlsq_n_s16(vmulq_n_s16(cb16, c_cb_g), cr16, c_cr_g);
				int16x8_t db = vmulq_n_s16(cb16, c_cb_b);
				int16x8_t dr_lo = vzip1q_s16(dr, dr), dr_hi = vzip2q_s16(dr, dr);
				int16x8_t dg_lo = vzip1q_s16(dg, dg), dg_hi = vzip2q_s16(dg, dg);
				int16x8_t db_lo = vzip1q_s16(db, db), db_hi = vzip2q_s16(db, db);

				yuv420_neon_store_row(yrow0 + x, out0 + (size_t) x * 4,
						      dr_lo, dr_hi, dg_lo, dg_hi, db_lo, db_hi,
						      alpha, video_range);
				if (pair) {
					yuv420_neon_store_row(yrow1 + x, out1 + (size_t) x * 4,
							      dr_lo, dr_hi, dg_lo, dg_hi, db_lo, db_hi,
							      alpha, video_range);
				}
			}
			if (simd_w < w) {
				yuv420_scalar_tail(yrow0, crow, out0, simd_w, w, cw, video_range);
				if (pair)
					yuv420_scalar_tail(yrow1, crow, out1, simd_w, w, cw, video_range);
			}
			y += pair ? 2u : 1u;
		}
	}
#else
	for (y = 0; y < h; y++) {
		unsigned cy = y >> 1;
		if (cy >= ch)
			cy = ch - 1;
		yuv420_scalar_tail(yp + (size_t) y * yr, cp + (size_t) cy * cr,
				   buf + (size_t) y * outrow, 0, w, cw, video_range);
	}
#endif
	if (locked && unlock_fn != NULL)
		unlock_fn(s, 1u, NULL);
	size[0] = w;
	size[1] = h;
	size[2] = 1;
	rc = mesa.texture_write(tex, 0, 0, origin, size, buf, outrow, why, why_size);
	if (use_scratch) {
		pthread_mutex_unlock(&scratch_lock);
	} else {
		free(buf);
	}
	if (rc == 0 && seed_out != NULL)
		*seed_out = seed;
	return rc;
}

static struct rwa_texture *
rwa_yuv420_to_bgra(struct rwa_device *dev, void *s,
		   const struct rwa_texture_shape *shape, int video_range,
		   uint32_t *seed_out, char *why, size_t why_size)
{
	struct rwa_texture_shape cs;
	struct rwa_texture *tex;

	if (dev == NULL || s == NULL || shape == NULL || mesa.texture_create == NULL) {
		snprintf(why, why_size, "yuv420: device or texture_create missing");
		return NULL;
	}
	cs = *shape;
	cs.pixel_format = 80;       /* BGRA8Unorm */
	cs.type = 2;
	cs.depth = 1;
	cs.array_length = 1;
	cs.mip_levels = 1;
	cs.sample_count = 1;
	tex = mesa.texture_create(dev, &cs, why, why_size);
	if (tex == NULL)
		return NULL;
	if (rwa_yuv420_upload_to_texture(tex, s, shape->width, shape->height,
					 video_range, seed_out, why, why_size) != 0) {
		mesa.texture_destroy(tex);
		return NULL;
	}
	return tex;
}

static void rw_warm_start(struct rwa_device *mdev);

@implementation HakiosMetalDevice

+ (void)load
{
	static int load_note;

	ensure_spi(self);
}

/* (gl1257) Every library creation entry of the device. gl1256 only overrode the two
 * entries believed to be VectorKit's and printed nothing when neither fired; each one is
 * now recorded and judged by bundle, path, caller image and function names. Only the
 * returned VectorKit library object is subclassed; all other libraries keep Apple's
 * class. */
- (id)newDefaultLibrary
{
	void *caller = __builtin_return_address(0);
	id library = [super newDefaultLibrary];

	rw_library_created("newDefaultLibrary", library, @"default", caller, false);
	return library;
}

- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error
{
	void *caller = __builtin_return_address(0);
	BOOL bundle_vk = rw_bundle_is_vectorkit(bundle);
	id library = [super newDefaultLibraryWithBundle:bundle error:error];
	NSString *detail = [NSString stringWithFormat:@"bundle=%@ path=%@",
	    [bundle bundleIdentifier] != nil ? [bundle bundleIdentifier] : @"-",
	    [bundle bundlePath] != nil ? [bundle bundlePath] : @"-"];

	rw_library_created("newDefaultLibraryWithBundle", library, detail, caller,
			   bundle_vk);
	return library;
}

- (id)newLibraryWithFile:(NSString *)filepath error:(NSError **)error
{
	void *caller = __builtin_return_address(0);
	id library = [super newLibraryWithFile:filepath error:error];

	rw_library_created("newLibraryWithFile", library, filepath, caller, false);
	return library;
}

- (id)newLibraryWithURL:(NSURL *)url error:(NSError **)error
{
	void *caller = __builtin_return_address(0);
	id library = [super newLibraryWithURL:url error:error];

	rw_library_created("newLibraryWithURL", library, [url path], caller, false);
	return library;
}

- (id)newLibraryWithData:(NSData *)data error:(NSError **)error
{
	void *caller = __builtin_return_address(0);
	id library = [super newLibraryWithData:data error:error];
	NSString *detail = [NSString stringWithFormat:@"data=%lu",
	    (unsigned long)[data length]];

	rw_library_created("newLibraryWithData", library, detail, caller, false);
	return library;
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	static int init_note;

	ensure_spi([self class]);

	/* (gl1271) panfrost's mapping-cache patch (tools/mesa/panfrost-mapping-cache.patch) keeps a
	 * cached BO's CPU mapping only when HMC=1. Without it every BO taken from the cache is mapped
	 * again with IOConnectMapMemory64 and dropped again at release: thousands of pages for a
	 * 1125x2436 texture. Default it on here, before the compiler library is asked for a device
	 * (the library reads HMC on its first BO cache use); an explicit HMC in the environment wins. */
	if (getenv("HMC") == NULL)
		setenv("HMC", "1", 1);

	/* (gl1272, temporary diagnostics) let Mesa's temporary BO/flush timers print for the two
	 * programs whose frame rate is being brought to 60 (see panfrost-zzz-gl1272.patch). */
	{
		const char *prog = getprogname();

		if (prog != NULL && (strcmp(prog, "MobileSlideShow") == 0 || strcmp(prog, "Maps") == 0))
			setenv("PAN_PERF", "1", 1);
	}

	/* (hakios, metal drill) the compiler library's solid-magenta fragment stage, asked for on the boot line */
	if (scion_boot_arg_set("mtl_solid"))
		setenv("RWA_SOLID", "1", 1);
	/*
	 * (hakios, metal 259) Only the vibrancy material's fragment, replaced by one opaque
	 * colour. metal 258 replaced every CoreAnimation fragment and the whole display was
	 * that colour, which named nothing. This one leaves every other draw alone.
	 */
	if (scion_boot_arg_set("mtl_solidbvcm"))
		setenv("RWA_SOLIDBVCM", "1", 1);
	/*
	 * (hakios, metal 260) The vertex colour with alpha forced to one: the corners metal 259
	 * took away are alpha, and this asks whether the rim is the same alpha or the RGB.
	 */
	if (scion_boot_arg_set("mtl_opaque"))
		setenv("RWA_OPAQUE", "1", 1);
	/* (hakios, metal 264) the Bvcm draw's own vertex colours, as the buffer holds them */
	if (scion_boot_arg_set("mtl_vertc"))
		setenv("RWA_VERTC", "1", 1);
	/* (hakios, metal 271) only the textured vibrancy draw's pixels */
	if (scion_boot_arg_set("mtl_hidetimgbvcm"))
		setenv("RWA_HIDETIMGBVCM", "1", 1);
	/* (hakios, metal 272) the vibrancy edge's fwidth, fixed instead of a derivative */
	if (scion_boot_arg_set("mtl_fwidth"))
		setenv("RWA_FWIDTHFIX", "1", 1);
	/* (hakios, metal 274) Icir pipelines keep their own module */
	if (scion_boot_arg_set("mtl_novariant_icir"))
		setenv("RWA_NOVARIANT_ICIR", "1", 1);
	/* (hakios, metal 275) only the vibrancy family keeps its variant */
	if (scion_boot_arg_set("mtl_onlybvcm"))
		setenv("RWA_ONLYBVCM", "1", 1);
	/* (hakios, metal 276) every fixed_* function keeps its own module, as metal 256 did */
	if (scion_boot_arg_set("mtl_novariants"))
		setenv("RWA_CAVARIANTS", "1", 1);
	/* (hakios, metal drill) and the experiment that hides the wallpaper layer: what was it covering? */
	if (scion_boot_arg_set("mtl_hidebig"))
		setenv("RWA_HIDE_BIG", "1", 1);
	/* (hakios, metal drill) and the one that keeps only the UI layers, for a photograph of them */
	if (scion_boot_arg_set("mtl_ui"))
		setenv("RWA_UI_ONLY", "1", 1);
	/* (hakios, metal drill) and the one that draws nothing at all */
	if (scion_boot_arg_set("mtl_none"))
		setenv("RWA_HIDE_ALL", "1", 1);
	/* (hakios, metal drill) and the green frame: is a frame drawn here the frame shown? */
	if (scion_boot_arg_set("mtl_green"))
		setenv("RWA_GREEN", "1", 1);
	/* (hakios, metal drill) and the one that runs the UI layers last */
	if (scion_boot_arg_set("mtl_uilast"))
		setenv("RWA_UI_LAST", "1", 1);
	/* (hakios, metal drill) and the one that draws the icons alone, on green */
	if (scion_boot_arg_set("mtl_icon"))
		setenv("RWA_ICON_ONLY", "1", 1);
	/* (gl1270) Skip CoreAnimation's EDR luma-boost full-screen pass by default: the old
	 * HakiOS UI frame-rate optimisation (the pass read the whole attachment through
	 * framebuffer fetch and wrote it back; the old plug-in drew inplace_copy in its
	 * place). Left out, the attachment keeps what the UI's own draws wrote. The library
	 * still draws a luma_boost draw that carries a clear. mtl_boost=1 restores the pass;
	 * mtl_noboost=1 keeps forcing it off. */
	if (scion_boot_arg_set("mtl_noboost") || !scion_boot_arg_set("mtl_boost"))
		setenv("RWA_NO_BOOST", "1", 1);
	/* (hakios, metal drill) premultiplied source-over where the descriptor says no blending */
	if (scion_boot_arg_set("mtl_blend"))
		setenv("RWA_FORCE_BLEND", "1", 1);
	/* (hakios, air drill) a draw's cost, split into setup, draw_vbo and tail, once a second */
	if (scion_boot_arg_set("mtl_time"))
		setenv("RWA_TIME", "1", 1);
	/* (hakios, metal 135) a numbered line at every step of a pipeline and a draw, on stderr, so
	 * the last line a crash leaves names the call that did not come back */
	if (scion_boot_arg_set("mtl_trace"))
		setenv("RWA_TRACE", "1", 1);
	/* (hakios, metal 178) A DRILL, NOT A FIX: skip every draw whose primitive is
	 * MTLPrimitiveTypeLine. The dashed rims and the bounding box with its diagonals are
	 * the one thing left that the panel should not show, and this answers whether they are
	 * drawn by the line pipeline at all before anything else is changed. */
	if (scion_boot_arg_set("mtl_hidelines"))
		setenv("RWA_HIDE_LINES", "1", 1);
	/* (hakios, metal 179) WHICH DRAW PAINTS ONE PIXEL. The rims around the Control Center
	 * modules and the thin box with its diagonals are not drawn by the line pipeline (they
	 * survived a build that skipped every MTLPrimitiveTypeLine draw), so the next question
	 * is theirs only: which draw puts them there. Read one pixel of the display surface
	 * back after every full-screen draw and name the draw that changed it. */
	if (scion_boot_arg_set("mtl_pixprobe"))
		setenv("RWA_PIXPROBE", "1", 1);
	/* (hakios, metal 189) the coverage histogram of the module masks, once each */
	if (scion_boot_arg_set("mtl_maskstat"))
		setenv("RWA_MASKSTAT", "1", 1);
	/* (hakios, metal 190) the dither table CoreAnimation samples, replaced by 0.5 */
	if (scion_boot_arg_set("mtl_nodither"))
		setenv("RWA_NODITHER", "1", 1);
	/* (hakios, metal 191) the small 9-slice pieces a rim is assembled from, as text */
	if (scion_boot_arg_set("mtl_tinytex"))
		setenv("RWA_TINYTEX", "1", 1);
	/* (hakios, metal 197) the white plate CoreAnimation paints under a module */
	if (scion_boot_arg_set("mtl_hideplate"))
		setenv("RWA_HIDEPLATE", "1", 1);
	/* (hakios, metal 199) what CoreAnimation clears with, made magenta */
	if (scion_boot_arg_set("mtl_clearprobe"))
		setenv("RWA_CLEARPROBE", "1", 1);
	/* (hakios, metal 200) the 9-slice pieces, and a census of small textures */
	if (scion_boot_arg_set("mtl_texsizes"))
		setenv("RWA_TEXSIZES", "1", 1);
	if (scion_boot_arg_set("mtl_hide9"))
		setenv("RWA_HIDE9", "1", 1);
	/* (hakios, metal 207) the shadow/blur pass that paints black */
	if (scion_boot_arg_set("mtl_hideshadow"))
		setenv("RWA_HIDESHADOW", "1", 1);
	if (scion_boot_arg_set("mtl_noblend"))
		setenv("RWA_NOBLEND", "1", 1);
	if (scion_boot_arg_set("mtl_drawbox") || scion_boot_arg_set("mtl_box"))
		setenv("RWA_DRAWBOX", "1", 1);
	if (scion_boot_arg_set("mtl_nofilter"))
		setenv("RWA_NOFILTER", "1", 1);
	if (scion_boot_arg_set("mtl_hidetatc"))
		setenv("RWA_HIDETATC", "1", 1);
	if (scion_boot_arg_set("mtl_hidetcim"))
		setenv("RWA_HIDETCIM", "1", 1);
	if (scion_boot_arg_set("mtl_hidetlub"))
		setenv("RWA_HIDETLUB", "1", 1);
	if (scion_boot_arg_set("mtl_hidea2s1"))
		setenv("RWA_HIDEA2S1", "1", 1);
	if (scion_boot_arg_set("mtl_hidetn19"))
		setenv("RWA_HIDETN19", "1", 1);
	if (scion_boot_arg_set("mtl_hidebvcm"))
		setenv("RWA_HIDEBVCM", "1", 1);
	if (scion_boot_arg_set("mtl_bvcm"))
		setenv("RWA_BVCM", "1", 1);
	if (scion_boot_arg_set("mtl_flat32"))
		setenv("RWA_NODITHER32", "1", 1);
	if (scion_boot_arg_set("mtl_flatbig"))
		setenv("RWA_FLATBIG", "1", 1);
	if (scion_boot_arg_set("mtl_clamp"))
		setenv("RWA_CLAMP", "1", 1);
	if (scion_boot_arg_set("mtl_shift"))
		setenv("RWA_SHIFT", "1", 1);
	if (scion_boot_arg_set("mtl_uvdebug"))
		setenv("RWA_UVDEBUG", "1", 1);
	/*
	 * (hakios, metal 258) Every CoreAnimation fragment entry replaced by one opaque
	 * constant colour. metal 257 named the material that draws the rim: Bvcm arrives with
	 * fixed_frag_lph_cph, and that function's AIR is a single `ret` of the interpolated
	 * vertex colour -- no texture, no sample, no uniform. So the rim cannot be a sampling
	 * fault, and this says which of the two remaining kinds it is: if it survives every
	 * fragment being this one colour, it is a gap between triangles (the vertex stage);
	 * if it goes, it is somewhere in what the vertex colour carries.
	 */
	if (scion_boot_arg_set("mtl_solid"))
		setenv("RWA_SOLID", "1", 1);

	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}

	/* The gpu this driver would actually drive. Not fatal if it is absent: the port
	 * starts the Adreno only with the boot argument gpu=1, and a device object that
	 * cannot allocate is still the thing under test until the resource layer exists. */
	io_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));

	_gpu = IO_OBJECT_NULL;
	if (gpu == IO_OBJECT_NULL) {
		/* (on the Galaxy S9 there never is: its GPU is the Mali, HakiosMali, which only the
		 * compiler library below opens, through Mesa's panfrost) */
	} else {
		kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &_gpu);

		rw_print("HakiosGPU client %s (%#x)\n",
		         kr == KERN_SUCCESS ? "opened" : "refused", kr);
		IOObjectRelease(gpu);
	}

	/* And the compiler, if it is there. Its absence is not fatal: the device still has to
	 * exist and answer, it just cannot make a pipeline (and says so when asked). */
	if (mesa_available()) {
		char why[256] = { 0 };

		_mesa = mesa.device_open(why, sizeof(why));
		rw_print("the compiler library %s\n",
		         _mesa != NULL ? mesa.device_name(_mesa) : why);
		if (_mesa != NULL)
			rw_warm_start(_mesa);
	}

	/* The struct Metal reads out of this device by raw pointer, filled here rather than on
	 * demand: the pointer is handed out without a lock, from whichever thread a renderer
	 * happens to be on, and here is the one moment when nobody can have asked yet. The
	 * name is Apple's own rule for a device that declines -- its -name with the spaces
	 * taken out (0x181a3ca0c) -- but the bytes are COPIED, which Apple's branch does not
	 * need to do: it keeps the autoreleased -UTF8String in a struct on its own stack and is
	 * done with it nine instructions later, while this one is answered to callers for as
	 * long as the device lives. See -targetDeviceInfo. */
	NSString *plain = [[self name] stringByReplacingOccurrencesOfString:@" "
								 withString:@""];
	const char *bytes = [plain UTF8String];

	snprintf(_targetName, sizeof(_targetName), "%s", bytes != NULL ? bytes : "");
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	pthread_mutex_init(&_poolLock, NULL);
	pthread_mutex_init(&_fenceLock, NULL);
	pthread_mutex_init(&_asyncSubmitLock, NULL);
	pthread_cond_init(&_fenceCond, NULL);
	_fenceInit = YES;
	return self;
}

- (struct rwa_device *)mesaDevice
{
	return _mesa;
}

/* (hakios, async) submit without waiting and wait later, when the library offers it */
- (BOOL)hakiosAsync
{
	return mesa.submit != NULL && mesa.fence_wait != NULL && getenv("RW_SYNC") == NULL;
}

/* (hakios, async) the completion thread: one command buffer in flight; its fence is waited
 * for here (not on the application's render thread) and its handlers are delivered as soon
 * as the GPU is done. */
- (BOOL)hakiosEnsureFenceThread
{
	BOOL ok = YES, told = NO;
	int err = 0;

	if (!_fenceInit)
		return NO;
	pthread_mutex_lock(&_fenceLock);
	if (_fenceStop) {
		ok = NO;
	} else if (!_fenceThreadStarted) {
		err = pthread_create(&_fenceThread, NULL, hakiosFenceThreadStart, (void *) self);
		if (err != 0) {
			ok = NO;
			if (!_fenceTold) {
				_fenceTold = YES;
				told = YES;
			}
		} else {
			_fenceThreadStarted = YES;
		}
	}
	pthread_mutex_unlock(&_fenceLock);
	if (told)
		rw_print("the completion thread could not be created: %s\n", strerror(err));
	return ok;
}

- (void)hakiosFenceThreadMain
{
	for (;;) {
		id cb;
		char why[512] = { 0 };
		BOOL ok;

		pthread_mutex_lock(&_fenceLock);
		while (_fenceCB == nil && !_fenceStop)
			pthread_cond_wait(&_fenceCond, &_fenceLock);
		if (_fenceCB == nil && _fenceStop) {
			pthread_mutex_unlock(&_fenceLock);
			break;
		}
		cb = _fenceCB;   /* the device's reference */
		pthread_mutex_unlock(&_fenceLock);

		ok = [self hakiosWaitFenceForPending:why size:sizeof(why)];

		/* deliver and clean under the lock, then wake the render thread, so that the next
		 * submit cannot replace the fence before this one has been waited for */
		pthread_mutex_lock(&_fenceLock);
		[(HakiosMetalCommandBuffer *) cb hakiosFenceDoneWithOK:ok why:why];
		_fenceCB = nil;
		pthread_cond_broadcast(&_fenceCond);
		pthread_mutex_unlock(&_fenceLock);
		/* Delivered after unlocking: a handler may commit again, which takes this lock. */
		[(HakiosMetalCommandBuffer *) cb hakiosDeliverCompletedOnly];
		[cb release];
	}
}

- (void)hakiosLockAsyncSubmit
{
	pthread_mutex_lock(&_asyncSubmitLock);
}

- (void)hakiosUnlockAsyncSubmit
{
	pthread_mutex_unlock(&_asyncSubmitLock);
}

- (BOOL)hakiosStartFenceFor:(id)cb
{
	if (cb == nil || ![self hakiosEnsureFenceThread])
		return NO;
	pthread_mutex_lock(&_fenceLock);
	while (_fenceCB != nil && !_fenceStop)
		pthread_cond_wait(&_fenceCond, &_fenceLock);
	if (_fenceStop) {
		pthread_mutex_unlock(&_fenceLock);
		return NO;
	}
	_fenceCB = [cb retain];
	pthread_cond_broadcast(&_fenceCond);
	pthread_mutex_unlock(&_fenceLock);
	return YES;
}

- (id)hakiosCurrentFenceCB
{
	id cb;

	if (!_fenceInit)
		return nil;
	pthread_mutex_lock(&_fenceLock);
	cb = _fenceCB != nil ? [_fenceCB retain] : nil;
	pthread_mutex_unlock(&_fenceLock);
	return cb;   /* retained for the caller */
}

- (void)hakiosWaitFenceIdle
{
	if (!_fenceInit)
		return;
	pthread_mutex_lock(&_fenceLock);
	while (_fenceCB != nil)
		pthread_cond_wait(&_fenceCond, &_fenceLock);
	pthread_mutex_unlock(&_fenceLock);
}

- (BOOL)hakiosWaitFenceForPending:(const char *)why size:(size_t)size
{
	char line[512] = { 0 };

	if (_mesa == NULL || mesa.fence_wait == NULL)
		return YES;
	if (mesa.fence_wait(_mesa, line, sizeof(line)) != 0) {
		if (why != NULL && size > 0)
			snprintf((char *) why, size, "%s", line);
		return NO;
	}
	return YES;
}

- (void)dealloc
{
	if (_fenceInit) {
		BOOL started;

		pthread_mutex_lock(&_fenceLock);
		_fenceStop = YES;
		pthread_cond_broadcast(&_fenceCond);
		started = _fenceThreadStarted;
		pthread_mutex_unlock(&_fenceLock);
		if (started)
			pthread_join(_fenceThread, NULL);
		pthread_mutex_lock(&_poolLock);
		for (unsigned i = 0; i < _arenaCacheCount; i++) {
			[_arenaCache[i] release];
			_arenaCache[i] = nil;
		}
		_arenaCacheCount = 0;
		pthread_mutex_unlock(&_poolLock);
		pthread_mutex_destroy(&_poolLock);
		pthread_mutex_destroy(&_fenceLock);
		pthread_mutex_destroy(&_asyncSubmitLock);
		pthread_cond_destroy(&_fenceCond);
		_fenceInit = NO;
	}
	if (_mesa != NULL) {
		mesa.device_close(_mesa);
	}
	if (_gpu != IO_OBJECT_NULL) {
		IOServiceClose(_gpu);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[super dealloc];
}

/* The profile is what -[_MTLDevice initLimits] switches on, and it was swept on the device:
 * 0, 1 and 4 to 9 fill the limits table, while 2, 3 and 10 to 12 abort inside Apple on
 * `_limits.maxColorAttachments > 0`. 0 is taken because it is the lowest that works and
 * because its table (31 buffers, 16 samplers, 512 threads per threadgroup, 16 KB of
 * threadgroup memory, 8192 textures) is a plausible floor for this Adreno.
 *
 * "Which profile the hardware deserves is a separate question, to be answered when something
 * is drawn" -- and something has now been drawn, so here is the answer so far. This number is
 * the ONLY input Apple has for what this device supports: -[_MTLDevice initGPUFamilySupport]
 * switches on it and pushes a list of MTLGPUFamily into the vector that -supportsFamily:
 * searches. Profile 0 pushes Apple1 and Common1 and nothing else.
 *
 * That is why SpringBoard cannot start. Siri's orb prewarms an MPSImageGaussianBlur, and
 * MPSDevice::GetMPSDevice is a descending ladder of -supportsFamily: from Apple8 (1008) down
 * to Apple2 (1002) which returns NULL when none answers. It never asks about Apple1 -- the
 * constant 0x3e9 is nowhere in that function -- so the one family we claim is the one family
 * it does not want, and the process aborts in MPSKernel with "Failed to get MPSDevice"
 * (docs/metal.md 10.47). Profile 1 is the lowest that pushes Apple2.
 *
 * So the profile is a boot-arg (metal_profile=N), not because it should stay configurable but
 * because the cost of each step up has to be measured rather than argued: every family claimed
 * is a promise, and some of those promises this driver cannot keep. Answering LESS is not the
 * safe direction either -- an empty family vector makes
 * +[MTLFXSpatialScalerDescriptor supportsDevice:] take this for a discrete GPU and say yes
 * unconditionally -- so there is no answer here that is safe by default, only one that is
 * measured. Apple's own A11 driver answers 5.
 */
- (NSUInteger)featureProfile
{
	static NSUInteger profile = (NSUInteger)-1;

	if (profile == (NSUInteger)-1) {
		const char *at = scion_boot_arg("metal_profile", NULL);

		profile = at != NULL ? (NSUInteger)strtoul(at, NULL, 10) : 1;
	}
	return profile;
}

/* (gl1408) whether this process is one WebKit/Safari's WebGL runs in: the GPU process
 * (com.apple.WebKit.GPU), its web content processes, or the browser itself. */
static BOOL
rw_is_webkit_process(void)
{
	static int verdict = -1;

	if (verdict < 0) {
		const char *name = getprogname();

		verdict = (name != NULL &&
		           (strstr(name, "WebKit") != NULL || strstr(name, "Safari") != NULL)) ? 1 : 0;
	}
	return verdict == 1;
}

/*
 * (hakios, metal 184) WHAT CORE ANIMATION ASKS THIS DEVICE BEFORE IT USES MULTISAMPLING.
 *
 * -supportsSampleCount: says YES for four and yet no pass in any capture is a multisample
 * one (docs/RIMS-2026-12-09.md), so the decision that keeps CA on its 1-bit coverage path
 * is made somewhere else -- and the families the profile pushes are the likely place,
 * because profile 1 claims Apple1 and Apple2 only. This logs every family asked for, once,
 * and `mtl_family=<n>[,<n>...]` answers YES for those numbers without touching the limits
 * table (profiles 2, 3 and 5 abort or hang inside Apple's own initLimits).
 */
- (BOOL)supportsFamily:(MTLGPUFamily)family
{
	BOOL answer = [super supportsFamily:family];
	const char *forced = scion_boot_arg("mtl_family", NULL);
	BOOL force = NO;

	if (forced != NULL) {
		const char *at = forced;

		while (*at != '\0') {
			char *end = NULL;
			long v = strtol(at, &end, 10);

			if (end == at)
				break;
			if (v >= 0 && (NSUInteger) v == (NSUInteger) family)
				force = YES;
			at = end;
			while (*at == ',' || *at == ' ')
				at++;
		}
	}
	if (force)
		answer = YES;
	/* (gl1408) WebKit's GPU process asks for Apple4 (1004) and Apple3 (1003) when it
	 * starts; with both answered NO, ANGLE marks the Metal renderer unavailable and
	 * every WebGL context is lost at creation (gl1407 log: supportsFamily:1004 -> NO,
	 * supportsFamily:1003 -> NO). Answer YES for these two families in WebKit/Safari
	 * processes only; other processes keep profile 1's answers so MPS and the rest do
	 * not choose higher-family paths this driver cannot promise. */
	if ((family == (MTLGPUFamily) 1003 || family == (MTLGPUFamily) 1004) &&
	    rw_is_webkit_process())
		answer = YES;
	/* diag_start_xudaz */
	/* (gl1407 diagnostic; remove when WebGL is confirmed) which families a process
	 * asks that profile 1 does not claim (Apple3 = 1003, Apple4 = 1004), once each. */
	if (family == (MTLGPUFamily) 1003 || family == (MTLGPUFamily) 1004) {
		static unsigned seen;
		unsigned bit = family == (MTLGPUFamily) 1003 ? 1u : 2u;

		if (!(seen & bit)) {
			seen |= bit;
			rw_print("supportsFamily:%ld -> %s (profile %lu)\n",
			         (long) family, answer ? "YES" : "NO",
			         (unsigned long) [self featureProfile]);
		}
	}
	/* diag_end_xudaz */
	return answer;
}

- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet
{
	BOOL answer = [super supportsFeatureSet:featureSet];
	const char *forced = scion_boot_arg("mtl_featureset", NULL);
	unsigned long fs = (unsigned long) featureSet;

	if (forced != NULL && strtoul(forced, NULL, 10) == fs)
		answer = YES;
	/* (gl1407) ANGLE, WebKit's WebGL renderer in the GPU process, asks
	 * -supportsFeatureSet:4 (MTLFeatureSet_iOS_GPUFamily3_v1) before it will use
	 * Metal at all. featureProfile is 1 (Apple1/Apple2 only) and answers NO there,
	 * so no WebGL context could be made. Family 3's feature sets (3_v1=4, 3_v2=7,
	 * 3_v3=10, 3_v4=14) are answered YES here without raising the profile: raising
	 * it to 2 or above aborts inside Apple's initLimits on this device. */
	if (fs == 4 || fs == 7 || fs == 10 || fs == 14) {
		answer = YES;
		/* diag_start_xudaz */
		/* (gl1407 diagnostic; remove when WebGL is confirmed) */
		static unsigned seen;
		unsigned bit = fs == 4 ? 1u : fs == 7 ? 2u : fs == 10 ? 4u : 8u;

		if (!(seen & bit)) {
			seen |= bit;
			rw_print("supportsFeatureSet:%lu -> YES (profile %lu)\n", fs,
			         (unsigned long) [self featureProfile]);
		}
		/* diag_end_xudaz */
	}
	return answer;
}

/* A placeholder, and named as one: nothing has yet measured what the kernel's gemNew will
 * give in one allocation. It only has to be non-zero for initLimits to accept it. */
- (uint64_t)maxBufferLength
{
	return 256ULL << 20;
}

/*
 * The render pipeline, by the same rule as the compute one: both of _MTLDevice's entry points
 * go through its nil -compiler, so a driver that leaves them alone gets nil and no reason.
 *
 * One asymmetry is deliberate and is the measured road rather than a shortcut. When the
 * descriptor names no vertex function, the compiler library supplies a pass-through vertex
 * stage over the whole attachment -- which is exactly how air_run has drawn every fragment
 * shader of the corpus, 255 of them compared pixel by pixel (docs/air.md). A descriptor that
 * does name one passes both modules and nothing is generated.
 */
/* (hakios, metal drill) DOES ANYBODY SPECIALISE? CoreAnimation's pipeline labels (Timg, Tcim, Tmua) and
 * the fact that every pipeline this driver builds has the same fragment entry say it picks a variant with
 * function constants; this records the request without acting on it, so the boot answers whether that is
 * true before the machinery to carry the values is written. */
/*
 * (hakios, metal 268) CoreAnimation's own shaders, chosen the way its pipeline library says.
 *
 * Until now this driver asked a function for its bitcodeData and compiled that. The library
 * it read was QuartzCore-default.metallib, and the four uber shaders in it are ONE variant
 * each -- fixed_frag_lph_cph there is 47 lines of straight passthrough. The window server
 * does not use that library's variants: CoreAnimation carries 451 variants of the same four
 * functions in /System/Library/Frameworks/QuartzCore.framework/default.pipelinelib, one per
 * pipeline shape (305 of them fixed_frag_lph_cpf, 139 fixed_frag_lph_cph, up to 87708 and
 * 9520 bytes), and picks one by the pipeline's label. Compiling the passthrough for every
 * pipeline is why the vibrancy material's rim, its corners and every textured surface came
 * out as flat vertex colour.
 *
 * This is HakiosMetalCA.m's hm_ca_* brought over: the same parse of pipelines.desc, the same
 * label lookup, the same nearest-variant walk for the pipelines CoreAnimation makes at run
 * time. What it does not do is fall back silently: a function that has no variant keeps its
 * own module, and that is printed once.
 */
#define RWA_CA_PIPELINELIB "/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib"

static NSMutableDictionary *rwa_ca_variants;     /* function label -> NSData of its module */
static NSMutableDictionary *rwa_ca_pipelines;    /* draw label -> @[vertex label, fragment label] */
static NSMutableDictionary *rwa_ca_frag_vert;    /* fragment label -> the vertex label of its pipelines */
/* (gl1150) draw label -> the fragment variant chosen for it, or "own": printed beside the
 * drawlog so a pipeline created before the capture can still be checked for its variant. */
static pthread_mutex_t rwa_choice_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary *rwa_ca_chosen;

static void
rwa_choice_set(NSString *pipeline, NSString *chosen)
{
	static NSString *const frag_prefix = @"com.apple.coreanimation.frag.";
	NSString *value = chosen != nil ? chosen : @"own";

	if (pipeline == nil)
		return;
	if ([value hasPrefix:frag_prefix])
		value = [value substringFromIndex:[frag_prefix length]];
	pthread_mutex_lock(&rwa_choice_lock);
	if (rwa_ca_chosen == nil)
		rwa_ca_chosen = [[NSMutableDictionary alloc] init];
	rwa_ca_chosen[pipeline] = value;
	pthread_mutex_unlock(&rwa_choice_lock);
}

/* (gl1151) labelString returns a C string, not an NSString: the gl1150 version
 * passed it to the dictionary as an object and crashed backboardd's first draw. */
static NSString *
rwa_choice_get_c(const char *pipeline)
{
	NSString *value = nil;
	NSString *key;

	if (pipeline == NULL)
		return nil;
	key = [NSString stringWithUTF8String:pipeline];
	pthread_mutex_lock(&rwa_choice_lock);
	if (rwa_ca_chosen != nil)
		value = rwa_ca_chosen[key];
	pthread_mutex_unlock(&rwa_choice_lock);
	return value;
}

static const void *
rwa_memmem(const void *hay, size_t hayn, const void *needle, size_t needn)
{
	const uint8_t *h = hay;

	if (needn == 0 || hayn < needn)
		return NULL;
	for (size_t i = 0; i + needn <= hayn; i++)
		if (h[i] == ((const uint8_t *) needle)[0] &&
		    memcmp(h + i, needle, needn) == 0)
			return h + i;
	return NULL;
}

static NSData *
rwa_ca_module(const uint8_t *lib, size_t size)
{
	uint64_t funcs, bc;
	uint32_t entry;

	if (size < 0x58 || memcmp(lib, "MTLB", 4) != 0)
		return nil;
	memcpy(&funcs, lib + 0x18, 8);
	memcpy(&bc, lib + 0x48, 8);
	if (funcs + 8 > size)
		return nil;
	memcpy(&entry, lib + funcs + 4, 4);
	for (uint64_t q = funcs + 8, end = funcs + 4 + entry, offt = ~0ull, mdsz = 0;
	     q + 6 <= end && q + 6 <= size;) {
		uint16_t len;

		if (memcmp(lib + q, "ENDT", 4) == 0)
			break;
		memcpy(&len, lib + q + 4, 2);
		if (memcmp(lib + q, "OFFT", 4) == 0 && len == 24 && q + 6 + 24 <= size)
			memcpy(&offt, lib + q + 6 + 16, 8);
		else if (memcmp(lib + q, "MDSZ", 4) == 0 && len == 8 && q + 6 + 8 <= size)
			memcpy(&mdsz, lib + q + 6, 8);
		q += 6 + len;
		if (offt != ~0ull && mdsz != 0 && bc + offt + mdsz <= size)
			return [NSData dataWithBytes:lib + bc + offt length:(NSUInteger) mdsz];
	}
	return nil;
}

static void
rwa_ca_load(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		NSData *desc = [NSData dataWithContentsOfFile:@RWA_CA_PIPELINELIB "/pipelines.desc"];
		NSData *funcs = [[NSData alloc] initWithContentsOfFile:@RWA_CA_PIPELINELIB "/functions"
							      options:NSDataReadingMappedIfSafe error:NULL];
		const uint8_t *d = [desc bytes], *f = [funcs bytes];
		size_t dn = [desc length], fn = [funcs length], at = 0;
		uint32_t sections = 0, off[16] = { 0 }, n;
		NSMutableArray *labels = [NSMutableArray array];

		rwa_ca_variants = [[NSMutableDictionary alloc] init];
		rwa_ca_pipelines = [[NSMutableDictionary alloc] init];
		rwa_ca_frag_vert = [[NSMutableDictionary alloc] init];
		if (desc == nil || funcs == nil || dn < 8) {
			rw_print("CoreAnimation's pipeline library is not at " RWA_CA_PIPELINELIB
			         ": every fixed_* function keeps its own module\n");
			return;
		}
		memcpy(&sections, d, 4);
		if (sections > 16 || 4 + 4 * sections > dn)
			return;
		memcpy(off, d + 4, 4 * sections);
		if (sections > 7 && off[1] + 4 <= dn) {
			memcpy(&n, d + off[1], 4);
			for (uint32_t i = 0; i < n && off[1] + 8 + 4 * i <= dn; i++) {
				uint32_t r;

				memcpy(&r, d + off[1] + 4 + 4 * i, 4);
				if (off[1] + r + 16 < dn) {
					const char *label = (const char *) d + off[1] + r + 16;

					[labels addObject:[NSString stringWithUTF8String:
					    strnlen(label, dn - off[1] - r - 16) < 200 ? label : ""]];
				}
			}
		}
		for (NSUInteger i = 0; i < [labels count]; i++) {
			const uint8_t *m = at < fn ? rwa_memmem(f + at, fn - at, "MTLB", 4) : NULL;
			uint64_t total;
			NSData *module;

			if (m == NULL || (size_t) (m - f) + 0x18 > fn)
				break;
			memcpy(&total, m + 0x10, 8);
			if ((size_t) (m - f) + total > fn)
				break;
			if ((module = rwa_ca_module(m, (size_t) total)) != nil)
				rwa_ca_variants[labels[i]] = module;
			at = (size_t) (m - f) + (size_t) total;
		}
		if (sections > 8 && off[7] + 4 <= dn) {
			memcpy(&n, d + off[7], 4);
			for (uint32_t i = 0; i < n && off[7] + 8 + 4 * i <= dn; i++) {
				uint32_t r, next = i + 1 < n ? 0 : off[8] - off[7];
				NSString *draw = nil, *vert = nil, *frag = nil;

				memcpy(&r, d + off[7] + 4 + 4 * i, 4);
				if (i + 1 < n)
					memcpy(&next, d + off[7] + 4 + 4 * (i + 1), 4);
				for (uint32_t q = r; q + 24 < next && off[7] + q + 24 < dn; q++) {
					const char *s = (const char *) d + off[7] + q;

					if (strncmp(s, "com.apple.coreanimation.", 24) != 0)
						continue;
					NSString *label = [NSString stringWithUTF8String:s];

					if ([label hasPrefix:@"com.apple.coreanimation.draw."]) draw = label;
					else if ([label hasPrefix:@"com.apple.coreanimation.vert."]) vert = label;
					else if ([label hasPrefix:@"com.apple.coreanimation.frag."]) frag = label;
					q += (uint32_t) strlen(s);
				}
				if (draw != nil && vert != nil) {
					rwa_ca_pipelines[draw] = frag != nil ? @[vert, frag] : @[vert];
					if (frag != nil)
						rwa_ca_frag_vert[frag] = vert;
				}
			}
		}
		rw_print("CoreAnimation's shaders: %lu labelled variants, %lu pipelines\n",
		         (unsigned long) [rwa_ca_variants count],
		         (unsigned long) [rwa_ca_pipelines count]);
	});
}

/*
 * (hakios, metal 269) The entry point a chosen variant carries.
 *
 * A variant is not the same function as the one the pipeline's descriptor names: the 139
 * fixed_frag_lph_cph variants are all fixed_frag_lph_cph-shaped, but the texture ones in
 * the library are compiled from fixed_frag_lph_cpf (metal 268's refusal says so by name:
 * "this module's entry point is fixed_frag_lph_cpf"). air_to_nir looks the entry up by
 * name, so the name has to come from the module that is actually being compiled, not from
 * the descriptor. The names are in the bitcode's own string table.
 */
static const char *
rwa_ca_entry_name(NSData *bits, BOOL vertex)
{
	static const char *const frag_names[] = { "fixed_frag_lph_cpf", "fixed_frag_lph_cph" };
	static const char *const vert_names[] = {
		"fixed_vert_lph_gen", "fixed_vert_lph_spc",
		"fixed_vert_lpf_gen", "fixed_vert_lpf_spc",
	};
	const char *const *names = vertex ? vert_names : frag_names;
	size_t count = vertex ? sizeof(vert_names) / sizeof(vert_names[0])
	                      : sizeof(frag_names) / sizeof(frag_names[0]);
	const uint8_t *b = [bits bytes];
	size_t n = [bits length];

	for (size_t i = 0; i < count; i++) {
		if (rwa_memmem(b, n, names[i], strlen(names[i]) + 1) != NULL)
			return names[i];
	}
	return NULL;
}

/*
 * (gl1174) A stand-in for a fragment variant this library does not name by the
 * label CoreAnimation asks for at runtime (TidaA2Xhf_Isrc, TmapA2Xhf_Idst_Isr1Clm):
 * the same shader family (the T/B/D/A/S/L groups) and the same input list (the
 * suffix after the capability flags), differing only in the optional flags
 * after X.  The lax rwa_ca_nearest was refused for non-Bvcm in gl1149 because a
 * candidate with a different input list painted a black square; requiring the
 * rest of the label and the whole input list to match rules that out.
 *
 * (gl1199) Only the two backdrop-chain labels gl1174 needed are allowed; the
 * other strict-near replacements (Ccl, Bdso, Isqr, Ixrg, LlnXhf, ...) were
 * full-screen layers and made app launch animations flash a flat colour
 * (regression bisected to gl1174; gl1173 kept them on their own module).
 * The gl1197/1198 known stand-in table is removed for the same reason: the
 * own-module fallback is not the flash source.
 */
static NSString *
rwa_ca_nearest_strict(NSString *frag)
{
	static dispatch_once_t once;
	static NSRegularExpression *form;
	static NSMutableDictionary *told;
	static NSString *const prefix = @"com.apple.coreanimation.frag.";
	NSString *best = nil;
	NSInteger bestCost = NSIntegerMax;

	if (![frag hasPrefix:prefix])
		return nil;
	dispatch_once(&once, ^{
		form = [[NSRegularExpression alloc] initWithPattern:@"^(T[a-z0-9]{3})?(B[a-z]{3})?(D[a-z]{2})?(A[0-9])(S[0-9])?(L[a-z]{2})?X([a-z]*)((?:_[A-Za-z0-9]+)*)$"
							    options:0 error:NULL];
		told = [[NSMutableDictionary alloc] init];
	});
	NSString *(^part)(NSTextCheckingResult *, NSUInteger, NSString *) =
	    ^NSString *(NSTextCheckingResult *m, NSUInteger i, NSString *of) {
		NSRange r = [m rangeAtIndex:i];

		return r.location == NSNotFound ? @"" : [of substringWithRange:r];
	};
	NSString *want = [frag substringFromIndex:[prefix length]];
	NSTextCheckingResult *w = [form firstMatchInString:want options:0
	                                             range:NSMakeRange(0, [want length])];

	if (w == nil)
		return nil;
	if (![want isEqualToString:@"TidaA2Xhf_Isrc"] &&
	    ![want isEqualToString:@"TmapA2Xhf_Idst_Isr1Clm"])
		return nil;
	for (NSString *candidate in rwa_ca_frag_vert) {
		NSString *paired;
		NSString *have;
		NSTextCheckingResult *h;
		BOOL same = YES;
		NSInteger cost = 0;

		if (![candidate hasPrefix:prefix] || rwa_ca_variants[candidate] == nil)
			continue;
		paired = rwa_ca_frag_vert[candidate];
		if (paired == nil || rwa_ca_variants[paired] == nil)
			continue;
		have = [candidate substringFromIndex:[prefix length]];
		h = [form firstMatchInString:have options:0
		                       range:NSMakeRange(0, [have length])];
		if (h == nil)
			continue;
		for (NSUInteger i = 1; same && i <= 6; i++)
			same = [part(w, i, want) isEqualToString:part(h, i, have)];
		if (!same)
			continue;
		if (![part(w, 8, want) isEqualToString:part(h, 8, have)])
			continue;
		NSString *wantFlags = part(w, 7, want), *haveFlags = part(h, 7, have);

		for (NSUInteger i = 0; i < [wantFlags length]; i++)
			cost += [haveFlags rangeOfString:[wantFlags substringWithRange:NSMakeRange(i, 1)]].location == NSNotFound ? 3 : 0;
		for (NSUInteger i = 0; i < [haveFlags length]; i++)
			cost += [wantFlags rangeOfString:[haveFlags substringWithRange:NSMakeRange(i, 1)]].location == NSNotFound ? 10 : 0;
		if (cost < bestCost || (cost == bestCost && [candidate compare:best] == NSOrderedAscending)) {
			best = candidate;
			bestCost = cost;
		}
	}
	@synchronized (told) {
		if (told[frag] == nil) {
			told[frag] = @YES;
			if (best != nil)
				rw_print("CoreAnimation's %s is not in the library: strict-near %s stands in for it\n",
				         [want UTF8String],
				         [[best substringFromIndex:[prefix length]] UTF8String]);
			else
				rw_print("CoreAnimation's %s is not in the library: strict-near nothing with the same inputs stands in for it\n",
				         [want UTF8String]);
		}
	}
	return best;
}

static NSData *
rwa_bitcode_for(id function, NSString *pipeline, BOOL vertex)
{
	NSString *name = [function respondsToSelector:@selector(name)] ? [function name] : nil;
	NSString *label = nil, *chosen = nil;
	NSData *own = ((NSData *(*)(id, SEL)) objc_msgSend)(function, sel_getUid("bitcodeData"));
	NSData *variant = nil;

	if (name == nil || ![name hasPrefix:@"fixed_"])
		return nil;
	/*
	 * (hakios, metal 275) The other half of 274's bisection: only the vibrancy family keeps
	 * its variant, everything else goes back to the module the function itself carries --
	 * metal 256's behaviour. The rim's fix lives in frag.TimgBvcmA2Xhf_Isup, so it stays;
	 * if the icon-removal button's black square and the transparent surfaces go away, the
	 * variants that draw them are the defect and the next pass enables them by kind.
	 */
	/*
	 * (hakios, metal 279) Default, not a drill: only the vibrancy family gets a variant.
	 *
	 * Every other variant was tried in metal 270 and the icon-removal button's square came
	 * out black while the icon editor's surfaces went transparent; metal 275 showed that
	 * keeping just Bvcm takes the black square away, and metal 278 showed that the editor's
	 * alpha needs the real derivative while the module's rim needs the constant. The rest
	 * of CoreAnimation's variants are a later pass, one kind at a time.
	 */
	/*
	 * (gl1149) The Reduce Transparency backdrop / two-attachment families keep their exact
	 * variant when the library has one: TimgA2S1...IsrcM0 copies color0 into color1,
	 * TcimA2Xhf_IsrcM1 / TmuaA2Xhf_Isrc_IsrcM1 read color1 and blend it into color0, Tbds and
	 * Bdso read the destination. They were running the generic fixed_frag_lph_cph while
	 * gl1147/gl1148 kept only Bvcm variants. Only an EXACT variant is used: no
	 * rwa_ca_nearest for these families (gl1146's black square was the nearest stand-in
	 * TcimBpldA2Xhf_IsrgCcl -> TcimBpldA2Xhfc_Isrc).
	 */
	/*
	 * (gl1157) gl1156's air fbprobe showed rt0 turned pure opaque black in the
	 * A2Xhf -> TimgA2Xhf_Ixrg -> BvcmA2Xhf sequence; neither A2Xhf nor
	 * TimgA2Xhf_Ixrg was in gl1149's exact white-list (gl1156 was back on the
	 * gl1152 white-list) and both still ran the function's own module. Every
	 * pipeline now takes its EXACT pair from pipelines.desc when both the
	 * fragment and vertex modules exist; non-Bvcm families never fall back to
	 * rwa_ca_nearest (gl1146's black square). The Bvcm family keeps its
	 * label/nearest path below.
	 */
	BOOL is_bvcm = pipeline != nil && [pipeline rangeOfString:@"Bvcm"].location != NSNotFound;
	/*
	 * (hakios, metal 274) A drill, by kind: every circular draw keeps its own module.
	 * metal 256 (no variants at all) draws the icon-removal button correctly; metal 270/271
	 * fill its square with black. The button's family is the Icir labels, so this is the
	 * first half of the bisection: if the square is clean now, one of these variants is the
	 * one that has no business being chosen; if it is not, the culprit is another label and
	 * the next pass takes Ired/Ialp as well.
	 */
	if (RWA_ENV("RWA_NOVARIANT_ICIR") && pipeline != nil &&
	    [pipeline rangeOfString:@"Icir"].location != NSNotFound) {
		return nil;
	}
	rwa_ca_load();
	if ([function respondsToSelector:@selector(label)])
		label = [function label];
	if (!is_bvcm) {
		NSArray *pair = pipeline != nil ? rwa_ca_pipelines[pipeline] : nil;

		if (pair != nil && [pair count] > 1 && rwa_ca_variants[pair[0]] != nil &&
		    rwa_ca_variants[pair[1]] != nil) {
			chosen = vertex ? pair[0] : pair[1];
		} else if (pipeline != nil && [pipeline hasPrefix:@"com.apple.coreanimation.draw."]) {
			NSString *spec = [pipeline substringFromIndex:[@"com.apple.coreanimation.draw." length]];
			NSRange under = [spec rangeOfString:@"_"];
			NSString *frag = under.location != NSNotFound ?
			    [@"com.apple.coreanimation.frag." stringByAppendingString:[spec substringFromIndex:NSMaxRange(under)]] : nil;
			NSString *vl = frag != nil ? rwa_ca_frag_vert[frag] : nil;

			if (frag != nil && vl != nil && rwa_ca_variants[frag] != nil &&
			    rwa_ca_variants[vl] != nil)
				chosen = vertex ? vl : frag;
		}
		variant = chosen != nil ? rwa_ca_variants[chosen] : nil;
		if (variant == nil) {
			NSString *wfrag = nil;

			if (!vertex && label != nil &&
			    [label hasPrefix:@"com.apple.coreanimation.frag."]) {
				wfrag = label;
			} else if (pipeline != nil &&
			           [pipeline hasPrefix:@"com.apple.coreanimation.draw."]) {
				NSString *spec = [pipeline substringFromIndex:
				    [@"com.apple.coreanimation.draw." length]];
				NSRange under = [spec rangeOfString:@"_"];

				if (under.location != NSNotFound)
					wfrag = [@"com.apple.coreanimation.frag."
					    stringByAppendingString:
					        [spec substringFromIndex:NSMaxRange(under)]];
			}
			if (wfrag != nil) {
				NSString *near = rwa_ca_nearest_strict(wfrag);
				NSString *v = near != nil ? rwa_ca_frag_vert[near] : nil;

				if (near != nil && v != nil && rwa_ca_variants[near] != nil &&
				    rwa_ca_variants[v] != nil) {
					chosen = vertex ? v : near;
					variant = rwa_ca_variants[chosen];
				}
			}
		}
	} else if (label != nil && (variant = rwa_ca_variants[label]) != nil) {
		chosen = label;
	} else if (pipeline != nil && rwa_ca_pipelines[pipeline] != nil) {
		NSArray *pair = rwa_ca_pipelines[pipeline];

		chosen = vertex ? pair[0] : ([pair count] > 1 ? pair[1] : nil);
		variant = chosen != nil ? rwa_ca_variants[chosen] : nil;
	} else if (pipeline != nil && [pipeline hasPrefix:@"com.apple.coreanimation.draw."]) {
		NSString *spec = [pipeline substringFromIndex:[@"com.apple.coreanimation.draw." length]];
		NSRange under = [spec rangeOfString:@"_"];
		NSString *frag = under.location != NSNotFound ?
		    [@"com.apple.coreanimation.frag." stringByAppendingString:[spec substringFromIndex:NSMaxRange(under)]] : nil;

		/* (gl1196) No rwa_ca_nearest() here: it used to stand in a different input
		 * list (TmuaBvcmA2Xhf_Iwht_Isup became TmuaBvcmA2Xhfcx_Isrc_Isqr), and the
		 * replacement read lod_bias buffer 2 and a texture where CoreAnimation
		 * bound 2 buffers and 0 textures. (gl1199) The gl1197/1198 known stand-in
		 * table is removed too: missing labels keep the function's own module. */
		if (frag != nil && rwa_ca_variants[frag] != nil) {
			chosen = vertex ? rwa_ca_frag_vert[frag] : frag;
			variant = chosen != nil ? rwa_ca_variants[chosen] : nil;
		}
	}
	/*
	 * (gl1200 diagnostic, temporary) Which module the YCbCr (SplashBoard
	 * snapshot) pipelines end up with: the requested label, the variant
	 * chosen or own when no exact variant exists.
	 */
	if (!vertex && pipeline != nil &&
	    ([pipeline rangeOfString:@"Iybr"].location != NSNotFound ||
	     [pipeline rangeOfString:@"Iyuv"].location != NSNotFound ||
	     [pipeline rangeOfString:@"Iy3p"].location != NSNotFound)) {
		static dispatch_once_t yuv_once;
		static NSMutableSet *yuv_told;

		dispatch_once(&yuv_once, ^{
			yuv_told = [[NSMutableSet alloc] init];
		});
		@synchronized (yuv_told) {
			if ([yuv_told count] < 16 && ![yuv_told containsObject:pipeline]) {
				[yuv_told addObject:pipeline];
				rw_print("yuv pipeline: %s label %s -> %s\n",
				         [pipeline UTF8String],
				         label != nil ? [label UTF8String] : "-",
				         variant != nil && chosen != nil ? [chosen UTF8String] : "own");
			}
		}
	}
	if (!vertex)
		rwa_choice_set(pipeline, variant != nil ? chosen : nil);
	return variant != nil ? variant : own;
}

- (id)newFunctionWithName:(NSString *)name constantValues:(id)values error:(NSError **)error
{
	return [self newFunctionWithName:name];
}

/*
 * (525) THE RENDER PIPELINE CACHE. CoreAnimation builds the same pipeline over and over --
 * "the 32'th pipeline asking for exactly that", label primitive_color, in one second on the
 * Today view -- and every build reads the AIR, compiles it and makes a Gallium CSO. What a
 * first visit to a page costs is mostly this; a second visit within a few seconds is cheap
 * because the page's views, and with them the pipelines, are still alive.
 *
 * The key holds every input of the build: both functions' names, the descriptor's label,
 * the sample count, the eight colour attachments with their blend state and write masks,
 * the depth attachment's format, and the vertex descriptor (attributes and layouts). Two
 * descriptors with the same key make the same pipeline; nothing else is compared, so a
 * field added here that reaches the library must be added there too.
 */
static NSMutableArray *rw_pipeline_cache;       /* of @[key, pipeline] */
static pthread_mutex_t rw_pipeline_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * (gl1374) Persistent warm-up cache for backboardd CoreAnimation render pipelines.
 * On cold boot, backboardd compiles ~45 unique render pipelines on first unlock,
 * Control Center, Today View, and Spotlight (~173 ms total pipeNew). We record
 * each compiled pipeline's inputs to /private/var/db/hakios-metal-cache/ca-warm-v1.bin
 * and precompile them on a background thread after boot so first-use animations hit
 * an already-compiled rwa_render without running AIR->NIR->Bifrost on the render thread.
 */
#define RW_WARM_PATH     "/private/var/db/hakios-metal-cache/ca-warm-v1.bin"
#define RW_WARM_MAGIC    0x57524D31u
#define RW_WARM_VERSION  1u
#define RW_WARM_MAX      160u

struct rw_warm_disk_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t key_len;
	uint32_t vert_entry_len;
	uint32_t frag_entry_len;
	uint32_t vert_air_len;
	uint32_t frag_air_len;
	uint32_t vfc_count;
	uint32_t ffc_count;
	uint32_t reserved;
	struct rwa_render_shape shape;
};

struct rw_warm_ready_slot {
	char *key;
	struct rwa_render *render;
	struct rwa_render_info info;
};

static pthread_mutex_t rw_warm_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rw_warm_rec_hash[RW_WARM_MAX];
static uint32_t rw_warm_rec_len[RW_WARM_MAX];
static unsigned rw_warm_rec_count;
static uint64_t rw_warm_live_hash[RW_WARM_MAX * 2];
static uint32_t rw_warm_live_len[RW_WARM_MAX * 2];
static unsigned rw_warm_live_count;
static struct rw_warm_ready_slot rw_warm_ready[RW_WARM_MAX];
static unsigned rw_warm_ready_count;
static bool rw_warm_started;

static bool
rw_warm_is_backboardd(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *p = getprogname();
		cached = (p != NULL && strcmp(p, "backboardd") == 0 && getenv("RW_WARM_OFF") == NULL) ? 1 : 0;
	}
	return cached != 0;
}

static uint64_t
rw_warm_fnv1a(const char *s, uint32_t len)
{
	uint64_t h = 14695981039346656037ULL;
	for (uint32_t i = 0; i < len; i++) {
		h ^= (uint8_t)s[i];
		h *= 1099511628211ULL;
	}
	return h;
}

/* Strip leading "d=0x...|" so the key is stable across reboots. */
static const char *
rw_warm_key_strip(const char *full_key, uint32_t *out_len)
{
	if (full_key == NULL)
		return NULL;
	const char *bar = strchr(full_key, '|');
	const char *k = (bar != NULL && bar[1] != '\0') ? (bar + 1) : full_key;
	size_t n = strlen(k);
	if (n == 0 || n > 4096)
		return NULL;
	*out_len = (uint32_t)n;
	return k;
}

static bool
rw_warm_hash_has(const uint64_t *hashes, const uint32_t *lens, unsigned count,
		 uint64_t h, uint32_t len)
{
	for (unsigned i = 0; i < count; i++) {
		if (hashes[i] == h && lens[i] == len)
			return true;
	}
	return false;
}

static void
rw_warm_mark_live_locked(const char *key, uint32_t len)
{
	uint64_t h = rw_warm_fnv1a(key, len);
	if (rw_warm_live_count < RW_WARM_MAX * 2 &&
	    !rw_warm_hash_has(rw_warm_live_hash, rw_warm_live_len, rw_warm_live_count, h, len)) {
		rw_warm_live_hash[rw_warm_live_count] = h;
		rw_warm_live_len[rw_warm_live_count] = len;
		rw_warm_live_count++;
	}
}

static struct rwa_render *
rw_warm_take(NSString *pipe_key, struct rwa_render_info *out_info)
{
	if (!rw_warm_is_backboardd() || pipe_key == nil)
		return NULL;
	uint32_t klen = 0;
	const char *k = rw_warm_key_strip([pipe_key UTF8String], &klen);
	if (k == NULL)
		return NULL;

	struct rwa_render *found = NULL;
	pthread_mutex_lock(&rw_warm_lock);
	rw_warm_mark_live_locked(k, klen);
	for (unsigned i = 0; i < rw_warm_ready_count; i++) {
		if (rw_warm_ready[i].key != NULL &&
		    strlen(rw_warm_ready[i].key) == klen &&
		    memcmp(rw_warm_ready[i].key, k, klen) == 0) {
			found = rw_warm_ready[i].render;
			*out_info = rw_warm_ready[i].info;
			free(rw_warm_ready[i].key);
			rw_warm_ready[i].key = NULL;
			rw_warm_ready[i].render = NULL;
			break;
		}
	}
	pthread_mutex_unlock(&rw_warm_lock);
	return found;
}

static void
rw_warm_record(NSString *pipe_key,
	       const char *vert_entry, const char *frag_entry,
	       NSData *vertex_air, NSData *fragment_air,
	       const uint32_t *vfc_idx, const uint64_t *vfc_bits, unsigned vfc_count,
	       const uint32_t *ffc_idx, const uint64_t *ffc_bits, unsigned ffc_count,
	       const struct rwa_render_shape *shape)
{
	if (!rw_warm_is_backboardd() || pipe_key == nil || fragment_air == nil)
		return;
	uint32_t klen = 0;
	const char *k = rw_warm_key_strip([pipe_key UTF8String], &klen);
	if (k == NULL)
		return;

	size_t vlen = vertex_air != nil ? [vertex_air length] : 0;
	size_t flen = [fragment_air length];
	size_t velen = vert_entry != NULL ? strlen(vert_entry) : 0;
	size_t felen = frag_entry != NULL ? strlen(frag_entry) : 0;
	if (flen == 0 || flen > 262144 || vlen > 262144 || velen > 512 || felen > 512 ||
	    vfc_count > 256 || ffc_count > 256)
		return;

	uint64_t h = rw_warm_fnv1a(k, klen);
	pthread_mutex_lock(&rw_warm_lock);
	rw_warm_mark_live_locked(k, klen);
	if (rw_warm_rec_count >= RW_WARM_MAX ||
	    rw_warm_hash_has(rw_warm_rec_hash, rw_warm_rec_len, rw_warm_rec_count, h, klen)) {
		pthread_mutex_unlock(&rw_warm_lock);
		return;
	}
	rw_warm_rec_hash[rw_warm_rec_count] = h;
	rw_warm_rec_len[rw_warm_rec_count] = klen;
	rw_warm_rec_count++;
	pthread_mutex_unlock(&rw_warm_lock);

	struct rw_warm_disk_hdr hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = RW_WARM_MAGIC;
	hdr.version = RW_WARM_VERSION;
	hdr.key_len = klen;
	hdr.vert_entry_len = (uint32_t)velen;
	hdr.frag_entry_len = (uint32_t)felen;
	hdr.vert_air_len = (uint32_t)vlen;
	hdr.frag_air_len = (uint32_t)flen;
	hdr.vfc_count = vfc_count;
	hdr.ffc_count = ffc_count;
	hdr.shape = *shape;

	size_t total = sizeof(hdr) + klen + velen + felen + vlen + flen +
	    (size_t)vfc_count * (sizeof(uint32_t) + sizeof(uint64_t)) +
	    (size_t)ffc_count * (sizeof(uint32_t) + sizeof(uint64_t));
	uint8_t *buf = malloc(total);
	if (buf == NULL)
		return;
	uint8_t *p = buf;
	memcpy(p, &hdr, sizeof(hdr)); p += sizeof(hdr);
	memcpy(p, k, klen); p += klen;
	if (velen) { memcpy(p, vert_entry, velen); p += velen; }
	if (felen) { memcpy(p, frag_entry, felen); p += felen; }
	if (vlen) { memcpy(p, [vertex_air bytes], vlen); p += vlen; }
	memcpy(p, [fragment_air bytes], flen); p += flen;
	if (vfc_count) {
		memcpy(p, vfc_idx, vfc_count * sizeof(uint32_t)); p += vfc_count * sizeof(uint32_t);
		memcpy(p, vfc_bits, vfc_count * sizeof(uint64_t)); p += vfc_count * sizeof(uint64_t);
	}
	if (ffc_count) {
		memcpy(p, ffc_idx, ffc_count * sizeof(uint32_t)); p += ffc_count * sizeof(uint32_t);
		memcpy(p, ffc_bits, ffc_count * sizeof(uint64_t)); p += ffc_count * sizeof(uint64_t);
	}

	int fd = open(RW_WARM_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		ssize_t wr = write(fd, buf, total);
		(void)wr;
		close(fd);
	}
	free(buf);
}

static bool
rw_warm_read_exact(int fd, void *dst, size_t n)
{
	uint8_t *p = (uint8_t *)dst;
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(fd, p + got, n - got);
		if (r <= 0)
			return false;
		got += (size_t)r;
	}
	return true;
}

static void *
rw_warm_thread_fn(void *arg)
{
	struct rwa_device *mdev = (struct rwa_device *)arg;

	/* (gl1379) Prewarm immediately under the Apple boot logo; no fixed sleep. */
	int fd = open(RW_WARM_PATH, O_RDONLY);
	if (fd < 0) {
		hakios_boot_ready_signal("cawarm");
		return NULL;
	}

	uint64_t t0 = perf_now_ns();
	unsigned total = 0, built = 0;
	while (total < RW_WARM_MAX) {
		struct rw_warm_disk_hdr hdr;
		if (!rw_warm_read_exact(fd, &hdr, sizeof(hdr)))
			break;
		if (hdr.magic != RW_WARM_MAGIC || hdr.version != RW_WARM_VERSION ||
		    hdr.key_len == 0 || hdr.key_len > 4096 ||
		    hdr.vert_entry_len > 512 || hdr.frag_entry_len > 512 ||
		    hdr.vert_air_len > 262144 || hdr.frag_air_len == 0 || hdr.frag_air_len > 262144 ||
		    hdr.vfc_count > 256 || hdr.ffc_count > 256)
			break;

		size_t pay = (size_t)hdr.key_len + hdr.vert_entry_len + hdr.frag_entry_len +
		    hdr.vert_air_len + hdr.frag_air_len +
		    (size_t)hdr.vfc_count * (sizeof(uint32_t) + sizeof(uint64_t)) +
		    (size_t)hdr.ffc_count * (sizeof(uint32_t) + sizeof(uint64_t));
		uint8_t *buf = malloc(pay);
		if (buf == NULL)
			break;
		if (!rw_warm_read_exact(fd, buf, pay)) {
			free(buf);
			break;
		}
		total++;

		const uint8_t *p = buf;
		const char *key = (const char *)p; p += hdr.key_len;
		char ventry[513], fentry[513];
		if (hdr.vert_entry_len) { memcpy(ventry, p, hdr.vert_entry_len); ventry[hdr.vert_entry_len] = '\0'; p += hdr.vert_entry_len; }
		else ventry[0] = '\0';
		if (hdr.frag_entry_len) { memcpy(fentry, p, hdr.frag_entry_len); fentry[hdr.frag_entry_len] = '\0'; p += hdr.frag_entry_len; }
		else fentry[0] = '\0';
		const void *vair = hdr.vert_air_len ? (const void *)p : NULL; p += hdr.vert_air_len;
		const void *fair = (const void *)p; p += hdr.frag_air_len;
		const uint32_t *vfc_idx = hdr.vfc_count ? (const uint32_t *)p : NULL; p += hdr.vfc_count * sizeof(uint32_t);
		const uint64_t *vfc_bits = hdr.vfc_count ? (const uint64_t *)p : NULL; p += hdr.vfc_count * sizeof(uint64_t);
		const uint32_t *ffc_idx = hdr.ffc_count ? (const uint32_t *)p : NULL; p += hdr.ffc_count * sizeof(uint32_t);
		const uint64_t *ffc_bits = hdr.ffc_count ? (const uint64_t *)p : NULL;

		uint64_t h = rw_warm_fnv1a(key, hdr.key_len);
		bool skip = false;
		pthread_mutex_lock(&rw_warm_lock);
		if (rw_warm_rec_count < RW_WARM_MAX &&
		    !rw_warm_hash_has(rw_warm_rec_hash, rw_warm_rec_len, rw_warm_rec_count, h, hdr.key_len)) {
			rw_warm_rec_hash[rw_warm_rec_count] = h;
			rw_warm_rec_len[rw_warm_rec_count] = hdr.key_len;
			rw_warm_rec_count++;
		}
		if (rw_warm_hash_has(rw_warm_live_hash, rw_warm_live_len, rw_warm_live_count, h, hdr.key_len) ||
		    rw_warm_ready_count >= RW_WARM_MAX) {
			skip = true;
		}
		pthread_mutex_unlock(&rw_warm_lock);

		if (!skip) {
			struct rwa_render_info info;
			char why[256] = { 0 };
			memset(&info, 0, sizeof(info));
			struct rwa_render *r = NULL;
			if (mesa.render_create_fc != NULL) {
				r = mesa.render_create_fc(mdev,
				    vair, hdr.vert_air_len, hdr.vert_entry_len ? ventry : NULL,
				    vfc_idx, vfc_bits, hdr.vfc_count,
				    fair, hdr.frag_air_len, hdr.frag_entry_len ? fentry : NULL,
				    ffc_idx, ffc_bits, hdr.ffc_count,
				    &hdr.shape, &info, why, sizeof(why));
			} else if (mesa.render_create != NULL) {
				r = mesa.render_create(mdev,
				    vair, hdr.vert_air_len, hdr.vert_entry_len ? ventry : NULL,
				    fair, hdr.frag_air_len, hdr.frag_entry_len ? fentry : NULL,
				    &hdr.shape, &info, why, sizeof(why));
			}
			if (r != NULL) {
				char *kcopy = malloc(hdr.key_len + 1);
				if (kcopy != NULL) {
					memcpy(kcopy, key, hdr.key_len);
					kcopy[hdr.key_len] = '\0';
					pthread_mutex_lock(&rw_warm_lock);
					if (rw_warm_ready_count < RW_WARM_MAX &&
					    !rw_warm_hash_has(rw_warm_live_hash, rw_warm_live_len, rw_warm_live_count, h, hdr.key_len)) {
						rw_warm_ready[rw_warm_ready_count].key = kcopy;
						rw_warm_ready[rw_warm_ready_count].render = r;
						rw_warm_ready[rw_warm_ready_count].info = info;
						rw_warm_ready_count++;
						built++;
						r = NULL;
						kcopy = NULL;
					}
					pthread_mutex_unlock(&rw_warm_lock);
					free(kcopy);
				}
				if (r != NULL && mesa.render_destroy != NULL)
					mesa.render_destroy(r);
			}
			/* Yield briefly between compiles so foreground rendering stays smooth. */
			usleep(4000);
		}
		free(buf);
	}
	close(fd);
	if (total > 0) {
		double ms = (double)(perf_now_ns() - t0) / 1e6;
		rw_print("ca-warm: prewarmed %u/%u pipelines in %.1f ms\n", built, total, ms);
	}
	hakios_boot_ready_signal("cawarm");
	return NULL;
}

static void
rw_boot_signal_wallpaper_once(void)
{
	static int signaled = 0;
	static int commits = 0;
	if (__atomic_load_n(&signaled, __ATOMIC_RELAXED))
		return;
	const char *p = getprogname();
	if (p == NULL || strstr(p, "Poster") == NULL)
		return;
	int c = __atomic_add_fetch(&commits, 1, __ATOMIC_RELAXED);
	if (c == 1) {
		/* Static wallpapers may only commit a few frames; guarantee signal after 1.2s. */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1200 * NSEC_PER_MSEC),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			if (__atomic_exchange_n(&signaled, 1, __ATOMIC_ACQ_REL) == 0) {
				hakios_boot_ready_signal("wallpaper");
			}
		});
	}
	/* Dynamic CollectionsPoster renders multiple animated blobs across ~20+ initial commits. */
	if (c >= 20 && __atomic_exchange_n(&signaled, 1, __ATOMIC_ACQ_REL) == 0) {
		hakios_boot_ready_signal("wallpaper");
	}
}

static void
rw_warm_start(struct rwa_device *mdev)
{
	/* (gl1403) Skip boot-time background pipeline prewarm (Mesa disk shader cache stays active). */
	const char *en = getenv("RWA_BOOT_WARM");
	if (en == NULL || *en != '1')
		return;
	if (!rw_warm_is_backboardd() || mdev == NULL)
		return;
	pthread_mutex_lock(&rw_warm_lock);
	if (rw_warm_started) {
		pthread_mutex_unlock(&rw_warm_lock);
		return;
	}
	rw_warm_started = true;
	pthread_mutex_unlock(&rw_warm_lock);

	pthread_t tid;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&tid, &attr, rw_warm_thread_fn, mdev) != 0) {
		pthread_mutex_lock(&rw_warm_lock);
		rw_warm_started = false;
		pthread_mutex_unlock(&rw_warm_lock);
	}
	pthread_attr_destroy(&attr);
}

static bool
rw_pipeline_cache_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *v = getenv("RWA_PIPE_CACHE");

		on = v == NULL || v[0] != '0';
	}
	return on != 0;
}

/* (gl1421) FNV-1a over the AIR (and its length): the identity of the shader code.
 * ANGLE names every generated function main0 and leaves the pipeline label nil, so
 * function names and render state alone made different shaders with different texture
 * bindings/types collide in rw_pipeline_cache and reuse each other's pipeline. */
static uint64_t
rw_air_hash(NSData *air)
{
	const uint8_t *p = air != nil ? (const uint8_t *)[air bytes] : NULL;
	NSUInteger n = air != nil ? [air length] : 0;
	uint64_t h = 1469598103934665603ull;

	if (p == NULL)
		return 0;
	for (NSUInteger i = 0; i < n; i++) {
		h ^= (uint64_t) p[i];
		h *= 1099511628211ull;
	}
	return h ^ ((uint64_t) n * 1099511628211ull);
}

static NSString *
rw_pipeline_key(id device, id descriptor, id vertex, id fragment,
                NSData *vertex_air, NSData *fragment_air,
                const char *ventry, const char *fentry)
{
	NSMutableString *k = [NSMutableString stringWithCapacity:512];

	/* (527) the device is part of the key: a pipeline is a Mesa context's object, and this
	 * cache is static, so two devices in one process would otherwise share one. */
	[k appendFormat:@"d=%p|v=%@|f=%@|l=%@|s=%lu", device,
	 vertex != nil ? [vertex name] : @"-", [fragment name],
	 [descriptor label] != nil ? [descriptor label] : @"-",
	 (unsigned long)[descriptor sampleCount]];
	rw_fc_append(k, "vf", vertex);
	rw_fc_append(k, "ff", fragment);
	for (unsigned i = 0; i < 8; i++) {
		id a = [[descriptor colorAttachments] objectAtIndexedSubscript:i];

		[k appendFormat:@"|c%u=%lu,%d,%lu,%lu,%lu,%lu,%lu,%lu,%lu", i,
		 (unsigned long)[a pixelFormat], (int)[a isBlendingEnabled],
		 (unsigned long)[a sourceRGBBlendFactor], (unsigned long)[a destinationRGBBlendFactor],
		 (unsigned long)[a rgbBlendOperation], (unsigned long)[a sourceAlphaBlendFactor],
		 (unsigned long)[a destinationAlphaBlendFactor], (unsigned long)[a alphaBlendOperation],
		 (unsigned long)[a writeMask]];
	}
	[k appendFormat:@"|d=%lu", (unsigned long)[descriptor depthAttachmentPixelFormat]];
	{
		id vd = [descriptor vertexDescriptor];

		if (vd != nil) {
			for (unsigned i = 0; i < 31; i++) {
				id a = [[vd attributes] objectAtIndexedSubscript:i];

				if (a == nil || (unsigned long)[a format] == 0)
					continue;
				[k appendFormat:@"|a%u=%lu,%lu,%lu", i, (unsigned long)[a format],
				 (unsigned long)[a offset], (unsigned long)[a bufferIndex]];
			}
			for (unsigned i = 0; i < 31; i++) {
				id l = [[vd layouts] objectAtIndexedSubscript:i];

				if (l == nil || (unsigned long)[l stride] == 0)
					continue;
				[k appendFormat:@"|y%u=%lu,%lu,%lu", i, (unsigned long)[l stride],
				 (unsigned long)[l stepFunction], (unsigned long)[l stepRate]];
			}
		}
	}
	[k appendFormat:@"|vh=%016llx|fh=%016llx|ve=%s|fe=%s",
	 (unsigned long long) rw_air_hash(vertex_air),
	 (unsigned long long) rw_air_hash(fragment_air),
	 ventry != NULL ? ventry : "-", fentry != NULL ? fentry : "-"];
	return k;
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
				     error:(NSError **)error
{
	struct perf_scope gl_p_scope __attribute__((cleanup(perf_scope_done), unused)) =
		{ PERF_RES_PIPE, perf_now_ns(), 0 };
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (descriptor == nil) {
		return [self fail:error with:@"no render pipeline descriptor"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: either the GPU "
					     @"was not started (gpu=1 for the Adreno, mali=9 for "
					     @"the Mali) or libhakiosair.dylib is "
					     @"missing or older than this driver"];
	}
	if (mesa.render_create == NULL) {
		/* The order of these two matters: the first version asked about render_create
		 * first and would have told a caller that a library which never loaded "can
		 * compute but not yet draw", which is a sentence about a library that is not
		 * there. */
		return [self fail:error with:@"this compiler library can compute but not yet "
					     @"draw"];
	}

	id vertex = [descriptor vertexFunction];
	id fragment = [descriptor fragmentFunction];

	if (fragment == nil) {
		return [self fail:error with:@"the descriptor has no fragment function, and this "
					     @"driver has nothing to draw without one"];
	}
	if (![fragment respondsToSelector:bitcode] ||
	    (vertex != nil && ![vertex respondsToSelector:bitcode])) {
		return [self fail:error with:@"a function in this descriptor does not answer "
					     @"bitcodeData, so its AIR cannot be read"];
	}
	NSData *fragment_air = ((NSData *(*)(id, SEL))objc_msgSend)(fragment, bitcode);
	NSData *vertex_air = vertex != nil ?
	    ((NSData *(*)(id, SEL))objc_msgSend)(vertex, bitcode) : nil;
	/*
	 * (hakios, metal 268) ... and then CoreAnimation's own variant for this pipeline, when
	 * its library has one. The function's own bitcodeData is the single uber-shader variant
	 * in QuartzCore-default.metallib, which for fixed_frag_lph_cph is a passthrough.
	 */
	const char *variant_frag_entry = NULL, *variant_vert_entry = NULL;

	if (!RWA_ENV("RWA_CAVARIANTS")) {
		NSData *fv = rwa_bitcode_for(fragment, [descriptor label], NO);
		NSData *vv = vertex != nil ? rwa_bitcode_for(vertex, [descriptor label], YES) : nil;

		if (fv != nil) {
			fragment_air = fv;
			variant_frag_entry = rwa_ca_entry_name(fv, NO);
		}
		if (vv != nil) {
			vertex_air = vv;
			variant_vert_entry = rwa_ca_entry_name(vv, YES);
		}
	}

	if (fragment_air == nil || [fragment_air length] == 0) {
		return [self fail:error with:@"the fragment function has no bitcode"];
	}
	/* (gl1421) built already? the same key AND the same AIR means the same pipeline. */
	NSString *pipe_key = rw_pipeline_cache_on() ?
	    rw_pipeline_key(self, descriptor, vertex, fragment, vertex_air, fragment_air,
			    variant_vert_entry, variant_frag_entry) : nil;

	if (pipe_key != nil) {
		pthread_mutex_lock(&rw_pipeline_lock);
		for (NSUInteger i = 0; i < [rw_pipeline_cache count]; i++) {
			NSArray *e = [rw_pipeline_cache objectAtIndex:i];

			if ([e objectAtIndex:0] == pipe_key || [[e objectAtIndex:0] isEqual:pipe_key]) {
				id pipe = [[e objectAtIndex:1] retain];

				pthread_mutex_unlock(&rw_pipeline_lock);
				return pipe;
			}
		}
		pthread_mutex_unlock(&rw_pipeline_lock);
	}

	struct rwa_render_shape shape = { .sample_count = (unsigned)[descriptor sampleCount] };
	/*
	 * (hakios, metal 304) The rule, not a list: every pipeline gets the plane derivative
	 * except attachment 2 / surface 1, which is the icon editor's own draw and the one
	 * place the hardware derivative is what draws alpha (metal 276/286/287).
	 */
	{
		NSString *fwlabel = [descriptor label];

		if (fwlabel == nil || strstr([fwlabel UTF8String], "A2S1") == NULL)
			shape.fwidth_analytic = 1;
	}

	/*
	 * THE COLOUR ATTACHMENTS, each one's format AND ITS BLEND STATE.
	 *
	 * The blend half is what the home screen was missing: with no blend state in the
	 * contract the library made every pipeline opaque, and CoreAnimation composites with
	 * PREMULTIPLIED ALPHA -- so a label layer whose background is transparent black was
	 * drawn as opaque black, which is the black box behind every icon name in the
	 * photographs.
	 *
	 * All eight are read, as the formats are, and for the same reason: Apple's array
	 * answers -objectAtIndexedSubscript: for every index in range and an attachment an
	 * application never touched holds Apple's own defaults -- blendingEnabled NO,
	 * writeMask All, the factors One and Zero, both operations Add (MTLRenderPipeline.h).
	 * Nothing is interpreted here. Every number goes across as Metal's own and the
	 * library maps the three enumerations by table, because a cast between them is wrong:
	 * MTLBlendFactor and pipe_blendfactor agree on two of nineteen values and
	 * MTLColorWriteMask's bits run in the opposite order to Gallium's colormask.
	 *
	 * `color_blend_count` is set to eight -- all eight entries filled in -- and NOT to
	 * the attachment count: a zero there means "this shape carries no blend state at
	 * all", which is the old opaque behaviour, and that is a thing this driver must never
	 * say by accident.
	 */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		unsigned format = attachment != nil ? (unsigned)[attachment pixelFormat] : 0;

		shape.color_format[i] = format;
		if (format != 0) {
			shape.color_count = i + 1;
		}
		if (attachment == nil) {
			/* an array that answered nil has no defaults to pass on, so this
			 * entry says what Metal's own untouched descriptor says: no
			 * blending, every channel written */
			shape.color_blend[i].write_mask = 0xf;   /* MTLColorWriteMaskAll */
			continue;
		}
		shape.color_blend[i].blending_enabled =
		    [attachment isBlendingEnabled] ? 1 : 0;
		shape.color_blend[i].rgb_blend_operation =
		    (unsigned)[attachment rgbBlendOperation];
		shape.color_blend[i].alpha_blend_operation =
		    (unsigned)[attachment alphaBlendOperation];
		shape.color_blend[i].source_rgb_blend_factor =
		    (unsigned)[attachment sourceRGBBlendFactor];
		shape.color_blend[i].destination_rgb_blend_factor =
		    (unsigned)[attachment destinationRGBBlendFactor];
		shape.color_blend[i].source_alpha_blend_factor =
		    (unsigned)[attachment sourceAlphaBlendFactor];
		shape.color_blend[i].destination_alpha_blend_factor =
		    (unsigned)[attachment destinationAlphaBlendFactor];
		shape.color_blend[i].write_mask = (unsigned)[attachment writeMask];
	}
	shape.color_blend_count = 8;
	/* (hakios, metal drill) RWA_FORCE_BLEND: attachment 0 premultiplied source-over even where the
	 * descriptor says no blending. The row caps in Settings are drawn with a rounded 9-slice whose corners
	 * are transparent black, and the draw's own corners come back (0,0,0,0): with blending off that is the
	 * black corner the panel shows. Opaque draws are unchanged by it (alpha 1 makes source-over a copy).
	 */
	if (RWA_ENV("RWA_FORCE_BLEND") && shape.color_blend_count > 0) {
		if (!shape.color_blend[0].blending_enabled) {
			shape.color_blend[0].blending_enabled = 1;
			shape.color_blend[0].source_rgb_blend_factor = 1;   /* One */
			shape.color_blend[0].destination_rgb_blend_factor = 5;   /* OneMinusSourceAlpha */
			shape.color_blend[0].source_alpha_blend_factor = 1;
			shape.color_blend[0].destination_alpha_blend_factor = 5;
			shape.color_blend[0].rgb_blend_operation = 0;
			shape.color_blend[0].alpha_blend_operation = 0;
		}
	}
	/* Both aspect formats, as Metal's descriptor has them, and the library requires
	 * them to name one texture: an application with a combined format sets the same
	 * MTLPixelFormat on both, because there is one attachment behind the two
	 * properties. Passing them through separately rather than folding them here is
	 * what lets the library refuse a descriptor that names two different formats by
	 * name instead of this driver picking one of them. */
	shape.depth_format = (unsigned)[descriptor depthAttachmentPixelFormat];
	shape.stencil_format = (unsigned)[descriptor stencilAttachmentPixelFormat];

	/*
	 * THE VERTEX DESCRIPTOR, which is what the window server asked this driver for and
	 * did not get: one pipeline specification was refused 80 times with "reads vertex
	 * attributes ([[stage_in]]), and this contract carries no vertex attribute layout"
	 * (docs/metal.md 10.44, 10.45), because the layout lives here and nowhere in the AIR.
	 *
	 * Both of Metal's arrays are read whole, index by index, and passed through as
	 * Metal's own numbers -- the library decides what it can honour and refuses the
	 * rest BY NAME, which is the half this driver must not do for it: a format a6xx
	 * cannot fetch and an offset past twelve bits are both things freedreno would take
	 * silently (air_metal.h has the register fields).
	 *
	 * There is no count to read on either side. Apple's arrays answer
	 * -objectAtIndexedSubscript: for every index in range and a descriptor an
	 * application never touched holds MTLVertexFormatInvalid in every attribute, which
	 * is what the library reads as "not configured" -- so the loop is the whole array
	 * and the formats decide. The range is Apple's 31 of each, from the feature tables,
	 * and asking past it would raise.
	 */
	MTLVertexDescriptor *vd = [descriptor vertexDescriptor];

	if (vd != nil) {

		for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
			MTLVertexAttributeDescriptor *a =
			    [[vd attributes] objectAtIndexedSubscript:i];
			unsigned format = a != nil ? (unsigned)[a format] : 0;

			if (format == 0) {
				continue;
			}
			shape.vertex_attribute[i].format = format;
			shape.vertex_attribute[i].offset = (unsigned)[a offset];
			shape.vertex_attribute[i].buffer_index = (unsigned)[a bufferIndex];
		}
		for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
			MTLVertexBufferLayoutDescriptor *l =
			    [[vd layouts] objectAtIndexedSubscript:k];

			if (l == nil) {
				continue;
			}
			shape.vertex_layout[k].stride = (unsigned)[l stride];
			shape.vertex_layout[k].step_function = (unsigned)[l stepFunction];
			shape.vertex_layout[k].step_rate = (unsigned)[l stepRate];
		}
	}

	char why[512] = { 0 };
	struct rwa_render_info info = { 0 };
	rw_trace("pipeline: render_create begin (%s / %s)",
		 vertex != nil ? [[vertex name] UTF8String] : "(generated)",
		 fragment != nil ? [[fragment name] UTF8String] : "(none)");
	/*
	 * (hakios, metal 259) One pipeline, by the label CoreAnimation gave it, gets the
	 * library's constant-colour fragment instead of its own. The label is the only thing
	 * that tells the vibrancy material apart -- it and every other draw share the fragment
	 * entry fixed_frag_lph_cph (metal 257).
	 */
	const char *frag_entry = variant_frag_entry != NULL
	                             ? variant_frag_entry
	                             : (fragment != nil && [fragment name] != nil
	                                ? [[fragment name] UTF8String] : NULL);
	const char *vert_entry = variant_vert_entry != NULL
	                             ? variant_vert_entry
	                             : (vertex != nil && [vertex name] != nil
	                                ? [[vertex name] UTF8String] : NULL);
	{
		NSString *plabel = [descriptor label];

		if (RWA_ENV("RWA_SOLIDBVCM") && plabel != nil &&
		    strstr([plabel UTF8String], "Bvcm") != NULL) {
			frag_entry = "hakios-solid";
		}
	}
	unsigned vertex_fc_count = 0, fragment_fc_count = 0;
	const struct rw_fc_value *vertex_fc = rw_fc_get(vertex, &vertex_fc_count);
	const struct rw_fc_value *fragment_fc = rw_fc_get(fragment, &fragment_fc_count);
	uint32_t *vertex_fc_index = NULL, *fragment_fc_index = NULL;
	uint64_t *vertex_fc_bits = NULL, *fragment_fc_bits = NULL;
	bool vertex_fc_ok = rw_fc_split(vertex_fc, vertex_fc_count, &vertex_fc_index,
					&vertex_fc_bits);
	bool fragment_fc_ok = rw_fc_split(fragment_fc, fragment_fc_count, &fragment_fc_index,
					  &fragment_fc_bits);
	struct rwa_render *render = rw_warm_take(pipe_key, &info);
	bool warm_hit = (render != NULL);

	if (render == NULL) {
		if (mesa.render_create_fc != NULL) {
			render = mesa.render_create_fc(_mesa,
			    vertex_air != nil ? [vertex_air bytes] : NULL,
			    vertex_air != nil ? [vertex_air length] : 0,
			    vert_entry,
			    vertex_fc_index, vertex_fc_bits, vertex_fc_ok ? vertex_fc_count : 0,
			    [fragment_air bytes], [fragment_air length], frag_entry,
			    fragment_fc_index, fragment_fc_bits,
			    fragment_fc_ok ? fragment_fc_count : 0,
			    &shape, &info, why, sizeof(why));
		} else {
			render = mesa.render_create(_mesa,
			    vertex_air != nil ? [vertex_air bytes] : NULL,
			    vertex_air != nil ? [vertex_air length] : 0,
			    vert_entry,
			    [fragment_air bytes], [fragment_air length], frag_entry,
			    &shape, &info, why, sizeof(why));
		}
		if (render != NULL) {
			rw_warm_record(pipe_key, vert_entry, frag_entry,
			    vertex_air, fragment_air,
			    vertex_fc_index, vertex_fc_bits, vertex_fc_ok ? vertex_fc_count : 0,
			    fragment_fc_index, fragment_fc_bits, fragment_fc_ok ? fragment_fc_count : 0,
			    &shape);
		}
	}
	(void)warm_hit;
	free(vertex_fc_index);
	free(vertex_fc_bits);
	free(fragment_fc_index);
	free(fragment_fc_bits);
	rw_trace("pipeline: render_create returned %p", (void *) render);

	if (render == NULL) {
		if (vertex_fc_count != 0 || fragment_fc_count != 0) {
			/* (gl1265) refusals get their own generous budget: the shared 12-line
			 * created/refused note was exhausted before VectorKit's SinglePassRouteLine
			 * (the navigation route line) was refused, so the reason never reached the
			 * log and the missing route could not be attributed. */
			static unsigned vk_refused_notes;
			if (vk_refused_notes < 96) {
				vk_refused_notes++;
				rw_print("[hakiosair] VectorKit pipeline refused: %s / %s "
				         "(fc %u/%u): %s\n",
				         rw_function_name(vertex), rw_function_name(fragment),
				         vertex_fc_count, fragment_fc_count, why);
			}
		}
		/* PRINTED as well as returned, and RW_AGAIN because the same specification
		 * is asked for over and over: -fail: puts the sentence in an NSError and
		 * nothing more, and whether anyone ever sees it is then the caller's
		 * business -- CoreAnimation discards this error and retries. A refusal that
		 * reaches no log is a refusal nobody can grep for, which makes the whole
		 * "refused by name" discipline unobservable from a boot: one pipeline
		 * specification was declined 80 times over 42 lives of backboardd before the
		 * vertex layout existed, and that number had to be counted by hand. */
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	{
		HakiosMetalRenderPipeline *pipe =
		    [[HakiosMetalRenderPipeline alloc] initWithHakiosDevice:self
								     render:render
								       info:&info
								 descriptor:descriptor];

		if (pipe != nil && pipe_key != nil) {
			pthread_mutex_lock(&rw_pipeline_lock);
			if (rw_pipeline_cache == nil)
				rw_pipeline_cache = [[NSMutableArray alloc] init];
			[rw_pipeline_cache addObject:@[pipe_key, pipe]];
			pthread_mutex_unlock(&rw_pipeline_lock);
		}
		return pipe;
	}
}

- (id)newRenderPipelineStateWithDescriptor:(id)descriptor
				   options:(NSUInteger)options
				reflection:(id *)reflection
				     error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;   /* reflection is Metal's compiler's, and ours is nil */
	}
	return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}

/*
 * The asynchronous forms, and they are not a convenience: without them Metal's own versions
 * send the pipeline request to the nil compiler, return, and NEVER CALL THE HANDLER -- so an
 * application that builds a pipeline asynchronously waits for ever instead of being told no.
 * Reversing the four entry points is what turned that up (0x181aabc48 and 0x181aabccc both
 * end in a stack block handed to the compiler), and a hang is the one failure mode that
 * cannot be read out of a log.
 *
 * Building synchronously and calling the handler at once is allowed: Metal does not promise
 * the handler runs later, only that it runs.
 */
- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
			   completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
				     options:(NSUInteger)options
			   completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor
						     options:options
						  reflection:&reflection
						       error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/*
 * The mesh forms are the opposite hazard: they are NOT routed through the compiler, they ask
 * the mesh descriptor for a plain render pipeline descriptor and re-enter one of the four
 * forms above on self (0x181aabf60 and its three neighbours). Inherited, they would hand a
 * mesh pipeline to a vertex-and-fragment builder and produce something built wrong instead of
 * a refusal. Mesh shaders are an A14-and-later feature and nothing here implements them.
 */
- (id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
				       options:(NSUInteger)options
				    reflection:(id *)reflection
					 error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self fail:error with:@"mesh pipelines are not implemented, and the inherited "
				     @"path would have built this one as a vertex pipeline"];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
					 options:(NSUInteger)options
			       completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;

	(void)[self newRenderPipelineStateWithMeshDescriptor:descriptor options:options
						 reflection:NULL error:&error];
	if (handler != NULL) {
		handler(nil, nil, error);
	}
}

/* A texture is Metal's descriptor handed through to the compiler library in Metal's own
 * terms; a pixel format it cannot translate is refused by name, because a format that is
 * almost right computes a wrong picture instead of failing. */
/*
 * THE SELECTORS THE PROTOCOLS DO NOT LIST, and this is the second time one of them has killed a
 * process. owes.py counts what the protocols require and found nothing missing; these are
 * declared on Apple's counterpart CLASSES -- AGXA11FamilyDevice and IOGPUMetalDevice -- which our
 * device does not descend from, so nothing in the chain answers them and no protocol says so.
 * tools/metal/owesclass.py counts that other list: 343 such selectors, 72 of which something in
 * this image actually sends, and NONE of the 72 behind a -respondsToSelector:. QuartzCore does not
 * ask, it sends. So every one of them is terminate(), not a composite that merely looks wrong --
 * which is what setProtectionOptions: did to the window server and what the first of these just
 * did to mediaserverd.
 *
 * A texture LAYOUT answers bytes-per-row, image stride, size and alignment for a descriptor
 * without allocating anything, so CoreAnimation can size an IOSurface before it has a texture.
 * nil is the honest answer rather than a measured one: CA::Render::new_mtl_texture_layout hands
 * our result straight back to its own caller, and that caller is in no other image of this cache,
 * so whether a nil is tolerated is unknown. If the log says it is not, the next step is a small
 * object over the arithmetic -newTextureWithDescriptor: below already does.
 */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor
			isHeapOrBufferBacked:(BOOL)backed
{
	(void)descriptor;
	(void)backed;
	RW_ONCE("hakiosmetal: a texture layout was asked for and this driver has none to give; "
		"CoreAnimation sizes a surface with it before any texture exists, and nil is the "
		"answer until a boot says nil is not tolerated\n");
	return nil;
}

/*
 * A resource group names resources whose cache lines the GPU may drop at the end of a pass -- an
 * AGX cache-management optimisation this port has no control over. nil here is not a guess: the
 * caller tests it (cbz x0 in CA::OGL::MetalContext::mark_cache_drop_hints) and composites without
 * it, and a nil also leaves the counter at zero, which makes -encodeCacheHintTag:... and
 * -encodeCacheHintFinalize:... unreachable. One nil answers three selectors, which is the right
 * shape: refuse where the decision is made rather than at each leaf.
 */
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources;
	(void)count;
	return nil;
}

/*
 * Overriding this keeps _MTLDevice's own body from running on our device, and that body is what
 * sends -copyIOSurfaceSharedTextureProperties: and -sparseSurfaceDefaultValue, neither of which
 * we answer. So one override closes three. It agrees with -newSharedTextureHandle below, which
 * answers nil for the same reason: nothing here is shared between processes.
 */
- (id)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	(void)descriptor;
	return nil;
}

/*
 * A texture over memory the CALLER allocated, which CoreAnimation's update_texture stores and
 * uses (docs/metal.md 10.48, selector 5 of the class-declared list). It is answered by name
 * rather than left unrecognized, because an unrecognized selector is terminate() and a named nil
 * is a line in the log -- mediaserverd died 43 times on the one above this before it was
 * answered at all.
 *
 * nil and not a texture, because the contract has no call for it. rwa_texture_from_surface takes
 * an IOSurface, which the kernel hands over as a buffer (kHakiosSurface); a bare pointer into
 * the caller's address space is a different import, and a texture made by copying instead would
 * be wrong in a way nothing would report: the caller writes to its own pages and expects the
 * texture to change.
 */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length
		     descriptor:(MTLTextureDescriptor *)descriptor
		    deallocator:(void (^)(void *, NSUInteger))deallocator
{
	char why[256] = { 0 };

	if (bytes == NULL || length == 0 || descriptor == nil || _mesa == NULL ||
	    mesa.texture_create == NULL || mesa.texture_write == NULL) {
		return nil;
	}
	struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[descriptor pixelFormat],
		.type = (unsigned)[descriptor textureType],
		.width = (unsigned)[descriptor width],
		.height = (unsigned)[descriptor height],
		.depth = (unsigned)[descriptor depth],
		.array_length = (unsigned)[descriptor arrayLength],
		.mip_levels = (unsigned)[descriptor mipmapLevelCount],
		.sample_count = (unsigned)[descriptor sampleCount],
		.usage = (unsigned)[descriptor usage],
	};
	struct rwa_texture *texture = mesa.texture_create(_mesa, &shape, why, sizeof(why));
	if (texture == NULL) {
		return nil;
	}
	unsigned origin[3] = { 0, 0, 0 };
	unsigned size[3] = { shape.width, shape.height ? shape.height : 1, 1 };
	if (mesa.texture_write(texture, 0, 0, origin, size, bytes, 0, why, sizeof(why)) != 0) {
		mesa.texture_destroy(texture);
		return nil;
	}
	HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self
								   texture:texture
								     shape:&shape];
	/* (gl1238) Only retain the caller's raw pointer when ownership is transferred
	 * via a deallocator block; with deallocator == nil, rely on the uploaded copy
	 * so freeing/unmapping the caller's pages cannot SIGBUS/SIGSEGV later. */
	if (deallocator != NULL) {
		[made hakiosSetExternalBytes:bytes length:length deallocator:deallocator];
	}
	return made;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	struct perf_scope gl_p_scope __attribute__((cleanup(perf_scope_done), unused)) =
		{ PERF_RES_TEXNEW, perf_now_ns(), 0 };
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a texture needs the compiler library\n");
		return nil;
	}
	struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[descriptor pixelFormat],
		.type = (unsigned)[descriptor textureType],
		.width = (unsigned)[descriptor width],
		.height = (unsigned)[descriptor height],
		.depth = (unsigned)[descriptor depth],
		.array_length = (unsigned)[descriptor arrayLength],
		.mip_levels = (unsigned)[descriptor mipmapLevelCount],
		.sample_count = (unsigned)[descriptor sampleCount],
		.usage = (unsigned)[descriptor usage],
	};
	struct rwa_texture *texture = mesa.texture_create(_mesa, &shape, why, sizeof(why));

	if (texture == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self
							 texture:texture
							   shape:&shape];
	return made;
}

/* The sampler's own base class exists and owes its protocol nothing, so this is the cheapest
 * object in the driver: the state goes to the compiler library, which maps it the same way it
 * maps a shader's own `constexpr sampler` word -- one vocabulary, so the two can be checked
 * against each other (docs/air.md 3.3). */
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a sampler needs the compiler library\n");
		return nil;
	}
	struct rwa_sampler_state state = {
		.address = { (unsigned)[descriptor sAddressMode],
			     (unsigned)[descriptor tAddressMode],
			     (unsigned)[descriptor rAddressMode] },
		.min_filter = (unsigned)[descriptor minFilter],
		.mag_filter = (unsigned)[descriptor magFilter],
		.mip_filter = (unsigned)[descriptor mipFilter],
		.compare_function = (unsigned)[descriptor compareFunction],
		.max_anisotropy = (unsigned)[descriptor maxAnisotropy],
		.normalized_coordinates = [descriptor normalizedCoordinates] ? 1 : 0,
		.lod_min = [descriptor lodMinClamp],
		.lod_max = [descriptor lodMaxClamp],
	};
	struct rwa_sampler *sampler = mesa.sampler_create(_mesa, &state, why, sizeof(why));

	if (sampler == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	HakiosMetalSampler *made = [[HakiosMetalSampler alloc] initWithHakiosDevice:self
							 sampler:sampler
						      descriptor:descriptor];
	return made;
}

/*
 * The depth/stencil state, which _MTLDevice does not implement at all: unlike -compiler,
 * whose body is `mov x0, #0; ret`, this selector is simply absent from the base class's
 * method list, so the whole of it is a driver's. (Apple's own is AGXA11FamilyDepthStencilState
 * over the same _MTLDepthStencilState this one inherits.)
 *
 * MTLDepthStencilDescriptor is read here, in Metal's words, and translated by the compiler
 * library -- which is where the two enumerations that do NOT line up are turned over:
 * MTLStencilOperationInvert is 5 and Gallium's INVERT is 7, so a cast would turn "invert the
 * stencil" into "increment it and wrap", and that is a different picture rather than a
 * failure. This side only reads properties and names them.
 */
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (descriptor == nil) {
		rw_print("a depth/stencil state needs a descriptor\n");
		return nil;
	}
	if (_mesa == NULL) {
		rw_print("a depth/stencil state needs the compiler library\n");
		return nil;
	}
	if (mesa.depth_stencil_create == NULL) {
		rw_print("this compiler library has no depth/stencil state, so it "
		         "is older than this driver and cannot test depth\n");
		return nil;
	}

	/* frontFaceStencil and backFaceStencil are null_resettable: the setter takes nil
	 * and the getter hands back Metal's default descriptor, so both are read without a
	 * nil check -- and when one is nil anyway, the zeroed face left behind is compare
	 * Always with every operation Keep, which is that same default. */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };
	struct rwa_depth_stencil_state state = {
		.depth_compare_function = (unsigned)[descriptor depthCompareFunction],
		.depth_write_enabled = [descriptor isDepthWriteEnabled] ? 1 : 0,
	};
	struct rwa_stencil_face *out[2] = { &state.front, &state.back };

	for (unsigned i = 0; i < 2; i++) {
		if (faces[i] == nil) {
			*out[i] = (struct rwa_stencil_face){
				.compare_function = MTLCompareFunctionAlways,
				.read_mask = 0xffffffff, .write_mask = 0xffffffff,
			};
			continue;
		}
		*out[i] = (struct rwa_stencil_face){
			.compare_function = (unsigned)[faces[i] stencilCompareFunction],
			.stencil_fail_operation = (unsigned)[faces[i] stencilFailureOperation],
			.depth_fail_operation = (unsigned)[faces[i] depthFailureOperation],
			.depth_stencil_pass_operation =
			    (unsigned)[faces[i] depthStencilPassOperation],
			.read_mask = (unsigned)[faces[i] readMask],
			.write_mask = (unsigned)[faces[i] writeMask],
		};
	}

	struct rwa_depth_stencil *made = mesa.depth_stencil_create(_mesa, &state, why,
								   sizeof(why));

	if (made == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	HakiosMetalDepthStencilState *made_state = [[HakiosMetalDepthStencilState alloc] initWithHakiosDevice:self
								     state:made
								descriptor:descriptor];
	return made_state;
}

/* _MTLDevice's own newCommandQueue and newCommandQueueWithMaxCommandBufferCount: are real
 * and both end here, where its body is `mov x0, #0; ret` (0x181aac688) -- a refusal that
 * announces itself as nothing at all. */
/*
 * -[MTLDevice newArgumentEncoderWithArguments:], the path an application takes when it
 * describes the set itself instead of taking it from a shader.
 *
 * Everything this encoder needs is in the descriptors -- how many members, which kind
 * each is, and therefore the length and the alignment -- and that is the whole of the
 * layout, because the records are keyed by Metal's `[[id(n)]]` and the FLAT index each
 * member is bound at comes from the pipeline's own shader at the draw. So an encoder made
 * this way records exactly as one made from a module does.
 *
 * Three shapes are refused BY NAME rather than encoded into something, each because the
 * frontend refuses the matching shader when it translates it (docs/air.md 8.2.1), so a
 * record of ours could never be asked for:
 *
 *   - a member that is not a pointer, a texture or a sampler: a VALUE inside the set,
 *     which this frontend binds nothing for;
 *   - an array of descriptors (arrayLength above 1), which no module in reach declares
 *     and which a shader could index at run time;
 *   - indices with a gap in them. Metal's own encodedLength is over the highest index, so
 *     a set declaring [[id(0)]] and [[id(5)]] is 48 bytes and not 16 -- and this library
 *     answers 8 bytes per member. Saying so is better than handing back a length the
 *     application would allocate too little memory from.
 */
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	struct rwa_argbuf_layout layout = { 0 };
	NSUInteger count = [arguments count];

	if (mesa.argbuf_encode_buffer == NULL || mesa.module_argbufs == NULL) {
		rw_print("this compiler library has no argument buffers in it, so "
		         "an encoder would record what no draw could read\n");
		return nil;
	}
	if (count == 0 || count > RWA_MAX_ARGBUF_MEMBERS) {
		rw_print("an argument encoder of %lu members: this driver records "
		         "1 to %u\n", (unsigned long)count, RWA_MAX_ARGBUF_MEMBERS);
		return nil;
	}
	layout.metal_index = ~0u;      /* the application binds it where it likes */
	layout.alignment = 8;
	layout.member_count = (unsigned)count;
	layout.encoded_length = 8 * (unsigned)count;

	uint64_t seen = 0;
	for (NSUInteger i = 0; i < count; i++) {
		MTLArgumentDescriptor *d = [arguments objectAtIndex:i];
		NSUInteger index = [d index];
		NSUInteger type = [d dataType];
		NSUInteger array = [d arrayLength];
		unsigned kind;

		switch (type) {
		case MTLDataTypePointer: kind = RWA_ARGBUF_BUFFER; break;
		case MTLDataTypeTexture: kind = RWA_ARGBUF_TEXTURE; break;
		case MTLDataTypeSampler: kind = RWA_ARGBUF_SAMPLER; break;
		default:
			rw_print("member %lu of this argument encoder is "
			         "MTLDataType %lu, and this port binds a buffer, a texture or a "
			         "sampler member: a value inside a set is refused when the "
			         "shader is translated\n", (unsigned long)index,
			         (unsigned long)type);
			return nil;
		}
		if (array > 1) {
			rw_print("member %lu of this argument encoder is an array "
			         "of %lu descriptors, and this port's frontend refuses a member "
			         "spanning more than one descriptor index\n",
			         (unsigned long)index, (unsigned long)array);
			return nil;
		}
		if (index >= count || (seen & (1ull << index)) != 0) {
			rw_print("this argument encoder has %lu members and one of "
			         "them is index %lu: Metal's encodedLength is over the highest "
			         "index, so this driver will not answer a length for indices "
			         "with a gap or a repeat in them\n", (unsigned long)count,
			         (unsigned long)index);
			return nil;
		}
		seen |= 1ull << index;
		layout.members[i].id = (unsigned)index;
		layout.members[i].kind = kind;
		/* The flat index is the SHADER's to allocate, and there is no shader here:
		 * the draw takes it from the pipeline's own resource list, where the member
		 * is named by (set, id) exactly as the application named it. */
		layout.members[i].index = ~0u;
	}
	return [[HakiosMetalArgumentEncoder alloc] initWithHakiosDevice:self layout:&layout
							      fromModule:NO];
}

/* The iOS 16 form, which takes a reflection object (MTLBufferBinding) instead of
 * descriptors. Declined by name: every reflection object in this process comes from
 * Metal's own compiler, which is nil here (docs/metal.md 10.7), so an application that
 * has one did not get it from us and this driver has nothing to read out of it. */
- (id)newArgumentEncoderWithBufferBinding:(id)binding
{
	(void)binding;
	rw_print("-newArgumentEncoderWithBufferBinding: takes a reflection "
	         "object, and reflection on this port needs Metal's own compiler, which is "
	         "nil; ask a function for an encoder (-newArgumentEncoderWithBufferIndex:) or "
	         "describe the set with MTLArgumentDescriptors\n");
	return nil;
}

/*
 * And the function path, which the method installed into Metal's own _MTLFunction
 * forwards here.
 * The layout is read out of the function's bitcode -- the one thing this port has that
 * Metal's reflection has not -- so the numbers are the module's own.
 */
- (id)hakiosArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index
{
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (_mesa == NULL || mesa.module_argbufs == NULL) {
		rw_print("no compiler library, so the argument buffer layout of "
		         "this function cannot be read\n");
		return nil;
	}
	if (function == nil || ![function respondsToSelector:bitcode]) {
		rw_print("this function does not answer bitcodeData, so its "
		         "argument buffers cannot be read\n");
		return nil;
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);

	if (air == nil || [air length] == 0) {
		rw_print("this function has no bitcode\n");
		return nil;
	}

	char why[512] = { 0 };
	struct rwa_argbuf_layout sets[8];
	unsigned count = 0;

	if (mesa.module_argbufs(_mesa, [air bytes], [air length],
				[[function name] UTF8String], sets,
				(unsigned)(sizeof(sets) / sizeof(sets[0])), &count, why,
				sizeof(why)) != 0) {
		/* the frontend's own sentence, passed through: it names what it refused */
		rw_print("%s\n", why);
		return nil;
	}
	for (unsigned i = 0; i < count; i++) {
		if (sets[i].metal_index != (unsigned)index) {
			continue;
		}
		return [[HakiosMetalArgumentEncoder alloc] initWithHakiosDevice:self
									  layout:&sets[i]
								      fromModule:YES];
	}
	/* Metal's own words for this, and its own reason: there is no argument buffer at
	 * that index. Ours says which indices there ARE, because an application that asked
	 * for the wrong one has no other way to find out. */
	char which[96] = "";

	for (unsigned i = 0; i < count; i++) {
		char one[16];

		snprintf(one, sizeof(one), "%s%u", i ? ", " : " at ", sets[i].metal_index);
		strlcat(which, one, sizeof(which));
	}
	rw_print("bufferIndex %lu does not identify an argument buffer: this function "
	         "declares %u%s\n", (unsigned long)index, count, which);
	return nil;
}

- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a
	 * descriptor and end here, so one usually arrives; when this is called directly with
	 * nil, one is made, because the base class validates it and refuses nil. */
	id use = descriptor != nil ? [[descriptor retain] autorelease] :
	    [[[MTLCommandQueueDescriptor alloc] init] autorelease];

	return [[HakiosMetalCommandQueue alloc] initWithHakiosDevice:self descriptor:use];
}

/*
 * Where subsystem (1) is finally asked to do its work.
 *
 * Both pipeline entry points of _MTLDevice route through -[_MTLDevice compiler], which is
 * `mov x0, #0; ret`, so a driver that leaves them alone gets nil and no error -- which is
 * exactly what this device did before this method existed. Overriding them, as AGX does, is
 * what keeps us out of Apple's compiler: the AIR comes from the function object and goes to
 * our own front end.
 *
 * The cost of that road, named in docs/metal.md 10.7: with -compiler still nil,
 * -newFunctionWithName:constantValues: and -[MTLFunction reflectionWithOptions:] return nil,
 * because those go through the compiler inside Metal's own classes where we cannot reach.
 */
- (id)newComputePipelineStateWithDescriptor:(id)descriptor
				    options:(NSUInteger)options
				 reflection:(id *)reflection
				      error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;   /* reflection needs Metal's compiler; saying nil is honest */
	}
	return [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor
				  error:error];
}

- (id)newComputePipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
	return [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor
				  error:error];
}

/* _MTLDevice's own version of this builds an MTLComputePipelineDescriptorInternal and
 * re-sends to self, so overriding it is not strictly needed -- but a descriptor is what the
 * pipeline state's base class demands, and making one here keeps the three entry points
 * reaching the same code with the same arguments. */
/* The same hole on the compute side, and the same reason. */
- (void)newComputePipelineStateWithFunction:(id)function
			  completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithDescriptor:(id)descriptor
				      options:(NSUInteger)options
			    completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor
						      options:options
						   reflection:&reflection
							error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] :
	    (id)[[MTLComputePipelineDescriptor alloc] init];

	if (descriptor == nil) {
		return [self fail:error with:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	id state = [self pipelineForFunction:function descriptor:descriptor error:error];

	[descriptor release];
	return state;
}

/* One place where a function becomes a pipeline, so that the three entry points above
 * cannot drift apart. */
- (id)pipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (function == nil) {
		return [self fail:error with:@"the descriptor has no compute function"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: either the GPU "
					     @"was not started (gpu=1 for the Adreno, mali=9 for "
					     @"the Mali) or libhakiosair.dylib "
					     @"is missing"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self fail:error with:@"this function does not answer bitcodeData, so its "
					     @"AIR cannot be read"];
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);

	if (air == nil || [air length] == 0) {
		return [self fail:error with:@"the function has no bitcode"];
	}

	char why[512] = { 0 };
	struct rwa_compute_info info = { 0 };
	const char *comp_entry = [function name] != nil ? [[function name] UTF8String] : NULL;
	unsigned fc_count = 0;
	const struct rw_fc_value *fc = rw_fc_get(function, &fc_count);
	uint32_t *fc_index = NULL;
	uint64_t *fc_bits = NULL;
	bool fc_ok = rw_fc_split(fc, fc_count, &fc_index, &fc_bits);
	struct rwa_compute *compute;

	if (mesa.compute_create_fc != NULL) {
		compute = mesa.compute_create_fc(_mesa, [air bytes], [air length],
						 comp_entry, fc_index, fc_bits,
						 fc_ok ? fc_count : 0, &info,
						 why, sizeof(why));
	} else {
		compute = mesa.compute_create(_mesa, [air bytes], [air length],
					      comp_entry, &info, why, sizeof(why));
	}
	free(fc_index);
	free(fc_bits);
	if (compute == NULL) {
		/* The front end's own sentence, passed through rather than replaced: it says
		 * which construct it refused, and an application can act on that. */
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	return [[HakiosMetalComputePipeline alloc] initWithHakiosDevice:self
								 compute:compute
								    info:&info
							      descriptor:descriptor];
}

- (id)fail:(NSError **)error with:(NSString *)reason
{
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"HakiosMetal" code:1
					 userInfo:@{ NSLocalizedDescriptionKey: reason }];
	}
	return nil;
}

/*
 * The rest of what MTLDevice and MTLDeviceSPI require.
 *
 * Measured on the phone: 44 of the methods those two protocols require are answered by
 * nothing in the _MTLDevice chain (docs/metal.md 10.8). Until they are answered, any
 * application that asks one gets "unrecognized selector" and dies -- and that matters more
 * than it looks, because the gates inside Metal are assertions, so a process that asks a
 * question this device cannot answer does not degrade, it aborts, and launchd restarts it.
 *
 * So each of these answers, and each answers HONESTLY: a capability we have not got is
 * declined rather than claimed, a quantity we do not track says so in its comment rather
 * than inventing a number that something would then rely on. Where a number is a placeholder
 * it is marked as one; where the right authority is the compiler library rather than this
 * file, that is written down, because the next person to touch it will want to know.
 */

- (uint64_t)registryID
{
	/* Not invented: the registry's own identifier for the service Metal handed us. */
	uint64_t id = 0;

	if (_acceleratorService != IO_OBJECT_NULL &&
	    IORegistryEntryGetRegistryEntryID(_acceleratorService, &id) == KERN_SUCCESS) {
		return id;
	}
	return 0;
}

/* The a635 runs up to 1024 threads in a threadgroup, which is also what every pipeline the
 * compiler library has compiled reports back (10.15). The per-dimension limits are Metal's
 * usual shape for that; the authority should become the library itself once the contract has
 * a call for it. */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }

/* The number _MTLDevice's own limits table was filled with for this feature profile. Also a
 * placeholder in the same sense: the hardware's figure belongs to Mesa, not here. */
- (NSUInteger)maxThreadgroupMemoryLength { return 16384; }

- (BOOL)hasUnifiedMemory { return YES; }   /* one memory on this SoC, shared with the CPU */

/* Nothing here tracks allocation yet, and two of these are read by applications deciding how
 * much to allocate, so they answer a figure that is plausible for this phone rather than 0,
 * which would read as "allocate nothing". That they are not measured is the point of this
 * comment. */
- (uint64_t)recommendedMaxWorkingSetSize { return 512ULL << 20; }
- (uint64_t)currentAllocatedSize         { return 0; }
- (uint64_t)sharedMemorySize             { return 512ULL << 20; }
- (uint64_t)dedicatedMemorySize          { return 0; }   /* none: the memory is shared */
- (uint64_t)maxBufferLengthInternal      { return 256ULL << 20; }

- (BOOL)isLowPower      { return NO; }
- (BOOL)isHeadless      { return NO; }
- (BOOL)isRemovable     { return NO; }
- (BOOL)supportPriorityBand { return NO; }

/* Declined rather than claimed: no sparse textures, and a yes here would be acted on.
 *
 * Depth24Unorm_Stencil8 stays NO now that there IS a depth path, and it is not a leftover:
 * Metal's own header marks that format API_UNAVAILABLE(ios), the compiler library refuses it
 * by name for the same reason, and iOS depth is Depth16Unorm, Depth32Float or
 * Depth32Float_Stencil8 -- which this device does answer for. A yes here would offer a
 * format no texture could be made of. */
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }

/*
 * One sample, STILL -- and this one needs its reason written down, because it is now the
 * narrower statement of the two this driver could make.
 *
 * The compiler library does make multisample textures since docs/metal.md 10.34: the
 * Adreno gives 2 and 4 samples, a render pass of that count fills one, and a shader reads
 * one with read(coord, sample). So "count == 1" is no longer what this device CAN do with
 * a multisample texture.
 *
 * It is what this device can do with one for an APPLICATION, and that is what the
 * selector asks. An application that is told four samples makes a four-sample attachment
 * and then asks for its result in a one-sample texture -- MTLStoreActionMultisampleResolve,
 * or MTLRenderPassColorAttachmentDescriptor.resolveTexture -- and this driver has neither:
 * the contract stores what it has and resolves nothing. AppleMetalGLRenderer is exactly
 * such an application (its own six multisample fragment shaders are the ones 10.34 is
 * about), and a GL context given an MSAA config it cannot resolve is worse off than one
 * given none. So the yes waits for the resolve, and the measurement of the texture does
 * not wait for the yes: a test binds one without asking.
 *
 * Note also that -supportsTextureSampleCount: is not a second answer to keep in step. It
 * is one instruction in _MTLDevice (0x181a17890) that tail-calls -supportsSampleCount:,
 * which _MTLDevice itself does not implement at all -- so this method is the whole of
 * both, and without it that forward would die on an unrecognized selector naming OUR
 * class (docs/metal.md 10.1's trap).
 */
- (BOOL)supportsSampleCount:(NSUInteger)count
{
	/* (hakios, metal 170) 4 is the count CoreAnimation antialiases its strokes with, and
	 * metal 170 made the resolve real (rwa_texture_resolve), which is what this answer was
	 * waiting for. 2 is answered for the same reason and costs nothing: it is the same
	 * blit. 8 is not: no pass has asked for it and Mali's tile buffer is not being
	 * measured at that width. */
	return count == 1 || count == 2 || count == 4;
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
{
	(void)type; (void)format; (void)samples;
	return MTLSizeMake(0, 0, 0);
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
			  sparsePageSize:(NSInteger)page
{
	(void)page;
	return [self sparseTileSizeWithTextureType:type pixelFormat:format sampleCount:samples];
}

/* These are bitfields of floating-point behaviours a device claims. Claiming none is the
 * honest answer while nothing has verified any of them on this hardware -- and docs/air.md
 * is precisely the document that would have to grow the evidence first. */
- (uint64_t)singleFPConfig { return 0; }
- (uint64_t)halfFPConfig   { return 0; }
- (uint64_t)doubleFPConfig { return 0; }

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
	(void)format;
	return 16;   /* a placeholder: the real figure is per format and belongs to Mesa */
}

/* Heaps are suballocation of one big allocation, and nothing here suballocates yet. Metal's
 * contract allows nil and a zero size-and-align, so these decline rather than lie. */
- (id)newHeapWithDescriptor:(id)descriptor { (void)descriptor; return nil; }
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)length; (void)options;
	return (MTLSizeAndAlign){ 0, 0 };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return (MTLSizeAndAlign){ 0, 0 };
}

/* Everything else the two protocols require and this driver has not built. Each returns the
 * API's own failure value, so a caller finds out by the rule Metal already has, rather than
 * by a selector that does not exist. */
- (id)newFence                                      { return nil; }
/* (gl1420) MTLEvent / MTLSharedEvent: WebKit's ANGLE Metal backend tracks its swapchain
 * frames with a shared event (signal on completion, wait before a frame is reused). */
- (id)newEvent
{
	return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self];
}
- (id)newSharedEvent
{
	return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self];
}
/*
 * The one method -[CAMetalLayer nextDrawable] asks of a device (docs/metal.md 10.46):
 * allocate_drawable_texture builds an ordinary MTLTextureDescriptor, sets its private
 * rotation/isDrawable/framebufferOnly/usage and sends this. The surface, its geometry and
 * every refusal live in src/hakiosdrawable.m, because they answer CoreAnimation rather than
 * Metal; what is left here is the object, which has to be of this class.
 *
 * The refusal is printed rather than returned silently, and that is not a style choice:
 * CoreAnimation does not test what it gets back, so a bare nil becomes a CAMetalDrawable
 * whose -texture is nil, and the application finds out later and somewhere else.
 */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(void *)s plane:(NSUInteger)p
{
	struct perf_scope gl_p_scope __attribute__((cleanup(perf_scope_done), unused)) =
		{ PERF_RES_SURFNEW, perf_now_ns(), 0 };
	char why[512] = { 0 };
	struct rwd_surface took;
	struct rwa_texture_shape shape;   /* this file's own declaration; rwd_texture_shape is the
					   * same layout under the other file's name, and the cast
					   * below is the one place the two meet */
	struct rwa_texture *texture;

	if (_mesa == NULL) {
		rw_print("a drawable's texture needs the compiler library\n");
		return nil;
	}
	memset(&shape, 0, sizeof(shape));
	shape.pixel_format = (unsigned)[d pixelFormat];
	shape.type = (unsigned)[d textureType];
	shape.width = (unsigned)[d width];
	shape.height = (unsigned)[d height];
	shape.depth = (unsigned)[d depth];
	shape.array_length = (unsigned)[d arrayLength];
	shape.mip_levels = (unsigned)[d mipmapLevelCount];
	shape.sample_count = (unsigned)[d sampleCount];
	shape.usage = (unsigned)[d usage];
	uint32_t imported_surface = 0;
	int converted_yuv_range = -1;
	uint32_t converted_yuv_seed = 0;
	/* (gl1200 diagnostic, temporary) */
	uint32_t diag_fcc = 0;
	unsigned diag_orig_fmt = (unsigned)[d pixelFormat];
	const char *diag_path = "refused";
	{
		static uint32_t (*diag_fourcc)(void *);

		if (diag_fourcc == NULL)
			diag_fourcc = (uint32_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetPixelFormat");
		if (diag_fourcc != NULL)
			diag_fcc = diag_fourcc(s);
	}

	/*
	 * (hakios) Without an Adreno the surface comes the other road: rwa_texture_from_surface takes its ID, the shim
	 * (tools/mesa/hakios-drm) turns that into the kernel's kHakiosSurface, and panfrost's
	 * panfrost_resource_from_handle lays a texture over the same pages. The Adreno's road below is kept for the
	 * other GPU.
	 */
	static uint32_t (*surface_id)(void *);
	static size_t (*surface_row_bytes)(void *);

	if (surface_id == NULL) {
		surface_id = (uint32_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetID");
		surface_row_bytes = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRow");
	}

	if (_gpu == IO_OBJECT_NULL && mesa.texture_from_surface != NULL && surface_id != NULL &&
	    surface_row_bytes != NULL) {
		diag_path = "texture_from_surface";
		static uint32_t (*surface_fourcc)(void *);
		static void *(*base_of)(void *);
		static void *(*base_of_plane)(void *, size_t);
		static size_t (*plane_count_of)(void *);
		static size_t (*row_bytes_of_plane)(void *, size_t);
		uint32_t id = surface_id(s);
		size_t row = surface_row_bytes(s);
		unsigned offset = 0;
		uint32_t fourcc = 0;
		int yuv_range = -1;
		BOOL converted_yuv = NO;

		if (surface_fourcc == NULL) {
			surface_fourcc = (uint32_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetPixelFormat");
			base_of = (void *(*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddress");
			base_of_plane = (void *(*)(void *, size_t))dlsym(RTLD_DEFAULT,
									 "IOSurfaceGetBaseAddressOfPlane");
			plane_count_of = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetPlaneCount");
			row_bytes_of_plane = (size_t (*)(void *, size_t))dlsym(RTLD_DEFAULT,
									      "IOSurfaceGetBytesPerRowOfPlane");
		}
		/* (gl1235) Multi-planar surfaces (including 'y420' I420 and '420v'/'420f'):
		 * always fetch per-plane row stride and byte offset, even for plane 0. */
		if (plane_count_of != NULL && plane_count_of(s) > 0) {
			if (row_bytes_of_plane != NULL) {
				size_t prow = row_bytes_of_plane(s, (size_t)p);
				if (prow != 0)
					row = prow;
			}
			if (base_of_plane != NULL && base_of != NULL) {
				void *surface_base = base_of(s);
				void *plane_base = base_of_plane(s, (size_t)p);

				if (plane_base != NULL && surface_base != NULL &&
				    (uintptr_t)plane_base >= (uintptr_t)surface_base) {
					offset = (unsigned)((uintptr_t)plane_base -
							    (uintptr_t)surface_base);
				}
			}
		}
		if (surface_fourcc != NULL) {
			fourcc = surface_fourcc(s);

			/*
			 * A biplanar YUV surface ('420f' full range, '420v' video range): each plane is a texture of its
			 * own, at its own offset into the surface. CoreAnimation asks with plane 0 or 1, and the library
			 * has to be told which by the format: plane 0 is luma (R8Unorm), plane 1 chroma (RG8Unorm).
			 */
			static const struct {
				uint32_t fourcc;
				unsigned format[2];
				const char *what;
			} yuv[] = {
				{ 0x34323066u, { 10, 30 }, "420f (full range)" },
				{ 0x34323076u, { 10, 30 }, "420v (video range)" },
			};
			bool yuv_surface = false;

			for (size_t k = 0; k < sizeof(yuv) / sizeof(yuv[0]); k++) {
				if (fourcc != yuv[k].fourcc)
					continue;
				yuv_surface = true;
				yuv_range = (int) k;
				shape.pixel_format = yuv[k].format[p < 2 ? p : 0];
				if (base_of_plane != NULL && base_of != NULL) {
					void *surface_base = base_of(s);
					void *plane_base = base_of_plane(s, (size_t)p);

					if (plane_base != NULL && surface_base != NULL &&
					    (uintptr_t)plane_base >= (uintptr_t)surface_base) {
						offset = (unsigned)((uintptr_t)plane_base -
								    (uintptr_t)surface_base);
					}
				}
				break;
			}
			if (!yuv_surface) {
				/* Known eight- and ten-bit formats are taken as the descriptor has them; an unknown one is
				 * replaced by what the surface's fourcc means, and both are printed so a mismatch is read
				 * rather than guessed. */
				static const struct {
					uint32_t fourcc;
					unsigned format;
					const char *what;
				} by_surface[] = {
					{ 0x42475241u, 80, "BGRA8Unorm" },      /* 'BGRA' */
					{ 0x6c313072u, 552, "BGR10A2Unorm" },   /* 'l10r' */
					{ 0x77333072u, 553, "BGR10A2Unorm" },   /* 'w30r' */
				};

				for (size_t k = 0; k < sizeof(by_surface) / sizeof(by_surface[0]); k++) {
					if (fourcc == by_surface[k].fourcc &&
					    shape.pixel_format != by_surface[k].format) {
						shape.pixel_format = by_surface[k].format;
						break;
					}
				}
			}
		}
		if (yuv_range >= 0 && p == 0) {
			uint32_t yuv_seed = 0;
			struct rwa_texture *rgb = rwa_yuv420_to_bgra(_mesa, s, &shape,
								     yuv_range == 1, &yuv_seed,
								     why, sizeof(why));
			if (rgb != NULL) {
				texture = rgb;
				shape.pixel_format = 80;
				diag_path = "yuv_to_bgra";
				converted_yuv = YES;
				converted_yuv_range = yuv_range;
				converted_yuv_seed = yuv_seed;
			}
		}
		if (!converted_yuv)
			texture = mesa.texture_from_surface(_mesa, &shape, (int)id, offset,
							    (unsigned)row, why, sizeof(why));
		imported_surface = id;
	} else {
		diag_path = "rwd_texture_for_surface";
		texture = rwd_texture_for_surface(_mesa, s, p, (const struct rwd_texture_shape *)&shape,
						  &took, why, sizeof(why));
	}
	BOOL surface_copy_back = NO;
	void *surface_copy_base = NULL;
	size_t surface_copy_row = 0;
	struct rwa_texture *surface_copy_phys = NULL;
	if (texture == NULL) {
		/* (hakios, metal 142 / gl1191) A surface this GPU cannot fetch from is copied
		 * into a private texture with panfrost's 64-byte row alignment.
		 *
		 * Read-only surfaces (usage 0x1: glyphs, images, widget snapshots) are complete
		 * when imported, so a copy is the picture.  Render-target surfaces (usage has
		 * 0x4/0x2: CoreAnimation's offscreen 1125x2436 BGRA8 framebuffer, row pitch
		 * 4512 = 16-aligned, panfrost wants 64) are also copied in now, but their
		 * pixels are copied back into the IOSurface when the command buffer commits
		 * and before the same surface is imported again.  Without this CA logs
		 * "[Metal] Failed to allocate [1125 x 2436] BGRA framebuffer" during the
		 * Control Center transition and the static backdrop layer stays empty.
		 */
		unsigned usage = (unsigned) [d usage];
		static void *(*base_of)(void *);
		static void *(*base_of_plane)(void *, size_t);
		static size_t (*row_bytes_of)(void *);
		static size_t (*row_bytes_of_plane)(void *, size_t);
		static size_t (*plane_count_of)(void *);
		static int (*lock_fn)(void *, uint32_t, uint32_t *);
		static int (*unlock_fn)(void *, uint32_t, uint32_t *);
		static size_t (*width_of)(void *);
		static size_t (*height_of)(void *);
		void *base = NULL;
		size_t row = 0;
		size_t pcount = 0;
		int locked = 0;
		char import_why[256];
		unsigned sid = imported_surface;
		NSUInteger desc_rot = [d respondsToSelector:@selector(rotation)] ?
		    ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(rotation)) : 0;

		snprintf(import_why, sizeof(import_why), "%s", why);
		if (sid == 0 && surface_id != NULL)
			sid = surface_id(s);
		if (base_of == NULL) {
			base_of = (void *(*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddress");
			base_of_plane = (void *(*)(void *, size_t))dlsym(RTLD_DEFAULT,
									 "IOSurfaceGetBaseAddressOfPlane");
			row_bytes_of = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRow");
			row_bytes_of_plane = (size_t (*)(void *, size_t))dlsym(RTLD_DEFAULT,
									      "IOSurfaceGetBytesPerRowOfPlane");
			plane_count_of = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetPlaneCount");
			width_of = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetWidth");
			height_of = (size_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetHeight");
			lock_fn = (int (*)(void *, uint32_t, uint32_t *))dlsym(RTLD_DEFAULT, "IOSurfaceLock");
			unlock_fn = (int (*)(void *, uint32_t, uint32_t *))dlsym(RTLD_DEFAULT, "IOSurfaceUnlock");
		}
		if (plane_count_of != NULL)
			pcount = plane_count_of(s);
		if (lock_fn != NULL && lock_fn(s, 1u /* kIOSurfaceLockReadOnly */, NULL) == 0)
			locked = 1;
		if ((pcount > 0 || p != 0) && base_of_plane != NULL && row_bytes_of_plane != NULL) {
			base = base_of_plane(s, p);
			row = row_bytes_of_plane(s, p);
		} else if (base_of != NULL && row_bytes_of != NULL) {
			base = base_of(s);
			row = row_bytes_of(s);
		}
		size_t sw = width_of != NULL ? width_of(s) : 0;
		size_t sh = height_of != NULL ? height_of(s) : 0;
		BOOL is_rotated_bgra = (shape.pixel_format == 80 && sw == shape.height && sh == shape.width &&
					row >= sw * 4);
		if (is_rotated_bgra && desc_rot == 0)
			desc_rot = 1;
		if (base != NULL && row != 0 && mesa.texture_write != NULL &&
		    mesa.texture_create != NULL && shape.type == 2 && shape.sample_count <= 1 &&
		    shape.mip_levels <= 1 && shape.depth <= 1 && shape.array_length <= 1) {
			struct rwa_texture *copy;

			/* an earlier private copy over this surface must land in the
			 * IOSurface before we read its pixels */
			diag_path = is_rotated_bgra ? "surface_copy_rot" : "surface_copy";
			rwa_surface_copy_sync_id(sid);
			/* (gl1269) a GPU copy-back queued by the previous frame has not been
			 * waited for when the commit is asynchronous; the CPU is about to read
			 * the IOSurface bytes back below, so wait for it to land first. */
			if (__atomic_load_n(&rwa_surface_gpu_pending, __ATOMIC_ACQUIRE) && mesa.finish != NULL) {
				char fwhy[128] = { 0 };

				(void) mesa.finish(_mesa, fwhy, sizeof(fwhy));
				__atomic_store_n(&rwa_surface_gpu_pending, 0, __ATOMIC_RELEASE);
			}
			struct rwa_texture_shape copy_shape = shape;
			if (is_rotated_bgra)
				copy_shape.usage |= 0x1; /* MTLTextureUsageShaderRead for GPU rotated blit */
			copy = mesa.texture_create(_mesa, &copy_shape, why, sizeof(why));
			if (copy != NULL) {
				unsigned size[3] = { shape.width, shape.height, 1 };
				unsigned origin[3] = { 0, 0, 0 };

				/* (gl1269) a render-target surface whose copy-back runs on the
				 * GPU keeps an import of the IOSurface as the compute blit's SSBO
				 * target: rotated physical import when the layout is rotated,
				 * whole-block R8 target otherwise (rwa_texture_surface_target,
				 * because panfrost refuses the 4512-byte row of a 1125-wide
				 * BGRA8 image as a texture). */
				if ((usage & 0x6) != 0 && sid != 0 && shape.pixel_format == 80 &&
				    mesa.texture_blit_rotated != NULL) {
					char phys_why[128] = { 0 };

					if (is_rotated_bgra && (row % 64) == 0 && mesa.texture_from_surface != NULL) {
						struct rwa_texture_shape phys_shape = shape;

						phys_shape.width = (unsigned)sw;
						phys_shape.height = (unsigned)sh;
						phys_shape.usage = 0x4;
						surface_copy_phys = mesa.texture_from_surface(
						    _mesa, &phys_shape, (int)sid, 0, (unsigned)row,
						    phys_why, sizeof(phys_why));
					} else if (!is_rotated_bgra && mesa.surface_target != NULL) {
						surface_copy_phys = mesa.surface_target(
						    _mesa, (int)sid, 0, (unsigned)row,
						    shape.height, phys_why, sizeof(phys_why));
					}
				}
				if (is_rotated_bgra) {
					if ((usage & 0x4) == 0) {
						size_t need = (size_t)shape.width * (size_t)shape.height * 4;
						pthread_mutex_lock(&rwa_rot_scratch_lock);
						uint32_t *tmp = rwa_rot_scratch_get(need);
						if (tmp == NULL) {
							mesa.texture_destroy(copy);
							copy = NULL;
						} else {
							rwa_bgra_rotate_copy(tmp, (uint32_t *)base,
									     shape.width, shape.height, row,
									     (unsigned)desc_rot, 0);
							if (mesa.texture_write(copy, 0, 0, origin, size, tmp,
									       (size_t)shape.width * 4, why,
									       sizeof(why)) != 0) {
								mesa.texture_destroy(copy);
								copy = NULL;
							}
						}
						pthread_mutex_unlock(&rwa_rot_scratch_lock);
					}
				} else if (mesa.texture_write(copy, 0, 0, origin, size, base, row, why,
						       sizeof(why)) != 0) {
					mesa.texture_destroy(copy);
					copy = NULL;
				}
			}
			if (copy != NULL) {
				texture = copy;
				if ((usage & 0x6) != 0) {
					surface_copy_back = YES;
					surface_copy_base = base;
					surface_copy_row = row;
					if (imported_surface == 0)
						imported_surface = sid;
				}
			} else if (surface_copy_phys != NULL) {
				mesa.texture_destroy(surface_copy_phys);
				surface_copy_phys = NULL;
			}
		}
		if (locked && unlock_fn != NULL)
			unlock_fn(s, 1u, NULL);
		if (texture == NULL) {
			RW_AGAIN("no drawable: %s\n", why);
			rwa_yuv_import_note(s, (unsigned) p, diag_fcc, diag_orig_fmt,
					    shape.pixel_format, shape.width, shape.height,
					    diag_path, 0, why);
			return nil;
		}
	}
	HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self
									   texture:texture
									     shape:&shape];
	{
		NSUInteger rot = [d respondsToSelector:@selector(rotation)] ?
		    ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(rotation)) : 0;
		[made hakiosSetRotation:rot];
	}

	/* (hakios) the IOSurface it was imported from, 0 for a texture of its own: the diagnostics count draws by it */
	[made hakiosSetSurfaceID:imported_surface];
	/* (hakios, metal 143) and the surface itself, for -iosurface and -iosurfacePlane: a copied
	 * read-only surface is still the surface CoreAnimation asked this texture to be over. */
	[made hakiosSetSurface:s plane:p];
	if (converted_yuv_range >= 0)
		[made hakiosSetYUVRange:converted_yuv_range seed:converted_yuv_seed];
	if (surface_copy_phys != NULL)
		[made hakiosSetPhysTexture:surface_copy_phys];
	if (surface_copy_back)
		[made hakiosSetSurfaceCopyBase:surface_copy_base row:surface_copy_row];
	rwa_yuv_import_note(s, (unsigned) p, diag_fcc, diag_orig_fmt,
			    shape.pixel_format, shape.width, shape.height,
			    diag_path, 1, "");
	return made;
}
- (id)newBufferWithIOSurface:(void *)surface        { (void)surface; return nil; }
- (id)newBufferWithBytesNoCopy:(void *)bytes
			length:(NSUInteger)length
		       options:(NSUInteger)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	if (bytes == NULL || length == 0) {
		return nil;
	}
	HakiosMetalBuffer *buffer = [self newBufferWithLength:length options:options];
	if (buffer == nil) {
		return nil;
	}
	if ([buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	/* (gl1238) Only retain the caller's raw pointer when a deallocator transfers
	 * lifetime ownership; otherwise keep our own copied buffer backing. */
	if (deallocator != NULL) {
		[buffer hakiosSetExternalBytes:bytes deallocator:deallocator];
	}
	return buffer;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
			      maxCommandCount:(NSUInteger)count
				      options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	return nil;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
				    maxCount:(NSUInteger)count
				     options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	return nil;
}
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b  { (void)b; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d      { (void)d; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }

/*
 * The last paths in the chain that would still abort.
 *
 * Asking the device whether it responds to these says yes -- they are real entries in
 * _MTLDevice's method list -- and calling one aborts, because each body is
 * [self doesNotRecognizeSelector:_cmd]. Seven methods of _MTLDevice are abstract in that
 * way (tools/metal/absmeth.py), one of them is -initWithAcceleratorPort: which this driver
 * implements, and the other six are these: ray tracing. Overriding them to decline turns the
 * last aborting paths into ordinary nil, which is what the "0 unanswered" measurement needs
 * in order to mean anything.
 */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)index
{
	(void)size; (void)index;
	return nil;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)descriptor
{
	(void)size; (void)descriptor;
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer offset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer
				  offset:(NSUInteger)offset
			   resourceIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	return nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size
{
	(void)size;
	return (MTLSizeAndAlign){ 0, 0 };
}

- (BOOL)metalAssertionsEnabled { return _assertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { _assertions = enabled; }

/* Without this the device inherits _MTLDevice's own answer, which is "Apple GPU" -- true of
 * the code and false of the hardware. The name is Mesa's renderer string for this chip
 * (docs/air.md: `Adreno 7c+ Gen 3, chip 0x06030500`), and the identifier beside it is asked
 * of the kernel rather than written down, so a different phone says something different.
 * Nothing in Metal's registration reads this; a person reading a log does. */
- (NSString *)name
{
	uint64_t chip = 0;

	if (gpu_param(_gpu, 0x03, &chip)) {
		return [NSString stringWithFormat:@"Adreno 7c+ Gen 3 (chip %#x, Hakios)",
				 (unsigned)(chip & 0xffffffffu)];
	}
	/* no Adreno: the GPU the compiler library opened, by Mesa's name for it ("Mali-G72" on the
	 * Galaxy S9, through HakiosMali and panfrost), if it opened one */
	if (_mesa != NULL && mesa.device_name != NULL) {
		return [NSString stringWithFormat:@"%s (Hakios)", mesa.device_name(_mesa)];
	}
	return @"Hakios GPU (not started)";
}

/*
 * The answer that could not be "nothing", and the first place in this driver where that is
 * true. logs/210311-run.log is backboardd dying every ten seconds on
 *
 *   signal 11 at 0x10, pc 0x181a3ca3c, called from 0x18847f6dc
 *
 * which is MTLPipelineLibraryBuilder::newLibraryWithFile + 836, reached from
 * CA::OGL::new_metal_context + 1808 -- QuartzCore asking this device for the precompiled
 * pipelines of its own default.pipelinelib. Nothing of ours is on that stack:
 * -[_MTLDevice newPipelineLibraryWithFilePath:error:] is three instructions (0x181a3d9b0,
 * `mov x1, x0; ldr x0, [x0, #0x180]; b`) that hand the device and its own builder ivar to
 * Apple's C++, which gets as far as parsing pipelines.desc out of the image and then asks us
 * one question. The three instructions that matter:
 *
 *   0x181a3c9ec  objc_opt_respondsToSelector(device, "targetDeviceInfo")   -> YES
 *   0x181a3c9f8  objc_msgSend$targetDeviceInfo                             -> NULL
 *   0x181a3ca3c  ldr x8, [x23, #0x10]                                      -> 0x10
 *
 * Both halves of that are Apple's. `_MTLDevice` HAS an entry for -targetDeviceInfo and its
 * body is `mov x0, #0; ret` (0x181aa8d98 -- tools/metal/absmeth.py calls that a nil-stub),
 * so the runtime answers the question YES on our behalf and the pointer is NULL; and the
 * caller treats a YES as a promise and dereferences what comes back. Declining is therefore
 * not on the table: returning nil IS what crashes, and the only way to make the runtime say
 * NO would be to lie in -respondsToSelector:, which would also lie to every caller that
 * does not ask first. Of the eight objc_opt_respondsToSelector sites in all of
 * Metal.framework this is the only one whose answer is a raw pointer rather than a scalar or
 * an object -- the other seven ask about -shaderDebugInfoCaching, -maximumComputeSubstreams
 * (twice), -presentWithOptions: (twice), -boolValue and one selector held in a register.
 *
 * The shape can recur, and the population is counted rather than feared: of `_MTLDevice`'s
 * 522 instance methods 74 are nil-stubs, and 14 of those are declared to return a raw
 * pointer (absmeth.py joined to protometh.py by implementation address). Thirteen of the
 * fourteen are the pipeline-cache key family -- `*FunctionKeyWith...:keySize:` and
 * `get*FunctionId:compilerOptions:compilerOptionsSize:` -- which is reached only once a
 * pipeline cache actually holds something; this is the fourteenth, and the first one
 * anything asked for.
 *
 * So the struct is real, and its contents are the ones Apple's own code writes in the branch
 * it takes for a device that does not respond (0x181a3ca04): zero, zero, and the device's
 * -name with the spaces removed. Its shape is known twice over, from two sources that agree
 * -- that branch, which builds one on its own stack, and the type MTLDeviceSPI records for
 * this method, `r^{MTLTargetDeviceArch=QI*}16@0:8`. Each field by its reader:
 *
 *   +0x00  nobody on this path reads it, and Apple's branch writes 0.
 *   +0x08  read by -[_MTLPipelineCache initWithFilePath:readOnly:deviceInfo:] (0x181a3b720),
 *          which pairs it with 1 into an MTLCompilerCache::Version for
 *          MTLCompilerCache::createPipelineDataCache. That version decides whether a cache
 *          FILE is stale; this cache is opened read-only (w3=1 at 0x181a3ca64) over a file
 *          no image here has, so there is nothing for it to invalidate, and 0 is the number
 *          Apple's own branch uses. It becomes a real question the day this driver WRITES a
 *          pipeline cache, and not before.
 *   +0x10  formatted into "%s/pipelines.%s" (0x181a3ca48) -- the per-GPU cache file inside
 *          QuartzCore.framework/default.pipelinelib. It must be a C string and not NULL:
 *          Metal's second cache, the one for `functions`, it builds with a zeroed struct and
 *          an EMPTY name itself (0x181a3ca7c), which is the measurement that says a zeroed
 *          struct is acceptable to _MTLPipelineCache.
 *
 * What this buys is a refusal with a reason instead of a crash, and the refusal is the
 * honest one: that image ships `functions` and `pipelines.desc` and no pipelines.* for any
 * GPU at all (not even the A11 this phone was born with), so the cache comes back nil,
 * Metal fills the NSError with "Could not open pipeline cache file: %s" (code 6,
 * 0x181a3cb2c), and QuartzCore logs "Metal failed to load pipeline library: %s" and carries
 * on -- 0x18847f6f0 is a `cbnz`, not an assert. Nothing is lost by it: a precompiled
 * pipeline in that cache would be A11 machine code, which this driver could not run anyway.
 * The pipelines CoreAnimation needs get compiled the ordinary way, through
 * -newRenderPipelineStateWithDescriptor: and AIR.
 */
- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	/* The whole point of this method is that a NULL here is fatal, so it must not depend on
	 * an initialiser having run: an object built with plain -init rather than Metal's
	 * -initWithAcceleratorPort: has a zeroed ivar, and an empty name is what Apple's own
	 * second cache passes for itself anyway. The array is zeroed by the runtime, so it
	 * already spells "". */
	if (_target.name == NULL) {
		_target.name = _targetName;
	}
	RW_ONCE("Metal asked for targetDeviceInfo (pipelines.%s); it is answered "
		"with a real struct because Apple's own answer here is a NULL this driver does "
		"not get to decline\n", _target.name);
	return &_target;
}

/* The two buffer entry points of MTLDevice that nothing in the chain answers. Anything
 * Metal would ask about storage modes is answered by the buffer itself. */
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	struct perf_scope gl_p_scope __attribute__((cleanup(perf_scope_done), unused)) =
		{ PERF_RES_BUF, perf_now_ns(), 0 };
	(void)options;   /* every allocation here is CPU-visible; the buffer says so honestly */
	HakiosMetalBuffer *made = [[HakiosMetalBuffer alloc] initWithDevice:self gpu:_gpu length:length];
	return made;
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	HakiosMetalBuffer *buffer = [self newBufferWithLength:length options:options];

	if (buffer != nil && bytes != NULL && [buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	return buffer;
}

/*
 * (hakios, metal 324) THE BYTES A DRAW BINDS, WITHOUT A BUFFER A DRAW.
 *
 * Every -setVertexBytes:/-setFragmentBytes: used to make a kernel buffer (a GEM allocation,
 * its page tables, the client's mapping) and copy the bytes into it, then drop it when the
 * command buffer ended. The window server calls them for the uniform block of every draw,
 * and that allocation was the frame: 56 commits a second with 1.4 ms of GPU and 51 ms of
 * draw_vbo still left most of a 100 ms frame unaccounted for.
 *
 * One buffer serves them all. Each call takes the next 256-byte-aligned slice, so the draws
 * of a frame address different bytes, and -commit's finish -- this driver's completion --
 * resets it: no draw is still reading the arena when the next frame writes it. The size only
 * grows (to what the busiest frame needs), so after a few frames nothing is allocated.
 */
- (id)hakiosTakeArena:(NSUInteger *)size
{
	id arena = nil;

	if (!_fenceInit)
		return nil;
	pthread_mutex_lock(&_poolLock);
	if (_arenaCacheCount > 0) {
		_arenaCacheCount--;
		arena = _arenaCache[_arenaCacheCount];
		if (size != NULL)
			*size = _arenaCacheSize[_arenaCacheCount];
		_arenaCache[_arenaCacheCount] = nil;
		_arenaCacheSize[_arenaCacheCount] = 0;
	}
	pthread_mutex_unlock(&_poolLock);
	return arena;   /* ownership passes to the caller */
}

- (void)hakiosReturnArena:(id)arena size:(NSUInteger)size
{
	if (arena == nil || !_fenceInit)
		return;
	pthread_mutex_lock(&_poolLock);
	if (_arenaCacheCount < 4) {
		_arenaCache[_arenaCacheCount] = [arena retain];
		_arenaCacheSize[_arenaCacheCount] = size;
		_arenaCacheCount++;
	}
	pthread_mutex_unlock(&_poolLock);
}

/* Profile 0's own table says maxVertexAmplificationCount is 1, so anything above one is
 * not supported, and saying otherwise would be a lie Metal would act on. */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count
{
	return count <= 1;
}

@end

@implementation HakiosMetalBuffer

/* (gl1409) ANGLE attributes every Metal resource to the WebContent process with
 * -setOwnerWithIdentity: (MTLResourceSPI; WebKit's rx::mtl::setOwnerWithIdentity in
 * mtl_resource_spi.h). A resource that does not answer it makes the WebKit GPU process
 * throw NSInvalidArgumentException inside RemoteGraphicsContextGL (gl1408 log: userabort
 * after glTexImage2D -> setOwnerWithIdentity: through objc forwarding), so every WebGL
 * page kills the GPU process. Ownership accounting is not implemented here: answer
 * KERN_NOT_SUPPORTED (46), as NativeMetal's bridge does. */
- (int)setOwnerWithIdentity:(unsigned)identity
{
	(void) identity;
	return 46;
}

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLBuffer");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLBuffer) refused\n");
	}
}

- (instancetype)initWithDevice:(HakiosMetalDevice *)device
			   gpu:(io_connect_t)gpu
			length:(NSUInteger)length
{
	struct gem_new request = { .size = length, .flags = 0, .handle = 0 };
	size_t size = sizeof(request);

	self = [super init];
	if (self == nil) {
		return nil;
	}

	/* Two ways to the same kernel. When the compiler library is loaded, the memory comes
	 * from Mesa, because only such a buffer can be handed to a dispatch; without it the
	 * kernel's GEM interface is used directly, so that a device with no GPU library still
	 * gives memory a program can write. Which one happened is visible in -mesaBuffer. */
	if (mesa_available() && [device mesaDevice] != NULL) {
		char why[256] = { 0 };

		_mesa = mesa.buffer_create([device mesaDevice], length, why, sizeof(why));
		if (_mesa == NULL) {
			rw_print("Mesa would not allocate %lu bytes: %s\n",
			         (unsigned long)length, why);
			[self release];
			return nil;
		}
		_owner = device;
		_length = length;
		_contents = mesa.buffer_map(_mesa);
		return self;
	}
	if (gpu == IO_OBJECT_NULL || length == 0) {
		rw_print("a buffer of %lu bytes needs a gpu client\n",
		         (unsigned long)length);
		[self release];
		return nil;
	}
	if (IOConnectCallStructMethod(gpu, kMsmGemNew, &request, sizeof(request), &request,
				      &size) != KERN_SUCCESS || request.handle == 0) {
		rw_print("the kernel would not allocate %lu bytes\n",
		         (unsigned long)length);
		[self release];
		return nil;
	}
	_owner = device;
	_gpu = gpu;
	_handle = request.handle;
	_length = length;

	/* the address the GPU will see, which is what a command stream carries */
	struct gem_info info = { .handle = _handle, .info = MSM_INFO_GET_IOVA };

	size = sizeof(info);
	if (IOConnectCallStructMethod(gpu, kMsmGemInfo, &info, sizeof(info), &info,
				      &size) == KERN_SUCCESS) {
		_iova = info.value;
	}

	/* and the address this processor will see: the mapping is as the memory is made,
	 * write-combined, exactly as Mesa takes it */
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;

	if (IOConnectMapMemory64(gpu, _handle, mach_task_self(), &address, &mapped,
				 kIOMapAnywhere) == KERN_SUCCESS) {
		_contents = (void *)(uintptr_t)address;
	} else {
		rw_print("buffer %u is allocated but could not be mapped\n", _handle);
	}
	return self;
}

- (struct rwa_buffer *)mesaBuffer
{
	return _mesa;
}

- (void *)hakiosContents
{
	return _extBytes != NULL ? _extBytes : _contents;
}

- (NSUInteger)hakiosLength
{
	return _length;
}

- (uint64_t)hakiosModGen
{
	return _modGen;
}

- (void)hakiosSetExternalBytes:(void *)bytes
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	_extBytes = bytes;
	_extHash = (bytes != NULL && _length > 0) ? rwa_mem_hash((const uint8_t *)bytes, _length) : 0;
	_lastSyncGen = _modGen;
	if (_extDeallocator != NULL) {
		[_extDeallocator release];
		_extDeallocator = NULL;
	}
	if (deallocator != NULL) {
		_extDeallocator = [deallocator copy];
	}
}

- (void)hakiosSyncExternalBytes
{
	if (_extBytes != NULL && _contents != NULL && _length > 0) {
		uint64_t h = rwa_mem_hash((const uint8_t *)_extBytes, _length);
		if (_modGen != _lastSyncGen || h != _extHash) {
			memcpy(_contents, _extBytes, _length);
			_lastSyncGen = _modGen;
			_extHash = h;
		}
	}
}

- (void)dealloc
{
	if (_mesa != NULL) {
		mesa.buffer_destroy(_mesa);
		_mesa = NULL;
	} else {
		if (_contents != NULL) {
			IOConnectUnmapMemory64(_gpu, _handle, mach_task_self(),
					       (mach_vm_address_t)(uintptr_t)_contents);
		}
		if (_handle != 0) {
			struct gem_close request = { .handle = _handle, .pad = 0 };
			size_t size = sizeof(request);

			IOConnectCallStructMethod(_gpu, kDrmGemClose, &request, sizeof(request), &request,
						  &size);
		}
	}
	if (_extDeallocator != NULL) {
		void (^d)(void *, NSUInteger) = _extDeallocator;
		void *eb = _extBytes;
		NSUInteger el = _length;

		_extDeallocator = NULL;
		_extBytes = NULL;
		d(eb, el);
		[d release];
	}
	[super dealloc];
}

- (void *)contents          { return _extBytes != NULL ? _extBytes : _contents; }
- (NSUInteger)length        { return _length; }
- (id)device                { return _owner; }
- (uint64_t)gpuAddress      { return _iova; }
- (NSUInteger)allocatedSize { return _length; }

/* The memory is write-combined and the GPU reads it through no cache of ours, so there is
 * nothing to push out; saying so is not the same as doing nothing by accident. */
- (void)didModifyRange:(NSRange)range    { (void)range; _modGen++; }

/* What was asked for does not change what was given: every allocation here is one kind of
 * memory, and the honest answer is the kind it is. */
- (NSUInteger)storageMode        { return 0; }   /* MTLStorageModeShared */
- (NSUInteger)cpuCacheMode       { return 1; }   /* MTLCPUCacheModeWriteCombined */
- (NSUInteger)resourceOptions    { return 0; }
- (NSUInteger)hazardTrackingMode { return 0; }   /* MTLHazardTrackingModeDefault */

/* MTLPurgeableStateNonVolatile (2), whatever was asked for, and that is the answer and not
 * a refusal: this memory is never volatile -- the kernel holds it from kMsmGemNew to
 * kDrmGemClose -- so there is no state for a caller to change and none to report but this
 * one. (Zero, which this used to answer, is not an MTLPurgeableState at all, and Metal has
 * a path that then believes the resource was purged: see -addPurgedResource: on the command
 * buffer.) */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap                      { return nil; }
- (NSUInteger)heapOffset        { return 0; }
- (BOOL)isAliasable             { return NO; }
- (void)makeAliasable           { }

/*
 * What <MTLResourceSPI> and <MTLBuffer> require and nothing in this chain answered: ten
 * methods, every one of them an abort in whatever daemon asked first. They are answers, and
 * most of them are true rather than evasive -- which is the point of counting what a
 * protocol demands instead of what our own tests happen to send.
 *
 * Aliasing: nothing here aliases anything. Every buffer is its own GEM allocation (or its
 * own Mesa allocation), there are no heaps and -makeAliasable does nothing, so "does this
 * overlap that" is NO for every pair, for certain.
 *
 * Completion: this driver's -commit runs the recorded work and -waitUntilCompleted fences
 * it, and nothing hands a resource back to a caller before the submission it was part of
 * has been made. There is no per-resource completion to wait for, so YES and a return are
 * the honest pair -- and if a second ring ever appears, these two are where it has to be
 * answered again.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isComplete        { return YES; }
- (void)waitUntilComplete { }
- (BOOL)isPurgeable       { return NO; }
/* Protected (DRM) memory is a kernel capability this port does not have; zero is "none of
 * the protection options", which is what this memory has. */
- (NSUInteger)protectionOptions { return 0; }
/* The options before the device filtered them: the device filters nothing, so this is the
 * same answer -resourceOptions gives. */
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Whose allocation this is for the kernel's accounting. We do not tell the kernel, so the
 * only true answer is this process, and a setter that remembers what it was told. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
/*
 * A texture laid over this buffer's memory. Textures exist now -- the comment here used to say
 * they did not -- but the contract still has no call that lays one over a buffer we already own,
 * so this is nil with a reason rather than nil with a stale excuse.
 */
- (id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
		   bytesPerRow:(NSUInteger)bytesPerRow
{
	char why[256] = { 0 };
	const uint8_t *src = (const uint8_t *)[self contents];

	if (descriptor == nil || _owner == nil || [_owner mesaDevice] == NULL ||
	    src == NULL || offset >= _length ||
	    mesa.texture_create == NULL || mesa.texture_write == NULL) {
		return nil;
	}
	MTLTextureDescriptor *d = (MTLTextureDescriptor *)descriptor;
	struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[d pixelFormat],
		.type = (unsigned)[d textureType],
		.width = (unsigned)[d width],
		.height = (unsigned)[d height],
		.depth = (unsigned)[d depth],
		.array_length = (unsigned)[d arrayLength],
		.mip_levels = (unsigned)[d mipmapLevelCount],
		.sample_count = (unsigned)[d sampleCount],
		.usage = (unsigned)[d usage],
	};
	struct rwa_texture *texture = mesa.texture_create([_owner mesaDevice], &shape, why, sizeof(why));
	if (texture == NULL) {
		return nil;
	}
	unsigned origin[3] = { 0, 0, 0 };
	unsigned size[3] = { shape.width, shape.height ? shape.height : 1, 1 };
	if (bytesPerRow > 0 && size[1] > 1 &&
	    offset + (size_t)(size[1] - 1) * (size_t)bytesPerRow >= _length) {
		rw_print("buffer->newTexture out of range: off %lu row %lu h %u len %lu\n",
			 (unsigned long)offset, (unsigned long)bytesPerRow, size[1],
			 (unsigned long)_length);
		mesa.texture_destroy(texture);
		return nil;
	}
	if (mesa.texture_write(texture, 0, 0, origin, size, src + offset, bytesPerRow, why, sizeof(why)) != 0) {
		rw_print("buffer->newTexture write failed: %s\n", why);
		mesa.texture_destroy(texture);
		return nil;
	}
	HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:_owner
								   texture:texture
								     shape:&shape];
	[made hakiosSetBackingBuffer:self offset:offset bytesPerRow:bytesPerRow];
	return made;
}

- (id)newLinearTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
			 bytesPerRow:(NSUInteger)bytesPerRow
		       bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

@end

/* (gl1410) Number of slices (cube faces or array layers) a texture shape spans. The numbers
 * are MTLTextureType's: 1DArray 1, 2DArray 3, Cube 5, CubeArray 6, 2DMultisampleArray 8. */
static NSUInteger
rw_texture_slice_count(const struct rwa_texture_shape *shape)
{
	NSUInteger layers = shape->array_length ? shape->array_length : 1;

	switch (shape->type) {
	case 5:                       /* MTLTextureTypeCube */
		return 6;
	case 6:                       /* MTLTextureTypeCubeArray */
		return 6 * layers;
	case 1:                       /* MTLTextureType1DArray */
	case 3:                       /* MTLTextureType2DArray */
	case 8:                       /* MTLTextureType2DMultisampleArray */
		return layers;
	default:
		return 1;
	}
}

/* diag_start_xudaz */
static unsigned long rw_texture_view_logs;
/* diag_end_xudaz */

@implementation HakiosMetalTexture
/* (gl1409) see -[HakiosMetalBuffer setOwnerWithIdentity:]: ANGLE sends this MTLResourceSPI
 * message after -newTextureWithDescriptor:, and an unrecognized selector here aborts the
 * WebKit GPU process on every WebGL texture creation. */
- (int)setOwnerWithIdentity:(unsigned)identity
{
	(void) identity;
	return 46;
}
- (unsigned)hakiosSurfaceID { return _surfaceID; }
- (void)hakiosSetSurfaceID:(unsigned)surface { _surfaceID = surface; }
- (void)hakiosSetSurface:(void *)surface plane:(NSUInteger)plane { _surface = surface; _surfacePlane = plane; }
- (void)hakiosSetPhysTexture:(struct rwa_texture *)phys { _physTexture = phys; }
- (struct rwa_texture *)hakiosPhysTexture { return _physTexture; }
- (void)hakiosSetSurfaceCopyBase:(void *)base row:(size_t)row
{
	_surfaceCopy = YES;
	_surfaceCopyBase = base;
	_surfaceCopyRow = row;
	_surfaceCopyDirty = NO;
	rwa_surface_copy_register(self, base, row);
}
- (BOOL)hakiosIsSurfaceCopy { return _surfaceCopy; }
- (void)hakiosMarkSurfaceDirty
{
	if (!_surfaceCopy)
		return;
	_surfaceCopyDirty = YES;
	rwa_surface_copy_mark(self);
}
- (void)hakiosSetYUVRange:(int)range seed:(uint32_t)seed
{
	if (range < 0 || _surface == NULL)
		return;
	if (_yuvRange < 0)
		CFRetain((CFTypeRef)_surface);
	_yuvRange = range;
	_yuvSeed = seed;
}
- (void)hakiosSetBackingBuffer:(id)buf offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row
{
	if (_backingBuffer != buf) {
		[_backingBuffer release];
		_backingBuffer = [buf retain];
	}
	_backingOffset = offset;
	_backingRowBytes = row;
	_backingSyncGen = 0;
	_backingHash = 0;
	if (_backingBuffer != nil) {
		const uint8_t *src = (const uint8_t *)[_backingBuffer contents];
		NSUInteger blen = [_backingBuffer length];
		unsigned h = _shape.height ? _shape.height : 1;

		_backingSyncGen = [(HakiosMetalBuffer *)_backingBuffer hakiosModGen];
		if (src != NULL && offset < blen) {
			size_t span = blen - offset;
			if (row > 0 && h > 0) {
				size_t max_span = (size_t)h * (size_t)row;
				if (max_span < span)
					span = max_span;
			}
			_backingHash = rwa_mem_hash(src + offset, span);
		}
	}
}

- (void)hakiosSetExternalBytes:(void *)bytes length:(NSUInteger)len
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	_extBytes = bytes;
	_extLength = len;
	_extHash = (bytes != NULL && len > 0) ? rwa_mem_hash((const uint8_t *)bytes, len) : 0;
	if (_extDeallocator != NULL) {
		[_extDeallocator release];
		_extDeallocator = NULL;
	}
	if (deallocator != NULL) {
		_extDeallocator = [deallocator copy];
	}
}

- (void)hakiosRefreshYUVIfNeeded
{
	static uint32_t (*get_seed)(void *);
	uint32_t now_seed;
	char why[128] = { 0 };

	if (_backingBuffer != nil && _texture != NULL && mesa.texture_write != NULL) {
		const uint8_t *src = (const uint8_t *)[_backingBuffer contents];
		NSUInteger blen = [_backingBuffer length];
		unsigned origin[3] = { 0, 0, 0 };
		unsigned size[3] = { _shape.width, _shape.height ? _shape.height : 1, 1 };

		if (src != NULL && _backingOffset < blen &&
		    (_backingRowBytes == 0 || size[1] <= 1 ||
		     _backingOffset + (size_t)(size[1] - 1) * (size_t)_backingRowBytes < blen)) {
			size_t span = blen - _backingOffset;
			if (_backingRowBytes > 0 && size[1] > 0) {
				size_t max_span = (size_t)size[1] * (size_t)_backingRowBytes;
				if (max_span < span)
					span = max_span;
			}
			uint64_t gen = [(HakiosMetalBuffer *)_backingBuffer hakiosModGen];
			uint64_t h = rwa_mem_hash(src + _backingOffset, span);
			if (gen != _backingSyncGen || h != _backingHash) {
				if (mesa.texture_write(_texture, 0, 0, origin, size,
						       src + _backingOffset, _backingRowBytes,
						       why, sizeof(why)) == 0) {
					_backingSyncGen = gen;
					_backingHash = h;
				}
			}
		}
	}
	if (_extBytes != NULL && _texture != NULL && mesa.texture_write != NULL) {
		uint64_t h = rwa_mem_hash((const uint8_t *)_extBytes, _extLength);
		if (h != _extHash) {
			unsigned origin[3] = { 0, 0, 0 };
			unsigned size[3] = { _shape.width, _shape.height ? _shape.height : 1, 1 };

			if (mesa.texture_write(_texture, 0, 0, origin, size,
					       _extBytes, 0, why, sizeof(why)) == 0) {
				_extHash = h;
			}
		}
	}
	if (_yuvRange < 0 || _surface == NULL || _texture == NULL)
		return;
	if (get_seed == NULL)
		get_seed = (uint32_t (*)(void *))dlsym(RTLD_DEFAULT, "IOSurfaceGetSeed");
	if (get_seed == NULL)
		return;
	now_seed = get_seed(_surface);
	if (now_seed == _yuvSeed)
		return;
	if (rwa_yuv420_upload_to_texture(_texture, _surface, _shape.width, _shape.height,
					 _yuvRange == 1, &now_seed, why, sizeof(why)) == 0) {
		_yuvSeed = now_seed;
	}
}

+ (void)load
{
	/* MTLTexture is what an application sees. MTLTextureImplementation is what Metal
	 * itself checks: -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:]
	 * (0x181a350a0) asks conformsToProtocol: for it and reports "texture is not a
	 * MTLTextureImplementation." Only the conformance is tested on that path -- nothing
	 * sends its 68 members -- so declaring it is honest and is what lets a texture of ours
	 * be a render target at all. */
	const char *names[] = { "MTLTexture", "MTLTextureImplementation" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Protocol *p = objc_getProtocol(names[i]);

		if (p == NULL) {
			continue;
		}
		if (!class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
			rw_print("class_addProtocol(%s) refused\n", names[i]);
		}
	}
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			      texture:(struct rwa_texture *)texture
				shape:(const struct rwa_texture_shape *)shape
{
	self = [super init];
	if (self == nil) {
		mesa.texture_destroy(texture);
		return nil;
	}
	_owner = device;
	_texture = texture;
	_shape = *shape;
	_yuvRange = -1;
	_ownsTexture = YES;
	_viewSwizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
						     MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
	return self;
}

/* (gl1410) A view over the parent's rwa_texture: no second allocation and no second owner.
 * level/slice are relative to the parent, and are folded into absolute offsets so that
 * -replaceRegion:/-getBytes: reach the right mip and slice of the root texture. */
- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			      parent:(HakiosMetalTexture *)parent
			       shape:(const struct rwa_texture_shape *)shape
			       level:(NSUInteger)level
			       slice:(NSUInteger)slice
			     swizzle:(MTLTextureSwizzleChannels)swizzle
{
	self = [super init];
	if (self == nil)
		return nil;

	_owner = device;
	_parentView = [parent retain];
	_texture = parent->_texture;
	_shape = *shape;
	_yuvRange = -1;
	_ownsTexture = NO;
	_viewLevel = parent->_viewLevel + level;
	_viewSlice = parent->_viewSlice + slice;
	_parentRelativeLevel = level;
	_parentRelativeSlice = slice;
	_viewSwizzle = swizzle;
	return self;
}

- (void)dealloc
{
	if (_surfaceCopy)
		rwa_surface_copy_unregister(self);
	if (_physTexture != NULL) {
		mesa.texture_destroy(_physTexture);
		_physTexture = NULL;
	}
	if (_yuvRange >= 0 && _surface != NULL) {
		CFRelease((CFTypeRef)_surface);
		_surface = NULL;
		_yuvRange = -1;
	}
	if (_backingBuffer != nil) {
		[_backingBuffer release];
		_backingBuffer = nil;
	}
	if (_ownsTexture && _texture != NULL) {
		mesa.texture_destroy(_texture);
		_texture = NULL;
	}
	if (_parentView != nil) {
		[_parentView release];
		_parentView = nil;
	}
	if (_extDeallocator != NULL) {
		void (^d)(void *, NSUInteger) = _extDeallocator;
		void *eb = _extBytes;
		NSUInteger el = _extLength;

		_extDeallocator = NULL;
		_extBytes = NULL;
		d(eb, el);
		[d release];
	}
	[super dealloc];
}

- (struct rwa_texture *)mesaTexture { return _texture; }

/* (gl1421) the subresource this object addresses: the root's shape or the view's shape,
 * plus the absolute mip level and layer/cube face the view was created at. */
- (void)hakiosViewInfo:(struct rwa_texture_view_info *)v
{
	if (v == NULL)
		return;
	v->type = (unsigned)_shape.type;
	v->width = (unsigned)_shape.width;
	v->height = (unsigned)_shape.height;
	v->level = (unsigned)_viewLevel;
	v->slice = (unsigned)_viewSlice;
	v->pixel_format = (unsigned)_shape.pixel_format;
}

- (id)device                       { return _owner; }
- (NSUInteger)width                { return _shape.width; }
- (NSUInteger)height               { return _shape.height; }
- (NSUInteger)depth                { return _shape.depth; }
- (NSUInteger)mipmapLevelCount     { return _shape.mip_levels; }
- (NSUInteger)arrayLength          { return _shape.array_length; }
- (NSUInteger)sampleCount          { return _shape.sample_count; }
- (NSUInteger)pixelFormat          { return _shape.pixel_format; }
- (NSUInteger)textureType          { return _shape.type; }
- (NSUInteger)usage                { return _shape.usage; }
- (BOOL)isFramebufferOnly          { return NO; }
- (BOOL)allowGPUOptimizedContents  { return NO; }
- (id)parentTexture                { return _parentView; }
- (NSUInteger)parentRelativeLevel  { return _parentRelativeLevel; }
- (NSUInteger)parentRelativeSlice  { return _parentRelativeSlice; }
- (id)buffer                       { return _backingBuffer; }
- (NSUInteger)bufferOffset         { return _backingOffset; }
- (NSUInteger)bufferBytesPerRow    { return _backingRowBytes; }
- (id)iosurface                    { return _surface; }
- (NSUInteger)iosurfacePlane       { return _surfacePlane; }
/* MTLStorageModeShared, except for a multisample texture, which Metal does not allow to be
 * one: "MTLTextureDescriptor: Multisample textures cannot be allocated with
 * MTLStorageModeShared on this device" is Metal's own sentence, in the framework's own
 * __cstring and not in the validation layer. Answering Private for one is not bookkeeping
 * -- Shared is what makes -replaceRegion: and -getBytes: legal, and those are exactly the
 * two calls the compiler library refuses on a multisample texture (and refuses because
 * neither side can give the samples of a texel a defined order through a map). So the
 * storage mode this reports and the calls that work on it say the same thing. */
- (NSUInteger)storageMode
{
	return _shape.sample_count > 1 ? 2 : 0;   /* MTLStorageModePrivate : Shared */
}
- (NSUInteger)cpuCacheMode         { return 1; }
- (NSUInteger)resourceOptions      { return 0; }
- (NSUInteger)hazardTrackingMode   { return 0; }
- (NSUInteger)allocatedSize        { return 0; }   /* not accounted for yet, and says so */
/* MTLPurgeableStateNonVolatile, for the reason written over the buffer's own: a texture of
 * the compiler library's is held until it is destroyed, so there is no volatile state to
 * report and zero was not a state at all. */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap                         { return nil; }
- (NSUInteger)heapOffset           { return 0; }
- (BOOL)isAliasable                { return NO; }
- (void)makeAliasable              { }

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
		slice:(NSUInteger)slice
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
	bytesPerImage:(NSUInteger)image
{
	uint64_t gl_p_bytes = (uint64_t) stride * (uint64_t) region.size.height *
		(uint64_t) (region.size.depth != 0 ? region.size.depth : 1);
	struct perf_scope gl_p_scope __attribute__((cleanup(perf_scope_done), unused)) =
		{ PERF_RES_TEXWRITE, perf_now_ns(), gl_p_bytes };
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	(void)image;
	if (mesa.texture_write(_texture, (unsigned)(_viewLevel + level), (unsigned)(_viewSlice + slice),
			       origin, size, bytes, stride, why, sizeof(why)) != 0) {
		rw_print("writing texels: %s\n", why);
	} else if (_surfaceCopy) {
		[self hakiosMarkSurfaceDirty];
	}
}

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:stride
	      bytesPerImage:0];
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
   bytesPerImage:(NSUInteger)image
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
	   slice:(NSUInteger)slice
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	(void)image;
	if (mesa.texture_read(_texture, (unsigned)(_viewLevel + level), (unsigned)(_viewSlice + slice),
			      origin, size, bytes, stride, why, sizeof(why)) != 0) {
		rw_print("reading texels: %s\n", why);
	}
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:stride bytesPerImage:0 fromRegion:region
	   mipmapLevel:level slice:0];
}

- (BOOL)hakiosReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	if (mesa.depth_read == NULL) {
		rw_print("this compiler library has no rwa_depth_read, so it is "
		         "older than this driver and cannot say what a depth buffer holds\n");
		return NO;
	}
	if (mesa.depth_read(_texture, (unsigned)_viewLevel, (unsigned)_viewSlice, origin, size,
			    depth, stencil, why, sizeof(why)) != 0) {
		rw_print("reading the depth of a texture: %s\n", why);
		return NO;
	}
	return YES;
}

/*
 * (gl1410) Texture views. A view is a second MTLTexture over the same rwa_texture: the
 * compiler library has no call that makes one, so the C++ side is a HakiosMetalTexture that
 * shares _texture (no allocation, no destroy) and records the level/slice/format shape of
 * the view. ANGLE makes these for mip/level/slice views, sRGB linear views and stencil views;
 * returning nil made WebGL's render targets and texture uploads hold a nil MTLTexture.
 *
 * The base level/slice is folded into absolute offsets for -replaceRegion: and -getBytes:.
 * Shaders and render passes still see the whole root rwa_texture (air_metal.h's bindings
 * carry no level/slice), so a sub-level view used directly as a render target or sampler is
 * an approximation for now; the log below says which views are actually asked for.
 */
- (id)hakiosNewViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	const NSUInteger parentLevels = _shape.mip_levels ? _shape.mip_levels : 1;
	const NSUInteger parentSlices = rw_texture_slice_count(&_shape);
	struct rwa_texture_shape shape = _shape;
	NSUInteger width, height, depth, layers;
	HakiosMetalTexture *view;

	if (type > 9 /* MTLTextureTypeTextureBuffer */) {
		rw_print("texture view refused: texture type %lu is not a Metal texture type\n",
			 (unsigned long)type);
		return nil;
	}
	if (type == 9) {
		rw_print("texture view refused: MTLTextureTypeTextureBuffer is not served\n");
		return nil;
	}
	if (levels.length == 0 || levels.location > parentLevels ||
	    levels.length > parentLevels - levels.location) {
		rw_print("texture view refused: levels %lu+%lu outside the parent's %lu\n",
			 (unsigned long)levels.location, (unsigned long)levels.length,
			 (unsigned long)parentLevels);
		return nil;
	}
	if (slices.length == 0 || slices.location > parentSlices ||
	    slices.length > parentSlices - slices.location) {
		rw_print("texture view refused: slices %lu+%lu outside the parent's %lu (type %lu)\n",
			 (unsigned long)slices.location, (unsigned long)slices.length,
			 (unsigned long)parentSlices, (unsigned long)_shape.type);
		return nil;
	}

	width = _shape.width >> levels.location;
	height = _shape.height >> levels.location;
	if (width == 0)
		width = 1;
	if (height == 0)
		height = 1;
	depth = _shape.depth ? _shape.depth : 1;
	if (type == 7) {               /* MTLTextureType3D */
		depth >>= levels.location;
		if (depth == 0)
			depth = 1;
	} else if (type == 2 || type == 3 || type == 4 || type == 8) {
		depth = 1;             /* 2D, 2DArray, 2DMultisample, 2DMultisampleArray */
	}
	if (type == 1 || type == 3 || type == 8)       /* 1DArray, 2DArray, 2DMultisampleArray */
		layers = slices.length;
	else if (type == 6)                            /* MTLTextureTypeCubeArray */
		layers = (slices.length + 5) / 6;
	else
		layers = 1;
	if (layers == 0)
		layers = 1;

	shape.pixel_format = (unsigned)format;
	shape.type = (unsigned)type;
	shape.width = (unsigned)width;
	shape.height = (unsigned)height;
	shape.depth = (unsigned)depth;
	shape.array_length = (unsigned)layers;
	shape.mip_levels = (unsigned)levels.length;
	shape.sample_count = _shape.sample_count ? _shape.sample_count : 1;
	shape.usage = _shape.usage;

	view = [[HakiosMetalTexture alloc] initWithHakiosDevice:_owner
							 parent:self
							  shape:&shape
							  level:(NSUInteger)levels.location
							  slice:(NSUInteger)slices.location
							swizzle:swizzle];
	if (view == nil)
		return nil;

	/* diag_start_xudaz */
	if (rw_texture_view_logs < 64) {
		rw_texture_view_logs++;
		rw_print("texture view: parent %lux%lu fmt %lu type %lu mips %lu slices %lu -> "
			 "%lux%lu fmt %lu type %lu mips %lu layers %lu "
			 "(levels %lu+%lu slices %lu+%lu, abs level %lu slice %lu)%s\n",
			 (unsigned long)_shape.width, (unsigned long)_shape.height,
			 (unsigned long)_shape.pixel_format, (unsigned long)_shape.type,
			 (unsigned long)parentLevels, (unsigned long)parentSlices,
			 (unsigned long)width, (unsigned long)height, (unsigned long)format,
			 (unsigned long)type, (unsigned long)levels.length,
			 (unsigned long)layers, (unsigned long)levels.location,
			 (unsigned long)levels.length, (unsigned long)slices.location,
			 (unsigned long)slices.length, (unsigned long)view->_viewLevel,
			 (unsigned long)view->_viewSlice,
			 format != _shape.pixel_format ? " (format differs from parent)" : "");
	}
	/* diag_end_xudaz */
	return view;
}

- (id)newTextureViewWithPixelFormat:(NSUInteger)format
{
	NSRange levels = NSMakeRange(0, _shape.mip_levels ? _shape.mip_levels : 1);
	NSRange slices = NSMakeRange(0, rw_texture_slice_count(&_shape));

	return [self hakiosNewViewWithPixelFormat:format
				      textureType:_shape.type
					   levels:levels
					   slices:slices
					  swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed,
										 MTLTextureSwizzleGreen,
										 MTLTextureSwizzleBlue,
										 MTLTextureSwizzleAlpha)];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
{
	return [self hakiosNewViewWithPixelFormat:format
				      textureType:type
					   levels:levels
					   slices:slices
					  swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed,
										 MTLTextureSwizzleGreen,
										 MTLTextureSwizzleBlue,
										 MTLTextureSwizzleAlpha)];
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	return [self hakiosNewViewWithPixelFormat:format
				      textureType:type
					   levels:levels
					   slices:slices
					  swizzle:swizzle];
}
- (id)newSharedTextureHandle { return nil; }   /* nothing here is shared between processes */

/* Served out of the shape this texture was made with, which is the only place that
 * knowledge exists: a cube is six faces (MTLTextureTypeCube is 3, CubeArray is 4),
 * everything else is one. */
- (NSUInteger)numFaces
{
	return (_shape.type == 3 || _shape.type == 4) ? 6 : 1;
}
/* The identity swizzle, and it is the truth rather than a default: a texture of this driver
 * is made from a descriptor's format alone and nothing reorders its channels, so red reads
 * as red. MTLTextureSwizzleChannelsDefault is that same quadruple. */
- (MTLTextureSwizzleChannels)swizzle
{
	return _viewSwizzle;
}
- (unsigned int)swizzleKey { return 0; }   /* the key of "nothing is swizzled" */
/* Nothing here is a view, so every texture is its own root, and nil is what Apple's own
 * resource answers for one that was allocated rather than derived. */
- (id)rootResource { return nil; }

/*
 * True by construction, and each is a sentence about this driver rather than a shrug:
 *
 *   - nothing aliases: each texture is its own allocation of the compiler library's, there
 *     are no heaps, and -makeAliasable does nothing, so "does this overlap that" is NO for
 *     every pair, for certain;
 *   - nothing is compressed: the library allocates surfaces with no lossless-compression
 *     metadata, so there is no compression and nothing to feed back;
 *   - nothing is sparse: there is no tail, so its size and its first mipmap are zero;
 *   - nothing is a drawable: a texture of this driver never comes from a CAMetalLayer, it is
 *     the attachment a pass draws into and -getBytes: reads back;
 *   - nothing is purgeable or incomplete, for the reason written over the buffer's pair.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isCompressed             { return NO; }
- (NSInteger)compressionFeedback { return 0; }
- (BOOL)isSparse                 { return NO; }
- (NSUInteger)firstMipmapInTail  { return 0; }
- (NSUInteger)tailSizeInBytes    { return 0; }
- (BOOL)isShareable              { return NO; }
- (BOOL)isDrawable               { return NO; }
- (BOOL)isComplete               { return YES; }
- (void)waitUntilComplete        { }
- (BOOL)isPurgeable              { return NO; }
- (NSUInteger)protectionOptions  { return 0; }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Zero is "not rotated": this texture is not a rotated view of a display surface, which is
 * the only thing in Metal that sets this. */
- (void)hakiosSetRotation:(NSUInteger)rot { _rotation = rot; }
- (NSUInteger)rotation { return _rotation; }
/*
 * The identifier an argument buffer would hold for this texture. This driver has no
 * argument buffers -- the device answers no to every tier of them -- and the compiler
 * library hands out no bindless handle, so there is no identifier to give; zero is the one
 * value that cannot be mistaken for a resource, and it is said once because a caller that
 * asks is a caller that was about to write it into a buffer a shader reads.
 */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID resourceID = { 0 };

	RW_ONCE("a GPU resource ID was asked of a texture; this driver has no "
		"argument buffers and no bindless handles, so it answers zero\n");
	return resourceID;
}
- (NSUInteger)gpuHandle { return 0; }
/* Whose allocation this is for the kernel's accounting. We never tell the kernel, so the
 * true answer is this process until somebody says otherwise, and then it is what they said. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }

@end

@implementation HakiosMetalSampler

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			      sampler:(struct rwa_sampler *)sampler
			   descriptor:(id)descriptor
{
	/* the initialiser AGXA11FamilySampler sends to super; the descriptor is passed on
	 * because the base keeps it and the pipeline-state assertions taught us not to send
	 * nil to one of these */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		mesa.sampler_destroy(sampler);
		return nil;
	}
	_sampler = sampler;
	return self;
}

- (void)dealloc
{
	if (_sampler != NULL) {
		mesa.sampler_destroy(_sampler);
	}
	[super dealloc];
}

- (struct rwa_sampler *)mesaSampler { return _sampler; }

@end

@implementation HakiosMetalDepthStencilState

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	/* The base class's own designated initialiser, which validates the descriptor,
	 * sends `init` to super and fills _device and _label (0x181a29b38). The descriptor
	 * is handed on for the same reason the sampler's is: the base reads it, and a nil
	 * there is reported by Apple's own validation. */
	self = [super initWithDevice:device depthStencilDescriptor:descriptor];
	if (self == nil) {
		mesa.depth_stencil_destroy(state);
		return nil;
	}
	_state = state;

	/*
	 * The four answers <MTLDepthStencilStateSPI> requires and the base class gives as
	 * NO (nil-stubs at 0x181b1b5e0 and its neighbours). They are the only methods of
	 * this object that are a statement about what it will do, so they are derived from
	 * the descriptor rather than left at a default that would be false for every state
	 * that writes anything.
	 *
	 * "Reads" means the test consults the buffer: MTLCompareFunctionAlways consults
	 * nothing, anything else does. For the stencil an operation other than Keep also
	 * reads it, because incrementing or inverting a value means fetching it first.
	 */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };

	_depthCompare = (unsigned)[descriptor depthCompareFunction];
	_writesDepth = [descriptor isDepthWriteEnabled];
	_readsDepth = [descriptor depthCompareFunction] != MTLCompareFunctionAlways;
	for (unsigned i = 0; i < 2; i++) {
		MTLStencilDescriptor *f = faces[i];
		BOOL keeps;

		if (f == nil) {
			continue;   /* null_resettable, so this is Metal's default: no stencil */
		}
		keeps = [f stencilFailureOperation] == MTLStencilOperationKeep &&
			[f depthFailureOperation] == MTLStencilOperationKeep &&
			[f depthStencilPassOperation] == MTLStencilOperationKeep;
		if ([f stencilCompareFunction] != MTLCompareFunctionAlways || !keeps) {
			_readsStencil = YES;
		}
		if (!keeps && [f writeMask] != 0) {
			_writesStencil = YES;
		}
	}
	return self;
}

- (void)dealloc
{
	if (_state != NULL) {
		mesa.depth_stencil_destroy(_state);
	}
	[super dealloc];
}

- (struct rwa_depth_stencil *)mesaDepthStencil { return _state; }

- (BOOL)readsDepth    { return _readsDepth; }
- (BOOL)writesDepth   { return _writesDepth; }
- (BOOL)readsStencil  { return _readsStencil; }
- (BOOL)writesStencil { return _writesStencil; }
- (unsigned)hakiosDepthCompare { return _depthCompare; }

@end

@implementation HakiosMetalComputePipeline

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor
{
	/* _MTLComputePipelineState's designated initialiser is the one AGX sends to super
	 * (0x2092477e0 -> 0x181a2e068). The descriptor must not be nil: the base asserts on
	 * that at its own line 1504, and the first version of this passed nil and was killed
	 * by it. */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		mesa.compute_destroy(compute);
		return nil;
	}
	_owner = device;
	_compute = compute;
	_info = *info;
	/* and the same for a kernel with a set, for the same reason */
	if (_info.argbuf_mask != 0) {
		RW_ONCE("a compute pipeline declares argument buffers at Metal buffer indices "
			"%#x; their members are bound from what an MTLArgumentEncoder "
			"recorded\n", _info.argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	if (_compute != NULL) {
		mesa.compute_destroy(_compute);
	}
	[super dealloc];
}

- (struct rwa_compute *)compute
{
	return _compute;
}

/* The three the base class answers with nothing at all (docs/metal.md 10.8), so they can
 * only come from whoever compiled the shader -- which is why the contract carries them. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _info.max_threads_per_group; }
- (NSUInteger)threadExecutionWidth          { return _info.thread_execution_width; }
- (NSUInteger)staticThreadgroupMemoryLength { return _info.static_shared_bytes; }

- (id)device { return _owner; }

@end

@implementation HakiosMetalRenderPipeline

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			       render:(struct rwa_render *)render
				 info:(const struct rwa_render_info *)info
			   descriptor:(id)descriptor
{
	/* the initialiser AGXA11FamilyRenderPipeline sends to super (0x181a294dc), and a real
	 * descriptor, for the reason the compute one learned at its own line 1504 */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		mesa.render_destroy(render);
		return nil;
	}
	_owner = device;
	_render = render;
	_info = *info;
	snprintf(_label, sizeof(_label), "%s",
		 [descriptor label] != nil ? [[descriptor label] UTF8String] : "(no label)");
	{
		id frag = [descriptor fragmentFunction];

		snprintf(_frag, sizeof(_frag), "%s", frag != nil && [frag name] != nil
			 ? [[frag name] UTF8String] : "-");
	}
	/*
	 * (hakios, metal 261) Which vertex entry this pipeline was built with. The fragment
	 * entry alone cannot say whether a varying slot means the same thing on both sides:
	 * fixed_vert_lph_gen writes five (four texcoords then colour) and fixed_vert_lph_spc
	 * writes one (colour), and the slot of a fragment input is its position in the list.
	 */
	{
		id vert = [descriptor vertexFunction];

		snprintf(_vert, sizeof(_vert), "%s", vert != nil && [vert name] != nil
			 ? [[vert name] UTF8String] : "(generated)");
	}
	if (info->generated_vertex_stage) {
		rw_print("this pipeline's vertex stage was generated, so what it "
		         "draws is the fragment shader over the whole attachment\n");
	}
	/* The first pipeline of this process whose shaders declare an ARGUMENT BUFFER, named
	 * once: every measurement this port has of argument buffers is on the host, and this
	 * line is how a boot says a pipeline with a set was built at all. The indices matter
	 * because the draw binds nothing of that set out of the buffer table -- it binds what
	 * the encoder recorded for whatever buffer is bound there. */
	if (info->vertex_argbuf_mask != 0 || info->fragment_argbuf_mask != 0) {
		RW_ONCE("a render pipeline declares argument buffers: the vertex stage at "
			"Metal buffer indices %#x and the fragment stage at %#x. Their members "
			"are bound from what an MTLArgumentEncoder recorded, and a buffer "
			"bound there that nobody encoded is refused by name\n",
			info->vertex_argbuf_mask, info->fragment_argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	if (_render != NULL) {
		mesa.render_destroy(_render);
	}
	[super dealloc];
}

- (struct rwa_render *)render { return _render; }
- (const char *)labelString { return _label; }
- (const char *)fragmentName { return _frag; }
- (const char *)vertexName { return _vert; }
- (BOOL)writesDepth           { return _info.fragment_writes_depth != 0; }
- (unsigned)vertexStreamMask  { return _info.vertex_stream_mask; }
- (unsigned)vertexStreamCount { return _info.vertex_streams; }
- (unsigned)vertexElementCount { return _info.vertex_attribute_count; }
- (unsigned)vertexElementAttribute:(unsigned)index
{
	unsigned n = sizeof(_info.vertex_attribute_index) /
		     sizeof(_info.vertex_attribute_index[0]);

	/* ~0u and not 0 for an index past the end: attribute 0 is a real answer, and a
	 * caller that asked for element 5 of a pipeline with two would otherwise read the
	 * mapping as if it had five. */
	return index < _info.vertex_attribute_count && index < n
	    ? _info.vertex_attribute_index[index] : ~0u;
}
- (id)device                  { return _owner; }

/* The base class answers this one with `mov x0, #0; ret` (0x181b0eee0), and a zero would read
 * as "no threads"; the number is the one the compiler library reports for a compiled stage. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize      { return NO; }
- (NSUInteger)imageblockSampleLength        { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions
{
	(void)dimensions;
	return 0;
}

/* The last two of <MTLRenderPipelineStateSPI> that nothing in this chain answered. Shader
 * debug information is what Metal's own debugger reads out of a pipeline built with it;
 * there is none here, and nil is the answer Apple's driver gives for a pipeline that was
 * built without it, so the caller already has this path. */
- (id)newVertexShaderDebugInfo   { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }

@end

@implementation HakiosMetalWork

/* (hakios) the objects this draw names, held until the command buffer runs it: a pipeline or a texture that
 * CoreAnimation releases between encoding and -commit is otherwise freed under this record. */
- (void)keepObjects
{
	if (blitA != nil)
		[blitA retain];
	if (blitB != nil)
		[blitB retain];
	if (pipeline != nil)
		[pipeline retain];
	if (render != nil)
		[render retain];
	for (unsigned i = 0; i < colorCount && i < 8; i++)
		if (color[i] != nil)
			[color[i] retain];
	if (depth != nil)
		[depth retain];
	if (depthStencilState != nil)
		[depthStencilState retain];
	if (indexBuffer != nil)
		[indexBuffer retain];
	for (unsigned i = 0; i < vertexBufferCount && i < RW_MAX_BUFFERS; i++)
		if (vertexBuffers[i] != nil)
			[vertexBuffers[i] retain];
	for (unsigned i = 0; i < count && i < RW_MAX_BUFFERS; i++)
		if (buffers[i] != nil)
			[buffers[i] retain];
	for (unsigned i = 0; i < textureCount && i < RW_MAX_BUFFERS; i++)
		if (textures[i] != nil)
			[textures[i] retain];
	for (unsigned i = 0; i < samplerCount && i < RW_MAX_BUFFERS; i++)
		if (samplers[i] != nil)
			[samplers[i] retain];
	for (unsigned i = 0; i < vertexTextureCount && i < RW_MAX_BUFFERS; i++)
		if (vertexTextures[i] != nil)
			[vertexTextures[i] retain];
	for (unsigned i = 0; i < vertexSamplerCount && i < RW_MAX_BUFFERS; i++)
		if (vertexSamplers[i] != nil)
			[vertexSamplers[i] retain];
}

- (void)dealloc
{
	if (blitA != nil)
		[blitA release];
	if (blitB != nil)
		[blitB release];
	if (pipeline != nil)
		[pipeline release];
	if (render != nil)
		[render release];
	for (unsigned i = 0; i < colorCount && i < 8; i++)
		if (color[i] != nil)
			[color[i] release];
	if (depth != nil)
		[depth release];
	if (depthStencilState != nil)
		[depthStencilState release];
	if (indexBuffer != nil)
		[indexBuffer release];
	for (unsigned i = 0; i < vertexBufferCount && i < RW_MAX_BUFFERS; i++)
		if (vertexBuffers[i] != nil)
			[vertexBuffers[i] release];
	for (unsigned i = 0; i < count && i < RW_MAX_BUFFERS; i++)
		if (buffers[i] != nil)
			[buffers[i] release];
	for (unsigned i = 0; i < textureCount && i < RW_MAX_BUFFERS; i++)
		if (textures[i] != nil)
			[textures[i] release];
	for (unsigned i = 0; i < samplerCount && i < RW_MAX_BUFFERS; i++)
		if (samplers[i] != nil)
			[samplers[i] release];
	for (unsigned i = 0; i < vertexTextureCount && i < RW_MAX_BUFFERS; i++)
		if (vertexTextures[i] != nil)
			[vertexTextures[i] release];
	for (unsigned i = 0; i < vertexSamplerCount && i < RW_MAX_BUFFERS; i++)
		if (vertexSamplers[i] != nil)
			[vertexSamplers[i] release];
	[super dealloc];
}
@end

/*
 * THE SLOT EVERY COMMAND BUFFER TAKES FROM THE QUEUE, AND WHY IT HAS TO BE GIVEN BACK.
 *
 * -[_MTLCommandBuffer initWithQueue:retainedReferences:synchronousDebugMode:] -- the
 * designated initialiser this driver's command buffer calls, because docs/metal.md 10.13
 * says to call the real one -- does this, at 0x181a1ea14 and on:
 *
 *     ldr  x8, [x19, _MTLCommandBuffer._queue]
 *     ldr  x0, [x8, _MTLCommandQueue._commandBufferSemaphore]
 *     mov  x1, #-1                       ; DISPATCH_TIME_FOREVER
 *     bl   dispatch_semaphore_wait
 *
 * and just before it sets _MTLCommandBuffer._needsCommandBufferSemaphoreSignal to 1. The
 * semaphore is made in -[_MTLCommandQueue initWithDevice:descriptor:] (0x181a1d1fc), which
 * reads maxCommandBufferCount off the descriptor (0x181a1d268) and refuses zero; the
 * default for MTLCommandQueueDescriptor is 64. Every ivar name above is the cache's own
 * (`ipsw dyld a2s`: OBJC_IVAR_$__MTLCommandQueue._commandBufferSemaphore,
 * OBJC_IVAR_$__MTLCommandBuffer._needsCommandBufferSemaphoreSignal), not a guess.
 *
 * So each command buffer takes one of 64 slots AND OWES A SIGNAL -- that ivar is Apple's
 * own name for the debt. In Apple's driver something on the completion path pays it. This
 * driver has no completion path at all: it overrides -commit and -waitUntilCompleted and
 * never calls -enqueueCommandBuffer:, -commitCommandBuffer:wake: or any of the rest, so
 * nothing in Metal will ever pay it for us. The 65th -commandBuffer then waits for ever.
 *
 * MEASURED, not reasoned: logs/114823-run.log. A test that made 64 command buffers (one
 * per shader of an 8x8 mosaic) blocked on the 65th inside -[MTLCommandQueue commandBuffer]
 * and stayed blocked for four minutes, with a heartbeat thread proving the process alive.
 * It is not a test bug: an application makes a command buffer per frame, so this driver
 * would hang anything that drew for a couple of seconds.
 *
 * The debt is paid at -commit, and that is a choice with a reason. Metal holds the slot
 * until the buffer completes; here -commit IS the completion -- the recorded work runs
 * inside it and -waitUntilCompleted only fences -- so holding it any longer would throttle
 * an application for a wait this driver does not have. A buffer that is never committed
 * pays at -dealloc instead, which is the case Apple's flag exists for.
 *
 * Both are done through the runtime by ivar NAME, and a name that is not there is said out
 * loud rather than worked around: on an iOS whose Metal keeps this differently, the right
 * answer is to find out, not to run with a queue that silently blocks at 64.
 */
static dispatch_semaphore_t
hakios_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_commandBufferSemaphore")
				   : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no "
			         "_commandBufferSemaphore in this Metal, so the slot every "
			         "command buffer takes cannot be given back and this queue "
			         "will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Where a queue's completion queue lives: Apple's own _MTLCommandQueue._completionQueue,
 * found by NAME for the same reason the semaphore above is -- the base class already has
 * the getter for it, and a second copy in this file would mean a queue built from a
 * descriptor that carried one reading back as nil. A Metal without the ivar is said out
 * loud once and falls back to this driver's own field. */
static Ivar
hakios_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_completionQueue") : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no _completionQueue in this "
			         "Metal, so -setCompletionQueue: keeps the queue in this driver's "
			         "own field instead of the one Apple's getter reads\n");
		}
	}
	return ivar;
}

/* Apple's own "this buffer still owes a signal" flag, cleared when we pay, so that its
 * bookkeeping and ours cannot disagree about a debt that has been settled. */
static void
hakios_clear_semaphore_debt(id commandBuffer)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandBuffer");

		looked = YES;
		ivar = base != Nil ?
		    class_getInstanceVariable(base, "_needsCommandBufferSemaphoreSignal") : NULL;
	}
	if (ivar != NULL) {
		*(unsigned char *)((char *)commandBuffer + ivar_getOffset(ivar)) = 0;
	}
}

@implementation HakiosMetalCommandQueue {
	HakiosMetalDevice *_owner;
	NSUInteger _outstanding;        /* buffers of this queue that still hold a slot */
	NSUInteger _made, _returned;
	/* What <MTLCommandQueueSPI> keeps about a queue and this driver cannot act on: the
	 * two priorities are remembered so that a caller reading back what it set is not
	 * lied to, and -setCompletionQueue: explains the third below. */
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;   /* only used when Apple's own ivar is missing */
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor
{
	/* The initialiser IOGPUMetalCommandQueue itself sends to super (0x1ec16dabc). The
	 * descriptor is not optional: the base validates it at its own line 137 and the first
	 * version of this passed nil and was killed by that assertion. */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	/* Said at birth and once: this number is how many command buffers may exist at a
	 * time before -commandBuffer blocks, and until this driver returned the slot it was
	 * also how many this process could ever make. */
	rw_print("this queue takes %lu command buffers at a time "
	         "(maxCommandBufferCount), and each one waits on the queue's semaphore in "
	         "-[_MTLCommandBuffer initWithQueue:...]; this driver gives the slot back at "
	         "-commit%s\n", (unsigned long)[self maxCommandBufferCount],
	         hakios_queue_semaphore(self) != nil ? "" :
	         ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (id)device { return _owner; }

/* What the queue itself thinks, for a test that wants the number rather than the
 * inference: how many command buffers of this queue still hold one of those slots. */
- (NSUInteger)hakiosOutstandingCommandBuffers { return _outstanding; }
- (NSUInteger)hakiosCommandBuffersMade        { return _made; }

- (void)hakiosTookSlot
{
	_outstanding++;
	_made++;
}

- (void)hakiosReturnedSlot
{
	if (_outstanding > 0) {
		_outstanding--;
	}
	_returned++;
}

- (id)commandBuffer
{
	HakiosMetalCommandBuffer *made = [[HakiosMetalCommandBuffer alloc] initWithHakiosQueue:self];
	return [made autorelease];
}

- (id)commandBufferWithUnretainedReferences
{
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }

/*
 * THE TWO METHODS THE SYSTEM NAMED, AND WHAT THEY REALLY ARE.
 *
 * With metal=1 and launchd running, backboardd and mediaserverd sent this queue
 * -setGPUPriority: 58 times and -setCompletionQueue: 30 times in a hundred seconds, and
 * every one of them killed the daemon that sent it (logs/130132-run.log). Neither is in any
 * public header: both are required members of <MTLCommandQueueSPI>, which is declared in
 * AGXMetalA11.bundle and therefore does not exist in any process on this phone -- so
 * objc_getProtocol cannot be asked what this class owes, and the list was read out of the
 * cache instead (tools/metal/protometh.py, tools/metal/owes.py).
 *
 * -setGPUPriority: (B24@0:8Q16 -- NSUInteger in, BOOL out) is NOT bookkeeping.
 * -[IOGPUMetalCommandQueue setGPUPriority:] (0x1ec174cb8) calls _validateGPUPriority
 * (0x1ec178f74) and then -_setGPUPriority:backgroundPriority: (0x1ec178eec), which packs
 * the foreground and background numbers into a three-word request and hands it to the
 * kernel's own command-queue object (_IOGPUCommandQueueSetPriorityAndBackground); only if
 * the kernel accepts does it write the two ivars that -getGPUPriority reads back. So the
 * number is read by the GPU's scheduler, and the ivar is just a cache of what the scheduler
 * agreed to. The validation is worth copying exactly: anything above 5 is refused and 3 is
 * refused for a foreground queue -- "priority (%d) is not valid for foreground" is the
 * cache's own string -- and it only REPORTS, it does not stop the call, which is why
 * Apple's BOOL is the kernel's answer and not the validator's.
 *
 * This driver has one ring and one priority. Every command buffer goes to the kernel's
 * single msm ring in the order it was committed, and there is no second queue to be ahead
 * of; so there is nothing here to tell, and the honest answer is to remember the number,
 * report it back, and say once that it changes nothing.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		RW_ONCE("GPU priority %lu is outside what Apple's own "
			"_validateGPUPriority allows (0..5, and 3 is the background-only "
			"one); it is remembered as asked, like Apple's own path, which "
			"reports such a value and carries on\n", (unsigned long)priority);
	}
	RW_ONCE("a GPU priority of %lu was asked for; this driver has one ring "
		"and one priority, so the number is remembered and reported back but nothing "
		"schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

/* The offset is a place WITHIN a priority band (Apple's second argument is an unsigned
 * short, S24 in the encoding). With one ring there is no band to be placed in. */
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		RW_ONCE("a GPU priority offset of %u is ignored: this driver has "
			"one ring, so a place inside a priority band means nothing here\n",
			(unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

/* The background priority is the one a queue gets while its process is not frontmost. Same
 * answer, kept separately so that the two reads do not lie about each other. */
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	RW_ONCE("a background GPU priority of %lu was asked for; remembered, "
		"not honoured, for the same reason as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/*
 * -setCompletionQueue: (v24@0:8@16) names the dispatch queue on which this command queue
 * delivers what finishes. -[IOGPUMetalCommandQueue setCompletionQueue:] (0x1ec178e88)
 * releases the queue it held, retains the new one into _MTLCommandQueue._completionQueue --
 * the ivar the base class already has a getter for -- and re-targets the queue's own
 * dispatch source at it (0x1ec1765e8), so that every command buffer's completion handler
 * runs there instead of on whichever thread the kernel's notification arrived on. That is
 * exactly why backboardd sets one: a completion handler that runs on a daemon's render
 * thread is a completion handler that can stall a frame.
 *
 * So this one is SERVED, not declined: the queue is kept, and -[HakiosMetalCommandBuffer
 * commit] delivers the scheduled and completed handlers on it (see the note there -- before
 * this they ran inline, at the moment they were added, which is before the work they are
 * about). It is kept in Apple's ivar rather than in one of ours so that a queue built from
 * a descriptor that already carried a completion queue (there is a
 * -[MTLCommandQueueDescriptorInternal setCompletionQueue:]) reads back as what it is; the
 * retain is balanced by -[_MTLCommandQueue dealloc], the ivar's owner.
 */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = hakios_completion_ivar();
	dispatch_queue_t held = ivar != NULL ?
	    (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

/* What this driver reads when it has something to deliver. Not an override of -completionQueue
 * (the base class's getter reads the same ivar): this is here for the Metal where that ivar
 * is not, so that one missing ivar does not quietly send every handler to the wrong thread. */
- (dispatch_queue_t)hakiosCompletionQueue
{
	Ivar ivar = hakios_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

- (void)dealloc
{
	/* Only the copy this driver keeps itself: the one in Apple's ivar belongs to
	 * -[_MTLCommandQueue dealloc], and releasing it twice would be worse than leaking
	 * one dispatch queue in the Metal where that dealloc does not. */
	[_completionQueue release];
	[super dealloc];
}

@end

/*
 * MTLCommandBufferStatus, AND WHAT A LOG FROM BEFORE THIS CHANGE SAYS.
 *
 * These are Metal's own numbers (MTLCommandBuffer.h): NotEnqueued 0, Enqueued 1, Committed 2,
 * Scheduled 3, Completed 4, Error 5. -[MTLCommandBuffer status] is how real code decides that a
 * buffer is done, so they are not cosmetic.
 *
 * Until 2026-10-21 this file answered 3 for committed, 4 for scheduled and 6 for completed -- and
 * 6 is not a status at all. Under those numbers an application comparing with
 * MTLCommandBufferStatusCompleted (4) saw completion the moment -commit returned, BEFORE the GPU
 * fence of -waitUntilCompleted was paid, and after the fence it saw a number Metal does not
 * define. Error was 5 by coincidence and has not moved.
 *
 * Every boot log under logs/ was written by the old numbering and none of them is going to be
 * regenerated, so those numbers have to be DATED rather than reinterpreted. That is what the
 * banner in -initWithHakiosQueue: below is for: it names the numbering of the log that carries
 * it, and it is printed out of these constants, so the line cannot drift from what -status
 * answers. A log without that line is older than this change, and in it "status 6" is this
 * completion, "status 4" is a buffer that was only submitted, and 2 and 3 do not occur at all.
 * That is the rule tools/air/metalcheck.py reads a log by, and the measurement that makes it
 * safe: over all 141 logs in logs/ the only statuses the test ever printed are 5 (128 times) and
 * 6 (990 times) -- never 4.
 *
 * One file more keys on the old numbers and is NOT part of this change: userland/src/
 * metal_drv_test.m compares [cmd status] with the literal 6 in five places (its lines 1200, 1526,
 * 2041, 2293, 2795) and prints the literal "status 6" in a sixth (2308). Until those move, a boot
 * with this driver has the test calling every completed buffer a failure: the sweep prints
 * "drvtest: drawall <name> status 4" with nothing after it and reads back no pixel, and the single
 * draw returns before its own readback. metalcheck.py names that shape when it sees it.
 */
enum {
	RW_CB_NOT_ENQUEUED = 0,
	RW_CB_ENQUEUED     = 1,
	RW_CB_COMMITTED    = 2,
	RW_CB_SCHEDULED    = 3,
	RW_CB_COMPLETED    = 4,
	RW_CB_ERROR        = 5,
};

@implementation HakiosMetalCommandBuffer {
	HakiosMetalCommandQueue *_queue;
	NSMutableArray *_work;
	NSError *_error;
	NSUInteger _status;
	BOOL _owesSlot;                 /* this buffer holds one of the queue's slots */
	NSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */
	NSMutableArray *_presented;                /* addPresentedHandler:, delivered after the fence */
	NSMutableArray *_presentedDrawables;       /* presentDrawable:, presented after the fence */
	/* (gl1420) MTLEvent: { HakiosMetalEvent, value } pairs; signals applied at completion,
	 * waits met before the work runs. */
	NSMutableArray *_signals, *_waits;
	NSUInteger _protectionOptions;  /* what the window server asked for; see -setProtectionOptions: */
	/* (hakios, async) the bytes setVertexBytes/setFragmentBytes/setBytes bind live here for
	 * this command buffer alone, and go back to the device's arena pool once its fence is paid. */
	id _arena;
	NSUInteger _arenaUsed, _arenaSize;
}

/*
 * The window server sends this to every command buffer it makes, and until it was answered the
 * boot of 22 October 01:51 ended it 78 times with
 *
 *   NSInvalidArgumentException: -[HakiosMetalCommandBuffer setProtectionOptions:]:
 *   unrecognized selector sent to instance
 *
 * -- an uncaught Objective-C exception out of CA::WindowServer::IOMFBServer::thread_body, which
 * is terminate() and not a refusal we could read.
 *
 * It was missed by owes.py for a reason worth keeping: that tool counts what the PROTOCOLS
 * require, and this pair is declared on a CLASS -- IOGPUMetalCommandBuffer, whose own
 * _protectionOptions ivar it is. Our command buffer descends from _MTLCommandBuffer and not
 * from IOGPU's, so nothing in the chain answers it and nothing in the protocol lists says it is
 * missing. Every selector Apple's own counterpart class declares is a selector a caller may
 * send, and the protocols are only part of that list.
 *
 * The value is kept and not honoured. Protected content means memory the GPU can read and the
 * processor cannot, which this port has nothing to provide: a buffer of ours is ordinary memory
 * on both sides. So a non-zero request says so once rather than being refused -- the window
 * server asks for it on buffers that carry no protected content at all, and refusing would stop
 * a composite that is in no danger.
 */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		RW_ONCE("a command buffer was asked for protection options %lu, and this "
			"driver has no protected memory to give: the request is kept and not honoured, "
			"because nothing it would protect is protected here either\n",
			(unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions
{
	return _protectionOptions;
}

- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue
{
	/* what IOGPUMetalCommandBuffer sends to super, retained references and no debug mode.
	 * THIS CALL BLOCKS when the queue's semaphore is empty -- see the long note above
	 * HakiosMetalCommandQueue -- so by the time it returns, a slot is held and owed. */
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_work = [[NSMutableArray alloc] init];
	/* The numbering this log is written in, said once per process and printed out of the
	 * constants that answer -status: a log that does NOT carry this line was written before
	 * the numbers became Metal's, and says committed 3, scheduled 4, completed 6 (see the
	 * note above this class). */
	RW_ONCE("MTLCommandBufferStatus: committed %u, scheduled %u, completed %u, "
		"error %u -- Metal's own numbers; a log without this line was written by the old "
		"ones (committed 3, scheduled 4, completed 6)\n",
		(unsigned)RW_CB_COMMITTED, (unsigned)RW_CB_SCHEDULED,
		(unsigned)RW_CB_COMPLETED, (unsigned)RW_CB_ERROR);
	_status = RW_CB_ENQUEUED;   /* nothing is pending yet */
	_owesSlot = YES;
	[queue hakiosTookSlot];
	return self;
}

/*
 * Give the queue's slot back, exactly once. Called at the end of -commit, where this
 * driver's work is already done, and at -dealloc for a buffer that was never committed --
 * which is the case Apple's _needsCommandBufferSemaphoreSignal exists for and the one that
 * would otherwise lose a slot for the life of the process.
 */
- (void)hakiosReturnSlot
{
	dispatch_semaphore_t semaphore;

	if (!_owesSlot) {
		return;
	}
	_owesSlot = NO;
	hakios_clear_semaphore_debt(self);
	[_queue hakiosReturnedSlot];
	semaphore = hakios_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	[self hakiosReturnSlot];
	[_work release];
	[_arena release];
	[_error release];
	[_scheduled release];
	[_completed release];
	[_presented release];
	[_presentedDrawables release];
	[_signals release];
	[_waits release];
	[_queue release];
	[super dealloc];
}

- (id)device       { return [_queue device]; }
- (id)commandQueue { return _queue; }
- (NSUInteger)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return YES; }

- (id)computeCommandEncoder
{
	return [[[HakiosMetalComputeEncoder alloc] initWithHakiosCommandBuffer:self]
		   autorelease];
}

- (id)renderCommandEncoderWithDescriptor:(id)descriptor
{
	id enc;

	if (descriptor == nil) {
		rw_print("a render pass needs a descriptor\n");
		return nil;
	}
	enc = [[[HakiosMetalRenderEncoder alloc] initWithHakiosCommandBuffer:self
								    descriptor:descriptor]
		   autorelease];
	return enc;
}

- (id)parallelRenderCommandEncoderWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return nil;   /* one encoder at a time here; a parallel pass needs the split */
}

/* The rest of what MTLCommandBuffer requires of a driver. Each declines rather than being
 * absent, for the reason the device's own 44 were answered: a missing selector aborts the
 * caller, and these are the four that were still missing. */
- (id)blitCommandEncoder
{
	/* (gl1191) CoreAnimation encodes copies into a blit encoder during its backdrop
	 * transitions (the "Unable to start blit command encoder" lines in the log were
	 * this method returning nil and dropping every copy).  The encoder below executes
	 * the copies through the library's texture/buffer CPU mappings in order. */
	return [[[HakiosMetalBlitCommandEncoder alloc] initWithHakiosCommandBuffer:self] autorelease];
}
- (id)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder { return nil; }
- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[HakiosMetalEvent class]]) {
		RW_ONCE("refused: a signal of a %s, not an event of this device; ignored\n",
		        event != nil ? class_getName(object_getClass(event)) : "nil");
		return;
	}
	if (_signals == nil)
		_signals = [[NSMutableArray alloc] init];
	[_signals addObject:@[ event, @(value) ]];
}
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[HakiosMetalEvent class]]) {
		RW_ONCE("refused: a wait for a %s, not an event of this device; ignored\n",
		        event != nil ? class_getName(object_getClass(event)) : "nil");
		return;
	}
	if (_waits == nil)
		_waits = [[NSMutableArray alloc] init];
	[_waits addObject:@[ event, @(value) ]];
}

- (id)computeCommandEncoderWithDispatchType:(NSUInteger)type
{
	(void)type;   /* serial and concurrent dispatch are the same here: one queue, in order */
	return [self computeCommandEncoder];
}

- (void)recordWork:(HakiosMetalWork *)work
{
	[work keepObjects];
	[_work addObject:work];
}

- (void)enqueue { }

/* Metal's own rule, kept: the recorded dispatches run here and not when they were encoded. */
- (void)commit
{
	char why[512] = { 0 };
	HakiosMetalDevice *dev = (HakiosMetalDevice *) [_queue device];
	HakiosMetalCommandBuffer *finished = nil;
	BOOL deferred = NO;
	uint64_t gl_p_t0 = perf_now_ns();
	uint64_t gl_p_prev = perf_commit_begin(gl_p_t0);
	unsigned gl_p_works = (unsigned) [_work count];
	uint64_t gl_p_st[PERF_ST_N] = { 0 };
	uint64_t gl_p_s0;
	/* (gl1299 diagnostic) run stage split by work kind, and the slowest single work of the frame */
	uint64_t gl_p_wk_ns[PERF_WORK_N] = { 0 };
	uint32_t gl_p_wk_n[PERF_WORK_N] = { 0 };
	uint64_t gl_p_slow_ns = 0;
	unsigned gl_p_slow_kind = PERF_WORK_DRAW;
	char gl_p_slow_info[96] = "-";
#define PERF_RUN_WORK(kind_, capture_) do { \
	uint64_t _wn = perf_now_ns() - gl_p_w0; \
	gl_p_st[PERF_ST_RUN] += _wn; \
	gl_p_wk_ns[(kind_)] += _wn; \
	gl_p_wk_n[(kind_)]++; \
	if (_wn > gl_p_slow_ns) { \
		gl_p_slow_ns = _wn; \
		gl_p_slow_kind = (kind_); \
		capture_; \
	} \
} while (0)

	_status = RW_CB_COMMITTED;
	/* (gl1420) MTLEvent: a wait holds this buffer back until the event reaches the value.
	 * WebKit's ANGLE waits for an earlier frame's signal, which a synchronous commit has
	 * already applied; a deferred (async) frame's completion thread signals independently. */
	for (NSArray *w in _waits) {
		[(HakiosMetalEvent *) [w objectAtIndex:0] hakiosWaitFor:[[w objectAtIndex:1] unsignedLongLongValue]];
	}
	rw_trace("commit: begin, %lu work", (unsigned long) [_work count]);
	/* (gl1316) a new commit: each of its Metal buffers is cleaned out to memory once, the first
	 * time a draw of this commit reads it, instead of at every one of the fifty-odd panfrost job
	 * submissions a frame makes (air_metal.h rwa_frame_begin). */
	if (mesa.frame_begin != NULL)
		mesa.frame_begin([dev mesaDevice]);
	/* (hakios, metal drill) WHAT THIS FRAME INHERITS: each distinct display target, read before any draw of
	 * this command buffer runs. A frame that inherits its own last picture is what CoreAnimation's partial
	 * updates are built on. */
	if (mesa.texture_read != NULL && RWA_ENV("RWA_DUMP")) {
		static struct timespec last_in;
		struct timespec now_in;

		clock_gettime(CLOCK_MONOTONIC, &now_in);
		if (last_in.tv_sec == 0 || now_in.tv_sec - last_in.tv_sec >= 2) {
			unsigned seen[4] = { 0 }, count = 0, checked = 0;

			last_in = now_in;
			for (HakiosMetalWork *w in _work) {
				id c0 = w->render != nil && w->colorCount > 0 ? w->color[0] : nil;
				unsigned sid;
				bool dup = false;

				if (c0 == nil || ![c0 isKindOfClass:[HakiosMetalTexture class]])
					continue;
				sid = [(HakiosMetalTexture *) c0 hakiosSurfaceID];
				for (unsigned k = 0; k < count; k++)
					if (seen[k] == sid)
						dup = true;
				if (dup || count >= 4 || [c0 width] < 1000 || [c0 pixelFormat] != 80)
					continue;
				seen[count++] = sid;
			}
			for (unsigned k = 0; k < count; k++) {
				id tex = nil;

				for (HakiosMetalWork *w in _work) {
					id c0 = w->render != nil && w->colorCount > 0 ? w->color[0] : nil;

					if (c0 != nil && [c0 isKindOfClass:[HakiosMetalTexture class]] &&
					    [(HakiosMetalTexture *) c0 hakiosSurfaceID] == seen[k]) {
						tex = c0;
						break;
					}
				}
				if (tex == nil)
					continue;
				{
					unsigned tw = (unsigned) [tex width], th = (unsigned) [tex height];
					unsigned char *px = malloc((size_t) tw * th * 4);
					char iwhy[128] = { 0 };

					if (px != NULL) {
						if (mesa.texture_read([(HakiosMetalTexture *) tex mesaTexture], 0, 0,
								      (unsigned[3]){ 0, 0, 0 }, (unsigned[3]){ tw, th, 1 },
								      px, 0, iwhy, sizeof(iwhy)) == 0) {
							unsigned long long sr = 0, sg = 0, sb = 0, white = 0;
							unsigned long n = (unsigned long) tw * th;

							for (unsigned long i = 0; i + 4 <= n * 4; i += 4) {
								sb += px[i];
								sg += px[i + 1];
								sr += px[i + 2];
								if ((px[i] + px[i + 1] + px[i + 2]) / 3 > 230)
									white++;
							}
							rw_print("inherit: surface %u %ux%u enters with mean rgb %llu %llu %llu, "
							         "%llu near-white\n", seen[k], tw, th, sr / n, sg / n, sb / n,
							         white);
							checked++;
						}
						free(px);
					}
				}
			}
		}
	}
	NSMutableArray *run = _work;

	/* (hakios, metal drill) RWA_UI_LAST: the draws that sample a UI-sized texture last, everything else
	 * first, with each group keeping its own order. A measurement of whether the UI is drawn under a
	 * full-screen layer, not a behaviour: the boot line asks for it. */
	if (RWA_ENV("RWA_UI_LAST")) {
		run = [NSMutableArray arrayWithCapacity:[_work count]];
		for (HakiosMetalWork *w in _work) {
			bool ui = false;

			for (unsigned i = 0; i < w->textureCount; i++) {
				id tex = w->textures[i];

				if (tex != nil && [tex width] >= 16 && [tex width] <= 900 &&
				    [tex height] >= 16 && [tex height] <= 900)
					ui = true;
			}
			if (!ui)
				[run addObject:w];
		}
		for (HakiosMetalWork *w in _work) {
			bool ui = false;

			for (unsigned i = 0; i < w->textureCount; i++) {
				id tex = w->textures[i];

				if (tex != nil && [tex width] >= 16 && [tex width] <= 900 &&
				    [tex height] >= 16 && [tex height] <= 900)
					ui = true;
			}
			if (ui)
				[run addObject:w];
		}
	}
	for (HakiosMetalWork *work in run) {
		uint64_t gl_p_w0 = perf_now_ns();

		if (work->isClearOnly) {
			rw_trace("commit: clear-only work");
			if (![self runClearWork:work])
				goto done;
			continue;
		}
		if (work->isResolve) {
			[self runResolveWork:work];
			PERF_RUN_WORK(PERF_WORK_RESOLVE,
			    snprintf(gl_p_slow_info, sizeof(gl_p_slow_info), "resolve"));
			continue;
		}
		if (work->isBlit) {
			rw_trace("commit: blit work");
			[self runBlitWork:work];
			PERF_RUN_WORK(PERF_WORK_BLIT,
			    (work->blitOp == RWA_BLIT_TEX_TEX &&
			     work->blitA != nil && [work->blitA isKindOfClass:[HakiosMetalTexture class]] &&
			     work->blitB != nil && [work->blitB isKindOfClass:[HakiosMetalTexture class]]) ?
			        snprintf(gl_p_slow_info, sizeof(gl_p_slow_info),
			            "blit op=%u %ux%u fmt=%lu/%lu surf=%u/%u same=%d",
			            work->blitOp, (unsigned) work->blitSize.width,
			            (unsigned) work->blitSize.height,
			            (unsigned long) [(HakiosMetalTexture *) work->blitA pixelFormat],
			            (unsigned long) [(HakiosMetalTexture *) work->blitB pixelFormat],
			            [(HakiosMetalTexture *) work->blitA hakiosSurfaceID],
			            [(HakiosMetalTexture *) work->blitB hakiosSurfaceID],
			            work->blitA == work->blitB ? 1 : 0) :
			        snprintf(gl_p_slow_info, sizeof(gl_p_slow_info), "blit op=%u", work->blitOp));
			continue;
		}
		if (work->render != nil) {
			rw_trace("commit: draw work");
			if (![self runDraw:work why:why size:sizeof(why)]) {
				PERF_RUN_WORK(PERF_WORK_DRAW,
				    snprintf(gl_p_slow_info, sizeof(gl_p_slow_info), "draw failed prim=%u v=%u tex=%u",
				        work->primitive, work->vertexCount, work->textureCount));
				goto done;
			}
			/* (gl1191) a draw into an emulated render-target IOSurface
			 * leaves its pixels in the private 64-row copy until commit */
			for (unsigned ci = 0; ci < work->colorCount; ci++) {
				id ct = work->color[ci];

				if (ct != nil && [ct isKindOfClass:[HakiosMetalTexture class]])
					[(HakiosMetalTexture *) ct hakiosMarkSurfaceDirty];
			}
			PERF_RUN_WORK(PERF_WORK_DRAW,
			    snprintf(gl_p_slow_info, sizeof(gl_p_slow_info),
			        "draw %ux%u prim=%u v=%u idx=%u tex=%u",
			        (work->colorCount > 0 && work->color[0] != nil &&
			         [work->color[0] respondsToSelector:@selector(width)]) ?
			            (unsigned) [work->color[0] width] : 0,
			        (work->colorCount > 0 && work->color[0] != nil &&
			         [work->color[0] respondsToSelector:@selector(height)]) ?
			            (unsigned) [work->color[0] height] : 0,
			        work->primitive, work->vertexCount,
			        work->indexBuffer != nil ? work->vertexCount : 0,
			        work->textureCount));
			rw_trace("commit: draw work done");
			continue;
		}
		struct rwa_buffer *buffers[RW_MAX_BUFFERS] = { NULL };
		struct rwa_texture *textures[RW_MAX_BUFFERS] = { NULL };
		struct rwa_sampler *samplers[RW_MAX_BUFFERS] = { NULL };
		/* Metal's one [[buffer(n)]] table, passed BOTH ways: `buffers` is what is
		 * bound at each index, `table` is the same thing with Metal's own offset
		 * beside it, and the library takes from each side what that side owns -- an
		 * argument buffer's encoding offset and a buffer argument's own offset come
		 * from the table, and which an index is nobody but the shader knows. */
		struct rwa_buffer_bind table[RW_MAX_BUFFERS] = { { NULL, 0 } };

		for (unsigned i = 0; i < work->count; i++) {
			[work->buffers[i] hakiosSyncExternalBytes];
			buffers[i] = [work->buffers[i] mesaBuffer];
			table[i].buffer = buffers[i];
			table[i].offset = work->bufferOffsets[i];
			if (buffers[i] == NULL && work->buffers[i] != nil) {
				rw_print("buffer %u of this dispatch did not come "
				         "from the compiler library, so it cannot be bound\n", i);
			}
		}
		for (unsigned i = 0; i < work->textureCount; i++) {
			[work->textures[i] hakiosRefreshYUVIfNeeded];
			textures[i] = [work->textures[i] mesaTexture];
		}
		for (unsigned i = 0; i < work->samplerCount; i++) {
			samplers[i] = [work->samplers[i] mesaSampler];
		}
		struct rwa_bindings bindings = {
			.buffers = buffers, .buffer_count = work->count,
			.textures = textures, .texture_count = work->textureCount,
			.samplers = samplers, .sampler_count = work->samplerCount,
		};

		/* rwa_dispatch_buffers when the library has it, which is the same call with
		 * Metal's offsets passed as well; a library too old to have it is used
		 * through rwa_dispatch, and then a kernel with a set is refused by name
		 * there and every offset is read as zero -- which is what an older library
		 * did with one in any case, out loud. */
		int rc = mesa.dispatch_buffers != NULL
			    ? mesa.dispatch_buffers([work->pipeline compute], &bindings,
						    table, work->count, work->groups,
						    work->size, why, sizeof(why))
			    : mesa.dispatch([work->pipeline compute], &bindings, work->groups,
					    work->size, why, sizeof(why));
		if (rc != 0) {
			rw_print("the dispatch failed: %s\n", why);
			_error = [[NSError errorWithDomain:@"HakiosMetal" code:2
						  userInfo:@{ NSLocalizedDescriptionKey:
							      [NSString stringWithUTF8String:why] }]
				     retain];
			_status = RW_CB_ERROR;
			PERF_RUN_WORK(PERF_WORK_COMP,
			    snprintf(gl_p_slow_info, sizeof(gl_p_slow_info),
			        "comp failed groups=%ux%ux%u nbuf=%u ntex=%u",
			        work->groups[0], work->groups[1], work->groups[2],
			        work->count, work->textureCount));
			goto done;
		}
		/* (gl1401) Mark writable _surfaceCopy targets dirty after compute dispatch. */
		for (unsigned i = 0; i < work->textureCount; i++) {
			id tObj = work->textures[i];

			if (tObj != nil && [tObj isKindOfClass:[HakiosMetalTexture class]]) {
				NSUInteger u = [(HakiosMetalTexture *)tObj usage];

				if ((u & 0x2) != 0 || u == 0)
					[(HakiosMetalTexture *)tObj hakiosMarkSurfaceDirty];
			}
		}
		PERF_RUN_WORK(PERF_WORK_COMP,
		    snprintf(gl_p_slow_info, sizeof(gl_p_slow_info),
		        "comp groups=%ux%ux%u nbuf=%u ntex=%u",
		        work->groups[0], work->groups[1], work->groups[2],
		        work->count, work->textureCount));
	}
	/* (gl1191) flush the private copies of CA's offscreen render-target IOSurfaces
	 * back into their IOSurface memory before this frame is handed to the display
	 * (and before a later command buffer imports that surface again). */
	gl_p_s0 = perf_now_ns();
	rwa_surface_copies_sync_all();
	gl_p_st[PERF_ST_SYNC] += perf_now_ns() - gl_p_s0;
	/* (hakios) ONE SUBMIT FOR THE FRAME. The library submits what it has batched and returns; the draws of
	 * this command buffer have all been recorded by now, so one submit here is what the display needs
	 * before it scans the surface out. It used to submit and wait after every draw, which cost a round trip
	 * per draw and made this slower than the CPU renderer.
	 */
	BOOL use_async = [dev hakiosAsync] && mesa.submit != NULL && mesa.fence_wait != NULL;
	if (use_async && _presentedDrawables != nil && [_presentedDrawables count] > 0) {
		const char *prog = getprogname();

		/* (gl1269) gl1228 serialised every non-backboardd process's present to
		 * keep a GL+Metal app (a shared BGRA IOSurface rendered by OpenGL ES and
		 * sampled by Metal) from interleaving GPU submissions.  MobileSlideShow
		 * and Maps are pure Metal and were paying the whole CPU/GPU serialisation
		 * for nothing: let those two keep the asynchronous path (one frame in
		 * flight) while every other process keeps gl1228's synchronous finish. */
		if (prog == NULL ||
		    (strcmp(prog, "backboardd") != 0 &&
		     strcmp(prog, "MobileSlideShow") != 0 &&
		     strcmp(prog, "Maps") != 0))
			use_async = NO;
	}
	if (use_async && ![dev hakiosEnsureFenceThread]) {
		/* No completion thread (pthread_create failed): finish this frame the
		 * synchronous way below instead of failing in commit. */
		use_async = NO;
	}
	if (use_async) {
		/* (hakios, async) One frame in flight. While this frame was encoded, the
		 * previous frame's GPU work ran and the device's completion thread waited for its
		 * fence, then delivered its handlers as soon as the GPU was done. Wait only until
		 * that previous frame has left the completion thread, then hand this one to the
		 * GPU without waiting for it; the completion thread waits for it next. */
		[dev hakiosLockAsyncSubmit];
		finished = (HakiosMetalCommandBuffer *) [dev hakiosCurrentFenceCB];
		gl_p_s0 = perf_now_ns();
		[dev hakiosWaitFenceIdle];
		gl_p_st[PERF_ST_WAIT] += perf_now_ns() - gl_p_s0;
		if (finished != nil && (NSUInteger) [finished status] == RW_CB_ERROR) {
			[self failWith:"the GPU did not finish the previous frame"];
			[dev hakiosUnlockAsyncSubmit];
			goto done;
		}
		gl_p_s0 = perf_now_ns();
		if (mesa.submit([[_queue device] mesaDevice], why, sizeof(why)) != 0) {
			gl_p_st[PERF_ST_SUBMIT] += perf_now_ns() - gl_p_s0;
			[self failWith:why[0] != '\0' ? why : "the GPU submit failed"];
			[dev hakiosUnlockAsyncSubmit];
			goto done;
		}
		gl_p_st[PERF_ST_SUBMIT] += perf_now_ns() - gl_p_s0;
		_status = RW_CB_SCHEDULED;
		if (![dev hakiosStartFenceFor:self]) {
			/* The fence could not be queued (the device is stopping): finish this
			 * frame here rather than failing CoreAnimation's command buffer. */
			if (mesa.finish != NULL) {
				gl_p_s0 = perf_now_ns();
				mesa.finish([[_queue device] mesaDevice], why, sizeof(why));
				gl_p_st[PERF_ST_FINISH] += perf_now_ns() - gl_p_s0;
			}
			[dev hakiosUnlockAsyncSubmit];
			if (mesa.finish == NULL) {
				[self failWith:"the completion thread could not be started"];
				goto done;
			}
			_status = RW_CB_COMPLETED;
			goto done;
		}
		deferred = YES;
		[dev hakiosUnlockAsyncSubmit];
	} else if (mesa.finish != NULL) {
		int finish_rc;

		gl_p_s0 = perf_now_ns();
		[dev hakiosWaitFenceIdle];
		gl_p_st[PERF_ST_WAIT] += perf_now_ns() - gl_p_s0;
		rw_trace("commit: finish begin");
		gl_p_s0 = perf_now_ns();
		finish_rc = mesa.finish([[_queue device] mesaDevice], why, sizeof(why));
		gl_p_st[PERF_ST_FINISH] += perf_now_ns() - gl_p_s0;
		if (finish_rc != 0)
			rw_print("commit: mesa.finish failed: %s\n", why[0] != '\0' ? why : "(no reason)");
		rw_trace("commit: finish done");
		/* (gl1269) the fence was just paid for, so a queued GPU copy-back has landed */
		__atomic_store_n(&rwa_surface_gpu_pending, 0, __ATOMIC_RELEASE);
	}
	/* (hakios, metal drill) THE FINISHED FRAME. Every readback before this one happened inside an
	 * arbitrary draw, and CoreAnimation draws the wallpaper first: the target at that moment holds the
	 * wallpaper and nothing above it. Every draw of this command buffer has run by now, so the last render
	 * target on a DISPLAY surface (one with an IOSurface id) is the frame the screen is about to show. */
	if (RWA_ENV("RWA_DUMP")) {
		HakiosMetalWork *last = nil;
		unsigned last_sid = 0;
		const char *last_label = "(none)";

		for (HakiosMetalWork *w in _work) {
			id c0 = w->render != nil && w->colorCount > 0 ? w->color[0] : nil;

			if (c0 != nil && [c0 isKindOfClass:[HakiosMetalTexture class]] &&
			    [(HakiosMetalTexture *) c0 hakiosSurfaceID] != 0) {
				last = w;
				last_sid = [(HakiosMetalTexture *) c0 hakiosSurfaceID];
				last_label = [w->render labelString];
			}
		}
		if (last != nil && mesa.texture_read != NULL) {
			id tex = last->color[0];
			unsigned tw = (unsigned) [tex width], th = (unsigned) [tex height];

			if (tw >= 1000 && th >= 1000 && [tex pixelFormat] != 80) {
				static unsigned told_fmt;

				if (told_fmt < 3) {
					told_fmt++;
					rw_print("frame: the last draw's target is format %lu and this readback "
					         "reads BGRA8 (format 80) only\n", (unsigned long) [tex pixelFormat]);
				}
			}
			if (tw >= 1000 && th >= 1000 && [tex pixelFormat] == 80) {
				static struct timespec last_frame;
				struct timespec nowf;

				clock_gettime(CLOCK_MONOTONIC, &nowf);
				if (last_frame.tv_sec == 0 || nowf.tv_sec - last_frame.tv_sec >= 2) {
					size_t bytes = (size_t) tw * th * 4;
					unsigned char *pixels = malloc(bytes);
					char fwhy[128] = { 0 };

					last_frame = nowf;
					if (pixels != NULL &&
					    mesa.texture_read([(HakiosMetalTexture *) tex mesaTexture], 0, 0,
							      (unsigned[3]){ 0, 0, 0 }, (unsigned[3]){ tw, th, 1 },
							      pixels, 0, fwhy, sizeof(fwhy)) == 0) {
						enum { fc = 16, fr = 32 };
						static const char shades[] = " .:-=+*#%@";
						unsigned long white = 0, brightest = 0, bx = 0, by = 0;
						unsigned long sumr = 0, sumg = 0, sumb = 0;
						char line[fc + 1];

						for (unsigned y = 0; y < th; y++) {
							const unsigned char *row = pixels + (size_t) y * tw * 4;

							for (unsigned x = 0; x < tw; x++) {
								const unsigned char *q = row + (size_t) x * 4;
								unsigned lum = (q[0] + q[1] + q[2]) / 3;

								sumb += q[0];
								sumg += q[1];
								sumr += q[2];
								if (lum > 230)
									white++;
								if (lum > brightest) {
									brightest = lum;
									bx = x;
									by = y;
								}
							}
						}
						/* (hakios, metal drill) the icon's own region, out of EVERY display surface this
						 * command buffer touched: 440..690 x 990..1280 is where the 194x237 layer is drawn. */
						if (tw == 1125 && th == 2376) {
							unsigned seen[4] = { 0 }, count = 0;

							for (HakiosMetalWork *w2 in _work) {
								id c2 = w2->render != nil && w2->colorCount > 0 ? w2->color[0] : nil;
								bool dup = false;

								if (c2 == nil || ![c2 isKindOfClass:[HakiosMetalTexture class]] ||
								    [c2 width] != 1125 || [c2 pixelFormat] != 80)
									continue;
								for (unsigned k = 0; k < count; k++)
									if (seen[k] == [(HakiosMetalTexture *) c2 hakiosSurfaceID])
										dup = true;
								if (!dup && count < 4)
									seen[count++] = [(HakiosMetalTexture *) c2 hakiosSurfaceID];
							}
							for (unsigned k = 0; k < count; k++) {
								unsigned bw = 250, bh = 290;
								unsigned char *box = malloc((size_t) bw * bh * 4);
								char bwhy2[128] = { 0 };

								for (HakiosMetalWork *w2 in _work) {
									id c2 = w2->render != nil && w2->colorCount > 0 ? w2->color[0] : nil;

									if (c2 == nil || ![c2 isKindOfClass:[HakiosMetalTexture class]] ||
									    [(HakiosMetalTexture *) c2 hakiosSurfaceID] != seen[k])
										continue;
									if (box != NULL && mesa.texture_read(
										[(HakiosMetalTexture *) c2 mesaTexture], 0, 0,
										(unsigned[3]){ 440, 990, 0 }, (unsigned[3]){ bw, bh, 1 },
										box, 0, bwhy2, sizeof(bwhy2)) == 0) {
										unsigned long long br = 0, bg2 = 0, bb = 0;
										unsigned long n = (unsigned long) bw * bh;

										for (unsigned long i = 0; i + 4 <= n * 4; i += 4) {
											bb += box[i];
											bg2 += box[i + 1];
											br += box[i + 2];
										}
										rw_print("frame: surface %u icon box at the end: mean rgb %llu %llu "
										         "%llu\n", seen[k], br / n, bg2 / n, bb / n);
									}
									break;
								}
								free(box);
							}
						}
						rw_print("frame: surface %u, %ux%u, last draw %s, %lu near-white, "
						         "brightest %lu at (%lu,%lu), mean rgb %lu %lu %lu "
						         "(map: space dark, . grey, r g b a channel, # bright):\n", last_sid,
						         tw, th, last_label, white, brightest, bx, by,
						         sumr / ((unsigned long) tw * th), sumg / ((unsigned long) tw * th),
						         sumb / ((unsigned long) tw * th));
						for (unsigned cy = 0; cy < fr; cy++) {
							unsigned sy0 = (unsigned) ((unsigned long long) cy * th / fr);
							unsigned sy1 = (unsigned) ((unsigned long long) (cy + 1) * th / fr);

							for (unsigned cx = 0; cx < fc; cx++) {
								unsigned sx0 = (unsigned) ((unsigned long long) cx * tw / fc);
								unsigned sx1 = (unsigned) ((unsigned long long) (cx + 1) * tw / fc);
								unsigned long long br = 0, bg = 0, bb = 0;
								unsigned long n = 0;
								unsigned rr, gg, blo, lum, hi, lo;

								for (unsigned sy = sy0; sy < sy1; sy += 4) {
									const unsigned char *row = pixels + (size_t) sy * tw * 4;

									for (unsigned sx = sx0; sx < sx1; sx += 4) {
										const unsigned char *q = row + (size_t) sx * 4;

										bb += q[0];
										bg += q[1];
										br += q[2];
										n++;
									}
								}
								if (n == 0)
									n = 1;
								rr = (unsigned) (br / n);
								gg = (unsigned) (bg / n);
								blo = (unsigned) (bb / n);
								lum = (rr + gg + blo) / 3;
								hi = rr > gg ? (rr > blo ? rr : blo) : (gg > blo ? gg : blo);
								lo = rr < gg ? (rr < blo ? rr : blo) : (gg < blo ? gg : blo);
								if (lum < 24)
									line[cx] = ' ';
								else if (lum > 205 && hi - lo < 40)
									line[cx] = '#';
								else if (hi - lo < 24)
									line[cx] = '.';
								else if (hi == blo)
									line[cx] = 'b';
								else if (hi == rr)
									line[cx] = 'r';
								else
									line[cx] = 'g';
							}
							line[fc] = 0;
							rw_print("frame: |%s|\n", line);
						}
					} else {
						rw_print("frame: readback refused: %s\n", fwhy);
					}
					free(pixels);
				}
			}
		}
	}
	_status = RW_CB_SCHEDULED;   /* submitted; the fence below is what makes it completed */
done:
	rw_trace("commit: done");
	/* The queue's slot goes back here and on every way out of this method, a failed draw
	 * included: a buffer that errored is as finished as one that drew, and a slot kept
	 * because of an error would turn one bad draw into a queue that blocks for ever. */
	[self hakiosReturnSlot];
	rw_trace("commit: slot returned");
	/* (hakios, async) the previous frame is complete; its handlers may make the next
	 * command buffer, which is safe now: its own arena was returned and the slot given back. */
	if (finished != nil) {
		/* idempotent: the completion thread already paid the fence, cleaned the work and
		 * delivered the handlers when there is a completion queue; this delivers the ones
		 * kept for an application's own thread */
		[finished hakiosFinishWithOK:YES why:""];
		[finished release];
	}
	/* and only then this frame's handlers, so that a handler which makes the next command
	 * buffer is not waiting for a slot this one still holds */
	if (deferred) {
		[self hakiosDeliverScheduledOnly];
	} else {
		[self hakiosDeliverHandlers];
	}
	rw_trace("commit: handlers delivered");
	perf_commit_end(gl_p_t0, gl_p_prev, gl_p_works, gl_p_st,
	    gl_p_wk_ns, gl_p_wk_n, gl_p_slow_ns, gl_p_slow_kind, gl_p_slow_info);
	rw_boot_signal_wallpaper_once();
#undef PERF_RUN_WORK
}

/* (gl1419) Run one recorded clear-only render pass at commit. */
- (BOOL)runClearWork:(HakiosMetalWork *)work
{
	char why[256] = { 0 };
	struct rwa_texture *colors[8];
	unsigned colorCount = work->colorCount < 8 ? work->colorCount : 8;
	float clearColor[4];
	float clearDepth = work->clearDepth;
	unsigned clearStencil = work->clearStencil;
	HakiosMetalDevice *dev = (HakiosMetalDevice *) [_queue device];
	struct rwa_device *mdev = dev != nil ? [dev mesaDevice] : NULL;
	struct rwa_texture_view_info color_views[8];
	struct rwa_texture_view_info depth_view;
	int rc;

	if (mesa.render_clear == NULL && mesa.render_clear_views == NULL) {
		RW_ONCE("this compiler library has no rwa_render_clear, so a clear-only "
			"pass cannot be cleared\n");
		return YES;
	}
	if (mdev == NULL) {
		snprintf(why, sizeof(why), "a clear with no compiler device");
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < colorCount; i++) {
		id ct = work->color[i];

		colors[i] = ct != nil ? [ct mesaTexture] : NULL;
	}
	memset(&depth_view, 0, sizeof(depth_view));
	for (unsigned i = 0; i < colorCount && i < 8; i++) {
		id ct = work->color[i];

		memset(&color_views[i], 0, sizeof(color_views[i]));
		if (ct != nil && [ct isKindOfClass:[HakiosMetalTexture class]])
			[(HakiosMetalTexture *) ct hakiosViewInfo:&color_views[i]];
	}
	if (work->depth != nil && [work->depth isKindOfClass:[HakiosMetalTexture class]])
		[(HakiosMetalTexture *) work->depth hakiosViewInfo:&depth_view];
	for (unsigned j = 0; j < 4; j++)
		clearColor[j] = work->clearColor[j];
	if (mesa.render_clear_views != NULL)
		rc = mesa.render_clear_views(mdev, colors, color_views, colorCount,
					     work->clears ? clearColor : NULL,
					     work->depth != nil ? [work->depth mesaTexture] : NULL,
					     &depth_view,
					     work->clearsDepth ? &clearDepth : NULL,
					     work->clearsStencil ? &clearStencil : NULL,
					     why, sizeof(why));
	else
		rc = mesa.render_clear(mdev, colors, colorCount,
				       work->clears ? clearColor : NULL,
				       work->depth != nil ? [work->depth mesaTexture] : NULL,
				       work->clearsDepth ? &clearDepth : NULL,
				       work->clearsStencil ? &clearStencil : NULL,
				       why, sizeof(why));
	if (rc != 0) {
		[self failWith:why[0] != '\0' ? why : "the clear-only pass was refused"];
		return NO;
	}
	for (unsigned ci = 0; ci < colorCount; ci++) {
		id ct = work->color[ci];

		if (ct != nil && [ct isKindOfClass:[HakiosMetalTexture class]])
			[(HakiosMetalTexture *) ct hakiosMarkSurfaceDirty];
	}
	return YES;
}

/* (gl1263) run one recorded MSAA resolve at commit, in order AFTER the draws of its pass. */
- (void)runResolveWork:(HakiosMetalWork *)w
{
	HakiosMetalTexture *dst = (HakiosMetalTexture *) w->blitA;
	HakiosMetalTexture *src = (HakiosMetalTexture *) w->blitB;
	char why[256] = { 0 };

	if (dst == nil || src == nil ||
	    ![dst isKindOfClass:[HakiosMetalTexture class]] ||
	    ![src isKindOfClass:[HakiosMetalTexture class]]) {
		rw_print("a recorded resolve had a source or destination that is not a "
		         "texture of this driver\n");
		return;
	}
	if (mesa.texture_resolve == NULL) {
		RW_ONCE("this library has no rwa_texture_resolve, so a multisample pass "
			"cannot be resolved\n");
		return;
	}
	if (mesa.texture_resolve([dst mesaTexture], [src mesaTexture], why, sizeof(why)) != 0)
		rw_print("the resolve of colour attachment was refused: %s\n", why);
}

/* (gl1191) run one recorded blit operation at commit, in order with the draws. */
- (void)runBlitWork:(HakiosMetalWork *)w
{
	switch (w->blitOp) {
	case RWA_BLIT_TEX_TEX: {
		HakiosMetalTexture *s = (HakiosMetalTexture *) w->blitA;
		HakiosMetalTexture *d = (HakiosMetalTexture *) w->blitB;

		if (s == nil || d == nil || ![s isKindOfClass:[HakiosMetalTexture class]] ||
		    ![d isKindOfClass:[HakiosMetalTexture class]]) {
			RW_ONCE("blit tex->tex: source or destination is not a texture of this driver\n");
			break;
		}
		rwa_blit_texture_copy(s, w->blitSrcSlice, w->blitSrcLevel, w->blitSrcOrigin,
				      w->blitSize, d, w->blitDstSlice, w->blitDstLevel,
				      w->blitDstOrigin, "tex->tex");
		break;
	}
	case RWA_BLIT_BUF_TEX: {
		HakiosMetalTexture *d = (HakiosMetalTexture *) w->blitB;

		if (d == nil || ![d isKindOfClass:[HakiosMetalTexture class]]) {
			RW_ONCE("blit buf->tex: destination is not a texture of this driver\n");
			break;
		}
		rwa_blit_buf_tex(w);
		break;
	}
	case RWA_BLIT_TEX_BUF: {
		HakiosMetalTexture *s = (HakiosMetalTexture *) w->blitA;

		if (s == nil || ![s isKindOfClass:[HakiosMetalTexture class]]) {
			RW_ONCE("blit tex->buf: source is not a texture of this driver\n");
			break;
		}
		rwa_blit_tex_buf(w);
		break;
	}
	case RWA_BLIT_BUF_BUF:
		rwa_blit_buf_buf(w);
		break;
	case RWA_BLIT_FILL_BUF:
		rwa_blit_fill_buf(w);
		break;
	case RWA_BLIT_GEN_MIPMAPS: {
		HakiosMetalTexture *t = (HakiosMetalTexture *) w->blitA;
		char gwhy[256] = { 0 };

		if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]]) {
			RW_ONCE("blit genmips: the texture is not one of this driver\n");
			break;
		}
		if (mesa.texture_generate_mipmaps == NULL) {
			RW_ONCE("this library has no rwa_texture_generate_mipmaps, so mipmaps "
				"cannot be generated\n");
			break;
		}
		if (mesa.texture_generate_mipmaps([t mesaTexture], gwhy, sizeof(gwhy)) != 0)
			rw_print("mipmap generation was refused: %s\n", gwhy);
		break;
	}
	default:
		break;
	}
}

/* A draw, built out of what the encoder recorded. Separate from the dispatch loop because the
 * two have different bindings -- a draw has them per stage -- and folding them together would
 * mean a struct whose fields mean different things depending on a flag. */
- (BOOL)runDraw:(HakiosMetalWork *)work why:(char *)why size:(size_t)size
{
	uint64_t dp_t0 = perf_now_ns(), dp_call0 = 0, dp_call1 = 0;

	rw_trace("runDraw: begin");
	if (RWA_ENV("RWA_HIDE_LINES") && work->primitive == 1) {
		static unsigned long hidden;
		hidden++;
		if ((hidden % 50) == 1)
			rw_print("hid %lu line draws (label %s)\n", hidden,
				 [work->render labelString] != NULL ? [work->render labelString] : "-");
		return YES;
	}
	/* (gl1327) Avoid zeroing ~3 KB of stack arrays per draw; populate only active [0..count) slots. */
	struct rwa_texture *color[8];
	struct rwa_buffer *vertex_buffers[RW_MAX_BUFFERS];
	struct rwa_vertex_stream vertex_streams[RW_MAX_BUFFERS];
	struct rwa_buffer *fragment_buffers[RW_MAX_BUFFERS];
	struct rwa_texture *fragment_textures[RW_MAX_BUFFERS];
	struct rwa_sampler *fragment_samplers[RW_MAX_BUFFERS];
	struct rwa_texture *vertex_textures[RW_MAX_BUFFERS];
	struct rwa_sampler *vertex_samplers[RW_MAX_BUFFERS];
	struct rwa_buffer_bind vertex_table[RW_MAX_BUFFERS];
	struct rwa_buffer_bind fragment_table[RW_MAX_BUFFERS];
	/* (gl1421) view subresources: cube face / array slice / mip level each binding names */
	struct rwa_texture_view_info color_views[8];
	struct rwa_texture_view_info depth_view;
	struct rwa_texture_view_info fragment_texture_views[RW_MAX_BUFFERS];
	struct rwa_texture_view_info vertex_texture_views[RW_MAX_BUFFERS];

	if (mesa.render_draw == NULL) {
		snprintf(why, size, "this compiler library can compute but not yet draw");
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->colorCount; i++) {
		id ct = work->color[i];
		color[i] = ct != nil ? [ct mesaTexture] : NULL;
	}
	unsigned stream_mask = [work->render vertexStreamMask];
	unsigned stream_count = [work->render vertexStreamCount];

	if (stream_count > RW_MAX_BUFFERS) {
		snprintf(why, size, "this pipeline fetches from %u vertex stream slots and "
				    "this driver's table holds %u", stream_count, RW_MAX_BUFFERS);
		[self failWith:why];
		return NO;
	}
	for (unsigned i = 0; i < work->vertexBufferCount; i++) {
		id vb = work->vertexBuffers[i];
		struct rwa_buffer *mb = NULL;

		if (vb != nil) {
			[vb hakiosSyncExternalBytes];
			mb = [vb mesaBuffer];
		}
		if (i < RWA_MAX_VERTEX_BUFFERS && (stream_mask & (1u << i))) {
			vertex_streams[i].buffer = mb;
			vertex_streams[i].offset = work->vertexBufferOffsets[i];
			vertex_table[i].buffer = NULL;
			vertex_table[i].offset = 0;
			vertex_buffers[i] = NULL;
			if (vb != nil && mb == NULL) {
				snprintf(why, size, "the buffer bound as vertex stream %u did "
						    "not come from the compiler library, so "
						    "there is nothing to fetch vertices out "
						    "of", i);
				[self failWith:why];
				return NO;
			}
			continue;
		}
		vertex_table[i].buffer = mb;
		vertex_table[i].offset = work->vertexBufferOffsets[i];
		vertex_buffers[i] = mb;
		if (i < stream_count) {
			vertex_streams[i].buffer = NULL;
			vertex_streams[i].offset = 0;
		}
	}
	for (unsigned i = work->vertexBufferCount; i < stream_count; i++) {
		vertex_streams[i].buffer = NULL;
		vertex_streams[i].offset = 0;
	}
	for (unsigned i = 0; i < work->count; i++) {
		id fb = work->buffers[i];
		struct rwa_buffer *mb = NULL;

		if (fb != nil) {
			[fb hakiosSyncExternalBytes];
			mb = [fb mesaBuffer];
		}
		fragment_buffers[i] = mb;
		fragment_table[i].buffer = mb;
		fragment_table[i].offset = work->bufferOffsets[i];
		if (fb != nil && mb == NULL) {
			snprintf(why, size, "the buffer bound at fragment buffer index %u did "
					    "not come from the compiler library, so there is "
					    "nothing to bind", i);
			[self failWith:why];
			return NO;
		}
	}
	for (unsigned i = 0; i < work->textureCount; i++) {
		id ft = work->textures[i];

		if (ft != nil) {
			[ft hakiosRefreshYUVIfNeeded];
			fragment_textures[i] = [ft mesaTexture];
		} else {
			fragment_textures[i] = NULL;
		}
	}
	for (unsigned i = 0; i < work->samplerCount; i++) {
		id fs = work->samplers[i];
		fragment_samplers[i] = fs != nil ? [fs mesaSampler] : NULL;
	}
	for (unsigned i = 0; i < work->vertexTextureCount; i++) {
		id vt = work->vertexTextures[i];

		if (vt != nil) {
			[vt hakiosRefreshYUVIfNeeded];
			vertex_textures[i] = [vt mesaTexture];
		} else {
			vertex_textures[i] = NULL;
		}
	}
	for (unsigned i = 0; i < work->vertexSamplerCount; i++) {
		id vs = work->vertexSamplers[i];
		vertex_samplers[i] = vs != nil ? [vs mesaSampler] : NULL;
	}
	memset(&depth_view, 0, sizeof(depth_view));
	for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
		id ct = work->color[i];

		memset(&color_views[i], 0, sizeof(color_views[i]));
		if (ct != nil && [ct isKindOfClass:[HakiosMetalTexture class]])
			[(HakiosMetalTexture *) ct hakiosViewInfo:&color_views[i]];
	}
	if (work->depth != nil && [work->depth isKindOfClass:[HakiosMetalTexture class]])
		[(HakiosMetalTexture *) work->depth hakiosViewInfo:&depth_view];
	for (unsigned i = 0; i < work->textureCount && i < RW_MAX_BUFFERS; i++) {
		id ft = work->textures[i];

		memset(&fragment_texture_views[i], 0, sizeof(fragment_texture_views[i]));
		if (ft != nil && [ft isKindOfClass:[HakiosMetalTexture class]])
			[(HakiosMetalTexture *) ft hakiosViewInfo:&fragment_texture_views[i]];
	}
	for (unsigned i = 0; i < work->vertexTextureCount && i < RW_MAX_BUFFERS; i++) {
		id vt = work->vertexTextures[i];

		memset(&vertex_texture_views[i], 0, sizeof(vertex_texture_views[i]));
		if (vt != nil && [vt isKindOfClass:[HakiosMetalTexture class]])
			[(HakiosMetalTexture *) vt hakiosViewInfo:&vertex_texture_views[i]];
	}
	struct rwa_draw draw = {
		.color = color,
		.color_count = work->colorCount,
		.clear_color = work->clears ? work->clearColor : NULL,
		.scissor = work->hasScissor ? work->scissor : NULL,
		/* The depth attachment, its two load actions, the state that was bound and
		 * the depth range of the viewport -- which is where the quad's own depth
		 * comes from, the generated vertex stage putting every corner at clip z = 0
		 * (-setViewport: has the whole of it). Without a viewport the contract's
		 * default [0, 1] applies and the quad sits at 0, the near plane. */
		.depth = [work->depth mesaTexture],
		.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
		.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,
		.depth_stencil = [work->depthStencilState mesaDepthStencil],
		.stencil_reference = { work->stencilReference[0], work->stencilReference[1] },
		.depth_range = work->hasDepthRange ? work->depthRange : NULL,
		.vertex = {
			.buffers = vertex_buffers,
			.buffer_count = work->vertexBufferCount,
			.textures = vertex_textures,
			.texture_count = work->vertexTextureCount,
			.samplers = vertex_samplers,
			.sampler_count = work->vertexSamplerCount,
		},
		/* and the streams the layout fetches from, at Metal's own indices with
		 * Metal's own offsets; the count is what the library needs covered, which
		 * is the highest index the pipeline fetches from plus one. */
		.vertex_streams = vertex_streams,
		.vertex_stream_count = stream_count,
		.fragment = {
			.buffers = fragment_buffers, .buffer_count = work->count,
			.textures = fragment_textures, .texture_count = work->textureCount,
			.samplers = fragment_samplers, .sampler_count = work->samplerCount,
		},
		.primitive = work->primitive,
		.vertex_start = work->vertexStart,
		.vertex_count = work->vertexCount,
		/* The index buffer, by the same rule as every other resource here: it has to
		 * be one of ours, because what the library needs is the Gallium resource
		 * behind it and a buffer from the kernel path (or from another driver) has
		 * none. -mesaBuffer is nil for such a buffer, and nil here would be a draw
		 * the library reads as non-indexed -- the vertices in the wrong order, which
		 * is the one outcome worse than an error. So it is caught where the mapping
		 * fails and not left to the library, which has no way to tell the two apart. */
		.index_buffer = [work->indexBuffer mesaBuffer],
		.index_type = work->indexType,
		.index_buffer_offset = work->indexBufferOffset,
		.base_vertex = work->baseVertex,
		.instance_count = work->instanceCount,
		.base_instance = work->baseInstance,
		/* Metal's own table for each stage, at Metal's own indices: the offsets the
		 * arrays above have nowhere to put. The library takes an argument buffer's
		 * whole binding from here and a buffer argument's offset only, so the two
		 * readings cannot disagree -- and where both name a buffer it checks that
		 * they name the same one. */
		.vertex_buffer_table = vertex_table,
		.vertex_buffer_table_count = work->vertexBufferCount,
		.fragment_buffer_table = fragment_table,
		.fragment_buffer_table_count = work->count,
		.blend_color = work->blendColor,
		.cull_mode = work->cullMode,
		.front_ccw = work->frontFacing ? 1 : 0,
		.color_views = color_views,
		.depth_view = &depth_view,
		.fragment_texture_views = fragment_texture_views,
		.vertex_texture_views = vertex_texture_views,
	};

	if (work->indexBuffer != nil && draw.index_buffer == NULL) {
		snprintf(why, size, "the index buffer of this draw did not come from the "
		         "compiler library, so there is nothing to read the indices out of");
		[self failWith:why];
		return NO;
	}

	{
		int dread;

		if (RWA_ENV("RWA_TRACE"))
			rw_trace("runDraw: render_draw begin, pipeline %s, %u colours, %u verts",
				 [work->render labelString] ? [work->render labelString] : "-",
				 work->colorCount, work->vertexCount);
	if (RWA_ENV("RWA_HIDEPLATE")) {
		const char *lbl = [work->render labelString];

		/* (hakios, metal 198) matched by SUFFIX, and the first match is printed with an
		 * offset into the string, because metal 197's exact strcmp hid nothing and the
		 * two candidates are "the label is not what the drawlog printed" and "the plate is
		 * another pipeline". This answers both in one line. */
		if (lbl != NULL) {
			const char *tail = strstr(lbl, "PBGRAXm_A2Xhf");
			static unsigned told_labels;

			if (told_labels < 12) {
				told_labels++;
				rw_print("label %u: <%s>\n", told_labels, lbl);
			}
			if (tail != NULL && tail[sizeof("PBGRAXm_A2Xhf") - 1] == '\0') {
				static unsigned long hidden;

				hidden++;
				if (hidden == 1)
					rw_print("hid plate: <%s> at %ld\n", lbl, (long) (tail - lbl));
				return YES;
			}
		}
	}
	if (RWA_ENV("RWA_TINYTEX") && mesa.texture_read != NULL) {
		/* (hakios, metal 194) counted, not flagged by slot: a 1px texture that fails its
		 * readback used to mark the slot and hide every later one in the same slot. */
		static unsigned printed;

		for (unsigned t = 0; t < work->textureCount && t < 4 && printed < 8; t++) {
			id tex = work->textures[t];
			unsigned w, h;

			if (tex == nil || ![tex isKindOfClass:[HakiosMetalTexture class]])
				continue;
			w = (unsigned)[tex width];
			h = (unsigned)[tex height];
			if (w == 0 || h == 0 || w > 32 || h > 160 || w * h > 4096)
				continue;
			if ([tex pixelFormat] != 70)
				continue;
			printed++;
			{
				unsigned char *px = malloc((size_t) w * h * 4);
				unsigned org[3] = { 0, 0, 0 }, sz[3] = { w, h, 1 };
				char why[128] = { 0 };

				if (px != NULL &&
				    mesa.texture_read([(HakiosMetalTexture *) tex mesaTexture], 0, 0, org, sz,
						      px, 0, why, sizeof(why)) == 0) {
					/* one line, because the console ring drops new lines under the
					 * drawlog's flood: the middle column down the slice's length, and
					 * one row across its width, one hex digit each */
					{
						char col[24];
						char row[24];
						unsigned x = w / 2;
						int at = 0, at2 = 0;

						for (unsigned y = 0; y < h && at < 20; y++)
							col[at++] = "0123456789abcdef"[px[((size_t) y * w + x) * 4 + 3] >> 4];
						col[at] = 0;
						for (x = 0; x < w && at2 < 20; x++)
							row[at2++] = "0123456789abcdef"[px[((size_t) (h / 2) * w + x) * 4 + 3] >> 4];
						row[at2] = 0;
						rw_print("tinytex %ux%u %s col=%s row=%s\n", w, h,
						         [work->render labelString] != NULL
						            ? [work->render labelString] : "-",
						         col, row);
					}
				}
				free(px);
			}
		}
	}
	if (RWA_ENV("RWA_MASKSTAT") && mesa.texture_read != NULL) {
		static unsigned told[128];

		for (unsigned t = 0; t < work->textureCount && t < 4; t++) {
			id tex = work->textures[t];
			unsigned w, h, sid, slot;

			if (tex == nil || ![tex isKindOfClass:[HakiosMetalTexture class]])
				continue;
			if ([tex pixelFormat] != 30)
				continue;
			w = (unsigned)[tex width];
			h = (unsigned)[tex height];
			if (w < 64 || h < 64)
				continue;
			sid = [(HakiosMetalTexture *) tex hakiosSurfaceID];
			slot = sid & 127;
			if (told[slot])
				continue;
			told[slot] = 1;
			{
				unsigned char *px = malloc((size_t) w * h * 2);
				unsigned org[3] = { 0, 0, 0 }, sz[3] = { w, h, 1 };
				char why[128] = { 0 };

				if (px != NULL &&
				    mesa.texture_read([(HakiosMetalTexture *) tex mesaTexture], 0, 0, org, sz,
						      px, 0, why, sizeof(why)) == 0) {
					unsigned long b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
					size_t i, n = (size_t) w * h;

					for (i = 0; i < n; i++) {
						unsigned a = px[i * 2], c = px[i * 2 + 1];
						unsigned v = a > c ? a : c;

						if (v == 0) b0++;
						else if (v < 16) b1++;
						else if (v < 64) b2++;
						else if (v < 128) b3++;
						else if (v < 192) b4++;
						else if (v < 255) b5++;
						else b6++;
					}
					rw_print("maskstat %ux%u sid %u: 0:%lu 1-15:%lu 16-63:%lu "
					         "64-127:%lu 128-191:%lu 192-254:%lu 255:%lu\n",
					         w, h, sid, b0, b1, b2, b3, b4, b5, b6);
				} else if (px != NULL) {
					rw_print("maskstat %ux%u sid %u: readback refused: %s\n", w, h, sid,
					         why);
				}
				free(px);
			}
		}
	}
		/*
		 * (hakios, metal 200) The module rims are 9-slice pieces: the drawlog showed 6x79
		 * and 6x6 tiles around a module and the dash period matches 6 px. Two switches:
		 * RWA_TEXSIZES names every small sampled texture once, with its pipeline, so
		 * the census does not depend on catching a capture window; RWA_HIDE9 skips
		 * every draw that samples one of those pieces and prints a count -- a rim that
		 * disappears is then answered by arithmetic, not by a lucky capture.
		 */
		if (RWA_ENV("RWA_TEXSIZES") || RWA_ENV("RWA_HIDE9")) {
			{
				static unsigned armed;

				if (!armed) {
					armed = 1;
					rw_print("hide9: texsizes %s, hide9 %s, %u textures\n",
					         RWA_ENV("RWA_TEXSIZES") ? "set" : "unset",
					         RWA_ENV("RWA_HIDE9") ? "set" : "unset",
					         work->textureCount);
				}
			}
			unsigned nine = 0;

			for (unsigned t = 0; t < work->textureCount && t < 8; t++) {
				id tex = work->textures[t];
				unsigned tw, th;

				if (tex == nil || ![tex isKindOfClass:[HakiosMetalTexture class]])
					continue;
				tw = (unsigned)[tex width];
				th = (unsigned)[tex height];
				if (tw == 0 || th == 0 || tw > 1024 || th > 1024)
					continue;
				if (tw == 6 && th == 79)
					nine = 1;
				else if (tw == 6 && th == 6)
					nine = 2;
				if (RWA_ENV("RWA_TEXSIZES")) {
					static unsigned long seen;
					unsigned tw0 = 0, th0 = 0;

					/* (hakios, metal 201) the target as well: a rim that comes from a mask
					 * is interesting mostly because of the size it is stretched over. */
					if (work->colorCount > 0 &&
					    [work->color[0] isKindOfClass:[HakiosMetalTexture class]]) {
						tw0 = (unsigned)[work->color[0] width];
						th0 = (unsigned)[work->color[0] height];
					}
					static unsigned short pairs[40][2];
					static unsigned npairs;
					unsigned k;

					for (k = 0; k < npairs && k < 40; k++)
						if (pairs[k][0] == tw && pairs[k][1] == th)
							break;
					if (k == npairs && npairs < 40) {
						pairs[npairs][0] = (unsigned short)tw;
						pairs[npairs][1] = (unsigned short)th;
						npairs++;
						rw_print("texsize %ux%u first in <%s> target %ux%u\n", tw, th,
						         [work->render labelString], tw0, th0);
					}
					seen++;
				}
				if (nine)
					break;
			}
			if (RWA_ENV("RWA_HIDE9") && nine) {
				static unsigned long hid9;

				hid9++;
				if (hid9 <= 8)
					rw_print("hid9 %lu: %s in <%s>\n", hid9,
				         nine == 1 ? "6x79" : "6x6",
				         [work->render labelString]);
				return YES;
			}
		}
		/*
		 * (hakios, metal 207) Tn19A2Xhf: the pixel probe saw it write 0 0 0 over the
		 * module's content, and the black blocks around the widgets came back with the
		 * probe, so this pass is the first suspect for both the black corners and the
		 * striped rim. Skipping it costs a shadow and answers both.
		 */
		if (RWA_ENV("RWA_HIDESHADOW")) {
			const char *slbl = [work->render labelString];

			if (slbl != NULL && strstr(slbl, "Tn19A2Xhf") != NULL) {
				static unsigned long hidsh;

				hidsh++;
				if (hidsh <= 8)
					rw_print("hidsh %lu: <%s>\n", hidsh, slbl);
				return YES;
			}
		}
		/*
		 * (hakios, metal 209) Observation only: no draw is skipped, no state is written,
		 * nothing is read back (metal 205 showed that a readback between draws breaks the
		 * tile state). Each draw's label, target size and scissor are printed, with a '*'
		 * when the scissor covers (400,378) -- the strip that measure came from. The
		 * question this answers is which draws can even touch that pixel.
		 */
		if (RWA_ENV("RWA_DRAWBOX")) {
			static unsigned long boxseq;
			unsigned btw = 0, bth = 0;
			const char *blbl = [work->render labelString];
			int covers = 0;

			boxseq++;
			if (work->colorCount > 0 &&
			    [work->color[0] isKindOfClass:[HakiosMetalTexture class]]) {
				btw = (unsigned)[work->color[0] width];
				bth = (unsigned)[work->color[0] height];
			}
			if (!work->hasScissor)
				covers = 1;
			else if (400 >= work->scissor[0] &&
			         400 < work->scissor[0] + work->scissor[2] &&
			         378 >= work->scissor[1] &&
			         378 < work->scissor[1] + work->scissor[3])
				covers = 1;
			if (boxseq <= 500)
				rw_print("draw %lu%s: <%s> target %ux%u scissor %d,%d,%d,%d verts %u\n",
				         boxseq, covers ? " *" : "",
				         blbl != NULL ? blbl : "(none)", btw, bth,
				         work->scissor[0], work->scissor[1],
				         work->scissor[2], work->scissor[3], work->vertexCount);
		}
		/*
		 * (hakios, metal 213) Tatc: the attachment-copy quad that opens each module's run
		 * of draws. An empty scissor keeps the draw in the stream (metal 207 showed that
		 * dropping one deadlocks the window server) and only stops it writing pixels, so
		 * "the strip is gone" is a real answer and not a crash.
		 */
		/*
		 * (hakios, metal 214) Tcim: the module's content drawn through its clip mask.
		 * Same treatment as Tatc -- an empty scissor, so the draw still runs -- because
		 * the strip follows the rounded outline and a clip mask is the one thing in the
		 * run of draws that knows that outline.
		 */
		/*
		 * (hakios, metal 215) Tlub: the luma-boost pass, which samples CoreAnimation's
		 * 128 x 1 curve table and covers the whole module. The strip is a brightness
		 * difference of exactly the kind that table exists to make, so it is the next
		 * draw to take out of the picture -- again by scissor, so it still runs.
		 */
		/*
		 * (hakios, metal 216) The A2S1 pair: "attachment 2, surface 1". Tatc's A2S1 quad
		 * was already taken out in metal 213 with no change, so these two are what is
		 * left of that run of draws. Empty scissor again: the draws still execute.
		 */
		/*
		 * (hakios, metal 217) Tn19: the pass the pixel probe saw write 0 0 0. metal 207
		 * skipped it outright and the window server never came up, so this time it stays
		 * in the stream and only loses its pixels. If the strip goes with it, the black
		 * blocks and the rim are the same pipeline seen from two sides.
		 */
		/*
		 * (hakios, metal 218) Bvcm: the vibrancy material, the last draw the pixel probe
		 * saw take the pixel over. metal 217 showed Tn19 owns the Dock's background and
		 * its rim but not Control Center's, so Control Center's module background is a
		 * different pass -- this one.
		 */
		/*
		 * (hakios, metal 219) What the vibrancy material samples. metal 218 showed that
		 * this one draw owns both a module's background and its rim, and that the rim is
		 * the background seen through sub-pixel gaps between the 48 vertices' segments.
		 * The 10 textures decide whether a stretched 9-slice mask is among them: a 6-wide
		 * mask over a 207 px module is 34.5 px a texel, which is the 36 px period measured.
		 */
		if (RWA_ENV("RWA_VERTC")) {
			const char *vclbl = [work->render labelString];

			if (vclbl != NULL && strstr(vclbl, "Bvcm") != NULL) {
				static unsigned vcold;

				if (vcold < 12 && work->vertexBufferCount > 1 &&
				    work->vertexBuffers[1] != nil) {
					id vb = work->vertexBuffers[1];
					const uint8_t *base = (const uint8_t *) [vb contents];
					unsigned n = work->vertexCount < 64 ? work->vertexCount : 64;

					vcold++;
					if (base != NULL) {
						char line[900];
						int at = 0;

						at += snprintf(line + at, sizeof(line) - at,
						               "vertc %s: %u verts, stride 48:",
						               vclbl, work->vertexCount);
						for (unsigned i = 0; i < n && at < 820; i++) {
							const _Float16 *h =
							    (const _Float16 *) (base + (size_t) i * 48 + 32);

							at += snprintf(line + at, sizeof(line) - at,
							               " %u:%.3f/%.3f/%.3f/%.3f", i,
							               (double) h[0], (double) h[1],
							               (double) h[2], (double) h[3]);
						}
						snprintf(line + at, sizeof(line) - at, "\n");
						rw_print("%s", line);
					}
				}
			}
		}
		if (RWA_ENV("RWA_HIDEBVCM")) {
			const char *vlbl = [work->render labelString];

			if (vlbl != NULL && strstr(vlbl, "Bvcm") != NULL) {
				static const int32_t nothingv[4] = { 0, 0, 0, 0 };
				static unsigned long hbvcm;

				hbvcm++;
				if (hbvcm <= 8)
					rw_print("hidebvcm %lu: <%s>\n", hbvcm, vlbl);
				draw.scissor = nothingv;
			}
		}
		/*
		 * (hakios, metal 271) Only the textured vibrancy draw, by the one label that names it.
		 * Its fragment (268's variant frag.TimgBvcmA2Xhf_Isup, 192 lines) is not a
		 * passthrough at all: it builds a rounded-rectangle distance field from fabs(texcoord),
		 * mixes two radii out of the uniform, saturates it and, above 0.8, makes the edge with
		 * fwidth. metal 259 replaced every fragment with one colour and the rim went, metal 263
		 * only forced alpha to one and the rim stayed -- so the rim is in this colour. This
		 * hides this draw alone (an empty scissor, so the stream is unchanged) to say whether
		 * the rim is its pixels at all.
		 */
		if (RWA_ENV("RWA_HIDETIMGBVCM")) {
			const char *tlbl = [work->render labelString];

			if (tlbl != NULL && strstr(tlbl, "TimgBvcm") != NULL) {
				static const int32_t nothingt[4] = { 0, 0, 0, 0 };
				static unsigned htimg;

				htimg++;
				if (htimg <= 8)
					rw_print("hidetimgbvcm %u: <%s>\n", htimg, tlbl);
				draw.scissor = nothingt;
			}
		}
		if (RWA_ENV("RWA_HIDETN19")) {
			const char *nlbl = [work->render labelString];

			if (nlbl != NULL && strstr(nlbl, "Tn19") != NULL) {
				static const int32_t nothingn[4] = { 0, 0, 0, 0 };
				static unsigned long htn19;

				htn19++;
				if (htn19 <= 8)
					rw_print("hidetn19 %lu: <%s>\n", htn19, nlbl);
				draw.scissor = nothingn;
			}
		}
		if (RWA_ENV("RWA_HIDEA2S1")) {
			const char *albl = [work->render labelString];

			if (albl != NULL && strstr(albl, "A2S1") != NULL) {
				static const int32_t nothinga[4] = { 0, 0, 0, 0 };
				static unsigned long ha2s1;

				ha2s1++;
				if (ha2s1 <= 8)
					rw_print("hidea2s1 %lu: <%s>\n", ha2s1, albl);
				draw.scissor = nothinga;
			}
		}
		if (RWA_ENV("RWA_HIDETLUB")) {
			const char *llbl = [work->render labelString];

			if (llbl != NULL && strstr(llbl, "Tlub") != NULL) {
				static const int32_t nothingl[4] = { 0, 0, 0, 0 };
				static unsigned long htlub;

				htlub++;
				if (htlub <= 8)
					rw_print("hidetlub %lu: <%s>\n", htlub, llbl);
				draw.scissor = nothingl;
			}
		}
		if (RWA_ENV("RWA_HIDETCIM")) {
			const char *clbl = [work->render labelString];

			if (clbl != NULL && strstr(clbl, "Tcim") != NULL) {
				static const int32_t nothingc[4] = { 0, 0, 0, 0 };
				static unsigned long htcim;

				htcim++;
				if (htcim <= 8)
					rw_print("hidetcim %lu: <%s>\n", htcim, clbl);
				draw.scissor = nothingc;
			}
		}
		if (RWA_ENV("RWA_HIDETATC")) {
			const char *tlbl = [work->render labelString];

			if (tlbl != NULL && strstr(tlbl, "Tatc") != NULL) {
				static const int32_t nothing[4] = { 0, 0, 0, 0 };
				static unsigned long htc;

				htc++;
				if (htc <= 8)
					rw_print("hidetatc %lu: <%s>\n", htc, tlbl);
				draw.scissor = nothing;
			}
		}
		dp_call0 = perf_now_ns();
		dread = mesa.render_draw([work->render render], &draw, why, size);
		dp_call1 = perf_now_ns();
		rw_trace("runDraw: render_draw returned %d", dread);
		/* (hakios, metal 179) the pixel the modules' rim runs through, after every draw */
		if (dread == 0 && RWA_ENV("RWA_PIXPROBE") && work->colorCount > 0 &&
		    [work->color[0] isKindOfClass:[HakiosMetalTexture class]] &&
		    [work->color[0] width] >= 1000 && mesa.texture_read != NULL) {
			/* (hakios, metal 181) TWO PIXELS, the dash at (225,385) and the solid
			 * hairline at (225,393): one readback each, named by index. */
			static const int probe_at[2][2] = { { 225, 385 }, { 225, 394 } };
			unsigned char px[4] = { 0 };
			char pwhy[96] = { 0 };

			for (unsigned k = 0; k < 2; k++) {
				unsigned org[3] = { (unsigned) probe_at[k][0], (unsigned) probe_at[k][1], 0 };
				unsigned sz[3] = { 1, 1, 1 };

				if (mesa.texture_read([(HakiosMetalTexture *) work->color[0] mesaTexture],
						      0, 0, org, sz, px, 0, pwhy,
						      sizeof(pwhy)) != 0)
					continue;
				{
					static unsigned char last[2][4];
					static int have[2];

					if (!have[k] || px[0] != last[k][0] || px[1] != last[k][1] ||
					    px[2] != last[k][2]) {
						have[k] = 1;
						last[k][0] = px[0];
						last[k][1] = px[1];
						last[k][2] = px[2];
						last[k][3] = px[3];
						rw_print("pixprobe[%u] at (%d,%d): %u %u %u by %s\n",
							 k, probe_at[k][0], probe_at[k][1], px[0],
							 px[1], px[2],
							 [work->render labelString] != NULL
							    ? [work->render labelString] : "-");
					}
				}
			}
		}
		if (dread != 0) {
			const char *plbl = [work->render labelString];
			const char *fnam = [work->render fragmentName];
			NSString *sel = rwa_choice_get_c(plbl);

			rw_print("the draw failed: %s [pipeline %s variant %s frag %s bufs %u tex %u]\n",
			         why, plbl != NULL ? plbl : "-",
			         sel != nil ? [sel UTF8String] : "-",
			         fnam != NULL ? fnam : "-", work->count, work->textureCount);
			[self failWith:why];
			return NO;
		}
	}
	if (perf_enabled() && dp_call1 != 0) {
		uint64_t dp_t1 = perf_now_ns();

		pthread_mutex_lock(&perf_lock);
		perf.draw_prep_ns += dp_call0 - dp_t0;
		perf.draw_post_ns += dp_t1 - dp_call1;
		perf.draw_prof_draws++;
		pthread_mutex_unlock(&perf_lock);
	}
	rw_trace("runDraw: done");
	return YES;
}

- (void)failWith:(const char *)reason
{
	_error = [[NSError errorWithDomain:@"HakiosMetal" code:4
				  userInfo:@{ NSLocalizedDescriptionKey:
					      [NSString stringWithUTF8String:reason] }] retain];
	_status = RW_CB_ERROR;
}

/* The fence is the whole point: a dispatch that the GPU does not finish must not read as a
 * result. air_run learned that the expensive way (docs/air.md section 5). */
- (void)waitUntilCompleted
{
	char why[512] = { 0 };
	HakiosMetalDevice *dev = (HakiosMetalDevice *) [_queue device];

	if (_status == RW_CB_ERROR) {
		/* (hakios, async) a fence timeout set the error on the completion thread; any
		 * completed or presented handler kept for this thread is still owed a call */
		[self hakiosDeliverCompletedOnly];
		return;
	}
	if (![dev hakiosAsync]) {
		if (mesa.finish == NULL) {
			_status = RW_CB_COMPLETED;
			return;
		}
		if (mesa.finish([[_queue device] mesaDevice], why, sizeof(why)) != 0) {
			rw_print("THE GPU DID NOT FINISH: %s\n", why);
			[_error release];
			_error = [[NSError errorWithDomain:@"HakiosMetal" code:3
						  userInfo:@{ NSLocalizedDescriptionKey:
							      [NSString stringWithUTF8String:why] }] retain];
			_status = RW_CB_ERROR;
			return;
		}
		_status = RW_CB_COMPLETED;   /* the fence has been paid, and only now */
		return;
	}
	/* (hakios, async) wait for the frame in flight to leave the completion thread */
	[dev hakiosWaitFenceIdle];
	if (_status != RW_CB_ERROR && _status < RW_CB_COMPLETED) {
		_status = RW_CB_COMPLETED;
	}
	[self hakiosDeliverCompletedOnly];
}

- (void)waitUntilScheduled { }

/*
 * HANDLERS, AND WHERE THEY RUN.
 *
 * Both of these used to call the block the moment it was added -- which is before the work
 * the block is about, on whichever thread encoded it. That was defensible while the only
 * caller was this port's own test; it is not once backboardd is the caller, and it is the
 * other half of why the system sends -[MTLCommandQueueSPI setCompletionQueue:]: a daemon
 * says WHERE its completion handlers may run precisely because it must not have them on its
 * own thread.
 *
 * So handlers are kept and delivered where the work happens: -commit. A scheduled handler
 * is delivered as soon as the recorded work has been submitted, a completed handler after
 * the GPU fence has been paid for -- the fence is only taken when somebody is actually
 * waiting on one, because this driver's -commit is otherwise asynchronous and a fence
 * nobody asked for would cost every frame. A handler added after the fact is delivered at
 * once rather than dropped: Metal calls that undefined, and losing it would be the kind of
 * silence this driver is trying to stop having.
 */
- (void)hakiosDeliver:(void (^)(id))handler
{
	dispatch_queue_t queue = [_queue hakiosCompletionQueue];

	if (queue != nil) {
		/* dispatch_async copies the block, which retains both this buffer and the
		 * handler it carries, so the buffer outlives its own completion. */
		dispatch_async(queue, ^{ handler(self); });
		return;
	}
	handler(self);
}

/* (hakios, metal drill) THE PRESENTATION HALF OF MTLCommandBuffer.
 *
 * -presentDrawable: is how Metal's own clients say "show this when the work is done", and it was not
 * answered here at all: the inherited entry is one of _MTLCommandBuffer's abstract ones on this release.
 * A client that presents that way -- SpringBoard's own layer does -- was either aborting or quietly doing
 * nothing, and an unlock transition that waits for a frame to be shown would never be told that it was.
 * The drawable is kept and, once the GPU work has completed, -present is sent before the completed
 * handlers run (see hakiosPresentDrawables:). A failed command buffer releases it without presenting,
 * so that the layer gets its drawable back instead of losing that slot for good.
 */
- (void)presentDrawable:(id<MTLDrawable>)drawable
{
	static unsigned told;

	if (told < 3) {
		told++;
		rw_print("a drawable was presented through the command buffer%s\n",
		         drawable != nil ? "" : " (nil)");
	}
	if (drawable == nil) {
		return;
	}
	if (![(id)drawable respondsToSelector:@selector(present)]) {
		RW_ONCE("refused: -presentDrawable: of a %s, which does not answer -present; nothing is presented\n",
		        class_getName(object_getClass((id)drawable)));
		return;
	}
	if (_presentedDrawables == nil) {
		_presentedDrawables = [[NSMutableArray alloc] init];
	}
	[_presentedDrawables addObject:(id)drawable];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
{
	(void)duration;
	[self presentDrawable:drawable];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time
{
	(void)time;
	[self presentDrawable:drawable];
}

- (void)addPresentedHandler:(void (^)(id<MTLDrawable>))handler
{
	if (handler == NULL) {
		return;
	}
	if (_status >= RW_CB_COMPLETED) {
		[self hakiosDeliver:(void (^)(id))handler];
		return;
	}
	if (_presented == nil) {
		_presented = [[NSMutableArray alloc] init];
	}
	[_presented addObject:[[handler copy] autorelease]];
}

- (void)addScheduledHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	/* scheduled or further, an error included (3, 4, 5): the work this handler is about has
	 * already run, so it is delivered rather than kept */
	if (_status >= RW_CB_SCHEDULED) {
		[self hakiosDeliver:handler];
		return;
	}
	if (_scheduled == nil) {
		_scheduled = [[NSMutableArray alloc] init];
	}
	[_scheduled addObject:[[handler copy] autorelease]];
}

- (void)addCompletedHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	if (_status >= RW_CB_COMPLETED) {
		[self hakiosDeliver:handler];
		return;
	}
	if (_completed == nil) {
		_completed = [[NSMutableArray alloc] init];
	}
	[_completed addObject:[[handler copy] autorelease]];
}

/* (hakios, async) Per-command-buffer arena: two command buffers recorded before either is
 * committed, or a frame submitted while the previous one is still on the GPU, must never
 * write the bytes the GPU reads. A completed command buffer returns its arena to the
 * device's small pool for the next frame to use. */
- (id)hakiosArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
	HakiosMetalDevice *dev = (HakiosMetalDevice *) [_queue device];
	NSUInteger need, size;
	id fresh;

	if (length == 0 || bytes == NULL)
		return nil;
	need = (length + 255) & ~(NSUInteger) 255;
	if (_arena == nil) {
		size = 0;
		_arena = [dev hakiosTakeArena:&size];   /* ownership passes to the command buffer */
		_arenaSize = size;
		_arenaUsed = 0;
	}
	if (_arena != nil && _arenaUsed + need <= _arenaSize) {
		*offset = _arenaUsed;
		_arenaUsed += need;
		memcpy((uint8_t *) [_arena contents] + *offset, bytes, length);
		return _arena;
	}
	size = _arenaSize != 0 ? _arenaSize : (1u << 20);
	while (size < _arenaUsed + need && size < (32u << 20))
		size <<= 1;
	if (size < _arenaUsed + need)
		size = _arenaUsed + need;
	fresh = [dev newBufferWithLength:size options:0];
	if (fresh == nil)
		return nil;
	if (_arena != nil)
		[_arena release];
	_arena = fresh;
	_arenaSize = size;
	_arenaUsed = 0;
	*offset = 0;
	_arenaUsed = need;
	memcpy((uint8_t *) [_arena contents], bytes, length);
	return _arena;
}

/* (hakios, async) commit delivers scheduled handlers as soon as the work is submitted; the
 * completed and presented ones wait for the fence and are delivered by hakiosDeliverCompletedOnly. */
- (void)hakiosDeliverScheduledOnly
{
	NSArray *scheduled;

	@synchronized (self) {
		scheduled = _scheduled;
		_scheduled = nil;
	}
	for (id handler in scheduled) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	[scheduled release];
}

/* Present the drawables of a completed command buffer, or just release them if it failed.
 * (gl1213) Presented in place on the delivering thread, before the completed handlers run
 * (and so before an application waiting on one can ask the layer for its next drawable).
 * Deferring this to the main queue let a semaphore wait wake the display link and take the
 * next drawable before this one was presented: the layer kept making new drawables and
 * QuartzCore crashed in nextDrawable. Apple's driver presents from the command buffer's
 * completion thread for the same order. The array owns the only retain taken for a
 * presentDrawable:, and is released once after the presents. */
/* (gl1420) Apply the values this buffer signals once its GPU work is done. The array is
 * taken and cleared here, so the delivery paths that can run after each other
 * (waitUntilCompleted, the async completion thread) signal a value exactly once. */
- (void)hakiosSignalEvents
{
	NSArray *signals;

	@synchronized (self) {
		signals = _signals;
		_signals = nil;
	}
	for (NSArray *sg in signals) {
		[(HakiosMetalEvent *) [sg objectAtIndex:0] hakiosSignal:[[sg objectAtIndex:1] unsignedLongLongValue]];
	}
	[signals release];
}

- (void)hakiosPresentDrawables:(NSMutableArray *)drawables
{
	BOOL failed = _status == RW_CB_ERROR;

	if (drawables == nil) {
		return;
	}
	for (id drawable in drawables) {
		if (!failed) {
			[(id)drawable present];
		}
	}
	[drawables release];
}

/* (hakios, async) called on the device's completion thread once the fence has been paid.
 * The status and the GPU work are settled here under the device's fence lock; the handlers
 * and the drawables are delivered after that lock has been released (hakiosFenceThreadMain),
 * so that a handler may commit again without meeting the lock, and an application waiting on
 * its completed handler hears as soon as the GPU is done, not at its next command buffer. */
- (void)hakiosFenceDoneWithOK:(BOOL)ok why:(const char *)why
{
	HakiosMetalDevice *dev = (HakiosMetalDevice *) [_queue device];

	__atomic_store_n(&rwa_surface_gpu_pending, 0, __ATOMIC_RELEASE);

	if (_status != RW_CB_ERROR) {
		if (!ok) {
			const char *text = why != NULL && why[0] != '\0' ? why : "the GPU did not finish";

			[_error release];
			_error = [[NSError errorWithDomain:@"HakiosMetal" code:3
						     userInfo:@{ NSLocalizedDescriptionKey:
								 [NSString stringWithUTF8String:text] }] retain];
			_status = RW_CB_ERROR;
		} else if (_status < RW_CB_COMPLETED) {
			_status = RW_CB_COMPLETED;
		}
	}
	[_work removeAllObjects];
	if (_arena != nil) {
		[dev hakiosReturnArena:_arena size:_arenaSize];
		[_arena release];
		_arena = nil;
		_arenaSize = 0;
		_arenaUsed = 0;
	}
}

- (void)hakiosDeliverCompletedOnly
{
	NSArray *scheduled, *completed, *presented;
	NSMutableArray *drawables;

	@synchronized (self) {
		scheduled = _scheduled;
		completed = _completed;
		presented = _presented;
		drawables = _presentedDrawables;
		_scheduled = nil;
		_completed = nil;
		_presented = nil;
		_presentedDrawables = nil;
	}
	[self hakiosPresentDrawables:drawables];
	for (id handler in scheduled) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	[scheduled release];
	[self hakiosSignalEvents];
	for (id handler in completed) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	[completed release];
	for (id handler in presented) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	[presented release];
}

- (void)hakiosFinishWithOK:(BOOL)ok why:(const char *)why
{
	if (_status != RW_CB_ERROR) {
		if (!ok) {
			const char *text = why != NULL && why[0] != '\0' ? why : "the GPU did not finish";

			[_error release];
			_error = [[NSError errorWithDomain:@"HakiosMetal" code:3
						     userInfo:@{ NSLocalizedDescriptionKey:
								 [NSString stringWithUTF8String:text] }] retain];
			_status = RW_CB_ERROR;
		} else if (_status < RW_CB_COMPLETED) {
			_status = RW_CB_COMPLETED;
		}
	}
	[_work removeAllObjects];
	if (_arena != nil) {
		HakiosMetalDevice *dev = (HakiosMetalDevice *) [_queue device];

		[dev hakiosReturnArena:_arena size:_arenaSize];
		[_arena release];
		_arena = nil;
		_arenaSize = 0;
		_arenaUsed = 0;
	}
	[self hakiosDeliverCompletedOnly];
}

/* Called from the one place the work is done. The order is Metal's: scheduled first, then
 * the fence, then completed. */
- (void)hakiosDeliverHandlers
{
	NSArray *scheduled, *completed, *presented;
	NSMutableArray *drawables;

	@synchronized (self) {
		scheduled = _scheduled;
		completed = _completed;
		presented = _presented;
		drawables = _presentedDrawables;
		_scheduled = nil;
		_completed = nil;
		_presented = nil;
		_presentedDrawables = nil;
	}
	for (id handler in scheduled) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	if ([completed count] > 0 && _status != RW_CB_ERROR) {
		/* A completed handler is a promise about the GPU, so it is made true before it
		 * is kept: -waitUntilCompleted is this driver's fence and sets the status the
		 * handler will read. */
		[self waitUntilCompleted];
	}
	[self hakiosPresentDrawables:drawables];
	[self hakiosSignalEvents];
	for (id handler in completed) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	/* Metal's order: scheduled, completed, presented. */
	for (id handler in presented) {
		[self hakiosDeliver:(void (^)(id))handler];
	}
	[scheduled release];
	[completed release];
	[presented release];
}

/* -commitWithDeadline: is an abstract entry of _MTLCommandBuffer, so inheriting it aborts
 * rather than defaulting. The deadline is for work that is worthless if it is late (a frame
 * that misses its vsync); Apple's drivers hand it to the GPU's scheduler. There is one
 * scheduler here and one priority, so the deadline cannot be honoured -- but the COMMIT
 * must happen, and a deadline that is merely unmet is a late frame while a commit that
 * never happens is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	RW_ONCE("a command buffer was committed with a deadline; this driver "
		"has one ring and no scheduler to tell, so the work is committed and the "
		"deadline is not promised\n");
	[self commit];
}

- (void)addPurgedResource:(id)resource { (void)resource; [self hakiosPurgedNote]; }
- (void)addPurgedHeap:(id)heap         { (void)heap; [self hakiosPurgedNote]; }

/* Metal records on a command buffer every resource of its that was purged while the buffer
 * referenced it, so that -commit can fail the buffer instead of reading pages that are
 * gone. Nothing of this driver's is ever volatile -- -setPurgeableState: answers
 * MTLPurgeableStateNonVolatile for every resource, which is what they are -- so a report
 * here means Metal and this driver disagree about a resource, and that is worth a line
 * rather than a silent buffer that fails later for no stated reason. */
- (void)hakiosPurgedNote
{
	RW_ONCE("Metal reported a purged resource on a command buffer, but "
		"nothing this driver allocates is volatile; the report is noted and the "
		"buffer is not failed\n");
}


@end

@implementation HakiosMetalRenderEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder */
	HakiosMetalRenderPipeline *_pipeline;
	id _color[8];
	/* (hakios, metal 170) the one-sample texture this pass resolves its colour attachment
	 * into, per attachment; nil when the pass asked for no resolve */
	id _resolve[8];
	unsigned _colorCount;
	float _clearColor[4];
	/* (gl1261) Metal's blend colour, -setBlendColorRed:green:blue:alpha: (encoder state,
	 * used by the BlendColor/BlendAlpha blend factors) */
	float _blendColor[4];
	BOOL _clears;
	/* (gl1150) every colour attachment's loadAction and clear colour, not only attachment 0's */
	unsigned _attachLoad[8];
	float _attachClear[8][4];
	id _depth;
	id _depthStencilState;
	float _clearDepth;
	unsigned _clearStencil;
	BOOL _clearsDepth, _clearsStencil;
	unsigned _stencilReference[2];
	float _depthRange[2];
	BOOL _hasDepthRange;
	id _vertexBuffers[RW_MAX_BUFFERS];
	NSUInteger _vertexBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentBuffers[RW_MAX_BUFFERS];
	NSUInteger _fragmentBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentTextures[RW_MAX_BUFFERS];
	id _fragmentSamplers[RW_MAX_BUFFERS];
	/* (gl1260) vertex-stage textures and samplers, which used to be dropped */
	id _vertexTextures[RW_MAX_BUFFERS];
	id _vertexSamplers[RW_MAX_BUFFERS];
	unsigned _vertexBufferCount, _fragmentBufferCount;
	unsigned _fragmentTextureCount, _fragmentSamplerCount;
	unsigned _vertexTextureCount, _vertexSamplerCount;
	BOOL _complained;
	/* (hakios) -setScissorRect:, which Metal makes encoder state and this driver used to drop */
	MTLScissorRect _scissor;
	BOOL _hasScissor;
	/* (hakios, metal drill) the pass's load action is spent by the FIRST draw that carries it:
	 * Metal clears at the beginning of the pass, and a draw after that writes over what the pass
	 * already holds rather than starting the attachment again. */
	BOOL _spentColor, _spentDepth, _spentStencil;
	unsigned _passDraws;
	/* (gl1264) the encoder's cull mode and winding; (gl1406) passed to each recorded draw */
	unsigned _cullMode, _frontFacing;
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
				  descriptor:(MTLRenderPassDescriptor *)descriptor
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;

	/* What the pass is drawing into, and whether it begins by clearing. Metal keeps this in
	 * the pass descriptor rather than in the pipeline, so it belongs to the encoder. */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		id texture = attachment != nil ? [attachment texture] : nil;

		if (texture == nil) {
			continue;
		}
		_color[i] = texture;
		_colorCount = i + 1;
		/* (gl1150) record each present colour attachment's own loadAction/clearColor */
		_attachLoad[i] = (unsigned)[attachment loadAction];
		if (_attachLoad[i] == (unsigned)MTLLoadActionClear) {
			MTLClearColor ac = [attachment clearColor];

			_attachClear[i][0] = (float)ac.red;
			_attachClear[i][1] = (float)ac.green;
			_attachClear[i][2] = (float)ac.blue;
			_attachClear[i][3] = (float)ac.alpha;
		} else {
			_attachClear[i][0] = _attachClear[i][1] = _attachClear[i][2] = _attachClear[i][3] = 0.0f;
		}
		/*
		 * A resolve is the one thing a multisample pass asks for that this driver
		 * cannot do, and it is said out loud rather than ignored. The compiler
		 * library makes multisample attachments and renders into them
		 * (docs/metal.md 10.34), but it stores what it has and resolves nothing --
		 * so for an application the one-sample texture it means to READ is the
		 * resolveTexture, and that one would come back holding whatever it held
		 * before. Silence here would read as a pass that drew nothing. The same
		 * goes for MTLStoreActionMultisampleResolve on the depth attachment, which
		 * nothing has asked for yet.
		 */
		NSUInteger store = [attachment storeAction];

		/*
		 * (hakios, metal 170) A resolve is now performed rather than refused: the
		 * attachment is a multisample texture, the resolveTexture is the one-sample
		 * texture the application reads afterwards, and -endEncoding blits one into
		 * the other (air_metal.c, rwa_texture_resolve). Metal also allows a resolve
		 * whose resolveTexture is nil -- the store action alone asks for the
		 * multisample texture to be reduced in place -- and there is nothing to
		 * reduce it into, so that case stays a sentence.
		 */
		if (store == MTLStoreActionMultisampleResolve ||
		    store == MTLStoreActionStoreAndMultisampleResolve ||
		    [attachment resolveTexture] != nil) {
			id into = [attachment resolveTexture];

			if (into == nil || ![into isKindOfClass:[HakiosMetalTexture class]]) {
				rw_print("colour attachment %u asks for a multisample resolve "
				         "(storeAction %lu) with no resolveTexture: nothing to "
				         "resolve into\n", i, (unsigned long)store);
			} else {
				_resolve[i] = into;
			}
		}
		if (i == 0 && [attachment loadAction] == MTLLoadActionClear) {
			MTLClearColor c = [attachment clearColor];

			_clearColor[0] = (float)c.red;
			_clearColor[1] = (float)c.green;
			_clearColor[2] = (float)c.blue;
			_clearColor[3] = (float)c.alpha;
			/*
			 * (hakios, metal 199) the pixel probe saw "PBGRAXm_A2Xhf -> 255 255 255"
			 * and skipping that pipeline changed nothing (metal 197/198 proved the
			 * label matched and the draw really was skipped). So the white can be this
			 * clear, spent by whichever draw comes first. Print the colour CA asks for
			 * together with the target it is asked on, then paint it magenta: a rim
			 * that turns magenta is the clear showing through, not a 9-slice.
			 */
			if (RWA_ENV("RWA_CLEARPROBE")) {
				static unsigned clear_said;
				id ctex = [attachment texture];
				unsigned cw = ctex == nil ? 0 : (unsigned)[ctex width];
				unsigned ch = ctex == nil ? 0 : (unsigned)[ctex height];

				if (clear_said < 24) {
					clear_said++;
					rw_print("clear %ux%u: %.3f %.3f %.3f %.3f\n", cw, ch,
					         (double)c.red, (double)c.green,
					         (double)c.blue, (double)c.alpha);
				}
				_clearColor[0] = 1.0f;
				_clearColor[1] = 0.0f;
				_clearColor[2] = 1.0f;
				_clearColor[3] = 1.0f;
			}
			_clears = YES;
		}
	}
	/*
	 * The depth/stencil attachment, which is two descriptors over one texture: for
	 * MTLPixelFormatDepth32Float_Stencil8 an application sets the same texture on
	 * both, and for a depth-only format it sets only the first. So whichever of the
	 * two carries a texture is the attachment, and both carrying DIFFERENT textures is
	 * refused out loud -- a Gallium framebuffer has one zsbuf, and quietly taking the
	 * depth one would drop the stencil half of what was asked for.
	 *
	 * Each aspect keeps its own load action, because the one struct Metal has behind
	 * both descriptors holds clearDepth and clearStencil separately
	 * (MTLRenderPassAttachmentDescriptorPrivate) and a pass that clears the depth and
	 * loads the stencil is an ordinary pass.
	 */
	MTLRenderPassDepthAttachmentDescriptor *za = [descriptor depthAttachment];
	MTLRenderPassStencilAttachmentDescriptor *sa = [descriptor stencilAttachment];
	id ztex = [za texture];
	id stex = [sa texture];

	if (ztex != nil && stex != nil && ztex != stex) {
		rw_print("the depth attachment and the stencil attachment are two "
		         "different textures; one texture carries both aspects here, so this "
		         "pass is encoded with neither\n");
	} else {
		_depth = ztex != nil ? ztex : stex;
		if (ztex != nil && [za loadAction] == MTLLoadActionClear) {
			_clearDepth = (float)[za clearDepth];
			_clearsDepth = YES;
		}
		if (stex != nil && [sa loadAction] == MTLLoadActionClear) {
			_clearStencil = (unsigned)[sa clearStencil];
			_clearsStencil = YES;
		}
	}
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)setRenderPipelineState:(id)state
{

	_pipeline = state;
}

/*
 * One table, two meanings, and the offset is no longer thrown away.
 *
 * Metal keeps vertex streams and the vertex stage's [[buffer(n)]] arguments in the SAME
 * table, and which an index is depends on the pipeline's vertex descriptor -- which may
 * not even be set yet when this is called. So the offset is RECORDED here and judged at
 * the draw: for a stream it is Metal's own `offset:` and goes to the library, and for a
 * buffer argument it is still unimplemented and the draw says so by name, having the
 * pipeline's own mask to tell the two apart. Dropping it here is what would draw the
 * wrong mesh out of a buffer that holds several.
 */
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		rw_print("vertex buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	_vertexBuffers[index] = buffer;
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/*
 * And the fragment stage's table, which is now the same shape as the vertex one: the
 * offset is RECORDED and judged at the draw rather than refused here.
 *
 * It used to be refused on the spot, because the contract bound whole buffers and
 * ignoring an offset would read the wrong bytes quietly. An ARGUMENT BUFFER is bound
 * through this very call with an offset of its own -- Metal lets one allocation hold many
 * encodings and the offset is which one -- and whether index n is a set or a plain buffer
 * argument is the pipeline's answer and may not be known yet when this is called. So the
 * draw decides: a set takes the offset, a buffer argument with a non-zero offset is still
 * refused there, by name.
 */
- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		rw_print("fragment buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	_fragmentBuffers[index] = buffer;
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer;

	buffer = [_commandBuffer hakiosArenaBytes:bytes length:length offset:&offset];
	if (buffer != nil) {
		[self setVertexBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer;

	buffer = [_commandBuffer hakiosArenaBytes:bytes length:length offset:&offset];
	if (buffer != nil) {
		[self setFragmentBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_fragmentTextures[index] = texture;
	if (index + 1 > _fragmentTextureCount) {
		_fragmentTextureCount = (unsigned)index + 1;
	}
}

- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_fragmentSamplers[index] = sampler;
	if (index + 1 > _fragmentSamplerCount) {
		_fragmentSamplerCount = (unsigned)index + 1;
	}
}

/*
 * The viewport, of which exactly one half is served and the other half is declined, and the
 * split is the contract's: rwa_draw carries znear and zfar and carries no rectangle, because
 * the library's draw always covers the whole attachment.
 *
 * The depth range half is not a convenience either. It is the only thing in Metal that moves
 * a quad in z through this driver -- the generated vertex stage puts all four corners at
 * clip z = 0, and Metal's NDC z starts at 0 on the near plane, so the window depth of what
 * is drawn is znear exactly. Without it every draw here would be at depth 0 and no depth
 * test could ever be measured on the device.
 *
 * The rectangle half says so once, as it did before: a viewport silently ignored draws the
 * right triangle in the wrong place.
 */
- (void)setViewport:(MTLViewport)viewport
{
	id first = _colorCount > 0 ? _color[0] : _depth;
	NSUInteger w = [first width], h = [first height];

	if ((viewport.originX != 0.0 || viewport.originY != 0.0 ||
	     (NSUInteger)viewport.width != w || (NSUInteger)viewport.height != h) &&
	    !_complained) {
		rw_print("a viewport rectangle is not implemented (asked for "
		         "%gx%g at %g,%g of a %lux%lu attachment); the draw covers the whole "
		         "attachment\n", viewport.width, viewport.height, viewport.originX,
		         viewport.originY, (unsigned long)w, (unsigned long)h);
		_complained = YES;
	}
	_depthRange[0] = (float)viewport.znear;
	_depthRange[1] = (float)viewport.zfar;
	_hasDepthRange = YES;
}
- (void)setScissorRect:(MTLScissorRect)rect
{

	/* (hakios) Metal's rule: the rectangle clips every draw until it is set again, and one that
	 * reaches past the attachment is clamped there. Kept and passed per draw; the library sets
	 * Gallium's scissor from it, which is what stops a full-screen fill meant for one damaged
	 * rectangle from painting over the layers it was not redrawing. */
	_scissor = rect;
	_hasScissor = YES;
}
- (void)setCullMode:(NSUInteger)mode                  { _cullMode = (unsigned)mode; }
- (void)setFrontFacingWinding:(NSUInteger)winding     { _frontFacing = (unsigned)winding; }
- (void)setTriangleFillMode:(NSUInteger)mode          { (void)mode; }

/* The depth/stencil state, recorded like the pipeline state: nothing runs at encode time,
 * so what a draw tests against is whatever was bound when that draw was encoded. A state
 * from another driver -- or nil, which is Metal's "no test, no write" -- is passed on as
 * nil, and the library draws with its own zeroed state, which is the same thing. */
- (void)setDepthStencilState:(id)state
{

	if (state != nil && ![state isKindOfClass:[HakiosMetalDepthStencilState class]]) {
		rw_print("this depth/stencil state is a %s and not one of ours, so "
		         "it cannot be bound; this pass draws with no depth test\n",
		         class_getName(object_getClass(state)));
		state = nil;
	}
	_depthStencilState = state;
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	_blendColor[0] = r;
	_blendColor[1] = g;
	_blendColor[2] = b;
	_blendColor[3] = a;
}

- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance
{
	struct perf_scope gl_p_scope __attribute__((cleanup(perf_scope_done), unused)) =
		{ PERF_RES_ENCODE, perf_now_ns(), 0 };
	HakiosMetalWork *work = [[HakiosMetalWork alloc] init];

	if (_pipeline == nil || (_colorCount == 0 && _depth == nil)) {
		rw_print("this draw has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "nothing to draw into");
		[work release];
		return;
	}
	/*
	 * What the contract carries in 32 bits and Metal hands over in 64. These are not
	 * limits of this driver's choosing: `index_bias` in Gallium is a signed int and
	 * instance counts there are unsigned, so a number that does not fit is a number
	 * that would be recorded as a DIFFERENT number -- a base vertex of 2^32 as 0, and
	 * an instance count of 2^32 + 3 as 3. Saying so is the only answer that is not a
	 * wrong picture.
	 */
	if (baseVertex < INT32_MIN || baseVertex > INT32_MAX || instances > UINT32_MAX ||
	    baseInstance > UINT32_MAX || count > UINT32_MAX || start > UINT32_MAX) {
		rw_print("this draw does not fit the contract's 32 bits (count %lu, "
		         "start %lu, base vertex %ld, %lu instances from %lu) and is dropped "
		         "rather than wrapped\n", (unsigned long)count, (unsigned long)start,
		         (long)baseVertex, (unsigned long)instances, (unsigned long)baseInstance);
		[work release];
		return;
	}
	/* Said at the draw and not at the pass, because it is the pipeline that knows:
	 * Metal drops a [[depth]] write when there is no depth attachment, and so does
	 * this -- but a caller measuring such a shader would otherwise be left reading a
	 * colour attachment that holds its clear value and nothing else. */
	if ([_pipeline writesDepth] && _depth == nil && !_complained) {
		rw_print("this pipeline's fragment shader stores to [[depth]] and "
		         "this pass has no depth attachment, so those writes go nowhere\n");
		_complained = YES;
	}
	work->render = _pipeline;
	work->colorCount = _colorCount;
	for (unsigned i = 0; i < _colorCount; i++) {
		work->color[i] = _color[i];
		work->attachLoad[i] = _attachLoad[i];
		for (unsigned j = 0; j < 4; j++) {
			work->attachClear[i][j] = _attachClear[i][j];
		}
	}
	work->clears = _clears && !_spentColor;
	if (work->clears) {
		_spentColor = YES;
	}
	for (unsigned i = 0; i < 4; i++) {
		work->clearColor[i] = _clearColor[i];
		work->blendColor[i] = _blendColor[i];
	}
	work->depth = _depth;
	work->depthStencilState = _depthStencilState;
	work->clearDepth = _clearDepth;
	work->clearStencil = _clearStencil;
	work->clearsDepth = _clearsDepth && !_spentDepth;
	if (work->clearsDepth) {
		_spentDepth = YES;
	}
	work->clearsStencil = _clearsStencil && !_spentStencil;
	if (work->clearsStencil) {
		_spentStencil = YES;
	}
	_passDraws++;
	work->stencilReference[0] = _stencilReference[0];
	work->stencilReference[1] = _stencilReference[1];
	work->depthRange[0] = _depthRange[0];
	work->depthRange[1] = _depthRange[1];
	work->hasDepthRange = _hasDepthRange;
	work->primitive = (unsigned)primitive;
	work->vertexStart = (unsigned)start;
	work->vertexCount = (unsigned)count;
	work->indexBuffer = indexBuffer;
	work->indexType = (unsigned)indexType;
	work->indexBufferOffset = indexOffset;
	work->baseVertex = (int)baseVertex;
	work->instanceCount = (unsigned)instances;
	work->baseInstance = (unsigned)baseInstance;
	work->hasScissor = _hasScissor;
	work->cullMode = _cullMode;
	work->frontFacing = _frontFacing;
	work->scissor[0] = (int32_t) _scissor.x;
	work->scissor[1] = (int32_t) _scissor.y;
	work->scissor[2] = (int32_t) _scissor.width;
	work->scissor[3] = (int32_t) _scissor.height;
	work->vertexBufferCount = _vertexBufferCount;
	for (unsigned i = 0; i < _vertexBufferCount; i++) {
		work->vertexBuffers[i] = _vertexBuffers[i];
		work->vertexBufferOffsets[i] = (size_t)_vertexBufferOffsets[i];
	}
	work->count = _fragmentBufferCount;
	for (unsigned i = 0; i < _fragmentBufferCount; i++) {
		work->buffers[i] = _fragmentBuffers[i];
		work->bufferOffsets[i] = (size_t)_fragmentBufferOffsets[i];
	}
	work->textureCount = _fragmentTextureCount;
	for (unsigned i = 0; i < _fragmentTextureCount; i++) {
		work->textures[i] = _fragmentTextures[i];
	}
	work->samplerCount = _fragmentSamplerCount;
	for (unsigned i = 0; i < _fragmentSamplerCount; i++) {
		work->samplers[i] = _fragmentSamplers[i];
	}
	work->vertexTextureCount = _vertexTextureCount;
	for (unsigned i = 0; i < _vertexTextureCount; i++) {
		work->vertexTextures[i] = _vertexTextures[i];
	}
	work->vertexSamplerCount = _vertexSamplerCount;
	for (unsigned i = 0; i < _vertexSamplerCount; i++) {
		work->vertexSamplers[i] = _vertexSamplers[i];
	}
	[_commandBuffer recordWork:work];
	[work release];
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:0];
}

/*
 * The rest of what MTLRenderCommandEncoder requires. Each is here for the reason the
 * device's own 44 were: a selector that is absent aborts the caller, and an application's
 * encoder sends a good many of these without thinking about it.
 *
 * The division is deliberate. A form that can be served by the single-binding path forwards
 * to it. A form that cannot be served -- the INDIRECT draws, whose whole argument list is
 * read out of a buffer the GPU may be writing -- DECLINES out loud, because drawing the
 * wrong primitives is worse than drawing none. A form that is merely state we do not vary
 * yet (store actions: we always store; residency: everything is resident) is a no-op, and
 * that is said here rather than guessed at by the next reader.
 */
- (void)setVertexBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

- (void)setFragmentBuffers:(const id *)buffers
		   offsets:(const NSUInteger *)offsets
		 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* The offset alone, which an application changes between draws out of one buffer. It is
 * the same table entry -setVertexBuffer:offset:atIndex: filled, so it is the same field:
 * for a stream the library honours it, and for a buffer argument the draw says it cannot
 * (it has the pipeline's mask and this method has not). */
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/* The same for the fragment stage, and now with the same answer as the vertex one: the
 * offset is recorded against the index already bound there, and the draw judges it. An
 * application that moves an argument buffer's offset between draws -- which is the
 * ordinary way to walk a table of encodings -- is doing nothing this driver has to
 * refuse. */
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

/* (gl1260) the vertex stage's tables, the same shape as the fragment ones above.
 * VectorKit's GlyphWithNormalHalo samples floatBufferTexture (texture 7) from its
 * vertex shader; these setters used to drop the binding, so the draw then failed
 * with "reads texture 6 and 0 textures were bound". */
- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_vertexTextures[index] = texture;
	if (index + 1 > _vertexTextureCount) {
		_vertexTextureCount = (unsigned)index + 1;
	}
}
- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexTexture:textures[i] atIndex:range.location + i];
	}
}
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index
{

	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_vertexSamplers[index] = sampler;
	if (index + 1 > _vertexSamplerCount) {
		_vertexSamplerCount = (unsigned)index + 1;
	}
}
- (void)setVertexSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)lodMin; (void)lodMax;
	[self setVertexSamplerState:sampler atIndex:index];
}
- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] atIndex:range.location + i];
	}
}
- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentTexture:textures[i] atIndex:range.location + i];
	}
}
- (void)setFragmentSamplerState:(id)sampler
		    lodMinClamp:(float)lodMin
		    lodMaxClamp:(float)lodMax
			atIndex:(NSUInteger)index
{
	(void)lodMin; (void)lodMax;
	[self setFragmentSamplerState:sampler atIndex:index];
}
- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
	  baseInstance:(NSUInteger)base
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:base];
}

/*
 * Indexed drawing, which is what every drawing call in a real application is. All three
 * direct forms are one call here, because that is what they are in Metal: the shorter two
 * are the longest with instanceCount 1, baseVertex 0 and baseInstance 0, and Metal's own
 * header documents them that way (the parameter lists are identical as far as they go).
 *
 * Nothing is checked here except what the LIBRARY cannot check: that there is an index
 * buffer at all, and that it is one of ours (its Gallium resource is what the draw needs,
 * and a buffer allocated on the kernel path has none -- -mesaBuffer is nil for it, and
 * nil in the draw would read as "not indexed", which is the vertices in the wrong order).
 * The index type, the offset against the index size, the count against the buffer's
 * length and the indices against the quad are all refused BY NAME in air_metal.c, and
 * that refusal reaches the application as the command buffer's NSError, with the numbers
 * in it. Two readers of the same rule is how the two drift apart.
 */
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
		   baseVertex:(NSInteger)baseVertex
		 baseInstance:(NSUInteger)baseInstance
{
	if (buffer == nil) {
		rw_print("an indexed draw with no index buffer is refused rather "
		         "than drawn as if the indices were 0, 1, 2, ...\n");
		return;
	}
	[self recordDraw:primitive vertexStart:0 count:count indexBuffer:buffer
		indexType:type indexOffset:offset baseVertex:baseVertex
	    instanceCount:instances baseInstance:baseInstance];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset instanceCount:1
			 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset
		      instanceCount:instances baseVertex:0 baseInstance:0];
}

/*
 * The INDIRECT forms, which were absent from this class altogether until now -- and
 * absent is the one answer that aborts the application, with our class's name on the
 * selector (10.1). They are the fourth -drawIndexedPrimitives: overload and the second
 * -drawPrimitives:, and what they ask for is the draw's whole argument list out of a
 * buffer: MTLDrawPrimitivesIndirectArguments and MTLDrawIndexedPrimitivesIndirect-
 * Arguments, five 32-bit words at an offset.
 *
 * They decline, and the reason is not that the words are hard to read -- the processor
 * can read them, this buffer is mapped. It is that the point of an indirect draw is a
 * count the GPU writes, and this library validates an indexed draw ON THE PROCESSOR
 * before it makes it: the index count against the buffer's length, the indices against
 * the quad. A count read here would be the count at encode time and not the one the GPU
 * will have written, so what came out would be a picture of the wrong number of
 * primitives -- and it would read as a result.
 *
 * Nothing in Metal makes this unreachable for an application, so this says so out loud
 * rather than drawing nothing silently.
 */
- (void)drawPrimitives:(NSUInteger)primitive
	indirectBuffer:(id)indirectBuffer
  indirectBufferOffset:(NSUInteger)offset
{
	rw_print("an indirect draw is not implemented (the argument list would "
	         "be read on the processor at encode time, and the GPU may not have written it "
	         "yet), so this draw is refused rather than drawn from the wrong count\n");
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
	       indirectBuffer:(id)indirectBuffer
	 indirectBufferOffset:(NSUInteger)indirectOffset
{
	[self drawPrimitives:primitive indirectBuffer:indirectBuffer
	       indirectBufferOffset:indirectOffset];
}

/* Raster state the contract does not carry yet. Collected here with one line each so that
 * the next person can see at a glance what the draw ignores. */
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	if (count > 1 && !_complained) {
		rw_print("%lu viewports are not implemented; the first one is "
		         "taken\n", (unsigned long)count);
		_complained = YES;
	}
	if (count >= 1 && viewports != NULL) {
		[self setViewport:viewports[0]];
	}
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	(void)rects; (void)count;
}
/* MTLDepthClipModeClip is what the library's rasterizer state does (depth_clip_near and
 * _far are both on); MTLDepthClipModeClamp, which keeps a primitive outside the depth range
 * and clamps its z instead, is a different picture and the contract has nowhere to ask for
 * it. Said once rather than ignored. */
- (void)setDepthClipMode:(NSUInteger)mode
{
	if (mode != MTLDepthClipModeClip && !_complained) {
		rw_print("MTLDepthClipModeClamp is not implemented; this pass clips "
		         "against the depth range instead of clamping to it\n");
		_complained = YES;
	}
}
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp
{
	(void)bias; (void)scale; (void)clamp;
}
/* The stencil reference, which Metal keeps on the encoder and not in the state object, so
 * it is recorded with the draw like the clear colour. */
- (void)setStencilReferenceValue:(uint32_t)value
{
	_stencilReference[0] = value;
	_stencilReference[1] = value;
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
	_stencilReference[0] = front;
	_stencilReference[1] = back;
}
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset
{
	(void)mode; (void)offset;
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const void *)mappings
{
	(void)count; (void)mappings;
}

/*
 * We always store what was drawn, so these record nothing; saying it here is cheaper than
 * leaving the next reader to wonder whether a discarded attachment would be honoured.
 *
 * That is now also true of the depth attachment, and there it is more than tidiness: the
 * only thing MTLStoreActionDontCare permits that storing does not is leaving the contents
 * undefined, so keeping them is a superset of every store action Metal has. A pass whose
 * depth the next pass reads back therefore works whichever action it asked for -- and the
 * depth test inside one pass never depended on this at all.
 */
- (void)setColorStoreAction:(NSUInteger)action atIndex:(NSUInteger)index
{
	(void)action; (void)index;
}
- (void)setDepthStoreAction:(NSUInteger)action                 { (void)action; }
- (void)setStencilStoreAction:(NSUInteger)action               { (void)action; }
- (void)setColorStoreActionOptions:(NSUInteger)options atIndex:(NSUInteger)index
{
	(void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(NSUInteger)options         { (void)options; }
- (void)setStencilStoreActionOptions:(NSUInteger)options       { (void)options; }

/* Residency: every allocation here is resident for its lifetime, so there is nothing to
 * make resident. */
/*
 * RESIDENCY, which on this driver is nothing to arrange, and that is worth saying rather
 * than implementing in silence.
 *
 * In Metal these calls exist because an argument buffer holds raw handles: the GPU reads
 * them, so the resources they name have to be made resident separately. Here every member
 * of every set is bound explicitly from the encoder's record (air_metal.h), so a resource
 * that is encoded is bound and a resource that is not encoded is a refusal at the draw --
 * there is no third state for residency to be about. What the application still owes is
 * what Metal makes it owe: keeping the resource alive, and this driver turns a resource
 * destroyed after it was encoded into a sentence rather than a read of freed memory.
 */
- (void)useResource:(id)resource usage:(NSUInteger)usage stages:(NSUInteger)stages
{
	(void)resource; (void)usage; (void)stages;
}
- (void)useResource:(id)resource usage:(NSUInteger)usage
{
	(void)resource; (void)usage;
	RW_ONCE("-useResource: is a no-op here: every member of an argument "
		"buffer is bound explicitly from what the encoder recorded, so there is no "
		"residency to arrange and no handle for the GPU to follow\n");
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	(void)resources; (void)count; (void)usage;
}
- (void)useResources:(const id *)resources
	       count:(NSUInteger)count
	       usage:(NSUInteger)usage
	      stages:(NSUInteger)stages
{
	(void)resources; (void)count; (void)usage; (void)stages;
}
- (void)useHeap:(id)heap
{
	(void)heap;
	RW_ONCE("-useHeap: is a no-op here, for -useResource:'s reason, and "
		"this driver has no heaps to make resident in any case\n");
}
- (void)useHeap:(id)heap stages:(NSUInteger)stages             { (void)heap; (void)stages; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count     { (void)heaps; (void)count; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count stages:(NSUInteger)stages
{
	(void)heaps; (void)count; (void)stages;
}

/*
 * THE REST OF WHAT <MTLRenderCommandEncoder> AND <MTLRenderCommandEncoderSPI> REQUIRE.
 *
 * 125 + 34 required methods between them, read out of the cache rather than the runtime
 * (MTLRenderCommandEncoderSPI is declared in AGXMetalA11.bundle, so no process on this
 * phone has it; tools/metal/owes.py does the subtraction). 48 of them had no answer
 * anywhere in this chain before this section, and an answer is the difference between a
 * daemon that keeps running and one launchd restarts for ever.
 *
 * Each one either serves, or refuses and says so once. Nothing here claims.
 */

/* Served, by forwarding: Metal's own shorthands for what this encoder already does. */
- (void)setFragmentTexture:(id)texture
	   atTextureIndex:(NSUInteger)textureIndex
	     samplerState:(id)sampler
	   atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setFragmentTexture:texture atIndex:textureIndex];
	[self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setFragmentSamplerStates:(const id *)samplers
		    lodMinClamps:(const float *)lodMin
		    lodMaxClamps:(const float *)lodMax
		       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] lodMinClamp:lodMin[i]
				  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
- (void)setVertexSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] lodMinClamp:lodMin[i]
				lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
/* The SPI spelling of -setDepthClipMode:, which already says what it cannot do. */
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:mode]; }

/*
 * Served by construction, which is a different thing from ignored.
 *
 * A barrier and a fence both say "do not start this until that has finished". Everything
 * this driver submits goes to the kernel's single msm ring in the order it was committed,
 * and a command buffer's recorded work runs inside one -commit; there is no second queue
 * and no reordering, so the ordering a barrier asks for is already the only ordering there
 * is. If that ever stops being true -- a second ring, or work submitted from -endEncoding
 * -- these stop being correct, which is why it is written down here and not assumed.
 */
- (void)memoryBarrierWithScope:(NSUInteger)scope
		   afterStages:(NSUInteger)after
		  beforeStages:(NSUInteger)before
{
	(void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id *)resources
			     count:(NSUInteger)count
		       afterStages:(NSUInteger)after
		      beforeStages:(NSUInteger)before
{
	(void)resources; (void)count; (void)after; (void)before;
}
- (void)textureBarrier { }
- (void)updateFence:(id)fence afterStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}
- (void)waitForFence:(id)fence beforeStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}

/* Answers about this pass, and they are answers rather than placeholders: the attachments
 * are real textures in real memory (nothing memoryless), and there is no tile pipeline at
 * all, so there is no tile size to report. Zero is the only honest number for a feature
 * that does not exist -- a plausible 32x32 would be a claim, and the device already answers
 * no to every tile-shading query, so a caller that asks this has already been told. */
- (BOOL)isMemorylessRender { return NO; }
- (NSUInteger)tileWidth    { return 0; }
- (NSUInteger)tileHeight   { return 0; }

/* Refused, each with its name in the log once.
 *
 * Tessellation: the library has no tessellator, so a patch draw records nothing. Said out
 * loud because a draw that silently does nothing is the one failure this driver has already
 * paid for twice (docs/metal.md 10.21, 10.26). */
- (void)hakiosNoTessellation
{
	RW_ONCE("tessellation is not implemented; this patch draw records "
		"nothing\n");
}
- (void)drawPatches:(NSUInteger)controlPoints
	 patchStart:(NSUInteger)start
	 patchCount:(NSUInteger)count
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
      instanceCount:(NSUInteger)instances
       baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)start; (void)count; (void)indexBuffer; (void)offset;
	(void)instances; (void)baseInstance;
	[self hakiosNoTessellation];
}
- (void)drawPatches:(NSUInteger)controlPoints
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
     indirectBuffer:(id)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)indirectBuffer;
	(void)indirectOffset;
	[self hakiosNoTessellation];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
		patchStart:(NSUInteger)start
		patchCount:(NSUInteger)count
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	     instanceCount:(NSUInteger)instances
	      baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)start; (void)count; (void)indexBuffer; (void)offset;
	(void)controlPointBuffer; (void)controlPointOffset; (void)instances;
	(void)baseInstance;
	[self hakiosNoTessellation];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	    indirectBuffer:(id)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)controlPointBuffer;
	(void)controlPointOffset; (void)indirectBuffer; (void)indirectOffset;
	[self hakiosNoTessellation];
}
- (void)setTessellationFactorBuffer:(id)buffer
			     offset:(NSUInteger)offset
		     instanceStride:(NSUInteger)stride
{
	(void)buffer; (void)offset; (void)stride;
	[self hakiosNoTessellation];
}
- (void)setTessellationFactorScale:(float)scale
{
	(void)scale;
	[self hakiosNoTessellation];
}

/* Indirect command buffers: a buffer of commands the GPU reads for itself. The device
 * answers no to every indirect-command-buffer query, so this is a path a correct caller
 * does not take; the draws in it would be lost silently if it did. */
- (void)hakiosNoIndirectCommands
{
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self hakiosNoIndirectCommands];
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	[self hakiosNoIndirectCommands];
}

/* Tile shading and imageblocks: a whole second pipeline kind (a tile function that runs over
 * the pass's imageblock), which this driver does not have. Every binding of it is refused
 * together, because one of them answering and the rest not would be worse than all of them
 * refusing: a tile dispatch would then run with half its bindings. */
- (void)hakiosNoTileShading
{
	RW_ONCE("tile shading and imageblocks are not implemented; this tile "
		"binding or dispatch is dropped\n");
}
- (void)dispatchThreadsPerTile:(MTLSize)size
{
	(void)size;
	[self hakiosNoTileShading];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length
			    offset:(NSUInteger)offset
			   atIndex:(NSUInteger)index
{
	(void)length; (void)offset; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self hakiosNoTileShading];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self hakiosNoTileShading];
}
- (void)setTileSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self hakiosNoTileShading];
}

/* Function tables: pointers to shader functions, which an AIR module of ours never names
 * and the device answers no to (no ray tracing, no function pointers). A table bound here
 * would be a table a shader cannot call. */
- (void)hakiosNoFunctionTables
{
	RW_ONCE("visible and intersection function tables are not implemented; "
		"this binding is dropped\n");
}
- (void)setVertexVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setVertexVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setTileVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setTileVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setVertexIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setVertexIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setFragmentIntersectionFunctionTables:(const id *)tables
			      withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setTileIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setTileIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}

/* A line width other than 1 would change the picture, so it is said; the rasterizer this
 * driver drives has one width. */
- (void)setLineWidth:(float)width
{
	if (width != 1.0f) {
		RW_ONCE("a line width of %g is not implemented; lines are one "
			"pixel wide\n", (double)width);
	}
}

/* Vertex amplification: one vertex shader run writing several positions (what stereo
 * rendering uses). The device answers 1 to -supportsVertexAmplificationCount:, so the only
 * mode a correct caller sets is the one that amplifies nothing. */
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value
{
	if (value > 1) {
		RW_ONCE("vertex amplification to %lu views is not implemented; "
			"this pass draws one\n", (unsigned long)value);
	}
	(void)mode;
}

/* Counter sampling: the device has no counter sets (every query answers nil or zero), so
 * there is no sample buffer this could write into. */
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;
}

/*
 * MESH AND OBJECT STAGE BINDINGS, AND WHY THEY ARE HERE AT ALL.
 *
 * These 26 are not missing from the chain: _MTLCommandEncoder has an entry for every one of
 * them. Each entry is one of Apple's ABSTRACT methods -- a body that calls
 * doesNotRecognizeSelector: -- and that is the trap docs/metal.md 10.1 was written about:
 * `respondsToSelector:` answers YES, the method list lists it, and the abort when it is
 * called names the RECEIVER, so the log would read "-[HakiosMetalRenderEncoder
 * setMeshTexture:atIndex:]: unrecognized selector" and send the next reader looking for a
 * method that is not the problem. An entry in a method table is not behaviour, and the only
 * way to tell these apart from working methods is to read the bodies out of the cache
 * (tools/metal/protometh.py --verdicts, which found exactly 28 of them under this driver's
 * classes: these, -commitWithDeadline: and -setThreadgroupPackingDisabled:).
 *
 * A mesh pipeline is two stages before the fragment one -- an object stage that decides how
 * much geometry to make and a mesh stage that makes it. This driver compiles a vertex and a
 * fragment function and nothing else, and the device answers no when asked whether mesh
 * shaders are supported, so there is no stage for any of this to bind to. They are refused
 * together for the same reason the tile bindings are: half of a stage's bindings arriving
 * would be worse than none.
 */
- (void)hakiosNoMeshStages
{
	RW_ONCE("mesh and object shader stages are not implemented (the device "
		"answers no to them); this binding is dropped\n");
}
- (void)setObjectBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectBytes:(const void *)bytes
		length:(NSUInteger)length
	       atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)length; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setObjectIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
- (void)setMeshIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoMeshStages];
}
/*
 * The last four of the mesh group are OPTIONAL members of <MTLRenderCommandEncoderSPI>, and
 * optional is the worse case rather than the lighter one: an optional method is the one
 * Apple asks about with respondsToSelector: before sending it, and an abstract entry in
 * _MTLCommandEncoder makes that question answer YES. So the probe passes, the call goes
 * out, and the abort names our class for a method we were never asked to have. Overriding
 * them turns the yes into a yes that is true.
 */
- (void)setMeshIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setMeshAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self hakiosNoMeshStages];
}
- (void)setObjectAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self hakiosNoMeshStages];
}

/* A split handler is called when Metal splits one render pass into several submissions,
 * which this driver never does: a pass is one draw list and one submission. */
- (void)addSplitHandler:(void (^)(id, NSUInteger, NSUInteger))handler
{
	(void)handler;
	RW_ONCE("a render-pass split handler was installed; this driver never "
		"splits a pass, so it will not be called\n");
}

/*
 * Ending a pass is Apple's bookkeeping, and this override used to skip it.
 * `_MTLCommandEncoder` RETAINS the command buffer in -initWithCommandBuffer: -- the
 * designated initialiser this driver sends to super -- and releases it in exactly one place,
 * the tail of its own -endEncoding (0x181a1f4a8: `objc_release(_commandBuffer);
 * _commandBuffer = nil`). An override that does nothing leaves that ivar set, and Apple's
 * -dealloc checks it:
 *
 *   0x181a1e5f4  cbz x8, +124      ; _commandBuffer nil -> nothing to say
 *   0x181a1e610  MTLReportFailure(0, "-[_MTLCommandEncoder dealloc]", 131,
 *                                 @"Command encoder released without endEncoding")
 *
 * and MTLReportFailure here is an abort(). That is the whole of logs/214841-run.log: that
 * line 86 times and 43 aborts of backboardd, one every ten seconds, all from
 * CA::OGL::MetalContext::warmup_shaders -- which for each attachment combination it warms
 * opens a render encoder, ends it immediately, and pops the autorelease pool it made it in
 * (0x188476304, 0x188476308, then the pop whose return address is +1064). So every warmed
 * pass cost one abort. It also leaked a retain on every command buffer any encoder touched,
 * which is the quieter half of the same mistake.
 *
 * So the superclass is called, and what that runs for us is measured rather than hoped --
 * every step is Apple's own code, and the long middle of the function is skipped:
 *
 *   [_commandBuffer executeSynchronizationNotifications:1]   real; our list is empty
 *   [_commandBuffer setCurrentCommandEncoder:nil]            real; an ivar write
 *   _isProgressTrackingEncoder is 0, so no short cut through, and then
 *   [_commandBuffer errorOptions] with bit 0 clear jumps straight to the tail
 *   objc_release(_commandBuffer); _commandBuffer = nil
 *
 * Calling it twice is safe: the second time every message goes to a nil ivar and the release
 * is a release of nil. The one branch not taken is framework-assisted error tracking
 * (`errorOptions` bit 0, MTLCommandBufferErrorOptionEncoderExecutionStatus): it would build
 * an `_MTLCommandBufferEncoderInfo` and ask this encoder -getDriverUniqueID, which is a
 * one-instruction forward to -globalTraceObjectID. Nothing here turns that option on, and if
 * something ever does, that selector is where to look.
 *
 * What this deliberately does NOT do is seal the encoder. Metal calls encoding after
 * -endEncoding undefined, and this driver would still record it; refusing that is separate
 * work and nothing has asked for it.
 */
- (void)endEncoding
{
	/* (gl1419) A pass whose load actions clear and which records no draw never
	 * reached rwa_render_draw, which is the only place a clear used to be carried:
	 * a clear-only Metal pass (WebGL gl.clear with no draw in the same pass) left
	 * the attachments holding whatever they had. Record the clear as its own work
	 * so commit runs it in pass order, before any resolve of this pass. */
	if ((_clears && !_spentColor) || (_clearsDepth && !_spentDepth) ||
	    (_clearsStencil && !_spentStencil)) {
		HakiosMetalWork *cw = [[HakiosMetalWork alloc] init];

		cw->isClearOnly = YES;
		cw->colorCount = _colorCount;
		for (unsigned i = 0; i < _colorCount && i < 8; i++)
			cw->color[i] = _color[i];
		if (_clears && !_spentColor) {
			cw->clears = YES;
			for (unsigned j = 0; j < 4; j++)
				cw->clearColor[j] = _clearColor[j];
			_spentColor = YES;
		}
		cw->depth = _depth;
		if (_clearsDepth && !_spentDepth) {
			cw->clearsDepth = YES;
			cw->clearDepth = _clearDepth;
			_spentDepth = YES;
		}
		if (_clearsStencil && !_spentStencil) {
			cw->clearsStencil = YES;
			cw->clearStencil = _clearStencil;
			_spentStencil = YES;
		}
		[_commandBuffer recordWork:cw];
		[cw release];
	}
	/* (gl1263) THE RESOLVES ARE RECORDED, NOT RUN HERE. A draw is only recorded into
	 * the command buffer's _work during encoding and runs at -commit, so calling
	 * rwa_texture_resolve here (as this did until gl1262) resolved the multisample
	 * texture BEFORE any of the pass's draws had run -- every VectorKit pass got the
	 * stale previous content. Queue the resolve as a work item after the draws it
	 * belongs to, so commit runs draws then resolve in recording order. */
	for (unsigned i = 0; i < _colorCount && i < 8; i++) {
		HakiosMetalWork *w;

		if (_resolve[i] == nil ||
		    ![_color[i] isKindOfClass:[HakiosMetalTexture class]])
			continue;
		if (mesa.texture_resolve == NULL) {
			RW_ONCE("this library has no rwa_texture_resolve, so a multisample pass "
				"cannot be resolved\n");
			break;
		}
		w = [[HakiosMetalWork alloc] init];
		w->isResolve = YES;
		w->blitA = _resolve[i];
		w->blitB = _color[i];
		[_commandBuffer recordWork:w];
		[w release];
	}
	[super endEncoding];
}

@end

@implementation HakiosMetalComputeEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
	HakiosMetalComputePipeline *_pipeline;
	id _buffers[RW_MAX_BUFFERS];
	NSUInteger _offsets[RW_MAX_BUFFERS];
	id _textures[RW_MAX_BUFFERS];
	id _samplers[RW_MAX_BUFFERS];
	unsigned _highest, _highestTexture, _highestSampler;
	BOOL _complained;
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
{
	/* the initialiser IOGPUMetalCommandEncoder sends to super (0x1ec171d14 -> 0x181a1ee6c) */
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

- (void)setComputePipelineState:(id)state
{
	_pipeline = state;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* The offset is RECORDED and judged at the dispatch, as the render encoder's is.
	 * An argument buffer is bound through this call with an offset of its own -- which
	 * encoding in that buffer to read -- and a plain buffer argument with one is an
	 * application packing several blocks into an allocation, which is served: the
	 * library takes a `constant` binding at any offset (uploading the block when the
	 * GPU cannot fetch from that offset) and refuses a `device` one the GPU cannot
	 * fetch from, by name, where the shader's own address space is in hand. */
	_buffers[index] = buffer;
	_offsets[index] = offset;
	if (index + 1 > _highest) {
		_highest = (unsigned)index + 1;
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("texture index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	_textures[index] = texture;
	if (index + 1 > _highestTexture) {
		_highestTexture = (unsigned)index + 1;
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("sampler index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	_samplers[index] = sampler;
	if (index + 1 > _highestSampler) {
		_highestSampler = (unsigned)index + 1;
	}
}

/* Metal lets a binding narrow the sampler's lod range. The compiler library takes the range
 * when the sampler is made, so honouring it here would need a second sampler object; until
 * it does, saying nothing would silently sample the wrong level. */
- (void)setSamplerState:(id)sampler
	    lodMinClamp:(float)lodMin
	    lodMaxClamp:(float)lodMax
		atIndex:(NSUInteger)index
{
	if (!_complained && (lodMin != 0.0f || lodMax < 1000.0f)) {
		rw_print("a per-binding lod clamp (%g..%g) is not implemented; the "
		         "sampler's own range is used instead\n", (double)lodMin, (double)lodMax);
		_complained = YES;
	}
	[self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/* Metal's own shorthand for small constant data; it is a buffer here, because that is what
 * the shader's binding is. */
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [_commandBuffer hakiosArenaBytes:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
{
	HakiosMetalWork *work = [[HakiosMetalWork alloc] init];

	if (_pipeline == nil || _complained) {
		rw_print("this dispatch has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "a binding this driver refused");
		[work release];
		return;
	}
	work->pipeline = _pipeline;
	work->count = _highest;
	work->textureCount = _highestTexture;
	work->samplerCount = _highestSampler;
	for (unsigned i = 0; i < _highest; i++) {
		work->buffers[i] = _buffers[i];
		work->bufferOffsets[i] = (size_t)_offsets[i];
	}
	for (unsigned i = 0; i < _highestTexture; i++) {
		work->textures[i] = _textures[i];
	}
	for (unsigned i = 0; i < _highestSampler; i++) {
		work->samplers[i] = _samplers[i];
	}
	work->groups[0] = (unsigned)groups.width;
	work->groups[1] = (unsigned)groups.height;
	work->groups[2] = (unsigned)groups.depth;
	work->size[0] = (unsigned)size.width;
	work->size[1] = (unsigned)size.height;
	work->size[2] = (unsigned)size.depth;
	[_commandBuffer recordWork:work];
	[work release];
}

/* Metal counts threads here and threadgroups above; the division is Metal's own, and a
 * grid that does not divide evenly is refused rather than rounded, because rounding runs
 * threads the application did not ask for. */
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups;

	if (size.width == 0 || size.height == 0 || size.depth == 0 ||
	    threads.width % size.width != 0 || threads.height % size.height != 0 ||
	    threads.depth % size.depth != 0) {
		rw_print("%lux%lux%lu threads do not divide into groups of "
		         "%lux%lux%lu, and this driver does not have the partial-group support "
		         "that would need\n", (unsigned long)threads.width,
		         (unsigned long)threads.height, (unsigned long)threads.depth,
		         (unsigned long)size.width, (unsigned long)size.height,
		         (unsigned long)size.depth);
		return;
	}
	groups.width = threads.width / size.width;
	groups.height = threads.height / size.height;
	groups.depth = threads.depth / size.depth;
	[self dispatchThreadgroups:groups threadsPerThreadgroup:size];
}

- (void)useResource:(id)resource usage:(NSUInteger)usage { (void)resource; (void)usage; }
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	(void)resources; (void)count; (void)usage;
}
- (void)memoryBarrierWithScope:(NSUInteger)scope { (void)scope; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)length; (void)index;   /* only what the shader declares is given, for now */
}

/*
 * THE REST OF WHAT <MTLComputeCommandEncoder> AND <MTLComputeCommandEncoderSPI> REQUIRE:
 * 20 methods that had no answer in this chain, each of which was an abort waiting for the
 * first daemon to encode a kernel. Counted by tools/metal/owes.py off the cache, because
 * MTLComputeCommandEncoderSPI is declared in AGXMetalA11.bundle and is in no process here.
 */

/* Served, by forwarding to the singular form -- which is where this driver's refusal of a
 * non-zero buffer offset already lives, so a plural bind inherits it instead of slipping
 * past it. */
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* Metal's rule is that this moves a buffer that is already bound at that index, so
	 * with nothing bound there is nothing to move -- and binding nil here would add an
	 * empty slot to the dispatch's count and make it complain about a buffer nobody
	 * asked for. */
	if (_buffers[index] != nil) {
		[self setBuffer:_buffers[index] offset:offset atIndex:index];
	}
}
- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}
- (void)setSamplerStates:(const id *)samplers
	    lodMinClamps:(const float *)lodMin
	    lodMaxClamps:(const float *)lodMax
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] lodMinClamp:lodMin[i]
			  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}

/* Served by construction: one ring, one submission per command buffer, in commit order, so
 * the ordering a barrier or a fence asks for is the only ordering there is. Residency is
 * the same answer as on the render encoder: every allocation is resident for its lifetime. */
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
}
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)useHeap:(id)heap       { (void)heap; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;   /* the device has no counter sets */
}

/* Declined: there is no debug information for a kernel of ours. nil is what Metal's own
 * driver returns when a pipeline was not built with it, so the caller has this path. */
- (id)newKernelDebugInfo { return nil; }

/* Declined, and each says its name once. An indirect dispatch reads its grid out of GPU
 * memory, which means the size is not known when the command is recorded -- this driver
 * records sizes, so there is nothing to record. A dispatch that vanishes without a word is
 * the worst outcome available, hence the line. */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer
			  indirectBufferOffset:(NSUInteger)offset
			 threadsPerThreadgroup:(MTLSize)size
{
	(void)buffer; (void)offset; (void)size;
	RW_ONCE("an indirect dispatch is not implemented (the grid lives in GPU "
		"memory and this driver records the grid); this dispatch is dropped\n");
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	RW_ONCE("indirect command buffers are not implemented; the commands in "
		"this one are not executed\n");
}
/* The stage-in region is for a kernel whose arguments arrive as [[stage_in]] -- the
 * non-uniform-grid feature. Nothing in the AIR this driver compiles declares one. */
- (void)hakiosNoStageIn
{
	RW_ONCE("a kernel stage-in region is not implemented; the dispatch "
		"covers the whole grid it was given\n");
}
- (void)setStageInRegion:(MTLRegion)region
{
	(void)region;
	[self hakiosNoStageIn];
}
- (void)setStageInRegionWithIndirectBuffer:(id)buffer
		      indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	[self hakiosNoStageIn];
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	(void)width; (void)height;
	RW_ONCE("imageblocks are not implemented; this kernel's imageblock "
		"size is ignored\n");
}
/* An entry for this exists in _MTLCommandEncoder and it is one of Apple's abstract ones
 * (tools/metal/protometh.py --verdicts), so inheriting it is an abort rather than a
 * default. It is a hint about how the hardware packs threadgroups together; the compiler
 * library decides that for itself and there is nothing here to turn off. */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)hakiosNoFunctionTables
{
	RW_ONCE("visible and intersection function tables are not implemented; "
		"this binding is dropped\n");
}
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}
- (void)setIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self hakiosNoFunctionTables];
}
- (void)setIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self hakiosNoFunctionTables];
}

/* The same as the render encoder's, for the same measured reason: the superclass retains the
 * command buffer in the initialiser and releases it only here, and its -dealloc aborts on an
 * encoder released without this. Nothing has deallocated a compute encoder of ours on the
 * phone yet -- the one that aborted 43 times was the render one, out of warmup_shaders -- so
 * this half is the same fix made before it is measured, not after. */
- (void)endEncoding
{
	[super endEncoding];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLBlitCommandEncoder (gl1191).
 *
 * CoreAnimation asks for this during its backdrop/animation passes and logs
 * "[Metal] Unable to start blit command encoder" when the command buffer returns nil.
 * The blit methods only RECORD a work item here; the commit loop runs it in order with
 * the draws through the library's texture read/write calls (which flush queued panfrost
 * draws first).  The log names each copy while the fix is being verified.
 * ---------------------------------------------------------------------------------------
 */
static unsigned
rwa_blit_bytes_per_pixel(NSUInteger fmt)
{
	switch (fmt) {
	case 1:    /* A8Unorm */
	case 10:   /* R8Unorm */
	case 12:   /* R8Snorm */
	case 13:   /* R8Uint */
	case 14:   /* R8Sint */
		return 1;
	case 30:   /* RG8Unorm */
	case 32:   /* RG8Snorm */
	case 20:   /* R16Unorm */
	case 22:   /* R16Float */
		return 2;
	case 70:   /* RGBA8Unorm */
	case 71:   /* RGBA8Unorm_sRGB */
	case 80:   /* BGRA8Unorm */
	case 81:   /* BGRA8Unorm_sRGB */
	case 552:  /* BGR10A2Unorm */
	case 553:
	case 100:  /* RGB10A2Unorm */
	case 110:  /* RGBA16Unorm */
	case 112:  /* RGBA16Snorm */
		return 4;
	case 115:  /* RGBA16Float */
		return 8;
	default:
		return 0;
	}
}

static void
rwa_blit_texture_copy(HakiosMetalTexture *src, NSUInteger srcSlice, NSUInteger srcLevel,
		      MTLOrigin srcOrigin, MTLSize size, HakiosMetalTexture *dst,
		      NSUInteger dstSlice, NSUInteger dstLevel, MTLOrigin dstOrigin,
		      const char *what)
{
	unsigned bpp = rwa_blit_bytes_per_pixel([src pixelFormat]);
	unsigned dbpp = rwa_blit_bytes_per_pixel([dst pixelFormat]);
	unsigned w = (unsigned) size.width, h = (unsigned) size.height, d = (unsigned) size.depth;
	unsigned char *tmp;
	char why[256] = { 0 };

	if (bpp == 0 || bpp != dbpp) {
		RW_ONCE("blit %s: pixel formats %lu -> %lu are not a plain same-size copy\n",
			what, (unsigned long) [src pixelFormat], (unsigned long) [dst pixelFormat]);
		return;
	}
	if (w == 0 || h == 0 || d == 0) {
		RW_ONCE("blit %s: empty region\n", what);
		return;
	}
	if (d > 64 || (size_t) w * h * bpp > (size_t) 64 * 1024 * 1024) {
		RW_ONCE("blit %s: region %ux%ux%u is too large for the CPU copy path\n",
			what, w, h, d);
		return;
	}
	/* (gl1300) the GPU copy first: no finish/wait, no processor readback or upload */
	if (mesa.texture_copy != NULL && [src pixelFormat] == [dst pixelFormat]) {
		const unsigned so[3] = { (unsigned) srcOrigin.x, (unsigned) srcOrigin.y,
					 (unsigned) srcOrigin.z };
		const unsigned dof[3] = { (unsigned) dstOrigin.x, (unsigned) dstOrigin.y,
					  (unsigned) dstOrigin.z };
		const unsigned sz[3] = { w, h, d };
		char gwhy[256] = { 0 };

		[src hakiosRefreshYUVIfNeeded];
		if (mesa.texture_copy([dst mesaTexture], (unsigned) dstLevel, (unsigned) dstSlice,
		                      dof, [src mesaTexture], (unsigned) srcLevel,
		                      (unsigned) srcSlice, so, sz, gwhy, sizeof(gwhy)) == 0) {
			perf_record_blit_copy(1, (uint64_t) w * h * bpp * d);
			[dst hakiosMarkSurfaceDirty];
			return;
		}
		RW_ONCE("blit %s: the GPU copy refused (%s); falling back to the processor\n",
		    what, gwhy);
		perf_record_blit_refuse(gwhy);
	}
	tmp = malloc((size_t) w * h * bpp);
	if (tmp == NULL) {
		RW_ONCE("blit %s: out of memory for a %ux%u copy\n", what, w, h);
		return;
	}
	for (unsigned z = 0; z < d; z++) {
		unsigned so[3] = { (unsigned) srcOrigin.x, (unsigned) srcOrigin.y,
				   (unsigned) srcOrigin.z + z };
		unsigned dof[3] = { (unsigned) dstOrigin.x, (unsigned) dstOrigin.y,
				    (unsigned) dstOrigin.z + z };
		unsigned sz[3] = { w, h, 1 };

		[src hakiosRefreshYUVIfNeeded];
		if (mesa.texture_read([src mesaTexture], (unsigned) srcLevel, (unsigned) srcSlice,
				      so, sz, tmp, 0, why, sizeof(why)) != 0) {
			RW_ONCE("blit %s: reading the source refused: %s\n", what, why);
			break;
		}
		if (mesa.texture_write([dst mesaTexture], (unsigned) dstLevel,
				       (unsigned) dstSlice, dof, sz, tmp, 0, why,
				       sizeof(why)) != 0) {
			RW_ONCE("blit %s: writing the destination refused: %s\n", what, why);
			break;
		}
	}
	free(tmp);
	perf_record_blit_copy(0, (uint64_t) w * h * bpp * d);
	[dst hakiosMarkSurfaceDirty];
}

static void *
rwa_blit_buffer_ptr(id buffer, NSUInteger offset, NSUInteger length)
{
	HakiosMetalBuffer *b;
	unsigned char *base;

	if (buffer == nil || ![buffer isKindOfClass:[HakiosMetalBuffer class]])
		return NULL;
	b = (HakiosMetalBuffer *) buffer;
	base = (unsigned char *) [b hakiosContents];
	if (base == NULL || offset > [b hakiosLength] || length > [b hakiosLength] - offset)
		return NULL;
	return base + offset;
}

static void
rwa_blit_buf_tex(HakiosMetalWork *w)
{
	HakiosMetalTexture *d = (HakiosMetalTexture *) w->blitB;
	unsigned bpp = rwa_blit_bytes_per_pixel([d pixelFormat]);
	unsigned width = (unsigned) w->blitSize.width, height = (unsigned) w->blitSize.height;
	unsigned depth = (unsigned) w->blitSize.depth;
	NSUInteger row = w->blitSrcRow ? w->blitSrcRow : (NSUInteger) width * bpp;
	NSUInteger image = w->blitSrcImage ? w->blitSrcImage : row * height;
	unsigned char *base;
	char why[256] = { 0 };

	if (bpp == 0 || width == 0 || height == 0 || depth == 0 || depth > 64) {
		RW_ONCE("blit buf->tex: unsupported format %lu or size %ux%ux%u\n",
			(unsigned long) [d pixelFormat], width, height, depth);
		return;
	}
	base = rwa_blit_buffer_ptr(w->blitA, w->blitSrcOffset,
				   image * (depth - 1) + row * height);
	if (base == NULL) {
		RW_ONCE("blit buf->tex: source buffer %p+%lu is outside its mapping\n",
			w->blitA, (unsigned long) w->blitSrcOffset);
		return;
	}
	for (unsigned z = 0; z < depth; z++) {
		unsigned org[3] = { (unsigned) w->blitDstOrigin.x, (unsigned) w->blitDstOrigin.y,
				    (unsigned) w->blitDstOrigin.z + z };
		unsigned sz[3] = { width, height, 1 };

		if (mesa.texture_write([d mesaTexture], (unsigned) w->blitDstLevel,
				       (unsigned) w->blitDstSlice, org, sz,
				       base + (size_t) z * image, row, why, sizeof(why)) != 0) {
			RW_ONCE("blit buf->tex: write refused: %s\n", why);
			break;
		}
	}
	[d hakiosMarkSurfaceDirty];
}

static void
rwa_blit_tex_buf(HakiosMetalWork *w)
{
	HakiosMetalTexture *s = (HakiosMetalTexture *) w->blitA;
	unsigned bpp = rwa_blit_bytes_per_pixel([s pixelFormat]);
	unsigned width = (unsigned) w->blitSize.width, height = (unsigned) w->blitSize.height;
	unsigned depth = (unsigned) w->blitSize.depth;
	NSUInteger row = w->blitDstRow ? w->blitDstRow : (NSUInteger) width * bpp;
	NSUInteger image = w->blitDstImage ? w->blitDstImage : row * height;
	unsigned char *base;
	char why[256] = { 0 };

	if (bpp == 0 || width == 0 || height == 0 || depth == 0 || depth > 64) {
		RW_ONCE("blit tex->buf: unsupported format %lu or size %ux%ux%u\n",
			(unsigned long) [s pixelFormat], width, height, depth);
		return;
	}
	base = rwa_blit_buffer_ptr(w->blitB, w->blitDstOffset,
				   image * (depth - 1) + row * height);
	if (base == NULL) {
		RW_ONCE("blit tex->buf: destination buffer %p+%lu is outside its mapping\n",
			w->blitB, (unsigned long) w->blitDstOffset);
		return;
	}
	for (unsigned z = 0; z < depth; z++) {
		unsigned org[3] = { (unsigned) w->blitSrcOrigin.x, (unsigned) w->blitSrcOrigin.y,
				    (unsigned) w->blitSrcOrigin.z + z };
		unsigned sz[3] = { width, height, 1 };

		[s hakiosRefreshYUVIfNeeded];
		if (mesa.texture_read([s mesaTexture], (unsigned) w->blitSrcLevel,
				      (unsigned) w->blitSrcSlice, org, sz,
				      base + (size_t) z * image, row, why, sizeof(why)) != 0) {
			RW_ONCE("blit tex->buf: read refused: %s\n", why);
			break;
		}
	}
}

static void
rwa_blit_buf_buf(HakiosMetalWork *w)
{
	void *sp = rwa_blit_buffer_ptr(w->blitA, w->blitSrcOffset, w->blitLen);
	void *dp = rwa_blit_buffer_ptr(w->blitB, w->blitDstOffset, w->blitLen);

	if (sp == NULL || dp == NULL) {
		RW_ONCE("blit buf->buf: source or destination outside its mapping\n");
		return;
	}
	memmove(dp, sp, w->blitLen);
}

static void
rwa_blit_fill_buf(HakiosMetalWork *w)
{
	void *p = rwa_blit_buffer_ptr(w->blitA, w->blitSrcOffset, w->blitLen);

	if (p == NULL) {
		RW_ONCE("blit fillBuffer: range outside the buffer mapping\n");
		return;
	}
	memset(p, w->blitValue, w->blitLen);
}

@implementation HakiosMetalBlitCommandEncoder {
	HakiosMetalCommandBuffer *_commandBuffer;   /* not retained: the command buffer owns us */
}

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLBlitCommandEncoder");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p))
		rw_print("class_addProtocol(MTLBlitCommandEncoder) refused\n");
}

- (instancetype)initWithHakiosCommandBuffer:(HakiosMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil)
		return nil;
	_commandBuffer = commandBuffer;
	return self;
}

- (void)endEncoding
{
	[super endEncoding];
}

- (void)insertDebugSignpost:(NSString *)string { (void) string; }
- (void)pushDebugGroup:(NSString *)string { (void) string; }
- (void)popDebugGroup { }
- (void)setLabel:(NSString *)label { (void) label; }

- (HakiosMetalWork *)recordBlit:(unsigned)op a:(id)a b:(id)b
{
	HakiosMetalWork *w = [[HakiosMetalWork alloc] init];

	w->isBlit = YES;
	w->blitOp = op;
	w->blitA = a;
	w->blitB = b;
	return w;
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	      toTexture:(id<MTLTexture>)destinationTexture
 destinationSlice:(NSUInteger)destinationSlice
 destinationLevel:(NSUInteger)destinationLevel
destinationOrigin:(MTLOrigin)destinationOrigin
{
	HakiosMetalWork *w = [self recordBlit:RWA_BLIT_TEX_TEX a:sourceTexture b:destinationTexture];

	w->blitSrcSlice = sourceSlice;
	w->blitSrcLevel = sourceLevel;
	w->blitSrcOrigin = sourceOrigin;
	w->blitDstSlice = destinationSlice;
	w->blitDstLevel = destinationLevel;
	w->blitDstOrigin = destinationOrigin;
	w->blitSize = sourceSize;
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture
{
	HakiosMetalWork *w = [self recordBlit:RWA_BLIT_TEX_TEX a:sourceTexture b:destinationTexture];

	if (sourceTexture != nil)
		w->blitSize = MTLSizeMake([sourceTexture width], [sourceTexture height], 1);
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	      toTexture:(id<MTLTexture>)destinationTexture
 destinationSlice:(NSUInteger)destinationSlice
 destinationLevel:(NSUInteger)destinationLevel
	   sliceCount:(NSUInteger)sliceCount
	   levelCount:(NSUInteger)levelCount
{
	for (NSUInteger l = 0; l < levelCount; l++) {
		for (NSUInteger sl = 0; sl < sliceCount; sl++) {
			NSUInteger sw = sourceTexture != nil ? [sourceTexture width] >> (sourceLevel + l) : 1;
			NSUInteger sh = sourceTexture != nil ? [sourceTexture height] >> (sourceLevel + l) : 1;
			HakiosMetalWork *w = [self recordBlit:RWA_BLIT_TEX_TEX
							   a:sourceTexture b:destinationTexture];

			if (sw == 0)
				sw = 1;
			if (sh == 0)
				sh = 1;
			w->blitSrcSlice = sourceSlice + sl;
			w->blitSrcLevel = sourceLevel + l;
			w->blitDstSlice = destinationSlice + sl;
			w->blitDstLevel = destinationLevel + l;
			w->blitSize = MTLSizeMake(sw, sh, 1);
			[_commandBuffer recordWork:w];
			[w release];
		}
	}
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
	  sourceOffset:(NSUInteger)sourceOffset
       sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
     sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
	    sourceSize:(MTLSize)sourceSize
	     toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
{
	HakiosMetalWork *w = [self recordBlit:RWA_BLIT_BUF_TEX a:sourceBuffer b:destinationTexture];

	w->blitSrcOffset = sourceOffset;
	w->blitSrcRow = sourceBytesPerRow;
	w->blitSrcImage = sourceBytesPerImage;
	w->blitSize = sourceSize;
	w->blitDstSlice = destinationSlice;
	w->blitDstLevel = destinationLevel;
	w->blitDstOrigin = destinationOrigin;
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
	  sourceOffset:(NSUInteger)sourceOffset
       sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
     sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
	    sourceSize:(MTLSize)sourceSize
	     toTexture:(id<MTLTexture>)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
	       options:(MTLBlitOption)options
{
	(void) options;
	[self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset
	     sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage
		  sourceSize:sourceSize toTexture:destinationTexture
	   destinationSlice:destinationSlice destinationLevel:destinationLevel
	  destinationOrigin:destinationOrigin];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	       toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
   destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
 destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
{
	HakiosMetalWork *w = [self recordBlit:RWA_BLIT_TEX_BUF a:sourceTexture b:destinationBuffer];

	w->blitSrcSlice = sourceSlice;
	w->blitSrcLevel = sourceLevel;
	w->blitSrcOrigin = sourceOrigin;
	w->blitSize = sourceSize;
	w->blitDstOffset = destinationOffset;
	w->blitDstRow = destinationBytesPerRow;
	w->blitDstImage = destinationBytesPerImage;
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
	    sourceSlice:(NSUInteger)sourceSlice
	    sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin
	     sourceSize:(MTLSize)sourceSize
	       toBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
   destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
 destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
		options:(MTLBlitOption)options
{
	(void) options;
	[self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel
		 sourceOrigin:sourceOrigin sourceSize:sourceSize toBuffer:destinationBuffer
	      destinationOffset:destinationOffset destinationBytesPerRow:destinationBytesPerRow
	 destinationBytesPerImage:destinationBytesPerImage];
}

- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer
	  sourceOffset:(NSUInteger)sourceOffset
	    toBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
		  size:(NSUInteger)size
{
	HakiosMetalWork *w = [self recordBlit:RWA_BLIT_BUF_BUF a:sourceBuffer b:destinationBuffer];

	w->blitSrcOffset = sourceOffset;
	w->blitDstOffset = destinationOffset;
	w->blitLen = size;
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
	HakiosMetalWork *w = [self recordBlit:RWA_BLIT_FILL_BUF a:buffer b:nil];

	w->blitSrcOffset = range.location;
	w->blitLen = range.length;
	w->blitValue = value;
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture
{
	HakiosMetalWork *w;

	if (texture == nil)
		return;
	w = [self recordBlit:RWA_BLIT_GEN_MIPMAPS a:texture b:nil];
	[_commandBuffer recordWork:w];
	[w release];
}

- (void)updateFence:(id<MTLFence>)fence { (void) fence; }
- (void)waitForFence:(id<MTLFence>)fence { (void) fence; }
- (void)synchronizeResource:(id<MTLResource>)resource { (void) resource; }
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice
		mipmapLevel:(NSUInteger)level
{
	(void) texture; (void) slice; (void) level;
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { (void) texture; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice
			       level:(NSUInteger)level
{
	(void) texture; (void) slice; (void) level;
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { (void) texture; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice
			       level:(NSUInteger)level
{
	(void) texture; (void) slice; (void) level;
}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{
	(void) buffer; (void) range;
	RW_ONCE("blit: resetCommandsInBuffer is not implemented\n");
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source
		      sourceRange:(NSRange)sourceRange
		      destination:(id<MTLIndirectCommandBuffer>)destination
		 destinationIndex:(NSUInteger)destinationIndex
{
	(void) source; (void) sourceRange; (void) destination; (void) destinationIndex;
	RW_ONCE("blit: copyIndirectCommandBuffer is not implemented\n");
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer
			    withRange:(NSRange)range
{
	(void) buffer; (void) range;
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
		atSampleIndex:(NSUInteger)sampleIndex
		  withBarrier:(BOOL)barrier
{
	(void) sampleBuffer; (void) sampleIndex; (void) barrier;
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer
		inRange:(NSRange)range
       destinationBuffer:(id<MTLBuffer>)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
{
	(void) sampleBuffer; (void) range; (void) destinationBuffer; (void) destinationOffset;
}
- (void)getTextureAccessCounters:(id<MTLTexture>)texture
			  region:(MTLRegion)region
			mipLevel:(NSUInteger)mipLevel
			   slice:(NSUInteger)slice
		   resetCounters:(BOOL)resetCounters
		  countersBuffer:(id<MTLBuffer>)countersBuffer
	    countersBufferOffset:(NSUInteger)countersBufferOffset
{
	(void) texture; (void) region; (void) mipLevel; (void) slice; (void) resetCounters;
	(void) countersBuffer; (void) countersBufferOffset;
}
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture
			    region:(MTLRegion)region
			  mipLevel:(NSUInteger)mipLevel
			     slice:(NSUInteger)slice
{
	(void) texture; (void) region; (void) mipLevel; (void) slice;
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLArgumentEncoder, which on this driver is a RECORDER and not a writer.
 *
 * Metal's encoder writes one 8-byte handle per member into a plain buffer, and those
 * handles are an Apple GPU's descriptors: a Gallium driver, which binds by index, cannot
 * read them. It also does not need to -- the AIR frontend resolves every member of every
 * set to a binding while translating (docs/air.md 8.2) -- so each -setBuffer:atIndex:
 * here RECORDS (resource, Metal id) against (the destination buffer, the destination
 * offset) in the compiler library, and the draw binds every member the pipeline's shaders
 * declare from those records. The buffer's contents are never read, and an argument
 * buffer the application filled by any other means is REFUSED BY NAME at the draw.
 *
 * Two things are deliberate about this object:
 *
 *   - IT HOLDS NO RECORDS ITSELF. Its state is (buffer, offset), and the records live
 *     with the destination buffer in the library, because that is what Metal's own object
 *     model allows: one buffer holds several encodings at several offsets, each reused
 *     across many draws, and an application may release the encoder and go on drawing
 *     with what it encoded.
 *   - -setArgumentBuffer:offset: DOES NOT CLEAR the encoding at that offset, which is
 *     Metal's behaviour: the bytes an earlier encoding wrote there are still there, so a
 *     second encoding that sets three of five members leaves the other two as they were.
 *
 * The layout comes from the module (`air.indirect_buffer`), so `encodedLength` and
 * `alignment` are Apple's own numbers -- 8 bytes per member the set declares and 8 --
 * which matters because the application allocates its buffer from them and then encodes
 * at multiples of them.
 */
@implementation HakiosMetalArgumentEncoder {
	HakiosMetalDevice *_owner;         /* not retained: the device owns everything here */
	NSString *_label;
	struct rwa_argbuf_layout _layout;
	BOOL _fromModule;                   /* the layout came from a shader, not descriptors */
	HakiosMetalBuffer *_destination;   /* what -setArgumentBuffer:offset: named */
	NSUInteger _offset;
	BOOL _complained;
}

/* Conformance declared at runtime, as the device's MTLDeviceSPI is and for the same
 * reason: an application (or Metal's own validation) may ask conformsToProtocol: before
 * it sends anything, and the protocol is only in the process once Metal is. Every method
 * it requires is answered below -- some of them by declining out loud, which is an answer
 * and not an absence. */
+ (void)load
{
	Protocol *p = objc_getProtocol("MTLArgumentEncoder");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLArgumentEncoder) refused\n");
	}
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	_layout = *layout;
	_fromModule = fromModule;
	return self;
}

- (void)dealloc
{
	[_label release];
	[_destination release];
	[super dealloc];
}

- (id)device       { return _owner; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[_label release];
	_label = [label copy];
}

/* The two numbers an application allocates from, and they are the module's own: 8 bytes
 * per member the set declares, used by this shader or not (air_metal.h). A length of ours
 * that was too small would have the application overlapping its own encodings. */
- (NSUInteger)encodedLength { return _layout.encoded_length; }
- (NSUInteger)alignment     { return _layout.alignment; }

/* Not part of MTLArgumentEncoder: what this encoder is for, so a test can read back the
 * mapping between Metal's [[id(n)]] and the index the GPU is programmed with instead of
 * trusting it. Metal's own pipeline reflection would report the same thing. */
- (NSUInteger)hakiosMemberCount { return _layout.member_count; }
- (NSUInteger)hakiosMetalIndex  { return _layout.metal_index; }
- (BOOL)hakiosMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index
{
	if (i >= _layout.member_count) {
		return NO;
	}
	if (mid != NULL) {
		*mid = _layout.members[i].id;
	}
	if (kind != NULL) {
		*kind = _layout.members[i].kind;
	}
	if (index != NULL) {
		*index = _layout.members[i].index;
	}
	return YES;
}

/*
 * The destination. Metal checks the offset against the buffer's length and the encoder's
 * alignment, and so does this -- an application that encodes at an unaligned offset has
 * allocated its buffer from something other than -encodedLength, and every record made
 * afterwards would be keyed by an offset the draw will never look up.
 */
- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	if (buffer != nil && ![buffer isKindOfClass:[HakiosMetalBuffer class]]) {
		rw_print("the argument buffer is a %s and not one of ours, so "
		         "nothing can be encoded into it\n",
		         class_getName(object_getClass(buffer)));
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && [buffer mesaBuffer] == NULL) {
		rw_print("the argument buffer did not come from the compiler "
		         "library, so nothing can be encoded into it\n");
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && _layout.alignment != 0 && offset % _layout.alignment != 0) {
		rw_print("an argument buffer offset of %lu is not a multiple of "
		         "this encoder's alignment (%u), so the draw would look for the "
		         "encoding somewhere else\n", (unsigned long)offset, _layout.alignment);
		[_destination release];
		_destination = nil;
		return;
	}
	/* Retained, unlike the other back-pointers in this file, and for a measured
	 * reason: the records live in the compiler library WITH that buffer, so an
	 * application that released it while this encoder still pointed at it would have
	 * rwa_buffer_destroy free the records (and scrub them out of everyone else's) and
	 * leave this object holding a freed MTLBuffer to send -mesaBuffer to. Metal's own
	 * encoder outliving its argument buffer is an application's mistake; a crash in
	 * the driver is ours. */
	[buffer retain];
	[_destination release];
	_destination = buffer;
	_offset = offset;
}

/* Metal's array form: the same destination with an element's worth of offset added. The
 * arithmetic is Metal's own -- encodedLength per element -- and it is here rather than
 * declined because an application that encodes an ARRAY of sets is doing nothing this
 * driver cannot record. */
- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)offset
	     arrayElement:(NSUInteger)element
{
	[self setArgumentBuffer:buffer offset:offset + element * _layout.encoded_length];
}

/* Whether this encoder is in a state to record, said once per site: an id past the set's
 * own members is the mistake worth naming, because Metal would write a handle into the
 * buffer and the shader would read a descriptor that is not there. */
- (BOOL)hakiosReady:(NSUInteger)index for:(const char *)what
{
	if (_destination == nil) {
		if (!_complained) {
			rw_print("%s was encoded at id %lu with no argument buffer "
			         "set (Metal's -setArgumentBuffer:offset: has to name one "
			         "first)\n", what, (unsigned long)index);
			_complained = YES;
		}
		return NO;
	}
	if (index >= _layout.member_count) {
		/* Which of the two layouts this is matters to whoever reads the line: a
		 * shader's set is the shader's business and an application cannot change
		 * it, while a set described with MTLArgumentDescriptors is the
		 * application's own and the id it just used is one it did not describe. */
		rw_print("%s was encoded at id %lu of %s that declares %u member%s\n", what,
		         (unsigned long)index,
		         _fromModule ? "a set a shader declares" : "an encoder this "
		                       "application described",
		         _layout.member_count, _layout.member_count == 1 ? "" : "s");
		return NO;
	}
	return YES;
}

/*
 * The three that record. The KIND is the call, as it is in Metal; a member encoded with
 * the wrong one is refused at the draw, by name, where the shader's own declaration is in
 * hand -- not here, because one buffer may be encoded for a set this driver has never
 * seen a shader for.
 *
 * The library's sentence is passed through rather than replaced: it names the id and what
 * went wrong with it.
 */
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self hakiosReady:index for:"a buffer"]) {
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[HakiosMetalBuffer class]]) {
		rw_print("the buffer encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(buffer)));
		return;
	}
	if (mesa.argbuf_encode_buffer([_destination mesaBuffer], _offset, (unsigned)index,
				      [buffer mesaBuffer], offset, why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets ? offsets[i] : 0
			atIndex:range.location + i];
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self hakiosReady:index for:"a texture"]) {
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[HakiosMetalTexture class]]) {
		rw_print("the texture encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(texture)));
		return;
	}
	if (mesa.argbuf_encode_texture([_destination mesaBuffer], _offset, (unsigned)index,
				       [texture mesaTexture], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self hakiosReady:index for:"a sampler"]) {
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[HakiosMetalSampler class]]) {
		rw_print("the sampler encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(sampler)));
		return;
	}
	if (mesa.argbuf_encode_sampler([_destination mesaBuffer], _offset, (unsigned)index,
				       [sampler mesaSampler], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/*
 * -constantDataAtIndex: is where an application writes a VALUE member -- an `int` or a
 * `float4` inside the set rather than a descriptor -- and it is answered with the real
 * bytes of the argument buffer at that member's place, which is what Metal answers.
 *
 * Nothing of this driver ever reads those bytes, and that is said here because it is the
 * kind of silence that costs a day: a shader that reads a value out of a set is refused
 * when it is TRANSLATED ("a value read out of the set instead of a descriptor",
 * docs/air.md 8.2.1), so an application writing here is writing into memory no shader of
 * ours will be compiled to read. Answering a real pointer is still the right answer --
 * the write lands in the application's own buffer and nothing is corrupted -- while
 * answering NULL would be a crash in the application's memcpy.
 */
- (void *)constantDataAtIndex:(NSUInteger)index
{
	if (![self hakiosReady:index for:"constant data"]) {
		return NULL;
	}
	void *bytes = [_destination contents];

	if (bytes == NULL) {
		return NULL;
	}
	RW_ONCE("-constantDataAtIndex: hands back the argument buffer's own "
		"bytes, and nothing in this driver reads them: a shader that reads a VALUE "
		"out of an argument buffer is refused when it is translated, because every "
		"member this frontend binds is a descriptor\n");
	return (char *)bytes + _offset + 8 * index;
}

/*
 * A SET INSIDE A SET, declined by name. The frontend refuses a nested `air.indirect_buffer`
 * when it translates the shader -- one module of Resident Evil 4's 7 620 has one, the
 * kernel that encodes draws on the GPU -- so an encoder for one would be an object whose
 * records no pipeline could ever ask for.
 */
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	rw_print("-newArgumentEncoderForBufferAtIndex:%lu asks for an encoder for "
	         "a set INSIDE a set, and this port's frontend refuses a nested argument buffer "
	         "when it translates the shader, so there is nothing to encode for\n",
	         (unsigned long)index);
	return nil;
}

/*
 * The members that are not a buffer, a texture or a sampler. Every one of them is declined
 * BY NAME and for the same reason: the frontend refuses such a member when it translates
 * the shader ("a member that is not a buffer, a texture or a sampler"), so a record here
 * would be a record no draw could use -- and a silent no-op would leave the application
 * believing its set was encoded.
 */
- (void)hakiosNoSuchMember:(const char *)what atIndex:(NSUInteger)index
{
	rw_print("%s was encoded at id %lu of an argument buffer, and this port "
	         "binds a buffer, a texture or a sampler member and refuses the rest when the "
	         "shader is translated; this encoding is dropped\n", what, (unsigned long)index);
}

- (void)setRenderPipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self hakiosNoSuchMember:"a render pipeline state" atIndex:index];
}
- (void)setRenderPipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self hakiosNoSuchMember:"render pipeline states" atIndex:range.location];
}
- (void)setComputePipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self hakiosNoSuchMember:"a compute pipeline state" atIndex:index];
}
- (void)setComputePipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self hakiosNoSuchMember:"compute pipeline states" atIndex:range.location];
}
- (void)setIndirectCommandBuffer:(id)buffer atIndex:(NSUInteger)index
{
	(void)buffer;
	[self hakiosNoSuchMember:"an indirect command buffer" atIndex:index];
}
- (void)setIndirectCommandBuffers:(const id *)buffers withRange:(NSRange)range
{
	(void)buffers;
	[self hakiosNoSuchMember:"indirect command buffers" atIndex:range.location];
}
- (void)setAccelerationStructure:(id)structure atIndex:(NSUInteger)index
{
	(void)structure;
	[self hakiosNoSuchMember:"an acceleration structure" atIndex:index];
}
- (void)setVisibleFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	[self hakiosNoSuchMember:"a visible function table" atIndex:index];
}
- (void)setVisibleFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	[self hakiosNoSuchMember:"visible function tables" atIndex:range.location];
}
- (void)setIntersectionFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	[self hakiosNoSuchMember:"an intersection function table" atIndex:index];
}
- (void)setIntersectionFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	[self hakiosNoSuchMember:"intersection function tables" atIndex:range.location];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * -[MTLFunction newArgumentEncoderWithBufferIndex:], which is a method of METAL'S OWN
 * class and is therefore installed at RUNTIME here rather than written as a category.
 *
 * Two decisions, and the first one is measured. Metal's own implementation cannot work on
 * this port:
 *
 *   -[_MTLFunction newArgumentEncoderWithBufferIndex:] (0x181aef7f4) forwards to
 *   ...reflection:binaryArchives: (0x181aef85c), which asks
 *   -[_MTLFunction reflectionWithOptions:binaryArchives:] (0x181aef458) for the
 *   function's reflection -- and that one calls -compiler, which on this port is
 *   -[_MTLDevice compiler] (0x181aac128), a two-instruction stub answering nil
 *   (docs/metal.md 10.7: everything behind Metal's own compiler is nil here). The
 *   builder then walks `[reflection arguments]`, finds a count of zero, and takes its
 *   failure path (0x181aef924):
 *
 *     MTLReportFailure(0, "-[_MTLFunction newArgumentEncoderWithBufferIndex:reflection:"
 *                      "functionReflection:]", 0x22fc,
 *                      @"bufferIndex %lu does not identify an argument buffer")
 *
 *   and returns nil.
 *
 * So the choice is not between Apple's implementation and ours; it is between nil and an
 * encoder. And what Metal was missing is what this port HAS: -[_MTLFunction bitcodeData]
 * works (docs/metal.md 10.12, checked over all eleven functions of AV1SW.metallib), and
 * the frontend reads the set's layout straight out of those bytes. Resident Evil 4 sends
 * this selector; so does any application that writes `[[id(n)]]` structs in MSL instead
 * of building MTLArgumentDescriptors.
 *
 * The second decision is HOW, and a category is the obvious way and the wrong one: a
 * category on `_MTLFunction` makes this dylib import `_OBJC_CLASS_$__MTLFunction`, and a
 * private class symbol that does not bind is a dylib that does not LOAD -- which would
 * take the whole driver down for every Metal client in the process, not just this
 * selector. The one private class symbol this driver does import,
 * `_OBJC_CLASS_$__MTLDevice`, is imported by IOGPU.framework too and has been measured
 * loading on the phone; `ipsw dyld symaddr -b` finds nothing in the cache that imports
 * _MTLFunction's, so nothing says it would bind. class_replaceMethod needs no symbol at
 * all, and it is the same move ensure_spi already makes for MTLDeviceSPI.
 *
 * What it costs, said plainly: the method is replaced for every MTLFunction in the
 * process, Apple's daemons included. Nothing is lost by that -- the implementation it
 * replaces returns nil for all of them, for the reason above -- and nothing else of
 * _MTLFunction is touched.
 */
static id
rw_function_argument_encoder(id self, SEL cmd, NSUInteger index)
{
	id device = ((id (*)(id, SEL))objc_msgSend)(self, sel_getUid("device"));

	(void)cmd;
	if (![device isKindOfClass:[HakiosMetalDevice class]]) {
		rw_print("-newArgumentEncoderWithBufferIndex: on a function whose device is "
		         "a %s and not ours\n", class_getName(object_getClass(device)));
		return nil;
	}
	return [(HakiosMetalDevice *)device hakiosArgumentEncoderForFunction:self
								  bufferIndex:index];
}

/* The same with Metal's out-parameter, which is answered nil: a reflection object needs
 * Metal's own compiler, and every pipeline path of this driver already says so. */
static id
rw_function_argument_encoder_reflection(id self, SEL cmd, NSUInteger index, id *reflection)
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	return rw_function_argument_encoder(self, cmd, index);
}

/* Installed once per process, from ensure_spi -- which runs at +load (Metal loaded us, so
 * Metal is there) and again before the first device is made (a library can also be
 * brought in by hand, before Metal). A process without Metal's class simply has no
 * MTLFunction to answer for. */
static void
ensure_function_encoder(void)
{
	static BOOL installed;
	Class fn = objc_lookUpClass("_MTLFunction");

	if (installed || fn == NULL) {
		return;
	}
	installed = YES;
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:"),
			    (IMP)rw_function_argument_encoder, "@@:Q");
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:reflection:"),
			    (IMP)rw_function_argument_encoder_reflection, "@@:Q^@");
}
