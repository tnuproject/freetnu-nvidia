/*
 * What NVIDIA's resource manager asks of the system about GPUs (nv.h), and
 * the devices programs open: /dev/nvidiactl and /dev/nvidiaN. The order in
 * which a GPU is started, and what each file operation does, follow NVIDIA's
 * own kernel interface layer for Linux (kernel-open/nvidia, MIT), which is
 * the documentation of that contract.
 * SPDX-License-Identifier: MIT
 */
#include "kern.h"
#define NV_FIRMWARE_FOR_NAME(name) "nvidia/" NV_VERSION_STRING "/" name ".bin"
#include "os-interface.h"
#include "nv.h"
#include "nv-ioctl.h"
#include "nv-ioctl-numbers.h"
#include "nv-chardev-numbers.h"
#include "nv-gpu-info.h"
#include "nv-modeset-interface.h"

struct gpu {
	nv_state_t	nv;		/* first: a nv_state_t * is a gpu * */
	struct gpu	*next;
	int		minor, bus, dev, fn;
	int64_t		usage;
	struct ksem	lock;		/* start, stop, usage */
	struct ksem	map_lock;
	int		safe_to_map, revoked;
	uint64_t	intr;
	const char	*intr_kind;
	uint32_t	nintr;		/* since the last start */
	struct kqueue	queue;		/* RM's own work: nv.queue */
	struct kqueue	bhq, bh2q;	/* second half of interrupts */
	struct kwork	bh, bh2;
	struct ktimer	rc;
	struct ktimer	idle;		/* no program has it open */
	struct kwork	idle_work;
	int		start_rc;	/* of the last start, if it failed */
	uint64_t	start_at;
	struct nv_dma_device *dma;
};
struct nv_dma_device { struct gpu *gpu; };

struct event { nv_event_t e; struct event *next; };

struct file {
	nv_file_private_t	nvfp;	/* first */
	struct gpu		*gpu;	/* NULL: the open failed */
	struct ksem		va_lock;
	nv_alloc_mapping_list_node_t *maps;
	struct event		*head, *tail;
	int			pending;	/* an event without data came */
	NvU32			*attached;
	size_t			nattached;
	int			open_rc;
	NvU32			open_status;
	uint32_t		owner_pid;
	uint32_t		owner_euid;
};

static struct gpu ctl, *gpus;
static NvU64 memblock_size;
static const nvidia_modeset_callbacks_t *modeset;

#define GPU(nv) ((struct gpu *)(nv))

/* ------------------------------------------------------------ system memory */

/*
 * Memory the GPU works in. Physically contiguous blocks of `chunk` pages.
 * What is mapped uncached or write-combining is never touched through the
 * kernel's ordinary mapping once it is handed out: the GPU does not look
 * into the caches for it.
 */
struct mem {
	uint64_t	n;		/* pages */
	uint32_t	chunk;		/* pages freed together; 0: not ours */
	uint32_t	cache;		/* NV_MEMORY_* */
	uint8_t		contig, user, peer_io;
	int64_t		usage;		/* RM's, and one per mapping in a program */
	void		*pages, *import;
	NvU64		pa[];
};

static struct mem *
mem_new(uint64_t n)
{
	struct mem *m;

	if (n == 0 || n > (1ull << 28))
		return NULL;
	m = nvk_alloc(sizeof(*m) + n * sizeof(NvU64));
	if (m != NULL)
		m->n = n;
	return m;
}

static void
mem_free(struct mem *m)
{
	uint64_t i;

	if (m->chunk != 0)
		for (i = 0; i < m->n && m->pa[i] != 0; i++)
			freetnu_contig_free(m->pa[i], 1);
	nvk_free(m);
}

static int cache_of(uint32_t c) { return c == NV_MEMORY_WRITECOMBINED ? CACHE_WC : c == NV_MEMORY_CACHED ? CACHE_WB : CACHE_UC; }

static void
flush_page(uint64_t pa)
{
	char *p = freetnu_phystov(pa);
	int i;

	for (i = 0; i < 4096; i += 64)
		__asm__ volatile("clflush (%0)" :: "r"(p + i) : "memory");
}

NV_STATUS
nv_alloc_pages(nv_state_t *nv, NvU32 count, NvU64 page_size, NvBool contiguous, NvU32 cache_type, NvBool zeroed,
    NvBool unencrypted, NvS32 node, NvU64 *ptes, void **priv)
{
	uint64_t high = nv != NULL && nv->force_dma32_alloc ? 0xffffffffull : 0xffffffffffull;
	uint64_t i, j, pa, chunk, align;
	struct mem *m = mem_new(count);

	if (m == NULL)
		return NV_ERR_NO_MEMORY;
	m->cache = cache_type;
	m->contig = contiguous;
	m->usage = 1;
	chunk = contiguous ? count : page_size >> 12;
	if (chunk == 0) {
		nvk_free(m);
		return NV_ERR_INVALID_ARGUMENT;
	}
	m->chunk = chunk;
	for (i = 0; i < count; i += chunk) {
		if (chunk > count - i)
			chunk = count - i;
		for (align = 1; align < chunk && align < 512; align <<= 1)
			;
		pa = freetnu_contig_alloc(chunk, align, high);
		if (pa == 0) {
			mem_free(m);
			return NV_ERR_NO_MEMORY;
		}
		for (j = 0; j < chunk; j++) {
			m->pa[i + j] = pa + (j << 12);
			/* always: programs map this memory */
			memset(freetnu_phystov(m->pa[i + j]), 0, 4096);
			if (cache_type != NV_MEMORY_CACHED)
				flush_page(m->pa[i + j]);
		}
		if ((i & 0xfff) == 0xfff && freetnu_can_sleep())
			freetnu_yield();
	}
	for (i = 0; i < (contiguous ? 1 : count); i++)
		ptes[i] = m->pa[i];
	*priv = m;
	return NV_OK;
}

NV_STATUS
nv_free_pages(nv_state_t *nv, NvU32 count, NvBool contiguous, NvU32 cache_type, void *priv)
{
	struct mem *m = priv;

	/* a program may still have it mapped: the last one frees it */
	if (--m->usage == 0)
		mem_free(m);
	return NV_OK;
}

void nv_inc_alloc_refcount(void *priv) { ((struct mem *)priv)->usage++; }
void nv_dec_alloc_refcount(nv_state_t *nv, void *priv) { ((struct mem *)priv)->usage--; }

void *
nv_alloc_kernel_mapping(nv_state_t *nv, void *priv, NvU64 index, NvU32 offset, NvU64 size, void **private)
{
	struct mem *m = priv;
	uint64_t n = (size + offset + 0xfff) >> 12, va, i;

	*private = NULL;
	if (index >= m->n || n > m->n - index)
		return NULL;
	if (m->cache == NV_MEMORY_CACHED && !m->peer_io && (n == 1 || (m->contig && m->chunk != 0)))
		return (char *)freetnu_phystov(m->pa[index]) + offset;
	va = freetnu_kva_alloc(n);
	if (va == 0)
		return NULL;
	for (i = 0; i < n; i++) {
		if (!freetnu_kva_map(va + (i << 12), m->pa[index + i], 1, m->user ? CACHE_WB : cache_of(m->cache))) {
			freetnu_kva_free(va, n);
			return NULL;
		}
	}
	*private = (void *)n;
	return (void *)(va + offset);
}

void
nv_free_kernel_mapping(nv_state_t *nv, void *priv, void *address, void *private)
{
	if (private != NULL)
		freetnu_kva_free((uint64_t)address & ~0xfffull, (size_t)private);
}

NV_STATUS
nv_alloc_user_mapping(nv_state_t *nv, void *priv, NvU64 index, NvU32 offset, NvU64 size, NvU32 protect, NvU64 *address, void **private)
{
	struct mem *m = priv;

	if (index >= m->n)
		return NV_ERR_INVALID_ARGUMENT;
	*address = m->pa[index] + offset;
	return NV_OK;
}
void nv_free_user_mapping(nv_state_t *nv, void *priv, NvU64 address, void *private) { }

/* memory that is not ours: a program's pages, another device's registers */
static NV_STATUS
mem_wrap(NvU64 *pa, uint64_t n, int run, uint32_t cache, void **priv, struct mem **out)
{
	struct mem *m = mem_new(n);
	uint64_t i;

	if (m == NULL)
		return NV_ERR_NO_MEMORY;
	m->cache = cache;
	m->contig = run;
	for (i = 0; i < n; i++)
		m->pa[i] = run ? pa[0] + (i << 12) : pa[i];
	*priv = *out = m;
	return NV_OK;
}

NV_STATUS
nv_register_user_pages(nv_state_t *nv, NvU64 count, NvU64 *pa, void *import, void **priv, NvBool unencrypted)
{
	NvU64 *list = *priv, i;
	struct mem *m;
	NV_STATUS s = mem_wrap(list, count, 0, NV_MEMORY_UNCACHED, priv, &m);

	if (s != NV_OK)
		return s;
	m->user = 1;
	m->pages = list;
	m->import = import;
	for (i = 0; i < count; i++)
		pa[i] = list[i];
	return NV_OK;
}

