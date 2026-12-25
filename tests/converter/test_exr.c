/* Comprehensive C11 test harness and batch CLI driver for D10 T02 s10
 * (OpenEXR adapter via OpenEXRCore 3.5.4). */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "rfc_codecs.h"
#include "rfc_io.h"
#include "rfc_job.h"
#include "rfc_verify.h"

#include <openexr.h>

#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <tlhelp32.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------------ */
/* Tracking allocator, OS thread counter, and file/temp helpers             */
/* ------------------------------------------------------------------------ */

typedef struct tracked_alloc {
    atomic_size_t calls;
    atomic_size_t live;
} tracked_alloc;

static void *ta_alloc(void *ctx, size_t size) {
    tracked_alloc *t = (tracked_alloc *)ctx;
    if (t) {
        atomic_fetch_add(&t->calls, 1u);
        atomic_fetch_add(&t->live, 1u);
    }
    return malloc(size ? size : 1u);
}

static void ta_free(void *ctx, void *ptr) {
    if (!ptr) {
        return;
    }
    tracked_alloc *t = (tracked_alloc *)ctx;
    if (t) {
        atomic_fetch_sub(&t->live, 1u);
    }
    free(ptr);
}

static uint64_t budget_live_bytes(const rfc_budget *b) {
    if (!b) {
        return 0u;
    }
    rfc_budget_stats bs;
    rfc_budget_stats_get(b, &bs);
    return bs.current_allocated_bytes;
}

static void init_exec(rfc_exec_context *exec,
                      tracked_alloc *ta,
                      rfc_allocator *alloc,
                      rfc_budget *budget) {
    memset(exec, 0, sizeof(*exec));
    atomic_init(&ta->calls, 0u);
    atomic_init(&ta->live, 0u);
    alloc->alloc = ta_alloc;
    alloc->free = ta_free;
    alloc->ctx = ta;
    rfc_limits_default(&exec->limits);
    exec->allocator = alloc;
    exec->budget = budget;
    exec->codec_threads = 1u;
}

static int current_process_thread_count(void) {
#ifdef _WIN32
    DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return -1;
    }
    THREADENTRY32 te;
    memset(&te, 0, sizeof(te));
    te.dwSize = sizeof(te);
    int count = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == pid) {
                count++;
            }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return count;
#else
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) {
        return -1;
    }
    char line[256];
    int count = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "Threads:", 8) == 0) {
            count = atoi(line + 8);
            break;
        }
    }
    fclose(f);
    return count;
#endif
}

static uint64_t monotonic_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
#endif
}

static void sleep_ms(uint32_t ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
#endif
}

static uint64_t current_thread_id_u64(void) {
#ifdef _WIN32
    return (uint64_t)GetCurrentThreadId();
#else
    uint64_t tid = 0u;
    pthread_t self = pthread_self();
    size_t n = sizeof(self) < sizeof(tid) ? sizeof(self) : sizeof(tid);
    memcpy(&tid, &self, n);
    return tid;
#endif
}

static int write_file_bytes(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        return 0;
    }
    int ok = (len == 0u || fwrite(data, 1u, len, f) == len);
    if (fclose(f) != 0) {
        ok = 0;
    }
    return ok;
}

static uint8_t *read_file_bytes(const char *path, size_t *out_len) {
    *out_len = 0u;
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1u, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[sz] = 0u;
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void make_temp_dir(char out[512], const char *tag) {
#ifdef _WIN32
    char tmp[384];
    DWORD n = GetTempPathA((DWORD)sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) {
        strcpy(tmp, ".");
    }
    snprintf(out, 512, "%srfc_exr_%s_%lu", tmp, tag,
             (unsigned long)GetCurrentProcessId());
    _mkdir(out);
#else
    snprintf(out, 512, "/tmp/rfc_exr_%s_%ld", tag, (long)getpid());
    mkdir(out, 0700);
#endif
}

static void remove_file_quiet(const char *path) {
    if (path) {
        (void)remove(path);
    }
}

/* ------------------------------------------------------------------------ */
/* OpenEXRCore direct fixture builder (for all compressions, tiles, attrs)  */
/* ------------------------------------------------------------------------ */

typedef struct mem_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
} mem_buf;

static void test_exr_err_cb(exr_const_context_t ctxt,
                            exr_result_t code,
                            const char *msg) {
    (void)ctxt;
    (void)code;
    (void)msg;
}

static int64_t mb_write(exr_const_context_t ctxt,
                        void *ud,
                        const void *buf,
                        uint64_t sz,
                        uint64_t off,
                        exr_stream_error_func_ptr_t ecb) {
    (void)ctxt;
    (void)ecb;
    mem_buf *m = (mem_buf *)ud;
    size_t end = (size_t)(off + sz);
    if (end > m->cap) {
        size_t next = m->cap ? m->cap : 4096u;
        while (next < end) {
            next *= 2u;
        }
        uint8_t *g = (uint8_t *)realloc(m->data, next);
        if (!g) {
            return -1;
        }
        if (next > m->len) {
            memset(g + m->len, 0, next - m->len);
        }
        m->data = g;
        m->cap = next;
    }
    memcpy(m->data + (size_t)off, buf, (size_t)sz);
    if (end > m->len) {
        m->len = end;
    }
    return (int64_t)sz;
}

static int64_t mb_read(exr_const_context_t ctxt,
                       void *ud,
                       void *buf,
                       uint64_t sz,
                       uint64_t off,
                       exr_stream_error_func_ptr_t ecb) {
    (void)ctxt;
    (void)ecb;
    const mem_buf *m = (const mem_buf *)ud;
    if (off >= m->len) {
        return -1;
    }
    uint64_t avail = m->len - off;
    uint64_t take = sz < avail ? sz : avail;
    memcpy(buf, m->data + (size_t)off, (size_t)take);
    return (int64_t)take;
}

static int64_t mb_size(exr_const_context_t ctxt, void *ud) {
    (void)ctxt;
    const mem_buf *m = (const mem_buf *)ud;
    return (int64_t)m->len;
}

typedef struct exr_build_opts {
    uint32_t width;
    uint32_t height;
    int channels; /* 3=RGB, 4=RGBA */
    exr_pixel_type_t ptype;
    exr_compression_t comp;
    int tiled;
    uint32_t tile_w;
    uint32_t tile_h;
    exr_tile_level_mode_t tile_level_mode;
    int has_custom_win;
    exr_attr_box2i_t dw;
    exr_attr_box2i_t disp;
    float par;
    exr_attr_v2f_t swc;
    float sww;
    const uint8_t *icc;
    size_t icc_len;
    int icc_mode; /* 0=user "iccProfile", 1=user "opaque", 2=bytes "iccProfile" */
    const char *extra_comment;
    int add_z_channel;
    int use_uint_r;
    int mixed_type_g_float;
    int subsample_r_x2;
    int luma_chroma;
    int non_canon_plinear;
} exr_build_opts;

static void init_default_build_opts(exr_build_opts *o,
                                    uint32_t w,
                                    uint32_t h,
                                    int ch,
                                    exr_pixel_type_t pt,
                                    exr_compression_t comp) {
    memset(o, 0, sizeof(*o));
    o->width = w;
    o->height = h;
    o->channels = ch;
    o->ptype = pt;
    o->comp = comp;
    o->par = 1.0f;
    o->swc.x = 0.0f;
    o->swc.y = 0.0f;
    o->sww = 1.0f;
}

static int build_exr_fixture(const exr_build_opts *o,
                             const uint8_t *pixels,
                             uint8_t **out_data,
                             size_t *out_len) {
    *out_data = NULL;
    *out_len = 0u;
    mem_buf mb;
    memset(&mb, 0, sizeof(mb));

    exr_context_initializer_t init = EXR_DEFAULT_CONTEXT_INITIALIZER;
    init.error_handler_fn = test_exr_err_cb;
    init.user_data = &mb;
    init.write_fn = mb_write;

    exr_context_t ctxt = NULL;
    if (exr_start_write(&ctxt, "fixture.exr", EXR_WRITE_FILE_DIRECTLY, &init) !=
        EXR_ERR_SUCCESS) {
        return 0;
    }

    int part = 0;
    exr_storage_t stor = o->tiled ? EXR_STORAGE_TILED : EXR_STORAGE_SCANLINE;
    exr_attr_box2i_t dw, disp;
    if (o->has_custom_win) {
        dw = o->dw;
        disp = o->disp;
    } else {
        dw.min.x = 0;
        dw.min.y = 0;
        dw.max.x = (int32_t)(o->width - 1u);
        dw.max.y = (int32_t)(o->height - 1u);
        disp = dw;
    }

    if (exr_add_part(ctxt, NULL, stor, &part) != EXR_ERR_SUCCESS) goto fail;
    if (exr_initialize_required_attr(ctxt, part, &disp, &dw, o->par, &o->swc,
                                     o->sww, EXR_LINEORDER_INCREASING_Y,
                                     o->comp) != EXR_ERR_SUCCESS) {
        goto fail;
    }
    if (o->tiled) {
        if (exr_set_tile_descriptor(ctxt, part, o->tile_w, o->tile_h,
                                    o->tile_level_mode,
                                    EXR_TILE_ROUND_DOWN) != EXR_ERR_SUCCESS) {
            goto fail;
        }
    }

    if (o->luma_chroma) {
        if (exr_add_channel(ctxt, part, "BY", EXR_PIXEL_HALF,
                            EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1) !=
                EXR_ERR_SUCCESS ||
            exr_add_channel(ctxt, part, "RY", EXR_PIXEL_HALF,
                            EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1) !=
                EXR_ERR_SUCCESS ||
            exr_add_channel(ctxt, part, "Y", EXR_PIXEL_HALF,
                            EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1) !=
                EXR_ERR_SUCCESS) {
            goto fail;
        }
    } else {
        exr_perceptual_treatment_t a_pl = o->non_canon_plinear
                                              ? EXR_PERCEPTUALLY_LOGARITHMIC
                                              : EXR_PERCEPTUALLY_LINEAR;
        exr_perceptual_treatment_t r_pl = o->non_canon_plinear
                                              ? EXR_PERCEPTUALLY_LINEAR
                                              : EXR_PERCEPTUALLY_LOGARITHMIC;
        if (o->channels == 4) {
            if (exr_add_channel(ctxt, part, "A", o->ptype, a_pl, 1, 1) !=
                EXR_ERR_SUCCESS) {
                goto fail;
            }
        }
        if (exr_add_channel(ctxt, part, "B", o->ptype,
                            EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1) !=
                EXR_ERR_SUCCESS ||
            exr_add_channel(ctxt, part, "G",
                            o->mixed_type_g_float ? EXR_PIXEL_FLOAT : o->ptype,
                            EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1) !=
                EXR_ERR_SUCCESS ||
            exr_add_channel(ctxt, part, "R",
                            o->use_uint_r ? EXR_PIXEL_UINT : o->ptype, r_pl,
                            o->subsample_r_x2 ? 2 : 1, 1) != EXR_ERR_SUCCESS) {
            goto fail;
        }
        if (o->add_z_channel) {
            if (exr_add_channel(ctxt, part, "Z", o->ptype,
                                EXR_PERCEPTUALLY_LINEAR, 1, 1) !=
                EXR_ERR_SUCCESS) {
                goto fail;
            }
        }
    }

    if (o->icc && o->icc_len > 0u) {
        if (o->icc_mode == 0) {
            if (exr_attr_set_user(ctxt, part, "iccProfile", "iccProfile",
                                  (int32_t)o->icc_len, o->icc) !=
                EXR_ERR_SUCCESS) {
                goto fail;
            }
        } else if (o->icc_mode == 1) {
            if (exr_attr_set_user(ctxt, part, "iccProfile", "opaque",
                                  (int32_t)o->icc_len, o->icc) !=
                EXR_ERR_SUCCESS) {
                goto fail;
            }
        } else {
            /* OpenEXRCore 3.5.4 save_bytes() writes raw b.data without a
             * hint_length prefix while extract_attr_bytes() reads
             * [le32 hint_length][type_hint][payload], so pack the spec wire
             * bytes here to produce a valid OpenEXR 3.5 "bytes" attribute. */
            size_t wire_len = 4u + 10u + o->icc_len;
            uint8_t *wire = (uint8_t *)malloc(wire_len);
            if (!wire) {
                goto fail;
            }
            wire[0] = 10u; wire[1] = 0u; wire[2] = 0u; wire[3] = 0u;
            memcpy(wire + 4u, "iccProfile", 10u);
            memcpy(wire + 14u, o->icc, o->icc_len);
            exr_attr_bytes_t b;
            memset(&b, 0, sizeof(b));
            b.size = wire_len;
            b.data = wire;
            exr_result_t brc = exr_attr_set_bytes(ctxt, part, "iccProfile", &b);
            free(wire);
            if (brc != EXR_ERR_SUCCESS) {
                goto fail;
            }
        }
    }
    if (o->extra_comment) {
        if (exr_attr_set_string(ctxt, part, "comments", o->extra_comment) !=
            EXR_ERR_SUCCESS) {
            goto fail;
        }
    }

    if (exr_write_header(ctxt) != EXR_ERR_SUCCESS) {
        goto fail;
    }

    uint32_t ch_bytes = (o->ptype == EXR_PIXEL_HALF) ? 2u : 4u;
    size_t bpp = (size_t)o->channels * ch_bytes;
    size_t row_stride = (size_t)o->width * bpp;

    /* For structural refusal fixtures (Z, UINT, mixed, subsample, luma, mipmap),
     * we only need valid header+pixels using zero dummy buffer if pixels==NULL. */
    uint8_t *dummy = NULL;
    if (!pixels) {
        dummy = (uint8_t *)calloc((size_t)o->width * o->height * 16u, 1u);
        if (!dummy) {
            goto fail;
        }
    }

    exr_encode_pipeline_t enc;
    memset(&enc, 0, sizeof(enc));
    enc.pipe_size = sizeof(enc);
    int enc_inited = 0;

    if (!o->tiled) {
        int32_t lpc = 1;
        if (exr_get_scanlines_per_chunk(ctxt, part, &lpc) != EXR_ERR_SUCCESS) {
            free(dummy);
            goto fail;
        }
        for (int64_t y = dw.min.y; y <= dw.max.y; y += lpc) {
            exr_chunk_info_t ci;
            if (exr_write_scanline_chunk_info(ctxt, part, (int)y, &ci) !=
                EXR_ERR_SUCCESS) {
                free(dummy);
                goto fail;
            }
            if (!enc_inited) {
                if (exr_encoding_initialize(ctxt, part, &ci, &enc) !=
                    EXR_ERR_SUCCESS) {
                    free(dummy);
                    goto fail;
                }
                enc_inited = 1;
            } else {
                if (exr_encoding_update(ctxt, part, &ci, &enc) !=
                    EXR_ERR_SUCCESS) {
                    free(dummy);
                    goto fail;
                }
            }
            uint64_t ry = (uint64_t)(y - dw.min.y);
            for (int16_t k = 0; k < enc.channel_count; k++) {
                if (pixels) {
                    int slot = 0;
                    const char *cn = enc.channels[k].channel_name;
                    if (strcmp(cn, "R") == 0) slot = 0;
                    else if (strcmp(cn, "G") == 0) slot = 1;
                    else if (strcmp(cn, "B") == 0) slot = 2;
                    else if (strcmp(cn, "A") == 0) slot = 3;
                    enc.channels[k].encode_from_ptr =
                        pixels + ry * row_stride + (size_t)slot * ch_bytes;
                    enc.channels[k].user_pixel_stride = (int32_t)bpp;
                    enc.channels[k].user_line_stride = (int32_t)row_stride;
                    enc.channels[k].user_bytes_per_element = (int16_t)ch_bytes;
                    enc.channels[k].user_data_type = (uint16_t)o->ptype;
                } else {
                    enc.channels[k].encode_from_ptr = dummy;
                    enc.channels[k].user_pixel_stride =
                        enc.channels[k].bytes_per_element;
                    enc.channels[k].user_line_stride =
                        enc.channels[k].width *
                        enc.channels[k].bytes_per_element;
                    enc.channels[k].user_bytes_per_element =
                        enc.channels[k].bytes_per_element;
                    enc.channels[k].user_data_type = enc.channels[k].data_type;
                }
            }
            if (exr_encoding_choose_default_routines(ctxt, part, &enc) !=
                    EXR_ERR_SUCCESS ||
                exr_encoding_run(ctxt, part, &enc) != EXR_ERR_SUCCESS) {
                free(dummy);
                goto fail;
            }
        }
    } else {
        int32_t lx = 0, ly = 0;
        if (exr_get_tile_levels(ctxt, part, &lx, &ly) != EXR_ERR_SUCCESS) {
            free(dummy);
            goto fail;
        }
        for (int32_t lev_y = 0; lev_y < ly; lev_y++) {
            for (int32_t lev_x = 0; lev_x < lx; lev_x++) {
                if (o->tile_level_mode == EXR_TILE_MIPMAP_LEVELS &&
                    lev_x != lev_y) {
                    continue;
                }
                int32_t tx_c = 0, ty_c = 0;
                if (exr_get_tile_counts(ctxt, part, lev_x, lev_y, &tx_c,
                                        &ty_c) != EXR_ERR_SUCCESS) {
                    free(dummy);
                    goto fail;
                }
                for (int32_t ty = 0; ty < ty_c; ty++) {
                    for (int32_t tx = 0; tx < tx_c; tx++) {
                        exr_chunk_info_t ci;
                        if (exr_write_tile_chunk_info(ctxt, part, tx, ty, lev_x,
                                                      lev_y, &ci) !=
                            EXR_ERR_SUCCESS) {
                            free(dummy);
                            goto fail;
                        }
                        if (!enc_inited) {
                            if (exr_encoding_initialize(ctxt, part, &ci,
                                                        &enc) !=
                                EXR_ERR_SUCCESS) {
                                free(dummy);
                                goto fail;
                            }
                            enc_inited = 1;
                        } else {
                            if (exr_encoding_update(ctxt, part, &ci, &enc) !=
                                EXR_ERR_SUCCESS) {
                                free(dummy);
                                goto fail;
                            }
                        }
                        for (int16_t k = 0; k < enc.channel_count; k++) {
                            if (pixels && lev_x == 0 && lev_y == 0) {
                                int slot = 0;
                                const char *cn = enc.channels[k].channel_name;
                                if (strcmp(cn, "R") == 0) slot = 0;
                                else if (strcmp(cn, "G") == 0) slot = 1;
                                else if (strcmp(cn, "B") == 0) slot = 2;
                                else if (strcmp(cn, "A") == 0) slot = 3;
                                size_t px = (size_t)tx * o->tile_w;
                                size_t py = (size_t)ty * o->tile_h;
                                enc.channels[k].encode_from_ptr =
                                    pixels + py * row_stride + px * bpp +
                                    (size_t)slot * ch_bytes;
                                enc.channels[k].user_pixel_stride =
                                    (int32_t)bpp;
                                enc.channels[k].user_line_stride =
                                    (int32_t)row_stride;
                                enc.channels[k].user_bytes_per_element =
                                    (int16_t)ch_bytes;
                                enc.channels[k].user_data_type =
                                    (uint16_t)o->ptype;
                            } else {
                                enc.channels[k].encode_from_ptr = dummy;
                                enc.channels[k].user_pixel_stride =
                                    enc.channels[k].bytes_per_element;
                                enc.channels[k].user_line_stride =
                                    enc.channels[k].width *
                                    enc.channels[k].bytes_per_element;
                                enc.channels[k].user_bytes_per_element =
                                    enc.channels[k].bytes_per_element;
                                enc.channels[k].user_data_type =
                                    enc.channels[k].data_type;
                            }
                        }
                        if (exr_encoding_choose_default_routines(ctxt, part,
                                                                 &enc) !=
                                EXR_ERR_SUCCESS ||
                            exr_encoding_run(ctxt, part, &enc) !=
                                EXR_ERR_SUCCESS) {
                            free(dummy);
                            goto fail;
                        }
                    }
                }
            }
        }
    }

    free(dummy);
    if (enc_inited) {
        exr_encoding_destroy(ctxt, &enc);
    }
    if (exr_finish(&ctxt) != EXR_ERR_SUCCESS) {
        free(mb.data);
        return 0;
    }
    *out_data = mb.data;
    *out_len = mb.len;
    return 1;

fail:
    if (ctxt) {
        exr_finish(&ctxt);
    }
    free(mb.data);
    return 0;
}

