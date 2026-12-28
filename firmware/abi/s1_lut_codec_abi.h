/* Optional SDK 2.5 F3 tail: cooperative, integer LUT I/O. The caller
 * owns a private job and staging grids. No I/O page is retained between
 * calls. step returns 0 for more, 1 after a verified write, 2 on a hit,
 * or a negative error. Always release, including on cancellation. */
#ifndef S1_LUT_CODEC_ABI_H
#define S1_LUT_CODEC_ABI_H
#include <stdint.h>
struct S1SdkApi;
struct S1LutCatalogEntry;
struct S1LutTask;
typedef struct {
    uint16_t version, bytes, entry_bytes, task_bytes;
    int (*probe)(const struct S1SdkApi *, struct S1LutCatalogEntry *, uint8_t *);
    int (*step)(const struct S1SdkApi *, struct S1LutTask *, uint8_t *, unsigned);
    void (*release)(const struct S1SdkApi *, struct S1LutTask *, int same_media);
} S1LutCodecV1;
extern const S1LutCodecV1 s1_lut_codec_v1;
#endif
