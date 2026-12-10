/*
 * Copyright 2026 Feralthedogg
 * SPDX-License-Identifier: Apache-2.0
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 * See LICENSE.
 */

#include "metadata_v2.h"
#include "managed_llvm_contract.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Plugins/PassPlugin.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/CallPromotionUtils.h"
#include "llvm/Transforms/Utils/LowerMemIntrinsics.h"

#include <cstdlib>
#include <functional>
#include <string>

using namespace llvm;

namespace {
constexpr unsigned Managed = 1U << LLAM_LLPM2_EFFECT_MANAGED;
constexpr unsigned Unknown = 1U << LLAM_LLPM2_EFFECT_UNKNOWN;
constexpr unsigned Affine = 1U << LLAM_LLPM2_EFFECT_NATIVE_AFFINE;

using llam::managedTypeIdentity;

bool finiteLocalTargets(Value *Pointer, SmallVectorImpl<Function *> &Targets,
                        SmallPtrSetImpl<Value *> &Active, unsigned Depth = 0U) {
    if (Depth == 8U || !Active.insert(Pointer).second) return false;
    bool Known = true;
    if (auto *Target = dyn_cast<Function>(Pointer)) {
        if (Target->isDeclaration() || !Target->hasLocalLinkage()) Known = false;
        else if (!llvm::is_contained(Targets, Target)) Targets.push_back(Target);
    } else if (auto *Select = dyn_cast<SelectInst>(Pointer)) {
        Known = finiteLocalTargets(Select->getTrueValue(), Targets, Active, Depth + 1U) &&
                finiteLocalTargets(Select->getFalseValue(), Targets, Active, Depth + 1U);
    } else if (auto *Phi = dyn_cast<PHINode>(Pointer)) {
        for (Value *Incoming : Phi->incoming_values()) {
            if (!finiteLocalTargets(Incoming, Targets, Active, Depth + 1U)) { Known = false; break; }
        }
    } else Known = false;
    Active.erase(Pointer);
    return Known && Targets.size() <= 8U;
}

// A closed SSA set needs no runtime resolver. Every possible target becomes a
// direct call and then participates in ordinary transitive effect and final-link
// closure checks. Loads, parameters, aliases and cyclic PHIs stay unqualified.
void lowerFiniteIndirectCalls(Module &M) {
    SmallVector<CallInst *, 16> Calls;
    for (Function &F : M) {
        for (Instruction &I : instructions(F)) {
            auto *Call = dyn_cast<CallInst>(&I);
            if (Call != nullptr && Call->getCalledFunction() == nullptr && !Call->isInlineAsm() &&
                !Call->isMustTailCall()) Calls.push_back(Call);
        }
    }
    for (CallInst *Call : Calls) {
        SmallVector<Function *, 8> Targets;
        SmallPtrSet<Value *, 16> Active;
        if (!finiteLocalTargets(Call->getCalledOperand(), Targets, Active) || Targets.empty()) continue;
        bool Matches = true;
        for (Function *Target : Targets) Matches &= llam::managedCallMatches(*Call, *Target);
        if (!Matches) continue;
        for (size_t I = 0U; I + 1U < Targets.size(); ++I) promoteCallWithIfThenElse(*Call, Targets[I]);
        promoteCall(*Call, Targets.back());
    }
}

bool crossImageTarget(const Module &M) {
    const Triple &Target = M.getTargetTriple();
    return Target.isOSLinux() || Target.isOSDarwin() ||
           (Target.isOSWindows() && Target.getArch() == Triple::x86_64);
}

std::string managedExportName(const Function &F) {
    return (LLAM_LLPM2_MANAGED_EXPORT_PREFIX + F.getName()).str();
}

GlobalVariable *managedImportSlot(Module &M, Function &Target) {
    const bool Pe = M.getTargetTriple().isOSWindows();
    std::string ExportName = managedExportName(Target);
    std::string SlotName = (Pe ? LLAM_LLPM2_PE_IMPORT_PREFIX : "__llam_import_slot.") + Target.getName().str();
    if (M.getNamedValue(ExportName) != nullptr || M.getNamedValue(SlotName) != nullptr)
        report_fatal_error("LLAM managed import/export name is reserved");
    Constant *Initializer = Pe ? nullptr :
        Function::Create(Target.getFunctionType(), GlobalValue::ExternalLinkage, ExportName, &M);
    auto *Slot = new GlobalVariable(M, Target.getType(), true,
        Pe ? GlobalValue::ExternalLinkage : GlobalValue::InternalLinkage, Initializer, SlotName);
    if (Pe) {
        // The linker defines this symbol at the loader's eager IAT slot.
        Slot->setDSOLocal(true);
    } else {
        Slot->setExternallyInitialized(true);
        appendToCompilerUsed(M, {Slot});
    }
    Slot->setAlignment(Align(8));
    return Slot;
}

Function *createManagedImport(Module &M, Function &Target) {
    if (!crossImageTarget(M) || !Target.isDeclaration() || !llam::scalarCABI(Target))
        report_fatal_error("LLAM managed imports require a portable external C function on ELF, Mach-O or x64 PE");
    auto *Bridge = Function::Create(Target.getFunctionType(), GlobalValue::InternalLinkage,
        ("__llam_import." + Target.getName()).str(), &M);
    auto *Slot = managedImportSlot(M, Target);
    Bridge->addFnAttr(Attribute::NoInline);
    Bridge->addFnAttr("llam.foreign.effect", "0");
    Bridge->addFnAttr("llam.managed.class", "0");
    Bridge->addFnAttr("llam.managed.flags", std::to_string(
        LLAM_LLPM2_ENTRY_INTERNAL | LLAM_LLPM2_ENTRY_RUNTIME_BRIDGE | LLAM_LLPM2_ENTRY_MANAGED_IMPORT));
    Bridge->addFnAttr("llam.managed.effects", "1");
    Bridge->addFnAttr("llam.managed.type", std::to_string(managedTypeIdentity(Target)));
    Bridge->addFnAttr("llam.managed.native", Bridge->getName());
    Bridge->addFnAttr("llam.runtime.binding", Slot->getName());
    Bridge->addFnAttr("llam.runtime.contract", "0");
    IRBuilder<> B(BasicBlock::Create(M.getContext(), "managed.import", Bridge));
    LoadInst *Pointer = B.CreateLoad(Target.getType(), Slot);
    Pointer->setVolatile(true);
    SmallVector<Value *, 8> Args;
    for (Argument &Arg : Bridge->args()) Args.push_back(&Arg);
    CallInst *Call = B.CreateCall(Target.getFunctionType(), Pointer, Args);
    Call->setTailCallKind(CallInst::TCK_NoTail);
    if (Bridge->getReturnType()->isVoidTy()) B.CreateRetVoid();
    else B.CreateRet(Call);
    return Bridge;
}

void lowerManagedTargetMarkers(Module &M, StringRef MarkerName, bool Import) {
    Function *Marker = M.getFunction(MarkerName);
    if (Marker == nullptr) return;
    if (!Marker->isDeclaration() || !llam::matchesContract(*Marker, "pp")) {
        report_fatal_error("LLAM managed target marker ABI is unqualified");
    }
    SmallVector<CallInst *, 16> Markers;
    for (User *Use : Marker->users()) {
        auto *Call = dyn_cast<CallInst>(Use);
        if (Call == nullptr || Call->getCalledFunction() != Marker ||
            !llam::managedCallMatches(*Call, *Marker) || Call->isMustTailCall()) {
            report_fatal_error("LLAM managed target marker escaped its call contract");
        }
        Markers.push_back(Call);
    }
    DenseMap<Function *, Function *> Declarations;
    for (CallInst *MarkerCall : Markers) {
        auto *Target = dyn_cast<Function>(MarkerCall->getArgOperand(0));
        if (Target == nullptr || Target->isIntrinsic() || Target == Marker || Target->isVarArg() ||
            Target->getCallingConv() != CallingConv::C || Target->hasFnAttribute(Attribute::ReturnsTwice)) {
            report_fatal_error("LLAM managed target marker requires one fixed C function");
        }
        SmallVector<CallBase *, 8> Uses;
        for (User *Use : MarkerCall->users()) {
            auto *Call = dyn_cast<CallInst>(Use);
            if (Call == nullptr || Call->getCalledOperand() != MarkerCall || Call->isMustTailCall() ||
                !llam::managedCallMatches(*Call, *Target)) {
                report_fatal_error("LLAM managed target marker escaped or has an unqualified call ABI");
            }
            Uses.push_back(Call);
        }
        if (Uses.empty()) report_fatal_error("LLAM managed target marker has no checked call");
        Function *Body = Target;
        if (Import) {
            Function *&Bridge = Declarations[Target];
            if (Bridge == nullptr) Bridge = createManagedImport(M, *Target);
            Body = Bridge;
        } else if (Target->isDeclaration()) {
            Function *&Declaration = Declarations[Target];
            if (Declaration == nullptr) {
                std::string Name = (Target->getName() + ".llam.body").str();
                if (M.getNamedValue(Name) != nullptr) report_fatal_error("LLAM managed body symbol is reserved");
                Declaration = Function::Create(Target->getFunctionType(), GlobalValue::ExternalLinkage,
                    Target->getAddressSpace(), Name, &M);
                Declaration->setCallingConv(Target->getCallingConv());
                Declaration->setAttributes(Target->getAttributes());
                Declaration->setVisibility(GlobalValue::HiddenVisibility);
                Declaration->addFnAttr("llam.managed.declaration");
                Declaration->addFnAttr("llam.managed.class", "1");
                Declaration->addFnAttr("llam.managed.native", Target->getName());
                if (M.getTargetTriple().isOSBinFormatELF()) {
                    Declaration->addFnAttr("llam.managed.identity", ("__llam_native_identity." + Target->getName()).str());
                }
                Declaration->addFnAttr("llam.managed.type", std::to_string(managedTypeIdentity(*Target)));
            }
            Body = Declaration;
        }
        for (CallBase *Call : Uses) Call->setCalledFunction(Body);
        MarkerCall->eraseFromParent();
    }
}

DenseMap<const Function *, std::string> annotations(Module &M) {
    DenseMap<const Function *, std::string> Result;
    const GlobalVariable *Global = M.getGlobalVariable("llvm.global.annotations");
    if (Global == nullptr || !Global->hasInitializer()) return Result;
    const auto *Array = dyn_cast<ConstantArray>(Global->getInitializer());
    if (Array == nullptr) return Result;
    for (const Use &Use : Array->operands()) {
        const auto *Record = dyn_cast<ConstantStruct>(Use.get());
        if (Record == nullptr || Record->getNumOperands() < 2U) continue;
        const auto *F = dyn_cast<Function>(Record->getOperand(0)->stripPointerCasts());
        const auto *String = dyn_cast<GlobalVariable>(Record->getOperand(1)->stripPointerCasts());
        if (F == nullptr || String == nullptr || !String->hasInitializer()) continue;
        const auto *Data = dyn_cast<ConstantDataArray>(String->getInitializer());
        if (Data != nullptr && Data->isCString()) {
            Result[F] += Data->getAsCString().str() + ";";
        }
    }
    return Result;
}

bool referencesTLS(const Value *V, unsigned Depth = 0U) {
    if (const auto *Global = dyn_cast<GlobalVariable>(V)) return Global->isThreadLocal();
    if (Depth == 8U) return isa<ConstantExpr>(V); // Unresolved constant graphs fail closed.
    if (const auto *Expr = dyn_cast<ConstantExpr>(V)) {
        for (const Use &Operand : Expr->operands()) {
            if (referencesTLS(Operand.get(), Depth + 1U)) return true;
        }
    }
    return false;
}

// Compiler-rt's fatal minimal UBSan ABI is void(void). The diagnostic runs
// inside a native guard and terminates before it could return to managed code.
bool fatalUBSanHandler(const Function &F) {
    StringRef Name = F.getName();
    if (!F.doesNotReturn() || !F.doesNotThrow() || F.getCallingConv() != CallingConv::C ||
        F.getAddressSpace() != 0U || F.isVarArg() || !F.arg_empty() || !F.getReturnType()->isVoidTy() ||
        !Name.consume_front("__ubsan_handle_") || !Name.consume_back("_minimal_abort")) return false;
    return StringSwitch<bool>(Name)
        .Cases({"add_overflow", "sub_overflow", "mul_overflow", "negate_overflow",
                "divrem_overflow", "shift_out_of_bounds", "out_of_bounds", "local_out_of_bounds",
                "type_mismatch", "alignment_assumption", "pointer_overflow", "float_cast_overflow",
                "load_invalid_value", "invalid_builtin", "vla_bound_not_positive",
                "nonnull_arg", "nonnull_return", "function_type_mismatch"}, true)
        .Default(false);
}

bool sanitizerAccessWidth(StringRef Width) {
    return StringSwitch<bool>(Width).Cases({"1", "2", "4", "8", "16"}, true).Default(false);
}

StringRef asanContract(StringRef Name) {
    if (Name == "handle_no_return") return "v";
    if (Name == "memset") return "ppiq";
    if (Name == "memcpy" || Name == "memmove") return "pppq";
    if (Name.consume_front("set_shadow_"))
        return StringSwitch<StringRef>(Name)
            .Cases({"00", "01", "02", "03", "04", "05", "06", "07", "f1", "f2", "f3", "f5", "f8"}, "vqq")
            .Default("");
    if (Name.consume_front("stack_malloc_always_") || Name.consume_front("stack_malloc_"))
        return StringSwitch<StringRef>(Name).Cases({"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10"}, "qq").Default("");
    if (Name.consume_front("stack_free_"))
        return StringSwitch<StringRef>(Name).Cases({"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10"}, "vqq").Default("");
    Name.consume_front("report_");
    if (!(Name.consume_front("load") || Name.consume_front("store"))) return "";
    if (Name == "N" || Name == "_n") return "vqq";
    return sanitizerAccessWidth(Name) ? "vq" : "";
}

bool tsanAtomicContract(const Function &F, StringRef Name) {
    const auto [Width, Operation] = Name.split('_');
    unsigned Bits = StringSwitch<unsigned>(Width)
        .Case("8", 8).Case("16", 16).Case("32", 32).Case("64", 64).Case("128", 128).Default(0);
    if (Bits == 0U || !llam::scalarCABI(F)) return false;
    LLVMContext &C = F.getContext();
    Type *Value = IntegerType::get(C, Bits);
    Type *Pointer = PointerType::getUnqual(C);
    Type *Order = Type::getInt32Ty(C);
    Type *Void = Type::getVoidTy(C);
    const FunctionType *Expected = nullptr;
    if (Operation == "load") Expected = FunctionType::get(Value, {Pointer, Order}, false);
    else if (Operation == "store") Expected = FunctionType::get(Void, {Pointer, Value, Order}, false);
    else if (Operation == "compare_exchange_val")
        Expected = FunctionType::get(Value, {Pointer, Value, Value, Order, Order}, false);
    else if (StringSwitch<bool>(Operation)
             .Cases({"exchange", "fetch_add", "fetch_sub", "fetch_and", "fetch_or", "fetch_xor", "fetch_nand"}, true)
             .Default(false))
        Expected = FunctionType::get(Value, {Pointer, Value, Order}, false);
    return F.getFunctionType() == Expected;
}

StringRef tsanContract(StringRef Name) {
    if (Name == "func_entry" || Name == "vptr_read") return "vp";
    if (Name == "func_exit") return "v";
    if (Name == "vptr_update") return "vpp";
    if (Name == "atomic_thread_fence" || Name == "atomic_signal_fence") return "vi";
    if (Name == "read_range" || Name == "write_range") return "vpq";
    if (Name == "memcpy" || Name == "memmove") return "pppq";
    if (Name == "memset") return "ppiq";
    Name.consume_front("unaligned_");
    Name.consume_front("volatile_");
    if (!(Name.consume_front("read_write") || Name.consume_front("read") || Name.consume_front("write")))
        return "";
    return sanitizerAccessWidth(Name) ? "vp" : "";
}

// Compiler-rt callbacks execute under the native guard, outside the set of
// capturable PCs. Check the exact generated call ABI before granting an effect.
bool sanitizerCallback(const Function &F) {
    if (!F.isDeclaration()) return false;
    StringRef Name = F.getName();
    if (Name.consume_front("__asan_")) {
        StringRef Signature = asanContract(Name);
        return !Signature.empty() && llam::matchesContract(F, Signature);
    }
    if (!Name.consume_front("__tsan_")) return false;
    StringRef Signature = tsanContract(Name);
    if (!Signature.empty()) return llam::matchesContract(F, Signature);
    return Name.consume_front("atomic") && tsanAtomicContract(F, Name);
}

bool sanitizerStartup(const Function &F) {
    // These compiler-rt initializers must run before managed task admission.
    // The usual final-machine call contract still refuses calls to them in G.
    return F.hasLocalLinkage() && F.arg_empty() && F.getReturnType()->isVoidTy() &&
        (F.getName() == "asan.module_ctor" || F.getName() == "asan.module_dtor" ||
         F.getName() == "tsan.module_ctor");
}

unsigned declaredEffect(const Function &F,
                        const DenseMap<const Function *, std::string> &Annotations,
                        const TargetLibraryInfo &TLI) {
    if (F.isVarArg() || F.getCallingConv() != CallingConv::C || F.getAddressSpace() != 0U ||
        F.hasFnAttribute(Attribute::ReturnsTwice) || F.hasFnAttribute(Attribute::Naked) ||
        F.hasFnAttribute(Attribute::Convergent)) return LLAM_LLPM2_EFFECT_UNKNOWN;
    auto It = Annotations.find(&F);
    StringRef Annotation = It == Annotations.end() ? StringRef() : StringRef(It->second);
    if (Annotation.contains("llam-foreign-fast;")) return LLAM_LLPM2_EFFECT_FOREIGN_FAST;
    if (Annotation.contains("llam-foreign-blocking;")) return LLAM_LLPM2_EFFECT_FOREIGN_BLOCKING;
    if (Annotation.contains("llam-native-affine;")) return LLAM_LLPM2_EFFECT_NATIVE_AFFINE;
    if (const llam::RuntimeContract *Contract = llam::runtimeContract(F)) return Contract->Effect;
    if (fatalUBSanHandler(F)) return LLAM_LLPM2_EFFECT_FOREIGN_FAST;
    if (sanitizerCallback(F)) return LLAM_LLPM2_EFFECT_FOREIGN_FAST;
    // The SDK contract and LLVM's target libc model must agree on both the
    // symbol and its ABI. A familiar spelling alone never grants an effect.
    LibFunc LibraryFunction;
    if (TLI.getLibFunc(F, LibraryFunction) && TLI.has(LibraryFunction)) {
        StringRef Signature;
        switch (LibraryFunction) {
        case LibFunc_memcpy: case LibFunc_memmove: Signature = "pppq"; break;
        case LibFunc_memset: Signature = "ppiq"; break;
        case LibFunc_memcmp: Signature = "ippq"; break;
        case LibFunc_malloc: Signature = "pq"; break;
        case LibFunc_calloc: Signature = "pqq"; break;
        case LibFunc_realloc: Signature = "ppq"; break;
        case LibFunc_free: Signature = "vp"; break;
        default: break;
        }
        if (!Signature.empty() && llam::matchesContract(F, Signature)) return LLAM_LLPM2_EFFECT_FOREIGN_FAST;
    }
    const Triple &T = F.getParent()->getTargetTriple();
    if (llam::matchesContract(F, "p") &&
        ((F.getName() == "__error" && T.isOSDarwin()) ||
         (F.getName() == "__errno_location" && T.isOSLinux()) ||
         (F.getName() == "_errno" && T.isOSWindows()))) return LLAM_LLPM2_EFFECT_NATIVE_AFFINE;
    return LLAM_LLPM2_EFFECT_UNKNOWN;
}

// LLVM may lower these ordinary C operations to libc after the IR pass. Lower
// nonvolatile memory intrinsics now so the same typed native boundary protects
// both inlined and out-of-line implementations. Volatile/address-space variants
// retain UNKNOWN rather than silently changing their memory semantics.
void lowerMemoryIntrinsics(Module &M) {
    SmallVector<MemIntrinsic *, 16> Memory;
    for (Function &F : M) {
        for (Instruction &I : instructions(F)) {
            auto *MI = dyn_cast<MemIntrinsic>(&I);
            if (MI != nullptr && (MI->getIntrinsicID() == Intrinsic::memcpy ||
                    MI->getIntrinsicID() == Intrinsic::memmove || MI->getIntrinsicID() == Intrinsic::memset)) {
                Memory.push_back(MI);
            }
        }
    }
    LLVMContext &C = M.getContext();
    Type *Pointer = PointerType::getUnqual(C);
    Type *Size = Type::getInt64Ty(C);
    for (MemIntrinsic *MI : Memory) {
        if (MI->isVolatile() || MI->getDestAddressSpace() != 0U ||
            MI->getLength()->getType()->getIntegerBitWidth() > 64U) continue;
        auto *Transfer = dyn_cast<MemTransferInst>(MI);
        if (Transfer != nullptr && Transfer->getSourceAddressSpace() != 0U) continue;
        bool Set = isa<MemSetInst>(MI);
        StringRef Name = Set ? "memset" : (isa<MemMoveInst>(MI) ? "memmove" : "memcpy");
        FunctionType *Type = FunctionType::get(Pointer, {Pointer, Set ? Type::getInt32Ty(C) : Pointer, Size}, false);
        Function *Existing = M.getFunction(Name);
        if (Existing != nullptr && (!Existing->isDeclaration() || Existing->getFunctionType() != Type ||
                                    !llam::scalarCABI(*Existing))) continue;
        FunctionCallee Target = M.getOrInsertFunction(Name, Type);
        IRBuilder<> B(MI);
        if (const auto *Length = dyn_cast<ConstantInt>(MI->getLength())) {
            if (Length->isZero()) {
                MI->eraseFromParent();
                continue;
            }
        } else {
            // LLVM's zero-length intrinsic accepts even null/poison pointers;
            // preserve that no-access case without calling a C library routine.
            Value *Nonempty = B.CreateICmpNE(MI->getLength(), ConstantInt::get(MI->getLength()->getType(), 0));
            B.SetInsertPoint(SplitBlockAndInsertIfThen(Nonempty, MI, false));
        }
        Value *Input = Set ? B.CreateZExt(cast<MemSetInst>(MI)->getValue(), B.getInt32Ty())
                          : Transfer->getRawSource();
        CallInst *Call = B.CreateCall(Target, {MI->getRawDest(), Input, B.CreateZExtOrTrunc(MI->getLength(), Size)});
        Call->setDebugLoc(MI->getDebugLoc());
        MI->eraseFromParent();
    }
}

void lowerMemoryPatterns(Module &M) {
    SmallVector<MemSetPatternInst *, 8> Patterns;
    for (Function &F : M) {
        for (Instruction &I : instructions(F)) {
            auto *Pattern = dyn_cast<MemSetPatternInst>(&I);
            if (Pattern != nullptr && Pattern->getDestAddressSpace() == 0U &&
                !M.getDataLayout().getTypeStoreSize(Pattern->getValue()->getType()).isScalable()) {
                Patterns.push_back(Pattern);
            }
        }
    }
    for (MemSetPatternInst *Pattern : Patterns) {
        // Do not leave late target lowering free to introduce a libc call.
        // The element-wise expansion preserves alignment and volatile stores.
        expandMemSetPatternAsLoop(Pattern);
        Pattern->eraseFromParent();
    }
}

bool qualifiedIntrinsic(const Function &F) {
    switch (F.getIntrinsicID()) {
    case Intrinsic::sadd_with_overflow:
    case Intrinsic::uadd_with_overflow:
    case Intrinsic::ssub_with_overflow:
    case Intrinsic::usub_with_overflow:
    case Intrinsic::smul_with_overflow:
    case Intrinsic::umul_with_overflow:
    case Intrinsic::fshl:
    case Intrinsic::fshr:
    case Intrinsic::fabs:
    case Intrinsic::bswap:
    case Intrinsic::scmp:
    case Intrinsic::ucmp:
    case Intrinsic::ubsantrap:
    case Intrinsic::returnaddress:
    case Intrinsic::experimental_cttz_elts:
    case Intrinsic::experimental_vector_match:
    case Intrinsic::experimental_vector_extract_last_active:
        return true;
    default:
        break;
    }
    StringRef Name = F.getName();
    return Name.starts_with("llvm.dbg.") || Name.starts_with("llvm.lifetime.") ||
           Name == "llvm.assume" || Name.starts_with("llvm.fmuladd.") ||
           Name.starts_with("llvm.threadlocal.address.") || Name.starts_with("llvm.fma.") ||
           Name.starts_with("llvm.sqrt.") || Name.starts_with("llvm.smax.") ||
           Name.starts_with("llvm.smin.") || Name.starts_with("llvm.umax.") ||
           Name.starts_with("llvm.umin.") || Name.starts_with("llvm.uadd.sat.") ||
           Name.starts_with("llvm.usub.sat.") || Name.starts_with("llvm.sadd.sat.") ||
           Name.starts_with("llvm.ssub.sat.") || Name.starts_with("llvm.vector.reduce.") ||
           Name.starts_with("llvm.abs.") || Name.starts_with("llvm.ctpop.") ||
           Name.starts_with("llvm.ctlz.") || Name.starts_with("llvm.cttz.");
}

void requireVerifiableCodegen(Module &M) {
    for (Function &F : M) {
        if (!F.hasFnAttribute("llam.managed.class")) continue;
        // Run these restrictions after IR optimization. Data lookup tables
        // and recursion already reduced to loops need ordinary code only.
        F.addFnAttr("no-jump-tables", "true");
        F.addFnAttr("disable-tail-calls", "true");
    }
}

unsigned localEffects(Function &F,
                      const DenseMap<const Function *, std::string> &Annotations,
                      const TargetLibraryInfo &TLI, std::string &Reason) {
    unsigned Effects = Managed;
    auto Reject = [&](const Twine &Message) {
        if ((Effects & Unknown) == 0U) Reason = Message.str();
        Effects |= Unknown;
    };
    if (F.isVarArg() || F.getCallingConv() != CallingConv::C || F.hasPersonalityFn() ||
        F.hasFnAttribute(Attribute::Naked) || F.hasFnAttribute(Attribute::ReturnsTwice) ||
        F.hasFnAttribute(Attribute::Convergent)) Reject("function ABI or attributes");
    auto It = Annotations.find(&F);
    if (It != Annotations.end()) {
        StringRef A(It->second);
        if (A.contains("llam-legacy;")) Reject("legacy entry");
        if (A.contains("llam-native-affine;")) Effects |= Affine;
        if (A.contains("llam-no-preempt;")) Reject("non-preemptible entry");
    }
    for (Instruction &I : instructions(F)) {
        if (isa<InvokeInst>(I) || isa<CallBrInst>(I) || isa<IndirectBrInst>(I) ||
            isa<ResumeInst>(I) || I.isEHPad()) Reject(Twine("instruction ") + I.getOpcodeName());
        if (const auto *A = dyn_cast<AllocaInst>(&I)) {
            if (!A->isStaticAlloca()) Reject("dynamic stack allocation");
        }
        for (const Use &Operand : I.operands()) {
            if (referencesTLS(Operand.get())) Effects |= Affine;
        }
        const auto *Call = dyn_cast<CallBase>(&I);
        if (Call == nullptr) continue;
        if (Call->isInlineAsm() || Call->isMustTailCall()) {
            Reject("inline assembly or musttail call");
            continue;
        }
        const Function *Callee = Call->getCalledFunction();
        if (Callee == nullptr) {
            // Unannotated native function pointers do not acquire managed effects
            // merely because their C signatures happen to match.
            Reject("call without a finite managed target");
        } else if (!llam::managedCallMatches(*Call, *Callee)) {
            Reject(Twine("call ABI for ") + Callee->getName());
        } else if (Callee->isIntrinsic()) {
            if (!qualifiedIntrinsic(*Callee)) {
                Reject(Twine("intrinsic ") + Callee->getName());
            }
        } else if (Callee->isDeclaration()) {
            unsigned Effect = Callee->hasFnAttribute("llam.managed.declaration")
                ? LLAM_LLPM2_EFFECT_MANAGED : declaredEffect(*Callee, Annotations, TLI);
            // Typed blocking adapters are emitted by the SDK; an annotation on
            // an arbitrary native declaration cannot make an inline call park.
            if (Effect == LLAM_LLPM2_EFFECT_FOREIGN_BLOCKING) {
                Reject(Twine("native declaration ") + Callee->getName());
            } else {
                Effects |= 1U << Effect;
            }
        }
    }
    return Effects;
}

bool normalizePrivateCallingConvention(Function &F) {
    if (!F.hasLocalLinkage() || F.getCallingConv() != CallingConv::Fast || F.hasAddressTaken())
        return false;
    F.setCallingConv(CallingConv::C);
    for (User *U : F.users()) {
        if (auto *Call = dyn_cast<CallBase>(U)) Call->setCallingConv(CallingConv::C);
    }
    return true;
}

class ManagedABIPass : public PassInfoMixin<ManagedABIPass> {
public:
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        bool Changed = false;
        for (Function &F : M) Changed |= normalizePrivateCallingConvention(F);
        return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
    }
};

