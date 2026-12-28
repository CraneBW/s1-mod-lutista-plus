/* Manual builds and cooperative preheating share exactly one line decoder.
 * No pointer into a VFS page survives a feed, including split CRLF. */
static void lut_stream_init(LutStream *s)
{
    *s = (LutStream){.high = {32768, 32768, 32768}};
}

static const char *lut_space(const char *p)
{
    while (*p == ' ' || *p == '\t') ++p;
    return p;
}

static int lut_word(const char *p, const char *word)
{
    while (*word)
        if (lut_to_upper(*p++) != *word++) return 0;
    return *p == ' ' || *p == '\t';
}

static int lut_end(const char *p)
{
    p = lut_space(p);
    return !*p || *p == '#';
}

/* Never send 12-bit integers through the signed decimal Q15 parser.
 * The limit is checked after each digit, while v is still <=40959. */
static const char *lut_parse_u12(const char *p, int32_t *out)
{
    uint32_t v = 0;
    if (*p < '0' || *p > '9') return 0;
    do {
        v = 10u * v + (unsigned)(*p++ - '0');
        if (v > 4095u) return 0;
    } while (*p >= '0' && *p <= '9');
    *out = (int32_t)((v * 32768u + 2047u) / 4095u);
    return p;
}

static int lut_stream_line(LutStream *s, const S1SdkApi *a, unsigned fmt)
{
    s->line[s->length] = 0;
    const char *p = s->line;
    if (!s->started && s->length >= 3 && (uint8_t)p[0] == 0xef &&
        (uint8_t)p[1] == 0xbb && (uint8_t)p[2] == 0xbf) p += 3;
    s->started = 1;
    s->length = 0;
    p = lut_space(p);
    if (!*p || *p == '#') return 0;
    if (lut_word(p, "TITLE") && !s->got) return 0;
    if (lut_word(p, "LUT_3D_SIZE")) {
        if (s->size) return -2;
        p = lut_space(p + 11);
        unsigned n = 0;
        while (*p >= '0' && *p <= '9') {
            n = 10 * n + (*p++ - '0');
            if (n > 65) return -2;
        }
        if (!lut_end(p) || !lut_valid_grid(fmt, n)) return -2;
        s->size = n;
        s->total = n * n * n;
        s->vlt = fmt == S1_LUT_FMT_VLT;
        return 0;
    }
    unsigned domain = lut_word(p, "DOMAIN_MIN") ? 1 : lut_word(p, "DOMAIN_MAX") ? 2 : 0;
    if (domain) {
        if (s->got || (s->domains & domain) || fmt == S1_LUT_FMT_VLT) return -2;
        s->domains |= domain;
        p += 10;
    } else if (s->got >= s->total) return -2;

    int32_t values[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (i && *p != ' ' && *p != '\t') return -2;
        p = lut_space(p);
        if (s->vlt) {
            p = lut_parse_u12(p, values + i);
            if (!p) return -2;
        } else {
            int ok;
            p = lut_parse_q15(p, values + i, &ok);
            if (!ok) return -2;
        }
    }
    if (!lut_end(p)) return -2;
    if (domain) {
        int32_t *dst = domain == 1 ? s->low : s->high;
        for (unsigned i = 0; i < 3; ++i) dst[i] = values[i];
        return 0;
    }
    if (!s->rgb) {
        for (unsigned i = 0; i < 3; ++i)
            if (s->high[i] <= s->low[i]) return -2;
        unsigned bytes = 6 * s->total;
        if (!a->heap_alloc || !a->heap_free) return -5;
        if (a->heap_get_stats) {
            S1HeapStats stats;
            a->heap_get_stats(&stats);
            if (stats.largest_free < bytes || stats.free_bytes < bytes + 65536) return -5;
        }
        s->rgb = a->heap_alloc(bytes, 64);
        if (!s->rgb) return -5;
    }
    for (unsigned i = 0; i < 3; ++i) {
        int32_t v = values[i];
        s->rgb[s->got * 3 + i] = v < 0 ? 0 : v > 32768 ? 32768 : v;
    }
    ++s->got;
    return 0;
}

static int lut_stream_feed(LutStream *s, const S1SdkApi *a, unsigned fmt, const uint8_t *p, unsigned n)
{
    if (!n) {
        int rc = lut_stream_line(s, a, fmt);
        return rc ? rc : !s->rgb || s->got != s->total ? -2 : 0;
    }
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] == '\n') {
            int rc = lut_stream_line(s, a, fmt);
            if (rc) return rc;
            s->cr = 0;
        } else {
            if (!p[i] || s->cr) return -2;
            if (p[i] == '\r') s->cr = 1;
            else if (s->length + 1 < sizeof s->line) s->line[s->length++] = p[i];
            else return -2;
        }
    }
    return 0;
}

static void lut_stream_job(S1LutBakeCubeJob *j, const LutStream *s, uint32_t *nodes, unsigned grid)
{
    j->rgb_cube = s->rgb;
    j->out_ycbcr = nodes;
    j->src_grid = s->size;
    j->target_grid = grid;
    j->vlt = s->vlt;
    j->sh = grid == 33 ? 3 : 4;
    for (unsigned i = 0; i < 3; ++i) {
        j->dom_min[i] = s->low[i];
        j->span[i] = s->high[i] - s->low[i];
    }
}
