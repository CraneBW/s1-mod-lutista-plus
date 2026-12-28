/* TOOLS owns display settings only. Trap Focus keeps its own HUD callback. */

static int32_t mon_color;

static void monitor_changed(int32_t value)
{
    (void)value;
    const S1Monitor m = {.false_color=mon_color};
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
    static const char *const ranges[] = {"OFF","Video Range (16-235)","Full Range (0-255)"};
    /* 103: monitor v1 KV, separate from Curtain and Trap Focus. */
    static const S1UiItem items[] = {
        {S1_UI_ENUM,S1_UI_FLAG_PERSIST,103,"伪色|False Color",.u.enm={&mon_color,ranges,3,monitor_changed}},
        {.type=S1_UI_INFO,.label="伪色帧验证|FC Frame Check",.u.info={250,monitor_status}},
        {.type=S1_UI_INFO,.label="上次取景|Last LiveView",.u.info={250,monitor_diagnostic}}
    };
    static const S1UiPage page = {"监看 (伪色)|Monitor (FC)",items,sizeof items/sizeof *items};
    if (!S1_IMAGE_HAS(api, ui_attach_page)) return;
    mon_color = 0;
    if (S1_IMAGE_HAS(api, monitor_publish) && !s1_imaging(api)->ui_attach_page(S1_UI_PAGE_V1,"LUT",&page))
        monitor_changed(0);
}
