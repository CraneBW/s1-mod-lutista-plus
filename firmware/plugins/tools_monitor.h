/* TOOLS owns display settings only. Trap Focus keeps its own HUD callback. */

static int32_t mon_frame, mon_grid, mon_safe, mon_color;

static void monitor_changed(int32_t value)
{
    (void)value;
    const S1Monitor m = {.frame=mon_frame, .grid=mon_grid, .safe=mon_safe, .false_color=mon_color};
    if (S1_IMAGE_HAS(s_tools_api, monitor_publish))
        s1_imaging(s_tools_api)->monitor_publish(S1_MONITOR_V1, S1_MONITOR_GUIDES, &m);
}

static void monitor_status(char *out, uint32_t cap)
{
    s1_monitor_text(out, cap, mon_color ? "NEEDS_CAPTURE" : "OFF");
}

static void monitor_diagnostic(char *out, uint32_t cap)
{
    unsigned status = S1_IMAGE_HAS(s_tools_api, monitor_status) ?
                      s1_imaging(s_tools_api)->monitor_status() : S1_MON_NO_SDK;
    S1Monitor m;
    int requested = mon_color || (S1_IMAGE_HAS(s_tools_api, monitor_read) &&
        !s1_imaging(s_tools_api)->monitor_read(S1_MONITOR_V1,&m) && m.base && m.thirds);
    s1_monitor_text(out,cap,!requested && status != S1_MON_SURF_SKIP ? "OFF" :
                    s1_monitor_code(status));
}

static void tools_attach_pages(const S1SdkApi *api)
{
    static const char *const ratios[] = {"OFF","2.39:1","1.85:1","16:9","4:3","9:16","2.00:1","1:1"};
    static const char *const grids[] = {"OFF","Thirds","Golden","Center Cross",
        "4x4 Grid","Diagonals","3x3 + Cross","3x3 + Diag"};
    static const char *const areas[] = {"OFF","90% Action","80% Title","Both"};
    static const char *const ranges[] = {"OFF","Video Range (16-235)","Full Range (0-255)"};
    /* 100..103: monitor v1 KV, separate from Curtain and Trap Focus. */
    static const S1UiItem items[] = {
        {S1_UI_ENUM,S1_UI_FLAG_PERSIST,100,"画幅线|Frame Lines",.u.enm={&mon_frame,ratios,8,monitor_changed}},
        {S1_UI_ENUM,S1_UI_FLAG_PERSIST,101,"构图网格|Guides",.u.enm={&mon_grid,grids,8,monitor_changed}},
        {S1_UI_ENUM,S1_UI_FLAG_PERSIST,102,"安全区|Safe Areas",.u.enm={&mon_safe,areas,4,monitor_changed}},
        {S1_UI_ENUM,S1_UI_FLAG_PERSIST,103,"伪色|False Color",.u.enm={&mon_color,ranges,3,monitor_changed}},
        {.type=S1_UI_INFO,.label="伪色帧验证|FC Frame Check",.u.info={250,monitor_status}},
        {.type=S1_UI_INFO,.label="上次取景|Last LiveView",.u.info={250,monitor_diagnostic}}
    };
    static const S1UiPage page = {"监看 (构图/伪色)|Monitor (Guides/FC)",items,sizeof items/sizeof *items};
    if (!S1_IMAGE_HAS(api, ui_attach_page)) return;
    mon_frame = mon_grid = mon_safe = mon_color = 0;
    if (S1_IMAGE_HAS(api, monitor_publish) && !s1_imaging(api)->ui_attach_page(S1_UI_PAGE_V1,"LUT",&page))
        monitor_changed(0);
}
