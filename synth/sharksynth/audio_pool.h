/* audio_pool.h - SoundFont preset cache, voice slot lifecycle, and voice pool setup. */
#ifndef SHARKSYNTH_AUDIO_POOL_H
#define SHARKSYNTH_AUDIO_POOL_H

#include "audio_config.h"
#include "audio_midi.h"
#include "audio_loops.h"

static struct tsf_bank keyBanks[128]; /* filters shared by the voices of a key in dense passages */

static inline int slotVoiceValid(const VoiceSlot *slot, int idx) {
    return audioEngine.voiceOwner[slot->voiceIndices[idx]] == slot->tag;
}

/* Index of a slot's voice in order to change it, or -1 if the voice is gone. Slots change their voices only through this: a merged voice has to leave
 * its group first. */
static inline int slotVoiceForChange(const VoiceSlot *slot, int idx) {
    if (!slotVoiceValid(slot, idx)) {
        return -1;
    }
    loopLeave(slot->voiceIndices[idx]);
    return slot->voiceIndices[idx];
}

/* After anything that may have started or stopped the voice. */
static inline void syncVoiceOwner(int voiceIdx) {
    const struct tsf_voice *voice = &audioEngine.soundFont->voices[voiceIdx];
    audioEngine.voiceOwner[voiceIdx] = voice->playingPreset != -1 ? voice->playIndex : VOICE_DEAD;
}

static int slotIsAlive(const VoiceSlot *slot) {
    for (int i = 0; i < slot->numVoices; i++) {
        if (slotVoiceValid(slot, i)) {
            return 1;
        }
    }
    return 0;
}

static void slotReleaseAt(VoiceSlot *slot, int blockOffset) {
    if (slot->isReleasing) {
        return;
    }
    slot->isReleasing = 1;
    for (int i = 0; i < slot->numVoices; i++) {
        int vi = slotVoiceForChange(slot, i);
        if (vi >= 0) {
            audioEngine.voiceTiming[vi].stopOffset = blockOffset;
        }
    }
}

static void slotQuickFadeAt(VoiceSlot *slot, int blockOffset, int fadeSamples) {
    slot->isReleasing = 1;
    for (int i = 0; i < slot->numVoices; i++) {
        int vi = slotVoiceForChange(slot, i);
        if (vi < 0) {
            continue;
        }
        VoiceTiming *vt = &audioEngine.voiceTiming[vi];
        if (vt->stopOffset < 0 || blockOffset < vt->stopOffset) {
            vt->stopOffset = blockOffset;
            vt->quickFade = fadeSamples;
        } else if (!vt->quickFade || fadeSamples < vt->quickFade) {
            vt->quickFade = fadeSamples;
        }
    }
}

/* 10 ms fade; a voice that has never rendered a sample is killed immediately. */
static void slotQuickFadeNow(VoiceSlot *slot) {
    slot->isReleasing = 1;
    for (int i = 0; i < slot->numVoices; i++) {
        int vi = slotVoiceForChange(slot, i);
        if (vi < 0) {
            continue;
        }
        if (audioEngine.voiceTiming[vi].fresh) {
            killVoice(vi);
        } else {
            tsf_voice_endquick(audioEngine.soundFont, &audioEngine.soundFont->voices[vi]);
        }
    }
}

static void reclaimKeyVoices(int key) {
    const uint32_t *base = audioEngine.voiceOwner + (size_t)key * audioEngine.voicesPerKey;
    int *active = audioEngine.activeVoiceList[key];
    int count = audioEngine.activeVoiceCount[key];
    int kept = 0;
    for (int i = 0; i < count; i++) {
        int localIdx = active[i];
        if (base[localIdx] != VOICE_DEAD) {
            active[kept++] = localIdx;
        } else {
            audioEngine.freeVoiceStack[key][audioEngine.freeVoiceTop[key]++] = localIdx;
        }
    }
    audioEngine.activeVoiceCount[key] = kept;
}

