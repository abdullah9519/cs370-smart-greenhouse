/* main_analyze.c - gh_analyze: replay a SIMULATED dataset through the
 * analysis pipeline. Everything is in replay.c (areplay.h). */
#include "areplay.h"

int main(int argc, char **argv)
{
    return areplay_main(argc, argv);
}
