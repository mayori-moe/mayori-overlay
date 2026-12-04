/*
 * Glue translation unit for embedding rpmalloc into musl libc via
 * --with-malloc=external without modifying upstream rpmalloc sources.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Configure rpmalloc for embedding directly inside musl libc */
#define ENABLE_OVERRIDE            0
#define ENABLE_DYNAMIC_LINK        0
#define ENABLE_VALIDATE_ARGS       0
#define ENABLE_ASSERTS             0
#define ENABLE_STATISTICS          0
#define ENABLE_LEAK_DETECTION      0
#define RPMALLOC_FIRST_CLASS_HEAPS 0
#define RPMALLOC_HEAP_STATISTICS   0

/*
 * Include real musl standard headers before defining internal syscall shims
 * so their include guards prevent later #include directives inside rpmalloc.c
 * from colliding with our macros and public libc declarations keep DEFAULT
 * visibility.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* musl internal headers */
#include "dynlink.h"
#include "fork_impl.h"
#include "libc.h"
#include "lock.h"
#include "pthread_impl.h"
#include "syscall.h"

/* Undefine musl internal convenience macros that may collide with rpmalloc */
#undef weak

/*
 * Raw-syscall / musl-internal shims for OS calls made by rpmalloc:
 * - No POSIX cancellation points (open/read/close/nanosleep cannot cancel a
 *   thread mid-allocation or during initialization).
 * - No errno clobbering on free()/decommit/system-file probes.
 * - Coordinates munmap/mremap with musl's __vm_wait().
 * - Avoids pulling stdio (snprintf) or sysconf/getrlimit into static binaries.
 */
static inline int rp_os_open(const char *path, int flags, ...)
{
#ifdef SYS_openat
	return (int)__syscall(SYS_openat, AT_FDCWD, path, flags, 0);
#else
	return (int)__syscall(SYS_open, path, flags, 0);
#endif
}

static inline ssize_t rp_os_read(int fd, void *buf, size_t count)
{
	return (ssize_t)__syscall(SYS_read, fd, buf, count);
}

static inline int rp_os_close(int fd)
{
	return (int)__syscall(SYS_close, fd);
}

static inline void *rp_os_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	return __mmap(addr, len, prot, flags, fd, off);
}

static inline int rp_os_munmap(void *addr, size_t len)
{
	__vm_wait();
	return (int)__syscall(SYS_munmap, addr, len);
}

static inline int rp_os_madvise(void *addr, size_t len, int advice)
{
	return (int)__syscall(SYS_madvise, addr, len, advice);
}

#if defined(__linux__) && defined(MREMAP_MAYMOVE) && defined(MREMAP_FIXED)
static inline void *rp_os_mremap(void *old_addr, size_t old_size, size_t new_size, int flags, ...)
{
	void *new_addr = 0;
	if (flags & MREMAP_FIXED) {
		va_list ap;
		va_start(ap, flags);
		new_addr = va_arg(ap, void *);
		va_end(ap);
	}
	__vm_wait();
	long ret = __syscall(SYS_mremap, old_addr, old_size, new_size, flags, new_addr);
	return ((unsigned long)ret > -4096UL) ? MAP_FAILED : (void *)ret;
}
#endif

static inline int rp_os_prctl(int op, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5)
{
	return (int)__syscall(SYS_prctl, op, a2, a3, a4, a5);
}

static inline int rp_os_sched_yield(void)
{
	(void)__syscall(SYS_sched_yield);
	return 0;
}

static inline int rp_os_nanosleep(const struct timespec *req, struct timespec *rem)
{
	(void)req;
	(void)rem;
	(void)__syscall(SYS_sched_yield);
	return 0;
}

static inline int rp_os_getrlimit(int resource, struct rlimit *rlim)
{
#ifdef SYS_prlimit64
	return (int)__syscall(SYS_prlimit64, 0, resource, 0, rlim);
#else
	(void)resource;
	(void)rlim;
	return -1;
#endif
}

static inline int rp_os_clock_gettime(clockid_t clk, struct timespec *ts)
{
	int r = __clock_gettime(clk, ts);
#ifdef CLOCK_MONOTONIC_COARSE
	if (r != 0 && clk == CLOCK_MONOTONIC_COARSE)
		r = __clock_gettime(CLOCK_MONOTONIC, ts);
#endif
	return r;
}

