#ifndef LAMP_STORE_H
#define LAMP_STORE_H

/*
 * Persistent storage in the FR3091E-C flash region reserved for the lamp
 * (docs/lamp-firmware.md#storage). Every kind of record has two slots. A write
 * goes to the slot not holding the newest valid record, body first and the
 * header last, so an interrupted write leaves the previous record in force.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum store_kind { STORE_CONFIG, STORE_PARAMS, STORE_PROGRAM, STORE_KINDS };

#ifndef STORE_PROGRAM_MAX
#define STORE_PROGRAM_MAX (64u * 1024u - 16u)
#endif
#define STORE_CONFIG_MAX (4096u - 16u)
#define STORE_PARAMS_MAX (4096u - 16u)

/* Size of the newest valid record, or -1 if there is none. */
long store_read(enum store_kind kind, void *buf, size_t cap);
bool store_write(enum store_kind kind, const void *data, size_t len);

/* Erase both slots of a kind. */
bool store_erase(enum store_kind kind);

/*
 * Factory-reset detection: call store_boot_begin() at boot. It returns how many
 * boots in a row, including this one, never reached store_boot_stable().
 */
unsigned store_boot_begin(void);
void store_boot_stable(void);

uint32_t crc32_update(uint32_t crc, const void *data, size_t n);

#endif
