#include "core/SorterEngine.h"
#include "core/DatabaseManager.h"
#include "utils/FileUtils.h"
#include "utils/LogManager.h"
#include <QCryptographicHash>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QFuture>
#include <QSet>
#include <QThreadPool>
#include <QtConcurrent>
#include <algorithm>

namespace {
    QByteArray getFileHash(const QString& filePath) {
        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly)) return QByteArray();
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (hash.addData(&file)) {
            return hash.result();
        }
        return QByteArray();
    }

    using DirCache = QHash<QString, QVector<QPair<QString, qint64>>>;

    QString findExactDuplicate(const QString& sourcePath, const QString& irlName, const QStringList& outputDirs, DirCache& dirCache) {
        QFileInfo sourceInfo(sourcePath);
        qint64 sourceSize = sourceInfo.size();
        if (sourceSize <= 0) return QString();

        QString key = irlName.toLower().trimmed();
        if (!dirCache.contains(key)) {
            QVector<QPair<QString, qint64>> targetFiles;
            for (const QString& outDir : outputDirs) {
                QDir dir(outDir);
                QStringList filters;
                filters << QString("%1 *.*").arg(irlName);
                filters << QString("%1.*").arg(irlName);
                QFileInfoList infoList = dir.entryInfoList(filters, QDir::Files);
                for (const QFileInfo& info : infoList) {
                    targetFiles.append({info.absoluteFilePath(), info.size()});
                }
            }
            dirCache.insert(key, targetFiles);
        }

        QByteArray sourceHash; // Lazy evaluation
        const auto& targetFiles = dirCache[key];

        for (const auto& target : targetFiles) {
            if (target.second == sourceSize) {
                if (sourceHash.isEmpty()) {
                    sourceHash = getFileHash(sourcePath);
                    if (sourceHash.isEmpty()) return QString();
                }
                QByteArray targetHash = getFileHash(target.first);
                if (sourceHash == targetHash) {
                    return target.first;
                }
            }
        }
        return QString();
    }
}

SorterEngine::SorterEngine(DatabaseManager* db, QObject* parent)
    : QObject(parent), m_db(db), m_cacheDirModTime(0), m_cacheValid(false) {}

bool SorterEngine::initialize(const QString& sourceDir, const QStringList& outputDirs) {
    m_sourceDir = sourceDir;
    m_outputDirs = outputDirs;

    QDir sourceDirCheck(sourceDir);
    if (!sourceDirCheck.exists()) {
        return false;
    }

    for (const auto& dir : outputDirs) {
        QDir outputDir(dir);
        if (!outputDir.exists()) {
            if (!outputDir.mkpath(".")) {
                return false;
            }
        }
    }

    return true;
}

CleanupReport SorterEngine::runCleanup() {
    LogManager::instance()->info(QString("Starting cleanup on %1 directories concurrently").arg(m_outputDirs.size()));

    CleanupReport combinedReport;
    QVector<QFuture<CleanupReport>> cleanupFutures;
    cleanupFutures.reserve(m_outputDirs.size());

    // Use a dedicated pool so this operation can run all directories concurrently
    // even though runCleanup() itself is already running in the global pool.
    QThreadPool cleanupPool;
    cleanupPool.setMaxThreadCount(qMax(1, static_cast<int>(m_outputDirs.size())));

    for (const QString& dir : m_outputDirs) {
        cleanupFutures.append(QtConcurrent::run(&cleanupPool, [this, dir]() {
            LogManager::instance()->info(QString("Cleaning directory: %1").arg(dir));

            DirectoryCleanup cleanup(m_db);

            // Forward progress to the engine's thread before updating the UI.
            QObject::connect(&cleanup, &DirectoryCleanup::directoryProgress,
                             this, [this, dir](const QString&, int current, int total) {
                QMetaObject::invokeMethod(this, [this, dir, current, total]() {
                    emit cleanupProgress(dir, current, total);
                }, Qt::QueuedConnection);
            }, Qt::DirectConnection);

            return cleanup.run(dir);
        }));
    }

    // All directory tasks have been submitted before waiting, so they can run
    // at the same time. The dedicated pool is drained before it goes out of scope.
    cleanupPool.waitForDone();

    QSet<QString> unresolvedNames;
    for (int i = 0; i < m_outputDirs.size(); ++i) {
        const QString& dir = m_outputDirs[i];
        const CleanupReport report = cleanupFutures[i].result();

        combinedReport.totalDirectoriesScanned += report.totalDirectoriesScanned;
        combinedReport.totalFilesRenamed += report.totalFilesRenamed;
        for (const QString& name : report.unresolvedNames) {
            const QString normalizedName = name.toCaseFolded();
            if (!unresolvedNames.contains(normalizedName)) {
                unresolvedNames.insert(normalizedName);
                combinedReport.unresolvedNames.append(name);
            }
        }
        LogManager::instance()->logDirectoryCleaned(dir, report.totalFilesRenamed);

        // Signal completion on the engine's thread.
        QMetaObject::invokeMethod(this, [this, dir, count = report.totalFilesRenamed]() {
            emit cleanupDirectoryDone(dir, count);
        }, Qt::QueuedConnection);
    }

    return combinedReport;
}

