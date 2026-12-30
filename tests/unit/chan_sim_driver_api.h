/* chan_sim_driver_api.h - a process's wasmos_driver_api_t over chan_sim's
 * simulated kernel (chan_sim.h), for host tests of native code that uses the
 * completion-channel library through the driver API (chan_native.c and its
 * users).
 *
 * The process is the chan_sim party g_proc, context SIM_API_PROC_CTX. The
 * table carries the transfer-buffer, notification, peer-await, IPC and
 * select-set entries, plus sched_ticks over g_sim.ticks; every other entry is
 * NULL, for a test to fill. A select wait first gives the other parties
 * their turn (g_step), as the kernel's scheduler would while the process
 * waits; one whose set has nothing ready moves the clock to its bound, and an
 * unbounded one counts a stall in g_stalls (nothing could ever end it). */
#ifndef WASMOS_TEST_CHAN_SIM_DRIVER_API_H
#define WASMOS_TEST_CHAN_SIM_DRIVER_API_H

#include <stdint.h>

#include "chan_sim.h"
#include "wasmos/libsys_native.h"

#define SIM_API_PROC_CTX 1u

extern wasmos_driver_api_t g_api;
extern kparty_t g_proc;
extern int g_stalls;
extern int g_waits;
/* The endpoints of the last select_listen. */
extern uint32_t g_listen_eps[WASMOS_SYS_NATIVE_LOOP_SELECT_EPS];
extern uint32_t g_listen_count;
/* The other parties' turn, run by every select wait; NULL for none. */
extern void (*g_step)(void);

/* A fresh simulated kernel (sim_clear) and a fresh table. */
void api_reset(void);

#endif /* WASMOS_TEST_CHAN_SIM_DRIVER_API_H */
