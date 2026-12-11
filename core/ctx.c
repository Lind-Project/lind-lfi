#include "core.h"
#include "ctxreg.h"
#include "lfi_core.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

extern int
lfi_ctx_entry(struct LFIContext *ctx, uintptr_t *host_sp_ptr,
    uintptr_t entry) __asm__("lfi_ctx_entry");

#if defined(LFI_ARCH_X64)
extern int
lfi_ctx_resume_entry(struct LFIContext *ctx) __asm__("lfi_ctx_resume_entry");
#endif

extern void
lfi_ctx_end(struct LFIContext *ctx, int val) __asm__("lfi_ctx_end");

EXPORT struct LFIContext *
lfi_ctx_new(struct LFIBox *box, void *userdata)
{
    pku_host_access();

    struct LFIContext *ctx = malloc(sizeof(struct LFIContext));
    if (!ctx) {
        lfi_error = LFI_ERR_ALLOC;
        return NULL;
    }

    // The ctxreg array lives in a two-page block: a read-only runtime call
    // page followed by the read-write ctxreg page holding the array.
    size_t pagesize = box->engine->opts.pagesize;
    void *block = mmap(NULL, CTX_BLOCK_SIZE(pagesize), PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (block == MAP_FAILED) {
        free(ctx);
        lfi_error = LFI_ERR_ALLOC;
        return NULL;
    }

    if (!ctx_block_init(block, pagesize, box->pkey, ctx)) {
        munmap(block, CTX_BLOCK_SIZE(pagesize));
        free(ctx);
        lfi_error = LFI_ERR_MMAP;
        return NULL;
    }

    *ctx = (struct LFIContext) {
        .ctxreg = (uint64_t *) ((char *) block +
            CTX_BLOCK_CTXREG_OFF(pagesize)),
        .block = block,
        .userdata = userdata,
        .box = box,
    };

#ifdef SEGUE_CACHE_GS
    ctx->gs_cache = &lfi_invoke_info.gs_base;
#endif

    lfi_ctx_regs_init(ctx);

    return ctx;
}

EXPORT struct LFIContext *
lfi_ctx_duplicate(struct LFIContext *ctx, struct LFIBox *new_box)
{
#if defined(LFI_ARCH_X64)
    if (ctx->box->engine != new_box->engine ||
        ctx->box->size != gb(4) || new_box->size != gb(4) ||
        new_box == ctx->box || new_box->engine->opts.stores_only) {
        lfi_error = LFI_ERR_UNSUPPORTED;
        return NULL;
    }
#ifdef STORES_ONLY
    lfi_error = LFI_ERR_UNSUPPORTED;
    return NULL;
#endif
    struct LFIContext *copy = lfi_ctx_new(new_box, ctx->userdata);
    if (!copy)
        return NULL;
    copy->regs = ctx->regs;
    // Host continuations belong to the original invocation, not the child.
    copy->regs.host_sp = 0;
    copy->regs.rsp = new_box->base + (uint32_t) ctx->regs.rsp;
    copy->regs.r11 = new_box->base + (uint32_t) ctx->regs.r11;
    copy->regs.r14 = new_box->base;
    copy->regs.retaddr = ctx->regs.retaddr
        ? new_box->base + (uint32_t) ctx->regs.retaddr : 0;
    copy->regs.pkey = new_box->pkey;
    memcpy(copy->ctxreg, ctx->ctxreg, CTXREG_SLOTS * sizeof(uint64_t));
    uint64_t tp = lfi_ctx_get_tp(ctx);
    if (tp >= ctx->box->base && tp - ctx->box->base < ctx->box->size)
        tp = new_box->base + (uint32_t) tp;
    lfi_ctx_set_tp(copy, tp);
    lfi_ctx_regs_relink_ctxreg(copy);
    return copy;
#else
    lfi_error = LFI_ERR_UNSUPPORTED;
    return NULL;
#endif
}

EXPORT void *
lfi_ctx_data(struct LFIContext *ctx)
{
    return ctx->userdata;
}

static int
ctx_run(struct LFIContext *ctx, uintptr_t entry, bool resume)
{
    lfi_init_sigaltstack(ctx->box->engine);
    // Save the ctx in invoke info so it can be retrieved via lfi_cur_ctx.
    struct LFIContext **prev_ctx = lfi_invoke_info.ctx;
    lfi_invoke_info.ctx = &ctx;
#ifdef SEGUE_CACHE_GS
    // These entry paths bypass the trampoline, so bind the %gs cache here.
    ctx->gs_cache = &lfi_invoke_info.gs_base;
#endif
    // Enter the sandbox, saving the stack pointer to host_sp.
    ctx->in_ctx_run = true;
    int ret =
#if defined(LFI_ARCH_X64)
        resume ? lfi_ctx_resume_entry(ctx) :
#endif
        lfi_ctx_entry(ctx, (uintptr_t *) &ctx->regs.host_sp, entry);
    ctx->in_ctx_run = false;
    // The run did not end in an aborted callback (see
    // lfi_ctx_abort_cb_status), although a nested invocation may have.
    ctx->abort_status = 0;
    lfi_invoke_info.ctx = prev_ctx;
    return ret;
}

EXPORT int
lfi_ctx_run(struct LFIContext *ctx, uintptr_t entry)
{
    return ctx_run(ctx, entry, false);
}

EXPORT bool
lfi_ctx_resume(struct LFIContext *ctx, int *code)
{
#if defined(LFI_ARCH_X64)
    struct LFIMapInfo map;
    if (!ctx || ctx->in_ctx_run ||
        !lfi_box_ptrvalid(ctx->box, ctx->regs.r11) ||
        !lfi_box_mquery(ctx->box, ctx->regs.r11, &map) ||
        !(map.prot & LFI_PROT_EXEC)) {
        lfi_error = LFI_ERR_INVAL;
        return false;
    }

    int ret = ctx_run(ctx, 0, true);
    if (code)
        *code = ret;
    return true;
#else
    lfi_error = LFI_ERR_UNSUPPORTED;
    return false;
#endif
}

EXPORT void
lfi_ctx_free(struct LFIContext *ctx)
{
    if (!ctx)
        return;
    munmap(ctx->block, CTX_BLOCK_SIZE(ctx->box->engine->opts.pagesize));
    free(ctx);
}

EXPORT struct LFIRegs *
lfi_ctx_regs(struct LFIContext *ctx)
{
    return &ctx->regs;
}

EXPORT uint64_t
lfi_ctx_get_tp(struct LFIContext *ctx)
{
    return ctx->ctxreg[CTXREG_TP_OFFSET / 8];
}

EXPORT void
lfi_ctx_set_tp(struct LFIContext *ctx, uint64_t tp)
{
    ctx->ctxreg[CTXREG_TP_OFFSET / 8] = tp;
# if defined(LFI_ARCH_ARM64)
    ctx->regs.x25 = (uint64_t) &ctx->ctxreg[0];
# elif defined(LFI_ARCH_X64)
    ctx->regs.r15 = (uint64_t) &ctx->ctxreg[0];
# elif defined(LFI_ARCH_RISCV64)
    ctx->regs.s10 = (uint64_t) &ctx->ctxreg[0];
# else
# error "CTXREG: architecture not supported"
# endif
}

EXPORT void
lfi_ctx_exit(struct LFIContext *ctx, int code)
{
    // Exit the sandbox, restoring the stack pointer to the value in host_sp.
    if (!ctx->in_ctx_run)
        abort();
    lfi_ctx_end(ctx, code);
}

EXPORT struct LFIBox *
lfi_ctx_box(struct LFIContext *ctx)
{
    return ctx->box;
}

EXPORT struct LFIContext *
lfi_cur_ctx(void)
{
    return *lfi_invoke_info.ctx;
}

EXPORT void
lfi_ctx_abort_cb(struct LFIContext *ctx)
{
    ctx->abort_callback = 1;
}

EXPORT bool
lfi_ctx_abort_cb_status(struct LFIContext *ctx)
{
    return ctx->abort_status == 1;
}