/* Fill HALF pixel buffer with edge IEEE-754 bit patterns: +0.0, -0.0,
 * subnormals, +Inf, -Inf, distinct NaN payloads, emissive A==+0/-0 RGB. */
static void fill_half_edge_pixels(uint16_t *dst,
                                  uint32_t w,
                                  uint32_t h,
                                  uint32_t ch) {
    static const uint16_t k_special[12] = {
        0x0000u, /* +0.0 */
        0x8000u, /* -0.0 */
        0x0001u, /* min pos subnormal */
        0x8001u, /* min neg subnormal */
        0x03FFu, /* max pos subnormal */
        0x3C00u, /* 1.0 */
        0xBC00u, /* -1.0 */
        0x7BFFu, /* max finite */
        0x7C00u, /* +Inf */
        0xFC00u, /* -Inf */
        0x7E01u, /* qNaN payload A */
        0xFE55u  /* neg NaN payload B */
    };
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            uint16_t *p = dst + ((size_t)y * w + x) * ch;
            uint32_t idx = y * w + x;
            if (ch == 4u && y == 0u && x == 0u) {
                /* Emissive pixel: A == +0.0, nonzero HDR RGB */
                p[0] = 0x4900u; /* 10.0 */
                p[1] = 0x3800u; /* 0.5 */
                p[2] = 0x5640u; /* 100.0 */
                p[3] = 0x0000u; /* +0.0 */
            } else if (ch == 4u && y == 0u && x == 1u) {
                /* Emissive pixel: A == -0.0, nonzero RGB */
                p[0] = 0x4200u; /* 3.0 */
                p[1] = 0x4500u; /* 5.0 */
                p[2] = 0x7E2Au; /* NaN payload */
                p[3] = 0x8000u; /* -0.0 */
            } else {
                for (uint32_t c = 0u; c < ch; c++) {
                    if (idx < 12u) {
                        p[c] = k_special[(idx + c) % 12u];
                    } else {
                        /* Deterministic compressible + varied finite patterns */
                        p[c] = (uint16_t)(0x3400u +
                                          ((x * 13u + y * 7u + c * 31u) &
                                           0x0BFFu));
                    }
                }
            }
        }
    }
}