void
nv_unregister_user_pages(nv_state_t *nv, NvU64 count, void **import, void **priv)
{
	struct mem *m = *priv;

	*priv = m->pages;
	if (import != NULL)
		*import = m->import;
	nvk_free(m);
}

NV_STATUS
nv_register_peer_io_mem(nv_state_t *nv, NvU64 *pa, NvU64 count, void **priv)
{
	struct mem *m;
	NV_STATUS s = mem_wrap(pa, count, 1, NV_MEMORY_UNCACHED, priv, &m);

	if (s == NV_OK)
		m->peer_io = 1;
	return s;
}
void nv_unregister_peer_io_mem(nv_state_t *nv, void *priv) { nvk_free(priv); }

NV_STATUS
nv_register_phys_pages(nv_state_t *nv, NvU64 *pa, NvU64 count, NvU32 cache, void **priv)
{
	struct mem *m;

	return mem_wrap(pa, count, 0, cache, priv, &m);
}
void nv_unregister_phys_pages(nv_state_t *nv, void *priv) { nvk_free(priv); }

/* DMA-BUF / SGT callbacks registered by nvidia-drm.kmod when loaded */
struct nv_drm_dma_ops {
	int	(*sgt_to_pages)(void *sgt, uint64_t *pa, uint64_t count);
	int	(*import_sgt)(void *sgt, void *gem);
	void	(*release_sgt)(void *sgt, void *gem);
	int	(*import_dma_buf)(void *dmabuf, uint32_t *size, void **sgt_out,
		    void **priv_out);
	int	(*import_from_fd)(int32_t fd, uint32_t *size, void **sgt_out,
		    void **priv_out);
	void	(*release_dma_buf)(void *priv);
};
extern const void *freetnu_nv_get_drm_dma_ops(void);

static const struct nv_drm_dma_ops *
drm_dma_ops(void)
{
	return freetnu_nv_get_drm_dma_ops();
}

NV_STATUS
nv_register_sgt(nv_state_t *nv, NvU64 *pa, NvU64 count, NvU32 cache, void **priv, struct sg_table *sgt, void *import, NvBool ro)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();
	struct mem *m;
	NvU64 i;

	if (ops == NULL || ops->sgt_to_pages == NULL || sgt == NULL || count == 0)
		return NV_ERR_NOT_SUPPORTED;
	m = mem_new(count);
	if (m == NULL)
		return NV_ERR_NO_MEMORY;
	if (ops->sgt_to_pages(sgt, m->pa, count) != 0) {
		nvk_free(m);
		return NV_ERR_INVALID_ARGUMENT;
	}
	m->cache = cache;
	m->pages = sgt;
	m->import = import;
	for (i = 0; i < count; i++)
		pa[i] = m->pa[i];
	*priv = m;
	return NV_OK;
}

void
nv_unregister_sgt(nv_state_t *nv, struct sg_table **sgt, void **import, void *priv)
{
	struct mem *m = priv;

	if (m == NULL)
		return;
	if (sgt != NULL)
		*sgt = m->pages;
	if (import != NULL)
		*import = m->import;
	nvk_free(m);
}

NV_STATUS nv_get_num_phys_pages(void *priv, NvU32 *n) { *n = ((struct mem *)priv)->n; return NV_OK; }
NV_STATUS
nv_get_phys_pages(void *priv, void *pages, NvU32 *n)
{
	struct mem *m = priv;

	if (*n > m->n)
		*n = m->n;
	memcpy(pages, m->pa, *n * sizeof(NvU64));
	return NV_OK;
}

/* there is no IOMMU between the GPU and memory: a bus address is a physical one */
NvBool nv_requires_dma_remap(nv_state_t *nv) { return NV_FALSE; }
void nv_set_dma_address_size(nv_state_t *nv, NvU32 bits) { }
NV_STATUS nv_dma_map_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, NvBool contig, NvBool ro, void **priv) { return NV_OK; }
NV_STATUS nv_dma_unmap_alloc(nv_dma_device_t *d, NvU64 n, NvU64 *va, void **priv) { return NV_OK; }
NV_STATUS
nv_dma_map_sgt(nv_dma_device_t *d, NvU64 n, NvU64 *va, NvU32 c, NvBool ro, void **priv)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();

	if (ops == NULL || ops->sgt_to_pages == NULL || priv == NULL || *priv == NULL)
		return NV_ERR_NOT_SUPPORTED;
	return ops->sgt_to_pages(*priv, va, n) == 0 ? NV_OK : NV_ERR_INVALID_ARGUMENT;
}
NV_STATUS nv_dma_map_peer(nv_dma_device_t *d, nv_dma_device_t *p, NvU8 bar, NvU64 n, NvU64 *va) { return NV_OK; }
void nv_dma_unmap_peer(nv_dma_device_t *d, NvU64 n, NvU64 va) { }
NV_STATUS nv_dma_map_mmio(nv_dma_device_t *d, NvU64 n, NvU64 *va) { return NV_OK; }
void nv_dma_unmap_mmio(nv_dma_device_t *d, NvU64 n, NvU64 va) { }
NvBool nv_dma_is_map_resource_usable(nv_dma_device_t *d) { return NV_TRUE; }
void nv_dma_cache_invalidate(nv_dma_device_t *d, void *priv) { }
void *nv_dma_get_dev_pagemap(NvU64 pa) { return NULL; }
void nv_dma_put_dev_pagemap(void *p) { }

NV_STATUS
nv_dma_import_sgt(nv_dma_device_t *d, struct sg_table *s, struct drm_gem_object *o)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();

	if (ops == NULL || ops->import_sgt == NULL)
		return NV_ERR_NOT_SUPPORTED;
	return ops->import_sgt(s, o) == 0 ? NV_OK : NV_ERR_INVALID_ARGUMENT;
}

void
nv_dma_release_sgt(struct sg_table *s, struct drm_gem_object *o)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();

	if (ops != NULL && ops->release_sgt != NULL)
		ops->release_sgt(s, o);
}

NV_STATUS
nv_dma_import_dma_buf(nv_dma_device_t *d, struct dma_buf *b, NvBool ro, NvU32 *size, struct sg_table **s, nv_dma_buf_t **o)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();
	void *sgt_out = NULL, *priv_out = NULL;
	int rc;

	if (ops == NULL || ops->import_dma_buf == NULL)
		return NV_ERR_NOT_SUPPORTED;
	rc = ops->import_dma_buf(b, size, &sgt_out, &priv_out);
	if (rc != 0)
		return rc == -2 ? NV_ERR_NOT_SUPPORTED : NV_ERR_INVALID_ARGUMENT;
	*s = sgt_out;
	*o = priv_out;
	return NV_OK;
}

NV_STATUS
nv_dma_import_from_fd(nv_dma_device_t *d, NvS32 fd, NvBool ro, NvU32 *size, struct sg_table **s, nv_dma_buf_t **o)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();
	void *sgt_out = NULL, *priv_out = NULL;
	int rc;

	if (ops == NULL || ops->import_from_fd == NULL)
		return NV_ERR_NOT_SUPPORTED;
	rc = ops->import_from_fd(fd, size, &sgt_out, &priv_out);
	if (rc != 0)
		return rc == -2 ? NV_ERR_NOT_SUPPORTED : NV_ERR_INVALID_ARGUMENT;
	*s = sgt_out;
	*o = priv_out;
	return NV_OK;
}

void
nv_dma_release_dma_buf(nv_dma_buf_t *b)
{
	const struct nv_drm_dma_ops *ops = drm_dma_ops();

	if (ops != NULL && ops->release_dma_buf != NULL)
		ops->release_dma_buf(b);
}
NV_STATUS nv_alias_pages(nv_state_t *nv, NvU32 n, NvU64 size, NvU32 contig, NvU32 cache, NvU64 guest, NvU64 *ptes, NvBool carveout, void **priv) { return NV_ERR_NOT_SUPPORTED; }

/* ------------------------------------------------------------ finding GPUs and files */

nv_state_t *nv_get_ctl_state(void) { return &ctl.nv; }
NvU32 nv_get_dev_minor(nv_state_t *nv) { return NV_IS_CTL_DEVICE(nv) ? NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE : GPU(nv)->minor; }

nv_state_t *
nv_get_adapter_state(NvU32 domain, NvU8 bus, NvU8 slot)
{
	struct gpu *g;

	for (g = gpus; g != NULL; g = g->next)
		if (domain == 0 && g->bus == bus && g->dev == slot)
			return &g->nv;
	return NULL;
}

static struct gpu *
find_id(NvU32 id)
{
	struct gpu *g;

	for (g = gpus; g != NULL; g = g->next)
		if (g->nv.gpu_id == id)
			return g;
	return NULL;
}

