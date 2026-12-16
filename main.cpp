#include <QApplication>
#include <QCoreApplication>
#include <QAction>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QLibraryInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QMenu>
#include <QPainterPath>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegion>
#include <QScreen>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QStringList>
#include <QStyleHints>
#include <QSurfaceFormat>
#include <QTextStream>
#include <QSystemTrayIcon>
#include <QIcon>
#include <QDateTime>
#include <QMutex>
#include <QMutexLocker>
#include <QTimer>
#include <QWebEngineProfile>
#include <QWebEngineScript>
#include <QWebEngineScriptCollection>
#include <QWindow>
#include <QtWebEngineQuick>
#include <cstdio>
#include "CommonFunc.h"
#include "auth_controller.h"
#include "product_config.h"
#include "filetreeprovider.h"
#include "thumbnailer.h"
#include "chatmodel.h"
#include "gateway_client.h"
#include "mainviewcontroller.h"
#include "session_reader.h"
#include "updatecontroller.h"
#include "viewer-host-qt/include/ViewerHost.h"
#include "viewer-host-qt/include/ViewerRequestWatcher.h"

namespace {
QMutex g_clientInitLogMutex;
QFile g_clientInitLogFile;
QtMessageHandler g_previousMessageHandler = nullptr;

void clientInitMessageHandler(QtMsgType type,
                              const QMessageLogContext &context,
                              const QString &message)
{
    if (message.contains(QStringLiteral("[KB-INIT]"))) {
        QMutexLocker locker(&g_clientInitLogMutex);
        if (g_clientInitLogFile.isOpen()) {
            QTextStream stream(&g_clientInitLogFile);
            stream << QDateTime::currentDateTime().toString(Qt::ISODateWithMs)
                   << " [" << static_cast<int>(type) << "] " << message << Qt::endl;
            g_clientInitLogFile.flush();
        }
    }

    if (g_previousMessageHandler)
        g_previousMessageHandler(type, context, message);
    else {
        const QByteArray localMessage = message.toLocal8Bit();
        std::fprintf(stderr, "%s\n", localMessage.constData());
        std::fflush(stderr);
    }
}

void installClientInitFileLogging(const QString &dataRoot)
{
    const QString logDirectory = QDir(dataRoot).filePath(QStringLiteral("logs"));
    if (!QDir().mkpath(logDirectory)) {
        qWarning().noquote() << "[KB-INIT] unable to create client diagnostic log directory:"
                            << logDirectory;
        return;
    }

    g_clientInitLogFile.setFileName(
        QDir(logDirectory).filePath(QStringLiteral("client-init.log")));
    if (!g_clientInitLogFile.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        qWarning().noquote() << "[KB-INIT] unable to open client diagnostic log:"
                            << g_clientInitLogFile.fileName();
        return;
    }

    g_previousMessageHandler = qInstallMessageHandler(clientInitMessageHandler);
    qInfo().noquote() << "[KB-INIT] persistent diagnostic logging enabled; file="
                      << g_clientInitLogFile.fileName();
}
} // namespace

static void appendChromiumFlag(QByteArray &flags, const char *flag)
{
    const QList<QByteArray> tokens = flags.split(' ');
    for (const QByteArray &token : tokens) {
        if (token == flag)
            return;
    }
    if (!flags.isEmpty() && !flags.endsWith(' '))
        flags += ' ';
    flags += flag;
}

// Qt 5.15.2 WebEngine is Chromium 83. WebGL2 exists, but the UI process was
// sharing a GLES2 context and Chromium was left on the GPU blocklist / D3D9
// ANGLE path, so getContext('webgl2') returned null. Cornerstone3D MPR and
// volume rendering need a real WebGL2 (ES 3.0) context.
static QString firstExistingPath(const QStringList &candidates)
{
    for (const QString &path : candidates) {
        if (!path.isEmpty() && QFileInfo::exists(path))
            return path;
    }
    return {};
}

static void configureQtWebEngineRuntime(const char *executablePath)
{
    const QString appDir = QFileInfo(QString::fromLocal8Bit(executablePath)).absolutePath();
    const QString qtBin = QLibraryInfo::path(QLibraryInfo::BinariesPath);
    const QString qtLibExec = QLibraryInfo::path(QLibraryInfo::LibraryExecutablesPath);
    const QString qtData = QLibraryInfo::path(QLibraryInfo::DataPath);
    const QString qtTranslations = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
    const QString webEngineProcessName =
#ifdef Q_OS_WIN
        QStringLiteral("QtWebEngineProcess.exe");
#else
        QStringLiteral("QtWebEngineProcess");
#endif

    const QString processPath = firstExistingPath({
        QDir(appDir).filePath(webEngineProcessName),
        QDir(qtLibExec).filePath(webEngineProcessName),
        QDir(qtBin).filePath(webEngineProcessName),
    });
    const QString resourcesPath = firstExistingPath({
        QDir(appDir).filePath(QStringLiteral("resources")),
        QDir(qtData).filePath(QStringLiteral("resources")),
        QDir(qtBin).filePath(QStringLiteral("../resources")),
    });
    const QString localesPath = firstExistingPath({
        QDir(appDir).filePath(QStringLiteral("translations/qtwebengine_locales")),
        QDir(qtTranslations).filePath(QStringLiteral("qtwebengine_locales")),
    });

    if (qEnvironmentVariableIsEmpty("QTWEBENGINEPROCESS_PATH") && !processPath.isEmpty())
        qputenv("QTWEBENGINEPROCESS_PATH", processPath.toLocal8Bit());
    if (qEnvironmentVariableIsEmpty("QTWEBENGINE_RESOURCES_PATH") && !resourcesPath.isEmpty())
        qputenv("QTWEBENGINE_RESOURCES_PATH", resourcesPath.toLocal8Bit());
    if (qEnvironmentVariableIsEmpty("QTWEBENGINE_LOCALES_PATH") && !localesPath.isEmpty())
        qputenv("QTWEBENGINE_LOCALES_PATH", localesPath.toLocal8Bit());

    if (qEnvironmentVariableIsEmpty("QTWEBENGINE_DISABLE_SANDBOX"))
        qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");

    // Qt Quick 和 Qt WebEngine 必须落在同一个 GPU 后端上，否则 WebEngine 的
    // GPU 进程给不出共享纹理（"Compositor returned null texture"），页面纯白。
    // 2026-11-21 曾在部分机器上看到桌面 OpenGL 画成黑图（dims/相机都正常、
    // 像素全黑），因此当时把 D3D11 定为默认。但 2026-12-10 在 Intel 核显 +
    // ANGLE/D3D11 上复测：512×512×304 的体数据超过 D3D11 纹理上限，3D 必挂，
    // 且同进程后续页面全部拿不到 WebGL；同一份数据在桌面 GL 下 MPR 正常且不再
    // 丢上下文。现在把桌面 GL 改为默认，遇到黑图/白页用
    // MEDCLAW_WEBENGINE_GL=angle 切回 ANGLE/D3D11。
    // MEDCLAW_WEBENGINE_GL=desktop → 两边一起用桌面 OpenGL（当前默认）
    // MEDCLAW_WEBENGINE_GL=angle   → 两边一起用 ANGLE/D3D11
    // MEDCLAW_SOFTWARE_OPENGL=1    → 两边一起走 Qt 自带 Mesa 软件渲染
    const bool hardwareGpu = qEnvironmentVariableIntValue("MEDCLAW_SOFTWARE_OPENGL") != 1;
    const QByteArray glBackend = qgetenv("MEDCLAW_WEBENGINE_GL").trimmed().toLower();
#ifdef Q_OS_WIN
    // Windows 默认桌面 OpenGL：Intel 核显 + ANGLE/D3D11 上，512×512×304 这类
    // 体数据的纹理（*32F 约 318MB）会超过 D3D11 的单资源上限，驱动直接重置
    // 上下文，表现为 3D 报「WebGL2 上下文不可用」，同进程后续页面全部拿不到
    // WebGL。桌面 OpenGL 没有这条限制（2026-12-10 实测：同一份 512 数据在
    // 桌面 GL 下 MPR 正常、不再丢上下文）。
    // 个别机器桌面 GL 会画成黑图/白页，用 MEDCLAW_WEBENGINE_GL=angle 切回
    // ANGLE/D3D11（两边一起切，避免 Qt Quick 与 WebEngine 后端不一致）。
    const bool desktopGl = !hardwareGpu
        || glBackend.isEmpty()
        || glBackend == QByteArray("desktop");
#else
    const bool desktopGl = !hardwareGpu || glBackend == QByteArray("desktop");
#endif
#ifdef Q_OS_WIN
    if (desktopGl) {
        qputenv("QT_OPENGL", hardwareGpu ? "desktop" : "software");
        qputenv("QSG_RHI_BACKEND", "opengl");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::OpenGL);
    } else {
        qputenv("QSG_RHI_BACKEND", "d3d11");
        QQuickWindow::setGraphicsApi(QSGRendererInterface::Direct3D11);
    }
