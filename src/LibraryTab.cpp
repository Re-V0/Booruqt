// Copyright (c) 2026 re-v0
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "LibraryTab.h"
#include "Blacklist.h"
#include "DownloadManager.h"
#include "FolderAccessGuard.h"
#include "GalleryModel.h"
#include "GalleryView.h"
#include "LibraryDatabase.h"
#include "LibraryImport.h"
#include "Paging.h"
#include "TagLineEdit.h"
#include "ThumbnailLoader.h"
#include "AnimatedThumbnails.h"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QCompleter>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemModel>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHash>
#include <QImage>
#include <QImageReader>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProgressDialog>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QSplitter>
#include <QStandardPaths>
#include <QStringListModel>
#include <QThread>
#include <QTimer>
#include <QTreeView>
#include <QUrl>
#include <QVBoxLayout>

namespace {

constexpr int kLibraryPageSize = 300;
constexpr int kTagSuggestDelayMs = 120;
// Downloads of one batch finish one after another; the list is read once.
constexpr int kLibraryRefreshDelayMs = 500;

// A path as typed: "~" is the home folder, surrounding spaces and quotes
// (pasted from a file manager) go.
QString expandedPath(const QString &typed)
{
    QString path = typed.trimmed();
    if (path.size() >= 2 && ((path.startsWith(QLatin1Char('"')) && path.endsWith(QLatin1Char('"')))
                             || (path.startsWith(QLatin1Char('\'')) && path.endsWith(QLatin1Char('\''))))) {
        path = path.mid(1, path.size() - 2).trimmed();
    }
    if (path == QStringLiteral("~"))
        path = QDir::homePath();
    else if (path.startsWith(QStringLiteral("~/")))
        path = QDir::homePath() + path.mid(1);
    return path.isEmpty() ? path : QDir::cleanPath(QDir::fromNativeSeparators(path));
}

// rename() fails across filesystems; falls back to copy + remove.
bool moveFileOnce(const QString &from, const QString &to)
{
    if (QFile::rename(from, to))
        return true;
    if (!QFile::copy(from, to))
        return false;
    if (QFile::remove(from))
        return true;
    QFile::remove(to);
    return false;
}

// Windows refuses to move a file another thread or program has open for
// that moment - this tab decoding its thumbnail, an antivirus scan - so a
// failed move is tried again a few times before the file counts as skipped.
bool moveFile(const QString &from, const QString &to)
{
    constexpr int kAttempts = 5;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        if (attempt > 0)
            QThread::msleep(100);
        if (moveFileOnce(from, to))
            return true;
        if (!QFile::exists(from))
            return false; // nothing to wait for
    }
    return false;
}

} // namespace

LibraryTab::LibraryTab(LibraryDatabase *library, DownloadManager *downloadManager, QWidget *parent)
    : QWidget(parent),
      m_library(library),
      m_downloadManager(downloadManager)
{
    buildUi();
    setupTagCompleter();
    m_libraryAnimations = new AnimatedThumbnails(m_libraryView, m_libraryModel, this);

    // The loader starts at the default cell; a slider change resizes it.
    m_libraryThumbnailLoader->setTargetSize(GalleryView::thumbnailSizeForCell(
        QSize(GalleryView::kDefaultThumbnailSize, GalleryView::kDefaultThumbnailSize)));

    connect(m_libraryThumbnailLoader, &ThumbnailLoader::thumbnailReady, this, &LibraryTab::onLibraryThumbnailReady);
    connect(m_libraryView->verticalScrollBar(), &QScrollBar::valueChanged,
            this, &LibraryTab::requestVisibleLibraryThumbnails);
    connect(m_libraryView, &QListView::customContextMenuRequested,
            this, &LibraryTab::showLibraryContextMenu);
    connect(m_libraryView, &QListView::clicked, this, &LibraryTab::onLibraryClicked);
    connect(m_librarySearchButton, &QPushButton::clicked, this, &LibraryTab::searchLibrary);
    connect(m_libraryLoadMoreButton, &QPushButton::clicked, this, &LibraryTab::loadMoreLibrary);
    connect(m_libraryTagsEdit, &QLineEdit::returnPressed, this, &LibraryTab::searchLibrary);
    connect(m_libraryFolderCombo, &QComboBox::currentIndexChanged, this, &LibraryTab::onLibraryFolderChanged);
    connect(m_newFolderButton, &QPushButton::clicked, this, &LibraryTab::createNewLibraryFolder);
    connect(m_deleteFolderButton, &QPushButton::clicked, this, &LibraryTab::deleteCurrentLibraryFolder);
    connect(m_importButton, &QPushButton::clicked, this, &LibraryTab::chooseFilesToImport);
    // Files and folders dropped on the grid are imported too.
    m_libraryView->viewport()->setAcceptDrops(true);
    m_libraryView->viewport()->installEventFilter(this);
    connect(m_libraryTreeViewCheck, &QCheckBox::toggled, this, &LibraryTab::toggleLibraryTreeView);
    connect(m_libraryIncludeSubfoldersCheck, &QCheckBox::toggled, this, &LibraryTab::searchLibrary);
    connect(m_libraryFolderTree->selectionModel(), &QItemSelectionModel::currentChanged,
            this, &LibraryTab::onLibraryFolderTreeSelectionChanged);
    connect(m_libraryRootFolderList, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row != 0)
            return; // only one row exists; ignore deselection (-1)
        m_libraryFolderTree->clearSelection();
        m_libraryFolderTree->setCurrentIndex(QModelIndex());
        updateLibraryDeleteFolderButtonState();
        searchLibrary();
    });

    m_thumbnailReloadTimer = new QTimer(this);
    m_thumbnailReloadTimer->setSingleShot(true);
    m_thumbnailReloadTimer->setInterval(GalleryView::kThumbnailReloadDelayMs);
    connect(m_thumbnailReloadTimer, &QTimer::timeout, this, [this]() {
        GalleryView::reloadThumbnails(m_libraryView, m_libraryModel, m_libraryThumbnailLoader);
    });

    m_libraryRefreshTimer = new QTimer(this);
    m_libraryRefreshTimer->setSingleShot(true);
    m_libraryRefreshTimer->setInterval(kLibraryRefreshDelayMs);
    connect(m_libraryRefreshTimer, &QTimer::timeout, this, &LibraryTab::refreshIfLibraryChanged);

    // Delete key removes selected library items, scoped to focus.
    auto *deleteShortcut = new QShortcut(QKeySequence::Delete, m_libraryView);
    deleteShortcut->setContext(Qt::WidgetShortcut);
    connect(deleteShortcut, &QShortcut::activated, this, &LibraryTab::deleteSelectedLibraryItems);
}

void LibraryTab::start()
{
    populateLibraryFolders();
    searchLibrary();
}

