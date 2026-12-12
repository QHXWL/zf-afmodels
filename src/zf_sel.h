/* zf_sel.h - self-contained remembered selection (.sel) engine for Nikon Zf C 3.01 Fenestra modules.
 *
 * Engine protocol (one Fenestra request per module entry):
 *   zf_sel_begin_load(s, "base") / zf_sel_begin_save(s, text, n)  ->  loop { zf_sel_submit(); ...reply...; zf_sel_reply() }
 *   zf_sel_reply() returns 1 while another request is needed, 0 when finished (s->op == ZF_SEL_OP_IDLE).
 * Header-only, no persistent allocation, zero relocations, clean under -Wall -Wextra -Wconversion -Wshadow.
 *
 * ZF_SEL_ONE_FILE: single file /FENESTRA/<base>.sel rewritten on each save using the Zf C 3.01
 * serialized card-remove wrapper (0x402E6B78 / 0x402E6BA0), probed via core.translation (AT S1E1R)
 * before core.machine preimage checks, with on-demand 64-byte core.memory path buffer reclaimed
 * immediately via FX_MEMORY_RECLAIM on every exit/abort path. Falls back to append-only
 * /FENESTRA/<base>nnnn.sel if remove is unavailable. */
#ifndef ZF_SEL_H
#define ZF_SEL_H
#include "fenestra_sdk.h"
#ifdef ZF_SEL_ONE_FILE
#include "fenestra_translation.h"
#include "fenestra_machine.h"
#include "fenestra_resources.h"
#define ZF_SEL_RM_ADDR   UINT64_C(0x402e6b78)
#define ZF_SEL_RM_BL     UINT64_C(0x402e6ba0)
#define ZF_SEL_DRAM_MIN  UINT64_C(0x0a00000000)
#define ZF_SEL_DRAM_MAX  UINT64_C(0x0a3ffff000)
#define ZF_SEL_PAR_MASK  UINT64_C(0x0000fffffffff000)
#define ZF_SEL_MEM_BYTES 64u
#endif

#define ZF_SEL_MAX_SEQ     0xffffu
#define ZF_SEL_READ_BYTES  32u
#define ZF_SEL_SAVE_TRIES  8u
#define ZF_SEL_TEXT_CAP    32u

enum {
    ZF_SEL_OP_IDLE = 0u, ZF_SEL_OP_OPEN_FILES, ZF_SEL_OP_PROBE_OPEN, ZF_SEL_OP_PROBE_CLOSE, ZF_SEL_OP_READ_OPEN, ZF_SEL_OP_READ,
    ZF_SEL_OP_READ_CLOSE, ZF_SEL_OP_SAVE_OPEN, ZF_SEL_OP_SAVE_WRITE, ZF_SEL_OP_SAVE_CLOSE
#ifdef ZF_SEL_ONE_FILE
    , ZF_SEL_OP_TRANS_OPEN, ZF_SEL_OP_RM_PROBE, ZF_SEL_OP_MACH_OPEN, ZF_SEL_OP_RM_CHECK, ZF_SEL_OP_MEM_OPEN,
    ZF_SEL_OP_DECL_RM, ZF_SEL_OP_OPEN_RM, ZF_SEL_OP_MAIN_OPEN, ZF_SEL_OP_MAIN_READ, ZF_SEL_OP_MAIN_CLOSE,
    ZF_SEL_OP_ALLOC, ZF_SEL_OP_PATH, ZF_SEL_OP_RM, ZF_SEL_OP_FREE
#endif
};
enum { ZF_SEL_SAVE_NONE = 0u, ZF_SEL_SAVED, ZF_SEL_SAVE_ERR };

typedef struct {
    char     base[4];               /* file prefix, e.g. "zfln" -> zfln0000.sel */
    uint32_t op;                    /* ZF_SEL_OP_* of the next / outstanding request */
    uint32_t saving;                /* 1: the current operation is a save (scan first if card.files was not open) */
    uint32_t k, phase, last1, first_missing;   /* probe state (zfx: zc_selk, zc_selphase, zc_sel_last1, zc_sel_first_missing) */
    uint32_t scanned;               /* 1 once a probe scan finished (next is valid) */
    uint32_t next;                  /* sequence the next save creates */
    uint32_t tries, werr;
    uint64_t files_h, file_h;
    uint32_t seq;                   /* sequence of the selection in use + 1 (restored or saved), 0 = none */
    uint32_t save_state;            /* ZF_SEL_SAVE_* of the last save */
    uint32_t rd_n;                  /* bytes read from the newest file (0 = none) */
    uint8_t  rd[ZF_SEL_READ_BYTES];
    uint32_t text_n;
    char     text[ZF_SEL_TEXT_CAP];
    uint32_t aborting;              /* 1: caller requested clean abort (e.g. FX_EVENT_STOP) */
#ifdef ZF_SEL_ONE_FILE
    uint64_t trans_h, mach_h, mem_h, mem_buf, mem_addr, rm_h;
    uint32_t rm_i, setup_done, have_main, main_ok, from_legacy, migrate, leg_n;
    uint32_t rm_leg, rm_err, use_legacy, in_maint;
#endif
} ZfSel;

