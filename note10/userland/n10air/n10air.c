/* n10air <function.bc> (GPU design 44, R3a; v678 design 54.2): one AIR (Metal) function -> NIR -> Bifrost for GPU 0x7211.
 * Reads LLVM through LLVM-C. Supported: arguments described by the air.vertex / air.fragment metadata, acyclic control flow of at most
 * 128 blocks (flattened: every block gets a condition, phi = selection by edge condition; v691: a natural loop is a NIR loop around its blocks), integer and float arithmetic and comparisons,
 * conversions, buffer loads, 2D and, v689, 3D texture sampling and the calls listed in call(). half is computed as float32; narrow integers are kept
 * zero extended in 32 bits. Anything else stops with a reason; nothing is guessed.
 *
 * The device's LLVM is Apple's and old: it has typed pointers and takes the shuffle mask as an operand. So the host is
 * LLVM <= 14 (typed pointers too), and only calls in the device's export list are used; shuffle_mask() is the one place
 * that differs between the two.
 *
 * Buffers are UBOs numbered by their Metal buffer index, textures and samplers keep their Metal indices. Varyings are linked by the
 * name string of the metadata when the caller passes a struct n10air_link (vertex first), else numbered in metadata order.
 *
 * Builds: N10_DEVICE (in n10mesa.dylib over the device's libLLVM), N10_LIB (host library for the softpipe check), else the host tool.
 * With N10_HOSTSW as well as N10_DEVICE: the library over the host's LLVM (n10r3b.c). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* the host check (n10r3b.c) builds with the device's defines and N10_HOSTSW: a library over the host's LLVM */
#if defined(N10_DEVICE) && !defined(N10_HOSTSW)
#define N10_APPLE_LLVM
#endif
#if defined(N10_DEVICE) || defined(N10_LIB)
/* a library: stops return to the caller instead of ending the process */
#define N10_AS_LIB
#include <setjmp.h>
#include "pipe/p_screen.h"
#endif
#include "n10air.h"
#ifdef N10_APPLE_LLVM
#include "n10llvm.h"
#else
#include <llvm-c/BitReader.h>
#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <llvm/Config/llvm-config.h>
#endif
#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/bifrost_compile.h"
#include "n10deriv.h"               /* n10_ddx / n10_ddy: the builder names differ between Mesa versions (made by the build script) */

#if !defined(N10_APPLE_LLVM) && LLVM_VERSION_MAJOR > 14
#error "typed pointers needed: build with LLVM 14 or older"
#endif

#define GPU_ID 0x7211
#define MAX_VALUES 4096
#define MAX_MEMBERS 8
#define MAX_BLOCKS 128
#define MAX_LOOP_PHIS 32
#define MAX_ROUNDS 1024u          /* v691 (gpu-port 105.4): a wrong shader must not hang the GPU */

/* an LLVM value's NIR form: a vector (def), a pointer into a UBO (def = byte offset), a returned struct (members), a texture or sampler */
enum kind { V_DEF, V_PTR, V_STRUCT, V_TEX, V_SMP };
#define NULL_TEXTURE (-1)

struct value {
    LLVMValueRef v;
    enum kind kind;
    nir_def *def;
    int index;                      /* V_PTR: UBO; V_TEX / V_SMP: Metal index */
    nir_def *member[MAX_MEMBERS];
};

static struct value values[MAX_VALUES];
static unsigned nvalues;
static uint32_t units;              /* texture slots that are sampled */
static uint32_t units3;             /* v689 (gpu-port 97.3): those sampled as 3D */
static uint32_t argument_samplers;  /* v679: sampler indices taken by arguments */
static struct n10air_samplers constants;
static uint64_t constant_value[N10AIR_SLOTS];

uint32_t n10air_units3(void)
{
    return units3;
}

const struct n10air_samplers *n10air_constexpr(void)
{
    return &constants;
}
static nir_builder b;
static LLVMTargetDataRef layout;

/* control flow: blocks, their conditions and the edge conditions */
static LLVMBasicBlockRef blocks[MAX_BLOCKS];
static unsigned nblocks, order[MAX_BLOCKS], norder;
static nir_def *edge[MAX_BLOCKS][MAX_BLOCKS], *block_cond;
static unsigned block_now;
static struct { LLVMValueRef inst; nir_def *cond; } returns[MAX_BLOCKS];
static unsigned nreturns;
/* v691: reached blocks (2), back edges [latch][header], the blocks of each header's loop [header][block] */
static uint8_t state[MAX_BLOCKS], back_edge[MAX_BLOCKS][MAX_BLOCKS], member[MAX_BLOCKS][MAX_BLOCKS], header[MAX_BLOCKS], done[MAX_BLOCKS];
static int looped;

/* v693 (gpu-port 114.4): the mnemonic of an instruction, by its LLVM C number */
static const char *opname(LLVMValueRef v)
{
    static const char *const names[] = { "value", "ret", "br", "switch", "indirectbr", "invoke", "?", "unreachable", "add", "fadd", "sub", "fsub",
        "mul", "fmul", "udiv", "sdiv", "fdiv", "urem", "srem", "frem", "shl", "lshr", "ashr", "and", "or", "xor", "alloca", "load", "store",
        "getelementptr", "trunc", "zext", "sext", "fptoui", "fptosi", "uitofp", "sitofp", "fptrunc", "fpext", "ptrtoint", "inttoptr", "bitcast",
        "icmp", "fcmp", "phi", "call", "select", "userop1", "userop2", "va_arg", "extractelement", "insertelement", "shufflevector",
        "extractvalue", "insertvalue", "fence", "cmpxchg", "atomicrmw", "resume", "landingpad", "addrspacecast" };
    const unsigned op = (unsigned)LLVMGetInstructionOpcode(v);
    return op < sizeof(names) / sizeof(names[0]) ? names[op] : op == 66 ? "fneg" : op == 68 ? "freeze" : "?";
}

#ifdef N10_AS_LIB
static jmp_buf escape;
static char stopped[160];

static void stop(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(stopped, sizeof(stopped), fmt, ap);
    va_end(ap);
    longjmp(escape, 1);
}

/* no instruction text: it may be the system's code. v693: its mnemonic */
static void stop_at(const char *why, LLVMValueRef v)
{
    stop("%s: %s", why, opname(v));
}

