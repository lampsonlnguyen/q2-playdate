/* Native Playdate game engine: pdex.bin loading, Unicorn, calls in both
 * directions and the guest heap. See native.h for the memory map. The
 * pdex.bin format and the trap-address dispatch follow Cranked
 * (github.com/TheLogicMaster/Cranked, MIT); this is a C implementation for
 * q2-playdate. */
#define _POSIX_C_SOURCE 200809L

#include "native.h"
#include "native_table.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include <unicorn/unicorn.h>

#define PAGE 4096u
#define ALIGN_UP(v, a) (((v) + (a) - 1) & ~((a) - 1))

/* --- guest heap: boundary-tag allocator with segregated free lists ------
 * Every block has a 8-byte header {size|used, prev_size}; free blocks
 * also hold {next, prev} links (heap offsets) after the header. Sizes
 * include the header and are multiples of 8. */
enum { HDR = 8, MIN_BLOCK = 24, BINS = 26 };

typedef struct {
    uint8_t *base;
    uint32_t size;
    uint32_t bins[BINS];   /* offset+1 of the first free block, 0 = none */
    size_t used;
} Heap;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static uint32_t blk_size(Heap *h, uint32_t o) { return rd32(h->base + o) & ~7u; }
static int blk_used(Heap *h, uint32_t o) { return rd32(h->base + o) & 1; }
static void blk_set(Heap *h, uint32_t o, uint32_t size, int used)
{
    wr32(h->base + o, size | (used ? 1u : 0u));
    if (o + size < h->size)
        wr32(h->base + o + size + 4, size);   /* next block's prev_size */
}
static int bin_of(uint32_t size)
{
    int b = 0;
    while (b < BINS - 1 && (32u << b) <= size)
        b++;
    return b;
}
static void free_link(Heap *h, uint32_t o)
{
    int b = bin_of(blk_size(h, o));
    uint32_t head = h->bins[b];
    wr32(h->base + o + HDR, head);      /* next (offset+1) */
    wr32(h->base + o + HDR + 4, 0);     /* prev (offset+1) */
    if (head)
        wr32(h->base + head - 1 + HDR + 4, o + 1);
    h->bins[b] = o + 1;
}
static void free_unlink(Heap *h, uint32_t o)
{
    int b = bin_of(blk_size(h, o));
    uint32_t next = rd32(h->base + o + HDR), prev = rd32(h->base + o + HDR + 4);
    if (prev)
        wr32(h->base + prev - 1 + HDR, next);
    else
        h->bins[b] = next;
    if (next)
        wr32(h->base + next - 1 + HDR + 4, prev);
}
static void heap_init(Heap *h, uint8_t *base, uint32_t size)
{
    memset(h, 0, sizeof *h);
    h->base = base;
    h->size = size;
    /* One free block covering everything after a zero-size sentinel at 0
     * (so no allocation returns the heap's base address). */
    wr32(base, 8 | 1);
    wr32(base + 4, 0);
    blk_set(h, 8, size - 8, 0);
    wr32(base + 8 + 4, 8);
    free_link(h, 8);
}
static uint32_t heap_alloc(Heap *h, size_t want)
{
    if (want > h->size)
        return 0;
    uint32_t need = ALIGN_UP((uint32_t)want + HDR, 8);
    if (need < MIN_BLOCK)
        need = MIN_BLOCK;
    for (int b = bin_of(need); b < BINS; b++) {
        for (uint32_t it = h->bins[b]; it; it = rd32(h->base + it - 1 + HDR)) {
            uint32_t o = it - 1, size = blk_size(h, o);
            if (size < need)
                continue;
            free_unlink(h, o);
            if (size - need >= MIN_BLOCK) {
                blk_set(h, o, need, 1);
                blk_set(h, o + need, size - need, 0);
                free_link(h, o + need);
            } else {
                blk_set(h, o, size, 1);
            }
            h->used += blk_size(h, o);
            return o + HDR;
        }
    }
    return 0;
}
static void heap_free(Heap *h, uint32_t p)
{
    uint32_t o = p - HDR, size = blk_size(h, o);
    h->used -= size;
    if (o + size < h->size && !blk_used(h, o + size)) {
        uint32_t next = o + size;
        free_unlink(h, next);
        size += blk_size(h, next);
    }
    uint32_t prev_size = rd32(h->base + o + 4);
    if (prev_size && !blk_used(h, o - prev_size)) {
        o -= prev_size;
        free_unlink(h, o);
        size += prev_size;
    }
    blk_set(h, o, size, 0);
    free_link(h, o);
}

