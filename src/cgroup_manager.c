#define _POSIX_C_SOURCE 200809L

#include "cgroup_manager.h"
#include "cgroup_manager_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <linux/magic.h>
#include <systemd/sd-bus.h>

static ArgCgroupResult io_result(int error)
{
    switch (error) {
    case ENOENT:
    case ENODEV:
        return ARG_CGROUP_MISSING;
    case EACCES:
    case EPERM:
        return ARG_CGROUP_DENIED;
    case EAGAIN:
    case ESTALE:
    case EINTR:
        return ARG_CGROUP_RETRY;
    case ENOTDIR:
    case ELOOP:
    case ENAMETOOLONG:
        return ARG_CGROUP_INVALID;
    default:
        return ARG_CGROUP_IO;
    }
}

static int open_at(int dir, const char *name, int flags)
{
    int fd;
    do {
        fd = openat(dir, name, flags | O_NOFOLLOW | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    return fd;
}

static ArgCgroupResult open_file(int root, const char *path, const char *name,
                                 FILE **file)
{
    if (root < 0 || !path || path[0] != '/' ||
        (path[1] && path[strlen(path) - 1] == '/')) {
        return ARG_CGROUP_INVALID;
    }

    int dir = root;
    ArgCgroupResult result = ARG_CGROUP_OK;
    for (const char *part = path + 1; *part;) {
        size_t length = strcspn(part, "/");
        char component[NAME_MAX + 1];
        if (!length || length > NAME_MAX ||
            (length == 1 && part[0] == '.') ||
            (length == 2 && part[0] == '.' && part[1] == '.')) {
            result = ARG_CGROUP_INVALID;
            break;
        }
        memcpy(component, part, length);
        component[length] = '\0';
        int child = open_at(dir, component, O_RDONLY | O_DIRECTORY);
        if (child < 0) {
            result = io_result(errno);
            break;
        }
        if (dir != root) {
            close(dir);
        }
        dir = child;
        part += length;
        if (*part) {
            ++part;
        }
    }

    int fd = -1;
    if (result == ARG_CGROUP_OK) {
        fd = open_at(dir, name, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            result = io_result(errno);
        }
    }
    if (dir != root) {
        close(dir);
    }
    if (fd < 0) {
        return result;
    }
    *file = fdopen(fd, "r");
    if (!*file) {
        result = io_result(errno);
        close(fd);
    }
    return result;
}

/* Read one kernel record. EOF with a partial record is malformed. */
static ArgCgroupResult read_line(FILE *file, char *line, size_t capacity,
                                 bool *eof)
{
    size_t used = 0;
    *eof = false;
    for (;;) {
        errno = 0;
        int ch = fgetc(file);
        if (ch == EOF) {
            if (ferror(file)) {
                if (errno == EINTR) {
                    clearerr(file);
                    continue;
                }
                return io_result(errno);
            }
            *eof = true;
            return used ? ARG_CGROUP_BAD_DATA : ARG_CGROUP_OK;
        }
        if (ch == '\n') {
            line[used] = '\0';
            return ARG_CGROUP_OK;
        }
        if (ch == '\0' || used == capacity - 1) {
            return ARG_CGROUP_BAD_DATA;
        }
        line[used++] = (char)ch;
    }
}

static bool parse_number(const char *text, uint64_t maximum, uint64_t *number)
{
    uint64_t value = 0;
    if (!*text) {
        return false;
    }
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') {
            return false;
        }
        unsigned digit = (unsigned)(*text - '0');
        if (value > maximum / 10 ||
            (value == maximum / 10 && digit > maximum % 10)) {
            return false;
        }
        value = value * 10 + digit;
    }
    *number = value;
    return true;
}

ArgCgroupResult arg_cgroup_read_populated(int root, const char *path,
                                         bool *populated)
{
    if (!populated) {
        return ARG_CGROUP_INVALID;
    }
    FILE *file;
    ArgCgroupResult result = open_file(root, path, "cgroup.events", &file);
    if (result != ARG_CGROUP_OK) {
        return result;
    }

    char line[128];
    bool eof;
    bool found = false;
    uint64_t value = 0;
    while ((result = read_line(file, line, sizeof line, &eof)) == ARG_CGROUP_OK &&
           !eof) {
        const char prefix[] = "populated ";
        if (strncmp(line, prefix, sizeof prefix - 1) == 0) {
            if (found || !parse_number(line + sizeof prefix - 1, 1, &value)) {
                result = ARG_CGROUP_BAD_DATA;
                break;
            }
            found = true;
        }
    }
    fclose(file);
    if (result == ARG_CGROUP_OK) {
        if (!found) {
            return ARG_CGROUP_BAD_DATA;
        }
        *populated = value != 0;
    }
    return result;
}

ArgCgroupResult arg_cgroup_read_weight(int root, const char *path,
                                      uint64_t *weight)
{
    if (!weight) {
        return ARG_CGROUP_INVALID;
    }
    FILE *file;
    ArgCgroupResult result = open_file(root, path, "cpu.weight", &file);
    if (result != ARG_CGROUP_OK) {
        return result;
    }

    char line[32];
    bool eof;
    uint64_t value = 0;
    result = read_line(file, line, sizeof line, &eof);
    if (result == ARG_CGROUP_OK) {
        if (eof || !parse_number(line, 10000, &value) || value == 0) {
            result = ARG_CGROUP_BAD_DATA;
        } else {
            result = read_line(file, line, sizeof line, &eof);
            if (result == ARG_CGROUP_OK && !eof) {
                result = ARG_CGROUP_BAD_DATA;
            }
        }
    }
    fclose(file);
    if (result == ARG_CGROUP_OK) {
        *weight = value;
    }
    return result;
}

