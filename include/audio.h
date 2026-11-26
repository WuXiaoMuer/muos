#ifndef MUOS_AUDIO_H
#define MUOS_AUDIO_H
#include "types.h"

/* Intel 82801AA AC'97 audio (QEMU `-device AC97`). */
bool_t audio_init(void);
bool_t audio_present(void);
void   audio_play_tone(void);   /* start/restart the looping 440Hz test tone */
void   audio_stop(void);
bool_t audio_is_playing(void);
void   audio_status(void);      /* serial dump of bus-master state */
void   audio_tick(void);        /* 100Hz: re-arm the descriptor list */

#endif
