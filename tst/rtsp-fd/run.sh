#!/bin/sh
set -eu

CC=${CC:-cc}
# rtsp.c, rtp.c and mime.c have warnings of their own that are not the subject of this test
CFLAGS=${CFLAGS:--std=gnu99 -g -w}

# only the server's own sources get the descriptor-tracking wrappers
for f in rtsp rtp mime; do
    $CC $CFLAGS -I"$PROJECT_ROOT/src" -include "$TEST_DIR/rtsp_testwrap.h" \
        -c "$PROJECT_ROOT/src/rtsp/$f.c" -o "rtspfd-$f.o"
done
$CC $CFLAGS -I"$PROJECT_ROOT/src" -I"$PROJECT_ROOT/tst" \
    "$TEST_DIR/rtsp_fd_test.c" "$PROJECT_ROOT/src/hal/tools.c" \
    rtspfd-rtsp.o rtspfd-rtp.o rtspfd-mime.o -lpthread -lm -o rtsp_fd_test
./rtsp_fd_test
