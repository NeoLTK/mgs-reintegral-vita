#include "mgs_sight.h"

#include <libgpu.h>
#include <stdint.h>
#include <string.h>

size_t MgsSightCopyPacket(void *destination, size_t capacity,
                         const void *source, size_t available)
{
    uint32_t tag;
    size_t payload;
    size_t size;

    if (available < sizeof(tag))
    {
        return 0;
    }
    memcpy(&tag, source, sizeof(tag));
    payload = (tag >> 24) * sizeof(uint32_t);
    size = offsetof(P_TAG, r0) + payload;
    if (payload == 0 || available - sizeof(tag) < payload || capacity < size)
    {
        return 0;
    }
    setaddr(destination, NULL);
    setlen(destination, tag >> 24);
    memcpy((char *)destination + offsetof(P_TAG, r0),
           (const char *)source + sizeof(tag), payload);
    return size;
}

/* a vertex on the 4:3 frame's left or right side, moved out by extend */
static void WidenVertex(uint32_t *xy, int extend)
{
    int x = (int16_t)(*xy & 0xffffu);
    if (x <= 0)
        x -= extend;
    else if (x >= 319)
        x += extend;
    else
        return;
    *xy = (*xy & 0xffff0000u) | ((uint32_t)x & 0xffffu);
}

/* A sight's primitive copied by MgsSightCopyPacket, for a wide screen: its
   vertices on the 4:3 frame's sides (x 0 and below, 319 and above) moved out
   by extend, the frame's half width beyond 160, so that drawn at the HUD's
   scale over the whole width (MGS_VIDEO_HUD_WIDE) the masks and tints of the
   sights reach the screen's edges. Textured rectangles keep their size:
   their texels would not stretch. */
void MgsSightWiden(void *packet, int extend)
{
    uint32_t *word = (uint32_t *)((char *)packet + offsetof(P_TAG, r0));
    unsigned length = getlen(packet), code, at = 1;
    if (extend <= 0 || length == 0)
        return;
    code = word[0] >> 24;
    if ((code & 0xe0) == 0x20) {
        /* a polygon: per vertex its colour (Gouraud, after the first), its
           position, its texel (textured) */
        unsigned count = code & 0x08 ? 4 : 3;
        for (unsigned i = 0; i < count; ++i) {
            at += (code & 0x10) && i > 0;
            if (at >= length)
                return;
            WidenVertex(&word[at], extend);
            at += 1 + ((code & 0x04) != 0);
        }
    } else if ((code & 0xe0) == 0x40) {
        /* a line or a polyline, ended by 0x5xxx5xxx */
        for (unsigned i = 0; at < length; ++i) {
            at += (code & 0x10) && i > 0;
            if (at >= length || (i > 1 && (word[at] & 0xf000f000u) == 0x50005000u))
                return;
            WidenVertex(&word[at], extend);
            ++at;
        }
    } else if ((code & 0xfc) == 0x60 && length >= 3) {
        /* an untextured rectangle of any size: position, then size */
        int x = (int16_t)(word[1] & 0xffffu), width = (int)(word[2] & 0xffffu);
        int left = x <= 0, right = x + width >= 320;
        if (left) {
            x -= extend;
            width += extend;
        }
        if (right)
            width += extend;
        word[1] = (word[1] & 0xffff0000u) | ((uint32_t)x & 0xffffu);
        word[2] = (word[2] & 0xffff0000u) | ((uint32_t)width & 0xffffu);
    }
}
