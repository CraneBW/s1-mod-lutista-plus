#include "fixture.h"

static void put_le(uint8_t *p, uint32_t x)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(x >> (8*i));
}

static FoResult run(FoCache *c, FoCacheMode mode, const FoLook *l, unsigned n)
{
    REQUIRE(fo_cache_begin(c, mode, &storage, l, n, nodes, sizeof nodes) == FO_OK);
    return cache_run(c);
}

static void rescan(unsigned edge, unsigned spectral)
{
    FoCache c = {0};
    FoLook l;
    fo_look_default(&l, test_pack(), FO_CINESTILL_800T, spectral);
    l.contrast = 2; /* explicit rescan still uses seven canonical defaults */
    reset_card();
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, edge) == FO_OK);
    REQUIRE(c.built == 7 && c.hits == 0 && card.files == 7 && card.write_opens == 7);
    REQUIRE(c.baked_nodes == FO_STOCKS * FO_NODE_COUNT(edge));
    uint32_t fingerprint[FO_STOCKS];
    for (unsigned i = 0; i < card.files; ++i) {
        fo_look_default(&l, test_pack(), i, spectral);
        char path[FO_PATH_BYTES];
        REQUIRE(fo_cache_path(path, &l, edge) == FO_OK && equal(path, card.path[i]));
        REQUIRE(card.length[i] == LUT_FILE(edge));
        REQUIRE(same(file_data[i], edge == 33 ? "S1L3" : "S1L6", 4));
        REQUIRE(!same(file_data[i], "S1L1", 4));
        fingerprint[i] = fo_crc32(file_data[i], card.length[i]);
    }
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, edge) == FO_OK);
    REQUIRE(c.built == 0 && c.hits == 7 && !c.baked_nodes && card.write_opens == 7);
    file_data[2][74] ^= 1;
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, edge) == FO_OK);
    REQUIRE(c.built == 1 && c.hits == 6 && c.baked_nodes == FO_NODE_COUNT(edge));
    REQUIRE(card.write_opens == 8);
    REQUIRE(fo_crc32(file_data[2], card.length[2]) == fingerprint[2]);
    REQUIRE(fo_crc32(fingerprint, sizeof fingerprint) == (edge == 33 ? 0x7a55127du : 0xcc01d6e2u));
    signature(edge == 33 ? "S1L3-seven" : "S1L6-seven", fo_crc32(fingerprint, sizeof fingerprint));
}

static void corruptions(void)
{
    FoCache c = {0};
    FoLook l;
    fo_look_default(&l, test_pack(), FO_EKTAR_100, 1);
    l.dir = 165; l.shutter_us = 30000000; l.warmth = 2;
    reset_card();
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_MISS);
    REQUIRE(!c.baked_nodes && !card.writes);
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_OK);
    REQUIRE(c.built == 1 && c.baked_nodes == FO_NODE_COUNT(33));
    uint32_t expected = fo_crc32(nodes, FO_LUT_BYTES(33));
    unsigned writes = card.writes;
    fill(nodes, 0, FO_LUT_BYTES(33));
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_OK);
    REQUIRE(c.hits == 1 && !c.baked_nodes && fo_crc32(nodes, FO_LUT_BYTES(33)) == expected);
    REQUIRE(card.writes == writes);
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_OK);
    REQUIRE(!c.baked_nodes && !c.built && card.writes == writes);
    uint8_t *p = file_data[0];
    uint8_t pristine[64];
    copy(pristine, p, 64);
    for (unsigned i = 0; i < 64; ++i) {
        p[i] ^= 1;
        if (i < 60) put_le(p+60, fo_crc32(p, 60)); /* even with a fresh header CRC */
        REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
        copy(p, pristine, 64);
    }
    p[67] = 1; /* reserved node byte with recomputed payload AND header CRC */
    put_le(p+56, fo_crc32(p+64, FO_LUT_BYTES(33)));
    put_le(p+60, fo_crc32(p, 60));
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
    p[67] = 0; copy(p, pristine, 64);
    p[LUT_FILE(33)-4] ^= 1;
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
    p[LUT_FILE(33)-4] ^= 1;
    card.length[0] = 22660;
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
    card.length[0] = LUT_FILE(33)+1;
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
    card.length[0] = LUT_FILE(33);
    REQUIRE(card.writes == writes);
    char path[FO_PATH_BYTES];
    REQUIRE(fo_cache_path(path, &l, 17) == FO_INVALID);
    REQUIRE(fo_cache_path(path, &l, 65) == FO_OK && !equal(path, card.path[0]));
    ++l.dir;
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_MISS);
    REQUIRE(fo_cache_path(path, &l, 33) == FO_OK && !equal(path, card.path[0]));
    copy(card.path[0], path, sizeof path);
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_OK && c.built == 1);
    card.short_read = 1;
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_IO_ERROR && !c.baked_nodes);
    card.short_read = 0; card.fail_close = 1;
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_IO_ERROR);
    reset_card(); card.short_write = 1;
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_IO_ERROR && !c.built);
    reset_card(); card.corrupt_output = 1;
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_BAD_CACHE && !c.built);
    reset_card(); card.fail_open = 1;
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 33) == FO_IO_ERROR && !c.baked_nodes);
    reset_card();
    FoCacheIO bad = storage;
    bad.block_bytes--;
    REQUIRE(fo_cache_begin(&c, FO_LOAD_ONLY, &bad, &l, 33, nodes, sizeof nodes) == FO_INVALID);
    bad = storage;
    bad.block = (uint8_t *)nodes;
    REQUIRE(fo_cache_begin(&c, FO_LOAD_ONLY, &bad, &l, 33, nodes, sizeof nodes) == FO_INVALID);
    REQUIRE(fo_cache_begin(&c, FO_LOAD_ONLY, &storage, &l, 65, nodes, sizeof nodes-4) == FO_INVALID);
    REQUIRE(fo_cache_begin(&c, (FoCacheMode)0, &storage, &l, 33, nodes, sizeof nodes) == FO_INVALID);
    signature("custom-reload", expected);
}

