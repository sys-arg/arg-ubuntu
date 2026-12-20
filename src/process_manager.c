#define _GNU_SOURCE
#include "process_manager.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHROME_START_URL "https://www.google.com/"

extern char **environ;

typedef struct {
    ArgLaunchStage stage;
    int error;
} ChildError;

typedef struct Process Process;
struct Process {
    Process *next;
    ArgProcessInfo info;
    ArgSession *session;
    struct stat target;
    ArgCgroupUnit identity;
    bool have_scope;
    bool scope_empty;
    bool ever_running;
    int error_fd;
    int main_fd;
    bool main_exited;
    int child_fd;
    bool child_exited, gate_released;
    ChildError child_error;
    ChildError gate_error;
    size_t error_bytes;
    int64_t started;
};

struct ArgProcessManager {
    ArgCgroupManager *cgroup;
    ArgResourceController *resource;
    Process *first;
    size_t count;
    uint64_t generation;
};

static int64_t pm_clock(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool pm_id(ArgInstanceId a, ArgInstanceId b)
{
    return a.words[0] == b.words[0] && a.words[1] == b.words[1];
}

static void pm_error(ArgProcessInfo *info, ArgInstanceState state,
                      ArgResult result, ArgLaunchStage stage, int error)
{
    info->state = state;
    info->result = result;
    info->stage = stage;
    info->system_errno = error;
    info->main_pid_confirmed = false;
}

static int pm_executable(const char *path, struct stat *st)
{
    if (!path || *path != '/' || stat(path, st) < 0) return -1;
    if (!S_ISREG(st->st_mode)) { errno = EINVAL; return -1; }
    return faccessat(AT_FDCWD, path, X_OK, AT_EACCESS);
}

static void pm_free_environment(char **environment)
{
    if (!environment) return;
    for (size_t i = 0; environment[i]; ++i) free(environment[i]);
    free(environment);
}

static char **pm_environment(void)
{
    size_t count = 0;
    while (environ[count]) ++count;
    char **copy = calloc(count + 1, sizeof *copy);
    if (!copy) return NULL;
    for (size_t i = 0; i < count; ++i) {
        if (!(copy[i] = strdup(environ[i]))) {
            pm_free_environment(copy);
            return NULL;
        }
    }
    return copy;
}

/* Keep the child's error/gate sources above the reserved descriptors 3/4. */
static int pm_high(int fd)
{
    if (fd < 0 || fd >= 5) return fd;
    int result = fcntl(fd, F_DUPFD_CLOEXEC, 5);
    int error = errno;
    close(fd);
    errno = error;
    return result;
}

static void pm_child_fail(ArgLaunchStage stage, int error)
{
    ChildError report = {stage, error};
    ssize_t result;
    do { result = write(3, &report, sizeof report); } while (result < 0 && errno == EINTR);
    _exit(127);
}

static ArgResult pm_spawn(Process *process, char *const argv[], char **environment)
{
    int errors[2] = {-1, -1}, gate[2] = {-1, -1};
    int null_fd = -1, cwd = -1;
    sigset_t signals;
    sigemptyset(&signals);
    struct sigaction defaults = {.sa_handler = SIG_DFL};
    sigemptyset(&defaults.sa_mask);
    if (pipe2(errors, O_CLOEXEC | O_NONBLOCK) < 0 ||
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, gate) < 0)
        goto failed;
    for (size_t i = 0; i < 2; ++i) {
        errors[i] = pm_high(errors[i]);
        if (errors[i] < 0) goto failed;
        gate[i] = pm_high(gate[i]);
        if (gate[i] < 0) goto failed;
    }
    null_fd = pm_high(open("/dev/null", O_RDWR | O_CLOEXEC));
    cwd = pm_high(open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (null_fd < 0 || cwd < 0) goto failed;
    pid_t child = fork();
    if (child < 0) {
        pm_error(&process->info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_FORK, errno);
        goto close_fds;
    }
    if (child == 0) {
        /* Only async-signal-safe operations between fork and exec. Closing the
         * inherited Controller lock and all other FDs precedes the gate wait. */
        if (dup3(errors[1], 3, O_CLOEXEC) < 0) {
            ChildError report = {ARG_LAUNCH_IO, errno};
            ssize_t sent = write(errors[1], &report, sizeof report);
            (void)sent;
            _exit(127);
        }
        if (dup3(gate[1], 4, O_CLOEXEC) < 0)
            pm_child_fail(ARG_LAUNCH_IO, errno);
        if (dup2(null_fd, 0) < 0 || dup2(null_fd, 1) < 0 || dup2(null_fd, 2) < 0 ||
            fchdir(cwd) < 0 || syscall(SYS_close_range, 5U, ~0U, 0U) < 0)
            pm_child_fail(ARG_LAUNCH_IO, errno);
        if (setsid() < 0) pm_child_fail(ARG_LAUNCH_SETSID, errno);
        const int reset[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE, SIGCHLD};
        for (size_t i = 0; i < sizeof reset / sizeof *reset; ++i)
            if (sigaction(reset[i], &defaults, NULL) < 0)
                pm_child_fail(ARG_LAUNCH_IO, errno);
        if (sigprocmask(SIG_SETMASK, &signals, NULL) < 0)
            pm_child_fail(ARG_LAUNCH_IO, errno);
        char go;
        ssize_t n;
        do { n = read(4, &go, 1); } while (n < 0 && errno == EINTR);
        if (n != 1 || go != 'L') _exit(125);
        close(4);
        execve(argv[0], argv, environment);
        pm_child_fail(ARG_LAUNCH_EXEC, errno);
    }
    process->info.child_pid = child; /* Register sole reaping ownership first. */
    process->error_fd = errors[0]; errors[0] = -1;
    close(errors[1]); errors[1] = -1;
    close(gate[1]); gate[1] = -1;
    ArgSessionPid identity;
    if (arg_session_inspect(child, &identity) != ARG_OK || identity.uid != geteuid()) {
        pm_error(&process->info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_IDENTITY, errno);
    } else {
        process->info.child_start_time = identity.start_time;
        process->child_fd = (int)syscall(SYS_pidfd_open, child, 0);
        ArgSessionPid checked;
        if (process->child_fd < 0 || arg_session_inspect(child, &checked) != ARG_OK ||
            checked.uid != geteuid() || checked.start_time != identity.start_time) {
            pm_error(&process->info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_IDENTITY, errno);
        } else {
            ssize_t n;
            do { n = send(gate[0], "L", 1, MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
            process->gate_released = n == 1;
            if (n != 1)
                pm_error(&process->info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_IO, errno);
        }
    }
    if (!process->gate_released && process->info.state == ARG_INSTANCE_FAILED)
        process->gate_error = (ChildError){process->info.stage, process->info.system_errno};
    /* Closing the gate also aborts the child when identity registration fails. */
    close(gate[0]); gate[0] = -1;
    close(null_fd); close(cwd);
    return ARG_OK;
failed:
    pm_error(&process->info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_IO, errno);
close_fds:
    {
        int error = process->info.system_errno;
        for (size_t i = 0; i < 2; ++i) {
            if (errors[i] >= 0) close(errors[i]);
            if (gate[i] >= 0) close(gate[i]);
        }
        if (null_fd >= 0) close(null_fd);
        if (cwd >= 0) close(cwd);
        errno = error;
        return ARG_FAILED;
    }
}

ArgResult arg_process_create(ArgCgroupManager *cgroup,
                             ArgResourceController *resource, ArgProcessManager **out)
{
    if (!out) return ARG_INVALID;
    *out = NULL;
    if (!cgroup || !resource) return ARG_INVALID;
    struct sigaction child_action;
    if (sigaction(SIGCHLD, NULL, &child_action) < 0 ||
        child_action.sa_handler == SIG_IGN || (child_action.sa_flags & SA_NOCLDWAIT))
        return ARG_UNAVAILABLE;
    ArgProcessManager *manager = calloc(1, sizeof *manager);
    if (!manager) return ARG_FAILED;
    manager->cgroup = cgroup;
    manager->resource = resource;
    *out = manager;
    return ARG_OK;
}

ArgResult arg_process_launch(ArgProcessManager *manager, const ArgRegistry *registry,
                             ArgProgramId program, uint64_t generation,
                             ArgInstanceId *id, ArgProcessInfo *error)
{
    if (id) *id = (ArgInstanceId){{0, 0}};
    if (error) *error = (ArgProcessInfo){0};
    if (!manager || !registry || !program || !id || !error) return ARG_INVALID;
    bool agent = !strcmp(program, "codex");
    if (!agent && strcmp(program, "chrome")) {
        pm_error(error, ARG_INSTANCE_FAILED, ARG_UNSUPPORTED, ARG_LAUNCH_REGISTRY, 0);
        return ARG_UNSUPPORTED;
    }
    Process *process = calloc(1, sizeof *process);
    if (!process) {
        pm_error(error, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_SESSION, ENOMEM);
        return ARG_FAILED;
    }
    process->error_fd = process->main_fd = process->child_fd = -1;
    ArgProcessInfo *info = &process->info;
    strcpy(info->program, program);
    info->group = agent ? ARG_GROUP_AGENT : ARG_GROUP_APP;
    info->state = ARG_INSTANCE_STARTING;
    info->result = ARG_BUSY;
    info->registry_generation = generation;
    const char *borrowed = NULL;
    const ArgRegistryProgram *found = NULL;
    ArgRegistryStatus status = arg_registry_status(registry);
    if (status.state != ARG_REGISTRY_CURRENT || !generation ||
        status.generation != generation ||
        arg_registry_ready_path(registry, program, &borrowed) != ARG_OK ||
        arg_registry_find(registry, program, &found) != ARG_OK || !found->target ||
        found->view.group != info->group) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_UNAVAILABLE, ARG_LAUNCH_REGISTRY, 0);
        goto rejected;
    }
    char path[ARG_SESSION_PATH_MAX], target[ARG_SESSION_PATH_MAX];
    if (strlen(borrowed) >= sizeof path || strlen(found->target) >= sizeof target) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_REGISTRY, ENAMETOOLONG);
        goto rejected;
    }
    strcpy(path, borrowed); strcpy(target, found->target);
    struct stat entry, tool;
    if (pm_executable(path, &entry) < 0 || pm_executable(target, &process->target) < 0 ||
        pm_executable("/usr/bin/systemd-run", &tool) < 0 ||
        (agent && pm_executable("/usr/bin/xterm", &tool) < 0)) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_EXEC, errno);
        goto rejected;
    }
    size_t offset = 0;
    while (offset < sizeof info->id) {
        ssize_t n = getrandom((char *)&info->id + offset, sizeof info->id - offset, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_SESSION, errno);
            goto rejected;
        }
        offset += (size_t)n;
    }
    if (!(info->id.words[0] | info->id.words[1])) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_SESSION, EAGAIN);
        goto rejected;
    }
    snprintf(info->scope.name, sizeof info->scope.name, "arg-%s-%016llx%016llx.scope",
             program, (unsigned long long)info->id.words[0],
             (unsigned long long)info->id.words[1]);
    ArgCgroupUnit collision;
    if (arg_cgroup_observe(manager->cgroup, info->scope.name, &collision,
                           &info->cgroup_error) != ARG_CGROUP_MISSING) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, 0);
        goto rejected;
    }
    if (arg_cgroup_description(manager->cgroup, info->scope.name,
                               info->scope.description, sizeof info->scope.description) != ARG_CGROUP_OK) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_SCOPE, EINVAL);
        goto rejected;
    }
    if (!agent) {
        if (arg_session_create(info->id, &process->session) != ARG_OK) {
            pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_SESSION, errno);
            goto rejected;
        }
        strcpy(info->profile, arg_session_profile(process->session));
    }
    char **environment = pm_environment();
    if (!environment) {
        pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_IO, ENOMEM);
        goto rejected;
    }
    char unit[300], slice[64], description[300], profile[ARG_SESSION_PATH_MAX + 32];
    snprintf(unit, sizeof unit, "--unit=%s", info->scope.name);
    snprintf(slice, sizeof slice, "--slice=arg-%s.slice", agent ? "agent" : "app");
    snprintf(description, sizeof description, "--description=%s", info->scope.description);
    snprintf(profile, sizeof profile, "--user-data-dir=%s", info->profile);
    char *argv[24] = {"/usr/bin/systemd-run", "--user", "--scope", "--collect",
                      "--quiet", "--no-ask-password", "--expand-environment=no",
                      "--property=CPUWeight=100", unit, slice, description, "--", NULL};
    size_t at = 12;
    if (agent) {
        argv[at++] = "/usr/bin/xterm";
        argv[at++] = "-T"; argv[at++] = "ARG Codex";
        argv[at++] = "-e"; argv[at++] = path;
    } else {
        argv[at++] = path; argv[at++] = profile;
        argv[at++] = "--no-first-run"; argv[at++] = "--no-default-browser-check";
        argv[at++] = "--new-window"; argv[at++] = CHROME_START_URL;
    }
    argv[at] = NULL;
    ArgResult prepared = arg_resource_prepare(manager->resource);
    if (prepared != ARG_OK) {
        pm_free_environment(environment);
        pm_error(info, ARG_INSTANCE_FAILED, prepared, ARG_LAUNCH_POLICY, 0);
        goto rejected;
    }
    struct stat current_entry, current_target;
    status = arg_registry_status(registry);
    if (status.state != ARG_REGISTRY_CURRENT || status.generation != generation) {
        pm_free_environment(environment);
        pm_error(info, ARG_INSTANCE_FAILED, ARG_UNAVAILABLE, ARG_LAUNCH_REGISTRY, 0);
        goto rejected;
    }
    if (pm_executable(path, &current_entry) < 0 ||
        pm_executable(target, &current_target) < 0) {
        int saved = errno;
        pm_free_environment(environment);
        pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, ARG_LAUNCH_EXEC, saved);
        goto rejected;
    }
    if (entry.st_dev != current_entry.st_dev || entry.st_ino != current_entry.st_ino ||
        entry.st_size != current_entry.st_size || entry.st_mode != current_entry.st_mode ||
        entry.st_ctim.tv_sec != current_entry.st_ctim.tv_sec ||
        entry.st_ctim.tv_nsec != current_entry.st_ctim.tv_nsec ||
        process->target.st_dev != current_target.st_dev ||
        process->target.st_ino != current_target.st_ino ||
        process->target.st_size != current_target.st_size ||
        process->target.st_mode != current_target.st_mode ||
        process->target.st_ctim.tv_sec != current_target.st_ctim.tv_sec ||
        process->target.st_ctim.tv_nsec != current_target.st_ctim.tv_nsec) {
        pm_free_environment(environment);
        pm_error(info, ARG_INSTANCE_FAILED, ARG_UNAVAILABLE, ARG_LAUNCH_EXEC, ESTALE);
        goto rejected;
    }
    process->started = pm_clock();
    ArgResult spawned = pm_spawn(process, argv, environment);
    pm_free_environment(environment);
    if (spawned != ARG_OK) goto rejected;
    process->next = manager->first; manager->first = process;
    ++manager->count;
    *id = info->id;
    return ARG_OK;