/* v693 (114.4): the reasons of the gaps gone past, 3 at most */
static char gaps[160];
static unsigned ngaps;
#else
static void stop(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("n10air: stop: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void stop_at(const char *why, LLVMValueRef v)
{
    stop("%s: %s", why, LLVMPrintValueToString(v));
}
#endif

static struct value *add(LLVMValueRef v)
{
    if (nvalues == MAX_VALUES)
        stop("too many values");
    struct value *x = &values[nvalues++];
    memset(x, 0, sizeof(*x));
    x->v = v;
    return x;
}

static void define(LLVMValueRef v, nir_def *d)
{
    add(v)->def = d;
}

static struct value *find(LLVMValueRef v)
{
    for (unsigned i = 0; i < nvalues; i++)
        if (values[i].v == v)
            return &values[i];
    return NULL;
}

static LLVMTypeRef scalar_of(LLVMTypeRef t)
{
    return LLVMGetTypeKind(t) == LLVMVectorTypeKind ? LLVMGetElementType(t) : t;
}

/* bits of a scalar or vector element: 16 = half; integers as they are; other types stop */
static unsigned width(LLVMTypeRef t)
{
    t = scalar_of(t);
    const LLVMTypeKind k = LLVMGetTypeKind(t);
    if (k == LLVMFloatTypeKind)
        return 32;
    if (k == LLVMHalfTypeKind)
        return 16;
    if (k == LLVMIntegerTypeKind)
        return LLVMGetIntTypeWidth(t);
    stop("type kind %d", (int)k);
    return 0;
}

static int is_float(LLVMTypeRef t)
{
    const LLVMTypeKind k = LLVMGetTypeKind(scalar_of(t));
    return k == LLVMFloatTypeKind || k == LLVMHalfTypeKind;
}

static unsigned components(LLVMTypeRef t)
{
    const unsigned n = LLVMGetTypeKind(t) == LLVMVectorTypeKind ? LLVMGetVectorSize(t) : 1;
    (void)width(t);
    if (n > 4)
        stop("vector of %u", n);
    return n;
}

/* the NIR bit size of an LLVM value: bool or 32 */
static unsigned nbits(LLVMTypeRef t)
{
    return width(t) == 1 ? 1 : 32;
}

static nir_def *zx(nir_def *d, unsigned w)
{
    return w >= 32 || w == 1 ? d : nir_iand_imm(&b, d, (1u << w) - 1);
}

static nir_def *sx(nir_def *d, unsigned w)
{
    return w >= 32 || w == 1 ? d : nir_ishr_imm(&b, nir_ishl_imm(&b, d, 32 - w), 32 - w);
}

/* the NIR vector of an operand: an earlier result, or a constant */
static nir_def *vec_of(LLVMValueRef v)
{
    struct value *x = find(v);
    if (x) {
        if (x->kind != V_DEF || !x->def)
            stop_at("not a vector", v);
        return x->def;
    }
    LLVMTypeRef t = LLVMTypeOf(v);
    if (LLVMIsAConstantInt(v)) {       /* also the 64-bit indices of getelementptr */
        const unsigned w = width(t);
        const unsigned long long z = LLVMConstIntGetZExtValue(v);
        if (w == 1)
            return nir_imm_bool(&b, z != 0);
        return nir_imm_int(&b, (int)(uint32_t)z);
    }
    unsigned n = components(t), bits = nbits(t);
    if (LLVMIsUndef(v))
        return nir_undef(&b, n, bits);
    if (LLVMIsAConstantFP(v)) {
        LLVMBool loses;
        return nir_imm_float(&b, (float)LLVMConstRealGetDouble(v, &loses));
    }
    nir_def *c[4];
    for (unsigned i = 0; i < n; i++) {
        if (LLVMIsAConstantAggregateZero(v))
            c[i] = bits == 1 ? nir_imm_bool(&b, false) : nir_imm_int(&b, 0);
        else if (LLVMIsAConstantDataVector(v))
            c[i] = vec_of(LLVMGetElementAsConstant(v, i));
        else if (LLVMIsAConstantVector(v))
            c[i] = vec_of(LLVMGetOperand(v, i));
        else
            stop_at("operand", v);
    }
    return nir_vec(&b, c, n);
}

/*
 * v693 (114.4): a missing instruction or function. The library goes on with an undefined value in its place, so that one boot shows every gap;
 * the function still does not translate (n10air_nir). The host tool stops at once, as before.
 */
static void gap(LLVMValueRef inst, const char *fmt, const char *what)
{
#ifdef N10_AS_LIB
    const size_t at = strlen(gaps);
    char one[64];

    snprintf(one, sizeof(one), fmt, what);
    if (ngaps < 3 && !strstr(gaps, one)) {
        snprintf(gaps + at, sizeof(gaps) - at, "%s%s", at ? "; " : "", one);
        ngaps++;
    }
    const LLVMTypeRef t = LLVMTypeOf(inst);
    if (LLVMGetTypeKind(t) != LLVMVoidTypeKind)
        define(inst, nir_undef(&b, components(t), width(t)));
#else
    (void)fmt;
    (void)what;
    stop_at("instruction", inst);
#endif
}

static unsigned const_index(LLVMValueRef v, unsigned below, LLVMValueRef inst)
{
    if (!LLVMIsAConstantInt(v) || LLVMConstIntGetZExtValue(v) >= below)
        stop_at("index", inst);
    return (unsigned)LLVMConstIntGetZExtValue(v);
}

/* bcsel with a scalar condition for a vector */
static nir_def *pick(nir_def *cond, nir_def *yes, nir_def *no)
{
    if (yes->num_components != no->num_components || yes->bit_size != no->bit_size)
        stop("selection of different types");
    if (cond->num_components == 1 && yes->num_components > 1) {
        nir_def *c[4];
        for (unsigned i = 0; i < yes->num_components; i++)
            c[i] = cond;
        cond = nir_vec(&b, c, yes->num_components);
    }
    return nir_bcsel(&b, cond, yes, no);
}

/* -1 = undefined lane */
static int shuffle_mask(LLVMValueRef inst, unsigned i)
{
#ifdef N10_APPLE_LLVM
    if (LLVMGetNumOperands(inst) < 3) {
        if (!LLVMGetMaskValue || !LLVMGetUndefMaskElem)
            stop("shuffle mask");
        int n = LLVMGetMaskValue(inst, i);
        return n == LLVMGetUndefMaskElem() ? -1 : n;
    }
    LLVMValueRef mask = LLVMGetOperand(inst, 2);
    if (LLVMIsUndef(mask))
        return -1;
    if (LLVMIsAConstantAggregateZero(mask))
        return 0;
    LLVMValueRef e = LLVMIsAConstantDataVector(mask) ? LLVMGetElementAsConstant(mask, i) : LLVMGetOperand(mask, i);
    return LLVMIsUndef(e) ? -1 : (int)LLVMConstIntGetZExtValue(e);
#elif LLVM_VERSION_MAJOR >= 11
    int m = LLVMGetMaskValue(inst, i);
    return m == LLVMGetUndefMaskElem() ? -1 : m;
#else
    LLVMValueRef mask = LLVMGetOperand(inst, 2);
    if (LLVMIsUndef(mask))
        return -1;
    if (LLVMIsAConstantAggregateZero(mask))
        return 0;
    LLVMValueRef e = LLVMIsAConstantDataVector(mask) ? LLVMGetElementAsConstant(mask, i) : LLVMGetOperand(mask, i);
    return LLVMIsUndef(e) ? -1 : (int)LLVMConstIntGetZExtValue(e);
#endif
}

static void gep(LLVMValueRef inst)
{
    struct value *base = find(LLVMGetOperand(inst, 0));
    if (!base || base->kind != V_PTR)
        stop_at("base pointer", inst);
    nir_def *off = base->def;
    int ubo = base->index;
    LLVMTypeRef t = LLVMGetElementType(LLVMTypeOf(LLVMGetOperand(inst, 0)));
    for (int i = 1; i < LLVMGetNumOperands(inst); i++) {
        LLVMValueRef index = LLVMGetOperand(inst, i);
        if (i > 1 && LLVMGetTypeKind(t) == LLVMStructTypeKind) {
            unsigned m = const_index(index, LLVMCountStructElementTypes(t), inst);
            off = nir_iadd_imm(&b, off, LLVMOffsetOfElement(layout, t, m));
            t = LLVMStructGetTypeAtIndex(t, m);
            continue;
        }
        if (i > 1) {
            if (LLVMGetTypeKind(t) != LLVMArrayTypeKind && LLVMGetTypeKind(t) != LLVMVectorTypeKind)
                stop_at("indexed type", inst);
            t = LLVMGetElementType(t);
        }
        off = nir_iadd(&b, off, nir_imul_imm(&b, vec_of(index), LLVMABISizeOfType(layout, t)));
    }
    struct value *x = add(inst);
    x->kind = V_PTR;
    x->index = ubo;
    x->def = off;
}

/* a load from a UBO: 32-bit elements in one vector, narrower ones from the word that holds them (no 8 / 16-bit UBO load) */
static void load(LLVMValueRef inst)
{
    struct value *p = find(LLVMGetOperand(inst, 0));
    if (!p || p->kind != V_PTR)
        stop_at("load", inst);
    LLVMTypeRef t = LLVMTypeOf(inst);
    const unsigned n = components(t), w = width(t);
    nir_def *block = nir_imm_int(&b, p->index);
    if (w == 32) {
        define(inst, nir_load_ubo(&b, n, 32, block, p->def, .align_mul = 4, .range = ~0));
        return;
    }
    if (w != 16 && w != 8)
        stop("load of %u bits", w);
    nir_def *c[4];
    for (unsigned i = 0; i < n; i++) {
        nir_def *at = nir_iadd_imm(&b, p->def, i * (w / 8));
        nir_def *word = nir_load_ubo(&b, 1, 32, block, nir_iand_imm(&b, at, ~3u), .align_mul = 4, .range = ~0);
        nir_def *low = nir_ushr(&b, word, nir_imul_imm(&b, nir_iand_imm(&b, at, 3), 8));
        c[i] = is_float(t) ? nir_unpack_half_2x16_split_x(&b, low) : zx(low, w);
    }
    define(inst, nir_vec(&b, c, n));
}

static void integer_op(LLVMValueRef inst, LLVMOpcode op)
{
    const unsigned w = width(LLVMTypeOf(inst));
    nir_def *l = vec_of(LLVMGetOperand(inst, 0)), *r = vec_of(LLVMGetOperand(inst, 1)), *d;
    if (w == 1 && op != LLVMAnd && op != LLVMOr && op != LLVMXor)
        stop("boolean arithmetic");
    switch (op) {
    case LLVMAdd: d = nir_iadd(&b, l, r); break;
    case LLVMSub: d = nir_isub(&b, l, r); break;
    case LLVMMul: d = nir_imul(&b, l, r); break;
    case LLVMUDiv: d = nir_udiv(&b, l, r); break;
    case LLVMSDiv: d = nir_idiv(&b, sx(l, w), sx(r, w)); break;
    case LLVMURem: d = nir_umod(&b, l, r); break;
    case LLVMSRem: d = nir_irem(&b, sx(l, w), sx(r, w)); break;
    case LLVMShl: d = nir_ishl(&b, l, r); break;
    case LLVMLShr: d = nir_ushr(&b, l, r); break;
    case LLVMAShr: d = nir_ishr(&b, sx(l, w), r); break;
    case LLVMAnd: d = nir_iand(&b, l, r); break;
    case LLVMOr: d = nir_ior(&b, l, r); break;
    default: d = nir_ixor(&b, l, r); break;
    }
    define(inst, zx(d, w));
}

static void compare(LLVMValueRef inst, LLVMOpcode op)
{
    LLVMValueRef a = LLVMGetOperand(inst, 0);
    nir_def *l = vec_of(a), *r = vec_of(LLVMGetOperand(inst, 1)), *d;
    if (op == LLVMICmp) {
        const unsigned w = width(LLVMTypeOf(a));
        const LLVMIntPredicate p = LLVMGetICmpPredicate(inst);
        if (w == 1 && p != LLVMIntEQ && p != LLVMIntNE)
            stop("boolean order comparison");
        if (p >= LLVMIntSGT) {
            l = sx(l, w);
            r = sx(r, w);
        }
        switch (p) {
        case LLVMIntEQ: d = nir_ieq(&b, l, r); break;
        case LLVMIntNE: d = nir_ine(&b, l, r); break;
        case LLVMIntUGT: d = nir_ult(&b, r, l); break;
        case LLVMIntUGE: d = nir_uge(&b, l, r); break;
        case LLVMIntULT: d = nir_ult(&b, l, r); break;
        case LLVMIntULE: d = nir_uge(&b, r, l); break;
        case LLVMIntSGT: d = nir_ilt(&b, r, l); break;
        case LLVMIntSGE: d = nir_ige(&b, l, r); break;
        case LLVMIntSLT: d = nir_ilt(&b, l, r); break;
        case LLVMIntSLE: d = nir_ige(&b, r, l); break;
        default: stop("integer predicate %d", (int)p); return;
        }
    } else {
        /* NIR: feq, flt, fge are ordered (false with NaN), fneu is unordered */
        const LLVMRealPredicate p = LLVMGetFCmpPredicate(inst);
        nir_def *ordered = nir_iand(&b, nir_feq(&b, l, l), nir_feq(&b, r, r));
        nir_def *differ = nir_ior(&b, nir_flt(&b, l, r), nir_flt(&b, r, l));
        switch (p) {
        case LLVMRealOEQ: d = nir_feq(&b, l, r); break;
        case LLVMRealOGT: d = nir_flt(&b, r, l); break;
        case LLVMRealOGE: d = nir_fge(&b, l, r); break;
        case LLVMRealOLT: d = nir_flt(&b, l, r); break;
        case LLVMRealOLE: d = nir_fge(&b, r, l); break;
        case LLVMRealONE: d = differ; break;
        case LLVMRealORD: d = ordered; break;
        case LLVMRealUNO: d = nir_inot(&b, ordered); break;
        case LLVMRealUEQ: d = nir_inot(&b, differ); break;
        case LLVMRealUGT: d = nir_inot(&b, nir_fge(&b, r, l)); break;
        case LLVMRealUGE: d = nir_inot(&b, nir_flt(&b, l, r)); break;
        case LLVMRealULT: d = nir_inot(&b, nir_fge(&b, l, r)); break;
        case LLVMRealULE: d = nir_inot(&b, nir_flt(&b, r, l)); break;
        case LLVMRealUNE: d = nir_fneu(&b, l, r); break;
        default: stop("float predicate %d", (int)p); return;
        }
    }
    define(inst, d);
}

/* value d of width from (signed if s) as an integer of width to, or a float */
static nir_def *convert_int(nir_def *d, unsigned from, int s, unsigned to)
{
    if (to == 1)
        return from == 1 ? d : nir_ine_imm(&b, nir_iand_imm(&b, d, 1), 0);
    if (from == 1)
        return zx(s ? nir_ineg(&b, nir_b2i32(&b, d)) : nir_b2i32(&b, d), to);
    return zx(s ? sx(d, from) : d, to);
}

static nir_def *int_to_float(nir_def *d, unsigned from, int s)
{
    if (from == 1)
        return s ? nir_fneg(&b, nir_b2f32(&b, d)) : nir_b2f32(&b, d);
    return s ? nir_i2f32(&b, sx(d, from)) : nir_u2f32(&b, d);
}

/*
 * v679 (GPU design 58.3): a constant sampler: a global with an i64 state, maybe behind casts or a load. Bits 0-8: address mode s, t, r (1 clamp
 * to edge, 2 repeat), 9-10 mag, 11-12 min filter (1 linear); the rest must be the defaults seen (no mip filter, no compare, normalized
 * coordinates). Anything else stops with the value; the pictures of R3b check the meaning. Returns the sampler unit.
 */
static unsigned constant_sampler(LLVMValueRef v, unsigned texture)
{
    while (LLVMIsAConstantExpr(v) || (LLVMIsAInstruction(v) && (LLVMGetInstructionOpcode(v) == LLVMBitCast ||
           LLVMGetInstructionOpcode(v) == LLVMAddrSpaceCast || LLVMGetInstructionOpcode(v) == LLVMLoad)))
        v = LLVMGetOperand(v, 0);
    LLVMValueRef init = LLVMIsAGlobalVariable(v) ? LLVMGetInitializer(v) : NULL;
    if (!init || !LLVMIsAConstantInt(init))
        stop("sample: the sampler is not an argument or a constant");
    const unsigned long long x = LLVMConstIntGetZExtValue(init);
    const unsigned s = x & 7, t = x >> 3 & 7, r = x >> 6 & 7, mag = x >> 9 & 3, min = x >> 11 & 3;
    if ((x & ~0x1fffull) != 0x807bff0000080000ull || s < 1 || s > 2 || t < 1 || t > 2 || r < 1 || r > 2 || mag > 1 || min > 1)
        stop("sample: constant sampler 0x%llx", x);
    for (unsigned i = 0; i < constants.n; i++)
        if (constant_value[i] == x)
            return constants.smp[i].unit;
    uint32_t used = argument_samplers;
    for (unsigned i = 0; i < constants.n; i++)
        used |= 1u << constants.smp[i].unit;
    unsigned unit = 0;
    while (unit < N10AIR_SLOTS && used >> unit & 1u)
        unit++;
    if (unit == N10AIR_SLOTS || constants.n == N10AIR_SLOTS)
        stop("sample: too many samplers");
    constant_value[constants.n] = x;
    constants.smp[constants.n++] = (struct n10air_sampler){ unit, s, t, r, mag, min, texture };
    return unit;
}

static nir_def *sample(LLVMValueRef inst, unsigned nargs, unsigned dims)
{
    struct value *t = nargs >= 3 ? find(LLVMGetOperand(inst, 0)) : NULL, *s = nargs >= 3 ? find(LLVMGetOperand(inst, 1)) : NULL;
    if (!t || t->kind != V_TEX)
        stop("sample: the texture is not an argument");
    if (t->index == NULL_TEXTURE)
        return nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f);
    if (s && s->kind != V_SMP)
        stop("sample: the sampler is not an argument or a constant");
    const unsigned smp = s ? (unsigned)s->index : constant_sampler(LLVMGetOperand(inst, 1), (unsigned)t->index);
    nir_def *coord = vec_of(LLVMGetOperand(inst, 2)), *extra = NULL;
    if (coord->num_components != dims)
        stop("sample: coordinate of %u", coord->num_components);
    /* after the coordinate: flags and offset; the first float is the bias, or the level when the flag before it is true */
    int flag = 0, level = 0, floats = 0;
    for (unsigned i = 3; i < nargs; i++) {
        LLVMValueRef a = LLVMGetOperand(inst, i);
        LLVMTypeRef type = LLVMTypeOf(a);
        if (LLVMGetTypeKind(type) == LLVMVectorTypeKind) {
            if (!LLVMIsAConstantAggregateZero(a) && !LLVMIsUndef(a))
                stop("sample: offset");
        } else if (LLVMGetTypeKind(type) == LLVMIntegerTypeKind && LLVMGetIntTypeWidth(type) == 1) {
            if (!LLVMIsAConstantInt(a))
                stop("sample: computed flag");
            flag = LLVMConstIntGetZExtValue(a) != 0;
        } else if (is_float(type) && !floats++) {
            level = flag;
            if (!level && LLVMIsAConstantFP(a)) {
                LLVMBool loses;
                const double v = LLVMConstRealGetDouble(a, &loses);
                if (v == 0.0 || v != v)
                    continue;                   /* no bias (a NaN counts as 0) */
            }
            extra = vec_of(a);
        }
    }
    nir_tex_instr *tex = nir_tex_instr_create(b.shader, extra ? 2 : 1);
    tex->op = !extra ? nir_texop_tex : level ? nir_texop_txl : nir_texop_txb;
    tex->sampler_dim = dims == 3u ? GLSL_SAMPLER_DIM_3D : GLSL_SAMPLER_DIM_2D;
    tex->dest_type = nir_type_float32;
    tex->coord_components = dims;
    if (units >> t->index & 1u && (units3 >> t->index & 1u) != (dims == 3u))
        stop("sample: unit %d as 2D and 3D", t->index);
    units |= 1u << t->index;
    units3 |= (dims == 3u ? 1u : 0u) << t->index;
    tex->texture_index = t->index;
    tex->sampler_index = smp;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
    if (extra)
        tex->src[1] = nir_tex_src_for_ssa(level ? nir_tex_src_lod : nir_tex_src_bias, extra);
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(&b, &tex->instr);
    return &tex->def;
}

/* the dot separated parts of "air.<name>[.<kind>].<type>..." */
struct parts { char p[7][32]; unsigned n; };      /* "sample_texture_2d" is 17 characters */

static void split(const char *s, struct parts *out)
{
    memset(out, 0, sizeof(*out));
    while (*s && out->n < 7) {
        const size_t len = strcspn(s, ".");
        snprintf(out->p[out->n++], sizeof(out->p[0]), "%.*s", (int)len, s);
        s += len + (s[len] == '.');
    }
}

static void call(LLVMValueRef inst)
{
    size_t len;
    const char *full = LLVMGetValueName2(LLVMGetCalledValue(inst), &len);
    const unsigned nargs = (unsigned)LLVMGetNumOperands(inst) - 1;      /* the last operand is the callee */

    if (!strcmp(full, "air.discard_fragment")) {
        nir_terminate_if(&b, block_cond);
        b.shader->info.fs.uses_discard = true;
        return;
    }
    /* a call whose result nothing uses has no effect here, unless it writes */
    if (!LLVMGetFirstUse(inst)) {
        if (strstr(full, "write") || strstr(full, "atomic") || strstr(full, "store"))
            stop("call %.80s", full);
        return;
    }
    const int air = !strncmp(full, "air.", 4), llvm = !strncmp(full, "llvm.", 5);
    if (!air && !llvm)
        stop("call of a function");
    const char *s = full + (air ? 4 : 5);
    if (!strncmp(s, "fast_", 5))
        s += 5;
    struct parts p;
    split(s, &p);
    const char *f = p.p[0];
    nir_def *a[3] = { NULL, NULL, NULL }, *d = NULL;

    if ((!strncmp(f, "sample_texture_2d", 17) || !strncmp(f, "sample_texture_3d", 17)) && !f[17]) {
        if (p.p[1][0] != 'v' || !strchr(p.p[1], 'f'))
            stop("call %.80s", full);
        d = sample(inst, nargs, f[15] == '3' ? 3u : 2u);
        if (LLVMGetTypeKind(LLVMTypeOf(inst)) == LLVMStructTypeKind) {
            struct value *x = add(inst);
            x->kind = V_STRUCT;
            x->member[0] = d;
            x->member[1] = nir_imm_int(&b, 0);
        } else {
            define(inst, d);
        }
        return;
    }
    if (!strncmp(f, "get_null_texture", 16)) {
        struct value *x = add(inst);
        x->kind = V_TEX;
        x->index = NULL_TEXTURE;
        return;
    }
    if (!strncmp(f, "is_null_texture", 15)) {
        struct value *t = nargs ? find(LLVMGetOperand(inst, 0)) : NULL;
        if (!t || t->kind != V_TEX)
            stop("call %.80s", full);
        define(inst, nir_imm_bool(&b, t->index == NULL_TEXTURE));
        return;
    }
    if (nargs < 1 || nargs > 3)
        stop("call %.80s", full);
    LLVMValueRef first = LLVMGetOperand(inst, 0);
    for (unsigned i = 0; i < nargs; i++)
        a[i] = vec_of(LLVMGetOperand(inst, i));

    if (!strcmp(f, "convert")) {        /* air.convert.<f|s|u>.<type>.<f|s|u>.<type> */
        const unsigned to = width(LLVMTypeOf(inst)), from = width(LLVMTypeOf(first));
        const char dk = p.p[1][0], sk = p.p[3][0];
        if (strstr(s, ".sat"))
            stop("call %.80s", full);
        if (sk == 'f' && dk == 'f')
            d = a[0];
        else if (sk == 'f')
            d = zx(dk == 's' ? nir_f2i32(&b, a[0]) : nir_f2u32(&b, a[0]), to);
        else if (dk == 'f')
            d = int_to_float(a[0], from, sk == 's');
        else
            d = convert_int(a[0], from, sk == 's', to);
        define(inst, d);
        return;
    }
    if (!is_float(LLVMTypeOf(first)) && (!strcmp(f, "min") || !strcmp(f, "max") || !strcmp(f, "clamp") || !strcmp(f, "abs"))) {
        const unsigned w = width(LLVMTypeOf(first));
        const int sign = p.p[1][0] == 's';
        for (unsigned i = 0; i < nargs; i++)
            a[i] = sign ? sx(a[i], w) : a[i];
        if (!strcmp(f, "abs") && nargs == 1)
            d = sign ? nir_iabs(&b, a[0]) : a[0];
        else if (!strcmp(f, "min") && nargs == 2)
            d = sign ? nir_imin(&b, a[0], a[1]) : nir_umin(&b, a[0], a[1]);
        else if (!strcmp(f, "max") && nargs == 2)
            d = sign ? nir_imax(&b, a[0], a[1]) : nir_umax(&b, a[0], a[1]);
        else if (!strcmp(f, "clamp") && nargs == 3)
            d = sign ? nir_imin(&b, nir_imax(&b, a[0], a[1]), a[2]) : nir_umin(&b, nir_umax(&b, a[0], a[1]), a[2]);
        else
            stop("call %.80s", full);
        define(inst, zx(d, w));
        return;
    }
    if (nargs == 1) {
        if (!strcmp(f, "fabs")) d = nir_fabs(&b, a[0]);
        else if (!strcmp(f, "saturate")) d = nir_fsat(&b, a[0]);
        else if (!strcmp(f, "fract")) d = nir_ffract(&b, a[0]);
        else if (!strcmp(f, "floor")) d = nir_ffloor(&b, a[0]);
        else if (!strcmp(f, "ceil")) d = nir_fceil(&b, a[0]);
        else if (!strcmp(f, "trunc")) d = nir_ftrunc(&b, a[0]);
        else if (!strcmp(f, "rint")) d = nir_fround_even(&b, a[0]);
        else if (!strcmp(f, "sqrt")) d = nir_fsqrt(&b, a[0]);
        else if (!strcmp(f, "rsqrt")) d = nir_frsq(&b, a[0]);
        else if (!strcmp(f, "exp2")) d = nir_fexp2(&b, a[0]);
        else if (!strcmp(f, "log2")) d = nir_flog2(&b, a[0]);
        else if (!strcmp(f, "exp")) d = nir_fexp2(&b, nir_fmul_imm(&b, a[0], 1.4426950408889634));
        else if (!strcmp(f, "log")) d = nir_fmul_imm(&b, nir_flog2(&b, a[0]), 0.6931471805599453);
        else if (!strcmp(f, "sign")) d = nir_fsign(&b, a[0]);
        else if (!strcmp(f, "dfdx")) d = n10_ddx(&b, a[0]);
        else if (!strcmp(f, "dfdy")) d = n10_ddy(&b, a[0]);
        else if (!strcmp(f, "fwidth")) d = nir_fadd(&b, nir_fabs(&b, n10_ddx(&b, a[0])), nir_fabs(&b, n10_ddy(&b, a[0])));
        else if (!strcmp(f, "any") || !strcmp(f, "all")) {
            d = nir_channel(&b, a[0], 0);
            for (unsigned i = 1; i < a[0]->num_components; i++)
                d = f[1] == 'n' ? nir_ior(&b, d, nir_channel(&b, a[0], i)) : nir_iand(&b, d, nir_channel(&b, a[0], i));
        }
    } else if (nargs == 2) {
        if (!strcmp(f, "fmin")) d = nir_fmin(&b, a[0], a[1]);
        else if (!strcmp(f, "fmax")) d = nir_fmax(&b, a[0], a[1]);
        else if (!strcmp(f, "dot")) d = nir_fdot(&b, a[0], a[1]);
        else if (!strcmp(f, "powr") || !strcmp(f, "pow")) d = nir_fpow(&b, a[0], a[1]);
        else if (!strcmp(f, "fmod")) d = nir_frem(&b, a[0], a[1]);
        else if (!strcmp(f, "step")) d = nir_b2f32(&b, nir_fge(&b, a[1], a[0]));
    } else {
        if (!strcmp(f, "clamp")) d = nir_fmin(&b, nir_fmax(&b, a[0], a[1]), a[2]);
        else if (!strcmp(f, "mix")) d = nir_flrp(&b, a[0], a[1], a[2]);
        else if (!strcmp(f, "fmuladd") || !strcmp(f, "fma")) d = nir_fadd(&b, nir_fmul(&b, a[0], a[1]), a[2]);
    }
    if (!d) {
        gap(inst, "call %.56s", full);
        return;
    }
    define(inst, d);
}

static unsigned block_index(LLVMBasicBlockRef bb)
{
    for (unsigned i = 0; i < nblocks; i++)
        if (blocks[i] == bb)
            return i;
    stop("unknown block");
    return 0;
}

/* v691: what an incoming value of a phi stands for; a pointer keeps its buffer in *ubo (-1 = none yet) and gives its offset */
static nir_def *phi_value(LLVMValueRef in, int *ubo)
{
    struct value *s = find(in);

    if (!s || s->kind != V_PTR)
        return vec_of(in);
    if (*ubo >= 0 && *ubo != s->index)
        stop("phi of two buffers");
    *ubo = s->index;
    return s->def;
}

static void phi(LLVMValueRef inst)
{
    const unsigned n = LLVMCountIncoming(inst);
    const int members = LLVMGetTypeKind(LLVMTypeOf(inst)) == LLVMStructTypeKind ? (int)LLVMCountStructElementTypes(LLVMTypeOf(inst)) : 0;
    nir_def *val = NULL, *m[MAX_MEMBERS] = { NULL };

    int ubo = -1;

    if (members > MAX_MEMBERS)
        stop("phi of a large struct");
    for (unsigned i = 0; i < n; i++) {
        nir_def *c = edge[block_index(LLVMGetIncomingBlock(inst, i))][block_now];
        if (!c)
            continue;           /* a block that cannot be reached */
        LLVMValueRef in = LLVMGetIncomingValue(inst, i);
        if (members) {
            struct value *s = find(in);
            if (!s || s->kind != V_STRUCT)
                stop_at("phi of a struct", inst);
            for (int k = 0; k < members; k++) {
                nir_def *d = s->member[k];
                m[k] = !m[k] ? d : d ? pick(c, d, m[k]) : m[k];
            }
        } else {
            nir_def *d = phi_value(in, &ubo);
            val = val ? pick(c, d, val) : d;
        }
    }
    if (members) {
        struct value *x = add(inst);
        x->kind = V_STRUCT;
        memcpy(x->member, m, sizeof(m));
    } else {
        if (!val)
            stop_at("phi", inst);
        if (ubo >= 0) {
            struct value *x = add(inst);
            x->kind = V_PTR;
            x->index = ubo;
            x->def = val;
        } else {
            define(inst, val);
        }
    }
}

static void instruction(LLVMValueRef inst)
{
    LLVMOpcode op = LLVMGetInstructionOpcode(inst);
    nir_def *c[4];
    switch (op) {
    case LLVMGetElementPtr:
        gep(inst);
        return;
    case LLVMBitCast: {
        struct value *s = find(LLVMGetOperand(inst, 0));
        if (!s && LLVMIsAGlobalVariable(LLVMGetOperand(inst, 0)))
            return;                     /* v679: a cast of a constant sampler; sample() follows it */
        if (s && s->kind != V_DEF) {
            const struct value copy = *s;
            struct value *x = add(inst);
            *x = copy;
            x->v = inst;
        } else {
            LLVMTypeRef from = LLVMTypeOf(LLVMGetOperand(inst, 0)), to = LLVMTypeOf(inst);
            nir_def *d = vec_of(LLVMGetOperand(inst, 0));
            /* half is a float32 here, so its bits are not the value's */
            if (width(from) != width(to) || components(from) != components(to) || (width(to) == 16 && is_float(from) != is_float(to)))
                stop("bitcast of half or to another shape");
            define(inst, d);
        }
        return;
    }
    case LLVMLoad:
        load(inst);
        return;
    case LLVMFAdd:
    case LLVMFSub:
    case LLVMFMul:
    case LLVMFDiv:
    case LLVMFRem: {
        nir_def *l = vec_of(LLVMGetOperand(inst, 0)), *r = vec_of(LLVMGetOperand(inst, 1));
        define(inst, op == LLVMFAdd ? nir_fadd(&b, l, r) : op == LLVMFSub ? nir_fsub(&b, l, r)
                   : op == LLVMFMul ? nir_fmul(&b, l, r) : op == LLVMFDiv ? nir_fdiv(&b, l, r) : nir_frem(&b, l, r));
        return;
    }
    case LLVMFNeg:
        define(inst, nir_fneg(&b, vec_of(LLVMGetOperand(inst, 0))));
        return;
    case LLVMAdd:
    case LLVMSub:
    case LLVMMul:
    case LLVMUDiv:
    case LLVMSDiv:
    case LLVMURem:
    case LLVMSRem:
    case LLVMShl:
    case LLVMLShr:
    case LLVMAShr:
    case LLVMAnd:
    case LLVMOr:
    case LLVMXor:
        integer_op(inst, op);
        return;
    case LLVMICmp:
    case LLVMFCmp:
        compare(inst, op);
        return;
    case LLVMZExt:
    case LLVMSExt:
    case LLVMTrunc: {
        LLVMValueRef s = LLVMGetOperand(inst, 0);
        (void)components(LLVMTypeOf(inst));
        unsigned to = width(LLVMTypeOf(inst)), from = width(LLVMTypeOf(s));
        nir_def *d = vec_of(s);
        /* 64 bits (indices) stay 32 */
        define(inst, convert_int(d, from > 32 ? 32 : from, op == LLVMSExt, to > 32 ? 32 : to));
        return;
    }
    case LLVMFPExt:
    case LLVMFPTrunc:
        (void)components(LLVMTypeOf(inst));
        define(inst, vec_of(LLVMGetOperand(inst, 0)));
        return;
    case LLVMFPToUI:
    case LLVMFPToSI: {
        nir_def *s = vec_of(LLVMGetOperand(inst, 0));
        define(inst, zx(op == LLVMFPToSI ? nir_f2i32(&b, s) : nir_f2u32(&b, s), width(LLVMTypeOf(inst))));
        return;
    }
    case LLVMUIToFP:
    case LLVMSIToFP: {
        LLVMValueRef s = LLVMGetOperand(inst, 0);
        define(inst, int_to_float(vec_of(s), width(LLVMTypeOf(s)), op == LLVMSIToFP));
        return;
    }
    case LLVMSelect: {
        nir_def *cond = vec_of(LLVMGetOperand(inst, 0)), *y = vec_of(LLVMGetOperand(inst, 1)), *n = vec_of(LLVMGetOperand(inst, 2));
        define(inst, pick(cond, y, n));
        return;
    }
    case LLVMPHI:
        phi(inst);
        return;
    case LLVMCall:
        call(inst);
        return;
    case LLVMExtractElement: {
        nir_def *v = vec_of(LLVMGetOperand(inst, 0));
        /* v693 (114.4): a computed index too; outside the vector the value is undefined (no memory is read) */
        define(inst, nir_vector_extract(&b, v, nir_u2u32(&b, vec_of(LLVMGetOperand(inst, 1)))));
        return;
    }
    case LLVMInsertElement: {
        nir_def *v = vec_of(LLVMGetOperand(inst, 0)), *e = vec_of(LLVMGetOperand(inst, 1));
        define(inst, nir_vector_insert(&b, v, e, nir_u2u32(&b, vec_of(LLVMGetOperand(inst, 2)))));
        return;
    }
    case LLVMShuffleVector: {
        unsigned n = components(LLVMTypeOf(inst));
        nir_def *l = vec_of(LLVMGetOperand(inst, 0)), *r = vec_of(LLVMGetOperand(inst, 1));
        for (unsigned i = 0; i < n; i++) {
            int m = shuffle_mask(inst, i);
            c[i] = m < 0 ? nir_undef(&b, 1, l->bit_size)
                 : (unsigned)m < l->num_components ? nir_channel(&b, l, m) : nir_channel(&b, r, m - l->num_components);
        }
        define(inst, nir_vec(&b, c, n));
        return;
    }
    case LLVMExtractValue: {
        struct value *s = find(LLVMGetOperand(inst, 0));
        if (!s || s->kind != V_STRUCT || LLVMGetNumIndices(inst) != 1 || LLVMGetIndices(inst)[0] >= MAX_MEMBERS ||
            !s->member[LLVMGetIndices(inst)[0]])
            stop_at("extractvalue", inst);
        define(inst, s->member[LLVMGetIndices(inst)[0]]);
        return;
    }
    case LLVMInsertValue: {
        LLVMValueRef agg = LLVMGetOperand(inst, 0);
        struct value *s = find(agg), old = { 0 };
        if (s)
            old = *s;
        else if (!LLVMIsUndef(agg))
            stop_at("aggregate", inst);
        if (LLVMGetNumIndices(inst) != 1 || LLVMGetIndices(inst)[0] >= MAX_MEMBERS)
            stop_at("instruction", inst);
        nir_def *d = vec_of(LLVMGetOperand(inst, 1));
        struct value *x = add(inst);
        x->kind = V_STRUCT;
        memcpy(x->member, old.member, sizeof(old.member));
        x->member[LLVMGetIndices(inst)[0]] = d;
        return;
    }
    default:
        gap(inst, "instruction %s", opname(inst));
    }
}

/* ---- control flow ---- */

static void visit(unsigned i)
{
    state[i] = 1;
    LLVMValueRef term = LLVMGetBasicBlockTerminator(blocks[i]);
    const unsigned n = term ? LLVMGetNumSuccessors(term) : 0;
    for (unsigned k = 0; k < n; k++) {
        const unsigned s = block_index(LLVMGetSuccessor(term, k));
        if (state[s] == 1)
            back_edge[i][s] = header[s] = 1;
        else if (!state[s])
            visit(s);
    }
    state[i] = 2;
    order[norder++] = i;            /* post order: walked backwards */
}

static void add_edge(LLVMBasicBlockRef to, nir_def *cond)
{
    nir_def **e = &edge[block_now][block_index(to)];
    *e = *e ? nir_ior(&b, *e, cond) : cond;
}

static void terminator(LLVMValueRef term)
{
    switch (LLVMGetInstructionOpcode(term)) {
    case LLVMRet:
        returns[nreturns].inst = term;
        returns[nreturns++].cond = block_cond;
        return;
    case LLVMBr:
        if (LLVMIsConditional(term)) {
            nir_def *c = vec_of(LLVMGetCondition(term));
            add_edge(LLVMGetSuccessor(term, 0), nir_iand(&b, block_cond, c));
            add_edge(LLVMGetSuccessor(term, 1), nir_iand(&b, block_cond, nir_inot(&b, c)));
        } else {
            add_edge(LLVMGetSuccessor(term, 0), block_cond);
        }
        return;
    case LLVMSwitch: {
        nir_def *v = vec_of(LLVMGetOperand(term, 0)), *any = nir_imm_bool(&b, false);
        const unsigned n = LLVMGetNumSuccessors(term);
        for (unsigned k = 1; k < n; k++) {
            nir_def *is = nir_ieq(&b, v, vec_of(LLVMGetOperand(term, 2 * k)));
            any = nir_ior(&b, any, is);
            add_edge(LLVMGetSuccessor(term, k), nir_iand(&b, block_cond, is));
        }
        add_edge(LLVMGetSuccessor(term, 0), nir_iand(&b, block_cond, nir_inot(&b, any)));
        return;
    }
    case LLVMUnreachable:
        return;
    default:
        stop("terminator");
    }
}

/* v691 (gpu-port 105.4): block i is in the loop of header h, and so are its predecessors up to h */
static void grow(unsigned h, unsigned i)
{
    if (i == h || member[h][i])
        return;
    if (!i)
        stop("loop shape");         /* a way into the loop that does not pass its header */
    member[h][i] = 1;
    for (unsigned p = 0; p < nblocks; p++) {
        LLVMValueRef term = LLVMGetBasicBlockTerminator(blocks[p]);
        const unsigned n = state[p] && term ? LLVMGetNumSuccessors(term) : 0;
        for (unsigned k = 0; k < n; k++)
            if (block_index(LLVMGetSuccessor(term, k)) == i) {
                grow(h, p);
                break;
            }
    }
}

/* the instructions of block i from `from` on, then its terminator */
static void run_block(unsigned i, nir_def *cond, LLVMValueRef from)
{
    LLVMValueRef term = LLVMGetBasicBlockTerminator(blocks[i]);

    block_now = i;
    block_cond = cond;
    if (!block_cond)
        stop("block without a way in");
    for (LLVMValueRef v = from; v && v != term; v = LLVMGetNextInstruction(v))
        instruction(v);
    if (!term)
        stop("no terminator");
    terminator(term);
}

/* the OR of the conditions of the edges into i from inside (in = 1) or outside the loop of i; NULL = no edge */
static nir_def *way_in(unsigned i, int in)
{
    nir_def *c = NULL;

    for (unsigned p = 0; p < nblocks; p++)
        if (edge[p][i] && (in < 0 || member[i][p] == in))
            c = c ? nir_ior(&b, c, edge[p][i]) : edge[p][i];
    return c;
}

/* a header phi's value from the incoming edges inside (1) or outside (0) its loop; NULL = none */
static nir_def *loop_value(LLVMValueRef inst, unsigned h, int in, int *ubo)
{
    nir_def *val = NULL;

    for (unsigned i = 0; i < LLVMCountIncoming(inst); i++) {
        const unsigned p = block_index(LLVMGetIncomingBlock(inst, i));
        nir_def *c = edge[p][h];
        if (!c || member[h][p] != in)
            continue;
        nir_def *d = phi_value(LLVMGetIncomingValue(inst, i), ubo);
        val = val ? pick(c, d, val) : d;
    }
    return val;
}

static nir_variable *loop_var(const nir_def *d)
{
    const enum glsl_base_type base = d->bit_size == 1 ? GLSL_TYPE_BOOL : d->bit_size == 8 ? GLSL_TYPE_UINT8
                                     : d->bit_size == 16 ? GLSL_TYPE_UINT16 : d->bit_size == 64 ? GLSL_TYPE_UINT64 : GLSL_TYPE_UINT;

    return nir_local_variable_create(b.impl, glsl_vector_type(base, d->num_components), "l");
}

static void emit(unsigned h);

/*
 * The loop of header h as a NIR loop: the header phis and "the header is active" are variables, set before the loop from the edges from
 * outside and at the end of a round from the back edges. All blocks of the loop are written inside, still with their conditions. The only
 * break is at the end, so the values of an invocation's last round are the ones seen after the loop.
 */
static void loop(unsigned h)
{
    LLVMValueRef phis[MAX_LOOP_PHIS], inst = LLVMGetFirstInstruction(blocks[h]);
    nir_variable *var[MAX_LOOP_PHIS];
    int ubo[MAX_LOOP_PHIS];
    unsigned n = 0;
    nir_def *in = way_in(h, 0);

    if (!in)
        stop("block without a way in");
    looped = 1;
    for (; inst && LLVMGetInstructionOpcode(inst) == LLVMPHI; inst = LLVMGetNextInstruction(inst), n++) {
        if (n == MAX_LOOP_PHIS)
            stop("more than %u loop phis", MAX_LOOP_PHIS);
        if (LLVMGetTypeKind(LLVMTypeOf(inst)) == LLVMStructTypeKind)
            stop("loop phi of a struct");
        phis[n] = inst;
        ubo[n] = -1;
        nir_def *d = loop_value(inst, h, 0, &ubo[n]);
        if (!d)
            stop("loop phi without a start");
        var[n] = loop_var(d);
        nir_store_var(&b, var[n], d, BITFIELD_MASK(d->num_components));
    }
    nir_variable *active = loop_var(in), *rounds = nir_local_variable_create(b.impl, glsl_uint_type(), "n");
    nir_store_var(&b, active, in, 1);
    nir_store_var(&b, rounds, nir_imm_int(&b, 0), 1);

    nir_loop *l = nir_push_loop(&b);
    for (unsigned i = 0; i < n; i++) {
        nir_def *d = nir_load_var(&b, var[i]);
        if (ubo[i] >= 0) {
            struct value *x = add(phis[i]);
            x->kind = V_PTR;
            x->index = ubo[i];
            x->def = d;
        } else {
            define(phis[i], d);
        }
    }
    run_block(h, nir_load_var(&b, active), inst);
    for (unsigned at = norder; at--;)
        if (member[h][order[at]] && !done[order[at]])
            emit(order[at]);

    nir_def *again = way_in(h, 1), *next[MAX_LOOP_PHIS];
    if (!again)
        again = nir_imm_bool(&b, false);
    for (unsigned i = 0; i < n; i++) {          /* all new values first: one phi may use another */
        next[i] = loop_value(phis[i], h, 1, &ubo[i]);
        if (next[i] && (next[i]->bit_size != glsl_get_bit_size(var[i]->type) || next[i]->num_components != glsl_get_vector_elements(var[i]->type)))
            stop("loop phi types");
    }
    for (unsigned i = 0; i < n; i++)
        if (next[i])
            nir_store_var(&b, var[i], next[i], BITFIELD_MASK(next[i]->num_components));
    nir_store_var(&b, active, again, 1);
    nir_def *count = nir_iadd_imm(&b, nir_load_var(&b, rounds), 1);
    nir_store_var(&b, rounds, count, 1);
    nir_push_if(&b, nir_ior(&b, nir_inot(&b, again), nir_uge(&b, count, nir_imm_int(&b, MAX_ROUNDS))));
    nir_jump(&b, nir_jump_break);
    nir_pop_if(&b, NULL);
    nir_pop_loop(&b, l);
}

static void emit(unsigned i)
{
    done[i] = 1;
    if (header[i])
        loop(i);
    else
        run_block(i, i ? way_in(i, -1) : nir_imm_bool(&b, true), LLVMGetFirstInstruction(blocks[i]));
}

/* every instruction of the function, block by block in topological order; the blocks of a loop together, at their header */
static void body(LLVMValueRef fn)
{
    nblocks = norder = nreturns = 0;
    looped = 0;
    memset(edge, 0, sizeof(edge));
    memset(state, 0, sizeof(state));
    memset(back_edge, 0, sizeof(back_edge));
    memset(member, 0, sizeof(member));
    memset(header, 0, sizeof(header));
    memset(done, 0, sizeof(done));
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) {
        if (nblocks == MAX_BLOCKS)
            stop("more than %u blocks", MAX_BLOCKS);
        blocks[nblocks++] = bb;
    }
    if (!nblocks)
        stop("no blocks");
    visit(0);
    for (unsigned h = 0; h < nblocks; h++)
        if (header[h]) {
            for (unsigned p = 0; p < nblocks; p++)
                if (back_edge[p][h])
                    grow(h, p);
            member[h][h] = 1;
        }
    for (unsigned at = norder; at--;)
        if (!done[order[at]])
            emit(order[at]);
    if (!nreturns)
        stop("no ret");
}

