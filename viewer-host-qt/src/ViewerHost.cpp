#include "ViewerHost.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QHostAddress>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTcpSocket>
#include <QTimer>
#include <QUrlQuery>
#include <QUuid>

namespace {
constexpr quint16 kFirstViewerPort = 8200;
constexpr quint16 kLastViewerPort = 8210;
constexpr int kMaximumEventBodyBytes = 256 * 1024 * 1024;

QByteArray statusText(int status)
{
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 416: return "Range Not Satisfiable";
    case 500: return "Internal Server Error";
    default: return "OK";
    }
}

QByteArray jsonBytesToByteArray(const QJsonValue &value)
{
    if (value.isString())
        return QByteArray::fromBase64(value.toString().toLatin1());
    if (!value.isArray())
        return {};
    const QJsonArray values = value.toArray();
    QByteArray result(values.size(), Qt::Uninitialized);
    for (int i = 0; i < values.size(); ++i)
        result[i] = static_cast<char>(values.at(i).toInt() & 0xff);
    return result;
}

QByteArray eventContentToByteArray(const QJsonValue &value, bool plainText)
{
    if (plainText && value.isString())
        return value.toString().toUtf8();
    return jsonBytesToByteArray(value);
}

bool isCssIdentChar(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

// Qt 5.15 WebEngine is Chromium 83 and ignores the CSS inset shorthand
// (Chrome 87+). Expand it to top/right/bottom/left so overlays such as
// position:fixed;inset:0 actually cover the viewport.
QByteArray expandLegacyCssInset(const QByteArray &css)
{
    const QByteArray lowered = css.toLower();
    QByteArray out;
    out.reserve(css.size() + 32);
    int i = 0;
    const int n = css.size();
    while (i < n) {
        const int pos = lowered.indexOf("inset", i);
        if (pos < 0) {
            out.append(css.mid(i));
            break;
        }
        out.append(css.mid(i, pos - i));
        const bool startOk = pos == 0 || !isCssIdentChar(css.at(pos - 1));
        const int afterName = pos + 5;
        const bool nameOk = afterName >= n || !isCssIdentChar(css.at(afterName));
        if (!startOk || !nameOk) {
            out.append(css.mid(pos, 5));
            i = afterName;
            continue;
        }
        int look = afterName;
        while (look < n) {
            const char c = css.at(look);
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                break;
            ++look;
        }
        if (look >= n || css.at(look) != ':') {
            out.append(css.mid(pos, look - pos));
            i = look;
            continue;
        }
        ++look;
        const int valueStart = look;
        while (look < n && css.at(look) != ';' && css.at(look) != '}')
            ++look;
        QByteArray value = css.mid(valueStart, look - valueStart).trimmed();
        bool important = false;
        const int bang = value.toLower().indexOf("!important");
        if (bang >= 0) {
            important = true;
            value = value.left(bang).trimmed();
        }
        QByteArrayList tokens;
        for (const QByteArray &part : value.split(' ')) {
            const QByteArray token = part.trimmed();
            if (!token.isEmpty())
                tokens.append(token);
        }
        if (tokens.isEmpty()) {
            out.append(css.mid(pos, look - pos));
            i = look;
            continue;
        }
        QByteArray top = tokens.at(0);
        QByteArray right = top;
        QByteArray bottom = top;
        QByteArray left = top;
        if (tokens.size() == 2) {
            right = left = tokens.at(1);
        } else if (tokens.size() == 3) {
            right = left = tokens.at(1);
            bottom = tokens.at(2);
        } else if (tokens.size() >= 4) {
            right = tokens.at(1);
            bottom = tokens.at(2);
            left = tokens.at(3);
        }
        const QByteArray suffix = important ? QByteArrayLiteral(" !important") : QByteArray();
        out += "top:" + top + suffix
            + ";right:" + right + suffix
            + ";bottom:" + bottom + suffix
            + ";left:" + left + suffix;
        i = look;
    }
    return out;
}

QByteArray withDocumentBase(QByteArray html, const QByteArray &baseUrl)
{
    QByteArray lower = html.toLower();
    if (lower.contains("<base ") || lower.contains("<base>"))
        return html;

    const QByteArray baseTag = "<base href=\"" + baseUrl + "\">";
    auto tagEnd = [&lower](const QByteArray &tagName) -> int {
        int position = 0;
        while ((position = int(lower.indexOf(tagName, position))) >= 0) {
            const int nameEnd = position + int(tagName.size());
            if (nameEnd < lower.size()
                && (lower.at(nameEnd) == '>' || lower.at(nameEnd) == ' '
                    || lower.at(nameEnd) == '\t' || lower.at(nameEnd) == '\r'
                    || lower.at(nameEnd) == '\n')) {
                return int(lower.indexOf('>', nameEnd));
            }
            position = nameEnd;
        }
        return -1;
    };

    const int headEnd = tagEnd("<head");
    if (headEnd >= 0) {
        html.insert(headEnd + 1, baseTag);
        return html;
    }

    const int htmlEnd = tagEnd("<html");
    const QByteArray head = "<head>" + baseTag + "</head>";
    if (htmlEnd >= 0)
        html.insert(htmlEnd + 1, head);
    else
        html.prepend(head);
    return html;
}

QByteArray htmlCompatSnippet()
{
    QFile file(QStringLiteral(":/localviewer/html-compat.js"));
    QByteArray script;
    if (file.open(QIODevice::ReadOnly))
        script = file.readAll();
    if (script.isEmpty())
        return {};
    return "<style data-medclaw-html-compat>"
           ".focus-overlay.show,.modal-mask.show,[class*=\"overlay\"].show{"
           "position:fixed!important;top:0!important;right:0!important;bottom:0!important;left:0!important;"
           "width:auto!important;height:auto!important;max-width:none!important;max-height:none!important;"
           "z-index:2147483000!important;display:flex!important;flex-direction:column!important;"
           "box-sizing:border-box!important;}"
           ".flip-face{top:0!important;right:0!important;bottom:0!important;left:0!important;}"
           "</style><script data-medclaw-html-compat>"
           + script + "</script>";
}

QByteArray withHtmlCompat(QByteArray html)
{
    if (html.contains("data-medclaw-html-compat"))
        return html;
    const QByteArray snippet = htmlCompatSnippet();
    if (snippet.isEmpty())
        return html;
    const QByteArray lower = html.toLower();
    const int head = lower.indexOf("<head");
    if (head >= 0) {
        const int tagEnd = html.indexOf('>', head);
        if (tagEnd >= 0) {
            html.insert(tagEnd + 1, snippet);
            return html;
        }
    }
    html.prepend(snippet);
    return html;
}

}

ViewerHost::ViewerHost(QObject *parent)
    : QObject(parent)
{
    connect(&m_server, &QTcpServer::newConnection, this, &ViewerHost::acceptConnection);
    for (quint16 candidate = kFirstViewerPort; candidate <= kLastViewerPort; ++candidate) {
        if (m_server.listen(QHostAddress::LocalHost, candidate))
            break;
    }
    if (!m_server.isListening())
        m_server.listen(QHostAddress::LocalHost, 0);
    if (!m_server.isListening())
        setLastError(QStringLiteral("无法启动 Viewer 本地服务：%1").arg(m_server.errorString()));
    emit serverChanged();
}

void ViewerHost::setViewerRootPath(const QString &path)
{
    m_viewerRootOverride = QDir(path).absolutePath();
}

