#ifndef PXA_HOST_CLOCK_SLOTS_H
#define PXA_HOST_CLOCK_SLOTS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PXA_HOST_CLOCK_SLOT_COUNT 8u

typedef struct {
    uint64_t next_due_us;
    uint32_t component;
    uint32_t generation;
    uint32_t period_us;
    uint8_t pending;
} pxa_host_clock_slot_t;

typedef struct {
    pxa_host_clock_slot_t slots[PXA_HOST_CLOCK_SLOT_COUNT];
    uint64_t sensor_due_us;
    uint32_t paused_component;
    uint8_t component_paused;
} pxa_host_clock_slots_t;

typedef struct {
    uint32_t generation;
    uint8_t slot;
} pxa_host_clock_tick_t;

void pxa_host_clock_slots_init(pxa_host_clock_slots_t *slots);

/* An active sensor shares the one-shot timer without using a Guest slot. */
void pxa_host_clock_set_sensor(pxa_host_clock_slots_t *slots, int active, uint64_t now_us);
int pxa_host_clock_take_sensor(pxa_host_clock_slots_t *slots, uint64_t now_us);

int pxa_host_clock_slots_set(pxa_host_clock_slots_t *slots, uint8_t slot,
                             uint32_t component, uint16_t period_ms,
                             uint64_t now_us);

/* Microsecond profile. The Host validates advertised device limits first. */
int pxa_host_clock_slots_set_us(pxa_host_clock_slots_t *slots, uint8_t slot,
    uint32_t component, uint32_t period_us, uint64_t now_us);
/* Zero means no runnable timer. Pending and paused slots need no wake-up. */
uint64_t pxa_host_clock_slots_next_due(const pxa_host_clock_slots_t *slots);

void pxa_host_clock_slots_clear_component(pxa_host_clock_slots_t *slots,
                                          uint32_t component);
void pxa_host_clock_slots_cancel_all(pxa_host_clock_slots_t *slots);
/* Keep subscriptions while suppressing a UI component's ticks. Rebase on
 * either edge so a queued pre-pause tick cannot run after resume. */
void pxa_host_clock_slots_pause_component(pxa_host_clock_slots_t *slots,
                                          uint32_t component, int paused,
                                          uint64_t now_us);

size_t pxa_host_clock_slots_take_due(pxa_host_clock_slots_t *slots,
                                     uint64_t now_us,
                                     pxa_host_clock_tick_t *ticks,
                                     size_t capacity);

int pxa_host_clock_slots_consume(pxa_host_clock_slots_t *slots, uint8_t slot,
                                 uint32_t generation,
                                 uint32_t *component);

void pxa_host_clock_slots_post_failed(pxa_host_clock_slots_t *slots,
                                      uint8_t slot, uint32_t generation);

#ifdef __cplusplus
}
#endif

#endif
