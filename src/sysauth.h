#pragma once

// 1 when a Basic credential is for <user> and matches that account in
// /etc/shadow; <peer> is the client IPv4 address, used to throttle failures
int sysauth_check_basic(const char *b64, const char *user, unsigned int peer);
