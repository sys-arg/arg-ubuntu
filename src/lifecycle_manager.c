#define _GNU_SOURCE
#include "lifecycle_manager.h"
#include "state_manager.h"
#include "cgroup_manager_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

typedef struct LifecycleEntry LifecycleEntry;
struct LifecycleEntry {
    LifecycleEntry *next;
    ArgLifecycleObservation last;
    ArgLifecycleInfo info;
    ArgStateProfile *profile;
    ArgCgroupError stop_error;
    int main_fd;
    ArgInstanceState terminal_state;
    bool seen, valid, foreign, escaped, have_scope, profile_pinned, batch;
    bool stop_failure;
    bool main_exited;
    ArgInstanceState failure_state;
    ArgLifecycleStage failure_stage;
    ArgResult failure_result;
    int failure_errno;
    int64_t deadline;
};

struct ArgLifecycleManager {
    ArgCgroupManager *cgroup;
    ArgLifecycleSource source;
    LifecycleEntry *first;
    size_t count;
    ArgScope *scopes;
    size_t scope_count;
    bool current, batching, published;
    ArgLifecycleStopAll all;
};

static int64_t lm_clock(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) < 0) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool lm_id(ArgInstanceId a, ArgInstanceId b)
{
    return a.words[0] == b.words[0] && a.words[1] == b.words[1];
}

static LifecycleEntry *lm_find(const ArgLifecycleManager *m, ArgInstanceId id)
{
    for (LifecycleEntry *p = m->first; p; p = p->next) if (lm_id(p->info.id, id)) return p;
    return NULL;
}

static void lm_error(LifecycleEntry *p, ArgInstanceState state, ArgResult result,
    ArgLifecycleStage stage, int number)
{
    p->info.state = state; p->info.result = result;
    p->info.stage = stage; p->info.system_errno = number;
    p->info.main_pid_confirmed = p->info.stop_available = false;
}

static void lm_stop_failure(LifecycleEntry *p, ArgInstanceState state,
    ArgResult result, ArgLifecycleStage stage, int number)
{
    p->stop_failure = true;
    p->failure_state = state; p->failure_stage = stage;
    p->failure_result = result; p->failure_errno = number;
    p->stop_error = p->info.error;
    p->info.stop = (ArgLifecycleStopResult){.requested = true, .result = result,
        .stage = stage, .system_errno = number, .error = p->info.error};
    lm_error(p, state, result, stage, number);
}

static void lm_timeout(LifecycleEntry *p, bool active)
{
    p->info.stop_pending = false;
    /* Preserve the last observation failure; the deadline itself is exposed
     * as STOP/ETIMEDOUT even when Unit/sample validation returned early. */
    if (p->info.error.result == ARG_CGROUP_OK) {
        int number = p->info.system_errno ? p->info.system_errno : ETIMEDOUT;
        p->info.error = (ArgCgroupError){.result = ARG_CGROUP_RETRY, .system_errno = number};
        strcpy(p->info.error.message, "Stop completion not confirmed before observation deadline");
    }
    lm_stop_failure(p, active ? ARG_INSTANCE_CLEANUP_FAILED : ARG_INSTANCE_UNKNOWN,
        ARG_FAILED, ARG_LIFECYCLE_STOP, ETIMEDOUT);
}

static bool lm_unit_equal(const ArgCgroupUnit *a, const ArgCgroupUnit *b)
{
    return a->device == b->device && a->inode == b->inode &&
        !memcmp(a->invocation_id, b->invocation_id, 16) &&
        !strcmp(a->name, b->name) && !strcmp(a->description, b->description) &&
        !strcmp(a->slice, b->slice) && !strcmp(a->control_group, b->control_group);
}

