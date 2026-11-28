#include "private.h"
#include <string.h>

/*
 * Baking: an element dmview cannot draw as it is - turned by transform: rotate(), it or one of its
 * ::before / ::after - and that nothing changes (no script moves, fades or clicks anything in it, no
 * text) is drawn once, when the page is converted: its subtree is written into an SVG file of its
 * border box's size, which the view shows as an image (dmod's dmimg_svg rasterizes it, as an inline
 * <svg>'s). A wallpaper of turned shapes and layers of gradients then costs the view one image.
 *
 * What is written of every box: its background color, every layer of its background-image (linear
 * and radial gradients, placed as CSS places them), its rounded corners, a uniform border, its
 * opacity and its rotation about its center. Not: shadows and filters (SVG of dmimg_svg has no blur),
 * images, text.
 *
 * Gradient colors interpolate as CSS does, premultiplied: a transparent stop takes the color of its
 * neighbor (SVG would fade through its black).
 */

#define MAX_PATH        512u
#define PI              3.14159265358979324

typedef struct
{
    void*       file;
    bool        failed;
    uint32_t    ids;                /* Gradients written */
    int32_t     ox, oy;             /* The baked element's border box, in the document (1/64 px) */
} baker_t;

/* ---- Math (no libm in a module) ---- */

static double sqrt_(double x)
{
    if (x <= 0.0)
        return 0.0;
    double r = (x > 1.0) ? x : 1.0;
    for (int i = 0; i < 40; i++)
        r = 0.5 * (r + x / r);
    return r;
}

static double sin_(double x)
{
    while (x > PI)
        x -= 2.0 * PI;
    while (x < -PI)
        x += 2.0 * PI;
    double term = x, sum = x;
    for (int i = 1; i < 12; i++)
    {
        term *= -x * x / (double)((2 * i) * (2 * i + 1));
        sum += term;
    }
    return sum;
}

static double cos_(double x) { return sin_(x + PI / 2.0); }

/* atan of y / x for x > 0, y >= 0 (an angle of the first quadrant) */
static double atan_q1(double y, double x)
{
    if (x <= 0.0)
        return PI / 2.0;
    bool swap = y > x;
    double t = swap ? x / y : y / x;            /* 0 ... 1 */
    /* atan(t) = 2 atan(t / (1 + sqrt(1 + t^2))): the argument below 0.42, then its series */
    double u = t / (1.0 + sqrt_(1.0 + t * t)), u2 = u * u, term = u, sum = u;
    for (int i = 1; i < 20; i++)
    {
        term *= -u2;
        sum += term / (double)(2 * i + 1);
    }
    double a = 2.0 * sum;
    return swap ? PI / 2.0 - a : a;
}

/* ---- Writing ---- */

static void puts_(baker_t* b, const char* s)
{
    size_t n = strlen(s);
    if (!b->failed && Dmod_FileWrite(s, 1, n, b->file) != n)
        b->failed = true;
}

/* A number of 1/64 px as text: px with two decimals */
static void unit(baker_t* b, int64_t v)
{
    char t[32];
    bool minus = v < 0;
    uint64_t a = (uint64_t)(minus ? -v : v);
    uint64_t hundredths = (a * 100U + U / 2) / U;
    Dmod_SnPrintf(t, sizeof(t), "%s%u.%02u", minus ? "-" : "", (unsigned)(hundredths / 100U), (unsigned)(hundredths % 100U));
    puts_(b, t);
}

static void real(baker_t* b, double v)
{
    unit(b, (int64_t)((v >= 0.0) ? v * U + 0.5 : v * U - 0.5));
}

static void color_attrs(baker_t* b, const char* name, uint32_t argb)
{
    char t[96];
    Dmod_SnPrintf(t, sizeof(t), " %s=\"#%06x\"", name, (unsigned)(argb & 0xFFFFFFu));
    puts_(b, t);
    uint32_t a = argb >> 24;
    if (a < 255u)
    {
        Dmod_SnPrintf(t, sizeof(t), " %s-opacity=\"%u.%03u\"", strcmp(name, "stop-color") == 0 ? "stop" : name,
                      (unsigned)(a / 255u), (unsigned)((a % 255u) * 1000u / 255u));
        puts_(b, t);
    }
}

