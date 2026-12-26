; The scatters of refcount_scatter.c, as the loop vectoriser makes them with AVX-512, on any
; host.
target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"

; dst[idx[k]] = src[k] where src[k] is not null, k < 4
define void @scatter(ptr %dst, ptr %idx, ptr %src) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %v = load <4 x ptr>, ptr %src, align 8
  %m = icmp ne <4 x ptr> %v, zeroinitializer
  %p = getelementptr inbounds ptr, ptr %dst, <4 x i64> %i
  call void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr> %v, <4 x ptr> %p, i32 8, <4 x i1> %m)
  ret void
}

; ptr t[4] = first; t[idx[k]] = src[k]; use(t)
define void @scatter_local(ptr %first, ptr %idx, ptr %src) noinline {
  %t = alloca [4 x ptr], align 16
  %f = load <4 x ptr>, ptr %first, align 8
  store <4 x ptr> %f, ptr %t, align 16
  %i = load <4 x i64>, ptr %idx, align 8
  %v = load <4 x ptr>, ptr %src, align 8
  %p = getelementptr inbounds ptr, ptr %t, <4 x i64> %i
  call void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr> %v, <4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>)
  call void @use(ptr %t)
  ret void
}

declare void @use(ptr)
declare void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr>, <4 x ptr>, i32, <4 x i1>)
