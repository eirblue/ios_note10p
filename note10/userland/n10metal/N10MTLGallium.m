// v676 / v678 (GPU design 50, 54): Metal objects over Mesa's gallium driver in n10mesa.dylib (n10g.h). Buffers, textures, samplers and
// pipelines live in the library; a render encoder records its draws and the command buffer runs them as one pass. Off until +n10Gallium.
#import "N10Metal.h"
#include <dlfcn.h>
#include <stdio.h>
#include <time.h>

#define N10_DRAWS_MAX 4096u

BOOL n10_gallium;
struct n10_gallium_api n10_lib;

static void (*n10_say)(const char *line);        // +n10SetSay: (the test tool); nil = nothing is printed
static uint32_t n10_drew, n10_skipped, n10_jobs, n10_faults, n10_pipelines;

// v680 (design 62.1): the library's die() and notes go where the pipelines' lines go
static void n10_note(const char *line)
{
	if (n10_say != NULL) {
		n10_say(line);
	} else {
		fprintf(stderr, "%s\n", line);
	}
}

static void n10_count(uint32_t *at, uint32_t by)
{
	(void)__atomic_add_fetch(at, by, __ATOMIC_RELAXED);
}

void n10_missed_draw(void) { n10_count(&n10_skipped, 1u); }

