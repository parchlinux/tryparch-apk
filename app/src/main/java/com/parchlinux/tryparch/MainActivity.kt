// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.Choreographer
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.Gravity
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.app.ActivityCompat
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import com.google.android.material.button.MaterialButton
import com.google.android.material.progressindicator.LinearProgressIndicator
import java.io.File
import kotlin.math.roundToInt

/**
 * Full-screen host for the nested phoc compositor (spec sections 4-5).
 *
 * Owns only the Android surface + input forwarding. The Wayland host and
 * the parch-shim session process are owned by [TryParchService] so the
 * Phosh session survives this activity being backgrounded.
 *
 * All `external fun`s below are implemented in
 * app/src/main/cpp/jni_bridge.cpp; keep the two in sync.
 */
class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    private lateinit var surfaceView: SurfaceView
    private var topInsetPx: Int = 0
    private var serviceStarted = false
    private var vsyncRunning = false

    // Boot/status overlay: shown until the first frame is presented,
    // and again as an error panel (with session.log tail) if the
    // session dies or produces no frame. Without this a failed start
    // is an eternal black screen with no diagnostics.
    private lateinit var overlay: LinearLayout
    private lateinit var overlayTitle: TextView
    private lateinit var overlayStatus: TextView
    private lateinit var overlayProgress: LinearProgressIndicator
    private lateinit var overlayLogScroll: ScrollView
    private lateinit var overlayLog: TextView
    private lateinit var overlayButtons: LinearLayout
    private val bootHandler = Handler(Looper.getMainLooper())
    private var bootStartedAtMs = 0L
    private var bootFrameBaseline = 0L
    private var bootSawSessionPid = false
    private var bootPolling = false
    private var lastWidth = 0
    private var lastHeight = 0
    private var lastScale = 1
    private var lastPerformanceMode = true
    private var lastRefreshRateHz = 60

    // Feeds display vsync into the native host so frame callbacks
    // (phoc's cue to draw the next frame) align with the panel
    // refresh instead of firing immediately on every commit.
    private val vsyncCallback = object : Choreographer.FrameCallback {
        override fun doFrame(frameTimeNanos: Long) {
            if (!vsyncRunning) return
            nativeVsync(frameTimeNanos)
            Choreographer.getInstance().postFrameCallback(this)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        if (!RootfsManager.isInstalled(this)) {
            startActivity(Intent(this, SetupWizardActivity::class.java))
            finish()
            return
        }

        // Edge-to-edge: Phosh draws its own top bar; we only report the
        // camera-cutout inset so it can pad for punch-hole displays.
        WindowCompat.setDecorFitsSystemWindows(window, false)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        surfaceView = SurfaceView(this)
        val root = FrameLayout(this)
        root.addView(
            surfaceView,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        overlay = buildBootOverlay()
        root.addView(
            overlay,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        setContentView(root)
        surfaceView.holder.addCallback(this)
        surfaceView.isFocusable = true
        surfaceView.isFocusableInTouchMode = true
        surfaceView.requestFocus()

        ViewCompat.setOnApplyWindowInsetsListener(surfaceView) { _, insets ->
            val cutoutTop = insets
                .getInsets(WindowInsetsCompat.Type.displayCutout()).top
            val statusTop = insets
                .getInsets(WindowInsetsCompat.Type.statusBars()).top
            topInsetPx = maxOf(cutoutTop, statusTop)
            nativeSetTopInset(topInsetPx)
            insets
        }

        surfaceView.setOnTouchListener { _, event -> forwardTouch(event) }

        requestNotificationPermissionIfNeeded()
        startClipboardSync()
    }

    private var clipboardManager: ClipboardManager? = null
    private val clipboardListener =
        ClipboardManager.OnPrimaryClipChangedListener {
            if (suppressClipboardEcho) return@OnPrimaryClipChangedListener
            val text = clipboardManager?.primaryClip
                ?.takeIf { it.itemCount > 0 }
                ?.getItemAt(0)?.coerceToText(this)?.toString()
            if (!text.isNullOrEmpty()) nativeSetClipboard(text)
        }

    private fun startClipboardSync() {
        clipboardManager =
            getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        clipboardManager?.addPrimaryClipChangedListener(clipboardListener)
        instance = this
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        // Real size arrives in surfaceChanged.
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        val scale = resources.displayMetrics.density.roundToInt().coerceIn(1, 4)
        val performanceMode = TryParchSettings.isPerformanceMode(this)
        val refreshRateHz = displayRefreshRateHz()
        lastWidth = width
        lastHeight = height
        lastScale = scale
        lastPerformanceMode = performanceMode
        lastRefreshRateHz = refreshRateHz
        ensureServiceStarted(width, height, scale, performanceMode, refreshRateHz)
        startBootPolling()
        nativeSetSurface(
            holder.surface, width, height, scale, performanceMode, refreshRateHz,
        )
        startVsync()
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        stopVsync()
        // Detach the window; the session keeps running in the service.
        nativeSetSurface(null, 0, 0, 1, TryParchSettings.isPerformanceMode(this), 60)
    }

    private fun displayRefreshRateHz(): Int =
        display?.refreshRate?.roundToInt()?.coerceIn(30, 240) ?: 60

    private fun startVsync() {
        if (vsyncRunning) return
        vsyncRunning = true
        Choreographer.getInstance().postFrameCallback(vsyncCallback)
    }

    private fun stopVsync() {
        vsyncRunning = false
        Choreographer.getInstance().removeFrameCallback(vsyncCallback)
    }

    override fun onDestroy() {
        stopBootPolling()
        clipboardManager?.removePrimaryClipChangedListener(clipboardListener)
        if (instance === this) instance = null
        stopVsync()
        if (::surfaceView.isInitialized) {
            surfaceView.holder.removeCallback(this)
        }
        super.onDestroy()
    }


    // ------------------------------------------------------------------
    // Boot/status overlay
    // ------------------------------------------------------------------

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density).toInt()

    private fun buildBootOverlay(): LinearLayout {
        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(28), dp(28), dp(28), dp(28))
            setBackgroundColor(Color.argb(242, 18, 18, 20))
            isClickable = true // swallow touches meant for Phosh
        }
        overlayTitle = TextView(this).apply {
            text = "Starting Parch…"
            textSize = 26f
            setTypeface(typeface, Typeface.BOLD)
            setTextColor(Color.WHITE)
        }
        column.addView(overlayTitle)
        overlayStatus = TextView(this).apply {
            text = "Starting session…"
            textSize = 16f
            setTextColor(Color.argb(255, 200, 200, 205))
            setPadding(0, dp(12), 0, dp(16))
        }
        column.addView(overlayStatus)
        overlayProgress = LinearProgressIndicator(this).apply {
            isIndeterminate = true
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(6),
            )
        }
        column.addView(overlayProgress)
        overlayLog = TextView(this).apply {
            textSize = 12f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.argb(255, 170, 220, 170))
            setPadding(dp(12), dp(12), dp(12), dp(12))
        }
        overlayLogScroll = ScrollView(this).apply {
            visibility = View.GONE
            setBackgroundColor(Color.argb(255, 8, 8, 10))
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(280),
            ).apply { topMargin = dp(16) }
            addView(overlayLog)
        }
        column.addView(overlayLogScroll)
        overlayButtons = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        overlayButtons.addView(overlayButton("Copy log") { copySessionLog() })
        overlayButtons.addView(overlayButton("Restart session") { restartSession() })
        overlayButtons.addView(overlayButton("Back to setup") { backToSetup() })
        column.addView(overlayButtons)
        return column
    }

    private fun overlayButton(label: String, onClick: () -> Unit): MaterialButton =
        MaterialButton(this).apply {
            text = label
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(12) }
            setOnClickListener { onClick() }
        }

    private fun startBootPolling() {
        if (!::overlay.isInitialized) return
        bootStartedAtMs = System.currentTimeMillis()
        bootFrameBaseline = nativeFramesPosted()
        bootSawSessionPid = false
        overlay.visibility = View.VISIBLE
        overlayTitle.text = "Starting Parch…"
        overlayStatus.text = "Starting session…"
        overlayProgress.visibility = View.VISIBLE
        overlayLogScroll.visibility = View.GONE
        overlayButtons.visibility = View.GONE
        if (!bootPolling) {
            bootPolling = true
            bootHandler.post(bootPollRunnable)
        }
    }

    private fun stopBootPolling() {
        bootPolling = false
        bootHandler.removeCallbacks(bootPollRunnable)
    }

    private val bootPollRunnable = object : Runnable {
        override fun run() {
            if (!bootPolling) return
            if (pollBootState()) {
                bootHandler.postDelayed(this, BOOT_POLL_MS)
            } else {
                bootPolling = false
            }
        }
    }

    /** Returns true while polling should continue. */
    private fun pollBootState(): Boolean {
        if (nativeFramesPosted() > bootFrameBaseline) {
            overlay.visibility = View.GONE
            return false
        }
        val elapsedMs = System.currentTimeMillis() - bootStartedAtMs
        val pid = nativeSessionPid()
        if (pid > 0) bootSawSessionPid = true
        val sessionExited = pid <= 0 && (bootSawSessionPid || elapsedMs > 3_000)
        when {
            sessionExited -> showBootError(
                "The Parch session exited before drawing anything" +
                    exitStatusSuffix() +
                    ". The end of the session log is below — copy it " +
                    "and share it if you report this.",
            )
            elapsedMs > BOOT_TIMEOUT_MS -> showBootError(
                "No picture from Phosh after ${BOOT_TIMEOUT_MS / 1000}s. " +
                    "The session may still come up (this panel hides " +
                    "itself if a frame arrives), or it may be stuck. " +
                    "The end of the session log is below.",
            )
            pid > 0 -> overlayStatus.text =
                "Session running (pid $pid), waiting for Phosh's " +
                    "first frame… ${elapsedMs / 1000}s"
            else -> overlayStatus.text = "Starting session… ${elapsedMs / 1000}s"
        }
        return true
    }

    private fun exitStatusSuffix(): String {
        val status = nativeSessionExitStatus()
        if (status < 0) return ""
        // waitpid status: low 7 bits = signal, next byte = exit code.
        val signal = status and 0x7f
        return if (signal != 0) {
            " (killed by signal $signal)"
        } else {
            " (exit code ${(status shr 8) and 0xff})"
        }
    }

    private fun showBootError(message: String) {
        overlay.visibility = View.VISIBLE
        overlayTitle.text = "Parch didn't start"
        overlayStatus.text = message
        overlayProgress.visibility = View.GONE
        overlayLog.text = sessionLogTail()
        overlayLogScroll.visibility = View.VISIBLE
        overlayButtons.visibility = View.VISIBLE
        overlayLogScroll.post {
            overlayLogScroll.fullScroll(View.FOCUS_DOWN)
        }
    }

    private fun sessionLogFile(): File =
        File(RootfsManager.runtimeDir(this), "session.log")

    private fun sessionLogTail(maxBytes: Int = 64 * 1024): String {
        val file = sessionLogFile()
        if (!file.isFile) {
            return "(no session log at ${file.absolutePath} — the " +
                "session process never started)"
        }
        return try {
            val length = file.length()
            val skip = (length - maxBytes).coerceAtLeast(0)
            file.inputStream().use { input ->
                input.skip(skip)
                val text = input.readBytes().toString(Charsets.UTF_8)
                if (skip > 0) "…(truncated)…\n$text" else text
            }.ifBlank { "(session log is empty)" }
        } catch (e: Exception) {
            "(could not read session log: ${e.message})"
        }
    }

    private fun copySessionLog() {
        val manager =
            getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        manager.setPrimaryClip(
            ClipData.newPlainText("tryparch session log", sessionLogTail()),
        )
        Toast.makeText(this, "Session log copied", Toast.LENGTH_LONG).show()
    }

    private fun restartSession() {
        val intent = Intent(this, TryParchService::class.java).apply {
            action = TryParchService.ACTION_RESTART
            putExtra(TryParchService.EXTRA_WIDTH, lastWidth)
            putExtra(TryParchService.EXTRA_HEIGHT, lastHeight)
            putExtra(TryParchService.EXTRA_SCALE, lastScale)
            putExtra(TryParchService.EXTRA_TOP_INSET_PX, topInsetPx)
            putExtra(TryParchService.EXTRA_PERFORMANCE_MODE, lastPerformanceMode)
            putExtra(TryParchService.EXTRA_REFRESH_RATE_HZ, lastRefreshRateHz)
        }
        ContextCompat.startForegroundService(this, intent)
        serviceStarted = true
        // Let the old session actually die before capturing the frame
        // baseline, or its last posted frame would hide the overlay
        // for the new session.
        stopBootPolling()
        overlay.visibility = View.VISIBLE
        overlayTitle.text = "Restarting Parch…"
        overlayStatus.text = "Stopping old session…"
        overlayProgress.visibility = View.VISIBLE
        overlayLogScroll.visibility = View.GONE
        overlayButtons.visibility = View.GONE
        bootHandler.postDelayed({ startBootPolling() }, 2_000)
    }

    private fun backToSetup() {
        val intent = Intent(this, TryParchService::class.java).apply {
            action = TryParchService.ACTION_STOP
        }
        ContextCompat.startForegroundService(this, intent)
        startActivity(Intent(this, SetupWizardActivity::class.java))
        finish()
    }

    private fun ensureServiceStarted(
        width: Int,
        height: Int,
        scale: Int,
        performanceMode: Boolean,
        refreshRateHz: Int,
    ) {
        if (serviceStarted) return
        serviceStarted = true
        val intent = Intent(this, TryParchService::class.java).apply {
            action = TryParchService.ACTION_START
            putExtra(TryParchService.EXTRA_WIDTH, width)
            putExtra(TryParchService.EXTRA_HEIGHT, height)
            putExtra(TryParchService.EXTRA_SCALE, scale)
            putExtra(TryParchService.EXTRA_TOP_INSET_PX, topInsetPx)
            putExtra(TryParchService.EXTRA_PERFORMANCE_MODE, performanceMode)
            putExtra(TryParchService.EXTRA_REFRESH_RATE_HZ, refreshRateHz)
        }
        ContextCompat.startForegroundService(this, intent)
    }

    private fun requestNotificationPermissionIfNeeded() {
        if (Build.VERSION.SDK_INT >= 33 &&
            ContextCompat.checkSelfPermission(
                this,
                android.Manifest.permission.POST_NOTIFICATIONS,
            ) != PackageManager.PERMISSION_GRANTED
        ) {
            ActivityCompat.requestPermissions(
                this,
                arrayOf(android.Manifest.permission.POST_NOTIFICATIONS),
                REQUEST_POST_NOTIFICATIONS,
            )
        }
    }

    /**
     * Forward every pointer, not just the primary one: Phosh gestures and
     * squeekboard need true multi-touch (spec section 5, step 2).
     * Actions: 0=down, 1=motion, 2=up, 3=cancel (see wayland_host.h).
     */
    private fun forwardTouch(event: MotionEvent): Boolean {
        val timeMs = event.eventTime
        val index = event.actionIndex
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN ->
                nativeDispatchTouch(
                    0, event.getPointerId(index),
                    event.getX(index), event.getY(index), timeMs,
                )
            MotionEvent.ACTION_MOVE ->
                for (p in 0 until event.pointerCount) {
                    nativeDispatchTouch(
                        1, event.getPointerId(p),
                        event.getX(p), event.getY(p), timeMs,
                    )
                }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP ->
                nativeDispatchTouch(
                    2, event.getPointerId(index),
                    event.getX(index), event.getY(index), timeMs,
                )
            MotionEvent.ACTION_CANCEL ->
                for (p in 0 until event.pointerCount) {
                    nativeDispatchTouch(
                        3, event.getPointerId(p),
                        event.getX(p), event.getY(p), timeMs,
                    )
                }
            else -> return false
        }
        return true
    }

    /**
     * External USB/Bluetooth mouse and stylus hover: pointer motion,
     * buttons and scroll wheel forwarded as wl_pointer events.
     * Touch already covers stylus contact via forwardTouch.
     */
    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        val source = event.source
        val isPointer = source and InputDevice.SOURCE_MOUSE ==
            InputDevice.SOURCE_MOUSE ||
            source and InputDevice.SOURCE_STYLUS == InputDevice.SOURCE_STYLUS
        if (!isPointer) return super.onGenericMotionEvent(event)
        when (event.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_MOVE ->
                nativeDispatchPointer(
                    event.x, event.y, 0, false, event.eventTime,
                )
            MotionEvent.ACTION_BUTTON_PRESS,
            MotionEvent.ACTION_BUTTON_RELEASE -> {
                val pressed =
                    event.actionMasked == MotionEvent.ACTION_BUTTON_PRESS
                // actionButton names the button that changed; on
                // release, buttonState has already cleared it.
                val changed = event.actionButton
                val button = when {
                    changed == MotionEvent.BUTTON_SECONDARY -> 0x111 // BTN_RIGHT
                    changed == MotionEvent.BUTTON_TERTIARY -> 0x112 // BTN_MIDDLE
                    else -> 0x110 // BTN_LEFT
                }
                nativeDispatchPointer(
                    event.x, event.y, button, pressed, event.eventTime,
                )
            }
            MotionEvent.ACTION_SCROLL -> {
                val vertical =
                    -event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 15f
                val horizontal =
                    -event.getAxisValue(MotionEvent.AXIS_HSCROLL) * 15f
                nativeDispatchScroll(horizontal, vertical, event.eventTime)
            }
            else -> return super.onGenericMotionEvent(event)
        }
        return true
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val linuxCode = androidToLinuxKeyCode(event.keyCode)
        if (linuxCode != 0) {
            when (event.action) {
                KeyEvent.ACTION_DOWN ->
                    nativeDispatchKey(linuxCode, true, event.eventTime)
                KeyEvent.ACTION_UP ->
                    nativeDispatchKey(linuxCode, false, event.eventTime)
                else -> return super.dispatchKeyEvent(event)
            }
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    companion object {
        private const val REQUEST_POST_NOTIFICATIONS = 1001
        private const val BOOT_POLL_MS = 500L
        private const val BOOT_TIMEOUT_MS = 20_000L

        @Volatile
        private var instance: MainActivity? = null

        @Volatile
        private var suppressClipboardEcho = false

        /** Guest selection -> Android clipboard (called from JNI). */
        @JvmStatic
        fun onGuestClipboard(text: String) {
            val activity = instance ?: return
            activity.runOnUiThread {
                suppressClipboardEcho = true
                try {
                    val manager = activity.getSystemService(
                        Context.CLIPBOARD_SERVICE,
                    ) as ClipboardManager
                    manager.setPrimaryClip(
                        ClipData.newPlainText("tryparch", text),
                    )
                } finally {
                    suppressClipboardEcho = false
                }
            }
        }

        init {
            System.loadLibrary("tryparch_host")
        }

        // --- JNI: app/src/main/cpp/jni_bridge.cpp ---
        @JvmStatic
        external fun nativeStart(
            runtimeDir: String,
            rootfsDir: String,
            shimPath: String,
            width: Int,
            height: Int,
            scale: Int,
            topInsetPx: Int,
            performanceMode: Boolean,
            refreshRateHz: Int,
        ): Boolean

        @JvmStatic
        external fun nativeStop()

        @JvmStatic
        external fun nativeSetSurface(
            surface: Surface?,
            width: Int,
            height: Int,
            scale: Int,
            performanceMode: Boolean,
            refreshRateHz: Int,
        )

        /** Choreographer vsync timestamp (ns) for frame pacing. */
        @JvmStatic
        external fun nativeVsync(frameTimeNanos: Long)

        /** Android clipboard text -> guest selection. */
        @JvmStatic
        external fun nativeSetClipboard(text: String)

        @JvmStatic
        external fun nativeSetTopInset(topInsetPx: Int)

        /** action: 0=down, 1=motion, 2=up, 3=cancel. */
        @JvmStatic
        external fun nativeDispatchTouch(
            action: Int,
            pointerId: Int,
            x: Float,
            y: Float,
            timeMs: Long,
        )

        /** External pointer: panel pixels, evdev BTN_* or 0. */
        @JvmStatic
        external fun nativeDispatchPointer(
            x: Float,
            y: Float,
            button: Int,
            pressed: Boolean,
            timeMs: Long,
        )

        @JvmStatic
        external fun nativeDispatchScroll(
            horizontal: Float,
            vertical: Float,
            timeMs: Long,
        )

        /** linuxKeyCode is an evdev KEY_* code. */
        @JvmStatic
        external fun nativeDispatchKey(linuxKeyCode: Int, pressed: Boolean, timeMs: Long)

        /** PID of the parch-shim session process, or -1 if not running. */
        @JvmStatic
        external fun nativeSessionPid(): Int

        /** SIGTERM the session process group, escalating to SIGKILL. */
        @JvmStatic
        external fun nativeStopSession()

        /** Frames posted to the surface so far (cumulative). */
        @JvmStatic
        external fun nativeFramesPosted(): Long

        /** waitpid status of the last exited session, or -1. */
        @JvmStatic
        external fun nativeSessionExitStatus(): Int

        /**
         * Android KeyEvent -> Linux evdev KEY_* mapping for the keys a
         * phone + Bluetooth/USB keyboard realistically produces.
         * Returns 0 for unmapped keys (left to Android).
         */
        fun androidToLinuxKeyCode(keyCode: Int): Int = when (keyCode) {
            KeyEvent.KEYCODE_VOLUME_UP -> 115 // KEY_VOLUMEUP
            KeyEvent.KEYCODE_VOLUME_DOWN -> 114 // KEY_VOLUMEDOWN
            KeyEvent.KEYCODE_VOLUME_MUTE -> 113 // KEY_MUTE
            KeyEvent.KEYCODE_POWER -> 116 // KEY_POWER (rarely delivered)
            KeyEvent.KEYCODE_BACK, KeyEvent.KEYCODE_ESCAPE -> 1 // KEY_ESC
            KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> 28 // KEY_ENTER
            KeyEvent.KEYCODE_TAB -> 15 // KEY_TAB
            KeyEvent.KEYCODE_SPACE -> 57 // KEY_SPACE
            KeyEvent.KEYCODE_DEL -> 14 // KEY_BACKSPACE
            KeyEvent.KEYCODE_FORWARD_DEL -> 111 // KEY_DELETE
            KeyEvent.KEYCODE_DPAD_UP -> 103 // KEY_UP
            KeyEvent.KEYCODE_DPAD_DOWN -> 108 // KEY_DOWN
            KeyEvent.KEYCODE_DPAD_LEFT -> 105 // KEY_LEFT
            KeyEvent.KEYCODE_DPAD_RIGHT -> 106 // KEY_RIGHT
            KeyEvent.KEYCODE_HOME -> 102 // KEY_HOME
            KeyEvent.KEYCODE_MOVE_HOME -> 102
            KeyEvent.KEYCODE_MOVE_END -> 107 // KEY_END
            KeyEvent.KEYCODE_PAGE_UP -> 104 // KEY_PAGEUP
            KeyEvent.KEYCODE_PAGE_DOWN -> 109 // KEY_PAGEDOWN
            KeyEvent.KEYCODE_SHIFT_LEFT -> 42 // KEY_LEFTSHIFT
            KeyEvent.KEYCODE_SHIFT_RIGHT -> 54 // KEY_RIGHTSHIFT
            KeyEvent.KEYCODE_CTRL_LEFT -> 29 // KEY_LEFTCTRL
            KeyEvent.KEYCODE_CTRL_RIGHT -> 97 // KEY_RIGHTCTRL
            KeyEvent.KEYCODE_ALT_LEFT -> 56 // KEY_LEFTALT
            KeyEvent.KEYCODE_ALT_RIGHT -> 100 // KEY_RIGHTALT
            KeyEvent.KEYCODE_META_LEFT -> 125 // KEY_LEFTMETA
            KeyEvent.KEYCODE_META_RIGHT -> 126 // KEY_RIGHTMETA
            KeyEvent.KEYCODE_CAPS_LOCK -> 58 // KEY_CAPSLOCK
            KeyEvent.KEYCODE_1 -> 2
            KeyEvent.KEYCODE_2 -> 3
            KeyEvent.KEYCODE_3 -> 4
            KeyEvent.KEYCODE_4 -> 5
            KeyEvent.KEYCODE_5 -> 6
            KeyEvent.KEYCODE_6 -> 7
            KeyEvent.KEYCODE_7 -> 8
            KeyEvent.KEYCODE_8 -> 9
            KeyEvent.KEYCODE_9 -> 10
            KeyEvent.KEYCODE_0 -> 11
            KeyEvent.KEYCODE_MINUS -> 12
            KeyEvent.KEYCODE_EQUALS -> 13
            KeyEvent.KEYCODE_Q -> 16
            KeyEvent.KEYCODE_W -> 17
            KeyEvent.KEYCODE_E -> 18
            KeyEvent.KEYCODE_R -> 19
            KeyEvent.KEYCODE_T -> 20
            KeyEvent.KEYCODE_Y -> 21
            KeyEvent.KEYCODE_U -> 22
            KeyEvent.KEYCODE_I -> 23
            KeyEvent.KEYCODE_O -> 24
            KeyEvent.KEYCODE_P -> 25
            KeyEvent.KEYCODE_LEFT_BRACKET -> 26
            KeyEvent.KEYCODE_RIGHT_BRACKET -> 27
            KeyEvent.KEYCODE_A -> 30
            KeyEvent.KEYCODE_S -> 31
            KeyEvent.KEYCODE_D -> 32
            KeyEvent.KEYCODE_F -> 33
            KeyEvent.KEYCODE_G -> 34
            KeyEvent.KEYCODE_H -> 35
            KeyEvent.KEYCODE_J -> 36
            KeyEvent.KEYCODE_K -> 37
            KeyEvent.KEYCODE_L -> 38
            KeyEvent.KEYCODE_SEMICOLON -> 39
            KeyEvent.KEYCODE_APOSTROPHE -> 40
            KeyEvent.KEYCODE_GRAVE -> 41
            KeyEvent.KEYCODE_BACKSLASH -> 43
            KeyEvent.KEYCODE_Z -> 44
            KeyEvent.KEYCODE_X -> 45
            KeyEvent.KEYCODE_C -> 46
            KeyEvent.KEYCODE_V -> 47
            KeyEvent.KEYCODE_B -> 48
            KeyEvent.KEYCODE_N -> 49
            KeyEvent.KEYCODE_M -> 50
            KeyEvent.KEYCODE_COMMA -> 51
            KeyEvent.KEYCODE_PERIOD -> 52
            KeyEvent.KEYCODE_SLASH -> 53
            KeyEvent.KEYCODE_F1 -> 59
            KeyEvent.KEYCODE_F2 -> 60
            KeyEvent.KEYCODE_F3 -> 61
            KeyEvent.KEYCODE_F4 -> 62
            KeyEvent.KEYCODE_F5 -> 63
            KeyEvent.KEYCODE_F6 -> 64
            KeyEvent.KEYCODE_F7 -> 65
            KeyEvent.KEYCODE_F8 -> 66
            KeyEvent.KEYCODE_F9 -> 67
            KeyEvent.KEYCODE_F10 -> 68
            KeyEvent.KEYCODE_F11 -> 87
            KeyEvent.KEYCODE_F12 -> 88
            else -> 0
        }
    }
}
