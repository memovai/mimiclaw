#pragma once
#include <stddef.h>

// Serial and host harness share the same commands and JSON response.
int heuge_command(int argc, char **argv);
int heuge_predict(const char *name, const char *hex, double *value, double *margin);
void heuge_register(void);

typedef struct {
    char params[5];
    int correct, total;
} heuge_fit_t;

// 1 for a validated threshold, 0 for invalid samples, -1 for no fit.
int heuge_fit(const char *train, const char *valid, heuge_fit_t *out);

#define HEUGE_PARAMS 918
int heuge_unpack(const char *hex, unsigned char *params);
