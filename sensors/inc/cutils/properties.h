/* shim: libcutils' property_get on top of the NDK's __system_property_get (no libcutils dependency) */
#pragma once
#include <string.h>
#include <sys/system_properties.h>
#define PROPERTY_KEY_MAX 32
#define PROPERTY_VALUE_MAX 92
static inline int property_get(const char *key, char *value, const char *default_value) {
    int len = __system_property_get(key, value);
    if (len > 0) return len;
    if (default_value) {
        len = (int)strlen(default_value);
        if (len >= PROPERTY_VALUE_MAX) len = PROPERTY_VALUE_MAX - 1;
        memcpy(value, default_value, len);
    } else
        len = 0;
    value[len] = 0;
    return len;
}
