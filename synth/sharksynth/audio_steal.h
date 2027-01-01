/* audio_steal.h - Voice stealing min-heap, coalescing, retriggers, and per-block note ingestion. */
#ifndef SHARKSYNTH_AUDIO_STEAL_H
#define SHARKSYNTH_AUDIO_STEAL_H

#include "audio_config.h"
#include "audio_midi.h"
#include "audio_pool.h"

static inline int blockSampleOffset(double sec) {
    double offset = (sec - audioEngine.blockStartPos) * RATE / audioEngine.blockSpeed + 0.5;
    if (offset <= 0.0) {
        return 0;
    }
    if (offset >= audioEngine.blockFrames) {
        return audioEngine.blockFrames - 1;
    }
    return (int)offset;
}

static float regionRemainingEnergy(const struct tsf_voice *voice) {
    if (!audioEngine.presets || voice->playingPreset < 0 || voice->playingPreset >= audioEngine.numPresets) {
        return 1.f;
    }
    const PresetCache *cache = &audioEngine.presets[voice->playingPreset];
    if (!cache->remainEnergy) {
        return 1.f;
    }
    int regIdx = (int)(voice->region - audioEngine.soundFont->presets[voice->playingPreset].regions);
    if (regIdx < 0 || regIdx >= cache->numRegions) {
        return 1.f;
    }
    const struct tsf_region *rg = voice->region;
    if (rg->loop_mode != TSF_LOOPMODE_NONE && rg->loop_start < rg->loop_end) {
        return 1.f;
    }
    const float *energy = cache->remainEnergy[regIdx];
    if (!energy) {
        return 1.f;
    }
    unsigned len = rg->end > rg->offset ? rg->end - rg->offset : 0;
    double pos = voice->sourceSamplePosition - rg->offset;
    if (pos < 0.0) {
        pos = 0.0;
    }
    unsigned chunk = (unsigned)(pos / REMAIN_CHUNK_SAMPLES);
    if (chunk > len / REMAIN_CHUNK_SAMPLES + 1) {
        chunk = len / REMAIN_CHUNK_SAMPLES + 1;
    }
    return energy[chunk];
}

/* Perceptual remaining loudness across all valid regions of a slot. */
static inline void prefetchSlotVoice(const VoiceSlot *slot) {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(&audioEngine.voiceTiming[slot->voiceIndices[0]]);
    const struct tsf_voice *voice = &audioEngine.soundFont->voices[slot->voiceIndices[0]];
    __builtin_prefetch(&voice->sourceSamplePosition);
    __builtin_prefetch(&voice->ampenv);
#else
    (void)slot;
#endif
}

static float computeSlotLevel(VoiceSlot *slot) {
    if (slot->levelBlock == (int)audioEngine.blockSerial) {
        return slot->cachedLevel;
    }
    float best = 0.f;
    for (int i = 0; i < slot->numVoices; i++) {
        if (!slotVoiceValid(slot, i)) {
            continue;
        }
        int vi = slot->voiceIndices[i];
        const struct tsf_voice *voice = &audioEngine.soundFont->voices[vi];
        float env;
        if (audioEngine.voiceTiming[vi].fresh) {
            env = 1.f;
        } else if (!slot->isReleasing && voice->ampenv.segment <= TSF_SEGMENT_ATTACK) {
            env = 1.f;
        } else {
            env = voiceEnvelopeLevel(vi);
        }
        int isLooped = (voice->region->loop_mode != TSF_LOOPMODE_NONE &&
                        voice->region->loop_start < voice->region->loop_end);
        float rem = isLooped ? (slot->isReleasing ? 0.5f : 1.f) : sqrtf(regionRemainingEnergy(voice));
        float level = audioEngine.voiceTiming[vi].scale * env * rem;
        if (level > best) {
            best = level;
        }
    }
    slot->cachedLevel = best;
    slot->levelBlock = (int)audioEngine.blockSerial;
    return best;
}

/* Priority for stealing (lower = stolen first).
 * Voices younger than 20 ms are ranked only by sample-clock facts (startAmp and age)
 * rather than block-boundary envelope samples, keeping fast runs block-size independent. */
static inline float computeSlotPriority(VoiceSlot *slot) {
    long long age = audioEngine.sampleClock + audioEngine.blockFrames - slot->startClock;
    if (age < 0) {
        age = 0;
    }
    float level = (age < 960) ? slot->startAmp : computeSlotLevel(slot);
    if (slot->isReleasing) {
        level *= 0.25f;
    }
    if (audioEngine.channels[slot->channel & 15].gain <= 1e-6f) {
        level *= 1e-3f; /* not heard now */
    }
    return level * (1.f + 1.f / (1.f + (float)age * (1.f / 240.f)));
}

/* Binary min-heap over KeyVoiceRing slots. */
static inline void keyRingSwapHeap(KeyVoiceRing *ring, int a, int b) {
    uint16_t slotA = ring->heap[a];
    uint16_t slotB = ring->heap[b];
    ring->heap[a] = slotB;
    ring->heap[b] = slotA;
    ring->heapPos[slotB] = (uint16_t)a;
    ring->heapPos[slotA] = (uint16_t)b;
}

static void keyRingSiftUp(KeyVoiceRing *ring, int idx) {
    float prio = ring->prio[ring->heap[idx]];
    while (idx > 0) {
        int parent = (idx - 1) >> 1;
        if (ring->prio[ring->heap[parent]] <= prio) {
            break;
        }
        keyRingSwapHeap(ring, idx, parent);
        idx = parent;
    }
}

static void keyRingSiftDown(KeyVoiceRing *ring, int idx) {
    int count = ring->heapLen;
    float prio = ring->prio[ring->heap[idx]];
    for (;;) {
        int child = (idx << 1) + 1;
        if (child >= count) {
            break;
        }
        float childPrio = ring->prio[ring->heap[child]];
        if (child + 1 < count) {
            float rightPrio = ring->prio[ring->heap[child + 1]];
            if (rightPrio < childPrio) {
                childPrio = rightPrio;
                child++;
            }
        }
        if (prio <= childPrio) {
            break;
        }
        keyRingSwapHeap(ring, idx, child);
        idx = child;
    }
}

static void keyRingEnsureHeap(KeyVoiceRing *ring) {
    if (ring->heapBlock == (int)audioEngine.blockSerial && ring->heapLen == ring->count) {
        return;
    }
    ring->heapLen = ring->count;
    ring->heapBlock = (int)audioEngine.blockSerial;
    for (int i = 0; i < ring->count; i++) {
        if (i + 8 < ring->count) {
            prefetchSlotVoice(&ring->slots[i + 8]);
        }
        (void)computeSlotLevel(&ring->slots[i]);
        ring->prio[i] = computeSlotPriority(&ring->slots[i]);
        ring->heap[i] = (uint16_t)i;
        ring->heapPos[i] = (uint16_t)i;
    }
    for (int i = (ring->count >> 1) - 1; i >= 0; i--) {
        keyRingSiftDown(ring, i);
    }
}

static inline void keyRingHeapUpdate(KeyVoiceRing *ring, int slotIdx) {
    if (ring->heapBlock != (int)audioEngine.blockSerial) {
        return;
    }
    int heapIdx = ring->heapPos[slotIdx];
    ring->prio[slotIdx] = computeSlotPriority(&ring->slots[slotIdx]);
    keyRingSiftUp(ring, heapIdx);
    keyRingSiftDown(ring, ring->heapPos[slotIdx]);
}

static inline void keyRingHeapPush(KeyVoiceRing *ring, int slotIdx) {
    if (ring->heapBlock != (int)audioEngine.blockSerial) {
        return;
    }
    int heapIdx = ring->heapLen++;
    ring->prio[slotIdx] = computeSlotPriority(&ring->slots[slotIdx]);
    ring->heap[heapIdx] = (uint16_t)slotIdx;
    ring->heapPos[slotIdx] = (uint16_t)heapIdx;
    keyRingSiftUp(ring, heapIdx);
}

