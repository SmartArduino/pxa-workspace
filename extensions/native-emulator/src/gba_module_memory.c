// SPDX-License-Identifier: Apache-2.0
#include <stddef.h>

int memcmp(const void *left, const void *right, size_t size) {
    const unsigned char *a = left;
    const unsigned char *b = right;
    for (size_t i = 0; i < size; ++i) {
        if (a[i] != b[i]) return (int)a[i] - b[i];
    }
    return 0;
}