/* --- engine ----------------------------------------------------------- */
struct Native {
    uc_engine *uc;
    uint8_t *code, *api, *stack;
    uint32_t code_size;
    Heap heap;
    uint32_t handler;      /* event handler shim */
    unsigned sdk;
    int depth;             /* nested host->guest calls */
    char error[512];
};

static NativeHandler handlers[NATIVE_FUNC_COUNT];
static int handlers_bound;
static unsigned char warned[NATIVE_FUNC_COUNT];

static void *page_alloc(size_t size)
{
    void *p = NULL;
    if (posix_memalign(&p, PAGE, size))
        return NULL;
    memset(p, 0, size);
    return p;
}

void native_set_error(Native *n, const char *format, ...)
{
    if (n->error[0])
        return;   /* keep the first error: later ones are consequences */
    va_list ap;
    va_start(ap, format);
    vsnprintf(n->error, sizeof n->error, format, ap);
    va_end(ap);
}
const char *native_error(Native *n) { return n->error; }
unsigned native_sdk(Native *n) { return n->sdk; }

void *native_host(Native *n, uint32_t a, size_t len)
{
    if (a >= NATIVE_HEAP && (uint64_t)a - NATIVE_HEAP + len <= NATIVE_HEAP_SIZE)
        return n->heap.base + (a - NATIVE_HEAP);
    if (a >= NATIVE_STACK && (uint64_t)a - NATIVE_STACK + len <= NATIVE_STACK_SIZE)
        return n->stack + (a - NATIVE_STACK);
    if (a >= NATIVE_CODE_PAGE && (uint64_t)a - NATIVE_CODE_PAGE + len <= n->code_size)
        return n->code + (a - NATIVE_CODE_PAGE);
    if (a >= NATIVE_API && (uint64_t)a - NATIVE_API + len <= NATIVE_API_SIZE)
        return n->api + (a - NATIVE_API);
    return NULL;
}

uint32_t native_guest(Native *n, const void *host)
{
    const uint8_t *p = host;
    if (!p)
        return 0;
    if (p >= n->heap.base && p < n->heap.base + NATIVE_HEAP_SIZE)
        return NATIVE_HEAP + (uint32_t)(p - n->heap.base);
    if (p >= n->stack && p < n->stack + NATIVE_STACK_SIZE)
        return NATIVE_STACK + (uint32_t)(p - n->stack);
    if (p >= n->code && p < n->code + n->code_size)
        return NATIVE_CODE_PAGE + (uint32_t)(p - n->code);
    if (p >= n->api && p < n->api + NATIVE_API_SIZE)
        return NATIVE_API + (uint32_t)(p - n->api);
    return 0;
}

const char *native_string(Native *n, uint32_t a)
{
    if (!a)
        return NULL;
    /* Bound the string by its region's end. */
    const char *p = native_host(n, a, 1);
    if (!p)
        return NULL;
    size_t room = 1;
    while (native_host(n, a, room + 1) && room < (1u << 20))
        room += (room < 4096 ? room : 4096);
    return memchr(p, 0, room) ? p : NULL;
}

uint32_t native_alloc(Native *n, size_t size)
{
    uint32_t o = heap_alloc(&n->heap, size ? size : 1);
    return o ? NATIVE_HEAP + o : 0;
}
void native_free(Native *n, uint32_t a)
{
    if (a >= NATIVE_HEAP + HDR && a < NATIVE_HEAP + NATIVE_HEAP_SIZE)
        heap_free(&n->heap, a - NATIVE_HEAP);
}
uint32_t native_realloc(Native *n, uint32_t a, size_t size)
{
    if (!a)
        return size ? native_alloc(n, size) : 0;
    if (!size) {
        native_free(n, a);
        return 0;
    }
    if (a < NATIVE_HEAP + HDR || a >= NATIVE_HEAP + NATIVE_HEAP_SIZE)
        return 0;
    uint32_t have = blk_size(&n->heap, a - NATIVE_HEAP - HDR) - HDR;
    if (size <= have)
        return a;
    uint32_t b = native_alloc(n, size);
    if (!b)
        return 0;
    memcpy(native_host(n, b, have), native_host(n, a, have), have);
    native_free(n, a);
    return b;
}
uint32_t native_strdup(Native *n, const char *text)
{
    size_t len = strlen(text) + 1;
    uint32_t a = native_alloc(n, len);
    if (a)
        memcpy(native_host(n, a, len), text, len);
    return a;
}
size_t native_heap_used(Native *n) { return n->heap.used; }