rejected:
    *error = *info;
    error->id = (ArgInstanceId){{0, 0}};
    ArgResult result = info->result;
    arg_session_release(process->session);
    free(process);
    return result;
}

static void pm_reap(Process *process)
{
    ArgProcessInfo *info = &process->info;
    if (process->error_fd >= 0) {
        while (process->error_bytes < sizeof process->child_error) {
            ssize_t n = read(process->error_fd, (char *)&process->child_error + process->error_bytes,
                              sizeof process->child_error - process->error_bytes);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (n <= 0) {
                if (!n && !process->error_bytes && info->state != ARG_INSTANCE_FAILED)
                    info->runner_exec_confirmed = true;
                else if (n < 0 || process->error_bytes)
                    pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_FAILED, ARG_LAUNCH_IO,
                              n < 0 ? errno : EIO);
                close(process->error_fd); process->error_fd = -1;
                break;
            }
            process->error_bytes += (size_t)n;
        }
        if (process->error_bytes == sizeof process->child_error) {
            pm_error(info, ARG_INSTANCE_FAILED, ARG_FAILED, process->child_error.stage,
                      process->child_error.error);
            close(process->error_fd); process->error_fd = -1;
        }
    }
    if (!info->child_reaped) {
        int status;
        pid_t got;
        do { got = waitpid(info->child_pid, &status, WNOHANG); } while (got < 0 && errno == EINTR);
        if (got == info->child_pid) {
            info->child_reaped = true;
            info->child_wait_status = status;
            if (WIFSIGNALED(status) && !process->ever_running)
                info->runner_exec_confirmed = false;
        } else if (got < 0) {
            /* ECHILD means a competing reaper violated the ownership contract;
             * it is not proof of successful child or program termination. */
            pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_FAILED, ARG_LAUNCH_CHILD, errno);
        }
    }
    if (process->child_fd >= 0) {
        struct pollfd ended = {.fd = process->child_fd, .events = POLLIN};
        if (poll(&ended, 1, 0) > 0 && (ended.revents & POLLIN)) {
            process->child_exited = true;
            close(process->child_fd); process->child_fd = -1;
        }
    }
    info->payload_not_started = info->child_reaped && !info->main_pid &&
        (!process->gate_released || process->error_bytes == sizeof process->child_error);
    /* --scope executes a controlled foreground invocation synchronously.
     * Neither an arbitrary tracker terminal state nor empty scope alone is
     * this evidence. A signal-killed launcher may orphan its payload. */
    info->invocation_exited = !info->main_pid && !info->scope_escaped && info->child_reaped &&
        process->child_exited && process->gate_released && info->runner_exec_confirmed &&
        process->error_fd < 0 && !process->error_bytes && WIFEXITED(info->child_wait_status);
}