static inline long rp_os_sysconf(int name)
{
	if (name == _SC_PAGESIZE)
		return (long)PAGE_SIZE;
	return -1;
}

/* Minimal snprintf for THP sysfs path formatting without pulling in stdio */
static inline int rp_os_snprintf(char *buf, size_t cap, const char *fmt, ...)
{
	if (!cap)
		return 0;
	va_list ap;
	va_start(ap, fmt);
	size_t pos = 0;
	for (const char *p = fmt; *p && (pos + 1) < cap; ++p) {
		if (*p == '%' && p[1] == 'u') {
			++p;
			unsigned int v = va_arg(ap, unsigned int);
			char tmp[16];
			size_t n = 0;
			do {
				tmp[n++] = (char)('0' + (v % 10));
				v /= 10;
			} while (v && n < sizeof(tmp));
			while (n && (pos + 1) < cap)
				buf[pos++] = tmp[--n];
		} else if (*p == '%' && p[1] == 's') {
			++p;
			const char *s = va_arg(ap, const char *);
			if (!s)
				s = "";
			while (*s && (pos + 1) < cap)
				buf[pos++] = *s++;
		} else {
			buf[pos++] = *p;
		}
	}
	va_end(ap);
	buf[pos] = 0;
	return (int)pos;
}

#define open          rp_os_open
#define read          rp_os_read
#define close         rp_os_close
#define mmap          rp_os_mmap
#define munmap        rp_os_munmap
#define madvise       rp_os_madvise
#if defined(__linux__) && defined(MREMAP_MAYMOVE) && defined(MREMAP_FIXED)
#define mremap        rp_os_mremap
#endif
#define prctl         rp_os_prctl
#define sched_yield   rp_os_sched_yield
#define nanosleep     rp_os_nanosleep
#define getrlimit     rp_os_getrlimit
#define clock_gettime rp_os_clock_gettime
#define sysconf       rp_os_sysconf
#define snprintf      rp_os_snprintf
#undef syscall
#define syscall(nr, ...) __syscall((nr), __VA_ARGS__)

/*
 * Stable per-thread identifier for rpmalloc:
 * On x86_64/aarch64/loongarch64, upstream get_thread_id() uses
 * __builtin_thread_pointer(), which changes for the main thread when ldso
 * replaces builtin_tls with initial_tls. Use __pthread_self()->tsd instead:
 * it is __pthread_tsd_main across initial_tls replacement and fork(), and a
 * unique per-thread pointer for every worker thread.
 */
static inline void *rp_thread_id_ptr(void)
{
#if defined(__x86_64__) && defined(__SEG_FS) && !defined(TLS_ABOVE_TP)
	return *(void *const __seg_fs *)offsetof(struct pthread, tsd);
#else
	return (void *)__pthread_self()->tsd;
#endif
}

#define __builtin_thread_pointer() rp_thread_id_ptr()

/*
 * Intercept pthread key lifecycle:
 * - Wrap rpmalloc_thread_destructor() with rp_thread_dtor() so worker threads
 *   recycle their thread_context_t slot on exit without leaking.
 * - Inline pthread_setspecific() directly into self->tsd[] to avoid PLT/GOT
 *   overhead on thread attach/finalize.
 * - Make pthread_key_delete() a no-op: libc.so is never unloaded before
 *   _Exit(), so rpmalloc_module_detach() must not acquire __tl_lock() during
 *   process exit.
 */
static void rp_thread_dtor(void *value);

static inline int rp_setspecific(pthread_key_t k, const void *x)
{
	struct pthread *self = __pthread_self();
	if (__builtin_expect(!self->tsd, 0))
		self->tsd = __pthread_tsd_main;
	if (self->tsd[k] != x) {
		self->tsd[k] = (void *)x;
		self->tsd_used = 1;
	}
	return 0;
}

#define pthread_key_create(k, d) __pthread_key_create((k), rp_thread_dtor)
#define pthread_key_delete(k)    ((void)(k), 0)
#define pthread_setspecific      rp_setspecific

/*
 * Redirect upstream's single `_Thread_local thread_context_t global_thread`
 * declaration to a per-thread pointer stored in musl's struct pthread
 * (`malloc_tls[0]`), so libc.so emits zero PT_TLS (.tbss/.tdata) sections:
 *   `static _Thread_local thread_context_t global_thread TLS_MODEL = {...};`
 * expands to a forward declaration `static thread_context_t (*rp_thread_ctx());`
 * plus an unused static initializer, while every expression referencing
 * `global_thread` dereferences `(*rp_thread_ctx())`.
 */
