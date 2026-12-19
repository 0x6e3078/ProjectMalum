; Programmable blending: the fragment function reads its own colour
; attachment ([[color(0)]] as an input) and writes a blend of it, as
; Core Animation's shaders do on targets without fixed-function blending.
target triple = "air64_v29-apple-macosx27.2.0"

define <4 x float> @fetch_vertex(<4 x float> %p) {
  ret <4 x float> %p
}

define <4 x float> @fetch_fragment(<4 x float> %dst) {
  %half = fmul <4 x float> %dst, <float 0.5, float 0.5, float 0.5, float 0.5>
  %out = fadd <4 x float> %half, <float 0.25, float 0.125, float 0.0625, float 0.5>
  ret <4 x float> %out
}

define <4 x float> @plain_fragment() {
  ret <4 x float> <float 0.25, float 0.5, float 0.75, float 0.5>
}

!air.vertex = !{!0}
!0 = !{ptr @fetch_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
!air.fragment = !{!5, !9}
!5 = !{ptr @fetch_fragment, !6, !8}
!6 = !{!7}
!7 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!8 = !{!10}
!10 = !{i32 0, !"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!9 = !{ptr @plain_fragment, !6, !11}
!11 = !{}
