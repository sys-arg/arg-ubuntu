#include "tui.h"
#include "monitor.h"
#include "logger.h"
#include "arg_types.h"

#include <assert.h>

int main(void)
{
    const ArgScope scope = {
        .state = ARG_INSTANCE_UNKNOWN,
        .owned_and_populated = true
    };
    const ArgScopeSnapshot snapshot = { .entries = &scope, .count = 1 };
    const ArgWeightState weights = {0};

    assert(snapshot.entries[0].owned_and_populated);
    assert(!snapshot.entries[0].main_pid_confirmed);
    assert(!weights.agent_applied_known);
    assert(!weights.app_applied_known);
    return 0;
}
