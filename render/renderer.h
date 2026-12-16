#ifndef renderer_hdr
#define renderer_hdr
#include <stdint.h>
#include "../third_party/glad/include/glad/glad.h"

void Renderer_Init(void);
void Renderer_InitForMIDI(void);
void Renderer_ResetForUnload(void);
void Renderer_Dispose(void);
void Renderer_Render(int32_t tick, int pad);

extern int WindowTicks;
extern int NotesDrawnLastFrame;
extern int EnableGlow;
extern int EnableTransparency;
extern int DirtyRects; // keep the picture of the notes and draw only what came into view (see draw_notes_cached)
extern int stationarynotes;
extern int enablepitchbendvisualizations;
extern int stretchmeasures; // stationary pages: every measure of the page is as wide as the others, whatever its time signature
extern float PortamentoSeconds; // glide time of portamento time (CC 5) 127, it grows with the square of the value
extern float BendRange; // semitones of a full pitch bend until the file says otherwise
extern int StationaryBars; // measures per page in stationary mode
extern int fbWidth, fbHeight;
#endif