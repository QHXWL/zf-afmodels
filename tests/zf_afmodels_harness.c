/* Host simulation of zf-afmodels.wlm against the real Zf C3.01 image.
 * usage: harness <eg2110_030100.bi> <card-dir> <scenario>  (zf-afmodels tests)
 * The simulated camera: SPI-NOR = the EG bytes; the PCNN work area and the
 * NeuPro DSP area are populated exactly as the stock loaders do; card files
 * are read from <card-dir>; native read ACCUMULATES into *done (like the
 * stock card write) so the module's zeroing is exercised. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "module.c"

#define EG_BASE   UINT64_C(0x40160000)
#define WORK_VA   UINT64_C(0x0a00cec000)
#define WORK_SZ   UINT64_C(0x860000)
#define CFG_VA    UINT64_C(0x0a009e0000)
#define QD_VA     UINT64_C(0x0a02470000)
#define QD_SZ     UINT64_C(0x290000)
#define PTR_VA    UINT64_C(0x0a02800000)
#define PTR_SZ    UINT64_C(0x7c0000)
#define NBUF_VA   UINT64_C(0x0a30000010)   /* deliberately not page aligned */
#define SPAN_FILE UINT64_C(0x04782180)       /* 0x0A02813180 - 0x0A02808000 + 0x04777000 */

typedef struct { uint64_t va, bytes; uint8_t *p; int writable; } Region;
static Region reg[8];
static int nreg;
static uint8_t *eg;
static uint64_t eg_bytes;
static uint8_t *pristine_work, *pristine_qd;
static int lazy_patch;   /* qdata_lazy: seg patches not yet applied by firmware */
static uint8_t dirty_work[WORK_SZ / 64u], dirty_qd[QD_SZ / 64u];
static const char *card_dir;
static FILE *fds[8];
static uint64_t last_ci_addr, last_ci_bytes;
static uint32_t native_calls, writes_to_work;
static int fail_big_alloc;
static uint64_t nbuf_bytes;

static FxServiceExchange ex;
static FxServiceModule api;
static FxUiControl ui[32];
static FxUiEvent pending_ev;
static int has_ev;

static Region *add_region(uint64_t va, uint64_t bytes, uint8_t *p, int w) {
    reg[nreg] = (Region){ va, bytes, p, w };
    return &reg[nreg++];
}
static uint8_t *map_va(uint64_t va, uint64_t n, int write) {
    for (int i = 0; i < nreg; ++i) {
        if (va >= reg[i].va && n <= reg[i].bytes && va - reg[i].va <= reg[i].bytes - n) {
            if (write) assert(reg[i].writable);
            return reg[i].p + (va - reg[i].va);
        }
    }
    fprintf(stderr, "unmapped va %#llx n %#llx\n", (unsigned long long)va, (unsigned long long)n);
    abort();
}
static void put64(uint64_t va, uint64_t v) { memcpy(map_va(va, 8, 1), &v, 8); }
static void put32(uint64_t va, uint32_t v) { memcpy(map_va(va, 4, 1), &v, 4); }
static void mark(uint64_t va, uint64_t n, int set) {
    for (uint64_t a = va & ~UINT64_C(63); a < va + n; a += 64u) {
        if (a >= WORK_VA && a < WORK_VA + WORK_SZ) dirty_work[(a - WORK_VA) / 64u] = (uint8_t)set;
        if (a >= QD_VA && a < QD_VA + QD_SZ) dirty_qd[(a - QD_VA) / 64u] = (uint8_t)set;
    }
}