#else
    // Linux/macOS：Qt Quick 保持平台默认（Linux 是 OpenGL），只在软件渲染或
    // 桌面 GL 排障时才改 QT_OPENGL；WebEngine 侧的开关见下面的 Linux flags 分支。
    if (!hardwareGpu) {
        qputenv("QT_OPENGL", "software");
        qputenv("QSG_RHI_BACKEND", "opengl");
    } else if (desktopGl) {
        qputenv("QT_OPENGL", "desktop");
    }
#endif

    QByteArray flags = qgetenv("QTWEBENGINE_CHROMIUM_FLAGS");
    // Remove obsolete GPU overrides, including inherited flags from older launches.
    const QStringList args = QProcess::splitCommand(QString::fromLocal8Bit(flags));
    flags.clear();
    for (const QString &arg : args) {
        bool drop = arg.startsWith("--use-gl=")
            || arg == "--disable-gpu" || arg == "--disable-webgl"
            || arg == "--disable-gpu-process-crash-limit"
            || arg == "--ignore-gpu-blacklist" || arg == "--ignore-gpu-blocklist"
            || arg == "--enable-gpu-rasterization" || arg == "--enable-accelerated-2d-canvas"
            || arg == "--enable-unsafe-swiftshader" || arg == "--in-process-gpu";
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
        // Chromium 83 时代 --use-angle 是坑（见下面 Qt5 分支的 --use-gl=desktop），
        // Qt6 则允许透传：现场排障时靠它切 d3d11 / gl / vulkan。
        drop = drop || arg.startsWith("--use-angle=");
#endif
        if (drop)
            continue;
        QByteArray token = arg.toLocal8Bit();
        if (token.contains(' '))
            token = '"' + token + '"';
        appendChromiumFlag(flags, token.constData());
    }
    appendChromiumFlag(flags, "--enable-webgl");
#ifdef Q_OS_WIN
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // Qt6.8 是 Chromium 122。Qt Quick 与 WebEngine 必须用同一族后端，否则 GPU
    // 进程拿不到共享纹理：
    //   Compositor returned null texture
    // 表现就是文件树/阅片台/聊天这些 WebEngine 页面一片纯白，但 DOM 还活着、
    // 能点能勾选（2026-11-21 现场）。
    // 现在两边一起走桌面 OpenGL（--use-gl=desktop）；切 ANGLE/D3D11 时 Quick 也
    // 一起切（见上）。桌面 GL 历史上有机器会黑图/丢共享上下文：
    //   gl_context_wgl.cc: Unable to make gl context current
    //   shared_context_state: Failed to make current since context is marked as lost
    // 遇到这些用 MEDCLAW_WEBENGINE_GL=angle 回 D3D11。
    // MEDCLAW_WEBENGINE_GL=desktop → --use-gl=desktop（当前默认）
    // MEDCLAW_WEBENGINE_GL=angle   → --use-gl=angle
    // MEDCLAW_WEBENGINE_ANGLE=d3d11|gl|vulkan 单独指定 ANGLE 后端
    QByteArray angleBackend = qgetenv("MEDCLAW_WEBENGINE_ANGLE").trimmed();
    if (desktopGl) {
        appendChromiumFlag(flags, "--use-gl=desktop");
        angleBackend.clear();
    } else {
        if (angleBackend.isEmpty())
            angleBackend = QByteArray("d3d11");
        appendChromiumFlag(flags, "--use-gl=angle");
    }
    if (!angleBackend.isEmpty())
        appendChromiumFlag(flags, QByteArray("--use-angle=") + angleBackend);
#else
    appendChromiumFlag(flags, "--use-gl=desktop");
#endif
    if (!hardwareGpu)
        appendChromiumFlag(flags, "--enable-webgl-software-rendering");
