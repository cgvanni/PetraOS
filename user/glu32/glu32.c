/* glu32.c -- Independently written OpenGL Utility Library polygon tessellator (glu32.dll)
 * for PetraOS (supports both x64 and WoW64 x86).
 *
 * Implements gluNewTess / gluDeleteTess / gluTessBeginPolygon / gluTessEndPolygon /
 * gluTessBeginContour / gluTessEndContour / gluTessVertex / gluTessCallback /
 * gluTessProperty / gluGetTessProperty / gluTessNormal with support for:
 *   - All 5 GLU winding rules (ODD, NONZERO, POSITIVE, NEGATIVE, ABS_GEQ_TWO)
 *   - Concave polygons, multiple contours, arbitrary nested holes & islands
 *   - Self-intersecting & overlapping contours with GLU_TESS_COMBINE(_DATA)
 *   - Boundary-only output (GLU_TESS_BOUNDARY_ONLY) and pure GL_TRIANGLES output
 *   - Zero CRT dependencies (/nodefaultlib, imports only kernel32.dll)
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <stddef.h>

#pragma warning(disable : 4100)

int _fltused = 1;

#pragma function(memset, memcpy)

void *__cdecl memset(void *dst, int val, size_t n)
{
    __stosb((unsigned char *)dst, (unsigned char)val, n);
    return dst;
}

void *__cdecl memcpy(void *dst, const void *src, size_t n)
{
    __movsb((unsigned char *)dst, (const unsigned char *)src, n);
    return dst;
}

/* ----------------------------------------------------------- GLU constants */

typedef uint32_t GLenum;
typedef uint8_t GLboolean;
typedef double GLdouble;
typedef float GLfloat;

#define GL_LINE_LOOP 0x0002u
#define GL_TRIANGLES 0x0004u

#define GLU_TESS_BEGIN          100100u
#define GLU_TESS_VERTEX         100101u
#define GLU_TESS_END            100102u
#define GLU_TESS_ERROR          100103u
#define GLU_TESS_EDGE_FLAG      100104u
#define GLU_TESS_COMBINE        100105u
#define GLU_TESS_BEGIN_DATA     100106u
#define GLU_TESS_VERTEX_DATA    100107u
#define GLU_TESS_END_DATA       100108u
#define GLU_TESS_ERROR_DATA     100109u
#define GLU_TESS_EDGE_FLAG_DATA 100110u
#define GLU_TESS_COMBINE_DATA   100111u

#define GLU_TESS_WINDING_ODD         100130u
#define GLU_TESS_WINDING_NONZERO     100131u
#define GLU_TESS_WINDING_POSITIVE    100132u
#define GLU_TESS_WINDING_NEGATIVE    100133u
#define GLU_TESS_WINDING_ABS_GEQ_TWO 100134u

#define GLU_TESS_WINDING_RULE  100140u
#define GLU_TESS_BOUNDARY_ONLY 100141u
#define GLU_TESS_TOLERANCE     100142u

#define GLU_TESS_NEED_COMBINE_CALLBACK 100156u
#define GLU_OUT_OF_MEMORY              100902u

typedef void(WINAPI *PFN_Begin)(GLenum);
typedef void(WINAPI *PFN_BeginData)(GLenum, void *);
typedef void(WINAPI *PFN_Vertex)(void *);
typedef void(WINAPI *PFN_VertexData)(void *, void *);
typedef void(WINAPI *PFN_End)(void);
typedef void(WINAPI *PFN_EndData)(void *);
typedef void(WINAPI *PFN_Error)(GLenum);
typedef void(WINAPI *PFN_ErrorData)(GLenum, void *);
typedef void(WINAPI *PFN_EdgeFlag)(GLboolean);
typedef void(WINAPI *PFN_EdgeFlagData)(GLboolean, void *);
typedef void(WINAPI *PFN_Combine)(GLdouble[3], void *[4], GLfloat[4], void **);
typedef void(WINAPI *PFN_CombineData)(GLdouble[3], void *[4], GLfloat[4], void **, void *);

/* ----------------------------------------------------------- heap helpers */

static void *t_alloc(size_t sz)
{
    if (!sz) {
        sz = 1;
    }

    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sz);
}

static void *t_realloc(void *p, size_t sz)
{
    if (!sz) {
        sz = 1;
    }

    if (!p) {
        return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sz);
    }

    return HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, p, sz);
}

static void t_free(void *p)
{
    if (p) {
        HeapFree(GetProcessHeap(), 0, p);
    }
}

static double dabs(double x) { return x < 0.0 ? -x : x; }

/* ----------------------------------------------------------- data structures */

typedef struct TessVert {
    double c[3];
    double x, y;
    void *data;
} TessVert;

typedef struct TessLoop {
    TessVert *v;
    int n;
    int cap;
    double area2;
    int role;    /* 0 = skip, 1 = outer, 2 = hole */
    int parent;  /* outer index for holes */
    int is_hole; /* helper */
} TessLoop;

typedef struct GLUtesselator {
    PFN_Begin cb_begin;
    PFN_BeginData cb_begin_data;
    PFN_Vertex cb_vertex;
    PFN_VertexData cb_vertex_data;
    PFN_End cb_end;
    PFN_EndData cb_end_data;
    PFN_Error cb_error;
    PFN_ErrorData cb_error_data;
    PFN_EdgeFlag cb_edge_flag;
    PFN_EdgeFlagData cb_edge_flag_data;
    PFN_Combine cb_combine;
    PFN_CombineData cb_combine_data;

    GLenum winding_rule;
    int boundary_only;
    double tolerance;
    double normal[3];

    void *poly_data;
    int in_poly;
    int in_contour;

    TessLoop *loops;
    int nloops;
    int caploops;
} GLUtesselator;

/* ----------------------------------------------------------- callback helpers */

static void emit_error(GLUtesselator *t, GLenum err)
{
    if (t->cb_error_data) {
        t->cb_error_data(err, t->poly_data);
    } else if (t->cb_error) {
        t->cb_error(err);
    }
}

static void emit_begin(GLUtesselator *t, GLenum mode)
{
    if (t->cb_begin_data) {
        t->cb_begin_data(mode, t->poly_data);
    } else if (t->cb_begin) {
        t->cb_begin(mode);
    }
}

static void emit_edge_flag(GLUtesselator *t, GLboolean flag)
{
    if (t->cb_edge_flag_data) {
        t->cb_edge_flag_data(flag, t->poly_data);
    } else if (t->cb_edge_flag) {
        t->cb_edge_flag(flag);
    }
}

static void emit_vertex(GLUtesselator *t, void *data)
{
    if (t->cb_vertex_data) {
        t->cb_vertex_data(data, t->poly_data);
    } else if (t->cb_vertex) {
        t->cb_vertex(data);
    }
}

