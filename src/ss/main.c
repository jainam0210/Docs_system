#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

#include "../common/socket_utils.h"
#include "../common/protocol.h"
#include "../common/strutils.h"
#include "../common/errors.h"
#include "../common/log.h"
#include "../common/file_utils.h"
#include "ss_state.h"
#include "sentence.h"
#include <ctype.h>

#define BACKLOG 64

static SSState *G_ST = NULL;
static char G_NM_HOST[128];
static uint16_t G_NM_PORT = 0;
static uint16_t G_SS_PORT = 0;

static int register_with_nm_retry(const char *nm_host, uint16_t nm_port, uint16_t ss_port) {
    // Try to register up to 30 times (~30s), 1s between attempts
    for (int i = 0; i < 30; ++i) {
        int nfd = su_connect(nm_host, nm_port);
        if (nfd >= 0) {
            char reg[256]; snprintf(reg, sizeof(reg), "REGISTER_SS %u", ss_port);
            if (su_send_line(nfd, reg) >= 0) {
                char resp[PROTO_MAX_LINE];
                ssize_t n = su_recv_line(nfd, resp, sizeof(resp));
                su_close(nfd);
                if (n > 0 && strncmp(resp, "OK", 2) == 0) {
                    log_info("Registered to NM %s:%u for port %u", nm_host, nm_port, ss_port);
                    return 0;
                }
            } else {
                su_close(nfd);
            }
        }
        log_info("Register to NM failed, retrying...");
        sleep(1);
    }
    log_error("Failed to register to NM after retries");
    return -1;
}

typedef struct { int fd; char ip[64]; uint16_t port; } SSConn;

