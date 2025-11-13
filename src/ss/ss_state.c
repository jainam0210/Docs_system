#include "ss_state.h"
#include "../common/file_utils.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

static void free_frec(void *p) {
    FileRec *fr = (FileRec*)p;
    if (!fr) return;
    // Free all locks
    SentenceLock *lock = fr->locks;
    while (lock) {
        SentenceLock *next = lock->next;
        free(lock);
        lock = next;
    }
    // Free all undo flashcards
    UndoFlashcard *undo = fr->undo_stack;
    while (undo) {
        UndoFlashcard *next = undo->next;
        free(undo->content);
        free(undo);
        undo = next;
    }
    free(fr->name);
    free(fr->path);
    free(fr->prev_path);
    free(fr);
}

SSState *ss_state_load(const char *root) {
    SSState *st = (SSState*)calloc(1, sizeof(SSState));
    snprintf(st->root, sizeof(st->root), "%s", root);
    char files_dir[1024]; snprintf(files_dir, sizeof(files_dir), "%s/files", root);
    fu_mkdirs(files_dir);
    st->files = hm_create(1024);
    return st;
}

void ss_state_free(SSState *st) {
    hm_free(st->files, free_frec);
    free(st);
}

FileRec *ss_get_or_create_file(SSState *st, const char *name) {
    FileRec *fr = (FileRec*)hm_get(st->files, name);
    if (fr) return fr;
    fr = (FileRec*)calloc(1, sizeof(FileRec));
    fr->name = strdup(name);
    char p[1024]; snprintf(p, sizeof(p), "%s/files/%s", st->root, name);
    fr->path = strdup(p);
    char q[1024]; snprintf(q, sizeof(q), "%s/files/.%s.prev", st->root, name);
    fr->prev_path = strdup(q);
    fr->locks = NULL;  // Initialize lock list as empty
    fr->undo_stack = NULL;  // Initialize undo stack as empty
    hm_put(st->files, fr->name, fr, NULL);
    if (!fu_exists(fr->path)) fu_write_all(fr->path, "", 0);
    return fr;
}

FileRec *ss_get_file(SSState *st, const char *name) {
    return (FileRec*)hm_get(st->files, name);
}

int ss_delete_file(SSState *st, const char *name) {
    void *oldv = NULL;
    if (!hm_remove(st->files, name, &oldv)) return -1;
    FileRec *fr = (FileRec*)oldv;
    // remove files from disk
    remove(fr->path);
    remove(fr->prev_path);
    free_frec(fr);
    return 0;
}
