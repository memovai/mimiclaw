#include "heuge.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int byte_at(const char *hex)
{
    int a = nibble(hex[0]), b = nibble(hex[1]);
    return a < 0 || b < 0 ? -1 : 16*a + b;
}

// Each sample is a uint8 value and a binary label, both hex-encoded.
// At most 256 observations per split. No validation samples enter the fit.
static int histogram(const char *data, uint16_t bins[2][256], int count[2])
{
    size_t n = strlen(data);
    if (!n || n % 4 || n > 1024) return 0;
    for (size_t i = 0; i < n; i += 4) {
        int x = byte_at(data+i), y = byte_at(data+i+2);
        if (x < 0 || y < 0 || y > 1) return 0;
        count[y]++;
        bins[y][x]++;
    }
    return count[0] && count[1];
}

int heuge_fit(const char *train, const char *valid, heuge_fit_t *out)
{
    uint16_t bins[2][256] = {0};
    int n[2] = {0};
    if (!histogram(train, bins, n)) return 0;
    // Maximize balanced accuracy in integer units. On ties prefer the
    // boundary farthest from observed data, then the first cut.
    int best = -1, distance = -1, cut = 0, invert = 0;
    int low[2] = {0}, left = -1, right = 0;
    for (int k = 1; k <= 255; k++) {
        low[0] += bins[0][k-1];
        low[1] += bins[1][k-1];
        if (bins[0][k-1] || bins[1][k-1]) left = k-1;
        if (right < k) right = k;
        while (right < 256 && !bins[0][right] && !bins[1][right]) right++;
        if (left < 0 || right >= 256) continue;
        int gap = k-left < right-k+1 ? k-left : right-k+1;
        int score = low[0]*n[1] + (n[1]-low[1])*n[0];
        int reverse = 2*n[0]*n[1] - score;
        int winner = score > reverse ? score : reverse;
        if (winner > best || (winner == best && gap > distance)) {
            best = winner;
            distance = gap;
            cut = k;
            invert = reverse > score;
        }
    }
    if (best <= n[0]*n[1]) return -1;
    memset(bins, 0, sizeof(bins));
    n[0] = n[1] = 0;
    if (!histogram(valid, bins, n)) return 0;
    int correct[2] = {0};
    for (int x = 0; x < 256; x++) {
        int y = (x >= cut) ^ invert;
        correct[y] += bins[y][x];
    }
    // Reject candidates that fail to recognize a majority of either class.
    if (2*correct[0] <= n[0] || 2*correct[1] <= n[1]) return -1;
    snprintf(out->params, sizeof(out->params), "%02x%02x", (unsigned)cut, (unsigned)invert);
    out->correct = correct[0] + correct[1];
    out->total = n[0] + n[1];
    return 1;
}

#if defined(ESP_PLATFORM) || defined(HEUGE_MBEDTLS)
#include "mbedtls/sha256.h"
#elif defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#endif

// Accept one HGE0 format only. Never interpret uploaded bytes as Lua.
// The digest detects transport damage. Only the local console can stage.
int heuge_unpack(const char *hex, unsigned char *params)
{
    static const unsigned char header[32] = {
        'H','G','E','0', 1,4,9,8, 200,0,136,1, 150,3,0,0,
        'm','n','i','s','t','-','h','o','g','-','v','1'
    };
    unsigned char data[32 + HEUGE_PARAMS], expected[32], actual[32];
    if (strlen(hex) != 2*(sizeof(data)+32)) return 0;
    for (size_t i = 0; i < sizeof(data)+32; i++) {
        int byte = byte_at(hex + 2*i);
        if (byte < 0) return 0;
        if (i < 32) data[i] = byte;
        else if (i < 64) expected[i-32] = byte;
        else data[i-32] = byte;
    }
    if (memcmp(data, header, sizeof(header))) return 0;
#if defined(ESP_PLATFORM) || defined(HEUGE_MBEDTLS)
    if (mbedtls_sha256(data, sizeof(data), actual, 0)) return 0;
#elif defined(__APPLE__)
    if (!CC_SHA256(data, sizeof(data), actual)) return 0;
#else
    if (!SHA256(data, sizeof(data), actual)) return 0;
#endif
    if (memcmp(actual, expected, sizeof(actual))) return 0;
    memcpy(params, data+32, HEUGE_PARAMS);
    return 1;
}
