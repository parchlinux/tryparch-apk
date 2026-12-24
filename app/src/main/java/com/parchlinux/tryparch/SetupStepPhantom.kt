// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.ActivityNotFoundException
import android.content.Intent
import android.os.Build
import android.provider.Settings
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView

/** Screen 2: the one-time child process limit, only on Android 12+. */
class SetupStepPhantom(private val host: SetupWizardActivity) : WizardStep(host) {

    override val id: String = SetupWizardActivity.ID_PHANTOM

    private lateinit var statusView: TextView
    private var done = false

    override fun createView(): View {
        val ui = wizard.ui()
        val (scroll, column) = ui.scrollColumn()
        ui.headline(column, R.string.phantom_title, R.string.phantom_intro)

        val card = ui.card().apply {
            setPadding(ui.dp(18), ui.dp(16), ui.dp(18), ui.dp(16))
        }
        if (Build.VERSION.SDK_INT >= 33) {
            card.addView(stepLine(ui, R.string.phantom_step_1))
            card.addView(stepLine(ui, R.string.phantom_step_2, top = 10))
            card.addView(stepLine(ui, R.string.phantom_step_3, top = 10))
            card.addView(
                ui.filledButton(wizard.getString(R.string.action_open_developer)) {
                    openDeveloperSettings()
                },
            )
            card.addView(
                ui.tonalButton(wizard.getString(R.string.action_done)) { markDone() },
            )
        } else {
            card.addView(
                ui.text(wizard.getString(R.string.phantom_android12_intro), 15f),
            )
            val commandBox = TextView(wizard).apply {
                text = SetupWizardActivity.ADB_PHANTOM_COMMAND
                textSize = 13f
                typeface = android.graphics.Typeface.MONOSPACE
                setTextIsSelectable(true)
                setTextColor(ui.color(R.color.md_theme_onSurface))
                setBackgroundColor(ui.color(R.color.md_theme_surfaceContainerHigh))
                setPadding(ui.dp(12), ui.dp(12), ui.dp(12), ui.dp(12))
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { topMargin = ui.dp(12) }
            }
            card.addView(commandBox)
            card.addView(
                ui.tonalButton(wizard.getString(R.string.action_copy_command)) {
                    ui.copyToClipboard("tryparch adb", SetupWizardActivity.ADB_PHANTOM_COMMAND)
                    wizard.toast(wizard.getString(R.string.phantom_command_copied))
                },
            )
            card.addView(
                ui.tonalButton(wizard.getString(R.string.action_done)) { markDone() },
            )
        }
        column.addView(card)

        statusView = ui.text("", 15f, topMarginDp = 4)
        column.addView(
            statusView,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = ui.dp(8) },
        )
        val skip = ui.textButton(wizard.getString(R.string.action_skip)) {
            wizard.setCheckpoint(SetupWizardActivity.STAGE_PHANTOM, false)
            wizard.toast(wizard.getString(R.string.phantom_skip_warning))
            wizard.goNext()
        }
        skip.layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
        column.addView(skip, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = ui.dp(4) })
        refreshStatus()
        return scroll
    }

    private fun stepLine(ui: Ui, textRes: Int, top: Int = 0): TextView =
        ui.text(
            wizard.getString(textRes),
            15f,
            topMarginDp = top,
        ).apply {
            gravity = Gravity.START
        }

    override fun onEnter() {
        refreshStatus()
    }

    private fun markDone() {
        wizard.setCheckpoint(SetupWizardActivity.STAGE_PHANTOM, true)
        refreshStatus()
    }

    private fun refreshStatus() {
        val ui = wizard.ui()
        done = wizard.hasCheckpoint(SetupWizardActivity.STAGE_PHANTOM)
        statusView.text = wizard.getString(
            if (done) R.string.phantom_done else R.string.phantom_not_done,
        )
        statusView.setTextColor(
            ui.color(if (done) R.color.status_success else R.color.status_warning),
        )
        wizard.updateNavigation()
    }

    private fun openDeveloperSettings() {
        try {
            wizard.startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS))
        } catch (_: ActivityNotFoundException) {
            wizard.toast(wizard.getString(R.string.phantom_dev_unavailable))
        } catch (_: Exception) {
            wizard.toast(wizard.getString(R.string.phantom_dev_unavailable))
        }
    }

    override fun onPrimary() {
        if (!wizard.hasCheckpoint(SetupWizardActivity.STAGE_PHANTOM)) {
            wizard.toast(wizard.getString(R.string.phantom_skip_warning))
        }
        wizard.goNext()
    }
}
