// SPDX-License-Identifier: GPL-3.0-or-later
package com.parchlinux.tryparch

import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import android.util.Log
import java.io.File

/**
 * SAF shared folder (v0.3): a user-picked Android folder mirrored
 * into files/shared, which parch-shim maps to /home/parch/Shared in
 * the guest.  There is no FUSE in the app sandbox, so this is a
 * two-way file sync (last-write-wins by mtime, deletions are not
 * propagated) run periodically by TryParchService.
 */
object SharedFolderManager {
    private const val TAG = "tryparch-shared"
    private const val PREFS = "tryparch-settings"
    private const val KEY_TREE_URI = "shared_tree_uri"

    fun sharedDir(context: Context): File =
        File(context.filesDir, "shared").apply { mkdirs() }

    fun treeUri(context: Context): Uri? =
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .getString(KEY_TREE_URI, null)?.let(Uri::parse)

    fun setTreeUri(context: Context, uri: Uri) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit().putString(KEY_TREE_URI, uri.toString()).apply()
    }

    fun clearTreeUri(context: Context) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            .edit().remove(KEY_TREE_URI).apply()
    }

    private data class SafEntry(
        val documentId: String,
        val relativePath: String,
        val isDirectory: Boolean,
        val lastModified: Long,
        val size: Long,
    )

    /** One sync pass.  Runs on a background thread; returns file count. */
    fun sync(context: Context): Int {
        val tree = treeUri(context) ?: return 0
        val rootId = DocumentsContract.getTreeDocumentId(tree)
        val localRoot = sharedDir(context)
        val safEntries = mutableListOf<SafEntry>()
        walkSaf(context, tree, rootId, "", safEntries)
        val safByPath = safEntries.associateBy { it.relativePath }.toMutableMap()
        val localFiles = mutableMapOf<String, File>()
        localRoot.walkTopDown().forEach { file ->
            if (file.isFile) {
                localFiles[file.relativeTo(localRoot).path] = file
            }
        }

        var changed = 0
        // SAF -> local (new or newer in SAF).
        for (entry in safEntries) {
            if (entry.isDirectory) {
                File(localRoot, entry.relativePath).mkdirs()
                continue
            }
            val local = File(localRoot, entry.relativePath)
            if (!local.isFile || entry.lastModified > local.lastModified()) {
                local.parentFile?.mkdirs()
                val docUri = DocumentsContract.buildDocumentUriUsingTree(
                    tree, entry.documentId,
                )
                context.contentResolver.openInputStream(docUri)?.use { input ->
                    local.outputStream().use { output -> input.copyTo(output) }
                }
                if (entry.lastModified > 0) {
                    local.setLastModified(entry.lastModified)
                }
                changed++
            }
        }
        // Local -> SAF (new or newer locally).
        for ((relativePath, local) in localFiles) {
            val saf = safByPath[relativePath]
            if (saf != null && saf.lastModified >= local.lastModified()) continue
            val parentPath = File(relativePath).parent ?: ""
            val parentId = ensureSafDirectory(
                context, tree, rootId, parentPath, safByPath,
            ) ?: continue
            val documentId = saf?.documentId ?: DocumentsContract.createDocument(
                context.contentResolver,
                DocumentsContract.buildDocumentUriUsingTree(tree, parentId),
                "application/octet-stream",
                local.name,
            )?.let { DocumentsContract.getDocumentId(it) } ?: continue
            val docUri =
                DocumentsContract.buildDocumentUriUsingTree(tree, documentId)
            context.contentResolver.openOutputStream(docUri, "wt")?.use { output ->
                local.inputStream().use { input -> input.copyTo(output) }
            }
            // The provider stamps the SAF copy with upload time; mirror
            // that locally so the next pass does not download it back.
            local.setLastModified(System.currentTimeMillis())
            changed++
        }
        if (changed > 0) Log.i(TAG, "shared folder sync: $changed file(s)")
        return changed
    }

    /**
     * Return the SAF document id for [relativePath] ("" = tree root),
     * creating missing directories on the SAF side so new guest
     * subdirectories under ~/Shared sync out too.
     */
    private fun ensureSafDirectory(
        context: Context,
        tree: Uri,
        rootId: String,
        relativePath: String,
        safByPath: MutableMap<String, SafEntry>,
    ): String? {
        if (relativePath.isEmpty()) return rootId
        safByPath[relativePath]?.let { return it.documentId }
        val parentPath = File(relativePath).parent ?: ""
        val parentId =
            ensureSafDirectory(context, tree, rootId, parentPath, safByPath)
                ?: return null
        val created = DocumentsContract.createDocument(
            context.contentResolver,
            DocumentsContract.buildDocumentUriUsingTree(tree, parentId),
            DocumentsContract.Document.MIME_TYPE_DIR,
            File(relativePath).name,
        ) ?: return null
        val documentId = DocumentsContract.getDocumentId(created)
        safByPath[relativePath] = SafEntry(
            documentId = documentId,
            relativePath = relativePath,
            isDirectory = true,
            lastModified = System.currentTimeMillis(),
            size = 0,
        )
        return documentId
    }

    private fun walkSaf(
        context: Context,
        tree: Uri,
        parentId: String,
        prefix: String,
        out: MutableList<SafEntry>,
    ) {
        val childrenUri =
            DocumentsContract.buildChildDocumentsUriUsingTree(tree, parentId)
        val columns = arrayOf(
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_LAST_MODIFIED,
            DocumentsContract.Document.COLUMN_SIZE,
        )
        context.contentResolver.query(childrenUri, columns, null, null, null)
            ?.use { cursor ->
                while (cursor.moveToNext()) {
                    val documentId = cursor.getString(0) ?: continue
                    val name = cursor.getString(1) ?: continue
                    val mime = cursor.getString(2)
                    val isDirectory =
                        mime == DocumentsContract.Document.MIME_TYPE_DIR
                    val relativePath =
                        if (prefix.isEmpty()) name else "$prefix/$name"
                    out += SafEntry(
                        documentId = documentId,
                        relativePath = relativePath,
                        isDirectory = isDirectory,
                        lastModified = if (cursor.isNull(3)) 0 else cursor.getLong(3),
                        size = if (cursor.isNull(4)) 0 else cursor.getLong(4),
                    )
                    if (isDirectory) {
                        walkSaf(context, tree, documentId, relativePath, out)
                    }
                }
            }
    }
}
