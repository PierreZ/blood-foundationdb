// The C side of fdb.sim: a Blood workload inside FoundationDB's simulator.
//
// `fdbserver -r simulation` loads the workload library through its C workload interface
// (CWorkload.h, `useCAPI = true`), calls `workloadCFactory` (a Blood export, see sim.blood) once
// per client, then runs the stages setup, start and check of every client on its one thread. A
// stage must not block that thread: it starts its work and returns, and it ends when its promise
// is sent.
//
// The client blocks in its waits, and Blood has no coroutines of its own, so each stage runs on a
// stack of its own (a ucontext coroutine). When the stage waits on a future that is not ready,
// it sets the future's callback and switches back to the simulator; the callback, which the
// simulator runs on the same thread, switches into the stage again (`fdb_blood.c`, "Inside
// FoundationDB's simulator"). Only one stage runs at a time and the simulator decides the order,
// so a run stays a function of its seed.
//
// Blood's runtime keeps per-thread state in this library's TLS block: the chain of trap handlers
// that a trap unwinds to, and the thread's arenas. Stages interleave on one thread, so each stage
// gets its own copy of the block, swapped in and out around every switch, starting from the
// block's initial image, and leaves the runtime (blood_thread_leave) when it ends. Without the
// swap, a trap in one stage unwinds into the stack of another.
//
// Linux only (ucontext, dl_iterate_phdr's dlpi_tls_data).

#define _GNU_SOURCE
#include <link.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#define FDB_API_VERSION 740
#include "CWorkload.h"

// --- The client's C layer (fdb/c/fdb_blood.c), linked into the same library.

struct bfdb_sim_hooks {
	FDBDatabase* (*database)(void);
	void* (*current)(void);
	void (*suspend)(void);
	void (*resume)(void* stage);
	void (*opened)(void* stage);
	void (*closed)(void* stage);
};
extern void bfdb_sim_install(const struct bfdb_sim_hooks* hooks);
extern int bfdb_boot(int api_version, const uint8_t* options, size_t options_len);
extern int bfdb_future_wait_start(uint64_t f, uint64_t* out_handoff, int* out_fd);
extern void bfdb_future_wait_blocking(uint64_t handoff);
extern void bfdb_future_wait_release(uint64_t handoff);
extern int bfdb_future_error(uint64_t f);
extern void bfdb_future_destroy(uint64_t f);
extern int bfdb_future_is_ready(uint64_t f);

// --- The workload's Blood exports (sim.blood documents them) and Blood's runtime hooks.

// Weak: a library without the export loads, and every stage fails (BloodWorkloadMissing).
extern int32_t bfdb_sim_run(int32_t stage) __attribute__((weak));
extern int32_t blood_cdylib_last_trap(void);
extern const char* blood_last_trap_msg(void);
extern int32_t blood_thread_leave(void);

// --- Blood's TLS block

static char* tls_block;      // this thread's block of this library
static size_t tls_size;
static const char* tls_init; // the initial image: tls_init_size bytes, then zeros
static size_t tls_init_size;
static __thread char tls_probe;

static int find_tls(struct dl_phdr_info* info, size_t size, void* data) {
	(void)size;
	(void)data;
	for (int i = 0; i < info->dlpi_phnum; i++) {
		const ElfW(Phdr)* ph = &info->dlpi_phdr[i];
		char* b = info->dlpi_tls_data;
		if (ph->p_type != PT_TLS || b == NULL)
			continue;
		if (&tls_probe >= b && &tls_probe < b + ph->p_memsz) {
			tls_block = b;
			tls_size = ph->p_memsz;
			tls_init = (const char*)(info->dlpi_addr + ph->p_vaddr);
			tls_init_size = ph->p_filesz;
			return 1;
		}
	}
	return 0;
}

