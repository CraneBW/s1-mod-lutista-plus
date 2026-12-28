/* Optional v2.5 image services. Keep S1SdkApi and S1UiSkinSdk intact:
 * existing modules receive &skin.base and inspect base.struct_size. */
#ifndef S1_IMAGING_ABI_H
#define S1_IMAGING_ABI_H
#include <stddef.h>
#include "s1_ui_skin_abi.h"
#include "s1_monitor.h"
#include "s1_diag_abi.h"
#include "s1_optical_abi.h"
#include "s1_lut_codec_abi.h"

typedef struct {
    S1UiSkinSdk skin;
    int  (*photo_begin_edit)(S1PhotoHandle);
    void (*photo_end_edit)(S1PhotoHandle);
    void (*photo_bind_playback)(S1PhotoHandle, int (*blocked)(void));
    void (*reserved_publish)(void);
    const void *reserved_owner;
    int  (*media_try)(void);
    void (*media_release)(void);
    void (*photo_bind_group)(S1PhotoHandle, S1PhotoOffFn, const S1PhotoFast *);
    int (*photo_select)(S1PhotoHandle);
    const S1PhotoFast *(*photo_fast)(void);
    int (*ui_attach_page)(unsigned version, const char *parent, const S1UiPage *page);
    int (*monitor_publish)(unsigned version, unsigned part, const S1Monitor *settings);
    int (*monitor_read)(unsigned version, S1Monitor *out);
    void (*monitor_applied)(unsigned version, uint16_t generation, int active);
    void (*monitor_report)(uint16_t generation, unsigned reason);
    unsigned (*monitor_status)(void);
    const S1DiagV1 *diag; /* optional read-only observer */
    const S1CacheV1 *cache;
    const S1OpticalV1 *optical;
    const S1LutCodecV1 *lut_codec;
    void (*monitor_snapshot)(const S1MonitorSnapshot *);
} S1ImagingSdk;

#if defined(__arm__)
_Static_assert(sizeof(S1SdkApi) == 292 && sizeof(S1UiSkinSdk) == 300, "v2.5 SDK prefixes");
_Static_assert(offsetof(S1ImagingSdk, photo_begin_edit) == 300, "skin extension");
_Static_assert(offsetof(S1ImagingSdk, ui_attach_page) == 340, "page attachment");
_Static_assert(offsetof(S1ImagingSdk, monitor_snapshot) == 380, "image services");
#endif

/* Only use after checking the required field at registration or lookup. */
static inline const S1ImagingSdk *s1_imaging(const S1SdkApi *a)
{
    return (const S1ImagingSdk *)a;
}

#define S1_IMAGE_COVERS(a, member) \
    ((a)->struct_size >= offsetof(S1ImagingSdk, member) + sizeof(((S1ImagingSdk *)0)->member))
#define S1_IMAGE_HAS(a, member) (S1_IMAGE_COVERS(a, member) && s1_imaging(a)->member)

static inline const S1OpticalV1 *s1_sdk_optical(const S1SdkApi *a)
{
    const S1OpticalV1 *o = a && S1_IMAGE_HAS(a, optical) ? s1_imaging(a)->optical : 0;
    return o && o->version == S1_F2_V1 && o->bytes >= offsetof(S1OpticalV1, presented) ? o : 0;
}

static inline const S1CacheV1 *s1_sdk_cache(const S1SdkApi *a)
{
    const S1CacheV1 *c = a && S1_IMAGE_HAS(a, cache) ? s1_imaging(a)->cache : 0;
    return c && c->version == 1 && c->bytes >= sizeof *c && c->busy && c->bind && c->film ? c : 0;
}

static inline const S1DiagV1 *s1_sdk_diag(const S1SdkApi *a)
{
    const S1DiagV1 *d = a && S1_IMAGE_HAS(a, diag) ? s1_imaging(a)->diag : 0;
    return d && d->version == S1_DIAG_V1 && d->bytes >= sizeof *d && d->emit && d->photo ? d : 0;
}
#endif
