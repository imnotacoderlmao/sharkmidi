/* audio_midi.h - MIDI channel controller state, preset resolution, and event dispatch. */
#ifndef SHARKSYNTH_AUDIO_MIDI_H
#define SHARKSYNTH_AUDIO_MIDI_H

#include "audio_config.h"

#define MIDI_CC_FULL (127.f * 128.f)
#define MIDI_DEFAULT_VOLUME 100
#define VIBRATO_MORE_CENTS 60.f /* that CC77 can add */

static void channelRecomputeGain(ChannelState *ch) {
    /* squares, as the default modulators say. A channel nobody has set the volume of is at 0 dB. */
    float norm = fminf((float)ch->volume / MIDI_CC_FULL, 1.f) * fminf((float)ch->expression / MIDI_CC_FULL, 1.f) * (127.f / MIDI_DEFAULT_VOLUME);
    ch->gain = norm * norm;
    ch->gainDB = (ch->gain > 1e-6f) ? tsf_gainToDecibels(ch->gain) : -120.f;
}

static void channelRecomputePan(ChannelState *ch) {
    ch->panOffset = ((float)ch->pan / 16383.f) - 0.5f;
}

static void channelRecomputePitch(ChannelState *ch) {
    const uint16_t *p = ch->params;
    float range = (float)(p[CP_BEND_RANGE] >> 7) + 0.01f * (float)(p[CP_BEND_RANGE] & 0x7F);
    float fine = ((float)p[CP_FINE_TUNE] - 8192.f) / 8192.f, coarse = (float)(p[CP_COARSE_TUNE] >> 7) - 64.f;
    float all = ((float)audioEngine.master[MP_FINE_TUNE] - 8192.f) / 8192.f;
    if (!ch->drumMap) {
        all += (float)p[CP_KEY_SHIFT] - 64.f + (float)(audioEngine.master[MP_COARSE_TUNE] >> 7) - 64.f;
    }
    ch->pitchSemis = (((float)ch->pitchWheel - 8192.f) / 8192.f) * range + fine + coarse + all;
    ch->tuned = 0;
    for (int note = 0; note < 12; note++) {
        ch->tuned |= p[CP_SCALE + note] != paramUsual[CP_SCALE];
    }
}

/* What the channel adds to the pitch of a key, in semitones */
static inline float channelPitch(const ChannelState *ch, int key) {
    return ch->tuned ? ch->pitchSemis + ((float)ch->params[CP_SCALE + key % 12] - 128.f) * 0.01f : ch->pitchSemis;
}

/* What is set for this one drum, NULL if nothing is. 255: not set */
static inline const uint8_t *channelDrum(const ChannelState *ch, int key) {
    return ch->drumMap && audioEngine.drumSet[ch->drumMap - 1][key] ? audioEngine.drums.key[ch->drumMap - 1][key] : NULL;
}
static inline float drumPart(const uint8_t *drum, int which, float usual) { return drum && drum[which] != 255 ? drum[which] / 127.f : usual; }
static inline int drumShift(const uint8_t *drum, int which) { return drum && drum[which] != 255 ? drum[which] - 64 : 0; }

/* Depth of the vibrato in cents: the sound's own with CC77, and what mod wheel and pressure add. */
static float channelVibrato(const ChannelState *ch, const struct tsf_region *rg, int key) {
    float own = (float)rg->vibLfoToPitch, wheel = rg->live[TSF_LIVE_WHEEL];
    if (ch->vibratoDepth != 64) {
        own = ch->vibratoDepth < 64 ? own * (ch->vibratoDepth / 64.f) : own + (ch->vibratoDepth - 64) * (VIBRATO_MORE_CENTS / 63.f);
    }
    if (ch->params[CP_MOD_RANGE] != paramUsual[CP_MOD_RANGE]) {
        wheel *= ch->params[CP_MOD_RANGE] / (float)paramUsual[CP_MOD_RANGE];
    }
    int pressure = ch->pressure;
    if (ch->keyPressure) {
        pressure += audioEngine.keyPressure[ch - audioEngine.channels][key];
        pressure = pressure < 127 ? pressure : 127;
    }
    return own + wheel * (ch->modWheel / 16384.f) + rg->live[TSF_LIVE_PRESSURE] * (pressure / 128.f);
}

