#ifndef WASMOS_PM_SYSFS_FORMAT_H
#define WASMOS_PM_SYSFS_FORMAT_H

/* pm_sysfs_format - the process manager's sysfs nodes as data: the tokens it
 * names them by, the directory names it lists, the entries it writes into a
 * LIST or LOOKUP answer and the text of each value
 * (docs/architecture/40-sysfs.md, "Layout"). No IPC and no kernel state:
 * process_manager_sysfs.c reads the PM's tables and hands the values here, so
 * this half is host-tested (tests/unit/test_pm_sysfs_format.c).
 *
 * A token is `group << 56 | payload`. The groups and what the payload holds:
 *   ROOT      1 for services/, 2 for class/, 3 for proc/
 *   SERVICE   the service entry's serial << 8 | a PMSYS_SERVICE_* (0: its
 *             directory)
 *   CLASS     the class's id in the PM's class-name list << 8
 *   INSTANCE  the class's id << 32 | the provider's instance
 *   PROC      the pid << 8 | a PMSYS_PROC_* (0: its directory)
 * Serials, class ids and pids are never given out twice while the system
 * runs, so a token outlives the thing it named only as a token nothing
 * matches: a render for it answers "node gone". */

#include <stdint.h>

#define PMSYS_GROUP_ROOT 1u
#define PMSYS_GROUP_SERVICE 2u
#define PMSYS_GROUP_CLASS 3u
#define PMSYS_GROUP_INSTANCE 4u
#define PMSYS_GROUP_PROC 5u

#define PMSYS_ROOT_SERVICES 1u
#define PMSYS_ROOT_CLASS 2u
#define PMSYS_ROOT_PROC 3u

/* The leaves of services/<name>/. */
typedef enum {
    PMSYS_SERVICE_PID = 1,
    PMSYS_SERVICE_ENDPOINT,
    PMSYS_SERVICE_CLASSES,
    PMSYS_SERVICE_ATTR_COUNT
} pmsys_service_attr_t;

/* The leaves of proc/<pid>/. */
typedef enum {
    PMSYS_PROC_NAME = 1,
    PMSYS_PROC_STATE,
    PMSYS_PROC_RUNTIME,
    PMSYS_PROC_MEMORY,
    PMSYS_PROC_IPC,
    PMSYS_PROC_RING,
    PMSYS_PROC_HOST,
    PMSYS_PROC_DISPATCHES,
    PMSYS_PROC_ATTR_COUNT
} pmsys_proc_attr_t;

static inline uint64_t pmsys_token(uint32_t group, uint64_t payload) {
    return ((uint64_t)group << 56) | (payload & 0x00FFFFFFFFFFFFFFull);
}

static inline uint32_t pmsys_token_group(uint64_t token) {
    return (uint32_t)(token >> 56);
}

static inline uint64_t pmsys_token_payload(uint64_t token) {
    return token & 0x00FFFFFFFFFFFFFFull;
}

/* The file name of attribute `attr` of a service or a process directory, or 0
 * for a value outside the enum. */
const char* pmsys_service_attr_name(uint32_t attr);
const char* pmsys_proc_attr_name(uint32_t attr);

/* A service name as one path component: '%' is written "%25" and '/' "%2F",
 * every other byte as it is, so two names never share a component. Writes at
 * most cap - 1 bytes and a NUL; returns the length, or -1 with out empty when
 * the escaped name does not fit or an argument is NULL. */
int pmsys_escape_name(const char* name, char* out, uint32_t cap);

/* Appends one entry in the registration format (wasmos_sysfs_entry_t, then the
 * name and the target, no padding) at out[*pos], advancing *pos. A LIST answer
 * is several of them, a LOOKUP answer one. Returns 0, or -1 leaving *pos as it
 * was when the entry does not fit in `cap` or a length overflows its field. */
int pmsys_put_entry(uint8_t* out, uint32_t cap, uint32_t* pos, uint64_t parent_token,
                    uint64_t token, uint8_t kind, const char* name, uint32_t name_len,
                    const char* target, uint32_t target_len);

/* `state` (a process_state_t) as proc/<pid>/state shows it: "running",
 * "ready", "blocked", "zombie", "starting" for a process not yet set up to be
 * scheduled, or "unknown". */
const char* pmsys_state_name(uint32_t state);

/* Appends `text` and a newline at out[*pos]. Returns 0, or -1 leaving *pos as
 * it was when they do not fit in `cap`. */
int pmsys_put_line(char* out, uint32_t cap, uint32_t* pos, const char* text, uint32_t len);

/* `value` in decimal into out[0..10), without a terminator; returns the
 * number of digits. */
uint32_t pmsys_u32_text(uint32_t value, char out[10]);

/* Appends `value` in decimal and a newline, as pmsys_put_line. */
int pmsys_put_u64_line(char* out, uint32_t cap, uint32_t* pos, uint64_t value);

#endif
