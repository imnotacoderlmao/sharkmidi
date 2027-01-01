/* TinySoundFont - v0.9 - SoundFont2 synthesizer - https://github.com/schellingb/TinySoundFont
                                     no warranty implied; use at your own risk
   Do this:
      #define TSF_IMPLEMENTATION
   before you include this file in *one* C or C++ file to create the implementation.
   // i.e. it should look like this:
   #include ...
   #include ...
   #define TSF_IMPLEMENTATION
   #include "tsf.h"

   [OPTIONAL] #define TSF_NO_STDIO to remove stdio dependency
   [OPTIONAL] #define TSF_MALLOC, TSF_REALLOC, and TSF_FREE to avoid stdlib.h
   [OPTIONAL] #define TSF_MEMCPY, TSF_MEMSET to avoid string.h
   [OPTIONAL] #define TSF_POW, TSF_POWF, TSF_EXPF, TSF_LOG, TSF_TAN, TSF_LOG10, TSF_SQRT to avoid math.h

   NOT YET IMPLEMENTED
     - Better low-pass filter without lowering performance too much

   LICENSE (MIT)

   Copyright (C) 2017-2025 Bernhard Schelling
   Based on SFZero, Copyright (C) 2012 Steve Folta (https://github.com/stevefolta/SFZero)

   Permission is hereby granted, free of charge, to any person obtaining a copy of this
   software and associated documentation files (the "Software"), to deal in the Software
   without restriction, including without limitation the rights to use, copy, modify, merge,
   publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
   to whom the Software is furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in all
   copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
   INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
   PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
   LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
   TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
   USE OR OTHER DEALINGS IN THE SOFTWARE.

*/

#ifndef TSF_INCLUDE_TSF_INL
#define TSF_INCLUDE_TSF_INL

#ifdef __cplusplus
extern "C" {
#  define CPP_DEFAULT0 = 0
#else
#  define CPP_DEFAULT0
#endif

//define this if you want the API functions to be static
#ifdef TSF_STATIC
#define TSFDEF static
#else
#define TSFDEF extern
#endif

// The load functions will return a pointer to a struct tsf which all functions
// thereafter take as the first parameter.
// On error the tsf_load* functions will return NULL most likely due to invalid
// data (or if the file did not exist in tsf_load_filename).
typedef struct tsf tsf;

// Stream structure for the generic loading
struct tsf_stream
{
	// Custom data given to the functions as the first parameter
	void* data;

	// Function pointer will be called to read 'size' bytes into ptr (returns number of read bytes)
	int (*read)(void* data, void* ptr, unsigned int size);

	// Function pointer will be called to skip ahead over 'count' bytes (returns 1 on success, 0 on error)
	int (*skip)(void* data, unsigned int count);
};

// Generic SoundFont loading method using the stream structure above
TSFDEF tsf* tsf_load(struct tsf_stream* stream);

// Free the memory related to this tsf instance
TSFDEF void tsf_close(tsf* f);

// Returns the preset index from a bank and preset number, or -1 if it does not exist in the loaded SoundFont
TSFDEF int tsf_get_presetindex(const tsf* f, int bank, int preset_number);

// Supported output modes by the render methods
enum TSFOutputMode
{
	// Two channels with single left/right samples one after another
	TSF_STEREO_INTERLEAVED,
	// Two channels with all samples for the left channel first then right
	TSF_STEREO_UNWEAVED,
	// A single channel (stereo instruments are mixed into center)
	TSF_MONO
};

// Setup the parameters for the voice render methods
//   outputmode: if mono or stereo and how stereo channel data is ordered
//   samplerate: the number of samples per second (output frequency)
//   global_gain_db: volume gain in decibels (>0 means higher, <0 means lower)
TSFDEF void tsf_set_output(tsf* f, enum TSFOutputMode outputmode, int samplerate, float global_gain_db CPP_DEFAULT0);

#ifdef __cplusplus
#  undef CPP_DEFAULT0
}
#endif

// end header
// ---------------------------------------------------------------------------------------------------------
#endif //TSF_INCLUDE_TSF_INL

#ifdef TSF_IMPLEMENTATION
#undef TSF_IMPLEMENTATION

// The lower this block size is the more accurate the effects are.
// Increasing the value significantly lowers the CPU usage of the voice rendering.
// If LFO affects the low-pass filter it can be hearable even as low as 8.
#ifndef TSF_RENDER_EFFECTSAMPLEBLOCK
#define TSF_RENDER_EFFECTSAMPLEBLOCK 64
#endif

// When using tsf_render_short, to do the conversion a buffer of a fixed size is
// allocated on the stack. On low memory platforms this could be made smaller.
// Increasing this above 512 should not have a significant impact on performance.
// The value should be a multiple of TSF_RENDER_EFFECTSAMPLEBLOCK.
#ifndef TSF_RENDER_SHORTBUFFERBLOCK
#define TSF_RENDER_SHORTBUFFERBLOCK 512
#endif

// Grace release time for quick voice off (avoid clicking noise)
#define TSF_FASTRELEASETIME 0.01f

// The decibels an envelope falls in its decay or release time, and the shortest release (1/64 s), both as in FluidSynth
#define TSF_ENVELOPE_DB 96.0f
#define TSF_ENVELOPE_NEPERS (TSF_ENVELOPE_DB * 0.115129255f)
#define TSF_MINRELEASETIME 0.015625f

#if !defined(TSF_MALLOC) || !defined(TSF_FREE) || !defined(TSF_REALLOC)
#  include <stdlib.h>
#  define TSF_MALLOC  malloc
#  define TSF_FREE    free
#  define TSF_REALLOC realloc
#endif

#if !defined(TSF_MEMCPY) || !defined(TSF_MEMSET)
#  include <string.h>
#  define TSF_MEMCPY  memcpy
#  define TSF_MEMSET  memset
#endif

#if !defined(TSF_POW) || !defined(TSF_POWF) || !defined(TSF_EXPF) || !defined(TSF_LOG) || !defined(TSF_TAN) || !defined(TSF_LOG10) || !defined(TSF_SQRT)
#  include <math.h>
#  if !defined(__cplusplus) && !defined(NAN) && !defined(powf) && !defined(expf) && !defined(sqrtf)
#    define powf (float)pow // deal with old math.h
#    define expf (float)exp // files that come without
#    define sqrtf (float)sqrt // powf, expf and sqrtf
#  endif
#  define TSF_POW     pow
#  define TSF_POWF    powf
#  define TSF_EXPF    expf
#  define TSF_LOG     log
#  define TSF_TAN     tan
#  define TSF_LOG10   log10
#  define TSF_SQRTF   sqrtf
#endif

#ifndef TSF_NO_STDIO
#  include <stdio.h>
#endif

#define TSF_TRUE 1
#define TSF_FALSE 0
#define TSF_BOOL unsigned char
#define TSF_PI 3.14159265358979323846264338327950288
#define TSF_NULL 0

#ifdef __cplusplus
extern "C" {
#endif

typedef char tsf_fourcc[4];
typedef signed char tsf_s8;
typedef unsigned char tsf_u8;
typedef unsigned short tsf_u16;
typedef signed short tsf_s16;
typedef unsigned int tsf_u32;
typedef unsigned long long tsf_u64;
typedef char tsf_char20[20];

#define TSF_FourCCEquals(value1, value2) (value1[0] == value2[0] && value1[1] == value2[1] && value1[2] == value2[2] && value1[3] == value2[3])

struct tsf
{
	struct tsf_preset* presets;
	short* fontSamples; /* 16 bit as in the file, half the memory traffic of floats */
	const float* floatSamples; /* if set, read instead of fontSamples (see audio_loops.h) */
	struct tsf_voice* voices;
	struct tsf_channels* channels;

	int presetNum;
	int voiceNum;
	int maxVoiceNum;
	unsigned int voicePlayIndex;

	enum TSFOutputMode outputmode;
	float outSampleRate;
	float globalGainDB;
	int* refCount;
};

#ifndef TSF_NO_STDIO
static int tsf_stream_stdio_read(FILE* f, void* ptr, unsigned int size) { return (int)fread(ptr, 1, size, f); }
static int tsf_stream_stdio_skip(FILE* f, unsigned int count) { return !fseek(f, count, SEEK_CUR); }
#endif

struct tsf_stream_memory { const char* buffer; unsigned int total, pos; };

enum { TSF_LOOPMODE_NONE, TSF_LOOPMODE_CONTINUOUS, TSF_LOOPMODE_SUSTAIN };

enum { TSF_SEGMENT_NONE, TSF_SEGMENT_DELAY, TSF_SEGMENT_ATTACK, TSF_SEGMENT_HOLD, TSF_SEGMENT_DECAY, TSF_SEGMENT_SUSTAIN, TSF_SEGMENT_RELEASE, TSF_SEGMENT_DONE };

struct tsf_hydra
{
	struct tsf_hydra_phdr *phdrs; struct tsf_hydra_pbag *pbags; struct tsf_hydra_pmod *pmods;
	struct tsf_hydra_pgen *pgens; struct tsf_hydra_inst *insts; struct tsf_hydra_ibag *ibags;
	struct tsf_hydra_imod *imods; struct tsf_hydra_igen *igens; struct tsf_hydra_shdr *shdrs;
	int phdrNum, pbagNum, pmodNum, pgenNum, instNum, ibagNum, imodNum, igenNum, shdrNum;
};

union tsf_hydra_genamount { struct { tsf_u8 lo, hi; } range; tsf_s16 shortAmount; tsf_u16 wordAmount; };
struct tsf_hydra_phdr { tsf_char20 presetName; tsf_u16 preset, bank, presetBagNdx; tsf_u32 library, genre, morphology; };
struct tsf_hydra_pbag { tsf_u16 genNdx, modNdx; };
struct tsf_hydra_pmod { tsf_u16 modSrcOper, modDestOper; tsf_s16 modAmount; tsf_u16 modAmtSrcOper, modTransOper; };
struct tsf_hydra_pgen { tsf_u16 genOper; union tsf_hydra_genamount genAmount; };
struct tsf_hydra_inst { tsf_char20 instName; tsf_u16 instBagNdx; };
struct tsf_hydra_ibag { tsf_u16 instGenNdx, instModNdx; };
struct tsf_hydra_imod { tsf_u16 modSrcOper, modDestOper; tsf_s16 modAmount; tsf_u16 modAmtSrcOper, modTransOper; };
struct tsf_hydra_igen { tsf_u16 genOper; union tsf_hydra_genamount genAmount; };
struct tsf_hydra_shdr { tsf_char20 sampleName; tsf_u32 start, end, startLoop, endLoop, sampleRate; tsf_u8 originalPitch; tsf_s8 pitchCorrection; tsf_u16 sampleLink, sampleType; };

#define TSFR(FIELD) stream->read(stream->data, &i->FIELD, sizeof(i->FIELD));
static void tsf_hydra_read_phdr(struct tsf_hydra_phdr* i, struct tsf_stream* stream) { TSFR(presetName) TSFR(preset) TSFR(bank) TSFR(presetBagNdx) TSFR(library) TSFR(genre) TSFR(morphology) }
static void tsf_hydra_read_pbag(struct tsf_hydra_pbag* i, struct tsf_stream* stream) { TSFR(genNdx) TSFR(modNdx) }
static void tsf_hydra_read_pmod(struct tsf_hydra_pmod* i, struct tsf_stream* stream) { TSFR(modSrcOper) TSFR(modDestOper) TSFR(modAmount) TSFR(modAmtSrcOper) TSFR(modTransOper) }
static void tsf_hydra_read_pgen(struct tsf_hydra_pgen* i, struct tsf_stream* stream) { TSFR(genOper) TSFR(genAmount) }
static void tsf_hydra_read_inst(struct tsf_hydra_inst* i, struct tsf_stream* stream) { TSFR(instName) TSFR(instBagNdx) }
static void tsf_hydra_read_ibag(struct tsf_hydra_ibag* i, struct tsf_stream* stream) { TSFR(instGenNdx) TSFR(instModNdx) }
static void tsf_hydra_read_imod(struct tsf_hydra_imod* i, struct tsf_stream* stream) { TSFR(modSrcOper) TSFR(modDestOper) TSFR(modAmount) TSFR(modAmtSrcOper) TSFR(modTransOper) }
static void tsf_hydra_read_igen(struct tsf_hydra_igen* i, struct tsf_stream* stream) { TSFR(genOper) TSFR(genAmount) }
static void tsf_hydra_read_shdr(struct tsf_hydra_shdr* i, struct tsf_stream* stream) { TSFR(sampleName) TSFR(start) TSFR(end) TSFR(startLoop) TSFR(endLoop) TSFR(sampleRate) TSFR(originalPitch) TSFR(pitchCorrection) TSFR(sampleLink) TSFR(sampleType) }
#undef TSFR

struct tsf_riffchunk { tsf_fourcc id; tsf_u32 size; };
struct tsf_envelope { float delay, attack, hold, decay, sustain, release, keynumToHold, keynumToDecay; };
struct tsf_voice_envelope { unsigned char segment, segmentIsExponential : 1, isAmpEnv : 1; union { short attackPart; /* of a modulation envelope */ tsf_u16 sends; /* of a volume envelope: what the voice sends to the effects, see tsf_sends. Here since the voice has no other gap in its first 128 bytes */ }; float level, slope, slopeBlock; int samplesUntilNextSegment; };
struct tsf_voice_lowpass { float QInv, a0, a1, b1, b2, z1, z2; TSF_BOOL active, isControlled; /* set by MIDI filter controllers: never shares a filter */ short controlCents; /* what they add to the cutoff */ };
struct tsf_voice_lfo { int samplesUntil; float level, delta; };

/* Modulators that are followed while playing (the others are worked out when loading, see tsf_mods): from velocity to volume, from mod wheel and channel pressure
   to vibrato, from CC91 to reverb and from CC93 to chorus */
enum { TSF_LIVE_VELOCITY, TSF_LIVE_WHEEL, TSF_LIVE_PRESSURE, TSF_LIVE_REVERB, TSF_LIVE_CHORUS, TSF_LIVE_MODS };

struct tsf_region
{
	int loop_mode;
	unsigned int sample_rate;
	unsigned char lokey, hikey, lovel, hivel;
	unsigned int group, offset, end, loop_start, loop_end;
	int transpose, tune, pitch_keycenter, pitch_keytrack;
	float attenuation, pan;
	float boost; /* dB, only from .sfz files: attenuation does not go below 0 */
	int chorusSend, reverbSend; /* 0.1 % */
	float live[TSF_LIVE_MODS]; /* amounts of the modulators that are followed while playing */
	struct tsf_envelope ampenv, modenv;
	int initialFilterQ, initialFilterFc;
	int modEnvToPitch, modEnvToFilterFc, modLfoToFilterFc, modLfoToVolume;
	float delayModLFO;
	int freqModLFO, modLfoToPitch;
	float delayVibLFO;
	int freqVibLFO, vibLfoToPitch;
	struct { float cutoff, modEnvToCutoff; int end, plain; } steady; /* for tsf_bus_add_steady; plain: neither an LFO nor pitch modulation */
};

struct tsf_preset
{
	tsf_char20 presetName;
	tsf_u16 preset, bank;
	struct tsf_region* regions;
	int regionNum;
};

#include <stddef.h>
struct tsf_voice
{
	/* The first 128 bytes hold everything a block of a steadily playing voice reads or writes. */
	struct tsf_region* region;
	double pitchRatio, sourceSamplePosition;
	int playingPreset;
	int fxPos; /* samples since the last effect-grid edge (0..63): envelopes/LFOs/filter update on a grid anchored at the voice's own start, not at each render call */
	unsigned int loopStart, loopEnd;
	float noteGain, panFactorLeft, panFactorRight;
	#define TSF_NOT_SOUNDED -1e30f /* lpFres of a voice that has not been rendered yet */
	float lpFres; /* cutoff (cents) the stored lowpass coefficients were built for; skips the rebuild when it has not moved */
	struct tsf_voice_envelope ampenv, modenv;
	struct tsf_voice_lowpass lowpass;
	/* used at note start, segment changes and by modulated voices */
	int playingKey, playingChannel, heldSustain;
	unsigned int playIndex;
	double pitchInputTimecents, pitchOutputFactor;
	float noteGainDB;
	struct tsf_envelope ampParams, modParams; /* envelope times of ampenv/modenv, see TSF_ENV_PARAMS */
	struct tsf_voice_lfo modlfo, viblfo;
	float vibToPitch; /* cents: the region's and what the mod wheel and the pressure add */
};
typedef char tsf_voice_hot_size_check[(offsetof(struct tsf_voice, playingKey) <= 128) ? 1 : -1];
#define TSF_ENV_PARAMS(e) ((e)->isAmpEnv ? &((struct tsf_voice*)((char*)(e) - offsetof(struct tsf_voice, ampenv)))->ampParams \
                                         : &((struct tsf_voice*)((char*)(e) - offsetof(struct tsf_voice, modenv)))->modParams)

struct tsf_channel
{
	unsigned short presetIndex, bank, pitchWheel, midiPan, midiVolume, midiExpression, midiRPN, midiData : 14, sustain : 1;
	float panOffset, gainDB, pitchRange, tuning;
};

struct tsf_channels
{
	void (*setupVoice)(tsf* f, struct tsf_voice* voice);
	int channelNum, activeChannel;
	struct tsf_channel channels[1];
};

static double tsf_timecents2Secsd(double timecents) { return TSF_POW(2.0, timecents / 1200.0); }
static float tsf_timecents2Secsf(float timecents) { return TSF_POWF(2.0f, timecents / 1200.0f); }
/* 2^x for float x: split x = n + f with f in [-0.5,0.5], degree-7 Taylor of e^(f ln2) (max relative error 7e-9, far below float eps), scale by 2^n. */
static float tsf_fexp2(float x)
{
	if (x < -126.f) x = -126.f; else if (x > 126.f) x = 126.f;
	int n = (int)(x + (x >= 0 ? 0.5f : -0.5f));
	double y = (double)(x - (float)n) * 0.6931471805599453;
	double p = 1.0 + y * (1.0 + y * (0.5 + y * (1.0 / 6 + y * (1.0 / 24 + y * (1.0 / 120 + y * (1.0 / 720 + y * (1.0 / 5040)))))));
	union { float f; unsigned int u; } sc; sc.u = (unsigned int)(n + 127) << 23;
	return (float)p * sc.f;
}
static float tsf_cents2Hertz(float cents) { return 8.176f * tsf_fexp2(cents / 1200.0f); }
/* Pitch of a key in cents: the scale tuning only applies to the distance from the root key, not to the region's tuning. */
static double tsf_region_cents(const struct tsf_region* r, int key) { return 100.0 * r->pitch_keycenter + (double)(key - r->pitch_keycenter) * r->pitch_keytrack + 100.0 * r->transpose + r->tune; }
#ifdef STB_VORBIS_INCLUDE_STB_VORBIS_H
#define TSF_PREFILTER_DB 0.0f /* decoded samples are not filtered */
#else
#define TSF_PREFILTER_DB 2.4988f /* what tsf_prefilter takes away: 1 / TSF_PREFILTER_SCALE */
#endif
/* 1/Q of the lowpass. A generator of 0 means a filter without a peak, Q = -3.01 dB. The other half of the generator's meaning: it also lowers the volume by half of the peak. */
static float tsf_region_qinv(const struct tsf_region* r) { return TSF_POWF(10.0f, (3.01f - 0.1f * r->initialFilterQ) / 20.0f); }
static float tsf_region_gainDB(const struct tsf_region* r) { return r->boost - r->attenuation - 0.05f * r->initialFilterQ + TSF_PREFILTER_DB; }
/* Constant power panning, pan: -0.5 to 0.5 */
static void tsf_pan_factors(float pan, float* left, float* right)
{
	const float at = (pan <= -0.5f ? 0.0f : pan >= 0.5f ? 1.0f : pan + 0.5f) * 1.57079632679f;
	*left = (pan >= 0.5f ? 0.0f : cosf(at)); *right = (pan <= -0.5f ? 0.0f : sinf(at));
}
/* Voices are mixed into TSF_MIX_PARTS buffers: left, right, and the mono inputs of the reverb and the chorus. They follow each other TSF_MIX_STRIDE samples
   apart, which is a bit more than a block so that none are 4 KB apart. */
#define TSF_MIX_PARTS 4
#define TSF_MIX_STRIDE 560
#define TSF_MIX_SIZE (TSF_MIX_PARTS * TSF_MIX_STRIDE)
/* What a voice sends to the effects, 0 to 1 each: reverb in the low byte, chorus in the high one, as square roots */
static tsf_u16 tsf_sends(float reverb, float chorus)
{
	reverb = (reverb < 0.0f ? 0.0f : reverb > 1.0f ? 1.0f : reverb); chorus = (chorus < 0.0f ? 0.0f : chorus > 1.0f ? 1.0f : chorus);
	return (tsf_u16)((int)(TSF_SQRTF(reverb) * 255.0f + 0.5f) | (int)(TSF_SQRTF(chorus) * 255.0f + 0.5f) << 8);
}
static float tsf_send_reverb(tsf_u16 sends) { float x = (sends & 255) * (1.0f / 255.0f); return x * x; }
static float tsf_send_chorus(tsf_u16 sends) { float x = (sends >> 8) * (1.0f / 255.0f); return x * x; }
static float tsf_decibelsToGain(float db) { return (db > -100.f ? TSF_POWF(10.0f, db * 0.05f) : 0); }
static float tsf_gainToDecibels(float gain) { return (gain <= .00001f ? -100.f : (float)(20.0 * TSF_LOG10(gain))); }

static TSF_BOOL tsf_riffchunk_read(struct tsf_riffchunk* parent, struct tsf_riffchunk* chunk, struct tsf_stream* stream)
{
	TSF_BOOL IsRiff, IsList;
	if (parent && sizeof(tsf_fourcc) + sizeof(tsf_u32) > parent->size) return TSF_FALSE;
	if (!stream->read(stream->data, &chunk->id, sizeof(tsf_fourcc)) || *chunk->id <= ' ' || *chunk->id >= 'z') return TSF_FALSE;
	if (!stream->read(stream->data, &chunk->size, sizeof(tsf_u32))) return TSF_FALSE;
	if (parent && sizeof(tsf_fourcc) + sizeof(tsf_u32) + chunk->size > parent->size) return TSF_FALSE;
	if (parent) parent->size -= sizeof(tsf_fourcc) + sizeof(tsf_u32) + chunk->size;
	IsRiff = TSF_FourCCEquals(chunk->id, "RIFF"), IsList = TSF_FourCCEquals(chunk->id, "LIST");
	if (IsRiff && parent) return TSF_FALSE; //not allowed
	if (!IsRiff && !IsList) return TSF_TRUE; //custom type without sub type
	if (!stream->read(stream->data, &chunk->id, sizeof(tsf_fourcc)) || *chunk->id <= ' ' || *chunk->id >= 'z') return TSF_FALSE;
	chunk->size -= sizeof(tsf_fourcc);
	return TSF_TRUE;
}

static void tsf_region_clear(struct tsf_region* i, TSF_BOOL for_relative)
{
	TSF_MEMSET(i, 0, sizeof(struct tsf_region));
	i->hikey = i->hivel = 127;
	i->pitch_keycenter = 60; // C4
	if (for_relative) return;

	i->pitch_keytrack = 100;

	i->pitch_keycenter = -1;

	// SF2 defaults in timecents.
	i->ampenv.delay = i->ampenv.attack = i->ampenv.hold = i->ampenv.decay = i->ampenv.release = -12000.0f;
	i->modenv.delay = i->modenv.attack = i->modenv.hold = i->modenv.decay = i->modenv.release = -12000.0f;

	i->initialFilterFc = 13500;

	i->delayModLFO = -12000.0f;
	i->delayVibLFO = -12000.0f;
}

