/* zf-afmodels.wlm — load optimized EXPEED 7 subject-detection weights on Nikon Zf C3.01.
 *
 * The stock firmware copies each subject-detection network from SPI-NOR XIP
 * (read-only to modules) into one DRAM work area at boot (loader 0x40C9BB60)
 * and the NeuPro auto-mode blobs into the DSP area (loader 0x40C930E8). The
 * NPU/DSP then run from those DRAM copies. This module replaces the copies:
 *
 *   PCNN 700/740/744/750/754  dst = [0x0A02FB3FA8] + [[0x0A02FB4028]+0x80] + slot offset
 *                             file = Z8M1 (64-byte header + payload), payload -> dst + hoff
 *   NeuPro QDATA animal/veh.  dst = [0x0A02F94210] + 0xDF0000 / 0xC70000
 *                             file = raw container of identical size
 *
 * Safety rules (see README.md):
 *   - Only writes when the DRAM region CRC equals the stock CRC (or bytes this
 *     module wrote earlier this session; QDATA also accepts the loader-patched
 *     form and runtime-mutated forms proven by sample). Anything else is left alone.
 *   - Every card file is fully validated (header, size, CRC32, EOF) before the
 *     first byte reaches the work area; after writing, the region is cleaned
 *     to PoC and re-CRC'd. A failed verify restores stock from SPI-NOR.
 *   - "Stock" (menu) and module STOP restore stock bytes from SPI-NOR.
 *   - A 2 s watchdog re-applies if the firmware re-copies stock weights
 *     (cold resume path; mark-loaded resume does not re-copy — conflict #214).
 * Native helpers are called through declared U64_8 bindings whose 16-byte
 * preimages are verified first: memcpy 0x4123D580, card open/read/close.
 */
#include "fenestra_sdk.h"
#include "fenestra_machine.h"
#include "fenestra_resources.h"
#include "zf_afmodels_payload.h"
#define ZF_SEL_ONE_FILE
#include "zf_sel.h"   /* remembered-selection (.sel) engine, as in zf-focus-spoof */

#define SUB_BYTES       0x10000u   /* module CRC window / TO_MODULE step */
#define PIECE_BYTES     0x40000u   /* native card read step */
#define STAGE_WHOLE     0x180000u  /* >= largest file (64 + 0x178E2E) */
#define STAGE_SMALL     0x10000u   /* fallback when the RTOS heap refuses 1.5 MiB */
#define MISC_BYTES      0x1000u
#define ALIGN_BYTES     0x1000u
#define CLEAN_MAX       0x100000u  /* core.machine cache-range limit */
#define MISC_DONE_OFF   0x80u
#define MISC_EOF_OFF    0x40u
#define WATCH_MAX       4u
#define WATCH_PERIOD_MS 2000u
#define UNKNOWN_RETRIES 3u
#define CARD_NOT_FOUND  0x80000010u
#define DQ_SAMP_OFF     0xE0000u   /* QDATA discriminating sample (stock != opt, outside observed mutation band) */
#define DQ_SAMP_LEN     64u
#define BIRD_VARIANT_COUNT 4u   /* V4 (default), V3, V2, V3_CAL */
#define AUTO_VARIANT_COUNT 3u   /* v2 (default), v1, v1_CAL */
#define BIRD_INDEX      2u
#define FACE_INDEX      8u   /* FACENP refiner row (validate-only, #392) */

enum { UI_PAGE = 1u, UI_MODELS, UI_BIRD, UI_AUTO, UI_FACE, UI_STATUS, UI_ROW0 };
#define UI_CONTROL_COUNT (UI_ROW0 - 1u + ZF_AFM_MODEL_COUNT)

enum {
    M_PENDING = 0u, M_STOCK, M_OPT, M_NOFILE, M_BADFILE, M_NOTLOADED, M_UNKNOWN,
    M_IOERR, M_ADDR, M_VERIFY, M_RESTORE_FAIL, M_STAGED
};

enum {
    S_OPEN_MACH = 0u, S_QUERY_MACH, S_OPEN_MEM, S_PRE_READ, S_DECL_FN, S_OPEN_FN, S_ALLOC,
    S_UI_QUERY, S_UI_BUILD,
    S_PASS_NEXT,                       /* logic */
    S_BASE_WORK, S_BASE_CFG, S_BASE_OFF, S_BASE_Q,
    S_M_BEGIN,                         /* logic */
    S_M_LOADED, S_M_STATUS_UI,
    S_DET_COPY, S_DET_TOMOD,
    S_F_PATH, S_F_OPEN, S_F_CI, S_F_ZERO, S_F_READ, S_F_DONE, S_F_INV, S_F_TOMOD,
    S_F_EOF_ZERO, S_F_EOF_READ, S_F_EOF_DONE, S_F_CLOSE,
    S_A_COPY,
    S_A_OPEN, S_A_CI, S_A_ZERO, S_A_READ, S_A_DONE, S_A_INV, S_A_COPY_CHUNK, S_A_CLOSE,
    S_CLEAN, S_R_COPY, S_A_PATCH,
    S_W_DRAM, S_W_NOR,
    S_M_ROW_UI, S_STATUS_UI,
    S_IDLE, S_WATCH,
    S_SEL_LOAD, S_SEL_SAVE,
    S_DISABLED
};

enum { DET_INITIAL = 0u, DET_VERIFY_APPLY, DET_VERIFY_RESTORE, DET_STOCK_EXPECT };

typedef struct {
    uint32_t status;
    uint32_t unknown_count;
    uint32_t applied_crc;      /* CRC of bytes this module wrote (0 = none) */
    uint32_t applied_variant;
    uint64_t dst;              /* start of the module-owned region (dst + hoff) */
    uint32_t watch_n;
    uint32_t watch_off[WATCH_MAX];
    uint64_t watch_val[WATCH_MAX];
} ModelState;

static FxSdkClient client;
static uint32_t stage;
static uint32_t stopping, stop_planned;
static uint32_t fatal;                 /* 0 or reason code */
static const char *fatal_text;
static uint32_t ui_caps, ui_idx;

static uint64_t mach_handle, mem_handle, buf_handle, buf_addr, buf_bytes;
static uint64_t fn_handle[ZF_AFM_FN_COUNT];
static uint32_t fn_idx, pre_half;
static uint32_t data_line = 64u;
static uint64_t misc_addr, scratch_addr, stage_addr;
static uint32_t stage_bytes;

static uint32_t want_opt = 1u;
static uint32_t bird_variant;          /* 0 = V4 pose-balanced (default), 1 = V3, 2 = V2, 3 = V3_CAL */
static uint32_t auto_variant;          /* 0 = v2 (default), 1 = v1, 2 = v1 calibrated */
static uint32_t face_variant;          /* FACENP: 0 = V2 (default), 1 = V1 (validate-only, #392) */
static ZfSel sel;
static uint32_t sel_pass_pending;      /* pass mask to run after a save completes (0 = none) */

