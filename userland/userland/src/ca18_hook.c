/*
 * 18.7.8's window server (22H352, QuartzCore as in the iPhone11,8 cache) drawing with OpenGL ES, by src/eagl.c.
 *
 * QuartzCore makes no EAGLContext for the window server any more: its server asks a virtual function for a renderer,
 * which makes one of a Metal device or gives none, and then CoreAnimation draws with the processor. But the OpenGL ES
 * renderer (CA::OGL::GLESContext) is still there. That it can be made there, and how, is the Bergamota project's
 * finding (gpu/eagl/src/ca_server_hook.m, MIT): the two functions are wrapped, and where they give nothing the same
 * objects are made as for Metal, around a GLESContext.
 *
 * And what src/inject.c does for 16.5 with the functions CoreAnimation has no OpenGL ES shader for, at this version's
 * places: function_supported (answered from constants now) and function_uniform. The byte that says which function is
 * drawn is where it was (*(context + 0x10) + 0x10); the numbers are not (board/gl.h).
 *
 * Every address is the cache's as built, and is looked at before it is used: another QuartzCore is left alone.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "board/gl.h"

struct ca18_check {
	uintptr_t at;
	uint32_t word;
};

struct ca18_profile {
	const char *version;
	uintptr_t quartzcore;           /* its mach header */
	uintptr_t names;                /* the functions' names, one pointer each */
	unsigned names_count;
	uintptr_t gles_vtable;          /* CA::OGL::GLESContext's virtual functions */
	uintptr_t gles_make;            /* its constructor (this, EAGLContext *) */
	uintptr_t flags_changed;
	uintptr_t flags;
	uintptr_t zone_once;
	uintptr_t zone_make;
	uintptr_t zone;
	uintptr_t fn_supported;
	uintptr_t fn_uniform;
	uintptr_t renderer_a;
	uintptr_t slot_a;
	uintptr_t renderer_b;
	uintptr_t slot_b;
	struct ca18_check looked_at[7];
};

static const struct ca18_profile profiles[] = {
	{
		/* iOS 18.7.8 (22H352, iPhone11,8 arm64e) */
		.version = "18.7.8",
		.quartzcore = 0x18470f000UL,
		.names = 0x1e7311c58UL,
		.names_count = 106,
		.gles_vtable = 0x1ef984eb8UL,
		.gles_make = 0x1848f968cUL,
		.flags_changed = 0x18488ef40UL,
		.flags = 0x1eb38328cUL,
		.zone_once = 0x1ed834c88UL,
		.zone_make = 0x1847f84c8UL,
		.zone = 0x1ed836630UL,
		.fn_supported = 0x18497fa10UL,
		.fn_uniform = 0x18497b978UL,
		.renderer_a = 0x18476d7c4UL,
		.slot_a = 0x1ef97ce70UL,
		.renderer_b = 0x1848c4908UL,
		.slot_b = 0x1ef97e908UL,
		.looked_at = {
			{ 0x1848f968cUL, 0xd503237f }, { 0x18476d7c4UL, 0xd503237f }, { 0x1848c4908UL, 0xd503237f },
			{ 0x18488ef40UL, 0xf9405008 }, { 0x18497fa10UL, 0xf9400808 }, { 0x18497fa1cUL, 0x7100d53f },
			{ 0x18497b978UL, 0xd503237f },
		},
	},
	{
		/* iPadOS 18.7.12 (22H390, iPad7,11 plain arm64) */
		.version = "18.7.12",
		.quartzcore = 0x18433b000UL,
		.names = 0x1e69c4d88UL,
		.names_count = 106,
		.gles_vtable = 0x1e69b4398UL,
		.gles_make = 0x18450bc84UL,
		.flags_changed = 0x1844a7378UL,
		.flags = 0x1f3b1df6cUL,
		.zone_once = 0x1f2a5c048UL,
		.zone_make = 0x1844186a4UL,
		.zone = 0x1f2a5d9f0UL,
		.fn_supported = 0x184589794UL,
		.fn_uniform = 0x184589800UL,
		.renderer_a = 0x184395468UL,
		.slot_a = 0x1e69ac490UL,
		.renderer_b = 0x1844d9910UL,
		.slot_b = 0x1e69adf28UL,
		.looked_at = {
			{ 0x18450bc84UL, 0xd10203ff }, { 0x184395468UL, 0xa9be4ff4 }, { 0x1844d9910UL, 0xa9bd57f6 },
			{ 0x1844a7378UL, 0xf9405008 }, { 0x184589794UL, 0xf9400808 }, { 0x1845897a0UL, 0x7100d53f },
			{ 0x184589800UL, 0xa9bc5ff8 },
		},
	},
};

