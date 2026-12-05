#define _GNU_SOURCE
/* Opt-in Ubuntu GUI verification, requiring #17's process/session sources and
 * headers (PR #50) in a temporary integration tree. It does not change #17's
 * branch or imply that unmerged launch code is part of #20. Never automatic.
 */
#include "app_scope.h"
#include "process_manager.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    ArgProcessManager *processes;
    dev_t device;
    ino_t inode;
} LaunchTracker;

static ArgResult tracked(void *context, ArgInstanceId id, ArgAppScopeTarget *out)
{
    LaunchTracker *tracker = context;
    ArgProcessInfo info;
    if (arg_process_find(tracker->processes, id, &info) != ARG_OK ||
        !info.scope_confirmed || info.child_reaped ||
        (!info.main_pid_confirmed && !info.scope_escaped)) return ARG_UNAVAILABLE;
    *out = (ArgAppScopeTarget){.id = info.id, .group = info.group, .state = info.state,
        .pid = info.scope_escaped ? info.escaped_pid : info.main_pid,
        .start_time = info.scope_escaped ? info.escaped_start_time : info.main_start_time,
        .native_device = tracker->device, .native_inode = tracker->inode,
        .scope_generation = info.scope_generation, .scope = info.scope};
    snprintf(out->program, sizeof out->program, "%s", info.program);
    out->direct_child_unreaped = out->pid == info.child_pid && !info.child_reaped;
    return ARG_OK;
}

static void tick(void)
{
    struct timespec delay = {0, 100000000};
    nanosleep(&delay, NULL);
}

