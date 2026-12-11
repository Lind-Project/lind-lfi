#include "lfi_arch.h"
#include "lfi_core.h"
#include "test.h"
#include "test_progs.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t pagesize;
static uintptr_t destination;
static struct LFIBox *child_box;
static struct LFIContext *child_ctx;

#define GUEST_RDX 0x87654321fedcba98ULL
#define STACK_WORD 0x123456789abcdef0ULL

#if !defined(STORES_ONLY) && !defined(ASSUME_FIXED_FPCTRL)
#define TEST_FPCTRL
static uint32_t
get_mxcsr(void)
{
    uint32_t mxcsr;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    return mxcsr;
}

static uint16_t
get_fcw(void)
{
    uint16_t fcw;
    __asm__ volatile("fnstcw %0" : "=m"(fcw));
    return fcw;
}
#endif

static lfiptr
map_rw(struct LFIBox *box, size_t size, int extra_flags)
{
    lfiptr p = lfi_box_mapany(box, size, LFI_PROT_READ | LFI_PROT_WRITE,
        LFI_MAP_PRIVATE | LFI_MAP_ANONYMOUS | extra_flags, -1, 0);
    assert(p != (lfiptr) -1);
    return p;
}

static uintptr_t
relocate(struct LFIBox *box, uintptr_t p)
{
    return lfi_box_info(box).base + (uint32_t) p;
}

static void
check_prot(uintptr_t addr, const char *want)
{
#ifdef __linux__
    FILE *f = fopen("/proc/self/maps", "r");
    assert(f);
    char line[512], prot[5];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, prot) == 3 &&
            addr >= lo && addr < hi) {
            assert(strncmp(prot, want, 3) == 0);
            found = true;
            break;
        }
    }
    fclose(f);
    assert(found);
#endif
}

static int
callback(int value)
{
    return value + 1;
}

static int
other_callback(int value)
{
    return value + 2;
}

static void
resume_child(void)
{
#ifdef TEST_FPCTRL
    // Resume with host controls distinct from the original invocation's.
    uint16_t saved_fcw = get_fcw(), resume_fcw = 0x77f;
    uint32_t saved_mxcsr = get_mxcsr(), resume_mxcsr = 0x3f80;
    __asm__ volatile("fldcw %0" : : "m"(resume_fcw));
    __asm__ volatile("ldmxcsr %0" : : "m"(resume_mxcsr));
#endif
    int code;
    assert(lfi_ctx_resume(child_ctx, &code) && code == -1);
#ifdef TEST_FPCTRL
    assert(get_fcw() == resume_fcw && get_mxcsr() == resume_mxcsr);
    __asm__ volatile("fldcw %0" : : "m"(saved_fcw));
    __asm__ volatile("ldmxcsr %0" : : "m"(saved_mxcsr));
#endif
}

