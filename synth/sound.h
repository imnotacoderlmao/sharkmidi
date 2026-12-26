#ifndef SYNTH
#define SYNTH
#include "KDMAPI.h"
#include <stdatomic.h>
#include <stdint.h>

#define RINGBUFFER_SIZE 524288u
#define RINGBUFFER_MASK (RINGBUFFER_SIZE - 1u)

int Sound_Init(int singlethreaded);
void Sound_Close(void);
void AllNotesOFF(void);
int audiothread_entry(void);                       // 1 if the audio thread runs, 0 if there is no memory or thread for it (then send directly)
void audiothread_join(void);
void Sound_Start(void);                            // before the first event of a playback
void Sound_Send(const uint8_t* p, const uint8_t* end, double now, int singlethread); // sends the runs in [p, end), or gives them to the audio thread
void Sound_Flush(void);                               // a seek: what the audio thread has not sent yet is dropped
extern int issynthinitiated, singlethread, voicefetching;
#define LIMIT_USUAL 2
#define LIMIT_MOST 32
extern volatile int limitnotes; // how many notes for every sample a key gets at most, 0: all. for KDMAPI see limit.h, for the builtin synth feed.h
void Sound_SetLimit(int perSample);                   // as in the settings
void Sound_ToggleLimit(void);                         // between that and all notes
#endif