static void tsf_region_operator(struct tsf_region* region, tsf_u16 genOper, union tsf_hydra_genamount* amount, struct tsf_region* merge_region)
{
	enum
	{
		_GEN_TYPE_MASK       = 0x0F,
		GEN_FLOAT            = 0x01,
		GEN_INT              = 0x02,
		GEN_UINT_ADD         = 0x03,
		GEN_UINT_ADD15       = 0x04,
		GEN_KEYRANGE         = 0x05,
		GEN_VELRANGE         = 0x06,
		GEN_LOOPMODE         = 0x07,
		GEN_GROUP            = 0x08,
		GEN_KEYCENTER        = 0x09,

		_GEN_LIMIT_MASK      = 0xF0,
		GEN_INT_LIMIT12K     = 0x10, //min -12000, max 12000
		GEN_INT_LIMITFC      = 0x20, //min 1500, max 13500
		GEN_INT_LIMITQ       = 0x30, //min 0, max 960
		GEN_INT_LIMIT960     = 0x40, //min -960, max 960
		GEN_INT_LIMIT16K4500 = 0x50, //min -16000, max 4500
		GEN_FLOAT_LIMIT12K5K = 0x60, //min -12000, max 5000
		GEN_FLOAT_LIMIT12K8K = 0x70, //min -12000, max 8000
		GEN_FLOAT_LIMIT1200  = 0x80, //min -1200, max 1200
		GEN_FLOAT_LIMITPAN   = 0x90, //* .001f, min -.5f, max .5f,
		GEN_FLOAT_LIMITATTN  = 0xA0, //* .04f (0.1 dB, times the 0.4 that EMU hardware makes of it), min -57.6, max 57.6; below 0 it can only make up for what the velocity takes away
		GEN_FLOAT_MAX1000    = 0xB0, //min 0, max 1000
		GEN_FLOAT_MAX1440    = 0xC0, //min 0, max 1440

		_GEN_MAX = 59
	};
	#define _TSFREGIONOFFSET(TYPE, FIELD) (unsigned char)(((TYPE*)&((struct tsf_region*)0)->FIELD) - (TYPE*)0)
	#define _TSFREGIONENVOFFSET(TYPE, ENV, FIELD) (unsigned char)(((TYPE*)&((&(((struct tsf_region*)0)->ENV))->FIELD)) - (TYPE*)0)
	static const struct { unsigned char mode, offset; } genMetas[_GEN_MAX] =
	{
		{ GEN_UINT_ADD                     , _TSFREGIONOFFSET(unsigned int, offset               ) }, // 0 StartAddrsOffset
		{ GEN_UINT_ADD                     , _TSFREGIONOFFSET(unsigned int, end                  ) }, // 1 EndAddrsOffset
		{ GEN_UINT_ADD                     , _TSFREGIONOFFSET(unsigned int, loop_start           ) }, // 2 StartloopAddrsOffset
		{ GEN_UINT_ADD                     , _TSFREGIONOFFSET(unsigned int, loop_end             ) }, // 3 EndloopAddrsOffset
		{ GEN_UINT_ADD15                   , _TSFREGIONOFFSET(unsigned int, offset               ) }, // 4 StartAddrsCoarseOffset
		{ GEN_INT   | GEN_INT_LIMIT12K     , _TSFREGIONOFFSET(         int, modLfoToPitch        ) }, // 5 ModLfoToPitch
		{ GEN_INT   | GEN_INT_LIMIT12K     , _TSFREGIONOFFSET(         int, vibLfoToPitch        ) }, // 6 VibLfoToPitch
		{ GEN_INT   | GEN_INT_LIMIT12K     , _TSFREGIONOFFSET(         int, modEnvToPitch        ) }, // 7 ModEnvToPitch
		{ GEN_INT   | GEN_INT_LIMITFC      , _TSFREGIONOFFSET(         int, initialFilterFc      ) }, // 8 InitialFilterFc
		{ GEN_INT   | GEN_INT_LIMITQ       , _TSFREGIONOFFSET(         int, initialFilterQ       ) }, // 9 InitialFilterQ
		{ GEN_INT   | GEN_INT_LIMIT12K     , _TSFREGIONOFFSET(         int, modLfoToFilterFc     ) }, //10 ModLfoToFilterFc
		{ GEN_INT   | GEN_INT_LIMIT12K     , _TSFREGIONOFFSET(         int, modEnvToFilterFc     ) }, //11 ModEnvToFilterFc
		{ GEN_UINT_ADD15                   , _TSFREGIONOFFSET(unsigned int, end                  ) }, //12 EndAddrsCoarseOffset
		{ GEN_INT   | GEN_INT_LIMIT960     , _TSFREGIONOFFSET(         int, modLfoToVolume       ) }, //13 ModLfoToVolume
		{ 0                                , (0                                                  ) }, //   Unused
		{ GEN_INT                          , _TSFREGIONOFFSET(         int, chorusSend           ) }, //15 ChorusEffectsSend
		{ GEN_INT                          , _TSFREGIONOFFSET(         int, reverbSend           ) }, //16 ReverbEffectsSend
		{ GEN_FLOAT | GEN_FLOAT_LIMITPAN   , _TSFREGIONOFFSET(       float, pan                  ) }, //17 Pan
		{ 0                                , (0                                                  ) }, //   Unused
		{ 0                                , (0                                                  ) }, //   Unused
		{ 0                                , (0                                                  ) }, //   Unused
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K5K , _TSFREGIONOFFSET(       float, delayModLFO          ) }, //21 DelayModLFO
		{ GEN_INT   | GEN_INT_LIMIT16K4500 , _TSFREGIONOFFSET(         int, freqModLFO           ) }, //22 FreqModLFO
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K5K , _TSFREGIONOFFSET(       float, delayVibLFO          ) }, //23 DelayVibLFO
		{ GEN_INT   | GEN_INT_LIMIT16K4500 , _TSFREGIONOFFSET(         int, freqVibLFO           ) }, //24 FreqVibLFO
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K5K , _TSFREGIONENVOFFSET(    float, modenv, delay        ) }, //25 DelayModEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K8K , _TSFREGIONENVOFFSET(    float, modenv, attack       ) }, //26 AttackModEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K5K , _TSFREGIONENVOFFSET(    float, modenv, hold         ) }, //27 HoldModEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K8K , _TSFREGIONENVOFFSET(    float, modenv, decay        ) }, //28 DecayModEnv
		{ GEN_FLOAT | GEN_FLOAT_MAX1000    , _TSFREGIONENVOFFSET(    float, modenv, sustain      ) }, //29 SustainModEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K8K , _TSFREGIONENVOFFSET(    float, modenv, release      ) }, //30 ReleaseModEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT1200  , _TSFREGIONENVOFFSET(    float, modenv, keynumToHold ) }, //31 KeynumToModEnvHold
		{ GEN_FLOAT | GEN_FLOAT_LIMIT1200  , _TSFREGIONENVOFFSET(    float, modenv, keynumToDecay) }, //32 KeynumToModEnvDecay
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K5K , _TSFREGIONENVOFFSET(    float, ampenv, delay        ) }, //33 DelayVolEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K8K , _TSFREGIONENVOFFSET(    float, ampenv, attack       ) }, //34 AttackVolEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K5K , _TSFREGIONENVOFFSET(    float, ampenv, hold         ) }, //35 HoldVolEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K8K , _TSFREGIONENVOFFSET(    float, ampenv, decay        ) }, //36 DecayVolEnv
		{ GEN_FLOAT | GEN_FLOAT_MAX1440    , _TSFREGIONENVOFFSET(    float, ampenv, sustain      ) }, //37 SustainVolEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT12K8K , _TSFREGIONENVOFFSET(    float, ampenv, release      ) }, //38 ReleaseVolEnv
		{ GEN_FLOAT | GEN_FLOAT_LIMIT1200  , _TSFREGIONENVOFFSET(    float, ampenv, keynumToHold ) }, //39 KeynumToVolEnvHold
		{ GEN_FLOAT | GEN_FLOAT_LIMIT1200  , _TSFREGIONENVOFFSET(    float, ampenv, keynumToDecay) }, //40 KeynumToVolEnvDecay
		{ 0                                , (0                                                  ) }, //   Instrument (special)
		{ 0                                , (0                                                  ) }, //   Reserved
		{ GEN_KEYRANGE                     , (0                                                  ) }, //43 KeyRange
		{ GEN_VELRANGE                     , (0                                                  ) }, //44 VelRange
		{ GEN_UINT_ADD15                   , _TSFREGIONOFFSET(unsigned int, loop_start           ) }, //45 StartloopAddrsCoarseOffset
		{ 0                                , (0                                                  ) }, //46 Keynum (special)
		{ 0                                , (0                                                  ) }, //47 Velocity (special)
		{ GEN_FLOAT | GEN_FLOAT_LIMITATTN  , _TSFREGIONOFFSET(       float, attenuation          ) }, //48 InitialAttenuation
		{ 0                                , (0                                                  ) }, //   Reserved
		{ GEN_UINT_ADD15                   , _TSFREGIONOFFSET(unsigned int, loop_end             ) }, //50 EndloopAddrsCoarseOffset
		{ GEN_INT                          , _TSFREGIONOFFSET(         int, transpose            ) }, //51 CoarseTune
		{ GEN_INT                          , _TSFREGIONOFFSET(         int, tune                 ) }, //52 FineTune
		{ 0                                , (0                                                  ) }, //   SampleID (special)
		{ GEN_LOOPMODE                     , _TSFREGIONOFFSET(         int, loop_mode            ) }, //54 SampleModes
		{ 0                                , (0                                                  ) }, //   Reserved
		{ GEN_INT                          , _TSFREGIONOFFSET(         int, pitch_keytrack       ) }, //56 ScaleTuning
		{ GEN_GROUP                        , _TSFREGIONOFFSET(unsigned int, group                ) }, //57 ExclusiveClass
		{ GEN_KEYCENTER                    , _TSFREGIONOFFSET(         int, pitch_keycenter      ) }, //58 OverridingRootKey
	};
	#undef _TSFREGIONOFFSET
	#undef _TSFREGIONENVOFFSET
	if (amount)
	{
		int offset;
		if (genOper >= _GEN_MAX) return;
		offset = genMetas[genOper].offset;
		switch (genMetas[genOper].mode & _GEN_TYPE_MASK)
		{
			case GEN_FLOAT:      ((       float*)region)[offset]  = amount->shortAmount;     return;
			case GEN_INT:        ((         int*)region)[offset]  = amount->shortAmount;     return;
			case GEN_UINT_ADD:   ((unsigned int*)region)[offset] += amount->shortAmount;     return;
			case GEN_UINT_ADD15: ((unsigned int*)region)[offset] += amount->shortAmount<<15; return;
			case GEN_KEYRANGE:   region->lokey = amount->range.lo; region->hikey = amount->range.hi; return;
			case GEN_VELRANGE:   region->lovel = amount->range.lo; region->hivel = amount->range.hi; return;
			case GEN_LOOPMODE:   region->loop_mode       = ((amount->wordAmount&3) == 3 ? TSF_LOOPMODE_SUSTAIN : ((amount->wordAmount&3) == 1 ? TSF_LOOPMODE_CONTINUOUS : TSF_LOOPMODE_NONE)); return;
			case GEN_GROUP:      region->group           = amount->wordAmount;  return;
			case GEN_KEYCENTER:  region->pitch_keycenter = amount->shortAmount; return;
		}
	}
	else //merge regions and clamp values
	{
		for (genOper = 0; genOper != _GEN_MAX; genOper++)
		{
			int offset = genMetas[genOper].offset;
			switch (genMetas[genOper].mode & _GEN_TYPE_MASK)
			{
				case GEN_FLOAT:
				{
					float *val = &((float*)region)[offset], vfactor, vmin, vmax;
					*val += ((float*)merge_region)[offset];
					switch (genMetas[genOper].mode & _GEN_LIMIT_MASK)
					{
						case GEN_FLOAT_LIMIT12K5K: vfactor =   1.0f; vmin = -12000.0f; vmax = 5000.0f; break;
						case GEN_FLOAT_LIMIT12K8K: vfactor =   1.0f; vmin = -12000.0f; vmax = 8000.0f; break;
						case GEN_FLOAT_LIMIT1200:  vfactor =   1.0f; vmin =  -1200.0f; vmax = 1200.0f; break;
						case GEN_FLOAT_LIMITPAN:   vfactor = 0.001f; vmin =     -0.5f; vmax =    0.5f; break;
						case GEN_FLOAT_LIMITATTN:  vfactor =  0.04f; vmin =    -57.6f; vmax =   57.6f; break;
						case GEN_FLOAT_MAX1000:    vfactor =   1.0f; vmin =      0.0f; vmax = 1000.0f; break;
						case GEN_FLOAT_MAX1440:    vfactor =   1.0f; vmin =      0.0f; vmax = 1440.0f; break;
						default: continue;
					}
					*val *= vfactor;
					if      (*val < vmin) *val = vmin;
					else if (*val > vmax) *val = vmax;
					continue;
				}
				case GEN_INT:
				{
					int *val = &((int*)region)[offset], vmin, vmax;
					*val += ((int*)merge_region)[offset];
					switch (genMetas[genOper].mode & _GEN_LIMIT_MASK)
					{
						case GEN_INT_LIMIT12K:     vmin = -12000; vmax = 12000; break;
						case GEN_INT_LIMITFC:      vmin =   1500; vmax = 13500; break;
						case GEN_INT_LIMITQ:       vmin =      0; vmax =   960; break;
						case GEN_INT_LIMIT960:     vmin =   -960; vmax =   960; break;
						case GEN_INT_LIMIT16K4500: vmin = -16000; vmax =  4500; break;
						default: continue;
					}
					if      (*val < vmin) *val = vmin;
					else if (*val > vmax) *val = vmax;
					continue;
				}
				case GEN_UINT_ADD:
				{
					((unsigned int*)region)[offset] += ((unsigned int*)merge_region)[offset];
					continue;
				}
			}
		}
	}
}

/* Adds up the generators that can be added up, without their limits. */
static void tsf_region_add(struct tsf_region* region, const struct tsf_region* offset)
{
#define TSF_ADD(X) region->X += offset->X;
	TSF_ADD(offset) TSF_ADD(modLfoToPitch) TSF_ADD(vibLfoToPitch) TSF_ADD(modEnvToPitch) TSF_ADD(initialFilterFc) TSF_ADD(initialFilterQ) TSF_ADD(modLfoToFilterFc) TSF_ADD(modEnvToFilterFc)
	TSF_ADD(modLfoToVolume) TSF_ADD(chorusSend) TSF_ADD(reverbSend) TSF_ADD(pan) TSF_ADD(delayModLFO) TSF_ADD(freqModLFO) TSF_ADD(delayVibLFO) TSF_ADD(freqVibLFO) TSF_ADD(attenuation) TSF_ADD(transpose) TSF_ADD(tune)
	TSF_ADD(modenv.delay) TSF_ADD(modenv.attack) TSF_ADD(modenv.hold) TSF_ADD(modenv.decay) TSF_ADD(modenv.sustain) TSF_ADD(modenv.release)
	TSF_ADD(ampenv.delay) TSF_ADD(ampenv.attack) TSF_ADD(ampenv.hold) TSF_ADD(ampenv.decay) TSF_ADD(ampenv.sustain) TSF_ADD(ampenv.release)
#undef TSF_ADD
}

static void tsf_region_envtosecs(struct tsf_envelope* p, TSF_BOOL sustainIsGain)
{
	// EG times need to be converted from timecents to seconds.
	// Pin very short EG segments.  Timecents don't get to zero, and our EG is
	// happier with zero values.
	p->delay   = (p->delay   < -11950.0f ? 0.0f : tsf_timecents2Secsf(p->delay));
	p->attack  = (p->attack  < -11950.0f ? 0.0f : tsf_timecents2Secsf(p->attack));
	p->release = (p->release < -11950.0f ? 0.0f : tsf_timecents2Secsf(p->release));
	if (sustainIsGain && p->release < TSF_MINRELEASETIME) p->release = TSF_MINRELEASETIME;

	// If we have dynamic hold or decay times depending on key number we need
	// to keep the values in timecents so we can calculate it during startNote
	if (!p->keynumToHold)  p->hold  = (p->hold  < -11950.0f ? 0.0f : tsf_timecents2Secsf(p->hold));
	if (!p->keynumToDecay) p->decay = (p->decay < -11950.0f ? 0.0f : tsf_timecents2Secsf(p->decay));

	if (p->sustain < 0.0f) p->sustain = 0.0f;
	else if (sustainIsGain) p->sustain = tsf_decibelsToGain((p->sustain < 1000.0f ? p->sustain : 1000.0f) * (-0.001f * TSF_ENVELOPE_DB));
	else p->sustain = 1.0f - (p->sustain / 1000.0f);
}

/* ---- Modulators ----
   Nearly all modulators of real soundfonts turn the velocity or the key into an offset for a generator. Those are resolved here, when loading: a zone that has
   some becomes several regions, each for the velocities and keys whose offsets are about the same. Playing a note then costs nothing extra.
   What the velocity does to the volume stays a function of the velocity (tsf_velocity_dB). Of the controllers, the mod wheel and the channel pressure
   are followed where they drive the vibrato; volume, expression, pan and pitch wheel act as in the default modulators. The rules and the rounding are FluidSynth's. */
struct tsf_mods { int num; struct tsf_hydra_imod list[64]; };
enum { TSF_MOD_VEL = 2, TSF_MOD_KEY = 3, TSF_GEN_ATTENUATION = 48 };
/* The live ones as default modulators, in the order of TSF_LIVE_... */
static const struct tsf_hydra_imod tsf_live_mods[TSF_LIVE_MODS] = { { 0x0502, TSF_GEN_ATTENUATION, 960, 0, 0 }, { 0x0081, 6, 50, 0, 0 }, { 0x000D, 6, 50, 0, 0 }, { 0x00DB, 16, 200, 0, 0 }, { 0x00DD, 15, 200, 0, 0 } };
static TSF_BOOL tsf_mod_is(const struct tsf_hydra_imod* a, const struct tsf_hydra_imod* b)
{
	return a->modSrcOper == b->modSrcOper && a->modDestOper == b->modDestOper && a->modAmtSrcOper == b->modAmtSrcOper;
}

/* add: a preset's modulator adds to an equal one, otherwise it replaces it */
static void tsf_mods_put(struct tsf_mods* m, const struct tsf_hydra_imod* mod, TSF_BOOL add)
{
	int i;
	for (i = 0; i < m->num; i++)
	{
		struct tsf_hydra_imod* o = &m->list[i];
		if (!tsf_mod_is(o, mod) || o->modTransOper != mod->modTransOper) continue;
		if (add) { int sum = o->modAmount + mod->modAmount; o->modAmount = (tsf_s16)(sum < -32768 ? -32768 : sum > 32767 ? 32767 : sum); }
		else o->modAmount = mod->modAmount;
		return;
	}
	if (m->num < (int)(sizeof(m->list) / sizeof(m->list[0]))) m->list[m->num++] = *mod;
}
/* A source at the given velocity and key, 0 or -1 to 1; ok is cleared for sources that are neither. */
static float tsf_mod_source(tsf_u16 oper, int key, int vel, TSF_BOOL* ok)
{
	const int index = oper & 0x7F, curve = oper >> 10;
	float x, y, sign = 1.0f;
	if (oper == 0) return 1.0f;
	if ((oper & 0x80) || (index != TSF_MOD_VEL && index != TSF_MOD_KEY) || curve > 3) { *ok = TSF_FALSE; return 0.0f; }
	x = (index == TSF_MOD_VEL ? vel : key) / 128.0f;
	if (oper & 0x100) x = 127.0f / 128.0f - x;
	if (oper & 0x200)
	{
		if (x < 127.0f / 128.0f) x = 2.0f * x - 1.0f;
		if (curve == 3) return (x >= 0.0f ? 1.0f : -1.0f);
		if (x < 0.0f) { sign = -1.0f; x = -x; }
	}
	if (curve == 3) return (x >= 0.5f ? 1.0f : 0.0f);
	if (curve == 0) return sign * x;
	x *= 128.0f / 127.0f; /* the curves are logarithms, 96 dB at the end */
	if (curve == 1) y = (x >= 1.0f ? 1.0f : (float)(-40.0 / 96.0 * TSF_LOG10(1.0f - x)));
	else y = (x <= 0.0f ? 0.0f : (float)(1.0 + 40.0 / 96.0 * TSF_LOG10(x)));
	if (y < 0.0f) y = 0.0f;
	if (y > 127.0f / 128.0f && sign > 0.0f) y = 127.0f / 128.0f;
	return sign * y;
}
/* Offset for the modulator's generator; ok is cleared if it depends on more than velocity and key. */
static float tsf_mod_value(const struct tsf_hydra_imod* m, int key, int vel, TSF_BOOL* ok)
{
	float v;
	*ok = !(m->modSrcOper == 0x0102 && m->modAmtSrcOper == 0x0C02 && m->modDestOper == 8); /* the default "velocity to filter cutoff", which FluidSynth leaves out as well */
	v = tsf_mod_source(m->modSrcOper, key, vel, ok);
	v *= tsf_mod_source(m->modAmtSrcOper, key, vel, ok) * m->modAmount;
	return (m->modTransOper == 2 && v < 0.0f ? -v : v);
}
#define TSF_MOD_IS(M, INDEX) ((((M)->modSrcOper & 0xFF) == (INDEX)) || (((M)->modAmtSrcOper & 0xFF) == (INDEX)))

/* How much an offset may differ within a region, in the generator's own unit; 0: this generator is not modulated here. */
static float tsf_mod_tolerance(int gen)
{
	switch (gen)
	{
		case 5: case 6: case 7: return 5.0f; /* cents of pitch */
		case 8: case 10: case 11: return 100.0f; /* cents of cutoff */
		case 9: case 13: case TSF_GEN_ATTENUATION: return 5.0f; /* 0.1 dB */
		case 15: case 16: return 20.0f; /* effect sends, of 1000 */
		case 17: return 20.0f; /* pan, of 1000 */
		case 0: case 4: return 1.0f; /* sample offsets; see tsf_mods_limit */
		case 21: case 23: case 25: case 26: case 27: case 28: case 30: case 33: case 34: case 35: case 36: case 38: return 200.0f; /* timecents */
		case 22: case 24: return 50.0f;
		case 29: case 37: return 10.0f;
		case 51: return 0.5f; case 52: return 2.0f;
		default: return 0.0f;
	}
}

/* Decibels the velocity adds to the region's volume. */
static float tsf_velocity_dB(const struct tsf_region* r, int vel)
{
	/* the usual amount of 960 means the square of vel / 127; attenuation as a whole does not go below 0 */
	float dB = (vel >= 1 ? r->live[TSF_LIVE_VELOCITY] * (0.04f / 0.96f) * TSF_LOG10(vel / 127.0f) : -96.0f);
	return (r->attenuation - dB < 0.0f ? r->attenuation : dB);
}

/* Everything that depends on key or velocity except for the default kind of volume modulator, at one key and velocity: offsets for the generators in gens. */
struct tsf_mod_offsets { int num; tsf_u8 gen[32]; float value[32], tolerance[32]; TSF_BOOL byKey, byVel; };
static void tsf_mods_collect(const struct tsf_mods* m, struct tsf_mod_offsets* o)
{
	int i, k; TSF_BOOL ok;
	TSF_MEMSET(o, 0, sizeof(*o));
	for (i = 0; i < m->num; i++)
	{
		const struct tsf_hydra_imod* mod = &m->list[i];
		if (!mod->modAmount || mod->modDestOper >= 59 || tsf_mod_tolerance(mod->modDestOper) == 0.0f) continue;
		if (tsf_mod_is(mod, &tsf_live_mods[TSF_LIVE_VELOCITY])) continue;
		tsf_mod_value(mod, 60, 100, &ok); if (!ok) continue;
		for (k = 0; k < o->num && o->gen[k] != mod->modDestOper; k++) {}
		if (k == 32) continue;
		if (k == o->num) { o->gen[k] = (tsf_u8)mod->modDestOper; o->tolerance[k] = tsf_mod_tolerance(mod->modDestOper); o->num++; }
		if (TSF_MOD_IS(mod, TSF_MOD_KEY)) o->byKey = TSF_TRUE;
		if (TSF_MOD_IS(mod, TSF_MOD_VEL)) o->byVel = TSF_TRUE;
	}
}
/* cutoff: that of the zone, since beyond the ends of its range nothing changes any more */
static void tsf_mods_offsets(const struct tsf_mods* m, struct tsf_mod_offsets* o, int key, int vel, int cutoff)
{
	int i, k; TSF_BOOL ok; float v;
	for (k = 0; k < o->num; k++) o->value[k] = 0.0f;
	for (i = 0; i < m->num; i++)
	{
		const struct tsf_hydra_imod* mod = &m->list[i];
		if (tsf_mod_is(mod, &tsf_live_mods[TSF_LIVE_VELOCITY])) continue;
		for (k = 0; k < o->num && o->gen[k] != mod->modDestOper; k++) {}
		if (k == o->num) continue;
		v = tsf_mod_value(mod, key, vel, &ok); if (ok) o->value[k] += v;
	}
	for (k = 0; k < o->num; k++) if (o->gen[k] == 8)
	{
		float at = cutoff + o->value[k];
		o->value[k] = (at < 1500.0f ? 1500.0f : at > 13500.0f ? 13500.0f : at) - cutoff;
	}
}
/* Are the offsets about the same for these two notes? */
static TSF_BOOL tsf_mods_alike(const struct tsf_mods* m, const struct tsf_mod_offsets* o, int key0, int vel0, int key1, int vel1, int cutoff)
{
	struct tsf_mod_offsets a = *o, b = *o; int k;
	tsf_mods_offsets(m, &a, key0, vel0, cutoff); tsf_mods_offsets(m, &b, key1, vel1, cutoff);
	for (k = 0; k < o->num; k++) if (fabsf(a.value[k] - b.value[k]) > o->tolerance[k]) return TSF_FALSE;
	return TSF_TRUE;
}
/* Allows larger steps where there would be more than TSF_MOD_STEPS between these two notes. */
#define TSF_MOD_STEPS 16
static void tsf_mods_limit(const struct tsf_mods* m, struct tsf_mod_offsets* o, int key0, int vel0, int key1, int vel1, int cutoff)
{
	struct tsf_mod_offsets a = *o, b = *o; int k;
	tsf_mods_offsets(m, &a, key0, vel0, cutoff); tsf_mods_offsets(m, &b, key1, vel1, cutoff);
	for (k = 0; k < o->num; k++)
	{
		const float step = fabsf(a.value[k] - b.value[k]) / TSF_MOD_STEPS;
		if (step > o->tolerance[k]) o->tolerance[k] = step;
	}
}
static void tsf_mods_apply(const struct tsf_mod_offsets* o, struct tsf_region* region)
{
	int k;
	for (k = 0; k < o->num; k++)
	{
		struct tsf_region offset; union tsf_hydra_genamount amount;
		float v = o->value[k];
		if (o->gen[k] == TSF_GEN_ATTENUATION) v *= 2.5f; /* the 0.4 is only for generators */
		amount.shortAmount = (tsf_s16)(v < -32000.0f ? -32000.0f : v > 32000.0f ? 32000.0f : v < 0.0f ? v - 0.5f : v + 0.5f);
		TSF_MEMSET(&offset, 0, sizeof(offset));
		tsf_region_operator(&offset, o->gen[k], &amount, TSF_NULL);
		tsf_region_add(region, &offset);
	}
}

/* Adds a zone of an instrument to a preset: one region, or several where modulators make a difference between its keys and velocities. */
static int tsf_load_zone(struct tsf_preset* preset, int* regionMax, struct tsf_region* zone, struct tsf_region* presetRegion, const struct tsf_mods* mods, const struct tsf_hydra_shdr* pshdr, unsigned int fontSampleCount)
{
	const int cutoff = zone->initialFilterFc + presetRegion->initialFilterFc, lokey = zone->lokey, hikey = zone->hikey, lovel = zone->lovel, hivel = zone->hivel;
	struct tsf_mod_offsets offsets;
	int i, m, key0, key1, vel0, vel1;
	for (i = 0; i < TSF_LIVE_MODS; i++)
	{
		zone->live[i] = 0.0f;
		for (m = 0; m < mods->num; m++) if (tsf_mod_is(&mods->list[m], &tsf_live_mods[i])) zone->live[i] = mods->list[m].modAmount;
	}
	tsf_mods_collect(mods, &offsets);
	if (offsets.byVel) tsf_mods_limit(mods, &offsets, lokey, lovel, lokey, hivel, cutoff);
	if (offsets.byKey) tsf_mods_limit(mods, &offsets, lokey, hivel, hikey, hivel, cutoff);
	for (key0 = lokey; key0 <= hikey; key0 = key1 + 1)
	{
		/* as many keys as are alike, at both ends of the velocities */
		for (key1 = (offsets.byKey ? key0 : hikey); key1 < hikey; key1++)
			if (!tsf_mods_alike(mods, &offsets, key0, lovel, key1 + 1, lovel, cutoff) || !tsf_mods_alike(mods, &offsets, key0, hivel, key1 + 1, hivel, cutoff)) break;
		for (vel0 = lovel; vel0 <= hivel; vel0 = vel1 + 1)
		{
			struct tsf_region region = *zone;
			const int key = (key0 + key1) / 2;
			for (vel1 = (offsets.byVel ? vel0 : hivel); vel1 < hivel; vel1++)
				if (!tsf_mods_alike(mods, &offsets, key, vel0, key, vel1 + 1, cutoff)) break;
			region.lokey = (unsigned char)key0; region.hikey = (unsigned char)key1; region.lovel = (unsigned char)vel0; region.hivel = (unsigned char)vel1;
			tsf_mods_offsets(mods, &offsets, key, (vel0 + vel1) / 2, cutoff);
			tsf_mods_apply(&offsets, &region);
			//sum regions
			tsf_region_operator(&region, 0, TSF_NULL, presetRegion);

			// EG times need to be converted from timecents to seconds.
			tsf_region_envtosecs(&region.ampenv, TSF_TRUE);
			tsf_region_envtosecs(&region.modenv, TSF_FALSE);

			// LFO times need to be converted from timecents to seconds.
			region.delayModLFO = (region.delayModLFO < -11950.0f ? 0.0f : tsf_timecents2Secsf(region.delayModLFO));
			region.delayVibLFO = (region.delayVibLFO < -11950.0f ? 0.0f : tsf_timecents2Secsf(region.delayVibLFO));

			// Fixup sample positions
			region.offset += pshdr->start;
			region.end += pshdr->end;
			region.loop_start += pshdr->startLoop;
			region.loop_end += pshdr->endLoop;
			if (pshdr->endLoop > 0) region.loop_end -= 1;
			if (region.loop_end > fontSampleCount) region.loop_end = fontSampleCount;
			if (region.pitch_keycenter == -1) region.pitch_keycenter = pshdr->originalPitch;
			region.tune += pshdr->pitchCorrection;
			region.sample_rate = pshdr->sampleRate;
			if (region.end && region.end < fontSampleCount) region.end++;
			else region.end = fontSampleCount;

			region.steady.cutoff = (float)region.initialFilterFc; region.steady.modEnvToCutoff = (float)region.modEnvToFilterFc; region.steady.end = (int)region.end;
			region.steady.plain = !(region.modLfoToPitch || region.modEnvToPitch || region.vibLfoToPitch || region.modLfoToVolume || region.modLfoToFilterFc);
			if (preset->regionNum == *regionMax)
			{
				struct tsf_region* grown = (struct tsf_region*)TSF_REALLOC(preset->regions, (*regionMax = *regionMax * 2 + 16) * sizeof(struct tsf_region));
				if (!grown) return 0;
				preset->regions = grown;
			}
			preset->regions[preset->regionNum++] = region;
		}
	}
	return 1;
}

