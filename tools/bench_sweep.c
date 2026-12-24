// bench_sweep: times the decoder of the note grid (render/grid.h) over whole files, no window or GPU needed. see bench_sweep.sh
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "parse/parser.h"
#define TIMER_IMPL
#include "playback/timer.h"
#include "render/grid.h"
// what parser.c expects from the player
int64_t playednotes = 0;
void Playback_StopAndWait(void) {}

int main(int argc, char** argv)
{
    int reps = 5, window = 8000, width = 1920, i = 1;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2)
    {
        if (!strcmp(argv[i], "-r")) reps = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-w")) window = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-x")) width = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-t")) gridTransparency = atoi(argv[i + 1]);
    }
    if (i >= argc || reps < 1 || window < 1 || width < 16)
    {
        puts("usage: bench_sweep [-r reps] [-w window ticks] [-x window width] [-t 1 for transparency] file.mid [more.mid ...]");
        return 1;
    }
    timer_calibrate();
    trackcolors = 1;
    cols_resize(width);
    for (; i < argc; i++)
    {
        if (!LoadMIDI(argv[i])) continue;
        under_make();
        grid_forget();
        double best = 1e9;
        for (int r = 0; r < reps; r++)
        {
            grid_silence(&grid);
            walk_seek(&grid, 0);
            grid.notes = 0;
            const int64_t columns = maxTick * width / window;
            const double start = get_time();
            int row = 0;
            for (int64_t c = 0; c < columns; c += 16) // 16 new columns per frame
            {
                for (int k = 0; k < 16; k++)
                    gcTick[(row + k) % width] = ((2 * (c + k) + 1) * window) / (2 * width);
                grid_decode(row, 16);
                row = (row + 16) % width;
            }
            best = MIN(best, get_time() - start);
        }
        printf("%s: %.1f ms, %.2f ns per note\n", argv[i], best * 1e3, best * 1e9 / (double)totalnotes);
    }
    return 0;
}
