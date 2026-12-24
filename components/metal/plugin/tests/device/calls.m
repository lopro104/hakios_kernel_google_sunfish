/* calls: functions the compiler was told not to inline, whose result is several values, on the GPU, every element checked.
 * A an array of float4 from a function with a branch; B an array of short; C an array chosen between two calls; D a struct
 * beside them, as it always was; E an argument buffer whose structs hold a texture and a struct of numbers,
 * F one with numbers beside a texture, the last of them at its end */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct R { float a; uint2 b; half c; };\n"
"struct Info { short2 off; ushort2 size, from, valid; }; struct Tex { texture2d<float, access::read> t; Info info; }; struct Set { Tex a, b; };\n"
"struct Flat { float k; float4 v; texture2d<float, access::read> t; uint tail; };\n"
"[[gnu::noinline]] static array<float4, 3> rows(uint i, bool odd) { array<float4, 3> r; if (odd) { for (int k = 0; k < 3; k++) r[k] = float4(i, k, -1, 1); }\n"
" else { r[0] = float4(i * 2); r[1] = float4(0, i, 0, i); r[2] = float4(5, 6, 7, i + 8); } return r; }\n"
"[[gnu::noinline]] static array<short, 4> shorts(uint i) { array<short, 4> r; for (int k = 0; k < 4; k++) r[k] = short(i * (k + 1)) - 300; return r; }\n"
"[[gnu::noinline]] static R mixed(uint i) { R r; r.a = i * 0.5f; r.b = uint2(i + 1, i * i); r.c = half(i) * 0.25h; return r; }\n"
"kernel void A(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { array<float4, 3> r = rows(i, i & 1); o[i] = r[0] + 1000 * r[1] + 7 * r[2]; }\n"
"kernel void B(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { array<short, 4> r = shorts(i); o[i] = float4(r[0], r[1], r[2], r[3]); }\n"
"kernel void C(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { array<float4, 3> r; if (i % 3 == 0) r = rows(i + 50, true); else r = rows(i, false); o[i] = r[i % 3]; }\n"
"kernel void D(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { R r = mixed(i); o[i] = float4(r.a, r.b.x, r.b.y, r.c); }\n"
"kernel void E(device float4 *o [[buffer(0)]], constant Set &s [[buffer(1)]], uint i [[thread_position_in_grid]]) { uint2 p(i % 8, i / 8 % 4);\n"
" o[i] = s.a.t.read(p) + 100 * s.b.t.read(p) + float4(s.a.info.off.x, s.a.info.valid.y, s.b.info.size.x, s.b.info.from.y); }\n"
"kernel void F(device float4 *o [[buffer(0)]], constant Flat &s [[buffer(1)]], uint i [[thread_position_in_grid]]) { o[i] = s.k * s.v + s.t.read(uint2(i % 8, i / 8 % 4)) + s.tail; }\n";
static void rows(float r[3][4], unsigned i, int odd)
{
	for (int k = 0; k < 3; k++) for (int j = 0; j < 4; j++)
		r[k][j] = odd ? (float[]){i, k, -1, 1}[j] : k == 0 ? i * 2 : k == 1 ? (j & 1 ? i : 0) : j < 3 ? 5 + j : i + 8;
}
int main(void)
{
	@autoreleasepool {
		setvbuf(stdout, 0, _IONBF, 0); if (getenv("DRV") && !dlopen(getenv("DRV"), RTLD_NOW)) printf("%s\n", dlerror());   /* (another driver than the system's, for this program alone) */
		id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
		if (!lib) { printf("no library: %.1500s\n", e.description.UTF8String); return 1; }
		id<MTLCommandQueue> q = [d newCommandQueue]; int failed = 0; const unsigned N = 200;
		for (NSString *n in @[@"A", @"B", @"C", @"D", @"E", @"F"]) {
			id<MTLFunction> fn = [lib newFunctionWithName:n]; id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:fn error:&e];
			if (!p) { printf("%s: no pipeline: %.600s\n", n.UTF8String, e.description.UTF8String); failed++; continue; }
			id<MTLBuffer> o = [d newBufferWithLength:N * 16 options:0]; memset(o.contents, 0xee, N * 16);
			id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
			[ce setComputePipelineState:p]; [ce setBuffer:o offset:0 atIndex:0];
			if ([n isEqual:@"E"] || [n isEqual:@"F"]) {
				const BOOL flat = [n isEqual:@"F"]; id<MTLArgumentEncoder> ae = [fn newArgumentEncoderWithBufferIndex:1];
				if (ae.encodedLength != 48) { printf("%s: an encoder of %lu bytes, wanted 48\n", n.UTF8String, (unsigned long)ae.encodedLength); failed++; }
				id<MTLBuffer> set = [d newBufferWithLength:ae.encodedLength options:0]; [ae setArgumentBuffer:set offset:0];
				MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:8 height:4 mipmapped:NO];
				for (int k = 0; k < (flat ? 1 : 2); k++) {   /* (a struct's fields are numbered on: texture 0, off 1 ... valid 4, then the next struct's from 5) */
					id<MTLTexture> t = [d newTextureWithDescriptor:td]; float px[4 * 8][4];
					for (int j = 0; j < 32 * 4; j++) px[j / 4][j % 4] = (k + 1) * (j / 4) + j % 4;
					[t replaceRegion:MTLRegionMake2D(0, 0, 8, 4) mipmapLevel:0 withBytes:px bytesPerRow:128]; [ae setTexture:t atIndex:flat ? 2 : k * 5]; [ce useResource:t usage:MTLResourceUsageRead];
					for (int j = 0; j < 4 && !flat; j++) { short *v = [ae constantDataAtIndex:k * 5 + 1 + j]; if (!v) { printf("E: no place for number %d\n", j); return 1; } v[0] = k * 100 + j * 10 - 3; v[1] = k * 100 + j * 10 + 4; }
				}
				if (flat) {
					float *k = [ae constantDataAtIndex:0], *v = [ae constantDataAtIndex:1]; unsigned *tail = [ae constantDataAtIndex:3];
					if (!k || !v || !tail) { printf("F: no place for its numbers\n"); return 1; }
					*k = 3; for (int j = 0; j < 4; j++) v[j] = j + 0.5f; *tail = 77;
				}
				[ce setBuffer:set offset:0 atIndex:1];
			}
			[ce dispatchThreadgroups:MTLSizeMake(N / 8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
			[ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
			int bad = 0; const float *f = o.contents;
			for (unsigned i = 0; i < N; i++) {
				float r[3][4], w[4];
				for (int j = 0; j < 4; j++) switch ([n characterAtIndex:0]) {
				case 'A': rows(r, i, i & 1); w[j] = r[0][j] + 1000 * r[1][j] + 7 * r[2][j]; break;
				case 'B': w[j] = (short)(i * (j + 1)) - 300; break;
				case 'C': rows(r, i % 3 ? i : i + 50, i % 3 == 0); w[j] = r[i % 3][j]; break;
				case 'E': { int px = i % 32; w[j] = px + j + 100 * (2 * px + j) + (float[]){-3, 34, 107, 124}[j]; break; }
				case 'F': w[j] = 3 * (j + 0.5f) + i % 32 + j + 77; break;
				default: w[j] = (float[]){i * 0.5f, i + 1, i * i, i * 0.25f}[j]; break;
				}
				for (int j = 0; j < 4; j++) if (f[i * 4 + j] != w[j] && bad++ < 3) printf("%s: thread %u, value %d is %g, wanted %g\n", n.UTF8String, i, j, f[i * 4 + j], w[j]);
			}
			printf("%s: %s, status %ld\n", n.UTF8String, bad ? "WRONG" : "ok", (long)cb.status); failed += bad != 0 || cb.status != 4;
		}
		printf("%d failed\n", failed); return failed;
	}
}