static bool lm_valid(const ArgLifecycleObservation *s)
{
    if (!(s->id.words[0] || s->id.words[1]) || s->child_pid <= 0 ||
        (!s->child_start_time && !(s->child_reaped && s->payload_not_started && !s->main_pid)) ||
        !memchr(s->program, 0, sizeof s->program) ||
        !memchr(s->profile, 0, sizeof s->profile) ||
        !memchr(s->scope.name, 0, sizeof s->scope.name) ||
        !memchr(s->scope.description, 0, sizeof s->scope.description) ||
        !memchr(s->scope.slice, 0, sizeof s->scope.slice) ||
        !memchr(s->scope.control_group, 0, sizeof s->scope.control_group) ||
        (s->group != ARG_GROUP_AGENT && s->group != ARG_GROUP_APP)) return false;
    if ((strcmp(s->program, "codex") || s->group != ARG_GROUP_AGENT) &&
        (strcmp(s->program, "chrome") || s->group != ARG_GROUP_APP)) return false;
    if ((s->main_exited && (s->main_pid <= 0 || !s->main_start_time)) ||
        (s->payload_not_started && (s->main_pid || !s->child_reaped)) ||
        (s->invocation_exited && (s->main_pid || !s->child_reaped || !s->child_start_time || s->scope_escaped)))
        return false;
    char name[256];
    snprintf(name, sizeof name, "arg-%s-%016llx%016llx.scope", s->program,
        (unsigned long long)s->id.words[0], (unsigned long long)s->id.words[1]);
    return !strcmp(name, s->scope.name);
}

/* Recheck a trusted main PID/start-time/UID and exact cgroup. Lookup errors
 * are not termination proof. pidfd remains tied to the original process. */
static bool lm_main_identity(const ArgLifecycleObservation *s, bool require_membership)
{
    if (s->main_pid <= 0 || !s->main_start_time) return false;
    char path[64], text[8192];
    snprintf(path, sizeof path, "/proc/%ld/stat", (long)s->main_pid);
    FILE *f = fopen(path, "re");
    if (!f) return false;
    bool read_ok = fgets(text, sizeof text, f) != NULL; fclose(f);
    char *end = read_ok ? strrchr(text, ')') : NULL;
    if (!end || end[1] != ' ') return false;
    char *cursor = end + 2, *word = NULL;
    for (unsigned i = 3; i <= 22; ++i) { word = strsep(&cursor, " "); if (!word || !*word) return false; }
    char *tail; errno = 0;
    uint64_t start = strtoull(word, &tail, 10);
    if (errno || *tail || start != s->main_start_time) return false;
    snprintf(path, sizeof path, "/proc/%ld/status", (long)s->main_pid);
    f = fopen(path, "re"); if (!f) return false;
    bool owned = false;
    while (fgets(text, sizeof text, f)) {
        unsigned long real, effective;
        if (sscanf(text, "Uid: %lu %lu", &real, &effective) == 2) {
            owned = effective == geteuid(); break;
        }
    }
    fclose(f); if (!owned) return false;
    if (!require_membership) return true;
    snprintf(path, sizeof path, "/proc/%ld/cgroup", (long)s->main_pid);
    f = fopen(path, "re"); if (!f) return false;
    bool member = false;
    while (fgets(text, sizeof text, f)) {
        text[strcspn(text, "\n")] = 0;
        if (!strncmp(text, "0::", 3) && !strcmp(text + 3, s->scope.control_group)) member = true;
    }
    fclose(f);
    return member;
}

static int lm_main_ended(LifecycleEntry *p)
{
    if (p->main_exited) return 1;
    if (p->main_fd < 0) {
        const ArgLifecycleObservation *s = &p->last;
        bool explicit_exit = s->main_exited && s->main_pid == p->info.main_pid &&
            s->main_start_time == p->info.main_start_time;
        bool never_started = s->payload_not_started && !p->info.main_pid && s->child_reaped;
        bool invocation_ended = s->invocation_exited && !p->info.main_pid && !p->escaped &&
            s->child_reaped && p->profile_pinned && arg_state_profile_unused(p->profile) == ARG_OK;
        if (explicit_exit || never_started || invocation_ended) p->main_exited = true;
        return p->main_exited;
    }
    struct pollfd fd = {.fd = p->main_fd, .events = POLLIN};
    int result = poll(&fd, 1, 0);
    if (result < 0 || (result && !(fd.revents & POLLIN))) return -1;
    if (result > 0) {
        p->main_exited = true;
        close(p->main_fd); p->main_fd = -1;
    }
    return p->main_exited;
}

static void lm_terminal(LifecycleEntry *p)
{
    p->info.state = p->terminal_state;
    bool failed = p->terminal_state == ARG_INSTANCE_FAILED;
    p->info.result = failed ? (p->info.launch_result == ARG_OK ? ARG_FAILED : p->info.launch_result) : ARG_OK;
    p->info.stage = failed ? ARG_LIFECYCLE_TRACKER : ARG_LIFECYCLE_NONE;
    p->info.system_errno = failed ? p->info.launch_errno : 0;
}

