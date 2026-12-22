#if defined(BUILTIN_SYNTH) || defined(SYNTH_LIVE)
#if defined(__GNUC__)
    #pragma GCC diagnostic ignored "-Wunused-function"
    #pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#define MA_NO_MP3
// not in this repo, see the Makefile. packages put it in either place
#if __has_include(<miniaudio.h>)
    #include <miniaudio.h>
#else
    #include <miniaudio/miniaudio.h>
#endif
#if MA_VERSION_MAJOR == 0 && (MA_VERSION_MINOR < 11 || (MA_VERSION_MINOR == 11 && MA_VERSION_REVISION < 18))
    #error "miniaudio is too old, it has to be 0.11.18 or newer"
#elif MA_VERSION_MAJOR == 0 && MA_VERSION_MINOR == 11 && MA_VERSION_REVISION < 23
    #define firstSampleOffset firstSampleByteOffset // their old names
    #define lastSampleOffset lastSampleByteOffset
#endif
#include "audio_io.h"

static ma_device device;
static int opened = 0;
static void (*pull_frames)(float* out, int frames);

static void device_callback(ma_device* d, void* out, const void* in, ma_uint32 frames)
{
    (void)d;
    (void)in;
    pull_frames((float*)out, (int)frames);
}

int AudioOut_Open(int rate, int period, void (*pull)(float* out, int frames), double* latency)
{
    if (opened) return 1;
    pull_frames = pull;
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = 2;
    config.sampleRate = (ma_uint32)rate;
    config.periodSizeInFrames = (ma_uint32)period;
    config.periods = 2;
    config.noPreSilencedOutputBuffer = MA_TRUE;
    config.noFixedSizedCallback = MA_TRUE;
    config.dataCallback = device_callback;
    config.pUserData = NULL;
    if (ma_device_init(NULL, &config, &device) != MA_SUCCESS) return 0;
    const double periods = device.playback.internalPeriods ? device.playback.internalPeriods : 2;
    *latency = (periods - 1) * device.playback.internalPeriodSizeInFrames / (double)device.playback.internalSampleRate;
    if (ma_device_start(&device) != MA_SUCCESS)
    {
        ma_device_uninit(&device);
        return 0;
    }
    SYNTH_LOG("audio: %s (%s), %u Hz\n", device.playback.name, ma_get_backend_name(device.pContext->backend), device.playback.internalSampleRate);
    opened = 1;
    return 1;
}

void AudioOut_Close(void)
{
    if (!opened) return;
    ma_device_uninit(&device);
    opened = 0;
}

int AudioFile_Decode(const void* data, size_t size, AudioFile* out)
{
    *out = (AudioFile){ .rootKey = -1 };
    unsigned int channels = 0, rate = 0;
    ma_uint64 frames = 0;
    ma_dr_wav wav;
    if (ma_dr_wav_init_memory_with_metadata(&wav, data, size, 0, NULL))
    {
        for (ma_uint32 i = 0; i < wav.metadataCount; i++)
        {
            if (wav.pMetadata[i].type != ma_dr_wav_metadata_type_smpl) continue;
            const ma_dr_wav_smpl* s = &wav.pMetadata[i].data.smpl;
            out->rootKey = (int)(s->midiUnityNote & 127);
            if (s->sampleLoopCount == 0 || !s->pLoops) continue;
            out->hasLoop = 1;
            out->loopStart = s->pLoops[0].firstSampleOffset;
            out->loopEnd = s->pLoops[0].lastSampleOffset;
        }
        frames = wav.totalPCMFrameCount;
        channels = wav.channels;
        rate = wav.sampleRate;
        out->pcm = channels && frames ? malloc((size_t)frames * channels * sizeof(int16_t)) : NULL;
        if (out->pcm) frames = ma_dr_wav_read_pcm_frames_s16(&wav, frames, out->pcm);
        ma_dr_wav_uninit(&wav);
    }
    else
    {
        ma_int16* pcm = ma_dr_flac_open_memory_and_read_pcm_frames_s16(data, size, &channels, &rate, &frames, NULL);
        out->pcm = pcm; // from malloc, miniaudio has no other allocator here
    }
    out->frames = frames;
    out->channels = channels;
    out->rate = rate;
    if (out->pcm && frames && channels && rate) return 1;
    free(out->pcm);
    out->pcm = NULL;
    return 0;
}
#endif