/* What a voice sends to reverb and chorus, for its envelope's sends */
static uint16_t channelSends(const ChannelState *ch, const struct tsf_region *rg, int key) {
    if (!effects.applied) {
        return 0;
    }
    float reverb = 0.001f * ((float)rg->reverbSend + rg->live[TSF_LIVE_REVERB] * (ch->reverb / 128.f));
    float chorus = 0.001f * ((float)rg->chorusSend + rg->live[TSF_LIVE_CHORUS] * (ch->chorus / 128.f));
    const uint8_t *drum = channelDrum(ch, key);
    return drum ? tsf_sends(reverb * drumPart(drum, DP_REVERB, 1.f), chorus * drumPart(drum, DP_CHORUS, 1.f)) : tsf_sends(reverb, chorus);
}

/* CC72, 73 and 75: how much longer or shorter a part of the envelope gets, 3 octaves at most */
static float envelopeTimes(int value) {
    return TSF_POWF(2.f, (value - 64) * (3.f / 64.f));
}

static float channelRelease(const ChannelState *ch, const struct tsf_region *rg) {
    return (rg->ampenv.release <= 0.f ? TSF_FASTRELEASETIME : rg->ampenv.release) * envelopeTimes(ch->release);
}

static void channelVibratoRate(struct tsf_voice *voice, const ChannelState *ch) {
    float delta = 4.f * tsf_cents2Hertz((float)voice->region->freqVibLFO) / RATE * TSF_POWF(2.f, (ch->vibratoRate - 64) / 64.f);
    voice->viblfo.delta = voice->viblfo.delta < 0.f ? -delta : delta;
}

/* The envelope and the vibrato of a voice that starts, on a channel that changes them (channelShapes) or for a drum with settings of its own */
static inline int channelShapes(const ChannelState *ch) {
    return ch->attack != 64 || ch->decay != 64 || ch->release != 64 || ch->vibratoRate != 64 || ch->vibratoDelay != 64;
}
static void channelShapeVoice(struct tsf_voice *voice, const ChannelState *ch, const uint8_t *drum) {
    int attack = ch->attack + drumShift(drum, DP_ATTACK), decay = ch->decay + drumShift(drum, DP_DECAY);
    attack = attack < 0 ? 0 : attack > 127 ? 127 : attack;
    decay = decay < 0 ? 0 : decay > 127 ? 127 : decay;
    if (attack != 64 || decay != 64) {
        if (attack > 64) { /* most sounds have next to none, so it is made longer from 10 ms on */
            voice->ampParams.attack = fmaxf(voice->ampParams.attack, 0.01f) * TSF_POWF(2.f, (attack - 64) / 12.f);
        } else {
            voice->ampParams.attack *= envelopeTimes(attack);
        }
        voice->ampParams.decay *= envelopeTimes(decay);
        tsf_voice_envelope_nextsegment(&voice->ampenv, TSF_SEGMENT_NONE, RATE); /* again, with these */
    }
    if (ch->release != 64) {
        voice->ampParams.release = channelRelease(ch, voice->region);
    }
    if (ch->vibratoRate != 64) {
        channelVibratoRate(voice, ch);
    }
    if (ch->vibratoDelay != 64) {
        int after = ch->vibratoDelay - 64;
        voice->viblfo.samplesUntil = after < 0 ? (int)(voice->viblfo.samplesUntil * (ch->vibratoDelay / 64.f)) : voice->viblfo.samplesUntil + after * (RATE / 64);
    }
}

static int resolvePresetForChannel(int channelIdx, ChannelState *ch) {
    ch->drumMap = (uint8_t)channel_drum_map(audioEngine.master[MP_SYSTEM], ch->params, ch->programMsb, channelIdx);
    if (!audioEngine.soundFont || audioEngine.numPresets <= 0) {
        return 0;
    }
    if (ch->drumMap) {
        if (!audioEngine.hasDrumKit) {
            return -1;
        }
        int idx = tsf_get_presetindex(audioEngine.soundFont, 128, ch->program);
        if (idx < 0) {
            idx = tsf_get_presetindex(audioEngine.soundFont, 128, 0);
        }
        if (idx < 0) {
            for (int i = 0; i < audioEngine.numPresets; i++) {
                if (audioEngine.soundFont->presets[i].bank == 128) {
                    idx = i;
                    break;
                }
            }
        }
        return (idx >= 0 && idx < audioEngine.numPresets) ? idx : -1;
    }

    /* The MSB is the bank, as in GS. Only fonts that number their banks with both bytes have some above 128. */
    int idx = -1, both = ch->programMsb << 7 | ch->programLsb;
    if (both > 128) {
        idx = tsf_get_presetindex(audioEngine.soundFont, both, ch->program);
    }
    if (idx < 0) {
        idx = tsf_get_presetindex(audioEngine.soundFont, ch->programMsb, ch->program);
    }
    if (idx < 0) {
        idx = tsf_get_presetindex(audioEngine.soundFont, 0, ch->program);
    }
    if (idx < 0) {
        idx = tsf_get_presetindex(audioEngine.soundFont, 0, 0);
    }
    if (idx < 0) {
        idx = 0;
    }
    return idx < audioEngine.numPresets ? idx : 0;
}

