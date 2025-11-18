#ifndef NM_STATE_H
#define NM_STATE_H

#include <stdint.h>
#include <pthread.h>
#include <stdbool.h>
#include <time.h>
#include "../common/hashmap.h"

typedef struct Access {
    char *user;
    bool can_write; // implies read
    struct Access *next;
} Access;

typedef struct StorageServerRef {
    char *host;
    uint16_t port;
    int id;
    struct StorageServerRef *next;
} StorageServerRef;

typedef struct FileMeta {
    char *name;
    char *owner;
    size_t words;
    size_t chars;
    time_t created;
    time_t modified;
    time_t last_access;
    char *last_accessor;
    StorageServerRef *storage_servers; // List of 3 storage servers for this file
    Access *acl;
} FileMeta;

typedef struct StorageServer {
    char *host;
    uint16_t port;
    int id;
    struct StorageServer *next;
} StorageServer;

typedef struct NMState {
    HashMap *files; // key: filename -> FileMeta*
    HashMap *users; // username -> (void*)1
    StorageServer *ss_list;
    int next_ss_id;
    char data_dir[512];
    pthread_mutex_t state_mutex; // protects files/users/meta modifications & persistence
} NMState;

NMState *nm_state_load(const char *data_dir);
void nm_state_save(NMState *st);
void nm_state_free(NMState *st);

FileMeta *nm_get_file(NMState *st, const char *name);
FileMeta *nm_create_file(NMState *st, const char *name, const char *owner);
StorageServerRef *nm_pick_storage_servers(NMState *st, int count);
StorageServerRef *nm_get_available_server(FileMeta *fm);
bool nm_delete_file(NMState *st, const char *name);

bool nm_user_has_read(FileMeta *fm, const char *user);
bool nm_user_has_write(FileMeta *fm, const char *user);
void nm_acl_grant(FileMeta *fm, const char *user, bool write);
void nm_acl_revoke(FileMeta *fm, const char *user);

void nm_register_user(NMState *st, const char *user);
bool nm_user_exists(NMState *st, const char *user);
void nm_add_ss(NMState *st, const char *host, uint16_t port);
StorageServer *nm_pick_ss(NMState *st);

#endif // NM_STATE_H
