#if defined(__ARM_PCS_VFP)

#include "i3_hal.h"

/* uClibc only declares it with _GNU_SOURCE; it is the null handle everywhere */
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void *)0)
#endif

/*
 * SigmaStar Infinity3 (MSC313E / MSC316DC / MSC316DM) HAL.
 *
 * The call sequence and structure layouts below were verified on hardware
 * (Imou LOOC 2, OV2735) against the vendor libmi.so, not taken from headers:
 *   - libmi.so and libmi_isp.so reference each other's symbols, so they must be
 *     in the process before us (LD_PRELOAD both); dlopen() of one alone fails.
 *   - MI_VENC_GetStreamTimeOut() hands back one Annex-B buffer per frame:
 *     word 0 = data pointer, word 1 = length, words 2-3 = timestamp, word 4 = type.
 *   - Rate control modes are 0 none, 1 VBR, 2 CBR, 3 fixed QP: VBR and CBR
 *     are the other way round from later chips (_MI_VENC_SetRcParamEx, called
 *     from MI_VENC_CreateChn, hands 1 to _MI_VENC_SetVbr and 2 to
 *     _MI_VENC_SetCbr). With 0 the H.264 encoder ignores the bitrate and sits
 *     at QP 48; the JPEG encoder is left at 0, its quality sets the size.
 */

typedef struct { unsigned int width, height; } i3_dim;
typedef struct { int enable; unsigned int x, y, width, height; } i3_crop;
typedef struct { int source; float srcFps; i3_crop crop; int reserved[1]; } i3_vi_dev;
typedef struct { i3_dim dest; int pixFmt; int mode; void *reserved1; int reserved2[1]; } i3_vi_chn;

typedef struct {
    int codec;
    union { struct { unsigned int profile; int reserved[1]; } h26x; unsigned int pad[2]; };
    i3_dim capt; int pixFmt; unsigned int dstFps; int mode; int reserved[1];
} i3_venc_attr;
typedef struct { unsigned int gop, statTime, bitrate, avgLvl, maxQual, minQual; int ipQpDelta; int reserved[4]; } i3_rate_cbr;
typedef struct { unsigned int gop, statTime, maxBitrate, maxIQual, minIQual, maxPQual, minPQual; int ipQpDelta; int chgPos; } i3_rate_vbr;
typedef struct {
    int mode;
    union { i3_rate_cbr cbr; i3_rate_vbr vbr; unsigned int pad[12]; };
    unsigned int rowQpDelta; void *extend; unsigned int rcVersion;
} i3_venc_rate;
typedef struct { i3_venc_attr attrib; i3_venc_rate rate; } i3_venc_chn;
typedef struct { int module; unsigned int device, channel; } i3_sys_bind;

#define I3_VI_SRC_CAMERA   12
#define I3_PIXFMT_YUV420SP 5
#define I3_MODE_TUNNEL     0
#define I3_SYS_MOD_VI      4
#define I3_SYS_MOD_VENC    5
#define I3_STRM_WORDS      32

static struct {
    void *handle;
    int (*sysInit)(void);
    int (*sysExit)(void);
    int (*sysBind)(i3_sys_bind*, i3_sys_bind*);
    int (*sysUnbind)(i3_sys_bind*, i3_sys_bind*);
    int (*viSetDev)(i3_vi_dev*);
    int (*viSetChn)(int, i3_vi_chn*);
    int (*viEnable)(int);
    int (*viDisable)(int);
    int (*vencCreate)(int, i3_venc_chn*);
    int (*vencDestroy)(int);
    int (*vencStart)(int);
    int (*vencStop)(int);
    int (*vencGet)(int, void*, unsigned int);
    int (*vencRelease)(int, void*);
    int (*vencIdr)(int, char);
} i3;

hal_chnstate i3_state[I3_VENC_CHN_NUM] = {0};
int (*i3_aud_cb)(hal_audframe*);
int (*i3_vid_cb)(char, hal_vidstream*);

static char i3_vi_on[I3_VENC_CHN_NUM], i3_venc_on[I3_VENC_CHN_NUM], i3_bound[I3_VENC_CHN_NUM];
// Held by the video thread while it uses an encoder, so a channel is not
// stopped and destroyed between getting and releasing its stream
static pthread_mutex_t i3_venc_mtx = PTHREAD_MUTEX_INITIALIZER;
static i3_dim i3_chn_dim[I3_VENC_CHN_NUM];
// VI channel feeding each encoder. Normally the same index; snapshots use the
// camera component's dedicated still-image port (VI channel 3), the only one
// besides the two video ports that an encoder will bind to.
static char i3_vi_of[I3_VENC_CHN_NUM] = { 0, 1, 2 };
#define I3_VI_CHN_IMAGE 3

#define I3_LOAD(field, name) \
    if (!(i3.field = hal_symbol_load("i3_hal", i3.handle, name))) return EXIT_FAILURE

