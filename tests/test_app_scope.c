#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <stdarg.h>
#include <signal.h>
#include <sys/wait.h>
#include "../src/app_scope.c"

static struct {
    ArgAppScopeTarget target;
    ArgCgroupUnit destination, source;
    ArgCgroupResult request;
    unsigned reads, calls, sent;
    unsigned invalidate_at;
    bool missing, effect, sample_missing, no_member, no_population;
    bool fail_observe, fail_proc, wrong_uid, fail_pidfd, invalidate_guard, replace_after;
    char scratch[256], membership[512], status[512], current[ARG_CGROUP_PATH_MAX];
    pid_t child;
} fixture;

static const ArgInstanceId instance = {{17, 20}};
static ArgCgroupManager *const manager = (ArgCgroupManager *)(uintptr_t)1;

int __real_open(const char *, int, ...);
int __wrap_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list args; va_start(args, flags); mode = va_arg(args, int); va_end(args); }
    char name[64];
    snprintf(name, sizeof name, "/proc/%ld/cgroup", (long)fixture.child);
    if (fixture.child && !strcmp(path, name)) {
        if (fixture.fail_proc) { errno = EACCES; return -1; }
        path = fixture.membership;
    }
    snprintf(name, sizeof name, "/proc/%ld/status", (long)fixture.child);
    if (fixture.wrong_uid && !strcmp(path, name)) path = fixture.status;
    return __real_open(path, flags, mode);
}

long __real_syscall(long, ...);
long __wrap_syscall(long number, ...)
{
    assert(number == SYS_pidfd_open);
    va_list args; va_start(args, number);
    int pid = va_arg(args, int), flags = va_arg(args, int);
    va_end(args);
    if (fixture.fail_pidfd) { errno = ENOSYS; return -1; }
    return __real_syscall(number, pid, flags);
}

static void set_membership(const char *path)
{
    strcpy(fixture.current, path);
    FILE *file = fopen(fixture.membership, "w");
    assert(file && fprintf(file, "0::%s\n", path) > 0 && fclose(file) == 0);
}

static ArgResult lookup(void *context, ArgInstanceId id, ArgAppScopeTarget *out)
{
    assert(context == &fixture);
    ++fixture.reads;
    if (fixture.missing || !as_id(id, instance)) return ARG_UNAVAILABLE;
    *out = fixture.target;
    if (fixture.invalidate_at && fixture.reads >= fixture.invalidate_at)
        out->state = ARG_INSTANCE_STOPPING;
    return ARG_OK;
}

static const ArgAppScopeTracker tracker = {&fixture, lookup};

