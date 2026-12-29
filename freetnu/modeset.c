/*
 * What NVIDIA's display driver (src/nvidia-modeset) asks of the system, and
 * the device /dev/nvidia-modeset. SPDX-License-Identifier: MIT
 *
 * One lock (nvkms) is held around everything that enters the driver, as its
 * interface asks for.
 */
#include "kern.h"
#include "nvtypes.h"
#include "nvstatus.h"
#include "nv-gpu-info.h"
#include "nv-modeset-interface.h"
#include "nv-chardev-numbers.h"
#include "nvidia-modeset-os-interface.h"
#include "nvkms.h"
#include "nvkms-ioctl.h"
#include "nvkms-kapi-internal.h"

static nvidia_modeset_rm_ops_t rm = { .version_string = NV_VERSION_STRING };
static struct ksem lock = { 1, 0 };
static struct kqueue queue;
const char *const pNV_KMS_ID = "NVIDIA UNIX Open Kernel Mode Setting Driver for x86_64  " NV_VERSION_STRING "  Release Build  (FreeTNU)";

struct nvkms_per_open {
	void			*data;
	enum NvKmsClientType	type;
	int			available;	/* programs: events wait */
	struct kwork		work;		/* kernel clients: tell them */
	struct NvKmsKapiDevice	*device;
};

/* settings: NVIDIA's defaults */
NvBool nvkms_test_fail_alloc_core_channel(enum NvKmsFailAllocCoreChannelMethod m) { return NV_FALSE; }
enum NvKmsFrlRateForce nvkms_force_frl_rate(void) { return NVKMS_FRL_RATE_FORCE_NONE; }
NvBool nvkms_conceal_vrr_caps(void) { return NV_FALSE; }
NvBool nvkms_enhanced_pcon_support(void) { return NV_FALSE; }
NvBool nvkms_output_rounding_fix(void) { return NV_TRUE; }
NvBool nvkms_disable_hdmi_frl(void) { return NV_FALSE; }
NvBool nvkms_disable_vrr_memclk_switch(void) { return NV_FALSE; }
NvBool nvkms_hdmi_deepcolor(void) { return NV_TRUE; }
NvU32 nvkms_max_output_color_bpc(void) { return 10; }
NvBool nvkms_opportunistic_display_sync(void) { return NV_TRUE; }
enum NvKmsDebugForceColorSpace nvkms_debug_force_color_space(void) { return NVKMS_DEBUG_FORCE_COLOR_SPACE_NONE; }
NvBool nvkms_enable_overlay_layers(void) { return NV_TRUE; }
NvBool nvkms_opportunistic_flip_sync(void) { return NV_TRUE; }
NvBool nvkms_debug_logging(void) { return freetnu_option("nvdebug"); }
void nvkms_extcon_report_hdmi(NvBool on) { }
void nvkms_extcon_report_hdmi_audio(NvBool on) { }

/* memory, time, text */
void *nvkms_alloc(size_t n, NvBool zero) { return nvk_alloc(n); }
void nvkms_free(void *p, size_t n) { nvk_free(p); }
void *nvkms_memset(void *p, NvU8 c, size_t n) { return memset(p, c, n); }
void *nvkms_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
void *nvkms_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
int nvkms_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
size_t nvkms_strlen(const char *s) { return strlen(s); }
int nvkms_strcmp(const char *a, const char *b) { return strcmp(a, b); }
int nvkms_copyin(void *k, NvU64 u, size_t n) { return freetnu_copyin(u, k, n) ? -E_FAULT : 0; }
int nvkms_copyout(NvU64 u, const void *k, size_t n) { return freetnu_copyout(k, u, n) ? -E_FAULT : 0; }
NvU64 nvkms_get_usec(void) { return freetnu_uptime_us(); }
void nvkms_yield(void) { freetnu_yield(); }
void nvkms_dump_stack(void) { }
int nvkms_vsnprintf(char *b, size_t n, const char *f, va_list ap) { return vsnprintf(b, n, f, ap); }
int nvkms_snprintf(char *b, size_t n, const char *f, ...)
{ va_list ap; int r; va_start(ap, f); r = vsnprintf(b, n, f, ap); va_end(ap); return r; }
void
nvkms_usleep(NvU64 us)
{
	uint64_t end = freetnu_uptime_us() + us, now;
	char chan;

	if (us < 1000) {
		freetnu_delay(us);
		return;
	}
	while ((now = freetnu_uptime_us()) < end)
		freetnu_ksleep(&chan, (end - now + 999) / 1000, 0);
}
void
nvkms_log(const int level, const char *gpu, const char *msg)
{
	nvk_log("nvidia-modeset: %s%s%s\n", level == NVKMS_LOG_LEVEL_ERROR ? "ERROR: " : level == NVKMS_LOG_LEVEL_WARN ? "WARNING: " : "", gpu, msg);
}

