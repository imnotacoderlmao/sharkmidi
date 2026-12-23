#ifndef BUILTIN_SYNTH_H
#define BUILTIN_SYNTH_H
#include <stdint.h>
// sharksynth (synth/sharksynth, it comes from APlusMidiPlayer), plays instead of KDMAPI while there are soundfonts loaded. it does not get events sent, it
// reads them from eventArr itself (synth/sharksynth/feed.h), and the playback thread follows the position it says it is at
#define SYNTH_MAX_LAYERS 1024
#ifdef BUILTIN_SYNTH
int Synth_IsFont(const char* path);                     // .sf2 or .sfz, in upper or lower case
void Synth_Init(char* const* paths, int count);         // comes first: reads sharksynth.conf, and loads these fonts, or without any the ones in there
void Synth_ReadConfig(void);                            // reads it again. its fonts count until others are dropped or they are unloaded, its buffer only from the start
int Synth_LoadFonts(char* const* paths, int count);     // instead of the ones before. when several have an instrument the first one plays it. 0: none could be loaded, nothing changes then
void Synth_UnloadFonts(void);
int Synth_Active(void);                                 // there are fonts
void Synth_Close(void);

// for the playback thread
void Synth_OpenMidi(void);                              // before the first Synth_Play of a midi
unsigned Synth_Play(int64_t tick);                      // from there on. returns what to ask Synth_Position for
void Synth_Pause(int paused);
void Synth_Stop(void);                                  // the midi can be freed after this
int Synth_Position(unsigned play, double* tick);        // what is heard right now. 0: nothing of it yet, 1: it stands still, 2: it moves

void Synth_Reset(void);                                 // drops all voices
int Synth_SetLayers(int layers);                        // voices per key, returns what it is now
int Synth_Layers(void);
int Synth_Voices(void);
float Synth_Load(void);                                 // time it takes to render, in % of the time there is
#else
static inline int Synth_IsFont(const char* path) { (void)path; return 0; }
static inline int Synth_LoadFonts(char* const* paths, int count) { (void)paths; (void)count; return 0; }
static inline void Synth_UnloadFonts(void) {}
static inline void Synth_Init(char* const* paths, int count) { (void)paths; (void)count; }
static inline void Synth_ReadConfig(void) {}
static inline int Synth_Active(void) { return 0; }
static inline void Synth_Close(void) {}
static inline void Synth_OpenMidi(void) {}
static inline unsigned Synth_Play(int64_t tick) { (void)tick; return 0; }
static inline void Synth_Pause(int paused) { (void)paused; }
static inline void Synth_Stop(void) {}
static inline int Synth_Position(unsigned play, double* tick) { (void)play; (void)tick; return 0; }
static inline void Synth_Reset(void) {}
static inline int Synth_SetLayers(int layers) { return layers; }
static inline int Synth_Layers(void) { return 0; }
static inline int Synth_Voices(void) { return 0; }
static inline float Synth_Load(void) { return 0.0f; }
#endif
#endif