static int tsf_load_presets(tsf* res, struct tsf_hydra *hydra, unsigned int fontSampleCount)
{
	enum { GenInstrument = 41, GenKeyRange = 43, GenVelRange = 44, GenSampleID = 53 };
	// Read each preset.
	struct tsf_hydra_phdr *pphdr, *pphdrMax;
	res->presetNum = hydra->phdrNum - 1;
	res->presets = (struct tsf_preset*)TSF_MALLOC(res->presetNum * sizeof(struct tsf_preset));
	if (!res->presets) return 0;
	else { int i; for (i = 0; i != res->presetNum; i++) res->presets[i].regions = TSF_NULL; }
	for (pphdr = hydra->phdrs, pphdrMax = pphdr + hydra->phdrNum - 1; pphdr != pphdrMax; pphdr++)
	{
		int sortedIndex = 0, regionMax = 0;
		struct tsf_hydra_phdr *otherphdr;
		struct tsf_preset* preset;
		struct tsf_hydra_pbag *ppbag, *ppbagEnd;
		struct tsf_region globalRegion;
		struct tsf_mods globalMods;
		globalMods.num = 0;
		for (otherphdr = hydra->phdrs; otherphdr != pphdrMax; otherphdr++)
		{
			if (otherphdr == pphdr || otherphdr->bank > pphdr->bank) continue;
			else if (otherphdr->bank < pphdr->bank) sortedIndex++;
			else if (otherphdr->preset > pphdr->preset) continue;
			else if (otherphdr->preset < pphdr->preset) sortedIndex++;
			else if (otherphdr < pphdr) sortedIndex++;
		}

		preset = &res->presets[sortedIndex];
		TSF_MEMCPY(preset->presetName, pphdr->presetName, sizeof(preset->presetName));
		preset->presetName[sizeof(preset->presetName)-1] = '\0'; //should be zero terminated in source file but make sure
		preset->bank = pphdr->bank;
		preset->preset = pphdr->preset;
		preset->regionNum = 0;

		tsf_region_clear(&globalRegion, TSF_TRUE);

		// Zones.
		for (ppbag = hydra->pbags + pphdr->presetBagNdx, ppbagEnd = hydra->pbags + pphdr[1].presetBagNdx; ppbag != ppbagEnd; ppbag++)
		{
			struct tsf_hydra_pgen *ppgen, *ppgenEnd; struct tsf_hydra_inst *pinst; struct tsf_hydra_ibag *pibag, *pibagEnd; struct tsf_hydra_igen *pigen, *pigenEnd;
			struct tsf_region presetRegion = globalRegion;
			struct tsf_mods presetMods = globalMods;
			int hadGenInstrument = 0, pm;
			for (pm = ppbag->modNdx; pm < ppbag[1].modNdx && pm < hydra->pmodNum; pm++)
			{
				const struct tsf_hydra_pmod* p = &hydra->pmods[pm]; struct tsf_hydra_imod mod = { p->modSrcOper, p->modDestOper, p->modAmount, p->modAmtSrcOper, p->modTransOper };
				tsf_mods_put(&presetMods, &mod, TSF_FALSE);
			}

			// Generators.
			for (ppgen = hydra->pgens + ppbag->genNdx, ppgenEnd = hydra->pgens + ppbag[1].genNdx; ppgen != ppgenEnd; ppgen++)
			{
				// Instrument.
				if (ppgen->genOper == GenInstrument)
				{
					struct tsf_region instRegion;
					struct tsf_mods instMods;
					tsf_u16 whichInst = ppgen->genAmount.wordAmount;
					if (whichInst >= hydra->instNum) continue;

					tsf_region_clear(&instRegion, TSF_FALSE);
					instMods.num = TSF_LIVE_MODS; TSF_MEMCPY(instMods.list, tsf_live_mods, sizeof(tsf_live_mods));
					pinst = &hydra->insts[whichInst];
					for (pibag = hydra->ibags + pinst->instBagNdx, pibagEnd = hydra->ibags + pinst[1].instBagNdx; pibag != pibagEnd; pibag++)
					{
						// Generators.
						struct tsf_region zoneRegion = instRegion;
						int hadSampleID = 0;
						for (pigen = hydra->igens + pibag->instGenNdx, pigenEnd = hydra->igens + pibag[1].instGenNdx; pigen != pigenEnd; pigen++)
						{
							if (pigen->genOper == GenSampleID)
							{
								//preset region key and vel ranges are a filter for the zone regions
								if (zoneRegion.hikey < presetRegion.lokey || zoneRegion.lokey > presetRegion.hikey) continue;
								if (zoneRegion.hivel < presetRegion.lovel || zoneRegion.lovel > presetRegion.hivel) continue;
								if (presetRegion.lokey > zoneRegion.lokey) zoneRegion.lokey = presetRegion.lokey;
								if (presetRegion.hikey < zoneRegion.hikey) zoneRegion.hikey = presetRegion.hikey;
								if (presetRegion.lovel > zoneRegion.lovel) zoneRegion.lovel = presetRegion.lovel;
								if (presetRegion.hivel < zoneRegion.hivel) zoneRegion.hivel = presetRegion.hivel;

								struct tsf_mods mods = instMods;
								int m;
								for (m = pibag->instModNdx; m < pibag[1].instModNdx && m < hydra->imodNum; m++) tsf_mods_put(&mods, &hydra->imods[m], TSF_FALSE);
								for (m = 0; m < presetMods.num; m++) tsf_mods_put(&mods, &presetMods.list[m], TSF_TRUE);
								if (!tsf_load_zone(preset, &regionMax, &zoneRegion, &presetRegion, &mods, &hydra->shdrs[pigen->genAmount.wordAmount], fontSampleCount))
								{
									int p; for (p = 0; p != res->presetNum; p++) TSF_FREE(res->presets[p].regions);
									TSF_FREE(res->presets); return 0;
								}
								hadSampleID = 1;
							}
							else tsf_region_operator(&zoneRegion, pigen->genOper, &pigen->genAmount, TSF_NULL);
						}

						// Handle instrument's global zone.
						if (pibag == hydra->ibags + pinst->instBagNdx && !hadSampleID)
						{
							int m;
							instRegion = zoneRegion;
							for (m = pibag->instModNdx; m < pibag[1].instModNdx && m < hydra->imodNum; m++) tsf_mods_put(&instMods, &hydra->imods[m], TSF_FALSE);
						}
					}
					hadGenInstrument = 1;
				}
				else tsf_region_operator(&presetRegion, ppgen->genOper, &ppgen->genAmount, TSF_NULL);
			}

			// Handle preset's global zone.
			if (ppbag == hydra->pbags + pphdr->presetBagNdx && !hadGenInstrument)
				globalRegion = presetRegion, globalMods = presetMods;
		}
	}
	return 1;
}

/* Silent samples kept after the sample data: the SIMD kernels read a few samples past the position they interpolate. */
#define TSF_SAMPLE_PADDING 64 /* tsf_lanes_interp reads up to 48 past the end of a sample that does not loop */
#ifdef STB_VORBIS_INCLUDE_STB_VORBIS_H
static int tsf_decode_ogg(const tsf_u8 *pSmpl, const tsf_u8 *pSmplEnd, float** pRes, tsf_u32* pResNum, tsf_u32* pResMax, tsf_u32 resInitial)
{
	float *res = *pRes, *oldres; tsf_u32 resNum = *pResNum; tsf_u32 resMax = *pResMax; stb_vorbis *v;

	// Use whatever stb_vorbis API that is available (either pull or push)
	#if !defined(STB_VORBIS_NO_PULLDATA_API) && !defined(STB_VORBIS_NO_FROMMEMORY)
	v = stb_vorbis_open_memory(pSmpl, (int)(pSmplEnd - pSmpl), TSF_NULL, TSF_NULL);
	#else
	{ int use, err; v = stb_vorbis_open_pushdata(pSmpl, (int)(pSmplEnd - pSmpl), &use, &err, TSF_NULL); pSmpl += use; }
	#endif
	if (v == TSF_NULL) return 0;

	for (;;)
	{
		float** outputs; int n_samples;

		// Decode one frame of vorbis samples with whatever stb_vorbis API that is available
		#if !defined(STB_VORBIS_NO_PULLDATA_API) && !defined(STB_VORBIS_NO_FROMMEMORY)
		n_samples = stb_vorbis_get_frame_float(v, TSF_NULL, &outputs);
		if (!n_samples) break;
		#else
		if (pSmpl >= pSmplEnd) break;
		{ int use = stb_vorbis_decode_frame_pushdata(v, pSmpl, (int)(pSmplEnd - pSmpl), TSF_NULL, &outputs, &n_samples); pSmpl += use; }
		if (!n_samples) continue;
		#endif

		// Expand our output buffer if necessary then copy over the decoded frame samples
		resNum += n_samples;
		if (resNum > resMax)
		{
			do { resMax += (resMax ? (resMax < 1048576 ? resMax : 1048576) : resInitial); } while (resNum > resMax);
			oldres = res;
			res = (float*)TSF_REALLOC(res, resMax * sizeof(float));
			if (!res) { TSF_FREE(oldres); stb_vorbis_close(v); return 0; }
		}
		TSF_MEMCPY(res + resNum - n_samples, outputs[0], n_samples * sizeof(float));
	}
	stb_vorbis_close(v);
	*pRes = res; *pResNum = resNum; *pResMax = resMax;
	return 1;
}

static int tsf_decode_sf3_samples(const void* rawBuffer, float** pFloatBuffer, unsigned int* pSmplCount, struct tsf_hydra *hydra)
{
	const tsf_u8* smplBuffer = (const tsf_u8*)rawBuffer;
	tsf_u32 smplLength = *pSmplCount, resNum = 0, resMax = 0, resInitial = (smplLength > 0x100000 ? (smplLength & ~0xFFFFF) : 65536);
	float *res = TSF_NULL, *oldres;
	int i, shdrLast = hydra->shdrNum - 1, is_sf3 = 0;
	for (i = 0; i <= shdrLast; i++)
	{
		struct tsf_hydra_shdr *shdr = &hydra->shdrs[i];
		if (shdr->sampleType & 0x30) // compression flags (sometimes Vorbis flag)
		{
			const tsf_u8 *pSmpl = smplBuffer + shdr->start, *pSmplEnd = smplBuffer + shdr->end;
			if (pSmpl + 4 > pSmplEnd || !TSF_FourCCEquals(pSmpl, "OggS"))
			{
				shdr->start = shdr->end = shdr->startLoop = shdr->endLoop = 0;
				continue;
			}

			// Fix up sample indices in shdr (end index is set after decoding)
			shdr->start = resNum;
			shdr->startLoop += resNum;
			shdr->endLoop += resNum;
			if (!tsf_decode_ogg(pSmpl, pSmplEnd, &res, &resNum, &resMax, resInitial)) { TSF_FREE(res); return 0; }
			shdr->end = resNum;
			is_sf3 = 1;
		}
		else // raw PCM sample
		{
			float *out; short *in = (short*)smplBuffer + resNum, *inEnd; tsf_u32 oldResNum = resNum;
			if (is_sf3) // Fix up sample indices in shdr
			{
				tsf_u32 fix_offset = resNum - shdr->start;
				in -= fix_offset;
				shdr->start = resNum;
				shdr->end += fix_offset;
				shdr->startLoop += fix_offset;
				shdr->endLoop += fix_offset;
			}
			inEnd = in + ((shdr->end >= shdr->endLoop ? shdr->end : shdr->endLoop) - resNum);
			if (i == shdrLast || (tsf_u8*)inEnd > (smplBuffer + smplLength)) inEnd = (short*)(smplBuffer + smplLength);
			if (inEnd <= in) continue;

			// expand our output buffer if necessary then convert the PCM data from short to float
			resNum += (tsf_u32)(inEnd - in);
			if (resNum > resMax)
			{
				do { resMax += (resMax ? (resMax < 1048576 ? resMax : 1048576) : resInitial); } while (resNum > resMax);
				oldres = res;
				res = (float*)TSF_REALLOC(res, resMax * sizeof(float));
				if (!res) { TSF_FREE(oldres); return 0; }
			}

			// Convert the samples from short to float
			for (out = res + oldResNum; in < inEnd;)
				*(out++) = (float)(*(in++) / 32767.0);
		}
	}

	// Trim the sample buffer down then return success (unless out of memory)
	if (!(*pFloatBuffer = (float*)TSF_REALLOC(res, (resNum + TSF_SAMPLE_PADDING) * sizeof(float)))) *pFloatBuffer = res;
	*pSmplCount = resNum;
	return (res ? 1 : 0);
}
#endif

/* Linear interpolation between samples takes away treble, 1/sinc^2 of it. This gives the same back to the samples beforehand. They are made smaller to leave room for the
   peaks that grow; tsf_region_gainDB makes up for it. */
#define TSF_PREFILTER_SCALE 0.75f
#ifndef STB_VORBIS_INCLUDE_STB_VORBIS_H
static void tsf_prefilter(short* s, unsigned int count)
{
	static const float c0 = 1.35200f, c1 = -0.23898f, c2 = 0.06299f;
	float a = 0.0f, b = 0.0f, x = (count > 0 ? s[0] : 0.0f), y = (count > 1 ? s[1] : 0.0f); unsigned int i;
	for (i = 0; i < count; i++)
	{
		const float z = (i + 2 < count ? s[i + 2] : 0.0f);
		const float v = (c0 * x + c1 * (b + y) + c2 * (a + z)) * TSF_PREFILTER_SCALE;
		s[i] = (short)(v < -32768.0f ? -32768.0f : v > 32767.0f ? 32767.0f : v < 0.0f ? v - 0.5f : v + 0.5f);
		a = b; b = x; x = y; y = z;
	}
}
#endif

static int tsf_load_samples(void** pRawBuffer, float** pFloatBuffer, short** pSamples, unsigned int* pSmplCount, struct tsf_riffchunk *chunkSmpl, struct tsf_stream* stream)
{
	(void)pFloatBuffer; (void)pSamples;
	#ifdef STB_VORBIS_INCLUDE_STB_VORBIS_H
	// With OGG Vorbis support we cannot pre-allocate the memory for tsf_decode_sf3_samples
	tsf_u32 resNum, resMax; float* oldres;
	*pSmplCount = chunkSmpl->size;
	*pRawBuffer = (void*)TSF_MALLOC(*pSmplCount);
	if (!*pRawBuffer || !stream->read(stream->data, *pRawBuffer, chunkSmpl->size)) return 0;
	if (chunkSmpl->id[3] != 'o') return 1;

	// Decode custom .sfo 'smpo' format where all samples are in a single ogg stream
	resNum = resMax = 0;
	if (!tsf_decode_ogg((tsf_u8*)*pRawBuffer, (tsf_u8*)*pRawBuffer + chunkSmpl->size, pFloatBuffer, &resNum, &resMax, 65536)) return 0;
	oldres = *pFloatBuffer;
	if (!(*pFloatBuffer = (float*)TSF_REALLOC(*pFloatBuffer, (resNum + TSF_SAMPLE_PADDING) * sizeof(float)))) *pFloatBuffer = oldres;
	*pSmplCount = resNum;
	return (*pFloatBuffer ? 1 : 0);
	#else
	/* the file's own format; only the padding is added */
	short* res;
	(void)pRawBuffer;
	*pSmplCount = chunkSmpl->size / (unsigned int)sizeof(short);
	*pSamples = res = (short*)TSF_MALLOC((*pSmplCount + TSF_SAMPLE_PADDING) * sizeof(short));
	if (!res) return 0;
	TSF_MEMSET(res + *pSmplCount, 0, TSF_SAMPLE_PADDING * sizeof(short));
	if (!stream->read(stream->data, res, *pSmplCount * (unsigned int)sizeof(short)) || ((chunkSmpl->size & 1) && !stream->skip(stream->data, 1))) return 0;
	tsf_prefilter(res, *pSmplCount);
	return 1;
	#endif
}

static int tsf_voice_envelope_release_samples(struct tsf_voice_envelope* e, float outSampleRate)
{
	const float release = TSF_ENV_PARAMS(e)->release;
	return (int)((release <= 0 ? TSF_FASTRELEASETIME : release) * outSampleRate);
}

/* The attack of a modulation envelope is convex: 1 + 5/12 log10(t). Made of straight parts, so that everything else can treat it like the other segments. */
#define TSF_ATTACK_PARTS 7
static void tsf_voice_envelope_attackpart(struct tsf_voice_envelope* e, float outSampleRate)
{
	static const float at[TSF_ATTACK_PARTS + 1] = { 0.0f, 0.0078125f, 0.03125f, 0.0625f, 0.125f, 0.25f, 0.5f, 1.0f };
	static const float level[TSF_ATTACK_PARTS + 1] = { 0.0f, 0.1220f, 0.3729f, 0.4983f, 0.6237f, 0.7491f, 0.8746f, 1.0f };
	const float length = TSF_ENV_PARAMS(e)->attack * outSampleRate; const int part = e->attackPart;
	e->samplesUntilNextSegment = (int)(length * at[part + 1]) - (int)(length * at[part]) + (part == 0);
	if (e->samplesUntilNextSegment < 1) e->samplesUntilNextSegment = 1;
	e->segment = TSF_SEGMENT_ATTACK;
	e->segmentIsExponential = TSF_FALSE;
	e->level = level[part];
	e->slope = (level[part + 1] - level[part]) / e->samplesUntilNextSegment;
}

static void tsf_voice_envelope_nextsegment(struct tsf_voice_envelope* e, short active_segment, float outSampleRate)
{
	const struct tsf_envelope* params = TSF_ENV_PARAMS(e);
	switch (active_segment)
	{
		case TSF_SEGMENT_NONE:
			e->samplesUntilNextSegment = (int)(params->delay * outSampleRate);
			if (e->samplesUntilNextSegment > 0)
			{
				e->segment = TSF_SEGMENT_DELAY;
				e->segmentIsExponential = TSF_FALSE;
				e->level = 0.0;
				e->slope = 0.0;
				return;
			}
			/* fall through */
		case TSF_SEGMENT_DELAY:
			e->samplesUntilNextSegment = (int)(params->attack * outSampleRate);
			if (e->samplesUntilNextSegment > 0)
			{
				if (!e->isAmpEnv)
				{
					e->attackPart = 0;
					tsf_voice_envelope_attackpart(e, outSampleRate);
					return;
				}
				e->segment = TSF_SEGMENT_ATTACK;
				e->segmentIsExponential = TSF_FALSE;
				e->level = 0.0f;
				e->slope = 1.0f / e->samplesUntilNextSegment;
				return;
			}
			/* fall through */
		case TSF_SEGMENT_ATTACK:
			if (!e->isAmpEnv && e->segment == TSF_SEGMENT_ATTACK && ++e->attackPart < TSF_ATTACK_PARTS)
			{
				tsf_voice_envelope_attackpart(e, outSampleRate);
				return;
			}
			e->samplesUntilNextSegment = (int)(params->hold * outSampleRate);
			if (e->samplesUntilNextSegment > 0)
			{
				e->segment = TSF_SEGMENT_HOLD;
				e->segmentIsExponential = TSF_FALSE;
				e->level = 1.0f;
				e->slope = 0.0f;
				return;
			}
			/* fall through */
		case TSF_SEGMENT_HOLD:
			e->samplesUntilNextSegment = (int)(params->decay * outSampleRate);
			if (e->samplesUntilNextSegment > 0)
			{
				e->segment = TSF_SEGMENT_DECAY;
				e->level = 1.0f;
				if (e->isAmpEnv)
				{
					// I don't truly understand this; just following what LinuxSampler does.
					float mysterySlope = -TSF_ENVELOPE_NEPERS / e->samplesUntilNextSegment;
					e->slope = TSF_EXPF(mysterySlope);
					e->slopeBlock = TSF_EXPF(mysterySlope * (float)TSF_RENDER_EFFECTSAMPLEBLOCK);
					e->segmentIsExponential = TSF_TRUE;
					if (params->sustain > 0.0f)
					{
						// Again, this is following LinuxSampler's example, which is similar to
						// SF2-style decay, where "decay" specifies the time it would take to
						// get to zero, not to the sustain level.  The SFZ spec is not that
						// specific about what "decay" means, so perhaps it's really supposed
						// to specify the time to reach the sustain level.
						e->samplesUntilNextSegment = (int)(TSF_LOG(params->sustain) / mysterySlope);
					}
				}
				else
				{
					e->slope = -1.0f / e->samplesUntilNextSegment;
					e->samplesUntilNextSegment = (int)(params->decay * (1.0f - params->sustain) * outSampleRate);
					e->segmentIsExponential = TSF_FALSE;
				}
				return;
			}
			/* fall through */
		case TSF_SEGMENT_DECAY:
			e->segment = TSF_SEGMENT_SUSTAIN;
			e->level = params->sustain;
			e->slope = 0.0f;
			e->samplesUntilNextSegment = 0x7FFFFFFF;
			e->segmentIsExponential = TSF_FALSE;
			return;
		case TSF_SEGMENT_SUSTAIN:
			e->segment = TSF_SEGMENT_RELEASE;
			e->samplesUntilNextSegment = tsf_voice_envelope_release_samples(e, outSampleRate);
			if (e->isAmpEnv)
			{
				// I don't truly understand this; just following what LinuxSampler does.
				float mysterySlope = -TSF_ENVELOPE_NEPERS / e->samplesUntilNextSegment;
				e->slope = TSF_EXPF(mysterySlope);
				e->slopeBlock = TSF_EXPF(mysterySlope * (float)TSF_RENDER_EFFECTSAMPLEBLOCK);
				e->segmentIsExponential = TSF_TRUE;
			}
			else
			{
				// the release time is that of a fall from 1 to 0
				e->slope = -1.0f / e->samplesUntilNextSegment;
				e->samplesUntilNextSegment = (int)(e->level * e->samplesUntilNextSegment) + 1;
				e->segmentIsExponential = TSF_FALSE;
			}
			return;
		case TSF_SEGMENT_RELEASE:
		default:
			e->segment = TSF_SEGMENT_DONE;
			e->segmentIsExponential = TSF_FALSE;
			e->level = e->slope = 0.0f;
			e->samplesUntilNextSegment = 0x7FFFFFF;
	}
}

static void tsf_voice_envelope_setup(struct tsf_voice_envelope* e, struct tsf_envelope* new_parameters, int midiNoteNumber, TSF_BOOL isAmpEnv, float outSampleRate)
{
	struct tsf_envelope* params;
	e->isAmpEnv = isAmpEnv;
	params = TSF_ENV_PARAMS(e);
	*params = *new_parameters;
	if (params->keynumToHold)
	{
		params->hold += params->keynumToHold * (60.0f - midiNoteNumber);
		params->hold = (params->hold < -10000.0f ? 0.0f : tsf_timecents2Secsf(params->hold));
	}
	if (params->keynumToDecay)
	{
		params->decay += params->keynumToDecay * (60.0f - midiNoteNumber);
		params->decay = (params->decay < -10000.0f ? 0.0f : tsf_timecents2Secsf(params->decay));
	}
	e->attackPart = 0;
	tsf_voice_envelope_nextsegment(e, TSF_SEGMENT_NONE, outSampleRate);
}

