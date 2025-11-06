#include "exec_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <unistd.h>

char *exec_capture_bash(const char *script, int *exit_code) {
    char tmpl[] = "/tmp/nm_exec_XXXXXX.sh";
    int fd = mkstemps(tmpl, 3); // .sh suffix length 3
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); return NULL; }
    fputs("set -e\n", f);
    fputs(script, f);
    fclose(f);

    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "/bin/bash '%s' 2>&1", tmpl);
    FILE *p = popen(cmd, "r");
    if (!p) { unlink(tmpl); return NULL; }
    size_t cap = 4096, len = 0;
    char *buf = (char*)malloc(cap);
    if (!buf) { pclose(p); unlink(tmpl); return NULL; }
    int c;
    while ((c = fgetc(p)) != EOF) {
        if (len + 1 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); if (!buf) break; }
        buf[len++] = (char)c;
    }
    int rc = pclose(p);
    unlink(tmpl);
    if (!buf) return NULL;
    buf[len] = '\0';
    if (exit_code) *exit_code = WEXITSTATUS(rc);
    return buf;
}
