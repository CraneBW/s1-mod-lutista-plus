#include "s1_guides.h"

static int monitor_live(S1Monitor *m)
{
    if (s1_monitor_read(S1_MONITOR_V1,m) ||
        !(m->frame || m->grid || m->safe || m->base || m->false_color))
        return 0;
#ifdef S1_HOST_TEST
    unsigned display = host_display;
#else
    unsigned display = *(volatile const uint8_t *)(uintptr_t)S1_RAM_LV_DISP_MODE;
#endif
    return display == 1 && s1_key_get_screen_state() == S1_KEY_SCOPE_LIVEVIEW;
}

/* Only called under s_render_busy. Cache logical coordinates, never EGL
 * handles or a plugin address. No table generation, VFS or SDK heap here. */
__attribute__((noinline))
static void monitor_guides(const S1Monitor *m, unsigned mode, const GuideWindow *window)
{
    static GuidePlan plan;
    static GuideRect previous;
    static unsigned prev_layout, prev_mode, prev_gen;
    GuideRect r = guide_active_rect(s_last_vp_w,s_last_vp_h,window);
    unsigned gen = window ? window->gen : 0;
    unsigned layout = m->frame | m->grid << 3 | m->safe << 6 | (unsigned)m->generation << 8;
    if (layout != prev_layout || mode != prev_mode || gen != prev_gen ||
        r.x != previous.x || r.y != previous.y || r.w != previous.w || r.h != previous.h) {
        guide_layout(&plan,r,m);
        previous = r;
        prev_mode = mode;
        prev_gen = gen;
        prev_layout = layout;
    }
    for (unsigned i = 0; i < plan.count; ++i) {
        const GuideFill *f = &plan.fills[i];
        const GuideRect *r = &f->rect;
        if (f->kind >= GUIDE_DOWN) {
            static const uint8_t segments[] = {SEG_MOVE_TO, SEG_LINE_TO};
            int y = s_last_surf_h-r->y;
            int16_t points[] = {r->x, f->kind == GUIDE_DOWN ? y : y-r->h,
                                r->x+r->w, f->kind == GUIDE_DOWN ? y-r->h : y};
            set_paint_rgba(s_paint_stroke,f->rgba);
            FW_VG_PATH_DMP(0u,VG_PATH_DATATYPE_S_16,F32_1_0,F32_0_0,2,segments,points,VG_STROKE_PATH);
        } else draw_rect(s_last_surf_h,r->x,r->y,r->w,r->h,f->rgba,
                         f->kind == GUIDE_BORDER ? VG_STROKE_PATH : VG_FILL_PATH);
    }
}

/* These are viewport coordinates. Unlike skin box/draw_cell (designed
 * in 1024x682 space), do not scale the computed origin a second time. */
static void legend_box(int x, int y, int w, int h, uint32_t rgba)
{
    draw_rect(s_last_surf_h,x,y,w,h,rgba,VG_FILL_PATH);
}

