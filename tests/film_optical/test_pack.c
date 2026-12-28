/* Real CLI-exported image, decoded by the ARM and host runtime. */
#include "fixture.h"

static uint8_t blob[FO_PACK_BYTES(FO_STOCKS)] ALIGNED;

static void replace_card(void)
{
    reset_card();
    card.files = 1;
    card.length[0] = sizeof test_image;
    copy(card.path[0], FO_PACK_PATH, sizeof FO_PACK_PATH);
    copy(file_data[0], test_image, sizeof test_image);
    reset_heap(MAX_WORK, MAX_WORK);
    services.cache = &storage;
}

static void checksums(FoPackImage *im)
{
    FoPackHeader *h = &im->header;
    h->common_crc = fo_crc32(&im->common, sizeof im->common);
    h->payload_crc = fo_crc32((const uint8_t *)im+64, h->file_bytes-64);
    h->header_crc = fo_crc32(h, 60);
}

static FoResult load(FoPack *p)
{
    FoPackLoad loader = {0};
    FoResult rc = fo_pack_begin(&loader, p, &services);
    if (rc != FO_OK) return rc;
    unsigned steps = 0;
    do {
        unsigned reads = card.reads;
        rc = fo_pack_step(&loader);
        REQUIRE(card.reads - reads <= 1 && ++steps < 64);
        if (rc != FO_OK) REQUIRE(!p->image);
    } while (rc == FO_MORE);
    REQUIRE(!card.opened && !loader.storage);
    if (rc != FO_OK) REQUIRE(!heap.in_use);
    return rc;
}

static FoResult oversized_file(void *ctx, const char *path, int write, uint64_t *length)
{
    FoResult rc = storage.open(ctx, path, write, length);
    if (rc == FO_OK) *length += UINT64_C(1) << 32;
    return rc;
}

static void load_test(void)
{
    FoPack p = {0};
    FoOptions o;
    FoLook l;
    FoBaker b;
    FoJob j = {0};
    FoWarm w = {0};
    FoCache c = {0};
    REQUIRE(fo_options_default(&o, &p) == FO_PACK_MISSING && !o.enabled);
    REQUIRE(equal(fo_ui_enable(&o, 1, 0), "请放入胶片预设包 · LUT/FILM/"));
    REQUIRE(!o.enabled && !fo_stock_name(&p, 0) && !fo_pack_count(&p));
    REQUIRE(fo_look_default(&l, &p, 0, 1) == FO_PACK_MISSING);
    REQUIRE(fo_baker_init(&b, &l, 65, nodes, sizeof nodes) == FO_PACK_MISSING);
    REQUIRE(fo_cache_begin(&c, FO_LOAD_ONLY, &storage, &l, 33, nodes, sizeof nodes) == FO_PACK_MISSING);
    REQUIRE(fo_warm_begin(&w, FO_RESCAN_LUTS, &services, &l, 33) == FO_PACK_MISSING);
    o.enabled = 1;
    REQUIRE(fo_develop_begin(&j, &o, FO_DARKROOM_DEVELOP, NULL, &services) == FO_PACK_MISSING);
    REQUIRE(fo_develop_begin(&j, &o, FO_NORMAL, NULL, &services) == FO_BYPASS);
    REQUIRE(fo_pack_mount(&p, NULL, 0) == FO_PACK_MISSING);
    reset_card(); reset_heap(MAX_WORK, MAX_WORK);
    services.cache = &storage;
    REQUIRE(load(&p) == FO_PACK_MISSING && !heap.requests);
    replace_card();
    REQUIRE(load(&p) == FO_OK && p.count == FO_STOCKS && heap.in_use);
    REQUIRE(heap.last_request == sizeof test_image && card.reads == 5);
    REQUIRE(equal(fo_stock_name(&p, 2), "CineStill 800T"));
    REQUIRE(fo_pack_mount(&p, test_image, sizeof test_image) == FO_BUSY);
    REQUIRE(load(&p) == FO_BUSY && p.image);
    fo_pack_close(&p); fo_pack_close(&p);
    REQUIRE(!heap.in_use && heap.frees == 1 && !fo_pack_count(&p));
    replace_card();
    FoCacheIO huge = storage;
    huge.open = oversized_file;
    services.cache = &huge;
    REQUIRE(load(&p) == FO_PACK_INVALID && !heap.requests && !card.reads);
    replace_card(); card.length[0]--;
    REQUIRE(load(&p) == FO_PACK_INVALID && !heap.requests);
    replace_card(); card.short_read = 1;
    REQUIRE(load(&p) == FO_IO_ERROR && heap.frees == 1);
    replace_card(); card.fail_close = 1;
    REQUIRE(load(&p) == FO_IO_ERROR && heap.frees == 1);
    replace_card(); heap.biggest = sizeof test_image-1;
    REQUIRE(load(&p) == FO_NOMEM && !heap.requests);
    replace_card(); file_data[0][4]++;
    REQUIRE(load(&p) == FO_PACK_VERSION && heap.frees == 1);
    replace_card(); file_data[0][sizeof test_image-1] ^= 1;
    REQUIRE(load(&p) == FO_PACK_INVALID && heap.frees == 1);
    for (unsigned n = 1; n <= 8; n += 7) {
        replace_card();
        FoPackLoad task = {0};
        REQUIRE(fo_pack_begin(&task, &p, &services) == FO_OK);
        for (unsigned i = 0; i < n; ++i) REQUIRE(fo_pack_step(&task) == FO_MORE);
        fo_pack_cancel(&task);
        REQUIRE(fo_pack_step(&task) == FO_CANCELLED && !heap.in_use && !card.opened && !p.image);
    }
    reset_card();
    services.cache = NULL;
}