NvBool nvkms_syncpt_op(enum NvKmsSyncPtOp op, NvKmsSyncPtOpParams *p) { return NV_FALSE; }
NvBool nvkms_kernel_supports_syncpts(void) { return NV_FALSE; }

/* the resource manager */
void
nvkms_call_rm(void *op)
{
	struct nvidia_stack_s *sp;	/* (NULL where none is needed) */

	if (rm.alloc_stack(&sp) != 0)
		return;
	rm.op(sp, op);
	rm.free_stack(sp);
}
NvBool nvkms_open_gpu(NvU32 id, NvBool aware) { return rm.open_gpu(id, NULL, aware) == 0; }
void nvkms_close_gpu(NvU32 id, NvBool aware) { rm.close_gpu(id, NULL, aware); }
NvU32 nvkms_enumerate_gpus(nv_gpu_info_t *i) { return rm.enumerate_gpus(i); }
NvBool nvkms_allow_write_combining(void) { return rm.system_info.allow_write_combining; }

/* pointers that may outlive what they point at */
struct nvkms_ref_ptr { int refs; void *ptr; };
struct nvkms_ref_ptr *
nvkms_alloc_ref_ptr(void *p)
{
	struct nvkms_ref_ptr *r = nvk_alloc(sizeof(*r));

	if (r != NULL) {
		r->refs = 1;
		r->ptr = p;
	}
	return r;
}
void nvkms_inc_ref(struct nvkms_ref_ptr *r) { r->refs++; }
void *
nvkms_dec_ref(struct nvkms_ref_ptr *r)
{
	void *p = r->ptr;

	if (--r->refs == 0)
		nvk_free(r);
	return p;
}
void
nvkms_free_ref_ptr(struct nvkms_ref_ptr *r)
{
	if (r != NULL) {
		r->ptr = NULL;
		nvkms_dec_ref(r);
	}
}

/* timers: called from the queue's thread, with the lock */
struct nvkms_timer_t {
	struct ktimer	timer;
	struct kwork	work;
	int		cancel, complete, is_ref;
	nvkms_timer_proc_t *proc;
	void		*data;
	NvU32		word;
};
static void
timer_work(void *arg)
{
	struct nvkms_timer_t *t = arg;
	void *data;

	ksem_down(&lock);
	data = t->data;
	if (t->is_ref && (data = nvkms_dec_ref(t->data)) == NULL)
		t->cancel = 1;
	if (!t->cancel) {
		t->proc(data, t->word);
		t->complete = 1;
	}
	if (t->is_ref || t->cancel)
		nvk_free(t);
	ksem_up(&lock);
}
static void timer_due(void *arg) { struct nvkms_timer_t *t = arg; kqueue_put(&queue, &t->work, timer_work, t); }
static struct nvkms_timer_t *
timer_new(nvkms_timer_proc_t *proc, void *data, NvU32 word, int is_ref, NvU64 us)
{
	struct nvkms_timer_t *t = nvk_alloc(sizeof(*t));

	if (t == NULL)
		return NULL;
	t->proc = proc;
	t->data = data;
	t->word = word;
	t->is_ref = is_ref;
	if (us == 0)
		timer_due(t);
	else
		ktimer_set(&t->timer, timer_due, t, us);
	return t;
}
nvkms_timer_handle_t *nvkms_alloc_timer(nvkms_timer_proc_t *p, void *d, NvU32 w, NvU64 us) { return timer_new(p, d, w, 0, us); }
NvBool
nvkms_alloc_timer_with_ref_ptr(nvkms_timer_proc_t *p, struct nvkms_ref_ptr *r, NvU32 w, NvU64 us)
{
	nvkms_inc_ref(r);
	if (timer_new(p, r, w, 1, us) != NULL)
		return NV_TRUE;
	nvkms_dec_ref(r);
	return NV_FALSE;
}
void
nvkms_free_timer(nvkms_timer_handle_t *t)
{
	if (t == NULL)
		return;
	if (t->complete)
		nvk_free(t);
	else
		t->cancel = 1;	/* its last call frees it */
}

