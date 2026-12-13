#ifndef MGS_VIDEO_H
#define MGS_VIDEO_H

typedef struct {
    unsigned width, height;
    int widescreen, fullscreen;
} MgsVideoOptions;

enum { MGS_VIDEO_HUD, MGS_VIDEO_WORLD, MGS_VIDEO_CANVAS, MGS_VIDEO_BACKGROUND,
       MGS_VIDEO_WATER_CANVAS, MGS_VIDEO_TEXT_CARD,
       /* Vita port: the HUD's scale about the frame's right edge (the radar
          keeps to the right of a wide screen), or about its left edge */
       MGS_VIDEO_HUD_RIGHT, MGS_VIDEO_HUD_LEFT,
       /* Vita port: the HUD's scale about the centre, drawn over the whole
          width (the sights' masks reach the edges of a wide screen) */
       MGS_VIDEO_HUD_WIDE };

int MgsVideoParseResolution(const char *text, MgsVideoOptions *options);
int MgsVideoConfigure(const MgsVideoOptions *options);
MgsVideoOptions MgsVideoGetOptions(void);
int MgsVideoSetProjection(unsigned width, unsigned height, int widescreen);
int MgsVideoCapturesOutput(void);
int MgsVideoHalfWidth(void);
float MgsVideoHorizontalScale(void);
int MgsVideoReferenceRequired(void);
void MgsVideoExpandClip(short *minimum, short *maximum);
void MgsVideoTagChannel(void *environment, int world);
void MgsVideoSetDrawMode(void *packet, int mode);
void MgsVideoBeginFrame(int which);
void MgsVideoEndFrame(void);
void MgsVideoMovie(int active);
void MgsVideoCodec(int active);
void MgsVideoStage(const char *name);

#endif