static void voiceInitFromRegion(struct tsf_voice *voice, int key, int channelIdx, int velocity,
                                float gain, double advanceSamples, unsigned tag,
                                const RegionInfo *info, VoiceTiming *vtOut) {
    tsf *sf = audioEngine.soundFont;
    const ChannelState *ch = &audioEngine.channels[channelIdx & 15];
    struct tsf_region *rg = (struct tsf_region *)info->region;

    float baseGainDB = info->baseGainDB + tsf_gainToDecibels(gain) + tsf_velocity_dB(rg, velocity);

    voice->region = rg;
    voice->playingPreset = info->presetIndex;
    voice->playingKey = key;
    voice->playingChannel = channelIdx & 15;
    voice->playIndex = tag;
    voice->heldSustain = 0;
    voice->fxPos = 0;
    voice->lpFres = TSF_NOT_SOUNDED;
    voice->vibToPitch = channelVibrato(ch, rg, key);
    double basePitchTC = tsf_region_cents(rg, key);
    float basePan = info->pan;
    const uint8_t *drum = channelDrum(ch, key);
    if (drum) {
        float level = drumPart(drum, DP_LEVEL, 100.f / 127.f) * 1.27f;
        baseGainDB += level > 0.f ? 2.f * tsf_gainToDecibels(level) : -120.f;
        basePitchTC += drumShift(drum, DP_COARSE_TUNE) * 100 + drumShift(drum, DP_FINE_TUNE) * (100.0 / 64.0);
        if (drum[DP_PAN] != 255) { /* where it is; the two sides of a stereo sound both move */
            basePan = (fabsf(basePan) < 0.45f ? 0.f : basePan) + drumShift(drum, DP_PAN) / 127.f;
        }
    }
    applyChannelGainToVoice(voice, baseGainDB, ch);

    voice->pitchInputTimecents = basePitchTC + channelPitch(ch, key) * 100.0;
    voice->pitchOutputFactor = info->pitchOutputFactor;
    voice->pitchRatio = tsf_timecents2Secsd(voice->pitchInputTimecents) * info->pitchOutputFactor;
    voice->sourceSamplePosition = rg->offset;
    if (advanceSamples > 0.0) {
        voice->sourceSamplePosition += advanceSamples * voice->pitchRatio;
    }
    voice->loopStart = info->loopStart;
    voice->loopEnd = info->loopEnd;

    tsf_voice_envelope_setup(&voice->ampenv, &rg->ampenv, key, TSF_TRUE, sf->outSampleRate);
    tsf_voice_envelope_setup(&voice->modenv, &rg->modenv, key, TSF_FALSE, sf->outSampleRate);
    voice->ampenv.sends = channelSends(ch, rg, key);
    voice->lowpass = info->lowpass;
    tsf_voice_lfo_setup(&voice->modlfo, rg->delayModLFO, rg->freqModLFO, sf->outSampleRate);
    tsf_voice_lfo_setup(&voice->viblfo, rg->delayVibLFO, rg->freqVibLFO, sf->outSampleRate);
    if (drum || channelShapes(ch)) {
        channelShapeVoice(voice, ch, drum);
    }

    if (vtOut) {
        vtOut->baseGainDB = baseGainDB;
        vtOut->basePan = basePan;
        vtOut->basePitchTC = basePitchTC;
        vtOut->baseFilterCutoff = info->baseFilterCutoff;
        vtOut->baseFilterQInv = info->baseFilterQInv;
        if (ch->panOffset != 0.f || ch->balance != 8192 || basePan != info->pan) {
            applyChannelPanToVoice(voice, vtOut, ch);
        } else {
            voice->panFactorLeft = info->panLeft;
            voice->panFactorRight = info->panRight;
        }
        if (ch->cutoff != 64 || ch->resonance != 64 || drum) {
            applyChannelFilterToVoice(voice, vtOut, ch, 1);
        }
    } else {
        voice->panFactorLeft = info->panLeft;
        voice->panFactorRight = info->panRight;
    }
    syncVoiceOwner((int)(voice - sf->voices));
}

