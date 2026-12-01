#ifndef ARG_POLICY_MANAGER_H
#define ARG_POLICY_MANAGER_H

#include "arg_types.h"
#include "state_io.h"

/* Issue #14 module-local proposal, pending alignment with #37 public views. */
typedef enum {
    ARG_POLICY_BALANCED,
    ARG_POLICY_TO_APP,
    ARG_POLICY_TO_AGENT,
    ARG_POLICY_CUSTOM
} ArgPolicyMode;

typedef struct {
    ArgPolicyMode mode;
    unsigned agent_percent; /* Custom: 1..99. Presets: zero. */
} ArgPolicySelection;

/* No I/O. Outputs change only on success. Explicit Custom mode is preserved. */
ArgResult arg_policy_weights(ArgPolicySelection selection, ArgWeights *out);
/* Legacy numeric requests use preset-first interpretation. */
ArgResult arg_policy_from_weights(ArgWeights weights, ArgPolicySelection *out);

/* Serialized State I/O calls. Caller owns io and must hold the Controller lock
 * while mutating policy. Missing policy uses Balanced; corrupt/unreadable data
 * fails without changing out. Stores mode as well as ratio in policy-v1.conf.
 * No kernel operations are performed here. Persistence precedes application.
 */
ArgResult arg_policy_load(const ArgStateIo *io, ArgPolicySelection *out);
ArgResult arg_policy_save(const ArgStateIo *io, ArgPolicySelection selection);

#endif