ArgCgroupResult arg_cgroup_read_pids(int root, const char *path,
                                    pid_t **pids, size_t *count)
{
    if (!pids || !count) {
        return ARG_CGROUP_INVALID;
    }
    FILE *file;
    ArgCgroupResult result = open_file(root, path, "cgroup.procs", &file);
    if (result != ARG_CGROUP_OK) {
        return result;
    }

    pid_t *values = NULL;
    size_t used = 0;
    size_t capacity = 0;
    char line[32];
    bool eof;
    while ((result = read_line(file, line, sizeof line, &eof)) == ARG_CGROUP_OK &&
           !eof) {
        uint64_t value;
        if (!parse_number(line, INT_MAX, &value) || value == 0) {
            result = ARG_CGROUP_BAD_DATA;
            break;
        }
        if (used == capacity) {
            if (capacity > SIZE_MAX / sizeof *values / 2) {
                result = ARG_CGROUP_IO;
                break;
            }
            size_t next = capacity ? capacity * 2 : 16;
            pid_t *grown = realloc(values, next * sizeof *values);
            if (!grown) {
                result = ARG_CGROUP_IO;
                break;
            }
            values = grown;
            capacity = next;
        }
        values[used++] = (pid_t)value;
    }
    fclose(file);
    if (result == ARG_CGROUP_OK) {
        *pids = values;
        *count = used;
    } else {
        free(values);
    }
    return result;
}

/* Unit metadata is read through the type-specific interface. Kernel reads stay
 * relative to an opened mount and never follow cgroup path symlinks.
 */
#define SYSTEMD_DEST "org.freedesktop.systemd1"
#define SYSTEMD_PATH "/org/freedesktop/systemd1"
#define MANAGER_IFACE "org.freedesktop.systemd1.Manager"
#define UNIT_IFACE "org.freedesktop.systemd1.Unit"

struct ArgCgroupManager {
    sd_bus *bus;
    int root_fd;
    char base[ARG_CGROUP_PATH_MAX];
    char owner[97];
    bool slice_start_pending[3];
};

static ArgCgroupResult report(ArgCgroupError *error, ArgCgroupResult result,
                              int number, const char *message)
{
    error->result = result;
    error->system_errno = number;
    snprintf(error->message, sizeof error->message, "%s", message);
    return result;
}

static ArgCgroupResult bus_result(ArgCgroupError *error, int result,
                                  sd_bus_error *bus_error)
{
    ArgCgroupResult mapped = io_result(-result);
    if (sd_bus_error_has_name(bus_error, "org.freedesktop.systemd1.NoSuchUnit") ||
        sd_bus_error_has_name(bus_error, SD_BUS_ERROR_UNKNOWN_OBJECT)) {
        mapped = ARG_CGROUP_MISSING;
    } else if (result == -ENOTCONN || result == -ECONNRESET ||
               result == -ETIMEDOUT || result == -EPIPE || result == -ECONNREFUSED ||
               result == -EHOSTDOWN || result == -ESHUTDOWN ||
               sd_bus_error_has_name(bus_error, SD_BUS_ERROR_NO_REPLY) ||
               sd_bus_error_has_name(bus_error, "org.freedesktop.systemd1.UnitExists") ||
               sd_bus_error_has_name(bus_error, "org.freedesktop.systemd1.TransactionIsDestructive")) {
        mapped = ARG_CGROUP_RETRY;
    }
    return report(error, mapped, -result,
                  bus_error->message ? bus_error->message : strerror(-result));
}

static bool mutation_rejected(const sd_bus_error *error)
{
    return sd_bus_error_has_name(error, SD_BUS_ERROR_ACCESS_DENIED) ||
           sd_bus_error_has_name(error, SD_BUS_ERROR_INVALID_ARGS) ||
           sd_bus_error_has_name(error, "org.freedesktop.systemd1.NoSuchUnit") ||
           sd_bus_error_has_name(error, "org.freedesktop.systemd1.UnitExists");
}

static int get_unit(ArgCgroupManager *manager, const char *name,
                    sd_bus_error *error, sd_bus_message **reply)
{
    return sd_bus_call_method(manager->bus, SYSTEMD_DEST, SYSTEMD_PATH,
                              MANAGER_IFACE, "GetUnit", error, reply, "s", name);
}

static ArgCgroupResult parent_unit_absent(ArgCgroupManager *manager, ArgCgroupError *error)
{
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = get_unit(manager, "arg.slice", &bus_error, &reply);
    ArgCgroupResult result;
    if (sd_bus_error_has_name(&bus_error, "org.freedesktop.systemd1.NoSuchUnit"))
        result = report(error, ARG_CGROUP_OK, 0, "ARG parent Unit absent");
    else if (r < 0)
        result = bus_result(error, r, &bus_error);
    else
        result = report(error, ARG_CGROUP_RETRY, EBUSY, "ARG parent Unit exists");
    sd_bus_message_unref(reply);
    sd_bus_error_free(&bus_error);
    return result;
}

ArgCgroupResult arg_cgroup_confirm_absence(ArgCgroupManager *manager, ArgCgroupError *error)
{
    if (!error)
        return ARG_CGROUP_INVALID;
    if (!manager)
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Manager required");
    ArgCgroupResult result = parent_unit_absent(manager, error);
    if (result != ARG_CGROUP_OK)
        return result;
    FILE *base;
    result = open_file(manager->root_fd, manager->base, ".", &base);
    if (result != ARG_CGROUP_OK)
        return report(error, result, errno, "User Manager cgroup directory");
    struct stat info;
    int r = fstatat(fileno(base), "arg.slice", &info, AT_SYMLINK_NOFOLLOW);
    int number = errno;
    fclose(base);
    if (r == 0)
        return report(error, ARG_CGROUP_RETRY, EBUSY, "ARG parent cgroup exists");
    if (number != ENOENT)
        return report(error, io_result(number), number, "ARG parent cgroup lookup");
    return parent_unit_absent(manager, error);
}

static bool child_path(const char *parent, const char *child)
{
    size_t length = strlen(parent);
    return strncmp(parent, child, length) == 0 && child[length] == '/';
}

static const char *unit_interface(const char *name)
{
    const char *suffix = strrchr(name, '.');
    if (!suffix || strlen(name) >= ARG_CGROUP_NAME_MAX || strchr(name, '/')) {
        return NULL;
    }
    if (strcmp(suffix, ".slice") == 0) {
        return "org.freedesktop.systemd1.Slice";
    }
    if (strcmp(suffix, ".scope") == 0) {
        return "org.freedesktop.systemd1.Scope";
    }
    return NULL;
}