static void sel_load_done(void) {
    uint32_t v, bird_v = 0u, has_bird = 0u, has_auto = 0u;
    if (sel.rd_n && zf_sel_kv(&sel, "auto", &v)) has_auto = 1u;
    if (has_auto && v < AUTO_VARIANT_COUNT) auto_variant = v;
    if (sel.rd_n && zf_sel_kv(&sel, "opt", &v) && v <= 1u) want_opt = v;
    if (sel.rd_n && zf_sel_kv(&sel, "bird", &bird_v)) has_bird = 1u;
    if (has_bird) {
        if (!has_auto) {
            /* legacy Dec-04 file (no auto= key): bird order was [V3, V2] */
            bird_variant = bird_v == 0u ? 1u : bird_v == 1u ? 2u : 0u;
        } else if (bird_v < BIRD_VARIANT_COUNT) bird_variant = bird_v;
    }
    if (sel.rd_n && zf_sel_kv(&sel, "face", &v) && v < 2u) face_variant = v;
}
static uint32_t sel_format(char *out, uint32_t cap) {
    uint32_t p = zf_sel_put_str(out, 0u, cap, "zf-afmodels");
    p = zf_sel_put_str(out, p, cap, " opt=");
    p = zf_sel_put_u32(out, p, cap, want_opt);
    p = zf_sel_put_str(out, p, cap, " bird=");
    p = zf_sel_put_u32(out, p, cap, bird_variant);
    p = zf_sel_put_str(out, p, cap, " auto=");
    p = zf_sel_put_u32(out, p, cap, auto_variant);
    p = zf_sel_put_str(out, p, cap, " face=");
    p = zf_sel_put_u32(out, p, cap, face_variant);
    return zf_sel_put_str(out, p, cap, "\n");
}
static void sel_begin_save(uint32_t pass_mask_after) {
    char t[32];
    uint32_t n = sel_format(t, (uint32_t)sizeof(t));
    sel_pass_pending = pass_mask_after;
    zf_sel_begin_save(&sel, t, n);
    stage = S_SEL_SAVE;
}
static uint32_t pass_mask, pass_cursor, pass_active;
static uint32_t cur;                   /* model index in the current job */
static uint64_t work_base, work_cfg, qdata_base;
static uint32_t work_ok, qdata_ok, work_tried, qdata_tried;
static ModelState ms[ZF_AFM_MODEL_COUNT];

static uint32_t det_purpose, det_pos, det_crc, dram_crc;
static uint32_t stock_expected_crc, initial_dram_crc;
static uint64_t det_src_base;
static uint32_t patch_idx, patch_purpose;
static uint8_t det_samp[DQ_SAMP_LEN], stock_samp[DQ_SAMP_LEN], file_samp[DQ_SAMP_LEN];
static uint32_t det_samp_ok, stock_samp_ok, file_samp_ok;
static void samp_capture(uint8_t *dst, uint32_t *ok, uint32_t file_off, const uint8_t *data, uint32_t n) {
    if (file_off < DQ_SAMP_OFF + DQ_SAMP_LEN && file_off + n > DQ_SAMP_OFF) {
        uint32_t a = file_off < DQ_SAMP_OFF ? DQ_SAMP_OFF : file_off;
        uint32_t b = file_off + n > DQ_SAMP_OFF + DQ_SAMP_LEN ? DQ_SAMP_OFF + DQ_SAMP_LEN : file_off + n;
        for (uint32_t i = a; i < b; ++i) dst[i - DQ_SAMP_OFF] = data[i - file_off];
        *ok = 1u;
    }
}
static int samp_eq(const uint8_t *a, const uint8_t *b) {
    for (uint32_t i = 0u; i < DQ_SAMP_LEN; ++i) if (a[i] != b[i]) return 0;
    return 1;
}
static uint32_t restore_status;
static uint32_t clean_pos, clean_purpose;
static int32_t fd;
static uint32_t fd_open;
static uint32_t f_total, f_pos, f_piece, f_sub, f_err, f_crc, f_expect_crc, f_variant;
static uint32_t w_k;
static uint64_t w_dram;
static uint64_t watch_due;
static uint32_t watch_cursor, watch_word;

static uint8_t mbuf[SUB_BYTES];
static uint32_t crc_table[256];
static uint32_t crc_ready;

/* ---------- small helpers ---------- */
static void copy_str(char *dst, uint32_t cap, const char *src) {
    uint32_t i = 0u;
    if (!dst || !cap) return;
    while (src && src[i] && i + 1u < cap) { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}
static uint32_t append_str(char *dst, uint32_t pos, uint32_t cap, const char *src) {
    while (src && *src && pos + 1u < cap) dst[pos++] = *src++;
    if (pos < cap) dst[pos] = '\0';
    return pos;
}
static uint32_t append_u32(char *dst, uint32_t pos, uint32_t cap, uint32_t v) {
    char d[12]; uint32_t n = 0u;
    do { d[n++] = (char)('0' + v % 10u); v /= 10u; } while (v && n < sizeof(d));
    while (n && pos + 1u < cap) dst[pos++] = d[--n];
    if (pos < cap) dst[pos] = '\0';
    return pos;
}
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1u) & ~(a - 1u); }
static uint32_t min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void crc_init(void) {
    if (crc_ready) return;
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t c = i;
        for (uint32_t k = 0u; k < 8u; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_table[i] = c;
    }
    crc_ready = 1u;
}
/* Running value is the pre-inverted register; start with 0xFFFFFFFF. */
static uint32_t crc_update(uint32_t c, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) c = crc_table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c;
}

static const ZfAfmModel *M(void) { return &zf_afm_models[cur]; }
static uint32_t variant_of(uint32_t i) {
    uint32_t v = 0u;
    if (i == BIRD_INDEX) v = bird_variant;
    else if (i == FACE_INDEX) v = face_variant;
    else if (zf_afm_models[i].kind == ZF_AFM_KIND_QDATA) v = auto_variant;
    if (v >= zf_afm_models[i].variant_count) v = zf_afm_models[i].variant_count - 1u;
    return v;
}
static uint32_t eff_plen(const ZfAfmModel *m, uint32_t v) {
    return m->plen_var[v] ? m->plen_var[v] : m->plen;
}
static uint32_t is_pcnn(void) { return M()->kind == ZF_AFM_KIND_PCNN; }
static uint32_t is_refiner(void) { return M()->kind == ZF_AFM_KIND_REFINER; }
static uint32_t is_arm64(void) { return M()->kind == ZF_AFM_KIND_ARM64; }
static uint32_t is_validate_only(void) { return M()->kind >= ZF_AFM_KIND_REFINER; }
static uint32_t is_qdata(void) { return M()->kind == ZF_AFM_KIND_QDATA; }
/* DSP loader/job init patches seg_base+0x38 with the segment's DSP-view
 * self-address (uint32_t)VA + 0x40000000, verified on HW 2026-12-12 (#393). */
static uint32_t qpatch_word(const ZfAfmModel *m, uint32_t seg_base) {
    /* DSP-view self-address: (uint32_t)ARM_VA + 0x40000000 (HW-verified, #393) */
    return (uint32_t)(qdata_base + m->dst_off + seg_base) + 0x40000000u;
}
static uint32_t is_stock_crc(uint32_t crc) {
    /* QDATA DRAM may be in NOR form (seg patches not yet written by job init)
     * or patched form, depending on when the module pass runs (#393 HW). */
    return is_qdata() ? (crc == stock_expected_crc || crc == M()->stock_crc)
                      : (crc == M()->stock_crc);
}
/* CRC over a QDATA blob with seg+0x38 words replaced by their patched form. */
static uint32_t crc_update_qdata(uint32_t c, uint32_t file_off, const uint8_t *p, uint32_t n,
                                 const ZfAfmModel *m) {
    uint32_t pos = 0u;
    while (pos < n) {
        uint32_t off = file_off + pos;
        uint32_t take = n - pos;
        const uint8_t *src = p + pos;
        uint8_t pwbuf[4];
        for (uint32_t i = 0u; i < m->seg_count; ++i) {
            uint32_t pw = m->seg_bases[i] + 0x38u;
            if (off >= pw && off < pw + 4u) {
                uint32_t w = qpatch_word(m, m->seg_bases[i]);
                pwbuf[0] = (uint8_t)w; pwbuf[1] = (uint8_t)(w >> 8);
                pwbuf[2] = (uint8_t)(w >> 16); pwbuf[3] = (uint8_t)(w >> 24);
                src = pwbuf + (off - pw);
                if (take > pw + 4u - off) take = pw + 4u - off;
                break;
            }
            if (pw > off && pw < off + take) take = pw - off;
        }
        c = crc_update(c, src, take);
        pos += take;
    }
    return c;
}
static uint32_t file_total(void) { uint32_t ep = eff_plen(M(), variant_of(cur)); return (is_pcnn() || is_refiner()) ? ZF_AFM_Z8M1_HEADER + ep : ep; }
static uint32_t payload_skip(void) { return (is_pcnn() || is_refiner()) ? ZF_AFM_Z8M1_HEADER : 0u; }

