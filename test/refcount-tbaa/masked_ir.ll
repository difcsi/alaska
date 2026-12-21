; Input to refcount_masked_ir.sh, store design tbaa: a masked store of integers is
; counted unless tagged as a non-pointer (plain_*; counted under --refcount-int-stores).
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @compress_store_i64(ptr %d, <4 x i64> %v, <4 x i1> %m) {
  call void @llvm.masked.compressstore.v4i64(<4 x i64> %v, ptr align 8 %d, <4 x i1> %m)
  ret void
}

define void @plain_masked_long(ptr %d, <4 x i64> %v, <4 x i1> %m) {
  call void @llvm.masked.store.v4i64.p0(<4 x i64> %v, ptr %d, i32 8, <4 x i1> %m), !tbaa !10
  ret void
}

declare void @llvm.masked.compressstore.v4i64(<4 x i64>, ptr, <4 x i1>)
declare void @llvm.masked.store.v4i64.p0(<4 x i64>, ptr, i32, <4 x i1>)

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!10 = !{!2, !2, i64 0}