static uint8_t *load(const char *path, uint64_t *bytes) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc((size_t)n + 1u);
    assert(fread(p, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    if (bytes) *bytes = (uint64_t)n;
    return p;
}

/* Firmware-equivalent population of the DRAM copies. */
static void populate(void) {
    uint8_t *work = calloc(1, WORK_SZ), *qd = calloc(1, QD_SZ), *ptr = calloc(1, PTR_SZ), *cfg = calloc(1, 0x1000);
    add_region(EG_BASE, eg_bytes, eg, 0);            /* SPI-NOR XIP */
    add_region(WORK_VA, WORK_SZ, work, 1);
    add_region(QD_VA, QD_SZ, qd, 1);
    add_region(PTR_VA, PTR_SZ, ptr, 1);
    add_region(CFG_VA, 0x1000, cfg, 1);
    put64(ZF_AFM_WORK_BASE_PTR, UINT64_C(0x0a00200000));
    put64(ZF_AFM_WORK_CFG_PTR, CFG_VA);
    put32(CFG_VA + ZF_AFM_WORK_CFG_OFF, 0xaec000u);
    put64(ZF_AFM_QDATA_BASE_PTR, UINT64_C(0x0a01800000));
    /* Span table from the image: copy every slot like loader 0x40C9BB60. */
    uint64_t off = 0u;
    for (int i = 0; i < 10; ++i) {
        uint64_t s, e;
        memcpy(&s, eg + SPAN_FILE + 24u * (uint64_t)i, 8);       /* .data file offset of Span[i] */
        memcpy(&e, eg + SPAN_FILE + 24u * (uint64_t)i + 8u, 8);
        uint64_t size = (e - s + 31u) & ~UINT64_C(31);
        memcpy(work + off, eg + (s - EG_BASE), size);
        off += size;
    }
    assert(off == WORK_SZ);
    for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) {
        const ZfAfmModel *m = &zf_afm_models[i];
        if (m->kind == ZF_AFM_KIND_PCNN) put32(m->loaded_va, 1u);
        else if (m->kind == ZF_AFM_KIND_QDATA) {
            memcpy(map_va(UINT64_C(0x0a01800000) + m->dst_off, m->plen, 1), eg + (m->nor_va - EG_BASE), m->plen);
            /* simulate DSP loader patch: seg+0x38 = DSP-view self-address
             * (skipped in qdata_lazy: job init has not patched yet) */
            if (!lazy_patch) for (uint32_t s = 0u; s < m->seg_count; ++s) {
                uint64_t va = UINT64_C(0x0a01800000) + m->dst_off + m->seg_bases[s];
                uint32_t w = (uint32_t)va + 0x40000000u;
                memcpy(map_va(UINT64_C(0x0a01800000) + m->dst_off + m->seg_bases[s] + 0x38u, 4, 1), &w, 4);
            }
        }
        /* REFINER/ARM64 rows are validate-only: no firmware DRAM copy exists (#392). */
    }
    pristine_work = malloc(WORK_SZ); memcpy(pristine_work, work, WORK_SZ);
    pristine_qd = malloc(QD_SZ); memcpy(pristine_qd, qd, QD_SZ);
}

