/* Shared display strings for both menu skins. Keep storage identifiers,
 * remote paths, menu ownership and diagnostic records unchanged. Sorted
 * by UTF-8 bytes for a bounded lookup without allocation or I/O. */
static const char *ui_sc_text(const char *s)
{
    static const struct { const char *id, *text; } terms[] = {
        {"+ Lab 33³", "加光学 33³"},
        {"+ Lab 33³ + 65³", "加光学 33³ 和 65³"},
        {"0 EV / HUD only", "0 EV 仅显示数值"},
        {"3K Open Gate (60p/50p)", "3K 全传感器读取 (60p/50p)"},
        {"3K Open Gate 已关闭（已恢复原厂 C4K）", "3K 全传感器读取已关闭"},
        {"3x3 + Cross", "九宫格与十字"},
        {"3x3 + Diag", "九宫格与对角线"},
        {"4x4 Grid", "四乘四网格"},
        {"80% Title", "字幕安全区 80%"},
        {"90% Action", "动作安全区 90%"},
        {"ACTIVE", "已启用"},
        {"ALL-I 10-bit 全家桶", "10 位全帧内编码"},
        {"BACKUP", "备份"},
        {"BASE OFF", "基准关闭"},
        {"BUSY", "处理中"},
        {"BYPASS", "已旁路"},
        {"Bayer 防断层", "有序抖动防断层"},
        {"Both", "两者同时"},
        {"Build", "生成"},
        {"CAP2", "旧版监看 LUT 已满"},
        {"CORE", "系统"},
        {"Cache error", "缓存错误"},
        {"Cancelled", "已取消"},
        {"Center Cross", "中心十字"},
        {"Classic / Check SD", "日常模式，请检查存储卡"},
        {"Classic 33³", "日常 33³"},
        {"Coarse", "粗"},
        {"DISPLAY", "显示模式"},
        {"Diagonals", "对角线"},
        {"Display %", "亮度 %"},
        {"EI 参考", "EI 曝光参考"},
        {"FC OFF", "伪色关闭"},
        {"FORMAT_UNKNOWN", "格式未确认"},
        {"Failed", "失败"},
        {"Film", "胶片"},
        {"Film .S1L verified", "胶片缓存已验证"},
        {"Fine", "细"},
        {"Full Range (0-255)", "完整范围 (0–255)"},
        {"GUI_OUT", "输出模式不符"},
        {"Golden", "黄金分割"},
        {"HDMI_CACHE", "外接 LUT 占用"},
        {"HDMI_RAW", "外接原始输出"},
        {"HDMI_REQ", "HDMI 请求"},
        {"HUD only", "仅显示数值"},
        {"High", "高"},
        {"IDLE", "空闲"},
        {"LAST_PUSH", "上次提交"},
        {"LAYER_MISS", "图层不符"},
        {"LCD_ROUTE", "未确认背屏通道"},
        {"LUT 1", "LUT 1"},
        {"LUT 1 强度", "LUT 1 强度"},
        {"LUT 1 目标格调", "LUT 1 目标格调"},
        {"LUT 2", "LUT 2"},
        {"LUT 2 (叠加)", "LUT 2（叠加）"},
        {"LUT 2 强度", "LUT 2 强度"},
        {"LUT1强度", "LUT 1 强度"},
        {"LUT2强度", "LUT 2 强度"},
        {"LUT_TAKEN", "已读取 LUT"},
        {"LUT开关", "LUT 开关"},
        {"Lab 33³", "光学 33³"},
        {"Lab 65³", "光学 65³"},
        {"Low", "低"},
        {"Medium", "中等"},
        {"Mid", "中"},
        {"Missing", "未找到"},
        {"NA", "不可用"},
        {"NEEDS_CAPTURE", "待实测"},
        {"NONE", "无"},
        {"NOT_LIVE", "未在取景"},
        {"NO_APPLY", "未应用"},
        {"NO_APPLY_HK", "LUT 未接入"},
        {"NO_HOOK", "未接入"},
        {"NO_INTERNAL", "内屏未确认"},
        {"NO_MEM", "内存不足"},
        {"NO_OWNER", "未绑定"},
        {"NO_PB1", "界面未就绪"},
        {"NO_PB_HK", "回放未接入"},
        {"NO_PLANE", "无画面层"},
        {"NO_PUSH", "尚未提交"},
        {"NO_PUSH_HK", "显示未接入"},
        {"NO_SDK", "接口不可用"},
        {"NO_STYLE_CB", "未刷新格调"},
        {"NO_STYLE_HK", "格调未接入"},
        {"NO_TICK", "等待调度"},
        {"NO_TIMER", "计时未就绪"},
        {"No memory", "内存不足"},
        {"No output", "未输出"},
        {"No ★ Favorites", "暂无收藏"},
        {"OFF", "关闭"},
        {"OFF 关闭", "关闭"},
        {"ON", "开启"},
        {"ON 开启", "开启"},
        {"ONCE", "单次"},
        {"Optical Lab (Slow)", "光学冲印 · 慢速"},
        {"Owner", "已绑定"},
        {"PLAYBACK", "正在回放"},
        {"PUSH_ERR", "提交失败"},
        {"PUSH_OK", "已提交"},
        {"Photo busy", "照片处理中"},
        {"QUEUED", "已排队"},
        {"READY", "就绪"},
        {"REMOTE", "遥控"},
        {"Reading STOCKS.F2P", "正在读 STOCKS.F2P"},
        {"SD I/O error", "存储卡读写失败"},
        {"SD busy", "存储卡忙"},
        {"STOCKS.F2P · Missing", "缺少 STOCKS.F2P"},
        {"STOCK_OFF", "原厂关闭"},
        {"STYLE", "格调不符"},
        {"STYLE_RACE", "格调变化"},
        {"SUPPRESS", "暂缓刷新"},
        {"SURF_SKIP", "跳过重绘"},
        {"Safe-Gate v2", "安全检查 2"},
        {"Saved 17³", "已保存 17³"},
        {"Soft", "柔和"},
        {"Strong", "强"},
        {"Subtle", "轻微"},
        {"TABLE_MISS", "LUT 不符"},
        {"TABLE_REPLACED", "LUT 被替换"},
        {"TAKE_UNKNOWN", "读取未确认"},
        {"TOOLS", "工具"},
        {"Thirds", "三分线"},
        {"UNKNOWN", "未知"},
        {"UNLOCK", "扩展"},
        {"UPLOADING", "正在传输"},
        {"Unsupported", "不支持"},
        {"VP_MATCH", "视口匹配"},
        {"Video Range (16-235)", "视频范围 (16–235)"},
        {"WAIT", "等待"},
        {"WAIT_AVIO", "等待显示"},
        {"WAIT_LCD", "正在确认背屏"},
        {"WAIT_PLANE", "等待画面层"},
        {"★ FAV", "★ 收藏"},
        {"全局 Live View 浮窗总开关", "取景浮窗总开关"},
        {"启用 LUT (监看+直出)", "启用 LUT（取景与直出）"},
        {"未设置 (回STD)", "未设置（恢复标准）"},
        {"相机热点 (AP + Web)", "相机热点与网页控制"},
        {"连接外部热点 (5G + Web)", "连接外部热点与网页控制"},
    };
    unsigned lo = 0, hi = sizeof terms / sizeof *terms;
    while (lo < hi) {
        unsigned mid = (hi + lo) / 2;
        const uint8_t *a = (const uint8_t *)s;
        const uint8_t *b = (const uint8_t *)terms[mid].id;
        while (*a && *a == *b) { ++a; ++b; }
        if (*a == *b) return terms[mid].text;
        if (*a < *b) hi = mid;
        else lo = mid + 1;
    }
    return s;
}

