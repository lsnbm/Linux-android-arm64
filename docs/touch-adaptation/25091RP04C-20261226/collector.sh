#!/system/bin/sh
# Standalone, read-only touch capture. Only the system getevent process stays running.
# No driver loading, input injection, input grabbing, or virtual device creation.
umask 077

DATA_DIR=${GETEVENT_CAPTURE_DATA_DIR:-/data/adb}
INPUT_DIR=${GETEVENT_CAPTURE_INPUT_DIR:-/dev/input}
GETEVENT=${GETEVENT_CAPTURE_BIN:-/system/bin/getevent}
SYS_INPUT_DIR=${GETEVENT_CAPTURE_SYS_INPUT_DIR:-/sys/class/input}
PROC_INPUT_DEVICES=${GETEVENT_CAPTURE_PROC_INPUT_DEVICES:-/proc/bus/input/devices}
LOCK="$DATA_DIR/.getevent_touch_capture.lock"
CONTROL="$DATA_DIR/.getevent_touch_capture.control"
LAST="$DATA_DIR/.getevent_touch_capture.last"
STARTED_PID=
STARTED_TICKS=
OWN_LOCK=0
OWN_CONTROL=0
LOG=

fail() { printf '%s\n' "$*" >&2; exit 1; }
usage() {
    printf '%s\n' \
        '独立多指触摸采集工具（需要 root）' \
        '  sh getevent_touch_capture.sh                  开始后台采集' \
        '  sh getevent_touch_capture.sh start            开始后台采集' \
        '  sh getevent_touch_capture.sh start /dev/input/event2  指定触摸设备' \
        '  sh getevent_touch_capture.sh stop             停止采集并保留日志' \
        '  sh getevent_touch_capture.sh status           查看采集状态和日志位置' \
        '  sh getevent_touch_capture.sh info             仅导出全部触屏设备详细信息' \
        '开始前和停止前请抬起全部手指；开始后可返回桌面进行多指操作。' \
        '每次采集在 /data/adb 生成新的 getevent_touch_机型_时间_PID.log。' \
        '日志包含全部触屏候选节点的标识、坐标轴、槽位、能力位图、sysfs 和驱动关联。'
}