static ArgCgroupResult string_property(ArgCgroupManager *manager,
                                       const char *path, const char *interface,
                                       const char *property, char *output,
                                       size_t capacity, ArgCgroupError *error)
{
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    char *value = NULL;
    int r = sd_bus_get_property_string(manager->bus, SYSTEMD_DEST, path,
                                      interface, property, &bus_error, &value);
    ArgCgroupResult result = ARG_CGROUP_OK;
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
    } else if (strlen(value) >= capacity) {
        result = report(error, ARG_CGROUP_BAD_DATA, EOVERFLOW, property);
    } else {
        strcpy(output, value);
    }
    free(value);
    sd_bus_error_free(&bus_error);
    return result;
}

static ArgCgroupResult bool_property(ArgCgroupManager *manager,
                                     const char *path, const char *interface,
                                     const char *property, bool *output,
                                     ArgCgroupError *error)
{
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    int value;
    int r = sd_bus_get_property_trivial(manager->bus, SYSTEMD_DEST, path,
                                        interface, property, &bus_error, 'b',
                                        &value);
    ArgCgroupResult result = ARG_CGROUP_OK;
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
    } else {
        *output = value != 0;
    }
    sd_bus_error_free(&bus_error);
    return result;
}

ArgCgroupResult arg_cgroup_description(const ArgCgroupManager *manager,
                                       const char *name, char *description,
                                       size_t capacity)
{
    if (!manager || !name || !description || !capacity || !unit_interface(name)) {
        return ARG_CGROUP_INVALID;
    }
    char value[512];
    int length = snprintf(value, sizeof value, "ARG %s %s", manager->owner, name);
    if (length < 0 || (size_t)length >= capacity || (size_t)length >= sizeof value) {
        return ARG_CGROUP_INVALID;
    }
    memcpy(description, value, (size_t)length + 1);
    return ARG_CGROUP_OK;
}

static ArgCgroupResult expected_path(ArgCgroupManager *manager, const char *name,
                                     const char *slice, char *path)
{
    const char *parent = "";
    if (strcmp(name, "arg.slice") == 0 && strcmp(slice, "-.slice") == 0) {
        parent = "";
    } else if ((strcmp(name, "arg-agent.slice") == 0 ||
                strcmp(name, "arg-app.slice") == 0) &&
               strcmp(slice, "arg.slice") == 0) {
        parent = "/arg.slice";
    } else if (strcmp(unit_interface(name), "org.freedesktop.systemd1.Scope") == 0 &&
               (strcmp(slice, "arg-agent.slice") == 0 ||
                strcmp(slice, "arg-app.slice") == 0)) {
        int length = snprintf(path, ARG_CGROUP_PATH_MAX, "%s/arg.slice/%s/%s",
                              manager->base, slice, name);
        return length >= 0 && length < ARG_CGROUP_PATH_MAX ?
               ARG_CGROUP_OK : ARG_CGROUP_INVALID;
    } else {
        return ARG_CGROUP_NOT_OWNED;
    }
    int length = snprintf(path, ARG_CGROUP_PATH_MAX, "%s%s/%s",
                          manager->base, parent, name);
    return length >= 0 && length < ARG_CGROUP_PATH_MAX ?
           ARG_CGROUP_OK : ARG_CGROUP_INVALID;
}

ArgCgroupResult arg_cgroup_observe(ArgCgroupManager *manager, const char *name,
                                  ArgCgroupUnit *unit, ArgCgroupError *error)
{
    if (!error) {
        return ARG_CGROUP_INVALID;
    }
    if (!manager || !name || !unit || !unit_interface(name)) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Expected slice or scope");
    }
    sd_bus_message *reply = NULL;
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    int r = get_unit(manager, name, &bus_error, &reply);
    ArgCgroupResult result = ARG_CGROUP_OK;
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
        goto done;
    }
    const char *object;
    r = sd_bus_message_read(reply, "o", &object);
    if (r <= 0) {
        result = report(error, ARG_CGROUP_BAD_DATA, EPROTO, "GetUnit object path");
        goto done;
    }

    ArgCgroupUnit value = {0};
    strcpy(value.name, name);
    const char *interface = unit_interface(name);
    struct {
        const char *interface;
        const char *property;
        char *output;
        size_t capacity;
    } strings[] = {
        { UNIT_IFACE, "Description", value.description, sizeof value.description },
        { UNIT_IFACE, "ActiveState", value.active_state, sizeof value.active_state },
        { UNIT_IFACE, "SubState", value.sub_state, sizeof value.sub_state },
        { interface, "ControlGroup", value.control_group, sizeof value.control_group },
        { interface, "Slice", value.slice, sizeof value.slice }
    };
    for (size_t i = 0; i < sizeof strings / sizeof strings[0]; ++i) {
        result = string_property(manager, object, strings[i].interface,
                                  strings[i].property, strings[i].output,
                                  strings[i].capacity, error);
        if (result != ARG_CGROUP_OK) {
            goto done;
        }
    }
    result = bool_property(manager, object, UNIT_IFACE, "Transient",
                            &value.transient, error);
    if (result != ARG_CGROUP_OK) {
        goto done;
    }
    result = bool_property(manager, object, interface, "Delegate",
                            &value.delegate, error);
    if (result != ARG_CGROUP_OK) {
        goto done;
    }

    sd_bus_message *identity = NULL;
    r = sd_bus_get_property(manager->bus, SYSTEMD_DEST, object, UNIT_IFACE,
                            "InvocationID", &bus_error, &identity, "ay");
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
    } else {
        const void *bytes;
        size_t length;
        r = sd_bus_message_read_array(identity, 'y', &bytes, &length);
        if (r < 0 || (length != 0 && length != sizeof value.invocation_id)) {
            result = report(error, ARG_CGROUP_BAD_DATA, EPROTO, "InvocationID");
        } else if (length) {
            memcpy(value.invocation_id, bytes, length);
        }
    }
    sd_bus_message_unref(identity);
    if (result != ARG_CGROUP_OK) {
        goto done;
    }

    if (value.control_group[0]) {
        FILE *directory;
        result = open_file(manager->root_fd, value.control_group, ".", &directory);
        if (result != ARG_CGROUP_OK) {
            report(error, result, errno, "ControlGroup directory");
            goto done;
        }
        struct stat status;
        r = fstat(fileno(directory), &status);
        int saved_errno = errno;
        fclose(directory);
        if (r < 0 || !S_ISDIR(status.st_mode)) {
            result = report(error, ARG_CGROUP_IO, saved_errno, "ControlGroup stat");
            goto done;
        }
        value.device = status.st_dev;
        value.inode = status.st_ino;
        char description[sizeof value.description];
        char expected[ARG_CGROUP_PATH_MAX];
        unsigned char zero[16] = {0};
        value.owned = value.transient &&
            strcmp(value.active_state, "active") == 0 &&
            memcmp(value.invocation_id, zero, sizeof zero) != 0 &&
            arg_cgroup_description(manager, name, description, sizeof description) ==
                ARG_CGROUP_OK &&
            strcmp(value.description, description) == 0 &&
            expected_path(manager, name, value.slice, expected) == ARG_CGROUP_OK &&
            strcmp(value.control_group, expected) == 0;
    }
    if (value.owned && strcmp(name, "arg.slice") != 0) {
        ArgCgroupUnit parent;
        result = arg_cgroup_observe(manager, value.slice, &parent, error);
        if (result != ARG_CGROUP_OK) {
            goto done;
        }
        value.owned = parent.owned && !parent.delegate;
    }
    *unit = value;
    report(error, ARG_CGROUP_OK, 0, "Unit observed");