nv_file_private_t *
nv_get_file_private(NvS32 fd, void **hold)
{
	int minor;

	return freetnu_nv_file_get(fd, &minor, hold);
}
void nv_put_file_private(void *hold) { freetnu_nv_file_put(hold); }
nv_state_t *
nv_get_state_ptr_from_nvfp(nv_file_private_t *nvfp)
{
	struct file *f = (struct file *)nvfp;

	return f != NULL && f->gpu != NULL ? &f->gpu->nv : NULL;
}

nv_alloc_mapping_list_node_t **
nv_acquire_file_va(nv_file_private_t *nvfp, NvBool write)
{
	struct file *f = (struct file *)nvfp;

	ksem_down(&f->va_lock);
	return &f->maps;
}
void nv_release_file_va(nv_file_private_t *nvfp, NvBool write) { ksem_up(&((struct file *)nvfp)->va_lock); }

/* ------------------------------------------------------------ events for programs */

void
nv_post_event(nv_event_t *e, NvHandle handle, NvU32 index, NvU32 info32, NvU16 info16, NvBool data)
{
	struct file *f = (struct file *)e->nvfp;
	struct event *v;

	if (data) {
		if ((v = nvk_alloc(sizeof(*v))) == NULL)
			return;
		v->e = *e;
		v->e.hObject = handle;
		v->e.index = index;
		v->e.info32 = info32;
		v->e.info16 = info16;
		if (f->tail != NULL)
			f->tail->next = v;
		else
			f->head = v;
		f->tail = v;
	} else
		f->pending = 1;
	freetnu_nv_tell(f);
}

NvS32
nv_get_event(nv_file_private_t *nvfp, nv_event_t *e, NvU32 *more)
{
	struct file *f = (struct file *)nvfp;
	struct event *v = f->head;

	if (v == NULL)
		return NV_ERR_GENERIC;
	*e = v->e;
	f->head = v->next;
	if (f->head == NULL)
		f->tail = NULL;
	*more = f->head != NULL;
	nvk_free(v);
	return NV_OK;
}

/* ------------------------------------------------------------ timers */

static void
rc_tick(void *arg)
{
	struct gpu *g = arg;

	if (g->nv.flags & NV_FLAG_SUSPENDED) {
		ktimer_set(&g->rc, rc_tick, g, 1000000);
		return;
	}
	if (g->nv.rc_timer_enabled && RM(rm_run_rc_callback, &g->nv) == NV_OK && g->nv.rc_timer_enabled)
		ktimer_set(&g->rc, rc_tick, g, 1000000);
	/* on battery the GPU has other limits than on the mains */
	if ((g->nv.flags & NV_FLAG_INITIALIZED) && g == gpus) {
		static int was = -1;
		int now = freetnu_power_source();

		if ((now & 4) && was >= 0 && ((was ^ now) & 1))
			RM(rm_power_source_change_event, !(now & 1));
		was = now;
	}
}
NvS32
nv_start_rc_timer(nv_state_t *nv)
{
	if (nv->rc_timer_enabled)
		return -1;
	nv->rc_timer_enabled = 1;
	ktimer_set(&GPU(nv)->rc, rc_tick, nv, 1000000);
	return 0;
}
NvS32
nv_stop_rc_timer(nv_state_t *nv)
{
	if (!nv->rc_timer_enabled)
		return -1;
	nv->rc_timer_enabled = 0;
	ktimer_cancel(&GPU(nv)->rc);
	return 0;
}

struct nv_nano_timer { struct ktimer t; nv_state_t *nv; void *event; };
static void nano_tick(void *arg) { nv_nano_timer_t *t = arg; RM(rm_run_nano_timer_callback, t->nv, t->event); }
void
nv_create_nano_timer(nv_state_t *nv, void *event, nv_nano_timer_t **t)
{
	*t = nvk_alloc(sizeof(**t));
	if (*t != NULL) {
		(*t)->nv = nv;
		(*t)->event = event;
	}
}
void nv_start_nano_timer(nv_state_t *nv, nv_nano_timer_t *t, NvU64 ns) { ktimer_set(&t->t, nano_tick, t, ns / 1000 + 1); }
void nv_cancel_nano_timer(nv_state_t *nv, nv_nano_timer_t *t) { ktimer_cancel(&t->t); }
void nv_destroy_nano_timer(nv_state_t *nv, nv_nano_timer_t *t) { ktimer_cancel(&t->t); nvk_free(t); }

static struct ktimer snapshot;
static void (*snapshot_fn)(void *);
static void
snapshot_tick(void *unused)
{
	if (snapshot_fn != NULL) {
		snapshot_fn(NULL);
		ktimer_set(&snapshot, snapshot_tick, NULL, 1000000 / NV_SNAPSHOT_TIMER_HZ);
	}
}
void nv_start_snapshot_timer(void (*fn)(void *)) { snapshot_fn = fn; ktimer_set(&snapshot, snapshot_tick, NULL, 1000000 / NV_SNAPSHOT_TIMER_HZ); }
void nv_flush_snapshot_timer(void) { if (snapshot_fn != NULL) snapshot_fn(NULL); }
void nv_stop_snapshot_timer(void) { snapshot_fn = NULL; ktimer_cancel(&snapshot); }

/* ------------------------------------------------------------ interrupts */

static void
bh_run(void *arg)
{
	struct gpu *g = arg;

	RM(rm_isr_bh, &g->nv);
}
static void
bh2_run(void *arg)
{
	struct gpu *g = arg;

	RM(rm_isr_bh_unlocked, &g->nv);
}

static int
nvk_intr(void *arg)
{
	struct gpu *g = arg;
	NvU32 faults = 0, more = 0;
	NvBool ours;

	if (g->nv.flags & NV_FLAG_SUSPENDED)	/* there is nothing to read */
		return 0;
	g->nintr++;
	RM(rm_gpu_handle_mmu_faults, &g->nv, &faults);
	ours = RM(rm_isr, &g->nv, &more);
	if (more)
		kqueue_put(&g->bhq, &g->bh, bh_run, g);
	else if (faults != 0)
		kqueue_put(&g->bh2q, &g->bh2, bh2_run, g);
	return ours || more || faults != 0;
}

/* ------------------------------------------------------------ starting and stopping a GPU */

static void
gpu_release(struct gpu *g)
{
	if (g->intr != 0)
		freetnu_intr_disestablish(g->intr);
	g->intr = 0;
	g->nv.flags &= ~(NV_FLAG_USES_MSI | NV_FLAG_USES_MSIX);
	g->nv.queue = NULL;
	kqueue_stop(&g->bhq);
	kqueue_stop(&g->bh2q);
	kqueue_stop(&g->queue);
}

/* what a failed start looked like from outside, for a bug report */
static void
start_state(struct gpu *g)
{
	uint32_t p = freetnu_pci_read(g->bus, g->dev, g->fn, 0x34) & 0xfc, link = 0, pm = 0, v;
	int i;

	for (i = 0; i < 48 && p >= 0x40; i++, p = v >> 8 & 0xfc) {
		v = freetnu_pci_read(g->bus, g->dev, g->fn, p);
		if ((v & 0xff) == 0x10)
			link = freetnu_pci_read(g->bus, g->dev, g->fn, p + 0x10) >> 16;
		if ((v & 0xff) == 1)
			pm = freetnu_pci_read(g->bus, g->dev, g->fn, p + 4);
	}
	nvk_error("state: id %08x, command %04x, BAR0 %08x, D%u, link %04x, interrupt %s, %u taken, firmware %s\n",
	    freetnu_pci_read(g->bus, g->dev, g->fn, 0), freetnu_pci_read(g->bus, g->dev, g->fn, 4) & 0xffff,
	    freetnu_pci_read(g->bus, g->dev, g->fn, 0x10), pm & 3, link, g->intr_kind, g->nintr,
	    g->nv.request_firmware ? "asked for" : "not asked for");
}

