// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.graphics.Typeface
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.annotation.ColorRes
import androidx.annotation.StringRes
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import com.google.android.material.button.MaterialButton
import com.google.android.material.card.MaterialCardView
import com.google.android.material.switchmaterial.SwitchMaterial
import com.google.android.material.textfield.TextInputEditText
import com.google.android.material.textfield.TextInputLayout

/**
 * Small programmatic Material 3 helpers shared by the setup wizard,
 * settings and the boot overlay. Keeps the activity files focused on
 * behaviour instead of dp/padding boilerplate.
 */
class Ui(private val activity: AppCompatActivity) {

    fun dp(value: Int): Int =
        (value * activity.resources.displayMetrics.density).toInt()

    fun color(@ColorRes res: Int): Int = ContextCompat.getColor(activity, res)

    fun text(
        value: String,
        sizeSp: Float = 15f,
        @ColorRes colorRes: Int = R.color.md_theme_onSurface,
        bold: Boolean = false,
        monospace: Boolean = false,
        selectable: Boolean = false,
        topMarginDp: Int = 0,
    ): TextView = TextView(activity).apply {
        text = value
        textSize = sizeSp
        setLineSpacing(0f, 1.2f)
        if (bold) setTypeface(typeface, Typeface.BOLD)
        if (monospace) typeface = Typeface.MONOSPACE
        if (selectable) setTextIsSelectable(true)
        setTextColor(color(colorRes))
        if (topMarginDp > 0) setPadding(0, dp(topMarginDp), 0, 0)
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
    }