static bool pm_descendant(const Process *process, ArgSessionPid identity)
{
    for (unsigned depth = 0; depth < 64; ++depth) {
        if (identity.pid == process->info.child_pid)
            return identity.start_time == process->info.child_start_time;
        if (identity.parent <= 1 || identity.parent == identity.pid) return false;
        if (arg_session_inspect(identity.parent, &identity) != ARG_OK) return false;
    }
    return false;
}

static bool pm_chrome_main(pid_t pid, const char *profile)
{
    char name[64], text[16384], expected[ARG_SESSION_PATH_MAX + 32];
    snprintf(name, sizeof name, "/proc/%ld/cmdline", (long)pid);
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t count;
    do { count = read(fd, text, sizeof text); } while (count < 0 && errno == EINTR);
    close(fd);
    if (count <= 0 || count == sizeof text || text[count - 1]) return false;
    snprintf(expected, sizeof expected, "--user-data-dir=%s", profile);
    /* Native Chrome rewrites its process title into one space-separated argv
     * string. Accept only the exact main-process argument tail we launched;
     * child titles with --type or additional arguments cannot match it. */
    if (strlen(text) + 1 == (size_t)count) {
        const char *tail = strstr(text, " --user-data-dir=");
        char flattened[ARG_SESSION_PATH_MAX + 128];
        snprintf(flattened, sizeof flattened,
                 " %s --no-first-run --no-default-browser-check --new-window " CHROME_START_URL,
                 expected);
        if (tail && text[0] == '/' && !memchr(text, ' ', (size_t)(tail - text)) &&
            !strcmp(tail, flattened)) return true;
    }
    bool matched = false;
    for (size_t offset = 0; offset < (size_t)count;) {
        const char *arg = text + offset;
        if (!strncmp(arg, "--type=", 7) || !strcmp(arg, "--type")) return false;
        if (!strcmp(arg, expected)) matched = true;
        offset += strlen(arg) + 1;
    }
    return matched;
}