QList<FileGroup> SorterEngine::groupFiles() {
    // Check if we have a valid cache
    if (isCacheValid()) {
        LogManager::instance()->info("Using cached grouping results (skipping disk scan)");
        emit groupsReady(m_cachedGroups);
        return m_cachedGroups;
    }

    LogManager::instance()->info("Cache invalid or missing — performing full disk scan");

    LogManager::instance()->info(QString("Grouping files from: %1").arg(m_sourceDir));
    FileGrouper grouper(m_db);
    connect(&grouper, &FileGrouper::groupsReady, this, &SorterEngine::groupsReady,
            Qt::DirectConnection);
    QList<FileGroup> groups = grouper.groupStreaming(m_sourceDir);
    LogManager::instance()->info(QString("Found %1 groups").arg(groups.size()));

    // Exact duplicate checks run when a batch is sorted. Deferring hashing keeps slow checks from delaying the first preview and prevents the worker from changing files already visible in the sorting screen.

    // Cache the results
    m_cachedGroups = groups;
    updateCache(m_sourceDir);

    return groups;
}

SortResult SorterEngine::sortFiles(const QStringList& filePaths,
                                   const QString& irlName,
                                   const QString& outputDir,
                                   const QString& outputFolderName) {
    if (irlName.trimmed().isEmpty()) {
        SortResult errResult;
        errResult.errors = filePaths.size();
        errResult.errorMessages.append("Cannot sort files: IRL name is empty.");
        LogManager::instance()->error("Failed to sort files: IRL name is empty.");
        return errResult;
    }

    LogManager::instance()->info(
        QString("Sorting %1 files to %2 as '%3'")
            .arg(filePaths.size()).arg(outputDir).arg(irlName));

    // Results and name reservations follow the input file order.
    SortResult result;
    QList<SortOperation::FileMove> fileMoves;
    DirCache dirCache;
    QSet<QString> usedNames = FileUtils::existingBaseNames(outputDir);

    // The caller runs this operation in a background task. Process the files
    // directly so name allocation and moves share one consistent sequence.
    for (const QString& filePath : filePaths) {
        QFileInfo sourceInfo(filePath);
        qint64 sourceSize = sourceInfo.size();

        // Check if an exact duplicate already exists in any of the output directories
        QString duplicatePath = findExactDuplicate(filePath, irlName, m_outputDirs, dirCache);
        if (!duplicatePath.isEmpty()) {
            LogManager::instance()->info(
                QString("File %1 is an exact duplicate of already sorted file %2. Removing source.")
                    .arg(sourceInfo.fileName(), duplicatePath));
            if (QFile::remove(filePath)) {
                result.duplicatesRemoved++;
                SortOperation::FileMove move;
                move.sourcePath = filePath;
                move.destPath = duplicatePath;
                move.restoreByCopy = true;
                fileMoves.append(move);
            } else {
                result.errors++;
                result.errorMessages.append(
                    QString("Failed to remove duplicate source file %1").arg(sourceInfo.fileName()));
            }
            continue;
        }

        QString ext = sourceInfo.suffix();
        if (!ext.isEmpty()) {
            ext = "." + ext;
        }

        const QString nextName = FileUtils::nextAvailableName(usedNames, irlName);
        const QString destFileName = nextName + ext;

        QString errorMsg;
        const QString destPath = FileUtils::safeMove(filePath, outputDir, destFileName, &errorMsg);

        if (!destPath.isEmpty()) {
            result.filesSorted++;
            usedNames.insert(nextName);
            SortOperation::FileMove move;
            move.sourcePath = filePath;
            move.destPath = destPath;
            fileMoves.append(move);

            // Add the newly sorted file to dirCache so that subsequent duplicate checks
            // in the same batch can identify identical files.
            const QString key = irlName.toLower().trimmed();
            if (dirCache.contains(key)) {
                dirCache[key].append({destPath, sourceSize});
            }
        } else {
            result.errors++;
            result.errorMessages.append(
                QString("Failed to move %1: %2").arg(sourceInfo.fileName(), errorMsg));
        }
    }

    // Build sort operation for undo
    SortOperation op;
    op.outputFolderName = outputFolderName;
    op.irlName = irlName;
    op.fileMoves = fileMoves;

    // Push to undo stack if any files were sorted
    if (op.fileMoves.size() > 0) {
        m_sortHistory.append(op);
        // Invalidate cache since source directory contents changed
        m_cacheValid = false;
    }

    return result;
}