/* CC121 (MIDI RP-015): volume, pan, program, effects, sound and tuning stay */
static void channelResetControllers(int channelIdx) {
    ChannelState *ch = &audioEngine.channels[channelIdx];
    ch->expression = 16383;
    ch->pitchWheel = 8192;
    ch->modWheel = 0;
    ch->pressure = ch->keyPressure = 0;
    memset(audioEngine.keyPressure[channelIdx], 0, sizeof audioEngine.keyPressure[channelIdx]);
    ch->sustain = ch->sostenuto = ch->soft = ch->portamento = ch->legato = 0;
    ch->glideFrom = 255;
    ch->param = (ParamNumber){ 0 };
    channelRecomputeGain(ch);
    channelRecomputePitch(ch);
}

static void channelReset(int channelIdx) {
    ChannelState *ch = &audioEngine.channels[channelIdx];
    memset(ch, 0, sizeof *ch);
    ch->volume = MIDI_DEFAULT_VOLUME << 7;
    ch->pan = ch->balance = 8192;
    ch->cutoff = ch->resonance = ch->attack = ch->decay = ch->release = 64;
    ch->vibratoRate = ch->vibratoDepth = ch->vibratoDelay = 64;
    memcpy(ch->params, paramUsual, sizeof ch->params);
    ch->presetIndex = resolvePresetForChannel(channelIdx, ch);
    channelResetControllers(channelIdx);
    channelRecomputePan(ch);
}

static void masterSet(int which, int value) {
    audioEngine.master[which] = (uint16_t)value;
    effects.reverbLevel = audioEngine.master[MP_REVERB_LEVEL] / 64.f;
    effects.reverbTime = audioEngine.master[MP_REVERB_TIME] == 64 ? 1.f : expf((audioEngine.master[MP_REVERB_TIME] - 64) * 0.025f);
    effects.chorusLevel = audioEngine.master[MP_CHORUS_LEVEL] / 64.f;
    effects.chorusRate = audioEngine.master[MP_CHORUS_RATE] / 3.f;
    effects.chorusDepth = audioEngine.master[MP_CHORUS_DEPTH] / 19.f;
}

static void resetAllChannels(int system) {
    memcpy(audioEngine.master, masterUsual, sizeof audioEngine.master);
    masterSet(MP_SYSTEM, system);
    memset(&audioEngine.drums, 255, sizeof audioEngine.drums);
    memset(audioEngine.drumSet, 0, sizeof audioEngine.drumSet);
    for (int ch = 0; ch < 16; ch++) {
        channelReset(ch);
    }
    audioEngine.dirtyChannelMask = 0;
}

static void clearAllChannelDirtyFlags(void) {
    for (int ch = 0; ch < 16; ch++) {
        ChannelState *c = &audioEngine.channels[ch];
        c->dirtySends = c->dirtyGain = c->dirtyPan = c->dirtyPitch = c->dirtyFilter = c->dirtyVibrato = c->dirtyRelease = 0;
        c->dirtySustain = c->dirtySostenuto = 0;
        c->allNotesOff = c->allSoundOff = c->sostenutoLatch = 0;
    }
    audioEngine.dirtyChannelMask = 0;
}

/* Tells the sounding notes of a channel, by one of its dirty flags. live = 0: only the state is followed (seeking). */
static void channelChanged(int channelIdx, int *flag, int live) {
    if (live) {
        *flag = 1;
        audioEngine.dirtyChannelMask |= (1 << channelIdx);
    }
}

static void channelSetByte(int channelIdx, uint8_t *field, int val, int *flag, int live) {
    if (*field != (uint8_t)val) {
        *field = (uint8_t)val;
        channelChanged(channelIdx, flag, live);
    }
}

static void channelSetWord(int channelIdx, uint16_t *field, uint16_t val, int *flag, int live) {
    if (*field != val) {
        *field = val;
        channelChanged(channelIdx, flag, live);
    }
}

static void applyChannelEvent(const MidiEvent *ev, int live);

/* CC64 and CC69: held down by one of them */
static void channelPedal(ChannelState *ch, int channelIdx, int bit, int val, int live) {
    uint8_t now = (uint8_t)(val >= 64 ? ch->sustain | bit : ch->sustain & ~bit);
    if (ch->sustain && !now) {
        channelChanged(channelIdx, &ch->dirtySustain, live);
    }
    ch->sustain = now;
}

