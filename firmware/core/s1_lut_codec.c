/* Configuration only: private state is supplied by the caller. */
#include "s1_imaging_abi.h"
#include "s1_memory.h"
#define S1_LUT_MEDIA_BLOCKED() s1_photo_media_blocked()
#include "../plugins/lut_parser.h"

const S1LutCodecV1 s1_lut_codec_v1 = S1_LUT_CODEC_INIT;
