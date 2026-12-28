/* Film Optical Lab | DC-S1 MC892 V2.40 | standalone C99, no SDK dependency.
 * All plans are caller-owned, zero-initialized, private to one operation.
 * Nothing here owns the source/destination, an RTOS task or a device handle. */
#ifndef FILM_OPTICAL_H
#define FILM_OPTICAL_H

#include <stddef.h>
#include <stdint.h>
#include "film_pack_format.h"

#define FO_LINE            64u
#define FO_STRIP_ROWS      8u
#define FO_WORKERS         3u
#define FO_BAKE_CHUNK      256u
#define FO_NODE_COUNT(n)   ((n) * (n) * (n))
#define FO_LUT_BYTES(n)    (4u * FO_NODE_COUNT(n))
#define FO_HEADER_BYTES    64u
#define FO_IO_BYTES        4096u
#define FO_PATH_BYTES      32u
#define FO_MODEL_REV       2u
#define FO_BANDS           31u

typedef enum {
    FO_OK = 0, FO_MORE, FO_FALLBACK_33, FO_FALLBACK_17, FO_BYPASS, FO_MISS,
    FO_INVALID = -1, FO_NOMEM = -2, FO_CANCELLED = -3, FO_IO_ERROR = -4,
    FO_BUSY = -5, FO_BAD_CACHE = -6, FO_PACK_MISSING = -7,
    FO_PACK_INVALID = -8, FO_PACK_VERSION = -9
} FoResult;

/* A validated immutable view; one lease per active package. No global
 * default catalog. Keep it pinned until all jobs and snapshots retire. */
typedef struct {
    const FoPackImage *image;
    uint32_t count;
    void *owner;
    void (*release)(void *ctx, void *ptr);
} FoPack;

FoResult fo_pack_mount(FoPack *pack, const void *image, size_t bytes);
void fo_pack_close(FoPack *pack);
const char *fo_pack_message(FoResult result);
const FoFilm *fo_pack_film(const FoPack *pack, unsigned index);
unsigned fo_pack_count(const FoPack *pack);

/* Same order and numeric ranges as FilmLook. Spatial controls are NOT keys. */
typedef struct {
    int32_t preset, strength, ev10, contrast, saturation, warmth, tint, roll, lift;
    uint32_t spectral, kelvin, shutter_us, dir; /* DIR strength 0..200%, default 100 */
    const FoPack *pack;
} FoLook;

typedef struct {
    FoLook look;
    uint32_t *nodes;
    uint32_t edge, index;
    uint16_t response[3][3];  /* Q13: integrated scene primary -> layer */
    uint32_t reciprocity[3];  /* Q16: effective / nominal exposure */
    float gain[3];           /* classic profile, bake only */
} FoBaker;

const char *fo_stock_name(const FoPack *pack, unsigned stock);
FoResult fo_look_default(FoLook *look, const FoPack *pack, unsigned stock, unsigned spectral);
int fo_look_valid(const FoLook *look);
FoResult fo_baker_init(FoBaker *b, const FoLook *look, uint32_t edge,
                       uint32_t *nodes, size_t capacity_bytes);
FoResult fo_baker_step(FoBaker *b); /* <= FO_BAKE_CHUNK nodes */
/* Direct 8-bit point reference, no interpolation. Biased Cb,Cr.
 * Node low bytes: Y, U, V. Only at edge 65: byte 3 holds fractional
 * bits [1:0] Y, [4:2] U, [7:5] V. fo_sample returns ordinary u8 triples. */
uint32_t fo_color_point(const FoBaker *b, uint8_t y, uint8_t cb, uint8_t cr);
uint32_t fo_sample(const uint32_t *nodes, unsigned edge, uint8_t y,
                   uint8_t cb, uint8_t cr);