static void emit_end(GLUtesselator *t)
{
    if (t->cb_end_data) {
        t->cb_end_data(t->poly_data);
    } else if (t->cb_end) {
        t->cb_end();
    }
}

static void *call_combine(GLUtesselator *t, double coords[3], void *d0, void *d1, void *d2,
                          void *d3, float w0, float w1, float w2, float w3)
{
    void *in_data[4] = {d0, d1, d2, d3};
    GLfloat w[4] = {w0, w1, w2, w3};
    void *out_data = d0;

    if (t->cb_combine_data) {
        out_data = NULL;
        t->cb_combine_data(coords, in_data, w, &out_data, t->poly_data);
    } else if (t->cb_combine) {
        out_data = NULL;
        t->cb_combine(coords, in_data, w, &out_data);
    }

    return out_data;
}

static void loop_free(TessLoop *l)
{
    t_free(l->v);
    l->v = NULL;
    l->n = 0;
    l->cap = 0;
}

static int loop_push(TessLoop *l, const TessVert *v)
{
    if (l->n >= l->cap) {
        int ncap = l->cap ? l->cap * 2 : 16;

        TessVert *nv = (TessVert *)t_realloc(l->v, (size_t)ncap * sizeof(TessVert));
        if (!nv) {
            return 0;
        }

        l->v = nv;
        l->cap = ncap;
    }

    l->v[l->n++] = *v;
    return 1;
}

/* Append `l` to an array of loops. On failure the caller still owns `l`. */
static int loops_push(TessLoop **arr, int *n, int *cap, const TessLoop *l)
{
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 16;

        TessLoop *na = (TessLoop *)t_realloc(*arr, (size_t)nc * sizeof(TessLoop));
        if (!na) {
            return 0;
        }

        *arr = na;
        *cap = nc;
    }

    (*arr)[(*n)++] = *l;
    return 1;
}

static void tess_clear_loops(GLUtesselator *t)
{
    for (int i = 0; i < t->nloops; i++) {
        loop_free(&t->loops[i]);
    }
    t_free(t->loops);
    t->loops = NULL;
    t->nloops = 0;
    t->caploops = 0;
}

/* ----------------------------------------------------------- 2D geometry */

#define T_EPS 1e-9

static double cross2(double ax, double ay, double bx, double by, double cx, double cy)
{
    return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}

static int pt_same(double ax, double ay, double bx, double by)
{
    return dabs(ax - bx) <= T_EPS && dabs(ay - by) <= T_EPS;
}

static double loop_signed_area2(const TessVert *v, int n)
{
    double a = 0.0;
    for (int i = 0; i < n; i++) {
        int j = (i + 1 == n) ? 0 : i + 1;
        a += v[i].x * v[j].y - v[j].x * v[i].y;
    }
    return a;
}

static void loop_reverse(TessVert *v, int n)
{
    for (int i = 0, j = n - 1; i < j; i++, j--) {
        TessVert tmp = v[i];
        v[i] = v[j];
        v[j] = tmp;
    }
}

static int pt_on_segment(double px, double py, double ax, double ay, double bx, double by)
{
    double dx = bx - ax, dy = by - ay;

    double len2 = dx * dx + dy * dy;
    if (len2 <= T_EPS * T_EPS) {
        return pt_same(px, py, ax, ay);
    }

    double cr = (px - ax) * dy - (py - ay) * dx;
    if (cr * cr > T_EPS * T_EPS * len2 * 16.0) {
        return 0;
    }

    double dot = (px - ax) * dx + (py - ay) * dy;
    return dot >= -T_EPS * len2 && dot <= len2 * (1.0 + T_EPS);
}

/* Dan Sunday winding number of point (px, py) with respect to closed polygon v[0..n-1].
 * Returns +1 for CCW enclosure, -1 for CW enclosure, 0 if outside.
 * Sets *on_boundary = 1 if point lies on an edge. */
static int winding_number_loop(double px, double py, const TessVert *v, int n, int *on_boundary)
{
    int wn = 0;
    for (int i = 0; i < n; i++) {
        int j = (i + 1 == n) ? 0 : i + 1;
        double ax = v[i].x, ay = v[i].y;

        double bx = v[j].x, by = v[j].y;
        if (on_boundary && pt_on_segment(px, py, ax, ay, bx, by)) {
            *on_boundary = 1;
            return 0;
        }

        if (ay <= py) {
            if (by > py && cross2(ax, ay, bx, by, px, py) > 0.0) {
                wn++;
            }
        } else {
            if (by <= py && cross2(ax, ay, bx, by, px, py) < 0.0) {
                wn--;
            }
        }
    }
    return wn;
}

static int winding_is_inside(int w, GLenum rule)
{
    switch (rule) {
    case GLU_TESS_WINDING_ODD: return (w & 1) != 0;
    case GLU_TESS_WINDING_NONZERO: return w != 0;
    case GLU_TESS_WINDING_POSITIVE: return w > 0;
    case GLU_TESS_WINDING_NEGATIVE: return w < 0;
    case GLU_TESS_WINDING_ABS_GEQ_TWO: return w >= 2 || w <= -2;
    default: return (w & 1) != 0;
    }
}

/* Winding number of contour `src` with respect to contour `dst`, choosing a test
 * point on `src` that does not lie on `dst`'s boundary. */
static int contour_winding_in(const TessLoop *src, const TessLoop *dst)
{
    for (int i = 0; i < src->n; i++) {
        int on_b = 0;
        int wn = winding_number_loop(src->v[i].x, src->v[i].y, dst->v, dst->n, &on_b);

        if (!on_b) {
            return wn;
        }
    }
    for (int i = 0; i < src->n; i++) {
        int j = (i + 1 == src->n) ? 0 : i + 1;
        double mx = 0.5 * (src->v[i].x + src->v[j].x);
        double my = 0.5 * (src->v[i].y + src->v[j].y);
        int on_b = 0;
        int wn = winding_number_loop(mx, my, dst->v, dst->n, &on_b);

        if (!on_b) {
            return wn;
        }
    }
    return 0;
}

/* Point-in-CCW-triangle (inclusive of boundary, ignoring vertices coincident with corners). */
static int pt_in_tri_ccw(double px, double py, double ax, double ay, double bx, double by,
                         double cx, double cy)
{
    /* Most points are nowhere near the triangle: reject them by its bounding box. */
    if (px < ax - T_EPS && px < bx - T_EPS && px < cx - T_EPS) {
        return 0;
    }

    if (px > ax + T_EPS && px > bx + T_EPS && px > cx + T_EPS) {
        return 0;
    }

    if (py < ay - T_EPS && py < by - T_EPS && py < cy - T_EPS) {
        return 0;
    }

    if (py > ay + T_EPS && py > by + T_EPS && py > cy + T_EPS) {
        return 0;
    }

    if (pt_same(px, py, ax, ay) || pt_same(px, py, bx, by) || pt_same(px, py, cx, cy)) {
        return 0;
    }

    double c1 = cross2(ax, ay, bx, by, px, py);
    double c2 = cross2(bx, by, cx, cy, px, py);
    double c3 = cross2(cx, cy, ax, ay, px, py);
    return c1 >= -T_EPS && c2 >= -T_EPS && c3 >= -T_EPS;
}

