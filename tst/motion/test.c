#include <assert.h>
#include <stdio.h>
#include "motion.c" /* Inspect the private label planes without a production readback. */

static uint8_t frame[H][W + 16];
static struct motion *cpu, *other;
static unsigned frames, comparisons, events;

static void rectangle(unsigned x, unsigned y, unsigned w, unsigned h, uint8_t value)
{
    assert(x + w <= W && y + h <= H);
    for (unsigned i = 0; i < h; i++)
        memset(frame[y + i] + x, value, w);
}

#ifdef MOTION_RVE
static void compare_ccl(void)
{
    void *p;
    assert(!openrve_buf_begin(other->pool, other->ccl.src.offset, N, &p));
    const uint8_t *hw = p;
    unsigned map[256] = {0}, reverse[256] = {0};
    struct motion_box boxes[256] = {0};
    for (unsigned i = 0; i < N; i++) {
        unsigned a = cpu->cpu->mask[i], b = hw[i];
        assert(!!a == !!b);
        if (!a) continue;
        if (!map[a]) map[a] = b;
        if (!reverse[b]) reverse[b] = a;
        assert(map[a] == b && reverse[b] == a);
        struct motion_box *box = boxes + b;
        unsigned x = i % W, y = i / W;
        if (!box->area) *box = (struct motion_box){0, W, H, 0, 0};
        box->area++;
        if (x < box->left) box->left = x;
        if (x > box->right) box->right = x;
        if (y < box->top) box->top = y;
        if (y > box->bottom) box->bottom = y;
    }
    assert(!openrve_buf_end(other->pool, other->ccl.src.offset, N));
    openrve_region regions[OPENRVE_MAX_REGIONS];
    size_t count;
    assert(!openrve_regions_read(other->ccl.dst, regions, OPENRVE_MAX_REGIONS, &count, NULL));
    for (size_t i = 0; i < count; i++) {
        openrve_region b = regions[i];
        struct motion_box *box = &boxes[b.label];
        assert(box->area == b.area && box->left == b.left && box->right == b.right &&
            box->top == b.top && box->bottom == b.bottom);
        box->area = 0;
    }
    for (unsigned i = 0; i < 256; i++) assert(!boxes[i].area);
}
#endif

static struct motion_result feed(void)
{
    struct motion_result a, b;
    assert(!motion_load(cpu, frame[0], sizeof(frame[0])));
    assert(!motion_load(other, frame[0], sizeof(frame[0])));
    assert(!motion_step(cpu, &a) && !motion_step(other, &b));
    assert(a.active == b.active && a.changed == b.changed);
    assert(a.count == b.count && a.pixels == b.pixels);
    assert(a.largest.area == b.largest.area && a.largest.top == b.largest.top &&
        a.largest.left == b.largest.left && a.largest.bottom == b.largest.bottom &&
        a.largest.right == b.largest.right);
    if (frames++) {
#ifdef MOTION_RVE
        if (!other->cpu) compare_ccl();
        else
#endif
            assert(!memcmp(cpu->cpu->mask, other->cpu->mask, N));
        comparisons++;
    }
    events += a.changed;
    return a;
}

int main(int argc, char **argv)
{
    const char *mode = argc >= 2 ? argv[1] : "auto";
    assert(!motion_open("off", true) && !motion_open("invalid", true));
    cpu = motion_open("cpu", true);
    other = motion_open(mode, argc < 3 || strcmp(argv[2], "step"));
    assert(cpu && other);
    if (!strcmp(mode, "auto")) {
        assert(!strcmp(motion_backend(other), "cpu"));
        assert(!motion_open("rve", true));
    } else assert(!strcmp(motion_backend(other), "rve"));
    assert(motion_load(cpu, NULL, W) && motion_load(cpu, frame[0], W - 1));

    memset(frame, 64, sizeof(frame));
    for (int i = 0; i < 6; i++) assert(!feed().count);
    unsigned seed = 1;
    for (int i = 0; i < 12; i++) {
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                seed = 1664525u * seed + 1013904223u;
                frame[y][x] = (seed >> 24) == 0 ? 200 : 60 + (seed >> 29);
            }
        assert(!feed().count);
    }
    memset(frame, 64, sizeof(frame));
    assert(!feed().count);
    rectangle(0, 0, 40, 24, 64 + DELTA);
    assert(!feed().count);
    rectangle(0, 0, 40, 24, 64);
    assert(!feed().count);
    for (int x = 0; x < 240; x += 20) {
        memset(frame, 64, sizeof(frame));
        rectangle(x, 0, 40, 24, 65 + DELTA);
        struct motion_result r = feed();
        assert(r.count == (x ? 2u : 1u) && r.pixels == 960);
        assert(r.largest.left == (x ? (unsigned)x - 20 : 0) && r.largest.top == 0);
        assert(r.active == (x != 0) && r.changed == (x == 20));
    }
    for (int i = 1; i <= 8; i++) {
        struct motion_result r = feed();
        assert(!r.count && r.active == (i < STOP_FRAMES) && r.changed == (i == STOP_FRAMES));
    }
    rectangle(W - 16, H - 20, 8, 10, 200);
    rectangle(W - 8, H - 10, 8, 10, 200);
    rectangle(100, 100, 10, 15, 200);
    struct motion_result r = feed();
    assert(r.count == 1 && r.pixels == MIN_AREA && r.largest.right == W - 1);
    assert(!feed().active && events == 2);
    printf("motion %s vs cpu: %u frames, %u masks and CCL maps, %u transitions OK\n",
        motion_backend(other), frames, comparisons, events);
    /* More components than the RVE region table can hold. */
    memset(frame, 64, sizeof(frame));
    assert(!motion_load(other, frame[0], sizeof(frame[0])));
    assert(!motion_step(other, &r));
    for (unsigned i = 0; i < 260; i++)
        rectangle(i % 32 * 20, i / 32 * 25, 14, 14, 200);
    assert(!motion_load(other, frame[0], sizeof(frame[0])));
    assert(!motion_step(other, &r));
    assert(r.count == 260 && r.pixels == 260 * 196);
    assert(!motion_load(other, frame[0], sizeof(frame[0])));
    assert(!motion_step(other, &r) && !r.count);
    puts("260 components and next frame OK");
    motion_close(other);
    motion_close(cpu);
    return 0;
}