static void keyRingSwapRemove(KeyVoiceRing *ring, int pick) {
    if (ring->heapBlock == (int)audioEngine.blockSerial) {
        int heapIdx = ring->heapPos[pick];
        int lastHeap = --ring->heapLen;
        if (heapIdx < lastHeap) {
            ring->heap[heapIdx] = ring->heap[lastHeap];
            ring->heapPos[ring->heap[heapIdx]] = (uint16_t)heapIdx;
            keyRingSiftUp(ring, heapIdx);
            keyRingSiftDown(ring, ring->heapPos[ring->heap[heapIdx]]);
        }
    }
    int tail = --ring->count;
    if (pick != tail) {
        ring->slots[pick] = ring->slots[tail];
        if (ring->heapBlock == (int)audioEngine.blockSerial) {
            int tailHeapPos = ring->heapPos[tail];
            ring->heap[tailHeapPos] = (uint16_t)pick;
            ring->heapPos[pick] = (uint16_t)tailHeapPos;
            ring->prio[pick] = ring->prio[tail];
        }
        if (ring->lastSlotIndex == tail) {
            ring->lastSlotIndex = pick;
        } else if (ring->lastSlotIndex == pick) {
            ring->lastSlotIndex = ring->count - 1;
        }
    } else if (ring->lastSlotIndex == pick) {
        ring->lastSlotIndex = ring->count - 1;
    }
}

static inline VoiceSlot *newestSlotOnKey(int key) {
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    if (ring->count == 0) {
        return NULL;
    }
    int idx = (ring->lastSlotIndex >= 0 && ring->lastSlotIndex < ring->count)
                  ? ring->lastSlotIndex
                  : ring->count - 1;
    return &ring->slots[idx];
}

/* Queue an exact in-block replacement on voice `voiceIdx` (fuses retriggers closer than RMIN). */
static void queueVoiceRetrig(int key, int voiceIdx, int channelIdx, int offset, int velocity,
                             float gain, double advanceSamples, int fadeSamples,
                             const RegionInfo *info, int preReleaseOffset) {
    VoiceTiming *vt = &audioEngine.voiceTiming[voiceIdx];
    if (vt->stopOffset >= 0 && vt->stopOffset >= offset) {
        vt->stopOffset = -1;
        vt->quickFade = 0;
    }
    if (vt->retrigTail >= 0) {
        PendingRetrig *prev = &audioEngine.retrigs[key][vt->retrigTail];
        int queueFull = (audioEngine.numRetrigs[key] >= RMAX);
        int tooClose = (offset >= prev->offset && offset - prev->offset < RMIN);
        if (queueFull || tooClose) {
            float prevAmp = prev->gain * velocityCurve(prev->velocity);
            float newAmp = gain * velocityCurve(velocity);
            float combined = offset - prev->offset < RMIN ? mergeTogether(prevAmp, newAmp) : sqrtf(prevAmp * prevAmp + newAmp * newAmp);
            if (velocity > prev->velocity) {
                prev->velocity = velocity;
                prev->info = info;
                prev->channel = channelIdx;
            }
            float prevVelCurve = velocityCurve(prev->velocity);
            float newGain = combined / (prevVelCurve > 0.f ? prevVelCurve : 1.f);
            prev->gain = newGain > mergeCap() ? mergeCap() : newGain;
            if (offset > prev->offset && queueFull) {
                prev->offset = offset;
                prev->advanceSamples = advanceSamples;
            }
            audioEngine.keyMergedCount[key]++;
            return;
        }
    } else if (audioEngine.numRetrigs[key] >= RMAX) {
        return;
    }

    int idx = audioEngine.numRetrigs[key]++;
    audioEngine.retrigs[key][idx] = (PendingRetrig){
        .offset           = offset,
        .velocity         = velocity,
        .fadeSamples      = fadeSamples,
        .nextIndex        = -1,
        .channel          = channelIdx,
        .gain             = gain,
        .advanceSamples   = advanceSamples,
        .info             = info,
        .preReleaseOffset = preReleaseOffset
    };
    if (vt->retrigTail >= 0) {
        audioEngine.retrigs[key][vt->retrigTail].nextIndex = idx;
    } else {
        vt->retrigHead = idx;
    }
    vt->retrigTail = idx;
}

/* Proactive overlap reduction: if >= 2 quiet released slots exist, fold the weaker one's RMS energy into the survivor. */
static void fuseQuietReleasedSlots(int key) {
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    if (ring->count < 2) {
        return;
    }
    int minSlots = audioEngine.layers > 4 ? audioEngine.layers / 2 : 4;
    if (ring->count < minSlots) {
        return;
    }

    int first = -1;
    int second = -1;
    for (int i = 0; i < ring->count; i++) {
        VoiceSlot *slot = &ring->slots[i];
        if (i + 8 < ring->count) {
            prefetchSlotVoice(&ring->slots[i + 8]);
        }
        if (!slot->isReleasing) {
            continue;
        }
        int isQuiet = 0;
        for (int j = 0; j < slot->numVoices; j++) {
            if (!slotVoiceValid(slot, j)) {
                continue;
            }
            int vi = slot->voiceIndices[j];
            const struct tsf_voice *voice = &audioEngine.soundFont->voices[vi];
            if (!audioEngine.voiceTiming[vi].fresh &&
                voice->ampenv.segment == TSF_SEGMENT_RELEASE &&
                voiceEnvelopeLevel(vi) < 0.18f) {
                isQuiet = 1;
                break;
            }
        }
        if (!isQuiet) {
            continue;
        }
        if (first < 0) {
            first = i;
        } else {
            second = i;
            break;
        }
    }
    if (first < 0 || second < 0) {
        return;
    }

    VoiceSlot *a = &ring->slots[first];
    VoiceSlot *b = &ring->slots[second];
    float levelA = computeSlotLevel(a);
    float levelB = computeSlotLevel(b);
    if (levelA < levelB) {
        VoiceSlot *tmpSlot = a; a = b; b = tmpSlot;
        int tmpIdx = first; first = second; second = tmpIdx;
        float tmpLvl = levelA; levelA = levelB; levelB = tmpLvl;
    }

    if (levelA > 1e-5f) {
        float ratio = sqrtf(levelA * levelA + levelB * levelB) / levelA;
        if (ratio > 2.f) {
            ratio = 2.f;
        }
        float dGainDB = tsf_gainToDecibels(ratio);
        for (int j = 0; j < a->numVoices; j++) {
            int vi = slotVoiceForChange(a, j);
            if (vi < 0) {
                continue;
            }
            VoiceTiming *vt = &audioEngine.voiceTiming[vi];
            vt->baseGainDB += dGainDB;
            vt->scale *= ratio;
            applyChannelGainToVoice(&audioEngine.soundFont->voices[vi], vt->baseGainDB, &audioEngine.channels[a->channel]);
        }
        a->levelBlock = -1;
        keyRingHeapUpdate(ring, first);
    }
    slotQuickFadeNow(b);
    audioEngine.keyMergedCount[key]++;
}

