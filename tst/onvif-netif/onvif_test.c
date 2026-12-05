#include "check.h"
#include "onvif.h"

#include <arpa/inet.h>
#include <net/if_arp.h>
#include <netpacket/packet.h>
#include <sys/stat.h>

volatile char graceful = 0, keepRunning = 1;
char chip[16] = "TEST";
struct AppConfig app_config;
NetInfo netinfo;

void network_address(char *address) { strcpy(address, "192.0.2.10"); }

extern const char *onvif_dhcp_pidfile, *onvif_proc_root, *onvif_sysfs_net;

/* A getifaddrs() list built by hand. The names do not exist on the test
   host, so nothing comes from the host's own interfaces. */
#define MAX_NODES 64
static struct ifaddrs nodes[MAX_NODES];
static struct sockaddr_ll lls[MAX_NODES];
static struct sockaddr_in ins[MAX_NODES], masks[MAX_NODES];
static int used;

static void link_node(struct ifaddrs *n) {
    if (used) nodes[used - 1].ifa_next = n;
    n->ifa_next = NULL;
    used++;
}

static void add_packet(const char *name, unsigned flags, unsigned short hatype,
    const unsigned char *mac, int index) {
    struct ifaddrs *n = &nodes[used];
    struct sockaddr_ll *ll = &lls[used];
    memset(ll, 0, sizeof(*ll));
    ll->sll_family = AF_PACKET;
    ll->sll_hatype = hatype;
    ll->sll_halen = 6;
    ll->sll_ifindex = index;
    memcpy(ll->sll_addr, mac, 6);
    memset(n, 0, sizeof(*n));
    n->ifa_name = (char *)name;
    n->ifa_flags = flags;
    n->ifa_addr = (struct sockaddr *)ll;
    link_node(n);
}

static void add_inet(const char *name, unsigned flags, const char *addr,
    const char *mask) {
    struct ifaddrs *n = &nodes[used];
    memset(&ins[used], 0, sizeof(ins[used]));
    ins[used].sin_family = AF_INET;
    inet_pton(AF_INET, addr, &ins[used].sin_addr);
    memset(&masks[used], 0, sizeof(masks[used]));
    masks[used].sin_family = AF_INET;
    inet_pton(AF_INET, mask, &masks[used].sin_addr);
    memset(n, 0, sizeof(*n));
    n->ifa_name = (char *)name;
    n->ifa_flags = flags;
    n->ifa_addr = (struct sockaddr *)&ins[used];
    n->ifa_netmask = (struct sockaddr *)&masks[used];
    link_node(n);
}

/* The nodes of one interface, as a list by themselves */
static struct ifaddrs *only(const char *name) {
    struct ifaddrs *first = NULL, *last = NULL;
    for (int j = 0; j < used; j++) {
        if (strcmp(nodes[j].ifa_name, name)) continue;
        if (last) last->ifa_next = &nodes[j];
        else first = &nodes[j];
        last = &nodes[j];
    }
    if (last) last->ifa_next = NULL;
    return first;
}

static char root[64];

static void write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) { fwrite(data, 1, len, f); fclose(f); }
}

/* A physical interface: a device link in the fake sysfs */
static void physical(const char *name) {
    char path[160];
    snprintf(path, sizeof(path), "%s/sys/%s", root, name);
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/sys/%s/device", root, name);
    write_file(path, "", 0);
}

/* A pid file for the interface, naming a process with this comm and argv
   (no comm: the process is gone) */
static void dhcp_client(const char *name, int pid, const char *comm,
    const char *cmdline, size_t cmdlen) {
    char path[160], buf[16];
    snprintf(path, sizeof(path), "%s/run/udhcpc.%s.pid", root, name);
    snprintf(buf, sizeof(buf), "%d\n", pid);
    write_file(path, buf, strlen(buf));
    if (!comm) return;
    snprintf(path, sizeof(path), "%s/proc/%d", root, pid);
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/proc/%d/comm", root, pid);
    write_file(path, comm, strlen(comm));
    snprintf(path, sizeof(path), "%s/proc/%d/cmdline", root, pid);
    write_file(path, cmdline, cmdlen);
}

#define ARGV(s) s, sizeof(s)

static int find(const OnvifNetIf *f, int count, const char *name) {
    for (int i = 0; i < count; i++)
        if (!strcmp(f[i].name, name)) return i;
    return -1;
}

