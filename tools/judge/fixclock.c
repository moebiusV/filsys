/* fixclock.c - preloaded by snapshot.sh, so that two builds writing the same
 * volume write the same bytes: one fixed time and one fixed random number.
 *
 * SPDX-License-Identifier: ISC
 */
#include <stdint.h>
#include <time.h>

time_t time(time_t *t)
{
    if (t)
        *t = 1000000000;
    return 1000000000;
}

int timespec_get(struct timespec *t, int base)
{
    t->tv_sec = 1000000000;
    t->tv_nsec = 123456789;
    return base;
}

uint32_t arc4random(void)
{
    return 0x12345678;
}
