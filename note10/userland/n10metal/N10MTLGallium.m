// v676 (GPU design 50): render pipelines and draws over Mesa's gallium driver in n10mesa.dylib (n10g.h). N10Metal keeps its own buffers: a
// pass hands their CPU pointers to the library, which uploads them, draws and copies the target's pixels back. Off until +n10Gallium.
#import "N10Metal.h"
#include <dlfcn.h>

#include "n10g.h"

#define N10MESA_PATH "/System/Library/Extensions/N10Metal.bundle/n10mesa.dylib"

BOOL n10_gallium;
static int (*g_render)(struct n10g_draw *d);
static void *(*g_pipeline)(const void *vbc, size_t vlen, const void *fbc, size_t flen, char *why, size_t cap);

@interface N10PipeAttachment : NSObject
- (NSUInteger)pixelFormat;
- (BOOL)isBlendingEnabled;
@end
@interface N10PipeArray : NSObject
- (N10PipeAttachment *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface N10PipeDesc : NSObject
- (id)vertexFunction;
- (id)fragmentFunction;
- (N10PipeArray *)colorAttachments;
@end
@interface N10Function : NSObject
- (NSData *)bitcodeData;
@end

@interface N10MTLPipeline : NSObject {
@public
	void *pipe;
	id dev;
}
- (id)device;
@end
@implementation N10MTLPipeline
+ (void)load
{
	n10_add_protocol(self, "MTLRenderPipelineState");
}
- (id)device { return dev; }
- (NSString *)label { return nil; }
- (void)dealloc
{
	[dev release];              // the driver's shader objects live as long as the process
	[super dealloc];
}
@end

// the state of one encoder, and (a copy of it) the pass of one draw
@interface N10GPass : NSObject {
@public
	id texture, pipeline, vbuf[N10G_SLOTS], fbuf[N10G_SLOTS];
	NSUInteger voff[N10G_SLOTS], foff[N10G_SLOTS], start, count;
	uint32_t load, color;
}
- (N10GPass *)snapshot;
@end
@implementation N10GPass
- (N10GPass *)snapshot
{
	N10GPass *p = [[N10GPass alloc] init];

	p->texture = [texture retain];
	p->pipeline = [pipeline retain];
	for (uint32_t i = 0; i < N10G_SLOTS; i++) {
		p->vbuf[i] = [vbuf[i] retain];
		p->fbuf[i] = [fbuf[i] retain];
		p->voff[i] = voff[i];
		p->foff[i] = foff[i];
	}
	p->start = start;
	p->count = count;
	p->load = load;
	p->color = color;
	return p;
}
- (void)dealloc
{
	[texture release];
	[pipeline release];
	for (uint32_t i = 0; i < N10G_SLOTS; i++) {
		[vbuf[i] release];
		[fbuf[i] release];
	}
	[super dealloc];
}
@end

// one op of a command buffer: a clear (op->clear 1) or a draw (2); 0 = done, else the job status (255 = not submitted)
uint32_t n10_gallium_op(const N10Op *op, uint64_t *r)
{
	N10GPass *p = op->clear == 2u ? (N10GPass *)op->texture : nil;
	N10MTLTexture *t = (N10MTLTexture *)(p != nil ? p->texture : op->texture);
	const uint32_t color = p != nil ? p->color : op->color;
	struct n10g_draw d;

	memset(&d, 0, sizeof(d));
	d.width = (uint32_t)[t width];
	d.height = (uint32_t)[t height];
	d.stride = (uint32_t)[t n10Stride];
	d.pixels = [t n10Map];
	d.load = p != nil ? p->load : 0u;
	for (uint32_t c = 0; c < 4u; c++) {
		d.clear[c] = (float)(color >> (8u * c) & 0xffu) / 255.0f;
	}
	if (p != nil) {
		d.pipeline = ((N10MTLPipeline *)p->pipeline)->pipe;
		for (uint32_t i = 0; i < N10G_SLOTS; i++) {
			N10MTLBuffer *v = (N10MTLBuffer *)p->vbuf[i], *f = (N10MTLBuffer *)p->fbuf[i];

			if (v != nil && p->voff[i] < [v length]) {
				d.vbuf[i].data = (const uint8_t *)[v contents] + p->voff[i];
				d.vbuf[i].bytes = (uint32_t)([v length] - p->voff[i]);
			}
			if (f != nil && p->foff[i] < [f length]) {
				d.fbuf[i].data = (const uint8_t *)[f contents] + p->foff[i];
				d.fbuf[i].bytes = (uint32_t)([f length] - p->foff[i]);
			}
		}
		d.start = (uint32_t)p->start;
		d.count = (uint32_t)p->count;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	const int rc = g_render(&d);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	r[1] = d.jobs;
	return rc == 0 ? N10_ST_DONE : d.status != N10_ST_DONE && d.status != ~0u ? d.status : 255u;
}

@interface N10MTLRenderEncoder (N10Gallium)
- (N10GPass *)n10State;
@end
@interface N10MTLCommandBuffer (N10Gallium)
- (BOOL)n10AddPass:(id)pass;
@end

@implementation N10MTLCommandBuffer (N10Gallium)
- (BOOL)n10AddPass:(id)pass
{
	if (_n10ops >= N10_OPS) {
		return NO;
	}
	_n10op[_n10ops++] = (N10Op){ 2u, 0u, 0u, 0u, [pass retain] };
	return YES;
}
@end

@implementation N10MTLRenderEncoder (N10Gallium)
- (N10GPass *)n10State
{
	if (_n10state == nil) {
		N10GPass *s = [[N10GPass alloc] init];

		s->texture = [_n10tex retain];
		s->load = _n10load == 2u /* MTLLoadActionClear */ ? 0u : 1u;
		s->color = _n10color;
		_n10state = s;
	}
	return (N10GPass *)_n10state;
}

- (void)n10SetRenderPipelineState:(id)pipeline
{
	N10GPass *s = [self n10State];

	if ([pipeline isKindOfClass:[N10MTLPipeline class]]) {
		[pipeline retain];
		[s->pipeline release];
		s->pipeline = pipeline;
	}
}

- (void)n10SetVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	N10GPass *s = [self n10State];

	if (index < N10G_SLOTS && (buffer == nil || [buffer isKindOfClass:[N10MTLBuffer class]])) {
		[buffer retain];
		[s->vbuf[index] release];
		s->vbuf[index] = buffer;
		s->voff[index] = offset;
	}
}

- (void)n10SetFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	N10GPass *s = [self n10State];

	if (index < N10G_SLOTS && (buffer == nil || [buffer isKindOfClass:[N10MTLBuffer class]])) {
		[buffer retain];
		[s->fbuf[index] release];
		s->fbuf[index] = buffer;
		s->foff[index] = offset;
	}
}

