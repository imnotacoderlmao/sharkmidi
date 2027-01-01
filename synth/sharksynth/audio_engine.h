/* audio_engine.h - the audio.h of APlusMidiPlayer, for sharkmidi: engine umbrella, command queue, ring buffer.
 *
 * Architecture:
 *   feeder thread (feed.h)  -->  engine thread and its workers  -->  lock-free ring (16384 frames)  -->  device callback (copy only)
 *
 * Key properties:
 *   - All synthesis runs on the audio thread and its parallel workers; the UI sends commands
 *     over a small mutex-protected queue so it never stalls on a busy render block.
 *   - Each MIDI key owns a disjoint range of SoundFont voices, allowing lock-free parallel
 *     note ingestion and voice rendering across worker threads.
 *   - High-NPS safety uses absolute-sample-clock bucket coalescing with bounded scanning.
 *   - Merged/kicked notes drive a per-key transient exciter and mid/side Haas decorrelator.
 *   - Output passes through subsonic.h, spikes.h (if switched on), a four band compressor (compressor.h) and a 1.3 ms lookahead peak limiter (limiter.h).
 */
#ifndef SHARKSYNTH_AUDIO_H
#define SHARKSYNTH_AUDIO_H

#if defined(__linux__)
#include <sched.h>
#endif
#include "../../playback/timer.h"
#include "audio_config.h"
#include "effects.h"
#include "audio_midi.h"
#include "audio_pool.h"
#include "stamp.h"
#include "audio_steal.h"
#include "audio_render.h"

/* ---------- song position ---------- */
static void flushOutputRing(void) {
    atomic_store(&audioEngine.flushPos, atomic_load(&audioEngine.writePos));
    atomic_fetch_add(&audioEngine.flushGen, 1);
    audioEngine.primed = 0;
    audioEngine.playBlocks = 0;
}

static void seekAudioTo(int64_t tick, double sec, unsigned epoch) {
    audioEngine.pos = sec;
    audioEngine.epoch = epoch;
    stampStop();
    memset(&jitter, 0, sizeof jitter);
    resetAllChannels(SYSTEM_ANY);
    audioEngine.masterNow[0] = -1.f;
    memset(audioEngine.lastKey, 0, sizeof audioEngine.lastKey);
    audioEngine.hasNextMidiEvent = 0;
    audioEngine.feedGen = feedRequest(tick);
    if (audioEngine.nextSlice) {
        feedGive(audioEngine.nextSlice);
        audioEngine.nextSlice = NULL;
    }
    for (int key = 0; key < 128; key++) {
        audioEngine.numKicks[key] = 0;
        audioEngine.numRetrigs[key] = 0;
        resetKeyDsp(key);
        if (audioEngine.soundFont && audioEngine.voicesPerKey) {
            tendKeySlots(key, 0.0, 1);
        }
    }
    memset(audioEngine.openStarted, 0, sizeof audioEngine.openStarted);
    memset(audioEngine.tailLen, 0, sizeof audioEngine.tailLen);
    memset(audioEngine.tailMix, 0, sizeof audioEngine.tailMix);
    flushOutputRing();
}

/* ---------- commands of other threads ---------- */
static void executeAudioCommand(const AudioCommand *cmd) {
    switch (cmd->type) {
    case AUDIO_CMD_SEEK:
        seekAudioTo(cmd->tick, cmd->argD, (unsigned)cmd->argA);
        break;
    case AUDIO_CMD_PLAY:
        if (cmd->argA && !audioEngine.playing && atomic_load(&audioEngine.writePos) == atomic_load(&audioEngine.readPos)) {
            flushOutputRing(); /* nothing was rendered for a while: a new start too */
        }
        audioEngine.playing = cmd->argA;
        break;
    case AUDIO_CMD_SF: {
        stampReset();
        tsf *oldSf = audioEngine.soundFont;
        audioEngine.soundFont = cmd->ptr;
        if (oldSf) {
            alignedFree(oldSf->voices); /* from setupVoicePool, so not for tsf_close */
            oldSf->voices = NULL;
            tsf_close(oldSf);
        }
        setupVoicePool();
        break;
    }
    case AUDIO_CMD_POOL:
        stampReset();
        audioEngine.layers = cmd->argA;
        setupVoicePool();
        break;
    }
    if (cmd->ack) {
        SDL_SemPost(cmd->ack);
    }
}

