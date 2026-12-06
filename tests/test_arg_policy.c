#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

/* Standalone tests compile the production policy and State I/O implementations.
 * Temporary XDG paths are private to this process. The default build uses a
 * cgroup test double; ARG_POLICY_INTEGRATION explicitly uses real systemd.
 */
#ifndef ARG_POLICY_INTEGRATION
#define arg_state_runtime_open host_state_runtime_open
#endif
#include "../src/state_io.c"
#ifndef ARG_POLICY_INTEGRATION
#undef arg_state_runtime_open
static int recovery_fixture;
int arg_state_runtime_open(void);
#endif
#include "../src/policy_manager.c"
#include "../src/logger.c"
#ifndef ARG_POLICY_INTEGRATION
static int fixture_recovery_unlink(int directory, const char *name, int flags);
static ArgResult fixture_recovery_write(int directory, const char *name,
                                        const void *data, size_t size);
#define unlinkat fixture_recovery_unlink
#define arg_state_write_at fixture_recovery_write
#endif
#include "../src/resource_controller.c"
#ifndef ARG_POLICY_INTEGRATION
#undef unlinkat
#undef arg_state_write_at
#endif

#include <assert.h>
#include <limits.h>
#include <sys/wait.h>

static void expect_weights(ArgPolicySelection selection, uint64_t agent,
                            uint64_t app)
{
    ArgWeights weights;
    assert(arg_policy_weights(selection, &weights) == ARG_OK);
    assert(weights.agent == agent && weights.app == app);
}

static void test_conversion(void)
{
    expect_weights((ArgPolicySelection){ARG_POLICY_BALANCED, 0}, 100, 100);
    expect_weights((ArgPolicySelection){ARG_POLICY_TO_APP, 0}, 100, 400);
    expect_weights((ArgPolicySelection){ARG_POLICY_TO_AGENT, 0}, 400, 100);
    expect_weights((ArgPolicySelection){ARG_POLICY_CUSTOM, 1}, 5, 495);
    expect_weights((ArgPolicySelection){ARG_POLICY_CUSTOM, 99}, 495, 5);
    expect_weights((ArgPolicySelection){ARG_POLICY_CUSTOM, 65}, 325, 175);
    expect_weights((ArgPolicySelection){ARG_POLICY_CUSTOM, 50}, 250, 250);
    ArgWeights unchanged = { 123, 456 };
    const ArgPolicySelection invalid[] = {
        { ARG_POLICY_CUSTOM, 0 }, { ARG_POLICY_CUSTOM, 100 },
        { ARG_POLICY_CUSTOM, UINT_MAX }, { ARG_POLICY_BALANCED, 50 },
        { (ArgPolicyMode)-1, 0 }, { (ArgPolicyMode)4, 0 }
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        assert(arg_policy_weights(invalid[i], &unchanged) == ARG_INVALID);
        assert(unchanged.agent == 123 && unchanged.app == 456);
    }
    ArgPolicySelection selection;
    assert(arg_policy_from_weights((ArgWeights){100, 400}, &selection) == ARG_OK);
    assert(selection.mode == ARG_POLICY_TO_APP && !selection.agent_percent);
    assert(arg_policy_from_weights((ArgWeights){250, 250}, &selection) == ARG_OK);
    assert(selection.mode == ARG_POLICY_CUSTOM && selection.agent_percent == 50);
    assert(arg_policy_from_weights((ArgWeights){UINT64_MAX, 1}, &selection) ==
           ARG_INVALID);
    assert(selection.mode == ARG_POLICY_CUSTOM && selection.agent_percent == 50);
    assert(arg_policy_from_weights((ArgWeights){326, 174}, &selection) == ARG_INVALID);
}

static void test_policy_log(void)
{
    ArgPolicyResult result = { .desired = {325, 175},
        .verification = ARG_POLICY_PENDING,
        .agent = { .applied = 999, .read_error = {
            .result = ARG_CGROUP_MISSING, .system_errno = ENOENT,
            .message = "cpu.weight missing" } },
        .app = { .known = true, .applied = 100, .update_requested = true,
            .rollback_requested = true, .rollback_error = {
                .result = ARG_CGROUP_DENIED, .system_errno = EACCES,
                .message = "rollback denied" } } };
    ArgActivityLog *log = arg_log_create();
    assert(log && arg_resource_log_result(&result, log) == ARG_OK);
    assert(arg_log_count(log) == 3);
    ArgLogEntry entry;
    assert(arg_log_read(log, 0, &entry) == ARG_OK);
    assert(entry.level == ARG_LOG_WARNING && strstr(entry.message, "Pending") &&
           strstr(entry.message, "desired=325/175"));
    assert(arg_log_read(log, 1, &entry) == ARG_OK);
    assert(strstr(entry.message, "arg-agent.slice applied=Unknown") &&
           strstr(entry.message, "cpu.weight missing") && !strstr(entry.message, "999"));
    assert(arg_log_read(log, 2, &entry) == ARG_OK);
    assert(strstr(entry.message, "arg-app.slice applied=100") &&
           strstr(entry.message, "rollback_verified=0") &&
           strstr(entry.message, "rollback denied"));
    result.verification = ARG_POLICY_APPLIED;
    assert(arg_resource_log_result(&result, log) == ARG_OK);
    assert(arg_log_read(log, 3, &entry) == ARG_OK && entry.level == ARG_LOG_INFO);
    assert(arg_resource_log_result(NULL, log) == ARG_INVALID);
    arg_log_destroy(log);
}

#ifndef ARG_POLICY_INTEGRATION
static void test_save_failure(ArgStateIo *io, const char *home);
#endif

