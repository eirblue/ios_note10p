// v669 (GPU design 28.2): buffers and 2D RGBA8 linear textures, each one buffer object. A resource retains its device (the connection).
#include <pthread.h>
#import "N10Metal.h"
#include <arm_neon.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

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
			n10_mem_list();                 // v692 (109.1)
			[self release];
			return nil;
		}
		_n10bo.bytes = length;
		[(N10MTLDevice *)device n10Account:(int64_t)length];
		n10_mem_step();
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
		// v689 (gpu-port 97.3): 3D: one level, read only; the library knows the formats and takes each side 1..64
		if (d != nil && [d textureType] == 7u && levels == 1u && [d sampleCount] == 1u && [d arrayLength] == 1u && [d usage] == 1u &&
		    [d width] >= 1u && [d width] <= 64u && [d height] >= 1u && [d height] <= 64u && [d depth] >= 1u && [d depth] <= 64u) {
			_n10g = n10_lib.texture3((uint32_t)f, (uint32_t)[d width], (uint32_t)[d height], (uint32_t)[d depth]);
			_n10d = _n10g != NULL ? [d depth] : 0u;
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

			_n10bo.bytes += (lw != 0u ? lw : 1u) * (lh != 0u ? lh : 1u) * bpp * (_n10d != 0u ? _n10d : 1u);
		}
		[(N10MTLDevice *)device n10Account:(int64_t)_n10bo.bytes];
		_n10listed = YES;
		n10_mem_texture((uint32_t)_n10w, (uint32_t)_n10h, (uint32_t)f, (uint32_t)_n10usage, _n10bo.bytes, 1);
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

// v688: bytes of one pixel of the formats a surface texture can have, 0 = not one of them
static NSUInteger n10_surf_bpp(NSUInteger f)
{
	return f == 115u ? 8u : f == 70u || f == 80u || f == 81u ? 4u : f == 30u || f == 43u ? 2u : f == 1u || f == 10u ? 1u : 0u;
}