/* Replace a stolen slot in-place with bounded crossfade tails so voice count never overflows. */
static int replaceSlotInPlace(int key, KeyVoiceRing *ring, int pick, VoiceSlot *victim,
                              int channelIdx, int velocity, NoteEnd end, float gain,
                              int delaySamples, double advanceSamples, long long absClock,
                              const RegionInfo **match, int need, int mergedAdd) {
    int replaced = 0;
    /* Queue the replaced note's own release offset inside the retrigger so a second steal
     * in the same block cannot overwrite its release and leave it sustaining (block-rate buzz). */
    int preReleaseOffset = -1;
    double eventTime = audioEngine.blockStartPos + (double)delaySamples * audioEngine.blockSpeed / RATE;
    if (!victim->isReleasing && victim->endSec <= (float)eventTime &&
        !audioEngine.channels[channelIdx & 15].sustain &&
        !victim->sostenutoHeld && !victim->sustainHeld) {
        preReleaseOffset = blockSampleOffset(victim->endSec);
        if (preReleaseOffset > delaySamples) {
            preReleaseOffset = delaySamples;
        }
    }

    for (int i = 0; i < victim->numVoices; i++) {
        int vi = slotVoiceForChange(victim, i);
        if (vi < 0) {
            continue;
        }
        if (replaced < need) {
            audioEngine.voiceLoop[vi].endSec = end.sec;
            long long gap = absClock - ring->lastStartClock;
            int fade;
            if (gap >= TAIL_MAX / 2) {
                fade = TAIL_MAX;
            } else if (gap * 2 < FADE_MIN) {
                fade = FADE_MIN;
            } else {
                fade = (int)gap * 2;
            }
            queueVoiceRetrig(key, vi, channelIdx, delaySamples, velocity, gain,
                             advanceSamples, fade, match[replaced++], preReleaseOffset);
        } else {
            VoiceTiming *vt = &audioEngine.voiceTiming[vi];
            if (vt->stopOffset < 0 || delaySamples < vt->stopOffset) {
                vt->stopOffset = delaySamples;
                vt->quickFade = FADE_MIN;
            }
        }
    }

    if (replaced == 0) {
        return 0;
    }

    float amp = velocityCurve(velocity) * gain;
    victim->endSec = end.sec;
    victim->order = end.order;
    victim->startAmp = amp;
    victim->cachedLevel = amp;
    victim->levelBlock = (int)audioEngine.blockSerial;
    victim->isReleasing = 0;
    victim->channel = (uint8_t)channelIdx;
    victim->exclusive = audioEngine.presets[match[0]->presetIndex].exclusive[key];
    victim->sustainHeld = 0;
    victim->sostenutoHeld = 0;
    victim->startClock = absClock;
    ring->lastStartClock = absClock;

    ring->lastSlotIndex = pick;
    keyRingHeapUpdate(ring, pick);
    audioEngine.keyMergedCount[key] += 1 + mergedAdd;
    return replaced;
}

/* Start a voice slot for one note at sample offset `delaySamples` (absClock on sample clock). */
static int triggerNoteVoice(int key, int channelIdx, int velocity, NoteEnd end, float gainIn,
                            int delaySamples, double advanceSamples, long long absClock, int mergedAdd) {
    channelIdx &= 15;
    if (!audioEngine.presets || audioEngine.numPresets < 1) {
        return 0;
    }
    int presetIdx = audioEngine.channels[channelIdx].presetIndex;
    if (presetIdx < 0 || presetIdx >= audioEngine.numPresets) {
        return 0;
    }
    /* CC7/CC11 = 0: it may be turned up while the note is held, so it plays, but it takes no one's place */
    int muted = audioEngine.channels[channelIdx].gain <= 1e-6f;
    if (muted && (audioEngine.keyRings[key].count >= audioEngine.layersNow || !audioEngine.freeVoiceTop[key])) {
        reclaimKeyVoices(key);
        if (audioEngine.keyRings[key].count >= audioEngine.layersNow || !audioEngine.freeVoiceTop[key]) {
            return 1; /* not 0, that would strike another note of the key again */
        }
    }

    float velAmp = velocityCurve(velocity);
    float gain = gainIn > 0.f ? gainIn : 1.f;
    if (gain > mergeCap()) {
        gain = mergeCap();
    }

    const KeyRegionList *kr = &audioEngine.presets[presetIdx].keyRegions[key];
    const RegionInfo *match[MAXR];
    int need = 0;
    for (int i = 0; i < kr->count && need < audioEngine.regionsPerSlot; i++) {
        const struct tsf_region *rg = kr->regions[i]->region;
        if (velocity >= rg->lovel && velocity <= rg->hivel) {
            match[need++] = kr->regions[i];
        }
    }
    if (need == 0) {
        return 0;
    }

    if (stampTakeNote(key, channelIdx, velocity, gain, end, delaySamples, advanceSamples, match, need)) {
        return need;
    }

    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    if (audioEngine.freeVoiceTop[key] < need) {
        reclaimKeyVoices(key);
    }

    if (ring->count >= audioEngine.layersNow || audioEngine.freeVoiceTop[key] < need) {
        if (ring->count == 0) {
            return 0;
        }
        if (audioEngine.numRetrigs[key] >= RMAX && audioEngine.freeVoiceTop[key] < need) {
            audioEngine.keyMergedCount[key] += (mergedAdd > 0 ? mergedAdd : 1);
            return 0;
        }

        keyRingEnsureHeap(ring);
        int pick = ring->heap[0];
        VoiceSlot *victim = &ring->slots[pick];

        int validCount = 0;
        for (int i = 0; i < victim->numVoices; i++) {
            if (slotVoiceValid(victim, i)) {
                validCount++;
            }
        }

        if (audioEngine.freeVoiceTop[key] < need || validCount >= need) {
            return replaceSlotInPlace(key, ring, pick, victim, channelIdx, velocity, end, gain,
                                      delaySamples, advanceSamples, absClock, match, need, mergedAdd);
        }
        long long gap = absClock - ring->lastStartClock;
        int fade;
        if (gap >= TAIL_MAX / 8) {
            fade = TAIL_MAX;
        } else if (gap * 8 < FADE_MIN) {
            fade = FADE_MIN;
        } else {
            fade = (int)gap * 8;
        }
        slotQuickFadeAt(victim, delaySamples, fade);
        keyRingSwapRemove(ring, pick);
        audioEngine.keyMergedCount[key] += 1 + mergedAdd;
    }

    VoiceSlot slot = {
        .endSec      = end.sec,
        .order       = end.order,
        .startAmp    = velAmp * gain,
        .cachedLevel = velAmp * gain,
        .levelBlock  = (int)audioEngine.blockSerial,
        .startClock  = absClock,
        .kickBlock   = -1,
        .channel     = (uint8_t)channelIdx,
        .exclusive   = audioEngine.presets[presetIdx].exclusive[key]
    };
    if (!startVoiceSlotOnChannel(key, channelIdx, velocity, gain, &slot, delaySamples, advanceSamples)) {
        return 0;
    }
    if (slot.numVoices > 0) {
        int idx = ring->count++;
        ring->slots[idx] = slot;
        ring->lastSlotIndex = idx;
        ring->lastStartClock = absClock;
        keyRingHeapPush(ring, idx);
    }
    if (mergedAdd > 0) {
        audioEngine.keyMergedCount[key] += mergedAdd;
        addExciterHit(key, delaySamples, velAmp * 0.25f);
    }
    return slot.numVoices;
}

/* The exclusive class of a channel's sound for a key */
static uint8_t exclusiveClass(int channelIdx, int key) {
    int preset = audioEngine.channels[channelIdx].presetIndex;
    return preset >= 0 && preset < audioEngine.numPresets ? audioEngine.presets[preset].exclusive[key] : 0;
}