#elif defined(Q_OS_LINUX)
    // Linux：Qt6.8 的 WebEngine 后端由 Chromium 自己选，Mesa/NVIDIA/虚拟机组合
    // 常被 blocklist 判成不支持 WebGL。表现是 DOM、Mask 统计都正常，所有 WebGL
    // canvas 全黑（2026-12-01 现场：Axial 与「原始图像」预览同时全黑——预览就是
    // 把 Axial 的 canvas drawImage 过去的；Mask 体素数是纯 JS 算的，所以照样正确）。
    // 默认只加 --ignore-gpu-blocklist 让硬件 WebGL 有机会跑起来，不改后端；
    // 出问题再按环境变量逐级试，日志里会打印最终 flags：
    //   MEDCLAW_WEBENGINE_GL=angle|egl     → --use-gl=angle|egl
    //   MEDCLAW_WEBENGINE_ANGLE=gl|vulkan|swiftshader → --use-angle=...
    //   MEDCLAW_WEBENGINE_GL=desktop       → --use-gl=desktop（X11 老驱动）
    //   MEDCLAW_SOFTWARE_OPENGL=1          → ANGLE/SwiftShader 软件兜底
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    if (!hardwareGpu) {
        appendChromiumFlag(flags, "--use-gl=angle");
        appendChromiumFlag(flags, "--use-angle=swiftshader");
        appendChromiumFlag(flags, "--enable-unsafe-swiftshader");
        appendChromiumFlag(flags, "--enable-webgl-software-rendering");
    } else if (desktopGl) {
        appendChromiumFlag(flags, "--use-gl=desktop");
    } else {
        appendChromiumFlag(flags, "--ignore-gpu-blocklist");
        if (glBackend == QByteArray("angle"))
            appendChromiumFlag(flags, "--use-gl=angle");
        else if (glBackend == QByteArray("egl"))
            appendChromiumFlag(flags, "--use-gl=egl");
        const QByteArray angleBackend = qgetenv("MEDCLAW_WEBENGINE_ANGLE").trimmed();
        if (!angleBackend.isEmpty())
            appendChromiumFlag(flags, QByteArray("--use-angle=") + angleBackend);
    }
#else
    appendChromiumFlag(flags, "--use-gl=desktop");
    if (!hardwareGpu)
        appendChromiumFlag(flags, "--enable-webgl-software-rendering");
#endif
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    appendChromiumFlag(flags, "--disable-web-security");
    appendChromiumFlag(flags, "--allow-running-insecure-content");
    appendChromiumFlag(flags,
                       "--disable-features=LocalNetworkAccess,BlockInsecurePrivateNetworkRequests,"
                       "RendererCodeIntegrity,CalculateNativeWinOcclusion");
#else
    appendChromiumFlag(flags, "--disable-features=RendererCodeIntegrity");
#endif
    qputenv("QTWEBENGINE_CHROMIUM_FLAGS", flags);

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QSurfaceFormat format;
    format.setRenderableType(QSurfaceFormat::OpenGLES);
    format.setVersion(3, 0);
    format.setProfile(QSurfaceFormat::NoProfile);
    format.setDepthBufferSize(24);
    format.setStencilBufferSize(8);
    format.setSamples(0);
    format.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    QSurfaceFormat::setDefaultFormat(format);
#endif

    qDebug().noquote() << "[WebEngine] QT_OPENGL=" << qgetenv("QT_OPENGL")
                       << "QT_ANGLE_PLATFORM=" << qgetenv("QT_ANGLE_PLATFORM")
                       << "QSG_RHI_BACKEND=" << qgetenv("QSG_RHI_BACKEND")
                       << "CHROMIUM_FLAGS=" << qgetenv("QTWEBENGINE_CHROMIUM_FLAGS");
}

static void insertWebGlScript(QWebEngineScriptCollection *scripts, const QWebEngineScript &script)
{
    if (!scripts)
        return;
    const QList<QWebEngineScript> existing = scripts->find(QStringLiteral("medclaw-webgl-compat"));
    for (const QWebEngineScript &old : existing)
        scripts->remove(old);
    scripts->insert(script);
}

static void insertWebGlScript(QWebEngineScriptCollection &scripts, const QWebEngineScript &script)
{
    insertWebGlScript(&scripts, script);
}

static void installWebGlUserScript()
{
    QFile file(QStringLiteral(":/web/webgl-compat.js"));
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "[WebEngine] missing :/web/webgl-compat.js";
        return;
    }

    QWebEngineScript script;
    script.setName(QStringLiteral("medclaw-webgl-compat"));
    script.setInjectionPoint(QWebEngineScript::DocumentCreation);
    script.setWorldId(QWebEngineScript::MainWorld);
    script.setRunsOnSubFrames(true);
    script.setSourceCode(QString::fromUtf8(file.readAll()));

    QWebEngineProfile *profile = QWebEngineProfile::defaultProfile();
    if (!profile)
        return;
    // Qt 5 / some 6.8 kits: scripts() returns a pointer.
    // Later 6.x: it returns a reference. Overload both.
    insertWebGlScript(profile->scripts(), script);
}

static void updateRoundedWindowMask(QWindow *window)
{
#ifdef Q_OS_WIN
    if (!window || window->width() <= 0 || window->height() <= 0)
        return;

    const Qt::WindowStates states = window->windowStates();
    if (states.testFlag(Qt::WindowMaximized) || states.testFlag(Qt::WindowFullScreen)) {
        window->setMask(QRegion());
        return;
    }

    constexpr qreal cornerRadius = 12.0;
    QPainterPath path;
    path.addRoundedRect(QRectF(0, 0, window->width(), window->height()), cornerRadius, cornerRadius);
    window->setMask(QRegion(path.toFillPolygon().toPolygon()));
#else
    // Linux/X11：给顶层窗口设过一次 XShape 遮罩之后，窗口管理器（GNOME/mutter +
    // NVIDIA）就不再跟着窗口的真实尺寸合成——最大化时 X 侧已经是工作区大小，
    // 屏幕上却还是最大化前的尺寸，看着像「界面只占了窗口一部分」；而且一旦设过，
    // 后面再把遮罩清掉也恢复不了。圆角改由 QML 自己画（leftContainer /
    // rightContainer 的 per-corner radius），这里不再设窗口遮罩。
    Q_UNUSED(window)
#endif
}

