// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.graphics.Typeface
import android.net.Uri
import android.provider.OpenableColumns
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView
import com.google.android.material.button.MaterialButton
import com.google.android.material.progressindicator.LinearProgressIndicator
import com.google.android.material.textfield.TextInputEditText
import java.io.File
import java.io.FileOutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.CancellationException
import java.util.concurrent.atomic.AtomicBoolean
import kotlin.concurrent.thread

/** Screen 3: get the system image by download or local file. */
class SetupStepRootfs(private val host: SetupWizardActivity) : WizardStep(host) {

    override val id: String = SetupWizardActivity.ID_ROOTFS

    private enum class State { OPTIONS, BUSY, ERROR, INSTALLED }

    private var state = State.OPTIONS
    private var replacing = false
    @Volatile private var busy = false
    @Volatile private var cancelCurrent: AtomicBoolean? = null

    private lateinit var optionsContainer: LinearLayout
    private lateinit var busyContainer: LinearLayout
    private lateinit var errorContainer: LinearLayout
    private lateinit var installedContainer: LinearLayout
    private lateinit var urlField: TextInputEditText
    private lateinit var shaField: TextInputEditText
    private lateinit var sizeLabel: TextView
    private lateinit var statusText: TextView
    private lateinit var progressDetail: TextView
    private lateinit var progress: LinearProgressIndicator
    private lateinit var cancelButton: MaterialButton
    private lateinit var errorText: TextView
    private lateinit var technicalText: TextView
    private lateinit var errorDetails: CollapsibleSection
    private var lastAction: (() -> Unit)? = null
    private var lastReport = ""

    override fun createView(): View {
        val ui = wizard.ui()
        val (scroll, column) = ui.scrollColumn()
        ui.headline(column, R.string.rootfs_title, R.string.rootfs_subtitle)

        installedContainer = buildInstalled()
        optionsContainer = buildOptions()
        busyContainer = buildBusy()
        errorContainer = buildError()
        column.addView(installedContainer)
        column.addView(optionsContainer)
        column.addView(busyContainer)
        column.addView(errorContainer)

        if (RootfsManager.isInstalled(wizard)) {
            showInstalled()
        } else {
            showOptions()
            probeDownloadSize()
        }
        return scroll
    }

