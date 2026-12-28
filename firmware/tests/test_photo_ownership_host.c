/* The shared CDU lanes must have at most one active color writer. */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include "s1_photo_abi.h"
#include "s1_fs_abi.h"

static int fail_retire, retired_lut, retired_film;
static int playback(void) { return 0; }
static int retire_lut(void) { ++retired_lut; return fail_retire; }
static int retire_film(void) { ++retired_film; return 0; }
static void unused(void *ctx, S1PhotoPass *pass) { (void)ctx; (void)pass; assert(0); }

static unsigned writers(void)
{
    S1PhotoStats stats;
    s1_photo_get_stats(&stats);
    return stats.active_count;
}

int main(void)
{
    static const S1PhotoFast provider = {0};
    S1PhotoEffectSpec spec = {.plugin_fourcc = 0x4C555450u, .process = unused};
    s1_photo_test_reset();
    s1_photo_set_loading_owner(0);
    S1PhotoHandle lut = s1_photo_register(&spec);
    spec.plugin_fourcc = 0x46494C4Du;
    spec.flags = S1_PHOTO_FLAG_EXCLUSIVE;
    s1_photo_set_loading_owner(7);
    S1PhotoHandle film = s1_photo_register(&spec);
    assert(lut >= 0 && film >= 0 && lut != film);
    s1_photo_bind_group(lut, retire_lut, &provider);
    s1_photo_bind_group(film, retire_film, NULL);

    assert(!s1_photo_fast() && s1_photo_select(film) < 0);
    s1_photo_bind_playback(lut, playback);
    assert(s1_photo_fast() == &provider);
    assert(!s1_photo_set_active(lut, 1));
    assert(s1_photo_set_active(film, 1) < 0 && writers() == 1);
    s1_photo_test_lock_main_lane(1);
    assert(s1_photo_config_busy() && s1_photo_select(film) < 0);
    s1_photo_test_lock_main_lane(0);
    assert(!retired_lut && writers() == 1);

    fail_retire = 1;
    assert(s1_photo_select(film) < 0 && retired_lut == 1 && writers() == 1);
    fail_retire = 0;
    assert(!s1_photo_select(film) && retired_lut == 2 && !writers());
    assert(s1_photo_config_busy() && s1_photo_set_active(lut, 1) < 0);
    assert(!s1_photo_set_active(film, 1));
    s1_photo_end_edit(film);
    assert(!s1_photo_config_busy() && writers() == 1);
    assert(!s1_photo_select(lut) && retired_film == 1 && !writers());
    assert(!s1_photo_set_active(lut, 1));
    s1_photo_end_edit(lut);
    s1_photo_remove_owner(0);
    assert(!s1_photo_fast() && !writers() && s1_photo_select(film) < 0);
    assert(s1_fs_media_try() && !s1_fs_media_try());
    s1_fs_media_release();
    assert(s1_fs_media_try());
    s1_fs_media_release();
    puts("[PASS] LUT/Film selection, busy lanes, rollback and media ownership");
    return 0;
}