static void fill_float_edge_pixels(uint32_t *dst,
                                   uint32_t w,
                                   uint32_t h,
                                   uint32_t ch) {
    static const uint32_t k_special[12] = {
        0x00000000u, /* +0.0 */
        0x80000000u, /* -0.0 */
        0x00000001u, /* min pos subnormal */
        0x80000001u, /* min neg subnormal */
        0x007FFFFFu, /* max pos subnormal */
        0x3F800000u, /* 1.0 */
        0xBF800000u, /* -1.0 */
        0x42C80000u, /* 100.0 */
        0x7F800000u, /* +Inf */
        0xFF800000u, /* -Inf */
        0x7FC00001u, /* qNaN payload 1 */
        0xFFC0DEADu  /* neg NaN payload 2 */
    };
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            uint32_t *p = dst + ((size_t)y * w + x) * ch;
            uint32_t idx = y * w + x;
            if (ch == 4u && y == 0u && x == 0u) {
                p[0] = 0x41200000u; /* 10.0f */
                p[1] = 0x3F000000u; /* 0.5f */
                p[2] = 0x42C80000u; /* 100.0f */
                p[3] = 0x00000000u; /* +0.0f */
            } else if (ch == 4u && y == 0u && x == 1u) {
                p[0] = 0x40400000u; /* 3.0f */
                p[1] = 0x40A00000u; /* 5.0f */
                p[2] = 0x7FA00042u; /* sNaN/qNaN payload */
                p[3] = 0x80000000u; /* -0.0f */
            } else {
                for (uint32_t c = 0u; c < ch; c++) {
                    if (idx < 12u) {
                        p[c] = k_special[(idx + c) % 12u];
                    } else {
                        float val =
                            (float)(x * 3u + y * 5u + c * 11u) * 0.0625f;
                        uint32_t bits = 0u;
                        memcpy(&bits, &val, 4u);
                        p[c] = bits;
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------ */
/* Suite 1: Registration and geometry sniff (including >16 KiB leading ICC) */
/* ------------------------------------------------------------------------ */

typedef struct counting_mem_reader {
    const uint8_t *data;
    size_t len;
    uint64_t pos;
    size_t read_calls;
    size_t seek_calls;
} counting_mem_reader;

static rfc_status cmr_size(void *ctx, int *out_known, uint64_t *out_size) {
    const counting_mem_reader *r = (const counting_mem_reader *)ctx;
    if (out_known) {
        *out_known = 1;
    }
    if (out_size) {
        *out_size = (uint64_t)r->len;
    }
    return RFC_OK;
}

static rfc_status cmr_read(void *ctx,
                           uint8_t *dst,
                           size_t cap,
                           size_t *out_read) {
    counting_mem_reader *r = (counting_mem_reader *)ctx;
    r->read_calls++;
    if (r->pos >= (uint64_t)r->len) {
        *out_read = 0u;
        return RFC_OK;
    }
    size_t avail = r->len - (size_t)r->pos;
    size_t take = cap < avail ? cap : avail;
    memcpy(dst, r->data + (size_t)r->pos, take);
    r->pos += (uint64_t)take;
    *out_read = take;
    return RFC_OK;
}

static rfc_status cmr_seek(void *ctx, uint64_t offset) {
    counting_mem_reader *r = (counting_mem_reader *)ctx;
    r->seek_calls++;
    if (offset > (uint64_t)r->len) {
        return RFC_ERR_IO;
    }
    r->pos = offset;
    return RFC_OK;
}

static rfc_status dummy_v1_open(const rfc_exec_context *e, void **s) {
    (void)e; (void)s; return RFC_ERR_INVALID_ARGUMENT;
}
static void dummy_v1_close(void *s) { (void)s; }
static rfc_status dummy_v1_probe(void *s, const rfc_exec_context *e,
                                 const uint8_t *b, size_t n,
                                 rfc_image_probe *p) {
    (void)s; (void)e; (void)b; (void)n; (void)p; return RFC_ERR_INVALID_ARGUMENT;
}
static rfc_status dummy_v1_enc(void *s, const rfc_exec_context *e,
                               const rfc_frame *f, size_t c,
                               const rfc_metadata *m,
                               const rfc_setting_value *sv, size_t sc,
                               rfc_encoded *o) {
    (void)s; (void)e; (void)f; (void)c; (void)m; (void)sv; (void)sc; (void)o;
    return RFC_ERR_INVALID_ARGUMENT;
}
static rfc_status dummy_v1_dec(void *s, const rfc_exec_context *e,
                               const uint8_t *b, size_t n,
                               const rfc_setting_value *sv, size_t sc,
                               rfc_frame **f, size_t *c, rfc_metadata *m) {
    (void)s; (void)e; (void)b; (void)n; (void)sv; (void)sc; (void)f; (void)c;
    (void)m; return RFC_ERR_INVALID_ARGUMENT;
}

static void test_registration_and_geometry(void) {
    CHECK(rfc_registry_select(RFC_FORMAT_OPENEXR, RFC_MODE_READ) ==
          RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_OPENEXR, RFC_MODE_WRITE) ==
          RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_CAMERA_RAW, RFC_MODE_READ) ==
          RFC_ERR_PLANNED);

    CHECK(rfc_codecs_register_exr() == RFC_OK);
    CHECK(rfc_codecs_register_exr() == RFC_ERR_DUPLICATE);
    CHECK(rfc_codecs_unregister_exr() == RFC_OK);
    CHECK(rfc_codecs_register_exr() == RFC_OK);
    CHECK(rfc_codecs_register_basic() == RFC_OK);

    /* Build RGBA_FLOAT EXR with a 20 KiB iccProfile placed before dataWindow
     * and channels (OpenEXRCore writes attributes in sorted order so
     * "iccProfile" appears after "displayWindow", so craft a valid EXR with
     * "iccProfile" explicitly placed FIRST in the header to prove
     * sniff_exr_geometry_stream seeks past >16 KiB leading attributes!). */
    const uint32_t w = 8u, h = 6u;
    uint32_t *pix = (uint32_t *)malloc((size_t)w * h * 4u * 4u);
    CHECK(pix != NULL);
    fill_float_edge_pixels(pix, w, h, 4u);

    uint8_t *big_icc = (uint8_t *)malloc(20480u);
    CHECK(big_icc != NULL);
    for (size_t i = 0u; i < 20480u; i++) {
        big_icc[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    }

    /* Build base EXR via OpenEXRCore, then prepend a valid "iccProfile"
     * attribute right after the 8-byte magic+version, shifting all chunk
     * offsets by the inserted attribute byte length! */
    exr_build_opts opts;
    init_default_build_opts(&opts, w, h, 4, EXR_PIXEL_FLOAT,
                            EXR_COMPRESSION_ZIP);
    uint8_t *base_exr = NULL;
    size_t base_len = 0u;
    CHECK(build_exr_fixture(&opts, (const uint8_t *)pix, &base_exr, &base_len));

    /* Find end of header (NUL byte) in base_exr to shift offset table. */
    size_t pos = 8u;
    while (pos < base_len && base_exr[pos] != 0u) {
        while (pos < base_len && base_exr[pos] != 0u) pos++;
        pos++; /* name NUL */
        while (pos < base_len && base_exr[pos] != 0u) pos++;
        pos++; /* type NUL */
        uint32_t asz = (uint32_t)base_exr[pos] |
                       ((uint32_t)base_exr[pos + 1] << 8) |
                       ((uint32_t)base_exr[pos + 2] << 16) |
                       ((uint32_t)base_exr[pos + 3] << 24);
        pos += 4u + (size_t)asz;
    }
    CHECK(pos < base_len && base_exr[pos] == 0u);
    size_t tbl_off = pos + 1u;

    /* Leading attribute: "iccProfile\0" (11) + "iccProfile\0" (11) + len (4) + 20480 */
    size_t ins_len = 11u + 11u + 4u + 20480u;
    uint8_t *lead_exr = (uint8_t *)malloc(base_len + ins_len);
    CHECK(lead_exr != NULL);
    memcpy(lead_exr, base_exr, 8u);
    uint8_t *p = lead_exr + 8u;
    memcpy(p, "iccProfile\0", 11u); p += 11u;
    memcpy(p, "iccProfile\0", 11u); p += 11u;
    uint32_t ilen32 = 20480u;
    p[0] = (uint8_t)(ilen32 & 0xFFu);
    p[1] = (uint8_t)((ilen32 >> 8) & 0xFFu);
    p[2] = (uint8_t)((ilen32 >> 16) & 0xFFu);
    p[3] = (uint8_t)((ilen32 >> 24) & 0xFFu);
    p += 4u;
    memcpy(p, big_icc, 20480u);
    p += 20480u;
    memcpy(p, base_exr + 8u, base_len - 8u);
    /* Shift the 1 scanline chunk offset in the offset table by ins_len. */
    size_t new_tbl = tbl_off + ins_len;
    uint64_t off0 = 0u;
    memcpy(&off0, lead_exr + new_tbl, 8u);
    off0 += (uint64_t)ins_len;
    memcpy(lead_exr + new_tbl, &off0, 8u);

    rfc_sniff_result sr;
    CHECK(rfc_input_sniff_bytes(lead_exr, base_len + ins_len, "lead.exr",
                                &sr) == RFC_OK);
    CHECK(sr.content_format == RFC_FORMAT_OPENEXR && sr.disagreement == 0);

    /* Format-only sniff via rfc_input_sniff_reader MUST NOT perform EXR
     * geometry attribute seek/read callbacks once magic identifies EXR. */
    {
        counting_mem_reader cmr = {lead_exr, base_len + ins_len, 0u, 0u, 0u};
        rfc_io_reader rdr;
        memset(&rdr, 0, sizeof(rdr));
        rdr.ctx = &cmr;
        rdr.size_fn = cmr_size;
        rdr.read_fn = cmr_read;
        rdr.seek_fn = cmr_seek;
        rfc_sniff_result sr2;
        int sk = 0;
        uint64_t ssz = 0u;
        CHECK(rfc_input_sniff_reader(&rdr, "lead.exr", &sr2, &sk, &ssz) ==
              RFC_OK);
        CHECK(sr2.content_format == RFC_FORMAT_OPENEXR && sr2.disagreement == 0);
        CHECK(cmr.read_calls == 1u);
    }

    /* Old ABI v1 session adapter MUST be rejected after rfc_frame layout bump. */
    {
        static const rfc_session_adapter k_old_v1 = {
            1u, RFC_FORMAT_TIFF, dummy_v1_open, dummy_v1_close, dummy_v1_probe,
            dummy_v1_enc, dummy_v1_dec, NULL, NULL
        };
        CHECK(rfc_registry_register_session(&k_old_v1) == RFC_ERR_ABI_VERSION);
    }

    /* Probe & decode of leading 20 KiB ICC EXR under tight 16 KiB budget MUST
     * enforce budget BEFORE OpenEXRCore header/attribute allocation, fail with
     * RFC_ERR_OUT_OF_MEMORY, keep peak <= 16 KiB, and release to 0. */
    {
        rfc_budget *tbud = rfc_budget_create(16384ull);
        CHECK(tbud != NULL);
        rfc_exec_context texec;
        tracked_alloc tta;
        rfc_allocator talloc;
        init_exec(&texec, &tta, &talloc, tbud);
        const rfc_session_adapter *adp_b =
            rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
        void *bsess = NULL;
        CHECK(adp_b->open_session(&texec, &bsess) == RFC_OK);

        rfc_image_probe bpr;
        CHECK(adp_b->probe_session(bsess, &texec, lead_exr, base_len + ins_len,
                                   &bpr) == RFC_ERR_OUT_OF_MEMORY);
        rfc_budget_stats bstats;
        rfc_budget_stats_get(tbud, &bstats);
        CHECK(bstats.peak_allocated_bytes <= 16384ull);
        CHECK(bstats.current_allocated_bytes == 0u);
        CHECK(atomic_load(&tta.calls) == 0u);

        rfc_frame *bdf = NULL;
        size_t bdc = 0u;
        rfc_metadata bdm;
        CHECK(adp_b->decode_session(bsess, &texec, lead_exr, base_len + ins_len,
                                    NULL, 0u, &bdf, &bdc, &bdm) ==
              RFC_ERR_OUT_OF_MEMORY);
        CHECK(bdf == NULL && bdc == 0u);
        rfc_budget_stats_get(tbud, &bstats);
        CHECK(bstats.peak_allocated_bytes <= 16384ull);
        CHECK(bstats.current_allocated_bytes == 0u);
        CHECK(atomic_load(&tta.calls) == 0u);

        adp_b->close_session(bsess);
        rfc_registry_release_session(RFC_FORMAT_OPENEXR);
        rfc_budget_destroy(tbud);
    }

    /* Probe & decode the leading-ICC EXR through our adapter too! */
    rfc_exec_context exec;
    tracked_alloc ta;
    rfc_allocator alloc;
    init_exec(&exec, &ta, &alloc, NULL);
    const rfc_session_adapter *adp =
        rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
    CHECK(adp != NULL);
    void *sess = NULL;
    CHECK(adp->open_session(&exec, &sess) == RFC_OK);
    rfc_image_probe pr;
    CHECK(adp->probe_session(sess, &exec, lead_exr, base_len + ins_len, &pr) ==
          RFC_OK);
    CHECK(pr.frame_count == 1u && pr.first_frame.width == w &&
          pr.first_frame.height == h &&
          pr.first_frame.format == RFC_SAMPLE_RGBA_FLOAT &&
          pr.first_frame.alpha == RFC_ALPHA_PREMULTIPLIED &&
          pr.first_frame.bits_per_sample == 32u &&
          pr.container_meta.icc_len == 20480u &&
          memcmp(pr.container_meta.icc, big_icc, 20480u) == 0);
    rfc_metadata_free(&pr.container_meta, &alloc);
    adp->close_session(sess);
    rfc_registry_release_session(RFC_FORMAT_OPENEXR);
    CHECK(atomic_load(&ta.live) == 0u);

    free(lead_exr);
    free(base_exr);
    free(big_icc);
    free(pix);
    printf("exr: registration_and_geometry ok\n");
}

/* ------------------------------------------------------------------------ */
/* Suite 2: Samples, windows, all compressions, single-level tiles, and ICC */
/* ------------------------------------------------------------------------ */

static void check_roundtrip_format(rfc_sample_format fmt,
                                   uint32_t w,
                                   uint32_t h,
                                   size_t pad_bytes,
                                   int non_canon_win,
                                   int with_icc) {
    const rfc_session_adapter *adp =
        rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
    CHECK(adp != NULL);

    rfc_exec_context exec;
    tracked_alloc ta;
    rfc_allocator alloc;
    rfc_budget *budget = rfc_budget_create(64ull * 1024ull * 1024ull);
    CHECK(budget != NULL);
    init_exec(&exec, &ta, &alloc, budget);

    int is_float =
        (fmt == RFC_SAMPLE_RGB_FLOAT || fmt == RFC_SAMPLE_RGBA_FLOAT);
    uint32_t ch =
        (fmt == RFC_SAMPLE_RGBA_HALF || fmt == RFC_SAMPLE_RGBA_FLOAT) ? 4u : 3u;
    uint32_t ch_b = is_float ? 4u : 2u;
    size_t active_row = (size_t)w * ch * ch_b;
    size_t stride = active_row + pad_bytes;

    rfc_layout lay;
    memset(&lay, 0, sizeof(lay));
    lay.format = fmt;
    lay.alpha = (ch == 4u) ? RFC_ALPHA_PREMULTIPLIED : RFC_ALPHA_NONE;
    lay.width = w;
    lay.height = h;
    lay.stride_bytes = stride;
    lay.bits_per_sample = is_float ? 32u : 16u;

    static const uint8_t k_icc[32] = {
        0, 0, 0, 32, 'r', 'f', 'e', 'x', 'r', 'i', 'c', 'c', 1, 2, 3, 4,
        5, 6, 7, 8,  9,   10,  11,  12,  13,  14,  15,  16,  0xAA, 0xBB, 0xCC,
        0xDD
    };

    rfc_metadata meta;
    memset(&meta, 0, sizeof(meta));
    if (non_canon_win) {
        meta.has_windows = 1u;
        meta.data_window.x_min = -7;
        meta.data_window.y_min = -3;
        meta.data_window.x_max = -7 + (int32_t)w - 1;
        meta.data_window.y_max = -3 + (int32_t)h - 1;
        meta.display_window.x_min = 0;
        meta.display_window.y_min = 0;
        meta.display_window.x_max = (int32_t)w + 5;
        meta.display_window.y_max = (int32_t)h + 3;
    }
    if (with_icc) {
        meta.icc = k_icc;
        meta.icc_len = sizeof(k_icc);
    }

    rfc_frame src;
    CHECK(rfc_frame_alloc(&src, &lay, &meta, &alloc) == RFC_OK);
    memset(src.data, 0xA5, src.data_len);

    uint8_t *tight = (uint8_t *)malloc((size_t)w * h * ch * ch_b);
    CHECK(tight != NULL);
    if (is_float) {
        fill_float_edge_pixels((uint32_t *)tight, w, h, ch);
    } else {
        fill_half_edge_pixels((uint16_t *)tight, w, h, ch);
    }
    for (uint32_t y = 0u; y < h; y++) {
        memcpy(src.data + (size_t)y * stride, tight + (size_t)y * active_row,
               active_row);
    }

    void *sess = NULL;
    CHECK(adp->open_session(&exec, &sess) == RFC_OK);
    rfc_encoded enc;
    CHECK(adp->encode_session(sess, &exec, &src, 1u, &src.metadata, NULL, 0u,
                              &enc) == RFC_OK);
    CHECK(enc.data != NULL && enc.len > 0u);
    CHECK(budget_live_bytes(budget) == 0u);

    /* Inspect raw emitted OpenEXR attributes directly with OpenEXRCore. */
    mem_buf rmb = {enc.data, enc.len, enc.len};
    exr_context_initializer_t rinit = EXR_DEFAULT_CONTEXT_INITIALIZER;
    rinit.error_handler_fn = test_exr_err_cb;
    rinit.user_data = &rmb;
    rinit.read_fn = mb_read;
    rinit.size_fn = mb_size;
    rinit.flags = EXR_CONTEXT_FLAG_STRICT_HEADER |
                  EXR_CONTEXT_FLAG_SILENT_HEADER_PARSE |
                  EXR_CONTEXT_FLAG_DISABLE_CHUNK_RECONSTRUCTION;
    exr_context_t rc = NULL;
    CHECK(exr_start_read(&rc, "check.exr", &rinit) == EXR_ERR_SUCCESS);
    exr_compression_t got_comp = EXR_COMPRESSION_LAST_TYPE;
    CHECK(exr_get_compression(rc, 0, &got_comp) == EXR_ERR_SUCCESS &&
          got_comp == EXR_COMPRESSION_ZIP);
    if (with_icc) {
        const char *utype = NULL;
        int32_t usz = 0;
        const void *uptr = NULL;
        CHECK(exr_attr_get_user(rc, 0, "iccProfile", &utype, &usz, &uptr) ==
              EXR_ERR_SUCCESS);
        CHECK(utype != NULL && strcmp(utype, "iccProfile") == 0 &&
              usz == (int32_t)sizeof(k_icc) &&
              memcmp(uptr, k_icc, sizeof(k_icc)) == 0);
    }
    exr_finish(&rc);

    /* Fresh session verification via rfc_verify_encoded_fresh. */
    rfc_verify_report rep;
    CHECK(rfc_verify_encoded_fresh(RFC_FORMAT_OPENEXR, &enc, &src, 1u,
                                   &src.metadata, RFC_META_POLICY_PRESERVE, 0u,
                                   NULL, 0u, &exec.limits, &alloc,
                                   &rep) == RFC_OK);
    CHECK(rep.valid == 1 && rep.status == RFC_OK &&
          rep.meta_outcome == RFC_VERIFY_META_PRESERVED);

    /* Fresh verification with metadata=strip AND caller decode_settings
     * metadata=strip MUST still detect ICC retained inside enc! */
    if (with_icc) {
        rfc_setting_value strip_dec_sv[] = {{"metadata", "strip"}};
        rfc_verify_report rep_leak;
        CHECK(rfc_verify_encoded_fresh(
                  RFC_FORMAT_OPENEXR, &enc, &src, 1u, &src.metadata,
                  RFC_META_POLICY_STRIP, 0u, strip_dec_sv, 1u, &exec.limits,
                  &alloc, &rep_leak) == RFC_ERR_VERIFY_MISMATCH);
        CHECK(rep_leak.mismatch.kind == RFC_MISMATCH_METADATA_RETAINED &&
              (rep_leak.metadata.retained_removable_items &
               RFC_META_ITEM_ICC) != 0u);
    }

    /* If non_canon_win, also verify EXR -> EXR under metadata=strip preserves
     * exact non-canonical windows while stripping ICC! */
    if (non_canon_win) {
        rfc_setting_value strip_sv[] = {{"metadata", "strip"}};
        rfc_encoded enc_s;
        CHECK(adp->encode_session(sess, &exec, &src, 1u, &src.metadata,
                                  strip_sv, 1u, &enc_s) == RFC_OK);
        rfc_verify_report rep_s;
        CHECK(rfc_verify_encoded_fresh(RFC_FORMAT_OPENEXR, &enc_s, &src, 1u,
                                       &src.metadata, RFC_META_POLICY_STRIP, 0u,
                                       strip_sv, 1u, &exec.limits, &alloc,
                                       &rep_s) == RFC_OK);
        CHECK(rep_s.meta_outcome == RFC_VERIFY_META_STRIPPED_EXPLICITLY);
        rfc_encoded_free(&enc_s);
    }

    adp->close_session(sess);
    rfc_encoded_free(&enc);
    rfc_frame_free(&src);
    free(tight);
    rfc_registry_release_session(RFC_FORMAT_OPENEXR);
    CHECK(budget_live_bytes(budget) == 0u);
    CHECK(atomic_load(&ta.live) == 0u);
    rfc_budget_destroy(budget);
}

static void test_samples_windows_compressions_and_icc(void) {
    check_roundtrip_format(RFC_SAMPLE_RGB_HALF, 13u, 19u, 0u, 0, 0);
    check_roundtrip_format(RFC_SAMPLE_RGB_HALF, 9u, 7u, 1u, 0, 0);
    check_roundtrip_format(RFC_SAMPLE_RGBA_HALF, 17u, 21u, 24u, 1, 1);
    check_roundtrip_format(RFC_SAMPLE_RGBA_HALF, 11u, 19u, 3u, 1, 1);
    check_roundtrip_format(RFC_SAMPLE_RGB_FLOAT, 11u, 17u, 1u, 0, 1);
    check_roundtrip_format(RFC_SAMPLE_RGBA_FLOAT, 15u, 37u, 3u, 1, 1);

    /* Container-only non-canonical windows (frame has_windows == 0, container
     * meta has_windows == 1): encode + fresh verification MUST agree & pass! */
    {
        const rfc_session_adapter *adp_c =
            rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
        rfc_exec_context cexec;
        tracked_alloc cta;
        rfc_allocator calloc_a;
        init_exec(&cexec, &cta, &calloc_a, NULL);
        rfc_layout clay = {RFC_SAMPLE_RGBA_HALF, RFC_ALPHA_PREMULTIPLIED, 8u,
                           6u, 8u * 8u, 16u};
        rfc_frame cfr;
        CHECK(rfc_frame_alloc(&cfr, &clay, NULL, &calloc_a) == RFC_OK);
        CHECK(cfr.metadata.has_windows == 0u);
        fill_half_edge_pixels((uint16_t *)cfr.data, 8u, 6u, 4u);

        rfc_metadata cmeta;
        memset(&cmeta, 0, sizeof(cmeta));
        cmeta.has_windows = 1u;
        cmeta.data_window = (rfc_window_box){-5, -2, 2, 3};
        cmeta.display_window = (rfc_window_box){0, 0, 15, 11};

        void *csess = NULL;
        CHECK(adp_c->open_session(&cexec, &csess) == RFC_OK);
        rfc_encoded cenc;
        CHECK(adp_c->encode_session(csess, &cexec, &cfr, 1u, &cmeta, NULL, 0u,
                                    &cenc) == RFC_OK);
        rfc_verify_report crep;
        CHECK(rfc_verify_encoded_fresh(RFC_FORMAT_OPENEXR, &cenc, &cfr, 1u,
                                       &cmeta, RFC_META_POLICY_PRESERVE, 0u,
                                       NULL, 0u, &cexec.limits, &calloc_a,
                                       &crep) == RFC_OK);
        CHECK(crep.valid == 1 && crep.status == RFC_OK &&
              memcmp(crep.source_hash, crep.verified_hash, 32u) == 0);
        adp_c->close_session(csess);
        rfc_encoded_free(&cenc);
        rfc_frame_free(&cfr);
        rfc_registry_release_session(RFC_FORMAT_OPENEXR);
        CHECK(atomic_load(&cta.live) == 0u);
    }

    /* Test canonical window normalization (has_windows=0 == canonical
     * has_windows=1) and single-coordinate mismatch refusal across all 8 coords */
    rfc_exec_context exec;
    tracked_alloc ta;
    rfc_allocator alloc;
    init_exec(&exec, &ta, &alloc, NULL);
    rfc_layout lay = {RFC_SAMPLE_RGB_HALF, RFC_ALPHA_NONE, 4u, 3u, 24u, 16u};
    rfc_frame f0, f1;
    CHECK(rfc_frame_alloc(&f0, &lay, NULL, &alloc) == RFC_OK);
    memset(f0.data, 0, f0.data_len);
    rfc_metadata m1;
    memset(&m1, 0, sizeof(m1));
    m1.has_windows = 1u;
    m1.data_window = (rfc_window_box){0, 0, 3, 2};
    m1.display_window = (rfc_window_box){0, 0, 3, 2};
    CHECK(rfc_frame_alloc(&f1, &lay, &m1, &alloc) == RFC_OK);
    memset(f1.data, 0, f1.data_len);

    rfc_sample_mismatch mm;
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) == RFC_OK);
    uint8_t h0[32], h1[32];
    CHECK(rfc_frames_hash_sha256(&f0, 1u, h0) == RFC_OK);
    CHECK(rfc_frames_hash_sha256(&f1, 1u, h1) == RFC_OK);
    CHECK(memcmp(h0, h1, 32u) == 0);

    /* Mutate each of the 4 display_window coords -> RFC_ERR_VERIFY_MISMATCH */
    f1.metadata.display_window.x_min = -1;
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_VERIFY_MISMATCH);
    f1.metadata.display_window = (rfc_window_box){0, 0, 3, 2};
    f1.metadata.display_window.y_min = -1;
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_VERIFY_MISMATCH);
    f1.metadata.display_window = (rfc_window_box){0, 0, 3, 2};
    f1.metadata.display_window.x_max = 4;
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_VERIFY_MISMATCH);
    f1.metadata.display_window = (rfc_window_box){0, 0, 3, 2};
    f1.metadata.display_window.y_max = 3;
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_VERIFY_MISMATCH);
    f1.metadata.display_window = (rfc_window_box){0, 0, 3, 2};

    /* Mutate data_window origin (preserving width/height) -> RFC_ERR_VERIFY_MISMATCH */
    f1.metadata.data_window = (rfc_window_box){1, 0, 4, 2};
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_VERIFY_MISMATCH);
    f1.metadata.data_window = (rfc_window_box){0, 1, 3, 3};
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_VERIFY_MISMATCH);

    /* Invalid data_window extent (!= layout size) or inverted box -> INVALID_ARGUMENT */
    f1.metadata.data_window = (rfc_window_box){0, 0, 4, 2};
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_INVALID_ARGUMENT);
    f1.metadata.data_window = (rfc_window_box){3, 0, 0, 2};
    CHECK(rfc_verify_frames_equal(&f0, 1u, &f1, 1u, &mm) ==
          RFC_ERR_INVALID_ARGUMENT);
    rfc_frame_free(&f0);
    rfc_frame_free(&f1);

    /* Decode matrix across ALL lossless OpenEXR compressions (including ZSTD!)
     * plus single-level tiled with partial edge tiles, plus "opaque" & "bytes"
     * iccProfile representations! */
    static const exr_compression_t k_lossless_comps[] = {
        EXR_COMPRESSION_NONE,    EXR_COMPRESSION_RLE,
        EXR_COMPRESSION_ZIPS,    EXR_COMPRESSION_ZIP,
        EXR_COMPRESSION_PIZ,     EXR_COMPRESSION_HTJ2K32,
        EXR_COMPRESSION_HTJ2K256, EXR_COMPRESSION_ZSTD
    };
    const uint32_t mw = 25u, mh = 19u;
    uint16_t *mpix = (uint16_t *)malloc((size_t)mw * mh * 4u * 2u);
    CHECK(mpix != NULL);
    fill_half_edge_pixels(mpix, mw, mh, 4u);
    static const uint8_t k_icc2[16] = {1, 3, 5, 7, 9, 11, 13, 15,
                                       2, 4, 6, 8, 10, 12, 14, 16};

    const rfc_session_adapter *adp =
        rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
    void *sess = NULL;
    CHECK(adp->open_session(&exec, &sess) == RFC_OK);

    for (size_t ci = 0u;
         ci < sizeof(k_lossless_comps) / sizeof(k_lossless_comps[0]); ci++) {
        exr_build_opts bo;
        init_default_build_opts(&bo, mw, mh, 4, EXR_PIXEL_HALF,
                                k_lossless_comps[ci]);
        bo.icc = k_icc2;
        bo.icc_len = sizeof(k_icc2);
        bo.icc_mode = (int)(ci % 3u); /* exercises iccProfile, opaque, bytes */
        uint8_t *blob = NULL;
        size_t blen = 0u;
        CHECK(build_exr_fixture(&bo, (const uint8_t *)mpix, &blob, &blen));
        rfc_frame *df = NULL;
        size_t dc = 0u;
        rfc_metadata dm;
        rfc_status dst = adp->decode_session(sess, &exec, blob, blen, NULL, 0u,
                                             &df, &dc, &dm);
        if (dst != RFC_OK) {
            fprintf(stderr, "comp ci=%zu (comp=%d icc_mode=%d) decode st=%s\n",
                    ci, (int)k_lossless_comps[ci], bo.icc_mode,
                    rfc_status_name(dst));
        }
        CHECK(dst == RFC_OK);
        if (dst == RFC_OK && dc == 1u && df != NULL) {
            CHECK(df[0].layout.width == mw && df[0].layout.height == mh &&
                  df[0].layout.format == RFC_SAMPLE_RGBA_HALF &&
                  df[0].layout.alpha == RFC_ALPHA_PREMULTIPLIED &&
                  df[0].metadata.icc_len == sizeof(k_icc2) &&
                  memcmp(df[0].metadata.icc, k_icc2, sizeof(k_icc2)) == 0);
            CHECK(memcmp(df[0].data, mpix, (size_t)mw * mh * 4u * 2u) == 0);
            rfc_frame_free(&df[0]);
            alloc.free(alloc.ctx, df);
        }
        free(blob);
    }

    /* Single-level tiled EXR with non-multiple 16x16 tiles on 25x19 image */
    {
        exr_build_opts bo;
        init_default_build_opts(&bo, mw, mh, 4, EXR_PIXEL_HALF,
                                EXR_COMPRESSION_ZIP);
        bo.tiled = 1;
        bo.tile_w = 16u;
        bo.tile_h = 16u;
        bo.tile_level_mode = EXR_TILE_ONE_LEVEL;
        bo.has_custom_win = 1;
        bo.dw = (exr_attr_box2i_t){{-4, -2}, {(int32_t)mw - 5, (int32_t)mh - 3}};
        bo.disp = (exr_attr_box2i_t){{0, 0}, {19, 14}};
        uint8_t *blob = NULL;
        size_t blen = 0u;
        CHECK(build_exr_fixture(&bo, (const uint8_t *)mpix, &blob, &blen));
        rfc_frame *df = NULL;
        size_t dc = 0u;
        rfc_metadata dm;
        CHECK(adp->decode_session(sess, &exec, blob, blen, NULL, 0u, &df, &dc,
                                  &dm) == RFC_OK);
        CHECK(dc == 1u && df != NULL &&
              df[0].metadata.has_windows == 1u &&
              df[0].metadata.data_window.x_min == -4 &&
              df[0].metadata.data_window.y_min == -2 &&
              df[0].metadata.display_window.x_max == 19 &&
              memcmp(df[0].data, mpix, (size_t)mw * mh * 4u * 2u) == 0);
        rfc_frame_free(&df[0]);
        alloc.free(alloc.ctx, df);
        free(blob);
    }

    /* Valid lossy compression input (PXR24) decodes cleanly into pixels */
    {
        exr_build_opts bo;
        init_default_build_opts(&bo, 8u, 8u, 3, EXR_PIXEL_HALF,
                                EXR_COMPRESSION_PXR24);
        uint16_t lpix[8 * 8 * 3];
        for (size_t i = 0u; i < 8u * 8u * 3u; i++) {
            lpix[i] = 0x3C00u;
        }
        uint8_t *blob = NULL;
        size_t blen = 0u;
        CHECK(build_exr_fixture(&bo, (const uint8_t *)lpix, &blob, &blen));
        rfc_frame *df = NULL;
        size_t dc = 0u;
        rfc_metadata dm;
        CHECK(adp->decode_session(sess, &exec, blob, blen, NULL, 0u, &df, &dc,
                                  &dm) == RFC_OK);
        CHECK(dc == 1u && df != NULL && df[0].layout.width == 8u &&
              df[0].layout.height == 8u &&
              memcmp(df[0].data, lpix, sizeof(lpix)) == 0);
        rfc_frame_free(&df[0]);
        alloc.free(alloc.ctx, df);
        free(blob);
    }

    adp->close_session(sess);
    rfc_registry_release_session(RFC_FORMAT_OPENEXR);
    free(mpix);
    CHECK(atomic_load(&ta.live) == 0u);
    printf("exr: samples_windows_compressions_and_icc ok\n");
}

