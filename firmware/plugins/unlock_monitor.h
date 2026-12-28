/* Read-only exposure reference. No camera sensitivity or AE setters. */
static int32_t ei_base, ei_thirds;

static void ei_changed(int32_t value)
{
    (void)value;
    const S1Monitor m = {.base=ei_base, .thirds=ei_thirds};
    if (S1_IMAGE_HAS(s_api, monitor_publish))
        s1_imaging(s_api)->monitor_publish(S1_MONITOR_V1, S1_MONITOR_EI, &m);
}

static void ei_value(char *out, uint32_t cap)
{
    s1_ei_label(out, cap, ei_base, ei_thirds);
}

static void meter_ref(char *out, uint32_t cap)
{
    static const char *const notes[] = {
        "+2 EV","+1 2/3 EV","+1 1/3 EV","+1 EV","+2/3 EV","+1/3 EV","0 EV",
        "-1/3 EV","-2/3 EV","-1 EV","-1 1/3 EV","-1 2/3 EV","-2 EV"
    };
    s1_monitor_text(out,cap,ei_base && ei_thirds >= -6 && ei_thirds <= 6 ? notes[ei_thirds+6] : "OFF");
}

static void ei_preview(char *out, uint32_t cap)
{
    unsigned code = S1_IMAGE_HAS(s_api, monitor_status) ? s1_imaging(s_api)->monitor_status() : S1_MON_NO_SDK;
    s1_monitor_text(out,cap,!ei_base ? (ei_thirds ? "BASE OFF" : "OFF") :
                    !ei_thirds ? "0 EV / HUD only" : s1_monitor_code(code));
}

static void ei_frame(char *out, uint32_t cap)
{
    s1_monitor_text(out,cap,ei_base && ei_thirds ? "NEEDS_CAPTURE" : "OFF");
}

static void unlock_attach_pages(const S1SdkApi *api)
{
    static const char *const bases[] = {"OFF","640","4000"};
    static const S1UiItem exposure[] = {
        {S1_UI_ENUM,S1_UI_FLAG_PERSIST,100,"EI 基准 (不改 ISO)|EI Base (ISO unchanged)",.u.enm={&ei_base,bases,3,ei_changed}},
        {S1_UI_INT,S1_UI_FLAG_PERSIST,101,"预览补偿|Preview Offset",.u.num={&ei_thirds,-6,6,1,3,0,"/3 EV",ei_changed}},
        {.type=S1_UI_INFO,.label="监看参考|Reference",.u.info={0,ei_value}},
        {.type=S1_UI_INFO,.label="测光参考|Meter Ref",.u.info={0,meter_ref}},
        {.type=S1_UI_INFO,.label="预览状态|Preview Status",.u.info={250,ei_preview}},
        {.type=S1_UI_INFO,.label="预览帧验证|Frame Check",.u.info={250,ei_frame}}
    };
    static const S1UiPage ei = {"EI 参考|EI HUD (Ref)", exposure, sizeof exposure/sizeof *exposure};
    if (!S1_IMAGE_HAS(api, ui_attach_page)) return;
    ei_base = ei_thirds = 0;
    if (S1_IMAGE_HAS(api, monitor_publish) && !s1_imaging(api)->ui_attach_page(S1_UI_PAGE_V1,"LUT",&ei))
        ei_changed(0);
}
