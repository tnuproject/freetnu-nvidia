/*
 * What the FreeTNU kernel gives NVIDIA's driver, and the types the files in
 * this directory share. SPDX-License-Identifier: MIT
 *
 * The rules of the kernel this is written for (kernel/src/kthread.rs):
 * kernel code runs with interrupts off and holds the kernel lock, and leaves
 * the processor only where it sleeps or yields. So a list or a counter that
 * is changed without sleeping in between needs no lock of its own, also
 * against interrupt handlers; a spin lock is nothing but a promise not to
 * sleep.
 */
#ifndef FREETNU_NVIDIA_KERN_H
#define FREETNU_NVIDIA_KERN_H

#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

/* kernel/src/compat/bsd.rs, gfx.rs */
void	freetnu_log(const char *, size_t);
void	freetnu_panic(const char *) __attribute__((noreturn));
void	*freetnu_alloc(size_t size, size_t align);
void	freetnu_free(void *, size_t size, size_t align);
uint64_t freetnu_vtophys(const void *);
void	*freetnu_phystov(uint64_t);
void	*freetnu_map_device(uint64_t pa, uint64_t size, int wc);
int	freetnu_copyin(uint64_t uaddr, void *kaddr, size_t);
int	freetnu_copyout(const void *kaddr, uint64_t uaddr, size_t);
#define CACHE_WB 0
#define CACHE_WC 1
#define CACHE_UC 2
uint64_t freetnu_kva_alloc(size_t pages);
void	freetnu_kva_free(uint64_t va, size_t pages);
int	freetnu_kva_map(uint64_t va, uint64_t pa, int write, int cache);
int	freetnu_kva_map_range(uint64_t va, uint64_t pa, size_t pages, int write, int cache);
uint64_t freetnu_contig_alloc(size_t pages, size_t align_pages, uint64_t high);
int	freetnu_contig_free(uint64_t pa, size_t pages);
uint64_t freetnu_uptime_us(void);
uint64_t freetnu_time_us(void);
void	freetnu_delay(uint32_t us);
void	freetnu_random(void *, size_t);
uint32_t freetnu_curpid(void);
void	freetnu_curname(char *, size_t);
int	freetnu_cpu(void);
int	freetnu_can_sleep(void);
int	freetnu_in_interrupt(void);
/* 0 woken, 1 timed out, 2 a signal came (only with intr) */
int	freetnu_ksleep(const volatile void *chan, uint64_t timeout_ms, int intr);
int	freetnu_ksleep_seq(const volatile void *chan, const volatile uint64_t *seq,
	    uint64_t expected, uint64_t timeout_ms, int intr);
void	freetnu_kwakeup(const volatile void *chan, int one);
void	freetnu_yield(void);
void	freetnu_kthread_spawn(void (*)(void *), void *, const char *name);
uint32_t freetnu_pci_read(int bus, int dev, int func, int reg);
void	freetnu_pci_write(int bus, int dev, int func, int reg, uint32_t);
int	freetnu_pci_next_bus(int after);
/* kernel/src/drivers/pcipower.rs */
int	freetnu_pci_wake(int bus, int dev, int func);	/* 0: it answers, in D0 */
void	freetnu_pci_sleep(int bus, int dev, int func);	/* until the next wake */
int	freetnu_pci_reset(int bus, int dev, int func);	/* 1: function-level reset done */
struct acpi_call {		/* the arguments, in this order */
	const uint8_t *guid;	/* 16 bytes, or NULL */
	uint32_t ints[3];
	int	n;		/* how many of them */
	const uint8_t *data;	/* a buffer, or NULL */
	int	len;
	int	data_is_int;	/* 4 bytes, given as a number */
	int	up;		/* ask the port above instead */
	uint32_t child, child_mask;	/* mask: the device below with this _ADR */
};
/* the length of the result, -2 there is no such method, -5 it failed, -28 no room */
int	freetnu_acpi_call(int bus, int dev, int func, const char *method,
	    const struct acpi_call *, void *out, int room);
uint64_t freetnu_acpi_rsdp(void);
int	freetnu_power_source(void);	/* 1 on the mains, 2 has a battery, 4 known */
uint32_t freetnu_intr_caps(int bus, int dev, int func);
uint64_t freetnu_intr_establish(int bus, int dev, int func, int kind, int entry,
	    int (*)(void *), void *, const char *name);
void	freetnu_intr_disestablish(uint64_t);
int	freetnu_option(const char *);
int	freetnu_firmware(const char *name, unsigned char **, size_t *);

/* kernel/src/compat/nvidia.rs */
struct nv_map {			/* what a program maps: filled by map() */
	void	*object;	/* given to unmap() when the last mapping is gone */
	int	cache;
	int	write;
};
struct nv_file_ops {		/* results: 0 or a negative Linux errno */
	int	(*open)(int minor, int flags, void **file);
	void	(*close)(void *file);
	int	(*ioctl)(void *file, uint32_t cmd, uint64_t arg);
	int	(*poll)(void *file);
	int	(*map)(void *file, uint64_t off, uint64_t len, int prot,
		    void *ranges, struct nv_map *);
	void	(*unmap)(void *object);
};
#define NV_FILES_GPU		0	/* /dev/nvidiactl, /dev/nvidiaN */
#define NV_FILES_MODESET	1	/* /dev/nvidia-modeset */
void	freetnu_nv_register(int kind, const struct nv_file_ops *);
/* called when the machine goes to sleep (0) and when it woke up (1), by a
 * thread that may sleep; 0: all went well */