namespace {
bool nameHasAnySuffix(const QString &name, const QStringList &suffixes)
{
    for (const QString &suffix : suffixes) {
        if (name.endsWith(suffix, Qt::CaseInsensitive))
            return true;
    }
    return false;
}

bool isMolstarName(const QString &name)
{
    return nameHasAnySuffix(name, {
            QStringLiteral(".pdb"), QStringLiteral(".pdb.gz"), QStringLiteral(".ent"),
            QStringLiteral(".ent.gz"), QStringLiteral(".cif"), QStringLiteral(".cif.gz"),
            QStringLiteral(".mmcif"), QStringLiteral(".mmcif.gz"), QStringLiteral(".mcif"),
            QStringLiteral(".bcif"), QStringLiteral(".mol"), QStringLiteral(".mol2"),
            QStringLiteral(".sdf"), QStringLiteral(".sdf.gz"), QStringLiteral(".sd"),
            QStringLiteral(".xyz"), QStringLiteral(".gro"), QStringLiteral(".mmtf"),
            QStringLiteral(".map"), QStringLiteral(".mrc"), QStringLiteral(".ccp4")
        });
}

bool isH5Name(const QString &name)
{
    return nameHasAnySuffix(name, {
            QStringLiteral(".h5ad"), QStringLiteral(".h5"),
            QStringLiteral(".hdf5"), QStringLiteral(".hdf")
        });
}

bool isJbrowseName(const QString &name)
{
    return nameHasAnySuffix(name, {
            QStringLiteral(".fa"), QStringLiteral(".fasta"), QStringLiteral(".fna"),
            QStringLiteral(".faa"), QStringLiteral(".fai"), QStringLiteral(".gff"),
            QStringLiteral(".gff3"), QStringLiteral(".gtf"), QStringLiteral(".bed"),
            QStringLiteral(".bedgraph"), QStringLiteral(".vcf"), QStringLiteral(".vcf.gz"),
            QStringLiteral(".bam"), QStringLiteral(".cram"), QStringLiteral(".sam"),
            QStringLiteral(".bw"), QStringLiteral(".bigwig"), QStringLiteral(".bb"),
            QStringLiteral(".bigbed"), QStringLiteral(".2bit"), QStringLiteral(".paf"),
            QStringLiteral(".hic"), QStringLiteral(".bai"), QStringLiteral(".crai"),
            QStringLiteral(".tbi"), QStringLiteral(".csi")
        });
}

bool isNiftiName(const QString &name)
{
    return nameHasAnySuffix(name, {
            QStringLiteral(".nii"), QStringLiteral(".nii.gz")
        });
}

bool isNpyName(const QString &name)
{
    return name.endsWith(QStringLiteral(".npy"), Qt::CaseInsensitive);
}

/// FreeSurfer MGZ（gzip 压缩的 MGH）。查看器会先转成 NIfTI 再显示，
/// 这里只需要把它当体数据识别出来。
bool isMgzName(const QString &name)
{
    return name.endsWith(QStringLiteral(".mgz"), Qt::CaseInsensitive);
}

bool isVolumeName(const QString &name)
{
    return isNiftiName(name) || isNpyName(name) || isMgzName(name);
}

QString volumeStemName(const QString &fileName)
{
    QString stem = fileName;
    if (stem.endsWith(QStringLiteral(".nii.gz"), Qt::CaseInsensitive))
        stem.chop(7);
    else if (stem.endsWith(QStringLiteral(".nii"), Qt::CaseInsensitive))
        stem.chop(4);
    else if (stem.endsWith(QStringLiteral(".npy"), Qt::CaseInsensitive))
        stem.chop(4);
    else if (stem.endsWith(QStringLiteral(".mgz"), Qt::CaseInsensitive))
        stem.chop(4);
    return stem;
}

bool isNiftiMaskName(const QString &fileName)
{
    const QString stem = volumeStemName(fileName).toLower();
    static const QRegularExpression re(
        QStringLiteral("(?:^|[_-])(?:mask|seg|label|labels|labelmap|pred|prediction)(?:[_-]|$)"));
    if (re.match(stem).hasMatch())
        return true;
    // 影像工具产出的中文后缀（如 lungs01_分割.nii.gz）只认**结尾**：
    // 早期用 contains("分割") 会把「肺结节分割模型_1」这类任务名误判成标签图，
    // 结果是原始影像被当作 labelmap 逐灰度值拆成上千个 Mask。
    static const QRegularExpression zhRe(
        QStringLiteral("(?:分割|标签|器官mask)(?:[_-]?\\d+)?$"));
    return zhRe.match(stem).hasMatch();
}

struct ByteRange {
    bool specified = false;
    qint64 start = 0;
    qint64 end = -1; // inclusive; -1 means through EOF
};

ByteRange parseByteRange(const QByteArray &requestHeaders)
{
    ByteRange result;
    for (QByteArray header : requestHeaders.split('\n')) {
        header = header.trimmed();
        if (!header.toLower().startsWith("range:"))
            continue;
        const QByteArray value = header.mid(header.indexOf(':') + 1).trimmed();
        if (!value.startsWith("bytes="))
            break;
        const QByteArray range = value.mid(6).split(',').first().trimmed();
        const int dash = range.indexOf('-');
        if (dash < 0)
            break;
        bool valid = true;
        qint64 start = 0;
        qint64 end = -1;
        if (dash > 0)
            start = range.left(dash).toLongLong(&valid);
        if (valid && dash + 1 < range.size())
            end = range.mid(dash + 1).toLongLong(&valid);
        if (!valid || start < 0)
            break;
        result.specified = true;
        result.start = start;
        result.end = end;
        break;
    }
    return result;
}

QStringList genomeCompanionPaths(const QFileInfo &info)
{
    QStringList extras;
    const QDir dir = info.absoluteDir();
    const QString name = info.fileName();
    const QStringList candidates = {
        name + QStringLiteral(".fai"),
        name + QStringLiteral(".gzi"),
        name + QStringLiteral(".bai"),
        name + QStringLiteral(".crai"),
        name + QStringLiteral(".tbi"),
        name + QStringLiteral(".csi"),
        info.completeBaseName() + QStringLiteral(".bai"),
        info.completeBaseName() + QStringLiteral(".crai"),
        info.completeBaseName() + QStringLiteral(".fai"),
    };
    for (const QString &candidate : candidates) {
        const QString path = dir.filePath(candidate);
        if (QFileInfo::exists(path) && !extras.contains(path) && path != info.absoluteFilePath())
            extras.append(path);
    }
    return extras;
}

QString normalizedMedicalPath(const QString &path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    const QString absolute = canonical.isEmpty() ? info.absoluteFilePath() : canonical;
    return QDir::fromNativeSeparators(absolute);
}

bool sameMedicalPath(const QString &left, const QString &right)
{
    return QString::compare(normalizedMedicalPath(left),
                            normalizedMedicalPath(right), Qt::CaseInsensitive) == 0;
}

QStringList siblingNiftiPaths(const QFileInfo &info)
{
    QStringList extras;
    const QDir dir = info.absoluteDir();
    const QFileInfoList candidates = dir.entryInfoList(
        QStringList{QStringLiteral("*.nii"), QStringLiteral("*.nii.gz")},
        QDir::Files);
    for (const QFileInfo &candidate : candidates) {
        const QString path = normalizedMedicalPath(candidate.absoluteFilePath());
        if (path.isEmpty() || sameMedicalPath(path, info.absoluteFilePath()))
            continue;
        extras.append(path);
    }
    return extras;
}

QString joinResultRelative(const QDir &dir, const QString &relative)
{
    if (relative.isEmpty())
        return {};
    const QFileInfo direct(dir.filePath(relative));
    if (direct.exists() && direct.isFile())
        return normalizedMedicalPath(direct.absoluteFilePath());

    const QString name = QFileInfo(relative).fileName();
    if (name.isEmpty())
        return {};
    const QStringList nearby{
        dir.filePath(name),
        dir.filePath(QStringLiteral("../01_data/") + name),
        dir.filePath(QStringLiteral("../02_seg/") + name),
        dir.filePath(QStringLiteral("../../01_data/") + name),
        dir.filePath(QStringLiteral("../../02_seg/") + name),
        dir.filePath(QStringLiteral("01_data/") + name),
        dir.filePath(QStringLiteral("02_seg/") + name),
        dir.filePath(QStringLiteral("04_report/") + name),
    };
    for (const QString &candidate : nearby) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile())
            return normalizedMedicalPath(info.absoluteFilePath());
    }
    QDir cursor = dir;
    for (int i = 0; i < 3; ++i) {
        const QFileInfoList matches = cursor.entryInfoList(
            QStringList{name}, QDir::Files, QDir::Name);
        if (!matches.isEmpty())
            return normalizedMedicalPath(matches.first().absoluteFilePath());
        const QFileInfoList children = cursor.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &child : children) {
            const QFileInfo nested(QDir(child.absoluteFilePath()).filePath(name));
            if (nested.exists() && nested.isFile())
                return normalizedMedicalPath(nested.absoluteFilePath());
            if (child.fileName() == QLatin1String("04_report")) {
                const QFileInfoList cases = QDir(child.absoluteFilePath())
                    .entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
                for (const QFileInfo &caseDir : cases) {
                    const QFileInfo caseFile(QDir(caseDir.absoluteFilePath()).filePath(name));
                    if (caseFile.exists() && caseFile.isFile())
                        return normalizedMedicalPath(caseFile.absoluteFilePath());
                }
            }
        }
        if (!cursor.cdUp())
            break;
    }
    return {};
}

QJsonObject readJsonObjectFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return {};
    return document.object();
}

bool jsonTruthy(const QJsonValue &value)
{
    if (value.isBool())
        return value.toBool();
    if (value.isDouble())
        return !qFuzzyIsNull(value.toDouble());
    if (value.isString()) {
        const QString text = value.toString().trimmed().toLower();
        return text == QStringLiteral("true") || text == QStringLiteral("1")
            || text == QStringLiteral("yes");
    }
    return false;
}

QJsonObject overlayObjectFromSummary(const QJsonObject &root)
{
    // 质控.json 没有 status 字段，只有 segmentation/radiomics 这类分项结果，
    // 所以这里不能按 status 拦截；display.overlay 存在且同网格就足够用了。
    const QJsonObject summary = root.value(QStringLiteral("summary")).toObject();
    QJsonObject display = summary.value(QStringLiteral("display")).toObject();
    if (display.isEmpty())
        display = root.value(QStringLiteral("display")).toObject();
    const QJsonValue overlayValue = display.value(QStringLiteral("overlay"));
    if (!overlayValue.isObject())
        return {};
    const QJsonObject overlay = overlayValue.toObject();
    if (!jsonTruthy(overlay.value(QStringLiteral("same_grid"))))
        return {};
    return overlay;
}

QStringList candidateResultJsonPaths(const QFileInfo &info)
{
    QStringList paths;
    auto add = [&](const QString &path) {
        if (path.isEmpty() || !QFileInfo::exists(path) || paths.contains(path, Qt::CaseInsensitive))
            return;
        paths.append(path);
    };

    auto addBoth = [&](const QString &dirPath) {
        const QDir d(dirPath);
        add(d.filePath(QStringLiteral("result.json")));
        add(d.filePath(QStringLiteral("质控.json")));
    };

    auto addReportResults = [&](const QDir &dir) {
        add(dir.filePath(QStringLiteral("04_report/result.json")));
        const QDir report(dir.filePath(QStringLiteral("04_report")));
        if (!report.exists())
            return;
        const QFileInfoList children = report.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &child : children)
            addBoth(child.absoluteFilePath());
    };

    if (info.isDir()) {
        QDir dir(info.absoluteFilePath());
        addBoth(dir.absolutePath());
        add(dir.filePath(QStringLiteral("02_seg/result.json")));
        add(dir.filePath(QStringLiteral("01_data/result.json")));
        addReportResults(dir);
        const QFileInfoList children = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &child : children)
            addBoth(child.absoluteFilePath());
        for (int i = 0; i < 3; ++i) {
            if (!dir.cdUp())
                break;
            addBoth(dir.absolutePath());
            add(dir.filePath(QStringLiteral("02_seg/result.json")));
            add(dir.filePath(QStringLiteral("01_data/result.json")));
            addReportResults(dir);
        }
        return paths;
    }

    const QDir dir = info.absoluteDir();
    addBoth(dir.absolutePath());
    if (info.fileName().compare(QStringLiteral("result.json"), Qt::CaseInsensitive) == 0
        || info.fileName().compare(QStringLiteral("质控.json"), Qt::CaseInsensitive) == 0)
        add(info.absoluteFilePath());

    QDir cursor = dir;
    for (int i = 0; i < 4; ++i) {
        addBoth(cursor.absolutePath());
        add(cursor.filePath(QStringLiteral("02_seg/result.json")));
        addReportResults(cursor);
        // 打开的是底图文件时，分割结果常在兄弟目录里（02_fastsurfer/、02_seg/、03_quant/…），
        // 只枚举最近两层、且限制数量，避免从深层目录一路扫到 workspace 根。
        if (i < 2) {
            const QFileInfoList children =
                cursor.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
            int seen = 0;
            for (const QFileInfo &child : children) {
                if (++seen > 24)
                    break;
                addBoth(child.absoluteFilePath());
            }
        }
        if (!cursor.cdUp())
            break;
    }
    return paths;
}

void appendUniquePath(QStringList &files, const QString &path)
{
    if (path.isEmpty() || files.contains(path, Qt::CaseInsensitive))
        return;
    files.append(path);
}