ArgCgroupResult arg_cgroup_observe(ArgCgroupManager *m, const char *name,
    ArgCgroupUnit *out, ArgCgroupError *error)
{
    assert(m == manager);
    *error = (ArgCgroupError){0};
    if (fixture.fail_observe) {
        error->result = ARG_CGROUP_RETRY; error->system_errno = ETIMEDOUT;
        return ARG_CGROUP_RETRY;
    }
    if (!strcmp(name, fixture.destination.name)) *out = fixture.destination;
    else { assert(!strcmp(name, fixture.source.name)); *out = fixture.source; }
    if (fixture.replace_after && fixture.sent && !strcmp(name, fixture.destination.name))
        ++out->invocation_id[0];
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_sample(ArgCgroupManager *m, const ArgCgroupUnit *expected,
    ArgCgroupSample *out, ArgCgroupError *error)
{
    assert(m == manager && as_same_unit(expected, &fixture.target.scope));
    *error = (ArgCgroupError){0};
    if (fixture.sample_missing) { error->result = ARG_CGROUP_MISSING; return ARG_CGROUP_MISSING; }
    *out = (ArgCgroupSample){.populated = !fixture.no_population, .weight = 100};
    if (!fixture.no_member && !strcmp(fixture.current, expected->control_group)) {
        out->pids = malloc(sizeof *out->pids); assert(out->pids);
        out->pids[0] = fixture.child; out->count = 1;
    }
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_attach_one(ArgCgroupManager *m,
    const ArgCgroupUnit *destination, const ArgCgroupUnit *source, pid_t pid,
    bool (*guard)(void *), void *context, bool *sent, ArgCgroupError *error)
{
    assert(m == manager && as_same_unit(destination, &fixture.destination));
    assert(as_same_unit(source, &fixture.source) && pid == fixture.child);
    ++fixture.calls;
    *sent = false;
    if (fixture.invalidate_guard) fixture.target.state = ARG_INSTANCE_STOPPING;
    if (!guard(context)) {
        *error = (ArgCgroupError){.result = ARG_CGROUP_RETRY, .system_errno = ESTALE};
        return ARG_CGROUP_RETRY;
    }
    *sent = true; ++fixture.sent;
    if (fixture.effect) set_membership(destination->control_group);
    *error = (ArgCgroupError){.result = fixture.request,
        .system_errno = fixture.request == ARG_CGROUP_RETRY ? EINTR :
                        fixture.request == ARG_CGROUP_DENIED ? EACCES : 0};
    return fixture.request;
}

static unsigned descriptors(void)
{
    DIR *directory = opendir("/proc/self/fd"); assert(directory);
    unsigned count = 0;
    while (readdir(directory)) ++count;
    closedir(directory);
    return count;
}

static void reset(void)
{
    fixture.target.state = ARG_INSTANCE_UNKNOWN;
    fixture.target.direct_child_unreaped = true;
    fixture.target.scope_generation = 1;
    fixture.target.id = instance;
    strcpy(fixture.target.program, "chrome");
    fixture.target.group = ARG_GROUP_APP;
    fixture.target.pid = fixture.child;
    pid_t parent;
    assert(as_stat(fixture.child, &parent, &fixture.target.start_time) == 0 && parent == getpid());
    char name[64]; struct stat executable;
    snprintf(name, sizeof name, "/proc/%ld/exe", (long)fixture.child);
    assert(stat(name, &executable) == 0);
    fixture.target.native_device = executable.st_dev;
    fixture.target.native_inode = executable.st_ino;
    fixture.target.scope = (ArgCgroupUnit){.owned = true, .transient = true, .device = 5, .inode = 7};
    strcpy(fixture.target.scope.name, "arg-chrome-00000000000000110000000000000014.scope");
    strcpy(fixture.target.scope.description, "ARG test-owner chrome");
    snprintf(fixture.target.scope.control_group, sizeof fixture.target.scope.control_group,
        "/test/user-manager/arg.slice/arg-app.slice/%s", fixture.target.scope.name);
    strcpy(fixture.target.scope.slice, "arg-app.slice");
    strcpy(fixture.target.scope.active_state, "active");
    fixture.target.scope.invocation_id[0] = 1;
    fixture.destination = fixture.target.scope;
    fixture.source = (ArgCgroupUnit){.transient = true, .device = 5, .inode = 9};
    snprintf(fixture.source.name, sizeof fixture.source.name, "app-com.google.Chrome-%ld.scope", (long)fixture.child);
    snprintf(fixture.source.control_group, sizeof fixture.source.control_group,
        "/test/user-manager/app.slice/%s", fixture.source.name);
    strcpy(fixture.source.slice, "app.slice"); strcpy(fixture.source.active_state, "active");
    fixture.source.invocation_id[0] = 2;
    fixture.request = ARG_CGROUP_OK;
    fixture.reads = fixture.calls = fixture.sent = fixture.invalidate_at = 0;
    fixture.missing = fixture.sample_missing = fixture.no_member = fixture.no_population = false;
    fixture.fail_observe = fixture.fail_proc = fixture.wrong_uid = fixture.fail_pidfd = false;
    fixture.invalidate_guard = fixture.replace_after = false;
    fixture.effect = true;
    set_membership(fixture.source.control_group);
}

static ArgAppScopeReport reconcile(bool success)
{
    unsigned before = descriptors();
    ArgAppScopeReport out;
    ArgResult result = arg_app_scope_reconcile(manager, &tracker, instance, &out);
    assert(result == out.result && descriptors() == before);
    assert(success == (result == ARG_OK));
    assert(success == out.membership_verified);
    assert(out.state == (success ? ARG_INSTANCE_RUNNING : ARG_INSTANCE_UNKNOWN));
    return out;
}

static void test_normal(void)
{
    reset();
    ArgAppScopeReport out = reconcile(true);
    assert(out.escaped && out.may_have_sent && out.request_accepted && fixture.sent == 1);
    assert(out.pid == fixture.child && out.scope_generation == 1);
    assert(!strcmp(out.source.control_group, fixture.source.control_group));
    out = reconcile(true);
    assert(!out.escaped && !out.may_have_sent && !out.request_accepted && fixture.sent == 1);
    reset(); set_membership(fixture.destination.control_group);
    reconcile(true); assert(fixture.calls == 0);
}

static void test_uncertain(void)
{
    reset(); fixture.request = ARG_CGROUP_RETRY;
    ArgAppScopeReport out = reconcile(true);
    assert(out.may_have_sent && !out.request_accepted && out.mutation_error.system_errno == EINTR);
    assert(fixture.sent == 1); reconcile(true); assert(fixture.sent == 1);
    reset(); fixture.request = ARG_CGROUP_RETRY; fixture.effect = false;
    out = reconcile(false);
    assert(out.may_have_sent && !out.request_accepted && fixture.sent == 1);
    set_membership(fixture.destination.control_group); /* A later observation already shows membership. */
    reconcile(true); assert(fixture.sent == 1);
    reset(); fixture.effect = false;
    out = reconcile(false); assert(out.request_accepted && !out.membership_verified && fixture.sent == 1);
    reset(); fixture.request = ARG_CGROUP_DENIED; fixture.effect = false;
    out = reconcile(false); assert(out.mutation_error.result == ARG_CGROUP_DENIED);
    reset(); fixture.no_member = true; reconcile(false);
    reset(); fixture.no_population = true; reconcile(false);
    reset(); fixture.sample_missing = true; reconcile(false);
    reset(); fixture.replace_after = true; reconcile(false);
}

static void test_rejections(void)
{
    reset(); fixture.missing = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.target.state = ARG_INSTANCE_STOPPING; reconcile(false); assert(!fixture.calls);
    reset(); fixture.target.direct_child_unreaped = false; reconcile(false); assert(!fixture.calls);
    reset(); ++fixture.target.id.words[0]; reconcile(false); assert(!fixture.calls);
    reset(); ++fixture.target.start_time; reconcile(false); assert(!fixture.calls);
    reset(); ++fixture.target.native_inode; reconcile(false); assert(!fixture.calls);
    reset(); fixture.target.scope_generation = 0; reconcile(false); assert(!fixture.calls);
    reset(); fixture.target.group = ARG_GROUP_AGENT; reconcile(false); assert(!fixture.calls);
    reset(); strcpy(fixture.target.program, "vscode");
    assert(reconcile(false).result == ARG_UNSUPPORTED && !fixture.calls);
    reset(); fixture.destination.owned = false; reconcile(false); assert(!fixture.calls);
    reset(); fixture.destination.delegate = true; reconcile(false); assert(!fixture.calls);
    reset(); ++fixture.destination.invocation_id[0]; reconcile(false); assert(!fixture.calls);
    reset(); ++fixture.destination.inode; reconcile(false); assert(!fixture.calls);
    reset(); fixture.fail_observe = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.fail_proc = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.wrong_uid = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.fail_pidfd = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.source.owned = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.source.delegate = true; reconcile(false); assert(!fixture.calls);
    reset(); fixture.source.transient = false; reconcile(false); assert(!fixture.calls);
    reset(); strcpy(fixture.source.active_state, "inactive"); reconcile(false); assert(!fixture.calls);
    reset(); strcpy(fixture.source.control_group, "/another-user/app.slice/foreign.scope");
    reconcile(false); assert(!fixture.calls);
    reset(); set_membership("/test/user-manager/app.slice/app-com.google.Chrome-1.scope");
    reconcile(false); assert(!fixture.calls);
    reset(); fixture.invalidate_at = 2; reconcile(false); assert(!fixture.calls);
    reset(); fixture.invalidate_guard = true; reconcile(false); assert(fixture.calls == 1 && !fixture.sent);
}

int main(void)
{
    assert(geteuid() != 0);
    strcpy(fixture.scratch, "/tmp/arg-app-scope-test-XXXXXX"); assert(mkdtemp(fixture.scratch));
    snprintf(fixture.membership, sizeof fixture.membership, "%s/cgroup", fixture.scratch);
    snprintf(fixture.status, sizeof fixture.status, "%s/status", fixture.scratch);
    FILE *status = fopen(fixture.status, "w");
    assert(status && fputs("Uid:\t0\t0\t0\t0\n", status) >= 0 && fclose(status) == 0);
    int gate[2]; assert(pipe(gate) == 0);
    fixture.child = fork(); assert(fixture.child >= 0);
    if (!fixture.child) {
        close(gate[1]); char byte; ssize_t got = read(gate[0], &byte, 1); (void)got; _exit(0);
    }
    close(gate[0]);
    test_normal(); test_uncertain(); test_rejections();
    assert(kill(fixture.child, 0) == 0); /* Module neither signalled nor reaped it. */
    reset();
    close(gate[1]);
    siginfo_t exited;
    assert(waitid(P_PID, (id_t)fixture.child, &exited, WEXITED | WNOWAIT) == 0);
    reconcile(false); assert(!fixture.calls); /* A zombie is not a migration candidate. */
    int child_status; assert(waitpid(fixture.child, &child_status, 0) == fixture.child);
    assert(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
    assert(unlink(fixture.membership) == 0 && unlink(fixture.status) == 0 && rmdir(fixture.scratch) == 0);
    puts("App scope tracker/PID/membership tests passed");
    return 0;
}