/* ---- metadata ---- */

static unsigned node(LLVMValueRef md, LLVMValueRef *ops, unsigned cap)
{
    unsigned n = md ? LLVMGetMDNodeNumOperands(md) : 0;
    if (n > cap)
        stop("metadata node with %u operands", n);
    if (n)
        LLVMGetMDNodeOperands(md, ops);
    return n;
}

static const char *str(LLVMValueRef md)
{
    static char ring[4][128];
    static unsigned next;
    unsigned len = 0;
    const char *s = md && LLVMIsAMDString(md) ? LLVMGetMDString(md, &len) : NULL;
    char *out = ring[next++ % 4];
    snprintf(out, sizeof(ring[0]), "%.*s", (int)len, s ? s : "");
    return out;
}

static int has(LLVMValueRef *ops, unsigned n, const char *what)
{
    for (unsigned i = 0; i < n; i++)
        if (!strcmp(str(ops[i]), what))
            return (int)i;
    return -1;
}

static unsigned location(LLVMValueRef *ops, unsigned n)
{
    int at = has(ops, n, "air.location_index");
    if (at < 0 || at + 1 >= (int)n)
        stop("no air.location_index");
    return (unsigned)LLVMConstIntGetZExtValue(ops[at + 1]);
}

static nir_variable *io_var(nir_variable_mode mode, LLVMTypeRef t, unsigned slot, const char *name)
{
    const unsigned n = components(t);
    if (!is_float(t))
        stop("integer stage input or output");
    nir_variable *var = nir_variable_create(b.shader, mode, glsl_vector_type(GLSL_TYPE_FLOAT, n), name);
    var->data.location = slot;
    return var;
}

