/*
 * Bittorrent Client using Qt and libtorrent.
 * Copyright (C) 2026  qBittorrent contributors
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

#include <optional>

#include <libtorrent/load_torrent.hpp>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include "base/bittorrent/infohash.h"
#include "base/bittorrent/torrentcreator.h"
#include "base/bittorrent/torrentinfo.h"
#include "base/global.h"

namespace
{
    constexpr int PIECE_SIZE = 16 * 1024;

    struct Creation
    {
        std::optional<BitTorrent::TorrentCreatorResult> result;
        QString error;
    };

    BitTorrent::TorrentCreatorParams makeParams(const Path &sourcePath, const Path &torrentFilePath)
    {
        BitTorrent::TorrentCreatorParams params;
        params.sourcePath = sourcePath;
        params.torrentFilePath = torrentFilePath;
        params.pieceSize = PIECE_SIZE;
#ifdef QBT_USES_LIBTORRENT2
        params.torrentFormat = BitTorrent::TorrentFormat::V1;
#else
        params.paddedFileSizeLimit = 0;
#endif
        return params;
    }

    Creation createTorrent(const BitTorrent::TorrentCreatorParams &params)
    {
        Creation creation;
        BitTorrent::TorrentCreator creator {params};
        QObject::connect(&creator, &BitTorrent::TorrentCreator::creationSuccess, &creator
            , [&creation](const BitTorrent::TorrentCreatorResult &result) { creation.result = result; }
            , Qt::DirectConnection);
        QObject::connect(&creator, &BitTorrent::TorrentCreator::creationFailure, &creator
            , [&creation](const QString &error) { creation.error = error; }
            , Qt::DirectConnection);
        creator.run();
        return creation;
    }

    bool writeFile(const Path &path, const QByteArray &data)
    {
        if (!QDir().mkpath(path.parentPath().data()))
            return false;

        QFile file {path.data()};
        if (!file.open(QIODevice::WriteOnly))
            return false;

        return (file.write(data) == data.size());
    }

    BitTorrent::TorrentInfo loadInfo(const Path &torrentPath)
    {
        // TorrentDescriptor loading requires the application Preferences singleton.
        QFile file {torrentPath.data()};
        if (!file.open(QIODevice::ReadOnly))
            return {};

        const QByteArray data = file.readAll();
        const auto params = lt::load_torrent_buffer(lt::span<const char>(data.data(), data.size()), {});
        if (!params.ti)
            return {};

        return BitTorrent::TorrentInfo(*params.ti);
    }

    QStringList filePathStrings(const BitTorrent::TorrentInfo &info)
    {
        QStringList paths;
        for (const Path &path : info.filePaths())
            paths.append(path.data());
        paths.sort();
        return paths;
    }

    qlonglong fileSizeForPath(const BitTorrent::TorrentInfo &info, const QString &path)
    {
        for (int i = 0; i < info.filesCount(); ++i)
        {
            if (info.filePath(i).data() == path)
                return info.fileSize(i);
        }

        return -1;
    }
}

class TestBittorrentTorrentCreator final : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY_MOVE(TestBittorrentTorrentCreator)

public:
    TestBittorrentTorrentCreator() = default;

private slots:
    void testExplicitSelectionUsesExactNestedPaths() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path sourcePath = Path(tempDir.path()) / Path(u"album"_s);
        const Path torrentPath = Path(tempDir.path()) / Path(u"explicit.torrent"_s);
        const QByteArray selectedData(PIECE_SIZE + 3, 'a');
        const QByteArray dotfileData(7, 'b');
        const QByteArray specialData(23, 'c');
        QVERIFY(writeFile(sourcePath / Path(u"disc2/track 2.flac"_s), selectedData));
        QVERIFY(writeFile(sourcePath / Path(u".cover"_s), dotfileData));
        QVERIFY(writeFile(sourcePath / Path(u"café 'live'.txt"_s), specialData));
        QVERIFY(writeFile(sourcePath / Path(u"disc2/unselected.flac"_s), QByteArray(31, 'd')));
        QVERIFY(writeFile(sourcePath / Path(u"readme.txt"_s), QByteArray(11, 'e')));

        BitTorrent::TorrentCreatorParams params = makeParams(sourcePath, torrentPath);
        params.ignoreDotfiles = true;
        params.sourceFiles = PathList {
            Path(u"disc2/track 2.flac"_s),
            Path(u".cover"_s),
            Path(u"café 'live'.txt"_s)
        };

        const Creation creation = createTorrent(params);
        QVERIFY2(creation.result.has_value(), qPrintable(creation.error));
        QCOMPARE(creation.result->savePath, sourcePath.parentPath());

        const BitTorrent::TorrentInfo info = loadInfo(torrentPath);
        QVERIFY(info.isValid());
        QCOMPARE(info.name(), sourcePath.filename());
        QCOMPARE(info.filesCount(), 3);
        QCOMPARE(info.totalSize(), static_cast<qlonglong>(selectedData.size() + dotfileData.size() + specialData.size()));

        const QStringList expectedPaths {
            u"album/.cover"_s,
            u"album/café 'live'.txt"_s,
            u"album/disc2/track 2.flac"_s
        };
        QCOMPARE(filePathStrings(info), expectedPaths);
        QCOMPARE(fileSizeForPath(info, u"album/.cover"_s), static_cast<qlonglong>(dotfileData.size()));
        QCOMPARE(fileSizeForPath(info, u"album/café 'live'.txt"_s), static_cast<qlonglong>(specialData.size()));
        QCOMPARE(fileSizeForPath(info, u"album/disc2/track 2.flac"_s), static_cast<qlonglong>(selectedData.size()));

#ifdef QBT_USES_LIBTORRENT2
        const int calculatedPieces = BitTorrent::TorrentCreator::calculateTotalPieces(sourcePath, PIECE_SIZE
            , true, params.torrentFormat, params.sourceFiles);
#else
        const int calculatedPieces = BitTorrent::TorrentCreator::calculateTotalPieces(sourcePath, PIECE_SIZE
            , true, params.isAlignmentOptimized, params.paddedFileSizeLimit, params.sourceFiles);
#endif
        QCOMPARE(info.piecesCount(), calculatedPieces);
        QVERIFY(info.piecesCount() > 0);
    }

#ifdef QBT_USES_LIBTORRENT2
    void testExplicitSelectionSupportsHybridAndV2Formats() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path sourcePath = Path(tempDir.path()) / Path(u"formats"_s);
        QVERIFY(writeFile(sourcePath / Path(u"selected.txt"_s), QByteArray("selected payload")));

        for (const BitTorrent::TorrentFormat format : {BitTorrent::TorrentFormat::Hybrid, BitTorrent::TorrentFormat::V2})
        {
            const bool isHybrid = (format == BitTorrent::TorrentFormat::Hybrid);
            const QString formatName = isHybrid ? u"hybrid.torrent"_s : u"v2.torrent"_s;
            const Path torrentPath = Path(tempDir.path()) / Path(formatName);

            BitTorrent::TorrentCreatorParams params = makeParams(sourcePath, torrentPath);
            params.torrentFormat = format;
            params.sourceFiles = PathList {Path(u"selected.txt"_s)};

            const Creation creation = createTorrent(params);
            QVERIFY2(creation.result.has_value(), qPrintable(creation.error));

            const BitTorrent::TorrentInfo info = loadInfo(torrentPath);
            QVERIFY(info.isValid());
            QCOMPARE(filePathStrings(info), QStringList {u"formats/selected.txt"_s});
            QCOMPARE(info.infoHash().isHybrid(), isHybrid);
            QVERIFY(info.infoHash().v2().isValid());
            QCOMPARE(info.infoHash().v1().isValid(), isHybrid);
        }
    }
#endif

#ifdef Q_OS_UNIX
    void testExplicitSelectionRejectsNewlineFilename() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path sourcePath = Path(tempDir.path()) / Path(u"newline-folder"_s);
        const Path torrentPath = Path(tempDir.path()) / Path(u"newline.torrent"_s);
        const QString fileName = u"line\nbreak.txt"_s;
        const QByteArray content {"newline filename payload"};
        QVERIFY(writeFile(sourcePath / Path(fileName), content));

        BitTorrent::TorrentCreatorParams params = makeParams(sourcePath, torrentPath);
        params.sourceFiles = PathList {Path(fileName)};

        const Creation creation = createTorrent(params);
        QVERIFY2(!creation.result.has_value(), "A newline filename must not produce a successful torrent");
        QVERIFY2(!QFile::exists(torrentPath.data()), "A failed creation must not leave a torrent file behind");
        QVERIFY2(!creation.error.trimmed().isEmpty(), "A failed creation must report a useful error");
        QVERIFY2(creation.error.contains(fileName), qPrintable(creation.error));
    }

    void testExplicitSelectionHandlesCaseCollidingFilenamesSafely() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path sourcePath = Path(tempDir.path()) / Path(u"case-collision"_s);
        const Path upperFilePath = sourcePath / Path(u"A.txt"_s);
        const Path lowerFilePath = sourcePath / Path(u"a.txt"_s);
        const QByteArray upperContent {"uppercase payload"};
        const QByteArray lowerContent {"lowercase payload"};
        QVERIFY(writeFile(upperFilePath, upperContent));
        QVERIFY(writeFile(lowerFilePath, lowerContent));

        QFile upperFile {upperFilePath.data()};
        QVERIFY(upperFile.open(QIODevice::ReadOnly));
        QFile lowerFile {lowerFilePath.data()};
        QVERIFY(lowerFile.open(QIODevice::ReadOnly));
        if ((upperFile.readAll() != upperContent) || (lowerFile.readAll() != lowerContent))
            QSKIP("The temporary filesystem does not distinguish case-only filenames");

        const Path torrentPath = Path(tempDir.path()) / Path(u"case-collision.torrent"_s);
        BitTorrent::TorrentCreatorParams params = makeParams(sourcePath, torrentPath);
        params.sourceFiles = PathList {Path(u"A.txt"_s), Path(u"a.txt"_s)};

        const Creation creation = createTorrent(params);
        if (creation.result)
        {
            const BitTorrent::TorrentInfo info = loadInfo(torrentPath);
            QVERIFY(info.isValid());
            const QStringList expectedPaths {
                u"case-collision/A.txt"_s,
                u"case-collision/a.txt"_s
            };
            QCOMPARE(filePathStrings(info), expectedPaths);
            QCOMPARE(fileSizeForPath(info, u"case-collision/A.txt"_s), static_cast<qlonglong>(upperContent.size()));
            QCOMPARE(fileSizeForPath(info, u"case-collision/a.txt"_s), static_cast<qlonglong>(lowerContent.size()));
        }
        else
        {
            QVERIFY2(!QFile::exists(torrentPath.data()), "A failed creation must not leave a torrent file behind");
            QVERIFY2(!creation.error.trimmed().isEmpty(), "A failed creation must report a useful error");
            const bool errorDescribesSelection = (creation.error.contains(u"selected"_s, Qt::CaseInsensitive)
                    || creation.error.contains(u"A.txt"_s) || creation.error.contains(u"a.txt"_s));
            QVERIFY2(errorDescribesSelection, qPrintable(creation.error));
        }
    }
#endif

    void testExplicitSelectionRejectsInvalidInput() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path sourcePath = Path(tempDir.path()) / Path(u"album"_s);
        QVERIFY(writeFile(sourcePath / Path(u"selected.txt"_s), QByteArray("selected")));
        QVERIFY(QDir().mkpath((sourcePath / Path(u"subdir"_s)).data()));

        const auto verifyFailure = [this](const Path &source, const Path &torrentPath, const PathList &files)
        {
            BitTorrent::TorrentCreatorParams params = makeParams(source, torrentPath);
            params.sourceFiles = files;
            const Creation creation = createTorrent(params);
            QVERIFY(!creation.result.has_value());
            QVERIFY(!creation.error.isEmpty());
        };

        const Path torrentPath = Path(tempDir.path()) / Path(u"invalid.torrent"_s);
        verifyFailure(sourcePath, torrentPath, {});
        verifyFailure(sourcePath, torrentPath, {Path(u"selected.txt"_s), Path(u"selected.txt"_s)});
        verifyFailure(sourcePath, torrentPath, {Path(u""_s)});
        verifyFailure(sourcePath, torrentPath, {Path(sourcePath / Path(u"selected.txt"_s))});
        verifyFailure(sourcePath, torrentPath, {Path(u"../outside.txt"_s)});
        verifyFailure(sourcePath, torrentPath, {Path(u"subdir"_s)});
        verifyFailure(sourcePath, torrentPath, {Path(u"missing.txt"_s)});
        verifyFailure(Path(QDir::rootPath()), Path(tempDir.path()) / Path(u"root.torrent"_s), {Path(u"selected.txt"_s)});

#ifdef QBT_USES_LIBTORRENT2
        QCOMPARE(BitTorrent::TorrentCreator::calculateTotalPieces(sourcePath, PIECE_SIZE, true
            , BitTorrent::TorrentFormat::V1, std::optional<PathList> {PathList {}}), 0);
#else
        QCOMPARE(BitTorrent::TorrentCreator::calculateTotalPieces(sourcePath, PIECE_SIZE, true
            , false, 0, std::optional<PathList> {PathList {}}), 0);
#endif

#ifdef Q_OS_WIN
        verifyFailure(sourcePath, torrentPath, {Path(u"selected.txt"_s), Path(u"SELECTED.TXT"_s)});
#endif
    }

    void testSingleExplicitFileKeepsDirectoryRoot() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path sourcePath = Path(tempDir.path()) / Path(u"single-folder"_s);
        const Path torrentPath = Path(tempDir.path()) / Path(u"single-explicit.torrent"_s);
        QVERIFY(writeFile(sourcePath / Path(u"only.txt"_s), QByteArray("selected")));

        BitTorrent::TorrentCreatorParams params = makeParams(sourcePath, torrentPath);
        params.sourceFiles = PathList {Path(u"only.txt"_s)};

        const Creation creation = createTorrent(params);
        QVERIFY2(creation.result.has_value(), qPrintable(creation.error));
        QCOMPARE(creation.result->savePath, sourcePath.parentPath());

        const BitTorrent::TorrentInfo info = loadInfo(torrentPath);
        QVERIFY(info.isValid());
        QCOMPARE(info.name(), sourcePath.filename());
        QCOMPARE(info.filesCount(), 1);
        QCOMPARE(filePathStrings(info), QStringList {u"single-folder/only.txt"_s});
    }

    void testLegacyFileAndDirectoryModesRemainAvailable() const
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const Path singleFile = Path(tempDir.path()) / Path(u"single.dat"_s);
        const Path singleTorrent = Path(tempDir.path()) / Path(u"single.torrent"_s);
        QVERIFY(writeFile(singleFile, QByteArray("single file")));

        BitTorrent::TorrentCreatorParams singleParams = makeParams(singleFile, singleTorrent);
        singleParams.ignoreDotfiles = false;
        const Creation singleCreation = createTorrent(singleParams);
        QVERIFY2(singleCreation.result.has_value(), qPrintable(singleCreation.error));
        QCOMPARE(singleCreation.result->savePath, singleFile.parentPath());

        const BitTorrent::TorrentInfo singleInfo = loadInfo(singleTorrent);
        QVERIFY(singleInfo.isValid());
        QCOMPARE(singleInfo.name(), singleFile.filename());
        QCOMPARE(singleInfo.filesCount(), 1);
        QCOMPARE(filePathStrings(singleInfo), QStringList {u"single.dat"_s});

        const Path sourcePath = Path(tempDir.path()) / Path(u"legacy-folder"_s);
        const Path directoryTorrent = Path(tempDir.path()) / Path(u"directory.torrent"_s);
        QVERIFY(writeFile(sourcePath / Path(u"visible.txt"_s), QByteArray("visible")));
        QVERIFY(writeFile(sourcePath / Path(u".hidden"_s), QByteArray("hidden")));

        BitTorrent::TorrentCreatorParams directoryParams = makeParams(sourcePath, directoryTorrent);
        directoryParams.ignoreDotfiles = true;
        const Creation directoryCreation = createTorrent(directoryParams);
        QVERIFY2(directoryCreation.result.has_value(), qPrintable(directoryCreation.error));
        QCOMPARE(directoryCreation.result->savePath, sourcePath.parentPath());

        const BitTorrent::TorrentInfo directoryInfo = loadInfo(directoryTorrent);
        QVERIFY(directoryInfo.isValid());
        QCOMPARE(directoryInfo.name(), sourcePath.filename());
        QCOMPARE(directoryInfo.filesCount(), 1);
        QCOMPARE(filePathStrings(directoryInfo), QStringList {u"legacy-folder/visible.txt"_s});
    }
};

QTEST_APPLESS_MAIN(TestBittorrentTorrentCreator)
#include "testbittorrenttorrentcreator.moc"
