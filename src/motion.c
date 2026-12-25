#include "motion.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#ifdef MOTION_RVE
#include <openrve/openrve.h>
#endif

enum {
    W = MOTION_WIDTH, H = MOTION_HEIGHT, N = W * H,
    DELTA = 24, MIN_AREA = 160, START_FRAMES = 2, STOP_FRAMES = 5
};

struct cpu_buffers {
    uint8_t frame[2][N], mask[N], tmp[N];
    unsigned queue[N];
};

struct motion {
    unsigned index, streak;
    bool ready, active;
    struct cpu_buffers *cpu;
#ifdef MOTION_RVE
    openrve_ctx *ctx;
    openrve_buf *pool;
    openrve_batch *chain;
    openrve_pixels diff, threshold;
    openrve_cv erode, dilate;
    openrve_feature ccl;
#endif
};

static void add_region(struct motion_result *r, struct motion_box b)
{
    if (b.area < MIN_AREA) return;
    r->count++;
    r->pixels += b.area;
    struct motion_box *a = &r->largest;
    if (b.area > a->area || (b.area == a->area &&
        (b.top < a->top || (b.top == a->top && b.left < a->left))))
        *a = b;
}

/* Separable 3x3 square, with replicated edges. */
static void morph(const uint8_t *src, uint8_t *dst, bool erode)
{
    uint8_t line[W + 2];
    for (int y = 0; y < H; y++) {
        const uint8_t *row = src + W * y;
        const uint8_t *up = y ? row - W : row;
        const uint8_t *down = y + 1 < H ? row + W : row;
        for (int x = 0; x < W; x++)
            line[x + 1] = erode ? up[x] & row[x] & down[x] : up[x] | row[x] | down[x];
        line[0] = line[1];
        line[W + 1] = line[W];
        for (int x = 0; x < W; x++)
            *dst++ = erode ? line[x] & line[x + 1] & line[x + 2] :
                line[x] | line[x + 1] | line[x + 2];
    }
}

static void cpu_run(struct cpu_buffers *c, struct motion_result *r)
{
    for (int i = 0; i < N; i++)
        c->mask[i] = abs(c->frame[0][i] - c->frame[1][i]) > DELTA ? 255 : 0;
    morph(c->mask, c->tmp, true);
    morph(c->tmp, c->mask, false);

    /* Mark on enqueue. Each pixel enters the queue at most once. */
    unsigned label = 0;
    for (unsigned i = 0; i < N; i++) {
        if (c->mask[i] != 255) continue;
        label = label % 254 + 1;
        c->mask[i] = label;
        c->queue[0] = i;
        struct motion_box box = { 1, W, H, 0, 0 };
        for (unsigned j = 0; j < box.area; j++) {
            unsigned p = c->queue[j], x = p % W, y = p / W;
            if (x < box.left) box.left = x;
            if (y < box.top) box.top = y;
            if (x > box.right) box.right = x;
            if (y > box.bottom) box.bottom = y;
            for (unsigned v = y ? y - 1 : 0; v <= y + 1 && v < H; v++)
                for (unsigned u = x ? x - 1 : 0; u <= x + 1 && u < W; u++) {
                    unsigned k = v * W + u;
                    if (c->mask[k] != 255) continue;
                    c->mask[k] = label;
                    c->queue[box.area++] = k;
                }
        }
        add_region(r, box);
    }
}

#ifdef MOTION_RVE
static void rve_close(struct motion *m)
{
    openrve_batch_destroy(m->chain);
    openrve_buf_free(m->pool);
    openrve_close(m->ctx);
}

/* Absolute difference is symmetric. Alternate the upload slot without
 * rebuilding the chain. Reuse the dead erosion plane for CCL scratch. */
static int rve_open(struct motion *m, bool batch)
{
    m->ccl = (openrve_feature){ .op = OPENRVE_CCL, .width = W, .height = H,
        .params.ccl = { .connectivity = 8, .step = 1 } };
    openrve_feature_sizes sizes;
    if (openrve_feature_query(&m->ccl, &sizes) || sizes.src != N ||
        sizes.scratch > N || openrve_open(&m->ctx) ||
        openrve_buf_alloc(m->ctx, 4 * N + sizes.dst, &m->pool))
        return -1;

    openrve_view tmp = { .buf = m->pool, .offset = 2 * N };
    openrve_view mask = { .buf = m->pool, .offset = 3 * N };
    m->diff = (openrve_pixels){ .op = OPENRVE_SUB, .width = W, .height = H,
        .src = { .buf = m->pool }, .aux = { .buf = m->pool, .offset = N },
        .dst = tmp, .params.sub = OPENRVE_ABSDIFF };
    m->threshold = (openrve_pixels){ .op = OPENRVE_THRESH, .width = W, .height = H,
        .src = tmp, .dst = mask, .params.thresh = { .low = DELTA, .high = DELTA,
            .replace = 7, .value = { 0, 0, 255 } } };
    const unsigned square = (14u << 5) | (14u << 10) | (14u << 15);
    m->erode = (openrve_cv){ .op = OPENRVE_ERODE, .width = W, .height = H,
        .src = { mask }, .dst = { tmp }, .params.footprint = square };
    m->dilate = (openrve_cv){ .op = OPENRVE_DILATE, .width = W, .height = H,
        .src = { tmp }, .dst = { mask }, .params.footprint = square };
    m->ccl.src = mask;
    m->ccl.scratch = tmp;
    m->ccl.dst = (openrve_view){ .buf = m->pool, .offset = 4 * N };

    if (!batch) return 0;
    return openrve_batch_create(m->ctx, &m->chain) ||
        openrve_batch_add_pixels(m->chain, &m->diff) ||
        openrve_batch_add_pixels(m->chain, &m->threshold) ||
        openrve_batch_add_cv(m->chain, &m->erode) ||
        openrve_batch_add_cv(m->chain, &m->dilate) ||
        openrve_batch_add_feature(m->chain, &m->ccl);
}