static inline void zf_sel_name(const ZfSel *s, char *name, uint32_t cap, uint32_t seq) {
    static const char hex[] = "0123456789abcdef";
    if (cap < 13u) { if (cap) name[0] = '\0'; return; }
    for (uint32_t i = 0u; i < 4u; ++i) name[i] = s->base[i];
    for (uint32_t i = 0u; i < 4u; ++i) name[4u + i] = hex[(seq >> (12u - 4u * i)) & 0xfu];
    name[8] = '.'; name[9] = 's'; name[10] = 'e'; name[11] = 'l'; name[12] = '\0';
}

/* Exponential + binary probe step: 1 = probe s->k next, 0 = search finished. */
static inline int zf_sel_probe_result(ZfSel *s, int exists) {
    if (exists) s->last1 = s->k + 1u; else s->first_missing = s->k;
    if (s->phase == 0u) {
        if (exists) {
            uint32_t nk = s->k ? s->k * 2u : 1u;
            if (nk <= ZF_SEL_MAX_SEQ) { s->k = nk; return 1; }
            s->first_missing = ZF_SEL_MAX_SEQ + 1u;
        }
        s->phase = 1u;
    }
    if (s->last1 == 0u) return 0;
    if (s->first_missing - (s->last1 - 1u) > 1u) { s->k = ((s->last1 - 1u) + s->first_missing) / 2u; return 1; }
    return 0;
}

static inline void zf_sel_scan_reset(ZfSel *s) { s->k = s->phase = s->last1 = s->first_missing = 0u; }

/* Start the boot load (newest wins).  base = 4 lower-case chars. */
static inline void zf_sel_begin_load(ZfSel *s, const char *base) {
    for (uint32_t i = 0u; i < 4u; ++i) s->base[i] = base[i];
    zf_sel_scan_reset(s);
    s->saving = 0u; s->rd_n = 0u; s->aborting = 0u;
#ifdef ZF_SEL_ONE_FILE
    s->have_main = 0u; s->main_ok = 0u; s->from_legacy = 0u; s->migrate = 0u; s->leg_n = 0u;
    s->rm_leg = 0u; s->rm_err = 0u; s->use_legacy = 0u; s->in_maint = 0u;
    if (!s->files_h) s->op = ZF_SEL_OP_OPEN_FILES;
    else s->op = s->setup_done ? ZF_SEL_OP_MAIN_OPEN : ZF_SEL_OP_TRANS_OPEN;
#else
    s->op = s->files_h ? ZF_SEL_OP_PROBE_OPEN : ZF_SEL_OP_OPEN_FILES;
#endif
}

static inline int zf_sel_fail_save(ZfSel *s) {
    s->save_state = ZF_SEL_SAVE_ERR;
#ifdef ZF_SEL_ONE_FILE
    s->migrate = 0u; s->in_maint = 0u; s->rm_leg = 0u;
#endif
    s->op = ZF_SEL_OP_IDLE;
    return 0;
}

#ifdef ZF_SEL_ONE_FILE
static inline void zf_sel_start_save_op(ZfSel *s) {
    s->rm_leg = 0u; s->rm_err = 0u;
    if (s->rm_h && s->mem_h) {
        s->use_legacy = 0u;
        s->op = ZF_SEL_OP_ALLOC;
    } else if (!s->have_main && !s->last1 && !s->use_legacy) {
        s->op = ZF_SEL_OP_SAVE_OPEN;
    } else {
        s->use_legacy = 1u;
        if (!s->scanned) { zf_sel_scan_reset(s); s->op = ZF_SEL_OP_PROBE_OPEN; }
        else s->op = s->next <= ZF_SEL_MAX_SEQ ? ZF_SEL_OP_SAVE_OPEN : ZF_SEL_OP_IDLE;
    }
}
#endif