static void test_storage(void)
{
    char root[] = "/tmp/arg-policy-test.XXXXXX";
    assert(mkdtemp(root));
    assert(setenv("HOME", root, 1) == 0);
    assert(setenv("XDG_STATE_HOME", "", 1) == 0);
    assert(setenv("XDG_DATA_HOME", "", 1) == 0);
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    ArgPolicySelection selection = {ARG_POLICY_CUSTOM, 65};
    assert(arg_policy_load(io, &selection) == ARG_OK);
    assert(selection.mode == ARG_POLICY_BALANCED && !selection.agent_percent);
    for (unsigned percent = 1; percent <= 99; ++percent) {
        ArgPolicySelection saved = {ARG_POLICY_CUSTOM, percent};
        assert(arg_policy_save(io, saved) == ARG_OK);
        assert(arg_policy_load(io, &selection) == ARG_OK);
        assert(selection.mode == saved.mode && selection.agent_percent == percent);
    }
    /* Explicit Custom 20/80 and 80/20 retain mode despite preset-equal weights. */
    for (int mode = ARG_POLICY_BALANCED; mode < ARG_POLICY_CUSTOM; ++mode) {
        assert(arg_policy_save(io, (ArgPolicySelection){(ArgPolicyMode)mode, 0}) ==
               ARG_OK);
        assert(arg_policy_load(io, &selection) == ARG_OK);
        assert(selection.mode == (ArgPolicyMode)mode && !selection.agent_percent);
    }
    assert(arg_policy_save(io, (ArgPolicySelection){ARG_POLICY_CUSTOM, 65}) == ARG_OK);
    assert(arg_policy_save(io, (ArgPolicySelection){ARG_POLICY_CUSTOM, 100}) ==
           ARG_INVALID);
    assert(arg_policy_load(io, &selection) == ARG_OK);
    assert(selection.mode == ARG_POLICY_CUSTOM && selection.agent_percent == 65);
    arg_state_io_close(io);
    assert(arg_state_io_open(&io) == ARG_OK);
    assert(arg_policy_load(io, &selection) == ARG_OK);
    assert(selection.mode == ARG_POLICY_CUSTOM && selection.agent_percent == 65);

    const char *corrupt[] = {
        "", "ARG_POLICY_V2 balanced\n", "ARG_POLICY_V1 custom -1\n",
        "ARG_POLICY_V1 custom 0\n", "ARG_POLICY_V1 custom 100\n",
        "ARG_POLICY_V1 custom 01\n", "ARG_POLICY_V1 custom 99999999999999999999\n",
        "ARG_POLICY_V1 custom 65", "ARG_POLICY_V1 balanced\nextra\n"
    };
    for (size_t i = 0; i < sizeof corrupt / sizeof corrupt[0]; ++i) {
        assert(arg_state_write(io, ARG_STATE_ROOT, policy_file,
                               corrupt[i], strlen(corrupt[i])) == ARG_OK);
        assert(arg_policy_load(io, &selection) == ARG_FAILED);
        assert(selection.mode == ARG_POLICY_CUSTOM && selection.agent_percent == 65);
    }
    char binary[] = "ARG_POLICY_V1 balanced\n\0hidden";
    assert(arg_state_write(io, ARG_STATE_ROOT, policy_file, binary, sizeof binary) ==
           ARG_OK);
    assert(arg_policy_load(io, &selection) == ARG_FAILED);
    char oversized[128];
    memset(oversized, 'x', sizeof oversized);
    assert(arg_state_write(io, ARG_STATE_ROOT, policy_file, oversized,
                           sizeof oversized) == ARG_OK);
    assert(arg_policy_load(io, &selection) == ARG_FAILED);
#ifndef ARG_POLICY_INTEGRATION
    test_save_failure(io, root);
#endif
    arg_state_io_close(io);

    char file[512];
    snprintf(file, sizeof file, "%s/.local/state/arg/%s", root, policy_file);
    assert(unlink(file) == 0);
    const char *directories[] = {
        "/.local/state/arg/instances", "/.local/state/arg", "/.local/state",
        "/.local/share/arg/apps", "/.local/share/arg", "/.local/share", "/.local"
    };
    for (size_t i = 0; i < sizeof directories / sizeof directories[0]; ++i) {
        snprintf(file, sizeof file, "%s%s", root, directories[i]);
        assert(rmdir(file) == 0);
    }
    assert(rmdir(root) == 0);
}


#ifndef ARG_POLICY_INTEGRATION
static unsigned app_cleanup_calls;
static unsigned app_cleanup_failures;
static bool fail_unsent_record;

static int fixture_recovery_unlink(int directory, const char *name, int flags)
{
    if (strcmp(name, records[1]) == 0) {
        ++app_cleanup_calls;
        if (app_cleanup_failures) {
            --app_cleanup_failures;
            errno = EIO;
            return -1;
        }
    }
    return unlinkat(directory, name, flags);
}

static ArgResult fixture_recovery_write(int directory, const char *name,
                                        const void *data, size_t size)
{
    const WeightRecord *record = data;
    if (fail_unsent_record && size == sizeof *record && strcmp(name, records[1]) == 0 &&
        record->magic == WEIGHT_RECORD_UNSENT_MAGIC) {
        errno = EIO;
        return ARG_FAILED;
    }
    return arg_state_write_at(directory, name, data, size);
}

int arg_state_runtime_open(void)
{
    return fcntl(recovery_fixture, F_DUPFD_CLOEXEC, 0);
}

bool arg_cgroup_slice_start_pending(const ArgCgroupManager *manager)
{
    (void)manager;
    return false;
}

struct ArgCgroupManager { int unused; };

static struct {
    uint64_t weights[3];
    ArgCgroupResult errors[3];
    bool exists[3];
    unsigned generation[3];
    bool deny_app;
    bool deny_rollback;
    bool missing_stays;
    bool timeout_applied;
    bool recreate_app;
    bool remove_during_rollback;
    bool recreate_during_rollback;
    bool defer_update;
    bool defer_rollback;
    bool prewrite_retry;
    bool replace_during_repair;
    bool defer_parent;
    unsigned rollback_case; /* mutate between the two final observations */
    unsigned rollback_observations;
    bool rollback_started;
    bool remove_agent_during_repair;
    bool die_during_write;
    unsigned starts[3];
    unsigned writes[3];
    unsigned requests;
} fake;

static int fake_index(const char *name)
{
    if (strcmp(name, "arg.slice") == 0 || strcmp(name, "/arg.slice") == 0) return 0;
    if (strcmp(name, "arg-agent.slice") == 0 || strcmp(name, "/agent") == 0) return 1;
    return 2;
}

