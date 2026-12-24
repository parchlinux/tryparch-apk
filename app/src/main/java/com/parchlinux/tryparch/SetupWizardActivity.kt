// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.Settings
import android.view.ViewGroup
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Switch
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import java.io.File
import kotlin.concurrent.thread

/**
 * Five-stage first-run wizard (spec section 8.1). Programmatic UI on
 * purpose: no layout XML to keep in sync while the flow is still moving.
 * Each stage persists a checkpoint in SharedPreferences so an interrupted
 * download/extraction resumes where it left off.
 *
 *   1. Device probe        2. Phantom-process restriction
 *   3. Rootfs download/extract (resumable, SHA-256 verified)
 *   4. Host daemon binding + 5. Session launch happen in
 *      TryParchService when MainActivity opens; this wizard hands off.
 */
class SetupWizardActivity : AppCompatActivity() {

    private lateinit var probeStatus: TextView
    private lateinit var phantomStatus: TextView
    private lateinit var rootfsStatus: TextView
    private lateinit var sharedStatus: TextView
    private lateinit var urlField: EditText
    private lateinit var shaField: EditText

    private val prefs by lazy { getSharedPreferences(PREFS, Context.MODE_PRIVATE) }

    private val pickRootfs =
        registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
            if (uri != null) installFromUri(uri)
        }

    private val pickSharedFolder =
        registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri: Uri? ->
            if (uri != null) {
                contentResolver.takePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION or
                        Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
                )
                SharedFolderManager.setTreeUri(this, uri)
                toast("Shared folder set; it will appear as ~/Shared in Parch")
                refreshSharedStatus()
            }
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        title = getString(R.string.setup_title)

        val column = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(20), dp(20), dp(20))
        }
        val scroll = ScrollView(this)
        scroll.addView(column)
        setContentView(scroll)

        column.addView(heading("tryparch setup"))
        column.addView(body(
            "Parch GNU/Linux Mobile with Phosh, running unrooted in this " +
                "app's sandbox. Five short stages; progress is saved if " +
                "you leave and come back.",
        ))

        // ---- Stage 1: device probe ----
        column.addView(heading("1. Device probe"))
        probeStatus = body("")
        column.addView(probeStatus)
        column.addView(button("Re-run probe") { runProbe() })

        // ---- Stage 2: phantom process restriction ----
        column.addView(heading("2. Child process limit"))
        phantomStatus = body(phantomInstructions())
        column.addView(phantomStatus)
        if (Build.VERSION.SDK_INT >= 33) {
            column.addView(button("Open Developer options") {
                try {
                    startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS))
                } catch (e: Exception) {
                    toast("Developer options not available: ${e.message}")
                }
            })
        } else {
            column.addView(button("Copy ADB command") {
                val clipboard =
                    getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                clipboard.setPrimaryClip(
                    ClipData.newPlainText("tryparch adb", ADB_PHANTOM_COMMAND),
                )
                toast("ADB command copied")
            })
        }
        column.addView(button("I've done this") {
            setCheckpoint(STAGE_PHANTOM, true)
            refreshPhantomStatus()
        })

        // ---- Stage 3: rootfs ----
        column.addView(heading("3. Parch rootfs"))
        rootfsStatus = body("")
        column.addView(rootfsStatus)
        urlField = EditText(this).apply {
            hint = "Rootfs URL (tryparch-rootfs-aarch64.tar.zst)"
            setSingleLine(true)
        }
        column.addView(urlField)
        shaField = EditText(this).apply {
            hint = "Expected SHA-256 (recommended)"
            setSingleLine(true)
        }
        column.addView(shaField)
        column.addView(button("Download and install rootfs") { downloadAndInstall() })
        column.addView(button("Pick a local rootfs file instead") {
            pickRootfs.launch(arrayOf("*/*"))
        })

        // ---- Performance mode ----
        column.addView(heading("Performance"))
        column.addView(body(
            "Rendering is software-only for now. Performance mode " +
                "renders Phosh at 75% of panel resolution (56% of the " +
                "pixels) and upscales, which is much smoother. Turn it " +
                "off for native-resolution sharpness. You can also " +
                "switch later from the session notification.",
        ))
        column.addView(Switch(this).apply {
            text = "Performance mode (75% render resolution)"
            isChecked = TryParchSettings.isPerformanceMode(this@SetupWizardActivity)
            setOnCheckedChangeListener { _, enabled ->
                TryParchSettings.setPerformanceMode(this@SetupWizardActivity, enabled)
            }
        })

        // ---- Shared folder (SAF) ----
        column.addView(heading("Shared folder"))
        sharedStatus = body("")
        column.addView(sharedStatus)
        column.addView(button("Choose shared folder") {
            pickSharedFolder.launch(null)
        })

        // ---- Stages 4-5: launch ----
        column.addView(heading("4–5. Start Phosh"))
        column.addView(body(
            "The Wayland host socket is bound and the session launched by " +
                "a foreground service, so Phosh keeps running when you " +
                "switch apps. Use the notification to restart or shut down.",
        ))
        column.addView(button("Launch Parch / Phosh") { launchSession() })

        runProbe()
        refreshPhantomStatus()
        refreshRootfsStatus()
        refreshSharedStatus()
    }

    private fun runProbe() {
        val probe = DeviceProbe.run(this)
        probeStatus.text = probe.summary() +
            if (probe.isSupported) {
                "\n\nThis device can run tryparch."
            } else {
                "\n\nThis device does not meet the hard requirements " +
                    "(ARM64, Android 11+, enough free storage)."
            }
        setCheckpoint(STAGE_PROBE, probe.isSupported)
    }

    private fun phantomInstructions(): String = when {
        Build.VERSION.SDK_INT >= 33 ->
            "Android 12+ kills apps with more than 32 child processes; a " +
                "Phosh session needs more. In Developer options, enable " +
                "\"Disable child process restrictions\", then come back " +
                "and tap \"I've done this\". (One-time, per device.)"
        Build.VERSION.SDK_INT == 32 ->
            "Android 12 kills apps with more than 32 child processes; a " +
                "Phosh session needs more. From a computer with ADB, run:\n\n" +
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
            "✓ Rootfs installed at files/r. Reinstalling replaces it " +
                "(your previous rootfs is kept until extraction succeeds)."
        } else {
            "No rootfs installed yet. Download the aarch64 android-phosh " +
                "rootfs (about 650–850 MB compressed) or pick a local file. " +
                "Downloads resume if interrupted."
        }
    }

    private fun refreshSharedStatus() {
        val uri = SharedFolderManager.treeUri(this)
        sharedStatus.text = if (uri != null) {
            "Shared folder: $uri\nMirrored to ~/Shared in the Parch " +
                "session (syncs every minute, last write wins)."
        } else {
            "Optional: pick an Android folder to share with the Parch " +
                "session as ~/Shared."
        }
    }

    private fun downloadAndInstall() {
        val url = urlField.text.toString().trim()
        if (url.isEmpty()) {
            toast("Enter a rootfs URL, or pick a local file")
            return
        }
        val expectedSha = shaField.text.toString().trim()
        setRootfsBusy("Downloading…")
        thread(name = "tryparch-rootfs-download") {
            try {
                val archive = File(cacheDir, "tryparch-rootfs-download")
                RootfsManager.downloadResumable(url, archive) { done, total ->
                    runOnUiThread {
                        rootfsStatus.text = if (total > 0) {
                            "Downloading… ${done / 1_000_000} / ${total / 1_000_000} MB"
                        } else {
                            "Downloading… ${done / 1_000_000} MB"
                        }
                    }
                }
                installArchive(archive, expectedSha)
            } catch (e: Exception) {
                runOnUiThread {
                    rootfsStatus.text =
                        "Download failed: ${e.message}\nTap download again to resume."
                }
            }
        }
    }

    private fun installFromUri(uri: Uri) {
        val expectedSha = shaField.text.toString().trim()
        setRootfsBusy("Copying selected file…")
        thread(name = "tryparch-rootfs-copy") {
            try {
                val archive = File(cacheDir, "tryparch-rootfs-picked")
                val input = contentResolver.openInputStream(uri)
                    ?: throw IllegalStateException("Could not open selected file")
                input.use { stream ->
                    archive.outputStream().use { output -> stream.copyTo(output) }
                }
                // Preserve .zst detection when the picked name had it.
                val named = if (uri.toString().endsWith(".zst")) {
                    File(cacheDir, "tryparch-rootfs-picked.tar.zst").also {
                        it.delete()
                        archive.renameTo(it)
                    }
                } else {
                    archive
                }
                installArchive(named, expectedSha)
            } catch (e: Exception) {
                runOnUiThread { rootfsStatus.text = "Install failed: ${e.message}" }
            }
        }
    }

    /** Runs on a background thread. */
    private fun installArchive(archive: File, expectedSha: String) {
        try {
            RootfsManager.installFromFile(this, archive, expectedSha) { message ->
                runOnUiThread { rootfsStatus.text = message }
            }
            setCheckpoint(STAGE_ROOTFS, true)
            runOnUiThread {
                refreshRootfsStatus()
                toast("Rootfs installed — ready to launch")
            }
        } catch (e: Exception) {
            runOnUiThread { rootfsStatus.text = "Install failed: ${e.message}" }
        }
    }

    private fun setRootfsBusy(message: String) {
        rootfsStatus.text = message
    }

    private fun launchSession() {
        if (!RootfsManager.isInstalled(this)) {
            toast("Install the rootfs first (stage 3)")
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

    // ---- tiny programmatic-UI helpers ----

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density).toInt()

    private fun heading(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 20f
        setPadding(0, dp(24), 0, dp(8))
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
    }

    private fun body(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 15f
        setPadding(0, dp(4), 0, dp(8))
    }

    private fun button(text: String, onClick: () -> Unit): Button =
        Button(this).apply {
            this.text = text
            setOnClickListener { onClick() }
        }

    private fun toast(message: String) =
        Toast.makeText(this, message, Toast.LENGTH_LONG).show()

    companion object {
        private const val PREFS = "tryparch-setup"
        private const val STAGE_PROBE = "stage1_probe"
        private const val STAGE_PHANTOM = "stage2_phantom"
        private const val STAGE_ROOTFS = "stage3_rootfs"
        private const val STAGE_LAUNCH = "stage5_launch"

        const val ADB_PHANTOM_COMMAND =
            "adb shell settings put global settings_enable_monitor_phantom_procs false"
    }
}