done:
    sd_bus_error_free(&bus_error);
    sd_bus_message_unref(reply);
    return result;
}

static ArgCgroupResult controller_outside(ArgCgroupManager *manager,
                                         ArgCgroupError *error)
{
    FILE *file = fopen("/proc/self/cgroup", "re");
    if (!file) {
        return report(error, io_result(errno), errno, "/proc/self/cgroup");
    }
    char line[ARG_CGROUP_PATH_MAX + 8];
    bool eof;
    ArgCgroupResult result;
    bool found = false;
    while ((result = read_line(file, line, sizeof line, &eof)) == ARG_CGROUP_OK &&
           !eof) {
        if (strncmp(line, "0::", 3) != 0) {
            continue;
        }
        char managed[ARG_CGROUP_PATH_MAX];
        int length = snprintf(managed, sizeof managed, "%s/arg.slice", manager->base);
        if (length < 0 || (size_t)length >= sizeof managed || line[3] != '/') {
            result = ARG_CGROUP_BAD_DATA;
            break;
        }
        found = true;
        if (strcmp(managed, line + 3) == 0 || child_path(managed, line + 3)) {
            result = ARG_CGROUP_DENIED;
            break;
        }
    }
    fclose(file);
    if (result == ARG_CGROUP_OK && !found) {
        result = ARG_CGROUP_UNSUPPORTED;
    }
    return report(error, result, 0, result == ARG_CGROUP_OK ?
                  "Controller outside managed slice" : "Controller cgroup boundary");
}