UndoResult SorterEngine::undoLastSort() {
    UndoResult result;
    if (m_sortHistory.isEmpty()) return result;

    SortOperation& op = m_sortHistory.last();
    QList<SortOperation::FileMove> failedMoves;

    // Move files back in reverse order using their ORIGINAL filenames
    for (int i = op.fileMoves.size() - 1; i >= 0; --i) {
        const auto& move = op.fileMoves[i];
        QFileInfo destFi(move.destPath);
        QFileInfo origFi(move.sourcePath);
        QString destDir = origFi.absolutePath();
        QString originalFileName = origFi.fileName();  // Use the ORIGINAL filename

        QString errorMsg;
        QString restoredPath;
        if (move.restoreByCopy) {
            restoredPath = move.sourcePath;
            if (!QFile::copy(move.destPath, restoredPath)) {
                errorMsg = QFile::exists(restoredPath)
                    ? "Original source path already exists."
                    : "Failed to copy the duplicate back from the sorted file.";
                restoredPath.clear();
            }
        } else {
            restoredPath = FileUtils::safeMove(move.destPath, destDir, originalFileName, &errorMsg);
        }

        if (!restoredPath.isEmpty()) {
            result.restoredPaths.append(restoredPath);
        } else {
            failedMoves.append(move);
            result.failedPaths.append(move.sourcePath);
            LogManager::instance()->warning(
                QString("Undo failed for %1: %2").arg(destFi.fileName(), errorMsg));
        }
    }

    if (failedMoves.isEmpty()) {
        m_sortHistory.removeLast();
    } else {
        // Keep only failed entries so a later Undo retries those files without
        // moving files that were already restored a second time.
        std::reverse(failedMoves.begin(), failedMoves.end());
        op.fileMoves = failedMoves;
    }

    LogManager::instance()->info(
        QString("Undo: restored %1 files, failed to restore %2 files")
            .arg(result.restoredPaths.size()).arg(result.failedPaths.size()));

    return result;
}

void SorterEngine::updateCacheForAccount(const QString& accountHandle) {
    if (!m_db || accountHandle.isEmpty() || !m_cacheValid) return;

    const PersonEntry entry = m_db->getEntry(accountHandle);
    if (entry.account.isEmpty()) return;
    const QString& irlName = entry.irlName;
    const AccountType type = entry.type;

    // Update all matching cached groups
    for (auto& group : m_cachedGroups) {
        if (group.accountHandle == accountHandle) {
            group.isKnown = true;
            group.accountType = type;
            // For Curator and IrlOnly, do NOT set irlName — the account is the photographer,
            // but the name field is for the model (changes per batch)
            if (type != AccountType::Curator && type != AccountType::IrlOnly) {
                group.irlName = irlName;
            }
        }
    }
}

bool SorterEngine::isCacheValid() const {
    if (!m_cacheValid) return false;
    if (m_cacheSourceDir != m_sourceDir) return false;

    // Check if source directory still exists
    QFileInfo dirInfo(m_sourceDir);
    if (!dirInfo.exists() || !dirInfo.isDir()) return false;

    // Check if directory modification time has changed
    // This is a fast check that doesn't require scanning files
    qint64 currentModTime = dirInfo.lastModified().toMSecsSinceEpoch();
    if (currentModTime != m_cacheDirModTime) return false;

    return true;
}

void SorterEngine::updateCache(const QString& sourceDir) {
    m_cacheSourceDir = sourceDir;

    QFileInfo dirInfo(sourceDir);
    if (dirInfo.exists()) {
        m_cacheDirModTime = dirInfo.lastModified().toMSecsSinceEpoch();
    }

    m_cacheValid = true;
}