/* Start a save of text[0..n) (n < ZF_SEL_TEXT_CAP).  The base must have been set by zf_sel_begin_load. */
static inline void zf_sel_begin_save(ZfSel *s, const char *text, uint32_t n) {
    if (n >= ZF_SEL_TEXT_CAP) n = ZF_SEL_TEXT_CAP - 1u;
    for (uint32_t i = 0u; i < n; ++i) s->text[i] = text[i];
    s->text[n] = '\0'; s->text_n = n;
    s->saving = 1u; s->tries = 0u; s->werr = 0u; s->aborting = 0u;
#ifdef ZF_SEL_ONE_FILE
    s->in_maint = 0u; s->rm_leg = 0u; s->rm_err = 0u; s->use_legacy = 0u;
    if (!s->files_h) { s->op = ZF_SEL_OP_OPEN_FILES; return; }
    if (!s->setup_done) { s->op = ZF_SEL_OP_TRANS_OPEN; return; }
    zf_sel_start_save_op(s);
    if (s->op == ZF_SEL_OP_IDLE) (void)zf_sel_fail_save(s);
    return;
#endif
    if (!s->files_h) { zf_sel_scan_reset(s); s->scanned = 0u; s->op = ZF_SEL_OP_OPEN_FILES; }
    else if (!s->scanned) { zf_sel_scan_reset(s); s->op = ZF_SEL_OP_PROBE_OPEN; }
    else s->op = ZF_SEL_OP_SAVE_OPEN;
}

/* Request immediate clean abort (e.g. FX_EVENT_STOP): closes any open file and reclaims any path buffer.
 * Returns 1 if one or two cleanup requests must still be submitted via zf_sel_submit/zf_sel_reply, 0 if already idle. */
static inline int zf_sel_abort(ZfSel *s) {
    s->aborting = 1u;
#ifdef ZF_SEL_ONE_FILE
    s->migrate = 0u; s->leg_n = 0u; s->in_maint = 0u; s->rm_leg = 0u;
#endif
    if (s->file_h) { s->op = ZF_SEL_OP_READ_CLOSE; return 1; }
#ifdef ZF_SEL_ONE_FILE
    if (s->mem_buf) { s->op = ZF_SEL_OP_FREE; return 1; }
#endif
    s->aborting = 0u; s->op = ZF_SEL_OP_IDLE;
    return 0;
}

/* The caller accepted the bytes read by the load: the selection in use is the newest file. */
#ifdef ZF_SEL_ONE_FILE
static inline void zf_sel_restored(ZfSel *s) {
    if (s->from_legacy) {
        s->seq = s->last1;
        s->migrate = (s->rm_h && s->mem_h) ? 1u : 0u;
        s->main_ok = 0u;
    } else {
        s->seq = s->have_main ? 1u : s->last1;
        s->main_ok = s->have_main ? 1u : 0u;
        s->migrate = 0u;
    }
}
static inline int zf_sel_maint_pending(const ZfSel *s) {
    return s->op == ZF_SEL_OP_IDLE && s->files_h && (s->migrate || (s->leg_n && s->main_ok && s->rm_h && s->mem_h));
}
static inline void zf_sel_begin_maint(ZfSel *s) {
    s->aborting = 0u;
    if (s->migrate) {
        uint32_t n = s->rd_n < ZF_SEL_TEXT_CAP - 1u ? s->rd_n : ZF_SEL_TEXT_CAP - 1u;
        for (uint32_t i = 0u; i < n; ++i) s->text[i] = (char)s->rd[i];
        s->text[n] = '\0'; s->text_n = n;
        s->saving = 1u; s->tries = 0u; s->werr = 0u; s->in_maint = 1u;
        s->use_legacy = 0u; s->rm_leg = 0u; s->rm_err = 0u;
        s->op = (s->rm_h && s->mem_h) ? ZF_SEL_OP_ALLOC : ZF_SEL_OP_SAVE_OPEN;
    } else {
        s->saving = 0u; s->rm_leg = 1u; s->in_maint = 1u;
        s->op = ZF_SEL_OP_ALLOC;
    }
}
static inline uint32_t zf_sel_path(const ZfSel *s, char *d, uint32_t cap, uint32_t numbered, uint32_t seq) {
    char nm[16];
    static const char pre[] = { 'A', ':', '\\', 'F', 'E', 'N', 'E', 'S', 'T', 'R', 'A', '\\', '\0' };
    uint32_t p = 0u;
    if (numbered) zf_sel_name(s, nm, (uint32_t)sizeof(nm), seq);
    else { for (uint32_t i = 0u; i < 4u; ++i) nm[i] = s->base[i]; nm[4] = '.'; nm[5] = 's'; nm[6] = 'e'; nm[7] = 'l'; nm[8] = '\0'; }
    for (uint32_t i = 0u; pre[i] && p + 1u < cap; ++i) d[p++] = pre[i];
    for (const char *t = nm; *t && p + 1u < cap; ++t) d[p++] = *t;
    d[p] = '\0';
    return p + 1u;
}
static inline void zf_sel_rm_name(const ZfSel *s, char *d) {     /* "zf.sel.rm.<base>" */
    const char pre[] = "zf.sel.rm.";
    uint32_t p = 0u;
    for (; pre[p]; ++p) d[p] = pre[p];
    for (uint32_t i = 0u; i < 4u; ++i) d[p++] = s->base[i];
    d[p] = '\0';
}
static inline int zf_sel_end_setup(ZfSel *s) {
    s->setup_done = 1u;
    if (s->saving) {
        zf_sel_start_save_op(s);
        if (s->op == ZF_SEL_OP_IDLE) return zf_sel_fail_save(s);
        return 1;
    }
    s->op = ZF_SEL_OP_MAIN_OPEN;
    return 1;
}
#else
static inline void zf_sel_restored(ZfSel *s) { s->seq = s->last1; }
#endif

