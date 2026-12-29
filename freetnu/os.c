/*
 * What NVIDIA's resource manager asks of an operating system in general
 * (os-interface.h): memory, time, locks, threads, PCI configuration space,
 * programs' memory. nv.c has what it asks about GPUs.
 * SPDX-License-Identifier: MIT
 */
#include "kern.h"
#include "os-interface.h"
#include "nv.h"
#include "nv-dev-printf.h"

/* ------------------------------------------------------------ memory */

NV_STATUS os_alloc_mem(void **p, NvU64 size)
{
	if (p == NULL)
		return NV_ERR_INVALID_ARGUMENT;
	*p = nvk_alloc(size);
	return *p != NULL ? NV_OK : NV_ERR_NO_MEMORY;
}

void os_free_mem(void *p) { nvk_free(p); }

void *os_mem_copy(void *d, const void *s, NvU32 n) { return memcpy(d, s, n); }
void *os_mem_set(void *d, NvU8 v, NvU32 n) { return memset(d, v, n); }
NvS32 os_mem_cmp(const NvU8 *a, const NvU8 *b, NvU32 n) { return memcmp(a, b, n); }
NV_STATUS os_memcpy_from_user(void *d, const void *s, NvU32 n)
{ return freetnu_copyin((uint64_t)s, d, n) == 0 ? NV_OK : NV_ERR_INVALID_ADDRESS; }
NV_STATUS os_memcpy_to_user(void *d, const void *s, NvU32 n)
{ return freetnu_copyout(s, (uint64_t)d, n) == 0 ? NV_OK : NV_ERR_INVALID_ADDRESS; }

/* registers and video memory: address space of its own, so that each piece
 * has the caching it was asked for and can go away again */
void *
os_map_kernel_space(NvU64 pa, NvU64 size, NvU32 mode)
{
	uint64_t first = pa & ~0xfffull, pages = ((pa & 0xfff) + size + 0xfff) >> 12, va;
	int cache = mode == NV_MEMORY_CACHED ? CACHE_WB : mode == NV_MEMORY_WRITECOMBINED ? CACHE_WC : CACHE_UC;

	if (size == 0 || pa == 0)
		return NULL;
	va = freetnu_kva_alloc(pages);
	if (va == 0)
		return NULL;
	if (!freetnu_kva_map_range(va, first, pages, 1, cache)) {
		freetnu_kva_free(va, pages);
		return NULL;
	}
	return (void *)(va + (pa & 0xfff));
}

void
os_unmap_kernel_space(void *p, NvU64 size)
{
	uint64_t va = (uint64_t)p;

	if (p != NULL)
		freetnu_kva_free(va & ~0xfffull, ((va & 0xfff) + size + 0xfff) >> 12);
}

void *os_map_device_paddr_range_protected(NvU64 pa, NvU64 size) { return NULL; }
NvBool os_is_tdisp_tdi_run_state(void *nv) { return NV_FALSE; }

NV_STATUS os_flush_cpu_cache_all(void) { freetnu_nv_flush_caches(); return NV_OK; }
NV_STATUS os_flush_user_cache(void) { freetnu_nv_flush_caches(); return NV_OK; }
void os_flush_cpu_write_combine_buffer(void) { __asm__ volatile("sfence" ::: "memory"); }

NvU64 os_page_size = 4096, os_max_page_size = 4096, os_page_mask = ~0xfffull;
NvU8 os_page_shift = 12;
NvBool os_cc_enabled, os_cc_sev_snp_enabled, os_cc_sme_enabled, os_cc_snp_vtom_enabled, os_cc_tdx_enabled;
NvBool os_tdisp_enabled, os_dma_buf_enabled, os_imex_channel_is_supported;

/* the memory of the machine is one node */
NV_STATUS os_alloc_pages_node(NvS32 node, NvU32 size, NvU32 flags, NvU64 *pa) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_get_page(NvU64 pa) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_put_page(NvU64 pa) { return NV_ERR_NOT_SUPPORTED; }
NvU32 os_get_page_refcount(NvU64 pa) { return 0; }
NvU32 os_count_tail_pages(NvU64 pa) { return 1; }
void os_free_pages_phys(NvU64 pa, NvU32 size) { }
NV_STATUS os_offline_page_at_address(NvU64 pa) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_numa_memblock_size(NvU64 *size) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_numa_add_gpu_memory(void *h, NvU64 off, NvU64 size, NvU32 *node) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_numa_remove_gpu_memory(void *h, NvU64 off, NvU64 size, NvU32 node) { return NV_ERR_NOT_SUPPORTED; }

