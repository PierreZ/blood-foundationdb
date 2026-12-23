// A thin C layer between Blood and libfdb_c.
//
// Blood passes handles as u64 and byte slices as (pointer, size_t). This file turns those into
// the C API's pointer and int shapes, runs the network thread (fdb_run_network blocks, so it gets
// a pthread of its own), and copies future results into buffers that Blood owns: the memory a
// future hands out stays valid only while the future is alive, and Blood destroys futures itself.

#define _DEFAULT_SOURCE
#define FDB_API_VERSION 740
#include <foundationdb/fdb_c.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif

#define AS_DB(h) ((FDBDatabase*)(uintptr_t)(h))
#define AS_TR(h) ((FDBTransaction*)(uintptr_t)(h))
#define AS_F(h) ((FDBFuture*)(uintptr_t)(h))
#define HANDLE(p) ((uint64_t)(uintptr_t)(p))

// error_code_client_invalid_operation: an argument that the C API cannot take.
#define ERR_CLIENT_INVALID_OPERATION 2000
// error_code_api_version_unset and error_code_network_not_setup.
#define ERR_NETWORK_NOT_SETUP 2008
// error_code_internal_error: the wake signal of a wait could not be created.
#define ERR_INTERNAL 4100

static int as_len(size_t n) {
    return n > INT_MAX ? INT_MAX : (int)n;
}

// ---------------------------------------------------------------------------------------------
// API version and network thread
// ---------------------------------------------------------------------------------------------

static pthread_mutex_t network_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t network_thread;
// 0: not started, 1: running, 2: stopped (the C API cannot start the network again).
static int network_state = 0;
static int network_error = 0;

static void* run_network(void* arg) {
    (void)arg;
    network_error = fdb_run_network();
    return NULL;
}

int bfdb_stop(void);

// At exit, stop the network and join its thread before libfdb_c's static destructors run:
// exiting while the network thread still runs can crash the process (SIGSEGV or SIGABRT in the
// network thread). Registered after libfdb_c is loaded, so it runs before its destructors.
static void stop_at_exit(void) {
    if (!pthread_equal(pthread_self(), network_thread)) {
        bfdb_stop();
    }
}

int bfdb_get_max_api_version(void) {
    return fdb_get_max_api_version();
}

// Select the API version, set up the network and run it on its own thread. Safe to call more
// than once and from any thread: later calls return 0 once the network runs.
int bfdb_boot(int api_version) {
    int err = 0;
    pthread_mutex_lock(&network_lock);
    if (network_state == 1) {
        goto out;
    }
    if (network_state == 2) {
        err = ERR_NETWORK_NOT_SETUP;
        goto out;
    }
    err = fdb_select_api_version(api_version);
    if (err) {
        goto out;
    }
    err = fdb_setup_network();
    if (err) {
        goto out;
    }
    if (pthread_create(&network_thread, NULL, run_network, NULL) != 0) {
        err = ERR_CLIENT_INVALID_OPERATION;
        goto out;
    }
    network_state = 1;
    atexit(stop_at_exit);
out:
    pthread_mutex_unlock(&network_lock);
    return err;
}

// Stop the network and wait for its thread. Final for the process.
int bfdb_stop(void) {
    int err = 0;
    pthread_mutex_lock(&network_lock);
    if (network_state == 1) {
        err = fdb_stop_network();
        if (!err) {
            pthread_join(network_thread, NULL);
            err = network_error;
        }
        network_state = 2;
    }
    pthread_mutex_unlock(&network_lock);
    return err;
}

int bfdb_network_set_option(int option, const uint8_t* value, size_t value_len) {
    return fdb_network_set_option((FDBNetworkOption)option, value, as_len(value_len));
}

// ---------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------

// Copy the message of `code` into `out` and return its full length.
size_t bfdb_error_message(int code, uint8_t* out, size_t cap) {
    const char* msg = fdb_get_error(code);
    size_t n = strlen(msg);
    if (out != NULL && cap > 0) {
        memcpy(out, msg, n < cap ? n : cap);
    }
    return n;
}

int bfdb_error_predicate(int predicate, int code) {
    return fdb_error_predicate(predicate, code);
}

// ---------------------------------------------------------------------------------------------
// Database
// ---------------------------------------------------------------------------------------------

// Open the database of the cluster file at `path`, or of the default cluster file when `path`
// is empty.
int bfdb_create_database(const uint8_t* path, size_t path_len, uint64_t* out_db) {
    char buf[4096];
    const char* cpath = NULL;
    FDBDatabase* db = NULL;
    if (path_len > 0) {
        if (path_len >= sizeof buf || memchr(path, 0, path_len) != NULL) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        memcpy(buf, path, path_len);
        buf[path_len] = 0;
        cpath = buf;
    }
    int err = fdb_create_database(cpath, &db);
    *out_db = HANDLE(db);
    return err;
}

