/* v676 (GPU design 50): the part of LLVM-C that n10air uses, resolved in the device's /usr/lib/libLLVM.dylib at run time (no LLVM headers
 * on the iOS side). The enum values are LLVM-C's, which do not change between versions. Include once, in n10air.c only. */
#ifndef N10LLVM_H
#define N10LLVM_H

#include <dlfcn.h>
#include <stddef.h>

typedef int LLVMBool;
typedef struct LLVMOpaqueContext *LLVMContextRef;
typedef struct LLVMOpaqueModule *LLVMModuleRef;
typedef struct LLVMOpaqueType *LLVMTypeRef;
typedef struct LLVMOpaqueValue *LLVMValueRef;
typedef struct LLVMOpaqueBasicBlock *LLVMBasicBlockRef;
typedef struct LLVMOpaqueMemoryBuffer *LLVMMemoryBufferRef;
typedef struct LLVMOpaqueUse *LLVMUseRef;
typedef struct LLVMOpaqueTargetData *LLVMTargetDataRef;

typedef enum {
    LLVMRet = 1, LLVMBr = 2, LLVMSwitch = 3, LLVMUnreachable = 7, LLVMAdd = 8, LLVMFAdd = 9, LLVMSub = 10, LLVMFSub = 11, LLVMMul = 12,
    LLVMFMul = 13, LLVMUDiv = 14, LLVMSDiv = 15, LLVMFDiv = 16, LLVMURem = 17, LLVMSRem = 18, LLVMFRem = 19, LLVMShl = 20, LLVMLShr = 21,
    LLVMAShr = 22, LLVMAnd = 23, LLVMOr = 24, LLVMXor = 25, LLVMLoad = 27, LLVMGetElementPtr = 29, LLVMTrunc = 30, LLVMZExt = 31,
    LLVMSExt = 32, LLVMFPToUI = 33, LLVMFPToSI = 34, LLVMUIToFP = 35, LLVMSIToFP = 36, LLVMFPTrunc = 37, LLVMFPExt = 38,
    LLVMBitCast = 41, LLVMAddrSpaceCast = 60, LLVMICmp = 42, LLVMFCmp = 43, LLVMPHI = 44, LLVMCall = 45, LLVMSelect = 46, LLVMExtractElement = 50,
    LLVMInsertElement = 51, LLVMShuffleVector = 52, LLVMExtractValue = 53, LLVMInsertValue = 54, LLVMFNeg = 66
} LLVMOpcode;

typedef enum {
    LLVMVoidTypeKind = 0, LLVMHalfTypeKind = 1, LLVMFloatTypeKind = 2, LLVMIntegerTypeKind = 8, LLVMStructTypeKind = 10, LLVMArrayTypeKind = 11,
    LLVMPointerTypeKind = 12, LLVMVectorTypeKind = 13
} LLVMTypeKind;

typedef enum {
    LLVMIntEQ = 32, LLVMIntNE, LLVMIntUGT, LLVMIntUGE, LLVMIntULT, LLVMIntULE, LLVMIntSGT, LLVMIntSGE, LLVMIntSLT, LLVMIntSLE
} LLVMIntPredicate;

typedef enum {
    LLVMRealPredicateFalse, LLVMRealOEQ, LLVMRealOGT, LLVMRealOGE, LLVMRealOLT, LLVMRealOLE, LLVMRealONE, LLVMRealORD, LLVMRealUNO,
    LLVMRealUEQ, LLVMRealUGT, LLVMRealUGE, LLVMRealULT, LLVMRealULE, LLVMRealUNE, LLVMRealPredicateTrue
} LLVMRealPredicate;