static int jobinit;   /* qdata_jobinit: the camera wrote its addresses before the module ran */
static uint32_t qdata_opens;
static void camera_words(uint8_t *ani) {
    static const uint32_t at[] = { 0x2fc7cu, 0x2fc80u, 0x3002cu, 0x319ecu };   /* seen on hardware */
    static const uint32_t val[] = { 0x6023d600u, 0x6017d600u, 0x6023d600u, 0x60613600u };
    for (uint32_t k = 0u; k < 4u; ++k) memcpy(ani + at[k], &val[k], 4);
}
static uint64_t model_dst(uint32_t i) {
    const ZfAfmModel *m = &zf_afm_models[i];
    uint64_t base = m->kind == ZF_AFM_KIND_PCNN ? UINT64_C(0x0a00cec000) : UINT64_C(0x0a01800000);
    return base + m->dst_off + m->hoff;
}
static uint8_t *card_payload(uint32_t i, uint32_t variant, uint64_t *n) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", card_dir, zf_afm_models[i].file[variant]);
    uint64_t bytes = 0u;
    uint8_t *p = load(path, &bytes);
    if (!p) return NULL;
    if (zf_afm_models[i].kind == ZF_AFM_KIND_PCNN || zf_afm_models[i].kind == ZF_AFM_KIND_REFINER) { memmove(p, p + 64, bytes - 64u); bytes -= 64u; }
    *n = bytes;
    return p;
}
/* expect[i]: 0 = stock bytes, 1 = card payload (variant from bird). Whole areas compared. */
static void expect_image(const int *opt, uint32_t bird, uint32_t autov) {
    uint8_t *ew = malloc(WORK_SZ), *eq = malloc(QD_SZ);
    memcpy(ew, pristine_work, WORK_SZ); memcpy(eq, pristine_qd, QD_SZ);
    for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) {
        if (!opt[i]) continue;
        uint64_t n = 0u;
        uint32_t var = i == BIRD_INDEX ? bird :
                       (zf_afm_models[i].kind == ZF_AFM_KIND_QDATA ? autov : 0u);
        uint8_t *p = card_payload(i, var, &n);
        if (zf_afm_models[i].kind >= ZF_AFM_KIND_REFINER) {
            /* validate-only rows: no firmware DRAM destination exists (#392) */
            assert(p && n == eff_plen(&zf_afm_models[i], var));
            free(p);
            continue;
        }
        assert(p && n == zf_afm_models[i].plen);
        uint64_t d = model_dst(i);
        if (d >= WORK_VA && d < WORK_VA + WORK_SZ) memcpy(ew + (d - WORK_VA), p, n);
        else {
            memcpy(eq + (d - QD_VA), p, n);
            if (zf_afm_models[i].kind == ZF_AFM_KIND_QDATA && !lazy_patch) {
                for (uint32_t s = 0u; s < zf_afm_models[i].seg_count; ++s) {
                    uint32_t w = (uint32_t)(d + zf_afm_models[i].seg_bases[s]) + 0x40000000u;
                    memcpy(eq + (d - QD_VA) + zf_afm_models[i].seg_bases[s] + 0x38u, &w, 4);
                }
            }
        }
        free(p);
    }
    if (jobinit) camera_words(eq + (model_dst(5) - QD_VA));   /* must have survived */
    if (memcmp(map_va(WORK_VA, WORK_SZ, 0), ew, WORK_SZ) != 0) {
        for (uint64_t k = 0; k < WORK_SZ; ++k) if (map_va(WORK_VA, WORK_SZ, 0)[k] != ew[k]) {
            fprintf(stderr, "work mismatch at +%#llx\n", (unsigned long long)k); break; }
        abort();
    }
    assert(memcmp(map_va(QD_VA, QD_SZ, 0), eq, QD_SZ) == 0);
    for (uint64_t k = 0; k < WORK_SZ / 64u; ++k) assert(!dirty_work[k]);   /* every write cleaned */
    for (uint64_t k = 0; k < QD_SZ / 64u; ++k) assert(!dirty_qd[k]);
    free(ew); free(eq);
}

static void reply_machine(const FxServiceRequest *q, FxServiceReply *r) {
    uint32_t sub = (uint32_t)q->arg[2];
    if (sub == FX_MACHINE_QUERY) {
        FxMachineInfo info = { .abi = 1u, .bytes = sizeof(info), .operations = 0xfeu, .max_range = 1u << 20,
                               .data_line = 64u, .instruction_line = 64u };
        memcpy(r->data, &info, sizeof(info)); r->bytes = sizeof(info);
        r->value[0] = 1u; r->value[1] = 6u; r->value[2] = 0xf8u; r->value[3] = 1u << 20;
        return;
    }
    FxMachineRequest mr; assert(q->bytes == sizeof(mr)); memcpy(&mr, q->data, sizeof(mr));
    if (sub == FX_MACHINE_READ) {
        assert((mr.address & (mr.bytes - 1u)) == 0u);
        uint64_t v = 0u; memcpy(&v, map_va(mr.address, mr.bytes, 0), mr.bytes); r->value[0] = v;
    } else if (sub == FX_MACHINE_WRITE) {
        /* module buffer (misc words) or firmware DRAM areas (QDATA seg patches, #393) */
        uint64_t a = mr.address;
        assert(a >= NBUF_VA && a < NBUF_VA + nbuf_bytes);   /* never poke live weights */
        memcpy(map_va(mr.address, mr.bytes, 1), &mr.value, mr.bytes);
    } else {
        assert(mr.bytes && mr.bytes <= (1u << 20));
        (void)map_va(mr.address, mr.bytes, 0);
        if (sub == FX_MACHINE_INVALIDATE) assert((mr.address & 63u) == 0u && ((mr.address + mr.bytes) & 63u) == 0u);
        if (sub == FX_MACHINE_CLEAN_INVALIDATE) { last_ci_addr = mr.address; last_ci_bytes = mr.bytes; }
        if (sub == FX_MACHINE_CLEAN || sub == FX_MACHINE_CLEAN_INVALIDATE) mark(mr.address, mr.bytes, 0);
    }
}

