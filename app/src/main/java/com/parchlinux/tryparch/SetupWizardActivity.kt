// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.ActivityNotFoundException
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.view.ContextThemeWrapper
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.OpenableColumns
import android.provider.Settings
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.button.MaterialButton
import com.google.android.material.card.MaterialCardView
import com.google.android.material.color.DynamicColors
import com.google.android.material.color.MaterialColors
import com.google.android.material.progressindicator.LinearProgressIndicator
import com.google.android.material.switchmaterial.SwitchMaterial
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout
import java.io.File
import kotlin.concurrent.thread

/**
 * First-run setup wizard (spec section 8.1), Material 3.
 *
 * Programmatic UI on purpose: no layout XML to keep in sync while the
 * flow is still moving. Each stage persists a checkpoint in
 * SharedPreferences so an interrupted download/extraction resumes where
 * it left off.
 *
 *   1. Device probe        2. Phantom-process restriction
 *   3. Rootfs download or local file (resumable, SHA-256 verified)
 *   4. Host daemon binding + 5. Session launch happen in
 *      TryParchService when MainActivity opens; this wizard hands off.
 */
class SetupWizardActivity : AppCompatActivity() {

    private lateinit var probeStatus: TextView
    private lateinit var phantomStatus: TextView
    private lateinit var rootfsStatus: TextView
    private lateinit var sharedStatus: TextView
    private lateinit var preflightStatus: TextView
    private lateinit var preflightOutput: TextView
    private var preflightLog: String = ""
    @Volatile private var preflightRunning = false
    private lateinit var urlField: TextInputEditText
    private lateinit var shaField: TextInputEditText
    private lateinit var progress: LinearProgressIndicator
    private val busyButtons = mutableListOf<MaterialButton>()

    private val prefs by lazy { getSharedPreferences(PREFS, Context.MODE_PRIVATE) }

