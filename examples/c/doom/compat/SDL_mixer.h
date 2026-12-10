/* SDL_mixer.h - stands in for SDL_mixer's header, which doomgeneric's
 * i_sound.c includes whenever FEATURE_SOUND is defined but uses nothing from.
 * The WASMOS port's sound module (doom_sound.c) mixes on its own and plays
 * through the audio service; there is no SDL. */
#ifndef WASMOS_DOOM_COMPAT_SDL_MIXER_H
#define WASMOS_DOOM_COMPAT_SDL_MIXER_H
#endif
