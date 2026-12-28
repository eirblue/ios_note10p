// v669 (GPU design 28.2): buffers and 2D RGBA8 linear textures, each one buffer object. A resource retains its device (the connection).
#import "N10Metal.h"
#include <stdio.h>

@interface N10TexDesc : NSObject
- (NSUInteger)textureType;
- (NSUInteger)pixelFormat;
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)sampleCount;
- (NSUInteger)arrayLength;
- (NSUInteger)usage;
@end

BOOL n10_bo_new(uint32_t conn, uint64_t bytes, N10BO *bo)
{
	uint64_t in[3] = { bytes, N10_BO_NOEXEC, 0u }, out[2] = { 0, 0 };

	memset(bo, 0, sizeof(*bo));
	if (n10m_call(conn, N10_SEL_BO_CREATE, in, 3, out, 2) != 0) {
		return NO;
	}
	bo->handle = (uint32_t)out[0];
	bo->va = out[1];
	bo->bytes = bytes;
	bo->map = n10m_map(conn, bo->handle, bytes);
	if (bo->map == NULL) {
		uint64_t h = bo->handle;

		(void)n10m_call(conn, N10_SEL_BO_FREE, &h, 1, NULL, 0);
		bo->bytes = 0;
		return NO;
	}
	return YES;
}

void n10_bo_free(uint32_t conn, N10BO *bo)
{
	if (bo->map != NULL) {
		uint64_t h = bo->handle;

		n10m_unmap(conn, bo->map);
		(void)n10m_call(conn, N10_SEL_BO_FREE, &h, 1, NULL, 0);
		bo->map = NULL;
		bo->bytes = 0;
	}
}

// what a buffer and a texture answer the same way
#define N10_RESOURCE_METHODS \
	- (id)device { return _n10dev; } \
	- (NSUInteger)storageMode { return 0u; } \
	- (NSUInteger)cpuCacheMode { return 1u; } /* the mapping is write-combined */ \
	- (NSUInteger)resourceOptions { return 1u; } \
	- (NSUInteger)hazardTrackingMode { return 0u; } \
	- (NSUInteger)allocatedSize { return (NSUInteger)_n10bo.bytes; } \
	- (void *)n10Object { return _n10g; } \
	- (NSUInteger)protectionOptions { return 0u; } \
	- (void)setProtectionOptions:(NSUInteger)options { (void)options; } \
	- (NSString *)label { return nil; } \
	- (void)setLabel:(NSString *)label { (void)label; } \
	- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2u; } \
	- (id)heap { return nil; } \
	- (NSUInteger)heapOffset { return 0u; } \
	- (void)addDebugMarker:(id)marker range:(NSRange)range { (void)marker; (void)range; } \
	- (void)removeAllDebugMarkers {} \
	- (void)dealloc \
	{ \
		[self n10Drop]; \
		if (_n10g != NULL) { \
			n10_lib.release(_n10g); \
			[(N10MTLDevice *)_n10dev n10Account:-(int64_t)_n10bo.bytes]; \
		} else if (_n10bo.map != NULL) { \
			int64_t bytes = (int64_t)_n10bo.bytes; \
			n10_bo_free([(N10MTLDevice *)_n10dev n10Conn], &_n10bo); \
			[(N10MTLDevice *)_n10dev n10Account:-bytes]; \
		} \
		[_n10dev release]; \
		[super dealloc]; \
	}

@implementation N10MTLBuffer
+ (void)load
{
	n10_add_protocol(self, "MTLBuffer");
}

- (instancetype)initWithDevice:(id)device length:(NSUInteger)length
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_n10dev = [device retain];
	_n10len = length;
	if (n10_gallium) {
		if (length != 0u && length <= N10_BO_MAX) {
			_n10g = n10_lib.buffer(length, &_n10bo.map);
		}
		if (_n10g == NULL) {
			[self release];
			return nil;
		}
		_n10bo.bytes = length;
		[(N10MTLDevice *)device n10Account:(int64_t)length];
		return self;
	}
	if (length == 0u || length > N10_BO_MAX || !n10_bo_new([(N10MTLDevice *)device n10Conn], (length + 4095u) & ~(NSUInteger)4095u, &_n10bo)) {
		[self release];
		return nil;
	}
	[(N10MTLDevice *)device n10Account:(int64_t)_n10bo.bytes];
	return self;
}