static const char *status_text(uint32_t s) {
    switch (s) {
    case M_STOCK:        return "Stock";
    case M_OPT:          return "Optimized";
    case M_NOFILE:       return "No file (stock)";
    case M_BADFILE:      return "Bad file (stock kept)";
    case M_NOTLOADED:    return "Not loaded yet";
    case M_UNKNOWN:      return "RAM not stock (skipped)";
    case M_IOERR:        return "Card I/O error";
    case M_ADDR:         return "Address check failed";
    case M_VERIFY:       return "Verify failed -> stock";
    case M_RESTORE_FAIL: return "Restore FAILED";
    case M_STAGED:     return "Validated (inactive)";
    default:             return "Waiting";
    }
}

static void format_status(char *out, uint32_t cap) {
    uint32_t pos = 0u, opt = 0u, other = 0u, staged = 0u;
    out[0] = '\0';
    if (fatal) { append_str(out, 0u, cap, fatal_text ? fatal_text : "Disabled"); return; }
    if (pass_active && pass_mask) {
        pos = append_str(out, pos, cap, "Working: ");
        append_str(out, pos, cap, zf_afm_models[cur].label);
        return;
    }
    for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) {
        if (ms[i].status == M_OPT) ++opt;
        else if (ms[i].status == M_STAGED) ++staged;
        else if (ms[i].status == M_STOCK || ms[i].status == M_NOFILE) { /* expected when not chosen */ }
        else ++other;
    }
    pos = append_str(out, pos, cap, "Optimized ");
    pos = append_u32(out, pos, cap, opt);
    pos = append_str(out, pos, cap, "/");
    pos = append_u32(out, pos, cap, ZF_AFM_MODEL_COUNT);
    if (staged) {
        pos = append_str(out, pos, cap, ", ");
        pos = append_u32(out, pos, cap, staged);
        append_str(out, pos, cap, " staged inactive");
    }
    if (other) {
        pos = append_str(out, pos, cap, ", ");
        pos = append_u32(out, pos, cap, other);
        append_str(out, pos, cap, " need attention");
    }
}

/* ---------- service submit helpers ---------- */
static FxResult mach_op(const FxServiceModule *api, uint32_t op, uint64_t addr, uint32_t bytes) {
    FxMachineRequest r = { .address = addr, .value = 0u, .bytes = bytes, .reserved = 0u };
    return fx_sdk_platform(&client, api, FX_BIND_CALL, mach_handle, op, 0u, &r, sizeof(r));
}
static FxResult mach_op_value(const FxServiceModule *api, uint32_t op, uint64_t addr, uint32_t bytes,
                              uint64_t value) {
    FxMachineRequest r = { .address = addr, .value = value, .bytes = bytes, .reserved = 0u };
    return fx_sdk_platform(&client, api, FX_BIND_CALL, mach_handle, op, 0u, &r, sizeof(r));
}
static FxResult native_call(const FxServiceModule *api, uint32_t fn, uint64_t a0, uint64_t a1,
                            uint64_t a2, uint64_t a3) {
    const uint64_t a[8] = { a0, a1, a2, a3, 0u, 0u, 0u, 0u };
    return fx_sdk_platform(&client, api, FX_BIND_CALL, fn_handle[fn], 0u, 0u, a, sizeof(a));
}
static FxResult to_module(const FxServiceModule *api, uint64_t native_addr, uint32_t n) {
    return fx_sdk_memory_module(&client, api, mem_handle, buf_handle, (uint32_t)(native_addr - buf_addr),
                                mbuf, n, 1u);
}

static FxResult submit_ui(const FxServiceModule *api, uint32_t id) {
    FxUiControl c = { .abi = FX_PLATFORM_ABI, .bytes = (uint32_t)sizeof(c),
                      .flags = FX_UI_VISIBLE | FX_UI_ENABLED };
    c.id = id;
    if (id == UI_PAGE) {
        c.kind = FX_UI_PAGE;
        if (ui_caps & FX_UI_CAP_ROOT) c.flags |= FX_UI_ROOT;
        copy_str(c.label, sizeof(c.label), "AF Subject Models");
        copy_str(c.text, sizeof(c.text), "Optimized EXPEED 7 detectors");
    } else if (id == UI_MODELS) {
        c.parent = UI_PAGE; c.kind = FX_UI_CHOICE; c.option_count = 2u; c.value = want_opt;
        if (fatal) c.flags &= ~(uint32_t)FX_UI_ENABLED;
        copy_str(c.label, sizeof(c.label), "Detection models");
        copy_str(c.text, sizeof(c.text), "Card files in FENESTRA/");
        copy_str(c.options[0], sizeof(c.options[0]), "Stock");
        copy_str(c.options[1], sizeof(c.options[1]), "Optimized");
    } else if (id == UI_BIRD) {
        c.parent = UI_PAGE; c.kind = FX_UI_CHOICE; c.option_count = BIRD_VARIANT_COUNT; c.value = bird_variant;
        if (fatal) c.flags &= ~(uint32_t)FX_UI_ENABLED;
        copy_str(c.label, sizeof(c.label), "Bird model");
        copy_str(c.text, sizeof(c.text), "PCNNP744_V4/V3/V2/CAL.BIN");
        copy_str(c.options[0], sizeof(c.options[0]), "v4 pose-balanced (rec.)");
        copy_str(c.options[1], sizeof(c.options[1]), "v3 low false-positive");
        copy_str(c.options[2], sizeof(c.options[2]), "v2 high recall");
        copy_str(c.options[3], sizeof(c.options[3]), "v3 calibrated");
    } else if (id == UI_AUTO) {
        c.parent = UI_PAGE; c.kind = FX_UI_CHOICE; c.option_count = AUTO_VARIANT_COUNT; c.value = auto_variant;
        if (fatal) c.flags &= ~(uint32_t)FX_UI_ENABLED;
        copy_str(c.label, sizeof(c.label), "Auto models");
        copy_str(c.text, sizeof(c.text), "QDATA_ANI_V2 / VEH_V2.BIN");
        copy_str(c.options[0], sizeof(c.options[0]), "v2 (recommended)");
        copy_str(c.options[1], sizeof(c.options[1]), "v1");
        copy_str(c.options[2], sizeof(c.options[2]), "v1 calibrated");
    } else if (id == UI_FACE) {
        c.parent = UI_PAGE; c.kind = FX_UI_CHOICE; c.option_count = 2u; c.value = face_variant;
        if (fatal) c.flags &= ~(uint32_t)FX_UI_ENABLED;
        copy_str(c.label, sizeof(c.label), "Face refiner");
        copy_str(c.text, sizeof(c.text), "FACENP_V2 / FACENP.BIN (inactive)");
        copy_str(c.options[0], sizeof(c.options[0]), "v2 (default)");
        copy_str(c.options[1], sizeof(c.options[1]), "v1");
    } else if (id == UI_STATUS) {
        c.parent = UI_PAGE; c.kind = FX_UI_ACTION;
        copy_str(c.label, sizeof(c.label), "Status");
        format_status(c.text, sizeof(c.text));
    } else {
        uint32_t i = id - UI_ROW0;
        c.parent = UI_PAGE; c.kind = FX_UI_ACTION;
        copy_str(c.label, sizeof(c.label), zf_afm_models[i].label);
        copy_str(c.text, sizeof(c.text), status_text(ms[i].status));
    }
    return fx_sdk_ui(&client, api, &c);
}