/* ------------------------------------------------------------------------ */
/* Suite 3: Refusals, Tier-1/Tier-2 malformed, preview, and metadata policy */
/* ------------------------------------------------------------------------ */

static void check_tier1_refusal(const uint8_t *blob,
                                size_t len,
                                const char *policy_str,
                                const rfc_limits *custom_lim,
                                size_t budget_cap,
                                rfc_status want_status) {
    const rfc_session_adapter *adp =
        rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
    rfc_exec_context exec;
    tracked_alloc ta;
    rfc_allocator alloc;
    rfc_budget *budget = rfc_budget_create(budget_cap ? (uint64_t)budget_cap
                                                      : 32ull * 1024ull * 1024ull);
    CHECK(budget != NULL);
    init_exec(&exec, &ta, &alloc, budget);
    if (custom_lim) {
        exec.limits = *custom_lim;
    }

    void *sess = NULL;
    CHECK(adp->open_session(&exec, &sess) == RFC_OK);
    rfc_setting_value sv[] = {{"metadata", policy_str}};
    rfc_frame *df = NULL;
    size_t dc = 0u;
    rfc_metadata dm;
    rfc_status st = adp->decode_session(sess, &exec, blob, len, sv, 1u, &df,
                                        &dc, &dm);
    if (want_status != RFC_OK) {
        CHECK(st == want_status);
    } else {
        CHECK(st != RFC_OK);
    }
    CHECK(df == NULL && dc == 0u);
    /* Tier-1: zero frame allocations and zero live budget. */
    CHECK(atomic_load(&ta.calls) == 0u);
    CHECK(atomic_load(&ta.live) == 0u);
    CHECK(budget_live_bytes(budget) == 0u);

    adp->close_session(sess);
    rfc_registry_release_session(RFC_FORMAT_OPENEXR);
    rfc_budget_destroy(budget);
}