static void reply_memory(const FxServiceRequest *q, FxServiceReply *r) {
    uint32_t sub = (uint32_t)q->arg[2];
    if (sub == FX_MEMORY_ALLOCATE) {
        FxMemoryRequest mr; memcpy(&mr, q->data, sizeof(mr));
        if (fail_big_alloc && mr.bytes > 0x100000u) { r->result = FX_BUDGET; return; }
        assert(!nbuf_bytes);
        nbuf_bytes = mr.bytes;
        add_region(NBUF_VA, mr.bytes, calloc(1, mr.bytes), 1);
        r->value[0] = 77u; r->value[1] = NBUF_VA; r->value[2] = mr.bytes;
        return;
    }
    FxModuleMemoryRequest mm; assert(q->bytes == sizeof(mm)); memcpy(&mm, q->data, sizeof(mm));
    assert(mm.handle == 77u && mm.bytes && mm.offset + mm.bytes <= nbuf_bytes);
    assert(mm.module_address >= (uintptr_t)mbuf && mm.module_address + mm.bytes <= (uintptr_t)mbuf + sizeof(mbuf));
    if (sub == FX_MEMORY_TO_MODULE) memcpy((void *)(uintptr_t)mm.module_address, map_va(NBUF_VA + mm.offset, mm.bytes, 0), mm.bytes);
    else if (sub == FX_MEMORY_FROM_MODULE) memcpy(map_va(NBUF_VA + mm.offset, mm.bytes, 1), (void *)(uintptr_t)mm.module_address, mm.bytes);
    else abort();
    r->value[0] = mm.bytes;
}

static void reply_native(uint64_t handle, const FxServiceRequest *q, FxServiceReply *r) {
    uint64_t a[8]; assert(q->bytes == sizeof(a)); memcpy(a, q->data, sizeof(a));
    ++native_calls;
    if (handle == 100u) {                       /* memcpy(dst, src, n) */
        assert(a[2]);
        uint8_t *d = map_va(a[0], a[2], 1), *s = map_va(a[1], a[2], 0);
        memmove(d, s, a[2]);
        if ((a[0] >= WORK_VA && a[0] < WORK_VA + WORK_SZ) || (a[0] >= QD_VA && a[0] < QD_VA + QD_SZ)) {
            mark(a[0], a[2], 1); ++writes_to_work;
            for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) {
                const ZfAfmModel *q_ = &zf_afm_models[i];
                if (q_->kind != ZF_AFM_KIND_QDATA || a[0] < model_dst(i) || a[0] >= model_dst(i) + q_->plen)
                    continue;
                uint32_t hit = 0u;                         /* only the generated weight ranges */
                for (uint32_t g = 0u; g < q_->range_count; ++g)
                    hit |= a[0] == model_dst(i) + zf_afm_qranges[q_->range_first + g][0] &&
                           a[2] == zf_afm_qranges[q_->range_first + g][1];
                assert(hit);
            }
        }
        r->value[0] = a[0];
    } else if (handle == 101u) {                /* open(path, 0, 0) */
        const char *path = (const char *)map_va(a[0], 64, 0);
        assert(a[1] == 0u && !strncmp(path, "A:\\FENESTRA\\", 12));
        char host[512]; snprintf(host, sizeof(host), "%s/%s", card_dir, path + 12);
        FILE *f = fopen(host, "rb");
        if (strstr(path, "QDATA")) ++qdata_opens;
        if (!f) { r->value[0] = UINT64_C(0xffffffff80000010); return; }
        for (int i = 3; i < 8; ++i) if (!fds[i]) { fds[i] = f; r->value[0] = (uint64_t)i; return; }
        abort();
    } else if (handle == 102u) {                /* read(fd, buf, n, &done) */
        FILE *f = fds[(int32_t)a[0]]; assert(f && a[2]);
        if (a[2] >= 512u) assert(a[1] == last_ci_addr && last_ci_bytes >= a[2] && (a[1] & 63u) == 0u);
        size_t k = fread(map_va(a[1], a[2], 1), 1, a[2], f);
        uint32_t done; memcpy(&done, map_va(a[3], 4, 1), 4); done += (uint32_t)k; memcpy(map_va(a[3], 4, 1), &done, 4);
        r->value[0] = 0u;
    } else if (handle == 103u) {                /* close(fd) */
        int i = (int32_t)a[0]; assert(fds[i]); fclose(fds[i]); fds[i] = NULL; r->value[0] = 0u;
    } else abort();
}