NV_STATUS
os_get_numa_node_memory_usage(NvS32 node, NvU64 *avail, NvU64 *total)
{
	uint64_t t, a;

	freetnu_nv_memory(&t, &a);
	*total = t;
	*avail = a;
	return NV_OK;
}
NvU64 os_get_reclaimable_memory_usage(void) { return 0; }

/* ------------------------------------------------------------ programs' memory */

/*
 * Pages of a program that the GPU will use. page_array: the physical
 * addresses. A page is pinned, so it stays in memory while the program may
 * unmap it.
 */
NV_STATUS
os_lock_user_pages(void *address, NvU64 count, void **pages, NvU32 flags)
{
	int write = DRF_VAL(_LOCK_USER_PAGES, _FLAGS, _WRITE, flags);
	uint64_t *list, i;

	if (count > (1ull << 28) || (list = nvk_alloc(count * sizeof(*list))) == NULL)
		return NV_ERR_NO_MEMORY;
	for (i = 0; i < count; i++) {
		if (!freetnu_nv_user_page((uint64_t)address + (i << 12), write, &list[i])) {
			while (i-- > 0)
				freetnu_nv_user_unpin(list[i]);
			nvk_free(list);
			return NV_ERR_INVALID_ADDRESS;
		}
	}
	*pages = list;
	return NV_OK;
}

NV_STATUS
os_unlock_user_pages(NvU64 count, void *pages, NvU32 flags)
{
	uint64_t *list = pages, i;

	for (i = 0; i < count; i++)
		freetnu_nv_user_unpin(list[i]);
	nvk_free(list);
	return NV_OK;
}

/* the same for a mapping of device memory: nothing to pin */
NV_STATUS
os_lookup_user_io_memory(void *address, NvU64 count, NvU64 **ptes)
{
	NvU64 *list, i;

	if (count > (1ull << 28) || (list = nvk_alloc(count * sizeof(*list))) == NULL)
		return NV_ERR_NO_MEMORY;
	for (i = 0; i < count; i++) {
		list[i] = freetnu_nv_user_device_page((uint64_t)address + (i << 12));
		if (list[i] == 0) {
			nvk_free(list);
			return NV_ERR_INVALID_ADDRESS;
		}
	}
	*ptes = list;
	return NV_OK;
}

NV_STATUS os_match_mmap_offset(void *priv, NvU64 off, NvU64 *addr) { return NV_ERR_NOT_SUPPORTED; }
NvU64 os_get_max_user_va(void) { return 0x7ffffffff000ull; }

/* ------------------------------------------------------------ strings and messages */

char *os_string_copy(char *d, const char *s) { char *r = d; while ((*d++ = *s++) != 0) ; return r; }
NvU32 os_string_length(const char *s) { return strlen(s); }
NvS32 os_string_compare(const char *a, const char *b) { return strcmp(a, b); }

NvU32
os_strtoul(const char *s, char **end, NvU32 base)
{
	NvU32 v = 0, d;

	if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x') {
		s += 2;
		base = 16;
	} else if (base == 0)
		base = s[0] == '0' ? 8 : 10;
	for (;; s++) {
		if (*s >= '0' && *s <= '9')
			d = *s - '0';
		else if ((*s | 32) >= 'a' && (*s | 32) <= 'z')
			d = (*s | 32) - 'a' + 10;
		else
			break;
		if (d >= base)
			break;
		v = v * base + d;
	}
	if (end != NULL)
		*end = (char *)s;
	return v;
}

NvS32 os_vsnprintf(char *b, NvU32 n, const char *f, va_list ap) { return vsnprintf(b, n, f, ap); }
NvS32 os_snprintf(char *b, NvU32 n, const char *f, ...)
{ va_list ap; int r; va_start(ap, f); r = vsnprintf(b, n, f, ap); va_end(ap); return r; }