    private fun buildInstalled(): LinearLayout {
        val ui = wizard.ui()
        val wrapper = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
        }
        val card = ui.card().apply {
            setCardBackgroundColor(ui.color(R.color.status_success_container))
            strokeColor = ui.color(R.color.status_success)
            setPadding(ui.dp(18), ui.dp(18), ui.dp(18), ui.dp(16))
        }
        card.addView(
            ui.text(
                wizard.getString(R.string.rootfs_installed_title),
                18f,
                colorRes = R.color.status_on_success_container,
                bold = true,
            ),
        )
        card.addView(
            ui.text(
                wizard.getString(R.string.rootfs_installed_desc),
                15f,
                colorRes = R.color.status_on_success_container,
                topMarginDp = 6,
            ),
        )
        wrapper.addView(card)
        wrapper.addView(
            ui.outlinedButton(wizard.getString(R.string.action_replace_image)) {
                if (!busy) {
                    replacing = true
                    showOptions()
                }
            },
        )
        return wrapper
    }

    private fun buildOptions(): LinearLayout {
        val ui = wizard.ui()
        val wrapper = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
        }

        val downloadCard = ui.card().apply {
            setPadding(ui.dp(18), ui.dp(16), ui.dp(18), ui.dp(16))
            isClickable = true
            isFocusable = true
            contentDescription = wizard.getString(R.string.rootfs_download_title)
            setOnClickListener { startDownload() }
        }
        downloadCard.addView(
            ui.text(
                wizard.getString(R.string.rootfs_download_title),
                17f,
                bold = true,
            ),
        )
        downloadCard.addView(
            ui.text(
                wizard.getString(R.string.rootfs_download_desc),
                14f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                topMarginDp = 6,
            ),
        )
        sizeLabel = ui.text(
            "",
            13f,
            colorRes = R.color.md_theme_onSurfaceVariant,
            topMarginDp = 6,
        ).apply { visibility = View.GONE }
        downloadCard.addView(sizeLabel)
        wrapper.addView(downloadCard)

        val pickCard = ui.card().apply {
            setPadding(ui.dp(18), ui.dp(16), ui.dp(18), ui.dp(16))
            isClickable = true
            isFocusable = true
            contentDescription = wizard.getString(R.string.rootfs_pick_title)
            setOnClickListener { wizard.launchRootfsPicker(useFileManager = false) }
        }
        pickCard.addView(
            ui.text(
                wizard.getString(R.string.rootfs_pick_title),
                17f,
                bold = true,
            ),
        )
        pickCard.addView(
            ui.text(
                wizard.getString(R.string.rootfs_pick_desc),
                14f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                topMarginDp = 6,
            ),
        )
        wrapper.addView(pickCard)

        val fileManager = ui.textButton(wizard.getString(R.string.rootfs_file_manager)) {
            wizard.launchRootfsPicker(useFileManager = true)
        }
        fileManager.layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
        wrapper.addView(fileManager)

        val advanced = ui.collapsible(wizard.getString(R.string.rootfs_advanced)) { body ->
            urlField = ui.input(
                body,
                wizard.getString(R.string.rootfs_url_label),
                SetupWizardActivity.DEFAULT_ROOTFS_URL,
            )
            shaField = ui.input(body, wizard.getString(R.string.rootfs_sha_label))
        }
        wrapper.addView(advanced.root)
        return wrapper
    }

    private fun buildBusy(): LinearLayout {
        val ui = wizard.ui()
        val wrapper = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        statusText = ui.text("", 18f, bold = true)
        wrapper.addView(statusText)
        progress = LinearProgressIndicator(wizard).apply {
            isIndeterminate = true
            setIndicatorColor(ui.color(R.color.md_theme_primary))
            setTrackColor(ui.color(R.color.md_theme_surfaceVariant))
            trackThickness = ui.dp(6)
            max = 100
        }
        wrapper.addView(
            progress,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply {
                topMargin = ui.dp(14)
                bottomMargin = ui.dp(6)
            },
        )
        progressDetail = ui.text(
            "",
            13f,
            colorRes = R.color.md_theme_onSurfaceVariant,
        )
        wrapper.addView(progressDetail)
        wrapper.addView(
            ui.text(
                wizard.getString(R.string.rootfs_keep_open),
                14f,
                colorRes = R.color.md_theme_onSurfaceVariant,
                topMarginDp = 12,
            ),
        )
        cancelButton = ui.outlinedButton(wizard.getString(R.string.action_cancel)) {
            cancelCurrent?.set(true)
            cancelButton.isEnabled = false
            statusText.setText(R.string.rootfs_status_cancelling)
        }
        wrapper.addView(
            cancelButton,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = ui.dp(16) },
        )
        return wrapper
    }

    private fun buildError(): LinearLayout {
        val ui = wizard.ui()
        val wrapper = LinearLayout(wizard).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
        }
        wrapper.addView(
            ui.text(
                wizard.getString(R.string.rootfs_error_title),
                18f,
                colorRes = R.color.md_theme_error,
                bold = true,
            ),
        )
        errorText = ui.text("", 15f, topMarginDp = 8)
        wrapper.addView(errorText)
        wrapper.addView(
            ui.tonalButton(wizard.getString(R.string.action_retry)) {
                lastAction?.invoke()
            },
        )
        wrapper.addView(
            ui.outlinedButton(wizard.getString(R.string.action_copy_report)) {
                if (lastReport.isNotEmpty()) {
                    ui.copyToClipboard("tryparch error report", lastReport)
                    wizard.toast(wizard.getString(R.string.copied))
                }
            },
        )
        errorDetails = ui.collapsible(wizard.getString(R.string.action_show_details)) { body ->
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
        wrapper.addView(errorDetails.root)
        return wrapper
    }

    override fun onEnter() {
        if (!busy && state == State.OPTIONS && !replacing && RootfsManager.isInstalled(wizard)) {
            showInstalled()
        } else {
            wizard.updateNavigation()
        }
    }

    override fun isPrimaryEnabled(): Boolean = !busy && RootfsManager.isInstalled(wizard)

    override fun onPrimary() {
        if (!busy && RootfsManager.isInstalled(wizard)) {
            wizard.goNext()
        } else if (!busy) {
            wizard.toast(wizard.getString(R.string.ready_need_rootfs))
        }
    }

    fun onPickedUri(uri: Uri) {
        if (busy) return
        val expectedSha = shaField.text?.toString()?.trim().orEmpty()
        val (displayName, sizeBytes) = queryDisplayNameAndSize(uri)
        val label = displayName ?: "selected file"
        if (displayName != null &&
            !displayName.endsWith(".tar.zst", ignoreCase = true) &&
            !displayName.endsWith(".tar", ignoreCase = true)
        ) {
            showError(
                wizard.getString(R.string.rootfs_error_invalid_file),
                "Selected file: $displayName",
            )
            lastAction = { wizard.launchRootfsPicker(useFileManager = false) }
            return
        }
        if (sizeBytes > 0) {
            val free = wizard.filesDir.usableSpace
            if (free in 1 until sizeBytes * 5) {
                showError(
                    wizard.getString(R.string.rootfs_error_space),
                    "File: $label (${formatBytes(sizeBytes)}) needs about " +
                        "${formatBytes(sizeBytes * 5)} free; usable ${formatBytes(free)}.",
                )
                lastAction = { wizard.launchRootfsPicker(useFileManager = false) }
                return
            }
        }
        lastAction = { onPickedUri(uri) }
        startPickedCopy(uri, label, sizeBytes, expectedSha)
    }

    private fun startPickedCopy(
        uri: Uri,
        label: String,
        sizeBytes: Long,
        expectedSha: String,
    ) {
        val cancel = AtomicBoolean(false)
        cancelCurrent = cancel
        beginBusy(R.string.rootfs_status_copying, indeterminate = sizeBytes <= 0)
        thread(name = "tryparch-rootfs-copy") {
            var phase = "copy"
            try {
                val archive = File(wizard.cacheDir, "tryparch-rootfs-picked.tar.zst")
                val input = wizard.contentResolver.openInputStream(uri)
                    ?: throw IllegalStateException("Could not open $label")
                input.use { stream ->
                    FileOutputStream(archive).use { output ->
                        val buffer = ByteArray(256 * 1024)
                        var done = 0L
                        while (true) {
                            if (cancel.get()) throw CancellationException("Copy cancelled")
                            val read = stream.read(buffer)
                            if (read < 0) break
                            output.write(buffer, 0, read)
                            done += read
                            val current = done
                            if (sizeBytes > 0) {
                                wizard.runOnUiThread {
                                    if (!cancel.get() && busy) {
                                        val pct = ((current * 100) / sizeBytes)
                                            .toInt().coerceIn(0, 100)
                                        setProgressPercent(pct)
                                        progressDetail.text = wizard.getString(
                                            R.string.rootfs_progress_known,
                                            formatBytes(current),
                                            formatBytes(sizeBytes),
                                            pct,
                                        )
                                    }
                                }
                            } else {
                                wizard.runOnUiThread {
                                    if (!cancel.get() && busy) {
                                        progressDetail.text = wizard.getString(
                                            R.string.rootfs_progress_unknown,
                                            formatBytes(current),
                                        )
                                    }
                                }
                            }
                        }
                        output.fd.sync()
                    }
                }
                if (cancel.get()) throw CancellationException("Copy cancelled")
                phase = "install"
                installPrepared(archive, expectedSha, cancel)
            } catch (e: CancellationException) {
                onCancelled()
            } catch (e: Exception) {
                val simple = if (phase == "copy") {
                    wizard.getString(R.string.rootfs_error_file)
                } else {
                    wizard.getString(R.string.rootfs_error_install)
                }
                onFailure(simple, phase, e)
            }
        }
    }

    private fun startDownload() {
        if (busy) return
        val url = urlField.text?.toString()?.trim().orEmpty()
        if (url.isEmpty()) {
            wizard.toast(wizard.getString(R.string.rootfs_url_empty))
            return
        }
        val expectedSha = shaField.text?.toString()?.trim().orEmpty()
        lastAction = { startDownload() }
        val cancel = AtomicBoolean(false)
        cancelCurrent = cancel
        beginBusy(R.string.rootfs_status_downloading, indeterminate = true)
        thread(name = "tryparch-rootfs-download") {
            var phase = "download"
            try {
                val archive = File(wizard.cacheDir, "tryparch-rootfs-download.tar.zst")
                RootfsManager.downloadResumable(
                    url,
                    archive,
                    onProgress = { done, total ->
                        wizard.runOnUiThread {
                            if (!cancel.get() && busy && state == State.BUSY) {
                                if (total > 0) {
                                    val pct = ((done * 100) / total)
                                        .toInt().coerceIn(0, 100)
                                    setProgressPercent(pct)
                                    progressDetail.text = wizard.getString(
                                        R.string.rootfs_progress_known,
                                        formatBytes(done),
                                        formatBytes(total),
                                        pct,
                                    )
                                } else {
                                    setIndeterminate(true)
                                    progressDetail.text = wizard.getString(
                                        R.string.rootfs_progress_unknown,
                                        formatBytes(done),
                                    )
                                }
                            }
                        }
                    },
                    shouldCancel = { cancel.get() },
                )
                if (cancel.get()) throw CancellationException("Download cancelled")
                phase = "install"
                wizard.runOnUiThread {
                    if (busy && !cancel.get()) {
                        statusText.setText(R.string.rootfs_status_preparing)
                        progressDetail.text = ""
                        setIndeterminate(true)
                    }
                }
                installPrepared(archive, expectedSha, cancel)
            } catch (e: CancellationException) {
                onCancelled()
            } catch (e: Exception) {
                val simple = if (phase == "download") {
                    wizard.getString(R.string.rootfs_error_network)
                } else {
                    wizard.getString(R.string.rootfs_error_install)
                }
                onFailure(simple, phase, e)
            }
        }
    }

    /** Runs on a background thread. */
    private fun installPrepared(archive: File, expectedSha: String, cancel: AtomicBoolean) {
        RootfsManager.installFromFile(
            wizard,
            archive,
            expectedSha,
            onProgress = { message ->
                wizard.runOnUiThread {
                    if (busy && !cancel.get()) {
                        statusText.setText(R.string.rootfs_status_preparing)
                        val percent = Regex("(\\d+)%").find(message)?.groupValues?.get(1)?.toIntOrNull()
                        if (percent != null) {
                            setProgressPercent(percent.coerceIn(0, 100))
                        } else {
                            setIndeterminate(true)
                        }
                        progressDetail.text = message
                    }
                }
            },
            shouldCancel = { cancel.get() },
        )
        if (cancel.get()) throw CancellationException("Install cancelled")
        wizard.setCheckpoint(SetupWizardActivity.STAGE_ROOTFS, true)
        wizard.runOnUiThread {
            busy = false
            showInstalled()
        }
    }

    private fun onCancelled() {
        wizard.runOnUiThread {
            busy = false
            wizard.toast(wizard.getString(R.string.rootfs_cancelled))
            if (RootfsManager.isInstalled(wizard)) {
                showInstalled()
            } else {
                showOptions()
            }
        }
    }

    private fun onFailure(simple: String, phase: String, e: Exception) {
        val technical = buildString {
            appendLine(wizard.getString(R.string.rootfs_error_title))
            appendLine(simple)
            appendLine("phase=$phase")
            appendLine("${e.javaClass.name}: ${e.message}")
            appendLine(e.stackTraceToString())
        }
        wizard.runOnUiThread {
            showError(simple, technical)
        }
    }

    private fun showError(simple: String, technical: String) {
        busy = false
        cancelCurrent = null
        state = State.ERROR
        lastReport = technical
        errorText.text = simple
        technicalText.text = technical.takeLast(8000)
        errorDetails.setOpen(false)
        showOnly(errorContainer)
        wizard.updateNavigation()
    }

    private fun beginBusy(statusRes: Int, indeterminate: Boolean) {
        busy = true
        state = State.BUSY
        lastReport = ""
        statusText.setText(statusRes)
        progressDetail.text = ""
        cancelButton.isEnabled = true
        setIndeterminate(indeterminate)
        showOnly(busyContainer)
        wizard.updateNavigation()
    }

    private fun showInstalled() {
        busy = false
        state = State.INSTALLED
        replacing = false
        cancelCurrent = null
        showOnly(installedContainer)
        wizard.updateNavigation()
    }

    private fun showOptions() {
        busy = false
        state = State.OPTIONS
        cancelCurrent = null
        showOnly(optionsContainer)
        wizard.updateNavigation()
    }

    private fun showOnly(container: LinearLayout) {
        installedContainer.visibility = if (container === installedContainer) View.VISIBLE else View.GONE
        optionsContainer.visibility = if (container === optionsContainer) View.VISIBLE else View.GONE
        busyContainer.visibility = if (container === busyContainer) View.VISIBLE else View.GONE
        errorContainer.visibility = if (container === errorContainer) View.VISIBLE else View.GONE
    }

    private fun setIndeterminate(value: Boolean) {
        progress.isIndeterminate = value
    }

    private fun setProgressPercent(percent: Int) {
        progress.isIndeterminate = false
        progress.setProgressCompat(percent.coerceIn(0, 100), true)
    }

    private fun probeDownloadSize() {
        val url = SetupWizardActivity.DEFAULT_ROOTFS_URL
        thread(name = "tryparch-rootfs-size", isDaemon = true) {
            var length = -1L
            try {
                val connection = URL(url).openConnection() as HttpURLConnection
                connection.requestMethod = "HEAD"
                connection.instanceFollowRedirects = true
                connection.connectTimeout = 8_000
                connection.readTimeout = 8_000
                connection.setRequestProperty("Accept-Encoding", "identity")
                connection.connect()
                if (connection.responseCode in 200..299) {
                    length = connection.contentLengthLong
                }
                connection.disconnect()
            } catch (_: Exception) {
                // Size is optional; the download reports real bytes when it starts.
            }
            if (length > 0) {
                wizard.runOnUiThread {
                    if (::sizeLabel.isInitialized) {
                        sizeLabel.text = wizard.getString(
                            R.string.rootfs_download_size,
                            formatBytes(length),
                        )
                        sizeLabel.visibility = View.VISIBLE
                    }
                }
            }
        }
    }

    private fun queryDisplayNameAndSize(uri: Uri): Pair<String?, Long> {
        var name: String? = null
        var size = -1L
        try {
            wizard.contentResolver.query(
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
            // Name and size are advisory.
        }
        if (name == null) {
            name = uri.lastPathSegment?.substringAfterLast('/')?.substringAfterLast(':')
        }
        return name to size
    }

    private fun formatBytes(bytes: Long): String =
        if (bytes >= 1_000_000_000) {
            "%.1f GB".format(bytes / 1_000_000_000.0)
        } else {
            "${bytes / 1_000_000} MB"
        }
}