static void postAudioCommand(AudioCommand cmd, int waitForAck) {
    if (waitForAck) {
        cmd.ack = SDL_CreateSemaphore(0);
    }
    for (;;) {
        SDL_LockMutex(audioEngine.cmdMutex);
        int room = audioEngine.cmdCount < 256;
        if (room) {
            audioEngine.cmdQueue[audioEngine.cmdCount++] = cmd;
        }
        SDL_UnlockMutex(audioEngine.cmdMutex);
        SDL_SemPost(audioEngine.needRenderSem);
        if (room) {
            break;
        }
        os_sleep_ms(1);
    }
    if (waitForAck) {
        SDL_SemWait(cmd.ack);
        SDL_DestroySemaphore(cmd.ack);
    }
}

static void processPendingAudioCommands(void) {
    AudioCommand local[256];
    SDL_LockMutex(audioEngine.cmdMutex);
    int count = audioEngine.cmdCount;
    memcpy(local, audioEngine.cmdQueue, (size_t)count * sizeof(AudioCommand));
    audioEngine.cmdCount = 0;
    SDL_UnlockMutex(audioEngine.cmdMutex);

    for (int i = 0; i < count; i++) {
        executeAudioCommand(&local[i]);
    }
}

/* ---------- ring buffer & engine thread ---------- */
static void pullAudioFromRing(float *dst, int frames) {
    unsigned gen = atomic_load(&audioEngine.flushGen);
    if (gen != audioEngine.cbFlushGen) {
        audioEngine.cbFlushGen = gen;
        unsigned flushP = atomic_load(&audioEngine.flushPos);
        if ((int)(flushP - audioEngine.localReadPos) > 0) {
            audioEngine.localReadPos = flushP;
        }
        audioEngine.cbHold = 8;
    }

    unsigned wr = atomic_load_explicit(&audioEngine.writePos, memory_order_acquire);
    unsigned avail = wr - audioEngine.localReadPos;
    int take = avail < (unsigned)frames ? (int)avail : frames;
    /* a new start: with the first block alone the next one could come too late, and leave a hole right after it */
    int holding = audioEngine.cbHold > 0 && avail < (unsigned)frames + BLOCK && avail < IDLE_TARGET;
    if (holding) {
        audioEngine.cbHold--;
        take = 0;
    } else if (avail > 0) {
        audioEngine.cbHold = 0;
    }

    for (int done = 0; done < take;) {
        unsigned ringIdx = (audioEngine.localReadPos + done) & (RINGF - 1);
        int chunk = take - done;
        if (chunk > (int)(RINGF - ringIdx)) {
            chunk = (int)(RINGF - ringIdx);
        }
        memcpy(dst + done * 2, audioEngine.ring + ringIdx * 2, (size_t)chunk * 8);
        done += chunk;
    }

    if (take < frames) {
        memset(dst + take * 2, 0, (size_t)(frames - take) * 8);
        if (!holding && (audioEngine.localReadPos != 0 || wr != 0)) {
            atomic_fetch_add(&audioEngine.underruns, 1);
        }
    }
    if (take > 0) {
        unsigned first = audioEngine.localReadPos;
        const PositionStamp *stamp = &audioEngine.stamps[(first / GRAIN) % NSTAMP];
        unsigned seq = atomic_load_explicit(&audioEngine.heardSeq, memory_order_relaxed);
        atomic_store_explicit(&audioEngine.heardSeq, seq + 1, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
        atomic_store_explicit(&audioEngine.heardPos, stamp->pos + (double)(first % GRAIN) * stamp->speed / RATE, memory_order_relaxed);
        atomic_store_explicit(&audioEngine.heardTime, get_time() + audioEngine.outputLatency, memory_order_relaxed);
        atomic_store_explicit(&audioEngine.heardMoving, stamp->speed > 0.f, memory_order_relaxed);
        atomic_store_explicit(&audioEngine.heardEpoch, stamp->epoch, memory_order_relaxed);
        atomic_store_explicit(&audioEngine.heardSeq, seq + 2, memory_order_release);
    }

    audioEngine.localReadPos += (unsigned)take;
    atomic_store_explicit(&audioEngine.readPos, audioEngine.localReadPos, memory_order_release);
    SDL_SemPost(audioEngine.needRenderSem);
}

#define IDLE_BLOCKS (10 * RATE / BLOCK) /* after ten seconds without a song (the reverb is long gone) nothing is rendered */

static int audioEngineThread(void *arg) {
    (void)arg;
    double lastTime = get_time();
    double owedFrames = 0.0;
    int idleBlocks = 0;
    static float dummyScratch[1024 * 2];

    while (!atomic_load(&audioEngine.quitFlag)) {
        processPendingAudioCommands();

        unsigned wr = atomic_load(&audioEngine.writePos);
        unsigned rd = atomic_load(&audioEngine.readPos);
        unsigned fill = wr - rd;
        unsigned target = audioEngine.playing ? (unsigned)audioEngine.playTarget : IDLE_TARGET;

        if (!audioEngine.playing) {
            audioEngine.primed = 0;
            audioEngine.playBlocks = 0;
        } else {
            idleBlocks = 0;
            if (fill >= target || audioEngine.playBlocks >= 48) {
                audioEngine.primed = 1;
            }
        }

        unsigned underruns = atomic_load(&audioEngine.underruns);
        if (underruns != audioEngine.lastUnderrunSeen) {
            audioEngine.lastUnderrunSeen = underruns;
            audioEngine.calmBlocks = 0;
            if (audioEngine.primed) {
                audioEngine.playTarget += 2048;
                if (audioEngine.playTarget > 8192) {
                    audioEngine.playTarget = 8192;
                }
            }
        }

        if (!audioEngine.hasAudioDevice) {
            double now = get_time();
            owedFrames += (now - lastTime) * RATE;
            lastTime = now;
            int consume = (int)owedFrames;
            if (consume > 1024) {
                consume = 1024;
            }
            if (consume > 0) {
                pullAudioFromRing(dummyScratch, consume);
                owedFrames -= consume;
            }
        }

        if (idleBlocks >= IDLE_BLOCKS) {
            SDL_SemWaitTimeout(audioEngine.needRenderSem, 50);
            continue;
        }
        if (fill + BLOCK > RINGF || fill >= target) {
            SDL_SemWaitTimeout(audioEngine.needRenderSem, 2);
            continue;
        }
        if (audioEngine.playing && !audioEngine.nextSlice) {
            audioEngine.nextSlice = feedTake(audioEngine.feedGen, audioEngine.slice);
            audioEngine.slice = NULL;
            if (!audioEngine.nextSlice) {
                SDL_SemWaitTimeout(audioEngine.needRenderSem, 1); /* the feeder is still looking for the place in the song */
                continue;
            }
        }

        /* always whole blocks: slices and stamps go by them */
        double renderStart = get_time();
        if (audioEngine.primed && ++audioEngine.calmBlocks >= 512) {
            audioEngine.calmBlocks = 0;
            if (audioEngine.playTarget > audioEngine.leastTarget) {
                audioEngine.playTarget -= 256;
            }
        }
        double pos = audioEngine.playing ? audioEngine.nextSlice->pos : audioEngine.pos;
        for (int c = 0; c < BLOCK / GRAIN; c++) {
            audioEngine.stamps[(wr / GRAIN + c) % NSTAMP] = (PositionStamp){
                .pos   = audioEngine.playing ? pos + (double)(c * GRAIN) / RATE : pos,
                .speed = audioEngine.playing ? 1.f : 0.f,
                .epoch = audioEngine.epoch
            };
        }
        renderAudioBlock(audioEngine.ring + (wr & (RINGF - 1)) * 2, BLOCK);
        if (audioEngine.playing) {
            audioEngine.playBlocks++;
        } else {
            idleBlocks++;
        }
        atomic_store_explicit(&audioEngine.writePos, wr + BLOCK, memory_order_release);

        double load = (get_time() - renderStart) * RATE / BLOCK * 100.0;
        if (load > 10000.0) load = 10000.0; // the process was stopped for a while
        layersForLoad(audioEngine.playing ? (float)(load * 0.01) : 0.f);
        int prevLoad = atomic_load(&audioEngine.statCpuLoad);
        atomic_store(&audioEngine.statCpuLoad, (int)(0.95 * prevLoad + 0.05 * load * LOAD_SCALE + 0.5));
    }
    return 0;
}

static void audioInitCore(int numWorkers) {
    audioEngine.limGain = 1.f;
    audioEngine.layers = audioSettings.maxLayers;
    audioEngine.regionsPerSlot = 1;
    audioEngine.playTarget = audioEngine.leastTarget = 2048;
    effects.applied = 1;
    effects.rate = CHORUS_HZ * CHORUS_STEP / RATE;
    effects.plateRest = effects.chorusRest = RATE;
    tsf_releaseKill = powf(10.f, (float)SHARKSYNTH_RELEASE_DB_THRESH / 20.f);
    audioEngine.cmdMutex = SDL_CreateMutex();
    audioEngine.workerDone = SDL_CreateSemaphore(0);
    audioEngine.masterNow[0] = -1.f;
    resetAllChannels(SYSTEM_ANY);

#if defined(TSF_HAVE_AVX2_DISPATCH)
    tsf_has_avx2 = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma"); /* before several threads ask for it */
#endif
    if (numWorkers > MAXWORK) {
        numWorkers = MAXWORK;
    }
    for (int w = 0; w < numWorkers; w++) {
        audioEngine.workerGo[w] = SDL_CreateSemaphore(0);
        audioEngine.workerThreads[w] = SDL_CreateThread(audioWorkerThread, "audio-w", (void *)(intptr_t)w);
        if (!audioEngine.workerThreads[w]) {
            break;
        }
        audioEngine.numWorkers++;
    }

    stampInit();
    const char *effectsEnv = SDL_getenv("SHARKSYNTH_EFFECTS");
    if (effectsEnv && !atoi(effectsEnv)) {
        effectsEnabled = 0;
    }
    for (int i = 0; i <= LA; i++) {
        audioEngine.limNeed[i] = 1.f;
    }
    for (int i = 0; i < LA; i++) {
        audioEngine.limGainHist[i] = 1.f;
    }
    audioEngine.limGainSum = LA;
}

/* Cores this process may run on, like nproc. */
static int usableCpuCount(void) {
#if defined(__linux__) && defined(CPU_COUNT)
    cpu_set_t cpus;
    if (sched_getaffinity(0, sizeof cpus, &cpus) == 0) {
        return CPU_COUNT(&cpus);
    }
#endif
    return SDL_GetCPUCount();
}

static int audioStart(void) {
    int workers = usableCpuCount() - 1; /* the audio thread renders as well */
    const char *env = SDL_getenv("SHARKSYNTH_AUDIO_THREADS");
    if (env) {
        workers = atoi(env) - 1;
    }
    if (workers < 0) {
        workers = 0;
    }
    audioEngine.song = &feedSong;
    audioInitCore(workers);
    audioEngine.needRenderSem = SDL_CreateSemaphore(0);
    if (!feedStart()) {
        return 0;
    }
    return 1;
}

static void audioRun(int hasDevice) {
    audioEngine.hasAudioDevice = hasDevice;
    audioEngine.engineThread = SDL_CreateThread(audioEngineThread, "audio", NULL);
}

static void audioStop(void) {
    atomic_store(&audioEngine.quitFlag, 1);
    if (audioEngine.engineThread) {
        SDL_SemPost(audioEngine.needRenderSem);
        SDL_WaitThread(audioEngine.engineThread, NULL);
        audioEngine.engineThread = NULL;
    }
    for (int w = 0; w < audioEngine.numWorkers; w++) {
        SDL_SemPost(audioEngine.workerGo[w]);
        SDL_WaitThread(audioEngine.workerThreads[w], NULL);
    }
}

#endif /* SHARKSYNTH_AUDIO_H */
