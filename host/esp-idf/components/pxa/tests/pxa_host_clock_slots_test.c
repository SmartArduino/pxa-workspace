#include "pxa_host_clock_slots.h"

#include <assert.h>
#include <stdint.h>

static void test_due_ticks_are_coalesced(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_tick_t tick;
    uint32_t component = 0;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_set(&slots, 3, 17, 20, 1000));
    assert(pxa_host_clock_slots_take_due(&slots, 20999, &tick, 1) == 0);
    assert(pxa_host_clock_slots_take_due(&slots, 21000, &tick, 1) == 1);
    assert(tick.slot == 3);
    assert(pxa_host_clock_slots_take_due(&slots, 61000, &tick, 1) == 0);
    assert(pxa_host_clock_slots_consume(&slots, tick.slot, tick.generation,
                                        &component));
    assert(component == 17);
    assert(pxa_host_clock_slots_take_due(&slots, 61000, &tick, 1) == 1);
    assert(pxa_host_clock_slots_consume(&slots, tick.slot, tick.generation,
                                        &component));
}

static void test_reconfiguration_invalidates_queued_tick(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_tick_t old_tick;
    pxa_host_clock_tick_t new_tick;
    uint32_t component = 0;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_set(&slots, 1, 10, 16, 0));
    assert(pxa_host_clock_slots_take_due(&slots, 16000, &old_tick, 1) == 1);
    assert(pxa_host_clock_slots_set(&slots, 1, 11, 16, 16000));
    assert(!pxa_host_clock_slots_consume(&slots, old_tick.slot,
                                         old_tick.generation, &component));
    assert(pxa_host_clock_slots_take_due(&slots, 32000, &new_tick, 1) == 1);
    assert(pxa_host_clock_slots_consume(&slots, new_tick.slot,
                                        new_tick.generation, &component));
    assert(component == 11);
}

static void test_failed_post_can_be_retried(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_tick_t tick;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_set(&slots, 0, 1, 16, 0));
    assert(pxa_host_clock_slots_take_due(&slots, 16000, &tick, 1) == 1);
    pxa_host_clock_slots_post_failed(&slots, tick.slot, tick.generation);
    assert(pxa_host_clock_slots_take_due(&slots, 32000, &tick, 1) == 1);
}

static void test_component_clear_invalidates_tick(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_tick_t tick;
    uint32_t component = 0;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_set(&slots, 2, 42, 100, 0));
    assert(pxa_host_clock_slots_take_due(&slots, 100000, &tick, 1) == 1);
    pxa_host_clock_slots_clear_component(&slots, 42);
    assert(!pxa_host_clock_slots_consume(&slots, tick.slot, tick.generation,
                                         &component));
    assert(pxa_host_clock_slots_take_due(&slots, 1000000, &tick, 1) == 0);
}

static void test_pause_preserves_subscription_and_discards_stale_ticks(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_tick_t old_tick, new_tick;
    uint32_t component = 0;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_set(&slots, 1, 42, 20, 0));
    assert(pxa_host_clock_slots_set(&slots, 2, 99, 20, 0));
    assert(pxa_host_clock_slots_take_due(&slots, 20000, &old_tick, 1) == 1);
    assert(old_tick.slot == 1);
    pxa_host_clock_slots_pause_component(&slots, 42, 1, 20000);
    assert(!pxa_host_clock_slots_consume(&slots, old_tick.slot,
                                         old_tick.generation, &component));
    assert(pxa_host_clock_slots_take_due(&slots, 1000000, &new_tick, 1) == 1);
    assert(new_tick.slot == 2);
    assert(pxa_host_clock_slots_consume(&slots, new_tick.slot,
                                        new_tick.generation, &component));
    assert(component == 99);
    pxa_host_clock_slots_pause_component(&slots, 42, 0, 1000000);
    assert(pxa_host_clock_slots_take_due(&slots, 1019999, &new_tick, 1) == 0);
    assert(pxa_host_clock_slots_take_due(&slots, 1020000, &new_tick, 1) == 1);
    assert(new_tick.slot == 1);
    assert(pxa_host_clock_slots_consume(&slots, new_tick.slot,
                                        new_tick.generation, &component));
    assert(component == 42);
}

