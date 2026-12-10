/* test_audio_client_abi.c - pins the wasm32 layout of the audio descriptors
 * both client bindings write and the service and drivers read: the C records in
 * wasmos_driver_abi.h, which wasmos/audio_client.h fills, against the sizes
 * driver.zig asserts for its mirrors (AudioStreamOpen, PcmStreamOpen). It also
 * compiles audio_client.h and midi_client.h for wasm32, the only target they
 * are used on. Never linked; the assertions are the whole test. */
#include <stddef.h>

#include "wasmos/audio_client.h"
#include "wasmos/midi_client.h"

_Static_assert(sizeof(wasmos_audio_stream_open_t) == 32,
               "wasmos_audio_stream_open_t disagrees with driver.zig AudioStreamOpen (32)");
_Static_assert(sizeof(wasmos_pcm_stream_open_t) == 36,
               "wasmos_pcm_stream_open_t disagrees with driver.zig PcmStreamOpen (36)");
_Static_assert(offsetof(wasmos_audio_stream_open_t, ring_bytes) == 28,
               "the ring fields close the audio descriptor");
_Static_assert(offsetof(wasmos_pcm_stream_open_t, period_bytes) == 16,
               "period_bytes follows the format fields");
