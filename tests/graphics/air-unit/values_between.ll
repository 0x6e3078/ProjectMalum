; Vertex functions that hand 60, 64 and more values to a fragment function. V3D has room for 64, clip distances included.
target triple = "air64_v29-apple-macosx27.2.0"

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> @v64(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o14, <4 x float> %p, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o15, <4 x float> %p, 16
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o16
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> @v68(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o14, <4 x float> %p, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o15, <4 x float> %p, 16
  %o17 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o16, <4 x float> %p, 17
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float> }> %o17
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> @v64_clip(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o14, <4 x float> %p, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o15, <4 x float> %p, 16
  %o17 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o16, float 1.0, 17
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o17
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> @v60_clip(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o14, <4 x float> %p, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o15, [4 x float] zeroinitializer, 16
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, [4 x float] }> %o16
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> @v56_layer(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o14, i32 1, 15
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o15
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> @v60_layer(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o14, <4 x float> %p, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o15, i32 1, 16
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, i32 }> %o16
}

define <4 x float> @f56(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13) {
  %s1 = fadd <4 x float> %v0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  ret <4 x float> %s13
}

define <4 x float> @f60(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13, <4 x float> %v14) {
  %s1 = fadd <4 x float> %v0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  %s14 = fadd <4 x float> %s13, %v14
  ret <4 x float> %s14
}

define <4 x float> @f64(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13, <4 x float> %v14, <4 x float> %v15) {
  %s1 = fadd <4 x float> %v0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  %s14 = fadd <4 x float> %s13, %v14
  %s15 = fadd <4 x float> %s14, %v15
  ret <4 x float> %s15
}

define <4 x float> @f68(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13, <4 x float> %v14, <4 x float> %v15, <4 x float> %v16) {
  %s1 = fadd <4 x float> %v0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  %s14 = fadd <4 x float> %s13, %v14
  %s15 = fadd <4 x float> %s14, %v15
  %s16 = fadd <4 x float> %s15, %v16
  ret <4 x float> %s16
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> @v59_layer(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o13, <4 x float> %p, 14
  %q = shufflevector <4 x float> %p, <4 x float> poison, <3 x i32> <i32 0, i32 1, i32 2>
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o14, <3 x float> %q, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o15, i32 1, 16
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <3 x float>, i32 }> %o16
}

define <4 x float> @f59_layer(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13, <3 x float> %w, i32 %layer) {
  %l = uitofp i32 %layer to float
  %s0 = insertelement <4 x float> %v0, float %l, i32 0
  %s1 = fadd <4 x float> %s0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  %x = shufflevector <3 x float> %w, <3 x float> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %t = fadd <4 x float> %s13, %x
  ret <4 x float> %t
}

define <4 x float> @f60_layer(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13, <4 x float> %v14, i32 %layer) {
  %l = uitofp i32 %layer to float
  %s0 = insertelement <4 x float> %v0, float %l, i32 0
  %s1 = fadd <4 x float> %s0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  %s14 = fadd <4 x float> %s13, %v14
  ret <4 x float> %s14
}

define <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> @v65(<4 x float> %p) {
  %o0 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> poison, <4 x float> %p, 0
  %o1 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o0, <4 x float> %p, 1
  %o2 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o1, <4 x float> %p, 2
  %o3 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o2, <4 x float> %p, 3
  %o4 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o3, <4 x float> %p, 4
  %o5 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o4, <4 x float> %p, 5
  %o6 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o5, <4 x float> %p, 6
  %o7 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o6, <4 x float> %p, 7
  %o8 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o7, <4 x float> %p, 8
  %o9 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o8, <4 x float> %p, 9
  %o10 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o9, <4 x float> %p, 10
  %o11 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o10, <4 x float> %p, 11
  %o12 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o11, <4 x float> %p, 12
  %o13 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o12, <4 x float> %p, 13
  %o14 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o13, <4 x float> %p, 14
  %o15 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o14, <4 x float> %p, 15
  %o16 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o15, <4 x float> %p, 16
  %o17 = insertvalue <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o16, float 1.0, 17
  ret <{ <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, <4 x float>, float }> %o17
}

define <4 x float> @f65(<4 x float> %v0, <4 x float> %v1, <4 x float> %v2, <4 x float> %v3, <4 x float> %v4, <4 x float> %v5, <4 x float> %v6, <4 x float> %v7, <4 x float> %v8, <4 x float> %v9, <4 x float> %v10, <4 x float> %v11, <4 x float> %v12, <4 x float> %v13, <4 x float> %v14, <4 x float> %v15, float %w) {
  %s0 = insertelement <4 x float> %v0, float %w, i32 0
  %s1 = fadd <4 x float> %s0, %v1
  %s2 = fadd <4 x float> %s1, %v2
  %s3 = fadd <4 x float> %s2, %v3
  %s4 = fadd <4 x float> %s3, %v4
  %s5 = fadd <4 x float> %s4, %v5
  %s6 = fadd <4 x float> %s5, %v6
  %s7 = fadd <4 x float> %s6, %v7
  %s8 = fadd <4 x float> %s7, %v8
  %s9 = fadd <4 x float> %s8, %v9
  %s10 = fadd <4 x float> %s9, %v10
  %s11 = fadd <4 x float> %s10, %v11
  %s12 = fadd <4 x float> %s11, %v12
  %s13 = fadd <4 x float> %s12, %v13
  %s14 = fadd <4 x float> %s13, %v14
  %s15 = fadd <4 x float> %s14, %v15
  ret <4 x float> %s15
}

!air.vertex = !{!100, !101, !102, !103, !104, !105, !106, !107}
!air.fragment = !{!120, !121, !122, !123, !124, !125, !126}
!0 = !{!"air.position", !"air.arg_type_name", !"float4"}
!1 = !{!2}
!2 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!"air.clip_distance", !"air.arg_type_name", !"float"}
!6 = !{!"air.clip_distance", !"air.clip_distance_array_size", i32 4, !"air.arg_type_name", !"float"}
!7 = !{!"air.render_target_array_index", !"air.arg_type_name", !"uint"}
!20 = !{!"air.vertex_output", !"user(v0)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v0"}
!50 = !{i32 0, !"air.fragment_input", !"user(v0)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v0"}
!21 = !{!"air.vertex_output", !"user(v1)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v1"}
!51 = !{i32 1, !"air.fragment_input", !"user(v1)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v1"}
!22 = !{!"air.vertex_output", !"user(v2)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v2"}
!52 = !{i32 2, !"air.fragment_input", !"user(v2)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v2"}
!23 = !{!"air.vertex_output", !"user(v3)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v3"}
!53 = !{i32 3, !"air.fragment_input", !"user(v3)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v3"}
!24 = !{!"air.vertex_output", !"user(v4)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v4"}
!54 = !{i32 4, !"air.fragment_input", !"user(v4)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v4"}
!25 = !{!"air.vertex_output", !"user(v5)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v5"}
!55 = !{i32 5, !"air.fragment_input", !"user(v5)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v5"}
!26 = !{!"air.vertex_output", !"user(v6)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v6"}
!56 = !{i32 6, !"air.fragment_input", !"user(v6)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v6"}
!27 = !{!"air.vertex_output", !"user(v7)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v7"}
!57 = !{i32 7, !"air.fragment_input", !"user(v7)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v7"}
!28 = !{!"air.vertex_output", !"user(v8)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v8"}
!58 = !{i32 8, !"air.fragment_input", !"user(v8)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v8"}
!29 = !{!"air.vertex_output", !"user(v9)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v9"}
!59 = !{i32 9, !"air.fragment_input", !"user(v9)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v9"}
!30 = !{!"air.vertex_output", !"user(v10)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v10"}
!60 = !{i32 10, !"air.fragment_input", !"user(v10)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v10"}
!31 = !{!"air.vertex_output", !"user(v11)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v11"}
!61 = !{i32 11, !"air.fragment_input", !"user(v11)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v11"}
!32 = !{!"air.vertex_output", !"user(v12)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v12"}
!62 = !{i32 12, !"air.fragment_input", !"user(v12)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v12"}
!33 = !{!"air.vertex_output", !"user(v13)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v13"}
!63 = !{i32 13, !"air.fragment_input", !"user(v13)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v13"}
!34 = !{!"air.vertex_output", !"user(v14)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v14"}
!64 = !{i32 14, !"air.fragment_input", !"user(v14)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v14"}
!35 = !{!"air.vertex_output", !"user(v15)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v15"}
!65 = !{i32 15, !"air.fragment_input", !"user(v15)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v15"}
!36 = !{!"air.vertex_output", !"user(v16)", !"air.arg_type_name", !"float4", !"air.arg_name", !"v16"}
!66 = !{i32 16, !"air.fragment_input", !"user(v16)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"v16"}
!100 = !{ptr @v64, !110, !1}
!110 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !35}
!101 = !{ptr @v68, !111, !1}
!111 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !35, !36}
!102 = !{ptr @v64_clip, !112, !1}
!112 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !35, !5}
!103 = !{ptr @v60_clip, !113, !1}
!113 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !6}
!104 = !{ptr @v56_layer, !114, !1}
!114 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !7}
!105 = !{ptr @v60_layer, !115, !1}
!115 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !7}
!120 = !{ptr @f56, !3, !130}
!130 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63}
!121 = !{ptr @f60, !3, !131}
!131 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63, !64}
!122 = !{ptr @f64, !3, !132}
!132 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63, !64, !65}
!123 = !{ptr @f68, !3, !133}
!133 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63, !64, !65, !66}
!8 = !{!"air.vertex_output", !"user(w)", !"air.arg_type_name", !"float3", !"air.arg_name", !"w"}
!9 = !{i32 14, !"air.fragment_input", !"user(w)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float3", !"air.arg_name", !"w"}
!10 = !{i32 15, !"air.render_target_array_index", !"air.arg_type_name", !"uint", !"air.arg_name", !"layer"}
!106 = !{ptr @v59_layer, !116, !1}
!116 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !8, !7}
!124 = !{ptr @f59_layer, !3, !134}
!134 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63, !9, !10}
!125 = !{ptr @f60_layer, !3, !135}
!135 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63, !64, !10}
!11 = !{!"air.vertex_output", !"user(one)", !"air.arg_type_name", !"float", !"air.arg_name", !"one"}
!12 = !{i32 16, !"air.fragment_input", !"user(one)", !"air.center", !"air.perspective", !"air.arg_type_name", !"float", !"air.arg_name", !"one"}
!107 = !{ptr @v65, !117, !1}
!117 = !{!0, !20, !21, !22, !23, !24, !25, !26, !27, !28, !29, !30, !31, !32, !33, !34, !35, !11}
!126 = !{ptr @f65, !3, !136}
!136 = !{!50, !51, !52, !53, !54, !55, !56, !57, !58, !59, !60, !61, !62, !63, !64, !65, !12}