/* ---- Gradients ---- */

/* The stops of g with every position (CSS: the first 0 %, the last 100 %, the missing ones evenly between) in 1/100 % */
static void stop_positions(const gradient_t* g, int32_t* pos)
{
    uint32_t n = g->count;
    for (uint32_t i = 0; i < n; i++)
        pos[i] = g->positions[i];
    if (n > 0 && pos[0] < 0)
        pos[0] = 0;
    if (n > 1 && pos[n - 1U] < 0)
        pos[n - 1U] = 10000;
    for (uint32_t i = 1; i < n; i++)
    {
        if (pos[i] >= 0)
        {
            if (pos[i] < pos[i - 1U])
                pos[i] = pos[i - 1U];
            continue;
        }
        uint32_t j = i;
        while (j < n && pos[j] < 0)
            j++;
        int32_t from = pos[i - 1U], to = (j < n) ? pos[j] : 10000;
        for (uint32_t k = i; k < j; k++)
            pos[k] = from + (int32_t)((int64_t)(to - from) * (int32_t)(k - i + 1U) / (int32_t)(j - i + 1U));
    }
}

static void stops(baker_t* b, const gradient_t* g)
{
    int32_t pos[DMVSI_MAX_STOPS];
    stop_positions(g, pos);
    for (uint32_t i = 0; i < g->count; i++)
    {
        uint32_t c = g->colors[i];
        if ((c >> 24) == 0u)
        {
            /* Transparent: the color of a neighbor that has one, without its alpha (premultiplied, as CSS) */
            if (i > 0 && (g->colors[i - 1U] >> 24) != 0u)
                c = g->colors[i - 1U] & 0xFFFFFFu;
            else if (i + 1U < g->count)
                c = g->colors[i + 1U] & 0xFFFFFFu;
        }
        char t[48];
        Dmod_SnPrintf(t, sizeof(t), "<stop offset=\"%u.%02u%%\"", (unsigned)(pos[i] / 100), (unsigned)(pos[i] % 100));
        puts_(b, t);
        color_attrs(b, "stop-color", c);
        puts_(b, "/>");
    }
}

