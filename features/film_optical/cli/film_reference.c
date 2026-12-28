#include "film_reference.h"
#include <string.h>
#include "film_rom.inc"

/* Nominal box speed, 5500 K illumination. Q12 calibration from b4fb983:
 * film_photochemistry.c (layer parameters), film_exposure.c (band gains). */
static const FoProfile fo_profiles[FO_STOCKS] = {
    [FO_PORTRA_400] = {
        {{3920,152,32}, {128,3850,102}, {53,158,3792}},
        {{68,34}, {56,46}, {37,76}},
        {{-26112,-14592,-4096,1792,2740}, {-25600,-14336,-4096,1664,2790},
         {-25344,-14336,-4352,1536,2820}},
        {0,135,95}, {0,-48,-118}, 72, 5500
    },
    [FO_VISION3_500T] = {
        {{3710,210,85}, {150,3810,145}, {85,199,3920}},
        {{155,65}, {112,116}, {64,152}},
        {{-26624,-15360,-5120,2560,2650}, {-26624,-15360,-5120,2432,2690},
         {-27136,-15872,-5120,2304,2670}},
        {-280,115,160}, {555,165,-760}, 92, 3200
    },
    [FO_CINESTILL_800T] = {
        {{3610,226,78}, {144,3908,135}, {90,187,3990}},
        {{250,135}, {165,160}, {110,235}},
        {{-25344,-14336,-4480,1856,2980}, {-25856,-14848,-4480,1920,2950},
         {-26624,-15616,-4736,2048,2890}},
        {-230,55,280}, {540,85,-665}, 150, 3200
    },
    [FO_VELVIA_50] = {
        {{3950,116,30}, {74,3975,55}, {26,90,3950}},
        {{980,320}, {540,735}, {250,830}},
        {{-22272,-12160,-3072,1024,3970}, {-22016,-12288,-3072,896,3990},
         {-22016,-12288,-3328,896,3980}},
        {-75,125,-60}, {160,0,110}, 45, 5500
    },
    [FO_HP5_400] = {
        {{1110,2400,586}, {1110,2400,586}, {1110,2400,586}},
        {{0,0}, {0,0}, {0,0}},
        {{-25344,-14976,-4096,2176,3200}, {-25344,-14976,-4096,2176,3200},
         {-25344,-14976,-4096,2176,3200}},
        {0,0,0}, {0,0,0}, 237, 5500
    },
    /* Creative approximations, not measured sensitometry. */
    [FO_EKTAR_100] = {
        {{3970,92,28}, {90,3936,70}, {48,110,3938}},
        {{590,246}, {408,505}, {192,571}},
        {{-24576,-13824,-3584,1472,3360}, {-24320,-13568,-3584,1344,3420},
         {-24320,-13568,-3840,1280,3400}},
        {22,72,65}, {128,-32,-96}, 52, 5500
    },
    [FO_TRI_X_400] = {
        {{1224,2420,452}, {1224,2420,452}, {1224,2420,452}},
        {{0,0}, {0,0}, {0,0}},
        {{-23552,-13568,-3584,1792,3550}, {-23552,-13568,-3584,1792,3550},
         {-23552,-13568,-3584,1792,3550}},
        {0,0,0}, {0,0,0}, 245, 5500
    }
};


/* Metadata hint only. No S1L1 file is opened, created or substituted. */
static void legacy_name(char *leaf, unsigned index)
{
    unsigned k = (index * 101 + 100)*9 + 4;
    for (unsigned j = 0; j < 4; ++j) k = k*7 + 3;
    k *= 12;
    for (int j = 7; j >= 0; --j) {
        if (j == 3) leaf[j] = 'F';
        else { leaf[j] = "0123456789ABCDEF"[k&15]; k >>= 4; }
    }
    memcpy(leaf+8, ".S1L", 4);
}

