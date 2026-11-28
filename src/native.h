/* Native Playdate games: ARM Thumb code from a bundle's pdex.bin run under
 * Unicorn, with the Playdate C API answered by the host.
 *
 * Memory map (after Cranked, github.com/TheLogicMaster/Cranked, MIT):
 *   0x60000000  code page; the program is loaded at 0x60000020, then BSS
 *   0x70000000  the PlaydateAPI struct block (read-only to the game)
 *   0x80000000  API function "addresses": unmapped, so calling one faults
 *               out of Unicorn and the host dispatches function (pc-base)/2
 *   0x90000000  stack
 *   0xA0000000  heap (system->realloc, and every object the game can see:
 *               bitmap pixels, the frame buffer, strings the API returns)
 *   0x88000000  return trap: host-initiated calls return here. It must sit
 *               in an executable region of the ARMv7-M memory map (below
 *               0xA0000000), or returning there raises a MemManage fault
 *               instead of an unmapped fetch.
 *
 * Calls follow the ARM hard-float procedure call standard the Playdate
 * uses (floats and float-only structs in s registers, the rest in r0-r3
 * then the stack; variadic calls use core registers only). */
#pragma once

#include <stddef.h>
#include <stdint.h>

enum {
    NATIVE_CODE_PAGE = 0x60000000u,
    NATIVE_CODE = 0x60000020u,
    NATIVE_API = 0x70000000u,
    NATIVE_API_SIZE = 0x4000u,
    NATIVE_FUNCS = 0x80000000u,
    NATIVE_STACK = 0x90000000u,
    NATIVE_STACK_SIZE = 0x40000u,
    NATIVE_HEAP = 0xA0000000u,
    NATIVE_HEAP_SIZE = 0x1000000u,
    NATIVE_RETURN = 0x88000000u,
};

/* PDSystemEvent */
enum { NATIVE_EVENT_INIT, NATIVE_EVENT_INIT_LUA, NATIVE_EVENT_LOCK, NATIVE_EVENT_UNLOCK,
       NATIVE_EVENT_PAUSE, NATIVE_EVENT_RESUME, NATIVE_EVENT_TERMINATE,
       NATIVE_EVENT_KEY_PRESSED, NATIVE_EVENT_KEY_RELEASED, NATIVE_EVENT_LOW_POWER };

typedef struct Native Native;

/* One decoded API call. Accessors read argument k (0-based) by the
 * function's signature; set a return with the ret_* helpers. */
typedef struct NativeCall {
    Native *native;
    int index;                  /* function index in native_funcs */
    const char *name;
    uint64_t arg[16];           /* scalars; floats as their bit patterns */
    uint32_t words[16][4];      /* struct arguments ('2', '4', 'F') */
    /* Variadic arguments: core registers from `va_reg`, then memory. */
    uint32_t va_regs[4];
    int va_reg;
    uint32_t va_addr;
    /* Return value */
    uint64_t ret;
    uint32_t ret_words[4];
} NativeCall;

typedef void (*NativeHandler)(NativeCall *call);

/* Open a bundle's pdex.bin. Returns NULL and writes error on failure. */
Native *native_open(const char *bundle, char *error, size_t error_size);
void native_close(Native *native);
/* SDK version the game was built with (major*10000+minor*100+patch, 0 unknown). */
unsigned native_sdk(Native *native);

/* Send a system event to the game's event handler. Returns 0 on success. */
int native_event(Native *native, int event, uint32_t arg);
/* Last error (emulation fault, game error), or "" */
const char *native_error(Native *native);
void native_set_error(Native *native, const char *format, ...);

/* Call an emulated function. sig: argument codes as in native_table.h;
 * args: one slot per argument (floats as bit patterns, struct arguments
 * as a pointer to their words in the slot). ret: 'n', 'i', 'u', 'p',
 * 'f', 'F' (four floats written to ret_words). Returns r0 (or s0 bits). */
uint64_t native_invoke(Native *native, uint32_t function, const char *sig,
                       const uint64_t *args, char ret, uint32_t ret_words[4]);

/* Emulated memory. */
void *native_host(Native *native, uint32_t address, size_t length);
uint32_t native_guest(Native *native, const void *host);
const char *native_string(Native *native, uint32_t address);
uint32_t native_alloc(Native *native, size_t size);
uint32_t native_realloc(Native *native, uint32_t address, size_t size);
void native_free(Native *native, uint32_t address);
uint32_t native_strdup(Native *native, const char *text);
size_t native_heap_used(Native *native);

/* Argument accessors (k counts the declared arguments). */
static inline int32_t arg_i(NativeCall *c, int k) { return (int32_t)c->arg[k]; }
static inline uint32_t arg_u(NativeCall *c, int k) { return (uint32_t)c->arg[k]; }
static inline uint32_t arg_p(NativeCall *c, int k) { return (uint32_t)c->arg[k]; }
static inline float arg_f(NativeCall *c, int k)
{
    union { uint32_t u; float f; } v = {(uint32_t)c->arg[k]};
    return v.f;
}
static inline double arg_d(NativeCall *c, int k)
{
    union { uint64_t u; double d; } v = {c->arg[k]};
    return v.d;
}
static inline const char *arg_s(NativeCall *c, int k) { return native_string(c->native, arg_p(c, k)); }
static inline void ret_i(NativeCall *c, int32_t v) { c->ret = (uint32_t)v; }
static inline void ret_u(NativeCall *c, uint32_t v) { c->ret = v; }
static inline void ret_f(NativeCall *c, float f)
{
    union { float f; uint32_t u; } v = {f};
    c->ret = v.u;
}
static inline uint32_t float_bits(float f)
{
    union { float f; uint32_t u; } v = {f};
    return v.u;
}
static inline float bits_float(uint32_t u)
{
    union { uint32_t u; float f; } v = {u};
    return v.f;
}

/* Make the running guest call return early (for exitToLauncher). */
void native_request_stop(int stop);

/* Variadic arguments of the current call, in order. */
uint32_t va_next_u32(NativeCall *call);
uint64_t va_next_u64(NativeCall *call);   /* 8-byte aligned */
/* printf-style formatting of a guest format string with the call's
 * variadic arguments (or a guest va_list). */
int native_format(NativeCall *call, const char *format, char *out, size_t size);

/* The API implementation (native_api.c) registers handlers by name. */
void native_api_bind(NativeHandler handlers[]);
