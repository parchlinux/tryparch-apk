// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import android.os.PowerManager
import android.util.Log
import java.io.File

/**
 * Foreground service owning the native Wayland host and the parch-shim
 * session process (spec section 8.1, stages 4-5).
 *
 * Backgrounding the APK pauses frame presentation (MainActivity detaches
 * its surface) while this service keeps Phosh alive. Shut down sends
 * SIGTERM to the session process group via JNI and escalates to SIGKILL
 * after a grace period, then stops the Wayland host.
 */
class TryParchService : Service() {

    private var wakeLock: PowerManager.WakeLock? = null
    private var width = 1080
    private var height = 2400
    private var scale = 2
    private var topInsetPx = 0
    private var performanceMode = true
    private var refreshRateHz = 60
    private var running = false
    private var audioBridge: AudioBridge? = null
    private var sharedSyncThread: Thread? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        val manager = getSystemService(NotificationManager::class.java)
        manager.createNotificationChannel(
            NotificationChannel(
                CHANNEL_ID,
                getString(R.string.notification_channel_name),
                NotificationManager.IMPORTANCE_LOW,
            ),
        )
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        // Must call startForeground promptly after startForegroundService.
        startForeground(NOTIFICATION_ID, buildNotification(getString(R.string.notification_starting)))

