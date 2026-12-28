#ifndef LAMP_VM_H
#define LAMP_VM_H

/*
 * The sandboxed Lua host that runs the lighting program (docs/lua-api.md).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "codec.h"

#define VM_MAX_FIELDS 16
#define VM_NAME_MAX 24
#define VM_STR_MAX 64
#define VM_ENUM_MAX 8

enum ftype { F_NUMBER, F_INTEGER, F_BOOL, F_STRING, F_ENUM };

struct lval {
    uint8_t type;       /* V_* from codec.h */
    double n;
    int64_t i;
    char s[VM_STR_MAX + 1];
};

struct field {
    char name[VM_NAME_MAX];
    uint8_t type;
    bool has_min, has_max, has_def;
    double min, max;
    uint8_t maxlen;
    uint8_t nenum;
    char enums[VM_ENUM_MAX][VM_NAME_MAX];
    struct lval def;
    struct lval cur;
    bool dirty;         /* inputs: pushed but not yet delivered */
};

enum vm_status { VM_STOPPED, VM_RUNNING, VM_FAULTED };

/* Compile without running. On failure writes the message to err. */
bool vm_check(const char *src, size_t len, char *err, size_t errcap);

/*
 * Start (or restart) a program. `src` must stay valid until the next start.
 * `params` is a stored PARAMS record for it (or NULL).
 */
void vm_start(const char *src, size_t len, const char *name, bool builtin,
              const uint8_t *params, size_t params_len);
void vm_restart(void);
void vm_stop(void);

/* Run due timers, deliver inputs, animation frames. Call often. */
void vm_tick(void);

/* NULL on success, else a message for the client. */
const char *vm_push(const char *name, const struct value *v);
const char *vm_param_set(const char *name, const struct value *v);

/* Encode the current params as a PARAMS record. Returns its length. */
size_t vm_params_encode(uint8_t *out, size_t cap);

void vm_write_schema(struct wr *w);     /* two maps, params then inputs: name -> spec string */
void vm_write_params(struct wr *w);     /* map name -> value */
void vm_write_inputs(struct wr *w);

/* The clock became valid or jumped. */
void vm_time_changed(void);

const char *vm_name(void);
bool vm_builtin(void);
enum vm_status vm_status(void);
const char *vm_error(void);
size_t vm_mem_used(void);
uint32_t vm_fault_count(void);
uint32_t vm_restart_count(void);

/* Provided by the lamp core. */
void lamp_params_changed(void);             /* persist soon */
void lamp_program_failed(void);             /* too many faults: fall back */

/*
 * Device builds (VM_ASYNC_BUDGET): call from a ~1 kHz timer interrupt with
 * the low 32 bits of hal_micros(). Enforces the CPU budget of Lua callbacks.
 */
void vm_budget_tick(uint32_t now_us);

#endif
