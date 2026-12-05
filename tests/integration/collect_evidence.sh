#!/usr/bin/env bash
# Read only systemd, cgroup and explicitly selected /proc fields.
set -uo pipefail
export LC_ALL=C
trap '' PIPE

output_failed=0
emit() {
    if (( ! output_failed )); then
        builtin printf "$@" || output_failed=1
    fi
}

finish() {
    if (( output_failed )); then
        printf 'Evidence write failed.\n' >&2
        exit 1
    fi
    exit "$1"
}

usage() {
    emit 'Usage: %s [--unit UNIT] [--pid PID] [--external-pid PID] ...\n' "${0##*/}"
    emit 'Specify a management candidate scope with --unit and its observed PID with --pid.\n'
    emit 'Use --external-pid for a known independent comparison process.\n'
}

unavailable() {
    emit '  UNAVAILABLE: %s\n' "$1"
    incomplete=1
}

valid_unit() {
    local escaped='([[:alnum:]_.:@-]|\\x[[:xdigit:]]{2})'
    [[ ${#1} -le 255 && $1 != -* &&
       ( $1 =~ ^${escaped}+\.scope$ ||
         $1 == arg.slice || $1 == arg-agent.slice || $1 == arg-app.slice ) ]]
}

valid_cgroup() {
    local path=$1
    [[ $path == /* && $path != *//* && $path/ != */../* &&
       $path/ != */./* && $path != *[[:cntrl:]]* && ( $path == / || $path != */ ) ]]
}

unit_targets=()
pid_targets=()
pid_roles=()
while (( $# )); do
    case $1 in
        -h|--help) usage; finish 0 ;;
        --unit)
            if ! valid_unit "${2-}"; then
                printf 'Invalid --unit; use an ARG slice name or a literal .scope name.\n' >&2
                exit 2
            fi
            unit_targets+=("$2") ;;
        --pid|--external-pid)
            if [[ ! ${2-} =~ ^[1-9][0-9]{0,9}$ ]] || (( $2 > 2147483647 )); then
                printf 'Invalid %s; use a positive decimal PID.\n' "$1" >&2
                exit 2
            fi
            pid_targets+=("$2")
            pid_roles+=("$1") ;;
        *) usage >&2; exit 2 ;;
    esac
    shift 2
done
if (( EUID == 0 || UID != EUID )); then
    printf 'Run as an unprivileged user.\n' >&2
    exit 2
fi

utc_time() {
    local label=$1 indent=${2-} value
    if value=$(date -u +%Y-%m-%dT%H:%M:%S.%NZ) && [[ -n $value ]]; then
        emit '%s%s=%s\n' "$indent" "$label" "$value"
    else
        unavailable "date could not report $label"
    fi
}

sample_time() {
    local uptime ignored
    utc_time ReadUTC '  '
    if read -r uptime ignored < /proc/uptime && [[ $uptime =~ ^[0-9]+\.[0-9]+$ ]]; then
        emit '  UptimeSeconds=%s\n' "$uptime"
    else
        unavailable 'could not read /proc/uptime'
    fi
}

collect_unit() {
    local unit=$1 info rc=0 field value id= load= active= sub= group= slice=
    local directory resolved filesystem file contents
    local -a files=(cpu.stat memory.current cgroup.events cgroup.procs)
    emit 'Unit=%s\n' "$unit"
    sample_time
    info=$(systemctl --user show --no-pager -p Id -p LoadState -p ActiveState \
        -p SubState -p ControlGroup -p Slice -- "$unit" 2>/dev/null) || rc=$?
    while IFS='=' read -r field value; do
        case $field in
            Id) id=$value ;;
            LoadState) load=$value ;;
            ActiveState) active=$value ;;
            SubState) sub=$value ;;
            ControlGroup) group=$value ;;
            Slice) slice=$value ;;
        esac
    done <<< "$info"
    emit '  LoadState=%s ActiveState=%s SubState=%s (systemctl exit=%s)\n' \
        "${load:-<unavailable>}" "${active:-<unavailable>}" "${sub:-<unavailable>}" "$rc"
    emit '  ControlGroup=%q Slice=%q\n' "$group" "$slice"
    if (( rc != 0 )); then
        unavailable 'systemctl show failed; Unit properties could not be confirmed'
        return
    fi
    if [[ $id == "$unit" && $load == not-found && $active == inactive && $sub == dead ]]; then
        unavailable 'Unit not found; no cgroup data available'
        return
    fi
    if [[ $id != "$unit" || $load != loaded || -z $active || -z $sub ]]; then
        unavailable 'Unit properties could not be confirmed'
        return
    fi
    if [[ -z $group ]]; then
        unavailable 'Unit has no ControlGroup; see the lifecycle evidence before interpreting absence'
        return
    fi
    if ! valid_cgroup "$group"; then
        unavailable 'invalid ControlGroup path'
        return
    fi

    case $unit in
        arg.slice)
            if [[ $group != */arg.slice ]]; then
                unavailable 'ControlGroup does not end in the expected parent slice'
                return
            fi ;;
        arg-agent.slice|arg-app.slice)
            if [[ $group != */arg.slice/"$unit" ]]; then
                unavailable 'ControlGroup is outside the expected ARG slice hierarchy'
                return
            fi
            files=(cpu.weight "${files[@]}") ;;
        *.scope)
            if [[ ( $slice != arg-agent.slice && $slice != arg-app.slice ) ||
                  $group != */arg.slice/"$slice"/"$unit" ]]; then
                unavailable 'scope is outside the expected ARG group hierarchy; counters omitted'
                return
            fi ;;
    esac

    directory=${cgroup_mount%/}$group
    if [[ -z $cgroup_mount || ! -d $directory ]] ||
       ! resolved=$(realpath -e -- "$directory" 2>/dev/null) || [[ $directory != "$resolved" ]] ||
       ! filesystem=$(stat -f -c %T -- "$directory" 2>/dev/null) || [[ $filesystem != cgroup2fs ]]; then
        unavailable 'ControlGroup has no confirmed cgroup v2 directory in this session'
        return
    fi
    sample_time
    for file in "${files[@]}"; do
        if contents=$(cat -- "$directory/$file" 2>/dev/null) && [[ -n $contents || $file == cgroup.procs ]]; then
            emit '  %s:\n%s\n' "$file" "${contents:-<empty>}"
        else
            unavailable "$file unreadable, missing or empty"
        fi
    done
}

