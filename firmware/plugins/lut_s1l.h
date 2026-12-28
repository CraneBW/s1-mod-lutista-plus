/* Wire checks shared by probe, live load, explicit build and rescan.
 * All deployed targets are little endian. Copy the reserved bytes to
 * an aligned value rather than type-punning a subobject of S1LHeader. */
static void lut_copy(void *dst, const void *src, unsigned n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--) *d++ = *s++;
}

static int lut_equal(const void *a, const void *b, unsigned n)
{
    const uint8_t *x = a, *y = b;
    while (n--) if (*x++ != *y++) return 0;
    return 1;
}

static uint32_t lut_name_crc(const char *name)
{
    uint32_t crc = ~0u;
    while (*name) {
        uint8_t c = lut_to_upper(*name++);
        crc = lut_crc32_update(crc, &c, 1);
    }
    return ~crc;
}

static unsigned lut_header_grid(const S1LHeader *h, int64_t length, S1LCacheMeta *out)
{
    unsigned grid = h->flags == (S1L_FLAG_BEEF9 | S1L_FLAG_YCBCR17) ? 17 :
                    h->flags == (S1L_FLAG_BEEF9 | S1L_FLAG_YCBCR33) ? 33 : 0;
    S1LCacheMeta m;
    lut_copy(&m, h->reserved, sizeof m);
    if (!grid || length != (grid == 17 ? S1L17_TOTAL_SIZE : S1L33_TOTAL_SIZE) ||
        h->magic != S1L_MAGIC || h->version != S1L_VERSION || m.style >= S1_STYLE_COUNT ||
        !s1l_title_valid(h)) return 0;
    /* Original bake_s1l.py v1 files left bytes 40..62 zero. Only that
     * exact standalone layout predates the header checksum. Both paths
     * still verify the preview, node format, length and full payload CRC. */
    if (m.header_crc != lut_header_crc(h) &&
        (m.header_crc || !s1l_standalone_valid(h, 0))) return 0;
    if (m.magic == S1L_CACHE_MAGIC) {
        if (m.parser_rev != S1L_PARSER_REV || !m.src_size || m.src_size > 16u*1024u*1024u ||
            !lut_valid_grid(m.fmt, m.src_grid) || (grid == 33 && m.src_grid < 33)) return 0;
    } else if (!s1l_standalone_valid(h, grid == 17 && m.style == S1_STYLE_VLOG)) return 0;
    if (out) *out = m;
    return grid;
}

static unsigned lut_length(unsigned grid)
{
    return grid == 33 ? S1L33_TOTAL_SIZE : S1L17_TOTAL_SIZE;
}

static int lut_stage_image(S1LutTask *t)
{
    const S1LutCatalogEntry *e = t->entry;
    S1LHeader *h = &t->candidate;
    if (!e || !t->beef || !t->nodes || (t->grid != 17 && t->grid != 33)) return -2;
    unsigned bytes = t->grid*t->grid*t->grid*4;
    for (unsigned i = 0; i < bytes / 4; ++i)
        if (t->nodes[i] >> 24) return -2;
    s1_lut_build_beef9_from_ycbcr(t->nodes, t->grid, t->beef);
    uint32_t crc = lut_crc32_update(~0u, (const uint8_t *)t->beef, S1L_BEEF9_BYTES);
    *h = (S1LHeader){.magic = S1L_MAGIC, .version = S1L_VERSION,
                     .flags = S1L_FLAG_BEEF9 | (t->grid == 17 ? S1L_FLAG_YCBCR17 : S1L_FLAG_YCBCR33),
                     .crc32 = ~lut_crc32_update(crc, (const uint8_t *)t->nodes, bytes)};
    /* Avoid cutting an externally supplied multi-byte title mid-codepoint. */
    unsigned title = 0;
    while (title < sizeof h->title - 1 && e->title[title]) ++title;
    while (title && ((uint8_t)e->title[title] & 0xc0) == 0x80) --title;
    lut_copy(h->title, e->title, title);
    if (t->meta.magic) lut_copy(h->reserved, &t->meta, sizeof t->meta);
    h->reserved[S1L_HDR_STYLE_IDX] = e->style;
    lut_seal_header(h);
    if (!s1l_preview_valid((const uint8_t *)t->beef) ||
        lut_header_grid(h, lut_length(t->grid), 0) != t->grid) return -2;
    t->prepared = 1;
    t->stage = L_CHECK; /* recheck the destination after potentially long work */
    return 0;
}
