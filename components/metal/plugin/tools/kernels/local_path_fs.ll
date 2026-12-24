; local_path_fs, a fragment function with a local that holds a pointer beside its numbers, as SceneKit's lighting struct
; does (AvatarKit's commonprofile_frag*). Its four results are the four ways the numbers of such a local went wrong
; while they were kept as values of the translation and not as memory:
;
;     struct L { constant float4 *b; float4 v; float w; float4 m; };
;     __attribute__((noinline)) void add_one(thread L &l) { l.v.y += 1; }
;     fragment float4 local_path_fs(float4 pos [[position]], constant float4 *b [[buffer(0)]]) {
;         L l; l.b = b; l.v = 0.25; l.w = 0.125;
;         if (pos.x > 100) l.v = 9;                 // not taken: x stays 0.25
;         add_one(l);                               // y is 1.25: a callee's store reaches the caller
;         for (int i = 0; i < int(pos.x) + 4; i++) l.w *= 2;   // z is 2 (pos.x under 1)
;         memcpy(&l.m, b, 16);                      // w is 1: the bytes are b's
;         return float4(l.v.x, l.v.y, l.w, all(l.m == *l.b) ? 1 : 0);
;     }
;
; air_run local_path_fs.bc prints 0.25 1.25 2 1.
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "local_path_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

%struct.L = type { ptr addrspace(2), <4 x float>, float, <4 x float> }

declare void @llvm.memcpy.p0.p2.i64(ptr, ptr addrspace(2), i64, i1)
declare i32 @air.convert.s.i32.f.f32(float)

define internal void @add_one(ptr %l) noinline {
  %p = getelementptr inbounds %struct.L, ptr %l, i64 0, i32 1
  %v = load <4 x float>, ptr %p, align 16
  %y = extractelement <4 x float> %v, i64 1
  %y1 = fadd float %y, 1.0
  %v1 = insertelement <4 x float> %v, float %y1, i64 1
  store <4 x float> %v1, ptr %p, align 16
  ret void
}

define <{ <4 x float> }> @local_path_fs(<4 x float> %pos, ptr addrspace(2) %b) local_unnamed_addr {
entry:
  %l = alloca %struct.L, align 16
  %pb = getelementptr inbounds %struct.L, ptr %l, i64 0, i32 0
  store ptr addrspace(2) %b, ptr %pb, align 16
  %pv = getelementptr inbounds %struct.L, ptr %l, i64 0, i32 1
  store <4 x float> <float 0.25, float 0.25, float 0.25, float 0.25>, ptr %pv, align 16
  %pw = getelementptr inbounds %struct.L, ptr %l, i64 0, i32 2
  store float 0.125, ptr %pw, align 16
  %x = extractelement <4 x float> %pos, i64 0
  %far = fcmp ogt float %x, 100.0
  br i1 %far, label %then, label %after

then:
  store <4 x float> <float 9.0, float 9.0, float 9.0, float 9.0>, ptr %pv, align 16
  br label %after

after:
  call void @add_one(ptr %l)
  %xi = call i32 @air.convert.s.i32.f.f32(float %x)
  %n = add i32 %xi, 4
  br label %loop

loop:
  %i = phi i32 [ 0, %after ], [ %i1, %loop ]
  %w = load float, ptr %pw, align 16
  %w2 = fmul float %w, 2.0
  store float %w2, ptr %pw, align 16
  %i1 = add i32 %i, 1
  %more = icmp slt i32 %i1, %n
  br i1 %more, label %loop, label %done

done:
  %pm = getelementptr inbounds %struct.L, ptr %l, i64 0, i32 3
  call void @llvm.memcpy.p0.p2.i64(ptr align 16 %pm, ptr addrspace(2) align 16 %b, i64 16, i1 false)
  %m = load <4 x float>, ptr %pm, align 16
  %lb = load ptr addrspace(2), ptr %pb, align 16
  %bv = load <4 x float>, ptr addrspace(2) %lb, align 16
  %m0 = extractelement <4 x float> %m, i64 0
  %b0 = extractelement <4 x float> %bv, i64 0
  %m3 = extractelement <4 x float> %m, i64 3
  %b3 = extractelement <4 x float> %bv, i64 3
  %e0 = fcmp oeq float %m0, %b0
  %e3 = fcmp oeq float %m3, %b3
  %e = and i1 %e0, %e3
  %ef = select i1 %e, float 1.0, float 0.0
  %v = load <4 x float>, ptr %pv, align 16
  %vx = extractelement <4 x float> %v, i64 0
  %vy = extractelement <4 x float> %v, i64 1
  %wz = load float, ptr %pw, align 16
  %r0 = insertelement <4 x float> undef, float %vx, i64 0
  %r1 = insertelement <4 x float> %r0, float %vy, i64 1
  %r2 = insertelement <4 x float> %r1, float %wz, i64 2
  %r3 = insertelement <4 x float> %r2, float %ef, i64 3
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %r3, 0
  ret <{ <4 x float> }> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @local_path_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"b"}