@interface N10PipeAttachment : NSObject
- (NSUInteger)pixelFormat;
- (BOOL)isBlendingEnabled;
- (NSUInteger)rgbBlendOperation;
- (NSUInteger)alphaBlendOperation;
- (NSUInteger)sourceRGBBlendFactor;
- (NSUInteger)destinationRGBBlendFactor;
- (NSUInteger)sourceAlphaBlendFactor;
- (NSUInteger)destinationAlphaBlendFactor;
- (NSUInteger)writeMask;
@end
@interface N10PipeArray : NSObject
- (N10PipeAttachment *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface N10VertexEntry : NSObject
- (NSUInteger)format;
- (NSUInteger)offset;
- (NSUInteger)bufferIndex;
- (NSUInteger)stride;
- (NSUInteger)stepFunction;
- (NSUInteger)stepRate;
@end
@interface N10VertexArray : NSObject
- (N10VertexEntry *)objectAtIndexedSubscript:(NSUInteger)i;
@end
@interface N10VertexDesc : NSObject
- (N10VertexArray *)attributes;
- (N10VertexArray *)layouts;
@end
@interface N10PipeDesc : NSObject
- (id)vertexFunction;
- (id)fragmentFunction;
- (N10PipeArray *)colorAttachments;
- (N10VertexDesc *)vertexDescriptor;
@end
@interface N10Function : NSObject
- (NSData *)bitcodeData;
@end
@interface N10SamplerDesc : NSObject
- (NSUInteger)minFilter;
- (NSUInteger)magFilter;
- (NSUInteger)mipFilter;
- (NSUInteger)sAddressMode;
- (NSUInteger)tAddressMode;
- (NSUInteger)rAddressMode;
- (BOOL)normalizedCoordinates;
- (float)lodMinClamp;
- (float)lodMaxClamp;
@end

@interface N10MTLPipeline : NSObject {
@public
	void *pipe;
	id dev;
	uint32_t number;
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
	if (pipe != NULL) {
		n10_lib.release(pipe);
	}
	[dev release];
	[super dealloc];
}
@end

@interface N10MTLSampler : NSObject {
@public
	void *sampler;
	id dev;
}
- (id)device;
@end
@implementation N10MTLSampler
+ (void)load
{
	n10_add_protocol(self, "MTLSamplerState");
}
- (id)device { return dev; }
- (NSString *)label { return nil; }
- (void)dealloc
{
	if (sampler != NULL) {
		n10_lib.release(sampler);
	}
	[dev release];
	[super dealloc];
}
@end

// one render pass: the draws as the library takes them, and what they refer to
@interface N10GPass : NSObject {
@public
	id textures[N10G_TARGETS];      // v682: by colour attachment, nil = none
	NSMutableData *draws;           // struct n10g_draw
	NSMutableArray *keep;
	uint32_t load[N10G_TARGETS];
	float clear[N10G_TARGETS][4];
	uint32_t level[N10G_TARGETS];   // v685
}
- (BOOL)n10HasTarget;
@end
@implementation N10GPass
- (void)dealloc
{
	for (uint32_t i = 0; i < N10G_TARGETS; i++) {
		[textures[i] release];
	}
	[draws release];
	[keep release];
	[super dealloc];
}
- (BOOL)n10HasTarget
{
	for (uint32_t i = 0; i < N10G_TARGETS; i++) {
		if ([textures[i] isKindOfClass:[N10MTLTexture class]]) {
			return YES;
		}
	}
	return NO;
}
@end

// what an encoder has bound: N10MTLBuffer or NSData (set...Bytes) per buffer slot
@interface N10GState : NSObject {
@public
	N10GPass *pass;
	id pipeline, vbuf[N10G_SLOTS], fbuf[N10G_SLOTS], vtex[N10G_SLOTS], ftex[N10G_SLOTS], vsmp[N10G_SLOTS], fsmp[N10G_SLOTS];
	NSUInteger voff[N10G_SLOTS], foff[N10G_SLOTS];
	uint32_t has_viewport, has_scissor, ended;
	float viewport[6];
	uint32_t scissor[4];
}
@end
@implementation N10GState
- (void)dealloc
{
	[pass release];
	[pipeline release];
	for (uint32_t i = 0; i < N10G_SLOTS; i++) {
		[vbuf[i] release];
		[fbuf[i] release];
		[vtex[i] release];
		[ftex[i] release];
		[vsmp[i] release];
		[fsmp[i] release];
	}
	[super dealloc];
}
@end

// v698 (gpu-port 134.1): a format 500 picture at a draw: without fragment buffer 3 the shader wants RGB; the first such draw is reported
static void n10_yuv_draw(N10MTLTexture *t, BOOL buf3)
{
	static uint32_t told;

	[t n10Rgb:!buf3];
	if (__atomic_exchange_n(&told, 1u, __ATOMIC_RELAXED) == 0u) {
		IOSurfaceRef s = [t iosurface];
		const uint32_t pf = (uint32_t)IOSurfaceGetPixelFormat(s);
		char line[120];

		(void)snprintf(line, sizeof(line), "N698B yuv pf=%c%c%c%c f=%u range=%s buf3=%u type=%u", (int)(pf >> 24), (int)(pf >> 16 & 0xffu),
		    (int)(pf >> 8 & 0xffu), (int)(pf & 0xffu), (uint32_t)[t pixelFormat], pf == (uint32_t)'420v' ? "video" : "full", buf3 ? 1u : 0u,
		    (uint32_t)[t textureType]);
		(n10_bb ? n10_sw_note : n10_note)(line);
	}
}

static void n10_keep_in(id *slot, id value)
{
	[value retain];
	[*slot release];
	*slot = value;
}

@interface N10MTLCommandBuffer (N10Gallium)
- (BOOL)n10AddPass:(id)pass;
- (BOOL)n10AddBlit:(id)blit;
@end

/*
 * v685 (gpu-port 83.3): one recorded blit: 0 = mipmaps of a, 1 = copy from a to b, 2 = bytes from buffer a to buffer b. Refused = the call is not
 * allowed (bad(11) after the listing time); the GPU failing is an error of the command buffer.
 */
@interface N10BlitOp : NSObject {
@public
	uint32_t kind, slevel, sx, sy, w, h, dlevel, dx, dy;
	NSUInteger from, to, length;
	id a, b;
}
@end
@implementation N10BlitOp
- (void)dealloc
{
	[a release];
	[b release];
	[super dealloc];
}
@end

static void n10_blit_refused(const char *what)
{
	static uint32_t told;
	char line[96];

	n10_count(&n10_skipped, 1u);                    // the step is left out
	(void)snprintf(line, sizeof(line), "N681B blit refused %s", what);
	if (__atomic_add_fetch(&told, 1u, __ATOMIC_RELAXED) <= 16u) {
		if (n10_bb) {
			n10_sw_note(line);
		} else {
			n10_note(line);
		}
	}
	n10_sw_later(11u);
}

uint32_t n10_blit_op(id blit, uint64_t run)
{
	N10BlitOp *o = (N10BlitOp *)blit;
	int rc = 0;

	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (o->kind == 1u && [(N10MTLTexture *)o->b n10IsCopy]) {       // v688: a copied surface is read only
		n10_blit_refused("surface write");
		return N10_ST_DONE;
	}
	if (o->kind == 1u) {
		[(N10MTLTexture *)o->a n10CopyIn:run];
	}
	if (o->kind == 0u) {
		rc = n10_lib.mipmaps([(N10MTLTexture *)o->a n10Object]);
	} else if (o->kind == 1u) {
		rc = n10_lib.copy([(N10MTLTexture *)o->a n10Object], o->slevel, o->sx, o->sy, o->w, o->h, [(N10MTLTexture *)o->b n10Object],
		    o->dlevel, o->dx, o->dy);
	} else {
		const NSUInteger have = [(N10MTLBuffer *)o->a length], room = [(N10MTLBuffer *)o->b length];

		if (o->from > have || o->length > have - o->from || o->to > room || o->length > room - o->to) {
			rc = -1;
		} else {
			// v729 (gpu-port 266 item 2): the GPU may still write the source or read the target: only those jobs
			n10_lib.wait_buffers([(N10MTLBuffer *)o->a contents], [(N10MTLBuffer *)o->b contents]);
			memmove((uint8_t *)[(N10MTLBuffer *)o->b contents] + o->to, (const uint8_t *)[(N10MTLBuffer *)o->a contents] + o->from, o->length);
		}
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (rc == -1) {
		n10_blit_refused(o->kind == 0u ? "mipmaps" : o->kind == 1u ? "copy" : "bytes");
		return N10_ST_DONE;
	}
	if (rc != 0) {
		n10_count(&n10_faults, 1u);
		return 255u;
	}
	return N10_ST_DONE;
}

@implementation N10MTLBlitEncoder
+ (void)load
{
	n10_add_protocol(self, "MTLBlitCommandEncoder");
}

- (instancetype)initWithCommandBuffer:(N10MTLCommandBuffer *)buffer
{
	self = [super init];
	if (self != nil) {
		_n10cb = [buffer retain];
	}
	return self;
}

- (void)dealloc
{
	[_n10cb release];
	[super dealloc];
}

// a texture that was refused is nil or not ours: the step is left out
- (void)generateMipmapsForTexture:(id)texture
{
	if (![texture isKindOfClass:[N10MTLTexture class]]) {
		return;
	}
	N10BlitOp *o = [[N10BlitOp alloc] init];

	o->a = [texture retain];
	(void)[_n10cb n10AddBlit:o];
	[o release];
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sslice sourceLevel:(NSUInteger)slevel sourceOrigin:(N10Origin)from
    sourceSize:(N10Size)size toTexture:(id)target destinationSlice:(NSUInteger)dslice destinationLevel:(NSUInteger)dlevel
    destinationOrigin:(N10Origin)to
{
	if (![source isKindOfClass:[N10MTLTexture class]] || ![target isKindOfClass:[N10MTLTexture class]]) {
		return;
	}
	if (sslice != 0u || dslice != 0u || from.z != 0u || to.z != 0u || size.d != 1u || slevel > 31u || dlevel > 31u || from.x > 16384u ||
	    from.y > 16384u || to.x > 16384u || to.y > 16384u || size.w > 16384u || size.h > 16384u) {
		n10_blit_refused("slice or depth");
		return;
	}
	N10BlitOp *o = [[N10BlitOp alloc] init];

	o->kind = 1u;
	o->a = [source retain];
	o->b = [target retain];
	o->slevel = (uint32_t)slevel;
	o->sx = (uint32_t)from.x;
	o->sy = (uint32_t)from.y;
	o->w = (uint32_t)size.w;
	o->h = (uint32_t)size.h;
	o->dlevel = (uint32_t)dlevel;
	o->dx = (uint32_t)to.x;
	o->dy = (uint32_t)to.y;
	(void)[_n10cb n10AddBlit:o];
	[o release];
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)from toBuffer:(id)target destinationOffset:(NSUInteger)to size:(NSUInteger)length
{
	if (![source isKindOfClass:[N10MTLBuffer class]] || ![target isKindOfClass:[N10MTLBuffer class]]) {
		return;
	}
	N10BlitOp *o = [[N10BlitOp alloc] init];

	o->kind = 2u;
	o->a = [source retain];
	o->b = [target retain];
	o->from = from;
	o->to = to;
	o->length = length;
	(void)[_n10cb n10AddBlit:o];
	[o release];
}

- (void)endEncoding {}
- (id)device { return [_n10cb device]; }
- (NSString *)label { return nil; }
- (void)setLabel:(NSString *)label { (void)label; }
- (void)pushDebugGroup:(NSString *)group { (void)group; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)text { (void)text; }
- (void)setProtectionOptions:(NSUInteger)options { _n10protect = options; }
- (NSUInteger)protectionOptions { return _n10protect; }
@end

// v692 (109.3): a CPU write under a lock must change the surface's seed, else no clean is ever left out
static int n10_seed_works(void)
{
	static int works = -1;

	if (works < 0) {
		NSDictionary *d = @{ (id)kIOSurfaceWidth : @16, (id)kIOSurfaceHeight : @16, (id)kIOSurfaceBytesPerElement : @4 };
		IOSurfaceRef s = IOSurfaceCreate((CFDictionaryRef)d);

		works = 0;
		if (s != NULL) {
			const uint32_t before = IOSurfaceGetSeed(s);

			if (IOSurfaceLock(s, 0, NULL) == 0) {
				(void)IOSurfaceUnlock(s, 0, NULL);
				works = IOSurfaceGetSeed(s) != before;
			}
			CFRelease(s);
		}
	}
	return works;
}

static void n10_seed_add(id o, const void **seeded, uint32_t *seeds, uint32_t *n)
{
	if (*n >= 64u || ![o isKindOfClass:[N10MTLTexture class]] || [(N10MTLTexture *)o n10IsCopy] || [(N10MTLTexture *)o iosurface] == NULL) {
		return;
	}
	const void *object = [(N10MTLTexture *)o n10Object];

	for (uint32_t i = 0; i < *n; i++) {
		if (seeded[i] == object) {
			return;
		}
	}
	seeded[*n] = object;
	seeds[(*n)++] = IOSurfaceGetSeed([(N10MTLTexture *)o iosurface]);
}

// v693 (gpu-port 114.6): in LIVE, the surfaces this process reads that changed over a gap of about 100 ms (F3); 6 lines, each surface once
static void n10_changed(N10GPass *p, uint64_t run)
{
	static struct { uint32_t id, seed; } seen[32];
	static uint64_t last_ms, gap_run, gap_ms;
	static uint32_t told, next;
	const uint64_t ms = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000u;

	if (ms - last_ms >= 80u && ms - last_ms <= 150u) {
		gap_run = run;
		gap_ms = ms - last_ms;
	}
	last_ms = ms;
	for (id o in p->keep) {
		if (![o isKindOfClass:[N10MTLTexture class]] || [(N10MTLTexture *)o iosurface] == NULL) {
			continue;
		}
		IOSurfaceRef s = [(N10MTLTexture *)o iosurface];
		const uint32_t sid = IOSurfaceGetID(s), seed = IOSurfaceGetSeed(s);
		uint32_t i = 0;

		while (i < 32u && seen[i].id != sid) {
			i++;
		}
		if (i < 32u && seen[i].id != 0u && seen[i].seed != seed && run == gap_run && told < 6u) {
			char line[96];

			told++;
			(void)snprintf(line, sizeof(line), "N681B chg id=%u %zux%zu gap=%llu", sid, IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), gap_ms);
			n10_sw_note(line);
		}
		if (i == 32u) {
			i = next++ % 32u;
			seen[i].id = sid;
		}
		seen[i].seed = seed;
	}
}

// one pass of a command buffer (op->clear 2), v685: or one blit (3); 0 = done, else the job status (255 = not submitted)
uint32_t n10_gallium_op(const N10Op *op, uint64_t *r, uint64_t run)
{
	N10GPass *p = (N10GPass *)op->texture;
	struct n10g_pass g;

	if (op->clear == 3u) {
		return n10_blit_op(op->texture, run);
	}
	memset(&g, 0, sizeof(g));
	for (id o in p->keep) {                 // v688 (93.2): the copied surfaces this pass reads
		if ([o isKindOfClass:[N10MTLTexture class]]) {
			[(N10MTLTexture *)o n10CopyIn:run];
		}
	}
	for (uint32_t i = 0; i < N10G_TARGETS; i++) {
		if ([p->textures[i] isKindOfClass:[N10MTLTexture class]]) {
			if ([(N10MTLTexture *)p->textures[i] n10IsBack]) {      // v723: its old content may be needed
				[(N10MTLTexture *)p->textures[i] n10CopyIn:run];
			}
			g.target[i] = [(N10MTLTexture *)p->textures[i] n10Object];
		}
	}
	memcpy(g.load, p->load, sizeof(g.load));
	memcpy(g.clear, p->clear, sizeof(g.clear));
	memcpy(g.level, p->level, sizeof(g.level));
	g.draws = (const struct n10g_draw *)[p->draws bytes];
	g.ndraws = (uint32_t)([p->draws length] / sizeof(struct n10g_draw));
	const void *seeded[64];                 // v692 (109.3): the direct surface textures of this pass and their seeds
	uint32_t seeds[64], nseeds = 0;

	if (n10_seed_works()) {
		for (uint32_t i = 0; i < N10G_TARGETS; i++) {
			n10_seed_add(p->textures[i], seeded, seeds, &nseeds);
		}
		for (id o in p->keep) {
			n10_seed_add(o, seeded, seeds, &nseeds);
		}
	}
	g.seeded = seeded;
	g.seeds = seeds;
	g.nseeds = nseeds;
	g.live = n10_live_period();             // v693 (gpu-port 114.3)
	if (g.live != 0u) {
		n10_changed(p, run);
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	const int rc = n10_lib.pass(&g);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	r[1] = g.jobs;
	n10_count(&n10_jobs, g.jobs);
	if (rc != 0) {
		n10_count(&n10_faults, 1u);
		n10_count(&n10_skipped, g.ndraws);
		return g.status != N10_ST_DONE && g.status != ~0u ? g.status : 255u;
	}
	for (uint32_t i = 0; i < N10G_TARGETS; i++) {
		if ([p->textures[i] isKindOfClass:[N10MTLTexture class]] && [(N10MTLTexture *)p->textures[i] n10IsBack]) {
			[(N10MTLTexture *)p->textures[i] n10CopyBack];          // v723: before the buffer is scheduled or completed
		}
	}
	n10_count(&n10_drew, g.ndraws - g.refused);
	n10_count(&n10_skipped, g.refused);
	return N10_ST_DONE;
}

// v732 (gpu-port 269.3): a surface of the display's size
static uint32_t n10_display_of(id texture)
{
	N10MTLTexture *t = (N10MTLTexture *)texture;
	IOSurfaceRef s;

	if (![texture isKindOfClass:[N10MTLTexture class]] || (s = [t iosurface]) == NULL || IOSurfaceGetWidth(s) != 1125u ||
	    IOSurfaceGetHeight(s) != 2436u) {
		return 0u;
	}
	return IOSurfaceGetID(s);
}

@implementation N10MTLCommandBuffer (N10Gallium)
// v732: the one display surface the passes draw into, 0 = none; also 0 (commit as before) with two of them, a copied or read-back one, or a blit into one
- (uint32_t)n10DisplayTarget
{
	uint32_t found = 0;

	for (uint32_t i = 0; i < _n10ops; i++) {
		const N10Op *op = &_n10op[i];

		if (op->clear == 3u) {
			if (n10_display_of(((N10BlitOp *)op->texture)->b) != 0u) {
				return 0u;
			}
			continue;
		}
		if (op->clear != 2u) {
			continue;
		}
		for (uint32_t t = 0; t < N10G_TARGETS; t++) {
			N10MTLTexture *x = (N10MTLTexture *)((N10GPass *)op->texture)->textures[t];
			const uint32_t id = n10_display_of(x);

			if (id != 0u && ((found != 0u && found != id) || [x n10IsCopy] || [x n10IsBack])) {
				return 0u;
			}
			found = id != 0u ? id : found;
		}
	}
	return _n10drop ? 0u : found;
}
- (BOOL)n10AddPass:(id)pass
{
	N10Op op = { 2u, 0u, 0u, 0u, pass };

	if (![self n10Add:&op]) {
		return NO;
	}
	[pass retain];
	return YES;
}
- (BOOL)n10AddBlit:(id)blit
{
	N10Op op = { 3u, 0u, 0u, 0u, blit };

	if (![self n10Add:&op]) {
		return NO;
	}
	[blit retain];
	return YES;
}
@end

@implementation N10MTLRenderEncoder (N10Gallium)
- (N10GState *)n10State
{
	if (_n10state == nil) {
		N10GState *s = [[N10GState alloc] init];
		N10GPass *p = [[N10GPass alloc] init];
		p->draws = [[NSMutableData alloc] init];
		p->keep = [[NSMutableArray alloc] init];
		for (uint32_t i = 0; i < N10G_TARGETS; i++) {
			const N10Color c = i == 0u ? _n10clear : _n10moreclear[i - 1u];

			p->textures[i] = [(i == 0u ? _n10tex : _n10more[i - 1u]) retain];
			p->level[i] = _n10level[i];
			p->load[i] = (i == 0u ? _n10load : _n10moreload[i - 1u]) == 2u /* MTLLoadActionClear */ ? 0u : 1u;
			p->clear[i][0] = (float)c.r;
			p->clear[i][1] = (float)c.g;
			p->clear[i][2] = (float)c.b;
			p->clear[i][3] = (float)c.a;
		}
		s->pass = p;
		_n10state = s;
	}
	return (N10GState *)_n10state;
}

// called by endEncoding
- (void)n10EndPass
{
	N10GState *s = [self n10State];

	if (s->ended || ![s->pass n10HasTarget]) {
		return;
	}
	s->ended = 1u;
	BOOL copied = NO;

	for (uint32_t i = 0; i < N10G_TARGETS; i++) {
		copied |= [s->pass->textures[i] isKindOfClass:[N10MTLTexture class]] && [(N10MTLTexture *)s->pass->textures[i] n10IsCopy] &&
		    ![(N10MTLTexture *)s->pass->textures[i] n10IsBack];
	}
	if (_n10refuse || copied) {             // v685 (83.2 item 6); v688: a copied surface cannot be drawn into
		static uint32_t told;

		if (__atomic_add_fetch(&told, 1u, __ATOMIC_RELAXED) <= 8u) {
			(n10_bb ? n10_sw_note : n10_note)("N681B pass refused: slice, resolve or surface");
		}
		n10_count(&n10_skipped, (uint32_t)([s->pass->draws length] / sizeof(struct n10g_draw)));
		return;
	}
	BOOL clears = NO;

	for (uint32_t i = 0; i < N10G_TARGETS; i++) {
		clears |= s->pass->textures[i] != nil && s->pass->load[i] == 0u;
	}
	if ([s->pass->draws length] != 0 || clears) {
		if (![(N10MTLCommandBuffer *)_n10cb n10AddPass:s->pass]) {
			n10_count(&n10_skipped, (uint32_t)([s->pass->draws length] / sizeof(struct n10g_draw)));
		}
	}
}

- (void)n10SetRenderPipelineState:(id)pipeline
{
	N10GState *s = [self n10State];

	n10_keep_in(&s->pipeline, [pipeline isKindOfClass:[N10MTLPipeline class]] ? pipeline : nil);
}

#define N10_SET_BUFFER(name, bufs, offs) \
- (void)name##Buffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index \
{ \
	N10GState *s = [self n10State]; \
	if (index < N10G_SLOTS) { \
		n10_keep_in(&s->bufs[index], [buffer isKindOfClass:[N10MTLBuffer class]] ? buffer : nil); \
		s->offs[index] = offset; \
	} \
} \
- (void)name##BufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index \
{ \
	N10GState *s = [self n10State]; \
	if (index < N10G_SLOTS) { \
		s->offs[index] = offset; \
	} \
} \
- (void)name##Bytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index \
{ \
	N10GState *s = [self n10State]; \
	if (index < N10G_SLOTS) { \
		n10_keep_in(&s->bufs[index], bytes != NULL && length != 0 && length <= 65536u ? [NSData dataWithBytes:bytes length:length] : nil); \
		s->offs[index] = 0; \
	} \
}
N10_SET_BUFFER(n10SetVertex, vbuf, voff)
N10_SET_BUFFER(n10SetFragment, fbuf, foff)

#define N10_SET_OBJECT(name, type, slots) \
- (void)name:(id)object atIndex:(NSUInteger)index \
{ \
	N10GState *s = [self n10State]; \
	if (index < N10G_SLOTS) { \
		n10_keep_in(&s->slots[index], [object isKindOfClass:[type class]] ? object : nil); \
	} \
}
N10_SET_OBJECT(n10SetVertexTexture, N10MTLTexture, vtex)
N10_SET_OBJECT(n10SetFragmentTexture, N10MTLTexture, ftex)
N10_SET_OBJECT(n10SetVertexSamplerState, N10MTLSampler, vsmp)
N10_SET_OBJECT(n10SetFragmentSamplerState, N10MTLSampler, fsmp)

- (void)n10SetViewport:(N10Viewport)v
{
	N10GState *s = [self n10State];
	const double in[6] = { v.x, v.y, v.w, v.h, v.znear, v.zfar };

	for (uint32_t i = 0; i < 6u; i++) {
		if (!(in[i] >= -16384.0 && in[i] <= 16384.0)) {
			return;
		}
		s->viewport[i] = (float)in[i];
	}
	s->has_viewport = 1u;
}

- (void)n10SetScissorRect:(N10Scissor)r
{
	N10GState *s = [self n10State];

	s->scissor[0] = (uint32_t)(r.x > 16384u ? 16384u : r.x);
	s->scissor[1] = (uint32_t)(r.y > 16384u ? 16384u : r.y);
	s->scissor[2] = (uint32_t)(r.w > 16384u ? 16384u : r.w);
	s->scissor[3] = (uint32_t)(r.h > 16384u ? 16384u : r.h);
	s->has_scissor = 1u;
}

static void n10_bind(struct n10g_bind *out, id value, NSUInteger offset, NSMutableArray *keep)
{
	if (value == nil) {
		return;
	}
	[keep addObject:value];
	if ([value isKindOfClass:[N10MTLBuffer class]]) {
		out->buffer = [(N10MTLBuffer *)value n10Object];
		out->offset = offset > 0xffffffffu ? 0xffffffffu : (uint32_t)offset;
	} else {
		out->bytes = [(NSData *)value bytes];
		out->length = (uint32_t)[(NSData *)value length];
	}
}

- (void)n10Draw:(struct n10g_draw *)d
{
	N10GState *s = [self n10State];
	NSMutableArray *keep = s->pass->keep;
	char tex[64] = "", buf[96] = "";
	size_t nt = 0, nb = 0;

	if (s->pipeline == nil || ![s->pass n10HasTarget] ||
	    [s->pass->draws length] / sizeof(*d) >= N10_DRAWS_MAX) {
		n10_count(&n10_skipped, 1u);
		return;
	}
	N10MTLPipeline *p = (N10MTLPipeline *)s->pipeline;

	if (p->pipe == NULL) {                  // v681: the substitute of a refused pipeline draws nothing
		n10_count(&n10_skipped, 1u);
		return;
	}
	[keep addObject:p];
	d->pipeline = p->pipe;
	for (uint32_t i = 0; i < N10G_SLOTS; i++) {
		n10_bind(&d->vbuf[i], s->vbuf[i], s->voff[i], keep);
		n10_bind(&d->fbuf[i], s->fbuf[i], s->foff[i], keep);
		if (s->vtex[i] != nil) {
			[keep addObject:s->vtex[i]];
			d->vtex[i] = [(N10MTLTexture *)s->vtex[i] n10Object];
		}
		if (s->ftex[i] != nil) {
			[keep addObject:s->ftex[i]];
			d->ftex[i] = [(N10MTLTexture *)s->ftex[i] n10Object];
			if ([(N10MTLTexture *)s->ftex[i] n10IsYuv]) {       // v698 (gpu-port 134.1 item 3)
				n10_yuv_draw((N10MTLTexture *)s->ftex[i], s->fbuf[3] != nil);
			}
		}
		if (s->vsmp[i] != nil) {
			[keep addObject:s->vsmp[i]];
			d->vsmp[i] = ((N10MTLSampler *)s->vsmp[i])->sampler;
		}
		if (s->fsmp[i] != nil) {
			[keep addObject:s->fsmp[i]];
			d->fsmp[i] = ((N10MTLSampler *)s->fsmp[i])->sampler;
		}
		if (n10_say != NULL) {
			if (s->ftex[i] != nil && nt < sizeof(tex) - 8) {
				nt += (size_t)snprintf(tex + nt, sizeof(tex) - nt, "%u,", i);
			}
			if (s->vbuf[i] != nil && nb < sizeof(buf) - 16) {
				nb += (size_t)snprintf(buf + nb, sizeof(buf) - nb, "v%u@%u,", i, (uint32_t)s->voff[i]);
			}
			if (s->fbuf[i] != nil && nb < sizeof(buf) - 16) {
				nb += (size_t)snprintf(buf + nb, sizeof(buf) - nb, "f%u@%u,", i, (uint32_t)s->foff[i]);
			}
		}
	}
	d->has_viewport = s->has_viewport;
	d->has_scissor = s->has_scissor;
	{	// v725 (254 item 5): what a buffer redraws of a screen-size target: the union of its draws' scissors
		N10MTLTexture *t = (N10MTLTexture *)s->pass->textures[0];

		if ([t isKindOfClass:[N10MTLTexture class]] && [t width] == 1125u && [t height] == 2436u) {
			n10_damage(s->has_scissor ? s->scissor : NULL);
		}
	}
	memcpy(d->viewport, s->viewport, sizeof(d->viewport));
	memcpy(d->scissor, s->scissor, sizeof(d->scissor));
	[s->pass->draws appendBytes:d length:sizeof(*d)];
	if (n10_say != NULL) {
		char line[200];

		(void)snprintf(line, sizeof(line), "N678D p=%u n=%u ix=%u sc=%u,%u,%u,%u t=%s b=%s", p->number, d->count, d->index_size,
		    d->scissor[0], d->scissor[1], d->scissor[2], d->scissor[3], tex, buf);
		line[119] = 0;
		n10_say(line);
	}
}

static uint32_t n10_u32(NSUInteger v)
{
	return v > 0xffffffffu ? 0xffffffffu : (uint32_t)v;
}

- (void)n10DrawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
    instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
	struct n10g_draw d;

	memset(&d, 0, sizeof(d));
	d.primitive = n10_u32(type);
	d.start = n10_u32(start);
	d.count = n10_u32(count);
	d.instances = n10_u32(instances);
	d.base_instance = n10_u32(base);
	[self n10Draw:&d];
}

- (void)n10DrawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instances
{
	[self n10DrawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:0];
}

- (void)n10DrawPrimitives:(NSUInteger)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
	[self n10DrawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)n10DrawIndexed:(NSUInteger)type indexCount:(NSUInteger)count indexType:(NSUInteger)indexType indexBuffer:(id)buffer
    indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances baseVertex:(NSInteger)vertex baseInstance:(NSUInteger)base
{
	struct n10g_draw d;

	if (![buffer isKindOfClass:[N10MTLBuffer class]] || indexType > 1u || vertex > 0x7fffffff || vertex < -0x7fffffff) {
		n10_count(&n10_skipped, 1u);
		return;
	}
	memset(&d, 0, sizeof(d));
	d.primitive = n10_u32(type);
	d.count = n10_u32(count);
	d.instances = n10_u32(instances);
	d.base_instance = n10_u32(base);
	d.base_vertex = (int32_t)vertex;
	d.index = [(N10MTLBuffer *)buffer n10Object];
	d.index_size = indexType == 0u ? 2u : 4u;
	d.index_offset = n10_u32(offset);
	[[self n10State]->pass->keep addObject:buffer];
	[self n10Draw:&d];
}

- (void)n10DrawIndexedPrimitives:(NSUInteger)type indexCount:(NSUInteger)count indexType:(NSUInteger)indexType indexBuffer:(id)buffer
    indexBufferOffset:(NSUInteger)offset
{
	[self n10DrawIndexed:type indexCount:count indexType:indexType indexBuffer:buffer indexBufferOffset:offset instanceCount:1
	    baseVertex:0 baseInstance:0];
}

- (void)n10DrawIndexedPrimitives:(NSUInteger)type indexCount:(NSUInteger)count indexType:(NSUInteger)indexType indexBuffer:(id)buffer
    indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
{
	[self n10DrawIndexed:type indexCount:count indexType:indexType indexBuffer:buffer indexBufferOffset:offset instanceCount:instances
	    baseVertex:0 baseInstance:0];
}

/*
 * v684 (gpu-port 79.1 item 3, 78.3): the state the display path only resets. A value that would change the picture is said once.
 */
static void n10_state_note(uint32_t bit, const char *what)
{
	static uint32_t told;
	char line[64];

	if ((__atomic_fetch_or(&told, bit, __ATOMIC_RELAXED) & bit) == 0) {
		(void)snprintf(line, sizeof(line), "N681B state %s", what);
		(n10_bb ? n10_sw_note : n10_note)(line);
	}
}
- (void)setFrontFacingWinding:(NSUInteger)winding { (void)winding; }
- (void)setCullMode:(NSUInteger)mode
{
	if (mode != 0u) {
		n10_state_note(1u, "cull");
	}
}
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp { (void)bias; (void)slope; (void)clamp; }
- (void)setTriangleFillMode:(NSUInteger)mode
{
	if (mode != 0u) {
		n10_state_note(2u, "fill");
	}
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	if (r != 0.0f || g != 0.0f || b != 0.0f || a != 0.0f) {
		n10_state_note(4u, "blend colour");
	}
}
- (void)setDepthStencilState:(id)state { (void)state; }
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset
{
	(void)offset;
	if (mode != 0u) {
		n10_state_note(8u, "visibility");
	}
}
- (void)setFragmentTexture:(id)texture atTextureIndex:(NSUInteger)ti samplerState:(id)sampler atSamplerIndex:(NSUInteger)si
{
	[self n10SetFragmentTexture:texture atIndex:ti];
	[self n10SetFragmentSamplerState:sampler atIndex:si];
}

// labels and debug groups carry nothing
- (void)n10Ignore:(id)text { (void)text; }
- (void)n10Nothing {}
@end

static int n10_pipe_new(uint64_t pair)
{
	static uint64_t seen[24];
	static uint32_t n;

	for (uint32_t i = 0; i < 24u; i++) {
		uint64_t none = 0;

		if (__atomic_compare_exchange_n(&seen[i], &none, pair, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			(void)__atomic_add_fetch(&n, 1u, __ATOMIC_RELAXED);
			return 1;
		}
		if (none == pair) {
			return 0;
		}
	}
	return 0;
}

@implementation N10MTLDevice (N10Gallium)
- (id)n10NewRenderPipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
	N10PipeDesc *d = (N10PipeDesc *)descriptor;
	NSData *v = [(N10Function *)[d vertexFunction] bitcodeData], *f = [(N10Function *)[d fragmentFunction] bitcodeData];
	N10VertexDesc *vd = [d vertexDescriptor];
	struct n10g_pipeline_desc g;
	char why[128] = "no bitcode";
	void *pipe = NULL;

	memset(&g, 0, sizeof(g));
	for (NSUInteger i = 0; i < N10G_TARGETS; i++) {      // v682 (gpu-port 71.2): colour attachments 0..2
		N10PipeAttachment *a = [[d colorAttachments] objectAtIndexedSubscript:i];
		struct n10g_colour *c = &g.colour[i];

		c->format = (uint32_t)[a pixelFormat];
		c->write_mask = (uint32_t)[a writeMask];
		c->blend = [a isBlendingEnabled] ? 1u : 0u;
		c->rgb_op = (uint32_t)[a rgbBlendOperation];
		c->alpha_op = (uint32_t)[a alphaBlendOperation];
		c->src_rgb = (uint32_t)[a sourceRGBBlendFactor];
		c->dst_rgb = (uint32_t)[a destinationRGBBlendFactor];
		c->src_alpha = (uint32_t)[a sourceAlphaBlendFactor];
		c->dst_alpha = (uint32_t)[a destinationAlphaBlendFactor];
	}
	for (NSUInteger i = 0; vd != nil && i < 31u && g.nattr < N10G_SLOTS; i++) {
		N10VertexEntry *e = [[vd attributes] objectAtIndexedSubscript:i];

		if ([e format] == 0u) {
			continue;
		}
		N10VertexEntry *l = [[vd layouts] objectAtIndexedSubscript:[e bufferIndex]];
		struct n10g_attribute *out = &g.attr[g.nattr++];

		out->location = (uint32_t)i;
		out->format = (uint32_t)[e format];
		out->offset = (uint32_t)[e offset];
		out->buffer = (uint32_t)[e bufferIndex];
		out->stride = (uint32_t)[l stride];
		out->step = (uint32_t)[l stepFunction];
		out->rate = (uint32_t)[l stepRate];
	}
	if ([v length] != 0 && [f length] != 0) {
		g.vbc = [v bytes];
		g.vlen = [v length];
		g.fbc = [f bytes];
		g.flen = [f length];
		pipe = n10_lib.pipeline(&g, why, sizeof(why));
	}
	if (pipe == NULL && n10_bb) {           // v681: nil would abort CoreAnimation: a substitute, then the switch stops
		char line[150];
		uint32_t vc = 2166136261u, fc = 2166136261u;

		for (NSUInteger i = 0; i < [v length]; i++) {
			vc = (vc ^ ((const uint8_t *)[v bytes])[i]) * 16777619u;
		}
		for (NSUInteger i = 0; i < [f length]; i++) {
			fc = (fc ^ ((const uint8_t *)[f bytes])[i]) * 16777619u;
		}
		(void)snprintf(line, sizeof(line), "N681B pipe v=%08x f=%08x %.60s", vc, fc, why);
		if (n10_pipe_new((uint64_t)vc << 32 | fc)) {       // v685 (83.4 item 3): at most 24, each pair once
			n10_sw_note(line);
		}
		n10_sw_later(1u);
	} else if (pipe == NULL) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:@"N10Metal" code:2 userInfo:@{ NSLocalizedDescriptionKey : @(why) }];
		}
		return nil;
	}
	N10MTLPipeline *p = [[N10MTLPipeline alloc] init];

	p->pipe = pipe;
	p->dev = [self retain];
	p->number = __atomic_add_fetch(&n10_pipelines, 1u, __ATOMIC_RELAXED);
	if (error != NULL) {
		*error = nil;
	}
	return p;
}

