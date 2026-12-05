/*
 * Bittorrent Client using Qt and libtorrent.
 * Copyright (C) 2024-2026  Vladimir Golovnev <glassez@yandex.ru>
 * Copyright (C) 2024  Radu Carpa <radu.carpa@cern.ch>
 * Copyright (C) 2017  Mike Tzou (Chocobo1)
 * Copyright (C) 2010  Christophe Dumez <chris@qbittorrent.org>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 * In addition, as a special exception, the copyright holders give permission to
 * link this program with the OpenSSL project's "OpenSSL" library (or with
 * modified versions of it that use the same license as the "OpenSSL" library),
 * and distribute the linked executables. You must obey the GNU General Public
 * License in all respects for all of the code used other than "OpenSSL".  If you
 * modify file(s), you may extend this exception to your version of the file(s),
 * but you are not obligated to do so. If you do not wish to do so, delete this
 * exception statement from your version.
 */

#include "torrentcreatordialog.h"

#include <functional>
#include <optional>

#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QSet>
#include <QSignalBlocker>
#include <QThread>
#include <QThreadPool>
#include <QUrl>

#include "base/bittorrent/session.h"
#include "base/bittorrent/torrent.h"
#include "base/bittorrent/torrentcreator.h"
#include "base/bittorrent/torrentdescriptor.h"
#include "base/global.h"
#include "base/utils/fs.h"
#include "base/utils/misc.h"
#include "ui_torrentcreatordialog.h"
#include "utils.h"

#define SETTINGS_KEY(name) u"TorrentCreator/" name

namespace
{
    // When the root file/directory of the created torrent is a symlink, we want to keep the symlink name in the torrent.
    // On Windows, however, QFileDialog::DontResolveSymlinks disables shortcuts (.lnk files) expansion, making it impossible to pick a file if its path contains a shortcut.
    // As of NTFS symlinks, they don't seem to be resolved anyways.
#ifndef Q_OS_WIN
    const QFileDialog::Options FILE_DIALOG_OPTIONS {QFileDialog::DontResolveSymlinks};
#else
    const QFileDialog::Options FILE_DIALOG_OPTIONS {};
#endif

    bool isRootDirectory(const Path &path)
    {
        if (QDir(path.data()).isRoot() || path.parentPath().isEmpty())
            return true;

#ifdef Q_OS_WIN
        if (path.data().startsWith(u"//"))
            return (path.data().split(u'/', Qt::SkipEmptyParts).size() <= 2);
#endif
        return false;
    }

    QString pathKey(const Path &path)
    {
        return ((Path::CASE_SENSITIVITY == Qt::CaseInsensitive) ? path.data().toCaseFolded() : path.data());
    }

    class PieceCalculationThread final : public QThread
    {
        Q_OBJECT
        Q_DISABLE_COPY_MOVE(PieceCalculationThread)

    public:
        using CalcFunc = std::function<int ()>;

        explicit PieceCalculationThread(CalcFunc calc, QObject *parent = nullptr)
            : QThread(parent)
            , m_calc {std::move(calc)}
        {
        }

        ~PieceCalculationThread() override
        {
            wait();
        }

    signals:
        void resultReady(int pieces);

    private:
        void run() override
        {
            emit resultReady(m_calc());
        }

        CalcFunc m_calc;
    };
}

TorrentCreatorDialog::TorrentCreatorDialog(QWidget *parent, const Path &defaultPath)
    : QDialog(parent)
    , m_ui(new Ui::TorrentCreatorDialog)
    , m_threadPool {new QThreadPool(this)}
    , m_storeDialogSize(SETTINGS_KEY(u"Size"_s))
    , m_storePieceSize(SETTINGS_KEY(u"PieceSize"_s))
    , m_storeIgnoreDotfiles(SETTINGS_KEY(u"IgnoreDotfiles"_s))
    , m_storePrivateTorrent(SETTINGS_KEY(u"PrivateTorrent"_s))
    , m_storeStartSeeding(SETTINGS_KEY(u"StartSeeding"_s))
    , m_storeIgnoreRatio(SETTINGS_KEY(u"IgnoreRatio"_s))
#ifdef QBT_USES_LIBTORRENT2
    , m_storeTorrentFormat(SETTINGS_KEY(u"TorrentFormat"_s))