/* Collects the block's notes with an exclusive class. Before the keys are handled, which happens in parallel. */
static void findExclusiveNotes(void) {
    audioEngine.numCuts = 0;
    for (int key = 0; key < 128; key++) {
        uint8_t classes[16], any = 0;
        for (int ch = 0; ch < 16; ch++) {
            classes[ch] = exclusiveClass(ch, key);
            any |= classes[ch];
        }
        const KeyTrack *track = &audioEngine.song->keys[key];
        uint32_t i = audioEngine.nextNoteIndex[key], end = track->len - i > CUT_SCAN ? i + CUT_SCAN : track->len;
        for (; any && i < end && audioEngine.numCuts < MAX_CUTS; i++) {
            const Note *note = noteCursorAt(&audioNoteCursors[key], track, i);
            if (note->at >= audioEngine.blockNoteLimit) {
                break;
            }
            int ch = noteChannel(note);
            if (classes[ch] && noteVelocity(note) > audioSettings.minVelocity) {
                double offset = ceil(note->at * (double)RATE / audioEngine.blockSpeed);
                audioEngine.cuts[audioEngine.numCuts].clock = audioEngine.sampleClock + (offset > 0.0 ? (long long)offset : 0);
                audioEngine.cuts[audioEngine.numCuts].exclusive = classes[ch];
                audioEngine.cuts[audioEngine.numCuts++].channel = (uint8_t)ch;
            }
        }
    }
}

/* Portamento and mono: these depend on the order of a channel's notes over all keys. Before the keys are handled, after findExclusiveNotes. */
typedef struct { float at; uint8_t key, channel; } OrderedNote;
static int orderedNoteCompare(const void *a, const void *b) {
    const OrderedNote *x = a, *y = b;
    return x->at < y->at ? -1 : x->at > y->at ? 1 : x->key - y->key;
}
static void findGlides(void) {
    static OrderedNote order[MAX_GLIDES];
    int count = 0, watched = 0;
    float newest[16];
    for (int c = 0; c < 16; c++) {
        const ChannelState *ch = &audioEngine.channels[c];
        watched |= (ch->portamento || ch->legato || ch->params[CP_MONO] || ch->glideFrom != 255) << c;
        newest[c] = -1.f;
    }
    audioEngine.numGlides = 0;
    for (int key = 0; key < 128; key++) {
        const KeyTrack *track = &audioEngine.song->keys[key];
        for (uint32_t i = 0; i < track->len; i++) {
            const Note *note = &track->notes[i];
            int c = noteChannel(note);
            if (noteVelocity(note) <= audioSettings.minVelocity) {
                continue;
            }
            if (watched >> c & 1 && count < MAX_GLIDES) {
                order[count++] = (OrderedNote){ note->at, (uint8_t)key, (uint8_t)c };
            } else if (note->at >= newest[c]) {
                newest[c] = note->at;
                audioEngine.lastKey[c] = (uint8_t)(key + 1);
            }
        }
    }
    qsort(order, (size_t)count, sizeof *order, orderedNoteCompare);
    for (int i = 0; i < count; i++) {
        int c = order[i].channel, key = order[i].key;
        ChannelState *ch = &audioEngine.channels[c];
        int from = ch->glideFrom != 255 ? ch->glideFrom : ch->portamento ? audioEngine.lastKey[c] - 1 : -1;
        ch->glideFrom = 255;
        if (from >= 0 && from != key && ch->portamentoTime) {
            audioEngine.glides[audioEngine.numGlides].at = order[i].at;
            audioEngine.glides[audioEngine.numGlides].key = (uint8_t)key;
            audioEngine.glides[audioEngine.numGlides].channel = (uint8_t)c;
            audioEngine.glides[audioEngine.numGlides++].from = (uint8_t)from;
        }
        if ((ch->params[CP_MONO] || ch->legato) && audioEngine.numCuts < MAX_CUTS) {
            double offset = ceil(order[i].at * (double)RATE / audioEngine.blockSpeed);
            audioEngine.cuts[audioEngine.numCuts].clock = audioEngine.sampleClock + (offset > 0.0 ? (long long)offset : 0);
            audioEngine.cuts[audioEngine.numCuts].exclusive = 255;
            audioEngine.cuts[audioEngine.numCuts++].channel = (uint8_t)c;
        }
        audioEngine.lastKey[c] = (uint8_t)(key + 1);
    }
}

/* Cents from the pitch of a note to where it starts, 0: it does not glide */
static float glideOfNote(int key, int channelIdx, double offset) {
    for (int i = 0; i < audioEngine.numGlides; i++) {
        if (audioEngine.glides[i].key == key && audioEngine.glides[i].channel == channelIdx && fabs(audioEngine.glides[i].at * (double)RATE / audioEngine.blockSpeed - offset) < KMIN) {
            return (audioEngine.glides[i].from - key) * 100.f;
        }
    }
    return 0.f;
}

/* Ends the key's sounds that a later note of their exclusive class cuts off in this block. */
static void applyExclusiveNotes(int key) {
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    for (int i = 0; i < ring->count; i++) {
        VoiceSlot *slot = &ring->slots[i];
        int offset = INT32_MAX;
        int mono = INT32_MAX;
        for (int c = 0; c < audioEngine.numCuts; c++) {
            if (audioEngine.cuts[c].exclusive == 255 && audioEngine.cuts[c].channel == slot->channel && audioEngine.cuts[c].clock > slot->startClock) {
                int at = (int)(audioEngine.cuts[c].clock - audioEngine.sampleClock);
                mono = at < mono ? at : mono;
            }
        }
        if (mono != INT32_MAX) {
            slotQuickFadeAt(slot, mono < audioEngine.blockFrames - 1 ? mono : audioEngine.blockFrames - 1, TAIL_MAX);
            continue;
        }
        for (int c = 0; c < audioEngine.numCuts && slot->exclusive; c++) {
            if (audioEngine.cuts[c].exclusive == slot->exclusive && audioEngine.cuts[c].channel == slot->channel && audioEngine.cuts[c].clock > slot->startClock) {
                int at = (int)(audioEngine.cuts[c].clock - audioEngine.sampleClock);
                offset = at < offset ? at : offset;
            }
        }
        if (offset == INT32_MAX) {
            continue;
        }
        if (offset > audioEngine.blockFrames - 1) {
            offset = audioEngine.blockFrames - 1;
        }
        for (int j = 0; j < slot->numVoices; j++) {
            int vi = slotVoiceValid(slot, j) ? slot->voiceIndices[j] : -1;
            if (vi < 0 || audioEngine.soundFont->voices[vi].ampParams.release <= EXCLUSIVE_RELEASE_SEC) {
                continue; /* ends as fast already, maybe because of an earlier cut */
            }
            loopLeave(vi);
            audioEngine.soundFont->voices[vi].ampParams.release = EXCLUSIVE_RELEASE_SEC;
            VoiceTiming *vt = &audioEngine.voiceTiming[vi];
            if (vt->stopOffset < 0 || offset < vt->stopOffset) {
                vt->stopOffset = offset;
            }
        }
        slot->isReleasing = 1;
    }
}

/* Release finished slots at their own end sample (respecting sustain/sostenuto) and drop dead ones. */
static void tendKeySlots(int key, double cutoffSec, int releaseAll) {
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    int kept = 0;
    ring->heapBlock = -1; /* no more notes of this block follow */
    for (int i = 0; i < ring->count; i++) {
        VoiceSlot *slot = &ring->slots[i];
        if (!slot->isReleasing) {
            if (releaseAll) {
                slotReleaseAt(slot, 0);
            } else if (slot->endSec <= cutoffSec) {
                const ChannelState *ch = &audioEngine.channels[slot->channel];
                if (ch->sustain) {
                    slot->sustainHeld = 1;
                } else if (!slot->sostenutoHeld) {
                    slotReleaseAt(slot, blockSampleOffset(slot->endSec));
                }
            }
        }
        if (slotIsAlive(slot)) {
            if (kept != i) {
                ring->slots[kept] = *slot;
            }
            kept++;
        }
    }
    if (kept != ring->count) {
        ring->lastSlotIndex = kept - 1;
    }
    ring->count = kept;
}