- (void)n10Drop {}
- (NSUInteger)length { return _n10len; }
- (void *)contents { return _n10bo.map; }
- (uint64_t)gpuAddress { return _n10bo.va; }
// v684 (gpu-port 78.3): one upload path of the display code; it goes on without it
- (id)newLinearTextureWithDescriptor:(id)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image
{
	(void)d; (void)offset; (void)row; (void)image;
	return nil;
}
N10_RESOURCE_METHODS
@end

@implementation N10MTLTexture
+ (void)load
{
	n10_add_protocol(self, "MTLTexture");
}

- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor
{
	N10TexDesc *d = (N10TexDesc *)descriptor;

	self = [super init];
	if (self == nil) {
		return nil;
	}
	_n10dev = [device retain];
	if (n10_gallium) {
		const NSUInteger f = d != nil ? [d pixelFormat] : 0u;
		const NSUInteger bpp = f == 115u || f == 105u ? 8u : f == 10u || f == 1u ? 1u : f == 30u || f == 43u || f == 23u || f == 25u ? 2u : 4u;
		const NSUInteger levels = d != nil ? [d mipmapLevelCount] : 0u;

		// 2D, one sample, depth 1, one slice; v685 (gpu-port 83.2): mip levels. The library knows the formats and the number of levels
		if (d != nil && [d textureType] == 2u && levels >= 1u && levels <= 13u && [d sampleCount] == 1u && [d depth] == 1u &&
		    [d arrayLength] == 1u && [d width] >= 1u && [d width] <= 4096u && [d height] >= 1u && [d height] <= 4096u) {
			_n10g = n10_lib.texture((uint32_t)f, (uint32_t)[d width], (uint32_t)[d height], (uint32_t)levels);
		}
		// v687 (gpu-port 88.1): 1D: one row, one level, read only; the library takes height 0 for it
		if (d != nil && [d textureType] == 0u && levels == 1u && [d sampleCount] == 1u && [d depth] == 1u && [d arrayLength] == 1u &&
		    [d height] == 1u && [d width] >= 1u && [d width] <= 4096u && [d usage] == 1u) {
			_n10g = n10_lib.texture((uint32_t)f, (uint32_t)[d width], 0u, 1u);
			_n10type1 = YES;
		}
		if (_n10g == NULL) {
			NSLog(@"N10Metal: texture refused: type %lu format %lu", (unsigned long)[d textureType], (unsigned long)f);
			n10_sw_tex_refused((unsigned long)f, (unsigned long)[d width], (unsigned long)[d height], (unsigned long)[d mipmapLevelCount],
			    (unsigned long)[d textureType], (unsigned long)[d usage]);
			[self release];
			return nil;
		}
		_n10w = [d width];
		_n10h = [d height];
		_n10usage = [d usage];
		_n10format = f;
		_n10levels = levels;
		for (NSUInteger l = 0; l < levels; l++) {
			const NSUInteger lw = _n10w >> l, lh = _n10h >> l;

			_n10bo.bytes += (lw != 0u ? lw : 1u) * (lh != 0u ? lh : 1u) * bpp;
		}
		[(N10MTLDevice *)device n10Account:(int64_t)_n10bo.bytes];
		return self;
	}
	// 2D (2), RGBA8Unorm (70), one level, one sample, depth 1, one slice, 1..2048
	if (d == nil || [d textureType] != 2u || [d pixelFormat] != 70u || [d mipmapLevelCount] != 1u || [d sampleCount] != 1u || [d depth] != 1u ||
	    [d arrayLength] != 1u || [d width] < 1u || [d width] > N10_FR_MAX || [d height] < 1u || [d height] > N10_FR_MAX) {
		[self release];
		return nil;
	}
	_n10w = [d width];
	_n10h = [d height];
	_n10usage = [d usage];
	_n10format = 70u;
	_n10levels = 1u;
	_n10stride = (_n10w * 4u + 63u) & ~(NSUInteger)63u;
	if (!n10_bo_new([(N10MTLDevice *)device n10Conn], (_n10stride * _n10h + 4095u) & ~(NSUInteger)4095u, &_n10bo)) {
		[self release];
		return nil;
	}
	[(N10MTLDevice *)device n10Account:(int64_t)_n10bo.bytes];
	return self;
}

