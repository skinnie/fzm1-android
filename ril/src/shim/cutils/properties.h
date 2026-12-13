/* minimal libcutils property API (links against the device libcutils.so) */
#pragma once
#include <sys/cdefs.h>
#include <sys/system_properties.h>  /* PROP_VALUE_MAX */
#define PROPERTY_VALUE_MAX PROP_VALUE_MAX
__BEGIN_DECLS
int property_get(const char *key, char *value, const char *default_value);
int property_set(const char *key, const char *value);
__END_DECLS
