#include "fixture.h"

void test_color(void)
{
    FoBaker b = {0};
    FoLook l;
    uint32_t signatures[FO_STOCKS][5];
    REQUIRE(fo_crc32("123456789", 9) == 0xcbf43926u);
    REQUIRE(FO_LUT_BYTES(17) == 19652 && FO_LUT_BYTES(33) == 143748 &&
            FO_LUT_BYTES(65) == 1098500);
    REQUIRE(!fo_stock_name(test_pack(), FO_STOCKS));
    fo_look_default(&l, test_pack(), FO_PORTRA_400, 1);
    REQUIRE(fo_baker_init(&b, &l, 65, nodes, sizeof nodes - 1) == FO_INVALID);
    REQUIRE(fo_baker_init(&b, &l, 32, nodes, sizeof nodes) == FO_INVALID);
    REQUIRE(fo_baker_init(&b, &l, 33, NULL, sizeof nodes) == FO_INVALID);
    l.kelvin = 2400; REQUIRE(!fo_look_valid(&l));
    l.kelvin = 10001; REQUIRE(!fo_look_valid(&l));
    l.kelvin = 5500; l.ev10 = 1; REQUIRE(!fo_look_valid(&l));
    l.ev10 = 0; l.dir = 201; REQUIRE(!fo_look_valid(&l));
    l.dir = 0; l.shutter_us = 240000001; REQUIRE(!fo_look_valid(&l));
    l.shutter_us = 0; REQUIRE(!fo_look_valid(&l));

    for (unsigned stock = 0; stock < FO_STOCKS; ++stock) {
        int mono = stock == FO_HP5_400 || stock == FO_TRI_X_400;
        fo_look_default(&l, test_pack(), stock, 1);
        l.kelvin = (stock == FO_CINESTILL_800T || stock == FO_VISION3_500T) ? 3200 : 5500;
        REQUIRE(fo_baker_init(&b, &l, 33, nodes, sizeof nodes) == FO_OK);
        uint32_t projected[3][3] = {{0}}, area[3] = {0};
        for (unsigned i = 0; i < FO_BANDS; ++i) {
            uint16_t basis[3], sense[3], dye[3];
            REQUIRE(fo_band(test_pack(), stock, i, basis, sense, dye) == FO_OK);
            REQUIRE(basis[0] + basis[1] + basis[2] == 16384);
            for (unsigned s = 0; s < 3; ++s) {
                area[s] += sense[s];
                for (unsigned j = 0; j < 3; ++j) projected[s][j] += sense[s]*basis[j];
                REQUIRE(dye[s] <= 16384);
            }
        }
        for (unsigned s = 0; s < 3; ++s) {
            REQUIRE(area[s] == 16384);
            for (unsigned j = 0; j < 3; ++j)
                REQUIRE((projected[s][j]+16384)/32768 == b.response[s][j]);
        }
        signatures[stock][0] = fo_crc32(projected, sizeof projected);
        static const uint32_t us[] = {
            16667,250000,1000000,4000000,15000000,30000000,60000000,240000000
        };
        uint32_t gains[ARRAY_LEN(us)][3];
        for (unsigned i = 0; i < ARRAY_LEN(us); ++i) {
            fo_reciprocity(test_pack(), stock, us[i], gains[i]);
            for (unsigned s = 0; s < 3; ++s) {
                if (i <= 1) REQUIRE(gains[i][s] == 65536);
                else REQUIRE(gains[i][s] > 0 && gains[i][s] < gains[i-1][s]);
                if (mono) REQUIRE(gains[i][s] == gains[i][0]);
            }
            if (!mono && i > 1) REQUIRE(gains[i][0] != gains[i][2]);
        }
        signatures[stock][1] = fo_crc32(gains, sizeof gains);
        bake(&b, &l, 17);
        uint32_t base = fo_color_point(&b, 144, 128, 128);
        signatures[stock][2] = fo_crc32(nodes, FO_LUT_BYTES(17));
        if (mono)
            for (unsigned i = 0; i < FO_NODE_COUNT(17); ++i) REQUIRE((nodes[i] >> 8) == 0x8080);
        l.dir = 0; bake(&b, &l, 17);
        signatures[stock][3] = fo_crc32(nodes, FO_LUT_BYTES(17));
        REQUIRE((signatures[stock][2] == signatures[stock][3]) == mono);
        l.shutter_us = 30000000; l.dir = 100;
        REQUIRE(fo_baker_init(&b, &l, 17, nodes, sizeof nodes) == FO_OK);
        uint32_t shifted = fo_color_point(&b, 144, 128, 128);
        REQUIRE((shifted & 255) < (base & 255));
        if (!mono) REQUIRE((shifted >> 8) != (base >> 8));
        l.shutter_us = 16667;
        l.kelvin = 2500;
        REQUIRE(fo_baker_init(&b, &l, 17, nodes, sizeof nodes) == FO_OK);
        uint32_t warm = fo_color_point(&b, 144, 128, 128);
        l.kelvin = 10000;
        REQUIRE(fo_baker_init(&b, &l, 17, nodes, sizeof nodes) == FO_OK);
        uint32_t cool = fo_color_point(&b, 144, 128, 128);
        if (!mono) REQUIRE((warm >> 16) > (cool >> 16));
        fo_look_default(&l, test_pack(), stock, 0);
        bake(&b, &l, 17);
        signatures[stock][4] = fo_crc32(nodes, FO_LUT_BYTES(17));
    }
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t hash = 0;
        for (unsigned k = 0; k < FO_STOCKS; ++k) hash = hash*31 + signatures[k][i];
        static const char *const labels[] = {"bands31","reciprocity","dye-dir100","dye-dir0","classic17"};
        signature(labels[i], hash);
    }
}