static int
start_once(struct gpu *g)
{
	nv_state_t *nv = &g->nv;
	uint32_t caps = freetnu_intr_caps(g->bus, g->dev, g->fn);
	NvU32 msi = 1;
	NV_STATUS s;

	if ((s = RM(rm_ref_dynamic_power, nv, NV_DYNAMIC_PM_COARSE)) != NV_OK) {
		nvk_error("the GPU's power management refused (%#x)\n", s);
		return -E_INVAL;
	}
	g->nintr = 0;
	kqueue_start(&g->bhq, "nvidia intr");
	kqueue_start(&g->bh2q, "nvidia fault");
	kqueue_start(&g->queue, "nvidia work");
	nv->queue = (struct os_work_queue *)&g->queue;
	RM(rm_read_registry_dword, nv, "EnableMSI", &msi);
	if (msi != 0 && (caps & 2) != 0) {
		g->intr = freetnu_intr_establish(g->bus, g->dev, g->fn, 1, 0, nvk_intr, g, "nvidia");
		if (g->intr != 0)
			nv->flags |= NV_FLAG_USES_MSI;
		g->intr_kind = "MSI";
	}
	if (g->intr == 0 && msi != 0 && (caps & 4) != 0 && RM(rm_is_msix_allowed, nv)) {
		g->intr = freetnu_intr_establish(g->bus, g->dev, g->fn, 2, 0, nvk_intr, g, "nvidia");
		if (g->intr != 0)
			nv->flags |= NV_FLAG_USES_MSIX;
		g->intr_kind = "MSI-X";
	}
	if (g->intr == 0) {
		/* where the line leads nowhere, the kernel's clock asks the GPU */
		g->intr = freetnu_intr_establish(g->bus, g->dev, g->fn, 0, 0, nvk_intr, g, "nvidia");
		g->intr_kind = caps & 1 ? "INTx" : "none (asked by the clock)";
	}
	if (g->intr == 0) {
		nvk_error("the GPU has no interrupt that can be used (capabilities %#x, EnableMSI %u)\n", caps, msi);
		goto fail;
	}
	if (!RM(rm_init_adapter, nv)) {
		start_state(g);
		goto fail;
	}
	RM(rm_get_gpu_uuid_raw, nv);
	nv->flags |= NV_FLAG_INITIALIZED;
	RM(rm_request_dnotifier_state, nv);
	RM(rm_unref_dynamic_power, nv, NV_DYNAMIC_PM_FINE);
	return 0;
fail:
	gpu_release(g);
	if (nv->flags & NV_FLAG_TRIGGER_FLR) {
		nv->flags &= ~NV_FLAG_TRIGGER_FLR;
		os_pci_trigger_flr(nv->handle);
	}
	RM(rm_unref_dynamic_power, nv, NV_DYNAMIC_PM_COARSE);
	return -E_IO;
}

/*
 * A GPU that the system before this one (a warm start), or an attempt that
 * failed, left half started refuses to start: its firmware is still there. A
 * reset of the function clears that, so there is a second attempt after one.
 * Not for the GPU that shows the picture: it would go dark.
 */
static int
gpu_start(struct gpu *g)
{
	NvU32 w, h, depth, pitch;
	NvU64 pa, size;
	int rc;

	if (freetnu_pci_wake(g->bus, g->dev, g->fn) != 0) {
		freetnu_nv_failed(g->minor, "the GPU does not wake up: its supply or its PCI Express link is off (see dmesg, lines with \"pci:\")");
		return -E_IO;
	}
	/* what it needs to fetch its firmware and to interrupt */
	freetnu_pci_write(g->bus, g->dev, g->fn, 4, (freetnu_pci_read(g->bus, g->dev, g->fn, 4) & 0xffff) | 6);
	nvk_errors_start();
	rc = start_once(g);
	if (rc != 0) {
		nv_get_screen_info(&g->nv, &pa, &w, &h, &depth, &pitch, &size);
		if (size == 0 && freetnu_pci_reset(g->bus, g->dev, g->fn)) {
			const char *how = "";
#ifdef FREETNU_CLOSED_RM
			/* this one can do without the GPU's firmware processor */
			if (g->nv.request_firmware && g->nv.allow_fallback_to_monolithic_rm) {
				g->nv.request_firmware = NV_FALSE;
				g->nv.request_fw_client_rm = NV_FALSE;
				how = ", without its firmware processor";
			}
#endif
			nvk_log("nvidia: GPU %02x:%02x.%d did not start; once more after a reset%s\n", g->bus, g->dev, g->fn, how);
			rc = start_once(g);
		}
	}
	freetnu_nv_failed(g->minor, rc != 0 ? nvk_errors() : NULL);
	if (rc != 0)
		nvk_log("nvidia: GPU %02x:%02x.%d could not be started; why is above and in /proc/driver/nvidia/gpus/0000:%02x:%02x.%d/failure\n",
		    g->bus, g->dev, g->fn, g->bus, g->dev, g->fn);
	return rc;
}


static void
gpu_stop(struct gpu *g)
{
	nv_state_t *nv = &g->nv;

	if (!(nv->flags & NV_FLAG_INITIALIZED))
		return;
	RM(rm_ref_dynamic_power, nv, NV_DYNAMIC_PM_FINE);
	RM(rm_disable_adapter, nv);
	gpu_release(g);
	RM(rm_shutdown_adapter, nv);
	nv->flags &= ~NV_FLAG_INITIALIZED;
	RM(rm_unref_dynamic_power, nv, NV_DYNAMIC_PM_COARSE);
}

static void gpu_idle_timer(void *);

static int
gpu_get(struct gpu *g)		/* g->lock is held */
{
	int rc;

	if (!(g->nv.flags & NV_FLAG_INITIALIZED)) {
		/*
		 * It takes seconds, a reset too, and what failed once fails
		 * again. Programs that look for a GPU (Steam starts a dozen)
		 * get the same answer; the administrator can try anew.
		 */
		if (g->start_rc != 0 && (!os_is_administrator() || freetnu_uptime_us() - g->start_at < 60 * 1000000ull))
			return g->start_rc;
		rc = gpu_start(g);
		g->start_rc = rc;
		g->start_at = freetnu_uptime_us();
		if (rc != 0) {
			ktimer_set(&g->idle, gpu_idle_timer, g, 10 * 1000000ull);
			return rc;
		}
	} else if (RM(rm_is_device_sequestered, &g->nv))
		return -E_BUSY;
	g->usage++;
	return 0;
}
static void
gpu_idle(void *arg)
{
	struct gpu *g = arg;

	ksem_down(&g->lock);
	if (g->usage == 0 && g->idle.at == 0) {
		NvU32 w, h, depth, pitch;
		NvU64 pa, size;

		gpu_stop(g);
		/* started or not, it draws watts as long as it has power,
		 * unless it is driving the firmware framebuffer */
		nv_get_screen_info(&g->nv, &pa, &w, &h, &depth, &pitch, &size);
		if (size == 0)
			freetnu_pci_sleep(g->bus, g->dev, g->fn);
	}
	ksem_up(&g->lock);
}
static void gpu_idle_timer(void *arg) { struct gpu *g = arg; kqueue_put(&nvk_queue, &g->idle_work, gpu_idle, g); }

/* It goes off when nobody has wanted it for a while: a start takes long, and
 * programs open it and close it again just to look. */
static void
gpu_put(struct gpu *g)
{
	if (--g->usage == 0)
		ktimer_set(&g->idle, gpu_idle_timer, g, 10 * 1000000ull);
}

/*
 * The machine goes to sleep (on: it woke up). A GPU that nobody has open is
 * stopped. One that is in use puts its state away, as before a suspend to
 * RAM: the supply may go. What programs had in its memory is lost, as with
 * NVIDIA's own setup unless it is told to keep it.
 */
static int
power(int on)
{
	struct gpu *g;
	int bad = 0;

	for (g = gpus; g != NULL; g = g->next) {
		nv_state_t *nv = &g->nv;

		ksem_down(&g->lock);
		if (!on) {
			ktimer_cancel(&g->idle);
			if (g->usage == 0)
				gpu_stop(g);
			if (nv->flags & NV_FLAG_INITIALIZED) {
				NV_STATUS s;

				if (modeset != NULL && modeset->suspend != NULL)
					modeset->suspend(nv->gpu_id);
				s = RM(rm_power_management, nv, NV_PM_ACTION_STANDBY);
				if (s != NV_OK) {
					nvk_log("nvidia: GPU %d cannot be suspended (%#x)\n", g->minor, s);
					if (modeset != NULL && modeset->resume != NULL)
						modeset->resume(nv->gpu_id);
					bad++;
					ksem_up(&g->lock);
					continue;
				}
				nv->flags |= NV_FLAG_SUSPENDED;
			}
			freetnu_pci_sleep(g->bus, g->dev, g->fn);
		} else if (nv->flags & NV_FLAG_SUSPENDED) {
			if (freetnu_pci_wake(g->bus, g->dev, g->fn) != 0)
				bad++;
			freetnu_pci_write(g->bus, g->dev, g->fn, 4, (freetnu_pci_read(g->bus, g->dev, g->fn, 4) & 0xffff) | 6);
			nv->flags &= ~NV_FLAG_SUSPENDED;
			if (RM(rm_power_management, nv, NV_PM_ACTION_RESUME) != NV_OK)
				bad++;
			if (modeset != NULL && modeset->resume != NULL)
				modeset->resume(nv->gpu_id);
		}
		ksem_up(&g->lock);
	}
	return bad;
}

/* for nvidia-modeset and for descriptors with GPUs attached */
static int
open_gpu(NvU32 id, struct nvidia_stack_s *sp, NvBool reset_aware)
{
	struct gpu *g = find_id(id);
	int rc;

	if (g == NULL)
		return -E_NODEV;
	ksem_down(&g->lock);
	rc = gpu_get(g);
	if (rc == 0 && !reset_aware)
		RM(rm_set_external_kernel_client_count, &g->nv, NV_TRUE);
	ksem_up(&g->lock);
	return rc;
}
static void
close_gpu(NvU32 id, struct nvidia_stack_s *sp, NvBool reset_aware)
{
	struct gpu *g = find_id(id);

	if (g == NULL)
		return;
	ksem_down(&g->lock);
	if (!reset_aware)
		RM(rm_set_external_kernel_client_count, &g->nv, NV_FALSE);
	gpu_put(g);
	ksem_up(&g->lock);
}