void darwin_gl_function_values(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);
void darwin_gl_function_refused(unsigned function);

static uintptr_t base;
static const struct ca18_profile *prof;
#define AT(address)     ((void *)(base + ((address) - prof->quartzcore)))

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	write(2, line, n > (int)sizeof(line) - 1 ? sizeof(line) - 1 : (size_t)n);
}

/* ---- the renderer --------------------------------------------------------------------------------- */

static void *(*orig_renderer_a)(char *server), *(*orig_renderer_b)(char *server);

static void *
zone_calloc(size_t size)
{
	void *(*typed)(malloc_zone_t *, size_t, size_t, unsigned long long) =
	    (void *(*)(malloc_zone_t *, size_t, size_t, unsigned long long))dlsym(RTLD_DEFAULT, "malloc_type_zone_calloc");
	malloc_zone_t *zone;

	if (*(long *)AT(prof->zone_once) != -1) {
		dispatch_once_f((dispatch_once_t *)AT(prof->zone_once), NULL, (dispatch_function_t)AT(prof->zone_make));
	}
	zone = *(malloc_zone_t **)AT(prof->zone);
	return typed != NULL && zone != NULL ? typed(zone, 1, size, 3740020753ull) : calloc(1, size);
}

static id
the_context(void)
{
	static id context;

	if (context == NULL) {
		id object = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("EAGLContext"), sel_registerName("alloc"));

		context = ((id (*)(id, SEL, unsigned long, id))objc_msgSend)(object, sel_registerName("initWithAPI:properties:"),
		    3, NULL);
	}
	return context;
}

/* What the two functions do once they have a Metal device (see ca_server_hook.m), around an OpenGL ES context. */
static void *
make_renderer(char *server, int context_at, int renderer_at, bool first)
{
	char *shared = *(char **)(server + 96), *context, *renderer;
	id gl = the_context();
	uint32_t flags, before, compared;
	void *scratch;

	if (gl == NULL || (context = zone_calloc(2232)) == NULL) {
		return NULL;
	}
	((void *(*)(void *, id))AT(prof->gles_make))(context, gl);
	renderer = zone_calloc(104);
	scratch = malloc(0x40000);
	if (renderer == NULL || scratch == NULL) {
		return NULL;
	}
	*(void **)renderer = context;
	*(void **)(renderer + 48) = scratch;
	*(int *)(renderer + 96) = 1;
	*(void **)(server + context_at) = context;
	*(void **)(server + renderer_at) = renderer;
	*(void **)(shared + 312) = renderer;
	memcpy(&flags, shared + 753, sizeof(flags));    /* (not aligned) */
	flags = first ? (flags & 0x4000 ? 33685520u : 131088u) : 0x20010u;
	flags |= *(uint32_t *)(server + 184);
	compared = first ? flags : *(uint32_t *)(server + 184);
	before = *(uint32_t *)(context + 224);
	*(uint32_t *)(context + 224) = flags;
	*(uint32_t *)(context + 432) = *(uint32_t *)AT(prof->flags) | flags;
	if (((before ^ compared) & 0x2000200) != 0) {
		((void (*)(void *))AT(prof->flags_changed))(context);
	}
	say("darwin-gl: %s: the window server %p draws with OpenGL ES\n", prof->version, (void *)server);
	return renderer;
}

static void *
my_renderer_a(char *server)
{
	void *renderer = orig_renderer_a(server);

	return renderer != NULL ? renderer : make_renderer(server, 1024, 1032, true);
}

static void *
my_renderer_b(char *server)
{
	void *renderer = orig_renderer_b(server);

	return renderer != NULL ? renderer : make_renderer(server, 696, 704, false);
}

/* ---- the functions without a shader ------------------------------------------------------------------- */

static int (*orig_function_supported)(void *context);
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static const char *function_names[256];

