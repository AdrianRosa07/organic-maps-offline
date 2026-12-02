package app.organicmaps.bookmarks

import java.io.File
import java.io.IOException
import java.util.zip.ZipFile

internal object BookmarkBackupArchive {
    const val MAX_BYTES = 512L * 1024 * 1024
    private const val MAX_ENTRIES = 2000

    fun readListNames(archive: File): List<String> = ZipFile(archive).use { zip ->
        var expandedSize = 0L
        if (zip.size() > MAX_ENTRIES) throw IOException("Too many backup entries")
        val lists = zip.entries().asSequence().filter { !it.isDirectory }.mapNotNull { entry ->
            if (entry.size < 0 || entry.size > MAX_BYTES - expandedSize) {
                throw IOException("Backup exceeds the expanded size limit")
            }
            expandedSize += entry.size
            val name = entry.name.substringAfterLast('/')
            name.dropLast(4).takeIf { it.isNotBlank() && name.endsWith(".kml", ignoreCase = true) }
        }.toList()
        if (lists.isEmpty()) throw IOException("Backup has no KML lists")
        lists
    }
}
