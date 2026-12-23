/* audio_midi.h - MIDI channel controller state, preset resolution, and event dispatch. */
#ifndef SHARKSYNTH_AUDIO_MIDI_H
#define SHARKSYNTH_AUDIO_MIDI_H

#include "audio_config.h"

#define MIDI_CC_FULL (127.f * 128.f)
#define MIDI_DEFAULT_VOLUME 100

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
    ch->pitchSemis = (((float)ch->pitchWheel - 8192.f) / 8192.f) * ch->pitchRange + ch->fineTune + ch->coarseTune;
}

/* Depth of the vibrato in cents: the sound's own, and what mod wheel and channel pressure add. */
static float channelVibrato(const ChannelState *ch, const struct tsf_region *rg) {
    return (float)rg->vibLfoToPitch + rg->live[TSF_LIVE_WHEEL] * (ch->modWheel / 128.f) + rg->live[TSF_LIVE_PRESSURE] * (ch->pressure / 128.f);
}

/* What a voice sends to reverb and chorus, for its envelope's sends */
static uint16_t channelSends(const ChannelState *ch, const struct tsf_region *rg) {
    if (!effects.applied) {
        return 0;
    }
    return tsf_sends(0.001f * ((float)rg->reverbSend + rg->live[TSF_LIVE_REVERB] * (ch->reverb / 128.f)),
                     0.001f * ((float)rg->chorusSend + rg->live[TSF_LIVE_CHORUS] * (ch->chorus / 128.f)));
}