/* --- registers -------------------------------------------------------- */
static uint32_t reg(Native *n, int id)
{
    uint32_t v = 0;
    uc_reg_read(n->uc, id, &v);
    return v;
}
static void set_reg(Native *n, int id, uint32_t v) { uc_reg_write(n->uc, id, &v); }
static uint32_t peek(Native *n, uint32_t a)
{
    uint32_t *p = native_host(n, a, 4);
    return p ? *p : 0;
}

/* Argument locations under the hard-float procedure call standard. */
typedef struct {
    int ncrn;            /* next core register */
    uint32_t nsaa;       /* next stacked argument address */
    uint32_t vfp_used;   /* s0-s15 allocation bitmap */
    int vfp_stacked;     /* a VFP argument went to the stack: no back-fill */
} Abi;

static int vfp_take(Abi *abi, int count, int align)
{
    if (abi->vfp_stacked)
        return -1;
    for (int s = 0; s + count <= 16; s += align) {
        uint32_t want = ((1u << count) - 1) << s;
        if (!(abi->vfp_used & want)) {
            abi->vfp_used |= want;
            return s;
        }
    }
    abi->vfp_used = 0xffff;
    abi->vfp_stacked = 1;
    return -1;
}

/* Where an argument lives: core registers (reg >= 0), s registers (sreg
 * >= 0) or memory (addr). words: its size in 32-bit words. */
typedef struct { int reg, sreg; uint32_t addr; int words; } Slot;

static Slot place(Abi *abi, char code, int variadic)
{
    Slot s = {-1, -1, 0, 1};
    switch (code) {
    case 'l': case 'L': case 'd':
        s.words = 2;
        break;
    case '2': s.words = 2; break;
    case '4': case 'F': s.words = 4; break;
    }
    if (!variadic && (code == 'f' || code == 'd' || code == 'F')) {
        int count = code == 'f' ? 1 : code == 'd' ? 2 : 4;
        int at = vfp_take(abi, count, code == 'd' ? 2 : 1);
        if (at >= 0) {
            s.sreg = at;
            return s;
        }
        uint32_t align = code == 'd' ? 8 : 4;
        abi->nsaa = ALIGN_UP(abi->nsaa, align);
        s.addr = abi->nsaa;
        abi->nsaa += 4u * (unsigned)s.words;
        return s;
    }
    if (s.words == 2 && (code == 'l' || code == 'L' || code == 'd'))
        abi->ncrn = (abi->ncrn + 1) & ~1;   /* doubleword alignment */
    if (abi->ncrn + s.words <= 4) {
        s.reg = abi->ncrn;
        abi->ncrn += s.words;
        return s;
    }
    if ((code == '2' || code == '4') && abi->ncrn < 4) {
        /* A composite may be split between r registers and the stack. */
        s.reg = abi->ncrn;
        s.addr = abi->nsaa;
        abi->nsaa += 4u * (unsigned)(s.words - (4 - abi->ncrn));
        abi->ncrn = 4;
        return s;
    }
    abi->ncrn = 4;
    if (s.words == 2 && code != '2')
        abi->nsaa = ALIGN_UP(abi->nsaa, 8);
    s.addr = abi->nsaa;
    abi->nsaa += 4u * (unsigned)s.words;
    return s;
}

static void read_slot(Native *n, Slot s, uint32_t *words)
{
    for (int w = 0; w < s.words; w++) {
        if (s.sreg >= 0)
            words[w] = reg(n, UC_ARM_REG_S0 + s.sreg + w);
        else if (s.reg >= 0 && s.reg + w < 4)
            words[w] = reg(n, UC_ARM_REG_R0 + s.reg + w);
        else
            words[w] = peek(n, s.addr + 4u * (unsigned)(w - (s.reg >= 0 ? 4 - s.reg : 0)));
    }
}

