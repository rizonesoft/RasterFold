/* Contract tests for the converter pixel/registry ABI (D10 T01 section 1).
 * Built and run by scripts/check-converter.py --case contract. */
#include "rfc_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static size_t alloc_calls = 0;
static void *counting_alloc(void *ctx, size_t size) {
    (void)ctx; alloc_calls++; return malloc(size ? size : 1);
}
static void counting_free(void *ctx, void *ptr) { (void)ctx; free(ptr); }

static rfc_status fake_probe(void *ctx, const uint8_t *d, size_t n) {
    (void)ctx; (void)d; (void)n; return RFC_OK;
}
static rfc_status fake_encode(void *ctx, const rfc_frame *in,
                              const rfc_setting_value *s, size_t n,
                              const rfc_allocator *a, rfc_encoded *out) {
    (void)ctx; (void)in; (void)s; (void)n; (void)a; (void)out; return RFC_OK;
}
static rfc_status fake_decode(void *ctx, const rfc_encoded *in,
                              const rfc_setting_value *s, size_t n,
                              const rfc_allocator *a, rfc_frame *out) {
    (void)ctx; (void)in; (void)s; (void)n; (void)a; (void)out; return RFC_OK;
}
static rfc_status fake_cancel(void *ctx) { (void)ctx; return RFC_OK; }
static void fake_free(void *ctx) { (void)ctx; }

