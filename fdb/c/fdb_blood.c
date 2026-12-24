// A thin C layer between Blood and libfdb_c.
//
// Blood passes handles as u64 and byte slices as (pointer, size_t). This file turns those into
// the C API's pointer and int shapes, runs the network thread (fdb_run_network blocks, so it gets
// a pthread of its own), and copies future results into buffers that Blood owns: the memory a
// future hands out stays valid only while the future is alive, and Blood destroys futures itself.
//
// libfdb_c is not linked: the first call that needs it loads it with dlopen, like the Python
// bindings, from FDB_LIBRARY_PATH when it is set, else by its name through the loader's search
// path (LD_LIBRARY_PATH, DYLD_LIBRARY_PATH, the system directories). So a program that never
// talks to a cluster, such as a test on `fdb.Sys.Mem`, runs without the library. A library that
// cannot be loaded, or that lacks a function, fails with api_function_missing (2204).
//
// The oldest libfdb_c supported is 7.1. A function newer than that is looked up as well, but may be
// missing: it goes in LATE_FUNCTIONS, and the op that needs it fails with unsupported_operation
// (2108) on a library without it, like foundationdb-rs.

#define _DEFAULT_SOURCE
#define FDB_API_VERSION 740
#include <foundationdb/fdb_c.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif

// A database handle points to a `struct bfdb_database` (see "Database"), not to the FDBDatabase.
#define AS_DB(h) (((struct bfdb_database*)(uintptr_t)(h))->db)
#define AS_TR(h) ((FDBTransaction*)(uintptr_t)(h))
#define AS_F(h) ((FDBFuture*)(uintptr_t)(h))
#define HANDLE(p) ((uint64_t)(uintptr_t)(p))

// error_code_client_invalid_operation: an argument that the C API cannot take.
#define ERR_CLIENT_INVALID_OPERATION 2000
// error_code_api_version_unset and error_code_network_not_setup.
#define ERR_NETWORK_NOT_SETUP 2008
// error_code_internal_error: the wake signal of a wait could not be created.
#define ERR_INTERNAL 4100
// error_code_shutdown_in_progress: a wait on a future that can no longer become ready, because
// the network is stopped.
#define ERR_SHUTDOWN_IN_PROGRESS 1043

// ---------------------------------------------------------------------------------------------
// Inside FoundationDB's simulator
// ---------------------------------------------------------------------------------------------

// A Blood workload loaded by `fdbserver -r simulation` (package fdb.sim, sim/c/fdb_sim.c) runs
// this client on the simulator's thread. fdbserver owns the network there, and nothing may block
// that thread. fdb.sim installs these hooks when the simulator creates its first workload, and
// from then on the shim changes in four places:
//
// - a boot selects the API version and goes no further: no network setup, no network thread, no
//   exit hook (network options fail with network_already_setup), and a stop does nothing;
// - bfdb_create_database with no path gives the database of the running stage, which belongs to
//   the simulator: closing the last handle frees the handle, not the database;
// - a wait never parks on a descriptor: bfdb_future_wait_start hands no descriptor out, and
//   bfdb_future_wait_blocking suspends the stage (its coroutine) instead of the thread, until the
//   future's callback resumes it on the simulator's thread;
// - a connection string cannot open a database (client_invalid_operation).
//
// sim/c/fdb_sim.c declares the same struct.
struct bfdb_sim_hooks {
    // The database of the running stage.
    FDBDatabase* (*database)(void);
    // The running stage, to resume later.
    void* (*current)(void);
    // Give the thread back to the simulator until `resume` is called on the running stage.
    void (*suspend)(void);
    void (*resume)(void* stage);
    // A handle to the database of `stage` was opened, or closed: a stage must close its handles
    // before it ends, since the next stage may get another database.
    void (*opened)(void* stage);
    void (*closed)(void* stage);
};

static const struct bfdb_sim_hooks* sim = NULL;

void bfdb_sim_install(const struct bfdb_sim_hooks* hooks) {
    sim = hooks;
}

// ---------------------------------------------------------------------------------------------
// Loading libfdb_c
// ---------------------------------------------------------------------------------------------

// error_code_api_function_missing: libfdb_c, or one of its functions, could not be loaded.
#define ERR_API_FUNCTION_MISSING 2204

#define FDB_FUNCTIONS \
    X(fdb_get_error) \
    X(fdb_error_predicate) \
    X(fdb_get_max_api_version) \
    X(fdb_select_api_version_impl) \
    X(fdb_network_set_option) \
    X(fdb_setup_network) \
    X(fdb_run_network) \
    X(fdb_stop_network) \
    X(fdb_create_database) \
    X(fdb_database_destroy) \
    X(fdb_database_set_option) \
    X(fdb_database_create_transaction) \
    X(fdb_transaction_destroy) \
    X(fdb_transaction_reset) \
    X(fdb_transaction_cancel) \
    X(fdb_transaction_set_option) \
    X(fdb_transaction_set_read_version) \
    X(fdb_transaction_get_read_version) \
    X(fdb_transaction_get) \
    X(fdb_transaction_get_key) \
    X(fdb_transaction_get_range) \
    X(fdb_transaction_get_estimated_range_size_bytes) \
    X(fdb_transaction_get_range_split_points) \
    X(fdb_transaction_get_addresses_for_key) \
    X(fdb_transaction_set) \
    X(fdb_transaction_clear) \
    X(fdb_transaction_clear_range) \
    X(fdb_transaction_atomic_op) \
    X(fdb_transaction_commit) \
    X(fdb_transaction_get_committed_version) \
    X(fdb_transaction_get_versionstamp) \
    X(fdb_transaction_get_approximate_size) \
    X(fdb_transaction_watch) \
    X(fdb_transaction_on_error) \
    X(fdb_transaction_add_conflict_range) \
    X(fdb_transaction_get_mapped_range) \
    X(fdb_database_get_main_thread_busyness) \
    X(fdb_get_client_version) \
    X(fdb_future_cancel) \
    X(fdb_future_destroy) \
    X(fdb_future_is_ready) \
    X(fdb_future_get_error) \
    X(fdb_future_set_callback) \
    X(fdb_future_get_int64) \
    X(fdb_future_get_value) \
    X(fdb_future_get_key) \
    X(fdb_future_get_keyvalue_array) \
    X(fdb_future_get_key_array) \
    X(fdb_future_get_string_array) \
    X(fdb_future_get_mappedkeyvalue_array)