static void applyChannelCC(ChannelState *ch, int channelIdx, int cc, int val, int live) {
    switch (cc) {
    case 0:
        ch->bankMsb = (uint8_t)val;
        break;
    case 32:
        ch->bankLsb = (uint8_t)val;
        break;
    case 1:
        channelSetWord(channelIdx, &ch->modWheel, (uint16_t)(val << 7), &ch->dirtyVibrato, live);
        break;
    case 33:
        channelSetWord(channelIdx, &ch->modWheel, (uint16_t)((ch->modWheel & 0x3F80) | val), &ch->dirtyVibrato, live);
        break;
    case 5:
        ch->portamentoTime = (uint16_t)(val << 7);
        break;
    case 37:
        ch->portamentoTime = (uint16_t)((ch->portamentoTime & 0x3F80) | val);
        break;
    case 65:
        ch->portamento = val >= 64;
        break;
    case 84:
        ch->glideFrom = (uint8_t)val;
        break;
    case 67:
        ch->soft = val >= 64;
        break;
    case 68:
        ch->legato = val >= 64;
        break;
    case 8:
        channelSetWord(channelIdx, &ch->balance, (uint16_t)(val == 127 ? 16383 : val << 7), &ch->dirtyPan, live);
        break;
    case 7:
        channelSetWord(channelIdx, &ch->volume, (uint16_t)(val << 7), &ch->dirtyGain, live);
        break;
    case 39:
        channelSetWord(channelIdx, &ch->volume, (uint16_t)((ch->volume & 0x3F80) | val), &ch->dirtyGain, live);
        break;
    case 11:
        channelSetWord(channelIdx, &ch->expression, (uint16_t)(val << 7), &ch->dirtyGain, live);
        break;
    case 43:
        channelSetWord(channelIdx, &ch->expression, (uint16_t)((ch->expression & 0x3F80) | val), &ch->dirtyGain, live);
        break;
    case 10:
        channelSetWord(channelIdx, &ch->pan, (uint16_t)(val == 127 ? 16383 : val << 7), &ch->dirtyPan, live);
        break;
    case 42:
        channelSetWord(channelIdx, &ch->pan, (uint16_t)((ch->pan & 0x3F80) | val), &ch->dirtyPan, live);
        break;
    case 91:
        channelSetByte(channelIdx, &ch->reverb, val, &ch->dirtySends, live);
        break;
    case 93:
        channelSetByte(channelIdx, &ch->chorus, val, &ch->dirtySends, live);
        break;
    case 98:
    case 99:
    case 100:
    case 101:
        param_select(&ch->param, cc, val);
        break;
    case 6:
    case 38:
    case 96:
    case 97: {
        MidiEvent same;
        if (param_data(&ch->param, ch->params, ch->drumMap, channelIdx, cc, val, &same)) {
            applyChannelEvent(&same, live);
        }
        break;
    }
    case 64:
        channelPedal(ch, channelIdx, 1, val, live);
        break;
    case 69:
        channelPedal(ch, channelIdx, 2, val, live);
        break;
    case 66: {
        uint8_t on = (uint8_t)(val >= 64);
        if (!ch->sostenuto && on && live) {
            ch->sostenutoLatch = 1;
            audioEngine.dirtyChannelMask |= (1 << channelIdx);
        }
        if (ch->sostenuto && !on && live) {
            ch->dirtySostenuto = 1;
            audioEngine.dirtyChannelMask |= (1 << channelIdx);
        }
        ch->sostenuto = on;
        break;
    }
    case 71:
        channelSetByte(channelIdx, &ch->resonance, val, &ch->dirtyFilter, live);
        break;
    case 74:
        channelSetByte(channelIdx, &ch->cutoff, val, &ch->dirtyFilter, live);
        break;
    case 72:
        channelSetByte(channelIdx, &ch->release, val, &ch->dirtyRelease, live);
        break;
    case 73:
        ch->attack = (uint8_t)val;
        break;
    case 75:
        ch->decay = (uint8_t)val;
        break;
    case 76:
        channelSetByte(channelIdx, &ch->vibratoRate, val, &ch->dirtyVibrato, live);
        break;
    case 77:
        channelSetByte(channelIdx, &ch->vibratoDepth, val, &ch->dirtyVibrato, live);
        break;
    case 78:
        ch->vibratoDelay = (uint8_t)val;
        break;
    case 120:
        channelChanged(channelIdx, &ch->allSoundOff, live);
        break;
    case 126: /* mono and poly, both end what sounds, like omni (124 and 125) */
    case 127:
        ch->params[CP_MONO] = cc == 126;
        /* fall through */
    case 123:
    case 124:
    case 125:
        channelChanged(channelIdx, &ch->allNotesOff, live);
        break;
    case 121:
        channelResetControllers(channelIdx);
        if (live) {
            ch->dirtyGain = ch->dirtyPan = ch->dirtyPitch = ch->dirtyFilter = ch->dirtyVibrato = 1;
            ch->dirtySustain = ch->dirtySostenuto = 1;
            audioEngine.dirtyChannelMask |= (1 << channelIdx);
        }
        break;
    }
}

