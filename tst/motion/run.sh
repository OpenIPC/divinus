#!/bin/sh
set -eu
${CC:-cc} ${CFLAGS:--std=c11 -Wall -Wextra -Werror -O2} \
    -I"$PROJECT_ROOT/src" "$TEST_DIR/test.c" -o motion_test
./motion_test
