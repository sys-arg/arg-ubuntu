#define _POSIX_C_SOURCE 200809L

#include "policy_manager.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *const mode_names[] = { "balanced", "app", "agent", "custom" };
static const char policy_file[] = "policy-v1.conf";

ArgResult arg_policy_weights(ArgPolicySelection selection, ArgWeights *out)
{
    if (!out || selection.mode < ARG_POLICY_BALANCED ||
        selection.mode > ARG_POLICY_CUSTOM) {
        return ARG_INVALID;
    }
    if (selection.mode == ARG_POLICY_CUSTOM) {
        if (selection.agent_percent < 1 || selection.agent_percent > 99) {
            return ARG_INVALID;
        }
        *out = (ArgWeights){ 5 * selection.agent_percent,
                             5 * (100 - selection.agent_percent) };
        return ARG_OK;
    }
    if (selection.agent_percent != 0) {
        return ARG_INVALID;
    }
    const ArgWeights presets[] = { {100, 100}, {100, 400}, {400, 100} };
    *out = presets[selection.mode];
    return ARG_OK;
}

ArgResult arg_policy_from_weights(ArgWeights weights, ArgPolicySelection *out)
{
    if (!out) {
        return ARG_INVALID;
    }
    const ArgWeights presets[] = { {100, 100}, {100, 400}, {400, 100} };
    for (size_t i = 0; i < sizeof presets / sizeof presets[0]; ++i) {
        if (weights.agent == presets[i].agent && weights.app == presets[i].app) {
            *out = (ArgPolicySelection){ .mode = (ArgPolicyMode)i };
            return ARG_OK;
        }
    }
    if (weights.agent < 5 || weights.agent > 495 ||
        weights.app < 5 || weights.app > 495 ||
        weights.agent % 5 || weights.app % 5 ||
        weights.agent + weights.app != 500) {
        return ARG_INVALID;
    }
    *out = (ArgPolicySelection){ ARG_POLICY_CUSTOM, (unsigned)(weights.agent / 5) };
    return ARG_OK;
}

static size_t encode(ArgPolicySelection selection, char data[64])
{
    if (selection.mode == ARG_POLICY_CUSTOM) {
        return (size_t)snprintf(data, 64, "ARG_POLICY_V1 custom %u\n",
                                selection.agent_percent);
    }
    return (size_t)snprintf(data, 64, "ARG_POLICY_V1 %s\n", mode_names[selection.mode]);
}

static ArgResult decode(const char *data, size_t size, ArgPolicySelection *out)
{
    const char prefix[] = "ARG_POLICY_V1 ";
    size_t offset = sizeof prefix - 1;
    if (size <= offset || memcmp(data, prefix, offset) != 0) {
        return ARG_FAILED;
    }
    ArgPolicySelection selection = {0};
    char expected[64];
    for (int i = ARG_POLICY_BALANCED; i < ARG_POLICY_CUSTOM; ++i) {
        selection.mode = (ArgPolicyMode)i;
        size_t length = encode(selection, expected);
        if (length == size && memcmp(data, expected, size) == 0) {
            *out = selection;
            return ARG_OK;
        }
    }
    const char custom[] = "custom ";
    if (size < offset + sizeof custom + 1 ||
        memcmp(data + offset, custom, sizeof custom - 1) != 0) {
        return ARG_FAILED;
    }
    offset += sizeof custom - 1;
    size_t digits = size - offset - 1;
    if (digits < 1 || digits > 2 || data[size - 1] != '\n') {
        return ARG_FAILED;
    }
    unsigned percent = 0;
    for (size_t i = 0; i < digits; ++i) {
        unsigned char digit = (unsigned char)data[offset + i];
        if (digit < '0' || digit > '9') {
            return ARG_FAILED;
        }
        percent = percent * 10 + digit - '0';
    }
    selection = (ArgPolicySelection){ ARG_POLICY_CUSTOM, percent };
    ArgWeights weights;
    if (arg_policy_weights(selection, &weights) != ARG_OK) {
        return ARG_FAILED;
    }
    size_t length = encode(selection, expected);
    if (length != size || memcmp(data, expected, size) != 0) {
        return ARG_FAILED;
    }
    *out = selection;
    return ARG_OK;
}

ArgResult arg_policy_load(const ArgStateIo *io, ArgPolicySelection *out)
{
    if (!io || !out) {
        return ARG_INVALID;
    }
    int fd;
    ArgResult result = arg_state_open_read(io, ARG_STATE_ROOT, policy_file, &fd);
    if (result == ARG_UNAVAILABLE) {
        *out = (ArgPolicySelection){ .mode = ARG_POLICY_BALANCED };
        return ARG_OK;
    }
    if (result != ARG_OK) {
        return result;
    }
    char data[64];
    size_t used = 0;
    for (;;) {
        ssize_t count = read(fd, data + used, sizeof data - used);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0) {
            result = ARG_FAILED;
            break;
        }
        if (count == 0) {
            result = decode(data, used, out);
            break;
        }
        used += (size_t)count;
        if (used == sizeof data) {
            result = ARG_FAILED;
            break;
        }
    }
    close(fd);
    return result;
}

ArgResult arg_policy_save(const ArgStateIo *io, ArgPolicySelection selection)
{
    ArgWeights weights;
    if (!io || arg_policy_weights(selection, &weights) != ARG_OK) {
        return ARG_INVALID;
    }
    char data[64];
    size_t length = encode(selection, data);
    return arg_state_write(io, ARG_STATE_ROOT, policy_file, data, length);
}
