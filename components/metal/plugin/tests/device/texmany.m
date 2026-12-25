/* 31 textures a stage in a draw, Metal's limit: in the fragment stage, the vertex stage and both; each its own colour, sampled and read,
 * the ones past 15 through samplers of their own */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <math.h>
extern id<MTLDevice> MTLCreateSystemDefaultDevice(void);
int main(void) { @autoreleasepool {
	const char *drv = getenv("DRV"); int failed = 0;
	if (drv && !dlopen(drv, RTLD_NOW)) { printf("driver: %s\n", dlerror()); return 1; }
	NSMutableString *src = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"], *args = [NSMutableString string], *body = [NSMutableString string];
	for (int i = 0; i < 31; i++) { [args appendFormat:@", texture2d<float> t%d [[texture(%d)]]", i, i];
		/* each texture has its own weight, so one in another's place changes the sum; every third is a plain read */
		[body appendFormat:i % 3 == 2 ? @" s += t%d.read(uint2(c * 4)) * %d.0;" : i % 3 ? @" s += t%d.sample(near, c) * %d.0;" : @" s += t%d.sample(lin, c, level(0)) * %d.0;", i, i + 1]; }
	/* (a vertex stage samples at a level) */
	NSString *vbody = [body stringByReplacingOccurrencesOfString:@"sample(near, c)" withString:@"sample(near, c, level(0))"];
	[src appendString:@"struct V { float4 p [[position]]; float4 s [[flat]]; };\nconstant float2 corner[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
	 "vertex V v0(uint v [[vertex_id]]) { V o; o.p = float4(corner[v], 0, 1); o.s = 0; return o; }\n"];
	[src appendFormat:@"vertex V v31(uint v [[vertex_id]], sampler near [[sampler(0)]], sampler lin [[sampler(15)]]%@) { V o; o.p = float4(corner[v], 0, 1); float4 s = 0; float2 c = 0.5;%@ o.s = s; return o; }\n", args, vbody];
	[src appendString:@"fragment float4 f0(V v [[stage_in]]) { return v.s; }\n"];
	[src appendFormat:@"fragment float4 f31(V v [[stage_in]], sampler near [[sampler(0)]], sampler lin [[sampler(15)]]%@) { float4 s = 0; float2 c = v.p.xy / 8;%@ return s + 2 * v.s; }\n", args, body];
	id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
	if (!lib) { printf("library: %.900s\n", e.description.UTF8String); return 1; }
	id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLTexture> tex[31]; double want[4] = { 0 };
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:4 height:4 mipmapped:NO]; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	for (int i = 0; i < 31; i++) { float px[16][4]; for (int k = 0; k < 64; k++) { px[k / 4][k % 4] = (i * 7 + k % 4 * 3) % 32; } tex[i] = [d newTextureWithDescriptor:[td copy]]; [tex[i] replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:px bytesPerRow:64];
		for (int k = 0; k < 4; k++) want[k] += (double)((i * 7 + k * 3) % 32) * (i + 1); }
	MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; id<MTLSamplerState> near = [d newSamplerStateWithDescriptor:sd]; sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; id<MTLSamplerState> lin = [d newSamplerStateWithDescriptor:sd];
	td.width = td.height = 8; id<MTLTexture> target = [d newTextureWithDescriptor:td];
	for (int which = 1; which <= 3; which++) {
		MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = [lib newFunctionWithName:which & 2 ? @"v31" : @"v0"]; pd.fragmentFunction = [lib newFunctionWithName:which & 1 ? @"f31" : @"f0"]; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
		id<MTLRenderPipelineState> rp = [d newRenderPipelineStateWithDescriptor:pd error:&e]; if (!rp) { printf("FAIL %d: %.500s\n", which, e.description.UTF8String); failed++; continue; }
		MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new]; r.colorAttachments[0].texture = target; r.colorAttachments[0].loadAction = MTLLoadActionClear; r.colorAttachments[0].storeAction = MTLStoreActionStore;
		id<MTLCommandBuffer> c = [q commandBuffer]; id<MTLRenderCommandEncoder> x = [c renderCommandEncoderWithDescriptor:r]; [x setRenderPipelineState:rp];
		if (which & 2) { [x setVertexTextures:tex withRange:NSMakeRange(0, 31)]; [x setVertexSamplerState:near atIndex:0]; [x setVertexSamplerState:lin atIndex:15]; }
		if (which & 1) { [x setFragmentTextures:tex withRange:NSMakeRange(0, 31)]; [x setFragmentSamplerState:near atIndex:0]; [x setFragmentSamplerState:lin atIndex:15]; }
		[x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [x endEncoding]; [c commit]; [c waitUntilCompleted];
		float px[64][4]; [target getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0]; int bad = 0; const double times = (which & 1 ? 1 : 0) + (which & 2 ? which & 1 ? 2 : 1 : 0);
		for (int i = 0; i < 256; i++) { double w = want[i % 4] * times; if (fabs(px[i / 4][i % 4] - w) > w * 1e-5 && !bad++) printf("     pixel %d channel %d: %g, wanted %g\n", i / 4, i % 4, px[i / 4][i % 4], w); }
		printf("%s 31 textures in %s\n", bad || c.error ? "FAIL" : "ok  ", which == 1 ? "the fragment stage" : which == 2 ? "the vertex stage" : "both"); failed += bad || c.error; }
	printf("%d failed\n", failed); return failed != 0; } }
