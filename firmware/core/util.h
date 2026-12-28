#ifndef LAMP_UTIL_H
#define LAMP_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Entropy pool (BLAKE2b). Seeded from hal_random() at init; more is mixed in later. */
void entropy_init(void);
void entropy_add(const void *data, size_t n);

/* Log ring buffer, readable over the LOGS command, echoed to the console. */
#define LOG_LINE_MAX 120
void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Copy entries with seq > since. Returns the number copied. */
struct log_entry {
    uint32_t seq;
    int64_t utc_ms;     /* 0 if time wasn't valid */
    char text[LOG_LINE_MAX];
};
unsigned log_since(uint32_t since, const struct log_entry **out, unsigned max);

/*
 * Wall clock. UTC comes from SNTP via the Wi-Fi module or from an admin
 * client; between updates it runs from the 1 MHz counter.
 */
enum clock_source { CLOCK_NONE, CLOCK_NTP, CLOCK_ADMIN };
void clock_set_utc(int64_t utc_ms, enum clock_source src);
bool clock_valid(void);
int64_t clock_utc_ms(void);
enum clock_source clock_source(void);
uint32_t clock_rejected(void);      /* NTP steps refused by the sanity check */

/*
 * Program time: what the running Lua program sees. It follows the real
 * clocks, except during a preview, when it starts at a chosen UTC and runs
 * `speed` times faster.
 */
int64_t ptime_ms(void);             /* monotonic */
int64_t ptime_utc_ms(void);
bool ptime_utc_valid(void);
void ptime_preview(int64_t start_utc_ms, float speed, int64_t duration_ms);
void ptime_preview_stop(void);
bool ptime_previewing(void);
/* Ends a preview whose duration has elapsed. Returns true if it just ended. */
bool ptime_poll(void);

#endif
