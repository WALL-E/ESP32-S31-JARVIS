#pragma once

/* Small header-only helpers shared across modules. Keep this file free of
 * ESP-IDF / FreeRTOS dependencies so it can be reused anywhere. */

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

static inline int clamp_int(int value, int lo, int hi)
{
    if (value < lo) {
        return lo;
    }
    if (value > hi) {
        return hi;
    }
    return value;
}

/* True when any keyword from kws[0..n-1] appears in text. */
static inline bool str_contains_any(const char *text, const char *const *kws, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (strstr(text, kws[i]) != NULL) {
            return true;
        }
    }
    return false;
}