nvkms_sema_handle_t *nvkms_sema_alloc(void) { struct ksem *s = nvk_alloc(sizeof(*s)); if (s != NULL) s->count = 1; return (nvkms_sema_handle_t *)s; }
void nvkms_sema_free(nvkms_sema_handle_t *s) { nvk_free(s); }
void nvkms_sema_down(nvkms_sema_handle_t *s) { ksem_down((struct ksem *)s); }
void nvkms_sema_up(nvkms_sema_handle_t *s) { ksem_up((struct ksem *)s); }

/* the panel's brightness is the integrated GPU's on the laptops this runs on */
struct nvkms_backlight_device *nvkms_register_backlight(NvU32 g, NvU32 d, void *p, NvU32 b) { return NULL; }
void nvkms_unregister_backlight(struct nvkms_backlight_device *b) { }

/* ------------------------------------------------------------ clients */

static void tell_kernel_client(void *arg) { nvKmsKapiHandleEventQueueChange(arg); }

void
nvkms_event_queue_changed(nvkms_per_open_handle_t *o, NvBool available)
{
	if (o->type == NVKMS_CLIENT_USER_SPACE) {
		o->available = available;
		if (available)
			freetnu_nv_tell(o);
	} else if (available)
		kqueue_put(&queue, &o->work, tell_kernel_client, o->device);
}

static int
client_open(enum NvKmsClientType type, struct NvKmsKapiDevice *device, struct nvkms_per_open **out)
{
	struct nvkms_per_open *o = nvk_alloc(sizeof(*o));

	if (o == NULL)
		return -E_NOMEM;
	o->type = type;
	o->device = device;
	ksem_down(&lock);
	o->data = nvKmsOpen(freetnu_curpid(), type, o);
	ksem_up(&lock);
	if (o->data == NULL) {
		nvk_free(o);
		return -E_PERM;
	}
	*out = o;
	return 0;
}
static void
client_close(struct nvkms_per_open *o)
{
	ksem_down(&lock);
	nvKmsClose(o->data);
	o->data = NULL;
	ksem_up(&lock);
	if (o->type == NVKMS_CLIENT_KERNEL_SPACE)
		kqueue_flush(&queue);
	nvk_free(o);
}
static int
client_ioctl(struct nvkms_per_open *o, NvU32 cmd, NvU64 arg, size_t size, int intr)
{
	NvBool ok;

	if (!intr)
		ksem_down(&lock);
	else if (ksem_down_intr(&lock) != 0)
		return -E_INTR;
	ok = o->data != NULL && nvKmsIoctl(o->data, cmd, arg, size);
	ksem_up(&lock);
	return ok ? 0 : -E_PERM;
}

struct nvkms_per_open *
nvkms_open_from_kapi(struct NvKmsKapiDevice *device)
{
	struct nvkms_per_open *o;

	return client_open(NVKMS_CLIENT_KERNEL_SPACE, device, &o) == 0 ? o : NULL;
}
void nvkms_close_from_kapi(struct nvkms_per_open *o) { client_close(o); }
NvBool nvkms_ioctl_from_kapi(struct nvkms_per_open *o, NvU32 cmd, void *p, const size_t n) { return client_ioctl(o, cmd, (NvU64)p, n, 0) == 0; }
NvBool nvkms_ioctl_from_kapi_try_pmlock(struct nvkms_per_open *o, NvU32 cmd, void *p, const size_t n) { return client_ioctl(o, cmd, (NvU64)p, n, 0) == 0; }
void nvkms_lock_pm_from_kapi(void) { }
void nvkms_unlock_pm_from_kapi(void) { }

