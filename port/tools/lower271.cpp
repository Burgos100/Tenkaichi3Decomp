// Lower the game's 4-byte pointers (LLVM address space 271, from __ptr32) to plain i32 values.
//
// The PS3's PowerPC backend cannot represent 32-bit pointers in a 64-bit target: with a 32-bit
// pointer data layout it crashes, and with the ppc64 default it reads and writes 8 bytes for every
// __ptr32 value.  The game's memory, however, stores its pointers in 4-byte fields.  This tool
// rewrites the IR so that every address-space-271 value becomes an i32, every load/store of one is a
// 4-byte load/store, and the only 64-bit pointers left are the native ones (address space 0) that the
// port and the C library use.  It runs after irfix.py, before opt and llc.
//
// Usage: lower271 <in.ll> <out.ll>
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <map>
#include <string>

using namespace llvm;

namespace {

LLVMContext *Ctx;
Type *I32;
PointerType *PtrTy;
DenseMap<Type *, Type *> TypeMap;
DenseMap<Value *, Value *> ValueMap;
DenseMap<PHINode *, PHINode *> PhiMap;
SmallVector<Instruction *, 16> Dead;
bool HadError = false;

void error(const Twine &Msg) {
  errs() << "lower271: " << Msg << "\n";
  HadError = true;
}

bool isPtr271(Type *T) {
  return T->isPointerTy() && T->getPointerAddressSpace() == 271;
}

bool contains271(Type *T) {
  if (isPtr271(T))
    return true;
  if (auto *AT = dyn_cast<ArrayType>(T))
    return contains271(AT->getElementType());
  if (auto *VT = dyn_cast<VectorType>(T))
    return contains271(VT->getElementType());
  if (auto *ST = dyn_cast<StructType>(T)) {
    for (Type *F : ST->elements())
      if (contains271(F))
        return true;
  }
  return false;
}

// The type with every address-space-271 pointer replaced by i32.  Identified structures are
// mutated in place (so every use sees the new layout); arrays and literal structures are rebuilt.
Type *lowerType(Type *T) {
  if (isPtr271(T))
    return I32;
  if (auto *AT = dyn_cast<ArrayType>(T)) {
    Type *E = lowerType(AT->getElementType());
    if (E == AT->getElementType())
      return T;
    return ArrayType::get(E, AT->getNumElements());
  }
  if (auto *VT = dyn_cast<VectorType>(T)) {
    Type *E = lowerType(VT->getElementType());
    if (E == VT->getElementType())
      return T;
    return VectorType::get(E, VT->getElementCount());
  }
  if (auto *ST = dyn_cast<StructType>(T)) {
    if (ST->isOpaque())
      return T;
    SmallVector<Type *, 8> Fields;
    bool Changed = false;
    for (Type *F : ST->elements()) {
      Type *NF = lowerType(F);
      Fields.push_back(NF);
      Changed |= (NF != F);
    }
    if (!Changed)
      return T;
    if (ST->isLiteral()) {
      auto It = TypeMap.find(ST);
      if (It != TypeMap.end())
        return It->second;
      StructType *NS = StructType::get(*Ctx, Fields, ST->isPacked());
      TypeMap[ST] = NS;
      return NS;
    }
    ST->setBody(Fields, ST->isPacked());
    return ST;
  }
  return T;
}

Constant *lowerConstant(Constant *C, Type *Want = nullptr);

// A constant with every address-space-271 pointer turned into an i32 constant.  `Want`, when given,
// is the type the caller needs (already lowered).
Constant *lowerConstant(Constant *C, Type *Want) {
  Type *OldTy = C->getType();
  Type *NewTy = Want ? Want : lowerType(OldTy);

  if (auto *Null = dyn_cast<ConstantPointerNull>(C)) {
    if (isPtr271(Null->getType()))
      return ConstantInt::get(I32, 0);
    return C;
  }
  if (isa<ConstantInt>(C) || isa<ConstantFP>(C) || isa<ConstantDataSequential>(C))
    return C;
  if (auto *U = dyn_cast<UndefValue>(C)) {
    if (NewTy != OldTy)
      return UndefValue::get(NewTy);
    return C;
  }
  if (auto *P = dyn_cast<PoisonValue>(C)) {
    if (NewTy != OldTy)
      return PoisonValue::get(NewTy);
    return C;
  }
  if (auto *AZ = dyn_cast<ConstantAggregateZero>(C)) {
    if (NewTy != OldTy)
      return ConstantAggregateZero::get(NewTy);
    return C;
  }
  if (auto *CS = dyn_cast<ConstantStruct>(C)) {
    SmallVector<Constant *, 8> Elts;
    bool Changed = false;
    for (unsigned i = 0; i < CS->getNumOperands(); ++i) {
      Constant *E = lowerConstant(CS->getOperand(i));
      Elts.push_back(E);
      Changed |= (E != CS->getOperand(i));
    }
    if (!Changed && NewTy == OldTy)
      return C;
    auto *ST = dyn_cast<StructType>(NewTy);
    if (!ST) {
      error("constant struct lowered to a non-struct type");
      return C;
    }
    return ConstantStruct::get(ST, Elts);
  }
  if (auto *CA = dyn_cast<ConstantArray>(C)) {
    SmallVector<Constant *, 8> Elts;
    bool Changed = false;
    for (unsigned i = 0; i < CA->getNumOperands(); ++i) {
      Constant *E = lowerConstant(CA->getOperand(i));
      Elts.push_back(E);
      Changed |= (E != CA->getOperand(i));
    }
    if (!Changed && NewTy == OldTy)
      return C;
    auto *AT = dyn_cast<ArrayType>(NewTy);
    if (!AT) {
      error("constant array lowered to a non-array type");
      return C;
    }
    return ConstantArray::get(AT, Elts);
  }
  if (auto *CV = dyn_cast<ConstantVector>(C)) {
    SmallVector<Constant *, 8> Elts;
    bool Changed = false;
    for (unsigned i = 0; i < CV->getNumOperands(); ++i) {
      Constant *E = lowerConstant(CV->getOperand(i));
      Elts.push_back(E);
      Changed |= (E != CV->getOperand(i));
    }
    if (!Changed && NewTy == OldTy)
      return C;
    return ConstantVector::get(Elts);
  }
  if (auto *CE = dyn_cast<ConstantExpr>(C)) {
    unsigned Op = CE->getOpcode();
    if (Op == Instruction::IntToPtr) {
      Constant *Src = lowerConstant(CE->getOperand(0));
      if (isPtr271(CE->getType()))
        return Src;
      return ConstantExpr::getIntToPtr(Src, NewTy);
    }
    if (Op == Instruction::PtrToInt) {
      Constant *Src = lowerConstant(CE->getOperand(0));
      if (isPtr271(CE->getOperand(0)->getType())) {
        if (NewTy == I32)
          return Src;
        if (NewTy->isIntegerTy(64))
          return ConstantExpr::getCast(Instruction::ZExt, Src, NewTy);
        if (NewTy->isIntegerTy())
          return ConstantExpr::getTrunc(Src, NewTy);
      }
      return ConstantExpr::getPtrToInt(Src, NewTy);
    }
    if (Op == Instruction::AddrSpaceCast || Op == Instruction::BitCast) {
      Type *SrcTy = CE->getOperand(0)->getType();
      unsigned SrcAS = SrcTy->isPointerTy() ? SrcTy->getPointerAddressSpace() : 0;
      unsigned DstAS = CE->getType()->isPointerTy() ? CE->getType()->getPointerAddressSpace() : 0;
      Constant *Src = lowerConstant(CE->getOperand(0));
      if (SrcAS == 271 && DstAS == 271)
        return Src;
      if (SrcAS == 271 && DstAS == 0)
        return ConstantExpr::getIntToPtr(Src, NewTy);
      if (SrcAS == 0 && DstAS == 271)
        return ConstantExpr::getPtrToInt(Src, I32);
      return ConstantExpr::getBitCast(Src, NewTy);
    }
    if (Op == Instruction::GetElementPtr) {
      auto *GEP = cast<GEPOperator>(CE);
      Type *SrcTy = GEP->getSourceElementType();
      Type *NewSrcTy = lowerType(SrcTy);
      Constant *Base = lowerConstant(cast<Constant>(GEP->getPointerOperand()));
      unsigned BaseAS = GEP->getPointerOperandType()->getPointerAddressSpace();
      SmallVector<Constant *, 8> Idx;
      for (Value *I : GEP->indices())
        Idx.push_back(cast<Constant>(I));
      if (BaseAS == 271) {
        Constant *BasePtr = ConstantExpr::getIntToPtr(Base, PtrTy);
        Constant *NewGEP = ConstantExpr::getGetElementPtr(NewSrcTy, BasePtr, Idx);
        if (isPtr271(CE->getType()))
          return ConstantExpr::getPtrToInt(NewGEP, I32);
        return NewGEP;
      }
      Constant *NewGEP = ConstantExpr::getGetElementPtr(NewSrcTy, Base, Idx);
      if (isPtr271(CE->getType()))
        return ConstantExpr::getPtrToInt(NewGEP, I32);
      return NewGEP;
    }
    SmallVector<Constant *, 8> Ops;
    bool Changed = false;
    for (Use &U : CE->operands()) {
      Constant *N = lowerConstant(cast<Constant>(U.get()));
      Ops.push_back(N);
      Changed |= (N != U.get());
    }
    if (!Changed)
      return C;
    return CE->getWithOperands(Ops, NewTy);
  }
  return C;
}

Value *toI32(Value *V, IRBuilder<> &B) {
  auto It = ValueMap.find(V);
  if (It != ValueMap.end())
    V = It->second;
  Type *T = V->getType();
  if (T->isIntegerTy(32))
    return V;
  if (isPtr271(T)) {
    if (auto *C = dyn_cast<Constant>(V)) {
      Constant *LC = lowerConstant(C, I32);
      if (LC->getType() == I32)
        return LC;
      return B.CreatePtrToInt(LC, I32);
    }
    // A signature that keeps address space 271 (a typedef'd pointer): its arguments and call
    // results are not lowered values, so truncate them where a 4-byte game pointer is needed.
    if (isa<Argument>(V) || isa<CallBase>(V))
      return B.CreatePtrToInt(V, I32);
    error(Twine("unmapped addrspace(271) value: ") + V->getName());
    return ConstantInt::get(I32, 0);
  }
  if (T->isPointerTy())
    return B.CreatePtrToInt(V, I32);
  if (T->isIntegerTy(64))
    return B.CreateTrunc(V, I32);
  if (T->isIntegerTy(16) || T->isIntegerTy(8))
    return B.CreateZExt(V, I32);
  error(Twine("cannot convert to i32: ") + V->getName());
  return ConstantInt::get(I32, 0);
}

Value *toPtr(Value *V, IRBuilder<> &B, Type *Want = nullptr) {
  auto It = ValueMap.find(V);
  if (It != ValueMap.end())
    V = It->second;
  Type *Dst = Want ? Want : PtrTy;
  Type *T = V->getType();
  if (T == Dst)
    return V;
  if (T->isPointerTy() && T->getPointerAddressSpace() == 0) {
    if (Dst->isPointerTy() && Dst->getPointerAddressSpace() == 0)
      return V;
    // A native pointer becoming a 4-byte game pointer: all game addresses are below 4 GB.
    V = B.CreatePtrToInt(V, I32);
  } else if (isPtr271(T)) {
    V = toI32(V, B);
  }
  if (V->getType()->isIntegerTy(32) || V->getType()->isIntegerTy(64))
    return B.CreateIntToPtr(V, Dst);
  error(Twine("cannot convert to ptr: ") + V->getName());
  return ConstantPointerNull::get(cast<PointerType>(Dst));
}

// A value of the lowered type `Want` (i32, ptr, or an aggregate).
Value *lowerValue(Value *V, Type *Want, IRBuilder<> &B) {
  auto It = ValueMap.find(V);
  if (It != ValueMap.end())
    V = It->second;
  if (V->getType() == Want)
    return V;
  if (Want->isIntegerTy(32))
    return toI32(V, B);
  if (Want->isPointerTy())
    return toPtr(V, B, Want);
  if (Want->isIntegerTy() && V->getType()->isIntegerTy()) {
    // A game address widened by ptrtoint; zero-extension (the addresses are unsigned).
    if (Want->getIntegerBitWidth() > V->getType()->getIntegerBitWidth())
      return B.CreateZExt(V, Want);
    return B.CreateTrunc(V, Want);
  }
  if (auto *C = dyn_cast<Constant>(V))
    return lowerConstant(C, Want);
  error(Twine("cannot lower aggregate value: ") + V->getName());
  return V;
}

void lowerInstruction(Instruction *I, IRBuilder<> &B);

void lowerAlloca(AllocaInst *AI, IRBuilder<> &B) {
  Type *OldTy = AI->getAllocatedType();
  Type *NewTy = lowerType(OldTy);
  if (NewTy == OldTy)
    return;
  AllocaInst *NewAI = B.CreateAlloca(NewTy, AI->getArraySize(), AI->getName());
  NewAI->setAlignment(AI->getAlign());
  NewAI->setUsedWithInAlloca(AI->isUsedWithInAlloca());
  NewAI->setSwiftError(AI->isSwiftError());
  AI->replaceAllUsesWith(NewAI);
  Dead.push_back(AI);
}

void lowerLoad(LoadInst *LI, IRBuilder<> &B) {
  Type *OldTy = LI->getType();
  Type *NewTy = lowerType(OldTy);
  bool Ptr271 = isPtr271(LI->getPointerOperandType());
  if (NewTy == OldTy && !Ptr271)
    return;
  Value *Ptr = Ptr271 ? toPtr(LI->getPointerOperand(), B) : LI->getPointerOperand();
  LoadInst *NewLI = B.CreateLoad(NewTy, Ptr, LI->isVolatile());
  NewLI->setAlignment(LI->getAlign());
  if (LI->isAtomic())
    NewLI->setAtomic(LI->getOrdering(), LI->getSyncScopeID());
  if (NewTy == OldTy) {
    LI->replaceAllUsesWith(NewLI);
  } else if (isPtr271(OldTy)) {
    ValueMap[LI] = NewLI;
  } else {
    error(Twine("load of a changed aggregate: ") + LI->getName());
    LI->replaceAllUsesWith(NewLI);
  }
  Dead.push_back(LI);
}

void lowerStore(StoreInst *SI, IRBuilder<> &B) {
  Value *Val = SI->getValueOperand();
  Type *OldTy = Val->getType();
  Type *NewTy = lowerType(OldTy);
  bool Ptr271 = isPtr271(SI->getPointerOperandType());
  if (NewTy == OldTy && !Ptr271)
    return;
  Value *NewVal = lowerValue(Val, NewTy, B);
  Value *Ptr = Ptr271 ? toPtr(SI->getPointerOperand(), B) : SI->getPointerOperand();
  StoreInst *NewSI = B.CreateStore(NewVal, Ptr, SI->isVolatile());
  NewSI->setAlignment(SI->getAlign());
  if (SI->isAtomic())
    NewSI->setAtomic(SI->getOrdering(), SI->getSyncScopeID());
  Dead.push_back(SI);
}

void lowerGEP(GetElementPtrInst *GEP, IRBuilder<> &B) {
  Type *SrcTy = GEP->getSourceElementType();
  Type *NewSrcTy = lowerType(SrcTy);
  bool Base271 = isPtr271(GEP->getPointerOperandType());
  bool Res271 = isPtr271(GEP->getType());
  if (!Base271 && !Res271 && NewSrcTy == SrcTy)
    return;
  SmallVector<Value *, 8> Idx(GEP->idx_begin(), GEP->idx_end());
  Value *Base = Base271 ? B.CreateIntToPtr(toI32(GEP->getPointerOperand(), B), PtrTy)
                        : GEP->getPointerOperand();
  Value *NewGEP = B.CreateGEP(NewSrcTy, Base, Idx);
  if (auto *NG = dyn_cast<GetElementPtrInst>(NewGEP))
    NG->setNoWrapFlags(GEP->getNoWrapFlags());
  if (Res271) {
    Value *Res = B.CreatePtrToInt(NewGEP, I32);
    ValueMap[GEP] = Res;
  } else {
    GEP->replaceAllUsesWith(NewGEP);
  }
  Dead.push_back(GEP);
}

void lowerAddrSpaceCast(AddrSpaceCastInst *CI, IRBuilder<> &B) {
  Type *SrcTy = CI->getSrcTy();
  Type *DstTy = CI->getDestTy();
  unsigned SrcAS = SrcTy->getPointerAddressSpace();
  unsigned DstAS = DstTy->getPointerAddressSpace();
  Value *Src = CI->getOperand(0);
  if (SrcAS == 271 && DstAS == 271) {
    ValueMap[CI] = toI32(Src, B);
  } else if (SrcAS == 271 && DstAS == 0) {
    ValueMap[CI] = B.CreateIntToPtr(toI32(Src, B), DstTy);
  } else if (SrcAS == 0 && DstAS == 271) {
    ValueMap[CI] = B.CreatePtrToInt(Src, I32);
  } else if (SrcAS == 0 && DstAS == 0) {
    CI->replaceAllUsesWith(Src);
  } else {
    error("unsupported addrspacecast");
  }
  Dead.push_back(CI);
}

void lowerBitCast(BitCastInst *BC, IRBuilder<> &B) {
  Type *SrcTy = BC->getSrcTy();
  Type *DstTy = BC->getDestTy();
  if (!SrcTy->isPointerTy() || !DstTy->isPointerTy())
    return;
  unsigned SrcAS = SrcTy->getPointerAddressSpace();
  unsigned DstAS = DstTy->getPointerAddressSpace();
  if (SrcAS == 0 && DstAS == 0)
    return;
  Value *Src = BC->getOperand(0);
  if (SrcAS == 271 && DstAS == 271) {
    ValueMap[BC] = toI32(Src, B);
  } else if (SrcAS == 271 && DstAS == 0) {
    ValueMap[BC] = B.CreateIntToPtr(toI32(Src, B), DstTy);
  } else if (SrcAS == 0 && DstAS == 271) {
    ValueMap[BC] = B.CreatePtrToInt(Src, I32);
  } else {
    error("unsupported bitcast");
  }
  Dead.push_back(BC);
}

void lowerPtrToInt(PtrToIntInst *PI, IRBuilder<> &B) {
  Value *Src = PI->getOperand(0);
  if (!isPtr271(Src->getType()))
    return;
  Type *DstTy = PI->getType();
  Value *V = toI32(Src, B);
  if (DstTy == I32)
    ValueMap[PI] = V;
  else if (DstTy->isIntegerTy(64))
    ValueMap[PI] = B.CreateZExt(V, DstTy);
  else if (DstTy->isIntegerTy())
    ValueMap[PI] = B.CreateTrunc(V, DstTy);
  else
    error("unsupported ptrtoint destination");
  Dead.push_back(PI);
}

void lowerIntToPtr(IntToPtrInst *IP, IRBuilder<> &B) {
  if (!isPtr271(IP->getType()))
    return;
  ValueMap[IP] = toI32(IP->getOperand(0), B);
  Dead.push_back(IP);
}

void lowerICmp(ICmpInst *IC, IRBuilder<> &B) {
  if (!isPtr271(IC->getOperand(0)->getType()) && !isPtr271(IC->getOperand(1)->getType()))
    return;
  Value *L = toI32(IC->getOperand(0), B);
  Value *R = toI32(IC->getOperand(1), B);
  Value *New = B.CreateICmp(IC->getPredicate(), L, R);
  IC->replaceAllUsesWith(New);
  Dead.push_back(IC);
}

void lowerSelect(SelectInst *SI, IRBuilder<> &B) {
  if (!isPtr271(SI->getType()))
    return;
  Value *New = B.CreateSelect(SI->getCondition(), toI32(SI->getTrueValue(), B),
                              toI32(SI->getFalseValue(), B));
  ValueMap[SI] = New;
  Dead.push_back(SI);
}

void lowerCall(CallBase *CB, IRBuilder<> &B) {
  // A few game headers cast a port function to a differently typed function pointer (the extra
  // ignored argument of File_Request).  The call's own type then disagrees with the callee; call
  // the callee with its real signature and convert the result.
  Function *Callee = dyn_cast<Function>(CB->getCalledOperand()->stripPointerCasts());
  // A variadic callee (an implicit declaration, `i32 (...)`) has no fixed parameter list to rebuild the
  // call from: its arguments must stay as the call site wrote them.
  if (Callee && !Callee->getFunctionType()->isVarArg() &&
      Callee->getFunctionType() != CB->getFunctionType()) {
    FunctionType *FT = Callee->getFunctionType();
    SmallVector<Value *, 8> Args;
    unsigned N = std::min(CB->arg_size(), FT->getNumParams());
    for (unsigned i = 0; i < N; ++i)
      Args.push_back(lowerValue(CB->getArgOperand(i), FT->getParamType(i), B));
    // Keep the call's own result type: some game code calls a void function through an alias
    // declared to return s32 (`return BtlChar_SetFlagRet(...)`) and wants r3 back.  The arguments
    // follow the callee's real prototype; a bitcast makes the verifier accept the difference.
    FunctionType *CallFT = FunctionType::get(CB->getType(), FT->params(), FT->isVarArg());
    Value *Fn = Callee->getType() == PointerType::get(CallFT, 0)
                    ? static_cast<Value *>(Callee)
                    : static_cast<Value *>(B.CreateBitCast(Callee, PointerType::get(CallFT, 0)));
    CallInst *New = B.CreateCall(CallFT, Fn, Args);
    New->setCallingConv(CB->getCallingConv());
    if (CB->getType()->isVoidTy()) {
      Dead.push_back(CB);
      return;
    }
    CB->replaceAllUsesWith(New);
    Dead.push_back(CB);
    return;
  }

  FunctionType *FT = CB->getFunctionType();
  for (unsigned i = 0; i < CB->arg_size(); ++i) {
    Value *Arg = CB->getArgOperand(i);
    Type *ArgTy = Arg->getType();
    Type *Want = i < FT->getNumParams() ? FT->getParamType(i) : ArgTy;
    // A typedef'd pointer (ADXT, a callback type) keeps address space 271 in the declaration:
    // the value travels as the backend's 64-bit form, so widen the lowered i32 back to it.
    if (!contains271(ArgTy) && !contains271(Want))
      continue;
    CB->setArgOperand(i, lowerValue(Arg, Want, B));
  }
}

void lowerRet(ReturnInst *RI, IRBuilder<> &B) {
  Function *F = RI->getFunction();
  if (!contains271(F->getReturnType()))
    return;
  // A game function whose signature keeps a 4-byte pointer (a typedef'd pointer return such as
  // ADXF, or an argument whose address is taken) returns the 64-bit form the backend gives
  // address space 271; callers pass and read it the same way, and port code sees a native
  // pointer, which is the same 64-bit register (all game addresses are below 4 GB).
  Value *V = RI->getReturnValue();
  if (V)
    RI->setOperand(0, lowerValue(V, F->getReturnType(), B));
}

void lowerInstruction(Instruction *I, IRBuilder<> &B) {
  if (auto *AI = dyn_cast<AllocaInst>(I)) {
    lowerAlloca(AI, B);
  } else if (auto *LI = dyn_cast<LoadInst>(I)) {
    lowerLoad(LI, B);
  } else if (auto *SI = dyn_cast<StoreInst>(I)) {
    lowerStore(SI, B);
  } else if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
    lowerGEP(GEP, B);
  } else if (auto *CI = dyn_cast<AddrSpaceCastInst>(I)) {
    lowerAddrSpaceCast(CI, B);
  } else if (auto *BC = dyn_cast<BitCastInst>(I)) {
    lowerBitCast(BC, B);
  } else if (auto *PI = dyn_cast<PtrToIntInst>(I)) {
    lowerPtrToInt(PI, B);
  } else if (auto *IP = dyn_cast<IntToPtrInst>(I)) {
    lowerIntToPtr(IP, B);
  } else if (auto *IC = dyn_cast<ICmpInst>(I)) {
    lowerICmp(IC, B);
  } else if (auto *SI = dyn_cast<SelectInst>(I)) {
    lowerSelect(SI, B);
  } else if (auto *CB = dyn_cast<CallBase>(I)) {
    lowerCall(CB, B);
  } else if (auto *RI = dyn_cast<ReturnInst>(I)) {
    lowerRet(RI, B);
  } else if (auto *FI = dyn_cast<FreezeInst>(I)) {
    if (isPtr271(FI->getType())) {
      ValueMap[FI] = toI32(FI->getOperand(0), B);
      Dead.push_back(FI);
    }
  } else if (auto *EV = dyn_cast<ExtractValueInst>(I)) {
    if (isPtr271(EV->getType())) {
      error("extractvalue of an address-space-271 pointer");
    }
  } else if (auto *IV = dyn_cast<InsertValueInst>(I)) {
    if (contains271(IV->getType())) {
      // The aggregate type is lowered in place; only a directly inserted pointer needs a cast.
      for (unsigned i = 0; i < IV->getNumOperands(); ++i) {
        if (isPtr271(IV->getOperand(i)->getType())) {
          error("insertvalue of an address-space-271 pointer");
          break;
        }
      }
    }
  } else if (auto *II = dyn_cast<IntrinsicInst>(I)) {
    // irfix.py already casts the memory intrinsics; lifetime markers are rare here.
    if (II->getIntrinsicID() == Intrinsic::lifetime_start ||
        II->getIntrinsicID() == Intrinsic::lifetime_end) {
      if (isPtr271(II->getArgOperand(1)->getType()))
        II->setArgOperand(1, toPtr(II->getArgOperand(1), B));
    }
  }
}

