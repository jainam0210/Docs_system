#include "client_ui.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#include "../common/socket_utils.h"
#include "../common/protocol.h"
#include "../common/strutils.h"

// ANSI color codes
#define COLOR_RED     "\033[31m"
#define COLOR_GREEN   "\033[32m"
#define COLOR_BLUE    "\033[34m"
#define COLOR_RESET   "\033[0m"
#define COLOR_BOLD    "\033[1m"

static int read_and_print_response(int fd) {
    char line[PROTO_MAX_LINE];
    ssize_t n = su_recv_line(fd, line, sizeof(line));
    if (n <= 0) return -1;
    if (strncmp(line, "OK", 2) == 0) {
        printf(COLOR_GREEN "✓ Success" COLOR_RESET "\n");
        while (1) {
            ssize_t m = su_recv_line(fd, line, sizeof(line));
            if (m <= 0) return -1;
            if (strcmp(line, ".") == 0) break;
            printf("%s\n", line);
            fflush(stdout);
        }
        return 0;
    } else if (strncmp(line, "ERR", 3) == 0) {
        fprintf(stderr, COLOR_RED "✗ Error: %s" COLOR_RESET "\n", line + 4);
        return 1;
    } else {
        // Unexpected
        printf("%s\n", line);
        return 0;
    }
}

static int reconnect_nm(const char *host, unsigned short port, const char *username, int *pfd) {
    // Close existing if any
    if (*pfd >= 0) su_close(*pfd);
    for (int i = 0; i < 10; ++i) {
        int fd = su_connect(host, port);
        if (fd >= 0) {
            char reg[256]; snprintf(reg, sizeof(reg), "REGISTER %s", username);
            if (su_send_line(fd, reg) >= 0) {
                char line[PROTO_MAX_LINE];
                ssize_t n = su_recv_line(fd, line, sizeof(line));
                if (n > 0 && strncmp(line, "OK", 2) == 0) {
                    *pfd = fd;
                    printf(COLOR_GREEN "[info] Reconnected to NM." COLOR_RESET "\n"); fflush(stdout);
                    return 0;
                }
            }
            su_close(fd);
        }
        usleep(500000); // 0.5s backoff
    }
    fprintf(stderr, COLOR_RED "[error] Unable to reconnect to NM after retries." COLOR_RESET "\n");
    return -1;
}

int run_client(const char *nm_host, unsigned short nm_port) {
    int fd = su_connect(nm_host, nm_port);
    if (fd < 0) { 
        fprintf(stderr, COLOR_RED "✗ Failed to connect to NM" COLOR_RESET "\n");
        perror("connect NM"); 
        return 1; 
    }

    char username[128];
    printf(COLOR_BLUE COLOR_BOLD "Welcome to Distributed File System" COLOR_RESET "\n");
    printf("Enter username: "); fflush(stdout);
    if (!fgets(username, sizeof(username), stdin)) return 1;
    str_trim(username);

    char reg[256]; snprintf(reg, sizeof(reg), "REGISTER %s", username);
    su_send_line(fd, reg);
    char line[PROTO_MAX_LINE]; 
    su_recv_line(fd, line, sizeof(line)); // expect OK
    
    if (strncmp(line, "OK", 2) == 0) {
        printf(COLOR_GREEN "✓ Successfully logged in as %s" COLOR_RESET "\n", username);
    } else {
        fprintf(stderr, COLOR_RED "✗ Login failed: %s" COLOR_RESET "\n", line + 4);
        return 1;
    }

    printf(COLOR_BLUE "\nAvailable commands:" COLOR_RESET "\n");
    printf("  VIEW, read, CREATE, WRITE, UNDO, INFO, DELETE, STREAM, LIST\n");
    printf("  ADDACCESS, REMACCESS, EXEC, USERS, QUIT\n");
    printf(COLOR_BLUE "\nEnhanced terminal with colors for better readability!" COLOR_RESET "\n\n");
    
    while (1) {
        printf(COLOR_BLUE "> " COLOR_RESET); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        str_trim(line);
        if (!*line) continue;
        if (str_equals_ci(line, "QUIT")) break;
        // Special handling for WRITE interactive
        if (str_startswith(line, "WRITE ")) {
            if (su_send_line(fd, line) < 0) {
                if (reconnect_nm(nm_host, nm_port, username, &fd) == 0) continue;
                else break;
            }
            // Expect OK then we send lines until ETIRW
            ssize_t n = su_recv_line(fd, line, sizeof(line));
            if (n <= 0) { 
                fprintf(stderr, COLOR_RED "✗ Error: Connection lost during WRITE setup" COLOR_RESET "\n"); 
                if (reconnect_nm(nm_host, nm_port, username, &fd)==0) continue; else break; 
            }
            if (strncmp(line, "ERR", 3) == 0) {
                fprintf(stderr, COLOR_RED "✗ Write Error: %s" COLOR_RESET "\n", line + 4);
                continue;
            }
            if (strncmp(line, "OK", 2) != 0) { 
                fprintf(stderr, COLOR_RED "✗ Error: Unexpected response: %s" COLOR_RESET "\n", line); 
                if (reconnect_nm(nm_host, nm_port, username, &fd)==0) continue; else break; 
            }
            printf(COLOR_BLUE "Enter edits as '<word_index> <text>' per line. End with ETIRW." COLOR_RESET "\n");
            while (1) {
                printf(COLOR_BLUE "write> " COLOR_RESET); fflush(stdout);
                if (!fgets(line, sizeof(line), stdin)) break;
                str_trim(line);
                if (su_send_line(fd, line) < 0) { 
                    fprintf(stderr, COLOR_RED "✗ Error: Connection lost during WRITE" COLOR_RESET "\n"); 
                    if (reconnect_nm(nm_host, nm_port, username, &fd)==0) break; else { fd=-1; break; } 
                }
                if (strcmp(line, "ETIRW") == 0) break;
            }
            if (fd >= 0) {
                if (read_and_print_response(fd) < 0) { 
                    if (reconnect_nm(nm_host, nm_port, username, &fd) != 0) break; 
                }
            } else {
                break;
            }
            continue;
        }
        if (su_send_line(fd, line) < 0) {
            if (reconnect_nm(nm_host, nm_port, username, &fd) == 0) continue; else break;
        }
        if (read_and_print_response(fd) < 0) {
            if (reconnect_nm(nm_host, nm_port, username, &fd) == 0) continue; else break;
        }
    }
    
    printf(COLOR_BLUE "Goodbye!" COLOR_RESET "\n");
    su_close(fd);
    return 0;
}
