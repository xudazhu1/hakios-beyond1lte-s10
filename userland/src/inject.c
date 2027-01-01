/*
 * libhakios.dylib: code of ours inside stock Darwin programs.
 *
 * launchd starts the jobs named in INJECT (see build.sh / mkjobs.py) with
 * DYLD_INSERT_LIBRARIES pointing here; dyld honours that because the kernel's AMFI stand-in
 * says so. What is done depends on the program:
 *
 *   backboardd   the window server (CoreAnimation in QuartzCore). There is no GPU, so the
 *                render server must use CoreAnimation's own software rasterizer, and we want to
 *                see why a frame is or is not drawn. The C++ objects are reached by replacing
 *                entries of their virtual tables.
 *                It is also where input enters the system: backboardd is the HID event server,
 *                and without Apple's multitouch driver it has no touch screen. We give it one:
 *                a "virtual" HID service that turns the samples of /dev/hakios-touch into the
 *                events that driver would have sent.
 *
 *                And it does not wait five seconds for an ambient light sensor.
 *
 *   containermanagerd (both of them)
 *                They ask the user manager for the "personas" of the user, of which this
 *                system has none, twenty times a second apart before they give up -- and
 *                everything that needs a container (the window server, for one) waits with
 *                them. Told that personas are not supported, they do not ask.
 *
 * Addresses of things inside the dyld shared cache are those of Darwin userland 16.5 (20F66) for iPhone10,3;
 * every one is checked against what is expected to be there before it is touched.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/stat.h>
#include "scion_bootline.h"
#include "hakios_boot_gate.h"
#include <signal.h>
#include <sys/ucontext.h>
#include <sys/mman.h>
#include <unistd.h>

#include "hakios.gl.h"
#include "hakios.input.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */
#define HAKIOS_GL "/redwood/lib/libhakios.gl.dylib"

static uintptr_t slide;

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* Replace one entry of a virtual table (unslid address `slot`) that must now hold `expected`. */
static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("hakios: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	/* the tables are in read-only memory shared by every process: get a private writable copy of the page */
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

/* ---- backboardd: CA::WindowServer ------------------------------------------------------------ */

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL   /* vtable for CA::WindowServer::AppleCLCDDisplay */
#define VT_EAGL_SERVER          0x1d5b45c58UL   /* vtable for CA::WindowServer::EAGLServer */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))

#define DISPLAY_FLAGS(display)  (*(uint64_t *)((char *)(display) + 0x9f2))
#define DISPLAY_B233(display)   (*(uint8_t *)((char *)(display) + 0x233))

static int (*orig_is_ready)(void *display);
static int (*orig_ignore_update_p)(void *display, void *update);
static uintptr_t (*orig_begin_update)(void *display, void *update);
static uintptr_t (*orig_finish_update)(void *display, void *update, unsigned flags);
static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);

static unsigned calls_ready, calls_ignore, calls_begin, calls_finish, calls_render;
static int last_ready = -1, last_ignore = -1;

static int
my_is_ready(void *display)
{
	int ready = orig_is_ready(display);

	if (ready != last_ready || calls_ready < 3) {
		say("hakios: is_ready -> %d (call %u, flags %#llx, b233 %#x)\n", ready, calls_ready,
		    (unsigned long long)DISPLAY_FLAGS(display), DISPLAY_B233(display));
		last_ready = ready;
	}
	calls_ready++;
	return ready;
}

static int
my_ignore_update_p(void *display, void *update)
{
	int ignore = orig_ignore_update_p(display, update) & 1;

	if (ignore != last_ignore || calls_ignore < 3) {
		uint64_t *q = (uint64_t *)((char *)display + 0x220);

		say("hakios: ignore_update_p -> %d (call %u, flags %#llx, update flags %#x)\n", ignore, calls_ignore,
		    (unsigned long long)DISPLAY_FLAGS(display), *(uint32_t *)((char *)update + 0xf0));
		say("hakios:   display +0x220: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)q[0],
		    (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
		    (unsigned long long)q[5]);
		last_ignore = ignore;
	}
	calls_ignore++;
	return ignore;
}

static uintptr_t
my_begin_update(void *display, void *update)
{
	uintptr_t r = orig_begin_update(display, update);

	if (calls_begin++ < 6) {
		say("hakios: begin_update -> %#lx (flags %#llx)\n", r, (unsigned long long)DISPLAY_FLAGS(display));
	}
	return r;
}

static uintptr_t
my_finish_update(void *display, void *update, unsigned flags)
{
	uintptr_t r = orig_finish_update(display, update, flags);

	if (calls_finish++ < 6) {
		say("hakios: finish_update(%#x) -> %#lx\n", flags, r);
	}
	return r;
}

/*
 * Every frame the server asks for its renderer, and while there is none it tries again to make a
 * Metal and then an OpenGL ES context, which costs a lot and cannot succeed here. One try is enough:
 * without a renderer the server draws with CA::WindowServer::Server::sw_renderer().
 */
static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("hakios: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("hakios: the server has an accelerated renderer (%p)\n", renderer);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	uintptr_t r = orig_render_update(server, update, flags);

	if (calls_render++ < 6) {
		say("hakios: render_update -> %#lx (flags %#x)\n", r, flags ? *flags : 0);
	}
	return r;
}

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each: an
 * image as it is, an image through a colour matrix, a blur of so many samples, ...), and asks
 * its renderer which of them it has. Its OpenGL ES renderer has not half of them (the Metal one
 * has all). Which ones are asked for and missing is worth knowing: said once each.
 * (The last of the ninety, "cst", is not asked about: the OpenGL ES renderer draws it with no
 * program at all. The lock screen's wallpaper goes that way; see plain_draw_begin() in eagl.c.)
 */
#define VT_GLES_CONTEXT         0x1d5b3b540UL   /* vtable for CA::OGL::GLESContext */

static int gl_loaded;                           /* CoreAnimation draws with OpenGL ES (opengl_es() below) */
static void (*gl_function_refused)(unsigned function);  /* our OpenGL ES library keeps count (eagl.c, the census) */
static int (*orig_function_supported)(void *context);

/*
 * Boot-arg glyes=N[,N...]: the renderer is made to answer that it has those functions after all.
 * It has no shader for them, so CoreAnimation draws them with no program -- which is the way the
 * functions it never asks about are drawn, and which our OpenGL ES library stands in for
 * (eagl.c, plain_draw_begin()); without this, what needs such a function is not drawn at all.
 * For finding out what a missing function is for: with it the draw is made, its numbers arrive
 * (function_uniform below), and the picture says whether the thing was that function's.
 */
/*
 * Saying yes to a function the renderer has no shader for is not enough and not safe. Told yes for
 * "sb3" (40) -- the four samples of a shadow's blur, which our OpenGL ES library has a stand-in for
 * (eagl.c, blur4_fragment) -- CoreAnimation takes the way of one it has a shader for, finds none,
 * and the window server dies; it came back every half a minute, with SpringBoard after it, and the
 * stand-in was never reached: a function it asks about and is told yes to is not one it draws with
 * no program. What is needed is to hand it a program where it looks for one, which is another
 * entry of the same table. Until then it is told the truth, and what needs that function is not
 * drawn -- the shadow under a card of the switcher of running applications.
 */
/*
 * Where the window server died. Its crash reports never arrive here -- the kernel says "Failed to
 * send exception EXC_CORPSE_NOTIFY" and that is the end of it -- so a SIGSEGV in CoreAnimation has
 * been a silent restart every half a minute with nothing to go on. This turns one into a line: the
 * address it touched and where it was, both as they would be in the shared cache as built, which
 * "ipsw dyld a2s" turns into a name. Then the signal is let through to kill the process as before.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0;

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)context->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)context->uc_mcontext->__ss.__lr;
	}
	/*
	 * And who called, by walking the frame pointers: on arm64 each frame holds the previous one
	 * at [fp] and its return address at [fp + 8]. The crash itself is usually in a library
	 * function -- strdup of a null name, say -- and the frame that matters is two or three up.
	 */
	char frames[8 * 20 + 1] = "";
	size_t used = 0;
	uintptr_t fp = context != NULL && context->uc_mcontext != NULL ? (uintptr_t)context->uc_mcontext->__ss.__fp : 0;

	for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
		fp = next > fp ? next : 0;      /* the chain only ever goes up the stack */
	}
	say("hakios: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n", signal_number,
	    info != NULL ? info->si_addr : NULL, pc - slide, lr - slide, frames);
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

static void
watch_for_faults(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	/* An Objective-C exception that nobody catches ends in abort(), not in a fault, and a program
	   that dies that way says nothing at all here -- a run that restarted a daemon 31 times was
	   silent until these three were watched as well. */
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
}

/*
 * CoreAnimation's OpenGL ES renderer keeps the source of one fragment shader per function in a
 * table of its own -- unslid 0x1d5b54790, indexed by the function's number -- and the functions it
 * has no shader for are null entries there. That is the whole of "the renderer has no function
 * 40": GLContext::create_shader takes the source from that table, and function_supported answers
 * from the same place. Made to answer yes without the entry, create_shader hands the null to
 * strdup and the window server dies in strlen, which is what glyes=40 did for a whole afternoon.
 *
 * So the way to give the renderer a function is to give it a source. "sb3" (40) is the single
 * pass of a blur -- GaussianBlurFilter::render -> Context::blur_surface ->
 * BlurState::single_pass_blur -- the one that lays the shadow under a card of the switcher of
 * running applications. It is given the same four places as "ds4" (26) and has no weights of its
 * own, so this is ds4's own shader with the weights taken out, in the dialect the others are
 * written in (sampler2DRect, varying, gl_FragData -- the preamble is added by the renderer).
 *
 * Where this stands. With the entry filled the window server no longer dies: thirty-odd crashes a
 * run become none, with glyes=40 as well, and the function really is drawn -- the renderer rewrites
 * our source into its own dialect (sampler2DRect becomes sampler2D) and compiles it, and the
 * picture changes by a level or two across the whole screen where before it did not change at all.
 *
 * What it does not do is bring back a shadow, and the reason is that none was missing. This
 * function was taken up because a note here said the shadow under a card of the switcher was not
 * drawn; that note was reasoning from "the function is refused", not an observation. Against the
 * same frame drawn by CoreAnimation's software renderer -- which draws everything correctly, only
 * slowly -- the edge of a card is the same to the level: 18, 17, 17, then the card. There is no
 * soft falloff there in either, so there is nothing of that kind to restore.
 *
 * Its effect is nil for a second reason worth writing down: the four places reach the shader as
 * varyings that a vertex shader computes from "uniform highp vec2 offset[4]", and the two groups
 * of four numbers function_uniform delivers for it are of the order of 5e-19 -- zero, for a
 * blur. CoreAnimation asks for the single-pass blur exactly when the radius is too small to need
 * the multi-pass one, so the four samples coincide and the pass copies what it was given.
 */
#define CA_SHADER_TABLE         0x1d5b54790UL

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		say("hakios: CoreAnimation's function %u has a shader of its own; left alone\n", function);
		return;
	}
	/* the table is read-only memory shared by every process: a private writable copy of the page */
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hakios: CoreAnimation's function %u: cannot make the table of shaders writable\n", function);
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("hakios: CoreAnimation's function %u (\"sb3\") is given a shader of ours\n", function);
}

static uint8_t say_yes[90];
static int compile_shaders_said;                /* boot-arg glcompile=1: write down every shader source */