static void tls_locate(void) {
	if (tls_block != NULL)
		return;
	tls_probe = 1; // allocates the block on this thread
	dl_iterate_phdr(find_tls, NULL);
	if (tls_block == NULL) {
		fprintf(stderr, "fdb.sim: the library's TLS block was not found\n");
		abort();
	}
}

// --- Workloads and stages

// The stack of a stage. Lazily committed; the lowest page is a guard.
#define STACK_SIZE ((size_t)8 << 20)
#define GUARD_SIZE ((size_t)64 << 10)

// The stage's result when the library has no bfdb_sim_run export.
#define MISSING_RUN INT32_MIN

enum { STAGE_SETUP = 0, STAGE_START = 1, STAGE_CHECK = 2 };
static const char* const STAGE_NAMES[] = { "setup", "start", "check" };

typedef struct Coro {
	ucontext_t self; // the stage, while the simulator runs
	ucontext_t back; // whoever resumed the stage, while it runs
	char* stack;
	char* tls;      // the stage's TLS block while it is switched out
	char* host_tls; // the resumer's TLS block while the stage runs
	int done;
	int32_t result;
	int32_t trap;
	char trap_msg[512];
} Coro;

typedef struct Metric {
	char* name;
	double value;
	int avg;
} Metric;

typedef struct Work {
	FDBWorkloadContext ctx;
	char* name;
	FDBDatabase* db; // of the running stage
	int open_databases; // handles to it (fdb_blood.c)
	Coro* co;        // the running stage, NULL between stages
	int stage;
	FDBPromise promise;
	double check_timeout;
	uint8_t* state;
	size_t state_len;
	char* option; // the last option read (bfdb_sim_option)
	size_t option_len;
	Metric* metrics;
	int metrics_len;
} Work;

// The stage running now (NULL on the simulator's own stack), and the workload being created.
static Work* current;
static Work* creating;

static Work* work(void) {
	return current != NULL ? current : creating;
}

static void trace_pairs(Work* w, FDBSeverity sev, const char* name, const FDBStringPair* d, int n) {
	w->ctx.vt->trace(w->ctx.inner, sev, name, d, n);
}

static void trampoline(void) {
	Work* w = current;
	Coro* co = w->co;
	co->result = bfdb_sim_run != NULL ? bfdb_sim_run(w->stage) : MISSING_RUN;
	co->trap = blood_cdylib_last_trap();
	if (co->trap)
		snprintf(co->trap_msg, sizeof co->trap_msg, "%s", blood_last_trap_msg());
	blood_thread_leave();
	co->done = 1;
	// Returning switches to uc_link, the resumer.
}

static void stage_free(Coro* co) {
	munmap(co->stack, STACK_SIZE);
	free(co->tls);
	free(co->host_tls);
	free(co);
}

// Back on the simulator's stack after the stage ended: report, then send the promise.
static void stage_end(Work* w) {
	Coro* co = w->co;
	w->co = NULL;
	w->db = NULL;
	const char* stage = STAGE_NAMES[w->stage];
	if (co->trap) {
		FDBStringPair d[] = { { "Workload", w->name }, { "Stage", stage }, { "Trap", co->trap_msg } };
		trace_pairs(w, FDBSeverity_Error, "BloodWorkloadTrap", d, 3);
	} else if (co->result == MISSING_RUN) {
		FDBStringPair d[] = { { "Workload", w->name }, { "Stage", stage } };
		trace_pairs(w, FDBSeverity_Error, "BloodWorkloadMissing", d, 2);
	} else if (co->result != 0) {
		char code[16];
		snprintf(code, sizeof code, "%d", co->result);
		FDBStringPair d[] = { { "Workload", w->name }, { "Stage", stage }, { "Result", code } };
		trace_pairs(w, FDBSeverity_Error, "BloodWorkloadFailed", d, 3);
	}
	int open = w->open_databases;
	if (open > 0) {
		char n[16];
		snprintf(n, sizeof n, "%d", open);
		FDBStringPair d[] = { { "Workload", w->name }, { "Stage", stage }, { "Open", n } };
		trace_pairs(w, FDBSeverity_Error, "BloodDatabaseKept", d, 3);
	}
	stage_free(co);
	FDBPromise p = w->promise;
	p.vt->send(p.inner, true);
	p.vt->free(p.inner);
}