QString preferredNiftiCompanion(const QDir &dir, const QString &npyPath)
{
    if (npyPath.isEmpty())
        return {};
    const QFileInfo npy(npyPath);
    const QString stem = npy.completeBaseName();
    const QStringList candidates{
        dir.filePath(stem + QStringLiteral(".nii.gz")),
        dir.filePath(stem + QStringLiteral(".nii")),
    };
    for (const QString &candidate : candidates) {
        const QString path = normalizedMedicalPath(candidate);
        if (QFileInfo::exists(path))
            return path;
    }
    return {};
}

QString resolveOverlayVolumePath(const QDir &dir, const QString &relative)
{
    QString path = joinResultRelative(dir, relative);
    if (path.isEmpty())
        return {};
    if (isNpyName(QFileInfo(path).fileName())) {
        const QString nifti = preferredNiftiCompanion(dir, path);
        if (!nifti.isEmpty())
            return nifti;
    }
    return path;
}

QString overlaySameGridPath(const QDir &dir, const QString &relative)
{
    // Keep the overlay pair on the same preprocess grid. Do not remap an npy
    // mask to a sibling NIfTI: that file is often xyz rather than DHW.
    return joinResultRelative(dir, relative);
}

QStringList overlayPairFromResult(const QJsonObject &overlay, const QDir &dir, QStringList *maskNames)
{
    QStringList pair;
    const QString imagePath = overlaySameGridPath(
        dir, overlay.value(QStringLiteral("image")).toString());
    const QString maskPath = overlaySameGridPath(
        dir, overlay.value(QStringLiteral("mask")).toString());
    if (!isVolumeName(QFileInfo(imagePath).fileName())
        || !isVolumeName(QFileInfo(maskPath).fileName()))
        return {};
    appendUniquePath(pair, imagePath);
    appendUniquePath(pair, maskPath);
    if (maskNames && !maskPath.isEmpty())
        maskNames->append(QFileInfo(maskPath).fileName());
    return pair;
}

QString displayPathString(const QJsonValue &value)
{
    if (value.isString())
        return value.toString().trimmed();
    if (value.isObject()) {
        const QJsonObject object = value.toObject();
        const QString path = object.value(QStringLiteral("path")).toString().trimmed();
        if (!path.isEmpty())
            return path;
        return object.value(QStringLiteral("npy")).toString().trimmed();
    }
    return {};
}

bool displayIsOriginalCt(const QJsonObject &image)
{
    const QString grid = image.value(QStringLiteral("grid")).toString().toLower();
    if (grid.contains(QLatin1String("original")))
        return true;
    const QString path = displayPathString(image);
    const QString name = QFileInfo(path).fileName();
    return isNiftiName(name) && !isNiftiMaskName(name)
        && (name.contains(QStringLiteral("底图"))
            || name.contains(QStringLiteral("_0000.nii"), Qt::CaseInsensitive));
}

// display.mask.labels 只接受「标签号 → 名字」的扁平对象，别的形状一律忽略。
QJsonObject maskLabelsFromDisplay(const QJsonObject &maskObject)
{
    const QJsonObject labels = maskObject.value(QStringLiteral("labels")).toObject();
    QJsonObject flat;
    for (auto it = labels.constBegin(); it != labels.constEnd(); ++it) {
        if (it.value().isString())
            flat.insert(it.key(), it.value());
        else if (it.value().isObject()) {
            const QJsonObject entry = it.value().toObject();
            const QString name = entry.value(QStringLiteral("zh")).toString(
                entry.value(QStringLiteral("name")).toString());
            if (!name.isEmpty())
                flat.insert(it.key(), name);
        }
    }
    return flat;
}

QStringList displayPairFromResult(const QJsonObject &root, const QDir &dir, QStringList *maskNames,
                                  QJsonObject *maskLabels = nullptr)
{
    const QJsonObject summary = root.value(QStringLiteral("summary")).toObject();
    const QJsonObject summaryDisplay = summary.value(QStringLiteral("display")).toObject();
    // 质控.json 把 display 放在根节点，result.json 放在 summary 下面，两者都要认。
    const QJsonObject display = summaryDisplay.isEmpty()
        ? root.value(QStringLiteral("display")).toObject() : summaryDisplay;

    const QJsonObject overlay = overlayObjectFromSummary(root);
    const QStringList overlayPair = overlayPairFromResult(overlay, dir, maskNames);
    if (overlayPair.size() >= 2) {
        if (maskLabels)
            *maskLabels = maskLabelsFromDisplay(display.value(QStringLiteral("mask")).toObject());
        return overlayPair;
    }

    const QJsonObject imageObj = display.value(QStringLiteral("image")).toObject();
    const QJsonObject maskObj = display.value(QStringLiteral("mask")).toObject();
    QString imageRel = displayPathString(imageObj);
    if (imageRel.isEmpty())
        imageRel = overlay.value(QStringLiteral("image")).toString();
    QString maskRel = displayPathString(maskObj);
    if (maskRel.isEmpty())
        maskRel = maskObj.value(QStringLiteral("npy")).toString();
    if (maskRel.isEmpty())
        maskRel = overlay.value(QStringLiteral("mask")).toString();
    const QString imagePath = overlaySameGridPath(dir, imageRel);
    const QString maskPath = overlaySameGridPath(dir, maskRel);
    QStringList pair;
    if (!isVolumeName(QFileInfo(imagePath).fileName())
        || !isVolumeName(QFileInfo(maskPath).fileName()))
        return {};
    appendUniquePath(pair, imagePath);
    appendUniquePath(pair, maskPath);
    if (maskNames && !maskPath.isEmpty())
        maskNames->append(QFileInfo(maskPath).fileName());
    if (maskLabels)
        *maskLabels = maskLabelsFromDisplay(display.value(QStringLiteral("mask")).toObject());
    return pair;
}

/// 一份掩膜自己的标签表：同目录 质控.json/result.json 里写明了它才认。
/// 一个病例目录里常常躺着好几个工具的分割结果，而 质控.json 只有一个：
/// 后端按掩膜文件名把每份 display 存在 displays 里，这里按键取，取不到再退回
/// 老的「display.mask 指向它才算」；别的掩膜宁可显示「标签 N」，也不能套别
/// 的部位器官名。
QJsonObject maskLabelsForMaskFile(const QString &maskPath)
{
    const QFileInfo maskInfo(maskPath);
    if (!maskInfo.isFile())
        return {};
    const QDir dir = maskInfo.absoluteDir();
    const QStringList jsonNames{
        QStringLiteral("质控.json"), QStringLiteral("qc.json"), QStringLiteral("result.json")
    };
    for (const QString &name : jsonNames) {
        const QJsonObject root = readJsonObjectFile(dir.filePath(name));
        if (root.isEmpty())
            continue;
        const QJsonObject archived =
            root.value(QStringLiteral("displays")).toObject().value(maskInfo.fileName()).toObject();
        if (!archived.isEmpty()) {
            const QJsonObject labels =
                maskLabelsFromDisplay(archived.value(QStringLiteral("mask")).toObject());
            if (!labels.isEmpty())
                return labels;
        }
        QStringList pairMaskNames;
        QJsonObject labels;
        const QStringList pair = displayPairFromResult(root, dir, &pairMaskNames, &labels);
        if (pair.size() < 2)
            continue;
        if (QFileInfo(pair.constLast()).fileName().compare(maskInfo.fileName(),
                                                          Qt::CaseInsensitive) == 0)
            return labels;
    }
    return {};
}

QStringList collectOverlayFromResults(const QFileInfo &info, QStringList *maskNames,
                                        QJsonObject *maskLabels = nullptr)
{
    if (info.isFile()) {
        const QString name = info.fileName().toLower();
        if (name != QStringLiteral("result.json") && !isVolumeName(name))
            return {};
    }
    // 打开的是具体影像（不是目录/result.json）时，质控只对「它自己写明的底图或掩膜」生效。
    QString openedVolumeName;
    const QString *openedFileName = nullptr;
    if (info.isFile() && isVolumeName(info.fileName().toLower())) {
        openedVolumeName = info.fileName();
        openedFileName = &openedVolumeName;
    }
    const QStringList jsonPaths = candidateResultJsonPaths(info);
    QStringList preferred;
    QStringList fallback;
    QStringList preferredMasks;
    QStringList fallbackMasks;
    QJsonObject preferredLabels;
    QJsonObject fallbackLabels;
    for (const QString &jsonPath : jsonPaths) {
        const QJsonObject root = readJsonObjectFile(jsonPath);
        if (root.isEmpty())
            continue;
        const QDir dir = QFileInfo(jsonPath).absoluteDir();
        QStringList names;
        QJsonObject labels;
        const QStringList pair = displayPairFromResult(root, dir, &names, &labels);
        if (pair.size() < 2)
            continue;
        // 用户点的是具体某个影像时，只有这份质控自己写明的底图/掩膜才配得上：
        // 否则同目录下另一个研究的质控会把它顶掉，连器官名都跟着串。
        if (openedFileName != nullptr) {
            const bool involved =
                QFileInfo(pair.constFirst()).fileName().compare(
                    *openedFileName, Qt::CaseInsensitive) == 0
                || QFileInfo(pair.constLast()).fileName().compare(
                       *openedFileName, Qt::CaseInsensitive) == 0;
            if (!involved)
                continue;
        }
        const bool preferSeg = root.value(QStringLiteral("skill")).toString()
                                   .contains(QStringLiteral("seg"), Qt::CaseInsensitive)
            || jsonPath.contains(QStringLiteral("02_seg"), Qt::CaseInsensitive);
        if (preferSeg) {
            preferred = pair;
            preferredMasks = names;
            preferredLabels = labels;
            break;
        }
        if (fallback.isEmpty()) {
            fallback = pair;
            fallbackMasks = names;
            fallbackLabels = labels;
        }
    }
    const QStringList files = !preferred.isEmpty() ? preferred : fallback;
    if (maskNames)
        *maskNames = !preferred.isEmpty() ? preferredMasks : fallbackMasks;
    if (maskLabels)
        *maskLabels = !preferred.isEmpty() ? preferredLabels : fallbackLabels;
    return files;
}

