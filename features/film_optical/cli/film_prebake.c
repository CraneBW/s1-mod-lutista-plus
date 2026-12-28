/* Hosted C99 front end. Stage locally; never enumerate a card or a LUT list.
 * All on-disk bytes and verification go through the same C99 task as on ARM. */
#define _XOPEN_SOURCE 700
#include "film_reference.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int folder, fd, writing;
    uint32_t length, offset;
    char leaf[13], part[48];
} Folder;

static volatile sig_atomic_t interrupted;

static void request_stop(int sig)
{
    (void)sig;
    interrupted = 1;
}

static int stop(void *ctx)
{
    (void)ctx;
    return interrupted != 0;
}

static FoResult open_file(void *ctx, const char *path, int write, uint64_t *size)
{
    Folder *f = ctx;
    const char *leaf = strrchr(path, '/');
    if (!leaf || strlen(++leaf) != 12 || f->fd >= 0) return FO_IO_ERROR;
    strcpy(f->leaf, leaf);
    f->writing = write;
    f->offset = 0;
    if (write) {
        /* Leave any interrupted writer's staging file alone. Only a full
         * payload is ever renamed to the canonical 8.3 cache path. */
        for (unsigned i = 0; i < 16; ++i) {
            snprintf(f->part, sizeof f->part, ".%s.%lu.%u.part", leaf, (unsigned long)getpid(), i);
            f->fd = openat(f->folder, f->part, O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW, 0644);
            if (f->fd >= 0 || errno != EEXIST) break;
        }
        return f->fd < 0 ? FO_IO_ERROR : FO_OK;
    }
    f->fd = openat(f->folder, leaf, O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if (f->fd < 0) return errno == ENOENT ? FO_MISS : FO_IO_ERROR;
    struct stat st;
    if (fstat(f->fd, &st) || !S_ISREG(st.st_mode)) {
        close(f->fd);
        f->fd = -1;
        return FO_IO_ERROR;
    }
    *size = (uint64_t)st.st_size;
    return FO_OK;
}

static int read_file(void *ctx, uint8_t *block, uint32_t n)
{
    return (int)read(((Folder *)ctx)->fd, block, n);
}

static int write_file(void *ctx, const uint8_t *block, uint32_t n)
{
    Folder *f = ctx;
    int rc = (int)write(f->fd, block, n);
    if (rc > 0) f->offset += (uint32_t)rc;
    return rc;
}

static int close_file(void *ctx)
{
    Folder *f = ctx;
    int rc = close(f->fd);
    f->fd = -1;
    if (f->writing) {
        if (!rc && f->offset == f->length)
            rc = renameat(f->folder, f->part, f->folder, f->leaf);
        if (rc || f->offset != f->length) unlinkat(f->folder, f->part, 0);
    }
    return rc;
}

static int folder(int parent, const char *leaf, int check)
{
    if (!check && mkdirat(parent, leaf, 0755) && errno != EEXIST) return -1;
    return openat(parent, leaf, O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
}

/* Host staging only. Accept a validated third-party Wave F2 image instead
 * of the offline reference set. Never silently replace a different pack. */
static int read_pack(int fd, FoPack *pack, void *buf)
{
    struct stat st;
    return fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 ||
           st.st_size > FO_PACK_BYTES(FO_PACK_MAX) ||
           read(fd, buf, (size_t)st.st_size) != st.st_size ||
           fo_pack_mount(pack, buf, (size_t)st.st_size) != FO_OK;
}

static int export_pack(int lut, int check, const char *source, FoPack *pack)
{
    static uint32_t image[FO_PACK_BYTES(FO_PACK_MAX)/4], reread[FO_PACK_BYTES(FO_PACK_MAX)/4];
    int dir = folder(lut, "FILM", check);
    if (dir < 0) return 1;
    int rc = 0;
    if (source) {
        int fd = open(source, O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
        rc = fd < 0 || read_pack(fd, pack, image);
        if (fd >= 0) close(fd);
    } else {
        rc = fo_reference_image(image, sizeof image, pack) != FO_OK;
    }
    if (rc) { close(dir); return 1; }
    unsigned n = pack->image->header.file_bytes;
    int fd = openat(dir, "STOCKS.F2P", O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if (fd < 0 && errno == ENOENT && !check) {
        char name[48];
        snprintf(name, sizeof name, ".STOCKS.%lu.part", (unsigned long)getpid());
        int tmp = openat(dir, name, O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW, 0644);
        if (tmp >= 0) {
            int full = write(tmp, image, n) == (ssize_t)n;
            if (!close(tmp) && full && !linkat(dir, name, dir, "STOCKS.F2P", 0))
                fd = openat(dir, "STOCKS.F2P", O_RDONLY|O_NOFOLLOW);
            unlinkat(dir, name, 0);
        }
    }
    FoPack verify = {0};
    rc = fd < 0 || read_pack(fd, &verify, reread) ||
         verify.image->header.file_bytes != n || memcmp(image, reread, n);
    if (fd >= 0) close(fd);
    close(dir);
    if (!rc) printf("PACK %s %u B stocks=%u crc=%08X\n", FO_PACK_PATH, n,
                    pack->count, pack->image->header.payload_crc);
    return rc;
}

static int run(const FoPack *pack, int lut, unsigned edge, unsigned spectral, int common, int check,
               uint32_t *nodes, uint8_t *block, const FoLook *custom)
{
    Folder dir = {.fd = -1, .length = FO_HEADER_BYTES + FO_LUT_BYTES(edge)};
    dir.folder = folder(lut, edge == 33 ? "CACHE33" : "CACHE65", check);
    if (dir.folder < 0) { perror("cache directory"); return 1; }
    FoCacheIO io = {&dir, block, FO_IO_BYTES, open_file, read_file, write_file, close_file, stop};
    unsigned count = custom ? 1 : pack->count;
    unsigned variants = common ? 6 + spectral : 1;
    int error = 0;
    for (unsigned i = 0; i < count && !error; ++i) {
        for (unsigned q = 0; q < variants; ++q) {
            FoLook l;
            fo_look_default(&l, pack, i, spectral);
            if (custom) l = *custom;
            if (q == 1) l.ev10 = -5;
            if (q == 2) l.ev10 = 5;
            if (q == 3) l.contrast = 1;
            if (q == 4) l.saturation = 1;
            if (q == 5) l.warmth = 1;
            if (q == 6) l.shutter_us = 30000000;
            FoCache t = {0};
            FoResult rc = fo_cache_begin(&t, check ? FO_LOAD_ONLY : FO_ENSURE_ONE,
                                         &io, &l, edge, nodes, FO_LUT_BYTES(edge));
            if (rc == FO_OK) do { rc = fo_cache_step(&t); } while (rc == FO_MORE);
            if (rc != FO_OK) {
                fprintf(stderr, "cache task %s failed (%d)\n", t.path, rc);
                error = 1;
                break;
            }
            printf("%s %s %u B %s %s variant=%u\n", t.built ? "BUILT" : "HIT",
                   t.path, dir.length, spectral ? "spectral" : "classic",
                   fo_stock_name(pack, l.preset), q);
        }
    }
    close(dir.folder);
    return error;
}

static int usage(void)
{
    fputs("usage: film-prebake EXISTING_LOCAL_DIR [--all | --classic33 | --spectral33 | --spectral65]\n"
          "       [--check] [--common | --recipe preset,strength,ev10,contrast,saturation,"
          "warmth,tint,roll,lift,kelvin,shutter_us,dir]\n"
          "       [--source validated.F2P] [--pack-only]\n"
          "default: complete package incl. classic33, spectral33 and spectral65.\n"
          "--recipe requires one mode. Copy LUT/FILM, LUT/CACHE33 and LUT/CACHE65 together.\n",
          stderr);
    return 2;
}

static int recipe(FoLook *l, const char *text)
{
    int v[12];
    for (unsigned i = 0; i < 12; ++i) {
        char *end;
        errno = 0;
        long x = strtol(text, &end, 10);
        if (end == text || errno || x < -20 || x > 240000000 || *end != (i == 11 ? 0 : ','))
            return 0;
        v[i] = (int)x;
        text = end + 1;
    }
    *l = (FoLook){v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8],
                  0, (unsigned)v[9], (unsigned)v[10], (unsigned)v[11], NULL};
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) return usage();
    int mode = 0, check = 0, common = 0, single = 0;
    int pack_only = 0;
    const char *source = NULL;
    FoLook custom = {0};
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--check")) check = 1;
        else if (!strcmp(argv[i], "--pack-only")) pack_only = 1;
        else if (!strcmp(argv[i], "--source") && !source && i+1 < argc) source = argv[++i];
        else if (!strcmp(argv[i], "--common")) common = 1;
        else if (!strcmp(argv[i], "--recipe") && i+1 < argc && recipe(&custom, argv[++i])) single = 1;
        else if (!mode && !strcmp(argv[i], "--all")) mode = 7;
        else if (!mode && !strcmp(argv[i], "--classic33")) mode = 1;
        else if (!mode && !strcmp(argv[i], "--spectral33")) mode = 2;
        else if (!mode && !strcmp(argv[i], "--spectral65")) mode = 4;
        else return usage();
    }
    if (!mode) mode = 7;
    custom.spectral = mode != 1;
    if (single && (common || pack_only || (mode & (mode-1)))) return usage();
    char *root = realpath(argv[1], NULL);
    if (!root || !strncmp(root, "/run/media", 10) || !strncmp(root, "/dev", 4)) {
        free(root);
        return usage();
    }
    int base = open(root, O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
    free(root);
    if (base < 0) { perror("staging directory"); return 1; }
    int lut = folder(base, "LUT", check);
    close(base);
    if (lut < 0) { perror("LUT"); return 1; }
    signal(SIGINT, request_stop);
    signal(SIGTERM, request_stop);
    FoPack pack = {0};
    if (export_pack(lut, check, source, &pack)) {
        fputs("Missing, incompatible or different Wave F2 package. Use a fresh local directory.\n", stderr);
        close(lut);
        return 1;
    }
    if (pack_only) { close(lut); return 0; }
    custom.pack = &pack;
    if (single && !fo_look_valid(&custom)) { close(lut); return usage(); }
    void *storage = NULL;
    unsigned bytes = FO_LUT_BYTES((mode & 4) ? 65 : 33);
    if (posix_memalign(&storage, FO_LINE, FO_IO_BYTES + bytes)) {
        close(lut);
        return 1;
    }
    int rc = 0;
    for (int k = 1; k <= 4 && !rc; k *= 2)
        if (mode & k) rc = run(&pack, lut, k == 4 ? 65 : 33, k != 1, common, check,
                               (uint32_t *)((uint8_t *)storage + FO_IO_BYTES),
                               storage, single ? &custom : NULL);
    free(storage);
    close(lut);
    return rc;
}
