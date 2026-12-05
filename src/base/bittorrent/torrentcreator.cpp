/*
 * Bittorrent Client using Qt and libtorrent.
 * Copyright (C) 2024-2026  Vladimir Golovnev <glassez@yandex.ru>
 * Copyright (C) 2024  Radu Carpa <radu.carpa@cern.ch>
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

#include "torrentcreator.h"

#include <algorithm>
#include <functional>
#include <iterator>
#include <limits>
#include <string_view>
#include <vector>

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/file_storage.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/version.hpp>
#ifdef QBT_USES_LIBTORRENT2
#include <libtorrent/settings_pack.hpp>
#endif

#include <QtSystemDetection>
#include <QByteArray>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>
#include <QStringView>

#include "base/3rdparty/expected.hpp"
#include "base/exceptions.h"
#include "base/global.h"
#include "base/utils/compare.h"
#include "base/utils/io.h"
#include "base/version.h"
#include "lttypecast.h"
#include "torrentinfo.h"

namespace
{
    bool isDotfile(const Path &path)
    {
        return path.filename().startsWith(u'.');
    }

    bool fileFilter(const std::string_view f)
    {
        // do not include files and folders whose
        // name starts with a `.`
        return !isDotfile(Path(f));
    }

    bool noopFilter(std::string_view)
    {
        return true;
    }

    struct TorrentFileEntry
    {
        QString fileName;
        qint64 fileSize;
    };

    using TorrentFileEntries = QList<TorrentFileEntry>;

#if LIBTORRENT_VERSION_NUM >= 20100
    using TorrentFileList = std::vector<lt::create_file_entry>;
#else
    using TorrentFileList = lt::file_storage;
#endif

    class TorrentFileEntryLessThan final
    {
    public:
        bool operator()(const TorrentFileEntry &left, const TorrentFileEntry &right) const
        {
            if (m_naturalLessThan(left.fileName, right.fileName))
                return true;
            if (m_naturalLessThan(right.fileName, left.fileName))
                return false;

            // natural comparisons can be case-insensitively equal, so use a deterministic tie-break
            return (left.fileName < right.fileName);
        }

    private:
        Utils::Compare::NaturalLessThan<Qt::CaseInsensitive> m_naturalLessThan {};
    };

    void addTorrentFiles(TorrentFileList &files, const TorrentFileEntries &entries)
    {
#if LIBTORRENT_VERSION_NUM >= 20100
        files.reserve(files.size() + static_cast<std::size_t>(entries.size()));
#endif

        for (const TorrentFileEntry &entry : entries)
        {
#if LIBTORRENT_VERSION_NUM >= 20100
            files.emplace_back(entry.fileName.toStdString(), entry.fileSize);
#else
            files.add_file(entry.fileName.toStdString(), entry.fileSize);
#endif
        }
    }

    bool isValidExplicitPath(const Path &path)
    {
        QString pathString = path.data();
        if (pathString.contains(u'\0'))
            return false;

#ifndef Q_OS_WIN
        // Path::isValid() rejects control characters even though they are legal in POSIX filenames.
        for (QChar &c : pathString)
        {
            if ((c.unicode() < 32) || (c.unicode() == 127))
                c = u'_';
        }
#endif
        return Path(pathString).isValid();
    }

    bool isExplicitSourceRoot(const Path &path)
    {
        if (QDir(path.data()).isRoot())
            return true;

#ifdef Q_OS_WIN
        // QDir::isRoot() recognizes UNC servers, but not UNC share roots.
        const QString pathString = path.data();
        if (pathString.startsWith(u"//"))
        {
            const qsizetype shareSeparator = pathString.indexOf(u'/', 2);
            return (shareSeparator != -1) && (pathString.indexOf(u'/', shareSeparator + 1) == -1);
        }
#endif
        return false;
    }

    nonstd::expected<TorrentFileEntries, QString> resolveExplicitFiles(const Path &sourcePath, const PathList &sourceFiles
            , const std::function<void()> &checkInterruption = {})
    {
        if (sourceFiles.isEmpty())
            return nonstd::unexpected(BitTorrent::TorrentCreator::tr("The file selection is empty"));

        const QFileInfo sourceDirInfo {sourcePath.data()};
        if (!isValidExplicitPath(sourcePath) || !sourceDirInfo.exists() || !sourceDirInfo.isDir())
            return nonstd::unexpected(BitTorrent::TorrentCreator::tr("The source path is not an existing directory"));

        const Path absoluteSourcePath {sourceDirInfo.absoluteFilePath()};
        if (isExplicitSourceRoot(absoluteSourcePath) || absoluteSourcePath.parentPath().isEmpty())
        {
            return nonstd::unexpected(BitTorrent::TorrentCreator::tr(
                "The source directory must have a parent directory and must not be a filesystem root"));
        }

        PathList normalizedPaths;
        normalizedPaths.reserve(sourceFiles.size());
        for (const Path &sourceFile : sourceFiles)
        {
            if (checkInterruption)
                checkInterruption();

            const Path normalizedPath {sourceFile.data()};
            if (!isValidExplicitPath(normalizedPath) || !normalizedPath.isRelative())
            {
                return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Invalid selected file path: %1")
                    .arg(sourceFile.data()));
            }

            const QString pathString = normalizedPath.data();
            const auto components = QStringView(pathString).split(u'/');
            const bool hasDotComponent = std::ranges::any_of(components, [](const QStringView component)
            {
                return (component == u".") || (component == u"..");
            });
            if (hasDotComponent)
            {
                return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Selected file path escapes the source directory: %1")
                    .arg(sourceFile.data()));
            }

            normalizedPaths.append(normalizedPath);
        }

        std::ranges::sort(normalizedPaths, [](const Path &left, const Path &right)
        {
            const int compareResult = left.data().compare(right.data(), Path::CASE_SENSITIVITY);
            if (compareResult != 0)
                return (compareResult < 0);

            return (left.data() < right.data());
        });

        const auto duplicateIter = std::ranges::adjacent_find(normalizedPaths, [](const Path &left, const Path &right)
        {
            return (left == right);
        });
        if (duplicateIter != normalizedPaths.end())
        {
            return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Duplicate selected file path: %1")
                .arg(duplicateIter->data()));
        }

        TorrentFileEntries entries;
        entries.reserve(normalizedPaths.size());
        const Path rootFolder {absoluteSourcePath.filename()};
        for (const Path &relativePath : asConst(normalizedPaths))
        {
            if (checkInterruption)
                checkInterruption();

            const Path absolutePath = absoluteSourcePath / relativePath;
            const QFileInfo fileInfo {absolutePath.data()};
            if (!fileInfo.exists())
            {
                return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Selected file does not exist: %1")
                    .arg(relativePath.data()));
            }

#ifdef Q_OS_WIN
            // libtorrent couldn't handle .lnk files on Windows
            if (fileInfo.isShortcut())
            {
                return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Windows shortcuts are not supported: %1")
                    .arg(relativePath.data()));
            }
#endif

            if (!fileInfo.isFile())
            {
                return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Selected path is not a regular file: %1")
                    .arg(relativePath.data()));
            }

            if (!fileInfo.isReadable())
            {
                return nonstd::unexpected(BitTorrent::TorrentCreator::tr("Selected file is not readable: %1")
                    .arg(relativePath.data()));
            }

            qint64 fileSize = fileInfo.size();
#ifdef Q_OS_WIN
            // file symbolic link
            // QFileInfo::size() failed to return the target file size
            // and we need to redirect it manually
            if (fileInfo.isSymbolicLink())
                fileSize = QFileInfo(fileInfo.symLinkTarget()).size();
#endif

            const Path torrentFilePath = rootFolder / relativePath;
            entries.append({.fileName = torrentFilePath.data(), .fileSize = fileSize});
        }

        if (std::ranges::none_of(entries, [](const TorrentFileEntry &entry) { return (entry.fileSize > 0); }))
            return nonstd::unexpected(BitTorrent::TorrentCreator::tr("The selected files are all empty"));

        std::ranges::sort(entries, TorrentFileEntryLessThan {});
        return entries;
    }

    void checkExplicitTorrentLayout(TorrentFileEntries expectedFiles, const QByteArray &torrentData, const int pieceCount)
    {
        lt::load_torrent_limits limits;
        // This is generated locally; size the parsing limits for it rather than applying user import limits.
        const int bufferSize = static_cast<int>(std::min<qsizetype>(torrentData.size(), std::numeric_limits<int>::max()));
        limits.max_buffer_size = std::max(limits.max_buffer_size, bufferSize);
        limits.max_decode_tokens = std::max(limits.max_decode_tokens
            , bufferSize);
        limits.max_pieces = std::max(limits.max_pieces, pieceCount);
        qsizetype maxPathDepth = 0;
        for (const TorrentFileEntry &file : asConst(expectedFiles))
            maxPathDepth = std::max(maxPathDepth, file.fileName.count(u'/') + 1);
        const int requiredDepth = static_cast<int>(std::min<qsizetype>(maxPathDepth, std::numeric_limits<int>::max() - 16)) + 16;
        limits.max_decode_depth = std::max(limits.max_decode_depth, requiredDepth);
#if LIBTORRENT_VERSION_NUM >= 20100
        limits.max_directory_depth = std::max(limits.max_directory_depth, requiredDepth);
#endif
        const lt::add_torrent_params loaded = lt::load_torrent_buffer(
            lt::span<const char>(torrentData.data(), torrentData.size()), limits);
        if (!loaded.ti)
            throw RuntimeError(BitTorrent::TorrentCreator::tr("Failed to load the generated torrent"));

        const BitTorrent::TorrentInfo torrentInfo {*loaded.ti};
        if (torrentInfo.filesCount() != expectedFiles.size())
        {
            throw RuntimeError(BitTorrent::TorrentCreator::tr("The generated torrent has %1 files, but %2 were selected")
                .arg(torrentInfo.filesCount()).arg(expectedFiles.size()));
        }

        TorrentFileEntries loadedFiles;
        loadedFiles.reserve(torrentInfo.filesCount());
        const auto nativeIndexes = torrentInfo.nativeIndexes();
        for (int i = 0; i < torrentInfo.filesCount(); ++i)
        {
            const lt::file_index_t nativeIndex = nativeIndexes[i];
            const Path originalPath = torrentInfo.filePath(i);
#if LIBTORRENT_VERSION_NUM >= 20100
            const auto renamedFile = loaded.renamed_files.find(nativeIndex);
            const Path actualPath = (renamedFile == loaded.renamed_files.end())
                ? originalPath : Path(renamedFile->second);
#else
            const Path actualPath {loaded.ti->files().file_path(nativeIndex)};
#endif
            if (actualPath.data() != originalPath.data())
            {
                throw RuntimeError(BitTorrent::TorrentCreator::tr(
                    "Selected file path changes when the torrent is loaded: %1").arg(originalPath.data()));
            }

            loadedFiles.append({.fileName = originalPath.data(), .fileSize = torrentInfo.fileSize(i)});
        }

        const auto lessThan = [](const TorrentFileEntry &left, const TorrentFileEntry &right)
        {
            if (left.fileName != right.fileName)
                return (left.fileName < right.fileName);
            return (left.fileSize < right.fileSize);
        };
        std::ranges::sort(expectedFiles, lessThan);
        std::ranges::sort(loadedFiles, lessThan);

        for (qsizetype i = 0; i < expectedFiles.size(); ++i)
        {
            if ((expectedFiles[i].fileName != loadedFiles[i].fileName)
                    || (expectedFiles[i].fileSize != loadedFiles[i].fileSize))
            {
                throw RuntimeError(BitTorrent::TorrentCreator::tr(
                    "Selected file path or size changes when the torrent is loaded: %1").arg(expectedFiles[i].fileName));
            }
        }
    }

#ifdef QBT_USES_LIBTORRENT2
    lt::create_flags_t toNativeTorrentFormatFlag(const BitTorrent::TorrentFormat torrentFormat)
    {
        switch (torrentFormat)
        {
        case BitTorrent::TorrentFormat::V1:
            return lt::create_torrent::v1_only;
        case BitTorrent::TorrentFormat::Hybrid:
            return {};
        case BitTorrent::TorrentFormat::V2:
            return lt::create_torrent::v2_only;
        }
        return {};
    }
#endif
}

using namespace BitTorrent;

TorrentCreator::TorrentCreator(const TorrentCreatorParams &params, QObject *parent)
    : QObject(parent)
    , m_params {params}
{
    if (m_params.sourceFiles)
        m_params.ignoreDotfiles = false;
}

void TorrentCreator::sendProgressSignal(const int currentPieceIdx, const int totalPieces)
{
    Q_ASSERT(totalPieces > 0);

    emit progressUpdated(static_cast<int>((currentPieceIdx * 100.) / totalPieces));
}

void TorrentCreator::checkInterruptionRequested() const
{
    if (isInterruptionRequested())
        throw RuntimeError(tr("Operation aborted"));
}

void TorrentCreator::requestInterruption()
{
    m_interruptionRequested.store(true, std::memory_order_relaxed);
}

bool TorrentCreator::isInterruptionRequested() const
{
    return m_interruptionRequested.load(std::memory_order_relaxed);
}

void TorrentCreator::run()
{
    emit started();
    emit progressUpdated(0);

    try
    {
        const Path sourcePath = (m_params.sourceFiles && isValidExplicitPath(m_params.sourcePath))
            ? Path(QFileInfo(m_params.sourcePath.data()).absoluteFilePath())
            : m_params.sourcePath;
        const Path parentPath = sourcePath.parentPath();
        const Utils::Compare::NaturalLessThan<Qt::CaseInsensitive> naturalLessThan {};

        // Adding files to the torrent
        TorrentFileList files;
        TorrentFileEntries explicitFiles;
        if (m_params.sourceFiles)
        {
            const nonstd::expected<TorrentFileEntries, QString> resolvedFiles =
                resolveExplicitFiles(sourcePath, *m_params.sourceFiles, [this] { checkInterruptionRequested(); });
            if (!resolvedFiles)
                throw RuntimeError(resolvedFiles.error());

            explicitFiles = resolvedFiles.value();
            addTorrentFiles(files, explicitFiles);
        }
        else if (QFileInfo(m_params.sourcePath.data()).isFile())
        {
            const auto &filter = m_params.ignoreDotfiles ? fileFilter : noopFilter;
#if LIBTORRENT_VERSION_NUM >= 20100
            files = lt::list_files(m_params.sourcePath.toString().toStdString(), filter);
#else
            lt::add_files(files, m_params.sourcePath.toString().toStdString(), filter);
#endif
        }
        else
        {
            // need to sort the file names by natural sort order
            QStringList dirs = {m_params.sourcePath.data()};

            QDirIterator dirIter {m_params.sourcePath.data(), (QDir::AllDirs | QDir::Hidden | QDir::NoDotAndDotDot), QDirIterator::Subdirectories};
            while (dirIter.hasNext())
            {
                const QFileInfo dirInfo = dirIter.nextFileInfo();

#ifdef Q_OS_WIN
                // .lnk to directory
                // Windows users do not expect torrent creator to traverse into .lnk files so skip over them
                if (dirInfo.isShortcut())
                    continue;
#endif

                const QString dirPath = dirInfo.filePath();
                if (m_params.ignoreDotfiles)
                {
                    // iterator doesn't skip subdirs of a skipped dir, so check every path component
                    const Path relDirPath = m_params.sourcePath.relativePathOf(Path(dirPath));
                    const bool hasDot = std::any_of(relDirPath.begin(), relDirPath.end(), &isDotfile);
                    if (hasDot)
                        continue;
                }

                dirs.append(dirPath);
            }
            std::ranges::sort(dirs, naturalLessThan);

            QStringList fileNames;
            QHash<QString, qint64> fileSizeMap;

            for (const QString &dir : asConst(dirs))
            {
                QStringList tmpNames;  // natural sort files within each dir

                QDirIterator fileIter {dir, (QDir::Files | QDir::Hidden)};
                while (fileIter.hasNext())
                {
                    const QFileInfo fileInfo = fileIter.nextFileInfo();
                    const Path filePath {fileInfo.filePath()};
                    if (m_params.ignoreDotfiles && isDotfile(filePath))
                        continue;

                    qint64 fileSize = fileInfo.size();

#ifdef Q_OS_WIN
                    // .lnk to file
                    // libtorrent couldn't handle .lnk files on Windows
                    if (fileInfo.isShortcut())
                        continue;

                    // file symbolic link
                    // QFileInfo::size() failed to return the target file size
                    // and we need to redirect it manually
                    if (fileInfo.isSymbolicLink())
                        fileSize = QFileInfo(fileInfo.symLinkTarget()).size();
#endif

                    const Path relFilePath = parentPath.relativePathOf(filePath);
                    tmpNames.append(relFilePath.toString());
                    fileSizeMap[tmpNames.last()] = fileSize;
                }

                std::ranges::sort(tmpNames, naturalLessThan);
                fileNames += tmpNames;
            }

#if LIBTORRENT_VERSION_NUM >= 20100
            files.reserve(static_cast<std::size_t>(fileNames.size()));
            for (const QString &fileName : asConst(fileNames))
                files.emplace_back(fileName.toStdString(), fileSizeMap[fileName]);
#else
            for (const QString &fileName : asConst(fileNames))
                files.add_file(fileName.toStdString(), fileSizeMap[fileName]);
#endif
        }

        checkInterruptionRequested();

#if LIBTORRENT_VERSION_NUM >= 20100
        const bool isFilesEmpty = files.empty();
#else
        const bool isFilesEmpty = files.num_files() == 0;
#endif
        if (m_params.ignoreDotfiles && isFilesEmpty)
            throw RuntimeError(tr("All files have been filtered out by 'Ignore dotfiles' option"));

#ifdef QBT_USES_LIBTORRENT2
        lt::create_torrent newTorrent {files, m_params.pieceSize, toNativeTorrentFormatFlag(m_params.torrentFormat)};
#else
        lt::create_torrent newTorrent {files, m_params.pieceSize, m_params.paddedFileSizeLimit
            , (m_params.isAlignmentOptimized ? lt::create_torrent::optimize_alignment : lt::create_flags_t {})};
#endif

        // Add url seeds
        for (QString seed : asConst(m_params.urlSeeds))
        {
            seed = seed.trimmed();
            if (!seed.isEmpty())
                newTorrent.add_url_seed(seed.toStdString());
        }

        int tier = 0;
        for (const QString &tracker : asConst(m_params.trackers))
        {
            if (tracker.isEmpty())
                ++tier;
            else
                newTorrent.add_tracker(tracker.trimmed().toStdString(), tier);
        }

        const auto progressCallback = [this, &newTorrent](const lt::piece_index_t n)
        {
            checkInterruptionRequested();
            sendProgressSignal(LT::toUnderlyingType(n), newTorrent.num_pieces());
        };

        // calculate the hash for all pieces
#ifdef QBT_USES_LIBTORRENT2
        lt::settings_pack settings;
        settings.set_int(lt::settings_pack::hashing_threads, std::max(m_params.hashingThreads, 1));
        lt::set_piece_hashes(newTorrent, parentPath.toString().toStdString(), settings, progressCallback);
#else
        lt::set_piece_hashes(newTorrent, parentPath.toString().toStdString(), progressCallback);
#endif

        // Set qBittorrent as creator and add user comment to
        // torrent_info structure
        newTorrent.set_creator("qBittorrent " QBT_VERSION);
        newTorrent.set_comment(m_params.comment.toUtf8().constData());
        // Is private ?
        newTorrent.set_priv(m_params.isPrivate);

        checkInterruptionRequested();

        lt::entry entry = newTorrent.generate();

        // add source field
        if (!m_params.source.isEmpty())
            entry["info"]["source"] = m_params.source.toStdString();

        checkInterruptionRequested();

        QByteArray torrentData;
        if (m_params.sourceFiles)
        {
            lt::bencode(std::back_inserter(torrentData), entry);
            checkExplicitTorrentLayout(explicitFiles, torrentData, newTorrent.num_pieces());
            checkInterruptionRequested();
        }

        const auto result = std::invoke([torrentFilePath = m_params.torrentFilePath, entry
                , torrentData, isExplicit = m_params.sourceFiles.has_value()]() -> nonstd::expected<Path, QString>
        {
            if (!torrentFilePath.isValid())
                return (isExplicit ? Utils::IO::saveToTempFile(torrentData) : Utils::IO::saveToTempFile(entry));

            const nonstd::expected<void, QString> result = (isExplicit
                ? Utils::IO::saveToFile(torrentFilePath, torrentData) : Utils::IO::saveToFile(torrentFilePath, entry));
            if (!result)
                return nonstd::unexpected(result.error());

            return torrentFilePath;
        });
        if (!result)
            throw RuntimeError(result.error());

        const BitTorrent::TorrentCreatorResult creatorResult
        {
            .torrentFilePath = result.value(),
            .savePath = parentPath,
            .pieceSize = newTorrent.piece_length()
        };

        emit progressUpdated(100);
        emit creationSuccess(creatorResult);
    }
    catch (const RuntimeError &err)
    {
        emit creationFailure(tr("Create new torrent file failed. Reason: %1.").arg(err.message()));
    }
    catch (const std::exception &err)
    {
#if LIBTORRENT_VERSION_NUM >= 20100
        emit creationFailure(tr("Create new torrent file failed. Reason: %1.").arg(QString::fromStdString(err.what())));
#else
        emit creationFailure(tr("Create new torrent file failed. Reason: %1.").arg(QString::fromLocal8Bit(err.what())));
#endif
    }
}

const TorrentCreatorParams &TorrentCreator::params() const
{
    return m_params;
}

#ifdef QBT_USES_LIBTORRENT2
int TorrentCreator::calculateTotalPieces(const Path &inputPath, const int pieceSize, const bool ignoreDotfiles, const TorrentFormat torrentFormat
        , const std::optional<PathList> &sourceFiles)
#else
int TorrentCreator::calculateTotalPieces(const Path &inputPath, const int pieceSize, const bool ignoreDotfiles, const bool isAlignmentOptimized, const int paddedFileSizeLimit
        , const std::optional<PathList> &sourceFiles)
#endif
{
    if (inputPath.isEmpty())
        return 0;

    TorrentFileList files;
    if (sourceFiles)
    {
        const nonstd::expected<TorrentFileEntries, QString> resolvedFiles = resolveExplicitFiles(inputPath, *sourceFiles);
        if (!resolvedFiles)
            return 0;

        addTorrentFiles(files, resolvedFiles.value());
    }
    else
    {
        const auto &filter = ignoreDotfiles ? fileFilter : noopFilter;
#if LIBTORRENT_VERSION_NUM >= 20100
        files = lt::list_files(inputPath.toString().toStdString(), filter);
#else
        lt::add_files(files, inputPath.toString().toStdString(), filter);
#endif
    }

#if LIBTORRENT_VERSION_NUM >= 20100
    if (files.empty())
        return 0;
#else
    if (files.num_files() == 0)
        return 0;
#endif

#ifdef QBT_USES_LIBTORRENT2
    return lt::create_torrent(files, pieceSize, toNativeTorrentFormatFlag(torrentFormat)).num_pieces();
#else
    return lt::create_torrent(files, pieceSize, paddedFileSizeLimit
        , (isAlignmentOptimized ? lt::create_torrent::optimize_alignment : lt::create_flags_t {})).num_pieces();
#endif
}