static void
handler(struct LFIContext *ctx)
{
    assert(lfi_cur_ctx() == ctx);
    struct LFIRegs *regs = lfi_ctx_regs(ctx);
    if (regs->rax == 42) {
        regs->xmm[0] = 0x123456789abcdef0;
        regs->xmm[1] = 0xfedcba9876543210;
        regs->rdx = GUEST_RDX;
        regs->rcx = UINT64_MAX;
        child_box = lfi_box_duplicate(lfi_ctx_box(ctx), destination);
        assert(child_box);
        child_ctx = lfi_ctx_duplicate(ctx, child_box);
        assert(child_ctx);
        struct LFIRegs *child_regs = lfi_ctx_regs(child_ctx);
        assert(child_regs->host_sp == 0);
        assert(child_regs->r11 == relocate(child_box, regs->r11));
        assert(child_regs->rsp == relocate(child_box, regs->rsp));
        assert(child_regs->r14 == destination);
        assert(child_regs->r15 != regs->r15);
        assert(child_regs->retaddr == relocate(child_box, regs->retaddr));
        assert(lfi_ctx_get_tp(child_ctx) == relocate(child_box, lfi_ctx_get_tp(ctx)));
        assert(((uint64_t *) child_regs->r15)[0] == 1234);
        assert(lfi_ctx_data(child_ctx) == lfi_ctx_data(ctx));
        assert(lfi_box_data(child_box) == lfi_box_data(lfi_ctx_box(ctx)));

        int code = 123;
        assert(!lfi_ctx_resume(ctx, &code));
        assert(code == 123 && lfi_errno() == LFI_ERR_INVAL);

        child_regs->rax = 99;
#ifdef TEST_FPCTRL
        child_regs->fcw = 0xb7f;
        child_regs->mxcsr = 0x5f80;
        child_regs->xmm[2] = 0x3fa00000; // 1.25f, rounds up to 2 in the child.
#endif
        // Also exercise resuming later, once the parent's host frame is gone.
        if (!lfi_opts(lfi_box_engine(child_box)).ctxreg_rtcalls)
            resume_child();
        assert(lfi_cur_ctx() == ctx);
        regs->rax = 43;
        return;
    }
    bool child = ctx == child_ctx;
    assert(regs->rax == (child ? 99 : 43));
    assert(regs->rdx == GUEST_RDX);
    assert(regs->rdi == 0); // The guest copied rcx here after the return.
    assert(regs->rsi == regs->r11 - 32);
    assert(regs->rbx == 0xabcdef0123456789);
    assert(regs->r12 == 0x1234 && regs->r13 == 0x5678);
    assert(regs->r8 == STACK_WORD);
    assert(regs->r10 == lfi_box_info(lfi_ctx_box(ctx)).base);
    assert(regs->xmm[0] == 0x123456789abcdef0);
    assert(regs->xmm[1] == 0xfedcba9876543210);
    assert(regs->xmm[30] == UINT64_MAX && regs->xmm[31] == UINT64_MAX);
    assert(regs->r11 >= lfi_box_info(lfi_ctx_box(ctx)).base);
#ifdef TEST_FPCTRL
    if (child) {
        assert(regs->fcw == 0xb7f && regs->r9 == 2);
        assert(get_fcw() == 0x77f && get_mxcsr() == 0x3f80);
    }
#endif
    lfi_ctx_exit(ctx, child ? -1 : 43);
}