static inline FxResult zf_sel_file(ZfSel *s, FxSdkClient *c, const FxServiceModule *api, uint32_t fop, uint32_t mode,
                                   const char *name, uint64_t handle, uint32_t bytes, const char *tail, uint32_t tail_n) {
    uint8_t pkt[sizeof(FxFileRequest) + ZF_SEL_TEXT_CAP];
    FxFileRequest fr;
    uint8_t *z = (uint8_t *)&fr;
    for (uint32_t i = 0u; i < (uint32_t)sizeof(fr); ++i) z[i] = 0u;
    fr.mode = mode; fr.handle = handle; fr.bytes = bytes;
    if (name) { uint32_t i = 0u; while (name[i] && i + 1u < (uint32_t)sizeof(fr.name)) { fr.name[i] = name[i]; ++i; } }
    for (uint32_t i = 0u; i < (uint32_t)sizeof(fr); ++i) pkt[i] = z[i];
    if (tail_n > ZF_SEL_TEXT_CAP) tail_n = ZF_SEL_TEXT_CAP;
    for (uint32_t i = 0u; i < tail_n; ++i) pkt[sizeof(fr) + i] = (uint8_t)tail[i];
    return fx_sdk_platform(c, api, FX_BIND_CALL, s->files_h, fop, 0u, pkt, (uint32_t)sizeof(fr) + tail_n);
}

