#include "onvif.h"

IMPORT_STR(.rodata, "../res/onvif/capabilities.xml", capabilitiesxml);
extern const char capabilitiesxml[];
IMPORT_STR(.rodata, "../res/onvif/deviceinfo.xml", deviceinfoxml);
extern const char deviceinfoxml[];
IMPORT_STR(.rodata, "../res/onvif/discovery.xml", discoveryxml);
extern const char discoveryxml[];
IMPORT_STR(.rodata, "../res/onvif/mediaprofile.xml", mediaprofilexml);
extern const char mediaprofilexml[];
IMPORT_STR(.rodata, "../res/onvif/mediaprofiles.xml", mediaprofilesxml);
extern const char mediaprofilesxml[];
IMPORT_STR(.rodata, "../res/onvif/notimplemented.xml", notimplementedxml);
extern const char notimplementedxml[];
IMPORT_STR(.rodata, "../res/onvif/snapshot.xml", snapshotxml);
extern const char snapshotxml[];
IMPORT_STR(.rodata, "../res/onvif/stream.xml", streamxml);
extern const char streamxml[];
IMPORT_STR(.rodata, "../res/onvif/systemtime.xml", systemtimexml);
extern const char systemtimexml[];
IMPORT_STR(.rodata, "../res/onvif/videosources.xml", videosourcesxml);
extern const char videosourcesxml[];

const char onvifnotimpl[] = "HTTP/1.1 500 Internal Server Error\r\n" \
                           "Content-Type: application/soap+xml; charset=utf-8\r\n" \
                           "Connection: close\r\n" \
                           "\r\n";

const char onvifgood[] = "HTTP/1.1 200 OK\r\n" \
                         "Content-Type: application/soap+xml; charset=utf-8\r\n" \
                         "Connection: close\r\n" \
                         "\r\n";

extern NetInfo netinfo;
pthread_t onvifPid = 0;

int start_onvif(void) {
    pthread_attr_t thread_attr;
    pthread_attr_init(&thread_attr);
    size_t stacksize;
    pthread_attr_getstacksize(&thread_attr, &stacksize);
    size_t new_stacksize = 16 * 1024;
    if (pthread_attr_setstacksize(&thread_attr, new_stacksize))
        HAL_DANGER("onvif", "Can't set stack size %zu\n", new_stacksize);
    pthread_create(&onvifPid, &thread_attr, (void *(*)(void *))onvif_thread, NULL);
    if (pthread_attr_setstacksize(&thread_attr, stacksize))
        HAL_DANGER("onvif", "Can't set stack size %zu\n", stacksize);
    pthread_attr_destroy(&thread_attr);
}

void stop_onvif(void) {
    pthread_join(onvifPid, NULL);
}

