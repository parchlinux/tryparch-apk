// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Intent
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView
import com.google.android.material.progressindicator.LinearProgressIndicator
import java.io.IOException
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

/** Screen 4: automatic quick check, simple options and launch. */
class SetupStepReady(private val host: SetupWizardActivity) : WizardStep(host) {

    override val id: String = SetupWizardActivity.ID_READY
    override val primaryLabelRes: Int = R.string.action_launch

    private lateinit var checkingContainer: LinearLayout
    private lateinit var successContainer: LinearLayout
    private lateinit var errorContainer: LinearLayout
    private lateinit var errorText: TextView
    private lateinit var technicalText: TextView
    private lateinit var errorDetails: CollapsibleSection
    private lateinit var sharedStatus: TextView
    private lateinit var removeSharedButton: com.google.android.material.button.MaterialButton

    @Volatile private var preflightRunning = false
    private var preflightPassed = false
    private var preflightLog = ""
    private var lastSimpleError = ""

    override fun createView(): View {
        val ui = wizard.ui()
        val (scroll, column) = ui.scrollColumn()

        checkingContainer = buildChecking()
        successContainer = buildSuccess()
        errorContainer = buildError()
        column.addView(checkingContainer)
        column.addView(successContainer)
        column.addView(errorContainer)
        showChecking()
        return scroll
    }

