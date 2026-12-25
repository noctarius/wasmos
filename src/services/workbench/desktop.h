#ifndef WORKBENCH_DESKTOP_H
#define WORKBENCH_DESKTOP_H

/* desktop.h - the workbench's desktop: a window in the compositor's bottom
 * layer (GFX_WINDOW_FLAG_BOTTOM, ui_app_open_desktop) the size of the display,
 * showing a grid of icons -- Computer and User files, then the entries of the
 * desktop directory -- that open with a double click or Enter.
 * docs/architecture/20-graphics-framebuffer-and-compositor.md, "Workbench",
 * is the contract.
 *
 * The desktop holds no filesystem state of its own: the workbench's scan
 * lists the desktop directory (app_scan.c, APP_SCAN_DESKTOP) and hands each
 * listing over with desktop_set_listing. Opening an item is the workbench's
 * launch, asked for as the user's own action: through the `open` callback
 * with a package path and an argument list, or for a file other than a
 * package through `open_document` with its path. */

#include <stdint.h>

#include "app_scan.h"
#include "wasmos/libui.h"

/* The desktop directory the scan lists. */
#define DESKTOP_DIR "/user/desktop"

/* Start `package` (an absolute path) with the spawn argument list `args`
 * (`args_len` bytes, each argument NUL-terminated; 0 for none). */
typedef void (*desktop_open_fn)(const char* package, const char* args, uint32_t args_len);

/* Open the document at `path` (absolute) with the app that opens its type. */
typedef void (*desktop_open_document_fn)(const char* path);

/* Open the desktop window as a window of `app`. 0 once it is opening, -1 when
 * the window could not be set up. */
int32_t desktop_open(ui_app_t* app, desktop_open_fn open, desktop_open_document_fn open_document);

/* Take over `listing` (moved out; the caller's copy is left empty) and show
 * it; without a desktop window it is dropped. Logs `[workbench] desktop: <n>
 * items` when what is shown changes. */
void desktop_set_listing(desktop_listing_t* listing);

/* Whether the desktop window is set up (opening or open). */
int desktop_is_open(void);

/* Whether a listing is due: the desktop is open and its last listing is older
 * than the rescan period, or the user clicked it since. Call
 * desktop_scan_started when a scan that lists it begins. */
int desktop_scan_due(int32_t now_ticks);
void desktop_scan_started(int32_t now_ticks);

/* The app registry's listing changed to `generation`: every package on the
 * desktop is described again (APPREG_IPC_DESCRIBE_REQ), one at a time, and an
 * unverified one carries the open padlock, an altered one the crossed-out
 * padlock; one the naming rule renames shows under its file name, and one
 * whose icon the registry withholds shows the package icon. A package that
 * appears, or whose manifest reads differently at the next scan, is described
 * when it does. A registry bound anew describes every package again. Logs `[workbench] desktop
 * trust <path>: <trust>[ renamed][ unchecked][ withheld]` when a marked package's look changes. */
void desktop_registry_listing(uint32_t generation);

/* The registry's one describe slot (appreg_client_describe) is free again
 * after the workbench used it: the desktop goes on describing the packages it
 * has not been told about. */
void desktop_describe_more(void);

/* The app registry ended: its next listing describes every package again. */
void desktop_registry_gone(void);

/* Per pass of the owner's loop: a desktop window that failed or was closed is
 * torn down, so the app goes on without it. */
void desktop_tick(void);

#endif /* WORKBENCH_DESKTOP_H */
