/* main_hub.c - the gh_hub binary. Owner: Awwad. Everything is in hub_main
 * (src/hub/hub.c), so the tests can run the same code in a forked child. */
#include "hub.h"

int main(int argc, char **argv)
{
    return hub_main(argc, argv);
}