static void
functions_said_yes(const char *arguments)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	const char *argument = scion_boot_arg_in(arguments, "glno", NULL);

	/* glno=N[,N...]: and the other way about, for seeing what a function of ours stands in for */
	for (; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 0;
			say("hakios: the renderer will not answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
	argument = scion_boot_arg_in(arguments, "glyes", NULL);
	for (; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 1;
			say("hakios: the renderer will answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
}

/*
 * CA::OGL::Context::compile_shader(const char *) -- slot 0x060 of the same table. The OpenGL ES
 * renderer does not carry its shaders ready-made: it assembles the text of each from a preamble
 * (GLESContext::shader_preamble, slot 0x400) and pieces chosen by what the draw needs, and
 * compiles it here. That makes this the place where it looks for a program, and therefore the
 * place where one can be handed to it for a function it has no pieces for ("sb3", 40: the four
 * samples of a shadow's blur, missing under the cards of the switcher). This writes down what it
 * is asked to compile, so that a run with glyes=40 says whether a source is assembled at all
 * before the window server dies, and what it looks like if so.
 */
static uintptr_t (*orig_compile_shader)(void *context, const char *source);

static uintptr_t
my_compile_shader(void *context, const char *source)
{
	static unsigned told, seen;

	/* that it is called at all is worth one line, because a renderer that compiles nothing here
	   would mean the text is assembled and compiled somewhere this table does not reach */
	if (seen++ == 0) {
		say("hakios: CoreAnimation compiles its shaders through the table (the first of them, %zu characters)\n",
		    source != NULL ? strlen(source) : 0);
	}
	if (compile_shaders_said && told < 24) {
		told++;
		say("hakios: CoreAnimation compiles a shader, %zu characters:\n", source != NULL ? strlen(source) : 0);
		for (size_t at = 0, length = source != NULL ? strlen(source) : 0; at < length; at += 700) {
			say("hakios:  %.700s\n", source + at);
		}
	}
	return orig_compile_shader(context, source);
}

static int
my_function_supported(void *context)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && function < 90 && say_yes[function] && gl_loaded) {
		if (!said[function]) {
			said[function] = 1;
			say("hakios: CoreAnimation's function %u (\"%.3s\"): the renderer is made to say it has it\n",
			    function, names + 4 * function);
		}
		return 1;
	}
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("hakios: CoreAnimation's OpenGL ES renderer has no function %u (\"%.3s\"): what needs it is not drawn\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

/*
 * A function that takes numbers besides its textures (a colour matrix, say) is given them through
 * GLContext::function_uniform(), which hands them to the function's shader. The functions the
 * OpenGL ES renderer has no shader for are drawn all the same, with no program, and their numbers
 * go nowhere. Our OpenGL ES library draws some of those with programs of its own (eagl.c,
 * plain_draw_begin()): it is told the numbers here, and with them the context, in which it
 * finds which function a draw is.
 */
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	/*
	 * Who is calling. Told yes for a function it has no shader for (glyes=40), CoreAnimation gets
	 * this far -- it hands the function its numbers -- and then dies in whatever comes next, which
	 * is where it takes the program for the function out of a table of its own. These addresses,
	 * unslid, name that caller for "ipsw dyld a2s", and it is the only thread to pull: nothing is
	 * ever compiled for the function (no shader arrives at our library), and the compiler is not
	 * reached through the renderer's table either.
	 */
	if (say_yes[function < 90 ? function : 0]) {
		static uint8_t told[90];

		if (function < 90 && !told[function]) {
			told[function] = 1;
			say("hakios: function %u takes its numbers from %#lx %#lx %#lx\n", function,
			    (uintptr_t)__builtin_return_address(0) - slide,
			    (uintptr_t)__builtin_return_address(1) - slide,
			    (uintptr_t)__builtin_return_address(2) - slide);
		}
	}
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

/* ---- backboardd: the window server on Metal or on OpenGL ES ------------------------------------- */

/*
 * With the Metal properties on the accelerator service (boot-arg metal=1) MTLCreateSystemDefaultDevice()
 * answers in every process, and the window server is the first to ask. Its road to Metal has no fork
 * in it: CA::WindowServer::EAGLServer's constructor (0x1883d1544) calls renderer() (0x1882e2548) with a
 * direct branch -- past the virtual table, so my_renderer() above never sees that first call -- and
 * renderer() calls CAMetalContextCreate() (0x18837b718), which is nothing but a dispatch_once around
 * MTLCreateSystemDefaultDevice(). A device that is not nil goes straight into
 * CA::OGL::new_metal_context() (0x18847efcc), where the renderer asks for its shaders:
 *
 *	quartzcore_bundle = [NSBundle bundleWithIdentifier:@"com.apple.QuartzCore"];
 *	assert(quartzcore_bundle != nil);				ogl-metal.mm:3305
 *	metallib_url = [quartzcore_bundle URLForResource:@"default" withExtension:@"metallib"];
 *	assert(metallib_url != nil);					ogl-metal.mm:3308 -- here
 *
 * The bundle is found; the resource is not, because QuartzCore.framework/default.metallib is not in
 * this image (sysimage/select-system.py drops every .metallib under the framework directories). That is
 * fourteen aborts in one boot with launchd restarting the server after each -- logs/135751-run.log --
 * and the window server is the one process that must not crash-loop: nothing is drawn at all while it
 * is down. The road that works here is the other one: renderer() falls back to
 * [EAGLContext initWithAPI:3] and CA::OGL::GLESContext when the device is nil, and behind EAGLContext
 * is our own OpenGL ES (userland/src/eagl.c, Mesa off-screen).
 *
 * So the device is taken out of this process before CoreAnimation can ask for it. Metal keeps every
 * device it has made in one static NSMutableArray, and MTLCreateSystemDefaultDevice() is no more than
 * "if that array holds exactly one object, return it" (its block, 0x181a3442c): an empty array answers
 * nil without a single instruction of Metal's being touched. The array is built on first use, so it
 * has to be asked for first -- and that creates the device object, which is exactly what
 * CoreAnimation's next instruction would have done anyway, so it costs this process nothing it was not
 * already paying. The device is retained and never released on purpose: what our driver's -dealloc
 * would do to a GPU this same process is drawing on through Mesa is not measured.
 *
 * That was every boot until the Metal-on-Vulkan plug-in could serve the window server. Now the device
 * stays where it is in two cases, and is taken out in every other:
 *
 *   camtl=1   any device, for the boot that means to put CoreAnimation on the Metal road deliberately
 *             (which needs QuartzCore's default.metallib in the image, or the assertion above comes back);
 *   no camtl= a device the METAL=vk plug-in opened for the window server, which answers YES to
 *             -hakiosOpenedForWindowServer (src/metalvk/HakiosMetalVK.mm): that plug-in shows backboardd
 *             the device by default when its driver is PanVK (src/hakios_metal_shown.c) and opens it at
 *             once, so a device that is here is one that works, and CoreAnimation draws with Metal.
 *
 * With camtl=0 there is none: the window server keeps OpenGL ES (the plug-in does not show it the device
 * either). A line "-backboardd" in /private/var/db/HakiosMetal.clients does the same from the window
 * server's next start, without a boot (the plug-in reads it).
 */
#define MTL_DEVICE_ARRAY        0x1e1efe9a0UL   /* Metal's static NSMutableArray *_deviceArray */
#define CA_DETECT_DISPLAYS      0x1884da264UL   /* -[CAWindowServer _detectDisplays] */

extern id objc_retain(id object);
extern void objc_release(id object);

static void (*orig_detect_displays)(id server, SEL selector);
static int metal_by_default;    /* no camtl= on the line: the plug-in's device for the window server is kept */

static void
keep_metal_from_core_animation(void)
{
	unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	void (*tell)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id *slot = (id *)(MTL_DEVICE_ARRAY + slide);
	id device, array;
	unsigned long held;

	if (create == NULL) {
		say("hakios: metal: this process has no MTLCreateSystemDefaultDevice; nothing to keep\n");
		return;
	}
	if ((device = create()) == NULL) {
		say("hakios: metal: no device in this process; CoreAnimation keeps OpenGL ES by itself\n");
		return;
	}
	if (metal_by_default) {
		SEL opened = sel_registerName("hakiosOpenedForWindowServer");

		if (((BOOL (*)(id, SEL, SEL))objc_msgSend)(device, sel_registerName("respondsToSelector:"), opened) &&
		    ((BOOL (*)(id, SEL))objc_msgSend)(device, opened)) {
			say("hakios: metal: the window server draws with Metal (%s, opened by the plug-in; camtl=0, or "
			    "-backboardd in /private/var/db/HakiosMetal.clients, keeps OpenGL ES)\n", object_getClassName(device));
			return;
		}
		say("hakios: metal: %s was not opened for the window server by the Metal-on-Vulkan plug-in: "
		    "taken out (camtl=1 would leave it)\n", object_getClassName(device));
	}
	if ((array = *slot) == NULL) {
		say("hakios: metal: a device, but nothing at %#lx; the device list is NOT emptied\n",
		    MTL_DEVICE_ARRAY);
		return;
	}
	if (!((BOOL (*)(id, SEL, Class))objc_msgSend)(array, sel_registerName("isKindOfClass:"),
	    objc_getClass("NSMutableArray"))) {
		say("hakios: metal: %#lx holds a %s, not Metal's device array; left alone\n", MTL_DEVICE_ARRAY,
		    object_getClassName(array));
		return;
	}
	held = ask(array, sel_registerName("count"));
	objc_retain(device);
	tell(array, sel_registerName("removeAllObjects"));
	say("hakios: metal: %s taken out of the window server (%lu in the list, %lu now); "
	    "MTLCreateSystemDefaultDevice() = %s\n", object_getClassName(device), held,
	    ask(array, sel_registerName("count")), create() != NULL ? "A DEVICE STILL" : "nil");
}

/*
 * -[CAWindowServer _detectDisplays] is the caller of CA::WindowServer::AppleDisplay::new_server(),
 * which builds the EAGLServer whose constructor asks for the device: the last Objective-C method on
 * the way in, and the only hook on this path that does not mean writing to Apple's code.
 */
static void
my_detect_displays(id server, SEL selector)
{
	static int once;

	if (!once) {
		once = 1;
		keep_metal_from_core_animation();
	}
	orig_detect_displays(server, selector);
}

static void
window_server_chooses_its_renderer(void)
{
	/* the word camtl= (the whole line: scion_bootline.h) */
	const char *camtl = scion_boot_arg("camtl", NULL);
	Class cls;
	Method method;
	IMP original;

	if (camtl != NULL && atoi(camtl) != 0) {
		say("hakios: camtl=1: CoreAnimation may have the Metal device (it needs "
		    "QuartzCore.framework/default.metallib in the image)\n");
		return;
	}
	metal_by_default = camtl == NULL;
	cls = objc_getClass("CAWindowServer");
	method = cls ? class_getInstanceMethod(cls, sel_registerName("_detectDisplays")) : NULL;
	original = method ? method_getImplementation(method) : NULL;
	if (original == NULL || (uintptr_t)original != CA_DETECT_DISPLAYS + slide) {
		say("hakios: -[CAWindowServer _detectDisplays]: found %#lx, not what was expected; left alone, "
		    "and CoreAnimation may take the Metal road\n", original ? (uintptr_t)original - slide : 0);
		return;
	}
	orig_detect_displays = (void (*)(id, SEL))original;
	method_setImplementation(method, (IMP)my_detect_displays);
}

static void
window_server_fixes(void)
{
	window_server_chooses_its_renderer();
	orig_is_ready = replace_virtual("is_ready", VSLOT(VT_APPLE_CLCD_DISPLAY, 0xb0), 0x1882f0908UL, my_is_ready);
	orig_ignore_update_p = replace_virtual("ignore_update_p", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x138), 0x1882e0c90UL,
	    my_ignore_update_p);
	orig_begin_update = replace_virtual("begin_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x170), 0x1882ddda4UL,
	    my_begin_update);
	orig_finish_update = replace_virtual("finish_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x178), 0x1882c8568UL,
	    my_finish_update);
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL,
	    my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		/* always, because the boot-args are read in another place than this and the order of the
		   two is not ours to rely on; the hook writes nothing unless glcompile=1 */
		orig_compile_shader = (uintptr_t (*)(void *, const char *))replace_virtual("compile_shader",
		    VSLOT(VT_GLES_CONTEXT, 0x060), 0x1883fc808UL, my_compile_shader);
		say("hakios: the shader compiler of CoreAnimation is %s\n", orig_compile_shader ? "watched" : "NOT watched");
		watch_for_faults();
		if (scion_boot_arg_is("glsb3", "1")) {
			give_the_renderer_a_shader(40, shadow_blur_source);
		}
	}
	say("hakios: window server hooks %s\n", orig_is_ready && orig_ignore_update_p && orig_begin_update &&
	    orig_finish_update && orig_renderer && orig_render_update ? "installed" : "INCOMPLETE");
}

/* diag_start_xudaz */
/*
 * gl1433: temporary backboardd screen recording diagnostics. Dump the CAWindowServerDisplay /
 * CADisplay method lists once, the CAWindowServer display list every two seconds, and hook a few
 * simple display setters if present, to see what backboardd does (or does not do) for the
 * Wireless display around recording.
 */
static const char *
bk_obj_desc(id obj, char *buf, size_t room)
{
	id desc;
	const char *u;

	buf[0] = '?';
	buf[1] = '\0';
	if (obj == nil) {
		return "(nil)";
	}
	desc = ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName("description"));
	if (desc == nil) {
		return "?";
	}
	u = ((const char *(*)(id, SEL))objc_msgSend)(desc, sel_registerName("UTF8String"));
	if (u == NULL) {
		return "?";
	}
	snprintf(buf, room, "%s", u);
	return buf;
}

static void
bk_dump_methods(const char *class_name)
{
	Class cls = objc_getClass(class_name);
	unsigned int count = 0, i;
	Method *methods;

	if (cls == NULL) {
		say("hakios bk: class %s not found\n", class_name);
		return;
	}
	methods = class_copyMethodList(cls, &count);
	say("hakios bk: %s has %u instance methods\n", class_name, count);
	for (i = 0; methods != NULL && i < count && i < 200; i++) {
		const char *name = sel_getName(method_getName(methods[i]));
		const char *types = method_getTypeEncoding(methods[i]);

		say("hakios bk: method %s -%s %s\n", class_name, name != NULL ? name : "?",
		    types != NULL ? types : "?");
	}
	if (methods != NULL) {
		free(methods);
	}
}

static void
bk_dump_displays(void)
{
	Class cls = objc_getClass("CAWindowServer");
	id server = nil;
	id list = nil;
	CFIndex count, i;

	if (cls == NULL) {
		say("hakios bk: CAWindowServer not found\n");
		return;
	}
	if (class_getClassMethod(cls, sel_registerName("serverIfRunning")) != NULL) {
		server = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("serverIfRunning"));
	} else if (class_getClassMethod(cls, sel_registerName("server")) != NULL) {
		server = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("server"));
	} else {
		say("hakios bk: no +[CAWindowServer serverIfRunning] or server\n");
		return;
	}
	if (server == nil) {
		say("hakios bk: CAWindowServer server is nil\n");
		return;
	}
	if (class_getInstanceMethod(cls, sel_registerName("displays")) == NULL) {
		say("hakios bk: no -[CAWindowServer displays]\n");
		return;
	}
	list = ((id (*)(id, SEL))objc_msgSend)(server, sel_registerName("displays"));
	if (list == nil) {
		say("hakios bk: displays is nil\n");
		return;
	}
	count = CFArrayGetCount((CFArrayRef)list);
	say("hakios bk: displays count=%ld\n", (long)count);
	for (i = 0; i < count && i < 8; i++) {
		id d = (id)CFArrayGetValueAtIndex((CFArrayRef)list, i);
		char buf[200];

		say("hakios bk: display[%ld] class=%s desc=%s\n", (long)i, object_getClassName(d),
		    bk_obj_desc(d, buf, sizeof(buf)));
	}
}

#define BK_MAX_SETTERS 8
static IMP bk_orig_id[BK_MAX_SETTERS];
static char bk_id_name[BK_MAX_SETTERS][64];
static int bk_id_n;
static IMP bk_orig_bool[BK_MAX_SETTERS];
static char bk_bool_name[BK_MAX_SETTERS][64];
static int bk_bool_n;

static void bk_void1_id(id self, SEL cmd, id arg);
static void bk_void1_bool(id self, SEL cmd, BOOL arg);

static void
bk_hook_setter_id(const char *class_name, const char *selector)
{
	Class cls = objc_getClass(class_name);
	Method m;
	const char *types;

	if (cls == NULL) {
		say("hakios bk: setter: class %s not found\n", class_name);
		return;
	}
	m = class_getInstanceMethod(cls, sel_registerName(selector));
	if (m == NULL) {
		say("hakios bk: setter: -[%s %s] not found\n", class_name, selector);
		return;
	}
	types = method_getTypeEncoding(m);
	if (types == NULL || strcmp(types, "v@:@") != 0 || bk_id_n >= BK_MAX_SETTERS) {
		say("hakios bk: setter: -[%s %s] types=%s, skip\n", class_name, selector,
		    types != NULL ? types : "?");
		return;
	}
	bk_orig_id[bk_id_n] = method_setImplementation(m, (IMP)bk_void1_id);
	snprintf(bk_id_name[bk_id_n], sizeof(bk_id_name[0]), "%s", selector);
	say("hakios bk: setter: hooked -[%s %s] old=%p\n", class_name, selector,
	    (void *)(uintptr_t)bk_orig_id[bk_id_n]);
	bk_id_n++;
}

static void
bk_hook_setter_bool(const char *class_name, const char *selector)
{
	Class cls = objc_getClass(class_name);
	Method m;
	const char *types;

	if (cls == NULL) {
		say("hakios bk: setter: class %s not found\n", class_name);
		return;
	}
	m = class_getInstanceMethod(cls, sel_registerName(selector));
	if (m == NULL) {
		say("hakios bk: setter: -[%s %s] not found\n", class_name, selector);
		return;
	}
	types = method_getTypeEncoding(m);
	if (types == NULL || (strcmp(types, "v@:B") != 0 && strcmp(types, "v@:c") != 0) ||
	    bk_bool_n >= BK_MAX_SETTERS) {
		say("hakios bk: setter: -[%s %s] types=%s, skip\n", class_name, selector,
		    types != NULL ? types : "?");
		return;
	}
	bk_orig_bool[bk_bool_n] = method_setImplementation(m, (IMP)bk_void1_bool);
	snprintf(bk_bool_name[bk_bool_n], sizeof(bk_bool_name[0]), "%s", selector);
	say("hakios bk: setter: hooked -[%s %s] types=%s old=%p\n", class_name, selector, types,
	    (void *)(uintptr_t)bk_orig_bool[bk_bool_n]);
	bk_bool_n++;
}

static void
bk_void1_id(id self, SEL cmd, id arg)
{
	IMP orig = NULL;
	char buf[120];
	int i;

	for (i = 0; i < bk_id_n; i++) {
		if (sel_isEqual(cmd, sel_registerName(bk_id_name[i]))) {
			orig = bk_orig_id[i];
			break;
		}
	}
	say("hakios bk: -[%s %s] arg=%s:%s\n", object_getClassName(self), sel_getName(cmd),
	    arg != nil ? object_getClassName(arg) : "(nil)", bk_obj_desc(arg, buf, sizeof(buf)));
	if (orig != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)orig)(self, cmd, arg);
	}
}

static void
bk_void1_bool(id self, SEL cmd, BOOL arg)
{
	IMP orig = NULL;
	int i;

	for (i = 0; i < bk_bool_n; i++) {
		if (sel_isEqual(cmd, sel_registerName(bk_bool_name[i]))) {
			orig = bk_orig_bool[i];
			break;
		}
	}
	say("hakios bk: -[%s %s] arg=%d\n", object_getClassName(self), sel_getName(cmd), (int)arg);
	if (orig != NULL) {
		((void (*)(id, SEL, BOOL))(uintptr_t)orig)(self, cmd, arg);
	}
}

static void *
bk_diag_thread(void *unused)
{
	int i;

	sleep(3);
	bk_dump_methods("CAWindowServerDisplay");
	bk_dump_methods("CADisplay");
	bk_dump_displays();
	for (i = 0; i < 24; i++) {
		sleep(2);
		bk_dump_displays();
	}
	return NULL;
}