// Run `w`'s stage until it waits or ends. Called on the simulator's stack, or on another stage's
// stack when a future becomes ready while that stage runs: everything it changes is restored.
static void resume(Work* w) {
	Work* resumer = current;
	Coro* co = w->co;
	current = w;
	memcpy(co->host_tls, tls_block, tls_size);
	memcpy(tls_block, co->tls, tls_size);
	swapcontext(&co->back, &co->self);
	memcpy(co->tls, tls_block, tls_size);
	memcpy(tls_block, co->host_tls, tls_size);
	current = resumer;
	if (co->done)
		stage_end(w);
}

static void stage_begin(OpaqueWorkload* inner, FDBDatabase* db, FDBPromise done, int stage) {
	Work* w = (Work*)inner;
	tls_locate();
	Coro* co = calloc(1, sizeof *co);
	char* stack = mmap(NULL, STACK_SIZE, PROT_READ | PROT_WRITE,
	                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_NORESERVE, -1, 0);
	if (co == NULL || stack == MAP_FAILED) {
		fprintf(stderr, "fdb.sim: out of memory for a stage\n");
		abort();
	}
	mprotect(stack, GUARD_SIZE, PROT_NONE);
	co->stack = stack;
	co->tls = calloc(1, tls_size);
	co->host_tls = malloc(tls_size);
	if (co->tls == NULL || co->host_tls == NULL) {
		fprintf(stderr, "fdb.sim: out of memory for a stage\n");
		abort();
	}
	memcpy(co->tls, tls_init, tls_init_size);
	getcontext(&co->self);
	co->self.uc_stack.ss_sp = stack;
	co->self.uc_stack.ss_size = STACK_SIZE;
	co->self.uc_link = &co->back;
	makecontext(&co->self, trampoline, 0);
	w->db = db;
	w->stage = stage;
	w->promise = done;
	w->co = co;
	resume(w);
}

static void w_setup(OpaqueWorkload* w, FDBDatabase* db, FDBPromise done) {
	stage_begin(w, db, done, STAGE_SETUP);
}
static void w_start(OpaqueWorkload* w, FDBDatabase* db, FDBPromise done) {
	stage_begin(w, db, done, STAGE_START);
}
static void w_check(OpaqueWorkload* w, FDBDatabase* db, FDBPromise done) {
	stage_begin(w, db, done, STAGE_CHECK);
}

static void w_free(OpaqueWorkload* inner) {
	Work* w = (Work*)inner;
	for (int i = 0; i < w->metrics_len; i++)
		free(w->metrics[i].name);
	free(w->metrics);
	free(w->state);
	free(w->option);
	free(w->name);
	if (creating == w)
		creating = NULL;
	free(w);
}

static void w_metrics(OpaqueWorkload* inner, FDBMetrics out) {
	Work* w = (Work*)inner;
	out.vt->reserve(out.inner, w->metrics_len);
	for (int i = 0; i < w->metrics_len; i++) {
		FDBMetric m = { w->metrics[i].name, NULL, w->metrics[i].value, w->metrics[i].avg != 0 };
		out.vt->push(out.inner, m);
	}
}

static double w_check_timeout(OpaqueWorkload* inner) {
	return ((Work*)inner)->check_timeout;
}

static struct FDBWorkload_VT vtable = {
	w_free, w_setup, w_start, w_check, w_metrics, w_check_timeout,
};

// --- Hooks for the client's C layer