/* The hardware table has only 254 slots. Recompute a saturated or
 * inconsistent result from the untouched input pair, before debouncing. */
static int recover_regions(struct motion *m, struct motion_result *r)
{
    struct cpu_buffers *c = malloc(sizeof(*c));
    if (!c) return -1;
    void *frames;
    int rc = openrve_buf_begin(m->pool, 0, 2 * N, &frames);
    if (!rc) {
        memcpy(c->frame, frames, 2 * N);
        rc = openrve_buf_end(m->pool, 0, 2 * N);
    }
    if (!rc) {
        cpu_run(c, r);
        r->recovered = true;
    }
    free(c);
    return rc;
}

static int rve_run(struct motion *m, struct motion_result *r)
{
    openrve_region boxes[OPENRVE_MAX_REGIONS];
    size_t count;
    uint32_t cutoff;
    if (m->chain) {
        if (openrve_batch_run(m->chain)) return -1;
    } else if (openrve_pixels_run(m->ctx, &m->diff) ||
        openrve_pixels_run(m->ctx, &m->threshold) ||
        openrve_cv_run(m->ctx, &m->erode) ||
        openrve_cv_run(m->ctx, &m->dilate) ||
        openrve_feature_run(m->ctx, &m->ccl))
        return -1;
    int rc = openrve_regions_read(m->ccl.dst, boxes, OPENRVE_MAX_REGIONS,
        &count, &cutoff);
    if (rc == -EIO || (!rc && cutoff))
        return recover_regions(m, r);
    if (rc) return rc;
    for (size_t i = 0; i < count; i++) {
        openrve_region b = boxes[i];
        add_region(r, (struct motion_box){ b.area, b.left, b.top, b.right, b.bottom });
    }
    return 0;
}
#endif

struct motion *motion_open(const char *backend, bool batch)
{
#ifndef MOTION_RVE
    (void)batch;
#endif
    bool automatic = !strcmp(backend, "auto");
    struct motion *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
#ifdef MOTION_RVE
    if (automatic || !strcmp(backend, "rve")) {
        if (!rve_open(m, batch)) return m;
        rve_close(m);
    }
#endif
    if (automatic || !strcmp(backend, "cpu"))
        m->cpu = malloc(sizeof(*m->cpu));
    if (m->cpu) return m;
    free(m);
    return NULL;
}

const char *motion_backend(const struct motion *m)
{
    return m->cpu ? "cpu" : "rve";
}

void motion_close(struct motion *m)
{
    if (!m) return;
#ifdef MOTION_RVE
    if (!m->cpu) rve_close(m);
#endif
    free(m->cpu);
    free(m);
}

int motion_load(struct motion *m, const uint8_t *y, unsigned stride)
{
    if (!y || stride < W || (uint64_t)stride * H > SIZE_MAX) return -1;
    void *dst;
    if (m->cpu)
        dst = m->cpu->frame[m->index];
#ifdef MOTION_RVE
    else if (openrve_buf_begin(m->pool, m->index * N, N, &dst))
        return -1;
#else
    else return -1;
#endif
    if (stride == W)
        memcpy(dst, y, N);
    else
        for (unsigned i = 0; i < H; i++)
            memcpy((uint8_t *)dst + i * W, y + (size_t)i * stride, W);
#ifdef MOTION_RVE
    if (!m->cpu) return openrve_buf_end(m->pool, m->index * N, N);
#endif
    return 0;
}

int motion_step(struct motion *m, struct motion_result *r)
{
    *r = (struct motion_result){0};
    m->index ^= 1;
    if (!m->ready) {
        m->ready = true;
        return 0;
    }
    if (m->cpu)
        cpu_run(m->cpu, r);
#ifdef MOTION_RVE
    else if (rve_run(m, r))
        return -1;
#endif
    bool hit = r->count != 0;
    if (hit == m->active)
        m->streak = 0;
    else if (++m->streak >= (hit ? START_FRAMES : STOP_FRAMES)) {
        m->active = hit;
        m->streak = 0;
        r->changed = true;
    }
    r->active = m->active;
    return 0;
}
