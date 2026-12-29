#include <stdarg.h>

#include "check.h"
#include "hal/gpio.h"

#define LINE_FD 99

/* A kernel with either or both versions of the interface, and one line */
static bool hasV1, hasV2, busy, level;
static int opened, closed, version;

static int request(int *fd, int ver, bool present) {
    if (!present || busy) {
        errno = present ? EBUSY : EINVAL;
        return -1;
    }
    *fd = LINE_FD;
    version = ver;
    opened++;
    return 0;
}

int __wrap_ioctl(int fd, unsigned long cmd, ...) {
    va_list args;
    va_start(args, cmd);
    void *arg = va_arg(args, void *);
    va_end(args);

    if (cmd == GPIO_GET_LINEHANDLE_IOCTL) {
        struct gpiohandle_request *req = arg;
        CHECK(req->lineoffsets[0] == 22 && req->lines == 1);
        if (request(&req->fd, 1, hasV1)) return -1;
        if (req->flags & GPIOHANDLE_REQUEST_OUTPUT) level = req->default_values[0];
        return 0;
    }
    if (cmd == GPIO_V2_GET_LINE_IOCTL) {
        struct gpio_v2_line_request *req = arg;
        CHECK(req->offsets[0] == 22 && req->num_lines == 1);
        if (request(&req->fd, 2, hasV2)) return -1;
        if (req->config.flags & GPIO_V2_LINE_FLAG_OUTPUT) {
            CHECK(req->config.num_attrs == 1 && req->config.attrs[0].mask == 1);
            CHECK(req->config.attrs[0].attr.id == GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES);
            level = req->config.attrs[0].attr.values & 1;
        }
        return 0;
    }

    CHECK(fd == LINE_FD);
    if (cmd == GPIOHANDLE_GET_LINE_VALUES_IOCTL && version == 1)
        ((struct gpiohandle_data *)arg)->values[0] = level;
    else if (cmd == GPIO_V2_LINE_GET_VALUES_IOCTL && version == 2)
        ((struct gpio_v2_line_values *)arg)->bits = level;
    else
        CHECK(!"unexpected ioctl");
    return 0;
}

int __wrap_close(int fd) {
    CHECK(fd == LINE_FD);
    closed++;
    return 0;
}

static void check_kernel(bool v1, bool v2, int expected) {
    bool value;

    hasV1 = v1, hasV2 = v2;
    for (int i = 1; i >= 0; i--) {
        version = 0;
        CHECK(gpio_write(22, i) == EXIT_SUCCESS);
        CHECK(level == i && version == expected);
        version = 0, value = !i;
        CHECK(gpio_read(22, &value) == EXIT_SUCCESS);
        CHECK(value == i && version == expected);
    }
}

int main(void) {
    bool value;

    check_kernel(true, false, 1);
    check_kernel(false, true, 2);
    check_kernel(true, true, 2);

    hasV1 = hasV2 = false;
    CHECK(gpio_write(22, true) == EXIT_FAILURE);
    CHECK(gpio_read(22, &value) == EXIT_FAILURE);

    hasV1 = hasV2 = busy = true;
    CHECK(gpio_write(22, true) == EXIT_FAILURE);
    CHECK(gpio_read(22, &value) == EXIT_FAILURE);

    CHECK(opened == closed);
    CHECK_DONE();
}
