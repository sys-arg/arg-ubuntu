#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "policy_manager.h"

int main(int argc, char *argv[])
{
    const struct {
        const char *name;
        ArgPolicyMode mode;
    } presets[] = {
        {"balanced", ARG_POLICY_BALANCED},
        {"app", ARG_POLICY_TO_APP},
        {"agent", ARG_POLICY_TO_AGENT},
    };
    if (argc != 2)
        return 2;
    for (size_t i = 0; i < sizeof presets / sizeof presets[0]; ++i) {
        if (strcmp(argv[1], presets[i].name) == 0) {
            ArgPolicySelection selection = {.mode = presets[i].mode};
            ArgWeights weights;
            if (arg_policy_weights(selection, &weights) != ARG_OK)
                return 1;
            return printf("%" PRIu64 " %" PRIu64 "\n", weights.agent, weights.app) < 0;
        }
    }
    return 2;
}