ArgCgroupResult arg_cgroup_observe(ArgCgroupManager *manager, const char *name,
                                  ArgCgroupUnit *unit, ArgCgroupError *error)
{
    (void)manager;
    int i = fake_index(name);
    if (i == 1 && fake.rollback_started &&
        ++fake.rollback_observations == 3) {
        if (fake.rollback_case == 1) fake.weights[1] = 100;
        if (fake.rollback_case == 2) fake.weights[1] = 225;
        if (fake.rollback_case == 3) ++fake.generation[1];
    }
    if (!fake.exists[i]) return failure(error, ARG_CGROUP_MISSING, ENOENT, "Unit missing");
    *unit = (ArgCgroupUnit){ .owned = true, .device = 1, .inode = i + 1 };
    strcpy(unit->name, name);
    strcpy(unit->control_group, i == 0 ? "/arg.slice" : i == 1 ? "/agent" : "/app");
    unit->invocation_id[0] = (unsigned char)fake.generation[i];
    return failure(error, ARG_CGROUP_OK, 0, "Observed");
}

ArgCgroupResult arg_cgroup_read_weight(int root, const char *path, uint64_t *out)
{
    (void)root;
    int i = fake_index(path);
    errno = fake.errors[i] == ARG_CGROUP_MISSING ? ENOENT :
            fake.errors[i] == ARG_CGROUP_DENIED ? EACCES : 0;
    if (fake.errors[i] != ARG_CGROUP_OK) return fake.errors[i];
    *out = fake.weights[i];
    return ARG_CGROUP_OK;
}

ArgCgroupResult arg_cgroup_set_weight_tracked(ArgCgroupManager *manager,
                                     const ArgCgroupUnit *unit,
                                     uint64_t weight, bool *may_have_sent,
                                     ArgCgroupError *error)
{
    (void)manager;
    int i = fake_index(unit->name);
    *may_have_sent = false;
    if (fake.prewrite_retry)
        return failure(error, ARG_CGROUP_RETRY, ETIMEDOUT, "GetUnit timed out before write");
    *may_have_sent = true;
    if (fake.die_during_write)
        _exit(77);
    ++fake.writes[i];
    ++fake.requests;
    if (unit->invocation_id[0] != fake.generation[i]) {
        *may_have_sent = false;
        return failure(error, ARG_CGROUP_NOT_OWNED, ESTALE, "Recreated");
    }
    if ((i == 2 && fake.deny_app) || (weight == 100 && fake.deny_rollback)) {
        *may_have_sent = false;
        return failure(error, ARG_CGROUP_DENIED, EACCES, "Denied");
    }
    if (i == 1 && weight == 100 && fake.rollback_case) {
        fake.rollback_started = true;
        fake.weights[1] = fake.rollback_case == 1 ? 325 : 100;
        return failure(error, ARG_CGROUP_RETRY, ETIMEDOUT, "Delayed rollback");
    }
    if (i == 1 && ((weight == 325 && fake.defer_update) ||
                   (weight == 100 && fake.defer_rollback)))
        return failure(error, ARG_CGROUP_RETRY, ETIMEDOUT, "Delayed request");
    if (i == 0 && fake.defer_parent)
        return failure(error, ARG_CGROUP_RETRY, ETIMEDOUT, "Delayed parent request");
    if (i == 2 && fake.replace_during_repair) {
        ++fake.generation[1];
        fake.errors[1] = ARG_CGROUP_OK;
        fake.weights[1] = 325;
    }
    if (i == 2 && fake.remove_agent_during_repair) {
        fake.exists[1] = false;
        fake.errors[1] = ARG_CGROUP_OK;
    }
    if (i == 1 && weight == 100) {
        if (fake.remove_during_rollback) fake.exists[2] = false;
        if (fake.recreate_during_rollback) ++fake.generation[2];
    }
    if (i == 2 && fake.recreate_app) {
        ++fake.generation[i];
        return failure(error, ARG_CGROUP_RETRY, ESTALE, "Recreated");
    }
    if (!fake.missing_stays) fake.errors[i] = ARG_CGROUP_OK;
    fake.weights[i] = weight;
    return fake.timeout_applied ? failure(error, ARG_CGROUP_RETRY, ETIMEDOUT, "Timed out") :
                                 failure(error, ARG_CGROUP_OK, 0, "Accepted");
}

ArgCgroupResult arg_cgroup_ensure_slices(ArgCgroupManager *manager, uint64_t parent,
                                        ArgWeights weights, ArgCgroupError *error)
{
    (void)manager;
    uint64_t wanted[] = {parent, weights.agent, weights.app};
    for (int i = 0; i < 3; ++i) {
        if (!fake.exists[i]) {
            ++fake.starts[i];
            fake.exists[i] = true;
            ++fake.generation[i];
            fake.weights[i] = wanted[i];
        }
        if (fake.errors[i] != ARG_CGROUP_OK)
            return failure(error, fake.errors[i],
                           fake.errors[i] == ARG_CGROUP_MISSING ? ENOENT : EACCES,
                           "Preparation failed");
    }
    return failure(error, ARG_CGROUP_OK, 0, "Prepared");
}

static void reset_fake(ArgResourceController *controller)
{
    memset(&fake, 0, sizeof fake);
    controller->recovery = recovery_fixture;
    for (size_t i = 0; i < sizeof records / sizeof *records; ++i)
        assert(unlinkat(recovery_fixture, records[i], 0) == 0 || errno == ENOENT);
    for (int i = 0; i < 3; ++i) {
        fake.exists[i] = true;
        fake.generation[i] = 1;
        fake.weights[i] = 100;
    }
    controller->pending_update = false;
    memset(controller->unsettled, 0, sizeof controller->unsettled);
    controller->result.desired = (ArgWeights){ 325, 175 };
}