static ArgCgroupResult ended_unit(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, ArgCgroupError *error)
{
    /* observe() can also return MISSING for a vanished kernel directory or
     * parent. Only an explicit GetUnit/NoSuchUnit proves Unit removal. */
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = get_unit(manager, expected->name, &bus_error, &reply);
    bool absent = sd_bus_error_has_name(&bus_error, "org.freedesktop.systemd1.NoSuchUnit");
    ArgCgroupResult lookup = r < 0 && !absent ? bus_result(error, r, &bus_error) : ARG_CGROUP_OK;
    sd_bus_message_unref(reply); sd_bus_error_free(&bus_error);
    if (lookup != ARG_CGROUP_OK) return lookup;
    if (absent) return ARG_CGROUP_OK;
    ArgCgroupUnit current;
    ArgCgroupResult result = arg_cgroup_observe(manager, expected->name, &current, error);
    if (result == ARG_CGROUP_MISSING)
        return report(error, ARG_CGROUP_RETRY, ESTALE, "Scope Unit existence became uncertain");
    if (result != ARG_CGROUP_OK) return result;
    unsigned char zero[16] = {0};
    if (!current.transient || current.delegate ||
        strcmp(current.description, expected->description) || strcmp(current.slice, expected->slice) ||
        (memcmp(expected->invocation_id, zero, 16) && memcmp(current.invocation_id, zero, 16) &&
         memcmp(current.invocation_id, expected->invocation_id, 16)))
        return report(error, ARG_CGROUP_NOT_OWNED, ESTALE, "Ended scope identity changed");
    if (strcmp(current.active_state, "inactive") && strcmp(current.active_state, "failed"))
        return report(error, ARG_CGROUP_RETRY, EBUSY, "Scope Unit not inactive");
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_confirm_scope_end(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, ArgCgroupError *error)
{
    if (!error) return ARG_CGROUP_INVALID;
    if (!manager || !expected || !memchr(expected->name, 0, sizeof expected->name) ||
        !memchr(expected->slice, 0, sizeof expected->slice) ||
        !memchr(expected->description, 0, sizeof expected->description) ||
        !memchr(expected->control_group, 0, sizeof expected->control_group) ||
        !unit_interface(expected->name) ||
        strcmp(unit_interface(expected->name), "org.freedesktop.systemd1.Scope"))
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Registered scope required");
    char description[256], path[ARG_CGROUP_PATH_MAX];
    if (arg_cgroup_description(manager, expected->name, description, sizeof description) != ARG_CGROUP_OK ||
        strcmp(description, expected->description) ||
        expected_path(manager, expected->name, expected->slice, path) != ARG_CGROUP_OK ||
        (expected->control_group[0] && strcmp(path, expected->control_group)))
        return report(error, ARG_CGROUP_NOT_OWNED, EPERM, "Registered scope binding");
    ArgCgroupResult result = ended_unit(manager, expected, error);
    if (result != ARG_CGROUP_OK) return result;
    FILE *directory = NULL;
    result = open_file(manager->root_fd, path, ".", &directory);
    if (result == ARG_CGROUP_OK) {
        struct stat pinned;
        bool same = fstat(fileno(directory), &pinned) == 0 &&
            (!expected->inode || (pinned.st_dev == expected->device && pinned.st_ino == expected->inode));
        fclose(directory);
        if (!same) return report(error, ARG_CGROUP_NOT_OWNED, ESTALE, "Ended cgroup replaced");
        bool populated = true;
        pid_t *pids = NULL; size_t count = 0;
        result = arg_cgroup_read_populated(manager->root_fd, path, &populated);
        if (result != ARG_CGROUP_OK) return report(error, result, errno, "Ended scope occupancy");
        result = arg_cgroup_read_pids(manager->root_fd, path, &pids, &count);
        free(pids);
        if (result != ARG_CGROUP_OK) return report(error, result, errno, "Ended scope PIDs");
        if (populated || count) return report(error, ARG_CGROUP_RETRY, EBUSY, "Scope remains occupied");
    } else if (result != ARG_CGROUP_MISSING) {
        return report(error, result, errno, "Ended scope kernel directory");
    }
    result = ended_unit(manager, expected, error);
    if (result != ARG_CGROUP_OK) return result;
    return report(error, ARG_CGROUP_OK, 0, "Inactive/removed Unit and empty/absent scope verified");
}

static ArgCgroupResult cpu_enabled(ArgCgroupManager *manager, const char *path,
                                   const char *name, ArgCgroupError *error)
{
    FILE *file;
    ArgCgroupResult result = open_file(manager->root_fd, path, name, &file);
    if (result != ARG_CGROUP_OK) {
        return report(error, result, errno, name);
    }
    char line[4096];
    bool eof;
    result = read_line(file, line, sizeof line, &eof);
    fclose(file);
    if (result != ARG_CGROUP_OK || eof) {
        return report(error, ARG_CGROUP_BAD_DATA, 0, name);
    }
    char *save;
    for (char *word = strtok_r(line, " ", &save); word;
         word = strtok_r(NULL, " ", &save)) {
        if (strcmp(word, "cpu") == 0) {
            return report(error, ARG_CGROUP_OK, 0, "CPU controller available");
        }
    }
    return report(error, ARG_CGROUP_UNSUPPORTED, 0, name);
}

/* Decode the escape sequences used in /proc/self/mountinfo. */
static bool decode_mount(char *path)
{
    char *output = path;
    for (char *input = path; *input; ++input) {
        if (*input == '\\') {
            if (strncmp(input, "\\040", 4) == 0) {
                *output++ = ' ';
            } else if (strncmp(input, "\\011", 4) == 0) {
                *output++ = '\t';
            } else if (strncmp(input, "\\012", 4) == 0) {
                *output++ = '\n';
            } else if (strncmp(input, "\\134", 4) == 0) {
                *output++ = '\\';
            } else {
                return false;
            }
            input += 3;
        } else {
            *output++ = *input;
        }
    }
    *output = '\0';
    return true;
}

static ArgCgroupResult open_mount(ArgCgroupManager *manager, ArgCgroupError *error)
{
    FILE *file = fopen("/proc/self/mountinfo", "re");
    if (!file) {
        return report(error, io_result(errno), errno, "/proc/self/mountinfo");
    }
    char *line = NULL;
    size_t capacity = 0;
    ArgCgroupResult result = ARG_CGROUP_UNSUPPORTED;
    while (getline(&line, &capacity, file) >= 0) {
        if (!strstr(line, " - cgroup2 ")) {
            continue;
        }
        char root[ARG_CGROUP_PATH_MAX];
        char mount[ARG_CGROUP_PATH_MAX];
        if (sscanf(line, "%*s %*s %*s %4095s %4095s", root, mount) != 2 ||
            strcmp(root, "/") != 0 || !decode_mount(mount)) {
            continue;
        }
        manager->root_fd = open(mount, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (manager->root_fd < 0) {
            result = io_result(errno);
            break;
        }
        struct statfs filesystem;
        if (fstatfs(manager->root_fd, &filesystem) < 0 ||
            filesystem.f_type != CGROUP2_SUPER_MAGIC) {
            result = ARG_CGROUP_UNSUPPORTED;
            break;
        }
        result = ARG_CGROUP_OK;
        break;
    }
    if (ferror(file)) {
        result = io_result(errno);
    }
    free(line);
    fclose(file);
    return report(error, result, 0, "cgroup v2 mount");
}

ArgCgroupResult arg_cgroup_open(const char *owner, ArgCgroupManager **output,
                                ArgCgroupError *error)
{
    if (!error) {
        return ARG_CGROUP_INVALID;
    }
    if (!owner || !output || !*owner || strlen(owner) > 96) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Owner identifier");
    }
    for (const char *p = owner; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) {
            return report(error, ARG_CGROUP_INVALID, EINVAL, "Owner identifier");
        }
    }
    if (geteuid() == 0 || getuid() != geteuid()) {
        return report(error, ARG_CGROUP_DENIED, EPERM, "Ordinary user required");
    }
    ArgCgroupManager *manager = calloc(1, sizeof *manager);
    if (!manager) {
        return report(error, ARG_CGROUP_IO, ENOMEM, "Manager allocation");
    }
    manager->root_fd = -1;
    strcpy(manager->owner, owner);
    ArgCgroupResult result = open_mount(manager, error);
    if (result != ARG_CGROUP_OK) {
        goto fail;
    }
    int r = sd_bus_open_user(&manager->bus);
    if (r < 0) {
        sd_bus_error empty = SD_BUS_ERROR_NULL;
        result = bus_result(error, r, &empty);
        goto fail;
    }
    sd_bus_creds *credentials = NULL;
    r = sd_bus_get_name_creds(manager->bus, SYSTEMD_DEST, SD_BUS_CREDS_EUID,
                              &credentials);
    uid_t uid;
    if (r >= 0) {
        r = sd_bus_creds_get_euid(credentials, &uid);
    }
    sd_bus_creds_unref(credentials);
    if (r < 0 || uid != geteuid()) {
        result = report(error, ARG_CGROUP_DENIED, r < 0 ? -r : EPERM,
                         "User Manager owner UID");
        goto fail;
    }
    result = string_property(manager, SYSTEMD_PATH, MANAGER_IFACE, "ControlGroup",
                              manager->base, sizeof manager->base, error);
    if (result != ARG_CGROUP_OK) {
        goto fail;
    }
    if (!manager->base[0] || manager->base[0] != '/') {
        result = report(error, ARG_CGROUP_UNSUPPORTED, 0, "User Manager cgroup");
        goto fail;
    }
    result = controller_outside(manager, error);
    if (result != ARG_CGROUP_OK) {
        goto fail;
    }
    result = cpu_enabled(manager, manager->base, "cgroup.controllers", error);
    if (result != ARG_CGROUP_OK) {
        goto fail;
    }
    uint64_t weight;
    result = arg_cgroup_read_weight(manager->root_fd, manager->base, &weight);
    if (result != ARG_CGROUP_OK) {
        report(error, result, errno, "User Manager CPU controller activation");
        goto fail;
    }
    *output = manager;
    return report(error, ARG_CGROUP_OK, 0, "User Manager connected");
fail:
    arg_cgroup_close(manager);
    return result;
}

