/* grid: dispatchThreads: with grids their threadgroups do not divide. Every thread writes down what it was told of itself
 * and is checked against the same worked out here; a counter a group and a sum over each group say that the groups at the
 * edges hold together (threadgroup memory, a barrier) */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
extern id<MTLDevice> MTLCreateSystemDefaultDevice(void);
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct T { uint3 pos, group, inside, size, groups, grid; uint index, sum; };\n"
"kernel void told(device T *o [[buffer(0)]], device atomic_uint *runs [[buffer(1)]], threadgroup atomic_uint *s [[threadgroup(0)]], uint3 pos [[thread_position_in_grid]], uint3 group [[threadgroup_position_in_grid]],\n"
" uint3 inside [[thread_position_in_threadgroup]], uint3 size [[threads_per_threadgroup]], uint3 groups [[threadgroups_per_grid]], uint3 grid [[threads_per_grid]], uint index [[thread_index_in_threadgroup]]) {\n"
" if (index == 0) atomic_store_explicit(s, 0, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup);\n"
" atomic_fetch_add_explicit(s, pos.x + 100 * pos.y + 10000 * pos.z, memory_order_relaxed); threadgroup_barrier(mem_flags::mem_threadgroup);\n"
" uint at = pos.x + grid.x * (pos.y + grid.y * pos.z); atomic_fetch_add_explicit(&runs[min(at, 65535u)], 1, memory_order_relaxed); if (at < 65536) o[at] = T{ pos, group, inside, size, groups, grid, index, atomic_load_explicit(s, memory_order_relaxed) }; }\n"
"kernel void image(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) { t.write(float4(p.x, p.y, 1, 2), p); }\n";
struct T { uint32_t pos[4], group[4], inside[4], size[4], groups[4], grid[4], index, sum, pad[2]; };
int main(void) { @autoreleasepool {
	if (getenv("DRV") && !dlopen(getenv("DRV"), RTLD_NOW)) { printf("driver: %s\n", dlerror()); return 1; }
	id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; int failed = 0;
	id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e]; if (!lib) { printf("%s\n", e.description.UTF8String); return 1; }
	id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"told"] error:&e], im = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"image"] error:&e];
	if (!p || !im) { printf("%s\n", e.description.UTF8String); return 1; }
	id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLBuffer> o = [d newBufferWithLength:65536 * sizeof(struct T) options:0], runs = [d newBufferWithLength:65536 * 4 options:0];
	printf("supportsNonUniformThreadgroupSize %d, supportsFamily Apple4 %d\n", [(id)d respondsToSelector:NSSelectorFromString(@"supportsNonUniformThreadgroupSize")] ? [[(id)d valueForKey:@"supportsNonUniformThreadgroupSize"] intValue] : -1, [d supportsFamily:MTLGPUFamilyApple4]);
	static const int c[][6] = { { 64, 64, 1, 8, 8, 1 }, { 65, 64, 1, 8, 8, 1 }, { 61, 47, 1, 16, 16, 1 }, { 3, 5, 1, 32, 32, 1 }, { 100, 1, 1, 32, 1, 1 }, { 7, 1, 1, 64, 1, 1 }, { 13, 11, 5, 4, 4, 4 }, { 33, 9, 3, 32, 8, 2 }, { 1, 1, 1, 8, 8, 1 }, { 255, 3, 1, 128, 2, 1 }, { 40, 30, 2, 7, 5, 3 } };
	for (unsigned k = 0; k < sizeof c / sizeof *c; k++) {
		const int *g = c[k], *s = c[k] + 3; const unsigned n = g[0] * g[1] * g[2]; memset(o.contents, 0xee, o.length); memset(runs.contents, 0, runs.length);
		id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder]; [x setComputePipelineState:p]; [x setBuffer:o offset:0 atIndex:0]; [x setBuffer:runs offset:0 atIndex:1]; [x setThreadgroupMemoryLength:16 atIndex:0];
		[x dispatchThreads:MTLSizeMake(g[0], g[1], g[2]) threadsPerThreadgroup:MTLSizeMake(s[0], s[1], s[2])]; [x endEncoding]; [cb commit]; [cb waitUntilCompleted];
		const struct T *t = o.contents; const uint32_t *r = runs.contents; int bad = 0; const char *what = "";
		for (unsigned i = 0; i < 65536; i++) if (r[i] != (i < n)) bad++, what = "runs";
		for (unsigned i = 0; i < n; i++) {
			const uint32_t at[3] = { i % g[0], i / g[0] % g[1], i / g[0] / g[1] }; uint32_t in[3], sz[3], sum = 0;
			for (int a = 0; a < 3; a++) { const uint32_t gr = at[a] / s[a]; in[a] = at[a] % s[a]; sz[a] = MIN((uint32_t)s[a], g[a] - gr * s[a]);
				if (t[i].pos[a] != at[a]) bad++, what = "pos"; if (t[i].group[a] != gr) bad++, what = "group"; if (t[i].inside[a] != in[a]) bad++, what = "inside"; if (t[i].size[a] != sz[a]) bad++, what = "size";
				if (t[i].groups[a] != (uint32_t)((g[a] + s[a] - 1) / s[a])) bad++, what = "groups"; if (t[i].grid[a] != (uint32_t)g[a]) bad++, what = "grid"; }
			if (t[i].index != in[0] + sz[0] * (in[1] + sz[1] * in[2])) bad++, what = "index";
			for (uint32_t z = 0; z < sz[2]; z++) for (uint32_t y = 0; y < sz[1]; y++) for (uint32_t w = 0; w < sz[0]; w++) sum += at[0] - in[0] + w + 100 * (at[1] - in[1] + y) + 10000 * (at[2] - in[2] + z);
			if (t[i].sum != sum) bad++, what = "sum";
		}
		printf("%dx%dx%d in %dx%dx%d: %s %s (%d)%s\n", g[0], g[1], g[2], s[0], s[1], s[2], bad ? "WRONG" : "ok", what, bad, cb.error ? cb.error.description.UTF8String : ""); failed += bad != 0 || cb.error != nil;
	}
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:1012 height:759 mipmapped:NO]; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; id<MTLTexture> t = [d newTextureWithDescriptor:td];
	float *v = calloc(1012 * 759, 16); [t replaceRegion:MTLRegionMake2D(0, 0, 1012, 759) mipmapLevel:0 withBytes:v bytesPerRow:1012 * 16];
	id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder]; [x setComputePipelineState:im]; [x setTexture:t atIndex:0]; [x dispatchThreads:MTLSizeMake(1012, 759, 1) threadsPerThreadgroup:MTLSizeMake(32, 32, 1)]; [x endEncoding]; [cb commit]; [cb waitUntilCompleted];
	int bad = 0; [t getBytes:v bytesPerRow:1012 * 16 fromRegion:MTLRegionMake2D(0, 0, 1012, 759) mipmapLevel:0]; for (int i = 0; i < 1012 * 759; i++) bad += v[4 * i] != i % 1012 || v[4 * i + 1] != i / 1012 || v[4 * i + 3] != 2;
	printf("a 1012x759 image in 32x32: %s (%d), %.2f ms\n", bad ? "WRONG" : "ok", bad, (cb.GPUEndTime - cb.GPUStartTime) * 1e3); failed += bad != 0;
	printf("%d failed\n", failed); return failed != 0;
} }