/* ---------- pass / job control (logic only) ---------- */
static void start_pass(uint32_t mask) {
    pass_mask |= mask;
    if (!pass_active) {
        pass_active = 1u; pass_cursor = 0u;
        work_ok = 0u; qdata_ok = 0u; work_tried = 0u; qdata_tried = 0u;
    }
    stage = S_PASS_NEXT;
}
static void finish_model(uint32_t status) {
    if (status == M_UNKNOWN || status == M_VERIFY) ++ms[cur].unknown_count;
    else ms[cur].unknown_count = 0u;
    if (status != M_OPT) ms[cur].watch_n = 0u;
    ms[cur].status = status;
    stage = S_M_ROW_UI;
}
static void start_detect(uint32_t purpose) {
    crc_init();
    det_purpose = purpose; det_pos = 0u; det_crc = 0xFFFFFFFFu;
    if (purpose == DET_STOCK_EXPECT) stock_samp_ok = 0u;
    else det_samp_ok = 0u;
    det_src_base = (purpose == DET_STOCK_EXPECT) ? M()->nor_va : ms[cur].dst;
    stage = S_DET_COPY;
}
static void start_patch(uint32_t purpose) {
    patch_idx = 0u; patch_purpose = purpose;
    stage = S_A_PATCH;
}
static void start_restore(uint32_t status_after) {
    restore_status = status_after;
    stage = S_R_COPY;
}
static void start_clean(uint32_t purpose) {
    clean_pos = 0u; clean_purpose = purpose;
    stage = S_CLEAN;
}
static void start_watch_setup(void) {
    ms[cur].watch_n = 0u; w_k = 1u;
    stage = S_W_DRAM;
}
static void start_file(void) {
    crc_init();
    file_samp_ok = 0u;
    f_variant = variant_of(cur);
    f_total = file_total(); f_pos = 0u; f_err = 0u; f_crc = 0xFFFFFFFFu; f_expect_crc = 0u;
    stage = S_F_PATH;
}
static uint32_t whole_staged(void) { return stage_bytes >= f_total; }
static uint32_t piece_len(void) { return min_u32(min_u32(PIECE_BYTES, stage_bytes), f_total - f_pos); }
static uint64_t piece_addr(void) { return stage_addr + (whole_staged() ? f_pos : 0u); }

static void after_initial_detect(void) {
    const ZfAfmModel *m = M();
    dram_crc = det_crc;
    if (is_qdata()) {
        if (det_purpose == DET_INITIAL) {
            initial_dram_crc = det_crc;
            if (want_opt && !stopping && ms[cur].applied_crc && det_crc == ms[cur].applied_crc &&
                ms[cur].applied_variant == variant_of(cur)) { start_watch_setup(); return; }
            start_detect(DET_STOCK_EXPECT);
            return;
        }
        stock_expected_crc = det_crc;
        dram_crc = initial_dram_crc;   /* downstream compares against live DRAM CRC */
        if (!want_opt || stopping) {
            if (is_stock_crc(initial_dram_crc)) finish_model(M_STOCK);
            else start_restore(M_STOCK);
            return;
        }
        start_file();
        return;
    }
    if (!want_opt || stopping) {
        if (dram_crc == m->stock_crc) { ms[cur].applied_crc = 0u; finish_model(M_STOCK); }
        else start_restore(M_STOCK);
        return;
    }
    if (ms[cur].applied_crc && dram_crc == ms[cur].applied_crc && ms[cur].applied_variant == variant_of(cur)) {
        start_watch_setup();
        return;
    }
    start_file();
}
static void decide_apply(void) {
    if (f_err) {
        /* Never leave bytes this module wrote earlier behind a "(stock)" label. */
        if (ms[cur].applied_crc && dram_crc == ms[cur].applied_crc && !is_stock_crc(dram_crc)) start_restore(f_err);
        else finish_model(f_err);
        return;
    }
    if (is_validate_only()) { finish_model(M_STAGED); return; }
    if (stopping || !want_opt) { finish_model(is_stock_crc(dram_crc) ? M_STOCK : ms[cur].status); return; }
    if (dram_crc == f_expect_crc) {
        ms[cur].applied_crc = f_expect_crc; ms[cur].applied_variant = f_variant;
        start_watch_setup();
        return;
    }
    if (is_qdata() && det_samp_ok && file_samp_ok && samp_eq(det_samp, file_samp)) {
        /* DRAM holds our optimized bytes + runtime job-init patches (#393 HW):
         * re-baseline the applied CRC to the mutated form. */
        ms[cur].applied_crc = dram_crc; ms[cur].applied_variant = f_variant;
        start_watch_setup();
        return;
    }
    if (is_stock_crc(dram_crc) ||
        (is_qdata() && det_samp_ok && stock_samp_ok && samp_eq(det_samp, stock_samp)) ||
        (ms[cur].applied_crc && dram_crc == ms[cur].applied_crc)) {
        if (whole_staged()) { stage = S_A_COPY; }
        else { f_pos = 0u; stage = S_A_OPEN; }
        return;
    }
    finish_model(M_UNKNOWN);
}
static void after_verify(void) {
    if (det_purpose == DET_VERIFY_APPLY) {
        if (det_crc == f_expect_crc) {
            ms[cur].applied_crc = f_expect_crc; ms[cur].applied_variant = f_variant;
            start_watch_setup();
        } else if (is_qdata() && det_samp_ok && file_samp_ok && samp_eq(det_samp, file_samp)) {
            /* runtime job-init mutated tile fields after our write (#393 HW) */
            ms[cur].applied_crc = det_crc; ms[cur].applied_variant = f_variant;
            start_watch_setup();
        } else {
            start_restore(M_VERIFY);
        }
        return;
    }
    if (is_stock_crc(det_crc)) { ms[cur].applied_crc = 0u; finish_model(restore_status); }
    else finish_model(M_RESTORE_FAIL);
}
/* Bytes of the Z8M1/QDATA file already in mbuf: header checks + CRC. */
static void consume_file_bytes(uint32_t file_off, uint32_t n) {
    const ZfAfmModel *m = M();
    uint32_t skip = 0u;
    if (file_off == 0u) {
        if (is_pcnn() || is_refiner()) {
            const uint8_t *h = mbuf;
            uint32_t hcrc = crc_update(0xFFFFFFFFu, h, 0x3Cu) ^ 0xFFFFFFFFu;
            if (n < ZF_AFM_Z8M1_HEADER || h[0] != 'Z' || h[1] != '8' || h[2] != 'M' || h[3] != '1' ||
                rd32(h + 4) != 1u || rd32(h + 8) != m->z8m1_slot ||
                rd32(h + 0x10) != eff_plen(m, f_variant) || rd32(h + 0x1C) != m->hoff ||
                rd32(h + 0x18) != m->submagic ||
                rd32(h + 0x20) != m->z8m1_model[f_variant] ||
                rd32(h + 0x3C) != hcrc) {
                f_err = M_BADFILE;
                return;
            }
            f_expect_crc = rd32(h + 0x14);
            skip = ZF_AFM_Z8M1_HEADER;
        } else if (is_arm64()) {
            if (n < 16u || rd32(mbuf) != m->submagic || rd32(mbuf + 4) != m->z8m1_model[0] ||
                rd32(mbuf + 0xC) != eff_plen(m, f_variant)) {
                f_err = M_BADFILE;
                return;
            }
        } else if (n < 0x40u || (crc_update(0xFFFFFFFFu, mbuf, 0x40u) ^ 0xFFFFFFFFu) != m->head_crc) {
            f_err = M_BADFILE;
            return;
        }
    }
    samp_capture(file_samp, &file_samp_ok, file_off, mbuf, n);
    if (skip < n) f_crc = is_qdata() ? crc_update_qdata(f_crc, file_off + skip, mbuf + skip, n - skip, m)
                                     : crc_update(f_crc, mbuf + skip, n - skip);
}
static void file_complete(void) {
    uint32_t got = f_crc ^ 0xFFFFFFFFu;
    if (!f_err) {
        if (is_pcnn() || is_refiner()) { if (got != f_expect_crc) f_err = M_BADFILE; }
        else f_expect_crc = got;
    }
}