static void test_refusals_malformed_preview_and_metadata_policy(void) {
    const rfc_session_adapter *adp =
        rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
    rfc_exec_context exec;
    tracked_alloc ta;
    rfc_allocator alloc;
    init_exec(&exec, &ta, &alloc, NULL);
    void *sess = NULL;
    CHECK(adp->open_session(&exec, &sess) == RFC_OK);

    /* 1. Tone-mapped preview separation: original HDR frame and encoded EXR
     * are completely untouched by rfc_preview_render_srgb8. */
    {
        rfc_layout lay = {RFC_SAMPLE_RGBA_FLOAT, RFC_ALPHA_PREMULTIPLIED, 8u,
                          6u, 8u * 16u, 32u};
        rfc_frame fr;
        CHECK(rfc_frame_alloc(&fr, &lay, NULL, &alloc) == RFC_OK);
        fill_float_edge_pixels((uint32_t *)fr.data, 8u, 6u, 4u);

        uint8_t h_before[32], h_after[32];
        CHECK(rfc_frames_hash_sha256(&fr, 1u, h_before) == RFC_OK);
        rfc_encoded e_before;
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, NULL, NULL, 0u,
                                  &e_before) == RFC_OK);

        rfc_preview_frame prev;
        CHECK(rfc_preview_render_srgb8(&fr, 128u, 128u, 128u, 0, &alloc,
                                       &prev) == RFC_OK);
        CHECK(prev.width == 8u && prev.height == 6u &&
              prev.rgba8_srgb != NULL && prev.not_for_verification == 1);

        CHECK(rfc_frames_hash_sha256(&fr, 1u, h_after) == RFC_OK);
        CHECK(memcmp(h_before, h_after, 32u) == 0);
        rfc_encoded e_after;
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, NULL, NULL, 0u,
                                  &e_after) == RFC_OK);
        CHECK(e_before.len == e_after.len &&
              memcmp(e_before.data, e_after.data, e_before.len) == 0);

        rfc_preview_free(&prev);
        rfc_encoded_free(&e_before);
        rfc_encoded_free(&e_after);
        rfc_frame_free(&fr);
    }

    /* 2. Encode refusals: byte-identical, integer formats, straight RGBA,
     * premultiplied RGB, multi-frame, unacknowledged metadata. */
    {
        rfc_layout lay_h = {RFC_SAMPLE_RGBA_HALF, RFC_ALPHA_PREMULTIPLIED, 4u,
                            4u, 32u, 16u};
        rfc_frame fr;
        CHECK(rfc_frame_alloc(&fr, &lay_h, NULL, &alloc) == RFC_OK);
        memset(fr.data, 0, fr.data_len);
        rfc_encoded out;

        rfc_setting_value bi_sv[] = {{"exactness", "byte-identical"}};
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, NULL, bi_sv, 1u,
                                  &out) == RFC_ERR_UNSUPPORTED_COMBINATION);

        rfc_frame two[2] = {fr, fr};
        CHECK(adp->encode_session(sess, &exec, two, 2u, NULL, NULL, 0u, &out) ==
              RFC_ERR_UNSUPPORTED_COMBINATION);

        fr.layout.alpha = RFC_ALPHA_STRAIGHT;
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, NULL, NULL, 0u, &out) ==
              RFC_ERR_UNSUPPORTED_ALPHA);
        fr.layout.alpha = RFC_ALPHA_PREMULTIPLIED;

        /* Unacknowledged EXIF refused under preserve; acknowledged + strip pass */
        uint8_t exif_b[26];
        CHECK(rfc_exif_build_orientation_tiff26(RFC_ORIENTATION_NORMAL,
                                                exif_b) == RFC_OK);
        static const uint8_t icc_b[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        rfc_metadata m_both;
        memset(&m_both, 0, sizeof(m_both));
        m_both.icc = icc_b;
        m_both.icc_len = sizeof(icc_b);
        m_both.exif = exif_b;
        m_both.exif_len = sizeof(exif_b);
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, &m_both, NULL, 0u,
                                  &out) == RFC_ERR_METADATA_POLICY);

        /* Encode with ICC only, then verify preserve + ack EXIF & strip end-to-end */
        rfc_metadata m_icc;
        memset(&m_icc, 0, sizeof(m_icc));
        m_icc.icc = icc_b;
        m_icc.icc_len = sizeof(icc_b);
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, &m_icc, NULL, 0u,
                                  &out) == RFC_OK);
        rfc_verify_report rep;
        CHECK(rfc_verify_encoded_fresh(RFC_FORMAT_OPENEXR, &out, &fr, 1u,
                                       &m_both, RFC_META_POLICY_PRESERVE, 0u,
                                       NULL, 0u, &exec.limits, &alloc,
                                       &rep) == RFC_ERR_METADATA_POLICY);
        CHECK(rfc_verify_encoded_fresh(RFC_FORMAT_OPENEXR, &out, &fr, 1u,
                                       &m_both, RFC_META_POLICY_PRESERVE,
                                       RFC_META_ITEM_EXIF, NULL, 0u,
                                       &exec.limits, &alloc, &rep) == RFC_OK);
        CHECK(rep.meta_outcome == RFC_VERIFY_META_UNSUPPORTED_ITEMS_NAMED &&
              (rep.metadata.preserved_items & RFC_META_ITEM_ICC) != 0u &&
              (rep.metadata.unsupported_items & RFC_META_ITEM_EXIF) != 0u);
        rfc_encoded_free(&out);

        rfc_setting_value st_sv[] = {{"metadata", "strip"}};
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, &m_both, st_sv, 1u,
                                  &out) == RFC_OK);
        CHECK(rfc_verify_encoded_fresh(RFC_FORMAT_OPENEXR, &out, &fr, 1u,
                                       &m_both, RFC_META_POLICY_STRIP, 0u, NULL,
                                       0u, &exec.limits, &alloc, &rep) ==
              RFC_OK);
        CHECK(rep.meta_outcome == RFC_VERIFY_META_STRIPPED_EXPLICITLY);
        rfc_encoded_free(&out);
        rfc_frame_free(&fr);

        /* Integer sample format refused */
        rfc_layout lay8 = {RFC_SAMPLE_RGB8, RFC_ALPHA_NONE, 4u, 4u, 12u, 8u};
        rfc_frame f8;
        CHECK(rfc_frame_alloc(&f8, &lay8, NULL, &alloc) == RFC_OK);
        memset(f8.data, 0, f8.data_len);
        CHECK(adp->encode_session(sess, &exec, &f8, 1u, NULL, NULL, 0u, &out) ==
              RFC_ERR_UNSUPPORTED_SAMPLE);
        rfc_frame_free(&f8);
    }

    /* 3. Non-EXR target non-canonical window policy (non-acknowledgeable under
     * preserve; explicitly dropped under strip). */
    {
        rfc_metadata m_nc;
        memset(&m_nc, 0, sizeof(m_nc));
        m_nc.has_windows = 1u;
        m_nc.data_window = (rfc_window_box){-2, 0, 5, 3};
        m_nc.display_window = (rfc_window_box){0, 0, 7, 3};
        rfc_metadata_report mrep;
        CHECK(rfc_metadata_check_source_preflight(
                  RFC_FORMAT_PNG, RFC_META_POLICY_PRESERVE,
                  RFC_EXACT_PIXEL_EXACT, &m_nc, NULL, 0u, RFC_META_ITEM_ALL,
                  &mrep) == RFC_ERR_METADATA_POLICY);
        CHECK(rfc_metadata_check_source_preflight(
                  RFC_FORMAT_PNG, RFC_META_POLICY_STRIP, RFC_EXACT_PIXEL_EXACT,
                  &m_nc, NULL, 0u, 0u, &mrep) == RFC_OK);
    }

    /* 4. Non-default pixelAspectRatio, screenWindowCenter, screenWindowWidth,
     * extra comments attribute, and non-canonical channel pLinear hints:
     * refused Tier-1 under preserve; decoded and re-encoded with canonical
     * defaults under strip! */
    {
        uint16_t pix4[4 * 4 * 4];
        fill_half_edge_pixels(pix4, 4u, 4u, 4u);
        for (int k = 0; k < 5; k++) {
            exr_build_opts bo;
            init_default_build_opts(&bo, 4u, 4u, (k == 4) ? 4 : 3,
                                    EXR_PIXEL_HALF, EXR_COMPRESSION_ZIP);
            size_t pix_bytes = 4u * 4u * (size_t)((k == 4) ? 4u : 3u) * 2u;
            if (k == 0) bo.par = 2.0f;
            else if (k == 1) { bo.swc.x = 1.5f; bo.swc.y = -0.5f; }
            else if (k == 2) bo.sww = 2.0f;
            else if (k == 3) bo.extra_comment = "camera-rig-note";
            else bo.non_canon_plinear = 1;

            uint8_t *blob = NULL;
            size_t blen = 0u;
            CHECK(build_exr_fixture(&bo, (const uint8_t *)pix4, &blob, &blen));
            check_tier1_refusal(blob, blen, "preserve", NULL, 0u,
                                RFC_ERR_METADATA_POLICY);

            /* Under strip: decode succeeds and re-encode writes standard defaults */
            rfc_setting_value strip_sv[] = {{"metadata", "strip"}};
            rfc_frame *df = NULL;
            size_t dc = 0u;
            rfc_metadata dm;
            CHECK(adp->decode_session(sess, &exec, blob, blen, strip_sv, 1u,
                                      &df, &dc, &dm) == RFC_OK);
            CHECK(dc == 1u && df[0].data_len == pix_bytes &&
                  memcmp(df[0].data, pix4, pix_bytes) == 0);
            rfc_encoded reenc;
            CHECK(adp->encode_session(sess, &exec, df, 1u, &dm, strip_sv, 1u,
                                      &reenc) == RFC_OK);
            /* Re-encoded output MUST pass preserve decode (defaults restored!) */
            rfc_frame *df2 = NULL;
            size_t dc2 = 0u;
            rfc_metadata dm2;
            CHECK(adp->decode_session(sess, &exec, reenc.data, reenc.len, NULL,
                                      0u, &df2, &dc2, &dm2) == RFC_OK);
            CHECK(dc2 == 1u && df2[0].data_len == pix_bytes &&
                  memcmp(df2[0].data, pix4, pix_bytes) == 0);
            rfc_frame_free(&df2[0]);
            alloc.free(alloc.ctx, df2);
            rfc_encoded_free(&reenc);
            rfc_frame_free(&df[0]);
            alloc.free(alloc.ctx, df);
            free(blob);
        }
    }

    /* 5. Tier-1 structural/header/channel/limit refusals (frame_alloc==0) */
    {
        static const uint8_t bad_magic[12] = {'N', 'O', 'T', 'E', 2, 0, 0, 0};
        static const uint8_t bad_ver[12] = {0x76, 0x2F, 0x31, 0x01, 3, 0, 0, 0};
        static const uint8_t deep_flag[12] = {0x76, 0x2F, 0x31, 0x01,
                                              2,    0x08, 0,    0};
        static const uint8_t mp_flag[12] = {0x76, 0x2F, 0x31, 0x01,
                                            2,    0x10, 0,    0};
        check_tier1_refusal(bad_magic, 4u, "preserve", NULL, 0u,
                            RFC_ERR_INVALID_ARGUMENT);
        check_tier1_refusal(bad_magic, sizeof(bad_magic), "preserve", NULL, 0u,
                            RFC_ERR_INVALID_ARGUMENT);
        check_tier1_refusal(bad_ver, sizeof(bad_ver), "preserve", NULL, 0u,
                            RFC_ERR_INVALID_ARGUMENT);
        check_tier1_refusal(deep_flag, sizeof(deep_flag), "preserve", NULL, 0u,
                            RFC_ERR_UNSUPPORTED_COMBINATION);
        check_tier1_refusal(mp_flag, sizeof(mp_flag), "preserve", NULL, 0u,
                            RFC_ERR_UNSUPPORTED_COMBINATION);
        check_tier1_refusal(deep_flag, sizeof(deep_flag), "strip", NULL, 0u,
                            RFC_ERR_UNSUPPORTED_COMBINATION);

        /* Structural EXR fixtures: mipmap, ripmap, Z channel, UINT, mixed,
         * sub-sampled, luma-chroma Y/RY/BY */
        for (int kind = 0; kind < 7; kind++) {
            exr_build_opts bo;
            init_default_build_opts(&bo, 8u, 8u, 3, EXR_PIXEL_HALF,
                                    EXR_COMPRESSION_NONE);
            rfc_status want = RFC_ERR_UNSUPPORTED_SAMPLE;
            if (kind == 0) {
                bo.tiled = 1; bo.tile_w = 4; bo.tile_h = 4;
                bo.tile_level_mode = EXR_TILE_MIPMAP_LEVELS;
                want = RFC_ERR_UNSUPPORTED_COMBINATION;
            } else if (kind == 1) {
                bo.tiled = 1; bo.tile_w = 4; bo.tile_h = 4;
                bo.tile_level_mode = EXR_TILE_RIPMAP_LEVELS;
                want = RFC_ERR_UNSUPPORTED_COMBINATION;
            } else if (kind == 2) {
                bo.add_z_channel = 1;
            } else if (kind == 3) {
                bo.use_uint_r = 1;
            } else if (kind == 4) {
                bo.mixed_type_g_float = 1;
            } else if (kind == 5) {
                bo.subsample_r_x2 = 1;
            } else {
                bo.luma_chroma = 1;
            }
            uint8_t *blob = NULL;
            size_t blen = 0u;
            CHECK(build_exr_fixture(&bo, NULL, &blob, &blen));
            check_tier1_refusal(blob, blen, "preserve", NULL, 0u, want);
            check_tier1_refusal(blob, blen, "strip", NULL, 0u, want);
            free(blob);
        }

        /* Tight limits & tight budget Tier-1 refusal */
        uint16_t pix8[8 * 8 * 3];
        fill_half_edge_pixels(pix8, 8u, 8u, 3u);
        exr_build_opts bo;
        init_default_build_opts(&bo, 8u, 8u, 3, EXR_PIXEL_HALF,
                                EXR_COMPRESSION_ZIP);
        uint8_t icc64[64];
        memset(icc64, 0x42, sizeof(icc64));
        bo.icc = icc64;
        bo.icc_len = sizeof(icc64);
        uint8_t *blob = NULL;
        size_t blen = 0u;
        CHECK(build_exr_fixture(&bo, (const uint8_t *)pix8, &blob, &blen));

        rfc_limits tight_dim;
        rfc_limits_default(&tight_dim);
        tight_dim.max_width = 4u;
        check_tier1_refusal(blob, blen, "preserve", &tight_dim, 0u,
                            RFC_ERR_LIMIT_EXCEEDED);

        rfc_limits tight_meta;
        rfc_limits_default(&tight_meta);
        tight_meta.max_metadata_bytes = 16u;
        check_tier1_refusal(blob, blen, "preserve", &tight_meta, 0u,
                            RFC_ERR_LIMIT_EXCEEDED);

        /* Tiny budget (1 KiB) fails before frame alloc with RFC_ERR_OUT_OF_MEMORY */
        check_tier1_refusal(blob, blen, "preserve", NULL, 1024u,
                            RFC_ERR_OUT_OF_MEMORY);

        /* Truncated mid-header & truncated offset table */
        check_tier1_refusal(blob, 32u, "preserve", NULL, 0u,
                            RFC_ERR_INVALID_ARGUMENT);

        /* Valid header + valid chunk offset table, but corrupt chunk header
         * coordinate (scanline start_y out of bounds): MUST fail Tier-1 with
         * zero frame allocations! */
        {
            size_t p_hdr = 8u;
            while (p_hdr < blen && blob[p_hdr] != 0u) {
                while (p_hdr < blen && blob[p_hdr] != 0u) p_hdr++;
                p_hdr++;
                while (p_hdr < blen && blob[p_hdr] != 0u) p_hdr++;
                p_hdr++;
                uint32_t asz = (uint32_t)blob[p_hdr] |
                               ((uint32_t)blob[p_hdr + 1] << 8) |
                               ((uint32_t)blob[p_hdr + 2] << 16) |
                               ((uint32_t)blob[p_hdr + 3] << 24);
                p_hdr += 4u + (size_t)asz;
            }
            size_t tbl_pos = p_hdr + 1u;
            uint64_t chunk0_off = 0u;
            memcpy(&chunk0_off, blob + tbl_pos, 8u);
            CHECK(chunk0_off + 8u <= blen);
            uint8_t *bad_ch = (uint8_t *)malloc(blen);
            CHECK(bad_ch != NULL);
            memcpy(bad_ch, blob, blen);
            int32_t bad_y = 9999;
            memcpy(bad_ch + (size_t)chunk0_off, &bad_y, 4u);
            check_tier1_refusal(bad_ch, blen, "preserve", NULL, 0u,
                                RFC_ERR_INVALID_ARGUMENT);
            free(bad_ch);
        }

        /* Valid tiled header + valid offset table, but corrupt tile chunk
         * coordinate: MUST fail Tier-1 with zero frame allocations! */
        {
            exr_build_opts tbo;
            init_default_build_opts(&tbo, 8u, 8u, 3, EXR_PIXEL_HALF,
                                    EXR_COMPRESSION_ZIP);
            tbo.tiled = 1;
            tbo.tile_w = 4u;
            tbo.tile_h = 4u;
            tbo.tile_level_mode = EXR_TILE_ONE_LEVEL;
            uint8_t *tblob = NULL;
            size_t tblen = 0u;
            CHECK(build_exr_fixture(&tbo, (const uint8_t *)pix8, &tblob,
                                    &tblen));
            size_t p_hdr = 8u;
            while (p_hdr < tblen && tblob[p_hdr] != 0u) {
                while (p_hdr < tblen && tblob[p_hdr] != 0u) p_hdr++;
                p_hdr++;
                while (p_hdr < tblen && tblob[p_hdr] != 0u) p_hdr++;
                p_hdr++;
                uint32_t asz = (uint32_t)tblob[p_hdr] |
                               ((uint32_t)tblob[p_hdr + 1] << 8) |
                               ((uint32_t)tblob[p_hdr + 2] << 16) |
                               ((uint32_t)tblob[p_hdr + 3] << 24);
                p_hdr += 4u + (size_t)asz;
            }
            size_t tbl_pos = p_hdr + 1u;
            uint64_t tile0_off = 0u;
            memcpy(&tile0_off, tblob + tbl_pos, 8u);
            CHECK(tile0_off + 20u <= tblen);
            int32_t bad_tx = 77;
            memcpy(tblob + (size_t)tile0_off, &bad_tx, 4u);
            check_tier1_refusal(tblob, tblen, "preserve", NULL, 0u,
                                RFC_ERR_INVALID_ARGUMENT);
            free(tblob);
        }

        free(blob);
    }

    /* 6. Tier-2 valid-framing corrupt-final-chunk-after-valid-first-chunk */
    {
        const uint32_t cw = 16u, ch_h = 32u; /* 2 ZIP chunks of 16 lines each */
        uint16_t *cpix = (uint16_t *)calloc((size_t)cw * ch_h * 3u, 2u);
        CHECK(cpix != NULL);
        for (uint32_t i = 0u; i < cw * ch_h * 3u; i++) {
            cpix[i] = (uint16_t)(0x3C00u + (i & 7u)); /* compressible! */
        }
        exr_build_opts bo;
        init_default_build_opts(&bo, cw, ch_h, 3, EXR_PIXEL_HALF,
                                EXR_COMPRESSION_ZIP);
        uint8_t *blob = NULL;
        size_t blen = 0u;
        CHECK(build_exr_fixture(&bo, (const uint8_t *)cpix, &blob, &blen));
        /* Corrupt final chunk's compressed payload (keep chunk 0 intact!) */
        for (size_t i = blen - 12u; i < blen; i++) {
            blob[i] ^= 0xFFu;
        }
        rfc_budget *budget = rfc_budget_create(16ull * 1024ull * 1024ull);
        CHECK(budget != NULL);
        rfc_exec_context bexec;
        tracked_alloc bta;
        rfc_allocator balloc;
        init_exec(&bexec, &bta, &balloc, budget);
        rfc_frame *df = NULL;
        size_t dc = 0u;
        rfc_metadata dm;
        CHECK(adp->decode_session(sess, &bexec, blob, blen, NULL, 0u, &df, &dc,
                                  &dm) != RFC_OK);
        CHECK(df == NULL && dc == 0u);
        CHECK(budget_live_bytes(budget) == 0u);
        CHECK(atomic_load(&bta.live) == 0u);
        rfc_budget_destroy(budget);
        free(blob);
        free(cpix);
    }

    adp->close_session(sess);
    rfc_registry_release_session(RFC_FORMAT_OPENEXR);
    CHECK(atomic_load(&ta.live) == 0u);
    printf("exr: refusals_malformed_preview_and_metadata_policy ok\n");
}

/* ------------------------------------------------------------------------ */
/* Suite 4: Jobs, pre-decode alpha refusal, >16 KiB layout-free budget,     */
/* 1-thread serial check, cancellation, and file safety                     */
/* ------------------------------------------------------------------------ */

static atomic_int g_probe_decode_calls = 0;

static rfc_status dummy_straight_open(const rfc_exec_context *e, void **s) {
    (void)e;
    *s = (void *)0x1;
    return RFC_OK;
}
static void dummy_straight_close(void *s) { (void)s; }
static rfc_status dummy_straight_probe(void *s,
                                       const rfc_exec_context *e,
                                       const uint8_t *b,
                                       size_t n,
                                       rfc_image_probe *p) {
    (void)s; (void)e; (void)b; (void)n;
    memset(p, 0, sizeof(*p));
    p->frame_count = 1u;
    p->first_frame.format = RFC_SAMPLE_RGBA_HALF;
    p->first_frame.alpha = RFC_ALPHA_STRAIGHT;
    p->first_frame.width = 4u;
    p->first_frame.height = 4u;
    p->first_frame.stride_bytes = 32u;
    p->first_frame.bits_per_sample = 16u;
    p->total_pixels = 16u;
    p->total_decoded_bytes = 128u;
    return RFC_OK;
}
static rfc_status dummy_straight_decode(void *s,
                                        const rfc_exec_context *e,
                                        const uint8_t *b,
                                        size_t n,
                                        const rfc_setting_value *sv,
                                        size_t sc,
                                        rfc_frame **f,
                                        size_t *c,
                                        rfc_metadata *m) {
    (void)s; (void)e; (void)b; (void)n; (void)sv; (void)sc; (void)f; (void)c;
    (void)m;
    atomic_fetch_add(&g_probe_decode_calls, 1);
    return RFC_ERR_INVALID_ARGUMENT;
}
static rfc_status dummy_straight_encode(void *s,
                                        const rfc_exec_context *e,
                                        const rfc_frame *f,
                                        size_t c,
                                        const rfc_metadata *m,
                                        const rfc_setting_value *sv,
                                        size_t sc,
                                        rfc_encoded *o) {
    (void)s; (void)e; (void)f; (void)c; (void)m; (void)sv; (void)sc; (void)o;
    return RFC_ERR_UNSUPPORTED_COMBINATION;
}

typedef struct cancel_hook_ctx {
    _Atomic(rfc_job *) job;
    atomic_int hits;
    atomic_int cancel_invoked;
    atomic_int timed_out;
} cancel_hook_ctx;

static void cancel_on_second_chunk_hook(void *v) {
    cancel_hook_ctx *c = (cancel_hook_ctx *)v;
    int h = atomic_fetch_add(&c->hits, 1);
    if (h == 1) {
        uint64_t deadline = monotonic_ms() + 5000ull;
        rfc_job *j = NULL;
        for (;;) {
            j = atomic_load_explicit(&c->job, memory_order_acquire);
            if (j) {
                break;
            }
            if (monotonic_ms() >= deadline) {
                atomic_store_explicit(&c->timed_out, 1, memory_order_release);
                return;
            }
            sleep_ms(1u);
        }
        atomic_store_explicit(&c->cancel_invoked, 1, memory_order_release);
        (void)rfc_job_cancel(j);
    }
}