void LibraryTab::applyThumbnailSize(int value)
{
    const QSize size(value, value);
    if (m_librarySizeSlider->value() != value) {
        const QSignalBlocker blocker(m_librarySizeSlider);
        m_librarySizeSlider->setValue(value);
    }
    const QSize thumbnailSize = GalleryView::thumbnailSizeForCell(size);
    // Thumbnails already shown were decoded for the old size: too small ones
    // would stay blurred, too large ones would be scaled on every repaint.
    if (thumbnailSize != m_libraryThumbnailLoader->targetSize() && m_libraryModel->rowCount() > 0)
        m_thumbnailReloadTimer->start();
    m_libraryThumbnailLoader->setTargetSize(thumbnailSize);
    GalleryView::setCellSize(m_libraryView, size);
    requestVisibleLibraryThumbnails();
}

void LibraryTab::noteLibraryChanged()
{
    m_libraryChanged = true;
    m_libraryRefreshTimer->start();
}

void LibraryTab::refreshIfLibraryChanged()
{
    if (!m_libraryChanged)
        return;
    // Reading the list again drops the selection and scrolls to the top.
    const bool untouched = !m_libraryView->selectionModel()->hasSelection()
        && m_libraryView->verticalScrollBar()->value() == 0;
    // Hidden: showEvent() reads it. Being worked with: it stays marked for
    // showEvent() or the next search.
    if (!isVisible() || !untouched)
        return;
    searchLibrary();
}

void LibraryTab::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (m_libraryChanged)
        searchLibrary();
}

void LibraryTab::setupTagCompleter()
{
    // setWidget() instead of QLineEdit::setCompleter(): only the tag being
    // typed gets replaced, not the whole line. Arrow keys work in the popup.
    m_libraryTagSuggestModel = new QStringListModel(this);
    m_libraryTagCompleter = new QCompleter(m_libraryTagSuggestModel, this);
    m_libraryTagCompleter->setCaseSensitivity(Qt::CaseInsensitive);
    m_libraryTagCompleter->setCompletionMode(QCompleter::PopupCompletion);
    m_libraryTagCompleter->setWidget(m_libraryTagsEdit);
    connect(m_libraryTagCompleter, QOverload<const QString &>::of(&QCompleter::activated), this,
            [this](const QString &tag) { m_libraryTagsEdit->acceptCompletion(tag); });
    connect(m_libraryTagsEdit, &QLineEdit::textEdited, this, &LibraryTab::onLibraryTagsEdited);

    m_libraryTagSuggestTimer = new QTimer(this);
    m_libraryTagSuggestTimer->setSingleShot(true);
    m_libraryTagSuggestTimer->setInterval(kTagSuggestDelayMs);
    connect(m_libraryTagSuggestTimer, &QTimer::timeout, this, &LibraryTab::showLibraryTagSuggestions);

    // Installed after QCompleter's own filter, so this one sees keys first.
    m_libraryTagCompleter->popup()->installEventFilter(this);
}