# /proc start time prevents stale PID files from targeting a reused PID.
ticks() {
    case "$1" in ''|*[!0-9]*|0|1) return 1 ;; esac
    [ -r "/proc/$1/stat" ] || return 1
    awk '{sub(/^[0-9]+ \(.*\) /, ""); if ($1 != "Z" && $1 != "X") print $20}' "/proc/$1/stat" 2>/dev/null
}
same_process() {
    [ -n "$2" ] || return 1
    current_ticks=$(ticks "$1") || return 1
    [ -n "$current_ticks" ] && [ "$current_ticks" = "$2" ]
}
owner() {
    PID= TICKS= PHASE=
    [ -f "$LOCK/owner" ] && [ ! -L "$LOCK/owner" ] || return 1
    IFS=' ' read -r PID TICKS PHASE < "$LOCK/owner" || return 1
    case "$PID:$TICKS" in *[!0-9:]*|:*) return 1 ;; esac
    same_process "$PID" "$TICKS"
}
save_owner() {
    printf '%s %s %s\n' "$1" "$2" "$3" > "$LOCK/owner.new" &&
        mv -f "$LOCK/owner.new" "$LOCK/owner"
}
log_path() {
    LOG=
    if [ -f "$LOCK/log" ] && [ ! -L "$LOCK/log" ]; then
        IFS= read -r LOG < "$LOCK/log"
    elif [ -f "$LAST" ] && [ ! -L "$LAST" ]; then
        IFS= read -r LOG < "$LAST"
    fi
}
valid_log() {
    case "$LOG" in "$DATA_DIR"/getevent_touch_*.log) ;; *) return 1 ;; esac
    [ -f "$LOG" ] && [ ! -L "$LOG" ]
}
remove_lock() {
    # Remove only files owned by this tool; never recursively delete a directory.
    rm -f "$LOCK/owner" "$LOCK/owner.new" "$LOCK/log" "$LOCK/capabilities" "$LOCK/candidates" \
        "$LOCK/ui" "$LOCK/ui.guard" "$LOCK/ui.ready" "$LOCK/ui.ready.new"
    rmdir "$LOCK" 2>/dev/null
}
terminate() {
    target_pid=$1 target_ticks=$2
    FORCED=0
    same_process "$target_pid" "$target_ticks" || return 0
    kill -TERM "$target_pid" 2>/dev/null || return 1
    tries=0
    while same_process "$target_pid" "$target_ticks" && [ "$tries" -lt 30 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    if same_process "$target_pid" "$target_ticks"; then
        FORCED=1
        kill -KILL "$target_pid" 2>/dev/null || return 1
        tries=0
        while same_process "$target_pid" "$target_ticks" && [ "$tries" -lt 20 ]; do
            sleep 0.1
            tries=$((tries + 1))
        done
    fi
    ! same_process "$target_pid" "$target_ticks"
}
stop_ui() {
    ui_pid= ui_ticks=
    if [ -f "$LOCK/ui" ] && [ ! -L "$LOCK/ui" ]; then
        IFS=' ' read -r ui_pid ui_ticks < "$LOCK/ui"
        if [ "$ui_pid" != "${GETEVENT_CAPTURE_UI_REQUEST:-}" ]; then
            terminate "$ui_pid" "$ui_ticks" || return 1
        fi
    fi
}
ensure_ui() {
    [ -n "${GETEVENT_CAPTURE_UI:-}" ] || return 0
    [ -x "$GETEVENT_CAPTURE_UI" ] || { printf '%s\n' '采集已启动，但悬浮窗程序不可执行。' >&2; return 1; }
    ui_pid= ui_ticks=
    if [ -f "$LOCK/ui" ]; then
        IFS=' ' read -r ui_pid ui_ticks < "$LOCK/ui"
        if same_process "$ui_pid" "$ui_ticks"; then return 0; fi
    fi
    owner && [ "$PHASE" = running ] || return 1
    log_path
    valid_log || return 1
    rm -f "$LOCK/ui.ready" "$LOCK/ui.ready.new"
    nohup "$GETEVENT_CAPTURE_UI" "$LOCK" "${GETEVENT_CAPTURE_SCRIPT:-$0}" "$PID" "$TICKS" "$LOG" \
        < /dev/null >> "$LOG" 2>&1 &
    ui_launched=$!
    ui_launched_ticks=$(ticks "$ui_launched")
    ui_tries=0
    while [ "$ui_tries" -lt 100 ]; do
        if [ -f "$LOCK/ui.ready" ]; then
            IFS= read -r ui_status < "$LOCK/ui.ready"
            case "$ui_status" in ready*) printf '%s\n' '悬浮窗已显示，点击“退出”会停止采集并保存日志。'; return 0 ;;
                error*) printf '悬浮窗启动失败：%s；可使用 stop 停止采集。\n' "$ui_status" >&2; return 1 ;; esac
        fi
        same_process "$ui_launched" "$ui_launched_ticks" || break
        sleep 0.1
        ui_tries=$((ui_tries + 1))
    done
    terminate "$ui_launched" "$ui_launched_ticks"
    printf '%s\n' '悬浮窗未能显示，采集仍在运行；可使用 stop 停止采集。' >&2
    return 1
}
startup_cleanup() {
    if [ "$OWN_LOCK" = 1 ]; then
        if [ -n "$STARTED_PID" ] && [ -n "$STARTED_TICKS" ]; then
            if ! terminate "$STARTED_PID" "$STARTED_TICKS"; then
                release_control
                return
            fi
        fi
        if valid_log; then printf '\n# INCOMPLETE startup_failed\n' >> "$LOG"; fi
        stop_ui
        remove_lock
    fi
    rm -f "$DATA_DIR/.getevent_touch_capture.last.$$"
    release_control
}
release_control() {
    if [ "$OWN_CONTROL" = 1 ]; then
        rm -f "$CONTROL/owner"
        rmdir "$CONTROL" 2>/dev/null
        OWN_CONTROL=0
    fi
}
property() {
    value=$(getprop "$1" 2>/dev/null)
    [ -n "$value" ] || value=unknown
    printf '%s' "$value" | tr '\r\n' '  '
}

