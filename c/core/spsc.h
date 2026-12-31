// SPDX-License-Identifier: MIT
/*
 * Single producer, single consumer queue of datagrams, without lock: the
 * network thread hands the received packets to the audio thread, which hands
 * back the packets to send. Fixed slots, no allocation. Portable C11
 * (stdatomic.h is a freestanding header).
 */
#ifndef ONS_SPSC_H
#define ONS_SPSC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define SPSC_SLOTS 256u   /* power of two */
#define SPSC_MTU   1500u

typedef struct {
    uint16_t len;
    uint16_t stream;
    uint8_t  data[SPSC_MTU];
} spsc_slot_t;

typedef struct {
    _Atomic uint32_t head; /* written by the producer */
    _Atomic uint32_t tail; /* written by the consumer */
    spsc_slot_t      slot[SPSC_SLOTS];
} spsc_t;

static inline void spsc_init(spsc_t *q)
{
    atomic_init(&q->head, 0u);
    atomic_init(&q->tail, 0u);
}

/* Producer: free slot to fill, or NULL when the queue is full */
static inline spsc_slot_t *spsc_reserve(spsc_t *q)
{
    uint32_t head = atomic_load_explicit(&q->head, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_acquire);
    return head - tail < SPSC_SLOTS ? &q->slot[head & (SPSC_SLOTS - 1u)] : (spsc_slot_t *)0;
}

/* Producer: publish the slot given by spsc_reserve() */
static inline void spsc_commit(spsc_t *q)
{
    uint32_t head = atomic_load_explicit(&q->head, memory_order_relaxed);
    atomic_store_explicit(&q->head, head + 1u, memory_order_release);
}

/* Consumer: oldest slot, or NULL when the queue is empty */
static inline const spsc_slot_t *spsc_peek(spsc_t *q)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&q->head, memory_order_acquire);
    return head != tail ? &q->slot[tail & (SPSC_SLOTS - 1u)] : (const spsc_slot_t *)0;
}

/* Consumer: number of published slots */
static inline uint32_t spsc_available(spsc_t *q)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    return atomic_load_explicit(&q->head, memory_order_acquire) - tail;
}

/* Consumer: published slot k, k < spsc_available() */
static inline const spsc_slot_t *spsc_at(spsc_t *q, uint32_t k)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    return &q->slot[(tail + k) & (SPSC_SLOTS - 1u)];
}

/* Consumer: give back the n oldest slots */
static inline void spsc_release_n(spsc_t *q, uint32_t n)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    atomic_store_explicit(&q->tail, tail + n, memory_order_release);
}

/* Consumer: give back the slot given by spsc_peek() */
static inline void spsc_release(spsc_t *q)
{
    uint32_t tail = atomic_load_explicit(&q->tail, memory_order_relaxed);
    atomic_store_explicit(&q->tail, tail + 1u, memory_order_release);
}

#endif