static void test_save_failure(ArgStateIo *io, const char *home)
{
    ArgResourceController controller = { .state = io, .root = -1 };
    reset_fake(&controller);
    controller.result.desired_selection = (ArgPolicySelection){ARG_POLICY_BALANCED, 0};
    controller.result.desired = (ArgWeights){100, 100};
    char directory[512];
    snprintf(directory, sizeof directory, "%s/.local/state/arg", home);
    assert(chmod(directory, 0500) == 0);
    assert(arg_resource_apply(&controller, (ArgPolicySelection){ARG_POLICY_TO_APP, 0}) ==
           ARG_FAILED);
    assert(fake.requests == 0 && fake.weights[1] == 100 && fake.weights[2] == 100);
    assert(controller.result.desired_selection.mode == ARG_POLICY_BALANCED &&
           controller.result.desired.app == 100);
    assert(chmod(directory, 0700) == 0);
}

static void test_review_boundaries(unsigned which)
{
    ArgResourceController controller = { .root = -1 };
    reset_fake(&controller);
    if (which <= 3) {
        fake.deny_app = true;
        fake.rollback_case = which;
        ArgResult result = arg_resource_prepare(&controller);
        const ArgPolicySliceResult *agent = &controller.result.agent;
        assert(fake.rollback_observations >= 3);
        assert(agent->rollback_requested);
        assert(agent->rollback_verified == (agent->known && agent->applied == 100));
        if (which == 1) {
            assert(agent->known && agent->applied == 100 && agent->rollback_verified);
            assert(result == ARG_FAILED && !controller.unsettled[0].active);
        } else if (which == 2) {
            assert(agent->known && agent->applied == 225 && !agent->rollback_verified);
            assert(result == ARG_BUSY && controller.unsettled[0].active);
        } else {
            assert(!agent->known && agent->read_error.system_errno == ESTALE);
            assert(!agent->rollback_verified && result == ARG_BUSY);
            assert(controller.unsettled[0].active);
        }
    } else {
        fake.errors[1] = fake.errors[2] = ARG_CGROUP_MISSING;
        fake.defer_update = true;
        fake.remove_agent_during_repair = true;
        assert(arg_resource_prepare(&controller) == ARG_BUSY);
        assert(controller.unsettled[0].active && fake.writes[1] == 1);
        assert(fake.writes[2] == 1 && fake.weights[2] == 175);
        assert(fake.starts[1] == 0 && !fake.exists[1]);
        assert(arg_resource_prepare(&controller) == ARG_BUSY);
        assert(fake.starts[1] == 0 && fake.writes[1] == 1);
        assert(arg_resource_apply(&controller,
               (ArgPolicySelection){ARG_POLICY_TO_APP, 0}) == ARG_BUSY);
        reset_fake(&controller);
        fake.exists[1] = false;
        assert(arg_resource_prepare(&controller) == ARG_OK && fake.starts[1] == 1);
    }
    printf("review boundary %u passed\n", which);
}

static void test_rejected_write_cleanup(void)
{
    ArgStateIo state = {.roots[ARG_STATE_ROOT] = recovery_fixture};
    ArgCgroupManager manager = {0};
    ArgResourceController seed = {0};
    reset_fake(&seed);
    ArgResourceController *controller;
    assert(arg_resource_create(&manager, &state, &controller) == ARG_OK);
    fake.deny_app = true;
    app_cleanup_calls = 0;
    app_cleanup_failures = 1;
    ArgResult status = arg_resource_apply(controller, (ArgPolicySelection){ARG_POLICY_TO_APP, 0});
    assert(fake.requests == 1 && fake.weights[2] == 100);
    if (status != ARG_FAILED)
        fprintf(stderr, "Denied App weight: result=%d cleanup attempts=%u weight=%" PRIu64 "\n",
                status, app_cleanup_calls, fake.weights[2]);
    assert(status == ARG_FAILED && app_cleanup_calls == 2);
    ArgPolicyResult observed;
    assert(arg_resource_get(controller, &observed) == ARG_OK &&
           observed.verification == ARG_POLICY_MISMATCH && !observed.mutation_pending);
    assert(arg_resource_apply(controller, (ArgPolicySelection){ARG_POLICY_TO_AGENT, 0}) == ARG_OK);
    assert(fake.weights[1] == 400 && fake.weights[2] == 100);
    arg_resource_destroy(controller);
    assert(unlinkat(recovery_fixture, "policy-v1.conf", 0) == 0);
    puts("Denied App write cleanup recovered without observing its target");
}

static void test_rejected_cleanup_restart(void)
{
    const ArgPolicySelection app = {ARG_POLICY_TO_APP, 0};
    const ArgPolicySelection agent = {ARG_POLICY_TO_AGENT, 0};
    ArgStateIo first = {.roots[ARG_STATE_ROOT] = recovery_fixture};
    assert(mkdirat(recovery_fixture, "cleanup-xdg", 0700) == 0);
    int directory = openat(recovery_fixture, "cleanup-xdg", O_RDONLY | O_DIRECTORY);
    assert(directory >= 0);
    ArgStateIo second = {.roots[ARG_STATE_ROOT] = directory};
    ArgCgroupManager manager = {0};
    ArgResourceController seed = {0};
    ArgResourceController *controller;
    ArgPolicyResult observed;

    for (unsigned persist_fails = 0; persist_fails < 2; ++persist_fails) {
        reset_fake(&seed);
        fake.deny_app = true;
        fail_unsent_record = persist_fails;
        app_cleanup_failures = UINT_MAX;
        assert(arg_resource_create(&manager, &first, &controller) == ARG_OK);
        assert(arg_resource_apply(controller, app) == ARG_BUSY);
        assert(arg_resource_apply(controller, agent) == ARG_BUSY);
        assert(arg_resource_prepare(controller) == ARG_BUSY);
        assert(arg_resource_get(controller, &observed) == ARG_OK &&
               !observed.mutation_pending && observed.verification == ARG_POLICY_PENDING &&
               observed.preparation_error.system_errno == EIO &&
               strstr(observed.preparation_error.message, "confirmed unsent"));
        assert(fake.requests == 1 && fake.weights[2] == 100);
        arg_resource_destroy(controller);

        app_cleanup_failures = 0;
        fail_unsent_record = false;
        unsigned attempts = app_cleanup_calls;
        assert(arg_resource_create(&manager, &second, &controller) == ARG_OK);
        assert(arg_resource_apply(controller, agent) == ARG_BUSY);
        if (persist_fails) {
            /* The surviving v1 record cannot prove the rejection. */
            assert(arg_resource_prepare(controller) == ARG_BUSY);
            assert(arg_resource_get(controller, &observed) == ARG_OK &&
                   observed.mutation_pending);
            assert(fake.requests == 1 && app_cleanup_calls == attempts);
        } else {
            assert(arg_resource_prepare(controller) == ARG_OK);
            assert(fake.requests == 1 && app_cleanup_calls == attempts + 1);
            assert(arg_resource_apply(controller, agent) == ARG_OK);
            assert(fake.weights[1] == 400 && fake.weights[2] == 100);
            assert(unlinkat(directory, "policy-v1.conf", 0) == 0);
        }
        arg_resource_destroy(controller);
    }
    assert(unlinkat(recovery_fixture, records[1], 0) == 0);
    assert(unlinkat(recovery_fixture, "policy-v1.conf", 0) == 0);
    close(directory);
    assert(unlinkat(recovery_fixture, "cleanup-xdg", AT_REMOVEDIR) == 0);
    puts("Confirmed unsent recovery survives restart; failed marker replacement preserves v1 protection");
}