/* Check if vertex i of CCW polygon is strictly reflex (interior angle > 180 deg). */
static int is_reflex_ccw(const TessVert *v, int n, int i)
{
    int p = (i == 0) ? n - 1 : i - 1;
    int q = (i + 1 == n) ? 0 : i + 1;
    return cross2(v[p].x, v[p].y, v[i].x, v[i].y, v[q].x, v[q].y) < -T_EPS;
}

/* Find a point guaranteed to lie strictly inside a simple CCW polygon (centroid of first valid
 * ear). */
static int find_interior_point(const TessVert *v, int n, double *ox, double *oy)
{
    if (n < 3) {
        return 0;
    }

    for (int i = 0; i < n; i++) {
        int p = (i == 0) ? n - 1 : i - 1;
        int q = (i + 1 == n) ? 0 : i + 1;

        double cr = cross2(v[p].x, v[p].y, v[i].x, v[i].y, v[q].x, v[q].y);
        if (cr <= T_EPS) {
            continue;
        }

        int blocked = 0;
        for (int k = 0; k < n; k++) {
            if (k == p || k == i || k == q) {
                continue;
            }

            if (pt_in_tri_ccw(v[k].x, v[k].y, v[p].x, v[p].y, v[i].x, v[i].y, v[q].x, v[q].y)) {
                blocked = 1;
                break;
            }
        }

        if (!blocked) {
            *ox = (v[p].x + v[i].x + v[q].x) / 3.0;
            *oy = (v[p].y + v[i].y + v[q].y) / 3.0;
            return 1;
        }
    }
    /* Fallback: average of vertices */
    double sx = 0.0, sy = 0.0;
    for (int i = 0; i < n; i++) {
        sx += v[i].x;
        sy += v[i].y;
    }
    *ox = sx / (double)n;
    *oy = sy / (double)n;
    return 1;
}

/* ----------------------------------------------------------- Eberly hole bridging */

/* Splice a CW hole `hole` into a CCW outer loop `outer` via a mutually visible bridge. */
static int merge_hole_into_outer(TessLoop *outer, const TessLoop *hole)
{
    if (outer->n < 3 || hole->n < 3) {
        return 1;
    }

    /* 1. Find rightmost vertex M of the hole (max x, tie-break max y). */
    int mi = 0;
    for (int i = 1; i < hole->n; i++) {
        if (hole->v[i].x > hole->v[mi].x ||
            (hole->v[i].x == hole->v[mi].x && hole->v[i].y > hole->v[mi].y)) {
            mi = i;
        }
    }
    double mx = hole->v[mi].x;
    double my = hole->v[mi].y;

    /* 2. Cast horizontal ray +x from M to find closest intersection I on outer. */
    int best_edge = -1;
    int best_vert = -1;
    double best_ix = 1e300;
    int hit_is_vert = 0;

    int on = outer->n;
    const TessVert *ov = outer->v;

    for (int i = 0; i < on; i++) {
        int j = (i + 1 == on) ? 0 : i + 1;
        double ax = ov[i].x, ay = ov[i].y;
        double bx = ov[j].x, by = ov[j].y;

        /* For a CCW outer polygon, interior is to the left of A->B, so an
         * eastward ray exits across edges going upward (ay <= my <= by, by > ay).
         * Also consider horizontal edges at y == my that start at x >= mx. */
        if (dabs(ay - my) <= T_EPS && ax >= mx - T_EPS) {
            if (ax < best_ix - T_EPS) {
                best_ix = ax;
                best_vert = i;
                best_edge = i;
                hit_is_vert = 1;
            }
        }

        if ((ay <= my && by > my) || (ay < my && by >= my)) {
            double dy = by - ay;
            if (dabs(dy) <= T_EPS) {
                continue;
            }

            double t = (my - ay) / dy;

            double ix = ax + t * (bx - ax);
            if (ix < mx - T_EPS) {
                continue;
            }

            if (ix < best_ix - T_EPS) {
                best_ix = ix;
                best_edge = i;
                hit_is_vert = 0;

                if (dabs(t) <= T_EPS) {
                    best_vert = i;
                    hit_is_vert = 1;
                } else if (dabs(t - 1.0) <= T_EPS) {
                    best_vert = j;
                    hit_is_vert = 1;
                }
            }
        }
    }

    int target_vi = -1;

    if (best_edge >= 0) {
        if (hit_is_vert) {
            target_vi = best_vert;
        } else {
            int i0 = best_edge;
            int i1 = (best_edge + 1 == on) ? 0 : best_edge + 1;
            int p_idx = (ov[i0].x >= ov[i1].x) ? i0 : i1;
            double px = ov[p_idx].x, py = ov[p_idx].y;

            /* Build CCW triangle (M, I, P) or (M, P, I) to test reflex vertices inside. */
            double cr_mip = cross2(mx, my, best_ix, my, px, py);
            int best_r = -1;
            double best_tan = 1e300;
            double best_d2 = 1e300;

            if (dabs(cr_mip) > T_EPS) {
                double t0x = mx, t0y = my;
                double t1x = cr_mip > 0.0 ? best_ix : px;
                double t1y = cr_mip > 0.0 ? my : py;
                double t2x = cr_mip > 0.0 ? px : best_ix;
                double t2y = cr_mip > 0.0 ? py : my;

                for (int r = 0; r < on; r++) {
                    if (r == p_idx) {
                        continue;
                    }

                    if (!is_reflex_ccw(ov, on, r)) {
                        continue;
                    }

                    double rx = ov[r].x, ry = ov[r].y;
                    if (pt_same(rx, ry, mx, my) || pt_same(rx, ry, px, py)) {
                        continue;
                    }

                    if (!pt_in_tri_ccw(rx, ry, t0x, t0y, t1x, t1y, t2x, t2y)) {
                        continue;
                    }

                    double dx = rx - mx, dy = dabs(ry - my);
                    double tan_a = (dx > T_EPS) ? (dy / dx) : 1e200;

                    double d2 = dx * dx + dy * dy;
                    if (tan_a < best_tan - 1e-12 ||
                        (dabs(tan_a - best_tan) <= 1e-12 && d2 < best_d2)) {
                        best_tan = tan_a;
                        best_d2 = d2;
                        best_r = r;
                    }
                }
            }

            target_vi = (best_r >= 0) ? best_r : p_idx;
        }
    } else {
        /* Fallback: pick closest outer vertex to M. */
        double best_d2 = 1e300;
        for (int i = 0; i < on; i++) {
            double dx = ov[i].x - mx, dy = ov[i].y - my;

            double d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                target_vi = i;
            }
        }
    }

    if (target_vi < 0) {
        return 1;
    }

    /* 3. Splice: outer[0..target_vi], hole[mi..mi+hn-1], hole[mi], outer[target_vi..on-1]. */
    int new_n = on + hole->n + 2;

    TessVert *nv = (TessVert *)t_alloc((size_t)new_n * sizeof(TessVert));
    if (!nv) {
        return 0;
    }

    int k = 0;
    for (int i = 0; i <= target_vi; i++) {
        nv[k++] = ov[i];
    }
    for (int i = 0; i < hole->n; i++) {
        nv[k++] = hole->v[(mi + i) % hole->n];
    }
    nv[k++] = hole->v[mi];
    for (int i = target_vi; i < on; i++) {
        nv[k++] = ov[i];
    }

    t_free(outer->v);
    outer->v = nv;
    outer->n = new_n;
    outer->cap = new_n;
    return 1;
}

