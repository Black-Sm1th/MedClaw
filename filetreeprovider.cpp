#include "filetreeprovider.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QRegularExpression>
#include <QUrl>
#include <QFileInfo>
#include <QVector>

#include <algorithm>

FileTreeProvider::FileTreeProvider(QObject *parent)
    : QObject(parent)
{
}

/// 清空缓存：换根目录或需要刷新时调用。
void FileTreeProvider::reset()
{
    m_cache.clear();
}

QString FileTreeProvider::normalize(const QString &path)
{
    if (path.isEmpty())
        return {};
    // 拖拽/目录选择器（以及 QML 的 url 属性）给过来的可能是 file:///C:/dir
    // 这种 URL，这里统一还原成本地路径，否则 QFileInfo 一律判成不存在。
    QString source = path;
    if (source.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) {
        const QString local = QUrl(source).toLocalFile();
        if (!local.isEmpty())
            source = local;
    }
    QString cleaned = QDir::cleanPath(source);
    // QDir::cleanPath("C:/") 会得到 "C:"，那是"该驱动器当前目录"的语义，
    // QFileInfo 常常判成不存在；盘符根要补回分隔符。
    static const QRegularExpression driveRoot(QStringLiteral("^[A-Za-z]:$"));
    if (driveRoot.match(cleaned).hasMatch())
        cleaned += QLatin1Char('/');
    // Windows 路径大小写不敏感，缓存键统一小写，避免同一目录列两次
    return cleaned;
}

QVariantMap FileTreeProvider::list(const QString &dirPath, int offset, int limit)
{
    QVariantMap result;
    const QString key = normalize(dirPath);
    if (key.isEmpty()) {
        result.insert(QStringLiteral("error"), QStringLiteral("空路径"));
        return result;
    }

    auto it = m_cache.find(key);
    if (it == m_cache.end()) {
        const QFileInfo info(key);
        if (!info.exists() || !info.isDir()) {
            result.insert(QStringLiteral("error"),
                          QStringLiteral("目录不存在：%1").arg(key));
            return result;
        }
        // DirsFirst 让目录排在前面；IgnoreCase 贴近资源管理器的直观顺序
        const QFileInfoList files = QDir(key).entryInfoList(
            QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden,
            QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);

        QVector<QVariantMap> listing;
        listing.reserve(files.size());
        for (const QFileInfo &file : files) {
            QVariantMap entry;
            entry.insert(QStringLiteral("name"), file.fileName());
            entry.insert(QStringLiteral("path"), file.absoluteFilePath());
            entry.insert(QStringLiteral("isDir"), file.isDir());
            entry.insert(QStringLiteral("size"),
                         file.isDir() ? qint64(0) : file.size());
            listing.append(entry);
        }
        it = m_cache.insert(key, listing);
    }

    const QVector<QVariantMap> &listing = it.value();
    const int total = listing.size();
    const int start = qBound(0, offset, total);
    const int count = limit <= 0 ? total - start : qBound(0, limit, total - start);

    QVariantList slice;
    slice.reserve(count);
    for (int i = start; i < start + count; ++i)
        slice.append(listing.at(i));

    result.insert(QStringLiteral("total"), total);
    result.insert(QStringLiteral("offset"), start);
    result.insert(QStringLiteral("entries"), slice);
    return result;
}

QVariantMap FileTreeProvider::readText(const QString &path, int maxBytes)
{
    QVariantMap result;
    const QFileInfo info(normalize(path));
    if (!info.exists() || !info.isFile()) {
        result.insert(QStringLiteral("error"), QStringLiteral("文件不存在"));
        return result;
    }
    if (maxBytes > 0 && info.size() > maxBytes) {
        result.insert(QStringLiteral("error"), QStringLiteral("文件过大"));
        result.insert(QStringLiteral("size"), info.size());
        return result;
    }
    QFile file(info.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        result.insert(QStringLiteral("error"), QStringLiteral("无法打开文件"));
        return result;
    }
    const QByteArray data = file.readAll();
    // 二进制文件（体数据、压缩包等）直接拒掉，否则会在预览区显示一堆乱码
    const QByteArray head = data.left(4096);
    const QByteArray nul(1, char(0));   // gzip 头：1F 8B
    if (head.contains(nul) || head.startsWith(QByteArrayLiteral("\x1f\x8b"))) {
        result.insert(QStringLiteral("error"), QStringLiteral("二进制文件，不支持文本预览"));
        result.insert(QStringLiteral("size"), info.size());
        return result;
    }
    result.insert(QStringLiteral("text"), QString::fromUtf8(data));
    result.insert(QStringLiteral("size"), info.size());
    return result;
}

