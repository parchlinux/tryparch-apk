// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.app.ActivityManager
import android.content.Context
import android.os.Build
import android.os.StatFs

/**
 * Stage-1 device probe for the setup wizard (spec section 8.1):
 * ARM64, Android 11+, kernel version (SECCOMP_IOCTL_NOTIF_ADDFD needs
 * Linux 5.9+; older kernels fall back to the SIGSYS path in parch-shim),
 * RAM, free storage and Vulkan presence.
 */
data class DeviceProbe(
    val abi: String,
    val isArm64: Boolean,
    val sdkInt: Int,
    val kernelVersion: String,
    val kernelMajor: Int,
    val kernelMinor: Int,
    val totalRamBytes: Long,
    val freeStorageBytes: Long,
    val hasVulkan: Boolean,
) {
    /** SECCOMP_IOCTL_NOTIF_ADDFD is available on Linux 5.9+. */
    val supportsSeccompAddFd: Boolean
        get() = kernelMajor > 5 || (kernelMajor == 5 && kernelMinor >= 9)

    val checks: List<Pair<String, Boolean>>
        get() = listOf(
            "ARM64 (aarch64) CPU: $abi" to isArm64,
            "Android 11+ (API $sdkInt)" to (sdkInt >= 30),
            "Linux kernel $kernelVersion" to (kernelMajor >= 5),
            "seccomp ADDFD fast path (kernel 5.9+)" to supportsSeccompAddFd,
            "RAM ${formatGb(totalRamBytes)} (4 GB+ recommended)" to
                (totalRamBytes >= 3_500_000_000L),
            "Free storage ${formatGb(freeStorageBytes)} (4 GB+ needed)" to
                (freeStorageBytes >= 4_000_000_000L),
            "Vulkan support (GPU accel is v0.2; pixman fallback works without)" to hasVulkan,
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
            val hasVulkan = pm.hasSystemFeature(
                "android.hardware.vulkan.level",
                1,
            ) || pm.hasSystemFeature("android.hardware.vulkan.version", 0x401000)

            return DeviceProbe(
                abi = abi,
                isArm64 = abi == "arm64-v8a",
                sdkInt = Build.VERSION.SDK_INT,
                kernelVersion = kernel,
                kernelMajor = major,
                kernelMinor = minor,
                totalRamBytes = memInfo.totalMem,
                freeStorageBytes = free,
                hasVulkan = hasVulkan,
            )
        }

        private fun formatGb(bytes: Long): String =
            String.format("%.1f GB", bytes / 1_000_000_000.0)
    }
}