static void
gpu_info(nv_gpu_info_t *i, struct gpu *g)
{
	memset(i, 0, sizeof(*i));
	i->gpu_id = g->nv.gpu_id;
	i->pci_info.domain = 0;
	i->pci_info.bus = g->bus;
	i->pci_info.slot = g->dev;
	i->pci_info.function = g->fn;
	i->os_device_ptr = g;
}
static NvU32
enumerate_gpus(nv_gpu_info_t *i)
{
	struct gpu *g;
	NvU32 n = 0;

	for (g = gpus; g != NULL && n < NV_MAX_GPUS; g = g->next)
		gpu_info(&i[n++], g);
	return n;
}
static int
stack_get(struct nvidia_stack_s **sp)
{
	*sp = nvk_stack();
#ifdef FREETNU_CLOSED_RM
	if (*sp == NULL)
		return -E_NOMEM;
#endif
	return 0;
}
static void stack_put(struct nvidia_stack_s *sp) { nvk_stack_done(&sp); }
static int set_modeset(const nvidia_modeset_callbacks_t *cb) { if (modeset != NULL && cb != NULL) return -E_INVAL; modeset = cb; return 0; }
static void modeset_op(struct nvidia_stack_s *sp, void *op) { rm_kernel_rmapi_op(sp, op); }

__attribute__((visibility("default"))) NV_STATUS
nvidia_get_rm_ops(nvidia_modeset_rm_ops_t *ops)
{
	if (strcmp(ops->version_string, NV_VERSION_STRING) != 0) {
		ops->version_string = NV_VERSION_STRING;
		return NV_ERR_GENERIC;
	}
	ops->system_info.allow_write_combining = NV_TRUE;
	ops->alloc_stack = stack_get;
	ops->free_stack = stack_put;
	ops->enumerate_gpus = enumerate_gpus;
	ops->open_gpu = open_gpu;
	ops->close_gpu = close_gpu;
	ops->op = modeset_op;
	ops->set_callbacks = set_modeset;
	return NV_OK;
}

/* ------------------------------------------------------------ the device files */

static int
file_open(int minor, int flags, void **out)
{
	struct file *f;
	struct gpu *g;

	if ((f = nvk_alloc(sizeof(*f))) == NULL)
		return -E_NOMEM;
	f->va_lock.count = 1;
	f->owner_pid = freetnu_curpid();
	f->owner_euid = freetnu_nv_euid();
	if (minor == NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE) {
		ctl.nv.flags |= NV_FLAG_INITIALIZED | NV_FLAG_CONTROL;
		ctl.usage++;
		f->gpu = &ctl;
		*out = f;
		return 0;
	}
	for (g = gpus; g != NULL && g->minor != minor; g = g->next)
		;
	if (g == NULL) {
		nvk_free(f);
		return -E_NODEV;
	}
	ksem_down(&g->lock);
	f->open_rc = gpu_get(g);
	f->open_status = f->open_rc == 0 ? NV_OK : RM(rm_get_adapter_status_external, &g->nv);
	if (f->open_rc == 0)
		f->gpu = g;
	ksem_up(&g->lock);
	/* a failed start is an open that works, whose first ioctl (WAIT_OPEN_COMPLETE)
	 * tells why, when the caller asked for that; otherwise it is an error */
	if (f->open_rc != 0 && !(flags & 04000)) {
		int rc = f->open_rc;
		nvk_free(f);
		return rc;
	}
	*out = f;
	return 0;
}

static void
detach_gpus(struct file *f, size_t n)
{
	while (n-- > 0)
		if (f->attached[n] != 0)
			close_gpu(f->attached[n], NULL, NV_FALSE);
	nvk_free(f->attached);
	f->attached = NULL;
	f->nattached = 0;
}

static void
file_close(void *p)
{
	struct file *f = p;
	struct gpu *g = f->gpu;
	struct event *v;

	if (g != NULL) {
		nv_close_ctx_push(f->owner_pid, f->owner_euid);
		RM(rm_cleanup_file_private, &g->nv, &f->nvfp);
		nv_close_ctx_pop();
		if (g == &ctl) {
			if (--ctl.usage == 0)
				ctl.nv.flags &= ~NV_FLAG_INITIALIZED;
			detach_gpus(f, f->nattached);
		} else {
			ksem_down(&g->lock);
			gpu_put(g);
			ksem_up(&g->lock);
		}
	}
	while ((v = f->head) != NULL) {
		f->head = v->next;
		nvk_free(v);
	}
	nvk_free(f);
}

static int
file_poll(void *p)
{
	struct file *f = p;
	int ready = f->head != NULL || f->pending;

	/* an event without data is reported once */
	f->pending = 0;
	return f->gpu == NULL ? 8 : ready ? 1 | 2 : 0;	/* POLLERR; POLLIN | POLLPRI */
}

static int
card_info(nv_ioctl_card_info_t *c, size_t n)
{
	struct gpu *g;
	size_t i = 0, have = 0;

	memset(c, 0, n * sizeof(*c));
	for (g = gpus; g != NULL; g = g->next)
		have++;
	if (n < have)
		return -E_INVAL;
	for (g = gpus; g != NULL; g = g->next, i++) {
		c[i].valid = NV_TRUE;
		c[i].pci_info.bus = g->bus;
		c[i].pci_info.slot = g->dev;
		c[i].pci_info.vendor_id = g->nv.pci_info.vendor_id;
		c[i].pci_info.device_id = g->nv.pci_info.device_id;
		c[i].gpu_id = g->nv.gpu_id;
		c[i].interrupt_line = g->nv.interrupt_line;
		c[i].reg_address = g->nv.regs->cpu_address;
		c[i].reg_size = g->nv.regs->size;
		c[i].fb_address = g->nv.fb->cpu_address;
		c[i].fb_size = g->nv.fb->size;
		c[i].minor_number = g->minor;
	}
	return 0;
}

/* the size of an ioctl's argument is part of the interface */
static int
check_size(uint32_t cmd, size_t size)
{
	static const struct { uint8_t cmd, array; uint16_t size; } known[] = {
		{ NV_ESC_CHECK_VERSION_STR, 0, sizeof(nv_ioctl_rm_api_version_t) },
		{ NV_ESC_IOCTL_XFER_CMD, 0, sizeof(nv_ioctl_xfer_t) },
		{ NV_ESC_ATTACH_GPUS_TO_FD, 1, sizeof(NvU32) },
		{ NV_ESC_CARD_INFO, 1, sizeof(nv_ioctl_card_info_t) },
		{ NV_ESC_QUERY_DEVICE_INTR, 0, sizeof(nv_ioctl_query_device_intr_t) },
		{ NV_ESC_SYS_PARAMS, 0, sizeof(nv_ioctl_sys_params_t) },
		{ NV_ESC_EXPORT_TO_DMABUF_FD, 0, sizeof(nv_ioctl_export_to_dma_buf_fd_t) },
		{ NV_ESC_WAIT_OPEN_COMPLETE, 0, sizeof(nv_ioctl_wait_open_complete_t) },
	};
	NV_STATUS s = RM(rm_validate_ioctls, cmd, size);
	size_t i;

	if (s != NV_ERR_INVALID_COMMAND)
		return s == NV_OK;
	for (i = 0; i < sizeof(known) / sizeof(known[0]); i++)
		if (known[i].cmd == cmd)
			return known[i].array ? size != 0 && size % known[i].size == 0 : size == known[i].size;
	return 0;
}

static int
do_ioctl(struct file *f, uint32_t cmd, void *arg, size_t size)
{
	struct gpu *g = f->gpu;
	nv_state_t *nv;
	size_t i;

	if (cmd == NV_ESC_WAIT_OPEN_COMPLETE) {
		nv_ioctl_wait_open_complete_t *w = arg;

		w->rc = f->open_rc;
		w->adapterStatus = f->open_status;
		return 0;
	}
	if (g == NULL)
		return -E_IO;
	nv = &g->nv;
	switch (cmd) {
	case NV_ESC_CARD_INFO:
		return g == &ctl ? card_info(arg, size / sizeof(nv_ioctl_card_info_t)) : -E_INVAL;
	case NV_ESC_CHECK_VERSION_STR:
		return g == &ctl && RM(rm_perform_version_check, arg, size) == NV_OK ? 0 : -E_INVAL;
	case NV_ESC_SYS_PARAMS:
		if (g != &ctl)
			return -E_INVAL;
		if (memblock_size == 0)
			memblock_size = ((nv_ioctl_sys_params_t *)arg)->memblock_size;
		return memblock_size == ((nv_ioctl_sys_params_t *)arg)->memblock_size ? 0 : -E_BUSY;
	case NV_ESC_ATTACH_GPUS_TO_FD:
		if (g != &ctl || f->attached != NULL)
			return -E_INVAL;
		if ((f->attached = nvk_alloc(size)) == NULL)
			return -E_NOMEM;
		memcpy(f->attached, arg, size);
		f->nattached = size / sizeof(NvU32);
		for (i = 0; i < f->nattached; i++)
			if (f->attached[i] != 0 && open_gpu(f->attached[i], NULL, NV_FALSE) != 0) {
				detach_gpus(f, i);
				return -E_INVAL;
			}
		return 0;
	case NV_ESC_QUERY_DEVICE_INTR:
		if (g == &ctl || nv->regs->map == NULL)
			return -E_INVAL;
		((nv_ioctl_query_device_intr_t *)arg)->intrStatus = nv->regs->map[NV_RM_DEVICE_INTR_ADDRESS >> 2];
		((nv_ioctl_query_device_intr_t *)arg)->status = NV_OK;
		return 0;
	case NV_ESC_EXPORT_TO_DMABUF_FD:
		((nv_ioctl_export_to_dma_buf_fd_t *)arg)->status = NV_ERR_NOT_SUPPORTED;
		return 0;
	default:
		return RM(rm_ioctl, nv, &f->nvfp, cmd, arg, size) == NV_OK ? 0 : -E_INVAL;
	}
}

