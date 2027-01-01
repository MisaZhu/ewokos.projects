/* "virt" machine construction, PSCI, and direct kernel boot. */
#ifndef EWVM_MACHINE_H
#define EWVM_MACHINE_H

#include <stdint.h>
#include <ewvm/ewvm.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Builds the board (GIC, UART, RTC, virtio devices, boot payload).
 * Returns 0 on success; fills err on failure. */
int  machine_init(ewvm_vm_t* vm, char* err, size_t errlen);

/* PSCI handler; called from the CPU interpreter on HVC/SMC at EL1. */
int64_t machine_psci(ewvm_vm_t* vm, uint64_t fn, uint64_t a1, uint64_t a2,
		uint64_t a3, uint64_t a4);

/* True when the VM is a "bare metal" run without a loaded OS image
 * (the frontend may then run the built-in self-test guest). */
int  machine_has_guest(const ewvm_vm_t* vm);

/* Run the built-in tiny bare-metal guest image (uses PL011 + PSCI). */
int  machine_load_selftest(ewvm_vm_t* vm);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_MACHINE_H */