/* The gradient's defs (gradientUnits userSpaceOnUse) for a box at (x, y) w x h px; its id is returned */
static uint32_t gradient(baker_t* b, const gradient_t* g, double x, double y, double w, double h)
{
    uint32_t id = ++b->ids;
    char t[64];
    double cx = x + w / 2.0, cy = y + h / 2.0;
    if (g->kind == CSS_LINEAR)
    {
        double a;                                       /* radians, 0 up, clockwise */
        double corner = atan_q1(h, w);                  /* the angle of "to top right" */
        switch (g->to)
        {
            case TO_TOP:                a = 0.0; break;
            case TO_RIGHT:              a = PI / 2.0; break;
            case TO_BOTTOM:             a = PI; break;
            case TO_LEFT:               a = 1.5 * PI; break;
            case TO_TOP | TO_RIGHT:     a = corner; break;
            case TO_BOTTOM | TO_RIGHT:  a = PI - corner; break;
            case TO_BOTTOM | TO_LEFT:   a = PI + corner; break;
            case TO_TOP | TO_LEFT:      a = 2.0 * PI - corner; break;
            default:                    a = (double)g->angle * PI / 180.0; break;
        }
        double dx = sin_(a), dy = -cos_(a);
        double length = ((dx < 0.0) ? -dx : dx) * w + ((dy < 0.0) ? -dy : dy) * h;
        Dmod_SnPrintf(t, sizeof(t), "<linearGradient id=\"g%u\" gradientUnits=\"userSpaceOnUse\" x1=\"", (unsigned)id);
        puts_(b, t);
        real(b, cx - dx * length / 2.0);
        puts_(b, "\" y1=\"");
        real(b, cy - dy * length / 2.0);
        puts_(b, "\" x2=\"");
        real(b, cx + dx * length / 2.0);
        puts_(b, "\" y2=\"");
        real(b, cy + dy * length / 2.0);
        puts_(b, "\">");
        stops(b, g);
        puts_(b, "</linearGradient>");
        return id;
    }

    /* Radial: its center, then its size by the extent keyword */
    double gx = (double)len_resolve(g->cx, (int32_t)(w * U)) / U, gy = (double)len_resolve(g->cy, (int32_t)(h * U)) / U;
    double near_x = (gx < w - gx) ? gx : w - gx, far_x = (gx > w - gx) ? gx : w - gx;
    double near_y = (gy < h - gy) ? gy : h - gy, far_y = (gy > h - gy) ? gy : h - gy;
    double rx, ry;
    if (g->circle)
    {
        double r;
        switch (g->extent)
        {
            case 1:  r = (near_x < near_y) ? near_x : near_y; break;
            case 2:  r = (far_x > far_y) ? far_x : far_y; break;
            case 3:  r = sqrt_(near_x * near_x + near_y * near_y); break;
            default: r = sqrt_(far_x * far_x + far_y * far_y); break;
        }
        rx = ry = r;
    }
    else
    {
        switch (g->extent)
        {
            case 1:  rx = near_x; ry = near_y; break;
            case 2:  rx = far_x; ry = far_y; break;
            case 3:  rx = near_x * 1.41421356237; ry = near_y * 1.41421356237; break;
            default: rx = far_x * 1.41421356237; ry = far_y * 1.41421356237; break;
        }
    }
    if (rx < 0.01)
        rx = 0.01;
    if (ry < 0.01)
        ry = 0.01;
    Dmod_SnPrintf(t, sizeof(t), "<radialGradient id=\"g%u\" gradientUnits=\"userSpaceOnUse\" cx=\"", (unsigned)id);
    puts_(b, t);
    real(b, x + gx);
    puts_(b, "\" cy=\"");
    real(b, y + gy);
    puts_(b, "\" r=\"");
    real(b, rx);
    puts_(b, "\" gradientTransform=\"translate(");
    real(b, x + gx);
    puts_(b, " ");
    real(b, y + gy);
    puts_(b, ") scale(1 ");
    char s[32];
    double k = ry / rx;
    Dmod_SnPrintf(s, sizeof(s), "%u.%06u", (unsigned)k, (unsigned)((k - (double)(unsigned)k) * 1000000.0));
    puts_(b, s);
    puts_(b, ") translate(");
    real(b, -(x + gx));
    puts_(b, " ");
    real(b, -(y + gy));
    puts_(b, ")\">");
    stops(b, g);
    puts_(b, "</radialGradient>");
    return id;
}

/* ---- Boxes ---- */

static void rect_attrs(baker_t* b, double x, double y, double w, double h, double rx, double ry)
{
    puts_(b, " x=\"");
    real(b, x);
    puts_(b, "\" y=\"");
    real(b, y);
    puts_(b, "\" width=\"");
    real(b, w);
    puts_(b, "\" height=\"");
    real(b, h);
    puts_(b, "\"");
    if (rx > 0.0 && ry > 0.0)
    {
        puts_(b, " rx=\"");
        real(b, rx);
        puts_(b, "\" ry=\"");
        real(b, ry);
        puts_(b, "\"");
    }
}

