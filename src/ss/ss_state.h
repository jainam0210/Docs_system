#ifndef SS_STATE_H
#define SS_STATE_H

#include <stdbool.h>
#include <stdint.h>

#include "../common/hashmap.h"

typedef struct FileRec {
    char *name;
    char *path;      // content path
    char *prev_path; // undo previous version
    bool locked;
    int locked_idx;
    char locked_by[128];
} FileRec;

typedef struct SSState {
    char root[512];
    HashMap *files; // name -> FileRec*
} SSState;

SSState *ss_state_load(const char *root);
void ss_state_free(SSState *st);
FileRec *ss_get_or_create_file(SSState *st, const char *name);
FileRec *ss_get_file(SSState *st, const char *name);
int ss_delete_file(SSState *st, const char *name);

#endif // SS_STATE_H
