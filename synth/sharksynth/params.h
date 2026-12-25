// params.h - what midi sets in other ways than with a controller: registered and non-registered parameters (RPN, NRPN) and system exclusive messages (GM, GM2,
// GS, XG and the tuning standard). all of it is made into plain events here, so that a midi that plays, live input and seeking treat it the same way.
// many are the same as a controller, like the level of a part: these become that controller
#ifndef SHARKSYNTH_PARAMS_H
#define SHARKSYNTH_PARAMS_H

#define PARAM_UNSET 0xFFFFu

// MIDI_EV_PARAM: of a channel, cc says which. 14 bits, the coarse part is the upper 7
enum
{
    CP_BEND_RANGE,                  // semitones, 1/100
    CP_FINE_TUNE,                   // 8192: none, +-1 semitone
    CP_COARSE_TUNE,                 // 64: none, semitones
    CP_MOD_RANGE,                   // how much vibrato the mod wheel makes: semitones, 1/128
    CP_DRUMS,                       // 0: not a drum channel, 1 and 2: the drum map. not set: channel 10 is one, and those with a bank for drums
    CP_KEY_SHIFT,                   // 64: none, not for drums
    CP_MONO,
    CP_SCALE,                       // and the 11 after it, one for each note of the octave: cents + 128
    CP_NUM = CP_SCALE + 12
};
static const uint16_t paramUsual[CP_NUM] = { 2 << 7, 8192, 64 << 7, 64, PARAM_UNSET, 64, 0, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 };

// MIDI_EV_MASTER: of everything, cc says which
enum
{
    MP_SYSTEM,                      // SYSTEM_...
    MP_VOLUME, MP_BALANCE,          // 14 bits
    MP_FINE_TUNE, MP_COARSE_TUNE,   // as those of a channel
    MP_REVERB_LEVEL, MP_REVERB_TIME, MP_CHORUS_LEVEL, MP_CHORUS_RATE, MP_CHORUS_DEPTH, // 7 bits, 64, 64, 64, 3 and 19 are what is usual
    MP_NUM
};
static const uint16_t masterUsual[MP_NUM] = { 0, 16383, 8192, 8192, 64 << 7, 64, 64, 64, 3, 19 };
enum { SYSTEM_ANY, SYSTEM_GM, SYSTEM_GS, SYSTEM_XG, SYSTEM_GM2 };

// MIDI_EV_DRUM: of one drum, channel is the drum map, cc the key, and value DP_... << 8 | 7 bits
enum { DP_COARSE_TUNE, DP_FINE_TUNE, DP_LEVEL, DP_PAN, DP_REVERB, DP_CHORUS, DP_CUTOFF, DP_RESONANCE, DP_ATTACK, DP_DECAY, DP_NUM };
#define DRUM_MAPS 2
typedef struct { uint8_t key[DRUM_MAPS][128][DP_NUM]; } DrumParams; // 255: not set

// what takes the events
typedef void (*EventSink)(float sec, int type, int channel, int cc, int value);

// ---- RPN and NRPN ----
typedef struct { uint8_t kind, msb, lsb; } ParamNumber; // kind 0: none, 1: RPN, 2: NRPN

static void param_select(ParamNumber* p, int cc, int value) // cc 98 to 101
{
    const int kind = cc >= 100 ? 1 : 2;
    if (p->kind != kind) *p = (ParamNumber){ (uint8_t)kind, 0, 0 }; // some midis send only one half
    if (cc & 1) p->msb = (uint8_t)value; else p->lsb = (uint8_t)value;
}