// one line per kind of copied surface: format and plane
static void n10_copy_note(uint32_t f, uint32_t w, uint32_t h, uint32_t row, uint32_t plane)
{
	static uint32_t told[12];
	const uint32_t key = 1u + (f << 4 | plane);
	char line[96];

	for (uint32_t i = 0; i < 12u; i++) {
		uint32_t none = 0;

		if (__atomic_compare_exchange_n(&told[i], &none, key, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			(void)snprintf(line, sizeof(line), "N688B copy f=%u %ux%u row=%u plane=%u", f, w, h, row, plane);
			if (n10_bb) {
				n10_sw_note(line);
			} else {
				NSLog(@"%s", line);
			}
			return;
		}
		if (none == key) {
			return;
		}
	}
}

/*
 * v679 (GPU design 58.5): a texture over an IOSurface: 2D, one level, the plane's size. 70 / 80 / 81 / 115, one plane and a row that is a multiple of 64
 * bytes: the GPU reads and writes the surface's own memory (a pass cleans the caches, n10mesa.dylib). v688 (93.2): every other surface, read only, is a
 * library texture that n10CopyIn fills before a pass. The CPU reaches the surface with IOSurfaceLock in both cases.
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
	const size_t planes = surface != NULL ? IOSurfaceGetPlaneCount(surface) : 0u;
	const NSUInteger bpp = n10_surf_bpp(f);
	NSUInteger w = 0u, h = 0u, row = 0u;

	if (surface != NULL && plane < (planes != 0u ? planes : 1u)) {
		w = planes != 0u ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
		h = planes != 0u ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
		row = planes != 0u ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
	}
	uint32_t stage = 1u;                    // v695 (gpu-port 119.1): 1 descriptor, 2 library, 3 kernel
	// v698 (gpu-port 134.1): 500 = 8 bit 4:2:0 in two planes, read only: an RGBA8 texture of our own, filled by the CPU
	if (d != nil && f == 500u && planes == 2u && plane == 0u && ([d usage] & 6u) == 0u && [d textureType] == 2u && [d mipmapLevelCount] == 1u &&
	    [d sampleCount] == 1u && [d depth] == 1u && [d arrayLength] == 1u && [d width] == w && [d height] == h && w >= 1u && w <= 4096u &&
	    h >= 1u && h <= 4096u && row >= w && IOSurfaceGetBytesPerRowOfPlane(surface, 1u) >= ((w + 1u) & ~(size_t)1u) &&
	    IOSurfaceGetHeightOfPlane(surface, 1u) >= (h + 1u) / 2u) {
		_n10g = n10_lib.texture(70u, (uint32_t)w, (uint32_t)h, 1u);
		_n10copy = _n10yuv = _n10g != NULL;
		stage = 2u;
	} else if (d != nil && bpp != 0u && w != 0u && h != 0u && [d textureType] == 2u && [d mipmapLevelCount] == 1u && [d sampleCount] == 1u &&
	    [d depth] == 1u && [d arrayLength] == 1u && [d width] == w && [d height] == h) {
		if (planes == 0u && bpp >= 4u && row % 64u == 0u) {
			_n10g = n10_lib.surface(IOSurfaceGetID(surface), (uint32_t)f, (uint32_t)w, (uint32_t)h);
			stage = _n10g == NULL ? n10_lib.refusal() : 0u;
		} else if (n10_back_wanted((uint32_t)[d usage], planes, bpp, w, row) && w <= 4096u && h <= 4096u) {
			_n10g = n10_lib.texture((uint32_t)f, (uint32_t)w, (uint32_t)h, 1u);     // v723: drawn into, then read back
			_n10copy = _n10back = _n10g != NULL;
			stage = 2u;
		} else if (([d usage] & 6u) == 0u && w <= 4096u && h <= 4096u && row >= w * bpp) {       // no shader write, no render target
			_n10g = n10_lib.texture((uint32_t)f, (uint32_t)w, (uint32_t)h, 1u);
			_n10copy = _n10g != NULL;
			stage = 2u;
			if (_n10copy) {
				n10_copy_note((uint32_t)f, (uint32_t)w, (uint32_t)h, (uint32_t)row, (uint32_t)plane);
			}
		}
	}
	if (_n10g == NULL) {
		NSLog(@"N10Metal: surface texture refused: format %lu plane %lu", (unsigned long)f, (unsigned long)plane);
		if (surface != NULL) {
			n10_sw_refused(stage, (uint32_t)f, (uint32_t)IOSurfaceGetWidth(surface), (uint32_t)IOSurfaceGetHeight(surface),
			    (uint32_t)IOSurfaceGetBytesPerRow(surface), (uint32_t)planes, d != nil ? (uint32_t)[d usage] : 0u,
			    d != nil ? (uint32_t)[d textureType] : 0u, d != nil ? (uint32_t)[d mipmapLevelCount] : 0u, IOSurfaceGetID(surface));
		}
		[self release];
		return nil;
	}
	_n10surf = (IOSurfaceRef)CFRetain(surface);
	_n10plane = plane;
	_n10w = w;
	_n10h = h;
	_n10usage = [d usage];
	_n10format = f;
	_n10levels = 1u;
	_n10stride = row;
	_n10direct = planes == 0u && row % 64u == 0u;
	n10_sw_surface((uint32_t)f, (uint32_t)_n10w, (uint32_t)_n10h, (uint32_t)_n10stride);
	_n10bo.bytes = _n10copy ? _n10w * _n10h * bpp : _n10stride * _n10h;
	[(N10MTLDevice *)device n10Account:(int64_t)_n10bo.bytes];
	if (_n10copy) {                         // a direct surface is not our memory
		_n10listed = YES;
		n10_mem_texture((uint32_t)_n10w, (uint32_t)_n10h, (uint32_t)f, (uint32_t)_n10usage, _n10bo.bytes, 1);
	}
	return self;
}

- (uint8_t *)n10Base
{
	return IOSurfaceGetPlaneCount(_n10surf) != 0u ? IOSurfaceGetBaseAddressOfPlane(_n10surf, _n10plane) : IOSurfaceGetBaseAddress(_n10surf);
}

- (BOOL)n10IsCopy { return _n10copy; }
- (BOOL)n10IsBack { return _n10back; }
- (BOOL)n10IsYuv { return _n10yuv; }
- (void)n10Rgb:(BOOL)rgb
{
	if (_n10rgb != rgb) {
		_n10rgb = rgb;
		_n10seed = 0u;
	}
}

/*
 * v699 (gpu-port 139.1 item 1): 64 bit hash over all bytes of a plane. Nothing raises IOSurfaceGetSeed in this kernel, so the content decides
 * whether a format 500 picture is converted again. The key moves with the position: equal blocks in another order give another value.
 */
static uint64_t
n10_hash(uint64_t h, const uint8_t *p, size_t n)
{
	uint64x2_t a = vdupq_n_u64(h), b = vdupq_n_u64(h ^ 0x9e3779b97f4a7c15ull), k = vdupq_n_u64(0xbe4ba423396cfeb8ull);
	const uint64x2_t step = vdupq_n_u64(0x165667919e3779f9ull);
	size_t i = 0;

	for (; i + 32u <= n; i += 32u) {
		const uint64x2_t d = vreinterpretq_u64_u8(vld1q_u8(p + i)), e = vreinterpretq_u64_u8(vld1q_u8(p + i + 16u));
		const uint64x2_t x = veorq_u64(d, k), y = veorq_u64(e, k);

		a = vaddq_u64(vmlal_u32(a, vmovn_u64(x), vshrn_n_u64(x, 32)), vextq_u64(d, d, 1));
		b = vaddq_u64(vmlal_u32(b, vmovn_u64(y), vshrn_n_u64(y, 32)), vextq_u64(e, e, 1));
		k = vaddq_u64(k, step);
	}
	const uint64_t lane[4] = { vgetq_lane_u64(a, 0), vgetq_lane_u64(a, 1), vgetq_lane_u64(b, 0), vgetq_lane_u64(b, 1) };

	for (uint32_t j = 0; j < 4u; j++) {
		h = (h ^ lane[j] ^ (lane[j] >> 29)) * 0x100000001b3ull;
	}
	for (; i < n; i++) {
		h = (h ^ p[i]) * 0x100000001b3ull;
	}
	return h ^ (h >> 32);
}

- (uint64_t)n10YuvHash
{
	const uint8_t *yb = IOSurfaceGetBaseAddressOfPlane(_n10surf, 0u), *cb = IOSurfaceGetBaseAddressOfPlane(_n10surf, 1u);

	if (yb == NULL || cb == NULL) {
		return 0u;
	}
	const uint64_t h = n10_hash(0xcbf29ce484222325ull, yb, IOSurfaceGetBytesPerRowOfPlane(_n10surf, 0u) * _n10h);

	return n10_hash(h, cb, IOSurfaceGetBytesPerRowOfPlane(_n10surf, 1u) * ((_n10h + 1u) / 2u)) | 1u;     // never 0: that is "none"
}

/*
 * v698 (gpu-port 134.1): format 500, strips of 64 rows. Components as QuartzCore's image type 30 reads them: R = Cr, G = Y, B = Cb, A = 255, chroma
 * of a 2x2 block repeated. rgb (no fragment buffer 3 at the draw): converted here, matrix of the surface's attachment (default BT.601), 420v = video
 * range, everything else full range.
 */
- (BOOL)n10CopyYuv
{
	const uint8_t *yb = IOSurfaceGetBaseAddressOfPlane(_n10surf, 0u), *cb = IOSurfaceGetBaseAddressOfPlane(_n10surf, 1u);
	const size_t yr = IOSurfaceGetBytesPerRowOfPlane(_n10surf, 0u), cr = IOSurfaceGetBytesPerRowOfPlane(_n10surf, 1u);
	const uint32_t w = (uint32_t)_n10w, h = (uint32_t)_n10h;
	// v728 (gpu-port 262 item 1b): the whole picture, written once; one kept buffer for the process
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	static uint8_t *kept;
	static size_t room;

	if (yb == NULL || cb == NULL) {
		return NO;
	}
	(void)pthread_mutex_lock(&lock);
	if (room < (size_t)w * 4u * h) {
		free(kept);
		kept = malloc((size_t)w * 4u * h);
		room = kept != NULL ? (size_t)w * 4u * h : 0u;
	}
	uint8_t *const out = kept;

	if (out == NULL) {
		(void)pthread_mutex_unlock(&lock);
		return NO;
	}
	const int video = IOSurfaceGetPixelFormat(_n10surf) == (uint32_t)'420v';
	CFTypeRef matrix = IOSurfaceCopyValue(_n10surf, CFSTR("IOSurfaceYCbCrMatrix"));
	const int bt709 = matrix != NULL && CFGetTypeID(matrix) == CFStringGetTypeID() && CFEqual(matrix, CFSTR("ITU_R_709_2"));
	if (matrix != NULL) {
		CFRelease(matrix);
	}
	// 16.16: luma gain, Cr to R, Cb to G, Cr to G, Cb to B
	const int32_t ky = video ? 76309 : 65536;
	const int32_t rv = video ? (bt709 ? 117489 : 104597) : (bt709 ? 103206 : 91881);
	const int32_t gu = video ? (bt709 ? 13975 : 25675) : (bt709 ? 12276 : 22554);
	const int32_t gv = video ? (bt709 ? 34925 : 53279) : (bt709 ? 30679 : 46802);
	const int32_t bu = video ? (bt709 ? 138438 : 132201) : (bt709 ? 121609 : 116130);
	BOOL ok;

	for (uint32_t top = 0; top < h; top += 64u) {
		const uint32_t rows = h - top < 64u ? h - top : 64u;

		for (uint32_t y = 0; y < rows; y++) {
			const uint8_t *py = yb + (size_t)(top + y) * yr, *pc = cb + (size_t)((top + y) / 2u) * cr;
			uint8_t *o = out + (size_t)(top + y) * w * 4u;
			uint32_t x = 0;

			if (!_n10rgb) {
				for (; x + 16u <= w; x += 16u) {
					const uint8x8x2_t c = vld2_u8(pc + x);
					const uint8x8x2_t u = vzip_u8(c.val[0], c.val[0]), v = vzip_u8(c.val[1], c.val[1]);
					const uint8x16x4_t px = { { vcombine_u8(v.val[0], v.val[1]), vld1q_u8(py + x), vcombine_u8(u.val[0], u.val[1]),
					    vdupq_n_u8(255u) } };

					vst4q_u8(o + x * 4u, px);
				}
			} else {                        // v699 (139.1 item 2): the numbers of the loop below, 16 pixels at a time
				const int16x8_t off = vdupq_n_s16(video ? 16 : 0), mid = vdupq_n_s16(128);
				const int32x4_t half = vdupq_n_s32(32768);

				for (; x + 16u <= w; x += 16u) {
					const uint8x8x2_t c = vld2_u8(pc + x);
					const uint8x16_t luma = vld1q_u8(py + x);
					const int16x8_t du = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(c.val[0])), mid);
					const int16x8_t dv = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(c.val[1])), mid);
					const int16x8_t l[2] = { vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(luma))), off),
					    vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(luma))), off) };
					uint8x8_t res[3][2];

					for (uint32_t j = 0; j < 2u; j++) {          // 8 pixels, 4 chroma pairs
						const int32x4_t u4 = vmovl_s16(j == 0u ? vget_low_s16(du) : vget_high_s16(du));
						const int32x4_t v4 = vmovl_s16(j == 0u ? vget_low_s16(dv) : vget_high_s16(dv));
						const int32x4_t add[3] = { vmulq_n_s32(v4, rv), vnegq_s32(vmlaq_n_s32(vmulq_n_s32(u4, gu), v4, gv)),
						    vmulq_n_s32(u4, bu) };
						const int32x4_t lo = vmlaq_n_s32(half, vmovl_s16(vget_low_s16(l[j])), ky);
						const int32x4_t hi = vmlaq_n_s32(half, vmovl_s16(vget_high_s16(l[j])), ky);

						for (uint32_t i = 0; i < 3u; i++) {
							const int32x4x2_t t = vzipq_s32(add[i], add[i]);

							res[i][j] = vqmovn_u16(vcombine_u16(vqmovun_s32(vshrq_n_s32(vaddq_s32(lo, t.val[0]), 16)),
							    vqmovun_s32(vshrq_n_s32(vaddq_s32(hi, t.val[1]), 16))));
						}
					}
					const uint8x16x4_t px = { { vcombine_u8(res[0][0], res[0][1]), vcombine_u8(res[1][0], res[1][1]),
					    vcombine_u8(res[2][0], res[2][1]), vdupq_n_u8(255u) } };

					vst4q_u8(o + x * 4u, px);
				}
			}
			for (; x < w; x++) {
				const int32_t l = py[x], u = pc[x & ~1u], v = pc[(x & ~1u) + 1u];
				uint8_t *q = o + x * 4u;

				if (!_n10rgb) {
					q[0] = (uint8_t)v;
					q[1] = (uint8_t)l;
					q[2] = (uint8_t)u;
				} else {
					const int32_t g = (l - (video ? 16 : 0)) * ky + 32768;
					const int32_t c3[3] = { (g + rv * (v - 128)) >> 16, (g - gu * (u - 128) - gv * (v - 128)) >> 16,
					    (g + bu * (u - 128)) >> 16 };

					for (uint32_t i = 0; i < 3u; i++) {
						q[i] = (uint8_t)(c3[i] < 0 ? 0 : c3[i] > 255 ? 255 : c3[i]);
					}
				}
				q[3] = 255u;
			}
		}
	}
	ok = n10_lib.write(_n10g, 0u, 0u, 0u, w, h, out, (size_t)w * 4u) == 0;
	(void)pthread_mutex_unlock(&lock);
	return ok;
}