/* v682 (gpu-port 71.2): the colour targets; one variable per target, made at the first read (framebuffer fetch) and written at the end */
static nir_variable *target_var[N10AIR_TARGETS];
static unsigned targets, targets_read;

/* the function's arguments, by the metadata */
static void arguments(LLVMValueRef fn, LLVMValueRef list, gl_shader_stage stage, struct n10air_link *link)
{
    LLVMValueRef args[64], a[32];
    unsigned nargs = node(list, args, 64), varying = 0;

    for (unsigned i = 0; i < nargs; i++) {
        unsigned n = node(args[i], a, 32);
        if (n < 2)
            stop("argument metadata");
        unsigned index = (unsigned)LLVMConstIntGetZExtValue(a[0]);
        if (index >= LLVMCountParams(fn))
            stop("argument %u of %u", index, LLVMCountParams(fn));
        LLVMValueRef p = LLVMGetParam(fn, index);
        const char *kind = str(a[1]);
        const int input = stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.fragment_input");
        unsigned slot = input ? varying++ : 0;
        if (!LLVMGetFirstUse(p))
            continue;
        if (!strcmp(kind, "air.buffer")) {
            unsigned ubo = location(a, n);
            if (LLVMGetTypeKind(LLVMTypeOf(p)) != LLVMPointerTypeKind || ubo >= N10AIR_SLOTS)
                stop_at("buffer", p);
            struct value *x = add(p);
            x->kind = V_PTR;
            x->index = (int)ubo;
            x->def = nir_imm_int(&b, 0);
            b.shader->info.num_ubos = MAX2(b.shader->info.num_ubos, ubo + 1);
        } else if (!strcmp(kind, "air.texture") || !strcmp(kind, "air.sampler")) {
            unsigned at = location(a, n);
            if (at >= N10AIR_SLOTS)
                stop("texture or sampler %u", at);
            struct value *x = add(p);
            x->kind = kind[4] == 't' ? V_TEX : V_SMP;
            x->index = (int)at;
            if (x->kind == V_SMP)
                argument_samplers |= 1u << at;
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.vertex_id")) {
            define(p, nir_load_vertex_id(&b));
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.instance_id")) {
            define(p, nir_load_instance_id(&b));
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.vertex_input")) {
            nir_variable *var = io_var(nir_var_shader_in, LLVMTypeOf(p), VERT_ATTRIB_GENERIC0 + location(a, n), "attr");
            define(p, nir_load_var(&b, var));
        } else if (stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.position")) {
            /* v679 (design 57.2): this GPU gives the integer pixel; Metal's position is at the pixel centre */
            define(p, nir_fadd(&b, nir_load_frag_coord(&b), nir_imm_vec4(&b, 0.5f, 0.5f, 0.0f, 0.0f)));
        } else if (input) {
            if (link) {                 /* the same name = the same slot as the vertex output */
                const char *name = str(a[2]);
                for (slot = 0; slot < link->n && strcmp(link->name[slot], name); slot++)
                    ;
                if (slot == link->n)
                    stop("input without a vertex output");
            }
            nir_variable *var = io_var(nir_var_shader_in, LLVMTypeOf(p), VARYING_SLOT_VAR0 + slot, "vary");
            var->data.interpolation = has(a, n, "air.flat") >= 0 ? INTERP_MODE_FLAT
                                    : has(a, n, "air.no_perspective") >= 0 ? INTERP_MODE_NOPERSPECTIVE : INTERP_MODE_SMOOTH;
            define(p, nir_load_var(&b, var));
        } else if (stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.render_target") && n > 2) {
            /* the content of the target under this pixel, loaded once at the start */
            const unsigned t = (unsigned)LLVMConstIntGetZExtValue(a[2]);
            const unsigned nc = components(LLVMTypeOf(p));
            if (!is_float(LLVMTypeOf(p)))
                stop("integer render target");
            if (t < N10AIR_TARGETS && (targets >> t & 1)) {
                if (!target_var[t]) {
                    target_var[t] = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "rt");
                    target_var[t]->data.location = FRAG_RESULT_DATA0 + t;
                    target_var[t]->data.fb_fetch_output = true;
                    target_var[t]->data.access = ACCESS_COHERENT;
                }
                define(p, nir_trim_vector(&b, nir_load_var(&b, target_var[t]), nc));
                targets_read |= 1u << t;
            } else {
                nir_def *zero[4];
                for (unsigned k = 0; k < nc && k < 4; k++)
                    zero[k] = nir_imm_float(&b, 0.0f);
                define(p, nir_vec(&b, zero, nc));
                if (link && t < 32)
                    link->unread |= 1u << t;
            }
        } else {
            stop("argument kind %.60s", kind);
        }
    }
}

