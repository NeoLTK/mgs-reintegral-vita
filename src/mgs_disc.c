#include "mgs_disc.h"
#include "mgs_safety.h"

#include <psyz/cd.h>
#include <stdio.h>
#include <stdlib.h>

static const char *disc_paths[3]; /* [1] Disc 1, [2] Disc 2: NULL when not given */
static int current_disc;          /* the disc in the virtual drive */
static int target_disc;           /* the disc going in while the drive is open, or 0 */
static int disc_problem, problem_disc; /* PS Vita: MGS_DISC_MISSING... and which disc */

int MgsDiscProblem(int *disc)
{
    if (disc)
        *disc = problem_disc;
    return disc_problem;
}

void MgsDiscSetDiscOne(const char *disc_one)
{
    disc_paths[1] = disc_one;
}

int MgsDiscConfigure(const char *initial_disc, const char *disc_two)
{
    disc_paths[2] = disc_two;
    current_disc = disc_two && initial_disc == disc_two ? 2 : 1;
    if (current_disc == 1)
        disc_paths[1] = initial_disc;
    target_disc = 0;
    if (MgsSafetyConfigure(initial_disc) != 0)
        return -1;
    return Psyz_CdSetDiskPath(initial_disc);
}

void MgsDiscChangeOpen(void)
{
    MgsDiscChangeOpenFor(2);
}

void MgsDiscChangeOpenFor(int disc)
{
    const char *path = disc == 1 || disc == 2 ? disc_paths[disc] : NULL;
    if (!path)
    {
#ifdef __vita__
        /* no drive to open on the Vita: the original screen goes on waiting
           under a message saying what to copy (vita/src/vita_pause.c) */
        if (!disc_problem)
        {
            fprintf(stderr, "[native] The original campaign requested Disc %d, which was not supplied: waiting at the disc-change screen.\n", disc);
            disc_problem = MGS_DISC_MISSING;
            problem_disc = disc;
        }
        return;
#else
        fprintf(stderr, "[native] The original campaign requested Disc %d. Supply %s <Integral Disc %d.cue>.\n",
                disc, disc == 2 ? "--disc-two" : "--disc", disc);
        exit(EXIT_FAILURE);
#endif
    }
    Psyz_CdShellOpen(1);
    target_disc = disc;
    printf("[native] Original disc-change actor opened the virtual drive for Disc %d.\n", disc);
}

void MgsDiscChangeClose(void)
{
    int disc = target_disc;
    if (!disc)
        return;
    target_disc = 0;
    if (MgsSafetyConfigure(disc_paths[disc]) != 0 || Psyz_CdSetDiskPath(disc_paths[disc]) != 0)
    {
        fprintf(stderr, "[native] Could not insert Disc %d: %s\n", disc, disc_paths[disc]);
#ifdef __vita__
        /* the drive stays open and the screen waits, without retrying; the
           checks go back to the disc still in use */
        MgsSafetyConfigure(disc_paths[current_disc]);
        disc_problem = MGS_DISC_UNREADABLE;
        problem_disc = disc;
        return;
#else
        exit(EXIT_FAILURE);
#endif
    }
    current_disc = disc;
    Psyz_CdShellOpen(0);
    printf("[native] Disc %d inserted. Press Start at the original disc-change screen.\n", disc);
}