// Rewrite the operands of instructions that were not themselves lowered (a store of a game pointer
// into a native slot, a return of one, ...).  By now every mapped value is an i32 or a native
// pointer, so only a cast to the operand's original type is needed.
void fixupUses(Function &F, const SmallPtrSetImpl<Instruction *> &DeadSet) {
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      if (DeadSet.count(&I))
        continue;
      if (auto *PN = dyn_cast<PHINode>(&I)) {
        for (unsigned i = 0; i < PN->getNumIncomingValues(); ++i) {
          Value *V = PN->getIncomingValue(i);
          auto It = ValueMap.find(V);
          if (It == ValueMap.end())
            continue;
          Value *NV = It->second;
          Type *Want = V->getType();
          if (NV->getType() == Want) {
            PN->setIncomingValue(i, NV);
            continue;
          }
          IRBuilder<> B(PN->getIncomingBlock(i)->getTerminator());
          PN->setIncomingValue(i, lowerValue(NV, Want, B));
        }
        continue;
      }
      for (Use &U : I.operands()) {
        Value *V = U.get();
        auto It = ValueMap.find(V);
        if (It == ValueMap.end())
          continue;
        Value *NV = It->second;
        Type *Want = V->getType();
        if (NV->getType() == Want) {
          U.set(NV);
          continue;
        }
        IRBuilder<> B(&I);
        U.set(lowerValue(NV, Want, B));
      }
    }
  }
}