/* ----------------------------------------------------------- ear clipping */

static void ear_clip_ccw(GLUtesselator *t, const TessVert *v, int n, int *started)
{
    if (n < 3) {
        return;
    }

    int *prev = (int *)t_alloc((size_t)n * sizeof(int));

    int *next = (int *)t_alloc((size_t)n * sizeof(int));
    if (!prev || !next) {
        t_free(prev);
        t_free(next);
        emit_error(t, GLU_OUT_OF_MEMORY);
        return;
    }

    for (int i = 0; i < n; i++) {
        prev[i] = (i == 0) ? n - 1 : i - 1;
        next[i] = (i + 1 == n) ? 0 : i + 1;
    }

    int rem = n;
    int cur = 0;
    int guard = n * 4 + 16;

    while (rem > 2 && guard-- > 0) {
        int clipped = 0;

        /* Pass 1: find a strictly convex ear with no other vertex inside. */
        int idx = cur;
        for (int step = 0; step < rem; step++, idx = next[idx]) {
            int p = prev[idx], q = next[idx];

            double cr = cross2(v[p].x, v[p].y, v[idx].x, v[idx].y, v[q].x, v[q].y);
            if (cr <= T_EPS) {
                continue;
            }

            int blocked = 0;
            for (int k = next[q]; k != p; k = next[k]) {
                if (pt_in_tri_ccw(v[k].x, v[k].y, v[p].x, v[p].y, v[idx].x, v[idx].y, v[q].x,
                                  v[q].y)) {
                    blocked = 1;
                    break;
                }
            }

            if (!blocked) {
                if (!*started) {
                    emit_begin(t, GL_TRIANGLES);
                    *started = 1;
                }

                if (t->cb_edge_flag || t->cb_edge_flag_data) {
                    emit_edge_flag(t, 1);
                }

                emit_vertex(t, v[p].data);

                if (t->cb_edge_flag || t->cb_edge_flag_data) {
                    emit_edge_flag(t, 1);
                }

                emit_vertex(t, v[idx].data);

                if (t->cb_edge_flag || t->cb_edge_flag_data) {
                    emit_edge_flag(t, 1);
                }

                emit_vertex(t, v[q].data);

                next[p] = q;
                prev[q] = p;
                cur = q;
                rem--;
                clipped = 1;
                break;
            }
        }

        if (clipped) {
            continue;
        }

        /* Pass 2: remove any collinear or zero-length vertex without emitting degenerate triangle.
         */
        idx = cur;
        for (int step = 0; step < rem; step++, idx = next[idx]) {
            int p = prev[idx], q = next[idx];

            double cr = cross2(v[p].x, v[p].y, v[idx].x, v[idx].y, v[q].x, v[q].y);
            if (dabs(cr) <= T_EPS) {
                next[p] = q;
                prev[q] = p;
                cur = q;
                rem--;
                clipped = 1;
                break;
            }
        }

        if (clipped) {
            continue;
        }

        /* Pass 3: fallback for numerically degenerate self-touching geometry:
         * clip the positive-area corner with minimum penetration (or largest area). */
        int best = -1;
        double best_cr = -1e300;
        idx = cur;
        for (int step = 0; step < rem; step++, idx = next[idx]) {
            int p = prev[idx], q = next[idx];

            double cr = cross2(v[p].x, v[p].y, v[idx].x, v[idx].y, v[q].x, v[q].y);
            if (cr > best_cr) {
                best_cr = cr;
                best = idx;
            }
        }

        if (best < 0) {
            break;
        }

        {
            int p = prev[best], q = next[best];

            if (best_cr > T_EPS) {
                if (!*started) {
                    emit_begin(t, GL_TRIANGLES);
                    *started = 1;
                }

                if (t->cb_edge_flag || t->cb_edge_flag_data) {
                    emit_edge_flag(t, 1);
                }

                emit_vertex(t, v[p].data);

                if (t->cb_edge_flag || t->cb_edge_flag_data) {
                    emit_edge_flag(t, 1);
                }

                emit_vertex(t, v[best].data);

                if (t->cb_edge_flag || t->cb_edge_flag_data) {
                    emit_edge_flag(t, 1);
                }

                emit_vertex(t, v[q].data);
            }

            next[p] = q;
            prev[q] = p;
            cur = q;
            rem--;
        }
    }

    t_free(prev);
    t_free(next);
}

/* ----------------------------------------------------------- intersection & PSLG */

typedef struct Seg {
    TessVert a, b;
} Seg;

/* Proper intersection test for two segments (excluding shared endpoints). */
static int seg_proper_intersect(const Seg *s1, const Seg *s2, double *t_out, double *u_out)
{
    double x1 = s1->a.x, y1 = s1->a.y, x2 = s1->b.x, y2 = s1->b.y;
    double x3 = s2->a.x, y3 = s2->a.y, x4 = s2->b.x, y4 = s2->b.y;

    /* Fast bbox reject */
    double min1x = x1 < x2 ? x1 : x2, max1x = x1 > x2 ? x1 : x2;

    double min2x = x3 < x4 ? x3 : x4, max2x = x3 > x4 ? x3 : x4;
    if (max1x < min2x - T_EPS || max2x < min1x - T_EPS) {
        return 0;
    }

    double min1y = y1 < y2 ? y1 : y2, max1y = y1 > y2 ? y1 : y2;

    double min2y = y3 < y4 ? y3 : y4, max2y = y3 > y4 ? y3 : y4;
    if (max1y < min2y - T_EPS || max2y < min1y - T_EPS) {
        return 0;
    }

    /* Skip if segments share an endpoint */
    if (pt_same(x1, y1, x3, y3) || pt_same(x1, y1, x4, y4) || pt_same(x2, y2, x3, y3) ||
        pt_same(x2, y2, x4, y4)) {
        return 0;
    }

    double dx1 = x2 - x1, dy1 = y2 - y1;
    double dx2 = x4 - x3, dy2 = y4 - y3;

    double denom = dx1 * dy2 - dy1 * dx2;
    if (dabs(denom) <= 1e-12) {
        return 0;
    }

    double rx = x3 - x1, ry = y3 - y1;
    double t = (rx * dy2 - ry * dx2) / denom;

    double u = (rx * dy1 - ry * dx1) / denom;
    if (t > 1e-7 && t < 1.0 - 1e-7 && u > 1e-7 && u < 1.0 - 1e-7) {
        *t_out = t;
        *u_out = u;
        return 1;
    }

    return 0;
}

