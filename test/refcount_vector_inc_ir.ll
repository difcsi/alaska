; Input to refcount_vector_inc_ir.sh: an integer vector store of two or more words into
; the heap tests its words for handles once, a reduction of the lanes against the
; handle prefilter, and increments them only if one may be a handle. The functions
; named inc_* (four words each) must have one llvm.vector.reduce.or and their four
; increments in a block of their own; words_* (pointers) four increments beside the
; store, unconditional. Run under --refcount-int-stores, so that the integer stores take
; a barrier in every store design.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @inc_v4(ptr %d, <4 x i64> %v) {
  store <4 x i64> %v, ptr %d, align 8, !tbaa !10
  ret void
}

; The full barrier too.
define void @inc_v4_untagged(ptr %d, <4 x i64> %v) {
  store <4 x i64> %v, ptr %d, align 8
  ret void
}

define void @inc_v8i32(ptr %d, <8 x i32> %v) {
  store <8 x i32> %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @inc_masked_v4(ptr %d, <4 x i64> %v, <4 x i1> %m) {
  call void @llvm.masked.store.v4i64.p0(<4 x i64> %v, ptr %d, i32 8, <4 x i1> %m), !tbaa !10
  ret void
}

define void @words_ptr_v4(ptr %d, <4 x ptr> %v) {
  store <4 x ptr> %v, ptr %d, align 8, !tbaa !12
  ret void
}

declare void @llvm.masked.store.v4i64.p0(<4 x i64>, ptr, i32, <4 x i1>)

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!3 = !{!"any pointer", !1, i64 0}
!10 = !{!2, !2, i64 0}
!12 = !{!3, !3, i64 0}