// Functions that a supported libfdb_c may lack: their pointer stays NULL then.
// fdb_database_get_client_status, fdb_create_database_from_connection_string: newer than 7.1.
#define LATE_FUNCTIONS \
    X(fdb_database_get_client_status) \
    X(fdb_create_database_from_connection_string)

// error_code_unsupported_operation: an op whose function this libfdb_c does not have.
#define ERR_UNSUPPORTED_OPERATION 2108

// One pointer per function, named p_<function>, then every call below goes through it.
#define X(name) static __typeof__(name)* p_##name;
FDB_FUNCTIONS
LATE_FUNCTIONS
#undef X

static pthread_once_t load_once = PTHREAD_ONCE_INIT;
static int load_error = ERR_API_FUNCTION_MISSING;

static void* open_library(void) {
    const char* path = getenv("FDB_LIBRARY_PATH");
    if (path != NULL && path[0] != 0) {
        return dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
#ifdef __APPLE__
    void* lib = dlopen("libfdb_c.dylib", RTLD_NOW | RTLD_LOCAL);
    return lib != NULL ? lib : dlopen("/usr/local/lib/libfdb_c.dylib", RTLD_NOW | RTLD_LOCAL);
#else
    return dlopen("libfdb_c.so", RTLD_NOW | RTLD_LOCAL);
#endif
}

static void load_library(void) {
    void* lib = open_library();
    if (lib == NULL) {
        return;
    }
#define X(name)                                         \
    p_##name = (__typeof__(name)*)dlsym(lib, #name);    \
    if (p_##name == NULL) {                             \
        return;                                         \
    }
    FDB_FUNCTIONS
#undef X
#define X(name) p_##name = (__typeof__(name)*)dlsym(lib, #name);
    LATE_FUNCTIONS
#undef X
    load_error = 0;
}

// Load libfdb_c once: 0, or api_function_missing. The library stays loaded until the process
// ends.
static int load(void) {
    pthread_once(&load_once, load_library);
    return load_error;
}


// From here on, a call to fdb_<function> is a call through its pointer.
#define fdb_get_error (*p_fdb_get_error)
#define fdb_error_predicate (*p_fdb_error_predicate)
#define fdb_get_max_api_version (*p_fdb_get_max_api_version)
#define fdb_select_api_version_impl (*p_fdb_select_api_version_impl)
#define fdb_network_set_option (*p_fdb_network_set_option)
#define fdb_setup_network (*p_fdb_setup_network)
#define fdb_run_network (*p_fdb_run_network)
#define fdb_stop_network (*p_fdb_stop_network)
#define fdb_create_database (*p_fdb_create_database)
#define fdb_database_destroy (*p_fdb_database_destroy)
#define fdb_database_set_option (*p_fdb_database_set_option)
#define fdb_database_create_transaction (*p_fdb_database_create_transaction)
#define fdb_transaction_destroy (*p_fdb_transaction_destroy)
#define fdb_transaction_reset (*p_fdb_transaction_reset)
#define fdb_transaction_cancel (*p_fdb_transaction_cancel)
#define fdb_transaction_set_option (*p_fdb_transaction_set_option)
#define fdb_transaction_set_read_version (*p_fdb_transaction_set_read_version)
#define fdb_transaction_get_read_version (*p_fdb_transaction_get_read_version)
#define fdb_transaction_get (*p_fdb_transaction_get)
#define fdb_transaction_get_key (*p_fdb_transaction_get_key)
#define fdb_transaction_get_range (*p_fdb_transaction_get_range)
#define fdb_transaction_get_estimated_range_size_bytes (*p_fdb_transaction_get_estimated_range_size_bytes)
#define fdb_transaction_get_range_split_points (*p_fdb_transaction_get_range_split_points)
#define fdb_transaction_get_addresses_for_key (*p_fdb_transaction_get_addresses_for_key)
#define fdb_transaction_set (*p_fdb_transaction_set)
#define fdb_transaction_clear (*p_fdb_transaction_clear)
#define fdb_transaction_clear_range (*p_fdb_transaction_clear_range)
#define fdb_transaction_atomic_op (*p_fdb_transaction_atomic_op)
#define fdb_transaction_commit (*p_fdb_transaction_commit)
#define fdb_transaction_get_committed_version (*p_fdb_transaction_get_committed_version)
#define fdb_transaction_get_versionstamp (*p_fdb_transaction_get_versionstamp)
#define fdb_transaction_get_approximate_size (*p_fdb_transaction_get_approximate_size)
#define fdb_transaction_watch (*p_fdb_transaction_watch)
#define fdb_transaction_on_error (*p_fdb_transaction_on_error)
#define fdb_transaction_add_conflict_range (*p_fdb_transaction_add_conflict_range)
#define fdb_transaction_get_mapped_range (*p_fdb_transaction_get_mapped_range)
#define fdb_database_get_main_thread_busyness (*p_fdb_database_get_main_thread_busyness)
#define fdb_get_client_version (*p_fdb_get_client_version)
#define fdb_future_cancel (*p_fdb_future_cancel)
#define fdb_future_destroy (*p_fdb_future_destroy)
#define fdb_future_is_ready (*p_fdb_future_is_ready)
#define fdb_future_get_error (*p_fdb_future_get_error)
#define fdb_future_set_callback (*p_fdb_future_set_callback)
#define fdb_future_get_int64 (*p_fdb_future_get_int64)
#define fdb_future_get_value (*p_fdb_future_get_value)
#define fdb_future_get_key (*p_fdb_future_get_key)
#define fdb_future_get_keyvalue_array (*p_fdb_future_get_keyvalue_array)
#define fdb_future_get_key_array (*p_fdb_future_get_key_array)
#define fdb_future_get_string_array (*p_fdb_future_get_string_array)
#define fdb_future_get_mappedkeyvalue_array (*p_fdb_future_get_mappedkeyvalue_array)

static int as_len(size_t n) {
    return n > INT_MAX ? INT_MAX : (int)n;
}

// ---------------------------------------------------------------------------------------------
// API version and network thread
// ---------------------------------------------------------------------------------------------

// Booting and stopping
//
// The C API steps are: select the API version (once per process), set up the network (once), run
// it on a thread, stop it (final: it cannot start again). A step can fail without making the
// earlier ones undone, so the shim remembers each step that succeeded and a later boot goes on
// from there:
//
// - A failed setup (say a bad FDB_NETWORK_OPTION_* variable, 2022) keeps the selected version, and
//   the next boot tries the setup again. When the C API cannot set up again (it got far enough to
//   answer network_already_setup), the next boot returns the first error instead of that one.
// - A boot asks for one version, or for 0, "the version already selected, else the default". A
//   different version than the one selected fails with api_version_already_set (2201), like
//   Python's "FDB API already loaded at version".
// - A boot after `stop` fails with network_cannot_be_restarted (2025).
// - Network options (`BootConfig`) are applied after the selection and before the setup, the only
//   window the C API takes them in: fdb_network_set_option before a selection crashes, and most
//   options after the setup fail or are ignored. So the shim has no network option call of its
//   own. An option the C API refuses fails the boot with its error; the version stays selected
//   and the next boot applies its options again. Once the network is set up, a boot with options
//   fails with network_already_setup (2009), and one without goes on as before.
//
// Every boot and stop holds network_lock.

// error_code_api_version_already_set, error_code_network_already_setup and
// error_code_network_cannot_be_restarted.
#define ERR_API_VERSION_ALREADY_SET 2201
#define ERR_NETWORK_ALREADY_SETUP 2009
#define ERR_NETWORK_CANNOT_BE_RESTARTED 2025
// error_code_api_version_not_supported: a version older than MIN_API_VERSION, or newer than
// default_api_version().
#define ERR_API_VERSION_NOT_SUPPORTED 2203

static pthread_mutex_t network_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t network_thread;
// The API version selected, 0 before the first selection that succeeds.
static int selected_version = 0;
// Whether fdb_setup_network succeeded, and the first error it returned until then.
static int network_set_up = 0;
static int setup_error = 0;
// 0: not started, 1: running, 2: stopped (the C API cannot start the network again).
static int network_state = 0;
static int network_error = 0;

static void* run_network(void* arg) {
    (void)arg;
    network_error = fdb_run_network();
    return NULL;
}

int bfdb_stop(void);

// Stopping the network at process exit
//
// The C API wants fdb_stop_network() and a join of the network thread before the process exits.
// Programs often skip fdb.stop(), so the shim does it at exit. When it does so matters.
//
// libfdb_c is C++. Its function-local statics are built by whichever thread reaches them first,
// and their destructors are registered with __cxa_atexit at that moment. exit() runs everything
// registered with atexit and __cxa_atexit as one list, newest first. Some of these statics are
// first reached by the network thread after the network started, and the network thread uses
// them again while it shuts down: with client tracing on, `statState` in systemMonitor() is
// built when a database connects, and runNetwork() calls systemMonitor() once more after its
// event loop returns. An atexit hook registered at boot is older than those destructors, so it
// runs after them, and the network thread then shuts down on destroyed state: SIGSEGV with
// tracing on, a silent heap-use-after-free without (seen with AddressSanitizer).
//
// exit() runs the thread-local destructors of the calling thread before that list: glibc's
// __run_exit_handlers calls __call_tls_dtors first, and Apple's exit() runs the _tlv_atexit
// destructors first. So a load-time constructor registers a thread-local destructor of the main
// thread that stops the network. It runs before every libfdb_c destructor, whenever those were
// registered and whichever thread booted the network. The Rust client does the same
// (foundationdb-rs, foundationdb/src/api.rs, "Stopping the network at process exit"); Python and
// Java stop from their own shutdown hooks, which run before exit() starts.
//
// The atexit hook registered at boot stays as the fallback (both go through the idempotent
// bfdb_stop): it is what runs where the thread-local destructor cannot be registered (musl,
// other systems) and when exit() is called from another thread, which runs that thread's
// destructors, not the main thread's. With tracing on, that case still crashes: call fdb.stop()
// before such an exit. If the main thread ends with pthread_exit while other threads go on, the
// network stops then. Neither hook does anything when this client did not start the network.
//
// None of this replaces fdb.stop() at the end of a program that cares about a clean shutdown.

static void stop_at_exit(void) {
    if (!pthread_equal(pthread_self(), network_thread)) {
        bfdb_stop();
    }
}

static void stop_at_main_thread_exit(void* arg) {
    (void)arg;
    stop_at_exit();
}

#if defined(__APPLE__)
extern void _tlv_atexit(void (*func)(void*), void* arg);

__attribute__((constructor)) static void arm_main_thread_exit(void) {
    _tlv_atexit(stop_at_main_thread_exit, NULL);
}
#elif defined(__linux__)
// Weak: musl has no __cxa_thread_atexit_impl, and the atexit fallback then does the work.
extern int __cxa_thread_atexit_impl(void (*func)(void*), void* arg, void* dso_handle)
    __attribute__((weak));
extern void* __dso_handle;

// Load-time constructors run on the main thread, before main, in an executable.
__attribute__((constructor)) static void arm_main_thread_exit(void) {
    if (__cxa_thread_atexit_impl != NULL) {
        __cxa_thread_atexit_impl(stop_at_main_thread_exit, NULL, &__dso_handle);
    }
}
#endif

// 0 when libfdb_c cannot be loaded (`boot` then says why).
int bfdb_get_max_api_version(void) {
    if (load() != 0) {
        return 0;
    }
    return fdb_get_max_api_version();
}

// The oldest API version a boot accepts. Below 520, the offset at the end of a versionstamped
// key or value takes 2 bytes, and the client always writes 4 (Subspace.pack_with_versionstamp).
#define MIN_API_VERSION 520

// The newest API version both the headers and the library know: FDB_API_VERSION, or the
// library's maximum when it is lower. It is what a boot with `api_version` 0 selects, and the
// header version given to the library, which refuses one newer than its own (the capped select of
// fdb_c.h).
static int default_api_version(void) {
    int max = fdb_get_max_api_version();
    return max < FDB_API_VERSION ? max : FDB_API_VERSION;
}

static uint32_t load_u32_le(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Apply the network options encoded in `options` (see BootConfig in api.blood: per option, its
// code and the length of its value as little-endian u32, then the value), in order. 0, or the
// error of the first option the C API refuses.
static int apply_network_options(const uint8_t* options, size_t options_len) {
    size_t at = 0;
    while (at < options_len) {
        if (options_len - at < 8) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        int code = (int)load_u32_le(options + at);
        size_t len = load_u32_le(options + at + 4);
        at += 8;
        if (options_len - at < len) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        int err = fdb_network_set_option((FDBNetworkOption)code, options + at, as_len(len));
        if (err) {
            return err;
        }
        at += len;
    }
    return 0;
}

// The steps of a boot that have not succeeded yet (see "Booting and stopping"). Holds
// network_lock.
static int boot_locked(int api_version, const uint8_t* options, size_t options_len) {
    if (network_state == 2) {
        return ERR_NETWORK_CANNOT_BE_RESTARTED;
    }
    int err = load();
    if (err) {
        return err;
    }
    if (api_version == 0) {
        api_version = selected_version != 0 ? selected_version : default_api_version();
    }
    if (selected_version != 0) {
        if (api_version != selected_version) {
            return ERR_API_VERSION_ALREADY_SET;
        }
    } else {
        // The library would refuse a version newer than the header version passed with
        // api_version_invalid (2202): say not supported instead, as for one past its maximum.
        int newest = default_api_version();
        if (api_version < MIN_API_VERSION || api_version > newest) {
            return ERR_API_VERSION_NOT_SUPPORTED;
        }
        err = fdb_select_api_version_impl(api_version, newest);
        if (err) {
            return err;
        }
        selected_version = api_version;
    }
    if (sim != NULL) {
        // The simulator runs the network.
        return options_len != 0 ? ERR_NETWORK_ALREADY_SETUP : 0;
    }
    if (network_set_up) {
        if (options_len != 0) {
            return ERR_NETWORK_ALREADY_SETUP;
        }
        if (network_state == 1) {
            return 0;
        }
    } else {
        err = apply_network_options(options, options_len);
        if (err) {
            return err;
        }
        err = fdb_setup_network();
        if (err == ERR_NETWORK_ALREADY_SETUP && setup_error != 0) {
            return setup_error;
        }
        if (err) {
            if (setup_error == 0) {
                setup_error = err;
            }
            return err;
        }
        network_set_up = 1;
    }
    if (pthread_create(&network_thread, NULL, run_network, NULL) != 0) {
        return ERR_CLIENT_INVALID_OPERATION;
    }
    network_state = 1;
    // The fallback, see "Stopping the network at process exit".
    atexit(stop_at_exit);
    return 0;
}

// Select the API version (0: the one selected already, else the default), apply the network
// options, set up the network and run it on its own thread. Safe to call more than once and from
// any thread: later calls without options return 0 once the network runs, as long as they ask
// for the same version.
int bfdb_boot(int api_version, const uint8_t* options, size_t options_len) {
    pthread_mutex_lock(&network_lock);
    int err = boot_locked(api_version, options, options_len);
    pthread_mutex_unlock(&network_lock);
    return err;
}

static void wake_waiters_after_stop(void);

// Stop the network and wait for its thread, then wake every wait that is left (its future can
// no longer become ready). Final for the process.
int bfdb_stop(void) {
    int err = 0;
    if (sim != NULL) {
        return 0;
    }
    pthread_mutex_lock(&network_lock);
    if (network_state == 1) {
        err = fdb_stop_network();
        if (!err) {
            pthread_join(network_thread, NULL);
            err = network_error;
        }
        network_state = 2;
        wake_waiters_after_stop();
    }
    pthread_mutex_unlock(&network_lock);
    return err;
}

// ---------------------------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------------------------

// Copy the message of `code` into `out` and return its full length.
size_t bfdb_error_message(int code, uint8_t* out, size_t cap) {
    const char* msg = load() == 0 ? fdb_get_error(code) : "libfdb_c could not be loaded";
    size_t n = strlen(msg);
    if (out != NULL && cap > 0) {
        memcpy(out, msg, n < cap ? n : cap);
    }
    return n;
}

int bfdb_error_predicate(int predicate, int code) {
    if (load() != 0) {
        return 0;
    }
    return fdb_error_predicate(predicate, code);
}

// ---------------------------------------------------------------------------------------------
// Database
// ---------------------------------------------------------------------------------------------

// A database handle is reference counted, so that tasks can share one FDBDatabase: each one
// holds its own linear `Database` (`Database.share` takes another reference) and closes it, and
// the last close destroys the FDBDatabase. An FDBDatabase is thread-safe in the C API.
struct bfdb_database {
    FDBDatabase* db;
    atomic_uint_fast64_t refs;
    // The stage whose database this is, in the simulator (never destroyed here); else NULL.
    void* stage;
};

// Open the database of the cluster file at `path`, or of the default cluster file when `path`
// is empty.
int bfdb_create_database(const uint8_t* path, size_t path_len, uint64_t* out_db) {
    char buf[4096];
    const char* cpath = NULL;
    FDBDatabase* db = NULL;
    *out_db = 0;
    if (path_len > 0) {
        if (path_len >= sizeof buf || memchr(path, 0, path_len) != NULL) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        memcpy(buf, path, path_len);
        buf[path_len] = 0;
        cpath = buf;
    }
    struct bfdb_database* h = malloc(sizeof *h);
    if (h == NULL) {
        return ERR_INTERNAL;
    }
    if (sim != NULL) {
        // A cluster file, or no stage to take the database of (in the factory).
        if (cpath != NULL || sim->current() == NULL) {
            free(h);
            return ERR_CLIENT_INVALID_OPERATION;
        }
        h->db = sim->database();
        h->stage = sim->current();
        atomic_init(&h->refs, 1);
        sim->opened(h->stage);
        *out_db = HANDLE(h);
        return 0;
    }
    h->stage = NULL;
    int err = fdb_create_database(cpath, &db);
    if (err != 0) {
        free(h);
        return err;
    }
    h->db = db;
    atomic_init(&h->refs, 1);
    *out_db = HANDLE(h);
    return 0;
}

// Take another reference to the database.
void bfdb_database_share(uint64_t db) {
    struct bfdb_database* h = (struct bfdb_database*)(uintptr_t)db;
    atomic_fetch_add_explicit(&h->refs, 1, memory_order_relaxed);
}

// Drop a reference; the last one destroys the database.
void bfdb_database_destroy(uint64_t db) {
    struct bfdb_database* h = (struct bfdb_database*)(uintptr_t)db;
    if (atomic_fetch_sub_explicit(&h->refs, 1, memory_order_acq_rel) == 1) {
        if (h->stage != NULL) {
            sim->closed(h->stage);
        } else {
            fdb_database_destroy(h->db);
        }
        free(h);
    }
}

int bfdb_database_set_option(uint64_t db, int option, const uint8_t* value, size_t value_len) {
    return fdb_database_set_option(AS_DB(db), (FDBDatabaseOption)option, value, as_len(value_len));
}

// The client's status report, as JSON (a key future), or unsupported_operation with a libfdb_c
// older than 7.2 (a late function).
int bfdb_database_get_client_status(uint64_t db, uint64_t* out_f) {
    *out_f = 0;
    if (p_fdb_database_get_client_status == NULL) {
        return ERR_UNSUPPORTED_OPERATION;
    }
    *out_f = HANDLE(p_fdb_database_get_client_status(AS_DB(db)));
    return 0;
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
// that is written once and nobody reads, so it stays readable: a wake that comes before the
// waiter parks is not lost.
//
// A future that is still pending when the network stops never becomes ready, and its callback
// never runs. So every handoff a waiter still holds is in the `waiters` list, and `bfdb_stop`
// signals them once the network thread is gone. The callback's part (signal, then drop its
// reference) is done exactly once, by whichever of the callback and the stop claims it first. A
// waiter that wakes to a future that is not ready knows that the network stopped.
//
// When the process is out of descriptors, the handoff has no descriptor (`read_fd` -1): the
// signal is `fired` with a condition variable, and the waiter blocks its thread on it in
// bfdb_future_wait_blocking (#71). So does a waiter whose poller could not get a descriptor,
// on the handoff's descriptor itself. Either way the wait needs no new descriptor and is still
// woken by the callback or the stop, but it cannot be cancelled.
typedef struct bfdb_handoff {
    atomic_int refs;
    atomic_int fired;
    int read_fd;
    int write_fd;
    // Only when `read_fd` is -1.
    pthread_mutex_t lock;
    pthread_cond_t cond;
    // In `waiters` from bfdb_future_wait_start until bfdb_future_wait_release, under
    // waiters_lock. Listed implies that the waiter's reference is held.
    struct bfdb_handoff* prev;
    struct bfdb_handoff* next;
    // In the simulator: the stage suspended in bfdb_future_wait_blocking, NULL when none is.
    void* stage;
} bfdb_handoff;

static pthread_mutex_t waiters_lock = PTHREAD_MUTEX_INITIALIZER;
static bfdb_handoff* waiters = NULL;
// Set by bfdb_stop, under waiters_lock: a wait that starts afterwards fails at once.
static int waiters_stopped = 0;

static void handoff_release(bfdb_handoff* h) {
    if (atomic_fetch_sub_explicit(&h->refs, 1, memory_order_acq_rel) != 1) {
        return;
    }
    if (h->read_fd < 0) {
        pthread_cond_destroy(&h->cond);
        pthread_mutex_destroy(&h->lock);
    } else {
        close(h->read_fd);
        if (h->write_fd != h->read_fd) {
            close(h->write_fd);
        }
    }
    free(h);
}

static void handoff_unlink(bfdb_handoff* h) {
    if (h->prev != NULL) {
        h->prev->next = h->next;
    } else {
        waiters = h->next;
    }
    if (h->next != NULL) {
        h->next->prev = h->prev;
    }
    h->prev = NULL;
    h->next = NULL;
}

// The callback's part: signal, then drop the callback's reference. Only the first call does it.
static void handoff_signal_once(bfdb_handoff* h) {
    if (atomic_exchange_explicit(&h->fired, 1, memory_order_acq_rel) != 0) {
        return;
    }
    if (h->stage != NULL) {
        // In the simulator, on its thread: run the stage until it waits again or ends. It drops
        // the waiter's reference, not this one.
        sim->resume(h->stage);
    } else if (h->read_fd < 0) {
        // The waiter checks `fired` under the lock, so it cannot miss this broadcast.
        pthread_mutex_lock(&h->lock);
        pthread_cond_broadcast(&h->cond);
        pthread_mutex_unlock(&h->lock);
    } else {
        uint64_t one = 1;
        ssize_t n;
        do {
            n = write(h->write_fd, &one, sizeof one);
        } while (n < 0 && errno == EINTR);
    }
    handoff_release(h);
}

// Runs on the network thread (or inline in fdb_future_set_callback when the future is already
// ready). Never calls back into FDB.
static void handoff_fire(FDBFuture* f, void* param) {
    (void)f;
    handoff_signal_once(param);
}

// Called by bfdb_stop once the network thread has returned.
static void wake_waiters_after_stop(void) {
    pthread_mutex_lock(&waiters_lock);
    waiters_stopped = 1;
    // Signalling may drop the callback's reference, never the waiter's: the list stays valid.
    for (bfdb_handoff* h = waiters; h != NULL; h = h->next) {
        handoff_signal_once(h);
    }
    pthread_mutex_unlock(&waiters_lock);
}

void bfdb_future_wait_release(uint64_t handoff);

static int handoff_signal(bfdb_handoff* h) {
#ifdef __linux__
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    h->read_fd = fd;
    h->write_fd = fd;
#else
    // macOS has no pipe2, so a concurrent exec may inherit these two descriptors before
    // FD_CLOEXEC is set. They only carry a wake, so the leak is harmless.
    int fds[2];
    if (pipe(fds) != 0) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        int flags = fcntl(fds[i], F_GETFL);
        if (fcntl(fds[i], F_SETFD, FD_CLOEXEC) != 0 || flags < 0 ||
            fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) != 0) {
            close(fds[0]);
            close(fds[1]);
            return -1;
        }
    }
    h->read_fd = fds[0];
    h->write_fd = fds[1];
#endif
    return 0;
}

// Register (step 2): allocate the handoff with two references, list it and set the callback with
// it as the parameter. On success, the waiter parks on `*out_fd` until it is readable, then drops
// its reference with bfdb_future_wait_release(*out_handoff). The callback (or the stop) may
// already have signalled. Fails with shutdown_in_progress (1043) once the network is stopped.
// Out of descriptors, and in the simulator, `*out_fd` is -1: the waiter blocks in
// bfdb_future_wait_blocking instead.
int bfdb_future_wait_start(uint64_t f, uint64_t* out_handoff, int* out_fd) {
    *out_handoff = 0;
    *out_fd = -1;
    bfdb_handoff* h = malloc(sizeof *h);
    if (h == NULL) {
        return ERR_INTERNAL;
    }
    h->stage = NULL;
    // In the simulator, the stage suspends in bfdb_future_wait_blocking: no descriptor.
    if (sim != NULL || handoff_signal(h) != 0) {
        h->read_fd = -1;
        h->write_fd = -1;
        if (pthread_mutex_init(&h->lock, NULL) != 0) {
            free(h);
            return ERR_INTERNAL;
        }
        if (pthread_cond_init(&h->cond, NULL) != 0) {
            pthread_mutex_destroy(&h->lock);
            free(h);
            return ERR_INTERNAL;
        }
    }
    atomic_init(&h->refs, 2);
    atomic_init(&h->fired, 0);
    h->prev = NULL;
    h->next = NULL;
    pthread_mutex_lock(&waiters_lock);
    if (waiters_stopped) {
        pthread_mutex_unlock(&waiters_lock);
        atomic_store(&h->refs, 1);
        handoff_release(h);
        return ERR_SHUTDOWN_IN_PROGRESS;
    }
    h->next = waiters;
    if (waiters != NULL) {
        waiters->prev = h;
    }
    waiters = h;
    pthread_mutex_unlock(&waiters_lock);
    int err = fdb_future_set_callback(AS_F(f), handoff_fire, h);
    if (err) {
        // The callback will never run: drop its reference (unless the stop did) and the waiter's.
        if (atomic_exchange_explicit(&h->fired, 1, memory_order_acq_rel) == 0) {
            handoff_release(h);
        }
        bfdb_future_wait_release(HANDLE(h));
        return err;
    }
    *out_handoff = HANDLE(h);
    *out_fd = h->read_fd;
    return 0;
}

// The park of a waiter that cannot poll (step 3 without a poller): block the thread until the
// callback or the stop signals the handoff. Needs no new descriptor and cannot be cancelled.
//
// In the simulator, suspend the stage instead: the callback runs on the simulator's thread and
// resumes it (handoff_signal_once).
void bfdb_future_wait_blocking(uint64_t handoff) {
    bfdb_handoff* h = (bfdb_handoff*)(uintptr_t)handoff;
    if (sim != NULL) {
        if (atomic_load_explicit(&h->fired, memory_order_acquire) == 0) {
            h->stage = sim->current();
            while (atomic_load_explicit(&h->fired, memory_order_acquire) == 0) {
                sim->suspend();
            }
            h->stage = NULL;
        }
        return;
    }
    if (h->read_fd < 0) {
        pthread_mutex_lock(&h->lock);
        while (atomic_load_explicit(&h->fired, memory_order_acquire) == 0) {
            pthread_cond_wait(&h->cond, &h->lock);
        }
        pthread_mutex_unlock(&h->lock);
        return;
    }
    struct pollfd p = {.fd = h->read_fd, .events = POLLIN, .revents = 0};
    while (poll(&p, 1, -1) < 0 && errno == EINTR) {
    }
}

// Release (step 6): unlist the handoff and drop the waiter's reference. 0 is no handoff.
void bfdb_future_wait_release(uint64_t handoff) {
    if (handoff == 0) {
        return;
    }
    bfdb_handoff* h = (bfdb_handoff*)(uintptr_t)handoff;
    pthread_mutex_lock(&waiters_lock);
    handoff_unlink(h);
    pthread_mutex_unlock(&waiters_lock);
    handoff_release(h);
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

// libfdb_c hands out its key-value and key arrays at addresses that are not always aligned for
// their packed structs (UBSan sees misaligned FDBKeyValue reads), so every element is copied out
// with memcpy instead of being read in place.
static FDBKeyValue kv_at(const FDBKeyValue* kv, int i) {
    FDBKeyValue row;
    memcpy(&row, (const unsigned char*)kv + (size_t)i * sizeof row, sizeof row);
    return row;
}

static FDBKey key_at(const FDBKey* keys, int i) {
    FDBKey key;
    memcpy(&key, (const unsigned char*)keys + (size_t)i * sizeof key, sizeof key);
    return key;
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
            FDBKeyValue row = kv_at(kv, i);
            bytes += 8 + (size_t)row.key_length + (size_t)row.value_length;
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
        FDBKeyValue row = kv_at(kv, i);
        size_t need = 8 + (size_t)row.key_length + (size_t)row.value_length;
        if ((size_t)(end - p) < need) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        p = put_u32_le(p, (uint32_t)row.key_length);
        memcpy(p, row.key, (size_t)row.key_length);
        p += row.key_length;
        p = put_u32_le(p, (uint32_t)row.value_length);
        memcpy(p, row.value, (size_t)row.value_length);
        p += row.value_length;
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
            bytes += 4 + (size_t)key_at(keys, i).key_length;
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
        FDBKey key = key_at(keys, i);
        size_t need = 4 + (size_t)key.key_length;
        if ((size_t)(end - p) < need) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        p = put_u32_le(p, (uint32_t)key.key_length);
        memcpy(p, key.key, (size_t)key.key_length);
        p += key.key_length;
    }
    return 0;
}

// The addresses of the storage servers that hold a key (the locality API, #78).
uint64_t bfdb_transaction_get_addresses_for_key(uint64_t tr, const uint8_t* key, size_t key_len) {
    return HANDLE(fdb_transaction_get_addresses_for_key(AS_TR(tr), key, as_len(key_len)));
}

// The array of C strings can be misaligned too (UBSan), like the arrays above.
static const char* str_at(const char** strings, int i) {
    const char* str;
    memcpy(&str, (const unsigned char*)strings + (size_t)i * sizeof str, sizeof str);
    return str;
}

// The string array of a ready future: its count and the size of its encoding by
// bfdb_future_string_array_copy (u32 LE length then the string, for each string).
int bfdb_future_string_array_size(uint64_t f, int* out_count, size_t* out_bytes) {
    const char** strings = NULL;
    int count = 0;
    int err = fdb_future_get_string_array(AS_F(f), &strings, &count);
    size_t bytes = 0;
    if (!err) {
        for (int i = 0; i < count; i++) {
            bytes += 4 + strlen(str_at(strings, i));
        }
    }
    *out_count = count;
    *out_bytes = bytes;
    return err;
}

int bfdb_future_string_array_copy(uint64_t f, uint8_t* out, size_t cap) {
    const char** strings = NULL;
    int count = 0;
    int err = fdb_future_get_string_array(AS_F(f), &strings, &count);
    if (err) {
        return err;
    }
    uint8_t* p = out;
    uint8_t* end = out + cap;
    for (int i = 0; i < count; i++) {
        const char* str = str_at(strings, i);
        size_t len = strlen(str);
        if ((size_t)(end - p) < 4 + len) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        p = put_u32_le(p, (uint32_t)len);
        memcpy(p, str, len);
        p += len;
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// The rest of the C API (#84): connection strings, client version, busyness, mapped ranges
// ---------------------------------------------------------------------------------------------

// Open the database of a cluster given by its connection string (the contents of a cluster file),
// or unsupported_operation with a libfdb_c 7.1 (a late function).
int bfdb_create_database_from_connection_string(const uint8_t* cs, size_t cs_len, uint64_t* out_db) {
    *out_db = 0;
    if (sim != NULL) {
        return ERR_CLIENT_INVALID_OPERATION;
    }
    if (p_fdb_create_database_from_connection_string == NULL) {
        return ERR_UNSUPPORTED_OPERATION;
    }
    if (memchr(cs, 0, cs_len) != NULL) {
        return ERR_CLIENT_INVALID_OPERATION;
    }
    char* buf = malloc(cs_len + 1);
    struct bfdb_database* h = malloc(sizeof *h);
    if (buf == NULL || h == NULL) {
        free(buf);
        free(h);
        return ERR_INTERNAL;
    }
    memcpy(buf, cs, cs_len);
    buf[cs_len] = 0;
    FDBDatabase* db = NULL;
    int err = p_fdb_create_database_from_connection_string(buf, &db);
    free(buf);
    if (err != 0) {
        free(h);
        return err;
    }
    // A reference-counted handle, like bfdb_create_database's.
    h->db = db;
    h->stage = NULL;
    atomic_init(&h->refs, 1);
    *out_db = HANDLE(h);
    return 0;
}

// How busy the client's network thread is, from 0 (idle) to 1 (saturated), as the bits of a
// double.
uint64_t bfdb_database_get_main_thread_busyness(uint64_t db) {
    double busy = fdb_database_get_main_thread_busyness(AS_DB(db));
    uint64_t bits;
    memcpy(&bits, &busy, sizeof bits);
    return bits;
}

// Copy the version string of the loaded libfdb_c into `out` (up to `cap` bytes) and return its
// length, or 0 when the library cannot be loaded.
size_t bfdb_get_client_version(uint8_t* out, size_t cap) {
    if (load() != 0) {
        return 0;
    }
    const char* v = fdb_get_client_version();
    size_t n = v == NULL ? 0 : strlen(v);
    memcpy(out, v, n < cap ? n : cap);
    return n;
}

uint64_t bfdb_transaction_get_mapped_range(uint64_t tr,
                                           const uint8_t* begin,
                                           size_t begin_len,
                                           int begin_or_equal,
                                           int begin_offset,
                                           const uint8_t* end,
                                           size_t end_len,
                                           int end_or_equal,
                                           int end_offset,
                                           const uint8_t* mapper,
                                           size_t mapper_len,
                                           int limit,
                                           int target_bytes,
                                           int mode,
                                           int iteration,
                                           int snapshot,
                                           int reverse) {
    return HANDLE(fdb_transaction_get_mapped_range(AS_TR(tr),
                                                   begin,
                                                   as_len(begin_len),
                                                   begin_or_equal,
                                                   begin_offset,
                                                   end,
                                                   as_len(end_len),
                                                   end_or_equal,
                                                   end_offset,
                                                   mapper,
                                                   as_len(mapper_len),
                                                   limit,
                                                   target_bytes,
                                                   (FDBStreamingMode)mode,
                                                   iteration,
                                                   snapshot,
                                                   reverse));
}

// Elements of the arrays libfdb_c hands out are copied out with memcpy: they are not always
// aligned for their structs.
static FDBMappedKeyValue mapped_at(const FDBMappedKeyValue* kvs, int i) {
    FDBMappedKeyValue m;
    memcpy(&m, (const unsigned char*)kvs + (size_t)i * sizeof m, sizeof m);
    return m;
}

static FDBKeyValue mapped_row_at(const FDBKeyValue* rows, int i) {
    FDBKeyValue row;
    memcpy(&row, (const unsigned char*)rows + (size_t)i * sizeof row, sizeof row);
    return row;
}

// The size of one mapped row in the encoding of bfdb_future_mapped_copy.
static size_t mapped_size(FDBMappedKeyValue m) {
    size_t n = 8 + (size_t)m.key.key_length + (size_t)m.value.key_length;
    n += 2 * 9 + (size_t)m.getRange.begin.key.key_length + (size_t)m.getRange.end.key.key_length;
    n += 4;
    for (int j = 0; j < m.getRange.m_size; j++) {
        FDBKeyValue row = mapped_row_at(m.getRange.data, j);
        n += 8 + (size_t)row.key_length + (size_t)row.value_length;
    }
    return n;
}

// The mapped array of a ready get_mapped_range: its count, whether more rows remain, and the
// size of its encoding by bfdb_future_mapped_copy.
int bfdb_future_mapped_size(uint64_t f, int* out_count, int* out_more, size_t* out_bytes) {
    const FDBMappedKeyValue* kvs = NULL;
    int count = 0;
    fdb_bool_t more = 0;
    int err = fdb_future_get_mappedkeyvalue_array(AS_F(f), &kvs, &count, &more);
    size_t bytes = 0;
    if (!err) {
        for (int i = 0; i < count; i++) {
            bytes += mapped_size(mapped_at(kvs, i));
        }
    }
    *out_count = count;
    *out_more = more;
    *out_bytes = bytes;
    return err;
}

static uint8_t* put_bytes(uint8_t* p, const uint8_t* b, int len) {
    p = put_u32_le(p, (uint32_t)len);
    memcpy(p, b, (size_t)len);
    return p + len;
}

static uint8_t* put_selector(uint8_t* p, FDBKeySelector sel) {
    p = put_bytes(p, sel.key.key, sel.key.key_length);
    *p++ = sel.orEqual ? 1 : 0;
    return put_u32_le(p, (uint32_t)sel.offset);
}

// Encode the mapped array as, for each row: key and value (u32 LE length, bytes), the begin and
// end selectors of its secondary read (u32 LE length, key, u8 or_equal, i32 LE offset), the
// number of rows it read (u32 LE), and those rows (as bfdb_future_kv_copy). `cap` must be at
// least the size bfdb_future_mapped_size gave.
int bfdb_future_mapped_copy(uint64_t f, uint8_t* out, size_t cap) {
    const FDBMappedKeyValue* kvs = NULL;
    int count = 0;
    fdb_bool_t more = 0;
    int err = fdb_future_get_mappedkeyvalue_array(AS_F(f), &kvs, &count, &more);
    if (err) {
        return err;
    }
    uint8_t* p = out;
    uint8_t* end = out + cap;
    for (int i = 0; i < count; i++) {
        FDBMappedKeyValue m = mapped_at(kvs, i);
        if ((size_t)(end - p) < mapped_size(m)) {
            return ERR_CLIENT_INVALID_OPERATION;
        }
        p = put_bytes(p, m.key.key, m.key.key_length);
        p = put_bytes(p, m.value.key, m.value.key_length);
        p = put_selector(p, m.getRange.begin);
        p = put_selector(p, m.getRange.end);
        p = put_u32_le(p, (uint32_t)m.getRange.m_size);
        for (int j = 0; j < m.getRange.m_size; j++) {
            FDBKeyValue row = mapped_row_at(m.getRange.data, j);
            p = put_bytes(p, row.key, row.key_length);
            p = put_bytes(p, row.value, row.value_length);
        }
    }
    return 0;
}