static FDBDatabase* hook_database(void) {
	return current != NULL ? current->db : NULL;
}
static void* hook_current(void) {
	return current;
}
static void hook_suspend(void) {
	Coro* co = current->co;
	swapcontext(&co->self, &co->back);
}
static void hook_resume(void* stage) {
	resume((Work*)stage);
}
static void hook_opened(void* stage) {
	((Work*)stage)->open_databases++;
}
static void hook_closed(void* stage) {
	((Work*)stage)->open_databases--;
}
static const struct bfdb_sim_hooks hooks = {
	hook_database, hook_current, hook_suspend, hook_resume, hook_opened, hook_closed,
};

// --- What sim.blood calls

static char* copy_str(const uint8_t* s, size_t n) {
	char* c = malloc(n + 1);
	if (c == NULL) {
		fprintf(stderr, "fdb.sim: out of memory\n");
		abort();
	}
	memcpy(c, s, n);
	c[n] = 0;
	return c;
}

static size_t copy_out(const void* src, size_t n, uint8_t* out, size_t cap) {
	if (out != NULL && cap > 0)
		memcpy(out, src, n < cap ? n : cap);
	return n;
}

// Create the workload of one client from the simulator's context; selects the API version (the
// default: 7.4, capped by the libfdb_c loaded). Returns the workload, which the factory returns
// with bfdb_sim_vtable(), or 0 when libfdb_c could not be loaded (`*out_err` says why).
uint64_t bfdb_sim_create(uint64_t name, int32_t api_version, uint64_t inner, uint64_t vt, int32_t* out_err) {
	bfdb_sim_install(&hooks);
	Work* w = calloc(1, sizeof *w);
	if (w == NULL) {
		fprintf(stderr, "fdb.sim: out of memory\n");
		abort();
	}
	w->ctx.api_version = api_version;
	w->ctx.inner = (OpaqueWorkloadContext*)(uintptr_t)inner;
	w->ctx.vt = (struct FDBWorkloadContext_VT*)(uintptr_t)vt;
	const char* n = (const char*)(uintptr_t)name;
	w->name = copy_str((const uint8_t*)n, strlen(n));
	w->check_timeout = 3000.0;
	creating = w;
	*out_err = bfdb_boot(0, NULL, 0);
	if (*out_err != 0) {
		char code[16];
		snprintf(code, sizeof code, "%d", *out_err);
		FDBStringPair d[] = { { "Workload", w->name }, { "Error", code } };
		trace_pairs(w, FDBSeverity_Error, "BloodWorkloadBootFailed", d, 2);
	}
	return (uint64_t)(uintptr_t)w;
}

uint64_t bfdb_sim_vtable(void) {
	return (uint64_t)(uintptr_t)&vtable;
}

size_t bfdb_sim_name(uint8_t* out, size_t cap) {
	Work* w = work();
	return copy_out(w->name, strlen(w->name), out, cap);
}

// `details` is key, NUL, value, NUL, ... (at most 32 pairs).
void bfdb_sim_trace(int32_t severity, const uint8_t* name, size_t name_len, const uint8_t* details, size_t details_len) {
	Work* w = work();
	char* n = copy_str(name, name_len);
	char* d = copy_str(details, details_len);
	FDBStringPair pairs[32];
	int count = 0;
	size_t at = 0;
	while (at < details_len && count < 32) {
		const char* key = d + at;
		at += strlen(key) + 1;
		if (at > details_len)
			break;
		const char* val = d + at;
		at += strlen(val) + 1;
		pairs[count].key = key;
		pairs[count].val = val;
		count++;
	}
	if (severity < FDBSeverity_Debug || severity > FDBSeverity_Error)
		severity = FDBSeverity_Error;
	trace_pairs(w, (FDBSeverity)severity, n, pairs, count);
	free(d);
	free(n);
}

double bfdb_sim_now(void) {
	Work* w = work();
	return w->ctx.vt->now(w->ctx.inner);
}

