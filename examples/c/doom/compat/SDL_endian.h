/* SDL_endian.h - the byte-order helpers chocolate-doom's i_swap.h takes from
 * SDL, for the doom example alone.
 *
 * Both WASMOS guest targets are wasm32, which is little-endian (WebAssembly
 * core spec, "Memory Instructions"): the LE swaps are identities and the BE
 * swaps reverse the bytes. chocolate-doom's MIDI file reader (midifile.c)
 * uses the BE swaps for the big-endian fields of a Standard MIDI File. */
#ifndef WASMOS_DOOM_COMPAT_SDL_ENDIAN_H
#define WASMOS_DOOM_COMPAT_SDL_ENDIAN_H

#include <stdint.h>

#define SDL_LIL_ENDIAN 1234
#define SDL_BIG_ENDIAN 4321
#define SDL_BYTEORDER SDL_LIL_ENDIAN

#define SDL_SwapLE16(x) ((uint16_t)(x))
#define SDL_SwapLE32(x) ((uint32_t)(x))
#define SDL_SwapBE16(x) __builtin_bswap16((uint16_t)(x))
#define SDL_SwapBE32(x) __builtin_bswap32((uint32_t)(x))

#endif
