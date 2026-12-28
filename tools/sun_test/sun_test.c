/* Print sun.c results for tools/test_sun.py. */
#include <stdio.h>
#include <stdlib.h>
#include "sun.h"

int main(int argc, char **argv)
{
    for (int i = 1; i + 2 < argc; i += 3) {
        double lat = atof(argv[i]), lon = atof(argv[i + 1]);
        long long t = atoll(argv[i + 2]);
        long long rise = 0, set = 0;
        int r = sun_crossing(lat, lon, t, SUN_RISE_SET, true, &rise);
        int s = sun_crossing(lat, lon, t, SUN_RISE_SET, false, &set);
        double el, az;
        sun_position(lat, lon, t, &el, &az);
        printf("%lld %lld %.4f %.4f\n", r ? rise : -1, s ? set : -1, el, az);
    }
    return 0;
}
