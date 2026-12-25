# Configuration Reference

This document describes the fields that can be found within a configuration file for Divinus.

## System section

- **sensor_config**: Path to the sensor calibration or configuration file, if applicable (e.g., `/etc/sensors/imx415.bin`).
- **web_port**: Port number for the web server (default: `80`).
- **web_whitelist**: Array of up to 4 IP addresses or domains allowed to access the web server.
- **web_enable_auth**: Boolean to enable authentication on the API, live stream and WebUI endpoints (default: `false`).
- **web_auth_user**: Username for basic authentication (default: `admin`).
- **web_auth_pass**: Password for basic authentication (default: `12345`).
- **web_auth_skiplocal**: Boolean to skip authentication for local addresses (default: `true`).
- **web_enable_static**: Boolean to enable serving static web content (default: `false`).
- **isp_thread_stack_size**: Stack size for ISP thread, if applicable (default: `16384`).
- **venc_stream_thread_stack_size**: Stack size for video encoding stream thread (default: `16384`).
- **web_server_thread_stack_size**: Stack size for web server thread (default: `65536`).
- **time_format**: Format for displaying time, refer to strftime() modifiers for exact parameters (e.g., `"%Y-%m-%d %H:%M:%S"`).
- **watchdog**: Watchdog timer in seconds, where 0 means disabled (default: `0`).

## Night mode section

- **enable**: Boolean to activate night mode support.
- **ir_cut_pin1**: GPIO number for IR cut filter control (normal state pin).
- **ir_cut_pin2**: GPIO number for IR cut filter control (inverted state pin).
- **ir_led_pin**: GPIO number for IR LED control.
- **ir_sensor_pin**: GPIO number for PIR motion sensor or similar digital toggle; `999` means no sensor (default).
- **check_interval_s**: Interval in seconds to check night mode conditions.
- **pin_switch_delay_us**: Delay in microseconds before switching GPIO pins, must be used to protect cut filter coils from burning.
- **adc_device**: Path to the ADC device used for night mode.
- **lamp**: Illuminator mode on Fullhan V100, combinable: `ir` (default), `white` (colour night vision, IR-cut filter in) or `none`. Combine with commas, e.g. `ir,white`.
- **adc_threshold**: Threshold raw value to trigger night mode, depends on the bitness of the given ADC device.

## ISP section

- **mirror**: Boolean to turn on image mirroring (default: `false`).
- **flip**: Boolean to turn on image flipping (default: `false`).
- **antiflicker**: Antiflicker setting in Hz (default: `60`).

## Motion detection on Rockchip RV11xx