void i3_hal_deinit(void)
{
    if (i3.handle) dlclose(i3.handle);
    memset(&i3, 0, sizeof(i3));
}

int i3_hal_init(void)
{
    // libmi.so and libmi_isp.so use each other's symbols. glibc resolves that
    // lazily when both are preloaded; musl needs libmi_isp.so opened first with
    // RTLD_GLOBAL, so its pending symbols are bound when libmi.so arrives.
    if (!dlopen("libmi_isp.so", RTLD_LAZY | RTLD_GLOBAL))
        HAL_WARNING("i3_hal", "libmi_isp.so: %s\n", dlerror());
    if (!(i3.handle = dlopen("libmi.so", RTLD_LAZY | RTLD_GLOBAL)))
        HAL_ERROR("i3_hal", "Failed to load libmi.so (it needs libmi_isp.so "
            "preloaded alongside it)!\nError: %s\n", dlerror());

    I3_LOAD(sysInit, "MI_SYS_Init");
    I3_LOAD(sysExit, "MI_SYS_Exit");
    I3_LOAD(sysBind, "MI_SYS_Bind");
    I3_LOAD(sysUnbind, "MI_SYS_UnBind");
    I3_LOAD(viSetDev, "MI_VI_SetDevAttr");
    I3_LOAD(viSetChn, "MI_VI_SetChnAttr");
    I3_LOAD(viEnable, "MI_VI_EnableChn");
    I3_LOAD(viDisable, "MI_VI_DisableChn");
    I3_LOAD(vencCreate, "MI_VENC_CreateChn");
    I3_LOAD(vencDestroy, "MI_VENC_DestroyChn");
    I3_LOAD(vencStart, "MI_VENC_StartRecvPic");
    I3_LOAD(vencStop, "MI_VENC_StopRecvPic");
    I3_LOAD(vencGet, "MI_VENC_GetStreamTimeOut");
    I3_LOAD(vencRelease, "MI_VENC_ReleaseStream");
    I3_LOAD(vencIdr, "MI_VENC_RequestIDR");

    return EXIT_SUCCESS;
}

/*
 * Audio input goes through the kernel's ALSA device (card 0, "infinity_snd_machine")
 * using the tinyalsa library the vendor package ships. MI_AI exists in libmi.so but
 * its channel start fails without vendor-side setup we have no description of,
 * while ALSA capture works out of the box.
 */
typedef struct {
    unsigned int channels, rate, period_size, period_count;
    int format;
    unsigned int start_threshold, stop_threshold, silence_threshold;
    int avail_min;
    unsigned int pad[8];
} i3_pcm_config;

#define I3_PCM_IN 0x10000000
#define I3_AUD_SAMPLES 640

static struct {
    void *handle, *pcm;
    unsigned int rate;
    void *(*pcmOpen)(unsigned int, unsigned int, unsigned int, i3_pcm_config*);
    int (*pcmReady)(void*);
    int (*pcmRead)(void*, void*, unsigned int);
    int (*pcmClose)(void*);
    void *(*mixerOpen)(unsigned int);
    void (*mixerClose)(void*);
    void *(*mixerByName)(void*, const char*);
    int (*mixerSet)(void*, unsigned int, int);
    int (*mixerSetEnum)(void*, const char*);
} i3a;

void i3_audio_deinit(void)
{
    if (i3a.pcm) { i3a.pcmClose(i3a.pcm); i3a.pcm = NULL; }
    if (i3a.handle) { dlclose(i3a.handle); i3a.handle = NULL; }
}