static void write_slot(Native *n, Slot s, const uint32_t *words)
{
    for (int w = 0; w < s.words; w++) {
        if (s.sreg >= 0)
            set_reg(n, UC_ARM_REG_S0 + s.sreg + w, words[w]);
        else if (s.reg >= 0 && s.reg + w < 4)
            set_reg(n, UC_ARM_REG_R0 + s.reg + w, words[w]);
        else {
            uint32_t *p = native_host(n, s.addr + 4u * (unsigned)(w - (s.reg >= 0 ? 4 - s.reg : 0)), 4);
            if (p)
                *p = words[w];
        }
    }
}

/* --- variadic arguments ---------------------------------------------- */
uint32_t va_next_u32(NativeCall *c)
{
    if (c->va_reg < 4)
        return c->va_regs[c->va_reg++];
    uint32_t v = peek(c->native, c->va_addr);
    c->va_addr += 4;
    return v;
}
uint64_t va_next_u64(NativeCall *c)
{
    if (c->va_reg < 4) {
        c->va_reg = (c->va_reg + 1) & ~1;
        if (c->va_reg <= 2) {
            uint64_t v = c->va_regs[c->va_reg] | (uint64_t)c->va_regs[c->va_reg + 1] << 32;
            c->va_reg += 2;
            return v;
        }
        c->va_reg = 4;
    }
    c->va_addr = ALIGN_UP(c->va_addr, 8);
    uint64_t v = peek(c->native, c->va_addr) | (uint64_t)peek(c->native, c->va_addr + 4) << 32;
    c->va_addr += 8;
    return v;
}

static void append(char *out, size_t size, size_t *len, const char *text, int count)
{
    if (count < 0)
        return;
    if (count > 511)
        count = 511;
    for (int i = 0; i < count; i++) {
        if (*len + 1 < size)
            out[*len] = text[i];
        (*len)++;
    }
}

/* printf with the guest's variadic arguments: each conversion is
 * formatted by the host's snprintf with the argument read at its ABI size. */
int native_format(NativeCall *c, const char *f, char *out, size_t size)
{
    size_t len = 0;
    char spec[32];
    if (!f)
        f = "(null)";
    char tmp[512];
#define EMIT(...) append(out, size, &len, tmp, snprintf(tmp, sizeof tmp, __VA_ARGS__))
    while (*f) {
        if (*f != '%') {
            if (len + 1 < size)
                out[len] = *f;
            len++;
            f++;
            continue;
        }
        const char *start = f++;
        if (*f == '%') {
            if (len + 1 < size)
                out[len] = '%';
            len++;
            f++;
            continue;
        }
        while (*f && strchr("-+ #0", *f))
            f++;
        int star_w = 0, star_p = 0;
        int width = 0, prec = -1;
        if (*f == '*') { star_w = 1; width = (int32_t)va_next_u32(c); f++; }
        else while (*f >= '0' && *f <= '9') f++;
        if (*f == '.') {
            f++;
            if (*f == '*') { star_p = 1; prec = (int32_t)va_next_u32(c); f++; }
            else while (*f >= '0' && *f <= '9') f++;
        }
        int lng = 0;
        while (*f && strchr("hlLqjzt", *f)) {
            if (*f == 'l' || *f == 'q' || *f == 'j' || *f == 'L')
                lng++;
            f++;
        }
        char conv = *f ? *f++ : 0;
        /* Rebuild the spec without length modifiers; host types follow. */
        size_t sl = 0;
        for (const char *p = start; p < f - 1 && sl + 4 < sizeof spec; p++)
            if (!strchr("hlLqjzt", *p))
                spec[sl++] = *p;
        spec[sl] = 0;
        char full[40];
        switch (conv) {
        case 'd': case 'i': {
            int64_t v = lng >= 2 ? (int64_t)va_next_u64(c) : (int32_t)va_next_u32(c);
            snprintf(full, sizeof full, "%sll%c", spec, conv);
            if (star_w && star_p) EMIT(full, width, prec, (long long)v);
            else if (star_w) EMIT(full, width, (long long)v);
            else if (star_p) EMIT(full, prec, (long long)v);
            else EMIT(full, (long long)v);
            break;
        }
        case 'u': case 'x': case 'X': case 'o': case 'c': {
            uint64_t v = lng >= 2 ? va_next_u64(c) : va_next_u32(c);
            if (conv == 'c')
                snprintf(full, sizeof full, "%sc", spec);
            else
                snprintf(full, sizeof full, "%sll%c", spec, conv);
            if (conv == 'c') {
                if (star_w) EMIT(full, width, (int)v); else EMIT(full, (int)v);
            } else if (star_w && star_p) EMIT(full, width, prec, (unsigned long long)v);
            else if (star_w) EMIT(full, width, (unsigned long long)v);
            else if (star_p) EMIT(full, prec, (unsigned long long)v);
            else EMIT(full, (unsigned long long)v);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            union { uint64_t u; double d; } v = {va_next_u64(c)};
            snprintf(full, sizeof full, "%s%c", spec, conv);
            if (star_w && star_p) EMIT(full, width, prec, v.d);
            else if (star_w) EMIT(full, width, v.d);
            else if (star_p) EMIT(full, prec, v.d);
            else EMIT(full, v.d);
            break;
        }
        case 's': {
            const char *s = native_string(c->native, va_next_u32(c));
            snprintf(full, sizeof full, "%ss", spec);
            if (star_w && star_p) EMIT(full, width, prec, s ? s : "(null)");
            else if (star_w) EMIT(full, width, s ? s : "(null)");
            else if (star_p) EMIT(full, prec, s ? s : "(null)");
            else EMIT(full, s ? s : "(null)");
            break;
        }
        case 'p':
            EMIT("0x%08x", va_next_u32(c));
            break;
        case 'n':
            va_next_u32(c);
            break;
        default:
            break;
        }
    }
#undef EMIT
    if (size)
        out[len < size ? len : size - 1] = 0;
    return (int)len;
}

