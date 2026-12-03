#!/usr/bin/env bash
# Read-only acceptance preflight. Output is intended for a test record.
set -u
export LC_ALL=C

blocked=0
block() {
    printf 'BLOCKED: %s\n' "$1"
    blocked=1
}

os=$(awk -F= '$1 == "ID" { id = $2 } $1 == "VERSION_ID" { version = $2 }
    END { gsub(/"/, "", id); gsub(/"/, "", version); print id, version }' /etc/os-release)
printf 'OS: %s\n' "$os"
if [[ $os != 'ubuntu 24.04' ]]; then
    block 'Ubuntu 24.04 is required for the acceptance baseline.'
fi
kernel=$(uname -r)
printf 'Kernel: %s\nArchitecture: %s\n' "$kernel" "$(uname -m)"
case ${kernel,,} in
    *wsl2*) printf 'WSL2: detected from kernel release\n' ;;
    *microsoft*|*wsl*) printf 'WSL2: WSL kernel detected, version unconfirmed\n' ;;
    *)
        if [[ -n ${WSL_INTEROP-} || -n ${WSL_DISTRO_NAME-} ]]; then
            printf 'WSL2: WSL environment detected, version unconfirmed\n'
        else
            printf 'WSL2: no WSL markers detected (native Ubuntu is supported)\n'
        fi ;;
esac
if (( EUID == 0 || UID != EUID )); then
    block 'Run ARG acceptance tests as an unprivileged user.'
else
    printf 'User: unprivileged\n'
fi

for program in gcc make pkg-config python3; do
    if version=$("$program" --version 2>/dev/null); then
        printf '%s: %s\n' "$program" "${version%%$'\n'*}"
        if [[ $program == make && $version != 'GNU Make '* ]]; then
            block 'GNU Make is required for the product build.'
        fi
    else
        block "$program unavailable; build or regression tests cannot run."
    fi
done
if command -v pkg-config >/dev/null; then
    for library in libsystemd ncursesw libarchive libcurl openssl json-c; do
        if version=$(pkg-config --modversion "$library" 2>/dev/null); then
            printf 'Build dependency %s: %s\n' "$library" "$version"
        else
            block "pkg-config cannot resolve $library; product build is blocked."
        fi
    done
fi

# Use the mount exposing the whole hierarchy, as required by Cgroup Manager.
mount_field=$(findmnt -rn -t cgroup2 -o FSROOT,TARGET | awk '$1 == "/" && !seen++ { print $2 }')
cgroup_mount=
if [[ -n $mount_field ]]; then
    printf -v cgroup_mount '%b' "$mount_field"
    printf 'cgroup v2 mount: %s\n' "$cgroup_mount"
    if controllers=$(cat -- "$cgroup_mount/cgroup.controllers" 2>/dev/null) &&
       [[ " ${controllers//$'\n'/ } " == *' cpu '* ]]; then
        printf 'CPU controller at hierarchy root: available\n'
    else
        block 'CPU controller unavailable or unreadable at hierarchy root; CPUWeight cannot be verified.'
    fi
else
    block 'Full cgroup v2 mount unavailable; kernel group evidence cannot be collected.'
fi