- (id)n10NewSamplerStateWithDescriptor:(id)descriptor
{
	N10SamplerDesc *d = (N10SamplerDesc *)descriptor;
	const struct n10g_sampler_desc g = {
		(uint32_t)[d minFilter], (uint32_t)[d magFilter], (uint32_t)[d mipFilter],
		(uint32_t)[d sAddressMode], (uint32_t)[d tAddressMode], (uint32_t)[d rAddressMode],
		[d normalizedCoordinates] ? 0u : 1u, [d lodMinClamp], [d lodMaxClamp],
	};
	void *sampler = n10_lib.sampler(&g);

	if (sampler == NULL) {
		return nil;
	}
	N10MTLSampler *s = [[N10MTLSampler alloc] init];

	s->sampler = sampler;
	s->dev = [self retain];
	return s;
}

// drew, skipped, jobs, failed passes: since the process started
+ (void)n10Counts:(uint32_t *)out
{
	out[0] = __atomic_load_n(&n10_drew, __ATOMIC_RELAXED);
	out[1] = __atomic_load_n(&n10_skipped, __ATOMIC_RELAXED);
	out[2] = __atomic_load_n(&n10_jobs, __ATOMIC_RELAXED);
	out[3] = __atomic_load_n(&n10_faults, __ATOMIC_RELAXED);
}

