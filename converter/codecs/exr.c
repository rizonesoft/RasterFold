/* Shipped C11 codec session adapter for D10 T02 s10:
 *   - RFC_FORMAT_OPENEXR (bundled OpenEXRCore 3.5.4 + Imath 3.2.3 +
 *     OpenJPH 0.33.0 + libdeflate 1.26: single-part flat scanline and
 *     single-level tiled decode across lossless NONE/RLE/ZIPS/ZIP/PIZ/
 *     HTJ2K32/HTJ2K256/ZSTD and valid lossy inputs into their decoded
 *     samples, lossless EXR_COMPRESSION_ZIP scanline encode preserving exact
 *     IEEE-754 half/float bit patterns including -0.0, subnormals, Inf, NaN
 *     payloads, emissive A == 0 RGB under associated alpha, canonical R/G/B/A
 *     channel names, dataWindow/displayWindow, and iccProfile metadata). */

#include "rfc_codecs.h"
#include "rfc_job.h"
#include "rfc_verify.h"

#include <openexr.h>

#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#define RFC_EXR_MAX_ATTRS 4096
#define RFC_EXR_DEFAULT_PAR_BITS 0x3F800000u  /* 1.0f */
#define RFC_EXR_DEFAULT_SWW_BITS 0x3F800000u  /* 1.0f */
#define RFC_EXR_ZERO_F32_BITS    0x00000000u  /* +0.0f */
#define RFC_EXR_HEADER_BUDGET_BASE ((size_t)65536u)

/* ------------------------------------------------------------------------ */
/* Test hook, allocator, limits, session, and budget helpers                */
/* ------------------------------------------------------------------------ */

static _Atomic(void (*)(void *)) g_exr_hook_fn = NULL;
static _Atomic(void *) g_exr_hook_ctx = NULL;

void rfc_codecs_exr_set_hook_for_testing(void (*hook)(void *), void *ctx) {
    atomic_store_explicit(&g_exr_hook_ctx, ctx, memory_order_release);
    atomic_store_explicit(&g_exr_hook_fn, hook, memory_order_release);
}

static void exr_run_test_hook(void) {
    void (*fn)(void *) =
        atomic_load_explicit(&g_exr_hook_fn, memory_order_acquire);
    if (fn) {
        void *ctx = atomic_load_explicit(&g_exr_hook_ctx, memory_order_acquire);
        fn(ctx);
    }
}

static void *exr_stdlib_alloc(void *ctx, size_t size) {
    (void)ctx;
    return malloc(size ? size : 1u);
}

static void exr_stdlib_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

static const rfc_allocator k_exr_stdlib_alloc = {
    exr_stdlib_alloc, exr_stdlib_free, NULL
};

static const rfc_allocator *exr_alloc_of(const rfc_exec_context *exec) {
    const rfc_allocator *a = rfc_exec_allocator(exec);
    return (a && a->alloc && a->free) ? a : &k_exr_stdlib_alloc;
}

static const rfc_limits *exr_limits_of(const rfc_exec_context *exec,
                                       rfc_limits *scratch) {
    const rfc_limits *l = rfc_exec_limits(exec);
    if (l) {
        return l;
    }
    rfc_limits_default(scratch);
    return scratch;
}

typedef struct exr_session {
    atomic_int cancelled;
} exr_session;

static int exr_is_cancelled(const void *session, const rfc_exec_context *exec) {
    const exr_session *s = (const exr_session *)session;
    if (s && atomic_load_explicit(&s->cancelled, memory_order_acquire) != 0) {
        return 1;
    }
    return exec ? rfc_exec_is_cancelled(exec) : 0;
}

typedef struct exr_budget_guard {
    rfc_budget *budget;
    size_t bytes;
    int active;
} exr_budget_guard;

static rfc_status exr_reserve_budget(const rfc_exec_context *exec,
                                     size_t bytes,
                                     exr_budget_guard *out) {
    memset(out, 0, sizeof(*out));
    if (!exec || !exec->budget || bytes == 0u) {
        return RFC_OK;
    }
    rfc_status st = rfc_budget_reserve(exec->budget, bytes);
    if (st != RFC_OK) {
        return st;
    }
    out->budget = exec->budget;
    out->bytes = bytes;
    out->active = 1;
    return RFC_OK;
}

static void exr_release_budget(exr_budget_guard *g) {
    if (g && g->active && g->budget) {
        rfc_budget_release(g->budget, g->bytes);
        g->budget = NULL;
        g->bytes = 0u;
        g->active = 0;
    }
}

static int exr_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > UINT64_MAX / a) {
        return 0;
    }
    *out = a * b;
    return 1;
}

static int exr_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (b > UINT64_MAX - a) {
        return 0;
    }
    *out = a + b;
    return 1;
}

