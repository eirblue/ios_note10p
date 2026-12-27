/* n10air <function.bc> (GPU design 44, R3a): one AIR (Metal) function -> NIR -> Bifrost for GPU 0x7211, host only.
 * Reads LLVM through LLVM-C. Supported: arguments described by the air.vertex / air.fragment metadata, one basic block of
 * load, getelementptr, insert/extractelement, shufflevector, insertvalue, float arithmetic, zext/sext (vertex_id as an
 * index), bitcast, ret. Anything else stops with the instruction's text; nothing is guessed.
 *
 * The device's LLVM is Apple's and old: it has typed pointers and takes the shuffle mask as an operand. So the host is
 * LLVM <= 14 (typed pointers too), and only calls in the device's export list are used; shuffle_mask() is the one place
 * that differs between the two.
 *
 * Buffers are UBOs numbered by their Metal buffer index. Varyings are numbered in the order of the metadata, which pairs
 * the two stages only while both list them alike; linking by name is for the pipeline state (GPU design 45.2). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef N10_DEVICE
/* v676: the same translator in n10mesa.dylib, over the device's libLLVM; stops return to the caller instead of ending the process */
#include <setjmp.h>
#include "n10llvm.h"
#include "n10g.h"
#include "pipe/p_screen.h"
#else
#include <llvm-c/BitReader.h>
#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <llvm/Config/llvm-config.h>
#endif
#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#include "panfrost/compiler/bifrost_compile.h"

#if !defined(N10_DEVICE) && LLVM_VERSION_MAJOR > 14
#error "typed pointers needed: build with LLVM 14 or older"
#endif

#define GPU_ID 0x7211
#define MAX_VALUES 1024
#define MAX_MEMBERS 8

/* an LLVM value's NIR form: a vector (def), a pointer into a UBO (def = byte offset) or a returned struct (members) */
struct value {
    LLVMValueRef v;
    nir_def *def;
    int ubo;                    /* -1: not a pointer */
    nir_def *member[MAX_MEMBERS];
};

static struct value values[MAX_VALUES];
static unsigned nvalues;
static nir_builder b;
static LLVMTargetDataRef layout;

#ifdef N10_DEVICE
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

/* no instruction text: it may be the system's code */
static void stop_at(const char *why, LLVMValueRef v)
{
    (void)v;
    stop("%s", why);
}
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
    x->ubo = -1;
    return x;
}

static struct value *find(LLVMValueRef v)
{
    for (unsigned i = 0; i < nvalues; i++)
        if (values[i].v == v)
            return &values[i];
    return NULL;
}

/* components of a float or i32 scalar or vector; other types stop */
static unsigned components(LLVMTypeRef t)
{
    unsigned n = 1;
    if (LLVMGetTypeKind(t) == LLVMVectorTypeKind) {
        n = LLVMGetVectorSize(t);
        t = LLVMGetElementType(t);
    }
    if (n > 4 || !(LLVMGetTypeKind(t) == LLVMFloatTypeKind ||
                   (LLVMGetTypeKind(t) == LLVMIntegerTypeKind && LLVMGetIntTypeWidth(t) == 32)))
#ifdef N10_DEVICE
        stop("type kind %d", (int)LLVMGetTypeKind(t));
#else
        stop("type %s", LLVMPrintTypeToString(t));
#endif
    return n;
}

/* the NIR vector of an operand: an earlier result, or a constant */
static nir_def *vec_of(LLVMValueRef v)
{
    struct value *x = find(v);
    if (x) {
        if (x->ubo >= 0 || !x->def)
            stop_at("not a vector", v);
        return x->def;
    }
    if (LLVMIsAConstantInt(v))          /* also the 64-bit indices of getelementptr */
        return nir_imm_int(&b, (int)LLVMConstIntGetSExtValue(v));
    LLVMTypeRef t = LLVMTypeOf(v);
    unsigned n = components(t);
    if (LLVMIsUndef(v))
        return nir_undef(&b, n, 32);
    if (LLVMIsAConstantFP(v)) {
        LLVMBool loses;
        return nir_imm_float(&b, (float)LLVMConstRealGetDouble(v, &loses));
    }
    nir_def *c[4];
    for (unsigned i = 0; i < n; i++) {
        if (LLVMIsAConstantAggregateZero(v))
            c[i] = nir_imm_int(&b, 0);
        else if (LLVMIsAConstantDataVector(v))
            c[i] = vec_of(LLVMGetElementAsConstant(v, i));
        else if (LLVMIsAConstantVector(v))
            c[i] = vec_of(LLVMGetOperand(v, i));
        else
            stop_at("operand", v);
    }
    return nir_vec(&b, c, n);
}