/// 目录里能交给阅片台的文件：体数据 / DICOM（含没有扩展名的 DICOM）。
/// 以前这里把目录下所有文件都算进去，混杂的 csv/json/html 也会进 manifest，
/// 查看器读到非影像条目就整块渲染不出来。
bool isMedicalContentName(const QString &path)
{
    const QFileInfo info(path);
    const QString name = info.fileName().toLower();
    if (name.isEmpty() || name.startsWith(QStringLiteral("._")))
        return false;
    if (isVolumeName(name) || isH5Name(name) || isMolstarName(name) || isJbrowseName(name))
        return true;
    if (nameHasAnySuffix(name, {QStringLiteral(".dcm"), QStringLiteral(".dicom"),
                                QStringLiteral(".ima")}))
        return true;
    // DICOM 经常没有扩展名：按文件头判断，别把同目录的 csv/json 也带进来
    return info.suffix().isEmpty();
}

QStringList collectMedicalFiles(const QFileInfo &info)
{
    QStringList files;
    QStringList overlayMaskNames;
    const QStringList overlay = collectOverlayFromResults(info, &overlayMaskNames);
    if (!overlay.isEmpty())
        return overlay;

    if (info.isDir()) {
        QDirIterator iterator(info.absoluteFilePath(), QDir::Files,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            const QString next = iterator.next();
            if (!isMedicalContentName(next))
                continue;
            const QString path = normalizedMedicalPath(next);
            if (!path.isEmpty() && !files.contains(path, Qt::CaseInsensitive))
                files.append(path);
        }
        files.sort(Qt::CaseInsensitive);
    } else {
        const QString path = normalizedMedicalPath(info.absoluteFilePath());
        files.append(path);
        const QString name = info.fileName().toLower();
        if (isJbrowseName(name)) {
            for (const QString &companion : genomeCompanionPaths(info)) {
                const QString extra = normalizedMedicalPath(companion);
                if (!extra.isEmpty() && !files.contains(extra, Qt::CaseInsensitive))
                    files.append(extra);
            }
        } else if (isVolumeName(name) && !isNiftiMaskName(info.fileName())) {
            for (const QString &companion : siblingNiftiPaths(info)) {
                if (isNiftiMaskName(QFileInfo(companion).fileName())
                    && !files.contains(companion, Qt::CaseInsensitive))
                    files.append(companion);
            }
        }
    }
    return files;
}

/// 分割/聚类/叠加这类派生物不是底图（先打开它只能看到一片标签色块）。
bool looksLikeVolumeProductName(const QString &fileName)
{
    const QString stem = volumeStemName(fileName).toLower();
    static const QRegularExpression re(
        QStringLiteral("supervoxel|cluster|overlay|_merge|_sm$|叠加"));
    return re.match(stem).hasMatch();
}

/// 原始强度图（T1/T2/CT/MR…）优先当底图。
bool looksLikeVolumeImageName(const QString &fileName)
{
    const QString stem = volumeStemName(fileName).toLower();
    static const QRegularExpression re(QStringLiteral(
        "(^|[_-])(t1|t2|t1w|t2w|flair|dwi|dce|ct|mr|us|pet|img|image|anat|原图|底图)([_-]|$)"));
    return re.match(stem).hasMatch();
}

/// 体数据目录只挂一张底图 + 同目录的掩膜兄弟；其余体数据由阅片台逐个打开。
/// 页面会把除底图以外的每个体数据当成掩膜按体素拆器官，几十个文件能直接拆死。
QStringList primaryVolumeFiles(const QStringList &files)
{
    QStringList volumes;
    for (const QString &path : files) {
        if (isVolumeName(QFileInfo(path).fileName()))
            volumes.append(path);
    }
    if (volumes.isEmpty())
        return files;

    auto usableAsBase = [](const QString &path) {
        const QString name = QFileInfo(path).fileName();
        return !isNiftiMaskName(name) && !looksLikeVolumeProductName(name);
    };
    QString base;
    for (const QString &path : volumes) {
        if (usableAsBase(path) && looksLikeVolumeImageName(QFileInfo(path).fileName())) {
            base = path;
            break;
        }
    }
    if (base.isEmpty()) {
        for (const QString &path : volumes) {
            if (usableAsBase(path)) {
                base = path;
                break;
            }
        }
    }
    if (base.isEmpty())
        return QStringList{volumes.first()};
    QStringList result{base};
    const QString baseDir = QFileInfo(base).absolutePath();
    for (const QString &path : volumes) {
        if (path == base)
            continue;
        if (QFileInfo(path).absolutePath() == baseDir
            && isNiftiMaskName(QFileInfo(path).fileName())) {
            result.append(path);
        }
    }
    return result;
}

QString directoryViewerMode(const QFileInfo &info)
{
    int dicom = 0, volume = 0, molstar = 0, jbrowse = 0, h5 = 0;
    QDirIterator iterator(info.absoluteFilePath(), QDir::Files, QDirIterator::Subdirectories);
    int seen = 0;
    while (iterator.hasNext() && seen < 400) {
        const QString name = QFileInfo(iterator.next()).fileName().toLower();
        ++seen;
        if (nameHasAnySuffix(name, {QStringLiteral(".dcm"), QStringLiteral(".dicom"),
                                    QStringLiteral(".ima")}))
            ++dicom;
        else if (isVolumeName(name))
            ++volume;
        else if (isMolstarName(name))
            ++molstar;
        else if (isJbrowseName(name))
            ++jbrowse;
        else if (isH5Name(name))
            ++h5;
    }
    if (h5 > 0 && h5 >= dicom && h5 >= molstar && h5 >= jbrowse && h5 >= volume)
        return QStringLiteral("h5wasm");
    if (jbrowse > 0 && jbrowse >= dicom && jbrowse >= molstar && jbrowse >= volume)
        return QStringLiteral("jbrowse");
    if (molstar > 0 && molstar >= dicom && molstar >= volume)
        return QStringLiteral("molstar");
    // 没有 DICOM 只有体数据：按体数据打开。以前统一走「序列」，页面会把
    // 除底图以外的每个体数据都当掩膜按体素拆器官，几十个文件直接拆不动。
    if (dicom == 0 && volume > 0)
        return QStringLiteral("volume");
    return QStringLiteral("series");
}

QString medicalViewerMode(const QFileInfo &info)
{
    if (info.isDir())
        return directoryViewerMode(info);

    const QString name = info.fileName().toLower();
    if (isH5Name(name))
        return QStringLiteral("h5wasm");

    if (isMolstarName(name))
        return QStringLiteral("molstar");

    if (isJbrowseName(name))
        return QStringLiteral("jbrowse");

    if (isNiftiName(name))
        return QStringLiteral("volume");

    if (name == QStringLiteral("result.json") || name.endsWith(QStringLiteral(".npy"))
        || isMgzName(name))
        return QStringLiteral("volume");

    const QString suffix = info.suffix().toLower();
    if (QStringList{QStringLiteral("dcm"), QStringLiteral("dicom"), QStringLiteral("ima")}
            .contains(suffix))
        return QStringLiteral("single");

    if (QStringList{QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
                    QStringLiteral("gif"), QStringLiteral("bmp"), QStringLiteral("webp"),
                    QStringLiteral("tif"), QStringLiteral("tiff")}.contains(suffix))
        return QStringLiteral("raster");

    // A DICOM object commonly has no extension. Let Cornerstone try it as a
    // single slice; an unsupported file will be reported by the viewer.
    return QStringLiteral("single");
}
}

QString ViewerHost::openDocument(const QString &localPath, bool readOnly, const QString &language)
{
    const QFileInfo info(localPath);
    if (!m_server.isListening()) {
        setLastError(QStringLiteral("Viewer 本地服务未运行"));
        return {};
    }
    if (!info.exists() || !info.isFile()) {
        setLastError(QStringLiteral("文件不存在：%1").arg(localPath));
        return {};
    }
    if (!QFileInfo(viewerRoot() + QStringLiteral("/index.html")).exists()) {
        setLastError(QStringLiteral("找不到 viewer-web/dist，请先构建前端"));
        return {};
    }

    m_currentPath = info.absoluteFilePath();
    m_medicalFiles.clear();
    m_medicalMaskNames.clear();
    m_medicalMaskLabelsByFile.clear();
    m_medicalMode = false;
    m_readOnly = readOnly;
    // Downloads (WeChat/browser) often arrive with the Windows ReadOnly bit.
    // Keep view-mode HTML on the real preview page, but still enter the editor
    // when the caller asked to edit. Saving later clears the attribute.
    if (!readOnly && !info.isWritable())
        QFile(info.absoluteFilePath()).setPermissions(
            info.permissions() | QFileDevice::WriteOwner | QFileDevice::WriteUser);
    m_language = language.isEmpty() ? QStringLiteral("zh-CN") : language;
    m_sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    ++m_nonce;
    setLastError({});

    const QString suffix = info.suffix().toLower();
    QUrl url;
    if (QStringList{QStringLiteral("md"), QStringLiteral("markdown"), QStringLiteral("txt")}.contains(suffix)) {
        url = QUrl(QStringLiteral("http://127.0.0.1:%1/markdown/index.html").arg(port()));
    } else if ((suffix == QStringLiteral("html") || suffix == QStringLiteral("htm")) && readOnly) {
        url = QUrl(QStringLiteral("http://127.0.0.1:%1/api/html/%2/%3")
                       .arg(port())
                       .arg(m_sessionId, QString::fromLatin1(QUrl::toPercentEncoding(info.fileName()))));
    } else {
        url = QUrl(QStringLiteral("http://127.0.0.1:%1/index.html").arg(port()));
    }
    QUrlQuery query;
    if (suffix != QStringLiteral("md") && suffix != QStringLiteral("markdown") && suffix != QStringLiteral("txt")
        && !((suffix == QStringLiteral("html") || suffix == QStringLiteral("htm")) && readOnly)) {
        query.addQueryItem(QStringLiteral("route"),
                           (suffix == QStringLiteral("html") || suffix == QStringLiteral("htm"))
                               ? QStringLiteral("htmlEditor")
                               : routeForPath(m_currentPath));
    }
    query.addQueryItem(QStringLiteral("language"), m_language);
    query.addQueryItem(QStringLiteral("session"), m_sessionId);
    url.setQuery(query);
    return url.toString();
}