static void test_recovery(void)
{
    const ArgPolicySelection custom = {ARG_POLICY_CUSTOM, 65};
    const ArgPolicySelection competing = {ARG_POLICY_TO_AGENT, 0};
    assert(mkdirat(recovery_fixture, "xdg-a", 0700) == 0);
    assert(mkdirat(recovery_fixture, "xdg-b", 0700) == 0);
    ArgStateIo first = {.roots[ARG_STATE_ROOT] =
        openat(recovery_fixture, "xdg-a", O_RDONLY | O_DIRECTORY)};
    ArgStateIo second = {.roots[ARG_STATE_ROOT] =
        openat(recovery_fixture, "xdg-b", O_RDONLY | O_DIRECTORY)};
    assert(first.roots[0] >= 0 && second.roots[0] >= 0);
    ArgCgroupManager manager = {0};
    ArgResourceController seed = {0};
    ArgResourceController *controller;
    ArgPolicyResult observed;

    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        reset_fake(&seed);
        assert(arg_policy_save(&first, custom) == ARG_OK);
        assert(arg_resource_create(&manager, &first, &controller) == ARG_OK);
        fake.defer_update = scenario == 0;
        fake.defer_rollback = fake.deny_app = scenario == 1;
        fake.defer_parent = scenario == 2;
        if (fake.defer_parent)
            fake.errors[0] = ARG_CGROUP_MISSING;
        assert(arg_resource_prepare(controller) == ARG_BUSY);
        assert(arg_resource_get(controller, &observed) == ARG_OK && observed.mutation_pending);
        arg_resource_destroy(controller);

        unsigned writes = fake.requests;
        unsigned index = scenario == 2 ? 0 : 1;
        uint64_t target = scenario == 0 ? 325 : 100;
        assert(arg_resource_create(&manager, scenario == 0 ? &second : &first,
                                   &controller) == ARG_OK);
        assert(arg_resource_apply(controller, competing) == ARG_BUSY);
        assert(arg_resource_prepare(controller) == ARG_BUSY && fake.requests == writes);
        fake.errors[index] = ARG_CGROUP_OK;
        fake.weights[index] = target;
        ++fake.generation[index];
        assert(arg_resource_prepare(controller) == ARG_BUSY && fake.requests == writes);
        --fake.generation[index];
        fake.defer_update = fake.defer_rollback = fake.deny_app = fake.defer_parent = false;
        assert(arg_resource_prepare(controller) == ARG_OK);
        assert(arg_resource_get(controller, &observed) == ARG_OK && !observed.mutation_pending);
        if (scenario != 0)
            assert(observed.desired_selection.mode == ARG_POLICY_CUSTOM &&
                   observed.desired_selection.agent_percent == 65);
        assert(arg_resource_apply(controller, competing) == ARG_OK);
        arg_resource_destroy(controller);
    }

    reset_fake(&seed);
    assert(arg_resource_create(&manager, &first, &controller) == ARG_OK);
    assert(mkdirat(recovery_fixture, records[0], 0700) == 0);
    assert(arg_resource_apply(controller, custom) == ARG_FAILED && fake.requests == 0);
    assert(unlinkat(recovery_fixture, records[0], AT_REMOVEDIR) == 0);
    arg_resource_destroy(controller);

    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(arg_resource_create(&manager, &first, &controller) == ARG_OK);
        fake.die_during_write = true;
        arg_resource_apply(controller, custom);
        _exit(78);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 77);
    assert(arg_resource_create(&manager, &second, &controller) == ARG_OK);
    assert(arg_resource_prepare(controller) == ARG_BUSY && fake.requests == 0);
    assert(arg_resource_apply(controller, competing) == ARG_BUSY);
    arg_resource_destroy(controller);
    assert(arg_state_write_at(recovery_fixture, records[0], "bad", 3) == ARG_OK);
    assert(arg_resource_create(&manager, &second, &controller) == ARG_FAILED);
    assert(fake.requests == 0);
    assert(unlinkat(recovery_fixture, records[0], 0) == 0);
    assert(unlinkat(first.roots[0], "policy-v1.conf", 0) == 0);
    assert(unlinkat(second.roots[0], "policy-v1.conf", 0) == 0);
    close(first.roots[0]);
    close(second.roots[0]);
    assert(unlinkat(recovery_fixture, "xdg-a", AT_REMOVEDIR) == 0);
    assert(unlinkat(recovery_fixture, "xdg-b", AT_REMOVEDIR) == 0);
    puts("CPUWeight restart recovery, pre-send record, and corrupt record tests passed");
}