static void applyChannelEvent(const MidiEvent *ev, int live) {
    int chIdx = ev->channel & 15;
    ChannelState *ch = &audioEngine.channels[chIdx];
    switch (ev->type) {
    case MIDI_EV_SYS_RESET:
        resetAllChannels(ev->value);
        for (int k = 0; k < 16 && live; k++) {
            channelChanged(k, &audioEngine.channels[k].allSoundOff, live);
        }
        break;
    case MIDI_EV_PROGRAM: {
        ch->program = (uint8_t)(ev->value & 127);
        ch->programMsb = ch->bankMsb;
        ch->programLsb = ch->bankLsb;
        int drumMap = ch->drumMap;
        ch->presetIndex = resolvePresetForChannel(chIdx, ch);
        if (ch->drumMap != drumMap) { /* the key shift is not for drums */
            channelChanged(chIdx, &ch->dirtyPitch, live);
        }
        break;
    }
    case MIDI_EV_PARAM:
        if (ev->cc < CP_NUM && ch->params[ev->cc] != ev->value) {
            ch->params[ev->cc] = ev->value;
            if (ev->cc == CP_DRUMS) {
                ch->presetIndex = resolvePresetForChannel(chIdx, ch);
            }
            if (ev->cc != CP_MONO) {
                channelChanged(chIdx, ev->cc == CP_MOD_RANGE ? &ch->dirtyVibrato : &ch->dirtyPitch, live);
            }
        }
        break;
    case MIDI_EV_MASTER:
        if (ev->cc < MP_NUM && audioEngine.master[ev->cc] != ev->value) {
            masterSet(ev->cc, ev->value);
            for (int k = 0; k < 16 && (ev->cc == MP_FINE_TUNE || ev->cc == MP_COARSE_TUNE); k++) {
                channelChanged(k, &audioEngine.channels[k].dirtyPitch, live);
            }
        }
        break;
    case MIDI_EV_DRUM: /* for the next notes */
        if (chIdx >= 1 && chIdx <= DRUM_MAPS && ev->value >> 8 < DP_NUM) {
            audioEngine.drums.key[chIdx - 1][ev->cc & 127][ev->value >> 8] = (uint8_t)(ev->value & 127);
            audioEngine.drumSet[chIdx - 1][ev->cc & 127] = 1;
        }
        break;
    case MIDI_EV_PITCH: {
        uint16_t wheel = (uint16_t)(ev->value & 0x3FFF);
        if (ch->pitchWheel != wheel) {
            ch->pitchWheel = wheel;
            channelChanged(chIdx, &ch->dirtyPitch, live);
        }
        break;
    }
    case MIDI_EV_PRESSURE:
        channelSetByte(chIdx, &ch->pressure, ev->value & 127, &ch->dirtyVibrato, live);
        break;
    case MIDI_EV_KEY_PRESSURE:
        if (audioEngine.keyPressure[chIdx][ev->cc & 127] != (ev->value & 127)) {
            audioEngine.keyPressure[chIdx][ev->cc & 127] = (uint8_t)(ev->value & 127);
            static const uint8_t none[128];
            ch->keyPressure = memcmp(audioEngine.keyPressure[chIdx], none, 128) != 0;
            channelChanged(chIdx, &ch->dirtyVibrato, live);
        }
        break;
    case MIDI_EV_CC:
        applyChannelCC(ch, chIdx, ev->cc, ev->value & 127, live);
        break;
    }
}

static int peekNextMidiEvent(void) {
    if (!audioEngine.hasNextMidiEvent) {
        audioEngine.hasNextMidiEvent = eventReaderNextMidi(
            &audioEngine.eventReader,
            audioEngine.song->segments,
            audioEngine.song->numSegments,
            &audioEngine.nextMidiEvent
        );
    }
    return audioEngine.hasNextMidiEvent;
}

