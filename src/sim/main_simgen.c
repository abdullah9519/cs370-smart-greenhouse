/* main_simgen.c - the gh_simgen binary: writes an offline SIMULATED dataset.
 * Owner: Abdullah. Everything is in simgen_main (src/sim/simgen.c), so the
 * tests run the same code. */
#include "simgen.h"

int main(int argc, char **argv)
{
    return simgen_main(argc, argv);
}
