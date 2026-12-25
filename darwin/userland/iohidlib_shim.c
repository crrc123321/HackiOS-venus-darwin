// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * IOHIDLib bundle shim for virtual SPU HID services.
 *
 * IOHIDServiceClientFastPathInit loads IOHIDLib.plugin via CFPlugIn. Because the
 * real IOHIDLib binary lives in the dyld shared cache, this thin bundle forwards
 * IOHIDLibFactory to the cached image via dlopen().
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stddef.h>

typedef void *(*factory_fn)(CFAllocatorRef allocator, CFUUIDRef type_uuid);

void *
IOHIDLibFactory(CFAllocatorRef allocator, CFUUIDRef type_uuid)
{
	static factory_fn real_factory;
	static void *image;

	if (real_factory == NULL) {
		image = dlopen(
		    "/System/Library/Extensions/IOHIDFamily.kext/PlugIns/IOHIDLib.plugin/IOHIDLib",
		    RTLD_NOW | RTLD_LOCAL);
		if (image != NULL) {
			real_factory = (factory_fn)dlsym(image, "IOHIDLibFactory");
		}
	}
	return real_factory != NULL ? real_factory(allocator, type_uuid) : NULL;
}
