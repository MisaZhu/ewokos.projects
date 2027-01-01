/* Platform devices: GICv2, PL011 UART, PL031 RTC. */
#ifndef EWVM_DEVICE_H
#define EWVM_DEVICE_H

#include <stdint.h>
#include <ewvm/ewvm.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GICv2 ------------------------------------------------------- */
typedef struct gic_state gic_state_t;
gic_state_t* gic_create(ewvm_vm_t* vm);
void         gic_destroy(gic_state_t* g);
void         gic_reset(gic_state_t* g);

void     gic_raise(gic_state_t* g, uint32_t intid);     /* level assert */
void     gic_lower(gic_state_t* g, uint32_t intid);     /* level deassert */
uint32_t gic_ack(gic_state_t* g);                       /* IAR read */
void     gic_eoi(gic_state_t* g, uint32_t intid);
int      gic_pending(const gic_state_t* g);             /* deliverable irq */

/* ---- PL011 UART --------------------------------------------------- */
typedef struct uart_state uart_state_t;
uart_state_t* uart_create(ewvm_vm_t* vm);
void          uart_destroy(uart_state_t* u);
void          uart_reset(uart_state_t* u);
/* Feed one byte from the host into the guest RX FIFO. */
void          uart_receive(uart_state_t* u, uint8_t ch);

/* ---- PL031 RTC ---------------------------------------------------- */
typedef struct rtc_state rtc_state_t;
rtc_state_t* rtc_create(ewvm_vm_t* vm);
void         rtc_destroy(rtc_state_t* r);
void         rtc_reset(rtc_state_t* r);

#ifdef __cplusplus
}
#endif

#endif /* EWVM_DEVICE_H */
