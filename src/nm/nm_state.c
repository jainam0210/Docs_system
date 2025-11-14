#include "nm_state.h"
#include "../common/file_utils.h"
#include "../common/log.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static void free_filemeta(void *p) {
    if (!p) return;
    FileMeta *f = (FileMeta*)p;
    Access *a = f->acl;
    while (a) { Access *n = a->next; free(a->user); free(a); a = n; }
    free(f->name); free(f->owner); free(f->last_accessor); free(f->ss_host);
    free(f);
}

NMState *nm_state_load(const char *data_dir) {
    NMState *st = (NMState*)calloc(1, sizeof(NMState));
    snprintf(st->data_dir, sizeof(st->data_dir), "%s", data_dir);
    fu_mkdirs(data_dir);
    st->files = hm_create(2048);
    st->users = hm_create(1024);
    st->ss_list = NULL;
    st->next_ss_id = 1;
    pthread_mutex_init(&st->files_mutex, NULL);

    // simplistic persistence: one index file listing files and minimal metadata
    char idx[1024]; snprintf(idx, sizeof(idx), "%s/index.tsv", data_dir);
    size_t len; char *data = fu_read_all(idx, &len);
    if (!data) return st; // empty

    char *line = strtok(data, "\n");
    while (line) {
        // New format: name\towner\tss_host\tss_port\tacl_list
        // acl_list is optional, comma-separated entries of user:perm, where perm is RW or R
        char *dup = strdup(line);
        char *save = NULL;
        char *t_name = strtok_r(dup, "\t", &save);
        char *t_owner = t_name ? strtok_r(NULL, "\t", &save) : NULL;
        char *t_host = t_owner ? strtok_r(NULL, "\t", &save) : NULL;
        char *t_port = t_host ? strtok_r(NULL, "\t", &save) : NULL;
        char *t_acl  = t_port ? strtok_r(NULL, "\t", &save) : NULL;
        if (t_name && t_owner && t_host && t_port) {
            FileMeta *fm = (FileMeta*)calloc(1, sizeof(FileMeta));
            fm->name = strdup(t_name);
            fm->owner = strdup(t_owner);
            fm->ss_host = strdup(t_host);
            fm->ss_port = (uint16_t)atoi(t_port);
            fm->created = fm->modified = fm->last_access = time(NULL);
            hm_put(st->files, fm->name, fm, NULL);
            // grant owner RW by default
            nm_acl_grant(fm, t_owner, true);
            // parse ACL list if present
            if (t_acl && *t_acl) {
                char *acl_dup = strdup(t_acl);
                char *save2 = NULL;
                char *entry = strtok_r(acl_dup, ",", &save2);
                while (entry) {
                    // entry format: user:perm
                    char *colon = strchr(entry, ':');
                    if (colon && colon != entry) {
                        *colon = '\0';
                        const char *user = entry;
                        const char *perm = colon + 1;
                        bool canw = (strcmp(perm, "RW") == 0 || strcmp(perm, "W") == 0);
                        if (strcmp(user, t_owner) != 0) {
                            nm_acl_grant(fm, user, canw);
                        }
                    }
                    entry = strtok_r(NULL, ",", &save2);
                }
                free(acl_dup);
            }
        }
        free(dup);
        line = strtok(NULL, "\n");
    }
    free(data);
    return st;
}

void nm_state_save(NMState *st) {
    char idx[1024]; snprintf(idx, sizeof(idx), "%s/index.tsv", st->data_dir);
    FILE *f = fopen(idx, "wb"); if (!f) return;
    for (size_t i = 0; i < st->files->nbuckets; ++i) {
        HMEntry *e = st->files->buckets[i];
        while (e) {
            FileMeta *fm = (FileMeta*)e->value;
            // Build ACL list excluding owner (owner is implicitly RW)
            char aclbuf[4096]; aclbuf[0] = '\0';
            for (Access *a = fm->acl; a; a = a->next) {
                if (strcmp(a->user, fm->owner) == 0) continue;
                char entry[512]; snprintf(entry, sizeof(entry), "%s:%s", a->user, a->can_write ? "RW" : "R");
                if (aclbuf[0] != '\0') strncat(aclbuf, ",", sizeof(aclbuf)-strlen(aclbuf)-1);
                strncat(aclbuf, entry, sizeof(aclbuf)-strlen(aclbuf)-1);
            }
            fprintf(f, "%s\t%s\t%s\t%u\t%s\n", fm->name, fm->owner, fm->ss_host ? fm->ss_host : "", fm->ss_port, aclbuf);
            e = e->next;
        }
    }
    fclose(f);
}

