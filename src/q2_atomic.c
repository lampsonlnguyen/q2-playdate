/* 64-bit (and generic-size) atomics for the 32-bit MIPS Q2 build.
 *
 * MIPS32 has no 8-byte atomic instructions, so the compiler calls
 * __atomic_*_8 and the generic __atomic_* entry points from libatomic.
 * The Q2 firmware has no libatomic, and Unicorn needs these, so this
 * provides them with a single spinlock (LL/SC on a 32-bit word). Linked as
 * libatomic.a for the Q2 build only. Written for q2-playdate. */
#include <stddef.h>
#include <stdint.h>

#define memcpy __builtin_memcpy
#define memcmp __builtin_memcmp

static volatile int lock_word;

static void lock(void)
{
    while (__sync_lock_test_and_set(&lock_word, 1))
        while (lock_word)
            ;
}

static void unlock(void) { __sync_lock_release(&lock_word); }

uint64_t __atomic_load_8(const volatile void *p, int order)
{
    (void)order;
    lock();
    uint64_t v = *(const volatile uint64_t *)p;
    unlock();
    return v;
}

void __atomic_store_8(volatile void *p, uint64_t v, int order)
{
    (void)order;
    lock();
    *(volatile uint64_t *)p = v;
    unlock();
}

uint64_t __atomic_exchange_8(volatile void *p, uint64_t v, int order)
{
    (void)order;
    lock();
    uint64_t old = *(volatile uint64_t *)p;
    *(volatile uint64_t *)p = v;
    unlock();
    return old;
}

_Bool __atomic_compare_exchange_8(volatile void *p, void *expected, uint64_t desired,
                                  _Bool weak, int success, int failure)
{
    (void)weak;
    (void)success;
    (void)failure;
    lock();
    uint64_t current = *(volatile uint64_t *)p;
    _Bool ok = current == *(uint64_t *)expected;
    if (ok)
        *(volatile uint64_t *)p = desired;
    else
        *(uint64_t *)expected = current;
    unlock();
    return ok;
}

#define FETCH_OP(name, op) \
    uint64_t __atomic_fetch_##name##_8(volatile void *p, uint64_t v, int order) \
    { \
        (void)order; \
        lock(); \
        uint64_t old = *(volatile uint64_t *)p; \
        *(volatile uint64_t *)p = old op v; \
        unlock(); \
        return old; \
    } \
    uint64_t __atomic_##name##_fetch_8(volatile void *p, uint64_t v, int order) \
    { \
        (void)order; \
        lock(); \
        uint64_t now = *(volatile uint64_t *)p op v; \
        *(volatile uint64_t *)p = now; \
        unlock(); \
        return now; \
    }

FETCH_OP(add, +)
FETCH_OP(sub, -)
FETCH_OP(and, &)
FETCH_OP(or, |)
FETCH_OP(xor, ^)

/* Generic forms, for objects of any size. The compiler treats these names
 * as builtins, so they are defined under other names and renamed in the
 * object file (as compiler-rt does). */
#pragma redefine_extname q2_atomic_load __atomic_load
#pragma redefine_extname q2_atomic_store __atomic_store
#pragma redefine_extname q2_atomic_exchange __atomic_exchange
#pragma redefine_extname q2_atomic_compare_exchange __atomic_compare_exchange
void q2_atomic_load(size_t size, const volatile void *src, void *dst, int order)
{
    (void)order;
    lock();
    memcpy(dst, (const void *)src, size);
    unlock();
}

void q2_atomic_store(size_t size, volatile void *dst, void *src, int order)
{
    (void)order;
    lock();
    memcpy((void *)dst, src, size);
    unlock();
}

void q2_atomic_exchange(size_t size, volatile void *p, void *value, void *old, int order)
{
    (void)order;
    lock();
    memcpy(old, (const void *)p, size);
    memcpy((void *)p, value, size);
    unlock();
}

_Bool q2_atomic_compare_exchange(size_t size, volatile void *p, void *expected, void *desired,
                                int success, int failure)
{
    (void)success;
    (void)failure;
    lock();
    _Bool ok = memcmp((const void *)p, expected, size) == 0;
    if (ok)
        memcpy((void *)p, desired, size);
    else
        memcpy(expected, (const void *)p, size);
    unlock();
    return ok;
}