static NvU32 level = NV_DBG_ERRORS;
static char text[1024];

void
out_string(const char *s)
{
	size_t n = strlen(s);

	freetnu_log(s, n);
}

/* the errors of the last start of a GPU, the first ones: they are the cause */
static char errors[3000];
static size_t nerrors;
void nvk_errors_start(void) { nerrors = 0; errors[0] = 0; }
const char *nvk_errors(void) { return nerrors != 0 ? errors : "the driver gave no reason"; }
static void
keep(const char *s)
{
	size_t n = strlen(s);

	if (nerrors + n >= sizeof(errors) - 1)
		return;
	memcpy(errors + nerrors, s, n + 1);
	nerrors += n;
}

/* a reason of FreeTNU's side: into the log and to the others */
void
nvk_error(const char *f, ...)
{
	static char why[300];
	va_list ap;

	va_start(ap, f);
	vsnprintf(why, sizeof(why), f, ap);
	va_end(ap);
	keep(why);
	nvk_log("nvidia: %s", why);
}

int
nv_vprintf(NvU32 l, const char *f, va_list ap)
{
	int n;

	if (l < level)
		return 0;
	n = vsnprintf(text, sizeof(text), f, ap);
	out_string(text);
	if (l >= NV_DBG_ERRORS)
		keep(text);
	return n;
}
int nv_printf(NvU32 l, const char *f, ...)
{ va_list ap; int r; va_start(ap, f); r = nv_vprintf(l, f, ap); va_end(ap); return r; }

int nv_dev_vprintf(struct nv_state_t *nv, NV_LOG_LEVEL l, const char *f, va_list ap)
{ return nv_vprintf(l >= NV_LOG_LEVEL_ERROR ? NV_DBG_ERRORS : l == NV_LOG_LEVEL_WARNING ? NV_DBG_WARNINGS : NV_DBG_INFO, f, ap); }
int nv_dev_printf(struct nv_state_t *nv, NV_LOG_LEVEL l, const char *f, ...)
{ va_list ap; int r; va_start(ap, f); r = nv_dev_vprintf(nv, l, f, ap); va_end(ap); return r; }


void os_log_error(const char *f, va_list ap) { nv_vprintf(NV_DBG_ERRORS, f, ap); }
/* nvdebug on the kernel command line: everything the driver has to say */
void os_dbg_init(void) { if (freetnu_option("nvdebug")) level = NV_DBG_INFO; }
void os_dbg_set_level(NvU32 l) { if (!freetnu_option("nvdebug") && l != ~0u) level = l; }	/* ~0: as it is */
void os_dbg_breakpoint(void) { }
void os_dump_stack(void) { }
void os_bug_check(NvU32 code, const char *msg) { freetnu_panic(msg); }
void os_add_record_for_crashLog(void *p, NvU32 size) { }
void os_delete_record_for_crashLog(void *p) { }
void os_disable_console_access(void) { }
void os_enable_console_access(void) { }

/* ------------------------------------------------------------ time */

/*
 * The resource manager waits for the GPU by asking for the time again and
 * again, for seconds when the GPU does not answer. Linux interrupts it there
 * now and then; here the whole system would stand still. So who asks without
 * a pause for a millisecond sleeps for one, unless it holds a spin lock.
 */
static int spin_locks;			/* held (by the only task that runs) */

static void
waits(void)
{
	static NvU64 who, since, last;
	static int times;
	NvU64 now = freetnu_uptime_us(), me;
	char chan;

	if (spin_locks != 0 || !freetnu_can_sleep())
		return;
	me = freetnu_curpid();
	if (who != me || now - last > 500) {
		who = me;
		since = now;
		times = 0;
	}
	last = now;
	if (++times < 8 || now - since < 1000)
		return;
	freetnu_ksleep(&chan, 1, 0);
	who = 0;
}

