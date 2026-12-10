/* doom_port.h - what the port's parts share: the one event loop on the app's
 * endpoint (doom_wasmos.c), which doom_sound.c issues its requests through and
 * which delivers their answers, and the service-watch set on it. */
#ifndef WASMOS_DOOM_PORT_H
#define WASMOS_DOOM_PORT_H

#include <stdint.h>

#include "wasmos/libsys.h"

wasmos_sys_event_loop_t* doom_port_loop(void);
int32_t doom_port_endpoint(void);
wasmos_sys_svc_watch_set_t* doom_port_watches(void);

#endif
