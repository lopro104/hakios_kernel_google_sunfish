; ycbcr_vs: one triangle over the whole target, for ycbcr_fs (hakios_metal_cb_convert_ycbcr).
; Vertices 0, 1, 2 at (-1, -1), (3, -1), (-1, 3); no buffer, no varying.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; the metadata's shape is tri_flat_vs.ll's.

source_filename = "ycbcr_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @ycbcr_vs(i32 %vid) local_unnamed_addr {
  %c1 = icmp eq i32 %vid, 1
  %p1 = select i1 %c1, <4 x float> <float 3.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float -1.000000e+00, float 3.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %c0 = icmp eq i32 %vid, 0
  %p0 = select i1 %c0, <4 x float> <float -1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p1
  ret <4 x float> %p0
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @ycbcr_vs, !3, !5}
!3 = !{!4}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
