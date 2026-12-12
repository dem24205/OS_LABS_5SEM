#ifndef CACHE_H
#define CACHE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum entry_state {
    ENTRY_DOWNLOADING,
    ENTRY_DONE,
    ENTRY_FAILED
};

struct entry {
    char **chunks;
    size_t n_chunks;
    size_t chunks_cap;
    size_t len;
    enum entry_state state;
    int refs;
    pthread_mutex_t mutex;
    pthread_cond_t cond;

    char *key;
    struct entry *next;
    int in_table;
    uint64_t last_used;
};

struct entry *entry_create(void);
void entry_retain(struct entry *e);
void entry_release(struct entry *e);
int entry_append(struct entry *e, const char *data, size_t n);
void entry_finish(struct entry *e, enum entry_state st);
ssize_t entry_read(struct entry *e, size_t offset, char *out, size_t max);

struct entry *cache_acquire(const char *key, int *created);
void cache_remove(struct entry *e);

int cache_create_monitor(size_t bytes);

int cache_is_shutting_down(void);
void cache_shutdown(void);
void cache_destroy(void);

#endif