/* --- dispatch --------------------------------------------------------- */
static void unimplemented(NativeCall *c)
{
    if (!warned[c->index]) {
        warned[c->index] = 1;
        fprintf(stderr, "native: unimplemented %s\n", c->name);
    }
    c->ret = 0;
    memset(c->ret_words, 0, sizeof c->ret_words);
}

static void dispatch(Native *n, int index)
{
    const NativeFunc *fn = &native_funcs[index];
    NativeCall call;
    memset(&call, 0, sizeof call);
    call.native = n;
    call.index = index;
    call.name = fn->name;
    Abi abi = {0, reg(n, UC_ARM_REG_SP), 0, 0};
    /* A struct returned in memory takes r0 as its address. */
    uint32_t sret = 0;
    if (fn->ret == '2' || fn->ret == '4') {
        sret = reg(n, UC_ARM_REG_R0);
        abi.ncrn = 1;
    }
    int k = 0;
    for (const char *a = fn->args; *a; a++, k++) {
        if (*a == '.') {
            /* Variadic arguments continue in core registers, then memory. */
            for (int r = 0; r < 4; r++)
                call.va_regs[r] = reg(n, UC_ARM_REG_R0 + r);
            call.va_reg = abi.ncrn;
            call.va_addr = abi.nsaa;
            break;
        }
        if (*a == 'V') {
            /* va_list: a pointer to the variadic arguments in memory. */
            Slot s = place(&abi, 'p', 0);
            uint32_t w;
            read_slot(n, s, &w);
            call.va_reg = 4;
            call.va_addr = w;
            call.arg[k] = w;
            continue;
        }
        Slot s = place(&abi, *a, 0);
        uint32_t w[4] = {0};
        read_slot(n, s, w);
        if (*a == '2' || *a == '4' || *a == 'F')
            memcpy(call.words[k], w, sizeof w);
        else
            call.arg[k] = w[0] | (s.words == 2 ? (uint64_t)w[1] << 32 : 0);
    }
    (handlers[index] ? handlers[index] : unimplemented)(&call);
    switch (fn->ret) {
    case 'n':
        break;
    case 'f':
        set_reg(n, UC_ARM_REG_S0, (uint32_t)call.ret);
        break;
    case 'd':
        set_reg(n, UC_ARM_REG_S0, (uint32_t)call.ret);
        set_reg(n, UC_ARM_REG_S1, (uint32_t)(call.ret >> 32));
        break;
    case 'F':
        for (int i = 0; i < 4; i++)
            set_reg(n, UC_ARM_REG_S0 + i, call.ret_words[i]);
        break;
    case '2': case '4': {
        uint32_t *p = native_host(n, sret, fn->ret == '2' ? 8 : 16);
        if (p)
            memcpy(p, call.ret_words, fn->ret == '2' ? 8 : 16);
        set_reg(n, UC_ARM_REG_R0, sret);
        break;
    }
    case 'l': case 'L':
        set_reg(n, UC_ARM_REG_R1, (uint32_t)(call.ret >> 32));
        /* fall through */
    default:
        set_reg(n, UC_ARM_REG_R0, (uint32_t)call.ret);
    }
}