typedef struct SplitPt {
    double t;
    TessVert v;
} SplitPt;

typedef struct SplitList {
    SplitPt *pts;
    int n;
    int cap;
} SplitList;

static int split_push(SplitList *sl, double t, const TessVert *v)
{
    for (int i = 0; i < sl->n; i++) {
        if (dabs(sl->pts[i].t - t) <= 1e-7) {
            return 1;
        }
    }

    if (sl->n >= sl->cap) {
        int nc = sl->cap ? sl->cap * 2 : 4;

        SplitPt *np = (SplitPt *)t_realloc(sl->pts, (size_t)nc * sizeof(SplitPt));
        if (!np) {
            return 0;
        }

        sl->pts = np;
        sl->cap = nc;
    }

    sl->pts[sl->n].t = t;
    sl->pts[sl->n].v = *v;
    sl->n++;
    return 1;
}

static int angle_less(double ax, double ay, double bx, double by)
{
    int ha = (ay > 0.0 || (ay == 0.0 && ax >= 0.0)) ? 0 : 1;

    int hb = (by > 0.0 || (by == 0.0 && bx >= 0.0)) ? 0 : 1;
    if (ha != hb) {
        return ha < hb;
    }

    return (ax * by - ay * bx) > 0.0;
}

static void splits_free(SplitList *splits, int n)
{
    if (!splits) {
        return;
    }

    for (int i = 0; i < n; i++) {
        t_free(splits[i].pts);
    }
    t_free(splits);
}

/* Index of the vertex at v's position in the list, which it joins if it is new. -1 = OOM. */
static int vert_intern(TessVert **verts, int *n, int *cap, const TessVert *v)
{
    for (int k = 0; k < *n; k++) {
        if (pt_same((*verts)[k].x, (*verts)[k].y, v->x, v->y)) {
            return k;
        }
    }

    if (*n >= *cap) {
        TessVert *nv = (TessVert *)t_realloc(*verts, (size_t)*cap * 2 * sizeof(TessVert));
        if (!nv) {
            return -1;
        }

        *verts = nv;
        *cap *= 2;
    }

    (*verts)[*n] = *v;
    return (*n)++;
}

typedef struct HalfEdge {
    int u, v;
    int twin;
    int next;
    int visited;
} HalfEdge;

/* Check whether any non-adjacent segments intersect. If so, split them via COMBINE,
 * trace planar faces, filter against original contours with winding_rule, and
 * produce clean non-intersecting outer/hole loops in `out_loops`.
 * Returns: 0 = no intersections (caller uses fast path), 1 = resolved into out_loops, -1 = OOM. */