static unsigned const_index(LLVMValueRef v, unsigned below, LLVMValueRef inst)
{
    if (!LLVMIsAConstantInt(v) || LLVMConstIntGetZExtValue(v) >= below)
        stop_at("index", inst);
    return (unsigned)LLVMConstIntGetZExtValue(v);
}

/* -1 = undefined lane */
static int shuffle_mask(LLVMValueRef inst, unsigned i)
{
#ifdef N10_DEVICE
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
    if (!base || base->ubo < 0)
        stop_at("base pointer", inst);
    nir_def *off = base->def;
    int ubo = base->ubo;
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
    x->ubo = ubo;
    x->def = off;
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
        if (s && s->ubo >= 0) {
            struct value copy = *s, *x = add(inst);
            x->ubo = copy.ubo;
            x->def = copy.def;
        } else {
            unsigned n = components(LLVMTypeOf(inst));
            nir_def *d = vec_of(LLVMGetOperand(inst, 0));
            if (d->num_components != n)
                stop_at("bitcast", inst);
            add(inst)->def = d;
        }
        return;
    }
    case LLVMLoad: {
        struct value *p = find(LLVMGetOperand(inst, 0));
        if (!p || p->ubo < 0)
            stop_at("load", inst);
        unsigned n = components(LLVMTypeOf(inst));
        nir_def *d = nir_load_ubo(&b, n, 32, nir_imm_int(&b, p->ubo), p->def, .align_mul = 4, .range = ~0);
        add(inst)->def = d;
        return;
    }
    case LLVMFAdd:
    case LLVMFSub:
    case LLVMFMul:
    case LLVMFDiv: {
        nir_def *l = vec_of(LLVMGetOperand(inst, 0)), *r = vec_of(LLVMGetOperand(inst, 1));
        nir_def *d = op == LLVMFAdd ? nir_fadd(&b, l, r) : op == LLVMFSub ? nir_fsub(&b, l, r)
                   : op == LLVMFMul ? nir_fmul(&b, l, r) : nir_fdiv(&b, l, r);
        add(inst)->def = d;
        return;
    }
    case LLVMFNeg: {
        nir_def *d = nir_fneg(&b, vec_of(LLVMGetOperand(inst, 0)));
        add(inst)->def = d;
        return;
    }
    case LLVMZExt:
    case LLVMSExt: {
        /* only the widening of a 32-bit index to 64 bits: offsets stay 32 bits */
        LLVMValueRef s = LLVMGetOperand(inst, 0);
        if (LLVMGetTypeKind(LLVMTypeOf(inst)) != LLVMIntegerTypeKind || LLVMGetIntTypeWidth(LLVMTypeOf(inst)) != 64 ||
            components(LLVMTypeOf(s)) != 1)
            stop_at("instruction", inst);
        nir_def *d = vec_of(s);
        add(inst)->def = d;
        return;
    }
    case LLVMExtractElement: {
        nir_def *v = vec_of(LLVMGetOperand(inst, 0));
        nir_def *d = nir_channel(&b, v, const_index(LLVMGetOperand(inst, 1), v->num_components, inst));
        add(inst)->def = d;
        return;
    }
    case LLVMInsertElement: {
        unsigned n = components(LLVMTypeOf(inst));
        nir_def *v = vec_of(LLVMGetOperand(inst, 0)), *e = vec_of(LLVMGetOperand(inst, 1));
        unsigned at = const_index(LLVMGetOperand(inst, 2), n, inst);
        for (unsigned i = 0; i < n; i++)
            c[i] = i == at ? e : nir_channel(&b, v, i);
        add(inst)->def = nir_vec(&b, c, n);
        return;
    }
    case LLVMShuffleVector: {
        unsigned n = components(LLVMTypeOf(inst));
        nir_def *l = vec_of(LLVMGetOperand(inst, 0)), *r = vec_of(LLVMGetOperand(inst, 1));
        for (unsigned i = 0; i < n; i++) {
            int m = shuffle_mask(inst, i);
            c[i] = m < 0 ? nir_undef(&b, 1, 32)
                 : (unsigned)m < l->num_components ? nir_channel(&b, l, m) : nir_channel(&b, r, m - l->num_components);
        }
        add(inst)->def = nir_vec(&b, c, n);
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
        memcpy(x->member, old.member, sizeof(old.member));
        x->member[LLVMGetIndices(inst)[0]] = d;
        return;
    }
    default:
        if (op == LLVMCall) {
            size_t len;
            stop("call %s", LLVMGetValueName2(LLVMGetCalledValue(inst), &len));
        }
        stop_at("instruction", inst);
    }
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
    unsigned n = components(t);
    if (LLVMGetTypeKind(t) == LLVMVectorTypeKind)
        t = LLVMGetElementType(t);
    if (LLVMGetTypeKind(t) != LLVMFloatTypeKind)
        stop("integer stage input or output");
    nir_variable *var = nir_variable_create(b.shader, mode, glsl_vector_type(GLSL_TYPE_FLOAT, n), name);
    var->data.location = slot;
    return var;
}