/* Apply dirty per-channel CC/pitch/pan/filter/sustain/sostenuto updates to active slots on `key`. */
static void syncKeyChannelStates(int key) {
    if (!audioEngine.dirtyChannelMask || !audioEngine.soundFont || !audioEngine.voicesPerKey) {
        return;
    }
    loopSyncChannels(key);
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    for (int i = 0; i < ring->count; i++) {
        VoiceSlot *slot = &ring->slots[i];
        int chIdx = slot->channel & 15;
        if (!(audioEngine.dirtyChannelMask & (1 << chIdx))) {
            continue;
        }
        const ChannelState *ch = &audioEngine.channels[chIdx];
        if (ch->allSoundOff) {
            slotQuickFadeNow(slot);
            continue;
        }
        if (ch->sostenutoLatch && !slot->isReleasing) {
            slot->sostenutoHeld = 1;
        }
        if (ch->dirtySostenuto) {
            slot->sostenutoHeld = 0;
        }
        if (ch->dirtySustain) {
            slot->sustainHeld = 0;
        }
        /* a pedal let go and pressed again within the block still ends what had ended before */
        int up = ch->dirtySustain && slot->endSec <= ccNow.pedalUpSec[chIdx];
        int shouldRelease = (ch->allNotesOff && !ch->sustain && !slot->sostenutoHeld) ||
                            (((ch->dirtySustain && (up || !ch->sustain)) || (ch->dirtySostenuto && !ch->sustain)) &&
                             slot->endSec <= audioEngine.blockEventLimit && !slot->sostenutoHeld);
        if (!slot->isReleasing && shouldRelease) {
            int at = 0;
            if (ch->dirtySustain && !ch->allNotesOff) { /* when the pedal went up, or the note ended if that was later */
                int upAt = blockSampleOffset(ccNow.pedalUpSec[chIdx]), endAt = blockSampleOffset(slot->endSec);
                at = upAt > endAt ? upAt : endAt;
            }
            slotReleaseAt(slot, at);
            keyRingHeapUpdate(ring, i);
        }
        if (ch->dirtyGain || ch->dirtyPan || ch->dirtySends || ch->dirtyPitch || ch->dirtyFilter || ch->dirtyVibrato || ch->dirtyRelease) {
            for (int j = 0; j < slot->numVoices; j++) {
                if (!slotVoiceValid(slot, j)) {
                    continue;
                }
                int vi = slot->voiceIndices[j];
                struct tsf_voice *voice = &audioEngine.soundFont->voices[vi];
                const VoiceTiming *vt = &audioEngine.voiceTiming[vi];
                applyChannelChangesToVoice(voice, vt, ch); /* loopSyncChannels has done the same to the groups, so merged voices can stay */
                if (ch->dirtyVibrato) {
                    loopLeave(vi);
                    voice->vibToPitch = channelVibrato(ch, voice->region, key);
                    channelVibratoRate(voice, ch);
                }
                if (ch->dirtyRelease && !slot->isReleasing) {
                    voice->ampParams.release = channelRelease(ch, voice->region);
                }
                if (ch->dirtyFilter) {
                    loopLeave(vi);
                    applyChannelFilterToVoice(voice, vt, ch, vt->fresh);
                }
            }
        }
    }
}

static void kickVoiceSlot(int key, VoiceSlot *slot, int offset, float amp) {
    int count = audioEngine.numKicks[key];
    NoteKick *kicks = audioEngine.kicks[key];
    if (slot->kickBlock != (int)audioEngine.blockSerial) {
        slot->kickBlock = (int)audioEngine.blockSerial;
        slot->kickFirst = count;
        slot->kickCount = 0;
    }
    slot->levelBlock = -1;
    if (slot->kickCount > 0 && (offset - kicks[count - 1].offset < KMIN || count == KMAX)) {
        float prev = kicks[count - 1].amp;
        kicks[count - 1].amp = offset - kicks[count - 1].offset < KMIN ? mergeTogether(prev, amp) : sqrtf(prev * prev + amp * amp);
    } else {
        kicks[count] = (NoteKick){ offset, amp };
        audioEngine.numKicks[key] = count + 1;
        slot->kickCount++;
    }
    for (int i = 0; i < slot->numVoices; i++) {
        int vi = slotVoiceForChange(slot, i);
        if (vi >= 0) {
            VoiceTiming *vt = &audioEngine.voiceTiming[vi];
            vt->kickFirst = slot->kickFirst;
            vt->kickCount = slot->kickCount;
        }
    }
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    if (ring->heapBlock == (int)audioEngine.blockSerial) {
        ring->prio[slot - ring->slots] = computeSlotPriority(slot);
    }
    audioEngine.keyMergedCount[key]++;
    addExciterHit(key, offset, amp);
}

/* The end of a note; the next one of its channel and key if it is open */
static inline NoteEnd takeNoteEnd(const Note *note, uint32_t *started) {
    NoteEnd end = { noteEndSec(note, audioEngine.blockStartPos), 0 };
    if (end.sec >= NOTE_OPEN_SEC) {
        end.order = started[noteChannel(note)]++;
    }
    return end;
}

/* A note is merged into the slot, and may end later */
static void slotEndAtLeast(int key, VoiceSlot *slot, int channelIdx, NoteEnd end) {
    if (end.sec > slot->endSec || (end.sec == slot->endSec && slot->channel == channelIdx && (int32_t)(end.order - slot->order) > 0)) {
        slot->endSec = end.sec;
        slot->order = slot->channel == channelIdx ? end.order : audioEngine.openStarted[key][slot->channel] - 1; /* with the newest one of its own channel */
    }
}

static void emitNoteEvent(int key, int channelIdx, int velocity, float gain, NoteEnd end,
                          double offsetFloat, int mergedAdd, int *trigsLeft) {
    channelIdx &= 15;
    if (audioEngine.channels[channelIdx].soft) { /* quieter, and duller where the sound depends on the velocity */
        velocity = (velocity * 13 + 8) / 16;
    }
    audioEngine.glideCents[key] = audioEngine.numGlides ? glideOfNote(key, channelIdx, offsetFloat) : 0.f;
    int offset;
    if (offsetFloat <= 0.0) {
        offset = 0;
    } else if (offsetFloat >= audioEngine.blockFrames) {
        offset = audioEngine.blockFrames - 1;
    } else {
        offset = (int)(offsetFloat + 0.5);
    }
    VoiceSlot *last = newestSlotOnKey(key);
    if (*trigsLeft <= 0 && last && !last->isReleasing && slotIsAlive(last)) {
        slotEndAtLeast(key, last, channelIdx, end);
        kickVoiceSlot(key, last, offset, velocityCurve(velocity) * gain);
        return;
    }

    int delay = offsetFloat <= 0.0 ? 0 : (int)ceil(offsetFloat);
    if (delay > audioEngine.blockFrames - 1) {
        delay = audioEngine.blockFrames - 1;
    }
    double advance = delay - offsetFloat;
    if (advance < 0.0) {
        advance = 0.0;
    }
    (*trigsLeft)--;
    if (!triggerNoteVoice(key, channelIdx, velocity, end, gain, delay, advance,
                          audioEngine.sampleClock + delay, mergedAdd)) {
        last = newestSlotOnKey(key);
        if (last && !last->isReleasing && slotIsAlive(last)) {
            slotEndAtLeast(key, last, channelIdx, end);
            kickVoiceSlot(key, last, offset, velocityCurve(velocity) * gain);
        }
    }
}

static void resetKeyBlockQueues(int key) {
    audioEngine.numKicks[key] = 0;
    audioEngine.numRetrigs[key] = 0;
    audioEngine.keyMergedCount[key] = 0;
    audioEngine.numExciterHits[key] = 0;
}

