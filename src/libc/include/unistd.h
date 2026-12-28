/* unistd.h - POSIX-like file I/O declarations over the libsys fs layer
 * (open/read/write/close).
 *
 * Each FS call is one or more requests on the fs channel of libc's own event
 * loop, over an endpoint libc owns, and the call waits for each completion on
 * that loop, parked on the loop's select set
 * (docs/architecture/14-libsys-and-service-runtime.md, "libc File Calls").
 * The caller's endpoints are not received from, so no message meant for the
 * caller is taken by a file call. A program that serves an event loop of its
 * own uses the libsys fs layer's requests (wasmos_sys_wasm_fs_*_async) on its
 * loop instead, so its loop keeps serving while a file request is
 * outstanding. */
#ifndef WASMOS_LIBC_UNISTD_H
#define WASMOS_LIBC_UNISTD_H

#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* `whence` selectors for lseek, passed through to the FS manager unchanged. */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
/* The three reserved descriptors. read(STDIN_FILENO) and write(STDOUT_FILENO /
 * STDERR_FILENO) bypass the FS manager and go straight to the console host
 * calls; the reverse pairings (write to stdin, read from stdout/stderr) fail
 * with WASMOS_ERR_FS_BAD_FD. They are not FS descriptors: close() on them is an ordinary FS
 * request and does not close the console. */
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* HOW FAILURE IS REPORTED, for every declaration below.
 *
 * Test `< 0`, never `== -1`. A failure is a NEGATIVE packed code
 * (abi/errors.yaml) naming why the call failed: the code fs-manager answered
 * with (a missing path, a full open-file table and an I/O error are
 * distinguishable); WASMOS_PEER_GONE when fs-manager has ended or ends before
 * it answers; WASMOS_ERR_FS_NOT_READY when there is no fs-manager to ask or
 * libc's endpoint cannot be set up; the code of the fs channel's open when
 * libc's channel to fs-manager cannot be opened (wasmos/libsys.h, "The libsys
 * fs layer"); WASMOS_ERR_FS_BACKEND_IPC when an answer is malformed (a count
 * larger than asked for); WASMOS_ERR_FS_BUFFER when a result cannot be copied
 * out of libc's read buffer; WASMOS_NOMEM; or, when this library rejects the
 * call before any request, WASMOS_ERR_FS_BAD_ARGS (a NULL pointer, an empty
 * path, unsupported flags), WASMOS_ERR_FS_BAD_FD (a console descriptor used
 * the wrong way), WASMOS_ERR_FS_RANGE or WASMOS_ERR_FS_PATH_TOO_LONG (paths
 * one request cannot carry).
 *
 * POSIX spells every failure as -1 with errno. This does not: the reason is the
 * return value (AGENTS.md on bare -1 at a subsystem boundary).
 * `wasmos_strerror` renders a packed code. */

/* Close an FS descriptor. Returns 0 on success, or the packed reason when the
 * FS manager is unreachable or refuses the close. */
int close(int fd);
/* Read up to `count` bytes into `buf`, at most WASMOS_SYS_FS_IO_MAX per request.
 * `buf` is borrowed for the call. Returns the number of bytes read (0 at end of
 * file; a short count when the file ends mid-request, when a stream has no
 * more yet, or when the fs layer shortened a request to a slice because the
 * loop's read buffer is held or cannot be had -- so only 0 is the end), or the
 * packed
 * reason for a NULL `buf`, a stdout/stderr descriptor, or a failure with
 * nothing read yet — a failure part-way through still reports the bytes
 * already delivered. count == 0 returns 0 without contacting the FS manager.
 * Waits on libc's private loop for each chunk's answer. A read on STDIN_FILENO instead takes the
 * console path, which delivers at most one byte per call and returns 0 when no input is waiting — a
 * 0 there means "nothing buffered", not end of input. */
ssize_t read(int fd, void* buf, size_t count);
/* Write up to `count` bytes from `buf`, at most WASMOS_SYS_FS_IO_MAX per request.
 * `buf` is borrowed for the call. Returns the number of bytes accepted (a short
 * count when the FS manager stops accepting), or the packed reason for a NULL
 * `buf`, a stdin descriptor, or a failure with nothing written yet. count == 0 returns 0.
 * A console write reports `count` on success regardless of the host call's own
 * return, since wasmos_console_write reports status, not a byte count. */
