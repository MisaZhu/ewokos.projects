/* ARM PL011 UART model: guest serial to the host console. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"

#define RX_FIFO_SIZE 64

uint64_t ewvm_dbg_uart_tx; /* TEMP diag */

struct uart_state {
	ewvm_vm_t* vm;
	uint32_t cr;
	uint32_t lcr_h;
	uint32_t imsc;
	uint32_t ibd, fbd;
	uint32_t ifls;
	uint8_t  rx[RX_FIFO_SIZE];
	uint32_t rx_head, rx_tail, rx_count;
};

static void uart_update_irq(struct uart_state* u) {
	uint32_t ris = 0;
	if(u->rx_count > 0)
		ris |= (1u << 4);          /* RXIM */
	if((u->imsc & (1u << 5)) != 0)
		ris |= (1u << 5);          /* TXMIS: TX FIFO always accepts */
	if((ris & u->imsc) != 0)
		vm_raise_irq(u->vm, EWVM_UART_IRQ);
	else
		vm_lower_irq(u->vm, EWVM_UART_IRQ);
}

static uint32_t uart_read(struct uart_state* u, uint64_t off, unsigned size) {
	(void)size;
	switch(off) {
		case 0x000: { /* DR */
			if(u->rx_count == 0)
				return 0;
			uint8_t ch = u->rx[u->rx_head];
			u->rx_head = (u->rx_head + 1) % RX_FIFO_SIZE;
			u->rx_count--;
			uart_update_irq(u);
			return ch;
		}
		case 0x018: { /* FR */
			uint32_t fr = 0;
			if(u->rx_count == 0) fr |= (1u << 4);  /* RXFE */
			else if(u->rx_count == RX_FIFO_SIZE) fr |= (1u << 6); /* RXFF */
			fr |= (1u << 7);                        /* TXFE */
			return fr;
		}
		case 0x024: return u->ibd;
		case 0x028: return u->fbd;
		case 0x02c: return u->lcr_h;
		case 0x030: return u->cr;
		case 0x034: return u->ifls;
		case 0x038: return u->imsc;
		case 0x03c: return (u->rx_count > 0 ? (1u << 4) : 0) |
			((u->imsc & (1u << 5)) ? (1u << 5) : 0);  /* RIS */
		case 0x040: {
			uint32_t ris = (u->rx_count > 0 ? (1u << 4) : 0) |
				((u->imsc & (1u << 5)) ? (1u << 5) : 0);
			return ris & u->imsc;   /* MIS */
		}
		/* PrimeCell ID registers */
		case 0xfe0: return 0x11;
		case 0xfe4: return 0x10;
		case 0xfe8: return 0x14;
		case 0xfec: return 0x00;
		case 0xff0: return 0x0d;
		case 0xff4: return 0xf0;
		case 0xff8: return 0x05;
		case 0xffc: return 0xb1;
	}
	return 0;
}

static void uart_write(struct uart_state* u, uint64_t off, uint64_t val,
		unsigned size) {
	(void)size;
	uint32_t v = (uint32_t)val;
	switch(off) {
		case 0x000: { /* DR */
			ewvm_dbg_uart_tx++; /* TEMP diag */
			if((u->cr & (1u << 8)) == 0) /* TXE */
				break;
			char ch = (char)(v & 0xff);
			if(u->vm->host.serial_write != NULL)
				u->vm->host.serial_write(u->vm->host.priv, &ch, 1);
			break;
		}
		case 0x024: u->ibd = v; break;
		case 0x028: u->fbd = v; break;
		case 0x02c: u->lcr_h = v; break;
		case 0x030: u->cr = v; break;
		case 0x034: u->ifls = v; break;
		case 0x038: u->imsc = v; uart_update_irq(u); break;
		case 0x044: /* ICR: clear edge interrupts we don't latch */ break;
	}
}

static uint32_t uart_mmio_read(void* ctx, uint64_t off, unsigned size) {
	return uart_read((struct uart_state*)ctx, off, size);
}
static void uart_mmio_write(void* ctx, uint64_t off, uint64_t val,
		unsigned size) {
	uart_write((struct uart_state*)ctx, off, val, size);
}
static const ewvm_mmio_ops_t uart_ops = { uart_mmio_read, uart_mmio_write };

uart_state_t* uart_create(ewvm_vm_t* vm) {
	struct uart_state* u = (struct uart_state*)calloc(1, sizeof(*u));
	if(u == NULL)
		return NULL;
	u->vm = vm;
	uart_reset(u);
	mem_add_mmio(vm, "pl011", EWVM_UART_BASE, 0x1000, &uart_ops, u);
	vm->uart = u;
	return u;
}

void uart_destroy(uart_state_t* u) {
	free(u);
}

void uart_reset(uart_state_t* u) {
	u->cr = 0x301;    /* UARTEN|TXE|RXE */
	u->lcr_h = 0x70;  /* 8N1, FIFO enabled */
	u->imsc = 0;
	u->ibd = 13;      /* 115200 baud-ish for a 24MHz clock */
	u->fbd = 1;
	u->ifls = 0x12;
	u->rx_head = u->rx_tail = u->rx_count = 0;
}

void uart_receive(uart_state_t* u, uint8_t ch) {
	if(u->rx_count >= RX_FIFO_SIZE)
		return;
	u->rx[u->rx_tail] = ch;
	u->rx_tail = (u->rx_tail + 1) % RX_FIFO_SIZE;
	u->rx_count++;
	uart_update_irq(u);
}