/* slope^n for a small integer n by squaring: at most 6 squarings + 6 multiplies instead of a powf() call (relative error ~1e-7). */
#if defined(_MSC_VER)
#  define TSF_TLS __declspec(thread)
#else
#  define TSF_TLS __thread
#endif
/* A table for each thread, zero at first. On windows a TSF_TLS array is slow to get at, see tls.h. */
#if defined(_WIN32) && !defined(_MSC_VER)
#  include "../../misc/tls.h"
#  define TSF_PER_THREAD(TYPE, NAME, N) \
	static TlsRoom NAME##_room = TLS_ROOM_INIT; \
	TYPE* NAME = (TYPE*)tls_room(&NAME##_room, (N) * sizeof(TYPE)); \
	if (__builtin_expect(!NAME, 0)) abort()
#else
#  define TSF_PER_THREAD(TYPE, NAME, N) static TSF_TLS TYPE NAME[N]
#endif
static float tsf_ipowf(float b, int n)
{
	float r = 1.0f;
	for (int i = 0; i < 5 || n; i++) { const float factor[2] = { 1.0f, b }; r *= factor[n & 1]; n >>= 1; b *= b; } /* no branch on the bits of n: they are random */
	return r;
}

/* Channel volume that moves within a block: for the channels in tsf_curveChannels, the gain of each effect chunk of the block, as a part of the
   gain the voice has. Set between blocks. */
#define TSF_CURVE_CHUNKS (512 / TSF_RENDER_EFFECTSAMPLEBLOCK + 1)
static unsigned int tsf_curveChannels;
static float tsf_curve[16][TSF_CURVE_CHUNKS];
/* Pitch bends within a block, likewise: for the channels in tsf_bendChannels, the pitch of each effect chunk as a ratio to the one the voice has,
   which is that of the block's end. */
static unsigned int tsf_bendChannels;
static float tsf_bend[16][TSF_CURVE_CHUNKS];

/* A releasing voice is dropped once level*gain falls under this linear amplitude (default 1e-4 = -80 dB; 1e-3 = -60 dB). Set via SHARKSYNTH_RELEASE_DB. */
static float tsf_releaseKill = 1e-4f;
/* How far (in cents) a moving cutoff may run before the lane renderer recomputes the filter; exact again at the end of each block. 0 = follow every step. */
static float tsf_lanesCents = 0.0f;
static void tsf_voice_envelope_process(struct tsf_voice_envelope* e, int numSamples, float outSampleRate)
{
	if (e->slope)
	{
		if (e->segmentIsExponential)
			e->level *= (numSamples == TSF_RENDER_EFFECTSAMPLEBLOCK ? e->slopeBlock : tsf_ipowf(e->slope, numSamples));
		else
			e->level += (e->slope * numSamples);
	}
	if ((e->samplesUntilNextSegment -= numSamples) <= 0)
		tsf_voice_envelope_nextsegment(e, e->segment, outSampleRate);
}

static void tsf_voice_lowpass_setup(struct tsf_voice_lowpass* e, float Fc)
{
	// Lowpass filter from http://www.earlevel.com/main/2012/11/26/biquad-c-source-code/
	double q = (double)e->QInv;
	/* tan(pi Fc) for Fc < 0.5: the [7/6] Pade approximant on [0, pi/4] (max relative error 2e-13) and tan(x) = 1/tan(pi/2 - x) above it */
	double K, KK;
	{
		double x = TSF_PI * (double)Fc; int inv = x > 0.7853981633974483; if (inv) x = 1.5707963267948966 - x;
		double x2 = x * x;
		K = x * (135135.0 - x2 * (17325.0 - x2 * (378.0 - x2))) / (135135.0 - x2 * (62370.0 - x2 * (3150.0 - 28.0 * x2)));
		if (inv) K = 1.0 / K;
		KK = K * K;
	}
	double norm = 1.0 / (1.0 + K * q + KK);
	double a0 = KK * norm;
	e->a0 = (float)a0;
	e->a1 = (float)(2.0 * a0);
	e->b1 = (float)(2.0 * (KK - 1.0) * norm);
	e->b2 = (float)((1.0 - K * q + KK) * norm);
}

struct tsf_lowpass_memo { float fres, q, rate; int act; float a0, a1, b1, b2; };
/* Coefficients for a cutoff in cents. (cutoff, Q, rate) -> coefficients is a pure function, memoised per thread (workers render in parallel). */
static void tsf_voice_lowpass_cutoff(struct tsf_voice_lowpass* lp, float fres, float sampleRate)
{
	TSF_PER_THREAD(struct tsf_lowpass_memo, memo, 1024);
	unsigned h; { unsigned a, b; memcpy(&a, &fres, 4); memcpy(&b, &lp->QInv, 4); h = ((a * 2654435761u) ^ (b * 40503u)) >> 6 & 1023u; }
	if (memo[h].fres == fres && memo[h].q == lp->QInv && memo[h].rate == sampleRate)
	{
		lp->active = memo[h].act; lp->a0 = memo[h].a0; lp->a1 = memo[h].a1; lp->b1 = memo[h].b1; lp->b2 = memo[h].b2;
		return;
	}
	float fc = (fres <= 13500 ? tsf_cents2Hertz(fres) / sampleRate : 1.0f);
	lp->active = (fc < 0.499f);
	if (lp->active) tsf_voice_lowpass_setup(lp, fc);
	memo[h].fres = fres; memo[h].q = lp->QInv; memo[h].rate = sampleRate; memo[h].act = lp->active;
	memo[h].a0 = lp->a0; memo[h].a1 = lp->a1; memo[h].b1 = lp->b1; memo[h].b2 = lp->b2;
}

/* The filter's coefficients have been replaced (old: the filter before that, NULL if there was none): converts z1/z2 to match. They only mean something together with the
   coefficients; left alone they make a burst when the cutoff jumps. Goes through the integrator states s1, s2 of the equivalent state variable
   filter (s2 is its output at rest), which do not depend on the cutoff. A filter that was off starts as if it had been following the signal. */
static void tsf_voice_lowpass_adapt(struct tsf_voice_lowpass* e, const struct tsf_voice_lowpass* old, float sample)
{
	double s1 = 0.0, s2 = sample, n, g;
	if (!e->active) { e->z1 = e->z2 = 0.0f; return; }
	if (old && old->active)
	{
		if (old->z1 == 0.0f && old->z2 == 0.0f) return;
		n = (double)old->a0 - 0.5 * old->b1; g = sqrt(old->a0 / n);
		s2 = ((double)old->z1 - old->z2) / (2.0 * n);
		s1 = (old->z1 / n - (1.0 / n - g * g) * s2) / g;
	}
	n = (double)e->a0 - 0.5 * e->b1; g = sqrt(e->a0 / n);
	e->z1 = (float)(n * (g * s1 + (1.0 / n - g * g) * s2));
	e->z2 = (float)(e->z1 - 2.0 * n * s2);
}

/* Sample at pos as a float, from the 16 bit data or from floats if there are any. */
#define TSF_SAMPLE_SCALE (1.0f / 32767.0f)
static inline float tsf_sample(const short* in16, const float* inF, unsigned int pos) { return (inF ? inF[pos] : in16[pos] * TSF_SAMPLE_SCALE); }

/* The sample a voice is at. */
static float tsf_voice_current_sample(const tsf* f, const struct tsf_voice* v)
{
	const double pos = v->sourceSamplePosition;
	return (pos >= 0.0 && pos < (double)v->region->end ? tsf_sample(f->fontSamples, f->floatSamples, (unsigned int)pos) : 0.0f);
}

/* A voice's cutoff in cents with its modulation and MIDI filter controllers. */
static float tsf_voice_cutoff_cents(const struct tsf_voice* v)
{
	const struct tsf_region* r = v->region;
	return (float)(r->initialFilterFc + v->lowpass.controlCents) + v->modlfo.level * (float)r->modLfoToFilterFc + v->modenv.level * (float)r->modEnvToFilterFc;
}

static float tsf_voice_lowpass_process(struct tsf_voice_lowpass* e, float In)
{
	float Out = In * e->a0 + e->z1; e->z1 = In * e->a1 + e->z2 - e->b1 * Out; e->z2 = In * e->a0 - e->b2 * Out; return Out;
}

static void tsf_voice_lfo_setup(struct tsf_voice_lfo* e, float delay, int freqCents, float outSampleRate)
{
	e->samplesUntil = (int)(delay * outSampleRate);
	e->delta = (4.0f * tsf_cents2Hertz((float)freqCents) / outSampleRate);
	e->level = 0;
}

static void tsf_voice_lfo_process(struct tsf_voice_lfo* e, int blockSamples)
{
	if (e->samplesUntil > blockSamples) { e->samplesUntil -= blockSamples; return; }
	e->level += e->delta * blockSamples;
	if      (e->level >  1.0f) { e->delta = -e->delta; e->level =  2.0f - e->level; }
	else if (e->level < -1.0f) { e->delta = -e->delta; e->level = -2.0f - e->level; }
}

static void tsf_voice_kill(struct tsf_voice* v)
{
	v->playingPreset = -1;
}

static void tsf_voice_end(tsf* f, struct tsf_voice* v)
{
	// if maxVoiceNum is set, assume that voice rendering and note queuing are on separate threads
	// so to minimize the chance that voice rendering would advance the segment at the same time
	// we just do it twice here and hope that it sticks
	int repeats = (f->maxVoiceNum ? 2 : 1);
	while (repeats--)
	{
		tsf_voice_envelope_nextsegment(&v->ampenv, TSF_SEGMENT_SUSTAIN, f->outSampleRate);
		tsf_voice_envelope_nextsegment(&v->modenv, TSF_SEGMENT_SUSTAIN, f->outSampleRate);
		if (v->region->loop_mode == TSF_LOOPMODE_SUSTAIN)
		{
			// Continue playing, but stop looping.
			v->loopEnd = v->loopStart;
		}
	}
}

static void tsf_voice_endquick(tsf* f, struct tsf_voice* v)
{
	// if maxVoiceNum is set, assume that voice rendering and note queuing are on separate threads
	// so to minimize the chance that voice rendering would advance the segment at the same time
	// we just do it twice here and hope that it sticks
	int repeats = (f->maxVoiceNum ? 2 : 1);
	while (repeats--)
	{
		v->ampParams.release = 0.0f; tsf_voice_envelope_nextsegment(&v->ampenv, TSF_SEGMENT_SUSTAIN, f->outSampleRate);
		v->modParams.release = 0.0f; tsf_voice_envelope_nextsegment(&v->modenv, TSF_SEGMENT_SUSTAIN, f->outSampleRate);
	}
}

#if defined(__GNUC__) || defined(__clang__)
#define TSF_RESTRICT __restrict__
#else
#define TSF_RESTRICT
#endif

static void tsf_render_span_mono_ref(const short* TSF_RESTRICT input, const float* TSF_RESTRICT inputF, tsf_u64* TSF_RESTRICT ioPhase, tsf_u64 phaseInc,
                                 float* TSF_RESTRICT out, int cnt, float gainMono,
                                 struct tsf_voice_lowpass* TSF_RESTRICT lp, TSF_BOOL lpActive)
{
	tsf_u64 phase = *ioPhase;
	const float inv31 = 1.0f / 2147483648.0f;
	if (!lpActive)
	{
		if (gainMono == 0.0f)
		{
			*ioPhase = phase + phaseInc * (tsf_u64)cnt;
			return;
		}
		if (phaseInc == ((tsf_u64)1 << 32) && (unsigned int)phase == 0)
		{
			const unsigned int src = (unsigned int)(phase >> 32);
			for (int i = 0; i < cnt; i++) out[i] += tsf_sample(input, inputF, src + i) * gainMono;
			*ioPhase = phase + ((tsf_u64)cnt << 32);
			return;
		}
		for (int i = 0; i < cnt; i++)
		{
			unsigned int pos = (unsigned int)(phase >> 32);
			float alpha = (float)(int)((unsigned int)phase >> 1) * inv31;
			float s0 = tsf_sample(input, inputF, pos);
			out[i] += (s0 + (tsf_sample(input, inputF, pos + 1) - s0) * alpha) * gainMono;
			phase += phaseInc;
		}
	}
	else
	{
		float a0 = lp->a0, a1 = lp->a1, b1 = lp->b1, b2 = lp->b2, z1 = lp->z1, z2 = lp->z2;
		if (phaseInc == ((tsf_u64)1 << 32) && (unsigned int)phase == 0)
		{
			const unsigned int src = (unsigned int)(phase >> 32);
			for (int i = 0; i < cnt; i++)
			{
				float in = tsf_sample(input, inputF, src + i);
				float y = in * a0 + z1;
				z1 = in * a1 + z2 - b1 * y;
				z2 = in * a0 - b2 * y;
				out[i] += y * gainMono;
			}
			phase += ((tsf_u64)cnt << 32);
		}
		else
		{
			for (int i = 0; i < cnt; i++)
			{
				unsigned int pos = (unsigned int)(phase >> 32);
				float alpha = (float)(int)((unsigned int)phase >> 1) * inv31;
				float s0 = tsf_sample(input, inputF, pos);
				float in = s0 + (tsf_sample(input, inputF, pos + 1) - s0) * alpha;
				float y = in * a0 + z1;
				z1 = in * a1 + z2 - b1 * y;
				z2 = in * a0 - b2 * y;
				out[i] += y * gainMono;
				phase += phaseInc;
			}
		}
		lp->z1 = z1; lp->z2 = z2;
	}
	*ioPhase = phase;
}



/* ---- AVX2+FMA span kernel (mono, 8 samples per step; chosen at run time, the scalar kernel above is the reference) ----------
   Interpolation: 8 phases at once (two 4x u64 vectors), two gathers, one fma.
   Biquad (transposed direct form II, state s=(z1,z2)):  y[n] = a0 x[n] + z1[n];  z1[n+1] = a1 x[n] + z2[n] - b1 y[n];  z2[n+1] = a0 x[n] - b2 y[n].
   The scalar loop is bound by this recurrence. It is linear, so over a block of 8 the output is exactly
       y[0..7] = T x[0..7] + p z1 + q z2
   with T the lower-triangular Toeplitz matrix of the impulse response h (T[n][k] = h[n-k]), and p[n], q[n] the response to the initial state
   with zero input (p = response to (1,0), q to (0,1)). That is one fma per input sample against a precomputed column, no dependency between
   the 8 outputs. The state after the block needs only the last two inputs and outputs:
       z2[7] = a0 x6 - b2 y6,   z2[8] = a0 x7 - b2 y7,   z1[8] = a1 x7 + z2[7] - b1 y7.
   h, p, q are computed in double from the four coefficients and memoised per thread (coefficients repeat: they are a function of the cutoff).
   Checked against the scalar kernel: tests/span_check.c. */
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(TSF_NO_AVX2)
#include <immintrin.h>
struct tsf_bq8 { float a0, a1, b1, b2; float hp[16]; float p[8], q[8]; float g1[8], g2[8], A[4]; int ok; };
static int tsf_has_avx2 = -1;
#define TSF_HAVE_AVX2_DISPATCH 1

/* Everything below follows from three sequences that obey the filter's own recurrence u[n] = -b1 u[n-1] - b2 u[n-2]:
   h (impulse response: h0=a0, h1=a1-b1 h0, h2=a0-b1 h1-b2 h0, then the recurrence), p (zero-input response to state (1,0): 1, -b1, ...)
   and q (to state (0,1): 0, 1, ...). With a unit input at k, y[n]=h[n-k], so the state after the block is
       z2' = a0 x7 - b2 y7,  z1' = a1 x7 + (a0 x6 - b2 y6) - b1 y7     ->  g2[k] = [k=7] a0 - b2 h[7-k],  g1[k] = [k=7] a1 + [k=6] a0 - b2 h[6-k] - b1 h[7-k]
   and for the state-only part:  A = [[-b2 p6 - b1 p7, -b2 q6 - b1 q7], [-b2 p7, -b2 q7]]  (z1 row, z2 row; columns = z1, z2 inputs).
   About 100 flops, so it is cheap enough to build whenever the coefficients are new. */
static const struct tsf_bq8* tsf_bq8_get(const struct tsf_voice_lowpass* lp)
{
	unsigned a, b, c, d; memcpy(&a, &lp->a0, 4); memcpy(&b, &lp->a1, 4); memcpy(&c, &lp->b1, 4); memcpy(&d, &lp->b2, 4);
	unsigned h = ((a * 2654435761u) ^ (b * 40503u) ^ (c * 2246822519u) ^ (d * 3266489917u)) >> 8 & 255u;
	TSF_PER_THREAD(struct tsf_bq8, memo, 256);
	struct tsf_bq8* m = &memo[h];
	if (m->ok && m->a0 == lp->a0 && m->a1 == lp->a1 && m->b1 == lp->b1 && m->b2 == lp->b2) return m;
	float a0 = lp->a0, a1 = lp->a1, b1 = lp->b1, b2 = lp->b2, hh[8], *pp = m->p, *qq = m->q;
	hh[0] = a0; hh[1] = a1 - b1 * a0; hh[2] = a0 - b1 * hh[1] - b2 * hh[0];
	for (int n = 3; n < 8; n++) hh[n] = -b1 * hh[n - 1] - b2 * hh[n - 2];
	pp[0] = 1; pp[1] = -b1; qq[0] = 0; qq[1] = 1;
	for (int n = 2; n < 8; n++) { pp[n] = -b1 * pp[n - 1] - b2 * pp[n - 2]; qq[n] = -b1 * qq[n - 1] - b2 * qq[n - 2]; }
	for (int n = 0; n < 8; n++) { m->hp[n] = 0; m->hp[8 + n] = hh[n]; }
	for (int k = 0; k < 8; k++)
	{
		m->g2[k] = (k == 7 ? a0 : 0.0f) - b2 * hh[7 - k];
		m->g1[k] = (k == 7 ? a1 : 0.0f) + (k == 6 ? a0 : 0.0f) - (k <= 6 ? b2 * hh[6 - k] : 0.0f) - b1 * hh[7 - k];
	}
	m->A[0] = -b2 * pp[6] - b1 * pp[7]; m->A[1] = -b2 * qq[6] - b1 * qq[7]; m->A[2] = -b2 * pp[7]; m->A[3] = -b2 * qq[7];
	m->a0 = lp->a0; m->a1 = lp->a1; m->b1 = lp->b1; m->b2 = lp->b2; m->ok = 1;
	return m;
}

/* Renders floor(cnt/8)*8 samples and returns how many it did; the caller finishes the remainder with the scalar kernel. */
__attribute__((target("avx2,fma")))
static int tsf_span_mono_avx2(const short* TSF_RESTRICT input, tsf_u64* ioPhase, tsf_u64 inc, float* TSF_RESTRICT out, int cnt, float gain,
                              struct tsf_voice_lowpass* lp, int lpActive)
{
	int nb = cnt >> 3; if (!nb) return 0;
	const struct tsf_bq8* M = lpActive ? tsf_bq8_get(lp) : (const struct tsf_bq8*)0;
	tsf_u64 phase = *ioPhase;
	const __m256i off0 = _mm256_set_epi64x((long long)(3 * inc), (long long)(2 * inc), (long long)inc, 0);
	const __m256i off1 = _mm256_set_epi64x((long long)(7 * inc), (long long)(6 * inc), (long long)(5 * inc), (long long)(4 * inc));
	const __m256i step = _mm256_set1_epi64x((long long)(8 * inc));
	const __m256i idxLo = _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6), idxHi = _mm256_setr_epi32(1, 3, 5, 7, 1, 3, 5, 7);
	const __m256 inv31 = _mm256_set1_ps(1.0f / 2147483648.0f), gv = _mm256_set1_ps(gain);
	__m256i ph = _mm256_set1_epi64x((long long)phase);
	float a0 = lp->a0, a1 = lp->a1, b1 = lp->b1, b2 = lp->b2, z1 = lp->z1, z2 = lp->z2;
	__m256 P = M ? _mm256_loadu_ps(M->p) : _mm256_setzero_ps(), Q = M ? _mm256_loadu_ps(M->q) : _mm256_setzero_ps();
	__m256 G1 = M ? _mm256_loadu_ps(M->g1) : _mm256_setzero_ps(), G2 = M ? _mm256_loadu_ps(M->g2) : _mm256_setzero_ps();
	float A[4] = {0, 0, 0, 0}; if (M) { A[0] = M->A[0]; A[1] = M->A[1]; A[2] = M->A[2]; A[3] = M->A[3]; }
	for (int b = 0; b < nb; b++)
	{
		__m256i p0 = _mm256_add_epi64(ph, off0), p1 = _mm256_add_epi64(ph, off1);
		__m256i f0 = _mm256_permutevar8x32_epi32(p0, idxLo), f1 = _mm256_permutevar8x32_epi32(p1, idxLo);
		__m256i q0 = _mm256_permutevar8x32_epi32(p0, idxHi), q1 = _mm256_permutevar8x32_epi32(p1, idxHi);
		__m256i frac = _mm256_inserti128_si256(f0, _mm256_castsi256_si128(f1), 1);
		__m256i pos  = _mm256_inserti128_si256(q0, _mm256_castsi256_si128(q1), 1);
		__m256i pairs = _mm256_i32gather_epi32((const int*)(const void*)input, pos, 2); /* two neighbouring samples each */
		__m256 s0 = _mm256_cvtepi32_ps(_mm256_srai_epi32(_mm256_slli_epi32(pairs, 16), 16)), s1 = _mm256_cvtepi32_ps(_mm256_srai_epi32(pairs, 16));
		__m256 alpha = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(frac, 1)), inv31);
		__m256 in = _mm256_mul_ps(_mm256_fmadd_ps(_mm256_sub_ps(s1, s0), alpha, s0), _mm256_set1_ps(TSF_SAMPLE_SCALE));
		if (M)
		{
			float xa[8] __attribute__((aligned(32)));
			_mm256_store_ps(xa, in);
			/* the x-dependent parts do not wait for the state; only the 2-fma state update below is on the loop-carried path */
			__m256 acc = _mm256_mul_ps(_mm256_broadcast_ss(xa + 0), _mm256_loadu_ps(M->hp + 8));
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 1), _mm256_loadu_ps(M->hp + 7), acc);
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 2), _mm256_loadu_ps(M->hp + 6), acc);
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 3), _mm256_loadu_ps(M->hp + 5), acc);
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 4), _mm256_loadu_ps(M->hp + 4), acc);
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 5), _mm256_loadu_ps(M->hp + 3), acc);
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 6), _mm256_loadu_ps(M->hp + 2), acc);
			acc = _mm256_fmadd_ps(_mm256_broadcast_ss(xa + 7), _mm256_loadu_ps(M->hp + 1), acc);
			__m256 m1 = _mm256_mul_ps(in, G1), m2 = _mm256_mul_ps(in, G2);
			__m256 hs = _mm256_hadd_ps(_mm256_hadd_ps(m1, m2), _mm256_hadd_ps(m1, m2)); /* lanes: [d1 lo, d2 lo, ., ., d1 hi, d2 hi, ., .] */
			__m128 d = _mm_add_ps(_mm256_castps256_ps128(hs), _mm256_extractf128_ps(hs, 1)); /* d[0]=sum g1*x, d[1]=sum g2*x */
			acc = _mm256_fmadd_ps(P, _mm256_set1_ps(z1), _mm256_fmadd_ps(Q, _mm256_set1_ps(z2), acc));
			float nz1 = A[0] * z1 + A[1] * z2 + _mm_cvtss_f32(d);
			float nz2 = A[2] * z1 + A[3] * z2 + _mm_cvtss_f32(_mm_shuffle_ps(d, d, 1));
			z1 = nz1; z2 = nz2;
			in = acc;
		}
		_mm256_storeu_ps(out, _mm256_fmadd_ps(in, gv, _mm256_loadu_ps(out)));
		out += 8; ph = _mm256_add_epi64(ph, step);
	}
	*ioPhase = phase + (tsf_u64)(nb * 8) * inc;
	if (M) { lp->z1 = z1; lp->z2 = z2; }
	return nb * 8;
}
#endif
static void tsf_render_span_mono(const short* TSF_RESTRICT input, const float* TSF_RESTRICT inputF, tsf_u64* TSF_RESTRICT ioPhase, tsf_u64 phaseInc,
                                 float* TSF_RESTRICT out, int cnt, float gainMono,
                                 struct tsf_voice_lowpass* TSF_RESTRICT lp, TSF_BOOL lpActive)
{
#if defined(TSF_HAVE_AVX2_DISPATCH)
	/* b2 is the squared pole radius: past 0.8 (cutoffs below ~1 kHz at 48 kHz, or strong resonance) the block form loses accuracy faster than the
	   scalar loop does (see tests/span_check.c), so those voices stay on the scalar kernel. */
	if (!inputF && cnt >= 16 && gainMono != 0.0f && phaseInc != ((tsf_u64)1 << 32) && (!lpActive || lp->b2 < 0.8f))
	{
		if (tsf_has_avx2 < 0) tsf_has_avx2 = (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) ? 1 : 0;
		if (tsf_has_avx2) { int d = tsf_span_mono_avx2(input, ioPhase, phaseInc, out, cnt, gainMono, lp, lpActive); out += d; cnt -= d; if (!cnt) return; }
	}
#endif
	tsf_render_span_mono_ref(input, inputF, ioPhase, phaseInc, out, cnt, gainMono, lp, lpActive);
}

static void tsf_render_span_stereo_i(const short* TSF_RESTRICT input, const float* TSF_RESTRICT inputF, tsf_u64* TSF_RESTRICT ioPhase, tsf_u64 phaseInc,
                                     float* TSF_RESTRICT out, int cnt, float gainLeft, float gainRight,
                                     struct tsf_voice_lowpass* TSF_RESTRICT lp, TSF_BOOL lpActive)
{
	tsf_u64 phase = *ioPhase;
	const float inv31 = 1.0f / 2147483648.0f;
	if (!lpActive)
	{
		if (gainLeft == 0.0f && gainRight == 0.0f)
		{
			*ioPhase = phase + phaseInc * (tsf_u64)cnt;
			return;
		}
		for (int i = 0; i < cnt; i++)
		{
			unsigned int pos = (unsigned int)(phase >> 32);
			float alpha = (float)(int)((unsigned int)phase >> 1) * inv31;
			float s0 = tsf_sample(input, inputF, pos);
			float val = s0 + (tsf_sample(input, inputF, pos + 1) - s0) * alpha;
			out[i * 2]     += val * gainLeft;
			out[i * 2 + 1] += val * gainRight;
			phase += phaseInc;
		}
	}
	else
	{
		float a0 = lp->a0, a1 = lp->a1, b1 = lp->b1, b2 = lp->b2, z1 = lp->z1, z2 = lp->z2;
		for (int i = 0; i < cnt; i++)
		{
			unsigned int pos = (unsigned int)(phase >> 32);
			float alpha = (float)(int)((unsigned int)phase >> 1) * inv31;
			float s0 = tsf_sample(input, inputF, pos);
			float in = s0 + (tsf_sample(input, inputF, pos + 1) - s0) * alpha;
			float y = in * a0 + z1;
			z1 = in * a1 + z2 - b1 * y;
			z2 = in * a0 - b2 * y;
			out[i * 2]     += y * gainLeft;
			out[i * 2 + 1] += y * gainRight;
			phase += phaseInc;
		}
		lp->z1 = z1; lp->z2 = z2;
	}
	*ioPhase = phase;
}

static void tsf_voice_render_ex(tsf* f, struct tsf_voice* v, float* outputBuffer, int numSamples, int mode)
{
	struct tsf_region* region = v->region;
	const short* input = f->fontSamples; const float* inputF = f->floatSamples;
	float* outL = outputBuffer;
	float* outR = (mode == TSF_STEREO_UNWEAVED ? outL + numSamples : TSF_NULL);

	TSF_BOOL updateModEnv = (region->modEnvToPitch || region->modEnvToFilterFc);
	TSF_BOOL updateModLFO = (v->modlfo.delta && (region->modLfoToPitch || region->modLfoToFilterFc || region->modLfoToVolume));
	TSF_BOOL updateVibLFO = (v->viblfo.delta && v->vibToPitch != 0.0f);
	TSF_BOOL isLooping    = (v->loopStart < v->loopEnd && v->loopEnd < region->end);
	unsigned int tmpLoopStart = v->loopStart, tmpLoopEnd = v->loopEnd;
	double tmpSampleEndDbl = (double)region->end, tmpLoopEndDbl = (double)tmpLoopEnd + 1.0;
	double tmpSourceSamplePosition = v->sourceSamplePosition;
	struct tsf_voice_lowpass tmpLowpass = v->lowpass;

	TSF_BOOL dynamicLowpass = (region->modLfoToFilterFc || region->modEnvToFilterFc);
	float tmpSampleRate = f->outSampleRate, tmpInitialFilterFc, tmpModLfoToFilterFc, tmpModEnvToFilterFc;

	TSF_BOOL dynamicPitchRatio = (region->modLfoToPitch || region->modEnvToPitch || v->vibToPitch != 0.0f);
	double pitchRatio;
	float tmpModLfoToPitch, tmpVibLfoToPitch, tmpModEnvToPitch;

	TSF_BOOL dynamicGain = (region->modLfoToVolume != 0);
	float noteGain = 0, tmpModLfoToVolume;

	if (dynamicLowpass) tmpInitialFilterFc = (float)(region->initialFilterFc + v->lowpass.controlCents), tmpModLfoToFilterFc = (float)region->modLfoToFilterFc, tmpModEnvToFilterFc = (float)region->modEnvToFilterFc;
	else tmpInitialFilterFc = 0, tmpModLfoToFilterFc = 0, tmpModEnvToFilterFc = 0;

	if (dynamicPitchRatio) pitchRatio = 0, tmpModLfoToPitch = (float)region->modLfoToPitch, tmpVibLfoToPitch = v->vibToPitch, tmpModEnvToPitch = (float)region->modEnvToPitch;
	else pitchRatio = v->pitchRatio, tmpModLfoToPitch = 0, tmpVibLfoToPitch = 0, tmpModEnvToPitch = 0;

	if (dynamicGain) tmpModLfoToVolume = (float)region->modLfoToVolume * 0.1f;
	else noteGain = v->noteGain, tmpModLfoToVolume = 0;

	TSF_BOOL useFP = (mode != TSF_STEREO_UNWEAVED && region->end > 0 &&
	                  tmpSourceSamplePosition >= 0.0 && tmpSampleEndDbl <= 4294967295.0);
	tsf_u64 phase = useFP ? (tsf_u64)(tmpSourceSamplePosition * 4294967296.0) : 0;
	tsf_u64 sampleEndFP  = (tsf_u64)region->end << 32;
	tsf_u64 sampleLastFP = (tsf_u64)(region->end > 0 ? region->end - 1 : 0) << 32;
	tsf_u64 loopEndFP    = (tsf_u64)tmpLoopEnd << 32;
	tsf_u64 loopWrapFP   = ((tsf_u64)tmpLoopEnd + 1) << 32;
	tsf_u64 loopLenFP    = (tsf_u64)(tmpLoopEnd - tmpLoopStart + 1) << 32;
	tsf_u64 phaseInc     = (!dynamicPitchRatio && useFP && pitchRatio > 0.0 && pitchRatio < 65536.0)
	                       ? (tsf_u64)(pitchRatio * 4294967296.0) : 0;

	while (numSamples)
	{
		float gainMono, gainLeft, gainRight;
		int fxAt = v->fxPos, room = TSF_RENDER_EFFECTSAMPLEBLOCK - fxAt;
		int blockSamples = (numSamples > room ? room : numSamples);
		numSamples -= blockSamples;
		v->fxPos = (fxAt + blockSamples) % TSF_RENDER_EFFECTSAMPLEBLOCK;

		if (dynamicLowpass)
		{
			float fres = tmpInitialFilterFc + v->modlfo.level * tmpModLfoToFilterFc + v->modenv.level * tmpModEnvToFilterFc;
			/* when the cutoff has not moved since the last chunk (modulation envelope in sustain / finished) the coefficients are still valid */
			if (fres != v->lpFres || tmpLowpass.a0 < 0.0f)
			{
				const TSF_BOOL wasActive = tmpLowpass.active;
				tsf_voice_lowpass_cutoff(&tmpLowpass, fres, tmpSampleRate);
				if (tmpLowpass.isControlled && tmpLowpass.active && !wasActive && v->lpFres != TSF_NOT_SOUNDED)
					tsf_voice_lowpass_adapt(&tmpLowpass, TSF_NULL, tsf_sample(input, inputF, (unsigned int)(useFP ? (double)phase * (1.0 / 4294967296.0) : tmpSourceSamplePosition)));
				v->lpFres = fres;
			}
		}

		if (dynamicPitchRatio)
		{
			pitchRatio = tsf_timecents2Secsd(v->pitchInputTimecents + (v->modlfo.level * tmpModLfoToPitch + v->viblfo.level * tmpVibLfoToPitch + v->modenv.level * tmpModEnvToPitch)) * v->pitchOutputFactor;
			phaseInc = (useFP && pitchRatio > 0.0 && pitchRatio < 65536.0) ? (tsf_u64)(pitchRatio * 4294967296.0) : 0;
		}

		if (dynamicGain)
			noteGain = tsf_decibelsToGain(v->noteGainDB + (v->modlfo.level * tmpModLfoToVolume));

		gainMono = noteGain * v->ampenv.level;

		tsf_voice_envelope_process(&v->ampenv, blockSamples, tmpSampleRate);
		if (updateModEnv) tsf_voice_envelope_process(&v->modenv, blockSamples, tmpSampleRate);
		if (updateModLFO) tsf_voice_lfo_process(&v->modlfo, blockSamples);
		if (updateVibLFO) tsf_voice_lfo_process(&v->viblfo, blockSamples);

		if (useFP && phaseInc > 0)
		{
			int rem = blockSamples;
			gainLeft = gainMono * v->panFactorLeft;
			gainRight = gainMono * v->panFactorRight;

			if (isLooping)
			{
				while (rem > 0 && phase < sampleEndFP)
				{
					if (phase < loopEndFP)
					{
						tsf_u64 avail = loopEndFP - phase;
						tsf_u64 steps = (avail - 1) / phaseInc + 1;
						int cnt = steps < (tsf_u64)rem ? (int)steps : rem;
						if (mode == TSF_MONO) { tsf_render_span_mono(input, inputF, &phase, phaseInc, outL, cnt, gainMono, &tmpLowpass, tmpLowpass.active); outL += cnt; }
						else { tsf_render_span_stereo_i(input, inputF, &phase, phaseInc, outL, cnt, gainLeft, gainRight, &tmpLowpass, tmpLowpass.active); outL += cnt * 2; }
						while (phase >= loopWrapFP) phase -= loopLenFP;
						rem -= cnt;
					}
					else
					{
						unsigned int pos = (unsigned int)(phase >> 32);
						float alpha = (float)((unsigned int)phase) * (1.0f / 4294967296.0f);
						float s0 = tsf_sample(input, inputF, pos);
						float val = s0 + (tsf_sample(input, inputF, tmpLoopStart) - s0) * alpha;
						if (tmpLowpass.active) val = tsf_voice_lowpass_process(&tmpLowpass, val);
						if (mode == TSF_MONO) *outL++ += val * gainMono;
						else { *outL++ += val * gainLeft; *outL++ += val * gainRight; }
						phase += phaseInc;
						while (phase >= loopWrapFP) phase -= loopLenFP;
						rem--;
					}
				}
			}
			else
			{
				while (rem > 0 && phase < sampleEndFP)
				{
					if (phase < sampleLastFP)
					{
						tsf_u64 avail = sampleLastFP - phase;
						tsf_u64 steps = (avail - 1) / phaseInc + 1;
						int cnt = steps < (tsf_u64)rem ? (int)steps : rem;
						if (mode == TSF_MONO) { tsf_render_span_mono(input, inputF, &phase, phaseInc, outL, cnt, gainMono, &tmpLowpass, tmpLowpass.active); outL += cnt; }
						else { tsf_render_span_stereo_i(input, inputF, &phase, phaseInc, outL, cnt, gainLeft, gainRight, &tmpLowpass, tmpLowpass.active); outL += cnt * 2; }
						rem -= cnt;
					}
					else
					{
						float val = tsf_sample(input, inputF, (unsigned int)(phase >> 32));
						if (tmpLowpass.active) val = tsf_voice_lowpass_process(&tmpLowpass, val);
						if (mode == TSF_MONO) *outL++ += val * gainMono;
						else { *outL++ += val * gainLeft; *outL++ += val * gainRight; }
						phase += phaseInc;
						rem--;
					}
				}
			}

			if (phase >= sampleEndFP || v->ampenv.segment == TSF_SEGMENT_DONE ||
			    (v->ampenv.segment == TSF_SEGMENT_RELEASE && !dynamicGain && v->ampenv.level * noteGain < tsf_releaseKill))
			{
				tsf_voice_kill(v);
				return;
			}
		}
		else
		{
			if (useFP) { tmpSourceSamplePosition = (double)phase * (1.0 / 4294967296.0); useFP = TSF_FALSE; }
			gainLeft = gainMono * v->panFactorLeft;
			gainRight = gainMono * v->panFactorRight;
			while (blockSamples-- && tmpSourceSamplePosition < tmpSampleEndDbl)
			{
				unsigned int pos = (unsigned int)tmpSourceSamplePosition;
				unsigned int nextPos = (pos >= tmpLoopEnd && isLooping ? tmpLoopStart : (pos + 1 < region->end ? pos + 1 : pos));
				float alpha = (float)(tmpSourceSamplePosition - pos);
				float s0 = tsf_sample(input, inputF, pos);
				float val = s0 + (tsf_sample(input, inputF, nextPos) - s0) * alpha;
				if (tmpLowpass.active) val = tsf_voice_lowpass_process(&tmpLowpass, val);
				if (mode == TSF_STEREO_INTERLEAVED) { *outL++ += val * gainLeft; *outL++ += val * gainRight; }
				else if (mode == TSF_STEREO_UNWEAVED) { *outL++ += val * gainLeft; *outR++ += val * gainRight; }
				else *outL++ += val * gainMono;
				tmpSourceSamplePosition += pitchRatio;
				if (tmpSourceSamplePosition >= tmpLoopEndDbl && isLooping) tmpSourceSamplePosition -= (tmpLoopEnd - tmpLoopStart + 1.0);
			}
			if (tmpSourceSamplePosition >= tmpSampleEndDbl || v->ampenv.segment == TSF_SEGMENT_DONE ||
			    (v->ampenv.segment == TSF_SEGMENT_RELEASE && !dynamicGain && v->ampenv.level * noteGain < tsf_releaseKill))
			{
				tsf_voice_kill(v);
				return;
			}
		}
	}

	v->sourceSamplePosition = useFP ? (double)phase * (1.0 / 4294967296.0) : tmpSourceSamplePosition;
	if (tmpLowpass.active || dynamicLowpass) v->lowpass = tmpLowpass;
}

