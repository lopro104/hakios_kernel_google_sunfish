/* textures: a table of textures at a computed index, a texture picked by a branch, 10-bit packing, the null texture */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <math.h>
extern id<MTLDevice> MTLCreateSystemDefaultDevice(void);
static NSString *src = @"#include <metal_stdlib>\n#include <metal_pack>\nusing namespace metal;\n"
"kernel void table(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]], texture2d<float> c [[texture(2)]], texture2d<float> d [[texture(3)]], device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
" array<texture2d<float>, 4> t = { a, b, c, d }; float4 v = 0; for (uint k = 0; k < 4; k++) v = v * 10 + t[(i + k) & 3].read(uint2(i & 3, i >> 2)); o[i] = v; }\n"
"kernel void branch(texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]], texture2d<float> c [[texture(2)]], device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
" constexpr sampler s(coord::pixel, filter::nearest); float4 v = 0; for (uint k = 0; k < 3; k++) { texture2d<float> t; switch ((i + k) % 3) { case 0: t = a; break; case 1: t = b; break; default: t = c; }\n"
"  for (uint j = 0; j < 2; j++) v = v * 10 + t.sample(s, float2(j, k) + 0.5); } o[i] = v; }\n"
"kernel void pack(device const float4 *f [[buffer(1)]], device uint2 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = uint2(pack_float_to_unorm10a2(f[i]), pack_half_to_unorm10a2(half4(f[i]))); }\n"
"constant bool has [[function_constant(0)]];\n"
"kernel void null(texture2d<float> a [[texture(0), function_constant(has)]], texture2d<float> b [[texture(1)]], device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
" texture2d<float> t = texture2d<float>(); if (is_null_texture(t)) o[i] = b.read(uint2(i & 3, i >> 2)) + 5 * t.read(uint2(0)); else o[i] = -1; }\n";
int main(void) { @autoreleasepool {
	const char *drv = getenv("DRV");
	if (drv && !dlopen(drv, RTLD_NOW)) { printf("driver: %s\n", dlerror()); return 1; }
	id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; int failed = 0;
	id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
	if (!lib) { printf("library: %.900s\n", e.description.UTF8String); return 1; }
	id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLTexture> t[4]; float px[4][16][4], in[16][4];
	for (int k = 0; k < 4; k++) {
		for (int i = 0; i < 64; i++) px[k][i / 4][i % 4] = (float)((k * 7 + i * 3) % 10);
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:4 height:4 mipmapped:NO];
		t[k] = [d newTextureWithDescriptor:td]; [t[k] replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px[k] bytesPerRow:64];
	}
	for (int i = 0; i < 64; i++) in[i / 4][i % 4] = i < 4 ? i % 2 : i < 8 ? -0.5f + i : (i * 37 % 101) / 100.0f;
	for (NSString *n in @[ @"table", @"branch", @"pack", @"null" ]) {
		MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new]; bool no = false; [cv setConstantValue:&no type:MTLDataTypeBool atIndex:0];
		id<MTLFunction> f = [lib newFunctionWithName:n constantValues:cv error:&e];
		id<MTLComputePipelineState> p = f ? [d newComputePipelineStateWithFunction:f error:&e] : nil;
		if (!p) { printf("%s: no pipeline: %.500s\n", n.UTF8String, e.description.UTF8String); failed++; continue; }
		id<MTLBuffer> o = [d newBufferWithLength:256 options:0], ib = [d newBufferWithBytes:in length:sizeof in options:0]; memset(o.contents, 0xee, 256);
		id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder]; [c setComputePipelineState:p];
		for (int k = [n isEqual:@"null"]; k < 4; k++) [c setTexture:t[k] atIndex:k];
		[c setBuffer:o offset:0 atIndex:0]; [c setBuffer:ib offset:0 atIndex:1];
		[c dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [c endEncoding]; [cb commit]; [cb waitUntilCompleted];
		const float (*r)[4] = o.contents; const uint32_t (*w)[2] = o.contents; int bad = 0;
		for (int i = 0; i < 16; i++) for (int ch = 0; ch < 4; ch++) {
			float v = 0; uint32_t u = 0;
			if ([n isEqual:@"table"]) for (int k = 0; k < 4; k++) v = v * 10 + px[(i + k) & 3][i][ch];
			else if ([n isEqual:@"branch"]) { for (int k = 0; k < 3; k++) for (int j = 0; j < 2; j++) v = v * 10 + px[(i + k) % 3][k * 4 + j][ch]; }
			else if ([n isEqual:@"null"]) v = px[1][i][ch];
			else { if (ch > 1) continue; for (int k = 0; k < 4; k++) { float x = in[i][k]; if (ch) x = (float)(__fp16)x; x = x < 0 ? 0 : x > 1 ? 1 : x; u |= (uint32_t)rintf(x * (k < 3 ? 1023.f : 3.f)) << 10 * k; }
				/* (fast math may keep the full precision of a half: the first word's value is right for the second as well) */
				if (w[i][ch] != u && !(ch && w[i][ch] == w[i][0]) && bad++ < 3) printf("  %d.%d: %08x, not %08x\n", i, ch, w[i][ch], u); continue; }
			/* (the null texture's fourth channel is not looked at: Metal leaves it open) */
			if (r[i][ch] != v && !([n isEqual:@"null"] && ch == 3) && bad++ < 3) printf("  %d.%d: %g, not %g\n", i, ch, r[i][ch], v);
		}
		printf("%s: %s%s\n", n.UTF8String, bad ? "WRONG" : "ok", cb.error ? cb.error.description.UTF8String : ""); failed += bad != 0;
	}
	printf("%d failed\n", failed);
	return failed != 0;
} }
