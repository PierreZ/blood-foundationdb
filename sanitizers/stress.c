// A stress program over the C layer alone (`fdb/c/fdb_blood.c`), built with AddressSanitizer
// and UndefinedBehaviorSanitizer by scripts/sanitizer_check.sh (#79).
//
// Threads run random operations (get, get_key, get_range, split points, read version, watches,
// set + commit) and wait for each future through the callback handoff the Blood side uses
// (bfdb_future_wait_start, a poll on the descriptor, bfdb_future_wait_release). Some waits time
// out and are given up the way a cancelled Blood task gives them up, with the cancel and the
// release in either order, or with no cancel before the destroy. Every result is copied out with
// the same functions as the client and checked. Then the program ends one of two ways:
//
// - `stop`: a few threads wait on watches that never fire, the main thread calls bfdb_stop, and
//   every waiter must wake to a future that is not ready, after which new waits fail with 1043.
// - `exit`: the main thread returns with the network running and watches still registered, which
//   leaves the stop to the exit hooks (#68: a use-after-free in the network thread without them).
//
// Usage: stress THREADS WAITS stop|exit [main|thread]
// The last argument says which thread boots the network (default main). Reads the default
// cluster file (FDB_CLUSTER_FILE) and libfdb_c (FDB_LIBRARY_PATH), like the client.
// nanosleep
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// The functions of fdb_blood.c that this program calls (it has no header: fdb/native.blood
// declares them for Blood).
int bfdb_boot(int api_version, const uint8_t* options, size_t options_len);
int bfdb_stop(void);
size_t bfdb_error_message(int code, uint8_t* out, size_t cap);
int bfdb_create_database(const uint8_t* path, size_t path_len, uint64_t* out_db);
void bfdb_database_share(uint64_t db);
void bfdb_database_destroy(uint64_t db);
int bfdb_database_create_transaction(uint64_t db, uint64_t* out_tr);
void bfdb_transaction_destroy(uint64_t tr);
uint64_t bfdb_transaction_get_read_version(uint64_t tr);
uint64_t bfdb_transaction_get(uint64_t tr, const uint8_t* key, size_t key_len, int snapshot);
uint64_t bfdb_transaction_get_key(uint64_t tr,
                                  const uint8_t* key,
                                  size_t key_len,
                                  int or_equal,
                                  int offset,
                                  int snapshot);
uint64_t bfdb_transaction_get_range(uint64_t tr,
                                    const uint8_t* begin,
                                    size_t begin_len,
                                    int begin_or_equal,
                                    int begin_offset,
                                    const uint8_t* end,
                                    size_t end_len,
                                    int end_or_equal,
                                    int end_offset,
                                    int limit,
                                    int target_bytes,
                                    int mode,
                                    int iteration,
                                    int snapshot,
                                    int reverse);
uint64_t bfdb_transaction_get_range_split_points(uint64_t tr,
                                                 const uint8_t* begin,
                                                 size_t begin_len,
                                                 const uint8_t* end,
                                                 size_t end_len,
                                                 int64_t chunk_size);
void bfdb_transaction_set(uint64_t tr,
                          const uint8_t* key,
                          size_t key_len,
                          const uint8_t* value,
                          size_t value_len);
uint64_t bfdb_transaction_commit(uint64_t tr);
uint64_t bfdb_transaction_watch(uint64_t tr, const uint8_t* key, size_t key_len);
void bfdb_future_destroy(uint64_t f);
void bfdb_future_cancel(uint64_t f);
int bfdb_future_is_ready(uint64_t f);
int bfdb_future_error(uint64_t f);
int bfdb_future_wait_start(uint64_t f, uint64_t* out_handoff, int* out_fd);
void bfdb_future_wait_blocking(uint64_t handoff);
void bfdb_future_wait_release(uint64_t handoff);
int bfdb_future_get_int64(uint64_t f, int64_t* out);
int bfdb_future_value_len(uint64_t f, int* out_present, size_t* out_len);
int bfdb_future_value_copy(uint64_t f, uint8_t* out, size_t cap);
int bfdb_future_key_len(uint64_t f, size_t* out_len);
int bfdb_future_key_copy(uint64_t f, uint8_t* out, size_t cap);
int bfdb_future_kv_size(uint64_t f, int* out_count, int* out_more, size_t* out_bytes);
int bfdb_future_kv_copy(uint64_t f, uint8_t* out, size_t cap);
int bfdb_future_key_array_size(uint64_t f, int* out_count, size_t* out_bytes);
int bfdb_future_key_array_copy(uint64_t f, uint8_t* out, size_t cap);