static int resolve_intersections(GLUtesselator *t, const TessLoop *orig, int norig,
                                 TessLoop **out_loops, int *nout)
{
    int total_e = 0;
    for (int i = 0; i < norig; i++) {
        total_e += orig[i].n;
    }

    if (total_e < 4 || total_e > 2048) {
        return 0;
    }

    Seg *segs = (Seg *)t_alloc((size_t)total_e * sizeof(Seg));
    if (!segs) {
        return -1;
    }

    int si = 0;
    for (int i = 0; i < norig; i++) {
        for (int j = 0; j < orig[i].n; j++) {
            int j2 = (j + 1 == orig[i].n) ? 0 : j + 1;
            segs[si].a = orig[i].v[j];
            segs[si].b = orig[i].v[j2];
            si++;
        }
    }

    int any_x = 0;

    SplitList *splits = (SplitList *)t_alloc((size_t)total_e * sizeof(SplitList));
    if (!splits) {
        t_free(segs);
        return -1;
    }

    for (int i = 0; i < total_e; i++) {
        for (int j = i + 1; j < total_e; j++) {
            double ti = 0.0, tj = 0.0;
            if (seg_proper_intersect(&segs[i], &segs[j], &ti, &tj)) {
                any_x = 1;
                TessVert iv;
                iv.x = segs[i].a.x + ti * (segs[i].b.x - segs[i].a.x);
                iv.y = segs[i].a.y + ti * (segs[i].b.y - segs[i].a.y);
                iv.c[0] = segs[i].a.c[0] + ti * (segs[i].b.c[0] - segs[i].a.c[0]);
                iv.c[1] = segs[i].a.c[1] + ti * (segs[i].b.c[1] - segs[i].a.c[1]);
                iv.c[2] = segs[i].a.c[2] + ti * (segs[i].b.c[2] - segs[i].a.c[2]);
                iv.data = call_combine(t, iv.c, segs[i].a.data, segs[i].b.data, segs[j].a.data,
                                       segs[j].b.data, (float)((1.0 - ti) * 0.5), (float)(ti * 0.5),
                                       (float)((1.0 - tj) * 0.5), (float)(tj * 0.5));

                if (!split_push(&splits[i], ti, &iv) || !split_push(&splits[j], tj, &iv)) {
                    splits_free(splits, total_e);
                    t_free(segs);
                    return -1;
                }
            }
        }
    }

    if (!any_x) {
        t_free(splits);
        t_free(segs);
        return 0;
    }

    /* Build unique vertex list + elementary undirected segments. */
    int vcap = total_e * 2 + 16;
    TessVert *verts = (TessVert *)t_alloc((size_t)vcap * sizeof(TessVert));
    int nverts = 0;

    int ecap = total_e * 4 + 16;
    HalfEdge *he = (HalfEdge *)t_alloc((size_t)ecap * sizeof(HalfEdge));
    int nhe = 0;

    if (!verts || !he) {
        splits_free(splits, total_e);
        t_free(segs);
        t_free(verts);
        t_free(he);
        return -1;
    }

    for (int i = 0; i < total_e; i++) {
        /* Sort split points along segment i by t */
        SplitList *sl = &splits[i];
        for (int a = 1; a < sl->n; a++) {
            SplitPt key = sl->pts[a];
            int b = a - 1;
            while (b >= 0 && sl->pts[b].t > key.t) {
                sl->pts[b + 1] = sl->pts[b];
                b--;
            }
            sl->pts[b + 1] = key;
        }

        int nsub = sl->n + 1;
        for (int s = 0; s < nsub; s++) {
            TessVert va = (s == 0) ? segs[i].a : sl->pts[s - 1].v;

            TessVert vb = (s == sl->n) ? segs[i].b : sl->pts[s].v;
            if (pt_same(va.x, va.y, vb.x, vb.y)) {
                continue;
            }

            /* Intern va, vb */
            int ui = vert_intern(&verts, &nverts, &vcap, &va);

            int vi = ui < 0 ? -1 : vert_intern(&verts, &nverts, &vcap, &vb);
            if (vi < 0) {
                splits_free(splits, total_e);
                t_free(segs);
                t_free(verts);
                t_free(he);
                return -1;
            }

            if (ui == vi) {
                continue;
            }

            /* Deduplicate undirected edge (ui, vi) */
            int dup = 0;
            for (int k = 0; k < nhe; k += 2) {
                if ((he[k].u == ui && he[k].v == vi) || (he[k].u == vi && he[k].v == ui)) {
                    dup = 1;
                    break;
                }
            }

            if (dup) {
                continue;
            }

            if (nhe + 2 > ecap) {
                HalfEdge *nh = (HalfEdge *)t_realloc(he, (size_t)ecap * 2 * sizeof(HalfEdge));
                if (!nh) {
                    splits_free(splits, total_e);
                    t_free(segs);
                    t_free(verts);
                    t_free(he);
                    return -1;
                }

                he = nh;
                ecap *= 2;
            }

            int e0 = nhe++, e1 = nhe++;
            he[e0].u = ui;
            he[e0].v = vi;
            he[e0].twin = e1;
            he[e0].next = -1;
            he[e0].visited = 0;
            he[e1].u = vi;
            he[e1].v = ui;
            he[e1].twin = e0;
            he[e1].next = -1;
            he[e1].visited = 0;
        }
    }
    splits_free(splits, total_e);
    t_free(segs);

    /* Link half-edges around each vertex in CCW angular order. */
    int *deg = (int *)t_alloc((size_t)nverts * sizeof(int));
    int *off = (int *)t_alloc((size_t)(nverts + 1) * sizeof(int));
    int *adj = (int *)t_alloc((size_t)nhe * sizeof(int));

    int *cur_pos = (int *)t_alloc((size_t)nverts * sizeof(int));
    if (!deg || !off || !adj || !cur_pos) {
        t_free(deg);
        t_free(off);
        t_free(adj);
        t_free(cur_pos);
        t_free(verts);
        t_free(he);
        return -1;
    }

    for (int e = 0; e < nhe; e++) {
        deg[he[e].u]++;
    }
    for (int i = 0; i < nverts; i++) {
        off[i + 1] = off[i] + deg[i];
    }
    memcpy(cur_pos, off, (size_t)nverts * sizeof(int));
    for (int e = 0; e < nhe; e++) {
        adj[cur_pos[he[e].u]++] = e;
    }
    t_free(cur_pos);

    for (int u = 0; u < nverts; u++) {
        int s = off[u], cnt = deg[u];
        /* Insertion sort outgoing half-edges by CCW angle */
        for (int a = 1; a < cnt; a++) {
            int ke = adj[s + a];
            double kdx = verts[he[ke].v].x - verts[u].x;
            double kdy = verts[he[ke].v].y - verts[u].y;
            int b = a - 1;
            while (b >= 0) {
                int be = adj[s + b];
                double bdx = verts[he[be].v].x - verts[u].x;

                double bdy = verts[he[be].v].y - verts[u].y;
                if (!angle_less(kdx, kdy, bdx, bdy)) {
                    break;
                }

                adj[s + b + 1] = be;
                b--;
            }
            adj[s + b + 1] = ke;
        }
        /* For each incoming edge (twin of adj[s+a]), next CCW face edge is adj[s + (a - 1 + cnt) %
         * cnt] */
        for (int a = 0; a < cnt; a++) {
            int out_e = adj[s + a];
            int in_e = he[out_e].twin;
            int prev_a = (a == 0) ? cnt - 1 : a - 1;
            he[in_e].next = adj[s + prev_a];
        }
    }
    t_free(deg);
    t_free(off);
    t_free(adj);

    /* Trace all minimal faces; keep positive-area faces whose interior satisfies winding_rule
     * and negative-area cycles (potential disconnected holes inside filled faces). */
    int lcap = 0, ln = 0, oom = 0;
    TessLoop *res = NULL;

    for (int e = 0; e < nhe && !oom; e++) {
        if (he[e].visited) {
            continue;
        }

        TessLoop face;
        memset(&face, 0, sizeof face);
        int ce = e;
        int lim = nhe + 2;
        while (ce >= 0 && !he[ce].visited && lim-- > 0) {
            he[ce].visited = 1;

            if (!loop_push(&face, &verts[he[ce].u])) {
                oom = 1;
                break;
            }

            ce = he[ce].next;
        }

        if (oom || face.n < 3) {
            loop_free(&face);
            continue;
        }

        double a2 = loop_signed_area2(face.v, face.n);
        if (a2 > T_EPS) {
            double ix = 0.0, iy = 0.0;
            find_interior_point(face.v, face.n, &ix, &iy);
            int wn = 0;
            for (int k = 0; k < norig; k++) {
                wn += winding_number_loop(ix, iy, orig[k].v, orig[k].n, NULL);
            }

            if (winding_is_inside(wn, t->winding_rule)) {
                face.area2 = a2;
                face.role = 1;

                if (!loops_push(&res, &ln, &lcap, &face)) {
                    loop_free(&face);
                    oom = 1;
                }
            } else {
                loop_free(&face);
            }
        } else if (a2 < -T_EPS) {
            /* Negative-area cycle is the outer boundary of a connected component;
             * keep it as a candidate hole if it sits inside a filled face. */
            face.area2 = a2;
            face.role = 2;

            if (!loops_push(&res, &ln, &lcap, &face)) {
                loop_free(&face);
                oom = 1;
            }
        } else {
            loop_free(&face);
        }
    }

    t_free(verts);
    t_free(he);

    if (oom) {
        for (int i = 0; i < ln; i++) {
            loop_free(&res[i]);
        }
        t_free(res);
        return -1;
    }

    *out_loops = res;
    *nout = ln;
    return 1;
}

/* ----------------------------------------------------------- tessellation core */

