// console.h - what the program says in the terminal, in a part at the bottom that is drawn over and over: a block that stays until there is a new one,
// under it messages that go away after some seconds, some lines with the state of things, and a bar while something loads
//
// all of it can be called from any thread and returns at once, the terminal is written to by a thread of its own, 60 times a second at most. when the
// output is no terminal (a file, a pipe) everything is just printed, without colors
#ifndef CONSOLE_H
#define CONSOLE_H
#include <stdint.h>
#include <stdio.h>

// for use in the texts. they are taken out where there are no colors (NO_COLOR in the environment is respected)
#define C_DIM "\x1b[2m"
#define C_RED "\x1b[31m"
#define C_GREEN "\x1b[32m"
#define C_YELLOW "\x1b[33m"
#define C_CYAN "\x1b[36m"
#define C_END "\x1b[0m"

#if defined(__MINGW32__)
    #define CONSOLE_FORMAT(f, a) __attribute__((format(__MINGW_PRINTF_FORMAT, f, a)))
#else
    #define CONSOLE_FORMAT(f, a) __attribute__((format(printf, f, a)))
#endif

void Console_Init(void);  // before that everything is printed plainly. undone by itself at exit
void Console_Close(void);

void Console_Block(const char* fmt, ...) CONSOLE_FORMAT(1, 2);                      // takes the place of the last one. it scrolls by as usual text when it is too high for the terminal, and at the end
void Console_BlockLive(const char* fmt, ...) CONSOLE_FORMAT(1, 2);                  // a block that is about to be replaced: never scrolls by, cut off when too high
int Console_IsLive(void);                                                           // whether things are drawn over, not just printed
void Console_Note(const char* fmt, ...) CONSOLE_FORMAT(1, 2);                       // goes away after a while. can have several lines
void Console_NoteAs(const char* tag, const char* fmt, ...) CONSOLE_FORMAT(2, 3);    // takes the place of the last one with the same tag
void Console_Warn(const char* fmt, ...) CONSOLE_FORMAT(1, 2);                       // stays longer, and for good if the program ends meanwhile
void Console_Fatal(const char* fmt, ...) CONSOLE_FORMAT(1, 2) __attribute__((noreturn)); // ends the program
void Console_Status(const char* fmt, ...) CONSOLE_FORMAT(1, 2);                     // what is at the bottom, "": nothing. can have several lines

// the bar under it: count pieces, each 0 while it is not done, or 1 + its color. they are read whenever it is drawn, until the next call. NULL: no bar
void Console_Bar(const uint16_t* pieces, int count, const uint8_t (*colors)[3]);

// the next key that is typed into the terminal: a character or one of these. waits ms for it, 0: there was none, -1: there will not be any. for one thread
enum { KEY_ESCAPE = 27, KEY_UP = 1000, KEY_DOWN, KEY_RIGHT, KEY_LEFT };
int Console_Key(int ms);
#endif
