// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.view.View
import android.widget.LinearLayout

/** Screen 1: friendly device check with a compact status list. */
class SetupStepDevice(private val host: SetupWizardActivity) : WizardStep(host) {

    override val id: String = SetupWizardActivity.ID_DEVICE

    private var supported = false
    private lateinit var rows: LinearLayout
    private lateinit var unsupportedCard: LinearLayout
    private lateinit var technicalText: android.widget.TextView

    override fun createView(): View {
        val ui = wizard.ui()
        val (scroll, column) = ui.scrollColumn()
        ui.headline(column, R.string.device_title, R.string.device_subtitle)

        rows = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
        }
        column.addView(rows)

        val errorCard = ui.card().apply {
            setCardBackgroundColor(ui.color(R.color.status_error_container))
            strokeColor = ui.color(R.color.status_error_container)
            setPadding(ui.dp(18), ui.dp(16), ui.dp(18), ui.dp(16))
        }
        val errorTitle = ui.text(
            wizard.getString(R.string.device_unsupported_title),
            17f,
            colorRes = R.color.status_on_error_container,
            bold = true,
        )
        val errorBody = ui.text(
            wizard.getString(R.string.device_unsupported_body),
            14f,
            colorRes = R.color.status_on_error_container,
            topMarginDp = 6,
        )
        errorCard.addView(errorTitle)
        errorCard.addView(errorBody)
        unsupportedCard = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
            addView(errorCard, errorCard.layoutParams)
            visibility = View.GONE
        }
        column.addView(unsupportedCard)

        column.addView(
            ui.tonalButton(wizard.getString(R.string.action_check_again)) { runProbe() },
        )

        val technical = ui.collapsible(wizard.getString(R.string.action_show_details)) { body ->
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
        column.addView(technical.root)
        return scroll
    }

    override fun onEnter() {
        runProbe()
    }

    private fun runProbe() {
        val ui = wizard.ui()
        val probe = DeviceProbe.run(wizard)
        rows.removeAllViews()

        val hardOk = probe.isArm64 && probe.sdkInt >= 30 &&
            probe.freeStorageBytes >= 2_000_000_000L
        supported = hardOk

        rows.addView(
            ui.statusRow(
                if (probe.isArm64) "✓" else "✕",
                if (probe.isArm64) R.color.status_success else R.color.status_error,
                wizard.getString(R.string.device_cpu_label),
                wizard.getString(
                    if (probe.isArm64) R.string.device_cpu_ok else R.string.device_cpu_bad,
                ),
            ),
        )
        val androidOk = probe.sdkInt >= 30
        rows.addView(
            ui.statusRow(
                if (androidOk) "✓" else "✕",
                if (androidOk) R.color.status_success else R.color.status_error,
                wizard.getString(R.string.device_android_label),
                wizard.getString(
                    if (androidOk) R.string.device_android_ok else R.string.device_android_bad,
                    probe.androidRelease,
                ),
            ),
        )
        val ramOk = probe.totalRamBytes >= 3_500_000_000L
        val ramGb = formatGb(probe.totalRamBytes)
        rows.addView(
            ui.statusRow(
                if (ramOk) "✓" else "!",
                if (ramOk) R.color.status_success else R.color.status_warning,
                wizard.getString(R.string.device_ram_label),
                wizard.getString(
                    if (ramOk) R.string.device_ram_ok else R.string.device_ram_warn,
                    ramGb,
                ),
            ),
        )
        val storageGb = formatGb(probe.freeStorageBytes)
        val storageIcon: String
        val storageColor: Int
        val storageMessage: String
        when {
            probe.freeStorageBytes >= 4_000_000_000L -> {
                storageIcon = "✓"
                storageColor = R.color.status_success
                storageMessage = wizard.getString(R.string.device_storage_ok, storageGb)
            }
            probe.freeStorageBytes >= 2_000_000_000L -> {
                storageIcon = "!"
                storageColor = R.color.status_warning
                storageMessage = wizard.getString(R.string.device_storage_warn, storageGb)
            }
            else -> {
                storageIcon = "✕"
                storageColor = R.color.status_error
                storageMessage = wizard.getString(R.string.device_storage_bad, storageGb)
            }
        }
        rows.addView(
            ui.statusRow(
                storageIcon,
                storageColor,
                wizard.getString(R.string.device_storage_label),
                storageMessage,
            ),
        )
        rows.addView(
            ui.statusRow(
                if (probe.hasVulkan) "✓" else "!",
                if (probe.hasVulkan) R.color.status_success else R.color.status_warning,
                wizard.getString(R.string.device_gpu_label),
                wizard.getString(
                    if (probe.hasVulkan) R.string.device_gpu_ok else R.string.device_gpu_warn,
                ),
            ),
        )
        unsupportedCard.visibility = if (hardOk) View.GONE else View.VISIBLE
        technicalText.text = probe.summary()
        wizard.setCheckpoint(SetupWizardActivity.STAGE_PROBE, hardOk)
        wizard.updateNavigation()
    }

    override fun isPrimaryEnabled(): Boolean = supported

    override fun onPrimary() {
        if (supported) {
            wizard.setCheckpoint(SetupWizardActivity.STAGE_PROBE, true)
            wizard.goNext()
        }
    }

    private fun formatGb(bytes: Long): String =
        String.format("%.1f GB", bytes / 1_000_000_000.0)
}
