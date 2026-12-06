#define _GNU_SOURCE
#include "app_scope.h"
#include "cgroup_manager_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct {
    pid_t parent;
    uid_t uid;
    uint64_t start;
    dev_t device;
    ino_t inode;
    char cgroup[ARG_CGROUP_PATH_MAX];
} ScopePid;

typedef struct {
    const ArgAppScopeTracker *tracker;
    ArgAppScopeTarget target;
    ArgAppScopeReport *out;
    const char *expected_cgroup;
    int pidfd;
} ScopeCheck;

static ArgResult as_failure(ArgAppScopeReport *out, ArgResult result,
    ArgAppScopeStage stage, int number)
{
    out->result = result;
    out->stage = stage;
    out->system_errno = number;
    out->state = ARG_INSTANCE_UNKNOWN;
    out->membership_verified = false;
    return result;
}

static bool as_id(ArgInstanceId a, ArgInstanceId b)
{
    return a.words[0] == b.words[0] && a.words[1] == b.words[1];
}

static bool as_unit_strings(const ArgCgroupUnit *unit)
{
    return memchr(unit->name, 0, sizeof unit->name) &&
        memchr(unit->description, 0, sizeof unit->description) &&
        memchr(unit->control_group, 0, sizeof unit->control_group) &&
        memchr(unit->slice, 0, sizeof unit->slice) &&
        memchr(unit->active_state, 0, sizeof unit->active_state);
}

static bool as_same_unit(const ArgCgroupUnit *a, const ArgCgroupUnit *b)
{
    return as_unit_strings(a) && as_unit_strings(b) &&
        a->device == b->device && a->inode == b->inode &&
        !memcmp(a->invocation_id, b->invocation_id, sizeof a->invocation_id) &&
        !strcmp(a->name, b->name) && !strcmp(a->slice, b->slice) &&
        !strcmp(a->description, b->description) &&
        !strcmp(a->control_group, b->control_group);
}

static bool as_active(const ArgCgroupUnit *unit)
{
    const unsigned char zero[16] = {0};
    return as_unit_strings(unit) && unit->transient && !unit->delegate &&
        !strcmp(unit->active_state, "active") && unit->control_group[0] == '/' &&
        unit->inode && memcmp(unit->invocation_id, zero, sizeof zero);
}

static bool as_target(const ArgAppScopeTarget *target, ArgInstanceId id)
{
    char name[ARG_CGROUP_NAME_MAX];
    snprintf(name, sizeof name, "arg-chrome-%016llx%016llx.scope",
        (unsigned long long)id.words[0], (unsigned long long)id.words[1]);
    return as_id(target->id, id) && (id.words[0] || id.words[1]) &&
        memchr(target->program, 0, sizeof target->program) &&
        !strcmp(target->program, "chrome") && target->group == ARG_GROUP_APP &&
        (target->state == ARG_INSTANCE_STARTING || target->state == ARG_INSTANCE_RUNNING ||
         target->state == ARG_INSTANCE_UNKNOWN) &&
        target->direct_child_unreaped && target->pid > 0 && target->pid != getpid() &&
        target->start_time && target->native_inode && target->scope_generation &&
        as_active(&target->scope) && target->scope.owned &&
        !strcmp(target->scope.name, name) && !strcmp(target->scope.slice, "arg-app.slice");
}

