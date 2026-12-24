// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.app.ActivityManager
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.StatFs
import android.provider.Settings
import java.io.File

/**
 * Stage-1 device probe for the setup wizard (spec section 8.1):
 * ARM64, Android 11+, kernel version (SECCOMP_IOCTL_NOTIF_ADDFD needs
 * Linux 5.9+; older kernels fall back to the SIGSYS path in parch-shim),
 * RAM, free storage, Vulkan version, SoC and child-process limits.
 *
 * The summary is meant to be pasted into bug reports, so it carries
 * the exact device/kernel/Android identifiers needed to reproduce
 * "session won't start" failures (e.g. Poco X6 Pro / HyperOS).
 */
data class DeviceProbe(
    val abi: String,
    val isArm64: Boolean,
    val sdkInt: Int,
    val androidRelease: String,
    val manufacturer: String,
    val model: String,
    val device: String,
    val socModel: String,
    val hardware: String,
    val kernelVersion: String,
    val kernelMajor: Int,
    val kernelMinor: Int,
    val totalRamBytes: Long,
    val freeStorageBytes: Long,
    val hasVulkan: Boolean,
    val vulkanVersion: String,
    val childProcessRestriction: String,
) {
    /** SECCOMP_IOCTL_NOTIF_ADDFD is available on Linux 5.9+. */
    val supportsSeccompAddFd: Boolean
        get() = kernelMajor > 5 || (kernelMajor == 5 && kernelMinor >= 9)

    val checks: List<Pair<String, Boolean>>
        get() = listOf(
            "Device: $manufacturer $model ($device)" to true,
            "SoC: $socModel (hardware $hardware)" to true,
            "ARM64 (aarch64) CPU: $abi" to isArm64,
            "Android $androidRelease (API $sdkInt)" to (sdkInt >= 30),
            "Linux kernel $kernelVersion" to (kernelMajor >= 5),
            "seccomp ADDFD fast path (kernel 5.9+)" to supportsSeccompAddFd,
            "RAM ${formatGb(totalRamBytes)} (4 GB+ recommended)" to
                (totalRamBytes >= 3_500_000_000L),
            "Free storage ${formatGb(freeStorageBytes)} (4 GB+ needed)" to
                (freeStorageBytes >= 4_000_000_000L),
            "Vulkan $vulkanVersion (Venus/Zink GPU path)" to hasVulkan,
            "Child processes: $childProcessRestriction" to
                !childProcessRestriction.contains("limited to 32"),
        )

    /** Hard requirements only; RAM/Vulkan/ADDFD are warnings, not blockers. */
    val isSupported: Boolean
        get() = isArm64 && sdkInt >= 30 && freeStorageBytes >= 2_000_000_000L

    fun summary(): String = checks.joinToString("\n") { (label, ok) ->
        (if (ok) "✓ " else "✗ ") + label
    }

    companion object {
        fun run(context: Context): DeviceProbe {
            val abi = Build.SUPPORTED_ABIS.firstOrNull() ?: "unknown"
            val kernel = System.getProperty("os.version") ?: "unknown"
            val versionParts = kernel.substringBefore('-').split('.')
            val major = versionParts.getOrNull(0)?.toIntOrNull() ?: 0
            val minor = versionParts.getOrNull(1)?.toIntOrNull() ?: 0

            val activityManager =
                context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
            val memInfo = ActivityManager.MemoryInfo()
            activityManager.getMemoryInfo(memInfo)

            val stat = StatFs(context.filesDir.absolutePath)
            val free = stat.availableBlocksLong * stat.blockSizeLong

            val pm = context.packageManager
            val vulkanFeature = pm.systemAvailableFeatures
                .firstOrNull { it.name == PackageManager.FEATURE_VULKAN_HARDWARE_VERSION }
            // Feature version packs Vulkan as (major<<22)|(minor<<12)|patch.
            val vulkanVersion = if (vulkanFeature != null) {
                val v = vulkanFeature.version
                "${v shr 22}.${(v shr 12) and 0x3FF}.${v and 0xFFF}"
            } else {
                "not reported"
            }
            val hasVulkan = vulkanFeature != null || pm.hasSystemFeature(
                PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL,
                1,
            )

            return DeviceProbe(
                abi = abi,
                isArm64 = abi == "arm64-v8a",
                sdkInt = Build.VERSION.SDK_INT,
                androidRelease = Build.VERSION.RELEASE ?: "?",
                manufacturer = Build.MANUFACTURER ?: "?",
                model = Build.MODEL ?: "?",
                device = Build.DEVICE ?: "?",
                socModel = if (Build.VERSION.SDK_INT >= 31) {
                    Build.SOC_MODEL ?: "unknown"
                } else {
                    "unknown (pre-API 31)"
                },
                hardware = Build.HARDWARE ?: "?",
                kernelVersion = kernel,
                kernelMajor = major,
                kernelMinor = minor,
                totalRamBytes = memInfo.totalMem,
                freeStorageBytes = free,
                hasVulkan = hasVulkan,
                vulkanVersion = vulkanVersion,
                childProcessRestriction = childProcessRestriction(context),
            )
        }

        /**
         * Android 12+ phantom-process monitor kills apps past 32
         * child processes unless the user disabled it. There is no
         * public API for the effective limit; the global setting the
         * ADB command / Developer options toggle flips is the best
         * signal available. -1 = unset (monitor on by default).
         */
        private fun childProcessRestriction(context: Context): String {
            if (Build.VERSION.SDK_INT < 32) return "no phantom-process limit"
            val monitor = try {
                Settings.Global.getInt(
                    context.contentResolver,
                    "settings_enable_monitor_phantom_procs",
                    -1,
                )
            } catch (_: Exception) {
                -1
            }
            val maxPhantom = readProcSys("kernel/sched_child_runs_first")
            return when (monitor) {
                0 -> "phantom monitor disabled (good)"
                1 -> "limited to 32 (phantom monitor ON — disable it, step 2)"
                else -> "limited to 32 unless disabled in Developer " +
                    "options (step 2; state not readable)" +
                    if (maxPhantom != null) " [sched_child_runs_first=$maxPhantom]" else ""
            }
        }

        private fun readProcSys(name: String): String? = try {
            File("/proc/sys/$name").readText().trim().ifEmpty { null }
        } catch (_: Exception) {
            null
        }

        private fun formatGb(bytes: Long): String =
            String.format("%.1f GB", bytes / 1_000_000_000.0)
    }
}