static void lm_cleanup(LifecycleEntry *p)
{
    if (!p->info.cleanup_complete) {
        if (!p->profile_pinned || arg_state_profile_cleanup(p->profile) != ARG_OK) {
            lm_error(p, ARG_INSTANCE_CLEANUP_FAILED, ARG_FAILED, ARG_LIFECYCLE_CLEANUP, errno);
            if (p->info.stop.requested && p->info.stop.result == ARG_BUSY)
                p->info.stop = (ArgLifecycleStopResult){.requested = true, .result = ARG_FAILED,
                    .stage = ARG_LIFECYCLE_CLEANUP, .system_errno = p->info.system_errno,
                    .error = p->info.error};
            return;
        }
        p->info.cleanup_complete = true;
        arg_state_profile_release(p->profile); p->profile = NULL;
    }
    if (p->info.stop.requested && p->info.stop.result == ARG_BUSY)
        p->info.stop = (ArgLifecycleStopResult){.requested = true, .result = ARG_OK};
    lm_terminal(p);
}

static void lm_refresh(ArgLifecycleManager *m, LifecycleEntry *p)
{
    ArgLifecycleInfo *v = &p->info;
    const ArgLifecycleObservation *s = &p->last;
    bool stop_failed = p->stop_failure;
    v->main_pid_confirmed = v->stop_available = v->owned_and_populated = false;
    if (v->termination_confirmed) {
        lm_cleanup(p);
        return;
    }
    p->escaped |= s->scope_escaped;
    if (s->main_pid > 0 && s->main_start_time) {
        v->main_pid = s->main_pid; v->main_start_time = s->main_start_time;
    }
    if (!p->main_exited && lm_main_identity(s, false)) {
        if (p->main_fd < 0) {
            int fd = (int)syscall(SYS_pidfd_open, s->main_pid, 0);
            if (fd >= 0 && lm_main_identity(s, false)) p->main_fd = fd;
            else if (fd >= 0) close(fd);
        }
        if (p->main_fd >= 0 && s->main_pid_confirmed && !s->scope_escaped && lm_main_identity(s, true)) {
            v->main_pid_confirmed = true; p->escaped = false;
        }
    }
    if (lm_main_ended(p) == 1) p->escaped = false;
    ArgCgroupUnit current;
    ArgCgroupResult observed = arg_cgroup_observe(m->cgroup, v->scope.name, &current, &v->error);
    bool active = observed == ARG_CGROUP_OK && current.owned && !current.delegate;
    if (active) {
        if (!s->scope_confirmed || !s->scope_generation || !lm_unit_equal(&current, &s->scope) ||
            (p->have_scope && (!lm_unit_equal(&v->scope, &current) ||
                              v->scope_generation != s->scope_generation))) {
            p->foreign = p->have_scope && !lm_unit_equal(&v->scope, &current);
            v->error = (ArgCgroupError){.result = ARG_CGROUP_NOT_OWNED, .system_errno = ESTALE};
            strcpy(v->error.message, "Observed scope identity changed");
            lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_SCOPE, ESTALE); return;
        }
        v->scope = current; v->scope_generation = s->scope_generation; p->have_scope = true;
        ArgCgroupSample sample = {0};
        if (arg_cgroup_sample(m->cgroup, &current, &sample, &v->error) != ARG_CGROUP_OK) {
            lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_SCOPE, v->error.system_errno); return;
        }
        bool member = false;
        for (size_t i = 0; i < sample.count; ++i) if (sample.pids[i] == v->main_pid) member = true;
        v->owned_and_populated = sample.populated; free(sample.pids);
        v->main_pid_confirmed &= member && sample.populated && !p->escaped;
        if (p->escaped || (p->main_fd >= 0 && lm_main_ended(p) == 0 && !v->main_pid_confirmed)) {
            lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_PID, EXDEV);
        } else {
            v->state = v->stop_pending ? ARG_INSTANCE_STOPPING :
                stop_failed ? p->failure_state : s->state;
            v->result = v->stop_pending ? ARG_BUSY : stop_failed ? p->failure_result : s->result;
            v->stage = v->stop_pending ? ARG_LIFECYCLE_STOP :
                stop_failed ? p->failure_stage : ARG_LIFECYCLE_NONE;
            v->system_errno = v->stop_pending ? p->stop_error.system_errno :
                stop_failed ? p->failure_errno : s->system_errno;
            if (v->stop_pending) v->error = p->stop_error;
            if (v->state == ARG_INSTANCE_RUNNING && !v->main_pid_confirmed)
                lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_PID, EAGAIN);
            if (v->state == ARG_INSTANCE_EXITED)
                lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_SCOPE, EAGAIN);
            v->stop_available = !v->stop_pending && !p->escaped &&
                (v->main_pid_confirmed || lm_main_ended(p) == 1 ||
                 s->payload_not_started);
        }
    } else if (observed == ARG_CGROUP_OK &&
        strcmp(current.active_state, "inactive") && strcmp(current.active_state, "failed")) {
        p->foreign = strcmp(current.description, v->scope.description) ||
            (p->have_scope && !lm_unit_equal(&current, &v->scope));
        lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_SCOPE, EPERM);
    } else if (observed != ARG_CGROUP_OK && observed != ARG_CGROUP_MISSING) {
        lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_SCOPE, v->error.system_errno);
    }
    if (s->child_reaped && lm_main_ended(p) == 1 &&
        arg_cgroup_confirm_scope_end(m->cgroup, &v->scope, &v->error) == ARG_CGROUP_OK) {
        v->termination_confirmed = true; v->stop_pending = v->stop_available = false;
        p->stop_failure = false;
        v->main_pid_confirmed = v->owned_and_populated = false;
        v->state = s->state == ARG_INSTANCE_FAILED && !v->stop_accepted ? ARG_INSTANCE_FAILED : ARG_INSTANCE_EXITED;
        p->terminal_state = v->state;
        lm_cleanup(p);
    } else if (!active && v->stage == ARG_LIFECYCLE_NONE) {
        lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_SCOPE, EAGAIN);
    }
}

