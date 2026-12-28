/* Only width active bytes per row, no vector access in padding. */
static void copy_plane(const FoPlane *p, unsigned row, unsigned count,
                       uint8_t *tile, unsigned width, int commit)
{
    uint8_t *native = p->data + row * p->stride;
    for (unsigned r = 0; r < count; ++r, native += p->stride, tile += width) {
        uint8_t *dst = commit ? native : tile;
        const uint8_t *src = commit ? tile : native;
#if defined(__ARM_NEON)
        unsigned x = 0;
        for (; x + 16 <= width; x += 16)
            vst1q_u8(dst+x, vld1q_u8(src+x));
        for (; x < width; ++x) dst[x] = src[x];
#else
        for (unsigned x = 0; x < width; ++x) dst[x] = src[x];
#endif
    }
}