static void arguments(LLVMValueRef fn, LLVMValueRef list, gl_shader_stage stage)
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
        unsigned slot = stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.fragment_input") ? varying++ : 0;
        if (!LLVMGetFirstUse(p))
            continue;
        if (!strcmp(kind, "air.buffer")) {
            unsigned ubo = location(a, n);
            if (LLVMGetTypeKind(LLVMTypeOf(p)) != LLVMPointerTypeKind)
                stop_at("buffer", p);
            struct value *x = add(p);
            x->ubo = (int)ubo;
            x->def = nir_imm_int(&b, 0);
            b.shader->info.num_ubos = MAX2(b.shader->info.num_ubos, ubo + 1);
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.vertex_id")) {
            nir_def *d = nir_load_vertex_id(&b);
            add(p)->def = d;
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.vertex_input")) {
            nir_variable *var = io_var(nir_var_shader_in, LLVMTypeOf(p), VERT_ATTRIB_GENERIC0 + location(a, n), "attr");
            nir_def *d = nir_load_var(&b, var);
            add(p)->def = d;
        } else if (stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.fragment_input")) {
            nir_variable *var = io_var(nir_var_shader_in, LLVMTypeOf(p), VARYING_SLOT_VAR0 + slot, "vary");
            var->data.interpolation = has(a, n, "air.flat") >= 0 ? INTERP_MODE_FLAT
                                    : has(a, n, "air.no_perspective") >= 0 ? INTERP_MODE_NOPERSPECTIVE : INTERP_MODE_SMOOTH;
#ifndef N10_DEVICE
            fprintf(stderr, "n10air: input %u = %s\n", slot, str(a[2]));
#endif
            nir_def *d = nir_load_var(&b, var);
            add(p)->def = d;
        } else {
            stop("argument kind %s", kind);
        }
    }
}

static void outputs(LLVMValueRef ret, LLVMValueRef list, gl_shader_stage stage)
{
    LLVMValueRef outs[MAX_MEMBERS], o[32];
    unsigned nouts = node(list, outs, MAX_MEMBERS), varying = 0;
    if (!LLVMGetNumOperands(ret))
        stop("no return value");
    LLVMValueRef v = LLVMGetOperand(ret, 0);
    LLVMTypeRef type = LLVMTypeOf(v);
    int is_struct = LLVMGetTypeKind(type) == LLVMStructTypeKind;
    struct value *s = find(v);
    if (is_struct && !s)
        stop_at("returned value", v);
    if (nouts != (is_struct ? LLVMCountStructElementTypes(type) : 1))
        stop_at("outputs", v);

    for (unsigned i = 0; i < nouts; i++) {
        unsigned n = node(outs[i], o, 32), slot;
        if (!n)
            stop("output metadata");
        const char *kind = str(o[0]);
        if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.position")) {
            slot = VARYING_SLOT_POS;
        } else if (stage == MESA_SHADER_VERTEX && !strcmp(kind, "air.vertex_output")) {
#ifndef N10_DEVICE
            fprintf(stderr, "n10air: output %u = %s\n", varying, str(o[1]));
#endif
            slot = VARYING_SLOT_VAR0 + varying++;
        } else if (stage == MESA_SHADER_FRAGMENT && !strcmp(kind, "air.render_target")) {
            slot = FRAG_RESULT_DATA0 + (unsigned)LLVMConstIntGetZExtValue(o[1]);
        } else {
            stop("output kind %s", kind);
        }
        nir_def *d = is_struct ? s->member[i] : vec_of(v);
        if (!d)
            stop_at("output never written", ret);
        nir_store_var(&b, io_var(nir_var_shader_out, is_struct ? LLVMStructGetTypeAtIndex(type, i) : type, slot, "out"), d, BITFIELD_MASK(d->num_components));
    }
}