/* Drop every event before targetSec unapplied (CC-spam safety), jumping via checkpoints. */
static void skipMidiEventsTo(float targetSec) {
    EventReader seeked = eventReaderSeekBefore(audioEngine.song, targetSec);
    if (seeked.index > audioEngine.eventReader.index) {
        audioEngine.eventReader = seeked;
        audioEngine.hasNextMidiEvent = 0;
    }
    while (peekNextMidiEvent() && audioEngine.nextMidiEvent.time.sec < targetSec) {
        audioEngine.hasNextMidiEvent = 0;
    }
}

/* Volume, expression, the pedals and pitch bends take effect at their own time, not at the start of the block. A channel whose volume moves within the block gets
 * the loudest value of the block as its gain, and tsf_curve brings it down to what it is at each effect chunk. */
static struct {
    float ref[16];         /* that gain */
    double pedalUpSec[16]; /* when a pedal was last let go in this block */
} ccNow;

/* aggressive_convolution: which channels' pitch wheels jitter (go back and forth many times a second, as in noise made with bends). Their stamped
 * notes are bent together on the output, see stamp.h. Sweeps and vibrato don't count. */
#define JITTER_MEMORY 0.1 /* seconds the turns of a wheel are counted over */
#define JITTER_TURNS 8.f
static atomic_int aggressiveConvolution = 1;

/* linear_coalesce: notes that start together are the same wave on top of itself, so merged into one they are as loud as the voices would be:
 * amplitudes add. Off, their powers add, which is quieter: 4 notes are as loud as 2. Notes that hit a voice that already sounds are out of
 * phase with it either way, and add in power. */
static atomic_int linearCoalesce = 0;
static inline float mergeCap(void) { return atomic_load_explicit(&linearCoalesce, memory_order_relaxed) ? GMAX_LINEAR : GMAX; }
static inline float mergeTogether(float a, float b) {
    return atomic_load_explicit(&linearCoalesce, memory_order_relaxed) ? a + b : sqrtf(a * a + b * b);
}
static struct {
    unsigned channels; /* those found to jitter, until the next seek */
    struct { int wheel, way; double sec; float turns; } channel[16];
} jitter;

static void jitterHear(int channelIdx, int wheel, double sec) {
    int way = (wheel > jitter.channel[channelIdx].wheel) - (wheel < jitter.channel[channelIdx].wheel);
    jitter.channel[channelIdx].wheel = wheel;
    if (!way) {
        return;
    }
    if (way == -jitter.channel[channelIdx].way) {
        double since = sec - jitter.channel[channelIdx].sec;
        jitter.channel[channelIdx].turns = jitter.channel[channelIdx].turns * expf((float)(-fmax(since, 0.0) / JITTER_MEMORY)) + 1.f;
        jitter.channel[channelIdx].sec = sec;
        if (jitter.channel[channelIdx].turns >= JITTER_TURNS) {
            jitter.channels |= 1u << channelIdx;
        }
    }
    jitter.channel[channelIdx].way = way;
}

/* The channel's gain at a sample of the block */
static inline float channelGainAt(int channelIdx, int offset) {
    if (!(tsf_curveChannels >> channelIdx & 1)) {
        return audioEngine.channels[channelIdx].gain;
    }
    int chunk = offset / TSF_RENDER_EFFECTSAMPLEBLOCK;
    return ccNow.ref[channelIdx] * tsf_curve[channelIdx][chunk < TSF_CURVE_CHUNKS ? chunk : TSF_CURVE_CHUNKS - 1];
}

/* After a block in which volumes moved: back to the last value, for the voices too */
static void settleChannelCurves(void) {
    for (unsigned left = tsf_curveChannels, c = 0; left; left >>= 1, c++) {
        if (left & 1) {
            ChannelState *ch = &audioEngine.channels[c];
            channelRecomputeGain(ch);
            ch->dirtyGain = 1;
            audioEngine.dirtyChannelMask |= 1 << c;
        }
    }
    tsf_curveChannels = 0;
}

