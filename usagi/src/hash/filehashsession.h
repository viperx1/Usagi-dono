#ifndef FILEHASHSESSION_H
#define FILEHASHSESSION_H

#include <QIODevice>
#include <QString>
#include <functional>
#include "../torrentfilehash.h"

class HashFileSource
{
public:
    virtual ~HashFileSource() = default;

    // Returns a newly allocated, already opened device. The session takes
    // ownership and deletes it. Returns nullptr on failure.
    virtual QIODevice *open(const QString &path, QString *error) = 0;
};

class DefaultHashFileSource : public HashFileSource
{
public:
    QIODevice *open(const QString &path, QString *error) override;
};

struct FileHashSessionResult
{
    // 1 = ok, 2 = open/read error, 3 = stopped
    int status = 0;
    QString ed2kHash;
    QString fileName;
    QString filePath;
    qint64 fileSize = 0;
    TorrentHashResult torrent;
};

class FileHashSession
{
public:
    using ProgressCallback = std::function<void(int totalParts, int partsDone)>;

    static FileHashSessionResult run(const QString &filePath,
                                     const TorrentHashPlan &plan,
                                     HashFileSource *source = nullptr,
                                     const std::function<bool()> &stopRequested = std::function<bool()>(),
                                     const ProgressCallback &progress = ProgressCallback());
};

#endif // FILEHASHSESSION_H