typedef const nir_shader_compiler_options *(*options_fn)(void *data, gl_shader_stage stage);

/* one module (one vertex or fragment function) -> NIR, inputs and outputs numbered, nothing compiled yet */
static nir_shader *translate(LLVMModuleRef module, options_fn options, void *data, const char **name_out)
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
    b = nir_builder_init_simple_shader(stage, options(data, stage), "%s", fname);
    LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(fn);
    if (!block || LLVMGetNextBasicBlock(block))
        stop("control flow");
    arguments(fn, e[2], stage);
    LLVMValueRef inst = LLVMGetFirstInstruction(block);
    for (; inst && LLVMGetInstructionOpcode(inst) != LLVMRet; inst = LLVMGetNextInstruction(inst))
        instruction(inst);
    if (!inst)
        stop("no ret");
    outputs(inst, e[1], stage);

    nir_shader *nir = b.shader;
    nir_assign_io_var_locations(nir, nir_var_shader_in, &nir->num_inputs, stage);
    nir_assign_io_var_locations(nir, nir_var_shader_out, &nir->num_outputs, stage);
    nir_validate_shader(nir, "n10air");

    if (name_out)
        *name_out = fname;
    return nir;
}

#ifdef N10_DEVICE
static const nir_shader_compiler_options *screen_options(void *data, gl_shader_stage stage)
{
    struct pipe_screen *screen = data;
    return screen->get_compiler_options(screen, PIPE_SHADER_IR_NIR, stage);
}

static LLVMModuleRef parse(const void *bc, size_t len, LLVMContextRef *context)
{
    const char *missing = n10llvm_load();
    LLVMModuleRef module = NULL;

    if (missing)
        stop("no %s", missing);
    *context = LLVMContextCreate();
    LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(bc, len, "f");
    if (LLVMParseBitcodeInContext2(*context, buffer, &module))
        stop("not bitcode");
    LLVMDisposeMemoryBuffer(buffer);
    return module;
}

/* NULL = stopped, the reason in why. The NIR is the caller's (ralloc). */
nir_shader *n10air_nir(const void *bc, size_t len, struct pipe_screen *screen, char *why, size_t cap);
nir_shader *n10air_nir(const void *bc, size_t len, struct pipe_screen *screen, char *why, size_t cap)
{
    static LLVMContextRef context;
    static LLVMModuleRef module;
    static nir_shader *nir;

    context = NULL;
    module = NULL;
    nir = NULL;
    if (setjmp(escape)) {
        snprintf(why, cap, "%s", stopped);
        return NULL;
    }
    module = parse(bc, len, &context);
    nir = translate(module, screen_options, screen, NULL);
    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    return nir;
}

/* GPU design 50.3 items 1 and 2: blocks, MTL_FC_INIT globals still read, and every instruction or call that the translator does not take.
 * Names and counts only; no instruction text. */