FoResult fo_extract17(const uint32_t *nodes, unsigned edge, uint32_t *out17);
FoResult fo_reciprocity(const FoPack *pack, unsigned stock, uint32_t shutter_us, uint32_t out_q16[3]);
/* ROM measurement points for calibration tests; band 0 = 400 nm. */
FoResult fo_band(const FoPack *pack, unsigned stock, unsigned band, uint16_t basis[3],
                 uint16_t sensitivity[3], uint16_t dye[3]);

/* One exclusive IO context per task. open(read) returns FO_MISS only for
 * absence, FO_OK with the EXACT length, or FO_IO_ERROR. write truncates.
 * Transfers return the actual byte count, or a negative error. Keep the
 * aligned staging block and these callbacks alive through terminal status. */
typedef int (*FoStopFn)(void *ctx);  /* BACK, half-press, power/thermal guard */
typedef struct {
    void *ctx;
    uint8_t *block;   /* 64-byte aligned, FO_IO_BYTES, separate from nodes */
    size_t block_bytes;
    FoResult (*open)(void *ctx, const char *path, int write, uint64_t *length);
    int (*read)(void *ctx, uint8_t *block, uint32_t bytes);
    int (*write)(void *ctx, const uint8_t *block, uint32_t bytes);
    int (*close)(void *ctx);
    FoStopFn stop_fn;
} FoCacheIO;

typedef enum {
    FO_LOAD_ONLY = 1,    /* never builds or writes; cold start may miss */
    FO_ENSURE_ONE,       /* explicit custom generation, read back and compare */
    FO_RESCAN_ALL,      /* explicit Rescan LUTs: each record in the pack */
    FO_ENSURE_RAM,      /* exact build on miss; no card write */
    FO_ENSURE_NEW,      /* write only a missing path, never replace a bad entry */
    FO_PERSIST_NEW      /* seal an already generated immutable grid, then create-new */
} FoCacheMode;

/* S1L3/S1L6 bytes [28,56): recipe, external color CRC and path key.
 * This is diagnostic provenance, never a replacement for payload validation. */
typedef struct { uint32_t words[7]; } FoGridIdentity;

typedef struct {
    FoBaker baker;
    FoGridIdentity identity;
    const FoCacheIO *io;
    FoCacheMode mode;
    FoResult result;
    uint32_t stage, opened, offset, crc, expected, verify, cancel;
    uint32_t hits, built, baked_nodes, progress;
    char path[FO_PATH_BYTES];
    unsigned was_missing;
} FoCache;

uint32_t fo_crc32(const void *data, size_t bytes);
FoResult fo_cache_path(char path[FO_PATH_BYTES], const FoLook *look, unsigned edge);
FoResult fo_cache_begin(FoCache *t, FoCacheMode mode, const FoCacheIO *io,
                        const FoLook *look, unsigned edge, uint32_t *inactive,
                        size_t capacity_bytes);
FoResult fo_cache_step(FoCache *t); /* one IO block OR one bake chunk */
void fo_cache_cancel(FoCache *t);   /* next step closes any open file */

/* Camera buffers: full-range Y, interleaved two's-complement CbCr.
 * Cached rows require exclusive ownership of complete 64-byte lines. */
typedef enum { FO_NV16, FO_NV12 } FoFormat;
typedef enum { FO_CLEAN_INV, FO_CLEAN, FO_DSB } FoCacheEvent;
typedef void (*FoTrace)(void *, FoCacheEvent, uintptr_t, uint32_t);
typedef struct {
    uint8_t *data;
    uint32_t stride;
    size_t bytes;
    unsigned cached;
} FoPlane;
typedef struct FoFrame {
    FoPlane y, uv;
    uint32_t width, height, row0, row_step;
    FoFormat format;
    FoTrace trace;
    void *trace_ctx;
} FoFrame;