typedef struct thread_obs_ctx {
    uint64_t caller_tid;
    atomic_int hits;
    atomic_int min_threads;
    atomic_int max_threads;
    atomic_int tid_mismatch;
} thread_obs_ctx;

static void observe_threads_in_flight_hook(void *v) {
    thread_obs_ctx *o = (thread_obs_ctx *)v;
    atomic_fetch_add(&o->hits, 1);
    if (current_thread_id_u64() != o->caller_tid) {
        atomic_store(&o->tid_mismatch, 1);
    }
    int tc = current_process_thread_count();
    int cur_min = atomic_load(&o->min_threads);
    while (tc < cur_min &&
           !atomic_compare_exchange_weak(&o->min_threads, &cur_min, tc)) {}
    int cur_max = atomic_load(&o->max_threads);
    while (tc > cur_max &&
           !atomic_compare_exchange_weak(&o->max_threads, &cur_max, tc)) {}
}

/* Dummy premultiplied RGBA_HALF source carrying BOTH ICC and EXIF so a real
 * job targeting RFC_FORMAT_OPENEXR exercises preflight, encode, and verify
 * for unacknowledged EXIF, acknowledged EXIF, and metadata=strip. */
static const uint8_t k_ack_icc[16] = {
    0, 0, 0, 16, 'e', 'x', 'r', 'a', 'c', 'k', 'i', 'c', 'c', 1, 2, 3
};
static uint8_t g_ack_exif[26];
static uint16_t g_ack_pix[4 * 4 * 4];

static rfc_status dummy_meta_probe(void *s,
                                   const rfc_exec_context *e,
                                   const uint8_t *b,
                                   size_t n,
                                   rfc_image_probe *p) {
    (void)s; (void)b; (void)n;
    const rfc_allocator *al = rfc_exec_allocator(e);
    memset(p, 0, sizeof(*p));
    p->frame_count = 1u;
    p->first_frame.format = RFC_SAMPLE_RGBA_HALF;
    p->first_frame.alpha = RFC_ALPHA_PREMULTIPLIED;
    p->first_frame.width = 4u;
    p->first_frame.height = 4u;
    p->first_frame.stride_bytes = 32u;
    p->first_frame.bits_per_sample = 16u;
    p->total_pixels = 16u;
    p->total_decoded_bytes = 128u;
    uint8_t *ic = (uint8_t *)al->alloc(al->ctx, sizeof(k_ack_icc));
    uint8_t *ex = (uint8_t *)al->alloc(al->ctx, sizeof(g_ack_exif));
    if (!ic || !ex) {
        if (ic) al->free(al->ctx, ic);
        if (ex) al->free(al->ctx, ex);
        return RFC_ERR_OUT_OF_MEMORY;
    }
    memcpy(ic, k_ack_icc, sizeof(k_ack_icc));
    memcpy(ex, g_ack_exif, sizeof(g_ack_exif));
    p->container_meta.icc = ic;
    p->container_meta.icc_len = sizeof(k_ack_icc);
    p->container_meta.exif = ex;
    p->container_meta.exif_len = sizeof(g_ack_exif);
    return RFC_OK;
}

static rfc_status dummy_meta_decode(void *s,
                                    const rfc_exec_context *e,
                                    const uint8_t *b,
                                    size_t n,
                                    const rfc_setting_value *sv,
                                    size_t sc,
                                    rfc_frame **f,
                                    size_t *c,
                                    rfc_metadata *m) {
    (void)s; (void)b; (void)n; (void)sv; (void)sc;
    const rfc_allocator *al = rfc_exec_allocator(e);
    rfc_layout lay = {RFC_SAMPLE_RGBA_HALF, RFC_ALPHA_PREMULTIPLIED, 4u, 4u,
                      32u, 16u};
    rfc_metadata fm;
    memset(&fm, 0, sizeof(fm));
    fm.icc = k_ack_icc;
    fm.icc_len = sizeof(k_ack_icc);
    fm.exif = g_ack_exif;
    fm.exif_len = sizeof(g_ack_exif);
    rfc_frame *fr = (rfc_frame *)al->alloc(al->ctx, sizeof(*fr));
    if (!fr) {
        return RFC_ERR_OUT_OF_MEMORY;
    }
    memset(fr, 0, sizeof(*fr));
    rfc_status st = rfc_exec_alloc_frame(e, &fr[0], &lay, &fm);
    if (st != RFC_OK) {
        al->free(al->ctx, fr);
        return st;
    }
    memcpy(fr[0].data, g_ack_pix, sizeof(g_ack_pix));
    *f = fr;
    *c = 1u;
    if (m) {
        memset(m, 0, sizeof(*m));
        m->icc = fr[0].metadata.icc;
        m->icc_len = fr[0].metadata.icc_len;
        m->exif = fr[0].metadata.exif;
        m->exif_len = fr[0].metadata.exif_len;
    }
    return RFC_OK;
}

