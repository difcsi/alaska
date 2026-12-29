#include <alaska/Passes.h>
#include <alaska/Translations.h>
#include <alaska/Utils.h>
#include <alaska/WrappedFunctions.h>
#include <unistd.h>
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

using namespace llvm;


struct FunctionEscapeInfo {
  bool isEscape = false;
  bool escape_varargs = false;  // Do you escape var args that are passed?
  std::set<int> args;           // which arguments must be escaped?
};


static bool relax_vararg_escape(void) { return getenv("ALASKA_RELAX_VARARG") != NULL; }



static bool mightBlock(llvm::Function &F) {
  // This is a big list of library functions that may end up blocking in the kernel or
  std::set<StringRef> blocking_whitelist = {
      // "printf",
      "epoll_create",
      "close",
      "epoll_ctl",
      "epoll_wait",
      "poll",
      "getsockopt",
      "fcntl64",
      "setsockopt",
      "getaddrinfo",
      "inet_ntop",
      "freeaddrinfo",
      "socket",
      "bind",
      "connect",
      "listen",
      "chmod",
      "accept4",
      "getpeername",
      "getsockname",
      "pipe2",
      "pipe",
      "fopen64",
      "fprintf",
      "fflush",
      "fclose",
      "syslog",
      "open64",
      "write",
      "time",
      "_exit",
      "waitpid",
      "exit",
      "fdatasync",
      "unlink",
      "flock",
      "sysconf",
      "access",
      "usleep",
      "execve",
      "read",
      "getrlimit64",
      "setrlimit64",
      "fgets",
      "signal",
      "openlog",
      "setlocale",
      "sigemptyset",
      "sigaction",
      "uname",
      "getrusage",
      "prctl",
      "fork",
      "setsid",
      "dup2",
      "fileno",
      "isatty",
      "getenv",
      "raise",
      "unsetenv",
      "tzset",
      "srand",
      "srandom",
      "umask",
      "__assert_fail",
      "abort",
      "perror",
      "pthread_mutex_lock",
      "pthread_mutex_unlock",
      "pthread_setname_np",
      "pthread_mutex_init",
      "pthread_create",
      "pthread_cancel",
      "pthread_join",
      "fwrite",
      "fread",
      "stat64",
      "mkdir",
      "opendir",
      "readdir64",
      "closedir",
      "fstat64",
      "rmdir",
      "dirname",
      "strtoul",
      "sleep",
      "ftruncate64",
      "sync_file_range",
      "fsync",
      "rename",
      "lstat64",
      "lseek64",
      "kill",
      "chdir",
      "glob64",
      "globfree64",
      "mkostemp64",
      "fchmod",
      "feof",
      "atoll",
      "fseek",
      "ftello64",
      "truncate64",
      "mmap64",
      "nanosleep",
      "dladdr",
      "setitimer",
      "htons",
      "inet_pton",
      "abs",
      "pthread_cond_init",
      "pthread_attr_init",
      "pthread_attr_getstacksize",
      "pthread_attr_setstacksize",
      "sigaddset",
      "pthread_sigmask",
      "pthread_cond_wait",
      "pthread_cond_signal",
      "ioctl",
      "clock_gettime",
      "clearenv",
      "setenv",
      "strncasecmp",
      "pthread_mutex_trylock",
      "dlopen",
      "dlerror",
      "dlsym",
      "dlclose",
      "putchar",
      "shutdown",
      "sched_setaffinity",
      "recv",
      "send",
      "fcntl",
      "longjmp",
      "_setjmp",
      "fopen",
      "getc",
      "freopen",
      "ungetc",
      "ferror",
      "fputc",
      "fputs",
      "vfprintf",
      "dcgettext",
      "alaska_do_handle_fault_check",
  };

  if (not F.empty()) return false;

  auto name = F.getName();
  if (blocking_whitelist.find(name) != blocking_whitelist.end()) {
    return false;
  }

  if (name.startswith("alaska.")) return false;
  if (name.startswith("__alaska")) return false;
  if (name.startswith("llvm.")) return false;
  // alaska::println("might block: ", name);

  return true;
}

// Declared ALASKA_TAKES_HANDLES (alaska.h)?
static bool takesHandles(const llvm::Function &F) {
  return F.getSection() == ".text.alaska.takes_handles";
}

