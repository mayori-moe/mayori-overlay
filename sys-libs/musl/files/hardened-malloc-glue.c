/*
 * Glue translation unit for embedding GrapheneOS hardened_malloc into musl
 * libc via --with-malloc=external without modifying upstream hardened_malloc
 * sources.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Prefix all upstream hardened_malloc entrypoints (h_malloc, h_free, ...) */
#define H_MALLOC_PREFIX 1

/*
 * Default hardened_malloc configuration (matching upstream config/default.mk),
 * with two musl-embedding adjustments:
 * - N_ARENA=1: disables _Thread_local thread_arena so libc.so emits no PT_TLS
 *   segment (same setting GrapheneOS uses when embedding into Bionic libc).
 * - CONFIG_SELF_INIT=0: replaced below by hm_process_attach() so we avoid
 *   registering a prepare-lock pthread_atfork() handler that would AB-BA
 *   deadlock with musl's fork() lock order.
 */
#ifndef CONFIG_SEAL_METADATA
#define CONFIG_SEAL_METADATA 0
#endif
#ifndef ZERO_ON_FREE
#define ZERO_ON_FREE 1
#endif
#ifndef WRITE_AFTER_FREE_CHECK
#define WRITE_AFTER_FREE_CHECK 1
#endif
#ifndef SLOT_RANDOMIZE
#define SLOT_RANDOMIZE 1
#endif
#ifndef SLAB_CANARY
#define SLAB_CANARY 1
#endif
#ifndef SLAB_QUARANTINE_RANDOM_LENGTH
#define SLAB_QUARANTINE_RANDOM_LENGTH 1
#endif
#ifndef SLAB_QUARANTINE_QUEUE_LENGTH
#define SLAB_QUARANTINE_QUEUE_LENGTH 1
#endif
#ifndef CONFIG_EXTENDED_SIZE_CLASSES
#define CONFIG_EXTENDED_SIZE_CLASSES 1
#endif
#ifndef CONFIG_LARGE_SIZE_CLASSES
#define CONFIG_LARGE_SIZE_CLASSES 1
#endif
#ifndef GUARD_SLABS_INTERVAL
#define GUARD_SLABS_INTERVAL 1
#endif
#ifndef GUARD_SIZE_DIVISOR
#define GUARD_SIZE_DIVISOR 2
#endif
#ifndef REGION_QUARANTINE_RANDOM_LENGTH
#define REGION_QUARANTINE_RANDOM_LENGTH 256
#endif
#ifndef REGION_QUARANTINE_QUEUE_LENGTH
#define REGION_QUARANTINE_QUEUE_LENGTH 1024
#endif
#ifndef REGION_QUARANTINE_SKIP_THRESHOLD
#define REGION_QUARANTINE_SKIP_THRESHOLD 33554432
#endif
#ifndef FREE_SLABS_QUARANTINE_RANDOM_LENGTH
#define FREE_SLABS_QUARANTINE_RANDOM_LENGTH 32
#endif
#ifndef CONFIG_CLASS_REGION_SIZE
#define CONFIG_CLASS_REGION_SIZE 34359738368
#endif
#ifndef N_ARENA
#define N_ARENA 1
#endif
#ifndef CONFIG_STATS
#define CONFIG_STATS 0
#endif
#define CONFIG_SELF_INIT 0
#ifndef CONFIG_LABEL_MEMORY
#define CONFIG_LABEL_MEMORY 0
#endif

#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* musl internal headers */
#include "dynlink.h"
#include "fork_impl.h"
#include "libc.h"
#include "pthread_impl.h"

/*
 * Undefine musl internal convenience macros before including hardened_malloc:
 * - PAGE_SIZE may expand to libc.page_size on arches with dynamic page size,
 *   whereas hardened_malloc requires a compile-time constant for alignas().
 *   pages.h defines PAGE_SIZE=(1<<12) and init_slow_path() checks sysconf().
 * - weak / syscall are musl internal macros.
 */
#undef PAGE_SIZE
#undef weak
#undef syscall

/*
 * Bind internal mutex lock/unlock to musl's hidden entrypoints to avoid
 * PLT/interposition overhead on hot allocator paths.
 */
#define pthread_mutex_lock   __pthread_mutex_lock
#define pthread_mutex_unlock __pthread_mutex_unlock

/*
 * Suppress upstream init_slow_path()'s pthread_atfork(full_lock, full_unlock,
 * post_fork_child): in musl src/process/fork.c, __fork_handler(-1) runs BEFORE
 * ldso/stdio/atexit locks, whereas __malloc_atfork(-1) runs AFTER them.
 * Taking allocator locks inside __fork_handler(-1) would AB-BA deadlock with
 * concurrent dlopen()/fopen()/atexit() + fork(). Instead, __malloc_atfork()
 * invokes full_lock/full_unlock/post_fork_child at the innermost lock order,
 * and hm_process_attach() registers a child-only pthread_atfork() callback so
 * single-threaded fork() also reseeds all ChaCha RNG states.
 */