/* v681 (gpu-port 67.1 item 2): component i of a returned constant; undef and poison give zero */
static nir_def *const_of(LLVMValueRef v, LLVMTypeRef t)
{
    const unsigned n = components(t), bits = nbits(t);
    const int vector = LLVMGetTypeKind(t) == LLVMVectorTypeKind;
    nir_def *c[4];
    for (unsigned i = 0; i < n; i++) {
        LLVMValueRef e = NULL;
        if (v && !LLVMIsUndef(v) && !LLVMIsAConstantAggregateZero(v)) {
            if (!vector)
                e = v;
            else if (LLVMIsAConstantDataVector(v))
                e = LLVMGetElementAsConstant(v, i);
            else if (LLVMIsAConstantVector(v))
                e = LLVMGetOperand(v, i);
            else
                stop_at("operand", v);
        }
        LLVMBool loses;
        if (!e || LLVMIsUndef(e))
            c[i] = bits == 1 ? nir_imm_bool(&b, false) : nir_imm_intN_t(&b, 0, bits);
        else if (LLVMIsAConstantFP(e))
            c[i] = nir_imm_float(&b, (float)LLVMConstRealGetDouble(e, &loses));        /* half is widened, as in vec_of */
        else if (LLVMIsAConstantInt(e))
            c[i] = bits == 1 ? nir_imm_bool(&b, LLVMConstIntGetZExtValue(e) != 0) : nir_imm_intN_t(&b, (int64_t)LLVMConstIntGetZExtValue(e), bits);
        else
            stop_at("operand", e);
    }
    return nir_vec(&b, c, n);
}

