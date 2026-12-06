#!/usr/bin/env bash
# Read-only acceptance preflight. The D-Bus probe builds in a temporary directory.
set -uo pipefail
export LC_ALL=C
trap '' PIPE

blocked=0
output_failed=0
emit() {
    if (( ! output_failed )); then
        builtin printf "$@" || output_failed=1
    fi
}

block() {
    emit 'BLOCKED: %s\n' "$1"
    blocked=1
}

probe_user_bus() (
    local area script_dir flags
    local -a systemd_flags
    if ! script_dir=$(dirname -- "${BASH_SOURCE[0]}") ||
       ! flags=$(pkg-config --cflags --libs libsystemd 2>/dev/null) ||
       ! area=$(mktemp -d "${TMPDIR:-/tmp}/arg-user-bus.XXXXXXXX"); then
        printf 'Product D-Bus probe preparation failed\n' >&2
        exit 1
    fi
    trap 'rm -rf -- "$area" || exit 1' EXIT
    trap 'exit 1' HUP INT TERM
    read -r -a systemd_flags <<< "$flags"
    if ! TMPDIR="$area" gcc -std=c11 -Wall -Wextra "$script_dir/probe_user_bus.c" \
        -o "$area/probe" "${systemd_flags[@]}" >/dev/null 2>&1; then
        printf 'Product D-Bus probe build failed\n' >&2
        exit 1
    fi
    timeout -k 1s 5s "$area/probe"
)