/* for the DRM side (nvidia-drm) */
__attribute__((visibility("default"))) NvBool
nvKmsKapiGetFunctionsTable(struct NvKmsKapiFunctionsTable *t)
{
	return nvKmsKapiGetFunctionsTableInternal(t);
}
__attribute__((visibility("default"))) NvU32 nvKmsKapiF16ToF32(NvU16 a) { return nvKmsKapiF16ToF32Internal(a); }
__attribute__((visibility("default"))) NvU16 nvKmsKapiF32ToF16(NvU32 a) { return nvKmsKapiF32ToF16Internal(a); }
__attribute__((visibility("default"))) NvU32 nvKmsKapiF32Mul(NvU32 a, NvU32 b) { return nvKmsKapiF32MulInternal(a, b); }
__attribute__((visibility("default"))) NvU32 nvKmsKapiF32Div(NvU32 a, NvU32 b) { return nvKmsKapiF32DivInternal(a, b); }
__attribute__((visibility("default"))) NvU32 nvKmsKapiF32Add(NvU32 a, NvU32 b) { return nvKmsKapiF32AddInternal(a, b); }
__attribute__((visibility("default"))) NvU32 nvKmsKapiF32ToUI32RMinMag(NvU32 a, NvBool exact) { return nvKmsKapiF32ToUI32RMinMagInternal(a, exact); }
__attribute__((visibility("default"))) NvU32 nvKmsKapiUI32ToF32(NvU32 a) { return nvKmsKapiUI32ToF32Internal(a); }

/* ------------------------------------------------------------ the device file */

static int file_open(int minor, int flags, void **out) { return client_open(NVKMS_CLIENT_USER_SPACE, NULL, (struct nvkms_per_open **)out); }
static void file_close(void *f) { client_close(f); }
static int
file_ioctl(void *f, uint32_t req, uint64_t arg)
{
	struct NvKmsIoctlParams p;

	if ((req & 0xff) != NVKMS_IOCTL_CMD || (req >> 16 & 0x3fff) != sizeof(p))
		return -25;	/* ENOTTY */
	if (freetnu_copyin(arg, &p, sizeof(p)))
		return -E_FAULT;
	return client_ioctl(f, p.cmd, p.address, p.size, 1);
}
static int file_poll(void *f) { return ((struct nvkms_per_open *)f)->available ? 1 | 2 : 0; }
static int file_map(void *f, uint64_t off, uint64_t len, int prot, void *r, struct nv_map *m) { return -E_PERM; }
static void file_unmap(void *o) { }
static const struct nv_file_ops ops = { file_open, file_close, file_ioctl, file_poll, file_map, file_unmap };

void *
nvkms_get_per_open_data(int fd)
{
	struct nvkms_per_open *o;
	void *hold, *data = NULL;
	int minor;

	o = freetnu_nv_file_get(fd, &minor, &hold);
	if (o == NULL)
		return NULL;
	/* it stays valid: closing needs the lock, which the caller has */
	if (minor == NV_MINOR_DEVICE_NUMBER_MODESET_DEVICE)
		data = o->data;
	freetnu_nv_file_put(hold);
	return data;
}
NvBool
nvkms_fd_is_nvidia_chardev(int fd)
{
	void *hold;
	int minor;

	if (freetnu_nv_file_get(fd, &minor, &hold) == NULL)
		return NV_FALSE;
	freetnu_nv_file_put(hold);
	return NV_TRUE;
}

/* ------------------------------------------------------------ loading */

static void cb_suspend(NvU32 id) { ksem_down(&lock); nvKmsSuspend(id); ksem_up(&lock); }
static void cb_resume(NvU32 id) { ksem_down(&lock); nvKmsResume(id); ksem_up(&lock); }
static void cb_remove(NvU32 id) { nvKmsKapiRemove(id); }
static void cb_probe(const nv_gpu_info_t *i) { nvKmsKapiProbe(i); }
static const nvidia_modeset_callbacks_t callbacks = { cb_suspend, cb_resume, cb_remove, cb_probe };

__attribute__((visibility("default"))) int
kmod_init(void)
{
	NvBool ok;

	if (nvidia_get_rm_ops(&rm) != NV_OK) {
		nvk_log("nvidia-modeset: nvidia.kmod is version %s, this is " NV_VERSION_STRING "\n", rm.version_string);
		return E_INVAL;
	}
	if (rm.set_callbacks(&callbacks) != 0)
		return E_BUSY;
	kqueue_start(&queue, "nvidia modeset");
	ktimer_start();
	ksem_down(&lock);
	ok = nvKmsModuleLoad();
	ksem_up(&lock);
	if (!ok) {
		rm.set_callbacks(NULL);
		return E_NOMEM;
	}
	freetnu_nv_register(NV_FILES_MODESET, &ops);
	return 0;
}