/*
 * v688 (93.2): the surface's pixels now, before the passes of a command buffer use the copy. No "unchanged" shortcut: a wrong one shows an old picture.
 */
- (void)n10CopyIn:(uint64_t)run
{
	if (!_n10copy || _n10surf == NULL || __atomic_exchange_n(&_n10copied, run, __ATOMIC_ACQ_REL) == run) {
		return;
	}
	// v699 (139.1 item 1): a still picture of up to 2.7 million pixels: converted again only when the bytes of its planes have changed
	if (_n10yuv && _n10seed != 0u && IOSurfaceLock(_n10surf, kIOSurfaceLockReadOnly, NULL) == 0) {
		const BOOL same = [self n10YuvHash] == _n10seed;

		(void)IOSurfaceUnlock(_n10surf, kIOSurfaceLockReadOnly, NULL);
		if (same) {
			return;
		}
	}
	const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	// v692 (109.3), v695 (119.3): what the GPU drew is done and synced before the CPU reads. v728 (gpu-port 262 item 1a): only a surface that a
	// pass can draw into directly (one plane, row a multiple of 64) needs it; a picture drawn into our copy is back before n10CopyBack returns
	if (_n10direct) {
		n10_lib.drain();
	}
	if (IOSurfaceLock(_n10surf, kIOSurfaceLockReadOnly, NULL) != 0) {
		return;
	}
	const uint8_t *base = [self n10Base];
	const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

	if (_n10yuv) {
		const uint64_t hash = [self n10YuvHash];    // of what is converted now, after the drain
		const uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

		if ([self n10CopyYuv]) {
			static uint32_t told;
			char line[96];

			_n10seed = hash;
			(void)__atomic_add_fetch(&n10_cop_bytes, _n10w * _n10h * 4u, __ATOMIC_RELAXED);
			if (__atomic_fetch_add(&told, 1u, __ATOMIC_RELAXED) < 8u) {
				(void)snprintf(line, sizeof(line), "N699Y cop us=%llu wait=%llu hash=%llu rgb=%u",
				    (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t2) / 1000u, (t1 - t0) / 1000u, (t2 - t1) / 1000u, _n10rgb ? 1u : 0u);
				if (n10_bb) {
					n10_sw_note(line);
				} else {
					NSLog(@"%s", line);
				}
			}
		}
	} else if (base != NULL) {
		(void)n10_back_fill(n10_lib.write, _n10g, base, _n10w, _n10h, _n10stride);
		(void)__atomic_add_fetch(&n10_cop_bytes, _n10w * _n10h * n10_surf_bpp(_n10format), __ATOMIC_RELAXED);
	}
	(void)IOSurfaceUnlock(_n10surf, kIOSurfaceLockReadOnly, NULL);
	(void)__atomic_add_fetch(&n10_cop_us, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000u, __ATOMIC_RELAXED);
}