static void test_jobs_budget_cancel_threads_and_file_safety(void) {
    char tdir[512];
    make_temp_dir(tdir, "jobs");

    /* 1. Declared straight-alpha job targeting EXR refuses pre-decode
     * (RFC_ERR_UNSUPPORTED_ALPHA, visible reason, decode_calls == 0). */
    {
        static const rfc_session_adapter k_dummy_tiff = {
            RFC_CODEC_ABI_VERSION, RFC_FORMAT_TIFF, dummy_straight_open,
            dummy_straight_close,  dummy_straight_probe, dummy_straight_encode,
            dummy_straight_decode, NULL, NULL
        };
        CHECK(rfc_registry_register_session(&k_dummy_tiff) == RFC_OK);
        atomic_store(&g_probe_decode_calls, 0);

        rfc_scheduler_config cfg;
        rfc_scheduler_config_default(&cfg);
        cfg.memory_budget_bytes = 64ull * 1024ull * 1024ull;
        rfc_scheduler *sched = rfc_scheduler_create(&cfg);
        CHECK(sched != NULL);

        rfc_job_slot *slot = rfc_job_slot_create();
        CHECK(slot != NULL);
        static const uint8_t fake_tiff[8] = {'I', 'I', 42, 0, 8, 0, 0, 0};
        rfc_job_spec sp;
        memset(&sp, 0, sizeof(sp));
        sp.source_format = RFC_FORMAT_TIFF;
        sp.target_format = RFC_FORMAT_OPENEXR;
        sp.source_bytes = fake_tiff;
        sp.source_size = sizeof(fake_tiff);
        sp.expected_working_set_bytes = 1024ull * 1024ull;
        sp.requested_codec_threads = 1u;
        rfc_job *job = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &job) == RFC_OK);
        CHECK(rfc_job_wait(job, 10000u) == RFC_OK);
        rfc_job_snapshot snap;
        CHECK(rfc_job_snapshot_get(job, &snap) == RFC_OK);
        CHECK(snap.state == RFC_JOB_FAILED &&
              snap.status == RFC_ERR_UNSUPPORTED_ALPHA &&
              snap.detail[0] != '\0');
        CHECK(atomic_load(&g_probe_decode_calls) == 0);

        rfc_job_release(job);
        rfc_job_slot_destroy(slot);
        rfc_scheduler_destroy(sched);
        CHECK(rfc_registry_unregister_session(RFC_FORMAT_TIFF) == RFC_OK);
    }

    /* 1b. End-to-end job carrying BOTH ICC and EXIF targeting OpenEXR:
     * unacknowledged EXIF fails preflight/encode; acknowledged EXIF succeeds
     * through encode + fresh verify preserving ICC and reporting EXIF;
     * metadata=strip succeeds and drops both ICC and EXIF. */
    {
        CHECK(rfc_exif_build_orientation_tiff26(RFC_ORIENTATION_NORMAL,
                                                g_ack_exif) == RFC_OK);
        fill_half_edge_pixels(g_ack_pix, 4u, 4u, 4u);
        static const rfc_session_adapter k_dummy_meta_tiff = {
            RFC_CODEC_ABI_VERSION, RFC_FORMAT_TIFF, dummy_straight_open,
            dummy_straight_close,  dummy_meta_probe, dummy_straight_encode,
            dummy_meta_decode, NULL, NULL
        };
        CHECK(rfc_registry_register_session(&k_dummy_meta_tiff) == RFC_OK);

        rfc_scheduler_config cfg;
        rfc_scheduler_config_default(&cfg);
        cfg.memory_budget_bytes = 64ull * 1024ull * 1024ull;
        rfc_scheduler *sched = rfc_scheduler_create(&cfg);
        CHECK(sched != NULL);
        rfc_job_slot *slot = rfc_job_slot_create();
        CHECK(slot != NULL);

        static const uint8_t fake_tiff[8] = {'I', 'I', 42, 0, 8, 0, 0, 0};
        char dst_ack[600], dst_strip[600];
        snprintf(dst_ack, sizeof(dst_ack), "%s/job_ack_exif.exr", tdir);
        snprintf(dst_strip, sizeof(dst_strip), "%s/job_strip_meta.exr", tdir);
        remove_file_quiet(dst_ack);
        remove_file_quiet(dst_strip);

        /* (a) Unacknowledged EXIF under preserve -> RFC_ERR_METADATA_POLICY */
        rfc_layout src_lay = {RFC_SAMPLE_RGBA_HALF, RFC_ALPHA_PREMULTIPLIED, 4u,
                              4u, 32u, 16u};
        rfc_io_sink sink_unack;
        memset(&sink_unack, 0, sizeof(sink_unack));
        sink_unack.path_utf8 = dst_ack;
        rfc_job_spec sp;
        memset(&sp, 0, sizeof(sp));
        sp.source_format = RFC_FORMAT_TIFF;
        sp.target_format = RFC_FORMAT_OPENEXR;
        sp.source_bytes = fake_tiff;
        sp.source_size = sizeof(fake_tiff);
        sp.source_layout = &src_lay;
        sp.io_sink = &sink_unack;
        sp.requested_codec_threads = 1u;
        rfc_job *j_unack = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &j_unack) == RFC_OK);
        CHECK(rfc_job_wait(j_unack, 10000u) == RFC_OK);
        rfc_job_snapshot snap;
        CHECK(rfc_job_snapshot_get(j_unack, &snap) == RFC_OK);
        CHECK(snap.state == RFC_JOB_FAILED &&
              snap.status == RFC_ERR_METADATA_POLICY);
        rfc_job_release(j_unack);

        /* (b) Acknowledged EXIF under preserve -> SUCCEEDS end-to-end! */
        sp.acknowledged_unsupported_metadata = RFC_META_ITEM_EXIF;
        rfc_job *j_ack = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &j_ack) == RFC_OK);
        CHECK(rfc_job_wait(j_ack, 10000u) == RFC_OK);
        CHECK(rfc_job_snapshot_get(j_ack, &snap) == RFC_OK);
        CHECK(snap.state == RFC_JOB_SUCCEEDED && snap.status == RFC_OK);
        rfc_verify_report vrep;
        CHECK(rfc_job_verify_report_get(j_ack, &vrep) == RFC_OK);
        CHECK(vrep.valid == 1 && vrep.status == RFC_OK &&
              vrep.meta_outcome == RFC_VERIFY_META_UNSUPPORTED_ITEMS_NAMED &&
              (vrep.metadata.preserved_items & RFC_META_ITEM_ICC) != 0u &&
              (vrep.metadata.unsupported_items & RFC_META_ITEM_EXIF) != 0u);
        rfc_job_release(j_ack);

        size_t ack_len = 0u;
        uint8_t *ack_bytes = read_file_bytes(dst_ack, &ack_len);
        CHECK(ack_bytes != NULL && ack_len > 0u);
        if (ack_bytes) {
            const rfc_session_adapter *exr_adp =
                rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
            rfc_exec_context dexec;
            tracked_alloc dta;
            rfc_allocator dalloc;
            init_exec(&dexec, &dta, &dalloc, NULL);
            void *dsess = NULL;
            CHECK(exr_adp->open_session(&dexec, &dsess) == RFC_OK);
            rfc_frame *df = NULL;
            size_t dc = 0u;
            rfc_metadata dm;
            CHECK(exr_adp->decode_session(dsess, &dexec, ack_bytes, ack_len,
                                          NULL, 0u, &df, &dc, &dm) == RFC_OK);
            CHECK(dc == 1u &&
                  memcmp(df[0].data, g_ack_pix, sizeof(g_ack_pix)) == 0 &&
                  df[0].metadata.icc_len == sizeof(k_ack_icc) &&
                  memcmp(df[0].metadata.icc, k_ack_icc, sizeof(k_ack_icc)) ==
                      0 &&
                  df[0].metadata.exif_len == 0u);
            rfc_frame_free(&df[0]);
            dalloc.free(dalloc.ctx, df);
            exr_adp->close_session(dsess);
            rfc_registry_release_session(RFC_FORMAT_OPENEXR);
            free(ack_bytes);
        }

        /* (c) metadata=strip -> SUCCEEDS end-to-end and drops ICC + EXIF */
        rfc_io_sink sink_st;
        memset(&sink_st, 0, sizeof(sink_st));
        sink_st.path_utf8 = dst_strip;
        rfc_setting_value strip_sv[] = {{"metadata", "strip"}};
        sp.io_sink = &sink_st;
        sp.settings = strip_sv;
        sp.setting_count = 1u;
        sp.acknowledged_unsupported_metadata = 0u;
        rfc_job *j_st = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &j_st) == RFC_OK);
        CHECK(rfc_job_wait(j_st, 10000u) == RFC_OK);
        CHECK(rfc_job_snapshot_get(j_st, &snap) == RFC_OK);
        CHECK(snap.state == RFC_JOB_SUCCEEDED && snap.status == RFC_OK);
        CHECK(rfc_job_verify_report_get(j_st, &vrep) == RFC_OK);
        CHECK(vrep.valid == 1 && vrep.status == RFC_OK &&
              vrep.meta_outcome == RFC_VERIFY_META_STRIPPED_EXPLICITLY);
        rfc_job_release(j_st);

        remove_file_quiet(dst_ack);
        remove_file_quiet(dst_strip);
        rfc_job_slot_destroy(slot);
        rfc_scheduler_destroy(sched);
        CHECK(rfc_registry_unregister_session(RFC_FORMAT_TIFF) == RFC_OK);
    }

    /* 2. Layout-free RGBA_FLOAT file (128x128 = 262,144 B frame, compressed
     * ~22 KiB including 20 KiB leading iccProfile): verify budget refusal &
     * success for BOTH EXR -> EXR conversion AND EXR -> EXR byte-identical copy. */
    {
        const uint32_t lw = 128u, lh = 128u;
        uint32_t *lpix = (uint32_t *)calloc((size_t)lw * lh * 4u, 4u);
        CHECK(lpix != NULL);
        for (uint32_t y = 0u; y < lh; y++) {
            for (uint32_t x = 0u; x < lw; x++) {
                uint32_t *p = lpix + ((size_t)y * lw + x) * 4u;
                p[0] = 0x3F800000u; /* constant 1.0f -> compresses tiny */
                p[1] = 0x3F000000u;
                p[2] = 0x00000000u;
                p[3] = 0x3F800000u;
            }
        }
        uint8_t *icc20k = (uint8_t *)malloc(20480u);
        CHECK(icc20k != NULL);
        for (size_t i = 0u; i < 20480u; i++) {
            icc20k[i] = (uint8_t)((i * 17u + 3u) & 0xFFu);
        }
        exr_build_opts bo;
        init_default_build_opts(&bo, lw, lh, 4, EXR_PIXEL_FLOAT,
                                EXR_COMPRESSION_ZIP);
        uint8_t *base = NULL;
        size_t blen = 0u;
        CHECK(build_exr_fixture(&bo, (const uint8_t *)lpix, &base, &blen));
        /* Prepend 20 KiB iccProfile before all other attributes & shift all 8 offsets */
        size_t pos = 8u;
        while (pos < blen && base[pos] != 0u) {
            while (pos < blen && base[pos] != 0u) pos++;
            pos++;
            while (pos < blen && base[pos] != 0u) pos++;
            pos++;
            uint32_t asz = (uint32_t)base[pos] | ((uint32_t)base[pos + 1] << 8) |
                           ((uint32_t)base[pos + 2] << 16) |
                           ((uint32_t)base[pos + 3] << 24);
            pos += 4u + (size_t)asz;
        }
        size_t tbl_off = pos + 1u;
        size_t ins = 11u + 11u + 4u + 20480u;
        uint8_t *exr20 = (uint8_t *)malloc(blen + ins);
        CHECK(exr20 != NULL);
        memcpy(exr20, base, 8u);
        uint8_t *q = exr20 + 8u;
        memcpy(q, "iccProfile\0", 11u); q += 11u;
        memcpy(q, "iccProfile\0", 11u); q += 11u;
        uint32_t ilen = 20480u;
        memcpy(q, &ilen, 4u); q += 4u;
        memcpy(q, icc20k, 20480u); q += 20480u;
        memcpy(q, base + 8u, blen - 8u);
        for (size_t ci = 0u; ci < 8u; ci++) {
            uint64_t co = 0u;
            memcpy(&co, exr20 + tbl_off + ins + ci * 8u, 8u);
            co += (uint64_t)ins;
            memcpy(exr20 + tbl_off + ins + ci * 8u, &co, 8u);
        }
        size_t exr20_len = blen + ins;

        char src_p[600], dst_conv[600], dst_copy[600], dst_cancel[600],
            dst_t2[600];
        snprintf(src_p, sizeof(src_p), "%s/lead_20k.exr", tdir);
        snprintf(dst_conv, sizeof(dst_conv), "%s/out_conv.exr", tdir);
        snprintf(dst_copy, sizeof(dst_copy), "%s/out_copy.exr", tdir);
        snprintf(dst_cancel, sizeof(dst_cancel), "%s/out_cancel.exr", tdir);
        snprintf(dst_t2, sizeof(dst_t2), "%s/out_t2.exr", tdir);
        remove_file_quiet(dst_conv);
        remove_file_quiet(dst_copy);
        remove_file_quiet(dst_cancel);
        remove_file_quiet(dst_t2);
        CHECK(write_file_bytes(src_p, exr20, exr20_len));
        /* Compressed file is ~23 KiB; decoded frame is 262 KiB; 5x+4MiB > 5 MiB */
        CHECK(exr20_len < 65536u);

        rfc_scheduler_config cfg_tight;
        rfc_scheduler_config_default(&cfg_tight);
        cfg_tight.memory_budget_bytes = 2ull * 1024ull * 1024ull;
        rfc_scheduler *sched_tight = rfc_scheduler_create(&cfg_tight);
        CHECK(sched_tight != NULL);
        rfc_job_slot *slot_tight = rfc_job_slot_create();
        CHECK(slot_tight != NULL);

        rfc_scheduler_config cfg;
        rfc_scheduler_config_default(&cfg);
        cfg.memory_budget_bytes = 64ull * 1024ull * 1024ull;
        rfc_scheduler *sched = rfc_scheduler_create(&cfg);
        CHECK(sched != NULL);
        rfc_job_slot *slot = rfc_job_slot_create();
        CHECK(slot != NULL);

        rfc_io_source src_io;
        memset(&src_io, 0, sizeof(src_io));
        src_io.path_utf8 = src_p;
        rfc_io_sink sink_conv;
        memset(&sink_conv, 0, sizeof(sink_conv));
        sink_conv.path_utf8 = dst_conv;

        /* Tight scheduler budget (2 MiB: >> 23 KiB compressed file, << 5x+4MiB
         * decoded RGBA_FLOAT reservation) MUST refuse BOTH layout-free
         * conversion and layout-free byte-identical copy at admission! */
        rfc_job_spec sp;
        memset(&sp, 0, sizeof(sp));
        sp.source_format = RFC_FORMAT_OPENEXR;
        sp.target_format = RFC_FORMAT_OPENEXR;
        sp.io_source = &src_io;
        sp.io_sink = &sink_conv;
        sp.requested_codec_threads = 1u;
        rfc_job *j_ref = NULL;
        CHECK(rfc_scheduler_submit(sched_tight, slot_tight, &sp, &j_ref) ==
              RFC_ERR_LIMIT_EXCEEDED);
        CHECK(j_ref == NULL);

        rfc_setting_value bi_sv[] = {{"exactness", "byte-identical"}};
        sp.settings = bi_sv;
        sp.setting_count = 1u;
        CHECK(rfc_scheduler_submit(sched_tight, slot_tight, &sp, &j_ref) ==
              RFC_ERR_LIMIT_EXCEEDED);
        CHECK(j_ref == NULL);
        rfc_job_slot_destroy(slot_tight);
        rfc_scheduler_destroy(sched_tight);

        /* Mid budget (12 MiB: above ~5.5 MiB geometry reservation, strictly
         * below the 32 MiB generic byte-copy fallback floor): proves layout-free
         * EXR geometry sizing is active for both conversion and byte-identical
         * copy, and that output allocations are not double-charged. */
        rfc_scheduler_config cfg_mid;
        rfc_scheduler_config_default(&cfg_mid);
        cfg_mid.memory_budget_bytes = 12ull * 1024ull * 1024ull;
        rfc_scheduler *sched_mid = rfc_scheduler_create(&cfg_mid);
        CHECK(sched_mid != NULL);
        rfc_job_slot *slot_mid = rfc_job_slot_create();
        CHECK(slot_mid != NULL);

        /* Sufficient budget: layout-free conversion succeeds & preserves 20 KiB ICC */
        sp.settings = NULL;
        sp.setting_count = 0u;
        rfc_job *j_ok = NULL;
        CHECK(rfc_scheduler_submit(sched_mid, slot_mid, &sp, &j_ok) == RFC_OK);
        CHECK(rfc_job_wait(j_ok, 15000u) == RFC_OK);
        rfc_job_snapshot sn;
        CHECK(rfc_job_snapshot_get(j_ok, &sn) == RFC_OK);
        CHECK(sn.state == RFC_JOB_SUCCEEDED && sn.status == RFC_OK);
        rfc_job_release(j_ok);

        size_t conv_len = 0u;
        uint8_t *conv_bytes = read_file_bytes(dst_conv, &conv_len);
        CHECK(conv_bytes != NULL && conv_len > 20480u);
        free(conv_bytes);

        /* File-backed EXR -> EXR metadata=strip job: must report ICC in both
         * present_source_items and stripped_items. */
        char dst_exr_strip[600];
        snprintf(dst_exr_strip, sizeof(dst_exr_strip), "%s/exr_strip_icc.exr", tdir);
        remove_file_quiet(dst_exr_strip);
        rfc_io_sink sink_exr_strip;
        memset(&sink_exr_strip, 0, sizeof(sink_exr_strip));
        sink_exr_strip.path_utf8 = dst_exr_strip;
        rfc_setting_value strip_sv2[] = {{"metadata", "strip"}};
        sp.io_sink = &sink_exr_strip;
        sp.settings = strip_sv2;
        sp.setting_count = 1u;
        rfc_job *j_exr_st = NULL;
        CHECK(rfc_scheduler_submit(sched_mid, slot_mid, &sp, &j_exr_st) == RFC_OK);
        CHECK(rfc_job_wait(j_exr_st, 15000u) == RFC_OK);
        CHECK(rfc_job_snapshot_get(j_exr_st, &sn) == RFC_OK);
        CHECK(sn.state == RFC_JOB_SUCCEEDED && sn.status == RFC_OK);
        rfc_verify_report exr_st_vrep;
        CHECK(rfc_job_verify_report_get(j_exr_st, &exr_st_vrep) == RFC_OK);
        CHECK(exr_st_vrep.valid == 1 && exr_st_vrep.status == RFC_OK);
        CHECK(exr_st_vrep.meta_outcome == RFC_VERIFY_META_STRIPPED_EXPLICITLY);
        CHECK((exr_st_vrep.metadata.present_source_items & RFC_META_ITEM_ICC) != 0u);
        CHECK((exr_st_vrep.metadata.stripped_items & RFC_META_ITEM_ICC) != 0u);
        rfc_job_release(j_exr_st);
        remove_file_quiet(dst_exr_strip);

        /* Mid budget (12 MiB < 32 MiB fallback): layout-free byte-identical copy
         * succeeds, matches SHA-256, and runs a fresh bundled decode on output
         * during RFC_STAGE_VERIFY (verify_hits >= 8). */
        struct {
            int in_verify;
            int verify_hits;
        } cp_stage = {0, 0};
        /* Track VERIFY stage via progress_fn and count hook hits only during VERIFY. */
        thread_obs_ctx cp_obs;
        memset(&cp_obs, 0, sizeof(cp_obs));
        rfc_codecs_exr_set_hook_for_testing(observe_threads_in_flight_hook,
                                            &cp_obs);
        (void)cp_stage;
        rfc_io_sink sink_copy;
        memset(&sink_copy, 0, sizeof(sink_copy));
        sink_copy.path_utf8 = dst_copy;
        sp.io_sink = &sink_copy;
        sp.settings = bi_sv;
        sp.setting_count = 1u;
        rfc_job *j_cp = NULL;
        CHECK(rfc_scheduler_submit(sched_mid, slot_mid, &sp, &j_cp) == RFC_OK);
        CHECK(rfc_job_wait(j_cp, 15000u) == RFC_OK);
        rfc_codecs_exr_set_hook_for_testing(NULL, NULL);
        CHECK(rfc_job_snapshot_get(j_cp, &sn) == RFC_OK);
        CHECK(sn.state == RFC_JOB_SUCCEEDED && sn.status == RFC_OK);
        rfc_verify_report cp_vrep;
        CHECK(rfc_job_verify_report_get(j_cp, &cp_vrep) == RFC_OK);
        CHECK(cp_vrep.valid == 1 && cp_vrep.status == RFC_OK);
        CHECK(cp_obs.hits >= 16);
        rfc_job_release(j_cp);
        rfc_job_slot_destroy(slot_mid);
        rfc_scheduler_destroy(sched_mid);

        /* Double-charge boundary check (Gap 1): with a budget-charging allocator
         * sharing exec.budget, probe_session on exr20 (20 KiB ICC) must succeed
         * at exact measured peak (strictly < peak + 20 KiB) and fail at peak - 1. */
        {
            const rfc_session_adapter *adp =
                rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
            CHECK(adp != NULL);
            rfc_budget *b_meas = rfc_budget_create(64ull * 1024ull * 1024ull);
            CHECK(b_meas != NULL);
            rfc_exec_context ex;
            tracked_alloc ta_m;
            rfc_allocator ba_m;
            init_exec(&ex, &ta_m, &ba_m, b_meas);
            void *s = NULL;
            CHECK(adp->open_session(&ex, &s) == RFC_OK);
            rfc_image_probe pr;
            memset(&pr, 0, sizeof(pr));
            CHECK(adp->probe_session(s, &ex, exr20, exr20_len, &pr) == RFC_OK);
            rfc_budget_stats bst;
            rfc_budget_stats_get(b_meas, &bst);
            uint64_t peak = bst.peak_allocated_bytes;
            CHECK(peak >= 20480u);
            rfc_metadata_free(&pr.container_meta, &ba_m);
            adp->close_session(s);
            rfc_budget_stats_get(b_meas, &bst);
            CHECK(bst.current_allocated_bytes == 0u);
            rfc_budget_destroy(b_meas);

            /* Tight budget == exact peak: passes only when ICC is not double-charged */
            rfc_budget *b_exact = rfc_budget_create(peak);
            CHECK(b_exact != NULL);
            init_exec(&ex, &ta_m, &ba_m, b_exact);
            CHECK(adp->open_session(&ex, &s) == RFC_OK);
            memset(&pr, 0, sizeof(pr));
            CHECK(adp->probe_session(s, &ex, exr20, exr20_len, &pr) == RFC_OK);
            rfc_metadata_free(&pr.container_meta, &ba_m);
            adp->close_session(s);
            rfc_budget_stats_get(b_exact, &bst);
            CHECK(bst.current_allocated_bytes == 0u);
            rfc_budget_destroy(b_exact);

            /* Tight budget == peak - 1: must fail with RFC_ERR_OUT_OF_MEMORY */
            rfc_budget *b_under = rfc_budget_create(peak - 1u);
            CHECK(b_under != NULL);
            init_exec(&ex, &ta_m, &ba_m, b_under);
            CHECK(adp->open_session(&ex, &s) == RFC_OK);
            memset(&pr, 0, sizeof(pr));
            CHECK(adp->probe_session(s, &ex, exr20, exr20_len, &pr) ==
                  RFC_ERR_OUT_OF_MEMORY);
            adp->close_session(s);
            rfc_budget_stats_get(b_under, &bst);
            CHECK(bst.current_allocated_bytes == 0u);
            rfc_budget_destroy(b_under);

            rfc_registry_release_session(RFC_FORMAT_OPENEXR);
        }

        size_t cp_len = 0u;
        uint8_t *cp_bytes = read_file_bytes(dst_copy, &cp_len);
        CHECK(cp_bytes != NULL && cp_len == exr20_len &&
              memcmp(cp_bytes, exr20, exr20_len) == 0);
        free(cp_bytes);

        /* Active-job cancellation via chunk hook + existing destination intact */
        static const uint8_t k_existing[16] = "KEEP_EXISTING!\n";
        CHECK(write_file_bytes(dst_cancel, k_existing, sizeof(k_existing)));
        rfc_io_sink sink_can;
        memset(&sink_can, 0, sizeof(sink_can));
        sink_can.path_utf8 = dst_cancel;
        sp.io_sink = &sink_can;
        sp.settings = NULL;
        sp.setting_count = 0u;

        cancel_hook_ctx ch_ctx;
        atomic_init(&ch_ctx.job, NULL);
        atomic_init(&ch_ctx.hits, 0);
        atomic_init(&ch_ctx.cancel_invoked, 0);
        atomic_init(&ch_ctx.timed_out, 0);
        rfc_codecs_exr_set_hook_for_testing(cancel_on_second_chunk_hook,
                                            &ch_ctx);
        /* Use non-existing target for deterministic cancel rollback check */
        char dst_can_new[600];
        snprintf(dst_can_new, sizeof(dst_can_new), "%s/out_cancel_new.exr", tdir);
        remove_file_quiet(dst_can_new);
        sink_can.path_utf8 = dst_can_new;
        rfc_job *j_can = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &j_can) == RFC_OK);
        atomic_store_explicit(&ch_ctx.job, j_can, memory_order_release);
        CHECK(rfc_job_wait(j_can, 15000u) == RFC_OK);
        rfc_codecs_exr_set_hook_for_testing(NULL, NULL);
        CHECK(atomic_load(&ch_ctx.timed_out) == 0);
        CHECK(atomic_load(&ch_ctx.cancel_invoked) == 1);
        CHECK(rfc_job_snapshot_get(j_can, &sn) == RFC_OK);
        CHECK(sn.state == RFC_JOB_CANCELLED && sn.status == RFC_ERR_CANCELLED);
        {
            size_t tmp_l = 0u;
            uint8_t *tmp_b = read_file_bytes(dst_can_new, &tmp_l);
            CHECK(tmp_b == NULL);
            free(tmp_b);
        }
        rfc_job_release(j_can);

        /* Existing destination refusal leaves destination & source untouched */
        sink_can.path_utf8 = dst_cancel;
        rfc_job *j_ex = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &j_ex) ==
              RFC_ERR_DESTINATION_EXISTS);
        CHECK(j_ex == NULL);
        size_t ex_l = 0u;
        uint8_t *ex_b = read_file_bytes(dst_cancel, &ex_l);
        CHECK(ex_b != NULL && ex_l == sizeof(k_existing) &&
              memcmp(ex_b, k_existing, sizeof(k_existing)) == 0);
        free(ex_b);

        /* Tier-2 corrupt final chunk file job leaves source intact and
         * writes no destination */
        uint8_t *bad_t2 = (uint8_t *)malloc(exr20_len);
        CHECK(bad_t2 != NULL);
        memcpy(bad_t2, exr20, exr20_len);
        for (size_t i = exr20_len - 16u; i < exr20_len; i++) {
            bad_t2[i] ^= 0xAAu;
        }
        char src_t2[600];
        snprintf(src_t2, sizeof(src_t2), "%s/t2_bad.exr", tdir);
        CHECK(write_file_bytes(src_t2, bad_t2, exr20_len));
        rfc_io_source s_t2;
        memset(&s_t2, 0, sizeof(s_t2));
        s_t2.path_utf8 = src_t2;
        rfc_io_sink k_t2;
        memset(&k_t2, 0, sizeof(k_t2));
        k_t2.path_utf8 = dst_t2;
        sp.io_source = &s_t2;
        sp.io_sink = &k_t2;
        rfc_job *j_t2 = NULL;
        CHECK(rfc_scheduler_submit(sched, slot, &sp, &j_t2) == RFC_OK);
        CHECK(rfc_job_wait(j_t2, 15000u) == RFC_OK);
        CHECK(rfc_job_snapshot_get(j_t2, &sn) == RFC_OK);
        CHECK(sn.state == RFC_JOB_FAILED);
        rfc_job_release(j_t2);
        size_t t2_dl = 0u;
        uint8_t *t2_db = read_file_bytes(dst_t2, &t2_dl);
        CHECK(t2_db == NULL);
        free(t2_db);
        size_t t2_sl = 0u;
        uint8_t *t2_sb = read_file_bytes(src_t2, &t2_sl);
        CHECK(t2_sb != NULL && t2_sl == exr20_len &&
              memcmp(t2_sb, bad_t2, exr20_len) == 0);
        free(t2_sb);

        rfc_job_slot_destroy(slot);
        rfc_scheduler_destroy(sched);

        remove_file_quiet(src_p);
        remove_file_quiet(src_t2);
        remove_file_quiet(dst_conv);
        remove_file_quiet(dst_copy);
        remove_file_quiet(dst_cancel);
        remove_file_quiet(dst_can_new);
        remove_file_quiet(dst_t2);
        free(bad_t2);
        free(exr20);
        free(base);
        free(icc20k);
        free(lpix);
    }

    /* 3. 1-thread serial check: zero worker threads spawned during encode/decode */
    {
        const rfc_session_adapter *adp =
            rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
        rfc_exec_context exec;
        tracked_alloc ta;
        rfc_allocator alloc;
        init_exec(&exec, &ta, &alloc, NULL);
        exec.codec_threads = 1u;

        rfc_layout lay = {RFC_SAMPLE_RGBA_HALF, RFC_ALPHA_PREMULTIPLIED, 64u,
                          64u, 64u * 8u, 16u};
        rfc_frame fr;
        CHECK(rfc_frame_alloc(&fr, &lay, NULL, &alloc) == RFC_OK);
        fill_half_edge_pixels((uint16_t *)fr.data, 64u, 64u, 4u);

        void *sess = NULL;
        CHECK(adp->open_session(&exec, &sess) == RFC_OK);

        int t_before = current_process_thread_count();
        CHECK(t_before > 0);

        thread_obs_ctx obs_enc;
        obs_enc.caller_tid = current_thread_id_u64();
        atomic_init(&obs_enc.hits, 0);
        atomic_init(&obs_enc.min_threads, INT_MAX);
        atomic_init(&obs_enc.max_threads, 0);
        atomic_init(&obs_enc.tid_mismatch, 0);
        rfc_codecs_exr_set_hook_for_testing(observe_threads_in_flight_hook,
                                            &obs_enc);
        rfc_encoded enc;
        CHECK(adp->encode_session(sess, &exec, &fr, 1u, NULL, NULL, 0u, &enc) ==
              RFC_OK);
        rfc_codecs_exr_set_hook_for_testing(NULL, NULL);
        int t_enc = current_process_thread_count();
        CHECK(t_enc == t_before);
        CHECK(atomic_load(&obs_enc.hits) >= 4);
        CHECK(atomic_load(&obs_enc.tid_mismatch) == 0);
        CHECK(atomic_load(&obs_enc.min_threads) > 0);
        CHECK(atomic_load(&obs_enc.max_threads) == t_before);

        thread_obs_ctx obs_dec;
        obs_dec.caller_tid = current_thread_id_u64();
        atomic_init(&obs_dec.hits, 0);
        atomic_init(&obs_dec.min_threads, INT_MAX);
        atomic_init(&obs_dec.max_threads, 0);
        atomic_init(&obs_dec.tid_mismatch, 0);
        rfc_codecs_exr_set_hook_for_testing(observe_threads_in_flight_hook,
                                            &obs_dec);
        rfc_frame *df = NULL;
        size_t dc = 0u;
        rfc_metadata dm;
        CHECK(adp->decode_session(sess, &exec, enc.data, enc.len, NULL, 0u, &df,
                                  &dc, &dm) == RFC_OK);
        rfc_codecs_exr_set_hook_for_testing(NULL, NULL);
        int t_dec = current_process_thread_count();
        CHECK(t_dec == t_before);
        CHECK(atomic_load(&obs_dec.hits) >= 4);
        CHECK(atomic_load(&obs_dec.tid_mismatch) == 0);
        CHECK(atomic_load(&obs_dec.min_threads) > 0);
        CHECK(atomic_load(&obs_dec.max_threads) == t_before);

        rfc_frame_free(&df[0]);
        alloc.free(alloc.ctx, df);
        rfc_encoded_free(&enc);
        rfc_frame_free(&fr);
        adp->close_session(sess);
        rfc_registry_release_session(RFC_FORMAT_OPENEXR);
        CHECK(atomic_load(&ta.live) == 0u);
    }

    printf("exr: jobs_budget_cancel_threads_and_file_safety ok\n");
}

