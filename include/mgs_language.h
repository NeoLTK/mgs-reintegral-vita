#ifndef MGS_LANGUAGE_H
#define MGS_LANGUAGE_H

#include <stdint.h>

int MgsLanguageConfigure(const char *text_pack, const char *voice_pack);
int MgsLanguageInspect(const char *path);
void MgsLanguageClose(void);
const char *MgsLanguageDescription(unsigned identity, int card_level);
const char *MgsLanguageText(const char *original);
const unsigned char *MgsLanguageGlyph(unsigned code, unsigned *descriptor);
int MgsLanguageUseEnglish(int original);
void MgsLanguageSelectStream(unsigned kind, unsigned disc, unsigned identity, unsigned sector);
int MgsLanguageStreamActive(void);
void MgsLanguageReadSector(unsigned sector, void *output);
void MgsLanguageCloseStream(void);
/* Codec: a localized caption may end several lines of Integral's script, or
 * none, when its donor splits or joins them differently */
void MgsLanguageCodecCaptionShown(const char *caption);
int MgsLanguageCodecCaptionEnded(void);
int MgsLanguageCodecAdvance(int script_waiting);
/* Codec: a voice block's lines once its voice is skipped. The block (its
 * stream) and each of its lines are told as they run; a line the pack has no
 * text for shows the stream's captions for it, the next ones on each press */
void MgsLanguageCodecBlock(unsigned disc, unsigned identity);
void MgsLanguageCodecBlockEnd(void);
void MgsLanguageCodecLine(void);
const char *MgsLanguageCodecLineText(const char *script, const char *shown);
const char *MgsLanguageCodecNextPart(void);

#endif