void *onvif_thread(void) {
    struct ifaddrs *ifaddr, *ifa;
    char request[4096], response[4096];
    int servfd, reqLen;
    struct sockaddr_in servaddr, clntaddr;
    socklen_t clntsz;

    if ((servfd = socket(AF_INET, SOCK_DGRAM, 0)) == -1) {
        HAL_DANGER("onvif", "Failed to create socket!\n");
        return (void*)EXIT_FAILURE;
    }

    memset(&servaddr, 0, sizeof(servaddr));
    servaddr.sin_family = AF_INET;
    servaddr.sin_addr.s_addr = INADDR_ANY;
    servaddr.sin_port = htons(3702);

    struct ip_mreq group = {
        .imr_multiaddr.s_addr = inet_addr("239.255.255.250"),
        .imr_interface.s_addr = htonl(INADDR_ANY)
    };

    if (bind(servfd, (struct sockaddr *)&servaddr, sizeof(servaddr)) == -1) {
        HAL_DANGER("onvif", "Failed to bind socket!\n");
        return (void*)EXIT_FAILURE;
    }

    bool joined = false, joinReported = false;

    while (keepRunning) {
        if (!joined) {
            joined = !setsockopt(servfd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                (char *)&group, sizeof(group));
            if (!joined && !joinReported) {
                HAL_WARNING("onvif", "Failed to join the discovery group, retrying: %s\n",
                    strerror(errno));
                joinReported = true;
            }
        }

        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(servfd, &readfds);

        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        int ret = select(servfd + 1, &readfds, NULL, NULL, &tv);
        if (ret < 0) {
            HAL_DANGER("onvif", "Polling using select failed: %s\n", strerror(errno));
            continue;
        } else if (!ret) continue;

        clntsz = sizeof(clntaddr);
        /* Keep one byte for the terminating zero */
        if ((reqLen = recvfrom(servfd, request, sizeof(request) - 1, 0, (struct sockaddr *)&clntaddr, &clntsz)) < 0)
            continue;

        request[reqLen] = '\0';
#ifdef DEBUG_ONVIF
        HAL_INFO("onvif", "Received message: %s\n", msgbuf);
#endif

        if (!CONTAINS(request, "http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe"))
            continue;

        char device_name[64], device_uuid[64], device_url[128], msgid[100] = "";
        {
            char uuid[37];
            uuid_generate(uuid);
            snprintf(device_uuid, sizeof(device_uuid), "urn:uuid:%s", uuid);
        }
        snprintf(device_name, sizeof(device_name), "Divinus");
        char address[INET_ADDRSTRLEN];
        network_address(address);
        snprintf(device_url, sizeof(device_url), "http://%s:%d/onvif/device_service",
            address, app_config.web_port);
    
        char *msgid_init = strstr(request, "MessageID>");
        if (msgid_init) {
            msgid_init += 10;
            char *msgid_end = strstr(msgid_init, "<");
            if (msgid_end && (msgid_end - msgid_init) < sizeof(msgid)) {
                strncpy(msgid, msgid_init, msgid_end - msgid_init);
                msgid[msgid_end - msgid_init] = '\0';
            }
        }
        
        int respLen = snprintf(response, sizeof(response), discoveryxml,
            device_uuid, msgid, device_uuid, device_name, device_url);
    
        HAL_INFO("onvif", "Sending discovery response to %s:%d\n", 
                 inet_ntoa(clntaddr.sin_addr), ntohs(clntaddr.sin_port));
    
        if (sendto(servfd, response, strlen(response), 0, (struct sockaddr *)&clntaddr, clntsz) < 0)
            HAL_WARNING("onvif", "Failed to send discovery response: %s\n", strerror(errno));
    }

    close(servfd);
    return (void*)EXIT_SUCCESS;
}

char* onvif_extract_soap_action(const char* soap_data) {
    static char action[128];
    char *action_start = NULL;

    char *body_start = strstr(soap_data, "Body");
    if (!body_start) return NULL;

    body_start = strchr(body_start, '>');
    if (!body_start) return NULL;
    body_start++;

    while (*body_start && isspace(*body_start)) body_start++;

    if (*body_start != '<') return NULL;
    body_start++;

    /* The name ends at a space, a '>' or a '/', and may carry a namespace
       prefix ("tds:GetCapabilities"), which is not part of the action */
    char *action_end = action_start = body_start;
    while (*action_end && !isspace((unsigned char)*action_end) &&
        *action_end != '>' && *action_end != '/') {
        if (*action_end == ':') action_start = action_end + 1;
        action_end++;
    }

    int action_len = action_end - action_start;
    if (action_len <= 0) return NULL;
    if (action_len >= sizeof(action)) action_len = sizeof(action) - 1;

    strncpy(action, action_start, action_len);
    action[action_len] = '\0';

    return action;
}

bool onvif_is_preauth_action(const char *action) {
    if (!action || EMPTY(action))
        return false;

    if (EQUALS(action, "GetCapabilities") ||
        EQUALS(action, "GetSystemDateAndTime"))
        return true;

    return false;
}

/* Copies the text of the first element with the given name, whatever its
   namespace prefix is (<Username> or <wsse:Username>), and optionally the
   attributes of its opening tag. Fails if the element is missing or if the
   text or the attributes do not fit. */
