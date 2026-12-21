; Input to refcount_tbaa_ir.sh: in the pointer store design no integer store takes a
; barrier, whatever its !tbaa (plain_*); under --refcount-int-stores, in every design,
; each integer store into the heap that can hold a handle takes both.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @plain_long(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @plain_long_field(ptr %d, i64 %v) {
  %f = getelementptr i8, ptr %d, i64 8
  store i64 %v, ptr %f, align 8, !tbaa !17
  ret void
}

define void @plain_long_vector(ptr %d, <2 x i64> %v) {
  store <2 x i64> %v, ptr %d, align 8, !tbaa !10
  ret void
}

define void @plain_untagged(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8
  ret void
}

define void @plain_char(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !11
  ret void
}

define void @plain_any_pointer(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !12
  ret void
}

define void @plain_p1_int(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !13
  ret void
}

; *d = *s of struct box { void *p; }: an i64 copy with the field's pointer tag.
define void @plain_box_field(ptr %d, i64 %v) {
  store i64 %v, ptr %d, align 8, !tbaa !15
  ret void
}

define void @plain_pointer_vector(ptr %d, <2 x i64> %v) {
  store <2 x i64> %v, ptr %d, align 8, !tbaa !12
  ret void
}

; A stack slot takes no barrier (volatile: the store is kept).
define void @none_alloca_long(i64 %v) {
  %s = alloca i64
  store volatile i64 %v, ptr %s, align 8, !tbaa !10
  ret void
}

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!3 = !{!"any pointer", !1, i64 0}
!4 = !{!"p1 int", !3, i64 0}
!10 = !{!2, !2, i64 0}
!11 = !{!1, !1, i64 0}
!12 = !{!3, !3, i64 0}
!13 = !{!4, !4, i64 0}
!14 = !{!"box", !3, i64 0}
!15 = !{!14, !3, i64 0}
!16 = !{!"pair", !2, i64 0, !2, i64 8}
!17 = !{!16, !2, i64 8}