int i3_audio_init(int samplerate, int gain)
{
    if (!(i3a.handle = dlopen("libtinyalsa.so", RTLD_LAZY)))
        HAL_ERROR("i3_aud", "Failed to load libtinyalsa.so!\nError: %s\n", dlerror());

    if (!(i3a.pcmOpen = hal_symbol_load("i3_aud", i3a.handle, "pcm_open")) ||
        !(i3a.pcmReady = hal_symbol_load("i3_aud", i3a.handle, "pcm_is_ready")) ||
        !(i3a.pcmRead = hal_symbol_load("i3_aud", i3a.handle, "pcm_read")) ||
        !(i3a.pcmClose = hal_symbol_load("i3_aud", i3a.handle, "pcm_close")))
        return EXIT_FAILURE;
    i3a.mixerOpen = dlsym(i3a.handle, "mixer_open");
    i3a.mixerClose = dlsym(i3a.handle, "mixer_close");
    i3a.mixerByName = dlsym(i3a.handle, "mixer_get_ctl_by_name");
    i3a.mixerSet = dlsym(i3a.handle, "mixer_ctl_set_value");
    i3a.mixerSetEnum = dlsym(i3a.handle, "mixer_ctl_set_enum_by_string");

    // Select the microphone. The generic gain (-60..30) moves the codec's
    // capture volume (0..94) away from the driver default of 64; 0 keeps it.
    void *mixer;
    if (i3a.mixerOpen && i3a.mixerByName && (mixer = i3a.mixerOpen(0))) {
        void *ctl;
        if (i3a.mixerSetEnum && (ctl = i3a.mixerByName(mixer, "ADC Mux")))
            i3a.mixerSetEnum(ctl, "Mic-in");
        if (i3a.mixerSet && gain && (ctl = i3a.mixerByName(mixer, "Main Capture Volume")))
            i3a.mixerSet(ctl, 0, MIN(MAX(64 + gain, 0), 94));
        if (i3a.mixerClose) i3a.mixerClose(mixer);
    }

    i3_pcm_config config;
    memset(&config, 0, sizeof(config));
    config.channels = 1;
    config.rate = samplerate;
    i3a.rate = samplerate;
    config.period_size = I3_AUD_SAMPLES;
    config.period_count = 4;
    config.format = 0; // S16_LE
    i3a.pcm = i3a.pcmOpen(0, 0, I3_PCM_IN, &config);
    if (!i3a.pcm || !i3a.pcmReady(i3a.pcm)) {
        if (i3a.pcm) { i3a.pcmClose(i3a.pcm); i3a.pcm = NULL; }
        HAL_ERROR("i3_aud", "Opening the capture device at %d Hz failed!\n", samplerate);
    }

    return EXIT_SUCCESS;
}

void *i3_audio_thread(void)
{
    static short buffer[I3_AUD_SAMPLES];
    unsigned int seq = 0, rate = i3a.rate ? i3a.rate : 16000;
    unsigned long long samples = 0;

    while (keepRunning && audioOn && i3a.pcm) {
        if (i3a.pcmRead(i3a.pcm, buffer, sizeof(buffer))) {
            usleep(10000);
            continue;
        }

        if (i3_aud_cb) {
            hal_audframe outFrame;
            memset(&outFrame, 0, sizeof(outFrame));
            outFrame.channelCnt = 1;
            outFrame.data[0] = (unsigned char*)buffer;
            outFrame.length[0] = sizeof(buffer);
            outFrame.seq = seq++;
            // ALSA gives no capture timestamps; derive them from the sample count.
            outFrame.timestamp = (unsigned int)(samples * 1000ULL / rate);
            samples += I3_AUD_SAMPLES;
            (i3_aud_cb)(&outFrame);
        }
    }
    HAL_INFO("i3_aud", "Shutting down capture thread...\n");
    return NULL;
}

int i3_channel_create(char index, short width, short height, char jpeg)
{
    int ret;
    if (index < 0 || index >= I3_VENC_CHN_NUM) return EXIT_FAILURE;

    i3_vi_chn channel;
    memset(&channel, 0, sizeof(channel));
    channel.dest.width = width;
    channel.dest.height = height;
    channel.pixFmt = I3_PIXFMT_YUV420SP;
    channel.mode = I3_MODE_TUNNEL;
    if (ret = i3.viSetChn(index, &channel))
        return ret;

    i3_chn_dim[index].width = width;
    i3_chn_dim[index].height = height;
    return EXIT_SUCCESS;
}

int i3_channel_bind(char index, char framerate)
{
    int ret;
    i3_sys_bind source = { I3_SYS_MOD_VI, 0, i3_vi_of[index] };
    i3_sys_bind dest = { I3_SYS_MOD_VENC, 0, index };

    if (!i3_vi_on[index]) {
        if (ret = i3.viEnable(i3_vi_of[index]))
            return ret;
        i3_vi_on[index] = 1;
    }

    if (!i3_bound[index]) {
        if (ret = i3.sysBind(&source, &dest))
            return ret;
        i3_bound[index] = 1;
    }

    return i3.vencStart(index);
}

// Grayscale for night mode is done by the ISP, so every channel (streams and
// snapshots) turns gray. MI_ISP_SetColorToGray(chn, attr) takes the attribute
// by value; its layout is the ColorToGray page of I3_isp_api.xml: Enable,
// WBCtrlEnable, OpType (0 auto, 1 manual), Auto.Enable[16], Manual.Enable.
// MI_VENC_SetColor2Grey() is only the fallback: it leaves the bottom of a
// 1080p frame in colour and the MJPEG encoder does not support it at all.
typedef struct {
    unsigned int enable, wbCtrlEnable, opType;
    unsigned int autoEnable[16];
    unsigned int manualEnable;
} i3_isp_colortogray;

