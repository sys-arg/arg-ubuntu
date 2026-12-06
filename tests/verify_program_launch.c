#define _GNU_SOURCE
/* Explicit opt-in Ubuntu User Manager/GUI integration check. This is not part
 * of test-c. It launches one real program, then stops ONLY its confirmed owned
 * scope through Cgroup Manager. Never searches or kills processes by name. */
#include "process_manager.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

static void pause_poll(void)
{
    struct timespec delay = {0, 100000000};
    nanosleep(&delay, NULL);
}

static bool launched_descendant(const ArgProcessInfo *info, ArgSessionPid identity)
{
    for (unsigned depth = 0; depth < 64; ++depth) {
        if (identity.uid != geteuid() || identity.start_time < info->child_start_time) return false;
        if (identity.pid == info->child_pid) return identity.start_time == info->child_start_time;
        if (identity.parent <= 1 || identity.parent == identity.pid ||
            arg_session_inspect(identity.parent, &identity) != ARG_OK) return false;
    }
    return false;
}

static void diagnose(ArgCgroupManager *manager, const ArgProcessInfo *info)
{
    printf("observation state=%d stage=%d scope_confirmed=%d cgroup_error=%d/%d %s\n",
           info->state, info->stage, info->scope_confirmed, info->cgroup_error.result,
           info->cgroup_error.system_errno, info->cgroup_error.message);
    ArgSessionPid root;
    errno = 0;
    ArgResult inspected = arg_session_inspect(info->child_pid, &root);
    if (inspected == ARG_OK)
        printf("launcher_pid=%ld uid=%lu start=%llu exe=%llu:%llu cgroup=%s\n",
               (long)root.pid, (unsigned long)root.uid, (unsigned long long)root.start_time,
               (unsigned long long)root.executable_device,
               (unsigned long long)root.executable_inode, root.cgroup);
    else printf("launcher_inspect=%d errno=%d\n", inspected, errno);
    if (!info->scope_confirmed) return;
    ArgCgroupSample sample = {0};
    ArgCgroupError error;
    if (arg_cgroup_sample(manager, &info->scope, &sample, &error) != ARG_CGROUP_OK) return;
    for (size_t i = 0; i < sample.count; ++i) {
        ArgSessionPid pid;
        errno = 0;
        ArgResult result = arg_session_inspect(sample.pids[i], &pid);
        if (result == ARG_OK)
            printf("scope_pid=%ld parent=%ld uid=%lu start=%llu exe=%llu:%llu cgroup=%s\n",
                   (long)pid.pid, (long)pid.parent, (unsigned long)pid.uid,
                   (unsigned long long)pid.start_time, (unsigned long long)pid.executable_device,
                   (unsigned long long)pid.executable_inode, pid.cgroup);
        else printf("scope_pid=%ld inspect=%d errno=%d\n", (long)sample.pids[i], result, errno);
    }
    free(sample.pids);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || (strcmp(argv[1], "codex") && strcmp(argv[1], "chrome"))) {
        fprintf(stderr, "Usage: %s codex|chrome [hold-seconds:0..60]\n", argv[0]);
        return 2;
    }
    unsigned hold = 15;
    if (argc == 3) {
        char *end;
        unsigned long value = strtoul(argv[2], &end, 10);
        if (!*argv[2] || *end || value > 60) return 2;
        hold = (unsigned)value;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    ArgStateIo *state = NULL;
    ArgCgroupManager *cgroup = NULL;
    ArgResourceController *resource = NULL;
    ArgRegistry *registry = NULL;
    ArgProcessManager *manager = NULL;
    ArgRegistryScan *scan = NULL;
    ArgCgroupError cgroup_error = {0};
    int lock = -1, result = 1;
    if (arg_state_io_open(&state) != ARG_OK || arg_state_lock(state, &lock) != ARG_OK) {
        fprintf(stderr, "Cannot acquire exclusive ARG verification session\n"); goto done;
    }
    char owner[64]; snprintf(owner, sizeof owner, "uid-%lu", (unsigned long)geteuid());
    if (arg_cgroup_open(owner, &cgroup, &cgroup_error) != ARG_CGROUP_OK) {
        fprintf(stderr, "Manager: %s\n", cgroup_error.message); goto done;
    }
    /* Do not change policy while another managed scope is occupied, including
     * processes left by Keep Programs in a previous Controller session. */
    const char *slices[] = {"arg-agent.slice", "arg-app.slice"};
    for (size_t i = 0; i < 2; ++i) {
        ArgCgroupUnit unit;
        ArgCgroupResult observed = arg_cgroup_observe(cgroup, slices[i], &unit, &cgroup_error);
        if (observed == ARG_CGROUP_MISSING) continue;
        if (observed != ARG_CGROUP_OK || !unit.owned) {
            fprintf(stderr, "Cannot confirm exclusive slice ownership\n"); goto done;
        }
        ArgCgroupSample sample = {0};
        if (arg_cgroup_sample(cgroup, &unit, &sample, &cgroup_error) != ARG_CGROUP_OK) goto done;
        bool occupied = sample.populated; free(sample.pids);
        if (occupied) { fprintf(stderr, "Existing ARG programs are running; verification aborted\n"); goto done; }
    }
    if (arg_resource_create(cgroup, state, &resource) != ARG_OK ||
        arg_registry_create(&registry) != ARG_OK ||
        arg_registry_begin(registry, &scan) != ARG_OK) goto done;
    ArgResult collected = arg_registry_collect(scan, state);
    ArgResult published = arg_registry_publish(registry, &scan);
    if (collected != ARG_OK || published != ARG_OK) goto done;
    const ArgRegistryProgram *program = NULL;
    if (arg_registry_find(registry, argv[1], &program) != ARG_OK) goto done;
    printf("registry=%s presence=%d executable=%d runtime=%d path=%s detail=%s\n",
           argv[1], program->view.presence, program->view.executable, program->view.runtime,
           program->path ? program->path : "(none)", program->view.detail);
    struct stat target;
    if (program->target && stat(program->target, &target) == 0)
        printf("native_target=%s exe=%llu:%llu\n", program->target,
               (unsigned long long)target.st_dev, (unsigned long long)target.st_ino);
    if (arg_process_create(cgroup, resource, &manager) != ARG_OK) goto done;
    ArgInstanceId id;
    ArgProcessInfo info;
    ArgResult accepted = arg_process_launch(manager, registry, argv[1],
                                            arg_registry_status(registry).generation, &id, &info);
    if (accepted != ARG_OK) {
        fprintf(stderr, "Admission rejected: result=%d stage=%d errno=%d cgroup=%s\n",
                accepted, info.stage, info.system_errno, info.cgroup_error.message);
        goto done;
    }
    bool running = false;
    for (unsigned i = 0; i < 200; ++i) {
        arg_process_poll(manager); arg_process_find(manager, id, &info);
        if (info.state == ARG_INSTANCE_RUNNING) { running = true; break; }
        if (info.state == ARG_INSTANCE_FAILED) break;
        if (info.scope_escaped) break;
        if (i == 20 || i == 80 || i == 160) diagnose(cgroup, &info);
        pause_poll();
    }
    if (running) {
        printf("RUNNING_OBSERVED; holding %u seconds for GUI and membership observation\n", hold);
        for (unsigned i = 0; i < hold * 10; ++i) {
            arg_process_poll(manager); arg_process_find(manager, id, &info);
            if (info.state != ARG_INSTANCE_RUNNING) running = false;
            if (info.scope_escaped || info.state == ARG_INSTANCE_FAILED) break;
            pause_poll();
        }
        if (running) puts("RUNNING_VERIFIED");
    }
    printf("instance=%016llx%016llx state=%d result=%d stage=%d errno=%d\n",
           (unsigned long long)id.words[0], (unsigned long long)id.words[1],
           info.state, info.result, info.stage, info.system_errno);
    printf("child=%ld child_start=%llu reaped=%d runner_exec=%d main=%ld main_start=%llu confirmed=%d\n",
           (long)info.child_pid, (unsigned long long)info.child_start_time,
           info.child_reaped, info.runner_exec_confirmed, (long)info.main_pid,
           (unsigned long long)info.main_start_time, info.main_pid_confirmed);
    printf("scope=%s cgroup=%s owned=%d populated=%d generation=%llu profile=%s\n",
           info.scope.name, info.scope.control_group, info.scope_confirmed,
           info.owned_and_populated, (unsigned long long)info.scope_generation, info.profile);
    if (info.scope_escaped) {
        printf("SCOPE_ESCAPED pid=%ld start=%llu cgroup=%s; Running withheld for #20\n",
               (long)info.escaped_pid, (unsigned long long)info.escaped_start_time,
               info.escaped_cgroup);
        /* Test-only cleanup of OUR verified launch descendant, never the external
         * desktop Unit. pidfd plus repeated identity/ancestry checks prevent PID reuse. This
         * is not the production #20 reattachment or #21 Stop implementation. */
        ArgSessionPid current, checked;
        int fd = -1;
        if (info.child_reaped ||
            arg_session_inspect(info.escaped_pid, &current) != ARG_OK ||
            current.uid != geteuid() || current.start_time != info.escaped_start_time ||
            strcmp(current.cgroup, info.escaped_cgroup) || !launched_descendant(&info, current) ||
            (fd = (int)syscall(SYS_pidfd_open, info.escaped_pid, 0)) < 0 ||
            arg_session_inspect(info.escaped_pid, &checked) != ARG_OK ||
            checked.start_time != current.start_time || checked.uid != current.uid ||
            strcmp(checked.cgroup, current.cgroup) || !launched_descendant(&info, checked) ||
            syscall(SYS_pidfd_send_signal, fd, SIGTERM, NULL, 0) < 0) {
            if (fd >= 0) close(fd);
            fprintf(stderr, "Escaped-child test cleanup could not be verified\n"); goto done;
        }
        close(fd);
        for (unsigned i = 0; i < 30; ++i) {
            arg_process_poll(manager); arg_process_find(manager, id, &info);
            if (info.child_reaped) break;
            pause_poll();
        }
    }
    arg_process_poll(manager); arg_process_find(manager, id, &info);
    if (!info.child_reaped || info.owned_and_populated) {
        if (!info.scope_confirmed || !info.scope.owned ||
            arg_cgroup_stop(cgroup, &info.scope, &cgroup_error) != ARG_CGROUP_OK) {
            fprintf(stderr, "Owned-scope cleanup not confirmed: %s\n", cgroup_error.message);
            goto done;
        }
    }
    for (unsigned i = 0; i < 200; ++i) {
        arg_process_poll(manager); arg_process_find(manager, id, &info);
        if (arg_process_destroy(manager) == ARG_OK) { manager = NULL; break; }
        pause_poll();
    }
    printf("cleanup=%s child_reaped=%d wait_status=%d\n", manager ? "incomplete" : "complete",
           info.child_reaped, info.child_wait_status);
    result = running && !manager ? 0 : 1;
done:
    if (manager && arg_process_destroy(manager) != ARG_OK)
        fprintf(stderr, "Manager remains busy; no unrelated PID or Unit was signalled\n");
    if (scan) arg_registry_publish(registry, &scan);
    arg_registry_destroy(registry);
    arg_resource_destroy(resource);
    arg_cgroup_close(cgroup);
    if (lock >= 0) close(lock);
    arg_state_io_close(state);
    return result;
}