static int stop_requested;
void native_request_stop(int stop) { stop_requested = stop; }

/* Run guest code from pc until it returns to NATIVE_RETURN, dispatching
 * API calls on the way. Returns 0 on success. */
static int run(Native *n, uint32_t pc)
{
    for (;;) {
        uc_err err = uc_emu_start(n->uc, pc | 1, 0xffffffffu, 0, 0);
        uint32_t at = reg(n, UC_ARM_REG_PC) & ~1u;
        if (n->error[0])
            return -1;
        /* A fetch from the trap ranges stops emulation. Unicorn reports it
         * as UC_ERR_FETCH_UNMAPPED on most hosts but as UC_ERR_MAP on
         * MIPS, so the PC decides. */
        if (err == UC_ERR_FETCH_UNMAPPED || err == UC_ERR_MAP || err == UC_ERR_OK) {
            if (at == NATIVE_RETURN)
                return 0;
            if (at >= NATIVE_FUNCS && at < NATIVE_FUNCS + 2u * NATIVE_FUNC_COUNT) {
                uint32_t lr = reg(n, UC_ARM_REG_LR);
                dispatch(n, (int)(at - NATIVE_FUNCS) / 2);
                if (n->error[0])
                    return -1;
                if (stop_requested)
                    return -1;
                pc = lr;
                continue;
            }
        }
        native_set_error(n, "native code fault at 0x%08x (lr 0x%08x): %s",
                         at, reg(n, UC_ARM_REG_LR), uc_strerror(err));
        return -1;
    }
}

uint64_t native_invoke(Native *n, uint32_t function, const char *sig,
                       const uint64_t *args, char ret, uint32_t ret_words[4])
{
    if (!function || n->error[0])
        return 0;
    uc_context *saved = NULL;
    if (n->depth > 0) {
        /* A callback from inside an API call: keep the caller's state. */
        if (uc_context_alloc(n->uc, &saved) != UC_ERR_OK ||
            uc_context_save(n->uc, saved) != UC_ERR_OK) {
            native_set_error(n, "could not save the native context");
            return 0;
        }
    }
    uint32_t sp = n->depth > 0 ? (reg(n, UC_ARM_REG_SP) - 64) & ~7u
                               : NATIVE_STACK + NATIVE_STACK_SIZE;
    /* Stacked arguments: size them first, then lay them out below sp. */
    Abi probe = {0, 0, 0, 0};
    for (const char *a = sig; *a; a++)
        place(&probe, *a, 0);
    sp = (sp - probe.nsaa) & ~7u;
    Abi abi = {0, sp, 0, 0};
    int k = 0;
    for (const char *a = sig; *a; a++, k++) {
        Slot s = place(&abi, *a, 0);
        uint32_t w[4] = {0};
        if (*a == '2' || *a == '4' || *a == 'F')
            memcpy(w, (const void *)(uintptr_t)args[k], 4u * (unsigned)s.words);
        else {
            w[0] = (uint32_t)args[k];
            w[1] = (uint32_t)(args[k] >> 32);
        }
        write_slot(n, s, w);
    }
    set_reg(n, UC_ARM_REG_SP, sp);
    set_reg(n, UC_ARM_REG_LR, NATIVE_RETURN | 1);
    n->depth++;
    int status = run(n, function);
    n->depth--;
    uint64_t result = 0;
    if (status == 0) {
        if (ret == 'f')
            result = reg(n, UC_ARM_REG_S0);
        else if (ret == 'F' && ret_words)
            for (int i = 0; i < 4; i++)
                ret_words[i] = reg(n, UC_ARM_REG_S0 + i);
        else
            result = reg(n, UC_ARM_REG_R0) | (uint64_t)reg(n, UC_ARM_REG_R1) << 32;
    }
    if (saved) {
        uc_context_restore(n->uc, saved);
        uc_context_free(saved);
    }
    return result;
}

