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
    LLVMRet = 1, LLVMFAdd = 9, LLVMFSub = 11, LLVMFMul = 13, LLVMFDiv = 16, LLVMLoad = 27, LLVMGetElementPtr = 29, LLVMZExt = 31,
    LLVMSExt = 32, LLVMBitCast = 41, LLVMCall = 45, LLVMExtractElement = 50, LLVMInsertElement = 51, LLVMShuffleVector = 52,
    LLVMInsertValue = 54, LLVMFNeg = 66
} LLVMOpcode;

typedef enum {
    LLVMFloatTypeKind = 2, LLVMIntegerTypeKind = 8, LLVMStructTypeKind = 10, LLVMArrayTypeKind = 11, LLVMPointerTypeKind = 12,
    LLVMVectorTypeKind = 13
} LLVMTypeKind;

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
    X(LLVMGetNextGlobal, LLVMValueRef, (LLVMValueRef))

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
