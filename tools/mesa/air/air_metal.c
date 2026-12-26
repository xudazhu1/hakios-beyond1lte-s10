/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * libhakiosair: air_run's compute path, as a library a Metal driver calls.
 *
 * The contract is air_metal.h and nothing else -- no NIR, no Gallium, no ir3 in the
 * caller's view -- because the Metal side (userland/src/hakiosmetal_air.m) must not grow a
 * dependency on Mesa's headers and this side must stay free to change how it compiles.
 *
 * Almost everything here is lifted from air_run.c (tools/mesa/air/air_run.c), which has
 * done all of it as a test program since the GPU first took work: the screen, the
 * translation, the compute state, the grid and the fence. The comments that say *why*
 * came with the code and are kept, because every one of them is a mistake someone
 * already made. What stayed in air_run is what makes it a harness and not a driver:
 * filling buffers with a pattern so a wrong offset shows, binding a texture to every
 * slot, printing the result, --zero/--ones, drawing a quad.
 *
 * What a driver gets that air_run does not: failure as a sentence rather than a line on
 * stdout. A library in another process's address space must not print; it also must not
 * return a code nobody can read out loud, because the caller's next move is to put the
 * reason in an NSError that an application will show a person.
 */

#include <stdarg.h>
#include <stddef.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "air_metal.h"

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "air_module.h"

#include "pipe/p_context.h"
#include "pipe/p_defines.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/blend.h"
#include "target-helpers/inline_sw_helper.h"
#include "null/null_sw_winsys.h"
#if defined(GALLIUM_FREEDRENO) || defined(GALLIUM_PANFROST)
#define RWA_GPU
#ifdef GALLIUM_FREEDRENO
#include "freedreno/drm/freedreno_drm_public.h"
#endif
#ifdef GALLIUM_PANFROST
#include "panfrost/drm/panfrost_drm_public.h"
#endif
/* for rwa_texture_from_surface: a resource over memory somebody else allocated is a
 * winsys_handle, and the one modifier an IOSurface of this port's kernel can carry is
 * linear (MINISURF has no tiling and no compression at all). */
#include "frontend/winsys_handle.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include <xf86drm.h>
#endif
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "util/u_debug.h"

/* Two seconds, the same wait air_run uses, and for the same reason: a dispatch nobody
 * waited for is not a result, and on this GPU one timeout wedges the core for the rest
 * of the boot, so every later dispatch would be vacuous too (docs/air.md section 5).
 */
/* (gl1108) Options from the environment, read once: the draw path checked a dozen of
 * them for every draw, and getenv() walks the whole environment each time. */
#define RWA_ENV(name) ({ static int cached_ = -1; if (cached_ < 0) cached_ = getenv(name) != NULL; cached_; })

#define RWA_FENCE_TIMEOUT_NS 2000000000ull

/* How many texture slots a dispatch fills, and the bound is not Gallium's 32: sixteen
 * is where air_run stops, by name, and that refusal is what keeps freedreno's own
 * view_seqno[16] out of reach of its textures[32] -- a fragility a peer session found
 * in fd6_texture_state and which this path must not become the one to reach
 * (docs/air.md section 5). No kernel of the corpus binds a tenth texture, let alone a
 * seventeenth.
 */
#define RWA_MAX_TEXTURES 16

/*
 * (hakios, metal 135) RWA_TRACE: a numbered line at every step of a pipeline's creation and of
 * a draw, kept in a ring in this process and written out when the process takes a SIGSEGV.
 * It exists because backboardd's crash is a crash loop that leaves no report on this port
 * (there is no crash reporter writing anywhere the console can reach), and the console's own
 * ring drops NEW bytes when the host falls behind -- so printing every step to a 115200-baud
 * console would lose exactly the lines before the crash. The ring here holds the last 256
 * steps, and the handler writes them with write(2) (the only async-signal-safe way out) and
 * then re-raises, so the process still dies as it did and launchd still sees a SIGSEGV.
 *
 * Off unless the boot line says mtl_trace: the plug-in sets RWA_TRACE from that argument.
 * RWA_TRACE_CONSOLE also prints each line as it happens, for a crash that is not a signal.
 */
#define RWA_TRACE_RING 1024
#define RWA_TRACE_LINE 192

static int rwa_trace_on = -1;
static int rwa_trace_console;
static unsigned long rwa_trace_n;
static char rwa_trace_ring[RWA_TRACE_RING][RWA_TRACE_LINE];
static unsigned rwa_trace_head;
static struct sigaction rwa_trace_old_segv;
static bool rwa_trace_handler_installed;

/* (hakios, metal 138) panfrost's submit path reports into the ring through this pointer (pan_job.c,
 * pan_fence.c). Defined HERE and not in panfrost, so this file has no undefined reference when the
 * driver is linked into libOSMesa (which has no air library) or when the panfrost tree is re-extracted. */
void (*pan_trace_fn)(const char *fmt, ...);

static void
rwa_trace_signal(int sig, siginfo_t *info, void *context)
{
   unsigned count = rwa_trace_head < RWA_TRACE_RING ? rwa_trace_head : RWA_TRACE_RING;
   unsigned first = rwa_trace_head - count;

   (void) info;
   (void) context;
   for (unsigned i = first; i < rwa_trace_head; i++) {
      const char *line = rwa_trace_ring[i % RWA_TRACE_RING];
      size_t len = strnlen(line, RWA_TRACE_LINE);

      if (len > 0)
         (void) write(2, line, len);
   }
   (void) write(2, "TRACE: segv, re-raising\n", 24);
   /* the process still dies of the fault it took: put the old disposition back and take it again */
   sigaction(sig, &rwa_trace_old_segv, NULL);
   raise(sig);
}

static void
rwa_trace_install(void)
{   static char altstack[64 * 1024];
   struct sigaction sa = { 0 };
   stack_t ss = { .ss_sp = altstack, .ss_size = sizeof(altstack) };

   if (rwa_trace_handler_installed)
      return;
   rwa_trace_handler_installed = true;
   (void) sigaltstack(&ss, NULL);
   sa.sa_sigaction = rwa_trace_signal;
   sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
   sigemptyset(&sa.sa_mask);
   sigaction(SIGSEGV, &sa, &rwa_trace_old_segv);
}

/*
 * (hakios, metal 137) RWA_PROBE: the bring-up readbacks (a whole display surface, once or twice a
 * second) are off unless the boot line asks for them. They cost 10-20 MB of GPU-to-CPU copy and a
 * pass over every pixel of it, and they run inside a draw's own call -- so they are both the
 * stutter and, on an imported IOSurface, a crash candidate.
 */
static bool
rwa_probe_on(void)
{
   static int on = -1;

   if (on < 0)
      on = RWA_ENV("RWA_PROBE");
   return on;
}

/*
 * (hakios, metal 136) Unconditional for the capture. The plug-in's mtl_trace never reached this
 * library: no log of this session has an RWA_TIME line either, so the userland boot line was not
 * being read in these processes and every mtl_* switch was falling back to its default. That is a
 * separate bug; this build does not wait for it. The constructor installs the handler when the
 * library is loaded, before any Metal object exists.
 */
/* (hakios, metal 138) panfrost's submit path reports into this ring through a pointer it declares
 * (pan_job.c's pan_trace_fn); set here because the air library is the one that owns the ring. */
extern void (*pan_trace_fn)(const char *fmt, ...);
void rwa_trace_mark(const char *fmt, ...);

__attribute__((constructor))
static void
rwa_trace_init(void)
{
   /* (hakios, metal 342) THE TRACE RING IS NOT FREE. It was left unconditional for a crash
    * capture, and every draw writes eight to twelve lines into it: three snprintf passes
    * each, about a thousand draws a frame. The ring is kept, and paid for only when the
    * boot line asks (mtl_trace sets RWA_TRACE): a capture that says nothing is a frame's
    * worth of milliseconds spent saying it.
    */
   rwa_trace_on = RWA_ENV("RWA_TRACE");
   rwa_trace_console = RWA_ENV("RWA_TRACE_CONSOLE");
   pan_trace_fn = rwa_trace_mark;
   rwa_trace_install();
}

static void
rwa_trace(const char *fmt, ...)
{
   va_list ap;
   char buf[RWA_TRACE_LINE];
   int n;

   if (!rwa_trace_on)
      return;
   n = snprintf(buf, sizeof(buf), "TRACE %lu: ", rwa_trace_n++);
   va_start(ap, fmt);
   vsnprintf(buf + (n < (int) sizeof(buf) ? n : (int) sizeof(buf) - 1),
             sizeof(buf) - (n < (int) sizeof(buf) ? n : (int) sizeof(buf) - 1), fmt, ap);
   va_end(ap);
   if (rwa_trace_console)
      fprintf(stderr, "%s\n", buf);
   {
      unsigned slot = rwa_trace_head % RWA_TRACE_RING;

      snprintf(rwa_trace_ring[slot], sizeof(rwa_trace_ring[slot]), "%s\n", buf);
      rwa_trace_head++;
   }
}

/*
 * (hakios, metal 137) The plug-in's steps into the same ring: the crash that followed a draw's return
 * with no library step after it is either in the plug-in's own code or in CoreAnimation, and one
 * counter for both sides is what tells those apart.
 */
void
rwa_trace_mark(const char *fmt, ...)
{
   va_list ap;
   char buf[RWA_TRACE_LINE];
   int n;

   if (!rwa_trace_on)
      return;
   n = snprintf(buf, sizeof(buf), "PLUGIN %lu: ", rwa_trace_n++);
   va_start(ap, fmt);
   vsnprintf(buf + (n < (int) sizeof(buf) ? n : (int) sizeof(buf) - 1),
             sizeof(buf) - (n < (int) sizeof(buf) ? n : sizeof(buf) - 1), fmt, ap);
   va_end(ap);
   {
      unsigned slot = rwa_trace_head % RWA_TRACE_RING;

      snprintf(rwa_trace_ring[slot], sizeof(rwa_trace_ring[slot]), "%s\n", buf);
      rwa_trace_head++;
   }
}

/*
 * (hakios, metal 139) ONE LOCK FOR THE CONTEXT. CoreAnimation commits one command buffer on its
 * render thread while another thread encodes the next: the trace of backboardd's crash showed a
 * draw's draw_vbo running between another command buffer's "finish begin" and its "finish done",
 * and the fault moved between the submit and the draw. A pipe_context is not thread-safe -- its
 * batches, its framebuffer key and its state are single-threaded by contract -- so every entry
 * point of this library takes one recursive mutex. Recursive because the entry points call one
 * another (rwa_render_draw maps a buffer through rwa_buffer_map).
 */
static void
rwa_lock_cleanup(pthread_mutex_t **lock)
{
   pthread_mutex_unlock(*lock);
}

#define RWA_LOCK(dev)                                                       \
   pthread_mutex_t *rwa_lock_ __attribute__((cleanup(rwa_lock_cleanup))) =  \
      &(dev)->lock;                                                         \
   pthread_mutex_lock(rwa_lock_)

struct rwa_device {
   struct pipe_screen *screen;
   struct pipe_context *pipe;
   pthread_mutex_t lock;
   /* the fence of the last rwa_submit, paid by rwa_fence_wait */
   struct pipe_fence_handle *pending_fence;

   /* NIR's options for this screen, asked once: the translator needs them to know what
    * the consumer can be handed (what it may leave for the backend to lower).
    */
   const struct nir_shader_compiler_options *nir_options;

   /* (hakios) what this context has bound, so a draw that changes nothing binds nothing. panfrost's bind_*
    * mark their state dirty unconditionally, and panfrost_get_batch_for_fbo calls dirty_state_all whenever
    * ctx->batch is NULL -- which set_framebuffer_state makes it. Without this record every draw re-emitted
    * the whole state, fused fragment descriptor included.
    */
   struct {
      const void *blend, *dsa, *rast, *vs, *fs, *velem;
      unsigned stencil[2];
      bool stencil_valid;
      struct pipe_viewport_state viewport;
      bool viewport_valid;
      struct pipe_scissor_state scissor;
      bool scissor_valid;
      struct pipe_surface *colour[PIPE_MAX_COLOR_BUFS];
      unsigned colour_count;
      struct pipe_surface *depth;
      unsigned width, height;
      bool fb_valid;
      bool vb_valid;
      unsigned vb_count;
      struct pipe_resource *vb_res[PIPE_MAX_ATTRIBS];
      unsigned vb_off[PIPE_MAX_ATTRIBS];
      struct {
         bool valid[PIPE_MAX_CONSTANT_BUFFERS];
         struct pipe_constant_buffer cb[PIPE_MAX_CONSTANT_BUFFERS];
      } const_buf[PIPE_SHADER_TYPES];
      struct {
         unsigned num_views;
         struct pipe_sampler_view *views[RWA_MAX_TEXTURES];
         unsigned num_samplers;
         void *samplers[RWA_MAX_TEXTURES];
      } stage[PIPE_SHADER_TYPES];
   } bound;

   /* what the screen says about dispatching, read once (see rwa_device_open) */
   unsigned max_threads_per_group;
   unsigned thread_execution_width;

   /* One sampler for the slots nothing was bound to, made when a dispatch first needs
    * it. See rwa_dispatch: a kernel's read() is a texture fetch and ignores the
    * sampler, but softpipe dereferences the state of every unit a shader touches.
    */
   void *default_sampler;

   /* Whether this is the rasterizer in plain C rather than the Adreno. Kept because one
    * refusal has to name it: a software screen HAS a resource_from_handle, and it is the
    * winsys under it that imports nothing, so a failed import there would otherwise come
    * back wearing the GPU's sentence about pitch alignment -- which is not what went
    * wrong (rwa_texture_from_surface).
    */
   bool software;

   /* What this screen requires of a buffer offset, per binding, read once. Only an
    * argument buffer's member has an offset at all here (rwa_argbuf_encode_buffer), and
    * these are what it is checked against: a6xx wants 64 bytes for a UBO and 64 for an
    * SSBO, softpipe 16 and 4. Metal's own rule is looser than either, so an offset it
    * allows has to be refused by name rather than rounded -- Gallium's drivers program
    * the register with what they are given.
    */
   unsigned ubo_offset_align, ssbo_offset_align;

   /* The Gallium constant-buffer slot Metal's [[buffer(0)]] lands in: 0, or 1 on
    * panfrost, which keeps slot 0 for a default uniform block (finalize_for_gallium).
    */
   unsigned ubo_base;

   /* Every buffer that holds an argument-buffer encoding, so that destroying a texture,
    * a sampler or a buffer can scrub it out of the records that name it. Short by
    * construction: a buffer joins only when something is encoded into it.
    */
   struct rwa_buffer *encoded;
};

/*
 * WHAT AN MTLArgumentEncoder LEAVES BEHIND, which is a record and not bytes.
 *
 * Metal's encoder writes an 8-byte handle per member into the destination buffer; this
 * library binds by index and the frontend has already resolved every member to one, so
 * there is nothing to write and the handles would say nothing if there were (air_metal.h,
 * docs/air.md 8.2). So a -setTexture:atIndex: lands here: one slot per Metal `[[id(n)]]`,
 * in one encoding, in the DESTINATION BUFFER -- because Metal's object model allows one
 * buffer to hold several encodings at several offsets and to reuse each across many
 * draws, so neither the encoder nor the pipeline is a place a record could live.
 *
 * `destroyed` is the one thing here that Metal does not have. An argument buffer there
 * holds raw handles and keeping the resources alive is the application's business, which
 * is what -useResource: is for; a raw pointer in a record would be a read of freed memory
 * at the next draw instead. So the three destroy calls scrub themselves out of every
 * record that names them and leave this flag, and the draw then refuses BY NAME -- the
 * same answer, one frame earlier, with the resource's own number in it.
 */
struct rwa_argbuf_slot {
   bool set;                      /* this member was encoded at all */
   bool destroyed;                /* ... and the resource it named has been destroyed */
   unsigned kind;                 /* enum rwa_argbuf_kind: which call set it */
   struct rwa_buffer *buffer;     /* RWA_ARGBUF_BUFFER, with Metal's own offset */
   size_t offset;
   struct rwa_texture *texture;   /* RWA_ARGBUF_TEXTURE */
   struct rwa_sampler *sampler;   /* RWA_ARGBUF_SAMPLER */
};

/* One encoding: everything -setArgumentBuffer:offset: named as a destination, until the
 * buffer is destroyed. The slot array grows to the highest id encoded rather than being
 * RWA_MAX_ARGBUF_MEMBERS long, because an application re-encodes a two-member set
 * thousands of times in a frame and sixty-four slots of each would be memory nothing
 * reads. The list is walked linearly: a draw looks an offset up once per set, which is
 * cheap beside the draw itself, and an application with thousands of encodings in one
 * buffer would be the thing to measure before making this a table.
 */
struct rwa_argbuf_encoding {
   struct rwa_argbuf_encoding *next;
   size_t offset;
   unsigned slots;                /* how many the array holds */
   unsigned members;              /* how many of them have been set */
   struct rwa_argbuf_slot *slot;
};

struct rwa_buffer {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_transfer *xfer;
   void *map;
   size_t size;

   /* The encodings an MTLArgumentEncoder recorded into this buffer, and this buffer's
    * place in the device's list of buffers that hold any -- joined when the first member
    * is encoded, so a buffer that is only ever a buffer costs nothing.
    */
   struct rwa_argbuf_encoding *encodings;
   struct rwa_buffer *next_encoded;
   bool listed;
};

/* A texture, with the shape Metal asked for kept as it was given rather than as it was
 * translated: every sentence this file writes about a texture has to be one a Metal
 * programmer recognises, so a refusal names MTLPixelFormatRGBA32Float and not
 * R32G32B32A32_FLOAT.
 */
struct rwa_texture {
   struct rwa_device *device;
   struct pipe_resource *res;
   struct pipe_sampler_view *view;  /* made when a dispatch first samples it, then kept */
   /* (hakios) this texture's render surface, made the first time it is drawn into and kept. It was a
    * draw-time cost (create_surface + surface_destroy on every draw), and a new surface per draw also made
    * panfrost treat every draw as a new framebuffer and flush its batch. */
   struct pipe_surface *surface;
   struct rwa_texture_shape shape;
   const char *format_name;         /* the MTLPixelFormat, spelled out */
   unsigned layers;                 /* array slices, or the six faces of a cube */

   /* what MTLTextureUsage allowed, which is checked at every dispatch: a kernel that
    * writes a texture the application declared read-only is an application's mistake,
    * and Metal itself catches it -- so this library has to as well, or it is the
    * lenient one.
    */
   bool shader_read, shader_write;
};

/* A sampler is a Gallium state object and nothing more. The state it was built from is
 * not kept: a refusal about a sampler happens while it is being created, where the
 * caller's struct is still in hand.
 *
 * TWO state objects, because Metal and Gallium disagree about who decides that a
 * comparison happens. In Metal the INSTRUCTION decides -- sample() and sample_compare()
 * read the same MTLSamplerState, and the sampler only says WHICH comparison -- while in
 * Gallium the sampler decides, through pipe_sampler_state.compare_mode, and softpipe
 * compares on every sample of a sampler that has it set. One state object cannot serve
 * both, so each sampler carries the pair and a stage binds `cso_compare` into exactly
 * the slots a shadow texture instruction reads (compare_sampled_slots below). Both are
 * built at create time: a sampler state is cheap, and building the second one lazily
 * would mean keeping the caller's struct alive for it, which is the thing the comment
 * above says this does not do.
 *
 * This struct is private to this file -- air_metal.h declares `struct rwa_sampler`
 * without a body -- so growing it is not an ABI change and no driver reads it.
 */
struct rwa_sampler {
   struct rwa_device *device;
   void *cso;           /* no comparison: what a plain sample() wants */
   void *cso_compare;   /* the same state with the comparison switched on */
};

/* What a kernel does with texture slot n, from both of the frontend's answers.
 *
 * air_shader_info says whether the slot is sampled or stored and whether the kernel
 * reads or writes it; the instructions themselves say what shape and what element type
 * it expects there, and that is the half air_run reads too (image_shapes(),
 * texture_shapes()). The Metal type name in the metadata is a string, and the
 * instruction is what the GPU will execute.
 */
struct rwa_slot {
   bool sampled;                 /* AIR_RESOURCE_TEXTURE: wants a sampler view */
   bool stored;                  /* AIR_RESOURCE_IMAGE: wants an image view */
   bool read, write;
   bool shape_known;             /* an instruction with a constant binding was found */
   bool shadow;                  /* a shadow instruction reads it, so Metal's depth2d */
   nir_alu_type type;            /* its base type: float, int or uint */
   bool type_known;              /* ... and whether that type means anything: see below */
   enum glsl_sampler_dim dim;
   bool is_array;

   /* The element type Apple's own metadata declares, out of air.arg_type_name, and the
    * word it wrote it in. This is what a binding is checked against where it exists,
    * because it is the only statement of the element type that did not come through our
    * translation -- and the translation does not always carry one (declared_element).
    */
   nir_alu_type declared_type;
   const char *declared_element;   /* "half", "uint", ...; NULL when none was read */
   unsigned declared_bits;         /* 16 for half/short/ushort, 32 for the rest */
};

struct rwa_compute {
   struct rwa_device *device;
   void *mem_ctx;                 /* the translation: NIR, info, and the strings in it */
   nir_shader *nir;               /* untouched; a dispatch compiles a clone */
   struct air_shader_info info;
   struct rwa_compute_info caps;

   bool dynamic_threadgroup;      /* a threadgroup buffer sized by the dispatch */

   /* the texture slots, as above, and the states built for the samplers the shader
    * declares for itself: those are nothing for a driver to create (rwa_compute_info
    * does not count them), so this library creates them, once, and keeps them with the
    * pipeline whose shader asked for them.
    */
   struct rwa_slot slots[RWA_MAX_TEXTURES];
   void *own_sampler[RWA_MAX_TEXTURES];

   /* and which sampler slots a shadow instruction reads, so a stage binds the
    * comparing state object into those and the plain one everywhere else: struct
    * rwa_sampler says why there are two of each. Read off the NIR by slot_shapes,
    * once, with everything else that comes from the instructions.
    */
   bool compare_sampler[RWA_MAX_TEXTURES];

   /* One compiled state, not a cache. The threadgroup size is a dispatch argument in
    * Metal and a shader constant to both Gallium drivers here, so the state belongs to
    * a size; a caller that alternates two sizes recompiles each time, which is a cost
    * no caller here pays and cheaper than an eviction policy a library cannot choose.
    */
   void *cso;
   unsigned cso_block[3];
};

/* The argument-buffer recorder, whose own block is further down beside the encode calls
 * but which the three destroy functions above it have to reach: a resource destroyed
 * after it was encoded has to be scrubbed out of the records that name it.
 */
static void argbuf_scrub(struct rwa_device *device, const struct rwa_buffer *buffer,
                         const struct rwa_texture *texture,
                         const struct rwa_sampler *sampler);
static void argbuf_forget_all(struct rwa_buffer *dest);
/* and the mask of Metal buffer indices a module's sets are bound at, which both
 * pipeline-creating calls report and whose definition sits beside check_bindings */
static int argbuf_mask_of(const struct air_shader_info *info, const char *name,
                          unsigned *mask, char *why, size_t why_size);

/* PRINTFLIKE, so that a sentence whose arguments do not match it is a build error.
 * These strings are edited often -- they are the product -- and nothing else checks them.
 */
static void say(char *why, size_t why_size, const char *fmt, ...) PRINTFLIKE(3, 4);

static void
say(char *why, size_t why_size, const char *fmt, ...)
{
   if (!why || !why_size)
      return;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(why, why_size, fmt, ap);
   va_end(ap);
}

/* What the screen answers about compute, as one number. Returns false when it declines,
 * which softpipe does for most of them.
 *
 * The scratch is four words wide and not one: get_compute_param writes before it
 * returns the width, and some of these caps are a vector of three (the maximum block
 * size), so a one-word buffer would be written past by a cap nobody here asks for yet.
 */
static bool
compute_cap(struct pipe_screen *screen, enum pipe_compute_cap cap, uint64_t *out)
{
   uint64_t v[4] = { 0 };

   if (!screen->get_compute_param)
      return false;

   int bytes = screen->get_compute_param(screen, PIPE_SHADER_IR_NIR, cap, v);
   if (bytes == sizeof(uint64_t)) {
      *out = v[0];
   } else if (bytes == sizeof(uint32_t)) {
      /* memcpy and not a cast: some of these caps are 32 bits wide and some 64, and
       * reading a word of one through a pointer to the other is what the compiler is
       * allowed to assume never happens.
       */
      uint32_t narrow;
      memcpy(&narrow, v, sizeof(narrow));
      *out = narrow;
   } else {
      return false;
   }
   return true;
}

/* What a Gallium driver expects of a shader it is handed: NIR's own system values
 * lowered to the hardware's, and I/O as intrinsics rather than variables. This is
 * air_run.c's finalize_for_gallium, and the same three passes are in
 * tools/mesa/air-ir3.patch; a fourth copy would be the point at which they should
 * become one function of the frontend.
 */
static int
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* (finalize_for_gallium) a load from Metal's constant buffer n reads Gallium's n + base */
static bool
shift_ubo_index(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_ubo &&
       intr->intrinsic != nir_intrinsic_get_ubo_size)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_src_rewrite(&intr->src[0], nir_iadd_imm(b, intr->src[0].ssa, *(const unsigned *)data));
   return true;
}

static void
finalize_for_gallium(nir_shader *nir, struct pipe_screen *screen, unsigned ubo_base)
{
   /*
    * PANFROST'S UBO 0. panfrost_shader_compile (pan_shader.c) asserts
    * info.first_ubo_is_default_ubo and then treats UBO 0 as PUSHABLE: the words a shader
    * reads from it are copied by the processor into the draw's push constants, and only
    * from a user_buffer -- panfrost_emit_const_buf asserts "only user buffers use this
    * path" and otherwise reads through a NULL pointer. GLSL's default uniform block is
    * that UBO; a Metal constant buffer is not: it is a real buffer, maybe one the GPU
    * wrote. So every one of Metal's constant buffers moves up one slot, as rusticl moves
    * OpenCL's (rusticl_lower_inputs), slot 0 is left an empty default block, and
    * bind_stage binds [[buffer(n)]] at n + ubo_base. Without it every pipeline failed the
    * assertion on a debug build -- found by running this library on panfrost under
    * drm-shim as the G72 (tools/mali-drmshim-check.sh) -- and, on the phone's release
    * build where assertions are compiled out, a shader reading constant buffer 0 would
    * have had its words "pushed" from no memory at all.
    */
   if (ubo_base) {
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, shift_ubo_index,
               nir_metadata_control_flow, &ubo_base);
      nir->info.num_ubos += ubo_base;
      nir->info.first_ubo_is_default_ubo = true;
   }

   /* A fragment shader's [[position]]: the frontend hands it over as a system-value
    * variable, because that is the one form both of the drivers behind this library can
    * be served from (the long version is beside air.position in air_to_nir.c and in
    * docs/metal.md 10.28). freedreno sets pipe_caps.fs_position_is_sysval and wants the
    * intrinsic; softpipe does not set it and reads (0,0,0,0) from the intrinsic, because
    * nothing fills TGSI's system values for a fragment shader. For such a screen the
    * variable becomes an input varying here -- and then needs a driver_location, which
    * nothing else would give it.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT && !screen->caps.fs_position_is_sysval) {
      static const struct nir_lower_sysvals_to_varyings_options pos_opts = {
         .frag_coord = true,
      };
      if (nir_lower_sysvals_to_varyings(nir, &pos_opts)) {
         nir_foreach_shader_in_variable(var, nir)
            if (var->data.location == VARYING_SLOT_POS)
               var->data.driver_location = nir->num_inputs++;
      }
   }
   NIR_PASS(_, nir, nir_lower_system_values);
   /* An options struct of all-false and not NULL, which are not the same thing here and
    * the difference is a trap. nir_lower_system_values *introduces*
    * load_base_workgroup_id when it lowers SYSTEM_VALUE_WORKGROUP_ID, and the only
    * thing that removes it again is
    *
    *     if (options && !options->has_base_workgroup_id)
    *        return nir_imm_zero(...);
    *
    * so NULL reads as "the driver has base workgroup ids" -- the opposite of what is
    * wanted -- and the intrinsic survives into the backend. With softpipe that is an
    * assertion in nir_to_tgsi rather than a message, and it stopped every kernel that
    * asks for its workgroup id. Zero is also the right answer here: rwa_dispatch
    * launches its grid from the origin, as Metal's own dispatch does.
    */
   static const nir_lower_compute_system_values_options cs_options = { 0 };
   NIR_PASS(_, nir, nir_lower_compute_system_values, &cs_options);
   /*
    * nir_lower_io_use_interpolated_input_intrinsics, and WITHOUT it every varying this
    * library drew was FLAT on the Adreno while softpipe interpolated it -- the mistake
    * that looked like a vertically flipped picture for three boots (docs/metal.md 10.26,
    * 10.32). Mesa's own comment on the flag says why: without it nir_lower_io "generates
    * regular load_input intrinsics and interpolation information must be inferred from
    * the list of input nir_variables", and the two consumers infer it from different
    * places. nir_to_tgsi reads each FS input's variable (INTERP_MODE_SMOOTH, as the
    * frontend sets it); ir3's setup_input does `so->inputs[n].flat = !coord` and builds
    * `coord` only for load_interpolated_input, so a plain load_input is flat.
    *
    * Nothing caught it because the only draws whose varying VARIES are Apple's
    * texturedVertex2D/3D feeding texturedFragment*: the generated vertex stage hands
    * every vertex the same texture coordinate (RWA_TEX_* below), and over a constant
    * flat and smooth are the same number.
    */
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
}

struct rwa_device *
rwa_device_open(char *why, size_t why_size)
{
   struct rwa_device *device = calloc(1, sizeof(*device));
   if (!device) {
      say(why, why_size, "out of memory making a device");
      return NULL;
   }
   {
      pthread_mutexattr_t attr;

      pthread_mutexattr_init(&attr);
      pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
      pthread_mutex_init(&device->lock, &attr);
      pthread_mutexattr_destroy(&attr);
   }

   /* NIR's type system is a process-wide singleton with a reference count; the
    * translator builds types, so it has to be up before air_to_nir and may go down
    * again when the last device closes.
    */
   glsl_type_singleton_init_or_ref();

   /* RWA_SOFTWARE=1 asks for softpipe -- a rasterizer in plain C that needs nothing of
    * the machine but its processor. It is how this library is tested without the phone
    * (tools/mesa/air/air_metal_test.c) and it is air_run's AIR_RUN_SOFTWARE under
    * another name. A driver never sets it: on the device the only screen worth opening
    * is the Adreno's, and if there is none, saying so is more use than quietly
    * computing the answer on the processor at a thousandth of the speed.
    */
   bool software = debug_get_bool_option("RWA_SOFTWARE", false);
   device->software = software;

#ifdef RWA_GPU
   if (!software) {
      /* Which GPU: the kernel's service says, by the name of the Linux driver the shim
       * (tools/mesa/hakios-drm) opens -- msm for HakiosGPU (the POCO's Adreno, freedreno)
       * or panfrost for HakiosMali (the Galaxy S9's Mali-G72, panfrost). A phone has one;
       * the first that opens is it. The same table as osmesa_create_gpu_screen()'s
       * (tools/mesa/freedreno-darwin.patch, tools/mesa/panfrost-darwin.patch), which is the
       * one CoreAnimation goes through.
       *
       * The driver option cache has to be real, not a zeroed struct: fd_screen_create
       * passes it straight to driParseConfigFiles, which dereferences it. A zeroed one
       * died at address 0x10 on the phone -- the first thing air_run ever did on a
       * machine that has a GPU, and invisible on any machine that has not. static,
       * because fd_screen keeps the cache it was given rather than copying it. One screen
       * per process is what a Metal device amounts to; a second device would share these,
       * which is why the parse below is done once.
       */
#ifdef GALLIUM_FREEDRENO
      static const driOptionDescription freedreno_options[] = {
#include "freedreno/driinfo_freedreno.h"
      };
#endif
#ifdef GALLIUM_PANFROST
      static const driOptionDescription panfrost_options[] = {
#include "panfrost/driinfo_panfrost.h"
      };
#endif
      static const struct {
         const char *name, *service, *started_by;
         const driOptionDescription *options;
         unsigned count;
         struct pipe_screen *(*create)(int fd, struct renderonly *ro,
                                       const struct pipe_screen_config *config);
      } drivers[] = {
#ifdef GALLIUM_FREEDRENO
         { "msm", "HakiosGPU", "gpu=1", freedreno_options, ARRAY_SIZE(freedreno_options),
           fd_drm_screen_create_renderonly },
#endif
#ifdef GALLIUM_PANFROST
         { "panfrost", "HakiosMali", "mali=9", panfrost_options, ARRAY_SIZE(panfrost_options),
           panfrost_drm_screen_create_renderonly },
#endif
      };
      static driOptionCache info, cache;
      static struct pipe_screen_config config;
      static int parsed = -1;
      int fd = -1;
      unsigned i;

      for (i = 0; i < ARRAY_SIZE(drivers); i++) {
         fd = drmOpenWithType(drivers[i].name, NULL, DRM_NODE_RENDER);
         if (fd >= 0)
            break;
      }
      if (fd < 0) {
         /* The ordinary case on this port, and not an error anybody should be
          * surprised by: without gpu=1 (the Adreno) or mali=9 (the Mali) the kernel
          * starts no GPU service, so there is nothing for the shim to open.
          */
         say(why, why_size, "there is no GPU here: no HakiosGPU or HakiosMali to open, "
                            "which is what a kernel booted without gpu=1 (the Adreno) or "
                            "mali=9 (the Mali) looks like");
         goto fail;
      }
      if (parsed != (int)i) {
         driParseOptionInfo(&info, drivers[i].options, drivers[i].count);
         driParseConfigFiles(&cache, &info, 0, drivers[i].name, NULL, NULL, NULL, 0, NULL, 0);
         config.options = &cache;
         config.options_info = &info;
         parsed = (int)i;
      }

      device->screen = drivers[i].create(fd, NULL, &config);
      device->ubo_base = !strcmp(drivers[i].name, "panfrost") ? 1 : 0;
      if (!device->screen) {
         say(why, why_size, "the kernel's %s opened but %s made no screen for it, so "
                            "this GPU is present and unusable", drivers[i].service,
             drivers[i].name);
         goto fail;
      }
   }
#else
   if (!software) {
      say(why, why_size, "this build of the library has no GPU driver in it, only "
                         "software rasterisation");
      goto fail;
   }
#endif

   if (!device->screen)
      device->screen = sw_screen_create(null_sw_create());
   if (!device->screen) {
      say(why, why_size, "no Gallium screen could be created at all");
      goto fail;
   }

   device->nir_options =
      device->screen->get_compiler_options(device->screen, PIPE_SHADER_IR_NIR,
                                           PIPE_SHADER_COMPUTE);
   if (!device->nir_options) {
      say(why, why_size, "%s takes no NIR, so no Metal shader can be given to it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   /* The context, one per device: it is what compiles a shader, binds buffers, launches
    * a grid and hands out fences. Flags zero on purpose -- not PIPE_CONTEXT_PREFER_THREADED,
    * so there is no Gallium worker thread between this library and the driver. A map held
    * across a dispatch (rwa_buffer_map) is a direct mapping of the kernel's buffer only
    * while that is true.
    */
   device->pipe = device->screen->context_create(device->screen, NULL, 0);
   if (!device->pipe) {
      say(why, why_size, "%s gave no context, so nothing can be dispatched on it",
          device->screen->get_name(device->screen));
      goto fail;
   }

   /* The two numbers Metal requires of every pipeline and its own base class answers
    * with nothing (docs/metal.md 10.8). They are properties of the screen, asked once.
    *
    * max_threads_per_group: freedreno answers 1024, which is threadsize_base (64) times
    * max_waves (16) for the a635, and softpipe answers 1024 as well.
    *
    * thread_execution_width: freedreno answers 32 and Mesa's own comment beside that
    * number is a TODO. The a635's wave is 64 threads, doubled to 128 for a variant ir3
    * compiles double-wide -- fd6_get_compute_state_info reads exactly that, but only
    * off a compiled state object, which needs the threadgroup size a pipeline has not
    * been given yet. So what a driver reports as -threadExecutionWidth here is Mesa's
    * belief about the chip rather than the chip; it is a hint for choosing a
    * threadgroup size, and the dispatch below checks the size it is actually given
    * against the compiled variant, where the number is the hardware's.
    */
   uint64_t v;
   device->max_threads_per_group =
      compute_cap(device->screen, PIPE_COMPUTE_CAP_MAX_THREADS_PER_BLOCK, &v) ? v : 0;
   device->thread_execution_width =
      compute_cap(device->screen, PIPE_COMPUTE_CAP_SUBGROUP_SIZES, &v) ? v : 1;

   /* And what a bound buffer's offset has to be a multiple of, which an argument
    * buffer's member is the only thing here to have one. Taken from the screen and not
    * from a table of this library's: it is the driver underneath that programs the
    * register, and freedreno answers 64 for both on a6xx where softpipe answers 16 and 4.
    * A zero would mean "no constraint", so it is read as one byte rather than used as a
    * divisor.
    */
   device->ubo_offset_align = MAX2(device->screen->caps.constant_buffer_offset_alignment, 1);
   device->ssbo_offset_align = MAX2(device->screen->caps.shader_buffer_offset_alignment, 1);

   return device;

fail:
   if (device->pipe)
      device->pipe->destroy(device->pipe);
   if (device->screen)
      device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
   return NULL;
}

/* (gl1118) Forget one stage's cached sampler views / sampler states, releasing the context's
 * hold on them first (softpipe's delete is a plain FREE; a context left holding the pointer
 * would be a use-after-free). The cache is only updated after the pipe call succeeds here.
 */
static void
rwa_forget_stage_views(struct rwa_device *device, enum pipe_shader_type stage)
{
   struct pipe_context *pipe = device->pipe;
   unsigned n = device->bound.stage[stage].num_views;

   if (n == 0)
      return;
   pipe->set_sampler_views(pipe, stage, 0, 0, n, false, NULL);
   memset(device->bound.stage[stage].views, 0, sizeof(device->bound.stage[stage].views));
   device->bound.stage[stage].num_views = 0;
}

static void
rwa_forget_stage_samplers(struct rwa_device *device, enum pipe_shader_type stage)
{
   struct pipe_context *pipe = device->pipe;
   unsigned n = device->bound.stage[stage].num_samplers;

   if (n == 0)
      return;
   void *none[RWA_MAX_TEXTURES] = { 0 };
   pipe->bind_sampler_states(pipe, stage, 0, n, none);
   memset(device->bound.stage[stage].samplers, 0, sizeof(device->bound.stage[stage].samplers));
   device->bound.stage[stage].num_samplers = 0;
}

static void
rwa_forget_views_of(struct rwa_device *device, struct pipe_sampler_view *view)
{
   if (view == NULL)
      return;
   for (unsigned st = 0; st < PIPE_SHADER_TYPES; st++) {
      bool mine = false;
      for (unsigned i = 0; i < device->bound.stage[st].num_views; i++) {
         if (device->bound.stage[st].views[i] == view) {
            mine = true;
            break;
         }
      }
      if (mine)
         rwa_forget_stage_views(device, (enum pipe_shader_type) st);
   }
}

static void
rwa_forget_samplers_of(struct rwa_device *device, void *cso)
{
   if (cso == NULL)
      return;
   for (unsigned st = 0; st < PIPE_SHADER_TYPES; st++) {
      bool mine = false;
      for (unsigned i = 0; i < device->bound.stage[st].num_samplers; i++) {
         if (device->bound.stage[st].samplers[i] == cso) {
            mine = true;
            break;
         }
      }
      if (mine)
         rwa_forget_stage_samplers(device, (enum pipe_shader_type) st);
   }
}

void
rwa_device_close(struct rwa_device *device)
{
   if (!device)
      return;
   if (device->pending_fence != NULL)
      device->screen->fence_reference(device->screen, &device->pending_fence, NULL);
   for (unsigned st = 0; st < PIPE_SHADER_TYPES; st++) {
      rwa_forget_stage_views(device, (enum pipe_shader_type) st);
      rwa_forget_stage_samplers(device, (enum pipe_shader_type) st);
   }
   if (device->default_sampler)
      device->pipe->delete_sampler_state(device->pipe, device->default_sampler);
   device->pipe->destroy(device->pipe);
   device->screen->destroy(device->screen);
   free(device);
   glsl_type_singleton_decref();
}

void
rwa_device_flush(struct rwa_device *device)
{
   if (device == NULL || device->pipe == NULL)
      return;
   RWA_LOCK(device);
   /* no fence asked for: this submits what the driver has batched and returns, which is all a caller that
    * is about to hand the surface to the display needs. */
   device->pipe->flush(device->pipe, NULL, 0);
}

const char *
rwa_device_name(struct rwa_device *device)
{
   /* Mesa's own name for the chip it opened ("Adreno 7c+ Gen 3"), which is where
    * -[HakiosMetalDevice name] gets the half it does not read out of the kernel.
    */
   const char *name = device->screen->get_name(device->screen);
   return name ? name : "unknown GPU";
}

struct rwa_buffer *
rwa_buffer_create(struct rwa_device *device, size_t size, char *why, size_t why_size)
{
   RWA_LOCK(device);
   if (size == 0 || size > UINT32_MAX) {
      say(why, why_size, "a buffer of %zu bytes: Gallium sizes a buffer in 32 bits and "
                         "zero is not a buffer", size);
      return NULL;
   }

   struct rwa_buffer *buffer = calloc(1, sizeof(*buffer));
   if (!buffer) {
      say(why, why_size, "out of memory making a buffer");
      return NULL;
   }
   buffer->device = device;
   buffer->size = size;

   /* All three bindings, because which one this buffer is cannot be known yet: Metal's
    * [[buffer(n)]] is one index space and the shader decides whether the parameter at n
    * is `device` (an SSBO) or `constant` (a UBO), and rwa_dispatch binds whichever the
    * module declared. A driver allocating a buffer has no shader in hand at all.
    *
    * PIPE_BIND_INDEX_BUFFER for the same reason one step further out: an application's
    * MTLBuffer becomes an index buffer at the draw that names it one
    * (-drawIndexedPrimitives:...indexBuffer:), not at the allocation, so the bind this
    * resource was created with has to allow it. Neither back end here places a buffer
    * differently for it -- freedreno's buffers are linear whatever the bind is -- but a
    * resource that does not declare what it is used for is a resource the next driver
    * is entitled to put somewhere a draw cannot read.
    *
    * PIPE_USAGE_STAGING: this is memory the processor reads and writes as much as the
    * GPU does, which is what a Metal buffer is, and it is what air_run asks for the
    * buffers it fills and reads back.
    */
   buffer->res = pipe_buffer_create(device->screen,
                                    PIPE_BIND_SHADER_BUFFER | PIPE_BIND_CONSTANT_BUFFER |
                                    PIPE_BIND_INDEX_BUFFER,
                                    PIPE_USAGE_STAGING, size);
   if (!buffer->res) {
      say(why, why_size, "the GPU driver would not allocate %zu bytes. After a few dozen "
                         "allocations in one boot this driver starts refusing outright "
                         "(docs/air.md section 4)", size);
      free(buffer);
      return NULL;
   }

   /* Mapped once, for the buffer's whole life, because the contract has no unmap: the
    * driver holds one pointer and writes through it whenever it likes. That is cheap
    * rather than clever here -- for a linear buffer freedreno's map is the kernel's own
    * mapping of the GEM object, write combined, with no cache of this processor between
    * the program and what the GPU reads (docs/metal.md 10.11), so there is nothing to
    * flush and nothing to copy, and -[MTLBuffer didModifyRange:] has nothing to do.
    *
    * READ as well as WRITE: it is what tells the driver this mapping must be the real
    * buffer and not a write-only staging copy it would upload later.
    */
   buffer->map = pipe_buffer_map(device->pipe, buffer->res,
                                 PIPE_MAP_READ | PIPE_MAP_WRITE, &buffer->xfer);
   if (!buffer->map) {
      say(why, why_size, "%zu bytes were allocated but could not be mapped for the "
                         "processor", size);
      pipe_resource_reference(&buffer->res, NULL);
      free(buffer);
      return NULL;
   }
   return buffer;
}

void *
rwa_buffer_map(struct rwa_buffer *buffer)
{
   if (!buffer)
      return NULL;
   RWA_LOCK(buffer->device);
   return buffer->map;
}

size_t
rwa_buffer_size(struct rwa_buffer *buffer)
{
   if (!buffer)
      return 0;
   RWA_LOCK(buffer->device);
   return buffer->size;
}

void
rwa_buffer_destroy(struct rwa_buffer *buffer)
{
   if (!buffer)
      return;
   RWA_LOCK(buffer->device);
   /* Out of every argument-buffer record that named it, and then its own records go:
    * see argbuf_scrub -- a pointer left in a record is memory this library would
    * dereference at the next draw, where Metal's own stale handle would at worst be
    * read by the GPU.
    */
   argbuf_scrub(buffer->device, buffer, NULL, NULL);
   argbuf_forget_all(buffer);
   pipe_buffer_unmap(buffer->device->pipe, buffer->xfer);
   pipe_resource_reference(&buffer->res, NULL);
   free(buffer);
}

/* Metal's own numbers, which the contract hands over raw (air_metal.h) and which this
 * file is the only one to have to know. Spelled out rather than compared as literals,
 * because a refusal that says "type 9" helps nobody and the names are the vocabulary
 * the caller used.
 */
enum {
   RWA_TYPE_1D = 0, RWA_TYPE_1D_ARRAY = 1,
   RWA_TYPE_2D = 2, RWA_TYPE_2D_ARRAY = 3, RWA_TYPE_2D_MULTISAMPLE = 4,
   RWA_TYPE_CUBE = 5, RWA_TYPE_CUBE_ARRAY = 6,
   RWA_TYPE_3D = 7, RWA_TYPE_2D_MULTISAMPLE_ARRAY = 8, RWA_TYPE_TEXTURE_BUFFER = 9,
};

enum {   /* MTLTextureUsage, a mask */
   RWA_USAGE_SHADER_READ = 0x1, RWA_USAGE_SHADER_WRITE = 0x2,
   RWA_USAGE_RENDER_TARGET = 0x4, RWA_USAGE_PIXEL_FORMAT_VIEW = 0x10,
};

enum {   /* MTLSamplerAddressMode -- and see sampler_state_from_air about its numbering */
   RWA_ADDRESS_CLAMP_TO_EDGE = 0, RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE = 1,
   RWA_ADDRESS_REPEAT = 2, RWA_ADDRESS_MIRROR_REPEAT = 3,
   RWA_ADDRESS_CLAMP_TO_ZERO = 4, RWA_ADDRESS_CLAMP_TO_BORDER = 5,
};

enum {   /* MTLSamplerMinMagFilter, MTLSamplerMipFilter */
   RWA_FILTER_NEAREST = 0, RWA_FILTER_LINEAR = 1,
   RWA_MIP_NOT_MIPMAPPED = 0, RWA_MIP_NEAREST = 1, RWA_MIP_LINEAR = 2,
};

static const char *
texture_type_name(unsigned type)
{
   static const char *const names[] = {
      "MTLTextureType1D", "MTLTextureType1DArray", "MTLTextureType2D",
      "MTLTextureType2DArray", "MTLTextureType2DMultisample", "MTLTextureTypeCube",
      "MTLTextureTypeCubeArray", "MTLTextureType3D", "MTLTextureType2DMultisampleArray",
      "MTLTextureTypeTextureBuffer",
   };
   return type < ARRAY_SIZE(names) ? names[type] : NULL;
}

/*
 * MTLPixelFormat in Gallium's terms, and only where the two name the same bytes.
 *
 * Every entry is a format whose channels are whole bytes or whole 16- or 32-bit words,
 * so the translation is the identity on memory and there is nothing in it to get subtly
 * wrong.
 *
 * What is deliberately absent is everything packed into a 32-bit word -- RGB10A2Unorm,
 * RG11B10Float, RGB9E5, the XR formats. Those names order their channels by one
 * convention and Gallium's by another, and a mistake there does not fail: it shifts a
 * channel by two bits in a texture that still looks like a texture. docs/air.md has
 * both shapes of that already -- zero printed as clamp_to_border by one of Apple's own
 * binaries while it means clamp_to_zero (3.3), and three shaders that "passed" against
 * a 2D texture bound where they sample a 3D one (5). A declined format is one sentence;
 * an almost-right one is a wrong picture nobody reports.
 *
 * THE FOUR PACKED 16-BIT FORMATS ARE HERE, and they were the same refusal until the
 * convention on each side was read rather than assumed. The window server asks for one
 * of them -- MTLPixelFormatBGR5A1Unorm, 43 -- twice a boot, for the home screen.
 *
 * Gallium's side is mechanical: the generated unpackers in u_format_table.c say which
 * bits each name means, and on a little-endian host the FIRST channel of a packed name
 * is at the LEAST significant bits. PIPE_FORMAT_B5G6R5_UNORM reads blue out of bits
 * 0-4, green out of 5-10 and red out of 11-15; PIPE_FORMAT_B5G5R5A1_UNORM reads blue
 * 0-4, green 5-9, red 10-14 and alpha at bit 15.
 *
 * Metal's side is one bit of information: does MTLPixelFormat list a packed format's
 * COLOUR channels from the least significant end or the most? Gallium happens to carry
 * both spellings of every one of these, so the two readings are both expressible and
 * they EXCHANGE RED AND BLUE, leaving the alpha where the name puts it:
 *
 *    Metal                 colours from the LOW end   colours from the HIGH end
 *    40 B5G6R5Unorm        B5G6R5_UNORM               R5G6B5_UNORM
 *    41 A1BGR5Unorm        A1B5G5R5_UNORM             A1R5G5B5_UNORM
 *    42 ABGR4Unorm         A4B4G4R4_UNORM             A4R4G4B4_UNORM
 *    43 BGR5A1Unorm        B5G5R5A1_UNORM             R5G5B5A1_UNORM
 *
 * A THIRD reading -- the whole name from the high end, alpha included, so that 43 would
 * be A1R5G5B5_UNORM -- is the one a reader reaches for next and it is REFUTED, not
 * merely unchosen: moving the one-bit alpha from one end to the other shifts the three
 * five-bit fields by a bit, and re-rendering the measured screen through it puts
 * horizontal striping across every icon. The real screen has none.
 *
 * THE RIGHT COLUMN IS THE ONE TAKEN, and it was a boot that chose it. The left column
 * was an inference -- from Metal's packed 32-bit names, whose layouts other standards
 * fix, and from its array names -- and the inference was wrong. Apple's own compositor,
 * drawing its own home screen through these formats, is what said so: see
 * packed16_served below for the pixel and the arithmetic.
 *
 * The half that is decidable HERE is still measured, and still worth measuring, because
 * it is the half that catches a typo rather than a convention: `air_metal_test
 * --pixel-formats` writes a word with exactly one field set, draws a shader that samples
 * it, and reads which channel came back 1. 15 probes, 15 in the channel the table
 * claims. What that cannot see is which of the two columns Apple meant, because both
 * ends of it are ours -- and that is exactly the part the screen settled.
 */
struct rwa_pixel_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
};

static const struct rwa_pixel_format rwa_pixel_formats[] = {
   {   1, "MTLPixelFormatA8Unorm",         PIPE_FORMAT_A8_UNORM },
   {  10, "MTLPixelFormatR8Unorm",         PIPE_FORMAT_R8_UNORM },
   {  11, "MTLPixelFormatR8Unorm_sRGB",    PIPE_FORMAT_R8_SRGB },
   {  12, "MTLPixelFormatR8Snorm",         PIPE_FORMAT_R8_SNORM },
   {  13, "MTLPixelFormatR8Uint",          PIPE_FORMAT_R8_UINT },
   {  14, "MTLPixelFormatR8Sint",          PIPE_FORMAT_R8_SINT },
   {  20, "MTLPixelFormatR16Unorm",        PIPE_FORMAT_R16_UNORM },
   {  22, "MTLPixelFormatR16Snorm",        PIPE_FORMAT_R16_SNORM },
   {  23, "MTLPixelFormatR16Uint",         PIPE_FORMAT_R16_UINT },
   {  24, "MTLPixelFormatR16Sint",         PIPE_FORMAT_R16_SINT },
   {  25, "MTLPixelFormatR16Float",        PIPE_FORMAT_R16_FLOAT },
   {  30, "MTLPixelFormatRG8Unorm",        PIPE_FORMAT_R8G8_UNORM },
   {  31, "MTLPixelFormatRG8Unorm_sRGB",   PIPE_FORMAT_R8G8_SRGB },
   {  32, "MTLPixelFormatRG8Snorm",        PIPE_FORMAT_R8G8_SNORM },
   {  33, "MTLPixelFormatRG8Uint",         PIPE_FORMAT_R8G8_UINT },
   {  34, "MTLPixelFormatRG8Sint",         PIPE_FORMAT_R8G8_SINT },

   /* The packed 16-bit four, by the reading argued above: the first channel of the
    * Metal name is at the least significant bits, which is also Gallium's rule, so the
    * two names are the same letters in the same order.
    */
   {  40, "MTLPixelFormatB5G6R5Unorm",     PIPE_FORMAT_R5G6B5_UNORM },
   {  41, "MTLPixelFormatA1BGR5Unorm",     PIPE_FORMAT_A1R5G5B5_UNORM },
   {  42, "MTLPixelFormatABGR4Unorm",      PIPE_FORMAT_A4R4G4B4_UNORM },
   {  43, "MTLPixelFormatBGR5A1Unorm",     PIPE_FORMAT_R5G5B5A1_UNORM },
   {  53, "MTLPixelFormatR32Uint",         PIPE_FORMAT_R32_UINT },
   {  54, "MTLPixelFormatR32Sint",         PIPE_FORMAT_R32_SINT },
   {  55, "MTLPixelFormatR32Float",        PIPE_FORMAT_R32_FLOAT },
   {  60, "MTLPixelFormatRG16Unorm",       PIPE_FORMAT_R16G16_UNORM },
   {  62, "MTLPixelFormatRG16Snorm",       PIPE_FORMAT_R16G16_SNORM },
   {  63, "MTLPixelFormatRG16Uint",        PIPE_FORMAT_R16G16_UINT },
   {  64, "MTLPixelFormatRG16Sint",        PIPE_FORMAT_R16G16_SINT },
   {  65, "MTLPixelFormatRG16Float",       PIPE_FORMAT_R16G16_FLOAT },
   {  70, "MTLPixelFormatRGBA8Unorm",      PIPE_FORMAT_R8G8B8A8_UNORM },
   {  71, "MTLPixelFormatRGBA8Unorm_sRGB", PIPE_FORMAT_R8G8B8A8_SRGB },
   {  72, "MTLPixelFormatRGBA8Snorm",      PIPE_FORMAT_R8G8B8A8_SNORM },
   {  73, "MTLPixelFormatRGBA8Uint",       PIPE_FORMAT_R8G8B8A8_UINT },
   {  74, "MTLPixelFormatRGBA8Sint",       PIPE_FORMAT_R8G8B8A8_SINT },
   {  80, "MTLPixelFormatBGRA8Unorm",      PIPE_FORMAT_B8G8R8A8_UNORM },
   {  81, "MTLPixelFormatBGRA8Unorm_sRGB", PIPE_FORMAT_B8G8R8A8_SRGB },
   { 103, "MTLPixelFormatRG32Uint",        PIPE_FORMAT_R32G32_UINT },
   { 104, "MTLPixelFormatRG32Sint",        PIPE_FORMAT_R32G32_SINT },
   { 105, "MTLPixelFormatRG32Float",       PIPE_FORMAT_R32G32_FLOAT },
   { 110, "MTLPixelFormatRGBA16Unorm",     PIPE_FORMAT_R16G16B16A16_UNORM },
   { 112, "MTLPixelFormatRGBA16Snorm",     PIPE_FORMAT_R16G16B16A16_SNORM },
   { 113, "MTLPixelFormatRGBA16Uint",      PIPE_FORMAT_R16G16B16A16_UINT },
   { 114, "MTLPixelFormatRGBA16Sint",      PIPE_FORMAT_R16G16B16A16_SINT },
   { 115, "MTLPixelFormatRGBA16Float",     PIPE_FORMAT_R16G16B16A16_FLOAT },
   /* (hakios, metal 186) THE XR (WIDE COLOUR) FORMATS CoreAnimation reaches for once
    * the device claims iOS_GPUFamily3_v1: it builds P0551Xm_Tlut... against pixel format
    * 551 and refuses to start the window server without it (metal185's boot loop). 551 is
    * not in the public MTLPixelFormat enum; 552..555 are the BGRA10_XR/BGR10_XR pair and
    * their sRGB twins, and 551 sits with them, so all five are 10-bit BGR with a 2-bit
    * alpha. But the memory under one of these surfaces is NOT ten-bit: the kernel's
    * MiniIOSurface.cpp substitutes 'b3a8', 'w40a', 'w30r' and 'l10r' with 'BGRA' of the
    * same geometry (userland/src/hakiosdrawable.m's table says the same), so the honest
    * mapping for all six is BGRA8 -- the values a shader writes are clamped to [0, 1]
    * either way, and a ten-bit pipe format over eight-bit pixels would compute the wrong
    * colours rather than fail. metal 186 mapped 551 to B10G10R10A2, which built and then
    * hit 550; this is the mapping the kernel actually backs.
    */
   { 550, "MTLPixelFormat(550)",           PIPE_FORMAT_B8G8R8A8_UNORM },
   { 551, "MTLPixelFormat(551)",           PIPE_FORMAT_B8G8R8A8_UNORM },
   { 552, "MTLPixelFormatBGRA10_XR",       PIPE_FORMAT_B8G8R8A8_UNORM },
   { 553, "MTLPixelFormatBGRA10_XR_sRGB",  PIPE_FORMAT_B8G8R8A8_UNORM },
   { 554, "MTLPixelFormatBGR10_XR",        PIPE_FORMAT_B8G8R8A8_UNORM },
   { 555, "MTLPixelFormatBGR10_XR_sRGB",   PIPE_FORMAT_B8G8R8A8_UNORM },
   { 123, "MTLPixelFormatRGBA32Uint",      PIPE_FORMAT_R32G32B32A32_UINT },
   { 124, "MTLPixelFormatRGBA32Sint",      PIPE_FORMAT_R32G32B32A32_SINT },
   { 125, "MTLPixelFormatRGBA32Float",     PIPE_FORMAT_R32G32B32A32_FLOAT },

   /* Depth and stencil. These are in the same table because a depth texture is a
    * texture (air_metal.h) and every caller asks for one the same way; what the format
    * changes is which binding it can have and how its texels are read, and both of
    * those are decided from the format itself below, never from a second list.
    *
    * The four are the ones iOS has and Gallium names the same bytes for. The depth
    * aspect of each is the identity on memory -- 16-bit normalised, 32-bit float -- and
    * Z32_FLOAT_S8X24_UINT is Gallium's spelling of "32-bit depth, 8-bit stencil, the
    * rest padding", which is Metal's Depth32Float_Stencil8 exactly. What this library
    * never does is pack or unpack those by hand: rwa_depth_read goes through
    * util_format's own unpackers, because the one thing worse than declining a depth
    * format is returning a depth that is nearly right.
    */
   /* (hakios) The window server's wide-colour framebuffer: format 500, which the iOS 16.5 SDK's header does not name
    * (its XR formats are 552-555) and whose memory the surface reports as 10:10:10:2. Both numberings are here, in the
    * layout Apple's packed 30-bit types have (alpha high, then R G B from the top), which Gallium calls B10G10R10A2. */
   { 500, "window server's BGRA10_XR (500)", PIPE_FORMAT_B10G10R10A2_UNORM },
   { 501, "window server's BGRA10_XR_sRGB (501)", PIPE_FORMAT_B10G10R10A2_UNORM },
   { 552, "MTLPixelFormatBGRA10_XR",       PIPE_FORMAT_B10G10R10A2_UNORM },
   { 553, "MTLPixelFormatBGRA10_XR_sRGB",  PIPE_FORMAT_B10G10R10A2_UNORM },
   { 250, "MTLPixelFormatDepth16Unorm",    PIPE_FORMAT_Z16_UNORM },
   { 252, "MTLPixelFormatDepth32Float",    PIPE_FORMAT_Z32_FLOAT },
   { 253, "MTLPixelFormatStencil8",        PIPE_FORMAT_S8_UINT },
   { 260, "MTLPixelFormatDepth32Float_Stencil8", PIPE_FORMAT_Z32_FLOAT_S8X24_UINT },
};

/* Whether a format carries each aspect, asked of Mesa's own description rather than of
 * the MTLPixelFormat number: one reader for "has this a depth?" means a format added to
 * the table above cannot be half-handled.
 */
static bool
format_has_depth(enum pipe_format f)
{
   return util_format_has_depth(util_format_description(f));
}

static bool
format_has_stencil(enum pipe_format f)
{
   return util_format_has_stencil(util_format_description(f));
}

static bool
format_is_depth_stencil(enum pipe_format f)
{
   return format_has_depth(f) || format_has_stencil(f);
}

/*
 * THE FOUR PACKED 16-BIT FORMATS ARE OFF BY DEFAULT, and that is not timidity: the
 * table above says which pipe_format each Metal name means under the reading taken,
 * and `air_metal_test --pixel-formats` measures that THIS LIBRARY implements that
 * reading exactly -- 15 probes, a word with one field set, a real draw, 15 in the
 * channel the reading claims. What no measurement on this machine can reach is whether
 * the reading is APPLE's. Nothing here states the bit positions: Apple's own
 * MTLPixelFormat.h carries no comment on them and Metal.framework's binary carries the
 * names and the values and no layout. The remaining support is an inference from the
 * packed 32-bit formats whose layouts other standards fix -- RGB9E5Float, RG11B10Float,
 * RGB10A2Unorm, all of which put the FIRST-NAMED channel in the LOW bits -- and an
 * inference is not a measurement.
 *
 * The experiment that settles it needs Apple's own code to display a word this library
 * wrote, which is a boot and not a test here: under the other reading red and blue are
 * exchanged, so a surface this port draws cyan would be yellow and the other way round.
 * SERVED BY DEFAULT NOW, and the order is the MIRROR of what it was. The boot that
 * served them under the first reading drew the home screen's wallpaper layer -- flat,
 * unblended, the bottom of the stack and 8 004 sampled pixels of it -- as exactly
 * (255, 12, 12) where the wallpaper is blue. That is the sign this file wrote down in
 * advance: under the other reading red and blue are exchanged. Inverting that pixel
 * through our own packing and back out through each candidate layout, the only
 * readings that make it a blue are the ones with red and blue exchanged, and of those
 * only the PURE EXCHANGE -- same field offsets, same widths -- leaves the rest of the
 * picture clean: moving the one-bit alpha as well misaligns the five-bit fields and
 * shows as visible striping across the icons, which the real screen does not have.
 * Re-rendered through the exchange, the whole page reads as iOS: a solid blue ground,
 * white labels, a blue-to-violet Weather icon with a white cloud (logs/packed.png).
 *
 * So Gallium's names and Metal's run in OPPOSITE directions over the colour channels,
 * with the alpha where the name puts it -- Metal's B5G6R5 is Gallium's R5G6B5, Metal's
 * BGR5A1 is Gallium's R5G5B5A1. All four of the first mappings were made by one rule
 * and one measurement falsified the rule, so all four move together.
 *
 * `RWA_PACKED16=0` declines them again, which is how the boot before this one ran and
 * is what to set if they ever need taking out of the picture; nothing else is a knob
 * here.
 *
 * Read once, because a texture is created per frame and getenv is not free.
 */
static bool
packed16_served(void)
{
   static int on = -1;
   if (on < 0) {
      const char *v = getenv("RWA_PACKED16");
      on = !(v && *v == '0');
   }
   return on != 0;
}

static const struct rwa_pixel_format *
pixel_format(unsigned mtl)
{
   if (mtl >= 40 && mtl <= 43 && !packed16_served())
      return NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_pixel_formats); i++)
      if (rwa_pixel_formats[i].mtl == mtl)
         return &rwa_pixel_formats[i];
   return NULL;
}

/* What a format this library declines is, so the refusal can say it instead of
 * printing a number. The ranges are Metal's own enumeration, grouped the way Metal
 * groups them, and each carries the reason it is not in the table above -- the reason
 * differs per family, and "unsupported" would hide which of them it is.
 */
static const char *
pixel_format_refusal(unsigned f)
{
   if (f == 0)
      return "MTLPixelFormatInvalid, which is what a descriptor nobody filled in holds";
   if (f >= 40 && f <= 43)
      return "one of Metal's 16-bit packed colour formats (B5G6R5, A1BGR5, ABGR4, BGR5A1), "
             "which this library serves by default and RWA_PACKED16=0 has taken out of the "
             "picture. Declining them costs the home screen its icons, so this is a "
             "measurement switch and not a setting";
   if (f == 44)
      return "MTLPixelFormatBGRA4Unorm, which Metal.framework's own enumeration carries at "
             "44 and this device's MTLPixelFormat.h does not declare at all: a format no "
             "public header names is one whose layout nothing here can read";
   if (f >= 90 && f <= 94)
      return "one of Metal's formats packed into a 32-bit word (RGB10A2, RG11B10, RGB9E5, "
             "BGR10A2), whose field order and bias this library will not guess: an error of "
             "two bits in a channel is a picture, not a failure";
   if (f >= 130 && f <= 153)
      return "one of the BC compressed formats, whose texels come in blocks this library "
             "cannot make and whose rows are not rows of pixels";
   if (f >= 160 && f <= 167)
      return "one of the PVRTC compressed formats, whose texels come in blocks this library "
             "cannot make";
   if (f >= 170 && f <= 183)
      return "one of the EAC or ETC2 compressed formats, whose texels come in blocks this "
             "library cannot make";
   if (f >= 186 && f <= 236)
      return "one of the ASTC compressed formats, whose texels come in blocks this library "
             "cannot make";
   if (f == 240 || f == 241)
      return "one of Metal's packed 4:2:2 video formats (GBGR422, BGRG422), where one block "
             "holds two texels and a region in texels is not a region in bytes";
   /* The four depth and stencil formats iOS has are in the table above; these are the
    * rest of Metal's enumeration between them, and each is declined for its own reason
    * rather than for being a depth format.
    */
   if (f == 255)
      return "MTLPixelFormatDepth24Unorm_Stencil8, which Metal's own header marks "
             "API_UNAVAILABLE(ios) -- this device answers NO to "
             "-isDepth24Stencil8PixelFormatSupported, and a format the device says it "
             "does not have must not be allocatable through it";
   if (f == 261 || f == 262)
      return "one of the X*_Stencil8 formats, which is not a texture but a view of the "
             "stencil aspect of one made as Depth32Float_Stencil8: it comes from "
             "-newTextureViewWithPixelFormat:, which this library does not do, and "
             "rwa_depth_read asks for an aspect of the texture itself instead";
   if (f >= 250 && f <= 262)
      return "a depth or stencil format of Metal's enumeration that this library has no "
             "Gallium equivalent for by name";
   if (f >= 554 && f <= 555)
      return "one of Apple's extended-range XR formats without alpha, which this library "
             "declines: its memory layout is a 30-bit word and the surface the window server "
             "hands over is always 10:10:10:2";
   return "not a value of MTLPixelFormat this library knows: either a format newer than the "
          "iOS 16.5 SDK's or none at all";
}

/* Where an imported texture's memory comes from: an IOSurface by its ID, with the offset
 * and the row length the kernel reported about it. NULL everywhere below means "allocate",
 * which is rwa_texture_create's whole difference from rwa_texture_from_surface.
 */
struct rwa_surface_import {
   int id;
   unsigned offset, row_bytes;
};

static struct rwa_texture *
texture_of_shape(struct rwa_device *device, const struct rwa_texture_shape *shape,
                 const struct rwa_surface_import *import, char *why, size_t why_size)
{
   if (!shape) {
      say(why, why_size, "a texture with no descriptor");
      return NULL;
   }
   rwa_trace("texture: shape fmt %u %ux%u type %u usage %#x import %d", shape->pixel_format,
             shape->width, shape->height, shape->type, shape->usage, import ? import->id : 0);

   const struct rwa_pixel_format *fmt = pixel_format(shape->pixel_format);
   if (!fmt) {
      say(why, why_size, "pixel format %u is %s", shape->pixel_format,
          pixel_format_refusal(shape->pixel_format));
      return NULL;
   }

   /* Metal's descriptor defaults these to 1 and never to 0, so a zero is a caller's
    * struct that was filled in only as far as it cared about. Taken as one rather than
    * refused: a texture with no texels at all is still refused below, on the width,
    * which is the field no descriptor leaves out.
    */
   unsigned width = shape->width;
   unsigned height = shape->height ? shape->height : 1;
   unsigned depth = shape->depth ? shape->depth : 1;
   unsigned layers = shape->array_length ? shape->array_length : 1;
   unsigned mips = shape->mip_levels ? shape->mip_levels : 1;
   unsigned samples = shape->sample_count ? shape->sample_count : 1;

   const char *type_name = texture_type_name(shape->type);
   if (!type_name) {
      say(why, why_size, "texture type %u is not one of MTLTextureType's ten", shape->type);
      return NULL;
   }
   /* Multisample is a property of the TYPE in Metal and of the sample count in Gallium,
    * and the two have to be made to agree in both directions (below, and in
    * attachment_shape_fits for a pass). This is the Metal side of that.
    */
   bool multisample = shape->type == RWA_TYPE_2D_MULTISAMPLE ||
                      shape->type == RWA_TYPE_2D_MULTISAMPLE_ARRAY;

   /*
    * What an imported surface can be, and every one of these is a refusal rather than a
    * silent adjustment. The surface is row-major memory somebody else laid out, and all
    * freedreno is told about that layout is one pitch (fd_resource_from_handle sets
    * layout.pitch0 = handle->stride and slice 0's offset, and nothing else). So a mip
    * chain, an array, a cube or a second sample would need this side and the allocator to
    * have agreed on where the extra levels live -- and no such agreement exists. A
    * drawable is none of those things: -[CAMetalLayer nextDrawable] asks for a plain 2D
    * texture, mipmapped: NO, one slice (docs/metal.md 10.46).
    */
   if (import) {
      if (shape->type != RWA_TYPE_2D) {
         say(why, why_size, "a %s over an IOSurface: an imported surface is row-major "
                            "memory with one pitch, and only a MTLTextureType2D can be laid "
                            "over it without an agreement about where further levels live",
             type_name);
         return NULL;
      }
      if (mips != 1) {
         say(why, why_size, "%u mip levels over an IOSurface: the import is told one pitch "
                            "and nothing about smaller levels, so there is nowhere for them "
                            "to be", mips);
         return NULL;
      }
      if (layers != 1 || depth != 1) {
         say(why, why_size, "%u slices and a depth of %u over an IOSurface: the import is "
                            "one plane of one image", layers, depth);
         return NULL;
      }
      if (import->row_bytes == 0) {
         say(why, why_size, "an IOSurface with no bytes a row: the import takes the pitch "
                            "from the caller and cannot guess it");
         return NULL;
      }
   }

   enum pipe_texture_target target;
   unsigned array_size = 1;
   switch (shape->type) {
   case RWA_TYPE_1D:
   case RWA_TYPE_1D_ARRAY:
      if (height != 1 || depth != 1) {
         say(why, why_size, "a %s of %ux%ux%u: a 1D texture has one row and one slice",
             type_name, width, height, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_1D ? PIPE_TEXTURE_1D : PIPE_TEXTURE_1D_ARRAY;
      array_size = shape->type == RWA_TYPE_1D ? 1 : layers;
      break;
   case RWA_TYPE_2D:
   case RWA_TYPE_2D_ARRAY:
      if (depth != 1) {
         say(why, why_size, "a %s with a depth of %u: a 2D texture has one slice, and an "
                            "array of them is arrayLength and not depth", type_name, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_2D ? PIPE_TEXTURE_2D : PIPE_TEXTURE_2D_ARRAY;
      array_size = shape->type == RWA_TYPE_2D ? 1 : layers;
      break;
   case RWA_TYPE_CUBE:
   case RWA_TYPE_CUBE_ARRAY:
      if (width != height || depth != 1) {
         say(why, why_size, "a %s of %ux%ux%u: a cube's faces are square", type_name, width,
             height, depth);
         return NULL;
      }
      /* Gallium counts the six faces in array_size, so a cube array is six slices per
       * cube. Metal counts them in the type instead, which is why this is a
       * translation and not a copy.
       */
      target = shape->type == RWA_TYPE_CUBE ? PIPE_TEXTURE_CUBE : PIPE_TEXTURE_CUBE_ARRAY;
      array_size = 6 * (shape->type == RWA_TYPE_CUBE ? 1 : layers);
      break;
   case RWA_TYPE_3D:
      if (shape->array_length > 1) {
         say(why, why_size, "a %s with an arrayLength of %u: Metal has no array of 3D "
                            "textures", type_name, shape->array_length);
         return NULL;
      }
      target = PIPE_TEXTURE_3D;
      break;
   case RWA_TYPE_2D_MULTISAMPLE:
   case RWA_TYPE_2D_MULTISAMPLE_ARRAY:
      /*
       * Gallium has no multisample TARGET. A multisample texture is PIPE_TEXTURE_2D (or
       * _2D_ARRAY) with nr_samples above one, and every per-sample thing hangs off that
       * one number: freedreno multiplies the layout's bytes per texel by it
       * (fd_resource_layout_init, "layout->cpp *= fd_resource_nr_samples"), and a
       * framebuffer's sample count is read back off the attachment's resource rather
       * than taken from the framebuffer state (util_framebuffer_get_num_samples). So
       * the target is a plain 2D texture's and the sample count below is the whole of
       * the difference.
       */
      if (depth != 1) {
         say(why, why_size, "a %s with a depth of %u: a 2D texture has one slice, and an "
                            "array of them is arrayLength and not depth", type_name, depth);
         return NULL;
      }
      target = shape->type == RWA_TYPE_2D_MULTISAMPLE ? PIPE_TEXTURE_2D
                                                      : PIPE_TEXTURE_2D_ARRAY;
      array_size = shape->type == RWA_TYPE_2D_MULTISAMPLE ? 1 : layers;
      break;
   case RWA_TYPE_TEXTURE_BUFFER:
      /* The frontend refuses a texture buffer by name as well (docs/air.md section 5);
       * it is a buffer with a texture's interface, and rwa_buffer_create is where one
       * comes from.
       */
      say(why, why_size, "a %s: this is a buffer behind a texture's interface, which the "
                         "frontend refuses on the shader side too", type_name);
      return NULL;
   default:
      unreachable("texture_type_name admitted a type this switch does not");
   }

   if (width == 0) {
      say(why, why_size, "a %s that is no texels wide", type_name);
      return NULL;
   }
   /*
    * The sample count, by Metal's own rules about it -- and these are quoted rather than
    * deduced. The sentences are in Metal itself, in the __cstring of
    * /System/Library/Frameworks/Metal.framework/Metal (0x181b6915f and 0x181b690c5 in
    * this device's shared cache), not in MetalTools: they are what every device enforces
    * and not what the validation layer adds.
    *
    *   "MTLTextureDescriptor sampleCount must be > 1 for multisample textures."
    *   "MTLTextureDescriptor mipmapLevelCount must equal 1 for multisample textures."
    *
    * A one-sample multisample texture is the tempting thing to allow, because Gallium
    * would make one happily -- nr_samples 0 and 1 are the same resource -- and it would
    * let the six multisample fragment shaders of AppleMetalGLRenderer run with their
    * loop over samples executing once. It is refused because that is exactly a pass for
    * the wrong reason: with one sample the sample index can only ever be 0, so a shader
    * reading sample i and a shader ignoring i entirely print the same pixel, and the
    * descriptor is one Metal would have refused.
    */
   if (!multisample && samples != 1) {
      say(why, why_size, "a %s with a sampleCount of %u: only a multisample type has more "
                         "than one sample per texel", type_name, samples);
      return NULL;
   }
   if (multisample && samples < 2) {
      say(why, why_size, "a %s with a sampleCount of %u: Metal's own rule is "
                         "\"MTLTextureDescriptor sampleCount must be > 1 for multisample "
                         "textures\", and a texture of one sample is a MTLTextureType2D",
          type_name, shape->sample_count);
      return NULL;
   }
   if (multisample && mips != 1) {
      say(why, why_size, "a %s with a mipmapLevelCount of %u: Metal's own rule is "
                         "\"MTLTextureDescriptor mipmapLevelCount must equal 1 for "
                         "multisample textures\", and there is no filtered fetch from a "
                         "multisample texture for a smaller level to serve", type_name,
          mips);
      return NULL;
   }

   /* A mip chain no larger than the texture: with more levels than halvings the extra
    * ones are 1x1 of nothing, and a shader asking for level 7 of a 4x4 texture is a
    * shader that believes something else about the image it was given.
    */
   unsigned halvings = 1;
   for (unsigned e = MAX3(width, height, depth); e > 1; e >>= 1)
      halvings++;
   if (mips > halvings) {
      say(why, why_size, "%u mip levels of a %ux%ux%u texture, which has %u", mips, width,
          height, depth, halvings);
      return NULL;
   }

   /* MTLTextureUsage, which decides one thing here: whether the GPU is told this
    * texture can be stored to. MTLTextureUsageUnknown (zero) is Metal's "assume
    * anything", so it means both; a usage with neither read nor write in it
    * (PixelFormatView alone) still has to be allocatable and readable back, so it is
    * given the sampled binding.
    */
   unsigned known = RWA_USAGE_SHADER_READ | RWA_USAGE_SHADER_WRITE |
                    RWA_USAGE_RENDER_TARGET | RWA_USAGE_PIXEL_FORMAT_VIEW;
   if (shape->usage & ~known) {
      say(why, why_size, "usage bits 0x%x are not MTLTextureUsage's, and this library will "
                         "not guess what they allow", shape->usage & ~known);
      return NULL;
   }
   bool read = shape->usage == 0 || (shape->usage & RWA_USAGE_SHADER_READ);
   bool write = shape->usage == 0 || (shape->usage & RWA_USAGE_SHADER_WRITE);

   /* A depth or stencil format turns the same usage bits into a different binding, and
    * the difference is not a convention: Gallium has PIPE_BIND_DEPTH_STENCIL where it
    * has PIPE_BIND_RENDER_TARGET for colour, and freedreno answers for a Z format only
    * when asked about that one (a6xx/fd6_screen.cc hands the format to fd6_pipe2depth
    * under PIPE_BIND_DEPTH_STENCIL and nothing else). Asked as a render target, every
    * depth format would be declined with a sentence about the GPU that is really about
    * the question.
    *
    * MTLTextureUsageShaderWrite on one is refused rather than dropped: Metal has no
    * depth format a shader stores to and Gallium has no image binding for one, so the
    * texture could only be bound where it would not be written -- which is the shape of
    * failure this library exists to avoid. With usage 0, Metal's "assume anything", the
    * write is simply not assumed.
    */
   /* A multisample texture is the other kind a shader cannot store to, and both sides
    * say so. Metal's MSL has no writable multisample texture at all -- texture2d_ms
    * takes access::read and nothing else -- and freedreno refuses
    * PIPE_BIND_SHADER_IMAGE outright for any sample count above zero
    * (a6xx/fd6_screen.cc, "if (sample_count > 0) return false"), which is the check
    * that once held eighteen kernels on the wrong question (docs/metal.md 10.21). So an
    * explicit MTLTextureUsageShaderWrite is refused by name, and usage 0 -- Metal's
    * "assume anything" -- simply does not assume the write.
    */
   if (multisample && (shape->usage & RWA_USAGE_SHADER_WRITE)) {
      say(why, why_size, "a %s with MTLTextureUsageShaderWrite: Metal has no multisample "
                         "texture a shader stores to (texture2d_ms takes access::read and "
                         "nothing else) and neither has this GPU, which declines an image "
                         "binding for any sample count above one, so there is no binding "
                         "this could be given", type_name);
      return NULL;
   }
   if (multisample)
      write = false;

   bool depth_stencil = format_is_depth_stencil(fmt->pipe);
   if (depth_stencil && (shape->usage & RWA_USAGE_SHADER_WRITE)) {
      say(why, why_size, "a %s of %s with MTLTextureUsageShaderWrite: no shader stores to "
                         "a depth or stencil texture, in Metal or on this GPU, so there is "
                         "no binding this could be given", type_name, fmt->name);
      return NULL;
   }
   if (depth_stencil)
      write = false;

   unsigned bind = (read ? PIPE_BIND_SAMPLER_VIEW : 0) |
                   (write ? PIPE_BIND_SHADER_IMAGE : 0) |
                   ((shape->usage & RWA_USAGE_RENDER_TARGET) || (depth_stencil && !shape->usage)
                       ? (depth_stencil ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET)
                       : 0);
   if (!bind) {
      bind = PIPE_BIND_SAMPLER_VIEW;
      read = true;
   }

   /* Gallium counts a texture that is not multisampled as zero samples, not one,
    * everywhere a sample count is asked for -- and the difference is not cosmetic here.
    * freedreno's fd6_screen_is_format_supported refuses PIPE_BIND_SHADER_IMAGE outright
    * when the sample count is above zero (a6xx/fd6_screen.cc: "if (sample_count > 0)
    * return false"), so asking with one -- which is what `samples` holds for every
    * texture this far, the multisample types having been refused above -- made the
    * Adreno decline RGBA32Uint, RGBA32Float, R32*, RGBA8Unorm and every other format as
    * a texture the shader writes. That was measured on the device: five candidates, all
    * five refused with this file's own sentence, and no image kernel could be served.
    * air_run never meets it because it never asks is_format_supported and creates its
    * resources with nr_samples left at zero (air_run.c, image_shapes). So a
    * non-multisample texture is zero samples to both the query and resource_create,
    * and a multisample one is its own count to both.
    */
   unsigned query_samples = samples > 1 ? samples : 0;

   /* Asked before it is allocated, so that a format the driver does not do for this
    * binding is a sentence naming both rather than a NULL from resource_create naming
    * neither. WHICH sample counts exist is the back end's answer and not a list here:
    * freedreno's a6xx takes 1, 2 and 4 and declines 8 (a6xx/fd6_screen.cc,
    * valid_sample_count, where 8 is commented out because it moves the LRZ width),
    * while softpipe declines every count above one for every format and binding there
    * is (softpipe/sp_screen.c: "if (sample_count > 1) return false", and
    * caps->fake_sw_msaa, which asks the frontend to pretend with one sample).
    */
   if (!device->screen->is_format_supported(device->screen, fmt->pipe, target,
                                            query_samples, query_samples, bind)) {
      char ms[48] = "";
      if (query_samples)
         snprintf(ms, sizeof(ms), " of %u samples per texel", query_samples);
      say(why, why_size, "%s cannot give %s as a %s%s%s%s", rwa_device_name(device),
          fmt->name, type_name, ms,
          write ? " the shader writes" : " the shader samples",
          !(bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL)) ? ""
             : depth_stencil ? " and tests depth in" : " and renders to");
      return NULL;
   }

   struct rwa_texture *texture = calloc(1, sizeof(*texture));
   if (!texture) {
      say(why, why_size, "out of memory making a texture");
      return NULL;
   }
   texture->device = device;
   texture->shape = *shape;
   texture->format_name = fmt->name;
   texture->layers = array_size;
   texture->shader_read = read;
   texture->shader_write = write;

   struct pipe_resource templ = {
      .target = target, .format = fmt->pipe,
      .width0 = width, .height0 = height, .depth0 = depth,
      .array_size = array_size, .last_level = mips - 1, .nr_samples = query_samples,
      .bind = bind, .usage = PIPE_USAGE_DEFAULT };

   if (import) {
      /*
       * Memory somebody else allocated, by the one route this port has: the ID goes where
       * Linux puts a dmabuf file descriptor, and freedreno's import on Darwin already
       * means exactly that (freedreno_bo.c, fd_bo_from_dmabuf_drm: "what comes in here is
       * an IOSurface, and the file descriptor its ID", and the kernel answers it as
       * kHakiosSurface). PIPE_BIND_SHARED is deliberately NOT added to the template:
       * fd_resource_from_handle sets is_shared on the resource itself, which is the flag
       * that matters, and a bind bit the is_format_supported query above was not made with
       * would be a question asked twice and answered once.
       *
       * The modifier is linear and that is not a fallback: MINISURF_ROW_ALIGN is 64, the
       * surface has no tiling and no UBWC metadata, and fd6_layout_resource_for_modifier
       * on DRM_FORMAT_MOD_LINEAR only notes "not UBWC" and returns success.
       */
      struct winsys_handle whandle = {
         .type = WINSYS_HANDLE_TYPE_FD,
         .handle = (unsigned) import->id,
         .stride = import->row_bytes,
         .offset = import->offset,
         .modifier = DRM_FORMAT_MOD_LINEAR,
      };

      /*
       * freedreno's own two conditions, checked here so that a failure names the number
       * that failed rather than leaving a NULL to be guessed at. Both are in
       * fd_resource_from_handle: the pitch must be at least width x bytes-per-texel, and
       * fdl_pitch over it must equal it -- which for a6xx means already aligned to
       * 1 << pitchalign, and pitchalign is at least 6. Sixty-four bytes, and the kernel's
       * own surfaces are aligned to exactly that (MINISURF_ROW_ALIGN), so this is an
       * agreement between two trees and not a hurdle.
       */
      unsigned texel = util_format_get_blocksize(fmt->pipe);
      if (import->row_bytes < width * texel) {
         say(why, why_size, "IOSurface %d has %u bytes a row, and %u texels of %u bytes "
                            "need at least %u: this GPU's import refuses a pitch narrower "
                            "than the image", import->id, import->row_bytes, width, texel,
             width * texel);
         free(texture);
         return NULL;
      }
      /* (hakios) 16 and not 64: panfrost's own requirement is per format (16 for the YUV formats, 64 for
       * BGRA), and refusing a 1136-byte YUV row because it is not a multiple of 64 refused a surface the GPU
       * would have taken -- and a refusal here is a nil the window server does not test. The formats that
       * need 64 are refused by panfrost itself, by name, further down. */
      if (import->row_bytes % 16 != 0) {
         say(why, why_size, "IOSurface %d has %u bytes a row, which is not a multiple of "
                            "16: no GPU here fetches a row from an address that is not", import->id,
             import->row_bytes);
         free(texture);
         return NULL;
      }

      /*
       * The machine, AFTER the request has been checked and not before. softpipe HAS a
       * resource_from_handle; the winsys under it is null_sw_winsys, whose
       * displaytarget_from_handle is "return NULL" with no reason given, so an import
       * there fails for a reason that has nothing to do with the surface -- and if this
       * came first it would hide every refusal above it, so a build machine could never
       * exercise them and the sentence's own claim that the rest is fine would be a
       * claim about something nobody looked at.
       */
      if (device->software || !device->screen->resource_from_handle) {
         say(why, why_size, "%s imports no memory: a texture over an IOSurface is the "
                            "GPU's own import path (fd_resource_from_handle over the "
                            "kernel's kHakiosSurface), and a rasterizer in plain C has "
                            "nowhere to put somebody else's pages. Everything else about "
                            "this request was checked and is fine: a %ux%u %s of %s with "
                            "%u bytes a row", rwa_device_name(device), width, height,
             type_name, fmt->name, import->row_bytes);
         free(texture);
         return NULL;
      }

      texture->res = device->screen->resource_from_handle(device->screen, &templ, &whandle,
                                                          PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
      if (!texture->res) {
         /*
          * Everything this side could check has been checked, so no reason is invented
          * here. What is left, named as what is left: the kernel declining to hand the
          * surface's memory over -- which it does for a surface built around memory of a
          * process's own -- and a surface ID the kernel's table does not hold.
          */
         say(why, why_size, "%s would not take IOSurface %d as a %ux%u %s of %s with %u "
                            "bytes a row from offset %u, and the pitch and the shape are "
                            "both acceptable, so what is left is the surface itself: the "
                            "kernel will not give the GPU a surface whose pixels are "
                            "memory of a process's own, and it knows nothing of an ID that "
                            "was never made shareable", rwa_device_name(device), import->id,
             width, height, type_name, fmt->name, import->row_bytes, import->offset);
         free(texture);
         return NULL;
      }
      return texture;
   }

   texture->res = device->screen->resource_create(device->screen, &templ);
   if (!texture->res) {
      say(why, why_size, "the GPU driver would not allocate a %ux%ux%u %s of %s. After a few "
                         "dozen allocations in one boot this driver starts refusing outright "
                         "(docs/air.md section 4)", width, height, depth, type_name,
          fmt->name);
      free(texture);
      return NULL;
   }
   return texture;
}

struct rwa_texture *
rwa_texture_create(struct rwa_device *device, const struct rwa_texture_shape *shape,
                   char *why, size_t why_size)
{
   RWA_LOCK(device);
   return texture_of_shape(device, shape, NULL, why, why_size);
}

struct rwa_texture *
rwa_texture_from_surface(struct rwa_device *device, const struct rwa_texture_shape *shape,
                         int surface_id, unsigned offset, unsigned row_bytes, char *why,
                         size_t why_size)
{
   RWA_LOCK(device);
   /*
    * A surface ID of zero is not a surface. IOSurfaceGetID answers 0 for one that was
    * never made shareable, and the kernel's table has nothing at 0 either, so this would
    * reach freedreno as an import of nothing and come back as the pitch sentence above --
    * which would name the wrong thing.
    */
   if (surface_id <= 0) {
      say(why, why_size, "IOSurface %d is not a surface: an ID of zero is what a surface "
                         "that was never made shareable answers, and there is nothing for "
                         "the kernel to look up", surface_id);
      return NULL;
   }
   const struct rwa_surface_import import = {
      .id = surface_id, .offset = offset, .row_bytes = row_bytes };

   return texture_of_shape(device, shape, &import, why, why_size);
}

void
rwa_texture_destroy(struct rwa_texture *texture)
{
   if (!texture)
      return;
   RWA_LOCK(texture->device);
   argbuf_scrub(texture->device, NULL, texture, NULL);
   /* The view first: it holds a reference of its own on the resource. rwa_render_draw now
    * leaves a stage's sampler views bound between draws (gl1118), so drop any cached hold on
    * this view before destroying it.
    */
   if (texture->view) {
      rwa_forget_views_of(texture->device, texture->view);
      texture->device->pipe->sampler_view_destroy(texture->device->pipe, texture->view);
   }
   if (texture->surface) {
      struct rwa_device *device = texture->device;
      bool bound = device->bound.fb_valid && device->bound.depth == texture->surface;

      for (unsigned i = 0; i < device->bound.colour_count && !bound; i++)
         if (device->bound.colour[i] == texture->surface)
            bound = true;
      if (bound) {
         /* the framebuffer is given back before its surface is freed: a context left holding a surface
          * whose texture is gone is the use-after-free this comment exists to prevent. */
         device->pipe->set_framebuffer_state(device->pipe, &(struct pipe_framebuffer_state){ 0 });
         device->bound.fb_valid = false;
         device->bound.colour_count = 0;
         device->bound.depth = NULL;
      }
      device->pipe->surface_destroy(device->pipe, texture->surface);
   }
   pipe_resource_reference(&texture->res, NULL);
   free(texture);
}

/*
 * A region of a texture, as Gallium wants it, and everything that will not fit in one
 * refused.
 *
 * Two conventions meet here and only one of them is the obvious one: a slice of a 2D
 * array or a face of a cube goes in box.z, and a slice of a 1D ARRAY goes in box.y.
 * softpipe asserts exactly that (sp_texture.c, softpipe_transfer_map), so a 1D array
 * written through z lands on the wrong slice -- and in a release build, where that
 * assertion is compiled out, it lands there quietly.
 */
static bool
texture_box(const struct rwa_texture *texture, unsigned level, unsigned layer,
            const unsigned origin[3], const unsigned size[3], struct pipe_box *box,
            char *why, size_t why_size)
{
   const struct pipe_resource *res = texture->res;
   /* origin and size may both be left out, which is the whole level: a caller filling
    * a texture it has just made has nothing else to say, and -replaceRegion: with the
    * texture's own region is what it would write.
    */
   unsigned o[3] = { origin ? origin[0] : 0, origin ? origin[1] : 0, origin ? origin[2] : 0 };

   if (level > res->last_level) {
      say(why, why_size, "level %u of a texture with %u", level, res->last_level + 1);
      return false;
   }

   bool volume = res->target == PIPE_TEXTURE_3D;
   bool rows = res->target != PIPE_TEXTURE_1D && res->target != PIPE_TEXTURE_1D_ARRAY;
   unsigned w = u_minify(res->width0, level);
   unsigned h = rows ? u_minify(res->height0, level) : 1;
   unsigned d = volume ? u_minify(res->depth0, level) : 1;
   unsigned s[3] = { size ? size[0] : w, size ? size[1] : h, size ? size[2] : d };

   if (layer >= texture->layers) {
      say(why, why_size, "slice %u of a texture with %u", layer, texture->layers);
      return false;
   }
   if (!s[0] || !s[1] || !s[2]) {
      say(why, why_size, "a region of %ux%ux%u texels has no texels in it", s[0], s[1], s[2]);
      return false;
   }
   if (o[0] + s[0] > w || o[1] + s[1] > h || o[2] + s[2] > d) {
      say(why, why_size, "a region of %ux%ux%u texels at (%u, %u, %u) of a level that is "
                         "%ux%ux%u", s[0], s[1], s[2], o[0], o[1], o[2], w, h, d);
      return false;
   }

   *box = (struct pipe_box){ .x = o[0], .width = s[0] };
   if (!rows) {
      box->y = layer;
      box->height = 1;
      box->z = 0;
      box->depth = 1;
   } else {
      box->y = o[1];
      box->height = s[1];
      box->z = volume ? o[2] : layer;
      box->depth = volume ? s[2] : 1;
   }
   return true;
}

/* How wide a row of the caller's memory is, with Metal's convention that zero means
 * tightly packed, and the check that it is at least a row: a stride shorter than the
 * region would make every row after the first read from inside the one before it,
 * which produces an image rather than an error.
 */
static bool
caller_stride(const struct rwa_texture *texture, const struct pipe_box *box, size_t stride,
              size_t *out, char *why, size_t why_size)
{
   unsigned texel = util_format_get_blocksize(texture->res->format);
   size_t least = (size_t)box->width * texel;
   if (stride == 0) {
      *out = least;
      return true;
   }
   if (stride < least) {
      say(why, why_size, "%zu bytes per row for %u texels of %s, which need %zu", stride,
          box->width, texture->format_name, least);
      return false;
   }
   *out = stride;
   return true;
}

int
rwa_texture_write(struct rwa_texture *texture, unsigned level, unsigned layer,
                  const unsigned origin[3], const unsigned size[3], const void *bytes,
                  size_t stride, char *why, size_t why_size)
{
   RWA_LOCK(texture->device);
   struct pipe_box box;
   size_t row;

   if (!bytes) {
      say(why, why_size, "no bytes to write into a texture");
      return -1;
   }
   /* A depth or stencil texture is refused here and read through rwa_depth_read, and
    * the two go together on purpose: a texel of Depth32Float_Stencil8 holds two values
    * of two kinds, so a call whose only argument is "bytes" cannot say which of them
    * the caller means. Nothing in this path needs to write one -- a depth attachment is
    * filled by the pass's clear and by the draw -- so this declines rather than
    * inventing an aspect argument no caller has asked for.
    */
   if (format_is_depth_stencil(texture->res->format)) {
      say(why, why_size, "writing texels into a %s texture: a depth or stencil texel has "
                         "an aspect and this call has nowhere to name it. A depth "
                         "attachment is filled by the render pass's clearDepth and by what "
                         "the draw writes", texture->format_name);
      return -1;
   }
   /*
    * And a multisample texture is refused for a harder reason than an argument the call
    * lacks: there is no way to write one from the processor at all, on either side.
    *
    * Metal forbids it twice. A multisample texture cannot be MTLStorageModeShared on
    * this device -- Metal's own "MTLTextureDescriptor: Multisample textures cannot be
    * allocated with MTLStorageModeShared on this device" -- and -replaceRegion: writes
    * only a texture the processor can see, so the one call that would do it cannot be
    * given a texture to do it to.
    *
    * Gallium cannot either. freedreno lays a multisample texel out as nr_samples texels'
    * worth of bytes (fd_resource_layout_init: "layout->cpp *= fd_resource_nr_samples")
    * in an order that is the hardware's, so bytes copied through a map would land in no
    * defined sample -- and they would land SILENTLY, which is the shape of failure this
    * library exists to avoid.
    *
    * What fills a multisample texture is a render pass into it, which is also the only
    * thing that fills one in Metal: rwa_render_create with this sample count and
    * rwa_render_draw with this texture as an attachment.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "writing texels into a %s of %u samples per texel: Metal writes "
                         "no multisample texture from the processor (one cannot be "
                         "MTLStorageModeShared on this device, and -replaceRegion: writes "
                         "only what the processor can see) and this GPU lays the samples of "
                         "a texel out in an order of its own, so these bytes would land in "
                         "no defined sample. A multisample texture is filled by rendering "
                         "into it", texture->format_name, texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size) ||
       !caller_stride(texture, &box, stride, &row, why, why_size))
      return -1;

   /* The slice stride is the region's own rows, because the contract has one stride: a
    * caller handing over a 3D region hands over a packed stack of its rows, which is
    * what -replaceRegion:...bytesPerRow:bytesPerImage: is given when bytesPerImage is
    * the obvious product.
    */
   texture->device->pipe->texture_subdata(texture->device->pipe, texture->res, level,
                                          PIPE_MAP_WRITE, &box, bytes, row,
                                          row * box.height);
   return 0;
}

/*
 * (hakios, metal 170) A MULTISAMPLE ATTACHMENT RESOLVED INTO A ONE-SAMPLE TEXTURE.
 *
 * Metal's MTLStoreActionMultisampleResolve: the pass drew into a texture with four samples
 * per texel, and the application reads the one-sample resolveTexture afterwards. Gallium
 * spells the same operation as a blit between two textures of different sample counts, and
 * util_blitter (which panfrost's blit calls) has the four-to-one shaders for it
 * (GET_MSAA_RESOLVE_FS_IDX in u_blitter.c). The samples are averaged, which is what Metal
 * stores: average, not sample zero.
 *
 * Refusals are sentences rather than best effort, for the reason every other one in this
 * library is: a resolve that quietly did something else would come back as a picture that
 * is almost right, which is the hardest kind to attribute.
 */
int
rwa_texture_resolve(struct rwa_texture *dst, struct rwa_texture *src, char *why,
                    size_t why_size)
{
   if (!src || !dst) {
      say(why, why_size, "a resolve of %s", !src ? "nothing" : "nothing into");
      return -1;
   }
   RWA_LOCK(src->device);
   struct rwa_device *device = src->device;
   struct pipe_context *pipe = device->pipe;

   if (dst->device != device) {
      say(why, why_size, "a resolve between two textures of different devices");
      return -1;
   }
   if (src->res->nr_samples < 2) {
      say(why, why_size, "a resolve from a %s of %u samples per texel: there is nothing to "
                         "average", src->format_name, src->res->nr_samples);
      return -1;
   }
   if (dst->res->nr_samples > 1) {
      say(why, why_size, "a resolve into a %s of %u samples per texel: the destination of a "
                         "resolve is the one-sample texture the application reads",
          dst->format_name, dst->res->nr_samples);
      return -1;
   }
   if (src->res->format != dst->res->format) {
      say(why, why_size, "a resolve from %s into %s: the two have to be the same format",
          src->format_name, dst->format_name);
      return -1;
   }
   if (src->shape.width != dst->shape.width || src->shape.height != dst->shape.height) {
      say(why, why_size, "a resolve from %ux%u into %ux%u: a resolve does not scale",
          src->shape.width, src->shape.height, dst->shape.width, dst->shape.height);
      return -1;
   }
   if (pipe->blit == NULL) {
      say(why, why_size, "%s has no blit, and a resolve is one", rwa_device_name(device));
      return -1;
   }

   struct pipe_blit_info info = { 0 };
   const unsigned w = src->shape.width;
   const unsigned h = src->shape.height ? src->shape.height : 1;

   info.dst.resource = dst->res;
   info.dst.level = 0;
   info.dst.format = dst->res->format;
   info.dst.box = (struct pipe_box){ .x = 0, .y = 0, .z = 0, .width = w, .height = h, .depth = 1 };
   info.src.resource = src->res;
   info.src.level = 0;
   info.src.format = src->res->format;
   info.src.box = info.dst.box;
   info.mask = PIPE_MASK_RGBA;
   info.filter = PIPE_TEX_FILTER_NEAREST;
   info.scissor_enable = false;

   pipe->blit(pipe, &info);
   return 0;
}

/* Defined with the draw path below; a readback finishes what was drawn before it reads (rwa_texture_read). */
static int finish_or_say_why(struct rwa_device *device, bool required, const char *what,
                             char *why, size_t why_size);

int
rwa_texture_read(struct rwa_texture *texture, unsigned level, unsigned layer,
                 const unsigned origin[3], const unsigned size[3], void *bytes,
                 size_t stride, char *why, size_t why_size)
{
   RWA_LOCK(texture->device);
   struct pipe_context *pipe = texture->device->pipe;
   struct pipe_box box;
   size_t row;

   if (!bytes) {
      say(why, why_size, "nowhere to read a texture into");
      return -1;
   }
   if (format_is_depth_stencil(texture->res->format)) {
      say(why, why_size, "reading texels out of a %s texture: it has %s, and the one answer "
                         "this call can give would be whichever aspect the caller did not "
                         "mean. rwa_depth_read takes a float per texel, a byte per texel, "
                         "or both", texture->format_name,
          format_has_depth(texture->res->format) && format_has_stencil(texture->res->format)
             ? "a depth and a stencil aspect"
             : format_has_depth(texture->res->format) ? "a depth aspect"
                                                      : "a stencil aspect");
      return -1;
   }
   /* A multisample texture has no one texel to give back: it holds nr_samples values
    * per texel and this call's answer is one of them, which is the same shape of
    * refusal as a depth texel's two aspects -- except that there is nowhere to add a
    * sample argument either, because Metal has no call that reads one sample of a
    * multisample texture to the processor (-getBytes: refuses one for the storage-mode
    * reason rwa_texture_write gives). The two things that read one in Metal are a
    * shader (read(coord, sample), which is what this library binds it for) and a
    * resolve into a one-sample texture, which this library has not got.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "reading texels out of a %s of %u samples per texel: it holds %u "
                         "values per texel and the one answer this call can give would be "
                         "whichever sample the caller did not mean. Metal reads one with a "
                         "shader's read(coord, sample) or with a resolve, and neither is "
                         "this call", texture->format_name, texture->res->nr_samples,
          texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size) ||
       !caller_stride(texture, &box, stride, &row, why, why_size))
      return -1;

   /* (hakios) everything recorded so far is finished before a texel is read: a readback is a result, and a
    * result taken from a batch the GPU has not run is not one. This is the per-draw wait moved to where it
    * is actually needed -- here, and once per frame in the plug-in. */
   finish_or_say_why(texture->device, false, "readback", why, why_size);

   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = pipe->texture_map(pipe, texture->res, level, PIPE_MAP_READ, &box,
                                          &xfer);
   if (!map) {
      say(why, why_size, "the GPU driver would not map a %ux%u region of this texture for "
                         "the processor", box.width, box.height);
      return -1;
   }

   /* Row by row, because the driver's rows are as far apart as its own layout says and
    * the caller's are as far apart as the caller said. They are equal often enough
    * that a single memcpy would pass every test here and then tear on the phone, where
    * freedreno's pitch is aligned and softpipe's is not.
    */
   size_t texel_row = (size_t)box.width * util_format_get_blocksize(texture->res->format);
   uint8_t *dst = bytes;
   for (int z = 0; z < box.depth; z++)
      for (int y = 0; y < box.height; y++)
         memcpy(dst + ((size_t)z * box.height + y) * row,
                map + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride, texel_row);

   pipe->texture_unmap(pipe, xfer);
   return 0;
}

/*
 * What a depth/stencil texture holds, one aspect at a time (air_metal.h).
 *
 * The decoding is Mesa's own for the format and not arithmetic written here. That is
 * the same decision as the colour format table being identities only, and it is what
 * makes Depth16Unorm and Depth32Float comparable at all: both come back as a float in
 * [0, 1], 65535 and 1.0f being the same depth. util_format also knows the layouts this
 * library would otherwise have to guess -- freedreno keeps Z32_FLOAT_S8X24_UINT as two
 * resources and its transfer helper interleaves them for a map
 * (U_TRANSFER_HELPER_SEPARATE_Z32S8 in freedreno_resource.c), so what arrives here is
 * the packed format whichever back end it came from.
 */
int
rwa_depth_read(struct rwa_texture *texture, unsigned level, unsigned layer,
               const unsigned origin[3], const unsigned size[3], float *depth,
               uint8_t *stencil, char *why, size_t why_size)
{
   RWA_LOCK(texture->device);
   struct pipe_context *pipe = texture->device->pipe;
   enum pipe_format format = texture->res->format;
   struct pipe_box box;

   if (!depth && !stencil) {
      say(why, why_size, "a depth read that asks for neither aspect");
      return -1;
   }
   if (!format_is_depth_stencil(format)) {
      say(why, why_size, "%s is a colour format and has no depth or stencil aspect; its "
                         "texels come back through rwa_texture_read", texture->format_name);
      return -1;
   }
   /* An aspect the format has not got is refused by name rather than zeroed: a caller
    * asking for the stencil of a Depth32Float texture believes it allocated a different
    * texture, and a buffer of zeros would be evidence for that belief.
    */
   if (depth && !format_has_depth(format)) {
      say(why, why_size, "the depth of a %s texture, which has only a stencil aspect",
          texture->format_name);
      return -1;
   }
   if (stencil && !format_has_stencil(format)) {
      say(why, why_size, "the stencil of a %s texture, which has only a depth aspect",
          texture->format_name);
      return -1;
   }
   /* A multisample depth attachment is refused here for rwa_texture_read's reason and
    * not for this one's: the aspect is named, the sample is not, and there is no Metal
    * call that reads one sample of one to the processor.
    */
   if (texture->res->nr_samples > 1) {
      say(why, why_size, "the depth of a %s of %u samples per texel: this call gives one "
                         "value per texel and such a texture holds %u, with no argument "
                         "here to say which. A multisample depth attachment is read by a "
                         "shader or resolved, and this library resolves nothing",
          texture->format_name, texture->res->nr_samples, texture->res->nr_samples);
      return -1;
   }
   if (!texture_box(texture, level, layer, origin, size, &box, why, why_size))
      return -1;

   const struct util_format_unpack_description *unpack =
      util_format_unpack_description(format);
   if ((depth && !unpack->unpack_z_float) || (stencil && !unpack->unpack_s_8uint)) {
      say(why, why_size, "Mesa has no unpacker for the %s aspect of %s, and this library "
                         "will not take the bits apart itself",
          depth && !unpack->unpack_z_float ? "depth" : "stencil", texture->format_name);
      return -1;
   }

   struct pipe_transfer *xfer = NULL;
   const uint8_t *map = pipe->texture_map(pipe, texture->res, level, PIPE_MAP_READ, &box,
                                          &xfer);
   if (!map) {
      say(why, why_size, "the GPU driver would not map a %ux%u region of this %s texture "
                         "for the processor", box.width, box.height, texture->format_name);
      return -1;
   }

   /* Row by row and slice by slice, for rwa_texture_read's reason: the driver's rows are
    * as far apart as its layout says. The caller's are tightly packed, one value per
    * texel, which is what the contract promises and is why there is no stride argument.
    */
   for (int z = 0; z < box.depth; z++) {
      for (int y = 0; y < box.height; y++) {
         const uint8_t *row = map + (size_t)z * xfer->layer_stride + (size_t)y * xfer->stride;
         size_t at = ((size_t)z * box.height + y) * box.width;
         if (depth)
            unpack->unpack_z_float(depth + at, 0, row, 0, box.width, 1);
         if (stencil)
            unpack->unpack_s_8uint(stencil + at, 0, row, 0, box.width, 1);
      }
   }

   pipe->texture_unmap(pipe, xfer);
   return 0;
}

/* MTLCompareFunction as PIPE_FUNC_x. It lives with the depth/stencil state further
 * down, because a depth test is where a compare function was first needed; the sampler
 * needs the same translation now that the shader's own `constexpr sampler` word carries
 * one, and the whole argument of docs/air.md 3.3 is that the two paths speak ONE
 * vocabulary. So it is declared here rather than copied.
 */
static bool compare_function_from_metal(unsigned f, unsigned *out, const char *what,
                                        char *why, size_t why_size);

/*
 * Metal's sampler in Gallium's terms. One function, for both of the two ways a sampler
 * reaches this library: the API's (MTLSamplerDescriptor, through rwa_sampler_state) and
 * the shader's own `constexpr sampler` word, which sampler_state_from_air turns into
 * the first. Keeping one mapping is what makes the two comparable, which is the whole
 * argument of air_metal.h's comment on rwa_sampler_state and of docs/air.md 3.3's 15
 * cases.
 *
 * Metal's clamp_to_zero is a wrap mode and not a border colour: outside the texture it
 * reads transparent black, in every channel including alpha, and the border colour is
 * not configurable for it. Gallium has no such mode, so it becomes CLAMP_TO_BORDER with
 * a zero border -- which is the same thing and is worth writing down, because the
 * obvious reading of that enum value is clamp_to_border with a default border, and one
 * of Apple's own binaries prints it that way (nir_air.h, docs/air.md 3.3).
 *
 * rwa_sampler_state carries no border colour, so clamp_to_border gets Metal's own
 * default, MTLSamplerBorderColorTransparentBlack -- the same thing clamp_to_zero reads.
 * A driver that wants opaque black or white has nothing in this contract to say it
 * with, and sampler_state_from_air refuses a shader's word that asks for one rather
 * than quietly sampling the wrong colour.
 */
static bool
sampler_state_from_metal(const struct rwa_sampler_state *st, struct pipe_sampler_state *out,
                         char *why, size_t why_size)
{
   static const unsigned wrap[] = {
      [RWA_ADDRESS_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      [RWA_ADDRESS_MIRROR_CLAMP_TO_EDGE] = PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE,
      [RWA_ADDRESS_REPEAT] = PIPE_TEX_WRAP_REPEAT,
      [RWA_ADDRESS_MIRROR_REPEAT] = PIPE_TEX_WRAP_MIRROR_REPEAT,
      [RWA_ADDRESS_CLAMP_TO_ZERO] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
      [RWA_ADDRESS_CLAMP_TO_BORDER] = PIPE_TEX_WRAP_CLAMP_TO_BORDER,
   };
   static const char *const axis[3] = { "s", "t", "r" };

   for (unsigned i = 0; i < 3; i++) {
      if (st->address[i] >= ARRAY_SIZE(wrap)) {
         say(why, why_size, "address mode %u on %s is not one of MTLSamplerAddressMode's six",
             st->address[i], axis[i]);
         return false;
      }
   }
   if (st->min_filter > RWA_FILTER_LINEAR || st->mag_filter > RWA_FILTER_LINEAR) {
      say(why, why_size, "filters %u and %u: MTLSamplerMinMagFilter is nearest or linear",
          st->min_filter, st->mag_filter);
      return false;
   }
   if (st->mip_filter > RWA_MIP_LINEAR) {
      say(why, why_size, "mip filter %u is not one of MTLSamplerMipFilter's three",
          st->mip_filter);
      return false;
   }
   unsigned compare_func;
   if (!compare_function_from_metal(st->compare_function, &compare_func,
                                    "the sampler's compare function", why, why_size))
      return false;
   if (st->max_anisotropy > 16) {
      say(why, why_size, "a maxAnisotropy of %u, where Metal's range is 1 to 16",
          st->max_anisotropy);
      return false;
   }
   if (!(st->lod_min <= st->lod_max)) {
      say(why, why_size, "a LOD clamp of [%g, %g]", (double)st->lod_min,
          (double)st->lod_max);
      return false;
   }

   /* MTLSamplerMipFilter and PIPE_TEX_MIPFILTER are not in the same order -- Gallium's
    * NONE is last and Metal's NotMipmapped is first -- so this is a table and not a
    * cast.
    */
   static const unsigned mip[] = {
      [RWA_MIP_NOT_MIPMAPPED] = PIPE_TEX_MIPFILTER_NONE,
      [RWA_MIP_NEAREST] = PIPE_TEX_MIPFILTER_NEAREST,
      [RWA_MIP_LINEAR] = PIPE_TEX_MIPFILTER_LINEAR,
   };

   *out = (struct pipe_sampler_state){
      /*
       * (hakios, metal 244) RWA_CLAMP takes every sampler to clamp-to-edge. The rim moves
       * sideways as the page scrolls, which is what a texture coordinate slightly past
       * [0,1] does under repeat: the opposite edge comes back in, one period at a time.
       * Clamping turns that into the edge texel instead of a travelling pattern.
       */
      .wrap_s = RWA_ENV("RWA_CLAMP") ? PIPE_TEX_WRAP_CLAMP : wrap[st->address[0]],
      .wrap_t = RWA_ENV("RWA_CLAMP") ? PIPE_TEX_WRAP_CLAMP : wrap[st->address[1]],
      .wrap_r = RWA_ENV("RWA_CLAMP") ? PIPE_TEX_WRAP_CLAMP : wrap[st->address[2]],
      /*
       * (hakios, metal 211) RWA_NOFILTER takes every sampler to nearest. The rim is a
       * 1 px line that comes out as dashes, and a line thinner than one texel is
       * exactly what a linear filter turns into a periodic pattern when the sampling
       * position drifts: nearest either keeps the line or drops it in whole texels,
       * and never turns it into something that repeats every 36 px.
       */
      .min_img_filter = RWA_ENV("RWA_NOFILTER") ? PIPE_TEX_FILTER_NEAREST
                        : (st->min_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                              : PIPE_TEX_FILTER_NEAREST),
      .mag_img_filter = RWA_ENV("RWA_NOFILTER") ? PIPE_TEX_FILTER_NEAREST
                        : (st->mag_filter == RWA_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                              : PIPE_TEX_FILTER_NEAREST),
      .min_mip_filter = mip[st->mip_filter],
      /* Metal decides at the SAMPLE CALL whether a comparison happens
       * (sample_compare) and not in the sampler, so this state is the one a plain
       * sample() wants and rwa_sampler_create builds a second object out of it with
       * the comparison switched on (struct rwa_sampler). A stage binds that one into
       * the slots a shadow instruction reads and this one everywhere else -- which is
       * Metal's rule said in Gallium's words, and is why the function below is mapped
       * through a table whether a comparison happens or not.
       */
      .compare_mode = PIPE_TEX_COMPARE_NONE,
      .compare_func = compare_func,
      /* Gallium's field means the opposite of Metal's property, and both are called
       * something like "normalized": zero anisotropy is off, and unnormalized_coords
       * is pixel space.
       */
      .unnormalized_coords = !st->normalized_coordinates,
      .max_anisotropy = st->max_anisotropy > 1 ? st->max_anisotropy : 0,
      .min_lod = st->lod_min,
      .max_lod = st->lod_max,
   };
   /* transparent black, which is both Metal's default border colour and what
    * clamp_to_zero reads by definition. Written out rather than left to the zeroing
    * above, because it is a decision and not an omission.
    */
   out->border_color.f[0] = out->border_color.f[1] = 0.0f;
   out->border_color.f[2] = out->border_color.f[3] = 0.0f;

   /* Apple's own header says non-normalized coordinates "should only be used with 1D
    * and 2D textures with the ClampToEdge wrap mode, otherwise the results of sampling
    * are undefined" -- and this library does not enforce that, on purpose: one of
    * Apple's own shaders in the corpus is sampler(coord::pixel, filter::linear,
    * address::clamp_to_zero), and sampcheck.py measured what that must return against
    * Apple's rules, 15 cases exact (docs/air.md 3.3). Refusing it here would refuse a
    * shader that has been checked.
    */
   return true;
}

/* The shader's own `constexpr sampler`, said in the API's words first.
 *
 * The two enumerations are not the same, and that is the whole reason this goes through
 * rwa_sampler_state instead of mapping the word straight to Gallium: in the 64-bit word
 * a shader carries, 0 is clamp_to_zero and 1 clamp_to_edge (nir_air.h, docs/air.md
 * 3.3); in MTLSamplerAddressMode 0 is clampToEdge and 4 clampToZero. One table indexed
 * by "the address mode" would be right for one of them and silently wrong for the other
 * -- the commonest field in the corpus, and the same trap docs/air.md 3.3 records about
 * Apple's own printer.
 */
static bool
sampler_state_from_air(const struct air_sampler_state *a, unsigned index,
                       struct rwa_sampler_state *out, char *why, size_t why_size)
{
   static const unsigned address[] = {
      [AIR_SAMPLER_CLAMP_TO_ZERO] = RWA_ADDRESS_CLAMP_TO_ZERO,
      [AIR_SAMPLER_CLAMP_TO_EDGE] = RWA_ADDRESS_CLAMP_TO_EDGE,
      [AIR_SAMPLER_REPEAT] = RWA_ADDRESS_REPEAT,
      [AIR_SAMPLER_MIRRORED_REPEAT] = RWA_ADDRESS_MIRROR_REPEAT,
      [AIR_SAMPLER_CLAMP_TO_BORDER] = RWA_ADDRESS_CLAMP_TO_BORDER,
   };

   for (unsigned i = 0; i < 3; i++) {
      if (a->address[i] >= ARRAY_SIZE(address)) {
         say(why, why_size, "the shader's own sampler at index %u carries address mode %u, "
                            "which is none of the five its word can hold", index,
             a->address[i]);
         return false;
      }
      /* The word has a border colour and this contract has not, so a border that is
       * not Metal's default has nowhere to go. Refused rather than sampled as
       * transparent black: no module of the corpus attests clamp_to_border at all
       * (docs/air.md 3.3 lists it among the decoded and unexercised fields), so this
       * is a shader nobody has seen asking for a colour nobody can bind.
       */
      if (a->address[i] == AIR_SAMPLER_CLAMP_TO_BORDER && a->border_color != 0) {
         say(why, why_size, "the shader's own sampler at index %u clamps to a border colour "
                            "%u (opaque black or white), and nothing in this contract can "
                            "bind one: Metal's default, transparent black, is the only "
                            "border a sampler here has", index, a->border_color);
         return false;
      }
   }

   /* Bicubic is a Metal filter with no MTLSamplerMinMagFilter and no Gallium
    * equivalent. air_run samples it as linear and says so in its own line; a library
    * hands a driver a result, so it refuses instead. No module of the corpus carries
    * it (docs/air.md 3.3).
    */
   if (a->mag_filter == AIR_SAMPLER_BICUBIC || a->min_filter == AIR_SAMPLER_BICUBIC) {
      say(why, why_size, "the shader's own sampler at index %u asks for filter::bicubic, "
                         "which neither MTLSamplerDescriptor nor this GPU has", index);
      return false;
   }
   if (a->mag_filter > AIR_SAMPLER_BICUBIC || a->min_filter > AIR_SAMPLER_BICUBIC ||
       a->mip_filter > AIR_SAMPLER_MIP_LINEAR) {
      say(why, why_size, "the shader's own sampler at index %u carries filters %u/%u/%u, "
                         "which are not values its word can hold", index, a->mag_filter,
          a->min_filter, a->mip_filter);
      return false;
   }

   /*
    * The word's comparison function, which is NOT MTLCompareFunction's order and not
    * AGX's either -- the one field in this word where a cast would turn a comparison
    * into its opposite, so it is a table, and the table has three sources.
    *
    *   AIR, bits 16-19         MTLCompareFunction        AGX's _AGCCompareFunction
    *   0 none                  (Never: see below)        0 NONE
    *   1 less                  1 Less                    2 LESS
    *   2 less_equal            3 LessEqual               3 LEQUAL
    *   3 greater               4 Greater                 4 GREATER
    *   4 greater_equal         6 GreaterEqual            5 GEQUAL
    *   5 equal                 2 Equal                   6 EQUAL
    *   6 not_equal             5 NotEqual                7 NOTEQUAL
    *   7 always                7 Always                  8 ALWAYS
    *   8 never                 0 Never                   1 NEVER
    *
    * Casting the AIR value into MTLCompareFunction is wrong for five of the nine and
    * reverses the direction of two of them: 2 `less_equal` would arrive as Equal and 3
    * `greater` as LessEqual. Casting it into AGX's enumeration -- the other plausible
    * reading, since AGX is what Apple's own stack does with this field -- is wrong for
    * eight of the nine and, decisively, would make the DEFAULT mean `always`.
    *
    * Where the three columns come from:
    *
    *  - Apple's own metal_stdlib on the device declares `enum class compare_func` with
    *    these nine names in this order (metal_texture), and metal_config defines both
    *    __HAVE_NONE_COMPARE_FUNCTION__ and __HAVE_ALWAYS_NEVER_COMPARE_FUNCTION__ for
    *    this language version, so all nine exist.
    *  - the VALUES are clang's own, out of the macro table in libGPUCompilerImpl that
    *    defines __METAL_COMPARE_FUNC_*__: NOT_EQUAL 6, ALWAYS 7, NEVER 8, each value
    *    emitted beside its name.
    *  - and the mapping is confirmed by Apple's DECODER, AIRConstSampler::
    *    constructFlatReply in AGXCompilerCore, which reads this very field and
    *    translates it with a byte table -- `ubfx x8, x8, #16, #4; sub x8, #1;
    *    lsr x9, 0x0108070605040302, x8*8` -- so field 1 becomes AGC 2 (LESS), field 8
    *    becomes AGC 1 (NEVER), and field 0 falls out of range to AGC 0 (NONE). The
    *    same function reads the address modes at bits 0-8, the filters at 9-14 and the
    *    two LOD halves at bytes 3 and 5, which is how this reading of the whole word
    *    is checked and not only of this field.
    *
    * `never` AT 8 IS THE DEFAULT, AND THAT IS THE WHOLE POINT. _get_sampler_state() in
    * Apple's header initialises the field to __METAL_COMPARE_FUNC_NEVER__, so every
    * `constexpr sampler` whose source names no compare_func carries 8 -- including all
    * three words the 456-module corpus holds, whose every other unnamed field also
    * comes out equal to the header's default. The refusal this replaces tested for
    * `!= 0`, read `none` as the default, and so refused every inline sampler Apple's
    * compiler has ever emitted. In one boot of the window server that was 653 of 653
    * failed draws (logs/032854-run.log), all of them at value 8.
    *
    * `none` has no MTLCompareFunction: the API enumeration has eight values and no
    * "not configured". It becomes Never, which is MTLSamplerDescriptor's own default
    * for compareFunction, so a word that says `compare_func::none` and a descriptor
    * nobody touched arrive as the same sampler -- true for a plain sample, which is
    * the only thing either can do. What is NOT true is that they mean the same to a
    * comparison, where AGX keeps NONE and NEVER apart, so bind_stage refuses a shadow
    * instruction that reads a sampler whose word says `none` rather than comparing
    * with a function Apple spells differently.
    */
   static const unsigned compare[] = {
      [0] = 0,   /* none          -> MTLCompareFunctionNever, and see above */
      [1] = 1,   /* less          -> MTLCompareFunctionLess */
      [2] = 3,   /* less_equal    -> MTLCompareFunctionLessEqual */
      [3] = 4,   /* greater       -> MTLCompareFunctionGreater */
      [4] = 6,   /* greater_equal -> MTLCompareFunctionGreaterEqual */
      [5] = 2,   /* equal         -> MTLCompareFunctionEqual */
      [6] = 5,   /* not_equal     -> MTLCompareFunctionNotEqual */
      [7] = 7,   /* always        -> MTLCompareFunctionAlways */
      [8] = 0,   /* never         -> MTLCompareFunctionNever */
   };
   if (a->compare_func >= ARRAY_SIZE(compare)) {
      say(why, why_size, "the shader's own sampler at index %u carries compare function %u, "
                         "and Metal's compare_func has nine values: 0 none to 8 never",
          index, a->compare_func);
      return false;
   }

   static const unsigned filter[] = {
      [AIR_SAMPLER_NEAREST] = RWA_FILTER_NEAREST,
      [AIR_SAMPLER_LINEAR] = RWA_FILTER_LINEAR,
   };
   /* AIR_SAMPLER_MIP_* and MTLSamplerMipFilter happen to be in the same order; said as
    * a table anyway, so that the next field someone adds is not cast through by habit.
    */
   static const unsigned mip[] = {
      [AIR_SAMPLER_MIP_NONE] = RWA_MIP_NOT_MIPMAPPED,
      [AIR_SAMPLER_MIP_NEAREST] = RWA_MIP_NEAREST,
      [AIR_SAMPLER_MIP_LINEAR] = RWA_MIP_LINEAR,
   };

   *out = (struct rwa_sampler_state){
      .address = { address[a->address[0]], address[a->address[1]], address[a->address[2]] },
      .min_filter = filter[a->min_filter],
      .mag_filter = filter[a->mag_filter],
      .mip_filter = mip[a->mip_filter],
      .compare_function = compare[a->compare_func],
      .max_anisotropy = a->max_anisotropy,
      /* the word says coord::pixel; the descriptor says normalizedCoordinates = NO */
      .normalized_coordinates = !a->pixel_coord,
      /* halves, as their bits, which is how the word carries them: the corpus's
       * samplers all come out as [0, 65504], and that range is two separate 16-bit
       * fields a wrong layout would not land on (docs/air.md 3.3).
       */
      .lod_min = _mesa_half_to_float(a->lod_min),
      .lod_max = _mesa_half_to_float(a->lod_max),
   };
   return true;
}

struct rwa_sampler *
rwa_sampler_create(struct rwa_device *device, const struct rwa_sampler_state *state,
                   char *why, size_t why_size)
{
   RWA_LOCK(device);
   if (!state) {
      say(why, why_size, "a sampler with no state");
      return NULL;
   }

   struct pipe_sampler_state st;
   if (!sampler_state_from_metal(state, &st, why, why_size))
      return NULL;

   struct rwa_sampler *sampler = calloc(1, sizeof(*sampler));
   if (!sampler) {
      say(why, why_size, "out of memory making a sampler");
      return NULL;
   }
   sampler->device = device;
   sampler->cso = device->pipe->create_sampler_state(device->pipe, &st);
   /* and the same state once more with the comparison switched on, for the slots a
    * sample_compare reads: struct rwa_sampler says why there have to be two. The
    * function is already in `st` -- sampler_state_from_metal mapped it whether a
    * comparison happens or not -- so this is one field and not a second translation.
    */
   st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
   sampler->cso_compare = device->pipe->create_sampler_state(device->pipe, &st);
   if (!sampler->cso || !sampler->cso_compare) {
      say(why, why_size, "%s would not make a sampler of that state",
          rwa_device_name(device));
      if (sampler->cso)
         device->pipe->delete_sampler_state(device->pipe, sampler->cso);
      if (sampler->cso_compare)
         device->pipe->delete_sampler_state(device->pipe, sampler->cso_compare);
      free(sampler);
      return NULL;
   }
   return sampler;
}

void
rwa_sampler_destroy(struct rwa_sampler *sampler)
{
   if (!sampler)
      return;
   RWA_LOCK(sampler->device);
   /* rwa_render_draw leaves a stage's samplers bound between draws (gl1118); clear any
    * cached stage that still points at these states before they are freed, since softpipe's
    * delete_sampler_state is a plain FREE (sp_state_sampler.c).
    */
   rwa_forget_samplers_of(sampler->device, sampler->cso);
   rwa_forget_samplers_of(sampler->device, sampler->cso_compare);
   argbuf_scrub(sampler->device, NULL, NULL, sampler);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe, sampler->cso);
   sampler->device->pipe->delete_sampler_state(sampler->device->pipe,
                                               sampler->cso_compare);
   free(sampler);
}

/*
 * ---------------------------------------------------------------------------------------
 * THE ARGUMENT BUFFER RECORDER: MTLArgumentEncoder's three set calls, and nothing
 * written into the buffer.
 *
 * air_metal.h carries the whole of why. In one line: the frontend resolved every member
 * of every set to a binding while translating, Metal's 8-byte handles mean nothing to a
 * driver that binds by index, and so an encoder here records (resource, Metal id)
 * against (destination buffer, destination offset) and the draw binds what it finds.
 */

/* The encoding at `offset` of this buffer, or NULL. A buffer with no encodings -- which
 * is every buffer that is only ever a buffer -- answers in one comparison.
 */
static struct rwa_argbuf_encoding *
argbuf_find(const struct rwa_buffer *dest, size_t offset)
{
   for (struct rwa_argbuf_encoding *e = dest ? dest->encodings : NULL; e; e = e->next) {
      if (e->offset == offset)
         return e;
   }
   return NULL;
}

/* The encoding at `offset`, made if it is not there, with room for `id`.
 *
 * It is NOT cleared when it is found, and that is Metal's behaviour rather than a
 * shortcut: -setArgumentBuffer:offset: starts an encoding over a buffer whose BYTES are
 * still whatever the last encoding wrote there, so an application that sets three of
 * five members leaves the other two as they were. A record that cleared itself would
 * refuse a draw Metal would have made.
 */
static struct rwa_argbuf_encoding *
argbuf_encoding_for(struct rwa_buffer *dest, size_t offset, unsigned id, char *why,
                    size_t why_size)
{
   struct rwa_argbuf_encoding *e = argbuf_find(dest, offset);

   if (!e) {
      e = calloc(1, sizeof(*e));
      if (!e) {
         say(why, why_size, "out of memory recording an argument buffer");
         return NULL;
      }
      e->offset = offset;
      e->next = dest->encodings;
      dest->encodings = e;
      /* and the buffer joins the device's list of buffers that hold records, once, so
       * that destroying a resource can scrub itself out of them */
      if (!dest->listed) {
         dest->listed = true;
         dest->next_encoded = dest->device->encoded;
         dest->device->encoded = dest;
      }
   }

   if (id >= e->slots) {
      unsigned want = (id + 8) & ~7u;
      struct rwa_argbuf_slot *grown = realloc(e->slot, want * sizeof(*grown));

      if (!grown) {
         say(why, why_size, "out of memory recording member %u of an argument buffer", id);
         return NULL;
      }
      memset(grown + e->slots, 0, (want - e->slots) * sizeof(*grown));
      e->slot = grown;
      e->slots = want;
   }
   return e;
}

/* What every one of the three set calls checks before it records anything. `where` names
 * the call in the sentence, because "a texture" and "a buffer" are different mistakes.
 */
static struct rwa_argbuf_encoding *
argbuf_begin_member(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                    const char *what, char *why, size_t why_size)
{
   if (!dest) {
      say(why, why_size, "%s was encoded into no argument buffer at all: Metal's "
                         "-setArgumentBuffer:offset: has to name one first", what);
      return NULL;
   }
   if (id >= RWA_MAX_ARGBUF_MEMBERS) {
      say(why, why_size, "%s was encoded at id %u and this library records %u members of "
                         "a set", what, id, RWA_MAX_ARGBUF_MEMBERS);
      return NULL;
   }
   /* The handle Metal would write is eight bytes at dest_offset + 8 * id, and an
    * encoding that does not fit the buffer is an application that allocated it from
    * something other than -encodedLength. Nothing of ours would read those bytes, which
    * is exactly why it has to be said here: this library would otherwise be the only
    * thing in the system that did not notice.
    */
   size_t need = dest_offset + (size_t)8 * id + 8;
   if (need > dest->size) {
      say(why, why_size, "%s was encoded at id %u of an argument buffer at offset %zu, "
                         "which Metal would write %zu bytes into, and that buffer holds "
                         "%zu", what, id, dest_offset, need, dest->size);
      return NULL;
   }
   return argbuf_encoding_for(dest, dest_offset, id, why, why_size);
}

int
rwa_argbuf_encode_buffer(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                         struct rwa_buffer *buffer, size_t offset, char *why,
                         size_t why_size)
{
   RWA_LOCK(dest->device);
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a buffer", why, why_size);

   if (!e)
      return -1;
   if (!buffer) {
      say(why, why_size, "no buffer was encoded at id %u, and a member of a set cannot "
                         "be unbound: this library binds every member a shader declares "
                         "and refuses the draw otherwise", id);
      return -1;
   }
   if (buffer->device != dest->device) {
      say(why, why_size, "the buffer encoded at id %u belongs to another device", id);
      return -1;
   }
   if (offset > buffer->size) {
      say(why, why_size, "the buffer encoded at id %u is bound at offset %zu of %zu "
                         "bytes", id, offset, buffer->size);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_BUFFER,
                                           .buffer = buffer, .offset = offset };
   return 0;
}

int
rwa_argbuf_encode_texture(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_texture *texture, char *why, size_t why_size)
{
   RWA_LOCK(dest->device);
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a texture", why, why_size);

   if (!e)
      return -1;
   if (!texture) {
      say(why, why_size, "no texture was encoded at id %u, and a member of a set cannot "
                         "be unbound", id);
      return -1;
   }
   if (texture->device != dest->device) {
      say(why, why_size, "the texture encoded at id %u belongs to another device", id);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_TEXTURE,
                                           .texture = texture };
   return 0;
}

int
rwa_argbuf_encode_sampler(struct rwa_buffer *dest, size_t dest_offset, unsigned id,
                          struct rwa_sampler *sampler, char *why, size_t why_size)
{
   RWA_LOCK(dest->device);
   struct rwa_argbuf_encoding *e =
      argbuf_begin_member(dest, dest_offset, id, "a sampler", why, why_size);

   if (!e)
      return -1;
   if (!sampler) {
      say(why, why_size, "no sampler was encoded at id %u, and a member of a set cannot "
                         "be unbound", id);
      return -1;
   }
   if (sampler->device != dest->device) {
      say(why, why_size, "the sampler encoded at id %u belongs to another device", id);
      return -1;
   }
   if (!e->slot[id].set)
      e->members++;
   e->slot[id] = (struct rwa_argbuf_slot){ .set = true, .kind = RWA_ARGBUF_SAMPLER,
                                           .sampler = sampler };
   return 0;
}

unsigned
rwa_argbuf_encoded_members(const struct rwa_buffer *dest, size_t dest_offset)
{
   const struct rwa_argbuf_encoding *e = argbuf_find(dest, dest_offset);

   return e ? e->members : 0;
}

/*
 * A resource destroyed after it was encoded, scrubbed out of every record that names it.
 *
 * Metal would let the handle go stale and the GPU read freed memory, which is what
 * -useResource: and MTLHeap residency exist to prevent on that side. Here the record
 * holds a pointer this library would dereference at the next draw, so the alternative to
 * scrubbing is not a wrong picture but a crash in this library -- and a flag left behind
 * turns it into a sentence naming the member instead.
 */
static void
argbuf_scrub(struct rwa_device *device, const struct rwa_buffer *buffer,
             const struct rwa_texture *texture, const struct rwa_sampler *sampler)
{
   for (struct rwa_buffer *b = device ? device->encoded : NULL; b; b = b->next_encoded) {
      for (struct rwa_argbuf_encoding *e = b->encodings; e; e = e->next) {
         for (unsigned i = 0; i < e->slots; i++) {
            struct rwa_argbuf_slot *sl = &e->slot[i];

            if (!sl->set || sl->destroyed)
               continue;
            if ((buffer && sl->buffer == buffer) ||
                (texture && sl->texture == texture) ||
                (sampler && sl->sampler == sampler)) {
               sl->destroyed = true;
               sl->buffer = NULL;
               sl->texture = NULL;
               sl->sampler = NULL;
            }
         }
      }
   }
}

/* And the records of a buffer that is itself going away. Called from
 * rwa_buffer_destroy, which also scrubs that buffer out of everybody else's records.
 */
static void
argbuf_forget_all(struct rwa_buffer *dest)
{
   struct rwa_argbuf_encoding *e = dest->encodings;

   while (e) {
      struct rwa_argbuf_encoding *next = e->next;

      free(e->slot);
      free(e);
      e = next;
   }
   dest->encodings = NULL;
   if (dest->listed) {
      struct rwa_buffer **link = &dest->device->encoded;

      while (*link && *link != dest)
         link = &(*link)->next_encoded;
      if (*link == dest)
         *link = dest->next_encoded;
      dest->listed = false;
      dest->next_encoded = NULL;
   }
}

/*
 * WHAT A BUFFER'S OFFSET HAS TO SATISFY, for a member of an argument buffer and for a
 * plain buffer argument alike -- one rule and one sentence, because they are the same
 * arithmetic: Metal's own `offset:` from -setFragmentBuffer:offset:atIndex: or from
 * -[MTLArgumentEncoder setBuffer:offset:atIndex:], and Gallium's binding underneath.
 *
 * `constant` (a UBO) is NOT refused for its alignment here, because bind_stage serves any
 * offset: an aligned one as the binding's own offset, and one this GPU cannot fetch from
 * as a `user_buffer`, which both back ends upload themselves. `device` (an SSBO) is
 * refused, and the asymmetry is the point rather than an omission -- the shader may WRITE
 * an SSBO, so the copy that serves a UBO would take the writes with it when it was thrown
 * away, and Gallium has no user_buffer on a shader buffer for that very reason.
 */
static int
buffer_offset_ok(const struct rwa_device *device, const struct air_resource *r,
                 const struct rwa_buffer *b, size_t offset, const char *name,
                 const char *what, char *why, size_t why_size)
{
   if (offset > b->size) {
      say(why, why_size, "%s is bound at offset %zu of a buffer that holds %zu bytes",
          what, offset, b->size);
      return -1;
   }
   if (r->kind == AIR_RESOURCE_DEVICE_BUFFER &&
       offset % device->ssbo_offset_align != 0) {
      say(why, why_size, "%s is bound at offset %zu, and %s declares it in the `device` "
                         "address space, whose offsets this GPU fetches in multiples of "
                         "%u bytes. A `constant` buffer at such an offset is uploaded "
                         "instead; a `device` one cannot be, because the shader may write "
                         "it and the copy would throw the writes away", what, offset,
          name, device->ssbo_offset_align);
      return -1;
   }
   return 0;
}

/*
 * THE OFFSET A DIRECT BUFFER ARGUMENT WAS BOUND AT, out of the stage's buffer table, and
 * the cross-check between the two tables a driver fills.
 *
 * `rwa_bindings.buffers` says which buffer is at index n and the table says where in it;
 * a driver fills both from the one table Metal has, so where both name a buffer they must
 * name the same one. Two that disagree are a driver filling one of them from the wrong
 * place -- and the alternative to refusing is binding one buffer's memory at the other
 * one's offset, which is a wrong picture and not an error.
 */
static int
direct_buffer_offset(const struct air_resource *r, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const char *name, size_t *offset, char *why, size_t why_size)
{
   *offset = 0;
   if (!table || r->index >= table_count || !table[r->index].buffer)
      return 0;
   if (bindings->buffers && r->index < bindings->buffer_count &&
       bindings->buffers[r->index] &&
       bindings->buffers[r->index] != table[r->index].buffer) {
      say(why, why_size, "the two buffer tables of this draw disagree about index %u: %s "
                         "reads a buffer there, and one table names one buffer and the "
                         "other names another", r->index, name);
      return -1;
   }
   *offset = table[r->index].offset;
   return 0;
}

/*
 * ONE MEMBER, AT THE DRAW: what is bound for the resource the frontend resolved out of a
 * set, and the five refusals that are the whole point of this feature.
 *
 * `r` is a resource whose `argbuf_set` is not ~0u: a member of the set bound at Metal
 * buffer index `r->argbuf_set`, named `r->argbuf_id` by the application and bound at
 * `r->index` by this library. What comes back is whichever of the three pointers the
 * member's kind asks for, or -1 and a sentence.
 */
static int
argbuf_member(const struct air_resource *r, const struct rwa_buffer_bind *table,
              unsigned table_count, const char *name, struct rwa_buffer **buffer,
              size_t *offset, struct rwa_texture **texture, struct rwa_sampler **sampler,
              char *why, size_t why_size)
{
   const char *kind = r->kind == AIR_RESOURCE_SAMPLER   ? "sampler"
                    : r->kind == AIR_RESOURCE_TEXTURE   ? "texture"
                    : r->kind == AIR_RESOURCE_IMAGE     ? "texture"
                                                        : "buffer";
   const char *member = r->name ? r->name : "an unnamed member";

   if (buffer)
      *buffer = NULL;
   if (texture)
      *texture = NULL;
   if (sampler)
      *sampler = NULL;
   if (offset)
      *offset = 0;

   /* Nothing bound at the set's own Metal index. The shader would read a descriptor out
    * of memory that is not there at all.
    */
   const struct rwa_buffer_bind *bind =
      table && r->argbuf_set < table_count ? &table[r->argbuf_set] : NULL;
   if (!bind || !bind->buffer) {
      say(why, why_size, "%s reads %s `%s` out of the argument buffer at Metal buffer "
                         "index %u and nothing is bound there (%u slot%s given)", name,
          kind, member, r->argbuf_set, table_count, table_count == 1 ? "" : "s");
      return -1;
   }

   /*
    * THE REFUSAL THIS FEATURE IS MOSTLY MADE OF: a buffer is bound there, and it was
    * never filled through an MTLArgumentEncoder.
    *
    * Metal's argument buffer holds 8-byte handles, and an application may put them there
    * by any means: the processor writing them, a compute kernel writing them, a blit
    * copying them from another buffer. This library binds a member from the RECORD an
    * encoder left and never from the buffer's contents, so for those three there is
    * nothing to bind -- and nothing distinguishes such a buffer from a correctly encoded
    * one except the absence of that record. The alternative to this sentence is not a
    * worse picture, it is drawing over whatever resource index 0 happens to hold.
    */
   if (rwa_argbuf_encoded_members(bind->buffer, bind->offset) == 0) {
      say(why, why_size, "the buffer bound as the argument buffer at Metal buffer index "
                         "%u (offset %zu) was never filled through an MTLArgumentEncoder, "
                         "so there is no record of what %s's %s `%s` (id %u) should be. "
                         "This driver binds an argument buffer's members from what the "
                         "encoder recorded and never from the handles in the buffer, "
                         "which are an Apple GPU's descriptors; one written by the "
                         "processor, by a kernel or by a blit cannot be read here at all",
          r->argbuf_set, bind->offset, name, kind, member, r->argbuf_id);
      return -1;
   }

   const struct rwa_argbuf_encoding *e = argbuf_find(bind->buffer, bind->offset);
   const struct rwa_argbuf_slot *sl =
      e && r->argbuf_id < e->slots ? &e->slot[r->argbuf_id] : NULL;

   /* Encoded, but not this member: Metal would have written a handle of zero there and
    * the GPU would read descriptor zero of the device, which is some other resource.
    */
   if (!sl || !sl->set) {
      say(why, why_size, "%s reads %s `%s` at id %u of the argument buffer at Metal "
                         "buffer index %u, and that id was never set on the encoder "
                         "(%u member%s encoded at offset %zu)", name, kind, member,
          r->argbuf_id, r->argbuf_set, e ? e->members : 0,
          e && e->members == 1 ? "" : "s", bind->offset);
      return -1;
   }
   if (sl->destroyed) {
      say(why, why_size, "the %s encoded at id %u of the argument buffer at Metal buffer "
                         "index %u has been destroyed since, and %s reads `%s` out of it",
          kind, r->argbuf_id, r->argbuf_set, name, member);
      return -1;
   }

   /* Encoded as the wrong kind of thing. The id is the same number in both namings, so
    * an application that sent -setTexture:atIndex: where the shader declares a buffer
    * has either the wrong shader or the wrong id, and the handle Metal wrote would be a
    * texture descriptor read as a pointer.
    */
   unsigned want = r->kind == AIR_RESOURCE_SAMPLER ? RWA_ARGBUF_SAMPLER
                 : r->kind == AIR_RESOURCE_TEXTURE ? RWA_ARGBUF_TEXTURE
                 : r->kind == AIR_RESOURCE_IMAGE   ? RWA_ARGBUF_TEXTURE
                                                   : RWA_ARGBUF_BUFFER;
   if (sl->kind != want) {
      static const char *const encoded_as[] = { "a buffer", "a texture", "a sampler" };

      say(why, why_size, "%s declares %s `%s` at id %u of the argument buffer at Metal "
                         "buffer index %u, and %s was encoded there", name, kind, member,
          r->argbuf_id, r->argbuf_set,
          sl->kind < 3 ? encoded_as[sl->kind] : "something else");
      return -1;
   }

   if (want == RWA_ARGBUF_BUFFER) {
      /* Metal's own offset:, honoured, by the rule a direct argument's offset follows:
       * see buffer_offset_ok, which is where both sentences live.
       */
      char what[192];

      snprintf(what, sizeof(what), "the buffer encoded at id %u of the argument buffer at "
                                   "Metal buffer index %u (member `%s`)", r->argbuf_id,
               r->argbuf_set, member);
      if (buffer_offset_ok(sl->buffer->device, r, sl->buffer, sl->offset, name, what, why,
                           why_size) != 0)
         return -1;
      if (buffer)
         *buffer = sl->buffer;
      if (offset)
         *offset = sl->offset;
   } else if (want == RWA_ARGBUF_TEXTURE) {
      if (texture)
         *texture = sl->texture;
   } else if (sampler) {
      *sampler = sl->sampler;
   }
   return 0;
}

/*
 * The element type of a texture argument as Apple's metadata declares it, onto the slot:
 * the word inside the angle brackets of air.arg_type_name, which is the Metal
 * programmer's own `texture2d<half, write>` or `texture2d<uint, sample>`.
 *
 * It is read from the name rather than from the shader's instructions because it is the
 * declaration a driver has to honour, and the only statement of the element type in
 * hand that did not come through this front end's translation. All three fields are
 * written or none: a name this does not recognise leaves declared_element NULL, which
 * is how every reader asks whether there is a declaration at all.
 */
static void
declare_slot_element(const char *type_name, struct rwa_slot *slot)
{
   const char *lt = type_name ? strchr(type_name, '<') : NULL;
   if (!lt)
      return;
   for (lt++; *lt == ' '; lt++)
      ;

   /* Every element type MSL allows a texture: 32- and 16-bit, and no 8-bit one -- a
    * texture of chars is spelled with a normalised format and read as float.
    */
   static const struct { const char *word; nir_alu_type type; unsigned bits; } words[] = {
      { "float",  nir_type_float, 32 }, { "half",   nir_type_float, 16 },
      { "int",    nir_type_int,   32 }, { "short",  nir_type_int,   16 },
      { "uint",   nir_type_uint,  32 }, { "ushort", nir_type_uint,  16 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(words); i++) {
      size_t n = strlen(words[i].word);
      /* the whole word and not a prefix of it: "ushort" must not read as "uint" */
      if (strncmp(lt, words[i].word, n) ||
          (lt[n] != ',' && lt[n] != '>' && lt[n] != ' '))
         continue;
      slot->declared_type = words[i].type;
      slot->declared_element = words[i].word;
      slot->declared_bits = words[i].bits;
      return;
   }
}

/* The shape of every texture slot a kernel touches, off its own instructions.
 *
 * This is air_run's image_shapes() and texture_shapes() in one pass, and the reason
 * they read instructions rather than the Metal type name in the metadata is theirs:
 * air.read_texture_* and air.write_texture_* become nir_image_load and nir_image_store
 * while a read-only texture's read() becomes a txf (air_intrinsics.c), so whether a
 * slot wants a sampler view or an image view, and what element type it is read as, are
 * properties of the instruction the GPU will execute. air_run reads them to invent a
 * texture; here they are read to check the one the caller brought, which is the same
 * knowledge pointed the other way.
 *
 * Per slot and not per shader: BlitLumaKernel_Unorm reads a uint image and writes a
 * half one, so one answer for the kernel would be right for one of its two images and
 * quietly wrong for the other.
 *
 * `compare_sampler` is the one answer here that is about SAMPLER slots and not texture
 * slots, and is optional. It records which samplers a shadow texture instruction reads,
 * which is the question struct rwa_sampler exists to answer: Metal decides at the
 * sample call that a comparison happens, Gallium decides it in the sampler state, and
 * the two only agree if the comparison is switched on for exactly these slots. Read off
 * the instructions for the same reason everything else here is: a `constexpr sampler`
 * carrying compare_func::less is still a plain sampler to every sample() that reads it.
 */
static void
slot_shapes(nir_shader *cs, struct rwa_slot slots[RWA_MAX_TEXTURES],
            bool compare_sampler[RWA_MAX_TEXTURES])
{
   nir_foreach_function_impl(impl, cs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            unsigned binding;
            nir_alu_type type;
            enum glsl_sampler_dim dim;
            bool is_array;

            bool is_tex = instr->type == nir_instr_type_tex;

            if (is_tex) {
               nir_tex_instr *t = nir_instr_as_tex(instr);
               binding = t->texture_index;
               type = t->dest_type;
               dim = t->sampler_dim;
               is_array = t->is_array;
               if (compare_sampler && t->is_shadow &&
                   t->sampler_index < RWA_MAX_TEXTURES)
                  compare_sampler[t->sampler_index] = true;
               if (t->is_shadow && binding < RWA_MAX_TEXTURES)
                  slots[binding].shadow = true;
            } else if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic == nir_intrinsic_image_load)
                  type = nir_intrinsic_dest_type(in);
               else if (in->intrinsic == nir_intrinsic_image_store)
                  type = nir_intrinsic_src_type(in);
               else
                  continue;
               /* a computed binding: there is nothing here to check a texture against,
                * and the slot stays unknown rather than wrongly shaped
                */
               if (!nir_src_is_const(in->src[0]))
                  continue;
               binding = nir_src_as_uint(in->src[0]);
               dim = nir_intrinsic_image_dim(in);
               is_array = nir_intrinsic_image_array(in);
            } else {
               continue;
            }

            if (binding >= RWA_MAX_TEXTURES)
               continue;   /* an index past the slots is refused by name in rwa_dispatch */
            if (!slots[binding].shape_known) {
               slots[binding].shape_known = true;
               slots[binding].dim = dim;
               slots[binding].is_array = is_array;
            }

            /* The element type is taken from a tex instruction and from nothing else.
             *
             * nir_tex_instr::dest_type is a real statement about the texture: a half
             * texture read through Metal's read() becomes a txf whose dest_type is
             * float16, and that is the type the slot holds. An image_load's dest_type
             * and an image_store's src_type are not: with format=none they mean "raw
             * bits, the bound image's format decides the conversion", so the front end
             * emits uint for both, and BlitKernel_Unorm -- whose dst is declared
             * texture2d<half, write> -- stores through src_type=uint. Reading that as a
             * claim about the texture refused 5 of AV1SW's 11 kernels when each was
             * bound the formats its own metadata asks for, measured with
             * air_metal_test: every one of the _Unorm kernels, whose destination is
             * half, and for binding a float format to what was taken for an integer
             * shader -- the opposite of what Apple declared.
             *
             * The shape (dim, array) is a different matter and is taken from either,
             * because an image intrinsic's image_dim does say which texture it is.
             */
            if (is_tex && !slots[binding].type_known) {
               slots[binding].type_known = true;
               slots[binding].type = nir_alu_type_get_base_type(type);
            }
         }
      }
   }
}

struct rwa_compute *
rwa_compute_create(struct rwa_device *device, const void *bitcode, size_t size,
                   const char *entry, struct rwa_compute_info *info,
                   char *why, size_t why_size)
{
   RWA_LOCK(device);
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return NULL;
   }

   struct rwa_compute *compute = calloc(1, sizeof(*compute));
   if (!compute) {
      say(why, why_size, "out of memory compiling a shader");
      return NULL;
   }
   compute->device = device;
   compute->mem_ctx = ralloc_context(NULL);

   /* Function constants are taken as zero. There is nothing to take them from: Metal's
    * specialization goes through -[MTLFunction newFunctionWithConstantValues:], which
    * is one of the methods that run inside Metal's own classes through a nil compiler
    * and return nil before a driver sees them (docs/metal.md 10.7). A module that needs
    * real values will say so -- the translator refuses what it cannot fold.
    */
   struct air_constant_value *constants;
   unsigned num_constants =
      air_module_function_constants(compute->mem_ctx, bitcode, size, &constants);

   /* library_wrapper is false, unlike air_run --library: a wrapped air.visible function
    * is a shader made up to be measurable, not a pipeline anyone can dispatch. Metal
    * stitches those into a caller at pipeline time (air.stitching_info), which this
    * frontend does not implement, and a driver asked to make a compute pipeline out of
    * one should be told that rather than handed a wrapper.
    */
   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
   };
   const char *error;
   compute->nir = air_to_nir(compute->mem_ctx, bitcode, size, entry, &options,
                             device->nir_options, &compute->info, &error);
   if (!compute->nir) {
      /* The sentence the translator wrote, which is the one that matters: it begins
       * with its own category (reader, stage, interface, instruction, intrinsic) and
       * names what it met. 135 of the corpus's 456 modules are refused with one of
       * these, and a driver should repeat it to the application rather than swallow it.
       */
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      goto fail;
   }

   if (compute->info.stage != MESA_SHADER_COMPUTE) {
      /* Nothing reaches the first branch as of now: the translator refuses an
       * air.visible function itself, with "stage: air.visible, a library function (not
       * yet)", and never returns info for one. It is here because that refusal is the
       * frontend's own wording about its own limit, and the day the frontend translates
       * these without a wrapper this is the sentence a driver should get instead.
       */
      if (compute->info.stage == MESA_SHADER_NONE)
         say(why, why_size, "%s is an air.visible library function and not an entry "
                            "point, so it is not a compute pipeline: Metal stitches "
                            "these into a caller at pipeline time",
             compute->info.entry_point ? compute->info.entry_point : "the function");
      else
         /* the stage in words and not as its enumerator's name: this sentence ends up
          * in an NSError that an application shows a person
          */
         say(why, why_size, "%s is a %s shader, and this makes compute pipelines",
             compute->info.entry_point ? compute->info.entry_point : "the function",
             compute->info.stage >= MESA_SHADER_VERTEX &&
             compute->info.stage < MESA_SHADER_STAGES
                ? _mesa_shader_stage_to_string(compute->info.stage) : "non-compute");
      goto fail;
   }

   /* What the shader expects to be bound, counted the way Metal counts it: by the
    * highest index plus one, because the indices are the binding numbers and a kernel
    * using [[buffer(14)]] alone still needs fifteen slots to be reachable.
    */
   for (unsigned i = 0; i < compute->info.num_resources; i++) {
      const struct air_resource *r = &compute->info.resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         compute->caps.buffers = MAX2(compute->caps.buffers, r->index + 1);
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         /* Metal sizes this one at dispatch, with
          * -setThreadgroupMemoryLength:atIndex:, and rwa_dispatch has no argument for
          * it. Recorded rather than refused here, so that a pipeline which is
          * perfectly compilable is not refused for the sake of a dispatch nobody has
          * asked for yet.
          */
         compute->dynamic_threadgroup = true;
         break;
      case AIR_RESOURCE_TEXTURE:
         compute->caps.textures = MAX2(compute->caps.textures, r->index + 1);
         /* and which slot it is, so that a dispatch can bind a sampler view here and
          * an image view at the next index: Metal gives a sampled texture and a
          * written one the same [[texture(n)]] index space, and a driver told only
          * "textures: 2" cannot tell which of the two it has.
          */
         if (r->index < RWA_MAX_TEXTURES) {
            compute->slots[r->index].sampled = true;
            compute->slots[r->index].read |= r->read;
            compute->slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &compute->slots[r->index]);
         }
         break;
      case AIR_RESOURCE_IMAGE:
         /* A texture the kernel writes. Metal gives it a [[texture(n)]] index like any
          * other, so it counts in the same total a driver has to fill; what differs is
          * that Gallium wants it as an image view and not a sampler view
          * (air_to_nir.c), which is why the two are counted apart as well.
          */
         compute->caps.textures = MAX2(compute->caps.textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            compute->slots[r->index].stored = true;
            compute->slots[r->index].read |= r->read;
            compute->slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &compute->slots[r->index]);
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         /* Only the ones the API has to bind. A `constexpr sampler` the shader declares
          * itself is already decoded (air_resource.sampler) and is nothing for a driver
          * to create; counting it here would tell the driver to bind a slot it must
          * leave alone.
          */
         if (!r->inline_sampler)
            compute->caps.samplers = MAX2(compute->caps.samplers, r->index + 1);
         break;
      }
   }

   slot_shapes(compute->nir, compute->slots, compute->compare_sampler);

   compute->caps.static_shared_bytes = compute->info.threadgroup_bytes;
   compute->caps.max_threads_per_group = device->max_threads_per_group;
   compute->caps.thread_execution_width = device->thread_execution_width;
   /* And which of those buffer indices are sets rather than arguments, so that a driver
    * knows which of its bound buffers to pass as rwa_dispatch_buffers' array.
    */
   if (argbuf_mask_of(&compute->info,
                      compute->info.entry_point ? compute->info.entry_point
                                                : "the function",
                      &compute->caps.argbuf_mask, why, why_size) != 0)
      goto fail;

   if (info)
      *info = compute->caps;
   return compute;

fail:
   ralloc_free(compute->mem_ctx);
   free(compute);
   return NULL;
}

/* Unbound before it is deleted, always. A Gallium context keeps a pointer to the state
 * bound in it, and softpipe asserts that the one being deleted is not that pointer
 * (sp_state_shader.c, softpipe_delete_compute_state) -- rightly, since the alternative
 * is a context holding freed memory until something else is bound. air_run never meets
 * this because a harness that runs one kernel and exits never deletes anything; a
 * library whose caller makes and drops pipelines all day meets it at once.
 *
 * Unbinding another pipeline's state in passing costs nothing: the device has one
 * context, and rwa_dispatch binds the state it is about to launch every time rather than
 * trusting what was bound before.
 */
static void
delete_compute_state(struct rwa_device *device, void *cso)
{
   device->pipe->bind_compute_state(device->pipe, NULL);
   device->pipe->delete_compute_state(device->pipe, cso);
}

void
rwa_compute_destroy(struct rwa_compute *compute)
{
   if (!compute)
      return;
   RWA_LOCK(compute->device);
   if (compute->cso)
      delete_compute_state(compute->device, compute->cso);
   /* and the states built for the samplers the shader declared itself. Nothing is
    * unbound first, for the reason rwa_sampler_destroy gives: a dispatch leaves
    * nothing of its own bound.
    */
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++)
      if (compute->own_sampler[i]) {
         rwa_forget_samplers_of(compute->device, compute->own_sampler[i]);
         compute->device->pipe->delete_sampler_state(compute->device->pipe,
                                                     compute->own_sampler[i]);
      }
   ralloc_free(compute->mem_ctx);
   free(compute);
}

/* The compiled state for one threadgroup size, made on demand and kept.
 *
 * The size is baked in rather than left variable, and that is not optional: softpipe
 * reads the block size from TGSI_PROPERTY_CS_FIXED_BLOCK_*, and with a variable size
 * those are zero, so it runs ZERO threads and the output buffer comes back exactly as
 * it went in. That looked like a kernel that did nothing (docs/air.md section 7.4). It
 * is also the only path with evidence behind it: every number in docs/air.md was
 * measured through a fixed size, so this does what has been measured and not what the
 * hardware might also accept.
 *
 * A clone, because a Gallium driver takes the NIR it is given -- ir3 lowers I/O in it
 * and then steals it into the shader object -- and because the passes below fold the
 * threadgroup size into the code, so the shader as translated has to stay untouched for
 * the next size.
 */
static void *
compute_state_for(struct rwa_compute *compute, const unsigned block[3],
                  char *why, size_t why_size)
{
   struct rwa_device *device = compute->device;

   if (compute->cso && compute->cso_block[0] == block[0] &&
       compute->cso_block[1] == block[1] && compute->cso_block[2] == block[2])
      return compute->cso;

   if (compute->cso) {
      delete_compute_state(device, compute->cso);
      compute->cso = NULL;
   }

   nir_shader *cs = nir_shader_clone(NULL, compute->nir);
   if (!cs) {
      say(why, why_size, "out of memory compiling the shader");
      return NULL;
   }
   cs->info.workgroup_size[0] = block[0];
   cs->info.workgroup_size[1] = block[1];
   cs->info.workgroup_size[2] = block[2];
   cs->info.workgroup_size_variable = false;

   finalize_for_gallium(cs, device->screen, device->ubo_base);

   void *cso = device->pipe->create_compute_state(device->pipe,
      &(struct pipe_compute_state){
         .ir_type = PIPE_SHADER_IR_NIR, .prog = cs,
         .static_shared_mem = cs->info.shared_size });
   if (!cso) {
      /* The clone is not freed here: a driver that refused it may or may not have taken
       * it already, and neither of the two drivers in this build can reach this at all
       * (both return a state object and report a bad shader later, at launch).
       */
      say(why, why_size, "%s would not make a compute pipeline of %s",
          device->screen->get_name(device->screen),
          compute->info.entry_point ? compute->info.entry_point : "the shader");
      return NULL;
   }

   /* What the compiled variant really takes, where the driver will say: this is the
    * hardware's number and not the screen's guess, because it is read off the variant
    * ir3 produced (fd6_get_compute_state_info -> threadsize_base * max_waves, doubled
    * for a double-wide variant). Checked rather than reported, since the pipeline has
    * already told its caller what it believed at creation.
    */
   if (device->pipe->get_compute_state_info) {
      struct pipe_compute_state_object_info si = { 0 };
      device->pipe->get_compute_state_info(device->pipe, cso, &si);
      unsigned threads = block[0] * block[1] * block[2];
      if (si.max_threads && threads > si.max_threads) {
         say(why, why_size, "this dispatch asks for %u threads in a threadgroup and the "
                            "compiled shader takes at most %u: it uses too many "
                            "registers for a group that large", threads, si.max_threads);
         delete_compute_state(device, cso);
         return NULL;
      }
   }

   compute->cso = cso;
   compute->cso_block[0] = block[0];
   compute->cso_block[1] = block[1];
   compute->cso_block[2] = block[2];
   return cso;
}

/* Wait for the work, and say so when it does not come.
 *
 * This matters more than it looks. On 20 October a dispatch hung the GPU -- our own
 * driver said "gpu: no answer: submission 2 is the last, the core has done 1" -- and
 * every dispatch for the rest of that boot was accepted, returned, and did nothing.
 * air_run did not wait on a fence, so it printed the buffer it had filled itself as
 * though the GPU had answered: 21 of the 47 kernels of one run were vacuous that way
 * before anyone noticed (docs/air.md section 5). A driver that returned such a buffer
 * to an application would be worse off than air_run, because nobody is reading the
 * numbers.
 *
 * `required` is the difference between the two callers. After a launch_grid there is
 * work outstanding, so a driver that hands over no fence has left nobody able to tell
 * whether the GPU finished, and that is a failure. rwa_finish may be called with
 * nothing outstanding at all, and then no fence means there was nothing to wait for.
 */
static int
finish_or_say_why(struct rwa_device *device, bool required, const char *what,
                  char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = NULL;
   rwa_trace("finish: flush (%s)", what);
   device->pipe->flush(device->pipe, &fence, 0);
   rwa_trace("finish: flushed, fence %p", (void *) fence);
   if (!fence) {
      if (!required)
         return 0;
      say(why, why_size, "the GPU driver gave no fence for the %s, so nothing can tell "
                         "whether it finished; a dispatch nobody waited for is not a "
                         "result", what);
      return -1;
   }

   bool done = device->screen->fence_finish(device->screen, NULL, fence,
                                            RWA_FENCE_TIMEOUT_NS);
   rwa_trace("finish: fence_finish done %d", (int) done);
   device->screen->fence_reference(device->screen, &fence, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the %s within two seconds. Anything in "
                         "the buffers is what was put there, not what the shader "
                         "computed. The likeliest reason is the shader's input: a "
                         "kernel whose buffers carry counts, indices or sentinels, "
                         "given values it was never written for, loops on a condition "
                         "that never comes -- both kernels measured this way turned out "
                         "to be exactly that (docs/air.md section 5). And one timeout "
                         "wedges this GPU for the rest of the boot, so every later "
                         "dispatch in it is vacuous too", what);
      return -1;
   }
   return 0;
}

/* What the shader calls a texture slot, in the words a Metal programmer wrote it in,
 * so that a refusal about a mismatch names both sides in one vocabulary.
 */
static const char *
shader_texture_name(enum glsl_sampler_dim dim, bool is_array)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:   return is_array ? "texture1d_array" : "texture1d";
   case GLSL_SAMPLER_DIM_2D:   return is_array ? "texture2d_array" : "texture2d";
   case GLSL_SAMPLER_DIM_3D:   return "texture3d";
   case GLSL_SAMPLER_DIM_CUBE: return is_array ? "texturecube_array" : "texturecube";
   case GLSL_SAMPLER_DIM_MS:   return is_array ? "texture2d_ms_array" : "texture2d_ms";
   case GLSL_SAMPLER_DIM_BUF:  return "texture_buffer";
   default:                    return "a texture of a kind with no Metal name";
   }
}

static const char *
base_type_name(nir_alu_type type)
{
   switch (type) {
   case nir_type_int:   return "int";
   case nir_type_uint:  return "uint";
   case nir_type_float: return "float";
   default:             return "a type with no Metal name";
   }
}

/* The slot's kind as MTLTextureType, which is the number rwa_texture_shape.type takes.
 *
 * One table, read by the two callers that must agree: texture_fits, which refuses a
 * bound texture whose type is not this number, and rwa_module_textures, which reports
 * this number so a caller can ask for a texture that fits. The mismatch the sweep in
 * userland/src/metal_drv_test.m measured came from a caller having no way to ask; two
 * tables pointing opposite ways would have been the next way to get it wrong.
 *
 * False when the dimension has no Metal spelling at all -- a kind no AIR module can
 * declare, which is refused by name rather than compared against.
 */
static bool
metal_texture_type(enum glsl_sampler_dim dim, bool is_array, unsigned *out)
{
   switch (dim) {
   case GLSL_SAMPLER_DIM_1D:
      *out = is_array ? RWA_TYPE_1D_ARRAY : RWA_TYPE_1D;
      return true;
   case GLSL_SAMPLER_DIM_2D:
      *out = is_array ? RWA_TYPE_2D_ARRAY : RWA_TYPE_2D;
      return true;
   case GLSL_SAMPLER_DIM_3D:
      *out = RWA_TYPE_3D;
      return true;
   case GLSL_SAMPLER_DIM_CUBE:
      *out = is_array ? RWA_TYPE_CUBE_ARRAY : RWA_TYPE_CUBE;
      return true;
   case GLSL_SAMPLER_DIM_MS:
      *out = is_array ? RWA_TYPE_2D_MULTISAMPLE_ARRAY : RWA_TYPE_2D_MULTISAMPLE;
      return true;
   case GLSL_SAMPLER_DIM_BUF:
      *out = RWA_TYPE_TEXTURE_BUFFER;
      return true;
   default:
      return false;
   }
}

/*
 * What element type the shader asks of a slot, and in whose words -- Apple's declaration
 * first, the translated instructions only where there is none.
 *
 * That order is the whole of the element check, and it is here rather than inline in it
 * because rwa_module_textures has to report the same answer the check will judge by: a
 * query that preferred the NIR would tell a caller to bind a format the check then
 * refuses. An image_store's src_type is a transport type -- "raw bits, the bound format
 * decides" -- so judging by it refuses every float or normalised image the corpus writes
 * (slot_shapes says what that cost); a txf's dest_type is a real statement and is the
 * fallback for a slot whose metadata carries no type name.
 *
 * False when neither exists, and that is the right way round: this exists to catch a
 * caller binding an integer texture where the shader reads floats, and a slot nothing
 * describes is a slot there are no grounds to refuse. `bits` may be NULL, and is 0 for
 * the NIR fallback, which carries the class and not the width.
 */
static bool
slot_element(const struct rwa_slot *s, nir_alu_type *type, const char **word,
             unsigned *bits)
{
   if (s->declared_element) {
      *type = s->declared_type;
      *word = s->declared_element;
      if (bits)
         *bits = s->declared_bits;
      return true;
   }
   if (s->type_known) {
      *type = s->type;
      *word = base_type_name(s->type);
      if (bits)
         *bits = 0;
      return true;
   }
   return false;
}

/*
 * Whether the texture the caller bound is the texture the shader declared.
 *
 * Metal checks this itself: a texture2d<float> parameter takes neither a 3D texture nor
 * an integer format, and a driver that let either through would be the lenient one. The
 * reason to check rather than trust is in docs/air.md section 5 -- with a 2D texture
 * bound where three shaders sample a 3D one, all three "passed", and only a real 4x4x4
 * texture turned their answers into evidence. A shape that is almost right is the
 * failure that reads like a result.
 */
static bool
texture_fits(const struct rwa_texture *t, const struct rwa_slot *s, const char *name,
             unsigned index, char *why, size_t why_size)
{
   if (!s->shape_known)
      return true;   /* a computed binding: nothing was declared to compare against */

   /*
    * A COMPARISON NEEDS A DEPTH TEXTURE, and this is Metal's own rule rather than a
    * caution: sample_compare is declared on depth2d and depth2d_array and on nothing
    * else, so a colour texture bound under one is a caller's mistake and Metal itself
    * catches it.
    *
    * It is checked here because the Adreno does not. The first device run of
    * tools/air/sampcheck.py's comparison cases put a shadow sample over an
    * r32g32b32a32_float texture, which is what the harness bound, and every case came
    * back with THE TEXEL -- 101 where a comparison must answer 0 or 1, and for
    * compare_func::always and compare_func::never too, which no compare function and no
    * clamped reference can explain. The chain above it was all correct and the device
    * log says so: ir3 emitted the shadow form (`samgq.s ... s#0, t#0`), air_run reported
    * `APPLIED (a shadow sample reads this slot)` for all 32, and fd6_sampler_state_create
    * writes A6XX_TEX_SAMP_1_COMPARE_FUNC whenever compare_mode is set. The texture unit
    * does the comparison in its depth path and a colour format never enters it.
    *
    * A shadow lookup that answers the texel instead of 0 or 1 is the exact shape of
    * wrongness this port refuses on principle, and the hardware will not say no, so the
    * library does.
    */
   if (s->shadow && !format_is_depth_stencil(t->res->format)) {
      say(why, why_size, "%s samples texture %u with a comparison and the texture bound "
                         "there is %s, which is a colour format: Metal declares "
                         "sample_compare on depth2d alone, and this GPU answers a "
                         "comparison of a colour texture with the texel instead of 0 or 1",
          name, index, t->format_name);
      return false;
   }

   /* Compared as MTLTextureType numbers, in the one direction metal_texture_type goes:
    * the bound texture's type is already Metal's own, so mapping the DECLARATION to
    * Metal rather than the binding to Gallium leaves one table instead of two, and that
    * table is the one rwa_module_textures reports from.
    */
   unsigned declared;
   if (!metal_texture_type(s->dim, s->is_array, &declared)) {
      say(why, why_size, "%s declares texture %u as %s, which has no MTLTextureType, so "
                         "there is no texture a caller could bind there", name, index,
          shader_texture_name(s->dim, s->is_array));
      return false;
   }
   if (declared != t->shape.type) {
      say(why, why_size, "%s declares texture %u as a %s and the texture bound there is a "
                         "%s", name, index, shader_texture_name(s->dim, s->is_array),
          texture_type_name(t->shape.type));
      return false;
   }

   /* The element type, which Metal writes into the shader's own type and the API into
    * the pixel format. Integer formats are exactly the ones a shader must read as
    * integers: the bits of a float read as a uint, or a uint fed through a format's
    * conversion, both come back as numbers. Which declaration counts, and why, is
    * slot_element's -- shared with the query so that what a caller is told to bind and
    * what it is refused for cannot be two different things.
    */
   nir_alu_type want = util_format_is_pure_uint(t->res->format) ? nir_type_uint
                     : util_format_is_pure_sint(t->res->format) ? nir_type_int
                                                                : nir_type_float;
   nir_alu_type have;
   const char *have_word;
   if (!slot_element(s, &have, &have_word, NULL))
      return true;
   if (want != have) {
      say(why, why_size, "%s reads texture %u as a %s<%s> and %s is %s format", name, index,
          shader_texture_name(s->dim, s->is_array), have_word, t->format_name,
          want == nir_type_float ? "a floating-point or normalised"
                                 : want == nir_type_uint ? "an unsigned integer"
                                                         : "a signed integer");
      return false;
   }
   return true;
}

/* The state for a texture slot no sampler reaches: nearest, clamped, in pixels.
 *
 * It is not a guess about what the shader wanted -- a slot gets this only when the
 * shader declared no sampler for it at all, which means every fetch from it is a Metal
 * read(), a txf that carries its own integer coordinate and ignores the sampler
 * entirely. What needs the state to exist is softpipe: set_shader_sampler() hands the
 * executor samplers[unit] for every unit the shader touches (sp_state_derived.c) and
 * the texture code dereferences it, so a NULL in a used slot is a crash and not a
 * default. These are also the values air_run binds in its compute path, so a number
 * measured here and a number measured there are comparable.
 */
static void *
default_sampler(struct rwa_device *device)
{
   if (!device->default_sampler) {
      device->default_sampler = device->pipe->create_sampler_state(device->pipe,
         &(struct pipe_sampler_state){
            .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
            .min_img_filter = PIPE_TEX_FILTER_NEAREST,
            .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
            .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
            .unnormalized_coords = true });
   }
   return device->default_sampler;
}

/*
 * Which Metal buffer indices a module declares ARGUMENT BUFFERS at, one bit each, and a
 * refusal when one is past the 32 a mask holds.
 *
 * A driver needs this for the reason it needs the vertex stream mask: Metal has one
 * buffer table per stage, an index in it is a stream, a buffer argument or a set, and
 * only the shader and the vertex descriptor together say which. Thirty-two is not a
 * narrowing in practice -- every module of both corpora carries
 * `air.max_device_buffers i32 31`, which is Metal's own limit on this device -- but a
 * set past it has to be named rather than dropped out of a mask, because an index
 * missing from this mask is an index a driver would hand over as a plain buffer.
 */
static int
argbuf_mask_of(const struct air_shader_info *info, const char *name, unsigned *mask,
               char *why, size_t why_size)
{
   *mask = 0;
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      if (r->argbuf_set == ~0u)
         continue;
      if (r->argbuf_set >= 32) {
         say(why, why_size, "%s declares an argument buffer at Metal buffer index %u, and "
                            "this contract reports the first 32 indices", name,
             r->argbuf_set);
         return -1;
      }
      *mask |= 1u << r->argbuf_set;
   }
   return 0;
}

/*
 * Everything a stage declares has to be bound, of the right kind and big enough -- and
 * the refusals are the same sentences whether the stage is a dispatch's kernel or a
 * draw's fragment shader, so they are written once and pointed at a stage's own
 * resources and texture slots. The counterpart that actually binds is bind_stage below;
 * this one only decides whether it may.
 *
 * A stage dispatched with nothing in a slot it reads does not fail: it reads whatever
 * the slot holds and writes a plausible answer, which is the one outcome worse than an
 * error (docs/air.md section 4). The buffer sizes are checked against air.buffer_size,
 * which Apple's own metadata carries for most arguments -- a shader handed a buffer
 * shorter than it declares writes past the end of it, and on this GPU that is not a
 * fault but another shader's memory.
 */
static int
check_bindings(const struct air_shader_info *info, const struct rwa_slot *slots,
               const struct rwa_bindings *bindings,
               const struct rwa_buffer_bind *table, unsigned table_count,
               const char *name, char *why, size_t why_size)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];

      /*
       * A MEMBER OF AN ARGUMENT BUFFER comes from the encoder's record and not from the
       * caller's arrays, and everything below this point is the same for both: the
       * member's own `index` is the Gallium slot either way, and what is checked about a
       * texture or a buffer does not depend on how the application named it.
       *
       * argbuf_member is where this feature's refusals live, the unencoded buffer among
       * them. A member resolved here is a resource of this device that exists.
       */
      struct rwa_buffer *mbuffer = NULL;
      struct rwa_texture *mtexture = NULL;
      size_t moffset = 0;
      bool member = r->argbuf_set != ~0u;

      if (member && argbuf_member(r, table, table_count, name, &mbuffer, &moffset,
                                  &mtexture, NULL, why, why_size) != 0)
         return -1;

      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER: {
         struct rwa_buffer *b = mbuffer;

         if (!member) {
            if (r->index >= bindings->buffer_count || !bindings->buffers[r->index]) {
               say(why, why_size, "%s reads buffer %u and %u buffer%s bound", name,
                   r->index, bindings->buffer_count,
                   bindings->buffer_count == 1 ? " was" : "s were");
               return -1;
            }
            b = bindings->buffers[r->index];
            /* METAL'S OWN `offset:` on a buffer argument, which this contract used to
             * have nowhere to put: an application that packs several uniform blocks
             * into one allocation and moves the offset per draw is the ordinary case,
             * and the window server of this port does it 55 times a boot.
             */
            char what[96];

            if (direct_buffer_offset(r, bindings, table, table_count, name, &moffset, why,
                                     why_size) != 0)
               return -1;
            snprintf(what, sizeof(what), "buffer %u of %s", r->index, name);
            if (buffer_offset_ok(b->device, r, b, moffset, name, what, why, why_size) != 0)
               return -1;
         }
         /* `r->size` is air.buffer_size, which a member never carries: the frontend
          * adds a member's resource with a size of zero because the nested descriptor
          * has no such key (air_to_nir.c's allocate_argbuf_indices). Where it IS
          * carried, what the shader can read has to be there AFTER the offset: a
          * buffer bound 1164 bytes in is 1164 bytes shorter for the shader than it is
          * for the application.
          */
         if (r->size && b->size - MIN2(b->size, moffset) < r->size) {
            say(why, why_size, "buffer %u is %zu bytes%s and %s declares it as %u",
                r->index, b->size - MIN2(b->size, moffset),
                moffset ? " after the offset it is bound at" : "", name, r->size);
            return -1;
         }
         break;
      }

      case AIR_RESOURCE_TEXTURE:
      case AIR_RESOURCE_IMAGE: {
         bool stored = r->kind == AIR_RESOURCE_IMAGE;
         if (r->index >= RWA_MAX_TEXTURES) {
            say(why, why_size, "%s binds a texture at index %u, past the %u slots this "
                               "library fills", name, r->index, RWA_MAX_TEXTURES);
            return -1;
         }
         if (!member && (r->index >= bindings->texture_count ||
                         !bindings->textures[r->index])) {
            say(why, why_size, "%s %s texture %u and %u texture%s bound", name,
                stored ? "writes" : "reads", r->index, bindings->texture_count,
                bindings->texture_count == 1 ? " was" : "s were");
            return -1;
         }
         const struct rwa_texture *t = member ? mtexture : bindings->textures[r->index];
         /* MTLTextureUsage, honoured rather than noted: Metal refuses to bind a
          * texture to a shader that writes it unless the application asked for
          * ShaderWrite, and a texture allocated without it may not even be laid out so
          * that a store can reach it.
          */
         if (stored && !t->shader_write) {
            say(why, why_size, "%s writes texture %u and that texture was made without "
                               "MTLTextureUsageShaderWrite", name, r->index);
            return -1;
         }
         if (!stored && !t->shader_read) {
            say(why, why_size, "%s samples texture %u and that texture was made without "
                               "MTLTextureUsageShaderRead", name, r->index);
            return -1;
         }
         if (!texture_fits(t, &slots[r->index], name, r->index, why, why_size))
            return -1;
         break;
      }

      case AIR_RESOURCE_SAMPLER:
         if (r->index >= RWA_MAX_TEXTURES) {
            say(why, why_size, "%s binds a sampler at index %u, past the %u slots this "
                               "library fills", name, r->index, RWA_MAX_TEXTURES);
            return -1;
         }
         /* A `constexpr sampler` the shader declares is nothing for the caller to bind
          * -- rwa_compute_info does not count it -- so this library builds it, below.
          */
         if (r->inline_sampler)
            break;
         /* A member's sampler was resolved above, and there is nothing further to check
          * about a sampler state: it is a created object of this device or the encoding
          * was refused.
          */
         if (member)
            break;
         if (r->index >= bindings->sampler_count || !bindings->samplers[r->index]) {
            say(why, why_size, "%s takes sampler %u from the API and %u sampler%s bound",
                name, r->index, bindings->sampler_count,
                bindings->sampler_count == 1 ? " was" : "s were");
            return -1;
         }
         break;

      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;   /* a dispatch refuses one before it reaches here; no draw stage has it */
      }
   }
   return 0;
}

/* What bind_stage bound, so unbind_stage can take it all back once the fence is in. The
 * buffers are not here on purpose: they are left bound and rebound by the next draw or
 * dispatch, because Gallium holds a reference on a bound resource -- it is the sampler
 * states and views, which it does not, that must not outlive the caller's next
 * rwa_sampler_destroy or rwa_texture_destroy.
 */
struct rwa_bound {
   unsigned num_ssbo, num_views, num_images, num_samplers;
};

/*
 * Bind one stage's resources, each as the kind its own instructions ask for, and record
 * what was bound. This is air_run's compute binding with the shader stage lifted out of
 * it, so the dispatch and a draw's fragment stage share it rather than keep two copies
 * that drift: a Metal [[buffer(n)]]/[[texture(n)]]/[[sampler(n)]] index means the same
 * thing in a kernel and in a fragment shader, and only the pipe_shader_type differs.
 *
 * `own_sampler` is the pipeline's cache of the samplers the shader declares for itself,
 * built once and kept; the caller passes the array that belongs to this stage.
 * `compare_sampler` is slot_shapes' answer for the same stage: which sampler slots a
 * shadow texture instruction reads, which is what decides, per slot, which of a
 * sampler's two state objects is bound.
 */
/* (hakios, metal 190) the 1 x 1 half-float 0.5 that a dither table is replaced with */
static struct rwa_texture *nodither_tex;

static struct rwa_texture *
nodither_texture(struct rwa_device *device)
{
   if (nodither_tex == NULL) {
      struct rwa_texture_shape shape = {
         .width = 1, .height = 1, .depth = 1, .pixel_format = 115,
         .usage = RWA_USAGE_SHADER_READ, .type = RWA_TYPE_2D };
      char why[128] = { 0 };
      struct rwa_texture *t = rwa_texture_create(device, &shape, why, sizeof(why));

      if (t != NULL) {
         const uint16_t half[4] = { 0x3800, 0x3800, 0x3800, 0x3800 };
         unsigned org[3] = { 0, 0, 0 }, sz[3] = { 1, 1, 1 };

         if (rwa_texture_write(t, 0, 0, org, sz, half, 8, why, sizeof(why)) != 0) {
            rwa_texture_destroy(t);
            t = NULL;
         }
      }
      nodither_tex = t;
   }
   return nodither_tex;
}

/* (hakios, metal 222) a 1 x 1 BGRA8 grey, for the material's 1127 x 2378 backdrop */
static struct rwa_texture *flatbig_tex;

static struct rwa_texture *
flatbig_texture(struct rwa_device *device)
{
   if (flatbig_tex == NULL) {
      struct rwa_texture_shape shape = {
         .width = 1, .height = 1, .depth = 1, .pixel_format = 80,
         .usage = RWA_USAGE_SHADER_READ, .type = RWA_TYPE_2D };
      char why[128] = { 0 };
      struct rwa_texture *t = rwa_texture_create(device, &shape, why, sizeof(why));

      if (t != NULL) {
         const uint8_t px[4] = { 128, 128, 128, 255 };
         unsigned org[3] = { 0, 0, 0 }, sz[3] = { 1, 1, 1 };

         if (rwa_texture_write(t, 0, 0, org, sz, px, 4, why, sizeof(why)) != 0) {
            rwa_texture_destroy(t);
            t = NULL;
         }
      }
      flatbig_tex = t;
   }
   return flatbig_tex;
}

/* (hakios, metal 221) a 1 x 1 BGRA8 grey, for the 32 x 32 table the material samples */
static struct rwa_texture *flat32_tex;

static struct rwa_texture *
flat32_texture(struct rwa_device *device)
{
   if (flat32_tex == NULL) {
      struct rwa_texture_shape shape = {
         .width = 1, .height = 1, .depth = 1, .pixel_format = 80,
         .usage = RWA_USAGE_SHADER_READ, .type = RWA_TYPE_2D };
      char why[128] = { 0 };
      struct rwa_texture *t = rwa_texture_create(device, &shape, why, sizeof(why));

      if (t != NULL) {
         const uint8_t px[4] = { 128, 128, 128, 128 };
         unsigned org[3] = { 0, 0, 0 }, sz[3] = { 1, 1, 1 };

         if (rwa_texture_write(t, 0, 0, org, sz, px, 4, why, sizeof(why)) != 0) {
            rwa_texture_destroy(t);
            t = NULL;
         }
      }
      flat32_tex = t;
   }
   return flat32_tex;
}

static int
bind_stage(struct rwa_device *device, enum pipe_shader_type stage,
           const struct air_shader_info *info, void **own_sampler,
           const bool *compare_sampler,
           const struct rwa_bindings *bindings, const struct rwa_buffer_bind *table,
           unsigned table_count, const char *name, struct rwa_bound *bound, char *why,
           size_t why_size)
{
   struct pipe_context *pipe = device->pipe;

   /* Each buffer bound as whatever the shader declared the index to be. Metal has one
    * [[buffer(n)]] index space and Gallium has two, so a `constant` parameter is a UBO
    * at n and a `device` one is an SSBO at n, and binding a constant buffer as an SSBO
    * would leave the shader reading an unbound slot.
    */
   struct pipe_shader_buffer sb[PIPE_MAX_SHADER_BUFFERS] = { 0 };
   unsigned num_ssbo = 0, writable = 0;

   /* and each texture as the kind of view its own instructions ask for. A read-only
    * texture stays a texture: Metal's read() on one becomes a txf, a texture fetch, so
    * it needs a sampler view even inside a compute shader, while a written one wants
    * an image view (air_to_nir.c, air_run.c's texture_shapes). BlitKernel_Unorm has
    * one of each, and binding only the image left its fetch reading nothing.
    */
   struct pipe_sampler_view *views[RWA_MAX_TEXTURES] = { 0 };
   struct pipe_image_view images[RWA_MAX_TEXTURES] = { 0 };
   void *samplers[RWA_MAX_TEXTURES] = { 0 };
   unsigned num_views = 0, num_images = 0, num_samplers = 0;

   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      struct rwa_buffer *b = NULL;
      struct rwa_texture *t = NULL;
      struct rwa_sampler *sm = NULL;
      size_t boffset = 0;

      /* A member of an argument buffer comes from the encoder's record; everything
       * below binds it exactly as a direct argument, at the index the frontend gave it.
       * check_bindings has already resolved every member once and refused what could
       * not be -- this cannot fail where that succeeded, and it is asked again rather
       * than carried between the two because a lookup is cheaper than a table that
       * could disagree with itself.
       */
      if (r->argbuf_set != ~0u) {
         if (argbuf_member(r, table, table_count, name, &b, &boffset, &t, &sm, why,
                           why_size) != 0)
            return -1;
      } else {
         switch (r->kind) {
         case AIR_RESOURCE_DEVICE_BUFFER:
         case AIR_RESOURCE_CONSTANT_BUFFER:
            b = bindings->buffers[r->index];
            /* and Metal's own offset on it, which check_bindings has already judged */
            if (direct_buffer_offset(r, bindings, table, table_count, name, &boffset, why,
                                     why_size) != 0)
               return -1;
            break;
         case AIR_RESOURCE_TEXTURE:
         case AIR_RESOURCE_IMAGE:
            t = bindings->textures[r->index];
            break;
         case AIR_RESOURCE_SAMPLER:
            if (!r->inline_sampler)
               sm = bindings->samplers[r->index];
            break;
         default:
            break;
         }
      }

      switch (r->kind) {
      case AIR_RESOURCE_DEVICE_BUFFER:
         if (r->index >= ARRAY_SIZE(sb)) {
            say(why, why_size, "%s binds a buffer at index %u, past the %u Gallium has "
                               "slots for", name, r->index, (unsigned)ARRAY_SIZE(sb));
            return -1;
         }
         sb[r->index].buffer = b->res;
         /* Metal's own `offset:`, for a member of a set and for a buffer argument
          * alike, and an offset this GPU cannot fetch from has already been refused by
          * name (buffer_offset_ok: a `device` buffer may be written, so the upload that
          * serves a `constant` one would lose the writes). The SIZE is what is left of
          * the buffer after the offset, so a shader reading past its own block reads
          * past its binding rather than into the next one.
          */
         sb[r->index].buffer_offset = (unsigned)boffset;
         sb[r->index].buffer_size = b->size - MIN2(b->size, boffset);
         num_ssbo = MAX2(num_ssbo, r->index + 1);
         if (r->write)
            writable |= 1u << r->index;
         break;

      case AIR_RESOURCE_CONSTANT_BUFFER: {
         if (r->index + device->ubo_base >= PIPE_MAX_CONSTANT_BUFFERS) {
            say(why, why_size, "%s binds a constant buffer at index %u, past the %u "
                               "Gallium has slots for", name, r->index,
                (unsigned)PIPE_MAX_CONSTANT_BUFFERS - device->ubo_base);
            return -1;
         }
         size_t left = b->size - MIN2(b->size, boffset);
         /*
          * AN OFFSET THIS GPU CANNOT FETCH FROM, served rather than refused.
          *
          * Metal allows any multiple of 4 and this screen wants more -- 64 on a6xx, 16
          * on softpipe -- and a Gallium driver programs the register with the offset it
          * is given, so passing an unaligned one would read the wrong block of the
          * right buffer. The answer is Gallium's own: a `user_buffer` is a pointer the
          * DRIVER uploads itself, and both back ends do (freedreno's upload_user_buffer
          * through u_upload_data at an alignment of 64, softpipe by wrapping the
          * pointer). The buffer is mapped for its whole life here, so the pointer is
          * simply the mapping plus the offset.
          *
          * What is uploaded is `air.buffer_size` where Apple's metadata carries one,
          * which is all the shader is able to read; the rest of the buffer otherwise.
          * A 48-byte uniform block 1164 bytes into a megabyte of uniforms costs 48
          * bytes a draw, which is what the window server of this port asks for.
          */
         struct pipe_constant_buffer cb = {
            .buffer_offset = (unsigned)boffset,
            .buffer_size = (unsigned)left,
         };
         if (boffset % device->ubo_offset_align == 0) {
            cb.buffer = b->res;
         } else {
            /* (hakios) RWA_UBO_UPLOAD_LOG: this path is a memcpy per draw, and its size is what made the
             * window server slow (2 ms a draw). Capped at 64 KiB, which is panfrost's own descriptor clamp
             * (entries = MIN2(size / 16, 1 << 12)), and reported once a second so the capture that shows the
             * speed also shows what was asked for. */
            /* (hakios) 4 KiB when the module declares nothing: the blocks measured here declare 36 to 56
             * bytes, panfrost's own descriptor clamps at 64 KiB, and every byte of this is a memcpy per
             * draw. A block that needs more must declare air.buffer_size. */
            /* (hakios) the size to copy: what the module declares, or the largest uniform load the shader
             * makes (nir_air.h, ubo_max_bytes), rounded to 16 and clamped by what is left and by panfrost's
             * own 64 KiB descriptor limit. A guess was wrong in both directions before: 4 KiB truncated a
             * block and a layer vanished for a frame, and 64 KiB copied a megabyte's worth per draw. */
            /* (hakios, metal 338) NOT air.buffer_size. metal 337 sized the copy by it
             * where the module declared one and the picture flashed during animations:
             * the declared size has been wrong before (metal 309, same symptom), so the
             * only number trusted here is the largest constant read the translator saw,
             * with a floor (1 KiB) wide enough that a short window cannot cut a draw. */
            size_t need = 0;
            size_t want;
            unsigned the_window = 0, the_shader_max = 0, the_index = 0;

            {
               unsigned window = 0, shader_max = 0, looked = r->index;

               if (info != NULL) {
                  unsigned idx = r->index < ARRAY_SIZE(info->ubo_max) ? r->index : 0;

                  window = info->ubo_max[idx];
                  for (unsigned k = 0; k < ARRAY_SIZE(info->ubo_max); k++)
                     shader_max = MAX2(shader_max, info->ubo_max[k]);
                  /* (hakios) a binding with no window recorded is not a binding the shader never reads: the
                   * index this looks up and the one the translator recorded can disagree (one is Metal's
                   * buffer index, the other the AIR resource index). The shader's largest window is always
                   * enough, so it is the fallback; the log says which path a binding took. */
                  if (window == 0)
                     window = shader_max;
               }
               /* (hakios, metal 337) THE WINDOW IS A BOUND ONLY WHEN EVERY READ IN IT WAS
                * AT A CONSTANT OFFSET. air_to_nir counts the largest offset+size it folded;
                * a read at a uniform index is counted at zero and can land anywhere in the
                * block, so one such read in the shader and the binding keeps the whole
                * 16 KiB copy. This is what 309 got wrong: it copied a shrunk window that
                * a runtime index then read past. */
               /* (hakios, metal 338) A MEMBER OF AN ARGUMENT BUFFER KEEPS THE WHOLE COPY:
                * its Metal index is one this frontend allocated and the translator's
                * table can name a different binding under that number, so the window
                * found there is another buffer's. And the floor of 1024 keeps a window
                * that is right but short from cutting the next field the shader reads
                * through a pointer this analysis did not follow. */
               if (need == 0 && window != 0 && r->argbuf_set == ~0u &&
                   !(info != NULL && info->ubo_dynamic != 0))
                  need = MAX2((size_t) 512, ((size_t) window + 15) & ~(size_t) 15);

               the_window = window;
               the_shader_max = shader_max;
               the_index = looked;
            }
            /* (hakios, metal 309) THE COPY IS THE BLOCK, NOT 64 KiB.
             *
             * 308 bound the shader's own buffer directly by asking panfrost for a four-byte UBO
             * offset: it was the first build that did not crawl, and it tore during animations,
             * because a frame encodes many draws over the same uniform buffer and the GPU runs
             * them later -- every draw then read the last contents written, not its own. So the
             * copy stays (one per draw), and what 308 proved is that its SIZE is the cost.
             *
             * `need` is air.buffer_size when the module carries it, else the largest uniform
             * load the fragment stage makes (nir_air.h, ubo_max), rounded to 16. That is the
             * block the shader can read, and it is tens of bytes where 64 KiB was copied. When
             * neither answer exists the old 64 KiB is kept: a guessed window is what made metal
             * 128 flash, so no window is better than a wrong one.
             */
            /* (hakios, metal 310) BACK TO THE WHOLE BLOCK. 309 copied `need` and tore
             * during animations: the window a shader declares is not a bound on a uniform
             * array indexed at run time. The copy is the price of correctness, and metal 310
             * makes it cheap where it happens -- the pool's slabs are cached memory and the
             * upload flushes exactly what it wrote (pan_pool.h). */
            (void) need;
            /* (hakios, metal 321) SIXTEEN KIBIBYTES, not 64: the copy is the fragment
             * state's 300-800 us a draw (bn draw, metal 320), and everything the window
             * server's fragment shaders read so far fits in this. The module's declared
             * size was wrong once (metal 309 flashed), so this is a flat floor rather
             * than a guess from the metadata: if a shader needs more it reads the wrong
             * words, and the build is reverted. 64 KiB is panfrost's descriptor clamp,
             * not what any of these shaders use.
             */
            /* (hakios, metal 337) THE COPY IS THE BLOCK THE SHADER DECLARED, NOT 16 KiB.
             * `need` is air.buffer_size, or the largest constant uniform read, rounded to
             * 16 -- and zero when neither bounds the shader, which keeps the old 16 KiB.
             * metal 310 reverted 309's attempt because 309 shrank the window past a
             * runtime index; metal 337 refuses to shrink that case (ubo_dynamic). */
            want = MIN2(left, need != 0 ? need : (size_t) 16384);

            if (RWA_ENV("RWA_TIME")) {
               static size_t biggest;
               static unsigned long uploads;
               static time_t last;

               if (want > biggest)
                  biggest = want;
               uploads++;
               {
                  time_t now = time(NULL);

                  if (now != last) {
                     if (last != 0)
                        fprintf(stderr, "air ubo upload: %lu uploads, largest %zu bytes, align %u, "
                                "offset %zu, left %zu, declared %zu, index %u window %u max %u\n",
                                uploads, biggest, (unsigned) device->ubo_offset_align,
                                (size_t) boffset, left, (size_t) r->size, the_index, the_window,
                                the_shader_max);
                     last = now;
                     uploads = 0;
                     biggest = 0;
                  }
               }
            }

            cb.user_buffer = (const char *)b->map + boffset;
            cb.buffer_offset = 0;
            cb.buffer_size = (unsigned)want;
         }
         {
            const unsigned slot = r->index + device->ubo_base;

            if (slot >= PIPE_MAX_CONSTANT_BUFFERS) {
               say(why, why_size, "%s binds a constant buffer at slot %u, past the %u ",
                   name, slot, (unsigned) PIPE_MAX_CONSTANT_BUFFERS);
               return -1;
            }
            if (!device->bound.const_buf[stage].valid[slot] ||
                device->bound.const_buf[stage].cb[slot].buffer != cb.buffer ||
                device->bound.const_buf[stage].cb[slot].buffer_offset != cb.buffer_offset ||
                device->bound.const_buf[stage].cb[slot].buffer_size != cb.buffer_size ||
                device->bound.const_buf[stage].cb[slot].user_buffer != cb.user_buffer) {
               pipe->set_constant_buffer(pipe, stage, slot, false, &cb);
               device->bound.const_buf[stage].valid[slot] = true;
               device->bound.const_buf[stage].cb[slot] = cb;
            }
         }
         break;
      }

      case AIR_RESOURCE_TEXTURE:
         /* (hakios, metal 190) A DRILL: CoreAnimation's dither table as a constant.
          *
          * The rims are a white plate seen through a mask whose edge is smooth (metal
          * 189's maskstat: ~16k pixels between 0 and 255), so the dashes are added while
          * compositing; the only texture in that path able to add a 1 px pattern is CA's
          * 256 x 1 noise table (MTLPixelFormatRGBA16Float, sampled by the pipeline whose
          * label carries hfn). With mtl_nodither=1 such a texture is replaced by a 1 x 1
          * half-float 0.5, the value a dither is centred on.
          */
         if (RWA_ENV("RWA_NODITHER") && t != NULL && t->shape.width == 256 &&
             t->shape.height == 1 && t->shape.pixel_format == 115) {
            struct rwa_texture *flat = nodither_texture(device);

            if (flat != NULL)
               t = flat;
         }
         if (RWA_ENV("RWA_FLATBIG") && t != NULL &&
             t->shape.width == 1127 && t->shape.height == 2378 &&
             t->shape.pixel_format == 80) {
            struct rwa_texture *flat = flatbig_texture(device);

            if (flat != NULL)
               t = flat;
         }
         if (RWA_ENV("RWA_NODITHER32") && t != NULL &&
             t->shape.width == 32 && t->shape.height == 32 &&
             t->shape.pixel_format == 80) {
            struct rwa_texture *flat = flat32_texture(device);

            if (flat != NULL)
               t = flat;
         }
         /* The view is made once and kept with the texture: a device has one context,
          * so a view of this texture is a view for every pipeline that will sample it.
          */
         if (!t->view) {
            struct pipe_sampler_view tmpl = { 0 };
            u_sampler_view_default_template(&tmpl, t->res, t->res->format);
            t->view = pipe->create_sampler_view(pipe, t->res, &tmpl);
            if (!t->view) {
               say(why, why_size, "%s would not make a sampler view of the %s bound at "
                                  "texture %u", rwa_device_name(device), t->format_name,
                   r->index);
               return -1;
            }
         }
         views[r->index] = t->view;
         num_views = MAX2(num_views, r->index + 1);
         break;

      case AIR_RESOURCE_IMAGE:
         images[r->index] = (struct pipe_image_view){
            .resource = t->res,
            .format = t->res->format,
            /* what the shader does with it, from the metadata rather than assumed: a
             * read-write image told it is write-only reads zeros on some drivers.
             */
            .access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                      (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0),
            .shader_access = (r->read ? PIPE_IMAGE_ACCESS_READ : 0) |
                             (r->write ? PIPE_IMAGE_ACCESS_WRITE : 0),
            .u.tex.level = 0,
            .u.tex.first_layer = 0,
            .u.tex.last_layer = (t->shape.type == RWA_TYPE_3D ? t->res->depth0
                                                              : t->layers) - 1,
         };
         num_images = MAX2(num_images, r->index + 1);
         break;

      case AIR_RESOURCE_SAMPLER:
         if (r->inline_sampler) {
            /* The shader's own word, built once and kept with the pipeline. It goes
             * through Metal's vocabulary on the way (sampler_state_from_air), which is
             * what makes this sampler and one a driver creates from
             * MTLSamplerDescriptor the same object -- the argument of docs/air.md 3.3
             * and of air_metal.h.
             */
            bool compares = compare_sampler && compare_sampler[r->index];
            if (!own_sampler[r->index]) {
               struct rwa_sampler_state as_metal;
               struct pipe_sampler_state st;
               if (!sampler_state_from_air(&r->sampler, r->index, &as_metal, why, why_size) ||
                   !sampler_state_from_metal(&as_metal, &st, why, why_size))
                  return -1;
               /* One state object and not two, unlike an API sampler: this word
                * belongs to this shader, so whether a shadow instruction reads it is
                * already known and the other object would never be bound.
                */
               if (compares) {
                  /* `none` is the one value of the word that has no
                   * MTLCompareFunction, and it reached as_metal as Never --
                   * MTLSamplerDescriptor's default, which is right for the plain
                   * sample that is all either can do. A comparison is where they part
                   * company: AGX keeps its NONE and its NEVER apart, and what it does
                   * differently is not readable from here, so a shadow instruction
                   * through such a sampler is refused rather than compared with a
                   * function Apple spells differently (sampler_state_from_air).
                   */
                  if (r->sampler.compare_func == 0) {
                     say(why, why_size, "%s samples sampler %u with a comparison and its "
                                        "own word says compare_func::none, which is not "
                                        "one of MTLCompareFunction's eight: a sampler "
                                        "that was not made to compare", name, r->index);
                     return -1;
                  }
                  st.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE;
               }
               own_sampler[r->index] = pipe->create_sampler_state(pipe, &st);
               if (!own_sampler[r->index]) {
                  say(why, why_size, "%s would not make the sampler %s declares at index %u",
                      rwa_device_name(device), name, r->index);
                  return -1;
               }
            }
            samplers[r->index] = own_sampler[r->index];
         } else {
            /* Metal's sampler, and the instruction's choice of which of its two state
             * objects: struct rwa_sampler.
             */
            samplers[r->index] = (compare_sampler && compare_sampler[r->index])
                                    ? sm->cso_compare : sm->cso;
         }
         num_samplers = MAX2(num_samplers, r->index + 1);
         break;

      case AIR_RESOURCE_THREADGROUP_BUFFER:
         break;
      }
   }

   /* A sampler in every slot a sampler view went into, whether a sampler was declared
    * for it or not: see default_sampler() -- softpipe dereferences the state of every
    * unit the shader touches, so a slot left empty is a crash rather than a default.
    */
   for (unsigned i = 0; i < num_views; i++) {
      if (!views[i] || samplers[i])
         continue;
      samplers[i] = default_sampler(device);
      if (!samplers[i]) {
         say(why, why_size, "%s would not make a sampler at all", rwa_device_name(device));
         return -1;
      }
      num_samplers = MAX2(num_samplers, i + 1);
   }

   if (num_ssbo)
      pipe->set_shader_buffers(pipe, stage, 0, num_ssbo, sb, writable);
   if (num_images)
      pipe->set_shader_images(pipe, stage, 0, num_images, 0, images);

   /* (gl1118) The sampler views and sampler states are cached per stage: consecutive draws
    * share most of them and Panfrost re-emits its texture/sampler descriptors whenever the
    * setters are called, even with identical pointers. Trailing stale slots are unbound.
    */
   {
      unsigned oldv = device->bound.stage[stage].num_views;
      unsigned maxv = MAX2(oldv, num_views);
      bool samev = true;

      for (unsigned i = 0; i < maxv; i++) {
         struct pipe_sampler_view *a = i < oldv ? device->bound.stage[stage].views[i] : NULL;
         struct pipe_sampler_view *b = i < num_views ? views[i] : NULL;

         if (a != b) {
            samev = false;
            break;
         }
      }
      if (!samev) {
         unsigned trailing = oldv > num_views ? oldv - num_views : 0;

         pipe->set_sampler_views(pipe, stage, 0, num_views, trailing, false,
                                 num_views ? views : NULL);
         memset(device->bound.stage[stage].views, 0,
                sizeof(device->bound.stage[stage].views));
         for (unsigned i = 0; i < num_views; i++)
            device->bound.stage[stage].views[i] = views[i];
         device->bound.stage[stage].num_views = num_views;
      }
   }
   {
      unsigned olds = device->bound.stage[stage].num_samplers;
      unsigned maxs = MAX2(olds, num_samplers);
      bool sames = true;

      for (unsigned i = 0; i < maxs; i++) {
         void *a = i < olds ? device->bound.stage[stage].samplers[i] : NULL;
         void *b = i < num_samplers ? samplers[i] : NULL;

         if (a != b) {
            sames = false;
            break;
         }
      }
      if (!sames) {
         void *all[RWA_MAX_TEXTURES] = { 0 };

         for (unsigned i = 0; i < num_samplers; i++)
            all[i] = samplers[i];
         pipe->bind_sampler_states(pipe, stage, 0, maxs, all);
         memset(device->bound.stage[stage].samplers, 0,
                sizeof(device->bound.stage[stage].samplers));
         for (unsigned i = 0; i < num_samplers; i++)
            device->bound.stage[stage].samplers[i] = samplers[i];
         device->bound.stage[stage].num_samplers = num_samplers;
      }
   }

   bound->num_ssbo = num_ssbo;
   bound->num_views = num_views;
   bound->num_images = num_images;
   bound->num_samplers = num_samplers;
   return 0;
}

/* Take back the views, images and samplers once the fence is in (compute dispatch; a render
 * draw now keeps its views/samplers cached between draws and only clears images here).
 * The cache forget helpers release the context's pointers before any destroy frees them.
 */
static void
unbind_stage(struct rwa_device *device, enum pipe_shader_type stage,
             const struct rwa_bound *bound)
{
   if (bound->num_views)
      rwa_forget_stage_views(device, stage);
   if (bound->num_images)
      device->pipe->set_shader_images(device->pipe, stage, 0, 0, bound->num_images, NULL);
   if (bound->num_samplers)
      rwa_forget_stage_samplers(device, stage);
}

int
rwa_dispatch(struct rwa_compute *compute, const struct rwa_bindings *bindings,
             const unsigned groups[3], const unsigned group_size[3],
             char *why, size_t why_size)
{
   RWA_LOCK(compute->device);
   /* No argument buffers, which is what every caller written before they existed means.
    * A kernel that declares one is refused by argbuf_member, naming the Metal buffer
    * index it wanted a set at and that nothing was given.
    */
   return rwa_dispatch_buffers(compute, bindings, NULL, 0, groups, group_size, why,
                               why_size);
}

int
rwa_dispatch_buffers(struct rwa_compute *compute, const struct rwa_bindings *bindings,
                     const struct rwa_buffer_bind *table, unsigned table_count,
                     const unsigned groups[3], const unsigned group_size[3],
                     char *why, size_t why_size)
{
   RWA_LOCK(compute->device);
   struct rwa_device *device = compute->device;
   struct pipe_context *pipe = device->pipe;
   const char *name = compute->info.entry_point ? compute->info.entry_point : "the shader";

   /* A caller with nothing to bind may say so with NULL rather than with a zeroed
    * struct. A shader that declares anything is then refused by the counts below,
    * which is the same answer in the same words.
    */
   static const struct rwa_bindings nothing = { 0 };
   if (!bindings)
      bindings = &nothing;

   for (unsigned i = 0; i < 3; i++) {
      if (groups[i] == 0 || group_size[i] == 0) {
         /* Zero threads is the trap air_run walked into from the other side: a grid
          * that runs nothing leaves every buffer exactly as it was, which reads like a
          * kernel that computed nothing rather than like a dispatch that never ran.
          */
         say(why, why_size, "a grid of %ux%ux%u threadgroups of %ux%ux%u threads has no "
                            "threads in it, so it would leave every buffer as it is",
             groups[0], groups[1], groups[2],
             group_size[0], group_size[1], group_size[2]);
         return -1;
      }
   }

   unsigned threads = group_size[0] * group_size[1] * group_size[2];
   if (compute->caps.max_threads_per_group &&
       threads > compute->caps.max_threads_per_group) {
      say(why, why_size, "%ux%ux%u is %u threads in one threadgroup and this GPU takes "
                         "at most %u", group_size[0], group_size[1], group_size[2],
          threads, compute->caps.max_threads_per_group);
      return -1;
   }

   if (compute->dynamic_threadgroup) {
      say(why, why_size, "%s takes a threadgroup buffer whose size only the dispatch can "
                         "give (Metal's -setThreadgroupMemoryLength:atIndex:), and this "
                         "call has no argument for it", name);
      return -1;
   }

   /* Everything the kernel declares has to be bound, of the right kind and big enough.
    * The same check, in the same words, guards a draw's stages -- check_bindings.
    */
   if (check_bindings(&compute->info, compute->slots, bindings, table, table_count,
                      name, why, why_size) != 0)
      return -1;

   void *cso = compute_state_for(compute, group_size, why, why_size);
   if (!cso)
      return -1;
   pipe->bind_compute_state(pipe, cso);

   /* The binding is bind_stage's, shared with the fragment stage of a draw. On a
    * failure mid-bind nothing has been set yet (the set_* calls are at its end), so
    * there is nothing to take back; the compute state stays bound and is replaced by
    * the next dispatch or dropped at delete, as before.
    */
   struct rwa_bound bound = { 0 };
   if (bind_stage(device, PIPE_SHADER_COMPUTE, &compute->info, compute->own_sampler,
                  compute->compare_sampler,
                  bindings, table, table_count, name, &bound, why, why_size) != 0)
      return -1;

   struct pipe_grid_info grid = {
      .work_dim = 3,
      .block = { group_size[0], group_size[1], group_size[2] },
      .grid = { groups[0], groups[1], groups[2] },
   };
   pipe->launch_grid(pipe, &grid);

   /* Waited for here, and not left to rwa_finish, because this is the call that can
    * say which dispatch did not come back -- and because the buffers are mapped the
    * whole time, so a caller that read them before the fence would read what it wrote
    * and call it a result. rwa_finish is for a caller that wants to wait again, or to
    * wait for work dispatched through another pipeline of the same device.
    */
   int rc = finish_or_say_why(device, true, "dispatch", why, why_size);
   unbind_stage(device, PIPE_SHADER_COMPUTE, &bound);
   return rc;
}

int
rwa_finish(struct rwa_device *device, char *why, size_t why_size)
{
   RWA_LOCK(device);
   if (device->pending_fence != NULL)
      device->screen->fence_reference(device->screen, &device->pending_fence, NULL);
   return finish_or_say_why(device, false, "work", why, why_size);
}

int
rwa_submit(struct rwa_device *device, char *why, size_t why_size)
{
   struct pipe_fence_handle *fence = NULL;

   RWA_LOCK(device);
   device->pipe->flush(device->pipe, &fence, 0);
   if (device->pending_fence != NULL)
      device->screen->fence_reference(device->screen, &device->pending_fence, NULL);
   device->pending_fence = fence;
   rwa_trace("submit: fence %p", (void *) fence);
   (void) why;
   (void) why_size;
   return 0;
}

int
rwa_fence_wait(struct rwa_device *device, char *why, size_t why_size)
{
   struct pipe_fence_handle *fence;
   bool done;

   if (device == NULL)
      return 0;
   /* Take the fence under the device lock, but do not hold the lock while waiting: the
    * next frame's draws run on another thread meanwhile. No submit can replace the fence
    * before this wait returns: the caller keeps one frame in flight. */
   pthread_mutex_lock(&device->lock);
   fence = device->pending_fence;
   device->pending_fence = NULL;
   pthread_mutex_unlock(&device->lock);
   if (fence == NULL)
      return 0;
   rwa_trace("fence_wait: fence %p", (void *) fence);
   done = device->screen->fence_finish(device->screen, NULL, fence,
                                       RWA_FENCE_TIMEOUT_NS);
   device->screen->fence_reference(device->screen, &fence, NULL);
   if (!done) {
      say(why, why_size, "the GPU did not finish the submitted work within two "
                         "seconds; a timeout wedges this GPU for the rest of the boot");
      return -1;
   }
   return 0;
}

/*
 * ---------------------------------------------------------------------------------------
 * Drawing.
 *
 * air_run draws every fragment shader of the corpus and 255 of them have been compared
 * pixel by pixel (docs/air.md): a quad vertex shader built by hand in NIR plus the real
 * fragment shader, a framebuffer of plain textures, clear, draw_vbo of a TRIANGLE_STRIP
 * of four, and the pixel read back. This is that path as the three contract calls, and
 * the code and its WHY comments are lifted from air_run.c because each is a mistake
 * someone already made.
 *
 * Where it differs from a dispatch is only the stage: a draw binds the fragment shader's
 * resources with the very same bind_stage the dispatch uses, and when a vertex module is
 * supplied binds its resources too. The reconnaissance that fixed the contract's shape
 * is docs/metal.md 10.18 -- nothing in Apple's Metal reads MTLRenderPassDescriptor, the
 * render target is a plain texture, and the render path adds no kernel ABI over compute.
 */

/* A full-screen quad covering the whole attachment, in clip space. A TRIANGLE_STRIP of
 * these four is what air_run draws and what rwa_render_draw expects when the library
 * supplied the vertex stage.
 */
static const float rwa_quad_verts[] = {
   -1, -1, 0, 1,   1, -1, 0, 1,   -1, 1, 0, 1,   1, 1, 0, 1,
};

/* The texel the generated vertex stage puts under every fragment, as air_run does
 * (TEX_SIZE/TEX_X/TEX_Y there). It matters only to a fragment shader that samples a
 * texture: there is no real vertex stage to interpolate a coordinate, so one constant
 * coordinate is handed to every fragment, and a shader reading a texture reads the same
 * texel at every pixel. The value is air_run's exactly, so a pixel drawn here and one
 * drawn there are the same measurement; a driver that wants interpolated coordinates
 * across real geometry needs a real vertex shader, which is the vertex_bitcode path.
 */
#define RWA_TEX_SIZE 4
#define RWA_TEX_X 1
#define RWA_TEX_Y 1

/* A vertex shader for the quad: it takes the position as attribute 0 and passes it
 * through. Written here rather than translated, because what is under test is the
 * fragment shader; when a .metallib has a vertex shader of its own that is the
 * vertex_bitcode path and nothing is generated. This is air_run.c's quad_vertex_shader.
 */
static nir_shader *
quad_vertex_shader(const struct nir_shader_compiler_options *options, unsigned num_varyings)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, options, "quad");
   nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in,
                                          glsl_vec4_type(), "pos_in");
   in->data.location = VERT_ATTRIB_GENERIC0;
   in->data.driver_location = 0;
   nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out,
                                           glsl_vec4_type(), "pos_out");
   out->data.location = VARYING_SLOT_POS;
   out->data.driver_location = 0;
   nir_store_var(&b, out, nir_load_var(&b, in), 0xf);

   /* One constant coordinate per varying the fragment shader reads: the centre of texel
    * (TEX_X, TEX_Y), so every fragment samples the same texel and the expected value is
    * a single known one.
    */
   float c = (RWA_TEX_X + 0.5f) / RWA_TEX_SIZE;
   float d = (RWA_TEX_Y + 0.5f) / RWA_TEX_SIZE;
   for (unsigned i = 0; i < num_varyings; i++) {
      nir_variable *v = nir_variable_create(b.shader, nir_var_shader_out,
                                            glsl_vec4_type(), "varying");
      v->data.location = VARYING_SLOT_VAR0 + i;
      v->data.driver_location = 1 + i;
      v->data.interpolation = INTERP_MODE_SMOOTH;
      nir_store_var(&b, v, nir_imm_vec4(&b, c, d, c, 1.0f), 0xf);
   }
   b.shader->num_inputs = 1;
   b.shader->num_outputs = 1 + num_varyings;
   return b.shader;
}

/* (hakios, metal drill) opaque magenta, for RWA_SOLID=1 */
static nir_shader *
solid_fragment_shader(const struct nir_shader_compiler_options *options, float r, float g, float b)
{
   nir_builder nb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "solid");

   nir_variable *out = nir_variable_create(nb.shader, nir_var_shader_out, glsl_vec4_type(), "color0");
   out->data.location = FRAG_RESULT_DATA0;
   out->data.driver_location = 0;
   nir_store_var(&nb, out, nir_imm_vec4(&nb, r, g, b, 1.0f), 0xf);
   nb.shader->num_outputs = 1;
   return nb.shader;
}

/*
 * (hakios, metal 231) The first varying, as a colour. RWA_UVDEBUG replaces a fragment
 * stage with this and the panel shows u in red and v in green, so an interpolated
 * coordinate that is sheared (u depends on y) is visible as bands instead of guessed at
 * from a one-pixel rim.
 */
/*
 * (hakios, metal 260) The same vertex colour with its alpha forced to one, RGB kept.
 * metal 259 replaced the vibrancy material's whole fragment with one colour: the rim
 * went and so did the rounded corners, so both live in what the vertex stage hands the
 * fragment. The corners can only be alpha (a mesh that fades at its border), and the
 * question this asks is whether the rim is the same alpha or the colour beside it: a rim
 * that survives now is in RGB and the corners are not.
 *
 * The only varying fixed_frag_lph_cph declares is its colour (`cph.ll`: one
 * air.fragment_input, generated(5colorDv4_Dh)), and the frontend hands out slots in the
 * order the inputs appear, so it is VARYING_SLOT_VAR0.
 */
/*
 * (hakios, metal 280) fwidth of the first varying, as grey -- the diagnostic that says which
 * half of the rim is wrong.
 *
 * The vibrancy fragment's rim is saturate((1 - d) / fwidth(d) + 0.5) where d is built from
 * the interpolated texcoord. A constant fwidth removes the rim, but a constant cannot say
 * WHY: either ddx/ddy are wrong on this GPU (panfrost's quad derivatives), or d itself is
 * discontinuous across the 48-vertex mesh and the derivative is faithfully reporting that.
 * This draws fwidth(texcoord.x): a smooth field means the derivative is sound and the mesh
 * is the problem, bands or blocks along triangle seams mean the derivative is the defect.
 */
static nir_shader *
fwidth_debug_shader(const struct nir_shader_compiler_options *options)
{
   nir_builder nb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "fwidthdebug");
   nir_variable *in = nir_variable_create(nb.shader, nir_var_shader_in, glsl_vec2_type(), "vtex");
   nir_variable *out = nir_variable_create(nb.shader, nir_var_shader_out, glsl_vec4_type(), "color0");
   nir_def *c, *u, *d;

   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   out->data.location = FRAG_RESULT_DATA0;
   out->data.driver_location = 0;

   c = nir_load_var(&nb, in);
   u = nir_channel(&nb, c, 0);
   d = nir_fadd(&nb, nir_fabs(&nb, nir_ddx(&nb, u)),
                nir_fabs(&nb, nir_ddy(&nb, u)));
   nir_store_var(&nb, out, nir_vec4(&nb, d, d, d, nir_imm_float(&nb, 1.0f)), 0xf);
   nb.shader->num_inputs = 1;
   nb.shader->num_outputs = 1;
   return nb.shader;
}

static nir_shader *
opaque_color_fragment_shader(const struct nir_shader_compiler_options *options)
{
   nir_builder nb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "opaque");
   nir_variable *in = nir_variable_create(nb.shader, nir_var_shader_in, glsl_vec4_type(), "vcolor");
   nir_variable *out = nir_variable_create(nb.shader, nir_var_shader_out, glsl_vec4_type(), "color0");
   nir_def *c;

   in->data.location = VARYING_SLOT_VAR0;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   out->data.location = FRAG_RESULT_DATA0;
   out->data.driver_location = 0;

   c = nir_load_var(&nb, in);
   nir_store_var(&nb, out,
                 nir_vec4(&nb, nir_channel(&nb, c, 0), nir_channel(&nb, c, 1),
                          nir_channel(&nb, c, 2), nir_imm_float(&nb, 1.0f)),
                 0xf);
   nb.shader->num_inputs = 1;
   nb.shader->num_outputs = 1;
   return nb.shader;
}

static nir_shader *
uv_fragment_shader(const struct nir_shader_compiler_options *options)
{
   nir_builder nb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, options, "uvdebug");

   nir_variable *in = nir_variable_create(nb.shader, nir_var_shader_in, glsl_vec2_type(), "v6");
   nir_variable *out = nir_variable_create(nb.shader, nir_var_shader_out, glsl_vec4_type(), "color0");
   nir_def *uv;

   in->data.location = VARYING_SLOT_VAR6;
   in->data.interpolation = INTERP_MODE_SMOOTH;
   out->data.location = FRAG_RESULT_DATA0;
   out->data.driver_location = 0;

   /* (hakios, metal 248) VAR6, which fixed_frag_lph_cpf uses as the sampling
    * coordinate (%202 = %7 in its AIR). Red is its x, green its y: a shear in the
    * interpolation shows as a diagonal band that moves when the page scrolls. */
   uv = nir_load_var(&nb, in);

   nir_store_var(&nb, out,
                 nir_vec4(&nb, nir_channel(&nb, uv, 0), nir_channel(&nb, uv, 1),
                          nir_imm_float(&nb, 0.0f), nir_imm_float(&nb, 1.0f)),
                 0xf);
   nb.shader->num_inputs = 1;
   nb.shader->num_outputs = 1;
   return nb.shader;
}

/* MTLPrimitiveType in Gallium's terms. The names are Metal's own enumeration. */
static bool
mesa_prim_from_metal(unsigned p, enum mesa_prim *out, char *why, size_t why_size)
{
   switch (p) {
   case 0: *out = MESA_PRIM_POINTS;         return true;
   /* (hakios, metal 183) Metal's Line, back to GL's lines. metal 177 drew it as a strip
    * on the theory that CoreAnimation hands over a polyline; the rims did not change and
    * desktop widgets lost their rounded corners (a strip joins segments that were meant to
    * be separate), so the reading was wrong. The dashes are not this: metal 182's probe
    * shows the rim is a white A2Xhf plate showing through a quantised mask edge.
    */
   case 1: *out = MESA_PRIM_LINES;          return true;
   case 2: *out = MESA_PRIM_LINE_STRIP;     return true;
   case 3: *out = MESA_PRIM_TRIANGLES;      return true;
   case 4: *out = MESA_PRIM_TRIANGLE_STRIP; return true;
   default:
      say(why, why_size, "primitive type %u is not one of MTLPrimitiveType's five", p);
      return false;
   }
}

/*
 * MTLIndexType in bytes. Metal has exactly two values, UInt16 = 0 and UInt32 = 1
 * (MTLStageInputOutputDescriptor.h), and there is no third: an eight-bit index type
 * exists on both of these back ends (`pc_di_index_size` has INDEX_SIZE_8_BIT, and the
 * draw module switches on eltSize 1) and in Metal it does not, so a value this does not
 * know is refused by name rather than guessed into a size. The number is in the refusal
 * because that is the one thing a caller whose struct layout does not match this
 * library's will show here (see rwa_draw's own comment).
 */
static bool
index_size_from_metal(unsigned type, unsigned *out, char *why, size_t why_size)
{
   switch (type) {
   case 0: *out = 2; return true;   /* MTLIndexTypeUInt16 */
   case 1: *out = 4; return true;   /* MTLIndexTypeUInt32 */
   default:
      say(why, why_size, "index type %u is neither of MTLIndexType's two values "
                         "(MTLIndexTypeUInt16 = 0, MTLIndexTypeUInt32 = 1)", type);
      return false;
   }
}

/* The name of an index type, for the sentences below. */
static const char *
index_type_name(unsigned type)
{
   return type == 0 ? "MTLIndexTypeUInt16" : "MTLIndexTypeUInt32";
}

/*
 * The smallest and largest index the draw will read, which has to be walked rather than
 * assumed, and this is the only reader of the index buffer on the processor.
 *
 * Mesa does the same walk in the same place and with the same convention
 * (u_vbuf_get_minmax_index: `count` elements from offset start * index_size, and the
 * values are the raw indices with no index_bias added), so these numbers mean what a
 * Gallium driver's min_index/max_index mean. Gallium's own helper for an indexed draw,
 * util_draw_elements, instead leaves index_bounds_valid false with max_index 0xffffffff,
 * which is legal and is what the draw module falls back to (draw_pt.c: min 0, max ~0);
 * walking is still worth the pass, for two reasons that have nothing to do with speed:
 * the generated vertex stage has a vertex buffer of exactly four elements and an index
 * past it must be refused rather than clamped, and the bounds let a driver's fetch stay
 * inside what it was told.
 *
 * The cost is honest and it is O(count) on the processor at every draw: an application
 * drawing a hundred thousand indices pays for a hundred thousand loads here. Mesa pays
 * the same cost in u_vbuf and caches it per buffer; nothing is cached here yet, and the
 * draw already waits for the GPU on this thread (rwa_render_draw's fence), which is the
 * larger of the two by far.
 */
static void
index_range(const uint8_t *indices, unsigned count, unsigned index_size, unsigned *min_out,
            unsigned *max_out)
{
   unsigned min = UINT32_MAX, max = 0;
   uint8_t buf[4096];
   unsigned chunk = sizeof(buf) / index_size;
   unsigned done = 0;

   if (chunk == 0)
      chunk = 1;
   /* (gl1122) The buffer is usually Write-Combined (gMaliCached=0): copy a chunk
    * to cached stack memory with memcpy before scanning, instead of doing small
    * 16/32-bit loads straight from WC memory.
    */
   while (done < count) {
      unsigned n = MIN2(count - done, chunk);

      memcpy(buf, indices + (size_t) done * index_size, (size_t) n * index_size);
      for (unsigned i = 0; i < n; i++) {
         unsigned v;
         if (index_size == 2) {
            uint16_t u;
            memcpy(&u, buf + (size_t) i * 2, sizeof(u));
            v = u;
         } else {
            uint32_t u;
            memcpy(&u, buf + (size_t) i * 4, sizeof(u));
            v = u;
         }
         if (v < min)
            min = v;
         if (v > max)
            max = v;
      }
      done += n;
   }
   *min_out = min;
   *max_out = max;
}

/* What a stage expects to be bound, counted the way Metal counts it: by the highest
 * index plus one, because the indices are the binding numbers. This is rwa_compute_create's
 * own counting, pointed at a stage's resources, and it fills in the texture slots the
 * same way (sampled vs stored, read, write) so texture_fits has something to check a
 * bound texture against.
 */
static void
count_resources(const struct air_shader_info *info, struct rwa_slot slots[RWA_MAX_TEXTURES],
                unsigned *buffers, unsigned *textures, unsigned *samplers)
{
   for (unsigned i = 0; i < info->num_resources; i++) {
      const struct air_resource *r = &info->resources[i];
      switch (r->kind) {
      case AIR_RESOURCE_CONSTANT_BUFFER:
      case AIR_RESOURCE_DEVICE_BUFFER:
         *buffers = MAX2(*buffers, r->index + 1);
         break;
      case AIR_RESOURCE_TEXTURE:
         *textures = MAX2(*textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            slots[r->index].sampled = true;
            slots[r->index].read |= r->read;
            slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &slots[r->index]);
         }
         break;
      case AIR_RESOURCE_IMAGE:
         *textures = MAX2(*textures, r->index + 1);
         if (r->index < RWA_MAX_TEXTURES) {
            slots[r->index].stored = true;
            slots[r->index].read |= r->read;
            slots[r->index].write |= r->write;
            declare_slot_element(r->type_name, &slots[r->index]);
         }
         break;
      case AIR_RESOURCE_SAMPLER:
         if (!r->inline_sampler)
            *samplers = MAX2(*samplers, r->index + 1);
         break;
      case AIR_RESOURCE_THREADGROUP_BUFFER:
         /* Metal has no threadgroup memory in a fragment or vertex stage; nothing to
          * count. A dispatch is where one is met, and refused there.
          */
         break;
      }
   }
}

/*
 * What textures a module declares (air_metal.h). Here rather than beside the texture
 * calls because it is count_resources and slot_shapes that answer it, and those are the
 * two halves a pipeline fills its own slots with: the same metadata and the same
 * instructions, read once more for a caller that has to bind before it has a pipeline.
 *
 * It takes a device and not just the bitcode on purpose. air_to_nir is handed
 * device->nir_options, exactly as rwa_compute_create and rwa_render_create hand it, so
 * the shader this reads is the shader that pipeline will hold. A query that translated
 * with options of its own would be a second translation with a second answer, and the
 * point of this call is that there is only one.
 *
 * It is NOT asked of a pipeline, which would avoid the second translation altogether and
 * was the first shape tried. A pipeline cannot answer for a module that gets none -- an
 * air.visible library function, or a fragment shader handed to the compute path -- and a
 * third of the corpus is air.visible, so the host-side table of what every function
 * declares would have holes exactly where a reader would most want a row. The cost of
 * the extra translation is one shader per query, which is nothing beside a draw.
 */
int
rwa_module_textures(struct rwa_device *device, const void *bitcode, size_t size,
                    const char *entry, struct rwa_texture_decl *out, unsigned max,
                    unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!device) {
      say(why, why_size, "no device to read a module with");
      return -1;
   }
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   if (!out && max) {
      say(why, why_size, "nowhere to put %u texture declarations", max);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      say(why, why_size, "out of memory reading a module");
      return -1;
   }

   /* Function constants taken as zero, which is rwa_compute_create's reason verbatim:
    * there is nothing to take them from, and the translator refuses what it cannot fold.
    */
   struct air_constant_value *constants;
   unsigned num_constants =
      air_module_function_constants(mem_ctx, bitcode, size, &constants);
   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
   };
   struct air_shader_info info = { 0 };
   const char *error;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }
   const char *name = info.entry_point ? info.entry_point : "the function";

   /* A slot past the sixteen is refused here and by name, on check_bindings' grounds: a
    * caller told "three textures" that cannot be told WHICH three would bind the wrong
    * ones and dispatch over them.
    */
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];
      if ((r->kind == AIR_RESOURCE_TEXTURE || r->kind == AIR_RESOURCE_IMAGE) &&
          r->index >= RWA_MAX_TEXTURES) {
         say(why, why_size, "%s binds a texture at index %u, past the %u slots this "
                            "library fills", name, r->index, RWA_MAX_TEXTURES);
         ralloc_free(mem_ctx);
         return -1;
      }
   }

   struct rwa_slot slots[RWA_MAX_TEXTURES] = { 0 };
   unsigned buffers = 0, textures = 0, samplers = 0;
   count_resources(&info, slots, &buffers, &textures, &samplers);
   slot_shapes(nir, slots, NULL);

   unsigned n = 0;
   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (!slots[i].sampled && !slots[i].stored)
         continue;
      if (n >= max) {
         say(why, why_size, "%s declares a texture at slot %u and there is room for %u "
                            "declaration%s", name, i, max, max == 1 ? "" : "s");
         ralloc_free(mem_ctx);
         return -1;
      }

      struct rwa_texture_decl *d = &out[n++];
      memset(d, 0, sizeof(*d));
      d->index = i;

      /* The usage bits check_bindings will insist on, and not a superset of them: a
       * texture made ShaderRead|ShaderWrite where the shader only samples is a texture
       * this GPU may lay out differently for nothing.
       */
      if (slots[i].sampled || slots[i].read)
         d->usage |= RWA_USAGE_SHADER_READ;
      if (slots[i].stored || slots[i].write)
         d->usage |= RWA_USAGE_SHADER_WRITE;

      if (slots[i].shape_known)
         d->type_known = metal_texture_type(slots[i].dim, slots[i].is_array, &d->type);

      nir_alu_type have;
      const char *word;
      unsigned bits;
      if (slot_element(&slots[i], &have, &word, &bits)) {
         d->element = have == nir_type_float ? RWA_ELEMENT_FLOAT
                    : have == nir_type_int   ? RWA_ELEMENT_INT
                    : have == nir_type_uint  ? RWA_ELEMENT_UINT
                                             : RWA_ELEMENT_UNKNOWN;
         if (d->element != RWA_ELEMENT_UNKNOWN)
            d->element_bits = bits;
      }

      /* Apple's own words for the whole type, copied: the strings live under mem_ctx,
       * which this call frees, and a caller printing a table wants the declaration as
       * its author wrote it rather than this library's reconstruction of it.
       */
      for (unsigned k = 0; k < info.num_resources; k++) {
         const struct air_resource *r = &info.resources[k];
         if ((r->kind != AIR_RESOURCE_TEXTURE && r->kind != AIR_RESOURCE_IMAGE) ||
             r->index != i || !r->type_name)
            continue;
         snprintf(d->metal_type, sizeof(d->metal_type), "%s", r->type_name);
         break;
      }
   }

   if (count)
      *count = n;
   ralloc_free(mem_ctx);
   return 0;
}

/*
 * What argument buffers a module declares, and the two numbers an application allocates
 * its buffer from (air_metal.h). Beside rwa_module_textures because it is the same kind
 * of call and has the same reason to exist: a driver answering
 * -[MTLFunction newArgumentEncoderWithBufferIndex:] holds a function's bitcode and
 * nothing else -- no pipeline, and no descriptor the layout could be read off.
 *
 * `encoded_length` is 8 bytes per member the set DECLARES, used by this shader or not,
 * and that is Apple's number rather than a convenience of ours: `air.arg_type_size` on
 * the set's own node says 8 x members in every one of Resident Evil 4's 7 857 sets, and
 * `air.arg_type_align_size` says 8 in all of them (docs/air.md 8.2.1). The frontend
 * keeps every member in the resource list for exactly this reason -- a numbering that
 * skipped the unread ones would differ between two shaders sharing one set, and an
 * application that allocated from the shorter number would overlap its own encodings.
 *
 * The density of the ids is CHECKED and not assumed, because it is what makes 8 x members
 * the same number as Apple's: Metal's encodedLength is over the highest `[[id(n)]]`, so a
 * set whose ids have a gap in them (an MSL struct with `[[id(0)]]` and `[[id(5)]]`) is
 * longer than its member count says. SPIRV-Cross numbers densely and every set in reach
 * is dense, so this refuses rather than guesses which of the two readings was meant.
 */
int
rwa_module_argbufs(struct rwa_device *device, const void *bitcode, size_t size,
                   const char *entry, struct rwa_argbuf_layout *out, unsigned max,
                   unsigned *count, char *why, size_t why_size)
{
   if (count)
      *count = 0;
   if (!device) {
      say(why, why_size, "no device to read a module with");
      return -1;
   }
   RWA_LOCK(device);
   if (!bitcode || size < 4) {
      say(why, why_size, "%zu bytes is not a shader module", size);
      return -1;
   }
   if (!out && max) {
      say(why, why_size, "nowhere to put %u argument buffer layouts", max);
      return -1;
   }

   void *mem_ctx = ralloc_context(NULL);
   if (!mem_ctx) {
      say(why, why_size, "out of memory reading a module");
      return -1;
   }

   /* Function constants taken as zero, which is rwa_module_textures' reason verbatim:
    * there is nothing to take them from, and the translator refuses what it cannot fold.
    */
   struct air_constant_value *constants;
   unsigned num_constants =
      air_module_function_constants(mem_ctx, bitcode, size, &constants);
   const struct air_to_nir_options options = {
      .constants = constants,
      .num_constants = num_constants,
   };
   struct air_shader_info info = { 0 };
   const char *error;
   nir_shader *nir = air_to_nir(mem_ctx, bitcode, size, entry, &options,
                                device->nir_options, &info, &error);
   if (!nir) {
      say(why, why_size, "%s", error ? error : "the module could not be translated");
      ralloc_free(mem_ctx);
      return -1;
   }
   const char *name = info.entry_point ? info.entry_point : "the function";

   /* The sets, in the order the module declares them, which is the order the frontend
    * lists their members in: one pass, appending a layout the first time a set's Metal
    * index is seen.
    */
   unsigned n = 0;
   for (unsigned i = 0; i < info.num_resources; i++) {
      const struct air_resource *r = &info.resources[i];

      if (r->argbuf_set == ~0u)
         continue;

      struct rwa_argbuf_layout *l = NULL;
      for (unsigned k = 0; k < n; k++) {
         if (out[k].metal_index == r->argbuf_set) {
            l = &out[k];
            break;
         }
      }
      if (!l) {
         if (n >= max) {
            say(why, why_size, "%s declares an argument buffer at Metal buffer index %u "
                               "and there is room for %u layout%s", name, r->argbuf_set,
                max, max == 1 ? "" : "s");
            ralloc_free(mem_ctx);
            return -1;
         }
         l = &out[n++];
         memset(l, 0, sizeof(*l));
         l->metal_index = r->argbuf_set;
         l->alignment = 8;
      }

      if (l->member_count >= RWA_MAX_ARGBUF_MEMBERS) {
         say(why, why_size, "the argument buffer %s declares at Metal buffer index %u has "
                            "more than the %u members this library records", name,
             r->argbuf_set, RWA_MAX_ARGBUF_MEMBERS);
         ralloc_free(mem_ctx);
         return -1;
      }
      if (r->argbuf_id >= RWA_MAX_ARGBUF_MEMBERS) {
         say(why, why_size, "member `%s` of the argument buffer %s declares at Metal "
                            "buffer index %u is id %u, and this library records %u "
                            "members of a set", r->name ? r->name : "?", name,
             r->argbuf_set, r->argbuf_id, RWA_MAX_ARGBUF_MEMBERS);
         ralloc_free(mem_ctx);
         return -1;
      }

      struct rwa_argbuf_member *m = &l->members[l->member_count++];
      m->id = r->argbuf_id;
      m->index = r->index;
      m->write = r->write ? 1 : 0;
      m->kind = r->kind == AIR_RESOURCE_SAMPLER ? RWA_ARGBUF_SAMPLER
              : r->kind == AIR_RESOURCE_TEXTURE ? RWA_ARGBUF_TEXTURE
              : r->kind == AIR_RESOURCE_IMAGE   ? RWA_ARGBUF_TEXTURE
                                                : RWA_ARGBUF_BUFFER;
      /* Copied and not pointed at: the strings live under mem_ctx, which this call
       * frees before it returns. */
      snprintf(m->name, sizeof(m->name), "%s", r->name ? r->name : "");
   }

   for (unsigned k = 0; k < n; k++) {
      struct rwa_argbuf_layout *l = &out[k];

      /* The ids have to be 0..member_count-1 with nothing missing and nothing twice,
       * because that is what makes `8 x members` the length Metal would have answered.
       * A set that is not dense is refused by name: the alternative is an application
       * allocating its buffer too short and encoding one member over another.
       */
      uint64_t seen = 0;
      for (unsigned i = 0; i < l->member_count; i++) {
         if (l->members[i].id >= l->member_count) {
            say(why, why_size, "the argument buffer %s declares at Metal buffer index %u "
                               "has %u members and one of them (`%s`) is id %u: Metal's "
                               "encodedLength is over the highest id, so this library "
                               "will not answer a length for a set whose ids have a gap "
                               "in them", name, l->metal_index, l->member_count,
                l->members[i].name, l->members[i].id);
            ralloc_free(mem_ctx);
            return -1;
         }
         if (seen & (1ull << l->members[i].id)) {
            say(why, why_size, "two members of the argument buffer %s declares at Metal "
                               "buffer index %u are both id %u", name, l->metal_index,
                l->members[i].id);
            ralloc_free(mem_ctx);
            return -1;
         }
         seen |= 1ull << l->members[i].id;
      }
      l->encoded_length = 8 * l->member_count;
   }

   if (count)
      *count = n;
   ralloc_free(mem_ctx);
   return 0;
}

/*
 * -------------------------------------------------------------------------------------
 * Depth and stencil state: MTLDepthStencilDescriptor in Gallium's terms.
 *
 * A created object, as it is in Metal (-newDepthStencilStateWithDescriptor:), and for
 * the reason a sampler is one here: the Gallium state is compiled once and bound at
 * every draw, and a compare function Metal has no name for must be refused where the
 * caller's own struct is still in hand.
 */

/* The state it was built from is not kept, as a sampler's is not: a refusal about a
 * depth/stencil state happens while it is being created, where the caller's struct is
 * still in hand, and what Metal asks of the state object afterwards (-readsDepth and
 * its three neighbours) is answered by the driver from the descriptor it still holds.
 */
struct rwa_depth_stencil {
   struct rwa_device *device;
   void *cso;
};

/* MTLCompareFunction, spelled out so a refusal names what the caller passed. */
static const char *
compare_function_name(unsigned f)
{
   static const char *const names[] = {
      "MTLCompareFunctionNever", "MTLCompareFunctionLess", "MTLCompareFunctionEqual",
      "MTLCompareFunctionLessEqual", "MTLCompareFunctionGreater",
      "MTLCompareFunctionNotEqual", "MTLCompareFunctionGreaterEqual",
      "MTLCompareFunctionAlways",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

/*
 * MTLCompareFunction as PIPE_FUNC_x.
 *
 * The two enumerations happen to run in the same order, so this table is the identity
 * -- and it is written out for exactly that reason. A cast would be a bet that two
 * enumerations nobody here controls stay aligned; the table is a statement that they
 * are, checkable by reading eight lines. The sampler path's compare function is passed
 * through as a number today (sampler_state_from_metal) and nothing reads it, which is
 * why that one was not worth a table and this one is: a depth test reads it every
 * fragment.
 */
static bool
compare_function_from_metal(unsigned f, unsigned *out, const char *what, char *why,
                            size_t why_size)
{
   static const unsigned func[] = {
      PIPE_FUNC_NEVER, PIPE_FUNC_LESS, PIPE_FUNC_EQUAL, PIPE_FUNC_LEQUAL,
      PIPE_FUNC_GREATER, PIPE_FUNC_NOTEQUAL, PIPE_FUNC_GEQUAL, PIPE_FUNC_ALWAYS,
   };
   if (f >= ARRAY_SIZE(func)) {
      say(why, why_size, "%s is %u, which is not one of MTLCompareFunction's eight", what, f);
      return false;
   }
   *out = func[f];
   return true;
}

/*
 * MTLStencilOperation as PIPE_STENCIL_OP_x, and this one is NOT the identity: Metal
 * counts IncrementClamp, DecrementClamp, Invert, IncrementWrap, DecrementWrap, and
 * Gallium counts INCR, DECR, INCR_WRAP, DECR_WRAP, INVERT. Invert is 5 in one and 7 in
 * the other, and the two wrapping operations sit where Metal keeps Invert. A cast would
 * turn "invert the stencil" into "increment it and wrap", which is a picture and not a
 * failure.
 */
static bool
stencil_op_from_metal(unsigned op, unsigned *out, const char *what, char *why,
                      size_t why_size)
{
   static const unsigned ops[] = {
      PIPE_STENCIL_OP_KEEP,        /* MTLStencilOperationKeep */
      PIPE_STENCIL_OP_ZERO,        /* ...Zero */
      PIPE_STENCIL_OP_REPLACE,     /* ...Replace */
      PIPE_STENCIL_OP_INCR,        /* ...IncrementClamp */
      PIPE_STENCIL_OP_DECR,        /* ...DecrementClamp */
      PIPE_STENCIL_OP_INVERT,      /* ...Invert -- 5 here, PIPE's 7 */
      PIPE_STENCIL_OP_INCR_WRAP,   /* ...IncrementWrap */
      PIPE_STENCIL_OP_DECR_WRAP,   /* ...DecrementWrap */
   };
   if (op >= ARRAY_SIZE(ops)) {
      say(why, why_size, "%s is %u, which is not one of MTLStencilOperation's eight", what,
          op);
      return false;
   }
   *out = ops[op];
   return true;
}

/* Whether a face of MTLStencilDescriptor asks for anything at all. Metal has no
 * "stencil enabled" flag and Gallium needs one, so it is derived from what Metal's own
 * defaults are: compare Always with every operation Keep tests nothing and writes
 * nothing, which is exactly Metal's documented "effectively skips the test". Deriving
 * it is the only honest option -- a flag in the contract would be a field the Metal
 * driver has nothing to fill it in from.
 */
static bool
stencil_face_does_anything(const struct rwa_stencil_face *f)
{
   return f->compare_function != 7 /* MTLCompareFunctionAlways */ ||
          f->stencil_fail_operation != 0 || f->depth_fail_operation != 0 ||
          f->depth_stencil_pass_operation != 0;
}

static bool
stencil_face_from_metal(const struct rwa_stencil_face *in, struct pipe_stencil_state *out,
                        const char *face, char *why, size_t why_size)
{
   char what[64];
   unsigned func, fail, zfail, zpass;

   snprintf(what, sizeof(what), "the %s face's stencilCompareFunction", face);
   if (!compare_function_from_metal(in->compare_function, &func, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's stencilFailureOperation", face);
   if (!stencil_op_from_metal(in->stencil_fail_operation, &fail, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's depthFailureOperation", face);
   if (!stencil_op_from_metal(in->depth_fail_operation, &zfail, what, why, why_size))
      return false;
   snprintf(what, sizeof(what), "the %s face's depthStencilPassOperation", face);
   if (!stencil_op_from_metal(in->depth_stencil_pass_operation, &zpass, what, why, why_size))
      return false;

   out->func = func;
   out->fail_op = fail;
   out->zfail_op = zfail;
   out->zpass_op = zpass;
   /* Metal's masks are uint32 over an eight-bit buffer, and its own default is
    * 0xFFFFFFFF; Gallium's fields are the eight bits that can select anything. So the
    * high bits are dropped and not refused -- refusing Metal's own default would refuse
    * every descriptor an application makes.
    */
   out->valuemask = in->read_mask & 0xff;
   out->writemask = in->write_mask & 0xff;
   return true;
}

struct rwa_depth_stencil *
rwa_depth_stencil_create(struct rwa_device *device,
                         const struct rwa_depth_stencil_state *state, char *why,
                         size_t why_size)
{
   if (!state) {
      say(why, why_size, "a depth/stencil state with no descriptor");
      return NULL;
   }

   struct pipe_depth_stencil_alpha_state dsa = { 0 };
   unsigned func;
   if (!compare_function_from_metal(state->depth_compare_function, &func,
                                    "depthCompareFunction", why, why_size))
      return NULL;

   /* depth_enabled is on whenever a state exists, and the compare function carries the
    * whole meaning. Metal has no enable bit: MTLCompareFunctionAlways with no write IS
    * its off state, and PIPE_FUNC_ALWAYS with depth_writemask 0 is the same thing to
    * both drivers here. One fewer derived flag is one fewer place for the two to
    * disagree.
    */
   dsa.depth_enabled = 1;
   dsa.depth_func = func;
   dsa.depth_writemask = state->depth_write_enabled ? 1 : 0;

   if (!stencil_face_from_metal(&state->front, &dsa.stencil[0], "front", why, why_size) ||
       !stencil_face_from_metal(&state->back, &dsa.stencil[1], "back", why, why_size))
      return NULL;

   /* Gallium's two enable bits are not symmetrical and that is the trap here:
    * stencil[0].enabled means "stencil testing at all" and stencil[1].enabled means
    * "the back face has its own state" (p_state.h says so in as many words). Metal
    * always carries two faces, so the second bit is on only when they differ --
    * otherwise a driver would emit two-sided state for a descriptor that asked for one
    * behaviour, which is not wrong but is not what was asked either.
    */
   dsa.stencil[0].enabled = stencil_face_does_anything(&state->front) ||
                            stencil_face_does_anything(&state->back);
   dsa.stencil[1].enabled = dsa.stencil[0].enabled &&
                            memcmp(&state->front, &state->back, sizeof(state->front)) != 0;

   struct rwa_depth_stencil *ds = calloc(1, sizeof(*ds));
   if (!ds) {
      say(why, why_size, "out of memory making a depth/stencil state");
      return NULL;
   }
   ds->device = device;
   ds->cso = device->pipe->create_depth_stencil_alpha_state(device->pipe, &dsa);
   if (!ds->cso) {
      say(why, why_size, "%s would not make a depth/stencil state of %s%s",
          rwa_device_name(device), compare_function_name(state->depth_compare_function),
          state->depth_write_enabled ? " writing depth" : " not writing depth");
      free(ds);
      return NULL;
   }
   return ds;
}

void
rwa_depth_stencil_destroy(struct rwa_depth_stencil *state)
{
   if (!state)
      return;
   /* Unbound before deleted, unlike a sampler and like a pipeline's own states: a draw
    * binds this one and leaves it bound, so the context is holding exactly this pointer
    * when the caller lets it go. softpipe's delete is a plain FREE
    * (sp_state_derived.c's bound pointer is not cleared for it), so deleting it bound
    * leaves the context pointing at freed memory until something else is bound over it
    * -- the same trap delete_compute_state is about.
    */
   state->device->pipe->bind_depth_stencil_alpha_state(state->device->pipe, NULL);
   state->device->bound.dsa = NULL;
   state->device->pipe->delete_depth_stencil_alpha_state(state->device->pipe, state->cso);
   free(state);
}

/*
 * MTLVertexFormat in Gallium's terms, and what each format DELIVERS to the register.
 *
 * The numbers are Apple's own and were read out of the SDK this driver is built against
 * -- iPhoneOS16.5.sdk's Metal.framework/Headers/MTLVertexDescriptor.h -- rather than
 * remembered, and userland/src/hakiosmetal_air.m carries a _Static_assert per row against
 * those enumerators, so a disagreement between this table and Apple's header is a build
 * failure of the driver and not a wrong fetch on the phone. That SDK's enumeration ends
 * at Half (53): FloatRG11B10 and FloatRGB9E5 are iOS 17's, and nothing on this device
 * can name them.
 *
 * The mapping is one rule, as docs/air.md 3.1 says: Char/Short/Int and their unsigned
 * forms are R8/R16/R32 _SINT/_UINT of the same channel count, `...Normalized` is
 * _SNORM/_UNORM instead, Half is _FLOAT at 16 bits and Float at 32, and
 * UChar4Normalized_BGRA is B8G8R8A8_UNORM -- whose channel order rides in
 * VFD_DECODE_INSTR.swap, which fd6_vertex_swap() reads off the pipe_format itself.
 *
 * `delivers` is what the shader's register holds afterwards, and it is here because that
 * is what has to match the member's declared type: a _UINT format delivers an integer,
 * a _UNORM one delivers a float in [0, 1]. Gallium's _USCALED/_SSCALED -- an integer in
 * memory widened to a float without normalising -- has no Metal counterpart and is
 * deliberately absent; Metal's plain integer formats feed an integer member, which is
 * what this check is for.
 *
 * `bytes` is one element's size in memory, which no pipe_format query gives for a
 * three-component vertex format the way the fetch sees it (util_format_get_blocksize of
 * R32G32B32_FLOAT is 12, which is right, but writing the number down is what lets the
 * stream bounds check below say what it bounded).
 */
struct rwa_vertex_format {
   unsigned mtl;
   const char *name;
   enum pipe_format pipe;
   enum air_attribute_base_type delivers;
   unsigned bytes;
};

static const struct rwa_vertex_format rwa_vertex_formats[] = {
   {  1, "MTLVertexFormatUChar2", PIPE_FORMAT_R8G8_UINT, AIR_ATTRIB_UINT, 2 },
   {  2, "MTLVertexFormatUChar3", PIPE_FORMAT_R8G8B8_UINT, AIR_ATTRIB_UINT, 3 },
   {  3, "MTLVertexFormatUChar4", PIPE_FORMAT_R8G8B8A8_UINT, AIR_ATTRIB_UINT, 4 },
   {  4, "MTLVertexFormatChar2", PIPE_FORMAT_R8G8_SINT, AIR_ATTRIB_INT, 2 },
   {  5, "MTLVertexFormatChar3", PIPE_FORMAT_R8G8B8_SINT, AIR_ATTRIB_INT, 3 },
   {  6, "MTLVertexFormatChar4", PIPE_FORMAT_R8G8B8A8_SINT, AIR_ATTRIB_INT, 4 },
   {  7, "MTLVertexFormatUChar2Normalized", PIPE_FORMAT_R8G8_UNORM, AIR_ATTRIB_FLOAT, 2 },
   {  8, "MTLVertexFormatUChar3Normalized", PIPE_FORMAT_R8G8B8_UNORM, AIR_ATTRIB_FLOAT, 3 },
   {  9, "MTLVertexFormatUChar4Normalized", PIPE_FORMAT_R8G8B8A8_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 10, "MTLVertexFormatChar2Normalized", PIPE_FORMAT_R8G8_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 11, "MTLVertexFormatChar3Normalized", PIPE_FORMAT_R8G8B8_SNORM, AIR_ATTRIB_FLOAT, 3 },
   { 12, "MTLVertexFormatChar4Normalized", PIPE_FORMAT_R8G8B8A8_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 13, "MTLVertexFormatUShort2", PIPE_FORMAT_R16G16_UINT, AIR_ATTRIB_UINT, 4 },
   { 14, "MTLVertexFormatUShort3", PIPE_FORMAT_R16G16B16_UINT, AIR_ATTRIB_UINT, 6 },
   { 15, "MTLVertexFormatUShort4", PIPE_FORMAT_R16G16B16A16_UINT, AIR_ATTRIB_UINT, 8 },
   { 16, "MTLVertexFormatShort2", PIPE_FORMAT_R16G16_SINT, AIR_ATTRIB_INT, 4 },
   { 17, "MTLVertexFormatShort3", PIPE_FORMAT_R16G16B16_SINT, AIR_ATTRIB_INT, 6 },
   { 18, "MTLVertexFormatShort4", PIPE_FORMAT_R16G16B16A16_SINT, AIR_ATTRIB_INT, 8 },
   { 19, "MTLVertexFormatUShort2Normalized", PIPE_FORMAT_R16G16_UNORM, AIR_ATTRIB_FLOAT, 4 },
   { 20, "MTLVertexFormatUShort3Normalized", PIPE_FORMAT_R16G16B16_UNORM, AIR_ATTRIB_FLOAT, 6 },
   { 21, "MTLVertexFormatUShort4Normalized", PIPE_FORMAT_R16G16B16A16_UNORM, AIR_ATTRIB_FLOAT, 8 },
   { 22, "MTLVertexFormatShort2Normalized", PIPE_FORMAT_R16G16_SNORM, AIR_ATTRIB_FLOAT, 4 },
   { 23, "MTLVertexFormatShort3Normalized", PIPE_FORMAT_R16G16B16_SNORM, AIR_ATTRIB_FLOAT, 6 },
   { 24, "MTLVertexFormatShort4Normalized", PIPE_FORMAT_R16G16B16A16_SNORM, AIR_ATTRIB_FLOAT, 8 },
   { 25, "MTLVertexFormatHalf2", PIPE_FORMAT_R16G16_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 26, "MTLVertexFormatHalf3", PIPE_FORMAT_R16G16B16_FLOAT, AIR_ATTRIB_FLOAT, 6 },
   { 27, "MTLVertexFormatHalf4", PIPE_FORMAT_R16G16B16A16_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 28, "MTLVertexFormatFloat", PIPE_FORMAT_R32_FLOAT, AIR_ATTRIB_FLOAT, 4 },
   { 29, "MTLVertexFormatFloat2", PIPE_FORMAT_R32G32_FLOAT, AIR_ATTRIB_FLOAT, 8 },
   { 30, "MTLVertexFormatFloat3", PIPE_FORMAT_R32G32B32_FLOAT, AIR_ATTRIB_FLOAT, 12 },
   { 31, "MTLVertexFormatFloat4", PIPE_FORMAT_R32G32B32A32_FLOAT, AIR_ATTRIB_FLOAT, 16 },
   { 32, "MTLVertexFormatInt", PIPE_FORMAT_R32_SINT, AIR_ATTRIB_INT, 4 },
   { 33, "MTLVertexFormatInt2", PIPE_FORMAT_R32G32_SINT, AIR_ATTRIB_INT, 8 },
   { 34, "MTLVertexFormatInt3", PIPE_FORMAT_R32G32B32_SINT, AIR_ATTRIB_INT, 12 },
   { 35, "MTLVertexFormatInt4", PIPE_FORMAT_R32G32B32A32_SINT, AIR_ATTRIB_INT, 16 },
   { 36, "MTLVertexFormatUInt", PIPE_FORMAT_R32_UINT, AIR_ATTRIB_UINT, 4 },
   { 37, "MTLVertexFormatUInt2", PIPE_FORMAT_R32G32_UINT, AIR_ATTRIB_UINT, 8 },
   { 38, "MTLVertexFormatUInt3", PIPE_FORMAT_R32G32B32_UINT, AIR_ATTRIB_UINT, 12 },
   { 39, "MTLVertexFormatUInt4", PIPE_FORMAT_R32G32B32A32_UINT, AIR_ATTRIB_UINT, 16 },
   { 42, "MTLVertexFormatUChar4Normalized_BGRA", PIPE_FORMAT_B8G8R8A8_UNORM,
         AIR_ATTRIB_FLOAT, 4 },
   { 45, "MTLVertexFormatUChar", PIPE_FORMAT_R8_UINT, AIR_ATTRIB_UINT, 1 },
   { 46, "MTLVertexFormatChar", PIPE_FORMAT_R8_SINT, AIR_ATTRIB_INT, 1 },
   { 47, "MTLVertexFormatUCharNormalized", PIPE_FORMAT_R8_UNORM, AIR_ATTRIB_FLOAT, 1 },
   { 48, "MTLVertexFormatCharNormalized", PIPE_FORMAT_R8_SNORM, AIR_ATTRIB_FLOAT, 1 },
   { 49, "MTLVertexFormatUShort", PIPE_FORMAT_R16_UINT, AIR_ATTRIB_UINT, 2 },
   { 50, "MTLVertexFormatShort", PIPE_FORMAT_R16_SINT, AIR_ATTRIB_INT, 2 },
   { 51, "MTLVertexFormatUShortNormalized", PIPE_FORMAT_R16_UNORM, AIR_ATTRIB_FLOAT, 2 },
   { 52, "MTLVertexFormatShortNormalized", PIPE_FORMAT_R16_SNORM, AIR_ATTRIB_FLOAT, 2 },
   { 53, "MTLVertexFormatHalf", PIPE_FORMAT_R16_FLOAT, AIR_ATTRIB_FLOAT, 2 },
};

static const struct rwa_vertex_format *
vertex_format(unsigned mtl)
{
   for (unsigned i = 0; i < ARRAY_SIZE(rwa_vertex_formats); i++)
      if (rwa_vertex_formats[i].mtl == mtl)
         return &rwa_vertex_formats[i];
   return NULL;
}

/* What a vertex format this library declines IS, so the refusal names it rather than
 * printing a number. The four it names are the packed ones -- see the table above and
 * the pixel format table's own paragraph about packed channel orders -- and the rest is
 * a number Apple's enumeration does not carry at all, which on this device means a
 * caller's struct is a different shape from this one.
 */
static const char *
vertex_format_refusal(unsigned f)
{
   switch (f) {
   case 0:
      return "MTLVertexFormatInvalid, which is what an unconfigured attribute holds";
   case 40:
      return "MTLVertexFormatInt1010102Normalized: four channels packed in one word, and "
             "this library declines a packed format because Metal's channel order and "
             "Gallium's are two conventions -- getting it wrong shifts a channel by two "
             "bits in a picture that still looks like a picture. R10G10B10A2_SNORM does "
             "have an a6xx vertex entry, so what this needs is a measurement and not a "
             "format";
   case 41:
      return "MTLVertexFormatUInt1010102Normalized: the same packed word as 40, declined "
             "for the same unmeasured channel order";
   case 54:
      return "MTLVertexFormatFloatRG11B10, which the iOS 16.5 SDK's MTLVertexFormat has "
             "not got (it ends at Half, 53): three channels packed in one word, and "
             "declined for the channel order the same way";
   case 55:
      return "MTLVertexFormatFloatRGB9E5, which the iOS 16.5 SDK's MTLVertexFormat has "
             "not got: PIPE_FORMAT_R9G9B9E5_FLOAT is texture-only in a6xx's format "
             "table, so fd6_vertex_format() answers FMT6_NONE and the hardware cannot "
             "fetch it at all";
   case 43: case 44:
      return "a gap in Apple's own MTLVertexFormat enumeration";
   default:
      return "not a value of MTLVertexFormat";
   }
}

/* MTLVertexStepFunction's five, named for the refusals. */
static const char *
step_function_name(unsigned f)
{
   static const char *const names[] = {
      "MTLVertexStepFunctionConstant", "MTLVertexStepFunctionPerVertex",
      "MTLVertexStepFunctionPerInstance", "MTLVertexStepFunctionPerPatch",
      "MTLVertexStepFunctionPerPatchControlPoint",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

static const char *
attribute_type_name(enum air_attribute_base_type t)
{
   switch (t) {
   case AIR_ATTRIB_FLOAT: return "floating-point";
   case AIR_ATTRIB_INT:   return "signed integer";
   case AIR_ATTRIB_UINT:  return "unsigned integer";
   }
   return "?";
}

/*
 * The vertex elements of one pipeline, built from the module's own interface and the
 * descriptor's layout, and the whole of why this is not a loop over the descriptor:
 *
 *   - GALLIUM MATCHES ELEMENTS TO INPUTS BY POSITION. ir3's setup_input indexes
 *     so->inputs[] by nir_intrinsic_base -- the driver_location nir_lower_io wrote --
 *     and fd6_vertex_state_create emits VFD_DECODE[i] from elements[i] while
 *     emit_vfd_dest emits VFD_DEST_CNTL_INSTR[i] from vs->inputs[i]. So
 *     elements[i] feeds the input whose driver_location is i, and those are numbered in
 *     the order AIR lists the attributes WITH THE UNUSED ONES SKIPPED. For
 *     std_vert0_lpf -- attributes 0, 1 (air.arg_unused) and 3 -- element 0 is attribute
 *     0 and element 1 is attribute 3. An array built by attribute index would put
 *     attribute 1's format, offset and buffer under attribute 3's fetch, and the
 *     geometry would be right while the colour came out of the wrong stream.
 *   - the table comes from air_shader_info AND NOT FROM ir3's own input table, because
 *     ir3 may delete the read: Resident Evil 4's PhotonSplattingVS loads
 *     in_var_POSITION and then writes a constant position, so after optimisation its
 *     input entry is zero-filled -- slot 0, cm 0, regid 63 -- while emit_vfd_dest still
 *     counts it. Reading the interface off that entry would describe an attribute the
 *     shader never declared.
 *
 * An attribute gated by a function-constant predicate that the descriptor leaves
 * unconfigured gets a PLACEHOLDER element rather than being skipped, because skipping it
 * would shift every later driver_location by one. The placeholder fetches from the
 * library's own quad buffer with a stride of 0, so it reads sixteen bytes this library
 * owns at every vertex instead of whatever address an empty VFD slot points at -- which
 * on this hardware is 0 (docs/metal.md 10.18 found what a NULL vertex state does).
 */
struct rwa_vertex_state {
   struct pipe_vertex_element element[16];   /* NIR's sixteen generic slots */
   unsigned count;
   unsigned attribute[16];                   /* Metal's [[attribute(n)]] per element */
   unsigned stream_mask;                     /* buffer indices fetched from */
   unsigned stream_count;                    /* the highest of them plus one */
   unsigned stride[RWA_MAX_VERTEX_BUFFERS];  /* per buffer index, for the draw's bounds */
   unsigned per_vertex;                      /* which of them step per vertex */
   unsigned bytes[RWA_MAX_VERTEX_BUFFERS];   /* the largest element end in each */
};

/* (hakios) The uniform windows of a finished shader: for every load_ubo, its binding and how far into the
 * buffer it reads. CoreAnimation's uniform buffers are bound at offsets this GPU cannot fetch from, so the
 * driver copies them into an aligned staging area, and this is the size it has to copy. Measured here, after
 * folding, because the AIR pointer offset is an add of constants -- constant in value, not an immediate, until
 * the optimiser has run.
 */
struct ubo_window_scan {
   unsigned window[32];
   unsigned largest;
};

static bool
ubo_window_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct ubo_window_scan *scan = data;
   nir_intrinsic_instr *intr;
   unsigned bytes, base, binding;

   if (instr->type != nir_instr_type_intrinsic)
      return false;
   intr = nir_instr_as_intrinsic(instr);
   if (intr->intrinsic != nir_intrinsic_load_ubo || intr->def.num_components == 0)
      return false;

   bytes = (unsigned) (intr->def.bit_size / 8) * intr->def.num_components;
   base = nir_src_is_const(intr->src[1]) ? nir_src_as_uint(intr->src[1]) : 0;
   binding = nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0;

   if (base + bytes > scan->window[binding < ARRAY_SIZE(scan->window) ? binding : 0])
      scan->window[binding < ARRAY_SIZE(scan->window) ? binding : 0] = base + bytes;
   if (base + bytes > scan->largest)
      scan->largest = base + bytes;
   return false;
}

static void
ubo_window_scan(nir_shader *nir, unsigned window[32])
{
   struct ubo_window_scan scan = { { 0 }, 0 };

   NIR_PASS_V(nir, nir_opt_constant_folding);
   nir_shader_instructions_pass(nir, ubo_window_instr, nir_metadata_all, &scan);
   for (unsigned i = 0; i < ARRAY_SIZE(scan.window); i++)
      window[i] = scan.window[i];
   if (scan.largest > window[0] + 0)
      ;  /* the largest is only a fallback, kept in window[0] when nothing named a binding */
   if (window[0] == 0)
      window[0] = scan.largest;
}

static bool
build_vertex_state(const struct air_shader_info *vinfo,
                   const struct rwa_render_shape *shape, const char *vname,
                   struct pipe_screen *screen, struct rwa_vertex_state *out,
                   char *why, size_t why_size)
{
   memset(out, 0, sizeof(*out));

   for (unsigned i = 0; i < vinfo->num_vertex_attributes; i++) {
      const struct air_vertex_attribute *a = &vinfo->vertex_attributes[i];

      /* An attribute nothing reads needs no fetch and no binding, and Metal does not
       * require the application's descriptor to configure one: eight of QuartzCore's 46
       * are air.arg_unused.
       */
      if (!a->used)
         continue;
      if (a->index >= RWA_MAX_VERTEX_ATTRIBUTES) {
         say(why, why_size, "%s reads vertex attribute %u and Metal has %u", vname,
             a->index, RWA_MAX_VERTEX_ATTRIBUTES);
         return false;
      }
      if (a->driver_location >= ARRAY_SIZE(out->element)) {
         say(why, why_size, "%s puts vertex attribute %u at driver location %u, past the "
                            "%u NIR has generic slots for", vname, a->index,
             a->driver_location, (unsigned)ARRAY_SIZE(out->element));
         return false;
      }

      const struct rwa_vertex_attribute *d = &shape->vertex_attribute[a->index];
      unsigned loc = a->driver_location;

      out->count = MAX2(out->count, loc + 1);
      out->attribute[loc] = a->index;

      if (d->format == 0) {
         /* Not configured. Legal only for an attribute the module gates with a
          * function-constant predicate, whose value is the pipeline's and not this
          * library's to know (docs/air.md 3.1): the parameter exists either way, so the
          * attribute is in vertex_attributes_read either way, and a pipeline whose
          * constants make the predicate false may configure nothing here.
          */
         if (!a->function_constant) {
            say(why, why_size, "%s reads vertex attribute %u (%s, %s) and the vertex "
                               "descriptor configures no format there, so the fetch "
                               "would read a slot nothing was set up for", vname,
                a->index, a->name ? a->name : "unnamed",
                a->type_name ? a->type_name : "?");
            return false;
         }
         /* The placeholder: this library's own quad buffer, read at stride 0. */
         out->element[loc] = (struct pipe_vertex_element){
            .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
            .src_offset = 0, .src_stride = 0,
            .vertex_buffer_index = RWA_MAX_VERTEX_BUFFERS,
         };
         continue;
      }

      const struct rwa_vertex_format *f = vertex_format(d->format);
      if (!f) {
         say(why, why_size, "vertex attribute %u of %s: format %u is %s", a->index, vname,
             d->format, vertex_format_refusal(d->format));
         return false;
      }
      if (f->delivers != a->base_type) {
         /*
          * (hakios) Metal converts a fetched integer vertex attribute to float when the shader's attribute is
          * float, and CoreAnimation relies on it: downsample_blur_vert_lph takes UShort3 as float2. The NIR side
          * does that conversion (air_to_nir.c translate_vertex_attribute, given the descriptor formats in
          * air_to_nir_options::vertex_fetches), so a float attribute fetched from an integer format is loaded as
          * an integer and converted to float in the shader instead of reading its integer bits as float.
          *
          * The pipeline is still allowed because the alternative is fatal: CoreAnimation treats a nil pipeline as
          * an unrecoverable error, and backboardd exits ("Metal failed to build render pipeline",
          * OS_REASON_COREANIMATION) with the panel never painted.
          */
         static bool said;
         if (!said) {
            said = true;
            fprintf(stderr, "air vertex: %s attribute %u is %s, which wants %s, and %s delivers %s; the vertex "
                    "shader converts the fetched integer to float\n", vname, a->index,
                    a->type_name ? a->type_name : (a->name ? a->name : "unnamed"),
                    attribute_type_name(a->base_type), f->name, attribute_type_name(f->delivers));
         }
      }
      /* The polite question, asked of the screen rather than assumed: fd6_screen.cc
       * answers it from fd6_vertex_format() != FMT6_NONE, which is the same test
       * fd6_vertex_state_create then asserts on. Asking means a format this library
       * maps but that hardware cannot fetch is a sentence here instead of an assertion
       * there.
       */
      if (!screen->is_format_supported(screen, f->pipe, PIPE_BUFFER, 0, 0,
                                       PIPE_BIND_VERTEX_BUFFER)) {
         say(why, why_size, "%s cannot fetch %s (%s) as a vertex attribute",
             screen->get_name(screen), f->name, util_format_short_name(f->pipe));
         return false;
      }
      if (d->buffer_index >= RWA_MAX_VERTEX_BUFFERS) {
         say(why, why_size, "vertex attribute %u of %s is fetched from buffer index %u, "
                            "and Metal has %u", a->index, vname, d->buffer_index,
             RWA_MAX_VERTEX_BUFFERS);
         return false;
      }
      /* Twelve bits at shift 5 in VFD_DECODE_INSTR, set with a masking setter: 4096
       * would fetch offset 0. Metal allows more, so this is ours to refuse.
       */
      if (d->offset > 4095) {
         say(why, why_size, "vertex attribute %u of %s is at offset %u, and a6xx's "
                            "VFD_DECODE_INSTR.offset is twelve bits (4095): the setter "
                            "masks rather than asserts, so this would silently fetch "
                            "offset %u", a->index, vname, d->offset, d->offset & 4095);
         return false;
      }

      const struct rwa_vertex_layout *l = &shape->vertex_layout[d->buffer_index];
      const char *sf = step_function_name(l->step_function);
      unsigned rate = l->step_rate ? l->step_rate : 1;
      unsigned divisor = 0;
      unsigned stride = l->stride;

      if (!sf) {
         say(why, why_size, "buffer index %u of %s's vertex descriptor has step function "
                            "%u, which is not one of MTLVertexStepFunction's five",
             d->buffer_index, vname, l->step_function);
         return false;
      }
      switch (l->step_function) {
      case 0:   /* Constant: every vertex and every instance reads element 0 */
         stride = 0;
         break;
      case 1:   /* PerVertex */
         if (rate != 1) {
            say(why, why_size, "buffer index %u of %s's vertex descriptor steps per "
                               "vertex at a rate of %u: Gallium has a divisor for "
                               "instances and nothing to express a rate over vertices "
                               "with", d->buffer_index, vname, rate);
            return false;
         }
         out->per_vertex |= 1u << d->buffer_index;
         break;
      case 2:   /* PerInstance: Gallium's instance_divisor exactly */
         divisor = rate;
         break;
      default:
         say(why, why_size, "buffer index %u of %s's vertex descriptor steps with %s, "
                            "which is tessellation: there is no pipe_vertex_element "
                            "field for it and no tessellation stage in this port",
             d->buffer_index, vname, sf);
         return false;
      }
      if (stride > 4095) {
         /* The offset's twelve bits are in this tree's own register header; the stride's
          * width is not -- fd6_context.cc writes VFD_FETCH_STRIDE as a whole word with
          * no mask and no assert in Mesa 25.0.7, and Gallium's own src_stride is
          * "technically only uint16_t". So 4095 here is the hardware field docs/air.md
          * 3.1 read, taken conservatively: a refusal can be lifted by a measurement on
          * the phone, and a stride truncated in the ringbuffer cannot be seen at all.
          */
         say(why, why_size, "buffer index %u of %s's vertex descriptor has a stride of "
                            "%u bytes, and a6xx's vertex fetch stride is twelve bits "
                            "(4095)", d->buffer_index, vname, stride);
         return false;
      }
      if (l->step_function != 0 && stride == 0) {
         say(why, why_size, "buffer index %u of %s's vertex descriptor steps with %s and "
                            "has a stride of 0, so every vertex would read the same "
                            "element: that is what %s is for", d->buffer_index, vname,
             sf, step_function_name(0));
         return false;
      }
      if (stride && (size_t)d->offset + f->bytes > stride) {
         say(why, why_size, "vertex attribute %u of %s is %s at offset %u of a %u-byte "
                            "element, so it reads %u bytes of the next vertex", a->index,
             vname, f->name, d->offset, stride,
             (unsigned)((size_t)d->offset + f->bytes - stride));
         return false;
      }

      out->element[loc] = (struct pipe_vertex_element){
         .src_format = f->pipe,
         .src_offset = (uint16_t)d->offset,
         .src_stride = stride,
         .vertex_buffer_index = d->buffer_index,
         .instance_divisor = divisor,
      };
      out->stream_mask |= 1u << d->buffer_index;
      out->stream_count = MAX2(out->stream_count, d->buffer_index + 1);
      out->stride[d->buffer_index] = stride;
      out->bytes[d->buffer_index] = MAX2(out->bytes[d->buffer_index],
                                         d->offset + f->bytes);
   }

   /* Metal's one buffer table, which both -setVertexBuffer: and a [[buffer(n)]] argument
    * read out of, so an index is a stream or an argument and never both. The frontend
    * knows which indices the module declares; this is where the two sets meet.
    */
   for (unsigned i = 0; i < vinfo->num_resources; i++) {
      const struct air_resource *r = &vinfo->resources[i];
      if (r->kind != AIR_RESOURCE_CONSTANT_BUFFER && r->kind != AIR_RESOURCE_DEVICE_BUFFER)
         continue;
      if (r->index < RWA_MAX_VERTEX_BUFFERS && (out->stream_mask & (1u << r->index))) {
         say(why, why_size, "buffer index %u is a vertex stream in this descriptor and "
                            "%s reads it as [[buffer(%u)]] (%s): Metal has one table "
                            "behind -setVertexBuffer:offset:atIndex: and an index can be "
                            "a stream or an argument, not both", r->index, vname,
             r->index, r->name ? r->name : "unnamed");
         return false;
      }
   }

   /* The placeholder's buffer index, chosen after the real ones are known: one past
    * Metal's highest, so it can never collide with a stream or an argument, and the draw
    * binds this library's quad there.
    */
   if (out->count) {
      bool placeholder = false;
      for (unsigned i = 0; i < out->count; i++)
         placeholder = placeholder ||
                       out->element[i].vertex_buffer_index == RWA_MAX_VERTEX_BUFFERS;
      if (placeholder)
         out->stream_count = MAX2(out->stream_count, RWA_MAX_VERTEX_BUFFERS + 1);
   }
   return true;
}

/* A compiled pipeline for drawing. The shaders are kept pristine under mem_ctx and a
 * clone is handed to the driver, for the reason compute_state_for gives: a Gallium
 * driver steals the NIR it is given, so what this library frees at destroy must be its
 * own copy and not the driver's.
 */
struct rwa_render {
   struct rwa_device *device;
   void *mem_ctx;

   struct air_shader_info finfo;
   struct air_shader_info vinfo;      /* valid only when a vertex module was supplied */
   bool generated_vertex;

   struct rwa_render_shape shape;

   /* the fragment and (real) vertex texture slots and the samplers each stage declares
    * for itself, kept with the pipeline like rwa_compute's
    */
   struct rwa_slot frag_slots[RWA_MAX_TEXTURES];
   struct rwa_slot vert_slots[RWA_MAX_TEXTURES];
   void *frag_own_sampler[RWA_MAX_TEXTURES];
   void *vert_own_sampler[RWA_MAX_TEXTURES];
   bool frag_compare_sampler[RWA_MAX_TEXTURES];
   bool vert_compare_sampler[RWA_MAX_TEXTURES];

   /* the compiled state, made once: a render pipeline has a fixed shape, so unlike a
    * compute state there is no threadgroup size to recompile for
    */
   void *vs_cso, *fs_cso;
   void *blend, *dsa, *rast, *velem;
   struct pipe_resource *vbuf;        /* the full-screen quad, for the generated stage */

   /* What the vertex descriptor was turned into, empty for a stage that fetches no
    * attributes -- which is the generated quad and every vertex module this library
    * drew before the layout existed. `velem` is built from it when it is not empty, and
    * the draw binds the streams it names instead of the quad.
    */
   struct rwa_vertex_state vstate;
};

/* Clone, finalise and compile one stage, handing the driver a copy it may steal. The
 * clone is not freed on failure, for compute_state_for's reason: a driver that refused
 * it may or may not have taken it, and neither driver in this build reaches this (both
 * return a state object and report a bad shader later, at the draw).
 */
static void *
make_stage_cso(struct rwa_device *device, nir_shader *nir, char *why, size_t why_size)
{
   nir_shader *clone = nir_shader_clone(NULL, nir);
   const char *stage_name = nir->info.name ? nir->info.name : "(unnamed)";

   rwa_trace("stage %s: clone %p", stage_name, (void *) clone);
   if (!clone) {
      say(why, why_size, "out of memory compiling a shader stage");
      return NULL;
   }
   /*
    * (hakios) The viewport transform, in the shader, when the screen wants it here. panfrost sets
    * caps->viewport_transform_lowered: it packs no viewport scale/translate of its own and reads gl_Position as
    * WINDOW coordinates. Mesa's state tracker runs nir_lower_viewport_transform for exactly this cap; this library
    * did not, so a clip-space position of (-1,-1)-(1,1) covered the 2x2 pixels around the origin and every surface
    * came back with one pixel at (0,0) -- on the Mali, for CoreAnimation, chronod and this library's own quad alike.
    *
    * BEFORE finalize_for_gallium, not after: that function's nir_lower_io rewrites the store to gl_Position as a
    * store_output intrinsic, and this pass only matches the store_deref form (its own comment: run it before
    * lower_vars/lower_io).
    */
   if (clone->info.stage == MESA_SHADER_VERTEX && device->screen->caps.viewport_transform_lowered) {
      bool lowered = nir_lower_viewport_transform(clone);

      if (rwa_trace_on) fprintf(stderr, "air viewport: lowered %d for %s\n", (int) lowered,
              clone->info.name ? clone->info.name : "(unnamed)");
   }
   rwa_trace("stage %s: finalize", stage_name);
   finalize_for_gallium(clone, device->screen, device->ubo_base);

   struct pipe_shader_state templ = { .type = PIPE_SHADER_IR_NIR, .ir.nir = clone };
   struct pipe_context *pipe = device->pipe;
   rwa_trace("stage %s: driver create", stage_name);
   void *cso = nir->info.stage == MESA_SHADER_VERTEX
                  ? pipe->create_vs_state(pipe, &templ)
                  : pipe->create_fs_state(pipe, &templ);
   rwa_trace("stage %s: driver create done %p", stage_name, cso);
   if (!cso)
      say(why, why_size, "%s would not compile the %s stage",
          device->screen->get_name(device->screen),
          nir->info.stage == MESA_SHADER_VERTEX ? "vertex" : "fragment");
   return cso;
}

/* Whether a vertex shader reads vertex attributes, which used to be the one thing the
 * contract could not feed it -- rwa_render_shape carried no formats, strides or offsets,
 * and a [[stage_in]] shader was refused by name rather than drawn over garbage. The
 * layout is in the shape now (docs/metal.md 10.44), so this is no longer a refusal: it
 * is the NIR half of a cross-check against air_shader_info's table, because the elements
 * are built from that table and a disagreement between the two would mean an element
 * array that does not describe the fetches. Apple's own three vertex shaders in the GL
 * renderer read their vertices out of a buffer indexed by the vertex id and so have no
 * such input at all.
 */
/*
 * Whether the fragment shader stores to [[depth]], which decides what a depth
 * attachment ends up holding: the interpolated z, or whatever the shader computed.
 *
 * A declaration is not enough and that is the whole point of walking the stores. Both
 * of Apple's depth shaders declare a colour output and never store to it
 * (texturedFragment2DDepth returns {undef, depth}), so a shader's variables say what it
 * might write and only its stores say what it does -- air_run makes the same walk for
 * the colour side and refuses to read back an attachment nothing stored to.
 */
static bool
fragment_writes_depth(nir_shader *fs)
{
   nir_foreach_function_impl(impl, fs) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_deref_instr *d = nir_src_as_deref(in->src[0]);
            if (d && d->deref_type == nir_deref_type_var &&
                d->var->data.location == FRAG_RESULT_DEPTH)
               return true;
         }
      }
   }
   return false;
}

static bool
vertex_reads_attributes(nir_shader *vs)
{
   nir_foreach_variable_with_modes(var, vs, nir_var_shader_in)
      if (var->data.location >= VERT_ATTRIB_GENERIC0 &&
          var->data.location < VERT_ATTRIB_MAX)
         return true;
   return false;
}

/*
 * ===================== METAL'S BLEND STATE, MAPPED BY TABLE =====================
 *
 * Two enumerations and a bitfield, and not one of the three may be cast.
 *
 * MTLBlendFactor against pipe_blendfactor. Gallium's enumeration is built out of an
 * INVERT BIT: PIPE_BLENDFACTOR_INVERT_BIT is 0x10 and PIPE_BLENDFACTOR_ZERO is literally
 * `INVERT_BIT | ONE` (src/util/blend.h), so the plain factors run 1..10 and their
 * one-minus forms run 0x11..0x1a with two holes. Metal's run 0..18 with every factor next
 * to its own one-minus form. The two therefore agree on EXACTLY TWO of nineteen values:
 *
 *   Metal                      value   a cast lands on              is that right?
 *   MTLBlendFactorZero             0    (no enumerator at all)      undefined
 *   ...One                         1    PIPE_BLENDFACTOR_ONE        YES, by luck
 *   ...SourceColor                 2    PIPE_BLENDFACTOR_SRC_COLOR  YES, by luck
 *   ...OneMinusSourceColor         3    SRC_ALPHA                   no
 *   ...SourceAlpha                 4    DST_ALPHA                   no
 *   ...OneMinusSourceAlpha         5    DST_COLOR                   no  <-- the compositor's
 *   ...DestinationColor            6    SRC_ALPHA_SATURATE          no
 *   ...OneMinusDestinationColor    7    CONST_COLOR                 no
 *   ...DestinationAlpha            8    CONST_ALPHA                 no
 *   ...OneMinusDestinationAlpha    9    SRC1_COLOR                  no
 *   ...SourceAlphaSaturated       10    SRC1_ALPHA                  no
 *   ...BlendColor                 11    (no enumerator)             undefined
 *   ...OneMinusBlendColor         12    (no enumerator)             undefined
 *   ...BlendAlpha                 13    (no enumerator)             undefined
 *   ...OneMinusBlendAlpha         14    (no enumerator)             undefined
 *   ...Source1Color               15    (no enumerator)             undefined
 *   ...OneMinusSource1Color       16    (no enumerator)             undefined
 *   ...Source1Alpha               17    PIPE_BLENDFACTOR_ZERO       no
 *   ...OneMinusSource1Alpha       18    INV_SRC_COLOR               no
 *
 * Two right, ten silently wrong, seven landing on no enumerator. And the one that
 * matters most is the fifth: CoreAnimation's destination factor is OneMinusSourceAlpha,
 * and a cast turns it into DST_COLOR -- the destination multiplied by ITSELF. On the home
 * screen that is a dark wash that deepens wherever two layers overlap, which is a picture
 * and not a failure.
 *
 * MTLBlendOperation against pipe_blend_func: Add 0, Subtract 1, ReverseSubtract 2, Min 3,
 * Max 4 on both sides, so this one IS the identity -- and it is written out for exactly
 * the reason compare_function_from_metal is. A cast would be a bet that two enumerations
 * nobody here controls stay aligned; a table of five lines is a statement that they are,
 * checkable by reading it.
 *
 * MTLColorWriteMask against Gallium's colormask, and this is the one a test is most
 * likely to pass with backwards. Metal's bits are Red = 1 << 3, Green = 1 << 2,
 * Blue = 1 << 1, Alpha = 1 << 0; Gallium's are PIPE_MASK_R 0x1, G 0x2, B 0x4, A 0x8
 * (src/util/format/u_formats.h). The nibble is REVERSED. Four of the sixteen masks are
 * palindromes and survive a cast -- None 0x0, All 0xf, green|blue 0x6, red|alpha 0x9 --
 * and the other twelve exchange red with alpha and green with blue. A pipeline asking to
 * write colour and not alpha (R|G|B, Metal's 0xe) would, cast, write alpha and not red.
 *
 * WHY EVERY REFUSAL BELOW IS WRITTEN HERE AND NOT LEFT TO THE DRIVER UNDERNEATH, which
 * is the same argument the vertex layout's refusals are made of and it was read in
 * freedreno's own source: fd_blend_factor (freedreno_util.c) ends
 *
 *     default:
 *        DBG("invalid blend factor: %x", factor);
 *        return 0;
 *
 * and 0 is FACTOR_ZERO. DBG is gated on a debug flag, so in an ordinary build a factor
 * freedreno does not recognise produces NO diagnostic and blends with zero -- the term
 * vanishes. fd6_blend.cc's blend_func does the same and its 0 is BLEND_DST_PLUS_SRC, so
 * an unrecognised EQUATION silently becomes Add. softpipe's four factor switches end in
 * a bare `assert(0 && "invalid rgb src factor")`, which is nothing at all in a release
 * build. Neither back end will ever tell anyone; this library has to.
 *
 * `dither` is deliberately left at 0, and that is not a default being accepted: GL's
 * GL_DITHER is on by default and Mesa's state tracker sets the bit, a6xx honours it
 * (A6XX_RB_DITHER_CNTL, DITHER_ALWAYS, in fd6_blend.cc) and softpipe ignores it
 * entirely. Metal has no dither control, so there is nothing to carry -- and a bit set
 * here would make the phone's bytes differ from this machine's for no reason anyone
 * asked for.
 *
 * WHERE THESE NUMBERS COME FROM, and it is two sources that do not share a copy:
 *
 *   1. Apple's own MTLRenderPipeline.h for this release, which is on the build machine
 *      and not in this tree. userland/src/hakiosmetal_air.m compiles against it and
 *      _Static_asserts every value this table assumes, so a disagreement is a BUILD
 *      FAILURE of the driver rather than a wrong picture. (The same declarations are
 *      byte for byte identical in every iOS SDK from 10.3 to 16.5 and in macOS 13.3's,
 *      which is six copies agreeing.)
 *   2. Metal.framework's own code on the DEVICE, which carries the numbering as data:
 *      MTLBlendFactorString (0x181b08730) bounds its argument at 18 and indexes a table
 *      of nineteen CFStrings at 0x1d59dbe18, in the order this table has them;
 *      MTLBlendOperation's is five entries at 0x1d59dbeb0; and
 *      MTLColorWriteMaskString (0x181b08754) does not use a table at all -- it tests
 *      bit 3 for "R", bit 2 for "G", bit 1 for "B" and bit 0 for "A", which IS the
 *      reversal, read out of the framework that defines it.
 *
 * Neither source is this library's reading of the other, and the second one is what the
 * phone actually runs. blend_tables_are_shaped_right below is a third kind of check and
 * not a third source: it asserts the shape of each table -- the length, the one-minus
 * pairing, the bit reversal -- at every pipeline creation, so a row edited by hand
 * cannot quietly go missing.
 */

/*
 * THE SHAPE OF THE TWO STRUCTS THE METAL DRIVER TYPES OUT BY HAND, stated here as
 * numbers so that an edit to one side alone fails to build on that side.
 *
 * The same four numbers are asserted in userland/src/hakiosmetal_air.m against ITS
 * definitions. Neither file can see the other's structs, so this is not a comparison --
 * it is two independent statements of one agreement, which is the most a hand-copied
 * struct admits of. This port has paid twice for getting it wrong: a primitive type that
 * arrived as 1871292816, and struct air_resource growing by eight bytes so that every
 * resource after the first was read eight bytes early.
 *
 * The OFFSETS are asserted as well as the sizes, and that is the point: the discipline
 * is that a new field goes on the END, and a field inserted in the middle keeps the size
 * while moving everything after it -- which is the failure that leaves no trace. The
 * blend state took rwa_render_shape from 792 bytes to 1052 (260 bytes at offset 792,
 * nothing above it moved) and rwa_render_info from 108 to 116 (8 bytes at offset 108).
 * metal 304's fwidth_analytic (metal 278's fwidth_const) is four more, at 1052,
 * for the same reason.
 */
static_assert(sizeof(struct rwa_color_blend) == 32 &&
                 sizeof(struct rwa_render_shape) == 1056 &&
                 offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
                 offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
                 offsetof(struct rwa_render_shape, color_blend) == 792 &&
                 offsetof(struct rwa_render_shape, color_blend_count) == 1048,
              "struct rwa_render_shape is not the shape hakiosmetal_air.m asserts: a field "
              "was added in the middle, or only one of the two copies was rebuilt");
static_assert(sizeof(struct rwa_render_info) == 116 &&
                 offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
                 offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
              "struct rwa_render_info is not the shape hakiosmetal_air.m asserts, and this "
              "one the LIBRARY writes into: a driver with a shorter one is overrun");

/* MTLBlendFactor, spelled out so a refusal names what the caller passed rather than
 * printing a number at them. */
static const char *
blend_factor_name(unsigned f)
{
   static const char *const names[] = {
      "MTLBlendFactorZero", "MTLBlendFactorOne",
      "MTLBlendFactorSourceColor", "MTLBlendFactorOneMinusSourceColor",
      "MTLBlendFactorSourceAlpha", "MTLBlendFactorOneMinusSourceAlpha",
      "MTLBlendFactorDestinationColor", "MTLBlendFactorOneMinusDestinationColor",
      "MTLBlendFactorDestinationAlpha", "MTLBlendFactorOneMinusDestinationAlpha",
      "MTLBlendFactorSourceAlphaSaturated",
      "MTLBlendFactorBlendColor", "MTLBlendFactorOneMinusBlendColor",
      "MTLBlendFactorBlendAlpha", "MTLBlendFactorOneMinusBlendAlpha",
      "MTLBlendFactorSource1Color", "MTLBlendFactorOneMinusSource1Color",
      "MTLBlendFactorSource1Alpha", "MTLBlendFactorOneMinusSource1Alpha",
   };
   return f < ARRAY_SIZE(names) ? names[f] : NULL;
}

static const char *
blend_operation_name(unsigned op)
{
   static const char *const names[] = {
      "MTLBlendOperationAdd", "MTLBlendOperationSubtract",
      "MTLBlendOperationReverseSubtract", "MTLBlendOperationMin",
      "MTLBlendOperationMax",
   };
   return op < ARRAY_SIZE(names) ? names[op] : NULL;
}

/* The factors this library cannot serve, and WHY each one -- the reason differs, and
 * "unsupported" would hide which of the two it is. Returns NULL for a factor that is
 * served. */
static const char *
blend_factor_refusal(unsigned f)
{
   if (f >= 11 && f <= 14)
      return "one of Metal's BLEND COLOUR factors, whose colour is ENCODER state "
             "(-setBlendColorRed:green:blue:alpha:) and not pipeline state: this "
             "contract has nowhere to carry it and the driver's own setter drops it, so "
             "the blend would be against the zero a Gallium context starts with -- the "
             "layer would vanish rather than fail. Serving it is one float[4] in "
             "rwa_draw and one set_blend_color, on the day something asks";
   if (f >= 15 && f <= 18)
      /* Deliberately short: `why` is 512 bytes here and in the driver, and the prefix
       * naming the field takes some of it, so a longer sentence would arrive truncated
       * -- which is how a refusal stops being evidence. The argument in full is in
       * air_metal.h's refusal list.
       */
      return "one of Metal's SOURCE 1 factors: dual-source blending reads a SECOND "
             "fragment output at [[color(0), index(1)]], and neither this contract nor "
             "this frontend carries one -- air_shader_info has one colour per target and "
             "names no index. The gap is this library's, not a6xx's: freedreno reports "
             "one dual-source target";
   return NULL;
}

/*
 * MTLBlendFactor as pipe_blendfactor. The table above says what a cast would have done
 * with each row.
 */
static bool
blend_factor_from_metal(unsigned f, bool alpha_channel, unsigned *out, const char *what,
                        char *why, size_t why_size)
{
   static const unsigned factor[] = {
      PIPE_BLENDFACTOR_ZERO,               /* MTLBlendFactorZero                     0 */
      PIPE_BLENDFACTOR_ONE,                /* ...One                                 1 */
      PIPE_BLENDFACTOR_SRC_COLOR,          /* ...SourceColor                         2 */
      PIPE_BLENDFACTOR_INV_SRC_COLOR,      /* ...OneMinusSourceColor                 3 */
      PIPE_BLENDFACTOR_SRC_ALPHA,          /* ...SourceAlpha                         4 */
      PIPE_BLENDFACTOR_INV_SRC_ALPHA,      /* ...OneMinusSourceAlpha                 5 */
      PIPE_BLENDFACTOR_DST_COLOR,          /* ...DestinationColor                    6 */
      PIPE_BLENDFACTOR_INV_DST_COLOR,      /* ...OneMinusDestinationColor            7 */
      PIPE_BLENDFACTOR_DST_ALPHA,          /* ...DestinationAlpha                    8 */
      PIPE_BLENDFACTOR_INV_DST_ALPHA,      /* ...OneMinusDestinationAlpha            9 */
      PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE, /* ...SourceAlphaSaturated               10 */
      PIPE_BLENDFACTOR_CONST_COLOR,        /* ...BlendColor            11  REFUSED, above */
      PIPE_BLENDFACTOR_INV_CONST_COLOR,    /* ...OneMinusBlendColor    12  REFUSED */
      PIPE_BLENDFACTOR_CONST_ALPHA,        /* ...BlendAlpha            13  REFUSED */
      PIPE_BLENDFACTOR_INV_CONST_ALPHA,    /* ...OneMinusBlendAlpha    14  REFUSED */
      PIPE_BLENDFACTOR_SRC1_COLOR,         /* ...Source1Color          15  REFUSED */
      PIPE_BLENDFACTOR_INV_SRC1_COLOR,     /* ...OneMinusSource1Color  16  REFUSED */
      PIPE_BLENDFACTOR_SRC1_ALPHA,         /* ...Source1Alpha          17  REFUSED */
      PIPE_BLENDFACTOR_INV_SRC1_ALPHA,     /* ...OneMinusSource1Alpha  18  REFUSED */
   };
   if (f >= ARRAY_SIZE(factor)) {
      say(why, why_size, "%s is %u, which is not one of MTLBlendFactor's nineteen values",
          what, f);
      return false;
   }
   const char *no = blend_factor_refusal(f);
   if (no) {
      say(why, why_size, "%s is %s, %s", what, blend_factor_name(f), no);
      return false;
   }
   /*
    * MTLBlendFactorSourceAlphaSaturated AS AN ALPHA FACTOR, and this is a narrow refusal
    * over a narrow disagreement: for the three colour channels the factor is
    * min(As, 1 - Ad) in Metal and in GL alike, and for the ALPHA channel GL defines it
    * as 1. Both back ends implement GL's: softpipe's alpha cases are "multiply alpha by
    * 1.0" and "NO-OP, leave blend_dest as-is" where its RGB cases compute the minimum
    * (sp_quad_blend.c), and freedreno's own a2xx driver says it in a comment --
    * "hardware doesn't support SRC_ALPHA_SATURATE for alpha, but it is equivalent to
    * ONE" (fd2_blend.c), which is the GL reading stated as a property of Adreno
    * hardware; a6xx passes the factor straight through with no fix-up at all
    * (fd_blend_factor in freedreno_util.c, no special case in fd6_blend.cc).
    *
    * Apple's own enumeration carries no such exception and Metal writes one equation for
    * all four channels. So the colour half is served -- the two readings agree on it --
    * and the alpha half is refused by the field's name, because serving it would hand a
    * Metal application GL's answer for a number the NEXT composite reads.
    */
   if (alpha_channel && f == 10 /* MTLBlendFactorSourceAlphaSaturated */) {
      say(why, why_size, "%s is MTLBlendFactorSourceAlphaSaturated, and the two "
                         "specifications disagree about what that means for the ALPHA "
                         "channel: GL (and softpipe, sp_quad_blend.c) define the alpha "
                         "factor as 1 where Metal's own equation gives min(As, 1 - Ad) "
                         "for all four channels. It is served for the RGB factors, where "
                         "they agree. Nothing on this device says which the Adreno's "
                         "blender does", what);
      return false;
   }
   *out = factor[f];
   return true;
}

/*
 * MTLBlendOperation as pipe_blend_func. The identity, written out rather than cast.
 */
static bool
blend_operation_from_metal(unsigned op, unsigned *out, const char *what, char *why,
                           size_t why_size)
{
   static const unsigned func[] = {
      PIPE_BLEND_ADD,              /* MTLBlendOperationAdd             0 */
      PIPE_BLEND_SUBTRACT,         /* ...Subtract                      1 */
      PIPE_BLEND_REVERSE_SUBTRACT, /* ...ReverseSubtract               2 */
      PIPE_BLEND_MIN,              /* ...Min                           3 */
      PIPE_BLEND_MAX,              /* ...Max                           4 */
   };
   if (op >= ARRAY_SIZE(func)) {
      say(why, why_size, "%s is %u, which is not one of MTLBlendOperation's five values",
          what, op);
      return false;
   }
   *out = func[op];
   return true;
}

/*
 * MTLColorWriteMask as Gallium's colormask: FOUR BITS IN THE OTHER ORDER.
 *
 * Written as a table over all sixteen masks and not as four shifts, so that what it does
 * can be read rather than worked out -- and so that the four palindromes (0x0, 0x6, 0x9,
 * 0xf), which are the masks a cast gets right and therefore the masks a careless test
 * would be built out of, are visible as the exceptions they are.
 */
static bool
color_write_mask_from_metal(unsigned m, unsigned *out, const char *what, char *why,
                            size_t why_size)
{
   static const unsigned mask[16] = {
      /* Metal 0x0 None        */ 0,
      /* Metal 0x1 A           */ PIPE_MASK_A,
      /* Metal 0x2 B           */ PIPE_MASK_B,
      /* Metal 0x3 B|A         */ PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0x4 G           */ PIPE_MASK_G,
      /* Metal 0x5 G|A         */ PIPE_MASK_G | PIPE_MASK_A,
      /* Metal 0x6 G|B         */ PIPE_MASK_G | PIPE_MASK_B,
      /* Metal 0x7 G|B|A       */ PIPE_MASK_G | PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0x8 R           */ PIPE_MASK_R,
      /* Metal 0x9 R|A         */ PIPE_MASK_R | PIPE_MASK_A,
      /* Metal 0xa R|B         */ PIPE_MASK_R | PIPE_MASK_B,
      /* Metal 0xb R|B|A       */ PIPE_MASK_R | PIPE_MASK_B | PIPE_MASK_A,
      /* Metal 0xc R|G         */ PIPE_MASK_R | PIPE_MASK_G,
      /* Metal 0xd R|G|A       */ PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_A,
      /* Metal 0xe R|G|B       */ PIPE_MASK_R | PIPE_MASK_G | PIPE_MASK_B,
      /* Metal 0xf All         */ PIPE_MASK_RGBA,
   };
   if (m > 0xf) {
      say(why, why_size, "%s is 0x%x, and MTLColorWriteMask is four bits "
                         "(MTLColorWriteMaskAll is 0xf)", what, m);
      return false;
   }
   *out = mask[m];
   return true;
}

/*
 * The three tables' own shape, asserted at run time rather than trusted.
 *
 * Every claim here is about THIS file and is decidable here, which is what makes it
 * worth the cycles: the factor table has one row per Metal value, each one-minus row is
 * its plain row with Gallium's invert bit set, the operation table is the identity, and
 * the mask table is the bit-reversal of its index. A row deleted, duplicated or
 * transposed by hand breaks one of those, and the library then refuses to open a device
 * at all instead of drawing with a table nobody checked.
 *
 * It does NOT check that Apple's numbering is what the left column says. Nothing on this
 * machine can: see the comment at the top of this section for how that half is
 * corroborated.
 */
static bool
blend_tables_are_shaped_right(char *why, size_t why_size)
{
   unsigned plain, inverted, got;
   char ignored[8];

   /* nineteen factors, and the one-minus of each plain factor is the plain one with
    * Gallium's invert bit set. Metal pairs them adjacently from One onwards: 1/0 is
    * One/Zero (Zero IS the one-minus of One in Gallium's construction), then 2/3, 4/5,
    * 6/7, 8/9.
    */
   static const unsigned pair[][2] = { { 1, 0 }, { 2, 3 }, { 4, 5 }, { 6, 7 }, { 8, 9 } };
   for (unsigned i = 0; i < ARRAY_SIZE(pair); i++) {
      if (!blend_factor_from_metal(pair[i][0], false, &plain, "", ignored,
                                   sizeof(ignored)) ||
          !blend_factor_from_metal(pair[i][1], false, &inverted, "", ignored,
                                   sizeof(ignored)) ||
          (plain | PIPE_BLENDFACTOR_INVERT_BIT) != inverted ||
          util_blendfactor_is_inverted((enum pipe_blendfactor)plain) ||
          !util_blendfactor_is_inverted((enum pipe_blendfactor)inverted)) {
         say(why, why_size, "the blend factor table is wrong: MTLBlendFactor %u and %u "
                            "are not a factor and its one-minus form", pair[i][0],
             pair[i][1]);
         return false;
      }
   }
   if (blend_factor_from_metal(19, false, &plain, "", ignored, sizeof(ignored)) ||
       !blend_factor_name(18) || blend_factor_name(19)) {
      say(why, why_size, "the blend factor table is not nineteen values wide");
      return false;
   }
   /* the five operations, the identity */
   for (unsigned op = 0; op < 5; op++) {
      if (!blend_operation_from_metal(op, &got, "", ignored, sizeof(ignored)) ||
          got != op || !blend_operation_name(op)) {
         say(why, why_size, "the blend operation table is wrong at MTLBlendOperation %u",
             op);
         return false;
      }
   }
   if (blend_operation_from_metal(5, &got, "", ignored, sizeof(ignored)) ||
       blend_operation_name(5)) {
      say(why, why_size, "the blend operation table is not five values wide");
      return false;
   }
   /* and the write mask: the reversal of the nibble, every one of the sixteen */
   for (unsigned m = 0; m <= 0xf; m++) {
      unsigned want = ((m & 0x8) ? PIPE_MASK_R : 0) | ((m & 0x4) ? PIPE_MASK_G : 0) |
                      ((m & 0x2) ? PIPE_MASK_B : 0) | ((m & 0x1) ? PIPE_MASK_A : 0);
      if (!color_write_mask_from_metal(m, &got, "", ignored, sizeof(ignored)) ||
          got != want) {
         say(why, why_size, "the colour write mask table is wrong at MTLColorWriteMask "
                            "0x%x: it gives 0x%x where the reversal of the nibble is "
                            "0x%x", m, got, want);
         return false;
      }
   }
   if (color_write_mask_from_metal(0x10, &got, "", ignored, sizeof(ignored))) {
      say(why, why_size, "the colour write mask table accepts a fifth bit");
      return false;
   }
   return true;
}

/* Whether two mapped attachments ask for the same thing, which is what decides whether
 * independent blending has to be turned on (and therefore whether a screen without it
 * can serve this pipeline at all). */
static bool
rt_blend_equal(const struct pipe_rt_blend_state *a, const struct pipe_rt_blend_state *b)
{
   return a->blend_enable == b->blend_enable && a->rgb_func == b->rgb_func &&
          a->rgb_src_factor == b->rgb_src_factor &&
          a->rgb_dst_factor == b->rgb_dst_factor && a->alpha_func == b->alpha_func &&
          a->alpha_src_factor == b->alpha_src_factor &&
          a->alpha_dst_factor == b->alpha_dst_factor && a->colormask == b->colormask;
}

/*
 * THE WHOLE BLEND STATE, from the shape's `color_blend[]` to one pipe_blend_state.
 *
 * `color_blend_count` of 0 is a shape that carries no blend state, and it produces
 * EXACTLY what this library made before these fields existed:
 * `{ .rt[0].colormask = PIPE_MASK_RGBA }`. Every draw of the corpus, every pixel-compared
 * fragment shader and every one of air_metal_test's own designated initialisers is that
 * case, so the proven path is not merely preserved, it is the same struct.
 */
static bool
blend_state_from_metal(const struct rwa_render_shape *shape, struct pipe_screen *screen,
                       struct pipe_blend_state *out, unsigned *enabled_mask,
                       unsigned *write_masks, char *why, size_t why_size)
{
   *out = (struct pipe_blend_state){ .rt[0].colormask = PIPE_MASK_RGBA };
   *enabled_mask = 0;
   *write_masks = 0;

   if (shape->color_blend_count == 0) {
      /* The state every draw before now used, and the mask reported for it is the
       * PIPE_MASK_RGBA actually programmed on render target 0 -- which governs them all
       * with independent blending off.
       */
      for (unsigned i = 0; i < shape->color_count && i < 8; i++)
         *write_masks |= PIPE_MASK_RGBA << (4 * i);
      return true;
   }
   if (shape->color_blend_count < shape->color_count) {
      say(why, why_size, "this pipeline has %u colour attachment%s and blend state for "
                         "only %u: the attachment%s after that would silently draw with "
                         "blending off and all four channels written, which is what a "
                         "struct filled in only as far as the caller cared about looks "
                         "like", shape->color_count, shape->color_count == 1 ? "" : "s",
          shape->color_blend_count, shape->color_count - shape->color_blend_count == 1
                                       ? "" : "s");
      return false;
   }
   if (shape->color_blend_count > 8) {
      say(why, why_size, "blend state for %u colour attachments, and Metal's descriptor "
                         "has eight", shape->color_blend_count);
      return false;
   }

   out->max_rt = shape->color_count ? shape->color_count - 1 : 0;

   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_color_blend *b = &shape->color_blend[i];
      struct pipe_rt_blend_state *rt = &out->rt[i];
      char what[160];
      unsigned v;

      snprintf(what, sizeof(what), "colour attachment %u's writeMask", i);
      if (!color_write_mask_from_metal(b->write_mask, &v, what, why, why_size))
         return false;
      rt->colormask = v;
      *write_masks |= v << (4 * i);

      if (!b->blending_enabled) {
         /*
          * AND NOTHING ELSE OF THIS ENTRY IS READ, which is Metal's own rule -- with
          * blending disabled the source replaces the destination and the factors and
          * operations are not consulted -- and on this device it is also the difference
          * between a correct home screen and a doubly blended one.
          *
          * 504 of the 1079 pipelines in this device's own CoreAnimation archive blend
          * INSIDE THE FRAGMENT SHADER and leave this descriptor untouched, at Apple's
          * defaults: source factor One, write mask 0xf, both operations Add. Every one of
          * those fields is non-zero, so any rule of the form "some field is set,
          * therefore this descriptor means to blend" would enable the blender for all
          * 504 and blend them twice. `blendingEnabled` is the only field that says so,
          * and a refusal over a factor such a pipeline was never going to use would
          * refuse a perfectly legal one.
          */
         rt->blend_enable = 0;
         continue;
      }

      /*
       * Blending on an integer attachment has no meaning, and NOTHING BELOW THIS LINE
       * would say so. Metal forbids it, GL and Vulkan forbid it, and in Mesa the refusal
       * lives in the GL state tracker (st_atom_blend.c skips blend_enable for a draw
       * buffer in _IntegerDrawBuffers) -- which this library does not go through.
       * freedreno excludes pure-integer formats from PIPE_BIND_BLENDABLE as a
       * CAPABILITY (fd6_screen.cc) and then programs the blender with whatever it is
       * given; softpipe has no integer guard in sp_quad_blend.c at all and would
       * reinterpret the integer bit patterns as floats. So the sentence has to be
       * written here, with the format named.
       */
      const struct rwa_pixel_format *pf = pixel_format(shape->color_format[i]);
      if (pf && util_format_is_pure_integer(pf->pipe)) {
         say(why, why_size, "colour attachment %u is %s and this pipeline enables "
                            "blending on it: a blend equation over integers has no "
                            "defined meaning in Metal, in GL or in Vulkan", i, pf->name);
         return false;
      }

      rt->blend_enable = 1;
      /*
       * (hakios, metal 208) RWA_NOBLEND takes the blender out of every pipeline without
       * dropping a single draw. The strip under a module's top edge is the background
       * at about 66%, so the question is whether it is blended at all: an unblended
       * run turns it into a solid colour or removes it, while "no change" means it is
       * in the sampled texture and the blender is innocent. Nothing here can hang the
       * window server the way skipping a pipeline did (metal 207).
       */
      if (RWA_ENV("RWA_NOBLEND")) {
         rt->blend_enable = 0;
         continue;
      }
      *enabled_mask |= 1u << i;

      snprintf(what, sizeof(what), "colour attachment %u's rgbBlendOperation", i);
      if (!blend_operation_from_metal(b->rgb_blend_operation, &v, what, why, why_size))
         return false;
      rt->rgb_func = v;
      snprintf(what, sizeof(what), "colour attachment %u's alphaBlendOperation", i);
      if (!blend_operation_from_metal(b->alpha_blend_operation, &v, what, why, why_size))
         return false;
      rt->alpha_func = v;

      snprintf(what, sizeof(what), "colour attachment %u's sourceRGBBlendFactor", i);
      if (!blend_factor_from_metal(b->source_rgb_blend_factor, false, &v, what, why,
                                   why_size))
         return false;
      rt->rgb_src_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's destinationRGBBlendFactor", i);
      if (!blend_factor_from_metal(b->destination_rgb_blend_factor, false, &v, what, why,
                                   why_size))
         return false;
      rt->rgb_dst_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's sourceAlphaBlendFactor", i);
      if (!blend_factor_from_metal(b->source_alpha_blend_factor, true, &v, what, why,
                                   why_size))
         return false;
      rt->alpha_src_factor = v;
      snprintf(what, sizeof(what), "colour attachment %u's destinationAlphaBlendFactor",
               i);
      if (!blend_factor_from_metal(b->destination_alpha_blend_factor, true, &v, what, why,
                                   why_size))
         return false;
      rt->alpha_dst_factor = v;

      /*
       * MIN AND MAX WITH A FACTOR OTHER THAN ONE, refused by name, and this is the one
       * refusal here that is about a disagreement between the two SPECIFICATIONS rather
       * than about something missing.
       *
       * Metal writes one equation for every operation -- source times its factor OP
       * destination times its factor -- so under Metal's own reading
       * MTLBlendOperationMin with a source factor of SourceAlpha takes the minimum of
       * the SCALED terms. GL does not: it defines MIN and MAX as min(Cs, Cd) and
       * max(Cs, Cd) with the factors IGNORED.
       *
       * Gallium's own convention is GL's, and it is enforced NOWHERE BELOW THE STATE
       * TRACKER: st_atom_blend.c rewrites both factors to PIPE_BLENDFACTOR_ONE when the
       * equation is GL_MIN or GL_MAX ("Min/max are special"), and that is the only place
       * it happens. Below it the two back ends behind this library do different things
       * with a factor that survives -- softpipe multiplies into source[] and
       * blend_dest[] and THEN takes the minimum (sp_quad_blend.c), while fd6_blend.cc
       * writes the factors into A6XX_RB_MRT_BLEND_CONTROL beside the MIN opcode without
       * inspecting them, so what the Adreno's blender does with a scaled minimum is not
       * readable from here at all.
       *
       * One is the identity under both readings, so every Min or Max that asks for One
       * and One is served and is the only form anything real uses (it is how a
       * maximum-blend is written). Anything else is refused with the field named,
       * because the alternative is a picture that is right on one back end and wrong on
       * the other, with no way to tell from the picture which.
       */
      for (unsigned half = 0; half < 2; half++) {
         unsigned op = half ? rt->alpha_func : rt->rgb_func;
         unsigned sf = half ? rt->alpha_src_factor : rt->rgb_src_factor;
         unsigned df = half ? rt->alpha_dst_factor : rt->rgb_dst_factor;
         unsigned msf = half ? b->source_alpha_blend_factor : b->source_rgb_blend_factor;
         unsigned mdf = half ? b->destination_alpha_blend_factor
                             : b->destination_rgb_blend_factor;

         if ((op != PIPE_BLEND_MIN && op != PIPE_BLEND_MAX) ||
             (sf == PIPE_BLENDFACTOR_ONE && df == PIPE_BLENDFACTOR_ONE))
            continue;
         say(why, why_size, "colour attachment %u's %sBlendOperation is %s and its "
                            "factors are %s and %s: Metal's equation multiplies by the "
                            "factors and then takes the minimum or maximum, GL ignores "
                            "the factors for these two operations entirely, and the two "
                            "readings differ unless both factors are "
                            "MTLBlendFactorOne -- which is served, and is the only form "
                            "a maximum-blend is written in", i,
             half ? "alpha" : "rgb",
             blend_operation_name(half ? b->alpha_blend_operation
                                       : b->rgb_blend_operation),
             blend_factor_name(msf), blend_factor_name(mdf));
         return false;
      }

      /*
       * A format with no alpha channel, and this is a FIX-UP rather than a refusal
       * because both APIs agree on what it means: an attachment that stores no alpha
       * reads as alpha = 1 on the destination side. Gallium has the conversion by name
       * (util_blend_dst_alpha_to_one, src/util/blend.h: DST_ALPHA becomes ONE and
       * INV_DST_ALPHA becomes ZERO) and it is applied here, where the format is known,
       * rather than left to a driver that may or may not do it -- on a surface with no
       * alpha the undisturbed factor reads whatever the hardware keeps in those bits,
       * which on an RGBX surface is not 1 and not reliably 0 either.
       */
      if (pf && !util_format_has_alpha(pf->pipe)) {
         rt->rgb_dst_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->rgb_dst_factor);
         rt->rgb_src_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->rgb_src_factor);
         rt->alpha_dst_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->alpha_dst_factor);
         rt->alpha_src_factor =
            util_blend_dst_alpha_to_one((enum pipe_blendfactor)rt->alpha_src_factor);
      }
   }

   /*
    * Independent blending, which Gallium does not merely allow but REQUIRES to be
    * declared: with independent_blend_enable clear, rt[0] governs every attachment and
    * rt[1..] are not read at all. So a pipeline whose attachments differ needs the bit,
    * and a screen without the capability has to be told no by name -- the alternative is
    * the second attachment silently taking the first one's equation.
    */
   bool differ = false;
   for (unsigned i = 1; i < shape->color_count; i++)
      differ = differ || !rt_blend_equal(&out->rt[i], &out->rt[0]);
   if (differ) {
      bool enable = screen->caps.indep_blend_enable;
      bool func = screen->caps.indep_blend_func;
      if (!enable || !func) {
         say(why, why_size, "this pipeline's %u colour attachments do not all ask for "
                            "the same blend state, and %s reports %s: with independent "
                            "blending off Gallium reads render target 0's state for "
                            "every attachment, so the others would silently blend with "
                            "the first one's equation", shape->color_count,
             screen->get_name(screen),
             !enable ? "no independent blend enable at all"
                     : "independent enables but a single blend equation");
         return false;
      }
      out->independent_blend_enable = 1;
   }
   return true;
}

/*
 * (hakios, metal 270) The entry the module really carries.
 *
 * metal 269 handed CoreAnimation's variant to this library but kept the descriptor's entry
 * name, and the variant's own entry is a different one: the texture variants are built from
 * fixed_frag_lph_cpf while the pipeline named fixed_frag_lph_cph, so every such pipeline was
 * refused with "this module's entry point is fixed_frag_lph_cpf" and backboardd restarted.
 * The module is read here once, and the name is taken from what it has: cpf/cph for a
 * fragment, gen/spc (and the _lpf forms) for a vertex. A name the module does have is
 * returned unchanged, which is every pipeline built from a function's own bitcode.
 */
static const char *
air_pick_entry(void *mem_ctx, const void *bitcode, size_t size, const char *entry, bool vertex)
{
   static const char *const frag_names[] = { "fixed_frag_lph_cpf", "fixed_frag_lph_cph" };
   static const char *const vert_names[] = {
      "fixed_vert_lph_gen", "fixed_vert_lph_spc",
      "fixed_vert_lpf_gen", "fixed_vert_lpf_spc",
   };
   const char *const *names = vertex ? vert_names : frag_names;
   unsigned count = vertex ? 4 : 2;
   const char *error = NULL;
   struct air_module *m;

   if (bitcode == NULL || size == 0 || entry == NULL)
      return entry;

   m = air_module_read(mem_ctx, bitcode, size, &error);
   if (m == NULL || air_module_find_function(m, entry) != NULL)
      return entry;

   for (unsigned i = 0; i < count; i++) {
      if (air_module_find_function(m, names[i]) != NULL)
         return names[i];
   }
   return entry;
}

struct rwa_render *
rwa_render_create(struct rwa_device *device,
                  const void *vertex_bitcode, size_t vertex_size,
                  const char *vertex_entry,
                  const void *fragment_bitcode, size_t fragment_size,
                  const char *fragment_entry,
                  const struct rwa_render_shape *shape,
                  struct rwa_render_info *info, char *why, size_t why_size)
{
   RWA_LOCK(device);
   if (!shape) {
      say(why, why_size, "a render pipeline with no attachment description");
      return NULL;
   }
   if (!fragment_bitcode || fragment_size < 4) {
      say(why, why_size, "%zu bytes is not a fragment shader module", fragment_size);
      return NULL;
   }
   /* No colour attachment is allowed only with a depth one, which is Metal's own rule
    * (a depth-only pass is a shadow map) and is the one case where a draw that writes
    * no colour still produces something a caller can read. Without either there is
    * nothing for the fragment shader to write at all, and the draw would "succeed"
    * having left no mark.
    */
   if (shape->color_count == 0 && shape->depth_format == 0 && shape->stencil_format == 0) {
      say(why, why_size, "a render pipeline with no colour attachments and no depth "
                         "attachment: there would be nothing for the fragment shader to "
                         "write");
      return NULL;
   }
   if (shape->color_count > PIPE_MAX_COLOR_BUFS) {
      say(why, why_size, "%u colour attachments, more than the %u this GPU can bind",
          shape->color_count, (unsigned)PIPE_MAX_COLOR_BUFS);
      return NULL;
   }
   /*
    * The pass's sample count. Metal's own MTLRenderPipelineDescriptor.sampleCount
    * defaults to 1, and 0 here is a caller's struct filled in only as far as it cared
    * about, so both mean one sample per pixel.
    *
    * Above one, every attachment of the pass is a multisample texture of exactly this
    * count. That is Metal's rule (the pipeline's sampleCount must be the attachments')
    * and Gallium's too, in a way worth knowing: a framebuffer's sample count is read
    * back off the attachment's own resource and NOT from pipe_framebuffer_state.samples,
    * which util_framebuffer_get_num_samples looks at only when there is no attachment
    * at all. So the agreement is checked here and at the draw rather than being carried
    * in the framebuffer state.
    *
    * What a multisample pass is FOR here is the only thing that fills a multisample
    * texture, in Metal or on this GPU: rendering into one. Nothing writes one from the
    * processor (rwa_texture_write says why at length), so a pass like this is how the
    * six multisample fragment shaders of AppleMetalGLRenderer get something defined to
    * read.
    */
   unsigned samples = shape->sample_count ? shape->sample_count : 1;
   /*
    * The depth/stencil attachment's format. Metal's pipeline descriptor has two
    * properties and one texture behind them (air_metal.h), so the two have to name the
    * same format: equal, or one of them zero. Two different formats is a request for a
    * separate depth surface and stencil surface, which neither Metal's own render pass
    * descriptor nor a Gallium framebuffer can hold, and honouring one of the two would
    * silently drop the other.
    */
   unsigned zs_format = shape->depth_format ? shape->depth_format : shape->stencil_format;
   if (shape->depth_format && shape->stencil_format &&
       shape->depth_format != shape->stencil_format) {
      say(why, why_size, "a depth attachment of pixel format %u and a stencil attachment "
                         "of %u: one texture carries both aspects, so this library renders "
                         "into one attachment and cannot be given two",
          shape->depth_format, shape->stencil_format);
      return NULL;
   }
   if (zs_format) {
      const struct rwa_pixel_format *fmt = pixel_format(zs_format);
      if (!fmt) {
         say(why, why_size, "the depth/stencil attachment: pixel format %u is %s", zs_format,
             pixel_format_refusal(zs_format));
         return NULL;
      }
      if (!format_is_depth_stencil(fmt->pipe)) {
         say(why, why_size, "%s as the depth/stencil attachment: it is a colour format, and "
                            "a pass tests depth against a depth format", fmt->name);
         return NULL;
      }
      /* Which aspect the format actually has, against which the pipeline asked for.
       * Metal lets an application set stencilAttachmentPixelFormat to a depth-only
       * format and get no stencil; here that is said rather than discovered at the
       * draw, because a stencil test against a buffer with no stencil aspect passes
       * every fragment and looks like a stencil test that works.
       */
      if (shape->stencil_format && !format_has_stencil(fmt->pipe)) {
         say(why, why_size, "%s as the stencil attachment: that format has a depth aspect "
                            "and no stencil one, so there would be nothing to test",
             fmt->name);
         return NULL;
      }
      if (shape->depth_format && !format_has_depth(fmt->pipe)) {
         say(why, why_size, "%s as the depth attachment: that format has a stencil aspect "
                            "and no depth one, so there would be nothing to test",
             fmt->name);
         return NULL;
      }
      unsigned q = samples > 1 ? samples : 0;
      if (!device->screen->is_format_supported(device->screen, fmt->pipe, PIPE_TEXTURE_2D,
                                               q, q, PIPE_BIND_DEPTH_STENCIL)) {
         char ms[48] = "";
         if (q)
            snprintf(ms, sizeof(ms), " of %u samples per pixel", q);
         say(why, why_size, "%s cannot use %s%s as a depth/stencil attachment",
             rwa_device_name(device), fmt->name, ms);
         return NULL;
      }
   }

   /* Each colour format known and renderable, checked here so a bad one is a sentence
    * naming it rather than a failure deep in resource or surface creation. The sample
    * count asked is zero and not one for a single-sample pass, for the reason
    * rwa_texture_create spells out: a non-multisample attachment is zero samples to
    * Gallium and freedreno refuses some bindings asked with one. A multisample pass
    * asks with its own count, and that is where softpipe says no -- which is the whole
    * of why the measurement below this is the Adreno's and not this machine's.
    */
   for (unsigned i = 0; i < shape->color_count; i++) {
      const struct rwa_pixel_format *fmt = pixel_format(shape->color_format[i]);
      if (!fmt) {
         say(why, why_size, "colour attachment %u: pixel format %u is %s", i,
             shape->color_format[i], pixel_format_refusal(shape->color_format[i]));
         return NULL;
      }
      /* Named here rather than left to is_format_supported, which would decline it with
       * a sentence about the GPU: a depth format in a colour slot is a descriptor that
       * put the attachment in the wrong place, and that is what the caller needs told.
       */
      if (format_is_depth_stencil(fmt->pipe)) {
         say(why, why_size, "colour attachment %u is %s, a depth or stencil format: it "
                            "belongs in the depth attachment of the shape and not among "
                            "the colours", i, fmt->name);
         return NULL;
      }
      unsigned q = samples > 1 ? samples : 0;
      if (!device->screen->is_format_supported(device->screen, fmt->pipe,
                                               PIPE_TEXTURE_2D, q, q,
                                               PIPE_BIND_RENDER_TARGET)) {
         char ms[48] = "";
         if (q)
            snprintf(ms, sizeof(ms), " of %u samples per pixel", q);
         say(why, why_size, "%s cannot render into %s%s", rwa_device_name(device),
             fmt->name, ms);
         return NULL;
      }
   }

   struct rwa_render *render = calloc(1, sizeof(*render));
   if (!render) {
      say(why, why_size, "out of memory making a render pipeline");
      return NULL;
   }
   render->device = device;
   render->mem_ctx = ralloc_context(NULL);
   render->shape = *shape;

   struct rwa_render_info out = { 0 };

   /* The fragment shader first. Its AIR -> NIR errors surface here, at creation, which
    * is the half of docs/metal.md 10.18 a driver must put in the right NSError: a link
    * error between the stages cannot surface until the draw, because ir3 compiles and
    * links at draw time (ir3_cache_lookup), so the two belong to two different calls.
    */
   /*
    * (hakios, metal 259) "hakios-solid" is not a function in any module: asking for it
    * says make this pipeline with one opaque constant colour instead of the fragment the
    * application handed over. The plug-in asks for it on exactly one pipeline -- the
    * vibrancy material metal 257 named -- because metal 258 replaced every CoreAnimation
    * fragment and left nothing on screen to look at. The picture this one makes is the
    * test: that material's own pixels become magenta while everything under and over it
    * stays, so a rim that survives is not in the fragment's output.
    */
   nir_shader *fs;
   const char *error = NULL;

   if (fragment_entry != NULL && strcmp(fragment_entry, "hakios-fwidth") == 0) {
      fs = fwidth_debug_shader(device->nir_options);
      memset(&render->finfo, 0, sizeof(render->finfo));
      render->finfo.stage = MESA_SHADER_FRAGMENT;
      render->finfo.entry_point = "hakios-fwidth";
   } else if (fragment_entry != NULL && strcmp(fragment_entry, "hakios-solid") == 0) {
      fs = solid_fragment_shader(device->nir_options, 1.0f, 0.0f, 1.0f);
      memset(&render->finfo, 0, sizeof(render->finfo));
      render->finfo.stage = MESA_SHADER_FRAGMENT;
      render->finfo.entry_point = "hakios-solid";
   } else {
      fragment_entry = air_pick_entry(render->mem_ctx, fragment_bitcode, fragment_size,
                                       fragment_entry, false);
      struct air_constant_value *ffc;
      unsigned num_ffc =
         air_module_function_constants(render->mem_ctx, fragment_bitcode, fragment_size, &ffc);
      const struct air_to_nir_options fopts = {
         .constants = ffc,
         .num_constants = num_ffc,
         .fwidth_analytic = shape->fwidth_analytic != 0,
      };

      fs = air_to_nir(render->mem_ctx, fragment_bitcode, fragment_size,
                      fragment_entry, &fopts, device->nir_options, &render->finfo,
                      &error);
   }
   if (!fs) {
      say(why, why_size, "%s", error ? error : "the fragment module could not be translated");
      goto fail;
   }
   /*
    * (hakios, metal 235) No entry-name test. metal 232 matched "fixed_frag" and nothing
    * changed, and the name this CoreAnimation build hands over is not known to include
    * it -- so the switch alone decides, and every fragment stage becomes the UV view.
    */
   if (render->finfo.entry_point != NULL && RWA_ENV("RWA_UVDEBUG")) {
      fs = uv_fragment_shader(device->nir_options);
      memset(&render->finfo, 0, sizeof(render->finfo));
      render->finfo.stage = MESA_SHADER_FRAGMENT;
      render->finfo.entry_point = "uvdebug";
   }
   if (render->finfo.entry_point != NULL && strstr(render->finfo.entry_point, "fixed_frag") != NULL &&
       RWA_ENV("RWA_SOLID")) {
      /* magenta: the vertex-colour passthrough (cph); green: the textured variant (cpf) */
      bool textured = strstr(render->finfo.entry_point, "cpf") != NULL;
      fprintf(stderr, "air solid: %s replaced by opaque %s (RWA_SOLID)\n", render->finfo.entry_point,
              textured ? "green" : "magenta");
      fs = textured ? solid_fragment_shader(device->nir_options, 0.0f, 1.0f, 0.0f)
                    : solid_fragment_shader(device->nir_options, 1.0f, 0.0f, 1.0f);
      memset(&render->finfo, 0, sizeof(render->finfo));
      render->finfo.stage = MESA_SHADER_FRAGMENT;
      render->finfo.entry_point = "solid";
   }
   /*
    * (hakios, metal 262) What the fragment stage's varyings really are. metal 260 declared
    * a vec4 at VARYING_SLOT_VAR0 for fixed_frag_lph_cph and the screen showed texture
    * coordinates, so either the colour is not at VAR0 or the half the module declares and
    * the float this driver builds are not the same slot. This prints what the frontend
    * made -- location, driver_location and width -- for every input, through stdout
    * because stderr from this library has never reached the console.
    */
   if (RWA_ENV("RWA_SLOTLOG")) {
      nir_foreach_variable_with_modes(var, fs, nir_var_shader_in) {
         printf("air slotlog: %s in %s loc %u driver %u bits %u\n",
                render->finfo.entry_point ? render->finfo.entry_point : "(none)",
                var->name ? var->name : "(noname)", var->data.location,
                var->data.driver_location,
                glsl_base_type_get_bit_size(var->type->base_type));
      }
      fflush(stdout);
   }
   if (render->finfo.stage != MESA_SHADER_FRAGMENT) {
      say(why, why_size, "%s is a %s shader, and this makes render pipelines with a "
                         "fragment stage",
          render->finfo.entry_point ? render->finfo.entry_point : "the function",
          render->finfo.stage >= MESA_SHADER_VERTEX &&
          render->finfo.stage < MESA_SHADER_STAGES
             ? _mesa_shader_stage_to_string(render->finfo.stage) : "non-fragment");
      goto fail;
   }
   slot_shapes(fs, render->frag_slots, render->frag_compare_sampler);
   count_resources(&render->finfo, render->frag_slots, &out.fragment_buffers,
                   &out.fragment_textures, &out.fragment_samplers);
   out.fragment_writes_depth = fragment_writes_depth(fs) ? 1 : 0;

   /* A shader that stores to [[depth]] with nowhere to store it is refused here, by name.
    *
    * This is not tidiness. texturedFragment2DDepth is one of Apple's own, it stores a
    * depth and no colour, and the draw sweep built it a pipeline with three colour
    * attachments and no depth one: the dispatch never came back and took the whole boot
    * with it (logs/082415-run.log, where the sweep's own "about to draw" line is the last
    * thing in it). Metal's rule is the same one -- a pipeline whose fragment function
    * writes depth needs a depthAttachmentPixelFormat -- so refusing is both what the API
    * says and what keeps a GPU answering.
    */
   if (out.fragment_writes_depth && !shape->depth_format) {
      say(why, why_size, "%s stores to [[depth]] and this pipeline has no depth attachment, "
                         "so there is nowhere for that store to go",
          render->finfo.entry_point ? render->finfo.entry_point : "the fragment function");
      goto fail;
   }

   /* (hakios, air drill) CoreAnimation's own fragment stage as NIR, once a process: what it writes and from what.
    * Gated on the entry point carrying "lph", QuartzCore's uber shaders (fixed_frag_lph_cpf/_cph), because the first
    * pipeline a process makes is usually something else. */
   bool dump_lph = false;
   {
      static bool dumped;
      const char *fe = render->finfo.entry_point;

      unsigned textures_declared = 0;

      for (unsigned r = 0; r < render->finfo.num_resources; r++) {
         if (render->finfo.resources[r].kind == AIR_RESOURCE_TEXTURE)
            textures_declared++;
      }
      if (!dumped && fe != NULL && textures_declared > 0 && strstr(fe, "fixed_frag") != NULL) {
         dumped = true;
         dump_lph = true;
         fprintf(stderr, "air nir: fragment %s (declares %u textures):\n", fe, textures_declared);
         nir_print_shader(fs, stderr);
      }
   }
   {
      static bool dumped_ds8, dumped_ds4;
      const char *fe = render->finfo.entry_point;

      if (fe != NULL && strstr(fe, "downsample_8_frag_lph") != NULL && !dumped_ds8) {
         dumped_ds8 = true;
         fprintf(stderr, "air nir: fragment %s:\n", fe);
         nir_print_shader(fs, stderr);
      } else if (fe != NULL && strstr(fe, "downsample_4_frag_lph") != NULL && !dumped_ds4) {
         dumped_ds4 = true;
         fprintf(stderr, "air nir: fragment %s:\n", fe);
         nir_print_shader(fs, stderr);
      }
   }
   /* The vertex stage: translated when a module was supplied, generated otherwise. The
    * generated stage is the road with evidence behind it -- 255 fragment shaders drawn
    * over a hand-built quad (docs/air.md) -- and the only one this library has run end
    * to end. A supplied module is translated and bound, but a vertex shader that reads
    * vertex attributes is refused, because the contract carries no layout to feed them.
    */
   nir_shader *vs;
   if (vertex_bitcode) {
      vertex_entry = air_pick_entry(render->mem_ctx, vertex_bitcode, vertex_size,
                                     vertex_entry, true);
      if (vertex_size < 4) {
         say(why, why_size, "%zu bytes is not a vertex shader module", vertex_size);
         goto fail;
      }
      struct air_constant_value *vfc;
      unsigned num_vfc =
         air_module_function_constants(render->mem_ctx, vertex_bitcode, vertex_size, &vfc);
      /* (hakios) Tell the translator which attributes the descriptor supplies
       * as unnormalized integers, so float inputs fetched from them are loaded
       * as integers and converted to float in NIR.
       */
      struct air_vertex_fetch vertex_fetches[RWA_MAX_VERTEX_ATTRIBUTES];
      unsigned num_vertex_fetches = 0;
      for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
         if (shape->vertex_attribute[i].format == 0)
            continue;
         const struct rwa_vertex_format *vf =
            vertex_format(shape->vertex_attribute[i].format);
         if (vf != NULL && vf->delivers != AIR_ATTRIB_FLOAT) {
            vertex_fetches[num_vertex_fetches++] = (struct air_vertex_fetch) {
               .index = i,
               .delivered = vf->delivers,
            };
         }
      }
      const struct air_to_nir_options vopts = {
         .constants = vfc,
         .num_constants = num_vfc,
         .vertex_fetches = vertex_fetches,
         .num_vertex_fetches = num_vertex_fetches,
      };
      vs = air_to_nir(render->mem_ctx, vertex_bitcode, vertex_size, vertex_entry, &vopts,
                      device->nir_options, &render->vinfo, &error);
      if (!vs) {
         say(why, why_size, "%s", error ? error : "the vertex module could not be translated");
         goto fail;
      }
      if (render->vinfo.stage != MESA_SHADER_VERTEX) {
         say(why, why_size, "%s is a %s shader, and the vertex stage of a render pipeline "
                            "takes a vertex function",
             render->vinfo.entry_point ? render->vinfo.entry_point : "the function",
             render->vinfo.stage >= MESA_SHADER_VERTEX &&
             render->vinfo.stage < MESA_SHADER_STAGES
                ? _mesa_shader_stage_to_string(render->vinfo.stage) : "non-vertex");
         goto fail;
      }
      /*
       * The vertex attributes, which used to be the end of this road: a shader with a
       * [[stage_in]] input was refused by name because the contract carried no layout,
       * and that refusal is what the phone's window server ran into 120 times
       * (docs/metal.md 10.44). Now the layout is in the shape and the elements are built
       * from the module's own interface.
       *
       * The two readings of "does this stage fetch anything" are compared rather than
       * one of them trusted: NIR's inputs are what ir3 will emit fetches for, and
       * air_shader_info's table is what the elements are built from, so a disagreement
       * between them would mean an element array that does not describe the fetches --
       * and it is cheaper to say so here than to find it in a picture.
       */
      const char *vn = render->vinfo.entry_point ? render->vinfo.entry_point
                                                 : "the vertex shader";
      if (vn != NULL && strstr(vn, "downsample") != NULL) {
         static bool listed;
         if (!listed) {
            listed = true;
            fprintf(stderr, "air nir: vertex %s:\n", vn);
            nir_print_shader(vs, stderr);
            for (unsigned i = 0; i < render->vinfo.num_vertex_attributes; i++) {
               const struct air_vertex_attribute *a = &render->vinfo.vertex_attributes[i];
               if (!a->used)
                  continue;
               const struct rwa_vertex_attribute *d = &shape->vertex_attribute[a->index];
               const struct rwa_vertex_format *vf =
                  d->format ? vertex_format(d->format) : NULL;
               fprintf(stderr, "air vertex: %s attribute %u is %s (base %s) bits %u; descriptor format %u "
                       "%s delivers %s\n", vn, a->index,
                       a->type_name ? a->type_name : (a->name ? a->name : "unnamed"),
                       attribute_type_name(a->base_type), a->bit_size, d->format,
                       vf ? vf->name : "(none)",
                       vf ? attribute_type_name(vf->delivers) : "(none)");
            }
         }
      }
      unsigned fetched = 0;
      for (unsigned i = 0; i < render->vinfo.num_vertex_attributes; i++)
         fetched += render->vinfo.vertex_attributes[i].used ? 1 : 0;
      /* (hakios, air drill) and the vertex stage of that same pipeline */
      if (dump_lph) {
         fprintf(stderr, "air nir: vertex %s:\n", vn);
         nir_print_shader(vs, stderr);
      }
      /* (hakios) the uniform windows of both stages, after folding. */
      ubo_window_scan(fs, render->finfo.ubo_max);
      if (vs != NULL)
         ubo_window_scan(vs, render->vinfo.ubo_max);

      if (vertex_reads_attributes(vs) != (fetched != 0)) {
         say(why, why_size, "%s: the translated shader %s vertex attribute inputs and its "
                            "interface lists %u fetched attribute%s, and the elements are "
                            "built from the interface", vn,
             vertex_reads_attributes(vs) ? "has" : "has no", fetched,
             fetched == 1 ? "" : "s");
         goto fail;
      }
      if (fetched &&
          !build_vertex_state(&render->vinfo, shape, vn, device->screen, &render->vstate,
                              why, why_size))
         goto fail;
      /* A descriptor configuring attributes this module does not read is ignored, as
       * Metal ignores it: the module's interface decides what is fetched, and an
       * attribute nothing reads has no fetch to configure.
       */
      slot_shapes(vs, render->vert_slots, render->vert_compare_sampler);
      unsigned vtex = 0, vsamp = 0;
      count_resources(&render->vinfo, render->vert_slots, &out.vertex_buffers, &vtex, &vsamp);
      render->generated_vertex = false;
      out.generated_vertex_stage = 0;
   } else {
      /* A vertex descriptor with no vertex function is refused rather than ignored. The
       * generated stage draws this library's own quad out of this library's own buffer
       * -- that is the whole of what it is for -- so a layout for it would describe
       * memory the caller does not own, and honouring it would replace the one vertex
       * path that has 255 pixel-compared draws behind it with an untested one. In Metal
       * a pipeline with a vertexDescriptor and no vertexFunction is not a pipeline at
       * all; the generated stage is this library's own extension and keeps its own
       * vertices.
       */
      for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
         if (shape->vertex_attribute[i].format == 0)
            continue;
         say(why, why_size, "a vertex descriptor configures attribute %u and this "
                            "descriptor names no vertex function: the stage this library "
                            "would generate draws its own full-screen quad out of its own "
                            "buffer, and has no attribute to lay out", i);
         goto fail;
      }
      /* num_varyings of the fragment shader: one coordinate out of the generated stage
       * for each interpolated input the fragment shader reads, so the two stages link.
       */
      vs = quad_vertex_shader(device->nir_options, render->finfo.num_varyings);
      if (!vs) {
         say(why, why_size, "out of memory building the vertex stage");
         goto fail;
      }
      render->generated_vertex = true;
      out.vertex_buffers = 0;
      out.generated_vertex_stage = 1;
   }

   /* Compile both stages now. A failure here is a creation failure and says so; the
    * stages are linked later, at the draw.
    */
   rwa_trace("render create: fragment stage %s", render->finfo.entry_point ?
             render->finfo.entry_point : "(generated)");
   render->fs_cso = make_stage_cso(device, fs, why, why_size);
   if (!render->fs_cso)
      goto fail;
   rwa_trace("render create: vertex stage %s", vs ? (vs->info.name ? vs->info.name : "?") : "(none)");
   render->vs_cso = make_stage_cso(device, vs, why, why_size);
   /* the generated stage is standalone (not under mem_ctx); the driver has a clone, so
    * the source is this library's to free either way
    */
   if (render->generated_vertex)
      ralloc_free(vs);
   if (!render->vs_cso)
      goto fail;

   /*
    * THE BLEND STATE, which until now was the fixed one air_run draws with -- colormask
    * RGBA on render target 0 governing them all, blending off, every draw opaque. That
    * is still exactly what a shape with `color_blend_count` 0 produces, which is every
    * draw of the corpus and every one of air_metal_test's own initialisers; what is new
    * is that a shape which CARRIES Metal's blend state gets Metal's blend state, mapped
    * by the three tables above.
    *
    * It is worth saying what the old state did on the phone, because it was not a
    * refusal: CoreAnimation composites with premultiplied alpha, so a label layer whose
    * background is transparent black was drawn as OPAQUE BLACK -- every icon label in a
    * black box and the Search pill a black rectangle (docs/air.md section 5 has the
    * measurement and userland/rc.jobs.blend the greps, and the photograph is the test).
    *
    * The tables' own shape is checked first, here rather than at a draw, so that a row
    * edited by hand cannot reach a picture: the one-minus pairing, the identity of the
    * operations and the reversal of the mask nibble are all decidable in this file.
    */
   if (!blend_tables_are_shaped_right(why, why_size))
      goto fail;
   struct pipe_blend_state blend;
   if (!blend_state_from_metal(shape, device->screen, &blend, &out.blend_enabled_mask,
                               &out.color_write_masks, why, why_size))
      goto fail;
   render->blend = device->pipe->create_blend_state(device->pipe, &blend);
   rwa_trace("render create: blend %p", render->blend);
   /* The pipeline's own depth/stencil state, and it is the ZEROED one on purpose: it is
    * what a draw gets when the caller passes no rwa_depth_stencil, which is Metal's
    * state before an application has set one. depth_enabled 0 is "no test", not
    * "PIPE_FUNC_NEVER", and the difference matters -- the zeroed struct's depth_func is
    * NEVER, so a driver reading it with the test enabled would discard every fragment.
    * Every draw this library has ever made used this state, there having been no depth
    * attachment to test against.
    */
   render->dsa = device->pipe->create_depth_stencil_alpha_state(device->pipe,
      &(struct pipe_depth_stencil_alpha_state){ 0 });
   rwa_trace("render create: depth/stencil %p", render->dsa);
   /*
    * clip_halfz, because Metal's NDC z runs from 0 at the near plane to 1 at the far
    * one where Gallium's default is OpenGL's [-1, 1]. It is what decides what a window
    * depth IS: under halfz the viewport above puts clip z = 0 at znear, which is what
    * rwa_draw's depth_range promises, and the generated vertex stage's quad has clip
    * z = 0.
    *
    * It is set only for a pipeline that HAS a depth attachment, and that is a deliberate
    * containment rather than a conviction. Metal's convention is Metal's whether a pass
    * tests depth or not, and a pipeline without a depth attachment is observably
    * identical either way -- the viewport transform is the same code, so a fragment's
    * [[position]].z is the same number, and the only thing halfz changes is which
    * primitives the clipper keeps. But that one thing is a risk I cannot measure from
    * here: 253 of Apple's fragment shaders are compared pixel for pixel on the Adreno
    * through this exact rasterizer state, and their quad sits at clip z = 0, which under
    * halfz is exactly ON the near plane rather than in the middle of the range. If a6xx
    * clipped a primitive on that boundary, every one of those draws would stop drawing.
    * So the proven path keeps the state it was proven with, and the new one gets the
    * convention it needs; if the depth draw comes back having drawn nothing at all, this
    * boundary is the first thing to look at (docs/metal.md 10.30).
    */
   /*
    * `multisample` is set from the pass's own sample count, and what it actually
    * decides on this GPU is worth saying because it is almost nothing: freedreno reads
    * it in one place, fd6_rasterizer.cc, to pick RECTANGULAR over BRESENHAM line
    * rasterisation. Sample coverage itself comes from the framebuffer's sample count,
    * which freedreno computes off the attachments (fd_set_framebuffer_state ->
    * util_framebuffer_get_num_samples) and emits with emit_msaa. So this bit is the
    * honest state for a multisample pass and not the thing that turns multisampling on.
    */
   render->rast = device->pipe->create_rasterizer_state(device->pipe,
      &(struct pipe_rasterizer_state){
         .cull_face = PIPE_FACE_NONE, .half_pixel_center = 1, .bottom_edge_rule = 1,
         /* (hakios, metal 176) ONE PIXEL WIDE, BECAUSE ZERO IS NOT "THE DEFAULT".
          *
          * CoreAnimation strokes the border of a Control Center module, the frame of an
          * App Library folder and a hairline in a glyph cache with MTLPrimitiveTypeLine --
          * 82 of the draws in one Control Center capture, every one of them labelled
          * ...TcmaA2LlnXhf, "Lln" for line. panfrost programs the line width constant from
          * this field (pan_cmdstream.h: cfg.constant = points ? point_size : line_width),
          * and a zeroed pipe_rasterizer_state leaves it at 0.0, so the hardware drew each
          * segment with a width of nothing and the panel showed a dashed rim. Metal has no
          * line width of its own -- a Metal line is one pixel -- so one is the answer for
          * every draw, and point_size gets its 1.0 for the same reason.
          */
         .line_width = 1.0f, .point_size = 1.0f,
         .depth_clip_near = 1, .depth_clip_far = 1, .clip_halfz = zs_format != 0,
         .multisample = samples > 1,
         /* Metal's default scissor is the whole attachment, and the encoder here never
          * sets one: enabling the stage with the full rectangle is the same rule, and it
          * replaces whatever a zeroed pipe_scissor_state would clamp the draws to. */
         .scissor = 1 });
   rwa_trace("render create: fixed state %p %p %p", render->blend, render->dsa, render->rast);
   if (!render->blend || !render->dsa || !render->rast) {
      say(why, why_size, "%s would not make the fixed render state", rwa_device_name(device));
      goto fail;
   }

   /*
    * The quad and its one vec4 attribute, built for BOTH paths -- and the "both" is the
    * whole point, paid for on the device.
    *
    * A supplied vertex shader reads no attributes (refused above if it did), so it has
    * no use for a vertex buffer, and binding none looks like the tidy thing to do. It is
    * not: freedreno dereferences the bound vertex-element state with no NULL check at
    * all. fd6_emit_3d_state's FD6_GROUP_VTXSTATE case is
    *
    *     state = fd6_vertex_stateobj(ctx->vtx.vtx)->stateobj;
    *
    * and `stateobj` sits at offset 0x208 of that struct -- pipe[32] is 0x180,
    * strides[32] takes it to 0x200, num_elements to 0x204 and the pointer aligns to
    * 0x208. Binding NULL therefore faults at exactly 0x208, which is where every draw
    * with a supplied vertex shader died on the Adreno while the generated stage drew
    * correctly. softpipe tolerates it, so no test on this machine could have caught it.
    *
    * So both paths now take the same vertex state, the one the generated stage has
    * already drawn with on the device: the shader module is then the only thing that
    * differs between a proven draw and a new one. An attribute the vertex shader never
    * declares is simply never fetched into a register -- ir3 emits fetches for the
    * inputs the shader has -- which is the ordinary case of a GL program with more
    * arrays enabled than it reads.
    */
   /*
    * ... and a stage that FETCHES ATTRIBUTES gets the elements the descriptor describes
    * instead, in driver_location order, which is what build_vertex_state above is for.
    * The quad is still made: a function-constant-gated attribute the descriptor leaves
    * unconfigured is fetched from it at stride 0 rather than from an empty VFD slot,
    * and the generated stage and every attribute-less vertex module still draw with it.
    */
   render->velem = render->vstate.count
      ? device->pipe->create_vertex_elements_state(device->pipe, render->vstate.count,
                                                   render->vstate.element)
      : device->pipe->create_vertex_elements_state(device->pipe, 1,
           &(struct pipe_vertex_element){
              .src_offset = 0, .src_stride = 16, .vertex_buffer_index = 0,
              .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT });
   rwa_trace("render create: vertex elements %p (%u)", render->velem, render->vstate.count);
   render->vbuf = pipe_buffer_create(device->screen, PIPE_BIND_VERTEX_BUFFER,
                                     PIPE_USAGE_DEFAULT, sizeof(rwa_quad_verts));
   if (!render->velem || !render->vbuf) {
      say(why, why_size, "%s would not make the quad a draw covers the attachment with",
          rwa_device_name(device));
      goto fail;
   }
   pipe_buffer_write(device->pipe, render->vbuf, 0, sizeof(rwa_quad_verts),
                     rwa_quad_verts);

   /* What the layout became, for a driver that has to fill the stream slots and for a
    * caller that wants to compare the mapping with the shader's own interface rather
    * than trust it (air_metal.h).
    */
   out.vertex_attribute_count = render->vstate.count;
   for (unsigned i = 0; i < render->vstate.count &&
                        i < ARRAY_SIZE(out.vertex_attribute_index); i++)
      out.vertex_attribute_index[i] = render->vstate.attribute[i];
   out.vertex_streams = render->vstate.stream_count;
   out.vertex_stream_mask = render->vstate.stream_mask;

   /* And which buffer indices of each stage are ARGUMENT BUFFERS. Metal's one table per
    * stage now holds three things -- a stream, an argument and a set -- and a driver
    * that could not tell them apart would hand a set's buffer to a shader expecting a
    * constant block. A set at an index the vertex descriptor also fetches from is
    * refused below for the same reason an argument at one is.
    */
   const char *fn = render->finfo.entry_point ? render->finfo.entry_point
                                             : "the fragment function";
   const char *vn = render->vinfo.entry_point ? render->vinfo.entry_point
                                              : "the vertex function";
   if (argbuf_mask_of(&render->finfo, fn, &out.fragment_argbuf_mask, why, why_size) != 0)
      goto fail;
   if (!render->generated_vertex &&
       argbuf_mask_of(&render->vinfo, vn, &out.vertex_argbuf_mask, why, why_size) != 0)
      goto fail;
   if (out.vertex_argbuf_mask & out.vertex_stream_mask) {
      unsigned both = out.vertex_argbuf_mask & out.vertex_stream_mask;

      say(why, why_size, "the vertex descriptor fetches attributes from buffer index %u "
                         "and %s declares an argument buffer there: Metal has one table "
                         "behind -setVertexBuffer:offset:atIndex: and an index is either "
                         "a stream or a set", ffs(both) - 1, vn);
      goto fail;
   }

   if (info)
      *info = out;
   rwa_trace("render create: done %s/%s", fn, vn);
   return render;

fail:
   rwa_trace("render create: failed: %s", why ? why : "(no reason)");
   rwa_render_destroy(render);
   return NULL;
}

void
rwa_render_destroy(struct rwa_render *render)
{
   if (!render)
      return;
   RWA_LOCK(render->device);
   struct pipe_context *pipe = render->device->pipe;

   /* Unbound before deleted, each of them, for the reason delete_compute_state and
    * rwa_sampler_destroy give: a Gallium context holds a pointer to the state bound in
    * it, and softpipe's delete is a plain FREE, so a state deleted while bound leaves
    * the context holding freed memory until something is bound over it.
    */
   if (render->vs_cso) {
      pipe->bind_vs_state(pipe, NULL);
      render->device->bound.vs = NULL;
      pipe->delete_vs_state(pipe, render->vs_cso);
   }
   if (render->fs_cso) {
      pipe->bind_fs_state(pipe, NULL);
      render->device->bound.fs = NULL;
      pipe->delete_fs_state(pipe, render->fs_cso);
   }
   if (render->blend) {
      pipe->bind_blend_state(pipe, NULL);
      render->device->bound.blend = NULL;
      pipe->delete_blend_state(pipe, render->blend);
   }
   if (render->dsa) {
      pipe->bind_depth_stencil_alpha_state(pipe, NULL);
      render->device->bound.dsa = NULL;
      pipe->delete_depth_stencil_alpha_state(pipe, render->dsa);
   }
   if (render->rast) {
      pipe->bind_rasterizer_state(pipe, NULL);
      render->device->bound.rast = NULL;
      pipe->delete_rasterizer_state(pipe, render->rast);
   }
   if (render->velem) {
      /* Unbound before deleted, and the vertex buffer unbound with it: the context holds
       * a reference of its own to whatever is bound there (set_vertex_buffers took it),
       * and a draw does not clear it afterwards, so this is where it goes.
       */
      pipe->bind_vertex_elements_state(pipe, NULL);
      pipe->set_vertex_buffers(pipe, 0, NULL);
      render->device->bound.velem = NULL;
      render->device->bound.vb_valid = false;
      render->device->bound.vb_count = 0;
      memset(render->device->bound.vb_res, 0, sizeof(render->device->bound.vb_res));
      memset(render->device->bound.vb_off, 0, sizeof(render->device->bound.vb_off));
      pipe->delete_vertex_elements_state(pipe, render->velem);
   }
   if (render->vbuf)
      pipe_resource_reference(&render->vbuf, NULL);

   for (unsigned i = 0; i < RWA_MAX_TEXTURES; i++) {
      if (render->frag_own_sampler[i]) {
         rwa_forget_samplers_of(render->device, render->frag_own_sampler[i]);
         pipe->delete_sampler_state(pipe, render->frag_own_sampler[i]);
      }
      if (render->vert_own_sampler[i]) {
         rwa_forget_samplers_of(render->device, render->vert_own_sampler[i]);
         pipe->delete_sampler_state(pipe, render->vert_own_sampler[i]);
      }
   }

   ralloc_free(render->mem_ctx);
   free(render);
}

/*
 * Whether one attachment of a pass has the shape the pipeline was compiled for, in the
 * two ways that are not its pixel format.
 *
 * Metal spells "more than one sample" twice -- in the texture's TYPE
 * (MTLTextureType2DMultisample) and in its sampleCount -- and requires the pipeline's
 * sampleCount to be the attachment's. Both are checked, in both directions: a
 * multisample texture in a one-sample pass and a plain 2D texture in a multisample pass
 * are each a descriptor that disagrees with itself, and neither can be honoured by
 * halves. Gallium gives no second opinion to fall back on here, because a framebuffer's
 * sample count IS the attachment's resource's (util_framebuffer_get_num_samples): a
 * mismatch would silently become whatever the first attachment happened to be.
 */
static bool
attachment_shape_fits(const struct rwa_texture *t, unsigned samples, const char *what,
                      char *why, size_t why_size)
{
   unsigned want_type = samples > 1 ? RWA_TYPE_2D_MULTISAMPLE : RWA_TYPE_2D;
   if (t->shape.type != want_type) {
      say(why, why_size, "%s is a %s and a pass of %u sample%s per pixel renders into a %s",
          what, texture_type_name(t->shape.type), samples, samples == 1 ? "" : "s",
          texture_type_name(want_type));
      return false;
   }
   unsigned have = t->res->nr_samples > 1 ? t->res->nr_samples : 1;
   if (have != samples) {
      say(why, why_size, "%s has %u sample%s per pixel and the pipeline was made for %u",
          what, have, have == 1 ? "" : "s", samples);
      return false;
   }
   return true;
}

/* (hakios, metal 345) THE AIR TIMERS TOO. Four clock_gettime per draw, and the sums that
 * go with them, ran whether or not anything printed -- at a thousand draws a frame that is
 * thousands of calls a frame, measuring a draw that was never asked about. One getenv, and
 * the four calls happen only when RWA_TIME asked for them.
 */
/*
 * (gl1158) RWA_FBFETCHPROBE: the labels whose tile-buffer contents decide the
 * transparency question.  Fixed slots, so a label can never be dropped because
 * other labels claimed the table first (gl1157's 16-slot table was already
 * full from the boot-time draws when the capture started).
 */
static int
rwa_fbprobe_key(const char *tag)
{
   static const char *const names[] = {
      "PBGRAXm_BvcmA2Xhf",
      "PBGRAXm_TimgBvcmA2Xhf_Isup",
      "PBGRAXm_TimgA2Xhf_Ixrg",
      "PBGRAXm_A2Xhf",
      "PBGRAXm_TimgBdsoA2Xhfn_Isrc",
      "PBGRAXm_TcimBdsoA2Xhf_Ialp",
      "PBGRAXm_TbdsA2Xhf_Isup_IsrcM1",
      "PBGRAXm_TimgA2S1Xhf_IsrcM0",
   };

   if (tag == NULL)
      return -1;
   for (int i = 0; i < (int) (sizeof(names) / sizeof(names[0])); i++) {
      if (strstr(tag, names[i]) != NULL)
         return i;
   }
   return -1;
}

/*
 * (gl1159) the rectangle a draw's vertices cover, in target pixels.  The old
 * probe read the target's centre 32x32, which misses a small panel (Control
 * Center's 197x435, 207x459 cards): their pre/post centre values were identical.
 * This walks the position attribute (vertex element 0) of the draw's stream,
 * the way the air box probe does, and prefers the draw's own rectangle.
 */
static bool
rwa_fbprobe_box(const struct rwa_draw *draw, const struct rwa_vertex_state *vst,
                unsigned w, unsigned h, unsigned *bx, unsigned *by,
                unsigned *bw, unsigned *bh)
{
   if (vst == NULL || vst->count == 0 || draw->vertex_streams == NULL ||
       draw->vertex_count == 0 || vst->element[0].src_stride < 8)
      return false;
   const struct pipe_vertex_element *e0 = &vst->element[0];
   unsigned bi = e0->vertex_buffer_index;
   if (bi >= RWA_MAX_VERTEX_BUFFERS || !(vst->stream_mask & (1u << bi)) ||
       draw->vertex_stream_count <= bi || draw->vertex_streams[bi].buffer == NULL)
      return false;
   const struct rwa_vertex_stream *vs = &draw->vertex_streams[bi];
   size_t have = rwa_buffer_size(vs->buffer);
   size_t stride = e0->src_stride;
   size_t baseoff = vs->offset + e0->src_offset;
   if (baseoff >= have || stride > have - baseoff)
      return false;
   const uint8_t *base = rwa_buffer_map(vs->buffer) + baseoff;
   const uint8_t *ib = draw->index_buffer != NULL ? rwa_buffer_map(draw->index_buffer) : NULL;
   unsigned isz = draw->index_type == 1 ? 4 : 2;
   unsigned n = MIN2(draw->vertex_count, 256u);
   float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
   unsigned used = 0;

   for (unsigned v = 0; v < n; v++) {
      unsigned long long idx = v;
      if (ib != NULL) {
         size_t ioff = draw->index_buffer_offset + (size_t) v * isz;
         if (ioff + isz > rwa_buffer_size(draw->index_buffer))
            break;
         idx = isz == 4 ? ((const uint32_t *) (ib + ioff))[0]
                        : ((const uint16_t *) (ib + ioff))[0];
         idx += (unsigned long long) (int64_t) draw->base_vertex;
      } else {
         idx += draw->vertex_start;
      }
      if (idx > (have - baseoff) / stride || (size_t) idx * stride + 8 > have - baseoff)
         continue;
      const float *pv = (const float *) (base + (size_t) idx * stride);
      if (!(pv[0] == pv[0]) || !(pv[1] == pv[1]) ||
          fabsf(pv[0]) > 1e6f || fabsf(pv[1]) > 1e6f)
         continue;
      mnx = MIN2(mnx, pv[0]); mxx = MAX2(mxx, pv[0]);
      mny = MIN2(mny, pv[1]); mxy = MAX2(mxy, pv[1]);
      used++;
   }
   if (used < 3 || !(mxx > mnx) || !(mxy > mny))
      return false;
   /* CA's vertex positions are normally pixels; accept NDC as well */
   if (mnx >= -1.001f && mxx <= 1.001f && mny >= -1.001f && mxy <= 1.001f) {
      float x0 = (mnx + 1.0f) * 0.5f * (float) w;
      float x1 = (mxx + 1.0f) * 0.5f * (float) w;
      float y0 = (mny + 1.0f) * 0.5f * (float) h;
      float y1 = (mxy + 1.0f) * 0.5f * (float) h;
      mnx = MIN2(x0, x1); mxx = MAX2(x0, x1);
      mny = MIN2(y0, y1); mxy = MAX2(y0, y1);
   }
   float fx0 = MAX2(0.0f, floorf(mnx)), fy0 = MAX2(0.0f, floorf(mny));
   float fx1 = MIN2((float) w, ceilf(mxx)), fy1 = MIN2((float) h, ceilf(mxy));
   if (fx1 - fx0 < 4.0f || fy1 - fy0 < 4.0f)
      return false;
   *bx = (unsigned) fx0; *by = (unsigned) fy0;
   *bw = (unsigned) (fx1 - fx0); *bh = (unsigned) (fy1 - fy0);
   return true;
}

static void
rwa_fbprobe_read(const struct rwa_draw *draw, const struct rwa_vertex_state *vst,
                 unsigned w, unsigned h, const char *tag, const char *phase)
{
   unsigned bx = 0, by = 0, bw = 0, bh = 0;
   bool have_box = rwa_fbprobe_box(draw, vst, w, h, &bx, &by, &bw, &bh);

   for (unsigned fbt = 0; fbt < draw->color_count && fbt < 2; fbt++) {
      struct rwa_texture *fbrt = draw->color[fbt];
      unsigned tw, th, sx, sy, sw, sh;
      size_t npix;
      uint8_t *fbpx;
      unsigned fborg[3], fbsz[3];
      char fbwhy[120] = { 0 };
      unsigned long long sr = 0, sg = 0, sb = 0, sa = 0, nz = 0;
      unsigned long long zero = 0, low = 0, opa = 0;
      unsigned long long red = 0, purered = 0, mag = 0, pmag = 0, purple = 0, grn = 0;
      unsigned maxa = 0, mina = 255;

      if (fbrt == NULL || fbrt->shape.pixel_format != 80 ||
          fbrt->shape.width < 1000 || fbrt->shape.height < 1000)
         continue;
      tw = fbrt->shape.width;
      th = fbrt->shape.height;
      if (have_box && bw <= tw && bh <= th) {
         if ((size_t) bw * bh > (size_t) 512 * 512) {
            sw = MIN2(bw, 128u);
            sh = MIN2(bh, 128u);
            sx = bx + (bw - sw) / 2;
            sy = by + (bh - sh) / 2;
         } else {
            sw = bw; sh = bh; sx = bx; sy = by;
         }
      } else {
         sw = MIN2(tw, 32u);
         sh = MIN2(th, 32u);
         sx = tw / 2 - sw / 2;
         sy = th / 2 - sh / 2;
      }
      if (sw == 0 || sh == 0)
         continue;
      npix = (size_t) sw * sh;
      fbpx = malloc(npix * 4);
      if (fbpx == NULL)
         continue;
      fborg[0] = sx; fborg[1] = sy; fborg[2] = 0;
      fbsz[0] = sw; fbsz[1] = sh; fbsz[2] = 1;
      if (rwa_texture_read(fbrt, 0, 0, fborg, fbsz, fbpx, 0, fbwhy,
                           sizeof(fbwhy)) != 0) {
         fprintf(stderr, "air fbprobe %s: pid=%d %s rt%u %ux%u read refused: %s\n",
                 phase, (int) getpid(), tag, fbt, tw, th, fbwhy);
         free(fbpx);
         continue;
      }
      for (size_t k = 0; k < npix; k++) {
         uint8_t b = fbpx[k * 4 + 0], g = fbpx[k * 4 + 1];
         uint8_t r = fbpx[k * 4 + 2], a = fbpx[k * 4 + 3];

         sb += b; sg += g; sr += r; sa += a;
         if (a > maxa) maxa = a;
         if (a < mina) mina = a;
         if (a == 0) zero++;
         if (a < 250) low++;
         if (a == 255) opa++;
         if (r >= 200 && g <= 60 && b <= 60) red++;
         if (r >= 250 && g <= 5 && b <= 5) purered++;
         if (r >= 250 && b >= 100 && g <= 60) mag++;
         if (r >= 250 && b >= 250 && g <= 5) pmag++;
         /* gl1168: purple marker (1,0,0.5,1) and green marker (0,1,0,1) */
         if (r >= 245 && g <= 8 && b >= 110 && b <= 150) purple++;
         if (r <= 8 && g >= 245 && b <= 8) grn++;
         if (b || g || r || a) nz++;
      }
      fprintf(stderr, "air fbprobe %s: pid=%d %s rt%u fmt %u %ux%u box %ux%u+%u+%u sample %ux%u+%u+%u: mean b %llu g %llu r %llu a %llu mina %u maxa %u zero %llu low %llu opa %llu red %llu purered %llu mag %llu pmag %llu purple %llu grn %llu nz %llu/%zu\n",
              phase, (int) getpid(), tag, fbt, fbrt->shape.pixel_format, tw, th,
              bw, bh, bx, by, sw, sh, sx, sy, sb / npix, sg / npix, sr / npix,
              sa / npix, mina, maxa, zero, low, opa, red, purered, mag, pmag, purple, grn, nz, npix);
      free(fbpx);
   }
}

/* (gl1189) animation-end probe: print the first vertex of the static
 * Control Center fills (A2Xhf / A2S1Xhf) and its element bytes, so the
 * vertex colour (half4 alpha) of the full-screen A2Xhf draws is visible. */
static void
rwa_late_vcol_log(const struct rwa_draw *draw, const struct rwa_vertex_state *vst,
                  const char *tag)
{
   if (tag == NULL || vst == NULL || draw->vertex_streams == NULL || vst->count == 0)
      return;
   if (!strstr(tag, "A2Xhf") && !strstr(tag, "A2S1Xhf") &&
       !strstr(tag, "A2Xhfn") && !strstr(tag, "A2S1Xhfn"))
      return;
   unsigned bi = vst->element[0].vertex_buffer_index;
   if (bi >= RWA_MAX_VERTEX_BUFFERS || bi >= draw->vertex_stream_count)
      return;
   const struct rwa_vertex_stream *s = &draw->vertex_streams[bi];
   if (s->buffer == NULL)
      return;
   const uint8_t *raw = rwa_buffer_map(s->buffer);
   if (raw == NULL)
      return;
   const uint8_t *base = raw + s->offset;
   unsigned stride = vst->stride[bi];
   int idx = (int) draw->vertex_start;
   if (draw->index_buffer != NULL) {
      const uint8_t *ibuf = rwa_buffer_map(draw->index_buffer);
      if (ibuf == NULL)
         return;
      ibuf += draw->index_buffer_offset;
      if (draw->index_type == 1) {
         uint32_t v32;
         memcpy(&v32, ibuf, 4);
         idx = (int) v32;
      } else {
         uint16_t v16;
         memcpy(&v16, ibuf, 2);
         idx = (int) v16;
      }
      idx += draw->base_vertex;
   }
   if (idx < 0)
      return;
   size_t off = (size_t) idx * stride;
   if (off >= s->buffer->size)
      return;
   const uint8_t *vp = base + off;
   fprintf(stderr, "air latevtx: pid=%d tag=%s idx=%d elem=%u",
           (int) getpid(), tag, idx, vst->count);
   for (unsigned e = 0; e < vst->count && e < 4; e++) {
      unsigned eo = vst->element[e].src_offset;
      fprintf(stderr, " e%u f%u o%u:", e, (unsigned) vst->element[e].src_format, eo);
      for (unsigned k = 0; k < 8; k++) {
         if (s->offset + off + eo + k < s->buffer->size && eo + k < stride)
            fprintf(stderr, "%02x", vp[eo + k]);
         else
            fprintf(stderr, "..");
      }
   }
   fprintf(stderr, "\n");
}

/*
 * (gl1171) RWA_FBFETCHPROBE: the full-screen backdrop (Control Center,
 * Today View, App Library, the Reduce Transparency fill) is built on a small
 * target: Tds8A2Xhf_Isrc downsamples the display into 64x128, Tida/Tmpc/Tc33
 * filter it with framebuffer fetch (`_Idst`), and TimgA2Xhf_IsrcCcl
 * composites that texture over the display.  Read one small BGRA8 target or
 * sampled texture and print its BGRA mean, alpha range and zero/low/opaque
 * counts, so a filter that loses alpha is visible where it occurs.
 */
static const char *const rwa_smallprobe_names[] = {
   "Tds8A2Xhf_Isrc", "Tds4A2Xhf_Isrc", "TidaA2Xhf_Isrc",
   "TmpcA2Xhf_Idst", "Tc33A2Xhf_Idst", "Tc3bA2Xhf_Idst", "Tc4bA2Xhf_Idst",
   "TmapA2Xhf",
};

static int
rwa_smallprobe_chain(const char *tag)
{
   if (tag == NULL)
      return -1;
   for (unsigned i = 0; i < sizeof(rwa_smallprobe_names) / sizeof(rwa_smallprobe_names[0]); i++)
      if (strstr(tag, rwa_smallprobe_names[i]) != NULL)
         return (int) i;
   return -1;
}

static void
rwa_chaindraw_log(const char *tag, const struct rwa_draw *draw,
                  const struct rwa_vertex_state *vst, unsigned w, unsigned h)
{
   static unsigned total;
   static unsigned vshown[9];
   static unsigned vtotal;
   static const struct rwa_texture *slot_tgt[9];
   const struct rwa_texture *t3 = NULL;
   const float *u2 = NULL, *u3 = NULL;
   int cslot = rwa_smallprobe_chain(tag);
   unsigned slot = cslot >= 0 ? (unsigned) cslot : 8u;
   unsigned match = 0;

   if (tag == NULL || total >= 240)
      return;
   total++;
   if (draw->fragment.textures != NULL && draw->fragment.texture_count > 3)
      t3 = draw->fragment.textures[3];
   for (unsigned k = 0; k < 9; k++)
      if (t3 != NULL && slot_tgt[k] == t3)
         match |= 1u << k;
   if (t3 != NULL && draw->color_count > 0 && t3 == draw->color[0])
      match |= 1u << 9;
   fprintf(stderr, "air chaindraw: pid=%d tag=%s target %ux%u prim %u verts %u base %d inst %u idx %s",
           (int) getpid(), tag, w, h, draw->primitive, draw->vertex_count,
           draw->base_vertex, draw->instance_count ? draw->instance_count : 1,
           draw->index_buffer ? "yes" : "no");
   if (draw->scissor != NULL)
      fprintf(stderr, " scissor %d,%d,%d,%d", draw->scissor[0], draw->scissor[1],
              draw->scissor[2], draw->scissor[3]);
   else
      fprintf(stderr, " scissor none");
   fprintf(stderr, " elements %u", vst != NULL ? vst->count : 0);
   for (unsigned e = 0; vst != NULL && e < vst->count && e < 4; e++) {
      fprintf(stderr, " [%u buf %u off %u fmt %u stride %u]", e,
              vst->element[e].vertex_buffer_index, vst->element[e].src_offset,
              vst->element[e].src_format, vst->element[e].src_stride);
   }
   fprintf(stderr, " tgt %p t3 %p t3match 0x%x\n", (void *) (draw->color_count ? draw->color[0] : NULL),
           (void *) t3, match);
   if (t3 != NULL) {
      fprintf(stderr, "air chaindraw: pid=%d tag=%s textures", (int) getpid(), tag);
      for (unsigned ti = 0; ti < draw->fragment.texture_count && ti < 4; ti++)
         fprintf(stderr, " t%u %p", ti, (void *) draw->fragment.textures[ti]);
      fprintf(stderr, "\n");
   }
   if (vst != NULL && draw->vertex_streams != NULL) {
      for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
         const struct rwa_vertex_stream *s;
         const float *f;

         if (!(vst->stream_mask & (1u << k)) || k >= draw->vertex_stream_count)
            continue;
         s = &draw->vertex_streams[k];
         if (s->buffer == NULL)
            continue;
         f = (const float *) (rwa_buffer_map(s->buffer) + s->offset);
         if (f != NULL)
            fprintf(stderr, "air chaindraw: pid=%d tag=%s stream %u off %zu stride %u bytes %u: "
                    "%g %g %g %g | %g %g %g %g | %g %g %g %g\n",
                    (int) getpid(), tag, k, s->offset, vst->stride[k], vst->bytes[k],
                    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
         break;
      }
   }
   if (draw->vertex_buffer_table != NULL) {
      for (unsigned b = 0; b < draw->vertex_buffer_table_count && b < 6; b++) {
         const struct rwa_buffer_bind *bind = &draw->vertex_buffer_table[b];
         const float *u;

         if (bind->buffer == NULL || (vst != NULL && (vst->stream_mask & (1u << b))))
            continue;
         u = (const float *) (rwa_buffer_map(bind->buffer) + bind->offset);
         if (u == NULL)
            continue;
         if (b == 2) {
            u2 = u;
            fprintf(stderr, "air chaindraw: pid=%d tag=%s varg 2 off %zu: %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g\n",
                    (int) getpid(), tag, bind->offset,
                    u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                    u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
         } else if (b == 3) {
            u3 = u;
            fprintf(stderr, "air chaindraw: pid=%d tag=%s varg 3 off %zu: %g %g %g %g | %g %g %g %g\n",
                    (int) getpid(), tag, bind->offset,
                    u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7]);
         } else {
            fprintf(stderr, "air chaindraw: pid=%d tag=%s varg %u off %zu: %g %g %g %g | %g %g %g %g\n",
                    (int) getpid(), tag, b, bind->offset,
                    u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7]);
         }
      }
   }
   if ((vshown[slot] < 8 || h >= 128) && vtotal < 120 && vst != NULL &&
       vst->count > 0 && draw->vertex_streams != NULL && u2 != NULL &&
       vst->element[0].src_format == 16) {
      unsigned bi = vst->element[0].vertex_buffer_index;

      if (bi < RWA_MAX_VERTEX_BUFFERS && bi < draw->vertex_stream_count &&
          (vst->stream_mask & (1u << bi)) && draw->vertex_streams[bi].buffer != NULL) {
         const struct rwa_vertex_stream *s = &draw->vertex_streams[bi];
         const uint8_t *raw = rwa_buffer_map(s->buffer);
         const uint8_t *base = raw != NULL ? raw + s->offset : NULL;
         unsigned stride = vst->stride[bi];
         unsigned e0off = vst->element[0].src_offset;
         bool has_uv = vst->count > 1 && vst->element[1].src_format == 14;
         unsigned e1off = has_uv ? vst->element[1].src_offset : 0;
         const uint8_t *ibuf = NULL;
         unsigned isz = draw->index_type == 1 ? 4 : 2;
         unsigned nshow = draw->vertex_count < 6 ? draw->vertex_count : 6;

         if (base != NULL) {
            if (draw->index_buffer != NULL)
               ibuf = rwa_buffer_map(draw->index_buffer) + draw->index_buffer_offset;
            vshown[slot]++;
            vtotal++;
            for (unsigned k = 0; k < nshow; k++) {
               int idx = (int) draw->vertex_start + (int) k;
               const uint8_t *vp;
               float p[4] = { 0 }, uv[2] = { 0 }, nx, ny, tu = 0, tv = 0;

               if (ibuf != NULL) {
                  if (isz == 4) {
                     memcpy(&idx, ibuf + (size_t) k * 4, 4);
                  } else {
                     uint16_t v16;
                     memcpy(&v16, ibuf + (size_t) k * 2, 2);
                     idx = v16;
                  }
                  idx += draw->base_vertex;
               }
               if (idx < 0)
                  continue;
               vp = base + (size_t) idx * stride;
               memcpy(p, vp + e0off, sizeof(p));
               if (has_uv)
                  memcpy(uv, vp + e1off, sizeof(uv));
               nx = u2[0] * p[0] + u2[4] * p[1] + u2[8] * p[2] + u2[12] * p[3];
               ny = u2[1] * p[0] + u2[5] * p[1] + u2[9] * p[2] + u2[13] * p[3];
               if (has_uv) {
                  tu = u3 ? u3[0] * uv[0] + u3[2] : uv[0];
                  tv = u3 ? u3[1] * uv[1] + u3[3] : uv[1];
               }
               fprintf(stderr, "air chaindraw: pid=%d tag=%s vtx %u idx %d pos %g,%g,%g,%g uv %g,%g ndc %g,%g uvT %g,%g\n",
                       (int) getpid(), tag, k, idx, p[0], p[1], p[2], p[3], uv[0], uv[1],
                       nx, ny, tu, tv);
            }
         }
      }
   }
   if (slot < 9)
      slot_tgt[slot] = draw->color_count ? draw->color[0] : NULL;
}

static void
rwa_smallprobe_read(const struct rwa_texture *t, const char *phase,
                    const char *tag, const char *what)
{
   unsigned tw, th, org[3], sz[3];
   char why[96] = { 0 };
   uint8_t *px;
   size_t npix;
   unsigned long long sb = 0, sg = 0, sr = 0, sa = 0, nz = 0;
   unsigned long long zero = 0, low = 0, opa = 0;
   unsigned long long occ = 0;
   unsigned x0 = 0xffffffffu, x1 = 0, y0 = 0xffffffffu, y1 = 0;
   unsigned mina = 255, maxa = 0;

   if (t == NULL || t->shape.pixel_format != 80 || t->shape.width == 0 ||
       t->shape.height == 0 || t->shape.width > 256 || t->shape.height > 256)
      return;
   tw = t->shape.width; th = t->shape.height;
   npix = (size_t) tw * th;
   px = malloc(npix * 4);
   if (px == NULL)
      return;
   org[0] = 0; org[1] = 0; org[2] = 0;
   sz[0] = tw; sz[1] = th; sz[2] = 1;
   if (rwa_texture_read((struct rwa_texture *) t, 0, 0, org, sz, px, 0, why,
                        sizeof(why)) != 0) {
      fprintf(stderr, "air smallprobe %s: pid=%d tag=%s %s %ux%u read refused: %s\n",
              phase, (int) getpid(), tag, what, tw, th, why);
      free(px);
      return;
   }
   for (size_t k = 0; k < npix; k++) {
      uint8_t b = px[k * 4 + 0], g = px[k * 4 + 1];
      uint8_t r = px[k * 4 + 2], a = px[k * 4 + 3];

      sb += b; sg += g; sr += r; sa += a;
      if (a < mina) mina = a;
      if (a > maxa) maxa = a;
      if (a == 0) zero++;
      if (a < 250) low++;
      if (a == 255) opa++;
      if (b || g || r || a) {
         unsigned x = (unsigned) (k % tw), y = (unsigned) (k / tw);
         unsigned gx = tw > 1 ? (x * 8) / tw : 0, gy = th > 1 ? (y * 8) / th : 0;

         nz++;
         if (x < x0) x0 = x;
         if (x > x1) x1 = x;
         if (y < y0) y0 = y;
         if (y > y1) y1 = y;
         if (gx > 7) gx = 7;
         if (gy > 7) gy = 7;
         occ |= 1ull << (gy * 8 + gx);
      }
   }
   if (nz)
      fprintf(stderr, "air smallprobe %s: pid=%d tag=%s %s %ux%u fmt 80: mean b %llu g %llu r %llu a %llu mina %u maxa %u zero %llu low %llu opa %llu nz %llu/%zu bbox %u,%u-%u,%u occ %016llx\n",
              phase, (int) getpid(), tag, what, tw, th, sb / npix, sg / npix, sr / npix,
              sa / npix, mina, maxa, zero, low, opa, nz, npix, x0, y0, x1, y1, occ);
   else
      fprintf(stderr, "air smallprobe %s: pid=%d tag=%s %s %ux%u fmt 80: mean b %llu g %llu r %llu a %llu mina %u maxa %u zero %llu low %llu opa %llu nz %llu/%zu bbox none occ %016llx\n",
              phase, (int) getpid(), tag, what, tw, th, sb / npix, sg / npix, sr / npix,
              sa / npix, mina, maxa, zero, low, opa, nz, npix, occ);
   free(px);
}

/*
 * (gl1160) the first draw whose output carries RWA_FETCHZERO's pure red.  Only
 * framebuffer-fetch draws that read rt0 can have their fetch output rewritten
 * to red; the first one to show red pixels is the draw whose fetch read an
 * alpha below 0.5.  Both attachments are measured (TimgA2S1Xhf_IsrcM0 reads rt0
 * and writes rt1), each in the draw's box, capped at 128x128 at its centre.
 * Stops after the first hit, so the whole run adds no reads once found.
 */
struct rwa_fbprobe_fr {
   bool ok;
   unsigned sx, sy, sw, sh, tw, th, mina, maxa, fbt;
   unsigned long long sb, sg, sr, sa, zero, low, opa, red, purered, mag, pmag, purple, grn, nz, npix;
};

static int rwa_fbpre_done;
static bool rwa_fbpre_have;
static struct rwa_fbprobe_fr rwa_fbpre_saved[2];

static void
rwa_fbprobe_firstred_sample(const struct rwa_draw *draw,
                            const struct rwa_vertex_state *vst,
                            unsigned w, unsigned h,
                            struct rwa_fbprobe_fr st[2],
                            unsigned *out_bx, unsigned *out_by,
                            unsigned *out_bw, unsigned *out_bh)
{
   unsigned bx = 0, by = 0, bw = 0, bh = 0;
   bool have_box = rwa_fbprobe_box(draw, vst, w, h, &bx, &by, &bw, &bh);

   memset(st, 0, sizeof(struct rwa_fbprobe_fr) * 2);
   *out_bx = bx; *out_by = by; *out_bw = bw; *out_bh = bh;
   for (unsigned fbt = 0; fbt < draw->color_count && fbt < 2; fbt++) {
      struct rwa_texture *fbrt = draw->color[fbt];
      unsigned tw, th, sx, sy, sw, sh;
      unsigned fborg[3], fbsz[3];
      char fbwhy[120] = { 0 };
      uint8_t *px;
      size_t npix;

      if (fbrt == NULL || fbrt->shape.pixel_format != 80 ||
          fbrt->shape.width < 1000 || fbrt->shape.height < 1000)
         continue;
      tw = fbrt->shape.width; th = fbrt->shape.height;
      if (have_box && bw <= tw && bh <= th) {
         if ((size_t) bw * bh > (size_t) 128 * 128) {
            sw = MIN2(bw, 128u); sh = MIN2(bh, 128u);
            sx = bx + (bw - sw) / 2; sy = by + (bh - sh) / 2;
         } else {
            sw = bw; sh = bh; sx = bx; sy = by;
         }
      } else {
         sw = MIN2(tw, 64u); sh = MIN2(th, 64u);
         sx = tw / 2 - sw / 2; sy = th / 2 - sh / 2;
      }
      if (!sw || !sh)
         continue;
      npix = (size_t) sw * sh;
      px = malloc(npix * 4);
      if (px == NULL)
         continue;
      fborg[0] = sx; fborg[1] = sy; fborg[2] = 0;
      fbsz[0] = sw; fbsz[1] = sh; fbsz[2] = 1;
      if (rwa_texture_read(fbrt, 0, 0, fborg, fbsz, px, 0, fbwhy,
                           sizeof(fbwhy)) != 0) {
         free(px);
         continue;
      }
      st[fbt].ok = true; st[fbt].fbt = fbt; st[fbt].tw = tw; st[fbt].th = th;
      st[fbt].sx = sx; st[fbt].sy = sy; st[fbt].sw = sw; st[fbt].sh = sh;
      st[fbt].npix = npix; st[fbt].mina = 255;
      for (size_t k = 0; k < npix; k++) {
         uint8_t b = px[k * 4 + 0], g = px[k * 4 + 1];
         uint8_t r = px[k * 4 + 2], a = px[k * 4 + 3];

         st[fbt].sb += b; st[fbt].sg += g; st[fbt].sr += r; st[fbt].sa += a;
         if (a < st[fbt].mina) st[fbt].mina = a;
         if (a > st[fbt].maxa) st[fbt].maxa = a;
         if (a == 0) st[fbt].zero++;
         if (a < 250) st[fbt].low++;
         if (a == 255) st[fbt].opa++;
         if (r >= 200 && g <= 60 && b <= 60) st[fbt].red++;
         if (r >= 250 && g <= 5 && b <= 5) st[fbt].purered++;
         if (r >= 250 && b >= 100 && g <= 60) st[fbt].mag++;
         if (r >= 250 && b >= 250 && g <= 5) st[fbt].pmag++;
         if (r >= 245 && g <= 8 && b >= 110 && b <= 150) st[fbt].purple++;
         if (r <= 8 && g >= 245 && b <= 8) st[fbt].grn++;
         if (b || g || r || a) st[fbt].nz++;
      }
      free(px);
   }
}

static void
rwa_fbprobe_print_fr(const char *what, const char *tag, const struct rwa_fbprobe_fr *st,
                     unsigned bx, unsigned by, unsigned bw, unsigned bh, bool box_ok)
{
   fprintf(stderr, "air fbprobe %s: pid=%d %s rt%u tgt %ux%u box %ux%u+%u+%u sample %ux%u+%u+%u: mean b %llu g %llu r %llu a %llu mina %u maxa %u zero %llu low %llu opa %llu red %llu purered %llu mag %llu pmag %llu purple %llu grn %llu nz %llu/%llu\n",
           what, (int) getpid(), tag, st->fbt, st->tw, st->th,
           box_ok ? bw : 0, box_ok ? bh : 0,
           box_ok ? bx : 0, box_ok ? by : 0, st->sw, st->sh, st->sx, st->sy,
           st->sb / st->npix, st->sg / st->npix, st->sr / st->npix,
           st->sa / st->npix, st->mina, st->maxa, st->zero, st->low,
           st->opa, st->red, st->purered, st->mag, st->pmag, st->purple, st->grn, st->nz, st->npix);
}

/*
 * (gl1165) one independent pre/post sample for each of the two TcimBvcm
 * materials that read rt0: TcimBvcmA2Xhf_Icir and TcimBvcmA2Xhf_Isup.  Unlike
 * firstred this runs once per material whatever its colours look like, so the
 * log shows whether Isup's fetch also reads zero and what Icir writes when the
 * fetched RGB is kept instead of being replaced by the marker.
 */
static int rwa_tcim_pre_done[2];
static int rwa_tcim_post_done[2];
static struct rwa_fbprobe_fr rwa_tcim_saved[2][2];
static unsigned rwa_tcim_box[2][4];
static bool rwa_tcim_have_box[2];

static int
rwa_tcim_slot(const char *tag)
{
   if (tag == NULL)
      return -1;
   if (strstr(tag, "TcimBvcmA2Xhf_Icir") != NULL)
      return 0;
   if (strstr(tag, "TcimBvcmA2Xhf_Isup") != NULL)
      return 1;
   return -1;
}

/* (gl1161) the same region BEFORE the draw, saved for the first red draw */
static void
rwa_fbprobe_firstred_pre(const struct rwa_draw *draw,
                         const struct rwa_vertex_state *vst,
                         unsigned w, unsigned h)
{
   unsigned bx = 0, by = 0, bw = 0, bh = 0;
   int tcim = rwa_tcim_slot(getenv("RWA_DRAW_TAG"));

   rwa_fbpre_have = false;
   if (getenv("RWA_FBFETCHPROBE") == NULL ||
       draw == NULL || draw->color_count == 0 || draw->color[0] == NULL)
      return;
   if (!rwa_fbpre_done) {
      rwa_fbprobe_firstred_sample(draw, vst, w, h, rwa_fbpre_saved, &bx, &by, &bw, &bh);
      rwa_fbpre_have = rwa_fbpre_saved[0].ok || rwa_fbpre_saved[1].ok;
   }
   if (tcim >= 0 && !rwa_tcim_pre_done[tcim]) {
      rwa_fbprobe_firstred_sample(draw, vst, w, h, rwa_tcim_saved[tcim],
                                  &bx, &by, &bw, &bh);
      if (rwa_tcim_saved[tcim][0].ok || rwa_tcim_saved[tcim][1].ok) {
         rwa_tcim_pre_done[tcim] = 1;
         rwa_tcim_box[tcim][0] = bx; rwa_tcim_box[tcim][1] = by;
         rwa_tcim_box[tcim][2] = bw; rwa_tcim_box[tcim][3] = bh;
         rwa_tcim_have_box[tcim] = (bw > 0 && bh > 0);
      }
   }
}

static void
rwa_fbprobe_firstred(const struct rwa_draw *draw, const struct rwa_vertex_state *vst,
                     unsigned w, unsigned h)
{
   unsigned bx = 0, by = 0, bw = 0, bh = 0;
   struct rwa_fbprobe_fr st[2];
   bool hit = false;
   const char *tag;
   int tcim;

   if (getenv("RWA_FBFETCHPROBE") == NULL)
      return;
   tag = getenv("RWA_DRAW_TAG");
   if (tag == NULL)
      tag = "-";
   tcim = rwa_tcim_slot(tag);
   if (tcim >= 0 && rwa_tcim_pre_done[tcim] && !rwa_tcim_post_done[tcim]) {
      rwa_fbprobe_firstred_sample(draw, vst, w, h, st, &bx, &by, &bw, &bh);
      rwa_tcim_post_done[tcim] = 1;
      for (unsigned fbt = 0; fbt < 2; fbt++)
         if (rwa_tcim_saved[tcim][fbt].ok)
            rwa_fbprobe_print_fr("firstprobe pre", tag, &rwa_tcim_saved[tcim][fbt],
                                 rwa_tcim_box[tcim][0], rwa_tcim_box[tcim][1],
                                 rwa_tcim_box[tcim][2], rwa_tcim_box[tcim][3],
                                 rwa_tcim_have_box[tcim]);
      for (unsigned fbt = 0; fbt < 2; fbt++)
         if (st[fbt].ok)
            rwa_fbprobe_print_fr("firstprobe post", tag, &st[fbt], bx, by, bw, bh,
                                 bw > 0 && bh > 0);
   }
   if (rwa_fbpre_done)
      return;
   rwa_fbprobe_firstred_sample(draw, vst, w, h, st, &bx, &by, &bw, &bh);
   for (unsigned fbt = 0; fbt < 2; fbt++) {
      /* gl1163/gl1164/gl1168: only a pure magenta fetch.a==0 marker this very
       * draw created (pre had none).  mag also counts normal purple UI glyphs
       * (r>=250, g<=60, b>=100) without fetch.a==0, so use pmag. */
      if (!st[fbt].ok || st[fbt].pmag == 0)
         continue;
      if (!rwa_fbpre_saved[fbt].ok || rwa_fbpre_saved[fbt].pmag != 0)
         continue;
      hit = true;
   }
   if (!hit)
      return;
   rwa_fbpre_done = 1;
   if (rwa_fbpre_have) {
      for (unsigned fbt = 0; fbt < 2; fbt++)
         if (rwa_fbpre_saved[fbt].ok)
            rwa_fbprobe_print_fr("firstred pre", tag, &rwa_fbpre_saved[fbt],
                                 bx, by, bw, bh, true);
   }
   for (unsigned fbt = 0; fbt < 2; fbt++)
      if (st[fbt].ok)
         rwa_fbprobe_print_fr("firstred post", tag, &st[fbt], bx, by, bw, bh, true);
   rwa_fbpre_have = false;
}

static bool
air_time_on(void)
{
   static int on = -1;

   if (on < 0)
      on = RWA_ENV("RWA_TIME");
   return on != 0;
}

int
rwa_render_draw(struct rwa_render *render, const struct rwa_draw *draw,
                char *why, size_t why_size)
{
   RWA_LOCK(render->device);
   struct rwa_device *device = render->device;
   struct pipe_context *pipe = device->pipe;
   struct timespec t_begin, t_pre, t_vbo, t_end;

   if (air_time_on())
      clock_gettime(CLOCK_MONOTONIC, &t_begin);
   const char *fname = render->finfo.entry_point ? render->finfo.entry_point
                                                 : "the fragment shader";

   if (!draw) {
      say(why, why_size, "a draw with no description");
      return -1;
   }
   rwa_trace("draw begin: %s colours %u depth %d prim %u verts %u", fname, draw->color_count,
             draw->depth ? 1 : 0, draw->primitive, draw->vertex_count);
   /* The attachments of the pass must be the attachments the pipeline was compiled for:
    * Metal requires the render pass descriptor's colour formats to match the pipeline
    * state's, and a fragment shader writing a colour a different format would read back
    * as the right bits the wrong way.
    */
   if (draw->color_count != render->shape.color_count) {
      say(why, why_size, "drawn into %u colour attachments and the pipeline was made for "
                         "%u", draw->color_count, render->shape.color_count);
      return -1;
   }
   /* And the depth attachment either is there or is not, on both sides. Metal requires
    * the pass's formats to be the pipeline's; a pass with a depth texture the pipeline
    * knows nothing of would be tested against state the pipeline was not compiled with,
    * and a pipeline made for depth drawn without one would quietly do no test -- which
    * is the failure that reads as "depth testing does not work here".
    */
   unsigned zs_format = render->shape.depth_format ? render->shape.depth_format
                                                   : render->shape.stencil_format;
   if (!!draw->depth != !!zs_format) {
      say(why, why_size, "%s and %s", draw->depth ? "the pass has a depth attachment"
                                                  : "the pass has no depth attachment",
          zs_format ? "the pipeline was made with one" : "the pipeline was made without one");
      return -1;
   }

   enum mesa_prim prim;
   if (!mesa_prim_from_metal(draw->primitive, &prim, why, why_size))
      return -1;
   if (draw->vertex_count == 0) {
      /* A draw of no vertices is the quad trap from the other side: it rasterises
       * nothing and leaves every attachment as it was, which reads like a shader that
       * stored nothing rather than like a draw that never ran.
       */
      say(why, why_size, "a draw of no vertices, which would leave every attachment as it "
                         "is");
      return -1;
   }

   /*
    * Indexed or not, and everything the index buffer has to satisfy before a draw is
    * made of it. rwa_draw's comment carries the reasons; this is the order they are
    * checked in, which is cheapest-and-most-wrong first: the type decides the size, the
    * size decides whether the offset converts to Gallium's element start at all, and
    * only then is it worth reading the indices.
    *
    * `index_size` 0 below means "not indexed" exactly as it does in pipe_draw_info, so
    * the draw at the bottom reads one field and not a flag plus a field.
    */
   unsigned index_size = 0, index_start = 0;
   unsigned min_index = draw->vertex_start;
   unsigned max_index = draw->vertex_start + draw->vertex_count - 1;
   if (!draw->index_buffer) {
      /* Metal's non-indexed forms have no baseVertex and no index type or offset to
       * give. A caller that filled one in asked for something -drawPrimitives: cannot
       * express -- or is a driver whose copy of this struct is a different shape, which
       * is the same sentence and the more likely one.
       */
      if (draw->base_vertex != 0 || draw->index_type != 0 ||
          draw->index_buffer_offset != 0) {
         say(why, why_size, "a draw with no index buffer, and a base vertex of %d, index "
                            "type %u and index buffer offset %zu: -drawPrimitives: has "
                            "none of the three", draw->base_vertex, draw->index_type,
             draw->index_buffer_offset);
         return -1;
      }
      if (render->generated_vertex && draw->vertex_start + draw->vertex_count > 4) {
         say(why, why_size, "vertices %u..%u of the generated full-screen quad, which has "
                            "four (0..3)", draw->vertex_start,
             draw->vertex_start + draw->vertex_count - 1);
         return -1;
      }
   } else {
      if (draw->vertex_start != 0) {
         say(why, why_size, "an indexed draw starting at vertex %u: Metal's indexed draws "
                            "have no vertexStart, and where the indices start is the index "
                            "buffer offset", draw->vertex_start);
         return -1;
      }
      if (!index_size_from_metal(draw->index_type, &index_size, why, why_size))
         return -1;
      /* Apple's own rule, in Apple's own words in MTLRenderCommandEncoder.h:
       * "indexBufferOffset must be a multiple of the index size". Gallium counts the
       * start in elements, so this division is the whole of the conversion and it has to
       * be exact.
       */
      if (draw->index_buffer_offset % index_size != 0) {
         say(why, why_size, "an index buffer offset of %zu bytes with %s, whose indices "
                            "are %u bytes each: Metal requires the offset to be a "
                            "multiple of the index size", draw->index_buffer_offset,
             index_type_name(draw->index_type), index_size);
         return -1;
      }
      size_t need = draw->index_buffer_offset + (size_t)draw->vertex_count * index_size;
      size_t have = rwa_buffer_size(draw->index_buffer);
      if (need > have) {
         /* Not a formality: past the end, softpipe reads index 0 instead ("if the index
          * buffer would overflow we return index 0", draw_private.h's DRAW_GET_IDX) and
          * a6xx clamps the draw against max_indices computed from the resource's width.
          * Both of those are a picture, and neither is the one that was asked for.
          */
         say(why, why_size, "%u indices of %u bytes at offset %zu want %zu bytes of an "
                            "index buffer that holds %zu", draw->vertex_count, index_size,
             draw->index_buffer_offset, need, have);
         return -1;
      }
      index_start = (unsigned)(draw->index_buffer_offset / index_size);
      index_range((const uint8_t *)rwa_buffer_map(draw->index_buffer) +
                  draw->index_buffer_offset, draw->vertex_count, index_size, &min_index,
                  &max_index);
      /* The generated vertex stage's own quad has four corners and this library owns the
       * buffer they are in, so an index past it is not the application's mistake to make
       * -- it is a fetch outside a resource of ours, and both back ends answer one with
       * a vertex rather than an error. This is the indexed form of the vertex_start
       * check above, with base_vertex where Metal puts it.
       */
      if (render->generated_vertex) {
         int64_t low = (int64_t)min_index + draw->base_vertex;
         int64_t high = (int64_t)max_index + draw->base_vertex;
         if (low < 0 || high > 3) {
            say(why, why_size, "indices %u..%u and a base vertex of %d, which is vertices "
                               "%lld..%lld of the generated full-screen quad, and it has "
                               "four (0..3)", min_index, max_index, draw->base_vertex,
                (long long)low, (long long)high);
            return -1;
         }
      }
   }
   /* Metal's instanceCount, with zero read as one: see rwa_draw. An instance count of
    * one is what every draw this library made before this field existed asked for, and
    * what Metal's non-instanced forms mean.
    */
   unsigned instances = draw->instance_count ? draw->instance_count : 1;

   /*
    * THE VERTEX STREAMS, checked here -- before a surface or a binding is made, so a
    * refusal costs nothing to undo -- and bound further down with the elements.
    *
    * This runs only for a pipeline whose vertex stage fetches attributes. Every other
    * draw binds the library's own quad at slot 0, exactly as it did before the layout
    * existed, and passes nothing here.
    */
   const struct rwa_vertex_state *vst = &render->vstate;
   int64_t low_vertex = (int64_t)min_index + (index_size ? draw->base_vertex : 0);
   int64_t high_vertex = (int64_t)max_index + (index_size ? draw->base_vertex : 0);
   for (unsigned k = 0; vst->count && k < RWA_MAX_VERTEX_BUFFERS; k++) {
      if (!(vst->stream_mask & (1u << k)))
         continue;
      const struct rwa_vertex_stream *s =
         k < draw->vertex_stream_count && draw->vertex_streams ? &draw->vertex_streams[k]
                                                               : NULL;
      if (!s || !s->buffer) {
         say(why, why_size, "the vertex descriptor fetches from buffer index %u and "
                            "nothing is bound there (the draw covers %u stream slot%s): "
                            "the fetch would read whatever that slot held", k,
             draw->vertex_stream_count, draw->vertex_stream_count == 1 ? "" : "s");
         return -1;
      }
      size_t have = rwa_buffer_size(s->buffer);
      if (s->offset > have) {
         say(why, why_size, "vertex stream %u is bound at offset %zu of a buffer that "
                            "holds %zu bytes", k, s->offset, have);
         return -1;
      }
      /* The element this draw's last vertex reads, against what is left of the buffer.
       * Only a PER-VERTEX stream is bounded this way: which element an instanced stream
       * reads is the hardware's arithmetic over the base instance and the divisor, and a
       * bound computed from the wrong formula would refuse legal draws (air_metal.h).
       */
      if (!(vst->per_vertex & (1u << k)))
         continue;
      int64_t first = (int64_t)s->offset + (int64_t)vst->stride[k] * low_vertex;
      if (first < 0) {
         say(why, why_size, "vertex %lld of stream %u is %lld bytes before the start of "
                            "its buffer: a base vertex of %d at a stride of %u",
             (long long)low_vertex, k, (long long)-first, draw->base_vertex,
             vst->stride[k]);
         return -1;
      }
      size_t need = (size_t)((int64_t)s->offset +
                             (int64_t)vst->stride[k] * high_vertex) + vst->bytes[k];
      if (need > have) {
         say(why, why_size, "vertex %lld of stream %u ends %zu bytes into a buffer that "
                            "holds %zu: %u attribute byte%s at a stride of %u from offset "
                            "%zu", (long long)high_vertex, k, need, have, vst->bytes[k],
             vst->bytes[k] == 1 ? "" : "s", vst->stride[k], s->offset);
         return -1;
      }
   }

   /* Each colour attachment: a 2D texture, made as a render target, of the format the
    * pipeline was compiled for, and all the same size -- one render pass has one size.
    */
   unsigned samples = render->shape.sample_count ? render->shape.sample_count : 1;
   unsigned w = 0, h = 0;
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *t = draw->color ? draw->color[i] : NULL;
      char what[48];
      if (!t) {
         say(why, why_size, "colour attachment %u is not a texture", i);
         return -1;
      }
      snprintf(what, sizeof(what), "colour attachment %u", i);
      if (!attachment_shape_fits(t, samples, what, why, why_size))
         return -1;
      if (!(t->res->bind & PIPE_BIND_RENDER_TARGET)) {
         say(why, why_size, "colour attachment %u (%s) was made without "
                            "MTLTextureUsageRenderTarget", i, t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != render->shape.color_format[i]) {
         say(why, why_size, "colour attachment %u is pixel format %u and the pipeline's "
                            "attachment %u is %u", i, t->shape.pixel_format, i,
             render->shape.color_format[i]);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (i == 0) {
         w = tw;
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "colour attachment %u is %ux%u and attachment 0 is %ux%u", i,
             tw, th, w, h);
         return -1;
      }
   }

   /* The depth/stencil attachment, by the same checks and one more: it is the only
    * attachment whose format decides which Gallium binding it needed, so a texture made
    * without MTLTextureUsageRenderTarget has no PIPE_BIND_DEPTH_STENCIL and could not be
    * a zsbuf at all.
    */
   if (draw->depth) {
      struct rwa_texture *t = draw->depth;
      if (!attachment_shape_fits(t, samples, "the depth attachment", why, why_size))
         return -1;
      if (!format_is_depth_stencil(t->res->format)) {
         say(why, why_size, "the depth attachment is %s, which is a colour format",
             t->format_name);
         return -1;
      }
      if (t->shape.pixel_format != zs_format) {
         say(why, why_size, "the depth attachment is pixel format %u and the pipeline's is "
                            "%u", t->shape.pixel_format, zs_format);
         return -1;
      }
      if (!(t->res->bind & PIPE_BIND_DEPTH_STENCIL)) {
         say(why, why_size, "the depth attachment (%s) was made without "
                            "MTLTextureUsageRenderTarget, so the GPU was never told it "
                            "could be drawn into", t->format_name);
         return -1;
      }
      unsigned tw = t->shape.width;
      unsigned th = t->shape.height ? t->shape.height : 1;
      if (draw->color_count == 0) {
         w = tw;        /* a depth-only pass: the depth attachment is the pass's size */
         h = th;
      } else if (tw != w || th != h) {
         say(why, why_size, "the depth attachment is %ux%u and colour attachment 0 is %ux%u",
             tw, th, w, h);
         return -1;
      }
   }


   /* Everything each stage declares has to be bound, the same check a dispatch makes. */
   if (check_bindings(&render->finfo, render->frag_slots, &draw->fragment,
                      draw->fragment_buffer_table, draw->fragment_buffer_table_count, fname, why,
                      why_size) != 0)
      return -1;
   const char *vname = NULL;
   if (!render->generated_vertex) {
      vname = render->vinfo.entry_point ? render->vinfo.entry_point : "the vertex shader";
      if (check_bindings(&render->vinfo, render->vert_slots, &draw->vertex,
                         draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname, why,
                         why_size) != 0)
         return -1;
   }

   /* The framebuffer, from the caller's own textures. create_surface wants a context,
    * so it is a draw-time cost and not a pipeline one, and it is released again below
    * before the caller may destroy the textures under it.
    */
   struct pipe_surface *surf[PIPE_MAX_COLOR_BUFS] = { 0 };
   struct pipe_surface *zsurf = NULL;
   /* pipe_framebuffer_state.samples is filled in although nothing here reads it: both
    * drivers take the pass's sample count off the attachments instead
    * (util_framebuffer_get_num_samples ignores this field whenever there is one), and a
    * field left at zero that happens to mean "one sample" is a thing to be found out by
    * the next driver rather than by this comment.
    */
   struct pipe_framebuffer_state fb = { .width = w, .height = h,
                                        .nr_cbufs = draw->color_count,
                                        .samples = samples };
   for (unsigned i = 0; i < draw->color_count; i++) {
      struct rwa_texture *target = draw->color[i];

      if (target->surface == NULL)
         target->surface = pipe->create_surface(pipe, target->res,
            &(struct pipe_surface){ .format = target->res->format });
      surf[i] = target->surface;
      if (!surf[i]) {
         say(why, why_size, "%s would not make a render surface of colour attachment %u",
             rwa_device_name(device), i);
         for (unsigned j = 0; j < i; j++)
            pipe->surface_destroy(pipe, surf[j]);
         return -1;
      }
      fb.cbufs[i] = surf[i];
   }
   if (draw->depth) {
      if (draw->depth->surface == NULL)
         draw->depth->surface = pipe->create_surface(pipe, draw->depth->res,
            &(struct pipe_surface){ .format = draw->depth->res->format });
      zsurf = draw->depth->surface;
      if (!zsurf) {
         say(why, why_size, "%s would not make a render surface of the depth attachment",
             rwa_device_name(device));
         for (unsigned j = 0; j < draw->color_count; j++)
            pipe->surface_destroy(pipe, surf[j]);
         return -1;
      }
      fb.zsbuf = zsurf;
   }
   /* (gl1155, gl1156, gl1157, gl1158) RWA_FBFETCHPROBE: read the colour targets'
    * memory BEFORE and AFTER each of the key draws (a framebuffer-fetch draw,
    * the A2Xhf background fills and the two-attachment chain), centre 32x32 of
    * rt0/rt1.  Fixed key table (rwa_fbprobe_key), once per second per label,
    * so the boot-time draws cannot fill the table; not limited to fbfetch
    * draws, so A2Xhf and TimgA2Xhf_Ixrg are measured too.  The draw's shader is
    * left alone.  The post read (after draw_vbo) shows what the draw wrote;
    * with RWA_FETCHDBG the Bvcm output encodes fetch.a in blue: 0 -> black,
    * 1 -> blue.
    */
   if (draw->color_count > 0 && draw->color[0] != NULL &&
       getenv("RWA_FBFETCHPROBE") != NULL) {
      static time_t fbprobe_pre_last[8];
      const char *fbptag = getenv("RWA_DRAW_TAG");
      int fbkey = rwa_fbprobe_key(fbptag);
      time_t now_fbprobe = time(NULL);

      if (fbkey >= 0 && fbprobe_pre_last[fbkey] != now_fbprobe) {
         fbprobe_pre_last[fbkey] = now_fbprobe;
         rwa_fbprobe_read(draw, vst, w, h, fbptag, "pre");
      }
   }
   /* (gl1170) RWA_BGPROBE: the whole-screen background (Control Center, Today
    * View, App Library, the opaque fill Reduce Transparency substitutes for a
    * backdrop) is not one of the eight fixed fbprobe labels.  For every draw
    * on a display-sized BGRA8 target whose own vertex box covers at least 30%
    * of the target -- and, once per label within a second, when no box can be
    * read -- print the label, box, pipeline shape and the target's rt0/rt1
    * before and after the draw.  Only inside RWA_FBFETCHPROBE (mtl_fbprobe);
    * no state change and at most 6 draws a second, 400 in all.
    */
   bool bgprobe_do = false;
   bool chainprobe_do = false;
   const char *bgprobe_tag = NULL;
   const char *chainprobe_tag = NULL;
   /* (gl1189) animation-end probe: Control Center's backdrop is re-rendered
    * by TimgA2Xhf_IsrcCcl every animation frame, then the static pass covers
    * the display with A2Xhf / attachment_clear and framebuffer-fetch
    * materials (TimgA2Xhfn_Isrc / TmuaA2Xhfn_*) and no Ccl backdrop remains.
    * Its own budget, because gl1170's bgprobe budget of 400 is spent before
    * the animation ends. */
   if (draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 &&
       draw->color[0]->shape.width >= 1000 && draw->color[0]->shape.height >= 2000 &&
       getenv("RWA_FBFETCHPROBE") != NULL) {
      static time_t late_sec;
      static unsigned late_in_sec, late_total;
      const char *ltag = getenv("RWA_DRAW_TAG");
      bool late_want = ltag != NULL &&
         (strstr(ltag, "PBGRAXm_A2Xhf") != NULL || strstr(ltag, "PBGRABsovXm_A2Xhf") != NULL ||
          strstr(ltag, "TatcA2S1Xhf") != NULL || strstr(ltag, "TimgA2Xhfn") != NULL ||
          strstr(ltag, "TmuaA2Xhfn") != NULL || strstr(ltag, "TimgA2S1Xhfn") != NULL ||
          strstr(ltag, "TmuaA2S1Xhfn") != NULL || strstr(ltag, "TimgBdsoA2Xhfn") != NULL ||
          strstr(ltag, "TimgA2Xhf_IsrcCcl") != NULL ||
          strstr(ltag, "TimgA2S1Xhf_IsrcCcl") != NULL);
      time_t now_late = time(NULL);
      if (now_late != late_sec) {
         late_sec = now_late;
         late_in_sec = 0;
      }
      if (late_want && !bgprobe_do && late_in_sec < 80 && late_total < 1500) {
         const struct rwa_color_blend *lb =
            render->shape.color_blend_count > 0 ? &render->shape.color_blend[0] : NULL;

         late_in_sec++;
         late_total++;
         bgprobe_do = true;
         bgprobe_tag = ltag;
         fprintf(stderr, "air lateprobe: pid=%d tag=%s entry %s wm %u blend %u fb %#x fmt %u target %ux%u\n",
                 (int) getpid(), ltag,
                 render->finfo.entry_point ? render->finfo.entry_point : "-",
                 lb ? lb->write_mask : 0, lb ? lb->blending_enabled : 0,
                 render->finfo.fbfetch_targets, render->shape.color_format[0], w, h);
         rwa_late_vcol_log(draw, vst, ltag);
         rwa_fbprobe_read(draw, vst, w, h, ltag, "bgpre");
      }
   }
   if (draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 &&
       draw->color[0]->shape.width >= 1000 && draw->color[0]->shape.height >= 2000 &&
       getenv("RWA_FBFETCHPROBE") != NULL) {
      static time_t bgprobe_sec;
      static unsigned bgprobe_in_sec, bgprobe_total;
      static char bgprobe_seen[6][64];
      static unsigned bgprobe_seen_n;
      time_t now_bg = time(NULL);
      unsigned bx = 0, by = 0, bw = 0, bh = 0;
      bool box_ok = rwa_fbprobe_box(draw, vst, w, h, &bx, &by, &bw, &bh);
      const char *btag = getenv("RWA_DRAW_TAG");
      unsigned area_pct = 0;
      bool want = false;

      if (btag == NULL)
         btag = "-";
      if (now_bg != bgprobe_sec) {
         bgprobe_sec = now_bg;
         bgprobe_in_sec = 0;
         bgprobe_seen_n = 0;
      }
      if (box_ok)
         area_pct = (unsigned) ((unsigned long long) bw * bh * 100 /
                                ((unsigned long long) w * h));
      if (box_ok && area_pct >= 30)
         want = true;
      else if (!box_ok && bgprobe_seen_n < 6) {
         unsigned k;

         for (k = 0; k < bgprobe_seen_n; k++)
            if (strncmp(bgprobe_seen[k], btag, sizeof(bgprobe_seen[0])) == 0)
               break;
         if (k == bgprobe_seen_n) {
            snprintf(bgprobe_seen[bgprobe_seen_n], sizeof(bgprobe_seen[0]), "%s", btag);
            bgprobe_seen_n++;
            want = true;
         }
      }
      if (want && bgprobe_in_sec < 6 && bgprobe_total < 400) {
         const struct rwa_color_blend *bgb =
            render->shape.color_blend_count > 0 ? &render->shape.color_blend[0] : NULL;
         const struct rwa_color_blend *bg1 =
            render->shape.color_blend_count > 1 ? &render->shape.color_blend[1] : NULL;
         char bgt[160] = "";
         unsigned bgat = 0;

         bgprobe_do = true;
         bgprobe_tag = btag;
         bgprobe_in_sec++;
         bgprobe_total++;
         for (unsigned t = 0; t < draw->fragment.texture_count && t < 4; t++) {
            const struct rwa_texture *tx = draw->fragment.textures != NULL
                                              ? draw->fragment.textures[t] : NULL;

            if (tx == NULL)
               continue;
            bgat += snprintf(bgt + bgat, sizeof(bgt) - bgat, "%s%u:%ux%u/%u",
                             bgat ? " " : "", t, tx->shape.width, tx->shape.height,
                             (unsigned) tx->shape.pixel_format);
            if (bgat >= sizeof(bgt))
               bgat = sizeof(bgt) - 1;
         }
         fprintf(stderr, "air bgprobe: pid=%d %s rt %u wm %u/%u blend %u/%u fb %#x colors %u fmt %u/%u target %ux%u box %ux%u+%u+%u area %u%% clear %d entry %s%s%s\n",
                 (int) getpid(), btag, w, bgb ? bgb->write_mask : 0,
                 bg1 ? bg1->write_mask : 0, bgb ? bgb->blending_enabled : 0,
                 bg1 ? bg1->blending_enabled : 0, render->finfo.fbfetch_targets,
                 render->shape.color_count, render->shape.color_format[0],
                 render->shape.color_count > 1 ? render->shape.color_format[1] : 0,
                 w, h, bw, bh, bx, by, area_pct, draw->clear_color != NULL,
                 render->finfo.entry_point ? render->finfo.entry_point : "-",
                 bgt[0] ? ", tex " : "", bgt);
         rwa_fbprobe_read(draw, vst, w, h, btag, "bgpre");
      }
   }
   /* (gl1171) RWA_FBFETCHPROBE: the small-target backdrop filter chain. */
   if (draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 &&
       draw->color[0]->shape.width <= 256 && draw->color[0]->shape.height <= 256 &&
       getenv("RWA_FBFETCHPROBE") != NULL) {
      static time_t chainprobe_sec[8];
      static unsigned chainprobe_total;
      const char *ctag = getenv("RWA_DRAW_TAG");
      int cslot = rwa_smallprobe_chain(ctag);
      time_t now_chain = time(NULL);

      if (cslot >= 0 && chainprobe_sec[cslot] != now_chain && chainprobe_total < 300) {
         chainprobe_sec[cslot] = now_chain;
         chainprobe_total++;
         chainprobe_do = true;
         chainprobe_tag = ctag;
         rwa_chaindraw_log(ctag, draw, vst, w, h);
         rwa_smallprobe_read(draw->color[0], "pre", ctag, "rt0");
         if (draw->fragment.textures != NULL && draw->fragment.texture_count > 3) {
            const struct rwa_texture *tx = draw->fragment.textures[3];

            if (tx != NULL && tx->shape.pixel_format == 80 &&
                tx->shape.width > 0 && tx->shape.width <= 256 &&
                tx->shape.height > 0 && tx->shape.height <= 256)
               rwa_smallprobe_read(tx, "pre", ctag, "in3");
         }
      }
   }
   /* (gl1171) RWA_FBFETCHPROBE: the texture the full-screen backdrop samples. */
   if (draw->color_count > 0 && draw->color[0] != NULL && w >= 1000 && h >= 1000 &&
       getenv("RWA_FBFETCHPROBE") != NULL && draw->fragment.textures != NULL) {
      const char *sttag = getenv("RWA_DRAW_TAG");

      if (sttag != NULL && strstr(sttag, "TimgA2Xhf_IsrcCcl") != NULL) {
         static time_t smalltex_sec;
         static unsigned smalltex_total;
         time_t now_smalltex = time(NULL);

         if (smalltex_sec != now_smalltex && smalltex_total < 120) {
            smalltex_sec = now_smalltex;
            smalltex_total++;
            rwa_chaindraw_log(sttag, draw, vst, w, h);
            for (unsigned ti = 0; ti < draw->fragment.texture_count && ti < 4; ti++) {
               const struct rwa_texture *tx = draw->fragment.textures[ti];

               if (tx != NULL && tx->shape.pixel_format == 80 &&
                   tx->shape.width > 0 && tx->shape.width <= 256 &&
                   tx->shape.height > 0 && tx->shape.height <= 256) {
                  char what[16];

                  snprintf(what, sizeof(what), "tex%u", ti);
                  rwa_smallprobe_read(tx, "pre", sttag, what);
               }
            }
         }
      }
   }
   /* (gl1161) save the target region before an fb&1 draw for firstred pre/post */
   if (draw->color_count > 0 && draw->color[0] != NULL &&
       getenv("RWA_FBFETCHPROBE") != NULL &&
       (render->finfo.fbfetch_targets & 1u) != 0) {
      rwa_fbprobe_firstred_pre(draw, vst, w, h);
   }
   /* (hakios, air drill) what the layer texture the composite samples actually holds, once a second: a
    * coarse grid of texels read back through the same call Metal's -getBytes: uses, with the blend state
    * of the pipeline that samples it. A transparent texture means the layer was never filled; content
    * means the sample or the blend is what loses it. Read before the framebuffer is bound, so the
    * readback cannot flush a batch this draw belongs to. */
   if (rwa_trace_on && w >= 1000 && h >= 1000 && draw->fragment.textures != NULL) {
      static time_t last_probe;
      static unsigned told_probe;
      time_t now_probe = time(NULL);

      if (now_probe != last_probe && told_probe < 12) {
         const struct rwa_texture *pt = NULL;

         for (unsigned t = 0; t < draw->fragment.texture_count && pt == NULL; t++) {
            const struct rwa_texture *cand = draw->fragment.textures[t];

            if (cand != NULL && cand->shape.width >= 64 && cand->shape.height >= 64 &&
                cand->shape.pixel_format == 80)
               pt = cand;
         }
         if (pt != NULL) {
            unsigned tw = pt->shape.width, th = pt->shape.height;
            double sum[4] = { 0, 0, 0, 0 };
            unsigned n = 0, maxa = 0;
            char rwhy[160] = { 0 };
            const struct rwa_color_blend *cb = render->shape.color_blend_count > 0
                                                  ? &render->shape.color_blend[0] : NULL;

            last_probe = now_probe;
            told_probe++;
            for (unsigned gy = 0; gy < 8; gy++) {
               for (unsigned gx = 0; gx < 8; gx++) {
                  unsigned org[3] = { (gx * tw) / 8, (gy * th) / 8, 0 };
                  unsigned size[3] = { 1, 1, 1 };
                  uint8_t px[4] = { 0, 0, 0, 0 };

                  if (rwa_texture_read((struct rwa_texture *) pt, 0, 0, org, size, px, 4,
                                       rwhy, sizeof(rwhy)) != 0)
                     break;
                  sum[0] += px[0];
                  sum[1] += px[1];
                  sum[2] += px[2];
                  sum[3] += px[3];
                  if (px[3] > maxa)
                     maxa = px[3];
                  n++;
               }
            }
            fprintf(stderr, "air texel: %ux%u fmt %u mips %u, %u texels: b %g g %g r %g a %g, "
                    "max a %u%s%s\n", tw, th, pt->shape.pixel_format, pt->shape.mip_levels, n,
                    n ? sum[0] / n : 0.0, n ? sum[1] / n : 0.0, n ? sum[2] / n : 0.0,
                    n ? sum[3] / n : 0.0, maxa, rwhy[0] ? ", read refused: " : "",
                    rwhy[0] ? rwhy : "");
            if (cb != NULL) {
               fprintf(stderr, "air blend: enabled %u, rgb %u %u op %u, alpha %u %u op %u, "
                       "write mask %#x, %u attachments\n", cb->blending_enabled,
                       cb->source_rgb_blend_factor, cb->destination_rgb_blend_factor,
                       cb->rgb_blend_operation, cb->source_alpha_blend_factor,
                       cb->destination_alpha_blend_factor, cb->alpha_blend_operation,
                       cb->write_mask, render->shape.color_count);
            }
         }
      }
   }
   {
      bool same = device->bound.fb_valid && device->bound.width == w && device->bound.height == h &&
                  device->bound.colour_count == draw->color_count &&
                  device->bound.depth == zsurf &&
                  memcmp(device->bound.colour, surf, sizeof(surf[0]) * draw->color_count) == 0;

      if (!same) {
         rwa_trace("draw: set framebuffer %ux%u colours %u", w, h, draw->color_count);
         pipe->set_framebuffer_state(pipe, &fb);
         rwa_trace("draw: framebuffer set");
         memcpy(device->bound.colour, surf, sizeof(surf[0]) * draw->color_count);
         device->bound.colour_count = draw->color_count;
         device->bound.depth = zsurf;
         device->bound.width = w;
         device->bound.height = h;
         device->bound.fb_valid = true;
      }
   }
   /* The viewport, and now its z as well. Gallium's window depth is
    * clip_z/w * scale[2] + translate[2], and with clip_halfz (the rasterizer state
    * above) the depth range [znear, zfar] is scale = zfar - znear, translate = znear --
    * which is what util_viewport_zmin_zmax reads back out of it (util/u_viewport.h, and
    * freedreno hands exactly that to GRAS_CL_Z_CLAMP). The default is { 0, 1 }, the
    * identity, which is the 1.0/0.0 every draw before depth existed used.
    */
   float znear = draw->depth_range ? draw->depth_range[0] : 0.0f;
   float zfar = draw->depth_range ? draw->depth_range[1] : 1.0f;
   /* (hakios, air drill) the first large draw's vertex data and elements: positions fetched as zero, or read with the
    * wrong stride, land outside the clip volume and every surface comes back black with one pixel at (0,0). */
   {
      static unsigned told_v;

      if (w >= 256 && h >= 256 && told_v < 3 && vst->count && draw->vertex_streams != NULL) {
         for (unsigned k = 0; k < vst->stream_count && k < RWA_MAX_VERTEX_BUFFERS; k++) {
            if (!(vst->stream_mask & (1u << k)) || draw->vertex_streams[k].buffer == NULL)
               continue;
            const uint8_t *base = rwa_buffer_map(draw->vertex_streams[k].buffer);
            const float *f = base != NULL ? (const float *) (base + draw->vertex_streams[k].offset) : NULL;

            told_v++;
            if (f != NULL) {
               fprintf(stderr, "air draw vertices: stream %u stride %u bytes %u offset %u; first 12 floats "
                       "%g %g %g %g | %g %g %g %g | %g %g %g %g\n", k, vst->stride[k], vst->bytes[k],
                       (unsigned) draw->vertex_streams[k].offset, f[0], f[1], f[2], f[3], f[4], f[5],
                       f[6], f[7], f[8], f[9], f[10], f[11]);
            } else {
               fprintf(stderr, "air draw vertices: stream %u has no mapping\n", k);
            }
            for (unsigned e = 0; e < vst->count && e < 4; e++) {
               fprintf(stderr, "air draw element %u: buffer %u offset %u format %u\n", e,
                       vst->element[e].vertex_buffer_index, vst->element[e].src_offset,
                       vst->element[e].src_format);
            }
            /* (hakios, air drill) the buffer ARGUMENTS: the uniform block the vertex stage reads its viewport out
             * of. Zero here, or a non-zero offset read from 0, is every vertex at NDC (-1,+1) -- pixel (0,0). */
            for (unsigned b = 0; b < draw->vertex_buffer_table_count && b < 8; b++) {
               const struct rwa_buffer_bind *bind = &draw->vertex_buffer_table[b];
               const float *u;

               if (bind->buffer == NULL || (vst->stream_mask & (1u << b)))
                  continue;
               u = (const float *) (rwa_buffer_map(bind->buffer) + bind->offset);
               fprintf(stderr, "air draw argument %u: offset %u, first 8 floats %g %g %g %g %g %g %g %g\n", b,
                       bind->offset, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7]);
            }
            break;
         }
      }
   }
   /* (hakios, air drill) a textured display draw's vertex inputs, once a second: every buffer argument
    * with its first eight floats and each stream's first twelve words. What the fragment stage samples is
    * `m.xy * texcoord + m.zw` from one of those arguments, so this says what the UV really is. */
   if (rwa_trace_on && w >= 1000 && h >= 1000 && draw->fragment.textures != NULL) {
      static time_t last_uv;
      time_t now_uv = time(NULL);
      bool has_texture = false;

      for (unsigned t = 0; t < draw->fragment.texture_count; t++)
         if (draw->fragment.textures[t] != NULL && draw->fragment.textures[t]->shape.width >= 64)
            has_texture = true;
      if (has_texture && now_uv != last_uv) {
         last_uv = now_uv;
         fprintf(stderr, "air uv: %u attributes, %u streams, %u vertex args, %u fragment args\n",
                 vst->count, vst->stream_count, draw->vertex_buffer_table_count,
                 draw->fragment_buffer_table_count);
         for (unsigned e = 0; e < vst->count && e < 4; e++)
            fprintf(stderr, "air uv: element %u buffer %u offset %u format %u stride %u\n", e,
                    vst->element[e].vertex_buffer_index, vst->element[e].src_offset,
                    vst->element[e].src_format, vst->element[e].src_stride);
         for (unsigned b = 0; b < draw->vertex_buffer_table_count && b < 8; b++) {
            const struct rwa_buffer_bind *bind = &draw->vertex_buffer_table[b];
            const float *u;

            if (bind->buffer == NULL)
               continue;
            u = (const float *) (rwa_buffer_map(bind->buffer) + bind->offset);
            fprintf(stderr, "air uv: vertex arg %u offset %u: %g %g %g %g | %g %g %g %g\n", b,
                    bind->offset, u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7]);
         }
         for (unsigned k = 0; k < vst->stream_count && k < RWA_MAX_VERTEX_BUFFERS; k++) {
            const float *f;

            if (!(vst->stream_mask & (1u << k)) || draw->vertex_streams[k].buffer == NULL)
               continue;
            f = (const float *) (rwa_buffer_map(draw->vertex_streams[k].buffer) +
                                 draw->vertex_streams[k].offset);
            fprintf(stderr, "air uv: stream %u offset %u stride %u: %g %g %g %g | %g %g %g %g | "
                    "%g %g %g %g\n", k, (unsigned) draw->vertex_streams[k].offset, vst->stride[k],
                    f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
         }
         for (unsigned b = 0; b < draw->fragment_buffer_table_count && b < 8; b++) {
            const struct rwa_buffer_bind *bind = &draw->fragment_buffer_table[b];
            const float *u;

            if (bind->buffer == NULL)
               continue;
            u = (const float *) (rwa_buffer_map(bind->buffer) + bind->offset);
            fprintf(stderr, "air uv: fragment arg %u offset %u: %g %g %g %g\n", b, bind->offset,
                    u[0], u[1], u[2], u[3]);
         }
      }
   }
   /* (hakios, air drill) the vertex formats and the first vertex's raw words, once a second: the rest frame and
    * the animating frame are compared by reading this beside the quad box. */
   if (rwa_trace_on && w >= 1000 && h >= 1000 && vst->count > 0 && draw->vertex_streams != NULL) {
      static time_t last_elem;
      time_t now_elem = time(NULL);

      if (now_elem != last_elem) {
         last_elem = now_elem;
         fprintf(stderr, "air elem:");
         for (unsigned e = 0; e < vst->count && e < 4; e++)
            fprintf(stderr, " %u %s off %u stride %u", e,
                    util_format_short_name(vst->element[e].src_format),
                    vst->element[e].src_offset, vst->element[e].src_stride);
         for (unsigned k = 0; k < vst->stream_count && k < RWA_MAX_VERTEX_BUFFERS; k++) {
            const float *f;

            if (!(vst->stream_mask & (1u << k)) || draw->vertex_streams[k].buffer == NULL)
               continue;
            f = (const float *) (rwa_buffer_map(draw->vertex_streams[k].buffer) +
                                 draw->vertex_streams[k].offset);
            fprintf(stderr, " | stream %u: %g %g %g %g %g %g", k, f[0], f[1], f[2], f[3], f[4], f[5]);
            break;
         }
         fprintf(stderr, "\n");
      }
   }
   /* (hakios, air drill) one line per size, the first four times: a surface that comes back with one pixel at (0,0) is
    * panfrost's scissor for a zero-size viewport, and this says which of the three sizes was zero. */
   {
      static unsigned told;

      if (w >= 128 && h >= 128 && told < 4) {
         told++;
         fprintf(stderr, "air draw: pass %ux%u, attachment 0 is %ux%u (bind %#x), prim %u, %u vertices, "
                 "%u colour attachments\n", w, h, draw->color[0]->res->width0,
                 draw->color[0]->res->height0, draw->color[0]->res->bind, (unsigned) prim,
                 draw->vertex_count, draw->color_count);
      }
   }
   {
      struct pipe_viewport_state vp = {
      /* The y scale is NEGATIVE, and that is Metal's rule rather than a convention picked
       * here. Metal's render-target origin is the top left and its NDC y points up, so clip
       * y = +1 belongs in memory row 0; a positive y scale puts clip y = -1 there, which is
       * OpenGL's drawable rule and what this code did until now (docs/metal.md 10.28). Mesa
       * negates y in exactly this place, for exactly this reason, when it draws to a window.
       *
       * It is landed only now because until the varying was fixed (10.32) nothing could see
       * it: every draw of the corpus either writes a constant or samples one fixed texel, and
       * over a constant an orientation is invisible. The sixteen-pixel grid of 10.32 is what
       * it is landed against -- it must turn from (100+x, 200+y, ...) into
       * (100+x, 200+(3-y), ...), the texture mirrored vertically, on both back ends.
       */
      /*
       * (hakios, metal 224) RWA_SHIFT moves every draw half a pixel. The rim is drawn by
       * sixteen independent triangles (prim 3, 48 vertices) whose shared edges are only
       * equal in the vertices CoreAnimation sent; if the dashes come from those edges
       * landing between samples, a half-pixel phase moves them, and if they do not move
       * at all the gap is in the texture the triangles sample.
       */
      .scale = { w / 2.0f, -(h / 2.0f), zfar - znear },
      .translate = { w / 2.0f + (RWA_ENV("RWA_SHIFT") ? 0.5f : 0.0f),
                     h / 2.0f + (RWA_ENV("RWA_SHIFT") ? 0.5f : 0.0f),
                     znear } };
      /* (gl1118) only hand the state back when it actually changed: Panfrost's viewport setter
       * always marks PAN_DIRTY_VIEWPORT, which makes every draw re-emit its const-buffer block. */
      if (!device->bound.viewport_valid ||
          memcmp(&device->bound.viewport, &vp, sizeof(vp)) != 0) {
         pipe->set_viewport_states(pipe, 0, 1, &vp);
         device->bound.viewport = vp;
         device->bound.viewport_valid = true;
      }
   }
   /* (hakios, air drill) and the scissor. Metal's default is the whole attachment, and the encoder names a
    * rectangle with -setScissorRect: -- which CoreAnimation uses for every damage rectangle it redraws. Ignoring
    * it painted a fill meant for one rectangle over the whole attachment, erasing the layers it was not
    * redrawing: the home screen's wallpaper came back every frame over icons that were not damaged.
    */
   {
      struct pipe_scissor_state sc = { .minx = 0, .miny = 0, .maxx = w, .maxy = h };

      if (draw->scissor != NULL) {
         int32_t x = draw->scissor[0], y = draw->scissor[1];
         int32_t sw = draw->scissor[2], sh = draw->scissor[3];

         if (sw <= 0 || sh <= 0) {
            sc.minx = sc.maxx = 0;
            sc.miny = sc.maxy = 0;
         } else {
            sc.minx = (unsigned) CLAMP(x, 0, (int32_t) w);
            sc.miny = (unsigned) CLAMP(y, 0, (int32_t) h);
            sc.maxx = (unsigned) CLAMP(x + sw, 0, (int32_t) w);
            sc.maxy = (unsigned) CLAMP(y + sh, 0, (int32_t) h);
         }
      }
      if (!device->bound.scissor_valid ||
          memcmp(&device->bound.scissor, &sc, sizeof(sc)) != 0) {
         pipe->set_scissor_states(pipe, 0, 1, &sc);
         device->bound.scissor = sc;
         device->bound.scissor_valid = true;
      }
   }

   if (device->bound.blend != render->blend) {
      pipe->bind_blend_state(pipe, render->blend);
      device->bound.blend = render->blend;
   }
   /* The caller's depth/stencil state, or the pipeline's zeroed one, which is Metal's
    * behaviour with no MTLDepthStencilState set: no test and no write.
    */
   {
      void *dsa = draw->depth_stencil ? draw->depth_stencil->cso : render->dsa;

      if (device->bound.dsa != dsa) {
         pipe->bind_depth_stencil_alpha_state(pipe, dsa);
         device->bound.dsa = dsa;
      }
   }
   /* Metal keeps the reference value on the encoder and not in the state object, so it
    * is set per draw. Gallium's is one byte per face, which is the stencil buffer's
    * width; Metal's is a uint32 and only those bits can match anything.
    */
   {
      unsigned s0 = (unsigned) (draw->stencil_reference[0] & 0xff);
      unsigned s1 = (unsigned) (draw->stencil_reference[1] & 0xff);

      if (!device->bound.stencil_valid || device->bound.stencil[0] != s0 ||
          device->bound.stencil[1] != s1) {
         pipe->set_stencil_ref(pipe, (struct pipe_stencil_ref){
            .ref_value = { (uint8_t) s0, (uint8_t) s1 } });
         device->bound.stencil[0] = s0;
         device->bound.stencil[1] = s1;
         device->bound.stencil_valid = true;
      }
   }
   if (device->bound.rast != render->rast) {
      pipe->bind_rasterizer_state(pipe, render->rast);
      device->bound.rast = render->rast;
   }
   if (device->bound.vs != render->vs_cso) {
      pipe->bind_vs_state(pipe, render->vs_cso);
      device->bound.vs = render->vs_cso;
   }
   if (device->bound.fs != render->fs_cso) {
      pipe->bind_fs_state(pipe, render->fs_cso);
      device->bound.fs = render->fs_cso;
   }

   /*
    * The vertex state, bound on BOTH paths and never NULL.
    *
    * It used to be bound only for the generated stage, on the reasoning that a supplied
    * vertex shader reads no attributes and so needs no vertex buffer. That reasoning is
    * sound about the shader and wrong about the driver: freedreno reads the bound
    * vertex-element state with no NULL check at all. fd6_emit_3d_state's
    * FD6_GROUP_VTXSTATE case is
    *
    *     state = fd6_vertex_stateobj(ctx->vtx.vtx)->stateobj;
    *
    * and `stateobj` is at offset 0x208 of that struct (pipe[32] is 0x180, strides[32]
    * takes it to 0x200, num_elements to 0x204, and the pointer aligns to 0x208). So
    * clearing it faulted at exactly 0x208 on the Adreno, for every draw with a supplied
    * vertex shader, while the generated stage drew correctly -- and softpipe tolerates a
    * NULL there, so nothing on this machine could have caught it.
    *
    * Binding the same state on both paths also means the shader module is the only thing
    * that differs between a draw already proven on the device and a new one. An
    * attribute the vertex shader never declares is never fetched into a register -- ir3
    * emits fetches for the inputs the shader has -- which is the ordinary case of a GL
    * program with more arrays enabled than it reads.
    *
    * A reference is taken for the driver, not handed to it out of ours.
    *
    * set_vertex_buffers TAKES OWNERSHIP of the reference in the pipe_vertex_buffer:
    * both drivers here pass take_ownership=true to util_set_vertex_buffers_* (softpipe
    * in sp_state_vertex.c, freedreno in freedreno_state.c), so a caller that passes
    * its own only reference has given it away and must not release it again. This did
    * release it again -- the pipeline's destroy unreferenced render->vbuf -- which
    * freed the quad out from under a context still holding it, and softpipe's own
    * teardown then decremented a dead reference. It aborted on
    * `pipe_reference_described: count != -1` in 53 of the corpus's 255 drawn fragment
    * shaders and not in the other 202, which is what a use-after-free looks like when
    * the assert only fires if the freed slab happens to hold a zero at that offset.
    */
   /*
    * The streams, when the stage fetches attributes: one pipe_vertex_buffer per slot
    * from 0 to the highest index any element names, because set_vertex_buffers takes a
    * COUNT from slot 0 where Metal's -setVertexBuffer:atIndex: takes an index. A slot no
    * element names is left empty on purpose -- a descriptor that uses index 5 alone is
    * an array of six with five empty entries -- and the slot one past Metal's highest is
    * where the placeholder for a gated, unconfigured attribute reads this library's own
    * quad.
    */
   struct pipe_resource *vb_res[PIPE_MAX_ATTRIBS] = { 0 };
   unsigned vb_off[PIPE_MAX_ATTRIBS] = { 0 };
   unsigned nvb = 1;
   if (vst->count) {
      nvb = MIN2(vst->stream_count, (unsigned)PIPE_MAX_ATTRIBS);
      for (unsigned k = 0; k < nvb; k++) {
         if (k == RWA_MAX_VERTEX_BUFFERS) {
            vb_res[k] = render->vbuf;
            continue;
         }
         if (!(vst->stream_mask & (1u << k)))
            continue;
         const struct rwa_vertex_stream *s = &draw->vertex_streams[k];
         vb_res[k] = s->buffer->res;
         vb_off[k] = (unsigned)s->offset;
      }
   } else {
      vb_res[0] = render->vbuf;
   }
   bool vb_same = device->bound.vb_valid && device->bound.vb_count == nvb;
   if (vb_same) {
      for (unsigned k = 0; k < nvb; k++) {
         if (device->bound.vb_res[k] != vb_res[k] ||
             device->bound.vb_off[k] != vb_off[k]) {
            vb_same = false;
            break;
         }
      }
   }
   /* Elements first, buffers second, which is the order p_context.h requires of a
    * frontend: "Frontends MUST call set_vertex_buffers after bind_vertex_elements_state
    * and before the next draw", because a driver is allowed to merge the two in
    * set_vertex_buffers rather than in draw_vbo. Neither driver here does, so the
    * other order worked; it worked by permission and not by contract.
    */
   if (device->bound.velem != render->velem) {
      pipe->bind_vertex_elements_state(pipe, render->velem);
      device->bound.velem = render->velem;
   }
   if (!vb_same) {
      struct pipe_vertex_buffer vbs[PIPE_MAX_ATTRIBS] = { 0 };

      for (unsigned k = 0; k < nvb; k++) {
         vbs[k].buffer_offset = vb_off[k];
         if (vb_res[k])
            pipe_resource_reference(&vbs[k].buffer.resource, vb_res[k]);
      }
      pipe->set_vertex_buffers(pipe, nvb, vbs);
      memset(device->bound.vb_res, 0, sizeof(device->bound.vb_res));
      memset(device->bound.vb_off, 0, sizeof(device->bound.vb_off));
      for (unsigned k = 0; k < nvb; k++) {
         device->bound.vb_res[k] = vb_res[k];
         device->bound.vb_off[k] = vb_off[k];
      }
      device->bound.vb_count = nvb;
      device->bound.vb_valid = true;
   }
   rwa_trace("draw: vertex buffers bound (%u)", nvb);

   struct rwa_bound fbound = { 0 }, vbound = { 0 };
   int rc = -1;
   rwa_trace("draw: fragment stage bind %s", fname);
   if (bind_stage(device, PIPE_SHADER_FRAGMENT, &render->finfo, render->frag_own_sampler,
                  render->frag_compare_sampler,
                  &draw->fragment, draw->fragment_buffer_table, draw->fragment_buffer_table_count,
                  fname, &fbound, why, why_size) != 0)
      goto unbind;
   rwa_trace("draw: fragment stage bound");
   /* (hakios, air drill) the quads of display-sized draws: the bounding box of their first position vertices */
   if (rwa_trace_on && !render->generated_vertex && vst->count > 0 && w >= 1000 && draw->vertex_streams != NULL) {
      static unsigned told_q;
      static time_t last_q;
      time_t now_q = time(NULL);

      if (now_q != last_q) {
         last_q = now_q;
         told_q = 0;
      }
      if (told_q < 60) {
         const struct pipe_vertex_element *e0 = &vst->element[0];
         unsigned bi = e0->vertex_buffer_index;

         if (bi < RWA_MAX_VERTEX_BUFFERS && (vst->stream_mask & (1u << bi)) &&
             draw->vertex_streams[bi].buffer != NULL && e0->src_stride != 0) {
            const uint8_t *base = rwa_buffer_map(draw->vertex_streams[bi].buffer) +
                                  draw->vertex_streams[bi].offset + e0->src_offset +
                                  (size_t) draw->vertex_start * e0->src_stride;
            float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
            unsigned nv = MIN2(draw->vertex_count, 64);

            /* (hakios, air drill) the vertices the indices name, not the first nv of the stream */
            if (draw->index_buffer != NULL) {
               const uint8_t *ib = rwa_buffer_map(draw->index_buffer);
               unsigned isz = draw->index_type == 1 ? 4 : 2;

               if (ib != NULL) {
                  unsigned n = MIN2(draw->vertex_count, 64);

                  for (unsigned v = 0; v < n; v++) {
                     unsigned idx = isz == 4
                        ? ((const uint32_t *) (ib + draw->index_buffer_offset))[v]
                        : ((const uint16_t *) (ib + draw->index_buffer_offset))[v];
                     const float *pv = (const float *) (base + (size_t) idx * e0->src_stride);

                     minx = MIN2(minx, pv[0]);
                     maxx = MAX2(maxx, pv[0]);
                     if (e0->src_stride >= 8) {
                        miny = MIN2(miny, pv[1]);
                        maxy = MAX2(maxy, pv[1]);
                     }
                  }
               }
            } else {
               for (unsigned v = 0; v < nv; v++) {
                  const float *pv = (const float *) (base + (size_t) v * e0->src_stride);

                  minx = MIN2(minx, pv[0]);
                  maxx = MAX2(maxx, pv[0]);
                  if (e0->src_stride >= 8) {
                     miny = MIN2(miny, pv[1]);
                     maxy = MAX2(maxy, pv[1]);
                  }
               }
            }
            told_q++;
            {
               const struct rwa_texture *t0 = draw->fragment.textures != NULL &&
                                                 draw->fragment.texture_count > 0
                                                    ? draw->fragment.textures[0] : NULL;
               unsigned declared = 0, bound = 0, first_slot = 0, first_w = 0, first_h = 0, first_fmt = 0;
               char slots[40] = { 0 };
               const struct rwa_texture *first = NULL;

               for (unsigned r = 0; r < render->finfo.num_resources && declared < 6; r++) {
                  if (render->finfo.resources[r].kind == AIR_RESOURCE_TEXTURE) {
                     size_t at = strlen(slots);
                     snprintf(slots + at, sizeof(slots) - at, "%s%u", at ? "," : "",
                              render->finfo.resources[r].index);
                     declared++;
                  }
               }
               for (unsigned t = 0; t < draw->fragment.texture_count; t++) {
                  if (draw->fragment.textures[t] != NULL) {
                     bound++;
                     if (first == NULL) {
                        first = draw->fragment.textures[t];
                        first_slot = t;
                     }
                  }
               }
               if (first != NULL) {
                  first_w = first->res->width0;
                  first_h = first->res->height0;
                  first_fmt = (unsigned) first->shape.pixel_format;
               }
               {
                  const float *mx = NULL;
                  double sx = 0, sy = 0, tx = 0, ty = 0;

                  if (draw->vertex_buffer_table != NULL && draw->vertex_buffer_table_count > 2 &&
                      draw->vertex_buffer_table[2].buffer != NULL) {
                     mx = (const float *) (rwa_buffer_map(draw->vertex_buffer_table[2].buffer) +
                                           draw->vertex_buffer_table[2].offset);
                     sx = mx[0];
                     sy = mx[5];
                     tx = mx[12];
                     ty = mx[13];
                  }
                  {
                     double u0 = 0, u1 = 0, u2 = 0, u3 = 0;
                     float uvx = 0, uvy = 0;

                     if (draw->vertex_buffer_table != NULL && draw->vertex_buffer_table_count > 3 &&
                         draw->vertex_buffer_table[3].buffer != NULL) {
                        const float *t = (const float *) (rwa_buffer_map(draw->vertex_buffer_table[3].buffer) +
                                                          draw->vertex_buffer_table[3].offset);

                        u0 = t[0]; u1 = t[1]; u2 = t[2]; u3 = t[3];
                     }
                     if (vst->count > 1 && vst->element[1].src_stride != 0) {
                        const uint8_t *b = rwa_buffer_map(draw->vertex_streams[vst->element[1].vertex_buffer_index].buffer) +
                                            draw->vertex_streams[vst->element[1].vertex_buffer_index].offset +
                                            vst->element[1].src_offset;
                        const float *p0 = (const float *) b;

                        uvx = p0[0]; uvy = p0[1];
                     }
                     fprintf(stderr, "air quad: %u vertices, x %g..%g y %g..%g, scale %g %g at %g %g, "
                             "tex %g %g %g %g, uv0 %g %g, indexed %d, %s, first slot %u %ux%u fmt %u\n",
                             nv, minx, maxx, miny, maxy, sx, sy, tx, ty, u0, u1, u2, u3, uvx, uvy,
                             draw->index_buffer != NULL,
                             render->finfo.entry_point ? render->finfo.entry_point : "-", first_slot,
                             first_w, first_h, first_fmt);
                  }
               }
            }
         }
      }
   }

   if (!render->generated_vertex) {
      rwa_trace("draw: vertex stage bind %s", vname);
      if (bind_stage(device, PIPE_SHADER_VERTEX, &render->vinfo, render->vert_own_sampler,
                     render->vert_compare_sampler,
                     &draw->vertex, draw->vertex_buffer_table, draw->vertex_buffer_table_count, vname,
                     &vbound, why, why_size) != 0)
         goto unbind;
      rwa_trace("draw: vertex stage bound");
   }

   /* clear_color NULL is MTLLoadActionLoad: keep what the attachment holds. A pointer
    * to four floats is MTLLoadActionClear, and the union is filled from them -- for an
    * integer attachment the bits of the float land in the right place when the colour
    * is zero, which is the one air_run uses.
    *
    * Depth and stencil are each their own pointer and so their own load action, because
    * a pass that clears the depth and keeps the stencil is ordinary and one action for
    * both would be a lie about one of them. Gallium takes all three in one call with a
    * mask, and a mask of nothing means no clear at all -- which is three load actions
    * of Load and the case where this does nothing.
    */
   {
      union pipe_color_union clear;
      unsigned mask = 0;
      for (unsigned c = 0; c < 4; c++)
         clear.f[c] = draw->clear_color ? draw->clear_color[c] : 0.0f;
      if (draw->clear_color)
         mask |= PIPE_CLEAR_COLOR;
      /* An aspect is cleared only if the attachment has it: clearing the stencil of a
       * Depth32Float buffer is a caller's mistake, but Gallium's clear would either
       * ignore it or touch a plane that is not there, and neither is worth finding out
       * at a draw. The format decides, and the format was checked at creation.
       */
      if (draw->clear_depth && draw->depth && format_has_depth(draw->depth->res->format))
         mask |= PIPE_CLEAR_DEPTH;
      if (draw->clear_stencil && draw->depth &&
          format_has_stencil(draw->depth->res->format))
         mask |= PIPE_CLEAR_STENCIL;
      if (mask)
         pipe->clear(pipe, mask, NULL, &clear,
                     draw->clear_depth ? (double)*draw->clear_depth : 0.0,
                     draw->clear_stencil ? *draw->clear_stencil & 0xff : 0);
   }

   {
      /*
       * The one call both forms go through, which is Gallium's shape and not two of
       * ours: `index_size` 0 is a non-indexed draw there as it is here, `start` is in
       * elements of whatever is being walked (vertices, or indices from the index
       * buffer's base), and `index_bias` is the base vertex. Nothing below is
       * conditional except what the index buffer itself provides.
       *
       * primitive_restart stays off, and that is a decision: Metal has no restart index
       * anywhere in MTLRenderCommandEncoder, so 0xFFFF is an ordinary index and a strip
       * drawn with one would break into two primitives for nobody's reason.
       *
       * take_index_buffer_ownership stays off as well: the reference belongs to the
       * caller's rwa_buffer, which outlives this draw and may be drawn with again.
       */
      struct pipe_draw_info info = {
         .mode = prim, .index_bounds_valid = true,
         .index_size = (uint16_t)index_size,
         .min_index = min_index, .max_index = max_index,
         .instance_count = instances,
         .start_instance = draw->base_instance,
      };
      if (index_size)
         info.index.resource = draw->index_buffer->res;
      struct pipe_draw_start_count_bias sc = {
         .start = index_size ? index_start : draw->vertex_start,
         .count = draw->vertex_count,
         .index_bias = index_size ? draw->base_vertex : 0,
      };
      /* (hakios, air drill) RWA_HIDE_BIG: a draw that samples a surface 1200 pixels wide or more (the
       * wallpaper and its copies) clears and binds as usual but stores no fragment, so whatever it was
       * covering stays visible. A measurement, not a behaviour: the boot line asks for it. */
      bool hide_big = false;
      /* (hakios, air drill) RWA_GREEN: fill this attachment with opaque green and draw nothing. The
       * framebuffer is bound here, so the clear lands where the draw would. */
      if (RWA_ENV("RWA_GREEN")) {
         union pipe_color_union green;

         green.f[0] = 0.0f;
         green.f[1] = 1.0f;
         green.f[2] = 0.0f;
         green.f[3] = 1.0f;
         pipe->clear(pipe, PIPE_CLEAR_COLOR, NULL, &green, 0.0, 0);
         hide_big = true;
      }
      /* (hakios, air drill) RWA_ICON_ONLY: green, then only the draws that sample a 150..200 pixel texture
       * (the icons). On a green screen an icon is either a picture or it is not. */
      if (RWA_ENV("RWA_ICON_ONLY")) {
         union pipe_color_union green;
         bool icon = false;

         green.f[0] = 0.0f;
         green.f[1] = 1.0f;
         green.f[2] = 0.0f;
         green.f[3] = 1.0f;
         pipe->clear(pipe, PIPE_CLEAR_COLOR, NULL, &green, 0.0, 0);
         if (draw->fragment.textures != NULL) {
            for (unsigned t = 0; t < draw->fragment.texture_count; t++) {
               const struct rwa_texture *tx = draw->fragment.textures[t];

               if (tx != NULL && tx->shape.width >= 150 && tx->shape.width <= 200 &&
                   tx->shape.height >= 150 && tx->shape.height <= 200)
                  icon = true;
            }
         }
         if (!icon)
            hide_big = true;
      }
      /* (hakios, air drill) RWA_HIDE_ALL: no draw at all, to see what the screen keeps when nothing draws. */
      if (RWA_ENV("RWA_HIDE_ALL"))
         hide_big = true;
      /* (hakios, metal drill) RWA_NO_BOOST: CoreAnimation's EDR luma-boost pass rewrites the whole attachment
       * through a framebuffer fetch and is the last draw of the frame. Skipped, the panel shows what the UI's
       * own draws produced. A measurement, not a behaviour. */
      if (!hide_big && RWA_ENV("RWA_NO_BOOST") && render->finfo.entry_point != NULL &&
          strstr(render->finfo.entry_point, "luma_boost") != NULL)
         hide_big = true;
      if (!hide_big && RWA_ENV("RWA_HIDE_BIG") && draw->fragment.textures != NULL) {
         for (unsigned t = 0; t < draw->fragment.texture_count; t++) {
            const struct rwa_texture *tx = draw->fragment.textures[t];

            if (tx != NULL && tx->shape.width >= 1200)
               hide_big = true;
         }
      }
      /* (hakios, air drill) RWA_UI_ONLY: keep only the draws that sample a texture 16..500 pixels wide --
       * icons, glyphs, the clock -- and drop the wallpaper, its gradients and every full-screen fill. What
       * is left is the UI itself, to be photographed. */
      if (!hide_big && RWA_ENV("RWA_UI_ONLY")) {
         bool keep = false;

         for (unsigned t = 0; t < draw->fragment.texture_count; t++) {
            const struct rwa_texture *tx = draw->fragment.textures[t];

            if (tx != NULL && tx->shape.width >= 16 && tx->shape.width <= 500 &&
                tx->shape.height >= 16 && tx->shape.height <= 500)
               keep = true;
         }
         if (!keep)
            hide_big = true;
      }
      if (air_time_on())
      clock_gettime(CLOCK_MONOTONIC, &t_pre);
      rwa_trace("draw: draw_vbo %s %ux%u prim %u verts %u %s", fname, w, h, (unsigned) prim,
                draw->vertex_count, hide_big ? "HIDDEN" : "run");
      if (!hide_big)
         pipe->draw_vbo(pipe, &info, 0, NULL, &sc, 1);
      else {
         static unsigned long hidden;

         hidden++;
         if ((hidden % 120) == 1)
            fprintf(stderr, "air hidebig: %lu draws that sample a 1200-wide surface had no fragment\n",
                    hidden);
      }
   }
   if (air_time_on())
      clock_gettime(CLOCK_MONOTONIC, &t_vbo);
   rwa_trace("draw: draw_vbo returned");

   /* Waited for here, on the same grounds as a dispatch: a picture that was never drawn
    * must not read as a result, and this is the call that can say which draw did not
    * come back (docs/air.md section 5). A link error between the stages, which ir3 only
    * finds now, surfaces as this not finishing.
    */
   /* (hakios) the flush and fence wait that used to be here was a bring-up aid: it made every draw's
    * outcome observable and every draw cost a round trip to the GPU. A frame is hundreds of draws, so the
    * panel ran slower than the CPU renderer did. RWA_SYNC_DRAW puts it back for a shader whose completion
    * is in doubt; a readback finishes for itself (rwa_texture_read) and the plug-in submits once per frame.
    */
   if (RWA_ENV("RWA_SYNC_DRAW")) {
      rc = finish_or_say_why(device, true, "draw", why, why_size);
   } else {
      /* Nothing here: the framebuffer reset at the end of this draw ends panfrost's batch, and the wait
       * is once per frame in the plug-in's -commit. Submitting per draw was what metal 108 did to step
       * around a crash that was really the surfaces being destroyed under a pending batch. */
      rc = 0;
   }

   /* (gl1158) RWA_FBFETCHPROBE post-draw read: what the key draw just wrote to rt0/rt1. */
   if (rc == 0 && draw->color_count > 0 && draw->color[0] != NULL &&
       getenv("RWA_FBFETCHPROBE") != NULL) {
      static time_t fbprobe_post_last[8];
      const char *fbptag = getenv("RWA_DRAW_TAG");
      int fbkey = rwa_fbprobe_key(fbptag);
      time_t now_fbprobe = time(NULL);

      if (fbkey >= 0 && fbprobe_post_last[fbkey] != now_fbprobe) {
         fbprobe_post_last[fbkey] = now_fbprobe;
         rwa_fbprobe_read(draw, vst, w, h, fbptag, "post");
      }
   }
   /* (gl1170) RWA_BGPROBE post-draw read: what the full-screen draw wrote. */
   if (bgprobe_do && rc == 0)
      rwa_fbprobe_read(draw, vst, w, h, bgprobe_tag, "bgpost");
   /* (gl1171) RWA_FBFETCHPROBE: what the small backdrop filter wrote. */
   if (chainprobe_do && rc == 0 && draw->color_count > 0 && draw->color[0] != NULL)
      rwa_smallprobe_read(draw->color[0], "post", chainprobe_tag, "rt0");

   /* (gl1160) RWA_FETCHZERO: the first draw whose output carries pure red.
    * Only a framebuffer-fetch draw that reads rt0 can be rewritten red. */
   if (rc == 0 && draw->color_count > 0 && draw->color[0] != NULL &&
       getenv("RWA_FBFETCHPROBE") != NULL &&
       (render->finfo.fbfetch_targets & 1u) != 0) {
      rwa_fbprobe_firstred(draw, vst, w, h);
   }

   /* (hakios, air drill) THE ICON'S OWN BOX. For a draw that samples a ~168 pixel texture, read the region
    * the quad covers out of the target and print its mean and its centre texel: the answer is either "the
    * icon is there" or "this draw writes nothing here", and nothing in between. */
   if (rwa_probe_on() && rc == 0 && draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 && w >= 1000 && draw->fragment.textures != NULL &&
       vst->count > 0 && draw->vertex_streams != NULL) {
      static time_t last_box;
      time_t now_box = time(NULL);
      bool icon = false;

      for (unsigned t = 0; t < draw->fragment.texture_count; t++) {
         const struct rwa_texture *tx = draw->fragment.textures[t];

         if (tx != NULL && tx->shape.width >= 150 && tx->shape.width <= 320 &&
             tx->shape.height >= 150 && tx->shape.height <= 320)
            icon = true;
      }
      if (icon && now_box != last_box) {
         const struct pipe_vertex_element *e0 = &vst->element[0];
         unsigned bi = e0->vertex_buffer_index;

         if (bi < RWA_MAX_VERTEX_BUFFERS && (vst->stream_mask & (1u << bi)) &&
             draw->vertex_streams[bi].buffer != NULL && e0->src_stride != 0) {
            const uint8_t *base = rwa_buffer_map(draw->vertex_streams[bi].buffer) +
                                  draw->vertex_streams[bi].offset + e0->src_offset;
            float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;

            last_box = now_box;
            if (draw->index_buffer != NULL) {
               const uint8_t *ib = rwa_buffer_map(draw->index_buffer);
               unsigned isz = draw->index_type == 1 ? 4 : 2;

               for (unsigned v = 0; v < MIN2(draw->vertex_count, 64); v++) {
                  unsigned idx = isz == 4
                     ? ((const uint32_t *) (ib + draw->index_buffer_offset))[v]
                     : ((const uint16_t *) (ib + draw->index_buffer_offset))[v];
                  const float *pv = (const float *) (base + (size_t) idx * e0->src_stride);

                  mnx = MIN2(mnx, pv[0]);
                  mxx = MAX2(mxx, pv[0]);
                  mny = MIN2(mny, pv[1]);
                  mxy = MAX2(mxy, pv[1]);
               }
            }
            if (mxx > mnx && mxy > mny) {
               unsigned x0 = (unsigned) MAX2(0.0f, floorf(mnx));
               unsigned y0 = (unsigned) MAX2(0.0f, floorf(mny));
               unsigned x1 = (unsigned) MIN2((float) w, ceilf(mxx));
               unsigned y1 = (unsigned) MIN2((float) h, ceilf(mxy));
               unsigned rw = x1 - x0, rh = y1 - y0;

               if (rw >= 8 && rh >= 8) {
                  unsigned char *px = malloc((size_t) rw * rh * 4);
                  char bwhy[128] = { 0 };

                  if (px != NULL) {
                     if (rwa_texture_read(draw->color[0], 0, 0, (unsigned[3]){ x0, y0, 0 },
                                          (unsigned[3]){ rw, rh, 1 }, px, 0, bwhy,
                                          sizeof(bwhy)) == 0) {
                        unsigned long long sr = 0, sg = 0, sb = 0;
                        unsigned long n = (unsigned long) rw * rh;
                        const unsigned char *c = px + ((size_t) (rh / 2) * rw + rw / 2) * 4;

                        for (unsigned long k = 0; k + 4 <= n * 4; k += 4) {
                           sb += px[k];
                           sg += px[k + 1];
                           sr += px[k + 2];
                        }
                        fprintf(stderr, "air box: %ux%u at (%u,%u): mean rgb %llu %llu %llu, centre %u %u %u "
                                "%u\n", rw, rh, x0, y0, sr / n, sg / n, sb / n, c[2], c[1], c[0], c[3]);
                     } else {
                        fprintf(stderr, "air box: readback refused: %s\n", bwhy);
                     }
                     free(px);
                  }
               }
            }
         }
      }
   }

   /* (hakios, metal drill) RWA_DUMP: every display draw, in order, with the rectangle it covered, the
    * pipeline that covered it, the textures it sampled, its scissor and the target's colour there right
    * after it. The frame as a list of effects: which draw painted the area that ended up wrong, and what
    * that area looked like the moment the draw was done. */
   if (rc == 0 && RWA_ENV("RWA_DUMP") && draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 && w >= 1000 && vst->count > 0 &&
       draw->vertex_streams != NULL) {
      static time_t last_dump;
      static unsigned told_dump;
      time_t now_dump = time(NULL);
      const struct pipe_vertex_element *de0 = &vst->element[0];
      unsigned dbi = de0->vertex_buffer_index;

      if (now_dump != last_dump) {
         last_dump = now_dump;
         told_dump = 0;
      }
      if (told_dump < 80 && dbi < RWA_MAX_VERTEX_BUFFERS && (vst->stream_mask & (1u << dbi)) &&
          draw->vertex_streams[dbi].buffer != NULL && de0->src_stride != 0) {
         const uint8_t *dbase = rwa_buffer_map(draw->vertex_streams[dbi].buffer) +
                                draw->vertex_streams[dbi].offset + de0->src_offset;
         float dmnx = 1e9f, dmny = 1e9f, dmxx = -1e9f, dmxy = -1e9f;

         told_dump++;
         if (draw->index_buffer != NULL) {
            const uint8_t *dib = rwa_buffer_map(draw->index_buffer);
            unsigned disz = draw->index_type == 1 ? 4 : 2;

            if (dib != NULL) {
               for (unsigned v = 0; v < MIN2(draw->vertex_count, 64); v++) {
                  unsigned didx = disz == 4
                     ? ((const uint32_t *) (dib + draw->index_buffer_offset))[v]
                     : ((const uint16_t *) (dib + draw->index_buffer_offset))[v];
                  const float *dpv = (const float *) (dbase + (size_t) didx * de0->src_stride);

                  dmnx = MIN2(dmnx, dpv[0]);
                  dmxx = MAX2(dmxx, dpv[0]);
                  dmny = MIN2(dmny, dpv[1]);
                  dmxy = MAX2(dmxy, dpv[1]);
               }
            }
         } else {
            for (unsigned v = 0; v < MIN2(draw->vertex_count, 64); v++) {
               const float *dpv = (const float *) (dbase + (size_t) v * de0->src_stride);

               dmnx = MIN2(dmnx, dpv[0]);
               dmxx = MAX2(dmxx, dpv[0]);
               dmny = MIN2(dmny, dpv[1]);
               dmxy = MAX2(dmxy, dpv[1]);
            }
         }
         {
            unsigned x0 = (unsigned) MAX2(0.0f, floorf(dmnx));
            unsigned y0 = (unsigned) MAX2(0.0f, floorf(dmny));
            unsigned x1 = (unsigned) MIN2((float) w, ceilf(dmxx));
            unsigned y1 = (unsigned) MIN2((float) h, ceilf(dmxy));
            const struct rwa_color_blend *dcb = render->shape.color_blend_count > 0
                                                   ? &render->shape.color_blend[0] : NULL;
            char dtex[200] = "";
            unsigned dat = 0;

            for (unsigned t = 0; t < draw->fragment.texture_count && t < 6; t++) {
               const struct rwa_texture *tx = draw->fragment.textures[t];

               if (tx == NULL)
                  continue;
               dat += snprintf(dtex + dat, sizeof(dtex) - dat, "%s%u:%ux%u/%u", dat ? " " : "",
                              t, tx->shape.width, tx->shape.height,
                              (unsigned) tx->shape.pixel_format);
               if (dat >= sizeof(dtex))
                  dat = sizeof(dtex) - 1;
            }
            for (unsigned de = 0; de < vst->count && de < 4; de++) {
               const struct pipe_vertex_element *el = &vst->element[de];
               unsigned dei = el->vertex_buffer_index;

               if (dei >= RWA_MAX_VERTEX_BUFFERS || !(vst->stream_mask & (1u << dei)) ||
                   draw->vertex_streams[dei].buffer == NULL)
                  continue;
               {
                  const uint8_t *eb = rwa_buffer_map(draw->vertex_streams[dei].buffer) +
                                      draw->vertex_streams[dei].offset + el->src_offset;

                  fprintf(stderr, "air dump:   elem %u %s off %u stride %u: %02x %02x %02x %02x "
                          "%02x %02x %02x %02x\n", de, util_format_name(el->src_format),
                          el->src_offset, el->src_stride, eb[0], eb[1], eb[2], eb[3], eb[4], eb[5],
                          eb[6], eb[7]);
               }
            }
            fprintf(stderr, "air dump: %s %ux%u at %u,%u..%u,%u, %u verts%s, blend %u %u %u op %u%s%s\n",
                    render->finfo.entry_point ? render->finfo.entry_point : "-", w, h, x0, y0, x1, y1,
                    draw->vertex_count, draw->index_buffer != NULL ? " indexed" : "",
                    dcb ? dcb->blending_enabled : 0, dcb ? dcb->source_rgb_blend_factor : 0,
                    dcb ? dcb->destination_rgb_blend_factor : 0, dcb ? dcb->rgb_blend_operation : 0,
                    dtex[0] ? ", tex " : "", dtex);
            if (draw->scissor != NULL)
               fprintf(stderr, "air dump:   scissor %d,%d %dx%d\n", draw->scissor[0],
                       draw->scissor[1], draw->scissor[2], draw->scissor[3]);
            if (x1 > x0 && y1 > y0) {
               /* a 240x240 window in the middle of the rectangle: a full-screen draw would otherwise
                * copy 10 MB back per draw, and the colour is what is being asked for, not the area. */
               unsigned rw2 = MIN2(240, x1 - x0), rh2 = MIN2(240, y1 - y0);
               unsigned rx = (x0 + x1) / 2 - rw2 / 2, ry = (y0 + y1) / 2 - rh2 / 2;
               unsigned char *dpx = malloc((size_t) rw2 * rh2 * 4);
               char dwhy[128] = { 0 };

               if (dpx != NULL) {
                  if (rwa_texture_read(draw->color[0], 0, 0, (unsigned[3]){ rx, ry, 0 },
                                       (unsigned[3]){ rw2, rh2, 1 }, dpx, 0, dwhy,
                                       sizeof(dwhy)) == 0) {
                     unsigned long long dr = 0, dg = 0, db = 0;
                     unsigned long dn = (unsigned long) rw2 * rh2;
                     const unsigned char *dc = dpx + ((size_t) (rh2 / 2) * rw2 + rw2 / 2) * 4;

                     for (unsigned long k = 0; k + 4 <= dn * 4; k += 4) {
                        db += dpx[k];
                        dg += dpx[k + 1];
                        dr += dpx[k + 2];
                     }
                     fprintf(stderr, "air dump:   after %ux%u at %u,%u: mean rgb %llu %llu %llu, centre %u %u %u %u\n",
                             rw2, rh2, rx, ry, dr / dn, dg / dn, db / dn, dc[2], dc[1], dc[0], dc[3]);
                     {
                        /* (hakios) the four corners of this draw's own rectangle, six pixels in: a rounded
                         * rectangle whose corners are written black shows up here, in the draw that did it. */
                        static const signed char corner_xy[4][2] = { { 1, 1 }, { -1, 1 }, { 1, -1 }, { -1, -1 } };
                        char what[160] = "";

                        for (unsigned ci = 0; ci < 4; ci++) {
                           unsigned cx = (unsigned) CLAMP((int) (corner_xy[ci][0] > 0 ? x1 - 7 : x0 + 6),
                                                          0, (int) w - 1);
                           unsigned cy = (unsigned) CLAMP((int) (corner_xy[ci][1] > 0 ? y1 - 7 : y0 + 6),
                                                          0, (int) h - 1);
                           unsigned char cp[4] = { 0, 0, 0, 0 };
                           char cwhy[64] = { 0 };

                           if (rwa_texture_read(draw->color[0], 0, 0, (unsigned[3]){ cx, cy, 0 },
                                                (unsigned[3]){ 1, 1, 1 }, cp, 0, cwhy,
                                                sizeof(cwhy)) == 0) {
                              size_t at = strlen(what);

                              snprintf(what + at, sizeof(what) - at, "%s%u,%u %u %u %u %u", ci ? " | " : "",
                                       cx, cy, cp[2], cp[1], cp[0], cp[3]);
                           }
                        }
                        if (what[0] != 0)
                           fprintf(stderr, "air dump:   corners %s\n", what);
                     }
                  } else {
                     fprintf(stderr, "air dump:   after: readback refused: %s\n", dwhy);
                  }
                  free(dpx);
               }
            }
         }
      }
   }

   /*
    * (gl1145) RWA_DRAWLOG: one line per display draw, with NO readback. RWA_DUMP's
    * rwa_texture_read re-entered CoreAnimation's display thread and crashed backboardd
    * ("NSArrayM was mutated while being enumerated"); this only names the draw: the fragment
    * function, its target format, blend state and whether it fetches the framebuffer
    * ([[color(n)]] -- framebuffer fetch, the Reduce Transparency material's path).
    */
   if (rc == 0 && RWA_ENV("RWA_DRAWLOG") && draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 && w >= 1000) {
      static time_t last_drawlog;
      static unsigned told_drawlog;
      time_t now_drawlog = time(NULL);
      const struct rwa_color_blend *dlcb =
         render->shape.color_blend_count > 0 ? &render->shape.color_blend[0] : NULL;

      if (now_drawlog != last_drawlog) {
         last_drawlog = now_drawlog;
         told_drawlog = 0;
      }
      if (told_drawlog < 120) {
         told_drawlog++;
         fprintf(stderr,
                 "air draw: %s %ux%u %u verts%s fmt %u blend %u %u %u %u op %u/%u fb %#x tex %u\n",
                 render->finfo.entry_point ? render->finfo.entry_point : "-", w, h,
                 draw->vertex_count, draw->index_buffer != NULL ? " idx" : "",
                 draw->color[0]->shape.pixel_format, dlcb ? dlcb->blending_enabled : 0,
                 dlcb ? dlcb->source_rgb_blend_factor : 0,
                 dlcb ? dlcb->destination_rgb_blend_factor : 0, dlcb ? dlcb->write_mask : 0,
                 dlcb ? dlcb->rgb_blend_operation : 0, dlcb ? dlcb->alpha_blend_operation : 0,
                 render->finfo.fbfetch_targets, draw->fragment.texture_count);
      }
      /* (gl1148) the framebuffer-fetch draws' full attachment/blend/clear state, still no readback */
      if (render->finfo.fbfetch_targets != 0) {
         static time_t last_fb;
         static unsigned told_fb;
         time_t now_fb = time(NULL);
         const struct rwa_color_blend *fb1 =
            render->shape.color_blend_count > 1 ? &render->shape.color_blend[1] : NULL;

         if (now_fb != last_fb) {
            last_fb = now_fb;
            told_fb = 0;
         }
         if (told_fb < 60) {
            told_fb++;
            fprintf(stderr,
                    "air fb: %s %ux%u fb %#x colors %u fmt %u/%u c0 %ux%u/%u c1 %ux%u/%u wm %u/%u blend %u/%u op %u/%u clear %d %.3f\n",
                    render->finfo.entry_point ? render->finfo.entry_point : "-", w, h,
                    render->finfo.fbfetch_targets, render->shape.color_count,
                    render->shape.color_format[0],
                    render->shape.color_count > 1 ? render->shape.color_format[1] : 0,
                    draw->color[0] ? draw->color[0]->shape.width : 0,
                    draw->color[0] ? draw->color[0]->shape.height : 0,
                    draw->color[0] ? draw->color[0]->shape.pixel_format : 0,
                    draw->color_count > 1 && draw->color[1] ? draw->color[1]->shape.width : 0,
                    draw->color_count > 1 && draw->color[1] ? draw->color[1]->shape.height : 0,
                    draw->color_count > 1 && draw->color[1] ? draw->color[1]->shape.pixel_format : 0,
                    dlcb ? dlcb->write_mask : 0, fb1 ? fb1->write_mask : 0,
                    dlcb ? dlcb->blending_enabled : 0, fb1 ? fb1->blending_enabled : 0,
                    dlcb ? dlcb->rgb_blend_operation : 0, fb1 ? fb1->rgb_blend_operation : 0,
                    draw->clear_color != NULL, draw->clear_color ? (double)draw->clear_color[3] : -1.0);
         }
      }
   }

   /* (hakios, air drill) did the icon land? Read the target immediately after a draw that samples a
    * 160..200 pixel icon texture, once a second, and count near-white pixels: the wallpaper is mid-bright,
    * a white icon is tens of thousands of them. */
   if (rwa_probe_on() && rc == 0 && draw->color_count > 0 && draw->color[0] != NULL &&
       draw->color[0]->shape.pixel_format == 80 && draw->fragment.textures != NULL) {
      static time_t last_after;
      time_t now_after = time(NULL);
      bool icon = false;

      for (unsigned t = 0; t < draw->fragment.texture_count; t++) {
         const struct rwa_texture *tx = draw->fragment.textures[t];

         if (tx != NULL && tx->shape.width >= 160 && tx->shape.width <= 200)
            icon = true;
      }
      if (icon && now_after != last_after) {
         unsigned aw = draw->color[0]->shape.width, ah = draw->color[0]->shape.height;
         unsigned char *px = malloc((size_t) aw * ah * 4);
         char awhy[128] = { 0 };

         last_after = now_after;
         if (px != NULL) {
            if (rwa_texture_read(draw->color[0], 0, 0, (unsigned[3]){ 0, 0, 0 },
                                 (unsigned[3]){ aw, ah, 1 }, px, 0, awhy, sizeof(awhy)) == 0) {
               unsigned long wcnt = 0;

               for (size_t k = 0; k + 4 <= (size_t) aw * ah * 4; k += 4)
                  if ((px[k] + px[k + 1] + px[k + 2]) / 3 > 230)
                     wcnt++;
               fprintf(stderr, "air after: right after an icon draw (%ux%u target), %lu near-white\n",
                       aw, ah, wcnt);
            } else {
               fprintf(stderr, "air after: readback refused: %s\n", awhy);
            }
            free(px);
         }
      }
   }

unbind:
   rwa_trace("draw: unbind (rc %d)", rc);
   /* (gl1118) The sampler views and sampler states stay bound for the next draw and are
    * cached per stage; only shader images (which the context does not own a reference to)
    * are taken back here. A texture/sampler being destroyed clears its cached slots first.
    */
   if (fbound.num_images)
      pipe->set_shader_images(pipe, PIPE_SHADER_FRAGMENT, 0, 0, fbound.num_images, NULL);
   if (!render->generated_vertex && vbound.num_images)
      pipe->set_shader_images(pipe, PIPE_SHADER_VERTEX, 0, 0, vbound.num_images, NULL);
   /* The framebuffer is released before the surfaces are destroyed, and both before the
    * caller's next call, which may be rwa_texture_destroy on one of these attachments:
    * a context still holding a surface of a freed resource is the same trap as a bound
    * sampler state (rwa_sampler_destroy).
    */
   /* (hakios) the surfaces are the textures' own now and are destroyed with them, and the framebuffer
    * stays bound: giving it back here is what made every draw re-mark the whole context dirty (see
    * rwa_device's `bound` record). rwa_texture_destroy unbinds it when a bound surface goes away.
    */

   if (air_time_on())
      clock_gettime(CLOCK_MONOTONIC, &t_end);
   rwa_trace("draw end");
   if (air_time_on()) {
      /* (hakios, air drill) the draw's four milliseconds, split. */
      static unsigned long long setup_ns, vbo_ns, tail_ns;
      static unsigned long timed;
      static time_t last_time;

      setup_ns += (unsigned long long) (t_pre.tv_sec - t_begin.tv_sec) * 1000000000ull +
                  (unsigned long long) (t_pre.tv_nsec - t_begin.tv_nsec);
      vbo_ns += (unsigned long long) (t_vbo.tv_sec - t_pre.tv_sec) * 1000000000ull +
                (unsigned long long) (t_vbo.tv_nsec - t_pre.tv_nsec);
      tail_ns += (unsigned long long) (t_end.tv_sec - t_vbo.tv_sec) * 1000000000ull +
                 (unsigned long long) (t_end.tv_nsec - t_vbo.tv_nsec);
      timed++;
      if (RWA_ENV("RWA_TIME")) {
         time_t now = time(NULL);

         if (now != last_time) {
            if (last_time != 0 && timed != 0)
               fprintf(stderr, "air time: %lu draws, %llu us setup, %llu us draw_vbo, %llu us tail "
                       "(%llu us each)\n", timed, setup_ns / 1000, vbo_ns / 1000, tail_ns / 1000,
                       (setup_ns + vbo_ns + tail_ns) / 1000 / timed);
            last_time = now;
            setup_ns = vbo_ns = tail_ns = 0;
            timed = 0;
         }
      }
   }
   return rc;
}