int native_event(Native *n, int event, uint32_t arg)
{
    uint64_t args[3] = {NATIVE_API, (uint32_t)event, arg};
    native_invoke(n, n->handler, "pui", args, 'i', NULL);
    return n->error[0] ? -1 : 0;
}

static void unmapped_hook(uc_engine *uc, uc_mem_type type, uint64_t address, int size,
                          int64_t value, void *user)
{
    (void)uc; (void)size; (void)value;
    Native *n = user;
    if (type == UC_MEM_FETCH_UNMAPPED)
        return;   /* API traps and the return trap are handled by run() */
    native_set_error(n, "native %s of unmapped memory at 0x%08llx (pc 0x%08x)",
                     type == UC_MEM_WRITE_UNMAPPED ? "write" : "read",
                     (unsigned long long)address, reg(n, UC_ARM_REG_PC));
}

static void interrupt_hook(uc_engine *uc, uint32_t number, void *user)
{
    Native *n = user;
    (void)uc;
    native_set_error(n, "native exception %u at 0x%08x (the game crashed or called abort)",
                     number, reg(n, UC_ARM_REG_PC));
    uc_emu_stop(n->uc);
}

static unsigned manifest_version(const char *bundle)
{
    char path[1100], line[256];
    snprintf(path, sizeof path, "%s/pdxinfo", bundle);
    FILE *f = fopen(path, "r");
    unsigned v = 0;
    if (!f)
        return 0;
    while (fgets(line, sizeof line, f))
        if (strncmp(line, "pdxversion=", 11) == 0)
            v = (unsigned)strtoul(line + 11, NULL, 10);
    fclose(f);
    return v;
}

static uint8_t *read_all(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = len > 0 && len < (64 << 20) ? malloc((size_t)len) : NULL;
    if (data && fread(data, 1, (size_t)len, f) != (size_t)len) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *size = data ? (size_t)len : 0;
    return data;
}

static void populate_api(Native *n)
{
    memset(n->api, 0, NATIVE_API_SIZE);
    for (unsigned i = 0; i < native_write_count; i++) {
        const NativeWrite *w = &native_writes[i];
        if (w->before && !(n->sdk && n->sdk < w->before))
            continue;
        uint32_t value = w->kind == NATIVE_STRUCT ? NATIVE_API + w->value
                                                  : NATIVE_FUNCS + 2u * w->value + 1u;
        memcpy(n->api + w->offset, &value, 4);
    }
}