uint32_t bfdb_sim_rnd(void) {
	Work* w = work();
	return w->ctx.vt->rnd(w->ctx.inner);
}

int64_t bfdb_sim_shared_random_number(void) {
	Work* w = work();
	return w->ctx.vt->sharedRandomNumber(w->ctx.inner);
}

int32_t bfdb_sim_client_id(void) {
	Work* w = work();
	return w->ctx.vt->clientId(w->ctx.inner);
}

int32_t bfdb_sim_client_count(void) {
	Work* w = work();
	return w->ctx.vt->clientCount(w->ctx.inner);
}

uint64_t bfdb_sim_process_id(void) {
	Work* w = work();
	return w->ctx.vt->getProcessID(w->ctx.inner);
}

// Read (and consume) option `name` of the test file; returns its length, and keeps it for
// bfdb_sim_option_read. The simulator fails a test whose options are not all read, so read them
// in the factory.
size_t bfdb_sim_option(const uint8_t* name, size_t name_len, const uint8_t* fallback, size_t fallback_len) {
	Work* w = work();
	char* n = copy_str(name, name_len);
	char* f = copy_str(fallback, fallback_len);
	FDBString s = w->ctx.vt->getOption(w->ctx.inner, n, f);
	free(w->option);
	w->option_len = strlen(s.inner);
	w->option = copy_str((const uint8_t*)s.inner, w->option_len);
	s.vt->free(s.inner);
	free(f);
	free(n);
	return w->option_len;
}

size_t bfdb_sim_option_read(uint8_t* out, size_t cap) {
	Work* w = work();
	return copy_out(w->option, w->option_len, out, cap);
}

// The bytes a workload keeps from one stage to the next.
void bfdb_sim_set_state(const uint8_t* state, size_t len) {
	Work* w = work();
	free(w->state);
	w->state = malloc(len ? len : 1);
	memcpy(w->state, state, len);
	w->state_len = len;
}

size_t bfdb_sim_state(uint8_t* out, size_t cap) {
	Work* w = work();
	return copy_out(w->state, w->state_len, out, cap);
}

void bfdb_sim_set_check_timeout(double seconds) {
	work()->check_timeout = seconds;
}

// Set metric `name` (summed over the clients, or averaged when `avg`), for getMetrics.
void bfdb_sim_metric(const uint8_t* name, size_t name_len, double value, int32_t avg) {
	Work* w = work();
	for (int i = 0; i < w->metrics_len; i++) {
		if (strlen(w->metrics[i].name) == name_len && memcmp(w->metrics[i].name, name, name_len) == 0) {
			w->metrics[i].value = value;
			w->metrics[i].avg = avg;
			return;
		}
	}
	Metric* m = realloc(w->metrics, (size_t)(w->metrics_len + 1) * sizeof *m);
	if (m == NULL) {
		fprintf(stderr, "fdb.sim: out of memory\n");
		abort();
	}
	w->metrics = m;
	m[w->metrics_len].name = copy_str(name, name_len);
	m[w->metrics_len].value = value;
	m[w->metrics_len].avg = avg;
	w->metrics_len++;
}

// Wait `seconds` of simulated time; returns 0, or the error of the simulator's delay future.
int32_t bfdb_sim_delay(double seconds) {
	Work* w = current;
	if (w == NULL)
		return 2000; // client_invalid_operation: only a stage can wait
	uint64_t f = (uint64_t)(uintptr_t)w->ctx.vt->delay(w->ctx.inner, seconds);
	int err = 0;
	if (!bfdb_future_is_ready(f)) {
		uint64_t handoff = 0;
		int fd = -1;
		err = bfdb_future_wait_start(f, &handoff, &fd);
		if (err == 0)
			bfdb_future_wait_blocking(handoff);
		bfdb_future_wait_release(handoff);
	}
	if (err == 0)
		err = bfdb_future_error(f);
	bfdb_future_destroy(f);
	return err;
}