/* Same half-open work-unit signature as S1PhotoFast.strips. Must JOIN. */
typedef void (*FoWorker)(void *, uint32_t, uint32_t, uint32_t);
typedef void (*FoStrips)(uint32_t count, FoWorker worker, void *job);
typedef struct {
    uint32_t seed, strength; /* 0..100 */
    uint32_t clump, chroma;  /* 0..200%, 100 = nominal */
} FoGrain;
typedef struct {
    const FoFrame *frame;
    const uint32_t *nodes;
    uint32_t edge, first, count;
    const FoFilm *film;
    FoGrain grain;
} FoPass;

int fo_frame_valid(const FoFrame *frame);
FoResult fo_lut_plan(FoPass *p, const FoFrame *f, const uint32_t *nodes,
                     unsigned edge, size_t node_bytes);
/* Validated LUT plan only, absolute rows in this frame. NV12 bands must
 * start and end on complete chroma rows. No spatial or grain operation. */
void fo_lut_band(const FoPass *p, unsigned first, unsigned last);
FoResult fo_grain_plan(FoPass *p, const FoFrame *f, const FoPack *pack,
                       unsigned stock, FoGrain grain);
void fo_strip_worker(void *job, uint32_t begin, uint32_t end, uint32_t worker);
uint8_t fo_grain_envelope(const FoPack *pack, unsigned stock, uint8_t y);

typedef enum { FO_OFF, FO_SUBTLE, FO_MEDIUM, FO_STRONG } FoRadius;
/* Classic: code-space bright-pass and a compact integer tent. */
typedef struct {
    FoRadius radius;
    unsigned threshold;    /* 0..255, strictly greater */
    unsigned halation;     /* 0..255, warm edge scatter */
    unsigned bloom;        /* 0..255, neutral veil */
    const FoPack *pack;
} FoClassicDiffusion;
typedef struct {
    const FoFrame *frame;
    FoClassicDiffusion settings;
    uint8_t *ring;
    uint32_t ring_rows, radius, lanes, next, captured, count;
    const uint8_t *lines[FO_WORKERS * FO_STRIP_ROWS + 30]; /* private wave map */
} FoClassicHalo;

FoClassicDiffusion fo_classic_diffusion_preset(const FoPack *pack, FoRadius level);
size_t fo_classic_halo_bytes(unsigned width, FoRadius level, unsigned lanes);
FoResult fo_classic_halo_init(FoClassicHalo *h, const FoFrame *f, FoClassicDiffusion settings,
                      unsigned lanes, void *ring, size_t bytes);
/* One dependency wave (1..3 disjoint strips). NULL dispatch = serial. */
FoResult fo_classic_halo_step(FoClassicHalo *h, FoStrips dispatch);

/* Optical Lab only: linear-light, three normalized Gaussian PSFs,
 * cubic reconstruction. Independent settings from the Classic controls. */
typedef struct {
    FoRadius radius;
    uint32_t threshold, halation, bloom; /* 0..255; threshold is an sRGB code */
    uint32_t knee;        /* 0..3, 1/64 .. 1/8 linear-light half width */
    uint32_t compact;     /* 0 = nominal; 1 = half-density grid for low memory */
    const FoPack *pack;
} FoLabDiffusion;
typedef struct {
    const FoFrame *frame;
    FoLabDiffusion settings;
    uint32_t lanes, shift, width, height, apron, psf_rows;
    uint32_t threshold, knee, knee_shift;
    uint32_t captured, filtered, next, progress;
    uint32_t *sum;
    uint16_t *energy, *psf, *scratch;
    uint16_t radius[3], weight[3][64];
    uint16_t *curve_space;
    const uint16_t *expanded;
} FoLabHalo;
FoLabDiffusion fo_lab_diffusion_preset(const FoPack *pack, FoRadius level);
size_t fo_lab_halo_bytes(const FoFrame *f, FoLabDiffusion d, unsigned lanes);
FoResult fo_lab_halo_init(FoLabHalo *h, const FoFrame *f, FoLabDiffusion d,
                          unsigned lanes, void *work, size_t bytes);
