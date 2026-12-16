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

/*
 * The vendor libraries read tuning values ("mi.vi.sub.width" and so on) through
 * an Android-style property store that the stock firmware fills with a
 * property service. There is no such service here, so the store is written
 * directly: a 32 KiB area in /dev/__properties__ in the classic bionic layout
 * (count, serial, magic, version, table of contents at 32, 128-byte records
 * from 1024: name[32], serial = value length << 24, value[92]).
 * Call i3_property_set() before i3_hal_init().
 */
#define I3_PROP_SIZE 32768
#define I3_PROP_MAX 64
static struct { char name[32]; char value[92]; } i3_props[I3_PROP_MAX];
static int i3_prop_num;

void i3_property_set(const char *name, const char *value)
{
    int i;
    for (i = 0; i < i3_prop_num; i++)
        if (!strcmp(i3_props[i].name, name)) break;
    if (i == I3_PROP_MAX || strlen(name) >= sizeof(i3_props[0].name) ||
        strlen(value) >= sizeof(i3_props[0].value)) return;
    strcpy(i3_props[i].name, name);
    strcpy(i3_props[i].value, value);
    if (i == i3_prop_num) i3_prop_num++;
}

static void i3_property_commit(void)
{
    if (!i3_prop_num) return;
    unsigned char *area = calloc(1, I3_PROP_SIZE);
    if (!area) return;
    unsigned int *head = (unsigned int*)area;
    head[0] = i3_prop_num;
    head[2] = 0x504f5250;
    head[3] = 0x45434f76;
    for (int i = 0; i < i3_prop_num; i++) {
        unsigned int off = 1024 + i * 128;
        head[8 + i] = (unsigned int)strlen(i3_props[i].name) << 24 | off;
        strcpy((char*)area + off, i3_props[i].name);
        *(unsigned int*)(area + off + 32) = (unsigned int)strlen(i3_props[i].value) << 24;
        strcpy((char*)area + off + 36, i3_props[i].value);
    }
    // The reader insists on a root-owned file that others cannot write
    FILE *file = fopen("/dev/__properties__", "wb");
    if (file) {
        fwrite(area, 1, I3_PROP_SIZE, file);
        fclose(file);
        chmod("/dev/__properties__", 0644);
    }
    free(area);

    // OpenIPC's own libat.so keeps the settings in the process instead (read
    // from /etc/sigmastar.conf), so hand them to it as well where it is used.
    void *at = dlopen("libat.so", RTLD_LAZY | RTLD_GLOBAL);
    if (at) {
        int (*set)(const char*, const char*) = dlsym(at, "property_set");
        if (set && !dlsym(at, "__system_property_area__"))
            for (int i = 0; i < i3_prop_num; i++)
                set(i3_props[i].name, i3_props[i].value);
    }
}

void i3_hal_deinit(void)
{
    if (i3.handle) dlclose(i3.handle);
    memset(&i3, 0, sizeof(i3));
}

int i3_hal_init(void)
{
    i3_property_commit();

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
