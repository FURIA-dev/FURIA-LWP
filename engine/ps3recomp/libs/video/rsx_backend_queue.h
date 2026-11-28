/*
 * ps3recomp - the draw engine's backend calls on a second thread
 *
 * RSX_BE_QUEUE=1: the calls that return nothing and are made per draw (binds,
 * dynamic state, draw, clears, releases) are copied into a ring and run, in
 * order, by an executor thread; the engine's thread goes on to the next draw.
 * Every other call waits for the ring to empty and then runs on the caller, so
 * the backend still sees one call at a time, in the order the engine made
 * them. readback_wait and the capability queries pass straight through.
 * A shader-fetch draw's bytes are built in the ring (vertex_stage).
 * RSX_BE_QUEUE=late: as 1, but only while the host says its worker threads are idle
 * (rsx_backend_queue_gate: at most RSX_BE_QUEUE_GATE of them busy, default 1), looked
 * at between draws; otherwise every call runs on the caller as without a queue.
 * RSX_BE_QUEUE=count: no thread; counts what would queue and what would wait.
 * RSX_BE_QUEUE_STATS=1: a line every 300 presents.
 * RSX_BE_QUEUE_MB=<n>: ring size (default 16).
 */
#ifndef PS3RECOMP_RSX_BACKEND_QUEUE_H
#define PS3RECOMP_RSX_BACKEND_QUEUE_H

#include "rsx_draw_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The backend the engine should call for `inner`: a queueing one when
 * RSX_BE_QUEUE asks for it (decided on the first call), else `inner`. NULL
 * stops the executor and returns NULL. */
const rsx_draw_backend* rsx_backend_queue_wrap(const rsx_draw_backend* inner);

/* Wait until everything queued has run. For code that reads or changes
 * backend state outside the engine's calls. No-op when the queue is off. */
void rsx_backend_queue_drain(void);

/* The count RSX_BE_QUEUE=late reads (any thread may change it); NULL = never open. */
void rsx_backend_queue_gate(const volatile long* busy);

/* Staged rooms the ring took back before their draw (tests). */
unsigned long long rsx_backend_queue_take_backs(void);

/* Calls that waited for the ring since the last call (tests). */
unsigned long long rsx_backend_queue_waits(void);

#ifdef __cplusplus
}
#endif
#endif