// v723 (gpu-port 246.1 item 2): after a pass that drew into the copy: the picture back into the surface before the buffer is reported done
- (void)n10CopyBack
{
	static uint32_t drawn;
	const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	int ok = 0;

	// v728 (gpu-port 262): no drain here: the library read below drains itself, and its wait is counted as "read"
	if (IOSurfaceLock(_n10surf, 0u, NULL) == 0) {
		uint8_t *base = [self n10Base];

		ok = base != NULL && n10_back_store(n10_lib.read, _n10g, base, _n10w, _n10h, _n10stride) == 0;
		(void)IOSurfaceUnlock(_n10surf, 0u, NULL);
	}
	const uint32_t n = __atomic_add_fetch(&drawn, 1u, __ATOMIC_RELAXED);

	if (n <= 8u || n % 100u == 0u) {
		char line[96];

		(void)snprintf(line, sizeof(line), "N723W back n=%u ok=%d %lux%lu row=%lu us=%llu", n, ok, (unsigned long)_n10w, (unsigned long)_n10h,
		    (unsigned long)_n10stride, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000u);
		if (n10_bb) {
			n10_sw_note(line);
		} else {
			NSLog(@"%s", line);
		}
	}
}

- (void)n10Drop
{
	if (_n10listed) {                       // v692: a view is never listed
		n10_mem_texture((uint32_t)_n10w, (uint32_t)_n10h, (uint32_t)_n10format, (uint32_t)_n10usage, _n10bo.bytes, -1);
		_n10listed = NO;
	}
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
	_n10back = parent->_n10back;
	_n10copy = parent->_n10copy;		// the view reads the same library memory: it fills it too
	_n10direct = parent->_n10direct;
	_n10plane = parent->_n10plane;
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
- (NSUInteger)iosurfacePlane { return _n10plane; }

// the CPU side of a surface texture: rows between the region and the caller's memory, under the surface's lock
- (void)n10Surface:(N10Region)r bytes:(uint8_t *)bytes row:(NSUInteger)row write:(BOOL)write
{
	const NSUInteger bpp = n10_surf_bpp(_n10format);
	const uint32_t how = write ? 0u : kIOSurfaceLockReadOnly;

	if (n10_lib.locked != NULL && ![self n10IsCopy]) {
		n10_lib.locked([self n10Object]);      // v693 (114.3): a CPU lock of our own ends the LIVE rule for it
	}
	if (IOSurfaceLock(_n10surf, how, NULL) != 0) {
		return;
	}
	uint8_t *base = [self n10Base];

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
- (NSUInteger)depth { return _n10d != 0u ? _n10d : 1u; }
- (NSUInteger)pixelFormat { return _n10format; }
- (NSUInteger)textureType { return _n10d != 0u ? 7u : _n10type1 ? 0u : 2u; }
- (NSUInteger)mipmapLevelCount { return _n10levels; }
- (NSUInteger)sampleCount { return 1u; }
- (NSUInteger)arrayLength { return 1u; }
- (NSUInteger)usage { return _n10usage; }
// v689 (gpu-port 97.3): the upload of a 3D texture, inside its one level
- (void)n10Write3:(N10Region)r bytes:(const void *)bytes row:(NSUInteger)row image:(NSUInteger)image
{
	if (r.x > 64u || r.y > 64u || r.z > 64u || r.w > 64u || r.h > 64u || r.d > 64u) {
		return;
	}
	(void)n10_lib.write3(_n10g, (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.z, (uint32_t)r.w, (uint32_t)r.h, (uint32_t)r.d, bytes, row, image);
}

// the forms with a slice: a 2D or 3D texture has slice 0 only
- (void)replaceRegion:(N10Region)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
    bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image
{
	if (slice != 0u) {
		return;
	}
	if (_n10d != 0u) {
		if (level == 0u) {
			[self n10Write3:r bytes:bytes row:row image:image];
		}
		return;
	}
	[self replaceRegion:r mipmapLevel:level withBytes:bytes bytesPerRow:row];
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
	if (_n10d != 0u) {
		if (level == 0u && r.d == 1u) {
			[self n10Write3:r bytes:bytes row:row image:0u];
		}
		return;
	}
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