The default build omits the detector. For ARM hard-float builds, use
`make -C src MOTION=cpu` with your usual `CC` and `OPT` settings for the
standalone C implementation. Use `MOTION=rve` to include both backends.
Set `PKG_CONFIG` to the target wrapper for [libopenrve](https://github.com/Eddddddddy/libopenrve)
0.2.1 or later. A shared build needs `libopenrve.so.0` at startup, even
when detection is off. The accelerator requires `/dev/rve` and a compatible
standard `/dev/dma_heap/cma`.

Add this section to divinus.yaml and restart Divinus to select a backend.

```yaml
motion:
  backend: auto
```

- `off` (default) starts no worker. An unknown value disables detection.
- `auto` tries RVE first and uses CPU if initialization fails.
- `cpu` uses only the CPU.
- `rve` disables detection if the accelerator cannot be initialized.

The worker reserves VPSS channel 3 at 640×360 NV12 and requests up to 10 fps.
It copies only luma and returns the frame before processing. The first frame
seeds the comparison. A change greater than 24 luma levels is followed by a
3×3 opening and 8-connected labeling. Regions of at least 160 pixels count.
An incomplete RVE region table triggers a CPU recount of that frame pair.
A capture or processing failure stops the worker independently of encoding.

The `[motion]` log reports `start` after two consecutive hits and `stop`
after five misses. It gives the region count, total qualifying area, largest
area and inclusive left,top-right,bottom coordinates on the detection grid.
This is frame differencing. Lighting changes can trigger it and stationary
objects stop producing hits. It does not control recording.

## mDNS section

- **enable**: Boolean to turn on mDNS announcer, lets LAN users access the device by a domain name, its configured hostname followed by .local (default: `false`).

## ONVIF section

- **enable**: Boolean to activate ONVIF services (default: `false`).
- **enable_auth**: Boolean to turn on ONVIF authentication (default: `false`).
- **auth_user**: Username for ONVIF authentication (default: `admin`).
- **auth_pass**: Password for ONVIF authentication (default: `12345`).

## RTSP section

- **enable**: Boolean to activate the integrated RTSP server (default: `true`).
- **enable_auth**: Boolean to turn on RTSP authentication (default: `false`).
- **auth_user**: Username for RTSP authentication (default: `admin`).
- **auth_pass**: Password for RTSP authentication (default: `12345`).
- **port**: Port number for RTSP server (default: `554`).

## Record section

- **enable**: Boolean to allow or block recording operations (default: `false`).
- **continuous**: Boolean to turn on continuous recording at launch (default: `false`).
- **path**: Path to save recordings (e.g., `/mnt/sdcard/recordings`). Missing directories are created automatically.
- **filename**: Base name for the resulting files (e.g., `Entrance.mp4`). A `_<timestamp>` suffix is appended before the extension so segments never overwrite each other; leave empty to use `recording`.
- **segment_duration**: Target duration for a recording in seconds
- **segment_size**: Target file size for a recording in bytes

## Stream section

- **enable**: Boolean to turn on special streaming methods (default: `false`).
- **udp_srcport**: Source port for UDP streaming (default: `5600`).
- **dest**: List of destination URLs for streaming (e.g., `- udp://239.255.255.0:5600 or - rtmp://myserver/path/mykey`).

## Audio section

- **enable**: Boolean to activate or deactivate audio functionality.
- **bitrate**: Audio bitrate in kbps (e.g., `128`).
- **gain**: Audio gain in decibels (e.g., `0` for no gain).
- **srate**: Audio sampling rate in Hz (e.g., `44100`).

## MP4 section

- **enable**: Boolean to activate MP4 output (required by live streams and RTSP).
- **codec**: Codec used for encoding (H.264 or H.265).
- **mode**: Encoding mode.
- **width**: Video width in pixels.
- **height**: Video height in pixels.
- **fps**: Frames per second.
- **gop**: Interval between keyframes.
- **profile**: Encoding profile.
- **bitrate**: Bitrate in kbps.

## OSD section

- **enable**: Boolean to turn on On-Screen Display regions globally, used to reduce resource usage or let another app manage the functionality (default: `true`).
- **regX_img**: Path to the image for OSD region X.
- **regX_text**: Text displayed in OSD region X.
- **regX_font**: Font used for text in OSD region X.
- **regX_opal**: Opacity of OSD region X.
- **regX_posx**: X position of OSD region X.
- **regX_posy**: Y position of OSD region X.
- **regX_size**: Size of the text or image in OSD region X.
- **regX_color**: Color of the text or image in OSD region X.
- **regX_outl**: Outline color of the text in OSD region X.
- **regX_thick**: Thickness of the text outline in OSD region X.

## JPEG section

- **enable**: Boolean to activate JPEG output.
- **width**: Image width in pixels.
- **height**: Image height in pixels.
- **qfactor**: JPEG compression quality factor.

## MJPEG section

- **enable**: Boolean to activate MJPEG output.
- **mode**: Encoding mode.
- **width**: Video width in pixels.
- **height**: Video height in pixels.
- **fps**: Frames per second.
- **bitrate**: Bitrate in kbps.
- **qfactor**: JPEG compression quality factor.

## HTTP POST section

- **enable**: Boolean to activate HTTP POST snapshots.
- **host**: Hostname for HTTP POST requests.
- **url**: URL for HTTP POST requests.
- **login**: Login for HTTP POST authentication.
- **password**: Password for HTTP POST authentication.
- **width**: Image width sent in pixels.
- **height**: Image height sent in pixels.
- **interval**: Interval between requests in seconds.
- **qfactor**: JPEG compression quality factor.