llvm::PreservedAnalyses AlaskaEscapePass::run(llvm::Module &M, llvm::ModuleAnalysisManager &AM) {
  std::set<std::string> functions_to_ignore = {
      "__alaska_leak",

      "halloc",
      "hrealloc",
      "hrealloc_trace",
      "hcalloc",
      "hfree",
      "hfree_trace",

      // Don't pre-translate
      "alaska_usable_size",
      // Anchorage stuff
      "anchorage_manufacture_locality",
      // "intrinsics"
      "alaska.root",
      "alaska.translate",
      "alaska.release",
      // Gross functions in libc that we handle ourselves
      "strstr",
      "strchr",

      "llvm.stackrestore",

      // Redis hacks
      "bioCreateLazyFreeJob",

      "pthread_setspecific",


      // stub/net.c hacks
      "dlsym",
  };

  for (auto r : alaska::wrapped_functions) {
    functions_to_ignore.insert(r);
  }

  // Which things should be escaped?
  std::set<llvm::Function *> calleesToEscape;

  for (auto &F : M) {
    bool ignore = false;
    // if the function is defined (has a body) skip it
    if (!F.empty()) continue;
    // Ignore calls to alaska functions
    if (F.getName().startswith("alaska_")) ignore = true;
    if (F.getName().startswith("alaska.")) ignore = true;
    // Intriniscs
    if (F.getName().startswith("llvm.lifetime")) ignore = true;
    if (F.getName().startswith("llvm.va_start")) ignore = true;
    if (F.getName().startswith("llvm.va_end")) ignore = true;
    if (F.getName().startswith("llvm.dbg")) ignore = true;
    if (F.getName().startswith("llvm.smax")) ignore = true;
    if (F.getName().startswith("llvm.smin")) ignore = true;
    // if (F.getName().startswith("llvm.memcpy")) ignore = true;
    // if (F.getName().startswith("llvm.memset")) ignore = true;
    if (F.getName().startswith("llvm.experimental.noalias")) ignore = true;

    if (ignore) functions_to_ignore.insert(std::string(F.getName()));
  }

  // Given a function, which arguments should be escapes?
  // This exists to memoize the analysis we would do after checking
  // if a value is a pointer or not below
  std::map<llvm::Function *, FunctionEscapeInfo> escapeInfo;

  auto *va_start_func = M.getFunction("llvm.va_start");

  for (auto &F : M) {
    FunctionEscapeInfo info;

    if (functions_to_ignore.find(std::string(F.getName())) == functions_to_ignore.end()) {
      info.isEscape = true;

      // Handle vararg functions a bit specially.
      if (F.isVarArg() && !relax_vararg_escape()) {
        // If the function is empty, we must escape varargs
        if (F.empty()) {
          info.escape_varargs = true;
        } else {
          // Otherwise, we need to do some snooping, as a va_list could escape somewhere else.
          // The way we do this is *dumb*. If a function which has varargs calls "va_start", we
          // conservativley say that the arguments will escape somewhere else. *va_args suck*
          if (va_start_func != NULL) {
            for (auto user : va_start_func->users()) {
              if (auto inst = dyn_cast<llvm::Instruction>(user)) {
                if (inst->getFunction() == &F) {
                  info.escape_varargs = true;
                  break;
                }
              }
            }
          }
        }
      }

      for (auto &arg : F.args()) {
        int no = arg.getArgNo();
        if (F.empty()) {
          info.args.insert(no);
        } else if (arg.getType()->isPointerTy() && arg.hasAttribute(Attribute::ByVal)) {
          info.args.insert(no);
        }
      }

      if (F.empty()) {
        F.addFnAttr("alaska_escape");
      }
    }

    escapeInfo[&F] = std::move(info);
  }

  // The clones of indirect calls taken when the callee is not code alaska compiled.
  std::set<llvm::CallBase *> unmanagedCalls;

  auto shouldLockArgument = [&](llvm::CallBase *call, size_t ind) {
    auto callee = call->getCalledOperand();


    if (auto func = dyn_cast<llvm::Function>(callee)) {
      auto &info = escapeInfo[func];
      // If the argument is explicitly marked as escaping, escape
      if (info.args.find(ind) != info.args.end()) {
        return true;
      }
      // If the function is vararg and is marked as "escape_vararg", escape those arguments
      if (func->isVarArg() && !relax_vararg_escape()) {
        if (ind >= func->arg_size()) {
          return info.escape_varargs;
        }
      }

      return false;
    }
    // An indirect call: split below into a call for code alaska compiled and one for the rest.
    // Either way the caller copies a byval argument, and the callee may pass a va_list on.
    if (call->isByValArgument(ind)) return true;
    if (ind >= call->getFunctionType()->getNumParams()) return !relax_vararg_escape();
    return unmanagedCalls.find(call) != unmanagedCalls.end();
  };

  // Does an indirect call pass a handle only a library would need translated?
  auto needsSplit = [&](llvm::CallBase *call) {
    if (isa<llvm::Function>(call->getCalledOperand()) or call->isInlineAsm()) return false;
    if (auto *ci = dyn_cast<llvm::CallInst>(call); ci and ci->isMustTailCall()) return false;
    for (unsigned i = 0; i < call->getFunctionType()->getNumParams(); i++) {
      if (alaska::shouldTranslate(call->getArgOperand(i)) and not call->isByValArgument(i)) return true;
    }
    return false;
  };

  // The code alaska compiled into this module: from the untracked (simple) functions to the end of
  // the tracked ones (see compiler/ldscripts). Code in other modules is a library to this one, as
  // it is to a direct call.
  for (auto &F : M) {
    if (!F.empty() && (!F.hasSection() || takesHandles(F))) F.setSection(".text.alaska.untracked");
  }
  auto textBound = [&](const char *name) {
    auto *gv = cast<llvm::GlobalVariable>(M.getOrInsertGlobal(name, Type::getInt8Ty(M.getContext())));
    gv->setVisibility(GlobalValue::HiddenVisibility);
    return gv;
  };

  // Branch on the callee being managed: that path calls it with handles, the other gets a clone of
  // the call to escape. Returns the managed call and the unmanaged one.
  auto splitIndirect = [&](llvm::CallBase *call) {
    IRBuilder<> b(call);
    auto *fn = call->getCalledOperand();
    auto *managed = b.CreateAnd(b.CreateICmpUGE(fn, textBound("__alaska_untracked_text_start")),
        b.CreateICmpULT(fn, textBound("__alaska_text_end")));
    llvm::Instruction *thenTerm, *elseTerm;
    llvm::SplitBlockAndInsertIfThenElse(managed, call, &thenTerm, &elseTerm);
    auto *tail = call->getParent();
    auto *inManaged = cast<llvm::CallBase>(call->clone());
    auto *inUnmanaged = cast<llvm::CallBase>(call->clone());
    inManaged->insertBefore(thenTerm);
    inUnmanaged->insertBefore(elseTerm);

    if (auto *invoke = dyn_cast<llvm::InvokeInst>(call)) {
      // The tail held just the invoke: make it the join on the normal edge.
      auto *unwind = invoke->getUnwindDest();
      for (auto *c : {inManaged, inUnmanaged}) {
        auto *term = c->getNextNode();
        cast<llvm::InvokeInst>(c)->setNormalDest(tail);
        term->eraseFromParent();
      }
      for (auto &phi : unwind->phis()) {
        auto *v = phi.getIncomingValueForBlock(tail);
        phi.setIncomingBlock(phi.getBasicBlockIndex(tail), inManaged->getParent());
        phi.addIncoming(v, inUnmanaged->getParent());
      }
      llvm::BranchInst::Create(invoke->getNormalDest(), invoke);
    }

    if (!call->getType()->isVoidTy()) {
      auto *phi = llvm::PHINode::Create(call->getType(), 2, call->getName(), &tail->front());
      phi->addIncoming(inManaged, inManaged->getParent());
      phi->addIncoming(inUnmanaged, inUnmanaged->getParent());
      call->replaceAllUsesWith(phi);
    }
    call->eraseFromParent();
    unmanagedCalls.insert(inUnmanaged);
    return std::make_pair(inManaged, inUnmanaged);
  };


  std::set<llvm::Function *> blockingFunctions;
  std::set<llvm::CallBase *> blockingSites;

  // Where the handles passed to a call are released: right after a call, at the head of both
  // successors of an invoke. An edge into a block with other predecessors gets a block of its own,
  // as the release names a handle that only dominates this one.
  auto releasePoints = [](llvm::CallBase *call) {
    std::vector<llvm::Instruction *> points;
    auto *invoke = dyn_cast<llvm::InvokeInst>(call);
    if (invoke == nullptr) {
      points.push_back(call->getNextNode());
      return points;
    }
    auto *bb = invoke->getParent();
    auto *normal = invoke->getNormalDest();
    if (normal->getSinglePredecessor() != bb) normal = llvm::SplitEdge(bb, normal);
    points.push_back(&*normal->getFirstInsertionPt());
    auto *unwind = invoke->getUnwindDest();
    if (unwind->getSinglePredecessor() != bb && unwind->isLandingPad()) {
      llvm::SmallVector<llvm::BasicBlock *, 2> split;
      llvm::SplitLandingPadPredecessors(unwind, {bb}, ".escape", ".escape.rest", split);
      unwind = split[0];
    }
    // (A funclet pad shared with other invokes can't be split: no release there.)
    if (unwind->getSinglePredecessor() == bb) points.push_back(&*unwind->getFirstInsertionPt());
    return points;
  };


  for (auto &F : M) {
    if (F.empty()) {
      if (mightBlock(F)) {
        F.addFnAttr("alaska_mightblock");
        // alaska::println("\e[31m\"", F.getName(), "\",\e[0m");
        blockingFunctions.insert(&F);
      } else {
        // alaska::println("\"", F.getName(), "\",");
      }
      continue;
    }

    // Collect first: escaping an invoke splits edges.
    std::vector<llvm::CallBase *> calls;
    for (auto &I : llvm::instructions(F)) {
      if (isa<CallInst>(&I) or isa<InvokeInst>(&I)) calls.push_back(cast<CallBase>(&I));
    }
    for (size_t k = 0, n = calls.size(); k < n; k++) {
      if (!needsSplit(calls[k])) continue;
      auto [inManaged, inUnmanaged] = splitIndirect(calls[k]);
      calls[k] = inManaged;
      calls.push_back(inUnmanaged);
    }

    for (auto *call : calls) {
      if (auto func = dyn_cast<llvm::Function>(call->getCalledOperand())) {
        if (mightBlock(*func)) {
          blockingSites.insert(call);
        }
      }
      std::vector<unsigned> toLock;
      for (unsigned i = 0; i < call->arg_size(); i++) {
        if (!alaska::shouldTranslate(call->getArgOperand(i))) continue;
        if (!shouldLockArgument(call, i)) continue;
        toLock.push_back(i);
      }
      if (toLock.empty()) continue;

      auto releases = releasePoints(call);
      // An unmanaged callee may be registered to take handles (alaska_add_handle_callee).
      llvm::Value *registered = nullptr;
      if (unmanagedCalls.find(call) != unmanagedCalls.end()) {
        IRBuilder<> b(call);
        auto takes = M.getOrInsertFunction("alaska.takes_handles", b.getInt32Ty(), b.getPtrTy());
        registered = b.CreateIsNotNull(b.CreateCall(takes, {call->getCalledOperand()}));
      }
      for (auto i : toLock) {
        auto arg = call->getArgOperand(i);

        if (auto func = dyn_cast<llvm::Function>(call->getCalledOperand())) {
          llvm::errs() << "escape to argument " << i << " at call to \e[31m\"" << func->getName() << "\e[0m";
          if (llvm::DILocation *Loc = call->getDebugLoc()) {
            unsigned Line = Loc->getLine();
            unsigned Column = Loc->getColumn();  // Optional: Get column number
            llvm::errs() << " Line: " << Line << ", Column: " << Column << "\n";
          }
          llvm::errs() << "\n";
        }

        auto val = alaska::insertRootBefore(call, arg);
        auto translated = alaska::insertTranslationBefore(call, val);
        for (auto *at : releases) {
          alaska::insertReleaseBefore(at, val);
        }
        // The translation holds the object during the call even if the callee gets the handle.
        auto *callee = dyn_cast<llvm::Function>(call->getCalledOperand());
        llvm::Value *passed = translated;
        if (!call->isByValArgument(i) && i < call->getFunctionType()->getNumParams()) {
          if (callee && takesHandles(*callee)) passed = val;
          if (registered) passed = IRBuilder<>(call).CreateSelect(registered, val, translated);
        }
        call->setArgOperand(i, passed);
      }
    }
  }



  return PreservedAnalyses::none();
}