#define API_VERSION 740
#define KEYS 16
#define MAX_VALUE 64
#define ERR_SHUTDOWN_IN_PROGRESS 1043

// Keys are PREFIX then one byte, 0 to KEYS - 1. The value of key k is the byte k, repeated.
static const uint8_t PREFIX[] = "\x02sanitizer_stress\x00";
#define PREFIX_LEN (sizeof PREFIX - 1)

static uint64_t db;
// A second database, shared by every worker (#82): main takes one reference per worker before
// starting it and drops its own at once, each worker drops its reference when it is done, so
// the last close runs on whichever worker ends last.
static uint64_t shared_db;
static int waits_per_thread;
static atomic_long completed;
static atomic_long given_up;

static void die(const char* what, int err) {
    uint8_t msg[256] = {0};
    if (err != 0) {
        bfdb_error_message(err, msg, sizeof msg - 1);
    }
    fprintf(stderr, "stress: %s: %d %s\n", what, err, (const char*)msg);
    exit(2);
}

static unsigned next(unsigned* state) {
    unsigned x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static size_t key_of(int k, uint8_t* out) {
    memcpy(out, PREFIX, PREFIX_LEN);
    out[PREFIX_LEN] = (uint8_t)k;
    return PREFIX_LEN + 1;
}

// Wait for `f` like fdb/future.blood does. With `patience_ms` >= 0 the wait may be given up
// after that long, the way a cancelled task gives it up (the caller then destroys `f`). Returns
// 1 when the future is ready, 0 when the wait was given up, -1 when the network stopped.
static int wait_for(uint64_t f, int patience_ms, unsigned* rng) {
    uint64_t handoff = 0;
    int fd = -1;
    int err = bfdb_future_wait_start(f, &handoff, &fd);
    if (err == ERR_SHUTDOWN_IN_PROGRESS) {
        return -1;
    }
    if (err) {
        die("wait_start", err);
    }
    if (fd < 0) {
        bfdb_future_wait_blocking(handoff);
    } else {
        struct pollfd p = {.fd = fd, .events = POLLIN, .revents = 0};
        int n;
        do {
            n = poll(&p, 1, patience_ms);
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            die("poll", errno);
        }
        if (n == 0) {
            // Given up: the release and the cancel in either order, or no cancel at all.
            switch (next(rng) % 3) {
            case 0:
                bfdb_future_cancel(f);
                bfdb_future_wait_release(handoff);
                break;
            case 1:
                bfdb_future_wait_release(handoff);
                bfdb_future_cancel(f);
                break;
            default:
                bfdb_future_wait_release(handoff);
                break;
            }
            atomic_fetch_add(&given_up, 1);
            return 0;
        }
    }
    bfdb_future_wait_release(handoff);
    if (!bfdb_future_is_ready(f)) {
        return -1;
    }
    atomic_fetch_add(&completed, 1);
    return 1;
}

// Errors a completed future may carry here: retryable ones, a cancelled operation, a too old
// transaction. A client error (2000 to 2999) means the program, or the shim, misused the API.
static void check_error(const char* what, int err) {
    if (err >= 2000 && err < 3000) {
        die(what, err);
    }
}

static void check_value(int k, const uint8_t* value, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (value[i] != (uint8_t)k) {
            fprintf(stderr, "stress: key %d has a wrong byte at %zu\n", k, i);
            exit(2);
        }
    }
}