/* A bounded input, PSF or composite step. May be cancelled between steps. */
FoResult fo_lab_halo_step(FoLabHalo *h, FoStrips dispatch);

typedef struct {
    uint32_t free_bytes, largest_free;
} FoHeadroom;
typedef struct {
    void *ctx;
    FoHeadroom (*stats_fn)(void *ctx);
    void *(*alloc_fn)(void *ctx, uint32_t bytes, uint32_t alignment);
    void (*free_fn)(void *ctx, void *ptr);
    uint32_t reserve;       /* leave at least this many bytes unallocated */
    FoStopFn stop_fn;
    FoStrips strips;        /* optional synchronous dispatch, never nested */
    const FoCacheIO *cache; /* read-only during develop, writable only for explicit builds */
} FoServices;

/* Streaming Wave F2 load: open + size/preflight, <=4 KiB per step, then
 * one record's validation per step. No I/O from draw or photo callbacks. */
typedef struct {
    FoPack *out;
    const FoServices *services;
    void *storage;
    uint32_t size, offset, crc, index, stage, opened, cancel;
} FoPackLoad;
FoResult fo_pack_begin(FoPackLoad *t, FoPack *inactive, const FoServices *services);
FoResult fo_pack_step(FoPackLoad *t);
void fo_pack_cancel(FoPackLoad *t);

/* Optional camera owner for the streaming codec. Never prewarm at boot,
 * in a LiveView swap or in a photo callback. No background registration. */
typedef enum {
    FO_BOOT, FO_LIVE_VIEW_SWAP, FO_PHOTO_CALLBACK, FO_RESCAN_LUTS, FO_BUILD_CUSTOM
} FoCacheTrigger;
typedef struct {
    FoCache task;
    const FoServices *services;
    void *work;
} FoWarm;
FoResult fo_warm_begin(FoWarm *w, FoCacheTrigger event, const FoServices *services,
                       const FoLook *look, unsigned edge);
FoResult fo_warm_step(FoWarm *w);
void fo_warm_cancel(FoWarm *w);

typedef enum {
    FO_IDLE, FO_CACHE_READ, FO_SPECTRAL_BAKE, FO_DYE_CROSSTALK,
    FO_HALATION, FO_GRAIN, FO_ENCODE_DONE, FO_CACHE_WARM, FO_WAIT_FRAME
} FoPhase;
typedef enum { FO_NORMAL, FO_DARKROOM_DEVELOP, FO_BURST } FoTrigger;
typedef struct {
    uint32_t enabled;  /* zero / default OFF, separate from one-shot trigger */
    uint32_t edge, lanes;
    FoLook look;
    FoClassicDiffusion diffusion; /* quick settings only, never used by the Lab job */
    FoLabDiffusion lab;
    FoGrain grain;
} FoOptions;
typedef struct {
    FoOptions options;
    const FoFrame *frame;
    const FoServices *services;
    void *work;
    uint32_t bytes, edge, lanes, cancel, active, percent, cache_hit;
    uint32_t applied, baked_nodes; /* applied: destination touched, not publishable */
    FoPhase phase;
    FoResult resolution, result;
    FoPass pass;
    FoLabHalo halo;
    FoCache cache;
} FoJob;

FoResult fo_options_default(FoOptions *o, const FoPack *pack);
FoResult fo_options_select(FoOptions *o, const FoPack *pack, unsigned index);
/* On FO_OK / FO_FALLBACK_33 / FO_FALLBACK_17, call step until != FO_MORE.
 * Use only on an exclusively leased, discardable single-shot destination.
 * Never retain camera photo callback pointers across cooperative steps. */
FoResult fo_develop_begin(FoJob *job, const FoOptions *options, FoTrigger trigger,
                          const FoFrame *frame, const FoServices *services);
FoResult fo_develop_step(FoJob *job);
void fo_develop_cancel(FoJob *job); /* request from key handler, then drain step */

#endif