NV_STATUS
os_get_system_time(NvU32 *sec, NvU32 *usec)
{
	uint64_t t = freetnu_time_us();

	waits();
	*sec = t / 1000000;
	*usec = t % 1000000;
	return NV_OK;
}
NvU64 os_get_monotonic_time_ns(void) { waits(); return freetnu_uptime_us() * 1000; }
NvU64 os_get_monotonic_time_ns_hr(void) { waits(); return freetnu_uptime_us() * 1000; }
NvU64 os_get_monotonic_tick_resolution_ns(void) { return 1000; }

NV_STATUS
os_delay(NvU32 ms)
{
	uint64_t end = freetnu_uptime_us() + ms * 1000ull, now;
	char chan;

	if (!freetnu_can_sleep()) {
		while (ms-- > 0)
			freetnu_delay(1000);
		return NV_OK;
	}
	while ((now = freetnu_uptime_us()) < end)
		freetnu_ksleep(&chan, (end - now + 999) / 1000, 0);
	return NV_OK;
}

NV_STATUS
os_delay_us(NvU32 us)
{
	if (us >= 1000)
		return os_delay((us + 999) / 1000);
	freetnu_delay(us);
	waits();
	return NV_OK;
}

NvU64
os_get_cpu_frequency(void)
{
	static uint64_t hz;
	uint64_t t0, t1, a, b;

	if (hz == 0) {
		a = __builtin_ia32_rdtsc(); t0 = freetnu_uptime_us();
		freetnu_delay(20000);
		b = __builtin_ia32_rdtsc(); t1 = freetnu_uptime_us();
		hz = t1 > t0 ? (b - a) * 1000000 / (t1 - t0) : 1000000000;
	}
	return hz;
}

/* ------------------------------------------------------------ tasks */

/*
 * Deferred file_close() runs on kthread::WORK (euid 0, kworker pid) instead of
 * the exiting client process. Temporarily present the file owner's pid/euid to
 * RM during rm_cleanup_file_private() so osValidateClientTokens() accepts
 * auto-unmapping the client's CPU mappings.
 */
#define MAX_CLOSE_CTX 16
static struct {
	uint32_t	tid;
	uint32_t	pid;
	uint32_t	euid;
	int		used;
} close_ctx[MAX_CLOSE_CTX];

void
nv_close_ctx_push(uint32_t pid, uint32_t euid)
{
	uint32_t tid = freetnu_curpid();
	int i;

	for (i = 0; i < MAX_CLOSE_CTX; i++) {
		if (!close_ctx[i].used) {
			close_ctx[i].tid = tid;
			close_ctx[i].pid = pid;
			close_ctx[i].euid = euid;
			close_ctx[i].used = 1;
			return;
		}
	}
}

void
nv_close_ctx_pop(void)
{
	uint32_t tid = freetnu_curpid();
	int i;

	for (i = MAX_CLOSE_CTX - 1; i >= 0; i--) {
		if (close_ctx[i].used && close_ctx[i].tid == tid) {
			close_ctx[i].used = 0;
			return;
		}
	}
}