/* ---------- reply handling ---------- */
static void on_reply(const FxServiceModule *api, const FxServiceReply *r) {
    const ZfAfmModel *m = M();
    FxResult res = (FxResult)r->result;
    switch (stage) {
    case S_OPEN_MACH:
        if (res == FX_OK && r->value[0]) { mach_handle = r->value[0]; stage = S_QUERY_MACH; }
        else { fatal = 1u; fatal_text = "core.machine unavailable"; stage = S_UI_QUERY; }
        break;
    case S_QUERY_MACH: {
        const uint32_t need = (1u << FX_MACHINE_CLEAN) | (1u << FX_MACHINE_INVALIDATE) |
                              (1u << FX_MACHINE_CLEAN_INVALIDATE);
        if (res != FX_OK || !(r->value[1] & (1u << FX_MACHINE_READ)) || (r->value[2] & need) != need) {
            fatal = 2u; fatal_text = "Cache ops unavailable"; stage = S_UI_QUERY; break;
        }
        if (r->bytes == sizeof(FxMachineInfo)) {
            FxMachineInfo info;
            for (uint32_t i = 0u; i < sizeof(info); ++i) ((uint8_t *)&info)[i] = r->data[i];
            if (info.data_line >= 16u && info.data_line <= 256u) data_line = info.data_line;
        }
        stage = S_OPEN_MEM;
        break;
    }
    case S_OPEN_MEM:
        if (res == FX_OK && r->value[0]) { mem_handle = r->value[0]; fn_idx = 0u; pre_half = 0u; stage = S_PRE_READ; }
        else { fatal = 3u; fatal_text = "core.memory unavailable"; stage = S_UI_QUERY; }
        break;
    case S_PRE_READ:
        /* 4-byte words: card_open/card_read are only 4-byte aligned. */
        if (res != FX_OK || (uint32_t)r->value[0] != rd32(zf_afm_fns[fn_idx].preimage + 4u * pre_half)) {
            fatal = 4u; fatal_text = "Firmware mismatch (need C3.01)"; stage = S_UI_QUERY; break;
        }
        if (++pre_half == 4u) { pre_half = 0u; if (++fn_idx == ZF_AFM_FN_COUNT) { fn_idx = 0u; stage = S_DECL_FN; } }
        break;
    case S_DECL_FN:
        if (res == FX_OK || res == FX_STATE) stage = S_OPEN_FN;
        else { fatal = 5u; fatal_text = "Native binding refused"; stage = S_UI_QUERY; }
        break;
    case S_OPEN_FN:
        if (res == FX_OK && r->value[0]) {
            fn_handle[fn_idx] = r->value[0];
            stage = (++fn_idx == ZF_AFM_FN_COUNT) ? S_ALLOC : S_DECL_FN;
        } else { fatal = 5u; fatal_text = "Native binding refused"; stage = S_UI_QUERY; }
        break;
    case S_ALLOC:
        if (res == FX_OK && r->value[0] && r->value[1]) {
            buf_handle = r->value[0]; buf_addr = r->value[1];
            misc_addr = buf_addr;
            scratch_addr = align_up(buf_addr + MISC_BYTES, ALIGN_BYTES);
            stage_addr = scratch_addr + SUB_BYTES;
            stage_bytes = (uint32_t)(buf_bytes - (stage_addr - buf_addr));
            stage_bytes &= ~(uint32_t)(ALIGN_BYTES - 1u);
            stage = S_UI_QUERY;
        } else if (stage_bytes != STAGE_SMALL) {
            stage_bytes = STAGE_SMALL;     /* retry smaller */
        } else { fatal = 6u; fatal_text = "No native RAM for staging"; stage = S_UI_QUERY; }
        break;
    case S_UI_QUERY:
        if (res == FX_OK && r->bytes == sizeof(FxUiInfo)) {
            FxUiInfo info;
            for (uint32_t i = 0u; i < sizeof(info); ++i) ((uint8_t *)&info)[i] = r->data[i];
            if (info.abi == 1u && info.bytes == sizeof(info)) ui_caps = info.capabilities;
        }
        ui_idx = 1u; stage = S_UI_BUILD;
        break;
    case S_UI_BUILD:
        if (++ui_idx > UI_CONTROL_COUNT) {
            if (fatal) stage = S_IDLE;
            else { zf_sel_begin_load(&sel, "zfaf"); stage = S_SEL_LOAD; }
        }
        break;

    case S_BASE_WORK:
        if (res == FX_OK) { work_base = r->value[0]; stage = S_BASE_CFG; }
        else { stage = S_M_BEGIN; }
        break;
    case S_BASE_CFG:
        if (res == FX_OK && r->value[0] >= ZF_AFM_DRAM_MIN && r->value[0] < ZF_AFM_DRAM_MAX && !(r->value[0] & 3u)) {
            work_cfg = r->value[0]; stage = S_BASE_OFF;
        } else { stage = S_M_BEGIN; }
        break;
    case S_BASE_OFF:
        if (res == FX_OK) { work_base += (uint32_t)r->value[0]; work_ok = 1u; }
        stage = S_M_BEGIN;
        break;
    case S_BASE_Q:
        if (res == FX_OK) { qdata_base = r->value[0]; qdata_ok = 1u; }
        stage = S_M_BEGIN;
        break;
    case S_M_LOADED:
        if (res != FX_OK) finish_model(M_ADDR);
        else if ((uint32_t)r->value[0] != 1u) finish_model(M_NOTLOADED);
        else stage = S_M_STATUS_UI;
        break;
    case S_M_STATUS_UI:
        start_detect(DET_INITIAL);
        break;

    case S_DET_COPY:
        if (res != FX_OK) { finish_model(M_ADDR); break; }
        stage = S_DET_TOMOD;
        break;
    case S_DET_TOMOD: {
        uint32_t n = min_u32(SUB_BYTES, m->plen - det_pos);
        if (res != FX_OK) { finish_model(M_ADDR); break; }
        if (det_purpose == DET_STOCK_EXPECT) {
            det_crc = crc_update_qdata(det_crc, det_pos, mbuf, n, m);
            samp_capture(stock_samp, &stock_samp_ok, det_pos, mbuf, n);
        } else {
            det_crc = crc_update(det_crc, mbuf, n);
            samp_capture(det_samp, &det_samp_ok, det_pos, mbuf, n);
        }
        det_pos += n;
        if (det_pos < m->plen) { stage = S_DET_COPY; break; }
        det_crc ^= 0xFFFFFFFFu;
        if (det_purpose == DET_INITIAL || det_purpose == DET_STOCK_EXPECT) after_initial_detect();
        else after_verify();
        break;
    }

    case S_F_PATH:
        if (res == FX_OK) stage = S_F_OPEN;
        else { f_err = M_IOERR; decide_apply(); }
        break;
    case S_F_OPEN:
        fd = (int32_t)(uint32_t)r->value[0];
        if (res != FX_OK) { f_err = M_IOERR; decide_apply(); }
        else if (fd < 0) { f_err = ((uint32_t)fd == CARD_NOT_FOUND) ? M_NOFILE : M_IOERR; decide_apply(); }
        else { fd_open = 1u; stage = S_F_CI; }
        break;
    case S_F_CI:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_F_CLOSE; } else stage = S_F_ZERO;
        break;
    case S_F_ZERO:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_F_CLOSE; } else stage = S_F_READ;
        break;
    case S_F_READ:
        if (res != FX_OK || (uint32_t)r->value[0] != 0u) { f_err = M_IOERR; stage = S_F_CLOSE; }
        else stage = S_F_DONE;
        break;
    case S_F_DONE:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_F_CLOSE; }
        else if ((uint32_t)r->value[0] != f_piece) { f_err = M_BADFILE; stage = S_F_CLOSE; }
        else stage = S_F_INV;
        break;
    case S_F_INV:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_F_CLOSE; }
        else { f_sub = 0u; stage = S_F_TOMOD; }
        break;
    case S_F_TOMOD: {
        uint32_t n = min_u32(SUB_BYTES, f_piece - f_sub);
        if (res != FX_OK) { f_err = M_IOERR; stage = S_F_CLOSE; break; }
        consume_file_bytes(f_pos + f_sub, n);
        if (f_err) { stage = S_F_CLOSE; break; }
        f_sub += n;
        if (f_sub < f_piece) break;           /* next sub-window */
        f_pos += f_piece;
        stage = (f_pos < f_total) ? S_F_CI : S_F_EOF_ZERO;
        break;
    }
    case S_F_EOF_ZERO:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_F_CLOSE; } else stage = S_F_EOF_READ;
        break;
    case S_F_EOF_READ:
        if (res != FX_OK || (uint32_t)r->value[0] != 0u) { f_err = M_IOERR; stage = S_F_CLOSE; }
        else stage = S_F_EOF_DONE;
        break;
    case S_F_EOF_DONE:
        if (res != FX_OK) f_err = M_IOERR;
        else if ((uint32_t)r->value[0] != 0u) f_err = M_BADFILE;   /* file longer than expected */
        else file_complete();
        stage = S_F_CLOSE;
        break;
    case S_F_CLOSE:
        fd_open = 0u;
        if (res != FX_OK || (uint32_t)r->value[0] != 0u) { if (!f_err) f_err = M_IOERR; }
        decide_apply();
        break;

    case S_A_COPY:
        if (res != FX_OK) { start_restore(M_IOERR); break; }
        if (is_qdata()) start_patch(DET_VERIFY_APPLY);
        else start_clean(DET_VERIFY_APPLY);
        break;
    case S_A_OPEN:
        fd = (int32_t)(uint32_t)r->value[0];
        if (res != FX_OK || fd < 0) { finish_model(M_IOERR); break; }   /* nothing written yet */
        fd_open = 1u; stage = S_A_CI;
        break;
    case S_A_CI:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_A_CLOSE; } else stage = S_A_ZERO;
        break;
    case S_A_ZERO:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_A_CLOSE; } else stage = S_A_READ;
        break;
    case S_A_READ:
        if (res != FX_OK || (uint32_t)r->value[0] != 0u) { f_err = M_IOERR; stage = S_A_CLOSE; }
        else stage = S_A_DONE;
        break;
    case S_A_DONE:
        if (res != FX_OK || (uint32_t)r->value[0] != f_piece) { f_err = M_IOERR; stage = S_A_CLOSE; }
        else stage = S_A_INV;
        break;
    case S_A_INV:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_A_CLOSE; } else stage = S_A_COPY_CHUNK;
        break;
    case S_A_COPY_CHUNK:
        if (res != FX_OK) { f_err = M_IOERR; stage = S_A_CLOSE; break; }
        f_pos += f_piece;
        stage = (f_pos < f_total) ? S_A_CI : S_A_CLOSE;
        break;
    case S_A_CLOSE:
        fd_open = 0u;
        /* Partial writes are possible here: verify decides, restore on mismatch. */
        if (is_qdata()) start_patch(DET_VERIFY_APPLY);
        else start_clean(DET_VERIFY_APPLY);
        break;

    case S_CLEAN:
        if (res != FX_OK) { finish_model(clean_purpose == DET_VERIFY_RESTORE ? M_RESTORE_FAIL : M_IOERR); break; }
        clean_pos += min_u32(CLEAN_MAX, m->plen - clean_pos);
        if (clean_pos < m->plen) break;
        start_detect(clean_purpose);
        break;
    case S_R_COPY:
        if (res != FX_OK) { finish_model(M_RESTORE_FAIL); break; }
        if (is_qdata()) start_patch(DET_VERIFY_RESTORE);
        else start_clean(DET_VERIFY_RESTORE);
        break;
    case S_A_PATCH:
        if (res != FX_OK) {
            if (patch_purpose == DET_VERIFY_RESTORE) finish_model(M_RESTORE_FAIL);
            else start_restore(M_IOERR);
            break;
        }
        if (++patch_idx < M()->seg_count) break;   /* next submit patches next segment */
        start_clean(patch_purpose);
        break;

    case S_W_DRAM:
        if (res != FX_OK) { finish_model(M_OPT); break; }
        w_dram = r->value[0]; stage = S_W_NOR;
        break;
    case S_W_NOR: {
        uint32_t off = (uint32_t)(((uint64_t)m->plen * w_k / 32u) & ~(uint64_t)7u);
        if (res == FX_OK && r->value[0] != w_dram && ms[cur].watch_n < WATCH_MAX) {
            ms[cur].watch_off[ms[cur].watch_n] = off;
            ms[cur].watch_val[ms[cur].watch_n] = w_dram;
            ++ms[cur].watch_n;
        }
        if (ms[cur].watch_n >= WATCH_MAX || ++w_k >= 32u) finish_model(M_OPT);
        else stage = S_W_DRAM;
        break;
    }

    case S_M_ROW_UI:
        pass_mask &= ~(1u << cur);
        stage = S_PASS_NEXT;
        break;
    case S_STATUS_UI:
        stage = stopping ? S_DISABLED : S_IDLE;
        break;

    case S_IDLE:
        if (res == FX_OK && r->bytes == sizeof(FxUiEvent)) {
            FxUiEvent ev;
            for (uint32_t i = 0u; i < sizeof(ev); ++i) ((uint8_t *)&ev)[i] = r->data[i];
            if (fatal) break;
            if (ev.event == FX_INPUT_CHANGE && ev.control == UI_MODELS && ev.value < 2u) {
                want_opt = ev.value;
                sel_begin_save((1u << ZF_AFM_MODEL_COUNT) - 1u);
            } else if (ev.event == FX_INPUT_CHANGE && ev.control == UI_BIRD && ev.value < BIRD_VARIANT_COUNT) {
                bird_variant = ev.value;
                sel_begin_save(want_opt ? (1u << BIRD_INDEX) : 0u);
            } else if (ev.event == FX_INPUT_CHANGE && ev.control == UI_FACE && ev.value < 2u) {
                face_variant = ev.value;
                sel_begin_save(want_opt ? (1u << FACE_INDEX) : 0u);
            } else if (ev.event == FX_INPUT_CHANGE && ev.control == UI_AUTO && ev.value < AUTO_VARIANT_COUNT) {
                auto_variant = ev.value;
                sel_begin_save(want_opt ? ((1u << 5) | (1u << 6)) : 0u);
            } else if (ev.event == FX_INPUT_ACTIVATE && (ev.control == UI_STATUS || ev.control >= UI_ROW0)) {
                start_pass((1u << ZF_AFM_MODEL_COUNT) - 1u);
            }
        } else if (!fatal && api->time_ms >= watch_due) {
            watch_due = api->time_ms + WATCH_PERIOD_MS;
            watch_cursor = 0u; watch_word = 0u;
            stage = S_WATCH;
        }
        break;
    case S_WATCH: {
        ModelState *s = &ms[watch_cursor];
        if (res == FX_OK && r->value[0] != s->watch_val[watch_word]) {
            pass_mask |= 1u << watch_cursor;        /* reverted or rewritten: reprocess */
            s->watch_n = 0u;
        } else {
            ++watch_word;
        }
        break;
    }
    default:
        break;
    }
}

