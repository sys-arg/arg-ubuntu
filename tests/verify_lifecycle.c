#define _GNU_SOURCE
/* Opt-in #17 + #20 + #21 Ubuntu integration only. No package installation.
 * Never runs as part of automatic test-c. Uses a private virtual display. */
#include "lifecycle_process_adapter.h"
#include "app_scope.h"
#include "lifecycle_window_script.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    ArgProcessManager *processes;
    ArgCgroupManager *cgroup;
    dev_t device;
    ino_t inode;
} Verification;

static void tick(void)
{
    struct timespec t = {0, 100000000}; nanosleep(&t, NULL);
}

static ArgResult tracked(void *context, ArgInstanceId id, ArgAppScopeTarget *out)
{
    Verification *v = context; ArgProcessInfo p;
    if (arg_process_find(v->processes, id, &p) != ARG_OK || !p.scope_confirmed || p.child_reaped ||
        (!p.main_pid_confirmed && !p.scope_escaped)) return ARG_UNAVAILABLE;
    *out = (ArgAppScopeTarget){.id = p.id, .group = p.group, .state = p.state,
        .pid = p.scope_escaped ? p.escaped_pid : p.main_pid,
        .start_time = p.scope_escaped ? p.escaped_start_time : p.main_start_time,
        .native_device = v->device, .native_inode = v->inode,
        .scope_generation = p.scope_generation, .scope = p.scope};
    memcpy(out->program, p.program, sizeof out->program);
    out->direct_child_unreaped = out->pid == p.child_pid && !p.child_reaped;
    return ARG_OK;
}

static ArgResult observe(void *context)
{
    Verification *v = context;
    if (arg_process_poll(v->processes) != ARG_OK) return ARG_UNAVAILABLE;
    for (size_t i = 0; i < arg_process_count(v->processes); ++i) {
        ArgProcessInfo p;
        if (arg_process_get(v->processes, i, &p) != ARG_OK) return ARG_UNAVAILABLE;
        if (!p.scope_escaped) continue;
        ArgAppScopeReport report = {0};
        ArgAppScopeTracker reader = {v, tracked};
        if (arg_app_scope_reconcile(v->cgroup, &reader, p.id, &report) != ARG_OK ||
            !report.membership_verified) {
            printf("REENTRY_FAILED pid=%ld stage=%d errno=%d\n", (long)p.escaped_pid,
                report.stage, report.system_errno);
            continue; /* Preserve per-instance failure; observe healthy peers. */
        }
        printf("REENTRY pid=%ld sent=%d verified=%d\n", (long)report.pid,
            report.may_have_sent, report.membership_verified);
    }
    return arg_process_poll(v->processes);
}
static size_t count(const void *context)
{
    return arg_process_count(((const Verification *)context)->processes);
}
static ArgResult read_record(const void *context, size_t i, ArgLifecycleObservation *out)
{
    return arg_lifecycle_process_read(((const Verification *)context)->processes, i, out);
}

static bool wait_state(ArgLifecycleManager *life, ArgInstanceId id, bool terminated)
{
    for (unsigned i = 0; i < 200; ++i) {
        arg_lifecycle_poll(life); ArgLifecycleInfo info;
        if (arg_lifecycle_find(life, id, &info) == ARG_OK &&
            (terminated ? info.termination_confirmed && info.cleanup_complete :
             info.state == ARG_INSTANCE_RUNNING && info.main_pid_confirmed)) {
            printf("STATE id=%016llx%016llx state=%d main=%ld generation=%llu terminated=%d cleanup=%d\n",
                (unsigned long long)id.words[0], (unsigned long long)id.words[1], info.state,
                (long)info.main_pid, (unsigned long long)info.scope_generation,
                info.termination_confirmed, info.cleanup_complete);
            return true;
        }
        tick();
    }
    ArgLifecycleInfo info;
    if (arg_lifecycle_find(life, id, &info) == ARG_OK)
        fprintf(stderr, "STATE_TIMEOUT state=%d stage=%d errno=%d backend=%d/%d %s\n",
            info.state, info.stage, info.system_errno, info.error.result,
            info.error.system_errno, info.error.message);
    return false;
}

