/* main_sensor.c - the gh_sensor binary: one SIMULATED sensor worker.
 * Owner: Abdullah. Everything is in sensor_main (src/sensors/sensor.c), so
 * the tests can run the same code in a forked child. */
#include "sensor.h"

int main(int argc, char **argv)
{
    return sensor_main(argc, argv);
}
