/* texture buffers: texels read by index in every stage, written, fenced and read back, past the descriptor's 15-bit width, from any
 * texel's offset, their width asked, and an index past the end */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <math.h>
extern id<MTLDevice> MTLCreateSystemDefaultDevice(void);
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void readf(texture_buffer<float, access::read> t [[texture(0)]], device float4 *o [[buffer(0)]], constant uint2 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = t.read(k.x + i * k.y); }\n"
"kernel void readu(texture_buffer<uint, access::read> t [[texture(0)]], device uint4 *o [[buffer(0)]], constant uint2 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = t.read(k.x + i * k.y); }\n"
"kernel void readi(texture_buffer<int, access::read> t [[texture(0)]], device int4 *o [[buffer(0)]], constant uint2 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = t.read(k.x + i * k.y); }\n"
"kernel void writef(texture_buffer<float, access::write> t [[texture(0)]], constant uint2 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) { t.write(float4(i, i + 1, i + 2, i + 3) / 256, k.x + i * k.y); }\n"
"kernel void writeu(texture_buffer<uint, access::write> t [[texture(0)]], constant uint2 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) { t.write(uint4(i * 3 + 1), k.x + i * k.y); }\n"
"kernel void both(texture_buffer<uint, access::read_write> t [[texture(0)]], device uint4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
" uint was = t.read(i).x; t.write(uint4(was + 100), i); t.fence(); o[i] = uint4(was, t.read(i).x, 0, 0); }\n"
"kernel void width(texture_buffer<float, access::read> t [[texture(0)]], texture_buffer<uint, access::write> u [[texture(1)]], device uint2 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
" o[i] = uint2(t.get_width(), u.get_width()); u.write(uint4(0), i); }\n"
"struct V { float4 p [[position]]; float4 c [[flat]]; };\n"
"vertex V vs(texture_buffer<float, access::read> pos [[texture(0)]], texture_buffer<uint, access::read> idx [[texture(1)]], uint v [[vertex_id]]) {\n"
" V o; uint k = idx.read(v).x; o.p = float4(pos.read(k).xy, 0, 1); o.c = pos.read(4 + v / 3); return o; }\n"
"fragment float4 fs(V v [[stage_in]], texture_buffer<float, access::read> tint [[texture(0)]]) { return v.c * tint.read(uint(v.p.x)); }\n";
static int failed;
static void check(BOOL ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); failed += !ok; }
int main(void) { @autoreleasepool {
	const char *drv = getenv("DRV");
	if (drv && !dlopen(drv, RTLD_NOW)) { printf("driver: %s\n", dlerror()); return 1; }
	id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil;
	id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
	if (!lib) { printf("library: %.900s\n", e.description.UTF8String); return 1; }
	id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLBuffer> out = [d newBufferWithLength:65536 options:0];
	id (^over)(id<MTLBuffer>, MTLPixelFormat, NSUInteger, NSUInteger, NSUInteger) = ^id(id<MTLBuffer> b, MTLPixelFormat f, NSUInteger n, NSUInteger offset, NSUInteger bpp) {
		MTLTextureDescriptor *t = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:f width:n resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];
		return b ? [b newTextureWithDescriptor:t offset:offset bytesPerRow:(n * bpp + 63) & ~63ul] : [d newTextureWithDescriptor:t]; };
	BOOL (^run)(NSString *, NSArray *, uint32_t, uint32_t, NSUInteger) = ^BOOL(NSString *name, NSArray *ts, uint32_t from, uint32_t step, NSUInteger n) {
		NSError *er = nil; id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&er];
		if (!p) { printf("%s: %.400s\n", name.UTF8String, er.description.UTF8String); return NO; }
		uint32_t k[2] = { from, step }; id<MTLCommandBuffer> c = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [c computeCommandEncoder];
		[x setComputePipelineState:p]; for (NSUInteger i = 0; i < ts.count; i++) [x setTexture:ts[i] atIndex:i];
		[x setBuffer:out offset:0 atIndex:0]; [x setBytes:k length:8 atIndex:1];
		[x dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(MIN(n, 64ul), 1, 1)]; [x endEncoding]; [c commit]; [c waitUntilCompleted];
		if (c.error) printf("%s: %.300s\n", name.UTF8String, c.error.description.UTF8String); return c.error == nil; };
	const NSUInteger N = 100000; id<MTLBuffer> b = [d newBufferWithLength:N * 16 + 4096 options:0]; float *f = b.contents; uint32_t *u = b.contents; const float *of = out.contents; const uint32_t *ou = out.contents;
	BOOL ok;
	/* four floats a texel, across the 32768 the descriptor's width field holds */
	for (NSUInteger i = 0; i < N * 4; i++) f[i] = i;
	id<MTLTexture> t = over(b, MTLPixelFormatRGBA32Float, N, 0, 16);
	printf("     type %lu, width %lu, over the buffer: %d\n", (unsigned long)t.textureType, (unsigned long)t.width, t.buffer == b); check(t.textureType == MTLTextureTypeTextureBuffer && t.width == N && t.buffer == b, "it names its type, width and buffer");
	ok = t && run(@"readf", @[ t ], 0, 1601, 62); for (int i = 0; ok && i < 62 * 4; i++) ok = of[i] == (i / 4 * 1601) * 4 + i % 4; check(ok, "RGBA32Float, 62 texels from 0 to 97661");
	ok = t && run(@"readf", @[ t ], 32760, 1, 16); for (int i = 0; ok && i < 64; i++) ok = of[i] == 32760 * 4 + i; check(ok, "... the 16 around texel 32768");
	memset(out.contents, 0x55, 256); ok = t && run(@"readf", @[ t ], (uint32_t)N, 1, 4); printf("     past the end: %g %g %g %g\n", of[0], of[1], of[2], of[3]); check(ok && of[0] == 0 && of[1] == 0 && of[2] == 0, "... past the end: zeros");
	/* one uint a texel from an offset that is no multiple of 64 bytes */
	for (NSUInteger i = 0; i < 4096; i++) u[i] = (uint32_t)(i * 2654435761u);
	t = over(b, MTLPixelFormatR32Uint, 1000, 84, 4); ok = t && run(@"readu", @[ t ], 3, 7, 100); for (int i = 0; ok && i < 100; i++) ok = ou[4 * i] == u[21 + 3 + 7 * i] && ou[4 * i + 1] == 0 && ou[4 * i + 3] == 1; check(ok, "R32Uint from byte 84 (0 and 1 in the other components)");
	/* small and normalised ones */
	uint8_t *by = b.contents; for (int i = 0; i < 4096; i++) by[i] = i * 37;
	t = over(b, MTLPixelFormatRGBA8Unorm, 500, 64, 4); ok = t && run(@"readf", @[ t ], 0, 1, 500); for (int i = 0; ok && i < 2000; i++) ok = fabsf(of[i] - by[64 + i] / 255.0f) < 1e-5; check(ok, "RGBA8Unorm");
	t = over(b, MTLPixelFormatBGRA8Unorm, 500, 0, 4); ok = t && run(@"readf", @[ t ], 0, 1, 500); for (int i = 0; ok && i < 2000; i++) { int k = i % 4; ok = fabsf(of[i] - by[i - k + (k == 3 ? 3 : 2 - k)] / 255.0f) < 1e-5; } check(ok, "BGRA8Unorm");
	t = over(b, MTLPixelFormatR8Uint, 999, 64, 1); ok = t && run(@"readu", @[ t ], 0, 1, 999); for (int i = 0; ok && i < 999; i++) ok = ou[4 * i] == by[64 + i]; check(ok, "R8Uint");
	t = over(b, MTLPixelFormatRG16Sint, 300, 128, 4); ok = t && run(@"readi", @[ t ], 0, 1, 300); for (int i = 0; ok && i < 300; i++) ok = (int32_t)ou[4 * i] == ((int16_t *)(by + 128))[2 * i] && (int32_t)ou[4 * i + 1] == ((int16_t *)(by + 128))[2 * i + 1]; check(ok, "RG16Sint");
	/* written, and what lies beside left alone */
	memset(b.contents, 0xee, 65536); t = over(b, MTLPixelFormatRGBA32Float, 256, 64, 16); ok = t && run(@"writef", @[ t ], 1, 2, 100); for (int i = 0; ok && i < 256 * 4; i++) { int k = i / 4; ok = k % 2 && k < 200 ? f[16 + i] == (k / 2 + i % 4) / 256.0f : u[16 + i] == 0xeeeeeeee; } check(ok && u[15] == 0xeeeeeeee, "RGBA32Float written, every other texel");
	memset(b.contents, 0xee, 65536); t = over(b, MTLPixelFormatR16Uint, 200, 64, 2); ok = t && run(@"writeu", @[ t ], 0, 1, 200); for (int i = 0; ok && i < 200; i++) ok = ((uint16_t *)b.contents)[32 + i] == i * 3 + 1; check(ok && ((uint16_t *)b.contents)[232] == 0xeeee && u[15] == 0xeeeeeeee, "R16Uint written");
	/* a write past the end goes nowhere */
	memset(b.contents, 0xee, 65536); t = over(b, MTLPixelFormatR32Uint, 10, 0, 4); ok = t && run(@"writeu", @[ t ], 0, 1, 64); for (int i = 0; ok && i < 64; i++) ok = u[i] == (i < 10 ? i * 3 + 1 : 0xeeeeeeee); check(ok, "a write past the end goes nowhere");
	/* read, written, fenced, read again */
	for (int i = 0; i < 256; i++) u[i] = i * 5; t = over(b, MTLPixelFormatR32Uint, 256, 0, 4); ok = t && run(@"both", @[ t ], 0, 0, 256); for (int i = 0; ok && i < 256; i++) ok = ou[4 * i] == i * 5 && ou[4 * i + 1] == i * 5 + 100 && u[i] == i * 5 + 100; check(ok, "read_write with a fence");
	/* the width, and memory of its own: written by one dispatch, read by the next */
	id<MTLTexture> own = over(nil, MTLPixelFormatR32Uint, 70000, 0, 4), w = over(b, MTLPixelFormatRGBA32Float, 77777, 0, 16);
	ok = own && run(@"width", @[ w, own ], 0, 0, 4); printf("     widths %u %u\n", ou[0], ou[1]); check(ok && ou[0] == 77777 && ou[1] == 70000, "get_width of a read and a written one");
	ok = own && run(@"writeu", @[ own ], 60000, 1, 1000) && run(@"readu", @[ own ], 60000, 1, 1000); for (int i = 0; ok && i < 1000; i++) ok = ou[4 * i] == i * 3 + 1; check(ok, "one of its own memory, written then read");
	/* a draw: positions through an index in the vertex stage, a colour a triangle, a tint a column in the fragment stage */
	static const float v[6][4] = { { -1, -1 }, { 1, -1 }, { -1, 1 }, { 1, 1 }, { 1, 0.5, 0.25, 1 }, { 0.25, 1, 0.5, 1 } }; static const uint16_t ix[6] = { 0, 1, 2, 2, 1, 3 };
	memcpy(b.contents, v, sizeof v); memcpy(by + 1024, ix, sizeof ix); for (int i = 0; i < 16; i++) for (int k = 0; k < 4; k++) by[2048 + 4 * i + k] = k == 3 ? 255 : 255 - i * 8;
	MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"]; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
	id<MTLRenderPipelineState> rp = [d newRenderPipelineStateWithDescriptor:pd error:&e]; if (!rp) printf("%.400s\n", e.description.UTF8String);
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO]; td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; id<MTLTexture> target = [d newTextureWithDescriptor:td];
	ok = rp != nil; if (ok) {
		MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new]; r.colorAttachments[0].texture = target; r.colorAttachments[0].loadAction = MTLLoadActionClear; r.colorAttachments[0].storeAction = MTLStoreActionStore;
		id<MTLCommandBuffer> c = [q commandBuffer]; id<MTLRenderCommandEncoder> x = [c renderCommandEncoderWithDescriptor:r]; [x setRenderPipelineState:rp];
		[x setVertexTexture:over(b, MTLPixelFormatRGBA32Float, 6, 0, 16) atIndex:0]; [x setVertexTexture:over(b, MTLPixelFormatR16Uint, 6, 1024, 2) atIndex:1]; [x setFragmentTexture:over(b, MTLPixelFormatRGBA8Unorm, 16, 2048, 4) atIndex:0];
		[x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [x endEncoding]; [c commit]; [c waitUntilCompleted]; ok = c.error == nil;
		uint8_t px[16][16][4]; [target getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0]; int bad = 0;
		for (int y = 0; y < 16; y++) for (int xx = 0; xx < 16; xx++) { int lower = y > xx; if (y == xx) continue; for (int k = 0; k < 3; k++) { float want = v[lower ? 4 : 5][k] * (255 - xx * 8); if (fabsf(px[y][xx][k] - want) > 1.01f && !bad++) printf("     pixel %d,%d: %d %d %d\n", xx, y, px[y][xx][0], px[y][xx][1], px[y][xx][2]); } }
		ok = ok && bad == 0; } check(ok, "a draw reading them in both stages");
	printf("%d failed\n", failed); return failed != 0; } }