void lowerFunction(Function &F) {
  ValueMap.clear();
  PhiMap.clear();
  Dead.clear();
  SmallPtrSet<BasicBlock *, 32> Seen;
  ReversePostOrderTraversal<Function *> RPO(&F);
  // New i32 phis first: their incoming values can be defined in blocks not seen yet.
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *PN = dyn_cast<PHINode>(&I);
      if (!PN)
        break;
      if (isPtr271(PN->getType())) {
        IRBuilder<> B(PN);
        PHINode *NewPN = B.CreatePHI(I32, PN->getNumIncomingValues(), PN->getName() + ".p32");
        PhiMap[PN] = NewPN;
        ValueMap[PN] = NewPN;
      }
    }
  }
  // Reachable blocks in dominance order, then anything left over (unreachable code).
  auto LowerBlock = [](BasicBlock *BB) {
    for (auto It = BB->begin(), End = BB->end(); It != End;) {
      Instruction *I = &*It++;
      if (isa<PHINode>(I))
        continue;
      IRBuilder<> B(I);
      lowerInstruction(I, B);
    }
  };
  for (BasicBlock *BB : RPO) {
    Seen.insert(BB);
    LowerBlock(BB);
  }
  for (BasicBlock &BB : F) {
    if (!Seen.count(&BB))
      LowerBlock(&BB);
  }
  // Only now are all definitions lowered, so back-edge phi inputs resolve too.
  for (auto &Pair : PhiMap) {
    PHINode *Old = Pair.first;
    PHINode *New = Pair.second;
    for (unsigned i = 0; i < Old->getNumIncomingValues(); ++i) {
      BasicBlock *Pred = Old->getIncomingBlock(i);
      Value *V = Old->getIncomingValue(i);
      IRBuilder<> B(Pred->getTerminator());
      New->addIncoming(toI32(V, B), Pred);
    }
    Old->eraseFromParent();
  }
  SmallPtrSet<Instruction *, 16> DeadSet(Dead.begin(), Dead.end());
  fixupUses(F, DeadSet);
  // A lowered value with a surviving user cannot be removed: keep it (and its operands) so the
  // module stays printable, and let the verifier report the type mismatch.
  SmallPtrSet<Instruction *, 16> Keep;
  SmallVector<Instruction *, 8> Work;
  for (Instruction *I : Dead) {
    for (User *U : I->users()) {
      auto *UI = dyn_cast<Instruction>(U);
      if (!UI || DeadSet.count(UI))
        continue;
      error(Twine("leftover use of lowered value in ") + F.getName() + ": " + I->getName() +
            " used by " + UI->getName());
      if (getenv("LOWER271_DEBUG")) {
        errs() << "  value: ";
        I->print(errs());
        errs() << "\n  user:  ";
        UI->print(errs());
        errs() << "\n";
      }
      if (Keep.insert(I).second)
        Work.push_back(I);
    }
  }
  while (!Work.empty()) {
    Instruction *I = Work.pop_back_val();
    for (Value *Op : I->operands())
      if (auto *OI = dyn_cast<Instruction>(Op))
        if (DeadSet.count(OI) && Keep.insert(OI).second)
          Work.push_back(OI);
  }
  for (Instruction *I : Dead)
    if (!Keep.count(I))
      I->dropAllReferences();
  for (Instruction *I : Dead)
    if (!Keep.count(I))
      I->eraseFromParent();
  ValueMap.clear();
  PhiMap.clear();
  Dead.clear();
}

