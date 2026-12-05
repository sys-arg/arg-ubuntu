#include <stdio.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <sys/types.h>
#include <unistd.h>

int main(void)
{
    sd_bus *bus = NULL;
    int result = sd_bus_open_user(&bus);
    if (result < 0) {
        fprintf(stderr, "sd_bus_open_user: %s\n", strerror(-result));
        return 1;
    }

    sd_bus_creds *credentials = NULL;
    result = sd_bus_get_name_creds(bus, "org.freedesktop.systemd1",
                                   SD_BUS_CREDS_EUID, &credentials);
    uid_t uid = 0;
    if (result >= 0)
        result = sd_bus_creds_get_euid(credentials, &uid);
    sd_bus_creds_unref(credentials);
    sd_bus_unref(bus);
    if (result < 0) {
        fprintf(stderr, "User Manager credentials: %s\n", strerror(-result));
        return 1;
    }
    if (uid != geteuid()) {
        fputs("User Manager belongs to a different effective UID.\n", stderr);
        return 1;
    }
    return 0;
}
