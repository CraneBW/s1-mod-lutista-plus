#ifndef S1_GUIDES_H
#define S1_GUIDES_H

#include "s1_monitor.h"

typedef struct { int x, y, w, h; } GuideRect;
typedef struct {
    GuideRect active_rect; /* verified logical crop; independent of the EGL surface */
    uint32_t gen;
} GuideWindow;

static inline GuideRect guide_active_rect(int w, int h, const GuideWindow *window)
{
    if (!window) return (GuideRect){0,0,w,h};
    GuideRect r = window->active_rect;
    int64_t right = (int64_t)r.x+r.w, bottom = (int64_t)r.y+r.h;
    if (r.x < 0) r.x = 0;
    if (r.y < 0) r.y = 0;
    if (right > w) right = w;
    if (bottom > h) bottom = h;
    if (right <= r.x || bottom <= r.y) return (GuideRect){0};
    r.w = (int)right-r.x;
    r.h = (int)bottom-r.y;
    return r;
}

enum { GUIDE_FILL, GUIDE_BORDER, GUIDE_DOWN, GUIDE_UP };
typedef struct { GuideRect rect; uint32_t rgba; unsigned kind; } GuideFill;
typedef struct {
    unsigned count;
    GuideFill fills[20]; /* Also bounds the number of OpenVG commands. */
} GuidePlan;

/* Half-open logical image rectangle. Fit in units of two pixels so an
 * odd residual pixel stays on the right or bottom. */
static int guide_frame(GuideRect view, unsigned frame, GuideRect *out)
{
    static const uint8_t ratios[][2] = {
        {0,0},{239,100},{37,20},{16,9},{4,3},{9,16},{2,1},{1,1}
    };
    if (frame >= 8 || view.w <= 0 || view.h <= 0 || view.x < 0 || view.y < 0 ||
        view.x > 32767-view.w || view.y > 32767-view.h) return 0;
    if (frame) {
        int n = ratios[frame][0], d = ratios[frame][1];
        int w = view.w/2, h = view.h/2;
        if (w*d > h*n) w = (h*n + d/2)/d;
        else h = (w*d + n/2)/n;
        if (!w || !h) return 0;
        view.x += view.w/2 - w;
        view.y += view.h/2 - h;
        view.w = 2*w;
        view.h = 2*h;
    }
    *out = view;
    return 1;
}

static void guide_fill(GuidePlan *p, int x, int y, int w, int h, uint32_t rgba)
{
    if (w > 0 && h > 0 && p->count < sizeof p->fills/sizeof *p->fills)
        p->fills[p->count++] = (GuideFill){{x,y,w,h},rgba,GUIDE_FILL};
}

static void guide_outline(GuidePlan *p, GuideRect r, uint32_t color)
{
    guide_fill(p,r.x,r.y,r.w,1,color);
    guide_fill(p,r.x,r.y+r.h-1,r.w,1,color);
    guide_fill(p,r.x,r.y+1,1,r.h-2,color);
    guide_fill(p,r.x+r.w-1,r.y+1,1,r.h-2,color);
}

static int guide_cut(int extent, unsigned grid)
{
    return grid == 1 ? extent/3 : ((extent-1)*12516 + 16384) >> 15;
}

static void guide_layout(GuidePlan *p, GuideRect view, const S1Monitor *m)
{
    GuideRect r;
    p->count = 0;
    if (!guide_frame(view,m->frame,&r)) return;
    int x = r.x, y = r.y, w = r.w, h = r.h;
    if (m->frame) {
        guide_fill(p,view.x,view.y,view.w,y-view.y,0x00000088);
        guide_fill(p,view.x,y+h,view.w,view.y+view.h-y-h,0x00000088);
        guide_fill(p,view.x,y,x-view.x,h,0x00000088);
        guide_fill(p,x+w,y,view.x+view.w-x-w,h,0x00000088);
        if (m->grid >= 4 && w >= 12 && h >= 12) {
            /* One inset stroke instead of four fills leaves room for six lines. */
            guide_fill(p,x+1,y+1,w-2,h-2,0xffffffc0);
            p->fills[p->count-1].kind = GUIDE_BORDER;
        } else guide_outline(p,r,0xffffffc0);
    }
    if (w < 12 || h < 12) return;
    const uint32_t ink = 0xffffffb0;
    if (m->grid == 1 || m->grid == 2 || m->grid == 6 || m->grid == 7) {
        unsigned cut = m->grid == 2 ? 2 : 1;
        int dx = guide_cut(w,cut), dy = guide_cut(h,cut);
        guide_fill(p,x+dx,y,1,h,ink);
        guide_fill(p,x+w-1-dx,y,1,h,ink);
        guide_fill(p,x,y+dy,w,1,ink);
        guide_fill(p,x,y+h-1-dy,w,1,ink);
    }
    if (m->grid == 4) {
        for (int i = 1; i <= 3; ++i) {
            guide_fill(p,x+i*w/4,y,1,h,ink);
            guide_fill(p,x,y+i*h/4,w,1,ink);
        }
    }
    if (m->grid == 5 || m->grid == 7) {
        for (unsigned k = GUIDE_DOWN; k <= GUIDE_UP; ++k) {
            guide_fill(p,x+2,y+2,w-4,h-4,ink);
            p->fills[p->count-1].kind = k;
        }
    }
    if (m->grid == 3 || m->grid == 6) {
        int arm = (w < h ? w : h)/24 + 1;
        guide_fill(p,x+w/2-arm,y+h/2,2*arm+1,1,ink);
        guide_fill(p,x+w/2,y+h/2-arm,1,2*arm+1,ink);
    }
    for (int bit = 1; bit <= 2; ++bit) {
        if (!(m->safe & bit)) continue;
        int dx = (w*bit+10)/20, dy = (h*bit+10)/20;
        GuideRect safe = {x+dx,y+dy,w-2*dx,h-2*dy};
        guide_outline(p,safe,bit == 1 ? 0x74e1ffd0 : 0xffbf4ad0);
    }
}
#endif