/* Advance logic-only stages; returns 1 when `stage` needs an exchange. */
static int resolve(void) {
    for (uint32_t guard = 0u; guard < 64u; ++guard) {
        if (stage == S_PASS_NEXT) {
            if (stopping && !stop_planned) {
                stop_planned = 1u;
                want_opt = 0u;
                pass_mask = 0u; pass_cursor = 0u;
                for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i)
                    if (ms[i].applied_crc || ms[i].status == M_VERIFY) pass_mask |= 1u << i;
            }
            while (pass_cursor < ZF_AFM_MODEL_COUNT && !(pass_mask & (1u << pass_cursor))) ++pass_cursor;
            if (pass_cursor >= ZF_AFM_MODEL_COUNT) {
                pass_mask = 0u; pass_active = 0u;
                stage = S_STATUS_UI;
                return 1;
            }
            cur = pass_cursor++;
            stage = S_M_BEGIN;
            continue;
        }
        if (stage == S_M_BEGIN) {
            const ZfAfmModel *m = M();
            uint64_t base;
            if (is_pcnn() && !work_ok) {
                if (!work_tried) { work_tried = 1u; work_cfg = 0u; work_base = 0u; stage = S_BASE_WORK; return 1; }
                finish_model(M_ADDR);
                return 1;
            }
            if (is_validate_only()) {
                if (!want_opt || stopping) { finish_model(M_STOCK); return 1; }
                start_file();
                return 1;
            }
            if (!is_pcnn() && !qdata_ok) {
                if (!qdata_tried) { qdata_tried = 1u; qdata_base = 0u; stage = S_BASE_Q; return 1; }
                finish_model(M_ADDR);
                return 1;
            }
            base = is_pcnn() ? work_base : qdata_base;
            if (!base) { finish_model(M_NOTLOADED); return 1; }
            ms[cur].dst = base + m->dst_off + m->hoff;
            if (ms[cur].dst < ZF_AFM_DRAM_MIN || ms[cur].dst + m->plen > ZF_AFM_DRAM_MAX || (ms[cur].dst & 7u)) {
                finish_model(M_ADDR);
                return 1;
            }
            stage = is_pcnn() ? S_M_LOADED : S_M_STATUS_UI;
            return 1;
        }
        if (stage == S_IDLE && pass_mask && !pass_active) { start_pass(0u); continue; }
        if (stage == S_WATCH) {
            while (watch_cursor < ZF_AFM_MODEL_COUNT) {
                ModelState *s = &ms[watch_cursor];
                if (s->status == M_OPT && watch_word < s->watch_n) return 1;
                if (s->status == M_NOTLOADED || ((s->status == M_UNKNOWN || s->status == M_VERIFY) && s->unknown_count < UNKNOWN_RETRIES))
                    pass_mask |= 1u << watch_cursor;
                ++watch_cursor; watch_word = 0u;
            }
            stage = S_IDLE;
            if (pass_mask) { start_pass(0u); continue; }
            return 1;
        }
        return 1;
    }
    return 1;
}