    private fun buildChecking(): LinearLayout {
        val ui = wizard.ui()
        val box = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, ui.dp(28), 0, ui.dp(16))
        }
        box.addView(
            ui.text(
                wizard.getString(R.string.ready_title),
                24f,
                bold = true,
            ),
        )
        val progress = LinearProgressIndicator(wizard).apply {
            isIndeterminate = true
            setIndicatorColor(ui.color(R.color.md_theme_primary))
            setTrackColor(ui.color(R.color.md_theme_surfaceVariant))
            trackThickness = ui.dp(6)
        }
        box.addView(
            progress,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = ui.dp(20) },
        )
        box.addView(
            ui.text(
                wizard.getString(R.string.ready_checking),
                15f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                topMarginDp = 14,
            ),
        )
        return box
    }

    private fun buildSuccess(): LinearLayout {
        val ui = wizard.ui()
        val box = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        box.addView(
            ui.text("✓", 54f, colorRes = R.color.status_success, bold = true).apply {
                gravity = Gravity.CENTER
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { topMargin = ui.dp(8) }
            },
        )
        box.addView(
            ui.text(
                wizard.getString(R.string.ready_ok_title),
                22f,
                bold = true,
            ).apply {
                gravity = Gravity.CENTER
                setPadding(0, ui.dp(10), 0, 0)
            },
        )
        box.addView(
            ui.text(
                wizard.getString(R.string.ready_ok_subtitle),
                15f,
                colorRes = R.color.md_theme_onSurfaceVariant,
            ).apply {
                gravity = Gravity.CENTER
                setPadding(0, ui.dp(8), 0, ui.dp(16))
            },
        )

        val initial = ui.collapsible(wizard.getString(R.string.ready_initial_settings)) { body ->
            body.addView(
                ui.switchWithDescription(
                    wizard.getString(R.string.setting_performance),
                    wizard.getString(R.string.setting_performance_desc),
                    TryParchSettings.isPerformanceMode(wizard),
                ) { enabled ->
                    TryParchSettings.setPerformanceMode(wizard, enabled)
                },
            )
            body.addView(
                ui.switchWithDescription(
                    wizard.getString(R.string.setting_gpu),
                    wizard.getString(R.string.setting_gpu_desc),
                    TryParchSettings.isGpuAcceleration(wizard),
                ) { enabled ->
                    TryParchSettings.setGpuAcceleration(wizard, enabled)
                },
            )
            body.addView(
                ui.text(
                    wizard.getString(R.string.setting_shared),
                    15f,
                    bold = true,
                    topMarginDp = 12,
                ),
            )
            sharedStatus = ui.text(
                "",
                14f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                topMarginDp = 4,
            )
            body.addView(sharedStatus)
            body.addView(
                ui.tonalButton(wizard.getString(R.string.action_choose_shared)) {
                    wizard.launchSharedFolderPicker()
                },
            )
            removeSharedButton = ui.outlinedButton(
                wizard.getString(R.string.action_remove_shared),
            ) { removeSharedFolder() }
            body.addView(removeSharedButton)
        }
        box.addView(initial.root)
        refreshSharedFolder()
        return box
    }

    private fun buildError(): LinearLayout {
        val ui = wizard.ui()
        val box = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        box.addView(
            ui.text(
                wizard.getString(R.string.ready_fail_title),
                22f,
                colorRes = R.color.md_theme_error,
                bold = true,
                topMarginDp = 8,
            ),
        )
        errorText = ui.text("", 15f, topMarginDp = 8)
        box.addView(errorText)
        box.addView(
            ui.filledButton(wizard.getString(R.string.action_retry)) { runPreflight() },
        )
        box.addView(
            ui.tonalButton(wizard.getString(R.string.action_launch)) {
                wizard.launchMain()
            },
        )
        box.addView(
            ui.outlinedButton(wizard.getString(R.string.action_copy_report)) { copyReport() },
        )
        errorDetails = ui.collapsible(wizard.getString(R.string.ready_show_output)) { body ->
            technicalText = ui.text(
                "",
                12f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                monospace = true,
                selectable = true,
                topMarginDp = 8,
            )
            body.addView(technicalText)
        }
        box.addView(errorDetails.root)
        return box
    }

    override fun onEnter() {
        refreshSharedFolder()
        if (RootfsManager.isInstalled(wizard)) {
            runPreflight()
        } else {
            showError(
                wizard.getString(R.string.ready_need_rootfs),
                "Rootfs is not installed.",
            )
        }
    }

    override fun isPrimaryEnabled(): Boolean =
        preflightPassed && !preflightRunning && RootfsManager.isInstalled(wizard)

    override fun onPrimary() {
        if (isPrimaryEnabled()) {
            wizard.launchMain()
        }
    }

    fun refreshSharedFolder() {
        if (!::sharedStatus.isInitialized) return
        val hasFolder = SharedFolderManager.treeUri(wizard) != null
        sharedStatus.text = wizard.getString(
            if (hasFolder) R.string.setting_shared_set else R.string.setting_shared_none,
        )
        sharedStatus.setTextColor(
            wizard.ui().color(
                if (hasFolder) R.color.status_success else R.color.md_theme_onSurfaceVariant,
            ),
        )
        removeSharedButton.visibility = if (hasFolder) View.VISIBLE else View.GONE
    }

    private fun removeSharedFolder() {
        val uri = SharedFolderManager.treeUri(wizard)
        SharedFolderManager.clearTreeUri(wizard)
        if (uri != null) {
            try {
                wizard.contentResolver.releasePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION or
                        Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
                )
            } catch (_: Exception) {
                // The grant may already be gone.
            }
        }
        refreshSharedFolder()
        wizard.toast(wizard.getString(R.string.shared_remove_toast))
    }

    private fun showChecking() {
        if (!::checkingContainer.isInitialized) return
        checkingContainer.visibility = View.VISIBLE
        successContainer.visibility = View.GONE
        errorContainer.visibility = View.GONE
        wizard.updateNavigation()
    }

    private fun showSuccess() {
        checkingContainer.visibility = View.GONE
        successContainer.visibility = View.VISIBLE
        errorContainer.visibility = View.GONE
        wizard.updateNavigation()
    }

    private fun showError(simple: String, report: String) {
        lastSimpleError = simple
        preflightLog = report
        if (!::checkingContainer.isInitialized) return
        checkingContainer.visibility = View.GONE
        successContainer.visibility = View.GONE
        errorContainer.visibility = View.VISIBLE
        errorText.text = simple
        technicalText.text = report.takeLast(6000)
        errorDetails.setOpen(false)
        wizard.updateNavigation()
    }

    private fun copyReport() {
        val report = preflightLog.ifBlank {
            wizard.getString(R.string.ready_fail_title) + "\n" + lastSimpleError
        }
        wizard.ui().copyToClipboard("tryparch preflight", report)
        wizard.toast(wizard.getString(R.string.ready_copy_done))
    }

    /**
     * Preflight: spawn parch-shim with the exact session arguments but a
     * shell one-liner instead of parch-session-init. Isolates seccomp,
     * exec and rootfs failures from Phosh and GPU failures.
     */
    private fun runPreflight() {
        if (preflightRunning) return
        if (!RootfsManager.isInstalled(wizard)) {
            showError(
                wizard.getString(R.string.ready_need_rootfs),
                "Rootfs is not installed.",
            )
            return
        }
        preflightRunning = true
        preflightPassed = false
        showChecking()
        wizard.updateNavigation()
        thread(name = "tryparch-preflight") {
            val started = System.currentTimeMillis()
            var output = ""
            var exitCode: Int? = null
            var timedOut = false
            try {
                val runtimeDir = RootfsManager.ensureRuntimeDir(wizard)
                val sharedDir = SharedFolderManager.sharedDir(wizard)
                val builder = ProcessBuilder(
                    RootfsManager.shimPath(wizard),
                    "--rootfs", RootfsManager.rootfsDir(wizard).absolutePath,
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
                ).redirectErrorStream(true)
                builder.environment().apply {
                    put("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin")
                    put("HOME", "/home/parch")
                    put("USER", "parch")
                    put("LOGNAME", "parch")
                    put("XDG_RUNTIME_DIR", "/run/user/1000")
                }
                val process = builder.start()
                val captured = StringBuffer()
                val reader = thread(name = "tryparch-preflight-io") {
                    // On timeout destroyForcibly() closes the stream under
                    // this blocked read, which then throws. Keep what was
                    // read so far: it is the diagnostic the user needs.
                    try {
                        val input = process.inputStream.bufferedReader()
                        val chunk = CharArray(4096)
                        while (true) {
                            val count = input.read(chunk)
                            if (count < 0) break
                            captured.append(chunk, 0, count)
                        }
                    } catch (_: IOException) {
                    }
                }
                if (process.waitFor(15, TimeUnit.SECONDS)) {
                    exitCode = process.exitValue()
                } else {
                    timedOut = true
                    process.destroyForcibly()
                    process.waitFor(2, TimeUnit.SECONDS)
                }
                reader.join(2000)
                output = captured.toString()
            } catch (e: Exception) {
                output += "\n[preflight spawn failed: ${e.javaClass.simpleName}: ${e.message}]"
            }
            val elapsed = (System.currentTimeMillis() - started) / 1000.0
            val passed = exitCode == 0 && output.contains("TRYPARCH_PREFLIGHT_OK")
            val header = buildString {
                appendLine(
                    "tryparch preflight: " + if (passed) "PASS" else "FAIL",
                )
                appendLine(
                    "exit=${exitCode ?: "none"} timedOut=$timedOut " +
                        "elapsed=${"%.1f".format(elapsed)}s",
                )
                appendLine(DeviceProbe.run(wizard).summary())
                appendLine("--- shim output ---")
            }
            val log = header + output
            wizard.runOnUiThread {
                preflightRunning = false
                preflightPassed = passed
                preflightLog = log
                if (passed) {
                    showSuccess()
                } else {
                    val simple = when {
                        timedOut -> wizard.getString(R.string.ready_fail_timeout)
                        exitCode == null -> wizard.getString(R.string.ready_fail_spawn)
                        else -> wizard.getString(R.string.ready_fail_exit, exitCode)
                    }
                    showError(simple, log)
                }
                wizard.updateNavigation()
            }
        }
    }
}
