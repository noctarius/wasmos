/* fs_manager_path.h - path joining, routing and symbolic-link splicing for the
 * FS manager service. Pure string work: no IPC, no transfer buffers, no backend
 * table, so tests/unit/test_fs_manager_path.c links this file alone. */
#ifndef WASMOS_FS_MANAGER_PATH_H
#define WASMOS_FS_MANAGER_PATH_H

#include <stdint.h>

/* Resolve `arg` against the absolute VFS working directory `cwd`, writing the
 * canonical absolute result into out_path.
 *
 * The working directory is a full VFS path ("/", "/wfs", "/wfs/docs"): fs-manager
 * owns it, and every path a client names is made absolute here before it is
 * routed to a mount. That is what makes a relative name mean the same thing for
 * a spawned child as for its spawner, and what stops a name from reaching a
 * backend that never held the directory it was typed in.
 *
 * `arg` beginning with '/' replaces cwd outright; otherwise it extends it. "."
 * and "" keep the directory, ".." pops one segment and cannot escape the root,
 * and repeated or trailing slashes collapse. The result never has a trailing
 * slash except for the root itself.
 *
 * Returns 1 on success. Returns 0 on a NULL argument, an out_cap below 2, a cwd
 * that is not absolute, or a result that does not fit: the join REFUSES rather
 * than truncating, because a truncated path names a different file that the
 * caller would then open unknowingly.
 *
 * On a refusal out_path is never left holding a PARTIAL path. The join builds
 * its result in place, so it may already have written when it discovers the
 * result does not fit; it clears out_path before giving up. A caller that
 * ignores the return therefore sees an empty string rather than a prefix, which
 * is the same hazard the refusal exists to prevent. (out_path is untouched when
 * the arguments are rejected before any write.) */
int32_t fsmgr_cwd_join(const char* cwd, const char* arg, char* out_path, int32_t out_cap);

/* Whether `path` lies inside the mount rooted at `mount`, on a whole-segment
 * boundary -- the same rule routing matches on, so that the two cannot disagree
 * about who owns a path. "/wfsx" is not inside "/wfs".
 *
 * A path that IS the mount counts as inside it: a client standing exactly on a
 * mount point is standing in that mount. The root contains every absolute path.
 * Trailing slashes on `mount` are ignored, and the comparison is ASCII
 * case-insensitive, matching how mount paths are normalized on registration.
 *
 * Returns 1 when contained, 0 otherwise -- including for any input that is not
 * an absolute path, which is not a containment question that can be answered.
 * Answering "not contained" for a path that cannot be evaluated would let a live
 * mount be removed, so unanswerable and outside deliberately share the refusal.
 *
 * This is the predicate an unmount refuses on: a mount is busy while a deeper
 * mount, an open file, or a client's working directory is still inside it. */
int32_t fsmgr_path_is_within(const char* mount, const char* path);

/* Route the absolute `path` to the mount whose path is its LONGEST prefix on a
 * whole-segment boundary (ASCII case-insensitive), and write the tail that mount
 * serves into out_path, NUL-terminated; a path that is exactly its mount yields
 * "/". The root mount prefixes every path and strips nothing, so its tail is the
 * whole path. Of two equal mount paths the first listed wins.
 *
 * Returns 1 on a match, with *out_mount_index and *out_path_len set. Returns 0 --
 * leaving the outputs untouched -- when the path is relative, when no mount
 * prefixes it, or when the tail does not fit in out_path_cap. */
int32_t fsmgr_route_path_for_mounts(const char* path, int32_t path_len,
                                    const char* const* mount_paths, int32_t mount_count,
                                    int32_t* out_mount_index, char* out_path, int32_t out_path_cap,
                                    int32_t* out_path_len);

/* Splice a symbolic link's target into the path whose walk met it
 * (docs/architecture/18-filesystem-stack.md, "Symbolic Links").
 *
 * `abs_path` is the canonical absolute VFS path that was routed, and
 * `mount_consumed` the bytes of it the owning mount accounted for (0 for the
 * root mount, otherwise the mount path's length): the backend saw the tail that
 * starts there. `consumed` is the backend's FS_IPC_SYMLINK_REDIRECT arg0, the
 * bytes of that tail up to and including the link's name; it must end on a
 * segment boundary. `target` holds `target_len` bytes of the link's text, not
 * NUL-terminated.
 *
 * An absolute target replaces everything up to and including the link; a
 * relative one replaces only the link's own name, so it is read from the link's
 * directory. What followed the link is appended either way. The result is
 * normalized lexically, as fsmgr_cwd_join does: "." is dropped, ".." pops the
 * segment before it and cannot escape the root. It is an absolute VFS path again,
 * ready to be routed, possibly to another mount.
 *
 * Returns 0 with out_path set. Returns WASMOS_ERR_FS_NOT_FOUND for an empty
 * target, which names nothing (as on Linux); WASMOS_ERR_FS_PATH_TOO_LONG when the
 * result does not fit in out_cap, leaving out_path empty rather than holding a
 * prefix; and WASMOS_ERR_FS_BAD_ARGS for a redirect that does not describe the
 * path (consumed outside the tail or not ending on a segment boundary). */
int32_t fsmgr_symlink_splice(const char* abs_path, int32_t mount_consumed, int32_t consumed,
                             const char* target, int32_t target_len, char* out_path,
                             int32_t out_cap);

#endif