QString ViewerHost::openMedicalImage(const QString &localPath)
{
    const QFileInfo info(localPath);
    if (!m_server.isListening()) {
        setLastError(QStringLiteral("Viewer 本地服务未运行"));
        return {};
    }
    if (!info.exists() || (!info.isFile() && !info.isDir())) {
        setLastError(QStringLiteral("影像文件或文件夹不存在：%1").arg(localPath));
        return {};
    }
    const QDir viewerDirectory(viewerRoot());
    const QString mode = medicalViewerMode(info);
    QString pagePrefix = QStringLiteral("cornerstone3d");
    QString page = QStringLiteral("index.html");
    if (mode == QStringLiteral("molstar")) {
        pagePrefix = QStringLiteral("molstar");
        page = QStringLiteral("index.html");
    } else if (mode == QStringLiteral("jbrowse")) {
        pagePrefix = QStringLiteral("jbrowse2");
        page = QStringLiteral("index.html");
    } else if (mode == QStringLiteral("h5wasm")) {
        pagePrefix = QStringLiteral("h5wasm");
        page = QStringLiteral("index.html");
    } else if (mode == QStringLiteral("raster")) {
        page = QStringLiteral("raster.html");
    }

    const QString requiredPage = viewerDirectory.filePath(pagePrefix + QLatin1Char('/') + page);
    if (!QFileInfo::exists(requiredPage)) {
        setLastError(QStringLiteral("找不到查看器资源：%1").arg(pagePrefix + QLatin1Char('/') + page));
        return {};
    }

    QStringList overlayMaskNames;
    QJsonObject overlayMaskLabels;
    QStringList overlayFiles;
    // Opening a PNG/JPEG must not pick up a sibling result.json overlay pair
    // (that pair is npy/nifti and would be served to <img>, which then fails).
    if (mode != QStringLiteral("raster"))
        overlayFiles = collectOverlayFromResults(info, &overlayMaskNames, &overlayMaskLabels);
    QStringList files;
    if (overlayFiles.isEmpty()) {
        files = collectMedicalFiles(info);
        // 只有「直接丢进来一个目录」时才需要猜底图；结果 json 里写明的
        // 底图/掩膜对（可能分处不同目录）原样保留。
        if (info.isDir() && mode == QStringLiteral("volume"))
            files = primaryVolumeFiles(files);
    } else {
        files = overlayFiles;
    }
    if (files.isEmpty()) {
        setLastError(QStringLiteral("影像文件夹为空：%1").arg(info.absoluteFilePath()));
        return {};
    }

    m_currentPath = info.absoluteFilePath();
    m_medicalFiles = files;
    m_medicalMaskNames = overlayMaskNames;
    m_medicalMaskLabelsByFile.clear();
    if (!overlayMaskLabels.isEmpty() && !overlayMaskNames.isEmpty())
        m_medicalMaskLabelsByFile.insert(overlayMaskNames.constFirst(), overlayMaskLabels);
    m_medicalViewerMode = mode;
    m_medicalMode = true;
    m_readOnly = true;
    m_language = QStringLiteral("zh-CN");
    m_sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    ++m_nonce;
    setLastError({});
    writeControlEndpoint();
    return medicalPageUrl(mode);
}

QString ViewerHost::addMedicalImage(const QString &localPath)
{
    // Cornerstone 影像会话也要支持「追加」：agent 先用底图开窗，再 add 分割掩膜，
    // 追加后重新加载同一 session，manifest 里就有底图 + mask 两个条目。
    // 注意 nii/npy/mgz 的 mode 是 volume，不是 cornerstone3d。
    const bool cornerstoneMode = m_medicalViewerMode == QStringLiteral("volume")
        || m_medicalViewerMode == QStringLiteral("single");
    const bool canMerge = m_medicalMode && !m_sessionId.isEmpty()
        && (m_medicalViewerMode == QStringLiteral("jbrowse") || cornerstoneMode);
    if (!canMerge)
        return openMedicalImage(localPath);

    const QFileInfo info(localPath);
    if (!info.exists() || (!info.isFile() && !info.isDir())) {
        setLastError(QStringLiteral("影像文件或文件夹不存在：%1").arg(localPath));
        return {};
    }

    QStringList extra = collectMedicalFiles(info);
    if (info.isDir() && m_medicalViewerMode == QStringLiteral("jbrowse")) {
        QStringList genomeOnly;
        for (const QString &path : extra) {
            if (isJbrowseName(QFileInfo(path).fileName().toLower()))
                genomeOnly.append(path);
        }
        extra = genomeOnly;
    } else if (cornerstoneMode) {
        // 体数据文件夹「追加」时同样只取一张底图 + 掩膜兄弟，别把几十个体数据
        // 一起塞进去（页面会把每个都按体素拆成器官 Mask）。
        if (info.isDir())
            extra = primaryVolumeFiles(extra);
        // 只拿到掩膜时把同目录底图一起带进来，否则查看器只能把掩膜当原图显示。
        QStringList tuned;
        for (const QString &path : extra) {
            if (isNiftiMaskName(QFileInfo(path).fileName())) {
                for (const QString &sibling : siblingNiftiPaths(QFileInfo(path))) {
                    if (!isNiftiMaskName(QFileInfo(sibling).fileName()))
                        tuned.append(sibling);
                }
            }
            tuned.append(path);
        }
        extra = tuned;
    }
    if (extra.isEmpty())
        return medicalPageUrl(m_medicalViewerMode);

    bool added = false;
    for (const QString &path : extra) {
        const QString normalized = normalizedMedicalPath(path);
        bool exists = false;
        for (const QString &current : m_medicalFiles) {
            if (sameMedicalPath(current, normalized)) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            m_medicalFiles.append(normalized);
            added = true;
        }
    }
    if (added)
        ++m_nonce;
    setLastError({});
    writeControlEndpoint();
    return medicalPageUrl(m_medicalViewerMode);
}

QString ViewerHost::medicalPageUrl(const QString &mode) const
{
    QString pagePrefix = QStringLiteral("cornerstone3d");
    QString page = QStringLiteral("index.html");
    if (mode == QStringLiteral("molstar")) {
        pagePrefix = QStringLiteral("molstar");
    } else if (mode == QStringLiteral("jbrowse")) {
        pagePrefix = QStringLiteral("jbrowse2");
    } else if (mode == QStringLiteral("h5wasm")) {
        pagePrefix = QStringLiteral("h5wasm");
    } else if (mode == QStringLiteral("raster")) {
        page = QStringLiteral("raster.html");
    }
    QUrl url(QStringLiteral("http://127.0.0.1:%1/%2/%3")
                 .arg(port())
                 .arg(pagePrefix)
                 .arg(page));
    QUrlQuery query;
    query.addQueryItem(QStringLiteral("session"), m_sessionId);
    query.addQueryItem(QStringLiteral("mode"), mode);
    query.addQueryItem(QStringLiteral("nonce"), QString::number(m_nonce));
    url.setQuery(query);
    return url.toString();
}

void ViewerHost::closeDocument()
{
    m_currentPath.clear();
    m_sessionId.clear();
    m_medicalFiles.clear();
    m_medicalMaskNames.clear();
    m_medicalMaskLabelsByFile.clear();
    m_medicalViewerMode.clear();
    m_medicalMode = false;
    m_readOnly = false;
    removeControlEndpoint();
}

bool ViewerHost::saveAsCurrent()
{
    if (m_currentPath.isEmpty())
        return false;
    const QFileInfo info(m_currentPath);
    const QString destination = QFileDialog::getSaveFileName(
        nullptr, QStringLiteral("另存为"), info.absoluteFilePath(),
        QStringLiteral("%1 (*.%2);;所有文件 (*.*)").arg(info.suffix().toUpper(), info.suffix()));
    if (destination.isEmpty())
        return false;
    QFile source(m_currentPath);
    if (!source.open(QIODevice::ReadOnly)) {
        setLastError(source.errorString());
        return false;
    }
    return writeBytes(destination, source.readAll());
}

void ViewerHost::acceptConnection()
{
    while (QTcpSocket *socket = m_server.nextPendingConnection()) {
        socket->setProperty("viewerRequest", QByteArray());
        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() { readRequest(socket); });
        connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
    }
}

void ViewerHost::readRequest(QTcpSocket *socket)
{
    QByteArray buffer = socket->property("viewerRequest").toByteArray();
    buffer += socket->readAll();
    const int headerEnd = buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        socket->setProperty("viewerRequest", buffer);
        return;
    }
    int contentLength = 0;
    const QList<QByteArray> headers = buffer.left(headerEnd).split('\n');
    for (QByteArray header : headers) {
        header = header.trimmed();
        if (header.toLower().startsWith("content-length:"))
            contentLength = header.mid(header.indexOf(':') + 1).trimmed().toInt();
    }
    if (contentLength < 0 || contentLength > kMaximumEventBodyBytes) {
        respond(socket, 400, "text/plain", "Request body is too large");
        return;
    }
    if (buffer.size() < headerEnd + 4 + contentLength) {
        socket->setProperty("viewerRequest", buffer);
        return;
    }
    socket->setProperty("viewerRequest", QByteArray());
    handleRequest(socket, buffer.left(headerEnd + 4 + contentLength));
}

