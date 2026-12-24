; pack_fs: the fragment function that takes all 40 of pack_vs (air_to_nir.c, pack_varyings: more
; varyings than the vertex stage's 32 outputs, as iOS 27's "tori" wallpapers have). Hand-written, ours, MIT: only the
; SHAPE of the metadata is Apple's convention.

source_filename = "pack_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.0.0"

define <{ <4 x float> }> @pack_fs(float %a0, float %a1, float %a2, float %a3, float %a4, float %a5, float %a6, float %a7, float %a8, float %a9, float %a10, float %a11, float %a12, float %a13, float %a14, float %a15, float %a16, float %a17, float %a18, float %a19, float %a20, float %a21, float %a22, float %a23, float %a24, float %a25, float %a26, float %a27, float %a28, float %a29, float %a30, float %a31, float %a32, float %a33, float %a34, float %a35, float %a36, float %a37, float %a38, float %a39) local_unnamed_addr {
  %s0 = fadd float %a0, 0.0
  %s1 = fadd float %s0, %a1
  %s2 = fadd float %s1, %a2
  %s3 = fadd float %s2, %a3
  %s4 = fadd float %s3, %a4
  %s5 = fadd float %s4, %a5
  %s6 = fadd float %s5, %a6
  %s7 = fadd float %s6, %a7
  %s8 = fadd float %s7, %a8
  %s9 = fadd float %s8, %a9
  %s10 = fadd float %s9, %a10
  %s11 = fadd float %s10, %a11
  %s12 = fadd float %s11, %a12
  %s13 = fadd float %s12, %a13
  %s14 = fadd float %s13, %a14
  %s15 = fadd float %s14, %a15
  %s16 = fadd float %s15, %a16
  %s17 = fadd float %s16, %a17
  %s18 = fadd float %s17, %a18
  %s19 = fadd float %s18, %a19
  %s20 = fadd float %s19, %a20
  %s21 = fadd float %s20, %a21
  %s22 = fadd float %s21, %a22
  %s23 = fadd float %s22, %a23
  %s24 = fadd float %s23, %a24
  %s25 = fadd float %s24, %a25
  %s26 = fadd float %s25, %a26
  %s27 = fadd float %s26, %a27
  %s28 = fadd float %s27, %a28
  %s29 = fadd float %s28, %a29
  %s30 = fadd float %s29, %a30
  %s31 = fadd float %s30, %a31
  %s32 = fadd float %s31, %a32
  %s33 = fadd float %s32, %a33
  %s34 = fadd float %s33, %a34
  %s35 = fadd float %s34, %a35
  %s36 = fadd float %s35, %a36
  %s37 = fadd float %s36, %a37
  %s38 = fadd float %s37, %a38
  %s39 = fadd float %s38, %a39
  %c = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %s39, i64 0
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %c, 0
  ret <{ <4 x float> }> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @pack_fs, !3, !4}
!3 = !{!5}
!4 = !{!10, !11, !12, !13, !14, !15, !16, !17, !18, !19, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !35, !36, !37, !38, !39, !40, !41, !42, !43, !44, !45, !46, !47, !48, !49}
!5 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!10 = !{i32 0, !"air.fragment_input", !"generated(f0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f0"}
!11 = !{i32 1, !"air.fragment_input", !"generated(f1)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f1"}
!12 = !{i32 2, !"air.fragment_input", !"generated(f2)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f2"}
!13 = !{i32 3, !"air.fragment_input", !"generated(f3)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f3"}
!14 = !{i32 4, !"air.fragment_input", !"generated(f4)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f4"}
!15 = !{i32 5, !"air.fragment_input", !"generated(f5)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f5"}
!16 = !{i32 6, !"air.fragment_input", !"generated(f6)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f6"}
!17 = !{i32 7, !"air.fragment_input", !"generated(f7)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f7"}
!18 = !{i32 8, !"air.fragment_input", !"generated(f8)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f8"}
!19 = !{i32 9, !"air.fragment_input", !"generated(f9)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f9"}
!20 = !{i32 10, !"air.fragment_input", !"generated(f10)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f10"}
!21 = !{i32 11, !"air.fragment_input", !"generated(f11)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f11"}
!22 = !{i32 12, !"air.fragment_input", !"generated(f12)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f12"}
!23 = !{i32 13, !"air.fragment_input", !"generated(f13)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f13"}
!24 = !{i32 14, !"air.fragment_input", !"generated(f14)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f14"}
!25 = !{i32 15, !"air.fragment_input", !"generated(f15)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f15"}
!26 = !{i32 16, !"air.fragment_input", !"generated(f16)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f16"}
!27 = !{i32 17, !"air.fragment_input", !"generated(f17)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f17"}
!28 = !{i32 18, !"air.fragment_input", !"generated(f18)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f18"}
!29 = !{i32 19, !"air.fragment_input", !"generated(f19)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f19"}
!30 = !{i32 20, !"air.fragment_input", !"generated(f20)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f20"}
!31 = !{i32 21, !"air.fragment_input", !"generated(f21)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f21"}
!32 = !{i32 22, !"air.fragment_input", !"generated(f22)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f22"}
!33 = !{i32 23, !"air.fragment_input", !"generated(f23)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f23"}
!34 = !{i32 24, !"air.fragment_input", !"generated(f24)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f24"}
!35 = !{i32 25, !"air.fragment_input", !"generated(f25)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f25"}
!36 = !{i32 26, !"air.fragment_input", !"generated(f26)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f26"}
!37 = !{i32 27, !"air.fragment_input", !"generated(f27)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f27"}
!38 = !{i32 28, !"air.fragment_input", !"generated(f28)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f28"}
!39 = !{i32 29, !"air.fragment_input", !"generated(f29)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f29"}
!40 = !{i32 30, !"air.fragment_input", !"generated(f30)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f30"}
!41 = !{i32 31, !"air.fragment_input", !"generated(f31)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f31"}
!42 = !{i32 32, !"air.fragment_input", !"generated(f32)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f32"}
!43 = !{i32 33, !"air.fragment_input", !"generated(f33)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f33"}
!44 = !{i32 34, !"air.fragment_input", !"generated(f34)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f34"}
!45 = !{i32 35, !"air.fragment_input", !"generated(f35)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f35"}
!46 = !{i32 36, !"air.fragment_input", !"generated(f36)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f36"}
!47 = !{i32 37, !"air.fragment_input", !"generated(f37)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f37"}
!48 = !{i32 38, !"air.fragment_input", !"generated(f38)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f38"}
!49 = !{i32 39, !"air.fragment_input", !"generated(f39)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"f39"}
