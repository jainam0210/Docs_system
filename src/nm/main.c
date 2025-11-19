#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <stdarg.h>

#include "../common/socket_utils.h"
#include "../common/protocol.h"
#include "../common/strutils.h"
#include "../common/errors.h"
#include "../common/log.h"
#include "nm_state.h"
#include "exec_utils.h"

#define BACKLOG 128

typedef struct {
    int fd;
    char peer_ip[64];
    uint16_t peer_port;
} ConnInfo;

static NMState *G_ST = NULL;

// Logging helpers: now only write to log file (no terminal echo) per user request
static void nm_info(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char buf[1024]; vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_info("%s", buf);
}
static void nm_error(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    char buf[1024]; vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    log_error("%s", buf);
}

static void format_time(time_t t, char *buf, size_t n) {
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%d %H:%M:%S", &tm);
}

static void update_stats_from_text(FileMeta *fm, const char *text, const char *accessor) {
    if (!fm || !text) return;
    size_t chars = strlen(text);
    size_t words = 0;
    int in_word = 0;
    for (const char *p = text; *p; ++p) {
        if (*p > ' ' && *p <= '~') { // ASCII non-space
            if (!in_word) { in_word = 1; words++; }
        } else {
            in_word = 0;
        }
    }
    fm->chars = chars;
    fm->words = words;
    fm->last_access = time(NULL);
    free(fm->last_accessor);
    fm->last_accessor = accessor ? strdup(accessor) : NULL;
}

// Helper to update last_modified timestamp (called after WRITE/UNDO operations)
static void update_last_modified(FileMeta *fm) {
    if (!fm) return;
    fm->modified = time(NULL);
}

static int ss_send_simple(const char *host, uint16_t port, const char *line, char **out_text) {
    int fd = su_connect(host, port);
    if (fd < 0) return -1;
    if (su_send_line(fd, line) < 0) { su_close(fd); return -1; }
    char buf[PROTO_MAX_LINE];
    ssize_t n = su_recv_line(fd, buf, sizeof(buf));
    if (n <= 0) { su_close(fd); return -1; }
    if (strncmp(buf, "OK", 2) == 0) {
        // Collect optional text block until '.'
        char *acc = NULL; size_t cap = 0, len = 0;
        while (1) {
            ssize_t m = su_recv_line(fd, buf, sizeof(buf));
            if (m <= 0) { break; }
            if (strcmp(buf, ".") == 0) break;
            size_t bl = strlen(buf);
            if (len + bl + 2 > cap) { cap = cap ? cap*2 : 4096; acc = (char*)realloc(acc, cap); }
            memcpy(acc + len, buf, bl); len += bl; acc[len++]='\n';
        }
        if (acc) acc[len] = '\0';
        if (out_text) *out_text = acc; else free(acc);
        su_close(fd);
        return 0;
    } else if (strncmp(buf, "ERR", 3) == 0) {
        su_close(fd);
        if (out_text) *out_text = strdup(buf);
        return -2;
    }
    su_close(fd);
    return -1;
}

// Helper functions for multiple storage servers
static int ss_send_to_all(FileMeta *fm, const char *request, char **out_text) {
    if (!fm || !fm->storage_servers) return -1;
    
    int success_count = 0;
    StorageServerRef *ssr = fm->storage_servers;
    
    while (ssr) {
        char *response = NULL;
        int rc = ss_send_simple(ssr->host, ssr->port, request, out_text ? &response : NULL);
        if (rc == 0) {
            success_count++;
            if (out_text && !*out_text && response) {
                *out_text = response; // Use first successful response
            } else if (response) {
                free(response);
            }
        }
        ssr = ssr->next;
    }
    
    return (success_count > 0) ? 0 : -1;
}

static StorageServerRef *get_available_server(FileMeta *fm) {
    // Try to find a working server from the file's storage servers
    StorageServerRef *ssr = fm->storage_servers;
    while (ssr) {
        // Simple availability check - try to connect
        int test_fd = su_connect(ssr->host, ssr->port);
        if (test_fd >= 0) {
            su_close(test_fd);
            return ssr;
        }
        ssr = ssr->next;
    }
    return fm->storage_servers; // Fallback to first server
}
static void send_text_lines(int fd, const char *text) {
    // text may be NULL
    proto_send_text_block(fd, text ? text : "");
}