static void write_key(uint64_t tr, int k, size_t len) {
    uint8_t key[PREFIX_LEN + 1];
    uint8_t value[MAX_VALUE];
    memset(value, k, len);
    bfdb_transaction_set(tr, key, key_of(k, key), value, len);
}

static void one_operation(unsigned* rng) {
    uint64_t tr = 0;
    int err = bfdb_database_create_transaction(db, &tr);
    if (err) {
        die("create_transaction", err);
    }
    int k = (int)(next(rng) % KEYS);
    uint8_t key[PREFIX_LEN + 1];
    size_t key_len = key_of(k, key);
    // The end of the key range: PREFIX with its last byte (0) made 1.
    uint8_t end[PREFIX_LEN];
    memcpy(end, PREFIX, PREFIX_LEN);
    end[PREFIX_LEN - 1] = 0x01;
    size_t end_len = PREFIX_LEN;
    // Most waits are patient, some give up at once or after a millisecond or two.
    int patience = next(rng) % 4 == 0 ? (int)(next(rng) % 3) : -1;
    uint64_t f = 0;
    int op = (int)(next(rng) % 8);
    switch (op) {
    case 0:
        f = bfdb_transaction_get(tr, key, key_len, (int)(next(rng) % 2));
        if (wait_for(f, patience, rng) == 1) {
            int present = 0;
            size_t len = 0;
            err = bfdb_future_value_len(f, &present, &len);
            check_error("get", err);
            if (!err && present) {
                uint8_t* value = malloc(len + 1);
                err = bfdb_future_value_copy(f, value, len);
                check_error("get copy", err);
                check_value(k, value, len);
                free(value);
            }
        }
        break;
    case 1:
        f = bfdb_transaction_get_key(tr, key, key_len, 1, (int)(next(rng) % 3), 0);
        if (wait_for(f, patience, rng) == 1) {
            size_t len = 0;
            err = bfdb_future_key_len(f, &len);
            check_error("get_key", err);
            if (!err) {
                uint8_t* out = malloc(len + 1);
                check_error("get_key copy", bfdb_future_key_copy(f, out, len));
                free(out);
            }
        }
        break;
    case 2:
        f = bfdb_transaction_get_range(tr, PREFIX, PREFIX_LEN, 0, 1, end, end_len, 0, 1,
                                       (int)(next(rng) % (KEYS + 2)), 0, -2, 1, 0,
                                       (int)(next(rng) % 2));
        if (wait_for(f, patience, rng) == 1) {
            int count = 0;
            int more = 0;
            size_t bytes = 0;
            err = bfdb_future_kv_size(f, &count, &more, &bytes);
            check_error("get_range", err);
            if (!err) {
                // Exactly the size asked for, so that ASan sees any write past it.
                uint8_t* out = malloc(bytes + 1);
                check_error("get_range copy", bfdb_future_kv_copy(f, out, bytes));
                free(out);
            }
        }
        break;
    case 3:
        f = bfdb_transaction_get_range_split_points(tr, PREFIX, PREFIX_LEN, end, end_len, 100);
        if (wait_for(f, patience, rng) == 1) {
            int count = 0;
            size_t bytes = 0;
            err = bfdb_future_key_array_size(f, &count, &bytes);
            check_error("split points", err);
            if (!err) {
                uint8_t* out = malloc(bytes + 1);
                check_error("split points copy", bfdb_future_key_array_copy(f, out, bytes));
                free(out);
            }
        }
        break;
    case 4:
        f = bfdb_transaction_get_read_version(tr);
        if (wait_for(f, patience, rng) == 1) {
            int64_t version = 0;
            check_error("read version", bfdb_future_get_int64(f, &version));
        }
        break;
    case 6:
        // Another reference to the shared database, used and dropped while the other workers do
        // the same and drop theirs.
        {
            bfdb_database_share(shared_db);
            uint64_t other = 0;
            check_error("shared create_transaction", bfdb_database_create_transaction(shared_db, &other));
            if (other != 0) {
                uint64_t v = bfdb_transaction_get_read_version(other);
                if (wait_for(v, patience, rng) == 1) {
                    int64_t version = 0;
                    check_error("shared read version", bfdb_future_get_int64(v, &version));
                }
                bfdb_future_destroy(v);
                bfdb_transaction_destroy(other);
            }
            bfdb_database_destroy(shared_db);
        }
        f = bfdb_transaction_get_read_version(tr);
        if (wait_for(f, patience, rng) == 1) {
            int64_t version = 0;
            check_error("read version", bfdb_future_get_int64(f, &version));
        }
        break;
    case 5:
        // A watch fires when another thread writes the key; most of them are given up.
        f = bfdb_transaction_watch(tr, key, key_len);
        {
            uint64_t commit = bfdb_transaction_commit(tr);
            if (wait_for(commit, -1, rng) == 1) {
                check_error("watch commit", bfdb_future_error(commit));
            }
            bfdb_future_destroy(commit);
        }
        if (wait_for(f, (int)(next(rng) % 20), rng) == 1) {
            check_error("watch", bfdb_future_error(f));
        }
        break;
    default:
        write_key(tr, k, next(rng) % MAX_VALUE);
        f = bfdb_transaction_commit(tr);
        if (wait_for(f, patience, rng) == 1) {
            check_error("commit", bfdb_future_error(f));
        }
        break;
    }
    bfdb_future_destroy(f);
    bfdb_transaction_destroy(tr);
}