static void project_all(GLUtesselator *t)
{
    double nx = t->normal[0], ny = t->normal[1], nz = t->normal[2];
    if (dabs(nx) <= T_EPS && dabs(ny) <= T_EPS && dabs(nz) <= T_EPS) {
        /* Newell's method across all contours */
        for (int li = 0; li < t->nloops; li++) {
            const TessLoop *l = &t->loops[li];
            for (int i = 0; i < l->n; i++) {
                int j = (i + 1 == l->n) ? 0 : i + 1;
                const double *a = l->v[i].c;
                const double *b = l->v[j].c;
                nx += (a[1] - b[1]) * (a[2] + b[2]);
                ny += (a[2] - b[2]) * (a[0] + b[0]);
                nz += (a[0] - b[0]) * (a[1] + b[1]);
            }
        }
    }

    double ax = dabs(nx), ay = dabs(ny), az = dabs(nz);
    int axis = 2; /* default: project onto XY plane */

    if (ax > ay && ax > az) {
        axis = 0;
    } else if (ay > ax && ay > az) {
        axis = 1;
    }

    /* Look at the plane from the side its normal points to: what is
       counterclockwise there has positive area, as the winding rules and the
       orientation of the triangles require. */
    double ysign = (axis == 0 ? nx : axis == 1 ? ny : nz) < 0.0 ? -1.0 : 1.0;

    for (int li = 0; li < t->nloops; li++) {
        TessLoop *l = &t->loops[li];
        for (int i = 0; i < l->n; i++) {
            const double *c = l->v[i].c;

            if (axis == 2) {
                l->v[i].x = c[0];
                l->v[i].y = c[1];
            } else if (axis == 0) {
                l->v[i].x = c[1];
                l->v[i].y = c[2];
            } else {
                l->v[i].x = c[2];
                l->v[i].y = c[0];
            }

            l->v[i].y *= ysign;
        }
    }
}

static void clean_loop(TessLoop *l)
{
    int out = 0;
    for (int i = 0; i < l->n; i++) {
        if (out > 0 && pt_same(l->v[out - 1].x, l->v[out - 1].y, l->v[i].x, l->v[i].y)) {
            continue;
        }

        l->v[out++] = l->v[i];
    }
    while (out > 1 && pt_same(l->v[out - 1].x, l->v[out - 1].y, l->v[0].x, l->v[0].y)) {
        out--;
    }
    l->n = out;
}

static void tessellate_loops(GLUtesselator *t, TessLoop *loops, int nloops, int preclassified)
{
    if (nloops <= 0) {
        return;
    }

    if (!preclassified) {
        for (int i = 0; i < nloops; i++) {
            loops[i].area2 = loop_signed_area2(loops[i].v, loops[i].n);
            loops[i].role = 0;
            loops[i].parent = -1;
        }
        /* Classify each contour as outer (1), hole (2), or redundant (0) using winding_rule. */
        for (int i = 0; i < nloops; i++) {
            if (loops[i].n < 3 || dabs(loops[i].area2) <= T_EPS) {
                continue;
            }

            int w_out = 0;
            for (int j = 0; j < nloops; j++) {
                if (i == j || loops[j].n < 3 || dabs(loops[j].area2) <= T_EPS) {
                    continue;
                }

                /* Contour j can only enclose i if |area(j)| > |area(i)| */
                if (dabs(loops[j].area2) <= dabs(loops[i].area2)) {
                    continue;
                }

                w_out += contour_winding_in(&loops[i], &loops[j]);
            }
            int s_i = (loops[i].area2 > 0.0) ? 1 : -1;
            int in_out = winding_is_inside(w_out, t->winding_rule);

            int in_in = winding_is_inside(w_out + s_i, t->winding_rule);
            if (!in_out && in_in) {
                loops[i].role = 1; /* outer boundary */
            } else if (in_out && !in_in) {
                loops[i].role = 2; /* hole boundary */
            } else {
                loops[i].role = 0; /* redundant */
            }
        }
    } else {
        for (int i = 0; i < nloops; i++) {
            loops[i].parent = -1;
        }
    }

    /* Orient every outer CCW and every hole CW. */
    for (int i = 0; i < nloops; i++) {
        if (loops[i].role == 1 && loops[i].area2 < 0.0) {
            loop_reverse(loops[i].v, loops[i].n);
            loops[i].area2 = -loops[i].area2;
        } else if (loops[i].role == 2 && loops[i].area2 > 0.0) {
            loop_reverse(loops[i].v, loops[i].n);
            loops[i].area2 = -loops[i].area2;
        }
    }

    if (t->boundary_only) {
        for (int i = 0; i < nloops; i++) {
            if (loops[i].role != 1 && loops[i].role != 2) {
                continue;
            }

            emit_begin(t, GL_LINE_LOOP);
            for (int k = 0; k < loops[i].n; k++) {
                emit_vertex(t, loops[i].v[k].data);
            }
            emit_end(t);
        }
        return;
    }

    /* Assign each hole to its smallest-area enclosing outer contour. */
    for (int i = 0; i < nloops; i++) {
        if (loops[i].role != 2) {
            continue;
        }

        int best_p = -1;
        double best_a = 1e300;
        double hi_a = dabs(loops[i].area2);
        for (int j = 0; j < nloops; j++) {
            if (loops[j].role != 1) {
                continue;
            }

            if (loops[j].area2 <= hi_a) {
                continue;
            }

            if (contour_winding_in(&loops[i], &loops[j]) != 0) {
                if (loops[j].area2 < best_a) {
                    best_a = loops[j].area2;
                    best_p = j;
                }
            }
        }
        loops[i].parent = best_p;
    }

    int started = 0;
    int *hole_idx = (int *)t_alloc((size_t)nloops * sizeof(int));

    double *hole_maxx = (double *)t_alloc((size_t)nloops * sizeof(double));
    if (!hole_idx || !hole_maxx) {
        t_free(hole_idx);
        t_free(hole_maxx);
        emit_error(t, GLU_OUT_OF_MEMORY);
        return;
    }

    for (int o = 0; o < nloops; o++) {
        if (loops[o].role != 1 || loops[o].n < 3) {
            continue;
        }

        /* Gather direct holes of outer loop o and sort by descending max_x. */
        int nh = 0;
        for (int h = 0; h < nloops; h++) {
            if (loops[h].role == 2 && loops[h].parent == o && loops[h].n >= 3) {
                double mx = loops[h].v[0].x;
                for (int k = 1; k < loops[h].n; k++) {
                    if (loops[h].v[k].x > mx) {
                        mx = loops[h].v[k].x;
                    }
                }
                hole_idx[nh] = h;
                hole_maxx[nh] = mx;
                nh++;
            }
        }
        for (int a = 1; a < nh; a++) {
            int ki = hole_idx[a];
            double km = hole_maxx[a];
            int b = a - 1;
            while (b >= 0 && hole_maxx[b] < km) {
                hole_idx[b + 1] = hole_idx[b];
                hole_maxx[b + 1] = hole_maxx[b];
                b--;
            }
            hole_idx[b + 1] = ki;
            hole_maxx[b + 1] = km;
        }

        for (int a = 0; a < nh; a++) {
            if (!merge_hole_into_outer(&loops[o], &loops[hole_idx[a]])) {
                emit_error(t, GLU_OUT_OF_MEMORY);
            }
        }

        ear_clip_ccw(t, loops[o].v, loops[o].n, &started);
    }

    if (started) {
        emit_end(t);
    }

    t_free(hole_idx);
    t_free(hole_maxx);
}