static void newSlotTag(int key, VoiceSlot *slot) {
    slot->tag = ++audioEngine.keyTag[key];
    if (slot->tag == VOICE_DEAD) {
        slot->tag = ++audioEngine.keyTag[key];
    }
    slot->levelBlock = -1;
}

/* A voice of the slot for one region; its index, or -1 if the key has none left */
static int startRegionVoice(int key, VoiceSlot *slot, const RegionInfo *info, int velocity, float gain, int delaySamples, double advanceSamples) {
    if (!audioEngine.freeVoiceTop[key]) {
        return -1;
    }
    int localIdx = audioEngine.freeVoiceStack[key][--audioEngine.freeVoiceTop[key]];
    int voiceIdx = key * audioEngine.voicesPerKey + localIdx;
    audioEngine.activeVoiceList[key][audioEngine.activeVoiceCount[key]++] = localIdx;

    VoiceTiming *vt = &audioEngine.voiceTiming[voiceIdx];
    *vt = (VoiceTiming){
        .startOffset    = delaySamples,
        .stopOffset     = -1,
        .fresh          = 1,
        .scale          = velocityCurve(velocity) * gain,
        .baseFilterCutoff = 13500.f,
        .baseFilterQInv = 1.f,
        .retrigHead     = -1,
        .retrigTail     = -1,
        .lastStartClock = audioEngine.sampleClock + delaySamples
    };
    voiceInitFromRegion(&audioEngine.soundFont->voices[voiceIdx], key, slot->channel, velocity, gain, advanceSamples, slot->tag, info, vt);
    audioEngine.voiceLoop[voiceIdx] = (VoiceLoop){ .group = -1, .group2 = -1, .endSec = slot->endSec, .retryAt = audioEngine.renderSerial };
    slot->voiceIndices[slot->numVoices++] = voiceIdx;
    return voiceIdx;
}

/* ---------- portamento ---------- */
/* Seconds for three octaves, for some values of CC5: what an SC-55 is said to take */
static float glideSeconds(float time) {
    static const struct { float at, sec; } table[] = { { 0, 0.f }, { 1, 0.006f }, { 2, 0.023f }, { 4, 0.05f }, { 8, 0.11f }, { 16, 0.25f }, { 32, 0.5f }, { 64, 2.06f },
                                                       { 80, 4.2f }, { 96, 8.4f }, { 112, 19.5f }, { 120, 40.f }, { 124, 80.f }, { 128, 480.f } };
    int i = 1;
    while (table[i].at < time) {
        i++;
    }
    return table[i - 1].sec + (table[i].sec - table[i - 1].sec) * (time - table[i - 1].at) / (table[i].at - table[i - 1].at);
}

static void glideVoice(int key, const VoiceGlide *g) {
    struct tsf_voice *voice = &audioEngine.soundFont->voices[g->voice];
    voice->pitchInputTimecents = audioEngine.voiceTiming[g->voice].basePitchTC + channelPitch(&audioEngine.channels[voice->playingChannel & 15], key) * 100.0 + g->cents;
    voice->pitchRatio = tsf_timecents2Secsd(voice->pitchInputTimecents) * voice->pitchOutputFactor;
}

/* The voices of a slot that was just started begin at another pitch, glideCents away. They go to theirs in steps of a block, as bends do */
static void startGlide(int key, const VoiceSlot *slot) {
    float cents = audioEngine.glideCents[key], seconds = glideSeconds(audioEngine.channels[slot->channel].portamentoTime / 128.f);
    if (seconds <= 0.f) {
        return;
    }
    float step = 3600.f / seconds * BLOCK / RATE;
    for (int i = 0; i < slot->numVoices; i++) {
        if (audioEngine.numKeyGlides[key] == KEY_GLIDES) { /* the oldest one arrives early */
            VoiceGlide *first = audioEngine.keyGlides[key];
            first->cents = 0.f;
            if (audioEngine.voiceOwner[first->voice] == first->tag) {
                glideVoice(key, first);
            }
            memmove(first, first + 1, --audioEngine.numKeyGlides[key] * sizeof *first);
        }
        VoiceGlide *g = &audioEngine.keyGlides[key][audioEngine.numKeyGlides[key]++];
        *g = (VoiceGlide){ slot->voiceIndices[i], slot->tag, cents, step };
        glideVoice(key, g);
        audioEngine.voiceLoop[g->voice].retryAt = audioEngine.renderSerial + (uint32_t)fminf(fabsf(cents) / step, 1e8f) + 2; /* not merged before it is there */
    }
}