// a data entry controller (6, 38, 96, 97) as the event it means, 0: none. params: the ones of the channel
static int param_data(const ParamNumber* p, const uint16_t* params, int drumMap, int channel, int cc, int value, MidiEvent* out)
{
    *out = (MidiEvent){ .channel = (uint8_t)channel };
    if (p->kind == 1)
    {
        static const int8_t which[6] = { CP_BEND_RANGE, CP_FINE_TUNE, CP_COARSE_TUNE, -1, -1, CP_MOD_RANGE };
        if (p->msb || p->lsb > 5 || which[p->lsb] < 0) return 0;
        const int n = which[p->lsb];
        int v = params[n] == PARAM_UNSET ? paramUsual[n] : params[n];
        if (cc == 6) v = value << 7 | (v & 127);
        else if (cc == 38) v = (v & 0x3F80) | value;
        else
        {
            const int step = cc == 96 ? 1 : -1;
            if (n == CP_BEND_RANGE) { const int cents = (v >> 7) * 100 + (v & 127) + step; v = cents < 0 ? 0 : (cents / 100) << 7 | cents % 100; }
            else v += n == CP_COARSE_TUNE ? step * 128 : step;
            v = v < 0 ? 0 : v > 16383 ? 16383 : v;
        }
        out->type = MIDI_EV_PARAM;
        out->cc = (uint8_t)n;
        out->value = (uint16_t)v;
        return 1;
    }
    if (p->kind != 2 || cc != 6) return 0;
    if (p->msb == 1) // the sound of a channel in GS and XG
    {
        static const struct { uint8_t lsb, cc; } same[] = { { 0x08, 76 }, { 0x09, 77 }, { 0x0A, 78 }, { 0x20, 74 }, { 0x21, 71 }, { 0x63, 73 }, { 0x64, 75 }, { 0x66, 72 } };
        for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++)
            if (same[i].lsb == p->lsb) { out->type = MIDI_EV_CC; out->cc = same[i].cc; out->value = (uint16_t)value; return 1; }
        return 0;
    }
    if (p->msb < 0x14 || p->msb > 0x1E || drumMap < 1) return 0;
    static const int8_t drum[] = { DP_CUTOFF, DP_RESONANCE, DP_ATTACK, DP_DECAY, DP_COARSE_TUNE, DP_FINE_TUNE, DP_LEVEL, -1, DP_PAN, DP_REVERB, DP_CHORUS };
    if (drum[p->msb - 0x14] < 0) return 0;
    *out = (MidiEvent){ .type = MIDI_EV_DRUM, .channel = (uint8_t)drumMap, .cc = p->lsb, .value = (uint16_t)(drum[p->msb - 0x14] << 8 | value) };
    return 1;
}

// the drum map of a channel, 0: it plays no drums. bankMsb: that of its program
static int channel_drum_map(int system, const uint16_t* params, int bankMsb, int channel)
{
    if (params[CP_DRUMS] != PARAM_UNSET) return params[CP_DRUMS];
    if (system == SYSTEM_XG && (bankMsb == 126 || bankMsb == 127)) return 1;
    if (system == SYSTEM_GM2 && (bankMsb == 120 || bankMsb == 121)) return bankMsb == 120;
    return channel == 9;
}

// ---- system exclusive ----
#define SYSEX_PUT(...) do { put(sec, __VA_ARGS__); sent++; } while (0)

// data byte i of a GS or XG part, by its address: the controller it is the same as, 0: none
static int sysex_part_cc(int xg, int address)
{
    static const uint8_t gs[8] = { 76, 77, 74, 71, 73, 75, 72, 78 }, xgs[8] = { 76, 77, 78, 74, 71, 73, 75, 72 };
    if (xg)
    {
        if (address >= 0x15 && address <= 0x1C) return xgs[address - 0x15];
        switch (address) { case 0x02: return 32; case 0x0B: return 7; case 0x0E: return 10; case 0x12: return 93; case 0x13: return 91; case 0x68: return 5; }
        return 0;
    }
    if (address >= 0x30 && address <= 0x37) return gs[address - 0x30];
    switch (address) { case 0x19: return 7; case 0x1C: return 10; case 0x21: return 93; case 0x22: return 91; }
    return 0;
}