static int as_text(const char *name, char *text, size_t capacity)
{
    int fd = open(name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    size_t used = 0;
    int number = 0;
    while (used < capacity - 1) {
        ssize_t n = read(fd, text + used, capacity - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { number = errno; break; }
        if (!n) break;
        used += (size_t)n;
    }
    if (!number && used == capacity - 1) number = EOVERFLOW;
    close(fd);
    if (number) { errno = number; return -1; }
    text[used] = 0;
    return 0;
}

static int as_stat(pid_t pid, pid_t *parent, uint64_t *start)
{
    char name[64], text[4096];
    snprintf(name, sizeof name, "/proc/%ld/stat", (long)pid);
    if (as_text(name, text, sizeof text) < 0) return -1;
    char *end = strrchr(text, ')');
    if (!end || end[1] != ' ') { errno = EPROTO; return -1; }
    char state;
    long ppid;
    if (sscanf(end + 2, "%c %ld", &state, &ppid) != 2 || ppid < 0) {
        errno = EPROTO; return -1;
    }
    if (state == 'Z' || state == 'X' || state == 'x') { errno = ESRCH; return -1; }
    char *cursor = end + 2, *value = NULL;
    for (unsigned field = 3; field <= 22; ++field) {
        value = strsep(&cursor, " ");
        if (!value || !*value) { errno = EPROTO; return -1; }
    }
    char *tail;
    errno = 0;
    unsigned long long ticks = strtoull(value, &tail, 10);
    if (errno || *tail || !ticks) { errno = EPROTO; return -1; }
    *parent = (pid_t)ppid; *start = ticks;
    return 0;
}

static int as_process(pid_t pid, ScopePid *out)
{
    ScopePid value = {0};
    char name[64], text[8192];
    if (as_stat(pid, &value.parent, &value.start) < 0) return -1;
    snprintf(name, sizeof name, "/proc/%ld/status", (long)pid);
    if (as_text(name, text, sizeof text) < 0) return -1;
    bool uid_found = false;
    for (char *cursor = text, *line; (line = strsep(&cursor, "\n"));) {
        if (strncmp(line, "Uid:", 4)) continue;
        unsigned long real, effective, saved, filesystem;
        if (sscanf(line + 4, "%lu %lu %lu %lu", &real, &effective, &saved, &filesystem) != 4 ||
            effective != (uid_t)effective) { errno = EPROTO; return -1; }
        value.uid = (uid_t)effective; uid_found = true;
    }
    if (!uid_found) { errno = EPROTO; return -1; }
    struct stat executable;
    snprintf(name, sizeof name, "/proc/%ld/exe", (long)pid);
    if (stat(name, &executable) < 0) return -1;
    value.device = executable.st_dev; value.inode = executable.st_ino;
    snprintf(name, sizeof name, "/proc/%ld/cgroup", (long)pid);
    if (as_text(name, text, sizeof text) < 0) return -1;
    bool group_found = false;
    for (char *cursor = text, *line; (line = strsep(&cursor, "\n"));) {
        if (strncmp(line, "0::/", 4)) continue;
        if (group_found || strlen(line + 3) >= sizeof value.cgroup) {
            errno = EPROTO; return -1;
        }
        strcpy(value.cgroup, line + 3); group_found = true;
    }
    pid_t parent;
    uint64_t start;
    if (!group_found) { errno = ENOTSUP; return -1; }
    if (as_stat(pid, &parent, &start) < 0) return -1;
    if (parent != value.parent || start != value.start) { errno = ESTALE; return -1; }
    *out = value;
    return 0;
}

/* Latest tracker lookup and direct-child identity are checked at the actual
 * send boundary. Without the sole reaper, a numeric-PID attachment is unsafe. */
static bool as_guard(void *context)
{
    ScopeCheck *check = context;
    const ArgAppScopeTarget *expected = &check->target;
    ArgAppScopeTarget latest;
    if (check->tracker->read(check->tracker->context, expected->id, &latest) != ARG_OK ||
        !as_target(&latest, expected->id) || latest.pid != expected->pid ||
        latest.start_time != expected->start_time ||
        latest.scope_generation != expected->scope_generation ||
        latest.native_device != expected->native_device || latest.native_inode != expected->native_inode ||
        !as_same_unit(&latest.scope, &expected->scope)) {
        as_failure(check->out, ARG_UNAVAILABLE, ARG_APP_SCOPE_TRACKER, ESTALE);
        return false;
    }
    ScopePid process;
    struct pollfd fd = {.fd = check->pidfd, .events = POLLIN};
    int ready = poll(&fd, 1, 0);
    if (ready != 0 || as_process(expected->pid, &process) < 0) {
        as_failure(check->out, ARG_UNAVAILABLE, ARG_APP_SCOPE_PID, ready > 0 ? ESRCH : errno);
        return false;
    }
    if (process.uid != geteuid() || process.parent != getpid() ||
        process.start != expected->start_time || process.device != expected->native_device ||
        process.inode != expected->native_inode ||
        strcmp(process.cgroup, check->expected_cgroup)) {
        as_failure(check->out, ARG_UNAVAILABLE, ARG_APP_SCOPE_PID, ESTALE);
        return false;
    }
    return true;
}

static ArgResult as_verify(ArgCgroupManager *manager, ScopeCheck *check)
{
    ArgAppScopeReport *out = check->out;
    ArgCgroupSample sample = {0};
    ArgCgroupResult result = arg_cgroup_sample(manager, &check->target.scope, &sample, &out->error);
    if (result != ARG_CGROUP_OK)
        return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_VERIFY, out->error.system_errno);
    bool member = false;
    for (size_t i = 0; i < sample.count; ++i) if (sample.pids[i] == check->target.pid) member = true;
    bool populated = sample.populated;
    free(sample.pids);
    ArgCgroupUnit current;
    if (arg_cgroup_observe(manager, check->target.scope.name, &current, &out->error) != ARG_CGROUP_OK ||
        !as_active(&current) || !current.owned || !as_same_unit(&current, &check->target.scope))
        return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_VERIFY, ESTALE);
    check->expected_cgroup = check->target.scope.control_group;
    if (!as_guard(check)) return out->result;
    if (!member || !populated) return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_VERIFY, EAGAIN);
    out->membership_verified = true;
    out->result = ARG_OK; out->state = ARG_INSTANCE_RUNNING;
    out->stage = ARG_APP_SCOPE_NONE; out->system_errno = 0;
    return ARG_OK;
}

