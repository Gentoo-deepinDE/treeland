#!/usr/bin/env sh

# Treeland selects Vulkan/GLES2/Pixman itself, based on the GPU that the
# compositor actually runs on. Do not override WLR_RENDERER here; users can
# still export it manually for troubleshooting, and the compositor reports
# both the selected backend and the user override to journald.
#
# Keep a small subprocess preflight for the historical VirtualBox/no-3D EGL
# crash. eglInitialize() can abort the process instead of returning an error,
# so the real compositor must not be the first process to try it when no
# explicit backend was requested.
script_path=$(realpath "$(dirname "$0")")
cmd="$script_path/treeland"

# Wait briefly for a render-capable DRM card with a connected display.
# On hybrid GPU systems DDM can start Treeland while the iGPU driver (xe)
# is still probing: only the secondary GPU or simpledrm is registered then,
# so OpenGL initialization fails and Treeland falls back to pixman, which
# cannot import the iGPU's buffers once it appears.  The short bounded wait
# keeps cold boot on the GPU that actually drives the panel.
wait_for_display_gpu() {
    gpu_wait_ticks=0
    while [ "$gpu_wait_ticks" -lt 50 ]; do
        for gpu_status in /sys/class/drm/card*-*/status; do
            [ -r "$gpu_status" ] || continue
            [ "$(cat "$gpu_status" 2>/dev/null)" = "connected" ] || continue
            gpu_card=${gpu_status#/sys/class/drm/}
            gpu_card=${gpu_card%%-*}
            gpu_card_dev=$(readlink -f "/sys/class/drm/$gpu_card/device" 2>/dev/null) || continue
            for gpu_node in /sys/class/drm/renderD*; do
                [ -e "$gpu_node/device" ] || continue
                gpu_node_dev=$(readlink -f "$gpu_node/device" 2>/dev/null) || continue
                if [ -n "$gpu_card_dev" ] && [ "$gpu_card_dev" = "$gpu_node_dev" ]; then
                    return 0
                fi
            done
        done
        sleep 0.2
        gpu_wait_ticks=$((gpu_wait_ticks + 1))
    done
    echo "Treeland: no render-capable display GPU after 10s, starting anyway" >&2
    return 0
}

wait_for_display_gpu

if [ -z "${WLR_RENDERER:-}" ] && [ -z "${QSG_RHI_BACKEND:-}" ] && [ -z "${QT_QUICK_BACKEND:-}" ]; then
    output=$("$cmd" --try-exec "$@" 2>&1)
    status=$?
    if [ "$status" -ne 0 ] && echo "$output" | grep -q "failed to create dri2 screen"; then
        echo "Treeland failed to initialize EGL, falling back to the pixman renderer." >&2
        export WLR_RENDERER=pixman
    fi
fi

# Use exec to replace the current process instead of creating a subprocess.
# This ensures treeland directly replaces the treeland.sh process, avoiding
# dual processes.
exec "$cmd" "$@"