static int resolvePresetForChannel(int channelIdx, const ChannelState *ch) {
    if (!audioEngine.soundFont || audioEngine.numPresets <= 0) {
        return 0;
    }
    if (channelIdx == 9) {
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
    int idx = -1, both = ch->bankMsb << 7 | ch->bankLsb;
    if (both > 128) {
        idx = tsf_get_presetindex(audioEngine.soundFont, both, ch->program);
    }
    if (idx < 0) {
        idx = tsf_get_presetindex(audioEngine.soundFont, ch->bankMsb, ch->program);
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

static void channelResetControllers(int channelIdx, int resetPreset) {
    ChannelState *ch = &audioEngine.channels[channelIdx];
    ChannelState before = *ch;

    memset(ch, 0, sizeof *ch);
    ch->volume = MIDI_DEFAULT_VOLUME << 7;
    ch->expression = 16383;
    ch->pan = 8192;
    ch->pitchWheel = 8192;
    ch->rpn = 0xFFFF;
    ch->cutoff = 64;
    ch->resonance = 64;
    ch->pitchRange = 2.f;

    if (!resetPreset) {
        /* "reset all controllers" leaves these alone (MIDI RP-015) */
        ch->program = before.program;
        ch->bankMsb = before.bankMsb;
        ch->bankLsb = before.bankLsb;
        ch->volume = before.volume;
        ch->pan = before.pan;
        ch->reverb = before.reverb;
        ch->chorus = before.chorus;
        ch->cutoff = before.cutoff;
        ch->resonance = before.resonance;
        ch->pitchRange = before.pitchRange;
        ch->fineTune = before.fineTune;
        ch->coarseTune = before.coarseTune;
    }
    channelRecomputeGain(ch);
    channelRecomputePan(ch);
    channelRecomputePitch(ch);
    ch->presetIndex = resolvePresetForChannel(channelIdx, ch);
}

static void resetAllChannels(void) {
    for (int ch = 0; ch < 16; ch++) {
        channelResetControllers(ch, 1);
    }
    audioEngine.dirtyChannelMask = 0;
}

static void clearAllChannelDirtyFlags(void) {
    for (int ch = 0; ch < 16; ch++) {
        ChannelState *c = &audioEngine.channels[ch];
        c->dirtySends = c->dirtyGain = c->dirtyPan = c->dirtyPitch = c->dirtyFilter = c->dirtyVibrato = 0;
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

static void applyRpnDataEntry(ChannelState *ch, int channelIdx, int cc, int val, int live) {
    if (cc == 6) {
        ch->dataEntry = (uint16_t)((ch->dataEntry & 0x7F) | (val << 7));
    } else {
        ch->dataEntry = (uint16_t)((ch->dataEntry & 0x3F80) | val);
    }

    if (ch->rpn == 0) {
        ch->pitchRange = (float)(ch->dataEntry >> 7) + 0.01f * (float)(ch->dataEntry & 0x7F);
        channelChanged(channelIdx, &ch->dirtyPitch, live);
    } else if (ch->rpn == 1) {
        ch->fineTune = ((float)ch->dataEntry - 8192.f) / 8192.f;
        channelChanged(channelIdx, &ch->dirtyPitch, live);
    } else if (ch->rpn == 2 && cc == 6) {
        ch->coarseTune = (float)val - 64.f;
        channelChanged(channelIdx, &ch->dirtyPitch, live);
    }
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
        channelSetByte(channelIdx, &ch->modWheel, val, &ch->dirtyVibrato, live);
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
    case 101:
        ch->rpn = (uint16_t)(((ch->rpn == 0xFFFF ? 0 : ch->rpn) & 0x7F) | (val << 7));
        break;
    case 100:
        ch->rpn = (uint16_t)(((ch->rpn == 0xFFFF ? 0 : ch->rpn) & 0x3F80) | val);
        break;
    case 98:
    case 99:
        ch->rpn = 0xFFFF;
        break;
    case 6:
    case 38:
        applyRpnDataEntry(ch, channelIdx, cc, val, live);
        break;
    case 64: {
        uint8_t on = (uint8_t)(val >= 64);
        if (ch->sustain && !on && live) {
            ch->dirtySustain = 1;
            audioEngine.dirtyChannelMask |= (1 << channelIdx);
        }
        ch->sustain = on;
        break;
    }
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
    case 120:
        channelChanged(channelIdx, &ch->allSoundOff, live);
        break;
    case 123:
        channelChanged(channelIdx, &ch->allNotesOff, live);
        break;
    case 121:
        channelResetControllers(channelIdx, 0);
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
        for (int k = 0; k < 16; k++) {
            channelResetControllers(k, 1);
            if (live) {
                audioEngine.channels[k].allSoundOff = 1;
                audioEngine.dirtyChannelMask |= (1 << k);
            }
        }
        break;
    case MIDI_EV_PROGRAM:
        ch->program = (uint8_t)(ev->value & 127);
        ch->presetIndex = resolvePresetForChannel(chIdx, ch);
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

static void applyMidiEventsUpTo(double limitSec) {
    clearAllChannelDirtyFlags();
    if (!audioEngine.song || !audioEngine.song->numEvents) {
        return;
    }
    int scanned = 0;
    while (peekNextMidiEvent() && audioEngine.nextMidiEvent.time.sec < limitSec) {
        audioEngine.hasNextMidiEvent = 0;
        applyChannelEvent(&audioEngine.nextMidiEvent, 1);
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
        voice->ampenv.sends = channelSends(ch, voice->region);
    }
    if (ch->dirtyPitch) {
        voice->pitchInputTimecents = vt->basePitchTC + ch->pitchSemis * 100.0;
        voice->pitchRatio = tsf_timecents2Secsd(voice->pitchInputTimecents) * voice->pitchOutputFactor;
    }
}

/* isNew: the voice has not sounded yet. */
static void applyChannelFilterToVoice(struct tsf_voice *voice, const VoiceTiming *vt, const ChannelState *ch, int isNew) {
    if (ch->cutoff == 64 && ch->resonance == 64 && !voice->lowpass.isControlled) {
        return;
    }
    const tsf *sf = audioEngine.soundFont;
    struct tsf_voice_lowpass old = voice->lowpass;
    float qMul = (ch->resonance != 64) ? TSF_POWF(2.f, (64.f - (float)ch->resonance) / 64.f) : 1.f;
    voice->lowpass.QInv = vt->baseFilterQInv * qMul;
    voice->lowpass.isControlled = 1;
    voice->lowpass.controlCents = (short)(((int)ch->cutoff - 64) * 80);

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