void	freetnu_nv_on_power(int (*)(int on));
/* /dev/nvidiaN exists; pci: "0000:01:00.0" */
void	freetnu_nv_device(int minor, int bus, int dev, int func, const char *name);
/* why the GPU did not start (NULL: it did) */
void	freetnu_nv_failed(int minor, const char *why);
void	freetnu_nv_range(void *ranges, uint64_t pa, uint64_t size);
/* the open file behind a descriptor of the caller, and its minor number */
void	*freetnu_nv_file_get(int fd, int *minor, void **hold);
void	freetnu_nv_file_put(void *hold);
void	freetnu_nv_tell(const void *file);	/* who polls it looks again */
int	freetnu_nv_user_page(uint64_t va, int write, uint64_t *pa);	/* pinned */
void	freetnu_nv_user_unpin(uint64_t pa);
uint64_t freetnu_nv_user_device_page(uint64_t va);	/* a mapped BAR page, or 0 */
int	freetnu_nv_console(uint64_t *pa, uint32_t *w, uint32_t *h, uint32_t *depth, uint32_t *pitch);
uint32_t freetnu_nv_euid(void);
int	freetnu_nv_capable(int cap);
int	freetnu_nv_exiting(void);		/* 1 the task ends, 2 kernel thread */
int	freetnu_nv_ncpu(void);
void	freetnu_nv_memory(uint64_t *total, uint64_t *avail);
void	freetnu_nv_flush_caches(void);
void	freetnu_nv_params(const char *text);	/* /proc/driver/nvidia/params */

/* kernel/compat/bsd */
int	snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));
int	vsnprintf(char *, size_t, const char *, va_list);
/* NVIDIA's code has a memcpy and a memset of its own, which call os_mem_copy
 * and os_mem_set: what those are made of needs other names */
static inline void *
nvk_memcpy(void *d, const void *s, size_t n)
{
	void *r = d;

	__asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) :: "memory");
	return r;
}
static inline void *
nvk_memset(void *d, int v, size_t n)
{
	void *r = d;

	__asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(v) : "memory");
	return r;
}
#define memcpy nvk_memcpy
#define memset nvk_memset
void	*memmove(void *, const void *, size_t);
int	memcmp(const void *, const void *, size_t);
size_t	strlen(const char *);
int	strcmp(const char *, const char *);
int	strncmp(const char *, const char *, size_t);

/* Linux error numbers: what these files return to programs */
#define E_PERM 1
#define E_INTR 4
#define E_IO 5
#define E_NXIO 6
#define E_AGAIN 11
#define E_NOMEM 12
#define E_FAULT 14
#define E_BUSY 16
#define E_NODEV 19
#define E_INVAL 22

/* os.c */
void	*nvk_alloc(size_t);		/* zeroed; NULL when there is none */
void	nvk_free(void *);
void	nvk_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void	nvk_errors_start(void);
void	nvk_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
const char *nvk_errors(void);
void	nv_close_ctx_push(uint32_t pid, uint32_t euid);
void	nv_close_ctx_pop(void);

struct ksem {				/* counting semaphore; 1: a mutex */
	int	count;
	int	waiters;
};
void	ksem_down(struct ksem *);
int	ksem_down_intr(struct ksem *);	/* 0, or -E_INTR */
int	ksem_try(struct ksem *);	/* 1 taken */
void	ksem_up(struct ksem *);

struct kwork {				/* one function to run in a queue */
	struct kwork	*next;
	void		(*fn)(void *);
	void		*arg;
	int		queued;
};
struct kqueue {				/* a thread that runs them in order */
	struct kwork	*head, *tail;
	uint64_t	put, done;	/* how many were queued, were run */
	volatile uint64_t seq;		/* incremented on every wake/stop */
	int		started, stop, unloading;
};
void	kqueue_start(struct kqueue *, const char *name);
int	kqueue_put(struct kqueue *, struct kwork *, void (*)(void *), void *);
void	kqueue_flush(struct kqueue *);
void	kqueue_stop(struct kqueue *);

struct ktimer {				/* runs in a thread of its own */
	struct ktimer	*next;
	void		(*fn)(void *);
	void		*arg;
	uint64_t	at;		/* uptime in us; 0: not set */
};
void	ktimer_set(struct ktimer *, void (*)(void *), void *, uint64_t us);
void	ktimer_cancel(struct ktimer *);	/* waits for a callback that runs */
void	ktimer_start(void);

extern struct kqueue nvk_queue;		/* work that belongs to no device */

/* spdm.c, nv.c, reg.c, modeset.c */
int	nv_attach_all(void);
void	nvk_registry_defaults(void);

/*
 * Calls into the resource manager. The one built from source here runs on
 * the caller's stack. NVIDIA's binary one (closed.c) changes to a stack that
 * it is given, one for each call that is under way.
 */
struct nvidia_stack_s;
#ifdef FREETNU_CLOSED_RM
struct nvidia_stack_s *nvk_stack(void);
void	nvk_stack_done(struct nvidia_stack_s **);
#define RM_SP struct nvidia_stack_s *sp_ __attribute__((cleanup(nvk_stack_done))) = nvk_stack()
#define RM(f, ...) ({ RM_SP; f(sp_, __VA_ARGS__); })
#define RM0(f) ({ RM_SP; f(sp_); })
#else
static inline struct nvidia_stack_s *nvk_stack(void) { return NULL; }
static inline void nvk_stack_done(struct nvidia_stack_s **sp) { }
#define RM(f, ...) f(NULL, __VA_ARGS__)
#define RM0(f) f(NULL)
#endif

#endif