/* Submit the request for s->op (one request). */
static inline FxResult zf_sel_submit(ZfSel *s, FxSdkClient *c, const FxServiceModule *api) {
    char nm[16];
    switch (s->op) {
    case ZF_SEL_OP_OPEN_FILES: return fx_sdk_open(c, api, "card.files", 1u);
#ifdef ZF_SEL_ONE_FILE
    case ZF_SEL_OP_TRANS_OPEN: return fx_sdk_open(c, api, "core.translation", 1u);
    case ZF_SEL_OP_RM_PROBE: {
        const uint64_t a[8] = { s->rm_i ? ZF_SEL_RM_BL : ZF_SEL_RM_ADDR, FX_TRANSLATE_EL1_READ, 0u, 0u, 0u, 0u, 0u, 0u };
        return fx_sdk_platform(c, api, FX_BIND_CALL, s->trans_h, 0u, 0u, a, (uint32_t)sizeof(a));
    }
    case ZF_SEL_OP_MACH_OPEN: return fx_sdk_open(c, api, "core.machine", 1u);
    case ZF_SEL_OP_RM_CHECK: {
        const FxMachineRequest r = { .address = s->rm_i ? ZF_SEL_RM_BL : ZF_SEL_RM_ADDR, .value = 0u, .bytes = 4u, .reserved = 0u };
        return fx_sdk_platform(c, api, FX_BIND_CALL, s->mach_h, FX_MACHINE_READ, 0u, &r, (uint32_t)sizeof(r));
    }
    case ZF_SEL_OP_MEM_OPEN: return fx_sdk_open(c, api, "core.memory", 1u);
    case ZF_SEL_OP_DECL_RM: {
        FxBindingInfo b;
        uint8_t *z = (uint8_t *)&b;
        for (uint32_t i = 0u; i < (uint32_t)sizeof(b); ++i) z[i] = 0u;
        b.kind = FX_BIND_FUNCTION; b.abi = FX_CALL_U64_8; b.version = 1u; b.capabilities = FX_SDK_NATIVE; b.address = ZF_SEL_RM_ADDR;
        zf_sel_rm_name(s, b.name);
        return fx_sdk_declare(c, api, &b);
    }
    case ZF_SEL_OP_OPEN_RM: zf_sel_rm_name(s, nm); return fx_sdk_open(c, api, nm, 1u);   /* 15 bytes incl. NUL */
    case ZF_SEL_OP_ALLOC: return fx_sdk_memory_allocate(c, api, s->mem_h, ZF_SEL_MEM_BYTES, 1u);
    case ZF_SEL_OP_PATH: {
        char t[32];
        const uint32_t n = zf_sel_path(s, t, (uint32_t)sizeof(t), s->rm_leg, s->rm_leg ? s->leg_n - 1u : 0u);
        uint8_t pkt[sizeof(FxMemoryRequest) + 32u];
        const FxMemoryRequest r = { .handle = s->mem_buf, .bytes = n, .offset = 0u };
        for (uint32_t i = 0u; i < (uint32_t)sizeof(r); ++i) pkt[i] = ((const uint8_t *)&r)[i];
        for (uint32_t i = 0u; i < n; ++i) pkt[sizeof(r) + i] = (uint8_t)t[i];
        return fx_sdk_platform(c, api, FX_BIND_CALL, s->mem_h, FX_MEMORY_WRITE, 0u, pkt, (uint32_t)sizeof(r) + n);
    }
    case ZF_SEL_OP_RM: {
        const uint64_t a[8] = { s->mem_addr, 0u, 0u, 0u, 0u, 0u, 0u, 0u };
        return fx_sdk_platform(c, api, FX_BIND_CALL, s->rm_h, 0u, 0u, a, (uint32_t)sizeof(a));
    }
    case ZF_SEL_OP_FREE: return fx_sdk_memory_release(c, api, s->mem_h, s->mem_buf, 1u);
    case ZF_SEL_OP_MAIN_OPEN:
        for (uint32_t i = 0u; i < 4u; ++i) nm[i] = s->base[i];
        nm[4] = '.'; nm[5] = 's'; nm[6] = 'e'; nm[7] = 'l'; nm[8] = '\0';
        return zf_sel_file(s, c, api, FX_FILE_OPEN, FX_FILE_READ_ONLY, nm, 0u, 0u, 0, 0u);
    case ZF_SEL_OP_SAVE_OPEN:
        if (s->use_legacy) {
            zf_sel_name(s, nm, (uint32_t)sizeof(nm), s->next);
        } else {
            for (uint32_t i = 0u; i < 4u; ++i) nm[i] = s->base[i];
            nm[4] = '.'; nm[5] = 's'; nm[6] = 'e'; nm[7] = 'l'; nm[8] = '\0';
        }
        return zf_sel_file(s, c, api, FX_FILE_OPEN, FX_FILE_CREATE_EXCLUSIVE, nm, 0u, 0u, 0, 0u);
    case ZF_SEL_OP_MAIN_READ: return zf_sel_file(s, c, api, FX_FILE_READ, 0u, 0, s->file_h, ZF_SEL_READ_BYTES, 0, 0u);
    case ZF_SEL_OP_MAIN_CLOSE: return zf_sel_file(s, c, api, FX_FILE_CLOSE, 0u, 0, s->file_h, 0u, 0, 0u);
#endif
    case ZF_SEL_OP_PROBE_OPEN: case ZF_SEL_OP_READ_OPEN:
#ifndef ZF_SEL_ONE_FILE
    case ZF_SEL_OP_SAVE_OPEN:
#endif
        zf_sel_name(s, nm, (uint32_t)sizeof(nm), s->op == ZF_SEL_OP_PROBE_OPEN ? s->k : s->op == ZF_SEL_OP_READ_OPEN ? s->last1 - 1u : s->next);
        return zf_sel_file(s, c, api, FX_FILE_OPEN, s->op == ZF_SEL_OP_SAVE_OPEN ? FX_FILE_CREATE_EXCLUSIVE : FX_FILE_READ_ONLY,
                           nm, 0u, 0u, 0, 0u);
    case ZF_SEL_OP_READ: return zf_sel_file(s, c, api, FX_FILE_READ, 0u, 0, s->file_h, ZF_SEL_READ_BYTES, 0, 0u);
    case ZF_SEL_OP_SAVE_WRITE: return zf_sel_file(s, c, api, FX_FILE_WRITE, 0u, 0, s->file_h, s->text_n, s->text, s->text_n);
    case ZF_SEL_OP_PROBE_CLOSE: case ZF_SEL_OP_READ_CLOSE: case ZF_SEL_OP_SAVE_CLOSE:
        return zf_sel_file(s, c, api, FX_FILE_CLOSE, 0u, 0, s->file_h, 0u, 0, 0u);
    default: return FX_STATE;
    }
}

