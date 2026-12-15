/* main_greenhousectl.c - greenhousectl, the operator CLI. Everything is in
 * ctl.c (cli.h). Owner: Abdullah (src/cli). */
#include <stdio.h>

#include "cli.h"

int main(int argc, char **argv)
{
    return ctl_main(argc, argv, stdout, stderr);
}