static void outputs(LLVMValueRef list, gl_shader_stage stage, struct n10air_link *link)
{
    LLVMValueRef outs[MAX_MEMBERS], o[32];
    unsigned nouts = node(list, outs, MAX_MEMBERS), varying = 0;
    for (unsigned r = 0; r < nreturns; r++)
        if (!LLVMGetNumOperands(returns[r].inst))       /* v682 (71.2 item 8): a copy in place stays refused */
            stop(targets_read ? "reads a target, writes no colour" : "no return value");
    LLVMTypeRef type = LLVMTypeOf(LLVMGetOperand(returns[0].inst, 0));
    const int is_struct = LLVMGetTypeKind(type) == LLVMStructTypeKind;
    if (nouts != (is_struct ? LLVMCountStructElementTypes(type) : 1))
        stop("outputs");

    for (unsigned i = 0; i < nouts; i++) {
        unsigned n = node(outs[i], o, 32), slot;
        if (!n)
            stop("output metadata");
        const char *kind = str(o[0]);
        if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.position")) {
            slot = VARYING_SLOT_POS;
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.vertex_output")) {
            if (link) {
                if (varying == N10AIR_VARYINGS)
                    stop("too many outputs");
                snprintf(link->name[varying], sizeof(link->name[0]), "%s", str(o[1]));
                link->n = varying + 1;
            }
            slot = VARYING_SLOT_VAR0 + varying++;
        } else if (stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.render_target")) {
            slot = FRAG_RESULT_DATA0 + (unsigned)LLVMConstIntGetZExtValue(o[1]);
        } else {
            stop("output kind %.60s", kind);
        }
        const unsigned target = stage == MESA_SHADER_FRAGMENT ? slot - FRAG_RESULT_DATA0 : 0;
        if (stage == MESA_SHADER_FRAGMENT && (target >= N10AIR_TARGETS || !(targets >> target & 1)))
            continue;               /* v682 (71.2 item 6): the pipeline has no format for this target: the store is dropped */
        nir_def *d = NULL;
        for (unsigned r = 0; r < nreturns; r++) {
            LLVMValueRef v = LLVMGetOperand(returns[r].inst, 0);
            struct value *s = find(v);
            nir_def *one;
            if (is_struct) {
                if (s && s->kind == V_STRUCT && s->member[i]) {
                    one = s->member[i];
                } else if (!s && !LLVMIsAInstruction(v)) {      /* v681: the returned value is a constant */
                    LLVMValueRef m = LLVMIsUndef(v) || LLVMIsAConstantAggregateZero(v) ? NULL : LLVMGetOperand(v, i);
                    one = const_of(m, LLVMStructGetTypeAtIndex(type, i));
                } else {
                    stop("output never written");
                }
            } else {
                one = vec_of(v);
            }
            d = d ? pick(returns[r].cond, one, d) : one;
        }
        const unsigned writemask = BITFIELD_MASK(d->num_components);
        if (stage == MESA_SHADER_FRAGMENT && target_var[target])        /* the same variable that was read */
            nir_store_var(&b, target_var[target], nir_pad_vec4(&b, d), writemask);
        else
            nir_store_var(&b, io_var(nir_var_shader_out, is_struct ? LLVMStructGetTypeAtIndex(type, i) : type, slot, "out"), d,
                          writemask);
    }
}