// The frontend emits e.g. llvm.memcpy.p0.p271.i64 for a copy into game memory.  Those declarations
// mention address space 271, so give the module the ordinary p0.p0 declarations and let lowerCall
// convert the pointer argument.
void lowerIntrinsicDecls(Module &M) {
  SmallVector<Function *, 4> DeadFns;
  for (Function &F : M) {
    if (!F.isDeclaration() || !F.isIntrinsic())
      continue;
    if (!contains271(F.getFunctionType()->getReturnType()) &&
        !llvm::any_of(F.getFunctionType()->params(), contains271))
      continue;
    // The mangled name carries the pointer address spaces: llvm.memcpy.p0.p271.i64 becomes
    // llvm.memcpy.p0.p0.i64.  The module usually already has the p0 declaration.
    std::string NewName = F.getName().str();
    for (size_t Pos = NewName.find(".p271"); Pos != std::string::npos;
         Pos = NewName.find(".p271", Pos))
      NewName.replace(Pos, 5, ".p0");
    SmallVector<Type *, 8> Params;
    for (Type *P : F.getFunctionType()->params())
      Params.push_back(isPtr271(P) ? static_cast<Type *>(PtrTy) : P);
    FunctionType *NFT = FunctionType::get(F.getReturnType(), Params, F.isVarArg());
    Function *New = M.getFunction(NewName);
    if (!New) {
      New = Function::Create(NFT, F.getLinkage(), F.getAddressSpace(), NewName, &M);
      New->setAttributes(F.getAttributes());
      New->setCallingConv(F.getCallingConv());
    }
    F.replaceAllUsesWith(New);
    DeadFns.push_back(&F);
  }
  for (Function *F : DeadFns)
    F->eraseFromParent();
}