void nm_state_free(NMState *st) {
    if (!st) return;
    hm_free(st->files, free_filemeta);
    hm_free(st->users, NULL);
    StorageServer *p = st->ss_list;
    while (p) { StorageServer *n = p->next; free(p->host); free(p); p = n; }
    pthread_mutex_destroy(&st->files_mutex);
    free(st);
}

FileMeta *nm_get_file(NMState *st, const char *name) {
    return (FileMeta*)hm_get(st->files, name);
}

FileMeta *nm_create_file(NMState *st, const char *name, const char *owner, const char *ss_host, uint16_t ss_port) {
    FileMeta *fm = (FileMeta*)calloc(1, sizeof(FileMeta));
    fm->name = strdup(name);
    fm->owner = strdup(owner);
    fm->ss_host = strdup(ss_host);
    fm->ss_port = ss_port;
    fm->created = fm->modified = fm->last_access = time(NULL);
    nm_acl_grant(fm, owner, true);
    hm_put(st->files, fm->name, fm, NULL);
    nm_state_save(st);
    return fm;
}

bool nm_delete_file(NMState *st, const char *name) {
    void *oldv = NULL;
    bool ok = hm_remove(st->files, name, &oldv);
    if (ok && oldv) free_filemeta(oldv);
    if (ok) nm_state_save(st);
    return ok;
}

static Access *find_access(FileMeta *fm, const char *user) {
    for (Access *a = fm->acl; a; a = a->next) {
        if (strcmp(a->user, user) == 0) return a;
    }
    return NULL;
}

bool nm_user_has_read(FileMeta *fm, const char *user) {
    if (!fm || !user) return false;
    if (strcmp(fm->owner, user) == 0) return true;
    Access *a = find_access(fm, user);
    return a != NULL; // read if present
}

bool nm_user_has_write(FileMeta *fm, const char *user) {
    if (!fm || !user) return false;
    if (strcmp(fm->owner, user) == 0) return true;
    Access *a = find_access(fm, user);
    return a && a->can_write;
}

void nm_acl_grant(FileMeta *fm, const char *user, bool write) {
    Access *a = find_access(fm, user);
    if (!a) {
        a = (Access*)calloc(1, sizeof(Access));
        a->user = strdup(user);
        a->next = fm->acl;
        fm->acl = a;
    }
    if (write) a->can_write = true;
}

void nm_acl_revoke(FileMeta *fm, const char *user) {
    Access *prev = NULL; Access *a = fm->acl;
    while (a) {
        if (strcmp(a->user, user) == 0) {
            if (prev) prev->next = a->next; else fm->acl = a->next;
            free(a->user); free(a); return;
        }
        prev = a; a = a->next;
    }
}

void nm_register_user(NMState *st, const char *user) {
    hm_put(st->users, user, (void*)1, NULL);
}

bool nm_user_exists(NMState *st, const char *user) {
    return hm_get(st->users, user) != NULL;
}

void nm_add_ss(NMState *st, const char *host, uint16_t port) {
    StorageServer *ss = (StorageServer*)calloc(1, sizeof(StorageServer));
    ss->host = strdup(host);
    ss->port = port;
    ss->id = st->next_ss_id++;
    ss->next = st->ss_list;
    st->ss_list = ss;
}

StorageServer *nm_pick_ss(NMState *st) {
    // Round-robin load balancing based on number of existing files
    if (!st->ss_list) return NULL;
    
    // Count total SSs
    int count = 0;
    StorageServer *s = st->ss_list;
    while (s) { count++; s = s->next; }
    
    if (count == 0) return NULL;
    if (count == 1) return st->ss_list;
    
    // Use total file count for round-robin
    int file_count = st->files->size;
    
    // Pick SS using modulo
    int target_idx = file_count % count;
    s = st->ss_list;
    for (int i = 0; i < target_idx; i++) {
        s = s->next;
    }
    
    return s;
}
