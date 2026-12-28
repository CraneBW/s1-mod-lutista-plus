/* Offline reference catalog only; not included in either runtime archive. */
#ifndef FILM_REFERENCE_H
#define FILM_REFERENCE_H
#include "film_optical.h"

typedef enum {
    FO_PORTRA_400, FO_VISION3_500T, FO_CINESTILL_800T, FO_VELVIA_50,
    FO_HP5_400, FO_EKTAR_100, FO_TRI_X_400, FO_STOCKS
} FoStock;

FoResult fo_reference_image(void *memory, size_t size, FoPack *view);
#endif