    /**
     * Rootfs picker. ACTION_OPEN_DOCUMENT is the primary route, but some
     * OEM pickers (MIUI/HyperOS in particular) hide or grey out files
     * with unknown extensions such as `.tar.zst` even for a wildcard type. The
     * "file manager" fallback uses ACTION_GET_CONTENT, which routes to
     * the OEM file manager and shows every file. Both land here.
     */
    private val pickRootfs =
        registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
            val uri = result.data?.data
            if (uri != null) {
                try {
                    contentResolver.takePersistableUriPermission(
                        uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION,
                    )
                } catch (_: SecurityException) {
                    // GET_CONTENT grants are not persistable; the copy
                    // below happens immediately, so that is fine.
                }
                installFromUri(uri)
            }
        }

    private val pickSharedFolder =
        registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri: Uri? ->
            if (uri != null) {
                try {
                    contentResolver.takePersistableUriPermission(
                        uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION or
                            Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
                    )
                } catch (_: SecurityException) {
                    toast("Could not keep access to that folder; pick it again")
                    return@registerForActivityResult
                }
                SharedFolderManager.setTreeUri(this, uri)
                toast("Shared folder set; it will appear as ~/Shared in Parch")
                refreshSharedStatus()
            }
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        DynamicColors.applyToActivityIfAvailable(this)
        super.onCreate(savedInstanceState)
        title = getString(R.string.setup_title)

        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(24), dp(20), dp(32))
        }
        val scroll = ScrollView(this).apply {
            isFillViewport = true
            addView(column, ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ))
        }
        setContentView(scroll)

        column.addView(text("tryparch", 32f, bold = true))
        column.addView(text(
            "Parch GNU/Linux Mobile with Phosh, running unrooted in " +
                "this app's sandbox. A few short steps; progress is " +
                "saved if you leave and come back.",
            16f, secondary = true, topPad = 8,
        ))

        // ---- Step 1: device probe ----
        column.addView(card("1 · Your device") { body ->
            probeStatus = text("", 15f)
            body.addView(probeStatus)
            body.addView(tonalButton("Re-run check") { runProbe() })
        })

        // ---- Step 2: phantom process restriction ----
        column.addView(card("2 · Child process limit") { body ->
            phantomStatus = text("", 15f)
            body.addView(phantomStatus)
            if (Build.VERSION.SDK_INT >= 33) {
                body.addView(tonalButton("Open Developer options") {
                    try {
                        startActivity(
                            Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS),
                        )
                    } catch (e: Exception) {
                        toast("Developer options not available: ${e.message}")
                    }
                })
            } else if (Build.VERSION.SDK_INT == 32) {
                body.addView(tonalButton("Copy ADB command") {
                    val clipboard =
                        getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                    clipboard.setPrimaryClip(
                        ClipData.newPlainText("tryparch adb", ADB_PHANTOM_COMMAND),
                    )
                    toast("ADB command copied")
                })
            }
            body.addView(outlinedButton("I've done this") {
                setCheckpoint(STAGE_PHANTOM, true)
                refreshPhantomStatus()
            })
        })

        // ---- Step 3: rootfs ----
        column.addView(card("3 · Parch system image") { body ->
            rootfsStatus = text("", 15f)
            body.addView(rootfsStatus)
            progress = LinearProgressIndicator(this).apply {
                isIndeterminate = true
                visibility = View.GONE
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, dp(6),
                ).apply { topMargin = dp(12); bottomMargin = dp(4) }
            }
            body.addView(progress)

            body.addView(filledButton("Choose rootfs file from storage") {
                launchRootfsPicker(useFileManager = false)
            }.also { busyButtons += it })
            body.addView(outlinedButton("File not shown? Use file manager") {
                launchRootfsPicker(useFileManager = true)
            }.also { busyButtons += it })

            body.addView(text("…or download it:", 15f, secondary = true, topPad = 16))
            urlField = input(
                body,
                hint = "Rootfs URL",
                initial = DEFAULT_ROOTFS_URL,
            )
            shaField = input(body, hint = "Expected SHA-256 (optional)")
            body.addView(tonalButton("Download and install") { downloadAndInstall() }
                .also { busyButtons += it })
        })

        // ---- Preflight self-test ----
        column.addView(card("Self-test (preflight)") { body ->
            body.addView(text(
                "Runs the rootfs under parch-shim exactly like the " +
                    "real session, but with a tiny shell command " +
                    "instead of Phosh. If this fails, Phosh cannot " +
                    "start either — copy the output and report it. " +
                    "Runs automatically when a rootfs is installed.",
                15f,
            ))
            preflightStatus = text("", 15f, topPad = 8)
            body.addView(preflightStatus)
            preflightOutput = text("", 12f, topPad = 8).apply {
                typeface = android.graphics.Typeface.MONOSPACE
                setTextIsSelectable(true)
            }
            body.addView(preflightOutput)
            body.addView(tonalButton("Run self-test") { runPreflight() })
            body.addView(outlinedButton("Copy self-test output") {
                if (preflightLog.isEmpty()) {
                    toast("Run the self-test first")
                } else {
                    val clipboard =
                        getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                    clipboard.setPrimaryClip(
                        ClipData.newPlainText("tryparch preflight", preflightLog),
                    )
                    toast("Self-test output copied")
                }
            })
        })

        // ---- Performance mode ----
        column.addView(card("Performance") { body ->
            body.addView(text(
                "GPU acceleration renders Phosh on the phone GPU " +
                    "(Mesa Zink over Venus). If Phosh won't start on " +
                    "your device, turn it OFF and try again — that " +
                    "forces software (Pixman) rendering and isolates " +
                    "GPU-driver problems. Performance mode renders at " +
                    "75% of panel resolution (56% of the pixels) and " +
                    "upscales; turn it off for native sharpness.",
                15f,
            ))
            body.addView(SwitchMaterial(this).apply {
                text = "GPU acceleration (Venus/Zink)"
                textSize = 15f
                isChecked = TryParchSettings.isGpuAcceleration(this@SetupWizardActivity)
                setPadding(0, dp(12), 0, 0)
                setOnCheckedChangeListener { _, enabled ->
                    TryParchSettings.setGpuAcceleration(this@SetupWizardActivity, enabled)
                    toast(
                        if (enabled) {
                            "GPU acceleration on (applies next session start)"
                        } else {
                            "Software rendering forced (applies next session start)"
                        },
                    )
                }
            })
            body.addView(SwitchMaterial(this).apply {
                text = "Performance mode (75% render resolution)"
                textSize = 15f
                isChecked = TryParchSettings.isPerformanceMode(this@SetupWizardActivity)
                setPadding(0, dp(12), 0, 0)
                setOnCheckedChangeListener { _, enabled ->
                    TryParchSettings.setPerformanceMode(this@SetupWizardActivity, enabled)
                }
            })
        })

        // ---- Shared folder (SAF) ----
        column.addView(card("Shared folder") { body ->
            sharedStatus = text("", 15f)
            body.addView(sharedStatus)
            body.addView(tonalButton("Choose shared folder") {
                pickSharedFolder.launch(null)
            })
        })

        // ---- Launch ----
        column.addView(card("4 · Start Phosh") { body ->
            body.addView(text(
                "The Wayland host socket is bound and the session is " +
                    "launched by a foreground service, so Phosh keeps " +
                    "running when you switch apps. Use the notification " +
                    "to restart or shut down.",
                15f,
            ))
            body.addView(filledButton("Launch Parch / Phosh") { launchSession() }
                .also { busyButtons += it })
        })

        runProbe()
        refreshPhantomStatus()
        refreshRootfsStatus()
        refreshSharedStatus()
        if (RootfsManager.isInstalled(this)) runPreflight()
    }

    // ------------------------------------------------------------------
    // Rootfs picking / install
    // ------------------------------------------------------------------

    private fun launchRootfsPicker(useFileManager: Boolean) {
        val intent = if (useFileManager) {
            Intent(Intent.ACTION_GET_CONTENT).apply {
                type = "*/*"
                addCategory(Intent.CATEGORY_OPENABLE)
                putExtra(Intent.EXTRA_MIME_TYPES, ROOTFS_MIME_TYPES)
            }
        } else {
            Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                type = "*/*"
                addCategory(Intent.CATEGORY_OPENABLE)
                putExtra(Intent.EXTRA_MIME_TYPES, ROOTFS_MIME_TYPES)
                addFlags(
                    Intent.FLAG_GRANT_READ_URI_PERMISSION or
                        Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION,
                )
            }
        }
        try {
            pickRootfs.launch(intent)
        } catch (e: ActivityNotFoundException) {
            if (!useFileManager) {
                // No documents UI on this ROM: go straight to the
                // file-manager route instead of dead-ending.
                launchRootfsPicker(useFileManager = true)
            } else {
                toast("No file picker available on this device")
            }
        }
    }

    private fun installFromUri(uri: Uri) {
        val expectedSha = shaField.text?.toString()?.trim().orEmpty()
        val (displayName, sizeBytes) = queryDisplayNameAndSize(uri)
        val label = displayName ?: "selected file"
        if (displayName != null &&
            !displayName.endsWith(".tar.zst", ignoreCase = true) &&
            !displayName.endsWith(".tar", ignoreCase = true)
        ) {
            toast("That doesn't look like a rootfs (.tar.zst): $displayName")
            return
        }
        if (sizeBytes > 0) {
            // Copy + decompressed tar + extracted tree need roughly
            // 5x the compressed size free; fail early with a clear
            // message instead of halfway through extraction.
            val free = filesDir.usableSpace
            if (free in 1 until sizeBytes * 5) {
                rootfsStatus.text = "Not enough free storage: installing " +
                    "$label (${formatMb(sizeBytes)}) needs about " +
                    "${formatMb(sizeBytes * 5)} free, you have " +
                    "${formatMb(free)}. Free some space and try again."
                return
            }
        }
        setBusy(true, "Copying $label…")
        thread(name = "tryparch-rootfs-copy") {
            try {
                val archive = File(cacheDir, "tryparch-rootfs-picked.tar.zst")
                val input = contentResolver.openInputStream(uri)
                    ?: throw IllegalStateException(
                        "Could not open $label. If it is on an SD card " +
                            "or in a cloud folder, copy it to internal " +
                            "storage (Download) and pick it again.",
                    )
                input.use { stream ->
                    archive.outputStream().use { output ->
                        val buffer = ByteArray(256 * 1024)
                        var done = 0L
                        while (true) {
                            val read = stream.read(buffer)
                            if (read < 0) break
                            output.write(buffer, 0, read)
                            done += read
                            if (sizeBytes > 0) {
                                val pct = (done * 100 / sizeBytes).toInt()
                                runOnUiThread {
                                    setProgressPercent(pct)
                                    rootfsStatus.text = "Copying $label… " +
                                        "${formatMb(done)} / " +
                                        "${formatMb(sizeBytes)} ($pct%)"
                                }
                            }
                        }
                        output.fd.sync()
                    }
                }
                installArchive(archive, expectedSha)
            } catch (e: Exception) {
                runOnUiThread {
                    setBusy(false)
                    rootfsStatus.text = "Install failed: ${e.message}"
                }
            }
        }
    }

    private fun queryDisplayNameAndSize(uri: Uri): Pair<String?, Long> {
        var name: String? = null
        var size = -1L
        try {
            contentResolver.query(
                uri,
                arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE),
                null, null, null,
            )?.use { cursor ->
                if (cursor.moveToFirst()) {
                    val nameIdx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                    val sizeIdx = cursor.getColumnIndex(OpenableColumns.SIZE)
                    if (nameIdx >= 0 && !cursor.isNull(nameIdx)) {
                        name = cursor.getString(nameIdx)
                    }
                    if (sizeIdx >= 0 && !cursor.isNull(sizeIdx)) {
                        size = cursor.getLong(sizeIdx)
                    }
                }
            }
        } catch (_: Exception) {
            // Name/size are advisory; the copy itself is the real test.
        }
        if (name == null) {
            name = uri.lastPathSegment?.substringAfterLast('/')?.substringAfterLast(':')
        }
        return name to size
    }

    private fun downloadAndInstall() {
        val url = urlField.text?.toString()?.trim().orEmpty()
        if (url.isEmpty()) {
            toast("Enter a rootfs URL, or choose a local file")
            return
        }
        val expectedSha = shaField.text?.toString()?.trim().orEmpty()
        setBusy(true, "Downloading…")
        thread(name = "tryparch-rootfs-download") {
            try {
                val archive = File(cacheDir, "tryparch-rootfs-download.tar.zst")
                RootfsManager.downloadResumable(url, archive) { done, total ->
                    runOnUiThread {
                        if (total > 0) {
                            val pct = (done * 100 / total).toInt()
                            setProgressPercent(pct)
                            rootfsStatus.text = "Downloading… " +
                                "${formatMb(done)} / ${formatMb(total)} ($pct%)"
                        } else {
                            rootfsStatus.text = "Downloading… ${formatMb(done)}"
                        }
                    }
                }
                installArchive(archive, expectedSha)
            } catch (e: Exception) {
                runOnUiThread {
                    setBusy(false)
                    rootfsStatus.text =
                        "Download failed: ${e.message}\nTap download again to resume."
                }
            }
        }
    }

    /** Runs on a background thread. */
    private fun installArchive(archive: File, expectedSha: String) {
        try {
            runOnUiThread { setProgressPercent(-1) }
            RootfsManager.installFromFile(this, archive, expectedSha) { message ->
                runOnUiThread { rootfsStatus.text = message }
            }
            setCheckpoint(STAGE_ROOTFS, true)
            runOnUiThread {
                setBusy(false)
                refreshRootfsStatus()
                toast("Rootfs installed — running self-test")
                runPreflight()
            }
        } catch (e: Exception) {
            runOnUiThread {
                setBusy(false)
                rootfsStatus.text = "Install failed: ${e.message}"
            }
        }
    }

    private fun setBusy(busy: Boolean, message: String? = null) {
        if (message != null) rootfsStatus.text = message
        progress.visibility = if (busy) View.VISIBLE else View.GONE
        if (busy) setProgressPercent(-1)
        busyButtons.forEach { it.isEnabled = !busy }
    }

    /** [percent] < 0 means indeterminate. */
    private fun setProgressPercent(percent: Int) {
        if (percent < 0) {
            progress.isIndeterminate = true
        } else {
            progress.isIndeterminate = false
            progress.setProgressCompat(percent, true)
        }
    }

    private fun formatMb(bytes: Long): String =
        if (bytes >= 1_000_000_000) {
            "%.1f GB".format(bytes / 1_000_000_000.0)
        } else {
            "${bytes / 1_000_000} MB"
        }

    // ------------------------------------------------------------------
    // Status / stages
    // ------------------------------------------------------------------

    private fun runProbe() {
        val probe = DeviceProbe.run(this)
        probeStatus.text = probe.summary() +
            if (probe.isSupported) {
                "\n\n✓ This device can run tryparch."
            } else {
                "\n\n✗ This device does not meet the hard requirements " +
                    "(ARM64, Android 11+, enough free storage)."
            }
        setCheckpoint(STAGE_PROBE, probe.isSupported)
    }

    private fun phantomInstructions(): String = when {
        Build.VERSION.SDK_INT >= 33 ->
            "Android 12+ kills apps with more than 32 child processes; " +
                "a Phosh session needs more. In Developer options, " +
                "enable \"Disable child process restrictions\", then " +
                "come back and tap \"I've done this\". (One-time, per device.)"
        Build.VERSION.SDK_INT == 32 ->
            "Android 12 kills apps with more than 32 child processes; " +
                "a Phosh session needs more. From a computer with ADB, run:\n\n" +
                ADB_PHANTOM_COMMAND +
                "\n\nThen tap \"I've done this\"."
        else ->
            "Your Android version has no phantom-process limit. Nothing to do."
    }

    private fun refreshPhantomStatus() {
        val done = prefs.getBoolean(STAGE_PHANTOM, Build.VERSION.SDK_INT < 32)
        phantomStatus.text = phantomInstructions() +
            if (done) "\n\n✓ Done" else "\n\nNot done yet — Phosh may be killed mid-session."
    }

    private fun refreshRootfsStatus() {
        rootfsStatus.text = if (RootfsManager.isInstalled(this)) {
            "✓ Rootfs installed. Reinstalling replaces it (your " +
                "previous rootfs is kept until extraction succeeds)."
        } else {
            "No rootfs installed yet. Choose the " +
                "tryparch-rootfs-aarch64.tar.zst file you downloaded " +
                "(about 850 MB), or download it below. Downloads " +
                "resume if interrupted."
        }
    }

    private fun refreshSharedStatus() {
        val uri = SharedFolderManager.treeUri(this)
        sharedStatus.text = if (uri != null) {
            "✓ Shared folder set.\nMirrored to ~/Shared in the Parch " +
                "session (syncs every minute, last write wins)."
        } else {
            "Optional: pick an Android folder to share with the Parch " +
                "session as ~/Shared."
        }
    }

    /**
     * Preflight: spawn parch-shim with the exact session arguments
     * but a shell one-liner instead of parch-session-init. Isolates
     * seccomp/exec/rootfs failures from Phosh/GPU failures.
     */
    private fun runPreflight() {
        if (preflightRunning) return
        if (!RootfsManager.isInstalled(this)) {
            preflightStatus.text = "Install the rootfs first (step 3)."
            return
        }
        preflightRunning = true
        preflightStatus.text = "Running self-test… (up to 15s)"
        preflightOutput.text = ""
        thread(name = "tryparch-preflight") {
            val started = System.currentTimeMillis()
            var output = ""
            var exitCode: Int? = null
            var timedOut = false
            try {
                val runtimeDir = RootfsManager.ensureRuntimeDir(this)
                val sharedDir = SharedFolderManager.sharedDir(this)
                val process = ProcessBuilder(
                    RootfsManager.shimPath(this),
                    "--rootfs", RootfsManager.rootfsDir(this).absolutePath,
                    "--runtime-dir", runtimeDir.absolutePath,
                    "--shared-dir", sharedDir.absolutePath,
                    "--preload", "/usr/lib/parch/libparch_exec_preload.so",
                    "--verbose",
                    "--",
                    "/bin/sh", "-c",
                    "echo TRYPARCH_PREFLIGHT_OK; id; uname -a; " +
                        "ls -ld /home/parch /run/user/1000; " +
                        "command -v phoc; ls -l /usr/lib/phosh/phosh; " +
                        "cat /etc/os-release | head -3",
                ).redirectErrorStream(true).start()
                val reader = thread(name = "tryparch-preflight-io") {
                    output = process.inputStream.bufferedReader().readText()
                }
                if (process.waitFor(15, java.util.concurrent.TimeUnit.SECONDS)) {
                    exitCode = process.exitValue()
                } else {
                    timedOut = true
                    process.destroyForcibly()
                    process.waitFor(2, java.util.concurrent.TimeUnit.SECONDS)
                }
                reader.join(2000)
            } catch (e: Exception) {
                output += "\n[preflight spawn failed: ${e.javaClass.simpleName}: ${e.message}]"
            }
            val elapsed = (System.currentTimeMillis() - started) / 1000.0
            val passed = exitCode == 0 && output.contains("TRYPARCH_PREFLIGHT_OK")
            val header = buildString {
                appendLine("tryparch preflight: " +
                    if (passed) "PASS" else "FAIL")
                appendLine("exit=${exitCode ?: "none"} timedOut=$timedOut " +
                    "elapsed=${"%.1f".format(elapsed)}s")
                appendLine(DeviceProbe.run(this@SetupWizardActivity).summary())
                appendLine("--- shim output ---")
            }
            preflightLog = header + output
            runOnUiThread {
                preflightRunning = false
                preflightStatus.text = when {
                    passed ->
                        "✓ Self-test passed in ${"%.1f".format(elapsed)}s — " +
                            "shim, seccomp and rootfs work. If Phosh still " +
                            "won't start, try turning GPU acceleration off."
                    timedOut ->
                        "✗ Self-test timed out after 15s — the shim or " +
                            "guest shell hung. Copy the output and report it."
                    else ->
                        "✗ Self-test failed (exit ${exitCode ?: "?"}). " +
                            "Phosh cannot start until this passes; copy " +
                            "the output and report it."
                }
                preflightOutput.text = output.takeLast(6000)
            }
        }
    }

    private fun launchSession() {
        if (!RootfsManager.isInstalled(this)) {
            toast("Install the rootfs first (step 3)")
            return
        }
        if (!prefs.getBoolean(STAGE_PHANTOM, Build.VERSION.SDK_INT < 32)) {
            toast("Warning: child-process limit not lifted; Phosh may be killed")
        }
        setCheckpoint(STAGE_LAUNCH, true)
        startActivity(Intent(this, MainActivity::class.java))
        finish()
    }

    private fun setCheckpoint(stage: String, done: Boolean) {
        prefs.edit().putBoolean(stage, done).apply()
    }

    // ------------------------------------------------------------------
    // Material 3 programmatic-UI helpers
    // ------------------------------------------------------------------

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density).toInt()

    private fun text(
        value: String,
        sizeSp: Float,
        bold: Boolean = false,
        secondary: Boolean = false,
        topPad: Int = 0,
    ): TextView = TextView(this).apply {
        text = value
        textSize = sizeSp
        if (bold) setTypeface(typeface, android.graphics.Typeface.BOLD)
        setTextColor(
            MaterialColors.getColor(
                this,
                if (secondary) {
                    com.google.android.material.R.attr.colorOnSurfaceVariant
                } else {
                    com.google.android.material.R.attr.colorOnSurface
                },
            ),
        )
        if (topPad > 0) setPadding(0, dp(topPad), 0, 0)
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
    }

    private fun card(title: String, fill: (LinearLayout) -> Unit): MaterialCardView {
        val body = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(16), dp(20), dp(20))
        }
        body.addView(text(title, 20f, bold = true).apply {
            setPadding(0, 0, 0, dp(8))
        })
        fill(body)
        return MaterialCardView(this).apply {
            radius = dp(20).toFloat()
            cardElevation = 0f
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(16) }
            addView(body)
        }
    }

    private fun button(
        label: String,
        styleAttr: Int,
        onClick: () -> Unit,
    ): MaterialButton = MaterialButton(this, null, styleAttr).apply {
        text = label
        gravity = Gravity.CENTER
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = dp(12) }
        setOnClickListener { onClick() }
    }

    private fun filledButton(label: String, onClick: () -> Unit): MaterialButton =
        button(label, com.google.android.material.R.attr.materialButtonStyle, onClick)

    private fun tonalButton(label: String, onClick: () -> Unit): MaterialButton {
        // No materialButtonTonalStyle attr in Material 1.12; apply the
        // tonal button style through a theme wrapper instead.
        val themed = ContextThemeWrapper(
            this,
            com.google.android.material.R.style.Widget_Material3_Button_TonalButton,
        )
        return MaterialButton(themed).apply {
            text = label
            gravity = Gravity.CENTER
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(12) }
            setOnClickListener { onClick() }
        }
    }

    private fun outlinedButton(label: String, onClick: () -> Unit): MaterialButton =
        button(label, com.google.android.material.R.attr.materialButtonOutlinedStyle, onClick)

    private fun input(
        parent: LinearLayout,
        hint: String,
        initial: String = "",
    ): TextInputEditText {
        val edit = TextInputEditText(this).apply {
            setSingleLine(true)
            if (initial.isNotEmpty()) setText(initial)
        }
        val layout = TextInputLayout(
            this, null,
            com.google.android.material.R.attr.textInputOutlinedStyle,
        ).apply {
            this.hint = hint
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(12) }
            addView(edit)
        }
        parent.addView(layout)
        return edit
    }

    private fun toast(message: String) =
        Toast.makeText(this, message, Toast.LENGTH_LONG).show()

    companion object {
        private const val PREFS = "tryparch-setup"
        private const val STAGE_PROBE = "stage1_probe"
        private const val STAGE_PHANTOM = "stage2_phantom"
        private const val STAGE_ROOTFS = "stage3_rootfs"
        private const val STAGE_LAUNCH = "stage5_launch"

        /** Stable asset name across releases, so /latest/ always works. */
        const val DEFAULT_ROOTFS_URL =
            "https://github.com/parchlinux/tryparch-apk/releases/latest/" +
                "download/tryparch-rootfs-aarch64.tar.zst"

        private val ROOTFS_MIME_TYPES = arrayOf(
            "application/octet-stream",
            "application/zstd",
            "application/x-zstd",
            "application/x-tar",
            "*/*",
        )

        const val ADB_PHANTOM_COMMAND =
            "adb shell settings put global settings_enable_monitor_phantom_procs false"
    }
}