static void applyTimedEvent(const MidiEvent *ev) {
    int reset = ev->type == MIDI_EV_SYS_RESET;
    int cc = ev->type == MIDI_EV_CC ? ev->cc : -1;
    int gainMay = reset || cc == 7 || cc == 11 || cc == 39 || cc == 43 || cc == 121;
    int pedalMay = reset || cc == 64 || cc == 69 || cc == 121;
    /* the wheel, its range and tuning */
    int pitchMay = reset || cc == 121 || cc == 6 || cc == 38 || cc == 96 || cc == 97 || ev->type == MIDI_EV_PITCH || ev->type == MIDI_EV_PARAM;
    if (!gainMay && !pedalMay && !pitchMay) {
        applyChannelEvent(ev, 1);
        return;
    }
    int first = reset ? 0 : ev->channel & 15, last = reset ? 15 : first;
    float before[16], pitchBefore[16];
    uint8_t held[16];
    for (int c = first; c <= last; c++) {
        before[c] = audioEngine.channels[c].gain;
        held[c] = audioEngine.channels[c].sustain;
        if (pitchMay) {
            channelRecomputePitch(&audioEngine.channels[c]);
            pitchBefore[c] = audioEngine.channels[c].pitchSemis;
        }
    }
    applyChannelEvent(ev, 1);
    if (ev->type == MIDI_EV_PITCH && audioEngine.song->held) { /* live input; a file's are read ahead, see stampScanEvents */
        jitterHear(ev->channel & 15, ev->value & 0x3FFF, ev->time.sec);
    }
    double offset = (ev->time.sec - audioEngine.blockStartPos) * RATE / audioEngine.blockSpeed;
    int chunk = offset <= 0.0 ? 0 : (int)(offset / TSF_RENDER_EFFECTSAMPLEBLOCK + 0.5);
    for (int c = first; c <= last; c++) {
        ChannelState *ch = &audioEngine.channels[c];
        if (held[c] && !ch->sustain) {
            ccNow.pedalUpSec[c] = ev->time.sec;
        }
        if (pitchMay) {
            channelRecomputePitch(ch);
            if (ch->pitchSemis != pitchBefore[c]) { /* in semitones until all events are read */
                if (!(tsf_bendChannels >> c & 1)) {
                    tsf_bendChannels |= 1u << c;
                    for (int k = 0; k < TSF_CURVE_CHUNKS; k++) {
                        tsf_bend[c][k] = pitchBefore[c];
                    }
                }
                for (int k = chunk; k < TSF_CURVE_CHUNKS; k++) {
                    tsf_bend[c][k] = ch->pitchSemis;
                }
            }
        }
        if (!gainMay) {
            continue;
        }
        channelRecomputeGain(ch);
        if (ch->gain == before[c]) {
            continue;
        }
        if (!(tsf_curveChannels >> c & 1)) {
            tsf_curveChannels |= 1u << c;
            for (int k = 0; k < TSF_CURVE_CHUNKS; k++) {
                tsf_curve[c][k] = before[c];
            }
        }
        for (int k = chunk; k < TSF_CURVE_CHUNKS; k++) {
            tsf_curve[c][k] = ch->gain;
        }
    }
}

static void applyMidiEventsUpTo(double limitSec) {
    clearAllChannelDirtyFlags();
    settleChannelCurves();
    tsf_bendChannels = 0;
    if (!audioEngine.song || !audioEngine.song->numEvents) {
        return;
    }
    int scanned = 0;
    while (peekNextMidiEvent() && audioEngine.nextMidiEvent.time.sec < limitSec) {
        audioEngine.hasNextMidiEvent = 0;
        applyTimedEvent(&audioEngine.nextMidiEvent);
        if (++scanned >= EV_SCAN_CAP) {
            skipMidiEventsTo((float)limitSec);
            break;
        }
    }

    /* Recompute derived floats once per modified channel. */
    for (int chIdx = 0; chIdx < 16; chIdx++) {
        ChannelState *ch = &audioEngine.channels[chIdx];
        if (ch->dirtyGain) {
            channelRecomputeGain(ch);
        }
        if (ch->dirtyPan) {
            channelRecomputePan(ch);
        }
        if (ch->dirtyPitch) {
            channelRecomputePitch(ch);
        }
        if (tsf_bendChannels >> chIdx & 1) {
            int moves = 0;
            for (int k = 0; k < TSF_CURVE_CHUNKS; k++) {
                moves |= tsf_bend[chIdx][k] != ch->pitchSemis;
                tsf_bend[chIdx][k] = powf(2.f, (tsf_bend[chIdx][k] - ch->pitchSemis) / 12.f);
            }
            if (!moves) {
                tsf_bendChannels &= ~(1u << chIdx);
            }
        }
        if (tsf_curveChannels >> chIdx & 1) {
            float ref = 0.f;
            int moves = 0;
            for (int k = 0; k < TSF_CURVE_CHUNKS; k++) {
                ref = fmaxf(ref, tsf_curve[chIdx][k]);
                moves |= tsf_curve[chIdx][k] != ch->gain;
            }
            if (!moves || ref <= 0.f) { /* changed at the very start of the block */
                tsf_curveChannels &= ~(1u << chIdx);
                continue;
            }
            for (int k = 0; k < TSF_CURVE_CHUNKS; k++) {
                tsf_curve[chIdx][k] /= ref;
            }
            ccNow.ref[chIdx] = ch->gain = ref;
            ch->gainDB = (ref > 1e-6f) ? tsf_gainToDecibels(ref) : -120.f;
        }
    }
}

