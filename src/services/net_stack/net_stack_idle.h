/* net_stack_idle.h - how long net-stack's idle hook may block: the earliest
 * deadline of the timed work its main loop does, the wait that allows, a bound
 * on the turns a deadline that stays due can cost, and the backoff of a
 * bring-up step that keeps failing (docs/architecture/22-networking-virtio-net-
 * and-stack.md, "Stack Service Main Loop Structure"). Pure arithmetic over
 * scheduler ticks (sched_ticks, WASMOS_SCHED_TICK_HZ) and milliseconds;
 * net_stack.c gathers the deadlines and owns the state. */
#ifndef NET_STACK_IDLE_H
#define NET_STACK_IDLE_H

#include <stdint.h>

/* lwip_ms for "no lwIP timer is pending" (lwIP's
 * SYS_TIMEOUTS_SLEEPTIME_INFINITE). */
#define NET_STACK_IDLE_NO_TIMER 0xFFFFFFFFu
/* The longest wait of a turn that finds a deadline still due. */
#define NET_STACK_IDLE_DUE_WAIT_MAX_MS 100u

/* The first retry of a failed step comes this many ticks after the failure
 * (~20 ms at 250 Hz); each retry that fails again doubles the delay, up to
 * NET_STACK_BACKOFF_MAX_TICKS (~1 s). */
#define NET_STACK_BACKOFF_FIRST_TICKS 5u
#define NET_STACK_BACKOFF_MAX_TICKS 250u

/* The earliest of a set of scheduler-tick deadlines, compared relative to
 * `now` so that the tick counter may wrap. */
typedef struct {
    uint32_t now;
    uint32_t earliest;
    uint8_t have; /* a deadline was added */
} net_stack_deadlines_t;

void net_stack_deadlines_init(net_stack_deadlines_t* d, uint32_t now);
void net_stack_deadlines_add(net_stack_deadlines_t* d, uint32_t tick);

/* The idle hook's memory across turns. Zero-initialised. */
typedef struct {
    uint32_t due_turns; /* turns in a row that found a deadline already due */
} net_stack_idle_t;

/* The plan for one idle turn. `lwip_ms` is lwIP's sys_timeouts_sleeptime()
 * (NET_STACK_IDLE_NO_TIMER for none), `d` every other deadline.
 *
 * Returns 0 when the main loop runs again at once: a deadline is due (lwip_ms
 * 0, or d's earliest at or before d->now) and the turn before found none due.
 * Otherwise returns 1 with *out_ms the time to block on the select set, where
 * 0 means until a watched endpoint is ready:
 *   - nothing due: the time until the earliest deadline, rounded up to whole
 *     milliseconds, or 0 when there is none;
 *   - a deadline still due after a turn of the main loop: 1 ms, doubling with
 *     each further such turn up to NET_STACK_IDLE_DUE_WAIT_MAX_MS. Work that
 *     never clears its deadline therefore costs a bounded rate of wakes, not a
 *     CPU, and an endpoint that becomes ready still ends the wait. */
int net_stack_idle_plan(net_stack_idle_t* idle, uint32_t lwip_ms, const net_stack_deadlines_t* d,
                        uint32_t* out_ms);

/* The retry schedule of a set of steps that fail for transient reasons (a
 * refused send, a buffer that could not be acquired or lent). Zero-initialised:
 * nothing owed. */
typedef struct {
    uint32_t delay; /* ticks until the next retry; 0 while nothing is owed */
    uint32_t tick;  /* the next retry's tick, while delay != 0 */
} net_stack_backoff_t;

/* After the main loop's turn of the steps at `now`: `owed` says whether a step
 * still waits for a retry. A first failure is retried
 * NET_STACK_BACKOFF_FIRST_TICKS later; a turn at or past the retry tick that
 * still owes doubles the delay (up to NET_STACK_BACKOFF_MAX_TICKS); a turn
 * that owes nothing clears the schedule. */
void net_stack_backoff_note(net_stack_backoff_t* b, int owed, uint32_t now);
/* The next retry's tick in *tick: 1 while a retry is owed, else 0. */
int net_stack_backoff_deadline(const net_stack_backoff_t* b, uint32_t* tick);

#endif /* NET_STACK_IDLE_H */
