/* Actual initial image succeeds. The first real display can lack
 * destination space. Use the validated cached source to resize. */
static void detail_group(char stage)
{
    for (unsigned i=0;i<13;++i) {
        char name[]="a-00";
        name[0]=stage;
        name[2]+=(char)(i/10);
        name[3]+=(char)(i%10);
        scene_frame(name,main_swap,0);
        scene_turn(3);
    }
}
static void run_scene(void)
{
    REQUIRE(EXPECT_SKIN);
    S1HeapStats base, end;
    api->heap_get_stats(&base);
    scene_turn(180);
    detail_group('a');
    unsigned io=fs_ops;
    scene_open();
    detail_group('b');
    scene_key(0,256);
    scene_frame("closed",main_swap,0);
    scene_turn(4);
    scene_open();
    scene_frame("reopen",main_swap,0);
    scene_turn(3);
    REQUIRE(fs_ops==io);
    scene_key(0,256);
    W(S1_RAM_REC_STATE)=1;
    scene_frame("record",main_swap,0);
    api->heap_get_stats(&end);
    REQUIRE(end.used_bytes==base.used_bytes && !kv_creates && !kv_writes);
}
