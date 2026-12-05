#define _POSIX_C_SOURCE 200809L

#include "resource_controller.h"
#include "cgroup_manager_internal.h"
#include "state_io_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/vfs.h>
#include <unistd.h>

typedef enum {
    WEIGHT_MAY_HAVE_SENT,
    WEIGHT_UNSENT,
    WEIGHT_UNSENT_RECORDED,
} WeightDelivery;

struct ArgResourceController {
    ArgCgroupManager *manager;
    const ArgStateIo *state;
    int root;
    int recovery;
    bool pending_update;
    struct {
        bool active;
        WeightDelivery delivery;
        ArgCgroupUnit unit;
        uint64_t target;
    } unsettled[3];
    ArgPolicyResult result;
};

static const char *const slices[] = { "arg-agent.slice", "arg-app.slice", "arg.slice" };
static const char *const records[] = {
    "cpuweight-agent-v1.pending", "cpuweight-app-v1.pending", "cpuweight-parent-v1.pending",
};

/* Local, same-boot format. The file name identifies the slice. Keep accepting
 * v1 as potentially sent. The second marker proves only cleanup remains. */
#define WEIGHT_RECORD_MAGIC UINT64_C(0x4152474350550001)
#define WEIGHT_RECORD_UNSENT_MAGIC UINT64_C(0x4152474350550002)
typedef struct {
    uint64_t magic, device, inode, target;
    unsigned char invocation[16];
    char path[ARG_CGROUP_PATH_MAX];
} WeightRecord;

static bool load_recovery(ArgResourceController *controller)
{
    for (size_t i = 0; i < 3; ++i) {
        int fd;
        ArgResult result = arg_state_read_at(controller->recovery, records[i], &fd);
        if (result == ARG_UNAVAILABLE)
            continue;
        if (result != ARG_OK)
            return false;

        WeightRecord record = {0};
        unsigned char extra;
        size_t received = 0;
        ssize_t count;
        do {
            bool full = received == sizeof record;
            count = read(fd, full ? &extra : (unsigned char *)&record + received,
                         full ? 1 : sizeof record - received);
            if (full && count >= 0)
                break;
            if (count > 0)
                received += (size_t)count;
        } while (count > 0 || (count < 0 && errno == EINTR));
        close(fd);

        static const unsigned char zero_id[16];
        if (count != 0 || received != sizeof record ||
            (record.magic != WEIGHT_RECORD_MAGIC && record.magic != WEIGHT_RECORD_UNSENT_MAGIC) ||
            record.target < 1 || record.target > 10000 || record.path[0] != '/' ||
            !memchr(record.path, 0, sizeof record.path) ||
            memcmp(record.invocation, zero_id, sizeof zero_id) == 0 ||
            record.device != (uint64_t)(dev_t)record.device ||
            record.inode != (uint64_t)(ino_t)record.inode)
            return false;
        ArgCgroupUnit *unit = &controller->unsettled[i].unit;
        unit->owned = true;
        unit->device = (dev_t)record.device;
        unit->inode = (ino_t)record.inode;
        memcpy(unit->invocation_id, record.invocation, sizeof unit->invocation_id);
        memcpy(unit->control_group, record.path, sizeof unit->control_group);
        controller->unsettled[i].target = record.target;
        controller->unsettled[i].active = true;
        controller->unsettled[i].delivery = record.magic == WEIGHT_RECORD_UNSENT_MAGIC ?
                                           WEIGHT_UNSENT_RECORDED : WEIGHT_MAY_HAVE_SENT;
        controller->pending_update = true;
    }
    return true;
}

static bool clear_recovery(ArgResourceController *controller, size_t index)
{
    if (unlinkat(controller->recovery, records[index], 0) != 0)
        return false;
    controller->unsettled[index].active = false;
    return true;
}

static ArgCgroupResult failure(ArgCgroupError *error, ArgCgroupResult result,
                               int number, const char *message)
{
    *error = (ArgCgroupError){ .result = result, .system_errno = number };
    snprintf(error->message, sizeof error->message, "%s", message);
    return result;
}

static bool store_recovery(const ArgResourceController *controller, size_t index,
                           const ArgCgroupUnit *unit, uint64_t target, uint64_t magic)
{
    WeightRecord record = {.magic = magic, .device = unit->device,
                           .inode = unit->inode, .target = target};
    memcpy(record.invocation, unit->invocation_id, sizeof record.invocation);
    strcpy(record.path, unit->control_group);
    return arg_state_write_at(controller->recovery, records[index], &record, sizeof record) == ARG_OK;
}