ArgResult arg_app_scope_reconcile(ArgCgroupManager *manager,
    const ArgAppScopeTracker *tracker, ArgInstanceId id, ArgAppScopeReport *out)
{
    if (!out) return ARG_INVALID;
    *out = (ArgAppScopeReport){.id = id};
    if (!manager || !tracker || !tracker->read || !(id.words[0] || id.words[1]))
        return as_failure(out, ARG_INVALID, ARG_APP_SCOPE_TRACKER, EINVAL);
    if (geteuid() == 0 || getuid() != geteuid())
        return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_PID, EPERM);
    ScopeCheck check = {.tracker = tracker, .out = out, .pidfd = -1};
    ArgResult found = tracker->read(tracker->context, id, &check.target);
    if (found != ARG_OK) return as_failure(out, found, ARG_APP_SCOPE_TRACKER, 0);
    ArgAppScopeTarget *target = &check.target;
    if (!memchr(target->program, 0, sizeof target->program))
        return as_failure(out, ARG_INVALID, ARG_APP_SCOPE_TRACKER, EINVAL);
    if (strcmp(target->program, "chrome"))
        return as_failure(out, ARG_UNSUPPORTED, ARG_APP_SCOPE_TRACKER, ENOTSUP);
    if (!as_target(target, id))
        return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_TRACKER, ESTALE);
    out->pid = target->pid; out->start_time = target->start_time;
    out->scope_generation = target->scope_generation; out->destination = target->scope;
    ArgCgroupUnit destination;
    if (arg_cgroup_observe(manager, target->scope.name, &destination, &out->error) != ARG_CGROUP_OK ||
        !as_active(&destination) || !destination.owned || !as_same_unit(&destination, &target->scope))
        return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_DESTINATION, ESTALE);
    ScopePid process;
    if (as_process(target->pid, &process) < 0)
        return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_PID, errno);
    check.pidfd = (int)syscall(SYS_pidfd_open, target->pid, 0);
    if (check.pidfd < 0) return as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_PID, errno);
    check.expected_cgroup = process.cgroup;
    if (!as_guard(&check)) goto done;
    if (!strcmp(process.cgroup, target->scope.control_group)) {
        as_verify(manager, &check);
        goto done;
    }
    out->escaped = true;
    char suffix[ARG_CGROUP_NAME_MAX + 64], name[ARG_CGROUP_NAME_MAX], path[ARG_CGROUP_PATH_MAX];
    snprintf(suffix, sizeof suffix, "/arg.slice/arg-app.slice/%s", target->scope.name);
    size_t length = strlen(target->scope.control_group), tail = strlen(suffix);
    snprintf(name, sizeof name, "app-com.google.Chrome-%ld.scope", (long)target->pid);
    int size = -1;
    if (length > tail && !strcmp(target->scope.control_group + length - tail, suffix))
        size = snprintf(path, sizeof path, "%.*s/app.slice/%s", (int)(length - tail),
                        target->scope.control_group, name);
    if (size < 0 || (size_t)size >= sizeof path || strcmp(process.cgroup, path)) {
        as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_SOURCE, EXDEV); goto done;
    }
    if (arg_cgroup_observe(manager, name, &out->source, &out->error) != ARG_CGROUP_OK ||
        !as_active(&out->source) || out->source.owned ||
        strcmp(out->source.name, name) || strcmp(out->source.slice, "app.slice") ||
        strcmp(out->source.control_group, path)) {
        as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_SOURCE, ESTALE); goto done;
    }
    check.expected_cgroup = out->source.control_group;
    if (!as_guard(&check)) goto done;
    out->stage = ARG_APP_SCOPE_ATTACH;
    ArgCgroupResult request = arg_cgroup_attach_one(manager, &target->scope, &out->source,
        target->pid, as_guard, &check, &out->may_have_sent, &out->mutation_error);
    out->request_accepted = request == ARG_CGROUP_OK;
    if (!out->may_have_sent) {
        if (out->stage == ARG_APP_SCOPE_ATTACH)
            as_failure(out, ARG_UNAVAILABLE, ARG_APP_SCOPE_ATTACH, out->mutation_error.system_errno);
        goto done;
    }
    /* Even an uncertain write may have applied. Observe; never blindly repeat. */
    as_verify(manager, &check);
done:
    close(check.pidfd);
    return out->result;
}