static bool pm_native(Process *process, pid_t pid, ArgSessionPid *identity)
{
    ArgProcessInfo *info = &process->info;
    if (arg_session_inspect(pid, identity) != ARG_OK || identity->uid != geteuid() ||
        identity->executable_device != process->target.st_dev ||
        identity->executable_inode != process->target.st_ino ||
        identity->start_time < info->child_start_time)
        return false;
    bool known = pid == info->main_pid && identity->start_time == info->main_start_time;
    /* A confirmed main process cannot silently become another descendant (or
     * a reused PID). #21 owns explicit lifecycle transitions and handoffs. */
    if (info->main_pid > 0 && !known) return false;
    if (!known && !pm_descendant(process, *identity)) return false;
    return info->group == ARG_GROUP_AGENT || pm_chrome_main(pid, info->profile);
}

/* Keep our own lifetime proof: #20 moves a PID and #21 observes termination,
 * but neither transfer releases this Manager's tracking/session ownership. */
static bool pm_main_ended(Process *process)
{
    if (process->main_exited) return true;
    if (process->main_fd < 0) return false;
    struct pollfd fd = {.fd = process->main_fd, .events = POLLIN};
    if (poll(&fd, 1, 0) <= 0 || !(fd.revents & POLLIN)) return false;
    process->main_exited = true;
    close(process->main_fd); process->main_fd = -1;
    return true;
}