/* Every block, after the changes of the channels */
static void tendGlides(int key) {
    int kept = 0;
    for (int i = 0; i < audioEngine.numKeyGlides[key]; i++) {
        VoiceGlide g = audioEngine.keyGlides[key][i];
        if (audioEngine.voiceOwner[g.voice] != g.tag) {
            continue;
        }
        g.cents = g.cents > 0.f ? fmaxf(g.cents - g.step, 0.f) : fminf(g.cents + g.step, 0.f);
        glideVoice(key, &g);
        if (g.cents != 0.f) {
            audioEngine.keyGlides[key][kept++] = g;
        }
    }
    audioEngine.numKeyGlides[key] = (uint8_t)kept;
}

static int startVoiceSlotOnChannel(int key, int channelIdx, int velocity, float gain,
                                   VoiceSlot *slot, int delaySamples, double advanceSamples) {
    slot->numVoices = 0;
    slot->isReleasing = 0;
    slot->channel = (uint8_t)(channelIdx & 15);
    slot->sustainHeld = 0;
    slot->sostenutoHeld = 0;
    newSlotTag(key, slot);

    if (!audioEngine.soundFont || !audioEngine.presets || audioEngine.numPresets < 1 || !audioEngine.voicesPerKey) {
        return 0;
    }
    int presetIdx = audioEngine.channels[slot->channel].presetIndex;
    if (presetIdx < 0 || presetIdx >= audioEngine.numPresets) {
        return 0;
    }
    if (!audioEngine.freeVoiceTop[key]) {
        reclaimKeyVoices(key);
    }

    const KeyRegionList *kr = &audioEngine.presets[presetIdx].keyRegions[key];
    for (int i = 0; i < kr->count && slot->numVoices < audioEngine.regionsPerSlot; i++) {
        const struct tsf_region *rg = kr->regions[i]->region;
        if (velocity >= rg->lovel && velocity <= rg->hivel && startRegionVoice(key, slot, kr->regions[i], velocity, gain, delaySamples, advanceSamples) < 0) {
            break;
        }
    }
    if (audioEngine.glideCents[key] != 0.f) {
        startGlide(key, slot);
    }
    return slot->numVoices;
}

static void buildRemainEnergyForRegion(PresetCache *cache, int regIdx, const struct tsf_region *rg) {
    unsigned len = rg->end > rg->offset ? rg->end - rg->offset : 0;
    if (len == 0) {
        return;
    }
    unsigned numChunks = len / REMAIN_CHUNK_SAMPLES + 2;
    float *energy = calloc(numChunks + 1, sizeof *energy);
    if (!energy) {
        return;
    }
    for (unsigned c = 0; c < numChunks - 1; c++) {
        double sum = 0.0;
        const short *samples = audioEngine.soundFont->fontSamples + rg->offset + (size_t)c * REMAIN_CHUNK_SAMPLES;
        unsigned count = (len - c * REMAIN_CHUNK_SAMPLES < REMAIN_CHUNK_SAMPLES)
                             ? (len - c * REMAIN_CHUNK_SAMPLES)
                             : REMAIN_CHUNK_SAMPLES;
        for (unsigned i = 0; i < count; i++) {
            sum += (double)samples[i] * samples[i];
        }
        energy[c] = (float)(sum * TSF_SAMPLE_SCALE * TSF_SAMPLE_SCALE);
    }
    for (int c = (int)numChunks - 2; c >= 0; c--) {
        energy[c] += energy[c + 1];
    }
    float total = energy[0] > 0.f ? energy[0] : 1.f;
    for (unsigned c = 0; c < numChunks; c++) {
        energy[c] /= total;
    }
    cache->remainEnergy[regIdx] = energy;
}