static void box(baker_t* b, const node_t* n, uint32_t depth)
{
    const style_t* st = n->style;
    if (depth > 64U || st == NULL || n->kind != NODE_ELEMENT || st->hidden || !n->box.laid_out)
        return;
    double x = (double)(n->box.ax - b->ox) / U, y = (double)(n->box.ay - b->oy) / U;
    double w = (double)n->box.w / U, h = (double)n->box.h / U;

    /* Corners: CSS's radii (a % of the width across, of the height down), the largest corner for all */
    double rx = 0.0, ry = 0.0;
    for (int i = 0; i < 4; i++)
    {
        double cx = (double)len_resolve(st->radius[i], n->box.w) / U, cy = (double)len_resolve(st->radius[i], n->box.h) / U;
        rx = (cx > rx) ? cx : rx;
        ry = (cy > ry) ? cy : ry;
    }
    rx = (rx > w / 2.0) ? w / 2.0 : rx;
    ry = (ry > h / 2.0) ? h / 2.0 : ry;

    puts_(b, "<g");
    if (st->rotate != 0)
    {
        char t[48];
        int32_t r = st->rotate;
        Dmod_SnPrintf(t, sizeof(t), " transform=\"rotate(%s%d.%02d ", (r < 0) ? "-" : "", (int)((r < 0 ? -r : r) / 100),
                      (int)((r < 0 ? -r : r) % 100));
        puts_(b, t);
        real(b, x + w / 2.0);
        puts_(b, " ");
        real(b, y + h / 2.0);
        puts_(b, ")\"");
    }
    if (st->opacity < 255u)
    {
        char t[32];
        Dmod_SnPrintf(t, sizeof(t), " opacity=\"%u.%03u\"", (unsigned)(st->opacity / 255u),
                      (unsigned)((st->opacity % 255u) * 1000u / 255u));
        puts_(b, t);
    }
    puts_(b, ">");

    /* The gradients' defs, then the layers: the color beneath, the last layer first */
    uint32_t ids[MAX_BG_LAYERS];
    for (uint32_t i = 0; i < st->layer_count; i++)
    {
        puts_(b, "<defs>");
        ids[i] = gradient(b, st->layers[i], x, y, w, h);
        puts_(b, "</defs>");
    }
    if ((st->background >> 24) != 0u)
    {
        puts_(b, "<rect");
        rect_attrs(b, x, y, w, h, rx, ry);
        color_attrs(b, "fill", st->background);
        puts_(b, "/>");
    }
    for (uint32_t i = st->layer_count; i > 0; i--)
    {
        char t[32];
        puts_(b, "<rect");
        rect_attrs(b, x, y, w, h, rx, ry);
        Dmod_SnPrintf(t, sizeof(t), " fill=\"url(#g%u)\"/>", (unsigned)ids[i - 1U]);
        puts_(b, t);
    }

    /* A border alike on every side: a stroke along the inside of the box */
    int32_t bw = n->box.b[0];
    if (bw > 0 && n->box.b[1] == bw && n->box.b[2] == bw && n->box.b[3] == bw && (st->border_color[0] >> 24) != 0u)
    {
        double t = (double)bw / U;
        puts_(b, "<rect fill=\"none\"");
        rect_attrs(b, x + t / 2.0, y + t / 2.0, w - t, h - t, (rx > t / 2.0) ? rx - t / 2.0 : 0.0, (ry > t / 2.0) ? ry - t / 2.0 : 0.0);
        color_attrs(b, "stroke", st->border_color[0]);
        puts_(b, " stroke-width=\"");
        real(b, t);
        puts_(b, "\"/>");
    }

    for (const node_t* k = n->first; k != NULL; k = k->next)
        box(b, k, depth + 1U);
    puts_(b, "</g>");
}

/* ---- What is baked ---- */

/* Nothing in it changes or is clicked, and it has no text: drawn once, it stays as it was */
static bool still(const node_t* n, uint32_t depth)
{
    if (depth > 64U)
        return false;
    if (n->kind == NODE_TEXT)
    {
        for (size_t i = 0; n->text != NULL && i < n->length; i++)
        {
            char ch = n->text[i];
            if (ch != ' ' && ch != '\n' && ch != '\t' && ch != '\r')
                return false;
        }
        return true;
    }
    if (n->kind != NODE_ELEMENT || n->dynamic != NULL || node_is(n, "img") || node_is(n, "svg"))
        return false;
    for (const node_t* k = n->first; k != NULL; k = k->next)
    {
        if (!still(k, depth + 1U))
            return false;
    }
    return true;
}

