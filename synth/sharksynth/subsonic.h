/* subsonic.h - sharksynth: takes out what is too low to be heard, before the compressor and the limiter see it.
 *
 * Samples that start a little off zero add up to a large offset when notes are restarted hundreds of times a second. Nobody hears it, but it can be louder than
 * all the rest, and everything would be turned down for it.
 */
#ifndef SHARKSYNTH_SUBSONIC_H
#define SHARKSYNTH_SUBSONIC_H

#define SUBSONIC_HZ 18.0 /* the lowest key of a piano is at 27.5 */

static struct {
    int ready;
    double b0, b1, a1, a2, z[2][2]; /* second order Butterworth. Floats are too coarse for such a low frequency */
} subsonic;

/* One stereo sample in place */
static inline void subsonicRun(float *x) {
    if (!subsonic.ready) {
        double w = 2.0 * 3.14159265358979 * SUBSONIC_HZ / RATE, c = cos(w), alpha = sin(w) * 0.70710678118655, a0 = 1.0 + alpha;
        subsonic.b0 = (1.0 + c) / 2.0 / a0; /* b2 is the same */
        subsonic.b1 = -(1.0 + c) / a0;
        subsonic.a1 = -2.0 * c / a0;
        subsonic.a2 = (1.0 - alpha) / a0;
        subsonic.ready = 1;
    }
    for (int e = 0; e < 2; e++) {
        double in = x[e], *z = subsonic.z[e], y = subsonic.b0 * in + z[0];
        z[0] = subsonic.b1 * in - subsonic.a1 * y + z[1];
        z[1] = subsonic.b0 * in - subsonic.a2 * y;
        x[e] = (float)y;
    }
}

#endif /* SHARKSYNTH_SUBSONIC_H */
