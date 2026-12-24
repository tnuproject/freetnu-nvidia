/*
 * The driver's settings ("registry keys") and their defaults: NVIDIA's list,
 * with what is different on FreeTNU. SPDX-License-Identifier: MIT
 */
#include "kern.h"
#include "os-interface.h"
#include "nv.h"
#define NV_DEFINE_REGISTRY_KEY_TABLE
#include "nv-reg.h"

/* The resource manager knows only what is written into its own list: a key that
 * is not there reads as 0 (EnableMSI: no interrupt on a PC without INTx lines). */
NV_STATUS
os_registry_init(void)
{
	nv_parm_t *p;

	for (p = nv_parms; p->name != NULL; p++)
		RM(rm_write_registry_dword, NULL, p->name, *p->data);
	return NV_OK;
}

void
nvk_registry_defaults(void)
{
	static char buf[4096];
	nv_parm_t *p;
	size_t n = 0;

	/* the GPU is on while a program has it open, and off otherwise: no
	 * switching in between, which needs the laptop's ACPI methods */
	NVreg_DynamicPowerManagement = 0;
	for (p = nv_parms; p->name != NULL && n < sizeof(buf) - 80; p++)
		n += snprintf(buf + n, sizeof(buf) - n, "%s: %u\n", p->name, *p->data);
	freetnu_nv_params(buf);
}