int i3_channel_grayscale(char enable)
{
    int (*getGray)(int, i3_isp_colortogray*) =
        dlsym(RTLD_DEFAULT, "MI_ISP_GetColorToGray");
    int (*setGray)(int, i3_isp_colortogray) =
        dlsym(RTLD_DEFAULT, "MI_ISP_SetColorToGray");

    if (getGray && setGray) {
        i3_isp_colortogray attr;
        memset(&attr, 0, sizeof(attr));
        getGray(0, &attr);
        attr.enable = 1;
        attr.opType = 1;
        attr.manualEnable = enable ? 1 : 0;
        if (!setGray(0, attr))
            return EXIT_SUCCESS;
    }

    int (*setGrey)(int, int*) = dlsym(i3.handle, "MI_VENC_SetColor2Grey");
    if (!setGrey) return EXIT_FAILURE;

    int ret = EXIT_SUCCESS, grey = enable ? 1 : 0;
    for (char i = 0; i < I3_VENC_CHN_NUM; i++)
        if (i3_venc_on[i] && (i3_state[i].payload == HAL_VIDCODEC_H264 ||
            i3_state[i].payload == HAL_VIDCODEC_H265) && setGrey(i, &grey))
            ret = EXIT_FAILURE;
    return ret;
}

/*
 * On-screen display through the vendor MI_OSD "widget" API (signatures recovered
 * from libmi.so). Bitmap widgets need the hardware graphics plane, which the
 * library keeps off (mi.osd.gop.use, also 0 in the stock firmware; forcing it
 * to 1 or 3 through the property store kills the pipeline at start), so this
 * uses the software-blended YUV widgets the stock firmware uses:
 *   MI_OSD_CreateYuvWidget(&handle, viChn, data, size, &position, width, height)
 *   MI_OSD_UpdateYuvWidget(handle, data, size, &position, width, height)
 *   MI_OSD_UpdateCanvas(viChn), MI_OSD_DestroyWidget(handle)
 * The picture is NV12 (Y plane, then interleaved UV at half height) and a Y of
 * zero marks a transparent pixel. Widgets are attached to a VI channel, so
 * they show up on the stream encoded from it.
 */
#define I3_OSD_NUM 10
typedef struct { unsigned int x, y; } i3_osd_pos;
// One widget per region and encoder channel: the main stream, a sub-stream and
// the snapshot channel come from different VI channels at different sizes.
static void *i3_osd_widget[I3_OSD_NUM][I3_VENC_CHN_NUM];
static hal_rect i3_osd_rect[I3_OSD_NUM];
static char i3_osd_plate[I3_OSD_NUM];

void i3_region_init(void) { memset(i3_osd_widget, 0, sizeof(i3_osd_widget)); }

void i3_region_destroy(char handle)
{
    int (*destroy)(void*) = dlsym(i3.handle, "MI_OSD_DestroyWidget");
    int (*canvas)(int) = dlsym(i3.handle, "MI_OSD_UpdateCanvas");
    if (handle < 0 || handle >= I3_OSD_NUM || !destroy) return;
    for (char c = 0; c < I3_VENC_CHN_NUM; c++) {
        if (!i3_osd_widget[handle][c]) continue;
        destroy(i3_osd_widget[handle][c]);
        i3_osd_widget[handle][c] = NULL;
        if (canvas) canvas(i3_vi_of[c]);
    }
}

// An encoder channel is going away: its widgets belong to the VI channel it
// was fed from, which the next user of the index may not share.
static void i3_region_forget(char index)
{
    int (*destroy)(void*) = dlsym(i3.handle, "MI_OSD_DestroyWidget");
    int (*canvas)(int) = dlsym(i3.handle, "MI_OSD_UpdateCanvas");
    char any = 0;
    for (char h = 0; h < I3_OSD_NUM; h++) {
        if (!i3_osd_widget[h][index]) continue;
        if (destroy) destroy(i3_osd_widget[h][index]);
        i3_osd_widget[h][index] = NULL;
        any = 1;
    }
    if (any && canvas) canvas(i3_vi_of[index]);
}

void i3_region_deinit(void)
{
    for (char i = 0; i < I3_OSD_NUM; i++) i3_region_destroy(i);
}

int i3_region_create(char handle, hal_rect rect, short opacity)
{
    if (handle < 0 || handle >= I3_OSD_NUM) return EXIT_FAILURE;
    i3_osd_rect[handle] = rect;
    i3_osd_plate[handle] = opacity < 255; // translucent: text on a plate
    return EXIT_SUCCESS;
}

