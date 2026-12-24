// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.SharedPreferences
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.StringRes
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.button.MaterialButton
import com.google.android.material.progressindicator.LinearProgressIndicator

/**
 * First-run setup host. Each screen has one job, a short heading, a
 * linear progress bar and a fixed bottom navigation bar. The heavy
 * lifting lives in SetupStep* classes; this activity only owns the
 * frame, checkpoints and the file-folder pickers.
 */
class SetupWizardActivity : AppCompatActivity() {

    lateinit var prefs: SharedPreferences
        private set

    private lateinit var ui: Ui
    private lateinit var header: LinearLayout
    private lateinit var stepLabel: TextView
    private lateinit var progressBar: LinearProgressIndicator
    private lateinit var contentHost: FrameLayout
    private lateinit var bottomBar: LinearLayout
    private lateinit var backButton: MaterialButton
    private lateinit var primaryButton: MaterialButton

    private val steps = mutableListOf<WizardStep>()
    private val stepViews = mutableMapOf<String, View>()
    private var index = 0
    private var rootfsStep: SetupStepRootfs? = null
    private var readyStep: SetupStepReady? = null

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
                    // happens right away, so that is fine.
                }
                rootfsStep?.onPickedUri(uri)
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
                    toast(getString(R.string.shared_keep_failed))
                    return@registerForActivityResult
                }
                SharedFolderManager.setTreeUri(this, uri)
                readyStep?.refreshSharedFolder()
                toast(getString(R.string.shared_set_toast))
            }
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        title = getString(R.string.setup_title)
        prefs = getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        ui = Ui(this)

        buildSteps()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(ui.color(R.color.md_theme_surface))
        }
        header = buildHeader()
        root.addView(
            header,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )
        contentHost = FrameLayout(this)
        root.addView(
            contentHost,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f),
        )
        bottomBar = buildBottomBar()
        root.addView(
            bottomBar,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )
        setContentView(root)

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (index > 0) goTo(index - 1) else finish()
            }
        })

        val startIndex = resolveStartIndex()
        goTo(startIndex)
    }

    private fun buildHeader(): LinearLayout {
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(ui.dp(20), ui.dp(16), ui.dp(20), ui.dp(10))
            setBackgroundColor(ui.color(R.color.md_theme_surface))
        }
        stepLabel = TextView(this).apply {
            textSize = 13f
            setTextColor(ui.color(R.color.md_theme_onSurfaceVariant))
        }
        box.addView(stepLabel)
        progressBar = LinearProgressIndicator(this).apply {
            setIndicatorColor(ui.color(R.color.md_theme_primary))
            setTrackColor(ui.color(R.color.md_theme_surfaceVariant))
            trackThickness = ui.dp(5)
            max = 4
        }
        box.addView(
            progressBar,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = ui.dp(8) },
        )
        return box
    }

    private fun buildBottomBar(): LinearLayout {
        val wrapper = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(ui.color(R.color.md_theme_surface))
        }
        wrapper.addView(
            View(this).apply {
                setBackgroundColor(ui.color(R.color.md_theme_outlineVariant))
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ui.dp(1),
                )
            },
        )
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(ui.dp(20), ui.dp(12), ui.dp(20), ui.dp(16))
        }
        backButton = ui.outlinedButton(getString(R.string.action_back)) {
            if (index > 0) goTo(index - 1)
        }
        primaryButton = ui.filledButton(getString(R.string.action_continue)) {
            currentStep().onPrimary()
        }
        row.addView(backButton)
        row.addView(primaryButton)
        wrapper.addView(row)
        return wrapper
    }

    private fun buildSteps() {
        val savedWelcome = prefs.getBoolean(STAGE_WELCOME, false)
        val firstRun = !savedWelcome &&
            !prefs.contains(STAGE_PROBE) &&
            !prefs.contains(STAGE_PHANTOM) &&
            !prefs.contains(STAGE_ROOTFS) &&
            !prefs.contains(STAGE_LAUNCH)
        val wanted = intent.getStringExtra(EXTRA_START_STEP)
        if (firstRun && wanted.isNullOrEmpty()) {
            steps += SetupStepWelcome(this)
        }
        if (wanted != ID_WELCOME) {
            steps += SetupStepDevice(this)
            if (Build.VERSION.SDK_INT >= 32) {
                steps += SetupStepPhantom(this)
            }
            rootfsStep = SetupStepRootfs(this)
            steps += rootfsStep!!
            readyStep = SetupStepReady(this)
            steps += readyStep!!
        } else {
            steps += SetupStepWelcome(this)
        }
    }

    private fun resolveStartIndex(): Int {
        val wanted = intent.getStringExtra(EXTRA_START_STEP)
        if (!wanted.isNullOrEmpty()) {
            val found = steps.indexOfFirst { it.id == wanted }
            if (found >= 0) return found
        }
        if (steps.firstOrNull()?.id == ID_WELCOME) return 0
        return when {
            !prefs.getBoolean(STAGE_PROBE, false) -> indexOf(ID_DEVICE)
            Build.VERSION.SDK_INT >= 32 &&
                !prefs.getBoolean(STAGE_PHANTOM, false) -> indexOf(ID_PHANTOM)
            !prefs.getBoolean(STAGE_ROOTFS, false) && !RootfsManager.isInstalled(this) ->
                indexOf(ID_ROOTFS)
            else -> indexOf(ID_READY)
        }.coerceAtLeast(0)
    }

    private fun indexOf(id: String): Int {
        val found = steps.indexOfFirst { it.id == id }
        return if (found >= 0) found else steps.lastIndex.coerceAtLeast(0)
    }

    private fun currentStep(): WizardStep = steps[index]

    fun currentStepOrNull(): WizardStep? = steps.getOrNull(index)

    private fun goTo(newIndex: Int) {
        if (newIndex !in steps.indices) return
        if (steps.isNotEmpty() && index in steps.indices && steps[index].id != null) {
            // onLeave only after the first screen has been entered.
            if (index != newIndex && stepViews.containsKey(steps[index].id)) {
                steps[index].onLeave()
            }
        }
        index = newIndex
        val step = currentStep()
        val view = stepViews[step.id] ?: step.createView().also {
            stepViews[step.id] = it
            contentHost.addView(
                it,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                ),
            )
        }
        for ((id, existing) in stepViews) {
            existing.visibility = if (id == step.id) View.VISIBLE else View.GONE
        }
        step.onEnter()
        updateNavigation()
    }

    fun goNext() {
        if (index < steps.lastIndex) goTo(index + 1)
    }

    fun updateNavigation() {
        val step = currentStep()
        val isWelcome = step.id == ID_WELCOME
        header.visibility = if (isWelcome) View.GONE else View.VISIBLE
        if (!isWelcome) {
            val flowIndex = steps.filter { it.id != ID_WELCOME }.indexOf(step) + 1
            val total = steps.count { it.id != ID_WELCOME }
            stepLabel.text = getString(R.string.step_of, flowIndex, total)
            progressBar.max = total.coerceAtLeast(1)
            progressBar.setProgressCompat(flowIndex, true)
        }
        primaryButton.text = getString(step.primaryLabelRes)
        primaryButton.isEnabled = step.isPrimaryEnabled()
        val showBack = index > 0
        backButton.visibility = if (showBack) View.VISIBLE else View.GONE
        val backParams = backButton.layoutParams as LinearLayout.LayoutParams
        val primaryParams = primaryButton.layoutParams as LinearLayout.LayoutParams
        backParams.width = if (showBack) 0 else ViewGroup.LayoutParams.MATCH_PARENT
        backParams.weight = 1f
        backParams.setMarginEnd(ui.dp(8))
        backParams.topMargin = 0
        primaryParams.width = if (showBack) 0 else ViewGroup.LayoutParams.MATCH_PARENT
        primaryParams.weight = 1f
        primaryParams.setMarginStart(if (showBack) ui.dp(8) else 0)
        primaryParams.topMargin = 0
        backButton.layoutParams = backParams
        primaryButton.layoutParams = primaryParams
    }

    fun setCheckpoint(stage: String, done: Boolean) {
        prefs.edit().putBoolean(stage, done).apply()
    }

    fun hasCheckpoint(stage: String): Boolean = prefs.getBoolean(stage, false)

    fun launchRootfsPicker(useFileManager: Boolean) {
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
        } catch (_: ActivityNotFoundException) {
            if (!useFileManager) {
                launchRootfsPicker(useFileManager = true)
            } else {
                toast(getString(R.string.rootfs_error_file))
            }
        }
    }

    fun launchSharedFolderPicker() {
        pickSharedFolder.launch(null)
    }

    fun launchMain() {
        setCheckpoint(STAGE_LAUNCH, true)
        startActivity(Intent(this, MainActivity::class.java))
        finish()
    }

    fun ui(): Ui = ui

    fun toast(message: String) {
        ui.toast(message)
    }

    companion object {
        const val PREFS = "tryparch-setup"
        const val STAGE_WELCOME = "stage0_welcome"
        const val STAGE_PROBE = "stage1_probe"
        const val STAGE_PHANTOM = "stage2_phantom"
        const val STAGE_ROOTFS = "stage3_rootfs"
        const val STAGE_LAUNCH = "stage5_launch"

        const val ID_WELCOME = "welcome"
        const val ID_DEVICE = "device"
        const val ID_PHANTOM = "phantom"
        const val ID_ROOTFS = "rootfs"
        const val ID_READY = "ready"

        const val EXTRA_START_STEP = "start_step"

        /** Stable asset name across releases, so /latest/ always works. */
        const val DEFAULT_ROOTFS_URL =
            "https://github.com/parchlinux/tryparch-apk/releases/latest/" +
                "download/tryparch-rootfs-aarch64.tar.zst"

        const val ADB_PHANTOM_COMMAND =
            "adb shell settings put global settings_enable_monitor_phantom_procs false"

        private val ROOTFS_MIME_TYPES = arrayOf(
            "application/octet-stream",
            "application/zstd",
            "application/x-zstd",
            "application/x-tar",
            "*/*",
        )
    }
}

abstract class WizardStep(protected val wizard: SetupWizardActivity) {
    abstract val id: String
    abstract fun createView(): View
    @get:StringRes open val primaryLabelRes: Int = R.string.action_continue
    open fun onEnter() {}
    open fun onLeave() {}
    open fun onPrimary() = wizard.goNext()
    open fun isPrimaryEnabled(): Boolean = true
}