static void handle_client(int fd) {
    char username[128] = "";
    char line[PROTO_MAX_LINE];
    while (1) {
        ssize_t n = su_recv_line(fd, line, sizeof(line));
        if (n == -2 || n <= 0) break; // EOF or error
        str_trim(line);
        if (!*line) continue;
        char *tokens[8]; char tmp[PROTO_MAX_LINE];
        snprintf(tmp, sizeof(tmp), "%s", line);
        int tc = str_split_ws(tmp, tokens, 8);
        if (tc <= 0) { proto_send_err(fd, ERR_BAD_REQUEST, "Empty"); continue; }

        if (strcmp(tokens[0], "REGISTER") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing username"); continue; }
            snprintf(username, sizeof(username), "%s", tokens[1]);
            pthread_mutex_lock(&G_ST->state_mutex);
            nm_register_user(G_ST, username);
            nm_user_login(G_ST, username);
            pthread_mutex_unlock(&G_ST->state_mutex);
            nm_info("Client registered and logged in: %s", username);
            proto_send_ok(fd);
            continue;
        }
        if (!*username) { proto_send_err(fd, ERR_UNAUTHORIZED, "Register first"); continue; }
        
        // Update user activity for any command
        pthread_mutex_lock(&G_ST->state_mutex);
        nm_user_update_activity(G_ST, username);
        pthread_mutex_unlock(&G_ST->state_mutex);

        if (strcmp(tokens[0], "LIST") == 0) {
            proto_send_ok(fd);
            // List only currently active/logged in users
            pthread_mutex_lock(&G_ST->state_mutex);
            UserSession *active = nm_get_active_users(G_ST);
            if (!active) {
                su_send_line(fd, "No users currently logged in");
            } else {
                while (active) {
                    char user_info[256];
                    char time_str[64];
                    struct tm *tm_info = localtime(&active->login_time);
                    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", tm_info);
                    snprintf(user_info, sizeof(user_info), "%s (online since: %s)", 
                            active->username, time_str);
                    su_send_line(fd, user_info);
                    active = active->next;
                }
            }
            pthread_mutex_unlock(&G_ST->state_mutex);
            su_send_line(fd, ".");
        } else if (strcmp(tokens[0], "USERS") == 0) {
            proto_send_ok(fd);
            
            pthread_mutex_lock(&G_ST->state_mutex);
            
            // Display active users
            su_send_line(fd, "=== ACTIVE USERS ===");
            UserSession *active = nm_get_active_users(G_ST);
            if (!active) {
                su_send_line(fd, "No active users");
            } else {
                while (active) {
                    char time_str[64];
                    struct tm *tm_info = localtime(&active->login_time);
                    strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", tm_info);
                    char user_info[256];
                    snprintf(user_info, sizeof(user_info), "[ACTIVE] %s (logged in: %s)", 
                            active->username, time_str);
                    su_send_line(fd, user_info);
                    active = active->next;
                }
            }
            
            // Display all users who have ever logged in
            su_send_line(fd, "");
            su_send_line(fd, "=== ALL REGISTERED USERS ===");
            UserSession *all_users = nm_get_all_users(G_ST);
            if (!all_users) {
                su_send_line(fd, "No users registered");
            } else {
                while (all_users) {
                    char last_seen[64];
                    struct tm *tm_info = localtime(&all_users->last_activity);
                    strftime(last_seen, sizeof(last_seen), "%Y-%m-%d %H:%M:%S", tm_info);
                    char user_info[256];
                    snprintf(user_info, sizeof(user_info), "[%s] %s (last seen: %s)", 
                            all_users->is_active ? "ACTIVE" : "OFFLINE", 
                            all_users->username, last_seen);
                    su_send_line(fd, user_info);
                    all_users = all_users->next;
                }
            }
            
            pthread_mutex_unlock(&G_ST->state_mutex);
            su_send_line(fd, ".");
        } else if (strcmp(tokens[0], "VIEW") == 0) {
            int all = 0, detailed = 0;
            for (int i = 1; i < tc; ++i) {
                if (strcmp(tokens[i], "-a") == 0) { all = 1; continue; }
                if (strcmp(tokens[i], "-l") == 0) { detailed = 1; continue; }
                if (tokens[i][0] == '-') {
                    // Accept combined flags in any order, e.g., -al or -la
                    for (const char *p = tokens[i] + 1; *p; ++p) {
                        if (*p == 'a') all = 1;
                        else if (*p == 'l') detailed = 1;
                    }
                }
            }
            nm_info("VIEW by %s flags: -a=%d -l=%d", username, all, detailed);
            proto_send_ok(fd);
            if (detailed) {
                su_send_line(fd, "---------------------------------------------------------");
                su_send_line(fd, "| Filename   | Words | Chars | Last Access        | Owner |");
                su_send_line(fd, "---------------------------------------------------------");
            }
            for (size_t i = 0; i < G_ST->files->nbuckets; ++i) {
                HMEntry *e = G_ST->files->buckets[i];
                while (e) {
                    FileMeta *fm = (FileMeta*)e->value;
                    if (all || nm_user_has_read(fm, username)) {
                        if (detailed) {
                            char buf[512], ts[64];
                            format_time(fm->last_access, ts, sizeof(ts));
                            snprintf(buf, sizeof(buf), "| %-10s | %5zu | %5zu | %-18s | %-5s |", fm->name, fm->words, fm->chars, ts, fm->owner);
                            su_send_line(fd, buf);
                        } else su_send_line(fd, fm->name);
                    }
                    e = e->next;
                }
            }
            if (detailed) su_send_line(fd, "---------------------------------------------------------");
            su_send_line(fd, ".");
        } else if (strcmp(tokens[0], "CREATE") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            if (strlen(tokens[1]) > 255) { proto_send_err(fd, ERR_BAD_REQUEST, "Filename too long"); continue; }
            pthread_mutex_lock(&G_ST->state_mutex);
            if (nm_get_file(G_ST, tokens[1])) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_CONFLICT, "File exists"); continue; }
            StorageServer *ss = nm_pick_ss(G_ST);
            if (!ss) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_INTERNAL, "No storage server"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "CREATE %s %s", tokens[1], username);
            
            // Create file metadata with multiple storage servers
            FileMeta *fm = nm_create_file(G_ST, tokens[1], username);
            if (!fm || !fm->storage_servers) {
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_err(fd, ERR_INTERNAL, "No storage servers available");
                continue;
            }
            
            // Send CREATE request to all selected storage servers
            int success_count = 0;
            StorageServerRef *ssr = fm->storage_servers;
            while (ssr) {
                int rc = ss_send_simple(ssr->host, ssr->port, req, NULL);
                if (rc == 0) success_count++;
                ssr = ssr->next;
            }
            
            if (success_count > 0) {
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, "File Created Successfully!");
            } else {
                // Cleanup - remove from NM state if creation failed on all servers
                nm_delete_file(G_ST, tokens[1]);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_err(fd, ERR_INTERNAL, "Failed to create file on storage servers");
            }
        } else if (strcmp(tokens[0], "READ") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (!nm_user_has_read(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No access"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "READ %s", fm->name);
            char *text = NULL;
            int rc = ss_send_to_all(fm, req, &text);
            if (rc == 0) {
                nm_info("READ %s by %s -> %zu bytes", fm->name, username, text ? strlen(text) : 0UL);
                pthread_mutex_lock(&G_ST->state_mutex);
                update_stats_from_text(fm, text, username);
                nm_state_save(G_ST);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, text);
                free(text);
            } else {
                nm_error("READ %s by %s failed: SS error", fm->name, username);
                proto_send_err(fd, ERR_INTERNAL, "SS error");
            }
        } else if (strcmp(tokens[0], "DELETE") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (strcmp(fm->owner, username) != 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner only"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "DELETE %s", fm->name);
            
            // Try to delete from all storage servers
            int success_count = 0;
            StorageServerRef *ssr = fm->storage_servers;
            while (ssr) {
                char *errtxt = NULL;
                int rc = ss_send_simple(ssr->host, ssr->port, req, &errtxt);
                if (rc == 0) success_count++;
                if (errtxt) free(errtxt);
                ssr = ssr->next;
            }
            
            if (success_count > 0) {
                pthread_mutex_lock(&G_ST->state_mutex);
                nm_delete_file(G_ST, fm->name);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, "File deleted successfully!");
            } else {
                proto_send_err(fd, ERR_INTERNAL, "Failed to delete file from storage servers");
            }
        } else if (strcmp(tokens[0], "INFO") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            proto_send_ok(fd);
            char buf[512];
            snprintf(buf, sizeof(buf), "File: %s", fm->name); su_send_line(fd, buf);
            snprintf(buf, sizeof(buf), "Owner: %s", fm->owner); su_send_line(fd, buf);
            snprintf(buf, sizeof(buf), "Created: %ld", (long)fm->created); su_send_line(fd, buf);
            snprintf(buf, sizeof(buf), "Last Modified: %ld", (long)fm->modified); su_send_line(fd, buf);
            snprintf(buf, sizeof(buf), "Size: %zu bytes", fm->chars); su_send_line(fd, buf);
            su_send_line(fd, "Access:");
            for (Access *a = fm->acl; a; a = a->next) {
                snprintf(buf, sizeof(buf), "  %s (%s)", a->user, a->can_write?"RW":"R"); su_send_line(fd, buf);
            }
            su_send_line(fd, ".");
        } else if (strcmp(tokens[0], "ADDACCESS") == 0) {
            if (tc < 4) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: ADDACCESS -R|-W <file> <user>"); continue; }
            bool write = strcmp(tokens[1], "-W") == 0;
            if (!write && strcmp(tokens[1], "-R") != 0) { proto_send_err(fd, ERR_BAD_REQUEST, "Flag"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[2]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (strcmp(fm->owner, username) != 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner only"); continue; }
            // Validate that target user exists
            if (!nm_user_exists(G_ST, tokens[3])) {
                proto_send_err(fd, ERR_NOT_FOUND, "Invalid user or user does not exist");
                continue;
            }
            pthread_mutex_lock(&G_ST->state_mutex);
            bool has_read = nm_user_has_read(fm, tokens[3]);
            bool has_write = nm_user_has_write(fm, tokens[3]);
            if (write) {
                if (has_write) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_CONFLICT, "User already has this access"); continue; }
                nm_acl_grant(fm, tokens[3], true);
                nm_state_save(G_ST);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, has_read ? "Access upgraded to write" : "Access granted successfully!");
            } else {
                if (has_read) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_CONFLICT, "User already has this access"); continue; }
                nm_acl_grant(fm, tokens[3], false);
                nm_state_save(G_ST);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, "Access granted successfully!");
            }
        } else if (strcmp(tokens[0], "REMACCESS") == 0) {
            if (tc < 3) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: REMACCESS <file> <user>"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (strcmp(fm->owner, username) != 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner only"); continue; }
            if (strcmp(fm->owner, tokens[2]) == 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner cannot remove their own access."); continue; }
            pthread_mutex_lock(&G_ST->state_mutex);
            if (!nm_user_has_read(fm, tokens[2])) { pthread_mutex_unlock(&G_ST->state_mutex); char emsg[256]; snprintf(emsg, sizeof(emsg), "User %s never had this access", tokens[2]); proto_send_err(fd, ERR_NOT_FOUND, emsg); continue; }
            nm_acl_revoke(fm, tokens[2]);
            nm_state_save(G_ST);
            pthread_mutex_unlock(&G_ST->state_mutex);
            proto_send_text_block(fd, "Access removed successfully!");
        } else if (strcmp(tokens[0], "WRITE") == 0) {
            if (tc < 3) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: WRITE <file> <sentence_index>"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (!nm_user_has_write(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No write access"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "WRITE %s %s %s", fm->name, tokens[2], username);
            
            StorageServerRef *available_server = get_available_server(fm);
            if (!available_server) { proto_send_err(fd, ERR_INTERNAL, "No storage servers available"); continue; }
            
            int fdss = su_connect(available_server->host, available_server->port);
            if (fdss < 0) { proto_send_err(fd, ERR_INTERNAL, "SS connect"); continue; }
            if (su_send_line(fdss, req) < 0) { su_close(fdss); proto_send_err(fd, ERR_INTERNAL, "SS send"); continue; }
            // Wait for SS to accept or reject the lock
            char resp[PROTO_MAX_LINE];
            ssize_t r0 = su_recv_line(fdss, resp, sizeof(resp));
            if (r0 <= 0) { su_close(fdss); proto_send_err(fd, ERR_INTERNAL, "SS no response"); continue; }
            if (strncmp(resp, "ERR", 3) == 0) { // forward error
                nm_error("WRITE lock denied for %s by %s: %s", fm->name, username, resp + 4);
                proto_send_err(fd, ERR_CONFLICT, resp + 4);
                su_close(fdss);
                continue;
            }
            // Lock accepted
            nm_info("WRITE start %s sidx=%s by %s", fm->name, tokens[2], username);
            proto_send_ok(fd);
            while (1) {
                ssize_t m = su_recv_line(fd, line, sizeof(line));
                if (m <= 0) { su_close(fdss); break; }
                if (su_send_line(fdss, line) < 0) { su_close(fdss); break; }
                if (strcmp(line, "ETIRW") == 0) {
                    // receive final status from SS and relay
                    char resp2[PROTO_MAX_LINE];
                    ssize_t r = su_recv_line(fdss, resp2, sizeof(resp2));
                    su_close(fdss);
                    if (r > 0 && strncmp(resp2, "OK", 2) == 0) {
                        nm_info("WRITE commit %s by %s: OK", fm->name, username);
                        // Pull fresh content to update stats and last access
                        char req2[PROTO_MAX_LINE]; snprintf(req2, sizeof(req2), "READ %s", fm->name);
                        char *txt2 = NULL;
                        int rc2 = ss_send_to_all(fm, req2, &txt2);
                        if (rc2 == 0 && txt2) { 
                            pthread_mutex_lock(&G_ST->state_mutex); 
                            update_stats_from_text(fm, txt2, username);
                            update_last_modified(fm); // Spec requires: update last_modified on writes
                            nm_state_save(G_ST); 
                            pthread_mutex_unlock(&G_ST->state_mutex); 
                            free(txt2); 
                        }
                        proto_send_text_block(fd, "Write successful");
                    }
                    else if (r > 0 && strncmp(resp2, "ERR", 3) == 0) { nm_error("WRITE commit %s by %s: %s", fm->name, username, resp2 + 4); proto_send_err(fd, ERR_RANGE, resp2 + 4); }
                    else { nm_error("WRITE commit %s by %s failed: no response", fm->name, username); proto_send_err(fd, ERR_INTERNAL, "Write failed"); }
                    break;
                }
            }
        } else if (strcmp(tokens[0], "UNDO") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (!nm_user_has_write(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No write access"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "UNDO %s", fm->name);
            int rc = ss_send_to_all(fm, req, NULL);
            if (rc == 0) {
                pthread_mutex_lock(&G_ST->state_mutex);
                update_last_modified(fm); // Spec requires: update last_modified on undo
                nm_state_save(G_ST);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, "Undo Successful!");
            } else {
                proto_send_err(fd, ERR_INTERNAL, "Undo failed");
            }
        } else if (strcmp(tokens[0], "STREAM") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (!nm_user_has_read(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No access"); continue; }
            
            StorageServerRef *available_server = get_available_server(fm);
            if (!available_server) { proto_send_err(fd, ERR_INTERNAL, "No storage servers available"); continue; }
            
            int fdss = su_connect(available_server->host, available_server->port);
            if (fdss < 0) { proto_send_err(fd, ERR_INTERNAL, "SS connect"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "STREAM %s", fm->name);
            su_send_line(fdss, req);
            // relay stream lines until '.'
            proto_send_ok(fd);
            while (1) {
                ssize_t m = su_recv_line(fdss, line, sizeof(line));
                if (m <= 0) { proto_send_err(fd, ERR_INTERNAL, "Storage server unavailable during streaming."); break; }
                su_send_line(fd, line);
                if (strcmp(line, ".") == 0) break;
            }
            su_close(fdss);
            // Count this as access
            pthread_mutex_lock(&G_ST->state_mutex);
            fm->last_access = time(NULL);
            free(fm->last_accessor); fm->last_accessor = strdup(username);
            nm_state_save(G_ST);
            pthread_mutex_unlock(&G_ST->state_mutex);
        } else if (strcmp(tokens[0], "EXEC") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileMeta *fm = nm_get_file(G_ST, tokens[1]);
            if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
            if (!nm_user_has_read(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No access"); continue; }
            char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "READ %s", fm->name);
            char *text = NULL;
            int rc = ss_send_to_all(fm, req, &text);
            if (rc != 0) { proto_send_err(fd, ERR_INTERNAL, "SS error"); continue; }
            if (!text) text = strdup("");
            int exit_code = 0; char *out = exec_capture_bash(text, &exit_code);
            free(text);
            if (!out) { proto_send_err(fd, ERR_INTERNAL, "Exec failed"); continue; }
            proto_send_text_block(fd, out);
            free(out);
        } else {
            proto_send_err(fd, ERR_BAD_REQUEST, "Unknown command");
        }
    }
    su_close(fd);
}

static void handle_ss(int fd, const char *peer_ip) {
    // First line: REGISTER_SS <port>
    char line[PROTO_MAX_LINE];
    ssize_t n = su_recv_line(fd, line, sizeof(line));
    if (n <= 0) { su_close(fd); return; }
    char *tok[4]; int tc; char tmp[PROTO_MAX_LINE]; snprintf(tmp, sizeof(tmp), "%s", line); tc = str_split_ws(tmp, tok, 4);
    if (tc == 2 && strcmp(tok[0], "REGISTER_SS") == 0) {
        uint16_t port = (uint16_t)atoi(tok[1]);
        nm_add_ss(G_ST, peer_ip, port);
        proto_send_ok(fd);
        
        // Receive file synchronization list from SS
        char sync_line[PROTO_MAX_LINE];
        ssize_t m = su_recv_line(fd, sync_line, sizeof(sync_line));
        if (m > 0 && str_startswith(sync_line, "SYNC_FILES ")) {
            int file_count = atoi(sync_line + 11);
            nm_info("SS %s:%u syncing %d files", peer_ip, port, file_count);
            
            pthread_mutex_lock(&G_ST->state_mutex);
            for (int i = 0; i < file_count; i++) {
                char filename[PROTO_MAX_LINE];
                ssize_t fn = su_recv_line(fd, filename, sizeof(filename));
                if (fn <= 0) break;
                str_trim(filename);
                
                // Check if NM already knows about this file
                FileMeta *existing = nm_get_file(G_ST, filename);
                if (!existing) {
                    // Create metadata entry for discovered file
                    FileMeta *fm = (FileMeta*)calloc(1, sizeof(FileMeta));
                    fm->name = strdup(filename);
                    fm->owner = strdup("unknown");  // Will be updated on first access
                    fm->created = fm->modified = fm->last_access = time(NULL);
                    
                    // Add this SS as storage location
                    StorageServerRef *ssr = (StorageServerRef*)calloc(1, sizeof(StorageServerRef));
                    ssr->host = strdup(peer_ip);
                    ssr->port = port;
                    fm->storage_servers = ssr;
                    
                    // Grant owner RW access (will be corrected on first use)
                    nm_acl_grant(fm, "unknown", true);
                    
                    hm_put(G_ST->files, fm->name, fm, NULL);
                    nm_info("Discovered file from SS: %s", filename);
                } else {
                    // File exists - check if this SS is in the list
                    bool found = false;
                    StorageServerRef *ssr = existing->storage_servers;
                    while (ssr) {
                        if (strcmp(ssr->host, peer_ip) == 0 && ssr->port == port) {
                            found = true;
                            break;
                        }
                        ssr = ssr->next;
                    }
                    
                    // Add this SS if not already listed
                    if (!found) {
                        StorageServerRef *new_ssr = (StorageServerRef*)calloc(1, sizeof(StorageServerRef));
                        new_ssr->host = strdup(peer_ip);
                        new_ssr->port = port;
                        new_ssr->next = existing->storage_servers;
                        existing->storage_servers = new_ssr;
                        nm_info("Added SS to existing file: %s", filename);
                    }
                }
            }
            nm_state_save(G_ST);  // Persist discovered files
            pthread_mutex_unlock(&G_ST->state_mutex);
            
            proto_send_ok(fd);  // Acknowledge sync completion
        }
    }
    su_close(fd);
}

static void *conn_thread(void *arg) {
    ConnInfo *ci = (ConnInfo*)arg;
    int fd = ci->fd;
    char first[PROTO_MAX_LINE];
    ssize_t n = su_recv_line(fd, first, sizeof(first));
    if (n <= 0) { su_close(fd); free(ci); return NULL; }
    if (str_startswith(first, "REGISTER_SS ")) {
        // Rewind by faking this line back to stream: we already parsed, call handler on this fd after pushing back? Simpler: handle_ss expects to read again, so pass using a temp socket: but can't. Instead, handle_ss logic integrated here.
        char *tok[4]; int tc; char tmp[PROTO_MAX_LINE]; snprintf(tmp, sizeof(tmp), "%s", first); tc = str_split_ws(tmp, tok, 4);
        if (tc == 2) {
            uint16_t port = (uint16_t)atoi(tok[1]);
            nm_add_ss(G_ST, ci->peer_ip, port);
            nm_info("REGISTER_SS from %s:%u -> port=%u", ci->peer_ip, ci->peer_port, port);
            proto_send_ok(fd);
            
            // Receive file synchronization list from SS
            char sync_line[PROTO_MAX_LINE];
            ssize_t m = su_recv_line(fd, sync_line, sizeof(sync_line));
            if (m > 0 && str_startswith(sync_line, "SYNC_FILES ")) {
                int file_count = atoi(sync_line + 11);
                nm_info("SS %s:%u syncing %d files", ci->peer_ip, port, file_count);
                
                pthread_mutex_lock(&G_ST->state_mutex);
                for (int i = 0; i < file_count; i++) {
                    char filename[PROTO_MAX_LINE];
                    ssize_t fn = su_recv_line(fd, filename, sizeof(filename));
                    if (fn <= 0) break;
                    str_trim(filename);
                    
                    // Check if NM already knows about this file
                    FileMeta *existing = nm_get_file(G_ST, filename);
                    if (!existing) {
                        // Create metadata entry for discovered file
                        FileMeta *fm = (FileMeta*)calloc(1, sizeof(FileMeta));
                        fm->name = strdup(filename);
                        fm->owner = strdup("unknown");  // Will be updated on first access
                        fm->created = fm->modified = fm->last_access = time(NULL);
                        
                        // Add this SS as storage location
                        StorageServerRef *ssr = (StorageServerRef*)calloc(1, sizeof(StorageServerRef));
                        ssr->host = strdup(ci->peer_ip);
                        ssr->port = port;
                        fm->storage_servers = ssr;
                        
                        // Grant owner RW access (will be corrected on first use)
                        nm_acl_grant(fm, "unknown", true);
                        
                        hm_put(G_ST->files, fm->name, fm, NULL);
                        nm_info("Discovered file from SS: %s", filename);
                    } else {
                        // File exists - check if this SS is in the list
                        bool found = false;
                        StorageServerRef *ssr = existing->storage_servers;
                        while (ssr) {
                            if (strcmp(ssr->host, ci->peer_ip) == 0 && ssr->port == port) {
                                found = true;
                                break;
                            }
                            ssr = ssr->next;
                        }
                        
                        // Add this SS if not already listed
                        if (!found) {
                            StorageServerRef *new_ssr = (StorageServerRef*)calloc(1, sizeof(StorageServerRef));
                            new_ssr->host = strdup(ci->peer_ip);
                            new_ssr->port = port;
                            new_ssr->next = existing->storage_servers;
                            existing->storage_servers = new_ssr;
                            nm_info("Added SS to existing file: %s", filename);
                        }
                    }
                }
                nm_state_save(G_ST);  // Persist discovered files
                pthread_mutex_unlock(&G_ST->state_mutex);
                
                proto_send_ok(fd);  // Acknowledge sync completion
            }
        }
        su_close(fd);
    } else {
        // Treat as client and process the first line followed by the rest, mirroring handle_client
        char username[128] = "";
        char current[PROTO_MAX_LINE]; snprintf(current, sizeof(current), "%s", first);
        char line[PROTO_MAX_LINE];
        int have_current = 1;
        while (1) {
            if (!have_current) {
                ssize_t m = su_recv_line(fd, current, sizeof(current));
                if (m == -2 || m <= 0) break;
            }
            have_current = 0;
            str_trim(current);
            if (!*current) continue;
            nm_info("REQ user=%s from %s:%u -> %s", *username?username:"-", ci->peer_ip, ci->peer_port, current);
            char *tokens[8]; char tmp2[PROTO_MAX_LINE];
            snprintf(tmp2, sizeof(tmp2), "%s", current);
            int tc2 = str_split_ws(tmp2, tokens, 8);
            if (tc2 <= 0) { proto_send_err(fd, ERR_BAD_REQUEST, "Empty"); continue; }

            if (strcmp(tokens[0], "REGISTER") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing username"); continue; }
                snprintf(username, sizeof(username), "%s", tokens[1]);
                nm_register_user(G_ST, username);
                nm_info("Client registered: %s", username);
                proto_send_ok(fd);
                continue;
            }
            if (!*username) { proto_send_err(fd, ERR_UNAUTHORIZED, "Register first"); continue; }

            // Duplicate of core client handler, simplified to avoid extra refactor
            if (strcmp(tokens[0], "LIST") == 0) {
                proto_send_ok(fd);
                for (size_t i = 0; i < G_ST->users->nbuckets; ++i) {
                    HMEntry *e = G_ST->users->buckets[i];
                    while (e) { su_send_line(fd, e->key); e = e->next; }
                }
                su_send_line(fd, ".");
            } else if (strcmp(tokens[0], "VIEW") == 0) {
                int all = 0, detailed = 0;
                for (int i = 1; i < tc2; ++i) {
                    if (strcmp(tokens[i], "-a") == 0) { all = 1; continue; }
                    if (strcmp(tokens[i], "-l") == 0) { detailed = 1; continue; }
                    if (tokens[i][0] == '-') {
                        for (const char *p = tokens[i] + 1; *p; ++p) {
                            if (*p == 'a') all = 1;
                            else if (*p == 'l') detailed = 1;
                        }
                    }
                }
                proto_send_ok(fd);
                if (detailed) {
                    su_send_line(fd, "---------------------------------------------------------");
                    su_send_line(fd, "| Filename   | Words | Chars | Last Access        | Owner |");
                    su_send_line(fd, "---------------------------------------------------------");
                }
                for (size_t i = 0; i < G_ST->files->nbuckets; ++i) {
                    HMEntry *e = G_ST->files->buckets[i];
                    while (e) {
                        FileMeta *fm = (FileMeta*)e->value;
                        if (all || nm_user_has_read(fm, username)) {
                            if (detailed) {
                                char b[512], ts[64];
                                format_time(fm->last_access, ts, sizeof(ts));
                                snprintf(b, sizeof(b), "| %-10s | %5zu | %5zu | %-18s | %-5s |", fm->name, fm->words, fm->chars, ts, fm->owner);
                                su_send_line(fd, b);
                            } else su_send_line(fd, fm->name);
                        }
                        e = e->next;
                    }
                }
                if (detailed) su_send_line(fd, "---------------------------------------------------------");
                su_send_line(fd, ".");
            } else if (strcmp(tokens[0], "CREATE") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                if (strlen(tokens[1]) > 255) { proto_send_err(fd, ERR_BAD_REQUEST, "Filename too long"); continue; }
                pthread_mutex_lock(&G_ST->state_mutex);
                if (nm_get_file(G_ST, tokens[1])) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_CONFLICT, "File exists"); continue; }
                StorageServer *ss = nm_pick_ss(G_ST);
                if (!ss) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_INTERNAL, "No storage server"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "CREATE %s %s", tokens[1], username);
                
                // Create file metadata with multiple storage servers
                FileMeta *fm = nm_create_file(G_ST, tokens[1], username);
                if (!fm || !fm->storage_servers) {
                    pthread_mutex_unlock(&G_ST->state_mutex);
                    proto_send_err(fd, ERR_INTERNAL, "No storage servers available");
                    continue;
                }
                
                // Send CREATE request to all selected storage servers
                int success_count = 0;
                StorageServerRef *ssr = fm->storage_servers;
                while (ssr) {
                    int rc = ss_send_simple(ssr->host, ssr->port, req, NULL);
                    if (rc == 0) success_count++;
                    ssr = ssr->next;
                }
                
                if (success_count > 0) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_text_block(fd, "File Created Successfully!"); }
                else { nm_delete_file(G_ST, tokens[1]); pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_INTERNAL, "Failed to create file"); }
            } else if (strcmp(tokens[0], "READ") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (!nm_user_has_read(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No access"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "READ %s", fm->name);
                char *text = NULL; int rc = ss_send_to_all(fm, req, &text);
                if (rc == 0) {
                    pthread_mutex_lock(&G_ST->state_mutex);
                    update_stats_from_text(fm, text, username);
                    nm_state_save(G_ST);
                    pthread_mutex_unlock(&G_ST->state_mutex);
                    proto_send_text_block(fd, text);
                    free(text);
                } else proto_send_err(fd, ERR_INTERNAL, "SS error");
            } else if (strcmp(tokens[0], "DELETE") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (strcmp(fm->owner, username) != 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner only"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "DELETE %s", fm->name);
                char *errtxt = NULL; int rc = ss_send_to_all(fm, req, &errtxt);
                if (rc == 0) {
                    pthread_mutex_lock(&G_ST->state_mutex);
                    nm_delete_file(G_ST, fm->name);
                    pthread_mutex_unlock(&G_ST->state_mutex);
                    proto_send_text_block(fd, "File deleted successfully!");
                } else {
                    if (errtxt && strncmp(errtxt, "ERR", 3) == 0) {
                        const char *msg = strstr(errtxt, " ");
                        msg = msg ? strstr(msg+1, " ") : NULL;
                        if (msg && *msg) {
                            msg++;
                            if (strstr(msg, "Locked")) proto_send_err(fd, ERR_LOCKED, msg);
                            else if (strstr(msg, "No file")) proto_send_err(fd, ERR_NOT_FOUND, msg);
                            else proto_send_err(fd, ERR_INTERNAL, msg);
                        } else proto_send_err(fd, ERR_INTERNAL, "SS error");
                    } else proto_send_err(fd, ERR_INTERNAL, "SS error");
                }
                free(errtxt);
            } else if (strcmp(tokens[0], "INFO") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                proto_send_ok(fd);
                char b[512], ts[64];
                snprintf(b, sizeof(b), "File: %s", fm->name); su_send_line(fd, b);
                snprintf(b, sizeof(b), "Owner: %s", fm->owner); su_send_line(fd, b);
                format_time(fm->created, ts, sizeof(ts)); snprintf(b, sizeof(b), "Created: %s", ts); su_send_line(fd, b);
                format_time(fm->modified, ts, sizeof(ts)); snprintf(b, sizeof(b), "Last Modified: %s", ts); su_send_line(fd, b);
                snprintf(b, sizeof(b), "Size: %zu bytes", fm->chars); su_send_line(fd, b);
                if (fm->last_accessor) { format_time(fm->last_access, ts, sizeof(ts)); snprintf(b, sizeof(b), "Last Accessed: %s by %s", ts, fm->last_accessor); su_send_line(fd, b); }
                su_send_line(fd, "Access:");
                for (Access *a = fm->acl; a; a = a->next) { snprintf(b, sizeof(b), "  %s (%s)", a->user, a->can_write?"RW":"R"); su_send_line(fd, b); }
                su_send_line(fd, ".");
            } else if (strcmp(tokens[0], "ADDACCESS") == 0) {
                if (tc2 < 4) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: ADDACCESS -R|-W <file> <user>"); continue; }
                bool write = strcmp(tokens[1], "-W") == 0;
                if (!write && strcmp(tokens[1], "-R") != 0) { proto_send_err(fd, ERR_BAD_REQUEST, "Flag"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[2]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (strcmp(fm->owner, username) != 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner only"); continue; }
                // Validate that target user exists
                if (!nm_user_exists(G_ST, tokens[3])) {
                    proto_send_err(fd, ERR_NOT_FOUND, "Invalid user or user does not exist");
                    continue;
                }
                pthread_mutex_lock(&G_ST->state_mutex);
                bool has_read = nm_user_has_read(fm, tokens[3]);
                bool has_write = nm_user_has_write(fm, tokens[3]);
                if (write) {
                    if (has_write) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_CONFLICT, "User already has this access"); continue; }
                    nm_acl_grant(fm, tokens[3], true);
                    nm_state_save(G_ST);
                    pthread_mutex_unlock(&G_ST->state_mutex);
                    proto_send_text_block(fd, has_read ? "Access upgraded to write" : "Access granted successfully!");
                } else {
                    if (has_read) { pthread_mutex_unlock(&G_ST->state_mutex); proto_send_err(fd, ERR_CONFLICT, "User already has this access"); continue; }
                    nm_acl_grant(fm, tokens[3], false);
                    nm_state_save(G_ST);
                    pthread_mutex_unlock(&G_ST->state_mutex);
                    proto_send_text_block(fd, "Access granted successfully!");
                }
            } else if (strcmp(tokens[0], "REMACCESS") == 0) {
                if (tc2 < 3) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: REMACCESS <file> <user>"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (strcmp(fm->owner, username) != 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner only"); continue; }
                if (strcmp(fm->owner, tokens[2]) == 0) { proto_send_err(fd, ERR_FORBIDDEN, "Owner cannot remove their own access."); continue; }
                pthread_mutex_lock(&G_ST->state_mutex);
                if (!nm_user_has_read(fm, tokens[2])) { pthread_mutex_unlock(&G_ST->state_mutex); char emsg[256]; snprintf(emsg, sizeof(emsg), "User %s never had this access", tokens[2]); proto_send_err(fd, ERR_NOT_FOUND, emsg); continue; }
                nm_acl_revoke(fm, tokens[2]);
                nm_state_save(G_ST);
                pthread_mutex_unlock(&G_ST->state_mutex);
                proto_send_text_block(fd, "Access removed successfully!");
            } else if (strcmp(tokens[0], "WRITE") == 0) {
                if (tc2 < 3) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: WRITE <file> <sentence_index>"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (!nm_user_has_write(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No write access"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "WRITE %s %s %s", fm->name, tokens[2], username);
                
                StorageServerRef *server = get_available_server(fm);
                if (!server) { proto_send_err(fd, ERR_INTERNAL, "No available servers"); continue; }
                
                int fdss = su_connect(server->host, server->port);
                if (fdss < 0) { proto_send_err(fd, ERR_INTERNAL, "SS connect"); continue; }
                if (su_send_line(fdss, req) < 0) { su_close(fdss); proto_send_err(fd, ERR_INTERNAL, "SS send"); continue; }
                char resp0[PROTO_MAX_LINE];
                ssize_t r00 = su_recv_line(fdss, resp0, sizeof(resp0));
                if (r00 <= 0) { su_close(fdss); proto_send_err(fd, ERR_INTERNAL, "SS no response"); continue; }
                if (strncmp(resp0, "ERR", 3) == 0) { proto_send_err(fd, ERR_CONFLICT, resp0 + 4); su_close(fdss); continue; }
                proto_send_ok(fd);
                while (1) {
                    ssize_t m = su_recv_line(fd, line, sizeof(line));
                    if (m <= 0) { su_close(fdss); break; }
                    if (su_send_line(fdss, line) < 0) { su_close(fdss); break; }
                    if (strcmp(line, "ETIRW") == 0) {
                        char resp2[PROTO_MAX_LINE];
                        ssize_t r = su_recv_line(fdss, resp2, sizeof(resp2));
                        su_close(fdss);
                        if (r > 0 && strncmp(resp2, "OK", 2) == 0) {
                            // Update stats with fresh content
                            char req2[PROTO_MAX_LINE]; snprintf(req2, sizeof(req2), "READ %s", fm->name);
                            char *txt2 = NULL; int rc2 = ss_send_to_all(fm, req2, &txt2);
                            if (rc2 == 0 && txt2) { pthread_mutex_lock(&G_ST->state_mutex); update_stats_from_text(fm, txt2, username); nm_state_save(G_ST); pthread_mutex_unlock(&G_ST->state_mutex); free(txt2); }
                            proto_send_text_block(fd, "Write successful");
                        }
                        else if (r > 0 && strncmp(resp2, "ERR", 3) == 0) proto_send_err(fd, ERR_RANGE, resp2 + 4);
                        else proto_send_err(fd, ERR_INTERNAL, "Write failed");
                        break;
                    }
                }
            } else if (strcmp(tokens[0], "UNDO") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (!nm_user_has_write(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No write access"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "UNDO %s", fm->name);
                int rc = ss_send_to_all(fm, req, NULL);
                if (rc == 0) proto_send_text_block(fd, "Undo Successful!"); else proto_send_err(fd, ERR_INTERNAL, "Undo failed");
            } else if (strcmp(tokens[0], "STREAM") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (!nm_user_has_read(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No access"); continue; }
                
                StorageServerRef *server = get_available_server(fm);
                if (!server) { proto_send_err(fd, ERR_INTERNAL, "No available servers"); continue; }
                
                int fdss = su_connect(server->host, server->port);
                if (fdss < 0) { proto_send_err(fd, ERR_INTERNAL, "SS connect"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "STREAM %s", fm->name);
                su_send_line(fdss, req);
                proto_send_ok(fd);
                while (1) {
                    ssize_t m = su_recv_line(fdss, line, sizeof(line));
                    if (m <= 0) { proto_send_err(fd, ERR_INTERNAL, "Storage server unavailable during streaming."); break; }
                    su_send_line(fd, line);
                    if (strcmp(line, ".") == 0) break;
                }
                su_close(fdss);
                pthread_mutex_lock(&G_ST->state_mutex);
                fm->last_access = time(NULL);
                free(fm->last_accessor); fm->last_accessor = strdup(username);
                nm_state_save(G_ST);
                pthread_mutex_unlock(&G_ST->state_mutex);
            } else if (strcmp(tokens[0], "EXEC") == 0) {
                if (tc2 < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
                FileMeta *fm = nm_get_file(G_ST, tokens[1]);
                if (!fm) { proto_send_err(fd, ERR_NOT_FOUND, "No such file"); continue; }
                if (!nm_user_has_read(fm, username)) { proto_send_err(fd, ERR_FORBIDDEN, "No access"); continue; }
                char req[PROTO_MAX_LINE]; snprintf(req, sizeof(req), "READ %s", fm->name);
                char *text = NULL; int rc = ss_send_to_all(fm, req, &text);
                if (rc != 0) { proto_send_err(fd, ERR_INTERNAL, "SS error"); continue; }
                if (!text) text = strdup("");
                int exit_code = 0; char *out = exec_capture_bash(text, &exit_code);
                free(text);
                if (!out) { proto_send_err(fd, ERR_INTERNAL, "Exec failed"); continue; }
                proto_send_text_block(fd, out);
                free(out);
            } else {
                proto_send_err(fd, ERR_BAD_REQUEST, "Unknown command");
            }
        }
        
        // Handle user logout when connection closes
        if (*username) {
            pthread_mutex_lock(&G_ST->state_mutex);
            nm_user_logout(G_ST, username);
            pthread_mutex_unlock(&G_ST->state_mutex);
            nm_info("Client disconnected: %s", username);
        }
        
        su_close(fd);
    }
    free(ci);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <port> <data_dir>\n", argv[0]);
        return 1;
    }
    uint16_t port = (uint16_t)atoi(argv[1]);
    const char *data_dir = argv[2];

    log_init("nm.log");
    G_ST = nm_state_load(data_dir);

    int sfd = su_listen(port, BACKLOG);
    if (sfd < 0) { perror("listen"); return 1; }
                nm_info("NM listening on port %u", port);

    while (1) {
        ConnInfo *ci = (ConnInfo*)calloc(1, sizeof(ConnInfo));
        ci->fd = su_accept(sfd, ci->peer_ip, sizeof(ci->peer_ip), &ci->peer_port);
        if (ci->fd < 0) { free(ci); if (errno==EINTR) continue; perror("accept"); break; }
        pthread_t th; pthread_create(&th, NULL, conn_thread, ci); pthread_detach(th);
    }

    nm_state_save(G_ST);
    nm_state_free(G_ST);
    log_close();
    return 0;
}