static uint32_t exr_rd32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t exr_f32_bits(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static void exr_silent_error_cb(exr_const_context_t ctxt,
                                exr_result_t code,
                                const char *msg) {
    (void)ctxt;
    (void)code;
    (void)msg;
}

typedef struct exr_core_alloc_hdr {
    rfc_budget *budget;
    size_t reserved_bytes;
    uint64_t pad[2];
} exr_core_alloc_hdr;

typedef struct exr_tls_state {
    rfc_budget *budget;
    int oom;
    int in_run;
} exr_tls_state;

static _Thread_local exr_tls_state g_tls_exr = {NULL, 0, 0};

static exr_tls_state exr_tls_push(rfc_budget *budget) {
    exr_tls_state prev = g_tls_exr;
    g_tls_exr.budget = budget;
    g_tls_exr.oom = 0;
    g_tls_exr.in_run = 0;
    return prev;
}

static void exr_tls_pop(exr_tls_state prev) {
    g_tls_exr = prev;
}

static void *exr_core_alloc_fn(size_t bytes) {
    if (g_tls_exr.in_run) {
        exr_run_test_hook();
    }
    size_t payload = bytes ? bytes : 1u;
    if (payload > SIZE_MAX - sizeof(exr_core_alloc_hdr)) {
        g_tls_exr.oom = 1;
        return NULL;
    }
    size_t total = sizeof(exr_core_alloc_hdr) + payload;
    rfc_budget *b = g_tls_exr.budget;
    if (b && rfc_budget_reserve(b, total) != RFC_OK) {
        g_tls_exr.oom = 1;
        return NULL;
    }
    exr_core_alloc_hdr *hdr = (exr_core_alloc_hdr *)malloc(total);
    if (!hdr) {
        if (b) {
            rfc_budget_release(b, total);
        }
        g_tls_exr.oom = 1;
        return NULL;
    }
    hdr->budget = b;
    hdr->reserved_bytes = total;
    hdr->pad[0] = 0u;
    hdr->pad[1] = 0u;
    return (void *)(hdr + 1);
}

static void exr_core_free_fn(void *ptr) {
    if (!ptr) {
        return;
    }
    exr_core_alloc_hdr *hdr = ((exr_core_alloc_hdr *)ptr) - 1;
    rfc_budget *b = hdr->budget;
    size_t total = hdr->reserved_bytes;
    hdr->budget = NULL;
    hdr->reserved_bytes = 0u;
    free(hdr);
    if (b) {
        rfc_budget_release(b, total);
    }
}

static rfc_status exr_map_result(exr_result_t rc) {
    if (rc == EXR_ERR_SUCCESS) {
        return RFC_OK;
    }
    if (rc == EXR_ERR_OUT_OF_MEMORY || g_tls_exr.oom) {
        return RFC_ERR_OUT_OF_MEMORY;
    }
    return RFC_ERR_INVALID_ARGUMENT;
}

/* ------------------------------------------------------------------------ */
/* Custom positional memory I/O callbacks for OpenEXRCore                   */
/* ------------------------------------------------------------------------ */

typedef struct exr_read_stream {
    const uint8_t *data;
    size_t size;
    const exr_session *sess;
    const rfc_exec_context *exec;
    int cancelled;
} exr_read_stream;

static int64_t exr_mem_size_fn(exr_const_context_t ctxt, void *userdata) {
    (void)ctxt;
    const exr_read_stream *rs = (const exr_read_stream *)userdata;
    if (!rs || rs->size > (size_t)INT64_MAX) {
        return -1;
    }
    return (int64_t)rs->size;
}

static int64_t exr_mem_read_fn(exr_const_context_t ctxt,
                               void *userdata,
                               void *buffer,
                               uint64_t sz,
                               uint64_t offset,
                               exr_stream_error_func_ptr_t error_cb) {
    (void)ctxt;
    (void)error_cb;
    exr_read_stream *rs = (exr_read_stream *)userdata;
    if (!rs) {
        return -1;
    }
    if (exr_is_cancelled(rs->sess, rs->exec)) {
        rs->cancelled = 1;
        return -1;
    }
    if (sz == 0u) {
        return 0;
    }
    if (!buffer || offset >= (uint64_t)rs->size) {
        return -1;
    }
    uint64_t avail = (uint64_t)rs->size - offset;
    uint64_t take = (sz < avail) ? sz : avail;
    if (take > (uint64_t)INT64_MAX) {
        return -1;
    }
    memcpy(buffer, rs->data + (size_t)offset, (size_t)take);
    return (int64_t)take;
}

typedef struct exr_write_stream {
    uint8_t *data;
    size_t len;
    size_t cap;
    const rfc_allocator *alloc;
    rfc_budget *budget;
    size_t budget_cap;
    const exr_session *sess;
    const rfc_exec_context *exec;
    size_t max_output_bytes;
    int cancelled;
    int oom;
    int limit_hit;
} exr_write_stream;

static int64_t exr_mem_write_fn(exr_const_context_t ctxt,
                                void *userdata,
                                const void *buffer,
                                uint64_t sz,
                                uint64_t offset,
                                exr_stream_error_func_ptr_t error_cb) {
    (void)ctxt;
    (void)error_cb;
    exr_write_stream *ws = (exr_write_stream *)userdata;
    if (!ws || !ws->alloc || !ws->alloc->alloc || !ws->alloc->free) {
        return -1;
    }
    if (exr_is_cancelled(ws->sess, ws->exec)) {
        ws->cancelled = 1;
        return -1;
    }
    if (sz == 0u) {
        return 0;
    }
    if (!buffer || offset > (uint64_t)SIZE_MAX ||
        sz > (uint64_t)SIZE_MAX - offset || sz > (uint64_t)INT64_MAX) {
        ws->oom = 1;
        return -1;
    }
    size_t end = (size_t)offset + (size_t)sz;
    if (ws->max_output_bytes > 0u && end > ws->max_output_bytes) {
        ws->limit_hit = 1;
        return -1;
    }
    if (end > ws->cap) {
        size_t next = ws->cap ? ws->cap : 4096u;
        while (next < end) {
            if (next > SIZE_MAX / 2u) {
                next = end;
                break;
            }
            next *= 2u;
        }
        if (ws->max_output_bytes > 0u && next > ws->max_output_bytes) {
            next = ws->max_output_bytes;
            if (next < end) {
                ws->limit_hit = 1;
                return -1;
            }
        }
        /* ws->alloc is already the job's budget allocator in scheduled jobs, so
         * charging ws->budget here would double-debit the same buffer. */
        uint8_t *grown = (uint8_t *)ws->alloc->alloc(ws->alloc->ctx, next);
        if (!grown) {
            ws->oom = 1;
            return -1;
        }
        if (ws->len > 0u && ws->data) {
            memcpy(grown, ws->data, ws->len);
        }
        if (next > ws->len) {
            memset(grown + ws->len, 0, next - ws->len);
        }
        if (ws->data) {
            ws->alloc->free(ws->alloc->ctx, ws->data);
        }
        ws->data = grown;
        ws->cap = next;
        ws->budget_cap = 0u;
    }
    memcpy(ws->data + (size_t)offset, buffer, (size_t)sz);
    if (end > ws->len) {
        ws->len = end;
    }
    return (int64_t)sz;
}

/* ------------------------------------------------------------------------ */
/* Settings parsing                                                         */
/* ------------------------------------------------------------------------ */

static rfc_status exr_parse_settings(const rfc_setting_value *settings,
                                     size_t setting_count,
                                     rfc_exactness_class *out_exact,
                                     rfc_metadata_policy *out_meta) {
    *out_exact = RFC_EXACT_PIXEL_EXACT;
    *out_meta = RFC_META_POLICY_PRESERVE;
    const char *reason = NULL;
    rfc_status st = rfc_registry_validate_settings(
        RFC_FORMAT_OPENEXR, settings, setting_count, &reason);
    if (st != RFC_OK) {
        return st;
    }
    for (size_t i = 0u; i < setting_count; i++) {
        if (strcmp(settings[i].id, "exactness") == 0) {
            st = rfc_exactness_class_parse(settings[i].value, out_exact);
            if (st != RFC_OK) {
                return st;
            }
        } else if (strcmp(settings[i].id, "metadata") == 0) {
            st = rfc_metadata_policy_parse(settings[i].value, out_meta);
            if (st != RFC_OK) {
                return st;
            }
        }
    }
    return RFC_OK;
}

/* ------------------------------------------------------------------------ */
/* Shared header & attribute inspection (Tier-1 pre-allocation checks)      */
/* ------------------------------------------------------------------------ */

typedef struct exr_parsed_info {
    rfc_layout layout;
    rfc_window_box data_window;
    rfc_window_box display_window;
    exr_storage_t storage;
    exr_pixel_type_t pixel_type;
    exr_compression_t compression;
    uint32_t num_channels;
    uint32_t ch_bytes;
    uint64_t frame_bytes;
    const uint8_t *icc_ptr;
    size_t icc_len;
    int has_unpreserved_attrs;
} exr_parsed_info;

static int exr_is_structural_attr(const char *name, exr_storage_t storage) {
    if (strcmp(name, "channels") == 0 || strcmp(name, "compression") == 0 ||
        strcmp(name, "dataWindow") == 0 || strcmp(name, "displayWindow") == 0 ||
        strcmp(name, "lineOrder") == 0 || strcmp(name, "chunkCount") == 0 ||
        strcmp(name, "type") == 0 || strcmp(name, "version") == 0) {
        return 1;
    }
    if (storage == EXR_STORAGE_TILED && strcmp(name, "tiles") == 0) {
        return 1;
    }
    return 0;
}

static rfc_status exr_open_and_inspect(const exr_session *sess,
                                       const rfc_exec_context *exec,
                                       const rfc_limits *limits,
                                       const uint8_t *in_bytes,
                                       size_t in_size,
                                       int enforce_preserve_attrs,
                                       exr_read_stream *rs,
                                       exr_context_t *out_ctxt,
                                       exr_parsed_info *out_info) {
    *out_ctxt = NULL;
    memset(out_info, 0, sizeof(*out_info));
    memset(rs, 0, sizeof(*rs));

    if (!in_bytes || in_size < 8u) {
        rfc_exec_set_detail(exec, "truncated OpenEXR header");
        return RFC_ERR_INVALID_ARGUMENT;
    }
    if ((uint64_t)in_size > limits->max_compressed_bytes) {
        rfc_exec_set_detail(exec, "OpenEXR input exceeds max_compressed_bytes");
        return RFC_ERR_LIMIT_EXCEEDED;
    }
    if (exr_is_cancelled(sess, exec)) {
        return RFC_ERR_CANCELLED;
    }

    if (in_bytes[0] != 0x76u || in_bytes[1] != 0x2Fu ||
        in_bytes[2] != 0x31u || in_bytes[3] != 0x01u) {
        rfc_exec_set_detail(exec, "invalid OpenEXR magic");
        return RFC_ERR_INVALID_ARGUMENT;
    }
    uint32_t ver = exr_rd32le(in_bytes + 4u);
    if ((ver & 0xFFu) != 2u) {
        rfc_exec_set_detail(exec, "unsupported OpenEXR file version");
        return RFC_ERR_INVALID_ARGUMENT;
    }
    if ((ver & 0x0800u) != 0u) {
        rfc_exec_set_detail(exec, "OpenEXR deep images are not supported");
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }
    if ((ver & 0x1000u) != 0u) {
        rfc_exec_set_detail(exec, "OpenEXR multi-part files are not supported");
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }
    if ((ver & ~0x06FFu) != 0u) {
        rfc_exec_set_detail(exec, "unsupported OpenEXR header flags");
        return RFC_ERR_INVALID_ARGUMENT;
    }

    rs->data = in_bytes;
    rs->size = in_size;
    rs->sess = sess;
    rs->exec = exec;

    exr_context_initializer_t init = EXR_DEFAULT_CONTEXT_INITIALIZER;
    init.error_handler_fn = exr_silent_error_cb;
    init.alloc_fn = exr_core_alloc_fn;
    init.free_fn = exr_core_free_fn;
    init.user_data = rs;
    init.read_fn = exr_mem_read_fn;
    init.size_fn = exr_mem_size_fn;
    init.max_image_width = (int)RFC_MAX_DIMENSION;
    init.max_image_height = (int)RFC_MAX_DIMENSION;
    init.max_tile_width = (int)RFC_MAX_DIMENSION;
    init.max_tile_height = (int)RFC_MAX_DIMENSION;
    init.flags = EXR_CONTEXT_FLAG_STRICT_HEADER |
                 EXR_CONTEXT_FLAG_SILENT_HEADER_PARSE |
                 EXR_CONTEXT_FLAG_DISABLE_CHUNK_RECONSTRUCTION;

    exr_context_t ctxt = NULL;
    exr_result_t rc = exr_start_read(&ctxt, "memory.exr", &init);
    if (rs->cancelled || exr_is_cancelled(sess, exec)) {
        if (ctxt) {
            exr_finish(&ctxt);
        }
        return RFC_ERR_CANCELLED;
    }
    if (rc != EXR_ERR_SUCCESS || !ctxt) {
        if (ctxt) {
            exr_finish(&ctxt);
        }
        rfc_exec_set_detail(exec, "invalid or malformed OpenEXR header");
        return exr_map_result(rc);
    }

    int part_count = 0;
    if (exr_get_count(ctxt, &part_count) != EXR_ERR_SUCCESS ||
        part_count != 1) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "OpenEXR multi-part files are not supported");
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }

    exr_storage_t storage = EXR_STORAGE_UNKNOWN;
    if (exr_get_storage(ctxt, 0, &storage) != EXR_ERR_SUCCESS ||
        (storage != EXR_STORAGE_SCANLINE && storage != EXR_STORAGE_TILED)) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec,
                            "OpenEXR deep or unknown storage is not supported");
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }

    if (storage == EXR_STORAGE_TILED) {
        uint32_t tx = 0u, ty = 0u;
        exr_tile_level_mode_t lvl_mode = EXR_TILE_LAST_TYPE;
        exr_tile_round_mode_t rnd_mode = EXR_TILE_ROUND_LAST_TYPE;
        int32_t lx = 0, ly = 0;
        if (exr_get_tile_descriptor(ctxt, 0, &tx, &ty, &lvl_mode, &rnd_mode) !=
                EXR_ERR_SUCCESS ||
            exr_get_tile_levels(ctxt, 0, &lx, &ly) != EXR_ERR_SUCCESS) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(exec, "invalid OpenEXR tile descriptor");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        if (lvl_mode != EXR_TILE_ONE_LEVEL || lx != 1 || ly != 1) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(
                exec, "OpenEXR mipmap and ripmap tiled levels are refused");
            return RFC_ERR_UNSUPPORTED_COMBINATION;
        }
        if (tx == 0u || ty == 0u) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(exec, "invalid OpenEXR tile dimensions");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        if (tx > limits->max_width || ty > limits->max_height) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(exec, "OpenEXR tile exceeds image limits");
            return RFC_ERR_LIMIT_EXCEEDED;
        }
    }

    exr_compression_t comp = EXR_COMPRESSION_LAST_TYPE;
    if (exr_get_compression(ctxt, 0, &comp) != EXR_ERR_SUCCESS ||
        comp >= EXR_COMPRESSION_LAST_TYPE) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "unsupported OpenEXR compression type");
        return RFC_ERR_INVALID_ARGUMENT;
    }

    exr_attr_box2i_t dw, disp;
    if (exr_get_data_window(ctxt, 0, &dw) != EXR_ERR_SUCCESS ||
        exr_get_display_window(ctxt, 0, &disp) != EXR_ERR_SUCCESS) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "missing OpenEXR dataWindow or displayWindow");
        return RFC_ERR_INVALID_ARGUMENT;
    }
    if (dw.min.x > dw.max.x || dw.min.y > dw.max.y ||
        disp.min.x > disp.max.x || disp.min.y > disp.max.y) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "invalid OpenEXR window bounds");
        return RFC_ERR_INVALID_ARGUMENT;
    }
    int64_t dw_w = (int64_t)dw.max.x - (int64_t)dw.min.x + 1;
    int64_t dw_h = (int64_t)dw.max.y - (int64_t)dw.min.y + 1;
    if (dw_w <= 0 || dw_h <= 0) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "invalid OpenEXR dataWindow dimensions");
        return RFC_ERR_INVALID_ARGUMENT;
    }
    if (dw_w > (int64_t)limits->max_width ||
        dw_h > (int64_t)limits->max_height ||
        dw_w > (int64_t)RFC_MAX_DIMENSION ||
        dw_h > (int64_t)RFC_MAX_DIMENSION) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "OpenEXR dimensions exceed image limits");
        return RFC_ERR_LIMIT_EXCEEDED;
    }

    const exr_attr_chlist_t *chlist = NULL;
    if (exr_get_channels(ctxt, 0, &chlist) != EXR_ERR_SUCCESS || !chlist ||
        (chlist->num_channels != 3 && chlist->num_channels != 4)) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(
            exec,
            "OpenEXR requires exact RGB or RGBA channel set (extra/other channels refused)");
        return RFC_ERR_UNSUPPORTED_SAMPLE;
    }

    unsigned ch_mask = 0u;
    exr_pixel_type_t first_pt = EXR_PIXEL_LAST_TYPE;
    int non_canon_plinear = 0;
    for (int ci = 0; ci < chlist->num_channels; ci++) {
        const exr_attr_chlist_entry_t *e = &chlist->entries[ci];
        if (e->x_sampling != 1 || e->y_sampling != 1) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(
                exec, "sub-sampled OpenEXR channels are not supported");
            return RFC_ERR_UNSUPPORTED_SAMPLE;
        }
        if (e->p_linear != EXR_PERCEPTUALLY_LOGARITHMIC &&
            e->p_linear != EXR_PERCEPTUALLY_LINEAR) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(exec, "invalid OpenEXR channel pLinear hint");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        if (e->pixel_type != EXR_PIXEL_HALF &&
            e->pixel_type != EXR_PIXEL_FLOAT) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(
                exec, "OpenEXR UINT or unsupported channel pixel type refused");
            return RFC_ERR_UNSUPPORTED_SAMPLE;
        }
        if (ci == 0) {
            first_pt = e->pixel_type;
        } else if (e->pixel_type != first_pt) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(
                exec, "mixed HALF and FLOAT OpenEXR channels are refused");
            return RFC_ERR_UNSUPPORTED_SAMPLE;
        }
        if (!e->name.str || e->name.length != 1) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(
                exec,
                "OpenEXR non-RGB/RGBA or named layer channels are refused");
            return RFC_ERR_UNSUPPORTED_SAMPLE;
        }
        unsigned bit = 0u;
        char c0 = e->name.str[0];
        if (c0 == 'R') {
            bit = 1u;
        } else if (c0 == 'G') {
            bit = 2u;
        } else if (c0 == 'B') {
            bit = 4u;
        } else if (c0 == 'A') {
            bit = 8u;
        } else {
            exr_finish(&ctxt);
            rfc_exec_set_detail(
                exec,
                "OpenEXR non-RGB/RGBA channel (such as Z, Y, RY, BY) refused");
            return RFC_ERR_UNSUPPORTED_SAMPLE;
        }
        if ((ch_mask & bit) != 0u) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(exec, "duplicate OpenEXR channel name");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        uint8_t canon_pl = (c0 == 'A') ? (uint8_t)EXR_PERCEPTUALLY_LINEAR
                                       : (uint8_t)EXR_PERCEPTUALLY_LOGARITHMIC;
        if (e->p_linear != canon_pl) {
            non_canon_plinear = 1;
        }
        ch_mask |= bit;
    }

    if (!((chlist->num_channels == 3 && ch_mask == 7u) ||
          (chlist->num_channels == 4 && ch_mask == 15u))) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(
            exec, "OpenEXR channel list must be exactly {R,G,B} or {R,G,B,A}");
        return RFC_ERR_UNSUPPORTED_SAMPLE;
    }

    rfc_layout layout;
    memset(&layout, 0, sizeof(layout));
    layout.width = (uint32_t)dw_w;
    layout.height = (uint32_t)dw_h;
    if (first_pt == EXR_PIXEL_HALF) {
        layout.format = (chlist->num_channels == 4) ? RFC_SAMPLE_RGBA_HALF
                                                    : RFC_SAMPLE_RGB_HALF;
        layout.bits_per_sample = 16u;
    } else {
        layout.format = (chlist->num_channels == 4) ? RFC_SAMPLE_RGBA_FLOAT
                                                    : RFC_SAMPLE_RGB_FLOAT;
        layout.bits_per_sample = 32u;
    }
    layout.alpha = (chlist->num_channels == 4) ? RFC_ALPHA_PREMULTIPLIED
                                               : RFC_ALPHA_NONE;
    rfc_status st = rfc_layout_normalize_stride(&layout, &layout);
    if (st != RFC_OK) {
        exr_finish(&ctxt);
        return st;
    }
    if (layout.stride_bytes > (size_t)INT32_MAX) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "OpenEXR row stride exceeds int32 range");
        return RFC_ERR_LIMIT_EXCEEDED;
    }
    st = rfc_limits_check_image(limits, &layout, 1u);
    if (st != RFC_OK) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "OpenEXR image exceeds pixel or decoded limits");
        return st;
    }

    uint64_t frame_bytes = 0u;
    if (!exr_mul_u64((uint64_t)layout.stride_bytes, (uint64_t)layout.height,
                     &frame_bytes)) {
        exr_finish(&ctxt);
        return RFC_ERR_OVERFLOW;
    }
    st = rfc_limits_check_decompression(limits, (uint64_t)in_size, frame_bytes);
    if (st != RFC_OK) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec,
                            "OpenEXR expansion ratio exceeds safety limit");
        return st;
    }

    int32_t attr_count = 0;
    if (exr_get_attribute_count(ctxt, 0, &attr_count) != EXR_ERR_SUCCESS ||
        attr_count < 0 || attr_count > RFC_EXR_MAX_ATTRS) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec, "invalid or excessive OpenEXR attribute count");
        return RFC_ERR_LIMIT_EXCEEDED;
    }

    const uint8_t *icc_ptr = NULL;
    size_t icc_len = 0u;
    int has_unpreserved = non_canon_plinear;

    for (int32_t ai = 0; ai < attr_count; ai++) {
        const exr_attribute_t *a = NULL;
        if (exr_get_attribute_by_index(ctxt, 0, EXR_ATTR_LIST_FILE_ORDER, ai,
                                       &a) != EXR_ERR_SUCCESS ||
            !a || !a->name) {
            exr_finish(&ctxt);
            return RFC_ERR_INVALID_ARGUMENT;
        }
        if (exr_is_structural_attr(a->name, storage)) {
            continue;
        }
        if (strcmp(a->name, "pixelAspectRatio") == 0) {
            if (a->type != EXR_ATTR_FLOAT ||
                exr_f32_bits(a->f) != RFC_EXR_DEFAULT_PAR_BITS) {
                has_unpreserved = 1;
            }
            continue;
        }
        if (strcmp(a->name, "screenWindowCenter") == 0) {
            if (a->type != EXR_ATTR_V2F || !a->v2f ||
                exr_f32_bits(a->v2f->x) != RFC_EXR_ZERO_F32_BITS ||
                exr_f32_bits(a->v2f->y) != RFC_EXR_ZERO_F32_BITS) {
                has_unpreserved = 1;
            }
            continue;
        }
        if (strcmp(a->name, "screenWindowWidth") == 0) {
            if (a->type != EXR_ATTR_FLOAT ||
                exr_f32_bits(a->f) != RFC_EXR_DEFAULT_SWW_BITS) {
                has_unpreserved = 1;
            }
            continue;
        }
        if (strcmp(a->name, "iccProfile") == 0) {
            if (a->type == EXR_ATTR_OPAQUE && a->opaque && a->type_name &&
                (strcmp(a->type_name, "iccProfile") == 0 ||
                 strcmp(a->type_name, "opaque") == 0)) {
                if (a->opaque->size < 0) {
                    exr_finish(&ctxt);
                    return RFC_ERR_INVALID_ARGUMENT;
                }
                icc_ptr = (const uint8_t *)a->opaque->packed_data;
                icc_len = (size_t)a->opaque->size;
                if (icc_len > 0u && !icc_ptr) {
                    exr_finish(&ctxt);
                    return RFC_ERR_INVALID_ARGUMENT;
                }
            } else if (a->type == EXR_ATTR_BYTES && a->bytes &&
                       (a->bytes->hint_length == 0u ||
                        (a->bytes->type_hint &&
                         ((a->bytes->hint_length == 10u &&
                           memcmp(a->bytes->type_hint, "iccProfile", 10u) ==
                               0) ||
                          (a->bytes->hint_length == 3u &&
                           memcmp(a->bytes->type_hint, "icc", 3u) == 0))))) {
                icc_ptr = a->bytes->data;
                icc_len = a->bytes->size;
                if (icc_len > 0u && !icc_ptr) {
                    exr_finish(&ctxt);
                    return RFC_ERR_INVALID_ARGUMENT;
                }
            } else {
                has_unpreserved = 1;
            }
            continue;
        }
        has_unpreserved = 1;
    }

    if (icc_len > 0u) {
        if (icc_len > limits->max_metadata_bytes || icc_len > RFC_MAX_ICC_BYTES) {
            exr_finish(&ctxt);
            rfc_exec_set_detail(exec,
                                "OpenEXR iccProfile exceeds metadata limit");
            return RFC_ERR_LIMIT_EXCEEDED;
        }
    }

    if (enforce_preserve_attrs && has_unpreserved) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(
            exec,
            "OpenEXR has non-default required attributes, non-canonical "
            "channel pLinear hints, or extra attributes not preserved under "
            "metadata=preserve");
        return RFC_ERR_METADATA_POLICY;
    }

    out_info->layout = layout;
    out_info->data_window.x_min = dw.min.x;
    out_info->data_window.y_min = dw.min.y;
    out_info->data_window.x_max = dw.max.x;
    out_info->data_window.y_max = dw.max.y;
    out_info->display_window.x_min = disp.min.x;
    out_info->display_window.y_min = disp.min.y;
    out_info->display_window.x_max = disp.max.x;
    out_info->display_window.y_max = disp.max.y;
    out_info->storage = storage;
    out_info->pixel_type = first_pt;
    out_info->compression = comp;
    out_info->num_channels = (uint32_t)chlist->num_channels;
    out_info->ch_bytes = (first_pt == EXR_PIXEL_HALF) ? 2u : 4u;
    out_info->frame_bytes = frame_bytes;
    out_info->icc_ptr = icc_ptr;
    out_info->icc_len = icc_len;
    out_info->has_unpreserved_attrs = has_unpreserved;
    *out_ctxt = ctxt;
    return RFC_OK;
}