// v685: how often a blit encoder was asked for
+ (uint32_t)n10Blits
{
	return __atomic_load_n(&n10_blits, __ATOMIC_RELAXED);
}

+ (void)n10SetSay:(void *)say
{
	*(void **)&n10_say = say;
}

// adds the pipeline, sampler and draw methods (without this call the classes answer as before)
+ (BOOL)n10Gallium
{
	static const struct { const char *cls, *sel, *impl, *types; } add[] = {
#define ENC(sel, impl, types) { "N10MTLRenderEncoder", sel, impl, types }
		{ "N10MTLDevice", "newRenderPipelineStateWithDescriptor:error:", "n10NewRenderPipelineStateWithDescriptor:error:", "@@:@^@" },
		{ "N10MTLDevice", "newSamplerStateWithDescriptor:", "n10NewSamplerStateWithDescriptor:", "@@:@" },
		ENC("setRenderPipelineState:", "n10SetRenderPipelineState:", "v@:@"),
		ENC("setVertexBuffer:offset:atIndex:", "n10SetVertexBuffer:offset:atIndex:", "v@:@QQ"),
		ENC("setFragmentBuffer:offset:atIndex:", "n10SetFragmentBuffer:offset:atIndex:", "v@:@QQ"),
		ENC("setVertexBufferOffset:atIndex:", "n10SetVertexBufferOffset:atIndex:", "v@:QQ"),
		ENC("setFragmentBufferOffset:atIndex:", "n10SetFragmentBufferOffset:atIndex:", "v@:QQ"),
		ENC("setVertexBytes:length:atIndex:", "n10SetVertexBytes:length:atIndex:", "v@:^vQQ"),
		ENC("setFragmentBytes:length:atIndex:", "n10SetFragmentBytes:length:atIndex:", "v@:^vQQ"),
		ENC("setVertexTexture:atIndex:", "n10SetVertexTexture:atIndex:", "v@:@Q"),
		ENC("setFragmentTexture:atIndex:", "n10SetFragmentTexture:atIndex:", "v@:@Q"),
		ENC("setVertexSamplerState:atIndex:", "n10SetVertexSamplerState:atIndex:", "v@:@Q"),
		ENC("setFragmentSamplerState:atIndex:", "n10SetFragmentSamplerState:atIndex:", "v@:@Q"),
		ENC("setViewport:", "n10SetViewport:", "v@:{?=dddddd}"),
		ENC("setScissorRect:", "n10SetScissorRect:", "v@:{?=QQQQ}"),
		ENC("drawPrimitives:vertexStart:vertexCount:", "n10DrawPrimitives:vertexStart:vertexCount:", "v@:QQQ"),
		ENC("drawPrimitives:vertexStart:vertexCount:instanceCount:", "n10DrawPrimitives:vertexStart:vertexCount:instanceCount:", "v@:QQQQ"),
		ENC("drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:",
		    "n10DrawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:", "v@:QQQQQ"),
		ENC("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:",
		    "n10DrawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:", "v@:QQQ@Q"),
		ENC("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:",
		    "n10DrawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:", "v@:QQQ@QQ"),
		ENC("drawIndexedPrimitives:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:",
		    "n10DrawIndexed:indexCount:indexType:indexBuffer:indexBufferOffset:instanceCount:baseVertex:baseInstance:", "v@:QQQ@QQqQ"),
		ENC("setLabel:", "n10Ignore:", "v@:@"),
		ENC("pushDebugGroup:", "n10Ignore:", "v@:@"),
		ENC("insertDebugSignpost:", "n10Ignore:", "v@:@"),
		ENC("popDebugGroup", "n10Nothing", "v@:"),
#undef ENC
	};
	static const struct { const char *name; void **at; } need[] = {
		{ "n10g_buffer", (void **)&n10_lib.buffer }, { "n10g_texture", (void **)&n10_lib.texture },
		{ "n10g_write", (void **)&n10_lib.write }, { "n10g_read", (void **)&n10_lib.read },
		{ "n10g_sampler", (void **)&n10_lib.sampler }, { "n10g_pipeline", (void **)&n10_lib.pipeline },
		{ "n10g_release", (void **)&n10_lib.release }, { "n10g_pass", (void **)&n10_lib.pass },
		{ "n10g_surface", (void **)&n10_lib.surface }, { "n10g_view", (void **)&n10_lib.view },
		{ "n10g_mipmaps", (void **)&n10_lib.mipmaps }, { "n10g_copy", (void **)&n10_lib.copy },
		{ "n10g_connect", (void **)&n10_lib.connect }, { "n10g_times", (void **)&n10_lib.times },
		{ "n10g_texture3", (void **)&n10_lib.texture3 }, { "n10g_write3", (void **)&n10_lib.write3 },
		{ "n10g_slow", (void **)&n10_lib.slow }, { "n10g_counts", (void **)&n10_lib.counts },
		{ "n10g_kinds", (void **)&n10_lib.kinds },
		{ "n10g_surface_memory", (void **)&n10_lib.surface_memory },
		{ "n10g_front", (void **)&n10_lib.front },
		{ "n10g_begin", (void **)&n10_lib.begin }, { "n10g_end", (void **)&n10_lib.end },
		{ "n10g_end_later", (void **)&n10_lib.end_later }, { "n10g_wait_job", (void **)&n10_lib.wait_job },
		{ "n10g_finish", (void **)&n10_lib.finish },
		{ "n10g_l3", (void **)&n10_lib.l3 },
		{ "n10g_locked", (void **)&n10_lib.locked },
		{ "n10g_drain", (void **)&n10_lib.drain }, { "n10g_wait_buffers", (void **)&n10_lib.wait_buffers }, { "n10g_refusal", (void **)&n10_lib.refusal },
		{ "n10g_stats", (void **)&n10_lib.stats },
	};
	void *lib = dlopen(N10MESA_PATH, RTLD_NOW);

	if (lib == NULL) {
		(n10_bb ? n10_sw_note : n10_note)("N696B lib open failed");            // v696 (gpu-port 124.1)
		return NO;
	}
	for (size_t i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
		*need[i].at = dlsym(lib, need[i].name);
		if (*need[i].at == NULL) {
			char line[64];

			(void)snprintf(line, sizeof(line), "N696B lib missing %s", need[i].name);
			(n10_bb ? n10_sw_note : n10_note)(line);
			return NO;
		}
	}
	// v685 (gpu-port 83.1): the library uses the bundle's connection; before any other call into it
	if (n10_connection() != 0 && n10_lib.connect(n10_connection()) != 0) {
		(n10_bb ? n10_sw_note : n10_note)("N681B connect failed");
		n10_sw_bad(12u);
		return NO;
	}
	void (*set_say)(void (*say)(const char *line)) = (void (*)(void (*)(const char *)))dlsym(lib, "n10g_set_say");
	if (set_say != NULL) {
		set_say(n10_bb ? n10_sw_note : n10_note);
	}
	for (size_t i = 0; i < sizeof(add) / sizeof(add[0]); i++) {
		Class c = objc_getClass(add[i].cls);

		(void)class_replaceMethod(c, sel_registerName(add[i].sel), class_getMethodImplementation(c, sel_registerName(add[i].impl)), add[i].types);
	}
	n10_gallium = YES;
	return YES;
}
@end