# Keep optional diagnostics non-fatal, with explicit errors instead of silently
# treating missing sysfs attributes as zero or an unsupported touchscreen.
detail_command() (
    section=$1
    shift
    printf '# %s_begin\n' "$section"
    "$@" 2>&1
    result=$?
    printf '\n# %s_end exit=%s\n' "$section" "$result"
)
detail_file() (
    printf '# file_begin=%s\n' "$1"
    if [ -r "$1" ]; then
        cat "$1" 2>&1
        result=$?
        printf '\n# file_end exit=%s\n' "$result"
    else
        printf '%s\n' '# file_end unavailable=missing_or_unreadable'
    fi
)
touch_candidates() {
    awk -v include_proxy="${2:-0}" '
function emit() { if (path != "" && x && y && (include_proxy || name != "reide unified touchscreen")) print path "|" name }
/^add device [0-9]+:/ { emit(); path=$NF; name=""; x=0; y=0; next }
/^[[:space:]]*name:/ { name=$0; sub(/^[[:space:]]*name:[[:space:]]*"/, "", name); sub(/"[[:space:]]*$/, "", name) }
/ABS_MT_POSITION_X/ { x=1 }
/ABS_MT_POSITION_Y/ { y=1 }
END { emit() }
' "$1"
}
touch_device_details() (
    node=$1 name=$2 selected=$3
    event_name=${node##*/}
    case "$event_name" in event*) ;; *) return 0 ;; esac
    event_number=${event_name#event}
    case "$event_number" in ''|*[!0-9]*) return 0 ;; esac
    sys_device="$SYS_INPUT_DIR/$event_name/device"
    is_selected=0
    [ "$node" != "$selected" ] || is_selected=1
    printf '# touch_device_begin node=%s name=%s selected=%s\n' "$node" "$name" "$is_selected"
    detail_command getevent_full "$GETEVENT" -ilp "$node"
    detail_command node_permissions ls -lZ "$node"
    detail_command sysfs_device_path readlink -f "$sys_device"
    for attribute in name phys uniq properties uevent modalias \
        id/bustype id/vendor id/product id/version \
        capabilities/ev capabilities/key capabilities/rel capabilities/abs \
        capabilities/msc capabilities/sw capabilities/led capabilities/snd capabilities/ff; do
        detail_file "$sys_device/$attribute"
    done
    # Input devices may sit below the actual bus driver. Record the ancestor
    # chain as evidence; a virtual input node need not have a driver symlink.
    ancestor=$(readlink -f "$sys_device" 2>/dev/null)
    depth=0
    driver_found=0
    while [ -n "$ancestor" ] && [ "$ancestor" != / ] && [ "$depth" -lt 12 ]; do
        printf '# sysfs_ancestor=%s\n' "$ancestor"
        for link in subsystem driver driver/module; do
            if [ -L "$ancestor/$link" ]; then
                printf '# association=%s\n' "$ancestor/$link"
                detail_command association_path readlink -f "$ancestor/$link"
                [ "$link" != driver ] || driver_found=1
            fi
        done
        ancestor=${ancestor%/*}
        depth=$((depth + 1))
    done
    printf '# driver_association_found=%s\n' "$driver_found"
    printf '# touch_device_end node=%s\n' "$node"
)
device_details() (
    capabilities=$1 selected=${2:-} enumeration_status=${3:-0}
    printf '%s\n' '# device_details_begin schema=1'
    printf '# snapshot_time=%s\n' "$(date '+%Y-%m-%d %H:%M:%S %z')"
    printf '# build_fingerprint=%s\n' "$(property ro.build.fingerprint)"
    printf '# enumeration_exit=%s\n' "$enumeration_status"
    detail_command kernel_identity uname -a
    detail_command input_inventory cat "$capabilities"
    detail_file "$PROC_INPUT_DEVICES"
    detail_file /proc/modules
    printf '%s\n' '# touch_candidates_begin include_project_virtual_device=1'
    touch_candidates "$capabilities" 1 | while IFS='|' read -r node name; do
        touch_device_details "$node" "$name" "$selected"
    done
    printf '%s\n' '# touch_candidates_end' '# device_details_end'
)

ACTION=${1:-start}
case "$ACTION" in -h|--help|help) usage; exit 0 ;; start|stop|status|info) ;; *) usage; exit 2 ;; esac
[ "$(id -u)" = 0 ] || fail '请使用 root 权限运行此工具。'
[ -d "$DATA_DIR" ] && [ ! -L "$DATA_DIR" ] || fail "日志目录不可用：$DATA_DIR"
[ ! -L "$LOCK" ] && [ ! -L "$CONTROL" ] && [ ! -L "$LAST" ] || fail '采集状态路径异常：拒绝跟随符号链接。'

if [ "$ACTION" = status ]; then
    [ "$#" -le 1 ] || fail 'status 不接受额外参数。'
    if owner; then
        if [ "$PHASE" = running ]; then printf '正在采集，getevent PID=%s\n' "$PID"
        else printf '采集正在启动，PID=%s\n' "$PID"; fi
    else
        printf '%s\n' '当前没有正在运行的采集。'
        if [ -d "$LOCK" ]; then printf '%s\n' '上次采集进程已退出；请检查日志末尾是否有错误或不完整事件。'; fi
    fi
    log_path
    if valid_log; then printf '日志：%s\n' "$LOG"; fi
    exit 0
fi

# An info snapshot is independent of an active recording: no collector, control
# lock, floating window, last-recording pointer or input state is changed.
if [ "$ACTION" = info ]; then
    [ "$#" -le 1 ] || fail 'info 不接受额外参数。'
    [ -x "$GETEVENT" ] || fail "系统 getevent 不可执行：$GETEVENT"
    for utility in awk getprop; do command -v "$utility" >/dev/null 2>&1 || fail "缺少系统命令：$utility"; done
    INFO_TEMP="$DATA_DIR/.getevent_touch_info.$$"
    mkdir "$INFO_TEMP" || fail '无法创建设备信息临时目录。'
    info_cleanup() { rm -f "$INFO_TEMP/capabilities"; rmdir "$INFO_TEMP" 2>/dev/null; }
    trap info_cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    MODEL=$(property ro.product.model)
    [ "$MODEL" != unknown ] || MODEL=$(property ro.product.vendor.model)
    model_file=$(printf '%s' "$MODEL" | tr -c 'A-Za-z0-9._-' '_' | cut -c 1-48)
    INFO_LOG="$DATA_DIR/getevent_touch_info_${model_file}_$(date '+%Y%m%d_%H%M%S')_$$.log"
    (set -C; : > "$INFO_LOG") 2>/dev/null || fail '无法创建设备信息日志。'
    "$GETEVENT" -lp > "$INFO_TEMP/capabilities" 2>&1
    enumeration_status=$?
    {
        printf '%s\n' '# GETEVENT_TOUCH_CAPTURE schema=2 mode=device_info_read_only'
        printf '# model=%s\n' "$MODEL"
        printf '# android=%s sdk=%s\n' "$(property ro.build.version.release)" "$(property ro.build.version.sdk)"
        device_details "$INFO_TEMP/capabilities" '' "$enumeration_status"
    } >> "$INFO_LOG" 2>&1 || fail "写入设备信息失败：$INFO_LOG"
    printf '设备信息日志：%s\n' "$INFO_LOG"
    [ "$enumeration_status" = 0 ] || fail '输入设备枚举失败，错误已保存在设备信息日志中。'
    exit 0
fi

# Serialize short control operations while leaving the collector independent.
if ! mkdir "$CONTROL" 2>/dev/null; then
    control_pid= control_ticks=
    if [ -f "$CONTROL/owner" ] && [ ! -L "$CONTROL/owner" ]; then
        IFS=' ' read -r control_pid control_ticks < "$CONTROL/owner"
        same_process "$control_pid" "$control_ticks" && fail '另一条采集控制命令正在执行，请稍后重试。'
        rm -f "$CONTROL/owner"
        rmdir "$CONTROL" 2>/dev/null && mkdir "$CONTROL" 2>/dev/null || fail '采集控制状态目录异常。'
    else
        fail '采集控制正在初始化，请稍后重试。'
    fi
fi
OWN_CONTROL=1
trap startup_cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
printf '%s %s\n' "$$" "$(ticks "$$")" > "$CONTROL/owner" || fail '无法保存采集控制状态。'

if [ "$ACTION" = stop ]; then
    [ "$#" -le 1 ] || fail 'stop 不接受额外参数。'
    if owner; then
        [ "$PHASE" = running ] || fail '采集正在启动，请稍后执行 stop。'
        log_path
        # Give the exit button's release frame time to reach the independent getevent reader.
        sleep 0.1
        terminate "$PID" "$TICKS" || fail '采集进程尚未停止，状态文件已保留。'
        if valid_log; then
            if [ "$FORCED" = 1 ]; then printf '\n# INCOMPLETE forced_stop\n' >> "$LOG"; fi
            printf '\n# capture_stop=%s forced=%s\n' "$(date '+%Y-%m-%d %H:%M:%S %z')" "$FORCED" >> "$LOG"
        fi
    else
        log_path
        if [ -d "$LOCK" ] && valid_log; then printf '\n# INCOMPLETE collector_exited_before_stop\n' >> "$LOG"; fi
    fi
    stop_ui || fail '采集已停止，悬浮窗尚未关闭。'
    if [ -d "$LOCK" ]; then remove_lock || fail '采集已停止，但状态目录中有未知文件，请检查。'; fi
    printf '%s\n' '采集已停止。'
    if valid_log; then printf '日志已保留：%s\n' "$LOG"; fi
    exit 0
fi

[ "$#" -le 2 ] || fail '用法：sh getevent_touch_capture.sh start [/dev/input/eventN]'
[ -x "$GETEVENT" ] || fail "系统 getevent 不可执行：$GETEVENT"
for utility in awk nohup getprop; do command -v "$utility" >/dev/null 2>&1 || fail "缺少系统命令：$utility"; done

if ! mkdir "$LOCK" 2>/dev/null; then
    if owner; then
        log_path
        printf '采集已经运行或正在启动，PID=%s\n' "$PID"
        if valid_log; then printf '日志：%s\n' "$LOG"; fi
        release_control
        ensure_ui || exit 1
        exit 0
    fi
    # An owner-less directory can be another concurrent launch in its first moment.
    [ -f "$LOCK/owner" ] || fail '采集状态目录正在初始化或不完整，请先执行 status 检查。'
    log_path
    if valid_log; then printf '\n# INCOMPLETE previous_collector_exited\n' >> "$LOG"; fi
    stop_ui || fail '旧悬浮窗尚未关闭。'
    remove_lock && mkdir "$LOCK" || fail '无法清理上次采集的状态目录。'
fi
OWN_LOCK=1
self_ticks=$(ticks "$$")
[ -n "$self_ticks" ] && save_owner "$$" "$self_ticks" starting || fail '无法保存采集进程身份。'

"$GETEVENT" -lp > "$LOCK/capabilities" 2>&1 || fail '无法枚举输入设备，请检查 root 权限。'
touch_candidates "$LOCK/capabilities" > "$LOCK/candidates" || fail '解析触摸设备失败。'

DEVICE=${2:-}
if [ -z "$DEVICE" ]; then
    count=$(awk 'END {print NR+0}' "$LOCK/candidates")
    [ "$count" -gt 0 ] || fail '未找到可用的多指触摸设备。'
    if [ "$count" -ne 1 ]; then
        printf '%s\n' '发现多个触摸设备，请指定要采集的节点：' >&2
        cat "$LOCK/candidates" >&2
        fail '例如：sh getevent_touch_capture.sh start /dev/input/event2'
    fi
    IFS='|' read -r DEVICE DEVICE_NAME < "$LOCK/candidates"
else
    case "$DEVICE" in "$INPUT_DIR"/event*) ;; *) fail '指定设备必须是输入目录中的 event 节点。' ;; esac
    suffix=${DEVICE##*/event}
    case "$suffix" in ''|*[!0-9]*) fail '输入设备节点名称无效。' ;; esac
    DEVICE_NAME=$(awk -F '|' -v path="$DEVICE" '$1 == path {print $2}' "$LOCK/candidates")
    [ -n "$DEVICE_NAME" ] || fail '指定节点不是已识别的多指触摸设备。'