void ViewerHost::handleRequest(QTcpSocket *socket, const QByteArray &request)
{
    const int lineEnd = request.indexOf("\r\n");
    const int headerEnd = request.indexOf("\r\n\r\n");
    if (lineEnd < 0 || headerEnd < 0) {
        respond(socket, 400, "text/plain", "Bad request");
        return;
    }
    const QList<QByteArray> parts = request.left(lineEnd).split(' ');
    if (parts.size() < 2) {
        respond(socket, 400, "text/plain", "Bad request");
        return;
    }
    const QByteArray method = parts.at(0);
    const QUrl url = QUrl::fromEncoded(parts.at(1));
    const QByteArray body = request.mid(headerEnd + 4);

    // Agent control channel: POST /api/viewer {"action": ..., "args": {...}}
    // with the per-session token in X-Viewer-Token. Routes to QML, which owns
    // the actual viewer widget, and answers when replyControl() is called.
    if (method == "POST" && url.path() == QStringLiteral("/api/viewer")) {
        handleControl(socket, request, body);
        return;
    }

      if (method == "OPTIONS") {
          respond(socket, 204, "text/plain", {});
          return;
      }
      const QString htmlPrefix = QStringLiteral("/api/html/") + m_sessionId + QLatin1Char('/');
      const QString htmlPrefixNoSlash = htmlPrefix.chopped(1);
      if (method == "GET" && !m_sessionId.isEmpty()
          && (url.path().startsWith(htmlPrefix) || url.path() == htmlPrefixNoSlash)) {
          QString relative = QDir::cleanPath(url.path().mid(htmlPrefix.size()));
          // <base href=".../session/"> makes in-page #anchors hit this directory
          // URL. Serve the current HTML file instead of 403'ing the folder.
          if (relative.isEmpty() || relative == QLatin1String("."))
              relative = QFileInfo(m_currentPath).fileName();
          const QDir root(QFileInfo(m_currentPath).absolutePath());
          const QString path = QDir::fromNativeSeparators(
              QFileInfo(root.filePath(relative)).absoluteFilePath());
          const QString rootPath = QDir::fromNativeSeparators(
              QFileInfo(root.absolutePath()).absoluteFilePath()) + QLatin1Char('/');
          if (relative.startsWith(QStringLiteral(".."))
              || !path.startsWith(rootPath, Qt::CaseInsensitive)) {
              qWarning().noquote() << "[ViewerHost] 403 html" << url.path() << relative << path;
              respond(socket, 403, "text/plain", "Forbidden");
              return;
          }
          QFile file(path);
          if (!file.open(QIODevice::ReadOnly)) {
              respond(socket, 404, "text/plain", "Not found");
              return;
          }
          QByteArray content = file.readAll();
          // Serve HTML as a real document URL. Unlike setHtml(), this gives
          // relative resources and parser-inserted scripts normal browser timing.
          if (path.endsWith(QStringLiteral(".html"), Qt::CaseInsensitive)
              || path.endsWith(QStringLiteral(".htm"), Qt::CaseInsensitive)) {
              const QString baseUrl = QStringLiteral("http://127.0.0.1:%1/api/html/%2/")
                  .arg(port()).arg(m_sessionId);
              content = withDocumentBase(content, baseUrl.toUtf8());
              content = expandLegacyCssInset(content);
              content = withHtmlCompat(content);
          } else if (path.endsWith(QStringLiteral(".css"), Qt::CaseInsensitive)) {
              content = expandLegacyCssInset(content);
          }
          respond(socket, 200, contentTypeForPath(path).toLatin1(), content,
                  {{"Cache-Control", "no-store"}});
          return;
      }
      if (method == "GET" && url.path() == QStringLiteral("/api/medical/manifest")) {
          const QUrlQuery query(url);
          if (!m_medicalMode || m_sessionId.isEmpty()
              || query.queryItemValue(QStringLiteral("session")) != m_sessionId) {
              respond(socket, 403, "text/plain", "Forbidden");
              return;
          }
          respondJson(socket, 200, medicalManifest());
          return;
      }
      if ((method == "GET" || method == "HEAD")
          && url.path() == QStringLiteral("/api/medical/file")) {
          const QUrlQuery query(url);
          bool validIndex = false;
          const int index = query.queryItemValue(QStringLiteral("index")).toInt(&validIndex);
          if (!m_medicalMode || m_sessionId.isEmpty()
              || query.queryItemValue(QStringLiteral("session")) != m_sessionId
              || !validIndex || index < 0 || index >= m_medicalFiles.size()) {
              respond(socket, 403, "text/plain", "Forbidden");
              return;
          }

          const QString localPath = m_medicalFiles.at(index);
          const QFileInfo info(localPath);
          const QByteArray disposition = "inline; filename*=UTF-8''"
              + QUrl::toPercentEncoding(info.fileName());
          respondLocalFile(socket, request, localPath,
                           contentTypeForPath(localPath).toLatin1(),
                           {{"Content-Disposition", disposition}},
                           method == "HEAD");
          return;
      }
      if ((method == "GET" || method == "HEAD")
          && url.path().startsWith(QStringLiteral("/api/document"))) {
        const QUrlQuery query(url);
        if (m_currentPath.isEmpty() || query.queryItemValue(QStringLiteral("session")) != m_sessionId) {
            respond(socket, 403, "text/plain", "Forbidden");
            return;
        }
        respondLocalFile(socket, request, m_currentPath,
                         contentTypeForPath(m_currentPath).toLatin1(),
                         {{"Content-Disposition", "inline"}},
                         method == "HEAD");
        return;
    }
    if (method == "POST" && url.path() == QStringLiteral("/api/events")) {
        const QUrlQuery query(url);
        if (m_sessionId.isEmpty()
            || query.queryItemValue(QStringLiteral("session")) != m_sessionId) {
            respond(socket, 403, "text/plain", "Forbidden");
            return;
        }
        handleEvent(socket, body);
        return;
    }
    if (method != "GET") {
        respond(socket, 405, "text/plain", "Method not allowed");
        return;
    }

    QString relative = url.path();
    if (relative == QStringLiteral("/"))
        relative = QStringLiteral("/index.html");
    relative = QDir::cleanPath(relative.mid(1));
    if (relative.startsWith(QStringLiteral(".."))) {
        respond(socket, 403, "text/plain", "Forbidden");
        return;
    }
    const QDir root(viewerRoot());
    QString path = QDir::fromNativeSeparators(
        QFileInfo(root.filePath(relative)).absoluteFilePath());
    const QString rootPath = QDir::fromNativeSeparators(
        QFileInfo(root.absolutePath()).absoluteFilePath()) + QLatin1Char('/');
    if (!path.startsWith(rootPath, Qt::CaseInsensitive)) {
        respond(socket, 403, "text/plain", "Forbidden");
        return;
    }
    // The Cornerstone webpack build keeps its public path at "/". Resolve
    // those worker/chunk requests from the namespaced copy as a fallback while
    // keeping the normal viewer-web assets and routes unchanged.
    if (!QFileInfo::exists(path)) {
        const QString cornerstonePath = QDir::fromNativeSeparators(
            QFileInfo(root.filePath(QStringLiteral("cornerstone3d/") + relative))
                .absoluteFilePath());
        if (cornerstonePath.startsWith(rootPath, Qt::CaseInsensitive)
            && QFileInfo::exists(cornerstonePath)) {
            path = cornerstonePath;
        }
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        // Edit-mode / history may navigate to the document file name
        // (e.g. /foo.pptx) or a client route (/ppt). Those are not viewer-web
        // assets; keep the SPA shell so the editor can boot.
        const QString suffix = QFileInfo(relative).suffix().toLower();
        static const QStringList assetSuffixes{
            QStringLiteral("js"), QStringLiteral("mjs"), QStringLiteral("css"),
            QStringLiteral("map"), QStringLiteral("json"), QStringLiteral("wasm"),
            QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
            QStringLiteral("gif"), QStringLiteral("svg"), QStringLiteral("webp"),
            QStringLiteral("woff"), QStringLiteral("woff2"), QStringLiteral("ttf"),
            QStringLiteral("eot"), QStringLiteral("ico"), QStringLiteral("html")
        };
        const QString spaIndex = QDir::fromNativeSeparators(
            QFileInfo(root.filePath(QStringLiteral("index.html"))).absoluteFilePath());
        if (spaIndex.startsWith(rootPath, Qt::CaseInsensitive)
            && QFileInfo::exists(spaIndex)
            && !assetSuffixes.contains(suffix)) {
            file.setFileName(spaIndex);
        }
        if (!file.open(QIODevice::ReadOnly)) {
            qWarning().noquote() << "[ViewerHost] 404" << url.path() << path;
            respond(socket, 404, "text/plain", "Not found");
            return;
        }
        path = spaIndex;
        relative = QStringLiteral("index.html");
    }
      QByteArray responseBody = file.readAll();
      if (relative == QStringLiteral("markdown/index.html"))
          responseBody.replace("{{baseUrl}}", "/markdown");
      const bool isMutableViewerResource = relative == QStringLiteral("index.html")
          || relative == QStringLiteral("cornerstone3d/index.html")
          || relative == QStringLiteral("webgl-compat.js")
          || relative == QStringLiteral("webgl2-compat.js")
          || relative == QStringLiteral("cornerstone3d/webgl2-compat.js")
          // 查看器 JS（bundle.stripdel01.js 等）会随客户端一起更新，不能挂
          // 1 小时的强缓存：否则换了 bundle 页面还在跑旧代码（2026-11-18 踩过，
          // 表现为"Mask 名字修了但界面没变"）。本地服务，每次都读盘代价可忽略。
          || relative.endsWith(QStringLiteral(".js"), Qt::CaseInsensitive)
          || relative.startsWith(QStringLiteral("h5wasm/"))
          || relative.startsWith(QStringLiteral("markdown/"))
          || relative.startsWith(QStringLiteral("pptist/"))
          || relative == QStringLiteral("html/index.html");
      respond(socket, 200, contentTypeForPath(path).toLatin1(), responseBody, {
        {"Cache-Control", isMutableViewerResource ? "no-store" : "public, max-age=3600"}
    });
}

void ViewerHost::handleEvent(QTcpSocket *socket, const QByteArray &body)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        respondJson(socket, 400, {{QStringLiteral("error"), parseError.errorString()}});
        return;
    }
    const QJsonObject message = document.object();
    const QString type = message.value(QStringLiteral("type")).toString();
    const QJsonValue content = message.value(QStringLiteral("content"));
    QJsonArray events;

    if (type == QStringLiteral("init")) {
        events.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("open")},
                                  {QStringLiteral("content"), openPayload()}});
    } else if (type == QStringLiteral("images")) {
        const QFileInfo fileInfo(m_currentPath);
        const QString suffix = fileInfo.suffix().toLower();
        const QJsonObject image{
            {QStringLiteral("src"), QStringLiteral("/api/document?session=")
                + m_sessionId + QStringLiteral("&nonce=")
                + QString::number(m_nonce)},
            {QStringLiteral("title"), fileInfo.fileName()},
            {QStringLiteral("ext"), QStringLiteral(".") + suffix},
        };
        events.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("images")},
                                  {QStringLiteral("content"), QJsonObject{
                                      {QStringLiteral("images"), QJsonArray{image}},
                                      {QStringLiteral("current"), 0},
                                  }}});
    } else if (type == QStringLiteral("change")) {
        emit documentChanged();
    } else if (type == QStringLiteral("save") || type == QStringLiteral("doSave")) {
        const QString suffix = QFileInfo(m_currentPath).suffix().toLower();
        const bool plainText = QStringList{QStringLiteral("md"), QStringLiteral("markdown"),
                                           QStringLiteral("txt"), QStringLiteral("svg")}.contains(suffix);
        const QByteArray bytes = eventContentToByteArray(content, plainText);
        if (m_currentPath.isEmpty() || m_readOnly || (!plainText && bytes.isEmpty())) {
            respondJson(socket, 403, {{QStringLiteral("error"), QStringLiteral("Document is read-only or empty")}});
            return;
        }
        if (!writeBytes(m_currentPath, bytes)) {
            respondJson(socket, 500, {{QStringLiteral("error"), m_lastError}});
            return;
        }
        events.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("saveDone")}});
    } else if (type == QStringLiteral("saveAs")) {
        const QJsonObject saveAs = content.toObject();
        const QByteArray bytes = jsonBytesToByteArray(saveAs.value(QStringLiteral("content")));
        if (bytes.isEmpty()) {
            respondJson(socket, 400, {{QStringLiteral("error"), QStringLiteral("No document data to save")}});
            return;
        }
        QString extension = saveAs.value(QStringLiteral("ext")).toString();
        if (extension.startsWith(QLatin1Char('.')))
            extension.remove(0, 1);
        const QFileInfo current(m_currentPath);
        const QString suggested = current.absolutePath() + QDir::separator()
            + current.completeBaseName() + (extension.isEmpty() ? QString() : QStringLiteral(".") + extension);
        const QString destination = QFileDialog::getSaveFileName(nullptr, QStringLiteral("另存为"), suggested);
        if (destination.isEmpty()) {
            events.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("saveCanceled")}});
        } else if (!writeBytes(destination, bytes)) {
            respondJson(socket, 500, {{QStringLiteral("error"), m_lastError}});
            return;
        } else {
            events.append(QJsonObject{{QStringLiteral("type"), QStringLiteral("saveDone")}});
        }
    } else if (type == QStringLiteral("openDefault")) {
        if (m_currentPath.isEmpty()
            || !QDesktopServices::openUrl(QUrl::fromLocalFile(m_currentPath))) {
            respondJson(socket, 500, {{QStringLiteral("error"), QStringLiteral("无法使用本地默认软件打开文件")}});
            return;
        }
    } else if (type == QStringLiteral("openExternal")) {
        QDesktopServices::openUrl(QUrl(content.toString()));
    }

    emit viewerEvent(type, content.toVariant());
    respondJson(socket, 200, {{QStringLiteral("events"), events}});
}