void n10air_survey(const void *bc, size_t len, const char *name, n10g_say_fn say);
void n10air_survey(const void *bc, size_t len, const char *name, n10g_say_fn say)
{
    static const char *const kinds[] = { "air.vertex", "air.fragment", "air.kernel" };
    static struct { char what[40]; unsigned n; } tally[24];
    static LLVMContextRef context;
    static LLVMModuleRef module;
    char line[112];
    unsigned ntally = 0, blocks = 0, insts = 0, bad = 0, fc = 0, fcused = 0, generic = 0;

    if (setjmp(escape)) {
        snprintf(line, sizeof(line), "N676S %.24s stop %.60s", name, stopped);
        say(line);
        return;
    }
    module = parse(bc, len, &context);
    for (LLVMValueRef g = LLVMGetFirstGlobal(module); g; g = LLVMGetNextGlobal(g)) {
        size_t n = 0;
        const char *s = LLVMGetValueName2(g, &n);
        if (n >= 11 && !strncmp(s, "MTL_FC_INIT", 11)) {
            fc++;
            fcused += LLVMGetFirstUse(g) != NULL;
            generic += strstr(s, "generic") != NULL && LLVMGetFirstUse(g) != NULL;
        }
    }
    for (unsigned k = 0; k < 3; k++) {
        LLVMValueRef entry[1], e[8];
        if (LLVMGetNamedMetadataNumOperands(module, kinds[k]) != 1)
            continue;
        LLVMGetNamedMetadataOperands(module, kinds[k], entry);
        if (node(entry[0], e, 8) < 1 || !e[0] || !LLVMIsAFunction(e[0]))
            continue;
        for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(e[0]); bb; bb = LLVMGetNextBasicBlock(bb)) {
            blocks++;
            for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) {
                const LLVMOpcode op = LLVMGetInstructionOpcode(i);
                char what[40];
                unsigned t = 0;

                insts++;
                if (op == LLVMRet || op == LLVMGetElementPtr || op == LLVMBitCast || op == LLVMLoad || op == LLVMFAdd || op == LLVMFSub ||
                    op == LLVMFMul || op == LLVMFDiv || op == LLVMFNeg || op == LLVMZExt || op == LLVMSExt || op == LLVMExtractElement ||
                    op == LLVMInsertElement || op == LLVMShuffleVector || op == LLVMInsertValue)
                    continue;
                if (op == LLVMCall) {
                    size_t n = 0;
                    const char *s = LLVMGetValueName2(LLVMGetCalledValue(i), &n);
                    if (n > 4 && (!strncmp(s, "air.", 4) || !strncmp(s, "llvm.", 5)))
                        snprintf(what, sizeof(what), "%.*s", (int)(n > 36 ? 36 : n), s);
                    else
                        snprintf(what, sizeof(what), "call");
                } else {
                    snprintf(what, sizeof(what), "op%d", (int)op);
                }
                bad++;
                while (t < ntally && strcmp(tally[t].what, what))
                    t++;
                if (t == ntally && ntally < 24) {
                    memcpy(tally[t].what, what, sizeof(what));
                    tally[t].n = 0;
                    ntally++;
                }
                if (t < ntally)
                    tally[t].n++;
            }
        }
    }
    snprintf(line, sizeof(line), "N676S %.24s bytes=%u blk=%u ins=%u fc=%u/%u gen=%u bad=%u", name, (unsigned)len, blocks, insts, fcused, fc,
             generic, bad);
    say(line);
    size_t at = 0;
    for (unsigned t = 0; t < ntally; t++) {
        char one[48];
        const int n = snprintf(one, sizeof(one), " %s:%u", tally[t].what, tally[t].n);
        if (at && at + (size_t)n >= 100) {
            say(line);
            at = 0;
        }
        if (!at)
            at = (size_t)snprintf(line, sizeof(line), "N676S  ");
        at += (size_t)snprintf(line + at, sizeof(line) - at, "%s", one);
    }
    if (at)
        say(line);
    LLVMDisposeModule(module);
    LLVMContextDispose(context);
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
    int offset = intr->intrinsic == nir_intrinsic_load_raw_vertex_offset_pan;
    if (!offset && intr->intrinsic != nir_intrinsic_load_viewport_scale && intr->intrinsic != nir_intrinsic_load_viewport_offset)
        return false;
    bb->cursor = nir_before_instr(&intr->instr);
    nir_def_rewrite_uses(&intr->def, offset ? nir_imm_int(bb, 0) : nir_imm_vec3(bb, 32.0f, 32.0f, 0.5f));
    nir_instr_remove(&intr->instr);
    return true;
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
    nir_shader *nir = translate(module, host_options, NULL, &fname);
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
