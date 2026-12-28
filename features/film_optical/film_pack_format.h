/* Wave F2: little-endian SD asset layout. No pointers, floats or enum ABI
 * fields in the file. All byte offsets are checked in film_pack.c. */
#ifndef FILM_PACK_FORMAT_H
#define FILM_PACK_FORMAT_H
#include <stdint.h>

#define FO_PACK_PATH        "LUT/FILM/STOCKS.F2P"
#define FO_PACK_VERSION_V1  1u
#define FO_PACK_MAX         32u
#define FO_NAME_BYTES       32u
#define FO_PACK_BYTES(n)    (3584u + 1920u*(n))
#define FO_FILM_MONO        1u
enum { FO_REF_S1L1, FO_REF_S1L3, FO_REF_LAB33, FO_REF_S1L6 };

typedef struct {
    int16_t toe, knee, shoulder, limit, gamma;
} FoCurve;
typedef struct {
    int16_t sensitivity[3][3], inhibition[3][2];
    FoCurve curve[3];
    int16_t shadows[3], highlights[3];
    uint16_t grain, kelvin;
} FoProfile;

typedef struct {
    uint8_t magic[4]; /* S1F2 */
    uint16_t major, minor;
    uint32_t header_bytes, file_bytes, model_revision, count;
    uint32_t common_bytes, film_bytes, flags, common_crc;
    uint32_t reserved[4], payload_crc, header_crc;
} FoPackHeader;

typedef struct {
    uint32_t times_ms[7];
    uint16_t basis[31][3], dyes[3][31], temperatures[8];
    uint16_t linear[256], log2_q12[257], encode[513], gaussian[193];
    uint16_t cubic[64][4], sigma[3][3];
    uint8_t kernel[3][16], classic[4][3], lab[4][4];
    uint8_t backing_rgb[3][2], bloom_mix[3], classic_yuv[3];
    uint8_t reserved[48];
} FoCommon;

typedef struct {
    char name[FO_NAME_BYTES]; /* NUL-terminated UTF-8 */
    char files[4][16]; /* legacy hint, classic 33, spectral 33, spectral 65 */
    uint32_t color_crc, id, flags, kelvin, shutter_us, seed;
    int8_t recipe[8]; /* strength, EV10, contrast, saturation, warmth, tint, roll, lift */
    uint8_t dir, strength, clump, chroma, classic_level, lab_level, pad[2];
    uint32_t reciprocity[7][3];
    FoProfile profile;
    uint16_t sense[3][31], folded[8][3][3];
    int16_t coupling[3][3];
    uint16_t dlog[3][65], print[3][129];
    uint8_t envelope[65], clump_q8, shared_quarters, grain_divisor, reserved[44];
} FoFilm;

typedef struct {
    FoPackHeader header;
    FoCommon common;
    FoFilm films[];
} FoPackImage;

uint32_t fo_pack_color_crc(const FoCommon *common, const FoFilm *film);
#endif
