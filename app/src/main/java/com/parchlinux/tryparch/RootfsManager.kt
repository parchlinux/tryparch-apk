// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Context
import android.system.ErrnoException
import android.system.Os
import android.util.Log
import java.io.BufferedInputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import java.util.concurrent.CancellationException

/**
 * Rootfs lifecycle (spec sections 7-8).
 *
 * Layout inside app-private storage:
 *   files/r/    the Parch aarch64 rootfs. The deliberately short name keeps
 *               Unix socket paths under Linux's 108-byte sun_path limit
 *               (see spec 7.3: /data/data/com.parchlinux.tryparch/files/r).
 *   files/run/  host-side runtime sockets (wayland-host, venus.sock v0.2,
 *               audio.sock v0.2), bound by the native host before the
 *               session starts; parch-shim maps guest /run/user/1000/...
 *               socket paths onto this directory.
 *
 * Download is resumable (HTTP Range), integrity is SHA-256, and extraction
 * is a real ustar/pax/GNU-longname tar reader implemented below with
 * path-traversal and symlink-escape protection. `.tar.zst` goes through
 * [NativeZstd], which is only functional when libzstd was linked into
 * libtryparch_host.so at build time (TRYPARCH_ZSTD_PREBUILT_DIR);
 * otherwise it fails with a clear error and a plain `.tar` must be used.
 * That is an explicit v0.1 limitation, not a silent fallback.
 */
object RootfsManager {

    private const val TAG = "tryparch-rootfs"
    private const val MARKER_NAME = ".tryparch-rootfs-installed"

    fun rootfsDir(context: Context): File = File(context.filesDir, "r")

    fun runtimeDir(context: Context): File = File(context.filesDir, "run")

    /** parch-shim ships as libparch-shim.so in nativeLibraryDir. */
    fun shimPath(context: Context): String =
        File(context.applicationInfo.nativeLibraryDir, "libparch-shim.so").absolutePath

    fun isInstalled(context: Context): Boolean {
        val rootfs = rootfsDir(context)
        return File(context.filesDir, MARKER_NAME).isFile &&
            File(rootfs, "usr/local/bin/parch-session-init").isFile &&
            File(rootfs, "usr/bin/phoc").exists()
    }

    fun ensureRuntimeDir(context: Context): File {
        val dir = runtimeDir(context)
        if (!dir.exists()) dir.mkdirs()
        return dir
    }

    // ------------------------------------------------------------------
    // Download (resumable) + checksum
    // ------------------------------------------------------------------