        when (intent?.action) {
            ACTION_STOP -> {
                shutdown()
                return START_NOT_STICKY
            }
            ACTION_RESTART -> {
                readExtras(intent)
                stopAudioAndSharedSync()
                MainActivity.nativeStopSession()
                MainActivity.nativeStop()
                running = false
                startSession()
            }
            ACTION_TOGGLE_PERFORMANCE -> {
                performanceMode = !TryParchSettings.isPerformanceMode(this)
                TryParchSettings.setPerformanceMode(this, performanceMode)
                Log.i(TAG, "performance mode -> $performanceMode; restarting")
                if (running) {
                    stopAudioAndSharedSync()
                    MainActivity.nativeStopSession()
                    MainActivity.nativeStop()
                    running = false
                    startSession()
                } else {
                    updateNotification(getString(R.string.notification_text))
                }
            }
            else -> { // ACTION_START or system restart with null intent
                if (intent != null) readExtras(intent)
                if (!running) startSession()
            }
        }
        return START_STICKY
    }

    override fun onDestroy() {
        shutdown()
        super.onDestroy()
    }

    private fun readExtras(intent: Intent) {
        width = intent.getIntExtra(EXTRA_WIDTH, width)
        height = intent.getIntExtra(EXTRA_HEIGHT, height)
        scale = intent.getIntExtra(EXTRA_SCALE, scale)
        topInsetPx = intent.getIntExtra(EXTRA_TOP_INSET_PX, topInsetPx)
        performanceMode = intent.getBooleanExtra(
            EXTRA_PERFORMANCE_MODE,
            TryParchSettings.isPerformanceMode(this),
        )
        refreshRateHz = intent.getIntExtra(EXTRA_REFRESH_RATE_HZ, refreshRateHz)
    }

    private fun startSession() {
        if (!RootfsManager.isInstalled(this)) {
            Log.e(TAG, "rootfs not installed; refusing to start session")
            updateNotification(getString(R.string.notification_rootfs_missing))
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
            return
        }
        val runtimeDir: File = RootfsManager.ensureRuntimeDir(this)
        val rootfsDir: File = RootfsManager.rootfsDir(this)
        val shimPath = RootfsManager.shimPath(this)
        if (!File(shimPath).exists()) {
            Log.e(TAG, "parch-shim not found at $shimPath")
            updateNotification(getString(R.string.notification_shim_missing))
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
            return
        }

        // Renderer choice for the guest: session-init reads
        // $TRYPARCH_RUNTIME_DIR/renderer-mode and skips Venus/Zink
        // when it says "software" (JNI still starts the Venus host;
        // the guest just ignores its socket). Must be written before
        // the shim spawns the session.
        TryParchSettings.writeRendererModeFile(this, runtimeDir)
        syncBundledGuestScripts(rootfsDir)
        Log.i(
            TAG,
            "renderer mode: " +
                if (TryParchSettings.isGpuAcceleration(this)) {
                    "gpu (Venus/Zink)"
                } else {
                    "software (Pixman, user-selected)"
                },
        )

        acquireWakeLock()
        // Native side: binds the Wayland host socket in runtimeDir, then
        // fork/execs: libparch-shim.so --rootfs files/r --runtime-dir
        // files/run --preload /usr/lib/parch/libparch_exec_preload.so --
        // /usr/local/bin/parch-session-init   (see jni_bridge.cpp)
        val ok = MainActivity.nativeStart(
            runtimeDir.absolutePath,
            rootfsDir.absolutePath,
            shimPath,
            width,
            height,
            scale,
            topInsetPx,
            performanceMode,
            refreshRateHz,
        )
        running = ok
        if (ok) {
            // PipeWire -> AAudio bridge; guest forwarder connects to
            // files/run/audio.sock once PipeWire is up.
            audioBridge = AudioBridge(this, runtimeDir).also { it.start() }
            startSharedSync()
            Log.i(TAG, "session started, shim pid=${MainActivity.nativeSessionPid()}")
            updateNotification(getString(R.string.notification_text))
        } else {
            Log.e(TAG, "nativeStart failed")
            updateNotification(getString(R.string.notification_native_failed))
            releaseWakeLock()
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelf()
        }
    }

    /**
     * The session scripts ship inside the rootfs, but an already
     * installed rootfs would otherwise keep an old parch-session-init
     * until the user reinstalls ~850 MB. The APK bundles the current
     * scripts as assets and syncs them into the rootfs before start
     * (only when content differs).
     */
    private fun syncBundledGuestScripts(rootfsDir: File) {
        for (name in listOf("parch-session-init", "parch-audio-forwarder")) {
            try {
                val bundled = assets.open(name).use { it.readBytes() }
                val target = File(rootfsDir, "usr/local/bin/$name")
                val current =
                    if (target.isFile) target.readBytes() else ByteArray(0)
                if (!bundled.contentEquals(current)) {
                    target.parentFile?.mkdirs()
                    target.writeBytes(bundled)
                    Log.i(TAG, "updated guest script $name in installed rootfs")
                }
                target.setExecutable(true, false)
            } catch (e: Exception) {
                Log.w(TAG, "could not sync guest script $name: ${e.message}")
            }
        }
    }

    /** Mirror the SAF shared folder into files/shared every minute. */
    private fun startSharedSync() {
        SharedFolderManager.sharedDir(this)
        if (SharedFolderManager.treeUri(this) == null) return
        sharedSyncThread?.interrupt()
        sharedSyncThread = Thread({
            while (!Thread.currentThread().isInterrupted) {
                try {
                    SharedFolderManager.sync(this)
                } catch (e: Exception) {
                    Log.w(TAG, "shared folder sync failed: ${e.message}")
                }
                try {
                    Thread.sleep(60_000)
                } catch (_: InterruptedException) {
                    break
                }
            }
        }, "tryparch-shared-sync").apply { isDaemon = true; start() }
    }

    private fun stopAudioAndSharedSync() {
        sharedSyncThread?.interrupt()
        sharedSyncThread = null
        audioBridge?.stop()
        audioBridge = null
    }

    private fun shutdown() {
        stopAudioAndSharedSync()
        if (running) {
            MainActivity.nativeStopSession()
            MainActivity.nativeStop()
            running = false
        }
        releaseWakeLock()
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    private fun acquireWakeLock() {
        if (wakeLock?.isHeld == true) return
        val power = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = power.newWakeLock(
            PowerManager.PARTIAL_WAKE_LOCK,
            "tryparch:session",
        ).apply {
            setReferenceCounted(false)
            acquire()
        }
    }

    private fun releaseWakeLock() {
        wakeLock?.let { if (it.isHeld) it.release() }
        wakeLock = null
    }

    private fun buildNotification(text: String): Notification {
        val openIntent = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val restartIntent = PendingIntent.getService(
            this,
            1,
            Intent(this, TryParchService::class.java).setAction(ACTION_RESTART),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val stopIntent = PendingIntent.getService(
            this,
            2,
            Intent(this, TryParchService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val togglePerformanceIntent = PendingIntent.getService(
            this,
            3,
            Intent(this, TryParchService::class.java)
                .setAction(ACTION_TOGGLE_PERFORMANCE),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val settingsIntent = PendingIntent.getActivity(
            this,
            4,
            Intent(this, SettingsActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle(getString(R.string.notification_title))
            .setContentText(text)
            .setSmallIcon(android.R.drawable.stat_sys_download_done)
            .setContentIntent(openIntent)
            .setOngoing(true)
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_media_play,
                    getString(R.string.action_restart),
                    restartIntent,
                ).build(),
            )
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_media_play,
                    getString(R.string.action_shutdown),
                    stopIntent,
                ).build(),
            )
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_menu_manage,
                    getString(R.string.action_settings),
                    settingsIntent,
                ).build(),
            )
            .addAction(
                Notification.Action.Builder(
                    android.R.drawable.ic_media_play,
                    getString(
                        if (TryParchSettings.isPerformanceMode(this)) {
                            R.string.notification_perf_native
                        } else {
                            R.string.notification_perf_faster
                        },
                    ),
                    togglePerformanceIntent,
                ).build(),
            )
            .build()
    }

    private fun updateNotification(text: String) {
        val manager = getSystemService(NotificationManager::class.java)
        manager.notify(NOTIFICATION_ID, buildNotification(text))
    }

    companion object {
        private const val TAG = "tryparch-service"
        private const val CHANNEL_ID = "parch-session"
        private const val NOTIFICATION_ID = 1

        const val ACTION_START = "com.parchlinux.tryparch.action.START"
        const val ACTION_RESTART = "com.parchlinux.tryparch.action.RESTART"
        const val ACTION_STOP = "com.parchlinux.tryparch.action.STOP"
        const val ACTION_TOGGLE_PERFORMANCE =
            "com.parchlinux.tryparch.action.TOGGLE_PERFORMANCE"

        const val EXTRA_WIDTH = "width"
        const val EXTRA_HEIGHT = "height"
        const val EXTRA_SCALE = "scale"
        const val EXTRA_TOP_INSET_PX = "topInsetPx"
        const val EXTRA_PERFORMANCE_MODE = "performanceMode"
        const val EXTRA_REFRESH_RATE_HZ = "refreshRateHz"
    }
}