int i3_region_setbitmap(int handle, hal_bitmap *bitmap)
{
    int (*create)(void**, int, void*, unsigned int, i3_osd_pos*, unsigned int, unsigned int) =
        dlsym(i3.handle, "MI_OSD_CreateYuvWidget");
    int (*update)(void*, void*, unsigned int, i3_osd_pos*, unsigned int, unsigned int) =
        dlsym(i3.handle, "MI_OSD_UpdateYuvWidget");
    int (*canvas)(int) = dlsym(i3.handle, "MI_OSD_UpdateCanvas");
    if (handle < 0 || handle >= I3_OSD_NUM || !create || !update || !bitmap->data)
        return EXIT_FAILURE;
    if (!i3_chn_dim[0].width || !i3_chn_dim[0].height) return EXIT_FAILURE;

    const unsigned short *src = bitmap->data;
    unsigned int sw = bitmap->dim.width, sh = bitmap->dim.height;
    int ret = EXIT_SUCCESS;

    for (char c = 0; c < I3_VENC_CHN_NUM; c++) {
        if (!i3_venc_on[c] || !i3_chn_dim[c].width) continue;
        // Positions and sizes are given for the main stream; other channels
        // get the same picture scaled to their frame (16.16 fixed point),
        // horizontally and vertically on their own, as the scaler does.
        unsigned int sx = ((unsigned int)i3_chn_dim[c].width << 16) / i3_chn_dim[0].width;
        unsigned int sy = ((unsigned int)i3_chn_dim[c].height << 16) / i3_chn_dim[0].height;
        unsigned int tw = MAX(2, (sw * sx) >> 16), th = MAX(2, (sh * sy) >> 16);
        unsigned int padx = i3_osd_plate[handle] ? MAX(2, (8 * sx) >> 16) : 0;
        unsigned int pady = i3_osd_plate[handle] ? MAX(2, (8 * sy) >> 16) : 0;

        // ARGB1555 -> NV12 with Y = 0 as the transparent key; even dimensions.
        // The widgets have no alpha, so the plate behind the text (opacity
        // below 255) is drawn as a sparse grid of black pixels: one in four
        // reads as roughly a quarter opacity once scaled and encoded.
        unsigned int w = (tw + 2 * padx + 1) & ~1, h = (th + 2 * pady + 1) & ~1, size = w * h * 3 / 2;
        unsigned char *yuv = calloc(1, size);
        if (!yuv) return EXIT_FAILURE;
        memset(yuv + w * h, 128, w * h / 2);
        if (padx)
            for (unsigned int y = 0; y < h; y += 2)
                for (unsigned int x = 0; x < w; x += 2)
                    yuv[y * w + x] = 16;
        for (unsigned int y = 0; y < th; y++) {
            unsigned int y0 = ((unsigned long long)y << 16) / sy, y1 = ((unsigned long long)(y + 1) << 16) / sy;
            if (y1 > sh) y1 = sh;
            if (y1 <= y0) y1 = y0 + 1;
            for (unsigned int x = 0; x < tw; x++) {
                unsigned int x0 = ((unsigned long long)x << 16) / sx, x1 = ((unsigned long long)(x + 1) << 16) / sx;
                if (x1 > sw) x1 = sw;
                if (x1 <= x0) x1 = x0 + 1;
                // Of the source pixels under this one keep the brightest opaque
                // one, so thin strokes survive scaling down
                int best = -1, br = 0, bg = 0, bb = 0;
                for (unsigned int yy = y0; yy < y1 && yy < sh; yy++)
                    for (unsigned int xx = x0; xx < x1 && xx < sw; xx++) {
                        unsigned short p = src[yy * sw + xx];
                        if (!(p & 0x8000)) continue;
                        int r = (p >> 10 & 31) * 255 / 31, g = (p >> 5 & 31) * 255 / 31, b = (p & 31) * 255 / 31;
                        int luma = (77 * r + 150 * g + 29 * b) >> 8;
                        if (luma > best) { best = luma; br = r; bg = g; bb = b; }
                    }
                if (best < 0) continue;
                unsigned int ox = x + padx, oy = y + pady;
                yuv[oy * w + ox] = best < 16 ? 16 : best;
                unsigned char *uv = yuv + w * h + (oy / 2) * w + (ox & ~1);
                uv[0] = ((-43 * br - 85 * bg + 128 * bb) >> 8) + 128;
                uv[1] = ((128 * br - 107 * bg - 21 * bb) >> 8) + 128;
            }
        }

        // The plate grows around the text instead of pushing it away from its place
        int px0 = (int)((i3_osd_rect[handle].x * sx) >> 16) - (int)padx;
        int py0 = (int)((i3_osd_rect[handle].y * sy) >> 16) - (int)pady;
        int maxx = (int)i3_chn_dim[c].width - (int)w, maxy = (int)i3_chn_dim[c].height - (int)h;
        if (px0 > maxx) px0 = maxx;
        if (py0 > maxy) py0 = maxy;
        i3_osd_pos pos = { (px0 < 0 ? 0 : px0) & ~1, (py0 < 0 ? 0 : py0) & ~1 };
        int cret;
        if (i3_osd_widget[handle][c])
            cret = update(i3_osd_widget[handle][c], yuv, size, &pos, w, h);
        else if ((cret = create(&i3_osd_widget[handle][c], i3_vi_of[c], yuv, size, &pos, w, h)))
            i3_osd_widget[handle][c] = NULL;
        if (!cret && canvas) canvas(i3_vi_of[c]);
        if (cret) ret = cret;
        free(yuv);
    }
    return ret;
}