ssize_t write(int fd, const void* buf, size_t count);
/* Open `path` with the fcntl.h flags. Only O_RDONLY/O_WRONLY/O_RDWR plus
 * O_CREAT/O_APPEND/O_TRUNC/O_NOFOLLOW are accepted; any other bit, a nonsensical access
 * mode, or O_APPEND/O_TRUNC on a read-only open is rejected with
 * WASMOS_ERR_FS_BAD_ARGS before any IPC. The variadic mode argument of POSIX open() is accepted and
 * ignored. Returns the FS manager's descriptor on success, or the packed reason the backend gave on
 * failure. */
int open(const char* path, int flags, ...);
/* Reposition the descriptor. `offset` must fit in int32 (the IPC argument
 * width); a wider value is refused with WASMOS_ERR_FS_RANGE without contacting
 * the FS manager. Returns the resulting absolute offset, or the packed reason -- also
 * negative -- when the FS manager refuses the seek. */
off_t lseek(int fd, off_t offset, int whence);
/* Fill *st (st_size and st_mode only) for `path`, following a symbolic link at
 * any component. Returns 0 on success, or the packed reason (WASMOS_ERR_FS_BAD_ARGS
 * on a NULL argument), leaving *st untouched on failure. */
int stat(const char* path, struct stat* st);
/* stat() that reports a symbolic link named by the last component itself:
 * st_mode S_IFLNK and st_size the target's length. */
int lstat(const char* path, struct stat* st);
/* Create a symbolic link at `link_path` holding `target` verbatim. The target
 * need not exist; a relative one is resolved from the link's directory when
 * the link is followed. Returns 0, or the packed reason: FS_EXISTS when
 * `link_path` names an entry, FS_UNSUPPORTED on a filesystem with no links
 * (FAT). */
int symlink(const char* target, const char* link_path);
/* Copy the target of the symbolic link `path` into `buf`, at most `size` bytes
 * and with no NUL appended, as POSIX readlink(2) does. Returns the bytes
 * copied, or the packed reason (WASMOS_ERR_FS_BAD_ARGS on a NULL or zero-length
 * argument):
 * FS_NOT_SYMLINK when the last component is not a link. */
ssize_t readlink(const char* path, char* buf, size_t size);
/* Remove a file. Returns 0 on success, or the packed reason on failure. */
int unlink(const char* path);

/* Rename or move `old_path` to `new_path` within one mount.  0 on success, the
 * packed reason otherwise.  An existing destination FILE is replaced, as POSIX requires, and
 * its data is released; an existing destination DIRECTORY is refused, because
 * freeing what it contains would be a recursive delete rather than a rename.
 * An open source or destination is refused (WASMOS_ERR_FS_BUSY): the backend's
 * descriptors record where a file's directory entry lives.  The file's data is
 * never copied -- only the directory entry changes. */
int rename(const char* old_path, const char* new_path);
/* Remove a directory. Returns 0 on success, or the packed reason on failure. */
int rmdir(const char* path);
/* List the FS manager's current directory into `buf`: one newline-terminated
 * entry per name, a directory's with a trailing '/' and a symbolic link's with
 * a trailing "/@", fetched chunk by chunk (FS_IPC_READDIR_REQ), each chunk
 * written straight into the rest of `buf`. The result is always
 * NUL-terminated. Returns the number of bytes written excluding the terminator,
 * or the packed reason on a NULL or zero-length buffer, a failed request, or a
 * buffer that holds not even the first line (WASMOS_ERR_FS_SPAN_TOO_SMALL). A
 * listing longer than `count` is truncated after the last whole line that
 * fits, and reported as the truncated length, not as an error. Returns once
 * the listing is complete. */
ssize_t listdir(char* buf, size_t count);

/* Block the calling thread for at least `seconds` seconds (the sched_sleep_ms
 * host call). Returns 0: no signal can end a sleep early, so no time is left
 * unslept. sleep(0) yields the CPU. */
unsigned int sleep(unsigned int seconds);
/* Block the calling thread for at least `usec` microseconds, rounded up to whole
 * milliseconds and then to scheduler ticks (WASMOS_SCHED_TICK_HZ), so even a
 * short sleep lasts at least one tick. Returns 0. usleep(0) yields the CPU. */
int usleep(useconds_t usec);

#ifdef __cplusplus
}
#endif

#endif