bool LibraryTab::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_libraryView->viewport()) {
        const auto localPaths = [](const QMimeData *mime) {
            QStringList paths;
            if (mime && mime->hasUrls()) {
                for (const QUrl &url : mime->urls()) {
                    if (url.isLocalFile())
                        paths.append(url.toLocalFile());
                }
            }
            return paths;
        };
        if (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove) {
            auto *drag = static_cast<QDragMoveEvent *>(event);
            if (!localPaths(drag->mimeData()).isEmpty()) {
                drag->setDropAction(Qt::CopyAction);
                drag->accept();
                return true;
            }
        } else if (event->type() == QEvent::Drop) {
            auto *drop = static_cast<QDropEvent *>(event);
            const QStringList paths = localPaths(drop->mimeData());
            if (!paths.isEmpty()) {
                drop->setDropAction(Qt::CopyAction);
                drop->accept();
                // After the drop has ended: the question would otherwise
                // open while the file manager still waits for an answer.
                QTimer::singleShot(0, this, [this, paths]() { importPaths(paths); });
                return true;
            }
        }
    }
    if (event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter) {
            // With no row highlighted the list has nothing to accept, so the
            // keypress belongs to the search rather than to the completer.
            if (watched == m_libraryTagCompleter->popup()
                && !m_libraryTagCompleter->popup()->currentIndex().isValid()) {
                m_libraryTagCompleter->popup()->hide();
                m_libraryTagsEdit->clearSuggestion();
                searchLibrary();
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void LibraryTab::onLibraryTagsEdited()
{
    const QString token = m_libraryTagsEdit->currentToken();
    if (token.size() < 2 || !m_library) {
        m_libraryTagSuggestTimer->stop();
        m_libraryTagCompleter->popup()->hide();
        return;
    }
    m_libraryTagSuggestTimer->start();
}

void LibraryTab::showLibraryTagSuggestions()
{
    // Read again: the text may have changed while the timer ran.
    const QString token = m_libraryTagsEdit->currentToken();
    if (token.size() < 2 || !m_library)
        return;
    showTagSuggestions(m_libraryTagCompleter, m_library->suggestTags(token, 10), token);
}

void LibraryTab::buildUi()
{
    m_libraryModel = new GalleryModel(this);
    // Library thumbnails are local files: nothing to cache.
    m_libraryThumbnailLoader = new ThumbnailLoader(this, /*useDiskCache=*/false);

    auto *rootLayout = new QVBoxLayout(this);

    auto *folderBar = new QHBoxLayout();
    folderBar->addWidget(new QLabel(tr("Folder:"), this));
    m_libraryFolderCombo = new QComboBox(this);
    m_libraryTreeViewCheck = new QCheckBox(tr("Widok drzewa"), this);
    // Lives inside the tree pane: it only ever applied to tree selections.
    m_libraryIncludeSubfoldersCheck = new QCheckBox(tr("z podfolderami"), this);
    m_newFolderButton = new QPushButton(tr("Nowy folder..."), this);
    m_deleteFolderButton = new QPushButton(tr("Usuń folder..."), this);
    m_importButton = new QPushButton(tr("Importuj pliki..."), this);
    m_importButton->setObjectName(QStringLiteral("importButton"));
    m_importButton->setToolTip(tr("Kopiuje obrazy i wideo z dowolnego miejsca do wybranego folderu biblioteki. "
                                  "Pliki i foldery można też upuścić na siatkę."));
    folderBar->addWidget(m_libraryFolderCombo, 1);
    folderBar->addWidget(m_libraryTreeViewCheck);
    folderBar->addWidget(m_newFolderButton);
    folderBar->addWidget(m_deleteFolderButton);
    folderBar->addWidget(m_importButton);
    rootLayout->addLayout(folderBar);

    auto *searchBar = new QHBoxLayout();
    m_libraryTagsEdit = new TagLineEdit(this);
    m_libraryTagsEdit->setPlaceholderText(tr("filtruj po tagach (puste = wszystko)..."));
    m_librarySearchButton = new QPushButton(tr("Szukaj w bibliotece"), this);
    m_libraryLoadMoreButton = new QPushButton(tr("Wczytaj więcej"), this);
    m_libraryLoadMoreButton->setEnabled(false);
    m_librarySizeSlider = new QSlider(Qt::Horizontal, this);
    m_librarySizeSlider->setRange(120, 400);
    m_librarySizeSlider->setValue(GalleryView::kDefaultThumbnailSize);
    m_librarySizeSlider->setFixedWidth(140);
    searchBar->addWidget(m_libraryTagsEdit, 1);
    searchBar->addWidget(m_librarySearchButton);
    searchBar->addWidget(m_libraryLoadMoreButton);
    searchBar->addSpacing(16);
    searchBar->addWidget(new QLabel(tr("Rozmiar miniatur:"), this));
    searchBar->addWidget(m_librarySizeSlider);
    connect(m_librarySizeSlider, &QSlider::valueChanged, this, &LibraryTab::thumbnailSizeChanged);
    rootLayout->addLayout(searchBar);

    // Live nested-folder tree, hidden by default. Root set in refreshLibraryFolderTreeRoot().
    m_libraryFsModel = new QFileSystemModel(this);
    m_libraryFsModel->setFilter(QDir::Dirs | QDir::NoDotAndDotDot);

    m_libraryFolderTree = new QTreeView(this);
    m_libraryFolderTree->setModel(m_libraryFsModel);
    // Tree root has no visible row - see m_libraryRootFolderList for that.
    m_libraryFolderTree->setHeaderHidden(true);
    for (int col = 1; col < m_libraryFsModel->columnCount(); ++col)
        m_libraryFolderTree->hideColumn(col);
    m_libraryFolderTree->setSelectionMode(QAbstractItemView::SingleSelection);

    m_libraryRootFolderList = new QListWidget(this);
    m_libraryRootFolderList->addItem(tr("(folder główny)"));
    m_libraryRootFolderList->setCurrentRow(0);
    m_libraryRootFolderList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_libraryRootFolderList->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_libraryRootFolderList->setFixedHeight(m_libraryRootFolderList->sizeHintForRow(0)
        + 2 * m_libraryRootFolderList->frameWidth() + 4);

    m_libraryTreePane = new QWidget(this);
    auto *treePaneLayout = new QVBoxLayout(m_libraryTreePane);
    treePaneLayout->setContentsMargins(0, 0, 0, 0);
    treePaneLayout->setSpacing(0);
    treePaneLayout->addWidget(m_libraryIncludeSubfoldersCheck);
    treePaneLayout->addWidget(m_libraryRootFolderList);
    treePaneLayout->addWidget(m_libraryFolderTree, 1);
    m_libraryTreePane->setMaximumWidth(280);
    m_libraryTreePane->hide();

    auto *splitter = new QSplitter(Qt::Horizontal, this);
    splitter->addWidget(m_libraryTreePane);
    m_libraryView = new QListView(splitter);
    // The object names are for the tests, which find the widgets by them.
    m_libraryView->setObjectName(QStringLiteral("libraryView"));
    m_libraryView->setModel(m_libraryModel);
    GalleryView::configure(m_libraryView);
    splitter->addWidget(m_libraryView);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    rootLayout->addWidget(splitter, 1);

    m_libraryStatusLabel = new QLabel(this);
    m_libraryStatusLabel->setObjectName(QStringLiteral("libraryStatusLabel"));
    rootLayout->addWidget(m_libraryStatusLabel);
}

void LibraryTab::chooseDownloadDir()
{
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("downloadDirDialog"));
    dialog.setWindowTitle(tr("Folder pobierania"));
    dialog.resize(560, 0);
    auto *layout = new QVBoxLayout(&dialog);
    auto *label = new QLabel(tr("Główny folder biblioteki - tu trafiają pobrane pliki:"), &dialog);
    layout->addWidget(label);

    auto *row = new QHBoxLayout();
    auto *edit = new QLineEdit(QDir::toNativeSeparators(m_downloadManager->downloadDir()), &dialog);
    edit->setObjectName(QStringLiteral("downloadDirEdit"));
    edit->setClearButtonEnabled(true);
    // Folders are suggested while typing.
    auto *folders = new QFileSystemModel(&dialog);
    folders->setFilter(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Drives);
    folders->setRootPath(QString());
    auto *completer = new QCompleter(folders, &dialog);
    completer->setCompletionMode(QCompleter::PopupCompletion);
    edit->setCompleter(completer);
    auto *browse = new QPushButton(tr("Przeglądaj..."), &dialog);
    row->addWidget(edit, 1);
    row->addWidget(browse);
    layout->addLayout(row);
    label->setBuddy(edit);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);

    connect(browse, &QPushButton::clicked, &dialog, [&dialog, edit]() {
        const QString picked = QFileDialog::getExistingDirectory(&dialog, tr("Folder pobierania"),
                                                                 expandedPath(edit->text()));
        if (!picked.isEmpty())
            edit->setText(QDir::toNativeSeparators(picked));
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    // Checked before the dialog closes, so a mistyped path can be corrected.
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&dialog, edit]() {
        const QString path = expandedPath(edit->text());
        if (path.isEmpty() || !QDir::isAbsolutePath(path)) {
            QMessageBox::warning(&dialog, tr("Folder pobierania"),
                tr("Podaj pełną ścieżkę folderu, na przykład %1.")
                    .arg(QDir::toNativeSeparators(QDir::homePath() + QStringLiteral("/Pictures/blairqt"))));
            return;
        }
        const QFileInfo info(path);
        if (info.exists() && !info.isDir()) {
            QMessageBox::warning(&dialog, tr("Folder pobierania"),
                tr("%1 to plik, nie folder.").arg(QDir::toNativeSeparators(path)));
            return;
        }
        if (!info.exists()) {
            if (QMessageBox::question(&dialog, tr("Folder pobierania"),
                    tr("Folder %1 nie istnieje. Utworzyć go?").arg(QDir::toNativeSeparators(path)),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) != QMessageBox::Yes) {
                return;
            }
            if (!QDir().mkpath(path)) {
                QMessageBox::warning(&dialog, tr("Folder pobierania"),
                    tr("Nie można utworzyć folderu %1.").arg(QDir::toNativeSeparators(path)));
                return;
            }
        }
        edit->setText(QDir::toNativeSeparators(path));
        dialog.accept();
    });

    if (dialog.exec() != QDialog::Accepted)
        return;
    changeDownloadDir(expandedPath(edit->text()));
}

