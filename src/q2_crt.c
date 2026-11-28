/* Start-up code for the Shanling Q2 build.
 *
 * The Q2 (Ingenic X2000) runs glibc 2.28 built for MIPS32r2 with 2008 NaN
 * encoding and 64-bit FPU registers, and its kernel will not run a legacy-NaN
 * executable. Debian's mipsel crt1.o and libc_nonshared.a are legacy NaN, so
 * ld.lld will not link them into a nan2008 program. This file stands in for
 * both: the program entry point that hands main to __libc_start_main, and
 * the small libc_nonshared wrappers (stat and friends, atexit,
 * pthread_atfork) that glibc 2.28 programs link statically.
 *
 * Written for q2-playdate from the glibc ABI; it carries no Debian or glibc
 * code. */
#include <stddef.h>
#include <sys/stat.h>

typedef void (*init_fn)(int, char **, char **);
extern init_fn __preinit_array_start[] __attribute__((weak));
extern init_fn __preinit_array_end[] __attribute__((weak));
extern init_fn __init_array_start[] __attribute__((weak));
extern init_fn __init_array_end[] __attribute__((weak));

/* __libc_start_main calls this before main. The Q2's loader does not run
 * the executable's own .init_array, so it is walked here. */
void q2_init(int argc, char **argv, char **envp)
{
    for (init_fn *f = __preinit_array_start; f < __preinit_array_end; f++)
        (*f)(argc, argv, envp);
    for (init_fn *f = __init_array_start; f < __init_array_end; f++)
        (*f)(argc, argv, envp);
}

/* Entry: the kernel leaves argc at 0($sp) and argv after it; $v0 holds the
 * loader's finalizer. Call
 *   __libc_start_main(main, argc, argv, q2_init, fini = 0, rtld_fini, stack_end)
 * with the last three arguments on the stack (o32: slots 16, 20, 24). */
__asm__(
    ".text\n"
    ".set push\n"
    ".set noreorder\n"
    ".globl __start\n"
    ".type __start, @function\n"
    "__start:\n"
    "    lui   $gp, %hi(_gp)\n"
    "    addiu $gp, $gp, %lo(_gp)\n"
    "    move  $ra, $zero\n"
    "    lw    $a1, 0($sp)\n"
    "    addiu $a2, $sp, 4\n"
    "    li    $t0, -8\n"
    "    and   $sp, $sp, $t0\n"
    "    addiu $sp, $sp, -32\n"
    "    lui   $a0, %hi(main)\n"
    "    addiu $a0, $a0, %lo(main)\n"
    "    lui   $a3, %hi(q2_init)\n"
    "    addiu $a3, $a3, %lo(q2_init)\n"
    "    sw    $zero, 16($sp)\n"
    "    sw    $v0, 20($sp)\n"
    "    sw    $sp, 24($sp)\n"
    "    lw    $t9, %call16(__libc_start_main)($gp)\n"
    "    jalr  $t9\n"
    "    nop\n"
    "1:  b     1b\n"
    "    nop\n"
    ".size __start, . - __start\n"
    ".set pop\n");

/* Marks a program built for the glibc 2.1+ stdio ABI (crt1.o defines it;
 * without it glibc hands out old-layout FILEs). */
const int _IO_stdin_used = 0x20001;

void *__dso_handle = NULL;

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
int atexit(void (*fn)(void)) { return __cxa_atexit((void (*)(void *))fn, NULL, __dso_handle); }

int __register_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void), void *dso);
int pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void))
{
    return __register_atfork(prepare, parent, child, __dso_handle);
}

void __stack_chk_fail(void);
void __stack_chk_fail_local(void) { __stack_chk_fail(); }

/* glibc 2.28's stat family lives in libc_nonshared as calls to the
 * versioned __xstat entry points. _STAT_VER and _MKNOD_VER come from the
 * glibc headers. */
int __xstat(int, const char *, struct stat *);
int __fxstat(int, int, struct stat *);
int __lxstat(int, const char *, struct stat *);
int __fxstatat(int, int, const char *, struct stat *, int);
int __xmknod(int, const char *, mode_t, dev_t *);
int __xmknodat(int, int, const char *, mode_t, dev_t *);
int __xstat64(int, const char *, struct stat64 *);
int __fxstat64(int, int, struct stat64 *);
int __lxstat64(int, const char *, struct stat64 *);
int __fxstatat64(int, int, const char *, struct stat64 *, int);

int stat(const char *path, struct stat *buf) { return __xstat(_STAT_VER, path, buf); }
int fstat(int fd, struct stat *buf) { return __fxstat(_STAT_VER, fd, buf); }
int lstat(const char *path, struct stat *buf) { return __lxstat(_STAT_VER, path, buf); }
int fstatat(int dir, const char *path, struct stat *buf, int flags)
{
    return __fxstatat(_STAT_VER, dir, path, buf, flags);
}
int mknod(const char *path, mode_t mode, dev_t dev) { return __xmknod(_MKNOD_VER, path, mode, &dev); }
int mknodat(int dir, const char *path, mode_t mode, dev_t dev)
{
    return __xmknodat(_MKNOD_VER, dir, path, mode, &dev);
}
int stat64(const char *path, struct stat64 *buf) { return __xstat64(_STAT_VER, path, buf); }
int fstat64(int fd, struct stat64 *buf) { return __fxstat64(_STAT_VER, fd, buf); }
int lstat64(const char *path, struct stat64 *buf) { return __lxstat64(_STAT_VER, path, buf); }
int fstatat64(int dir, const char *path, struct stat64 *buf, int flags)
{
    return __fxstatat64(_STAT_VER, dir, path, buf, flags);
}
