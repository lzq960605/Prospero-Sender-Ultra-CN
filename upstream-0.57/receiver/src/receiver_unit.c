/* Prospero Receiver App 0.2: receiver 86, unchanged, built into a PS5 title.
 * Its main() becomes receiver_main(), which the app calls once it is elevated. */
#define typeof __typeof__
#define asm __asm__
#include <stdint.h>
#define RECEIVER_APP_VIZ 1
void viz_note_file(const char *path, uint64_t size);      /* viz_ps5.cpp */
void viz_note_written(const char *path, uint64_t total, uint64_t bytes);
#define main receiver_main
#include "mux_receiver.c"
#undef main

/* a line in the receiver's own log (/data/prospero-sender/ax-link.log) */
void receiver_app_note(const char *text) {
    lan_log(text, "", 0);
}

/* Receiver App 0.4: what the picture is driven by: bytes written so far, connections open */
void receiver_viz_counters(uint64_t *written, int *connections) {
    *written = __atomic_load_n(&st_bytes, __ATOMIC_RELAXED);
    *connections = __atomic_load_n(&st_active, __ATOMIC_RELAXED);
}

/* Receiver App 0.11: the adapters for the picture's bottom lines, so nobody has to guess a link's
 * address: one line for each adapter that is plugged in, "RTL8157  5000 MBIT  192.168.1.57  (CABLE 10.0.3.2)".
 * Taken from the lanes' status lines. Returns how many lines were written (each up to size bytes). */
int receiver_viz_links(char *lines, int max, int size) {
    const char *status[6] = {rl_link_status_1(), rl_link_status_2(), rl_link_status_3(),
                             ax_link_status_1(), ax_link_status_2(), ax_link_status_3()};
    static const char *const cable[6] = {"10.0.2.2", "10.0.3.2", "10.0.4.2", "10.0.1.2", "10.0.5.2", "10.0.6.2"};
    int count = 0;
    for (int i = 0; i < 6 && count < max; i++) {
        const char *s = status[i], *colon = strchr(s, ':');
        size_t length = strlen(s);
        if (!colon || strstr(s, "not plugged in") || strstr(s, "not built in") || (length >= 9 && !strcmp(s + length - 9, "unplugged")))
            continue;
        char chip[24];
        size_t n = strcspn(s, " :(#");                           /* the chip's name, without "(UNTESTED on PS5)" or "#2" */
        if (n >= sizeof(chip)) n = sizeof(chip) - 1;
        memcpy(chip, s, n);
        chip[n] = '\0';
        char *out = lines + (size_t)count * (size_t)size;
        const char *link = strstr(colon, " Mbit/s link"), *network = strstr(colon, ", network ");
        if (!link) {
            snprintf(out, (size_t)size, "%s  NO CABLE LINK", chip);
        } else {
            const char *digits = link;
            while (digits > colon && digits[-1] >= '0' && digits[-1] <= '9') digits--;
            int mbit = atoi(digits);
            char address[20] = "";
            if (network) sscanf(network + 10, "%19[0-9.]", address);
            if (address[0]) snprintf(out, (size_t)size, "%s  %d MBIT  %s  (CABLE %s)", chip, mbit, address, cable[i]);
            else snprintf(out, (size_t)size, "%s  %d MBIT  %s", chip, mbit, cable[i]);
        }
        count++;
    }
    return count;
}
