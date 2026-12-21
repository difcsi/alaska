; Input to refcount_masked_ir.sh: each masked vector store of pointers into the heap, in
; every store design and under --refcount-int-stores. A masked store of i64s whose words
; fail the handle prefilter (elide_*) takes no increment.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

define void @masked_store(ptr %d, <4 x ptr> %v, <4 x i1> %m) {
  call void @llvm.masked.store.v4p0.p0(<4 x ptr> %v, ptr %d, i32 8, <4 x i1> %m)
  ret void
}

define void @masked_scatter(ptr %d, <4 x i64> %idx, <4 x ptr> %v, <4 x i1> %m) {
  %p = getelementptr ptr, ptr %d, <4 x i64> %idx
  call void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr> %v, <4 x ptr> %p, i32 8, <4 x i1> %m)
  ret void
}

define void @compress_store(ptr %d, <4 x ptr> %v, <4 x i1> %m) {
  call void @llvm.masked.compressstore.v4p0(<4 x ptr> %v, ptr align 8 %d, <4 x i1> %m)
  ret void
}

define void @vp_store(ptr %d, <4 x ptr> %v, <4 x i1> %m, i32 %n) {
  call void @llvm.vp.store.v4p0.p0(<4 x ptr> %v, ptr align 8 %d, <4 x i1> %m, i32 %n)
  ret void
}

; llvm.trap has no operands: telling it from a masked store must not read any.
define void @trap_masked_store(ptr %d, <4 x ptr> %v, <4 x i1> %m, i1 %c) {
  br i1 %c, label %t, label %s
t:
  call void @llvm.trap()
  unreachable
s:
  call void @llvm.masked.store.v4p0.p0(<4 x ptr> %v, ptr %d, i32 8, <4 x i1> %m)
  ret void
}

; Bit 63 clear in every lane.
define void @elide_masked_long(ptr %d, <4 x i64> %x, <4 x i1> %m) {
  %v = lshr <4 x i64> %x, <i64 1, i64 1, i64 1, i64 1>
  call void @llvm.masked.store.v4i64.p0(<4 x i64> %v, ptr %d, i32 8, <4 x i1> %m), !tbaa !10
  ret void
}

declare void @llvm.masked.store.v4i64.p0(<4 x i64>, ptr, i32, <4 x i1>)
declare void @llvm.masked.store.v4p0.p0(<4 x ptr>, ptr, i32, <4 x i1>)
declare void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr>, <4 x ptr>, i32, <4 x i1>)
declare void @llvm.masked.compressstore.v4p0(<4 x ptr>, ptr, <4 x i1>)
declare void @llvm.vp.store.v4p0.p0(<4 x ptr>, ptr, <4 x i1>, i32)
declare void @llvm.trap()

!0 = !{!"Simple C/C++ TBAA"}
!1 = !{!"omnipotent char", !0, i64 0}
!2 = !{!"long", !1, i64 0}
!10 = !{!2, !2, i64 0}