int i3_channel_unbind(char index)
{
    i3_sys_bind source = { I3_SYS_MOD_VI, 0, i3_vi_of[index] };
    i3_sys_bind dest = { I3_SYS_MOD_VENC, 0, index };

    if (i3_venc_on[index]) i3.vencStop(index);
    if (i3_bound[index]) { i3.sysUnbind(&source, &dest); i3_bound[index] = 0; }
    if (i3_vi_on[index]) { i3.viDisable(i3_vi_of[index]); i3_vi_on[index] = 0; }

    return EXIT_SUCCESS;
}

// The vendor library loads the sensor tuning itself (sensor_db.cfg names the
// IQ file), so a separate sensor_config is not applied here.
int i3_config_load(char *path)
{
    HAL_WARNING("i3_isp", "sensor_config %s is not applied, the vendor "
        "library loads its own tuning\n", path);
    return EXIT_SUCCESS;
}

int i3_pipeline_create(char sensor, short width, short height, char mirror, char flip, char framerate)
{
    i3_vi_dev device;
    memset(&device, 0, sizeof(device));
    device.source = I3_VI_SRC_CAMERA;
    device.srcFps = (float)framerate;
    if (mirror || flip)
        HAL_WARNING("i3_vi", "Mirror and flip are not supported yet, ignored\n");

    return i3.viSetDev(&device);
}

void i3_pipeline_destroy(void)
{
    for (char i = 0; i < I3_VENC_CHN_NUM; i++)
        if (i3_vi_on[i]) { i3.viDisable(i3_vi_of[i]); i3_vi_on[i] = 0; }
}

int i3_video_create(char index, hal_vidconfig *config)
{
    int ret;
    i3_venc_chn channel;
    memset(&channel, 0, sizeof(channel));

    switch (config->codec) {
        case HAL_VIDCODEC_H264: channel.attrib.codec = 0; break;
        case HAL_VIDCODEC_H265: channel.attrib.codec = 1; break;
        // The single-shot JPEG encoder refuses to bind to a video port, so
        // snapshots are taken from an MJPEG channel as well.
        case HAL_VIDCODEC_MJPG:
        case HAL_VIDCODEC_JPG:  channel.attrib.codec = 2; break;
        default: HAL_ERROR("i3_venc", "This codec is not supported by the hardware!\n");
    }
    if (config->codec == HAL_VIDCODEC_JPG && i3_vi_of[index] != I3_VI_CHN_IMAGE) {
        i3_vi_chn still;
        memset(&still, 0, sizeof(still));
        still.dest.width = config->width;
        still.dest.height = config->height;
        still.pixFmt = I3_PIXFMT_YUV420SP;
        still.mode = I3_MODE_TUNNEL;
        if (ret = i3.viSetChn(I3_VI_CHN_IMAGE, &still))
            return ret;
        i3_vi_of[index] = I3_VI_CHN_IMAGE;
    }
    if (channel.attrib.codec == 2) {
        // JPEG quality (rate control is not applied to this encoder, quality
        // sets the size): the configured qfactor, else generous for stills
        // and moderate for the MJPEG stream. Fixed for the channel's life.
        channel.attrib.pad[0] = config->maxQual ? MIN(config->maxQual, 100) :
            config->codec == HAL_VIDCODEC_JPG ? 85 : 50;
        config->mode = HAL_VIDMODE_CBR;
        if (!config->bitrate) config->bitrate = 4096;
        if (!config->framerate) config->framerate = 5;
        if (!config->gop) config->gop = config->framerate;
    } else
        channel.attrib.h26x.profile =
            MIN(config->profile, config->codec == HAL_VIDCODEC_H265 ? 1 : 2);
    channel.attrib.capt.width = config->width;
    channel.attrib.capt.height = config->height;
    channel.attrib.pixFmt = I3_PIXFMT_YUV420SP;
    channel.attrib.dstFps = config->framerate;
    channel.attrib.mode = I3_MODE_TUNNEL;

    if (config->mode == HAL_VIDMODE_CBR) {
        channel.rate.mode = channel.attrib.codec == 2 ? 0 : 2;
        channel.rate.cbr.gop = config->gop;
        channel.rate.cbr.statTime = 1;
        channel.rate.cbr.bitrate = (unsigned int)config->bitrate << 10;
        channel.rate.cbr.avgLvl = 1;
        channel.rate.cbr.maxQual = config->maxQual ? config->maxQual : 45;
        channel.rate.cbr.minQual = config->minQual ? config->minQual : 20;
    } else {
        if (config->mode != HAL_VIDMODE_VBR)
            HAL_WARNING("i3_venc", "Only CBR and VBR are supported, "
                "channel %d uses VBR\n", index);
        channel.rate.mode = 1;
        channel.rate.vbr.gop = config->gop;
        channel.rate.vbr.statTime = 1;
        channel.rate.vbr.maxBitrate = (unsigned int)MAX(config->bitrate, config->maxBitrate) << 10;
        channel.rate.vbr.maxIQual = config->maxQual ? config->maxQual : 45;
        channel.rate.vbr.minIQual = config->minQual ? config->minQual : 20;
        channel.rate.vbr.maxPQual = config->maxQual ? config->maxQual : 45;
        channel.rate.vbr.minPQual = config->minQual ? config->minQual : 20;
        channel.rate.vbr.chgPos = 80;
    }

    if (ret = i3.vencCreate(index, &channel))
        return ret;

    i3_venc_on[index] = 1;
    i3_state[index].payload = config->codec;

    return EXIT_SUCCESS;
}