/* Notes without a known end, see input.h; here it comes. Before the notes of the block, so that the ended ones are the first to be replaced.
 * An end may be the one of a note that was stolen: then nothing ends. */
static void endOpenNotes(int key) {
    const KeyTrack *track = &audioEngine.song->keys[key];
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    StampKey *stamped = &stamps.keys[key];
    for (uint32_t i = 0; i < track->numLate; i++) {
        const LateOff *late = &track->late[i];
        uint32_t ended = audioEngine.openStarted[key][late->channel] - late->left;
        int offset = blockSampleOffset(late->sec);
        long long clock = -1;
        for (int s = 0; s < ring->count; s++) {
            VoiceSlot *slot = &ring->slots[s];
            if (slot->channel == late->channel && slot->endSec >= NOTE_OPEN_SEC && (int32_t)(slot->order - ended) < 0) {
                slot->endSec = late->sec;
                clock = slot->startClock;
            }
        }
        for (int head; (head = stamped->openHead[late->channel]) && (int32_t)(stamped->open[head].order - ended) < 0;) {
            clock = stamped->open[head].clock;
            stampEndOldest(stamped, late->channel, stamps.block * STAMP_N + offset, 0);
        }
        if (clock >= 0) {
            stampNoteEnded(key, late->channel, (float)(audioEngine.sampleClock + offset - clock) / RATE);
        }
    }
}

/* A voice for one region of a note that a stamp has played so far, as if it had played it from the start */
static int adoptStampedVoice(int key, VoiceSlot *slot, const StampOpen *o, float gain) {
    const RegionInfo *info = o->kind->sound->region;
    int voiceIdx = startRegionVoice(key, slot, info, o->velocity, gain, 0, 0.0);
    if (voiceIdx < 0) {
        return 0;
    }
    tsf *sf = audioEngine.soundFont;
    struct tsf_voice *voice = &sf->voices[voiceIdx];
    const struct tsf_region *rg = info->region;
    int age = (int)(audioEngine.sampleClock - o->clock);
    int warm = age < STAMP_WARM ? age : STAMP_WARM + age % STAMP_ENV_STEP; /* the envelopes go by steps from the note's start */
    double before = age - warm - o->fraction * 0.125, cents = tsf_region_cents(rg, key) + o->kind->sound->pitch * 100.0;
    double ratio = tsf_timecents2Secsd(cents) * info->pitchOutputFactor, at = voice->sourceSamplePosition;
    if (rg->modLfoToPitch || rg->vibLfoToPitch || rg->modEnvToPitch) {
        for (int i = 0; i < age - warm; i += STAMP_ENV_STEP) {
            double moved = voice->modlfo.level * (float)rg->modLfoToPitch + voice->viblfo.level * (float)rg->vibLfoToPitch + voice->modenv.level * (float)rg->modEnvToPitch;
            at += (i ? STAMP_ENV_STEP : STAMP_ENV_STEP - o->fraction * 0.125) * tsf_timecents2Secsd(cents + moved) * info->pitchOutputFactor;
            loopAdvanceEnvelope(&voice->modenv, STAMP_ENV_STEP);
            tsf_voice_lfo_process(&voice->modlfo, STAMP_ENV_STEP);
            tsf_voice_lfo_process(&voice->viblfo, STAMP_ENV_STEP);
        }
    } else {
        at += before * ratio;
        loopAdvanceEnvelope(&voice->modenv, age - warm);
        for (int i = 0; i < age - warm && (rg->modLfoToFilterFc || rg->modLfoToVolume); i += STAMP_ENV_STEP) {
            tsf_voice_lfo_process(&voice->modlfo, STAMP_ENV_STEP);
        }
    }
    loopAdvanceEnvelope(&voice->ampenv, age - warm);
    if (at < rg->offset) {
        at = rg->offset;
    }
    if (voice->loopStart < voice->loopEnd && at >= voice->loopEnd + 1.0) {
        at = voice->loopStart + fmod(at - voice->loopStart, voice->loopEnd - voice->loopStart + 1.0);
    }
    if (at >= rg->end || voice->ampenv.segment == TSF_SEGMENT_DONE) {
        killVoice(voiceIdx);
        return 1;
    }
    voice->sourceSamplePosition = at;
    double now = voice->pitchRatio, nowCents = voice->pitchInputTimecents; /* the channel may have a new pitch from this block on */
    voice->pitchRatio = ratio;
    voice->pitchInputTimecents = cents;
    float unheard[STAMP_WARM + STAMP_ENV_STEP];
    if (warm) {
        tsf_voice_render_mono(sf, voice, unheard, warm);
    }
    voice->pitchRatio = now;
    voice->pitchInputTimecents = nowCents;
    audioEngine.voiceTiming[voiceIdx].fresh = 0;
    return 1;
}

/* Live input: stamps can't follow a change of the channel, so its held notes go on as voices, the newest as many as there is room for. They get the
 * loudness of all. A note that gets longer than its stamp goes on as a voice too. Before the channel's changes are applied to the voices of the key. */
static void stampsToVoices(int key) {
    StampKey *k = &stamps.keys[key];
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    int now = stamps.block * STAMP_N;
    for (int c = 0; c < 16 && k->numOpen; c++) {
        const ChannelState *ch = &audioEngine.channels[c];
        int n = k->openCount[c];
        if (!n) {
            continue;
        }
        int changed = audioEngine.dirtyChannelMask >> c & 1;
        int bent = ch->dirtyPitch && !(stamps.warp >> c & 1);
        if (changed && (ch->dirtyGain || ch->dirtyPitch) && !ch->dirtyPan && !ch->dirtySends && !bent && !ch->dirtyFilter && !ch->dirtyVibrato && !ch->dirtyRelease &&
            !ch->dirtySustain && !ch->dirtySostenuto && !ch->allNotesOff && !ch->allSoundOff) {
            changed = k->open[k->openHead[c]].kind->bus == 0; /* notes on a bus follow the volume; the oldest are the ones that may not be */
        }
        if (!changed && stampFollows(ch) && !ch->sustain) {
            n = 0; /* only the ones that are too old, if there are any, and those before them */
            for (int i = k->openHead[c], note = 0; i && now - k->open[i].start > (int)(0.25f * RATE); i = k->open[i].next) { /* the shortest stamps are for 0.25 s */
                const StampOpen *o = &k->open[i];
                note += o->last;
                if (now - o->start > (int)(o->kind->sound->maxSec * RATE)) {
                    n = note + !o->last;
                    stampNoteEnded(key, c, 2.f * (now - o->start) / RATE); /* longer stamps for the next ones */
                }
            }
            if (!n) {
                continue;
            }
        }
        int room = ch->allSoundOff ? 0 : audioEngine.layersNow - ring->count;
        float all = 0.f, kept = 0.f;
        for (int i = k->openHead[c], note = 0; note < n; i = k->open[i].next) {
            const StampOpen *o = &k->open[i];
            float level = o->amp * stampEnvAt(o->kind->sound, now - o->start);
            all += level * level;
            kept += note >= n - room ? level * level : 0.f;
            note += o->last;
        }
        float louder = kept > 0.f ? fminf(sqrtf(all / kept), GMAX) : 1.f;
        for (int note = 0; note < n; note++) {
            int started = 0;
            if (note >= n - room && ring->count < audioEngine.layersNow) {
                const StampOpen *o = &k->open[k->openHead[c]];
                VoiceSlot slot = { .endSec = NOTE_OPEN_SEC, .order = o->order, .startAmp = velocityCurve(o->velocity) * o->gain * louder, .startClock = o->clock, .kickBlock = -1, .channel = (uint8_t)c };
                newSlotTag(key, &slot);
                for (started = 1; started && adoptStampedVoice(key, &slot, o, o->gain * louder) && !o->last; o = &k->open[o->next]) {}
                started = slot.numVoices > 0;
                if (started) {
                    slot.cachedLevel = slot.startAmp;
                    ring->slots[ring->count] = slot;
                    ring->lastSlotIndex = ring->count++;
                    ring->heapBlock = -1;
                }
            }
            stampEndOldest(k, c, now, started ? 1 : STAMP_CUT_FADE);
        }
    }
}

