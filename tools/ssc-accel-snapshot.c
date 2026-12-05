/* Read the SSC acceleration snapshot; --gyro selects the angular velocity snapshot. */
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/annibale_sensors.h>

_Static_assert(sizeof(struct annibale_accel_snapshot_v1) == 32, "snapshot ABI");

int main(int argc, char **argv)
{
    unsigned samples = 12;
    bool gyro = false, timing = false;
    while (argc > 1 && argv[1][0] == '-') {
        if (strcmp(argv[1], "--gyro") == 0) {
            gyro = true;
        } else if (strcmp(argv[1], "--timing") == 0) {
            timing = true;
        } else {
            return 2;
        }
        argc--;
        argv++;
    }
    if (argc == 2) {
        char *end;
        long n = strtol(argv[1], &end, 10);
        if (end == argv[1] || *end || n < 1 || n > 50) return 2;
        samples = (unsigned)n;
    } else if (argc != 1) {
        return 2;
    }
    int fd = open(ANNIBALE_SENSORS_DEVICE, O_RDONLY);
    if (fd < 0) { perror(ANNIBALE_SENSORS_DEVICE); return 1; }
    unsigned seen = 0;
    annibale_motion_snapshot_v1 previous = {0};
    unsigned long command = gyro ? ANNIBALE_SENSORS_GET_GYRO_V1 : ANNIBALE_SENSORS_GET_ACCEL_V1;
    if (timing) {
        command = gyro ? ANNIBALE_SENSORS_GET_GYRO_V2 : ANNIBALE_SENSORS_GET_ACCEL_V2;
    }
    const char *unit = gyro ? "mrad_s" : "mm_s2";
    printf("sequence,ap_mach_ticks,ssc_x_%s,ssc_y_%s,ssc_z_%s,ssc_status%s\n", unit, unit, unit,
        timing ? ",ssc_ticks" : "");
    for (unsigned attempt = 0; attempt < 300 && seen < samples; attempt++) {
        struct annibale_motion_snapshot_v2 snapshot = {0};
        if (ioctl(fd, command, &snapshot) == 0) {
            annibale_motion_snapshot_v1 s = snapshot.sample;
            if (!seen || s.sequence != previous.sequence) {
                printf("%" PRIu32 ",%" PRIu64 ",%" PRId32 ",%" PRId32 ",%" PRId32 ",%" PRIu64,
                    s.sequence, s.received_at, s.sensor_xyz_milli[0], s.sensor_xyz_milli[1], s.sensor_xyz_milli[2], s.ssc_status);
                if (timing) {
                    putchar(',');
                    if (snapshot.flags & ANNIBALE_MOTION_HAS_SSC_TICKS) {
                        printf("%" PRIu64, snapshot.ssc_ticks);
                    }
                }
                putchar('\n');
                previous = s;
                seen++;
            }
        } else if (errno != EAGAIN && errno != EINTR) {
            perror(gyro ? "SSC gyro snapshot" : "SSC accel snapshot");
            close(fd);
            return 1;
        }
        if (seen < samples) usleep(50000);
    }
    close(fd);
    if (seen < samples) fprintf(stderr, "SSC %s snapshot: %u of %u samples\n", gyro ? "gyro" : "accel", seen, samples);
    return seen == samples ? 0 : 1;
}