static bool pm_pin_main(Process *process, ArgSessionPid *candidate)
{
    ArgProcessInfo *info = &process->info;
    if (process->main_exited) { errno = ESRCH; return false; }
    if (info->main_pid && (info->main_pid != candidate->pid ||
        info->main_start_time != candidate->start_time)) { errno = ESTALE; return false; }
    /* Retain the verified key even if pidfd_open or its recheck fails. Missing
     * lifetime proof must block destroy, not erase a process we have seen. */
    info->main_pid = candidate->pid;
    info->main_start_time = candidate->start_time;
    if (process->main_fd >= 0) return !pm_main_ended(process);
    int fd = (int)syscall(SYS_pidfd_open, candidate->pid, 0);
    if (fd < 0) return false;
    ArgSessionPid again;
    if (!pm_native(process, candidate->pid, &again) || again.start_time != candidate->start_time) {
        close(fd); errno = ESTALE; return false;
    }
    /* The same main can move scopes during pidfd_open. Keep its lifetime FD
     * and return the latest membership for the caller's separate state check. */
    *candidate = again;
    process->main_fd = fd;
    return !pm_main_ended(process);
}

static void pm_escape(Process *process, const ArgSessionPid *main)
{
    process->info.scope_escaped = true;
    process->info.escaped_pid = main->pid;
    process->info.escaped_start_time = main->start_time;
    strcpy(process->info.escaped_cgroup, main->cgroup);
}