#define pthread_atfork(prep, par, chld) \
	((void)(prep), (void)(par), (void)(chld), 0)

/*
 * Include upstream hardened_malloc sources as a unity build WITHOUT
 * visibility push(hidden), so libc externs (mmap, munmap, mprotect, mremap,
 * madvise, getrandom, sysconf, write, abort, fputs, ...) retain DEFAULT
 * visibility. Internal definitions are localized afterwards via objcopy
 * --keep-global-symbol=... (with -fno-semantic-interposition avoiding PLT/GOT
 * for intra-TU calls).
 */
#include "chacha.c"
#include "util.c"
#include "memory.c"
#include "pages.c"
#include "random.c"
#include "h_malloc.c"

/* Restore macros for glue code below */
#undef pthread_atfork
#undef pthread_mutex_lock
#undef pthread_mutex_unlock

/* Track whether __malloc_atfork(1) already reseeded the child during fork() */
static int hm_fork_child_done;

static void hm_st_post_fork_child(void)
{
	if (hm_fork_child_done) {
		hm_fork_child_done = 0;
		return;
	}
	if (is_init()) {
		post_fork_child();
	}
}

/*
 * Early process attach hook (replaces upstream trigger_early_init):
 * - Initializes allocator state and mprotect(PROT_READ)'s `ro` before main().
 * - Registers child-only post-fork RNG reseed for single-threaded fork()
 *   (prepare=NULL, parent=NULL -> zero locking in __fork_handler(-1)).
 */
static void __attribute__((constructor(101), used)) hm_process_attach(void)
{
	init();
	if (unlikely(pthread_atfork(NULL, NULL, hm_st_post_fork_child))) {
		fatal_error("pthread_atfork failed");
	}
}

/* --------------------------------------------------------------------------
 * musl internal hidden allocator entrypoints
 * -------------------------------------------------------------------------- */

#define hm_alias_hidden(target, name) \
	extern __typeof(target) name __attribute__((__alias__(#target), __visibility__("hidden")))

#define hm_export_weak(target, name) \
	extern __typeof(target) name __attribute__((__weak__, __alias__(#target), __visibility__("default")))

hm_alias_hidden(h_malloc,  __libc_malloc_impl);
hm_alias_hidden(h_malloc,  __libc_malloc);
hm_alias_hidden(h_calloc,  __libc_calloc);
hm_alias_hidden(h_realloc, __libc_realloc);
hm_alias_hidden(h_free,    __libc_free);

hidden void __malloc_donate(char *start, char *end)
{
	(void)start;
	(void)end;
}

hidden void __malloc_atfork(int who)
{
	if (!is_init())
		return;
	if (who < 0) {
		full_lock();
	} else if (who == 0) {
		full_unlock();
	} else {
		post_fork_child();
		hm_fork_child_done = 1;
	}
}

/* --------------------------------------------------------------------------
 * Public interposable allocator entrypoints (weak + default visibility so
 * both dynamic interposition and static allocator replacement work cleanly)
 * -------------------------------------------------------------------------- */

static __attribute__((__noinline__, __cold__))
void *hm_calloc_replaced(size_t m, size_t n, void *(*fn)(size_t))
{
	if (n && m > (size_t)-1 / n) {
		errno = ENOMEM;
		return 0;
	}
	n *= m;
	void *p = fn(n);
	if (!p) return 0;
	return memset(p, 0, n);
}

static void *hm_calloc(size_t m, size_t n)
{
	void *(*cur_malloc)(size_t) = malloc;
	__asm__("" : "+r"(cur_malloc));
	if (__builtin_expect(__malloc_replaced, 0) ||
	    __builtin_expect(cur_malloc != __libc_malloc_impl, 0))
		return hm_calloc_replaced(m, n, cur_malloc);
	return h_calloc(m, n);
}

static __attribute__((__noinline__, __cold__))
void *hm_aligned_alloc_replaced(void)
{
	errno = ENOMEM;
	return 0;
}

static void *hm_aligned_alloc(size_t align_req, size_t len)
{
	void *(*cur_malloc)(size_t) = malloc;
	__asm__("" : "+r"(cur_malloc));
	if (__builtin_expect(!__aligned_alloc_replaced &&
	    (__malloc_replaced || cur_malloc != __libc_malloc_impl), 0))
		return hm_aligned_alloc_replaced();
	return h_aligned_alloc(align_req, len);
}

hm_export_weak(h_malloc,             malloc);
hm_export_weak(hm_calloc,            calloc);
hm_export_weak(h_realloc,            realloc);
hm_export_weak(h_free,               free);
hm_export_weak(hm_aligned_alloc,     aligned_alloc);
hm_export_weak(h_malloc_usable_size, malloc_usable_size);