/* The governor, off unless it is switched on: when rendering takes nearly as long as there is time, the keys get by with fewer layers until it is over.
 * What is given up are the least important notes of the fullest keys. After every block, load: part of its time that rendering took */
static atomic_int governorEnabled;
static void layersForLoad(float load) {
    if (!atomic_load_explicit(&governorEnabled, memory_order_relaxed)) {
        audioEngine.layersNow = audioEngine.layers;
        audioEngine.loadLately = 0.f;
        audioEngine.easyBlocks = 0;
        return;
    }
    audioEngine.loadLately += (load - audioEngine.loadLately) * (load > audioEngine.loadLately ? 0.5f : 0.1f);
    float lately = audioEngine.loadLately;
    if (lately > LAYERS_LOAD_MAX) {
        int fullest = 0;
        for (int key = 0; key < 128; key++) {
            fullest = audioEngine.keyRings[key].count > fullest ? audioEngine.keyRings[key].count : fullest;
        }
        float keep = fmaxf(LAYERS_LOAD_AIM / lately, 0.7f);
        int least = audioEngine.layers < LAYERS_LEAST ? audioEngine.layers : LAYERS_LEAST;
        int fewer = (int)((fullest < audioEngine.layersNow ? fullest : audioEngine.layersNow) * keep);
        audioEngine.layersNow = fewer > least ? fewer : least;
        audioEngine.loadLately = lately * keep; /* what it will be like with that */
        audioEngine.easyBlocks = 0;
    } else if (lately > LAYERS_LOAD_EASY) {
        audioEngine.easyBlocks = 0;
    } else if (audioEngine.layersNow < audioEngine.layers && ++audioEngine.easyBlocks > LAYERS_WAIT) {
        int more = audioEngine.layersNow + 1 + audioEngine.layersNow / 64;
        audioEngine.layersNow = more < audioEngine.layers ? more : audioEngine.layers;
    }
}

/* There may be fewer layers than in the last block */
static void keyFitLayers(int key) {
    KeyVoiceRing *ring = &audioEngine.keyRings[key];
    if (ring->count <= audioEngine.layersNow || audioEngine.layersNow == audioEngine.layers) {
        return;
    }
    keyRingEnsureHeap(ring);
    while (ring->count > audioEngine.layersNow) {
        int pick = ring->heap[0];
        slotQuickFadeAt(&ring->slots[pick], 0, TAIL_MAX);
        keyRingSwapRemove(ring, pick);
    }
    ring->heapBlock = -1;
}

/* Walk the notes on `key` that are in the block with bounded absolute-clock bucket coalescing. */
static void advanceKeyNotes(int key) {
    const KeyTrack *keyTrack = &audioEngine.song->keys[key];
    NoteCursor *cursor = &audioNoteCursors[key];
    double limitSec = audioEngine.blockNoteLimit;
    uint32_t i = audioEngine.nextNoteIndex[key];

    resetKeyBlockQueues(key);
    uint32_t started[16];
    memcpy(started, audioEngine.openStarted[key], sizeof started);
    for (uint32_t n = 0; n < keyTrack->len; n++) {
        audioEngine.openStarted[key][noteChannel(&keyTrack->notes[n])] += noteOpen(&keyTrack->notes[n]);
    }
    if (audioEngine.soundFont && audioEngine.voicesPerKey) {
        stampsToVoices(key);
        if (audioEngine.dirtyChannelMask) {
            syncKeyChannelStates(key);
        }
        if (audioEngine.numKeyGlides[key]) {
            tendGlides(key);
        }
        endOpenNotes(key);
        fuseQuietReleasedSlots(key);
        keyFitLayers(key);
    }

    int trigsLeft = MAX_KEY_TRIGS;
    double bucketSec = (double)BUCKET_SAMP * audioEngine.blockSpeed / RATE;

    while (i < keyTrack->len && noteCursorAt(cursor, keyTrack, i)->at < limitSec) {
        const Note *firstNote = noteCursorAt(cursor, keyTrack, i);
        double firstOffset = firstNote->at * (double)RATE / audioEngine.blockSpeed;

        /* Fast path: when the next note is at least KMIN samples away, emit exact onset. */
        if (trigsLeft > 0) {
            const Note *nextNote = (i + 1 < keyTrack->len) ? noteCursorAt(cursor, keyTrack, i + 1) : NULL;
            int farEnough = noteCount(firstNote) == 1 && (!nextNote || nextNote->at >= limitSec ||
                            ((double)nextNote->at - firstNote->at) * RATE / audioEngine.blockSpeed >= KMIN);
            if (farEnough) {
                i++;
                int vel = noteVelocity(firstNote);
                int ch = noteChannel(firstNote);
                NoteEnd end = takeNoteEnd(firstNote, started);
                if (vel <= audioSettings.minVelocity) {
                    continue;
                }
                if (audioEngine.channels[ch].presetIndex < 0) {
                    continue;
                }
                emitNoteEvent(key, ch, vel, 1.f, end, firstOffset, 0, &trigsLeft);
                continue;
            }
        }

        /* Coalescing bucket aligned to the absolute sample clock. */
        long long abs0 = audioEngine.sampleClock + (firstOffset <= 0.0 ? 0 : (long long)firstOffset);
        long long bucketIdx = abs0 / KMIN;
        double bucketEnd = (double)((bucketIdx + 1) * KMIN - audioEngine.sampleClock)
                               * audioEngine.blockSpeed / RATE;
        if (bucketEnd > limitSec) {
            bucketEnd = limitSec;
        }
        if (bucketEnd <= firstNote->at) {
            bucketEnd = firstNote->at + bucketSec * 0.1;
        }

        double sumSq = 0.0;
        const int linear = atomic_load_explicit(&linearCoalesce, memory_order_relaxed);
        double sumAmp[16] = { 0 }, sumAll = 0.0; /* for linear_coalesce */
        int maxVel = 0;
        int maxCh = 0;
        int count = 0;
        int scanned = 0;
        float maxEnd = 0.f;
        double onsetOffset = firstOffset;
        int hasPitched = 0;

        for (; i < keyTrack->len && noteCursorAt(cursor, keyTrack, i)->at < bucketEnd; i++) {
            const Note *note = noteCursorAt(cursor, keyTrack, i);
            int same = noteCount(note);
            scanned++;
            int vel = noteVelocity(note);
            int ch = noteChannel(note);
            float endSec = takeNoteEnd(note, started).sec;
            if (vel <= audioSettings.minVelocity || (audioEngine.channels[ch].presetIndex < 0)) {
                if (scanned >= BUCKET_SCAN_CAP) { i++; break; }
                continue;
            }

            float vn = velocityCurve(vel);
            if (!hasPitched) {
                onsetOffset = note->at * (double)RATE / audioEngine.blockSpeed;
                maxCh = ch;
                hasPitched = 1;
            }
            sumSq += (double)vn * vn * same;
            if (linear) {
                sumAmp[ch] += (double)vn * same;
                sumAll += (double)vn * same;
            }
            if (vel > maxVel) {
                maxVel = vel;
                maxCh = ch;
            }
            if (endSec > maxEnd) {
                maxEnd = endSec;
            }
            count += same;

            if ((linear ? sumAll >= GMAX_LINEAR : sumSq >= GMAX2) || scanned >= BUCKET_SCAN_CAP) {
                uint32_t jumpIdx = findKeyStartIndex(cursor, keyTrack, (float)bucketEnd);
                if (jumpIdx > i + 1) {
                    for (uint32_t k = i + 1; k < jumpIdx; k++) {
                        maxEnd = fmaxf(maxEnd, takeNoteEnd(&keyTrack->notes[k], started).sec);
                    }
                    i = jumpIdx;
                } else {
                    i++;
                }
                break;
            }
        }

        if (hasPitched && maxVel > 0) {
            float maxVelAmp = velocityCurve(maxVel);
            float total = (float)sqrt(sumSq);
            if (linear) { /* channels with the same instrument play the same wave, different ones don't */
                double power = 0.0;
                for (int a = 0; a < 16; a++) {
                    if (sumAmp[a] == 0.0) {
                        continue;
                    }
                    double alike = sumAmp[a];
                    for (int b = a + 1; b < 16; b++) {
                        if (audioEngine.channels[b].presetIndex == audioEngine.channels[a].presetIndex) {
                            alike += sumAmp[b];
                            sumAmp[b] = 0.0;
                        }
                    }
                    power += alike * alike;
                }
                total = (float)sqrt(power);
            }
            float gain = total / maxVelAmp;
            if (gain > mergeCap()) {
                gain = mergeCap();
            }
            emitNoteEvent(key, maxCh, maxVel, gain, (NoteEnd){ maxEnd, started[maxCh] - 1 }, onsetOffset, count > 1 ? count - 1 : 0, &trigsLeft);
        }
    }

    audioEngine.nextNoteIndex[key] = i;
    if (audioEngine.soundFont && audioEngine.voicesPerKey) {
        if (audioEngine.numCuts) {
            applyExclusiveNotes(key);
        }
        tendKeySlots(key, audioEngine.blockEventLimit, 0);
        reclaimKeyVoices(key); /* here rather than in renderAllVoices, so that it runs in parallel too */
        audioEngine.keyReclaimed[key] = 1;
    }
}

