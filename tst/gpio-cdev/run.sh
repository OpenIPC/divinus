#!/bin/sh
set -eu

CC=${CC:-cc}
CFLAGS=${CFLAGS:--std=gnu99 -Wall -Wno-parentheses}

if ! echo '#include <linux/gpio.h>
int cmd = GPIO_V2_GET_LINE_IOCTL;' | $CC -x c -c -o /dev/null - 2>/dev/null; then
    echo "gpio-cdev: skipped, the kernel headers are older than 5.10"
    exit 0
fi

$CC $CFLAGS -Wl,--wrap=ioctl,--wrap=close \
    -I"$PROJECT_ROOT/src" -I"$PROJECT_ROOT/tst" \
    "$TEST_DIR/gpio_test.c" "$PROJECT_ROOT/src/hal/gpio.c" -o gpio_test
./gpio_test