static void freePresetCache(void) {
    if (!audioEngine.presets) {
        return;
    }
    for (int p = 0; p < audioEngine.numPresets; p++) {
        PresetCache *cache = &audioEngine.presets[p];
        for (int r = 0; r < cache->numRegions; r++) {
            free(cache->remainEnergy[r]);
        }
        free(cache->remainEnergy);
        free(cache->regionInfos);
        free(cache->keyRegionBuf);
    }
    free(audioEngine.presets);
    audioEngine.presets = NULL;
    audioEngine.numPresets = 0;
    audioEngine.hasDrumKit = 0;
}

static void addExciterHit(int key, int offset, float amount) {
    int count = audioEngine.numExciterHits[key];
    NoteKick *hits = audioEngine.exciterHits[key];
    if (count > 0 && (offset - hits[count - 1].offset < KMIN || count == XMAX)) {
        hits[count - 1].amp += amount;
    } else {
        hits[count] = (NoteKick){ offset, amount };
        audioEngine.numExciterHits[key] = count + 1;
    }
}

static void resetKeyDsp(int key) {
    memset(audioEngine.spreadBuf[key], 0, sizeof audioEngine.spreadBuf[key]);
    audioEngine.spreadIdx[key] = 0;
    audioEngine.keySpread[key] = 0.f;
    audioEngine.keySpreadLP[key] = 0.f;
    audioEngine.transEnv[key] = 0.f;
    audioEngine.transLP[key] = 0.f;
    audioEngine.keyMergedCount[key] = 0;
    audioEngine.numExciterHits[key] = 0;
    audioEngine.keySpreadTarget[key] = 0.f;
}