Native *native_open(const char *bundle, char *error, size_t error_size)
{
    char path[1100];
    snprintf(path, sizeof path, "%s/pdex.bin", bundle);
    size_t size;
    uint8_t *file = read_all(path, &size);
    if (!file) {
        snprintf(error, error_size, "Cannot read pdex.bin");
        return NULL;
    }
    if (size < 0x30 || memcmp(file, "Playdate PDX", 12) != 0) {
        free(file);
        snprintf(error, error_size, "pdex.bin is not a Playdate executable");
        return NULL;
    }
    uint32_t unpacked = rd32(file + 0x20), program = rd32(file + 0x24);
    uint32_t shim = rd32(file + 0x28), relocations = rd32(file + 0x2c);
    if (unpacked > (16u << 20) || program > (16u << 20)) {
        free(file);
        snprintf(error, error_size, "pdex.bin is too large");
        return NULL;
    }
    /* The payload is the image (code and data, `unpacked` bytes) followed
     * by the relocation offsets. */
    if (relocations > (4u << 20)) {
        free(file);
        snprintf(error, error_size, "pdex.bin is damaged");
        return NULL;
    }
    uint32_t total = unpacked + 4u * relocations;
    uint8_t *binary = malloc(total ? total : 1);
    uLongf out = total;
    if (!binary || uncompress(binary, &out, file + 0x30, size - 0x30) != Z_OK || out != total) {
        free(file);
        free(binary);
        snprintf(error, error_size, "pdex.bin is damaged or encrypted");
        return NULL;
    }
    free(file);
    uint32_t code_len = unpacked;
    if (program < code_len)
        program = code_len;
    if (shim >= code_len) {
        free(binary);
        snprintf(error, error_size, "pdex.bin has no entry point");
        return NULL;
    }

    Native *n = calloc(1, sizeof *n);
    if (!n) {
        free(binary);
        snprintf(error, error_size, "Out of memory");
        return NULL;
    }
    n->sdk = manifest_version(bundle);
    n->code_size = ALIGN_UP(NATIVE_CODE - NATIVE_CODE_PAGE + program, PAGE);
    n->code = page_alloc(n->code_size);
    n->api = page_alloc(NATIVE_API_SIZE);
    n->stack = page_alloc(NATIVE_STACK_SIZE);
    uint8_t *heap = page_alloc(NATIVE_HEAP_SIZE);
    if (!n->code || !n->api || !n->stack || !heap) {
        free(heap);
        free(binary);
        native_close(n);
        snprintf(error, error_size, "Out of memory for the native game");
        return NULL;
    }
    heap_init(&n->heap, heap, NATIVE_HEAP_SIZE);
    memcpy(n->code + (NATIVE_CODE - NATIVE_CODE_PAGE), binary, code_len);
    /* Relocations: offsets of words to rebase, listed from the end. */
    for (uint32_t i = 0; i < relocations; i++) {
        uint32_t at = rd32(binary + total - 4u * (i + 1));
        if (at + 4 > code_len) {
            free(binary);
            native_close(n);
            snprintf(error, error_size, "pdex.bin relocation out of range");
            return NULL;
        }
        uint8_t *p = n->code + (NATIVE_CODE - NATIVE_CODE_PAGE) + at;
        wr32(p, rd32(p) + NATIVE_CODE);
    }
    free(binary);
    n->handler = NATIVE_CODE + shim;
    populate_api(n);

    uc_err err = uc_open(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS, &n->uc);
    if (err == UC_ERR_OK)
        err = uc_ctl_set_cpu_model(n->uc, UC_CPU_ARM_CORTEX_M7);
    /* The translated-code cache: 16 MB is plenty for a game and leaves
     * the Q2's 128 MB room (Unicorn's default on 64-bit hosts is 1 GB). */
    if (err == UC_ERR_OK)
        err = uc_ctl_set_tcg_buffer_size(n->uc, 16u << 20);
    if (err == UC_ERR_OK)
        err = uc_mem_map_ptr(n->uc, NATIVE_CODE_PAGE, n->code_size, UC_PROT_ALL, n->code);
    if (err == UC_ERR_OK)
        err = uc_mem_map_ptr(n->uc, NATIVE_API, NATIVE_API_SIZE, UC_PROT_READ, n->api);
    if (err == UC_ERR_OK)
        err = uc_mem_map_ptr(n->uc, NATIVE_STACK, NATIVE_STACK_SIZE,
                             UC_PROT_READ | UC_PROT_WRITE, n->stack);
    if (err == UC_ERR_OK)
        err = uc_mem_map_ptr(n->uc, NATIVE_HEAP, NATIVE_HEAP_SIZE,
                             UC_PROT_READ | UC_PROT_WRITE, n->heap.base);
    uc_hook hook;
    if (err == UC_ERR_OK)
        err = uc_hook_add(n->uc, &hook, UC_HOOK_MEM_UNMAPPED, unmapped_hook, n, 1, 0);
    if (err == UC_ERR_OK)
        err = uc_hook_add(n->uc, &hook, UC_HOOK_INTR, interrupt_hook, n, 1, 0);
    if (err != UC_ERR_OK) {
        snprintf(error, error_size, "Unicorn: %s", uc_strerror(err));
        native_close(n);
        return NULL;
    }
    if (!handlers_bound) {
        native_api_bind(handlers);
        handlers_bound = 1;
    }
    return n;
}

void native_close(Native *n)
{
    if (!n)
        return;
    if (n->uc)
        uc_close(n->uc);
    free(n->code);
    free(n->api);
    free(n->stack);
    free(n->heap.base);
    free(n);
}