/* Localize bounded numeric photo statistics only in the FDL display.
 * Remote and diagnostic readers continue to see the stable field names. */
static const char *ui_sc_prefix(const char *s, const char *term)
{
    while (*term) if (*s++ != *term++) return 0;
    return s;
}

static const char *ui_sc_photo_stat(const char *src, char *tmp, unsigned cap)
{
    if (!src || !*src || !tmp || cap < 64 || src == tmp) return 0;
    const char *v = ui_sc_prefix(src, "avg_luma_delta=");
    if (v && (*v == '+' || *v == '-')) {
        const char *n = v+1;
        while (*n >= '0' && *n <= '9') ++n;
        if (*n || n == v+1 || n-v > 11) return 0;
        for (unsigned i=0; i<=(unsigned)(n-v); ++i) tmp[i] = v[i];
        return tmp;
    }
    const char *on = ui_sc_prefix(src, "ACTIVE "), *off = ui_sc_prefix(src, "OFF ");
    const char *ms = ui_sc_prefix(on ? on : off ? off : src, "last_ms=");
    if (!ms) return 0;
    const char *a = ms;
    while (*a >= '0' && *a <= '9') ++a;
    const char *frames = ui_sc_prefix(a, "ms frames=");
    if (ms == a || a-ms > 10 || !frames) return 0;
    const char *end = frames;
    while (*end >= '0' && *end <= '9') ++end;
    if (frames == end || end-frames > 10 || *end) return 0;
    char *to = tmp;
    const char *label = on ? "已启用  " : off ? "关闭  " : "上次 ";
    while (*label) *to++ = *label++;
    while (ms < a) *to++ = *ms++;
    for (const char *p = " ms · "; *p; ++p) *to++ = *p;
    while (frames < end) *to++ = *frames++;
    for (const char *p = " 张"; *p; ++p) *to++ = *p;
    *to = 0;
    return tmp;
}
