#include "protocol.h"
#include "socket_utils.h"

#include <stdio.h>
#include <string.h>

int proto_send_ok(int fd) {
    return su_send_line(fd, "OK");
}

int proto_send_err(int fd, enum ErrorCode code, const char *msg) {
    char buf[PROTO_MAX_LINE];
    snprintf(buf, sizeof(buf), "ERR %d %s", code, msg ? msg : "");
    return su_send_line(fd, buf);
}

int proto_send_text_block(int fd, const char *text) {
    if (proto_send_ok(fd) < 0) return -1;
    const char *p = text ? text : "";
    size_t len = strlen(p);
    size_t i = 0; size_t line_start = 0;
    // send as lines terminated by '\n', then a single '.' line
    while (i <= len) {
        if (p[i] == '\n' || p[i] == '\0') {
            char line[PROTO_MAX_LINE];
            size_t l = i - line_start;
            if (l >= sizeof(line)) l = sizeof(line)-1;
            memcpy(line, p + line_start, l);
            line[l] = '\0';
            if (su_send_line(fd, line) < 0) return -1;
            line_start = i + 1;
        }
        i++;
    }
    return su_send_line(fd, ".");
}

int proto_send_kv(int fd, const char *k, const char *v) {
    char buf[PROTO_MAX_LINE];
    snprintf(buf, sizeof(buf), "%s: %s", k, v);
    return su_send_line(fd, buf);
}