static inline int zf_sel_scan_done(ZfSel *s) {
    s->next = s->last1; s->scanned = 1u;
#ifdef ZF_SEL_ONE_FILE
    s->leg_n = (s->rm_h && s->mem_h) ? s->last1 : 0u;
    if (s->saving) {
        s->op = s->next <= ZF_SEL_MAX_SEQ ? ZF_SEL_OP_SAVE_OPEN : ZF_SEL_OP_IDLE;
        return s->op ? 1 : zf_sel_fail_save(s);
    }
    s->op = s->last1 ? ZF_SEL_OP_READ_OPEN : ZF_SEL_OP_IDLE;
    return s->op != ZF_SEL_OP_IDLE;
#endif
    if (s->saving) { s->op = s->next <= ZF_SEL_MAX_SEQ ? ZF_SEL_OP_SAVE_OPEN : ZF_SEL_OP_IDLE; return s->op ? 1 : zf_sel_fail_save(s); }
    s->op = s->last1 ? ZF_SEL_OP_READ_OPEN : ZF_SEL_OP_IDLE;
    return s->op != ZF_SEL_OP_IDLE;
}

/* Consume the reply of the request submitted for s->op.  1 = submit again, 0 = finished. */
static inline int zf_sel_reply(ZfSel *s, const FxServiceReply *rp) {
    const int ok = rp->result == FX_OK;
    switch (s->op) {
#ifdef ZF_SEL_ONE_FILE
    case ZF_SEL_OP_OPEN_FILES:
        if (ok && rp->value[0]) {
            s->files_h = rp->value[0];
            if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
            if (s->setup_done) return zf_sel_end_setup(s);
            s->op = ZF_SEL_OP_TRANS_OPEN;
            return 1;
        }
        if (s->saving) return zf_sel_fail_save(s);
        s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0;
    case ZF_SEL_OP_TRANS_OPEN:
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (ok && rp->value[0]) { s->trans_h = rp->value[0]; s->rm_i = 0u; s->op = ZF_SEL_OP_RM_PROBE; return 1; }
        return zf_sel_end_setup(s);
    case ZF_SEL_OP_RM_PROBE: {
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        const uint64_t va = s->rm_i ? ZF_SEL_RM_BL : ZF_SEL_RM_ADDR;
        const uint64_t par = rp->value[0];
        const uint64_t pa = (par & ZF_SEL_PAR_MASK) | (va & UINT64_C(0xfff));
        if (!ok || par == UINT64_MAX || (par & 1u) != 0u || pa < ZF_SEL_DRAM_MIN || pa >= ZF_SEL_DRAM_MAX) {
            return zf_sel_end_setup(s);
        }
        if (++s->rm_i >= 2u) s->op = ZF_SEL_OP_MACH_OPEN;
        return 1;
    }
    case ZF_SEL_OP_MACH_OPEN:
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (ok && rp->value[0]) { s->mach_h = rp->value[0]; s->rm_i = 0u; s->op = ZF_SEL_OP_RM_CHECK; return 1; }
        return zf_sel_end_setup(s);
    case ZF_SEL_OP_RM_CHECK:
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (!ok || (uint32_t)rp->value[0] != (s->rm_i ? 0x941799b8u : 0xf81e0ff4u)) return zf_sel_end_setup(s);
        if (++s->rm_i >= 2u) s->op = ZF_SEL_OP_MEM_OPEN;
        return 1;
    case ZF_SEL_OP_MEM_OPEN:
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (ok && rp->value[0]) { s->mem_h = rp->value[0]; s->op = ZF_SEL_OP_DECL_RM; return 1; }
        return zf_sel_end_setup(s);
    case ZF_SEL_OP_DECL_RM:
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (ok || rp->result == FX_STATE) { s->op = ZF_SEL_OP_OPEN_RM; return 1; }
        return zf_sel_end_setup(s);
    case ZF_SEL_OP_OPEN_RM:
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (ok && rp->value[0]) s->rm_h = rp->value[0];
        return zf_sel_end_setup(s);
    case ZF_SEL_OP_MAIN_OPEN:
        if (ok && rp->value[0]) {
            s->file_h = rp->value[0];
            s->op = s->aborting ? ZF_SEL_OP_MAIN_CLOSE : ZF_SEL_OP_MAIN_READ;
            return 1;
        }
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        s->have_main = 0u; zf_sel_scan_reset(s); s->op = ZF_SEL_OP_PROBE_OPEN; return 1;
    case ZF_SEL_OP_MAIN_READ: {
        uint32_t n = ok ? rp->bytes : 0u;
        if (n > ZF_SEL_READ_BYTES) n = ZF_SEL_READ_BYTES;
        for (uint32_t i = 0u; i < n; ++i) s->rd[i] = rp->data[i];
        s->rd_n = n;
        s->op = ZF_SEL_OP_MAIN_CLOSE; return 1;
    }
    case ZF_SEL_OP_MAIN_CLOSE:
        s->file_h = 0u;
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        s->have_main = s->rd_n ? 1u : 0u;
        zf_sel_scan_reset(s); s->op = ZF_SEL_OP_PROBE_OPEN; return 1;
    case ZF_SEL_OP_ALLOC:
        if (ok && rp->value[0] && rp->value[1]) {
            s->mem_buf = rp->value[0]; s->mem_addr = rp->value[1];
            s->op = s->aborting ? ZF_SEL_OP_FREE : ZF_SEL_OP_PATH;
            return 1;
        }
        if (s->aborting) { s->aborting = 0u; s->rm_leg = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (s->rm_leg) { s->leg_n = 0u; s->rm_leg = 0u; s->in_maint = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        s->rm_err = 1u; s->op = ZF_SEL_OP_SAVE_OPEN; return 1;
    case ZF_SEL_OP_PATH:
        if (s->aborting) { s->op = ZF_SEL_OP_FREE; return 1; }
        if (ok) { s->op = ZF_SEL_OP_RM; return 1; }
        if (s->rm_leg) s->leg_n = 0u; else s->rm_err = 1u;
        s->op = ZF_SEL_OP_FREE; return 1;
    case ZF_SEL_OP_RM:
        if (s->aborting) { s->op = ZF_SEL_OP_FREE; return 1; }
        if (s->rm_leg) {
            if (s->leg_n) --s->leg_n;
            if (s->leg_n) { s->op = ZF_SEL_OP_PATH; return 1; }
        }
        s->op = ZF_SEL_OP_FREE; return 1;
    case ZF_SEL_OP_FREE:
        s->mem_buf = 0u; s->mem_addr = 0u;
        if (s->aborting) { s->aborting = 0u; s->rm_leg = 0u; s->in_maint = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (s->rm_leg) { s->rm_leg = 0u; s->in_maint = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        s->op = ZF_SEL_OP_SAVE_OPEN; return 1;
    case ZF_SEL_OP_SAVE_OPEN:
        if (ok && rp->value[0]) {
            s->file_h = rp->value[0];
            s->op = s->aborting ? ZF_SEL_OP_SAVE_CLOSE : ZF_SEL_OP_SAVE_WRITE;
            return 1;
        }
        if (s->aborting) { s->aborting = 0u; s->in_maint = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (!s->use_legacy) {
            if (s->rm_h && s->mem_h && !s->rm_err && ++s->tries < 2u) {
                s->op = ZF_SEL_OP_ALLOC; return 1;
            }
            if (!s->rm_h || !s->mem_h || s->rm_err) {
                s->use_legacy = 1u; s->tries = 0u;
                if (!s->scanned) { zf_sel_scan_reset(s); s->op = ZF_SEL_OP_PROBE_OPEN; return 1; }
                if (s->next <= ZF_SEL_MAX_SEQ) return 1;
            }
            return zf_sel_fail_save(s);
        }
        if (++s->next, ++s->tries < ZF_SEL_SAVE_TRIES && s->next <= ZF_SEL_MAX_SEQ) return 1;
        return zf_sel_fail_save(s);
    case ZF_SEL_OP_SAVE_WRITE: if (!ok) s->werr = 1u; s->op = ZF_SEL_OP_SAVE_CLOSE; return 1;
    case ZF_SEL_OP_SAVE_CLOSE:
        s->file_h = 0u;
        if (s->aborting) { s->aborting = 0u; s->in_maint = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (!ok || s->werr) {
            s->save_state = ZF_SEL_SAVE_ERR;
            s->migrate = 0u;
            if (s->use_legacy) ++s->next;
        } else if (s->use_legacy) {
            s->save_state = ZF_SEL_SAVED;
            s->seq = s->next + 1u;
            ++s->next;
            s->migrate = 0u;
        } else {
            if (!s->in_maint) s->save_state = ZF_SEL_SAVED;
            s->seq = 1u; s->have_main = 1u; s->main_ok = 1u; s->migrate = 0u;
        }
        s->in_maint = 0u; s->op = ZF_SEL_OP_IDLE; return 0;
#else
    case ZF_SEL_OP_OPEN_FILES:
        if (ok && rp->value[0]) {
            s->files_h = rp->value[0];
            if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
            s->op = ZF_SEL_OP_PROBE_OPEN; return 1;
        }
        if (s->saving) return zf_sel_fail_save(s);
        s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0;
#endif
    case ZF_SEL_OP_PROBE_OPEN:
        if (ok && rp->value[0]) { s->file_h = rp->value[0]; s->op = ZF_SEL_OP_PROBE_CLOSE; return 1; }
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (zf_sel_probe_result(s, 0)) return 1;
        return zf_sel_scan_done(s);
    case ZF_SEL_OP_PROBE_CLOSE:
        s->file_h = 0u;
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (zf_sel_probe_result(s, 1)) { s->op = ZF_SEL_OP_PROBE_OPEN; return 1; }
        return zf_sel_scan_done(s);
    case ZF_SEL_OP_READ_OPEN:
        if (ok && rp->value[0]) {
            s->file_h = rp->value[0];
            s->op = s->aborting ? ZF_SEL_OP_READ_CLOSE : ZF_SEL_OP_READ;
            return 1;
        }
        s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0;
    case ZF_SEL_OP_READ: {
        uint32_t n = ok ? rp->bytes : 0u;
        if (n > ZF_SEL_READ_BYTES) n = ZF_SEL_READ_BYTES;
#ifdef ZF_SEL_ONE_FILE
        if (n) {
            for (uint32_t i = 0u; i < n; ++i) s->rd[i] = rp->data[i];
            s->rd_n = n;
            s->from_legacy = 1u;
        }
#else
        for (uint32_t i = 0u; i < n; ++i) s->rd[i] = rp->data[i];
        s->rd_n = n;
#endif
        s->op = ZF_SEL_OP_READ_CLOSE; return 1;
    }
    case ZF_SEL_OP_READ_CLOSE:
        s->file_h = 0u;
#ifdef ZF_SEL_ONE_FILE
        if (s->aborting && s->mem_buf) { s->op = ZF_SEL_OP_FREE; return 1; }
#endif
        s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0;
#ifndef ZF_SEL_ONE_FILE
    case ZF_SEL_OP_SAVE_OPEN:
        if (ok && rp->value[0]) {
            s->file_h = rp->value[0];
            s->op = s->aborting ? ZF_SEL_OP_SAVE_CLOSE : ZF_SEL_OP_SAVE_WRITE;
            return 1;
        }
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (++s->next, ++s->tries < ZF_SEL_SAVE_TRIES && s->next <= ZF_SEL_MAX_SEQ) return 1;
        return zf_sel_fail_save(s);
    case ZF_SEL_OP_SAVE_WRITE: if (!ok) s->werr = 1u; s->op = ZF_SEL_OP_SAVE_CLOSE; return 1;
    case ZF_SEL_OP_SAVE_CLOSE:
        s->file_h = 0u;
        if (s->aborting) { s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0; }
        if (!ok || s->werr) s->save_state = ZF_SEL_SAVE_ERR;
        else { s->save_state = ZF_SEL_SAVED; s->seq = s->next + 1u; }
        ++s->next; s->op = ZF_SEL_OP_IDLE; return 0;
#endif
    default: s->aborting = 0u; s->op = ZF_SEL_OP_IDLE; return 0;
    }
}

/* Parse "<id> k=v k=v": value of key (1..3 lower-case chars) preceded by start or a space; 1 = found (decimal, <= 9 digits). */
static inline int zf_sel_kv(const ZfSel *s, const char *key, uint32_t *val) {
    const uint32_t n = s->rd_n;
    uint32_t kl = 0u;
    while (key[kl]) ++kl;
    for (uint32_t i = 0u; i + kl + 1u < n; ++i) {
        if (i && s->rd[i - 1u] != ' ') continue;
        uint32_t j = 0u;
        while (j < kl && s->rd[i + j] == (uint8_t)key[j]) ++j;
        if (j != kl || s->rd[i + kl] != '=') continue;
        uint32_t p = i + kl + 1u, v = 0u, d = 0u;
        while (p < n && d < 9u && s->rd[p] >= '0' && s->rd[p] <= '9') { v = v * 10u + (uint32_t)(s->rd[p] - '0'); ++p; ++d; }
        if (!d) continue;
        *val = v;
        return 1;
    }
    return 0;
}

/* Text helpers for the save line. */
static inline uint32_t zf_sel_put_str(char *o, uint32_t p, uint32_t cap, const char *t) {
    while (*t && p + 1u < cap) o[p++] = *t++;
    if (p < cap) o[p] = '\0';
    return p;
}
static inline uint32_t zf_sel_put_u32(char *o, uint32_t p, uint32_t cap, uint32_t v) {
    char d[10];
    uint32_t n = 0u;
    do { d[n++] = (char)('0' + v % 10u); v /= 10u; } while (v && n < sizeof(d));
    while (n && p + 1u < cap) o[p++] = d[--n];
    if (p < cap) o[p] = '\0';
    return p;
}
/* " (saved)" / " (save err)" / "" for the status line. */
static inline const char *zf_sel_save_suffix(const ZfSel *s) {
    return s->save_state == ZF_SEL_SAVED ? " (saved)" : s->save_state == ZF_SEL_SAVE_ERR ? " (save err)" : "";
}
#endif
