#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "sysauth.h"

/* uClibc only declares it with _GNU_SOURCE; it is the null handle everywhere */
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void *)0)
#endif

/*
 * System-account login: with the configured password set to "@system", a
 * "Basic" credential for the configured user is checked against that user's
 * entry in /etc/shadow (the SSH login), so no password has to be kept in the
 * config. Locked, passwordless, expired and inactive accounts are refused.
 *
 * Called from the HTTP and RTSP threads alike, so the cache and crypt() (not
 * reentrant) are kept under one lock. The shadow entry is read on every
 * request; the last good credential skips crypt() for a few minutes, and only
 * while the stored hash is unchanged, so a password change takes effect at
 * once. After a failure, the same client address is refused for a second
 * without checking, instead of sleeping in the caller's server loop; other
 * clients are not affected.
 */
#define SYSAUTH_CACHE_S 300
#define SYSAUTH_PEERS   16

static pthread_mutex_t authMtx = PTHREAD_MUTEX_INITIALIZER;
static char okCred[160], okHash[160];
static time_t okAt;
static struct { unsigned int addr; time_t at; } failPeer[SYSAUTH_PEERS];

static time_t sysauth_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static int sysauth_peer_blocked(unsigned int peer, time_t now) {
    for (int i = 0; i < SYSAUTH_PEERS; i++)
        if (failPeer[i].at && failPeer[i].addr == peer && now - failPeer[i].at < 1)
            return 1;
    return 0;
}

static void sysauth_peer_failed(unsigned int peer, time_t now) {
    int slot = 0;
    for (int i = 0; i < SYSAUTH_PEERS; i++) {
        if (failPeer[i].at && failPeer[i].addr == peer) { slot = i; break; }
        if (failPeer[i].at < failPeer[slot].at) slot = i;
    }
    failPeer[slot].addr = peer;
    failPeer[slot].at = now;
}

/* shadow(5) day fields: days since the epoch, -1 when empty */
static long sysauth_days(char **field, int count, int i) {
    return i < count && *field[i] ? atol(field[i]) : -1;
}

/* Copies the usable password hash of <user> into <hash>; 0 when the account
   is missing, locked, has no password, or is expired or inactive. */
static int sysauth_shadow_hash(const char *user, char *hash, size_t size) {
    char line[256], *field[9];
    int count = 0, ok = 0;
    FILE *sh = fopen("/etc/shadow", "r");
    if (!sh) return 0;
    while (fgets(line, sizeof(line), sh)) {
        char *p = line;
        line[strcspn(line, "\r\n")] = 0;
        count = 0;
        field[count++] = p;
        while (count < 9 && (p = strchr(p, ':'))) { *p++ = 0; field[count++] = p; }
        if (count >= 2 && !strcmp(field[0], user)) { ok = 1; break; }
    }
    fclose(sh);
    if (!ok) return 0;

    char *pw = field[1];
    size_t len = strlen(pw);
    long today = (long)(time(NULL) / 86400);
    long lastchg = sysauth_days(field, count, 2), maxage = sysauth_days(field, count, 4),
        inact = sysauth_days(field, count, 6), expire = sysauth_days(field, count, 7);

    if (len < 4 || len >= size || pw[0] == '!' || pw[0] == '*') ok = 0;
    else if (expire >= 0 && today >= expire) ok = 0;
    else if (lastchg > 0 && maxage >= 0 && inact >= 0 && today >= lastchg + maxage + inact) ok = 0;
    if (ok) strcpy(hash, pw);
    memset(line, 0, sizeof(line));
    return ok;
}

static int sysauth_check_locked(const char *b64, const char *user, unsigned int peer) {
    static char *(*cryptFn)(const char*, const char*);
    char raw[128], cred[160], hash[160];
    unsigned int n = 0, bits = 0, acc = 0, len = 0;
    time_t now = sysauth_now();
    int ok = 0;

    if (!user || !*user) return 0;
    while (b64[len] && b64[len] != '\r' && b64[len] != '\n' && b64[len] != ' ' && len < sizeof(cred) - 1)
        { cred[len] = b64[len]; len++; }
    cred[len] = 0;
    if (!len) return 0;
    if (sysauth_peer_blocked(peer, now)) return 0;

    for (unsigned int i = 0; i < len && cred[i] != '=' && n < sizeof(raw) - 1; i++) {
        char c = cred[i];
        int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 :
            c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (v < 0) goto done;
        acc = acc << 6 | v; bits += 6;
        if (bits >= 8) { bits -= 8; raw[n++] = acc >> bits & 0xFF; }
    }
    raw[n] = 0;
    char *pass = strchr(raw, ':');
    if (!pass) goto done;
    *pass++ = 0;
    if (strcmp(raw, user)) goto done;
    if (!sysauth_shadow_hash(user, hash, sizeof(hash))) goto done;

    if (*okCred && now - okAt < SYSAUTH_CACHE_S &&
        !strcmp(cred, okCred) && !strcmp(hash, okHash)) {
        ok = 1;
        goto done;
    }

    if (!cryptFn) {
        void *lib = dlopen("libcrypt.so.1", RTLD_NOW);
        cryptFn = dlsym(lib ? lib : RTLD_DEFAULT, "crypt");
        if (!cryptFn) goto done;
    }
    char *calc = cryptFn(pass, hash);
    ok = calc && !strcmp(calc, hash);
    if (ok) {
        strcpy(okCred, cred);
        strcpy(okHash, hash);
        okAt = now;
    }

done:
    memset(raw, 0, sizeof(raw));
    memset(hash, 0, sizeof(hash));
    if (!ok) sysauth_peer_failed(peer, now);
    return ok;
}

int sysauth_check_basic(const char *b64, const char *user, unsigned int peer) {
    pthread_mutex_lock(&authMtx);
    int ok = sysauth_check_locked(b64, user, peer);
    pthread_mutex_unlock(&authMtx);
    return ok;
}
