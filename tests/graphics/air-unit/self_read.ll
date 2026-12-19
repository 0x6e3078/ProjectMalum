; Destination reads without framebuffer fetch: the fragment function reads
; the pass's own colour attachment, bound as texture 0, at its pixel, as
; Core Animation's shaders do in the iOS Simulator (fixed_frag_lph_cpf with
; fc_framebuffer_fetch off reads attachment_0 this way).
target triple = "air64_v29-apple-macosx27.2.0"

declare ptr addrspace(2) @air.get_read_sampler()
declare { <4 x half>, i8 } @air.read_texture_2d.v4f16(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare { <4 x half>, i8 } @air.read_texture_2d.i16.v4f16(ptr addrspace(1), ptr addrspace(2), <2 x i16>, <2 x i32>, i16, i32)
declare { <4 x float>, i8 } @air.read_texture_2d.i16.v4f32(ptr addrspace(1), <2 x i16>, i16, i32, i32)

define <4 x float> @self_vertex(<4 x float> %p) {
  ret <4 x float> %p
}

define <4 x float> @self_fragment(<4 x float> %pos, ptr addrspace(1) %dst) {
  %x = extractelement <4 x float> %pos, i32 0
  %y = extractelement <4 x float> %pos, i32 1
  %xi = fptoui float %x to i32
  %yi = fptoui float %y to i32
  %c0 = insertelement <2 x i32> undef, i32 %xi, i32 0
  %c = insertelement <2 x i32> %c0, i32 %yi, i32 1
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x half>, i8 } @air.read_texture_2d.v4f16(ptr addrspace(1) %dst, ptr addrspace(2) %s, <2 x i32> %c, <2 x i32> zeroinitializer, i32 0, i32 0)
  %h = extractvalue { <4 x half>, i8 } %r, 0
  %f = fpext <4 x half> %h to <4 x float>
  %half = fmul <4 x float> %f, <float 0.5, float 0.5, float 0.5, float 0.5>
  %out = fadd <4 x float> %half, <float 0.25, float 0.125, float 0.0625, float 0.5>
  ret <4 x float> %out
}

; The same read with ushort coordinates and level (read(ushort2(position.xy))):
; f2u16 of the position, widened with u2u32, level u2u32 of an i16 zero.
define <4 x float> @ushort_fragment(<4 x float> %pos, ptr addrspace(1) %dst) {
  %x = extractelement <4 x float> %pos, i32 0
  %y = extractelement <4 x float> %pos, i32 1
  %xi = fptoui float %x to i16
  %yi = fptoui float %y to i16
  %c0 = insertelement <2 x i16> undef, i16 %xi, i32 0
  %c = insertelement <2 x i16> %c0, i16 %yi, i32 1
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x half>, i8 } @air.read_texture_2d.i16.v4f16(ptr addrspace(1) %dst, ptr addrspace(2) %s, <2 x i16> %c, <2 x i32> zeroinitializer, i16 0, i32 0)
  %h = extractvalue { <4 x half>, i8 } %r, 0
  %f = fpext <4 x half> %h to <4 x float>
  %half = fmul <4 x float> %f, <float 0.5, float 0.5, float 0.5, float 0.5>
  %out = fadd <4 x float> %half, <float 0.25, float 0.125, float 0.0625, float 0.5>
  ret <4 x float> %out
}

; The same read without a read sampler, as the iOS Simulator's frameworks
; call it: texture, coordinate, level of the coordinate's type, then two i32s.
define <4 x float> @nosampler_fragment(<4 x float> %pos, ptr addrspace(1) %dst) {
  %x = extractelement <4 x float> %pos, i32 0
  %y = extractelement <4 x float> %pos, i32 1
  %xi = fptoui float %x to i16
  %yi = fptoui float %y to i16
  %c0 = insertelement <2 x i16> undef, i16 %xi, i32 0
  %c = insertelement <2 x i16> %c0, i16 %yi, i32 1
  %r = call { <4 x float>, i8 } @air.read_texture_2d.i16.v4f32(ptr addrspace(1) %dst, <2 x i16> %c, i16 0, i32 0, i32 0)
  %f = extractvalue { <4 x float>, i8 } %r, 0
  %half = fmul <4 x float> %f, <float 0.5, float 0.5, float 0.5, float 0.5>
  %out = fadd <4 x float> %half, <float 0.25, float 0.125, float 0.0625, float 0.5>
  ret <4 x float> %out
}

; The same read one pixel to the right: not the fragment's own pixel.
define <4 x float> @neighbour_fragment(<4 x float> %pos, ptr addrspace(1) %dst) {
  %x = extractelement <4 x float> %pos, i32 0
  %y = extractelement <4 x float> %pos, i32 1
  %xi = fptoui float %x to i32
  %yi = fptoui float %y to i32
  %x1 = add i32 %xi, 1
  %c0 = insertelement <2 x i32> undef, i32 %x1, i32 0
  %c = insertelement <2 x i32> %c0, i32 %yi, i32 1
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r = call { <4 x half>, i8 } @air.read_texture_2d.v4f16(ptr addrspace(1) %dst, ptr addrspace(2) %s, <2 x i32> %c, <2 x i32> zeroinitializer, i32 0, i32 0)
  %h = extractvalue { <4 x half>, i8 } %r, 0
  %f = fpext <4 x half> %h to <4 x float>
  ret <4 x float> %f
}

!air.vertex = !{!0}
!0 = !{ptr @self_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
!air.fragment = !{!5, !11, !12, !13}
!5 = !{ptr @self_fragment, !6, !8}
!11 = !{ptr @neighbour_fragment, !6, !8}
!12 = !{ptr @ushort_fragment, !6, !8}
!13 = !{ptr @nosampler_fragment, !6, !8}
!6 = !{!7}
!7 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!8 = !{!9, !10}
!9 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!10 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<half, sample>", !"air.arg_name", !"attachment_0"}