/* ---- Lane renderer: many voices side by side (AVX2+FMA) ---------------------------------------------------------------------
   tsf_voice_render_ex vectorises along time, where the lowpass recurrence, the gathers and the per-chunk setup dominate. Here one SIMD lane is one
   voice, so the recurrence vectorises as it stands (same transposed direct form II as the scalar loop, valid for every cutoff and Q).
     tsf_lanes_add_until  as below, for a voice that is released at sample `stop` of the block (-1 = not).
     tsf_lanes_add    per voice: runs envelopes/LFOs, stores one (a0,b1,b2,gain) set per effect chunk and the interpolated input.
     tsf_lanes_flush  filters up to TSF_LANES voices at once and mixes them into out, see TSF_MIX_STRIDE.
   Every voice keeps its own effect grid (tsf_voice.fxPos): its samples are stored shifted by fxPos so that chunk edges line up across lanes, and
   the mix undoes the shift. Only the first and the last chunk are partial; there a mask freezes the filter state of the lanes that are outside.
   tsf_lanes_add returns 0 without touching the voice when it cannot take it (see the checks); the caller then uses tsf_voice_render_ex.
   A voice must not be rendered again before the flush: its filter state is written back there. */
#if defined(TSF_HAVE_AVX2_DISPATCH) && (TSF_RENDER_EFFECTSAMPLEBLOCK % 8 == 0) && !defined(TSF_NO_LANES)
#define TSF_HAVE_LANES 1
#define TSF_LANES 16
#define TSF_LANES_MAXN 512 /* longest block */
#define TSF_LANES_FX TSF_RENDER_EFFECTSAMPLEBLOCK
#define TSF_LANES_CHUNKS (TSF_LANES_MAXN / TSF_LANES_FX + 1)
/* Shared filters of one key. The filter is linear, so voices with the same coefficients and pan can be summed first and filtered once. A fixed cutoff
   gets a filter of its own coefficients; a moving one crossfades between the two nearest of a fixed grid (error about -40 dB). A voice may change
   between its own filter and a shared one: its state is added to the shared one, and what it leaves there rings out. That is only smooth while the
   cutoff stays about the same, so voices swept by MIDI filter controllers keep their own filter. */
#define TSF_BANK_FILTERS 48
#define TSF_BANK_CENTS 300 /* grid of the moving cutoffs */
#define TSF_BANK_FIXED (-0x7fffffff) /* grid value of a filter with a fixed cutoff */
struct tsf_bank_filter { struct tsf_voice_lowpass lowpass; float panL, panR; int grid; unsigned key; tsf_u16 sends; TSF_BOOL used; };
struct tsf_bank { int count; struct tsf_bank_filter filters[TSF_BANK_FILTERS]; };

/* Voices of a key with the same pitch ratio, summed before they are interpolated: that is linear too, so it can be done once for the sum. A bus runs through
   the source samples at `phase`, a voice is added shifted by the constant fraction of a sample between the two (4 point Lagrange). One bus per ratio and filter. */
#define TSF_BUSES 32
#define TSF_BUS_RATIO 4 /* highest pitch ratio */
#define TSF_BUS_GROUPS (TSF_LANES_MAXN * TSF_BUS_RATIO / 16 + 1) /* of 16 source samples */
#define TSF_BUS_GAINS 24 /* effect chunks, and some for what a bus reaches beyond the block */
#define TSF_BUS_PHASE(B, INC) ((tsf_u64)(tsf_u32)((B)->clock * (INC)) + ((tsf_u64)1 << 32)) /* position of a bus at the start of the block: 1 to 2, as the interpolation needs the sample before too (without it every block begins with a click); continues from block to block */
struct tsf_bus
{
	tsf_u64 inc; int filter, groups;
	/* 8 even samples, then the 8 odd ones. Aligned to cache lines, and with some groups more than needed so that neighbouring buses are not nearly a multiple of 4 KB
	   apart, which the CPU would mistake for the same address when both are written in turn. */
	float sum[TSF_BUS_GROUPS + 15][16] __attribute__((aligned(64)));
};

struct tsf_steady_buses { tsf_u64 inc; float panL, panR, QInv; int line; short filterLo, filterHi, lo, hi; tsf_u16 sends; }; /* which filters and buses voices with these values go to */

struct tsf_lanes
{
	struct tsf_steady_buses steadyBuses[16]; /* by the low bits of the line; inc 0: empty */
	struct tsf_bus buses[TSF_BUSES]; int numBuses; signed char busHint[TSF_BANK_FILTERS]; /* per filter: the bus found last */
	tsf_u64 clock; /* samples rendered so far: makes the phase of a bus continue from block to block */
	struct tsf_bank* bank; /* if set, filtered voices are collected for its filters (tsf_bank_begin / tsf_bank_end) instead of taking a lane */
	signed char bankHint[64]; /* the filters found last, by the top bits of their key */
	float bankInput[TSF_BANK_FILTERS][TSF_LANES_MAXN] __attribute__((aligned(64)));
	int count, frames;
	unsigned int fixed; /* bit per lane: the cutoff is not modulated, the coefficients come from the voice instead of cents[][] */
	float cents[TSF_LANES_CHUNKS][TSF_LANES];
	float a0[TSF_LANES_CHUNKS][TSF_LANES], b1[TSF_LANES_CHUNKS][TSF_LANES], b2[TSF_LANES_CHUNKS][TSF_LANES], gain[TSF_LANES_CHUNKS][TSF_LANES];
	float z1[TSF_LANES], z2[TSF_LANES], panL[TSF_LANES], panR[TSF_LANES];
	tsf_u16 sends[TSF_LANES];
	int shift[TSF_LANES];
	struct tsf_voice_lowpass* lowpass[TSF_LANES];
	float rate;
	float x[TSF_LANES][TSF_LANES_MAXN + TSF_LANES_FX + 32]; /* input, overwritten with the filtered output */
};
#define TSF_AVX2_FN __attribute__((target("avx2,fma")))
#define TSF_AVX2_INLINE __attribute__((target("avx2,fma"), always_inline)) static inline

/* Linear interpolation of n samples (writes up to 7 more). Pitch ratio <= 2 with a loop of at least 32 source samples, or <= 8 with at least 128; n * inc has to stay inside the sample if not looping.
   Positions inside a group of 8 are 4.28 fixed point relative to the first one, so plain loads and permutes replace the gathers. Near the loop end
   the group reads from `seam`, a copy of the samples on both sides of the jump, which keeps the loop free of branches. */
TSF_AVX2_INLINE __m256 tsf_lanes_interp8(const float* input, const float* seamBase, unsigned int seamAt, tsf_u64 phase, tsf_u64 inc, __m256i steps, int wide)
{
	unsigned int pos = (unsigned int)(phase >> 32);
	const float *direct = input + pos, *copied = seamBase + (tsf_u64)(pos - seamAt), *src = (pos >= seamAt ? copied : direct);
	__m256i rel; __m256 s0, s1;
	if (wide == 2)
	{
		/* samples too far apart for a permute: load the 8 (s0, s1) pairs one by one */
		const tsf_u64 fr = phase & 0xFFFFFFFFu;
		#define TSF_PAIRS(A, B) _mm_loadh_pi(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i*)(src + ((fr + (A) * inc) >> 32)))), (const __m64*)(src + ((fr + (B) * inc) >> 32)))
		__m256 lo = _mm256_insertf128_ps(_mm256_castps128_ps256(TSF_PAIRS(0, 1)), TSF_PAIRS(4, 5), 1);
		__m256 hi = _mm256_insertf128_ps(_mm256_castps128_ps256(TSF_PAIRS(2, 3)), TSF_PAIRS(6, 7), 1);
		#undef TSF_PAIRS
		s0 = _mm256_shuffle_ps(lo, hi, 0x88); s1 = _mm256_shuffle_ps(lo, hi, 0xDD);
		rel = _mm256_srli_epi32(_mm256_add_epi32(steps, _mm256_set1_epi32((int)(unsigned int)phase)), 4); /* steps: fraction of i * inc in .32 here */
	}
	else if (wide)
	{
		tsf_u64 half = (phase & 0xFFFFFFFFu) + 4 * inc;
		const float* src4 = src + (unsigned int)(half >> 32);
		rel = _mm256_add_epi32(steps, _mm256_setr_m128i(_mm_set1_epi32((int)((unsigned int)phase >> 4)), _mm_set1_epi32((int)((unsigned int)half >> 4))));
		__m256i idx = _mm256_srli_epi32(rel, 28);
		s0 = _mm256_blend_ps(_mm256_permutevar8x32_ps(_mm256_loadu_ps(src), idx), _mm256_permutevar8x32_ps(_mm256_loadu_ps(src4), idx), 0xF0);
		s1 = _mm256_blend_ps(_mm256_permutevar8x32_ps(_mm256_loadu_ps(src + 1), idx), _mm256_permutevar8x32_ps(_mm256_loadu_ps(src4 + 1), idx), 0xF0);
	}
	else
	{
		rel = _mm256_add_epi32(steps, _mm256_set1_epi32((int)((unsigned int)phase >> 4)));
		__m256i idx = _mm256_srli_epi32(rel, 28);
		s0 = _mm256_permutevar8x32_ps(_mm256_loadu_ps(src), idx);
		s1 = _mm256_permutevar8x32_ps(_mm256_loadu_ps(src + 1), idx);
	}
	__m256 alpha = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(rel, _mm256_set1_epi32(0x0FFFFFFF))), _mm256_set1_ps(1.0f / 268435456.0f));
	return _mm256_fmadd_ps(_mm256_sub_ps(s1, s0), alpha, s0);
}
/* The same for 16 bit samples. */
TSF_AVX2_INLINE __m256 tsf_lanes_interp8_16(const short* input, const short* seamBase, unsigned int seamAt, tsf_u64 phase, tsf_u64 inc, __m256i steps, int wide)
{
	unsigned int pos = (unsigned int)(phase >> 32);
	const short *direct = input + pos, *copied = seamBase + (tsf_u64)(pos - seamAt), *src = (pos >= seamAt ? copied : direct);
	__m256i rel, pairs; /* pairs: the two samples to blend, in one 32 bit element */
	if (wide == 2)
	{
		/* samples too far apart for a shuffle */
		const tsf_u64 fr = phase & 0xFFFFFFFFu; int at[8];
		for (int i = 0; i < 8; i++) TSF_MEMCPY(&at[i], src + ((fr + (tsf_u64)i * inc) >> 32), 4);
		pairs = _mm256_loadu_si256((const __m256i*)at);
		rel = _mm256_srli_epi32(_mm256_add_epi32(steps, _mm256_set1_epi32((int)(unsigned int)phase)), 4); /* steps: fraction of i * inc in .32 here */
	}
	else if (wide)
	{
		/* up to a pitch ratio of 2, the samples for 4 results are within 8: one shuffle in each half */
		const tsf_u64 half = (phase & 0xFFFFFFFFu) + 4 * inc;
		rel = _mm256_add_epi32(steps, _mm256_setr_m128i(_mm_set1_epi32((int)((unsigned int)phase >> 4)), _mm_set1_epi32((int)((unsigned int)half >> 4))));
		__m256i at = _mm256_shuffle_epi8(_mm256_srli_epi32(rel, 28), _mm256_setr_epi8(0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12, 0, 0, 0, 0, 4, 4, 4, 4, 8, 8, 8, 8, 12, 12, 12, 12));
		at = _mm256_add_epi8(_mm256_add_epi8(at, at), _mm256_set1_epi32(0x03020100));
		pairs = _mm256_shuffle_epi8(_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((const __m128i*)src)), _mm_loadu_si128((const __m128i*)(src + (unsigned int)(half >> 32))), 1), at);
	}
	else
	{
		/* up to a pitch ratio of 1 they are within 9: make all 8 pairs, then pick */
		rel = _mm256_add_epi32(steps, _mm256_set1_epi32((int)((unsigned int)phase >> 4)));
		pairs = _mm256_shuffle_epi8(_mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128((const __m128i*)src)), _mm_loadu_si128((const __m128i*)(src + 4)), 1),
			_mm256_setr_epi8(0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 8, 9, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 8, 9));
		pairs = _mm256_permutevar8x32_epi32(pairs, _mm256_srli_epi32(rel, 28));
	}
	/* blend with 15 bit weights: w for the second sample, 32767 - w for the first */
	__m256i w = _mm256_and_si256(_mm256_srli_epi32(rel, 13), _mm256_set1_epi32(0x7FFF));
	w = _mm256_xor_si256(_mm256_or_si256(_mm256_slli_epi32(w, 16), w), _mm256_set1_epi32(0x7FFF));
	return _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_madd_epi16(pairs, w)), _mm256_set1_ps(TSF_SAMPLE_SCALE / 32767.0f));
}
/* The driver for both kinds of samples: reads in16 or inF, depending on is16. */
TSF_AVX2_INLINE tsf_u64 tsf_lanes_interp(const short* in16, const float* inF, TSF_BOOL is16, tsf_u64 phase, tsf_u64 inc, float* out, int n, TSF_BOOL loop, unsigned int loopStart, unsigned int loopEnd, int wide)
{
	const __m256i iota = wide == 1 ? _mm256_setr_epi32(0, 1, 2, 3, 0, 1, 2, 3) : _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
	const __m256i steps = _mm256_mullo_epi32(iota, _mm256_set1_epi32(wide == 2 ? (int)(unsigned int)inc : (int)(inc >> 4)));
	const tsf_u64 wrapAt = ((tsf_u64)loopEnd + 1) << 32, loopLen = (tsf_u64)(loopEnd - loopStart + 1) << 32;
	const unsigned int reach = (wide == 2 ? 72 : 24), seamAt = loop ? loopEnd - (reach - 1) : 0xFFFFFFFFu; /* groups starting here or later use the seam copy */
	short seam16[144]; float seamF[144]; const short* base16 = in16; const float* baseF = inF;
	if (loop)
	{
		for (unsigned int k = 0; k < reach; k += 8)
		{
			if (!is16)
			{
				_mm256_storeu_ps(seamF + k, _mm256_loadu_ps(inF + seamAt + k));
				_mm256_storeu_ps(seamF + reach + k, _mm256_loadu_ps(inF + loopStart + k));
			}
			else
			{
				_mm_storeu_si128((__m128i*)(seam16 + k), _mm_loadu_si128((const __m128i*)(in16 + seamAt + k)));
				_mm_storeu_si128((__m128i*)(seam16 + reach + k), _mm_loadu_si128((const __m128i*)(in16 + loopStart + k)));
			}
		}
		base16 = seam16; baseF = seamF;
	}
	#define TSF_INTERP8(P) (!is16 ? tsf_lanes_interp8(inF, baseF, seamAt, P, inc, steps, wide) : tsf_lanes_interp8_16(in16, base16, seamAt, P, inc, steps, wide))
	#define TSF_WRAP(P) (loop && (P) >= wrapAt ? (P) - loopLen : (P))
	/* two groups per step: the wrap of the phase is the only thing one iteration waits for from the one before */
	const tsf_u64 inc8 = inc * 8, inc16 = inc * 16;
	int i = 0;
	for (; i + 16 <= n; i += 16)
	{
		const tsf_u64 mid = phase + inc8, next = phase + inc16;
		_mm256_storeu_ps(out + i, TSF_INTERP8(phase));
		_mm256_storeu_ps(out + i + 8, TSF_INTERP8(TSF_WRAP(mid)));
		phase = TSF_WRAP(next);
	}
	for (; i < n; i += 8)
	{
		const tsf_u64 next = phase + inc * (tsf_u64)(n - i < 8 ? n - i : 8);
		_mm256_storeu_ps(out + i, TSF_INTERP8(phase));
		phase = TSF_WRAP(next);
	}
	#undef TSF_WRAP
	#undef TSF_INTERP8
	return phase;
}
/* All arguments that decide between code paths are constants here, so that each case gets a loop of its own. */
TSF_AVX2_INLINE tsf_u64 tsf_lanes_interp_cases(const short* in16, const float* inF, TSF_BOOL is16, tsf_u64 phase, tsf_u64 inc, float* out, int n, TSF_BOOL loop, unsigned int loopStart, unsigned int loopEnd)
{
	if (inc > ((tsf_u64)2 << 32))
		return loop ? tsf_lanes_interp(in16, inF, is16, phase, inc, out, n, 1, loopStart, loopEnd, 2) : tsf_lanes_interp(in16, inF, is16, phase, inc, out, n, 0, 0, 0, 2);
	if (inc <= ((tsf_u64)1 << 32))
		return loop ? tsf_lanes_interp(in16, inF, is16, phase, inc, out, n, 1, loopStart, loopEnd, 0) : tsf_lanes_interp(in16, inF, is16, phase, inc, out, n, 0, 0, 0, 0);
	return loop ? tsf_lanes_interp(in16, inF, is16, phase, inc, out, n, 1, loopStart, loopEnd, 1) : tsf_lanes_interp(in16, inF, is16, phase, inc, out, n, 0, 0, 0, 1);
}
TSF_AVX2_FN static tsf_u64 tsf_lanes_interp_16(const short* input, tsf_u64 phase, tsf_u64 inc, float* out, int n, TSF_BOOL loop, unsigned int loopStart, unsigned int loopEnd)
{
	return tsf_lanes_interp_cases(input, TSF_NULL, 1, phase, inc, out, n, loop, loopStart, loopEnd);
}
TSF_AVX2_FN static tsf_u64 tsf_lanes_interp_f(const float* input, tsf_u64 phase, tsf_u64 inc, float* out, int n, TSF_BOOL loop, unsigned int loopStart, unsigned int loopEnd)
{
	return tsf_lanes_interp_cases(TSF_NULL, input, 0, phase, inc, out, n, loop, loopStart, loopEnd);
}

/* Same, from memory: the 128 bit halves are paired by the loads, which saves the 8 cross-lane shuffles. */
TSF_AVX2_INLINE void tsf_lanes_load8x8(const float* p, size_t stride, __m256* r)
{
	__m256 q[8];
	#pragma GCC unroll 4
	for (int k = 0; k < 4; k++)
	{
		q[k]     = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(p + k * stride)), _mm_loadu_ps(p + (k + 4) * stride), 1);
		q[k + 4] = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(p + k * stride + 4)), _mm_loadu_ps(p + (k + 4) * stride + 4), 1);
	}
	#pragma GCC unroll 2
	for (int h = 0; h < 8; h += 4)
	{
		__m256 a0 = _mm256_unpacklo_ps(q[h], q[h + 1]), a1 = _mm256_unpackhi_ps(q[h], q[h + 1]), a2 = _mm256_unpacklo_ps(q[h + 2], q[h + 3]), a3 = _mm256_unpackhi_ps(q[h + 2], q[h + 3]);
		r[h] = _mm256_shuffle_ps(a0, a2, 0x44); r[h + 1] = _mm256_shuffle_ps(a0, a2, 0xEE); r[h + 2] = _mm256_shuffle_ps(a1, a3, 0x44); r[h + 3] = _mm256_shuffle_ps(a1, a3, 0xEE);
	}
}
TSF_AVX2_INLINE void tsf_lanes_transpose(__m256* r)
{
	__m256 a0 = _mm256_unpacklo_ps(r[0], r[1]), a1 = _mm256_unpackhi_ps(r[0], r[1]), a2 = _mm256_unpacklo_ps(r[2], r[3]), a3 = _mm256_unpackhi_ps(r[2], r[3]);
	__m256 a4 = _mm256_unpacklo_ps(r[4], r[5]), a5 = _mm256_unpackhi_ps(r[4], r[5]), a6 = _mm256_unpacklo_ps(r[6], r[7]), a7 = _mm256_unpackhi_ps(r[6], r[7]);
	__m256 b0 = _mm256_shuffle_ps(a0, a2, 0x44), b1 = _mm256_shuffle_ps(a0, a2, 0xEE), b2 = _mm256_shuffle_ps(a1, a3, 0x44), b3 = _mm256_shuffle_ps(a1, a3, 0xEE);
	__m256 b4 = _mm256_shuffle_ps(a4, a6, 0x44), b5 = _mm256_shuffle_ps(a4, a6, 0xEE), b6 = _mm256_shuffle_ps(a5, a7, 0x44), b7 = _mm256_shuffle_ps(a5, a7, 0xEE);
	r[0] = _mm256_permute2f128_ps(b0, b4, 0x20); r[1] = _mm256_permute2f128_ps(b1, b5, 0x20); r[2] = _mm256_permute2f128_ps(b2, b6, 0x20); r[3] = _mm256_permute2f128_ps(b3, b7, 0x20);
	r[4] = _mm256_permute2f128_ps(b0, b4, 0x31); r[5] = _mm256_permute2f128_ps(b1, b5, 0x31); r[6] = _mm256_permute2f128_ps(b2, b6, 0x31); r[7] = _mm256_permute2f128_ps(b3, b7, 0x31);
}

/* Cutoffs of 8 lanes in cents (<= 13500, rate > 40 kHz) -> lowpass coefficients. Same formulas as tsf_voice_lowpass_setup, in double, with
   K = tan(pi fc) = N / D multiplied through so that one division is left: a0 = N^2 / S, b1 = 2 (N^2 - D^2) / S, b2 = (D^2 - q N D + N^2) / S, S = D^2 + q N D + N^2. */
TSF_AVX2_INLINE void tsf_lanes_coefs(const float* cents, const float* qInv, float rate, float* a0, float* b1, float* b2)
{
	#define TSF_PD(X) _mm256_set1_pd(X)
	__m128 ra[2], r1[2], r2[2];
	for (int h = 0; h < 2; h++)
	{
		__m256d e = _mm256_mul_pd(_mm256_cvtps_pd(_mm_loadu_ps(cents + h * 4)), TSF_PD(1.0 / 1200.0));
		__m256d r = _mm256_round_pd(e, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC), y = _mm256_mul_pd(_mm256_sub_pd(e, r), TSF_PD(0.6931471805599453));
		__m256d p = TSF_PD(1.0 / 5040);
		p = _mm256_fmadd_pd(p, y, TSF_PD(1.0 / 720)); p = _mm256_fmadd_pd(p, y, TSF_PD(1.0 / 120)); p = _mm256_fmadd_pd(p, y, TSF_PD(1.0 / 24));
		p = _mm256_fmadd_pd(p, y, TSF_PD(1.0 / 6)); p = _mm256_fmadd_pd(p, y, TSF_PD(0.5)); p = _mm256_fmadd_pd(p, y, TSF_PD(1.0)); p = _mm256_fmadd_pd(p, y, TSF_PD(1.0));
		__m256i ex = _mm256_slli_epi64(_mm256_add_epi64(_mm256_cvtepi32_epi64(_mm256_cvtpd_epi32(r)), _mm256_set1_epi64x(1023)), 52);
		__m256d x = _mm256_mul_pd(_mm256_mul_pd(p, _mm256_castsi256_pd(ex)), TSF_PD(TSF_PI * (double)8.176f / (double)rate));
		__m256d inv = _mm256_cmp_pd(x, TSF_PD(0.7853981633974483), _CMP_GT_OQ);
		x = _mm256_blendv_pd(x, _mm256_sub_pd(TSF_PD(1.5707963267948966), x), inv);
		__m256d x2 = _mm256_mul_pd(x, x);
		__m256d n0 = _mm256_mul_pd(x, _mm256_fnmadd_pd(x2, _mm256_fnmadd_pd(x2, _mm256_sub_pd(TSF_PD(378.0), x2), TSF_PD(17325.0)), TSF_PD(135135.0)));
		__m256d d0 = _mm256_fnmadd_pd(x2, _mm256_fnmadd_pd(x2, _mm256_fnmadd_pd(x2, TSF_PD(28.0), TSF_PD(3150.0)), TSF_PD(62370.0)), TSF_PD(135135.0));
		__m256d N = _mm256_blendv_pd(n0, d0, inv), D = _mm256_blendv_pd(d0, n0, inv);
		__m256d NN = _mm256_mul_pd(N, N), DD = _mm256_mul_pd(D, D), qnd = _mm256_mul_pd(_mm256_cvtps_pd(_mm_loadu_ps(qInv + h * 4)), _mm256_mul_pd(N, D)), sum = _mm256_add_pd(NN, DD);
		__m256d norm = _mm256_div_pd(TSF_PD(1.0), _mm256_add_pd(sum, qnd)), dif = _mm256_sub_pd(NN, DD);
		ra[h] = _mm256_cvtpd_ps(_mm256_mul_pd(NN, norm)); r1[h] = _mm256_cvtpd_ps(_mm256_mul_pd(_mm256_add_pd(dif, dif), norm)); r2[h] = _mm256_cvtpd_ps(_mm256_mul_pd(_mm256_sub_pd(sum, qnd), norm));
	}
	_mm256_storeu_ps(a0, _mm256_setr_m128(ra[0], ra[1])); _mm256_storeu_ps(b1, _mm256_setr_m128(r1[0], r1[1])); _mm256_storeu_ps(b2, _mm256_setr_m128(r2[0], r2[1]));
	#undef TSF_PD
}

/* Fills a0/b1/b2 of all chunks from cents[][]; rows whose cutoffs are still within tsf_lanesCents of the last computed ones are copied. */
TSF_AVX2_FN static void tsf_lanes_setup(struct tsf_lanes* B, int lanes)
{
	int chunks = B->frames / TSF_LANES_FX + 1;
	for (int g = 0; g < lanes; g += 8)
	{
		unsigned int fixed = B->fixed >> g & 255u;
		if (fixed == 255u) continue;
		struct tsf_voice_lowpass keep[8]; float q[8];
		for (int l = 0; l < 8; l++) { q[l] = (g + l < B->count ? B->lowpass[g + l]->QInv : 1.0f); if (fixed >> l & 1) { keep[l].a0 = B->a0[0][g + l]; keep[l].b1 = B->b1[0][g + l]; keep[l].b2 = B->b2[0][g + l]; } }
		__m256 used = _mm256_setzero_ps();
		for (int c = 0; c < chunks; c++)
		{
			__m256 now = _mm256_loadu_ps(B->cents[c] + g);
			__m256 moved = _mm256_andnot_ps(_mm256_set1_ps(-0.0f), _mm256_sub_ps(now, used));
			/* the voice keeps the last row together with its cutoff, so that one has to match */
			if (c && _mm256_movemask_ps(_mm256_cmp_ps(moved, _mm256_set1_ps(c == chunks - 1 ? 0.0f : tsf_lanesCents), _CMP_NLE_UQ)) == 0)
			{
				_mm256_storeu_ps(B->a0[c] + g, _mm256_loadu_ps(B->a0[c - 1] + g)); _mm256_storeu_ps(B->b1[c] + g, _mm256_loadu_ps(B->b1[c - 1] + g)); _mm256_storeu_ps(B->b2[c] + g, _mm256_loadu_ps(B->b2[c - 1] + g));
				continue;
			}
			used = now;
			tsf_lanes_coefs(B->cents[c] + g, q, B->rate, B->a0[c] + g, B->b1[c] + g, B->b2[c] + g);
			for (unsigned int l = 0; fixed >> l; l++) if (fixed >> l & 1) { B->a0[c][g + l] = keep[l].a0; B->b1[c][g + l] = keep[l].b1; B->b2[c][g + l] = keep[l].b2; }
		}
	}
}

/* One effect chunk for G groups of 8 lanes. edge: 0 = all lanes run, 1 = lanes run from their shift on (first chunk), 2 = up to their shift (last chunk). */
TSF_AVX2_INLINE void tsf_lanes_chunk(struct tsf_lanes* B, int c, int G, int edge)
{
	__m256 z1[TSF_LANES / 8], z2[TSF_LANES / 8];
	for (int g = 0; g < G; g++) { z1[g] = _mm256_loadu_ps(B->z1 + g * 8); z2[g] = _mm256_loadu_ps(B->z2 + g * 8); }
	for (int t = 0; t < TSF_LANES_FX; t += 8)
	{
		__m256 m[TSF_LANES / 8][8];
		for (int g = 0; g < G; g++)
		{
			tsf_lanes_load8x8(B->x[g * 8] + c * TSF_LANES_FX + t, sizeof(B->x[0]) / sizeof(float), m[g]);
		}
		#pragma GCC unroll 8
		for (int i = 0; i < 8; i++)
		{
			#pragma GCC unroll 4
			for (int g = 0; g < G; g++)
			{
				__m256 ax = _mm256_mul_ps(m[g][i], _mm256_loadu_ps(B->a0[c] + g * 8));
				__m256 y = _mm256_add_ps(ax, z1[g]);
				__m256 n1 = _mm256_fnmadd_ps(y, _mm256_loadu_ps(B->b1[c] + g * 8), _mm256_add_ps(_mm256_add_ps(ax, ax), z2[g])); /* a1 = 2 a0 */
				__m256 n2 = _mm256_fnmadd_ps(y, _mm256_loadu_ps(B->b2[c] + g * 8), ax);
				if (edge)
				{
					__m256 before = _mm256_castsi256_ps(_mm256_cmpgt_epi32(_mm256_loadu_si256((const __m256i*)(B->shift + g * 8)), _mm256_set1_epi32(t + i)));
					z1[g] = edge == 1 ? _mm256_blendv_ps(n1, z1[g], before) : _mm256_blendv_ps(z1[g], n1, before);
					z2[g] = edge == 1 ? _mm256_blendv_ps(n2, z2[g], before) : _mm256_blendv_ps(z2[g], n2, before);
				}
				else { z1[g] = n1; z2[g] = n2; }
				m[g][i] = _mm256_mul_ps(y, _mm256_loadu_ps(B->gain[c] + g * 8));
			}
		}
		for (int g = 0; g < G; g++)
		{
			tsf_lanes_transpose(m[g]);
			for (int l = 0; l < 8; l++) _mm256_storeu_ps(B->x[g * 8 + l] + c * TSF_LANES_FX + t, m[g][l]);
		}
	}
	for (int g = 0; g < G; g++) { _mm256_storeu_ps(B->z1 + g * 8, z1[g]); _mm256_storeu_ps(B->z2 + g * 8, z2[g]); }
}
TSF_AVX2_INLINE void tsf_lanes_filter(struct tsf_lanes* B, int G)
{
	int last = B->frames / TSF_LANES_FX, anyShift = 0;
	for (int l = 0; l < B->count; l++) anyShift |= B->shift[l];
	if (!anyShift) { for (int c = 0; c < last; c++) tsf_lanes_chunk(B, c, G, 0); return; }
	tsf_lanes_chunk(B, 0, G, 1);
	for (int c = 1; c < last; c++) tsf_lanes_chunk(B, c, G, 0);
	tsf_lanes_chunk(B, last, G, 2);
}