/* ------------------------------------------------------------------------ */
/* Session lifecycle: open, close, cancel, probe                            */
/* ------------------------------------------------------------------------ */

static rfc_status exr_open_session(const rfc_exec_context *exec,
                                   void **out_session) {
    (void)exec;
    if (!out_session) {
        return RFC_ERR_INVALID_ARGUMENT;
    }
    exr_session *s = (exr_session *)calloc(1u, sizeof(*s));
    if (!s) {
        return RFC_ERR_OUT_OF_MEMORY;
    }
    atomic_init(&s->cancelled, 0);
    *out_session = s;
    return RFC_OK;
}

static void exr_close_session(void *session) {
    free(session);
}

static void exr_cancel_session(void *session) {
    exr_session *s = (exr_session *)session;
    if (!s) {
        return;
    }
    atomic_store_explicit(&s->cancelled, 1, memory_order_release);
}

static rfc_status exr_probe_session(void *session,
                                    const rfc_exec_context *exec,
                                    const uint8_t *bytes,
                                    size_t len,
                                    rfc_image_probe *out_probe) {
    if (!session || !out_probe) {
        return RFC_ERR_INVALID_ARGUMENT;
    }
    memset(out_probe, 0, sizeof(*out_probe));

    rfc_limits lim_def;
    const rfc_limits *limits = exr_limits_of(exec, &lim_def);
    const rfc_allocator *alloc = exr_alloc_of(exec);

    exr_tls_state tls_prev = exr_tls_push(exec ? exec->budget : NULL);

    exr_read_stream rs;
    exr_context_t ctxt = NULL;
    exr_parsed_info info;
    rfc_status st = exr_open_and_inspect((const exr_session *)session, exec,
                                         limits, bytes, len, 0, &rs, &ctxt,
                                         &info);
    if (st != RFC_OK) {
        exr_tls_pop(tls_prev);
        return st;
    }

    uint8_t *icc_copy = NULL;
    if (info.icc_len > 0u && info.icc_ptr) {
        /* alloc is already the job's budget allocator in scheduled jobs. */
        icc_copy = (uint8_t *)alloc->alloc(alloc->ctx, info.icc_len);
        if (!icc_copy) {
            exr_finish(&ctxt);
            exr_tls_pop(tls_prev);
            return RFC_ERR_OUT_OF_MEMORY;
        }
        memcpy(icc_copy, info.icc_ptr, info.icc_len);
    }

    exr_finish(&ctxt);
    exr_tls_pop(tls_prev);

    out_probe->frame_count = 1u;
    out_probe->first_frame = info.layout;
    out_probe->total_pixels =
        (uint64_t)info.layout.width * (uint64_t)info.layout.height;
    out_probe->total_decoded_bytes = info.frame_bytes;
    out_probe->container_meta.has_windows = 1u;
    out_probe->container_meta.data_window = info.data_window;
    out_probe->container_meta.display_window = info.display_window;
    out_probe->container_meta.icc = icc_copy;
    out_probe->container_meta.icc_len = icc_copy ? info.icc_len : 0u;
    return RFC_OK;
}

