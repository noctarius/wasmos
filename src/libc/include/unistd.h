/* unistd.h - POSIX-like file I/O declarations backed by FS IPC (open/read/write/close). */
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
 * with -1. They are not FS descriptors: close() on them is an ordinary FS
 * request and does not close the console. */
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* HOW FAILURE IS REPORTED, for every declaration below.
 *
 * Test `< 0`, never `== -1`. A failure is always NEGATIVE, but it is one of two
 * things:
 *
 *   - a packed WASMOS_ERR_* code (abi/errors.yaml) when the FS manager refused
 *     the request, carrying WHY it was refused -- a missing path, a full
 *     open-file table and an I/O error are distinguishable;
 *   - a literal -1 when this library rejected the call before any IPC, on a
 *     NULL pointer, an unusable descriptor, or an out-of-range argument.
 *
 * POSIX spells both as -1. This does not, because discarding the backend's
 * reason left every caller able to say only "it failed" (see AGENTS.md on bare
 * -1 at a subsystem boundary). `wasmos_strerror` renders a packed code. */

/* Close an FS descriptor. Returns 0 on success, or the packed reason when the
 * FS manager is unreachable or answers with anything but a plain FS_IPC_RESP. */
int close(int fd);
/* Read up to `count` bytes into `buf`, in transfer-buffer-sized chunks.
 * `buf` is borrowed for the call. Returns the number of bytes read (0 at end of
 * file, and a short count when the file ends mid-request), or -1 for a NULL
 * `buf`, a stdout/stderr descriptor, or a failure with nothing read yet — a
 * failure part-way through still reports the bytes already delivered.
 * count == 0 returns 0 without contacting the FS manager. Blocks on the FS
 * round-trip. A read on STDIN_FILENO instead takes the console path, which
 * delivers at most one byte per call and returns 0 when no input is waiting —
 * a 0 there means "nothing buffered", not end of input. */
ssize_t read(int fd, void* buf, size_t count);
/* Write up to `count` bytes from `buf`, in transfer-buffer-sized chunks.
 * `buf` is borrowed for the call. Returns the number of bytes accepted (a short
 * count when the FS manager stops accepting), or -1 for a NULL `buf`, a stdin
 * descriptor, or a failure with nothing written yet. count == 0 returns 0.
 * A console write reports `count` on success regardless of the host call's own
 * return, since wasmos_console_write reports status, not a byte count. */
ssize_t write(int fd, const void* buf, size_t count);
/* Open `path` with the fcntl.h flags. Only O_RDONLY/O_WRONLY/O_RDWR plus
 * O_CREAT/O_APPEND/O_TRUNC/O_NOFOLLOW are accepted; any other bit, a nonsensical access
 * mode, or O_APPEND/O_TRUNC on a read-only open is rejected with -1 before any
 * IPC. The variadic mode argument of POSIX open() is accepted and ignored.
 * Returns the FS manager's descriptor on success, or the packed reason the
 * backend gave on failure. */
int open(const char* path, int flags, ...);
/* Reposition the descriptor. `offset` must fit in int32 (the IPC argument
 * width); a wider value is refused with (off_t)-1 without contacting the FS
 * manager. Returns the resulting absolute offset, or the packed reason -- also
 * negative -- when the FS manager refuses the seek. */
off_t lseek(int fd, off_t offset, int whence);
/* Fill *st (st_size and st_mode only) for `path`, following a symbolic link at
 * any component. Returns 0 on success, -1 on a NULL argument, or the packed
 * reason on an FS failure, leaving *st untouched. */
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
 * copied, -1 on a NULL or zero-length argument, or the packed reason:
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
 * a trailing "/@", fetched chunk by chunk
 * through one transfer buffer (FS_IPC_READDIR_REQ). The result is always
 * NUL-terminated. Returns the number of bytes written excluding the terminator,
 * or -1 on a NULL or zero-length buffer or a failed request. A listing longer
 * than `count` is truncated, possibly mid-line, and reported as the truncated
 * length, not as an error. Blocks until the listing is complete. */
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
