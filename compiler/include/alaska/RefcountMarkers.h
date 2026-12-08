#pragma once

// The reference-count markers. alaska-refcount-mark (RefcountMark.cpp) marks each
// heap pointer store and byte copy of the program, in the driver's opt run, before
// -O3: the optimizer turns pointer copies into stores no later pass can tell from
// integer ones (`store <4 x ptr>`, llvm.masked.store, a struct copy's `store i64`).
// RefcountInc / RefcountDec lower the markers after translation, and count nothing
// else.
//
//   old = load slot; store new, slot; alaska.rc.store(slot, old, new)
//     `new` has been stored at `slot`, over `old`. The marker reads the slot, so the
//     store stays (the optimizer drops one followed by a free; a marker before it
//     would count a store never made, and dec-on-free dec the old value again).
//     It touches nothing else the program sees (alaska_dec_refcount never frees:
//     reclaim waits for a barrier). The loop vectoriser widens it to
//     alaska.rc.store.v<N> (vectors of the three).
//   old = load dst + off; <struct copy>; alaska.rc.field(dst + off, old)
//     a struct copy put a pointer field at dst + off over `old`. The value is read
//     back at lowering: the bytes copied may be undefined to the optimizer (a field
//     never set), never to the runtime.
//   alaska.rc.copy(dst, src, bytes); <copy>; alaska.rc.copied(dst, src)
//     a byte copy of [src, src + bytes) onto dst: the copy marker reads both before
//     (it is lowered to the copy scans), the copied marker the destination after
//     (it keeps both ends' handles live past the copy).
//
// All are named `alaska.` so PinTracking, PlaceSafepoints and Escape leave them be.

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

namespace alaska {

static constexpr const char *kRcStore = "alaska.rc.store";
static constexpr const char *kRcCopy = "alaska.rc.copy";
static constexpr const char *kRcCopied = "alaska.rc.copied";
static constexpr const char *kRcField = "alaska.rc.field";
// Vector forms: alaska.rc.store.v<N>(slots, olds, news), and .mv<N>, which adds a
// <N x i1> mask (lanes off store nothing).
static constexpr const char *kRcStoreVector = "alaska.rc.store.v";
static constexpr const char *kRcStoreMasked = "alaska.rc.store.mv";
// Named metadata: the module's stores carry markers (the pass ran on it).
static constexpr const char *kRcMarkedMD = "alaska.rc.marked";

enum class RcMarker { None, Store, VectorStore, MaskedStore, Field, Copy, Copied };
RcMarker rcMarkerKind(const llvm::CallBase *cb);

// The scalar store marker (declaring its vector forms), and the copy markers.
llvm::FunctionCallee rcStoreMarker(llvm::Module &M);
llvm::FunctionCallee rcCopyMarker(llvm::Module &M);
llvm::FunctionCallee rcCopiedMarker(llvm::Module &M);
// A store marker the loop vectoriser may widen.
llvm::CallInst *emitRcStore(llvm::IRBuilder<> &b, llvm::Value *slot, llvm::Value *old,
                            llvm::Value *nw);
llvm::CallInst *emitRcCopy(llvm::IRBuilder<> &b, llvm::Value *dst, llvm::Value *src,
                           llvm::Value *bytes);
llvm::CallInst *emitRcCopied(llvm::IRBuilder<> &b, llvm::Value *dst, llvm::Value *src);
llvm::CallInst *emitRcField(llvm::IRBuilder<> &b, llvm::Value *slot, llvm::Value *old);

// The scalar pointer under a marker's slot (or a vector of slots): what decides
// whether it is a stack slot.
llvm::Value *rcSlotBase(llvm::Value *slot);
// A stack slot or an sret temporary: not refcount-tracked.
bool rcStackSlot(llvm::Value *slot);

// For StackPromote, which makes heap objects of allocas after -O3: drop the markers
// aimed at `alloca` (from code inlined into its function), then, once it is a
// halloc, mark the stores and copies into the objects in `objs` as -O3 left them.
void dropRcMarkersInto(llvm::Function &F, llvm::Value *alloca);
void markRcStoresInto(llvm::Function &F, const llvm::SmallPtrSetImpl<llvm::Value *> &objs);

}  // namespace alaska
