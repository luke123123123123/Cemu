@file:Suppress("unused")

package info.cemu.cemu.nativeinterface

import android.content.ContentResolver
import android.net.Uri
import android.provider.DocumentsContract
import android.util.Log
import androidx.annotation.Keep
import androidx.core.net.toUri

private const val PATH_SEPARATOR_ENCODED = "%2F"
private const val PATH_SEPARATOR_DECODED = "/"
private const val COLON_ENCODED = "%3A"
private const val MODE = "r"

fun Uri.toNativePath(): String {
    val uriPath = toString()
    val delimiterPos = uriPath.lastIndexOf(COLON_ENCODED)
    if (delimiterPos == -1) {
        return uriPath
    }
    return uriPath.take(delimiterPos) + uriPath.substring(delimiterPos).replace(
        PATH_SEPARATOR_ENCODED, PATH_SEPARATOR_DECODED
    )
}

fun String.fromNativePath(): Uri {
    val delimiterPos = lastIndexOf(COLON_ENCODED)
    if (delimiterPos == -1) {
        return toUri()
    }

    return (substring(0, delimiterPos) + substring(delimiterPos).replace(
        PATH_SEPARATOR_DECODED, PATH_SEPARATOR_ENCODED
    )).toUri()
}

object NativeFiles {
    private lateinit var contentResolver: ContentResolver

    fun initialize(contentResolver: ContentResolver) {
        this.contentResolver = contentResolver
    }

    @Keep
    @JvmStatic
    fun openContentUri(uri: String): Int {
        try {
            val parcelFileDescriptor =
                contentResolver.openFileDescriptor(
                    uri.fromNativePath(), MODE
                )
            if (parcelFileDescriptor != null) {
                val fd = parcelFileDescriptor.detachFd()
                parcelFileDescriptor.close()
                return fd
            }
        } catch (e: Exception) {
            Log.d("NativeFiles", "Cannot open content uri, error: ${e.message}")
        }
        return -1
    }

    @Keep
    @JvmStatic
    fun listFiles(uri: String): Array<String?> {
        val files = ArrayList<String>()
        val directoryUri = uri.fromNativePath()
        try {
            val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(
                directoryUri,
                DocumentsContract.getDocumentId(directoryUri)
            )
            contentResolver.query(
                childrenUri,
                arrayOf(DocumentsContract.Document.COLUMN_DOCUMENT_ID),
                null,
                null,
                null
            ).use { cursor ->
                while (cursor != null && cursor.moveToNext()) {
                    val documentId = cursor.getString(0)
                    val documentUri =
                        DocumentsContract.buildDocumentUriUsingTree(directoryUri, documentId)
                    files.add(documentUri.toNativePath())
                }
            }
        } catch (e: Exception) {
            Log.d("NativeFiles", "Cannot list files: ${e.message}")
        }
        var filesArray = arrayOfNulls<String>(files.size)
        filesArray = files.toArray(filesArray)
        return filesArray
    }

    /**
     * Like listFiles but every entry is "uri\u0001isDirectory(0/1)\u0001size" so that the native side can
     * answer later questions about these files without asking Android again.
     */
    @Keep
    @JvmStatic
    fun listFilesEx(uri: String): Array<String?> {
        val files = ArrayList<String>()
        val directoryUri = uri.fromNativePath()
        try {
            val childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(
                directoryUri,
                DocumentsContract.getDocumentId(directoryUri)
            )
            contentResolver.query(
                childrenUri,
                arrayOf(
                    DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                    DocumentsContract.Document.COLUMN_MIME_TYPE,
                    DocumentsContract.Document.COLUMN_SIZE,
                ),
                null,
                null,
                null
            ).use { cursor ->
                while (cursor != null && cursor.moveToNext()) {
                    val documentId = cursor.getString(0)
                    val isDir = DocumentsContract.Document.MIME_TYPE_DIR == cursor.getString(1)
                    val size = if (cursor.isNull(2)) 0L else cursor.getLong(2)
                    val documentUri =
                        DocumentsContract.buildDocumentUriUsingTree(directoryUri, documentId)
                    files.add(documentUri.toNativePath() + "\u0001" + (if (isDir) "1" else "0") + "\u0001" + size)
                }
            }
        } catch (e: Exception) {
            Log.d("NativeFiles", "Cannot list files: ${e.message}")
        }
        var filesArray = arrayOfNulls<String>(files.size)
        filesArray = files.toArray(filesArray)
        return filesArray
    }

    /**
     * If the app has "all files access" and the uri points to a folder on shared storage, returns the plain
     * file path of that folder so that the emulator can read it directly (much faster than going through
     * the storage access framework). Otherwise returns null.
     */
    @Keep
    @JvmStatic
    fun toDirectPath(uri: String): String? {
        try {
            if (!android.os.Environment.isExternalStorageManager()) {
                return null
            }
            val parsed = uri.fromNativePath()
            if (parsed.authority != "com.android.externalstorage.documents") {
                return null
            }
            val documentId = DocumentsContract.getDocumentId(parsed)
            val colon = documentId.indexOf(':')
            if (colon <= 0) {
                return null
            }
            val volume = documentId.substring(0, colon)
            val relative = documentId.substring(colon + 1)
            val root = if (volume == "primary") "/storage/emulated/0" else "/storage/$volume"
            val file = java.io.File(root, relative)
            if (file.isDirectory && file.canRead() && (file.list()?.isNotEmpty() == true)) {
                return file.absolutePath
            }
        } catch (e: Exception) {
            Log.d("NativeFiles", "toDirectPath failed: ${e.message}")
        }
        return null
    }

    @Keep
    @JvmStatic
    fun isDirectory(uri: String): Boolean {
        val mimeType = contentResolver.getType(
            uri.fromNativePath()
        )
        return DocumentsContract.Document.MIME_TYPE_DIR == mimeType
    }

    @Keep
    @JvmStatic
    fun isFile(uri: String): Boolean {
        return !isDirectory(uri)
    }

    @Keep
    @JvmStatic
    fun exists(uri: String): Boolean {
        try {
            contentResolver.query(uri.fromNativePath(), null, null, null, null).use { cursor ->
                return cursor != null && cursor.moveToFirst()
            }
        } catch (e: Exception) {
            Log.d("NativeFiles", "Failed checking if file exists: ${e.message}")
            return false
        }
    }
}