static bool cleanup_unsent(ArgResourceController *controller, size_t index,
                           ArgCgroupError *error)
{
    if (controller->unsettled[index].delivery == WEIGHT_UNSENT &&
        store_recovery(controller, index, &controller->unsettled[index].unit,
                       controller->unsettled[index].target, WEIGHT_RECORD_UNSENT_MAGIC))
        controller->unsettled[index].delivery = WEIGHT_UNSENT_RECORDED;

    /* Removal itself is safe even if replacing the old marker failed. If
     * both fail, only this process knows the request was not sent. */
    if (clear_recovery(controller, index))
        return true;
    failure(error, ARG_CGROUP_IO, errno,
            controller->unsettled[index].delivery == WEIGHT_UNSENT ?
            "Cannot record or clear confirmed unsent CPUWeight write" :
            "Cannot clear confirmed unsent CPUWeight recovery record");
    return false;
}

static bool same_unit(const ArgCgroupUnit *left, const ArgCgroupUnit *right)
{
    return left->owned && right->owned && left->device == right->device &&
           left->inode == right->inode &&
           memcmp(left->invocation_id, right->invocation_id, 16) == 0 &&
           strcmp(left->control_group, right->control_group) == 0;
}

static ArgCgroupResult observe_owned(ArgResourceController *controller,
                                     const char *name, ArgCgroupUnit *unit,
                                     ArgCgroupError *error)
{
    ArgCgroupResult result = arg_cgroup_observe(controller->manager, name, unit, error);
    if (result == ARG_CGROUP_OK && (!unit->owned || unit->delegate)) {
        return failure(error, ARG_CGROUP_NOT_OWNED, EPERM, "Slice ownership");
    }
    return result;
}

/* The second observation also distinguishes a missing file from a removed Unit.
 * expected, when supplied, pins this read to the transaction's original Unit.
 */
static bool read_weight(ArgResourceController *controller, const char *name,
                         const ArgCgroupUnit *expected, ArgCgroupUnit *observed,
                         ArgPolicySliceResult *out)
{
    out->known = false;
    ArgCgroupResult result = observe_owned(controller, name, observed, &out->read_error);
    if (result != ARG_CGROUP_OK) {
        return false;
    }
    if (expected && !same_unit(expected, observed)) {
        failure(&out->read_error, ARG_CGROUP_RETRY, ESTALE, "Slice recreated");
        return false;
    }
    uint64_t weight;
    errno = 0;
    result = arg_cgroup_read_weight(controller->root, observed->control_group, &weight);
    int number = errno;
    ArgCgroupUnit current;
    ArgCgroupError error;
    ArgCgroupResult check = observe_owned(controller, name, &current, &error);
    if (check != ARG_CGROUP_OK) {
        out->read_error = error;
        return false;
    }
    if (!same_unit(observed, &current)) {
        failure(&out->read_error, ARG_CGROUP_RETRY, ESTALE, "Slice changed during read");
        return false;
    }
    if (result != ARG_CGROUP_OK) {
        failure(&out->read_error, result, number, "cpu.weight observation");
        return false;
    }
    out->known = true;
    out->applied = weight;
    failure(&out->read_error, ARG_CGROUP_OK, 0, "Kernel weight observed");
    return true;
}