/* How a voice goes into the mix */
typedef struct {
    float left, right;
    uint16_t sends;
} VoiceMix;

static inline VoiceMix voiceMixOf(const struct tsf_voice *voice) {
    return (VoiceMix){ voice->panFactorLeft, voice->panFactorRight, voice->ampenv.sends };
}

static inline int sameMix(VoiceMix a, VoiceMix b) {
    return a.left == b.left && a.right == b.right && a.sends == b.sends;
}

/* out: the parts of a mix, see TSF_MIX_STRIDE */
static inline void mixMono(const float *mono, float *out, int frames, VoiceMix mix) {
    const float gains[TSF_MIX_PARTS] = { mix.left, mix.right, tsf_send_reverb(mix.sends), tsf_send_chorus(mix.sends) };
    for (int part = 0; part < (mix.sends ? TSF_MIX_PARTS : 2); part++, out += TSF_MIX_STRIDE) {
        for (int i = 0; i < frames; i++) {
            out[i] += mono[i] * gains[part];
        }
    }
}

static void applyChannelGainToVoice(struct tsf_voice *voice, float baseGainDB, const ChannelState *ch) {
    voice->noteGainDB = baseGainDB + ch->gainDB;
    voice->noteGain = (ch->gain > 1e-6f) ? tsf_decibelsToGain(voice->noteGainDB) : 0.f;
}

static void applyChannelPanToVoice(struct tsf_voice *voice, const VoiceTiming *vt, const ChannelState *ch) {
    tsf_pan_factors(vt->basePan + ch->panOffset, &voice->panFactorLeft, &voice->panFactorRight);
    if (ch->balance < 8192) { /* turns down the other side */
        voice->panFactorRight *= ch->balance / 8192.f;
    } else if (ch->balance > 8192) {
        voice->panFactorLeft *= (16383 - ch->balance) / 8191.f;
    }
}

/* Everything a channel may change while a voice stays merged with others (see audio_loops.h), so not the filter. */
static void applyChannelChangesToVoice(struct tsf_voice *voice, const VoiceTiming *vt, const ChannelState *ch) {
    if (ch->dirtyGain) {
        applyChannelGainToVoice(voice, vt->baseGainDB, ch);
    }
    if (ch->dirtyPan) {
        applyChannelPanToVoice(voice, vt, ch);
    }
    if (ch->dirtySends) {
        voice->ampenv.sends = channelSends(ch, voice->region, voice->playingKey);
    }
    if (ch->dirtyPitch) {
        voice->pitchInputTimecents = vt->basePitchTC + channelPitch(ch, voice->playingKey) * 100.0;
        voice->pitchRatio = tsf_timecents2Secsd(voice->pitchInputTimecents) * voice->pitchOutputFactor;
    }
}

/* isNew: the voice has not sounded yet. */
static void applyChannelFilterToVoice(struct tsf_voice *voice, const VoiceTiming *vt, const ChannelState *ch, int isNew) {
    const uint8_t *drum = channelDrum(ch, voice->playingKey);
    int cutoff = ch->cutoff + drumShift(drum, DP_CUTOFF), resonance = ch->resonance + drumShift(drum, DP_RESONANCE);
    if (cutoff == 64 && resonance == 64 && !voice->lowpass.isControlled) {
        return;
    }
    const tsf *sf = audioEngine.soundFont;
    struct tsf_voice_lowpass old = voice->lowpass;
    float qMul = (resonance != 64) ? TSF_POWF(2.f, (64.f - (float)resonance) / 64.f) : 1.f;
    voice->lowpass.QInv = vt->baseFilterQInv * qMul;
    voice->lowpass.isControlled = 1;
    voice->lowpass.controlCents = (short)((cutoff - 64) * 80);

    float fcCents = tsf_voice_cutoff_cents(voice);
    tsf_voice_lowpass_cutoff(&voice->lowpass, fcCents, sf->outSampleRate);
    if (!voice->lowpass.active) {
        voice->lowpass.a0 = voice->lowpass.a1 = voice->lowpass.b1 = voice->lowpass.b2 = 0.f;
    }
    if (!isNew) {
        tsf_voice_lowpass_adapt(&voice->lowpass, &old, tsf_voice_current_sample(sf, voice));
        voice->lpFres = fcCents;
    }
}

#endif /* SHARKSYNTH_AUDIO_MIDI_H */