static void *client_thread(void *arg) {
    SSConn *ci = (SSConn*)arg;
    int fd = ci->fd;
    char line[PROTO_MAX_LINE];
    while (1) {
        ssize_t n = su_recv_line(fd, line, sizeof(line));
        if (n == -2 || n <= 0) break;
        str_trim(line);
        if (!*line) continue;
        log_info("REQ from %s:%u -> %s", ci->ip, ci->port, line);
        char tmp[PROTO_MAX_LINE]; snprintf(tmp, sizeof(tmp), "%s", line);
        char *tok[8]; int tc = str_split_ws(tmp, tok, 8);
        if (tc <= 0) { proto_send_err(fd, ERR_BAD_REQUEST, "Empty"); continue; }

        if (strcmp(tok[0], "CREATE") == 0) {
            if (tc < 3) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: CREATE <file> <owner>"); continue; }
            FileRec *fr = ss_get_or_create_file(G_ST, tok[1]);
            // backup current only if non-empty
            fu_write_all(fr->path, "", 0);
            proto_send_ok(fd);
            su_send_line(fd, ".");
        } else if (strcmp(tok[0], "READ") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileRec *fr = ss_get_or_create_file(G_ST, tok[1]);
            size_t len; char *data = fu_read_all(fr->path, &len);
            if (!data) { proto_send_err(fd, ERR_INTERNAL, "Read fail"); continue; }
            log_info("READ %s -> %zu bytes", tok[1], data ? strlen(data) : 0UL);
            proto_send_text_block(fd, data);
            free(data);
        } else if (strcmp(tok[0], "DELETE") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileRec *fr = ss_get_file(G_ST, tok[1]);
            if (!fr) {
                // If not loaded in-memory, check on-disk existence (e.g., after SS restart)
                char path[1024]; snprintf(path, sizeof(path), "%s/files/%s", G_ST->root, tok[1]);
                if (fu_exists(path)) {
                    fr = ss_get_or_create_file(G_ST, tok[1]);
                } else {
                    proto_send_err(fd, ERR_NOT_FOUND, "No file");
                    continue;
                }
            }
            if (fr->locked) { proto_send_err(fd, ERR_LOCKED, "Locked"); continue; }
            if (ss_delete_file(G_ST, tok[1]) == 0) {
                log_info("DELETE %s -> OK", tok[1]);
            }
            proto_send_ok(fd); su_send_line(fd, ".");
    } else if (strcmp(tok[0], "WRITE") == 0) {
            if (tc < 4) { proto_send_err(fd, ERR_BAD_REQUEST, "Usage: WRITE <file> <sentence_index> <user>"); continue; }
            const char *fname = tok[1]; int sidx = atoi(tok[2]); const char *user = tok[3];
            FileRec *fr = ss_get_or_create_file(G_ST, fname);
            if (fr->locked && (fr->locked_idx != sidx || strcmp(fr->locked_by, user)!=0)) {
                proto_send_err(fd, ERR_LOCKED, "Sentence locked");
                continue;
            }
            // Load current content and sentence count to validate sidx
            size_t len0; char *content = fu_read_all(fr->path, &len0); if (!content) content = strdup("");
            const char *beg0[2048]; size_t sl0[2048];
            int sc0 = split_sentences(content, beg0, sl0, 2048);
            if (sidx < 0 || sidx > sc0) {
                free(content);
                proto_send_err(fd, ERR_RANGE, "Sentence index out of range.");
                continue;
            }
            // lock
            fr->locked = true; fr->locked_idx = sidx; snprintf(fr->locked_by, sizeof(fr->locked_by), "%s", user);
            log_info("WRITE lock %s sidx=%d by %s", fname, sidx, user);
            // backup current for undo (once per session)
            if (!fu_exists(fr->prev_path)) fu_copy_file(fr->path, fr->prev_path);
            // ack lock acceptance
            su_send_line(fd, "OK");
            // Buffer edit lines until ETIRW
            typedef struct { int idx; char *text; } Edit;
            int cap = 8, cnt = 0; Edit *edits = (Edit*)malloc(sizeof(Edit)*cap);
            int last_idx_seen = -2147483647; int increasing = 1;
            char edit[PROTO_MAX_LINE];
            while (1) {
                ssize_t m = su_recv_line(fd, edit, sizeof(edit));
                if (m <= 0) {
                    // client/NM disconnected mid-write; unlock and discard changes
                    fr->locked = false; fr->locked_idx = -1; fr->locked_by[0] = '\0';
                    free(content);
                    // do not send response, connection is gone
                    break;
                }
                if (strcmp(edit, "ETIRW") == 0) {
                    // Commit buffered edits in a single apply step
                    const char *beg[2048]; size_t sl[2048];
                    int sc = split_sentences(content, beg, sl, 2048);

                    // Extract base sentence
                    char *base = NULL;
                    if (sidx >= 0 && sidx < sc) {
                        base = (char*)malloc(sl[sidx]+1);
                        memcpy(base, beg[sidx], sl[sidx]); base[sl[sidx]]='\0';
                    } else {
                        base = strdup("");
                    }

                    // Sort edits by idx ascending
                    if (cnt > 1) {
                        for (int i=1;i<cnt;i++) { if (!(edits[i].idx > edits[i-1].idx)) { increasing = 0; break; } }
                        // simple insertion sort
                        for (int i=1;i<cnt;i++) {
                            Edit e = edits[i]; int j=i-1; while (j>=0 && edits[j].idx > e.idx) { edits[j+1]=edits[j]; j--; } edits[j+1]=e;
                        }
                    }

                    char *new_sent = NULL;
                    if (cnt == 0) {
                        new_sent = strdup(base);
                    } else if (increasing) {
                        // sequence mode: concatenate texts in order and insert once at smallest index
                        size_t total = 0; for (int i=0;i<cnt;i++) total += strlen(edits[i].text) + 1;
                        char *joined = (char*)malloc(total+1); joined[0]='\0';
                        for (int i=0;i<cnt;i++) {
                            if (i>0) strcat(joined, " ");
                            strcat(joined, edits[i].text);
                        }
                        // determine insertion index (clamp later inside helper)
                        int base_idx = edits[0].idx;
                        new_sent = insert_words_into_sentence(base, base_idx, joined);
                        free(joined);
                    } else {
                        // apply one by one on a working buffer
                        char *work = strdup(base);
                        for (int i=0;i<cnt;i++) {
                            char *next = insert_words_into_sentence(work, edits[i].idx, edits[i].text);
                            free(work);
                            work = next;
                        }
                        new_sent = work;
                    }

                    // Rebuild full content with new_sent at position sidx (or append)
                    if (sidx == sc) {
                        size_t newcap = strlen(content) + strlen(new_sent) + 4;
                        char *re = (char*)malloc(newcap); re[0]='\0';
                        if (strlen(content) > 0) {
                            strncat(re, content, newcap - strlen(re) - 1);
                            strncat(re, " ", newcap - strlen(re) - 1);
                        }
                        strncat(re, new_sent, newcap - strlen(re) - 1);
                        free(content); content = re;
                    } else {
                        size_t newcap = strlen(content) + strlen(new_sent) + 64;
                        char *re = (char*)malloc(newcap); re[0]='\0';
                        for (int i=0;i<sc;i++) {
                            if (i==sidx) {
                                strncat(re, new_sent, newcap - strlen(re) - 1);
                            } else {
                                size_t rem = newcap - strlen(re) - 1;
                                size_t copy = sl[i] < rem ? sl[i] : rem;
                                strncat(re, beg[i], copy);
                            }
                            if (i < sc-1) strncat(re, " ", newcap - strlen(re) - 1);
                        }
                        free(content); content = re;
                    }

                    // cleanup
                    free(base);
                    for (int i=0;i<cnt;i++) free(edits[i].text);
                    free(edits);

                    // save and unlock
                    size_t clen = strlen(content);
                    fu_write_all(fr->path, content, clen);
                    fr->locked = false; fr->locked_idx = -1; fr->locked_by[0] = '\0';
                    log_info("WRITE commit %s by %s -> len=%zu", fname, user, clen);
                    free(content);
                    su_send_line(fd, "OK");
                    break;
                }
                // parse: <index> <text>
                char *sp = strchr(edit, ' ');
                if (!sp) continue;
                *sp = '\0'; int widx = atoi(edit); const char *ins = sp + 1;
                if (cnt == cap) { cap *= 2; edits = (Edit*)realloc(edits, sizeof(Edit)*cap); }
                edits[cnt].idx = widx; edits[cnt].text = strdup(ins); cnt++;
                if (widx <= last_idx_seen) {
                    increasing = 0;
                }
                last_idx_seen = widx;
            }
        } else if (strcmp(tok[0], "UNDO") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileRec *fr = ss_get_file(G_ST, tok[1]);
            if (!fr) { proto_send_err(fd, ERR_NOT_FOUND, "No file"); continue; }
            if (!fu_exists(fr->prev_path)) { proto_send_err(fd, ERR_CONFLICT, "No undo"); continue; }
            fu_copy_file(fr->prev_path, fr->path);
            remove(fr->prev_path);
            proto_send_ok(fd); su_send_line(fd, ".");
        } else if (strcmp(tok[0], "STREAM") == 0) {
            if (tc < 2) { proto_send_err(fd, ERR_BAD_REQUEST, "Missing filename"); continue; }
            FileRec *fr = ss_get_or_create_file(G_ST, tok[1]);
            size_t len; char *data = fu_read_all(fr->path, &len); if (!data) data = strdup("");
            proto_send_ok(fd);
            // stream word by word with delay
            char *p = data;
            while (*p) {
                while (*p && isspace((unsigned char)*p)) p++;
                if (!*p) break;
                char *start = p;
                while (*p && !isspace((unsigned char)*p)) p++;
                char c = *p; *p = '\0';
                su_send_line(fd, start);
                if (c) { *p = c; }
                usleep(100000); // 0.1s
            }
            su_send_line(fd, ".");
            free(data);
        } else {
            proto_send_err(fd, ERR_BAD_REQUEST, "Unknown");
        }
    }
    su_close(fd);
    free(ci);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <nm_host> <nm_port> <ss_port> <storage_dir>\n", argv[0]);
        return 1;
    }
    snprintf(G_NM_HOST, sizeof(G_NM_HOST), "%s", argv[1]);
    G_NM_PORT = (uint16_t)atoi(argv[2]);
    G_SS_PORT = (uint16_t)atoi(argv[3]);
    const char *root = argv[4];

    log_init("ss.log");
    G_ST = ss_state_load(root);

    // Register to NM (robust retry)
    register_with_nm_retry(G_NM_HOST, G_NM_PORT, G_SS_PORT);

    int sfd = su_listen(G_SS_PORT, BACKLOG);
    if (sfd < 0) { perror("listen"); return 1; }
    log_info("SS listening on %u", G_SS_PORT);

    while (1) {
        uint16_t pp; char ip[64];
        int cfd = su_accept(sfd, ip, sizeof(ip), &pp);
        if (cfd < 0) { if (errno==EINTR) continue; perror("accept"); break; }
        SSConn *ci = (SSConn*)calloc(1, sizeof(SSConn));
        ci->fd = cfd; snprintf(ci->ip, sizeof(ci->ip), "%s", ip); ci->port = pp;
        pthread_t th; pthread_create(&th, NULL, client_thread, ci); pthread_detach(th);
    }

    ss_state_free(G_ST);
    log_close();
    return 0;
}