static void diagnose_cpu(ArgResourceController *controller)
{
    ArgCgroupUnit parent;
    ArgCgroupError error;
    if (observe_owned(controller, "arg.slice", &parent, &error) != ARG_CGROUP_OK) {
        return;
    }
    int directory = openat(controller->root, parent.control_group + 1,
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0) {
        return;
    }
    int fd = openat(directory, "cgroup.controllers", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(directory);
    if (fd < 0) {
        return;
    }
    FILE *file = fdopen(fd, "r");
    if (!file) {
        close(fd);
        return;
    }
    char line[4096];
    if (fgets(line, sizeof line, file) && strchr(line, '\n')) {
        controller->result.cpu_available_known = true;
        char *save;
        for (char *word = strtok_r(line, " \t\n", &save); word;
             word = strtok_r(NULL, " \t\n", &save)) {
            if (strcmp(word, "cpu") == 0) {
                controller->result.cpu_available = true;
            }
        }
    }
    fclose(file);
}

/* This is the only path that clears an uncertain mutation. Always pin the
 * observation to the saved original Unit, including within one prepare call.
 */
static bool settle_weight(ArgResourceController *controller, size_t index,
                           ArgPolicySliceResult *value)
{
    if (!controller->unsettled[index].active) return true;
    if (controller->unsettled[index].delivery != WEIGHT_MAY_HAVE_SENT)
        return cleanup_unsent(controller, index, &value->read_error);
    ArgCgroupUnit current;
    if (read_weight(controller, slices[index], &controller->unsettled[index].unit,
                    &current, value) &&
        value->applied == controller->unsettled[index].target) {
        if (clear_recovery(controller, index))
            return true;
        failure(&value->read_error, ARG_CGROUP_IO, errno, "Cannot clear CPUWeight recovery record");
    }
    return false;
}

static bool settle_all(ArgResourceController *controller)
{
    ArgPolicySliceResult parent = {0};
    ArgPolicySliceResult *values[] = { &controller->result.agent,
                                      &controller->result.app, &parent };
    bool ready = true;
    ArgCgroupError cleanup_error = {0};
    for (size_t i = 0; i < 3; ++i) {
        if (!settle_weight(controller, i, values[i])) {
            ready = false;
            if (controller->unsettled[i].delivery != WEIGHT_MAY_HAVE_SENT)
                cleanup_error = values[i]->read_error;
        }
    }
    if (cleanup_error.result != ARG_CGROUP_OK)
        controller->result.preparation_error = cleanup_error;
    else if (!ready)
        failure(&controller->result.preparation_error, ARG_CGROUP_RETRY, EINPROGRESS,
                "Awaiting original Unit weight target; no further writes");
    return ready;
}

static void request_weight(ArgResourceController *controller, size_t index,
                            const ArgCgroupUnit *unit, uint64_t target,
                            ArgCgroupError *error)
{
    if (controller->unsettled[index].active) {
        failure(error, ARG_CGROUP_RETRY, EINPROGRESS, "Weight request already outstanding");
        return;
    }
    if (!store_recovery(controller, index, unit, target, WEIGHT_RECORD_MAGIC)) {
        failure(error, ARG_CGROUP_IO, errno, "Cannot store CPUWeight recovery record");
        return;
    }
    controller->unsettled[index].active = true;
    controller->unsettled[index].delivery = WEIGHT_MAY_HAVE_SENT;
    controller->unsettled[index].unit = *unit;
    controller->unsettled[index].target = target;
    bool may_have_sent;
    arg_cgroup_set_weight_tracked(controller->manager, unit, target, &may_have_sent, error);
    /* Without a mutation, the record has no target to wait for. Even a
     * positive reply otherwise leaves the record until kernel observation. */
    if (!may_have_sent) {
        controller->unsettled[index].delivery = WEIGHT_UNSENT;
        cleanup_unsent(controller, index, error);
    }
}

/* ensure_slices may stop at the first absent CPU interface. Repair only the
 * same, observed-owned Unit's missing weight, then continue partial creation.
 */
static bool prepare_slices(ArgResourceController *controller)
{
    const char *const names[] = { "arg.slice", slices[0], slices[1] };
    uint64_t weights[] = { 100, controller->result.desired.agent,
                         controller->result.desired.app };
    for (size_t attempt = 0; attempt < 4; ++attempt) {
        /* ensure_slices may CREATE a missing Unit with CPUWeight. Treat it as
         * a mutation too: never reuse a name with an unresolved old write.
         * The repair pass below can still finish other existing slices.
         */
        if (!settle_all(controller)) return false;
        ArgCgroupResult result = arg_cgroup_ensure_slices(controller->manager, 100,
                                controller->result.desired,
                                &controller->result.preparation_error);
        if (result == ARG_CGROUP_OK) {
            return true;
        }
        if (result != ARG_CGROUP_MISSING ||
            controller->result.preparation_error.system_errno != ENOENT) {
            return false;
        }
        bool repaired = false;
        for (size_t i = 0; i < 3; ++i) {
            ArgPolicySliceResult value = {0};
            ArgCgroupUnit unit = {0};
            size_t index = i == 0 ? 2 : i - 1;
            if (!settle_weight(controller, index, &value)) continue;
            if (!read_weight(controller, names[i], NULL, &unit, &value) &&
                unit.owned && value.read_error.result == ARG_CGROUP_MISSING &&
                value.read_error.system_errno == ENOENT) {
                ArgCgroupError error;
                controller->pending_update = true;
                request_weight(controller, index, &unit, weights[i], &error);
                if (i > 0) {
                    ArgPolicySliceResult *slice = i == 1 ? &controller->result.agent :
                                                         &controller->result.app;
                    slice->update_requested = true;
                    slice->rollback_unavailable = true;
                    slice->update_error = error;
                } else if (error.result != ARG_CGROUP_OK) {
                    controller->result.preparation_error = error;
                }
                ArgCgroupUnit current;
                if (read_weight(controller, names[i], &unit, &current, &value) &&
                    value.applied == weights[i]) {
                    repaired = true;
                }
            }
        }
        if (!repaired) {
            diagnose_cpu(controller);
            return false;
        }
    }
    return false;
}

ArgResult arg_resource_create(ArgCgroupManager *manager, const ArgStateIo *state,
                              ArgResourceController **out)
{
    if (!manager || !state || !out) {
        return ARG_INVALID;
    }
    ArgResourceController *controller = calloc(1, sizeof *controller);
    if (!controller) {
        return ARG_FAILED;
    }
    controller->recovery = -1;
    controller->root = open("/sys/fs/cgroup", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    struct statfs filesystem;
    if (controller->root < 0 || fstatfs(controller->root, &filesystem) < 0 ||
        filesystem.f_type != CGROUP2_SUPER_MAGIC) {
        arg_resource_destroy(controller);
        return ARG_UNAVAILABLE;
    }
    ArgResult result = arg_policy_load(state, &controller->result.desired_selection);
    if (result != ARG_OK) {
        arg_resource_destroy(controller);
        return result;
    }
    controller->recovery = arg_state_runtime_open();
    if (controller->recovery < 0 || !load_recovery(controller)) {
        arg_resource_destroy(controller);
        return ARG_FAILED;
    }
    controller->manager = manager;
    controller->state = state;
    arg_policy_weights(controller->result.desired_selection, &controller->result.desired);
    controller->result.verification = ARG_POLICY_PENDING;
    *out = controller;
    return ARG_OK;
}

void arg_resource_destroy(ArgResourceController *controller)
{
    if (controller) {
        if (controller->root >= 0) {
            close(controller->root);
        }
        if (controller->recovery >= 0)
            close(controller->recovery);
        free(controller);
    }
}

ArgResult arg_resource_get(const ArgResourceController *controller, ArgPolicyResult *out)
{
    if (!controller || !out) {
        return ARG_INVALID;
    }
    *out = controller->result;
    out->mutation_pending = arg_cgroup_slice_start_pending(controller->manager);
    for (size_t i = 0; i < 3; ++i) {
        if (controller->unsettled[i].active &&
            controller->unsettled[i].delivery == WEIGHT_MAY_HAVE_SENT)
            out->mutation_pending = true;
    }
    return ARG_OK;
}

ArgResult arg_resource_log_result(const ArgPolicyResult *result, ArgActivityLog *log)
{
    if (!result || !log || result->verification < ARG_POLICY_PENDING ||
        result->verification > ARG_POLICY_MISMATCH) {
        return ARG_INVALID;
    }
    const char *states[] = { "Pending", "Applied", "Mismatch" };
    char message[1400];
    ArgLogEntry entry = { .timestamp = time(NULL),
        .level = result->verification == ARG_POLICY_APPLIED ? ARG_LOG_INFO :
                                                            ARG_LOG_WARNING };
    snprintf(message, sizeof message,
        "Weight %s desired=%" PRIu64 "/%" PRIu64
        " prepare=%d errno=%d %.255s cpu=%s",
        states[result->verification], result->desired.agent, result->desired.app,
        result->preparation_error.result, result->preparation_error.system_errno,
        result->preparation_error.message, result->cpu_available_known ?
        (result->cpu_available ? "available" : "unavailable") : "unknown");
    entry.message = message;
    ArgResult status = arg_log_append(log, &entry);
    const ArgPolicySliceResult *values[] = { &result->agent, &result->app };
    for (size_t i = 0; i < 2 && status == ARG_OK; ++i) {
        const ArgPolicySliceResult *value = values[i];
        char applied[32] = "Unknown";
        if (value->known) snprintf(applied, sizeof applied, "%" PRIu64, value->applied);
        snprintf(message, sizeof message,
            "%s applied=%s read=%d errno=%d %.255s"
            " update_requested=%d update=%d errno=%d %.255s"
            " rollback_requested=%d rollback_verified=%d rollback=%d errno=%d %.255s",
            slices[i], applied, value->read_error.result,
            value->read_error.system_errno, value->read_error.message,
            value->update_requested, value->update_error.result,
            value->update_error.system_errno, value->update_error.message,
            value->rollback_requested, value->rollback_verified,
            value->rollback_error.result, value->rollback_error.system_errno,
            value->rollback_error.message);
        status = arg_log_append(log, &entry);
        if (status == ARG_OK && value->rollback_unavailable) {
            snprintf(message, sizeof message, "%s rollback unavailable: previous cpu.weight unknown",
                     slices[i]);
            status = arg_log_append(log, &entry);
        }
    }
    return status;
}

ArgResult arg_resource_prepare(ArgResourceController *controller)
{
    if (!controller) {
        return ARG_INVALID;
    }
    ArgPolicyResult *result = &controller->result;
    result->agent = (ArgPolicySliceResult){0};
    result->app = (ArgPolicySliceResult){0};
    result->cpu_available_known = false;
    result->cpu_available = false;
    result->verification = ARG_POLICY_PENDING;
    if (!settle_all(controller)) {
        for (size_t i = 0; i < 2; ++i) {
            if (controller->unsettled[i].active) continue;
            ArgCgroupUnit current;
            read_weight(controller, slices[i], NULL, &current,
                        i == 0 ? &result->agent : &result->app);
        }
        return ARG_BUSY;
    }
    bool prepared = prepare_slices(controller);
    ArgPolicySliceResult *values[] = { &result->agent, &result->app };
    ArgCgroupUnit units[2];
    uint64_t desired[] = { result->desired.agent, result->desired.app };
    bool readable = true;
    for (size_t i = 0; i < 2; ++i) {
        if (!read_weight(controller, slices[i], NULL, &units[i], values[i])) {
            readable = false;
        }
    }
    bool settled = settle_all(controller);
    if (!prepared || !readable || !settled) {
        diagnose_cpu(controller);
        return ARG_BUSY;
    }
    uint64_t previous[] = { values[0]->applied, values[1]->applied };
    for (size_t i = 0; i < 2; ++i) {
        if (!values[i]->update_requested) {
            values[i]->previous_known = true;
            values[i]->previous = previous[i];
        }
    }
    for (size_t i = 0; i < 2; ++i) {
        if (previous[i] == desired[i]) {
            continue;
        }
        values[i]->update_requested = true;
        controller->pending_update = true;
        request_weight(controller, i, &units[i], desired[i], &values[i]->update_error);
        ArgCgroupResult request = values[i]->update_error.result;
        if (request != ARG_CGROUP_OK && request != ARG_CGROUP_RETRY) {
            break;
        }
    }
    for (size_t i = 0; i < 2; ++i) {
        ArgCgroupUnit current;
        read_weight(controller, slices[i], &units[i], &current, values[i]);
        settle_weight(controller, i, values[i]);
    }
    if (!controller->unsettled[0].active && !controller->unsettled[1].active &&
        !controller->unsettled[2].active && values[0]->known && values[1]->known &&
        values[0]->applied == desired[0] && values[1]->applied == desired[1]) {
        result->verification = ARG_POLICY_APPLIED;
        controller->pending_update = false;
        return ARG_OK;
    }
    /* Restore only the original Unit, using a measured pre-update value.
     * A missing/recreated Unit fails revalidation in the backend.
     */
    for (size_t i = 0; i < 2; ++i) {
        if (values[i]->rollback_unavailable || controller->unsettled[i].active ||
            !values[i]->update_requested ||
            (values[i]->known && values[i]->applied == previous[i])) {
            continue;
        }
        values[i]->rollback_requested = true;
        request_weight(controller, i, &units[i], previous[i], &values[i]->rollback_error);
    }
    /* All compensations must finish before the final two-sided observation. */
    for (size_t i = 0; i < 2; ++i) {
        ArgCgroupUnit current;
        read_weight(controller, slices[i], &units[i], &current, values[i]);
        settle_weight(controller, i, values[i]);
        /* settle_weight may replace the reading, including known=false on a
         * changed Unit. Publish rollback verification from that final reading.
         */
        values[i]->rollback_verified = values[i]->rollback_requested && values[i]->known &&
                                        values[i]->applied == previous[i];
    }
    if (values[0]->known && values[1]->known && !controller->unsettled[0].active &&
        !controller->unsettled[1].active && !controller->unsettled[2].active) {
        bool matched = values[0]->applied == desired[0] && values[1]->applied == desired[1];
        result->verification = matched ? ARG_POLICY_APPLIED : ARG_POLICY_MISMATCH;
        controller->pending_update = false;
        return matched ? ARG_OK : ARG_FAILED;
    }
    diagnose_cpu(controller);
    return ARG_BUSY;
}

ArgResult arg_resource_apply(ArgResourceController *controller,
                             ArgPolicySelection selection)
{
    ArgWeights weights;
    if (!controller || arg_policy_weights(selection, &weights) != ARG_OK) {
        return ARG_INVALID;
    }
    if (controller->pending_update || arg_cgroup_slice_start_pending(controller->manager)) {
        return ARG_BUSY;
    }
    ArgResult result = arg_policy_save(controller->state, selection);
    if (result != ARG_OK) {
        return result;
    }
    controller->result.desired_selection = selection;
    controller->result.desired = weights;
    return arg_resource_prepare(controller);
}
