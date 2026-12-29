#pragma once
#include <stddef.h>

// Serial and host harness share the same commands and JSON response.
int heuge_command(int argc, char **argv);
int heuge_predict(const char *name, const char *hex, double *value, double *margin);
void heuge_register(void);