- (void)n10DrawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
	N10GPass *s = [self n10State], *p;

	if (type != 3u /* MTLPrimitiveTypeTriangle */ || s->pipeline == nil || ![s->texture isKindOfClass:[N10MTLTexture class]]) {
		return;
	}
	s->start = start;
	s->count = count;
	p = [s snapshot];
	if ([(N10MTLCommandBuffer *)_n10cb n10AddPass:p]) {
		_n10draws++;
		s->load = 1u;           // a second draw keeps what the first one made
	}
	[p release];
}
@end

@implementation N10MTLDevice (N10Gallium)
- (id)n10NewRenderPipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
	N10PipeDesc *d = (N10PipeDesc *)descriptor;
	N10PipeAttachment *a = [[d colorAttachments] objectAtIndexedSubscript:0];
	NSData *v = [(N10Function *)[d vertexFunction] bitcodeData], *f = [(N10Function *)[d fragmentFunction] bitcodeData];
	char why[128] = "no bitcode";
	void *pipe = NULL;

	if ([a pixelFormat] != 70u || [a isBlendingEnabled]) {
		(void)strlcpy(why, "format or blending", sizeof(why));
	} else if ([v length] != 0 && [f length] != 0) {
		pipe = g_pipeline([v bytes], [v length], [f bytes], [f length], why, sizeof(why));
	}
	if (pipe == NULL) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"N10Metal" code:2 userInfo:@{ NSLocalizedDescriptionKey : @(why) }];
		}
		return nil;
	}
	N10MTLPipeline *p = [[N10MTLPipeline alloc] init];

	p->pipe = pipe;
	p->dev = [self retain];
	if (error != NULL) {
		*error = nil;
	}
	return p;
}

// adds the pipeline and draw methods (without this call the classes answer as before)
+ (BOOL)n10Gallium
{
	static const struct { const char *cls, *sel, *impl, *types; } add[] = {
		{ "N10MTLDevice", "newRenderPipelineStateWithDescriptor:error:", "n10NewRenderPipelineStateWithDescriptor:error:", "@@:@^@" },
		{ "N10MTLRenderEncoder", "setRenderPipelineState:", "n10SetRenderPipelineState:", "v@:@" },
		{ "N10MTLRenderEncoder", "setVertexBuffer:offset:atIndex:", "n10SetVertexBuffer:offset:atIndex:", "v@:@QQ" },
		{ "N10MTLRenderEncoder", "setFragmentBuffer:offset:atIndex:", "n10SetFragmentBuffer:offset:atIndex:", "v@:@QQ" },
		{ "N10MTLRenderEncoder", "drawPrimitives:vertexStart:vertexCount:", "n10DrawPrimitives:vertexStart:vertexCount:", "v@:QQQ" },
	};
	void *lib = dlopen(N10MESA_PATH, RTLD_NOW);

	if (lib == NULL) {
		return NO;
	}
	*(void **)&g_render = dlsym(lib, "n10g_render");
	*(void **)&g_pipeline = dlsym(lib, "n10g_pipeline");
	if (g_render == NULL || g_pipeline == NULL) {
		return NO;
	}
	for (size_t i = 0; i < sizeof(add) / sizeof(add[0]); i++) {
		Class c = objc_getClass(add[i].cls);

		(void)class_replaceMethod(c, sel_registerName(add[i].sel), class_getMethodImplementation(c, sel_registerName(add[i].impl)), add[i].types);
	}
	n10_gallium = YES;
	return YES;
}
@end