/* ------------------------------------------------------------------------ */
/* Decode session                                                           */
/* ------------------------------------------------------------------------ */

static int exr_channel_slot(const char *name) {
    if (!name || name[1] != '\0') {
        return -1;
    }
    if (name[0] == 'R') return 0;
    if (name[0] == 'G') return 1;
    if (name[0] == 'B') return 2;
    if (name[0] == 'A') return 3;
    return -1;
}

typedef struct exr_zstd_run_args {
    exr_context_t ctxt;
    exr_decode_pipeline_t *dec;
    rfc_budget *budget;
    exr_result_t rc;
    int oom;
} exr_zstd_run_args;

#if defined(_WIN32)
static DWORD WINAPI exr_zstd_decode_thread(LPVOID arg) {
    exr_zstd_run_args *a = (exr_zstd_run_args *)arg;
    exr_tls_state prev = exr_tls_push(a->budget);
    a->rc = exr_decoding_run(a->ctxt, 0, a->dec);
    a->oom = g_tls_exr.oom;
    exr_tls_pop(prev);
    return 0;
}
#else
static void *exr_zstd_decode_thread(void *arg) {
    exr_zstd_run_args *a = (exr_zstd_run_args *)arg;
    exr_tls_state prev = exr_tls_push(a->budget);
    a->rc = exr_decoding_run(a->ctxt, 0, a->dec);
    a->oom = g_tls_exr.oom;
    exr_tls_pop(prev);
    return NULL;
}
#endif

static exr_result_t exr_decoding_run_checked(exr_context_t ctxt,
                                             exr_decode_pipeline_t *dec,
                                             exr_compression_t comp) {
    if (comp == EXR_COMPRESSION_ZSTD) {
        /* OpenEXRCore's internal_zstd.c caches cctx/dctx/shuffle_buf in TLS
         * until thread exit; run ZSTD decode on a short-lived joined thread so
         * the TLS cache is reclaimed before releasing our scratch reservation. */
        exr_zstd_run_args args;
        memset(&args, 0, sizeof(args));
        args.ctxt = ctxt;
        args.dec = dec;
        args.budget = g_tls_exr.budget;
        args.rc = EXR_ERR_OUT_OF_MEMORY;
#if defined(_WIN32)
        HANDLE th = CreateThread(NULL, 0, exr_zstd_decode_thread, &args, 0, NULL);
        if (!th) {
            return EXR_ERR_OUT_OF_MEMORY;
        }
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
#else
        pthread_t th;
        if (pthread_create(&th, NULL, exr_zstd_decode_thread, &args) != 0) {
            return EXR_ERR_OUT_OF_MEMORY;
        }
        pthread_join(th, NULL);
#endif
        if (args.oom) {
            g_tls_exr.oom = 1;
        }
        return args.rc;
    }
    g_tls_exr.in_run = 1;
    exr_result_t rc = exr_decoding_run(ctxt, 0, dec);
    g_tls_exr.in_run = 0;
    return rc;
}

static rfc_status exr_bind_decode_channels(exr_decode_pipeline_t *dec,
                                           uint8_t *base_ptr,
                                           size_t row_stride,
                                           uint32_t num_channels,
                                           uint32_t ch_bytes,
                                           exr_pixel_type_t pixel_type) {
    int32_t pixel_stride = (int32_t)(num_channels * ch_bytes);
    int32_t line_stride = (int32_t)row_stride;
    for (int16_t ci = 0; ci < dec->channel_count; ci++) {
        int slot = exr_channel_slot(dec->channels[ci].channel_name);
        if (slot < 0 || (uint32_t)slot >= num_channels) {
            return RFC_ERR_UNSUPPORTED_SAMPLE;
        }
        dec->channels[ci].decode_to_ptr =
            base_ptr + (size_t)slot * (size_t)ch_bytes;
        dec->channels[ci].user_pixel_stride = pixel_stride;
        dec->channels[ci].user_line_stride = line_stride;
        dec->channels[ci].user_bytes_per_element = (int16_t)ch_bytes;
        dec->channels[ci].user_data_type = (uint16_t)pixel_type;
    }
    return RFC_OK;
}

