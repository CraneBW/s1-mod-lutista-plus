/* Exercise the private slot 7 row adapter against the unchanged standalone
 * optical menu. The test-only reference is never linked in the .S1P. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../plugins/film_sim_plugin.c"

static _Alignas(64) uint8_t image[FO_PACK_BYTES(FO_PACK_MAX)];
static unsigned checks;

static void verify(const FoOptions *initial, unsigned id, FoMenuId ref_id, int32_t value)
{
    FoOptions expected;
    memcpy(&lab, initial, sizeof lab);
    memcpy(&expected, initial, sizeof expected);
    const int match = initial->enabled && fo_ui_adjust(&expected, ref_id, value) == FO_OK;
    assert(lab_adjust(id, value) == match);
    assert(!memcmp(&lab, &expected, sizeof lab));
    ++checks;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    const size_t size = fread(image, 1, sizeof image, f);
    assert(!ferror(f) && fgetc(f) == EOF && !fclose(f));
    FoPack input = {0};
    assert(fo_pack_mount(&input, image, size) == FO_OK);
    assert(fo_pack_count(&input));
    static const FoMenuId ref_ids[] = {
        FO_MENU_PRECISION, FO_MENU_SHUTTER, FO_MENU_DIR, FO_MENU_CLUMP,
        FO_MENU_LAB_RADIUS, FO_MENU_LAB_HALO, FO_MENU_LAB_BLOOM, FO_MENU_LAB_THRESHOLD,
        FO_MENU_BASIC_GRAIN, FO_MENU_CHROMA, FO_MENU_TEMPERATURE, FO_MENU_LAB_KNEE
    };
    _Static_assert(sizeof ref_ids / sizeof *ref_ids == CTRL_COUNT, "cover every Lab control");
    for (unsigned preset = 0; preset < fo_pack_count(&input); ++preset) {
        FoOptions initial;
        memset(&initial, 0, sizeof initial);
        assert(fo_options_default(&initial, &input) == FO_OK);
        assert(fo_options_select(&initial, &input, preset) == FO_OK);
        assert(!fo_ui_enable(&initial, 1, 1));
        for (unsigned id = 0; id < CTRL_COUNT; ++id) {
            const S1UiItem *row = id < CTRL_BASIC_GRAIN ? &items[SLOW + 1 + id] :
                                                       &extra_rows[id - CTRL_BASIC_GRAIN];
            const FoMenuItem *ref = fo_menu_row(&initial, ref_ids[id]);
            assert(ref && ref->id == ref_ids[id]);
            if (row->type == S1_UI_ENUM) {
                assert(row->u.enm.val == controls + id && !ref->low && ref->step == 1);
                assert(row->u.enm.count == ref->high + 1);
            } else {
                assert(row->type == S1_UI_INT && row->u.num.val == controls + id);
                assert(row->u.num.min == ref->low && row->u.num.max == ref->high && row->u.num.step == ref->step);
            }
            for (int value = ref->low - 2; value <= ref->high + 2; ++value)
                verify(&initial, id, ref->id, value);
            verify(&initial, id, ref->id, INT32_MIN);
            verify(&initial, id, ref->id, INT32_MAX);
            FoOptions rejected = initial;
            rejected.enabled = 0;
            verify(&rejected, id, ref->id, ref->low);
            rejected = initial;
            rejected.look.pack = NULL;
            verify(&rejected, id, ref->id, ref->low);
        }
    }
    printf("PASS: %u Lab row comparisons (%u presets, valid and rejected values)\n",
           checks, fo_pack_count(&input));
    fo_pack_close(&input);
}
