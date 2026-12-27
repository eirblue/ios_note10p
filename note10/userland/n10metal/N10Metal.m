// v669 (GPU design 27.4 / 28.2): the device. It registers with Metal (the two device protocols, featureProfile, maxBufferLength) and keeps one
// connection to the accelerator service.
#import "N10Metal.h"

extern kern_return_t IOObjectRetain(mach_port_t object);
extern kern_return_t IOObjectRelease(mach_port_t object);
extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t entry, uint64_t *id);

void n10_add_protocol(Class cls, const char *name)
{
	Protocol *p = objc_getProtocol(name);

	if (p != NULL) {
		(void)class_addProtocol(cls, p);
	}
}

@implementation N10MTLDevice
+ (void)load
{
	n10_add_protocol(self, "MTLDevice");
	n10_add_protocol(self, "MTLDeviceSPI");
}

- (BOOL)conformsToProtocol:(Protocol *)protocol
{
	const char *n = protocol != nil ? protocol_getName(protocol) : "";

	if (strcmp(n, "MTLDevice") == 0 || strcmp(n, "MTLDeviceSPI") == 0) {
		return YES;
	}
	return [super conformsToProtocol:protocol];
}

// the base initWithAcceleratorPort: is an unrecognized-selector stub: [super init] is the real base initializer
- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
	uint64_t in = N10_PARAM_ABI, abi = 0;

	self = [super init];
	if (self == nil) {
		return nil;
	}
	(void)IOObjectRetain(port);
	_n10port = port;
	if (n10m_open(port, &_n10conn) != 0) {
		[self release];
		return nil;
	}
	if (n10m_call(_n10conn, N10_SEL_PARAM, &in, 1, &abi, 1) != 0 || abi != N10_GPU_ABI_VERSION) {
		[self release];
		return nil;
	}
	(void)IORegistryEntryGetRegistryEntryID(port, &_n10rid);
	return self;
}

- (void)dealloc
{
	if (_n10conn != 0) {
		n10m_close(_n10conn);
	}
	if (_n10port != 0) {
		(void)IOObjectRelease(_n10port);
	}
	[super dealloc];
}

- (uint32_t)n10Conn { return _n10conn; }
- (void)n10Account:(int64_t)delta { (void)__atomic_add_fetch(&_n10bytes, (uint64_t)delta, __ATOMIC_RELAXED); }

// base methods whose default is useless
- (NSString *)name { return @"N10 Mali-G76"; }
- (mach_port_t)acceleratorPort { return _n10port; }
- (id)newCommandQueueWithDescriptor:(id)descriptor { return [[N10MTLCommandQueue alloc] initWithDevice:self descriptor:descriptor]; }

// MTLDevice
- (NSUInteger)currentAllocatedSize { return (NSUInteger)__atomic_load_n(&_n10bytes, __ATOMIC_RELAXED); }
- (BOOL)hasUnifiedMemory { return YES; }
- (N10Pair)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return (N10Pair){ (length + 4095u) & ~(NSUInteger)4095u, 4096u };
}
- (N10Pair)heapTextureSizeAndAlignWithDescriptor:(id)descriptor
{
	(void)descriptor;
	return (N10Pair){ 0u, 4096u };
}
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (NSUInteger)maxBufferLength { return N10_BO_MAX; }
- (NSUInteger)maxThreadgroupMemoryLength { return 0x8000u; }
- (N10Size)maxThreadsPerThreadgroup { return (N10Size){ 1024u, 1024u, 1024u }; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
	(void)format;
	return 64u;
}
- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	N10MTLBuffer *b = [[N10MTLBuffer alloc] initWithDevice:self length:length];

	(void)options;
	if (b != nil && bytes != NULL) {
		memcpy([b contents], bytes, length);
	}
	return b;
}
- (id)newBufferWithBytesNoCopy:(void *)bytes length:(NSUInteger)length options:(NSUInteger)options deallocator:(id)deallocator
{
	(void)bytes; (void)length; (void)options; (void)deallocator;
	return nil;
}
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return [[N10MTLBuffer alloc] initWithDevice:self length:length];
}
- (id)newDepthStencilStateWithDescriptor:(id)d { (void)d; return nil; }
- (id)newFence { return nil; }
- (id)newHeapWithDescriptor:(id)d { (void)d; return nil; }
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCommandCount:(NSUInteger)n options:(NSUInteger)o { (void)d; (void)n; (void)o; return nil; }
- (id)newSamplerStateWithDescriptor:(id)d { (void)d; return nil; }
- (id)newTextureWithDescriptor:(id)descriptor { return [[N10MTLTexture alloc] initWithDevice:self descriptor:descriptor]; }
- (id)newTextureWithDescriptor:(id)d iosurface:(struct __IOSurface *)s plane:(NSUInteger)p	// v679: with the gallium driver only
{
	return n10_gallium ? [[N10MTLTexture alloc] initWithDevice:self descriptor:d surface:s plane:p] : nil;
}
- (NSUInteger)recommendedMaxWorkingSetSize { return N10_CLIENT_MAX; }
- (uint64_t)registryID { return _n10rid; }
- (N10Size)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples
{
	(void)type; (void)format; (void)samples;
	return (N10Size){ 0u, 0u, 0u };
}
- (N10Size)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples sparsePageSize:(NSInteger)page
{
	(void)type; (void)format; (void)samples; (void)page;
	return (N10Size){ 0u, 0u, 0u };
}
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1u; }

// v674 (GPU design 43.5): no pipeline libraries; the base method reads targetDeviceInfo (0 here) and faults in QuartzCore
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
	(void)path;
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"N10Metal" code:1
					 userInfo:@{ NSLocalizedDescriptionKey : @"N10 Mali-G76 has no pipeline libraries" }];
	}
	return nil;
}

// MTLDeviceSPI
- (NSUInteger)dedicatedMemorySize { return 0u; }
- (NSUInteger)doubleFPConfig { return 0u; }
- (NSUInteger)featureProfile { return 1u; }             // 27.5: the smallest profile with eight colour attachments (a placeholder)
- (NSUInteger)halfFPConfig { return 0u; }
- (BOOL)metalAssertionsEnabled { return _n10assert; }
- (id)newBufferWithIOSurface:(struct __IOSurface *)s { (void)s; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCount:(NSUInteger)n options:(NSUInteger)o { (void)d; (void)n; (void)o; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (void)setMetalAssertionsEnabled:(BOOL)on { _n10assert = on; }
- (NSUInteger)sharedMemorySize { return N10_CLIENT_MAX; }
- (NSUInteger)singleFPConfig { return 0x54u; }
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)supportsSampleCount:(NSUInteger)count { return count == 1u; }
@end
