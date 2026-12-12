#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cache.h"

#define CHUNK_SIZE 65536
#define CHUNKS_INIT_CAP 16
#define GROWTH_FACTOR 2
#define BYTES_PER_KB 1024

#define REFS_NEW_ENTRY 1
#define REFS_HOLDER_TABLE 1
#define REFS_HOLDER_CLIENT 1
#define REFS_HOLDER_LOADER 1
#define REFS_ON_CREATE (REFS_HOLDER_TABLE + REFS_HOLDER_CLIENT + REFS_HOLDER_LOADER)

#define GC_WATERMARK_PERCENT 85
#define PERCENT_TOTAL 100

static struct entry *table_head = NULL;
static pthread_mutex_t table_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t lru_clock = 0;

static size_t total_buf_bytes = 0;
static size_t max_buf_bytes = 0;
static size_t gc_watermark = 0;

static pthread_t monitor_tid;
static pthread_cond_t gc_need_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t gc_done_cond = PTHREAD_COND_INITIALIZER;
static int gc_requested = 0;
static unsigned long gc_epoch = 0;
static size_t gc_needed = 0;

static atomic_int shutting_down = 0;

int cache_is_shutting_down(void) {
    return atomic_load(&shutting_down);
}

static void cache_set_limit(size_t bytes) {
    pthread_mutex_lock(&table_mutex);
    max_buf_bytes = bytes;
    gc_watermark = bytes / PERCENT_TOTAL * GC_WATERMARK_PERCENT;
    fprintf(stderr, "[cache] limit %zu KB, gc from %zu KB\n",
            max_buf_bytes / BYTES_PER_KB, gc_watermark / BYTES_PER_KB);
    pthread_mutex_unlock(&table_mutex);
}


static void wake_monitor(void) {
    if (total_buf_bytes >= gc_watermark) {
        gc_requested = 1;
        pthread_cond_signal(&gc_need_cond);
    }
}

static void wait_for_monitor(size_t need) {
    if (gc_needed < need) {
        gc_needed = need;
    }
    unsigned long my_epoch = gc_epoch;
    gc_requested = 1;
    pthread_cond_signal(&gc_need_cond);
    while (gc_epoch == my_epoch && !cache_is_shutting_down()) {
        pthread_cond_wait(&gc_done_cond, &table_mutex);
    }
}


static int cache_reserve(size_t delta, size_t size_after) {
    pthread_mutex_lock(&table_mutex);

    if (size_after > max_buf_bytes) {
        fprintf(stderr, "[cache] reject entry: would be %zu KB, limit %zu KB\n",
                size_after / BYTES_PER_KB, max_buf_bytes / BYTES_PER_KB);
        pthread_mutex_unlock(&table_mutex);
        return -1;
    }
    if (total_buf_bytes + delta > max_buf_bytes) {
        wait_for_monitor(delta);
        if (total_buf_bytes + delta > max_buf_bytes) {
            fprintf(stderr, "[cache] reject entry: need %zu KB, used %zu of %zu KB, nothing to evict\n",
                    delta / BYTES_PER_KB, total_buf_bytes / BYTES_PER_KB,
                    max_buf_bytes / BYTES_PER_KB);
            pthread_mutex_unlock(&table_mutex);
            return -1;
        }
    }

    total_buf_bytes += delta;
    wake_monitor();
    fprintf(stderr, "[cache] used %zu KB\n", total_buf_bytes / BYTES_PER_KB);
    pthread_mutex_unlock(&table_mutex);
    return 0;
}

static void cache_unreserve(size_t bytes) {
    pthread_mutex_lock(&table_mutex);
    total_buf_bytes -= bytes;
    fprintf(stderr, "[cache] used %zu KB\n", total_buf_bytes / BYTES_PER_KB);
    pthread_mutex_unlock(&table_mutex);
}

static void free_storage(struct entry *e) {
    for (size_t i = 0; i < e->n_chunks; i++) {
        free(e->chunks[i]);
    }
    free(e->chunks);
}

struct entry *entry_create(void) {
    struct entry *e = calloc(1, sizeof(struct entry));
    if (!e) {
        return NULL;
    }
    e->chunks = malloc(CHUNKS_INIT_CAP * sizeof(char *));
    if (!e->chunks) {
        free(e);
        return NULL;
    }
    e->chunks[0] = malloc(CHUNK_SIZE);
    if (!e->chunks[0]) {
        free(e->chunks);
        free(e);
        return NULL;
    }
    e->n_chunks = 1;
    e->chunks_cap = CHUNKS_INIT_CAP;
    e->state = ENTRY_DOWNLOADING;
    e->refs = REFS_NEW_ENTRY;
    int rc = pthread_mutex_init(&e->mutex, NULL);
    if (rc != 0) {
        fprintf(stderr, "[error] pthread_mutex_init: %s (code %d)\n", strerror(rc), rc);
        free_storage(e);
        free(e);
        return NULL;
    }
    rc = pthread_cond_init(&e->cond, NULL);
    if (rc != 0) {
        fprintf(stderr, "[error] pthread_cond_init: %s (code %d)\n", strerror(rc), rc);
        pthread_mutex_destroy(&e->mutex);
        free_storage(e);
        free(e);
        return NULL;
    }
    return e;
}