static void custom_test(void)
{
    copy(blob, test_image, sizeof blob);
    FoPackImage *im = (FoPackImage *)blob;
    FoPack p = {0};
    FoFilm *f = &im->films[0];
    im->header.count = 1;
    im->header.file_bytes = FO_PACK_BYTES(1);
    fill(f->name, 0, sizeof f->name);
    copy(f->name, "琥珀 64", sizeof "琥珀 64");
    f->id = 9401;
    f->folded[4][0][0] >>= 1; /* actual spectral color transform changes */
    f->profile.sensitivity[0][0] >>= 1;
    f->strength = 83;
    f->envelope[32] = 199;
    f->color_crc = fo_pack_color_crc(&im->common, f);
    fill(f->files[FO_REF_S1L1], 0, 16);
    checksums(im);
    REQUIRE(fo_pack_mount(&p, im, FO_PACK_BYTES(1)) == FO_PACK_INVALID); /* stale bindings */
    FoPack draft = {im, 1, NULL, NULL};
    FoLook l;
    for (unsigned i = FO_REF_S1L3; i <= FO_REF_S1L6; ++i) {
        char path[FO_PATH_BYTES];
        REQUIRE(fo_look_default(&l, &draft, 0, i != FO_REF_S1L3) == FO_OK);
        REQUIRE(fo_cache_path(path, &l, i == FO_REF_S1L6 ? 65 : 33) == FO_OK);
        copy(f->files[i], path+12, 13);
    }
    checksums(im);
    REQUIRE(fo_pack_mount(&p, im, FO_PACK_BYTES(1)) == FO_OK);
    REQUIRE(equal(fo_stock_name(&p, 0), "琥珀 64") && !fo_stock_name(&p, 1));
    FoOptions o;
    REQUIRE(fo_options_default(&o, &p) == FO_OK && o.grain.strength == 83);
    REQUIRE(fo_ui_adjust(&o, FO_MENU_PRESET, 1) == FO_INVALID);
    REQUIRE(fo_grain_envelope(&p, 0, 128) == 199);
    FoBaker b;
    for (unsigned spectral = 0; spectral <= 1; ++spectral) {
        REQUIRE(fo_look_default(&l, test_pack(), 0, spectral) == FO_OK);
        bake(&b, &l, 17);
        uint32_t old = fo_crc32(nodes, FO_LUT_BYTES(17));
        REQUIRE(fo_look_default(&l, &p, 0, spectral) == FO_OK);
        bake(&b, &l, 17);
        REQUIRE(fo_crc32(nodes, FO_LUT_BYTES(17)) != old);
    }
    FoCache cache = {0};
    REQUIRE(fo_cache_begin(&cache, FO_RESCAN_ALL, &storage, &l, 33, nodes, sizeof nodes) == FO_OK);
    REQUIRE(cache_run(&cache) == FO_OK && cache.built == 1 && card.files == 1);
    fo_pack_close(&p);
    reset_card();
    f->files[1][0] = '/'; checksums(im);
    REQUIRE(fo_pack_mount(&p, im, FO_PACK_BYTES(1)) == FO_PACK_INVALID);
    copy(blob, test_image, sizeof blob);
    im->common.sigma[0][2] = 1023; checksums(im);
    REQUIRE(fo_pack_mount(&p, im, sizeof blob) == FO_PACK_INVALID);
    copy(blob, test_image, sizeof blob);
    fill(f->name, 'A', FO_NAME_BYTES); checksums(im);
    REQUIRE(fo_pack_mount(&p, im, sizeof blob) == FO_PACK_INVALID);
    copy(blob, test_image, sizeof blob);
    f->profile.kelvin = 0; checksums(im);
    REQUIRE(fo_pack_mount(&p, im, sizeof blob) == FO_PACK_INVALID);
    REQUIRE(fo_pack_mount(&p, blob+1, sizeof blob-1) == FO_PACK_INVALID);
}

void test_package_loader(void)
{
    load_test();
    custom_test();
    signature("S1F2-payload", test_pack()->image->header.payload_crc);
    print("PASS F2 empty / CRC / version / custom catalog / streaming cancel\n");
}
