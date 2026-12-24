/* arrays: one argument that is a run of buffers, quads in a kernel, and a few numbers, on the GPU, every thread checked.
 * A buffers by a fixed number and by one computed; B written to by a number computed; C the first of a quad's active lanes,
 * in groups of 2 x 2; D asinh, acosh, atanh; E half and float versions of them near 0; F 11, 11 and 10 bit floats unpacked */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct Refs { device float4 *a; device float4 *b; uint n; [[gnu::noinline]] Refs(device float4 *x, device float4 *y, uint k) : a(x), b(y), n(k) {} };\n"
"float3 rg11(uint) __asm(\"air.unpack.unorm.rg11b10f.v3f32\");\n"
"kernel void A(device float4 *o [[buffer(0)]], array<device float4 *, 3> bufs [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
" float tmp[4]; int k = 0; for (thread float *p = tmp; p != tmp + 4; p++) *p = i + k++; Refs r(bufs[0], bufs[2], i);\n"
" o[i] = bufs[1][i] + 100 * bufs[i % 3][i] + 10000 * r.b[r.n] + r.a[0] + tmp[i & 3]; }\n"
"kernel void B(device float4 *o [[buffer(0)]], array<device float4 *, 3> bufs [[buffer(1)]], uint i [[thread_position_in_grid]]) { bufs[i % 3][i + 200] = float4(i, 1, 2, 3); o[i] = i; }\n"
"kernel void C(device float4 *o [[buffer(0)]], uint2 p [[thread_position_in_grid]]) { uint i = p.y * 20 + p.x; float s = quad_sum(float(i)); bool f = quad_is_first(), g = false;\n"
" if ((p.x & 1) || (p.y & 2)) g = quad_is_first(); o[i] = float4(s, f, g, 0); }\n"
"kernel void D(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { float x = (int(i) - 100) * 0.37f; o[i] = float4(asinh(x), acosh(1 + i * i * 0.01f), atanh((int(i) - 100) / 101.0f), 0); }\n"
"kernel void E(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { float x = exp2(-float(i) / 4); half h = half(x); o[i] = float4(asinh(-x), atanh(x * 0.5f), asinh(h), atanh(h * 0.5h)); }\n"
"kernel void F(device float4 *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = float4(rg11((i * 9 % 1984) | (i * 7 % 1984) << 11 | (i * 5 % 992) << 22), 0); }\n";
static float small(unsigned v, unsigned mbits) { unsigned m = v & ((1u << mbits) - 1), e = v >> mbits; return e ? ldexpf(1 + ldexpf(m, -(int)mbits), (int)e - 15) : ldexpf(m, -14 - (int)mbits); }
int main(void)
{
	@autoreleasepool {
		setvbuf(stdout, 0, _IONBF, 0); if (getenv("DRV") && !dlopen(getenv("DRV"), RTLD_NOW)) printf("%s\n", dlerror());
		id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
		if (!lib) { printf("no library: %.1500s\n", e.description.UTF8String); return 1; }
		id<MTLCommandQueue> q = [d newCommandQueue]; int failed = 0; const unsigned N = 200;
		for (NSString *n in @[@"A", @"B", @"C", @"D", @"E", @"F"]) {
			const char K = [n characterAtIndex:0]; id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:n] error:&e];
			if (!p) { printf("%c: no pipeline: %.600s\n", K, e.description.UTF8String); failed++; continue; }
			id<MTLBuffer> o = [d newBufferWithLength:N * 16 options:0], in[3]; memset(o.contents, 0xee, N * 16);
			id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
			[ce setComputePipelineState:p]; [ce setBuffer:o offset:0 atIndex:0];
			for (int b = 0; b < 3 && K < 'C'; b++) {
				in[b] = [d newBufferWithLength:2 * N * 16 options:0]; float *f = in[b].contents;
				for (unsigned j = 0; j < 4 * 2 * N; j++) f[j] = j / 4 < N ? (b + 1) * (int)(j / 4 % 50) + j % 4 : -1;
				[ce setBuffer:in[b] offset:0 atIndex:1 + b];
			}
			if (K == 'C') [ce dispatchThreadgroups:MTLSizeMake(10, 5, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
			else [ce dispatchThreadgroups:MTLSizeMake(N / 8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
			[ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
			int bad = 0; const float *f = o.contents; double worst = 0;
			for (unsigned i = 0; i < N; i++) {
				double w[4] = { 0 }, tol = 0; const int m = i % 50, x = i % 20, y = i / 20; const double v = exp2(-(double)i / 4), h = (_Float16)exp2f(-(float)i / 4);
				if (K == 'A') for (int j = 0; j < 4; j++) w[j] = (2 * m + j) + 100.0 * ((i % 3 + 1) * m + j) + 10000.0 * (3 * m + j) + j + i + (i & 3);
				if (K == 'B') for (int j = 0; j < 4; j++) w[j] = i;
				if (K == 'C') { const int b = (y & ~1) * 20 + (x & ~1); w[0] = 4 * b + 42; w[1] = b == (int)i; w[2] = y & 2 ? b == (int)i : (x & 1) && !(y & 1); }
				if (K == 'D') { const float t = ((int)i - 100) * 0.37f; w[0] = asinh(t); w[1] = acosh(1 + (float)(i * i) * 0.01f); w[2] = atanh(((int)i - 100) / 101.0f); tol = 4e-6; }
				if (K == 'E') { w[0] = asinh(-v); w[1] = atanh(v / 2); w[2] = asinh(h); w[3] = atanh(h / 2); tol = 4e-6; }
				if (K == 'F') { w[0] = small(i * 9 % 1984, 6); w[1] = small(i * 7 % 1984, 6); w[2] = small(i * 5 % 992, 5); }
				for (int j = 0; j < 4; j++) {
					const double t = K == 'E' && j > 1 ? 2e-3 : tol, g = f[i * 4 + j], err = fabs(g - w[j]) / (w[j] ? fabs(w[j]) : 1); if (t == tol && err > worst) worst = err;
					if (!(err <= t) && !(K == 'E' && j > 1 && fabs(g - w[j]) < 1.2e-7) && bad++ < 3) printf("%c: thread %u, value %d is %.9g, wanted %.9g\n", K, i, j, g, w[j]);
				}
			}
			for (int b = 0; b < 3 && K == 'B'; b++) for (unsigned i = 0; i < N; i++) for (int j = 0; j < 4; j++) {
				const float g = ((float *)in[b].contents)[(i + N) * 4 + j], w = i % 3 == (unsigned)b ? (float[]){i, 1, 2, 3}[j] : -1; if (g != w && bad++ < 3) printf("B: buffer %d at %u is %g, wanted %g\n", b, i, g, w); }
			printf("%c: %s, status %ld, largest relative error %.2g\n", K, bad ? "WRONG" : "ok", (long)cb.status, worst); failed += bad != 0 || cb.status != 4;
		}
		printf("%d failed\n", failed); return failed;
	}
}