static int buildPresetCache(tsf *sf, int layers) {
    int maxR = 1;
    if (sf->presetNum <= 0) {
        return maxR;
    }
    audioEngine.presets = calloc((size_t)sf->presetNum, sizeof *audioEngine.presets);
    if (!audioEngine.presets) {
        return maxR;
    }
    audioEngine.numPresets = sf->presetNum;

    size_t totalRegSamples = 0;
    for (int p = 0; p < audioEngine.numPresets; p++) {
        const struct tsf_preset *pr = &sf->presets[p];
        for (int r = 0; r < pr->regionNum; r++) {
            const struct tsf_region *rg = &pr->regions[r];
            if (rg->end > rg->offset && (rg->loop_mode == TSF_LOOPMODE_NONE || rg->loop_start >= rg->loop_end)) {
                totalRegSamples += (size_t)(rg->end - rg->offset);
            }
        }
    }
    int precomputeAll = (totalRegSamples <= (64u << 20));
    static uint8_t keyVelCounts[128][128];

    for (int p = 0; p < audioEngine.numPresets; p++) {
        const struct tsf_preset *pr = &sf->presets[p];
        if (pr->bank == 128) {
            audioEngine.hasDrumKit = 1;
        }
        PresetCache *cache = &audioEngine.presets[p];
        int nr = pr->regionNum;
        cache->numRegions = nr;
        cache->remainEnergy = calloc(nr ? (size_t)nr : 1, sizeof *cache->remainEnergy);
        if (!cache->remainEnergy) {
            cache->numRegions = 0;
        }
        cache->regionInfos = malloc((nr ? (size_t)nr : 1) * sizeof *cache->regionInfos);

        int totalKeyRegEntries = 0;
        memset(keyVelCounts, 0, sizeof keyVelCounts);

        for (int r = 0; r < nr; r++) {
            const struct tsf_region *rg = &pr->regions[r];
            TSF_BOOL doLoop = (rg->loop_mode != TSF_LOOPMODE_NONE && rg->loop_start < rg->loop_end);
            if (cache->regionInfos) {
                RegionInfo *ri = &cache->regionInfos[r];
                ri->region = rg;
                ri->presetIndex = p;
                ri->regionIndex = r;
                ri->isLooped = (uint8_t)(doLoop ? 1 : 0);
                ri->pan = rg->pan;
                tsf_pan_factors(rg->pan, &ri->panLeft, &ri->panRight);
                ri->baseGainDB = sf->globalGainDB + tsf_region_gainDB(rg);
                ri->pitchOutputFactor = rg->sample_rate /
                    (tsf_timecents2Secsd(rg->pitch_keycenter * 100.0) * sf->outSampleRate);
                ri->loopStart = doLoop ? rg->loop_start : 0;
                ri->loopEnd = doLoop ? rg->loop_end : 0;
                ri->baseFilterCutoff = (float)rg->initialFilterFc;
                float fc = (rg->initialFilterFc <= 13500)
                               ? (tsf_cents2Hertz((float)rg->initialFilterFc) / sf->outSampleRate)
                               : 1.0f;
                ri->baseFilterQInv = tsf_region_qinv(rg);
                ri->lowpass.QInv = ri->baseFilterQInv;
                ri->lowpass.z1 = ri->lowpass.z2 = 0.f;
                ri->lowpass.active = (fc < 0.499f);
                ri->lowpass.isControlled = 0;
                ri->lowpass.controlCents = 0;
                if (ri->lowpass.active) {
                    tsf_voice_lowpass_setup(&ri->lowpass, fc);
                } else {
                    ri->lowpass.a0 = ri->lowpass.a1 = ri->lowpass.b1 = ri->lowpass.b2 = 0.f;
                }
            }
            if (!doLoop && cache->remainEnergy && (precomputeAll || p == 0)) {
                buildRemainEnergyForRegion(cache, r, rg);
            }
            for (int k = rg->lokey; k <= rg->hikey && k < 128; k++) {
                cache->keyRegions[k].count++;
                if (!cache->exclusive[k]) {
                    cache->exclusive[k] = (uint8_t)(rg->group == 255 ? 254 : rg->group); /* 255 is mono, see findGlides */
                }
                totalKeyRegEntries++;
                for (int v = rg->lovel; v <= rg->hivel && v < 128; v++) {
                    keyVelCounts[k][v]++;
                }
            }
        }

        int presetMaxR = 1;
        for (int k = 0; k < 128; k++) {
            for (int v = 0; v < 128; v++) {
                if (keyVelCounts[k][v] > presetMaxR) {
                    presetMaxR = keyVelCounts[k][v];
                }
            }
        }
        if (presetMaxR > MAXR) {
            presetMaxR = MAXR;
        }
        cache->maxRegionsPerKeyVel = presetMaxR;
        if (presetMaxR > maxR) {
            maxR = presetMaxR;
        }

        cache->keyRegionBuf = malloc((totalKeyRegEntries ? (size_t)totalKeyRegEntries : 1) * sizeof *cache->keyRegionBuf);
        if (cache->regionInfos && cache->keyRegionBuf) {
            int offset = 0;
            for (int k = 0; k < 128; k++) {
                cache->keyRegions[k].regions = cache->keyRegionBuf + offset;
                offset += cache->keyRegions[k].count;
                cache->keyRegions[k].count = 0;
            }
            for (int r = 0; r < nr; r++) {
                const struct tsf_region *rg = &pr->regions[r];
                for (int k = rg->lokey; k <= rg->hikey && k < 128; k++) {
                    KeyRegionList *list = &cache->keyRegions[k];
                    list->regions[list->count++] = &cache->regionInfos[r];
                }
            }
        } else {
            for (int k = 0; k < 128; k++) {
                cache->keyRegions[k].count = 0;
            }
        }
    }

    /* Cap R gracefully for large multi-preset GM SoundFonts when Voices/key is very high. */
    if (audioEngine.numPresets > 1 && layers * maxR > 1024) {
        int cap = 1024 / layers;
        if (cap < 2) {
            cap = 2;
        }
        if (maxR > cap) {
            maxR = cap;
        }
    }
    return maxR > MAXR ? MAXR : maxR;
}

