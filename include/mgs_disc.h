#ifndef MGS_DISC_H
#define MGS_DISC_H

int MgsDiscConfigure(const char *initial_disc, const char *disc_two);
/* Disc 1's image, needed again after the game moved to Disc 2 (the title
   screen's NEW GAME, loading a Disc 1 save); call before MgsDiscConfigure */
void MgsDiscSetDiscOne(const char *disc_one);

/* The original disc-change screens open the virtual drive in their state 2
   (each frame until it is open) and close it in their state 3: onoda/change
   (Disc 2 at the end of Disc 1), onoda/abst (the disc of a save being
   loaded), onoda/open and onoda/demosel (Disc 1 again) */
void MgsDiscChangeOpen(void); /* Disc 2 */
void MgsDiscChangeOpenFor(int disc);
void MgsDiscChangeClose(void);

/* On the PS Vita, why a disc could not be put in at a disc-change screen,
   which then goes on waiting instead of quitting (0: nothing wrong), and
   which disc (*disc, when not NULL) */
enum
{
    MGS_DISC_MISSING = 1,   /* no image given for it */
    MGS_DISC_UNREADABLE = 2 /* its image could not be used */
};
int MgsDiscProblem(int *disc);

#endif
