// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Context

/** User settings shared by the wizard, activity and service. */
object TryParchSettings {
    private const val PREFS = "tryparch-settings"
    private const val KEY_PERFORMANCE_MODE = "performance_mode"

    /**
     * Performance mode renders Phosh at 75% of panel resolution (56%
     * of the pixels) and lets SurfaceFlinger upscale, and caps frame
     * pacing at 60 fps.  It defaults on while rendering is software
     * (Pixman + wl_shm); turn it off for native-resolution sharpness.
     * Revisit the default when the GPU path lands.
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
}
