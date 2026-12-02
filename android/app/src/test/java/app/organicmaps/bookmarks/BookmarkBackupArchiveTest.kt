package app.organicmaps.bookmarks

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.IOException
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class BookmarkBackupArchiveTest {
    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun listsOnlyKmlEntries() {
        val archive = makeArchive("Viagens.kml", "lists/Trilhas.KML", "icon.png")
        assertEquals(listOf("Viagens", "Trilhas"), BookmarkBackupArchive.readListNames(archive))
    }

    @Test
    fun rejectsArchiveWithoutLists() {
        val archive = makeArchive("icon.png")
        assertThrows(IOException::class.java) { BookmarkBackupArchive.readListNames(archive) }
    }

    private fun makeArchive(vararg entries: String) = temp.newFile().apply {
        ZipOutputStream(outputStream()).use { zip ->
            for (name in entries) {
                zip.putNextEntry(ZipEntry(name))
                zip.write(byteArrayOf(1))
                zip.closeEntry()
            }
        }
    }
}