#define _Thread_local
#define global_thread (*rp_thread_ctx())
#define TLS_MODEL ; static thread_context_t rp_unused_init_ __attribute__((unused))

/*
 * Include upstream rpmalloc single-file implementation WITHOUT visibility
 * push(hidden), so any libc externs retain DEFAULT visibility. Internal
 * definitions are localized afterwards via objcopy --keep-global-symbol=...
 * (with -fno-semantic-interposition avoiding PLT/GOT for intra-TU calls).
 */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#endif

#include "rpmalloc.c"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* Restore macros for glue code below */
#undef _Thread_local
#undef global_thread
#undef TLS_MODEL
#undef __builtin_thread_pointer
#undef pthread_key_create
#undef pthread_key_delete
#undef pthread_setspecific
#undef open
#undef read
#undef close
#undef mmap
#undef munmap
#undef madvise
#ifdef mremap
#undef mremap
#endif
#undef prctl
#undef sched_yield
#undef nanosleep
#undef getrlimit
#undef clock_gettime
#undef sysconf
#undef snprintf
#undef syscall

/* --------------------------------------------------------------------------
 * Per-thread thread_context_t storage backed by struct pthread::malloc_tls[0]
 * -------------------------------------------------------------------------- */

typedef struct rp_ctx_node {
	union {
		thread_context_t ctx;
		struct rp_ctx_node *next;
	} u;
} rp_ctx_node_t;

static volatile int rp_ctx_lock[2];
static rp_ctx_node_t *rp_ctx_freelist;
static rp_ctx_node_t rp_ctx_static_pool[16];
static size_t rp_ctx_static_used;
static thread_context_t rp_main_ctx = {&global_heap_fallback, 0, 0, 0, 0, 0, 0};

