; The accesses of vector_pointers.c: gathers and scatters, as the loop vectoriser makes them
; of indexed loops on hosts with fast ones (AVX2 on Intel, AVX-512), on any host.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

; out[k] = a[idx[k]]
define void @gather(ptr %out, ptr %a, ptr %idx) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %p = getelementptr inbounds i64, ptr %a, <4 x i64> %i
  %v = call <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x i64> poison)
  store <4 x i64> %v, ptr %out, align 8
  ret void
}

; out[k] = idx[k] < 4 ? a[idx[k]] : -1
define void @gather_masked(ptr %out, ptr %a, ptr %idx) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %m = icmp ult <4 x i64> %i, <i64 4, i64 4, i64 4, i64 4>
  %p = getelementptr inbounds i64, ptr %a, <4 x i64> %i
  %v = call <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr> %p, i32 8, <4 x i1> %m, <4 x i64> <i64 -1, i64 -1, i64 -1, i64 -1>)
  store <4 x i64> %v, ptr %out, align 8
  ret void
}

; out[k] = nodes[k]->second: the pointers are loaded.
define void @gather_loaded(ptr %out, ptr %nodes) noinline {
  %n = load <4 x ptr>, ptr %nodes, align 8
  %p = getelementptr inbounds { i64, i64 }, <4 x ptr> %n, i64 0, i32 1
  %v = call <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x i64> poison)
  store <4 x i64> %v, ptr %out, align 8
  ret void
}

; for k < n: out[k] = a[idx[k]]; the others are poison, and read as 0.
define void @gather_vp(ptr %out, ptr %a, ptr %idx, i32 %n) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %p = getelementptr inbounds i64, ptr %a, <4 x i64> %i
  %v = call <4 x i64> @llvm.vp.gather.v4i64.v4p0(<4 x ptr> align 8 %p, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, i32 %n)
  %h = insertelement <4 x i32> poison, i32 %n, i32 0
  %s = shufflevector <4 x i32> %h, <4 x i32> poison, <4 x i32> zeroinitializer
  %on = icmp ult <4 x i32> <i32 0, i32 1, i32 2, i32 3>, %s
  %r = select <4 x i1> %on, <4 x i64> %v, <4 x i64> zeroinitializer
  store <4 x i64> %r, ptr %out, align 8
  ret void
}

; a[idx[k]] = in[k] where in[k] != 0; of equal indices the last wins.
define void @scatter(ptr %a, ptr %idx, ptr %in) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %v = load <4 x i64>, ptr %in, align 8
  %m = icmp ne <4 x i64> %v, zeroinitializer
  %p = getelementptr inbounds i64, ptr %a, <4 x i64> %i
  call void @llvm.masked.scatter.v4i64.v4p0(<4 x i64> %v, <4 x ptr> %p, i32 8, <4 x i1> %m)
  ret void
}

; for k < n: a[idx[k]] = in[k]
define void @scatter_vp(ptr %a, ptr %idx, ptr %in, i32 %n) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %v = load <4 x i64>, ptr %in, align 8
  %p = getelementptr inbounds i64, ptr %a, <4 x i64> %i
  call void @llvm.vp.scatter.v4i64.v4p0(<4 x i64> %v, <4 x ptr> align 8 %p, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, i32 %n)
  ret void
}

declare <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr>, i32, <4 x i1>, <4 x i64>)
declare void @llvm.masked.scatter.v4i64.v4p0(<4 x i64>, <4 x ptr>, i32, <4 x i1>)
declare <4 x i64> @llvm.vp.gather.v4i64.v4p0(<4 x ptr>, <4 x i1>, i32)
declare void @llvm.vp.scatter.v4i64.v4p0(<4 x i64>, <4 x ptr>, <4 x i1>, i32)