class ManagedPass : public PassInfoMixin<ManagedPass> {
public:
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        llam::rejectRetiredBSDTarget(M.getTargetTriple());
        const bool Required = std::getenv("LLAM_MANAGED_REQUIRED") != nullptr;
        lowerManagedTargetMarkers(M, "__llam_managed_target", false);
        lowerManagedTargetMarkers(M, "__llam_managed_import", true);
        lowerFiniteIndirectCalls(M);
        lowerMemoryIntrinsics(M);
        lowerMemoryPatterns(M);
        TargetLibraryInfoImpl LibraryModel(M.getTargetTriple());
        TargetLibraryInfo TLI(LibraryModel);
        auto Annotations = annotations(M);
        SmallVector<Function *, 32> Functions;
        DenseMap<Function *, unsigned> Effects;
        DenseMap<Function *, std::string> UnknownReasons;
        MD5 Digest;
        std::string IR;
        raw_string_ostream IRStream(IR);
        M.print(IRStream, nullptr);
        Digest.update(IR);
        MD5::MD5Result Sum;
        Digest.final(Sum);
        SmallString<32> BuildId;
        MD5::stringifyResult(Sum, BuildId);
        for (Function &F : M) {
            if (F.getName().starts_with("__llam_import."))
                F.addFnAttr("llam.managed.build", BuildId);
            if (F.isDeclaration() || F.getName().starts_with("__llam_") || sanitizerStartup(F) ||
                F.getName() == "llam_managed_native_enter" || F.getName() == "llam_managed_native_leave") continue;
            // LLVM may choose fastcc for a nonescaping C helper before this
            // final IR pass. Normalize that private ABI and all of its direct
            // callers together; no native function-pointer contract is changed.
            normalizePrivateCallingConvention(F);
            Functions.push_back(&F);
            std::string Reason;
            Effects[&F] = localEffects(F, Annotations, TLI, Reason);
            if (!Reason.empty()) UnknownReasons[&F] = (F.getName() + ": " + Reason).str();
        }
        bool Changed;
        do {
            Changed = false;
            for (Function *F : Functions) {
                unsigned E = Effects[F];
                for (Instruction &I : instructions(F)) {
                    const auto *Call = dyn_cast<CallBase>(&I);
                    if (Call == nullptr) continue;
                    Function *Callee = Call->getCalledFunction();
                    auto It = Effects.find(Callee);
                    if (It == Effects.end()) continue;
                    if ((E & Unknown) == 0U && (It->second & Unknown) != 0U) {
                        std::string Reason = UnknownReasons.lookup(Callee);
                        UnknownReasons[F] = std::move(Reason);
                    }
                    E |= It->second;
                }
                Changed |= E != Effects[F];
                Effects[F] = E;
            }
        } while (Changed);