if manager=$(systemctl --user show --no-pager --property=Version --property=ControlGroup 2>&1); then
    printf 'systemd User Manager: connected\n'
    manager_group=
    while IFS= read -r line; do
        case $line in
            Version=*) printf 'Manager %s\n' "$line" ;;
            ControlGroup=*) manager_group=${line#ControlGroup=} ;;
        esac
    done <<< "$manager"
    if [[ -n $cgroup_mount && $manager_group == /* && $manager_group != *//* &&
          $manager_group/ != */../* && $manager_group/ != */./* ]]; then
        for feature in cgroup.controllers cgroup.subtree_control; do
            if controllers=$(cat -- "${cgroup_mount%/}${manager_group%/}/$feature" 2>/dev/null); then
                if [[ " $controllers " == *' cpu '* ]]; then
                    printf 'User Manager %s: cpu present\n' "$feature"
                elif [[ $feature == cgroup.controllers ]]; then
                    block 'CPU is not available to the User Manager; ARG slice setup cannot be verified.'
                else
                    printf 'User Manager %s: cpu not enabled; recheck after product initialization\n' "$feature"
                fi
            else
                block "User Manager $feature unreadable; CPU setup could not be checked."
            fi
        done
    else
        block 'User Manager ControlGroup cannot be mapped; CPU setup could not be checked.'
    fi

    if units=$(systemctl --user list-units --all --plain --no-legend --no-pager \
        'arg.slice' 'arg-*.slice' 'arg-*.scope' 2>/dev/null); then
        if [[ -n $units ]]; then
            printf 'Existing ARG-named units (Unit Load Active Sub):\n'
            awk 'NF >= 4 { print $1, $2, $3, $4 }' <<< "$units"
            block 'Review existing units and account isolation before starting the product.'
        else
            printf 'Existing ARG-named units: none listed\n'
        fi
    else
        block 'ARG unit inventory failed; account isolation is unconfirmed.'
    fi
else
    case $manager in
        *'Operation not permitted'*) printf 'systemctl: Operation not permitted\n' ;;
        *'Permission denied'*) printf 'systemctl: Permission denied\n' ;;
        *'No medium found'*) printf 'systemctl: No medium found\n' ;;
        *'No such file or directory'*) printf 'systemctl: No such file or directory\n' ;;
    esac
    block 'User Manager connection unavailable; actual Controller and managed cgroup tests are blocked.'
fi

# Inspect the current inode and kernel lock table without taking the lock.
lock_file=/run/user/$EUID/arg/controller.lock
if [[ -e $lock_file || -L $lock_file ]]; then
    if [[ ! -L $lock_file && -f $lock_file ]] &&
       lock_stat=$(stat -Lc '%Hd %Ld %i' -- "$lock_file" 2>/dev/null); then
        read -r major minor inode <<< "$lock_stat"
        printf -v lock_inode '%02x:%02x:%s' "$major" "$minor" "$inode"
        if held=$(awk -v inode="$lock_inode" '$2 == "FLOCK" && $6 == inode { print $5 }' /proc/locks 2>/dev/null); then
            if [[ -n $held ]]; then
                printf 'Controller lock holder PID:\n%s\n' "$held"
                block 'An existing Controller lock is held; do not start another acceptance run.'
            else
                printf 'Controller lock: no holder visible for the existing inode\n'
            fi
        else
            block 'Kernel lock table unreadable; Controller lock state unconfirmed.'
        fi
    else
        block 'Controller lock inode could not be inspected; lock state unconfirmed.'
    fi
elif [[ -x /run/user/$EUID && ( ! -e /run/user/$EUID/arg || -x /run/user/$EUID/arg ) ]]; then
    printf 'Controller lock: no file observed\n'
else
    block 'Controller runtime directory unavailable; lock state unconfirmed.'
fi

if pids=$(pgrep -u "$EUID" -x arg 2>/dev/null); then
    printf 'Same-user arg process candidates (PID):\n%s\n' "$pids"
    block 'Review existing arg process candidates before starting the product.'
else
    case $? in
        1) printf 'Same-user arg process candidates: none observed\n' ;;
        *) block 'Process search failed; independent Controller activity is unconfirmed.' ;;
    esac
fi

for variable in DISPLAY WAYLAND_DISPLAY XDG_SESSION_TYPE XDG_RUNTIME_DIR; do
    if [[ -n ${!variable-} ]]; then
        printf '%s: set\n' "$variable"
    else
        printf '%s: unset or empty\n' "$variable"
    fi
done
if [[ -d /mnt/wslg ]]; then
    printf 'WSLg mount directory: present\n'
fi
if [[ -z ${DISPLAY-} && -z ${WAYLAND_DISPLAY-} ]]; then
    block 'No display variables in this shell; check the GUI session before testing RUN.'
fi
printf 'GUI: window visibility must be checked during RUN.\n'

for program in xterm codex claude google-chrome google-chrome-stable code; do
    if command -v "$program" >/dev/null; then
        printf 'PATH candidate %s: found\n' "$program"
    elif [[ $program == xterm ]]; then
        block 'xterm not found on PATH; independent Agent terminal is unconfirmed.'
    else
        printf 'PATH candidate %s: not found (check Registry for the actual program)\n' "$program"
    fi
done
printf 'Registry Ready must be checked in the product.\n'

if affinity=$(awk '$1 == "Cpus_allowed_list:" { print $2 }' "/proc/$$/status") && [[ -n $affinity ]]; then
    printf 'Shell CPU affinity: %s\n' "$affinity"
else
    block 'CPU affinity unavailable; record it before comparing resource measurements.'
fi
if online=$(cat /sys/devices/system/cpu/online 2>/dev/null) && logical=$(getconf _NPROCESSORS_ONLN); then
    printf 'Online logical CPUs: %s (IDs: %s)\n' "$logical" "$online"
else
    block 'Logical CPU information unavailable; record it before comparing resource measurements.'
fi

exit "$blocked"
