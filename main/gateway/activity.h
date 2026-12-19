#pragma once

#include "mimi_config.h"

/* The activity interface deliberately accepts no message or user data. */
typedef enum {
    ACTIVITY_IDLE,
    ACTIVITY_CONTEXT,
    ACTIVITY_MODEL,
    ACTIVITY_TOOL,
    ACTIVITY_REPLY
} activity_stage_t;

#if MIMI_BENCHMARK_ENABLED
static inline void activity_mark(activity_stage_t stage) { (void)stage; }
#else
#include "esp_http_server.h"
void activity_mark(activity_stage_t stage);
esp_err_t activity_register(httpd_handle_t server);
#endif