int i3_video_destroy(char index)
{
    pthread_mutex_lock(&i3_venc_mtx);
    i3_state[index].enable = 0;
    i3_state[index].payload = HAL_VIDCODEC_UNSPEC;

    i3_channel_unbind(index);
    if (i3_venc_on[index]) { i3.vencDestroy(index); i3_venc_on[index] = 0; }
    i3_region_forget(index);
    i3_vi_of[index] = index;
    pthread_mutex_unlock(&i3_venc_mtx);

    return EXIT_SUCCESS;
}

int i3_video_destroy_all(void)
{
    for (char i = 0; i < I3_VENC_CHN_NUM; i++)
        if (i3_state[i].enable || i3_venc_on[i])
            i3_video_destroy(i);

    return EXIT_SUCCESS;
}

void i3_video_request_idr(char index)
{
    if (i3_venc_on[index]) i3.vencIdr(index, 1);
}

int i3_video_snapshot_grab(char index, char quality, hal_jpegdata *jpeg)
{
    int ret;
    unsigned int stream[I3_STRM_WORDS];

    // Per-request quality. The snapshot channel is an MJPEG encoder, whose
    // parameters start with the quality it was created with (i3_video_create);
    // only that word is changed, and only while the channel is stopped
    // between snapshots, the one state in which the vendor accepts it.
    {
        static int (*getJpeg)(int, void*), (*setJpeg)(int, void*);
        unsigned int param[64];
        if (!getJpeg) getJpeg = dlsym(RTLD_DEFAULT, "MI_VENC_GetMjpegParam");
        if (!setJpeg) setJpeg = dlsym(RTLD_DEFAULT, "MI_VENC_SetMjpegParam");
        memset(param, 0, sizeof(param));
        if (getJpeg && setJpeg && quality > 0 && quality <= 100 && !getJpeg(index, param) &&
            param[0] >= 1 && param[0] <= 100 && param[0] != (unsigned char)quality) {
            param[0] = (unsigned char)quality;
            if (setJpeg(index, param))
                HAL_WARNING("i3_venc", "Snapshot quality %d was not applied\n", quality);
        }
    }

    if (ret = i3_channel_bind(index, 1)) {
        HAL_DANGER("i3_venc", "Binding the encoder channel "
            "%d failed with %#x!\n", index, ret);
        goto abort;
    }

    ret = EXIT_FAILURE;
    for (int attempt = 0; attempt < 15; attempt++) {
        memset(stream, 0, sizeof(stream));
        if (i3.vencGet(index, stream, 200)) continue;

        unsigned char *data = (unsigned char*)(unsigned long)stream[0];
        unsigned int length = stream[1];
        // Skip anything that is not a complete JPEG (starts FF D8).
        if (data && length > 4 && data[0] == 0xFF && data[1] == 0xD8) {
            unsigned char *buf = jpeg->data;
            if (length > jpeg->length && (buf = realloc(jpeg->data, length))) {
                jpeg->data = buf;
                jpeg->length = length;
            }
            if (buf && length <= jpeg->length) {
                memcpy(jpeg->data, data, length);
                jpeg->jpegSize = length;
                ret = EXIT_SUCCESS;
            } else {
                HAL_DANGER("i3_venc", "No memory for a %u byte snapshot!\n", length);
                i3.vencRelease(index, stream);
                break;
            }
        }
        i3.vencRelease(index, stream);
        if (!ret) break;
    }
    if (ret) HAL_DANGER("i3_venc", "Capture stream timed out!\n");

abort:
    i3_channel_unbind(index);
    return ret;
}

