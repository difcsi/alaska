; Which words of a copy alaska-whole-pointers makes a load and store of a pointer (whole_*),
; and which copies it leaves to the optimiser as they are (same_*).
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

%union.value = type { double }
%struct.tagged = type { %union.value, i32 }
%struct.pair = type { i32, i32 }
%struct.node = type { ptr, i64 }

define void @whole_union(ptr %d, ptr %s) {
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %d, ptr align 8 %s, i64 16, i1 false), !tbaa.struct !4
  ret void
}

define void @whole_untagged_union(ptr %s) {
  %v = alloca %struct.tagged, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %v, ptr align 8 %s, i64 16, i1 false)
  ret void
}

define void @whole_one_pointer(ptr %d, ptr %s) {
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %d, ptr align 8 %s, i64 8, i1 false), !tbaa.struct !5
  ret void
}

define void @same_double_or_long(ptr %d, ptr %s) {
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %d, ptr align 8 %s, i64 8, i1 false), !tbaa.struct !6
  ret void
}

define void @same_pointer_beside_long(ptr %s) {
  %v = alloca %struct.node, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %v, ptr align 8 %s, i64 16, i1 false)
  ret void
}

define void @same_pair_of_int(ptr %s) {
  %v = alloca %struct.pair, align 4
  call void @llvm.memcpy.p0.p0.i64(ptr align 4 %v, ptr align 4 %s, i64 8, i1 false)
  ret void
}

define void @same_long_read_from_bytes(ptr %s) {
  %v = alloca i64, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %v, ptr align 1 %s, i64 8, i1 false)
  ret void
}

define void @same_buffer(ptr %d, ptr %s) {
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %d, ptr align 1 %s, i64 64, i1 false)
  ret void
}

declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!7, !7, i64 0}
!3 = !{!8, !8, i64 0}
!4 = !{i64 0, i64 8, !2, i64 0, i64 8, !3, i64 8, i64 4, !9}
!5 = !{i64 0, i64 8, !2}
!6 = !{i64 0, i64 8, !3, i64 0, i64 8, !11}
!7 = !{!"any pointer", !1, i64 0}
!8 = !{!"double", !1, i64 0}
!9 = !{!10, !10, i64 0}
!10 = !{!"int", !1, i64 0}
!11 = !{!12, !12, i64 0}
!12 = !{!"long", !1, i64 0}