static void
gl1433_backboard_diag_install(void)
{
	pthread_t thread;

	if (pthread_create(&thread, NULL, bk_diag_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}
/* diag_end_xudaz */

/* diag_start_xudaz */
/*
 * gl1434: temporary backboardd diagnostics for the recording frame path. Hook the IOMobileFramebuffer
 * virtual display entry points and the QuartzCore IOMFBFlipBook / CAWindowServerDisplay methods to
 * see whether anything ever calls SwapEnd/submit (ssub), from where, and with what result.
 */
extern void sys_icache_invalidate(void *start, size_t len);

static int
bk144_is_pcrel(uint32_t w)
{
	if ((w & 0x9f000000u) == 0x10000000u || (w & 0x9f000000u) == 0x90000000u) {
		return 1;
	}
	if ((w & 0x3b000000u) == 0x18000000u) {
		return 1;
	}
	if ((w & 0x7c000000u) == 0x14000000u) {
		return 1;
	}
	if ((w & 0xff000010u) == 0x54000000u) {
		return 1;
	}
	if ((w & 0x7e000000u) == 0x34000000u || (w & 0x7e000000u) == 0x36000000u) {
		return 1;
	}
	return 0;
}

static void *
bk144_patch_head(const char *name, uintptr_t va_static, void *replacement)
{
	uint32_t insns[4];
	uint8_t *tramp;
	uintptr_t va = va_static + slide;
	uintptr_t start_page, end_page, len;
	int i;

	memcpy(insns, (const void *)va, sizeof(insns));
	for (i = 0; i < 4; i++) {
		if (bk144_is_pcrel(insns[i])) {
			say("hakios bk: gl1434 hook %s: PC-relative head #%d %#x, skip\n", name, i, insns[i]);
			return NULL;
		}
	}
	tramp = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (tramp == MAP_FAILED) {
		say("hakios bk: gl1434 hook %s: mmap failed\n", name);
		return NULL;
	}
	memcpy(tramp, insns, 16);
	*(uint32_t *)(tramp + 16) = 0x58000050u;
	*(uint32_t *)(tramp + 20) = 0xd61f0200u;
	*(uint64_t *)(tramp + 24) = (uint64_t)(va + 16);
	if (mprotect(tramp, 4096, PROT_READ | PROT_EXEC) != 0) {
		say("hakios bk: gl1434 hook %s: mprotect tramp failed, skip\n", name);
		munmap(tramp, 4096);
		return NULL;
	}
	start_page = va & ~(uintptr_t)(vm_page_size - 1);
	end_page = (va + 16 + vm_page_size - 1) & ~(uintptr_t)(vm_page_size - 1);
	len = end_page - start_page;
	if (vm_protect(mach_task_self(), (vm_address_t)start_page, len, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hakios bk: gl1434 hook %s: vm_protect RW failed, skip\n", name);
		munmap(tramp, 4096);
		return NULL;
	}
	*(uint32_t *)(va + 0) = 0x58000050u;
	*(uint32_t *)(va + 4) = 0xd61f0200u;
	*(uint64_t *)(va + 8) = (uint64_t)(uintptr_t)replacement;
	(void)vm_protect(mach_task_self(), (vm_address_t)start_page, len, FALSE,
	    VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)va, 16);
	sys_icache_invalidate(tramp, 32);
	say("hakios bk: gl1434 hook %s @ %p (%#lx) -> %p tramp=%p head=%#x,%#x,%#x,%#x\n", name,
	    (void *)va, (unsigned long)va_static, replacement, (void *)tramp, insns[0], insns[1], insns[2],
	    insns[3]);
	return tramp;
}

static int
bk144_log_now(unsigned long n, unsigned long first, unsigned long every)
{
	return n <= first || (n % every) == 1;
}

/* ---- IOMobileFramebuffer.framework entry points (backboardd process) ---- */

static int (*real_iomfb_set_virtual_mode)(void *, uint32_t, uint32_t);
static int (*real_iomfb_ready_for_swap)(void *, void *, uint64_t);
static int (*real_iomfb_get_wireless)(void *, uint64_t, void *, uint64_t, double, double);
static int (*real_iomfb_swap_begin_v)(void *, uint64_t);
static int (*real_iomfb_swap_end_v)(void *, uint64_t);
static int (*real_iomfb_enable_vsync)(void *, uint32_t, void *, void *);
static unsigned long c_set_vm, c_ready, c_wireless, c_swap_b, c_swap_e, c_vsync_en;

static int
my_iomfb_set_virtual_mode(void *fb, uint32_t a1, uint32_t a2)
{
	unsigned long n = __atomic_add_fetch(&c_set_vm, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r = real_iomfb_set_virtual_mode(fb, a1, a2);

	if (bk144_log_now(n, 8, 60)) {
		say("hakios bk: gl1434 setVirtualMode #%lu fb=%p a1=%u a2=%u -> %d caller=%p rel=%#lx\n", n,
		    fb, a1, a2, r, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_iomfb_ready_for_swap(void *fb, void *a1, uint64_t a2)
{
	unsigned long n = __atomic_add_fetch(&c_ready, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r = real_iomfb_ready_for_swap(fb, a1, a2);

	if (bk144_log_now(n, 6, 120)) {
		say("hakios bk: gl1434 ReadyForSwap #%lu fb=%p a1=%p a2=%#llx -> %d caller=%p rel=%#lx\n", n,
		    fb, a1, (unsigned long long)a2, r, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_iomfb_get_wireless(void *fb, uint64_t a1, void *a2, uint64_t a3, double d0, double d1)
{
	unsigned long n = __atomic_add_fetch(&c_wireless, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r = real_iomfb_get_wireless(fb, a1, a2, a3, d0, d1);

	if (bk144_log_now(n, 6, 120)) {
		say("hakios bk: gl1434 GetWirelessSurface #%lu fb=%p a1=%#llx a2=%p a3=%#llx d0=%g d1=%g -> %d caller=%p rel=%#lx\n",
		    n, fb, (unsigned long long)a1, a2, (unsigned long long)a3, d0, d1, r, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_iomfb_swap_begin_v(void *fb, uint64_t a1)
{
	unsigned long n = __atomic_add_fetch(&c_swap_b, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r = real_iomfb_swap_begin_v(fb, a1);

	if (bk144_log_now(n, 6, 120)) {
		say("hakios bk: gl1434 SwapBegin(v) #%lu fb=%p a1=%#llx -> %d caller=%p rel=%#lx\n", n, fb,
		    (unsigned long long)a1, r, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_iomfb_swap_end_v(void *fb, uint64_t a1)
{
	unsigned long n = __atomic_add_fetch(&c_swap_e, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r = real_iomfb_swap_end_v(fb, a1);

	if (bk144_log_now(n, 6, 120)) {
		say("hakios bk: gl1434 SwapEnd(v) #%lu fb=%p a1=%#llx -> %d caller=%p rel=%#lx\n", n, fb,
		    (unsigned long long)a1, r, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_iomfb_enable_vsync(void *fb, uint32_t type, void *cb, void *ctx)
{
	unsigned long n = __atomic_add_fetch(&c_vsync_en, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r = real_iomfb_enable_vsync(fb, type, cb, ctx);

	if (bk144_log_now(n, 8, 60)) {
		say("hakios bk: gl1434 EnableVSync #%lu fb=%p type=%u cb=%p ctx=%p -> %d caller=%p rel=%#lx\n", n,
		    fb, type, cb, ctx, r, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

/* ---- QuartzCore CA::WindowServer IOMFBFlipBook methods ---- */

static uint64_t (*real_fb_enter)(void *, uint64_t);
static uint64_t (*real_fb_exit)(void *, uint64_t);
static uint64_t (*real_fb_suspend)(void *, uint64_t);
static uint64_t (*real_fb_resume)(void *, uint64_t);
static unsigned long c_fb_enter, c_fb_exit, c_fb_susp, c_fb_res;

static uint64_t
my_fb_enter(void *self, uint64_t a1)
{
	unsigned long n = __atomic_add_fetch(&c_fb_enter, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	uint64_t r = real_fb_enter(self, a1);

	if (bk144_log_now(n, 8, 60)) {
		say("hakios bk: gl1434 FlipBook::_enter #%lu self=%p a1=%#llx -> %#llx caller=%p\n", n, self,
		    (unsigned long long)a1, (unsigned long long)r, caller);
	}
	return r;
}

static uint64_t
my_fb_exit(void *self, uint64_t a1)
{
	unsigned long n = __atomic_add_fetch(&c_fb_exit, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	uint64_t r = real_fb_exit(self, a1);

	if (bk144_log_now(n, 8, 60)) {
		say("hakios bk: gl1434 FlipBook::_exit #%lu self=%p a1=%#llx -> %#llx caller=%p\n", n, self,
		    (unsigned long long)a1, (unsigned long long)r, caller);
	}
	return r;
}

static uint64_t
my_fb_suspend(void *self, uint64_t a1)
{
	unsigned long n = __atomic_add_fetch(&c_fb_susp, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	uint64_t r = real_fb_suspend(self, a1);

	if (bk144_log_now(n, 8, 60)) {
		say("hakios bk: gl1434 FlipBook::_suspend #%lu self=%p a1=%#llx -> %#llx caller=%p\n", n, self,
		    (unsigned long long)a1, (unsigned long long)r, caller);
	}
	return r;
}

static uint64_t
my_fb_resume(void *self, uint64_t a1)
{
	unsigned long n = __atomic_add_fetch(&c_fb_res, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	uint64_t r = real_fb_resume(self, a1);

	if (bk144_log_now(n, 8, 60)) {
		say("hakios bk: gl1434 FlipBook::_resume #%lu self=%p a1=%#llx -> %#llx caller=%p\n", n, self,
		    (unsigned long long)a1, (unsigned long long)r, caller);
	}
	return r;
}

/* ---- QuartzCore CAWindowServerDisplay ObjC methods ---- */

static IMP orig_present_surface, orig_can_update, orig_add_clone, orig_add_clone_opt, orig_remove_clone;
static IMP orig_is_blanked, orig_set_blanked, orig_is_mirroring, orig_set_mirroring, orig_set_enabled;
static unsigned long c_present, c_can_update, c_add_clone, c_add_clone_opt, c_remove_clone;
static unsigned long c_is_blanked, c_set_blanked, c_is_mirroring, c_set_mirroring, c_set_enabled;

static IMP
bk144_hook_method(const char *cls_name, const char *sel_name, uintptr_t expect_static, IMP repl)
{
	Class cls = objc_getClass(cls_name);
	Method m;
	IMP old;

	if (cls == NULL) {
		say("hakios bk: gl1434 method %s: class not found\n", cls_name);
		return NULL;
	}
	m = class_getInstanceMethod(cls, sel_registerName(sel_name));
	if (m == NULL) {
		say("hakios bk: gl1434 method %s %s: not found\n", cls_name, sel_name);
		return NULL;
	}
	old = method_getImplementation(m);
	if (expect_static != 0 && (uintptr_t)old - slide != expect_static) {
		say("hakios bk: gl1434 method %s %s: old=%p (%#lx), expected %#lx, skip\n", cls_name,
		    sel_name, (void *)old, (unsigned long)((uintptr_t)old - slide), (unsigned long)expect_static);
		return NULL;
	}
	method_setImplementation(m, repl);
	say("hakios bk: gl1434 method %s %s: old=%p (%#lx) hooked\n", cls_name, sel_name, (void *)old,
	    (unsigned long)((uintptr_t)old - slide));
	return old;
}

static void
my_present_surface(id self, SEL cmd, void *surface, id options)
{
	unsigned long n = __atomic_add_fetch(&c_present, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 120)) {
		char buf[160];

		say("hakios bk: gl1434 -presentSurface:withOptions: #%lu self=%p(%s) surface=%p options=%p caller=%p rel=%#lx\n",
		    n, (void *)self, bk_obj_desc(self, buf, sizeof(buf)), surface, (void *)options, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_present_surface != NULL) {
		((void (*)(id, SEL, void *, id))(uintptr_t)orig_present_surface)(self, cmd, surface, options);
	}
}

static BOOL
my_can_update(id self, SEL cmd, BOOL flag)
{
	unsigned long n = __atomic_add_fetch(&c_can_update, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	BOOL r = NO;

	if (orig_can_update != NULL) {
		r = ((BOOL (*)(id, SEL, BOOL))(uintptr_t)orig_can_update)(self, cmd, flag);
	}
	if (bk144_log_now(n, 10, 120)) {
		char buf[160];

		say("hakios bk: gl1434 -canUpdate: #%lu self=%p(%s) flag=%d -> %d caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, buf, sizeof(buf)), (int)flag, (int)r, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static void
my_add_clone(id self, SEL cmd, id arg)
{
	unsigned long n = __atomic_add_fetch(&c_add_clone, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 60)) {
		char b1[160], b2[160];

		say("hakios bk: gl1434 -addClone: #%lu self=%p(%s) arg=%p(%s) caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, b1, sizeof(b1)), (void *)arg, bk_obj_desc(arg, b2, sizeof(b2)),
		    caller, (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_add_clone != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)orig_add_clone)(self, cmd, arg);
	}
}

static void
my_add_clone_opt(id self, SEL cmd, id arg, id options)
{
	unsigned long n = __atomic_add_fetch(&c_add_clone_opt, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 60)) {
		char b1[160], b2[160];

		say("hakios bk: gl1434 -addClone:options: #%lu self=%p(%s) arg=%p(%s) options=%p caller=%p rel=%#lx\n",
		    n, (void *)self, bk_obj_desc(self, b1, sizeof(b1)), (void *)arg, bk_obj_desc(arg, b2, sizeof(b2)),
		    (void *)options, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_add_clone_opt != NULL) {
		((void (*)(id, SEL, id, id))(uintptr_t)orig_add_clone_opt)(self, cmd, arg, options);
	}
}

static void
my_remove_clone(id self, SEL cmd, id arg)
{
	unsigned long n = __atomic_add_fetch(&c_remove_clone, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 60)) {
		char b1[160], b2[160];

		say("hakios bk: gl1434 -removeClone: #%lu self=%p(%s) arg=%p(%s) caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, b1, sizeof(b1)), (void *)arg, bk_obj_desc(arg, b2, sizeof(b2)),
		    caller, (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_remove_clone != NULL) {
		((void (*)(id, SEL, id))(uintptr_t)orig_remove_clone)(self, cmd, arg);
	}
}

static BOOL
my_is_blanked(id self, SEL cmd)
{
	unsigned long n = __atomic_add_fetch(&c_is_blanked, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	BOOL r = NO;

	if (orig_is_blanked != NULL) {
		r = ((BOOL (*)(id, SEL))(uintptr_t)orig_is_blanked)(self, cmd);
	}
	if (bk144_log_now(n, 10, 120)) {
		char buf[160];

		say("hakios bk: gl1434 -isBlanked #%lu self=%p(%s) -> %d caller=%p rel=%#lx\n", n, (void *)self,
		    bk_obj_desc(self, buf, sizeof(buf)), (int)r, caller, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static void
my_set_blanked(id self, SEL cmd, BOOL flag)
{
	unsigned long n = __atomic_add_fetch(&c_set_blanked, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 60)) {
		char buf[160];

		say("hakios bk: gl1434 -setBlanked: #%lu self=%p(%s) flag=%d caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, buf, sizeof(buf)), (int)flag, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_set_blanked != NULL) {
		((void (*)(id, SEL, BOOL))(uintptr_t)orig_set_blanked)(self, cmd, flag);
	}
}

static BOOL
my_is_mirroring(id self, SEL cmd)
{
	unsigned long n = __atomic_add_fetch(&c_is_mirroring, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	BOOL r = NO;

	if (orig_is_mirroring != NULL) {
		r = ((BOOL (*)(id, SEL))(uintptr_t)orig_is_mirroring)(self, cmd);
	}
	if (bk144_log_now(n, 10, 120)) {
		char buf[160];

		say("hakios bk: gl1434 -isMirroringEnabled #%lu self=%p(%s) -> %d caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, buf, sizeof(buf)), (int)r, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static void
my_set_mirroring(id self, SEL cmd, BOOL flag)
{
	unsigned long n = __atomic_add_fetch(&c_set_mirroring, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 60)) {
		char buf[160];

		say("hakios bk: gl1434 -setMirroringEnabled: #%lu self=%p(%s) flag=%d caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, buf, sizeof(buf)), (int)flag, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_set_mirroring != NULL) {
		((void (*)(id, SEL, BOOL))(uintptr_t)orig_set_mirroring)(self, cmd, flag);
	}
}

static void
my_set_enabled(id self, SEL cmd, BOOL flag)
{
	unsigned long n = __atomic_add_fetch(&c_set_enabled, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);

	if (bk144_log_now(n, 10, 60)) {
		char buf[160];

		say("hakios bk: gl1434 -setEnabled: #%lu self=%p(%s) flag=%d caller=%p rel=%#lx\n", n,
		    (void *)self, bk_obj_desc(self, buf, sizeof(buf)), (int)flag, caller,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	if (orig_set_enabled != NULL) {
		((void (*)(id, SEL, BOOL))(uintptr_t)orig_set_enabled)(self, cmd, flag);
	}
}

static void *
bk144_count_thread(void *unused)
{
	int i;

	for (i = 0; i < 60; i++) {
		sleep(2);
		say("hakios bk: gl1434 cntA setVM=%lu ready=%lu wire=%lu swB=%lu swE=%lu vsy=%lu fbe=%lu fbx=%lu fbs=%lu fbr=%lu\n",
		    c_set_vm, c_ready, c_wireless, c_swap_b, c_swap_e, c_vsync_en, c_fb_enter, c_fb_exit,
		    c_fb_susp, c_fb_res);
		say("hakios bk: gl1434 cntB prs=%lu cu=%lu ac=%lu aco=%lu rc=%lu ib=%lu sb=%lu im=%lu sm=%lu se=%lu\n",
		    c_present, c_can_update, c_add_clone, c_add_clone_opt, c_remove_clone, c_is_blanked,
		    c_set_blanked, c_is_mirroring, c_set_mirroring, c_set_enabled);
	}
	return NULL;
}

static void
gl1434_backboard_diag_install(void)
{
	pthread_t thread;

	/* IOMobileFramebuffer.framework virtual display entry points */
	real_iomfb_set_virtual_mode = (int (*)(void *, uint32_t, uint32_t))bk144_patch_head(
	    "iomfb_setVirtualMode", 0x1af1c8d28UL, (void *)my_iomfb_set_virtual_mode);
	real_iomfb_ready_for_swap = (int (*)(void *, void *, uint64_t))bk144_patch_head(
	    "iomfb_ReadyForSwap", 0x1af1c7a38UL, (void *)my_iomfb_ready_for_swap);
	real_iomfb_get_wireless = (int (*)(void *, uint64_t, void *, uint64_t, double, double))bk144_patch_head(
	    "iomfb_GetWirelessSurfaceWithOptions", 0x1af1c7b68UL, (void *)my_iomfb_get_wireless);
	real_iomfb_swap_begin_v = (int (*)(void *, uint64_t))bk144_patch_head(
	    "iomfb_VirtualSwapBegin", 0x1af1c8fd8UL, (void *)my_iomfb_swap_begin_v);
	real_iomfb_swap_end_v = (int (*)(void *, uint64_t))bk144_patch_head(
	    "iomfb_VirtualSwapEnd", 0x1af1c9058UL, (void *)my_iomfb_swap_end_v);
	real_iomfb_enable_vsync = (int (*)(void *, uint32_t, void *, void *))bk144_patch_head(
	    "iomfb_EnableVSyncNotifications", 0x1af1c945cUL, (void *)my_iomfb_enable_vsync);

	/* QuartzCore CA::WindowServer IOMFBFlipBook methods */
	real_fb_enter = (uint64_t (*)(void *, uint64_t))bk144_patch_head(
	    "FlipBook::_enter", 0x188434ad0UL, (void *)my_fb_enter);
	real_fb_exit = (uint64_t (*)(void *, uint64_t))bk144_patch_head(
	    "FlipBook::_exit", 0x188434cd4UL, (void *)my_fb_exit);
	real_fb_suspend = (uint64_t (*)(void *, uint64_t))bk144_patch_head(
	    "FlipBook::_suspend", 0x188434e3cUL, (void *)my_fb_suspend);
	real_fb_resume = (uint64_t (*)(void *, uint64_t))bk144_patch_head(
	    "FlipBook::_resume", 0x188434f44UL, (void *)my_fb_resume);

	/* QuartzCore CAWindowServerDisplay methods (ObjC IMP replacement) */
	orig_present_surface = bk144_hook_method("CAWindowServerDisplay", "presentSurface:withOptions:",
	    0x1884dfcc8UL, (IMP)my_present_surface);
	orig_can_update = bk144_hook_method("CAWindowServerDisplay", "canUpdate:", 0x1884df9bcUL,
	    (IMP)my_can_update);
	orig_add_clone = bk144_hook_method("CAWindowServerDisplay", "addClone:", 0x1884dc934UL,
	    (IMP)my_add_clone);
	orig_add_clone_opt = bk144_hook_method("CAWindowServerDisplay", "addClone:options:", 0x1884dc378UL,
	    (IMP)my_add_clone_opt);
	orig_remove_clone = bk144_hook_method("CAWindowServerDisplay", "removeClone:", 0x1884dc93cUL,
	    (IMP)my_remove_clone);
	orig_is_blanked = bk144_hook_method("CAWindowServerDisplay", "isBlanked", 0x1884dcd14UL,
	    (IMP)my_is_blanked);
	orig_set_blanked = bk144_hook_method("CAWindowServerDisplay", "setBlanked:", 0x18838b298UL,
	    (IMP)my_set_blanked);
	orig_is_mirroring = bk144_hook_method("CAWindowServerDisplay", "isMirroringEnabled", 0x1884e1374UL,
	    (IMP)my_is_mirroring);
	orig_set_mirroring = bk144_hook_method("CAWindowServerDisplay", "setMirroringEnabled:", 0x1884e1380UL,
	    (IMP)my_set_mirroring);
	orig_set_enabled = bk144_hook_method("CAWindowServerDisplay", "setEnabled:", 0UL, (IMP)my_set_enabled);

	if (pthread_create(&thread, NULL, bk144_count_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}
/* diag_end_xudaz */

/* diag_start_xudaz */
/*
 * gl1435: gl1434 showed the QuartzCore IOMFB display update path calls SwapBegin and
 * GetWirelessSurfaceWithOptions every frame but never reaches IOMobileFramebufferSwapEnd.
 * Static analysis puts the deciding branch at 0x18831fc68 (render/copy layers into the wireless
 * surface, which calls the surface vtable +0xa0 -> 0x188321ff0 scale_iosurface): when it returns
 * bit0=0 the function takes the "failed to copy main layer" exit and skips SwapEnd. Hook the
 * surface wrapper (0x18834c7d0), the render/copy entry and scale_iosurface to see their
 * arguments, return values (and object vptrs) without changing behaviour.
 */
static int (*real_bk145_render_copy)(void *, void *, void *, uint32_t, uint32_t, void *, void *);
static int (*real_bk145_scale_iso)(void *, void *, uint32_t, uint32_t, void *, void *, float);
static void *(*real_bk145_wrap_surface)(void *, void *, uint32_t, uint32_t);
static unsigned long c145_render, c145_render_ok, c145_render_fail;
static unsigned long c145_scale, c145_scale_ok, c145_scale_fail;
static unsigned long c145_wrap, c145_wrap_null;
/* gl1436: id getter 0x18dbb8664 used by scale_iosurface's equality test, and eq/ne counters */
static uint64_t (*bk145_id_of)(void *);
static unsigned long c145_ideq, c145_idne;

static void
bk145_fourcc(uint32_t f, char out[5])
{
	int i;

	out[0] = (char)((f >> 24) & 0xff);
	out[1] = (char)((f >> 16) & 0xff);
	out[2] = (char)((f >> 8) & 0xff);
	out[3] = (char)(f & 0xff);
	out[4] = 0;
	for (i = 0; i < 4; i++) {
		if (out[i] < 32 || out[i] > 126) {
			out[i] = '?';
		}
	}
}

static void *
bk145_read_vptr(const void *p)
{
	uintptr_t v = (uintptr_t)p;

	if (v < 0x100000000UL || (v & 7) != 0) {
		return NULL;
	}
	return *(void * const *)p;
}

static int
my_bk145_render_copy(void *disp, void *surface, void *layer, uint32_t flags, uint32_t a4, void *a5,
    void *a6)
{
	unsigned long n = __atomic_add_fetch(&c145_render, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r;

	if (real_bk145_render_copy == NULL) {
		return 0;
	}
	r = real_bk145_render_copy(disp, surface, layer, flags, a4, a5, a6);
	if (r & 1) {
		__atomic_add_fetch(&c145_render_ok, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_add_fetch(&c145_render_fail, 1, __ATOMIC_RELAXED);
	}
	if (n <= 12 || (n % 120) == 1) {
		say("hakios bk: gl1435 render_copy #%lu disp=%p(sv=%p) surf=%p(sv=%p) layer=%p(sv=%p) flags=%#x a4=%#x a5=%p a6=%p -> %d caller rel=%#lx\n",
		    n, disp, bk145_read_vptr(disp), surface, bk145_read_vptr(surface), layer,
		    bk145_read_vptr(layer), flags, a4, a5, a6, r,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_bk145_scale_iso(void *self, void *iso, uint32_t flags, uint32_t a3, void *a4, void *a5, float s0)
{
	unsigned long n = __atomic_add_fetch(&c145_scale, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r;

	if (real_bk145_scale_iso == NULL) {
		return 0;
	}
	r = real_bk145_scale_iso(self, iso, flags, a3, a4, a5, s0);
	if (r & 1) {
		__atomic_add_fetch(&c145_scale_ok, 1, __ATOMIC_RELAXED);
	} else {
		unsigned long fn = __atomic_add_fetch(&c145_scale_fail, 1, __ATOMIC_RELAXED);
		void *osurf = NULL;
		void *disp = NULL;
		void *acc = NULL;
		uint64_t iid = 0, sid = 0;
		uint32_t ifmt = 0, sfmt = 0, iw = 0, ih = 0, sw = 0, sh = 0;
		char ifcc[5], sfcc[5];
		typedef uint32_t (*bk145_u32fn)(void *);
		bk145_u32fn fmt_of = (bk145_u32fn)(uintptr_t)(0x18dbb8640UL + slide);
		bk145_u32fn w_of = (bk145_u32fn)(uintptr_t)(0x18dbb867cUL + slide);
		bk145_u32fn h_of = (bk145_u32fn)(uintptr_t)(0x18dbb861cUL + slide);

		if ((uintptr_t)self >= 0x100000000UL && ((uintptr_t)self & 7) == 0) {
			osurf = *(void **)((char *)self + 0x40);
			disp = *(void **)((char *)self + 8);
			if ((uintptr_t)disp >= 0x100000000UL && ((uintptr_t)disp & 7) == 0) {
				acc = *(void **)((char *)disp + 0xe8);
			}
		}
		if (bk145_id_of != NULL) {
			iid = iso != NULL ? bk145_id_of(iso) : 0;
			sid = osurf != NULL ? bk145_id_of(osurf) : 0;
		}
		if (iso != NULL) {
			ifmt = fmt_of(iso);
			iw = w_of(iso);
			ih = h_of(iso);
		}
		if (osurf != NULL) {
			sfmt = fmt_of(osurf);
			sw = w_of(osurf);
			sh = h_of(osurf);
		}
		bk145_fourcc(ifmt, ifcc);
		bk145_fourcc(sfmt, sfcc);
		if (iid == sid) {
			__atomic_add_fetch(&c145_ideq, 1, __ATOMIC_RELAXED);
		} else {
			__atomic_add_fetch(&c145_idne, 1, __ATOMIC_RELAXED);
		}
		if (fn <= 16 || (fn % 120) == 1) {
			say("hakios bk: gl1436 scale_id #%lu iso=%p iid=%#llx fmt=%08x\"%s\" wh=%ux%u disp=%p acc=%p surf=%p sid=%#llx fmt=%08x\"%s\" wh=%ux%u %s w18=%d w1c=%d\n",
			    fn, iso, (unsigned long long)iid, ifmt, ifcc, iw, ih, disp, acc, osurf,
			    (unsigned long long)sid, sfmt, sfcc, sw, sh, iid == sid ? "EQ" : "NE",
			    (int)*(int *)((char *)self + 0x18), (int)*(int *)((char *)self + 0x1c));
		}
	}
	if (n <= 12 || (n % 120) == 1) {
		say("hakios bk: gl1435 scale_iso #%lu self=%p(sv=%p) iso=%p(iso_sv=%p) flags=%#x a3=%#x a4=%p a5=%p s0=%g -> %d caller rel=%#lx\n",
		    n, self, bk145_read_vptr(self), iso, bk145_read_vptr(iso), flags, a3, a4, a5,
		    (double)s0, r, (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static void *
my_bk145_wrap_surface(void *disp, void *surf, uint32_t w2, uint32_t w3)
{
	unsigned long n = __atomic_add_fetch(&c145_wrap, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	void *r;

	if (real_bk145_wrap_surface == NULL) {
		return NULL;
	}
	r = real_bk145_wrap_surface(disp, surf, w2, w3);
	if (r == NULL) {
		__atomic_add_fetch(&c145_wrap_null, 1, __ATOMIC_RELAXED);
	}
	if (n <= 8 || (n % 120) == 1) {
		say("hakios bk: gl1435 wrap_surface #%lu disp=%p(sv=%p) surf=%p w2=%u w3=%u -> %p(sv=%p) caller rel=%#lx\n",
		    n, disp, bk145_read_vptr(disp), surf, w2, w3, r, bk145_read_vptr(r),
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static void *
bk145_count_thread(void *unused)
{
	int i;

	for (i = 0; i < 60; i++) {
		sleep(2);
		say("hakios bk: gl1435 cntC render=%lu ok=%lu fail=%lu scale=%lu s_ok=%lu s_fail=%lu wrap=%lu wrap_null=%lu\n",
		    c145_render, c145_render_ok, c145_render_fail, c145_scale, c145_scale_ok,
		    c145_scale_fail, c145_wrap, c145_wrap_null);
	}
	return NULL;
}

static void
gl1435_backboard_diag_install(void)
{
	pthread_t thread;

	real_bk145_render_copy = (int (*)(void *, void *, void *, uint32_t, uint32_t, void *, void *))
	    bk144_patch_head("gl1435_render_copy", 0x18831fc68UL, (void *)my_bk145_render_copy);
	real_bk145_scale_iso = (int (*)(void *, void *, uint32_t, uint32_t, void *, void *, float))
	    bk144_patch_head("gl1435_scale_iosurface", 0x188321ff0UL, (void *)my_bk145_scale_iso);
	real_bk145_wrap_surface = (void *(*)(void *, void *, uint32_t, uint32_t))
	    bk144_patch_head("gl1435_wrap_surface", 0x18834c7d0UL, (void *)my_bk145_wrap_surface);

	if (pthread_create(&thread, NULL, bk145_count_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}
/* diag_end_xudaz */

/* diag_start_xudaz */
/*
 * gl1436: gl1435 showed render_copy and scale_iosurface return 0 every frame. Static analysis
 * leaves four exits inside scale_iosurface: the size limit check (display vtable +0x80 =
 * 0x188371510), the surface-id equality test at 0x1883224ec (gl1436 scale_id line), the
 * aspect/scale range check (display vtable +0x88 = 0x1883a2f50), and the OGL return value at
 * 0x188322880. Hook the two check functions (both have safe non-PC-relative heads) and count
 * their results; the fallback id comparison is already done on each scale failure above.
 */
static int (*real_bk146_size_check)(void *, uint64_t, uint64_t, uint64_t, uint64_t);
static int (*real_bk146_scale_check)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t,
    uint32_t);
static unsigned long c146_chk, c146_chk_ok, c146_chk_fail;
static unsigned long c146_scl, c146_scl_ok, c146_scl_fail;

static int
my_bk146_size_check(void *self, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	unsigned long n = __atomic_add_fetch(&c146_chk, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r;

	if (real_bk146_size_check == NULL) {
		return 0;
	}
	r = real_bk146_size_check(self, a1, a2, a3, a4);
	if (r & 1) {
		__atomic_add_fetch(&c146_chk_ok, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_add_fetch(&c146_chk_fail, 1, __ATOMIC_RELAXED);
	}
	if (n <= 10 || (n % 120) == 1) {
		say("hakios bk: gl1436 size_check #%lu self=%p a1=%llu a2=%llu a3=%llu a4=%llu -> %d limits=%d/%d/%d/%d caller rel=%#lx\n",
		    n, self, (unsigned long long)a1, (unsigned long long)a2,
		    (unsigned long long)a3, (unsigned long long)a4, r,
		    (int)*(const int *)(uintptr_t)(0x1dcf3c6b8UL + slide),
		    (int)*(const int *)(uintptr_t)(0x1dcf3c6bcUL + slide),
		    (int)*(const int *)(uintptr_t)(0x1dcf3c6c8UL + slide),
		    (int)*(const int *)(uintptr_t)(0x1dcf3c6ccUL + slide),
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_bk146_scale_check(void *self, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint32_t a5,
    uint32_t a6)
{
	unsigned long n = __atomic_add_fetch(&c146_scl, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r;

	if (real_bk146_scale_check == NULL) {
		return 0;
	}
	r = real_bk146_scale_check(self, a1, a2, a3, a4, a5, a6);
	if (r & 1) {
		__atomic_add_fetch(&c146_scl_ok, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_add_fetch(&c146_scl_fail, 1, __ATOMIC_RELAXED);
	}
	if (n <= 10 || (n % 120) == 1) {
		say("hakios bk: gl1436 scale_check #%lu self=%p a1=%llu a2=%llu a3=%llu a4=%llu a5=%u a6=%u -> %d caller rel=%#lx\n",
		    n, self, (unsigned long long)a1, (unsigned long long)a2,
		    (unsigned long long)a3, (unsigned long long)a4, a5, a6, r,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static void *
bk146_count_thread(void *unused)
{
	int i;

	for (i = 0; i < 60; i++) {
		sleep(2);
		say("hakios bk: gl1436 cntD chk=%lu chk_ok=%lu chk_fail=%lu scl=%lu scl_ok=%lu scl_fail=%lu ideq=%lu idne=%lu\n",
		    c146_chk, c146_chk_ok, c146_chk_fail, c146_scl, c146_scl_ok, c146_scl_fail,
		    c145_ideq, c145_idne);
	}
	return NULL;
}

static void
gl1436_backboard_diag_install(void)
{
	pthread_t thread;

	bk145_id_of = (uint64_t (*)(void *))(uintptr_t)(0x18dbb8664UL + slide);
	real_bk146_size_check = (int (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t))
	    bk144_patch_head("gl1436_size_check", 0x188371510UL, (void *)my_bk146_size_check);
	real_bk146_scale_check =
	    (int (*)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint32_t))
	    bk144_patch_head("gl1436_scale_check", 0x1883a2f50UL, (void *)my_bk146_scale_check);

	if (pthread_create(&thread, NULL, bk146_count_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}
/* diag_end_xudaz */

/* diag_start_xudaz */
/*
 * gl1441: gl1440 showed IOSurfaceAcceleratorCreate now succeeds (display+0xe8 non-zero, no
 * IOServiceMatchingfailed) but scale_iosurface still returns 0 every frame with no kernel
 * AppleM2ScalerCSCDriver calls. Hook IOSurfaceAccelerator.framework's transfer wrapper
 * (0x1d2e299cc), its prepareTransformBuffersAndOptions (0x1d2e29d28) and submit (0x1d2e2a878)
 * to see which step fails and with what return value / surface ids.
 */
static int (*real_bk147_xfer)(void *, void *, void *, void *, void *, void *, void *, void *);
static int (*real_bk147_prepare)(void *, void *, void *, uint32_t, void *);
static int (*real_bk147_submit)(void *, void *, void *);
static unsigned long c147_xfer, c147_prep, c147_sub;

static int
my_bk147_xfer(void *acc, void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7)
{
	unsigned long n = __atomic_add_fetch(&c147_xfer, 1, __ATOMIC_RELAXED);
	void *caller = __builtin_return_address(0);
	int r;

	if (real_bk147_xfer == NULL) {
		return (int)0xe00002c2;
	}
	r = real_bk147_xfer(acc, a1, a2, a3, a4, a5, a6, a7);
	if (n <= 12 || (n % 120) == 1) {
		say("hakios bk: gl1441 xfer #%lu acc=%p a1=%p a2=%p a3=%p a4=%p a5=%p a6=%p a7=%p -> %#x caller rel=%#lx\n",
		    n, acc, a1, a2, a3, a4, a5, a6, a7, (unsigned)r,
		    (unsigned long)((uintptr_t)caller - slide));
	}
	return r;
}

static int
my_bk147_prepare(void *src, void *dst, void *opts, uint32_t w3, void *req)
{
	unsigned long n = __atomic_add_fetch(&c147_prep, 1, __ATOMIC_RELAXED);
	int log = n <= 12 || (n % 120) == 1;
	uint32_t sid = 0, did = 0, rsid = 0, rdid = 0;
	uint64_t ropt = 0;
	int r;

	if (real_bk147_prepare == NULL) {
		return (int)0xe00002c2;
	}
	if (log) {
		uint32_t (*getid)(void *) = (uint32_t (*)(void *))(uintptr_t)(0x1a392f658UL + slide);
		if (src != NULL) {
			sid = getid(src);
		}
		if (dst != NULL) {
			did = getid(dst);
		}
	}
	r = real_bk147_prepare(src, dst, opts, w3, req);
	if (log) {
		if (r == 0 && req != NULL && ((uintptr_t)req & 3) == 0) {
			rsid = *(const uint32_t *)req;
			rdid = *(const uint32_t *)((const char *)req + 4);
			ropt = *(const uint64_t *)((const char *)req + 0x20);
		}
		say("hakios bk: gl1441 prepare #%lu src=%p(id=%u) dst=%p(id=%u) opts=%p w3=%u req=%p -> %#x reqids=%u/%u opt=%#llx\n",
		    n, src, sid, dst, did, opts, w3, req, (unsigned)r, rsid, rdid,
		    (unsigned long long)ropt);
	}
	return r;
}

static int
my_bk147_submit(void *acc, void *req, void *a2)
{
	unsigned long n = __atomic_add_fetch(&c147_sub, 1, __ATOMIC_RELAXED);
	int log = n <= 12 || (n % 120) == 1;
	uint32_t rsid = 0, rdid = 0, conn = 0, mode = 0;
	uint64_t ropt = 0;
	int r;

	if (real_bk147_submit == NULL) {
		return (int)0xe00002c2;
	}
	if (log) {
		if (req != NULL && ((uintptr_t)req & 3) == 0) {
			rsid = *(const uint32_t *)req;
			rdid = *(const uint32_t *)((const char *)req + 4);
			ropt = *(const uint64_t *)((const char *)req + 0x20);
		}
		if ((uintptr_t)acc >= 0x100000000UL && ((uintptr_t)acc & 7) == 0) {
			conn = *(const uint32_t *)((const char *)acc + 0x24);
			mode = *(const uint32_t *)((const char *)acc + 0x2c);
		}
	}
	r = real_bk147_submit(acc, req, a2);
	if (log) {
		say("hakios bk: gl1441 submit #%lu acc=%p conn=%u mode=%u req=%p ids=%u/%u opt=%#llx -> %#x\n",
		    n, acc, conn, mode, req, rsid, rdid, (unsigned long long)ropt, (unsigned)r);
	}
	return r;
}

static void
gl1441_backboard_diag_install(void)
{
	real_bk147_xfer = (int (*)(void *, void *, void *, void *, void *, void *, void *, void *))
	    bk144_patch_head("gl1441_xfer", 0x1d2e299ccUL, (void *)my_bk147_xfer);
	real_bk147_prepare = (int (*)(void *, void *, void *, uint32_t, void *))
	    bk144_patch_head("gl1441_prepare", 0x1d2e29d28UL, (void *)my_bk147_prepare);
	real_bk147_submit = (int (*)(void *, void *, void *))
	    bk144_patch_head("gl1441_submit", 0x1d2e2a878UL, (void *)my_bk147_submit);
}
/* diag_end_xudaz */

/* ---- backboardd: no ambient light sensor ------------------------------------------------------------ */

/*
 * CoreBrightness (-[BLControl waitForALSArrival], called while the window server starts) waits
 * five seconds for the ambient light sensor to turn up among the HID services. There is none
 * and none will come: do not wait for that.
 *
 * Wait for something else instead, at this convenient point: our own touch screen service.
 * backboardd takes for its touch screen a service that is there when its touch processing
 * starts, a moment later; one that turns up afterwards it does not notice. (For as long as
 * the five seconds were waited here, ours was always in time by accident.)
 */
static dispatch_semaphore_t input_services_made;

static void
wait_for_als_arrival(__unused id self, __unused SEL selector)
{
	if (input_services_made != NULL &&
	    dispatch_semaphore_wait(input_services_made, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
		say("hakios: input: no touch screen service after five seconds; going on without\n");
	}
}

__attribute__((unused)) static void
brightness_fixes(void)
{
	Class cls = objc_getClass("BLControl");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("waitForALSArrival")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1af043734UL + slide) {
		say("hakios: -[BLControl waitForALSArrival]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)wait_for_als_arrival);
}

/*
 * CoreBrightness 16.5's color/harmony mitigation reaches -[CBABModuleiOS shouldMitigateHarmony:] with the
 * module's _AABC object nil on this ALS service and dereferences it. With _AABC created (als_fixes below)
 * the original method can run; while it is still nil this panel has no harmony mitigation and says NO.
 */
static IMP orig_should_mitigate_harmony;

static BOOL
mitigate_harmony(id self, SEL selector, id argument)
{
	void *aabc = self != nil ? *(void **) ((char *) self + 0x20) : NULL;

	if (aabc != NULL && orig_should_mitigate_harmony != NULL) {
		return ((BOOL (*)(id, SEL, id)) orig_should_mitigate_harmony)(self, selector, argument);
	}
	return NO;
}

static void
harmony_fixes(void)
{
	Class cls = objc_getClass("CBABModuleiOS");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("shouldMitigateHarmony:")) : NULL;

	if (method != NULL) {
		orig_should_mitigate_harmony = method_getImplementation(method);
		method_setImplementation(method, (IMP)mitigate_harmony);
	}
}

/* ---- backboardd: the touch screen and the buttons ---------------------------------------------- */

/* IOKit's HID event system, the part that has no public header on Darwin (prototypes checked against 20F66) */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

extern Boolean IOHIDServiceClientConformsTo(IOHIDServiceClientRef service, uint64_t usagePage, uint64_t usage);

/*
 * -[CBABModuleiOS addHIDServiceClient:] finds the IOService behind a HID service through
 * IOHIDServiceClientGetRegistryID() -> IORegistryEntryIDMatching() -> IOServiceGetMatchingService(),
 * and only when that succeeds creates the module's _AABC object (without it CoreBrightness' auto
 * brightness never starts). A virtual HID service has a synthetic registry ID that matches no
 * IOService, so make the virtual ALS service (usage 0xff00/4) report the registry ID of the
 * kernel's "als" IOService: CoreBrightness then creates _AABC bound to the real ALS service.
 */
static IMP orig_ab_addhid;
static CFNumberRef als_registry_id;

static CFNumberRef
make_als_registry_id(void)
{
	io_service_t service;
	uint64_t entry_id = 0;
	CFNumberRef number;

	if (als_registry_id != NULL) {
		return als_registry_id;
	}
	service = IOServiceGetMatchingService(0, IOServiceNameMatching("als"));
	if (service == MACH_PORT_NULL) {
		return NULL;
	}
	number = NULL;
	if (IORegistryEntryGetRegistryEntryID(service, &entry_id) == KERN_SUCCESS) {
		number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &entry_id);
		if (number != NULL) {
			CFRetain(number);       /* the IOHIDServiceClient registry ID holds its own reference */
		}
	}
	IOObjectRelease(service);
	als_registry_id = number;
	return als_registry_id;
}

static BOOL
ab_add_hid(id self, SEL selector, IOHIDServiceClientRef service)
{
	CFNumberRef number;

	if (orig_ab_addhid == NULL) {
		return NO;
	}
	if (service == NULL || !IOHIDServiceClientConformsTo(service, 0xff00, 4)) {
		return ((BOOL (*)(id, SEL, IOHIDServiceClientRef)) orig_ab_addhid)(self, selector, service);
	}
	number = make_als_registry_id();
	if (number != NULL) {
		/* -[IOHIDServiceClientGetRegistryID] returns the object stored at offset 0x10. */
		*(CFTypeRef *) ((char *) service + 0x10) = (CFTypeRef) number;
	}
	return ((BOOL (*)(id, SEL, IOHIDServiceClientRef)) orig_ab_addhid)(self, selector, service);
}

static void
als_fixes(void)
{
	Class cls = objc_getClass("CBABModuleiOS");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("addHIDServiceClient:")) : NULL;

	if (method != NULL) {
		orig_ab_addhid = method_getImplementation(method);
		method_setImplementation(method, (IMP)ab_add_hid);
	}
}

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, Boolean range, Boolean touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3       /* what IOHIDEventSystemClientCreate() makes */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30    /* the side button: Consumer Power */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS     10

/*
 * A finger that lands this close to an edge of the screen (a fraction of the width or the height)
 * is said to have come in over that edge. Apple's touch controller tells that from the shape of
 * the contact and marks the finger's events; UIKit's screen edge recognizers (the swipe up that
 * leaves an application, the swipe back in a navigation stack, the pull down from the top) take
 * no touch that is not so marked, whatever its path. All we have is where the finger landed.
 */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

static struct {
	bool touching, edge;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* A service of ours (the callbacks' refcon): what it says of itself, and whether the event server has taken it. */
struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;
	volatile bool taken;            /* backboardd took it as its touch screen: it set "QuantizationDPI" */
	volatile bool judged;           /* backboardd has decided about it: it set "TouchDetectionMode" */
	IOHIDEventRef last;             /* a sensor's last event, for copyEvent (CoreBrightness asks for the light's) */
	uint32_t last_type;
	volatile int64_t interval_us;   /* a sensor's: the event server's "ReportInterval" (us); -1 until it sets one */
	uint64_t sent_us;               /* a sensor's: when its last event went out */
};

static void sensor_rates_changed(void);
static void proximity_mode_property(void *refcon, CFStringRef key, CFTypeRef value);

/* touch_fault=1: the touch screen first made answers no "PrimaryUsagePage" (tests the remake) */
static bool touch_fault;

/* The properties of a service of ours; the event server asks for them one at a time. */
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (touch_fault && ((struct service *)refcon)->judged == false && CFEqual(key, CFSTR("PrimaryUsagePage")) &&
	    CFDictionaryContainsKey(((struct service *)refcon)->properties, CFSTR("DisplayIntegrated"))) {
		return NULL;
	}
	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("hakios: input: the event server asks for property \"%s\", which we do not have\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; TOUCH_MODE_WAKE while the display is off and a tap is to wake it
 * -- which Apple's multitouch controller then does on its own; TOUCH_MODE_OFF = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
#define TOUCH_MODE_WAKE         0xfe
#define TOUCH_MODE_OFF          0xff
static volatile int touch_mode;

/* What the event server tells a service of ours: said once per name, to learn what there is. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	static CFMutableSetRef told;
	char name[96] = "?", text[160] = "?";
	CFStringRef description;

	/* the last thing the event server does when it opens a service; see make_service() */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		((struct service *)refcon)->opened = true;
	}
	/* backboardd sets this on the digitizer it takes for its main screen, as it takes it */
	if (key != NULL && CFEqual(key, CFSTR("QuantizationDPI"))) {
		((struct service *)refcon)->taken = true;
	}
	/*
	 * A sensor's report interval: the shortest any client of the event server wants (us), 0 when no client wants
	 * the sensor at all. sensors_thread() sends no more often than that, and the hub is asked for that rate.
	 */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("ReportInterval")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int64_t us = -1;

		CFNumberGetValue(value, kCFNumberSInt64Type, &us);
		if (us >= 0 && us != ((struct service *)refcon)->interval_us) {
			((struct service *)refcon)->interval_us = us;
			sensor_rates_changed();
		}
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		((struct service *)refcon)->judged = true;
		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("hakios: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	proximity_mode_property(refcon, key, value);
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = value ? CFCopyDescription(value) : NULL;
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("hakios: input: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static IOHIDEventRef service_copy_event(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type,
    IOHIDEventRef matching, uint32_t options);

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property, .copyEvent = service_copy_event,
};

/*
 * A HID service of ours inside the event server: built in, with one usage.
 *
 * The event server is this very program, and it is still starting. A client that reaches it at
 * the wrong moment of that (backboardd's "HID system open ... start": the connection is made
 * and then replaced, "IOHIDEventSystemServer died. Reestablishing connection.") is left with a
 * service the server cannot talk to and never opens -- and a touch screen that backboardd waits
 * for in vain ("still waiting for a main screen digitizer"). When that moment comes depends on
 * how fast the machine is and on how many processors it has, so no fixed delay avoids it:
 * the service is made again until the server has opened it.
 */
static IOHIDServiceClientRef
make_service_with(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display,
    CFDictionaryRef extra, struct service **made_out)
{
	struct service *made = calloc(1, sizeof(*made));
	IOHIDServiceClientRef service = NULL;

	made->interval_us = -1;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("redwood"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
	}
	if (extra != NULL) {
		CFIndex n = CFDictionaryGetCount(extra);
		const void *keys[8], *values[8];

		if (n > 8) {
			n = 8;
		}
		CFDictionaryGetKeysAndValues(extra, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			CFDictionarySetValue(properties, keys[i], values[i]);
		}
	}
	/* the dictionary stays: it is what service_copy_property() answers from */
	made->properties = properties;
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("hakios: input: the event server has not opened \"%s\" (attempt %d): making it again\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	if (made_out != NULL) {
		*made_out = made;
	}
	return service;
}

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display,
    struct service **made_out)
{
	return make_service_with(client, product, page, usage, display, NULL, made_out);
}

/*
 * The other way the event server's start goes wrong: backboardd sees the touch screen, but reads
 * its usage page as 0 ("*** unexpected digitizer usage pair 0x4") and keeps waiting for a main
 * screen digitizer, so no touch ever arrives. It sets "TouchDetectionMode" on the service either
 * way, and "QuantizationDPI" just before that only when it takes it. A touch screen turned down
 * is made again, and backboardd reads it afresh. Returns the screen to use.
 */
static IOHIDServiceClientRef
keep_screen(IOHIDEventSystemClientRef client, IOHIDServiceClientRef screen, struct service *made)
{
	for (int attempt = 1; attempt <= 3 && screen != NULL; attempt++) {
		int tenths = 0;

		while (!made->judged && !made->taken && tenths++ < 600) {
			usleep(100000);
		}
		for (tenths = 0; made->judged && !made->taken && tenths < 20; tenths++) {
			usleep(100000);
		}
		if (made->taken || !made->judged) {
			say("hakios: input: backboardd %s the touch screen\n", made->taken ? "took" :
			    "has not decided about");
			return screen;
		}
		say("hakios: input: backboardd turned the touch screen down (remake %d): making it again\n", attempt);
		touch_fault = false;
		IOHIDVirtualServiceClientRemove(screen);
		CFRelease(screen);
		screen = make_service(client, "HakiOS touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true, &made);
	}
	return screen;
}

/* One frame of the touch screen: the hand, and under it every finger that is down or has just lifted. */
static void
send_touch(IOHIDServiceClientRef screen, const struct hakios_touch *t)
{
	uint32_t change = t->type == HAKIOS_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != HAKIOS_TOUCH_DOWN && !fingers[f].touching)) {
		return;
	}
	fingers[f].touching = t->type != HAKIOS_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == HAKIOS_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].touching;
	}

	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, change & ~DIGITIZER_RANGE, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (!fingers[i].touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    fingers[i].touching ? 1.0 : 0.0, 0, fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
}

/*
 * Boot-arg touch_lat=1: a line for every touch sample, "tl: i TYPE posted US read US sent US" -- when
 * the kernel stamped it, when this thread had it, when the event system had the event -- in
 * microseconds of mach_absolute_time, the kernel's own time (tools/latency.py).
 */
static bool touch_latency;
static mach_timebase_info_data_t timebase;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

/*
 * (hakios, metal 387) The tap on a dark screen is not the side button. It used to press the lock button
 * (below, tap_to_wake), which was right while that only woke the display; now that the lock button locks,
 * every tap on the screen locked it again -- and a tap is every finger's landing. It has a notification
 * of its own, and SpringBoard only wakes the display for it.
 */
static void
publish_wake_button(bool down)
{
	static int token = NOTIFY_TOKEN_INVALID;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.wake", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return;
	}
	notify_set_state(token, down ? 2 : 1);
	notify_post("com.hakios.button.wake");
}

static void
send_button(IOHIDServiceClientRef buttons, const struct hakios_touch *t)
{
	uint32_t usage = t->finger == HAKIOS_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == HAKIOS_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == HAKIOS_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : t->finger == HAKIOS_BUTTON_LOCK ? HID_USAGE_POWER : 0;
	IOHIDEventRef event;

	if (t->finger == HAKIOS_BUTTON_WAKE) {
		publish_wake_button(t->type == HAKIOS_BUTTON_DOWN);
		return;
	}
	if (usage == 0) {
		return;
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == HAKIOS_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

/* ---- backboardd: the sensors ---------------------------------------------------------------------------- */

/*
 * The phone's sensors (the Galaxy S9's sensor hub, drivers/input/ssp/hakios.ssp.c with shub=6) come as samples on
 * /dev/hakios-sensors (sys/hakios.sensors.h). iOS's own consumers want them as HID events from built-in services of
 * Apple's vendor page (what iOS 16.5 reads, from its binaries: the kernel's devices/starlte/SENSORS.md):
 *
 *   accelerometer  0xFF00/0x03, type 13 events in g, iOS's axes (x right, y up, z out of the screen; at rest the axis
 *                  that points up reads -1 g): backboardd's BKAccelerometer clients and CoreMotion (backboardd,
 *                  locationd). Android's sign is the other: every axis is turned around
 *   ambient light  0xFF00/0x04, type 12 events with the Illuminance field (0xC000B) in lux: CoreBrightness, which also
 *                  asks for the last one (copyEvent)
 *   proximity      0xFF00/0x08 with Placement = 1 (backboardd ignores a proximity sensor that is not "top"), type 14
 *                  events, the Receiver bit (0x40) set while something is near: the screen blanked in calls
 *   gyroscope      0xFF00/0x09, type 20, rad/s; magnetometer 0xFF00/0x0A, type 21, uT: CoreMotion (locationd)
 *
 * Rotation is not among them: in 16.5 backboardd takes the device's orientation from CoreMotion's
 * CMDeviceOrientationManager, which on this model (iPhone10,3) asks Apple's motion coprocessor for it, a device no
 * virtual service stands in for. So the manager's three methods are replaced here (as brightness_fixes() does for
 * BLControl), and the orientation is worked out from the accelerometer: the axis gravity is on (more than 0.75 g of
 * the filtered sample), held for 300 ms. backboardd says "Updating device orientation from CoreMotion to: ..." when it
 * takes one.
 */
#include <Block.h>
#include "hakios.sensors.h"

extern IOHIDEventRef IOHIDEventCreateAccelerometerEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateGyroEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateCompassEvent(CFAllocatorRef allocator, uint64_t time, double x, double y, double z,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateAmbientLightSensorEvent(CFAllocatorRef allocator, uint64_t time, uint32_t level,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateProximtyEvent(CFAllocatorRef allocator, uint64_t time, uint32_t mask, uint32_t options);
extern void IOHIDEventSetFloatValue(IOHIDEventRef event, uint32_t field, double value);

#define HID_PAGE_APPLE_VENDOR           0xff00
#define HID_USAGE_ACCELEROMETER         0x03
#define HID_USAGE_AMBIENT_LIGHT         0x04
#define HID_USAGE_PROXIMITY             0x08
#define HID_USAGE_GYRO                  0x09
#define HID_USAGE_COMPASS               0x0a
#define HID_EVENT_ALS                   12
#define HID_EVENT_ACCELEROMETER         13
#define HID_EVENT_PROXIMITY             14
#define FIELD_ALS_ILLUMINANCE           0xc000b
#define PROXIMITY_RECEIVER              0x40

/*
 * The hub's units (SENSORS.md): the accelerometer's counts are 32768 to its range in g (8 g: 4096 to 1 g, seen: 4085
 * lying flat). The gyroscope's and the magnetometer's are inferred from the phone at rest (3 November, phone 2): the
 * gyroscope's bias reads 36000/-67000/-52000, about 2 to 4 degrees a second if a count is a thousandth of the LSM6DSL's
 * 2000 dps step (16.4 to a degree); the magnetometer's field reads 3404 counts, 51 uT at 0.015 uT a count (a tenth of
 * the AK09916's 0.15 uT step), and the earth's field here is about 49 uT. Neither is checked by a turn of the phone.
 */
#define GYRO_DPS_PER_COUNT      (1.0 / 16400)   /* to rad/s below */
#define MAG_UT_PER_COUNT        0.015

static volatile int proximity_near;     /* sensors_thread()'s: the proximity sensor covered (tap_to_wake()) */
static IOHIDEventSystemClientRef hid_client;    /* input_thread()'s, once the touch screen is made */

static struct {
	IOHIDServiceClientRef accel, light, proximity, gyro, compass;
	struct service *light_made, *accel_made, *proximity_made, *gyro_made, *compass_made;
} sensor;

/* the orientation, worked out here and handed to backboardd through CMDeviceOrientationManager */
static volatile int orientation;                /* UIDeviceOrientation: 0 unknown, 1-6 */
static id orientation_queue;                    /* the manager's handler and the queue it wants it run on */
static void (^orientation_handler)(id, id);
static pthread_mutex_t orientation_lock = PTHREAD_MUTEX_INITIALIZER;

static IOHIDEventRef
service_copy_event(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, uint32_t type,
    __unused IOHIDEventRef matching, __unused uint32_t options)
{
	struct service *made = refcon;
	IOHIDEventRef event = NULL;

	pthread_mutex_lock(&orientation_lock);
	if (made != NULL && made->last != NULL && made->last_type == type) {
		event = (IOHIDEventRef)CFRetain(made->last);
	}
	pthread_mutex_unlock(&orientation_lock);
	return event;
}

static void
sensor_send(IOHIDServiceClientRef service, struct service *made, IOHIDEventRef event, uint32_t type)
{
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(service, event);
	if (made != NULL) {
		pthread_mutex_lock(&orientation_lock);
		if (made->last != NULL) {
			CFRelease(made->last);
		}
		made->last = (IOHIDEventRef)CFRetain(event);
		made->last_type = type;
		pthread_mutex_unlock(&orientation_lock);
	}
	CFRelease(event);
}

static id
make_orientation(int value)
{
	Class cls = objc_getClass("CMDeviceOrientation");
	id object = cls ? ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc")) : nil;

	if (object == nil) {
		return nil;
	}
	return ((id (*)(id, SEL, int, double))objc_msgSend)(object, sel_registerName("initWithOrientation:andTimestamp:"), value,
	    CFAbsoluteTimeGetCurrent());
}

/* the new orientation to backboardd, on the queue it gave */
static void
orientation_changed(int value)
{
	id queue;
	void (^handler)(id, id);

	pthread_mutex_lock(&orientation_lock);
	orientation = value;
	queue = orientation_queue;
	handler = orientation_handler ? Block_copy(orientation_handler) : NULL;
	pthread_mutex_unlock(&orientation_lock);
	say("hakios: sensors: orientation %d (%s)\n", value, value == 1 ? "portrait" : value == 2 ? "upside down" :
	    value == 3 ? "home button right" : value == 4 ? "home button left" : value == 5 ? "face up" :
	    value == 6 ? "face down" : "unknown");
	if (handler == NULL || queue == nil) {
		if (handler != NULL) {
			Block_release(handler);
		}
		return;
	}
	((void (*)(id, SEL, void (^)(void)))objc_msgSend)(queue, sel_registerName("addOperationWithBlock:"), ^{
		id o = make_orientation(value);

		handler(o, nil);
		if (o != nil) {
			((void (*)(id, SEL))objc_msgSend)(o, sel_registerName("release"));
		}
		Block_release(handler);
	});
}

static void
my_start_orientation(__unused id self, __unused SEL selector, id queue, void (^handler)(id, id))
{
	int now;

	pthread_mutex_lock(&orientation_lock);
	if (orientation_handler != NULL) {
		Block_release(orientation_handler);
	}
	if (orientation_queue != nil) {
		((void (*)(id, SEL))objc_msgSend)(orientation_queue, sel_registerName("release"));
	}
	orientation_handler = handler ? Block_copy(handler) : NULL;
	orientation_queue = queue ? ((id (*)(id, SEL))objc_msgSend)(queue, sel_registerName("retain")) : nil;
	now = orientation;
	pthread_mutex_unlock(&orientation_lock);
	say("hakios: sensors: backboardd asks for the orientation (now %d)\n", now);
	sensor_rates_changed();
	if (now != 0) {
		orientation_changed(now);
	}
}

static void
my_stop_orientation(__unused id self, __unused SEL selector)
{
	pthread_mutex_lock(&orientation_lock);
	if (orientation_handler != NULL) {
		Block_release(orientation_handler);
		orientation_handler = NULL;
	}
	if (orientation_queue != nil) {
		((void (*)(id, SEL))objc_msgSend)(orientation_queue, sel_registerName("release"));
		orientation_queue = nil;
	}
	pthread_mutex_unlock(&orientation_lock);
	sensor_rates_changed();
}

static id
my_orientation_blocking(__unused id self, __unused SEL selector)
{
	id o = make_orientation(orientation);

	return o ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName("autorelease")) : nil;
}

static BOOL
my_orientation_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/* CMDeviceOrientationManager's methods replaced; only when the sensors are there (the kernel made the device) */
static void
orientation_fixes(void)
{
	static const struct { const char *name; IMP imp; } methods[] = {
		{ "startDeviceOrientationUpdatesToQueue:withHandler:", (IMP)my_start_orientation },
		{ "stopDeviceOrientationUpdates", (IMP)my_stop_orientation },
		{ "deviceOrientationBlocking", (IMP)my_orientation_blocking },
		{ "isDeviceOrientationAvailable", (IMP)my_orientation_available },
	};
	Class cls = objc_getClass("CMDeviceOrientationManager");
	unsigned replaced = 0;

	if (cls == NULL) {
		say("hakios: sensors: no CMDeviceOrientationManager here: the orientation is not taken over\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		Method method = class_getInstanceMethod(cls, sel_registerName(methods[i].name));

		if (method != NULL) {
			method_setImplementation(method, methods[i].imp);
			replaced++;
		}
	}
	say("hakios: sensors: %u of CMDeviceOrientationManager's methods replaced: the orientation comes from the "
	    "accelerometer of /dev/hakios-sensors\n", replaced);
}

/* the orientation from a sample (g, iOS's axes), filtered; a change is said after it held for 300 ms */
static void
orientation_from(double x, double y, double z, uint64_t now_us)
{
	static double fx, fy, fz;
	static int candidate;
	static uint64_t since_us;
	static bool primed;
	double ax, ay, az;
	int o = 0;

	if (!primed) {
		fx = x, fy = y, fz = z;
		primed = true;
	}
	fx += 0.2 * (x - fx);
	fy += 0.2 * (y - fy);
	fz += 0.2 * (z - fz);
	ax = fx < 0 ? -fx : fx;
	ay = fy < 0 ? -fy : fy;
	az = fz < 0 ? -fz : fz;
	if (ay >= ax && ay >= az && ay > 0.75) {
		o = fy < 0 ? 1 : 2;
	} else if (ax >= ay && ax >= az && ax > 0.75) {
		o = fx < 0 ? 3 : 4;
	} else if (az > 0.75) {
		o = fz < 0 ? 5 : 6;
	}
	if (o == 0) {
		return;
	}
	if (o != candidate) {
		candidate = o;
		since_us = now_us;
		return;
	}
	if (o != orientation && now_us - since_us >= 300000) {
		orientation_changed(o);
	}
}

/*
 * The rates. The hub read the accelerometer, the gyroscope and the magnetometer every 20 ms from boot to shutdown, and
 * every sample became a HID event in backboardd whether or not anybody wanted it: 150 events a second, backboardd at
 * 12% of a core with the screen off (12 November). iOS says what it wants: the event server sets each service's
 * "ReportInterval" to the shortest interval its clients asked for, 0 when none wants the sensor. So:
 *   - a sensor's events go out no more often than its interval, and not at all at 0 (sensors_thread(), sensor_due());
 *   - the hub is asked for that rate (write() to /dev/hakios-sensors, sys/hakios.sensors.h): 5 ms to 1 s, or off;
 *   - the accelerometer stays on at ORIENTATION_MS at least while backboardd follows the orientation (the
 *     CMDeviceOrientationManager handler of orientation_fixes()), which reads the raw samples, not the events;
 *   - until the event server has set an interval, the hub keeps its boot rate.
 * Light, proximity and pressure stay at the boot's 200 ms: tap to wake and the calls' screen need the proximity.
 * A kernel without the write (before 13 November) refuses it; the events are still thinned here.
 */
#define ORIENTATION_MS          40

static int sensors_device = -1;
static pthread_mutex_t rates_lock = PTHREAD_MUTEX_INITIALIZER;

#define RATE_OFF        HAKIOS_SENSOR_RATE_OFF
#define RATE_BOOT       HAKIOS_SENSOR_RATE_BOOT

/* the hub's period for a sensor whose service has this interval (us; -1: none set yet) */
static uint32_t
period_for(int64_t interval_us)
{
	if (interval_us < 0) {
		return RATE_BOOT;
	}
	if (interval_us == 0) {
		return RATE_OFF;
	}
	return interval_us < 5000 ? 5 : interval_us > 1000000 ? 1000 : (uint32_t)(interval_us / 1000);
}

static void
sensor_rates_changed(void)
{
	static uint32_t asked[4] = { RATE_BOOT, RATE_BOOT, RATE_BOOT, RATE_BOOT };
	static const char *names[4] = { "", "accelerometer", "gyroscope", "magnetometer" };
	static bool refused;
	struct service *made[4] = { NULL, sensor.accel_made, sensor.gyro_made, sensor.compass_made };
	bool following;

	pthread_mutex_lock(&orientation_lock);
	following = orientation_handler != NULL;
	pthread_mutex_unlock(&orientation_lock);
	pthread_mutex_lock(&rates_lock);
	for (uint32_t type = HAKIOS_SENSOR_ACCEL; type <= HAKIOS_SENSOR_MAG; type++) {
		int64_t us = made[type] ? made[type]->interval_us : -1;
		uint32_t ms = period_for(us);
		struct hakios_sensor_rate r;

		if (type == HAKIOS_SENSOR_ACCEL && following && (ms == RATE_OFF || (ms != RATE_BOOT && ms > ORIENTATION_MS))) {
			ms = ORIENTATION_MS;
		}
		if (ms == asked[type]) {
			continue;
		}
		asked[type] = ms;
		r.type = type;
		r.period_ms = ms;
		if (ms == RATE_OFF) {
			say("hakios: sensors: the %s: no client wants it: off\n", names[type]);
		} else if (ms == RATE_BOOT) {
			say("hakios: sensors: the %s: the boot's rate\n", names[type]);
		} else {
			say("hakios: sensors: the %s: every %u ms (clients %lld us%s)\n", names[type], ms, (long long)us,
			    type == HAKIOS_SENSOR_ACCEL && following ? ", the orientation followed" : "");
		}
		if (sensors_device >= 0 && !refused && write(sensors_device, &r, sizeof(r)) != (ssize_t)sizeof(r)) {
			refused = true;
			say("hakios: sensors: the kernel takes no rates (%s): the hub keeps its own, the events are thinned here\n",
			    strerror(errno));
		}
	}
	pthread_mutex_unlock(&rates_lock);
}

static void
proximity_mode_property(void *refcon, CFStringRef key, CFTypeRef value)
{
	static int last_active = -1;
	char kbuf[96];
	int mode = 0;
	int active;
	struct hakios_sensor_rate r;

	if (refcon == NULL || refcon != sensor.proximity_made || key == NULL || value == NULL ||
	    CFGetTypeID(value) != CFNumberGetTypeID()) {
		return;
	}
	if (!CFStringGetCString(key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8) ||
	    strstr(kbuf, "DetectionMode") == NULL) {
		return;
	}
	CFNumberGetValue(value, kCFNumberIntType, &mode);
	/* diag_start_xudaz */
	say("[gl1495-diag] proximity property %s=%d\n", kbuf, mode);
	/* diag_end_xudaz */
	active = (mode == 2) ? 1 : 0;
	pthread_mutex_lock(&rates_lock);
	if (active != last_active) {
		last_active = active;
		r.type = HAKIOS_SENSOR_PROXIMITY;
		r.period_ms = active ? 20u : HAKIOS_SENSOR_RATE_OFF;
		if (sensors_device >= 0) {
			(void)write(sensors_device, &r, sizeof(r));
		}
		if (!active) {
			proximity_near = 0;
		}
	}
	pthread_mutex_unlock(&rates_lock);
}

/* whether a sensor's sample is to become an event: its service wants one, and the last went out its interval ago */
static bool
sensor_due(struct service *made, uint64_t now_us)
{
	int64_t us;

	if (made == NULL || (us = made->interval_us) < 0) {
		return true;
	}
	if (us == 0) {
		return false;
	}
	/* (a tenth of the interval early is on time: the hub's period and this clock are not the same) */
	if (now_us - made->sent_us + (uint64_t)us / 10 < (uint64_t)us) {
		return false;
	}
	made->sent_us = now_us;
	return true;
}

/* The ambient light service: CoreBrightness starts its ALS sync a little more than three seconds into backboardd's
 * start, before input_thread's three-second sleep has let the touch screen's client make this service. Make it on a
 * client of its own as soon as the HID system is up, so CoreBrightness finds it when it starts. The other sensors
 * stay on the touch screen's client. */
static bool
make_light_service(IOHIDEventSystemClientRef client)
{
	CFMutableDictionaryRef light;
	CFNumberRef one;

	if (client == NULL || sensor.light != NULL) {
		return sensor.light != NULL;
	}
	light = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	one = number(1);
	CFDictionarySetValue(light, CFSTR("ALSSensorType"), one);
	CFDictionarySetValue(light, CFSTR("Orientation"), one);
	CFDictionarySetValue(light, CFSTR("Placement"), one);
	CFDictionarySetValue(light, CFSTR("crgb"), kCFBooleanFalse);
	CFDictionarySetValue(light, CFSTR("ColorSupport"), kCFBooleanFalse);
	sensor.light = make_service_with(client, "HakiOS ambient light sensor", HID_PAGE_APPLE_VENDOR,
	    HID_USAGE_AMBIENT_LIGHT, false, light, &sensor.light_made);
	CFRelease(one);
	CFRelease(light);
	return sensor.light != NULL;
}

/* the other sensor services, on the touch screen's client (ambient light: see make_light_service()) */
static void
make_sensor_services(void)
{
	CFMutableDictionaryRef proximity = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFNumberRef one = number(1);

	CFDictionarySetValue(proximity, CFSTR("Placement"), one);
	if (sensor.light == NULL) {
		make_light_service(hid_client);
	}
	sensor.accel = make_service_with(hid_client, "HakiOS accelerometer", HID_PAGE_APPLE_VENDOR, HID_USAGE_ACCELEROMETER,
	    false, NULL, &sensor.accel_made);
	sensor.proximity = make_service_with(hid_client, "HakiOS proximity sensor", HID_PAGE_APPLE_VENDOR,
	    HID_USAGE_PROXIMITY, false, proximity, &sensor.proximity_made);
	sensor.gyro = make_service_with(hid_client, "HakiOS gyroscope", HID_PAGE_APPLE_VENDOR, HID_USAGE_GYRO, false, NULL,
	    &sensor.gyro_made);
	sensor.compass = make_service_with(hid_client, "HakiOS magnetometer", HID_PAGE_APPLE_VENDOR, HID_USAGE_COMPASS, false,
	    NULL, &sensor.compass_made);
	say("hakios: sensors: services: light %p, accelerometer %p, proximity %p, gyroscope %p, magnetometer %p\n",
	    (void *)sensor.light, (void *)sensor.accel, (void *)sensor.proximity, (void *)sensor.gyro, (void *)sensor.compass);
	CFRelease(one);
	CFRelease(proximity);
	sensor_rates_changed();
}

static void *
sensors_thread(void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	int device = (int)(intptr_t)arg;
	struct hakios_sensor_sample s;
	uint64_t count[8] = { 0 };
	int near = -1;
	uint32_t lux_sent = UINT32_MAX;
	uint64_t lux_at = 0;

	pthread_setname_np("redwood sensors");
	/* (the HID system is up well within a second of backboardd's start; ALS sync waits until about three) */
	sleep(1);
	for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]) && sensor.light == NULL; i++) {
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("redwood.sensors", NULL));
		if (!make_light_service(client)) {
			CFRelease(client);
			client = NULL;
		}
	}
	while (hid_client == NULL) {
		usleep(100000);
	}
	make_sensor_services();
	while (read(device, &s, sizeof(s)) == (ssize_t)sizeof(s)) {
		uint64_t now_us = micros(s.time);
		IOHIDEventRef event;

		if (s.type < 8 && count[s.type]++ == 0) {
			say("hakios: sensors: the first sample of type %u: %d %d %d %d (scale %d)\n", s.type, s.v[0], s.v[1], s.v[2],
			    s.v[3], s.scale);
		}
		switch (s.type) {
		case HAKIOS_SENSOR_ACCEL: {
			double k = (s.scale > 0 ? s.scale : 8) / 32768.0;
			double x = -s.v[0] * k, y = -s.v[1] * k, z = -s.v[2] * k;  /* Android's sign to iOS's */

			orientation_from(x, y, z, now_us);
			if (sensor.accel != NULL && sensor_due(sensor.accel_made, now_us)) {
				sensor_send(sensor.accel, NULL, IOHIDEventCreateAccelerometerEvent(NULL, s.time, x, y, z, 0),
				    HID_EVENT_ACCELEROMETER);
			}
			break;
		}
		case HAKIOS_SENSOR_GYRO:
			if (sensor.gyro != NULL && sensor_due(sensor.gyro_made, now_us)) {
				double k = GYRO_DPS_PER_COUNT * M_PI / 180;

				sensor_send(sensor.gyro, NULL, IOHIDEventCreateGyroEvent(NULL, s.time, s.v[0] * k, s.v[1] * k,
				    s.v[2] * k, 0), 20);
			}
			break;
		case HAKIOS_SENSOR_MAG:
			if (sensor.compass != NULL && sensor_due(sensor.compass_made, now_us)) {
				sensor_send(sensor.compass, NULL, IOHIDEventCreateCompassEvent(NULL, s.time, s.v[0] * MAG_UT_PER_COUNT,
				    s.v[1] * MAG_UT_PER_COUNT, s.v[2] * MAG_UT_PER_COUNT, 0), 21);
			}
			break;
		case HAKIOS_SENSOR_LIGHT: {
			uint32_t lux = (uint32_t)(s.v[0] < 0 ? 0 : s.v[0]);
			uint32_t diff = lux > lux_sent ? lux - lux_sent : lux_sent - lux;
			bool send = sensor.light != NULL && (lux_sent == UINT32_MAX || diff * 20 > lux_sent || diff > 2 ||
			    now_us - lux_at > 1000000);

			/* on a change of more than 5 % (or 2 lux), and once a second anyway */
			if (send) {
				event = IOHIDEventCreateAmbientLightSensorEvent(NULL, s.time, lux, 0);
				IOHIDEventSetFloatValue(event, FIELD_ALS_ILLUMINANCE, (double)lux);
				sensor_send(sensor.light, sensor.light_made, event, HID_EVENT_ALS);
				lux_sent = lux;
				lux_at = now_us;
			}
			break;
		}
		case HAKIOS_SENSOR_PROXIMITY:
			if (sensor.proximity != NULL && (s.v[0] != 0) != near) {
				near = s.v[0] != 0;
				proximity_near = near;
				say("hakios: sensors: proximity %s\n", near ? "near" : "far");
				sensor_send(sensor.proximity, NULL, IOHIDEventCreateProximtyEvent(NULL, s.time, near ?
				    PROXIMITY_RECEIVER : 0, 0), HID_EVENT_PROXIMITY);
			}
			break;
		default:
			break;
		}
	}
	say("hakios: sensors: %s: %s\n", HAKIOS_SENSORS_DEVICE, strerror(errno));
	return NULL;
}

/* only when the kernel has a sensor hub running (shub=6): otherwise nothing of this happens */
static void
sensors_start(void)
{
	pthread_t thread;
	int device = open(HAKIOS_SENSORS_DEVICE, O_RDWR);

	if (device < 0 && (device = open(HAKIOS_SENSORS_DEVICE, O_RDONLY)) < 0) {
		return;
	}
	sensors_device = device;
	orientation_fixes();
	if (pthread_create(&thread, NULL, sensors_thread, (void *)(intptr_t)device) == 0) {
		pthread_detach(thread);
	}
}

/*
 * Tap to wake. While the display is off the window server asks the touch screen for TOUCH_MODE_WAKE (Settings >
 * Accessibility > Touch > Tap to Wake), and Apple's multitouch controller then reports a TAP: one finger, down and up
 * again quickly, close to where it landed. The S6SY761 has no such gesture of its own here and reports every contact,
 * so the tap is recognised here, and only a tap asks for the display to be woken -- com.hakios.button.wake,
 * not the lock button (the side button locks now; a tap that pressed it would lock the screen instead of
 * waking it; SpringBoard then
 * shows the lock screen). Until 13 November any finger landing woke it: a palm, the phone picked up or put down, a
 * cable pushed in while holding the phone, cloth in a pocket -- each a wake "for no reason" (build33: the lock screen
 * lit at 00:17:38 by a "Lock" press 0.3 ms long with no side-button press under it, the touch count up by one).
 * Not a tap, and so no wake:
 *   - a second finger at any time during it;
 *   - held longer than TAP_MOST_MS, or moved more than TAP_TRAVEL from where it landed (a sixteenth of the screen);
 *   - the proximity sensor covered when it lands (in a pocket, face down on something): as iOS's own pocket check.
 * Every finger that went down while the display was off is kept from the window server until it is lifted, whatever
 * happens to the display meanwhile (no "moved" or "up" for a "down" it never had).
 */
#define TAP_MOST_MS             350
#define TAP_TRAVEL              4096    /* of 65535 */

static bool
tap_to_wake(IOHIDServiceClientRef buttons, const struct hakios_touch *t)
{
	static unsigned held;                   /* fingers down since the display was off: theirs until lifted */
	static bool candidate;                  /* the one finger down may still be a tap */
	static uint32_t finger, x0, y0;
	static uint64_t down_us;
	unsigned bit = 1u << (t->finger & 31);
	bool wake = (touch_mode & 0xff) == TOUCH_MODE_WAKE && buttons != NULL;

	if (t->type == HAKIOS_TOUCH_DOWN) {
		if (!wake && held == 0) {
			return false;
		}
		/* a second finger, or a finger landing while one of before is still down: no tap */
		candidate = wake && held == 0 && !proximity_near;
		held |= bit;
		finger = t->finger, x0 = t->x, y0 = t->y, down_us = micros(t->time);
		return true;
	}
	if ((held & bit) == 0) {
		return false;
	}
	if (candidate && t->finger == finger) {
		uint32_t dx = t->x > x0 ? t->x - x0 : x0 - t->x, dy = t->y > y0 ? t->y - y0 : y0 - t->y;

		if (dx > TAP_TRAVEL || dy > TAP_TRAVEL || micros(t->time) - down_us > TAP_MOST_MS * 1000ull) {
			candidate = false;
		}
	}
	if (t->type == HAKIOS_TOUCH_UP) {
		held &= ~bit;
		if (candidate && held == 0 && wake) {
			struct hakios_touch press = { .time = t->time, .type = HAKIOS_BUTTON_DOWN, .finger = HAKIOS_BUTTON_WAKE };

			send_button(buttons, &press);
			press.type = HAKIOS_BUTTON_UP;
			send_button(buttons, &press);
		}
		if (held == 0) {
			candidate = false;
		}
	}
	return true;
}

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	struct service *screen_made = NULL;
	struct hakios_touch t;
	unsigned count = 0;
	int device;

	pthread_setname_np("redwood input");
	touch_latency = scion_boot_arg_is("touch_lat", "1");
	touch_fault = scion_boot_arg_is("touch_fault", "1");
	mach_timebase_info(&timebase);
	device = open(HAKIOS_TOUCH_DEVICE, O_RDONLY);
	if (device < 0) {
		say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
		return NULL;
	}
	sleep(3);                       /* let backboardd get as far as starting its event server */
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		/* this waits until the server (this very program) answers */
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("hakios: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("redwood.input", NULL));
		screen = make_service(client, "HakiOS touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true,
		    &screen_made);
		if (screen == NULL) {
			say("hakios: input: a HID client of type %d may not create services\n", types[i]);
		}
	}
	if (screen != NULL) {
		buttons = make_service(client, "HakiOS buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false, NULL);
	}
	say("hakios: input: touch screen service %p, buttons %p\n", (void *)screen, (void *)buttons);
	hid_client = client;            /* the sensors' services are made on it too (sensors_thread()) */
	dispatch_semaphore_signal(input_services_made); /* see wait_for_als_arrival() */
	if (screen == NULL) {
		return NULL;
	}
	screen = keep_screen(client, screen, screen_made);
	if (screen == NULL) {
		say("hakios: input: no touch screen service after making it again\n");
		return NULL;
	}

	while (read(device, &t, sizeof(t)) == (ssize_t)sizeof(t)) {
		uint64_t read_at = mach_absolute_time();

		if (count++ < 4) {
			say("hakios: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
		}
		if (t.type > HAKIOS_TOUCH_UP) {
			if (buttons != NULL) {
				send_button(buttons, &t);
			}
		} else if (tap_to_wake(buttons, &t)) {
			/* (a touch made while the display was off: never the window server's) */
		} else {
			send_touch(screen, &t);
			if (touch_latency) {
				say("tl: i %u posted %llu read %llu sent %llu\n", t.type, micros(t.time), micros(read_at),
				    micros(mach_absolute_time()));
			}
		}
	}
	say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
	return NULL;
}

static void
input_start(void)
{
	pthread_t thread;

	input_services_made = dispatch_semaphore_create(0);
	if (pthread_create(&thread, NULL, input_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

/* ---- containermanagerd ---------------------------------------------------------------------------- */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {
		say("hakios: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	say("hakios: container manager: no personas\n");
}

/* ---------------------------------------------------------------------------------------------- */

/*
 * An OpenGL ES implementation for CoreAnimation (src/eagl.c, Mesa behind it): loaded, it puts
 * itself behind EAGLContext, and the renderer the server then gets is the OpenGL ES one. That
 * is worth it where a GPU does the drawing, and only there: on the phone, when the kernel has
 * started the GPU and keeps it (boot-arg gpu=1), which the service HakiosGPU says (it is there
 * before the first program runs, or not at all) -- or, on the Galaxy S9, HakiosMali, the Mali-G72's, there once the
 * kernel's bring-up has reached its last step (mali=9; Mesa's panfrost then draws). Everywhere else -- QEMU, a run without the
 * boot-arg, a phone without the GPU's firmware in the image, a GPU that did not start --
 * nothing is loaded, and CoreAnimation draws with its own software renderer as in an image
 * without the library.
 * Boot-arg gl=0: not even with a GPU; gl=1: also without one, by Mesa's software driver (slow;
 * for working on eagl.c in QEMU).
 */
static void
opengl_es(void)
{
	const char *arguments = scion_boot_line(), *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1, told = 0;

	if (access(HAKIOS_GL, R_OK) != 0) {
		return;                                 /* (an image built without it) */
	}
	functions_said_yes(arguments);
	compile_shaders_said = scion_boot_arg_is_in(arguments, "glcompile", "1");
	if ((argument = scion_boot_arg_in(arguments, "gl", NULL)) != NULL) {
		wanted = argument[0] != '0';
		told = 1;
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
		if (gpu == 0) {
			gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosMali"));
		}
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	if (!wanted) {
		say("hakios: %s: CoreAnimation keeps its software renderer\n", told ? "gl=0" : "no GPU to draw with");
		return;
	}
	if ((library = dlopen(HAKIOS_GL, RTLD_NOW)) == NULL) {
		say("hakios: %s: %s\n", HAKIOS_GL, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "hakios_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "hakios_gl_function_refused");
}

/*
 * What CoreAnimation's Metal renderer looks for when it starts (CA::OGL::MetalContext asserts metallib_url != nil:
 * this image, made for the iPhone X, has no default.metallib in QuartzCore.framework, only default.pipelinelib).
 * Every NSBundle lookup of a "metallib" or "pipelinelib" resource in the window server is said, with what it found;
 * boot-arg ca_metallib=PATH answers a lookup of default.metallib that found nothing with PATH.
 */
static id (*orig_url_for)(id self, SEL selector, id name, id extension);
static id (*orig_url_for_in)(id self, SEL selector, id name, id extension, id subdirectory);
static const char *ca_metallib;
static unsigned lookups_said;

static const char *
utf8(id string)
{
	return string != NULL ? ((const char *(*)(id, SEL))objc_msgSend)(string, sel_registerName("UTF8String")) : "(nil)";
}

static id
metallib_answer(id self, id name, id extension, id found)
{
	const char *ext = extension != NULL ? utf8(extension) : "";

	if (strstr(ext, "metallib") == NULL && strstr(ext, "pipelinelib") == NULL) {
		return found;
	}
	if (lookups_said++ < 40) {
		id path = found != NULL ? ((id (*)(id, SEL))objc_msgSend)(found, sel_registerName("path")) : NULL;

		say("hakios: %s asks bundle %s for %s.%s: %s\n", getprogname(),
		    utf8(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("bundlePath"))), utf8(name), ext,
		    found != NULL ? utf8(path) : "nothing");
	}
	if (found == NULL && ca_metallib != NULL && name != NULL && strcmp(utf8(name), "default") == 0 &&
	    strcmp(ext, "metallib") == 0) {
		id text = ((id (*)(Class, SEL, const char *))objc_msgSend)(objc_getClass("NSString"),
		    sel_registerName("stringWithUTF8String:"), ca_metallib);

		return ((id (*)(Class, SEL, id))objc_msgSend)(objc_getClass("NSURL"), sel_registerName("fileURLWithPath:"), text);
	}
	return found;
}

static id
my_url_for(id self, SEL selector, id name, id extension)
{
	return metallib_answer(self, name, extension, orig_url_for(self, selector, name, extension));
}

static id
my_url_for_in(id self, SEL selector, id name, id extension, id subdirectory)
{
	return metallib_answer(self, name, extension, orig_url_for_in(self, selector, name, extension, subdirectory));
}

static void
watch_metallib_lookups(const char *arguments)
{
	static char path[256];
	size_t length = 0;
	const char *at = scion_boot_arg_in(arguments, "ca_metallib", &length);
	Class bundle = objc_getClass("NSBundle");
	Method two, three;

	if (at != NULL && length < sizeof(path)) {
		memcpy(path, at, length);
		path[length] = 0;
		ca_metallib = path;
	}
	/* gl1045: this image carries QuartzCore's shaders at /quartzcore/default.metallib
	 * (not under QuartzCore.framework); answer a missing default.metallib lookup with it
	 * without spending cmdline characters. */
	if (ca_metallib == NULL && access("/quartzcore/default.metallib", R_OK) == 0) {
		ca_metallib = "/quartzcore/default.metallib";
	}
	if (bundle == NULL) {
		return;
	}
	if ((two = class_getInstanceMethod(bundle, sel_registerName("URLForResource:withExtension:"))) != NULL) {
		orig_url_for = (id (*)(id, SEL, id, id))method_setImplementation(two, (IMP)my_url_for);
	}
	if ((three = class_getInstanceMethod(bundle, sel_registerName("URLForResource:withExtension:subdirectory:"))) != NULL) {
		orig_url_for_in = (id (*)(id, SEL, id, id, id))method_setImplementation(three, (IMP)my_url_for_in);
	}
	say("hakios: metallib lookups in %s are said%s%s\n", getprogname(), ca_metallib ? "; default.metallib is " : "",
	    ca_metallib ? ca_metallib : "");
}

/* The last steady panel brightness (0-255), saved on the persistent HFS Plus data volume (/private/var,
 * /dev/ufs_userdata_data). On backboardd's start the saved value goes to the kernel before CoreBrightness
 * reads AppleARMBacklight; without a saved value the kernel uses the 50% slider default. */
#define BACKLIGHT_STORE "/private/var/db/hakios-backlight"

static int
backlight_store_read(void)
{
	char buf[32];
	int fd, n, level = 0;
	bool any = false;

	fd = open(BACKLIGHT_STORE, O_RDONLY);
	if (fd < 0) {
		return -1;
	}
	n = (int)read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		return -1;
	}
	for (int i = 0; i < n; i++) {
		if (buf[i] >= '0' && buf[i] <= '9') {
			any = true;
			level = level * 10 + (buf[i] - '0');
			if (level > 255) {
				return -1;
			}
		} else if (any) {
			break;
		}
	}
	return any ? level : -1;
}

static void
backlight_store_write(int level)
{
	char buf[16];
	int fd, n;

	n = snprintf(buf, sizeof(buf), "%d\n", level);
	if (n <= 0) {
		return;
	}
	(void)mkdir("/private/var/db", 0755);
	fd = open(BACKLIGHT_STORE ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return;
	}
	if (write(fd, buf, (size_t)n) != n) {
		close(fd);
		(void)unlink(BACKLIGHT_STORE ".tmp");
		return;
	}
	close(fd);
	if (rename(BACKLIGHT_STORE ".tmp", BACKLIGHT_STORE) != 0) {
		(void)unlink(BACKLIGHT_STORE ".tmp");
	}
}

static void
backlight_boot_restore(void)
{
	int value = backlight_store_read();     /* -1: the kernel's 50% default */

	(void)sysctlbyname("kern.hakios.backlight_boot", NULL, NULL, &value, sizeof(value));
}

static void *
backlight_persist_thread(void *arg)
{
	int last = backlight_store_read();
	int previous = -1;
	unsigned same = 0;

	(void)arg;
	pthread_setname_np("hakios backlight");
	/* after CoreBrightness and the ambient light have settled: the saved value is a steady screen's
	 * brightness, not the boot default or a fade still running */
	sleep(25);
	for (;;) {
		int level = -1;
		size_t len = sizeof(level);

		if (sysctlbyname("kern.hakios.brightness", &level, &len, NULL, 0) == 0 &&
		    level >= 0 && level <= 255) {
			if (level == previous) {
				if (same < 2) {
					same++;
				}
			} else {
				previous = level;
				same = 0;
			}
			if (same >= 1 && level != last) {
				backlight_store_write(level);
				last = level;
			}
		}
		sleep(3);
	}
	return NULL;
}

/* ---- backboardd: open event-driven BootUI prewarm gate (gl1379) ------------------------------- */

struct boot_gate_item {
	char name[64];
	char topic[128];
	int token;
	int ready;
};

static void (*orig_bootui_remove_overlay)(id self, SEL sel, id settings);
static struct boot_gate_item boot_gate_items[HAKIOS_BOOT_GATE_MAX_ITEMS];
static unsigned boot_gate_count;
static int boot_gate_active;
static int boot_gate_released;
static int boot_gate_hold_dim;
static int boot_gate_hooked;
static pthread_mutex_t boot_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static id boot_gate_overlay;
static SEL boot_gate_sel;
static id boot_gate_settings;
static dispatch_source_t boot_gate_timer;
static void (*bks_reset_user_event_timer)(void);
static BOOL (*orig_bs_set_property)(id self, SEL sel, id value, id key);
static int boot_gate_bs_hooked;

static BOOL
my_bs_set_property(id self, SEL sel, id value, id key)
{
	if (__atomic_load_n(&boot_gate_active, __ATOMIC_RELAXED) &&
	    (!__atomic_load_n(&boot_gate_released, __ATOMIC_RELAXED) ||
	     __atomic_load_n(&boot_gate_hold_dim, __ATOMIC_RELAXED)) &&
	    key != nil && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID()) {
		if (CFStringCompare((CFStringRef)key, CFSTR("DisplayBrightnessFactor"), 0) == kCFCompareEqualTo ||
		    CFStringCompare((CFStringRef)key, CFSTR("DisplayBrightnessFactorWithFade"), 0) == kCFCompareEqualTo) {
			double v = 1.0;

			if (value != nil && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
				(void)CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &v);
			}
			if (v <= 0.01) {
				return YES;
			}
		}
	}
	return orig_bs_set_property(self, sel, value, key);
}

static void
boot_gate_hook_brightness(void)
{
	if (boot_gate_bs_hooked) {
		return;
	}
	static const char *const bs_classes[] = {
		"BrightnessSystem",
		"BrightnessSystemClient",
		"BrightnessSystemInternal",
	};
	SEL sel = sel_registerName("setProperty:forKey:");

	for (size_t i = 0; i < sizeof(bs_classes) / sizeof(bs_classes[0]); i++) {
		Class cls = objc_getClass(bs_classes[i]);
		Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

		if (m != NULL) {
			orig_bs_set_property = (BOOL (*)(id, SEL, id, id))method_getImplementation(m);
			method_setImplementation(m, (IMP)my_bs_set_property);
			boot_gate_bs_hooked = 1;
			break;
		}
	}
}

static void
boot_gate_keep_awake(void)
{
	if (bks_reset_user_event_timer == NULL) {
		bks_reset_user_event_timer = (void (*)(void))dlsym(RTLD_DEFAULT, "BKSHIDServicesResetUserEventTimer");
	}
	if (bks_reset_user_event_timer != NULL) {
		bks_reset_user_event_timer();
	}
}

static void
boot_gate_add_item(const char *name)
{
	if (name == NULL || name[0] == '\0' || boot_gate_count >= HAKIOS_BOOT_GATE_MAX_ITEMS) {
		return;
	}
	for (unsigned i = 0; i < boot_gate_count; i++) {
		if (strcmp(boot_gate_items[i].name, name) == 0) {
			return;
		}
	}
	struct boot_gate_item *it = &boot_gate_items[boot_gate_count];

	memset(it, 0, sizeof(*it));
	snprintf(it->name, sizeof(it->name), "%s", name);
	snprintf(it->topic, sizeof(it->topic), "%s%s", HAKIOS_BOOT_READY_PREFIX, name);
	it->token = -1;
	boot_gate_count++;
}

static void
boot_gate_load_items(void)
{
	size_t n = sizeof(hakios_boot_gate_default_items) / sizeof(hakios_boot_gate_default_items[0]);

	boot_gate_count = 0;
	for (size_t i = 0; i < n; i++) {
		boot_gate_add_item(hakios_boot_gate_default_items[i]);
	}
	FILE *fp = fopen(HAKIOS_BOOT_WARM_ITEMS_FILE, "r");

	if (fp != NULL) {
		char line[128];

		while (fgets(line, sizeof(line), fp) != NULL) {
			char *s = line;

			while (*s == ' ' || *s == '\t') {
				s++;
			}
			if (*s == '#' || *s == '\0' || *s == '\n' || *s == '\r') {
				continue;
			}
			char *e = s;

			while (*e != '\0' && *e != '\n' && *e != '\r' && *e != ' ' && *e != '\t' && *e != '#') {
				e++;
			}
			*e = '\0';
			boot_gate_add_item(s);
		}
		fclose(fp);
	}
}

static void
boot_gate_release(void)
{
	id ov = nil;
	SEL sel = NULL;
	id st = nil;

	pthread_mutex_lock(&boot_gate_lock);
	if (boot_gate_released) {
		pthread_mutex_unlock(&boot_gate_lock);
		return;
	}
	__atomic_store_n(&boot_gate_hold_dim, 1, __ATOMIC_RELEASE);
	boot_gate_released = 1;
	for (unsigned i = 0; i < boot_gate_count; i++) {
		if (boot_gate_items[i].token >= 0) {
			notify_cancel(boot_gate_items[i].token);
			boot_gate_items[i].token = -1;
		}
	}
	if (boot_gate_timer != NULL) {
		dispatch_source_cancel(boot_gate_timer);
		boot_gate_timer = NULL;
	}
	ov = boot_gate_overlay;
	sel = boot_gate_sel;
	st = boot_gate_settings;
	boot_gate_overlay = nil;
	boot_gate_settings = nil;
	pthread_mutex_unlock(&boot_gate_lock);

	boot_gate_keep_awake();
	(void)notify_post(HAKIOS_BOOT_GATE_RELEASED_NOTE);
	/* Unconditionally wake SpringBoard into normal lock-screen awake timeout,
	 * and hold dim-blocking for 2s to absorb any late boot-phase idle dim. */
	{
		int wtok = 0;

		if (notify_register_check("com.hakios.button.wake", &wtok) == NOTIFY_STATUS_OK) {
			(void)notify_set_state(wtok, 2);
			(void)notify_post("com.hakios.button.wake");
			notify_cancel(wtok);
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		int wtok = 0;

		boot_gate_keep_awake();
		if (notify_register_check("com.hakios.button.wake", &wtok) == NOTIFY_STATUS_OK) {
			(void)notify_set_state(wtok, 2);
			(void)notify_post("com.hakios.button.wake");
			notify_cancel(wtok);
		}
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		__atomic_store_n(&boot_gate_hold_dim, 0, __ATOMIC_RELEASE);
	});

	if (ov != nil && orig_bootui_remove_overlay != NULL) {
		orig_bootui_remove_overlay(ov, sel, st);
	}
	if (st != nil) {
		objc_release(st);
	}
	if (ov != nil) {
		objc_release(ov);
	}
}

static int
boot_gate_all_ready_locked(void)
{
	for (unsigned i = 0; i < boot_gate_count; i++) {
		if (!boot_gate_items[i].ready && hakios_boot_ready_check_file(boot_gate_items[i].name)) {
			boot_gate_items[i].ready = 1;
		}
		if (!boot_gate_items[i].ready) {
			return 0;
		}
	}
	return 1;
}

static void
my_bootui_remove_overlay(id self, SEL sel, id settings)
{
	const char *cname = self != nil ? object_getClassName(self) : "";

	/* Gate both initial AppleLogo and respawn Spinny boot overlays; pass other overlays through. */
	if (strstr(cname, "AppleLogo") == NULL && strstr(cname, "Spinny") == NULL) {
		orig_bootui_remove_overlay(self, sel, settings);
		return;
	}
	pthread_mutex_lock(&boot_gate_lock);
	if (boot_gate_released || boot_gate_active) {
		pthread_mutex_unlock(&boot_gate_lock);
		orig_bootui_remove_overlay(self, sel, settings);
		return;
	}
	boot_gate_active = 1;
	boot_gate_load_items();

	if (boot_gate_count == 0) {
		__atomic_store_n(&boot_gate_hold_dim, 1, __ATOMIC_RELEASE);
	boot_gate_released = 1;
		pthread_mutex_unlock(&boot_gate_lock);
		orig_bootui_remove_overlay(self, sel, settings);
		return;
	}

	boot_gate_overlay = objc_retain(self);
	boot_gate_sel = sel;
	boot_gate_settings = settings != nil ? objc_retain(settings) : nil;
	unsigned count = boot_gate_count;
	pthread_mutex_unlock(&boot_gate_lock);

	for (unsigned i = 0; i < count; i++) {
		unsigned idx = i;
		int tok = -1;
		uint64_t state = 0;

		if (notify_register_dispatch(boot_gate_items[idx].topic, &tok, dispatch_get_main_queue(), ^(__unused int t) {
			int all_ready = 0;

			pthread_mutex_lock(&boot_gate_lock);
			if (!boot_gate_released) {
				boot_gate_items[idx].ready = 1;
				all_ready = boot_gate_all_ready_locked();
			}
			pthread_mutex_unlock(&boot_gate_lock);
			if (all_ready) {
				boot_gate_release();
			}
		}) == NOTIFY_STATUS_OK) {
			pthread_mutex_lock(&boot_gate_lock);
			boot_gate_items[idx].token = tok;
			if (hakios_boot_ready_check_file(boot_gate_items[idx].name) ||
			    (notify_get_state(tok, &state) == NOTIFY_STATUS_OK && state != 0)) {
				boot_gate_items[idx].ready = 1;
			}
			pthread_mutex_unlock(&boot_gate_lock);
		} else {
			pthread_mutex_lock(&boot_gate_lock);
			boot_gate_items[idx].ready = 1;
			pthread_mutex_unlock(&boot_gate_lock);
		}
	}

	pthread_mutex_lock(&boot_gate_lock);
	int immediate = !boot_gate_released && boot_gate_all_ready_locked();
	pthread_mutex_unlock(&boot_gate_lock);
	if (immediate) {
		boot_gate_release();
		return;
	}

	/* Keep the Apple boot logo brightly lit (never dim/sleep) while prewarming,
	 * and poll marker files every 250 ms as a sandbox-safe fallback. */
	boot_gate_keep_awake();
	dispatch_source_t tmr = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	if (tmr != NULL) {
		static unsigned tick = 0;
		dispatch_source_set_timer(tmr, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC),
		    250 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
		dispatch_source_set_event_handler(tmr, ^{
			int all_ready = 0;
			int released = 0;

			pthread_mutex_lock(&boot_gate_lock);
			released = boot_gate_released;
			if (!released) {
				all_ready = boot_gate_all_ready_locked();
			}
			pthread_mutex_unlock(&boot_gate_lock);
			if (released) {
				return;
			}
			if (all_ready) {
				boot_gate_release();
				return;
			}
			if ((++tick % 4) == 0) {
				boot_gate_keep_awake();
			}
		});
		pthread_mutex_lock(&boot_gate_lock);
		if (!boot_gate_released) {
			boot_gate_timer = tmr;
			dispatch_resume(tmr);
		} else {
			dispatch_source_cancel(tmr);
		}
		pthread_mutex_unlock(&boot_gate_lock);
	}

	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)HAKIOS_BOOT_GATE_TIMEOUT_SEC * NSEC_PER_SEC),
	    dispatch_get_main_queue(), ^{
		boot_gate_release();
	});
}

static void
boot_gate_try_hook(void)
{
	if (boot_gate_hooked) {
		return;
	}
	static const char *const cls_names[] = {
		"BKDisplayRenderOverlay",
		"BKDisplayRenderOverlayAppleLogo",
		"BKDisplayRenderOverlaySpinny",
	};
	static const char *const sel_names[] = {
		"dismissWithAnimationSettings:",
		"_dismissWithAnimationSettings:",
		"dismissWithAnimation:",
	};

	for (size_t c = 0; c < sizeof(cls_names) / sizeof(cls_names[0]) && !boot_gate_hooked; c++) {
		Class cls = objc_getClass(cls_names[c]);

		if (cls == Nil) {
			continue;
		}
		for (size_t s = 0; s < sizeof(sel_names) / sizeof(sel_names[0]); s++) {
			SEL sel = sel_registerName(sel_names[s]);
			unsigned int mcount = 0;
			Method *methods = class_copyMethodList(cls, &mcount);

			for (unsigned int j = 0; j < mcount; j++) {
				if (method_getName(methods[j]) == sel) {
					orig_bootui_remove_overlay = (void (*)(id, SEL, id))method_getImplementation(methods[j]);
					method_setImplementation(methods[j], (IMP)my_bootui_remove_overlay);
					boot_gate_hooked = 1;
					break;
				}
			}
			free(methods);
			if (boot_gate_hooked) {
				break;
			}
		}
	}
}

static void
boot_gate_install(const char *arguments)
{
	/* (gl1403) Boot prewarm gate disabled by default for fast boot; set boot_gate=1 to re-enable. */
	if (!scion_boot_arg_is_in(arguments, "boot_gate", "1")) {
		return;
	}
	boot_gate_try_hook();
	boot_gate_hook_brightness();
	if (!boot_gate_hooked || !boot_gate_bs_hooked) {
		dispatch_async(dispatch_get_main_queue(), ^{
			boot_gate_try_hook();
			boot_gate_hook_brightness();
		});
	}
}

__attribute__((constructor))
static void
hakios_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	if (strcmp(name, "backboardd") == 0) {
		const char *arguments = scion_boot_line();
		pthread_t backlight_thread;

		/* Clear stale boot-ready markers from the previous boot before Metal/ca-warm starts. */
		hakios_boot_ready_reset_dir();
		/* before CoreBrightness reads AppleARMBacklight: the previous run's steady brightness */
		backlight_boot_restore();
		if (pthread_create(&backlight_thread, NULL, backlight_persist_thread, NULL) == 0) {
			pthread_detach(backlight_thread);
		}

		/*
		 * Boot-arg ca_vbl=1: CoreAnimation's frame clock from the display driver's refresh
		 * notifications. QuartzCore takes them (IOMobileFramebufferEnableVSyncNotifications) only on
		 * the phones with an A7 to A10, or when CA_FORCE_TIMER is in the environment
		 * (CADeviceUseVBL()); on the iPhone X it runs a timer of its own instead (CADisplayTimer),
		 * whose phase it would set from the frame timings of a display driver this one is not.
		 */
		if (scion_boot_arg_is_in(arguments, "ca_vbl", "1")) {
			setenv("CA_FORCE_TIMER", "1", 1);
			say("hakios: ca_vbl=1: CoreAnimation is to take the display driver's refresh notifications\n");
		}
		/*
		 * Boot-arg caenv=NAME=VALUE (as many as wanted): into the window server's environment, for
		 * CoreAnimation's own switches (CA_LOG_TRIPLE_BUFFERING=1, CA_FORCE_DOUBLE_BUFFERING=1 ...).
		 */
		size_t length = 0;
		for (const char *argument = scion_boot_arg_in(arguments, "caenv", &length); argument != NULL;
		    argument = scion_boot_arg_in(argument + length, "caenv", &length)) {
			char setting[128];
			char *equals;

			if (length == 0 || length >= sizeof(setting)) {
				continue;
			}
			memcpy(setting, argument, length);
			setting[length] = 0;
			if ((equals = strchr(setting, '=')) != NULL) {
				*equals = 0;
				/* a fraction is written 0p25: the boot-arguments lose what follows a "." of a number (0.008 came as 0) */
				for (char *point = equals + 1; *point != 0; point++) {
					if (*point == 'p' && point > equals + 1 && point[-1] >= '0' && point[-1] <= '9' && point[1] >= '0' && point[1] <= '9') {
						*point = '.';
						break;
					}
				}
				setenv(setting, equals + 1, 1);
				say("hakios: caenv: %s=%s for the window server\n", setting, equals + 1);
			}
		}
		/* gl1045: always answer default.metallib lookups (fallback path set in
		 * watch_metallib_lookups) so CoreAnimation's Metal renderer can start. */
		watch_metallib_lookups(arguments);
		opengl_es();
		window_server_fixes();
		/* diag_start_xudaz */
		gl1433_backboard_diag_install();
		gl1434_backboard_diag_install();
		gl1435_backboard_diag_install();
		gl1436_backboard_diag_install();
		gl1441_backboard_diag_install();
		/* diag_end_xudaz */
		harmony_fixes();
		als_fixes();
		boot_gate_install(arguments);
		/*
		 * brightness_fixes() is not used for now: with it backboardd no longer took our touch
		 * screen service for its own ("still waiting for a main screen digitizer"), whether the
		 * service was made before or after the touch processing starts. (Most likely it only
		 * moved the start of the event server onto the moment make_service() now knows how to
		 * survive; not tried again since, and until it is, the five seconds stay.)
		 */
		input_start();
		sensors_start();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	}
}