/* Cleanup is test-only. Never stop the external desktop Unit. */
static bool cleanup_escape(const ArgProcessInfo *info, const LaunchTracker *tracker)
{
    if (!info->scope_escaped || info->child_reaped || info->escaped_pid != info->child_pid) return false;
    ArgSessionPid before, after;
    if (arg_session_inspect(info->escaped_pid, &before) != ARG_OK ||
        before.parent != getpid() || before.uid != geteuid() ||
        before.start_time != info->escaped_start_time ||
        before.executable_device != tracker->device || before.executable_inode != tracker->inode ||
        strcmp(before.cgroup, info->escaped_cgroup)) return false;
    int fd = (int)syscall(SYS_pidfd_open, info->escaped_pid, 0);
    if (fd < 0) return false;
    bool checked = arg_session_inspect(info->escaped_pid, &after) == ARG_OK &&
        after.parent == getpid() && after.uid == before.uid && after.start_time == before.start_time &&
        after.executable_device == before.executable_device && after.executable_inode == before.executable_inode &&
        !strcmp(after.cgroup, before.cgroup);
    bool stopped = checked && syscall(SYS_pidfd_send_signal, fd, SIGTERM, NULL, 0) == 0;
    close(fd);
    return stopped;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    ArgStateIo *state = NULL;
    ArgCgroupManager *cgroup = NULL;
    ArgResourceController *resource = NULL;
    ArgRegistry *registry = NULL;
    ArgRegistryScan *scan = NULL;
    ArgProcessManager *processes = NULL;
    ArgCgroupError error = {0};
    ArgProcessInfo info = {0};
    ArgInstanceId id = {{0, 0}};
    LaunchTracker tracker = {0};
    int lock = -1, result = 1;
    bool launched = false, repaired = false;
    if (arg_state_io_open(&state) != ARG_OK || arg_state_lock(state, &lock) != ARG_OK) goto done;
    char owner[64]; snprintf(owner, sizeof owner, "uid-%lu", (unsigned long)geteuid());
    if (arg_cgroup_open(owner, &cgroup, &error) != ARG_CGROUP_OK) goto done;
    const char *slices[] = {"arg-agent.slice", "arg-app.slice"};
    for (size_t i = 0; i < 2; ++i) {
        ArgCgroupUnit slice;
        ArgCgroupResult observed = arg_cgroup_observe(cgroup, slices[i], &slice, &error);
        if (observed == ARG_CGROUP_MISSING) continue;
        if (observed != ARG_CGROUP_OK || !slice.owned) goto done;
        ArgCgroupSample sample = {0};
        if (arg_cgroup_sample(cgroup, &slice, &sample, &error) != ARG_CGROUP_OK) goto done;
        bool occupied = sample.populated; free(sample.pids);
        if (occupied) { fputs("Existing ARG session is occupied; aborting verification\n", stderr); goto done; }
    }
    if (arg_resource_create(cgroup, state, &resource) != ARG_OK ||
        arg_registry_create(&registry) != ARG_OK || arg_registry_begin(registry, &scan) != ARG_OK) goto done;
    ArgResult collected = arg_registry_collect(scan, state);
    if (arg_registry_publish(registry, &scan) != ARG_OK || collected != ARG_OK) goto done;
    const ArgRegistryProgram *program;
    struct stat native;
    if (arg_registry_find(registry, "chrome", &program) != ARG_OK || !program->target ||
        stat(program->target, &native) < 0 ||
        arg_process_create(cgroup, resource, &processes) != ARG_OK) goto done;
    tracker = (LaunchTracker){processes, native.st_dev, native.st_ino};
    if (arg_process_launch(processes, registry, "chrome", arg_registry_status(registry).generation,
        &id, &info) != ARG_OK) goto done;
    launched = true;
    bool candidate = false;
    for (unsigned i = 0; i < 150; ++i) {
        arg_process_poll(processes); arg_process_find(processes, id, &info);
        if (info.scope_escaped) { candidate = true; break; }
        if (info.state == ARG_INSTANCE_FAILED) break;
        if (i == 149 && info.main_pid_confirmed) candidate = true;
        tick();
    }
    printf("BEFORE state=%d escaped=%d pid=%ld start=%llu source=%s\n", info.state,
        info.scope_escaped, (long)(info.scope_escaped ? info.escaped_pid : info.main_pid),
        (unsigned long long)(info.scope_escaped ? info.escaped_start_time : info.main_start_time),
        info.scope_escaped ? info.escaped_cgroup : info.scope.control_group);
    if (!candidate) goto cleanup;
    const ArgAppScopeTracker reader = {&tracker, tracked};
    ArgAppScopeReport report;
    ArgResult repair = arg_app_scope_reconcile(cgroup, &reader, id, &report);
    printf("REPAIR result=%d stage=%d errno=%d sent=%d accepted=%d verified=%d mutation=%d/%d %s\n",
        repair, report.stage, report.system_errno, report.may_have_sent, report.request_accepted,
        report.membership_verified, report.mutation_error.result, report.mutation_error.system_errno,
        report.mutation_error.message);
    if (repair != ARG_OK || !report.membership_verified) goto cleanup;
    repaired = true;
    for (unsigned i = 0; i < 150; ++i) {
        arg_process_poll(processes); arg_process_find(processes, id, &info);
        if (info.state != ARG_INSTANCE_RUNNING || !info.main_pid_confirmed || info.scope_escaped) {
            repaired = false; break;
        }
        if (i == 0) printf("RUNNING pid=%ld start=%llu scope=%s cgroup=%s profile=%s\n",
            (long)info.main_pid, (unsigned long long)info.main_start_time, info.scope.name,
            info.scope.control_group, info.profile);
        tick();
    }
    if (repaired) {
        ArgAppScopeReport repeated;
        repaired = arg_app_scope_reconcile(cgroup, &reader, id, &repeated) == ARG_OK &&
            repeated.membership_verified && !repeated.may_have_sent;
        printf("RECHECK verified=%d sent=%d\n", repeated.membership_verified, repeated.may_have_sent);
    }
    printf("FINAL_RUN verified=%d main=%ld scope=%s\n", repaired, (long)info.main_pid, info.scope.name);
cleanup:
    arg_process_poll(processes); arg_process_find(processes, id, &info);
    if (info.scope_escaped && !cleanup_escape(&info, &tracker)) goto done;
    for (unsigned i = 0; i < 30 && info.scope_escaped && !info.child_reaped; ++i) {
        tick(); arg_process_poll(processes); arg_process_find(processes, id, &info);
    }
    if (info.owned_and_populated || !info.child_reaped) {
        if (!info.scope_confirmed || !info.scope.owned ||
            arg_cgroup_stop(cgroup, &info.scope, &error) != ARG_CGROUP_OK) goto done;
    }
    for (unsigned i = 0; i < 200; ++i) {
        arg_process_poll(processes); arg_process_find(processes, id, &info);
        if (arg_process_destroy(processes) == ARG_OK) { processes = NULL; break; }
        tick();
    }
    printf("CLEANUP complete=%d child_reaped=%d\n", !processes, info.child_reaped);
    if (!processes && repaired) result = 0;
done:
    if (processes && arg_process_destroy(processes) != ARG_OK)
        fprintf(stderr, "Own launch remains busy; no unrelated Unit/PID was stopped (launched=%d)\n", launched);
    if (error.result != ARG_CGROUP_OK) fprintf(stderr, "Backend: %s\n", error.message);
    if (scan) arg_registry_publish(registry, &scan);
    arg_registry_destroy(registry); arg_resource_destroy(resource); arg_cgroup_close(cgroup);
    if (lock >= 0) close(lock);
    arg_state_io_close(state);
    return result;
}