static void test_microsecond_deadlines_and_atomic_reject(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_tick_t tick;
    uint32_t component;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_next_due(&slots) == 0);
    assert(pxa_host_clock_slots_set_us(&slots, 0, 42, 8000, 100));
    assert(pxa_host_clock_slots_next_due(&slots) == 8100);
    /* Legacy validation and u64 overflow cannot cancel the running timer. */
    assert(!pxa_host_clock_slots_set(&slots, 0, 42, 8, 200));
    assert(!pxa_host_clock_slots_set_us(&slots, 0, 42, 8000, UINT64_MAX - 7));
    assert(pxa_host_clock_slots_next_due(&slots) == 8100);
    assert(pxa_host_clock_slots_take_due(&slots, 8099, &tick, 1) == 0);
    assert(pxa_host_clock_slots_take_due(&slots, 8100, &tick, 1) == 1);
    assert(pxa_host_clock_slots_next_due(&slots) == 0); /* no wake-ups while pending */
    assert(pxa_host_clock_slots_take_due(&slots, 100000000, &tick, 1) == 0);
    assert(pxa_host_clock_slots_consume(&slots, tick.slot, tick.generation, &component));
    assert(component == 42);
    assert(pxa_host_clock_slots_take_due(&slots, 100000000, &tick, 1) == 1);
    assert(pxa_host_clock_slots_set_us(&slots, 0, 42, 33000, 100000000));
    assert(!pxa_host_clock_slots_consume(&slots, tick.slot, tick.generation, &component));
    assert(pxa_host_clock_slots_next_due(&slots) == 100033000);
    pxa_host_clock_slots_pause_component(&slots, 42, 1, 100000001);
    assert(pxa_host_clock_slots_next_due(&slots) == 0);
    pxa_host_clock_slots_pause_component(&slots, 42, 0, 200000000);
    assert(pxa_host_clock_slots_next_due(&slots) == 200033000);
    assert(pxa_host_clock_slots_set_us(&slots, 0, 42, 60000000, 200000000));
    assert(pxa_host_clock_slots_next_due(&slots) == 260000000);
    assert(pxa_host_clock_slots_set_us(&slots, 0, 42, 0, 200000001));
    assert(pxa_host_clock_slots_next_due(&slots) == 0);
}

static void test_sensor_has_independent_deadline(void) {
    pxa_host_clock_slots_t slots;
    pxa_host_clock_slots_init(&slots);
    assert(pxa_host_clock_slots_set(&slots, 0, 7, 16, 0));
    pxa_host_clock_set_sensor(&slots, 1, 1000);
    pxa_host_clock_set_sensor(&slots, 1, 2000);
    assert(pxa_host_clock_slots_next_due(&slots) == 6000);
    assert(!pxa_host_clock_take_sensor(&slots, 5999));
    assert(pxa_host_clock_take_sensor(&slots, 6000));
    assert(pxa_host_clock_slots_next_due(&slots) == 11000);
    assert(pxa_host_clock_take_sensor(&slots, 14000));
    assert(pxa_host_clock_slots_next_due(&slots) == 16000);
    pxa_host_clock_slots_pause_component(&slots, 7, 1, 15100);
    assert(pxa_host_clock_slots_next_due(&slots) == 19000);
    assert(pxa_host_clock_take_sensor(&slots, 90000));
    assert(!pxa_host_clock_take_sensor(&slots, 90000));
    pxa_host_clock_set_sensor(&slots, 0, 90100);
    assert(!pxa_host_clock_slots_next_due(&slots));
    pxa_host_clock_set_sensor(&slots, 1, 91000);
    pxa_host_clock_slots_cancel_all(&slots);
    assert(!pxa_host_clock_slots_next_due(&slots));
}

int main(void) {
    test_sensor_has_independent_deadline();
    test_microsecond_deadlines_and_atomic_reject();
    test_due_ticks_are_coalesced();
    test_reconfiguration_invalidates_queued_tick();
    test_failed_post_can_be_retried();
    test_component_clear_invalidates_tick();
    test_pause_preserves_subscription_and_discards_stale_ticks();
    return 0;
}