static void test_resource(void)
{
    char directory[] = "/tmp/arg-policy-resource.XXXXXX";
    assert(mkdtemp(directory));
    int root_fd = open(directory, O_RDONLY | O_DIRECTORY);
    assert(root_fd >= 0 && mkdirat(root_fd, "arg.slice", 0700) == 0);
    int parent = openat(root_fd, "arg.slice", O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    int fd = openat(parent, "cgroup.controllers", O_WRONLY | O_CREAT, 0600);
    assert(fd >= 0 && write(fd, "cpu memory\n", 11) == 11);
    close(fd);
    ArgResourceController controller = { .root = root_fd };
    reset_fake(&controller);
    assert(arg_resource_prepare(&controller) == ARG_OK);
    assert(controller.result.verification == ARG_POLICY_APPLIED);
    assert(controller.result.agent.applied == 325 && controller.result.app.applied == 175);
    assert(fake.requests == 2);
    assert(arg_resource_prepare(&controller) == ARG_OK && fake.requests == 2);

    reset_fake(&controller);
    fake.deny_app = true;
    assert(arg_resource_prepare(&controller) == ARG_FAILED);
    assert(controller.result.agent.rollback_verified && fake.weights[1] == 100);
    assert(controller.result.app.update_error.result == ARG_CGROUP_DENIED);
    assert(controller.result.desired.agent == 325);

    reset_fake(&controller);
    fake.deny_app = fake.deny_rollback = true;
    assert(arg_resource_prepare(&controller) == ARG_FAILED);
    assert(!controller.result.agent.rollback_verified && fake.weights[1] == 325);
    assert(controller.result.agent.rollback_error.result == ARG_CGROUP_DENIED);

    reset_fake(&controller);
    fake.errors[1] = ARG_CGROUP_MISSING;
    assert(arg_resource_prepare(&controller) == ARG_OK);
    assert(fake.weights[1] == 325);

    reset_fake(&controller);
    fake.errors[1] = ARG_CGROUP_MISSING;
    fake.missing_stays = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(!controller.result.agent.known && controller.result.cpu_available_known &&
           controller.result.cpu_available);

    reset_fake(&controller);
    fake.errors[1] = ARG_CGROUP_DENIED;
    assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.requests == 0);
    assert(controller.result.agent.read_error.result == ARG_CGROUP_DENIED);
    reset_fake(&controller);
    fake.errors[1] = ARG_CGROUP_BAD_DATA;
    assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.requests == 0);

    reset_fake(&controller);
    fake.exists[1] = fake.exists[2] = false;
    assert(arg_resource_prepare(&controller) == ARG_OK && fake.requests == 0);
    assert(fake.weights[1] == 325 && fake.weights[2] == 175);

    reset_fake(&controller);
    fake.timeout_applied = true;
    assert(arg_resource_prepare(&controller) == ARG_OK);
    assert(controller.result.agent.update_error.result == ARG_CGROUP_RETRY);

    reset_fake(&controller);
    fake.errors[1] = ARG_CGROUP_MISSING;
    fake.missing_stays = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(arg_resource_apply(&controller, (ArgPolicySelection){ARG_POLICY_TO_APP, 0}) ==
           ARG_BUSY);
    fake.missing_stays = false;
    fake.errors[1] = ARG_CGROUP_OK;
    assert(arg_resource_prepare(&controller) == ARG_OK);

    reset_fake(&controller);
    fake.recreate_app = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(controller.result.app.read_error.system_errno == ESTALE);
    assert(controller.result.agent.rollback_verified);

    reset_fake(&controller);
    fake.errors[1] = ARG_CGROUP_MISSING;
    fake.deny_app = true;
    assert(arg_resource_prepare(&controller) == ARG_FAILED);
    assert(controller.result.verification == ARG_POLICY_MISMATCH);
    assert(controller.result.agent.known && controller.result.agent.applied == 325);
    assert(!controller.result.agent.previous_known &&
           controller.result.agent.rollback_unavailable &&
           !controller.result.agent.rollback_requested);
    assert(controller.result.app.previous_known && controller.result.app.previous == 100);
    ArgActivityLog *log = arg_log_create();
    assert(log && arg_resource_log_result(&controller.result, log) == ARG_OK);
    ArgLogEntry entry;
    assert(arg_log_read(log, 2, &entry) == ARG_OK &&
           strstr(entry.message, "previous cpu.weight unknown"));
    arg_log_destroy(log);

    for (int recreated = 0; recreated < 2; ++recreated) {
        reset_fake(&controller);
        fake.deny_app = true;
        fake.remove_during_rollback = !recreated;
        fake.recreate_during_rollback = recreated;
        assert(arg_resource_prepare(&controller) == ARG_BUSY);
        assert(controller.result.verification == ARG_POLICY_PENDING);
        assert(!controller.result.app.known && controller.result.agent.rollback_verified);
        assert(controller.result.app.read_error.result ==
               (recreated ? ARG_CGROUP_RETRY : ARG_CGROUP_MISSING));
    }

    reset_fake(&controller);
    fake.defer_update = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(!controller.result.agent.rollback_requested);
    assert(controller.result.app.rollback_verified && fake.weights[2] == 100);
    unsigned requests = fake.requests;
    assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.requests == requests);
    assert(arg_resource_apply(&controller, (ArgPolicySelection){ARG_POLICY_TO_APP, 0}) == ARG_BUSY);
    fake.weights[1] = 325; /* Deliver the timed-out request after compensation. */
    fake.defer_update = false;
    assert(arg_resource_prepare(&controller) == ARG_OK);

    reset_fake(&controller);
    fake.defer_rollback = fake.deny_app = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(controller.result.agent.rollback_requested &&
           !controller.result.agent.rollback_verified);
    requests = fake.requests;
    assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.requests == requests);
    fake.weights[1] = 100; /* Delayed rollback must settle before reapplication. */
    fake.defer_rollback = fake.deny_app = false;
    assert(arg_resource_prepare(&controller) == ARG_OK);

    reset_fake(&controller);
    fake.prewrite_retry = true;
    assert(arg_resource_prepare(&controller) == ARG_FAILED);
    assert(fake.requests == 0 && !controller.unsettled[0].active &&
           !controller.unsettled[1].active);
    fake.prewrite_retry = false;
    assert(arg_resource_prepare(&controller) == ARG_OK && fake.requests == 2);

    reset_fake(&controller);
    fake.errors[1] = fake.errors[2] = ARG_CGROUP_MISSING;
    fake.defer_update = true;
    fake.replace_during_repair = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(controller.unsettled[0].active && !controller.result.agent.known);
    assert(controller.result.verification == ARG_POLICY_PENDING);
    assert(arg_resource_apply(&controller, (ArgPolicySelection){ARG_POLICY_TO_APP, 0}) ==
           ARG_BUSY);
    assert(fake.writes[1] == 1);
    assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.writes[1] == 1);

    reset_fake(&controller);
    fake.errors[1] = fake.errors[2] = ARG_CGROUP_MISSING;
    fake.defer_update = true;
    assert(arg_resource_prepare(&controller) == ARG_BUSY);
    assert(fake.writes[1] == 1 && fake.writes[2] == 1);
    assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.writes[1] == 1);
    fake.errors[1] = ARG_CGROUP_OK;
    fake.weights[1] = 325;
    assert(arg_resource_prepare(&controller) == ARG_OK && fake.writes[1] == 1);

    for (int app_missing = 0; app_missing < 2; ++app_missing) {
        reset_fake(&controller);
        fake.errors[0] = ARG_CGROUP_MISSING;
        if (app_missing) fake.errors[2] = ARG_CGROUP_MISSING;
        fake.defer_parent = true;
        assert(arg_resource_prepare(&controller) == ARG_BUSY);
        assert(controller.unsettled[2].active && fake.writes[0] == 1);
        assert(arg_resource_prepare(&controller) == ARG_BUSY && fake.writes[0] == 1);
        fake.errors[0] = ARG_CGROUP_OK;
        fake.weights[0] = 100;
        assert(arg_resource_prepare(&controller) == ARG_OK && fake.writes[0] == 1);
    }

    assert(unlinkat(parent, "cgroup.controllers", 0) == 0);
    close(parent);
    assert(unlinkat(root_fd, "arg.slice", AT_REMOVEDIR) == 0);
    close(root_fd);
    assert(rmdir(directory) == 0);
    puts("resource apply/rollback/recreation/ENOENT tests passed");
}
#else
#include "../src/cgroup_manager.c"
static void test_resource(void);
#endif