fi
[ -r "$DEVICE" ] || fail "无法读取触摸设备：$DEVICE"
MODEL=$(property ro.product.model)
[ "$MODEL" != unknown ] || MODEL=$(property ro.product.vendor.model)
model_file=$(printf '%s' "$MODEL" | tr -c 'A-Za-z0-9._-' '_' | cut -c 1-48)
LOG="$DATA_DIR/getevent_touch_${model_file}_$(date '+%Y%m%d_%H%M%S')_$$.log"
(set -C; : > "$LOG") 2>/dev/null || fail '无法创建独立日志文件。'
printf '%s\n' "$LOG" > "$LOCK/log" || fail '无法保存日志位置。'
{
    printf '%s\n' '# GETEVENT_TOUCH_CAPTURE schema=2 mode=standalone_read_only'
    printf '# model=%s\n' "$MODEL"
    printf '# brand=%s\n' "$(property ro.product.brand)"
    printf '# manufacturer=%s\n' "$(property ro.product.manufacturer)"
    printf '# device=%s\n' "$(property ro.product.device)"
    printf '# android=%s sdk=%s\n' "$(property ro.build.version.release)" "$(property ro.build.version.sdk)"
    printf '# kernel=%s\n' "$(uname -r)"
    printf '# capture_start=%s\n' "$(date '+%Y-%m-%d %H:%M:%S %z')"
    printf '# input_device=%s name=%s\n' "$DEVICE" "$DEVICE_NAME"
    printf '# command=getevent -lt %s\n' "$DEVICE"
    printf '%s\n' '# timestamps=CLOCK_MONOTONIC seconds.microseconds' \
        '# raw_events=all events from the selected multitouch device; no sampling or line filter' \
        '# other software holding an exclusive input grab may prevent capture'
    device_details "$LOCK/capabilities" "$DEVICE"
    printf '%s\n' '# capabilities_begin'
    "$GETEVENT" -lp "$DEVICE" || fail '读取触摸设备属性失败。'
    printf '%s\n' '# capabilities_end' '# events_begin'
} >> "$LOG" 2>&1 || fail '写入日志文件头失败。'
if awk '/name:.*reide unified touchscreen/ {found=1} END {exit !found}' "$LOCK/capabilities"; then
    printf '%s\n' '注意：检测到项目虚拟触屏。请先退出项目后重新开始采集，以免真实触屏被独占。'
    printf '%s\n' '# WARNING project_touch_proxy_present; raw source may be exclusively grabbed' >> "$LOG"
