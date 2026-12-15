// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "profiles.h"
#include <cstring>

namespace pxa_wifi {
inline int HexDigit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

// Decode in place, reject embedded NULs and truncated escape sequences.
inline bool DecodeField(char* field) {
    char* dst = field;
    while (*field) {
        if (*field == '%') {
            int hi = HexDigit(field[1]);
            if (hi < 0)
                return false;
            int lo = HexDigit(field[2]);
            if (lo < 0 || !(hi || lo))
                return false;
            *dst++ = static_cast<char>((hi << 4) | lo);
            field += 3;
        } else {
            *dst++ = *field == '+' ? ' ' : *field;
            ++field;
        }
    }
    *dst = 0;
    return true;
}
inline bool ParseForm(char* data, size_t length, const char* token, Credentials& out) {
    if (memchr(data, 0, length) || strncmp(data, "token=", 6))
        return false;
    char* name = strchr(data, '&');
    if (!name)
        return false;
    *name++ = 0;
    if (strcmp(data + 6, token) || strncmp(name, "ssid=", 5))
        return false;
    name += 5;
    char* password = strchr(name, '&');
    if (!password)
        return false;
    *password++ = 0;
    if (strncmp(password, "password=", 9) || strchr(password, '&'))
        return false;
    password += 9;
    return DecodeField(name) && DecodeField(password) && out.Assign(name, password);
}
} // namespace pxa_wifi