static void lm_update_batch(ArgLifecycleManager *m)
{
    if (m->batching) {
        m->all = (ArgLifecycleStopAll){.result = ARG_BUSY};
        for (LifecycleEntry *p = m->first; p; p = p->next) {
            if (!p->batch) continue;
            ++m->all.targets;
            if (p->info.termination_confirmed && p->info.cleanup_complete) ++m->all.completed;
            else if (p->info.stop_pending) m->all.pending = true;
            else ++m->all.failed;
        }
        if (!m->all.pending) {
            m->batching = false;
            m->all.all_programs_stopped = !m->all.failed && m->current;
            m->all.result = m->all.all_programs_stopped ? ARG_OK : ARG_FAILED;
        }
    }
}

static ArgResult lm_publish(ArgLifecycleManager *m)
{
    lm_update_batch(m);
    m->published = false;
    if (m->count > SIZE_MAX / sizeof *m->scopes) return ARG_FAILED;
    ArgScope *scopes = calloc(m->count ? m->count : 1, sizeof *scopes);
    if (!scopes) return ARG_FAILED;
    free(m->scopes); m->scopes = scopes; m->scope_count = 0;
    for (LifecycleEntry *p = m->first; p; p = p->next) {
        const ArgLifecycleInfo *v = &p->info;
        if (v->termination_confirmed || p->foreign) continue;
        scopes[m->scope_count++] = (ArgScope){.instance = v->id, .group = v->group, .state = v->state,
            .main_pid_confirmed = v->main_pid_confirmed, .main_pid = v->main_pid,
            .owned_and_populated = v->owned_and_populated,
            .cgroup_path = v->owned_and_populated ? v->scope.control_group : NULL,
            .scope_generation = v->scope_generation};
    }
    m->published = true;
    return ARG_OK;
}

ArgResult arg_lifecycle_create(ArgCgroupManager *cgroup, ArgLifecycleSource source,
    ArgLifecycleManager **out)
{
    if (!out) return ARG_INVALID;
    *out = NULL;
    if (!cgroup || !source.poll || !source.count || !source.read) return ARG_INVALID;
    if (!geteuid() || getuid() != geteuid()) return ARG_UNAVAILABLE;
    ArgLifecycleManager *m = calloc(1, sizeof *m);
    if (!m) return ARG_FAILED;
    m->cgroup = cgroup; m->source = source; *out = m;
    return ARG_OK;
}

