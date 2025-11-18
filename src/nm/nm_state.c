#include "nm_state.h"
#include "../common/file_utils.h"
#include "../common/log.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static void free_storage_server_ref(StorageServerRef *ssr) {
    while (ssr) {
        StorageServerRef *next = ssr->next;
        free(ssr->host);
        free(ssr);
        ssr = next;
    }
}

static void free_filemeta(void *p) {
    if (!p) return;
    FileMeta *f = (FileMeta*)p;
    Access *a = f->acl;
    while (a) { Access *n = a->next; free(a->user); free(a); a = n; }
    free(f->name);
    free(f->owner);
    if (f->last_accessor) { free(f->last_accessor); f->last_accessor = NULL; }
    free_storage_server_ref(f->storage_servers);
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
    pthread_mutex_init(&st->state_mutex, NULL);

    // simplistic persistence: one index file listing files and minimal metadata
    char idx[1024]; snprintf(idx, sizeof(idx), "%s/index.tsv", data_dir);
    size_t len; char *data = fu_read_all(idx, &len);
    if (!data) return st; // empty

    char *line = strtok(data, "\n");
    while (line) {
        // name\towner\tservers (where servers is host1:port1,host2:port2,host3:port3)
        char name[256], owner[256], servers[1024];
        if (sscanf(line, "%255[^\t]\t%255[^\t]\t%1023[^\t\n]", name, owner, servers) == 3) {
            FileMeta *fm = (FileMeta*)calloc(1, sizeof(FileMeta));
            fm->name = strdup(name);
            fm->owner = strdup(owner);
            fm->created = fm->modified = fm->last_access = time(NULL);
            
            // Parse storage servers
            char *server_token = strtok(servers, ",");
            StorageServerRef *prev_ssr = NULL;
            while (server_token) {
                char host[256]; int port;
                if (sscanf(server_token, "%255[^:]:%d", host, &port) == 2) {
                    StorageServerRef *ssr = (StorageServerRef*)calloc(1, sizeof(StorageServerRef));
                    ssr->host = strdup(host);
                    ssr->port = (uint16_t)port;
                    if (!fm->storage_servers) {
                        fm->storage_servers = ssr;
                    } else {
                        prev_ssr->next = ssr;
                    }
                    prev_ssr = ssr;
                }
                server_token = strtok(NULL, ",");
            }
            
            hm_put(st->files, fm->name, fm, NULL);
            // grant owner RW by default
            nm_acl_grant(fm, owner, true);
        }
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
            fprintf(f, "%s\t%s\t", fm->name, fm->owner);
            
            // Write storage servers as comma-separated list
            StorageServerRef *ssr = fm->storage_servers;
            bool first = true;
            while (ssr) {
                if (!first) fprintf(f, ",");
                fprintf(f, "%s:%u", ssr->host, ssr->port);
                first = false;
                ssr = ssr->next;
            }
            fprintf(f, "\n");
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
    pthread_mutex_destroy(&st->state_mutex);
    free(st);
}

FileMeta *nm_get_file(NMState *st, const char *name) {
    return (FileMeta*)hm_get(st->files, name);
}

FileMeta *nm_create_file(NMState *st, const char *name, const char *owner) {
    FileMeta *fm = (FileMeta*)calloc(1, sizeof(FileMeta));
    fm->name = strdup(name);
    fm->owner = strdup(owner);
    fm->created = fm->modified = fm->last_access = time(NULL);
    
    // Pick 3 storage servers for this file
    fm->storage_servers = nm_pick_storage_servers(st, 3);
    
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

StorageServerRef *nm_pick_storage_servers(NMState *st, int count) {
    if (!st->ss_list || count <= 0) return NULL;
    
    // Count available storage servers
    int total_servers = 0;
    StorageServer *s = st->ss_list;
    while (s) {
        total_servers++;
        s = s->next;
    }
    
    if (total_servers == 0) return NULL;
    
    // Pick up to 'count' servers (or all available if less than count)
    int servers_to_pick = (count < total_servers) ? count : total_servers;
    
    // Create array of available servers for random selection
    StorageServer **servers = malloc(total_servers * sizeof(StorageServer*));
    s = st->ss_list;
    for (int i = 0; i < total_servers; i++) {
        servers[i] = s;
        s = s->next;
    }
    
    // Shuffle and pick first 'servers_to_pick' servers
    srand(time(NULL));
    for (int i = 0; i < total_servers - 1; i++) {
        int j = i + rand() % (total_servers - i);
        StorageServer *temp = servers[i];
        servers[i] = servers[j];
        servers[j] = temp;
    }
    
    // Create linked list of selected servers
    StorageServerRef *head = NULL, *prev = NULL;
    for (int i = 0; i < servers_to_pick; i++) {
        StorageServerRef *ssr = (StorageServerRef*)calloc(1, sizeof(StorageServerRef));
        ssr->host = strdup(servers[i]->host);
        ssr->port = servers[i]->port;
        ssr->id = servers[i]->id;
        
        if (!head) {
            head = ssr;
        } else {
            prev->next = ssr;
        }
        prev = ssr;
    }
    
    free(servers);
    return head;
}

StorageServerRef *nm_get_available_server(FileMeta *fm) {
    // Return the first available server from the file's storage servers
    // In a real implementation, this would check server health
    return fm->storage_servers;
}

StorageServer *nm_pick_ss(NMState *st) {
    // Legacy function - return first available server
    return st->ss_list;
}
