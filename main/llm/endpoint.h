#pragma once
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "mimi_config.h"

typedef struct {
    char host[80], authority[86], path[160], url[160];
    unsigned port;
} llm_endpoint_t;

static inline bool llm_valid_provider(const char *name)
{
    return name && (!strcmp(name, "openai") || !strcmp(name, "anthropic") || !strcmp(name, "gemini"));
}

static inline bool llm_valid_field(const char *value, size_t capacity)
{
    if (!value || !*value || strlen(value) >= capacity) return false;
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p)
        if (*p <= 32 || *p == 127) return false;
    return true;
}

// Both HTTP clients consume this one canonical Chat Completions endpoint.
// No credentials, query strings or fragments in the stored or displayed URL.
static inline bool llm_parse_endpoint(const char *url, llm_endpoint_t *out)
{
    llm_endpoint_t ep = {.port = 443};
    if (!llm_valid_field(url, sizeof(ep.url)) || strncmp(url, "https://", 8) ||
        strpbrk(url, "@?#\\")) return false;
    const char *host = url + 8;
    size_t n = strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-");
    if (!n || n >= sizeof(ep.host) || host[0] == '.' || host[n-1] == '.') return false;
    memcpy(ep.host, host, n);
    if (strstr(ep.host, "..")) return false;
    const char *path = host + n;
    if (*path == ':') {
        const char *digits = ++path;
        path += strspn(path, "0123456789");
        if (path == digits || path - digits > 5) return false;
        ep.port = (unsigned)strtoul(digits, NULL, 10);
        if (!ep.port || ep.port > 65535) return false;
    }
    if (*path && *path != '/') return false;
    memcpy(ep.authority, host, (size_t)(path - host));
    size_t len = strlen(path);
    while (len && path[len-1] == '/') --len;
    const char *suffix = !len ? "/v1/chat/completions" :
        len >= 3 && !memcmp(path + len - 3, "/v1", 3) ? "/chat/completions" : "";
    int count = snprintf(ep.path, sizeof(ep.path), "%.*s%s", (int)len, path, suffix);
    if (count < 0 || (size_t)count >= sizeof(ep.path)) return false;
    count = snprintf(ep.url, sizeof(ep.url), "https://%s%s", ep.authority, ep.path);
    if (count < 0 || (size_t)count >= sizeof(ep.url)) return false;
    *out = ep;
    return true;
}