static void submit(const FxServiceModule *api) {
    const ZfAfmModel *m = M();
    switch (stage) {
    case S_OPEN_MACH:  (void)fx_sdk_open(&client, api, "core.machine", 1u); break;
    case S_QUERY_MACH: (void)fx_sdk_platform(&client, api, FX_BIND_CALL, mach_handle, FX_MACHINE_QUERY, 0u, 0, 0u); break;
    case S_OPEN_MEM:   (void)fx_sdk_open(&client, api, "core.memory", 1u); break;
    case S_PRE_READ:   (void)mach_op(api, FX_MACHINE_READ, zf_afm_fns[fn_idx].address + 4u * pre_half, 4u); break;
    case S_DECL_FN: {
        FxBindingInfo b = { .kind = FX_BIND_FUNCTION, .abi = FX_CALL_U64_8, .version = 1u,
                            .flags = FX_BIND_ESCAPE, .capabilities = FX_SDK_NATIVE, .bytes = 0u,
                            .address = zf_afm_fns[fn_idx].address };
        copy_str(b.name, sizeof(b.name), zf_afm_fns[fn_idx].name);
        for (uint32_t i = 0u; i < 16u; ++i) b.original[i] = zf_afm_fns[fn_idx].preimage[i];
        (void)fx_sdk_declare(&client, api, &b);
        break;
    }
    case S_OPEN_FN: (void)fx_sdk_open(&client, api, zf_afm_fns[fn_idx].name, 1u); break;
    case S_ALLOC:
        if (!stage_bytes) stage_bytes = STAGE_WHOLE;
        buf_bytes = MISC_BYTES + ALIGN_BYTES + SUB_BYTES + stage_bytes;
        (void)fx_sdk_memory_allocate(&client, api, mem_handle, (uint32_t)buf_bytes, 1u);
        break;
    case S_UI_QUERY: (void)fx_sdk_ui_query(&client, api, 0u); break;
    case S_UI_BUILD: (void)submit_ui(api, ui_idx); break;

    case S_BASE_WORK: (void)mach_op(api, FX_MACHINE_READ, ZF_AFM_WORK_BASE_PTR, 8u); break;
    case S_BASE_CFG:  (void)mach_op(api, FX_MACHINE_READ, ZF_AFM_WORK_CFG_PTR, 8u); break;
    case S_BASE_OFF:  (void)mach_op(api, FX_MACHINE_READ, work_cfg + ZF_AFM_WORK_CFG_OFF, 4u); break;
    case S_BASE_Q:    (void)mach_op(api, FX_MACHINE_READ, ZF_AFM_QDATA_BASE_PTR, 8u); break;
    case S_M_LOADED:  (void)mach_op(api, FX_MACHINE_READ, m->loaded_va, 4u); break;
    case S_M_STATUS_UI: (void)submit_ui(api, UI_STATUS); break;

    case S_DET_COPY:
        (void)native_call(api, ZF_AFM_FN_MEMCPY, scratch_addr, det_src_base + det_pos,
                          min_u32(SUB_BYTES, m->plen - det_pos), 0u);
        break;
    case S_DET_TOMOD: (void)to_module(api, scratch_addr, min_u32(SUB_BYTES, m->plen - det_pos)); break;

    case S_F_PATH: {
        uint32_t pos = append_str((char *)mbuf, 0u, 64u, "A:\\FENESTRA\\");
        pos = append_str((char *)mbuf, pos, 64u, m->file[f_variant]);
        for (uint32_t i = pos; i < 64u; ++i) mbuf[i] = 0u;
        (void)fx_sdk_memory_module(&client, api, mem_handle, buf_handle, 0u, mbuf, 64u, 0u);
        break;
    }
    case S_F_OPEN:
    case S_A_OPEN:
        (void)native_call(api, ZF_AFM_FN_OPEN, misc_addr, 0u, 0u, 0u);
        break;
    case S_F_CI:
    case S_A_CI:
        f_piece = piece_len();
        (void)mach_op(api, FX_MACHINE_CLEAN_INVALIDATE, piece_addr(), (uint32_t)align_up(f_piece, data_line));
        break;
    case S_F_READ:
    case S_A_READ:
        (void)native_call(api, ZF_AFM_FN_READ, (uint64_t)(uint32_t)fd, piece_addr(), f_piece, misc_addr + MISC_DONE_OFF);
        break;
    case S_F_ZERO:
    case S_A_ZERO:
    case S_F_EOF_ZERO:
        (void)mach_op_value(api, FX_MACHINE_WRITE, misc_addr + MISC_DONE_OFF, 4u, 0u);
        break;
    case S_F_DONE:
    case S_A_DONE:
    case S_F_EOF_DONE:
        (void)mach_op(api, FX_MACHINE_READ, misc_addr + MISC_DONE_OFF, 4u);
        break;
    case S_F_INV:
    case S_A_INV:
        (void)mach_op(api, FX_MACHINE_INVALIDATE, piece_addr(), (uint32_t)align_up(f_piece, data_line));
        break;
    case S_F_TOMOD: (void)to_module(api, piece_addr() + f_sub, min_u32(SUB_BYTES, f_piece - f_sub)); break;
    case S_F_EOF_READ:
        (void)native_call(api, ZF_AFM_FN_READ, (uint64_t)(uint32_t)fd, misc_addr + MISC_EOF_OFF, 1u, misc_addr + MISC_DONE_OFF);
        break;
    case S_F_CLOSE:
    case S_A_CLOSE:
        (void)native_call(api, ZF_AFM_FN_CLOSE, (uint64_t)(uint32_t)fd, 0u, 0u, 0u);
        break;

    case S_A_COPY:
        (void)native_call(api, ZF_AFM_FN_MEMCPY, ms[cur].dst, stage_addr + payload_skip(), m->plen, 0u);
        break;
    case S_A_COPY_CHUNK: {
        uint32_t skip = (f_pos < payload_skip()) ? payload_skip() - f_pos : 0u;
        uint32_t at = f_pos + skip - payload_skip();
        (void)native_call(api, ZF_AFM_FN_MEMCPY, ms[cur].dst + at, stage_addr + skip, f_piece - skip, 0u);
        break;
    }
    case S_CLEAN:
        (void)mach_op(api, FX_MACHINE_CLEAN, ms[cur].dst + clean_pos, min_u32(CLEAN_MAX, m->plen - clean_pos));
        break;
    case S_A_PATCH: {
        uint32_t sb = m->seg_bases[patch_idx];
        (void)mach_op_value(api, FX_MACHINE_WRITE, ms[cur].dst + sb + 0x38u, 4u, qpatch_word(m, sb));
        break;
    }
    case S_R_COPY:
        (void)native_call(api, ZF_AFM_FN_MEMCPY, ms[cur].dst, m->nor_va + m->hoff, m->plen, 0u);
        break;
    case S_W_DRAM:
        (void)mach_op(api, FX_MACHINE_READ, ms[cur].dst + (((uint64_t)m->plen * w_k / 32u) & ~(uint64_t)7u), 8u);
        break;
    case S_W_NOR:
        (void)mach_op(api, FX_MACHINE_READ, m->nor_va + m->hoff + (((uint64_t)m->plen * w_k / 32u) & ~(uint64_t)7u), 8u);
        break;

    case S_M_ROW_UI: (void)submit_ui(api, UI_ROW0 + cur); break;
    case S_STATUS_UI: (void)submit_ui(api, UI_STATUS); break;
    case S_SEL_LOAD:
    case S_SEL_SAVE: (void)zf_sel_submit(&sel, &client, api); break;
    case S_IDLE: (void)fx_sdk_events(&client, api); break;
    case S_WATCH: {
        ModelState *s = &ms[watch_cursor];
        (void)mach_op(api, FX_MACHINE_READ, s->dst + s->watch_off[watch_word], 8u);
        break;
    }
    default:
        break;
    }
}