NvU32
os_get_current_process(void)
{
	uint32_t tid = freetnu_curpid();
	int i;

	if (!freetnu_in_interrupt()) {
		for (i = MAX_CLOSE_CTX - 1; i >= 0; i--)
			if (close_ctx[i].used && close_ctx[i].tid == tid)
				return close_ctx[i].pid;
	}
	return tid;
}
void os_get_current_process_name(char *b, NvU32 n) { if (n > 0) { freetnu_curname(b, n); b[n - 1] = 0; } }
NV_STATUS
os_get_current_thread(NvU64 *id)
{
	/* interrupt handlers count as threads of their own, one per CPU */
	*id = freetnu_in_interrupt() ? (1ull << 32) + freetnu_cpu() : freetnu_curpid();
	return NV_OK;
}
NvU32
os_get_current_process_flags(void)
{
	int f = freetnu_nv_exiting();

	return (f & 1 ? OS_CURRENT_PROCESS_FLAG_EXITING : 0) | (f & 2 ? OS_CURRENT_PROCESS_FLAG_KERNEL_THREAD : 0);
}
NvBool os_is_administrator(void) { return freetnu_nv_capable(21); }	/* CAP_SYS_ADMIN */
NvBool
os_check_access(RsAccessRight r)
{
	if (r == RS_ACCESS_PERFMON)
		return freetnu_nv_capable(38) || freetnu_nv_capable(21);
	return r == RS_ACCESS_NICE ? freetnu_nv_capable(23) : NV_FALSE;
}
NV_STATUS
os_get_euid(NvU32 *uid)
{
	uint32_t tid = freetnu_curpid();
	int i;

	if (!freetnu_in_interrupt()) {
		for (i = MAX_CLOSE_CTX - 1; i >= 0; i--) {
			if (close_ctx[i].used && close_ctx[i].tid == tid) {
				*uid = close_ctx[i].euid;
				return NV_OK;
			}
		}
	}
	*uid = freetnu_nv_euid();
	return NV_OK;
}
void *os_get_pid_info(void) { return NULL; }
void os_put_pid_info(void *p) { }
NV_STATUS os_find_ns_pid(void *p, NvU32 *pid) { return NV_ERR_NOT_SUPPORTED; }
NvBool os_is_init_ns(void) { return NV_TRUE; }
NvU32 os_get_cpu_count(void) { return freetnu_nv_ncpu(); }
NvU32 os_get_cpu_number(void) { return freetnu_cpu(); }
NvBool os_is_isr(void) { return freetnu_in_interrupt(); }
NvBool os_semaphore_may_sleep(void) { return freetnu_can_sleep(); }
NV_STATUS os_schedule(void) { if (freetnu_can_sleep()) freetnu_yield(); return NV_OK; }

/* control groups: none */
NvU32 os_cgroup_implementation(void) { return OS_CGROUP_IMPL_NONE; }
void *os_cgroup_for_pid(int pid, void *info, int impl) { return NULL; }
void *os_dmem_cgroup_register_region(const char *n, NvU64 s, NvU64 p, void **pool) { return NULL; }
void os_dmem_cgroup_unregister_region(void *r, void *p, NvU64 c) { }
NV_STATUS os_dmem_cgroup_try_charge(void *r, NvU64 s, void **p, void **l) { return NV_OK; }
void os_dmem_cgroup_uncharge(void *p, NvU64 s) { }
void os_dmem_cgroup_pool_state_put(void *p) { }
NvBool os_dmem_cgroup_state_evict_valuable(void *l, void *t, NvBool i, NvBool *h) { return NV_FALSE; }
void *os_cgroup_get_from_fd(NvU32 fd) { return NULL; }
void os_cgroup_put(void *c) { }
void os_cgroup_get(void *c) { }
void *os_cgroup_parent(void *c) { return NULL; }

/* ------------------------------------------------------------ locks */

