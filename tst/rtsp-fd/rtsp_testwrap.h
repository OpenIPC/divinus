/* Force-included (-include) into divinus' rtsp.c and rtp.c for
 * rtsp_fd_test.c: every descriptor the RTSP server creates or closes goes
 * through a tracker, so closing a descriptor the server does not own (a
 * double close, i.e. possibly someone else's reused number) is counted
 * deterministically; dup/fdopen/malloc can be made to fail on demand.
 * System headers first, so the macros only rename the calls in the code
 * under test. */
#pragma once
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

int fdt_close(int fd);
int fdt_fclose(FILE *f);
int fdt_dup(int fd);
FILE *fdt_fdopen(int fd, const char *mode);
int fdt_accept(int fd, struct sockaddr *a, socklen_t *l);
int fdt_socket(int d, int t, int p);
void *fdt_malloc(size_t n);

#define close(fd) fdt_close(fd)
#define fclose(f) fdt_fclose(f)
#define dup(fd) fdt_dup(fd)
#define fdopen(fd, m) fdt_fdopen(fd, m)
#define accept(fd, a, l) fdt_accept(fd, a, (socklen_t *)(l))
#define socket(d, t, p) fdt_socket(d, t, p)
#define malloc(n) fdt_malloc(n)
/* SCHED_FIFO needs root: the test runs the RTSP thread with the caller's
   scheduling instead (no effect on what is tested) */
#define pthread_attr_setinheritsched(a, v) pthread_attr_setinheritsched(a, PTHREAD_INHERIT_SCHED)
