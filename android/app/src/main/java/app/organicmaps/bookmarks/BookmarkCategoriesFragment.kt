package app.organicmaps.bookmarks

import android.app.Activity
import android.app.Dialog
import android.app.ProgressDialog
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.provider.DocumentsContract
import android.text.format.DateFormat
import android.view.View
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.LayoutRes
import app.organicmaps.MwmApplication
import app.organicmaps.R
import app.organicmaps.base.BaseMwmRecyclerFragment
import app.organicmaps.dialog.EditTextDialogFragment
import app.organicmaps.sdk.bookmarks.data.BookmarkCategory
import app.organicmaps.sdk.bookmarks.data.BookmarkManager
import app.organicmaps.sdk.bookmarks.data.BookmarkSharingResult
import app.organicmaps.sdk.bookmarks.data.DataChangedListener
import app.organicmaps.sdk.bookmarks.data.FileType
import app.organicmaps.sdk.util.StorageUtils
import app.organicmaps.sdk.util.concurrency.ThreadPool
import app.organicmaps.sdk.util.concurrency.UiThread
import app.organicmaps.sdk.util.log.Logger
import app.organicmaps.util.SharingUtils
import app.organicmaps.util.Utils
import app.organicmaps.util.bottomsheet.MenuBottomSheetFragment
import app.organicmaps.util.bottomsheet.MenuBottomSheetItem
import app.organicmaps.util.bottomsheet.create as exportMenuItems
import app.organicmaps.widget.recycler.CardSectionDividerDecoration
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File
import java.io.IOException
import java.util.Date