void bfdb_database_destroy(uint64_t db) {
    fdb_database_destroy(AS_DB(db));
}

int bfdb_database_set_option(uint64_t db, int option, const uint8_t* value, size_t value_len) {
    return fdb_database_set_option(AS_DB(db), (FDBDatabaseOption)option, value, as_len(value_len));
}

// The client's status report, as JSON (a key future). API version 730 and later.
uint64_t bfdb_database_get_client_status(uint64_t db) {
    return HANDLE(fdb_database_get_client_status(AS_DB(db)));
}

int bfdb_database_create_transaction(uint64_t db, uint64_t* out_tr) {
    FDBTransaction* tr = NULL;
    int err = fdb_database_create_transaction(AS_DB(db), &tr);
    *out_tr = HANDLE(tr);
    return err;
}

// ---------------------------------------------------------------------------------------------
// Transaction
// ---------------------------------------------------------------------------------------------

void bfdb_transaction_destroy(uint64_t tr) {
    fdb_transaction_destroy(AS_TR(tr));
}

void bfdb_transaction_reset(uint64_t tr) {
    fdb_transaction_reset(AS_TR(tr));
}

void bfdb_transaction_cancel(uint64_t tr) {
    fdb_transaction_cancel(AS_TR(tr));
}

int bfdb_transaction_set_option(uint64_t tr, int option, const uint8_t* value, size_t value_len) {
    return fdb_transaction_set_option(AS_TR(tr), (FDBTransactionOption)option, value, as_len(value_len));
}

void bfdb_transaction_set_read_version(uint64_t tr, int64_t version) {
    fdb_transaction_set_read_version(AS_TR(tr), version);
}

uint64_t bfdb_transaction_get_read_version(uint64_t tr) {
    return HANDLE(fdb_transaction_get_read_version(AS_TR(tr)));
}

uint64_t bfdb_transaction_get(uint64_t tr, const uint8_t* key, size_t key_len, int snapshot) {
    return HANDLE(fdb_transaction_get(AS_TR(tr), key, as_len(key_len), snapshot));
}

uint64_t bfdb_transaction_get_key(uint64_t tr,
                                  const uint8_t* key,
                                  size_t key_len,
                                  int or_equal,
                                  int offset,
                                  int snapshot) {
    return HANDLE(fdb_transaction_get_key(AS_TR(tr), key, as_len(key_len), or_equal, offset, snapshot));
}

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
                                    int reverse) {
    return HANDLE(fdb_transaction_get_range(AS_TR(tr),
                                            begin,
                                            as_len(begin_len),
                                            begin_or_equal,
                                            begin_offset,
                                            end,
                                            as_len(end_len),
                                            end_or_equal,
                                            end_offset,
                                            limit,
                                            target_bytes,
                                            (FDBStreamingMode)mode,
                                            iteration,
                                            snapshot,
                                            reverse));
}

uint64_t bfdb_transaction_get_estimated_range_size_bytes(uint64_t tr,
                                                         const uint8_t* begin,
                                                         size_t begin_len,
                                                         const uint8_t* end,
                                                         size_t end_len) {
    return HANDLE(fdb_transaction_get_estimated_range_size_bytes(
        AS_TR(tr), begin, as_len(begin_len), end, as_len(end_len)));
}

void bfdb_transaction_set(uint64_t tr, const uint8_t* key, size_t key_len, const uint8_t* value, size_t value_len) {
    fdb_transaction_set(AS_TR(tr), key, as_len(key_len), value, as_len(value_len));
}

void bfdb_transaction_clear(uint64_t tr, const uint8_t* key, size_t key_len) {
    fdb_transaction_clear(AS_TR(tr), key, as_len(key_len));
}

void bfdb_transaction_clear_range(uint64_t tr, const uint8_t* begin, size_t begin_len, const uint8_t* end, size_t end_len) {
    fdb_transaction_clear_range(AS_TR(tr), begin, as_len(begin_len), end, as_len(end_len));
}

void bfdb_transaction_atomic_op(uint64_t tr,
                                const uint8_t* key,
                                size_t key_len,
                                const uint8_t* param,
                                size_t param_len,
                                int op) {
    fdb_transaction_atomic_op(AS_TR(tr), key, as_len(key_len), param, as_len(param_len), (FDBMutationType)op);
}

uint64_t bfdb_transaction_commit(uint64_t tr) {
    return HANDLE(fdb_transaction_commit(AS_TR(tr)));
}

int bfdb_transaction_get_committed_version(uint64_t tr, int64_t* out_version) {
    return fdb_transaction_get_committed_version(AS_TR(tr), out_version);
}

uint64_t bfdb_transaction_get_versionstamp(uint64_t tr) {
    return HANDLE(fdb_transaction_get_versionstamp(AS_TR(tr)));
}

