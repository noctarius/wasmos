/* chan_loop_host.h - the host calls a WASM process's event loop and channel
 * loop form reach (src/shared/libsys/event_loop.c,
 * src/libsys/wasm/chan_loop_wasm.c), over the simulated kernel of chan_sim.c.
 *
 * The process under test is one chan_sim party, g_host_proc. Its endpoints,
 * select sets, doorbell takes, clock and sends are this file's host calls;
 * wasmos_sys_chan_client_init and wasmos_sys_chan_service_init create its
 * cores over chan_sim's kernel ops. Other parties (a service the process
 * talks to) live in the same thread: a park of the process runs
 * g_host_step, which gives them their turn, before it looks for anything to
 * take. A park that finds nothing and has a bound moves the clock to the bound;
 * an unbounded park that finds nothing can never end, so it returns
 * HOST_NOTHING_WILL_COME and counts the stall in g_host_stalls. */
#ifndef WASMOS_TEST_CHAN_LOOP_HOST_H
#define WASMOS_TEST_CHAN_LOOP_HOST_H

#include <stdint.h>

#include "chan_sim.h"
#include "wasmos/libsys.h"

/* The context of the process under test. */
#define HOST_PROC_CTX 1u
/* What an unbounded park answers when nothing can end it. */
#define HOST_NOTHING_WILL_COME WASMOS_ERR_LIBSYS_NO_REPLY

extern kparty_t g_host_proc;
/* Runs at every park of the process, before it looks for messages. */
extern void (*g_host_step)(void);
/* Takes a send of the process before the simulated kernel does: returns 1
 * when the message is for the simulated endpoint `m->destination`, else the
 * send's status. NULL posts every send. */
extern int32_t (*g_host_send)(const wasmos_ipc_message_t* m);
/* Unbounded parks that found nothing (see above). */
extern int g_host_stalls;
/* Parks of the process, bounded or not. */
extern int g_host_parks;

/* A fresh kernel (sim_clear) with the process's party and no select sets. */
void host_reset(void);

#endif /* WASMOS_TEST_CHAN_LOOP_HOST_H */