static void step(uint32_t event) {
    api.event = event;
    api.time_ms += 1u;
    assert(fenestra_module_entry(&api.base) == 0);
    FxServiceRequest *q = &ex.request;
    if (!q->sequence || q->sequence == ex.reply.sequence) return;
    FxServiceReply r; memset(&r, 0, sizeof(r)); r.sequence = q->sequence; r.result = FX_OK;
    if (q->operation == FX_S_PLATFORM) {
        uint32_t op = (uint32_t)q->arg[0];
        if (op == FX_BIND_DECLARE) {
            FxBindingInfo b; memcpy(&b, q->data, sizeof(b));
            assert(!strncmp(b.name, "zf.afm.", 7) && b.kind == FX_BIND_FUNCTION && b.abi == FX_CALL_U64_8);
            assert(!memcmp(b.original, map_va(b.address, 16, 0), 16));
            r.value[0] = 1u;
        } else if (op == FX_BIND_OPEN) {
            const char *n = (const char *)q->data;
            if (!strcmp(n, "core.machine")) r.value[0] = 11u;
            else if (!strcmp(n, "core.memory")) r.value[0] = 12u;
            else if (!strcmp(n, "zf.afm.memcpy")) r.value[0] = 100u;
            else if (!strcmp(n, "zf.afm.card_open")) r.value[0] = 101u;
            else if (!strcmp(n, "zf.afm.card_read")) r.value[0] = 102u;
            else if (!strcmp(n, "zf.afm.card_close")) r.value[0] = 103u;
            else r.result = FX_CAPABILITY;
        } else if (op == FX_BIND_CALL && q->arg[1] == 11u) reply_machine(q, &r);
        else if (op == FX_BIND_CALL && q->arg[1] == 12u) reply_memory(q, &r);
        else if (op == FX_BIND_CALL && q->arg[1] >= 100u && q->arg[1] <= 103u) reply_native(q->arg[1], q, &r);
        else abort();
    } else if (q->operation == FX_S_UI) {
        uint32_t op = (uint32_t)q->arg[0];
        if (op == FX_UI_QUERY) {
            FxUiInfo info = { .abi = 1u, .bytes = sizeof(info), .capabilities = FX_UI_CAP_ROOT, .controls = 16u };
            memcpy(r.data, &info, sizeof(info)); r.bytes = sizeof(info);
        } else if (op == FX_UI_PUT) {
            FxUiControl c; memcpy(&c, q->data, sizeof(c));
            assert(c.id >= 1u && c.id <= UI_CONTROL_COUNT);
            assert(memchr(c.label, 0, sizeof(c.label)) && memchr(c.text, 0, sizeof(c.text)));
            ui[c.id] = c;
        } else if (op == FX_UI_POLL) {
            if (has_ev) { memcpy(r.data, &pending_ev, sizeof(pending_ev)); r.bytes = sizeof(pending_ev); has_ev = 0; }
            else r.result = FX_EMPTY;
        }
    }
    ex.reply = r;
}

