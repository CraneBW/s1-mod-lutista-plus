/* Private to s1_ui_render.c. PREP and RUN share the verified 1024x682 LCD artwork.
 * Design: an amber contact print and its cool negative share a film carrier
 * with a dark, high-contrast center title frame. No outside assets. */

static void film_rail(int y)
{
    /* Draw the material between holes, never the holes themselves. The end
     * caps also fit the ten-vertex subset already used by this renderer. */
    static const int8_t left[] = {
        7,0, 8,9, 34,9, 31,12, 31,17, 34,20, 8,20, 7,28, 0,21, 0,7
    };
    static const int8_t right[] = {
        27,0, 26,9, 0,9, 3,12, 3,17, 0,20, 26,20, 27,28, 34,21, 34,7
    };
    static const int8_t web[] = { 0,0, 36,0, 33,3, 33,8, 36,11, 0,11, 3,8, 3,3 };
    const uint32_t rail = 0x55382BFFu;
    box(239, y, 546, 10, rail);
    box(239, y + 19, 546, 9, rail);
    shape(232, y, left, 10, rail, 1);
    shape(758, y, right, 10, rail, 1);
    for (int x = 278; x <= 710; x += 48)
        shape(x, y + 9, web, 8, rail, 1);
}

static void film_print(int x, int negative)
{
    static const int8_t sun[] = { 5,0, 14,0, 19,5, 19,14, 14,19, 5,19, 0,14, 0,5 };
    static const int8_t ridge[] = { 0,24, 18,10, 29,16, 51,0, 69,16, 78,10, 114,28, 114,50, 0,50 };
    static const int8_t foreground[] = { 0,0, 22,14, 43,12, 61,20, 86,10, 114,4, 114,26, 0,26 };
    box(x, 491, 114, 104, negative ? 0x214452FFu : 0xAA503CFFu);
    box(x, 525, 114, 35, negative ? 0x2E6473FFu : 0xD17850FFu);
    box(x, 537, 114, 2, negative ? 0x468291FFu : 0xE9955AFFu);
    shape(x + 76, 510, sun, 8, negative ? 0x142D40FFu : 0xFFD38AFFu, 1);
    shape(x, 545, ridge, 9, negative ? 0x4A9EAAFFu : 0x754052FFu, 1);
    shape(x, 569, foreground, 8, negative ? 0x86CDBBFFu : 0x382436FFu, 1);
}

static int film_draw_ok(void)
{
    /* Check artwork and each FDL submission before a subsequent draw can
     * consume a sticky VG error. The outer renderer still checks its own. */
    uint32_t error = FW_VG_GET_ERROR();
    if (error == 0x1000u) reset_gpu_handles();
    return error == 0;
}

__attribute__((noinline))
static int draw_shot_strip(int surf_h)
{
    film_rail(454);
    film_rail(604);
    box(232, 475, 560, 7, 0x34201AFFu);
    box(232, 482, 560, 122, 0x201713FFu);
    box(232, 604, 560, 7, 0x34201AFFu);
    box(250, 489, 118, 108, 0x9E6044FFu);
    box(656, 489, 118, 108, 0x46777BFFu);
    box(377, 489, 270, 108, 0x694838FFu);
    box(378, 490, 268, 106, 0x291E19FFu);
    film_print(252, 0);
    film_print(658, 1);

    return film_draw_ok() &&
        draw_text_center(surf_h, 512, 529, 34, 0xFFF0D6FFu, "胶片冲洗中|Developing film") &&
        film_draw_ok() &&
        draw_text_center(surf_h, 512, 568, 16, 0xE5BF9DFFu,
                         "请等待冲印完成|Please wait for development to finish") &&
        film_draw_ok();
}