class BookmarkCategoriesFragment :
    BaseMwmRecyclerFragment<BookmarkCategoriesAdapter>(),
    BookmarkManager.BookmarksLoadingListener,
    CategoryListCallback,
    MenuBottomSheetFragment.MenuBottomSheetInterface {

    private var selectedCategory: BookmarkCategory? = null

    private var importDialog: Dialog? = null
    private var backupPreviewDialog: Dialog? = null

    private val categoriesUpdatesListener = DataChangedListener {
        adapter.setItems(BookmarkManager.INSTANCE.categories)
    }

    private val shareLauncher = SharingUtils.RegisterLauncher(this)

    private val startBookmarkListForResult =
        registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
            if (result.resultCode == Activity.RESULT_OK) {
                onDeleteActionSelected(requireSelectedCategory())
            }
        }

    private val startImportDirectoryForResult =
        registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
            if (result.resultCode == Activity.RESULT_OK) {
                importBookmarks(checkNotNull(result.data?.data) { "No directory returned by the picker" })
            }
        }

    private val createBackup = registerForActivityResult(ActivityResultContracts.CreateDocument(KMZ_MIME)) { uri ->
        uri?.let(::saveBackup)
    }

    private val openBackup = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        uri?.let(::previewBackup)
    }

    @LayoutRes
    override fun getLayoutRes(): Int = R.layout.fragment_bookmark_categories

    override fun createAdapter(): BookmarkCategoriesAdapter = BookmarkCategoriesAdapter(
        categories = BookmarkManager.INSTANCE.categories,
        onCategoryClick = ::openCategory,
        onCategoryMenuClick = ::showBottomMenu,
        categoryListCallback = this,
    )

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        savedInstanceState?.let {
            selectedCategory = Utils.getParcelable(it, EXTRA_SELECTED_CATEGORY, BookmarkCategory::class.java)
        }
        (childFragmentManager.findFragmentByTag(EditTextDialogFragment.TAG) as EditTextDialogFragment?)
            ?.setupNewListDialog()
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        recyclerView.addItemDecoration(CardSectionDividerDecoration(requireContext()))
        BookmarkManager.INSTANCE.addCategoriesUpdatesListener(categoriesUpdatesListener)
    }

    override fun onStart() {
        super.onStart()
        BookmarkManager.INSTANCE.addLoadingListener(this)
    }

    override fun onStop() {
        super.onStop()
        BookmarkManager.INSTANCE.removeLoadingListener(this)
    }

    override fun onDestroyView() {
        super.onDestroyView()
        BookmarkManager.INSTANCE.removeCategoriesUpdatesListener(categoriesUpdatesListener)
        // The import keeps running, but its dialog belongs to the Activity that is going away.
        dismissImportDialog()
        backupPreviewDialog?.dismiss()
        backupPreviewDialog = null
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        selectedCategory?.let { outState.putParcelable(EXTRA_SELECTED_CATEGORY, it) }
    }

    private fun openCategory(category: BookmarkCategory) {
        selectedCategory = category
        BookmarkListActivity.startForResult(this, startBookmarkListForResult, category)
    }

    private fun showBottomMenu(category: BookmarkCategory) {
        selectedCategory = category
        MenuBottomSheetFragment.newInstance(BOOKMARKS_CATEGORIES_MENU_ID, category.name)
            .show(childFragmentManager, BOOKMARKS_CATEGORIES_MENU_ID)
    }

    override fun getMenuBottomSheetItems(id: String): ArrayList<MenuBottomSheetItem> {
        val category = requireSelectedCategory()
        return ArrayList<MenuBottomSheetItem>().apply {
            add(MenuBottomSheetItem(R.string.edit, R.drawable.ic_settings) { onSettingsActionSelected(category) })
            add(
                MenuBottomSheetItem(
                    if (category.isVisible) R.string.hide else R.string.show,
                    if (category.isVisible) R.drawable.ic_hide else R.drawable.ic_show,
                ) { onShowActionSelected(category) },
            )
            addAll(
                exportMenuItems(hasAreas = category.areasCount > 0) { fileType ->
                    onShareActionSelected(category, fileType)
                },
            )
            // Disallow deleting the last category
            if (adapter.bookmarkCategories.size > 1) {
                add(MenuBottomSheetItem(R.string.delete, R.drawable.ic_delete) { onDeleteActionSelected(category) })
            }
        }
    }

    override fun onAddButtonClick() {
        EditTextDialogFragment
            .show(
                getString(R.string.bookmarks_create_new_group),
                getString(R.string.bookmarks_new_list_hint),
                getString(R.string.bookmark_set_name),
                getString(R.string.create),
                getString(R.string.cancel),
                CategoryValidator.MAX_NAME_LENGTH,
                this,
            ).setupNewListDialog()
    }

    private fun EditTextDialogFragment.setupNewListDialog() {
        setValidator(CategoryValidator())
        setTextSaveListener { BookmarkManager.INSTANCE.createCategory(it) }
    }

    override fun onImportButtonClick() {
        val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
            // Enable "Show SD card option", http://stackoverflow.com/a/31334967/1615876
            .putExtra("android.content.extra.SHOW_ADVANCED", true)

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            intent.putExtra(DocumentsContract.EXTRA_EXCLUDE_SELF, true)
        }

        if (intent.resolveActivity(requireActivity().packageManager) != null) {
            startImportDirectoryForResult.launch(intent)
        } else {
            showNoFileManagerError()
        }
    }

    override fun onExportButtonClick() {
        BookmarksSharingHelper.INSTANCE.prepareBookmarkCategoriesForSharing(requireActivity(), shareLauncher)
    }

    override fun onBackupButtonClick() {
        val context = requireContext()
        val lastBackup = context.getSharedPreferences(BACKUP_PREFS, Context.MODE_PRIVATE).getLong(LAST_BACKUP, 0)
        val lastBackupText = if (lastBackup == 0L) {
            getString(R.string.trip_bookmark_backup_never)
        } else {
            getString(
                R.string.trip_bookmark_backup_last,
                DateFormat.getMediumDateFormat(context).format(Date(lastBackup)),
                DateFormat.getTimeFormat(context).format(Date(lastBackup)),
            )
        }
        MaterialAlertDialogBuilder(context, R.style.MwmTheme_AlertDialog)
            .setTitle(R.string.trip_bookmark_backup)
            .setMessage(lastBackupText)
            .setPositiveButton(R.string.trip_bookmark_backup_save) { _, _ ->
                createBackup.launch("organic-maps-backup.kmz")
            }
            .setNeutralButton(R.string.trip_bookmark_backup_restore) { _, _ ->
                openBackup.launch(arrayOf("*/*"))
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    private fun saveBackup(uri: Uri) {
        val context = requireContext().applicationContext
        val started = BookmarksSharingHelper.INSTANCE.prepareBackup(requireActivity()) { result, done ->
            ThreadPool.getStorage().execute {
                val success = try {
                    if (result.code != BookmarkSharingResult.SUCCESS) throw IOException(result.errorString)
                    File(result.sharingPath).inputStream().use { input ->
                        val output = context.contentResolver.openOutputStream(uri, "w")
                            ?: throw IOException("Cannot open backup destination")
                        output.use { input.copyTo(it) }
                    }
                    context.getSharedPreferences(BACKUP_PREFS, Context.MODE_PRIVATE).edit()
                        .putLong(LAST_BACKUP, System.currentTimeMillis()).apply()
                    true
                } catch (e: IOException) {
                    Logger.e(TAG, "Cannot save backup", e)
                    false
                } catch (e: SecurityException) {
                    Logger.e(TAG, "Cannot access backup destination", e)
                    false
                } finally {
                    UiThread.run { done.run() }
                }
                UiThread.run {
                    val message = if (success) R.string.trip_bookmark_backup_saved else R.string.trip_bookmark_backup_failed
                    Toast.makeText(context, message, Toast.LENGTH_LONG).show()
                }
            }
        }
        if (!started) {
            Toast.makeText(context, R.string.trip_bookmark_backup_failed, Toast.LENGTH_LONG).show()
        }
    }

    private fun previewBackup(uri: Uri) {
        val context = requireContext().applicationContext
        val tempDirectory = File(StorageUtils.getTempPath(MwmApplication.from(context)))
        ThreadPool.getStorage().execute {
            var pending: File? = null
            try {
                val archive = File.createTempFile("bookmark-backup-", ".kmz", tempDirectory)
                pending = archive
                val source = context.contentResolver.openInputStream(uri) ?: throw IOException("Cannot open backup")
                source.use { input ->
                    archive.outputStream().use { output ->
                        val buffer = ByteArray(DEFAULT_BUFFER_SIZE)
                        var total = 0L
                        while (true) {
                            val count = input.read(buffer)
                            if (count < 0) break
                            total += count
                            if (total > BookmarkBackupArchive.MAX_BYTES) throw IOException("Backup exceeds the size limit")
                            output.write(buffer, 0, count)
                        }
                    }
                }
                val lists = BookmarkBackupArchive.readListNames(archive)
                UiThread.run {
                    if (!isResumed) {
                        archive.delete()
                        return@run
                    }
                    val names = lists.joinToString("\n", limit = PREVIEW_LISTS)
                    var accepted = false
                    backupPreviewDialog?.dismiss()
                    backupPreviewDialog = MaterialAlertDialogBuilder(requireContext(), R.style.MwmTheme_AlertDialog)
                        .setTitle(R.string.trip_bookmark_backup_restore)
                        .setMessage(getString(R.string.trip_bookmark_backup_preview, lists.size, names))
                        .setPositiveButton(R.string.trip_bookmark_backup_restore) { _, _ ->
                            accepted = true
                            BookmarkManager.INSTANCE.loadBookmarksFile(archive.absolutePath, true)
                        }
                        .setNegativeButton(R.string.cancel, null)
                        .setOnDismissListener {
                            if (!accepted) archive.delete()
                            backupPreviewDialog = null
                        }
                        .show()
                }
            } catch (e: IOException) {
                pending?.delete()
                reportBackupReadFailure(context, e)
            } catch (e: SecurityException) {
                pending?.delete()
                reportBackupReadFailure(context, e)
            }
        }
    }

    private fun reportBackupReadFailure(context: Context, error: Exception) {
        Logger.e(TAG, "Cannot read backup", error)
        UiThread.run { Toast.makeText(context, R.string.trip_bookmark_backup_invalid, Toast.LENGTH_LONG).show() }
    }

    private fun onShareActionSelected(category: BookmarkCategory, fileType: FileType) {
        BookmarksSharingHelper.INSTANCE
            .prepareBookmarkCategoryForSharing(requireActivity(), shareLauncher, category.id, fileType)
    }

    private fun onSettingsActionSelected(category: BookmarkCategory) {
        startActivity(
            Intent(requireActivity(), BookmarkCategorySettingsActivity::class.java)
                .putExtra(BookmarkCategorySettingsActivity.EXTRA_BOOKMARK_CATEGORY, category),
        )
    }

    private fun onShowActionSelected(category: BookmarkCategory) = category.toggleVisibility()

    private fun onDeleteActionSelected(category: BookmarkCategory) {
        BookmarkManager.INSTANCE.deleteCategory(category.id)
    }

    private fun showNoFileManagerError() {
        MaterialAlertDialogBuilder(requireActivity(), R.style.MwmTheme_AlertDialog)
            .setMessage(R.string.error_no_file_manager_app)
            .setPositiveButton(android.R.string.ok) { dialog, _ -> dialog.dismiss() }
            .show()
    }

    private fun importBookmarks(rootUri: Uri) {
        val appContext: Context = requireContext().applicationContext
        importDialog = showImportDialog()

        Logger.d(TAG, "Importing bookmarks from $rootUri")
        val tempDir = File(StorageUtils.getTempPath(MwmApplication.from(appContext)))
        val resolver = appContext.contentResolver
        ThreadPool.getStorage().execute {
            var found = 0
            StorageUtils.listContentProviderFilesRecursively(resolver, rootUri) { uri ->
                if (BookmarkManager.INSTANCE.importBookmarksFile(resolver, uri, tempDir)) {
                    found++
                }
            }
            UiThread.run {
                dismissImportDialog()
                val message = appContext.resources.getQuantityString(R.plurals.bookmarks_detect_message, found, found)
                Toast.makeText(appContext, message, Toast.LENGTH_LONG).show()
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun showImportDialog(): Dialog = ProgressDialog(requireActivity(), R.style.MwmTheme_ProgressDialog).apply {
        setMessage(getString(R.string.wait_several_minutes))
        setProgressStyle(ProgressDialog.STYLE_SPINNER)
        isIndeterminate = true
        setCancelable(false)
        show()
    }

    private fun dismissImportDialog() {
        importDialog?.dismiss()
        importDialog = null
    }

    override fun onBookmarksFileImportFailed() {
        Utils.showSnackbar(requireActivity(), requireView(), R.string.load_kmz_failed)
    }

    private fun requireSelectedCategory(): BookmarkCategory =
        checkNotNull(selectedCategory) { "Invalid attempt to use null selected category." }

    private companion object {
        val TAG: String = BookmarkCategoriesFragment::class.java.simpleName
        const val BOOKMARKS_CATEGORIES_MENU_ID = "BOOKMARKS_CATEGORIES_BOTTOM_SHEET"
        const val EXTRA_SELECTED_CATEGORY = "selected_category"
        const val BACKUP_PREFS = "bookmarks_backup"
        const val LAST_BACKUP = "last_backup"
        const val KMZ_MIME = "application/vnd.google-earth.kmz"
        const val PREVIEW_LISTS = 10
    }
}
