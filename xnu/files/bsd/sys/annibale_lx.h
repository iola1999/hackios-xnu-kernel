/*
 * The whole of what the Wi-Fi driver's object asks of the kernel it is linked into. That object
 * (tools/mk-ath12k.sh in the repository: Linux's ath12k on FreeBSD's LinuxKPI headers and our
 * wifi/lx) is compiled as FreeBSD kernel code, bsd/dev/annibale/annibale_lx.c on this side as XNU's;
 * neither sees the other's headers, so nothing but C's own types crosses (and the station
 * boundary's, annibale_sta.h, which is written for both). Everything the
 * driver's side knows of locks, timers, work queues and buffers is built in wifi/lx/src on the
 * few calls here.
 *
 * Threads: the driver's code runs on threads made by lx_os_thread() and on the kernel's own
 * threads that call into it; never in an interrupt.
 */
#ifndef _SYS_ANNIBALE_LX_H_
#define _SYS_ANNIBALE_LX_H_

#include "annibale_sta.h"

/* ---- memory ---- */
void	*lx_os_alloc(unsigned long size);			/* zeroed; NULL when there is none */
void	 lx_os_free(void *memory, unsigned long size);
/*
 * Memory the radio itself reads and writes: whole pages, zeroed, which the radio knows from
 * *address on (the machine says where: the radio sees memory through an SMMU). What either
 * side writes the other sees at once: the processor's cache is not in between, which makes
 * reading it slow. NULL when there is none; never given back.
 */
void	*lx_os_radio_memory(unsigned long size, unsigned long long *address);
void	*lx_os_map_registers(unsigned long long physical, unsigned long size);	/* never unmapped */
/* where a radio on PCIe has its registers (BAR0): 0, or an errno (ENXIO: there is none) */
int	 lx_os_radio_registers(unsigned long long *physical, unsigned long *size);

/* ---- saying things ---- */
void	 lx_os_print(const char *text);				/* for whoever looks for a fault: may be kept back */
void	 lx_os_tell(const char *text);				/* for whoever runs the machine: always said */
void	 lx_os_panic(const char *text) __attribute__((noreturn));

/* ---- time, threads, sleeping ---- */
unsigned long long lx_os_nanoseconds(void);			/* since some moment; never goes back */
void	*lx_os_thread_self(void);				/* a value that tells the kernel's threads apart */
/* a thread that runs function(argument) and ends when that returns: 0, or an errno */
int	 lx_os_thread(const char *name, void (*function)(void *), void *argument);
/*
 * One lock, and sleeping under it as with a condition variable: lx_os_sleep() is called with the
 * lock held, gives it up while asleep and has it again when it returns -- 0 when woken by
 * lx_os_wakeup() on the same address, 1 when the time (nanoseconds; 0: no limit) ran out.
 * The lock is held for a few instructions at a time and never across a call out of the layer.
 */
void	 lx_os_lock(void);
void	 lx_os_unlock(void);
int	 lx_os_sleep(const void *address, unsigned long long nanoseconds);
void	 lx_os_wakeup(const void *address);			/* everyone asleep on it */

/* ---- the rest of the machine ---- */
void	 lx_os_random(void *buffer, unsigned long size);	/* bytes nobody can guess */
/* a number given to the kernel when it was started ("wifi_lx=2"); 0 if it was not */
unsigned lx_os_option(const char *name);
/* a file the driver asks for by the name Linux has for it, in place: 0, or an errno (ENOENT) */
int	 lx_os_firmware(const char *name, const void **data, unsigned long *size);
/* the processor that runs the radio's firmware: started, and up when this returns; 0 or an errno */
int	 lx_os_rproc_boot(void);
/*
 * The card sleeps between its work once lx_os_radio_may_sleep(1) has allowed it. Its registers from 0xfe0 on are then
 * to be reached between lx_os_radio_awake(1), which returns when it is awake, and lx_os_radio_awake(0).
 */