static int
file_ioctl(void *p, uint32_t req, uint64_t uarg)
{
	uint32_t cmd = req & 0xff, size = req >> 16 & 0x3fff;
	nv_ioctl_xfer_t x;
	void *arg;
	int rc;

	if (!check_size(cmd, size))
		return -E_INVAL;
	if (cmd == NV_ESC_IOCTL_XFER_CMD) {
		if (freetnu_copyin(uarg, &x, sizeof(x)))
			return -E_FAULT;
		cmd = x.cmd;
		size = x.size;
		uarg = (uint64_t)x.ptr;
		if (cmd > 0xff || size > NV_ABSOLUTE_MAX_IOCTL_SIZE || !check_size(cmd, size))
			return -E_INVAL;
	}
	if ((arg = nvk_alloc(size)) == NULL)
		return -E_NOMEM;
	if (freetnu_copyin(uarg, arg, size)) {
		nvk_free(arg);
		return -E_FAULT;
	}
	rc = do_ioctl(p, cmd, arg, size);
	if (freetnu_copyout(arg, uarg, size))
		rc = -E_FAULT;
	nvk_free(arg);
	return rc;
}

/*
 * What is mapped was decided by an ioctl before (NvRmMapMemory), which left
 * the description with the descriptor: registers and video memory for a
 * GPU's file, system memory for /dev/nvidiactl.
 */
static int
file_map(void *p, uint64_t off, uint64_t len, int prot, void *ranges, struct nv_map *out)
{
	struct file *f = p;
	struct gpu *g = f->gpu;
	nv_alloc_mapping_context_t *c;
	int rc = -E_INVAL;
	struct mem *m;
	uint64_t i;

	if (g == NULL)
		return -E_IO;
	if (f->nvfp.handles != NULL || off != 0)
		return -E_INVAL;
	ksem_down(&f->va_lock);
	if (f->maps == NULL)
		goto out;
	c = &f->maps->context;
	out->write = (c->prot & NV_PROTECT_WRITEABLE) != 0;
	out->object = NULL;
	if (g != &ctl) {
		if (len != memareaSize(c->memArea)) {
			rc = -E_NXIO;
			goto out;
		}
		out->cache = cache_of(c->caching);
		for (i = 0; i < c->memArea.numRanges; i++)
			freetnu_nv_range(ranges, c->memArea.pRanges[i].start, c->memArea.pRanges[i].size);
		g->revoked = 0;
	} else {
		m = c->alloc;
		if (m == NULL || c->page_index > m->n || len >> 12 > m->n - c->page_index)
			goto out;
		out->cache = m->user ? CACHE_WB : cache_of(m->cache);
		for (i = 0; i < len >> 12; i++)
			freetnu_nv_range(ranges, m->pa[c->page_index + i], 4096);
		if (!m->peer_io && m->chunk != 0) {
			m->usage++;
			out->object = m;
		}
	}
	rc = 0;
out:
	ksem_up(&f->va_lock);
	return rc;
}

static void
file_unmap(void *object)
{
	struct mem *m = object;

	if (m != NULL && --m->usage == 0)
		mem_free(m);
}

static const struct nv_file_ops file_ops = { file_open, file_close, file_ioctl, file_poll, file_map, file_unmap };

/* mappings are only taken away to let a GPU sleep while programs have it
 * open, which is not done here */
NV_STATUS nv_revoke_gpu_mappings(nv_state_t *nv) { return NV_ERR_NOT_SUPPORTED; }
void nv_acquire_mmap_lock(nv_state_t *nv) { ksem_down(&GPU(nv)->map_lock); }
void nv_release_mmap_lock(nv_state_t *nv) { ksem_up(&GPU(nv)->map_lock); }
NvBool nv_get_all_mappings_revoked_locked(nv_state_t *nv) { return GPU(nv)->revoked; }
void nv_set_safe_to_mmap_locked(nv_state_t *nv, NvBool safe) { GPU(nv)->safe_to_map = safe; }

/* ------------------------------------------------------------ finding the hardware */

static void
read_bars(struct gpu *g)
{
	nv_state_t *nv = &g->nv;
	uint32_t lo, hi, cmd = freetnu_pci_read(g->bus, g->dev, g->fn, 4);
	uint64_t base, size;
	int r, i, j = 0;

	/* no decoding while the sizes are asked for */
	freetnu_pci_write(g->bus, g->dev, g->fn, 4, (cmd & 0xffff) & ~7);
	for (r = 0x10; r < 0x28 && j < NV_GPU_NUM_BARS; r += 4) {
		i = r;
		lo = freetnu_pci_read(g->bus, g->dev, g->fn, r);
		if (lo & 1)
			continue;
		base = lo & ~15u;
		freetnu_pci_write(g->bus, g->dev, g->fn, r, 0xffffffff);
		size = freetnu_pci_read(g->bus, g->dev, g->fn, r) & ~15u;
		freetnu_pci_write(g->bus, g->dev, g->fn, r, lo);
		if ((lo & 6) == 4) {
			r += 4;
			hi = freetnu_pci_read(g->bus, g->dev, g->fn, r);
			base |= (uint64_t)hi << 32;
			freetnu_pci_write(g->bus, g->dev, g->fn, r, 0xffffffff);
			size |= (uint64_t)freetnu_pci_read(g->bus, g->dev, g->fn, r) << 32;
			freetnu_pci_write(g->bus, g->dev, g->fn, r, hi);
		} else if (size != 0)
			size |= 0xffffffff00000000ull;
		if (size == 0 || base == 0)
			continue;
		nv->bars[j].offset = i;
		nv->bars[j].cpu_address = base;
		nv->bars[j].size = ~size + 1;
		j++;
	}
	/* memory and bus mastering on, the line interrupt off until it is used */
	freetnu_pci_write(g->bus, g->dev, g->fn, 4, (cmd & 0xffff) | 6);
	nv->regs = &nv->bars[NV_GPU_BAR_INDEX_REGS];
	nv->fb = &nv->bars[NV_GPU_BAR_INDEX_FB];
}