/* Chrome's launcher may remain our direct child while its native main process
 * moves to a desktop scope. Follow only ancestors of sampled, owned-scope PIDs;
 * validate launch ancestry again before publishing any outside-scope evidence.
 * No global process discovery or movement is performed here. */
static bool pm_escaped_ancestor(Process *process, pid_t pid, ArgSessionPid *out)
{
    for (unsigned depth = 0; depth < 64; ++depth) {
        ArgSessionPid identity;
        if (arg_session_inspect(pid, &identity) != ARG_OK) return false;
        if (pm_native(process, pid, out) &&
            strcmp(out->cgroup, process->info.scope.control_group)) return true;
        if (pid == process->info.child_pid || identity.parent <= 1 || identity.parent == pid)
            return false;
        pid = identity.parent;
    }
    return false;
}

static bool pm_same_scope(const ArgCgroupUnit *a, const ArgCgroupUnit *b)
{
    return a->device == b->device && a->inode == b->inode &&
           !strcmp(a->control_group, b->control_group) &&
           !memcmp(a->invocation_id, b->invocation_id, sizeof a->invocation_id);
}

static bool pm_gone(const Process *process)
{
    int fd = open("/sys/fs/cgroup", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    bool populated;
    ArgCgroupResult result = arg_cgroup_read_populated(fd, process->identity.control_group, &populated);
    close(fd);
    return result == ARG_CGROUP_MISSING || (result == ARG_CGROUP_OK && !populated);
}

static void pm_observe(ArgProcessManager *manager, Process *process)
{
    ArgProcessInfo *info = &process->info;
    pm_reap(process);
    info->main_pid_confirmed = false;
    info->scope_confirmed = false;
    info->owned_and_populated = false;
    /* Escape evidence survives failed reads, child reaping and empty/missing
     * scopes. Only verified re-entry or this exact main's pidfd exit resolves
     * it. Historical PID/start time/path remain in the copied record. */
    if (pm_main_ended(process)) info->scope_escaped = false;
    else if (info->main_pid) {
        /* Re-observe an already verified main independently of its launcher
         * and Unit. Re-entry does not end tracking of subsequent escapes. */
        ArgSessionPid retained;
        if (pm_native(process, info->main_pid, &retained)) {
            if (process->main_fd < 0) (void)pm_pin_main(process, &retained);
            if (info->group == ARG_GROUP_APP &&
                strcmp(retained.cgroup, process->identity.control_group))
                pm_escape(process, &retained);
        }
    }
    ArgCgroupUnit unit;
    ArgCgroupResult observed = arg_cgroup_observe(manager->cgroup, info->scope.name,
                                                  &unit, &info->cgroup_error);
    process->scope_empty = false;
    if (observed == ARG_CGROUP_MISSING) {
        process->scope_empty = info->child_reaped && (!process->have_scope || pm_gone(process));
    } else if (observed == ARG_CGROUP_OK && unit.owned && !unit.delegate &&
               !strcmp(unit.name, info->scope.name) &&
               !strcmp(unit.description, info->scope.description) &&
               !strcmp(unit.slice, info->group == ARG_GROUP_AGENT ? "arg-agent.slice" : "arg-app.slice")) {
        if (process->have_scope && !pm_same_scope(&process->identity, &unit)) {
            pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, ESTALE);
            return;
        }
        if (!process->have_scope) {
            if (manager->generation == UINT64_MAX) {
                pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_FAILED, ARG_LAUNCH_SCOPE, EOVERFLOW);
                return;
            }
            process->identity = unit; process->have_scope = true;
            info->scope_generation = ++manager->generation;
        }
        info->scope = unit;
        info->scope_confirmed = true;
        ArgSessionPid escaped = {0};
        ArgSessionPid root;
        bool escape_conflict = false;
        if (info->scope_escaped && pm_native(process, info->escaped_pid, &root) &&
            root.start_time == info->escaped_start_time && strcmp(root.cgroup, unit.control_group))
            escaped = root;
        if (info->group == ARG_GROUP_APP && info->runner_exec_confirmed && !info->child_reaped &&
            pm_native(process, info->child_pid, &root) &&
            strcmp(root.cgroup, unit.control_group)) escaped = root;
        ArgCgroupSample sample = {0};
        if (arg_cgroup_sample(manager->cgroup, &unit, &sample, &info->cgroup_error) != ARG_CGROUP_OK) {
            pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, 0);
            return;
        }
        process->scope_empty = !sample.populated && !sample.count;
        info->owned_and_populated = sample.populated;
        ArgSessionPid selected = {0};
        size_t matches = 0;
        for (size_t i = 0; i < sample.count; ++i) {
            ArgSessionPid candidate;
            if (pm_native(process, sample.pids[i], &candidate) &&
                !strcmp(candidate.cgroup, info->scope.control_group)) {
                selected = candidate; ++matches;
            }
            if (info->group == ARG_GROUP_APP && info->runner_exec_confirmed &&
                !info->child_reaped && pm_escaped_ancestor(process, sample.pids[i], &candidate)) {
                if (escaped.pid && (escaped.pid != candidate.pid ||
                                    escaped.start_time != candidate.start_time)) escape_conflict = true;
                escaped = candidate;
            }
        }
        free(sample.pids);
        if (escaped.pid) {
            if (escape_conflict) {
                pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_IDENTITY, EAGAIN);
                return;
            }
            bool pinned = pm_pin_main(process, &escaped);
            int saved = errno;
            if (strcmp(escaped.cgroup, unit.control_group)) pm_escape(process, &escaped);
            if (!pinned) {
                pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_IDENTITY, saved);
                return;
            }
        }
        if (!escaped.pid && matches == 1 && sample.populated && info->runner_exec_confirmed &&
            info->state != ARG_INSTANCE_FAILED) {
            if (!pm_pin_main(process, &selected)) {
                pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_IDENTITY, errno);
                return;
            }
            if (strcmp(selected.cgroup, unit.control_group)) {
                if (info->group == ARG_GROUP_APP) pm_escape(process, &selected);
                pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, EXDEV);
                return;
            }
            info->scope_escaped = false;
            info->main_pid_confirmed = true;
            info->state = ARG_INSTANCE_RUNNING; info->result = ARG_OK;
            info->stage = ARG_LAUNCH_NONE; info->system_errno = 0;
            process->ever_running = true;
            return;
        }
    } else if (observed == ARG_CGROUP_OK) {
        pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, EPERM);
        return;
    } else {
        pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, 0);
        return;
    }
    if (info->scope_escaped) {
        pm_error(info, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LAUNCH_SCOPE, EXDEV);
    } else if (info->child_reaped && process->scope_empty &&
               (!info->main_pid || pm_main_ended(process))) {
        if (info->state != ARG_INSTANCE_FAILED) {
            bool success = (process->ever_running || info->invocation_exited) && WIFEXITED(info->child_wait_status) &&
                           WEXITSTATUS(info->child_wait_status) == 0;
            pm_error(info, success ? ARG_INSTANCE_EXITED : ARG_INSTANCE_FAILED,
                      success ? ARG_OK : ARG_FAILED,
                      process->have_scope || info->invocation_exited ? ARG_LAUNCH_CHILD : ARG_LAUNCH_SCOPE, 0);
        }
    } else if (info->state != ARG_INSTANCE_FAILED) {
        int64_t now = pm_clock();
        bool pending = !process->ever_running && now >= 0 && process->started >= 0 &&
                       now - process->started < 5000;
        pm_error(info, pending ? ARG_INSTANCE_STARTING : ARG_INSTANCE_UNKNOWN,
                  pending ? ARG_BUSY : ARG_UNAVAILABLE, ARG_LAUNCH_IDENTITY, 0);
    }
}

