#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { MOTION_WIDTH = 640, MOTION_HEIGHT = 360 };

struct motion;
struct motion_box {
    unsigned area, left, top, right, bottom;
};
struct motion_result {
    unsigned count, pixels;
    struct motion_box largest;
    bool active, changed, recovered;
};

/* One owner. Copy Y, release the source frame, then run the detector. */
struct motion *motion_open(const char *backend, bool batch);
const char *motion_backend(const struct motion *m);
int motion_load(struct motion *m, const uint8_t *y, unsigned stride);
int motion_step(struct motion *m, struct motion_result *result);
void motion_close(struct motion *m);