static bool onvif_xml_value(const char *xml, const char *name,
    char *value, size_t valueSize, char *attrs, size_t attrsSize) {
    size_t nameLen = strlen(name);
    const char *tag = xml;

    while ((tag = strchr(tag, '<'))) {
        const char *local = ++tag, *end = tag;
        while (*end && *end != '>' && *end != '/' && !isspace((unsigned char)*end)) {
            if (*end == ':') local = end + 1;
            end++;
        }
        if (*tag == '/' || (size_t)(end - local) != nameLen || strncmp(local, name, nameLen))
            continue;

        const char *open = strchr(end, '>');
        if (!open || open[-1] == '/') return false;
        const char *text = open + 1, *close = strchr(text, '<');
        if (!close) return false;
        if (close[1] != '/') continue;

        if (attrs) {
            size_t attrsLen = open - end;
            if (attrsLen >= attrsSize) return false;
            memcpy(attrs, end, attrsLen);
            attrs[attrsLen] = '\0';
        }

        while (text < close && isspace((unsigned char)*text)) text++;
        while (close > text && isspace((unsigned char)close[-1])) close--;
        size_t len = close - text;
        if (len >= valueSize) return false;
        memcpy(value, text, len);
        value[len] = '\0';
        return true;
    }
    return false;
}

bool onvif_validate_soap_auth(const char *soap_data) {
    char created[64], nonce[64], pass[64], pass_attrs[256], user[64];

    if (!onvif_xml_value(soap_data, "Username", user, sizeof(user), NULL, 0))
        return false;

    if (!EQUALS(user, app_config.onvif_auth_user)) {
        HAL_WARNING("onvif", "Invalid username: %s\n", user);
        return false;
    }

    if (!onvif_xml_value(soap_data, "Password", pass, sizeof(pass),
            pass_attrs, sizeof(pass_attrs)))
        return false;

    if (CONTAINS(pass_attrs, "PasswordDigest")) {
        char digest_comp[SHA1_DIGEST_SIZE] = {0}, nonce_dec[64], pass_dec[64];
        sha1_context ctx;

        if (!onvif_xml_value(soap_data, "Nonce", nonce, sizeof(nonce), NULL, 0))
            return false;

        if (!onvif_xml_value(soap_data, "Created", created, sizeof(created), NULL, 0))
            return false;

        int nonce_len = base64_decode(nonce_dec, nonce, sizeof(nonce_dec));
        if (nonce_len < 0) return false;

        sha1_init(&ctx);
        sha1_update(&ctx, (unsigned char *)nonce_dec, nonce_len);
        sha1_update(&ctx, (unsigned char *)created, strlen(created));
        sha1_update(&ctx, (unsigned char *)app_config.onvif_auth_pass, strlen(app_config.onvif_auth_pass));
        sha1_final(digest_comp, &ctx);

        int pass_len = base64_encode(pass_dec, digest_comp, SHA1_DIGEST_SIZE);
        if (pass_len < 0) return false;
        pass_dec[pass_len] = '\0';

        bool valid = !memcmp(pass, pass_dec, pass_len);
        if (valid)
            HAL_INFO("onvif", "Valid password digest!\n");
        else
            HAL_WARNING("onvif", "Invalid password digest!\n");
        return valid;
    } else {
        bool valid = EQUALS(pass, app_config.onvif_auth_pass);
        if (valid)
            HAL_INFO("onvif", "Valid password provided!\n");
        else
            HAL_WARNING("onvif", "Invalid password provided!\n");
        return valid;
    }
}

void onvif_respond_capabilities(char *response, int *respLen) {
    if (!response || !respLen) return;

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    char address[INET_ADDRSTRLEN];
    network_address(address);
    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        capabilitiesxml,
        address, app_config.web_port,    // Analytics
        address, app_config.web_port,    // Device
        address, app_config.web_port,    // Events
        address, app_config.web_port,    // Imaging
        address, app_config.web_port,    // Media
        address, app_config.web_port);   // PTZ
}

void onvif_respond_deviceinfo(char *response, int *respLen) {
    if (!response || !respLen) return;

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        deviceinfoxml,
        "OpenIPC", "IP Camera", "1.0", "To be replaced", chip);
}

