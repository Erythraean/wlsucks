#ifndef WLS_UTIL_H
#define WLS_UTIL_H

#include "wls.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>

#define EXPORT __attribute__((visibility("default")))

#define ARRAY_LENGTH(array) (sizeof(array) / sizeof((array)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

static inline void
wls_destroy_resource(struct wl_client *client, struct wl_resource *resource)
{
(void)client;
wl_resource_destroy(resource);
}

static inline void
wls_unlink_resource(struct wl_resource *resource)
{
wl_list_remove(wl_resource_get_link(resource));
}

#endif
