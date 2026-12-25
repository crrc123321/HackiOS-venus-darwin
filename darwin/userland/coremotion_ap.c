/*
 * Patch CoreMotion.framework in the 24B119 (iOS 27.2) dyld shared cache so apps running
 * in-process sensor fusion and compass (Compass.app, CMMotionManager, etc.) use the
 * application-processor fusion and legacy compass paths instead of SPU FastPath.
 *
 * Also applies the CLOrientationNotifier::sendConfiguration NULL-interface guard for any
 * app loading CoreMotion.framework (same fix as userland/userland/src/coremotion_fix.h).
 *
 * Every patch site is verified against its expected instruction words before modifying, so
 * another iOS build is left untouched.
 */
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CM_HEADER_VA 0x1a8746000ULL

struct cm_patch {
	const char *name;
	uint64_t vmaddr;
	uint32_t n;
	uint32_t was[10];
	uint32_t now[10];
};

static const struct cm_patch cm_patches[] = {
	{ "legacycompass", 0x1a87744bcULL, 1, { 0x34000160 }, { 0x1400000b } },
	{ "fusion6",       0x1a87623c0ULL, 1, { 0x37202960 }, { 0x14000003 } },
	{ "fusion9",       0x1a8762420ULL, 1, { 0x37281100 }, { 0xd503201f } },
	{ "gyroonly1",     0x1a876250cULL, 1, { 0x374812a0 }, { 0xd503201f } },
	{ "gyroonly2",     0x1a877a9a4ULL, 1, { 0x37480d60 }, { 0xd503201f } },
	{ "gyroonly3",     0x1a874daf0ULL, 1, { 0x374809e0 }, { 0xd503201f } },
	{ "gyroonly4",     0x1a892a680ULL, 1, { 0x37480b40 }, { 0xd503201f } },
	{ "orientationconfig", 0x1a8787f08ULL, 10,
	  { 0x52800068, 0xf90023e8, 0xf940c260, 0xf9400008, 0xf9405108,
	    0x910137e2, 0x910137e4, 0x910103e5, 0x52800401, 0x52800063 },
	  { 0x52800063, 0xf90023e3, 0xf940c260, 0xb4000b60, 0xf9400008,
	    0xf9405108, 0x910137e2, 0x910137e4, 0x910103e5, 0x52800401 } },
};

static bool
apply_one(uint32_t *at, const uint32_t *was, const uint32_t *now, size_t size, unsigned *ok_count)
{
	if (memcmp(at, now, size) == 0) {
		(*ok_count)++;
		return true;
	}
	if (memcmp(at, was, size) != 0)
		return false;

	vm_address_t page = (vm_address_t)at & ~(vm_address_t)(vm_page_size - 1);
	vm_size_t len = (vm_size_t)((((uintptr_t)at + size + vm_page_size - 1) & ~(uintptr_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS)
		return false;
	memcpy(at, now, size);
	vm_protect(mach_task_self(), page, len, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate(at, size);
	(*ok_count)++;
	return true;
}

static void
cm_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	static bool done;

	if ((uintptr_t)mh != (uintptr_t)(CM_HEADER_VA + (uint64_t)vmaddr_slide))
		return;
	if (__atomic_exchange_n(&done, true, __ATOMIC_ACQ_REL))
		return;

	unsigned ok = 0;
	unsigned total = (unsigned)(sizeof(cm_patches) / sizeof(cm_patches[0]));
	for (size_t i = 0; i < total; i++) {
		const struct cm_patch *p = &cm_patches[i];
		uint32_t *at = (uint32_t *)(uintptr_t)(p->vmaddr + (uint64_t)vmaddr_slide);
		apply_one(at, p->was, p->now, p->n * sizeof(uint32_t), &ok);
	}

	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "darwin: CoreMotion in %s: AP fusion/compass patched (%u/%u)\n", getprogname(), ok, total);
		close(fd);
	}
}

__attribute__((constructor)) static void
coremotion_ap_init(void)
{
	_dyld_register_func_for_add_image(cm_image_added);
}