/*
 * v679 (GPU design 58.5): a texture over an IOSurface: 2D, one level, plane 0, 70 / 80 / 81 / 115, the surface's size. The GPU reads and writes
 * the surface's own memory; the CPU reaches it with IOSurfaceLock. A pass cleans the caches (n10mesa.dylib).
 */
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor surface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	N10TexDesc *d = (N10TexDesc *)descriptor;

	self = [super init];
	if (self == nil) {
		return nil;
	}
	_n10dev = [device retain];
	const NSUInteger f = d != nil ? [d pixelFormat] : 0u;

	if (d != nil && surface != NULL && plane == 0u && [d textureType] == 2u && [d mipmapLevelCount] == 1u && [d sampleCount] == 1u &&
	    [d depth] == 1u && [d arrayLength] == 1u && [d width] == IOSurfaceGetWidth(surface) && [d height] == IOSurfaceGetHeight(surface)) {
		_n10g = n10_lib.surface(IOSurfaceGetID(surface), (uint32_t)f, (uint32_t)[d width], (uint32_t)[d height]);
	}
	if (_n10g == NULL) {
		NSLog(@"N10Metal: surface texture refused: format %lu plane %lu", (unsigned long)f, (unsigned long)plane);
		if (surface != NULL) {
			n10_sw_refused((uint32_t)f, (uint32_t)IOSurfaceGetWidth(surface), (uint32_t)IOSurfaceGetHeight(surface),
			    (uint32_t)IOSurfaceGetBytesPerRow(surface), (uint32_t)IOSurfaceGetPlaneCount(surface));
		}
		[self release];
		return nil;
	}
	_n10surf = (IOSurfaceRef)CFRetain(surface);
	_n10w = [d width];
	_n10h = [d height];
	_n10usage = [d usage];
	_n10format = f;
	_n10levels = 1u;
	_n10stride = IOSurfaceGetBytesPerRow(surface);
	n10_sw_surface((uint32_t)f, (uint32_t)_n10w, (uint32_t)_n10h, (uint32_t)_n10stride);
	_n10bo.bytes = _n10stride * _n10h;
	[(N10MTLDevice *)device n10Account:(int64_t)_n10bo.bytes];
	return self;
}

- (void)n10Drop
{
	if (_n10surf != NULL) {
		CFRelease(_n10surf);
		_n10surf = NULL;
	}
	[_n10parent release];
	_n10parent = nil;
}

// v684 (gpu-port 79.1 item 4): the same memory with another format; the view keeps its parent and is not counted again
- (id)initViewOf:(N10MTLTexture *)parent object:(void *)object format:(NSUInteger)format
{
	self = [super init];
	if (self == nil) {
		n10_lib.release(object);
		return nil;
	}
	_n10dev = [[parent device] retain];
	_n10parent = [parent retain];
	_n10type1 = [parent textureType] == 0u;
	_n10g = object;
	_n10w = [parent width];
	_n10h = [parent height];
	_n10usage = [parent usage];
	_n10format = format;
	_n10levels = [parent mipmapLevelCount];
	_n10stride = [parent n10Stride];
	_n10surf = [parent iosurface] != NULL ? (IOSurfaceRef)CFRetain([parent iosurface]) : NULL;
	return self;
}

- (id)newTextureViewWithPixelFormat:(NSUInteger)format
{
	void *object = _n10g != NULL ? n10_lib.view(_n10g, (uint32_t)format) : NULL;

	if (object == NULL) {
		char line[64];

		(void)snprintf(line, sizeof(line), "N681B view refused f=%lu of %lu", (unsigned long)format, (unsigned long)_n10format);
		if (n10_bb) {
			n10_sw_note(line);
		} else {
			NSLog(@"%s", line);
		}
		return nil;
	}
	return [[N10MTLTexture alloc] initViewOf:self object:object format:format];
}