static bool launch(Verification *v, ArgRegistry *registry, ArgLifecycleManager *life,
    const char *program, ArgInstanceId *id)
{
    ArgProcessInfo error;
    if (arg_process_launch(v->processes, registry, program,
        arg_registry_status(registry).generation, id, &error) != ARG_OK) {
        fprintf(stderr, "LAUNCH_REJECTED program=%s stage=%d errno=%d\n", program, error.stage, error.system_errno);
        return false;
    }
    return wait_state(life, *id, false);
}

static bool close_window(Verification *v, ArgLifecycleManager *life, ArgInstanceId id)
{
    ArgLifecycleInfo info; ArgProcessInfo p;
    if (arg_lifecycle_find(life, id, &info) != ARG_OK || !info.main_pid_confirmed ||
        arg_process_find(v->processes, id, &p) != ARG_OK || p.main_pid != p.child_pid || p.child_reaped)
        return false;
    char pid[32], start[32];
    snprintf(pid, sizeof pid, "%ld", (long)info.main_pid);
    snprintf(start, sizeof start, "%llu", (unsigned long long)info.main_start_time);
    pid_t helper = fork(); if (helper < 0) return false;
    if (!helper) {
        if (syscall(SYS_close_range, 3U, ~0U, 0U) < 0) _exit(126);
        execl("/usr/bin/python3", "python3", "-c", lifecycle_window_script,
            pid, start, p.profile, (char *)NULL); _exit(127);
    }
    int status; pid_t got;
    do { got = waitpid(helper, &status, 0); } while (got < 0 && errno == EINTR);
    return got == helper && WIFEXITED(status) && !WEXITSTATUS(status);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    ArgStateIo *state = NULL; ArgRegistry *registry = NULL; ArgRegistryScan *scan = NULL;
    ArgResourceController *resource = NULL; ArgLifecycleManager *life = NULL;
    Verification v = {0}; ArgCgroupError error = {0};
    ArgInstanceId natural = {{0,0}}, chrome = {{0,0}}, codex = {{0,0}}, last = {{0,0}};
    int lock = -1, result = 1;
    if (arg_state_io_open(&state) != ARG_OK || arg_state_lock(state, &lock) != ARG_OK) goto done;
    char owner[64]; snprintf(owner, sizeof owner, "uid-%lu", (unsigned long)geteuid());
    if (arg_cgroup_open(owner, &v.cgroup, &error) != ARG_CGROUP_OK) goto done;
    const char *slices[] = {"arg-agent.slice", "arg-app.slice"};
    for (size_t i = 0; i < 2; ++i) {
        ArgCgroupUnit unit;
        ArgCgroupResult observed = arg_cgroup_observe(v.cgroup, slices[i], &unit, &error);
        if (observed == ARG_CGROUP_MISSING) continue;
        if (observed != ARG_CGROUP_OK || !unit.owned) goto done;
        ArgCgroupSample sample = {0};
        if (arg_cgroup_sample(v.cgroup, &unit, &sample, &error) != ARG_CGROUP_OK) goto done;
        bool occupied = sample.populated; free(sample.pids);
        if (occupied) { fputs("Existing ARG session is occupied; aborting\n", stderr); goto done; }
    }
    if (arg_resource_create(v.cgroup, state, &resource) != ARG_OK || arg_registry_create(&registry) != ARG_OK ||
        arg_registry_begin(registry, &scan) != ARG_OK) goto done;
    ArgResult collected = arg_registry_collect(scan, state);
    if (arg_registry_publish(registry, &scan) != ARG_OK || collected != ARG_OK) goto done;
    const ArgRegistryProgram *program; struct stat native;
    if (arg_registry_find(registry, "chrome", &program) != ARG_OK || !program->target ||
        stat(program->target, &native) < 0 || arg_process_create(v.cgroup, resource, &v.processes) != ARG_OK) goto done;
    v.device = native.st_dev; v.inode = native.st_ino;
    ArgLifecycleSource source = {&v, observe, count, read_record};
    if (arg_lifecycle_create(v.cgroup, source, &life) != ARG_OK) goto done;
    if (!launch(&v, registry, life, "chrome", &natural) || !close_window(&v, life, natural) ||
        !wait_state(life, natural, true)) goto cleanup;
    puts("NATURAL_EXIT verified=1");
    if (!launch(&v, registry, life, "chrome", &chrome) || !launch(&v, registry, life, "codex", &codex)) goto cleanup;
    if (arg_lifecycle_stop(life, chrome) != ARG_OK || !wait_state(life, chrome, true)) goto cleanup;
    ArgLifecycleInfo other;
    if (arg_lifecycle_find(life, codex, &other) != ARG_OK || other.state != ARG_INSTANCE_RUNNING ||
        !other.main_pid_confirmed) goto cleanup;
    ArgScopeSnapshot scopes;
    if (arg_lifecycle_scopes(life, &scopes) != ARG_OK || scopes.count != 1) goto cleanup;
    printf("SELECTED_STOP verified=1 other_pid=%ld monitored_scopes=%zu\n", (long)other.main_pid, scopes.count);
    if (!launch(&v, registry, life, "chrome", &last)) goto cleanup;
    if (arg_lifecycle_stop_all(life) != ARG_OK) goto cleanup;
    unsigned retries = 0;
    for (unsigned i = 0; i < 250; ++i) {
        arg_lifecycle_poll(life);
        ArgLifecycleStopAll all = arg_lifecycle_stop_all_status(life);
        if (!all.pending) {
            printf("STOP_ALL verified=%d targets=%zu complete=%zu failed=%zu\n",
                all.all_programs_stopped, all.targets, all.completed, all.failed);
            for (size_t j = 0; j < arg_lifecycle_count(life); ++j) {
                ArgLifecycleInfo item;
                if (arg_lifecycle_get(life, j, &item) != ARG_OK) continue;
                ArgProcessInfo process;
                if (arg_process_find(v.processes, item.id, &process) != ARG_OK) continue;
                printf("STOP_ITEM program=%s main=%ld state=%d stage=%d errno=%d pending=%d accepted=%d terminated=%d cleanup=%d child_reaped=%d escaped=%d backend=%d/%d %s\n",
                    item.program, (long)item.main_pid, item.state, item.stage, item.system_errno,
                    item.stop_pending, item.stop_accepted, item.termination_confirmed,
                    item.cleanup_complete, process.child_reaped, process.scope_escaped,
                    item.error.result, item.error.system_errno, item.error.message);
            }
            if (all.all_programs_stopped) result = 0;
            if (!all.all_programs_stopped && retries++ < 2) {
                /* Explicit new caller request, not a hidden backend retry.
                 * poll/repair/revalidate again before forming the new targets. */
                printf("STOP_ALL_NEW_REQUEST retry=%u\n", retries);
                if (arg_lifecycle_stop_all(life) == ARG_OK) continue;
            }
            break;
        }
        tick();
    }
cleanup:
    if (life) {
        if (result) arg_lifecycle_stop_all(life);
        for (unsigned i = 0; i < 150; ++i) {
            arg_lifecycle_poll(life);
            if (arg_lifecycle_destroy(life) == ARG_OK) { life = NULL; break; }
            tick();
        }
        printf("LIFECYCLE_CLEANUP complete=%d\n", !life);
    }
done:
    if (life) { fputs("Managed test instance remains unresolved; no foreign Unit/PID was stopped\n", stderr); return 1; }
    if (v.processes && arg_process_destroy(v.processes) != ARG_OK) {
        fputs("Process Manager remains busy; verify owned test children\n", stderr); return 1;
    }
    if (error.result != ARG_CGROUP_OK && error.result != ARG_CGROUP_MISSING)
        fprintf(stderr, "BACKEND %d/%d %s\n", error.result, error.system_errno, error.message);
    if (scan) arg_registry_publish(registry, &scan);
    arg_registry_destroy(registry); arg_resource_destroy(resource); arg_cgroup_close(v.cgroup);
    if (lock >= 0) close(lock);
    arg_state_io_close(state);
    printf("FINAL result=%d\n", result); return result;
}