static void subcode_limits(void)
{
    FoLook l;
    FoCache c = {0};
    fo_look_default(&l, test_pack(), FO_VISION3_500T, 1);
    reset_card();
    REQUIRE(run(&c, FO_ENSURE_ONE, &l, 65) == FO_OK);
    uint8_t *p = file_data[0];
    static const uint32_t bad[] = {0x010000ffu, 0x0400ff00u, 0x20ff0000u};
    for (unsigned i = 0; i < ARRAY_LEN(bad); ++i) {
        put_le(p+64, bad[i]); /* 255 plus a nonzero fractional component */
        put_le(p+56, fo_crc32(p+64, FO_LUT_BYTES(65)));
        put_le(p+60, fo_crc32(p, 60));
        REQUIRE(run(&c, FO_LOAD_ONLY, &l, 65) == FO_BAD_CACHE);
    }
    p[22] = 1; /* wrong packing, valid checksums */
    put_le(p+52, fo_crc32(p, 52));
    put_le(p+60, fo_crc32(p, 60));
    unsigned reads = card.reads;
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 65) == FO_BAD_CACHE && card.reads == reads+1);
}

static void interruption(void)
{
    FoLook l;
    FoCache c = {0};
    fo_look_default(&l, test_pack(), 0, 0);
    reset_card();
    card.stop_at = 12; /* half-press while building */
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, 33) == FO_CANCELLED);
    REQUIRE(c.baked_nodes && c.baked_nodes < FO_NODE_COUNT(33) && !card.writes);
    REQUIRE(fo_cache_begin(&c, FO_RESCAN_ALL, &storage, &l, 33, nodes, sizeof nodes) == FO_OK);
    REQUIRE(fo_cache_begin(&c, FO_RESCAN_ALL, &storage, &l, 33, nodes, sizeof nodes) == FO_BUSY);
    while (card.writes < 4) REQUIRE(fo_cache_step(&c) == FO_MORE);
    fo_cache_cancel(&c); /* BACK in the middle of a write */
    REQUIRE(fo_cache_step(&c) == FO_CANCELLED && !card.opened && !c.built);
    REQUIRE(run(&c, FO_LOAD_ONLY, &l, 33) == FO_BAD_CACHE);
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, 33) == FO_OK && c.built == FO_STOCKS);
    unsigned writes = card.writes;
    card.stop_at = card.polls + 55; /* stop while reading the second valid file */
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, 33) == FO_CANCELLED);
    REQUIRE(c.hits == 1 && !c.built && !c.baked_nodes && card.writes == writes);
    REQUIRE(run(&c, FO_RESCAN_ALL, &l, 33) == FO_OK && c.hits == FO_STOCKS);
    REQUIRE(card.writes == writes);
}