void arg_cgroup_close(ArgCgroupManager *manager)
{
    if (manager) {
        sd_bus_unref(manager->bus);
        if (manager->root_fd >= 0) {
            close(manager->root_fd);
        }
        free(manager);
    }
}

static int append_weight(sd_bus_message *message, uint64_t weight)
{
    return sd_bus_message_append(message, "(sv)", "CPUWeight", "t", weight);
}

static ArgCgroupResult create_slice(ArgCgroupManager *manager, const char *name,
                                    uint64_t weight, bool *pending, ArgCgroupError *error)
{
    char description[256];
    if (arg_cgroup_description(manager, name, description, sizeof description) !=
        ARG_CGROUP_OK) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Slice description");
    }
    sd_bus_message *message = NULL;
    sd_bus_message *reply = NULL;
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    int r = sd_bus_message_new_method_call(manager->bus, &message, SYSTEMD_DEST,
                                            SYSTEMD_PATH, MANAGER_IFACE,
                                            "StartTransientUnit");
    if (r >= 0) {
        r = sd_bus_message_append(message, "ss", name, "fail");
    }
    if (r >= 0) {
        r = sd_bus_message_open_container(message, 'a', "(sv)");
    }
    if (r >= 0) {
        r = sd_bus_message_append(message, "(sv)", "Description", "s", description);
    }
    if (r >= 0) {
        r = append_weight(message, weight);
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(message);
    }
    if (r >= 0) {
        r = sd_bus_message_append(message, "a(sa(sv))", 0);
    }
    if (r >= 0) {
        r = sd_bus_call(manager->bus, message, 0, &bus_error, &reply);
        if (r >= 0 || !mutation_rejected(&bus_error))
            *pending = true;
    }
    ArgCgroupResult result;
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
    } else {
        const char *job;
        r = sd_bus_message_read(reply, "o", &job);
        result = report(error, r > 0 ? ARG_CGROUP_OK : ARG_CGROUP_BAD_DATA,
                         0, "Slice start request accepted; observe activation");
    }
    sd_bus_message_unref(reply);
    sd_bus_message_unref(message);
    sd_bus_error_free(&bus_error);
    return result;
}

bool arg_cgroup_slice_start_pending(const ArgCgroupManager *manager)
{
    return manager->slice_start_pending[0] || manager->slice_start_pending[1] ||
           manager->slice_start_pending[2];
}

ArgCgroupResult arg_cgroup_ensure_slices(ArgCgroupManager *manager,
                                        uint64_t parent_weight,
                                        ArgWeights weights,
                                        ArgCgroupError *error)
{
    if (!error) {
        return ARG_CGROUP_INVALID;
    }
    if (!manager || parent_weight < 1 || parent_weight > 10000 ||
        weights.agent < 1 || weights.agent > 10000 ||
        weights.app < 1 || weights.app > 10000) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "CPUWeight range");
    }
    ArgCgroupResult result = controller_outside(manager, error);
    if (result != ARG_CGROUP_OK) {
        return result;
    }
    const char *names[] = { "arg.slice", "arg-agent.slice", "arg-app.slice" };
    const uint64_t values[] = { parent_weight, weights.agent, weights.app };
    for (size_t i = 0; i < 3; ++i) {
        ArgCgroupUnit unit;
        result = arg_cgroup_observe(manager, names[i], &unit, error);
        if (result == ARG_CGROUP_MISSING) {
            result = create_slice(manager, names[i], values[i],
                                  &manager->slice_start_pending[i], error);
            if (result != ARG_CGROUP_OK) {
                return result;
            }
            result = arg_cgroup_observe(manager, names[i], &unit, error);
            if (result == ARG_CGROUP_MISSING) {
                return report(error, ARG_CGROUP_RETRY, EAGAIN,
                              "Slice start accepted; awaiting Unit");
            }
        }
        if (result != ARG_CGROUP_OK) {
            return result;
        }
        if (strcmp(unit.active_state, "activating") == 0) {
            return report(error, ARG_CGROUP_RETRY, EAGAIN, "Slice activating");
        }
        if (!unit.owned || unit.delegate) {
            return report(error, ARG_CGROUP_NOT_OWNED, EPERM, "Slice ownership");
        }
        manager->slice_start_pending[i] = false;
        uint64_t observed_weight;
        result = arg_cgroup_read_weight(manager->root_fd, unit.control_group,
                                        &observed_weight);
        if (result != ARG_CGROUP_OK) {
            return report(error, result, errno, "Slice CPUWeight observation");
        }
    }
    char parent[ARG_CGROUP_PATH_MAX];
    int length = snprintf(parent, sizeof parent, "%s/arg.slice", manager->base);
    if (length < 0 || (size_t)length >= sizeof parent) {
        return report(error, ARG_CGROUP_INVALID, ENAMETOOLONG, "Slice hierarchy");
    }
    result = cpu_enabled(manager, manager->base, "cgroup.subtree_control", error);
    if (result == ARG_CGROUP_OK) {
        result = cpu_enabled(manager, parent, "cgroup.subtree_control", error);
    }
    return result;
}