        LLVMContext &C = M.getContext();
        for (StringRef Name : {"llam_managed_native_enter", "llam_managed_native_leave"}) {
            const Function *Guard = M.getFunction(Name);
            if (Guard != nullptr && !llam::matchesContract(*Guard, "v")) {
                report_fatal_error(Twine("LLAM native guard ABI is unqualified: ") + Name);
            }
        }
        FunctionCallee Enter = M.getOrInsertFunction("llam_managed_native_enter",
                                                    FunctionType::get(Type::getVoidTy(C), false));
        FunctionCallee Leave = M.getOrInsertFunction("llam_managed_native_leave",
                                                    FunctionType::get(Type::getVoidTy(C), false));
        bool HasManaged = false;
        for (Function *F : Functions) HasManaged |= (Effects[F] & Unknown) == 0U;
        StructType *BindingType = StructType::get(C, {PointerType::getUnqual(C), PointerType::getUnqual(C)});
        GlobalVariable *Bindings = nullptr;
        if (HasManaged) {
            Constant *Initializer = ConstantStruct::get(BindingType,
                {cast<Constant>(Enter.getCallee()), cast<Constant>(Leave.getCallee())});
            Bindings = new GlobalVariable(M, BindingType, true, GlobalValue::InternalLinkage,
                Initializer, "__llam_guard_bindings_" + BuildId);
            Bindings->setExternallyInitialized(true);
            Bindings->setAlignment(Align(8));
            appendToCompilerUsed(M, {Bindings});
        }
        auto EmitGuard = [&](IRBuilder<> &B, unsigned Index) {
            if (Bindings == nullptr) report_fatal_error("LLAM missing native guard bindings");
            Value *Slot = B.CreateStructGEP(BindingType, Bindings, Index);
            LoadInst *Pointer = B.CreateLoad(PointerType::getUnqual(C), Slot);
            Pointer->setVolatile(true);
            B.CreateCall(FunctionType::get(Type::getVoidTy(C), false), Pointer);
        };
        DenseMap<Function *, Function *> Bodies;
        for (Function *Body : Functions) {
            const unsigned E = Effects[Body];
            const bool HadAddressTaken = Body->hasAddressTaken();
            auto A = Annotations.find(Body);
            bool ExplicitLegacy = A != Annotations.end() &&
                StringRef(A->second).contains("llam-legacy;");
            bool Export = A != Annotations.end() &&
                StringRef(A->second).contains("llam-managed-export;");
            if (Export && (!crossImageTarget(M) || (E & (Unknown | Affine)) != 0U ||
                Body->getLinkage() != GlobalValue::ExternalLinkage || !llam::scalarCABI(*Body))) {
                report_fatal_error("LLAM cross-image exports require an externally visible portable C definition");
            }
            if ((E & Unknown) != 0U && Required && !ExplicitLegacy) {
                report_fatal_error(Twine("LLAM managed effect/ABI is unqualified: ") + Body->getName() +
                                   " (" + UnknownReasons.lookup(Body) + ")");
            }
            Body->addFnAttr("llam.managed.class", (E & Unknown) != 0U ? "0" : ((E & Affine) != 0U ? "2" : "1"));
            Body->addFnAttr("llam.managed.effects", std::to_string(E));
            Body->addFnAttr("llam.managed.type", std::to_string(managedTypeIdentity(*Body)));
            Body->addFnAttr("llam.managed.build", BuildId);
            if (M.getTargetTriple().isOSBinFormatELF()) {
                // ELF cannot encode read-only PREL64 metadata relocations to
                // preemptible exported symbols. A hidden same-address identity
                // anchors this definition without changing its native export or
                // the ordinary linker's interposition rules.
                bool SharedIdentity = Body->getLinkage() == GlobalValue::ExternalLinkage;
                std::string IdentityName = ("__llam_native_identity." + Body->getName()).str();
                if (!SharedIdentity) IdentityName += "." + BuildId.str().str();
                if (M.getNamedValue(IdentityName) != nullptr) report_fatal_error("LLAM native identity symbol is reserved");
                GlobalAlias *Identity = GlobalAlias::create(Body->getValueType(), Body->getAddressSpace(),
                    SharedIdentity ? GlobalValue::ExternalLinkage : GlobalValue::InternalLinkage,
                    IdentityName, Body, &M);
                if (SharedIdentity) Identity->setVisibility(GlobalValue::HiddenVisibility);
                Body->addFnAttr("llam.managed.identity", IdentityName);
                appendToCompilerUsed(M, {Identity});
            }
            if (Bindings != nullptr) Body->addFnAttr("llam.managed.bindings", Bindings->getName());
            if ((E & Unknown) != 0U) {
                Body->addFnAttr("llam.managed.native", Body->getName());
                continue;
            }
            if (Body->hasLocalLinkage() && !HadAddressTaken) {
                // Nonescaping helpers have no native entry contract. Keep one
                // body instead of retaining an otherwise dead guard thunk.
                Body->addFnAttr("llam.managed.flags", "1");
                Body->addFnAttr("llam.managed.native", Body->getName());
                Body->addFnAttr(Attribute::NoInline);
                continue;
            }
            std::string Name = Body->getName().str();
            Body->setName(Name + ".llam.body");
            Function *Native = Function::Create(Body->getFunctionType(), Body->getLinkage(),
                                                Body->getAddressSpace(), Name, &M);
            Native->setCallingConv(Body->getCallingConv());
            Native->setVisibility(Body->getVisibility());
            Native->setDLLStorageClass(Body->getDLLStorageClass());
            Native->setAttributes(Body->getAttributes());
            // Native wrappers have observable domain transitions even when the
            // original function was inferred pure, nonrecursive or nonblocking.
            Native->setMemoryEffects(MemoryEffects::unknown());
            for (Attribute::AttrKind Kind : {Attribute::NoFree, Attribute::NoSync,
                    Attribute::WillReturn, Attribute::Speculatable, Attribute::NoRecurse,
                    Attribute::MustProgress, Attribute::NoCallback}) Native->removeFnAttr(Kind);
            Native->removeFnAttr("llam.managed.class");
            Native->removeFnAttr("llam.managed.effects");
            Native->removeFnAttr("llam.managed.type");
            Native->removeFnAttr("llam.managed.build");
            Native->addFnAttr(Attribute::NoInline);
            appendToCompilerUsed(M, {Native});
            Body->replaceAllUsesWith(Native);
            bool CrossTranslationUnit = Body->getLinkage() == GlobalValue::ExternalLinkage;
            Body->setLinkage(CrossTranslationUnit ? GlobalValue::ExternalLinkage : GlobalValue::InternalLinkage);
            Body->setVisibility(CrossTranslationUnit ? GlobalValue::HiddenVisibility : GlobalValue::DefaultVisibility);
            Body->setDLLStorageClass(GlobalValue::DefaultStorageClass);
            Body->setComdat(nullptr);
            Body->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
            Body->addFnAttr(Attribute::NoInline);
            Body->addFnAttr("llam.managed.native", Name);
            if (Export) {
                std::string ExportName = managedExportName(*Native);
                if (M.getNamedValue(ExportName) != nullptr) report_fatal_error("LLAM managed export name is reserved");
                GlobalAlias *Alias = GlobalAlias::create(Body->getValueType(), Body->getAddressSpace(),
                    GlobalValue::ExternalLinkage, ExportName, Body, &M);
                Alias->setVisibility(GlobalValue::DefaultVisibility);
                if (M.getTargetTriple().isOSWindows()) Alias->setDLLStorageClass(GlobalValue::DLLExportStorageClass);
                appendToCompilerUsed(M, {Alias});
            }
            Bodies[Native] = Body;
        }
        for (const auto &[Native, Body] : Bodies) {
            IRBuilder<> B(BasicBlock::Create(C, "native.entry", Native));
            EmitGuard(B, 0U);
            SmallVector<Value *, 8> Args;
            for (Argument &Arg : Native->args()) Args.push_back(&Arg);
            CallInst *Call = B.CreateCall(Body, Args);
            Call->setCallingConv(Body->getCallingConv());
            Call->setAttributes(Body->getAttributes());
            Call->setTailCallKind(CallInst::TCK_NoTail);
            if (Body->hasFnAttribute(Attribute::NoReturn)) {
                B.CreateUnreachable();
                continue;
            }
            EmitGuard(B, 1U);
            if (Native->getReturnType()->isVoidTy()) B.CreateRetVoid();
            else B.CreateRet(Call);
        }
        for (Function *F : Functions) {
            if ((Effects[F] & Unknown) != 0U) continue;
            for (Instruction &I : instructions(F)) {
                auto *Call = dyn_cast<CallBase>(&I);
                if (Call == nullptr) continue;
                auto It = Bodies.find(Call->getCalledFunction());
                if (It != Bodies.end()) Call->setCalledFunction(It->second);
                // Retain an actual return boundary for native domain and P
                // ownership validation. Late codegen must not form tail calls.
                if (auto *CI = dyn_cast<CallInst>(Call)) CI->setTailCallKind(CallInst::TCK_NoTail);
            }
        }
        DenseMap<Function *, Function *> ForeignBridges;
        for (Function *F : Functions) {
            if ((Effects[F] & Unknown) != 0U) continue;
            SmallVector<CallInst *, 8> ForeignCalls;
            for (Instruction &I : instructions(F)) {
                auto *Call = dyn_cast<CallInst>(&I);
                if (Call == nullptr) continue;
                Function *Target = Call->getCalledFunction();
                if (Target != nullptr && Target->isDeclaration() && !Target->isIntrinsic() &&
                    !Target->hasFnAttribute("llam.managed.declaration")) {
                    ForeignCalls.push_back(Call);
                }
            }
            for (CallInst *Call : ForeignCalls) {
                Function *Target = Call->getCalledFunction();
                unsigned Effect = declaredEffect(*Target, Annotations, TLI);
                const bool Sanitizer = sanitizerCallback(*Target);
                const bool FatalReport = Sanitizer && Target->getName().starts_with("__asan_report_");
                Function *&Bridge = ForeignBridges[Target];
                if (Bridge == nullptr) {
                    Bridge = Function::Create(Target->getFunctionType(), GlobalValue::InternalLinkage,
                        Target->getAddressSpace(), "__llam.bridge." + Target->getName(), &M);
                    Bridge->setCallingConv(Target->getCallingConv());
                    Bridge->setAttributes(Target->getAttributes());
                    Bridge->setMemoryEffects(MemoryEffects::unknown());
                    for (Attribute::AttrKind Kind : {Attribute::NoFree, Attribute::NoSync,
                            Attribute::WillReturn, Attribute::Speculatable, Attribute::NoRecurse,
                            Attribute::MustProgress, Attribute::NoCallback}) Bridge->removeFnAttr(Kind);
                    Bridge->addFnAttr(Attribute::NoInline);
                    if (FatalReport) Bridge->addFnAttr(Attribute::NoReturn);
                    Bridge->addFnAttr("llam.foreign.effect", std::to_string(Effect));
                    Bridge->addFnAttr("llam.managed.class", "0");
                    bool NativeDomain = llam::runtimeContract(*Target) == nullptr;
                    Bridge->addFnAttr("llam.managed.flags", NativeDomain ? "9" : "17");
                    Bridge->addFnAttr("llam.managed.effects", std::to_string(1U << Effect));
                    Bridge->addFnAttr("llam.managed.type", std::to_string(managedTypeIdentity(*Target)));
                    Bridge->addFnAttr("llam.managed.build", BuildId);
                    Bridge->addFnAttr("llam.managed.native", Bridge->getName());
                    if (NativeDomain) Bridge->addFnAttr("llam.managed.bindings", Bindings->getName());
                    IRBuilder<> B(BasicBlock::Create(C, "foreign.entry", Bridge));
                    if (NativeDomain) EmitGuard(B, 0U);
                    SmallVector<Value *, 8> Args;
                    for (Argument &Arg : Bridge->args()) Args.push_back(&Arg);
                    Value *CallTarget = Target;
                    if (!NativeDomain) {
                        const llam::RuntimeContract *Contract = llam::runtimeContract(*Target);
                        if (Contract == nullptr) report_fatal_error("LLAM runtime bridge lacks an exact SDK contract");
                        auto *Slot = new GlobalVariable(M, PointerType::getUnqual(C), true,
                            GlobalValue::InternalLinkage, Target,
                            "__llam_runtime_binding_" + std::to_string(Contract->ID) + "_" + BuildId);
                        Slot->setExternallyInitialized(true);
                        Slot->setAlignment(Align(8));
                        appendToCompilerUsed(M, {Slot});
                        Bridge->addFnAttr("llam.runtime.binding", Slot->getName());
                        Bridge->addFnAttr("llam.runtime.contract", std::to_string(Contract->ID));
                        LoadInst *Pointer = B.CreateLoad(PointerType::getUnqual(C), Slot);
                        Pointer->setVolatile(true);
                        CallTarget = Pointer;
                    }
                    CallInst *Foreign = B.CreateCall(Target->getFunctionType(), CallTarget, Args);
                    Foreign->setCallingConv(Target->getCallingConv());
                    Foreign->setAttributes(Target->getAttributes());
                    Foreign->setTailCallKind(CallInst::TCK_NoTail);
                    if (FatalReport) Foreign->setDoesNotReturn();
                    if (Bridge->doesNotReturn()) {
                        B.CreateUnreachable();
                    } else {
                        if (NativeDomain) EmitGuard(B, 1U);
                        if (Bridge->getReturnType()->isVoidTy()) B.CreateRetVoid();
                        else B.CreateRet(Foreign);
                    }
                }
                if (FatalReport) Call->setDoesNotReturn();
                Call->setCalledFunction(Bridge);
                F->setMemoryEffects(MemoryEffects::unknown());
                F->removeFnAttr(Attribute::NoSync);
            }
        }
        DenseMap<GlobalVariable *, Function *> TLSBridges;
        for (Function *F : Functions) {
            if ((Effects[F] & Unknown) != 0U || (Effects[F] & Affine) == 0U) continue;
            SmallVector<Instruction *, 32> Original;
            for (Instruction &I : instructions(F)) Original.push_back(&I);
            for (Instruction *I : Original) {
                IRBuilder<> B(I);
                std::function<Value *(Value *)> Resolve = [&](Value *V) -> Value * {
                    if (auto *Global = dyn_cast<GlobalVariable>(V)) {
                        if (!Global->isThreadLocal()) return V;
                        if (Global->getAddressSpace() != 0U) {
                            report_fatal_error("LLAM nondefault TLS address space is unqualified");
                        }
                        Function *&Bridge = TLSBridges[Global];
                        if (Bridge == nullptr) {
                            Bridge = Function::Create(FunctionType::get(Global->getType(), false),
                                GlobalValue::InternalLinkage, "__llam.tls." + Global->getName(), &M);
                            Bridge->addFnAttr(Attribute::NoInline);
                            Bridge->addFnAttr("llam.foreign.effect", "4");
                            Bridge->addFnAttr("llam.managed.class", "0");
                            Bridge->addFnAttr("llam.managed.flags", "9");
                            Bridge->addFnAttr("llam.managed.effects", std::to_string(Affine));
                            Bridge->addFnAttr("llam.managed.type", std::to_string(managedTypeIdentity(*Bridge)));
                            Bridge->addFnAttr("llam.managed.build", BuildId);
                            Bridge->addFnAttr("llam.managed.native", Bridge->getName());
                            Bridge->addFnAttr("llam.managed.bindings", Bindings->getName());
                            IRBuilder<> G(BasicBlock::Create(C, "tls.entry", Bridge));
                            EmitGuard(G, 0U);
                            // Keep TLS lowering inside one explicit native call
                            // on every target. ELF may use a direct thread-pointer
                            // instruction instead of a resolver call; an outlined
                            // accessor gives both forms the same guarded witness.
                            Function *Accessor = Function::Create(Bridge->getFunctionType(),
                                GlobalValue::InternalLinkage, "__llam.tls.address." + Global->getName(), &M);
                            Accessor->addFnAttr(Attribute::NoInline);
                            IRBuilder<> A(BasicBlock::Create(C, "tls.address", Accessor));
                            Function *Address = Intrinsic::getOrInsertDeclaration(&M,
                                Intrinsic::threadlocal_address, {Global->getType()});
                            A.CreateRet(A.CreateCall(Address, {Global}));
                            CallInst *Pointer = G.CreateCall(Accessor);
                            Pointer->setTailCallKind(CallInst::TCK_NoTail);
                            EmitGuard(G, 1U);
                            G.CreateRet(Pointer);
                        }
                        return B.CreateCall(Bridge);
                    }
                    if (auto *Expr = dyn_cast<ConstantExpr>(V)) {
                        if (!referencesTLS(Expr)) return V;
                        Instruction *Expanded = Expr->getAsInstruction();
                        B.Insert(Expanded);
                        for (Use &Operand : Expanded->operands()) Operand.set(Resolve(Operand.get()));
                        return Expanded;
                    }
                    return V;
                };
                if (auto *Intrinsic = dyn_cast<IntrinsicInst>(I)) {
                    if (Intrinsic->getIntrinsicID() == Intrinsic::threadlocal_address) {
                        Value *Pointer = Resolve(Intrinsic->getArgOperand(0));
                        Intrinsic->replaceAllUsesWith(Pointer);
                        Intrinsic->eraseFromParent();
                        continue;
                    }
                }
                for (Use &Operand : I->operands()) {
                    if (auto *Phi = dyn_cast<PHINode>(I)) {
                        B.SetInsertPoint(Phi->getIncomingBlock(Operand)->getTerminator());
                    }
                    if (referencesTLS(Operand.get())) Operand.set(Resolve(Operand.get()));
                }
            }
            F->setMemoryEffects(MemoryEffects::unknown());
            F->removeFnAttr(Attribute::NoSync);
        }
        bool NeedsStackFailure = false;
        for (Function *F : Functions) {
            NeedsStackFailure |= (Effects[F] & Unknown) == 0U &&
                (F->hasFnAttribute(Attribute::StackProtect) ||
                 F->hasFnAttribute(Attribute::StackProtectReq) ||
                 F->hasFnAttribute(Attribute::StackProtectStrong));
        }
        if (NeedsStackFailure) {
            FunctionType *Type = FunctionType::get(Type::getVoidTy(C), false);
            FunctionCallee Fail = M.getOrInsertFunction("__stack_chk_fail", Type);
            Function *Bridge = Function::Create(Type, GlobalValue::InternalLinkage,
                "__llam.bridge.__stack_chk_fail", &M);
            Bridge->addFnAttr(Attribute::NoInline);
            Bridge->addFnAttr(Attribute::NoReturn);
            Bridge->addFnAttr("llam.foreign.effect", "1");
            Bridge->addFnAttr("llam.managed.class", "0");
            Bridge->addFnAttr("llam.managed.flags", "9");
            Bridge->addFnAttr("llam.managed.effects", "2");
            Bridge->addFnAttr("llam.managed.type", std::to_string(managedTypeIdentity(*Bridge)));
            Bridge->addFnAttr("llam.managed.build", BuildId);
            Bridge->addFnAttr("llam.managed.native", Bridge->getName());
            Bridge->addFnAttr("llam.managed.bindings", Bindings->getName());
            appendToCompilerUsed(M, {Bridge});
            IRBuilder<> B(BasicBlock::Create(C, "stack.failure", Bridge));
            EmitGuard(B, 0U);
            B.CreateCall(Fail);
            B.CreateUnreachable();
        }
        requireVerifiableCodegen(M);
        return PreservedAnalyses::none();
    }
};
} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK PassPluginLibraryInfo llvmGetPassPluginInfo() {
    return {LLVM_PLUGIN_API_VERSION, "LLAMManagedIR", LLVM_VERSION_STRING,
        [](PassBuilder &PB) {
            PB.registerOptimizerLastEPCallback(
                [](ModulePassManager &PM, OptimizationLevel, ThinOrFullLTOPhase) {
                    PM.addPass(ManagedPass());
                });
            PB.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &PM, ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "llam-managed-abi") PM.addPass(ManagedABIPass());
                    else if (Name == "llam-managed") PM.addPass(ManagedPass());
                    else return false;
                    return true;
                });
        }};
}