namespace {
// 客户端是 /SUBSYSTEM:WINDOWS 的 GUI 程序，没有控制台，qDebug/qWarning 平时看不到。
// 远程排查（同事机器上出问题）需要能直接拿日志，所以把消息同时落盘：
//   %LOCALAPPDATA%/AetherStudy/logs/client-YYYYMMDD.log
// 单文件上限 16MB：客户端会打印完整消息体，长时间运行不设上限会撑爆磁盘。
// 注意：这里只用静态 QFile + 互斥锁，不能用 qDebug，否则会递归。
constexpr qint64 kClientLogMaxBytes = 16 * 1024 * 1024;
// 窗口尺寸跟工作区相差不到这个值时，视作“最大化残留”，不当作普通窗口尺寸存取
// （GNOME/mutter 会把这种尺寸的窗口直接最大化）。
constexpr int kMaximizedSizeResidue = 32;
QMutex g_logMutex;
QFile *g_logFile = nullptr;
qint64 g_logWritten = 0;
QString g_logDir;
QString g_logBaseName;
int g_logPart = 0;

void fileMessageHandler(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    static const char *const labels[] = {"debug", "warn", "crit", "fatal", "info"};
    const QString text =
        QStringLiteral("[%1] [%2] %3\n")
            .arg(QDateTime::currentDateTime().toString(
                     QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")),
                 QString::fromLatin1(labels[qBound(0, static_cast<int>(type), 4)]),
                 msg);
    // 日志文件统一 UTF-8；stderr 要给 Qt Creator / 控制台看，它们按系统代码页
    // （中文 Windows 是 GBK）解码，写 UTF-8 就会显示成 "鏀跺埌鏂囨湰鍒嗙墖"。
    const QByteArray fileBytes = text.toUtf8();
    const QByteArray consoleBytes = text.toLocal8Bit();

    QMutexLocker locker(&g_logMutex);
    if (g_logFile && g_logFile->isOpen()) {
        // 启动时文件就已经满的（上次运行写满的）也要先滚一个
        if (g_logWritten >= kClientLogMaxBytes && !g_logDir.isEmpty()) {
            // 到上限就滚动成 client-YYYYMMDD.N.log 再开一个新文件。
            // 以前是直接停写，可出问题时偏偏正是需要日志的时候。
            g_logFile->write("--- log rotated ---\n");
            g_logFile->flush();
            g_logFile->close();
            g_logFile->setFileName(QDir(g_logDir).filePath(
                QStringLiteral("%1.%2.log").arg(g_logBaseName).arg(++g_logPart)));
            if (g_logFile->open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
                g_logWritten = 0;
        }
        if (g_logWritten < kClientLogMaxBytes) {
            g_logFile->write(fileBytes);
            g_logFile->flush();
            g_logWritten += fileBytes.size();
        }
    }
    fwrite(consoleBytes.constData(), 1, static_cast<size_t>(consoleBytes.size()), stderr);
}

void installFileMessageHandler()
{
    const QString root = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (root.trimmed().isEmpty())
        return;
    QDir dir(QDir(root).filePath(QStringLiteral("AetherStudy/logs")));
    if (!dir.exists() && !dir.mkpath(QStringLiteral(".")))
        return;
    const QString name = QStringLiteral("client-%1.log")
                             .arg(QDateTime::currentDateTime().toString(
                                 QStringLiteral("yyyyMMdd")));
    g_logDir = dir.absolutePath();
    g_logBaseName = name.left(name.length() - 4);   // 去掉 .log，轮转时拼 .N.log
    g_logPart = 0;
    auto *file = new QFile(dir.filePath(name));
    if (!file->open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        delete file;
        return;
    }
    // 日志本身是 UTF-8，但中文 Windows 默认按 GBK 打开，没有 BOM 时中文会显示成
    // "鏀跺埌鏂囨湰鍒嗙墖" 这种乱码。新文件直接写 BOM；老文件整体重写一次补上
    // （一天一次，代价可接受），这样同一份日志在任何编辑器/粘贴里都能正常显示。
    // 新文件写 UTF-8 BOM：日志是 UTF-8，中文 Windows 记事本/Excel 默认按 GBK 读，
    // 没有 BOM 会乱码。已有文件不动（避免每天重写整份日志）。
    if (file->size() == 0)
        file->write(QByteArray::fromHex("efbbbf"));
    g_logFile = file;
    g_logWritten = file->size();
    qInstallMessageHandler(fileMessageHandler);
}
} // namespace

int main(int argc, char *argv[])
{
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
    QCoreApplication::setAttribute(Qt::AA_UseHighDpiPixmaps);
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif
#endif
    configureQtWebEngineRuntime(argv[0]);
    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);
    QtWebEngineQuick::initialize();
    QQuickStyle::setStyle(QStringLiteral("Fusion"));

    QApplication app(argc, argv);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    // 应用整体是浅色设计，固定浅色调色板。否则系统深色模式下 Fusion 会把
    // palette.windowText 等默认文字色翻成白色，没显式写 color 的控件就成了白字白底。
    app.styleHints()->setColorScheme(Qt::ColorScheme::Light);
#endif
    QCoreApplication::setOrganizationName(ProductConfig::settingsOrganizationName());
    // 尽早装上：后面的网关/会话/产物采集日志都要能落盘
    installFileMessageHandler();
    // 落盘一份最终的 GPU/WebGL 取值：Linux 上「影像能加载、WebGL 画不出来」时，
    // 直接看客户端日志里这行就知道实际用了哪个后端（configureQtWebEngineRuntime
    // 在日志装好之前跑，那里的 qDebug 只到 stderr）。
    qInfo().noquote() << "[WebEngine] resolved QT_OPENGL=" << qgetenv("QT_OPENGL")
                      << "QSG_RHI_BACKEND=" << qgetenv("QSG_RHI_BACKEND")
                      << "CHROMIUM_FLAGS=" << qgetenv("QTWEBENGINE_CHROMIUM_FLAGS");
    QCoreApplication::setApplicationName(ProductConfig::settingsApplicationName());
    installWebGlUserScript();

    // Keep relative runtime data paths stable and carry existing installs forward.
    const QString genericDataRoot = QStandardPaths::writableLocation(
        QStandardPaths::GenericDataLocation);
    const QString preferredDataRoot
        = QDir(genericDataRoot).filePath(ProductConfig::dataDirectoryName());
    QString dataRoot = preferredDataRoot;
#ifndef MEDCLAW_PRODUCT_B
    const QString legacyDataRoot = QDir(genericDataRoot).filePath(QStringLiteral("Aether_ClawDESK"));
    if (!QFileInfo::exists(preferredDataRoot) && QFileInfo::exists(legacyDataRoot)
        && !QDir(genericDataRoot)
                .rename(QStringLiteral("Aether_ClawDESK"), QStringLiteral("AetherStudy"))) {
        dataRoot = legacyDataRoot;
    }
#endif
    if (!QDir().mkpath(dataRoot) || !QDir::setCurrent(dataRoot))
        qWarning() << "Unable to use application data directory:" << dataRoot;
    installClientInitFileLogging(dataRoot);

    // ── WebSocket 客户端 & 聊天数据模型 ──
    GatewayClient wsClient;
    ChatModel chatModel;

    // 收到聊天消息：完整消息直接添加，增量消息追加到流式缓冲
    QObject::connect(&wsClient,
                     &GatewayClient::chatMessageReceived,
                     [&chatModel](const QString &role, const QString &content, bool isDelta) {
                         if (isDelta) {
                             chatModel.appendStreamChunk(content);
                         } else if (!content.isEmpty()) {
                             chatModel.addMessage(role, content);
                         }
                     });

    // 流式输出开始：在 ChatModel 中创建空的 assistant 消息占位
    QObject::connect(&wsClient, &GatewayClient::streamingStarted, [&chatModel]() {
        chatModel.beginStreaming();
    });

    // 流式输出结束：标记流式状态完成
    QObject::connect(&wsClient, &GatewayClient::streamingFinished, [&chatModel]() {
        chatModel.endStreaming();
    });
    QObject::connect(&wsClient, &GatewayClient::chatAborted,
                     [&chatModel, &wsClient](const QString &sessionKey) {
                         QString visibleSession = wsClient.currentViewSessionKey().trimmed();
                         if (visibleSession.isEmpty())
                             visibleSession = wsClient.currentTaskSessionKey().trimmed();
                         if (sessionKey.trimmed() == visibleSession)
                             chatModel.cancelPendingToolCalls();
                     });

    QObject::connect(&wsClient,
                     &GatewayClient::artifactsDetected,
                     [&chatModel, &wsClient](const QString &sessionKey,
                                             const QVariantList &artifacts) {
                         QString visibleSession = wsClient.currentViewSessionKey().trimmed();
                         if (visibleSession.isEmpty())
                             visibleSession = wsClient.currentTaskSessionKey().trimmed();
                         const QString trackingKey = sessionKey.trimmed();
                         if (wsClient.artifactResultsBelongToView(trackingKey, visibleSession)) {
                             if (chatModel.setArtifactsForLastAssistant(artifacts))
                                 wsClient.persistSessionArtifacts(visibleSession,
                                                                  chatModel.messages());
                             wsClient.persistDetectedArtifacts(visibleSession, artifacts);
                             if (!trackingKey.isEmpty() && trackingKey != visibleSession)
                                 wsClient.persistDetectedArtifacts(trackingKey, artifacts);
                         } else {
                             wsClient.persistDetectedArtifacts(trackingKey, artifacts);
                         }
                     });

    // 工具调用：在 ChatModel 中插入工具卡片
    QObject::connect(&wsClient,
                     &GatewayClient::toolCallReceived,
                     [&chatModel](const QString &name, const QString &args, const QString &id) {
                         chatModel.addToolCall(name, args, id);
                     });

    // 工具增量：在执行中的卡片内持续追加输出
    QObject::connect(&wsClient,
                     &GatewayClient::toolUpdateReceived,
                     [&chatModel](const QString &name, const QString &content, const QString &id) {
                         chatModel.appendToolResult(name, content, id);
                     });

    // 工具结果：在 ChatModel 中插入工具结果块
    QObject::connect(&wsClient,
                     &GatewayClient::toolResultReceived,
                     [&chatModel](const QString &name,
                                  const QString &content,
                                  const QString &id,
                                  bool isError) {
                         chatModel.addToolResult(name, content, id, isError);
                     });

    // ── 原生 agent.question.* 提问协议 ──
    auto applyAgentQuestionResults = [&chatModel](const QVariantList &results) {
        for (const QVariant &value : results) {
            const QVariantMap row = value.toMap();
            const QString questionId = row.value(QStringLiteral("questionId")).toString();
            if (questionId.isEmpty())
                continue;
            chatModel.resolveQuestion(questionId,
                                      row.value(QStringLiteral("status")).toString(),
                                      row.value(QStringLiteral("answer")).toString());
        }
    };
    auto addAgentQuestionCards = [&chatModel](const QString &requestId,
                                              const QString &sessionKey,
                                              const QVariantList &questions,
                                              qint64 expiresAtMs) {
        for (const QVariant &value : questions) {
            const QVariantMap card = value.toMap();
            const QString questionId = card.value(QStringLiteral("cardId")).toString();
            if (questionId.isEmpty() || chatModel.hasQuestionId(questionId))
                continue;
            chatModel.addQuestionWithMeta(
                questionId,
                card.value(QStringLiteral("question")).toString(),
                card.value(QStringLiteral("options")).toList(),
                card.value(QStringLiteral("multiSelect")).toBool(),
                card.contains(QStringLiteral("allowText"))
                    ? card.value(QStringLiteral("allowText")).toBool() : true,
                card.value(QStringLiteral("header")).toString(),
                requestId,
                card.value(QStringLiteral("index")).toInt(),
                sessionKey,
                expiresAtMs);
        }
    };
    auto restorePendingAgentQuestions = [&wsClient, &addAgentQuestionCards]() {
        const QVariantList cards = wsClient.pendingAgentQuestions();
        for (const QVariant &value : cards) {
            const QVariantMap card = value.toMap();
            const QString requestId = card.value(QStringLiteral("requestId")).toString();
            const QString sessionKey = card.value(QStringLiteral("sessionKey")).toString();
            const qint64 expiresAtMs = card.value(QStringLiteral("expiresAtMs")).toLongLong();
            addAgentQuestionCards(requestId, sessionKey, QVariantList{value}, expiresAtMs);
        }
    };
    QObject::connect(&wsClient,
                     &GatewayClient::agentQuestionRequested,
                     [&addAgentQuestionCards](const QString &requestId,
                                              const QString &sessionKey,
                                              const QVariantList &questions,
                                              qint64 createdAtMs,
                                              qint64 expiresAtMs) {
                         Q_UNUSED(createdAtMs);
                         addAgentQuestionCards(requestId, sessionKey, questions, expiresAtMs);
                     });
    QObject::connect(&wsClient,
                     &GatewayClient::agentQuestionResolved,
                     [&applyAgentQuestionResults](const QString &requestId,
                                                  const QVariantList &results,
                                                  const QString &resolvedBy,
                                                  qint64 ts) {
                         Q_UNUSED(requestId);
                         Q_UNUSED(resolvedBy);
                         Q_UNUSED(ts);
                         applyAgentQuestionResults(results);
                     });
    QObject::connect(&wsClient,
                     &GatewayClient::agentQuestionResolveFailed,
                     [&applyAgentQuestionResults](const QString &requestId,
                                                  const QVariantList &results,
                                                  const QString &error) {
                         Q_UNUSED(requestId);
                         Q_UNUSED(error);
                         applyAgentQuestionResults(results);
                     });
    QObject::connect(&wsClient,
                     &GatewayClient::agentQuestionTimeoutLogReceived,
                     [&chatModel](const QString &sessionKey, const QVariantList &entries) {
                         for (const QVariant &value : entries) {
                             const QVariantMap entry = value.toMap();
                             const QString questionId =
                                 entry.value(QStringLiteral("questionId")).toString();
                             if (questionId.isEmpty() || chatModel.hasQuestionId(questionId))
                                 continue;
                             chatModel.addQuestionWithMeta(
                                 questionId,
                                 entry.value(QStringLiteral("question")).toString(),
                                 entry.value(QStringLiteral("options")).toList(),
                                 false,
                                 true,
                                 entry.value(QStringLiteral("header")).toString(),
                                 QString(),
                                 0,
                                 sessionKey,
                                 0,
                                 entry.value(QStringLiteral("status")).toString(),
                                 entry.value(QStringLiteral("answer")).toString());
                         }
                     });

    // Periodic and tool-result history refreshes are merged without resetting
    // any live stream or the user's current transcript view.
    QObject::connect(&wsClient,
                     &GatewayClient::conversationHistoryRefreshed,
                     [&chatModel, &wsClient, &restorePendingAgentQuestions](const QVariantList &messages) {
                         QString sessionKey = wsClient.currentViewSessionKey().trimmed();
                         if (sessionKey.isEmpty())
                             sessionKey = wsClient.currentTaskSessionKey().trimmed();
                         chatModel.mergeHistorySnapshot(
                             wsClient.restoreSessionArtifacts(sessionKey, messages));
                         // 网关在工具执行期间被重启时，服务端会补一条合成中断结果；
                         // 这类 run 已经不存在，本地「运行中」状态必须一起收尾。
                         if (chatModel.hasGatewayInterruptedToolResult())
                             wsClient.clearInterruptedRunState(sessionKey);
                         restorePendingAgentQuestions();
                     });

    // 新会话创建成功：聊天区保留本地已追加的首条用户消息。
    QObject::connect(&wsClient, &GatewayClient::sessionCreated, []() {});

    // 历史消息加载完成：清空当前显示并填充历史记录
    QObject::connect(&wsClient,
                     &GatewayClient::historyLoaded,
                     [&chatModel, &wsClient, &restorePendingAgentQuestions](const QVariantList &messages) {
                         QString sessionKey = wsClient.currentViewSessionKey().trimmed();
                         if (sessionKey.isEmpty())
                             sessionKey = wsClient.currentTaskSessionKey().trimmed();
                         wsClient.rememberInputFilesFromHistory(messages);
                         chatModel.loadHistory(
                             wsClient.restoreSessionArtifacts(sessionKey, messages));
                         // 打开会话时也要收尾：网关重启打断的 run 不会再有终止事件。
                         if (chatModel.hasGatewayInterruptedToolResult())
                             wsClient.clearInterruptedRunState(sessionKey);
                         for (const QVariant &task : wsClient.taskSessionList()) {
                             const QVariantMap row = task.toMap();
                             if (row.value(QStringLiteral("session_id")).toString() == sessionKey
                                 && row.value(QStringLiteral("taskStatus")).toString()
                                     == QLatin1String("cancelled")) {
                                 chatModel.cancelPendingToolCalls();
                                 break;
                             }
                         }
                         // 历史加载会清空模型；把仍在待答的提问卡补回来。
                         restorePendingAgentQuestions();
                     });

    // ── 本地会话历史读取器 ──
    SessionReader sessionReader;
    AuthController authController;
    UpdateController updateController;
    wsClient.setTaskSessionUserId(authController.userId());
    QObject::connect(&authController, &AuthController::userChanged, [&wsClient, &authController]() {
        wsClient.setTaskSessionUserId(authController.userId());
    });

    GET_SINGLETON(MainViewController)->init(&chatModel, &wsClient);

    QQmlApplicationEngine engine;
    qmlRegisterType<ViewerHost>("MedClaw.Viewer", 1, 0, "ViewerHost");
    // 全局浅色/深色主题单例（Theme.qml），QML 侧 `import MedClaw.Theme 1.0`
    qmlRegisterSingletonType(QUrl(QStringLiteral("qrc:/Theme.qml")),
                             "MedClaw.Theme", 1, 0, "Theme");
    QSize savedWindowSize = QSettings().value(QStringLiteral("ui/windowSize")).toSize();
    // Older versions could persist the screen-sized geometry while maximizing.
    // Treat that value as stale so it cannot make a windowed launch look full-screen.
    // 留 32px 余量：GNOME/mutter 会把“只比工作区小几十像素”的窗口直接最大化，
    // 这种尺寸一旦按普通窗口尺寸恢复，启动就是一开窗即最大化、按钮状态还对不上。
    if (QScreen *screen = QGuiApplication::primaryScreen()) {
        const QSize availableSize = screen->availableGeometry().size();
        if (savedWindowSize.width() >= availableSize.width() - kMaximizedSizeResidue
            && savedWindowSize.height() >= availableSize.height() - kMaximizedSizeResidue) {
            savedWindowSize = QSize();
        }
    }
    engine.rootContext()->setContextProperty(QStringLiteral("initialWindowWidth"),
                                             savedWindowSize.width());
    engine.rootContext()->setContextProperty(QStringLiteral("initialWindowHeight"),
                                             savedWindowSize.height());
    engine.rootContext()->setContextProperty("buildGovernmentEdition",
                                             ProductConfig::tenantKey() == QStringLiteral("government"));
    engine.rootContext()->setContextProperty("buildImagingEdition",
                                             ProductConfig::isImagingEdition());
    engine.rootContext()->setContextProperty("buildProductB", ProductConfig::isBusiness());
    engine.rootContext()->setContextProperty("buildInternalNetwork",
                                             ProductConfig::isInternalNetwork());
    engine.rootContext()->setContextProperty("$MainViewController",
                                             GET_SINGLETON(MainViewController));
    engine.rootContext()->setContextProperty(QStringLiteral("wsClient"), &wsClient);
    engine.rootContext()->setContextProperty(QStringLiteral("chatModel"), &chatModel);
    engine.rootContext()->setContextProperty(QStringLiteral("sessionReader"), &sessionReader);
    engine.rootContext()->setContextProperty(QStringLiteral("authController"), &authController);
    engine.rootContext()->setContextProperty(QStringLiteral("updateController"), &updateController);
    FileTreeProvider fileTreeProvider;
    engine.rootContext()->setContextProperty(QStringLiteral("fileTreeProvider"), &fileTreeProvider);
    Thumbnailer thumbnailer;
    engine.rootContext()->setContextProperty(QStringLiteral("thumbnailer"), &thumbnailer);
    // 工具侧「请把阅片窗口重新打开」的请求文件监听（不依赖 WS 事件）。
    ViewerRequestWatcher viewerRequestWatcher;
    engine.rootContext()->setContextProperty(QStringLiteral("viewerRequestWatcher"),
                                             &viewerRequestWatcher);
    // 诊断用：MEDCLAW_TREE_OPEN=<路径或 file:// URL> 启动时自动打开文件树
    engine.rootContext()->setContextProperty(QStringLiteral("fileTreeAutoOpen"),
                                             qEnvironmentVariable("MEDCLAW_TREE_OPEN"));
    // 诊断用：MEDCLAW_SPLIT_OPEN=<目录> 启动即进入并排模式
    // （正式的触发方式是往对话区里拖一个文件夹）
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoOpen"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_OPEN"));
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoSelect"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_SELECT"));
    // 诊断用：MEDCLAW_SPLIT_TAB=artifacts 直接落在「产物」页；
    // MEDCLAW_SPLIT_ARTIFACTS=<path;path> 造一批假产物，便于核对产物树
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoTab"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_TAB"));
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoArtifacts"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_ARTIFACTS"));
    // 诊断用：MEDCLAW_SPLIT_OPEN_FILE=<文件> 启动后在并排里打开这个文件（核对标签与预览）
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoOpenFile"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_OPEN_FILE"));
    // 诊断用：MEDCLAW_TURN_FILTER=<path;path> 模拟"查看全部"，只显示本轮产物
    engine.rootContext()->setContextProperty(QStringLiteral("turnFilterDemo"),
                                             qEnvironmentVariable("MEDCLAW_TURN_FILTER"));
    // 诊断用：MEDCLAW_SPLIT_REFERENCE=1 自动触发一次「在对话框中引用」
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoReference"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_REFERENCE"));
    // 诊断用：MEDCLAW_SPLIT_COLLAPSE=1 进入并排后立刻收起中间栏，
    // 核对对话栏右缘的「展开中间栏」按钮
    engine.rootContext()->setContextProperty(QStringLiteral("splitAutoCollapse"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_COLLAPSE"));
    // 诊断用：MEDCLAW_ARTIFACT_FILTER=image 直接落到「关键图像」页，核对缩略图网格
    engine.rootContext()->setContextProperty(QStringLiteral("artifactFilterAuto"),
                                             qEnvironmentVariable("MEDCLAW_ARTIFACT_FILTER"));
    // 诊断用：MEDCLAW_DROP_TEST=<path;path> 直接走一遍中栏拖放的代码路径
    // （文件名 vs 文件夹、追加 vs 弹框都能验，OS 拖拽本身没法合成）
    engine.rootContext()->setContextProperty(QStringLiteral("dropTestAuto"),
                                             qEnvironmentVariable("MEDCLAW_DROP_TEST"));
    // 诊断用：MEDCLAW_TREE_ZOOM=1.3 直接设「输入文件」树的缩放，核对 −/+ 效果
    engine.rootContext()->setContextProperty(QStringLiteral("treeZoomAuto"),
                                             qEnvironmentVariable("MEDCLAW_TREE_ZOOM"));
    // 诊断用：MEDCLAW_PANEL_CLOSE=1 进工作区后再收掉产物面板（等价于点 ✕）
    engine.rootContext()->setContextProperty(QStringLiteral("panelCloseAuto"),
                                             qEnvironmentVariable("MEDCLAW_PANEL_CLOSE"));
    // 诊断用：MEDCLAW_DRAG_DEMO=1 直接显示「拖文件到对话中」引导浮层（方便截图核对）
    engine.rootContext()->setContextProperty(QStringLiteral("dragOverlayDemo"),
                                             qEnvironmentVariable("MEDCLAW_DRAG_DEMO"));
    // 诊断用：MEDCLAW_SPLIT_EMPTY=1 打开「有中栏、没有根目录」的工作区空状态
    engine.rootContext()->setContextProperty(QStringLiteral("splitEmptyAuto"),
                                             qEnvironmentVariable("MEDCLAW_SPLIT_EMPTY"));
    // 诊断用：MEDCLAW_OPEN_SESSION=<序号从1开始 | session key 片段>
    // 登录后自动打开一个历史会话，核对"真实会话里"的界面（按钮有没有被 WebEngine 盖住之类）
    engine.rootContext()->setContextProperty(QStringLiteral("openSessionAuto"),
                                             qEnvironmentVariable("MEDCLAW_OPEN_SESSION"));

    QFontDatabase::addApplicationFont(":/fonts/AlibabaPuHuiTi-3-55-Regular.ttf");
    QFontDatabase::addApplicationFont(":/fonts/AlibabaPuHuiTi-3-65-Medium.ttf");
    QFontDatabase::addApplicationFont(":/fonts/AlibabaPuHuiTi-3-85-Bold.ttf");
    QFontDatabase::addApplicationFont(":/fonts/AlibabaPuHuiTi-3-95-ExtraBold.ttf");
    QFontDatabase::addApplicationFont(":/fonts/AlimamaShuHeiTi-Bold.ttf");
    // 提问卡选项序号用 Poppins SemiBold（设计稿 5305-58906）
    QFontDatabase::addApplicationFont(":/fonts/Poppins-SemiBold.ttf");

    // --test 启动 WebSocket 测试页。
    const bool testMode = app.arguments().contains(QStringLiteral("--test"));
    const bool accountPreviewMode = app.arguments().contains(QStringLiteral("--account-preview"));
    const QString appIconPath = ProductConfig::isImagingEdition()
                                    ? QStringLiteral(":/images/icon-dark.ico")
                                    : QStringLiteral(":/images/icon.ico");
    const QIcon appIcon(appIconPath);
    app.setWindowIcon(appIcon);
    QSystemTrayIcon *trayIcon = nullptr;
    QAction *trayShowAction = nullptr;
    if (!testMode && !accountPreviewMode) {
        app.setQuitOnLastWindowClosed(false);
        trayIcon = new QSystemTrayIcon(appIcon, &app);
        trayIcon->setToolTip(QCoreApplication::applicationName());

        auto *trayMenu = new QMenu;
        trayShowAction = trayMenu->addAction(QStringLiteral("打开主窗口"));
        trayMenu->addSeparator();
        QAction *quitAction = trayMenu->addAction(QStringLiteral("退出"));
        trayIcon->setContextMenu(trayMenu);
        QObject::connect(quitAction, &QAction::triggered, &app, &QCoreApplication::quit);
        QObject::connect(&app, &QCoreApplication::aboutToQuit, trayIcon, &QSystemTrayIcon::hide);
        engine.rootContext()->setContextProperty(QStringLiteral("systemTrayAvailable"),
                                                 QSystemTrayIcon::isSystemTrayAvailable());
        engine.rootContext()->setContextProperty(QStringLiteral("systemTrayIcon"), trayIcon);
    } else {
        engine.rootContext()->setContextProperty(QStringLiteral("systemTrayAvailable"), false);
        engine.rootContext()->setContextProperty(QStringLiteral("systemTrayIcon"),
                                                 static_cast<QSystemTrayIcon *>(nullptr));
    }
    QString accountPreviewOutput;
    const QString accountPreviewOutputPrefix = QStringLiteral("--account-preview-output=");
    for (const QString &argument : app.arguments()) {
        if (argument.startsWith(accountPreviewOutputPrefix)) {
            accountPreviewOutput = argument.mid(accountPreviewOutputPrefix.size());
            break;
        }
    }
    const QUrl url(testMode ? QStringLiteral("qrc:/TestChatClient.qml")
                            : QStringLiteral("qrc:/main.qml"));
    QObject::connect(
        &engine,
        &QQmlApplicationEngine::objectCreated,
        &app,
        [url, testMode, accountPreviewMode, accountPreviewOutput, trayIcon, trayShowAction](QObject *obj, const QUrl &objUrl) {
            if (!obj && url == objUrl)
                QCoreApplication::exit(-1);

            QWindow *window = qobject_cast<QWindow *>(obj);
            if (!window || url != objUrl)
                return;

            if (trayIcon) {
                QObject::connect(trayIcon, &QSystemTrayIcon::activated, window,
                                 [window, trayIcon](QSystemTrayIcon::ActivationReason reason) {
                    if (reason == QSystemTrayIcon::Trigger
                        || reason == QSystemTrayIcon::DoubleClick) {
                        trayIcon->hide();
                        window->showNormal();
                        window->raise();
                        window->requestActivate();
                    }
                });
                QObject::connect(trayShowAction, &QAction::triggered, window, [window, trayIcon]() {
                    trayIcon->hide();
                    window->showNormal();
                    window->raise();
                    window->requestActivate();
                });
            }

            if (!testMode && !accountPreviewMode) {
                auto *saveWindowSizeTimer = new QTimer(window);
                saveWindowSizeTimer->setSingleShot(true);
                saveWindowSizeTimer->setInterval(250);

                const auto scheduleWindowSizeSave = [window, saveWindowSizeTimer]() {
                    // Window size changes can arrive before windowStateChanged while
                    // maximizing/restoring. Defer both the cache update and the
                    // persisted write until the final state is known.
                    saveWindowSizeTimer->start();
                };
                QObject::connect(window, &QWindow::widthChanged, window, scheduleWindowSizeSave);
                QObject::connect(window, &QWindow::heightChanged, window, scheduleWindowSizeSave);
                QObject::connect(window,
                                 &QWindow::windowStateChanged,
                                 window,
                                 scheduleWindowSizeSave);
                QObject::connect(saveWindowSizeTimer, &QTimer::timeout, window, [window]() {
                    const Qt::WindowStates states = window->windowStates();
                    if (states.testFlag(Qt::WindowMinimized) || states.testFlag(Qt::WindowMaximized)
                        || states.testFlag(Qt::WindowFullScreen)) {
                        return;
                    }

                    const QSize size = window->size();
                    // 贴满工作区的尺寸是“最大化残留”，存下来下次启动又会被窗口
                    // 管理器自动最大化，普通窗口尺寸要留一点余量。
                    if (QScreen *screen = window->screen()) {
                        const QSize available = screen->availableGeometry().size();
                        if (size.width() >= available.width() - kMaximizedSizeResidue
                            && size.height() >= available.height() - kMaximizedSizeResidue) {
                            return;
                        }
                    }
                    window->setProperty("normalWindowSize", size);
                    if (size.isValid())
                        QSettings().setValue(QStringLiteral("ui/windowSize"), size);
                });
                window->setProperty("normalWindowSize", window->size());

                QObject::connect(qApp, &QCoreApplication::aboutToQuit, window, [window]() {
                    const QSize size = window->property("normalWindowSize").toSize();
                    if (!size.isValid())
                        return;
                    QSettings settings;
                    settings.setValue(QStringLiteral("ui/windowSize"), size);
                    settings.sync();
                });
            }

            QObject::connect(window, &QWindow::widthChanged, window, [window]() {
                updateRoundedWindowMask(window);
            });
            QObject::connect(window, &QWindow::heightChanged, window, [window]() {
                updateRoundedWindowMask(window);
            });
            QObject::connect(window, &QWindow::windowStateChanged, window, [window]() {
                updateRoundedWindowMask(window);
            });
            QTimer::singleShot(0, window, [window]() { updateRoundedWindowMask(window); });
            if (accountPreviewMode && !accountPreviewOutput.isEmpty()) {
                QQuickWindow *quickWindow = qobject_cast<QQuickWindow *>(window);
                QTimer::singleShot(1200, window, [quickWindow, accountPreviewOutput]() {
                    const bool saved = quickWindow
                                       && quickWindow->grabWindow().save(accountPreviewOutput);
                    QCoreApplication::exit(saved ? 0 : 2);
                });
            }
        },
        Qt::QueuedConnection);
    // 启动首帧就用正确主题：QML 里要等 Component.onCompleted 才设 Theme.dark，
    // 那之前会先按浅色渲染一帧，表现为开机闪一下白再变深色。
    {
        QSettings themeSettings;
        const QString themePref = themeSettings.value(QStringLiteral("workspace/theme"),
                                                      QStringLiteral("light")).toString();
        bool dark = themePref == QStringLiteral("dark");
        if (themePref == QStringLiteral("system"))
            dark = QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark;
        if (QObject *theme = engine.singletonInstance<QObject *>(
                QStringLiteral("MedClaw.Theme"), QStringLiteral("Theme")))
            theme->setProperty("dark", dark);
    }
    engine.load(url);

    return app.exec();
}
