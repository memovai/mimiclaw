#pragma once
#include <stddef.h>
#include <stdbool.h>

// Only the local console dispatches lifecycle commands. Agent and HTTP
// callers can propose a candidate and read the current model.
void heuge_restore(void);
bool heuge_active(char params[7]);
int heuge_build(const char *train, const char *valid, char *out, size_t size);
int heuge_owner(int argc, char **argv);
int heuge_observe(const char *task, const char *sample, char *out, size_t size);
