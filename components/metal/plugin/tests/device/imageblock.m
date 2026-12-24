/* imageblock: kernels with an explicit imageblock on the GPU, every pixel checked.  A the block written out whole; B two
 * members, the neighbour's data read after a barrier, a part of the block written at an offset; C a threadgroup
 * argument beside it; D setImageblockWidth:height: larger than the group; E width/height as the kernel sees them */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct P { half4 a; float b; ushort2 c; };\nstruct Q { float4 v; }; struct S { short4 v; };\n"
"kernel void A(imageblock<Q, imageblock_layout_explicit> ib, texture2d<float, access::write> t [[texture(0)]], ushort2 l [[thread_position_in_threadgroup]], uint2 g [[thread_position_in_grid]], uint2 tg [[threadgroup_position_in_grid]], ushort2 sz [[threads_per_threadgroup]]) {\n"
" ib.data(l)->v = float4(g.x, g.y, 7, 1); threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);\n"
" if (l.x == 0 && l.y == 0) t.write(ib.slice(ib.data(ushort2(0))->v), ushort2(tg * uint2(sz))); }\n"
"kernel void B(imageblock<P, imageblock_layout_explicit> ib, texture2d<float, access::write> t [[texture(0)]], texture2d<half, access::write> u [[texture(1)]], ushort2 l [[thread_position_in_threadgroup]], uint2 g [[thread_position_in_grid]], uint2 tg [[threadgroup_position_in_grid]], ushort2 sz [[threads_per_threadgroup]]) {\n"
" threadgroup_imageblock P *d = ib.data(l); d->b = float(g.x + 1000 * g.y); d->c = ushort2(g); threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);\n"
" ushort2 n = ushort2((l.x + 1) % sz.x, l.y); ib.data(l)->a = half4(ib.data(n)->c.x, ib.data(n)->c.y, 0.5h, 1); threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);\n"
" if (l.x == 0 && l.y == 0) { t.write(ib.slice(ib.data(ushort2(0))->b), ushort2(tg * uint2(sz))); u.write(ib.slice(ib.data(ushort2(0))->a, ushort2(3, 2)), ushort2(tg * uint2(sz)) + ushort2(1, 2)); } }\n"
"kernel void C(imageblock<Q, imageblock_layout_explicit> ib, threadgroup float *m [[threadgroup(0)]], threadgroup uint *k [[threadgroup(1)]], texture2d<float, access::write> t [[texture(0)]], ushort2 l [[thread_position_in_threadgroup]], uint2 g [[thread_position_in_grid]], uint2 tg [[threadgroup_position_in_grid]], ushort2 sz [[threads_per_threadgroup]]) {\n"
" uint i = l.x + l.y * sz.x; m[i] = g.x * 3; k[i] = g.y * 5; ib.data(l)->v = float4(-1); threadgroup_barrier(mem_flags::mem_threadgroup | mem_flags::mem_threadgroup_imageblock);\n"
" uint o = sz.x * sz.y - 1 - i; ib.data(l)->v = float4(m[o], k[o], m[i], k[i]); threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);\n"
" if (i == 0) t.write(ib.slice(ib.data(ushort2(0))->v), ushort2(tg * uint2(sz))); }\n"
"kernel void E(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]], ushort l [[thread_index_in_simdgroup]]) { uint a = i, f = i + 1000;\n"
" o[i * 4] = simd_shuffle_and_fill_down(a, f, 3, 32); o[i * 4 + 1] = simd_shuffle_and_fill_up(a, f, 3, 32); o[i * 4 + 2] = simd_shuffle_and_fill_down(a, f, 1, 4); o[i * 4 + 3] = simd_shuffle_and_fill_up(a, f, 1, 4); }\n"
"kernel void F(imageblock<S, imageblock_layout_explicit> ib, texture2d_array<short, access::write> t [[texture(0)]], ushort2 l [[thread_position_in_threadgroup]], uint2 g [[thread_position_in_grid]], uint2 tg [[threadgroup_position_in_grid]]) {\n"
" ib.data(l)->v = short4(-short(g.x), g.y, -7, 9); threadgroup_barrier(mem_flags::mem_threadgroup_imageblock); if (l.x == 0 && l.y == 0) t.write(ib.slice(ib.data(ushort2(0))->v), ushort2(tg * 8), 2); }\n"
"kernel void D(imageblock<Q, imageblock_layout_explicit> ib, texture2d<float, access::write> t [[texture(0)]], ushort2 l [[thread_position_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]]) {\n"
" for (ushort y = 0; y < 2; y++) for (ushort x = 0; x < 2; x++) ib.data(l * 2 + ushort2(x, y))->v = float4(l.x * 2 + x, l.y * 2 + y, ib.get_width(), ib.get_height());\n"
" threadgroup_barrier(mem_flags::mem_threadgroup_imageblock); if (l.x == 0 && l.y == 0) t.write(ib.slice(ib.data(ushort2(0))->v), ushort2(tg * 16)); }\n";
int main(void)
{
	@autoreleasepool {
		setvbuf(stdout, 0, _IONBF, 0); if (getenv("DRV") && !dlopen(getenv("DRV"), RTLD_NOW)) printf("%s\n", dlerror());   /* (another driver than the system's, for this program alone) */
		id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
		if (!lib) { printf("no library: %.1500s\n", e.description.UTF8String); return 1; }
		id<MTLCommandQueue> q = [d newCommandQueue]; int failed = 0; const int W = 64, H = 48;
		for (NSString *n in @[@"A", @"B", @"C", @"D"]) for (int gs = 8; gs <= 16; gs *= 2) {
			if ([n isEqual:@"D"] && gs == 16) continue;
			id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:n] error:&e];
			if (!p) { printf("%s: no pipeline: %.600s\n", n.UTF8String, e.description.UTF8String); failed++; break; }
			MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:[n isEqual:@"B"] ? MTLPixelFormatR32Float : MTLPixelFormatRGBA32Float width:W height:H mipmapped:NO];
			td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared; id<MTLTexture> t = [d newTextureWithDescriptor:td];
			td.pixelFormat = MTLPixelFormatRGBA16Float; id<MTLTexture> u = [d newTextureWithDescriptor:td];
			static float z[64 * 48 * 4], got[64 * 48 * 4]; static __fp16 hz[64 * 48 * 4], h[64 * 48 * 4]; const int ch = [n isEqual:@"B"] ? 1 : 4;
			for (int i = 0; i < W * H * 4; i++) z[i] = -5, hz[i] = -5;
			[t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:z bytesPerRow:W * ch * 4]; [u replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:hz bytesPerRow:W * 8];
			id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder]; [c setComputePipelineState:p]; [c setTexture:t atIndex:0]; [c setTexture:u atIndex:1];
			if ([n isEqual:@"C"]) { [c setThreadgroupMemoryLength:gs * gs * 4 atIndex:0]; [c setThreadgroupMemoryLength:gs * gs * 4 atIndex:1]; }
			const int S = [n isEqual:@"D"] ? 16 : gs; if (S != gs) [c setImageblockWidth:16 height:16];
			[c dispatchThreadgroups:MTLSizeMake(W / S, H / S, 1) threadsPerThreadgroup:MTLSizeMake(gs, gs, 1)]; [c endEncoding]; [cb commit]; [cb waitUntilCompleted];
			if (cb.status != MTLCommandBufferStatusCompleted) { printf("%s %d: %.400s\n", n.UTF8String, gs, cb.error.description.UTF8String); failed++; continue; }
			[t getBytes:got bytesPerRow:W * ch * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0]; [u getBytes:h bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
			int bad = 0;
			for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
				float w[4] = { 0 }, *g = got + (y * W + x) * ch; int lx = x % S, ly = y % S, bx = x - lx, by = y - ly, ok = 1;
				switch ([n characterAtIndex:0]) { case 'A': w[0] = x; w[1] = y; w[2] = 7; w[3] = 1; break; case 'B': w[0] = x + 1000 * y; break;
				case 'C': w[0] = (bx + S - 1 - lx) * 3; w[1] = (by + S - 1 - ly) * 5; w[2] = x * 3; w[3] = y * 5; break; case 'D': w[0] = lx; w[1] = ly; w[2] = w[3] = 16; break; }
				for (int k = 0; k < ch; k++) ok &= g[k] == w[k];
				if (ch == 1) { __fp16 *v = h + (y * W + x) * 4; int in = lx >= 1 && lx < 4 && ly >= 2 && ly < 4; ok &= in ? v[0] == bx + lx && v[1] == y - 2 && v[2] == .5f && v[3] == 1 : v[0] == -5; }
				if (!ok && bad++ < 3) printf("  %s %d at %d,%d: %g %g %g %g, wanted %g %g %g %g; %g %g\n", n.UTF8String, gs, x, y, g[0], g[1 % ch], g[2 % ch], g[3 % ch], w[0], w[1], w[2], w[3], (float)h[(y * W + x) * 4], (float)h[(y * W + x) * 4 + 1]);
			}
			printf("%s, groups of %d x %d: %s (%d of %d pixels wrong); at most %lu threads, block %lu bytes\n", n.UTF8String, gs, gs, bad ? "WRONG" : "ok", bad, W * H, (unsigned long)p.maxTotalThreadsPerThreadgroup, (unsigned long)[p imageblockMemoryLengthForDimensions:MTLSizeMake(gs, gs, 1)]);
			failed += bad != 0;
		}
		id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"E"] error:&e];
		if (!p) { printf("E: no pipeline: %.600s\n", e.description.UTF8String); failed++; }
		else {
			id<MTLBuffer> o = [d newBufferWithLength:256 * 16 options:0]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
			[c setComputePipelineState:p]; [c setBuffer:o offset:0 atIndex:0]; [c dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)]; [c endEncoding]; [cb commit]; [cb waitUntilCompleted];
			unsigned *v = o.contents; int bad = 0;
			for (int i = 0; i < 256; i++) for (int k = 0; k < 4; k++) {
				int m = k < 2 ? 32 : 4, dl = k < 2 ? 3 : 1, at = i % m, b = i - at, s = k & 1 ? at - dl : at + dl; unsigned w = s < 0 ? b + s + m + 1000 : s >= m ? b + s - m + 1000 : b + s;
				if (v[i * 4 + k] != w && bad++ < 4) printf("  E lane %d case %d: %u, wanted %u\n", i, k, v[i * 4 + k], w);
			}
			printf("E, shuffle and fill: %s (%d of 1024)\n", bad ? "WRONG" : "ok", bad); failed += bad != 0;
		}
		p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"F"] error:&e];
		if (!p) { printf("F: no pipeline: %.600s\n", e.description.UTF8String); failed++; }
		else {
			MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Sint width:32 height:32 mipmapped:NO]; td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
			td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead; id<MTLTexture> t = [d newTextureWithDescriptor:td]; static short v[32 * 32 * 4]; int bad = 0;
			for (int k = 0; k < 4; k++) [t replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:k withBytes:v bytesPerRow:256 bytesPerImage:8192];
			id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder]; [c setComputePipelineState:p]; [c setTexture:t atIndex:0];
			[c dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [c endEncoding]; [cb commit]; [cb waitUntilCompleted];
			for (int k = 0; k < 4; k++) { [t getBytes:v bytesPerRow:256 bytesPerImage:8192 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:k];
				for (int i = 0; i < 1024; i++) { short *g = v + i * 4; bad += k == 2 ? !(g[0] == -(i % 32) && g[1] == i / 32 && g[2] == -7 && g[3] == 9) : (g[0] | g[1] | g[2] | g[3]) != 0; } }
			printf("F, signed pixels into layer 2 of 4: %s (%d)%s\n", bad ? "WRONG" : "ok", bad, cb.error ? cb.error.description.UTF8String : ""); failed += bad != 0;
		}
		printf("%d failed\n", failed); return failed != 0;
	}
}
