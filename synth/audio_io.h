#ifndef AUDIO_IO_H
#define AUDIO_IO_H
#include <stddef.h>
#include <stdint.h>
// sound out and sound files, both by miniaudio

// SYNTH_WARN: something is wrong, SYNTH_STEP: how the loading goes, the next one takes its place.
// the library must not write into the output of the program that uses it
#ifdef SYNTH_LIVE
    #define SYNTH_LOG(...) fprintf(stderr, __VA_ARGS__)
    #define SYNTH_WARN SYNTH_LOG
    #define SYNTH_STEP SYNTH_LOG
#else
    #include "../misc/console.h"
    #define SYNTH_LOG(...) Console_Note(__VA_ARGS__)
    #define SYNTH_WARN(...) Console_Warn(__VA_ARGS__)
    #define SYNTH_STEP(...) Console_NoteAs("loading a soundfont", __VA_ARGS__)
#endif

// stereo floats. period: frames the device asks for at a time, it may take others. pull is called on the device's thread. latency: seconds from the call until its first sample is heard, about. 0 when there is no device
int AudioOut_Open(int rate, int period, void (*pull)(float* out, int frames), double* latency);
void AudioOut_Close(void);

typedef struct
{
    int16_t* pcm;               // interleaved, free() it
    uint64_t frames;
    uint32_t channels, rate;
    int hasLoop, rootKey;       // from the smpl chunk of a wav, rootKey -1: there is none
    uint32_t loopStart, loopEnd; // loopEnd is the last sample of the loop
} AudioFile;
int AudioFile_Decode(const void* data, size_t size, AudioFile* out); // wav or flac, 0 when it is neither
#endif