static void
test_snapshot(bool ctxreg_rtcalls, size_t preallocate)
{
    struct LFIEngine *engine = lfi_new((struct LFIOptions) {
        .boxsize = gb(4),
        .pagesize = pagesize,
        .ctxreg_rtcalls = ctxreg_rtcalls,
    }, preallocate);
    assert(engine);
    lfi_sys_handler(engine, handler);
    struct LFIBox *box = lfi_box_new(engine);
    assert(box && lfi_box_init_ret(box));
    int userdata = 7;
    lfi_box_setdata(box, &userdata);
    struct LFIContext *ctx = lfi_ctx_new(box, &userdata);
    assert(ctx);
    struct LFIRegs *regs = lfi_ctx_regs(ctx);
    lfiptr stack = map_rw(box, pagesize, LFI_MAP_PINNED);
    regs->rsp = stack + pagesize;
    regs->rbx = 0xabcdef0123456789;
    *(uint64_t *) (regs->rsp - 8) = STACK_WORD;
    lfi_ctx_set_tp(ctx, stack + 16);
    ((uint64_t *) regs->r15)[0] = 1234;

    regs->r11 = stack;
    assert(!lfi_ctx_resume(ctx, NULL) && lfi_errno() == LFI_ERR_INVAL);

    lfiptr data = map_rw(box, 4 * pagesize, 0);
    memset((void *) data, 0xa5, 4 * pagesize);
    assert(lfi_box_mprotect(box, data, pagesize, LFI_PROT_READ) == 0);
    assert(lfi_box_mprotect(box, data + pagesize, pagesize, LFI_PROT_NONE) == 0);
    assert(lfi_box_munmap(box, data + 2 * pagesize, pagesize) == 0);
    lfiptr reserve = lfi_box_mapany(box, pagesize, LFI_PROT_NONE,
        LFI_MAP_PRIVATE | LFI_MAP_ANONYMOUS | LFI_MAP_RESERVE, -1, 0);
    assert(reserve != (lfiptr) -1);

    FILE *file = tmpfile();
    assert(file && ftruncate(fileno(file), pagesize) == 0);
    lfiptr filemap = lfi_box_mapany(box, pagesize,
        LFI_PROT_READ | LFI_PROT_WRITE, LFI_MAP_PRIVATE, fileno(file), 0);
    assert(filemap != (lfiptr) -1);
    memset((void *) filemap, 0x5a, pagesize);
    fclose(file);
    void *cb = lfi_box_register_cb(box, (void *) callback);
    assert(cb);

    static const uint8_t setup_prog[] = {
        0xb8, 42, 0, 0, 0,             // mov $42, %eax
        0x41, 0xbc, 0x34, 0x12, 0, 0, // mov $0x1234, %r12d
        0x41, 0xbd, 0x78, 0x56, 0, 0, // mov $0x5678, %r13d
        0x66, 0x45, 0x0f, 0x76, 0xff,  // pcmpeqd %xmm15, %xmm15
    };
    uint8_t syscall_prog[] = {
        0x4c, 0x8d, 0x1d, 4, 0, 0, 0, // lea 4(%rip), %r11
        0x41, 0xff, 0x66, 0xf8,        // jmp *-8(%r14)
    };
    static const uint8_t resumed_prog[] = {
        0x48, 0x89, 0xcf,              // mov %rcx, %rdi
        0x4c, 0x89, 0xde,              // mov %r11, %rsi
        0x4c, 0x8b, 0x44, 0x24, 0xf8,  // mov -8(%rsp), %r8
        0x4d, 0x89, 0xf2,              // mov %r14, %r10
#ifdef TEST_FPCTRL
        0xf3, 0x44, 0x0f, 0x2d, 0xc9,  // cvtss2si %xmm1, %r9d
#endif
    };
    lfiptr code = map_rw(box, pagesize, 0);
    memset((void *) code, 0xcc, pagesize);
    memset((void *) code, 0x90, 2 * 32);
    memcpy((void *) code, setup_prog, sizeof(setup_prog));
    if (ctxreg_rtcalls)
        syscall_prog[9] = 0x67;
    memcpy((void *) (code + 32), syscall_prog, sizeof(syscall_prog));
    memcpy((void *) (code + 32 + sizeof(syscall_prog)), resumed_prog,
        sizeof(resumed_prog));
    syscall_prog[9] = 0x67; // Both contexts make the second call through r15.
    memcpy((void *) (code + 64), syscall_prog, sizeof(syscall_prog));
    assert(lfi_box_mprotect(box, code, pagesize, LFI_PROT_READ | LFI_PROT_EXEC) == 0);

    lfiptr invoke_code = map_rw(box, pagesize, 0);
    memset((void *) invoke_code, 0xcc, pagesize);
    memcpy((void *) invoke_code, prog, sizeof(prog));
    memcpy((void *) (invoke_code + sizeof(prog)), prog_cb, sizeof(prog_cb));
    assert(lfi_box_mprotect(box, invoke_code, pagesize,
        LFI_PROT_READ | LFI_PROT_EXEC) == 0);

    struct LFIBox *occupied = lfi_box_new(engine);
    assert(occupied);
    destination = lfi_box_info(occupied).base;
    assert(!lfi_box_duplicate(box, destination));
    assert(lfi_errno() == LFI_ERR_BOXMAP);
    assert(!lfi_box_duplicate(box, lfi_box_info(box).base));
    assert(!lfi_box_duplicate(box, destination + pagesize));
    assert(!lfi_box_duplicate(box, 0));
    assert(!lfi_box_duplicate(box, SIZE_MAX & ~(gb(4) - 1)));
    assert(!lfi_ctx_duplicate(ctx, box));
    lfi_box_free(occupied);

    struct LFIEngine *foreign_engine = lfi_new((struct LFIOptions) {
        .boxsize = gb(4), .pagesize = pagesize,
    }, 0);
    assert(foreign_engine);
    struct LFIBox *foreign_box = lfi_box_new(foreign_engine);
    assert(foreign_box);
    lfiptr sentinel = map_rw(foreign_box, pagesize, 0);
    *(uint8_t *) sentinel = 0x55;
    assert(!lfi_box_duplicate(box, lfi_box_info(foreign_box).base));
    assert(*(uint8_t *) sentinel == 0x55);
    assert(!lfi_ctx_duplicate(ctx, foreign_box));
    lfi_box_free(foreign_box);
    lfi_free(foreign_engine);

    assert(lfi_ctx_run(ctx, code) == 43);
    if (ctxreg_rtcalls)
        resume_child();
    assert(lfi_box_info(child_box).base == destination);
    assert(memcmp((void *) relocate(child_box, data), (void *) data, pagesize) == 0);
    assert(memcmp((void *) relocate(child_box, filemap), (void *) filemap, pagesize) == 0);
    check_prot(data, "r--");
    check_prot(relocate(child_box, data), "r--");
    check_prot(data + pagesize, "---");
    check_prot(relocate(child_box, data + pagesize), "---");
    check_prot(relocate(child_box, data + 2 * pagesize), "---");
    check_prot(relocate(child_box, code), "r-x");
    assert(lfi_box_mprotect(child_box, relocate(child_box, data + pagesize),
        pagesize, LFI_PROT_READ | LFI_PROT_WRITE) == 0);
    assert(*(uint8_t *) relocate(child_box, data + pagesize) == 0xa5);
    *(uint8_t *) relocate(child_box, data + 3 * pagesize) = 0x11;
    assert(*(uint8_t *) (data + 3 * pagesize) == 0xa5);
    *(uint8_t *) filemap = 0x22;
    assert(*(uint8_t *) relocate(child_box, filemap) == 0x5a);
    struct LFIMapInfo info;
    assert(!lfi_box_mquery(child_box, relocate(child_box, data + 2 * pagesize), &info));
    assert(lfi_box_mquery(child_box, relocate(child_box, reserve), &info));
    assert(info.flags & LFI_MAP_RESERVE);
    assert(lfi_box_mquery(child_box, relocate(child_box, stack), &info));
    assert(info.flags & LFI_MAP_PINNED);
    assert(lfi_box_munmap_unpinned(child_box, relocate(child_box, stack), pagesize) != 0);

    lfiptr child_invoke = relocate(child_box, invoke_code);
    assert(LFI_INVOKE(child_box, &child_ctx, child_invoke, int, (int, int), 10, 32) == 42);
    void *child_cb = (void *) relocate(child_box, (uintptr_t) cb);
    assert(lfi_box_register_cb(child_box, (void *) callback) == child_cb);
    assert(LFI_INVOKE(child_box, &child_ctx, child_invoke + sizeof(prog),
        int, (int (*)(int), int), child_cb, 41) == 42);
    lfi_box_unregister_cb(child_box, (void *) callback);
    assert(lfi_box_register_cb(child_box, (void *) other_callback) == child_cb);
    assert(LFI_INVOKE(child_box, &child_ctx, child_invoke + sizeof(prog),
        int, (int (*)(int), int), child_cb, 41) == 43);
    assert(LFI_INVOKE(box, &ctx, invoke_code + sizeof(prog),
        int, (int (*)(int), int), cb, 41) == 42);

    struct LFIContext *external_tp = lfi_ctx_new(box, NULL);
    assert(external_tp);
    lfi_ctx_set_tp(external_tp, 0);
    struct LFIContext *external_tp_copy = lfi_ctx_duplicate(external_tp, child_box);
    assert(external_tp_copy && lfi_ctx_get_tp(external_tp_copy) == 0);
    lfi_ctx_free(external_tp_copy);
    lfi_ctx_free(external_tp);
    lfi_ctx_free(ctx);
    lfi_box_free(box);
    assert(LFI_INVOKE(child_box, &child_ctx, child_invoke, int, (int, int), 20, 22) == 42);
    assert(LFI_INVOKE(child_box, &child_ctx, child_invoke + sizeof(prog),
        int, (int (*)(int), int), child_cb, 41) == 43);
    lfi_ctx_free(child_ctx);
    lfi_box_free(child_box);
    lfi_free(engine);
}

int
main(void)
{
    pagesize = getpagesize();
#ifdef STORES_ONLY
    return 77;
#else
    test_snapshot(false, 3);
    test_snapshot(true, 3);
    test_snapshot(false, 0);
    return 0;
#endif
}
