# sharkmidi

A (currently incomplete) C port of [SharpMIDI-Raylib](https://github.com/imnotacoderlmao/SharpMIDI-raylib) to leverage a smarter compiler (totally not a very similar case that laid [ConMIDI](https://github.com/EmK530/ConMIDI) noooooo!!!!!)

## Quick info

the despair branch yeah, this is where i let claude do their own thing a lot more. shit looks cryptographic at times ngl

## Requirements

midi files i think

and a synth that supports [KDMAPI](https://github.com/KeppySoftware/OmniMIDI/blob/master/DeveloperContent/KDMAPI.md), or a soundfont (.sf2 or .sfz) for the builtin synth

## Soundfonts

drop .sf2 / .sfz files into the window like midis, or add them after the other arguments. while there are any the builtin synth plays instead of KDMAPI. they are a list, and the first one in it that has an instrument plays it: a font that is dropped goes to the front, in front of the ones from `sharksynth.conf` (see below) too, and dropping one again moves it there. `f` unloads the one in front, and what it covered plays again. the ones that should always be there go into `sharksynth.conf`. `make builtin_synth=false` leaves the synth out

## sharksynth

the builtin synth can also be used by other players: `make sharksynth` makes it a library with the functions of KDMAPI, `build/sharksynth/libOmniMIDI.so` (`OmniMIDI.dll` with MinGW). it has that name because players look for it. put it where they do: next to the player on windows, on linux for example with `LD_LIBRARY_PATH=(folder of the library) player`

the first start makes `~/.config/sharksynth/sharksynth.conf` (`%APPDATA%\sharksynth\sharksynth.conf` on windows). there is no sound until a soundfont is in there. sharkmidi reads the same file at its start and again with `q` (`buffer` only at the start), but does not make one. settings that are missing in there, because they are new or were removed, are added at its end by both, commented out. fonts that are given after the other arguments are used instead of the ones in there, and without any KDMAPI plays. `SHARKSYNTH_CONF` in the environment can name another file. what can be set:

```
# the first font with an instrument plays it
font = ~/soundfonts/piano.sfz
font = ~/soundfonts/gm.sf2
# notes that can sound at once per key, 1 to 1024
layers = 32
# milliseconds of sound made in advance. more if it stutters. when it is not set, 21 in the library and 43 in sharkmidi
buffer = 21
# 0 to 4, 1 is the usual loudness
volume = 1
# reverb and chorus
effects = 1
# piles of notes on a key are played as one sound instead of voice by voice, so that none are cut off
stamps = 1
# single frequencies that get far too loud (notes repeated hundreds of times a second) are turned down by themselves, not the whole mix with them. 0 when it is not set
adaptive = 1
# load governor: when the cpu can't keep up, fewer notes per key than `layers` until it can again. 0 when it is not set
governor = 1
# sharkmidi only, also when it plays through KDMAPI: notes for every sample (1/48000 s) that a key gets at most, 1 to 32. the quietest notes go first, the higher this is the more of them stay. 0: all notes go to the synth. 2 when it is not set, `l` switches between this and all notes
limit = 2
```

## Build Info

Install a C compiler and [make](https://www.gnu.org/software/make/) if youre on linux. otherwise, a MinGW wrapper since im too lazy to maintain two completely different codebases ([w64devkit](https://github.com/skeeto/w64devkit) should be good for it) then run 'make' on the root dir.
there is several arguments like cpu specific compilation if you want 2 less clock cycles per function. loading and zooming use all cores, `multiprocessing=false` builds without that and `SHARKMIDI_THREADS=(number)` in the environment limits it

two libraries are not in this repo. `make` uses them from where the compiler finds them, or from the folder you point it to:

- [GLFW](https://www.glfw.org/download) for the visualizer. arch: `glfw`, debian/ubuntu: `libglfw3-dev`, or `make GLFW_DIR=(folder with include in it)`. on windows that is the extracted download. `headless=true` builds without it
- [miniaudio](https://github.com/mackron/miniaudio) 0.11.18 or newer for the builtin synth. arch: `miniaudio`, debian/ubuntu: `libminiaudio-dev`, or download only its `miniaudio.h` and `make MINIAUDIO_DIR=(folder it is in)`. `builtin_synth=false` builds without it

## Quirks

i need to memory safely

you *might* need to change some things in the source code or makefile if on windows, i dont have a native machine so i have no idea if it works flawlessly there or not

## Credits

original SharpMIDI: EmK530

builtin synth: dependencies: [TinySoundFont](https://github.com/schellingb/TinySoundFont) by Bernhard Schelling. sound output and wav/flac reading: [miniaudio](https://github.com/mackron/miniaudio) by David Reid

maybe chatgpt and claude cause my brain still dosent work sometimes :sob:

## License

[GNU GPLv3](https://choosealicense.com/licenses/gpl-3.0/)
