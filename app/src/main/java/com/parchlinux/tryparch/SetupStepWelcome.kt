// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.LinearLayout

/** Screen 0: first-run welcome, shown only before any checkpoint exists. */
class SetupStepWelcome(private val host: SetupWizardActivity) : WizardStep(host) {

    override val id: String = SetupWizardActivity.ID_WELCOME
    override val primaryLabelRes: Int = R.string.action_start_setup

    override fun createView(): View {
        val ui = wizard.ui()
        val (scroll, column) = ui.scrollColumn()
        column.gravity = Gravity.CENTER_HORIZONTAL

        column.addView(ui.spacer(24))
        val logo = ImageView(wizard).apply {
            setImageResource(R.mipmap.ic_launcher)
            contentDescription = wizard.getString(R.string.app_name)
            adjustViewBounds = true
            layoutParams = LinearLayout.LayoutParams(ui.dp(96), ui.dp(96))
        }
        column.addView(logo)
        column.addView(ui.spacer(24))

        column.addView(
            ui.text(
                wizard.getString(R.string.welcome_title),
                26f,
                bold = true,
            ).apply {
                gravity = Gravity.CENTER
            },
        )
        column.addView(
            ui.text(
                wizard.getString(R.string.welcome_body),
                15f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                topMarginDp = 12,
            ).apply {
                gravity = Gravity.CENTER
            },
        )
        column.addView(ui.spacer(20))

        val card = ui.card().apply {
            setPadding(ui.dp(18), ui.dp(16), ui.dp(18), ui.dp(12))
        }
        val points = listOf(
            R.string.welcome_point_1,
            R.string.welcome_point_2,
            R.string.welcome_point_3,
        )
        for (point in points) {
            card.addView(
                ui.statusRow(
                    "✓",
                    R.color.status_success,
                    wizard.getString(point),
                    "",
                ).apply {
                    layoutParams = LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.WRAP_CONTENT,
                    ).apply { topMargin = ui.dp(10) }
                },
            )
        }
        column.addView(card)
        column.addView(ui.spacer(8))
        return scroll
    }

    override fun onPrimary() {
        wizard.setCheckpoint(SetupWizardActivity.STAGE_WELCOME, true)
        wizard.goNext()
    }
}