/* ----------------------------------------------------------- public GLU API */

GLUtesselator *WINAPI gluNewTess(void)
{
    GLUtesselator *t = (GLUtesselator *)t_alloc(sizeof(GLUtesselator));
    if (!t) {
        return NULL;
    }

    t->winding_rule = GLU_TESS_WINDING_ODD;
    return t;
}

void WINAPI gluDeleteTess(GLUtesselator *tess)
{
    if (!tess) {
        return;
    }

    tess_clear_loops(tess);
    t_free(tess);
}

void WINAPI gluTessCallback(GLUtesselator *tess, GLenum which, void *fn)
{
    if (!tess) {
        return;
    }

    switch (which) {
    case GLU_TESS_BEGIN: tess->cb_begin = (PFN_Begin)fn; break;
    case GLU_TESS_BEGIN_DATA: tess->cb_begin_data = (PFN_BeginData)fn; break;
    case GLU_TESS_VERTEX: tess->cb_vertex = (PFN_Vertex)fn; break;
    case GLU_TESS_VERTEX_DATA: tess->cb_vertex_data = (PFN_VertexData)fn; break;
    case GLU_TESS_END: tess->cb_end = (PFN_End)fn; break;
    case GLU_TESS_END_DATA: tess->cb_end_data = (PFN_EndData)fn; break;
    case GLU_TESS_ERROR: tess->cb_error = (PFN_Error)fn; break;
    case GLU_TESS_ERROR_DATA: tess->cb_error_data = (PFN_ErrorData)fn; break;
    case GLU_TESS_EDGE_FLAG: tess->cb_edge_flag = (PFN_EdgeFlag)fn; break;
    case GLU_TESS_EDGE_FLAG_DATA: tess->cb_edge_flag_data = (PFN_EdgeFlagData)fn; break;
    case GLU_TESS_COMBINE: tess->cb_combine = (PFN_Combine)fn; break;
    case GLU_TESS_COMBINE_DATA: tess->cb_combine_data = (PFN_CombineData)fn; break;
    default: break;
    }
}

void WINAPI gluTessProperty(GLUtesselator *tess, GLenum which, GLdouble value)
{
    if (!tess) {
        return;
    }

    switch (which) {
    case GLU_TESS_WINDING_RULE: tess->winding_rule = (GLenum)(uint32_t)(value + 0.5); break;
    case GLU_TESS_BOUNDARY_ONLY: tess->boundary_only = (value != 0.0) ? 1 : 0; break;
    case GLU_TESS_TOLERANCE: tess->tolerance = value > 0.0 ? value : 0.0; break;
    default: break;
    }
}

void WINAPI gluGetTessProperty(GLUtesselator *tess, GLenum which, GLdouble *value)
{
    if (!tess || !value) {
        return;
    }

    switch (which) {
    case GLU_TESS_WINDING_RULE: *value = (GLdouble)tess->winding_rule; break;
    case GLU_TESS_BOUNDARY_ONLY: *value = tess->boundary_only ? 1.0 : 0.0; break;
    case GLU_TESS_TOLERANCE: *value = tess->tolerance; break;
    default: break;
    }
}

void WINAPI gluTessNormal(GLUtesselator *tess, GLdouble x, GLdouble y, GLdouble z)
{
    if (!tess) {
        return;
    }

    tess->normal[0] = x;
    tess->normal[1] = y;
    tess->normal[2] = z;
}

void WINAPI gluTessBeginPolygon(GLUtesselator *tess, void *polygon_data)
{
    if (!tess) {
        return;
    }

    tess_clear_loops(tess);
    tess->poly_data = polygon_data;
    tess->in_poly = 1;
    tess->in_contour = 0;
}

void WINAPI gluTessBeginContour(GLUtesselator *tess)
{
    if (!tess || !tess->in_poly) {
        return;
    }

    if (tess->nloops >= tess->caploops) {
        int nc = tess->caploops ? tess->caploops * 2 : 8;

        TessLoop *nl = (TessLoop *)t_realloc(tess->loops, (size_t)nc * sizeof(TessLoop));
        if (!nl) {
            emit_error(tess, GLU_OUT_OF_MEMORY);
            return;
        }

        tess->loops = nl;
        tess->caploops = nc;
    }

    memset(&tess->loops[tess->nloops], 0, sizeof(TessLoop));
    tess->nloops++;
    tess->in_contour = 1;
}

void WINAPI gluTessVertex(GLUtesselator *tess, GLdouble coords[3], void *data)
{
    if (!tess || !tess->in_poly || !tess->in_contour || !coords || tess->nloops <= 0) {
        return;
    }

    TessVert v;
    v.c[0] = coords[0];
    v.c[1] = coords[1];
    v.c[2] = coords[2];
    v.x = coords[0];
    v.y = coords[1];
    v.data = data;

    if (!loop_push(&tess->loops[tess->nloops - 1], &v)) {
        emit_error(tess, GLU_OUT_OF_MEMORY);
    }
}

void WINAPI gluTessEndContour(GLUtesselator *tess)
{
    if (!tess) {
        return;
    }

    tess->in_contour = 0;
}

void WINAPI gluTessEndPolygon(GLUtesselator *tess)
{
    if (!tess || !tess->in_poly) {
        return;
    }

    tess->in_poly = 0;
    tess->in_contour = 0;

    if (tess->nloops <= 0) {
        return;
    }

    project_all(tess);

    /* Strip duplicate consecutive vertices and drop degenerate contours (< 3 verts). */
    int valid = 0;
    for (int i = 0; i < tess->nloops; i++) {
        clean_loop(&tess->loops[i]);

        if (tess->loops[i].n >= 3) {
            if (valid != i) {
                tess->loops[valid] = tess->loops[i];
            }

            valid++;
        } else {
            loop_free(&tess->loops[i]);
        }
    }
    tess->nloops = valid;

    if (valid == 0) {
        tess_clear_loops(tess);
        return;
    }

    TessLoop *pslg_loops = NULL;
    int npslg = 0;

    int r = resolve_intersections(tess, tess->loops, tess->nloops, &pslg_loops, &npslg);
    if (r == 1) {
        tessellate_loops(tess, pslg_loops, npslg, 1);
        for (int i = 0; i < npslg; i++) {
            loop_free(&pslg_loops[i]);
        }
        t_free(pslg_loops);
    } else if (r == 0) {
        tessellate_loops(tess, tess->loops, tess->nloops, 0);
    } else {
        emit_error(tess, GLU_OUT_OF_MEMORY);
    }

    tess_clear_loops(tess);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, void *reserved)
{
    (void)hinst;
    (void)reason;
    (void)reserved;
    return TRUE;
}