fi

# Direct redirection preserves every getevent output line, including vendor events,
# SYN_REPORT, SYN_DROPPED and stderr. No pipe/filter can discard or merge records.
nohup "$GETEVENT" -lt "$DEVICE" < /dev/null >> "$LOG" 2>&1 &
STARTED_PID=$!
STARTED_TICKS=$(ticks "$STARTED_PID")
[ -n "$STARTED_TICKS" ] || fail "getevent 启动失败，请检查：$LOG"
save_owner "$STARTED_PID" "$STARTED_TICKS" running || fail '无法保存 getevent 进程身份。'
sleep 0.2
same_process "$STARTED_PID" "$STARTED_TICKS" || fail "getevent 已提前退出，请检查：$LOG"
printf '%s\n' "$LOG" > "$DATA_DIR/.getevent_touch_capture.last.$$" &&
    mv -f "$DATA_DIR/.getevent_touch_capture.last.$$" "$LAST" || fail '无法保存最近日志位置。'
rm -f "$LOCK/capabilities" "$LOCK/candidates"
OWN_LOCK=0
release_control
trap - EXIT INT TERM HUP
printf '已开始独立采集：%s，设备 %s\n' "$MODEL" "$DEVICE"
printf '日志：%s\n' "$LOG"
printf '%s\n' '现在可以返回桌面进行多指触摸。抬起全部手指后，用本工具 stop 停止采集。'
ensure_ui || exit 1