// v684 (gpu-port 78.3): a pass is done when commit's work returns
- (void)waitUntilComplete {}

- (IOSurfaceRef)iosurface { return _n10surf; }
- (NSUInteger)iosurfacePlane { return 0u; }

// the CPU side of a surface texture: rows between the region and the caller's memory, under the surface's lock
- (void)n10Surface:(N10Region)r bytes:(uint8_t *)bytes row:(NSUInteger)row write:(BOOL)write
{
	const NSUInteger bpp = _n10format == 115u ? 8u : 4u;
	const uint32_t how = write ? 0u : kIOSurfaceLockReadOnly;

	if (IOSurfaceLock(_n10surf, how, NULL) != 0) {
		return;
	}
	uint8_t *base = IOSurfaceGetBaseAddress(_n10surf);

	for (NSUInteger y = 0; base != NULL && y < r.h; y++) {
		uint8_t *at = base + (r.y + y) * _n10stride + r.x * bpp;

		memcpy(write ? at : bytes + y * row, write ? bytes + y * row : at, r.w * bpp);
	}
	(void)IOSurfaceUnlock(_n10surf, how, NULL);
}

- (uint64_t)n10Address { return _n10bo.va; }
- (void *)n10Map { return _n10bo.map; }
- (NSUInteger)n10Stride { return _n10stride; }
- (NSUInteger)width { return _n10w; }
- (NSUInteger)height { return _n10h; }
- (NSUInteger)depth { return 1u; }
- (NSUInteger)pixelFormat { return _n10format; }
- (NSUInteger)textureType { return _n10type1 ? 0u : 2u; }
- (NSUInteger)mipmapLevelCount { return _n10levels; }
- (NSUInteger)sampleCount { return 1u; }
- (NSUInteger)arrayLength { return 1u; }
- (NSUInteger)usage { return _n10usage; }
// the forms with a slice: a 2D texture has slice 0 only
- (void)replaceRegion:(N10Region)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
    bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image
{
	(void)image;
	if (slice == 0u) {
		[self replaceRegion:r mipmapLevel:level withBytes:bytes bytesPerRow:row];
	}
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image fromRegion:(N10Region)r
    mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	(void)image;
	if (slice == 0u) {
		[self getBytes:bytes bytesPerRow:row fromRegion:r mipmapLevel:level];
	}
}

- (BOOL)n10Inside:(N10Region)r level:(NSUInteger)level
{
	if (level >= _n10levels) {
		return NO;
	}
	const NSUInteger w = _n10w >> level != 0u ? _n10w >> level : 1u, h = _n10h >> level != 0u ? _n10h >> level : 1u;

	return r.z == 0u && r.d == 1u && r.x <= w && r.w <= w - r.x && r.y <= h && r.h <= h - r.y;
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row fromRegion:(N10Region)r mipmapLevel:(NSUInteger)level
{
	if (![self n10Inside:r level:level]) {
		return;
	}
	if (_n10surf != NULL) {
		[self n10Surface:r bytes:bytes row:row write:NO];
		return;
	}
	if (_n10g != NULL) {
		(void)n10_lib.read(_n10g, (uint32_t)level, (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.w, (uint32_t)r.h, bytes, row);
		return;
	}
	for (NSUInteger y = 0; y < r.h; y++) {
		memcpy((uint8_t *)bytes + y * row, (const uint8_t *)_n10bo.map + (r.y + y) * _n10stride + r.x * 4u, r.w * 4u);
	}
}

- (void)replaceRegion:(N10Region)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row
{
	if (![self n10Inside:r level:level]) {
		return;
	}
	if (_n10surf != NULL) {
		[self n10Surface:r bytes:(uint8_t *)bytes row:row write:YES];
		return;
	}
	if (_n10g != NULL) {
		(void)n10_lib.write(_n10g, (uint32_t)level, (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.w, (uint32_t)r.h, bytes, row);
		return;
	}
	for (NSUInteger y = 0; y < r.h; y++) {
		memcpy((uint8_t *)_n10bo.map + (r.y + y) * _n10stride + r.x * 4u, (const uint8_t *)bytes + y * row, r.w * 4u);
	}
}
N10_RESOURCE_METHODS
@end