static ArgCgroupResult revalidate(ArgCgroupManager *manager,
                                  const ArgCgroupUnit *expected,
                                  ArgCgroupError *error)
{
    if (!manager || !expected ||
        !memchr(expected->name, 0, sizeof expected->name) ||
        !memchr(expected->control_group, 0, sizeof expected->control_group)) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Unit snapshot");
    }
    ArgCgroupResult result = controller_outside(manager, error);
    if (result != ARG_CGROUP_OK) {
        return result;
    }
    ArgCgroupUnit current;
    result = arg_cgroup_observe(manager, expected->name, &current, error);
    if (result != ARG_CGROUP_OK) {
        return result;
    }
    if (strcmp(current.active_state, "inactive") == 0) {
        return report(error, ARG_CGROUP_INACTIVE, 0, "Inactive Unit");
    }
    if (!expected->owned || !current.owned ||
        strcmp(expected->control_group, current.control_group) != 0 ||
        memcmp(expected->invocation_id, current.invocation_id, 16) != 0 ||
        expected->device != current.device || expected->inode != current.inode) {
        return report(error, ARG_CGROUP_NOT_OWNED, EPERM, "Unit identity changed");
    }
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_sample(ArgCgroupManager *manager,
                                 const ArgCgroupUnit *expected,
                                 ArgCgroupSample *sample, ArgCgroupError *error)
{
    if (!error) {
        return ARG_CGROUP_INVALID;
    }
    if (!sample) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Sample output");
    }
    ArgCgroupResult result = revalidate(manager, expected, error);
    if (result != ARG_CGROUP_OK) {
        return result;
    }
    ArgCgroupSample value = {0};
    result = arg_cgroup_read_populated(manager->root_fd, expected->control_group,
                                       &value.populated);
    if (result == ARG_CGROUP_OK) {
        result = arg_cgroup_read_weight(manager->root_fd, expected->control_group,
                                        &value.weight);
    }
    if (result == ARG_CGROUP_OK) {
        result = arg_cgroup_read_pids(manager->root_fd, expected->control_group,
                                      &value.pids, &value.count);
    }
    if (result != ARG_CGROUP_OK) {
        return report(error, result, errno, "Kernel cgroup sample");
    }
    result = revalidate(manager, expected, error);
    if (result != ARG_CGROUP_OK) {
        free(value.pids);
        return result;
    }
    *sample = value;
    return report(error, ARG_CGROUP_OK, 0, "Kernel cgroup sampled");
}

/* Stop a slice only after its child Units have been handled individually. */
static ArgCgroupResult slice_is_empty(ArgCgroupManager *manager,
                                      const ArgCgroupUnit *slice,
                                      ArgCgroupError *error)
{
    bool populated;
    ArgCgroupResult result = arg_cgroup_read_populated(manager->root_fd,
                                                       slice->control_group,
                                                       &populated);
    if (result != ARG_CGROUP_OK) {
        return report(error, result, errno, "Slice occupancy unknown");
    }
    if (populated) {
        return report(error, ARG_CGROUP_RETRY, EBUSY, "Slice is populated");
    }
    sd_bus_message *reply = NULL;
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(manager->bus, SYSTEMD_DEST, SYSTEMD_PATH,
                               MANAGER_IFACE, "ListUnits", &bus_error, &reply, "");
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
        goto done;
    }
    r = sd_bus_message_enter_container(reply, 'a', "(ssssssouso)");
    if (r <= 0) {
        result = report(error, ARG_CGROUP_BAD_DATA, EPROTO, "ListUnits array");
        goto done;
    }
    const char *name, *description, *load, *active, *sub, *following, *path;
    const char *job_type, *job_path;
    uint32_t job;
    while ((r = sd_bus_message_read(reply, "(ssssssouso)", &name, &description,
              &load, &active, &sub, &following, &path, &job, &job_type,
              &job_path)) > 0) {
        const char *suffix = strrchr(name, '.');
        const struct { const char *suffix; const char *interface; } types[] = {
            { ".slice", "org.freedesktop.systemd1.Slice" },
            { ".scope", "org.freedesktop.systemd1.Scope" },
            { ".service", "org.freedesktop.systemd1.Service" },
            { ".socket", "org.freedesktop.systemd1.Socket" },
            { ".mount", "org.freedesktop.systemd1.Mount" },
            { ".swap", "org.freedesktop.systemd1.Swap" }
        };
        for (size_t i = 0; suffix && i < sizeof types / sizeof types[0]; ++i) {
            if (strcmp(suffix, types[i].suffix) != 0) {
                continue;
            }
            char parent[ARG_CGROUP_NAME_MAX];
            result = string_property(manager, path, types[i].interface, "Slice",
                                      parent, sizeof parent, error);
            if (result != ARG_CGROUP_OK) {
                goto done;
            }
            if (strcmp(parent, slice->name) == 0) {
                result = report(error, ARG_CGROUP_RETRY, EBUSY,
                                "Slice still contains a child Unit");
                goto done;
            }
        }
    }
    if (r < 0) {
        result = report(error, ARG_CGROUP_BAD_DATA, EPROTO, "ListUnits record");
    }
done:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&bus_error);
    return result;
}

ArgCgroupResult arg_cgroup_stop(ArgCgroupManager *manager,
                               const ArgCgroupUnit *expected,
                               ArgCgroupError *error)
{
    if (!error) {
        return ARG_CGROUP_INVALID;
    }
    ArgCgroupResult result = revalidate(manager, expected, error);
    if (result != ARG_CGROUP_OK) {
        return result;
    }
    if (strcmp(unit_interface(expected->name),
               "org.freedesktop.systemd1.Slice") == 0) {
        result = slice_is_empty(manager, expected, error);
        if (result != ARG_CGROUP_OK) {
            return result;
        }
        result = revalidate(manager, expected, error);
        if (result != ARG_CGROUP_OK) {
            return result;
        }
    }
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(manager->bus, SYSTEMD_DEST, SYSTEMD_PATH,
                               MANAGER_IFACE, "StopUnit", &bus_error, &reply,
                               "ss", expected->name, "fail");
    if (r < 0) {
        result = bus_result(error, r, &bus_error);
    } else {
        const char *job;
        r = sd_bus_message_read(reply, "o", &job);
        result = report(error, r > 0 ? ARG_CGROUP_OK : ARG_CGROUP_BAD_DATA,
                         0, "Stop request accepted; completion unknown");
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&bus_error);
    return result;
}