static void entry_destroy(struct entry *e) {
    cache_unreserve(e->n_chunks * CHUNK_SIZE);
    pthread_mutex_destroy(&e->mutex);
    pthread_cond_destroy(&e->cond);
    free(e->key);
    free_storage(e);
    free(e);
}

void entry_retain(struct entry *e) {
    pthread_mutex_lock(&e->mutex);
    e->refs++;
    pthread_mutex_unlock(&e->mutex);
}

void entry_release(struct entry *e) {
    pthread_mutex_lock(&e->mutex);
    int left = --e->refs;
    pthread_mutex_unlock(&e->mutex);
    if (left == 0) {
        entry_destroy(e);
    }
}

static int add_chunk(struct entry *e) {
    size_t after = (e->n_chunks + 1) * CHUNK_SIZE;
    if (cache_reserve(CHUNK_SIZE, after) != 0) {
        return -1;
    }

    char *c = malloc(CHUNK_SIZE);
    if (!c) {
        fprintf(stderr, "[error] malloc chunk\n");
        cache_unreserve(CHUNK_SIZE);
        return -1;
    }

    pthread_mutex_lock(&e->mutex);
    if (e->n_chunks == e->chunks_cap) {
        size_t new_cap = e->chunks_cap * GROWTH_FACTOR;
        char **na = realloc(e->chunks, new_cap * sizeof(char *));
        if (!na) {
            pthread_mutex_unlock(&e->mutex);
            fprintf(stderr, "[error] realloc chunk array\n");
            free(c);
            cache_unreserve(CHUNK_SIZE);
            return -1;
        }
        e->chunks = na;
        e->chunks_cap = new_cap;
    }
    e->chunks[e->n_chunks++] = c;
    pthread_mutex_unlock(&e->mutex);
    return 0;
}

int entry_append(struct entry *e, const char *data, size_t n) {
    while (n > 0) {
        pthread_mutex_lock(&e->mutex);
        size_t space = e->n_chunks * CHUNK_SIZE - e->len;
        if (space == 0) {
            pthread_mutex_unlock(&e->mutex);
            if (add_chunk(e) != 0) {
                return -1;
            }
            continue;
        }
        size_t k = n < space ? n : space;
        memcpy(e->chunks[e->len / CHUNK_SIZE] + e->len % CHUNK_SIZE, data, k);
        e->len += k;
        pthread_cond_broadcast(&e->cond);
        pthread_mutex_unlock(&e->mutex);
        data += k;
        n -= k;
    }
    return 0;
}

void entry_finish(struct entry *e, enum entry_state st) {
    pthread_mutex_lock(&e->mutex);
    e->state = st;
    pthread_cond_broadcast(&e->cond);
    pthread_mutex_unlock(&e->mutex);
}

ssize_t entry_read(struct entry *e, size_t offset, char *out, size_t max) {
    pthread_mutex_lock(&e->mutex);
    while (e->len == offset && e->state == ENTRY_DOWNLOADING &&
           !cache_is_shutting_down()) {
        pthread_cond_wait(&e->cond, &e->mutex);
    }

    ssize_t r;
    if (e->len > offset) {
        size_t in_chunk = CHUNK_SIZE - offset % CHUNK_SIZE;
        size_t n = e->len - offset;
        if (n > in_chunk) {
            n = in_chunk;
        }
        if (n > max) {
            n = max;
        }
        memcpy(out, e->chunks[offset / CHUNK_SIZE] + offset % CHUNK_SIZE, n);
        r = (ssize_t)n;
    } else if (e->state == ENTRY_DONE) {
        r = 0;
    } else {
        r = -1;
    }
    pthread_mutex_unlock(&e->mutex);
    return r;
}


static void unlink_entry(struct entry *e) {
    struct entry **pp = &table_head;
    while (*pp != e) {
        pp = &(*pp)->next;
    }
    *pp = e->next;
    e->in_table = 0;
}

struct entry *cache_acquire(const char *key, int *created) {
    pthread_mutex_lock(&table_mutex);

