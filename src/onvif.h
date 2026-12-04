#pragma once

#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>

#include "app_config.h"
#include "network.h"

/* One interface as GetNetworkInterfaces reports it */
typedef struct {
    char name[IFNAMSIZ];
    bool enabled, dhcp;
    int index;
    unsigned char mac[6];
    int mtu;
    char ipaddr[INET_ADDRSTRLEN];
    int prefix;
} OnvifNetIf;

#define ONVIF_NETIF_MAX 4

int start_onvif(void);
void stop_onvif(void);

void *onvif_thread();

char* onvif_extract_soap_action(const char* soap_data);
bool onvif_is_preauth_action(const char *action);
bool onvif_validate_soap_auth(const char *soap_data);

void onvif_respond_capabilities(char *response, int *respLen);
void onvif_respond_deviceinfo(char *response, int *respLen);
void onvif_respond_mediaprofiles(char *response, int *respLen);
int onvif_collect_netifs(struct ifaddrs *list, OnvifNetIf *netifs, int max);
int onvif_netifs_xml(const OnvifNetIf *netifs, int count, char *buf, int size);
void onvif_respond_networkinterfaces(char *response, int *respLen);
void onvif_respond_not_implemented(char *response, int *respLen, bool service);
void onvif_respond_snapshot(char *response, int *respLen);
void onvif_respond_stream(char *response, int *respLen);
void onvif_respond_systemtime(char *response, int *respLen);
void onvif_respond_videosources(char *response, int *respLen);