/* Corrupted S1MB fixtures. Check the real loader, allocation lifetime
 * and blank-menu fallback. No injected application results. */
static void run_scene(void)
{
    REQUIRE(EXPECT_SKIN);
    S1HeapStats before, after;
    api->heap_get_stats(&before);
    scene_frame("cold",main_swap,0);
    scene_turn(180);
    scene_open();
    scene_turn(12);
    scene_frame("invalid",main_swap,0);
    unsigned io = fs_ops;
    scene_turn(48);
    scene_frame("stable",main_swap,0);
    REQUIRE(io == fs_ops);
    api->heap_get_stats(&after);
    REQUIRE(after.used_bytes == before.used_bytes);
    REQUIRE(after.largest_free == before.largest_free);
    REQUIRE(after.peak_used_bytes > before.used_bytes);
    scene_key(0,256);
    scene_frame("exit",main_swap,0);
    REQUIRE(!kv_creates && !kv_writes);
}