NV_STATUS os_alloc_spinlock(void **l) { *l = nvk_alloc(8); return *l != NULL ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_spinlock(void *l) { nvk_free(l); }
NvU64
os_acquire_spinlock(void *l)
{
	int *held = l;

	if (*held)
		freetnu_panic("nvidia: a spin lock is taken twice");
	*held = 1;
	spin_locks++;
	return 0;
}
void os_release_spinlock(void *l, NvU64 old) { *(int *)l = 0; spin_locks--; }

void *
os_alloc_semaphore(NvU32 count)
{
	struct ksem *s = nvk_alloc(sizeof(*s));

	if (s != NULL)
		s->count = count;
	return s;
}
void os_free_semaphore(void *s) { nvk_free(s); }
NV_STATUS
os_acquire_semaphore(void *s)
{
	if (!freetnu_can_sleep())
		return ksem_try(s) ? NV_OK : NV_ERR_INVALID_REQUEST;
	ksem_down(s);
	return NV_OK;
}
NV_STATUS os_cond_acquire_semaphore(void *s) { return ksem_try(s) ? NV_OK : NV_ERR_TIMEOUT_RETRY; }
NV_STATUS os_release_semaphore(void *s) { ksem_up(s); return NV_OK; }

NV_STATUS os_alloc_mutex(void **m) { *m = os_alloc_semaphore(1); return *m != NULL ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_mutex(void *m) { nvk_free(m); }
NV_STATUS os_acquire_mutex(void *m) { return os_acquire_semaphore(m); }
NV_STATUS os_cond_acquire_mutex(void *m) { return os_cond_acquire_semaphore(m); }
void os_release_mutex(void *m) { ksem_up(m); }

struct rwlock { int readers, writer, wanted; };	/* writers go first */

void *os_alloc_rwlock(void) { return nvk_alloc(sizeof(struct rwlock)); }
void os_free_rwlock(void *l) { nvk_free(l); }
NV_STATUS
os_cond_acquire_rwlock_read(void *p)
{
	struct rwlock *l = p;

	if (l->writer || l->wanted)
		return NV_ERR_TIMEOUT_RETRY;
	l->readers++;
	return NV_OK;
}
NV_STATUS
os_cond_acquire_rwlock_write(void *p)
{
	struct rwlock *l = p;

	if (l->writer || l->readers)
		return NV_ERR_TIMEOUT_RETRY;
	l->writer = 1;
	return NV_OK;
}
NV_STATUS
os_acquire_rwlock_read(void *p)
{
	while (os_cond_acquire_rwlock_read(p) != NV_OK) {
		if (!freetnu_can_sleep())
			return NV_ERR_INVALID_REQUEST;
		freetnu_ksleep(p, 0, 0);
	}
	return NV_OK;
}
NV_STATUS
os_acquire_rwlock_write(void *p)
{
	struct rwlock *l = p;

	while (os_cond_acquire_rwlock_write(p) != NV_OK) {
		if (!freetnu_can_sleep())
			return NV_ERR_INVALID_REQUEST;
		l->wanted++;
		freetnu_ksleep(p, 0, 0);
		l->wanted--;
	}
	return NV_OK;
}
void os_release_rwlock_read(void *p) { struct rwlock *l = p; if (--l->readers == 0) freetnu_kwakeup(p, 0); }
void os_release_rwlock_write(void *p) { struct rwlock *l = p; l->writer = 0; freetnu_kwakeup(p, 0); }

struct os_wait_queue { int done; };
NV_STATUS os_alloc_wait_queue(os_wait_queue **q) { *q = nvk_alloc(sizeof(**q)); return *q != NULL ? NV_OK : NV_ERR_NO_MEMORY; }
void os_free_wait_queue(os_wait_queue *q) { nvk_free(q); }
void os_wait_uninterruptible(os_wait_queue *q) { while (!q->done) freetnu_ksleep(q, 0, 0); }
void os_wait_interruptible(os_wait_queue *q) { while (!q->done && freetnu_ksleep(q, 0, 1) != 2) ; }
void os_wake_up(os_wait_queue *q) { q->done = 1; freetnu_kwakeup(q, 0); }

/* ------------------------------------------------------------ work queues and timers */

struct os_work_queue { struct kqueue q; };	/* nv.c allocates kqueues */
struct item { struct kwork w; void *data; };
struct kqueue nvk_queue;

static void
item_run(void *arg)
{
	struct item *i = arg;
	void *data = i->data;

	nvk_free(i);
	RM(rm_execute_work_item, data);
}

NV_STATUS
os_queue_work_item(struct os_work_queue *wq, void *data)
{
	struct kqueue *q = wq != NULL ? &wq->q : &nvk_queue;
	struct item *i;

	if (!q->started)
		return NV_ERR_NOT_READY;
	if ((i = nvk_alloc(sizeof(*i))) == NULL)
		return NV_ERR_NO_MEMORY;
	i->data = data;
	kqueue_put(q, &i->w, item_run, i);
	return NV_OK;
}

NV_STATUS
os_flush_work_queue(struct os_work_queue *wq, NvBool unloading)
{
	struct kqueue *q = wq != NULL ? &wq->q : &nvk_queue;

	if (!freetnu_can_sleep())
		return NV_ERR_ILLEGAL_ACTION;
	q->unloading = unloading;
	kqueue_flush(q);
	q->unloading = 0;
	return NV_OK;
}
NvBool os_is_queue_flush_ongoing(struct os_work_queue *wq) { return (wq != NULL ? &wq->q : &nvk_queue)->unloading; }

/* ------------------------------------------------------------ PCI and I/O ports */

/* a handle is the address of the function, with a bit that makes it not 0 */
#define H(bus, dev, fn) ((void *)(uintptr_t)(1u << 20 | (bus) << 8 | (dev) << 3 | (fn)))
#define BUS(h) ((int)((uintptr_t)(h) >> 8 & 255))
#define DEV(h) ((int)((uintptr_t)(h) >> 3 & 31))
#define FN(h) ((int)((uintptr_t)(h) & 7))

void *
os_pci_init_handle(NvU32 domain, NvU8 bus, NvU8 slot, NvU8 fn, NvU16 *vendor, NvU16 *device)
{
	uint32_t id;

	if (domain != 0)
		return NULL;
	id = freetnu_pci_read(bus, slot, fn, 0);
	if ((id & 0xffff) == 0xffff)
		return NULL;
	if (vendor != NULL)
		*vendor = id;
	if (device != NULL)
		*device = id >> 16;
	return H(bus, slot, fn);
}

/* 4096 bytes; what a function does not have reads as ones */
static uint32_t cfg(void *h, NvU32 off) { return off < 4096 ? freetnu_pci_read(BUS(h), DEV(h), FN(h), off & ~3) : 0xffffffff; }
NV_STATUS os_pci_read_byte(void *h, NvU32 off, NvU8 *v)
{ *v = cfg(h, off) >> (off & 3) * 8; return off < 4096 ? NV_OK : NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_pci_read_word(void *h, NvU32 off, NvU16 *v)
{ *v = cfg(h, off) >> (off & 2) * 8; return off < 4096 ? NV_OK : NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_pci_read_dword(void *h, NvU32 off, NvU32 *v)
{ *v = cfg(h, off); return off < 4096 ? NV_OK : NV_ERR_NOT_SUPPORTED; }
static NV_STATUS
put(void *h, NvU32 off, NvU32 v, NvU32 mask)
{
	int s = (off & 3) * 8;
	uint32_t old;

	if (off >= 4096)
		return NV_ERR_NOT_SUPPORTED;
	old = mask == 0xffffffff ? 0 : cfg(h, off);
	if (mask != 0xffffffff && (off & ~3) == 4)
		old &= 0xffff;	/* status bits are cleared by writing 1 */
	freetnu_pci_write(BUS(h), DEV(h), FN(h), off & ~3, (old & ~(mask << s)) | (v & mask) << s);
	return NV_OK;
}
NV_STATUS os_pci_write_byte(void *h, NvU32 off, NvU8 v) { return put(h, off, v, 0xff); }
NV_STATUS os_pci_write_word(void *h, NvU32 off, NvU16 v) { return put(h, off, v, 0xffff); }
NV_STATUS os_pci_write_dword(void *h, NvU32 off, NvU32 v) { return put(h, off, v, 0xffffffff); }
NvBool os_pci_remove_supported(void) { return NV_FALSE; }
void os_pci_remove(void *h) { }
void os_pci_trigger_flr(void *h) { freetnu_pci_reset(BUS(h), DEV(h), FN(h)); }
NV_STATUS os_enable_pci_req_atomics(void *h, enum os_pci_req_atomics_type t) { return NV_ERR_NOT_SUPPORTED; }

NvU8 os_io_read_byte(NvU32 p) { NvU8 v; __asm__ volatile("inb %w1,%0" : "=a"(v) : "Nd"(p)); return v; }
NvU16 os_io_read_word(NvU32 p) { NvU16 v; __asm__ volatile("inw %w1,%0" : "=a"(v) : "Nd"(p)); return v; }
NvU32 os_io_read_dword(NvU32 p) { NvU32 v; __asm__ volatile("inl %w1,%0" : "=a"(v) : "Nd"(p)); return v; }
void os_io_write_byte(NvU32 p, NvU8 v) { __asm__ volatile("outb %0,%w1" :: "a"(v), "Nd"(p)); }
void os_io_write_word(NvU32 p, NvU16 v) { __asm__ volatile("outw %0,%w1" :: "a"(v), "Nd"(p)); }
void os_io_write_dword(NvU32 p, NvU32 v) { __asm__ volatile("outl %0,%w1" :: "a"(v), "Nd"(p)); }

/* ------------------------------------------------------------ the rest */

NV_STATUS
os_get_version_info(os_version_info *v)
{
	/* the interface programs see is that of Linux 6.x */
	v->os_major_version = 6;
	v->os_minor_version = 6;
	v->os_build_number = 0;
	v->os_build_version_str = "6.6.0-freetnu";
	v->os_build_date_plus_str = "FreeTNU";
	return NV_OK;
}
NV_STATUS
os_get_is_openrm(NvBool *v)
{
#ifdef FREETNU_CLOSED_RM
	*v = NV_FALSE;
#else
	*v = NV_TRUE;
#endif
	return NV_OK;
}
NV_STATUS os_get_random_bytes(NvU8 *b, NvU16 n) { freetnu_random(b, n); return NV_OK; }
NvBool os_is_efi_enabled(void) { return NV_TRUE; }
NvBool os_is_xen_dom0(void) { return NV_FALSE; }
NvBool os_is_vgx_hyper(void) { return NV_FALSE; }
NV_STATUS os_inject_vgx_msi(NvU16 g, NvU64 a, NvU32 d) { return NV_ERR_NOT_SUPPORTED; }
NvBool os_is_grid_supported(void) { return NV_FALSE; }
NvU32 os_get_grid_csp_support(void) { return 0; }
NV_STATUS os_call_vgpu_vfio(void *p, NvU32 c) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_device_vm_present(void) { return NV_ERR_NOT_SUPPORTED; }
NvBool os_is_bif_reset_supported(void *h) { return NV_FALSE; }
NvBool os_is_nvswitch_present(void) { return NV_FALSE; }
NV_STATUS os_get_smbios_header(NvU64 *a) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS
os_get_acpi_rsdp_from_uefi(NvU32 *a)
{
	uint64_t p = freetnu_acpi_rsdp();

	*a = p >> 32 ? 0 : p;
	return *a != 0 ? NV_OK : NV_ERR_NOT_SUPPORTED;
}
NvBool os_supports_kernel_suspend_notifiers(void) { return NV_FALSE; }
NV_STATUS os_iommu_sva_bind(void *a, void **h, NvU32 *p) { return NV_ERR_NOT_SUPPORTED; }
void os_iommu_sva_unbind(void *h) { }
NV_STATUS os_tegra_igpu_perf_boost(void *h, NvBool e, NvU32 d, int p) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_get_tegra_platform(NvU32 *m) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_read_device_certificate(void *n, NvU8 *b, NvU32 *s) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_read_device_cert_digests(void *n, const NvU8 *c, NvU32 s, NvU8 *t, NvU8 *l, NvU32 *d) { return NV_ERR_NOT_SUPPORTED; }

/* files: only used to save video memory while the machine sleeps */
NV_STATUS os_allocate_temporary_file(void **f, NvU64 size) { return NV_ERR_NOT_SUPPORTED; }
void os_close_file(void *f) { }
NV_STATUS os_write_file(void *f, NvU8 *b, NvU64 s, NvU64 o) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_read_file(void *f, NvU8 *b, NvU64 s, NvU64 o) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_open_readonly_file(const char *n, void **f) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS os_open_and_read_file(const char *n, NvU8 *b, NvU64 s) { return NV_ERR_NOT_SUPPORTED; }

/* capabilities (/proc/driver/nvidia/capabilities): for partitioned GPUs of
 * servers. An entry must exist for the driver to go on. */
static int cap;
nv_cap_t *nvidia_caps_root = (nv_cap_t *)&cap;
nv_cap_t *os_nv_cap_init(const char *p) { return nvidia_caps_root; }
nv_cap_t *os_nv_cap_create_dir_entry(nv_cap_t *p, const char *n, int m) { return nvidia_caps_root; }
nv_cap_t *os_nv_cap_create_file_entry(nv_cap_t *p, const char *n, int m) { return nvidia_caps_root; }
void os_nv_cap_destroy_entry(nv_cap_t *c) { }
int os_nv_cap_validate_and_dup_fd(const nv_cap_t *c, int fd) { return -1; }
void os_nv_cap_close_fd(int fd) { }
NvS32 os_imex_channel_get(NvU64 d) { return -1; }
NvS32 os_imex_channel_count(void) { return 0; }
