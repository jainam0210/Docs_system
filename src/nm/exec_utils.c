#include "exec_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <ctype.h>

// Helper function to split text by sentence delimiters (. ! ?)
static int split_into_commands(const char *text, char ***out_commands) {
    int capacity = 16;
    int count = 0;
    char **commands = (char**)malloc(capacity * sizeof(char*));
    if (!commands) return 0;
    
    const char *start = text;
    const char *p = text;
    
    while (*p) {
        // Find next sentence delimiter
        if (*p == '.' || *p == '!' || *p == '?') {
            // Extract sentence (without the delimiter)
            size_t len = p - start;
            if (len > 0) {
                // Trim leading/trailing whitespace
                while (len > 0 && isspace((unsigned char)start[0])) { start++; len--; }
                while (len > 0 && isspace((unsigned char)start[len-1])) { len--; }
                
                if (len > 0) {
                    char *cmd = (char*)malloc(len + 1);
                    if (cmd) {
                        memcpy(cmd, start, len);
                        cmd[len] = '\0';
                        
                        if (count >= capacity) {
                            capacity *= 2;
                            commands = (char**)realloc(commands, capacity * sizeof(char*));
                        }
                        commands[count++] = cmd;
                    }
                }
            }
            
            // Move past delimiter and any trailing whitespace
            p++;
            while (*p && isspace((unsigned char)*p)) p++;
            start = p;
        } else {
            p++;
        }
    }
    
    // Handle trailing text without delimiter
    size_t len = p - start;
    while (len > 0 && isspace((unsigned char)start[0])) { start++; len--; }
    while (len > 0 && isspace((unsigned char)start[len-1])) { len--; }
    if (len > 0) {
        char *cmd = (char*)malloc(len + 1);
        if (cmd) {
            memcpy(cmd, start, len);
            cmd[len] = '\0';
            if (count >= capacity) {
                capacity *= 2;
                commands = (char**)realloc(commands, capacity * sizeof(char*));
            }
            commands[count++] = cmd;
        }
    }
    
    *out_commands = commands;
    return count;
}

char *exec_capture_bash(const char *script, int *exit_code) {
    // Split script into individual commands by sentence delimiters
    char **commands = NULL;
    int num_commands = split_into_commands(script, &commands);
    
    if (num_commands == 0) {
        if (exit_code) *exit_code = 0;
        return strdup("");
    }
    
    // Create temporary script file
    char tmpl[] = "/tmp/nm_exec_XXXXXX.sh";
    int fd = mkstemps(tmpl, 3); // .sh suffix length 3
    if (fd < 0) {
        for (int i = 0; i < num_commands; i++) free(commands[i]);
        free(commands);
        return NULL;
    }
    
    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        for (int i = 0; i < num_commands; i++) free(commands[i]);
        free(commands);
        return NULL;
    }
    
    // Write each command on a separate line
    for (int i = 0; i < num_commands; i++) {
        fprintf(f, "%s\n", commands[i]);
        free(commands[i]);
    }
    free(commands);
    fclose(f);

    // Execute the script
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "/bin/bash '%s' 2>&1", tmpl);
    FILE *p = popen(cmd, "r");
    if (!p) { unlink(tmpl); return NULL; }
    
    size_t cap = 4096, len = 0;
    char *buf = (char*)malloc(cap);
    if (!buf) { pclose(p); unlink(tmpl); return NULL; }
    
    int c;
    while ((c = fgetc(p)) != EOF) {
        if (len + 1 >= cap) {
            cap *= 2;
            char *newbuf = (char*)realloc(buf, cap);
            if (!newbuf) {
                free(buf);
                pclose(p);
                unlink(tmpl);
                return NULL;
            }
            buf = newbuf;
        }
        buf[len++] = (char)c;
    }
    
    int rc = pclose(p);
    unlink(tmpl);
    
    buf[len] = '\0';
    if (exit_code) *exit_code = WEXITSTATUS(rc);
    return buf;
}