#else
    , m_storeOptimizeAlignment(SETTINGS_KEY(u"OptimizeAlignment"_s))
    , m_paddedFileSizeLimit(SETTINGS_KEY(u"PaddedFileSizeLimit"_s))
#endif
    , m_storeLastAddPath(SETTINGS_KEY(u"LastAddPath"_s))
    , m_storeTrackerList(SETTINGS_KEY(u"TrackerList"_s))
    , m_storeWebSeedList(SETTINGS_KEY(u"WebSeedList"_s))
    , m_storeComments(SETTINGS_KEY(u"Comments"_s))
    , m_storeLastSavePath(SETTINGS_KEY(u"LastSavePath"_s))
    , m_storeSource(SETTINGS_KEY(u"Source"_s))
{
    m_ui->setupUi(this);

    m_ui->comboPieceSize->addItem(tr("Auto"), 0);
    for (int i = 4; i <= 17; ++i)
    {
        const int size = 1024 << i;
        const QString displaySize = Utils::Misc::friendlyUnit(size, false, 0);
        m_ui->comboPieceSize->addItem(displaySize, size);
    }

    m_ui->buttonBox->button(QDialogButtonBox::Ok)->setText(tr("Create Torrent"));
    m_ui->textInputPath->setMode(FileSystemPathEdit::Mode::ReadOnly);
    m_ui->removeSelectedFilesButton->setEnabled(false);
    m_ui->clearSelectedFilesButton->setEnabled(false);

    connect(m_ui->textInputPath, &FileSystemPathEdit::selectedPathChanged, this, [this](const Path &)
    {
        m_selectedFiles.clear();
        updateExplicitSelectionUi();
        updateProgressBar(0);
    });
    connect(m_ui->addFileButton, &QPushButton::clicked, this, &TorrentCreatorDialog::onAddFileButtonClicked);
    connect(m_ui->addFolderButton, &QPushButton::clicked, this, &TorrentCreatorDialog::onAddFolderButtonClicked);
    connect(m_ui->addSelectedFilesButton, &QPushButton::clicked, this, &TorrentCreatorDialog::onAddSelectedFilesButtonClicked);
    connect(m_ui->removeSelectedFilesButton, &QPushButton::clicked, this, &TorrentCreatorDialog::onRemoveSelectedFilesButtonClicked);
    connect(m_ui->clearSelectedFilesButton, &QPushButton::clicked, this, &TorrentCreatorDialog::onClearSelectedFilesButtonClicked);
    connect(m_ui->selectedFilesList, &QListWidget::itemSelectionChanged, this, [this]()
    {
        m_ui->removeSelectedFilesButton->setEnabled(!m_ui->selectedFilesList->selectedItems().isEmpty());
    });
    connect(m_ui->buttonBox, &QDialogButtonBox::accepted, this, &TorrentCreatorDialog::onCreateButtonClicked);
    connect(m_ui->buttonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_ui->buttonCalcTotalPieces, &QPushButton::clicked, this, &TorrentCreatorDialog::onCalculatePiecesButtonClicked);
    connect(m_ui->checkStartSeeding, &QCheckBox::clicked, m_ui->checkIgnoreShareLimits, &QWidget::setEnabled);

    loadSettings();
    updateInputPath(defaultPath);

    m_threadPool->setMaxThreadCount(1);
    m_threadPool->setObjectName("TorrentCreatorDialog m_threadPool");

#ifdef QBT_USES_LIBTORRENT2
    m_ui->checkOptimizeAlignment->hide();
#else
    m_ui->widgetTorrentFormat->hide();
#endif
}

TorrentCreatorDialog::~TorrentCreatorDialog()
{
    saveSettings();

    delete m_threadPool;
    delete m_ui;
}

void TorrentCreatorDialog::updateInputPath(const Path &path)
{
    if (path.isEmpty() || m_isCreatingTorrent) return;

    if (m_ui->textInputPath->selectedPath() != path)
    {
        m_isExplicitSelection = false;
        m_ui->textInputPath->setSelectedPath(path);
        return;
    }

    // Selecting the same path through a legacy workflow still leaves explicit mode.
    clearExplicitSelection();
    updateProgressBar(0);
}

void TorrentCreatorDialog::onAddFolderButtonClicked()
{
    const QString oldPath = m_ui->textInputPath->selectedPath().data();
    const Path path {QFileDialog::getExistingDirectory(this, tr("Select folder")
            , oldPath, (QFileDialog::ShowDirsOnly | FILE_DIALOG_OPTIONS))};
    updateInputPath(path);
}

