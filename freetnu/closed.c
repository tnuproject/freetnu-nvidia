/*
 * What NVIDIA's binary resource manager (nv-kernel.o_binary of the driver for
 * Linux) wants beyond the one built from source. The object is not part of
 * FreeTNU and is not changed: the package nvidia-kernel-closed brings it as
 * NVIDIA published it, and the kernel binds it to this layer in memory
 * (kernel/src/kmod.rs, load_object).
 *
 * Its interface is that of the open one (os-interface.h, nv.h, MIT) and:
 * calls through a register go through named thunks, calls into it bring a
 * stack, and it holds the driver of NVSwitch, a chip of servers that this
 * layer does not offer.
 * SPDX-License-Identifier: MIT
 */
#include "kern.h"
#include "os-interface.h"
#include "nv.h"

#define THUNK(r) __asm__(".text\n.globl __x86_indirect_thunk_" #r "\n.type __x86_indirect_thunk_" #r ",@function\n" \
    ".balign 16\n__x86_indirect_thunk_" #r ":\n\tcall 1f\n2:\tpause\n\tlfence\n\tjmp 2b\n1:\tmov %" #r ",(%rsp)\n\tret\n\tint3\n")
/* (a processor that guesses the target of an indirect call wrongly ends in the loop) */
THUNK(rax); THUNK(rbx); THUNK(rcx); THUNK(rdx); THUNK(rsi); THUNK(rdi); THUNK(rbp);
THUNK(r8); THUNK(r9); THUNK(r10); THUNK(r11); THUNK(r12); THUNK(r13); THUNK(r14); THUNK(r15);

/* ------------------------------------------------------------ stacks */

/*
 * It asks for 12 KiB. What it calls here goes on into the Rust kernel (the
 * ACPI interpreter, files), which wants more. The stacks are kept: calls come
 * from interrupts too, where there is no waiting for memory.
 */
#define STACK (96 << 10)
struct stack { NvU32 size; void *top; struct stack *next; };
static struct stack *idle;
static int nidle;

static struct stack *
stack_new(void)
{
	char *b = nvk_alloc(STACK);
	struct stack *s = (struct stack *)b;

	if (b == NULL)
		return NULL;
	s->size = STACK - 64;
	s->top = b + STACK - 64;
	return s;
}

struct nvidia_stack_s *
nvk_stack(void)
{
	struct stack *s;

	while (nidle < 6 && freetnu_can_sleep() && (s = stack_new()) != NULL) {
		s->next = idle;
		idle = s;
		nidle++;
	}
	if ((s = idle) != NULL) {
		idle = s->next;
		nidle--;
	} else if ((s = stack_new()) == NULL)
		freetnu_panic("nvidia: no memory for a stack");
	return (struct nvidia_stack_s *)s;
}

void
nvk_stack_done(struct nvidia_stack_s **sp)
{
	struct stack *s = (struct stack *)*sp;

	if (s == NULL)
		return;
	s->next = idle;
	idle = s;
	nidle++;
}

/* ------------------------------------------------------------ the rest of the interface */

const NvBool nv_is_rm_firmware_supported_os = NV_TRUE;

NV_STATUS nv_bpmp_send_mrq(nv_state_t *nv, NvU32 m, const void *r, NvU32 rs, void *o, NvU32 os, NvS32 *ret, NvS32 *api) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_get_num_dpaux_instances(nv_state_t *nv, NvU32 *n) { *n = 0; return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_get_tegra_brightness_level(nv_state_t *nv, NvU32 *l) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_set_tegra_brightness_level(nv_state_t *nv, NvU32 l) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_i2c_transfer(nv_state_t *nv, NvU32 p, NvU8 a, nv_i2c_msg_t *m, int n) { return NV_ERR_NOT_SUPPORTED; }
NV_STATUS nv_i2c_bus_status(nv_state_t *nv, NvU32 p, NvS32 *c, NvS32 *d) { return NV_ERR_NOT_SUPPORTED; }
void nv_i2c_unregister_clients(nv_state_t *nv) { }
NV_STATUS nv_imp_enable_disable_rfl(nv_state_t *nv, NvBool e) { return NV_ERR_NOT_SUPPORTED; }

int nvlink_acquire_fabric_mgmt_cap(void *p, NvU64 d) { return -1; }
int nvlink_is_admin(void) { return os_is_administrator(); }
int nvlink_is_fabric_manager(void *p) { return 0; }
NvU64 nvlink_get_platform_time(void) { return freetnu_uptime_us() * 1000; }
int nvlink_strcmp(const char *a, const char *b) { return strcmp(a, b); }
char *nvlink_strcpy(char *d, const char *s) { memcpy(d, s, strlen(s) + 1); return d; }
size_t nvlink_strlen(const char *s) { return strlen(s); }

/*
 * NVSwitch: its driver is in the object, nothing here registers it, so none
 * of these is called. If one were, the caller would go on with nonsense.
 */
#define NONE(f) void nvswitch_os_##f(void); void nvswitch_os_##f(void) { freetnu_panic("nvidia: nvswitch_os_" #f " called without an NVSwitch"); }
NONE(acquire_fabric_mgmt_cap) NONE(add_client_event) NONE(alloc_contig_memory) NONE(assert_log) NONE(free) NONE(free_contig_memory)
NONE(get_os_version) NONE(get_pid) NONE(get_platform_time) NONE(get_platform_time_epoch) NONE(get_supported_register_events_params)
NONE(is_admin) NONE(is_fabric_manager) NONE(is_uuid_in_blacklist) NONE(malloc_trace) NONE(map_dma_region) NONE(mem_read32) NONE(mem_write32)
NONE(memcmp) NONE(memcpy) NONE(memset) NONE(notify_client_event) NONE(override_platform) NONE(print) NONE(read_registry_dword)
NONE(remove_client_event) NONE(report_error) NONE(set_dma_mask) NONE(sleep) NONE(snprintf) NONE(strlen) NONE(strncat) NONE(strncmp)
NONE(sync_dma_region_for_cpu) NONE(sync_dma_region_for_device) NONE(unmap_dma_region) NONE(vsnprintf)