/* Adds the voices in src to a and b with a gain each for both; same: these are the same for all voices. */
TSF_AVX2_INLINE void tsf_lanes_mix(const float* const* src, int count, int frames, const float* gainA, const float* gainB, int same, float* TSF_RESTRICT a, float* TSF_RESTRICT b)
{
	for (int t = 0; t < frames; t += 8)
	{
		__m256 sa = _mm256_setzero_ps(), sb = sa;
		if (same)
		{
			for (int l = 0; l < count; l++) sa = _mm256_add_ps(sa, _mm256_loadu_ps(src[l] + t));
			sb = _mm256_mul_ps(sa, _mm256_set1_ps(gainB[0])); sa = _mm256_mul_ps(sa, _mm256_set1_ps(gainA[0]));
		}
		else for (int l = 0; l < count; l++)
		{
			__m256 y = _mm256_loadu_ps(src[l] + t);
			sa = _mm256_fmadd_ps(y, _mm256_set1_ps(gainA[l]), sa); sb = _mm256_fmadd_ps(y, _mm256_set1_ps(gainB[l]), sb);
		}
		_mm256_storeu_ps(a + t, _mm256_add_ps(_mm256_loadu_ps(a + t), sa));
		_mm256_storeu_ps(b + t, _mm256_add_ps(_mm256_loadu_ps(b + t), sb));
	}
}

/* Filters and mixes the collected voices. */
TSF_AVX2_FN static void tsf_lanes_flush(struct tsf_lanes* B, float* out)
{
	int count = B->count, frames = B->frames, lanes = (count + 7) & ~7, same = 1, sends = 0;
	if (!count) return;
	for (int l = count; l < lanes; l++) /* idle lanes: silent */
	{
		B->z1[l] = B->z2[l] = 0.0f; B->shift[l] = 0;
		for (int c = 0; c <= frames / TSF_LANES_FX; c++) B->cents[c][l] = B->a0[c][l] = B->b1[c][l] = B->b2[c][l] = B->gain[c][l] = 0.0f;
	}
	tsf_lanes_setup(B, lanes);
	if (lanes == 16) tsf_lanes_filter(B, 2); else tsf_lanes_filter(B, 1);
	const float* src[TSF_LANES];
	for (int l = 0; l < count; l++)
	{
		src[l] = B->x[l] + B->shift[l];
		struct tsf_voice_lowpass* lp = B->lowpass[l]; const int last = frames / TSF_LANES_FX;
		lp->z1 = B->z1[l]; lp->z2 = B->z2[l]; lp->a0 = B->a0[last][l]; lp->a1 = 2.0f * lp->a0; lp->b1 = B->b1[last][l]; lp->b2 = B->b2[last][l];
		same &= (B->panL[l] == B->panL[0] && B->panR[l] == B->panR[0] && B->sends[l] == B->sends[0]);
		sends |= B->sends[l];
	}
	tsf_lanes_mix(src, count, frames, B->panL, B->panR, same, out, out + TSF_MIX_STRIDE);
	if (sends)
	{
		float reverb[TSF_LANES], chorus[TSF_LANES];
		for (int l = 0; l < count; l++) { reverb[l] = tsf_send_reverb(B->sends[l]); chorus[l] = tsf_send_chorus(B->sends[l]); }
		tsf_lanes_mix(src, count, frames, reverb, chorus, same, out + 2 * TSF_MIX_STRIDE, out + 3 * TSF_MIX_STRIDE);
	}
	B->count = 0; B->fixed = 0;
}

/* Mixes a voice without a filter: its gain steps are all that is left, so it needs no lane. x: n samples, the first chunk holds `head` of them. */
TSF_AVX2_FN static void tsf_lanes_direct(const struct tsf_lanes* B, int lane, int first, const float* x, int head, int n, float panL, float panR, float* TSF_RESTRICT outL, float* TSF_RESTRICT outR)
{
	for (int i = 0, end = head; i < n; first++, end += TSF_LANES_FX)
	{
		const float g = B->gain[first][lane], gl = g * panL, gr = g * panR; const __m256 vl = _mm256_set1_ps(gl), vr = _mm256_set1_ps(gr);
		if (end > n) end = n;
		for (; i + 8 <= end; i += 8)
		{
			__m256 v = _mm256_loadu_ps(x + i);
			_mm256_storeu_ps(outL + i, _mm256_fmadd_ps(v, vl, _mm256_loadu_ps(outL + i))); _mm256_storeu_ps(outR + i, _mm256_fmadd_ps(v, vr, _mm256_loadu_ps(outR + i)));
		}
		for (; i < end; i++) { outL[i] += x[i] * gl; outR[i] += x[i] * gr; }
	}
}

/* The filter for v's pan and coefficients (grid = TSF_BANK_FIXED) or for its pan, Q and cutoff grid * TSF_BANK_CENTS; added if missing, -1 if full. */
static int tsf_bank_find(struct tsf_lanes* B, const struct tsf_voice* v, int grid)
{
	struct tsf_bank* bank = B->bank; const struct tsf_voice_lowpass* lp = &v->lowpass; struct tsf_bank_filter* F;
	const TSF_BOOL fixed = (grid == TSF_BANK_FIXED);
	unsigned h[4], key; int i;
	memcpy(&h[0], &v->panFactorLeft, 4); memcpy(&h[1], &v->panFactorRight, 4); h[2] = (unsigned)grid; memcpy(&h[3], &lp->QInv, 4);
	if (fixed) { memcpy(&h[2], &lp->b1, 4); memcpy(&h[3], &lp->b2, 4); }
	h[1] += v->ampenv.sends * 40503u;
	key = (((h[0] * 31u + h[1]) * 2654435761u ^ h[2]) * 2246822519u ^ h[3]) * 3266489917u;
	#define TSF_BANK_MATCH(I) (F = &bank->filters[I], F->key == key && F->grid == grid && F->panL == v->panFactorLeft && F->panR == v->panFactorRight && F->sends == v->ampenv.sends && \
		(fixed ? F->lowpass.a0 == lp->a0 && F->lowpass.b1 == lp->b1 && F->lowpass.b2 == lp->b2 : F->lowpass.QInv == lp->QInv))
	i = B->bankHint[key >> 26];
	if (i >= bank->count || !TSF_BANK_MATCH(i))
	{
		for (i = 0; i < bank->count; i++) if (TSF_BANK_MATCH(i)) break;
		if (i == bank->count)
		{
			if (i == TSF_BANK_FILTERS) return -1;
			bank->count++; F = &bank->filters[i];
			F->key = key; F->grid = grid; F->used = TSF_FALSE; F->panL = v->panFactorLeft; F->panR = v->panFactorRight; F->sends = v->ampenv.sends;
			F->lowpass = *lp; F->lowpass.z1 = F->lowpass.z2 = 0.0f;
			if (!fixed) tsf_voice_lowpass_setup(&F->lowpass, tsf_cents2Hertz((float)grid * TSF_BANK_CENTS) / B->rate);
		}
		B->bankHint[key >> 26] = (signed char)i;
	}
	#undef TSF_BANK_MATCH
	F = &bank->filters[i];
	if (!F->used) { F->used = TSF_TRUE; memset(B->bankInput[i], 0, (size_t)B->frames * sizeof(float)); }
	return i;
}

TSF_AVX2_INLINE void tsf_bank_mix(float* TSF_RESTRICT out, const float* TSF_RESTRICT x, int n, float gain)
{
	const __m256 g = _mm256_set1_ps(gain); int i = 0;
	for (; i + 8 <= n; i += 8) _mm256_storeu_ps(out + i, _mm256_fmadd_ps(_mm256_loadu_ps(x + i), g, _mm256_loadu_ps(out + i)));
	for (; i < n; i++) out[i] += x[i] * gain;
}

static void tsf_bank_take_state(struct tsf_voice_lowpass* to, const struct tsf_voice_lowpass* from, float gain) { to->z1 += from->z1 * gain; to->z2 += from->z2 * gain; }

/* Adds n samples x of a filtered voice from sample `start` of the block on. Its gains (and cutoffs, if moving) are in B from chunk c on, the first
   chunk holds `head` samples. Returns 0 without doing anything if there may not be enough free filters. */
TSF_AVX2_FN static int tsf_bank_add(struct tsf_lanes* B, struct tsf_voice* v, int lane, int c, const float* x, int start, int head, int n, TSF_BOOL moving)
{
	struct tsf_bank_filter* F = B->bank->filters; int i, end;
	if (!moving)
	{
		const int at = tsf_bank_find(B, v, TSF_BANK_FIXED);
		if (at < 0) return 0;
		tsf_bank_take_state(&F[at].lowpass, &v->lowpass, B->gain[c][lane]);
		for (i = 0, end = head; i < n; i = end, end += TSF_LANES_FX, c++)
		{
			if (end > n) end = n;
			tsf_bank_mix(B->bankInput[at] + start + i, x + i, end - i, B->gain[c][lane]);
		}
	}
	else
	{
		int grid = TSF_BANK_FIXED, lo = 0, hi = 0;
		if (B->bank->count > TSF_BANK_FILTERS - 2) return 0;
		for (i = 0, end = head; i < n; i = end, end += TSF_LANES_FX, c++)
		{
			const float pos = B->cents[c][lane] * (1.0f / TSF_BANK_CENTS), below = floorf(pos), toHi = pos - below, gain = B->gain[c][lane];
			if (end > n) end = n;
			if ((int)below != grid)
			{
				const int newLo = tsf_bank_find(B, v, (int)below), newHi = tsf_bank_find(B, v, (int)below + 1);
				grid = (int)below;
				if (newLo >= 0 && newHi >= 0) { lo = newLo; hi = newHi; } /* else full in the middle of a fast sweep: stay on the last two */
			}
			if (!i) { tsf_bank_take_state(&F[lo].lowpass, &v->lowpass, gain * (1.0f - toHi)); tsf_bank_take_state(&F[hi].lowpass, &v->lowpass, gain * toHi); }
			tsf_bank_mix(B->bankInput[lo] + start + i, x + i, end - i, gain * (1.0f - toHi));
			if (toHi > 0.0f) tsf_bank_mix(B->bankInput[hi] + start + i, x + i, end - i, gain * toHi);
		}
	}
	v->lowpass.z1 = v->lowpass.z2 = 0.0f;
	return 1;
}

static struct tsf_bus* tsf_bus_find(struct tsf_lanes* B, int filter, tsf_u64 inc)
{
	int i = B->busHint[filter]; struct tsf_bus* bus;
	if (i < B->numBuses && B->buses[i].filter == filter && B->buses[i].inc == inc) return &B->buses[i];
	for (i = 0; i < B->numBuses; i++) if (B->buses[i].filter == filter && B->buses[i].inc == inc) break;
	if (i == TSF_BUSES) return TSF_NULL;
	bus = &B->buses[i]; B->busHint[filter] = (signed char)i;
	if (i == B->numBuses)
	{
		B->numBuses++; bus->filter = filter; bus->inc = inc;
		bus->groups = (int)((TSF_BUS_PHASE(B, inc) + (tsf_u64)(B->frames - 1) * inc) >> 32) / 16 + 1; /* and one for what the taps reach beyond it */
		memset(bus->sum, 0, (size_t)(bus->groups + 1) * sizeof(bus->sum[0]));
	}
	return bus;
}

/* Adds `groups` groups of 16 samples to one or two buses. Each group has a gain or, if ramp is set, a gain that goes on to the one of the next group. */
TSF_AVX2_INLINE void tsf_bus_mix(float (*TSF_RESTRICT lo)[16], float (*TSF_RESTRICT hi)[16], const short* TSF_RESTRICT in, __m256i taps01, __m256i taps23, int groups,
                                 const float* TSF_RESTRICT gainLo, const float* TSF_RESTRICT gainHi, TSF_BOOL ramp, TSF_BOOL two)
{
	const __m256 rampEven = _mm256_setr_ps(0, 2 / 16.0f, 4 / 16.0f, 6 / 16.0f, 8 / 16.0f, 10 / 16.0f, 12 / 16.0f, 14 / 16.0f), rampOdd = _mm256_add_ps(rampEven, _mm256_set1_ps(1 / 16.0f));
	for (int g = 0; g < groups; g++, in += 16)
	{
		const __m256 even = _mm256_cvtepi32_ps(_mm256_add_epi32(_mm256_madd_epi16(_mm256_loadu_si256((const __m256i*)(in - 1)), taps01), _mm256_madd_epi16(_mm256_loadu_si256((const __m256i*)(in + 1)), taps23)));
		const __m256 odd = _mm256_cvtepi32_ps(_mm256_add_epi32(_mm256_madd_epi16(_mm256_loadu_si256((const __m256i*)in), taps01), _mm256_madd_epi16(_mm256_loadu_si256((const __m256i*)(in + 2)), taps23)));
		#pragma GCC unroll 2
		for (int b = 0; b <= two; b++)
		{
			float* sum = (b ? hi : lo)[g]; const float* gain = (b ? gainHi : gainLo) + g;
			__m256 gainEven = _mm256_broadcast_ss(gain), gainOdd = gainEven;
			if (ramp)
			{
				const __m256 change = _mm256_sub_ps(_mm256_broadcast_ss(gain + 1), gainEven);
				gainOdd = _mm256_fmadd_ps(change, rampOdd, gainEven); gainEven = _mm256_fmadd_ps(change, rampEven, gainEven);
			}
			_mm256_storeu_ps(sum, _mm256_fmadd_ps(even, gainEven, _mm256_loadu_ps(sum)));
			_mm256_storeu_ps(sum + 8, _mm256_fmadd_ps(odd, gainOdd, _mm256_loadu_ps(sum + 8)));
		}
	}
}

/* Gains of the groups from those of the effect chunks. at: position in the chunks of the middle of the first group or, for a ramp, of its start; step: to the next; both 16.16. Writes up to 7 more. */
TSF_AVX2_INLINE void tsf_bus_gains(float* out, const float* chunks, int groups, int at, int step, TSF_BOOL ramp)
{
	__m256i pos = _mm256_add_epi32(_mm256_set1_epi32(ramp ? at - 32768 : at), _mm256_mullo_epi32(_mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7), _mm256_set1_epi32(step))); /* ramp: a chunk's gain is what it has in its middle */
	for (int g = 0; g < groups + ramp; g += 8, pos = _mm256_add_epi32(pos, _mm256_set1_epi32(step * 8)))
	{
		const __m256i p = _mm256_max_epi32(_mm256_set1_epi32(-65536), _mm256_min_epi32(pos, _mm256_set1_epi32((TSF_BUS_GAINS - 2) * 65536))), i = _mm256_srai_epi32(p, 16);
		__m256 gain = _mm256_i32gather_ps(chunks, i, 4);
		if (ramp) gain = _mm256_fmadd_ps(_mm256_sub_ps(_mm256_i32gather_ps(chunks + 1, i, 4), gain), _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(p, _mm256_set1_epi32(65535))), _mm256_set1_ps(1.0f / 65536.0f)), gain);
		_mm256_storeu_ps(out + g, gain);
	}
}

/* n samples of a voice from position `from` on, the way it plays them: silence before `first`, then around the loop if there is one (loopEnd >= 0). */
TSF_AVX2_FN static const short* tsf_bus_unroll(short* out, const short* input, long long from, int n, long long first, long long loopStart, long long loopEnd)
{
	for (int i = 0, run; i < n; i += run, from += run)
	{
		run = n - i;
		if (from < first) { if (run > first - from) run = (int)(first - from); memset(out + i, 0, (size_t)run * sizeof(short)); continue; }
		if (loopEnd >= 0) { while (from > loopEnd) from -= loopEnd - loopStart + 1; if (run > loopEnd - from + 1) run = (int)(loopEnd - from + 1); }
		memcpy(out + i, input + from, (size_t)run * sizeof(short));
	}
	return out;
}

/* The gains and cutoffs of a voice whose envelopes stay in their segments, for its first chunk (gain0, cents0) and all that follow (starting with gain1, cents1), in one go.
   Exponential: the gain is multiplied by step from chunk to chunk, otherwise step is added. Cutoffs stop at the last of the `used` chunks. */
TSF_AVX2_FN static void tsf_bus_rows(float* gain, float* cents, int used, float gain0, float gain1, float step, TSF_BOOL exponential, float cents0, float cents1, float centsStep)
{
	const __m256 one = _mm256_set1_ps(1.0f), index = _mm256_setr_ps(-1, 0, 1, 2, 3, 4, 5, 6), last = _mm256_set1_ps((float)(used - 2));
	__m256 k = index; int i;
	if (used == 1) { cents1 = cents0; centsStep = 0.0f; }
	if (exponential)
	{
		const float step2 = step * step, step4 = step2 * step2;
		const __m256 powers = _mm256_mul_ps(_mm256_mul_ps(_mm256_blend_ps(one, _mm256_set1_ps(step), 0xAA), _mm256_blend_ps(one, _mm256_set1_ps(step2), 0xCC)), _mm256_blend_ps(one, _mm256_set1_ps(step4), 0xF0));
		const __m256 second = _mm256_mul_ps(powers, _mm256_set1_ps(gain1 * step4 * step2 * step));
		_mm256_storeu_ps(gain, _mm256_blend_ps(_mm256_mul_ps(_mm256_permutevar8x32_ps(powers, _mm256_setr_epi32(0, 0, 1, 2, 3, 4, 5, 6)), _mm256_set1_ps(gain1)), _mm256_set1_ps(gain0), 1));
		_mm256_storeu_ps(gain + 8, second); _mm256_storeu_ps(gain + 16, _mm256_mul_ps(second, _mm256_set1_ps(step4 * step4)));
	}
	for (i = 0; i < TSF_BUS_GAINS; i += 8, k = _mm256_add_ps(k, _mm256_set1_ps(8.0f)))
	{
		__m256 c = _mm256_fmadd_ps(_mm256_min_ps(k, last), _mm256_set1_ps(centsStep), _mm256_set1_ps(cents1)), g = _mm256_fmadd_ps(k, _mm256_set1_ps(step), _mm256_set1_ps(gain1));
		if (!i) { c = _mm256_blend_ps(c, _mm256_set1_ps(cents0), 1); g = _mm256_blend_ps(g, _mm256_set1_ps(gain0), 1); }
		_mm256_storeu_ps(cents + i, c); if (!exponential) _mm256_storeu_ps(gain + i, g);
	}
}

/* The 4 weights that shift a voice by a fraction of a sample (.32), as pairs for _mm256_madd_epi16 (1.0 = 16384). */
TSF_AVX2_INLINE void tsf_bus_taps(tsf_u32 fraction, __m256i* taps01, __m256i* taps23)
{
	const float d = (float)(fraction >> 8) * (1.0f / 16777216.0f), e = 1.0f - d, q = d * e;
	const __m128i w = _mm_cvtps_epi32(_mm_mul_ps(_mm_setr_ps(q * (1.0f + e) * (-1.0f / 6.0f), e * (1.0f + 0.5f * q), d * (1.0f + 0.5f * q), q * (1.0f + d) * (-1.0f / 6.0f)), _mm_set1_ps(16384.0f)));
	const __m256i w16 = _mm256_broadcastsi128_si256(_mm_packs_epi32(w, w));
	*taps01 = _mm256_shuffle_epi32(w16, 0x00); *taps23 = _mm256_shuffle_epi32(w16, 0x55);
}

/* Like tsf_bank_add, but takes the voice from its samples, `phase` being its position at sample `start` of the block, and adds it to buses. gain and cents:
   those of its chunks, TSF_BUS_GAINS long, of which it uses `used`. */
TSF_AVX2_FN static int tsf_bus_add(struct tsf_lanes* B, struct tsf_voice* v, float* gain, const float* cents, int used, const short* input, tsf_u64 phase, tsf_u64 inc, TSF_BOOL looping, int start, int head, TSF_BOOL moving)
{
	const tsf_u64 busStart = TSF_BUS_PHASE(B, inc) + (tsf_u64)start * inc;
	const long long from = (long long)(phase - busStart), first = (start ? (long long)(phase >> 32) : 0); /* from: the voice's position at sample 0 of the bus, 32.32 */
	const int skip = (int)(busStart >> 32) > 2 ? ((int)(busStart >> 32) - 2) / 16 : 0; /* groups before the voice starts; the taps reach two samples back */
	const int groups = (int)((TSF_BUS_PHASE(B, inc) + (tsf_u64)(B->frames - 1) * inc) >> 32) / 16 + 2 - skip; /* as in tsf_bus_find */
	const long long at = (from >> 32) + skip * 16; const int need = groups * 16 + 3;
	const TSF_BOOL ramp = (inc < ((tsf_u64)1 << 31)); /* below a pitch ratio of 1/2 a group lasts longer than an effect chunk */
	struct tsf_bank_filter* F = B->bank->filters; int i;
	float groupLo[TSF_BUS_GROUPS + 12], groupHi[TSF_BUS_GROUPS + 12]; short copy[TSF_BUS_GROUPS * 16 + 64];
	if (inc > ((tsf_u64)TSF_BUS_RATIO << 32) || (!looping && at + need >= (long long)v->region->end)) return 0;
	if (moving ? B->bank->count > TSF_BANK_FILTERS - 2 || B->numBuses > TSF_BUSES - 2 : B->numBuses == TSF_BUSES) return 0;

	__m256i taps01, taps23; tsf_bus_taps((tsf_u32)from, &taps01, &taps23);
	const short* in = input + at;
	if (at - 1 < first || (looping && at + need - 1 > (long long)v->loopEnd))
		in = tsf_bus_unroll(copy, input, at - 1, need + 1, first, v->loopStart, looping ? (long long)v->loopEnd : -1) + 1;

	/* time runs with the source samples here: where in the gain tables (one entry per effect chunk) the first group's middle is */
	const float perSample = 4294967296.0f / (float)inc * (65536.0f / TSF_LANES_FX);
	const int gainAt = (int)(((float)(skip * 16 + (ramp ? 0 : 8)) - (float)(busStart >> 8) * (1.0f / 16777216.0f)) * perSample) + (TSF_LANES_FX - head) * (65536 / TSF_LANES_FX);
	const int gainStep = (int)(perSample * 16.0f);
	const float gain0 = gain[0], scale = TSF_SAMPLE_SCALE / 16384.0f;
	if (!moving)
	{
		const int filter = tsf_bank_find(B, v, TSF_BANK_FIXED);
		if (filter < 0) return 0;
		tsf_bank_take_state(&F[filter].lowpass, &v->lowpass, gain0);
		for (i = 0; i < TSF_BUS_GAINS; i += 8) _mm256_storeu_ps(gain + i, _mm256_mul_ps(_mm256_loadu_ps(gain + i), _mm256_set1_ps(scale)));
		gain[-1] = gain[0];
		float (*sum)[16] = tsf_bus_find(B, filter, inc)->sum + skip;
		tsf_bus_gains(groupLo, gain, groups, gainAt, gainStep, ramp);
		if (ramp) tsf_bus_mix(sum, TSF_NULL, in, taps01, taps23, groups, groupLo, TSF_NULL, 1, 0);
		else tsf_bus_mix(sum, TSF_NULL, in, taps01, taps23, groups, groupLo, TSF_NULL, 0, 0);
	}
	else
	{
		struct tsf_bus *busLo = TSF_NULL, *busHi = TSF_NULL; int from0, next, grids[TSF_BUS_GAINS]; float loAll[TSF_BUS_GAINS], hiAll[TSF_BUS_GAINS], *lo = loAll, *hi = hiAll, part[2][8 + TSF_BUS_GAINS];
		for (i = 0; i < TSF_BUS_GAINS; i += 8)
		{
			const __m256 pos = _mm256_mul_ps(_mm256_loadu_ps(cents + i), _mm256_set1_ps(1.0f / TSF_BANK_CENTS)), below = _mm256_floor_ps(pos), g = _mm256_mul_ps(_mm256_loadu_ps(gain + i), _mm256_set1_ps(scale));
			const __m256 toHi = _mm256_mul_ps(g, _mm256_sub_ps(pos, below));
			_mm256_storeu_si256((__m256i*)(grids + i), _mm256_cvtps_epi32(below)); _mm256_storeu_ps(hiAll + i, toHi); _mm256_storeu_ps(loAll + i, _mm256_sub_ps(g, toHi));
		}
		/* a cutoff that crosses a line of the grid is added in parts, each silent outside of its chunks */
		for (from0 = 0; from0 < used; from0 = next)
		{
			const int filterLo = tsf_bank_find(B, v, grids[from0]), filterHi = tsf_bank_find(B, v, grids[from0] + 1);
			struct tsf_bus *newLo = (filterLo < 0 ? TSF_NULL : tsf_bus_find(B, filterLo, inc)), *newHi = (filterHi < 0 ? TSF_NULL : tsf_bus_find(B, filterHi, inc));
			int begin = 0, end = groups;
			for (next = from0 + 1; next < used && grids[next] == grids[from0]; next++) {}
			if (newLo && newHi) { busLo = newLo; busHi = newHi; } /* else full in the middle of a fast sweep: stay on the last two */
			if (!from0)
			{
				const float toHi = cents[0] * (1.0f / TSF_BANK_CENTS) - (float)grids[0];
				tsf_bank_take_state(&F[filterLo].lowpass, &v->lowpass, gain0 * (1.0f - toHi)); tsf_bank_take_state(&F[filterHi].lowpass, &v->lowpass, gain0 * toHi);
			}
			{
				const int last = (next == used ? TSF_BUS_GAINS : next);
				memset(part, 0, sizeof(part)); lo = part[0] + 8; hi = part[1] + 8;
				for (i = from0; i < last; i++) { lo[i] = loAll[i]; hi[i] = hiAll[i]; }
				if (!from0) { lo[-1] = lo[0]; hi[-1] = hi[0]; }
				if (from0) { begin = ((from0 - 1) * 65536 - gainAt) / gainStep; begin = (begin < 0 ? 0 : begin > groups ? groups : begin); }
				if (next < used) { end = ((next + 1) * 65536 - gainAt) / gainStep + 1; end = (end < begin ? begin : end > groups ? groups : end); }
			}
			tsf_bus_gains(groupLo, lo, end - begin, gainAt + begin * gainStep, gainStep, ramp); tsf_bus_gains(groupHi, hi, end - begin, gainAt + begin * gainStep, gainStep, ramp);
			if (ramp) tsf_bus_mix(busLo->sum + skip + begin, busHi->sum + skip + begin, in + begin * 16, taps01, taps23, end - begin, groupLo, groupHi, 1, 1);
			else tsf_bus_mix(busLo->sum + skip + begin, busHi->sum + skip + begin, in + begin * 16, taps01, taps23, end - begin, groupLo, groupHi, 0, 1);
		}
	}
	v->lowpass.z1 = v->lowpass.z2 = 0.0f;
	return 1;
}

/* exp(x) for |x| <= 0.7: within 3e-6 up to 0.35, 2e-4 at the end. */
TSF_AVX2_INLINE __m256 tsf_exp_small8(__m256 x)
{
	const __m256 one = _mm256_set1_ps(1.0f); __m256 y = _mm256_fmadd_ps(x, _mm256_set1_ps(1.0f / 120), _mm256_set1_ps(1.0f / 24));
	y = _mm256_fmadd_ps(x, y, _mm256_set1_ps(1.0f / 6)); y = _mm256_fmadd_ps(x, y, _mm256_set1_ps(0.5f));
	return _mm256_fmadd_ps(x, _mm256_fmadd_ps(x, y, one), one);
}