read_pid_stat() {
    local pid=$1 record
    record=$(cat -- "/proc/$pid/stat" 2>/dev/null) || return 1
    [[ $record == "$pid ("*') '* ]] || return 1
    # comm can contain spaces and parentheses. Fields after its final ') ' start at field 3.
    read -r -a pid_fields <<< "${record##*) }"
    [[ ${pid_fields[19]-} =~ ^[0-9]+$ && ${pid_fields[1]-} =~ ^[0-9]+$ &&
       ${pid_fields[0]-} =~ ^[A-Za-z]$ ]]
}

collect_pid() {
    local pid=$1 role=$2 before membership line group=
    local -a pid_fields=()
    emit 'PID=%s Role=%s\n' "$pid" "$role"
    sample_time
    if ! read_pid_stat "$pid"; then
        unavailable 'PID stat could not be read or parsed; exit is unconfirmed'
        return
    fi
    before=${pid_fields[19]}
    if ! membership=$(cat -- "/proc/$pid/cgroup" 2>/dev/null); then
        unavailable 'PID cgroup membership could not be read; exit is unconfirmed'
        return
    fi
    while IFS= read -r line; do
        if [[ $line == '0::'* ]]; then
            group=${line#0::}
            break
        fi
    done <<< "$membership"
    if ! valid_cgroup "$group"; then
        unavailable 'PID has no valid unified cgroup path'
        return
    fi
    if ! read_pid_stat "$pid" || [[ ${pid_fields[19]} != "$before" ]]; then
        unavailable 'PID disappeared, changed identity or could not be rechecked'
        return
    fi
    emit '  StartTimeTicksSinceBoot=%s State=%s PPid=%s\n' "$before" "${pid_fields[0]}" "${pid_fields[1]}"
    emit '  /proc/%s/cgroup (v2): 0::%s\n' "$pid" "$group"
}

incomplete=0
utc_time EvidenceUTC
if script_dir=$(dirname -- "${BASH_SOURCE[0]}") &&
   sha=$(git -C "$script_dir" rev-parse --verify HEAD 2>/dev/null) && [[ -n $sha ]]; then
    emit 'CheckoutSHA=%s\n' "$sha"
else
    unavailable 'Git HEAD cannot be read from the script checkout'
fi

cgroup_mount=
if ! mount_field=$(findmnt -rn -t cgroup2 -o FSROOT,TARGET | awk '$1 == "/" && !seen++ { print $2 }'); then
    unavailable 'cgroup v2 mount query failed'
elif [[ -n $mount_field ]]; then
    printf -v cgroup_mount '%b' "$mount_field"
    cgroup_mount=$(realpath -e -- "$cgroup_mount" 2>/dev/null) || cgroup_mount=
fi
if [[ -n $cgroup_mount ]]; then
    emit 'CgroupV2Mount=%q\n' "$cgroup_mount"
else
    unavailable 'full cgroup v2 mount not visible'
fi

declare -A selected=()
if listing=$(systemctl --user list-units --all --plain --no-legend --no-pager \
    'arg.slice' 'arg-*.slice' 'arg-*.scope' 2>/dev/null); then
    if [[ -z $listing ]]; then
        emit 'ARG-named Unit inventory: none listed; no managed integration evidence\n'
    else
        emit 'ARG-named Unit inventory (Unit Load Active Sub):\n'
        while read -r unit load active sub rest; do
            [[ -n $unit ]] || continue
            emit '  %s %s %s %s\n' "$unit" "$load" "$active" "$sub"
            case $unit in
                arg.slice|arg-agent.slice|arg-app.slice) unit_targets+=("$unit") ;;
            esac
        done <<< "$listing"
    fi
else
    unavailable 'ARG-named Unit inventory failed; check the systemd User Manager connection'
fi

for unit in "${unit_targets[@]}"; do
    if [[ ! ${selected[$unit]+seen} ]]; then
        selected[$unit]=1
        collect_unit "$unit"
    fi
done

for index in "${!pid_targets[@]}"; do
    if [[ ${pid_roles[index]} == --pid ]]; then
        collect_pid "${pid_targets[index]}" 'management candidate (caller-selected)'
    else
        collect_pid "${pid_targets[index]}" 'external comparison (caller-identified)'
    fi
done

finish "$incomplete"
