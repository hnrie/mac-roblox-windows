#include "functions.h"
#include "mac_libraries.h"
#include "studio.h"

typedef struct {
    uint32_t width, height, stride;
    uint64_t size;
    volatile LONG seed, readers;
    uint8_t pixels[];
} Surface;

static char storage_key;
static MacFunction2 get_storage, real_close;
static MacFunction3 real_set_contents, real_order_out;
static MacFunction4 set_storage;
static uint64_t *width_key, *height_key, *stride_key, *size_key, *format_key, *element_key;

static Surface *lookup(uint64_t object) {
    uint64_t data = object ? get_storage(object, (uint64_t)&storage_key) : 0;
    return data ? (Surface *)objc_send(data, "mutableBytes", 0, 0, 0, 0) : NULL;
}

static uint64_t number(uint64_t dictionary, const uint64_t *key) {
    uint64_t value = key ? objc_send(dictionary, "objectForKey:", *key, 0, 0, 0) : 0;
    return value ? objc_send(value, "unsignedLongLongValue", 0, 0, 0, 0) : 0;
}

static MAC uint64_t create_surface(uint64_t properties) {
    uint64_t width = number(properties, width_key), height = number(properties, height_key);
    uint64_t stride = number(properties, stride_key), size = number(properties, size_key);
    uint64_t format = number(properties, format_key), element = number(properties, element_key);
    if (!width || !height || width > 16384 || height > 16384 || (element && element != 4) ||
        (format && format != 0x42475241)) {
        LOG_WARNING("studio: unsupported IOSurface %llux%llu format %#llx", width, height, format);
        return 0;
    }
    if (!stride) {
        stride = width * 4;
    }
    if (!size) {
        size = stride * height;
    }
    if (stride < width * 4 || stride > (1 << 20) || stride % 4 || size < stride * height || size > (1ull << 30)) {
        LOG_ERROR("studio: invalid IOSurface stride or allocation");
        return 0;
    }
    uint64_t data = objc_send(objc_class("NSMutableData"), "dataWithLength:", sizeof(Surface) + size, 0, 0, 0);
    Surface *surface = (Surface *)objc_send(data, "mutableBytes", 0, 0, 0, 0);
    uint64_t object = objc_send(properties, "mutableCopy", 0, 0, 0, 0);
    if (!object || !surface) {
        stop_with_error("cannot allocate a Studio window surface");
    }
    *surface =
        (Surface){.width = (uint32_t)width, .height = (uint32_t)height, .stride = (uint32_t)stride, .size = size};
    set_storage(object, (uint64_t)&storage_key, data, 1);
    LOG_TRACE("studio: IOSurface %llux%llu, row %llu", width, height, stride);
    return object;
}

static MAC void *base_address(uint64_t object) {
    Surface *surface = lookup(object);
    return surface ? surface->pixels : NULL;
}

static MAC size_t bytes_per_row(uint64_t object) {
    Surface *surface = lookup(object);
    return surface ? surface->stride : 0;
}

static MAC size_t allocation_size(uint64_t object) {
    Surface *surface = lookup(object);
    return surface ? surface->size : 0;
}

static MAC int in_use(uint64_t object) {
    Surface *surface = lookup(object);
    return surface && surface->readers;
}

static MAC int lock_surface(uint64_t object, uint32_t flags, uint32_t *seed) {
    (void)flags;
    Surface *surface = lookup(object);
    if (!surface) {
        return KERN_INVALID_ARGUMENT;
    }
    if (seed) {
        *seed = (uint32_t)surface->seed;
    }
    return KERN_SUCCESS;
}

static MAC int unlock_surface(uint64_t object, uint32_t flags, uint32_t *seed) {
    Surface *surface = lookup(object);
    if (!surface) {
        return KERN_INVALID_ARGUMENT;
    }
    if (!(flags & 1)) {
        InterlockedIncrement(&surface->seed);
    }
    if (seed) {
        *seed = (uint32_t)surface->seed;
    }
    return KERN_SUCCESS;
}