static void boot(void) {
    int err = bfdb_boot(API_VERSION, NULL, 0);
    if (err) {
        die("boot", err);
    }
}

static void* worker(void* arg) {
    unsigned rng = (unsigned)(uintptr_t)arg * 2654435761u + 1;
    for (int i = 0; i < waits_per_thread; i++) {
        one_operation(&rng);
    }
    bfdb_database_destroy(shared_db);
    return NULL;
}

static void* boot_on_this_thread(void* arg) {
    (void)arg;
    boot();
    return NULL;
}

// Handles still in use when the program ends: the network is stopped (or about to be), so a
// destroy would not free them anyway (libfdb_c frees on the network thread). Kept reachable from
// here so that LeakSanitizer does not count them.
enum { QUIET = 4 };
static uint64_t kept[2 * QUIET][2];

// A watch that no one triggers, waited on by its own thread until bfdb_stop wakes it.
static void* wait_until_stop(void* arg) {
    int slot = (int)(intptr_t)arg;
    unsigned rng = 7;
    uint64_t tr = 0;
    int err = bfdb_database_create_transaction(db, &tr);
    if (err) {
        die("create_transaction", err);
    }
    uint8_t key[] = "\x02sanitizer_stress_quiet";
    uint64_t f = bfdb_transaction_watch(tr, key, sizeof key - 1);
    uint64_t commit = bfdb_transaction_commit(tr);
    if (wait_for(commit, -1, &rng) != 1 || bfdb_future_error(commit) != 0) {
        die("quiet watch commit", bfdb_future_error(commit));
    }
    bfdb_future_destroy(commit);
    if (wait_for(f, -1, &rng) != -1) {
        fprintf(stderr, "stress: a watch nobody triggered became ready\n");
        exit(2);
    }
    kept[slot][0] = tr;
    kept[slot][1] = f;
    return NULL;
}

static atomic_int quiet_started;

