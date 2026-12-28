/* No allocation in the CDU callback. The common 6000x4000 Medium NV12
 * ring needs 153048 + 2*32769 = 218586 B with the exact encode table
 * (NV16 needs less). Only fo_lab_halo_init qualifies real shot geometry
 * and optional table space; this is a reservation, never a PSF downgrade. */
static void *shot_ring_alloc(unsigned *bytes)
{
    static const uint16_t kbytes[] = {256, 216, 150, 144};
    *bytes = 0;
    for (unsigned i = 0; i < sizeof kbytes / sizeof *kbytes; ++i) {
        unsigned n = (unsigned)kbytes[i] << 10;
        void *p = reserve(0, n, FO_LINE); /* retains the 64 KiB PB3 watermark */
        if (p) {
            *bytes = n;
            return p;
        }
    }
    return 0;
}