#define N10_LLVM(X) \
    X(LLVMContextCreate, LLVMContextRef, (void)) \
    X(LLVMContextDispose, void, (LLVMContextRef)) \
    X(LLVMCreateMemoryBufferWithMemoryRangeCopy, LLVMMemoryBufferRef, (const char *, size_t, const char *)) \
    X(LLVMParseBitcodeInContext2, LLVMBool, (LLVMContextRef, LLVMMemoryBufferRef, LLVMModuleRef *)) \
    X(LLVMDisposeModule, void, (LLVMModuleRef)) \
    X(LLVMDisposeMemoryBuffer, void, (LLVMMemoryBufferRef)) \
    X(LLVMGetModuleDataLayout, LLVMTargetDataRef, (LLVMModuleRef)) \
    X(LLVMGetNamedMetadataNumOperands, unsigned, (LLVMModuleRef, const char *)) \
    X(LLVMGetNamedMetadataOperands, void, (LLVMModuleRef, const char *, LLVMValueRef *)) \
    X(LLVMGetMDNodeNumOperands, unsigned, (LLVMValueRef)) \
    X(LLVMGetMDNodeOperands, void, (LLVMValueRef, LLVMValueRef *)) \
    X(LLVMIsAMDString, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMGetMDString, const char *, (LLVMValueRef, unsigned *)) \
    X(LLVMGetTypeKind, LLVMTypeKind, (LLVMTypeRef)) \
    X(LLVMGetVectorSize, unsigned, (LLVMTypeRef)) \
    X(LLVMGetElementType, LLVMTypeRef, (LLVMTypeRef)) \
    X(LLVMGetIntTypeWidth, unsigned, (LLVMTypeRef)) \
    X(LLVMCountStructElementTypes, unsigned, (LLVMTypeRef)) \
    X(LLVMStructGetTypeAtIndex, LLVMTypeRef, (LLVMTypeRef, unsigned)) \
    X(LLVMOffsetOfElement, unsigned long long, (LLVMTargetDataRef, LLVMTypeRef, unsigned)) \
    X(LLVMABISizeOfType, unsigned long long, (LLVMTargetDataRef, LLVMTypeRef)) \
    X(LLVMTypeOf, LLVMTypeRef, (LLVMValueRef)) \
    X(LLVMIsAConstantInt, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAConstantFP, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAConstantAggregateZero, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAConstantDataVector, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAConstantVector, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAFunction, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAGlobalVariable, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAConstantExpr, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsAInstruction, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMGetInitializer, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMIsUndef, LLVMBool, (LLVMValueRef)) \
    X(LLVMConstIntGetSExtValue, long long, (LLVMValueRef)) \
    X(LLVMConstIntGetZExtValue, unsigned long long, (LLVMValueRef)) \
    X(LLVMConstRealGetDouble, double, (LLVMValueRef, LLVMBool *)) \
    X(LLVMGetElementAsConstant, LLVMValueRef, (LLVMValueRef, unsigned)) \
    X(LLVMGetOperand, LLVMValueRef, (LLVMValueRef, unsigned)) \
    X(LLVMGetNumOperands, int, (LLVMValueRef)) \
    X(LLVMGetNumIndices, unsigned, (LLVMValueRef)) \
    X(LLVMGetIndices, const unsigned *, (LLVMValueRef)) \
    X(LLVMGetInstructionOpcode, LLVMOpcode, (LLVMValueRef)) \
    X(LLVMGetCalledValue, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMGetValueName2, const char *, (LLVMValueRef, size_t *)) \
    X(LLVMCountParams, unsigned, (LLVMValueRef)) \
    X(LLVMGetParam, LLVMValueRef, (LLVMValueRef, unsigned)) \
    X(LLVMGetFirstUse, LLVMUseRef, (LLVMValueRef)) \
    X(LLVMGetFirstBasicBlock, LLVMBasicBlockRef, (LLVMValueRef)) \
    X(LLVMGetNextBasicBlock, LLVMBasicBlockRef, (LLVMBasicBlockRef)) \
    X(LLVMGetFirstInstruction, LLVMValueRef, (LLVMBasicBlockRef)) \
    X(LLVMGetNextInstruction, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMGetFirstGlobal, LLVMValueRef, (LLVMModuleRef)) \
    X(LLVMGetNextGlobal, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMGetICmpPredicate, LLVMIntPredicate, (LLVMValueRef)) \
    X(LLVMGetFCmpPredicate, LLVMRealPredicate, (LLVMValueRef)) \
    X(LLVMGetBasicBlockTerminator, LLVMValueRef, (LLVMBasicBlockRef)) \
    X(LLVMGetNumSuccessors, unsigned, (LLVMValueRef)) \
    X(LLVMGetSuccessor, LLVMBasicBlockRef, (LLVMValueRef, unsigned)) \
    X(LLVMIsConditional, LLVMBool, (LLVMValueRef)) \
    X(LLVMGetCondition, LLVMValueRef, (LLVMValueRef)) \
    X(LLVMCountIncoming, unsigned, (LLVMValueRef)) \
    X(LLVMGetIncomingValue, LLVMValueRef, (LLVMValueRef, unsigned)) \
    X(LLVMGetIncomingBlock, LLVMBasicBlockRef, (LLVMValueRef, unsigned))

#define N10_LLVM_DECL(name, ret, args) static ret (*name) args;
N10_LLVM(N10_LLVM_DECL)
#undef N10_LLVM_DECL

/* only newer LLVM has these two; the old one passes the shuffle mask as operand 2 */
static int (*LLVMGetMaskValue)(LLVMValueRef, unsigned);
static int (*LLVMGetUndefMaskElem)(void);

/* NULL = all loaded, else the first missing name */
static const char *n10llvm_load(void)
{
    static void *lib;

    if (!lib)
        lib = dlopen("/usr/lib/libLLVM.dylib", RTLD_NOW);
    if (!lib)
        return "libLLVM";
#define N10_LLVM_LOAD(name, ret, args) if (!(*(void **)&name = dlsym(lib, #name))) return #name;
    N10_LLVM(N10_LLVM_LOAD)
#undef N10_LLVM_LOAD
    *(void **)&LLVMGetMaskValue = dlsym(lib, "LLVMGetMaskValue");
    *(void **)&LLVMGetUndefMaskElem = dlsym(lib, "LLVMGetUndefMaskElem");
    return NULL;
}
#endif