static int
attach(int bus, int dev, int fn)
{
	static int minors;
	uint32_t id = freetnu_pci_read(bus, dev, fn, 0), class, sub;
	const char *name;
	struct gpu *g, **p;
	nv_state_t *nv;

	if ((id & 0xffff) != 0x10de)
		return 0;
	class = freetnu_pci_read(bus, dev, fn, 8);
	sub = freetnu_pci_read(bus, dev, fn, 0x2c);
	if (class >> 24 != 3)
		return 0;
	if (!rm_is_supported_pci_device(class >> 24, class >> 16, id, id >> 16, sub, sub >> 16, NV_FALSE)) {
		nvk_log("nvidia: %02x:%02x.%d (10de:%04x) is older than this driver supports\n", bus, dev, fn, id >> 16);
		return 0;
	}
	if ((g = nvk_alloc(sizeof(*g) + sizeof(*g->dma))) == NULL)
		return 0;
	nv = &g->nv;
	g->dma = (struct nv_dma_device *)(g + 1);
	g->dma->gpu = g;
	g->bus = bus; g->dev = dev; g->fn = fn;
	g->lock.count = g->map_lock.count = 1;
	g->safe_to_map = g->revoked = 1;
	/* the kernel or the firmware may have put it to sleep, with its port */
	if (freetnu_pci_wake(bus, dev, fn) != 0) {
		nvk_log("nvidia: %02x:%02x.%d does not wake up\n", bus, dev, fn);
		goto fail;
	}
	if (!RM(rm_wait_for_bar_firewall, 0, bus, dev, fn, id >> 16, sub >> 16))
		goto fail;
	read_bars(g);
	if (nv->regs->size == 0 || nv->fb->size == 0) {
		nvk_log("nvidia: %02x:%02x.%d has no memory assigned by the firmware\n", bus, dev, fn);
		goto fail;
	}
	memcpy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??", 15);
	nv->pci_info.vendor_id = id;
	nv->pci_info.device_id = id >> 16;
	nv->pci_info.bus = bus;
	nv->pci_info.slot = dev;
	nv->pci_info.function = fn;
	nv->subsystem_vendor = sub;
	nv->subsystem_id = sub >> 16;
	nv->os_state = g;
	nv->dma_dev = nv->niso_dma_dev = g->dma;
	nv->handle = os_pci_init_handle(0, bus, dev, fn, NULL, NULL);
	nv->interrupt_line = freetnu_pci_read(bus, dev, fn, 0x3c) & 0xff;
	nv->cpu_numa_node_id = -1;
	if (!RM(rm_init_event_locks, nv))
		goto fail;
	if (RM(rm_is_supported_device, nv) != NV_OK)
		goto fail_locks;
	if (!RM(rm_init_private_state, nv)) {
		nvk_log("nvidia: rm_init_private_state failed\n");
		goto fail_locks;
	}
	RM(rm_init_dynamic_power_management, nv, NV_FALSE);
	RM(rm_get_gpu_uuid_raw, nv);
	RM(rm_set_rm_firmware_requested, nv);
	g->minor = minors++;
	for (p = &gpus; *p != NULL; p = &(*p)->next)
		;
	*p = g;
	RM(rm_notify_gpu_addition, nv);
	RM(rm_enable_dynamic_power_management, nv);
	name = rm_get_device_name(id >> 16, sub, sub >> 16);
	nvk_log("nvidia: GPU %d at %02x:%02x.%d: %s, registers %#llx (%llu MiB), memory window %#llx (%llu MiB)\n",
	    g->minor, bus, dev, fn, name != NULL ? name : "NVIDIA GPU", (unsigned long long)nv->regs->cpu_address, (unsigned long long)nv->regs->size >> 20,
	    (unsigned long long)nv->fb->cpu_address, (unsigned long long)nv->fb->size >> 20);
	freetnu_nv_device(g->minor, bus, dev, fn, name != NULL ? name : "NVIDIA GPU");
	if (modeset != NULL && modeset->probe != NULL) {
		nv_gpu_info_t info;

		gpu_info(&info, g);
		modeset->probe(&info);
	}
	/* until a program opens it, it sleeps */
	ktimer_set(&g->idle, gpu_idle_timer, g, 10 * 1000000ull);
	return 1;
fail_locks:
	RM(rm_destroy_event_locks, nv);
fail:
	nvk_free(g);
	return 0;
}

int
nv_attach_all(void)
{
	int bus, dev, fn, n = 0, multi;

	for (bus = freetnu_pci_next_bus(-1); bus >= 0; bus = freetnu_pci_next_bus(bus))
		for (dev = 0; dev < 32; dev++) {
			if ((freetnu_pci_read(bus, dev, 0, 0) & 0xffff) == 0xffff)
				continue;
			multi = freetnu_pci_read(bus, dev, 0, 0x0c) >> 23 & 1;
			for (fn = 0; fn < (multi ? 8 : 1); fn++)
				n += attach(bus, dev, fn);
		}
	return n;
}

__attribute__((visibility("default"))) int
kmod_init(void)
{
	kqueue_start(&nvk_queue, "nvidia queue");
	ktimer_start();
	ctl.nv.os_state = &ctl;
	ctl.lock.count = ctl.map_lock.count = 1;
	ctl.minor = NV_MINOR_DEVICE_NUMBER_CONTROL_DEVICE;
	nvk_registry_defaults();
	if (!RM0(rm_init_rm)) {
		nvk_log("nvidia: the resource manager did not start\n");
		return 5;
	}
	if (!RM(rm_init_event_locks, &ctl.nv))
		return 12;
	if (nv_attach_all() == 0) {
		nvk_log("nvidia: no GPU that this driver supports\n");
		return 6;
	}
	freetnu_nv_register(NV_FILES_GPU, &file_ops);
	freetnu_nv_on_power(power);
	return 0;
}

/* ------------------------------------------------------------ firmware */

struct firmware { unsigned char *data; size_t size; };

NvBool nv_is_rm_firmware_active(nv_state_t *nv) { return NV_FALSE; }
const void *
nv_get_firmware(nv_state_t *nv, nv_firmware_type_t type, nv_firmware_chip_family_t family, const void **buf, NvU32 *size)
{
	const char *name = nv_firmware_for_chip_family(type, family);
	struct firmware *f = nvk_alloc(sizeof(*f));

	if (f == NULL)
		return NULL;
	if (freetnu_firmware(name, &f->data, &f->size) != 0) {
		nvk_log("nvidia: /lib/firmware/%s is missing (package nvidia-firmware)\n", name);
		nvk_free(f);
		return NULL;
	}
	*buf = f->data;
	*size = f->size;
	return f;
}
void
nv_put_firmware(const void *h)
{
	struct firmware *f = (struct firmware *)h;

	if (f == NULL)
		return;
	freetnu_free(f->data, f->size, 16);
	nvk_free(f);
}

/* ------------------------------------------------------------ the display of the firmware */

void
nv_get_screen_info(nv_state_t *nv, NvU64 *pa, NvU32 *w, NvU32 *h, NvU32 *depth, NvU32 *pitch, NvU64 *size)
{
	uint64_t a;

	*pa = *size = 0;
	*w = *h = *depth = *pitch = 0;
	if (!freetnu_nv_console(&a, w, h, depth, pitch) || !NV_IS_CONSOLE_MAPPED(nv, a)) {
		*w = *h = *depth = *pitch = 0;
		return;
	}
	*pa = a;
	*size = (NvU64)*h * *pitch;
}

/* ------------------------------------------------------------ ACPI: what the laptop's maker knows about the GPU */

static int
acpi(nv_state_t *nv, const char *method, const struct acpi_call *c, void *out, size_t room)
{
	struct gpu *g = nv != NULL ? GPU(nv) : gpus;

	/* methods wait and take locks */
	if (g == NULL || !freetnu_can_sleep())
		return -1;
	return freetnu_acpi_call(g->bus, g->dev, g->fn, method, c, out, room > 0x7fffffff ? 0x7fffffff : room);
}

/* NVIF and WMMX are of the time before the GPUs this driver knows */
void nv_acpi_methods_init(NvU32 *found) { *found = 0; }
void nv_acpi_methods_uninit(void) { }
NV_STATUS nv_acpi_method(NvU32 c, NvU32 f, NvU32 s, void *in, NvU16 is, NvU32 *st, void *out, NvU16 *os) { return NV_ERR_NOT_SUPPORTED; }

static NV_STATUS
dsm(nv_state_t *nv, const char *method, struct acpi_call *c, NvU32 *st, void *out, NvU16 *os)
{
	int n = acpi(nv, method, c, out, *os);

	if (n == -28)	/* ENOSPC */
		return NV_ERR_BUFFER_TOO_SMALL;
	if (n < 0)
		return n == -2 ? NV_ERR_NOT_SUPPORTED : NV_ERR_OPERATING_SYSTEM;
	*os = n;
	if (st != NULL && n >= 4)
		memcpy(st, out, 4);
	return NV_OK;
}

NV_STATUS
nv_acpi_dsm_method(nv_state_t *nv, NvU8 *guid, NvU32 rev, NvBool nvpcf, NvU32 f, void *in, NvU16 is, NvU32 *st, void *out, NvU16 *os)
{
	struct acpi_call c = { .guid = guid, .ints = { rev, f }, .n = 2, .data = in, .len = is };

	if (in == NULL || out == NULL || os == NULL)
		return NV_ERR_INVALID_ARGUMENT;
	/* the platform controller has a device of its own */
	return dsm(nv, nvpcf ? "\\_SB_.NPCF._DSM" : "_DSM", &c, st, out, os);
}

NV_STATUS
nv_acpi_d3cold_dsm_for_upstream_port(nv_state_t *nv, NvU8 *guid, NvU32 rev, NvU32 f, NvU32 *d)
{
	struct acpi_call c = { .guid = guid, .ints = { rev, f }, .n = 2, .data = (void *)d, .len = 4, .data_is_int = 1, .up = 1 };
	NvU32 v = 0;
	NvU16 n = sizeof(v);
	NV_STATUS s = dsm(nv, "_DSM", &c, NULL, &v, &n);

	if (s == NV_OK)
		*d = v;
	return s;
}

NV_STATUS
nv_acpi_rom_method(nv_state_t *nv, NvU32 *in, NvU32 *out)
{
	struct acpi_call c = { .ints = { in[0], in[1] }, .n = 2 };
	NV_STATUS s = NV_ERR_GENERIC;
	void *b;

	/* some give 4 KiB whatever was asked for */
	if (in[1] > 65536 || (b = nvk_alloc(65536)) == NULL)
		return NV_ERR_INVALID_ARGUMENT;
	if (acpi(nv, "_ROM", &c, b, 65536) >= (int)in[1]) {
		memcpy(out, b, in[1]);
		s = NV_OK;
	}
	nvk_free(b);
	return s;
}

