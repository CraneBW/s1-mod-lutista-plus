/* Use the installed app, key filter, PB3 allocator and EGL swaps. The
 * probe observes heap statistics only through the public plugin API. */
#include "s1_menu_photo_abi.h"

static S1HeapStats wall_stats(void)
{
    S1HeapStats stats;
    api->heap_get_stats(&stats);
    return stats;
}

static void wall_frames(char group, unsigned count)
{
    for (unsigned i=0; i<count; ++i) {
        char k[]="a-00";
        k[0]=group;
        k[2]+=(char)(i/10);
        k[3]+=(char)(i%10);
        scene_frame(k,main_swap,0);
        scene_turn(3);
    }
}

static void wall_press(int down)
{
    uint32_t packet[22]={0};
    if (down) packet[0]=packet[1]=512;
    else packet[3]=512;
    LINK(S1_SITE_KEY_FILTER_A,void (*)(void *))(packet);
    REQUIRE(packet[down ? 1:3]==512);
}

static void run_scene(void)
{
    REQUIRE(EXPECT_SKIN);
    const File *art=lookup("B:\\LUTISTA\\MENUBG.S1B");
    REQUIRE(art && art->n>S1_MENU_PHOTO_HEADER);
    const uint8_t *photo=(const uint8_t *)(uintptr_t)art->data;
    unsigned bytes=art->n-S1_MENU_PHOTO_HEADER;
    unsigned source=photo[4]==S1_MENU_DETAIL ? S1_DETAIL_ALLOCATION(bytes) : bytes;
    S1HeapStats empty=wall_stats();
    REQUIRE(empty.pool_base==S1_PB3_HEAP_BASE);
    metric("pool bytes=",empty.pool_size);
    metric("base bytes=",empty.used_bytes);
    scene_frame("cold",main_swap,0);
    scene_turn(180);
    wall_frames('a',12);
    unsigned io=fs_ops;
    scene_open();
    scene_frame("before",main_swap,0);
    scene_turn(3);
    scene_key(0,256);
    scene_frame("back",main_swap,0);
    S1HeapStats kept=wall_stats();
    metric("cache bytes=",kept.used_bytes-empty.used_bytes);
    metric("remaining contiguous=",kept.largest_free);
    wall_press(1);
    scene_frame("full",main_swap,0);
    scene_turn(40);
    scene_frame("held",main_swap,0);
    wall_press(0);
    scene_turn(40);
    wall_frames('b',12);
    scene_open();
    scene_frame("after",main_swap,0);
    scene_turn(4);
    metric("after shot io=",fs_ops-io);
    REQUIRE(fs_ops==io);
    REQUIRE(kept.used_bytes==empty.used_bytes+source);
    REQUIRE(kept.alloc_count==empty.alloc_count+1);
    scene_key(0,256);
    scene_frame("closed",main_swap,0);

    /* Release the image, interrupt its first idle upload, then open
     * the foreground menu before there is a second idle redraw. */
    wall_press(1);
    scene_frame("second",main_swap,0);
    wall_press(0);
    scene_turn(40);
    scene_frame("progress",main_swap,0);
    wall_press(1);
    scene_frame("third",main_swap,0);
    wall_press(0);
    scene_turn(3);
    scene_open();
    wall_frames('c',12);
    scene_key(0,256);
    scene_frame("park",main_swap,0);
    metric("after rapid io=",fs_ops-io);
    REQUIRE(fs_ops==io && wall_stats().used_bytes==kept.used_bytes);

    REQUIRE(wall_stats().peak_used_bytes==kept.peak_used_bytes);
    /* A real competing allocation needs more than the current free span. */
    REQUIRE(kept.largest_free+64<=empty.largest_free);
    void *other=api->heap_alloc(kept.largest_free+64,64);
    REQUIRE(other);
    S1HeapStats competitor=wall_stats();
    REQUIRE(competitor.used_bytes==empty.used_bytes+kept.largest_free+64);
    REQUIRE(competitor.alloc_count==empty.alloc_count+1);
    metric("competing bytes=",competitor.used_bytes-empty.used_bytes);
    api->heap_free(other);
    REQUIRE(wall_stats().used_bytes==empty.used_bytes);
    scene_open();
    scene_frame("reclaimed",main_swap,0);
    scene_key(0,256);
    REQUIRE(fs_ops==io);
    wall_press(1);
    scene_frame("fourth",main_swap,0);
    wall_press(0);
    scene_turn(40);
    scene_open();
    scene_turn(5);
    wall_frames('d',12);
    REQUIRE(fs_ops>io);
    metric("after reclaim io=",fs_ops-io);
    scene_key(0,256);
    REQUIRE(wall_stats().used_bytes==kept.used_bytes);

    /* Low battery must release the RAM copy even when no menu is open. */
    W(S1_VA_LOW_BATT_FLAG_U32)=1;
    scene_frame("retired",main_swap,0);
    S1HeapStats last=wall_stats();
    REQUIRE(last.used_bytes==empty.used_bytes && last.largest_free==empty.largest_free);
    REQUIRE(last.peak_used_bytes==competitor.peak_used_bytes);
    REQUIRE(!kv_creates&&!kv_writes);
}