ArgCgroupResult arg_cgroup_set_weight(ArgCgroupManager *manager,
                                     const ArgCgroupUnit *expected,
                                     uint64_t weight, ArgCgroupError *error)
{
    bool sent;
    return arg_cgroup_set_weight_tracked(manager, expected, weight, &sent, error);
}

static ArgCgroupResult attach_identity(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, bool owned, ArgCgroupError *error)
{
    if (!expected || !memchr(expected->name, 0, sizeof expected->name) ||
        !memchr(expected->control_group, 0, sizeof expected->control_group))
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Attach Unit snapshot");
    ArgCgroupUnit current;
    ArgCgroupResult result = arg_cgroup_observe(manager, expected->name, &current, error);
    if (result != ARG_CGROUP_OK) return result;
    if (strcmp(current.active_state, "active") || !current.transient || current.delegate ||
        expected->delegate || !expected->transient ||
        (owned && (!expected->owned || !current.owned)) ||
        strcmp(expected->control_group, current.control_group) ||
        memcmp(expected->invocation_id, current.invocation_id, 16) ||
        expected->device != current.device || expected->inode != current.inode)
        return report(error, ARG_CGROUP_NOT_OWNED, ESTALE, "Attach Unit identity changed");
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_attach_one(ArgCgroupManager *manager,
    const ArgCgroupUnit *destination, const ArgCgroupUnit *source, pid_t pid,
    bool (*guard)(void *), void *context, bool *may_have_sent, ArgCgroupError *error)
{
    if (may_have_sent) *may_have_sent = false;
    if (!error) return ARG_CGROUP_INVALID;
    if (!manager || !destination || !source || !guard || !may_have_sent || pid <= 0 ||
        !memchr(destination->name, 0, sizeof destination->name) ||
        !unit_interface(destination->name) ||
        strcmp(unit_interface(destination->name), "org.freedesktop.systemd1.Scope"))
        return report(error, ARG_CGROUP_INVALID, EINVAL, "Attach destination/PID/guard");
    ArgCgroupResult result = controller_outside(manager, error);
    if (result == ARG_CGROUP_OK) result = attach_identity(manager, destination, true, error);
    if (result == ARG_CGROUP_OK) result = attach_identity(manager, source, false, error);
    if (result != ARG_CGROUP_OK) return result;
    /* systemd 255 AttachProcessesToUnit requires Delegate=yes, while ARG's
     * owned scopes deliberately remain non-delegated. Use the cgroup-v2
     * migration interface with EXISTING ordinary-user permissions. Never
     * chmod/chown, change delegation, or retry through elevated privileges.
     * The directory/file descriptors pin the observed kernel destination. */
    FILE *directory = NULL;
    result = open_file(manager->root_fd, destination->control_group, ".", &directory);
    if (result != ARG_CGROUP_OK) return report(error, result, errno, "Attach directory");
    struct stat pinned;
    if (fstat(fileno(directory), &pinned) < 0 || pinned.st_dev != destination->device ||
        pinned.st_ino != destination->inode) {
        fclose(directory);
        return report(error, ARG_CGROUP_NOT_OWNED, ESTALE, "Attach directory identity changed");
    }
    int fd = open_at(fileno(directory), "cgroup.procs", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        int saved = errno;
        fclose(directory);
        return report(error, io_result(saved), saved, "Attach cgroup.procs access");
    }
    if (!guard(context)) {
        close(fd); fclose(directory);
        return report(error, ARG_CGROUP_RETRY, ESTALE, "Attach tracker/PID guard failed");
    }
    char command[32];
    int length = snprintf(command, sizeof command, "%ld\n", (long)pid);
    *may_have_sent = true;
    ssize_t written = write(fd, command, (size_t)length);
    int saved = errno;
    close(fd); fclose(directory);
    /* Never write the remainder of a partial PID or blindly repeat EINTR.
     * A failed/uncertain write must be resolved by observing membership. */
    result = written < 0 ? report(error, io_result(saved), saved, "Attach cgroup.procs write") :
        written != length ? report(error, ARG_CGROUP_IO, EIO, "Partial cgroup.procs write") :
        report(error, ARG_CGROUP_OK, 0, "PID migration written; membership verification required");
    return result;
}

ArgCgroupResult arg_cgroup_set_weight_tracked(ArgCgroupManager *manager,
    const ArgCgroupUnit *expected, uint64_t weight, bool *may_have_sent,
    ArgCgroupError *error)
{
    if (!may_have_sent) return ARG_CGROUP_INVALID;
    *may_have_sent = false;
    if (!error) {
        return ARG_CGROUP_INVALID;
    }
    if (weight < 1 || weight > 10000) {
        return report(error, ARG_CGROUP_INVALID, EINVAL, "CPUWeight range");
    }
    ArgCgroupResult result = revalidate(manager, expected, error);
    if (result != ARG_CGROUP_OK) {
        return result;
    }
    sd_bus_message *message = NULL;
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    int r = sd_bus_message_new_method_call(manager->bus, &message, SYSTEMD_DEST,
                                            SYSTEMD_PATH, MANAGER_IFACE,
                                            "SetUnitProperties");
    if (r >= 0) {
        r = sd_bus_message_append(message, "sb", expected->name, 1);
    }
    if (r >= 0) {
        r = sd_bus_message_open_container(message, 'a', "(sv)");
    }
    if (r >= 0) {
        r = append_weight(message, weight);
    }
    if (r >= 0) {
        r = sd_bus_message_close_container(message);
    }
    if (r >= 0) {
        *may_have_sent = true;
        r = sd_bus_call(manager->bus, message, 0, &bus_error, NULL);
        if (r < 0 && mutation_rejected(&bus_error))
            *may_have_sent = false;
    }
    result = r < 0 ? bus_result(error, r, &bus_error) :
        report(error, ARG_CGROUP_OK, 0, "Weight request accepted; applied value unknown");
    sd_bus_message_unref(message);
    sd_bus_error_free(&bus_error);
    return result;
}