    /**
     * Download [url] to [dest], resuming with an HTTP Range request when a
     * partial file already exists. [onProgress] receives (bytesDone,
     * totalBytesOrMinusOne). Throws [IOException] on any failure; the
     * partial file is kept so a retry resumes instead of restarting.
     */
    @Throws(IOException::class)
    fun downloadResumable(
        url: String,
        dest: File,
        onProgress: (Long, Long) -> Unit = { _, _ -> },
        shouldCancel: () -> Boolean = { false },
    ) {
        dest.parentFile?.mkdirs()
        val existing = if (dest.isFile) dest.length() else 0L
        val connection = URL(url).openConnection() as HttpURLConnection
        connection.instanceFollowRedirects = true
        connection.connectTimeout = 30_000
        connection.readTimeout = 60_000
        connection.setRequestProperty("User-Agent", "tryparch/0.3.2")
        if (existing > 0) {
            connection.setRequestProperty("Range", "bytes=$existing-")
        }
        connection.connect()
        val code = connection.responseCode
        val append: Boolean
        val total: Long
        when (code) {
            HttpURLConnection.HTTP_PARTIAL -> {
                append = true
                val range = connection.getHeaderField("Content-Range")
                total = range?.substringAfter('/')?.toLongOrNull()
                    ?: (existing + connection.contentLengthLong)
            }
            HttpURLConnection.HTTP_OK -> {
                // Server ignored Range (or fresh download): start over.
                append = false
                total = connection.contentLengthLong
            }
            else -> throw IOException("Download failed: HTTP $code for $url")
        }
        var done = if (append) existing else 0L
        connection.inputStream.use { input ->
            FileOutputStream(dest, append).use { output ->
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    if (shouldCancel()) {
                        throw CancellationException("Download cancelled")
                    }
                    val read = input.read(buffer)
                    if (read < 0) break
                    output.write(buffer, 0, read)
                    done += read
                    onProgress(done, total)
                }
                output.fd.sync()
            }
        }
        if (total > 0 && done != total) {
            throw IOException("Download incomplete: $done of $total bytes (retry to resume)")
        }
    }

    @Throws(IOException::class)
    fun sha256Hex(file: File, shouldCancel: () -> Boolean = { false }): String {
        val digest = MessageDigest.getInstance("SHA-256")
        FileInputStream(file).use { input ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                if (shouldCancel()) {
                    throw CancellationException("Checksum cancelled")
                }
                val read = input.read(buffer)
                if (read < 0) break
                digest.update(buffer, 0, read)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    // ------------------------------------------------------------------
    // Install: verify, extract to a staging dir, swap into place
    // ------------------------------------------------------------------

    /**
     * Verify (when [expectedSha256] is non-blank) and extract [archive]
     * (`.tar` or `.tar.zst`) as the new rootfs. Extraction happens in a
     * staging directory first; the previous rootfs is only replaced after
     * extraction fully succeeds, so an interrupted install never leaves a
     * half-extracted `files/r`.
     */
    @Throws(IOException::class)
    fun installFromFile(
        context: Context,
        archive: File,
        expectedSha256: String?,
        onProgress: (String) -> Unit = {},
        shouldCancel: () -> Boolean = { false },
    ) {
        if (shouldCancel()) throw CancellationException("Install cancelled")
        if (!expectedSha256.isNullOrBlank()) {
            onProgress("Verifying SHA-256…")
            val actual = sha256Hex(archive, shouldCancel)
            if (!actual.equals(expectedSha256.trim(), ignoreCase = true)) {
                throw IOException(
                    "SHA-256 mismatch.\nExpected: ${expectedSha256.trim()}\nActual:   $actual",
                )
            }
        }

        val filesDir = context.filesDir
        val staging = File(filesDir, "r.staging")
        deleteRecursively(staging)
        staging.mkdirs()

        if (shouldCancel()) throw CancellationException("Install cancelled")
        val tarFile: File = if (isZstd(archive)) {
            onProgress(
                "Decompressing rootfs (${archive.length() / 1_000_000} MB)… " +
                    "this can take a few minutes",
            )
            val decompressed = File(context.cacheDir, "rootfs.tar")
            if (!NativeZstd.decompressFile(archive, decompressed)) {
                throw IOException(
                    "This build has no libzstd linked, so .tar.zst cannot be " +
                        "extracted yet. Rebuild with TRYPARCH_ZSTD_PREBUILT_DIR " +
                        "(see docs/ANDROID.md) or supply an uncompressed .tar rootfs.",
                )
            }
            if (shouldCancel()) throw CancellationException("Install cancelled")
            decompressed
        } else {
            archive
        }

        onProgress("Extracting rootfs… 0%")
        val tarBytes = tarFile.length().coerceAtLeast(1)
        var lastPercent = -1
        val stats = FileInputStream(tarFile).use { input ->
            TarExtractor.extract(
                BufferedInputStream(input, 64 * 1024),
                staging,
                onProgress = { consumedBytes, files ->
                    val percent = (consumedBytes * 100 / tarBytes)
                        .toInt().coerceIn(0, 100)
                    if (percent != lastPercent) {
                        lastPercent = percent
                        onProgress(
                            "Extracting rootfs… $percent% · " +
                                "%,d files".format(files),
                        )
                    }
                },
                shouldCancel = shouldCancel,
            )
        }
        onProgress("Extracting rootfs… 100%")
        Log.i(TAG, "extracted $stats")
        onProgress("Extracted ${stats.files} files, ${stats.symlinks} symlinks")

        val sessionInit = File(staging, "usr/local/bin/parch-session-init")
        if (!sessionInit.isFile) {
            throw IOException(
                "Archive does not look like a tryparch rootfs: " +
                    "usr/local/bin/parch-session-init is missing",
            )
        }
        sessionInit.setExecutable(true, false)

        // Guest home + runtime dir skeleton (session-init also creates the
        // runtime dir, but having it in the image keeps first boot simple).
        File(staging, "home/parch").mkdirs()
        File(staging, "run/user/1000").mkdirs()
        File(staging, "tmp").mkdirs()

        val rootfs = rootfsDir(context)
        val backup = File(filesDir, "r.old")
        deleteRecursively(backup)
        if (rootfs.exists() && !rootfs.renameTo(backup)) {
            throw IOException("Could not move existing rootfs aside")
        }
        if (!staging.renameTo(rootfs)) {
            // Roll back so the user keeps a working rootfs.
            if (backup.exists()) backup.renameTo(rootfs)
            throw IOException("Could not move extracted rootfs into place")
        }
        deleteRecursively(backup)
        ensureRuntimeDir(context)
        File(filesDir, MARKER_NAME).writeText("installed ${System.currentTimeMillis()}\n")
        onProgress("Rootfs installed")
    }

    private fun isZstd(file: File): Boolean {
        if (file.name.endsWith(".zst")) return true
        val magic = ByteArray(4)
        val read = FileInputStream(file).use { it.read(magic) }
        // zstd frame magic: 28 b5 2f fd (little-endian 0xFD2FB528)
        return read == 4 &&
            magic[0] == 0x28.toByte() && magic[1] == 0xb5.toByte() &&
            magic[2] == 0x2f.toByte() && magic[3] == 0xfd.toByte()
    }

    fun deleteRecursively(file: File) {
        if (!file.exists() && !isSymlink(file)) return
        if (file.isDirectory && !isSymlink(file)) {
            file.listFiles()?.forEach { deleteRecursively(it) }
        }
        file.delete()
    }

    private fun isSymlink(file: File): Boolean = try {
        Os.readlink(file.absolutePath)
        true
    } catch (_: ErrnoException) {
        false
    }
}

/**
 * JNI bridge to libzstd. The native implementation lives in
 * jni_bridge.cpp and returns false when the APK was built without
 * TRYPARCH_ZSTD_PREBUILT_DIR; callers must surface that as an error
 * (see [RootfsManager.installFromFile]), never silently skip decompression.
 */
object NativeZstd {
    init {
        try {
            System.loadLibrary("tryparch_host")
        } catch (_: UnsatisfiedLinkError) {
            // Reported as a clean failure from decompressFile().
        }
    }

    fun decompressFile(input: File, output: File): Boolean = try {
        nativeDecompressFile(input.absolutePath, output.absolutePath)
    } catch (_: UnsatisfiedLinkError) {
        false
    }

    @JvmStatic
    private external fun nativeDecompressFile(inputPath: String, outputPath: String): Boolean
}

/**
 * Minimal but real tar reader: ustar prefix, pax extended headers
 * (`path`/`linkpath`), GNU longname/longlink (`L`/`K`), regular files,
 * directories, symlinks and hardlinks, with mode + mtime preservation.
 * Device nodes/FIFOs cannot be created unprivileged and are skipped
 * (counted in [Stats.skipped]); a Phosh rootfs does not need them because
 * /dev is passed through to the host by parch-shim.
 *
 * Security: entry paths are resolved component-by-component inside the
 * destination, following in-rootfs symlinks the way the guest would see
 * them (absolute symlink targets are re-rooted), and any `..` escape or
 * symlink loop aborts extraction. Writing through a symlink that points
 * outside the rootfs is therefore impossible.
 */
object TarExtractor {

    data class Stats(
        var files: Int = 0,
        var dirs: Int = 0,
        var symlinks: Int = 0,
        var hardlinks: Int = 0,
        var skipped: Int = 0,
    )

    private const val BLOCK = 512

    /**
     * [onProgress] receives (approx. archive bytes consumed, files
     * extracted so far) periodically; used for the install percent.
     */
    @Throws(IOException::class)
    fun extract(
        input: InputStream,
        destDir: File,
        onProgress: (Long, Int) -> Unit = { _, _ -> },
        shouldCancel: () -> Boolean = { false },
    ): Stats {
        val stats = Stats()
        val header = ByteArray(BLOCK)
        var pendingName: String? = null
        var pendingLink: String? = null
        var paxName: String? = null
        var paxLink: String? = null
        var consumedBytes = 0L
        var entriesSinceProgress = 0

        while (true) {
            if (shouldCancel()) throw CancellationException("Extraction cancelled")
            if (!readFully(input, header)) break
            if (header.all { it == 0.toByte() }) {
                // End-of-archive: two zero blocks. One is enough to stop;
                // trailing padding is ignored.
                break
            }
            val name = paxName ?: pendingName ?: ustarName(header)
            val linkName = paxLink ?: pendingLink ?: cString(header, 157, 100)
            val mode = octal(header, 100, 8)
            val size = sizeField(header)
            val mtime = octal(header, 136, 12)
            val type = header[156].toInt().toChar()
            paxName = null
            paxLink = null
            pendingName = null
            pendingLink = null
            consumedBytes += BLOCK + padded(size)
            if (++entriesSinceProgress >= 1000) {
                entriesSinceProgress = 0
                onProgress(consumedBytes, stats.files)
            }

            when (type) {
                'L' -> pendingName = readEntryText(input, size)
                'K' -> pendingLink = readEntryText(input, size)
                'x', 'g' -> {
                    val pax = parsePax(readEntryBytes(input, size))
                    if (type == 'x') {
                        paxName = pax["path"]
                        paxLink = pax["linkpath"]
                    }
                }
                '5' -> {
                    val dir = resolveInside(destDir, name)
                    dir.mkdirs()
                    applyMode(dir, mode)
                    // Keep directories writable during extraction even if
                    // the archive records a read-only mode; guest dir
                    // modes are not load-bearing under a single app UID.
                    dir.setWritable(true, false)
                    dir.setExecutable(true, false)
                    if (mtime > 0) dir.setLastModified(mtime * 1000)
                    stats.dirs++
                    skipEntry(input, size)
                }
                '0', '\u0000', '7' -> {
                    val file = resolveInside(destDir, name)
                    file.parentFile?.mkdirs()
                    if (isSymlink(file)) file.delete()
                    FileOutputStream(file).use { output ->
                        copyEntry(input, output, size)
                    }
                    applyMode(file, mode)
                    if (mtime > 0) file.setLastModified(mtime * 1000)
                    stats.files++
                }
                '2' -> {
                    val link = resolveInside(destDir, name, resolveFinal = false)
                    link.parentFile?.mkdirs()
                    if (link.exists() || isSymlink(link)) {
                        RootfsManager.deleteRecursively(link)
                    }
                    try {
                        Os.symlink(linkName, link.absolutePath)
                        stats.symlinks++
                    } catch (e: ErrnoException) {
                        throw IOException("symlink $name -> $linkName failed: ${e.message}")
                    }
                    skipEntry(input, size)
                }
                '1' -> {
                    val link = resolveInside(destDir, name, resolveFinal = false)
                    val target = resolveInside(destDir, linkName)
                    link.parentFile?.mkdirs()
                    if (link.exists() || isSymlink(link)) link.delete()
                    try {
                        Os.link(target.absolutePath, link.absolutePath)
                        stats.hardlinks++
                    } catch (e: ErrnoException) {
                        // Fall back to a copy; hardlink identity is not
                        // load-bearing for a rootfs.
                        if (target.isFile) {
                            target.copyTo(link, overwrite = true)
                            applyMode(link, mode)
                            stats.hardlinks++
                        } else {
                            Log.w("tryparch-tar", "hardlink $name -> $linkName skipped")
                            stats.skipped++
                        }
                    }
                    skipEntry(input, size)
                }
                else -> {
                    // Char/block devices, FIFOs, sparse extensions, etc.
                    Log.w("tryparch-tar", "skipping entry $name of type '$type'")
                    stats.skipped++
                    skipEntry(input, size)
                }
            }
        }
        return stats
    }

    /**
     * Resolve a guest-absolute or relative tar path inside [destDir],
     * following symlinks as the guest would (absolute targets re-rooted
     * into [destDir]). Throws on `..` escapes and symlink loops.
     */
    @Throws(IOException::class)
    internal fun resolveInside(
        destDir: File,
        entryPath: String,
        resolveFinal: Boolean = true,
    ): File {
        var components = entryPath.split('/').filter { it.isNotEmpty() && it != "." }
        var current = destDir
        var hops = 0
        var index = 0
        while (index < components.size) {
            val component = components[index]
            if (component == "..") {
                throw IOException("Refusing tar entry escaping rootfs: $entryPath")
            }
            val candidate = File(current, component)
            val isFinal = index == components.size - 1
            if (isSymlink(candidate) && (!isFinal || resolveFinal)) {
                if (++hops > 40) {
                    throw IOException("Symlink loop resolving tar entry: $entryPath")
                }
                val target = try {
                    Os.readlink(candidate.absolutePath)
                } catch (e: ErrnoException) {
                    throw IOException("readlink $candidate failed: ${e.message}")
                }
                val rest = components.subList(index + 1, components.size)
                val targetParts =
                    target.split('/').filter { it.isNotEmpty() && it != "." }
                components = if (target.startsWith("/")) {
                    // Absolute guest path: re-root inside the rootfs.
                    current = destDir
                    targetParts + rest
                } else if (targetParts.any { it == ".." }) {
                    // Relative symlink with .. : normalise against the
                    // symlink parent's path inside the rootfs and reject
                    // anything that would escape above the root.
                    val parentParts = current.absolutePath
                        .removePrefix(destDir.absolutePath)
                        .split('/').filter { it.isNotEmpty() }
                    current = destDir
                    normalise(parentParts + targetParts + rest, entryPath)
                } else {
                    // Relative to the symlink's parent (current).
                    targetParts + rest
                }
                index = 0
                continue
            }
            current = candidate
            index++
        }
        return current
    }

    private fun normalise(components: List<String>, entryPath: String): List<String> {
        val out = mutableListOf<String>()
        for (component in components) {
            when (component) {
                ".." -> {
                    if (out.isEmpty()) {
                        throw IOException("Refusing tar entry escaping rootfs: $entryPath")
                    }
                    out.removeAt(out.size - 1)
                }
                ".", "" -> Unit
                else -> out.add(component)
            }
        }
        return out
    }

    private fun isSymlink(file: File): Boolean = try {
        Os.readlink(file.absolutePath)
        true
    } catch (_: ErrnoException) {
        false
    }

    private fun applyMode(file: File, mode: Long) {
        // Owner bits only; Android app storage has a single UID anyway.
        // setuid/setgid bits are deliberately dropped.
        file.setReadable(mode and 0b100_000_000 != 0L, false)
        file.setWritable(mode and 0b010_000_000 != 0L, false)
        file.setExecutable(mode and 0b001_000_000 != 0L, false)
    }

    private fun ustarName(header: ByteArray): String {
        val name = cString(header, 0, 100)
        val prefix = cString(header, 345, 155)
        return if (prefix.isNotEmpty()) "$prefix/$name" else name
    }

    private fun cString(bytes: ByteArray, offset: Int, length: Int): String {
        var end = offset
        val limit = minOf(offset + length, bytes.size)
        while (end < limit && bytes[end] != 0.toByte()) end++
        return String(bytes, offset, end - offset, Charsets.UTF_8)
    }

    private fun octal(bytes: ByteArray, offset: Int, length: Int): Long {
        val text = cString(bytes, offset, length).trim()
        if (text.isEmpty()) return 0
        return text.toLongOrNull(8) ?: 0
    }

    /** Size field: octal, or GNU base-256 when the high bit is set. */
    private fun sizeField(header: ByteArray): Long {
        if (header[124].toInt() and 0x80 != 0) {
            var value = 0L
            for (i in 124 until 136) {
                value = (value shl 8) or (header[i].toLong() and 0xFF)
            }
            return value and 0x00FF_FFFF_FFFF_FFFFL
        }
        return octal(header, 124, 12)
    }

    private fun parsePax(data: ByteArray): Map<String, String> {
        val result = mutableMapOf<String, String>()
        var pos = 0
        val text = String(data, Charsets.UTF_8)
        while (pos < text.length) {
            val space = text.indexOf(' ', pos)
            if (space < 0) break
            val recordLength = text.substring(pos, space).toIntOrNull() ?: break
            if (recordLength <= 0 || pos + recordLength > text.length) break
            val record = text.substring(space + 1, pos + recordLength).trimEnd('\n')
            val equals = record.indexOf('=')
            if (equals > 0) {
                result[record.substring(0, equals)] = record.substring(equals + 1)
            }
            pos += recordLength
        }
        return result
    }

    private fun readFully(input: InputStream, buffer: ByteArray): Boolean {
        var offset = 0
        while (offset < buffer.size) {
            val read = input.read(buffer, offset, buffer.size - offset)
            if (read < 0) return offset > 0
            offset += read
        }
        return true
    }

    private fun padded(size: Long): Long = ((size + BLOCK - 1) / BLOCK) * BLOCK

    private fun readEntryBytes(input: InputStream, size: Long): ByteArray {
        val data = ByteArray(size.toInt())
        var offset = 0
        while (offset < data.size) {
            val read = input.read(data, offset, data.size - offset)
            if (read < 0) throw IOException("Truncated tar entry")
            offset += read
        }
        skipFully(input, padded(size) - size)
        return data
    }

    private fun readEntryText(input: InputStream, size: Long): String =
        String(readEntryBytes(input, size), Charsets.UTF_8).trimEnd('\u0000')

    private fun copyEntry(input: InputStream, output: FileOutputStream, size: Long) {
        var remaining = size
        val buffer = ByteArray(64 * 1024)
        while (remaining > 0) {
            val read = input.read(buffer, 0, minOf(buffer.size.toLong(), remaining).toInt())
            if (read < 0) throw IOException("Truncated tar entry")
            output.write(buffer, 0, read)
            remaining -= read
        }
        skipFully(input, padded(size) - size)
    }

    private fun skipEntry(input: InputStream, size: Long) = skipFully(input, padded(size))

    private fun skipFully(input: InputStream, count: Long) {
        var remaining = count
        val buffer = ByteArray(8192)
        while (remaining > 0) {
            val read = input.read(buffer, 0, minOf(buffer.size.toLong(), remaining).toInt())
            if (read < 0) throw IOException("Truncated tar archive")
            remaining -= read
        }
    }
}