int main(void)
{
#ifndef ARG_POLICY_INTEGRATION
    char recovery_path[] = "/tmp/arg-policy-recovery.XXXXXX";
    assert(mkdtemp(recovery_path));
    recovery_fixture = open(recovery_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(recovery_fixture >= 0);
    const char *selected = getenv("ARG_POLICY_REVIEW_CASE");
    if (selected) {
        unsigned which = (unsigned)strtoul(selected, NULL, 10);
        assert(which >= 1 && which <= 6);
        if (which == 6)
            test_rejected_cleanup_restart();
        else if (which == 5)
            test_rejected_write_cleanup();
        else
            test_review_boundaries(which);
    } else {
        for (unsigned which = 1; which <= 4; ++which) test_review_boundaries(which);
    }
    if (!selected) {
#endif
    test_resource();
    test_conversion();
    test_policy_log();
    test_storage();
#ifndef ARG_POLICY_INTEGRATION
    }
    if (!selected) {
        test_recovery();
        test_rejected_write_cleanup();
        test_rejected_cleanup_restart();
    }
    for (size_t i = 0; i < sizeof records / sizeof *records; ++i)
        assert(unlinkat(recovery_fixture, records[i], 0) == 0 || errno == ENOENT);
    close(recovery_fixture);
    assert(rmdir(recovery_path) == 0);
#endif
    puts("policy conversion and persistent selection tests passed");
}

#ifdef ARG_POLICY_INTEGRATION
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

static void pause_kernel(void)
{
    struct timespec delay = { .tv_nsec = 50000000 };
    while (nanosleep(&delay, &delay) < 0) assert(errno == EINTR);
}

static void test_resource(void)
{
    char home[] = "/tmp/arg-policy-live.XXXXXX";
    assert(mkdtemp(home));
    assert(setenv("HOME", home, 1) == 0);
    assert(setenv("XDG_STATE_HOME", "", 1) == 0);
    assert(setenv("XDG_DATA_HOME", "", 1) == 0);
    ArgStateIo *io;
    assert(arg_state_io_open(&io) == ARG_OK);
    int lock;
    assert(arg_state_lock(io, &lock) == ARG_OK);
    ArgCgroupManager *manager;
    ArgCgroupError error;
    ArgCgroupResult connected = arg_cgroup_open("issue14-verification", &manager, &error);
    if (connected != ARG_CGROUP_OK) fprintf(stderr, "connect: %s\n", error.message);
    assert(connected == ARG_CGROUP_OK);
    ArgResourceController *controller;
    assert(arg_resource_create(manager, io, &controller) == ARG_OK);
    ArgResult result = ARG_BUSY;
    for (int i = 0; i < 100 && result == ARG_BUSY; ++i) {
        result = arg_resource_prepare(controller);
        if (result == ARG_BUSY) pause_kernel();
    }
    if (result != ARG_OK) fprintf(stderr, "prepare: %s\n",
                                controller->result.preparation_error.message);
    assert(result == ARG_OK);
    assert(controller->result.agent.applied == 100 &&
           controller->result.app.applied == 100);
    puts("live empty slices initialized and verified at 100/100");
    char scope_name[128], description[256], property[300];
    snprintf(scope_name, sizeof scope_name, "arg-policy-%ld.scope", (long)getpid());
    assert(arg_cgroup_description(manager, scope_name, description, sizeof description) ==
           ARG_CGROUP_OK);
    snprintf(property, sizeof property, "Description=%s", description);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(lock);
        execlp("systemd-run", "systemd-run", "--user", "--scope", "--slice=arg-app.slice",
               "--unit", scope_name, "--property", property, "--property=CPUWeight=100",
               "/usr/bin/sleep", "300", (char *)NULL);
        _exit(127);
    }
    ArgCgroupUnit scope;
    ArgCgroupSample sample = {0};
    for (int i = 0; i < 100; ++i) {
        if (arg_cgroup_observe(manager, scope_name, &scope, &error) == ARG_CGROUP_OK &&
            scope.owned && arg_cgroup_sample(manager, &scope, &sample, &error) ==
            ARG_CGROUP_OK) {
            if (sample.count && sample.populated) break;
            free(sample.pids);
            sample.pids = NULL;
        }
        pause_kernel();
    }
    assert(sample.count && sample.populated);
    pid_t main_pid = sample.pids[0];
    free(sample.pids);
    assert(arg_resource_apply(controller, (ArgPolicySelection){ARG_POLICY_CUSTOM, 65}) ==
           ARG_OK);
    assert(controller->result.agent.applied == 325 && controller->result.app.applied == 175);
    assert(kill(main_pid, 0) == 0);
    assert(arg_cgroup_sample(manager, &scope, &sample, &error) == ARG_CGROUP_OK);
    bool retained = false;
    for (size_t i = 0; i < sample.count; ++i) retained |= sample.pids[i] == main_pid;
    free(sample.pids);
    assert(retained);
    printf("live desired/kernel=325/175; main PID preserved=%ld\n", (long)main_pid);
    arg_resource_destroy(controller);
    assert(arg_resource_create(manager, io, &controller) == ARG_OK);
    assert(arg_resource_prepare(controller) == ARG_OK);
    assert(controller->result.desired_selection.mode == ARG_POLICY_CUSTOM &&
           controller->result.desired_selection.agent_percent == 65);
    puts("live restart restored Custom 65/35 and verified kernel weights");
    assert(arg_cgroup_stop(manager, &scope, &error) == ARG_CGROUP_OK);
    int status;
    assert(waitpid(child, &status, 0) == child);
    const char *cleanup[] = { "arg-app.slice", "arg-agent.slice", "arg.slice" };
    for (int i = 0; i < 3; ++i) {
        ArgCgroupUnit unit;
        assert(arg_cgroup_observe(manager, cleanup[i], &unit, &error) == ARG_CGROUP_OK);
        ArgCgroupResult stopped = ARG_CGROUP_RETRY;
        for (int attempt = 0; attempt < 100 && stopped == ARG_CGROUP_RETRY; ++attempt) {
            stopped = arg_cgroup_stop(manager, &unit, &error);
            if (stopped == ARG_CGROUP_RETRY) pause_kernel();
        }
        assert(stopped == ARG_CGROUP_OK);
    }
    pause_kernel();
    result = ARG_BUSY;
    for (int i = 0; i < 100 && result == ARG_BUSY; ++i) {
        result = arg_resource_prepare(controller);
        if (result == ARG_BUSY) pause_kernel();
    }
    assert(result == ARG_OK && controller->result.agent.applied == 325 &&
           controller->result.app.applied == 175);
    puts("live empty slice recreation reapplied stored policy");
    /* Disable only this test's owned parent slice controller, while empty.
     * This removes real child cpu.weight files without changing global policy.
     */
    sd_bus_error bus_error = SD_BUS_ERROR_NULL;
    int bus_result = sd_bus_call_method(manager->bus, SYSTEMD_DEST, SYSTEMD_PATH,
        MANAGER_IFACE, "SetUnitProperties", &bus_error, NULL,
        "sba(sv)", "arg.slice", 1, 1, "DisableControllers", "as", 1, "cpu");
    if (bus_result < 0) fprintf(stderr, "disable CPU: %s\n", bus_error.message);
    assert(bus_result >= 0);
    sd_bus_error_free(&bus_error);
    result = arg_resource_prepare(controller);
    assert(result == ARG_BUSY && !controller->result.agent.known &&
           controller->result.agent.read_error.result == ARG_CGROUP_MISSING);
    assert(controller->result.agent.read_error.system_errno == ENOENT);
    puts("live missing cpu.weight: same-file retry remained Pending, Launch blocked");
    assert(sd_bus_call_method(manager->bus, SYSTEMD_DEST, SYSTEMD_PATH,
        MANAGER_IFACE, "SetUnitProperties", &bus_error, NULL,
        "sba(sv)", "arg.slice", 1, 1, "DisableControllers", "as", 0) >= 0);
    sd_bus_error_free(&bus_error);
    result = ARG_BUSY;
    for (int i = 0; i < 100 && result == ARG_BUSY; ++i) {
        result = arg_resource_prepare(controller);
        if (result == ARG_BUSY) pause_kernel();
    }
    assert(result == ARG_OK && controller->result.agent.applied == 325 &&
           controller->result.app.applied == 175);
    puts("live CPU interface recovery verified at stored 325/175");
    for (int i = 0; i < 3; ++i) {
        ArgCgroupUnit unit;
        assert(arg_cgroup_observe(manager, cleanup[i], &unit, &error) == ARG_CGROUP_OK);
        ArgCgroupResult stopped = ARG_CGROUP_RETRY;
        for (int attempt = 0; attempt < 100 && stopped == ARG_CGROUP_RETRY; ++attempt) {
            stopped = arg_cgroup_stop(manager, &unit, &error);
            if (stopped == ARG_CGROUP_RETRY) pause_kernel();
        }
        assert(stopped == ARG_CGROUP_OK);
    }
    arg_resource_destroy(controller);
    arg_cgroup_close(manager);
    arg_state_io_close(io);
    close(lock);
    char name[512];
    snprintf(name, sizeof name, "%s/.local/state/arg/%s", home, policy_file);
    assert(unlink(name) == 0);
    const char *directories[] = { "/.local/state/arg/instances", "/.local/state/arg",
        "/.local/state", "/.local/share/arg/apps", "/.local/share/arg",
        "/.local/share", "/.local" };
    for (size_t i = 0; i < sizeof directories / sizeof directories[0]; ++i) {
        snprintf(name, sizeof name, "%s%s", home, directories[i]);
        assert(rmdir(name) == 0);
    }
    assert(rmdir(home) == 0);
    puts("live policy verification passed and managed resources cleaned");
}
#endif
