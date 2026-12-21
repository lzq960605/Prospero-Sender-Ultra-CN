/* Host test for the adapter-open/parking handoff. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#define LANE_PARK_TEST_STORAGE
#include "../receiver/lane_park.h"

static volatile int stage;
static void *open_thread(void *unused) {
    (void)unused;
    assert(lane_open_begin());
    __atomic_store_n(&stage, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&stage, __ATOMIC_SEQ_CST) == 1) usleep(1000);
    lane_holds_adapter();
    lane_open_end();
    __atomic_store_n(&stage, 3, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&stage, __ATOMIC_SEQ_CST) == 3) usleep(1000);
    lane_let_go();
    return NULL;
}

int main(void) {
    pthread_t t;
    lanes_set_parked(0);
    assert(pthread_create(&t, NULL, open_thread, NULL) == 0);
    while (__atomic_load_n(&stage, __ATOMIC_SEQ_CST) != 1) usleep(1000);
    lanes_set_parked(1);
    assert(!lane_open_begin());
    assert(__atomic_load_n(&receiver_lanes_opening_count, __ATOMIC_SEQ_CST) == 1);
    assert(lanes_pending() == 1); /* parking must not report success during an open */
    __atomic_store_n(&stage, 2, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&stage, __ATOMIC_SEQ_CST) != 3) usleep(1000);
    assert(__atomic_load_n(&receiver_lanes_opening_count, __ATOMIC_SEQ_CST) == 0);
    assert(__atomic_load_n(&receiver_lanes_open_count, __ATOMIC_SEQ_CST) == 1);
    assert(lanes_pending() == 1); /* handoff stays busy until the adapter is released */
    __atomic_store_n(&stage, 4, __ATOMIC_SEQ_CST);
    assert(pthread_join(t, NULL) == 0);
    assert(__atomic_load_n(&receiver_lanes_open_count, __ATOMIC_SEQ_CST) == 0);
    assert(lanes_pending() == 0);
    puts("PASS: opening, parked rejection, handoff and close");
    return 0;
}