static MAC void set_value(uint64_t object, uint64_t key, uint64_t value) {
    if (lookup(object) && key && value) {
        objc_send(object, "setObject:forKey:", value, key, 0, 0);
    }
}

static MAC void remove_value(uint64_t object, uint64_t key) {
    if (lookup(object) && key) {
        objc_send(object, "removeObjectForKey:", key, 0, 0, 0);
    }
}

static MAC void set_contents(uint64_t self, uint64_t sel, uint64_t contents) {
    Surface *surface = lookup(contents);
    if (!surface) {
        real_set_contents(self, sel, contents);
        return;
    }
    uint64_t view = objc_send(self, "delegate", 0, 0, 0, 0);
    if (!view || !(objc_send(view, "isKindOfClass:", objc_class("NSView"), 0, 0, 0) & 0xff)) {
        LOG_WARNING("studio: cannot present a surface without an NSView");
        return;
    }
    InterlockedIncrement(&surface->readers);
    present_studio_view(view, surface->pixels, surface->width, surface->height, surface->stride);
    InterlockedDecrement(&surface->readers);
}

static MAC void order_out(uint64_t self, uint64_t sel, uint64_t sender) {
    hide_studio_window(self);
    real_order_out(self, sel, sender);
}

static MAC void close_window(uint64_t self, uint64_t sel) {
    hide_studio_window(self);
    real_close(self, sel);
}

void install_studio_view_hooks(void) {
    MacFunction4 replace = (MacFunction4)find_mac_function(LIBRARY_OBJC, "_class_replaceMethod");
    uint64_t window = objc_class("NSWindow");
    real_set_contents = (MacFunction3)replace(objc_class("CALayer"), objc_selector("setContents:"),
                                              (uint64_t)set_contents, (uint64_t)"v@:@");
    real_order_out = (MacFunction3)replace(window, objc_selector("orderOut:"), (uint64_t)order_out, (uint64_t)"v@:@");
    real_close = (MacFunction2)replace(window, objc_selector("close"), (uint64_t)close_window, (uint64_t)"v@:");
    if (!real_set_contents || !real_order_out || !real_close) {
        stop_with_error("Studio requires Cocoa window and layer methods");
    }
}

void install_studio_surface_hooks(void) {
    get_storage = (MacFunction2)find_mac_function(LIBRARY_OBJC, "_objc_getAssociatedObject");
    set_storage = (MacFunction4)find_mac_function(LIBRARY_OBJC, "_objc_setAssociatedObject");
    width_key = (uint64_t *)find_mac_function(LIBRARY_IO_SURFACE, "_kIOSurfaceWidth");
    height_key = (uint64_t *)find_mac_function(LIBRARY_IO_SURFACE, "_kIOSurfaceHeight");
    stride_key = (uint64_t *)find_mac_function(LIBRARY_IO_SURFACE, "_kIOSurfaceBytesPerRow");
    size_key = (uint64_t *)find_mac_function(LIBRARY_IO_SURFACE, "_kIOSurfaceAllocSize");
    format_key = (uint64_t *)find_mac_function(LIBRARY_IO_SURFACE, "_kIOSurfacePixelFormat");
    element_key = (uint64_t *)find_mac_function(LIBRARY_IO_SURFACE, "_kIOSurfaceBytesPerElement");
    if (!get_storage || !set_storage || !width_key || !height_key || !stride_key || !size_key) {
        stop_with_error("Studio requires IOSurface and Objective-C support in the Mac runtime");
    }
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceCreate", create_surface);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceGetBaseAddress", base_address);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceGetBytesPerRow", bytes_per_row);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceGetAllocSize", allocation_size);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceIsInUse", in_use);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceLock", lock_surface);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceUnlock", unlock_surface);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceSetValue", set_value);
    replace_mac_function(LIBRARY_IO_SURFACE, "_IOSurfaceRemoveValue", remove_value);
}
