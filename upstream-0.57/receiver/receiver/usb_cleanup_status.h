#ifndef USB_CLEANUP_STATUS_H
#define USB_CLEANUP_STATUS_H
#include <stdint.h>

/* A timeout reports lack of progress; it never permits forced release. */
typedef enum { USB_CLEANUP_WAITING, USB_CLEANUP_TIMED_OUT, USB_CLEANUP_COMPLETE } usb_cleanup_state_t;
static inline usb_cleanup_state_t usb_cleanup_step(usb_cleanup_state_t state, uint64_t elapsed_ms, int opening, int open) {
    if (state == USB_CLEANUP_COMPLETE) return state;
    if (opening == 0 && open == 0) return USB_CLEANUP_COMPLETE;
    if (state == USB_CLEANUP_TIMED_OUT || elapsed_ms >= 3000) return USB_CLEANUP_TIMED_OUT;
    return USB_CLEANUP_WAITING;
}
#endif