static int idle(void) { return stage == S_IDLE && !pass_mask && !pass_active && !has_ev; }
static void run_idle(void) {
    int quiet = 0;   /* idle must hold across several exchanges: a served poll reply is consumed next step */
    for (int i = 0; i < 400000; ++i) { step(FX_EVENT_TICK); quiet = idle() ? quiet + 1 : 0; if (quiet > 8) return; }
    fprintf(stderr, "not idle: stage %u fatal %u pass_mask %#x active %u has_ev %d pending %llu stage_bytes %#x\n", stage, fatal, pass_mask, pass_active, has_ev, (unsigned long long)client.pending, stage_bytes); for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) fprintf(stderr, "  m%u status %u\n", i, ms[i].status); fprintf(stderr, "  status: %s\n", ui[UI_STATUS].text); abort();
}
static void run_ms(uint32_t ms_) { for (uint32_t i = 0; i < ms_; ++i) step(FX_EVENT_TICK); run_idle(); }
static void event(uint32_t control, uint32_t kind, uint32_t value) {
    pending_ev = (FxUiEvent){ .serial = 1u, .control = control, .event = kind, .value = value };
    has_ev = 1; run_idle();
}
static void expect_status(uint32_t i, uint32_t s) {
    if (ms[i].status != s) { fprintf(stderr, "model %u status %u want %u\n", i, ms[i].status, s); abort(); }
    assert(!strcmp(ui[UI_ROW0 + i].text, status_text(s)));
}