typedef const nir_shader_compiler_options *(*options_fn)(void *data, gl_shader_stage stage);

/* one module (one vertex or fragment function) -> NIR, inputs and outputs numbered, nothing compiled yet */
static nir_shader *translate(LLVMModuleRef module, options_fn options, void *data, struct n10air_link *link, const char **name_out)
{
    layout = LLVMGetModuleDataLayout(module);

    gl_shader_stage stage = MESA_SHADER_VERTEX;
    const char *name = "air.vertex";
    if (!LLVMGetNamedMetadataNumOperands(module, name)) {
        stage = MESA_SHADER_FRAGMENT;
        name = "air.fragment";
    }
    if (LLVMGetNamedMetadataNumOperands(module, name) != 1)
        stop("not one vertex or fragment function");
    LLVMValueRef entry, e[8];
    LLVMGetNamedMetadataOperands(module, name, &entry);
    if (node(entry, e, 8) < 3 || !e[0] || !LLVMIsAFunction(e[0]))
        stop("entry metadata");
    LLVMValueRef fn = e[0];
    size_t len;
    const char *fname = LLVMGetValueName2(fn, &len);

    nvalues = 0;
    units = units3 = 0;
    argument_samplers = 0;
    constants.n = 0;
    b = nir_builder_init_simple_shader(stage, options(data, stage), "%s", fname);
    if (stage == MESA_SHADER_VERTEX && link)
        link->n = 0;
    block_cond = NULL;
    memset(target_var, 0, sizeof(target_var));
    targets = link ? link->targets : (1u << N10AIR_TARGETS) - 1u;
    targets_read = 0;
    arguments(fn, e[2], stage, link);
    body(fn);
    outputs(e[1], stage, link);

    nir_shader *nir = b.shader;
    if (looped)                     /* v691: shaders without loops keep the NIR of before */
        (void)nir_lower_vars_to_ssa(nir);
    /* a sampler variable per unit, as the GL front end would declare (the TGSI path of the host check reads them) */
    u_foreach_bit(unit, units) {
        nir_variable *var = nir_variable_create(nir, nir_var_uniform,
                                                glsl_sampler_type(units3 >> unit & 1u ? GLSL_SAMPLER_DIM_3D : GLSL_SAMPLER_DIM_2D, false, false,
                                                                  GLSL_TYPE_FLOAT), "t");
        var->data.binding = unit;
    }
    nir_assign_io_var_locations(nir, nir_var_shader_in, &nir->num_inputs, stage);
    nir_assign_io_var_locations(nir, nir_var_shader_out, &nir->num_outputs, stage);
    nir_validate_shader(nir, "n10air");

    if (name_out)
        *name_out = fname;
    return nir;
}

