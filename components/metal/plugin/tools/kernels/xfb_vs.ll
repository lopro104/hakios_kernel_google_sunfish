; xfb_vs, a vertex function that stores what it computes and returns nothing: what a pipeline with rasterizationEnabled NO
; runs (ANGLE's transform feedback). The LLVM IR a Metal compiler would emit for
;
;     vertex void xfb_vs(uint vid [[vertex_id]], device float4 *out [[buffer(1)]]) { out[vid] = float4(vid); }
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "xfb_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

declare float @air.convert.f.f32.u.i32(i32)

define void @xfb_vs(i32 %vid, ptr addrspace(1) %out) local_unnamed_addr {
  %f = tail call float @air.convert.f.f32.u.i32(i32 %vid)
  %a = insertelement <4 x float> undef, float %f, i32 0
  %v = shufflevector <4 x float> %a, <4 x float> undef, <4 x i32> zeroinitializer
  %i = zext i32 %vid to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %i
  store <4 x float> %v, ptr addrspace(1) %p, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @xfb_vs, !3, !4}
!3 = !{}
!4 = !{!5, !6}
!5 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