static void* wait_until_stop_counted(void* arg) {
    atomic_fetch_add(&quiet_started, 1);
    return wait_until_stop(arg);
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: stress THREADS WAITS stop|exit [main|thread]\n");
        return 2;
    }
    int threads = atoi(argv[1]);
    waits_per_thread = atoi(argv[2]);
    int stop = strcmp(argv[3], "stop") == 0;
    int boot_on_thread = argc > 4 && strcmp(argv[4], "thread") == 0;
    if (threads < 1 || threads > 256 || waits_per_thread < 0) {
        fprintf(stderr, "stress: bad arguments\n");
        return 2;
    }

    pthread_t first;
    if (boot_on_thread) {
        // Another thread boots, as a Blood pool task can: the network thread is then not a
        // child of the main thread.
        if (pthread_create(&first, NULL, boot_on_this_thread, NULL) != 0) {
            die("pthread_create", errno);
        }
        pthread_join(first, NULL);
    } else {
        boot();
    }
    int err = bfdb_create_database(NULL, 0, &db);
    if (err) {
        die("create_database", err);
    }

    // Seed the keys.
    {
        unsigned rng = 1;
        uint64_t tr = 0;
        if ((err = bfdb_database_create_transaction(db, &tr)) != 0) {
            die("create_transaction", err);
        }
        for (int k = 0; k < KEYS; k++) {
            write_key(tr, k, (size_t)(k * 3));
        }
        uint64_t f = bfdb_transaction_commit(tr);
        if (wait_for(f, -1, &rng) != 1 || (err = bfdb_future_error(f)) != 0) {
            die("seed commit", err);
        }
        bfdb_future_destroy(f);
        bfdb_transaction_destroy(tr);
    }

    if ((err = bfdb_create_database(NULL, 0, &shared_db)) != 0) {
        die("create shared database", err);
    }
    pthread_t* ids = calloc((size_t)threads, sizeof *ids);
    for (int i = 0; i < threads; i++) {
        bfdb_database_share(shared_db);
        if (pthread_create(&ids[i], NULL, worker, (void*)(uintptr_t)(i + 1)) != 0) {
            die("pthread_create", errno);
        }
    }
    bfdb_database_destroy(shared_db);
    for (int i = 0; i < threads; i++) {
        pthread_join(ids[i], NULL);
    }
    free(ids);
    printf("stress: %ld waits completed, %ld given up\n", atomic_load(&completed),
           atomic_load(&given_up));

    if (!stop) {
        // Leave registered waits behind and the network running: the exit hooks stop it.
        unsigned rng = 3;
        for (int i = 0; i < QUIET; i++) {
            uint64_t tr = 0;
            if ((err = bfdb_database_create_transaction(db, &tr)) != 0) {
                die("create_transaction", err);
            }
            uint8_t key[] = "\x02sanitizer_stress_quiet";
            uint64_t f = bfdb_transaction_watch(tr, key, sizeof key - 1);
            uint64_t commit = bfdb_transaction_commit(tr);
            if (wait_for(commit, -1, &rng) != 1) {
                die("watch commit", bfdb_future_error(commit));
            }
            bfdb_future_destroy(commit);
            uint64_t handoff = 0;
            int fd = -1;
            if ((err = bfdb_future_wait_start(f, &handoff, &fd)) != 0) {
                die("wait_start", err);
            }
            kept[QUIET + i][0] = tr;
            kept[QUIET + i][1] = f;
        }
        printf("stress: exit without stop\n");
        return 0;
    }

    pthread_t quiet[QUIET];
    for (int i = 0; i < QUIET; i++) {
        if (pthread_create(&quiet[i], NULL, wait_until_stop_counted, (void*)(intptr_t)i) != 0) {
            die("pthread_create", errno);
        }
    }
    // Let the waiters register; a waiter that starts after the stop is fine too (1043).
    while (atomic_load(&quiet_started) < QUIET) {
        sched_yield();
    }
    struct timespec pause = {.tv_sec = 0, .tv_nsec = 200 * 1000 * 1000};
    nanosleep(&pause, NULL);
    if ((err = bfdb_stop()) != 0) {
        die("stop", err);
    }
    for (int i = 0; i < QUIET; i++) {
        pthread_join(quiet[i], NULL);
    }
    {
        // After the stop, a new wait fails at once.
        uint64_t handoff = 0;
        int fd = -1;
        if ((err = bfdb_future_wait_start(0, &handoff, &fd)) != ERR_SHUTDOWN_IN_PROGRESS) {
            die("wait_start after stop", err);
        }
    }
    bfdb_database_destroy(db);
    printf("stress: stopped\n");
    return 0;
}