static __attribute__((__noinline__, __cold__))
thread_context_t *rp_ctx_alloc(void)
{
	rp_ctx_node_t *node = 0;

	LOCK(rp_ctx_lock);
	if (rp_ctx_freelist) {
		node = rp_ctx_freelist;
		rp_ctx_freelist = node->u.next;
	} else if (rp_ctx_static_used < (sizeof(rp_ctx_static_pool) / sizeof(rp_ctx_static_pool[0]))) {
		node = &rp_ctx_static_pool[rp_ctx_static_used++];
	}
	UNLOCK(rp_ctx_lock);

	if (!node) {
		size_t page_sz = os_page_size ? os_page_size : 4096;
		void *mem = __mmap(0, page_sz, PROT_READ | PROT_WRITE,
		                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (mem == MAP_FAILED)
			abort();
		rp_ctx_node_t *nodes = (rp_ctx_node_t *)mem;
		size_t count = page_sz / sizeof(rp_ctx_node_t);
		node = &nodes[0];
		if (count > 1) {
			for (size_t i = 1; i + 1 < count; ++i)
				nodes[i].u.next = &nodes[i + 1];
			LOCK(rp_ctx_lock);
			nodes[count - 1].u.next = rp_ctx_freelist;
			rp_ctx_freelist = &nodes[1];
			UNLOCK(rp_ctx_lock);
		}
	}

	node->u.ctx = (thread_context_t){&global_heap_fallback, 0, 0, 0, 0, 0, 0};
	return &node->u.ctx;
}

static void rp_ctx_free(thread_context_t *ctx)
{
	rp_ctx_node_t *node = (rp_ctx_node_t *)ctx;
	LOCK(rp_ctx_lock);
	node->u.next = rp_ctx_freelist;
	rp_ctx_freelist = node;
	UNLOCK(rp_ctx_lock);
}

static __attribute__((__noinline__, __cold__))
thread_context_t *rp_thread_ctx_init(void)
{
	struct pthread *self = __pthread_self();
	if (__builtin_expect(!self->tsd, 0))
		self->tsd = __pthread_tsd_main;

	thread_context_t *ctx;
	if (self->tsd == __pthread_tsd_main) {
		ctx = &rp_main_ctx;
	} else {
		ctx = rp_ctx_alloc();
		/*
		 * Arm the thread exit destructor immediately so even a thread
		 * that only performs a single cross-thread free() recycles its
		 * thread_context_t upon exit.
		 */
		if (pthread_key_created)
			rp_setspecific(pthread_key, &global_heap_fallback);
	}
	self->malloc_tls[0] = ctx;
	return ctx;
}

static inline thread_context_t *rp_thread_ctx(void)
{
#if defined(__x86_64__) && defined(__SEG_FS) && !defined(TLS_ABOVE_TP)
	thread_context_t *ctx = *(thread_context_t *const __seg_fs *)offsetof(struct pthread, malloc_tls[0]);
#else
	thread_context_t *ctx = (thread_context_t *)__pthread_self()->malloc_tls[0];
#endif
	if (__builtin_expect(ctx != 0, 1))
		return ctx;
	return rp_thread_ctx_init();
}

static void rp_thread_dtor(void *value)
{
	rpmalloc_thread_destructor(value);

	if (get_thread_id() == global_main_thread_id)
		return;

	struct pthread *self = __pthread_self();
	thread_context_t *ctx = (thread_context_t *)self->malloc_tls[0];
	if (!ctx || ctx == &rp_main_ctx)
		return;

	/*
	 * On the first pass for a thread that owned a real heap,
	 * rpmalloc_thread_finalize() calls set_thread_heap(global_heap_default)
	 * which re-arms self->tsd[pthread_key]. Wait until the final pass
	 * leaves self->tsd[pthread_key] == 0 before recycling ctx.
	 */
	if (pthread_key_created && self->tsd[pthread_key] != 0)
		return;
	if (ctx->heap == global_heap_default && !ctx->idle_heap && ctx->chain_count == 0) {
		self->malloc_tls[0] = 0;
		rp_ctx_free(ctx);
	}
}

/*
 * Early process attach hook:
 * - Initializes rpmalloc and registers the thread exit destructor key before
 *   main() (and before any worker threads are spawned).
 * - Refreshes global_main_thread_id and main heap ownership in case early
 *   ldso allocations occurred prior to initial_tls replacement on arches that
 *   use inline-asm thread pointers (i386/arm).
 */
static void __attribute__((constructor(101), used)) rp_process_attach(void)
{
	rpmalloc_initialize(0);
	__pthread_self()->tsd_used = 1;
	global_main_thread_id = get_thread_id();
	if (rp_main_ctx.heap && rp_main_ctx.heap->id != 0)
		rp_main_ctx.heap->owner_thread = global_main_thread_id;
}

/* --------------------------------------------------------------------------
 * Size-validated entrypoints (enforce PTRDIFF_MAX so huge requests fail with
 * NULL + ENOMEM rather than wrapping size + HUGE_HEADER_SIZE, and guarantee
 * errno = ENOMEM on any OOM failure)
 * -------------------------------------------------------------------------- */

static __attribute__((__noinline__, __cold__))
void *rp_oom(void)
{
	errno = ENOMEM;
	return 0;
}

static ENTRY_ALIGNED void *rp_malloc(size_t size)
{
	if (__builtin_expect(size > PTRDIFF_MAX, 0))
		return rp_oom();
	void *p = rpmalloc(size);
	if (__builtin_expect(!p, 0))
		return rp_oom();
	return p;
}

static ENTRY_ALIGNED void *rp_libc_calloc(size_t m, size_t n)
{
	size_t total;
	if (__builtin_expect(__builtin_mul_overflow(m, n, &total) || total > PTRDIFF_MAX, 0))
		return rp_oom();
	void *p = rpzalloc(total);
	if (__builtin_expect(!p, 0))
		return rp_oom();
	return p;
}

static ENTRY_ALIGNED void *rp_realloc(void *ptr, size_t size)
{
	if (__builtin_expect(size > PTRDIFF_MAX, 0))
		return rp_oom();
	void *p = rprealloc(ptr, size);
	if (__builtin_expect(!p, 0))
		return rp_oom();
	return p;
}

/* --------------------------------------------------------------------------
 * musl internal hidden allocator entrypoints
 * -------------------------------------------------------------------------- */

#define rp_alias_hidden(target, name) \
	extern __typeof(target) name __attribute__((__alias__(#target), __visibility__("hidden")))

#define rp_export_weak(target, name) \
	extern __typeof(target) name __attribute__((__weak__, __alias__(#target), __visibility__("default")))

rp_alias_hidden(rp_malloc,      __libc_malloc_impl);
rp_alias_hidden(rp_malloc,      __libc_malloc);
rp_alias_hidden(rp_libc_calloc, __libc_calloc);
rp_alias_hidden(rp_realloc,     __libc_realloc);
rp_alias_hidden(rpfree,         __libc_free);

hidden void __malloc_donate(char *start, char *end)
{
	(void)start;
	(void)end;
}

hidden void __malloc_atfork(int who)
{
	if (who < 0) {
		while (atomic_load_explicit(&global_rpmalloc_init_state, memory_order_acquire) == RPMALLOC_INIT_RUNNING)
			thread_yield();
		/*
		 * Acquire locks in strict nesting order:
		 *   1. global_heap_lock (wait until !global_heap_creating)
		 *   2. global_page_orphan_lock (nested under heap_lock in page_orphan_full)
		 *   3. global_huge_cache.lock (leaf in upstream rpmalloc)
		 *   4. rp_ctx_lock (strict leaf in glue)
		 */
		heap_lock_acquire();
		{
			uint32_t spin = 0;
			while (global_heap_creating) {
				heap_lock_release();
				wait_spin(&spin);
				heap_lock_acquire();
			}
		}
		page_orphan_lock_acquire();
#if HUGE_CACHE_SLOT_COUNT
		huge_cache_lock_acquire();
#endif
		LOCK(rp_ctx_lock);
	} else if (who == 0) {
		UNLOCK(rp_ctx_lock);
#if HUGE_CACHE_SLOT_COUNT
		huge_cache_lock_release();
#endif
		page_orphan_lock_release();
		heap_lock_release();
	} else {
		rp_ctx_lock[0] = 0;
		rp_ctx_lock[1] = 0;
#if HUGE_CACHE_SLOT_COUNT
		huge_cache_lock_release();
#endif
		page_orphan_lock_release();
		heap_lock_release();
		if (atomic_load_explicit(&global_rpmalloc_init_state, memory_order_relaxed) == RPMALLOC_INIT_DONE)
			global_main_thread_id = get_thread_id();
	}
}

/* --------------------------------------------------------------------------
 * Public interposable allocator entrypoints (weak + default visibility so
 * both dynamic interposition and static allocator replacement work cleanly)
 * -------------------------------------------------------------------------- */

static __attribute__((__noinline__, __cold__))
void *rp_calloc_replaced(size_t m, size_t n, void *(*fn)(size_t))
{
	size_t total;
	if (__builtin_mul_overflow(m, n, &total) || total > PTRDIFF_MAX) {
		errno = ENOMEM;
		return 0;
	}
	void *p = fn(total);
	if (!p) return 0;
	return memset(p, 0, total);
}

static ENTRY_ALIGNED void *rp_calloc(size_t m, size_t n)
{
	void *(*cur_malloc)(size_t) = malloc;
	__asm__("" : "+r"(cur_malloc));
	if (__builtin_expect(__malloc_replaced, 0) ||
	    __builtin_expect(cur_malloc != __libc_malloc_impl, 0))
		return rp_calloc_replaced(m, n, cur_malloc);
	return rp_libc_calloc(m, n);
}

static ENTRY_ALIGNED void *rp_aligned_alloc(size_t align, size_t len)
{
	void *(*cur_malloc)(size_t) = malloc;
	__asm__("" : "+r"(cur_malloc));
	if (__builtin_expect(!__aligned_alloc_replaced &&
	    (__malloc_replaced || cur_malloc != __libc_malloc_impl), 0))
		return rp_oom();
	if (__builtin_expect(!align || (align & (align - 1)) || align >= RPMALLOC_MAX_ALIGNMENT, 0)) {
		errno = EINVAL;
		return 0;
	}
	if (__builtin_expect(len > PTRDIFF_MAX || len + align < len, 0))
		return rp_oom();
	void *p = rpaligned_alloc(align, len);
	if (__builtin_expect(!p, 0))
		return rp_oom();
	return p;
}

rp_export_weak(rp_malloc,            malloc);
rp_export_weak(rp_calloc,            calloc);
rp_export_weak(rp_realloc,           realloc);
rp_export_weak(rpfree,               free);
rp_export_weak(rp_aligned_alloc,     aligned_alloc);
rp_export_weak(rpmalloc_usable_size, malloc_usable_size);