/* Works on the job from an already claimed item on; returns the number of items done. */
static int runParallelIngest(int workIdx) {
    int numDone = 0;
    uint64_t ticket;
    for (; workIdx >= 0; workIdx = claimWork(&ticket)) {
        advanceKeyNotes(audioEngine.ingestKeys[workIdx]);
        numDone++;
    }
    return numDone;
}

/* Puts the notes of the block that begins in place. */
static void useNextSlice(void) {
    FeedSlice *slice = audioEngine.slice = audioEngine.nextSlice;
    audioEngine.nextSlice = NULL;
    audioEngine.pos = slice->pos;
    if (audioEngine.eventReader.index < slice->evStart) {
        audioEngine.eventReader.index = slice->evStart;
        audioEngine.hasNextMidiEvent = 0;
    }
    for (int key = 0; key < 128; key++) {
        audioEngine.song->keys[key] = (KeyTrack){
            .notes   = slice->notes + slice->first[key],
            .len     = slice->first[key + 1] - slice->first[key],
            .late    = slice->late + slice->lateFirst[key],
            .numLate = slice->lateFirst[key + 1] - slice->lateFirst[key]
        };
        audioEngine.nextNoteIndex[key] = 0;
    }
}

static void advanceSongBlock(int frames) {
    useNextSlice();
    audioEngine.blockStartPos = audioEngine.pos;
    audioEngine.blockSpeed = audioSettings.speed;
    audioEngine.blockSerial++;

    double endPos = audioEngine.pos + frames * audioEngine.blockSpeed / RATE;
    double eventLimit = audioEngine.blockStartPos + (frames - 1) * audioEngine.blockSpeed / RATE;
    audioEngine.blockEndPos = endPos;
    audioEngine.blockEventLimit = (float)eventLimit;
    audioEngine.blockNoteLimit = (frames - 1) * audioEngine.blockSpeed / RATE;

    applyMidiEventsUpTo(eventLimit);

    audioEngine.numCuts = 0;
    if (audioEngine.soundFont && audioEngine.voicesPerKey) {
        findExclusiveNotes();
        audioEngine.numGlides = 0;
        if (atomic_load_explicit(&input.glides, memory_order_relaxed)) {
            findGlides();
        }
    }

    audioEngine.numIngestKeys = 0;
    int needParallel = 0, sounding = 0, soundingKeys = 0;
    for (int key = 0; key < 128; key++) {
        sounding += audioEngine.activeVoiceCount[key] + stamps.keys[key].sounding;
        soundingKeys += audioEngine.activeVoiceCount[key] > 0 || stamps.keys[key].live;
        const KeyTrack *kt = &audioEngine.song->keys[key];
        uint32_t nextIdx = audioEngine.nextNoteIndex[key];
        int hasEvents = (nextIdx < kt->len && noteCursorAt(&audioNoteCursors[key], kt, nextIdx)->at < audioEngine.blockNoteLimit);
        if (hasEvents) {
            audioEngine.ingestKeys[audioEngine.numIngestKeys++] = key;
            if (nextIdx + 16 < kt->len && noteCursorAt(&audioNoteCursors[key], kt, nextIdx + 16)->at < audioEngine.blockNoteLimit) {
                needParallel = 1;
            }
        } else {
            resetKeyBlockQueues(key);
            if (audioEngine.soundFont && audioEngine.voicesPerKey && (audioEngine.keyRings[key].count > 0 || stamps.keys[key].numOpen)) {
                audioEngine.ingestKeys[audioEngine.numIngestKeys++] = key;
            }
        }
    }

    if (audioEngine.soundFont && audioEngine.voicesPerKey) {
        stampBeginBlock(frames);
    }
    if (audioEngine.soundFont && audioEngine.voicesPerKey && sounding >= INGEST_PAR_VOICES && soundingKeys >= SPLIT_KEYS_BELOW) {
        for (int i = 0; i < audioEngine.numIngestKeys; i++) {
            audioEngine.keyNotesPending[audioEngine.ingestKeys[i]] = 1;
        }
    } else if (audioEngine.numIngestKeys > 0) {
        if (audioEngine.numWorkers > 0 && needParallel && audioEngine.numIngestKeys >= 4) {
            publishWork(WORK_INGEST, audioEngine.numIngestKeys, audioEngine.numWorkers);
            uint64_t ticket;
            int numDone = runParallelIngest(claimWork(&ticket));
            if (!reportWork(ticket, numDone)) {
                SDL_SemWait(audioEngine.workerDone);
            }
        } else {
            for (int i = 0; i < audioEngine.numIngestKeys; i++) {
                advanceKeyNotes(audioEngine.ingestKeys[i]);
            }
        }

    }

    audioEngine.pos = endPos;
    /* what is before the reader is not read again (the one of the stamps is ahead) */
    atomic_store_explicit(&input.evConsumed, audioEngine.eventReader.index, memory_order_release);
}

#ifdef SYNTH_LIVE
/* See live.h. Between two blocks */
static void inputRebase(float sec) {
    for (int key = 0; key < 128; key++) {
        KeyVoiceRing *ring = &audioEngine.keyRings[key];
        for (int i = 0; i < ring->count; i++) {
            if (ring->slots[i].endSec < NOTE_OPEN_SEC) {
                ring->slots[i].endSec -= sec;
            }
        }
    }
    for (size_t i = 0; audioEngine.voiceLoop && i < 128 * (size_t)audioEngine.voicesPerKey; i++) {
        if (audioEngine.voiceLoop[i].endSec < NOTE_OPEN_SEC) {
            audioEngine.voiceLoop[i].endSec -= sec;
        }
    }
}
#endif

#endif /* SHARKSYNTH_AUDIO_STEAL_H */