int main(int argc, char **argv) {
    assert(argc == 4);
    eg = load(argv[1], &eg_bytes); assert(eg);
    card_dir = argv[2];
    const char *sc = argv[3];
    memset(&api, 0, sizeof(api));
    api.base.abi = FX_ABI; api.base.bytes = sizeof(api);
    api.service_abi = FX_SERVICE_ABI;
    api.capabilities = FX_SDK_MENU | FX_SDK_BINDING | FX_SDK_NATIVE;
    api.exchange = &ex;
    int all[ZF_AFM_MODEL_COUNT] = {1, 1, 1, 1, 1, 1, 1}, none[ZF_AFM_MODEL_COUNT] = {0};

    if (!strcmp(sc, "qdata_lazy")) lazy_patch = 1;
    if (!strcmp(sc, "mismatch")) eg[0x4123d580u - EG_BASE + 4u] ^= 0xffu;   /* wrong firmware */
    if (!strcmp(sc, "small")) fail_big_alloc = 1;
    populate();
    if (!strcmp(sc, "qdata_jobinit")) { jobinit = 1; camera_words(map_va(model_dst(5), 0x32000u, 1)); }
    if (!strcmp(sc, "unknown")) map_va(model_dst(1) + 0x1000u, 1, 1)[0] ^= 0x5a;
    if (!strcmp(sc, "notloaded")) put32(zf_afm_models[BIRD_INDEX].loaded_va, 0u);
    if (!strcmp(sc, "unknown")) memcpy(pristine_work, map_va(WORK_VA, WORK_SZ, 0), WORK_SZ);

    if (!strncmp(sc, "stop_at:", 8)) {
        uint32_t at = (uint32_t)strtoul(sc + 8, NULL, 10);
        for (uint32_t i = 0u; i < at; ++i) step(FX_EVENT_TICK);
        uint32_t before = writes_to_work;
        int copying = client.pending && stage == S_COPY;   /* a live copy already issued may land */
        step(FX_EVENT_STOP);
        int n = 0;
        while (stage != S_DISABLED && n < 64) { step(FX_EVENT_TICK); ++n; }
        assert(stage == S_DISABLED);
        assert(writes_to_work - before <= (copying ? 1u : 0u));
        for (int i = 3; i < 8; ++i) assert(!fds[i]);
        printf("PASS %s\n", sc); return 0;
    }
    run_idle();

    if (!strcmp(sc, "mismatch")) {
        assert(fatal == 4u && native_calls == 0u && writes_to_work == 0u);
        expect_image(none, 0u, 0u);
        assert(!strcmp(ui[UI_STATUS].text, "Firmware mismatch (need C3.01)"));
        puts("PASS mismatch"); return 0;
    }
    if (!strcmp(sc, "qdata_mutated")) {
        /* simulate runtime job-init mutation inside the ANI tile band, at a
         * watchdog-sampled offset (plen*6/32), after the initial apply */
        const ZfAfmModel *a = &zf_afm_models[5];
        uint64_t off = ((uint64_t)a->plen * 6u / 32u) & ~(uint64_t)7u;
        uint8_t *p = map_va(model_dst(5) + off, 1, 1); *p ^= 0xFFu;
        run_ms(6000u);
        expect_status(5, M_OPT);
        /* sample outside the band still equals the optimized payload */
        uint64_t n = 0u; uint8_t *pay = card_payload(5, 0u, &n);
        assert(pay && !memcmp(map_va(model_dst(5) + 0xE0000u, 64, 0), pay + 0xE0000u, 64));
        free(pay);
        puts("PASS qdata_mutated"); return 0;
    }
    if (!strcmp(sc, "qdata_jobinit")) {
        expect_status(5, M_OPT); expect_status(6, M_OPT);
        expect_image(all, 0u, 0u);                 /* weights new, camera words untouched */
        uint32_t opens = qdata_opens, writes = writes_to_work;
        uint8_t *word = map_va(model_dst(5) + 0x2fc7cu, 4, 1);
        word[0] ^= 0x5au;                          /* the camera moves a buffer while shooting */
        event(UI_STATUS, FX_INPUT_ACTIVATE, 0u);
        run_idle();
        run_ms(6000u);                             /* no card read, no rewrite, still Optimized */
        assert(qdata_opens == opens && writes_to_work == writes);
        expect_status(5, M_OPT);
        word[0] ^= 0x5au;
        expect_image(all, 0u, 0u);
        event(UI_MODELS, FX_INPUT_CHANGE, 0u);
        run_idle();
        expect_image(none, 0u, 0u);                /* stock restore keeps them too */
        expect_status(5, M_STOCK); expect_status(6, M_STOCK);
        puts("PASS qdata_jobinit"); return 0;
    }
    if (!strcmp(sc, "qdata_lazy")) {
        for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) {
            if (i < 7u) expect_status(i, M_OPT);
            else expect_status(i, M_STAGED);
        }
        expect_image(all, 0u, 0u);
        puts("PASS qdata_lazy"); return 0;
    }
    if (!strcmp(sc, "small")) {          /* no staging buffer: nothing is written */
        assert(fatal == 6u && writes_to_work == 0u);
        expect_image(none, 0u, 0u);
        puts("PASS small"); return 0;
    }
    if (!strcmp(sc, "apply")) {
        assert(stage_bytes >= STAGE_WHOLE);
        for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) {
            if (i < 7u) { expect_status(i, M_OPT); assert(ms[i].watch_n == WATCH_MAX); }
            else expect_status(i, M_STAGED);
        }
        expect_image(all, 0u, 0u);
        assert(!strcmp(ui[UI_STATUS].text, "Optimized 7/11, 4 staged inactive"));
        printf("PASS %s (%u native calls)\n", sc, native_calls); return 0;
    }
    if (!strcmp(sc, "bird_v2")) {
        expect_image(all, 0u, 0u);
        event(UI_BIRD, FX_INPUT_CHANGE, 2u);
        expect_status(BIRD_INDEX, M_OPT); expect_image(all, 2u, 0u);
        event(UI_BIRD, FX_INPUT_CHANGE, 0u);
        expect_image(all, 0u, 0u);
        puts("PASS bird_v2"); return 0;
    }
    if (!strcmp(sc, "auto_v1")) {
        expect_image(all, 0u, 0u);
        event(UI_AUTO, FX_INPUT_CHANGE, 1u);      /* v1 */
        expect_status(5, M_OPT); expect_status(6, M_OPT);
        expect_image(all, 0u, 1u);
        event(UI_AUTO, FX_INPUT_CHANGE, 0u);      /* v2 */
        expect_image(all, 0u, 0u);
        puts("PASS auto_v1"); return 0;
    }
    if (!strcmp(sc, "badslot")) {
        expect_status(1, M_BADFILE);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 0, 1, 1, 1, 1, 1};
        expect_image(exp, 0u, 0u);
        puts("PASS badslot"); return 0;
    }
    if (!strcmp(sc, "stock_toggle")) {
        event(UI_MODELS, FX_INPUT_CHANGE, 0u);
        for (uint32_t i = 0u; i < ZF_AFM_MODEL_COUNT; ++i) expect_status(i, M_STOCK);
        expect_image(none, 0u, 0u);
        event(UI_MODELS, FX_INPUT_CHANGE, 1u);
        expect_image(all, 0u, 0u);
        puts("PASS stock_toggle"); return 0;
    }
    if (!strcmp(sc, "watchdog")) {
        /* Firmware reloads 744 and the vehicle QDATA from NOR (resume path). */
        const ZfAfmModel *b = &zf_afm_models[BIRD_INDEX], *v = &zf_afm_models[6];
        memcpy(map_va(model_dst(BIRD_INDEX), b->plen, 1), eg + (b->nor_va + b->hoff - EG_BASE), b->plen);
        memcpy(map_va(model_dst(6), v->plen, 1), eg + (v->nor_va - EG_BASE), v->plen);
        /* firmware DSP loader patches seg+0x38 words on recopy (simulate) */
        for (uint32_t s = 0u; s < v->seg_count; ++s) {
            uint64_t va = model_dst(6) + v->seg_bases[s];
            uint32_t w = (uint32_t)va + 0x40000000u;
            memcpy(map_va(va + 0x38u, 4, 1), &w, 4);
        }
        run_ms(2500u);
        expect_status(BIRD_INDEX, M_OPT); expect_status(6, M_OPT);
        expect_image(all, 0u, 0u);
        puts("PASS watchdog"); return 0;
    }
    if (!strcmp(sc, "badrefiner")) {
        expect_status(7, M_BADFILE);
        for (uint32_t i = 8u; i < ZF_AFM_MODEL_COUNT; ++i) expect_status(i, M_STAGED);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 1, 1, 1, 1, 1, 1};
        expect_image(exp, 0u, 0u);
        puts("PASS badrefiner"); return 0;
    }
    if (!strcmp(sc, "badfile") || !strcmp(sc, "longfile")) {
        expect_status(3, M_BADFILE);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 1, 1, 0, 1, 1, 1};
        expect_image(exp, 0u, 0u);
        printf("PASS %s\n", sc); return 0;
    }
    if (!strcmp(sc, "badqdata")) {
        expect_status(5, M_BADFILE);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 1, 1, 1, 1, 0, 1};
        expect_image(exp, 0u, 0u);
        puts("PASS badqdata"); return 0;
    }
    if (!strcmp(sc, "nofile")) {
        expect_status(4, M_NOFILE);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 1, 1, 1, 0, 1, 1};
        expect_image(exp, 0u, 0u);
        puts("PASS nofile"); return 0;
    }
    if (!strcmp(sc, "unknown")) {
        expect_status(1, M_UNKNOWN);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 0, 1, 1, 1, 1, 1};
        expect_image(exp, 0u, 0u);           /* 740 region left exactly as found */
        run_ms(7000u);                   /* bounded retries, still untouched */
        assert(ms[1].unknown_count == UNKNOWN_RETRIES);
        expect_image(exp, 0u, 0u);
        puts("PASS unknown"); return 0;
    }
    if (!strcmp(sc, "notloaded")) {
        expect_status(BIRD_INDEX, M_NOTLOADED);
        int exp[ZF_AFM_MODEL_COUNT] = {1, 1, 0, 1, 1, 1, 1};
        expect_image(exp, 0u, 0u);
        put32(zf_afm_models[BIRD_INDEX].loaded_va, 1u);
        run_ms(2500u);
        expect_status(BIRD_INDEX, M_OPT);
        expect_image(all, 0u, 0u);
        puts("PASS notloaded"); return 0;
    }
    if (!strcmp(sc, "stop")) {           /* power-off: nothing is restored */
        expect_image(all, 0u, 0u);
        uint32_t before = writes_to_work, calls = native_calls;
        step(FX_EVENT_STOP);
        for (int i = 0; i < 64; ++i) step(FX_EVENT_TICK);
        assert(stage == S_DISABLED && writes_to_work == before && native_calls == calls);
        expect_image(all, 0u, 0u);
        for (int i = 3; i < 8; ++i) assert(!fds[i]);
        puts("PASS stop"); return 0;
    }
    fprintf(stderr, "unknown scenario %s\n", sc);
    return 2;
}