static int
my_function_supported(void *context)
{
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported) {
		darwin_gl_function_refused(function);
		if (!said[function]) {
			said[function] = 1;
			say("darwin-gl: CoreAnimation asks for its function %u (\"%s\"), which its OpenGL ES renderer has not\n", function,
			    function_names[function] != NULL ? function_names[function] : "?");
		}
	}
	return supported;
}

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	darwin_gl_function_values(context, *(*(uint8_t **)((char *)context + 0x10) + 0x10), index, components, count, values);
	orig_function_uniform(context, index, components, count, values);
}

/* This version's numbers into 16.5's, by the names, which are read where CoreAnimation has them. */
static bool
number_the_functions(void)
{
	static const char known[] = DARWIN_CA_FUNCTIONS DARWIN_CA_FUNCTIONS_18;
	static uint8_t numbers[256];
	const char *const *names = AT(prof->names);
	unsigned found = 0;

	memset(numbers, DARWIN_CA_COUNT, sizeof(numbers));
	for (unsigned i = 0; i < prof->names_count; i++) {
		const char *name = names[i];

		if ((uintptr_t)name < base || (uintptr_t)name > base + 0x4000000 || strnlen(name, 4) != 3) {
			say("darwin-gl: %s: function %u has no name\n", prof->version, i);
			return false;
		}
		function_names[i] = name;
		for (unsigned k = 0; k < DARWIN_CA_COUNT; k++) {
			if (memcmp(known + 4 * k, name, 3) == 0) {
				numbers[i] = (uint8_t)k;
				found++;
				break;
			}
		}
	}
	darwin_gl_function_numbers(numbers);
	say("darwin-gl: %s: %u of CoreAnimation's %u functions are known by name\n", prof->version, found, prof->names_count);
	return true;
}

/* ---- in it goes ----------------------------------------------------------------------------------------- */

static void *
replace(const char *what, uintptr_t slot, uintptr_t expected, void *ours)
{
	uintptr_t *entry = AT(slot);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	void *original = (void *)*entry;

	if (original != AT(expected)) {
		say("darwin-gl: %s: %s: found %p, expected %p; left alone\n", prof->version, what, original, AT(expected));
		return NULL;
	}
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("darwin-gl: %s: %s: the table cannot be written\n", prof->version, what);
		return NULL;
	}
	*entry = (uintptr_t)ours;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	static bool done;
	Dl_info info;

	(void)slide;
	if (done || !dladdr(header, &info) || info.dli_fname == NULL || strstr(info.dli_fname, "/QuartzCore.framework/QuartzCore") == NULL) {
		return;
	}
	done = true;
	base = (uintptr_t)header;
	prof = NULL;
	for (unsigned p = 0; p < sizeof(profiles) / sizeof(profiles[0]); p++) {
		const struct ca18_profile *cand = &profiles[p];
		bool ok = true;

		for (unsigned i = 0; i < sizeof(cand->looked_at) / sizeof(cand->looked_at[0]); i++) {
			if (*(uint32_t *)(base + (cand->looked_at[i].at - cand->quartzcore)) != cand->looked_at[i].word) {
				ok = false;
				break;
			}
		}
		if (ok) {
			prof = cand;
			break;
		}
	}
	if (prof == NULL) {
		say("darwin-gl: QuartzCore is not a known 18.7.x build; left alone\n");
		return;
	}
	if (!number_the_functions()) {
		return;
	}
	/* the originals first: the window server may ask from another thread as soon as an entry is ours */
	orig_function_supported = (int (*)(void *))AT(prof->fn_supported);
	orig_function_uniform = (void (*)(void *, unsigned, size_t, size_t, const float *))AT(prof->fn_uniform);
	orig_renderer_a = (void *(*)(char *))AT(prof->renderer_a);
	orig_renderer_b = (void *(*)(char *))AT(prof->renderer_b);
	if (!replace("function_supported", prof->gles_vtable + 0x3d8, prof->fn_supported, (void *)my_function_supported) ||
	    !replace("function_uniform", prof->gles_vtable + 0x3e8, prof->fn_uniform, (void *)my_function_uniform)) {
		return;
	}
	say("darwin-gl: %s: the window server's renderer: %s, %s\n", prof->version,
	    replace("renderer (a)", prof->slot_a, prof->renderer_a, (void *)my_renderer_a) ? "ours" : "NOT OURS",
	    replace("renderer (b)", prof->slot_b, prof->renderer_b, (void *)my_renderer_b) ? "ours" : "NOT OURS");
}

__attribute__((constructor)) static void
ca18_install(void)
{
	_dyld_register_func_for_add_image(image_added);
}