    int waited = 0;
    for (;;) {
        for (struct entry *e = table_head; e != NULL; e = e->next) {
            if (strcmp(e->key, key) == 0) {
                e->last_used = ++lru_clock;
                entry_retain(e);
                pthread_mutex_unlock(&table_mutex);
                *created = 0;
                return e;
            }
        }
        if (total_buf_bytes + CHUNK_SIZE <= max_buf_bytes) {
            break;
        }
        if (waited) {
            fprintf(stderr, "[cache] reject %s: used %zu of %zu KB, nothing to evict\n",
                    key, total_buf_bytes / BYTES_PER_KB, max_buf_bytes / BYTES_PER_KB);
            pthread_mutex_unlock(&table_mutex);
            return NULL;
        }
        wait_for_monitor(CHUNK_SIZE);
        waited = 1;
    }

    char *key_copy = strdup(key);
    if (!key_copy) {
        pthread_mutex_unlock(&table_mutex);
        fprintf(stderr, "[error] strdup entry key\n");
        return NULL;
    }
    struct entry *e = entry_create();
    if (!e) {
        free(key_copy);
        pthread_mutex_unlock(&table_mutex);
        return NULL;
    }
    e->key = key_copy;
    e->refs = REFS_ON_CREATE;
    e->in_table = 1;
    e->last_used = ++lru_clock;
    e->next = table_head;
    table_head = e;
    total_buf_bytes += CHUNK_SIZE;
    wake_monitor();

    pthread_mutex_unlock(&table_mutex);
    *created = 1;
    return e;
}

void cache_remove(struct entry *e) {
    int removed = 0;
    pthread_mutex_lock(&table_mutex);
    if (e->in_table) {
        unlink_entry(e);
        removed = 1;
    }
    pthread_mutex_unlock(&table_mutex);
    if (removed) {
        entry_release(e);
    }
}


static struct entry *pick_victim(void) {
    struct entry *victim = NULL;
    for (struct entry *e = table_head; e != NULL; e = e->next) {
        pthread_mutex_lock(&e->mutex);
        int evictable = (e->state == ENTRY_DONE && e->refs == REFS_HOLDER_TABLE);
        pthread_mutex_unlock(&e->mutex);
        if (evictable && (victim == NULL || e->last_used < victim->last_used)) {
            victim = e;
        }
    }
    return victim;
}

static void *monitor_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&table_mutex);
    for (;;) {
        while (!gc_requested && !cache_is_shutting_down()) {
            pthread_cond_wait(&gc_need_cond, &table_mutex);
        }
        if (cache_is_shutting_down()) {
            break;
        }
        gc_requested = 0;

        while (total_buf_bytes >= gc_watermark ||
               total_buf_bytes + gc_needed > max_buf_bytes) {
            struct entry *victim = pick_victim();
            if (!victim) {
                break;
            }
            unlink_entry(victim);
            fprintf(stderr, "[gc] evict %s\n", victim->key);

            pthread_mutex_unlock(&table_mutex);
            entry_release(victim);
            pthread_mutex_lock(&table_mutex);
        }

        gc_needed = 0;
        gc_epoch++;
        pthread_cond_broadcast(&gc_done_cond);
    }
    pthread_mutex_unlock(&table_mutex);
    return NULL;
}

int cache_create_monitor(size_t bytes) {
    cache_set_limit(bytes);
    int rc = pthread_create(&monitor_tid, NULL, monitor_thread, NULL);
    if (rc) {
        fprintf(stderr, "[error] cache_create_monitor: %s (code %d)\n", strerror(rc), rc);
        return -1;
    }
    return 0;
}

void cache_shutdown(void) {
    atomic_store(&shutting_down, 1);

    pthread_mutex_lock(&table_mutex);
    pthread_cond_broadcast(&gc_need_cond);
    pthread_cond_broadcast(&gc_done_cond);
    for (struct entry *e = table_head; e != NULL; e = e->next) {
        pthread_mutex_lock(&e->mutex);
        pthread_cond_broadcast(&e->cond);
        pthread_mutex_unlock(&e->mutex);
    }
    pthread_mutex_unlock(&table_mutex);
}

void cache_destroy(void) {
    int rc = pthread_join(monitor_tid, NULL);
    if (rc != 0) {
        fprintf(stderr, "[error] pthread_join monitor: %s (code %d)\n", strerror(rc), rc);
    }

    pthread_mutex_lock(&table_mutex);
    while (table_head != NULL) {
        struct entry *e = table_head;
        unlink_entry(e);
        pthread_mutex_unlock(&table_mutex);
        entry_release(e);
        pthread_mutex_lock(&table_mutex);
    }
    pthread_mutex_unlock(&table_mutex);
}