void *i3_video_thread(void)
{
    int ret;
    unsigned int stream[I3_STRM_WORDS];
    char busy = 0;

    while (keepRunning) {
        // With several channels running, each one is only polled briefly, so
        // a slow one (MJPEG at a few frames per second) does not hold up the
        // others; a single channel can wait for its next frame.
        unsigned int wait = busy > 1 ? 10 : 200;
        char got = 0;
        busy = 0;
        for (char i = 0; i < I3_VENC_CHN_NUM; i++) {
            pthread_mutex_lock(&i3_venc_mtx);
            if (!i3_state[i].enable || !i3_state[i].mainLoop ||
                !i3_venc_on[i] || !i3_bound[i]) {
                pthread_mutex_unlock(&i3_venc_mtx);
                continue;
            }
            busy++;

            memset(stream, 0, sizeof(stream));
            if (i3.vencGet(i, stream, wait)) {
                pthread_mutex_unlock(&i3_venc_mtx);
                // A channel that is being restarted fails at once instead of
                // waiting out the timeout; don't spin on it.
                if (wait > 10) usleep(10000);
                continue;
            }
            got = 1;

            unsigned char *data = (unsigned char*)(unsigned long)stream[0];
            unsigned int length = stream[1];
            if (data && length && i3_vid_cb) {
                hal_vidstream outStrm;
                hal_vidpack outPack[1];
                memset(outPack, 0, sizeof(outPack));
                outPack[0].data = data;
                outPack[0].length = length;
                outPack[0].offset = 0;
                outPack[0].timestamp =
                    ((unsigned long long)stream[3] << 32) | stream[2];

                // Split the Annex-B frame at its start codes. A pack holds
                // up to 8 units; anything after that stays in the last one.
                const unsigned int max = sizeof(outPack[0].nalu) / sizeof(outPack[0].nalu[0]);
                unsigned int n = 0, sc, scanOff = 0;
                char h26x = i3_state[i].payload == HAL_VIDCODEC_H264 ||
                    i3_state[i].payload == HAL_VIDCODEC_H265;
                while (h26x && n < max &&
                       (sc = nal_find_startcode(data, scanOff, length)) < length) {
                    unsigned int scLen = (data[sc + 2] == 1) ? 3 : 4;
                    if (sc + scLen >= length) break;
                    outPack[0].nalu[n].type = i3_state[i].payload == HAL_VIDCODEC_H264
                        ? (data[sc + scLen] & 0x1F)
                        : ((data[sc + scLen] & 0x7E) >> 1);
                    outPack[0].nalu[n].offset = sc;
                    n++;
                    scanOff = sc + scLen;
                }
                outPack[0].naluCnt = n;
                for (unsigned int k = 0; k < n; k++)
                    outPack[0].nalu[k].length = (k + 1 < n ?
                        outPack[0].nalu[k + 1].offset : length) - outPack[0].nalu[k].offset;

                outStrm.count = 1;
                outStrm.seq = 0;
                outStrm.pack = outPack;
                (*i3_vid_cb)(i, &outStrm);
            }

            if (ret = i3.vencRelease(i, stream))
                HAL_WARNING("i3_venc", "Releasing the stream on "
                    "channel %d failed with %#x!\n", i, ret);
            pthread_mutex_unlock(&i3_venc_mtx);
        }
        if (!busy) usleep(20000);
        else if (!got && wait == 10) usleep(2000);
    }
    HAL_INFO("i3_venc", "Shutting down encoding thread...\n");
    return NULL;
}

void i3_system_deinit(void)
{
    i3.sysExit();
}

// The vendor libraries take their log level from an Android-style property
// service that OpenIPC does not run, and default to tracing every buffer.
// Both export the level as plain variables, so quieten them directly.
static void i3_quiet_logs(void)
{
    unsigned int *level;
    if ((level = dlsym(i3.handle, "g_uDbgLogLevel"))) *level = 0;

    void *omx = dlopen("/lib/libOMX_BELA.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!omx) omx = dlopen("libOMX_BELA.so", RTLD_LAZY | RTLD_NOLOAD);
    if (omx) {
        if ((level = dlsym(omx, "OmxDbgLogLevel"))) *level = 0;
        if ((level = dlsym(omx, "ModuleDbgLogLevel"))) *level = 0;
        dlclose(omx);
    }
}

int i3_system_init(void)
{
    int ret = i3.sysInit();
    i3_quiet_logs();
    return ret;
}

#define I3_SYS_REG_ID        0x1F2025A4
#define I3_SYS_CHIP_MASK     0xF000
#define I3_SYS_CHIP_MSC313E  0x6000
#define I3_SYS_CHIP_MSC316DC 0x7000
#define I3_SYS_CHIP_MSC318   0x8000

int i3_system_identify(void)
{
    unsigned int val = 0;

    if (access("/proc/mstar/kernel", 0) ||
        !hal_registry(I3_SYS_REG_ID, &val, OP_READ))
        return 0;

    plat = HAL_PLATFORM_I3;
    switch (val & I3_SYS_CHIP_MASK) {
        case I3_SYS_CHIP_MSC313E: strcpy(chip, "MSC313E"); break;
        case I3_SYS_CHIP_MSC316DC: strcpy(chip, "MSC316DC"); break;
        case I3_SYS_CHIP_MSC318: strcpy(chip, "MSC318"); break;
    }
    strcpy(family, "infinity3");
    chnCount = I3_VENC_CHN_NUM;
    chnState = (hal_chnstate*)i3_state;
    aud_thread = i3_audio_thread;
    vid_thread = i3_video_thread;
    return 1;
}

#endif