ArgResult arg_lifecycle_poll(ArgLifecycleManager *m)
{
    if (!m) return ARG_INVALID;
    m->current = m->published = false;
    for (LifecycleEntry *p = m->first; p; p = p->next) p->seen = p->valid = p->foreign = false;
    ArgResult result = m->source.poll(m->source.context);
    size_t count = result == ARG_OK ? m->source.count(m->source.context) : 0;
    for (size_t i = 0; i < count; ++i) {
        ArgLifecycleObservation s;
        if (m->source.read(m->source.context, i, &s) != ARG_OK || !lm_valid(&s)) {
            result = ARG_UNAVAILABLE; continue;
        }
        LifecycleEntry *p = lm_find(m, s.id);
        if (!p) {
            p = calloc(1, sizeof *p);
            if (!p) { result = ARG_FAILED; continue; }
            p->main_fd = -1; p->info.id = s.id; p->info.group = s.group;
            strcpy(p->info.program, s.program); p->info.scope = s.scope;
            if (!p->info.scope.slice[0]) strcpy(p->info.scope.slice,
                s.group == ARG_GROUP_AGENT ? "arg-agent.slice" : "arg-app.slice");
            p->next = m->first; m->first = p; ++m->count;
            p->batch = m->batching;
        }
        if (p->seen || p->info.group != s.group || strcmp(p->info.program, s.program) ||
            (p->info.main_pid && s.main_pid && (p->info.main_pid != s.main_pid ||
             p->info.main_start_time != s.main_start_time)) ||
            (p->last.child_pid && (p->last.child_pid != s.child_pid ||
             p->last.child_start_time != s.child_start_time || strcmp(p->last.profile, s.profile)))) {
            p->valid = false; result = ARG_UNAVAILABLE; continue;
        }
        p->seen = p->valid = true; p->last = s;
        if (s.state == ARG_INSTANCE_FAILED && s.result != ARG_OK && !p->info.stop_accepted &&
            p->info.launch_result == ARG_OK) {
            p->info.launch_result = s.result; p->info.launch_errno = s.system_errno;
            p->info.launch_stage = s.launch_stage;
        }
        if (!p->profile_pinned && arg_state_profile_pin(s.id, s.profile, &p->profile) == ARG_OK)
            p->profile_pinned = true;
    }
    for (LifecycleEntry *p = m->first; p; p = p->next) {
        if (!p->seen || !p->valid) {
            result = ARG_UNAVAILABLE; p->info.owned_and_populated = false;
            if (!p->info.termination_confirmed)
                lm_error(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_TRACKER, ESTALE);
        } else lm_refresh(m, p);
        int64_t now = lm_clock();
        if (p->info.stop_pending && (now < 0 || now >= p->deadline))
            lm_timeout(p, p->info.owned_and_populated);
    }
    m->current = result == ARG_OK;
    if (lm_publish(m) != ARG_OK) return ARG_FAILED;
    return result;
}

size_t arg_lifecycle_count(const ArgLifecycleManager *m) { return m ? m->count : 0; }

ArgResult arg_lifecycle_get(const ArgLifecycleManager *m, size_t index, ArgLifecycleInfo *out)
{
    if (!m || !out) return ARG_INVALID;
    LifecycleEntry *p = m->first;
    while (p && index--) p = p->next;
    if (!p) return ARG_UNAVAILABLE;
    *out = p->info; return ARG_OK;
}

ArgResult arg_lifecycle_find(const ArgLifecycleManager *m, ArgInstanceId id, ArgLifecycleInfo *out)
{
    if (!m || !out) return ARG_INVALID;
    LifecycleEntry *p = lm_find(m, id);
    if (!p) return ARG_UNAVAILABLE;
    *out = p->info; return ARG_OK;
}