ArgResult arg_process_poll(ArgProcessManager *manager)
{
    if (!manager) return ARG_INVALID;
    for (Process *p = manager->first; p; p = p->next) {
        pm_observe(manager, p);
        /* A structured child-side failure precedes a resulting gate abort.
         * Otherwise retain the parent's gate failure as the primary diagnostic.
         * cgroup_error still carries the latest independent scope query. */
        if (p->error_bytes == sizeof p->child_error)
            pm_error(&p->info, ARG_INSTANCE_FAILED, ARG_FAILED,
                p->child_error.stage, p->child_error.error);
        else if (p->gate_error.stage != ARG_LAUNCH_NONE)
            pm_error(&p->info, ARG_INSTANCE_FAILED, ARG_FAILED,
                p->gate_error.stage, p->gate_error.error);
    }
    return ARG_OK;
}

size_t arg_process_count(const ArgProcessManager *manager)
{
    return manager ? manager->count : 0;
}

ArgResult arg_process_get(const ArgProcessManager *manager, size_t index, ArgProcessInfo *out)
{
    if (!manager || !out) return ARG_INVALID;
    const Process *p = manager->first;
    while (p && index--) p = p->next;
    if (!p) return ARG_UNAVAILABLE;
    *out = p->info;
    return ARG_OK;
}

ArgResult arg_process_find(const ArgProcessManager *manager, ArgInstanceId id, ArgProcessInfo *out)
{
    if (!manager || !out) return ARG_INVALID;
    for (const Process *p = manager->first; p; p = p->next) {
        if (pm_id(p->info.id, id)) { *out = p->info; return ARG_OK; }
    }
    return ARG_UNAVAILABLE;
}

ArgResult arg_process_destroy(ArgProcessManager *manager)
{
    if (!manager) return ARG_INVALID;
    for (Process *p = manager->first; p; p = p->next)
        if (!p->info.child_reaped || !p->scope_empty || p->info.scope_escaped ||
            (p->info.main_pid && !pm_main_ended(p))) return ARG_BUSY;
    while (manager->first) {
        Process *p = manager->first; manager->first = p->next;
        if (p->error_fd >= 0) close(p->error_fd);
        if (p->main_fd >= 0) close(p->main_fd);
        if (p->child_fd >= 0) close(p->child_fd);
        arg_session_release(p->session);
        free(p);
    }
    free(manager);
    return ARG_OK;
}
