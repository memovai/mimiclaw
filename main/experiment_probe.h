#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "sdkconfig.h"
#ifdef CONFIG_MIMI_BENCHMARK
int dr_mode(void);
void dr_set_mode(int mode);
/* Coverage experiment: 0 = frozen output, 1 = append coverage marker on partial results. */
int coverage_mode(void);
bool dr_tool_allowed(const char *name);
void resource_begin(const char *name);
void resource_mark(const char *phase);
void resource_end(int status);
void experiment_register_cli(void);
#else
static inline int dr_mode(void) { return 0; }
static inline int coverage_mode(void) { return 0; }
static inline bool dr_tool_allowed(const char *name) { (void)name; return true; }
static inline void resource_begin(const char *name) { (void)name; }
static inline void resource_mark(const char *phase) { (void)phase; }
static inline void resource_end(int status) { (void)status; }
static inline void experiment_register_cli(void) {}
#endif