NV_STATUS
nv_acpi_dod_method(nv_state_t *nv, NvU32 *o, NvU32 *size)
{
	struct acpi_call c = { .n = 0 };
	int n = acpi(nv, "_DOD", &c, o, *size);

	if (n < 0)
		return NV_ERR_GENERIC;
	*size = n;
	return NV_OK;
}

/* the panel and the switch between the GPUs are devices below the GPU's */
static int
child(nv_state_t *nv, const char *method, const NvU32 *ids, int n, NvU32 mask, struct acpi_call *c, void *out, size_t room)
{
	int r = -2;

	c->child_mask = mask;
	while (n-- > 0 && r == -2) {
		c->child = *ids++;
		r = acpi(nv, method, c, out, room);
	}
	return r;
}

NV_STATUS
nv_acpi_ddc_method(nv_state_t *nv, void *edid, NvU32 *size, NvBool more)
{
	static const NvU32 panels[] = { 0x110, 0x118, 0x400, 0xa420 };
	struct acpi_call c = { .n = 1 };
	int i, n;

	for (i = more ? 2 : 1; i >= 1; i--) {
		c.ints[0] = i;
		n = child(nv, "_DDC", panels, 4, 0xffff, &c, edid, *size);
		if (n == -28)
			return NV_ERR_BUFFER_TOO_SMALL;
		if (n > 4) {	/* (an integer is an error) */
			*size = n;
			return NV_OK;
		}
	}
	return NV_ERR_GENERIC;
}

NV_STATUS
nv_acpi_mux_method(nv_state_t *nv, NvU32 *o, NvU32 id, const char *name)
{
	struct acpi_call c = { .ints = { *o }, .n = 1 };
	NvU32 v;

	if (strcmp(name, "MXDS") != 0 && strcmp(name, "MXDM") != 0)
		return NV_ERR_NOT_SUPPORTED;
	if (child(nv, name, &id, 1, 0xffffffff, &c, &v, sizeof(v)) != 4)
		return NV_ERR_GENERIC;
	*o = v;
	return NV_OK;
}

NV_STATUS
nv_acpi_get_powersource(NvU32 *ac)
{
	int p = freetnu_power_source();

	if (!(p & 4))
		return NV_ERR_NOT_SUPPORTED;
	*ac = p & 1;
	return NV_OK;
}
NvBool nv_acpi_is_battery_present(void) { return (freetnu_power_source() & 2) != 0; }

/* ------------------------------------------------------------ power management: the GPU stays on while it is open */

NV_STATUS nv_indicate_idle(nv_state_t *nv) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_indicate_not_idle(nv_state_t *nv) { return NV_OK; }
void nv_idle_holdoff(nv_state_t *nv) { }
NvBool nv_dynamic_power_available(nv_state_t *nv) { return NV_FALSE; }
void nv_audio_dynamic_power(nv_state_t *nv) { }
NvBool nv_platform_supports_s0ix(void) { return NV_FALSE; }
NvBool nv_s2idle_pm_configured(void) { return NV_FALSE; }
void nv_allow_runtime_suspend(nv_state_t *nv) { }
void nv_disallow_runtime_suspend(nv_state_t *nv) { }
NvBool nv_is_chassis_notebook(void) { return nv_acpi_is_battery_present(); }

/* ------------------------------------------------------------ hardware that is not here */

NV_STATUS nv_log_error(nv_state_t *nv, NvU32 code, const char *f, va_list ap)
{ nvk_log("nvidia: GPU error (Xid) %u: ", code); os_log_error(f, ap); out_string("\n"); return NV_OK; }
NvBool nv_is_gpu_accessible(nv_state_t *nv) { return NV_TRUE; }
NvBool nv_match_gpu_os_info(nv_state_t *nv, void *i) { return i == (void *)nv; }
void nv_get_updated_emu_seg(NvU32 *a, NvU32 *b) { }
NV_STATUS nv_get_carveout_info(NvU64 *a, NvU64 *b) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_get_device_memory_config(nv_state_t *nv, NvU64 *a, NvU64 *b, NvU64 *c, NvU64 *d, NvU32 *e, NvS32 *f) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_get_egm_info(nv_state_t *nv, NvU64 *a, NvU64 *b, NvS32 *c) { return NV_ERR_NOT_SUPPORTED; }
void nv_p2p_free_platform_data(void *d) { }
NV_STATUS nv_dma_init_sysmem_window_for_fabric_access(nv_state_t *nv, NvU64 a, NvU64 *b, NvU64 *c, NvBool *d) { return NV_ERR_NOT_SUPPORTED; }
void nv_dma_destroy_sysmem_window_for_fabric_access(nv_state_t *nv, NvU64 a, NvU64 b) { }
NvBool nv_grdma_pci_topology_supported(nv_state_t *nv, nv_dma_device_t *d) { return NV_FALSE; }
void *nv_i2c_add_adapter(nv_state_t *nv, NvU32 port) { return NULL; }
void nv_i2c_del_adapter(nv_state_t *nv, void *a) { }
void nv_control_soc_irqs(nv_state_t *nv, NvBool on) { }
NV_STATUS nv_get_current_irq_priv_data(nv_state_t *nv, NvU32 *p) { return NV_ERR_NOT_SUPPORTED; }
nv_soc_irq_type_t nv_get_current_irq_type(nv_state_t *nv) { return NV_SOC_IRQ_INVALID_TYPE; }
NV_STATUS nv_acquire_fabric_mgmt_cap(int fd, int *d) { return NV_ERR_NOT_SUPPORTED; }
void nv_flush_coherent_cpu_cache_range(nv_state_t *nv, NvU64 va, NvU64 size) { }
void nv_get_disp_smmu_stream_ids(nv_state_t *nv, NvU32 *a, NvU32 *b) { *a = *b = 0; }
NV_STATUS nv_get_syncpoint_aperture(NvU32 a, NvU64 *b, NvU64 *c, NvU32 *d) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_emit_tracepoint_gpu_op_event(nv_state_t *nv, const nv_gpu_op_event_t *e) { return NV_OK; }
NV_STATUS nv_pci_read_gpu_pdi_from_dvsec(nv_state_t *nv, NvU64 *p) { return NV_ERR_NOT_SUPPORTED; }
void nv_pci_cxl_set_caching(nv_state_t *nv, NvBool on) { }
NvBool nv_pci_tegra_pm_init(nv_state_t *nv) { return NV_FALSE; }
void nv_pci_tegra_pm_deinit(nv_state_t *nv) { }
NV_STATUS nv_imp_get_import_data(TEGRA_IMP_IMPORT_DATA *d) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_imp_get_uefi_data(nv_state_t *nv, NvU32 *a, NvU32 *b) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_imp_icc_set_bw(nv_state_t *nv, NvU32 a, NvU32 b) { return NV_ERR_NOT_SUPPORTED; }
NvU32 nv_tegra_get_rm_interface_type(NvU32 c) { return 0; }
NV_STATUS nv_tegra_dce_register_ipc_client(NvU32 a, void *b, nvTegraDceClientIpcCallback c, NvU32 *d) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_tegra_dce_client_ipc_send_recv(NvU32 a, void *b, NvU32 c) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_tegra_dce_unregister_ipc_client(NvU32 a) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_enable_clk(nv_state_t *nv, TEGRASOC_WHICH_CLK c) { return NV_ERR_NOT_SUPPORTED; }
void nv_disable_clk(nv_state_t *nv, TEGRASOC_WHICH_CLK c) { }
NV_STATUS nv_get_max_freq(nv_state_t *nv, TEGRASOC_WHICH_CLK c, NvU32 *f) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_set_freq(nv_state_t *nv, TEGRASOC_WHICH_CLK c, NvU32 f) { return NV_ERR_NOT_SUPPORTED; }

/* CUDA's unified memory (nvidia-uvm) is not here */
void nv_schedule_uvm_isr(nv_state_t *nv) { }
NV_STATUS nv_schedule_uvm_drain_p2p(NvU8 *u) { return NV_ERR_NOT_SUPPORTED; }
void nv_schedule_uvm_resume_p2p(NvU8 *u) { }
NV_STATUS nv_uvm_suspend(void) { return NV_OK; }
NV_STATUS nv_uvm_resume(void) { return NV_OK; }

/* the switches of servers: only the locks of their library are used */
void *nvlink_malloc(NvLength n) { return nvk_alloc(n); }
void nvlink_free(void *p) { nvk_free(p); }
void *nvlink_memset(void *d, int v, NvLength n) { return memset(d, v, n); }
void *nvlink_memcpy(void *d, const void *s, NvLength n) { return memcpy(d, s, n); }
void nvlink_assert(int ok) { }
void nvlink_sleep(unsigned int ms) { os_delay(ms); }
void nvlink_acquireLock(void *l) { ksem_down(l); }
void nvlink_releaseLock(void *l) { ksem_up(l); }