void LibraryTab::changeDownloadDir(const QString &newDir)
{
    const QString oldDir = m_downloadManager->downloadDir();
    const QString dir = QDir::cleanPath(newDir);
    if (dir.isEmpty())
        return;

    const QString oldCanonical = QDir(oldDir).canonicalPath();
    const QString newCanonical = QDir(dir).canonicalPath();
    const bool sameDir = oldCanonical == newCanonical;
    // One folder inside the other would copy the tree into itself.
    const bool nested = !sameDir && !oldCanonical.isEmpty() && !newCanonical.isEmpty()
        && (newCanonical.startsWith(oldCanonical + QLatin1Char('/'))
            || oldCanonical.startsWith(newCanonical + QLatin1Char('/')));

    // The library's files of the old folder: still there (they can be moved
    // along), or already in the new one, at the same place under it (moved
    // by hand: only their entries need the new path).
    QVector<Post> oldPosts;
    QVector<QPair<QString, QString>> foundMoved;
    if (!sameDir && m_library && m_library->isOpen()) {
        const QDir oldRoot(oldDir);
        const QDir newRoot(dir);
        const QVector<Post> indexed = m_library->search(QString(), -1, 0, oldDir, /*includeSubdirs=*/true);
        for (const Post &post : indexed) {
            if (QFile::exists(post.localFilePath)) {
                oldPosts.append(post);
                continue;
            }
            const QString there = newRoot.filePath(oldRoot.relativeFilePath(QDir::cleanPath(post.localFilePath)));
            if (QFile::exists(there))
                foundMoved.append({post.localFilePath, there});
        }
    }
    if (nested)
        oldPosts.clear();

    if (nested) {
        QMessageBox::information(this, tr("Folder pobierania"),
            tr("Jeden z folderów zawiera się w drugim, więc pliki nie zostaną przeniesione. "
               "Folder pobierania zostanie zmieniony, a dotychczasowe pliki zostaną na miejscu."));
    }

    bool moveLibrary = false;
    if (!oldPosts.isEmpty()) {
        moveLibrary = QMessageBox::question(this, tr("Folder pobierania"),
            tr("W starym folderze jest %1 plik(ów) z biblioteki. Przenieść je razem z podfolderami "
               "i tagami do nowego folderu?\n\nNie - pliki zostaną w starym miejscu i będą widoczne "
               "tylko w \"(wszystkie foldery)\".").arg(oldPosts.size()),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes;
    }

    m_downloadManager->setDownloadDir(dir);
    QSettings settings;
    settings.setValue(QStringLiteral("downloadDir"), dir);

    QStringList messages;
    if (!foundMoved.isEmpty()) {
        m_library->updatePostPaths(foundMoved);
        messages.append(tr("Podpięto %1 plik(ów) biblioteki, które już były w nowym folderze.").arg(foundMoved.size()));
    }
    if (moveLibrary)
        messages.append(relocateLibrary(oldDir, dir, oldPosts));

    refreshLibraryFolderTreeRoot();
    populateLibraryFolders();
    searchLibrary();
    if (!messages.isEmpty())
        m_libraryStatusLabel->setText(messages.join(QLatin1Char(' ')));
}

QString LibraryTab::relocateLibrary(const QString &oldDir, const QString &newDir, const QVector<Post> &posts)
{
    const QDir oldRoot(oldDir);
    const QDir newRoot(newDir);

    // Recreates every subfolder, including empty ones.
    QDirIterator it(oldDir, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        newRoot.mkpath(oldRoot.relativeFilePath(it.filePath()));
    }

    QProgressDialog progress(tr("Przenoszenie biblioteki..."), tr("Anuluj"), 0, posts.size(), this);
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(500);

    // Path updates are written in batches: one transaction per file meant
    // one disk sync per file. Batches stay small so that a crash mid-move
    // leaves at most this many index entries behind the files on disk.
    constexpr int kPathBatchSize = 100;
    QVector<QPair<QString, QString>> pendingPaths;

    int moved = 0;
    int skipped = 0;
    for (int i = 0; i < posts.size(); ++i) {
        progress.setValue(i);
        if (progress.wasCanceled())
            break;

        const QString oldPath = posts.at(i).localFilePath;
        const QString newPath = newRoot.filePath(oldRoot.relativeFilePath(oldPath));
        QDir().mkpath(QFileInfo(newPath).absolutePath());
        if (QFile::exists(newPath) || !moveFile(oldPath, newPath)) {
            ++skipped;
            continue;
        }

        const QString oldSidecar = DownloadManager::sidecarPathFor(oldPath);
        if (QFile::exists(oldSidecar))
            moveFile(oldSidecar, DownloadManager::sidecarPathFor(newPath));
        pendingPaths.append({oldPath, newPath});
        if (pendingPaths.size() >= kPathBatchSize) {
            m_library->updatePostPaths(pendingPaths);
            pendingPaths.clear();
        }
        ++moved;
    }
    m_library->updatePostPaths(pendingPaths);
    progress.setValue(posts.size());

    return skipped == 0
        ? tr("Przeniesiono %1 plik(ów) do %2.").arg(moved).arg(newDir)
        : tr("Przeniesiono %1 plik(ów) do %2, %3 pominiętych (plik już istnieje, brak pliku lub błąd zapisu).")
              .arg(moved).arg(newDir).arg(skipped);
}

void LibraryTab::refreshLibraryFolderTreeRoot()
{
    // mkpath first: an empty/nonexistent dir falls back to the whole filesystem.
    const QString dir = m_downloadManager->downloadDir();
    if (dir.isEmpty())
        return;
    QDir().mkpath(dir);

    m_libraryFsModel->setRootPath(dir);
    m_libraryFolderTree->setRootIndex(m_libraryFsModel->index(dir));
}

void LibraryTab::searchLibrary()
{
    fetchLibraryPage(/*append=*/false);
}

void LibraryTab::loadMoreLibrary()
{
    fetchLibraryPage(/*append=*/true);
}

void LibraryTab::fetchLibraryPage(bool append)
{
    if (!m_library || !m_library->isOpen()) {
        m_libraryStatusLabel->setText(tr("Baza biblioteki niedostępna."));
        return;
    }

    if (!append) {
        m_libraryLastId = 0;
        m_libraryThumbnailLoader->cancelAll();
        m_libraryModel->clear();
        // The new rows are requested at the current size from the start.
        m_thumbnailReloadTimer->stop();
        m_libraryChanged = false;
        m_libraryRefreshTimer->stop();
    }
    const QString query = m_libraryTagsEdit->text().trimmed();

    // Folder filter runs in SQL, so it isn't limited to the newest page.
    QString dirFilter;
    const QString folderSelection = currentLibraryFolderSelection();
    if (folderSelection != QStringLiteral("*")) {
        const QString downloadDir = m_downloadManager->downloadDir();
        dirFilter = folderSelection.isEmpty() ? downloadDir : downloadDir + QLatin1Char('/') + folderSelection;
    }
    const bool includeSubfolders = m_libraryIncludeSubfoldersCheck && m_libraryIncludeSubfoldersCheck->isChecked();

    // Library posts come from several sources; cache each one's rules.
    const bool filtering = Blacklist::appliesToLibrary();
    QHash<QString, QStringList> rulesBySource;

    int hidden = 0;
    int fetched = 0;
    QVector<Post> visible;
    // A batch the blacklist empties completely would make "Wczytaj więcej" look
    // dead, so keep reading batches until something shows up or rows run out.
    for (int batch = 0; batch < kMaxAutoLoadChain; ++batch) {
        const QVector<Post> posts = m_library->search(query, kLibraryPageSize, m_libraryLastId,
                                                      dirFilter, includeSubfolders);
        fetched = posts.size();
        if (fetched == 0)
            break;
        // The cursor follows the raw rows, so filtered-out posts aren't re-read.
        m_libraryLastId = posts.last().libraryId;

        for (const Post &post : posts) {
            if (!filtering) {
                visible.append(post);
                continue;
            }
            if (!rulesBySource.contains(post.sourceName))
                rulesBySource.insert(post.sourceName, Blacklist::effectiveTags(post.sourceName));
            if (Blacklist::blocks(post, rulesBySource.value(post.sourceName)))
                ++hidden;
            else
                visible.append(post);
        }

        if (!visible.isEmpty() || fetched < kLibraryPageSize)
            break;
    }
    // A full last batch means the database still has rows below the cursor.
    m_libraryLoadMoreButton->setEnabled(fetched == kLibraryPageSize);

    m_libraryModel->appendPosts(visible);

    QString status = tr("Biblioteka: %1 wyników (z %2 pobranych łącznie)")
        .arg(m_libraryModel->rowCount()).arg(m_library->count());
    if (hidden > 0)
        status += QLatin1Char(' ') + tr("- ukryto %1 przez czarną listę").arg(hidden);
    m_libraryStatusLabel->setText(status);

    requestVisibleLibraryThumbnails();
}

void LibraryTab::populateLibraryFolders()
{
    const QString previousSelection = m_libraryFolderCombo->currentData().toString();
    const bool hadSelection = m_libraryFolderCombo->count() > 0;

    m_libraryFolderCombo->blockSignals(true);
    m_libraryFolderCombo->clear();
    m_libraryFolderCombo->addItem(tr("(wszystkie foldery)"), QStringLiteral("*"));
    m_libraryFolderCombo->addItem(tr("(folder główny)"), QString());
    for (const QString &folder : libraryFolderNames())
        m_libraryFolderCombo->addItem(folder, folder);

    if (hadSelection) {
        const int idx = m_libraryFolderCombo->findData(previousSelection);
        m_libraryFolderCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    m_libraryFolderCombo->blockSignals(false);

    // blockSignals() above skipped onLibraryFolderChanged(); update manually.
    updateLibraryDeleteFolderButtonState();
}

QStringList LibraryTab::libraryFolderNames() const
{
    // Recursive: returns every nested subfolder, not just direct children.
    const QString downloadDir = m_downloadManager->downloadDir();
    QDir root(downloadDir);
    QStringList names;
    QDirIterator it(downloadDir, QDir::Dirs | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        names.append(root.relativeFilePath(it.filePath()));
    }
    names.sort(Qt::CaseInsensitive);
    return names;
}

QString LibraryTab::currentLibraryFolderSelection() const
{
    if (m_libraryTreeViewCheck->isChecked()) {
        const QModelIndex idx = m_libraryFolderTree->currentIndex();
        if (!idx.isValid())
            return QString(); // nothing selected in the tree = the root-folder row above it
        const QString downloadDirAbs = QDir(m_downloadManager->downloadDir()).absolutePath();
        const QString selectedAbs = QDir(m_libraryFsModel->filePath(idx)).absolutePath();
        if (selectedAbs == downloadDirAbs)
            return QString();
        return QDir(downloadDirAbs).relativeFilePath(selectedAbs);
    }
    return m_libraryFolderCombo ? m_libraryFolderCombo->currentData().toString() : QStringLiteral("*");
}

QString LibraryTab::selectedFolderPath() const
{
    const QString downloadDir = m_downloadManager->downloadDir();
    const QString selection = currentLibraryFolderSelection();
    if (selection.isEmpty() || selection == QStringLiteral("*"))
        return downloadDir;
    return downloadDir + QLatin1Char('/') + selection;
}

void LibraryTab::chooseFilesToImport()
{
    QStringList patterns;
    for (const QByteArray &format : QImageReader::supportedImageFormats())
        patterns.append(QStringLiteral("*.") + QString::fromLatin1(format));
    for (const QString &video : {QStringLiteral("webm"), QStringLiteral("mp4"), QStringLiteral("m4v"),
                                 QStringLiteral("mov"), QStringLiteral("mkv"), QStringLiteral("avi")})
        patterns.append(QStringLiteral("*.") + video);
    const QString filter = tr("Obrazy i wideo (%1)").arg(patterns.join(QLatin1Char(' ')))
        + QStringLiteral(";;") + tr("Wszystkie pliki (*)");
    const QStringList files = QFileDialog::getOpenFileNames(this, tr("Importuj pliki do biblioteki"),
        QStandardPaths::writableLocation(QStandardPaths::PicturesLocation), filter);
    if (!files.isEmpty())
        importPaths(files);
}

void LibraryTab::importPaths(const QStringList &paths, bool askForTags)
{
    if (paths.isEmpty() || !m_library)
        return;
    const QString target = selectedFolderPath();

    QStringList tags;
    if (askForTags) {
        bool ok = false;
        const QString text = QInputDialog::getText(this, tr("Importuj pliki do biblioteki"),
            tr("Kopie trafią do: %1\nOryginały zostaną na swoim miejscu.\n\n"
               "Tagi dla wszystkich importowanych plików (opcjonalnie, oddzielone spacjami):")
                .arg(QDir::toNativeSeparators(target)),
            QLineEdit::Normal, QString(), &ok);
        if (!ok)
            return;
        tags = text.split(QRegularExpression(QStringLiteral("[\\s,]+")), Qt::SkipEmptyParts);
    }

    QGuiApplication::setOverrideCursor(Qt::WaitCursor);
    const LibraryImport::Result result = LibraryImport::importPaths(m_library, paths, target,
                                                                    m_downloadManager->downloadDir(), tags);
    QGuiApplication::restoreOverrideCursor();

    populateLibraryFolders();
    searchLibrary();

    QStringList parts;
    parts.append(tr("Zaimportowano %1 plik(ów) do %2.").arg(result.imported).arg(QDir::toNativeSeparators(target)));
    if (result.alreadyInLibrary > 0)
        parts.append(tr("%1 już było w bibliotece.").arg(result.alreadyInLibrary));
    if (result.notMedia > 0)
        parts.append(tr("%1 pominiętych - to nie obraz ani wideo.").arg(result.notMedia));
    if (!result.errors.isEmpty())
        parts.append(tr("Błędy: %1. Pierwszy: %2").arg(result.errors.size()).arg(result.errors.first()));
    m_libraryStatusLabel->setText(parts.join(QLatin1Char(' ')));
}

void LibraryTab::updateLibraryDeleteFolderButtonState()
{
    const QString selection = currentLibraryFolderSelection();
    m_deleteFolderButton->setEnabled(!selection.isEmpty() && selection != QStringLiteral("*"));
}

void LibraryTab::onLibraryFolderChanged(int index)
{
    Q_UNUSED(index);
    updateLibraryDeleteFolderButtonState();
    searchLibrary();
}

void LibraryTab::onLibraryFolderTreeSelectionChanged(const QModelIndex &current, const QModelIndex &previous)
{
    Q_UNUSED(previous);
    // Root-folder row and tree selection stay mutually exclusive.
    m_libraryRootFolderList->blockSignals(true);
    m_libraryRootFolderList->setCurrentRow(current.isValid() ? -1 : 0);
    m_libraryRootFolderList->blockSignals(false);

    updateLibraryDeleteFolderButtonState();
    searchLibrary();
}

void LibraryTab::toggleLibraryTreeView(bool enabled)
{
    m_libraryTreePane->setVisible(enabled);
    m_libraryFolderCombo->setDisabled(enabled);
    if (enabled) {
        // Re-sync in case the tree kept a stale selection while hidden.
        m_libraryRootFolderList->blockSignals(true);
        m_libraryRootFolderList->setCurrentRow(m_libraryFolderTree->currentIndex().isValid() ? -1 : 0);
        m_libraryRootFolderList->blockSignals(false);
    }
    updateLibraryDeleteFolderButtonState();
    searchLibrary();
}

void LibraryTab::createNewLibraryFolder()
{
    // In tree mode, creates a child of the currently selected folder.
    QString parentRelative;
    if (m_libraryTreeViewCheck->isChecked()) {
        const QString selection = currentLibraryFolderSelection();
        if (selection != QStringLiteral("*"))
            parentRelative = selection;
    }

    bool ok = false;
    const QString name = QInputDialog::getText(this, tr("Nowy folder"), tr("Nazwa folderu:"),
                                                QLineEdit::Normal, QString(), &ok).trimmed();
    if (!ok || name.isEmpty())
        return;
    if (name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\'))) {
        QMessageBox::warning(this, tr("Nowy folder"), tr("Nazwa folderu nie może zawierać \"/\" ani \"\\\"."));
        return;
    }

    const QString relativePath = parentRelative.isEmpty() ? name : parentRelative + QLatin1Char('/') + name;
    const QString fullTargetPath = m_downloadManager->downloadDir() + QLatin1Char('/') + relativePath;
    if (!FolderAccessGuard::isAllowed(fullTargetPath)) {
        QMessageBox::warning(this, tr("Nowy folder"), tr("Ta lokalizacja jest poza dozwolonym zakresem dostępu."));
        return;
    }
    QDir(m_downloadManager->downloadDir()).mkpath(relativePath);
    populateLibraryFolders();

    if (m_libraryTreeViewCheck->isChecked()) {
        const QModelIndex idx = m_libraryFsModel->index(fullTargetPath);
        if (idx.isValid()) {
            m_libraryFolderTree->setCurrentIndex(idx);
            m_libraryFolderTree->scrollTo(idx);
        }
    } else {
        const int idx = m_libraryFolderCombo->findData(relativePath);
        if (idx >= 0)
            m_libraryFolderCombo->setCurrentIndex(idx);
    }
}

void LibraryTab::deleteCurrentLibraryFolder()
{
    const QString folderName = currentLibraryFolderSelection();
    if (folderName.isEmpty() || folderName == QStringLiteral("*"))
        return; // guards against the "all"/root sentinel selections

    const QString downloadDir = m_downloadManager->downloadDir();
    const QString folderPath = QDir(downloadDir).filePath(folderName);
    if (!FolderAccessGuard::isAllowed(folderPath)) {
        QMessageBox::warning(this, tr("Usuń folder"), tr("Ta lokalizacja jest poza dozwolonym zakresem dostępu."));
        return;
    }
    QDir dir(folderPath);
    if (!dir.exists())
        return;

    // Refuses to recurse; delete subfolders first.
    const QStringList subfolders = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    if (!subfolders.isEmpty()) {
        QMessageBox::warning(this, tr("Usuń folder"),
            tr("Folder \"%1\" zawiera podfoldery (%2) - usuń je najpierw.")
                .arg(folderName, subfolders.join(QStringLiteral(", "))));
        return;
    }

    // Hidden tag sidecars don't count toward "this folder has files" - only
    // the real images do; sidecars just follow their image when it moves.
    const QStringList entries = dir.entryList(QDir::Files, QDir::Name);
    QStringList visibleFiles;
    for (const QString &entry : entries) {
        if (!entry.startsWith(QLatin1Char('.')))
            visibleFiles.append(entry);
    }

    const QString question = visibleFiles.isEmpty()
        ? tr("Usunąć pusty folder \"%1\"?").arg(folderName)
        : tr("Folder \"%1\" zawiera %2 plik(ów). Zostaną przeniesione do folderu głównego, "
             "a pusty folder zostanie usunięty. Kontynuować?").arg(folderName).arg(visibleFiles.size());

    if (QMessageBox::question(this, tr("Usuń folder"), question,
                               QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) {
        return;
    }

    int skipped = 0;
    for (const QString &fileName : visibleFiles) {
        const QString oldPath = QDir(folderPath).filePath(fileName);
        const QString newPath = QDir(downloadDir).filePath(fileName);
        if (QFile::exists(newPath)) {
            ++skipped; // leave it behind rather than clobber/lose it silently
            continue;
        }
        // moveFile(): a subfolder can be a different mount than the root.
        if (!moveFile(oldPath, newPath)) {
            ++skipped; // counted, so the message below does not overstate
            continue;
        }

        const QString oldSidecar = DownloadManager::sidecarPathFor(oldPath);
        if (QFile::exists(oldSidecar))
            moveFile(oldSidecar, DownloadManager::sidecarPathFor(newPath));
        if (m_library)
            m_library->updatePostPath(oldPath, newPath);
    }

    // Only succeeds if truly empty; a moved-file collision blocks removal.
    const bool removed = dir.rmdir(folderPath);

    if (removed && m_libraryTreeViewCheck->isChecked()) {
        // Selection moves to the parent, or the root row if that's it.
        const QString parentPath = QFileInfo(folderPath).absolutePath();
        if (QDir(parentPath) == QDir(downloadDir)) {
            m_libraryFolderTree->setCurrentIndex(QModelIndex());
            m_libraryRootFolderList->setCurrentRow(0);
        } else {
            const QModelIndex parentIdx = m_libraryFsModel->index(parentPath);
            if (parentIdx.isValid())
                m_libraryFolderTree->setCurrentIndex(parentIdx);
        }
    }

    populateLibraryFolders();
    searchLibrary();

    if (!removed && skipped > 0) {
        m_libraryStatusLabel->setText(tr("Nie udało się usunąć folderu \"%1\" - %2 plik(ów) nie dało się przenieść.")
            .arg(folderName).arg(skipped));
    } else if (!removed) {
        // Nothing was skipped, so what blocks rmdir is leftover hidden files
        // (a tag sidecar whose image is already gone).
        dir.refresh();
        const QStringList leftover = dir.entryList(QDir::Files | QDir::Hidden, QDir::Name);
        m_libraryStatusLabel->setText(tr("Nie udało się usunąć folderu \"%1\" - zostało w nim %2 ukrytych plików.")
            .arg(folderName).arg(leftover.size()));
    } else if (!visibleFiles.isEmpty()) {
        m_libraryStatusLabel->setText(tr("Usunięto folder \"%1\", przeniesiono %2 plik(ów) do folderu głównego.")
            .arg(folderName).arg(visibleFiles.size() - skipped));
    } else {
        m_libraryStatusLabel->setText(tr("Usunięto pusty folder \"%1\".").arg(folderName));
    }
}

void LibraryTab::moveSelectedLibraryItems(const QString &targetFolderName)
{
    const QModelIndexList selected = m_libraryView->selectionModel()->selectedIndexes();
    if (selected.isEmpty())
        return;

    const QString downloadDir = m_downloadManager->downloadDir();
    const QString targetDir = targetFolderName.isEmpty() ? downloadDir : QDir(downloadDir).filePath(targetFolderName);
    if (!FolderAccessGuard::isAllowed(targetDir)) {
        m_libraryStatusLabel->setText(tr("Ta lokalizacja jest poza dozwolonym zakresem dostępu."));
        return;
    }
    QDir().mkpath(targetDir);

    int moved = 0;
    int skipped = 0;
    for (const QModelIndex &idx : selected) {
        const Post &post = m_libraryModel->postAt(idx.row());
        if (post.localFilePath.isEmpty())
            continue;

        const QFileInfo fi(post.localFilePath);
        const QString newPath = QDir(targetDir).filePath(fi.fileName());
        // Compared cleaned: a stored path may carry a "//".
        if (QDir::cleanPath(newPath) == QDir::cleanPath(post.localFilePath))
            continue; // already there

        if (QFile::exists(newPath)) {
            ++skipped; // don't clobber an existing file with the same name
            continue;
        }
        // moveFile(): the target folder can be a different mount.
        if (!moveFile(post.localFilePath, newPath)) {
            ++skipped;
            continue;
        }

        const QString oldSidecar = DownloadManager::sidecarPathFor(post.localFilePath);
        if (QFile::exists(oldSidecar))
            moveFile(oldSidecar, DownloadManager::sidecarPathFor(newPath));

        if (m_library)
            m_library->updatePostPath(post.localFilePath, newPath);
        ++moved;
    }

    populateLibraryFolders();
    searchLibrary();

    m_libraryStatusLabel->setText(skipped > 0
        ? tr("Przeniesiono %1 plik(ów), %2 pominiętych (plik już istnieje w celu albo błąd zapisu).").arg(moved).arg(skipped)
        : tr("Przeniesiono %1 plik(ów).").arg(moved));
}

void LibraryTab::onLibraryThumbnailReady(int row, QPixmap pixmap)
{
    if (!pixmap.isNull())
        m_libraryModel->setThumbnail(row, pixmap);
}

void LibraryTab::requestVisibleLibraryThumbnails()
{
    GalleryView::requestVisibleRows(m_libraryView, m_libraryModel, m_libraryThumbnailLoader);
    m_libraryAnimations->refresh();
}

void LibraryTab::setAnimatedThumbnails(bool enabled)
{
    m_libraryAnimations->setEnabled(enabled);
}

void LibraryTab::onLibraryClicked(const QModelIndex &index)
{
    if (!index.isValid())
        return;
    emit postClicked(m_libraryModel->postAt(index.row()), m_libraryModel->thumbnailAt(index.row()));
}

void LibraryTab::showLibraryContextMenu(const QPoint &pos)
{
    const QModelIndex clicked = m_libraryView->indexAt(pos);
    if (!clicked.isValid())
        return;

    if (!m_libraryView->selectionModel()->isSelected(clicked))
        m_libraryView->selectionModel()->select(clicked, QItemSelectionModel::ClearAndSelect);

    const Post post = m_libraryModel->postAt(clicked.row());
    const int selectedCount = m_libraryView->selectionModel()->selectedIndexes().size();

    QMenu menu(this);
    if (!post.localFilePath.isEmpty()) {
        QAction *openFileAction = menu.addAction(tr("Otwórz plik"));
        const QString path = post.localFilePath;
        connect(openFileAction, &QAction::triggered, this, [path]() {
            QDesktopServices::openUrl(QUrl::fromLocalFile(path));
        });

        QAction *showInManagerAction = menu.addAction(tr("Pokaż w menedżerze plików"));
        const QString folder = QFileInfo(path).absolutePath();
        connect(showInManagerAction, &QAction::triggered, this, [folder]() {
            QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
        });

        menu.addSeparator();

        // Not for a video: there is no image in it to copy.
        if (!clipboardImageUrl(post).isEmpty()) {
            QAction *copyImageAction = menu.addAction(tr("Kopiuj obraz do schowka"));
            connect(copyImageAction, &QAction::triggered, this, [path]() {
                const QImage image(path);
                if (!image.isNull())
                    QGuiApplication::clipboard()->setImage(image);
            });
        }

        QAction *copyPathAction = menu.addAction(tr("Kopiuj ścieżkę pliku"));
        connect(copyPathAction, &QAction::triggered, this, [path]() {
            QGuiApplication::clipboard()->setText(path);
        });

        QMenu *moveMenu = menu.addMenu(tr("Przenieś do... (%1)").arg(selectedCount));
        QAction *rootAction = moveMenu->addAction(tr("Folder główny"));
        connect(rootAction, &QAction::triggered, this, [this]() { moveSelectedLibraryItems(QString()); });
        const QStringList folders = libraryFolderNames();
        if (!folders.isEmpty())
            moveMenu->addSeparator();
        for (const QString &folderName : folders) {
            QAction *folderAction = moveMenu->addAction(folderName);
            connect(folderAction, &QAction::triggered, this, [this, folderName]() {
                moveSelectedLibraryItems(folderName);
            });
        }
        moveMenu->addSeparator();
        QAction *newFolderMoveAction = moveMenu->addAction(tr("Nowy folder..."));
        connect(newFolderMoveAction, &QAction::triggered, this, [this]() {
            bool ok = false;
            const QString name = QInputDialog::getText(this, tr("Nowy folder"), tr("Nazwa folderu:"),
                                                        QLineEdit::Normal, QString(), &ok).trimmed();
            if (ok && !name.isEmpty())
                moveSelectedLibraryItems(name);
        });
    }
    if (m_library && !post.localFilePath.isEmpty() && selectedCount == 1) {
        QAction *editTagsAction = menu.addAction(tr("Edytuj tagi..."));
        editTagsAction->setObjectName(QStringLiteral("editTagsAction"));
        const int row = clicked.row();
        connect(editTagsAction, &QAction::triggered, this, [this, row]() { editLibraryPostTags(row); });
    }
    if (m_library) {
        int edited = 0;
        for (const QModelIndex &index : m_libraryView->selectionModel()->selectedIndexes()) {
            const QString path = m_libraryModel->postAt(index.row()).localFilePath;
            if (!path.isEmpty() && m_library->tagState(path).edited)
                ++edited;
        }
        if (edited > 0) {
            QAction *revertAction = menu.addAction(tr("Przywróć oryginalne tagi (%1)").arg(edited));
            revertAction->setObjectName(QStringLiteral("revertTagsAction"));
            connect(revertAction, &QAction::triggered, this, &LibraryTab::revertSelectedLibraryTags);
        }
    }
    if (!post.tags.isEmpty()) {
        QAction *copyTagsAction = menu.addAction(tr("Kopiuj tagi"));
        const QString tagsText = post.tags.join(QLatin1Char(' '));
        connect(copyTagsAction, &QAction::triggered, this, [tagsText]() {
            QGuiApplication::clipboard()->setText(tagsText);
        });
    }
    if (!post.postPageUrl.isEmpty()) {
        QAction *openPageAction = menu.addAction(tr("Otwórz stronę posta w przeglądarce"));
        const QString url = post.postPageUrl;
        connect(openPageAction, &QAction::triggered, this, [url]() {
            QDesktopServices::openUrl(QUrl(url));
        });
    }

    menu.addSeparator();
    QAction *deleteAction = menu.addAction(tr("Usuń z dysku i biblioteki (%1)").arg(selectedCount));
    connect(deleteAction, &QAction::triggered, this, &LibraryTab::deleteSelectedLibraryItems);

    menu.exec(m_libraryView->viewport()->mapToGlobal(pos));
}

void LibraryTab::editLibraryPostTags(int row)
{
    if (!m_library || row < 0 || row >= m_libraryModel->rowCount())
        return;
    const QString path = m_libraryModel->postAt(row).localFilePath;
    const LibraryDatabase::TagState state = m_library->tagState(path);
    if (!state.found) {
        m_libraryStatusLabel->setText(tr("Tego pliku nie ma już w bibliotece."));
        return;
    }

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("editTagsDialog"));
    dialog.setWindowTitle(tr("Edytuj tagi - %1").arg(QFileInfo(path).fileName()));
    dialog.resize(520, 380);
    auto *layout = new QVBoxLayout(&dialog);

    layout->addWidget(new QLabel(tr("Tagi oddzielone spacjami (podkreślnik łączy słowa jednego tagu):"), &dialog));
    auto *edit = new QPlainTextEdit(state.tags.join(QLatin1Char(' ')), &dialog);
    edit->setObjectName(QStringLiteral("tagsEdit"));
    layout->addWidget(edit, 1);

    // The originals stay in view while editing: what is being changed.
    auto *originalLabel = new QLabel(&dialog);
    originalLabel->setObjectName(QStringLiteral("originalTagsLabel"));
    originalLabel->setWordWrap(true);
    originalLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    const QString originalText = state.originalTags.isEmpty()
        ? tr("(brak)") : state.originalTags.join(QLatin1Char(' '));
    originalLabel->setTextFormat(Qt::RichText);
    originalLabel->setText(QStringLiteral("<b>%1</b> %2")
        .arg(tr("Oryginalne tagi:").toHtmlEscaped(), originalText.toHtmlEscaped()));
    layout->addWidget(originalLabel);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QPushButton *restore = buttons->addButton(tr("Przywróć oryginalne"), QDialogButtonBox::ResetRole);
    restore->setObjectName(QStringLiteral("restoreOriginalButton"));
    const QString originalJoined = state.originalTags.join(QLatin1Char(' '));
    const auto updateRestore = [edit, restore, originalJoined]() {
        restore->setEnabled(edit->toPlainText().simplified() != originalJoined);
    };
    updateRestore();
    connect(edit, &QPlainTextEdit::textChanged, &dialog, updateRestore);
    connect(restore, &QPushButton::clicked, &dialog, [edit, originalJoined]() {
        edit->setPlainText(originalJoined);
    });
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    edit->setFocus();

    if (dialog.exec() != QDialog::Accepted)
        return;

    // OK without a change writes nothing and reports nothing.
    if (edit->toPlainText().simplified() == state.tags.join(QLatin1Char(' ')))
        return;

    QStringList stored;
    if (!m_library->setPostTags(path, {edit->toPlainText()}, &stored)) {
        m_libraryStatusLabel->setText(tr("Nie udało się zapisać tagów."));
        return;
    }
    applyEditedTags(path, stored);
    const bool edited = m_library->tagState(path).edited;
    m_libraryStatusLabel->setText(edited
        ? tr("Zapisano tagi (%1). Oryginalne zostały zachowane.").arg(stored.size())
        : tr("Tagi są znów oryginalne (%1).").arg(stored.size()));
}

void LibraryTab::revertSelectedLibraryTags()
{
    if (!m_library)
        return;
    int reverted = 0;
    for (const QModelIndex &index : m_libraryView->selectionModel()->selectedIndexes()) {
        const QString path = m_libraryModel->postAt(index.row()).localFilePath;
        if (path.isEmpty() || !m_library->tagState(path).edited)
            continue;
        QStringList stored;
        if (m_library->revertPostTags(path, &stored)) {
            applyEditedTags(path, stored);
            ++reverted;
        }
    }
    m_libraryStatusLabel->setText(tr("Przywrócono oryginalne tagi: %1.").arg(reverted));
}

void LibraryTab::applyEditedTags(const QString &path, const QStringList &tags)
{
    // Other tools (and a later import) read the sidecar: it follows the
    // edit, but only where one already is and only inside allowed folders.
    const QString sidecar = DownloadManager::sidecarPathFor(path);
    if (QFile::exists(sidecar) && FolderAccessGuard::isAllowed(sidecar))
        DownloadManager::writeSidecar(sidecar, tags);

    // By path, not by row: the grid may have been read again meanwhile.
    for (int row = 0; row < m_libraryModel->rowCount(); ++row) {
        if (m_libraryModel->postAt(row).localFilePath != path)
            continue;
        m_libraryModel->setPostTags(row, tags);
        // Rewrites the details panel, which may show this post's old tags.
        emit postClicked(m_libraryModel->postAt(row), m_libraryModel->thumbnailAt(row));
        break;
    }
}

void LibraryTab::deleteSelectedLibraryItems()
{
    const QModelIndexList selected = m_libraryView->selectionModel()->selectedIndexes();
    if (selected.isEmpty())
        return;

    const auto button = QMessageBox::question(this, tr("Usuń z biblioteki"),
        tr("Trwale usunąć %1 plik(ów) z dysku i biblioteki? Tej operacji nie można cofnąć.").arg(selected.size()),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (button != QMessageBox::Yes)
        return;

    QList<int> rows;
    int failed = 0;
    // Files outside the allowed folders: their index entry goes, they stay.
    int leftOnDisk = 0;
    for (const QModelIndex &idx : selected) {
        const Post &post = m_libraryModel->postAt(idx.row());
        if (!post.localFilePath.isEmpty()) {
            // Only the actual disk write is allow-list-gated - a stale/orphaned
            // DB row (file already gone, or outside the allow-list) must still
            // be removable, since that's just our own index, not a filesystem write.
            const bool exists = QFile::exists(post.localFilePath);
            if (exists && !FolderAccessGuard::isAllowed(post.localFilePath)) {
                ++leftOnDisk;
            } else if (exists) {
                // A file that stays on disk keeps its row: dropping only the
                // index entry would hide a file the user believes is gone.
                if (!QFile::remove(post.localFilePath)) {
                    ++failed;
                    continue;
                }
                QFile::remove(DownloadManager::sidecarPathFor(post.localFilePath));
            }
            if (m_library)
                m_library->removePost(post.localFilePath);
        }
        rows.append(idx.row());
    }

    m_libraryModel->removeRows(rows);
    // Pending thumbnails are keyed by row, and removeRows() just shifted the
    // rows: drop them and request again for the new positions.
    m_libraryThumbnailLoader->cancelAll();
    m_libraryModel->resetMissingThumbnails();
    requestVisibleLibraryThumbnails();
    QString status = tr("Usunięto %1 plik(ów) (%2 wszystkich w bibliotece).")
        .arg(rows.size() - leftOnDisk).arg(m_library ? m_library->count() : 0);
    if (failed > 0)
        status += QLatin1Char(' ') + tr("%1 nie dało się usunąć (brak uprawnień?).").arg(failed);
    // Without this the user would take a file that is still there for gone.
    if (leftOnDisk > 0) {
        status += QLatin1Char(' ') + tr("%1 usunięto tylko z biblioteki - plik został na dysku, "
                                        "bo leży poza dozwolonymi folderami.").arg(leftOnDisk);
    }
    m_libraryStatusLabel->setText(status);
    emit postsDeleted();
}
