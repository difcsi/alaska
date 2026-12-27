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

@longs = global [8 x i64] zeroinitializer, align 16
@doubles = global [8 x double] zeroinitializer, align 16
@ints = global [8 x i32] zeroinitializer, align 16
@ptrs = global [4 x ptr] zeroinitializer, align 16

; The accesses below are to global and stack arrays, which no handle names. Those that store no
; handle stay whole (vector_pointers.sh).

; out[k] = longs[idx[k]]
define void @gather_global(ptr %out, ptr %idx) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %p = getelementptr inbounds [8 x i64], ptr @longs, i64 0, <4 x i64> %i
  %v = call <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x i64> poison)
  store <4 x i64> %v, ptr %out, align 8
  ret void
}

; for k < n: out[k] = (longs + 2)[idx[k] - 2], through a constant expression; the others read as 0.
define void @gather_global_expr(ptr %out, ptr %idx, i32 %n) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %j = sub <4 x i64> %i, <i64 2, i64 2, i64 2, i64 2>
  %p = getelementptr i64, ptr getelementptr inbounds ([8 x i64], ptr @longs, i64 0, i64 2), <4 x i64> %j
  %v = call <4 x i64> @llvm.vp.gather.v4i64.v4p0(<4 x ptr> align 8 %p, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, i32 %n)
  %h = insertelement <4 x i32> poison, i32 %n, i32 0
  %s = shufflevector <4 x i32> %h, <4 x i32> poison, <4 x i32> zeroinitializer
  %on = icmp ult <4 x i32> <i32 0, i32 1, i32 2, i32 3>, %s
  %r = select <4 x i1> %on, <4 x i64> %v, <4 x i64> zeroinitializer
  store <4 x i64> %r, ptr %out, align 8
  ret void
}

; long a[8]; fill(a); out[k] = a[idx[k]]. Under --stack-promote `a` is behind a handle.
define void @gather_stack(ptr %out, ptr %idx) noinline {
  %a = alloca [8 x i64], align 16
  call void @fill(ptr %a)
  %i = load <4 x i64>, ptr %idx, align 8
  %p = getelementptr inbounds [8 x i64], ptr %a, i64 0, <4 x i64> %i
  %v = call <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x i64> poison)
  store <4 x i64> %v, ptr %out, align 8
  ret void
}

; void *a[4] = nodes; out[k] = a[k ^ 3]->second: the first gather stays whole, not the second.
define void @gather_stack_handles(ptr %out, ptr %nodes) noinline {
  %a = alloca [4 x ptr], align 16
  %n = load <4 x ptr>, ptr %nodes, align 8
  store volatile <4 x ptr> %n, ptr %a, align 16
  %p = getelementptr inbounds [4 x ptr], ptr %a, i64 0, <4 x i64> <i64 3, i64 2, i64 1, i64 0>
  %h = call <4 x ptr> @llvm.masked.gather.v4p0.v4p0(<4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x ptr> poison)
  %q = getelementptr inbounds { i64, i64 }, <4 x ptr> %h, i64 0, i32 1
  %v = call <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr> %q, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x i64> poison)
  store <4 x i64> %v, ptr %out, align 8
  ret void
}

; out[k] = ptrs[idx[k] % 4]->second, for k < 2
define void @gather_global_handles(ptr %out, ptr %idx) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %j = and <4 x i64> %i, <i64 3, i64 3, i64 3, i64 3>
  %p = getelementptr inbounds [4 x ptr], ptr @ptrs, i64 0, <4 x i64> %j
  %h = call <4 x ptr> @llvm.masked.gather.v4p0.v4p0(<4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, <4 x ptr> poison)
  %h0 = extractelement <4 x ptr> %h, i32 0
  %h1 = extractelement <4 x ptr> %h, i32 1
  %p0 = getelementptr inbounds i64, ptr %h0, i64 1
  %p1 = getelementptr inbounds i64, ptr %h1, i64 1
  %v0 = load i64, ptr %p0, align 8
  %v1 = load i64, ptr %p1, align 8
  %o1 = getelementptr inbounds i64, ptr %out, i64 1
  store i64 %v0, ptr %out, align 8
  store i64 %v1, ptr %o1, align 8
  ret void
}

; doubles[idx[k]] = in[k]
define void @scatter_global(ptr %idx, ptr %in) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %l = load <4 x i64>, ptr %in, align 8
  %v = sitofp <4 x i64> %l to <4 x double>
  %p = getelementptr inbounds [8 x double], ptr @doubles, i64 0, <4 x i64> %i
  call void @llvm.masked.scatter.v4f64.v4p0(<4 x double> %v, <4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>)
  ret void
}

; for k < n: ints[idx[k]] = in[k]
define void @scatter_global_int(ptr %idx, ptr %in, i32 %n) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %l = load <4 x i64>, ptr %in, align 8
  %v = trunc <4 x i64> %l to <4 x i32>
  %p = getelementptr inbounds [8 x i32], ptr @ints, i64 0, <4 x i64> %i
  call void @llvm.vp.scatter.v4i32.v4p0(<4 x i32> %v, <4 x ptr> align 4 %p, <4 x i1> <i1 1, i1 1, i1 1, i1 1>, i32 %n)
  ret void
}

; longs[idx[k]] = in[k]: a long can hold a handle, the refcount barriers look at every store.
define void @scatter_global_long(ptr %idx, ptr %in) noinline {
  %i = load <4 x i64>, ptr %idx, align 8
  %v = load <4 x i64>, ptr %in, align 8
  %p = getelementptr inbounds [8 x i64], ptr @longs, i64 0, <4 x i64> %i
  call void @llvm.masked.scatter.v4i64.v4p0(<4 x i64> %v, <4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>)
  ret void
}

; ptrs[k ^ 3] = nodes[k]
define void @scatter_global_handles(ptr %nodes) noinline {
  %n = load <4 x ptr>, ptr %nodes, align 8
  %p = getelementptr inbounds [4 x ptr], ptr @ptrs, i64 0, <4 x i64> <i64 3, i64 2, i64 1, i64 0>
  call void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr> %n, <4 x ptr> %p, i32 8, <4 x i1> <i1 1, i1 1, i1 1, i1 1>)
  ret void
}

declare void @fill(ptr)
declare <4 x ptr> @llvm.masked.gather.v4p0.v4p0(<4 x ptr>, i32, <4 x i1>, <4 x ptr>)
declare void @llvm.masked.scatter.v4f64.v4p0(<4 x double>, <4 x ptr>, i32, <4 x i1>)
declare void @llvm.masked.scatter.v4p0.v4p0(<4 x ptr>, <4 x ptr>, i32, <4 x i1>)
declare void @llvm.vp.scatter.v4i32.v4p0(<4 x i32>, <4 x ptr>, <4 x i1>, i32)
declare <4 x i64> @llvm.masked.gather.v4i64.v4p0(<4 x ptr>, i32, <4 x i1>, <4 x i64>)
declare void @llvm.masked.scatter.v4i64.v4p0(<4 x i64>, <4 x ptr>, i32, <4 x i1>)
declare <4 x i64> @llvm.vp.gather.v4i64.v4p0(<4 x ptr>, <4 x i1>, i32)
declare void @llvm.vp.scatter.v4i64.v4p0(<4 x i64>, <4 x ptr>, <4 x i1>, i32)
