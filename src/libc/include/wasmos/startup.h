/* startup.h - access to the startup arguments passed by PM at process launch */
#ifndef WASMOS_LIBC_WASMOS_STARTUP_H
#define WASMOS_LIBC_WASMOS_STARTUP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Legacy accessor. index 0 returns the process-manager endpoint (proc.endpoint),
 * sourced from the spawn-info contract; indices 1..3 are retired and return 0.
 * New code should prefer the named accessors below. */
int32_t wasmos_startup_arg(uint32_t index);

/* Named startup values, read from this process's wasmos_spawn_info_t at launch
 * (see wasmos_spawn_info.h). Zero when not provided. */
int32_t wasmos_startup_proc_endpoint(void);
int32_t wasmos_startup_tty(void);
uint32_t wasmos_startup_module_count(void);
uint32_t wasmos_startup_module_index(void);

/* How many bytes of the argument list a process keeps: the list is captured
 * once at first access and cut here, dropping an argument the cut divides, and
 * no accessor reports that it did. The joined text (wasmos_startup_args) is
 * never longer than WASMOS_STARTUP_ARGS_MAX - 1 bytes, so a buffer of this
 * size receives all of it. */
#define WASMOS_STARTUP_ARGS_MAX 256u

/* The arguments as text: each argument followed by one space, the last by
 * the text's NUL -- what a key=value scanner reads ("pci=00:04.0 irq=0b").
 * An argument that holds a space is NOT recoverable from it; take argv
 * (wasmos_startup_argv) for anything a person names, such as a path.
 * TODO(#545): utilities and drivers that re-split this text still break an
 * argument holding a space. dst
 * receives at most cap bytes, its NUL included; returns the length written.
 * The list is cut at WASMOS_STARTUP_ARGS_MAX bytes, dropping an argument it
 * cuts. */
uint32_t wasmos_startup_args(char* dst, uint32_t cap);

/* The argument list as an argv array; returns argc (>= 1), or 0 when the
 * arguments are unusable (NULL buf/argv, buf_cap 0, or argv_max below 2).
 * Each argument is what its spawner passed, spaces included. `buf` receives
 * the list and must outlive argv; argv_max counts argv[0] and the NULL
 * terminator.
 *
 * argv[0] is an EMPTY program-name slot -- the contract carries no name -- so
 * argv[1] is the first argument, as in any C program. An argument that does not
 * fit `buf` whole is dropped rather than truncated. crt1 calls this to build
 * main()'s argc/argv; see src/libc/src/spawn_info.c for the full contract. */
int wasmos_startup_argv(char* buf, uint32_t buf_cap, char** argv, uint32_t argv_max);

#ifdef __cplusplus
}
#endif

#endif