FoResult fo_reference_image(void *memory, size_t capacity, FoPack *view)
{
    static const char *const names[] = {
        "Portra 400", "Vision3 500T", "CineStill 800T", "Velvia 50",
        "HP5 400", "Ektar 100", "Tri-X 400"
    };
    static const uint16_t sigma[3][3] = {
        {40,100,190}, {55,145,260}, {70,200,320}
    };
    static const uint8_t classic[4][3] = {
        {184,0,0}, {184,88,18}, {184,160,32}, {184,244,50}
    };
    static const uint8_t lab[4][4] = {
        {184,0,0,2}, {184,88,58,2}, {184,170,112,2}, {184,244,188,3}
    };
    static const uint8_t backing[3][2] = {{170,86}, {43,6}, {2,1}};
    static const uint8_t mix[3] = {1,3,4}, classic_yuv[3] = {115,53,100};
    const unsigned bytes = FO_PACK_BYTES(FO_STOCKS);
    if (!view || !memory || ((uintptr_t)memory & 3) || capacity < bytes) return FO_INVALID;
    FoPackImage *image = memory;
    memset(image, 0, bytes);
    FoPackHeader *h = &image->header;
    FoCommon *c = &image->common;
    memcpy(h->magic, "S1F2", 4);
    h->major = FO_PACK_VERSION_V1;
    h->header_bytes = sizeof *h;
    h->file_bytes = bytes;
    h->model_revision = FO_MODEL_REV;
    h->count = FO_STOCKS;
    h->common_bytes = sizeof *c;
    h->film_bytes = sizeof(FoFilm);
#define COPY_FIELD(field, src) memcpy((field), (src), sizeof(field))
    COPY_FIELD(c->times_ms, fo_times_ms);
    COPY_FIELD(c->basis, fo_basis);
    COPY_FIELD(c->dyes, fo_dyes);
    COPY_FIELD(c->temperatures, fo_temperatures);
    COPY_FIELD(c->linear, fo_linear);
    COPY_FIELD(c->log2_q12, fo_log2);
    COPY_FIELD(c->encode, fo_encode);
    COPY_FIELD(c->gaussian, fo_gaussian);
    COPY_FIELD(c->cubic, fo_cubic);
    COPY_FIELD(c->kernel, fo_kernel);
    COPY_FIELD(c->classic, classic);
    COPY_FIELD(c->lab, lab);
    COPY_FIELD(c->sigma, sigma);
    COPY_FIELD(c->backing_rgb, backing);
    COPY_FIELD(c->bloom_mix, mix);
    COPY_FIELD(c->classic_yuv, classic_yuv);
    h->common_crc = fo_crc32(c, sizeof *c);
    FoPack temp = {image, FO_STOCKS, NULL, NULL};
    for (unsigned i = 0; i < FO_STOCKS; ++i) {
        FoFilm *f = image->films+i;
        strcpy(f->name, names[i]);
        f->id = 1+i;
        f->flags = i == FO_HP5_400 || i == FO_TRI_X_400 ? FO_FILM_MONO : 0;
        f->kelvin = 5500;
        f->shutter_us = 16667;
        f->seed = 418;
        f->recipe[0] = 100;
        f->dir = f->clump = f->chroma = 100;
        f->strength = 65;
        f->clump_q8 = 96;
        f->shared_quarters = 1;
        f->grain_divisor = 12;
        f->lab_level = FO_MEDIUM;
        f->profile = fo_profiles[i];
        COPY_FIELD(f->reciprocity, fo_reciprocity_q16[i]);
        COPY_FIELD(f->sense, fo_sense[i]);
        COPY_FIELD(f->folded, fo_folded[i]);
        COPY_FIELD(f->coupling, fo_coupling[i]);
        COPY_FIELD(f->dlog, fo_dlog[i]);
        COPY_FIELD(f->print, fo_print[i]);
        COPY_FIELD(f->envelope, fo_envelope[i]);
        f->color_crc = fo_pack_color_crc(c, f);
        legacy_name(f->files[FO_REF_S1L1], i);
        for (unsigned k = FO_REF_S1L3; k <= FO_REF_S1L6; ++k) {
            FoLook l;
            char path[FO_PATH_BYTES];
            if (fo_look_default(&l, &temp, i, k != FO_REF_S1L3) != FO_OK ||
                fo_cache_path(path, &l, k == FO_REF_S1L6 ? 65 : 33) != FO_OK) return FO_INVALID;
            strcpy(f->files[k], path+12);
        }
    }
#undef COPY_FIELD
    h->payload_crc = fo_crc32((const uint8_t *)memory+64, bytes-64);
    h->header_crc = fo_crc32(h, 60);
    return fo_pack_mount(view, image, bytes);
}
