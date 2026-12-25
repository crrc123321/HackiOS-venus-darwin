/*
 * AppleSPULib bundle shim for the in-tree BoardSPU provider.
 *
 * The real AppleSPULib binary lives inside the iOS dyld shared cache. CFPlugIn
 * requires a loadable bundle on disk, so this thin bundle forwards
 * AppleSPULibFactory to the cached image via dlopen().
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stddef.h>

typedef void *(*factory_fn)(CFAllocatorRef allocator, CFUUIDRef type_uuid);

void *
AppleSPULibFactory(CFAllocatorRef allocator, CFUUIDRef type_uuid)
{
	static factory_fn real_factory;
	static void *image;

	if (real_factory == NULL) {
		image = dlopen(
		    "/System/Library/Extensions/AppleSPU.kext/PlugIns/AppleSPULib.plugin/AppleSPULib",
		    RTLD_NOW | RTLD_LOCAL);
		if (image != NULL) {
			real_factory = (factory_fn)dlsym(image, "AppleSPULibFactory");
		}
	}
	return real_factory != NULL ? real_factory(allocator, type_uuid) : NULL;
}