/* Whether the collected interface `name` is known to be on DHCP */
static int dhcp_of(const char *name) {
    OnvifNetIf one;
    if (onvif_collect_netifs(only(name), &one, 1) != 1) return -1;
    return one.dhcp;
}

static const unsigned char macA[6] = {0x02, 0x00, 0x5e, 0x10, 0x20, 0x31};
static const unsigned char macB[6] = {0x02, 0x00, 0x5e, 0x10, 0x20, 0x32};
static const unsigned char macC[6] = {0x02, 0x00, 0x5e, 0x10, 0x20, 0x33};
static const unsigned char macZero[6] = {0};

int main(void) {
    OnvifNetIf found[ONVIF_NETIF_MAX];
    char path[160], pidfmt[96], sysdir[96], procdir[96];
    int count;
    unsigned up = IFF_UP | IFF_RUNNING;

    strcpy(root, "/tmp/onvif-netif-XXXXXX");
    CHECK(mkdtemp(root) != NULL);
    snprintf(sysdir, sizeof(sysdir), "%s/sys", root);
    snprintf(procdir, sizeof(procdir), "%s/proc", root);
    snprintf(path, sizeof(path), "%s/run", root);
    mkdir(sysdir, 0700); mkdir(procdir, 0700); mkdir(path, 0700);
    snprintf(pidfmt, sizeof(pidfmt), "%s/run/udhcpc.%%s.pid", root);
    onvif_dhcp_pidfile = pidfmt;
    onvif_proc_root = procdir;
    onvif_sysfs_net = sysdir;

    const char *phys[] = {"tsteth9", "tstwl9", "tstdown9", "tstzero9", "tstusb9",
        "tststale9", "tstsleep9", "tstother9", "tstshort9", "tstlong9"};
    for (unsigned i = 0; i < sizeof(phys) / sizeof(*phys); i++)
        physical(phys[i]);

    /* ---- which interfaces, in which order ---- */

    /* Loopback, a wired interface, a Wi-Fi interface, one that is down, one
       with an all-zero address, a bridge (virtual: no device link), a tunnel
       without a hardware address and an unsafe name. The list is not in
       interface index order. */
    used = 0;
    add_packet("tstlo", up | IFF_LOOPBACK, ARPHRD_LOOPBACK, macZero, 1);
    add_inet("tstlo", up | IFF_LOOPBACK, "127.0.0.1", "255.0.0.0");
    add_packet("tstwl9", up, ARPHRD_ETHER, macB, 3);
    add_packet("tsteth9", up, ARPHRD_ETHER, macA, 2);
    add_packet("tstdown9", 0, ARPHRD_ETHER, macC, 4);
    add_packet("tstzero9", up, ARPHRD_ETHER, macZero, 5);
    add_packet("tstbr9", up, ARPHRD_ETHER, macA, 6);
    add_packet("bad<name", up, ARPHRD_ETHER, macA, 7);
    add_inet("tsteth9", up, "192.0.2.10", "255.255.255.0");
    add_inet("tsteth9", up, "198.51.100.1", "255.255.0.0");
    add_inet("tstwl9", up, "203.0.113.7", "255.255.255.128");
    add_inet("tstbr9", up, "192.0.2.99", "255.255.255.0");
    add_inet("tsttun9", up | IFF_POINTOPOINT, "10.8.0.2", "255.255.255.255");
    int base = used;

    count = onvif_collect_netifs(nodes, found, ONVIF_NETIF_MAX);
    CHECK(count == 3);
    if (count == 3) {
        /* In interface index order, whatever the order of the list */
        CHECK(!strcmp(found[0].name, "tsteth9") && found[0].index == 2);
        CHECK(!strcmp(found[1].name, "tstwl9") && found[1].index == 3);
        CHECK(!strcmp(found[2].name, "tstdown9") && found[2].index == 4);

        CHECK(found[0].enabled && !memcmp(found[0].mac, macA, 6));
        /* The first address of an interface, with its prefix */
        CHECK(!strcmp(found[0].ipaddr, "192.0.2.10") && found[0].prefix == 24);
        CHECK(!strcmp(found[1].ipaddr, "203.0.113.7") && found[1].prefix == 25);
        CHECK(!found[2].enabled && !*found[2].ipaddr);
        /* No MTU for an interface the system does not have */
        CHECK(found[0].mtu == 0);
    }
    /* Left out: loopback, the bridge, the tunnel, the zero address, the name */
    CHECK(find(found, count, "tstbr9") < 0 && find(found, count, "tsttun9") < 0);
    CHECK(find(found, count, "tstzero9") < 0 && find(found, count, "tstlo") < 0);

    /* Without sysfs there is no telling virtual from physical: none left out */
    onvif_sysfs_net = "/nonexistent-sysfs";
    count = onvif_collect_netifs(nodes, found, ONVIF_NETIF_MAX);
    CHECK(count == 4 && find(found, count, "tstbr9") == 3);
    onvif_sysfs_net = sysdir;

    /* At most as many as asked for: those with the lowest interface indexes */
    count = onvif_collect_netifs(nodes, found, 2);
    CHECK(count == 2 && !strcmp(found[0].name, "tsteth9") &&
        !strcmp(found[1].name, "tstwl9"));
    count = onvif_collect_netifs(nodes, found, 1);
    CHECK(count == 1 && !strcmp(found[0].name, "tsteth9"));
    CHECK(onvif_collect_netifs(nodes, found, 0) == 0);
    CHECK(onvif_collect_netifs(NULL, found, ONVIF_NETIF_MAX) == 0);
    CHECK(used == base);

    /* Interfaces that are left out, listed first, do not crowd out one that
       is reported */
    used = 0;
    /* more of them than the collector's 16-entry table */
    static char names[20][IFNAMSIZ];
    for (int i = 0; i < 20; i++) {
        snprintf(names[i], sizeof(names[i]), "tsttap%u", (unsigned)i % 100);
        add_packet(names[i], up, ARPHRD_ETHER, macB, 10 + i);
        add_inet(names[i], up, "10.8.0.2", "255.255.255.0");
    }
    add_packet("tstusb9", up, ARPHRD_ETHER, macC, 30);
    CHECK(used <= MAX_NODES);
    count = onvif_collect_netifs(nodes, found, ONVIF_NETIF_MAX);
    CHECK(count == 1 && !strcmp(found[0].name, "tstusb9"));

    /* ---- whether the address is known to come from DHCP ---- */

    used = 0;
    const char *dhcpIfs[] = {"tsteth9", "tstwl9", "tststale9", "tstsleep9",
        "tstother9", "tstshort9", "tstlong9"};
    for (unsigned i = 0; i < sizeof(dhcpIfs) / sizeof(*dhcpIfs); i++) {
        add_packet(dhcpIfs[i], up, ARPHRD_ETHER, macA, 40 + i);
        add_inet(dhcpIfs[i], up, "192.0.2.20", "255.255.255.0");
    }
    /* tsteth9: no pid file (static, or a client that never ran) */
    /* tstwl9: a client running for it, as ifupdown starts it */
    dhcp_client("tstwl9", 4242, "udhcpc\n",
        ARGV("udhcpc\0-R\0-b\0-p\0/var/run/udhcpc.tstwl9.pid\0-i\0tstwl9"));
    /* tststale9: the client has gone, its pid file stayed */
    dhcp_client("tststale9", 4343, NULL, NULL, 0);
    /* tstsleep9: the pid now belongs to another program */
    dhcp_client("tstsleep9", 4444, "sleep\n", ARGV("sleep\0-i\0tstsleep9"));
    /* tstother9: the pid is a client for another interface */
    dhcp_client("tstother9", 4545, "udhcpc\n", ARGV("udhcpc\0-i\0tsteth9"));
    /* the other spellings of the option */
    dhcp_client("tstshort9", 4646, "udhcpc\n", ARGV("udhcpc\0-itstshort9"));
    dhcp_client("tstlong9", 4747, "udhcpc\n", ARGV("udhcpc\0--interface=tstlong9"));

    CHECK(dhcp_of("tsteth9") == 0);
    CHECK(dhcp_of("tstwl9") == 1);
    CHECK(dhcp_of("tststale9") == 0);
    CHECK(dhcp_of("tstsleep9") == 0);
    CHECK(dhcp_of("tstother9") == 0);
    CHECK(dhcp_of("tstshort9") == 1);
    CHECK(dhcp_of("tstlong9") == 1);

    /* ---- the elements ---- */

    OnvifNetIf show[3];
    CHECK(onvif_collect_netifs(only("tsteth9"), &show[0], 1) == 1);
    CHECK(onvif_collect_netifs(only("tstwl9"), &show[1], 1) == 1);
    show[0].mtu = 1500;                    /* address of unknown origin */
    show[2] = show[1];                     /* DHCP running, no lease yet */
    strcpy(show[2].name, "tstnolease9");
    show[2].ipaddr[0] = '\0';
    show[2].enabled = false;

    char xml[4096];
    int len = onvif_netifs_xml(show, 3, xml, sizeof(xml));
    CHECK(len > 0 && len == (int)strlen(xml));
    CHECK(strstr(xml, "<tds:NetworkInterfaces token=\"tsteth9\">") != NULL);
    CHECK(strstr(xml, "<tt:HwAddress>02:00:5e:10:20:31</tt:HwAddress>") != NULL);
    CHECK(strstr(xml, "<tt:MTU>1500</tt:MTU>") != NULL);
    char *eth = strstr(xml, "token=\"tsteth9\""), *wl = strstr(xml, "token=\"tstwl9\""),
        *nolease = strstr(xml, "token=\"tstnolease9\"");
    CHECK(eth && wl && nolease && eth < wl && wl < nolease);
    if (eth && wl && nolease) {
        /* An address whose origin is not known is reported as neither */
        char tmp = *wl; *wl = '\0';
        CHECK(strstr(eth, "<tt:IPv4>") == NULL && strstr(eth, "<tt:Manual>") == NULL);
        *wl = tmp;
        tmp = *nolease; *nolease = '\0';
        CHECK(strstr(wl, "<tt:IPv4>\n          <tt:Enabled>true</tt:Enabled>") != NULL);
        CHECK(strstr(wl, "<tt:FromDHCP>\n              <tt:Address>192.0.2.20</tt:Address>"
            "\n              <tt:PrefixLength>24</tt:PrefixLength>") != NULL);
        CHECK(strstr(wl, "<tt:DHCP>true</tt:DHCP>") != NULL);
        CHECK(strstr(wl, "<tt:MTU>") == NULL);
        *nolease = tmp;
        CHECK(strstr(nolease, "<tt:Enabled>false</tt:Enabled>") != NULL);
        CHECK(strstr(nolease, "<tt:Config>\n            <tt:DHCP>true</tt:DHCP>") != NULL);
        CHECK(strstr(nolease, "<tt:FromDHCP>") == NULL);
    }

    /* Elements that do not fit are not cut off */
    char small[200];
    CHECK(onvif_netifs_xml(show, 3, small, sizeof(small)) == -1);
    CHECK(small[0] == '\0');
    CHECK(onvif_netifs_xml(show, 0, small, sizeof(small)) == 0);
    /* The most the device reports, with the longest values, fits its buffer */
    OnvifNetIf most[ONVIF_NETIF_MAX];
    for (int i = 0; i < ONVIF_NETIF_MAX; i++) {
        most[i] = show[1];
        most[i].mtu = 65535;
        /* The longest name an interface can have */
        memcpy(most[i].name, "abcdefghijklmn0", IFNAMSIZ);
        most[i].name[IFNAMSIZ - 2] = '0' + i % 10;
        strcpy(most[i].ipaddr, "255.255.255.255");
        most[i].prefix = 32;
    }
    char body[4096];
    CHECK(onvif_netifs_xml(most, ONVIF_NETIF_MAX, body, sizeof(body)) > 0);

    /* ---- the whole response, from this host's own interfaces ---- */

    onvif_dhcp_pidfile = "/var/run/udhcpc.%s.pid";
    onvif_proc_root = "/proc";
    onvif_sysfs_net = "/sys/class/net";
    char response[8192];
    int respLen = sizeof(response);
    onvif_respond_networkinterfaces(response, &respLen);
    CHECK(respLen > 0 && respLen < (int)sizeof(response));
    CHECK(!strncmp(response, "HTTP/1.1 200 OK\r\n", 17));
    CHECK(strstr(response, "application/soap+xml") != NULL);
    CHECK(strstr(response, "<tds:GetNetworkInterfacesResponse>") != NULL);
    CHECK(strstr(response, "</SOAP-ENV:Envelope>") != NULL);
    CHECK(strstr(response, "token=\"lo\"") == NULL);

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
    CHECK(system(cmd) == 0);
    CHECK_DONE();
}