static bool turned(const node_t* n, uint32_t depth)
{
    if (depth > 64U || n->kind != NODE_ELEMENT || n->style == NULL)
        return false;
    if (n->style->rotate % 36000 != 0)
        return true;
    for (const node_t* k = n->first; k != NULL; k = k->next)
    {
        if (turned(k, depth + 1U))
            return true;
    }
    return false;
}

/* Every pixel of the baked image of n is opaque: its own box is square, upright, fully visible and has an opaque layer */
bool bake_opaque(const node_t* n)
{
    const style_t* st = n->style;
    if (st->opacity < 255u || st->rotate % 36000 != 0 || bake_margin(n) != 0)
        return false;
    for (int i = 0; i < 4; i++)
    {
        if (len_resolve(st->radius[i], n->box.w) != 0)
            return false;
    }
    if ((st->background >> 24) == 0xFFu)
        return true;
    for (uint32_t i = 0; i < st->layer_count; i++)
    {
        const gradient_t* g = st->layers[i];
        bool all = g->count > 0;
        for (uint32_t k = 0; k < g->count; k++)
            all = all && (g->colors[k] >> 24) == 0xFFu;
        if (all)
            return true;
    }
    return false;
}

bool bake_wanted(const node_t* n)
{
    return n != NULL && n->kind == NODE_ELEMENT && n->style != NULL && n->box.laid_out && n->box.w > 0 && n->box.h > 0 &&
           turned(n, 0) && still(n, 0);
}

/* Around a box that does not clip what it holds, room for its turned corners: half its diagonal beyond its sides (1/64 px) */
int32_t bake_margin(const node_t* n)
{
    const style_t* st = n->style;
    if (st->overflow_x != OVERFLOW_VISIBLE || st->overflow_y != OVERFLOW_VISIBLE)
        return 0;
    double w = (double)n->box.w, h = (double)n->box.h;
    double half = sqrt_(w * w + h * h) / 2.0;
    double m = half - ((w < h) ? w : h) / 2.0;
    return (int32_t)m + U;
}

char* bake_export(conv_t* c, const node_t* n, int32_t margin)
{
    char path[MAX_PATH], number_text[64];
    const char* dir = Dmod_GetEnv("TMPDIR");
    if (dir == NULL || *dir == '\0')
        dir = "/tmp";
    const char* page = strrchr(c->path, '/');
    page = (page != NULL) ? page + 1 : c->path;
    const char* dot = strrchr(page, '.');
    int stem = (int)((dot != NULL && dot != page) ? (size_t)(dot - page) : strlen(page));
    Dmod_SnPrintf(path, sizeof(path), "%s/%.*s-baked%u.svg", dir, stem, page, (unsigned)n->index);

    baker_t b;
    memset(&b, 0, sizeof(b));
    b.ox = n->box.ax - margin;
    b.oy = n->box.ay - margin;
    if ((b.file = Dmod_FileOpen(path, "wb")) == NULL)
    {
        DMOD_LOG_ERROR("dmvs_html: cannot write %s\n", path);
        return NULL;
    }
    int32_t w = (n->box.w + 2 * margin + U - 1) / U, h = (n->box.h + 2 * margin + U - 1) / U;
    puts_(&b, "<svg xmlns=\"http://www.w3.org/2000/svg\"");
    Dmod_SnPrintf(number_text, sizeof(number_text), " width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\">", (int)w, (int)h, (int)w,
                  (int)h);
    puts_(&b, number_text);
    box(&b, n, 0);
    puts_(&b, "</svg>\n");
    Dmod_FileClose(b.file);
    if (b.failed)
    {
        DMOD_LOG_ERROR("dmvs_html: cannot write %s\n", path);
        return NULL;
    }
    return arena_strndup(&c->arena, path, strlen(path));
}
