#pragma once
#include "tools/tool_registry.h"

/* Streaming on-device data-processing tools (CSV stats/select, log grep, wc).
 * Each tool scans a SPIFFS file one line at a time with bounded memory (the
 * tau_db streaming pattern generalized to arbitrary line files) and returns a
 * small answer, so large files never cross the radio and never overflow the
 * tool-output buffer. Returns a static array of tool definitions to register. */
const mimi_tool_t *dataproc_tools(int *count);