static rfc_status exr_decode_session(void *session,
                                     const rfc_exec_context *exec,
                                     const uint8_t *bytes,
                                     size_t len,
                                     const rfc_setting_value *settings,
                                     size_t setting_count,
                                     rfc_frame **out_frames,
                                     size_t *out_count,
                                     rfc_metadata *out_meta) {
    if (!session || !out_frames || !out_count) {
        return RFC_ERR_INVALID_ARGUMENT;
    }
    *out_frames = NULL;
    *out_count = 0u;
    if (out_meta) {
        memset(out_meta, 0, sizeof(*out_meta));
    }

    rfc_exactness_class exactness = RFC_EXACT_PIXEL_EXACT;
    rfc_metadata_policy meta_policy = RFC_META_POLICY_PRESERVE;
    rfc_status st =
        exr_parse_settings(settings, setting_count, &exactness, &meta_policy);
    if (st != RFC_OK) {
        return st;
    }

    rfc_limits lim_def;
    const rfc_limits *limits = exr_limits_of(exec, &lim_def);
    const rfc_allocator *alloc = exr_alloc_of(exec);

    exr_tls_state tls_prev = exr_tls_push(exec ? exec->budget : NULL);

    exr_read_stream rs;
    exr_context_t ctxt = NULL;
    exr_parsed_info info;
    st = exr_open_and_inspect((const exr_session *)session, exec, limits, bytes,
                              len, meta_policy == RFC_META_POLICY_PRESERVE, &rs,
                              &ctxt, &info);
    if (st != RFC_OK) {
        exr_tls_pop(tls_prev);
        return st;
    }

    /* Tier-1 chunk table validation precedes frame allocation so truncated or
     * out-of-range offset tables fail with frame_alloc_calls == 0. */
    exr_result_t rc = exr_validate_chunk_table(ctxt, 0);
    if (rs.cancelled || exr_is_cancelled(session, exec)) {
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        return RFC_ERR_CANCELLED;
    }
    if (rc != EXR_ERR_SUCCESS) {
        exr_finish(&ctxt);
        rfc_exec_set_detail(exec,
                            "incomplete or corrupt OpenEXR chunk offset table");
        st = exr_map_result(rc);
        exr_tls_pop(tls_prev);
        return st;
    }

    int32_t chunk_count = 0;
    uint64_t max_chunk_unpacked = 0u;
    if (exr_get_chunk_count(ctxt, 0, &chunk_count) != EXR_ERR_SUCCESS ||
        chunk_count <= 0 ||
        exr_get_chunk_unpacked_size(ctxt, 0, &max_chunk_unpacked) !=
            EXR_ERR_SUCCESS ||
        max_chunk_unpacked == 0u) {
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        rfc_exec_set_detail(exec, "invalid OpenEXR chunk sizing");
        return RFC_ERR_INVALID_ARGUMENT;
    }

    /* Tier-1 structural chunk-header pre-validation: verify every scanline or
     * tile chunk header (coordinates, extents, file bounds) BEFORE allocating
     * any pixel frame buffer. */
    if (info.storage == EXR_STORAGE_SCANLINE) {
        int32_t lines_per_chunk = 0;
        if (exr_get_scanlines_per_chunk(ctxt, 0, &lines_per_chunk) !=
                EXR_ERR_SUCCESS ||
            lines_per_chunk <= 0) {
            exr_finish(&ctxt);
            exr_tls_pop(tls_prev);
            rfc_exec_set_detail(exec, "invalid OpenEXR scanlines per chunk");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        for (int64_t y = info.data_window.y_min;
             y <= info.data_window.y_max; y += (int64_t)lines_per_chunk) {
            if (exr_is_cancelled(session, exec)) {
                exr_finish(&ctxt);
                exr_tls_pop(tls_prev);
                return RFC_ERR_CANCELLED;
            }
            exr_chunk_info_t cinfo;
            memset(&cinfo, 0, sizeof(cinfo));
            rc = exr_read_scanline_chunk_info(ctxt, 0, (int)y, &cinfo);
            if (rs.cancelled || exr_is_cancelled(session, exec)) {
                exr_finish(&ctxt);
                exr_tls_pop(tls_prev);
                return RFC_ERR_CANCELLED;
            }
            if (rc != EXR_ERR_SUCCESS) {
                st = exr_map_result(rc);
                exr_finish(&ctxt);
                exr_tls_pop(tls_prev);
                rfc_exec_set_detail(exec,
                                    "corrupt OpenEXR scanline chunk header");
                return st;
            }
            if (cinfo.start_y < info.data_window.y_min ||
                cinfo.height <= 0 ||
                (int64_t)cinfo.start_y + (int64_t)cinfo.height - 1 >
                    (int64_t)info.data_window.y_max ||
                cinfo.width != (int32_t)info.layout.width ||
                cinfo.data_offset > (uint64_t)len ||
                cinfo.packed_size > (uint64_t)len - cinfo.data_offset) {
                exr_finish(&ctxt);
                exr_tls_pop(tls_prev);
                rfc_exec_set_detail(exec,
                                    "OpenEXR scanline chunk header out of bounds");
                return RFC_ERR_INVALID_ARGUMENT;
            }
        }
    } else {
        int32_t tx_cnt = 0, ty_cnt = 0;
        int32_t tile_w = 0, tile_h = 0;
        if (exr_get_tile_counts(ctxt, 0, 0, 0, &tx_cnt, &ty_cnt) !=
                EXR_ERR_SUCCESS ||
            exr_get_tile_sizes(ctxt, 0, 0, 0, &tile_w, &tile_h) !=
                EXR_ERR_SUCCESS ||
            tx_cnt <= 0 || ty_cnt <= 0 || tile_w <= 0 || tile_h <= 0) {
            exr_finish(&ctxt);
            exr_tls_pop(tls_prev);
            rfc_exec_set_detail(exec, "invalid OpenEXR tile geometry");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        for (int32_t ty = 0; ty < ty_cnt; ty++) {
            for (int32_t tx = 0; tx < tx_cnt; tx++) {
                if (exr_is_cancelled(session, exec)) {
                    exr_finish(&ctxt);
                    exr_tls_pop(tls_prev);
                    return RFC_ERR_CANCELLED;
                }
                exr_chunk_info_t cinfo;
                memset(&cinfo, 0, sizeof(cinfo));
                rc = exr_read_tile_chunk_info(ctxt, 0, tx, ty, 0, 0, &cinfo);
                if (rs.cancelled || exr_is_cancelled(session, exec)) {
                    exr_finish(&ctxt);
                    exr_tls_pop(tls_prev);
                    return RFC_ERR_CANCELLED;
                }
                if (rc != EXR_ERR_SUCCESS) {
                    st = exr_map_result(rc);
                    exr_finish(&ctxt);
                    exr_tls_pop(tls_prev);
                    rfc_exec_set_detail(exec,
                                        "corrupt OpenEXR tile chunk header");
                    return st;
                }
                int64_t px = (int64_t)tx * (int64_t)tile_w;
                int64_t py = (int64_t)ty * (int64_t)tile_h;
                if (px < 0 || py < 0 || cinfo.width <= 0 || cinfo.height <= 0 ||
                    px + (int64_t)cinfo.width > (int64_t)info.layout.width ||
                    py + (int64_t)cinfo.height > (int64_t)info.layout.height ||
                    cinfo.data_offset > (uint64_t)len ||
                    cinfo.packed_size > (uint64_t)len - cinfo.data_offset) {
                    exr_finish(&ctxt);
                    exr_tls_pop(tls_prev);
                    rfc_exec_set_detail(exec,
                                        "OpenEXR tile chunk header out of bounds");
                    return RFC_ERR_INVALID_ARGUMENT;
                }
            }
        }
    }

    /* OpenEXRCore's own header, variable-sized attributes (including ICC),
     * offset table, and decode pipeline buffers are already live-budgeted via
     * exr_core_alloc_fn; reserve additional scratch for sub-compressor states
     * (libdeflate/zstd/openjph) that allocate outside OpenEXRCore's hook. */
    uint64_t scratch64 = 0u;
    if (!exr_mul_u64(max_chunk_unpacked, 2ull, &scratch64) ||
        !exr_add_u64(scratch64, (uint64_t)RFC_EXR_HEADER_BUDGET_BASE,
                     &scratch64) ||
        scratch64 > (uint64_t)SIZE_MAX) {
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        return RFC_ERR_OVERFLOW;
    }

    exr_budget_guard bguard;
    st = exr_reserve_budget(exec, (size_t)scratch64, &bguard);
    if (st != RFC_OK) {
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        rfc_exec_set_detail(
            exec, "OpenEXR decode scratch exceeds job memory budget");
        return st;
    }

    if (exr_is_cancelled(session, exec)) {
        exr_release_budget(&bguard);
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        return RFC_ERR_CANCELLED;
    }

    rfc_metadata frame_meta;
    memset(&frame_meta, 0, sizeof(frame_meta));
    frame_meta.has_windows = 1u;
    frame_meta.data_window = info.data_window;
    frame_meta.display_window = info.display_window;
    /* Always report the source's embedded ICC inventory on decode so
     * metadata=strip jobs accurately record stripped_items; exr_encode_session
     * enforces strip by omitting iccProfile on output. */
    if (info.icc_len > 0u && info.icc_ptr) {
        frame_meta.icc = info.icc_ptr;
        frame_meta.icc_len = info.icc_len;
    }

    rfc_frame *frames = (rfc_frame *)alloc->alloc(alloc->ctx, sizeof(*frames));
    if (!frames) {
        exr_release_budget(&bguard);
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        return RFC_ERR_OUT_OF_MEMORY;
    }
    memset(frames, 0, sizeof(*frames));

    st = exec ? rfc_exec_alloc_frame(exec, &frames[0], &info.layout,
                                     &frame_meta)
              : rfc_frame_alloc(&frames[0], &info.layout, &frame_meta, alloc);
    if (st != RFC_OK) {
        alloc->free(alloc->ctx, frames);
        exr_release_budget(&bguard);
        exr_finish(&ctxt);
        exr_tls_pop(tls_prev);
        return st;
    }

    exr_decode_pipeline_t dec;
    memset(&dec, 0, sizeof(dec));
    dec.pipe_size = sizeof(dec);
    int dec_inited = 0;
    size_t bpp = (size_t)info.num_channels * (size_t)info.ch_bytes;

    if (info.storage == EXR_STORAGE_SCANLINE) {
        int32_t lines_per_chunk = 0;
        if (exr_get_scanlines_per_chunk(ctxt, 0, &lines_per_chunk) !=
                EXR_ERR_SUCCESS ||
            lines_per_chunk <= 0) {
            st = RFC_ERR_INVALID_ARGUMENT;
        } else {
            for (int64_t y = info.data_window.y_min;
                 y <= info.data_window.y_max; y += (int64_t)lines_per_chunk) {
                if (exr_is_cancelled(session, exec)) {
                    st = RFC_ERR_CANCELLED;
                    break;
                }
                exr_run_test_hook();
                if (exr_is_cancelled(session, exec)) {
                    st = RFC_ERR_CANCELLED;
                    break;
                }
                exr_chunk_info_t cinfo;
                memset(&cinfo, 0, sizeof(cinfo));
                rc = exr_read_scanline_chunk_info(ctxt, 0, (int)y, &cinfo);
                if (rs.cancelled || exr_is_cancelled(session, exec)) {
                    st = RFC_ERR_CANCELLED;
                    break;
                }
                if (rc != EXR_ERR_SUCCESS) {
                    st = exr_map_result(rc);
                    rfc_exec_set_detail(exec,
                                        "corrupt OpenEXR scanline chunk header");
                    break;
                }
                if (cinfo.start_y < info.data_window.y_min ||
                    cinfo.height <= 0 ||
                    (int64_t)cinfo.start_y + (int64_t)cinfo.height - 1 >
                        (int64_t)info.data_window.y_max ||
                    cinfo.width != (int32_t)info.layout.width) {
                    st = RFC_ERR_INVALID_ARGUMENT;
                    rfc_exec_set_detail(exec,
                                        "OpenEXR scanline chunk out of bounds");
                    break;
                }
                if (!dec_inited) {
                    rc = exr_decoding_initialize(ctxt, 0, &cinfo, &dec);
                    if (rc != EXR_ERR_SUCCESS) {
                        st = exr_map_result(rc);
                        break;
                    }
                    dec_inited = 1;
                } else {
                    rc = exr_decoding_update(ctxt, 0, &cinfo, &dec);
                    if (rc != EXR_ERR_SUCCESS) {
                        st = exr_map_result(rc);
                        break;
                    }
                }
                uint64_t row_idx =
                    (uint64_t)((int64_t)cinfo.start_y -
                               (int64_t)info.data_window.y_min);
                uint8_t *dst_ptr =
                    frames[0].data + row_idx * info.layout.stride_bytes;
                st = exr_bind_decode_channels(&dec, dst_ptr,
                                              info.layout.stride_bytes,
                                              info.num_channels, info.ch_bytes,
                                              info.pixel_type);
                if (st != RFC_OK) {
                    break;
                }
                rc = exr_decoding_choose_default_routines(ctxt, 0, &dec);
                if (rc != EXR_ERR_SUCCESS) {
                    st = exr_map_result(rc);
                    break;
                }
                rc = exr_decoding_run_checked(ctxt, &dec, info.compression);
                if (rs.cancelled || exr_is_cancelled(session, exec)) {
                    st = RFC_ERR_CANCELLED;
                    break;
                }
                if (rc != EXR_ERR_SUCCESS) {
                    st = exr_map_result(rc);
                    rfc_exec_set_detail(
                        exec, "corrupt or undecodable OpenEXR scanline chunk");
                    break;
                }
            }
        }
    } else {
        int32_t tx_cnt = 0, ty_cnt = 0;
        int32_t tile_w = 0, tile_h = 0;
        if (exr_get_tile_counts(ctxt, 0, 0, 0, &tx_cnt, &ty_cnt) !=
                EXR_ERR_SUCCESS ||
            exr_get_tile_sizes(ctxt, 0, 0, 0, &tile_w, &tile_h) !=
                EXR_ERR_SUCCESS ||
            tx_cnt <= 0 || ty_cnt <= 0 || tile_w <= 0 || tile_h <= 0) {
            st = RFC_ERR_INVALID_ARGUMENT;
        } else {
            for (int32_t ty = 0; ty < ty_cnt && st == RFC_OK; ty++) {
                for (int32_t tx = 0; tx < tx_cnt && st == RFC_OK; tx++) {
                    if (exr_is_cancelled(session, exec)) {
                        st = RFC_ERR_CANCELLED;
                        break;
                    }
                    exr_run_test_hook();
                    if (exr_is_cancelled(session, exec)) {
                        st = RFC_ERR_CANCELLED;
                        break;
                    }
                    exr_chunk_info_t cinfo;
                    memset(&cinfo, 0, sizeof(cinfo));
                    rc = exr_read_tile_chunk_info(ctxt, 0, tx, ty, 0, 0, &cinfo);
                    if (rs.cancelled || exr_is_cancelled(session, exec)) {
                        st = RFC_ERR_CANCELLED;
                        break;
                    }
                    if (rc != EXR_ERR_SUCCESS) {
                        st = exr_map_result(rc);
                        rfc_exec_set_detail(
                            exec, "corrupt OpenEXR tile chunk header");
                        break;
                    }
                    int64_t px = (int64_t)tx * (int64_t)tile_w;
                    int64_t py = (int64_t)ty * (int64_t)tile_h;
                    if (px < 0 || py < 0 || cinfo.width <= 0 ||
                        cinfo.height <= 0 ||
                        px + (int64_t)cinfo.width >
                            (int64_t)info.layout.width ||
                        py + (int64_t)cinfo.height >
                            (int64_t)info.layout.height) {
                        st = RFC_ERR_INVALID_ARGUMENT;
                        rfc_exec_set_detail(exec,
                                            "OpenEXR tile chunk out of bounds");
                        break;
                    }
                    if (!dec_inited) {
                        rc = exr_decoding_initialize(ctxt, 0, &cinfo, &dec);
                        if (rc != EXR_ERR_SUCCESS) {
                            st = exr_map_result(rc);
                            break;
                        }
                        dec_inited = 1;
                    } else {
                        rc = exr_decoding_update(ctxt, 0, &cinfo, &dec);
                        if (rc != EXR_ERR_SUCCESS) {
                            st = exr_map_result(rc);
                            break;
                        }
                    }
                    uint8_t *dst_ptr =
                        frames[0].data +
                        (size_t)py * info.layout.stride_bytes +
                        (size_t)px * bpp;
                    st = exr_bind_decode_channels(
                        &dec, dst_ptr, info.layout.stride_bytes,
                        info.num_channels, info.ch_bytes, info.pixel_type);
                    if (st != RFC_OK) {
                        break;
                    }
                    rc = exr_decoding_choose_default_routines(ctxt, 0, &dec);
                    if (rc != EXR_ERR_SUCCESS) {
                        st = exr_map_result(rc);
                        break;
                    }
                    rc = exr_decoding_run_checked(ctxt, &dec, info.compression);
                    if (rs.cancelled || exr_is_cancelled(session, exec)) {
                        st = RFC_ERR_CANCELLED;
                        break;
                    }
                    if (rc != EXR_ERR_SUCCESS) {
                        st = exr_map_result(rc);
                        rfc_exec_set_detail(
                            exec, "corrupt or undecodable OpenEXR tile chunk");
                        break;
                    }
                }
            }
        }
    }

    if (dec_inited) {
        exr_decoding_destroy(ctxt, &dec);
    }
    exr_finish(&ctxt);
    exr_release_budget(&bguard);
    exr_tls_pop(tls_prev);

    if (st != RFC_OK) {
        rfc_frame_free(&frames[0]);
        alloc->free(alloc->ctx, frames);
        return st;
    }

    *out_frames = frames;
    *out_count = 1u;
    if (out_meta) {
        out_meta->has_windows = 1u;
        out_meta->data_window = info.data_window;
        out_meta->display_window = info.display_window;
        out_meta->icc = frames[0].metadata.icc;
        out_meta->icc_len = frames[0].metadata.icc_len;
    }
    return RFC_OK;
}

/* ------------------------------------------------------------------------ */
/* Encode session (always lossless EXR_COMPRESSION_ZIP scanline)            */
/* ------------------------------------------------------------------------ */

static rfc_status exr_encode_session(void *session,
                                     const rfc_exec_context *exec,
                                     const rfc_frame *frames,
                                     size_t frame_count,
                                     const rfc_metadata *meta,
                                     const rfc_setting_value *settings,
                                     size_t setting_count,
                                     rfc_encoded *out_encoded) {
    if (!session || !frames || frame_count == 0u || !out_encoded) {
        return RFC_ERR_INVALID_ARGUMENT;
    }
    memset(out_encoded, 0, sizeof(*out_encoded));

    if (frame_count != 1u) {
        rfc_exec_set_detail(exec,
                            "OpenEXR adapter encodes single-frame images only");
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }
    if (exr_is_cancelled(session, exec)) {
        return RFC_ERR_CANCELLED;
    }

    rfc_exactness_class exactness = RFC_EXACT_PIXEL_EXACT;
    rfc_metadata_policy meta_policy = RFC_META_POLICY_PRESERVE;
    rfc_status st =
        exr_parse_settings(settings, setting_count, &exactness, &meta_policy);
    if (st != RFC_OK) {
        return st;
    }
    if (exactness == RFC_EXACT_BYTE_IDENTICAL) {
        rfc_exec_set_detail(
            exec,
            "OpenEXR encoder cannot produce byte-identical re-encodes; use "
            "same-format copy");
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }
    if (exactness != RFC_EXACT_PIXEL_EXACT) {
        return RFC_ERR_UNSUPPORTED_COMBINATION;
    }

    const rfc_frame *fr = &frames[0];
    if (!fr->data) {
        return RFC_ERR_INVALID_ARGUMENT;
    }
    size_t req_bytes = 0u;
    st = rfc_layout_validate(&fr->layout, &req_bytes);
    if (st != RFC_OK) {
        return st;
    }
    if (fr->data_len < req_bytes) {
        return RFC_ERR_INVALID_ARGUMENT;
    }

    rfc_layout norm;
    st = rfc_layout_normalize_stride(&fr->layout, &norm);
    if (st != RFC_OK) {
        return st;
    }

    exr_pixel_type_t ptype = EXR_PIXEL_LAST_TYPE;
    uint32_t num_ch = 0u;
    uint32_t ch_bytes = 0u;
    uint32_t req_bps = 0u;
    switch (fr->layout.format) {
        case RFC_SAMPLE_RGB_HALF:
            ptype = EXR_PIXEL_HALF;
            num_ch = 3u;
            ch_bytes = 2u;
            req_bps = 16u;
            break;
        case RFC_SAMPLE_RGBA_HALF:
            ptype = EXR_PIXEL_HALF;
            num_ch = 4u;
            ch_bytes = 2u;
            req_bps = 16u;
            break;
        case RFC_SAMPLE_RGB_FLOAT:
            ptype = EXR_PIXEL_FLOAT;
            num_ch = 3u;
            ch_bytes = 4u;
            req_bps = 32u;
            break;
        case RFC_SAMPLE_RGBA_FLOAT:
            ptype = EXR_PIXEL_FLOAT;
            num_ch = 4u;
            ch_bytes = 4u;
            req_bps = 32u;
            break;
        default:
            rfc_exec_set_detail(
                exec,
                "OpenEXR requires RGB/RGBA 16-bit half or 32-bit float samples");
            return RFC_ERR_UNSUPPORTED_SAMPLE;
    }

    if (fr->layout.bits_per_sample != req_bps) {
        rfc_exec_set_detail(
            exec, "OpenEXR bits_per_sample must be 16 (HALF) or 32 (FLOAT)");
        return RFC_ERR_UNSUPPORTED_SAMPLE;
    }
    if (num_ch == 4u && fr->layout.alpha != RFC_ALPHA_PREMULTIPLIED) {
        rfc_exec_set_detail(
            exec,
            "OpenEXR RGBA requires premultiplied (associated) alpha (straight "
            "alpha refused)");
        return RFC_ERR_UNSUPPORTED_ALPHA;
    }
    if (num_ch == 3u && fr->layout.alpha != RFC_ALPHA_NONE) {
        rfc_exec_set_detail(exec, "OpenEXR RGB requires RFC_ALPHA_NONE");
        return RFC_ERR_UNSUPPORTED_ALPHA;
    }
    if (fr->layout.stride_bytes > (size_t)INT32_MAX) {
        return RFC_ERR_LIMIT_EXCEEDED;
    }

    rfc_limits lim_def;
    const rfc_limits *limits = exr_limits_of(exec, &lim_def);
    st = rfc_limits_check_image(limits, &norm, 1u);
    if (st != RFC_OK) {
        return st;
    }

    if ((fr->metadata.icc_len > 0u && !fr->metadata.icc) ||
        (fr->metadata.exif_len > 0u && !fr->metadata.exif) ||
        (fr->metadata.xmp_len > 0u && !fr->metadata.xmp) ||
        (meta && ((meta->icc_len > 0u && !meta->icc) ||
                  (meta->exif_len > 0u && !meta->exif) ||
                  (meta->xmp_len > 0u && !meta->xmp)))) {
        return RFC_ERR_INVALID_ARGUMENT;
    }

    const uint8_t *eff_icc = NULL;
    size_t eff_icc_len = 0u;
    const uint8_t *eff_exif = NULL;
    size_t eff_exif_len = 0u;
    const uint8_t *eff_xmp = NULL;
    size_t eff_xmp_len = 0u;
    rfc_orientation eff_ori = RFC_ORIENTATION_UNSPECIFIED;
    rfc_colorimetry eff_color;
    memset(&eff_color, 0, sizeof(eff_color));

    if (fr->metadata.icc_len > 0u && fr->metadata.icc) {
        eff_icc = fr->metadata.icc;
        eff_icc_len = fr->metadata.icc_len;
    } else if (meta && meta->icc_len > 0u && meta->icc) {
        eff_icc = meta->icc;
        eff_icc_len = meta->icc_len;
    }
    if (fr->metadata.exif_len > 0u && fr->metadata.exif) {
        eff_exif = fr->metadata.exif;
        eff_exif_len = fr->metadata.exif_len;
    } else if (meta && meta->exif_len > 0u && meta->exif) {
        eff_exif = meta->exif;
        eff_exif_len = meta->exif_len;
    }
    if (fr->metadata.xmp_len > 0u && fr->metadata.xmp) {
        eff_xmp = fr->metadata.xmp;
        eff_xmp_len = fr->metadata.xmp_len;
    } else if (meta && meta->xmp_len > 0u && meta->xmp) {
        eff_xmp = meta->xmp;
        eff_xmp_len = meta->xmp_len;
    }
    if (fr->metadata.orientation != RFC_ORIENTATION_UNSPECIFIED) {
        eff_ori = fr->metadata.orientation;
    } else if (meta && meta->orientation != RFC_ORIENTATION_UNSPECIFIED) {
        eff_ori = meta->orientation;
    }
    if (rfc_colorimetry_has_any(&fr->metadata.color)) {
        eff_color = fr->metadata.color;
    } else if (meta && rfc_colorimetry_has_any(&meta->color)) {
        eff_color = meta->color;
    }
    if (!rfc_colorimetry_is_valid(&eff_color) ||
        eff_ori > RFC_ORIENTATION_ROTATE_270) {
        return RFC_ERR_INVALID_ARGUMENT;
    }

    uint32_t eff_dur = fr->metadata.duration_ms
                           ? fr->metadata.duration_ms
                           : (meta ? meta->duration_ms : 0u);
    rfc_metadata check_m;
    memset(&check_m, 0, sizeof(check_m));
    check_m.icc = eff_icc;
    check_m.icc_len = eff_icc_len;
    check_m.orientation = eff_ori;
    check_m.duration_ms = eff_dur;
    check_m.color = eff_color;
    check_m.exif = eff_exif;
    check_m.exif_len = eff_exif_len;
    check_m.xmp = eff_xmp;
    check_m.xmp_len = eff_xmp_len;

    st = rfc_limits_check_metadata(limits, &check_m);
    if (st != RFC_OK) {
        return st;
    }

    if (!exec || !exec->job) {
        st = rfc_metadata_check_source_preflight(
            RFC_FORMAT_OPENEXR, meta_policy, exactness, meta, frames,
            frame_count, 0u, NULL);
        if (st != RFC_OK) {
            return st;
        }
    } else if (eff_dur > 0u) {
        return RFC_ERR_METADATA_POLICY;
    }

    /* Validate optional dataWindow/displayWindow (preserved under both
     * preserve and strip for OpenEXR output, never rebased). */
    exr_attr_box2i_t dw, disp;
    const rfc_metadata *win_src = NULL;
    if (fr->metadata.has_windows) {
        win_src = &fr->metadata;
    } else if (meta && meta->has_windows) {
        win_src = meta;
    }
    if (win_src) {
        if (win_src->data_window.x_min > win_src->data_window.x_max ||
            win_src->data_window.y_min > win_src->data_window.y_max ||
            win_src->display_window.x_min > win_src->display_window.x_max ||
            win_src->display_window.y_min > win_src->display_window.y_max) {
            rfc_exec_set_detail(exec, "invalid OpenEXR data/display window");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        int64_t dw_w = (int64_t)win_src->data_window.x_max -
                       (int64_t)win_src->data_window.x_min + 1;
        int64_t dw_h = (int64_t)win_src->data_window.y_max -
                       (int64_t)win_src->data_window.y_min + 1;
        if (dw_w != (int64_t)fr->layout.width ||
            dw_h != (int64_t)fr->layout.height) {
            rfc_exec_set_detail(
                exec, "OpenEXR data_window extents do not match layout size");
            return RFC_ERR_INVALID_ARGUMENT;
        }
        dw.min.x = win_src->data_window.x_min;
        dw.min.y = win_src->data_window.y_min;
        dw.max.x = win_src->data_window.x_max;
        dw.max.y = win_src->data_window.y_max;
        disp.min.x = win_src->display_window.x_min;
        disp.min.y = win_src->display_window.y_min;
        disp.max.x = win_src->display_window.x_max;
        disp.max.y = win_src->display_window.y_max;
    } else {
        dw.min.x = 0;
        dw.min.y = 0;
        dw.max.x = (int32_t)(fr->layout.width - 1u);
        dw.max.y = (int32_t)(fr->layout.height - 1u);
        disp = dw;
    }

    int write_icc =
        (meta_policy == RFC_META_POLICY_PRESERVE && eff_icc_len > 0u &&
         eff_icc != NULL);
    if (write_icc && eff_icc_len > (size_t)INT32_MAX) {
        return RFC_ERR_LIMIT_EXCEEDED;
    }

    /* Compute encode scratch budget covering sub-compressor (libdeflate) +
     * optional aligned row-staging buffer (OpenEXRCore's own context, header,
     * ICC, offset table, and encode pipeline buffers are live-budgeted via
     * exr_core_alloc_fn, and output buffer growth via exr_mem_write_fn). */
    uint64_t scan_bytes = 0u;
    uint64_t chunk_lines = (fr->layout.height < 16u) ? fr->layout.height : 16u;
    uint64_t chunk_unpacked = 0u;
    uint64_t enc_scratch = 0u;
    int need_stage =
        ((((uintptr_t)fr->data) % (uintptr_t)ch_bytes) != 0u) ||
        ((fr->layout.stride_bytes % (size_t)ch_bytes) != 0u);
    if (!exr_mul_u64((uint64_t)fr->layout.width,
                     (uint64_t)num_ch * (uint64_t)ch_bytes, &scan_bytes) ||
        !exr_mul_u64(scan_bytes, chunk_lines, &chunk_unpacked) ||
        !exr_mul_u64(chunk_unpacked, need_stage ? 3ull : 2ull, &enc_scratch) ||
        !exr_add_u64(enc_scratch, (uint64_t)RFC_EXR_HEADER_BUDGET_BASE,
                     &enc_scratch) ||
        enc_scratch > (uint64_t)SIZE_MAX ||
        scan_bytes > (uint64_t)INT32_MAX ||
        chunk_unpacked > (uint64_t)SIZE_MAX) {
        return RFC_ERR_OVERFLOW;
    }

    exr_budget_guard bguard;
    st = exr_reserve_budget(exec, (size_t)enc_scratch, &bguard);
    if (st != RFC_OK) {
        rfc_exec_set_detail(exec,
                            "OpenEXR encode scratch exceeds job memory budget");
        return st;
    }

    uint8_t *stage_buf = NULL;
    if (need_stage) {
        stage_buf = (uint8_t *)malloc((size_t)chunk_unpacked);
        if (!stage_buf) {
            exr_release_budget(&bguard);
            return RFC_ERR_OUT_OF_MEMORY;
        }
    }

    exr_tls_state tls_prev = exr_tls_push(exec ? exec->budget : NULL);

    const rfc_allocator *alloc = exr_alloc_of(exec);
    exr_write_stream ws;
    memset(&ws, 0, sizeof(ws));
    ws.alloc = alloc;
    ws.budget = exec ? exec->budget : NULL;
    ws.sess = (const exr_session *)session;
    ws.exec = exec;
    ws.max_output_bytes = (limits->max_compressed_bytes < (uint64_t)SIZE_MAX)
                              ? (size_t)limits->max_compressed_bytes
                              : SIZE_MAX;

    exr_context_initializer_t init = EXR_DEFAULT_CONTEXT_INITIALIZER;
    init.error_handler_fn = exr_silent_error_cb;
    init.alloc_fn = exr_core_alloc_fn;
    init.free_fn = exr_core_free_fn;
    init.user_data = &ws;
    init.write_fn = exr_mem_write_fn;

    exr_context_t ctxt = NULL;
    exr_result_t rc = exr_start_write(&ctxt, "memory.exr",
                                      EXR_WRITE_FILE_DIRECTLY, &init);
    if (rc != EXR_ERR_SUCCESS || !ctxt) {
        st = exr_map_result(rc);
        exr_tls_pop(tls_prev);
        free(stage_buf);
        exr_release_budget(&bguard);
        return st;
    }

    int part_idx = 0;
    exr_attr_v2f_t swc = {0.0f, 0.0f};
    rc = exr_add_part(ctxt, NULL, EXR_STORAGE_SCANLINE, &part_idx);
    if (rc == EXR_ERR_SUCCESS) {
        rc = exr_initialize_required_attr(
            ctxt, part_idx, &disp, &dw, 1.0f, &swc, 1.0f,
            EXR_LINEORDER_INCREASING_Y, EXR_COMPRESSION_ZIP);
    }
    if (rc == EXR_ERR_SUCCESS && num_ch == 4u) {
        rc = exr_add_channel(ctxt, part_idx, "A", ptype,
                             EXR_PERCEPTUALLY_LINEAR, 1, 1);
    }
    if (rc == EXR_ERR_SUCCESS) {
        rc = exr_add_channel(ctxt, part_idx, "B", ptype,
                             EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1);
    }
    if (rc == EXR_ERR_SUCCESS) {
        rc = exr_add_channel(ctxt, part_idx, "G", ptype,
                             EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1);
    }
    if (rc == EXR_ERR_SUCCESS) {
        rc = exr_add_channel(ctxt, part_idx, "R", ptype,
                             EXR_PERCEPTUALLY_LOGARITHMIC, 1, 1);
    }
    if (rc == EXR_ERR_SUCCESS && write_icc) {
        rc = exr_attr_set_user(ctxt, part_idx, "iccProfile", "iccProfile",
                               (int32_t)eff_icc_len, eff_icc);
    }
    if (rc == EXR_ERR_SUCCESS) {
        rc = exr_write_header(ctxt);
    }

    if (ws.cancelled || exr_is_cancelled(session, exec)) {
        st = RFC_ERR_CANCELLED;
    } else if (ws.limit_hit) {
        st = RFC_ERR_LIMIT_EXCEEDED;
    } else if (ws.oom) {
        st = RFC_ERR_OUT_OF_MEMORY;
    } else if (rc != EXR_ERR_SUCCESS) {
        st = exr_map_result(rc);
    }

    int32_t lines_per_chunk = 16;
    if (st == RFC_OK) {
        if (exr_get_scanlines_per_chunk(ctxt, part_idx, &lines_per_chunk) !=
                EXR_ERR_SUCCESS ||
            lines_per_chunk <= 0) {
            st = RFC_ERR_INVALID_ARGUMENT;
        }
    }

    exr_encode_pipeline_t enc;
    memset(&enc, 0, sizeof(enc));
    enc.pipe_size = sizeof(enc);
    int enc_inited = 0;
    int32_t pixel_stride = (int32_t)(num_ch * ch_bytes);
    int32_t line_stride = (int32_t)fr->layout.stride_bytes;

    for (int64_t y = dw.min.y; st == RFC_OK && y <= dw.max.y;
         y += (int64_t)lines_per_chunk) {
        if (exr_is_cancelled(session, exec)) {
            st = RFC_ERR_CANCELLED;
            break;
        }
        exr_run_test_hook();
        if (exr_is_cancelled(session, exec)) {
            st = RFC_ERR_CANCELLED;
            break;
        }
        exr_chunk_info_t cinfo;
        memset(&cinfo, 0, sizeof(cinfo));
        rc = exr_write_scanline_chunk_info(ctxt, part_idx, (int)y, &cinfo);
        if (rc != EXR_ERR_SUCCESS) {
            st = exr_map_result(rc);
            break;
        }
        if (!enc_inited) {
            rc = exr_encoding_initialize(ctxt, part_idx, &cinfo, &enc);
            if (rc != EXR_ERR_SUCCESS) {
                st = exr_map_result(rc);
                break;
            }
            enc_inited = 1;
        } else {
            rc = exr_encoding_update(ctxt, part_idx, &cinfo, &enc);
            if (rc != EXR_ERR_SUCCESS) {
                st = exr_map_result(rc);
                break;
            }
        }
        uint64_t row_idx = (uint64_t)(y - (int64_t)dw.min.y);
        const uint8_t *src_base =
            fr->data + row_idx * fr->layout.stride_bytes;
        int32_t chunk_line_stride = line_stride;
        if (need_stage) {
            if (cinfo.height <= 0 || (uint64_t)cinfo.height > chunk_lines) {
                st = RFC_ERR_INVALID_ARGUMENT;
                break;
            }
            for (int32_t dy = 0; dy < cinfo.height; dy++) {
                memcpy(stage_buf + (size_t)dy * (size_t)scan_bytes,
                       fr->data + (row_idx + (uint64_t)dy) *
                                      fr->layout.stride_bytes,
                       (size_t)scan_bytes);
            }
            src_base = stage_buf;
            chunk_line_stride = (int32_t)scan_bytes;
        }
        for (int16_t ci = 0; ci < enc.channel_count; ci++) {
            int slot = exr_channel_slot(enc.channels[ci].channel_name);
            if (slot < 0 || (uint32_t)slot >= num_ch) {
                st = RFC_ERR_INVALID_ARGUMENT;
                break;
            }
            enc.channels[ci].encode_from_ptr =
                src_base + (size_t)slot * (size_t)ch_bytes;
            enc.channels[ci].user_pixel_stride = pixel_stride;
            enc.channels[ci].user_line_stride = chunk_line_stride;
            enc.channels[ci].user_bytes_per_element = (int16_t)ch_bytes;
            enc.channels[ci].user_data_type = (uint16_t)ptype;
        }
        if (st != RFC_OK) {
            break;
        }
        rc = exr_encoding_choose_default_routines(ctxt, part_idx, &enc);
        if (rc != EXR_ERR_SUCCESS) {
            st = exr_map_result(rc);
            break;
        }
        g_tls_exr.in_run = 1;
        rc = exr_encoding_run(ctxt, part_idx, &enc);
        g_tls_exr.in_run = 0;
        if (ws.cancelled || exr_is_cancelled(session, exec)) {
            st = RFC_ERR_CANCELLED;
            break;
        }
        if (ws.limit_hit) {
            st = RFC_ERR_LIMIT_EXCEEDED;
            break;
        }
        if (ws.oom) {
            st = RFC_ERR_OUT_OF_MEMORY;
            break;
        }
        if (rc != EXR_ERR_SUCCESS) {
            st = exr_map_result(rc);
            break;
        }
    }

    if (enc_inited) {
        exr_encoding_destroy(ctxt, &enc);
    }
    rc = exr_finish(&ctxt);
    if (ws.budget && ws.budget_cap > 0u) {
        rfc_budget_release(ws.budget, ws.budget_cap);
        ws.budget_cap = 0u;
    }
    free(stage_buf);
    exr_release_budget(&bguard);

    if (st == RFC_OK) {
        if (ws.cancelled || exr_is_cancelled(session, exec)) {
            st = RFC_ERR_CANCELLED;
        } else if (ws.limit_hit) {
            st = RFC_ERR_LIMIT_EXCEEDED;
        } else if (ws.oom) {
            st = RFC_ERR_OUT_OF_MEMORY;
        } else if (rc != EXR_ERR_SUCCESS || !ws.data || ws.len == 0u) {
            st = exr_map_result(rc != EXR_ERR_SUCCESS ? rc : EXR_ERR_WRITE_IO);
        }
    }
    exr_tls_pop(tls_prev);

    if (st != RFC_OK) {
        if (ws.data) {
            alloc->free(alloc->ctx, ws.data);
        }
        return st;
    }

    out_encoded->data = ws.data;
    out_encoded->len = ws.len;
    out_encoded->allocator = alloc;
    return RFC_OK;
}

/* ------------------------------------------------------------------------ */
/* Registration                                                             */
/* ------------------------------------------------------------------------ */

static const rfc_session_adapter k_exr_adapter = {
    RFC_CODEC_ABI_VERSION,
    RFC_FORMAT_OPENEXR,
    exr_open_session,
    exr_close_session,
    exr_probe_session,
    exr_encode_session,
    exr_decode_session,
    exr_cancel_session,
    NULL
};

rfc_status rfc_codecs_register_exr(void) {
    return rfc_registry_register_session(&k_exr_adapter);
}

rfc_status rfc_codecs_unregister_exr(void) {
    return rfc_registry_unregister_session(RFC_FORMAT_OPENEXR);
}