uint64_t bfdb_transaction_get_approximate_size(uint64_t tr) {
    return HANDLE(fdb_transaction_get_approximate_size(AS_TR(tr)));
}

uint64_t bfdb_transaction_watch(uint64_t tr, const uint8_t* key, size_t key_len) {
    return HANDLE(fdb_transaction_watch(AS_TR(tr), key, as_len(key_len)));
}

uint64_t bfdb_transaction_on_error(uint64_t tr, int code) {
    return HANDLE(fdb_transaction_on_error(AS_TR(tr), code));
}

int bfdb_transaction_add_conflict_range(uint64_t tr,
                                        const uint8_t* begin,
                                        size_t begin_len,
                                        const uint8_t* end,
                                        size_t end_len,
                                        int type) {
    return fdb_transaction_add_conflict_range(
        AS_TR(tr), begin, as_len(begin_len), end, as_len(end_len), (FDBConflictRangeType)type);
}

// ---------------------------------------------------------------------------------------------
// Futures
// ---------------------------------------------------------------------------------------------

void bfdb_future_destroy(uint64_t f) {
    fdb_future_destroy(AS_F(f));
}

void bfdb_future_cancel(uint64_t f) {
    fdb_future_cancel(AS_F(f));
}

int bfdb_future_is_ready(uint64_t f) {
    return fdb_future_is_ready(AS_F(f));
}

// The error of a ready future (0 on success).
int bfdb_future_error(uint64_t f) {
    return fdb_future_get_error(AS_F(f));
}

// The handoff of one wait through a callback (steps in `fdb/future.blood`, model in
// `fdb/future_model_tests.blood`). The waiter and the callback each hold a reference; whoever
// drops the last one closes the signal and frees it. The signal is an eventfd (a pipe elsewhere)
// that the callback writes once and nobody reads, so it stays readable: a wake that comes before
// the waiter parks is not lost.
typedef struct {
    atomic_int refs;
    int read_fd;
    int write_fd;
} bfdb_handoff;

static void handoff_release(bfdb_handoff* h) {
    if (atomic_fetch_sub_explicit(&h->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    close(h->read_fd);
    if (h->write_fd != h->read_fd) {
        close(h->write_fd);
    }
    free(h);
}

// Runs on the network thread (or inline in fdb_future_set_callback when the future is already
// ready): signal, drop the callback's reference, never call back into FDB.
static void handoff_fire(FDBFuture* f, void* param) {
    (void)f;
    bfdb_handoff* h = param;
    uint64_t one = 1;
    ssize_t n;
    do {
        n = write(h->write_fd, &one, sizeof one);
    } while (n < 0 && errno == EINTR);
    handoff_release(h);
}

static int handoff_signal(bfdb_handoff* h) {
#ifdef __linux__
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    h->read_fd = fd;
    h->write_fd = fd;
#else
    int fds[2];
    if (pipe(fds) != 0) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        fcntl(fds[i], F_SETFL, fcntl(fds[i], F_GETFL) | O_NONBLOCK);
    }
    h->read_fd = fds[0];
    h->write_fd = fds[1];
#endif
    return 0;
}

// Register (step 2): allocate the handoff with two references and set the callback with it as
// the parameter. On success, the waiter parks on `*out_fd` until it is readable, then drops its
// reference with bfdb_future_wait_release(*out_handoff). The callback may already have run.
int bfdb_future_wait_start(uint64_t f, uint64_t* out_handoff, int* out_fd) {
    bfdb_handoff* h = malloc(sizeof *h);
    if (h == NULL) {
        return ERR_INTERNAL;
    }
    if (handoff_signal(h) != 0) {
        free(h);
        return ERR_INTERNAL;
    }
    atomic_init(&h->refs, 2);
    *out_handoff = HANDLE(h);
    *out_fd = h->read_fd;
    int err = fdb_future_set_callback(AS_F(f), handoff_fire, h);
    if (err) {
        // The callback will never run: drop its reference and the waiter's.
        handoff_release(h);
        handoff_release(h);
        *out_handoff = 0;
        *out_fd = -1;
    }
    return err;
}

// Release (step 6): drop the waiter's reference. 0 is no handoff.
void bfdb_future_wait_release(uint64_t handoff) {
    if (handoff != 0) {
        handoff_release((bfdb_handoff*)(uintptr_t)handoff);
    }
}

int bfdb_future_get_int64(uint64_t f, int64_t* out) {
    return fdb_future_get_int64(AS_F(f), out);
}

// The value of a ready get: whether the key is present and the value's length.
int bfdb_future_value_len(uint64_t f, int* out_present, size_t* out_len) {
    fdb_bool_t present = 0;
    const uint8_t* value = NULL;
    int len = 0;
    int err = fdb_future_get_value(AS_F(f), &present, &value, &len);
    *out_present = present;
    *out_len = (size_t)len;
    return err;
}

int bfdb_future_value_copy(uint64_t f, uint8_t* out, size_t cap) {
    fdb_bool_t present = 0;
    const uint8_t* value = NULL;
    int len = 0;
    int err = fdb_future_get_value(AS_F(f), &present, &value, &len);
    if (!err && present && len > 0) {
        memcpy(out, value, (size_t)len < cap ? (size_t)len : cap);
    }
    return err;
}

int bfdb_future_key_len(uint64_t f, size_t* out_len) {
    const uint8_t* key = NULL;
    int len = 0;
    int err = fdb_future_get_key(AS_F(f), &key, &len);
    *out_len = (size_t)len;
    return err;
}

int bfdb_future_key_copy(uint64_t f, uint8_t* out, size_t cap) {
    const uint8_t* key = NULL;
    int len = 0;
    int err = fdb_future_get_key(AS_F(f), &key, &len);
    if (!err && len > 0) {
        memcpy(out, key, (size_t)len < cap ? (size_t)len : cap);
    }
    return err;
}

// The key-value array of a ready get_range: its count, whether more rows remain, and the size of
// its encoding by bfdb_future_kv_copy.
int bfdb_future_kv_size(uint64_t f, int* out_count, int* out_more, size_t* out_bytes) {
    const FDBKeyValue* kv = NULL;
    int count = 0;
    fdb_bool_t more = 0;
    int err = fdb_future_get_keyvalue_array(AS_F(f), &kv, &count, &more);
    size_t bytes = 0;
    if (!err) {
        for (int i = 0; i < count; i++) {
            bytes += 8 + (size_t)kv[i].key_length + (size_t)kv[i].value_length;
        }
    }
    *out_count = count;
    *out_more = more;
    *out_bytes = bytes;
    return err;
}

static uint8_t* put_u32_le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
    return p + 4;
}