static int sysex_cents_tune(int tenths) // tenths of a cent, to a fine tune
{
    const int v = 8192 + tenths * 8192 / 1000;
    return v < 0 ? 0 : v > 16383 ? 16383 : v;
}

static int sysex_reverb_time(float seconds) { const int v = (int)(40.5f + 40.f * logf(seconds)); return v < 0 ? 0 : v > 127 ? 127 : v; } // as GM2 counts it

// passes on what a message sets. returns how many events that were, 0: it is not for us
static int sysex_events(const uint8_t* m, int32_t n, float sec, EventSink put)
{
    int sent = 0;
    if (n > 0 && m[0] == 0xF0) { m++; n--; }
    int32_t end = 0;
    while (end < n && (m[end] < 0x80)) end++;
    if (end < 4) return 0;

    if (m[0] == 0x7E || m[0] == 0x7F) // for all makes. m[1] is the device
    {
        if (m[0] == 0x7E && m[2] == 0x09 && (m[3] == 0x01 || m[3] == 0x03)) SYSEX_PUT(MIDI_EV_SYS_RESET, 0, 0, m[3] == 0x03 ? SYSTEM_GM2 : SYSTEM_GM);
        else if (m[0] == 0x7F && m[2] == 0x04 && end >= 6 && m[3] >= 0x01 && m[3] <= 0x04)
            SYSEX_PUT(MIDI_EV_MASTER, 0, MP_VOLUME + m[3] - 1, m[3] == 0x04 ? m[5] << 7 : m[5] << 7 | m[4]);
        else if (m[0] == 0x7F && m[2] == 0x04 && m[3] == 0x05 && end >= 11 && m[4] == 1 && m[5] == 1 && m[6] == 1 && m[7] == 1) // reverb and chorus of GM2
        {
            static const uint8_t room[9] = { 44, 50, 56, 64, 64, 64, 64, 64, 50 }, rate[6] = { 3, 9, 3, 9, 2, 1 }, depth[6] = { 5, 19, 19, 16, 24, 5 };
            for (int32_t i = 9; i + 1 < end; i += 2)
            {
                if (m[8] == 1 && m[i] == 0 && m[i + 1] < 9) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_TIME, room[m[i + 1]]);
                if (m[8] == 1 && m[i] == 1) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_TIME, m[i + 1]);
                if (m[8] == 2 && m[i] == 0 && m[i + 1] < 6)
                {
                    SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_RATE, rate[m[i + 1]]);
                    SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_DEPTH, depth[m[i + 1]]);
                }
                if (m[8] == 2 && m[i] == 1) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_RATE, m[i + 1]);
                if (m[8] == 2 && m[i] == 2) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_DEPTH, m[i + 1]);
            }
        }
        else if (m[2] == 0x08 && (m[3] == 0x08 || m[3] == 0x09) && end >= 7 + 12 * (m[3] - 7)) // scale tuning, m[4] to m[6] are the channels
        {
            const uint32_t channels = (uint32_t)(m[4] & 3) << 14 | (uint32_t)m[5] << 7 | m[6];
            for (int ch = 0; ch < 16; ch++)
                for (int note = 0; note < 12 && channels >> ch & 1; note++)
                {
                    const int cents = m[3] == 0x08 ? m[7 + note] - 64 : (int)lrintf(((m[7 + 2 * note] << 7 | m[8 + 2 * note]) - 8192) * (100.f / 8192.f));
                    SYSEX_PUT(MIDI_EV_PARAM, ch, CP_SCALE + note, cents + 128);
                }
        }
        else if (m[0] == 0x7F && m[2] == 0x0A && m[3] == 0x01 && end >= 8) // single drums in GM2
            for (int32_t i = 6; i + 1 < end; i += 2)
            {
                const int which = m[i] == 7 ? DP_LEVEL : m[i] == 10 ? DP_PAN : m[i] == 91 ? DP_REVERB : m[i] == 93 ? DP_CHORUS : -1;
                int v = m[i + 1];
                if (which == DP_LEVEL) v = (int)fminf(100.f * sqrtf(v / 64.f), 127.f); // it is a part of the usual one here, 64: all
                if (which >= 0) SYSEX_PUT(MIDI_EV_DRUM, 1, m[5], which << 8 | v);
            }
        return sent;
    }

    const int xg = m[0] == 0x43 && (m[1] & 0x70) == 0x10 && m[2] == 0x4C;
    if (!xg && !(m[0] == 0x41 && m[2] == 0x42 && m[3] == 0x12)) return 0;
    const uint8_t *at = m + (xg ? 3 : 4), *data = at + 3;
    const int count = (int)(m + end - data) - !xg; // a checksum follows in GS
    if (count < 1) return 0;
    const int a = at[0], b = at[1];

    if (a == 0 && b == 0 && at[2] == 0x7F && !xg) { SYSEX_PUT(MIDI_EV_SYS_RESET, 0, 0, SYSTEM_GS); return sent; } // mode of an SC-88
    if (a == (xg ? 0 : 0x40) && b == 0) // all parts together
    {
        if (at[2] == 0 && count >= 4)
            SYSEX_PUT(MIDI_EV_MASTER, 0, MP_FINE_TUNE, sysex_cents_tune(((data[0] & 15) << 12 | (data[1] & 15) << 8 | (data[2] & 15) << 4 | (data[3] & 15)) - 1024));
        for (int i = 0; i < count; i++)
        {
            const int address = at[2] + i, v = data[i];
            if (address == 4) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_VOLUME, v << 7 | v);
            else if (address == (xg ? 6 : 5)) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_COARSE_TUNE, v << 7);
            else if (address == 6 && !xg) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_BALANCE, v == 127 ? 16383 : v << 7);
            else if (address == 0x7F && !xg) SYSEX_PUT(MIDI_EV_SYS_RESET, 0, 0, v ? SYSTEM_GM : SYSTEM_GS);
            else if ((address == 0x7E || address == 0x7F) && xg) SYSEX_PUT(MIDI_EV_SYS_RESET, 0, 0, SYSTEM_XG);
        }
        return sent;
    }
    if (a == (xg ? 2 : 0x40) && b == 1) // reverb and chorus
    {
        static const uint8_t room[8] = { 44, 50, 56, 64, 64, 50, 64, 64 }, rate[8] = { 3, 9, 3, 9, 2, 1, 3, 3 }, depth[8] = { 5, 19, 19, 16, 24, 5, 19, 19 };
        for (int i = 0; i < count; i++)
        {
            const int address = at[2] + i, v = data[i];
            if (!xg) switch (address)
            {
            case 0x30: case 0x31: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_TIME, room[v & 7]); if (address == 0x30) SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_LEVEL, 64); break;
            case 0x33: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_LEVEL, v); break;
            case 0x34: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_TIME, v); break;
            case 0x38: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_RATE, rate[v & 7]); SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_DEPTH, depth[v & 7]); SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_LEVEL, 64); break;
            case 0x3A: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_LEVEL, v); break;
            case 0x3D: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_RATE, v); break;
            case 0x3E: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_DEPTH, v); break;
            }
            else switch (address)
            {
            case 0x00: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_LEVEL, v ? 64 : 0); SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_TIME, v == 2 || v == 4 ? 50 : 64); break; // room, plate; halls and others
            case 0x02: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_TIME, sysex_reverb_time(v <= 47 ? 0.3f + 0.1f * v : 5.f + 0.5f * (v - 47))); break;
            case 0x0C: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_REVERB_LEVEL, v); break;
            case 0x20: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_LEVEL, v ? 64 : 0); break;
            case 0x2C: SYSEX_PUT(MIDI_EV_MASTER, 0, MP_CHORUS_LEVEL, v); break;
            }
        }
        return sent;
    }
    if (xg ? a == 8 && b < 16 : a == 0x40 && b >> 4 == 1) // one part
    {
        const int ch = xg ? b : (b & 15) == 0 ? 9 : (b & 15) < 10 ? (b & 15) - 1 : b & 15;
        for (int i = 0; i < count; i++)
        {
            const int address = at[2] + i, v = data[i], cc = sysex_part_cc(xg, address);
            const int scale = xg ? 0x41 : 0x40;
            if (cc) { if (cc != 10 || v) SYSEX_PUT(MIDI_EV_CC, ch, cc, v); } // pan 0: anywhere
            else if (address >= scale && address < scale + 12) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_SCALE + address - scale, v + 64);
            else if (address == (xg ? 0x01 : 0x00)) SYSEX_PUT(MIDI_EV_CC, ch, 0, v);
            else if (address == (xg ? 0x03 : 0x01)) SYSEX_PUT(MIDI_EV_PROGRAM, ch, 0, v);
            else if (address == (xg ? 0x05 : 0x13)) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_MONO, v == 0);
            else if (address == (xg ? 0x07 : 0x15)) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_DRUMS, xg ? (v > 0) + (v > 2) : v > 2 ? 2 : v);
            else if (address == (xg ? 0x08 : 0x16)) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_KEY_SHIFT, v);
            else if (address == 0x23 && xg) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_BEND_RANGE, (v > 64 ? v - 64 : 0) << 7);
            else if (address == 0x67 && xg) SYSEX_PUT(MIDI_EV_CC, ch, 65, v ? 127 : 0);
            else if (address == 0x2A && !xg && i + 1 < count) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_FINE_TUNE, v << 7 | data[i + 1]);
        }
        return sent;
    }
    if (!xg && a == 0x40 && b >> 4 == 2) // what the controllers of a part do
    {
        const int ch = (b & 15) == 0 ? 9 : (b & 15) < 10 ? (b & 15) - 1 : b & 15;
        for (int i = 0; i < count; i++)
        {
            const int address = at[2] + i, v = data[i], cents = v * 600 / 127;
            if (address == 0x04) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_MOD_RANGE, cents / 100 << 7 | cents % 100 * 128 / 100);
            else if (address == 0x10) SYSEX_PUT(MIDI_EV_PARAM, ch, CP_BEND_RANGE, (v > 64 ? v - 64 : 0) << 7);
        }
        return sent;
    }
    if (!xg && a == 0x41) // single drums, b: the map and what
    {
        static const int8_t which[7] = { -1, DP_COARSE_TUNE, DP_LEVEL, -1, DP_PAN, DP_REVERB, DP_CHORUS };
        if ((b & 15) > 6 || which[b & 15] < 0 || b >> 4 >= DRUM_MAPS) return 0;
        for (int i = 0; i < count && at[2] + i < 128; i++)
        {
            int v = data[i];
            if ((b & 15) == 1) { v += 64 - (at[2] + i); v = v < 0 ? 0 : v > 127 ? 127 : v; } // which key it sounds like
            SYSEX_PUT(MIDI_EV_DRUM, (b >> 4) + 1, at[2] + i, which[b & 15] << 8 | v);
        }
        return sent;
    }
    if (xg && a >= 0x30 && a < 0x30 + DRUM_MAPS)
    {
        static const int8_t which[15] = { DP_COARSE_TUNE, DP_FINE_TUNE, DP_LEVEL, -1, DP_PAN, DP_REVERB, DP_CHORUS, -1, -1, -1, -1, DP_CUTOFF, DP_RESONANCE, DP_ATTACK, DP_DECAY };
        for (int i = 0; i < count && at[2] + i < 15; i++)
            if (which[at[2] + i] >= 0) SYSEX_PUT(MIDI_EV_DRUM, a - 0x30 + 1, b, which[at[2] + i] << 8 | data[i]);
    }
    return sent;
}
#undef SYSEX_PUT
#endif
