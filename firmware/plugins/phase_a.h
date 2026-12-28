#ifndef S1_PHASE_A_H
#define S1_PHASE_A_H

#include <stddef.h>
#include "s1_imaging_abi.h"
#include "s1_fw_syms.h"

#define HAS_FIELD(a, f) ((a)->struct_size >= offsetof(S1SdkApi, f) + sizeof((a)->f))

#if defined(__arm__)
_Static_assert(sizeof(S1PhotoEffectSpec) == 20 && sizeof(S1PhotoPass) == 352 &&
               sizeof(S1PhotoSlice) == 36, "photo ABI");
#endif

static inline int phase_sdk(const S1SdkApi *a)
{
    return a && a->abi_major == 2 && a->abi_minor >= 5 && HAS_FIELD(a, ui_remote_text_submit)
        && a->ui_register_plugin && a->deinit_register;
}

static inline int phase_photo_sdk(const S1SdkApi *a)
{
    return phase_sdk(a) && S1_IMAGE_COVERS(a, photo_end_edit) && s1_imaging(a)->photo_begin_edit &&
        s1_imaging(a)->photo_end_edit && a->photo_register && a->photo_unregister &&
        a->photo_set_active && a->photo_bump_cfg_gen;
}

static inline void photo_busy(const S1SdkApi *a)
{
    if (a->ui_show_toast) a->ui_show_toast("Photo busy", S1_UI_TOAST_WARN);
}

/* Core has checked the mapping and plane overlap. Check every slice against
 * that mapping BEFORE the first write. For cached input require exclusive
 * lines, including any padding; never infer a DMA producer from the VA. */
static inline int phase_plane(uint32_t base, uint32_t pitch, uint32_t addr, uint32_t stride,
                              uint32_t first, uint32_t step, uint32_t rows, uint32_t w, int cached)
{
    if (!base || !rows || pitch < w || pitch > 262144u || stride != pitch * step ||
        (uint64_t)base + (uint64_t)first * pitch != addr ||
        (uint64_t)addr + (uint64_t)(rows - 1u) * stride + w > UINT32_MAX)
        return 0;
    return !cached || !((base | pitch) & 63u);
}

static __attribute__((noinline,unused)) int phase_valid(const S1PhotoPass *p)
{
    if (!p || !p->w || p->w > 8192 || (p->w & 1) || !p->bake_h || p->bake_h > 8192 ||
        !p->slice_count || p->slice_count > S1_PHOTO_MAX_SLICES ||
        (!p->is_nv16 && (p->decimated || p->skip_step > 1 || (p->bake_h & 1))))
        return 0;
    uint32_t k = p->decimated ? p->est_k : p->skip_step > 1 ? p->skip_step : 1;
    if (!k || k > 8 || (p->decimated && k == 1)) return 0;
    uint32_t seen = 0;
    for (unsigned i = 0; i < p->slice_count; ++i) {
        const S1PhotoSlice *s = &p->slices[i];
        uint32_t first = s->phys_row0;
        if (!s->h || s->h > p->bake_h || s->phys_step != k ||
            first >= p->bake_h || (seen & (1u << (first % k))) ||
            (p->decimated ? first || s->h != p->bake_h :
             s->h != (p->bake_h - first + k - 1) / k)) return 0;
        seen |= 1u << (first % k);
        if (!p->is_nv16 && ((s->h | first) & 1)) return 0;
        if (p->decimated && (uint64_t)(s->h-1u)*k >= p->phys_h) return 0;
        uint32_t step = p->decimated ? 1 : k;
        if (!phase_plane(p->y_va, p->y_stride, s->y_va, s->ys, first, step,
                         s->h, p->w, p->y_cached) ||
            !phase_plane(p->c_va, p->c_stride, s->c_va, s->cs, p->is_nv16 ? first : first/2,
                         step, p->is_nv16 ? s->h : s->h/2, p->w, p->c_cached)) return 0;
    }
    return 1;
}

#endif