// Encode the key-value array as, for each row, u32 LE key length, key, u32 LE value length,
// value. `cap` must be at least the size bfdb_future_kv_size gave.
int bfdb_future_kv_copy(uint64_t f, uint8_t* out, size_t cap) {
    const FDBKeyValue* kv = NULL;
    int count = 0;
    fdb_bool_t more = 0;
    int err = fdb_future_get_keyvalue_array(AS_F(f), &kv, &count, &more);
    if (err) {
        return err;
    }
    uint8_t* p = out;
    uint8_t* end = out + cap;
    for (int i = 0; i < count; i++) {
        size_t need = 8 + (size_t)kv[i].key_length + (size_t)kv[i].value_length;
        if ((size_t)(end - p) < need) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        p = put_u32_le(p, (uint32_t)kv[i].key_length);
        memcpy(p, kv[i].key, (size_t)kv[i].key_length);
        p += kv[i].key_length;
        p = put_u32_le(p, (uint32_t)kv[i].value_length);
        memcpy(p, kv[i].value, (size_t)kv[i].value_length);
        p += kv[i].value_length;
    }
    return 0;
}

uint64_t bfdb_transaction_get_range_split_points(uint64_t tr,
                                                 const uint8_t* begin,
                                                 size_t begin_len,
                                                 const uint8_t* end,
                                                 size_t end_len,
                                                 int64_t chunk_size) {
    return HANDLE(fdb_transaction_get_range_split_points(
        AS_TR(tr), begin, as_len(begin_len), end, as_len(end_len), chunk_size));
}

// The key array of a ready future: its count and the size of its encoding by
// bfdb_future_key_array_copy (u32 LE length then the key, for each key).
int bfdb_future_key_array_size(uint64_t f, int* out_count, size_t* out_bytes) {
    const FDBKey* keys = NULL;
    int count = 0;
    int err = fdb_future_get_key_array(AS_F(f), &keys, &count);
    size_t bytes = 0;
    if (!err) {
        for (int i = 0; i < count; i++) {
            bytes += 4 + (size_t)keys[i].key_length;
        }
    }
    *out_count = count;
    *out_bytes = bytes;
    return err;
}

int bfdb_future_key_array_copy(uint64_t f, uint8_t* out, size_t cap) {
    const FDBKey* keys = NULL;
    int count = 0;
    int err = fdb_future_get_key_array(AS_F(f), &keys, &count);
    if (err) {
        return err;
    }
    uint8_t* p = out;
    uint8_t* end = out + cap;
    for (int i = 0; i < count; i++) {
        size_t need = 4 + (size_t)keys[i].key_length;
        if ((size_t)(end - p) < need) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        p = put_u32_le(p, (uint32_t)keys[i].key_length);
        memcpy(p, keys[i].key, (size_t)keys[i].key_length);
        p += keys[i].key_length;
    }
    return 0;
}