/* Row i of the result: the i-th of 8 values starting `offset` bytes into each voice. */
TSF_AVX2_INLINE void tsf_voices_load8x8(struct tsf_voice* const* v, size_t offset, __m256* r)
{
	__m256 q[8], s[8];
	#pragma GCC unroll 4
	for (int k = 0; k < 4; k++)
	{
		const float *a = (const float*)((const char*)v[k] + offset), *b = (const float*)((const char*)v[k + 4] + offset);
		q[k]     = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(a)), _mm_loadu_ps(b), 1);
		q[k + 4] = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(a + 4)), _mm_loadu_ps(b + 4), 1);
	}
	#pragma GCC unroll 2
	for (int k = 0; k < 8; k += 4)
	{
		s[k] = _mm256_unpacklo_ps(q[k], q[k + 1]); s[k + 1] = _mm256_unpackhi_ps(q[k], q[k + 1]); s[k + 2] = _mm256_unpacklo_ps(q[k + 2], q[k + 3]); s[k + 3] = _mm256_unpackhi_ps(q[k + 2], q[k + 3]);
		r[k]     = _mm256_shuffle_ps(s[k], s[k + 2], 0x44); r[k + 1] = _mm256_shuffle_ps(s[k], s[k + 2], 0xEE);
		r[k + 2] = _mm256_shuffle_ps(s[k + 1], s[k + 3], 0x44); r[k + 3] = _mm256_shuffle_ps(s[k + 1], s[k + 3], 0xEE);
	}
}
#define TSF_STEADY 8 /* voices per call */
typedef char tsf_voice_layout_check[offsetof(struct tsf_voice, loopStart) == 32 && offsetof(struct tsf_voice, ampenv.level) == 60 && offsetof(struct tsf_voice, modenv.samplesUntilNextSegment) == 92 && offsetof(struct tsf_voice, lowpass.active) == 124 ? 1 : -1];

/* The usual voices, 8 at a time and all of their block in one go: whole block, fixed pitch, both envelopes inside a segment, and a cutoff that stays about between two lines of the grid.
   The gain and the cutoff are taken from the envelopes at every group of a bus instead of from the steps of the effect chunks. `want`: bit per voice to do (the others only have to be readable).
   Returns the bits of those done; the rest are other voices, left untouched. */
TSF_AVX2_FN static int tsf_bus_add_steady(tsf* f, struct tsf_lanes* B, struct tsf_voice* const* v, int want, int frames)
{
	#define TSF_SET1(X) _mm256_set1_ps(X)
	#define TSF_INT(X) _mm256_castps_si256(X)
	#define TSF_BOTH(X, Y) _mm256_and_ps(X, Y)
	#define TSF_LT(X, Y) _mm256_cmp_ps(X, Y, _CMP_LT_OQ)
	#define TSF_GTI(X, Y) _mm256_castsi256_ps(_mm256_cmpgt_epi32(X, Y))
	#define TSF_EACH(I) for (int I = 0; I < TSF_STEADY; I++)
	const __m256 one = TSF_SET1(1.0f), zero = _mm256_setzero_ps(), absMask = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF)), n = TSF_SET1((float)frames);
	const __m256i nInt = _mm256_set1_epi32(frames);

	/* positions, and what depends on the pitch only: mostly the same for all voices of a key */
	tsf_u64 inc[TSF_STEADY], phase[TSF_STEADY], lastInc = 0; int at[TSF_STEADY], groups[TSF_STEADY]; tsf_u32 fraction[TSF_STEADY] __attribute__((aligned(32)));
	float ratio[TSF_STEADY] __attribute__((aligned(32))), step[TSF_STEADY] __attribute__((aligned(32))), start[TSF_STEADY] __attribute__((aligned(32)));
	{
		tsf_u64 busPhase = 0; int busGroups = 0; float r = 1.0f, s = 0.0f, t0 = 0.0f;
		TSF_EACH(i)
		{
			const double pitch = v[i]->pitchRatio, from = v[i]->sourceSamplePosition;
			if (!(pitch >= 1.0 / 256 && pitch <= TSF_BUS_RATIO && from >= 0.0)) { want &= ~(1 << i); inc[i] = phase[i] = 0; at[i] = groups[i] = 0; fraction[i] = 0; ratio[i] = 1.0f; step[i] = start[i] = 0.0f; continue; }
			inc[i] = (tsf_u64)(pitch * 4294967296.0); phase[i] = (tsf_u64)(from * 4294967296.0);
			if (inc[i] != lastInc)
			{
				lastInc = inc[i]; busPhase = TSF_BUS_PHASE(B, lastInc); busGroups = (int)((busPhase + (tsf_u64)(frames - 1) * lastInc) >> 32) / 16 + 2; /* as in tsf_bus_find */
				/* the middle of the first group (its start, for a ramp) in samples of the block, and from there to the next. Half a chunk early: that is how far the steps of the other paths lag behind. */
				r = (float)pitch; s = 16.0f / r; t0 = ((lastInc < ((tsf_u64)1 << 31) ? 0.0f : 8.0f) - (float)(busPhase >> 8) * (1.0f / 16777216.0f)) / r - 0.5f * TSF_LANES_FX;
			}
			const long long shifted = (long long)(phase[i] - busPhase); /* the voice's position at sample 0 of the bus */
			at[i] = (int)(shifted >> 32); fraction[i] = (tsf_u32)shifted >> 8; groups[i] = busGroups; ratio[i] = r; step[i] = s; start[i] = t0;
		}
	}
	const __m256 steps = _mm256_load_ps(step), starts = _mm256_load_ps(start);

	__m256 A[8], E[8]; tsf_voices_load8x8(v, 32, A); tsf_voices_load8x8(v, 64, E);
	const __m256i loopStart = TSF_INT(A[0]), loopEnd = TSF_INT(A[1]), flags = TSF_INT(A[6]), segment = _mm256_and_si256(flags, _mm256_set1_epi32(255));
	const __m256 noteGain = A[2], cutoffBefore = A[5], level = A[7];
	__m256 q[4];
	#pragma GCC unroll 4
	for (int k = 0; k < 4; k++) q[k] = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps(&v[k]->region->steady.cutoff)), _mm_loadu_ps(&v[k + 4]->region->steady.cutoff), 1);
	{
		const __m256 a = _mm256_unpacklo_ps(q[0], q[1]), b = _mm256_unpackhi_ps(q[0], q[1]), c = _mm256_unpacklo_ps(q[2], q[3]), d = _mm256_unpackhi_ps(q[2], q[3]);
		q[0] = _mm256_shuffle_ps(a, c, 0x44); q[1] = _mm256_shuffle_ps(a, c, 0xEE); q[2] = _mm256_shuffle_ps(b, d, 0x44); q[3] = _mm256_shuffle_ps(b, d, 0xEE);
	}
	const __m256 toCents = q[1], modulated = _mm256_cmp_ps(toCents, zero, _CMP_NEQ_OQ); const __m256i end = TSF_INT(q[2]), plain = TSF_INT(q[3]);
	int more[TSF_STEADY]; TSF_EACH(i) memcpy(&more[i], &v[i]->lowpass.active, 4); /* active, isControlled, controlCents */
	const __m256i filter = _mm256_setr_epi32(more[0], more[1], more[2], more[3], more[4], more[5], more[6], more[7]);

	/* loops too short to be read in one piece are left to others */
	const __m256 looping = TSF_BOTH(TSF_GTI(loopEnd, loopStart), TSF_GTI(end, loopEnd)), longLoop = TSF_GTI(_mm256_sub_epi32(loopEnd, loopStart), _mm256_set1_epi32(31));
	__m256 bad = _mm256_andnot_ps(longLoop, looping);
	bad = _mm256_or_ps(bad, _mm256_castsi256_ps(_mm256_cmpeq_epi32(plain, _mm256_setzero_si256())));
	bad = _mm256_or_ps(bad, TSF_GTI(_mm256_and_si256(filter, _mm256_set1_epi32(0xFF00)), _mm256_setzero_si256()));
	bad = _mm256_or_ps(bad, _mm256_andnot_ps(TSF_GTI(TSF_INT(E[2]), nInt), _mm256_castsi256_ps(_mm256_set1_epi32(-1))));
	bad = _mm256_or_ps(bad, _mm256_andnot_ps(TSF_GTI(TSF_INT(E[7]), nInt), modulated));

	/* envelopes: value at sample t of the block is level * exp(rate * t) or level + rate * t */
	const __m256 exponential = _mm256_castsi256_ps(_mm256_slli_epi32(flags, 23)), a = _mm256_sub_ps(E[1], one), size = TSF_BOTH(a, absMask);
	bad = _mm256_or_ps(bad, TSF_BOTH(_mm256_castsi256_ps(_mm256_srai_epi32(TSF_INT(exponential), 31)), _mm256_or_ps(TSF_LT(TSF_SET1(0.06f), size), TSF_LT(_mm256_mul_ps(_mm256_load_ps(ratio), TSF_SET1(0.35f * TSF_LANES_FX / 16.0f)), size)))); /* too fast for the approximations below */
	__m256 y = _mm256_fmadd_ps(a, TSF_SET1(0.2f), TSF_SET1(-0.25f)); y = _mm256_fmadd_ps(a, y, TSF_SET1(1.0f / 3)); y = _mm256_fmadd_ps(a, y, TSF_SET1(-0.5f)); y = _mm256_fmadd_ps(a, y, one);
	const __m256 rate = _mm256_mul_ps(_mm256_mul_ps(a, y), TSF_SET1(1.0f / TSF_LANES_FX)); /* log(slopeBlock) */
	__m256 power = E[1], decay = one;
	for (int k = frames / TSF_LANES_FX; k; k >>= 1, power = _mm256_mul_ps(power, power)) if (k & 1) decay = _mm256_mul_ps(decay, power);
	const __m256 levelEnd = _mm256_blendv_ps(_mm256_fmadd_ps(E[0], n, level), _mm256_mul_ps(level, decay), exponential);
	bad = _mm256_or_ps(bad, TSF_BOTH(_mm256_castsi256_ps(_mm256_cmpeq_epi32(segment, _mm256_set1_epi32(TSF_SEGMENT_RELEASE))), TSF_LT(_mm256_mul_ps(levelEnd, noteGain), TSF_SET1(tsf_releaseKill)))); /* ends in this block */

	/* cutoff, as a position between two lines of the grid; crossing one by a quarter step is no less accurate than the middle between two */
	const __m256 modSlope = TSF_BOTH(E[5], modulated), cents = _mm256_add_ps(_mm256_add_ps(q[0], _mm256_cvtepi32_ps(_mm256_srai_epi32(filter, 16))), _mm256_mul_ps(TSF_BOTH(E[4], modulated), toCents)), centsRate = _mm256_mul_ps(modSlope, toCents);
	const __m256 moving = TSF_BOTH(modulated, _mm256_or_ps(_mm256_cmp_ps(centsRate, zero, _CMP_NEQ_OQ), _mm256_cmp_ps(cents, cutoffBefore, _CMP_NEQ_OQ)));
	const __m256 pos = _mm256_mul_ps(cents, TSF_SET1(1.0f / TSF_BANK_CENTS)), posRate = _mm256_mul_ps(centsRate, TSF_SET1(1.0f / TSF_BANK_CENTS));
	const __m256 line = _mm256_floor_ps(_mm256_fmadd_ps(posRate, TSF_SET1(0.5f * (float)frames), pos)), w0 = _mm256_sub_ps(pos, line), w1 = _mm256_fmadd_ps(posRate, n, w0);
	const __m256 outside = _mm256_or_ps(TSF_LT(_mm256_min_ps(w0, w1), TSF_SET1(-0.25f)), TSF_LT(TSF_SET1(1.25f), _mm256_max_ps(w0, w1)));
	const __m256 inactive = _mm256_castsi256_ps(_mm256_cmpeq_epi32(_mm256_and_si256(filter, _mm256_set1_epi32(0xFF)), _mm256_setzero_si256()));
	bad = _mm256_or_ps(bad, _mm256_blendv_ps(inactive, _mm256_or_ps(outside, TSF_LT(TSF_SET1(13500.0f), _mm256_max_ps(cents, _mm256_fmadd_ps(centsRate, n, cents)))), moving));
	want &= ~_mm256_movemask_ps(bad);
	if (!want) return 0;

	/* gain of the first group and from one to the next, and the same for the weight of the upper filter */
	const __m256 scaled = _mm256_mul_ps(noteGain, TSF_SET1(TSF_SAMPLE_SCALE / 16384.0f)), linear = _mm256_mul_ps(scaled, E[0]);
	float gainAt[TSF_STEADY] __attribute__((aligned(32))), gainStep[TSF_STEADY] __attribute__((aligned(32))), highAt[TSF_STEADY] __attribute__((aligned(32))), highStep[TSF_STEADY] __attribute__((aligned(32)));
	float ends[TSF_STEADY] __attribute__((aligned(32))), modEnds[TSF_STEADY] __attribute__((aligned(32))), cutoffs[TSF_STEADY] __attribute__((aligned(32)));
	int lines[TSF_STEADY] __attribute__((aligned(32))), tap01[TSF_STEADY] __attribute__((aligned(32))), tap23[TSF_STEADY] __attribute__((aligned(32)));
	_mm256_store_ps(gainAt, _mm256_mul_ps(scaled, _mm256_blendv_ps(_mm256_fmadd_ps(E[0], starts, level), _mm256_mul_ps(level, tsf_exp_small8(_mm256_mul_ps(rate, starts))), exponential)));
	_mm256_store_ps(gainStep, _mm256_blendv_ps(_mm256_mul_ps(linear, steps), tsf_exp_small8(_mm256_mul_ps(rate, steps)), exponential));
	_mm256_store_ps(highAt, _mm256_fmadd_ps(posRate, starts, w0)); _mm256_store_ps(highStep, _mm256_mul_ps(posRate, steps));
	_mm256_store_ps(ends, levelEnd); _mm256_store_ps(modEnds, _mm256_fmadd_ps(modSlope, n, E[4])); _mm256_store_ps(cutoffs, _mm256_fmadd_ps(centsRate, TSF_SET1((float)(frames - TSF_LANES_FX)), cents));
	_mm256_store_si256((__m256i*)lines, _mm256_cvtps_epi32(line));
	{
		/* the 4 weights that shift a voice by a fraction of a sample, see tsf_bus_taps */
		const __m256 d = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_load_si256((const __m256i*)fraction)), TSF_SET1(1.0f / 16777216.0f)), e = _mm256_sub_ps(one, d), de = _mm256_mul_ps(d, e);
		const __m256 inner = _mm256_mul_ps(_mm256_fmadd_ps(de, TSF_SET1(0.5f), one), TSF_SET1(16384.0f)), outer = _mm256_mul_ps(de, TSF_SET1(-16384.0f / 6.0f));
		#define TSF_PAIR(X, Y) _mm256_blend_epi16(_mm256_cvtps_epi32(X), _mm256_slli_epi32(_mm256_cvtps_epi32(Y), 16), 0xAA)
		_mm256_store_si256((__m256i*)tap01, TSF_PAIR(_mm256_mul_ps(outer, _mm256_add_ps(one, e)), _mm256_mul_ps(e, inner)));
		_mm256_store_si256((__m256i*)tap23, TSF_PAIR(_mm256_mul_ps(d, inner), _mm256_mul_ps(outer, _mm256_add_ps(one, d))));
		#undef TSF_PAIR
	}
	const int expBits = _mm256_movemask_ps(exponential), moveBits = _mm256_movemask_ps(moving), loopBits = _mm256_movemask_ps(looping), modBits = _mm256_movemask_ps(modulated);

	int done = 0;
	const __m256 index = _mm256_setr_ps(0, 1, 2, 3, 4, 5, 6, 7);
	for (int left = want; left; left &= left - 1)
	{
		const int i = __builtin_ctz((unsigned)left), need = groups[i] * 16 + 3; const TSF_BOOL loop = (loopBits >> i) & 1, two = (moveBits >> i) & 1, ramp = (inc[i] < ((tsf_u64)1 << 31)); struct tsf_voice* u = v[i];
		if (loop ? phase[i] >= ((tsf_u64)u->loopEnd + 1) << 32 : at[i] + need >= u->region->steady.end) continue;
		short copy[TSF_BUS_GROUPS * 16 + 64]; const short* in = f->fontSamples + at[i];
		if (at[i] < 1 || (loop && at[i] + need - 1 > (int)u->loopEnd)) in = tsf_bus_unroll(copy, f->fontSamples, (long long)at[i] - 1, need + 1, 0, u->loopStart, loop ? (long long)u->loopEnd : -1) + 1;

		int filterLo, filterHi = 0; float (*lo)[16], (*hi)[16] = TSF_NULL;
		struct tsf_steady_buses* known = &B->steadyBuses[lines[i] & 15];
		if (!two)
		{
			if (B->numBuses == TSF_BUSES) continue;
			if (u->lowpass.a0 < 0.0f) tsf_voice_lowpass_cutoff(&u->lowpass, u->lpFres, f->outSampleRate);
			if ((filterLo = tsf_bank_find(B, u, TSF_BANK_FIXED)) < 0) continue;
			lo = tsf_bus_find(B, filterLo, inc[i])->sum;
		}
		else if (known->inc == inc[i] && known->line == lines[i] && known->panL == u->panFactorLeft && known->panR == u->panFactorRight && known->sends == u->ampenv.sends && known->QInv == u->lowpass.QInv)
		{
			filterLo = known->filterLo; filterHi = known->filterHi; lo = B->buses[known->lo].sum; hi = B->buses[known->hi].sum;
		}
		else
		{
			if (B->bank->count > TSF_BANK_FILTERS - 2 || B->numBuses > TSF_BUSES - 2) continue;
			filterLo = tsf_bank_find(B, u, lines[i]); filterHi = tsf_bank_find(B, u, lines[i] + 1);
			struct tsf_bus *busLo = tsf_bus_find(B, filterLo, inc[i]), *busHi = tsf_bus_find(B, filterHi, inc[i]);
			lo = busLo->sum; hi = busHi->sum;
			*known = (struct tsf_steady_buses){ inc[i], u->panFactorLeft, u->panFactorRight, u->lowpass.QInv, lines[i], (short)filterLo, (short)filterHi, (short)(busLo - B->buses), (short)(busHi - B->buses), u->ampenv.sends };
		}
		if (u->lowpass.z1 != 0.0f || u->lowpass.z2 != 0.0f)
		{
			const float gain0 = u->ampenv.level * u->noteGain, toHi = (two ? _mm256_cvtss_f32(_mm256_permutevar8x32_ps(w0, _mm256_set1_epi32(i))) : 0.0f);
			tsf_bank_take_state(&B->bank->filters[filterLo].lowpass, &u->lowpass, gain0 * (1.0f - toHi));
			if (two) tsf_bank_take_state(&B->bank->filters[filterHi].lowpass, &u->lowpass, gain0 * toHi);
			u->lowpass.z1 = u->lowpass.z2 = 0.0f;
		}

		float gainLo[TSF_BUS_GROUPS + 12], gainHi[TSF_BUS_GROUPS + 12]; const TSF_BOOL curved = (expBits >> i) & 1;
		__m256 g, gStep, w = _mm256_fmadd_ps(index, _mm256_broadcast_ss(&highStep[i]), _mm256_broadcast_ss(&highAt[i])); const __m256 wStep = TSF_SET1(highStep[i] * 8.0f);
		if (curved)
		{
			const float s = gainStep[i], s2 = s * s, s4 = s2 * s2;
			g = _mm256_mul_ps(_mm256_mul_ps(_mm256_blend_ps(one, TSF_SET1(s), 0xAA), _mm256_blend_ps(one, TSF_SET1(s2), 0xCC)), _mm256_blend_ps(TSF_SET1(gainAt[i]), TSF_SET1(gainAt[i] * s4), 0xF0)); gStep = TSF_SET1(s4 * s4);
		}
		else { g = _mm256_fmadd_ps(index, _mm256_broadcast_ss(&gainStep[i]), _mm256_broadcast_ss(&gainAt[i])); gStep = TSF_SET1(gainStep[i] * 8.0f); }
		for (int k = 0; k < groups[i] + ramp; k += 8)
		{
			const __m256 high = _mm256_mul_ps(g, w);
			if (two) { _mm256_storeu_ps(gainHi + k, high); _mm256_storeu_ps(gainLo + k, _mm256_sub_ps(g, high)); w = _mm256_add_ps(w, wStep); } else _mm256_storeu_ps(gainLo + k, g);
			g = (curved ? _mm256_mul_ps(g, gStep) : _mm256_add_ps(g, gStep));
		}
		if (tsf_curveChannels >> (u->playingChannel & 15) & 1)
		{
			/* the channel's volume at the middle of each group */
			const float* curve = tsf_curve[u->playingChannel & 15];
			const __m256i lastChunk = _mm256_set1_epi32(TSF_CURVE_CHUNKS - 1);
			__m256 t = _mm256_fmadd_ps(index, _mm256_broadcast_ss(&step[i]), TSF_SET1(start[i] + 0.5f * TSF_LANES_FX));
			for (int k = 0; k < groups[i] + ramp; k += 8, t = _mm256_add_ps(t, TSF_SET1(step[i] * 8.0f)))
			{
				const __m256i chunk = _mm256_max_epi32(_mm256_setzero_si256(), _mm256_min_epi32(lastChunk, _mm256_cvttps_epi32(_mm256_mul_ps(t, TSF_SET1(1.0f / TSF_LANES_FX)))));
				const __m256 c = _mm256_i32gather_ps(curve, chunk, 4);
				_mm256_storeu_ps(gainLo + k, _mm256_mul_ps(_mm256_loadu_ps(gainLo + k), c));
				if (two) _mm256_storeu_ps(gainHi + k, _mm256_mul_ps(_mm256_loadu_ps(gainHi + k), c));
			}
		}
		const __m256i taps01 = _mm256_set1_epi32(tap01[i]), taps23 = _mm256_set1_epi32(tap23[i]);
		if (two) { if (ramp) tsf_bus_mix(lo, hi, in, taps01, taps23, groups[i], gainLo, gainHi, 1, 1); else tsf_bus_mix(lo, hi, in, taps01, taps23, groups[i], gainLo, gainHi, 0, 1); }
		else { if (ramp) tsf_bus_mix(lo, TSF_NULL, in, taps01, taps23, groups[i], gainLo, TSF_NULL, 1, 0); else tsf_bus_mix(lo, TSF_NULL, in, taps01, taps23, groups[i], gainLo, TSF_NULL, 0, 0); }

		u->ampenv.level = ends[i]; u->ampenv.samplesUntilNextSegment -= frames;
		if ((modBits >> i) & 1) { u->modenv.level = modEnds[i]; u->modenv.samplesUntilNextSegment -= frames; }
		if (two) { u->lowpass.active = TSF_TRUE; u->lowpass.a0 = -1.0f; u->lpFres = cutoffs[i]; } /* stale coefficients, as in tsf_lanes_add_until */
		tsf_u64 next = phase[i] + inc[i] * (tsf_u64)frames;
		if (loop) while (next >= ((tsf_u64)u->loopEnd + 1) << 32) next -= (tsf_u64)(u->loopEnd - u->loopStart + 1) << 32;
		u->sourceSamplePosition = (double)next * (1.0 / 4294967296.0);
		done |= 1 << i;
	}
	return done;
	#undef TSF_SET1
	#undef TSF_INT
	#undef TSF_BOTH
	#undef TSF_LT
	#undef TSF_GTI
	#undef TSF_EACH
}

/* 4 point Lagrange interpolation of n samples from `phase` on (writes up to 7 more); in[-1] must exist. */
TSF_AVX2_FN static void tsf_bus_interp(const float* in, tsf_u64 phase, tsf_u64 inc, float* out, int n)
{
	const __m256 one = _mm256_set1_ps(1.0f), half = _mm256_set1_ps(0.5f), sixth = _mm256_set1_ps(-1.0f / 6.0f);
	const TSF_BOOL near = (inc <= ((tsf_u64)1 << 32)), wide = (inc > ((tsf_u64)2 << 32));
	const __m256i iota = near || wide ? _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7) : _mm256_setr_epi32(0, 1, 2, 3, 0, 1, 2, 3);
	const __m256i steps = _mm256_mullo_epi32(iota, _mm256_set1_epi32((int)(inc >> (wide ? 6 : 4)))); /* 4.28 or, for ratios above 2, 6.26 */
	for (int i = 0; i < n; i += 8, phase += inc * 8)
	{
		const float *src = in + (phase >> 32), *src4 = src; __m256i rel, at; __m256 p[4], d;
		if (wide)
		{
			rel = _mm256_add_epi32(steps, _mm256_set1_epi32((int)((unsigned int)phase >> 6))); at = _mm256_srli_epi32(rel, 26);
			for (int k = 0; k < 4; k++) p[k] = _mm256_i32gather_ps(src + k - 1, at, 4);
			d = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(rel, _mm256_set1_epi32(0x03FFFFFF))), _mm256_set1_ps(1.0f / 67108864.0f));
		}
		else
		{
			unsigned int frac = (unsigned int)phase >> 4, frac4 = frac;
			if (!near) { const tsf_u64 mid = phase + inc * 4; src4 = in + (mid >> 32); frac4 = (unsigned int)mid >> 4; }
			rel = _mm256_add_epi32(steps, _mm256_setr_m128i(_mm_set1_epi32((int)frac), _mm_set1_epi32((int)frac4))); at = _mm256_srli_epi32(rel, 28);
			for (int k = 0; k < 4; k++)
			{
				p[k] = _mm256_permutevar8x32_ps(_mm256_loadu_ps(src + k - 1), at);
				if (!near) p[k] = _mm256_blend_ps(p[k], _mm256_permutevar8x32_ps(_mm256_loadu_ps(src4 + k - 1), at), 0xF0);
			}
			d = _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_and_si256(rel, _mm256_set1_epi32(0x0FFFFFFF))), _mm256_set1_ps(1.0f / 268435456.0f));
		}
		/* the weights of the outer two are -q (1 + e) / 6 and -q (1 + d) / 6, of the inner two e (1 + q / 2) and d (1 + q / 2), with e = 1 - d, q = d e */
		const __m256 e = _mm256_sub_ps(one, d), q = _mm256_mul_ps(d, e);
		const __m256 inner = _mm256_fmadd_ps(_mm256_sub_ps(p[2], p[1]), d, p[1]), outer = _mm256_fmadd_ps(p[0], _mm256_add_ps(one, e), _mm256_mul_ps(p[3], _mm256_add_ps(one, d)));
		_mm256_storeu_ps(out + i, _mm256_fmadd_ps(inner, _mm256_fmadd_ps(q, half, one), _mm256_mul_ps(_mm256_mul_ps(q, sixth), outer)));
	}
}

/* Interpolates the buses and adds them to the input of their filters. */
TSF_AVX2_FN static void tsf_bus_end(struct tsf_lanes* B)
{
	float line[16 + (TSF_BUS_GROUPS + 1) * 16 + 32] __attribute__((aligned(64))), out[TSF_LANES_MAXN + 8] __attribute__((aligned(64)));
	_mm256_storeu_ps(line + 8, _mm256_setzero_ps());
	for (int i = 0; i < B->numBuses; i++)
	{
		const struct tsf_bus* bus = &B->buses[i]; float* to = line + 16;
		for (int g = 0; g <= bus->groups; g++, to += 16)
		{
			const __m256 even = _mm256_loadu_ps(bus->sum[g]), odd = _mm256_loadu_ps(bus->sum[g] + 8), a = _mm256_unpacklo_ps(even, odd), b = _mm256_unpackhi_ps(even, odd);
			_mm256_storeu_ps(to, _mm256_permute2f128_ps(a, b, 0x20)); _mm256_storeu_ps(to + 8, _mm256_permute2f128_ps(a, b, 0x31));
		}
		memset(to, 0, 24 * sizeof(float));
		tsf_bus_interp(line + 16, TSF_BUS_PHASE(B, bus->inc), bus->inc, out, B->frames);
		tsf_bank_mix(B->bankInput[bus->filter], out, B->frames, 1.0f);
	}
	B->numBuses = 0;
}

/* Before the voices of a key: forgets the filters that have rung out. collect: voices may use the bank in this block. */
static void tsf_bank_begin(struct tsf_lanes* B, struct tsf_bank* bank, int frames, float rate, TSF_BOOL collect, tsf_u64 clock)
{
	int i, n = 0;
	B->clock = clock; B->numBuses = 0;
	for (i = 0; i < bank->count; i++)
	{
		const struct tsf_bank_filter* F = &bank->filters[i];
		if (!F->used && fabsf(F->lowpass.z1) < 1e-6f && fabsf(F->lowpass.z2) < 1e-6f) continue;
		if (n != i) bank->filters[n] = *F;
		bank->filters[n++].used = TSF_FALSE;
	}
	bank->count = n;
	B->bank = (collect && frames <= TSF_LANES_MAXN ? bank : TSF_NULL); memset(B->bankHint, 0, sizeof(B->bankHint)); memset(B->steadyBuses, 0, sizeof(B->steadyBuses));
	if (!B->count) { B->frames = frames; B->rate = rate; }
}

/* Gives the next lane the filter lp; fixed: with its coefficients for all chunks. Input and gains are the caller's. */
static void tsf_lanes_set_filter(struct tsf_lanes* B, struct tsf_voice_lowpass* lp, TSF_BOOL fixed, int chunks, int shift, float panL, float panR, tsf_u16 sends)
{
	const int lane = B->count++;
	if (fixed)
	{
		B->fixed |= 1u << lane;
		for (int k = 0; k < chunks; k++) { B->cents[k][lane] = 0.0f; B->a0[k][lane] = lp->a0; B->b1[k][lane] = lp->b1; B->b2[k][lane] = lp->b2; }
	}
	B->z1[lane] = lp->z1; B->z2[lane] = lp->z2; B->shift[lane] = shift; B->panL[lane] = panL; B->panR[lane] = panR; B->sends[lane] = sends; B->lowpass[lane] = lp;
}