__attribute__((noinline))
static int monitor_legend(const S1Monitor *m)
{
    static const char *const bands[] = {"<5","5-15","36-46","55-70","86-98","98+"};
    static const uint32_t colors[] = {
        0x8b45ffff,0x2580ffff,0x28d66bff,0xff80b8ff,0xffda28ff,0xff3030ff
    };
    if (!m->base && !m->false_color) return 1;
    if (!fdl_ready()) return 0;
    int fc = m->false_color && m->applied;
    int blocked = s1_monitor_grade(m) && !m->applied;
    int ei = m->base ? sx(230) : 0;
    int width = ei + (fc || blocked ? sx(552) : sx(190));
    int left = (s_last_vp_w-width)/2;
    int top = s_last_vp_h - sy(87), bottom = s_last_vp_h - sy(39);
    /* Disjoint rounded shoulders: no repeated alpha at the corners. */
    static const uint8_t edge[] = {12,7,4,2};
    for (int i = 0; i < 4; ++i) {
        int dx = sx(edge[i]), a = sy(i*3), b = sy((i+1)*3);
        legend_box(left+dx,top+a,width-2*dx,b-a,0x0b1019e8);
        legend_box(left+dx,bottom-b,width-2*dx,b-a,0x0b1019e8);
    }
    legend_box(left,top+sy(12),width,bottom-top-2*sy(12),0x0b1019e8);
    if (m->base) {
        char text[24];
        s1_ei_label(text,sizeof text,m->base,m->thirds);
        draw_text_center(s_last_surf_h,left+ei/2,top+sy(24),sx(21),0xffffffff,text);
        left += ei;
    }
    if (blocked) {
        unsigned status = s1_monitor_status();
        if (status == S1_MON_WAIT_PLANE || status == S1_MON_WAIT_LCD ||
            status == S1_MON_QUEUED || status == S1_MON_UPLOADING) {
            draw_text_center(s_last_surf_h,left+sx(276),top+sy(24),sx(19),0xffda28ff,
                m->false_color ? "伪色 · 等待显示更新|False color · waiting for display" :
                                 "EI · 等待显示更新|EI · waiting for display");
            return 1;
        }
        if (status == S1_MON_FORMAT_UNKNOWN || status == S1_MON_NO_MEM) {
            draw_text_center(s_last_surf_h,left+sx(276),top+sy(13),sx(18),0xffffffff,
                status == S1_MON_NO_MEM ? "监看 LUT 内存不足，切回已用设置或稍后重试|Monitor LUT memory low · return or retry" :
                                        "未确认显示层，请返回取景|Display layer unknown · return to live view");
            draw_text_center(s_last_surf_h,left+sx(276),top+sy(34),sx(15),0xffda28ff,
                status == S1_MON_NO_MEM ? "NO_MEM" : "FORMAT_UNKNOWN · NEEDS_CAPTURE");
            return 1;
        }
        if (status == S1_MON_TAKE_UNKNOWN || status == S1_MON_STOCK_OFF ||
            status == S1_MON_TABLE_REPLACED) {
            draw_text_center(s_last_surf_h,left+sx(276),top+sy(13),sx(18),0xffffffff,
                m->false_color ? "伪色未确认，请重新开关|False color unconfirmed · toggle again" :
                                 "EI 未确认，请重新开关|EI unconfirmed · toggle again");
            draw_text_center(s_last_surf_h,left+sx(164),top+sy(34),sx(15),0xffda28ff,
                             s1_monitor_code(status));
            draw_text_center(s_last_surf_h,left+sx(392),top+sy(34),sx(15),0xffffffff,
                             "NEEDS_CAPTURE");
            return 1;
        }
        draw_text_center(s_last_surf_h,left+sx(58),top+sy(24),sx(19),0xffffffff,
                         m->false_color ? "FC OFF" : "HUD only");
        draw_text_center(s_last_surf_h,left+sx(220),top+sy(24),sx(20),0xffda28ff,
                         s1_monitor_code(status));
        draw_text_center(s_last_surf_h,left+sx(438),top+sy(24),sx(19),0xffffffff,"NEEDS_CAPTURE");
        return 1;
    }
    if (!fc) {
        draw_text_center(s_last_surf_h,left+sx(95),top+sy(24),sx(19),0xffda28ff,
                         m->thirds ? "LUT_TAKEN" : "0 EV / HUD only");
        return 1;
    }
    draw_text_center(s_last_surf_h,left+sx(56),top+sy(24),sx(18),0xffffffff,"Display %");
    for (unsigned i = 0; i < 6; ++i) {
        int x = left+sx(112+i*72);
        legend_box(x,top+sy(9),sx(64),sy(8),colors[i]);
        draw_text_center(s_last_surf_h,x+sx(32),top+sy(31),sx(16),0xffffffff,bands[i]);
    }
    return 1;
}