void TorrentCreatorDialog::onAddFileButtonClicked()
{
    const QString oldPath = m_ui->textInputPath->selectedPath().data();
    const Path path {QFileDialog::getOpenFileName(this, tr("Select file"), oldPath, QString(), nullptr, FILE_DIALOG_OPTIONS)};
    updateInputPath(path);
}

void TorrentCreatorDialog::onAddSelectedFilesButtonClicked()
{
    const Path sourcePath {m_ui->textInputPath->selectedPath()};
    if (sourcePath.isEmpty())
    {
        QMessageBox::information(this, tr("Select files"), tr("Select a folder first."));
        return;
    }

    const Path sourceRoot {QFileInfo(sourcePath.data()).absoluteFilePath()};
    if (!Utils::Fs::isDir(sourceRoot) || isRootDirectory(sourceRoot))
    {
        QMessageBox::information(this, tr("Select files"), tr("Select a non-root folder first."));
        return;
    }

    QFileDialog fileDialog(this, tr("Select files"), sourceRoot.data());
    QFileDialog::Options fileDialogOptions = FILE_DIALOG_OPTIONS;
#ifdef Q_OS_WIN
    fileDialogOptions |= QFileDialog::DontUseNativeDialog;
#endif
    fileDialog.setOptions(fileDialogOptions);
    fileDialog.setFileMode(QFileDialog::ExistingFiles);
    fileDialog.setAcceptMode(QFileDialog::AcceptOpen);
    fileDialog.setFilter(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
    if (fileDialog.exec() != QDialog::Accepted)
        return;

    const QStringList fileNames = fileDialog.selectedFiles();
    if (fileNames.isEmpty())
        return;

    QSet<QString> selectedPathKeys;
    for (const Path &filePath : m_selectedFiles)
        selectedPathKeys.insert(pathKey(filePath));

    PathList selectedPaths;
    for (const QString &fileName : fileNames)
    {
        const Path filePath {QFileInfo(fileName).absoluteFilePath()};
        if (!filePath.hasAncestor(sourceRoot))
        {
            QMessageBox::warning(this, tr("Invalid selection")
                , tr("All selected files must be inside the selected folder."));
            return;
        }
        const QString key = pathKey(filePath);
        if (!selectedPathKeys.contains(key))
        {
            selectedPathKeys.insert(key);
            selectedPaths.append(filePath);
        }
    }

    m_selectedFiles.append(selectedPaths);
    m_isExplicitSelection = true;
    updateExplicitSelectionUi();
    updateProgressBar(0);
}

void TorrentCreatorDialog::onRemoveSelectedFilesButtonClicked()
{
    for (int index = m_ui->selectedFilesList->count() - 1; index >= 0; --index)
    {
        if (m_ui->selectedFilesList->item(index)->isSelected())
            m_selectedFiles.removeAt(index);
    }
    updateExplicitSelectionUi();
    updateProgressBar(0);
}

void TorrentCreatorDialog::onClearSelectedFilesButtonClicked()
{
    m_selectedFiles.clear();
    updateExplicitSelectionUi();
    updateProgressBar(0);
}

void TorrentCreatorDialog::clearExplicitSelection()
{
    m_selectedFiles.clear();
    m_isExplicitSelection = false;
    updateExplicitSelectionUi();
}

void TorrentCreatorDialog::updateExplicitSelectionUi()
{
    const Path sourceRoot {QFileInfo(m_ui->textInputPath->selectedPath().data()).absoluteFilePath()};
    QSet<QString> selectedRelativePathKeys;
    for (const QListWidgetItem *item : m_ui->selectedFilesList->selectedItems())
        selectedRelativePathKeys.insert(pathKey(Path(item->text())));

    {
        const QSignalBlocker signalBlocker {m_ui->selectedFilesList};
        m_ui->selectedFilesList->clear();
        for (const Path &filePath : m_selectedFiles)
        {
            const Path relativePath = sourceRoot.relativePathOf(filePath);
            auto *item = new QListWidgetItem(relativePath.data(), m_ui->selectedFilesList);
            item->setSelected(selectedRelativePathKeys.contains(pathKey(relativePath)));
        }
    }

    m_ui->selectedFilesCountLabel->setText(tr("Selected files: %1").arg(m_selectedFiles.size()));
    // An empty explicit list must not fall back to sharing the whole folder.
    m_ui->explicitSelectionWidget->setVisible(m_isExplicitSelection);
    m_ui->checkIgnoreDotfiles->setEnabled(!m_isExplicitSelection);
    m_ui->clearSelectedFilesButton->setEnabled(!m_selectedFiles.isEmpty());
    m_ui->removeSelectedFilesButton->setEnabled(!m_ui->selectedFilesList->selectedItems().isEmpty());
    m_ui->labelTotalPieces->setText(QString::number(0));
    ++m_pieceCalculationGeneration;
}

bool TorrentCreatorDialog::buildRelativeFileList(const Path &sourcePath, PathList *relativeFiles) const
{
    Q_ASSERT(relativeFiles);
    relativeFiles->clear();

    if (sourcePath.isEmpty())
        return false;

    const Path sourceRoot {QFileInfo(sourcePath.data()).absoluteFilePath()};
    if (!Utils::Fs::isDir(sourceRoot) || isRootDirectory(sourceRoot) || m_selectedFiles.isEmpty())
        return false;

    for (const Path &filePath : m_selectedFiles)
    {
        if (!filePath.hasAncestor(sourceRoot))
            return false;

        relativeFiles->append(sourceRoot.relativePathOf(filePath));
    }
    return true;
}

int TorrentCreatorDialog::getPieceSize() const
{
    return m_ui->comboPieceSize->currentData().toInt();
}

#ifdef QBT_USES_LIBTORRENT2
BitTorrent::TorrentFormat TorrentCreatorDialog::getTorrentFormat() const
{
    switch (m_ui->comboTorrentFormat->currentIndex())
    {
    case 0:
        return BitTorrent::TorrentFormat::V2;
    case 1:
        return BitTorrent::TorrentFormat::Hybrid;
    case 2:
        return BitTorrent::TorrentFormat::V1;
    }
    return BitTorrent::TorrentFormat::Hybrid;
}
#else
int TorrentCreatorDialog::getPaddedFileSizeLimit() const
{
    const int value = m_ui->spinPaddedFileSizeLimit->value();
    return ((value >= 0) ? (value * 1024) : -1);
}
#endif

void TorrentCreatorDialog::dropEvent(QDropEvent *event)
{
    if (m_isCreatingTorrent)
    {
        event->ignore();
        return;
    }

    event->acceptProposedAction();

    if (event->mimeData()->hasUrls())
    {
        // only take the first one
        const QUrl firstItem = event->mimeData()->urls().first();
        const Path path {
            (firstItem.scheme().compare(u"file", Qt::CaseInsensitive) == 0)
                    ? firstItem.toLocalFile() : firstItem.toString()
        };
        updateInputPath(path);
    }
}

void TorrentCreatorDialog::dragEnterEvent(QDragEnterEvent *event)
{
    if (!m_isCreatingTorrent
            && (event->mimeData()->hasFormat(u"text/plain"_s) || event->mimeData()->hasFormat(u"text/uri-list"_s)))
        event->acceptProposedAction();
    else
        event->ignore();
}

void TorrentCreatorDialog::onCalculatePiecesButtonClicked()
{
    std::optional<PathList> sourceFiles;
    Path calculationPath {m_ui->textInputPath->selectedPath()};
    if (m_isExplicitSelection)
    {
        PathList relativeFiles;
        if (!buildRelativeFileList(calculationPath, &relativeFiles))
        {
            QMessageBox::information(this, tr("Calculate number of pieces")
                , m_selectedFiles.isEmpty()
                    ? tr("Select at least one file.")
                    : tr("The selected folder or one or more selected files are no longer available. Remove stale selections or select the files again."));
            return;
        }
        calculationPath = Path(QFileInfo(calculationPath.data()).absoluteFilePath());
        sourceFiles = std::move(relativeFiles);
    }

    m_ui->buttonCalcTotalPieces->setEnabled(false);
    m_ui->labelTotalPieces->setText(tr("Calculating..."));
    m_isPieceCalculationRunning = true;
    const int calculationGeneration = m_pieceCalculationGeneration;

#ifdef QBT_USES_LIBTORRENT2
    PieceCalculationThread::CalcFunc calc = [path = calculationPath
        , pieceSize = getPieceSize()
        , ignoreDotfiles = (m_isExplicitSelection ? false : m_ui->checkIgnoreDotfiles->isChecked())
        , torrentFormat = getTorrentFormat()
        , sourceFiles]() -> int
        {
            return BitTorrent::TorrentCreator::calculateTotalPieces(path, pieceSize, ignoreDotfiles, torrentFormat, sourceFiles);
        };
#else
    PieceCalculationThread::CalcFunc calc = [path = calculationPath
        , pieceSize = getPieceSize()
        , ignoreDotfiles = (m_isExplicitSelection ? false : m_ui->checkIgnoreDotfiles->isChecked())
        , isAlignmentOptimized = m_ui->checkOptimizeAlignment->isChecked()
        , paddedFileSizeLimit = getPaddedFileSizeLimit()
        , sourceFiles]() -> int
        {
            return BitTorrent::TorrentCreator::calculateTotalPieces(path, pieceSize, ignoreDotfiles
                , isAlignmentOptimized, paddedFileSizeLimit, sourceFiles);
        };
#endif

    // since the calculation (in libtorrent) cannot be interrupted, always let it run to completion and
    // not managed by `parent`
    auto *thread = new PieceCalculationThread(std::move(calc), nullptr);
    thread->setObjectName("PieceCalculationThread thread");
    connect(thread, &PieceCalculationThread::finished, thread, &QObject::deleteLater);
    connect(thread, &PieceCalculationThread::resultReady, this
        , [this, calculationGeneration, isExplicitSelection = sourceFiles.has_value()](const int pieces)
    {
        m_isPieceCalculationRunning = false;
        if (calculationGeneration == m_pieceCalculationGeneration)
        {
            if (isExplicitSelection && (pieces == 0))
                m_ui->labelTotalPieces->setText(tr("Unable to calculate; check selected files"));
            else
                m_ui->labelTotalPieces->setText(QString::number(pieces));
        }
        m_ui->buttonCalcTotalPieces->setEnabled(!m_isCreatingTorrent);
    });
    thread->start();
}

// Main function that create a .torrent file
void TorrentCreatorDialog::onCreateButtonClicked()
{
    Path inputPath {m_ui->textInputPath->selectedPath()};
    PathList relativeFiles;
    if (m_isExplicitSelection)
    {
        if (!buildRelativeFileList(inputPath, &relativeFiles))
        {
            QMessageBox::information(this, tr("Torrent creation failed")
                , m_selectedFiles.isEmpty()
                    ? tr("Select at least one file.")
                    : tr("The selected folder or one or more selected files are no longer available. Remove stale selections or select the files again."));
            return;
        }
        inputPath = Path(QFileInfo(inputPath.data()).absoluteFilePath());
    }
    else
    {
#ifdef Q_OS_WIN
        // Resolve the path in case it contains a shortcut (otherwise, the following usages will consider it invalid)
        inputPath = Utils::Fs::toCanonicalPath(inputPath);
#else
        inputPath = m_ui->textInputPath->selectedPath();
#endif
    }

    // test if readable
    if (!Utils::Fs::isReadable(inputPath))
    {
        QMessageBox::critical(this, tr("Torrent creation failed"), tr("Reason: Path to file/folder is not readable."));
        return;
    }

    // get save path
    const Path lastSavePath = (m_storeLastSavePath.get(Utils::Fs::homePath()) / Path(inputPath.filename() + u".torrent"));
    Path destPath {QFileDialog::getSaveFileName(this, tr("Select where to save the new torrent"), lastSavePath.data(), tr("Torrent Files (*.torrent)"))};
    if (destPath.isEmpty())
        return;
    if (!destPath.isValid())
    {
        QMessageBox::warning(this, tr("Invalid file name"), tr("The name is invalid: \"%1\"").arg(destPath.filename()));
        return;
    }
    if (!destPath.hasExtension(TORRENT_FILE_EXTENSION))
        destPath += TORRENT_FILE_EXTENSION;
    m_storeLastSavePath = destPath.parentPath();

    // Disable dialog & set busy cursor
    m_isCreatingTorrent = true;
    setInteractionEnabled(false);
    setCursor(QCursor(Qt::WaitCursor));

    const QStringList trackers = m_ui->trackersList->toPlainText().trimmed()
        .replace(QRegularExpression(u"\n\n[\n]+"_s), u"\n\n"_s).split(u'\n');
    const BitTorrent::TorrentCreatorParams params
    {
        .ignoreDotfiles = (m_isExplicitSelection ? false : m_ui->checkIgnoreDotfiles->isChecked()),
        .isPrivate = m_ui->checkPrivate->isChecked(),
#ifdef QBT_USES_LIBTORRENT2
        .torrentFormat = getTorrentFormat(),
#else
        .isAlignmentOptimized = m_ui->checkOptimizeAlignment->isChecked(),
        .paddedFileSizeLimit = getPaddedFileSizeLimit(),
#endif
        .pieceSize = getPieceSize(),
        .hashingThreads = BitTorrent::Session::instance()->hashingThreads(),
        .sourcePath = inputPath,
        .torrentFilePath = destPath,
        .comment = m_ui->txtComment->toPlainText(),
        .source = m_ui->lineEditSource->text(),
        .trackers = trackers,
        .urlSeeds = m_ui->URLSeedsList->toPlainText().split(u'\n', Qt::SkipEmptyParts),
        .sourceFiles = (m_isExplicitSelection ? std::optional<PathList> {relativeFiles} : std::nullopt)
    };

    auto *torrentCreator = new BitTorrent::TorrentCreator(params);
    connect(this, &QDialog::rejected, torrentCreator, &BitTorrent::TorrentCreator::requestInterruption);
    connect(torrentCreator, &BitTorrent::TorrentCreator::creationSuccess, this, &TorrentCreatorDialog::handleCreationSuccess);
    connect(torrentCreator, &BitTorrent::TorrentCreator::creationFailure, this, &TorrentCreatorDialog::handleCreationFailure);
    connect(torrentCreator, &BitTorrent::TorrentCreator::progressUpdated, this, &TorrentCreatorDialog::updateProgressBar);

    // run the torrentCreator in a thread
    m_threadPool->start(torrentCreator);
}

void TorrentCreatorDialog::handleCreationFailure(const QString &msg)
{
    // Remove busy cursor
    setCursor(QCursor(Qt::ArrowCursor));
    m_isCreatingTorrent = false;
    QMessageBox::information(this, tr("Torrent creation failed"), msg);
    setInteractionEnabled(true);
}

void TorrentCreatorDialog::handleCreationSuccess(const BitTorrent::TorrentCreatorResult &result)
{
    setCursor(QCursor(Qt::ArrowCursor));
    m_isCreatingTorrent = false;
    setInteractionEnabled(true);

    QMessageBox::information(this, tr("Torrent creator")
        , u"%1\n%2"_s.arg(tr("Torrent created:"), result.torrentFilePath.toString()));

    if (m_ui->checkStartSeeding->isChecked())
    {
        if (const auto loadResult = BitTorrent::TorrentDescriptor::loadFromFile(result.torrentFilePath))
        {
            BitTorrent::AddTorrentParams params;
            // don't use global defaults and set a value for each one, otherwise 'start seeding' operation might fail unexpectedly when user changed the global default value
            params.addStopped = false;
            params.contentLayout = BitTorrent::TorrentContentLayout::Original;
            params.savePath = result.savePath;
            params.seedMode = true;
            params.stopCondition = BitTorrent::Torrent::StopCondition::None;
            params.useAutoTMM = false;  // otherwise if it is on by default, it will overwrite `savePath` to the default save path
            params.useDownloadPath = false;

            if (m_ui->checkIgnoreShareLimits->isChecked())
            {
                params.shareLimits = {
                    .ratioLimit = BitTorrent::NO_RATIO_LIMIT,
                    .seedingTimeLimit = BitTorrent::NO_SEEDING_TIME_LIMIT,
                    .inactiveSeedingTimeLimit = BitTorrent::NO_SEEDING_TIME_LIMIT
                };
            }

            BitTorrent::Session::instance()->addTorrent(loadResult.value(), params);
        }
        else
        {
            const QString message = tr("Add torrent to transfer list failed.") + u'\n' + tr("Reason: \"%1\"").arg(loadResult.error());
            QMessageBox::critical(this, tr("Add torrent failed"), message);
        }
    }
}

void TorrentCreatorDialog::updateProgressBar(const int progress)
{
    m_ui->progressBar->setValue(progress);
}

void TorrentCreatorDialog::setInteractionEnabled(const bool enabled) const
{
    m_ui->textInputPath->setEnabled(enabled);
    m_ui->addFileButton->setEnabled(enabled);
    m_ui->addFolderButton->setEnabled(enabled);
    m_ui->addSelectedFilesButton->setEnabled(enabled);
    m_ui->explicitSelectionWidget->setEnabled(enabled);
    m_ui->trackersList->setEnabled(enabled);
    m_ui->URLSeedsList->setEnabled(enabled);
    m_ui->txtComment->setEnabled(enabled);
    m_ui->lineEditSource->setEnabled(enabled);
    m_ui->comboPieceSize->setEnabled(enabled);
    m_ui->buttonCalcTotalPieces->setEnabled(enabled && !m_isPieceCalculationRunning);
    m_ui->checkIgnoreDotfiles->setEnabled(enabled && !m_isExplicitSelection);
    m_ui->checkPrivate->setEnabled(enabled);
    m_ui->checkStartSeeding->setEnabled(enabled);
    m_ui->buttonBox->button(QDialogButtonBox::Ok)->setEnabled(enabled);
    m_ui->checkIgnoreShareLimits->setEnabled(enabled && m_ui->checkStartSeeding->isChecked());
#ifdef QBT_USES_LIBTORRENT2
    m_ui->widgetTorrentFormat->setEnabled(enabled);
#else
    m_ui->checkOptimizeAlignment->setEnabled(enabled);
    m_ui->spinPaddedFileSizeLimit->setEnabled(enabled);
#endif
}

void TorrentCreatorDialog::saveSettings()
{
    m_storeLastAddPath = m_ui->textInputPath->selectedPath();

    m_storePieceSize = m_ui->comboPieceSize->currentIndex();
    m_storeIgnoreDotfiles = m_ui->checkIgnoreDotfiles->isChecked();
    m_storePrivateTorrent = m_ui->checkPrivate->isChecked();
    m_storeStartSeeding = m_ui->checkStartSeeding->isChecked();
    m_storeIgnoreRatio = m_ui->checkIgnoreShareLimits->isChecked();
#ifdef QBT_USES_LIBTORRENT2
    m_storeTorrentFormat = m_ui->comboTorrentFormat->currentIndex();
#else
    m_storeOptimizeAlignment = m_ui->checkOptimizeAlignment->isChecked();
    m_paddedFileSizeLimit = m_ui->spinPaddedFileSizeLimit->value();
#endif

    m_storeTrackerList = m_ui->trackersList->toPlainText();
    m_storeWebSeedList = m_ui->URLSeedsList->toPlainText();
    m_storeComments = m_ui->txtComment->toPlainText();
    m_storeSource = m_ui->lineEditSource->text();

    m_storeDialogSize = size();
}

void TorrentCreatorDialog::loadSettings()
{
    m_ui->textInputPath->setSelectedPath(m_storeLastAddPath.get(Utils::Fs::homePath()));

    m_ui->comboPieceSize->setCurrentIndex(m_storePieceSize);
    m_ui->checkIgnoreDotfiles->setChecked(m_storeIgnoreDotfiles.get(true));
    m_ui->checkPrivate->setChecked(m_storePrivateTorrent);
    m_ui->checkStartSeeding->setChecked(m_storeStartSeeding);
    m_ui->checkIgnoreShareLimits->setChecked(m_storeIgnoreRatio);
    m_ui->checkIgnoreShareLimits->setEnabled(m_ui->checkStartSeeding->isChecked());
#ifdef QBT_USES_LIBTORRENT2
    m_ui->comboTorrentFormat->setCurrentIndex(m_storeTorrentFormat.get(1));
#else
    m_ui->checkOptimizeAlignment->setChecked(m_storeOptimizeAlignment.get(true));
    m_ui->spinPaddedFileSizeLimit->setValue(m_paddedFileSizeLimit.get(-1));
#endif

    m_ui->trackersList->setPlainText(m_storeTrackerList);
    m_ui->URLSeedsList->setPlainText(m_storeWebSeedList);
    m_ui->txtComment->setPlainText(m_storeComments);
    m_ui->lineEditSource->setText(m_storeSource);

    if (const QSize dialogSize = m_storeDialogSize; dialogSize.isValid())
        resize(dialogSize);
}

#include "torrentcreatordialog.moc"