/* After them: runs the filters, each in a lane like a voice. */
static void tsf_bank_end(struct tsf_lanes* B, struct tsf_bank* bank, float* out)
{
	const int frames = B->frames, chunks = frames / TSF_LANES_FX + 1; int i, k;
	if (B->numBuses) tsf_bus_end(B);
	for (i = 0; i < bank->count; i++)
	{
		struct tsf_bank_filter* F = &bank->filters[i]; const int lane = B->count;
		if (F->used) memcpy(B->x[lane], B->bankInput[i], (size_t)frames * sizeof(float));
		else memset(B->x[lane], 0, (size_t)frames * sizeof(float));
		for (k = 0; k < chunks; k++) B->gain[k][lane] = 1.0f;
		tsf_lanes_set_filter(B, &F->lowpass, TSF_TRUE, chunks, 0, F->panL, F->panR, F->sends);
		if (B->count == TSF_LANES) tsf_lanes_flush(B, out);
	}
	B->bank = TSF_NULL;
}

/* Takes voice v for samples start..frames-1 of the block; 0 = not possible, voice untouched; 1 = its filter state is in a lane until the next flush; 2 = done. Flushes when all lanes are taken.
   out: the mix the batch goes to (a voice without a filter is mixed at once). */
static int tsf_lanes_add_until(tsf* f, struct tsf_lanes* B, struct tsf_voice* v, int start, int stop, int frames, float* out)
{
	if (tsf_has_avx2 < 0) tsf_has_avx2 = (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) ? 1 : 0;
	const struct tsf_region* region = v->region;
	const int n = frames - start, lane = B->count; const float rate = f->outSampleRate;
	const TSF_BOOL looping = (v->loopStart < v->loopEnd && v->loopEnd < region->end);
	const TSF_BOOL modulatedPitch = (region->modLfoToPitch || region->modEnvToPitch || v->vibToPitch != 0.0f);
	const float* bend = (tsf_bendChannels >> (v->playingChannel & 15) & 1) ? tsf_bend[v->playingChannel & 15] : TSF_NULL;
	const TSF_BOOL dynamicPitch = (modulatedPitch || bend);
	if (!tsf_has_avx2 || n <= 0 || frames > TSF_LANES_MAXN || frames % TSF_LANES_FX || (start && v->fxPos) || rate < 40000.0f) return 0;
	if (start && (v->lowpass.z1 != 0.0f || v->lowpass.z2 != 0.0f)) return 0; /* goes on in the middle of the block: its filter state would be let out at the block's start */
	if (stop >= 0 && looping && region->loop_mode == TSF_LOOPMODE_SUSTAIN) return 0; /* the release ends its loop */
	const double maxRatio = (!looping || (v->loopEnd - v->loopStart >= 128 && v->loopEnd >= 72) ? 8.0 : 2.0);
	if (!(v->sourceSamplePosition >= 0.0) || (!dynamicPitch && !(v->pitchRatio > 1e-6 && v->pitchRatio <= maxRatio))) return 0;
	if (looping ? (v->loopEnd - v->loopStart < 32 || v->loopEnd < 24 || v->sourceSamplePosition >= (double)v->loopEnd + 1.0)
	            : (v->sourceSamplePosition + n * (dynamicPitch ? maxRatio : v->pitchRatio) + 1.0 >= (double)region->end)) return 0;

	const TSF_BOOL dynamicLowpass = (region->modLfoToFilterFc || region->modEnvToFilterFc), dynamicGain = (region->modLfoToVolume != 0);
	const TSF_BOOL updateModEnv = (region->modEnvToFilterFc || region->modEnvToPitch), updateVibLFO = (v->vibToPitch != 0.0f && v->viblfo.delta);
	const TSF_BOOL updateModLFO = ((region->modLfoToFilterFc || region->modLfoToVolume || region->modLfoToPitch) && v->modlfo.delta);
	const int shift = (v->fxPos + n) % TSF_LANES_FX, at = frames + shift - n, first = at / TSF_LANES_FX, chunks = frames / TSF_LANES_FX + 1;
	const int head = (n < TSF_LANES_FX - v->fxPos ? n : TSF_LANES_FX - v->fxPos);
	const tsf_u64 inc = dynamicPitch ? 0 : (tsf_u64)(v->pitchRatio * 4294967296.0);
	tsf_u64 phase = (tsf_u64)(v->sourceSamplePosition * 4294967296.0);
	float* x = B->x[lane] + at;
	int c, done = 0, alive = 1, filtered, scaleFrom = 0, scaleTo = 0; float scale = 1.0f;
	#define TSF_INTERP(PHASE, INC, OUT, N) (f->floatSamples ? tsf_lanes_interp_f(f->floatSamples, PHASE, INC, OUT, N, looping, v->loopStart, v->loopEnd) \
		: tsf_lanes_interp_16(f->fontSamples, PHASE, INC, OUT, N, looping, v->loopStart, v->loopEnd))

	TSF_BOOL moving = dynamicLowpass; float firstCents = 0.0f, lastCents = 0.0f, rowGainAt[8 + TSF_BUS_GAINS], *rowGain = rowGainAt + 8, rowCents[TSF_BUS_GAINS]; /* moving: coefficients come from cents[][] */
	int used = 0; /* chunks in rowGain and rowCents, if they are in there instead of gain[][] and cents[][] */
	float ampEnd = 0.0f, modEnd = 0.0f; TSF_BOOL steady = (stop < 0 && !dynamicPitch && !dynamicGain && !updateModLFO && v->ampenv.samplesUntilNextSegment > n && (!updateModEnv || v->modenv.samplesUntilNextSegment > n));
	if (steady)
	{
		/* The usual case: both envelopes stay inside their segment for the whole block. */
		const struct tsf_voice_envelope *amp = &v->ampenv, *mod = &v->modenv;
		const int tail = (n - head) % TSF_LANES_FX, body = first + 1 + (n - head) / TSF_LANES_FX;
		const float baseCents = (float)(region->initialFilterFc + v->lowpass.controlCents), toCents = (float)region->modEnvToFilterFc, noteGain = v->noteGain;
		const float modStep = updateModEnv ? mod->slope * TSF_LANES_FX : 0.0f;
		float level = amp->level, mlevel = mod->level;
		if (B->bank && !f->floatSamples)
		{
			const float level1 = (amp->segmentIsExponential ? level * (head == TSF_LANES_FX ? amp->slopeBlock : tsf_ipowf(amp->slope, head)) : level + amp->slope * head);
			const float mlevel1 = (updateModEnv ? mlevel + mod->slope * head : mlevel);
			used = body - first + (tail != 0); c = first + used;
			tsf_bus_rows(rowGain, rowCents, used, noteGain * level, noteGain * level1, amp->segmentIsExponential ? amp->slopeBlock : noteGain * amp->slope * TSF_LANES_FX, amp->segmentIsExponential,
				baseCents + mlevel * toCents, baseCents + mlevel1 * toCents, modStep * toCents);
			level = (amp->segmentIsExponential ? level1 * tsf_ipowf(amp->slopeBlock, body - first - 1) * (tail ? tsf_ipowf(amp->slope, tail) : 1.0f) : level + amp->slope * n);
			if (updateModEnv) mlevel += mod->slope * n;
			firstCents = rowCents[0]; lastCents = rowCents[used - 1];
		}
		else
		{
			B->gain[first][lane] = noteGain * level; B->cents[first][lane] = baseCents + mlevel * toCents;
			if (updateModEnv) mlevel += mod->slope * head;
			if (amp->segmentIsExponential)
			{
				const float block = amp->slopeBlock;
				level *= (head == TSF_LANES_FX ? block : tsf_ipowf(amp->slope, head));
				for (c = first + 1; c < body; c++) { B->gain[c][lane] = noteGain * level; level *= block; B->cents[c][lane] = baseCents + mlevel * toCents; mlevel += modStep; }
				if (tail) { B->gain[c][lane] = noteGain * level; level *= tsf_ipowf(amp->slope, tail); }
			}
			else
			{
				const float step = amp->slope * TSF_LANES_FX;
				level += amp->slope * head;
				for (c = first + 1; c < body; c++) { B->gain[c][lane] = noteGain * level; level += step; B->cents[c][lane] = baseCents + mlevel * toCents; mlevel += modStep; }
				if (tail) { B->gain[c][lane] = noteGain * level; level += amp->slope * tail; }
			}
			if (tail) { B->cents[c][lane] = baseCents + mlevel * toCents; if (updateModEnv) mlevel += mod->slope * tail; c++; }
			firstCents = B->cents[first][lane]; lastCents = B->cents[c - 1][lane];
		}
		ampEnd = level; modEnd = mlevel;
		/* a release that ends in this block has to be found chunk by chunk */
		if (amp->segment == TSF_SEGMENT_RELEASE && level * noteGain < tsf_releaseKill) steady = TSF_FALSE;
		/* cutoff settled: keep the voice's coefficients, they may carry a MIDI filter controller */
		else if (dynamicLowpass && firstCents == v->lpFres && lastCents == v->lpFres) moving = TSF_FALSE;
	}
	if (steady)
	{
		filtered = v->lowpass.active;
		if (moving) /* the envelope is linear: its ends bound the cutoff */
		{
			filtered = (firstCents <= 13500.0f);
			if (filtered != (lastCents <= 13500.0f)) return 0;
		}
		v->ampenv.level = ampEnd; v->ampenv.samplesUntilNextSegment -= n;
		if (updateModEnv) { v->modenv.level = modEnd; v->modenv.samplesUntilNextSegment -= n; }
		done = n;
	}
	else
	{
		const struct tsf_voice_envelope ampenv0 = v->ampenv, modenv0 = v->modenv; const struct tsf_voice_lfo modlfo0 = v->modlfo, viblfo0 = v->viblfo;
		float noteGain = v->noteGain; int cnt = head;
		filtered = -1;
		for (c = first; done < n; c++, cnt = (n - done < TSF_LANES_FX ? n - done : TSF_LANES_FX))
		{
			TSF_BOOL on = v->lowpass.active;
			if (dynamicLowpass)
			{
				const float cents = tsf_voice_cutoff_cents(v);
				on = (cents <= 13500.0f); B->cents[c][lane] = lastCents = cents;
			}
			double ratio = 1.0;
			if (modulatedPitch) ratio = tsf_timecents2Secsd(v->pitchInputTimecents + (v->modlfo.level * (float)region->modLfoToPitch + v->viblfo.level * v->vibToPitch + v->modenv.level * (float)region->modEnvToPitch)) * v->pitchOutputFactor;
			else if (bend) ratio = v->pitchRatio;
			if (bend)
			{
				const int at = (start + done + TSF_LANES_FX / 2) / TSF_LANES_FX;
				ratio *= bend[at < TSF_CURVE_CHUNKS ? at : TSF_CURVE_CHUNKS - 1];
			}
			if ((filtered >= 0 && filtered != on) || !(ratio > 1e-6 && ratio <= maxRatio)) { v->ampenv = ampenv0; v->modenv = modenv0; v->modlfo = modlfo0; v->viblfo = viblfo0; return 0; }
			filtered = on;
			if (dynamicPitch) phase = TSF_INTERP(phase, (tsf_u64)(ratio * 4294967296.0), x + done, cnt);
			if (dynamicGain) noteGain = tsf_decibelsToGain(v->noteGainDB + v->modlfo.level * ((float)region->modLfoToVolume * 0.1f));
			B->gain[c][lane] = noteGain * v->ampenv.level;
			if (stop >= 0 && stop - start < done + cnt)
			{
				/* released in this chunk: the envelopes change at the exact sample. The chunk gets the gain from there on; the samples before are scaled to theirs. */
				const int before = (stop - start > done ? stop - start - done : 0); const float levelBefore = v->ampenv.level;
				if (before) { tsf_voice_envelope_process(&v->ampenv, before, rate); if (updateModEnv) tsf_voice_envelope_process(&v->modenv, before, rate); }
				if (before && v->ampenv.level > levelBefore * 0.001f && v->ampenv.segment < TSF_SEGMENT_DONE)
				{
					scaleFrom = done; scaleTo = done + before; scale = levelBefore / v->ampenv.level; /* not from the gains, they can be 0 */
					B->gain[c][lane] = noteGain * v->ampenv.level;
				}
				if (v->ampenv.segment < TSF_SEGMENT_DONE) tsf_voice_end(f, v);
				tsf_voice_envelope_process(&v->ampenv, cnt - before, rate);
				if (updateModEnv) tsf_voice_envelope_process(&v->modenv, cnt - before, rate);
				stop = -1;
			}
			else
			{
				tsf_voice_envelope_process(&v->ampenv, cnt, rate);
				if (updateModEnv) tsf_voice_envelope_process(&v->modenv, cnt, rate);
			}
			if (updateModLFO) tsf_voice_lfo_process(&v->modlfo, cnt);
			if (updateVibLFO) tsf_voice_lfo_process(&v->viblfo, cnt);
			done += cnt;
			if (v->ampenv.segment == TSF_SEGMENT_DONE || (v->ampenv.segment == TSF_SEGMENT_RELEASE && !dynamicGain && v->ampenv.level * noteGain < tsf_releaseKill)) { alive = 0; c++; break; }
		}
	}
	if (filtered && !moving && v->lowpass.a0 < 0.0f) tsf_voice_lowpass_cutoff(&v->lowpass, v->lpFres, rate);
	const TSF_BOOL inBus = (filtered && B->bank && !dynamicPitch && !f->floatSamples && !v->lowpass.isControlled && !scaleTo);
	if (tsf_curveChannels >> (v->playingChannel & 15) & 1)
	{
		/* the voice's chunks need not be in step with the curve's: the entry nearest to where each starts */
		const float* curve = tsf_curve[v->playingChannel & 15];
		const int rows = steady && used, end = rows ? first + TSF_BUS_GAINS : c;
		for (int i = first; i < end; i++)
		{
			const int from = (i == first ? start : start + head + (i - first - 1) * TSF_LANES_FX), at = (from + TSF_LANES_FX / 2) / TSF_LANES_FX;
			*(rows ? &rowGain[i - first] : &B->gain[i][lane]) *= curve[at < TSF_CURVE_CHUNKS ? at : TSF_CURVE_CHUNKS - 1];
		}
	}
	if (!steady && inBus)
	{
		used = c - first;
		for (int i = 0; i < used; i++) { rowGain[i] = B->gain[first + i][lane]; rowCents[i] = B->cents[first + i][lane]; }
		for (int i = used; i < TSF_BUS_GAINS; i++) { rowGain[i] = (alive ? rowGain[used - 1] : 0.0f); rowCents[i] = rowCents[used - 1]; }
	}
	if (inBus && tsf_bus_add(B, v, rowGain, rowCents, used, f->fontSamples, phase, inc, looping, start, head, moving))
	{
		if (moving) { v->lowpass.active = TSF_TRUE; v->lpFres = lastCents; v->lowpass.a0 = -1.0f; }
		phase += inc * (tsf_u64)done;
		if (looping) while (phase >= ((tsf_u64)v->loopEnd + 1) << 32) phase -= (tsf_u64)(v->loopEnd - v->loopStart + 1) << 32;
		v->fxPos = shift; v->sourceSamplePosition = (double)phase * (1.0 / 4294967296.0);
		if (!alive) tsf_voice_kill(v);
		return 2;
	}
	if (steady && used) for (int i = 0; i < used; i++) { B->gain[first + i][lane] = rowGain[i]; B->cents[first + i][lane] = rowCents[i]; }
	if (!dynamicPitch) phase = TSF_INTERP(phase, inc, x, done);
	#undef TSF_INTERP
	for (int i = scaleFrom; i < scaleTo; i++) x[i] *= scale;

	if (filtered && B->bank && !v->lowpass.isControlled && tsf_bank_add(B, v, lane, first, x, start, head, done, moving))
	{
		if (moving) { v->lowpass.active = TSF_TRUE; v->lpFres = lastCents; v->lowpass.a0 = -1.0f; moving = TSF_FALSE; } /* coefficients are left stale (a0 < 0); a filter controller may still replace them */
	}
	else if (!filtered)
	{
		tsf_lanes_direct(B, lane, first, x, head, done, v->panFactorLeft, v->panFactorRight, out + start, out + TSF_MIX_STRIDE + start);
		if (v->ampenv.sends) tsf_lanes_direct(B, lane, first, x, head, done, tsf_send_reverb(v->ampenv.sends), tsf_send_chorus(v->ampenv.sends), out + 2 * TSF_MIX_STRIDE + start, out + 3 * TSF_MIX_STRIDE + start);
	}
	else
	{
		/* chunks outside the voice: silent, and the cutoff repeats so that the batch can reuse the neighbouring coefficients */
		for (int k = 0; k < first; k++) { B->gain[k][lane] = 0.0f; B->cents[k][lane] = B->cents[first][lane]; }
		for (int k = c; k < chunks; k++) { B->gain[k][lane] = 0.0f; B->cents[k][lane] = B->cents[c - 1][lane]; }
		if (first) memset(B->x[lane], 0, (size_t)at * sizeof(float)); /* not started yet: the filter idles on silence */
		if (moving && v->lowpass.isControlled && !v->lowpass.active && v->lpFres != TSF_NOT_SOUNDED)
		{
			/* the cutoff has come down into range since the last block */
			tsf_voice_lowpass_cutoff(&v->lowpass, B->cents[first][lane], rate);
			tsf_voice_lowpass_adapt(&v->lowpass, TSF_NULL, x[0]);
		}
		tsf_lanes_set_filter(B, &v->lowpass, !moving, chunks, shift, v->panFactorLeft, v->panFactorRight, v->ampenv.sends);
		B->frames = frames; B->rate = rate;
	}
	if (moving) { v->lowpass.active = (TSF_BOOL)filtered; v->lpFres = lastCents; } /* tsf_lanes_flush stores the matching coefficients */
	v->fxPos = shift; v->sourceSamplePosition = (double)phase * (1.0 / 4294967296.0);
	if (!alive) tsf_voice_kill(v);
	if (B->count == lane) return 2;
	if (B->count == TSF_LANES) tsf_lanes_flush(B, out);
	return 1;
}
static int tsf_lanes_add(tsf* f, struct tsf_lanes* B, struct tsf_voice* v, int start, int frames, float* out)
{
	return tsf_lanes_add_until(f, B, v, start, -1, frames, out);
}
#else
/* Not on this target: every voice is refused, so callers need no case of their own for it. */
#define TSF_LANES_MAXN 512
struct tsf_bank { int count; };
struct tsf_lanes { struct tsf_bank* bank; };
static void tsf_lanes_flush(struct tsf_lanes* B, float* out) { (void)B, (void)out; }
static void tsf_bank_begin(struct tsf_lanes* B, struct tsf_bank* bank, int frames, float rate, TSF_BOOL collect, tsf_u64 clock) { (void)clock, (void)B, (void)bank, (void)frames, (void)rate, (void)collect; }
static void tsf_bank_end(struct tsf_lanes* B, struct tsf_bank* bank, float* out) { (void)B, (void)bank, (void)out; }
static int tsf_lanes_add_until(tsf* f, struct tsf_lanes* B, struct tsf_voice* v, int start, int stop, int frames, float* out)
{
	(void)f, (void)B, (void)v, (void)start, (void)stop, (void)frames, (void)out; return 0;
}
static int tsf_lanes_add(tsf* f, struct tsf_lanes* B, struct tsf_voice* v, int start, int frames, float* out) { return tsf_lanes_add_until(f, B, v, start, -1, frames, out); }
#endif

static void tsf_voice_render_mono(tsf* f, struct tsf_voice* v, float* outputBuffer, int numSamples)
{
	tsf_voice_render_ex(f, v, outputBuffer, numSamples, TSF_MONO);
}

/* The volume envelope of a soundfont takes 1 ms (-12000 timecents) to open when a region says nothing else, and samples that do not begin with silence rely on
   it: without it they click. Gains go in steps of an effect chunk here, too coarse for that, so it is done once in the samples: each start that is played
   without an attack is faded in. Not where another region plays through it, or where a loop does. */
struct tsf_start { unsigned int offset, end, length; };
static int tsf_start_order(const void* a, const void* b)
{
	const unsigned int x = ((const struct tsf_start*)a)->offset, y = ((const struct tsf_start*)b)->offset;
	return (x > y) - (x < y);
}
static int tsf_fade_starts(tsf* f)
{
	int num = 0, i, j, p; unsigned int reach = 0, k; struct tsf_start* starts;
	for (p = 0; p < f->presetNum; p++) num += f->presets[p].regionNum;
	if (!num) return 1;
	if (!(starts = (struct tsf_start*)TSF_MALLOC((size_t)num * sizeof(*starts)))) return 0;
	for (num = p = 0; p < f->presetNum; p++) for (i = 0; i < f->presets[p].regionNum; i++)
	{
		const struct tsf_region* r = &f->presets[p].regions[i];
		unsigned int length = (r->ampenv.delay > 0.0f || r->ampenv.attack > 0.0f ? 0 : r->sample_rate / 1000);
		if (r->offset >= r->end) continue;
		if (length > r->end - r->offset) length = r->end - r->offset;
		if (r->loop_mode != TSF_LOOPMODE_NONE && r->loop_start < r->loop_end && r->loop_start < r->offset + length) length = (r->loop_start > r->offset ? r->loop_start - r->offset : 0);
		starts[num++] = (struct tsf_start){ r->offset, r->end, length };
	}
	qsort(starts, (size_t)num, sizeof(*starts), tsf_start_order);
	for (i = 0; i < num; i = j)
	{
		/* all that start here: the shortest fade of those that want one */
		unsigned int length = 0, end = 0;
		for (j = i; j < num && starts[j].offset == starts[i].offset; j++)
		{
			if (starts[j].length && (!length || starts[j].length < length)) length = starts[j].length;
			if (starts[j].end > end) end = starts[j].end;
		}
		if (j < num && starts[j].offset - starts[i].offset < length) length = starts[j].offset - starts[i].offset;
		if (reach <= starts[i].offset) for (k = 0; k < length; k++) { short* x = f->fontSamples + starts[i].offset + k; *x = (short)(*x * (float)k / (float)length); }
		if (end > reach) reach = end;
	}
	TSF_FREE(starts);
	return 1;
}

TSFDEF tsf* tsf_load(struct tsf_stream* stream)
{
	tsf* res = TSF_NULL;
	struct tsf_riffchunk chunkHead;
	struct tsf_riffchunk chunkList;
	struct tsf_hydra hydra;
	void* rawBuffer = TSF_NULL;
	float* floatBuffer = TSF_NULL; /* decoded Ogg Vorbis, before it is converted */
	short* samples = TSF_NULL;
	tsf_u32 smplCount = 0;

	if (!tsf_riffchunk_read(TSF_NULL, &chunkHead, stream) || !TSF_FourCCEquals(chunkHead.id, "sfbk"))
	{
		//if (e) *e = TSF_INVALID_NOSF2HEADER;
		return res;
	}

	// Read hydra and locate sample data.
	TSF_MEMSET(&hydra, 0, sizeof(hydra));
	while (tsf_riffchunk_read(&chunkHead, &chunkList, stream))
	{
		struct tsf_riffchunk chunk;
		if (TSF_FourCCEquals(chunkList.id, "pdta"))
		{
			while (tsf_riffchunk_read(&chunkList, &chunk, stream))
			{
				#define HandleChunk(chunkName) (TSF_FourCCEquals(chunk.id, #chunkName) && !(chunk.size % chunkName##SizeInFile)) \
					{ \
						int num = chunk.size / chunkName##SizeInFile, i; \
						hydra.chunkName##Num = num; \
						hydra.chunkName##s = (struct tsf_hydra_##chunkName*)TSF_MALLOC(num * sizeof(struct tsf_hydra_##chunkName)); \
						if (!hydra.chunkName##s) goto out_of_memory; \
						for (i = 0; i < num; ++i) tsf_hydra_read_##chunkName(&hydra.chunkName##s[i], stream); \
					}
				enum
				{
					phdrSizeInFile = 38, pbagSizeInFile =  4, pmodSizeInFile = 10,
					pgenSizeInFile =  4, instSizeInFile = 22, ibagSizeInFile =  4,
					imodSizeInFile = 10, igenSizeInFile =  4, shdrSizeInFile = 46
				};
				if      HandleChunk(phdr) else if HandleChunk(pbag) else if HandleChunk(pmod)
				else if HandleChunk(pgen) else if HandleChunk(inst) else if HandleChunk(ibag)
				else if HandleChunk(imod) else if HandleChunk(igen) else if HandleChunk(shdr)
				else stream->skip(stream->data, chunk.size);
				#undef HandleChunk
			}
		}
		else if (TSF_FourCCEquals(chunkList.id, "sdta"))
		{
			while (tsf_riffchunk_read(&chunkList, &chunk, stream))
			{
				if ((TSF_FourCCEquals(chunk.id, "smpl")
						#ifdef STB_VORBIS_INCLUDE_STB_VORBIS_H
						|| TSF_FourCCEquals(chunk.id, "smpo")
						#endif
					) && !rawBuffer && !floatBuffer && !samples && chunk.size >= sizeof(short))
				{
					if (!tsf_load_samples(&rawBuffer, &floatBuffer, &samples, &smplCount, &chunk, stream)) goto out_of_memory;
				}
				else stream->skip(stream->data, chunk.size);
			}
		}
		else stream->skip(stream->data, chunkList.size);
	}
	if (!hydra.phdrs || !hydra.pbags || !hydra.pmods || !hydra.pgens || !hydra.insts || !hydra.ibags || !hydra.imods || !hydra.igens || !hydra.shdrs)
	{
		//if (e) *e = TSF_INVALID_INCOMPLETE;
	}
	else if (!rawBuffer && !floatBuffer && !samples)
	{
		//if (e) *e = TSF_INVALID_NOSAMPLEDATA;
	}
	else
	{
		#ifdef STB_VORBIS_INCLUDE_STB_VORBIS_H
		if (!floatBuffer && !tsf_decode_sf3_samples(rawBuffer, &floatBuffer, &smplCount, &hydra)) goto out_of_memory;
		if (!(samples = (short*)TSF_MALLOC((smplCount + TSF_SAMPLE_PADDING) * sizeof(short)))) goto out_of_memory;
		for (unsigned int k = 0; k < smplCount; k++)
		{
			const float x = floatBuffer[k] * 32767.0f;
			samples[k] = (short)(x >= 32767.0f ? 32767 : x <= -32768.0f ? -32768 : (int)(x < 0 ? x - 0.5f : x + 0.5f));
		}
		TSF_MEMSET(samples + smplCount, 0, TSF_SAMPLE_PADDING * sizeof(short));
		#endif
		res = (tsf*)TSF_MALLOC(sizeof(tsf));
		if (res) TSF_MEMSET(res, 0, sizeof(tsf));
		if (!res || !tsf_load_presets(res, &hydra, smplCount)) goto out_of_memory;
		res->outSampleRate = 44100.0f;
		res->fontSamples = samples;
		samples = TSF_NULL; // don't free below
		tsf_fade_starts(res); // without the memory for it they click, no more
	}
	if (0)
	{
		out_of_memory:
		TSF_FREE(res);
		res = TSF_NULL;
		//if (e) *e = TSF_OUT_OF_MEMORY;
	}
	TSF_FREE(hydra.phdrs); TSF_FREE(hydra.pbags); TSF_FREE(hydra.pmods);
	TSF_FREE(hydra.pgens); TSF_FREE(hydra.insts); TSF_FREE(hydra.ibags);
	TSF_FREE(hydra.imods); TSF_FREE(hydra.igens); TSF_FREE(hydra.shdrs);
	TSF_FREE(rawBuffer);   TSF_FREE(floatBuffer); TSF_FREE(samples);
	return res;
}

TSFDEF void tsf_close(tsf* f)
{
	if (!f) return;
	if (!f->refCount || !--(*f->refCount))
	{
		struct tsf_preset *preset = f->presets, *presetEnd = preset + f->presetNum;
		for (; preset != presetEnd; preset++) TSF_FREE(preset->regions);
		TSF_FREE(f->presets);
		TSF_FREE(f->fontSamples);
		TSF_FREE(f->refCount);
	}
	TSF_FREE(f->channels);
	TSF_FREE(f->voices);
	TSF_FREE(f);
}

TSFDEF int tsf_get_presetindex(const tsf* f, int bank, int preset_number)
{
	const struct tsf_preset *presets;
	int i, iMax;
	for (presets = f->presets, i = 0, iMax = f->presetNum; i < iMax; i++)
		if (presets[i].preset == preset_number && presets[i].bank == bank)
			return i;
	return -1;
}

TSFDEF void tsf_set_output(tsf* f, enum TSFOutputMode outputmode, int samplerate, float global_gain_db)
{
	f->outputmode = outputmode;
	f->outSampleRate = (float)(samplerate >= 1 ? samplerate : 44100.0f);
	f->globalGainDB = global_gain_db;
}

#ifdef __cplusplus
}
#endif

#endif //TSF_IMPLEMENTATION