void ViewerHost::respond(QTcpSocket *socket, int statusCode, const QByteArray &contentType,
                         const QByteArray &body,
                         const QList<QPair<QByteArray, QByteArray>> &headers)
{
    QByteArray response = "HTTP/1.1 " + QByteArray::number(statusCode) + ' ' + statusText(statusCode) + "\r\n";
    response += "Content-Type: " + contentType + "\r\n";
    bool hasContentLength = false;
    for (const auto &header : headers) {
        if (header.first.compare("Content-Length", Qt::CaseInsensitive) == 0)
            hasContentLength = true;
    }
    if (!hasContentLength)
        response += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    response += "Access-Control-Allow-Origin: *\r\n";
    response += "Access-Control-Allow-Headers: *\r\n";
    response += "Access-Control-Allow-Methods: GET, HEAD, POST, OPTIONS\r\n";
    response += "Access-Control-Expose-Headers: Accept-Ranges, Content-Range, Content-Length, Content-Disposition\r\n";
    response += "Cross-Origin-Resource-Policy: cross-origin\r\n";
    response += "Cross-Origin-Embedder-Policy: unsafe-none\r\n";
    response += "Connection: close\r\n";
    for (const auto &header : headers)
        response += header.first + ": " + header.second + "\r\n";
    response += "\r\n";
    response += body;
    socket->write(response);
    socket->disconnectFromHost();
}

void ViewerHost::respondLocalFile(QTcpSocket *socket, const QByteArray &request,
                                 const QString &localPath, const QByteArray &contentType,
                                 const QList<QPair<QByteArray, QByteArray>> &extraHeaders,
                                 bool headOnly)
{
    QFile file(localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        respond(socket, 404, "text/plain", "File not found");
        return;
    }
    const qint64 fileSize = file.size();
    const int headerEnd = request.indexOf("\r\n\r\n");
    const ByteRange range = parseByteRange(headerEnd >= 0 ? request.left(headerEnd) : request);

    QList<QPair<QByteArray, QByteArray>> headers = extraHeaders;
    headers.append({QByteArrayLiteral("Accept-Ranges"), QByteArrayLiteral("bytes")});
    headers.append({QByteArrayLiteral("Cache-Control"), QByteArrayLiteral("no-store")});

    if (range.specified) {
        const qint64 start = range.start;
        qint64 end = range.end < 0 ? fileSize - 1 : range.end;
        if (start >= fileSize || fileSize <= 0 || end < start) {
            headers.append({QByteArrayLiteral("Content-Range"),
                            QByteArrayLiteral("bytes */") + QByteArray::number(fileSize)});
            respond(socket, 416, "text/plain", "Range Not Satisfiable", headers);
            return;
        }
        end = qMin(end, fileSize - 1);
        const qint64 length = end - start + 1;
        headers.append({QByteArrayLiteral("Content-Range"),
                        QByteArrayLiteral("bytes ") + QByteArray::number(start) + '-'
                            + QByteArray::number(end) + '/' + QByteArray::number(fileSize)});
        if (headOnly) {
            headers.append({QByteArrayLiteral("Content-Length"), QByteArray::number(length)});
            respond(socket, 206, contentType, {}, headers);
            return;
        }
        if (!file.seek(start)) {
            respond(socket, 500, "text/plain", "Unable to seek file");
            return;
        }
        respond(socket, 206, contentType, file.read(length), headers);
        return;
    }

    if (headOnly) {
        headers.append({QByteArrayLiteral("Content-Length"), QByteArray::number(fileSize)});
        respond(socket, 200, contentType, {}, headers);
        return;
    }
    respond(socket, 200, contentType, file.readAll(), headers);
}

void ViewerHost::respondJson(QTcpSocket *socket, int statusCode, const QJsonObject &object)
{
    respond(socket, statusCode, "application/json; charset=utf-8",
            QJsonDocument(object).toJson(QJsonDocument::Compact));
}

QByteArray ViewerHost::headerValue(const QByteArray &request, const QByteArray &name) const
{
    const int headerEnd = request.indexOf("\r\n\r\n");
    const QByteArray head = headerEnd >= 0 ? request.left(headerEnd) : request;
    const QByteArray lowerName = name.toLower() + ':';
    const QList<QByteArray> lines = head.split('\n');
    for (const QByteArray &raw : lines) {
        const QByteArray line = raw.trimmed();
        if (line.toLower().startsWith(lowerName))
            return line.mid(lowerName.size()).trimmed();
    }
    return {};
}

void ViewerHost::handleControl(QTcpSocket *socket, const QByteArray &request,
                               const QByteArray &body)
{
    if (!m_medicalMode || m_sessionId.isEmpty()) {
        respondJson(socket, 409,
                    {{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("no_medical_viewer")},
                     {QStringLiteral("message"), QStringLiteral("No medical viewer is open.")}});
        return;
    }
    if (headerValue(request, "x-viewer-token") != m_sessionId.toUtf8()) {
        respondJson(socket, 403,
                    {{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("bad_token")},
                     {QStringLiteral("message"),
                      QStringLiteral("X-Viewer-Token does not match the active session.")}});
        return;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        respondJson(socket, 400,
                    {{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("bad_request")},
                     {QStringLiteral("message"), QStringLiteral("Body must be a JSON object.")}});
        return;
    }
    const QJsonObject object = document.object();
    const QString action = object.value(QStringLiteral("action")).toString().trimmed();
    if (action.isEmpty()) {
        respondJson(socket, 400,
                    {{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("bad_request")},
                     {QStringLiteral("message"), QStringLiteral("Missing action.")}});
        return;
    }

    const QString requestId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_pendingControls.insert(requestId, socket);
    connect(socket, &QTcpSocket::disconnected, this, [this, requestId]() {
        m_pendingControls.remove(requestId);
    });
    // A viewer command should be near-instant. Never leave the HTTP client hanging.
    QTimer::singleShot(15000, this, [this, requestId]() {
        const auto it = m_pendingControls.find(requestId);
        if (it == m_pendingControls.end())
            return;
        QTcpSocket *pending = it.value();
        m_pendingControls.erase(it);
        respondJson(pending, 504,
                    {{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("timeout")},
                     {QStringLiteral("message"),
                      QStringLiteral("The viewer did not answer within 15 s.")}});
    });
    emit controlRequest(requestId, action, object.value(QStringLiteral("args")).toObject());
}

void ViewerHost::replyControl(const QString &requestId, bool ok, const QJsonObject &payload)
{
    const auto it = m_pendingControls.find(requestId);
    if (it == m_pendingControls.end())
        return;
    QTcpSocket *socket = it.value();
    m_pendingControls.erase(it);
    QJsonObject out = payload;
    out.insert(QStringLiteral("ok"), ok);
    respondJson(socket, 200, out);
}

QString ViewerHost::controlEndpointPath() const
{
    QString base = qEnvironmentVariable("LOCALAPPDATA");
    if (base.isEmpty())
        base = QDir::tempPath();
    return QDir::fromNativeSeparators(base)
           + QStringLiteral("/MedClaw/viewer/endpoint.json");
}

QString ViewerHost::newScreenshotPath() const
{
    const QString dir =
        QFileInfo(controlEndpointPath()).absolutePath() + QStringLiteral("/shots");
    QDir().mkpath(dir);
    return dir + QLatin1Char('/')
           + QUuid::createUuid().toString(QUuid::WithoutBraces)
           + QStringLiteral(".png");
}

