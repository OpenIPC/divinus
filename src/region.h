#pragma once

#include <ifaddrs.h>
#include <linux/if_link.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <time.h>

#include "app_config.h"
#include "hal/globals.h"
#include "hal/support.h"
#include "lib/spng.h"
#include "text.h"

#define DEF_COLOR 0xFFFF
#define DEF_FONT "UbuntuMono-Regular"
#define DEF_OPAL 255
#define DEF_OUTL 0x8000
#define DEF_POSX 16
#define DEF_POSY 16
#define DEF_SIZE 32.0f
#define DEF_THICK 0.0f
#define DEF_TIMEFMT "%Y/%m/%d %H:%M:%S"
#define MAX_OSD 10

typedef struct {
    unsigned int size;
    unsigned short reserved1;
    unsigned short reserved2;
    unsigned int offBits;
} bitmapfile;

typedef struct {
    unsigned short size;
    unsigned int width;
    int height;
    unsigned short planes;
    unsigned short bitCount;
    unsigned int compression;
    unsigned int sizeImage;
    unsigned int xPerMeter;
    unsigned int yPerMeter;
    unsigned int clrUsed;
    unsigned int clrImportant;
} bitmapinfo;

typedef struct {
    unsigned int redMask;
    unsigned int greenMask;
    unsigned int blueMask;
    unsigned int alphaMask;
    unsigned char clrSpace[4];
    unsigned char csEndpoints[24];
    unsigned int redGamma;
    unsigned int greenGamma;
    unsigned int blueGamma;
} bitmapfields;

typedef struct {
    double size;
    int hand, color;
    short opal, posx, posy;
    char updt;
    char anchor; /* index into osd_anchors[]; posx/posy are the offsets from it */
    char font[32];
    char text[80];
    char img[64];
    int outl;
    double thick;
} osd;

extern osd osds[MAX_OSD];
extern char timefmt[64];
extern const char *osd_anchors[9];
char region_anchor_parse(const char *name);
void region_anchor_place(char id, unsigned short width, unsigned short height, hal_rect *rect);

void region_defaults(osd *o, int id);
void region_fill_formatted(char *str);
int region_start();
void region_stop();