namespace {
/// 和 MainViewController::localPathInfo 一样只看文件头，用于识别没有扩展名的 DICOM。
bool looksLikeDicomObject(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    const QByteArray header = file.read(132);
    if (header.size() >= 132 && header.mid(128, 4) == QByteArrayLiteral("DICM"))
        return true;
    if (header.size() < 8)
        return false;
    const quint16 group = static_cast<quint8>(header.at(0))
                          | (static_cast<quint16>(static_cast<quint8>(header.at(1))) << 8);
    const quint16 element = static_cast<quint8>(header.at(2))
                            | (static_cast<quint16>(static_cast<quint8>(header.at(3))) << 8);
    if (group == 0 || group > 0x0020 || element == 0)
        return false;
    const bool explicitVr = header.at(4) >= 'A' && header.at(4) <= 'Z'
                            && header.at(5) >= 'A' && header.at(5) <= 'Z';
    const bool implicitVr = header.at(4) == 0 && header.at(5) == 0;
    return explicitVr || implicitVr;
}
} // namespace

QVariantList FileTreeProvider::listVolumeFiles(const QString &dirPath) const
{
    QVariantList result;
    const QString root = normalize(dirPath);
    const QFileInfo rootInfo(root);
    if (root.isEmpty() || !rootInfo.exists() || !rootInfo.isDir())
        return result;

    QVector<QVariantMap> volumes;
    QDirIterator iterator(root, QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden,
                          QDirIterator::Subdirectories);
    while (iterator.hasNext()) {
        const QString path = iterator.next();
        const QFileInfo info(path);
        const QString name = info.fileName().toLower();
        // macOS 的资源分叉文件（._xxx.nii）不是影像
        if (name.startsWith(QStringLiteral("._")))
            continue;
        if (name.endsWith(QStringLiteral(".nii.gz")) || name.endsWith(QStringLiteral(".nii"))
            || name.endsWith(QStringLiteral(".mgz")) || name.endsWith(QStringLiteral(".npy"))) {
            if (volumes.size() < 500) {
                QVariantMap entry;
                entry.insert(QStringLiteral("name"), info.fileName());
                entry.insert(QStringLiteral("path"), info.absoluteFilePath());
                volumes.append(entry);
            }
            continue;
        }
        const bool dicomName = name.endsWith(QStringLiteral(".dcm"))
                               || name.endsWith(QStringLiteral(".dicom"))
                               || name.endsWith(QStringLiteral(".ima"));
        const bool noSuffix = info.suffix().isEmpty();
        if (dicomName || (noSuffix && looksLikeDicomObject(path))) {
            // 有 DICOM 的目录仍然按序列打开，不要拆成一个个体数据
            return QVariantList();
        }
    }
    std::sort(volumes.begin(), volumes.end(),
              [](const QVariantMap &left, const QVariantMap &right) {
                  return left.value(QStringLiteral("path")).toString().compare(
                             right.value(QStringLiteral("path")).toString(),
                             Qt::CaseInsensitive) < 0;
              });
    for (const QVariantMap &entry : volumes)
        result.append(entry);
    return result;
}

QVariantList FileTreeProvider::describeAll(const QStringList &paths){
    QVariantList list;
    list.reserve(paths.size());
    for (const QString &path : paths) {
        const QFileInfo info(normalize(path));
        if (!info.exists())
            continue;
        QVariantMap item;
        item.insert(QStringLiteral("name"),
                    info.fileName().isEmpty() ? info.absoluteFilePath() : info.fileName());
        item.insert(QStringLiteral("path"), info.absoluteFilePath());
        item.insert(QStringLiteral("isDir"), info.isDir());
        item.insert(QStringLiteral("size"), info.isDir() ? qint64(0) : info.size());
        list.append(item);
    }
    return list;
}

/// 只返回元信息，不列目录：给页面显示根节点名称用。
QVariantMap FileTreeProvider::describe(const QString &path)
{
    QVariantMap result;
    const QFileInfo info(normalize(path));
    if (!info.exists()) {
        result.insert(QStringLiteral("error"), QStringLiteral("路径不存在"));
        return result;
    }
    result.insert(QStringLiteral("name"), info.fileName().isEmpty()
                      ? info.absoluteFilePath() : info.fileName());
    result.insert(QStringLiteral("path"), info.absoluteFilePath());
    result.insert(QStringLiteral("isDir"), info.isDir());
    return result;
}