void lowerGlobals(Module &M) {
  for (StructType *ST : M.getIdentifiedStructTypes())
    lowerType(ST);
  for (GlobalVariable &GV : M.globals()) {
    Type *OldTy = GV.getValueType();
    Type *NewTy = lowerType(OldTy);
    if (NewTy != OldTy) {
      errs() << "lower271: warning: global " << GV.getName()
             << " keeps a type containing address space 271\n";
      continue;
    }
    if (!GV.hasInitializer())
      continue;
    Constant *Old = GV.getInitializer();
    Constant *New = lowerConstant(Old, OldTy);
    if (New != Old)
      GV.setInitializer(New);
  }
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 3) {
    errs() << "usage: lower271 <in.ll> <out.ll>\n";
    return 2;
  }
  LLVMContext Context;
  Ctx = &Context;
  I32 = Type::getInt32Ty(Context);
  PtrTy = PointerType::getUnqual(Context);

  SMDiagnostic Err;
  std::unique_ptr<Module> M = parseIRFile(argv[1], Err, Context);
  if (!M) {
    Err.print(argv[0], errs());
    return 1;
  }

  if (getenv("LOWER271_DEBUG"))
    errs() << "lower271: globals\n";
  lowerGlobals(*M);
  if (getenv("LOWER271_DEBUG"))
    errs() << "lower271: intrinsic decls\n";
  lowerIntrinsicDecls(*M);
  if (getenv("LOWER271_DEBUG"))
    errs() << "lower271: signatures\n";

  // A few signatures keep address space 271: ptr32.py cannot see a typedef'd pointer (ADXT, a
  // callback type) and deliberately keeps a parameter whose address is taken 4 bytes wide.  The
  // backend gives that address space the default 64-bit form, and callers pass the same type, so
  // the ABI stays consistent; inside the bodies those values become i32 like every other game
  // pointer (see lowerRet and lowerCall).
  for (Function &F : *M) {
    if (F.isDeclaration())
      continue;
    lowerFunction(F);
  }

  std::error_code EC;
  raw_fd_ostream Out(argv[2], EC);
  if (EC) {
    errs() << "lower271: " << EC.message() << "\n";
    return 1;
  }
  M->print(Out, nullptr);
  Out.close();

  std::string Verr;
  raw_string_ostream VS(Verr);
  if (verifyModule(*M, &VS)) {
    errs() << "lower271: verifier failed:\n" << VS.str() << "\n";
    return 1;
  }
  if (HadError)
    return 1;
  return 0;
}