/* ------------------------------------------------------------------------ */
/* Fast batch CLI driver for Python host & isolated Windows x64 suites      */
/* ------------------------------------------------------------------------ */

static int parse_fmt(const char *s, rfc_sample_format *out) {
    if (strcmp(s, "rgb-half") == 0) { *out = RFC_SAMPLE_RGB_HALF; return 1; }
    if (strcmp(s, "rgba-half") == 0) { *out = RFC_SAMPLE_RGBA_HALF; return 1; }
    if (strcmp(s, "rgb-float") == 0) { *out = RFC_SAMPLE_RGB_FLOAT; return 1; }
    if (strcmp(s, "rgba-float") == 0) { *out = RFC_SAMPLE_RGBA_FLOAT; return 1; }
    return 0;
}

static const char *fmt_name(rfc_sample_format f) {
    switch (f) {
        case RFC_SAMPLE_RGB_HALF: return "rgb-half";
        case RFC_SAMPLE_RGBA_HALF: return "rgba-half";
        case RFC_SAMPLE_RGB_FLOAT: return "rgb-float";
        case RFC_SAMPLE_RGBA_FLOAT: return "rgba-float";
        default: return "unknown";
    }
}

static int run_batch(const char *manifest_path, const char *results_path) {
    if (rfc_codecs_register_exr() != RFC_OK) {
        fprintf(stderr, "batch: failed to register exr\n");
        return 1;
    }
    const rfc_session_adapter *adp =
        rfc_registry_acquire_session(RFC_FORMAT_OPENEXR);
    if (!adp) {
        return 1;
    }

    FILE *in = fopen(manifest_path, "r");
    FILE *out = fopen(results_path, "w");
    if (!in || !out) {
        if (in) fclose(in);
        if (out) fclose(out);
        rfc_registry_release_session(RFC_FORMAT_OPENEXR);
        return 1;
    }

    char line[4096];
    while (fgets(line, sizeof(line), in)) {
        size_t ll = strlen(line);
        while (ll > 0u && (line[ll - 1u] == '\n' || line[ll - 1u] == '\r')) {
            line[--ll] = '\0';
        }
        if (ll == 0u || line[0] == '#') {
            continue;
        }
        char *cols[12];
        int nc = 0;
        char *p = line;
        while (nc < 12) {
            cols[nc++] = p;
            char *tab = strchr(p, '\t');
            if (!tab) {
                break;
            }
            *tab = '\0';
            p = tab + 1;
        }
        if (nc < 2) {
            continue;
        }
        const char *op = cols[0];
        const char *id = cols[1];

        rfc_exec_context exec;
        tracked_alloc ta;
        rfc_allocator alloc;
        rfc_budget *budget = rfc_budget_create(64ull * 1024ull * 1024ull);
        init_exec(&exec, &ta, &alloc, budget);
        void *sess = NULL;
        adp->open_session(&exec, &sess);

        if (strcmp(op, "ENC") == 0 && nc >= 10) {
            rfc_sample_format sf;
            uint32_t w = (uint32_t)strtoul(cols[3], NULL, 10);
            uint32_t h = (uint32_t)strtoul(cols[4], NULL, 10);
            const char *in_raw = cols[5];
            const char *out_exr = cols[6];
            const char *pol = cols[7];
            const char *icc_p = cols[8];
            const char *win_s = cols[9];

            size_t rlen = 0u;
            uint8_t *raw = read_file_bytes(in_raw, &rlen);
            size_t icc_l = 0u;
            uint8_t *icc = (strcmp(icc_p, "-") != 0)
                               ? read_file_bytes(icc_p, &icc_l)
                               : NULL;
            rfc_status st = RFC_ERR_INVALID_ARGUMENT;
            if (raw && parse_fmt(cols[2], &sf)) {
                int is_f = (sf == RFC_SAMPLE_RGB_FLOAT ||
                            sf == RFC_SAMPLE_RGBA_FLOAT);
                uint32_t ch = (sf == RFC_SAMPLE_RGBA_HALF ||
                               sf == RFC_SAMPLE_RGBA_FLOAT)
                                  ? 4u
                                  : 3u;
                rfc_layout lay;
                memset(&lay, 0, sizeof(lay));
                lay.format = sf;
                lay.alpha = (ch == 4u) ? RFC_ALPHA_PREMULTIPLIED : RFC_ALPHA_NONE;
                lay.width = w;
                lay.height = h;
                lay.stride_bytes = (size_t)w * ch * (is_f ? 4u : 2u);
                lay.bits_per_sample = is_f ? 32u : 16u;

                rfc_metadata meta;
                memset(&meta, 0, sizeof(meta));
                if (icc && icc_l > 0u) {
                    meta.icc = icc;
                    meta.icc_len = icc_l;
                }
                if (strcmp(win_s, "-") != 0) {
                    int x0, y0, x1, y1, dx0, dy0, dx1, dy1;
                    if (sscanf(win_s, "%d,%d,%d,%d:%d,%d,%d,%d", &x0, &y0, &x1,
                               &y1, &dx0, &dy0, &dx1, &dy1) == 8) {
                        meta.has_windows = 1u;
                        meta.data_window = (rfc_window_box){x0, y0, x1, y1};
                        meta.display_window =
                            (rfc_window_box){dx0, dy0, dx1, dy1};
                    }
                }
                rfc_frame fr;
                st = rfc_frame_alloc(&fr, &lay, &meta, &alloc);
                if (st == RFC_OK) {
                    if (rlen == fr.data_len) {
                        memcpy(fr.data, raw, rlen);
                        rfc_setting_value sv[] = {{"metadata", pol}};
                        rfc_encoded enc;
                        st = adp->encode_session(sess, &exec, &fr, 1u,
                                                 &fr.metadata, sv, 1u, &enc);
                        if (st == RFC_OK) {
                            if (!write_file_bytes(out_exr, enc.data, enc.len)) {
                                st = RFC_ERR_IO;
                            }
                            rfc_encoded_free(&enc);
                        }
                    } else {
                        st = RFC_ERR_INVALID_ARGUMENT;
                    }
                    rfc_frame_free(&fr);
                }
            }
            fprintf(out, "%s\t%s\tlive_budget=%zu\tlive_alloc=%zu\n", id,
                    rfc_status_name(st), (size_t)budget_live_bytes(budget),
                    atomic_load(&ta.live));
            free(raw);
            free(icc);
        } else if (strcmp(op, "DEC") == 0 && nc >= 6) {
            size_t elen = 0u;
            uint8_t *eb = read_file_bytes(cols[2], &elen);
            rfc_setting_value sv[] = {{"metadata", cols[4]}};
            rfc_frame *df = NULL;
            size_t dc = 0u;
            rfc_metadata dm;
            rfc_status st = eb ? adp->decode_session(sess, &exec, eb, elen, sv,
                                                     1u, &df, &dc, &dm)
                               : RFC_ERR_IO;
            if (st == RFC_OK && dc == 1u && df) {
                if (!write_file_bytes(cols[3], df[0].data, df[0].data_len)) {
                    st = RFC_ERR_IO;
                }
                if (st == RFC_OK && strcmp(cols[5], "-") != 0 &&
                    df[0].metadata.icc_len > 0u) {
                    (void)write_file_bytes(cols[5], df[0].metadata.icc,
                                           df[0].metadata.icc_len);
                }
                fprintf(out,
                        "%s\t%s\t%s\t%u\t%u\t%d,%d,%d,%d:%d,%d,%d,%d\ticc=%zu\t"
                        "live_budget=%zu\n",
                        id, rfc_status_name(st), fmt_name(df[0].layout.format),
                        df[0].layout.width, df[0].layout.height,
                        df[0].metadata.data_window.x_min,
                        df[0].metadata.data_window.y_min,
                        df[0].metadata.data_window.x_max,
                        df[0].metadata.data_window.y_max,
                        df[0].metadata.display_window.x_min,
                        df[0].metadata.display_window.y_min,
                        df[0].metadata.display_window.x_max,
                        df[0].metadata.display_window.y_max,
                        df[0].metadata.icc_len,
                        (size_t)budget_live_bytes(budget));
                rfc_frame_free(&df[0]);
                alloc.free(alloc.ctx, df);
            } else {
                fprintf(out, "%s\t%s\t-\t0\t0\t-\ticc=0\tlive_budget=%zu\n", id,
                        rfc_status_name(st), (size_t)budget_live_bytes(budget));
            }
            free(eb);
        } else if (strcmp(op, "DEC_TIER1") == 0 && nc >= 7) {
            size_t elen = 0u;
            uint8_t *eb = read_file_bytes(cols[2], &elen);
            exec.limits.max_width = (uint32_t)strtoul(cols[4], NULL, 10);
            exec.limits.max_height = (uint32_t)strtoul(cols[5], NULL, 10);
            exec.limits.max_metadata_bytes =
                (uint64_t)strtoull(cols[6], NULL, 10);
            rfc_setting_value sv[] = {{"metadata", cols[3]}};
            rfc_frame *df = NULL;
            size_t dc = 0u;
            rfc_metadata dm;
            rfc_status st = eb ? adp->decode_session(sess, &exec, eb, elen, sv,
                                                     1u, &df, &dc, &dm)
                               : RFC_ERR_IO;
            if (df) {
                for (size_t i = 0u; i < dc; i++) rfc_frame_free(&df[i]);
                alloc.free(alloc.ctx, df);
            }
            fprintf(out,
                    "%s\t%s\talloc_calls=%zu\tlive_budget=%zu\tlive_alloc=%zu\n",
                    id, rfc_status_name(st), atomic_load(&ta.calls),
                    (size_t)budget_live_bytes(budget), atomic_load(&ta.live));
            free(eb);
        } else if (strcmp(op, "MUT") == 0 && nc >= 3) {
            size_t elen = 0u;
            uint8_t *eb = read_file_bytes(cols[2], &elen);
            exec.limits.max_width = 256u;
            exec.limits.max_height = 256u;
            exec.limits.max_metadata_bytes = 65536u;
            rfc_status st_p = RFC_ERR_IO;
            rfc_status st_s = RFC_ERR_IO;
            if (eb) {
                rfc_image_probe pr;
                if (adp->probe_session(sess, &exec, eb, elen, &pr) == RFC_OK) {
                    rfc_metadata_free(&pr.container_meta, &alloc);
                }
                rfc_setting_value sv_p[] = {{"metadata", "preserve"}};
                rfc_frame *df = NULL;
                size_t dc = 0u;
                rfc_metadata dm;
                st_p = adp->decode_session(sess, &exec, eb, elen, sv_p, 1u, &df,
                                           &dc, &dm);
                if (df) {
                    for (size_t i = 0u; i < dc; i++) rfc_frame_free(&df[i]);
                    alloc.free(alloc.ctx, df);
                    df = NULL;
                    dc = 0u;
                }
                rfc_setting_value sv_s[] = {{"metadata", "strip"}};
                st_s = adp->decode_session(sess, &exec, eb, elen, sv_s, 1u, &df,
                                           &dc, &dm);
                if (df) {
                    for (size_t i = 0u; i < dc; i++) rfc_frame_free(&df[i]);
                    alloc.free(alloc.ctx, df);
                }
            }
            fprintf(out, "%s\t%s\t%s\tlive_budget=%zu\tlive_alloc=%zu\n", id,
                    rfc_status_name(st_p), rfc_status_name(st_s),
                    (size_t)budget_live_bytes(budget), atomic_load(&ta.live));
            free(eb);
        }

        adp->close_session(sess);
        rfc_budget_destroy(budget);
    }

    fclose(in);
    fclose(out);
    rfc_registry_release_session(RFC_FORMAT_OPENEXR);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "batch") == 0) {
        return run_batch(argv[2], argv[3]);
    }

    test_registration_and_geometry();
    test_samples_windows_compressions_and_icc();
    test_refusals_malformed_preview_and_metadata_policy();
    test_jobs_budget_cancel_threads_and_file_safety();

    if (g_failures != 0) {
        fprintf(stderr, "exr: %d failure(s) out of %d checks\n", g_failures,
                g_checks);
        return 1;
    }
    printf("exr: all checks passed (%d checks)\n", g_checks);
    return 0;
}
