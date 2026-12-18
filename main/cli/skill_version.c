#include "skill_version.h"
#include "mimi_config.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_SCRIPT (16U * 1024U)
#define CHECKPOINT MIMI_SPIFFS_BASE "/.sv-"

/* SPIFFS rename cannot replace an existing object. If interrupted between
 * renames, keep the displaced file until the next modifying command. */
static bool recover(const char *dest, const char *old)
{
    struct stat st;
    if (stat(old, &st) != 0) return errno == ENOENT;
    if (stat(dest, &st) == 0) return remove(old) == 0;
    return errno == ENOENT && rename(old, dest) == 0;
}

static bool stage(const char *tmp, const unsigned char *bytes, size_t len)
{
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(bytes, 1, len, f) == len && !ferror(f);
    if (fclose(f) != 0 || !ok) return false;
    f = fopen(tmp, "rb");
    if (!f) return false;
    unsigned char block[256];
    while (len) {
        size_t n = len < sizeof(block) ? len : sizeof(block);
        if (fread(block, 1, n, f) != n || memcmp(block, bytes, n)) {
            ok = false;
            break;
        }
        bytes += n;
        len -= n;
    }
    ok = ok && fgetc(f) == EOF && !ferror(f);
    return fclose(f) == 0 && ok;
}

static bool replace(const char *src, const char *dest, const char *old, const char *tmp)
{
    FILE *f = fopen(src, "rb");
    if (!f) return false;
    unsigned char *bytes = malloc(MAX_SCRIPT + 1);
    if (!bytes) { fclose(f); return false; }
    size_t n = fread(bytes, 1, MAX_SCRIPT + 1, f);
    bool ok = n && n <= MAX_SCRIPT && feof(f) && !ferror(f);
    ok = fclose(f) == 0 && ok && stage(tmp, bytes, n);
    free(bytes);
    if (!ok) return false;
    bool moved = rename(dest, old) == 0;
    if (!moved && errno != ENOENT) return false;
    if (rename(tmp, dest) != 0) {
        if (moved && rename(old, dest) != 0)
            printf("Recovery pending at %s. Retry before using the skill.\n", old);
        return false;
    }
    if (moved && remove(old) != 0) puts("Previous file retained until next save or restore.");
    return true;
}

int cmd_skill_version(int argc, char **argv)
{
    if (argc != 3 || !*argv[2] || strlen(argv[2]) > 35 ||
        strspn(argv[2], "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != strlen(argv[2]) ||
        (strcmp(argv[1], "status") && strcmp(argv[1], "save") && strcmp(argv[1], "restore"))) {
        puts("Usage: skill_version save|status|restore <skill> (1-35 letters, digits, _ or -)");
        return 1;
    }
    const char *name = argv[2];
    char script[80], checkpoint[64], script_old[64], checkpoint_old[64], tmp[64];
    snprintf(script, sizeof(script), MIMI_SKILLS_PREFIX "%s/scripts/main.lua", name);
    snprintf(checkpoint, sizeof(checkpoint), CHECKPOINT "%s.bak", name);
    snprintf(script_old, sizeof(script_old), CHECKPOINT "%s.lua-old", name);
    snprintf(checkpoint_old, sizeof(checkpoint_old), CHECKPOINT "%s.bak-old", name);
    snprintf(tmp, sizeof(tmp), CHECKPOINT "%s.tmp", name);
    if (!strcmp(argv[1], "status")) {
        struct stat st;
        if (stat(checkpoint, &st) != 0) {
            puts(errno == ENOENT ? "No checkpoint" : "Cannot inspect checkpoint");
            return 1;
        }
        printf("%s checkpoint: %ld bytes\n", name, (long)st.st_size);
        return 0;
    }
    bool save = !strcmp(argv[1], "save");
    bool ok = recover(script, script_old) && recover(checkpoint, checkpoint_old) &&
              (save ? replace(script, checkpoint, checkpoint_old, tmp)
                    : replace(checkpoint, script, script_old, tmp));
    if (!ok) {
        remove(tmp);
        puts("Operation failed. Check source (1-16384 bytes) and free space.");
        return 1;
    }
    puts(save ? "Checkpoint saved." : "Script restored. Running snapshots are unchanged.");
    return 0;
}