static void dump_registry(void) {
    for (size_t i = 0; i < rfc_registry_count(); i++) {
        const rfc_capability *c = rfc_registry_at(i);
        printf("%s|%s|%s|%s|%s|%s|%d|%d|", c->name, c->provider, c->owner,
               c->extension_owner ? c->extension_owner : "-",
               c->availability == RFC_AVAILABILITY_USABLE ? "usable" : "planned",
               c->unavailable_reason ? c->unavailable_reason : "-",
               c->can_read, c->can_write);
        for (size_t j = 0; j < c->sample_count; j++) printf("%s,", rfc_sample_name(c->samples[j]));
        printf("|");
        for (size_t j = 0; j < c->setting_count; j++) {
            const rfc_setting_def *s = &c->settings[j];
            printf("%s:%s:%s:", s->id, s->type, s->default_value);
            for (size_t k = 0; k < s->allowed_count; k++) printf("%s,", s->allowed[k]);
            printf(":%lld:%lld:%s;", (long long)s->min_value, (long long)s->max_value,
                   s->refusal_reason);
        }
        printf("|");
        for (size_t j = 0; j < c->rule_count; j++) {
            const rfc_combination_rule *r = &c->rules[j];
            printf("%s=%s&%s=%s:%s;", r->setting_a, r->value_a,
                   r->setting_b ? r->setting_b : "-", r->value_b ? r->value_b : "-",
                   r->reason);
        }
        printf("|");
        if (c->metadata_items & RFC_META_ITEM_ICC) printf("icc,");
        if (c->metadata_items & RFC_META_ITEM_ORIENTATION) printf("orientation,");
        if (c->metadata_items & RFC_META_ITEM_FRAME_TIMING) printf("frame-timing,");
        if (c->metadata_items & RFC_META_ITEM_EXIF) printf("exif,");
        if (c->metadata_items & RFC_META_ITEM_XMP) printf("xmp,");
        printf("\n");
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "dump") == 0) { dump_registry(); return 0; }
    rfc_allocator alloc = {counting_alloc, counting_free, NULL};

    /* Valid layout succeeds and reports the total. */
    rfc_layout good = {RFC_SAMPLE_RGB8, RFC_ALPHA_NONE, 4, 3, 12, 8};
    size_t total = 0;
    CHECK(rfc_layout_validate(&good, &total) == RFC_OK && total == 36);

    /* Refusals happen before allocation: the counting allocator must
     * record zero calls across every refusal below. */
    alloc_calls = 0;
    rfc_frame frame;
    rfc_layout bad_stride = {RFC_SAMPLE_RGB8, RFC_ALPHA_NONE, 4, 3, 11, 8};
    CHECK(rfc_frame_alloc(&frame, &bad_stride, NULL, &alloc) == RFC_ERR_INVALID_ARGUMENT);
    rfc_layout overflow = {RFC_SAMPLE_RGBA16, RFC_ALPHA_STRAIGHT, 10, 3, SIZE_MAX / 2, 16};
    CHECK(rfc_frame_alloc(&frame, &overflow, NULL, &alloc) == RFC_ERR_OVERFLOW);
    rfc_layout bad_alpha_value = {RFC_SAMPLE_RGBA8, (rfc_alpha_mode)99, 2, 2, 8, 8};
    CHECK(rfc_frame_alloc(&frame, &bad_alpha_value, NULL, &alloc) == RFC_ERR_UNSUPPORTED_ALPHA);
    rfc_layout bad_alpha = {RFC_SAMPLE_RGB8, RFC_ALPHA_STRAIGHT, 2, 2, 6, 8};
    CHECK(rfc_frame_alloc(&frame, &bad_alpha, NULL, &alloc) == RFC_ERR_UNSUPPORTED_ALPHA);
    rfc_layout zero = {RFC_SAMPLE_RGB8, RFC_ALPHA_NONE, 0, 2, 0, 8};
    CHECK(rfc_frame_alloc(&frame, &zero, NULL, &alloc) == RFC_ERR_INVALID_ARGUMENT);
    rfc_layout bad_depth = {RFC_SAMPLE_RGB16, RFC_ALPHA_NONE, 2, 2, 12, 24};
    CHECK(rfc_frame_alloc(&frame, &bad_depth, NULL, &alloc) == RFC_ERR_UNSUPPORTED_SAMPLE);
    rfc_layout ten_bit = {RFC_SAMPLE_RGB16, RFC_ALPHA_NONE, 2, 2, 12, 10};
    size_t ten_total = 0;
    CHECK(rfc_layout_validate(&ten_bit, &ten_total) == RFC_OK && ten_total == 24);
    CHECK(alloc_calls == 0);

    /* A valid frame allocates, owns copies of ICC/EXIF/XMP bytes, and frees. */
    uint8_t icc[4] = {1, 2, 3, 4};
    uint8_t exif_b[8] = {'I', 'I', 0x2A, 0x00, 8, 0, 0, 0};
    uint8_t xmp_b[6] = {'<', 'x', '/', 'x', '>', '\n'};
    rfc_metadata meta = {icc, 4, RFC_ORIENTATION_NORMAL, 0, {0},
                         exif_b, sizeof(exif_b), xmp_b, sizeof(xmp_b), 0u, {0, 0, 0, 0}, {0, 0, 0, 0}};
    CHECK(rfc_frame_alloc(&frame, &good, &meta, &alloc) == RFC_OK);
    CHECK(frame.data_len == 36 && frame.metadata.icc && frame.metadata.icc != icc &&
          frame.metadata.icc_len == 4u &&
          frame.metadata.exif && frame.metadata.exif != exif_b &&
          frame.metadata.exif_len == sizeof(exif_b) &&
          frame.metadata.xmp && frame.metadata.xmp != xmp_b &&
          frame.metadata.xmp_len == sizeof(xmp_b));
    memset(exif_b, 0xEE, sizeof(exif_b));
    memset(xmp_b, 0xAA, sizeof(xmp_b));
    CHECK(frame.metadata.exif[0] == 'I' && frame.metadata.xmp[0] == '<');
    CHECK(alloc_calls >= 4);
    rfc_frame_free(&frame);
    CHECK(frame.data == NULL && frame.metadata.icc == NULL &&
          frame.metadata.exif == NULL && frame.metadata.xmp == NULL);

    /* rfc_metadata_free releases independent buffers and clears lengths. */
    rfc_metadata standalone = {0};
    standalone.icc = (uint8_t *)malloc(3u);
    standalone.icc_len = 3u;
    standalone.exif = (uint8_t *)malloc(5u);
    standalone.exif_len = 5u;
    standalone.xmp = (uint8_t *)malloc(7u);
    standalone.xmp_len = 7u;
    CHECK(standalone.icc && standalone.exif && standalone.xmp);
    rfc_metadata_free(&standalone, &alloc);
    CHECK(standalone.icc == NULL && standalone.icc_len == 0u &&
          standalone.exif == NULL && standalone.exif_len == 0u &&
          standalone.xmp == NULL && standalone.xmp_len == 0u);

    /* Registry: every vision format is listed; rasterfold is findable. */
    CHECK(rfc_registry_count() == 19);
    const rfc_capability *rf = rfc_registry_find_name("rasterfold");
    CHECK(rf && rf->id == RFC_FORMAT_RASTERFOLD && rf->can_read && rf->can_write);
    CHECK(rfc_registry_find(RFC_FORMAT_QOI) != NULL);
    CHECK(rfc_registry_find_name("no-such-format") == NULL);

    /* Planned formats fail with RFC_ERR_PLANNED; usable formats without an
     * adapter registered fail with RFC_ERR_NO_ADAPTER. */
    CHECK(rfc_registry_select(RFC_FORMAT_CAMERA_RAW, RFC_MODE_READ) == RFC_ERR_PLANNED);
    CHECK(rfc_registry_select(RFC_FORMAT_OPENEXR, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_JPEG2000, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_QOI, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_AVIF, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_JPEG_XL, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_WEBP, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    CHECK(rfc_registry_select(RFC_FORMAT_PNG, RFC_MODE_READ) == RFC_ERR_NO_ADAPTER);
    const char *reason = NULL;
    rfc_setting_value ok_vals[] = {{"metadata", "preserve"}, {"exactness", "pixel-exact"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_PNG, ok_vals, 2, &reason) == RFC_OK);

    /* Unsupported combinations fail with a reason, before any work. */
    rfc_setting_value strip_bytes[] = {{"metadata", "strip"}, {"exactness", "byte-identical"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_PNG, strip_bytes, 2, &reason) ==
          RFC_ERR_UNSUPPORTED_COMBINATION && reason != NULL);
    rfc_setting_value first_frame[] = {{"frames", "first-only"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_GIF, first_frame, 1, &reason) ==
          RFC_ERR_UNSUPPORTED_COMBINATION);
    rfc_setting_value null_id[] = {{NULL, "preserve"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_PNG, null_id, 1, &reason) ==
          RFC_ERR_INVALID_ARGUMENT);
    rfc_setting_value duplicate[] = {{"metadata", "strip"}, {"metadata", "preserve"},
                                     {"exactness", "byte-identical"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_PNG, duplicate, 3, &reason) ==
          RFC_ERR_INVALID_ARGUMENT);
    rfc_setting_value unknown[] = {{"bogus", "1"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_PNG, unknown, 1, &reason) ==
          RFC_ERR_UNKNOWN_SETTING);
    rfc_setting_value bad_value[] = {{"metadata", "sometimes"}};
    CHECK(rfc_registry_validate_settings(RFC_FORMAT_PNG, bad_value, 1, &reason) ==
          RFC_ERR_SETTING_VALUE);
    /* Import-only formats refuse write selection. */
    CHECK(rfc_registry_select(RFC_FORMAT_CAMERA_RAW, RFC_MODE_WRITE) ==
          RFC_ERR_UNSUPPORTED_COMBINATION);

    /* Adapter lifecycle: ABI and entry points are enforced; a registered
     * adapter is findable and a duplicate is refused. */
    rfc_adapter fake = {RFC_CODEC_ABI_VERSION, RFC_FORMAT_QOI, fake_probe,
                        fake_encode, fake_decode, fake_cancel, fake_free, NULL};
    CHECK(rfc_registry_register(&fake) == RFC_OK);
    CHECK(rfc_registry_adapter(RFC_FORMAT_QOI) == &fake);
    CHECK(rfc_registry_register(&fake) == RFC_ERR_DUPLICATE);
    rfc_adapter bad_abi = fake; bad_abi.abi_version = 999; bad_abi.format = RFC_FORMAT_BMP;
    CHECK(rfc_registry_register(&bad_abi) == RFC_ERR_ABI_VERSION);
    rfc_adapter old_abi = fake; old_abi.abi_version = 1u; old_abi.format = RFC_FORMAT_BMP;
    CHECK(rfc_registry_register(&old_abi) == RFC_ERR_ABI_VERSION);
    CHECK(rfc_registry_unregister(RFC_FORMAT_QOI) == RFC_OK);
    CHECK(rfc_registry_adapter(RFC_FORMAT_QOI) == NULL);

    /* Status strings for job/budget/session errors and busy unregister protection. */
    CHECK(strcmp(rfc_status_name(RFC_ERR_CANCELLED), "cancelled") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_LIMIT_EXCEEDED), "limit-exceeded") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_STALE_JOB), "stale-job") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_BUSY), "busy") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_VERIFY_MISMATCH), "verify-mismatch") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_METADATA_POLICY), "metadata-policy") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_IO), "io-error") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_PERMISSION_DENIED), "permission-denied") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_DESTINATION_EXISTS), "destination-exists") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_PATH_ALIAS), "path-alias") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_DISK_FULL), "disk-full") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_FORMAT_DISAGREEMENT), "format-disagreement") == 0);
    CHECK(strcmp(rfc_status_name(RFC_ERR_TRUNCATED_INPUT), "truncated-input") == 0);
    CHECK(rfc_registry_find(RFC_FORMAT_RASTERFOLD)->metadata_items == RFC_META_ITEM_NONE);
    CHECK(rfc_registry_find(RFC_FORMAT_PNG)->metadata_items == RFC_META_ITEM_ICC);
    CHECK(rfc_registry_find(RFC_FORMAT_WEBP)->metadata_items ==
          (RFC_META_ITEM_ICC | RFC_META_ITEM_ORIENTATION |
           RFC_META_ITEM_EXIF | RFC_META_ITEM_XMP));
    CHECK(rfc_registry_find(RFC_FORMAT_JPEG_XL)->metadata_items ==
          (RFC_META_ITEM_ICC | RFC_META_ITEM_ORIENTATION |
           RFC_META_ITEM_FRAME_TIMING | RFC_META_ITEM_EXIF |
           RFC_META_ITEM_XMP));
    CHECK(rfc_registry_find(RFC_FORMAT_AVIF)->availability ==
          RFC_AVAILABILITY_USABLE);
    CHECK(rfc_registry_find(RFC_FORMAT_AVIF)->metadata_items ==
          (RFC_META_ITEM_ICC | RFC_META_ITEM_ORIENTATION |
           RFC_META_ITEM_EXIF | RFC_META_ITEM_XMP));
    CHECK(rfc_registry_register(&fake) == RFC_OK);
    CHECK(rfc_registry_acquire_adapter(RFC_FORMAT_QOI) == &fake);
    CHECK(rfc_registry_unregister(RFC_FORMAT_QOI) == RFC_ERR_BUSY);
    rfc_registry_release_adapter(RFC_FORMAT_QOI);
    CHECK(rfc_registry_unregister(RFC_FORMAT_QOI) == RFC_OK);

    if (failures) { fprintf(stderr, "%d contract check(s) failed\n", failures); return 1; }
    printf("contract: all checks passed\n");
    return 0;
}