path_candidate() {
    local program=$1 path=${2-} resolved location=Linux-side
    if [[ -z $path ]]; then
        path=$(type -P -- "$program") || return 1
    fi
    if ! resolved=$(realpath -e -- "$path" 2>/dev/null) || [[ -z $resolved ]]; then
        resolved=
        location=Unknown
    fi
    case ${path,,}:${resolved,,} in
        /mnt/[a-z]/*:*|*:/mnt/[a-z]/*) location='Windows drive path (WSL candidate)' ;;
        *.exe:*|*.cmd:*|*.ps1:*|*:*.exe|*:*.cmd|*:*.ps1) location='Windows-style launcher candidate' ;;
    esac
    emit 'PATH candidate %s: path=%q resolved=%q origin=%s\n' \
        "$program" "$path" "${resolved:-Unknown}" "$location"
}

if os=$(awk -F= '$1 == "ID" { id = $2 } $1 == "VERSION_ID" { version = $2 }
    END { gsub(/"/, "", id); gsub(/"/, "", version); print id, version }' /etc/os-release); then
    emit 'OS: %s\n' "$os"
    if [[ $os != 'ubuntu 24.04' ]]; then
        block 'Ubuntu 24.04 is required for the acceptance baseline.'
    fi
else
    block 'OS release information unavailable.'
fi
if kernel=$(uname -r) && [[ -n $kernel ]]; then
    emit 'Kernel: %s\n' "$kernel"
else
    kernel=
    block 'Kernel release unavailable.'
fi
if architecture=$(uname -m) && [[ -n $architecture ]]; then
    emit 'Architecture: %s\n' "$architecture"
else
    block 'Architecture unavailable.'
fi
case ${kernel,,} in
    '') emit 'WSL2: kernel evidence unavailable\n' ;;
    *wsl2*) emit 'WSL2: detected from kernel release\n' ;;
    *microsoft*|*wsl*) emit 'WSL2: WSL kernel detected, version unconfirmed\n' ;;
    *)
        if [[ -n ${WSL_INTEROP-} || -n ${WSL_DISTRO_NAME-} ]]; then
            emit 'WSL2: WSL environment detected, version unconfirmed\n'
        else
            emit 'WSL2: no WSL markers detected (native Ubuntu is supported)\n'
        fi ;;
esac
if (( EUID == 0 || UID != EUID )); then
    block 'Run ARG acceptance tests as an unprivileged user.'
else
    emit 'User: unprivileged\n'
fi

for program in gcc make pkg-config python3; do
    if version=$("$program" --version 2>/dev/null) && [[ -n $version ]]; then
        emit '%s: %s\n' "$program" "${version%%$'\n'*}"
        if [[ $program == make && $version != 'GNU Make '* ]]; then
            block 'GNU Make is required for the product build.'
        fi
    else
        block "$program unavailable; build or regression tests cannot run."
    fi
done
if systemd_run=$(type -P -- systemd-run) && [[ -x $systemd_run && -f $systemd_run ]]; then
    emit 'systemd-run: executable found on PATH\n'
else
    block 'systemd-run unavailable on PATH; ARG cannot create managed scopes.'
fi
if command -v pkg-config >/dev/null; then
    for library in libsystemd ncursesw libarchive libcurl openssl json-c; do
        if version=$(pkg-config --modversion "$library" 2>/dev/null) && [[ -n $version ]]; then
            emit 'Build dependency %s: %s\n' "$library" "$version"
        else
            block "pkg-config cannot resolve $library; product build is blocked."
        fi
    done
fi

# Use the mount exposing the whole hierarchy, as required by Cgroup Manager.
cgroup_mount=
if ! mount_field=$(findmnt -rn -t cgroup2 -o FSROOT,TARGET | awk '$1 == "/" && !seen++ { print $2 }'); then
    block 'cgroup v2 mount query failed; kernel group evidence unavailable.'
elif [[ -n $mount_field ]]; then
    printf -v cgroup_mount '%b' "$mount_field"
    emit 'cgroup v2 mount: %s\n' "$cgroup_mount"
    if controllers=$(cat -- "$cgroup_mount/cgroup.controllers" 2>/dev/null) &&
       [[ " ${controllers//$'\n'/ } " == *' cpu '* ]]; then
        emit 'CPU controller at hierarchy root: available\n'
    else
        block 'CPU controller unavailable or unreadable at hierarchy root; CPUWeight cannot be verified.'
    fi
else
    block 'Full cgroup v2 mount unavailable; kernel group evidence cannot be collected.'
fi

if manager=$(systemctl --user show --no-pager --property=Version --property=ControlGroup 2>&1); then
    emit 'systemctl User Manager query: succeeded\n'
    manager_group=
    manager_version=
    while IFS= read -r line; do
        case $line in
            Version=*) manager_version=${line#Version=} ;;
            ControlGroup=*) manager_group=${line#ControlGroup=} ;;
        esac
    done <<< "$manager"
    if [[ -n $manager_version ]]; then
        emit 'Manager Version=%s\n' "$manager_version"
    else
        block 'User Manager version missing from systemctl response.'
    fi
    if [[ -n $cgroup_mount && $manager_group == /* && $manager_group != *//* &&
          $manager_group/ != */../* && $manager_group/ != */./* ]]; then
        for feature in cgroup.controllers cgroup.subtree_control; do
            if controllers=$(cat -- "${cgroup_mount%/}${manager_group%/}/$feature" 2>/dev/null); then
                if [[ " $controllers " == *' cpu '* ]]; then
                    emit 'User Manager %s: cpu present\n' "$feature"
                elif [[ $feature == cgroup.controllers ]]; then
                    block 'CPU is not available to the User Manager; ARG slice setup cannot be verified.'
                else
                    emit 'User Manager %s: cpu not enabled; recheck after product initialization\n' "$feature"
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
            emit 'Existing ARG-named units (Unit Load Active Sub):\n'
            while read -r unit load active sub rest; do
                [[ -n $sub ]] && emit '%s %s %s %s\n' "$unit" "$load" "$active" "$sub"
            done <<< "$units"
            block 'Review existing units and account isolation before starting the product.'
        else
            emit 'Existing ARG-named units: none listed\n'
        fi
    else
        block 'ARG unit inventory failed; account isolation is unconfirmed.'
    fi
else
    case $manager in
        *'Operation not permitted'*) emit 'systemctl: Operation not permitted\n' ;;
        *'Permission denied'*) emit 'systemctl: Permission denied\n' ;;
        *'No medium found'*) emit 'systemctl: No medium found\n' ;;
        *'No such file or directory'*) emit 'systemctl: No such file or directory\n' ;;
    esac
    block 'systemctl User Manager query failed; Unit and managed cgroup evidence unavailable.'
fi

if (( EUID != 0 && UID == EUID )); then
    if probe_user_bus; then
        emit 'Product user D-Bus (sd_bus_open_user): connected; Manager user verified\n'
    else
        block 'Product user D-Bus (sd_bus_open_user) probe failed; Controller connection unconfirmed.'
    fi
fi

# Inspect the current inode and kernel lock table without taking the lock.
lock_file=/run/user/$EUID/arg/controller.lock
if [[ -e $lock_file || -L $lock_file ]]; then
    if [[ ! -L $lock_file && -f $lock_file ]] &&
       lock_stat=$(stat -Lc '%Hd %Ld %i' -- "$lock_file" 2>/dev/null) &&
       [[ $lock_stat =~ ^[0-9]+\ [0-9]+\ [0-9]+$ ]]; then
        read -r major minor inode <<< "$lock_stat"
        printf -v lock_inode '%02x:%02x:%s' "$major" "$minor" "$inode"
        if held=$(awk -v inode="$lock_inode" '$2 == "FLOCK" && $6 == inode { print $5 }' /proc/locks 2>/dev/null); then
            if [[ -n $held ]]; then
                emit 'Controller lock holder PID:\n%s\n' "$held"
                block 'An existing Controller lock is held; do not start another acceptance run.'
            else
                emit 'Controller lock: no holder visible for the existing inode\n'
            fi
        else
            block 'Kernel lock table unreadable; Controller lock state unconfirmed.'
        fi
    else
        block 'Controller lock inode could not be inspected; lock state unconfirmed.'
    fi
elif [[ -x /run/user/$EUID && ( ! -e /run/user/$EUID/arg || -x /run/user/$EUID/arg ) ]]; then
    emit 'Controller lock: no file observed\n'
else
    block 'Controller runtime directory unavailable; lock state unconfirmed.'
fi

if pids=$(pgrep -u "$EUID" -x arg 2>/dev/null); then
    emit 'Same-user arg process candidates (PID):\n%s\n' "$pids"
    block 'Review existing arg process candidates before starting the product.'
else
    case $? in
        1) emit 'Same-user arg process candidates: none observed\n' ;;
        *) block 'Process search failed; independent Controller activity is unconfirmed.' ;;
    esac
fi

for variable in DISPLAY WAYLAND_DISPLAY XDG_SESSION_TYPE XDG_RUNTIME_DIR; do
    if [[ -n ${!variable-} ]]; then
        emit '%s: set\n' "$variable"
    else
        emit '%s: unset or empty\n' "$variable"
    fi
done
if [[ -d /mnt/wslg ]]; then
    emit 'WSLg mount directory: present\n'
fi
x11=false
if [[ -z ${DISPLAY-} ]]; then
    block 'Agent X11/XWayland: DISPLAY missing; xterm requires X11.'
elif [[ ! -x /usr/bin/xdpyinfo ]]; then
    block 'Agent X11/XWayland: xdpyinfo unavailable; connection unconfirmed.'
elif timeout -k 1s 3s /usr/bin/xdpyinfo </dev/null >/dev/null 2>&1; then
    x11=true
    emit 'Agent X11/XWayland: connection confirmed by xdpyinfo\n'
else
    block 'Agent X11/XWayland: xdpyinfo connection check failed or timed out.'
fi
if xterm_path=$(type -P -- xterm); then
    path_candidate xterm "$xterm_path"
    if [[ -f $xterm_path && -x $xterm_path ]]; then
        emit 'xterm: executable regular file found on PATH\n'
    else
        block 'xterm PATH candidate is not an executable regular file; independent Agent terminal is unconfirmed.'
    fi
else
    block 'xterm not found on PATH; independent Agent terminal is unconfirmed.'
fi

wayland=${WAYLAND_DISPLAY:-wayland-0}
wayland_socket=
if [[ $wayland == /* ]]; then
    wayland_socket=$wayland
elif [[ ${XDG_RUNTIME_DIR-} == /* ]]; then
    wayland_socket=$XDG_RUNTIME_DIR/$wayland
fi
if [[ -S $wayland_socket ]]; then
    emit 'App Wayland: socket candidate found; connection unverified\n'
elif [[ -n ${WAYLAND_DISPLAY-} ]]; then
    emit 'App Wayland: WAYLAND_DISPLAY set; socket unconfirmed\n'
else
    emit 'App Wayland: no socket candidate observed\n'
fi
if $x11; then
    emit 'App X11/XWayland: connection confirmed\n'
else
    emit 'App X11/XWayland: connection unconfirmed\n'
fi
emit 'Agent/App: verify actual windows during RUN and Ready in Registry.\n'

for program in codex codex.exe codex.cmd codex.ps1 claude claude.exe claude.cmd claude.ps1 \
               google-chrome google-chrome-stable chrome.exe code Code.exe code.exe code.cmd; do
    if ! path_candidate "$program"; then
        emit 'PATH candidate %s: not found\n' "$program"
    fi
done

if affinity=$(awk '$1 == "Cpus_allowed_list:" { print $2 }' "/proc/$$/status") && [[ -n $affinity ]]; then
    emit 'Shell CPU affinity: %s\n' "$affinity"
else
    block 'CPU affinity unavailable; record it before comparing resource measurements.'
fi
if online=$(cat /sys/devices/system/cpu/online 2>/dev/null) && [[ -n $online ]] &&
   logical=$(getconf _NPROCESSORS_ONLN) && [[ $logical =~ ^[1-9][0-9]*$ ]]; then
    emit 'Online logical CPUs: %s (IDs: %s)\n' "$logical" "$online"
else
    block 'Logical CPU information unavailable; record it before comparing resource measurements.'
fi

if (( output_failed )); then
    printf 'Environment report write failed.\n' >&2
    exit 1
fi
exit "$blocked"
