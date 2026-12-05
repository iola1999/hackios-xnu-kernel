/* Read raw SSC acceleration from a kernel carrying the isolated snapshot ioctl. */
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
    struct annibale_accel_snapshot_v1 previous = {0};
    puts("sequence,ap_mach_ticks,ssc_x_mm_s2,ssc_y_mm_s2,ssc_z_mm_s2,ssc_status");
    for (unsigned attempt = 0; attempt < 300 && seen < samples; attempt++) {
        struct annibale_accel_snapshot_v1 s;
        if (ioctl(fd, ANNIBALE_SENSORS_GET_ACCEL_V1, &s) == 0) {
            if (!seen || s.sequence != previous.sequence) {
                printf("%" PRIu32 ",%" PRIu64 ",%" PRId32 ",%" PRId32 ",%" PRId32 ",%" PRIu64 "\n",
                    s.sequence, s.received_at, s.sensor_xyz_milli[0], s.sensor_xyz_milli[1], s.sensor_xyz_milli[2], s.ssc_status);
                previous = s;
                seen++;
            }
        } else if (errno != EAGAIN && errno != EINTR) {
            perror("SSC accel snapshot");
            close(fd);
            return 1;
        }
        if (seen < samples) usleep(50000);
    }
    close(fd);
    if (seen < samples) fprintf(stderr, "SSC accel snapshot: %u of %u samples\n", seen, samples);
    return seen == samples ? 0 : 1;
}