void ViewerHost::writeControlEndpoint()
{
    if (!m_medicalMode || m_sessionId.isEmpty()) {
        removeControlEndpoint();
        return;
    }
    const QString path = controlEndpointPath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    const QJsonObject object{
        {QStringLiteral("port"), static_cast<int>(port())},
        {QStringLiteral("token"), m_sessionId},
        {QStringLiteral("path"), m_currentPath},
        {QStringLiteral("viewer"), m_medicalViewerMode},
        {QStringLiteral("pid"), static_cast<qint64>(QCoreApplication::applicationPid())},
        {QStringLiteral("updated"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
    };
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(object).toJson(QJsonDocument::Compact));
    file.commit();
}

void ViewerHost::removeControlEndpoint()
{
    const QString path = controlEndpointPath();
    if (QFileInfo::exists(path))
        QFile::remove(path);
}

void ViewerHost::setLastError(const QString &message)
{
    if (m_lastError == message)
        return;
    m_lastError = message;
    emit lastErrorChanged();
}

QString ViewerHost::routeForPath(const QString &path) const
{
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (QStringList{QStringLiteral("docx"), QStringLiteral("dotx")}.contains(suffix)) return QStringLiteral("word");
    if (QStringList{QStringLiteral("xls"), QStringLiteral("xlsx"), QStringLiteral("xlsm"), QStringLiteral("ods"), QStringLiteral("csv"), QStringLiteral("tsv")}.contains(suffix)) return QStringLiteral("excel");
    if (QStringList{QStringLiteral("pptx"), QStringLiteral("pptm")}.contains(suffix)) return QStringLiteral("ppt");
    if (QStringList{QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"), QStringLiteral("gif"), QStringLiteral("bmp"), QStringLiteral("webp"), QStringLiteral("tif"), QStringLiteral("tiff"), QStringLiteral("heic"), QStringLiteral("heif")}.contains(suffix)) return QStringLiteral("image");
    if (suffix == QStringLiteral("svg")) return QStringLiteral("svg");
    if (QStringList{QStringLiteral("zip"), QStringLiteral("7z"), QStringLiteral("rar"), QStringLiteral("tar"), QStringLiteral("tgz")}.contains(suffix)) return QStringLiteral("zip");
    if (QStringList{QStringLiteral("ttf"), QStringLiteral("otf"), QStringLiteral("woff"), QStringLiteral("woff2")}.contains(suffix)) return QStringLiteral("font");
    if (suffix == QStringLiteral("epub")) return QStringLiteral("epub");
    if (suffix == QStringLiteral("icns")) return QStringLiteral("icns");
    if (suffix == QStringLiteral("psd")) return QStringLiteral("psd");
    if (suffix == QStringLiteral("xmind")) return QStringLiteral("xmind");
    if (suffix == QStringLiteral("parquet")) return QStringLiteral("parquet");
    if (QStringList{QStringLiteral("log"), QStringLiteral("json"), QStringLiteral("dat"),
                    QStringLiteral("xml"), QStringLiteral("hl7"), QStringLiteral("fastq")}.contains(suffix))
        return QStringLiteral("textData");
    return QStringLiteral("webUnsupported");
}

QString ViewerHost::contentTypeForPath(const QString &path) const
{
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QStringLiteral("html") || suffix == QStringLiteral("htm")) return QStringLiteral("text/html; charset=utf-8");
    if (suffix == QStringLiteral("js")) return QStringLiteral("text/javascript; charset=utf-8");
    if (suffix == QStringLiteral("css")) return QStringLiteral("text/css; charset=utf-8");
    if (suffix == QStringLiteral("json")) return QStringLiteral("application/json; charset=utf-8");
    if (suffix == QStringLiteral("svg")) return QStringLiteral("image/svg+xml");
    if (suffix == QStringLiteral("png")) return QStringLiteral("image/png");
    if (QStringList{QStringLiteral("jpg"), QStringLiteral("jpeg")}.contains(suffix)) return QStringLiteral("image/jpeg");
    if (suffix == QStringLiteral("gif")) return QStringLiteral("image/gif");
    if (suffix == QStringLiteral("wasm")) return QStringLiteral("application/wasm");
    if (QStringList{QStringLiteral("pdb"), QStringLiteral("ent"), QStringLiteral("cif"),
                    QStringLiteral("mmcif"), QStringLiteral("mol"), QStringLiteral("mol2"),
                    QStringLiteral("sdf"), QStringLiteral("xyz"), QStringLiteral("gro")}
            .contains(suffix))
        return QStringLiteral("chemical/x-pdb");
    if (QStringList{QStringLiteral("fa"), QStringLiteral("fasta"), QStringLiteral("fna"),
                    QStringLiteral("faa"), QStringLiteral("gff"), QStringLiteral("gff3"),
                    QStringLiteral("gtf"), QStringLiteral("bed"), QStringLiteral("vcf"),
                    QStringLiteral("sam")}.contains(suffix))
        return QStringLiteral("text/plain; charset=utf-8");
    if (suffix == QStringLiteral("woff2")) return QStringLiteral("font/woff2");
    if (suffix == QStringLiteral("pdf")) return QStringLiteral("application/pdf");
    if (QStringList{QStringLiteral("h5"), QStringLiteral("h5ad"),
                    QStringLiteral("hdf5"), QStringLiteral("hdf")}.contains(suffix))
        return QStringLiteral("application/x-hdf5");
    if (QStringList{QStringLiteral("dcm"), QStringLiteral("dicom"), QStringLiteral("ima")}
            .contains(suffix)) return QStringLiteral("application/dicom");
    return QStringLiteral("application/octet-stream");
}

QString ViewerHost::viewerRoot() const
{
    if (!m_viewerRootOverride.isEmpty())
        return m_viewerRootOverride;

    const QDir appDir(QCoreApplication::applicationDirPath());
    // Accept both supported release layouts. Some installers copy dist itself,
    // while others copy its contents into viewer-web.
    const QStringList candidates{
        appDir.absoluteFilePath(QStringLiteral("viewer-web")),
        appDir.absoluteFilePath(QStringLiteral("viewer-web/dist")),
        appDir.absoluteFilePath(QStringLiteral("../release/viewer-web")),
        appDir.absoluteFilePath(QStringLiteral("../release/viewer-web/dist")),
        appDir.absoluteFilePath(QStringLiteral("../viewer-web/dist")),
        appDir.absoluteFilePath(QStringLiteral("../../viewer-web/dist")),
    };
    for (const QString &candidate : candidates) {
        if (QFileInfo(candidate + QStringLiteral("/index.html")).exists())
            return candidate;
    }
    // Preserve a useful path in the error message even when no candidate exists.
    return candidates.constFirst();
}

QJsonObject ViewerHost::medicalManifest() const
{
    const QFileInfo source(m_currentPath);
    const QDir root = source.isDir() ? QDir(source.absoluteFilePath()) : QDir();
    QJsonArray files;
    for (int index = 0; index < m_medicalFiles.size(); ++index) {
        const QFileInfo info(m_medicalFiles.at(index));
        if (!info.exists() || !info.isFile())
            continue;
        QString relativePath = info.fileName();
        if (source.isDir())
            relativePath = QDir::fromNativeSeparators(root.relativeFilePath(info.absoluteFilePath()));
        const QString fileUrl = QStringLiteral("/api/medical/file?session=%1&index=%2&nonce=%3")
            .arg(m_sessionId).arg(index).arg(m_nonce);
        const bool isMask = m_medicalMaskNames.contains(info.fileName(), Qt::CaseInsensitive)
            || isNiftiMaskName(info.fileName());
        QJsonObject entry{
            {QStringLiteral("name"), info.fileName()},
            {QStringLiteral("relativePath"), relativePath},
            {QStringLiteral("url"), fileUrl},
            {QStringLiteral("mime"), contentTypeForPath(info.absoluteFilePath())},
            {QStringLiteral("size"), info.size()},
            {QStringLiteral("modifiedAt"), info.lastModified().toMSecsSinceEpoch()},
            {QStringLiteral("role"), isMask ? QStringLiteral("mask") : QStringLiteral("image")}
        };
        // 标签号 → 名字随清单下发（按文件对号），页面据此纠正内置器官表猜出来的名字。
        // 一个目录里混着几个工具的分割时，绝不能把别人的器官表盖到这份掩膜上。
        if (isMask) {
            QJsonObject labels = m_medicalMaskLabelsByFile.value(info.fileName());
            if (labels.isEmpty())
                labels = maskLabelsForMaskFile(info.absoluteFilePath());
            if (!labels.isEmpty())
                entry.insert(QStringLiteral("labels"), labels);
        }
        files.append(entry);
    }
    return QJsonObject{
        {QStringLiteral("files"), files},
        {QStringLiteral("source"), source.fileName()},
        {QStringLiteral("session"), m_sessionId}
    };
}

QJsonObject ViewerHost::openPayload() const
{
    const QFileInfo fileInfo(m_currentPath);
    const QString suffix = fileInfo.suffix().toLower();
    if (suffix == QStringLiteral("svg")) {
        QFile file(m_currentPath);
        QString content;
        QString error;
        if (file.open(QIODevice::ReadOnly))
            content = QString::fromUtf8(file.readAll());
        else
            error = file.errorString();
        return {
            {QStringLiteral("path"), m_currentPath},
            {QStringLiteral("content"), content},
            {QStringLiteral("scheme"), QStringLiteral("file")},
            {QStringLiteral("error"), error},
            {QStringLiteral("readOnly"), m_readOnly},
        };
    }
    if (QStringList{QStringLiteral("md"), QStringLiteral("markdown"), QStringLiteral("txt")}.contains(suffix)) {
        QFile file(m_currentPath);
        QString content;
        if (file.open(QIODevice::ReadOnly))
            content = QString::fromUtf8(file.readAll());
        return {
            {QStringLiteral("content"), content},
            {QStringLiteral("rootPath"), QStringLiteral("/markdown")},
            {QStringLiteral("workspaceBaseUrl"), QStringLiteral("/api/html/") + m_sessionId + QLatin1Char('/')},
            {QStringLiteral("documentCacheId"), m_sessionId},
            {QStringLiteral("pendingFragment"), QString()},
            {QStringLiteral("readOnly"), m_readOnly},
            {QStringLiteral("config"), QJsonObject{
                {QStringLiteral("language"), m_language},
                {QStringLiteral("isWeb"), true},
                {QStringLiteral("isDev"), false},
                {QStringLiteral("markdown"), QJsonObject{}},
                {QStringLiteral("editMode"), QStringLiteral("wysiwyg")},
                {QStringLiteral("editorTheme"), QStringLiteral("classic")},
                {QStringLiteral("codeMirrorTheme"), QStringLiteral("github")},
                {QStringLiteral("mermaidTheme"), QStringLiteral("default")}
            }}
        };
    }
    return {
        {QStringLiteral("path"), QStringLiteral("/api/document?session=") + m_sessionId},
        {QStringLiteral("fileName"), fileInfo.fileName()},
        {QStringLiteral("ext"), QStringLiteral(".") + fileInfo.suffix().toLower()},
        {QStringLiteral("readOnly"), m_readOnly},
        {QStringLiteral("documentCacheId"), m_sessionId},
        {QStringLiteral("workspaceBaseUrl"), QStringLiteral("/api/html/")
            + m_sessionId + QLatin1Char('/')},
        {QStringLiteral("nonce"), static_cast<qint64>(m_nonce)}
    };
}

bool ViewerHost::writeBytes(const QString &path, const QByteArray &bytes)
{
    const QFileInfo info(path);
    if (info.exists() && !info.isWritable()) {
        QFile existing(path);
        existing.setPermissions(info.permissions()
                                | QFileDevice::WriteOwner
                                | QFileDevice::WriteUser);
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        setLastError(file.errorString());
        return false;
    }
    setLastError({});
    emit documentSaved(path);
    return true;
}
