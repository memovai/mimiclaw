// A line-oriented equivalent of the USB console for regression and evaluation.
#include "heuge.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    char line[4096];
    while (fgets(line, sizeof(line), stdin)) {
        char *args[5];
        int count = 0;
        for (char *p = strtok(line, " \r\n"); p && count < 5; p = strtok(NULL, " \r\n"))
            args[count++] = p;
        if (count && !strcmp(args[0], "heuge")) heuge_command(count, args);
        else puts("HEUGE {\"error\":\"usage\"}");
        fflush(stdout);
    }
    return 0;
}