int fenestra_module_entry(const FxModuleServices *base) {
    if (!base || base->bytes != sizeof(FxServiceModule)) return 1;
    const FxServiceModule *api = (const FxServiceModule *)base;
    if (api->service_abi != FX_SERVICE_ABI) return 2;
    const uint32_t req = FX_SDK_MENU | FX_SDK_BINDING | FX_SDK_NATIVE;
    if ((api->capabilities & req) != req) return 0;

    if (api->event == FX_EVENT_STOP && !stopping) {
        stopping = 1u;
        if (stage == S_SEL_LOAD || stage == S_SEL_SAVE) (void)zf_sel_abort(&sel);
        /* No native writes possible yet: nothing to restore. */
        if (!buf_handle) {
            if (!client.pending) stage = S_DISABLED;
        } else if (!client.pending && (stage == S_IDLE || stage == S_WATCH)) {
            start_pass(0u);
        }
    }

    if (client.pending) {
        FxServiceReply reply;
        FxResult taken = fx_sdk_take(&client, api, &reply);
        if (taken == FX_BUSY) return 0;
        if (taken != FX_OK) { stage = S_DISABLED; return 0; }
        if (reply.result == FX_BUSY) {
            /* keep stage: resubmit below */
        } else if (stage == S_SEL_LOAD || stage == S_SEL_SAVE) {
            if (!zf_sel_reply(&sel, &reply)) {   /* selection engine finished */
                if (stage == S_SEL_LOAD) {
                    sel_load_done();
                    stage = S_IDLE;
                    if (!stopping) start_pass((1u << ZF_AFM_MODEL_COUNT) - 1u);
                } else {
                    stage = S_IDLE;
                    if (!stopping && sel_pass_pending) {
                        uint32_t m = sel_pass_pending; sel_pass_pending = 0u;
                        start_pass(m);
                    }
                }
                if (stopping && stage == S_IDLE) start_pass(0u);
                if (stopping && !buf_handle) stage = S_DISABLED;
            }
        } else {
            on_reply(api, &reply);
            if (stopping && !buf_handle && stage < S_PASS_NEXT) stage = S_DISABLED;
            if (stopping && (stage == S_IDLE || stage == S_WATCH)) start_pass(0u);
        }
    }
    if (stage == S_DISABLED || client.pending) return 0;
    if (resolve()) submit(api);
    return 0;
}