void onvif_respond_mediaprofiles(char *response, int *respLen) {
    if (!response || !respLen) return;

    char profile[4096];
    char profileCnt = 0;
    int profileLen = 0;

    if (app_config.mp4_enable) {
        profileLen += sprintf(&profile[profileLen], mediaprofilexml,
            "MainStream", "profile_1",
            profileCnt + 1, profileCnt + 1,
            app_config.mp4_height, app_config.mp4_width,
            profileCnt + 1, profileCnt + 1,
            app_config.mp4_codecH265 ? "H265" : "H264",
            app_config.mp4_width, app_config.mp4_height,
            app_config.mp4_fps, app_config.mp4_bitrate);
        profileCnt++;
    }

    if (app_config.mjpeg_enable) {
        profileLen += sprintf(&profile[profileLen], mediaprofilexml,
            "SubStream", "profile_2",
            profileCnt + 1, profileCnt + 1,
            app_config.mjpeg_height, app_config.mjpeg_width,
            profileCnt + 1, profileCnt + 1,
            "JPEG", app_config.mjpeg_width, app_config.mjpeg_height,
            app_config.mjpeg_fps, app_config.mjpeg_bitrate);
        profileCnt++;
    }

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        mediaprofilesxml,
        profile);
}

/* The ONVIF generic fault for an operation this device does not offer, so
   that a client learns it as a SOAP fault and not as a page it cannot parse;
   for a service the device does not have at all, with ter:NoSuchService */
void onvif_respond_not_implemented(char *response, int *respLen, bool service) {
    if (!response || !respLen) return;

    int maxLen = *respLen;
    *respLen = snprintf(response, maxLen, "%s", onvifnotimpl);
    if (*respLen < maxLen)
        *respLen += snprintf(response + *respLen, maxLen - *respLen, notimplementedxml,
            service ? "" :
            "\n          <SOAP-ENV:Subcode>"
            "\n            <SOAP-ENV:Value>ter:NoSuchService</SOAP-ENV:Value>"
            "\n          </SOAP-ENV:Subcode>");
    if (*respLen >= maxLen) *respLen = maxLen - 1;
}

void onvif_respond_snapshot(char *response, int *respLen) {
    if (!response || !respLen) return;

    char snapshot_url[256];
    char address[INET_ADDRSTRLEN];
    network_address(address);

    /* Never with credentials in it. /onvif answers before the web UI's own
       auth check, and ONVIF auth is a separate setting that defaults off, so
       the web admin's user:password in this URI went to anyone who asked --
       and unlocked the whole /api. A client authenticates to the URI it is
       given, as it does for every other camera. */
    snprintf(snapshot_url, sizeof(snapshot_url), "http://%s:%d/image.jpg",
        address, app_config.web_port);

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        snapshotxml,
        snapshot_url);
}

void onvif_respond_stream(char *response, int *respLen) {
    if (!response || !respLen) return;

    char stream_url[256];
    char address[INET_ADDRSTRLEN];
    network_address(address);

    /* Without the RTSP credentials, for the same reason as the snapshot URI. */
    snprintf(stream_url, sizeof(stream_url), "rtsp://%s:%d/",
        address, app_config.rtsp_port);

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        streamxml,
        stream_url);
}

void onvif_respond_systemtime(char *response, int *respLen) {
    if (!response || !respLen) return;

    time_t now;
    struct tm *tm_info;

    time(&now);
    tm_info = gmtime(&now);

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        systemtimexml,
        tm_info->tm_hour, tm_info->tm_min, tm_info->tm_sec,
        tm_info->tm_year + 1900, tm_info->tm_mon + 1, tm_info->tm_mday);
}

void onvif_respond_videosources(char *response, int *respLen) {
    if (!response || !respLen) return;

    int width = app_config.mp4_enable ?
        app_config.mp4_width : app_config.mjpeg_width;
    int height = app_config.mp4_enable ?
        app_config.mp4_height : app_config.mjpeg_height;
    int framerate = app_config.mp4_enable ?
        app_config.mp4_fps : app_config.mjpeg_fps;

    int maxLen = *respLen;
    int headerLen = strlen(onvifgood);
    memcpy(response, onvifgood, headerLen);
    *respLen = headerLen;

    *respLen += snprintf(response + headerLen, maxLen - headerLen,
        videosourcesxml,
        framerate, width, height);
}