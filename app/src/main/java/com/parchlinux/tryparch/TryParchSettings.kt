// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Context
import java.io.File

/** User settings shared by the wizard, activity and service. */
object TryParchSettings {
    private const val PREFS = "tryparch-settings"
    private const val KEY_PERFORMANCE_MODE = "performance_mode"
    private const val KEY_GPU_ACCELERATION = "gpu_acceleration"

    /** Flag file the service writes into files/run for the guest. */
    const val RENDERER_MODE_FILE = "renderer-mode"
    const val RENDERER_GPU = "gpu"
    const val RENDERER_SOFTWARE = "software"

    /**
     * Performance mode renders Phosh at 75% of panel resolution (56%
     * of the pixels) and lets SurfaceFlinger upscale, and caps frame
     * pacing at 60 fps. It defaults on; turn it off for
     * native-resolution sharpness.
     */
    fun isPerformanceMode(context: Context): Boolean =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getBoolean(KEY_PERFORMANCE_MODE, true)

    fun setPerformanceMode(context: Context, enabled: Boolean) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(KEY_PERFORMANCE_MODE, enabled)
            .apply()
    }

    /**
     * GPU acceleration: guest Mesa Zink over Venus to the APK's
     * virglrenderer host (the phone GPU). Default on. Turning it off
     * forces Pixman software rendering in the guest — the escape
     * hatch when a device's Vulkan driver (e.g. some Mali builds)
     * makes phoc fail to start through Venus/Zink.
     *
     * Plumbing: MainActivity/JNI always start the Venus host when
     * packaged; TryParchService records the choice in
     * files/run/renderer-mode and parch-session-init reads it via
     * $TRYPARCH_RUNTIME_DIR/renderer-mode, skipping the Venus branch
     * when it says "software" even if venus.sock exists.
     */
    fun isGpuAcceleration(context: Context): Boolean =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getBoolean(KEY_GPU_ACCELERATION, true)

    fun setGpuAcceleration(context: Context, enabled: Boolean) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit()
            .putBoolean(KEY_GPU_ACCELERATION, enabled)
            .apply()
    }

    /** Write files/run/renderer-mode for parch-session-init. */
    fun writeRendererModeFile(context: Context, runtimeDir: File) {
        val mode = if (isGpuAcceleration(context)) {
            RENDERER_GPU
        } else {
            RENDERER_SOFTWARE
        }
        try {
            runtimeDir.mkdirs()
            File(runtimeDir, RENDERER_MODE_FILE).writeText(mode + "\n")
        } catch (_: Exception) {
            // Missing flag file means "gpu" in session-init (default).
        }
    }
}