static ArgResult lm_stop_one(ArgLifecycleManager *m, LifecycleEntry *p)
{
    if (p->info.stop_pending) return ARG_BUSY;
    if (p->info.termination_confirmed) return ARG_UNAVAILABLE;
    p->info.stop = (ArgLifecycleStopResult){.requested = true, .result = ARG_BUSY, .stage = ARG_LIFECYCLE_STOP};
    if (!p->valid || !p->info.stop_available) {
        ArgLifecycleStage stage = p->info.stage == ARG_LIFECYCLE_NONE ? ARG_LIFECYCLE_PID : p->info.stage;
        int number = p->info.system_errno ? p->info.system_errno : EAGAIN;
        if (p->info.error.result == ARG_CGROUP_OK) {
            p->info.error = (ArgCgroupError){.result = ARG_CGROUP_NOT_OWNED, .system_errno = number};
            strcpy(p->info.error.message, "Stop target preconditions not verified");
        }
        p->info.stop_accepted = false;
        lm_stop_failure(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, stage, number);
        return ARG_UNAVAILABLE;
    }
    if (p->info.main_pid_confirmed && !lm_main_identity(&p->last, true)) {
        p->info.error = (ArgCgroupError){.result = ARG_CGROUP_NOT_OWNED, .system_errno = ESTALE};
        strcpy(p->info.error.message, "Stop main PID identity or membership changed");
        p->info.stop_accepted = false;
        lm_stop_failure(p, ARG_INSTANCE_UNKNOWN, ARG_UNAVAILABLE, ARG_LIFECYCLE_PID, ESTALE);
        return ARG_UNAVAILABLE;
    }
    int64_t now = lm_clock();
    if (now < 0) {
        lm_stop_failure(p, ARG_INSTANCE_UNKNOWN, ARG_FAILED, ARG_LIFECYCLE_STOP, errno);
        return ARG_FAILED;
    }
    ArgCgroupResult result = arg_cgroup_stop(m->cgroup, &p->info.scope, &p->info.error);
    p->stop_error = p->info.error;
    p->info.stop.error = p->info.error; p->info.stop.system_errno = p->info.error.system_errno;
    p->info.stop_accepted = result == ARG_CGROUP_OK;
    if (result != ARG_CGROUP_OK && result != ARG_CGROUP_RETRY) {
        lm_stop_failure(p, ARG_INSTANCE_CLEANUP_FAILED, ARG_FAILED, ARG_LIFECYCLE_STOP, p->info.error.system_errno);
        return ARG_FAILED;
    }
    p->stop_failure = false;
    p->info.stop_pending = true; p->deadline = now + 10000;
    lm_error(p, ARG_INSTANCE_STOPPING, ARG_BUSY, ARG_LIFECYCLE_STOP, p->info.error.system_errno);
    return ARG_OK;
}

ArgResult arg_lifecycle_stop(ArgLifecycleManager *m, ArgInstanceId id)
{
    if (!m || !(id.words[0] || id.words[1])) return ARG_INVALID;
    if (m->batching) return ARG_BUSY;
    if (arg_lifecycle_poll(m) == ARG_FAILED) return ARG_FAILED;
    LifecycleEntry *p = lm_find(m, id);
    if (!p) return ARG_UNAVAILABLE;
    ArgResult result = lm_stop_one(m, p);
    (void)lm_publish(m); /* Monitor publication cannot reject a sent request. */
    return result;
}

ArgResult arg_lifecycle_stop_all(ArgLifecycleManager *m)
{
    if (!m) return ARG_INVALID;
    if (m->batching) return ARG_BUSY;
    if (arg_lifecycle_poll(m) == ARG_FAILED) return ARG_FAILED;
    m->batching = true;
    for (LifecycleEntry *p = m->first; p; p = p->next) {
        p->batch = !(p->info.termination_confirmed && p->info.cleanup_complete);
        if (!p->batch || p->info.stop_pending) continue;
        if (p->info.termination_confirmed) continue; /* Cleanup retried by poll. */
        lm_stop_one(m, p);
    }
    (void)lm_publish(m);
    return ARG_OK;
}

ArgLifecycleStopAll arg_lifecycle_stop_all_status(const ArgLifecycleManager *m)
{
    return m ? m->all : (ArgLifecycleStopAll){.result = ARG_INVALID};
}

ArgResult arg_lifecycle_scopes(const ArgLifecycleManager *m, ArgScopeSnapshot *out)
{
    if (!out) return ARG_INVALID;
    *out = (ArgScopeSnapshot){0};
    if (!m) return ARG_INVALID;
    if (!m->published) return ARG_UNAVAILABLE;
    *out = (ArgScopeSnapshot){m->scopes, m->scope_count};
    return ARG_OK;
}

ArgResult arg_lifecycle_destroy(ArgLifecycleManager *m)
{
    if (!m) return ARG_INVALID;
    if (!m->current || m->batching) return ARG_BUSY;
    for (LifecycleEntry *p = m->first; p; p = p->next)
        if (!p->info.termination_confirmed || !p->info.cleanup_complete) return ARG_BUSY;
    while (m->first) {
        LifecycleEntry *p = m->first; m->first = p->next;
        if (p->main_fd >= 0) close(p->main_fd);
        arg_state_profile_release(p->profile); free(p);
    }
    free(m->scopes); free(m); return ARG_OK;
}
