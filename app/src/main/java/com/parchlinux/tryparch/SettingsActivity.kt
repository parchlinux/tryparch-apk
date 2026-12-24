// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import com.google.android.material.button.MaterialButton
import java.io.File

/** Post-setup settings: compact, friendly and always reachable. */
class SettingsActivity : AppCompatActivity() {

    private lateinit var ui: Ui
    private lateinit var sharedStatus: TextView
    private lateinit var removeSharedButton: MaterialButton
    private lateinit var healthStatus: TextView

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
                refreshShared()
                toast(getString(R.string.shared_set_toast))
            }
        }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        title = getString(R.string.settings_title)
        ui = Ui(this)

        val (scroll, column) = ui.scrollColumn()
        column.addView(ui.text(getString(R.string.settings_title), 26f, bold = true))
        column.addView(ui.spacer(12))

        column.addView(section(R.string.settings_display_section) { body ->
            body.addView(
                ui.switchWithDescription(
                    getString(R.string.setting_performance),
                    getString(R.string.setting_performance_desc),
                    TryParchSettings.isPerformanceMode(this),
                ) { enabled ->
                    TryParchSettings.setPerformanceMode(this, enabled)
                },
            )
            body.addView(
                ui.switchWithDescription(
                    getString(R.string.setting_gpu),
                    getString(R.string.setting_gpu_desc),
                    TryParchSettings.isGpuAcceleration(this),
                ) { enabled ->
                    TryParchSettings.setGpuAcceleration(this, enabled)
                },
            )
        })

        column.addView(section(R.string.settings_shared_section) { body ->
            body.addView(
                ui.text(
                    getString(R.string.settings_shared_desc),
                    14f,
                    colorRes = R.color.md_theme_onSurfaceVariant,
                ),
            )
            sharedStatus = ui.text("", 14f, topMarginDp = 8)
            body.addView(sharedStatus)
            body.addView(
                ui.tonalButton(getString(R.string.action_choose_shared)) {
                    pickSharedFolder.launch(null)
                },
            )
            removeSharedButton = ui.outlinedButton(
                getString(R.string.action_remove_shared),
            ) { removeSharedFolder() }
            body.addView(removeSharedButton)
            refreshShared()
        })

        column.addView(section(R.string.settings_system_section) { body ->
            body.addView(
                ui.tonalButton(getString(R.string.settings_health_check)) {
                    runHealthCheck()
                },
            )
            healthStatus = ui.text("", 14f, topMarginDp = 8).apply {
                visibility = View.GONE
            }
            body.addView(healthStatus)
            body.addView(
                ui.outlinedButton(getString(R.string.settings_change_rootfs)) {
                    startActivity(
                        Intent(this@SettingsActivity, SetupWizardActivity::class.java)
                            .putExtra(
                                SetupWizardActivity.EXTRA_START_STEP,
                                SetupWizardActivity.ID_ROOTFS,
                            ),
                    )
                },
            )
        })

        column.addView(section(R.string.settings_diagnostics_section) { body ->
            body.addView(
                ui.tonalButton(getString(R.string.settings_copy_log)) {
                    copyLatestSessionLog()
                },
            )
            body.addView(
                ui.outlinedButton(getString(R.string.settings_reopen_setup)) {
                    startActivity(
                        Intent(this@SettingsActivity, SetupWizardActivity::class.java)
                            .putExtra(
                                SetupWizardActivity.EXTRA_START_STEP,
                                SetupWizardActivity.ID_DEVICE,
                            ),
                    )
                },
            )
        })

        setContentView(scroll)
    }

    private fun section(titleRes: Int, fill: (LinearLayout) -> Unit): LinearLayout {
        val card = ui.card().apply {
            setPadding(ui.dp(18), ui.dp(16), ui.dp(18), ui.dp(16))
        }
        card.addView(
            ui.text(
                getString(titleRes),
                17f,
                colorRes = R.color.md_theme_primary,
                bold = true,
            ),
        )
        val body = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
        }
        fill(body)
        card.addView(body)
        val wrapper = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            addView(card)
        }
        return wrapper
    }

    private fun refreshShared() {
        val hasFolder = SharedFolderManager.treeUri(this) != null
        sharedStatus.text = getString(
            if (hasFolder) R.string.setting_shared_set else R.string.setting_shared_none,
        )
        sharedStatus.setTextColor(
            ui.color(
                if (hasFolder) R.color.status_success else R.color.md_theme_onSurfaceVariant,
            ),
        )
        removeSharedButton.visibility = if (hasFolder) View.VISIBLE else View.GONE
    }

    private fun removeSharedFolder() {
        val uri = SharedFolderManager.treeUri(this)
        SharedFolderManager.clearTreeUri(this)
        if (uri != null) {
            try {
                contentResolver.releasePersistableUriPermission(
                    uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION or
                        Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
                )
            } catch (_: Exception) {
                // The grant may already be gone.
            }
        }
        refreshShared()
        toast(getString(R.string.shared_remove_toast))
    }

    private fun runHealthCheck() {
        val rootfs = RootfsManager.rootfsDir(this)
        val healthy = RootfsManager.isInstalled(this) &&
            File(RootfsManager.shimPath(this)).isFile &&
            File(rootfs, "usr/local/bin/parch-session-init").isFile &&
            File(rootfs, "usr/bin/phoc").exists()
        healthStatus.visibility = View.VISIBLE
        healthStatus.text = getString(
            if (healthy) R.string.settings_health_ok else R.string.settings_health_bad,
        )
        healthStatus.setTextColor(
            ui.color(if (healthy) R.color.status_success else R.color.status_error),
        )
    }

    private fun copyLatestSessionLog() {
        val file = File(RootfsManager.runtimeDir(this), "session.log")
        if (!file.isFile) {
            toast(getString(R.string.settings_log_missing))
            return
        }
        val text = try {
            val length = file.length()
            val skip = (length - 64 * 1024).coerceAtLeast(0)
            file.inputStream().use { input ->
                input.skip(skip)
                input.readBytes().toString(Charsets.UTF_8)
            }.ifBlank { "(session log is empty)" }
        } catch (e: Exception) {
            "(could not read session log: ${e.message})"
        }
        ui.copyToClipboard("tryparch session log", text)
        toast(getString(R.string.settings_log_copied))
    }

    private fun toast(message: String) = ui.toast(message)
}