void	 lx_os_radio_may_sleep(int yes);
void	 lx_os_radio_awake(int awake);
/* the radio's own address (six bytes), if the machine has one for it: 1, or 0 and nothing written */
int	 lx_os_radio_address(unsigned char *address);
/*
 * The network the radio is to join, if the machine was given one: its name and its passphrase,
 * into buffers whose sizes come in and whose contents' lengths go out. 1, or 0.
 */
int	 lx_os_network(unsigned char *name, unsigned *name_length, unsigned char *passphrase, unsigned *passphrase_length);

/* ---- frames: the radio as what carries the machine's network interface ---- */
void	 lx_os_net_attach(const unsigned char *address);	/* there is a radio, and this is its address */
void	 lx_os_net_link(int up);				/* frames can pass now (a network is joined) / no longer */
void	 lx_os_net_input(const unsigned char *frame, unsigned long length);	/* an Ethernet frame has arrived */
const unsigned char *lx_os_awdl_address(void);
unsigned lx_os_awdl_services(unsigned char *buffer, unsigned capacity);
void     lx_os_awdl_hostname(char *label, unsigned capacity);
void     lx_os_awdl_sync(unsigned role);
bool     lx_os_awdl_yield(void);
void     lx_os_awdl_seen(const unsigned char *mac, int rssi, unsigned long long until_ns);
void	 lx_os_awdl_action(const unsigned char *frame, unsigned length, unsigned frequency, int signal,
    unsigned long long timestamp);
bool     lx_os_awdl_pending(void);			/* frames wait for lx_os_awdl_dequeue() */
unsigned lx_os_awdl_dequeue(unsigned char *frame, unsigned capacity);
void	 lx_os_awdl_input(const unsigned char *frame, unsigned long length);

/*
 * ---- the radio's interrupts (wifi_lpi). The radio raises one by writing a number to an address (an "MSI");
 * vector v of its 32 writes data + v. lx_os_irq_open() has the GIC turn each vector in VECTORS (a bit each)
 * into an interrupt of its own and says where the radio is to write and what; 0, or an errno, after which
 * nothing has changed. With no vector asked for it only brings the GIC's part up. A vector that fires is
 * noted for lx_os_irq_take() and, when SLEEPER is not NULL, ends the driver's sleep on that address.
 * Nothing of the driver runs in an interrupt.
 */
int	 lx_os_irq_open(unsigned vectors, const void *sleeper, unsigned long long *address, unsigned *data);
void	 lx_os_irq_close(void);					/* returns when no vector is being noted */
unsigned lx_os_irq_take(void);					/* the vectors that fired since the last call */
/*
 * lx_os_sleep() on the SLEEPER of lx_os_irq_open(), with the lock held likewise: 0 and 1 as there, 2 when a
 * vector has fired that lx_os_irq_take() has not returned yet (at once, if it fired before the call).
 */
int	 lx_os_irq_sleep(unsigned long long nanoseconds);
/* without wifi_lpi (wifi_msi_probe=1): an address nobody reads, for vectors that are only to be latched; 1 */
int	 lx_os_irq_msi(unsigned long long *address, unsigned *data);

/* ---- the station: scanning and joining, for whoever asks the kernel (annibale_sta.h) ---- */
void	 lx_os_station(const struct annibale_sta_ops *ops);	/* here it is, to be asked; NULL: no longer (returns when no call is under way) */
void	 lx_os_station_lost(int error);				/* the network joined is gone by itself */

/*
 * ---- the names the object shows the kernel. lx_start(): bring the driver up on the radio and
 * do what the kernel's options ask (scan; join a network). 0, or an errno. Returns when that is
 * over or has failed; with a network joined the driver stays up, lx_transmit() sends an
 * Ethernet frame through it (0, or an errno; called by one thread, the kernel's own for that),
 * and lx_stop() leaves the network and takes the driver down in order (and does nothing if it
 * is not up).
 */
int	 lx_start(void);
void	 lx_stop(void);
int	 lx_transmit(const unsigned char *frame, unsigned long length);
/* before lx_start(), if the kernel wants it early: take the memory the radio will be shown. 0, or an errno. */
int	 lx_prepare(void);
/* Cumulative ring scans and DP work units by wake source, formatted for the sysctl. */
int	 lx_ring_report(char *text, unsigned size);

#endif