static uint32_t crc32_of(const uint8_t *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int i = 0; i < 8; i++)
            c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
    }
    return ~c;
}

#ifdef N10_AS_LIB
static const nir_shader_compiler_options *screen_options(void *data, gl_shader_stage stage)
{
    struct pipe_screen *screen = data;
    return screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, stage);
}

static LLVMModuleRef parse(const void *bc, size_t len, LLVMContextRef *context)
{
    LLVMModuleRef module = NULL;

#ifdef N10_APPLE_LLVM
    const char *missing = n10llvm_load();
    if (missing)
        stop("no %s", missing);
#endif
    *context = LLVMContextCreate();
    LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(bc, len, "f");
    if (LLVMParseBitcodeInContext2(*context, buffer, &module))
        stop("not bitcode");
    LLVMDisposeMemoryBuffer(buffer);
    return module;
}

/* NULL = stopped, the reason in why. The NIR is the caller's (ralloc). */
nir_shader *n10air_nir(const void *bc, size_t len, struct pipe_screen *screen, struct n10air_link *link, char *why, size_t cap)
{
    static LLVMContextRef context;
    static LLVMModuleRef module;
    static nir_shader *nir;

    context = NULL;
    module = NULL;
    nir = NULL;
    b.shader = NULL;
    gaps[0] = 0;
    ngaps = 0;
    if (setjmp(escape)) {
        ralloc_free(b.shader);
        if (module)
            LLVMDisposeModule(module);
        if (context)
            LLVMContextDispose(context);
        snprintf(why, cap, "%s%s%s", gaps, gaps[0] ? "; " : "", stopped);
        return NULL;
    }
    module = parse(bc, len, &context);
    nir = translate(module, screen_options, screen, link, NULL);
    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    if (ngaps) {
        ralloc_free(nir);
        snprintf(why, cap, "%s", gaps);
        return NULL;
    }
    return nir;
}

/* GPU design 54.4: one function of a pipeline. Its CRC, size, blocks, instructions, half values, argument kinds (b buffer, t texture,
 * s sampler, p position, v vertex_id, i instance_id, n vertex input, f fragment input, ? other), MTL_FC_INIT globals still read, and
 * whether it translates (else why). Names, counts and reasons only; no instruction text. */
void n10air_survey(const void *bc, size_t len, const char *name, struct pipe_screen *screen, struct n10air_link *link, n10g_say_fn say)
{
    static const char *const kinds[] = { "air.vertex", "air.fragment", "air.kernel" };
    static const char *const known[] = { "air.buffer", "air.texture", "air.sampler", "air.position", "air.vertex_id",
                                         "air.instance_id", "air.vertex_input", "air.fragment_input" };
    static LLVMContextRef context;
    static LLVMModuleRef module;
    char line[150], why[112], args[64] = "";
    unsigned blocks_seen = 0, insts = 0, half = 0, fc = 0, fcused = 0;

    if (setjmp(escape)) {
        snprintf(line, sizeof(line), "N678S %.6s stop %.80s", name, stopped);
        say(line);
        return;
    }
    module = parse(bc, len, &context);
    for (LLVMValueRef g = LLVMGetFirstGlobal(module); g; g = LLVMGetNextGlobal(g)) {
        size_t n = 0;
        const char *s = LLVMGetValueName2(g, &n);
        if (strstr(s, "MTL_FC_INIT")) {
            fc++;
            fcused += LLVMGetFirstUse(g) != NULL;
        }
    }
    for (unsigned k = 0; k < 3; k++) {
        LLVMValueRef entry[1], e[8], list[64], a[32];
        if (LLVMGetNamedMetadataNumOperands(module, kinds[k]) != 1)
            continue;
        LLVMGetNamedMetadataOperands(module, kinds[k], entry);
        const unsigned ne = node(entry[0], e, 8);
        if (ne < 1 || !e[0] || !LLVMIsAFunction(e[0]))
            continue;
        const unsigned na = ne > 2 ? node(e[2], list, 64) : 0;
        size_t at = 0;
        for (unsigned i = 0; i < na && at + 2 < sizeof(args); i++) {
            const unsigned m = node(list[i], a, 32);
            const char *kind = m > 1 ? str(a[1]) : "";
            unsigned t = 0;
            while (t < 8 && strcmp(kind, known[t]))
                t++;
            args[at++] = "btspvinf?"[t];
            args[at] = 0;
        }
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(e[0]); bb; bb = LLVMGetNextBasicBlock(bb)) {
            blocks_seen++;
            for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) {
                LLVMTypeRef t = LLVMTypeOf(i);
                insts++;
                half += LLVMGetTypeKind(scalar_of(t)) == LLVMHalfTypeKind;
            }
        }
    }
    snprintf(line, sizeof(line), "N678S %.6s crc=%08x bytes=%u blk=%u ins=%u half=%u args=%s fc=%u/%u", name,
             crc32_of(bc, len), (unsigned)len, blocks_seen, insts, half, args, fcused, fc);
    say(line);
    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    /* one function alone has no vertex outputs to match: no link, or every fragment input would stop it */
    (void)link;
    nir_shader *nir = n10air_nir(bc, len, screen, NULL, why, sizeof(why));
    snprintf(line, sizeof(line), "N678S %.6s xl=%.110s", name, nir ? "ok" : why);
    say(line);
    ralloc_free(nir);
}
#else
static const nir_shader_compiler_options *host_options(void *data, gl_shader_stage stage)
{
    (void)data;
    (void)stage;
    return &bifrost_nir_options_v6;
}

/* the driver's part for the system values: a 64 x 64 viewport (as n10mesa_probe.c) and no base vertex (the vertex
 * offset that bifrost_preprocess_nir adds to vertex_id) */
static bool viewport(nir_builder *bb, nir_intrinsic_instr *intr, void *data)
{
    (void)data;
    if (intr->intrinsic == nir_intrinsic_load_rt_conversion_pan) {    /* v682: a gallium system value */
        bb->cursor = nir_before_instr(&intr->instr);
        nir_def_rewrite_uses(&intr->def, nir_imm_int(bb, 0));
        nir_instr_remove(&intr->instr);
        return true;
    }
    if (intr->intrinsic == nir_intrinsic_load_converted_output_pan)   /* v682 gate: the read is in the shader */
        printf("AIRL target=%u\n", nir_intrinsic_io_semantics(intr).location - FRAG_RESULT_DATA0);
    int offset = intr->intrinsic == nir_intrinsic_load_raw_vertex_offset_pan;
    if (!offset && intr->intrinsic != nir_intrinsic_load_viewport_scale && intr->intrinsic != nir_intrinsic_load_viewport_offset)
        return false;
    bb->cursor = nir_before_instr(&intr->instr);
    nir_def_rewrite_uses(&intr->def, offset ? nir_imm_int(bb, 0) : nir_imm_vec3(bb, 32.0f, 32.0f, 0.5f));
    nir_instr_remove(&intr->instr);
    return true;
}

int main(int argc, char **argv)
{
    char *message = NULL;
    LLVMMemoryBufferRef buffer;
    LLVMModuleRef module;
    if (argc != 2)
        stop("usage: n10air <function.bc>");
    LLVMContextRef context = LLVMContextCreate();
    if (LLVMCreateMemoryBufferWithContentsOfFile(argv[1], &buffer, &message))
        stop("%s", message);
    if (LLVMParseBitcodeInContext2(context, buffer, &module))
        stop("not bitcode: %s", argv[1]);
    glsl_type_singleton_init_or_ref();
    const char *fname = "";
    nir_shader *nir = translate(module, host_options, NULL, NULL, &fname);
    gl_shader_stage stage = nir->info.stage;
    nir_print_shader(nir, stderr);

    bifrost_preprocess_nir(nir, GPU_ID);
    nir_shader_intrinsics_pass(nir, viewport, nir_metadata_control_flow, NULL);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    struct panfrost_compile_inputs inputs;
    memset(&inputs, 0, sizeof(inputs));
    inputs.gpu_id = GPU_ID;
    struct pan_shader_info info;
    memset(&info, 0, sizeof(info));
    info.stage = stage;
    struct util_dynarray binary;
    util_dynarray_init(&binary, NULL);
    bifrost_compile_shader_nir(nir, &inputs, &binary, &info);
    if (!binary.size)
        stop("empty binary");
    printf("AIR %s %s bytes=%u crc=%08x\n", fname, stage == MESA_SHADER_VERTEX ? "vertex" : "fragment", binary.size,
           crc32_of(binary.data, binary.size));
    util_dynarray_fini(&binary);
    ralloc_free(nir);
    glsl_type_singleton_decref();
    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    return 0;
}
#endif