static void camera_owner(void)
{
    FoWarm w = {0};
    FoLook l;
    fo_look_default(&l, test_pack(), FO_PORTRA_400, 0);
    reset_card();
    reset_heap(MAX_WORK, MAX_WORK);
    services.cache = &storage;
    for (unsigned i = FO_BOOT; i <= FO_PHOTO_CALLBACK; ++i)
        REQUIRE(fo_warm_begin(&w, (FoCacheTrigger)i, &services, &l, 33) == FO_BYPASS);
    REQUIRE(!heap.requests && !heap.polls && !card.polls);
    REQUIRE(fo_warm_begin(&w, FO_RESCAN_LUTS, &services, &l, 33) == FO_OK);
    REQUIRE(heap.last_request == ROUND64(FO_LUT_BYTES(33)));
    REQUIRE(fo_warm_begin(&w, FO_RESCAN_LUTS, &services, &l, 33) == FO_BUSY);
    while (w.task.built != 2) REQUIRE(fo_warm_step(&w) == FO_MORE);
    fo_warm_cancel(&w);
    REQUIRE(fo_warm_step(&w) == FO_CANCELLED && heap.frees == 1 && !w.work);
    REQUIRE(fo_warm_begin(&w, FO_RESCAN_LUTS, &services, &l, 33) == FO_OK);
    FoResult rc;
    do { rc = fo_warm_step(&w); } while (rc == FO_MORE);
    REQUIRE(rc == FO_OK && heap.frees == 2 && w.task.hits == 2 && w.task.built == 5);
    reset_card();
    fo_look_default(&l, test_pack(), FO_HP5_400, 1);
    l.shutter_us = 4000000;
    services.reserve = 1;
    REQUIRE(fo_warm_begin(&w, FO_BUILD_CUSTOM, &services, &l, 65) == FO_NOMEM);
    services.reserve = 0;
    for (unsigned i = 0; i < 2; ++i) {
        REQUIRE(fo_warm_begin(&w, FO_BUILD_CUSTOM, &services, &l, 65) == FO_OK);
        do { rc = fo_warm_step(&w); } while (rc == FO_MORE);
        REQUIRE(rc == FO_OK && w.task.hits == i && w.task.built == 1-i && !w.work);
    }
    REQUIRE(card.write_opens == 1 && !heap.in_use);
    services.cache = NULL;
}

static void auto_cache(void)
{
    FoLook look;
    FoCache c = {0};
    REQUIRE(fo_look_default(&look, test_pack(), FO_PORTRA_400, 1) == FO_OK);
    for (unsigned edge = 33; edge <= 65; edge += 32) {
        reset_card();
        REQUIRE(run(&c, FO_ENSURE_RAM, &look, edge) == FO_OK && c.was_missing);
        REQUIRE(c.baked_nodes == FO_NODE_COUNT(edge) && !card.writes && !card.opened);
        uint32_t crc = fo_crc32(nodes, FO_LUT_BYTES(edge));
        REQUIRE(run(&c, FO_PERSIST_NEW, &look, edge) == FO_OK && c.built == 1 && !c.baked_nodes);
        REQUIRE(fo_crc32(nodes, FO_LUT_BYTES(edge)) == crc && card.write_opens == 1);
        REQUIRE(run(&c, FO_ENSURE_NEW, &look, edge) == FO_OK && c.hits == 1 && card.write_opens == 1);
        file_data[0][64] ^= 1;
        uint32_t bad = fo_crc32(file_data[0], LUT_FILE(edge));
        REQUIRE(run(&c, FO_ENSURE_NEW, &look, edge) == FO_OK && !c.was_missing);
        REQUIRE(fo_crc32(nodes, FO_LUT_BYTES(edge)) == crc && card.write_opens == 1);
        REQUIRE(fo_crc32(file_data[0], LUT_FILE(edge)) == bad);
        reset_card();
        card.short_write = 1;
        REQUIRE(run(&c, FO_ENSURE_NEW, &look, edge) == FO_IO_ERROR && !c.built && !card.opened);
        REQUIRE(fo_crc32(nodes, FO_LUT_BYTES(edge)) == crc);
    }
    print("PASS auto-cache exact RAM / delayed seal / hit / mismatch / short write\n");
}

void test_cache(void)
{
    REQUIRE(LUT_FILE(33) == 143812 && LUT_FILE(65) == 1098564);
    rescan(33, 0);
    rescan(65, 1);
    corruptions();
    subcode_limits();
    interruption();
    camera_owner();
    auto_cache();
    print("PASS cache integrity / resumable warm-on-rescan\n");
}