/* Rebuild the voice pool and multi-preset cache for the current SoundFont and Voices/key. */
static void setupVoicePool(void) {
    for (int i = 0; i < 128; i++) {
        KeyVoiceRing *kr = &audioEngine.keyRings[i];
        kr->count = kr->heapLen = 0;
        kr->heapBlock = -1;
        kr->lastSlotIndex = -1;
        kr->lastStartClock = 0;
        audioEngine.freeVoiceTop[i] = 0;
        audioEngine.activeVoiceCount[i] = 0;
        audioEngine.numKeyGlides[i] = 0;
        resetKeyDsp(i);
    }
    freePresetCache();
    audioEngine.voicesPerKey = 0;

    if (!audioEngine.soundFont) {
        resetAllChannels(SYSTEM_ANY);
        return;
    }

    tsf *sf = audioEngine.soundFont;
    int layers = audioEngine.layers;
    if (layers < 1) layers = 1;
    if (layers > MAXL) layers = MAXL;
    audioEngine.layers = audioEngine.layersNow = layers;

    audioEngine.regionsPerSlot = buildPresetCache(sf, layers);

    int V = layers * audioEngine.regionsPerSlot;
    size_t totalVoices = 128 * (size_t)V;
    /* Aligned, so that the part of a voice read every block stays in two cache lines and its timing in one. */
    alignedFree(sf->voices);
    alignedFree(audioEngine.voiceTiming);
    sf->voices = alignedAlloc(totalVoices * sizeof *sf->voices);
    audioEngine.voiceTiming = alignedAlloc(totalVoices * sizeof *audioEngine.voiceTiming);
    if (audioEngine.voiceTiming) {
        memset(audioEngine.voiceTiming, 0, totalVoices * sizeof *audioEngine.voiceTiming);
    }
    free(audioEngine.voiceLoop);
    audioEngine.voiceLoop = malloc(totalVoices * sizeof *audioEngine.voiceLoop);
    free(audioEngine.voiceOwner);
    audioEngine.voiceOwner = malloc(totalVoices * sizeof *audioEngine.voiceOwner);
    free(audioEngine.freeVoiceBuf);
    audioEngine.freeVoiceBuf = malloc(totalVoices * sizeof *audioEngine.freeVoiceBuf);
    free(audioEngine.activeVoiceBuf);
    audioEngine.activeVoiceBuf = malloc(totalVoices * sizeof *audioEngine.activeVoiceBuf);
    loopFreeAll();
    if (!sf->voices || !audioEngine.voiceTiming || !audioEngine.voiceOwner || !audioEngine.voiceLoop || !audioEngine.freeVoiceBuf || !audioEngine.activeVoiceBuf) {
        sf->voiceNum = 0;
        return;
    }

    sf->voiceNum = (int)totalVoices;
    sf->maxVoiceNum = 0;
    audioEngine.voicesPerKey = V;
    for (size_t i = 0; i < totalVoices; i++) {
        sf->voices[i].playingPreset = -1;
        audioEngine.voiceOwner[i] = VOICE_DEAD;
        audioEngine.voiceLoop[i].group = audioEngine.voiceLoop[i].group2 = -1;
        audioEngine.voiceTiming[i].retrigHead = -1;
        audioEngine.voiceTiming[i].retrigTail = -1;
    }
    memset(audioEngine.tailLen, 0, sizeof audioEngine.tailLen);
    memset(audioEngine.tailMix, 0, sizeof audioEngine.tailMix);

    for (int k = 0; k < 128; k++) {
        audioEngine.freeVoiceStack[k] = audioEngine.freeVoiceBuf + (size_t)k * V;
        audioEngine.activeVoiceList[k] = audioEngine.activeVoiceBuf + (size_t)k * V;
        for (int i = 0; i < V; i++) {
            audioEngine.freeVoiceStack[k][i] = V - 1 - i;
        }
        audioEngine.freeVoiceTop[k] = V;
        audioEngine.activeVoiceCount[k] = 0;
        keyBanks[k].count = 0;
    }

    for (int ch = 0; ch < 16; ch++) {
        audioEngine.channels[ch].presetIndex = resolvePresetForChannel(ch, &audioEngine.channels[ch]);
    }
}

#endif /* SHARKSYNTH_AUDIO_POOL_H */