    fun spacer(heightDp: Int): View = View(activity).apply {
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            dp(heightDp),
        )
    }

    fun scrollColumn(): Pair<ScrollView, LinearLayout> {
        val column = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(12), dp(20), dp(24))
        }
        val scroll = ScrollView(activity).apply {
            isFillViewport = false
            addView(
                column,
                ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ),
            )
        }
        return scroll to column
    }

    fun headline(
        column: LinearLayout,
        @StringRes titleRes: Int,
        @StringRes subtitleRes: Int? = null,
    ) {
        column.addView(text(activity.getString(titleRes), 24f, bold = true))
        if (subtitleRes != null) {
            column.addView(
                text(
                    activity.getString(subtitleRes),
                    15f,
                    colorRes = R.color.md_theme_onSurfaceVariant,
                    topMarginDp = 8,
                ).apply { setPadding(0, dp(8), 0, dp(12)) },
            )
        } else {
            column.addView(spacer(12))
        }
    }

    fun card(): MaterialCardView = MaterialCardView(activity).apply {
        radius = dp(20).toFloat()
        cardElevation = 0f
        setCardBackgroundColor(color(R.color.md_theme_surfaceContainerLow))
        strokeWidth = dp(1)
        strokeColor = color(R.color.md_theme_outlineVariant)
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { bottomMargin = dp(12) }
    }

    /**
     * MaterialCardView extends FrameLayout, so adding multiple children
     * directly overlaps them. Always put card content inside the
     * returned vertical LinearLayout.
     */
    fun cardColumn(
        @ColorRes bgColorRes: Int = R.color.md_theme_surfaceContainerLow,
        @ColorRes strokeColorRes: Int = R.color.md_theme_outlineVariant,
        padH: Int = 18,
        padV: Int = 16,
    ): Pair<MaterialCardView, LinearLayout> {
        val card = card().apply {
            setCardBackgroundColor(color(bgColorRes))
            strokeColor = color(strokeColorRes)
            setContentPadding(dp(padH), dp(padV), dp(padH), dp(padV))
        }
        val body = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        }
        card.addView(body)
        return card to body
    }

    fun cardTitle(value: String, topMarginDp: Int = 0): TextView =
        text(value, 17f, bold = true, topMarginDp = topMarginDp)

    fun buttonLayout(marginTopDp: Int = 8): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = dp(marginTopDp) }

    private fun prepareButton(button: MaterialButton, label: String, onClick: () -> Unit) {
        button.text = label
        button.gravity = Gravity.CENTER
        button.minHeight = dp(48)
        button.minimumHeight = dp(48)
        button.layoutParams = buttonLayout()
        button.setOnClickListener { onClick() }
    }

    fun filledButton(label: String, onClick: () -> Unit): MaterialButton {
        val button = MaterialButton(activity)
        prepareButton(button, label, onClick)
        return button
    }

    fun tonalButton(label: String, onClick: () -> Unit): MaterialButton {
        val themed = android.view.ContextThemeWrapper(
            activity,
            com.google.android.material.R.style.Widget_Material3_Button_TonalButton,
        )
        val button = MaterialButton(themed)
        prepareButton(button, label, onClick)
        return button
    }

    fun outlinedButton(label: String, onClick: () -> Unit): MaterialButton {
        val button = MaterialButton(
            activity,
            null,
            com.google.android.material.R.attr.materialButtonOutlinedStyle,
        )
        prepareButton(button, label, onClick)
        return button
    }

    fun textButton(label: String, onClick: () -> Unit): MaterialButton {
        val themed = android.view.ContextThemeWrapper(
            activity,
            com.google.android.material.R.style.Widget_Material3_Button_TextButton,
        )
        val button = MaterialButton(themed)
        prepareButton(button, label, onClick)
        return button
    }

    fun input(
        parent: LinearLayout,
        hint: String,
        initial: String = "",
    ): TextInputEditText {
        val edit = TextInputEditText(activity).apply {
            setSingleLine(true)
            if (initial.isNotEmpty()) setText(initial)
        }
        val layout = TextInputLayout(
            activity,
            null,
            com.google.android.material.R.attr.textInputOutlinedStyle,
        ).apply {
            this.hint = hint
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(8) }
            addView(edit)
        }
        parent.addView(layout)
        return edit
    }

    fun switchWithDescription(
        title: String,
        description: String,
        checked: Boolean,
        onChange: (Boolean) -> Unit,
    ): LinearLayout {
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(4) }
        }
        val toggle = SwitchMaterial(activity).apply {
            text = title
            textSize = 15f
            minHeight = dp(48)
            isChecked = checked
            setPadding(0, 0, 0, 0)
            setOnCheckedChangeListener { _, enabled -> onChange(enabled) }
        }
        box.addView(toggle)
        box.addView(
            text(
                description,
                13f,
                colorRes = R.color.md_theme_onSurfaceVariant,
            ).apply { setPadding(0, 0, 0, dp(8)) },
        )
        return box
    }

    fun statusRow(
        icon: String,
        @ColorRes iconColorRes: Int,
        title: String,
        detail: String,
    ): LinearLayout {
        val row = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.TOP
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(8) }
        }
        val iconView = text(icon, 18f, colorRes = iconColorRes, bold = true).apply {
            layoutParams = LinearLayout.LayoutParams(dp(30), ViewGroup.LayoutParams.WRAP_CONTENT)
        }
        row.addView(iconView)
        val labels = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                0,
                ViewGroup.LayoutParams.WRAP_CONTENT,
                1f,
            )
        }
        labels.addView(text(title, 15f, bold = true))
        if (detail.isNotEmpty()) {
            labels.addView(
                text(
                    detail,
                    13f,
                    colorRes = if (iconColorRes == R.color.status_success) {
                        R.color.md_theme_onSurfaceVariant
                    } else {
                        iconColorRes
                    },
                ),
            )
        }
        row.addView(labels)
        return row
    }

    fun collapsible(
        label: String,
        initiallyOpen: Boolean = false,
        fill: (LinearLayout) -> Unit,
    ): CollapsibleSection {
        val root = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(4) }
        }
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            visibility = if (initiallyOpen) View.VISIBLE else View.GONE
        }
        val toggle = textButton(label) {}
        toggle.gravity = Gravity.START or Gravity.CENTER_VERTICAL
        toggle.layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
        val section = CollapsibleSection(root, toggle, content, label)
        toggle.setOnClickListener { section.setOpen(!section.open) }
        fill(content)
        root.addView(toggle)
        root.addView(content)
        section.setOpen(initiallyOpen)
        return section
    }

    fun toast(message: String) {
        Toast.makeText(activity, message, Toast.LENGTH_LONG).show()
    }

    fun copyToClipboard(label: String, value: String) {
        val clipboard =
            activity.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        clipboard.setPrimaryClip(ClipData.newPlainText(label, value))
    }
}

class CollapsibleSection(
    val root: LinearLayout,
    val toggle: MaterialButton,
    val content: LinearLayout,
    private val label: String,
) {
    var open: Boolean = false
        private set

    fun setOpen(value: Boolean) {
        open = value
        content.visibility = if (value) View.VISIBLE else View.GONE
        toggle.text = (if (value) "▾ " else "▸ ") + label
        toggle.contentDescription = label
    }
}
